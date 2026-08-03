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

// One vector register's worth of Q16.16 values. The RSP's filter state and
// reverb ring use this native eight-lane shape. CPU staging uses the compact
// four-lane shape below and expands it only after DMA reaches DMEM.
struct N64AudioRspLanePair {
    int16_t hi[8];
    uint16_t lo[8];
};
static_assert(sizeof(N64AudioRspLanePair) == 32,
              "must match the RSP's 8-lane hi/lo pair");

// Four live channel lanes, packed without the four unused vector lanes. The
// RSP loads these with LDV into lanes 0-3. Values use this compact shape too:
// expanding them to the vector unit's 8-lane shape in DMEM is cheaper than
// making the VR4300 stage, retain, and write back four dead lanes.
struct N64AudioRspEffectPair {
    int16_t hi[4];
    uint16_t lo[4];
};
static_assert(sizeof(N64AudioRspEffectPair) == 16,
              "must match the RSP's compact four-lane effect plane");

struct N64AudioRspChunk {
    N64AudioRspEffectPair *value;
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

// Descriptor for the time-vector oscillator command under development. The
// RSP spends all eight lanes on consecutive samples of one live voice and
// scatters directly into the fused chain's DMEM sample plane. The CPU still
// owns phase advancement and note validity.
struct N64AudioRspOscillatorLane {
    fixed16_t phi;
    fixed16_t dphi;
    fixed16_t gain;
    uint8_t instrument;
    uint8_t filters;
    // Zero selects CPU fallback; a non-zero value selects the whole chunk.
    // The CPU reconstructs short prefixes before queueing so the inner RSP
    // loop needs only one static lane predicate.
    uint8_t samples;
    uint8_t reserved;
};
static_assert(sizeof(N64AudioRspOscillatorLane) == 16,
              "oscillator lane descriptor must remain DMA-friendly");

// Exact per-sample inputs for an effect-driven stateless oscillator. The
// admitted waveforms consume only frac(phi), and custom-instrument gain is
// non-negative and below 1.0, so the observed low halves preserve every bit.
struct N64AudioRspOscillatorVariableLane {
    uint16_t phase[32];
    uint16_t gain[32];
};
static_assert(sizeof(N64AudioRspOscillatorVariableLane) == 128,
              "variable oscillator lane must fit one compact DMA");

// Constant effect gains for a steady oscillator lane. The fused command
// scatters these into the selected channel after each compact effect-plane
// DMA, avoiding one CPU staging write per active plane and sample.
struct N64AudioRspOscillatorEffects {
    fixed16_t reverb1;
    fixed16_t reverb2;
    fixed16_t damp1;
    fixed16_t damp2;
};
static_assert(sizeof(N64AudioRspOscillatorEffects) == 16,
              "oscillator effect sidecar must remain DMA-friendly");

// Whole-fill event renderer lifecycle. These are no-ops unless the gated
// FAKE08_AUDIO_RSP_EVENTS build is selected. Begin reserves the RSP-only
// planes for this fill; submit records each chunk instead of immediately
// queueing the fused tail; fill_end queues one event pass followed by every
// recorded tail command.
void n64_audio_rsp_event_fill_begin(size_t frames);
bool n64_audio_rsp_event_wait();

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
                                void *out, bool oscillatorStage = false);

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

// Pipelined form used by the live path. Queue up to one block per channel,
// continue CPU/front-half work, then wait once at the next chunk boundary.
bool n64_audio_rsp_queue_waveform(int slot, fixed16_t phi, fixed16_t dphi,
                                  uint8_t instrument, uint8_t filters,
                                  size_t count);
bool n64_audio_rsp_wait_waveform(int slot, fixed16_t *out, size_t count);

// Fused path: generate one selected voice directly in the RSP's
// SYNTH_MIX_BUFFER, then let n64_audio_rsp_submit_chunk consume that DMEM
// plane. Other simultaneous voices remain in the CPU fallback plane.
bool n64_audio_rsp_queue_oscillator_stage(
    const N64AudioRspOscillatorLane lanes[4], size_t count,
    N64AudioRspEffectPair *fallbackStage,
    const N64AudioRspOscillatorEffects *constantEffects = nullptr,
    const N64AudioRspOscillatorVariableLane *variableLanes = nullptr);

// Chunk-level execution policy for oscillator candidates. The shared audio
// sequencer produces four lane descriptions without caring whether the live
// backend can consume all of them. This helper owns the N64-specific choice:
// it reconstructs short, unsupported, or contended lanes into the compact CPU
// fallback plane, restores any skipped constant-effect samples, and queues the
// lanes accepted by the current RSP command.
//
// Keeping this policy out of Audio::FillAudioBufferFixed is intentional. A
// cart with no supported lanes still benefits from contiguous CPU span
// rendering without pulling RSP candidate/selection policy through the
// VR4300's direct-mapped I-cache on every channel-sample.
struct N64AudioRspOscillatorStageResult {
    bool queued;
    uint8_t lanes;
    uint16_t samples;
};

N64AudioRspOscillatorStageResult
n64_audio_rsp_prepare_oscillator_stage(
    N64AudioRspOscillatorLane lanes[4], size_t count,
    uint8_t rspEligibleMask, N64AudioRspChunk &chunk,
    int constantEffectLane,
    const N64AudioRspOscillatorEffects *constantEffects,
    const N64AudioRspOscillatorVariableLane *variableLanes = nullptr);
