//
//  ZEPTO-8 — Fantasy console emulator
//
//  Copyright © 2017—2020 Sam Hocevar <sam@hocevar.net>
//
//  This program is free software. It comes without any warranty, to
//  the extent permitted by applicable law. You can redistribute it
//  and/or modify it under the terms of the Do What the Fuck You Want
//  to Public License, Version 2, as published by the WTFPL Task Force.
//  See http://www.wtfpl.net/ for more details.
//

#include "Audio.h"

#include <cmath>     // std::fabs, std::fmod, std::exp2
#include <cstdlib>   // rand

namespace z8
{

// Simple random function returning float in range [-1, 1]
static float rand_float()
{
    return ((float)rand() / (float)RAND_MAX) * 2.0f - 1.0f;
}

// PHASER sums two triangles at slightly different frequencies. The detuning was
// measured against real PICO-8 0.2.7 at every one of the 64 sfx pitches, by
// recording its own audio output and extracting the beat rate three independent
// ways (Hilbert-envelope zero crossings, envelope autocorrelation, and FFT
// dual-peak) that agree to better than 0.1% on every key.
//
// The beat rate is not a smooth function of pitch. At all 64 keys it lands on an
// exact integer multiple of 22050/65536 Hz = 0.33645630 Hz -- PICO-8's mix rate
// over a 16-bit phase accumulator, i.e. one increment LSB per sample. Both
// oscillators evidently step by a whole number of LSBs, so the difference of
// their frequencies is quantized to that grid as well: keys 0-4 all beat at
// exactly 2 LSB, keys 5-11 all at exactly 3, and so on up to 58 at key 63. No
// monotonic function of pitch can repeat one value across seven consecutive
// semitones, so this has to be tabled -- and since the sfx pitch field is a
// 6-bit integer, 64 entries is the entire domain and the table is exact rather
// than a sampling of some curve. RMS residual across the 64 keys is 0.045% of
// one LSB, worst case 0.2%.
//
// The (N-1)/N ratio that this quantizes is consistent with a monotonic N rising
// from about 98 to about 128 across the range -- which is what the comment that
// used to stand here guessed ("97 for c0 and 127 for c5"). But no constant N
// fits (the per-key intervals implied by the 64 beat rates have empty
// intersection), and N is not recoverable from a quantized beat rate anyway:
// any formula for it would still have to be re-quantized to reproduce what
// PICO-8 actually emits. The measured grid positions are the ground truth.
//
// This replaces a hardcoded N = 110, which was right only around c2 and put the
// beat rate out by up to ~24% low down.
static uint8_t const phaser_beat_lsb[64] =
{
     2,  2,  2,  2,  2,  3,  3,  3,  3,  3,  3,  3,  4,  4,  4,  4,
     4,  5,  5,  5,  5,  6,  6,  6,  7,  7,  7,  8,  8,  9,  9, 10,
    10, 11, 11, 12, 13, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23,
    25, 26, 28, 29, 31, 33, 35, 37, 39, 41, 44, 46, 49, 52, 55, 58,
};

// Tabled by key: the per-sample path does one load, not an exp2 and a divide.
static float phaser_ratio(int key)
{
    static float lut[64];
    static bool initialized = false;
    if (!initialized)
    {
        for (int k = 0; k < 64; ++k)
        {
            // Same 12-TET frequency the primary oscillator runs at (this is
            // key_to_freq in Audio.cpp; the two must agree or the beat rate
            // comes out scaled).
            float const freq = 440.f * std::exp2(((float)k - 33.f) / 12.f);
            float const beat = (float)phaser_beat_lsb[k] * (22050.f / 65536.f);
            lut[k] = 1.f - beat / freq;
        }
        initialized = true;
    }
    return lut[key & 63];
}

// Fixed-point mirror, tabled by key so the per-sample path does no float work.
// Derived from phaser_ratio above rather than restated, so the two engines
// cannot drift apart.
//
// Rounded, not truncated: the ratio sits just under 1.0, so Q16.16's quantum is
// 0.0015% of the ratio but ~0.15% of the (1 - ratio) detuning that actually sets
// the beat rate. Truncating always shortens the ratio and so always overshoots
// the beat, by up to 0.199% measured against all 64 recorded rates; rounding
// makes the error two-sided and bounds it at 0.10%. That is the precision floor
// of Q16.16 here, and it is far below audibility -- 0.1% of a ~1 Hz beat is a
// drift of one cycle over several minutes -- but it is a real bound and worth
// naming rather than leaving as an accident of the conversion helper.
static fixed16_t phaser_ratio_fixed(int key)
{
    static fixed16_t lut[64];
    static bool initialized = false;
    if (!initialized)
    {
        for (int k = 0; k < 64; ++k)
            lut[k] = (fixed16_t)(phaser_ratio(k) * (float)FIXED16_ONE + 0.5f);
        initialized = true;
    }
    return lut[key & 63];
}

// PICO-8's noise oscillator changes color with note volume, not just output
// amplitude. These seven scale factors were measured from one-second native
// 22050 Hz captures of real PICO-8 0.2.7 at key 1, using lag-1 correlation to
// recover the one-pole scale. The matching gain factors keep stationary RMS
// constant as that pole moves; real PICO-8 likewise stays almost perfectly
// linear in note volume while its high-frequency content changes.
//
// This matters audibly in ld45: its title SFX is key 1, volume 2. Treating it
// like volume 7 puts roughly 2.5x too much sample-to-sample high-frequency
// energy into the signal, heard as a steady hiss.
static float const noise_scale_by_volume[8] = {
    0.0f, 0.3832955f, 0.4403234f, 0.4810862f,
    0.5429295f, 0.6173734f, 0.7411241f, 0.8047598f,
};
static float const noise_gain_by_volume[8] = {
    1.0f, 1.6083729f, 1.5012021f, 1.4366005f,
    1.3528864f, 1.2693528f, 1.1595284f, 1.1132278f,
};

static int noise_volume_index(float volume)
{
    int const index = (int)(volume * 7.0f + 0.5f);
    return index < 1 ? 1 : (index > 7 ? 7 : index);
}

static int noise_volume_index_fixed(fixed16_t volume)
{
    int const index = fixed16_to_int(
        fixed16_mul(volume, fixed16_from_int(7)) + FIXED16_ONE / 2);
    return index < 1 ? 1 : (index > 7 ? 7 : index);
}

float synth::waveform(synth_param &params)
{
    using std::fabs, std::fmod;

    float advance = params.phi;
    float t = fmod(advance, 1.f);
    float ret = 0.f;

    bool noiz = params.filters & 0x2;
    bool buzz = params.filters & 0x4;

    // Multipliers were measured from PICO-8 WAV exports. Waveforms are
    // inferred from those exports by guessing what the original formulas
    // could be.
    switch (params.instrument)
    {
        case INST_TRIANGLE:
            ret = 1.0f - fabs(4.f * t - 2.0f);
            if (buzz) {
                // seems to be averaged with a tilted saw
                static float const a = 0.875f;
                float bret = t < a ? 2.f * t / a - 1.f
                            : 2.f * (1.f - t) / (1.f - a) - 1.f;
                ret = ret * 0.75f + bret * 0.25f;
            }
            return ret * 0.5f;
        case INST_TILTED_SAW:
        {
            float a = buzz ? 0.975f : 0.875f;
            ret = t < a ? 2.f * t / a - 1.f
                        : 2.f * (1.f - t) / (1.f - a) - 1.f;
            return ret * 0.5f;
        }
        case INST_SAW:
            ret = (t < 0.5f ? t : t - 1.f);
            // slight offset looping on 2x period
            if (buzz) ret = ret * 0.83f - (fabs(fmod(advance, 2.f) - 1.0f) < 0.5 ? 0.085f : 0.0f);
            return 0.653f * ret;
        case INST_SQUARE:
            return t < (buzz ? 0.4f : 0.5f) ? 0.25f : -0.25f;
        case INST_PULSE:
            return t < (buzz ? 0.255f : 0.316f) ? 0.25f : -0.25f;
        case INST_ORGAN:
            ret = t < 0.5f ? 3.f - fabs(24.f * t - 6.f)
                           : 1.f - fabs(16.f * t - 12.f);
            if (buzz)
            {
                // add a cut on the first of the two triangles
                ret = t < 0.5f ? ret * 2.0f + 3.0f : ret;
                ret = (t < 0.5f && ret>-1.875f) ? ret * 0.2f - 1.0f : ret + 0.5f;
            }
            return ret / 9.f;
        case INST_NOISE:
        {
            //const float tscale = 22050 / key_to_freq(63);
            const float tscale = 8.858923f;
            int const volume_index = noise_volume_index(params.volume);
            float scale = (advance - params.last_advance) * tscale
                        * noise_scale_by_volume[volume_index];
            float new_sample = (params.last_sample + scale * rand_float()) / (1.0f + scale);
            
            float factor = 1.0f - params.key / 63.0f;
            ret = new_sample * 1.5f * (1.0f + factor * factor)
                * noise_gain_by_volume[volume_index];
                        
            if (noiz)
            {
                // sound a bit like a saw tooth but not quite
                ret *= 2.0f*(t < 0.5f ? t : t - 1.f);
            }

            params.last_advance = advance;
            params.last_sample = new_sample;

            return ret;
        }
        case INST_PHASER:
        {   // sum of two triangle waves with a slightly different frequency;
            // the ratio is pitch-dependent, see phaser_ratio above
            ret = 2.f - fabs(8.f * t - 4.f);
            ret += 1.f - fabs(4.f * fmod(advance * phaser_ratio(params.key), 1.f) - 2.f);
            if (buzz)
            {
                // original triangle has freq 1, 3, 5, 7, 9 ...
                // add waves at 2, 6, 10, 14
                ret += 0.25f - fabs(1.f * fmod(advance * 2.0f + 0.5f, 1.f) - 0.5f);
                // add waves at 4, 12, 20, 28
                ret += 0.125f - fabs(0.5f * fmod(advance * 4.0f, 1.f) - 0.25f);
            }
            return ret / 6.f;
        }
    }

    return 0.0f;
}

// Fixed-point mirror of rand_float(): a xorshift32 PRNG returning a Q16.16
// value in roughly [-1, 1). Only used by INST_NOISE below. Not seeded from
// the same stream as rand_float(), so noise-instrument output won't diff
// sample-for-sample against the float path -- expected and fine, since raw
// noise has no "correct" waveform to match, only a statistical envelope.
static uint32_t noise_rng_state = 0x1234567u;

static fixed16_t rand_fixed()
{
    noise_rng_state ^= noise_rng_state << 13;
    noise_rng_state ^= noise_rng_state >> 17;
    noise_rng_state ^= noise_rng_state << 5;
    return (fixed16_t)((int32_t)noise_rng_state >> 15);
}

void synth::seed_noise_fixed(uint32_t seed)
{
    // A xorshift32 cycle never reaches zero, so a zero seed would make the
    // generator output a constant and silently disable the noise instrument.
    noise_rng_state = seed ? seed : 0x1234567u;
}

// Every divisor below is a compile-time constant, and every one of them is
// multiplied by its reciprocal rather than divided by. That is not just a
// speed tweak: the RSP cannot divide at all, so this is the only form the
// ucode can reproduce -- and since reciprocal-multiply does not agree with
// division to the last bit (see fixed16_recip), the substitution has to be
// made here, in the oracle, or the two paths could never be compared
// sample-for-sample. The cost is a few parts per million of full scale;
// test/audiotests.cpp still measures this whole engine against the float one.
//
// INST_NOISE is the exception and still divides for real: its divisor is a
// runtime value, not a constant, so there is no reciprocal to precompute and
// no prospect of it moving to the RSP the same way.

// The tilted-saw curve, which INST_TILTED_SAW is and which INST_TRIANGLE's
// buzz variant averages itself with. Shared rather than written twice so the
// two cannot drift apart; `a` is where the rising edge gives way to the
// falling one, and both reciprocals are carried alongside it.
struct tilted_saw_shape
{
    fixed16_t a;
    fixed16_t recip_a;
    fixed16_t recip_one_minus_a;
};

static constexpr tilted_saw_shape make_tilted_saw(float a)
{
    return { fixed16_from_float(a),
             fixed16_recip(fixed16_from_float(a)),
             fixed16_recip(FIXED16_ONE - fixed16_from_float(a)) };
}

// 1/0.125 is 8.0 and 1/0.025 is ~40.0, so both of the falling-edge
// reciprocals are well over FIXED16_ONE -- fine for the RSP, see the
// integer/fraction split described in fixed16_recip.
static constexpr tilted_saw_shape tilted_saw_plain = make_tilted_saw(0.875f);
static constexpr tilted_saw_shape tilted_saw_buzz = make_tilted_saw(0.975f);

static fixed16_t tilted_saw_fixed(fixed16_t t, tilted_saw_shape const &shape)
{
    return t < shape.a
        ? fixed16_mul(fixed16_mul(fixed16_from_int(2), t), shape.recip_a) - FIXED16_ONE
        : fixed16_mul(fixed16_mul(fixed16_from_int(2), FIXED16_ONE - t), shape.recip_one_minus_a) - FIXED16_ONE;
}

static constexpr fixed16_t recip_of_nine = fixed16_recip(fixed16_from_int(9));
static constexpr fixed16_t recip_of_six = fixed16_recip(fixed16_from_int(6));

// Phaser is the only fixed waveform that can call another function: the
// first use initializes its 64-entry key-ratio table. Keeping that path in
// waveform_fixed makes GCC give *every* oscillator call a 120-byte frame and
// spill ten callee-save registers, even though the other seven instruments
// are leaves. It also expands their shared I$ footprint on the VR4300.
//
// The compiler emits this called helper just ahead of waveform_fixed; the N64
// front reservation accounts for it so the hot entry retains its measured
// cache color. ld45's replay census sees no phaser calls, but this remains the
// exact portable implementation for carts that use it.
fixed16_t synth::waveform_fixed(fixed_synth_param &params)
{
    fixed16_t advance = params.phi;
    fixed16_t t = fixed16_frac(advance);
    fixed16_t ret = 0;

    bool noiz = params.filters & 0x2;
    bool buzz = params.filters & 0x4;

    fixed16_t const half = fixed16_from_float(0.5f);

    switch (params.instrument)
    {
        case INST_TRIANGLE:
        {
            ret = FIXED16_ONE - fixed16_abs(fixed16_mul(fixed16_from_int(4), t) - fixed16_from_int(2));
            if (buzz) {
                // seems to be averaged with a tilted saw
                fixed16_t bret = tilted_saw_fixed(t, tilted_saw_plain);
                ret = fixed16_mul(ret, fixed16_from_float(0.75f)) + fixed16_mul(bret, fixed16_from_float(0.25f));
            }
            return fixed16_mul(ret, half);
        }
        case INST_TILTED_SAW:
        {
            ret = tilted_saw_fixed(t, buzz ? tilted_saw_buzz : tilted_saw_plain);
            return fixed16_mul(ret, half);
        }
        case INST_SAW:
        {
            ret = t < half ? t : t - FIXED16_ONE;
            // slight offset looping on 2x period
            if (buzz) {
                // fmod(advance, 2.f): 2.0 is a power-of-two multiple of the
                // Q16.16 grid, so masking is an exact modulo, not just frac.
                fixed16_t advance_mod2 = advance & ((FIXED16_ONE << 1) - 1);
                ret = fixed16_mul(ret, fixed16_from_float(0.83f));
                if (fixed16_abs(advance_mod2 - FIXED16_ONE) < half) ret -= fixed16_from_float(0.085f);
            }
            return fixed16_mul(fixed16_from_float(0.653f), ret);
        }
        case INST_SQUARE:
            return t < fixed16_from_float(buzz ? 0.4f : 0.5f) ? fixed16_from_float(0.25f) : fixed16_from_float(-0.25f);
        case INST_PULSE:
            return t < fixed16_from_float(buzz ? 0.255f : 0.316f) ? fixed16_from_float(0.25f) : fixed16_from_float(-0.25f);
        case INST_ORGAN:
        {
            bool first_half = t < half;
            ret = first_half
                ? fixed16_from_int(3) - fixed16_abs(fixed16_mul(fixed16_from_int(24), t) - fixed16_from_int(6))
                : FIXED16_ONE - fixed16_abs(fixed16_mul(fixed16_from_int(16), t) - fixed16_from_int(12));
            if (buzz)
            {
                // add a cut on the first of the two triangles
                ret = first_half ? fixed16_mul(ret, fixed16_from_int(2)) + fixed16_from_int(3) : ret;
                bool cut = first_half && ret > fixed16_from_float(-1.875f);
                ret = cut ? fixed16_mul(ret, fixed16_from_float(0.2f)) - FIXED16_ONE : ret + half;
            }
            return fixed16_mul(ret, recip_of_nine);
        }
        case INST_NOISE:
        {
            //const float tscale = 22050 / key_to_freq(63);
            static fixed16_t const tscale = fixed16_from_float(8.858923f);
            fixed16_t const phi_delta = advance - params.last_advance;
            if (phi_delta != params.noise_phi_delta) {
                params.noise_phi_delta = phi_delta;
                int const volume_index =
                    noise_volume_index_fixed(params.volume);
                // Calibrated independently to the same captures as the float
                // table. A direct Q16 conversion is not enough here: fixed's
                // integer PRNG/divide have a slightly different lag-1
                // correlation, which was still audible on ld45 at volume 2.
                static fixed16_t const scale_by_volume[8] = {
                    0, 20598, 23663, 25853, 29176, 33177, 39827, 43248,
                };
                params.noise_scale = fixed16_mul(
                    fixed16_mul(phi_delta, tscale),
                    scale_by_volume[volume_index]);
            }
            fixed16_t const scale = params.noise_scale;
            fixed16_t new_sample = fixed16_div(params.last_sample + fixed16_mul(scale, rand_fixed()), FIXED16_ONE + scale);

            if (params.key != params.noise_gain_key) {
                int const volume_index =
                    noise_volume_index_fixed(params.volume);
                fixed16_t const factor = FIXED16_ONE
                    - fixed16_div(fixed16_from_int(params.key),
                                  fixed16_from_int(63));
                // Paired with scale_by_volume: keep stationary noise energy
                // constant while moving the pole to PICO-8's measured color.
                static fixed16_t const gain_by_volume[8] = {
                    FIXED16_ONE, 116346, 108586, 103908,
                    97846, 91796, 83841, 80487,
                };
                params.noise_gain_key = params.key;
                params.noise_gain_term = fixed16_mul(
                    FIXED16_ONE + fixed16_mul(factor, factor),
                    gain_by_volume[volume_index]);
            }
            ret = fixed16_mul(
                fixed16_mul(new_sample, fixed16_from_float(1.5f)),
                params.noise_gain_term);

            if (noiz)
            {
                // sound a bit like a saw tooth but not quite
                fixed16_t saw = t < half ? t : t - FIXED16_ONE;
                ret = fixed16_mul(ret, fixed16_mul(fixed16_from_int(2), saw));
            }

            params.last_advance = advance;
            params.last_sample = new_sample;

            return ret;
        }
        case INST_PHASER:
            return waveform_phaser_fixed(params, advance, t, buzz);
    }

    return 0;
}

__attribute__((noinline))
fixed16_t synth::waveform_phaser_fixed(fixed_synth_param &params,
                                       fixed16_t advance, fixed16_t t,
                                       bool buzz)
{
    // Sum of two triangle waves with a slightly different frequency.
    fixed16_t ret = fixed16_from_int(2)
        - fixed16_abs(fixed16_mul(fixed16_from_int(8), t)
                      - fixed16_from_int(4));

    fixed16_t const t2 = fixed16_frac(
        fixed16_mul(advance, phaser_ratio_fixed(params.key)));
    ret += FIXED16_ONE
        - fixed16_abs(fixed16_mul(fixed16_from_int(4), t2)
                      - fixed16_from_int(2));

    if (buzz)
    {
        fixed16_t const half = fixed16_from_float(0.5f);
        // Original triangle has freq 1, 3, 5, 7, 9 ...; add waves at
        // 2, 6, 10, 14 and at 4, 12, 20, 28.
        fixed16_t const t3 = fixed16_frac(
            fixed16_mul(advance, fixed16_from_int(2)) + half);
        ret += fixed16_from_float(0.25f) - fixed16_abs(t3 - half);
        fixed16_t const t4 = fixed16_frac(
            fixed16_mul(advance, fixed16_from_int(4)));
        ret += fixed16_from_float(0.125f)
            - fixed16_abs(fixed16_mul(half, t4)
                          - fixed16_from_float(0.25f));
    }
    return fixed16_mul(ret, recip_of_six);
}

} // namespace z8

