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

#include "fixedpoint.h"

namespace z8
{

//
// Biquad filter
//

class filter
{
public:
    enum class type
    {
        lpf, hpf, lowshelf, highshelf
    };

    filter() = default;
    filter(type t, float freq, float q, float gain);

    void init(type t, float freq, float q, float gain);
    float run(float input);
    fixed16_t run_fixed(fixed16_t input);

    float c1 = 0, c2 = 0, c3 = 0, c4 = 0, c5 = 0;
    float linput = 0;
    float llinput = 0;
    float loutput = 0;
    float lloutput = 0;

    // Fixed-point mirror of c1..c5/linput../loutput.., quantized once in
    // init() alongside the float coefficients (see fixedpoint.h).
    fixed16_t fc1 = 0, fc2 = 0, fc3 = 0, fc4 = 0, fc5 = 0;
    fixed16_t flinput = 0;
    fixed16_t fllinput = 0;
    fixed16_t floutput = 0;
    fixed16_t flloutput = 0;
};

} // namespace z8

