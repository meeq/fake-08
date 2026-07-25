#pragma once

#include <cstddef>

#include "../../../source/filter.h"
#include "../../../source/fixedpoint.h"

class Audio;

// N64-only RSP-backed audio fill path (see rsp_synth.S). n64_audio_rsp_init
// registers the ucode overlay and runs the bit-exactness checks;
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
// `value`, `damp1` and `damp2` are [sample][channel]; `out` receives `len`
// packed stereo frames. f1/f2 are only read, to seed the filter state the
// first time; the RSP owns it from then until n64_audio_rsp_fill_end.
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
