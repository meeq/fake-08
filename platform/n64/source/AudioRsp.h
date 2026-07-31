#pragma once

#include <cstddef>

#include "../../../source/filter.h"
#include "../../../source/fixedpoint.h"

class Audio;

// N64-only RSP-backed audio fill path (see rsp_synth.S). n64_audio_rsp_init
// registers the ucode overlay (and, in verification builds, runs the
// bit-exactness checks);
// n64_audio_rsp_fill_buffer is the per-callback entry point that replaces
// Audio::FillAudioBuffer on this platform (see vm.cpp's __N64__ gate).
//
// The back half of the chain -- the two dampen biquads, the clamp/scale,
// hardware distort, and the 4-channel mix -- runs on the RSP; the front half
// (state machine, oscillator, reverb) is still CPU work. See
// n64_audio_rsp_mix_chunk below for the hand-off, and Audio::
// FillAudioBufferFixed for the chunked loop that feeds it.
void n64_audio_rsp_init();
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

struct N64AudioRspChunk {
    N64AudioRspLanePair *value;
    N64AudioRspLanePair *damp1;
    N64AudioRspLanePair *damp2;
};

inline void n64_audio_rsp_stage_set(N64AudioRspLanePair *stage,
                                    size_t sample, int channel,
                                    fixed16_t value) {
    stage[sample].hi[channel] = (int16_t)(value >> 16);
    stage[sample].lo[channel] = (uint16_t)(value & 0xffff);
}

N64AudioRspChunk n64_audio_rsp_begin_chunk(z8::filter *const *f1,
                                           z8::filter *const *f2);
void n64_audio_rsp_submit_chunk(N64AudioRspChunk chunk,
                                size_t len, uint8_t distortA, uint8_t distortB,
                                void *out);

// The live back half of the audio chain, on the RSP.
//
// Audio::FillAudioBufferFixed runs its front half (state machine, oscillator,
// reverb) into a staged chunk and hands it here; this queues damp1 -> damp2 ->
// mix and lets the RSP write the finished stereo frames straight into the
// audio buffer, while the CPU goes back to the next chunk's front half. That
// overlap is the point: the back half stops costing CPU time rather than
// merely moving.
//
// There is no fallback: the RSP takes every chunk. The one case that used to
// need the CPU was a fade making a dampen amount vary mid-chunk, which the
// kernel could not represent while it loaded a single amount per block. It now
// reads the amount per sample (BIQUAD_DAMP_BUFFER in rsp_synth.S), so that
// case is covered too -- see n64_audio_rsp_test_damp_ramp, which is the test
// that used to assert the limitation and now asserts its absence.
//
// Compatibility entry point used by the internal oracle tests. The live
// Audio path uses begin/stage_set/submit above and avoids the intermediate
// [sample][channel] arrays. `out` receives `len` packed stereo frames. f1/f2
// are only read to seed the filter state the first time; the RSP owns it from
// then until n64_audio_rsp_fill_end.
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