#if defined(__N64__) && !defined(FAKE08_AUDIO_DETAIL_PROBE)
// Complete the cache-color sweep window opened by
// n64_audio_icache_color_pad() at the end of Audio.o.  The two reservations
// have a constant combined size, so changing the front pad moves synth.o in
// the I$ without also moving later text/data through the D$. 17236 is
// deliberate: it absorbs the cold-phaser split's net text shrink in addition
// to the steady-note section growth, arpeggio spacer, smaller fade path, and
// compact state helper; the cold initializer below occupies the remainder.
// The complete window is still exactly one 16 KiB cache period larger than the
// historical 888-byte-only layout.
// Thus the swept waveform and every downstream text/data section retain their
// measured cache colors.
#ifndef FAKE08_AUDIO_ICACHE_PAD
#if defined(FAKE08_AUDIO_OSC_KERNEL)
#define FAKE08_AUDIO_ICACHE_PAD 9632
#else
#define FAKE08_AUDIO_ICACHE_PAD 9760
#endif
#endif
#if defined(FAKE08_AUDIO_OSC_KERNEL)
// FillAudioBufferFixed grows by one 128-byte link quantum when the oscillator
// continuation is present. Reducing both the front pad (above) and the whole
// complementary window by that quantum keeps waveform_fixed and all later
// text/data at their pre-continuation addresses.
#define FAKE08_AUDIO_ICACHE_WINDOW 17108
#else
#define FAKE08_AUDIO_ICACHE_WINDOW 17236
#endif
#define FAKE08_AUDIO_PAD_STRING_INNER(x) #x
#define FAKE08_AUDIO_PAD_STRING(x) FAKE08_AUDIO_PAD_STRING_INNER(x)
extern "C" __attribute__((noinline, used))
void n64_audio_icache_color_tail() {
    __asm__ volatile(
        // The cold arpeggio initializer below occupies the 0xe0-byte slot
        // removed here (including link alignment), so later text/data do not
        // move. The 0xa0 constant adjustment combines with the default pad's
        // +0x40 compensation for Audio.o's smaller fill body and section
        // alignment to reserve the helper's full 0xe0-byte link slot.
        ".space (" FAKE08_AUDIO_PAD_STRING(FAKE08_AUDIO_ICACHE_WINDOW) " - "
        FAKE08_AUDIO_PAD_STRING(FAKE08_AUDIO_ICACHE_PAD) ")\n"
        ".global n64_audio_icache_color_tail_end\n"
        "n64_audio_icache_color_tail_end:\n");
}
#undef FAKE08_AUDIO_PAD_STRING
#undef FAKE08_AUDIO_PAD_STRING_INNER
#undef FAKE08_AUDIO_ICACHE_WINDOW
#endif

