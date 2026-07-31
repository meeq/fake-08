//
//  ZEPTO-8 — Fantasy console emulator
//
//  Copyright © 2016—2020 Sam Hocevar <sam@hocevar.net>
//
//  This program is free software. It comes without any warranty, to
//  the extent permitted by applicable law. You can redistribute it
//  and/or modify it under the terms of the Do What the Fuck You Want
//  to Public License, Version 2, as published by the WTFPL Task Force.
//  See http://www.wtfpl.net/ for more details.
//

#pragma once

#include <cstdint>

#include "fixedpoint.h"

namespace z8
{

// Synth parameters for waveform generation
struct synth_param
{
    uint8_t instrument = 0;
    bool custom = false;
    uint8_t filters = 0;
    uint8_t key = 0;
    float freq = 0;
    float volume = 0;
    float phi = 0;
    float last_advance = 0;
    float last_sample = 0;
    bool is_music = false;
};

// Fixed-point mirror of synth_param, used by synth::waveform_fixed (the
// RSP-oracle path -- see fixedpoint.h).
struct fixed_synth_param
{
    uint8_t instrument = 0;
    bool custom = false;
    uint8_t filters = 0;
    uint8_t key = 0;
    fixed16_t freq = 0;
    fixed16_t volume = 0;
    fixed16_t phi = 0;
    fixed16_t last_advance = 0;
    fixed16_t last_sample = 0;
    // Noise-only invariants. PICO-8 colors noise by both pitch and note volume;
    // keeping the derived scale/gain here avoids rebuilding them every sample
    // for the overwhelmingly common steady-note case.
    fixed16_t noise_phi_delta = INT32_MIN;
    fixed16_t noise_scale = 0;
    uint8_t noise_gain_key = 0xff;
    fixed16_t noise_gain_term = 0;
    bool is_music = false;
};

//
// A waveform generator
//

class synth
{
public:
    enum
    {
        INST_TRIANGLE   = 0, // Triangle signal
        INST_TILTED_SAW = 1, // Slanted triangle
        INST_SAW        = 2, // Sawtooth
        INST_SQUARE     = 3, // Square signal
        INST_PULSE      = 4, // Asymmetric square signal
        INST_ORGAN      = 5, // Some triangle stuff again
        INST_NOISE      = 6,
        INST_PHASER     = 7,
    };

    static float waveform(synth_param &params);
    static fixed16_t waveform_fixed(fixed_synth_param &params);

    // INST_NOISE draws from a PRNG whose state persists between calls, so a
    // test that wants byte-exact output has to be able to put that state back
    // where it started. Without this, one fixture's noise consumption shifts
    // every later fixture's samples and the expected values become an artifact
    // of the test order.
    static void seed_noise_fixed(uint32_t seed);

private:
    static fixed16_t waveform_phaser_fixed(fixed_synth_param &params,
                                           fixed16_t advance, fixed16_t t,
                                           bool buzz);
};

} // namespace z8
