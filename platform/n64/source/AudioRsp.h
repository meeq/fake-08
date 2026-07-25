#pragma once

#include <cstddef>

#include "../../../source/filter.h"
#include "../../../source/fixedpoint.h"

class Audio;

// N64-only RSP-backed audio fill path (see rsp_synth.S). n64_audio_rsp_init
// registers the ucode overlay; n64_audio_rsp_fill_buffer is the per-callback
// entry point that eventually replaces Audio::FillAudioBuffer on this
// platform (see vm.cpp's __N64__ gate).
//
// Scaffolding stage: the ucode is a no-op passthrough (DMA in, DMA out
// unchanged) -- this proves the rspq_overlay_register/rspq_write/DMA/vm.cpp
// hook plumbing end-to-end before any real synth math (oscillator, reverb,
// biquad filter -- see Audio::FillAudioBufferFixed) moves into RSP asm.
void n64_audio_rsp_init();
void n64_audio_rsp_fill_buffer(Audio *audio, void *audioBuffer, size_t offset, size_t size);

// Shadow validation of the RSP filter+mix chain against the live CPU path.
//
// Audio::FillAudioBufferFixed calls these while doing its normal work: the
// per-sample hook records the value entering the dampen filters (plus the two
// dampen amounts, which vary per sample during a fade), and the verify hook
// re-runs that captured block through the RSP and diffs the result against
// what the CPU produced. Nothing is replaced -- the CPU output is still what
// plays -- so this is free of behavioural risk, and unlike the synthetic tests
// it runs on real cart audio: real coefficients, real fades, real clipping.
//
// The point is to find where the RSP chain is *not* yet a valid substitute
// before anything depends on it being one.
void n64_audio_rsp_shadow_sample(int chan, size_t index, fixed16_t value,
                                 fixed16_t damp1, fixed16_t damp2,
                                 const z8::filter *f1, const z8::filter *f2);
void n64_audio_rsp_shadow_verify(const void *cpuOutput, size_t size);