// Rare arpeggio-note initialization is deliberately kept out of Audio.cpp's
// hot state/update cluster. The selected phase changes at no more than 60 Hz;
// the per-sample path can reuse these three otherwise-dead memo fields until
// the next integer threshold.
#if defined(__N64__)
extern "C" fixed16_t n64_audio_key_to_freq_fixed(int key);
#define ARP_INIT_ATTR __attribute__((noinline, optimize("Os"), aligned(1)))
#else
#define ARP_INIT_ATTR __attribute__((noinline))
#endif

extern "C" ARP_INIT_ATTR
void init_arp_cache(const struct sfx& sfx_data,
                    sfx_note_cache& memo,
                    int note_id, fixed16_t offset)
{
    // The four possible m*7.5 values are integral. Spell them directly so
    // N64 needs neither a float conversion nor a new .sdata constant.
    int const m75_int = memo.speed <= 8
        ? (memo.fx == FX_ARP_FAST ? 60 : 30)
        : (memo.fx == FX_ARP_FAST ? 30 : 15);
    // m75 is an integer, so fixed16_mul(m75<<16, offset) is exactly this
    // ordinary product. The note rebuild keeps offset within PICO-8's 32-note
    // domain, making the product comfortably fit in signed 32 bits.
    fixed16_t const numerator = m75_int * offset;
    int const n = numerator / memo.offset_per_second;
    int const arp_note = (note_id & ~3) | (n & 3);
    memo.base_freq = m75_int;
#if defined(__N64__)
    memo.freq =
        n64_audio_key_to_freq_fixed(sfx_data.notes[arp_note].getKey());
#else
    memo.freq = fixed16_from_float(
        440.f * std::exp2(((float)sfx_data.notes[arp_note].getKey() - 33.f)
                         / 12.f));
#endif
    // Smallest offset for which m75_int*offset reaches the next quotient.
    // This ceil-div is paid only at a phase transition, not per sample.
    int const next_numerator = (n + 1) * memo.offset_per_second;
    memo.phi_step = (next_numerator + m75_int - 1) / m75_int;
}

#undef ARP_INIT_ATTR
