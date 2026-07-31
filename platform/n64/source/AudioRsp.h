#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "../../../source/filter.h"
#include "../../../source/fixedpoint.h"

class Audio;

// N64-only RSP-backed audio fill path (see rsp_synth.S). n64_audio_rsp_init
// registers the ucode overlay (and, in verification builds, runs the
// bit-exactness checks);
// n64_audio_rsp_fill_buffer is the per-callback entry point that replaces
// Audio::FillAudioBuffer on this platform (see vm.cpp's __N64__ gate).
//
// The effect tail of the chain -- both reverb taps, the two dampen biquads,
// clamp/scale, hardware distort, and the 4-channel mix -- runs as one RSP
// command; only the state machine and oscillator remain CPU work. See
// n64_audio_rsp_mix_chunk below for the hand-off, and Audio::
// FillAudioBufferFixed for the chunked loop that feeds it.
void n64_audio_rsp_init();
void n64_audio_rsp_reset();
void n64_audio_rsp_fill_buffer(Audio *audio, void *audioBuffer, size_t offset, size_t size);

// One vector register's worth of Q16.16 values. Exposing the live staging
// shape lets Audio's CPU front half write the RSP's input ring directly,
// instead of first building three [32][4] fixed16_t arrays on the stack and
// then copying/transposing all of them here.
struct N64AudioRspLanePair {
    int16_t hi[8];
    uint16_t lo[8];
};
static_assert(sizeof(N64AudioRspLanePair) == 32,
              "must match the RSP's 8-lane hi/lo pair");

// Four live channel lanes, packed without the four unused vector lanes. The
// RSP loads these with LDV into lanes 0-3. Four effect planes plus the full
// value plane occupy the same 3KB per staging slot as the old value+damp1+
// damp2 layout, so fusion does not steal more of the VR4300's 8KB D-cache.
struct N64AudioRspEffectPair {
    int16_t hi[4];
    uint16_t lo[4];
};
static_assert(sizeof(N64AudioRspEffectPair) == 16,
              "must match the RSP's compact four-lane effect plane");

struct N64AudioRspChunk {
    N64AudioRspLanePair *value;
    N64AudioRspEffectPair *reverb1;
    N64AudioRspEffectPair *reverb2;
    N64AudioRspEffectPair *damp1;
    N64AudioRspEffectPair *damp2;
    size_t slot;
    bool reverbStaged;
    uint8_t reverbMask;
    bool dampStaged;
    uint8_t dampMask;
};

inline void n64_audio_rsp_stage_set(N64AudioRspLanePair *stage,
                                    size_t sample, int channel,
                                    fixed16_t value) {
    stage[sample].hi[channel] = (int16_t)(value >> 16);
    stage[sample].lo[channel] = (uint16_t)(value & 0xffff);
}

inline void n64_audio_rsp_stage_set(N64AudioRspEffectPair *stage,
                                    size_t sample, int channel,
                                    fixed16_t value) {
    stage[sample].hi[channel] = (int16_t)(value >> 16);
    stage[sample].lo[channel] = (uint16_t)(value & 0xffff);
}

inline void n64_audio_rsp_stage_reverb(N64AudioRspChunk &chunk,
                                       size_t sample, int channel,
                                       fixed16_t reverb1,
                                       fixed16_t reverb2) {
    // Reverb is uncommon. Avoid touching its 1KB of staging memory at all for
    // an all-zero chunk; when it first becomes active, clear once so earlier
    // samples/channels cannot inherit a previous slot occupant.
    if (!chunk.reverbStaged) {
        if (reverb1 <= 0 && reverb2 <= 0) return;
        std::memset(chunk.reverb1, 0, 32 * sizeof(*chunk.reverb1));
        std::memset(chunk.reverb2, 0, 32 * sizeof(*chunk.reverb2));
        chunk.reverbStaged = true;
    }
    n64_audio_rsp_stage_set(chunk.reverb1, sample, channel, reverb1);
    n64_audio_rsp_stage_set(chunk.reverb2, sample, channel, reverb2);
    if (reverb1 > 0) chunk.reverbMask |= 1;
    if (reverb2 > 0) chunk.reverbMask |= 2;
}

inline void n64_audio_rsp_stage_damp(N64AudioRspChunk &chunk,
                                     size_t sample, int channel,
                                     fixed16_t damp1,
                                     fixed16_t damp2) {
    // As with reverb, the overwhelmingly common all-zero chunk should not
    // allocate or flush either plane. Unlike reverb, the RSP still advances
    // both biquad delay lines; a null plane selects its exact dry-state path.
    if (!chunk.dampStaged) {
        if (damp1 <= 0 && damp2 <= 0) return;
        std::memset(chunk.damp1, 0, 32 * sizeof(*chunk.damp1));
        std::memset(chunk.damp2, 0, 32 * sizeof(*chunk.damp2));
        chunk.dampStaged = true;
    }
    n64_audio_rsp_stage_set(chunk.damp1, sample, channel, damp1);
    n64_audio_rsp_stage_set(chunk.damp2, sample, channel, damp2);
    if (damp1 > 0) chunk.dampMask |= 1;
    if (damp2 > 0) chunk.dampMask |= 2;
}

// Reverb owns a 732-sample circular ring in RDRAM. Limiting a chunk at both
// tap wrap points lets the RSP use one contiguous DMA for each tap rather
// than branches and split transfers in its serial sample loop.
size_t n64_audio_rsp_chunk_limit();
N64AudioRspChunk n64_audio_rsp_begin_chunk(z8::filter *const *f1,
                                           z8::filter *const *f2);
void n64_audio_rsp_submit_chunk(N64AudioRspChunk chunk,
                                size_t len, uint8_t distortA, uint8_t distortB,
                                void *out);

// Compatibility wrapper for the internal filter/mix oracle tests.
//
// The live Audio path stages dry samples plus four compact effect planes
// through begin/stage/submit above. Submit queues one fused reverb -> damp1 ->
// damp2 -> mix command and lets the RSP write finished stereo frames directly
// while the CPU starts the next chunk.
//
// There is no fallback: the RSP takes every chunk. The one case that used to
// need the CPU was a fade making a dampen amount vary mid-chunk, which the
// kernel could not represent while it loaded a single amount per block. It now
// reads the amount per sample (BIQUAD_DAMP_BUFFER in rsp_synth.S), so that
// case is covered too -- see n64_audio_rsp_test_damp_ramp, which is the test
// that used to assert the limitation and now asserts its absence.
//
// This entry point supplies zero reverb amounts and avoids changing older
// focused filter tests. `out` receives `len` packed stereo frames. f1/f2 are
// only read to seed filter state the first time; the RSP owns it from then
// until n64_audio_rsp_fill_end.
void n64_audio_rsp_mix_chunk(const fixed16_t (*value)[4],
                             const fixed16_t (*damp1)[4],
                             const fixed16_t (*damp2)[4],
                             size_t len, uint8_t distortA, uint8_t distortB,
                             void *out,
                             z8::filter *const *f1, z8::filter *const *f2);

// Closes a fill: waits for chunks still in flight and writes the RSP-side
// filter state back into f1/f2. Must be called before the buffer is handed to
// the audio DMA, and before anything reads the filter objects.
void n64_audio_rsp_fill_end(z8::filter *const *f1, z8::filter *const *f2);
