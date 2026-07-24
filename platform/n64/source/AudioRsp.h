#pragma once

#include <cstddef>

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
