#pragma once

#include <cstdint>

// Q16.16 fixed-point helpers used by the fixed-point audio synth oracle
// (synth.cpp/filter.cpp/Audio.cpp's *_fixed functions). This exists to
// validate a future RSP synth ucode: RSP has no FPU (see rsp_mixer.S), so
// PICO-8's fmod/floor/exp2-based synth math has to be reformulated in
// integer fixed-point before it can be ported to RSP assembly. This CPU-side
// fixed-point path is checked against the existing float implementation
// (see test/audiotests.cpp) before any RSP asm is written, and then becomes
// the reference the RSP asm itself gets checked against.
//
// One format is used throughout (phase/offset/time/frequency/volume/sample
// values) rather than switching representations mid-pipeline: 16 integer
// bits gives ample headroom over every value that appears here (note
// offsets top out around 32, transient waveform values before final
// clamping can reach ~3.0), so there's no risk of the overflow bookkeeping
// that a tighter format (e.g. Q1.15) would require at every stage.
using fixed16_t = int32_t;

constexpr int32_t FIXED16_SHIFT = 16;
constexpr fixed16_t FIXED16_ONE = 1 << FIXED16_SHIFT;

// constexpr so that reciprocals derived from these (see fixed16_recip below)
// are compile-time constants rather than static-init work.
constexpr fixed16_t fixed16_from_float(float v) { return (fixed16_t)(v * FIXED16_ONE); }
constexpr fixed16_t fixed16_from_double(double v) { return (fixed16_t)(v * FIXED16_ONE); }
inline float fixed16_to_float(fixed16_t v) { return (float)v / (float)FIXED16_ONE; }
constexpr fixed16_t fixed16_from_int(int32_t v) { return v << FIXED16_SHIFT; }

// Extracts the integer part, i.e. floor(). Only valid for non-negative v
// (every domain this is used in -- note offsets/time/phase -- never goes
// negative), since a plain arithmetic shift floors rather than truncating
// toward zero for negative inputs.
inline int32_t fixed16_to_int(fixed16_t v) { return v >> FIXED16_SHIFT; }

// Extracts the integer part truncating toward zero, matching C++'s
// float->int cast semantics. Used only where negative values are possible
// (the final sample-domain conversions in Audio::FillAudioBufferFixed).
inline int32_t fixed16_trunc(fixed16_t v) { return v >= 0 ? (v >> FIXED16_SHIFT) : -((-v) >> FIXED16_SHIFT); }

inline fixed16_t fixed16_mul(fixed16_t a, fixed16_t b) { return (fixed16_t)(((int64_t)a * (int64_t)b) >> FIXED16_SHIFT); }
inline fixed16_t fixed16_div(fixed16_t a, fixed16_t b) { return (fixed16_t)(((int64_t)a << FIXED16_SHIFT) / b); }

// Q16.16 reciprocal of a positive Q16.16 divisor: the constant to multiply
// by instead of dividing. Rounded to nearest, so the residual error is
// centred rather than biased one way. (Only meaningful for positive v, which
// covers every divisor in this engine.)
//
// This exists because the RSP has no divide instruction at all -- not
// vector, not scalar -- so any division that is meant to move into ucode has
// to become a multiply by a precomputed reciprocal first. That substitution
// is NOT bit-neutral: fixed16_div(FIXED16_ONE, fixed16_from_int(9)) truncates
// to 7281, while multiplying by fixed16_recip(fixed16_from_int(9)) == 7282
// gives 7282. So the oracle itself has to adopt the reciprocal form wherever
// the RSP is expected to reproduce it exactly, or the two paths could never
// agree sample for sample and the ucode would have nothing to check itself
// against (see synth.cpp's waveform_fixed).
//
// A reciprocal is larger than FIXED16_ONE whenever the divisor is below 1.0,
// which looks like it would put it out of reach of the RSP's 16-bit vector
// multiplier. It doesn't, because splitting r into integer and fractional
// parts is exact:
//
//     fixed16_mul(v, r) == (r >> 16) * v + fixed16_mul(v, r & 0xFFFF)
//
// The integer part contributes a whole number of Q16.16 units, so it passes
// through the truncation untouched. Both halves are things the vector unit
// can do, which means an arbitrarily large reciprocal is still reproducible
// bit-for-bit -- INST_TILTED_SAW's buzz variant needs 1/0.025, about 40.0,
// and still lands exactly.
constexpr fixed16_t fixed16_recip(fixed16_t v) { return (fixed16_t)((((int64_t)1 << (FIXED16_SHIFT * 2)) + v / 2) / v); }

// Divides a Q16.16 value by a plain (non-fixed-point) integer, e.g. a sample
// rate or speed constant. Two things fixed16_div can't do here: some of these
// divisors don't fit fixed16_from_int (183*255 and 44100 both overflow the
// left-shift-by-16 that fixed16_from_int does), and even when they fit,
// pre-quantizing a small reciprocal like 1/22050 into Q16.16 before
// multiplying would truncate it to ~2-3 raw units -- tens of percent of
// relative error. Dividing the (already full-precision) numerator directly
// by the plain integer sidesteps both problems.
//
// Rounds to nearest (rather than truncating toward zero) because this is
// used every sample for phase accumulation (phi += fixed16_div_int(freq,
// rate_denom)): plain truncation discards up to ~1 LSB *every call* in the
// same direction, and that systematic bias compounds over hundreds of
// thousands of samples into multiple whole cycles of phase drift -- which
// then looks like a completely uncorrelated waveform next to the float
// engine's output, even though the frequency itself is correct. Rounding to
// nearest turns that into a zero-mean error that doesn't accumulate.
inline fixed16_t fixed16_div_int(fixed16_t a, int32_t n) {
    int64_t num = (int64_t)a;
    int64_t half_n = n / 2;
    return (fixed16_t)(num >= 0 ? (num + half_n) / n : -((-num + half_n) / n));
}

// Same rounded result for a known non-negative numerator, without promoting
// it to int64_t. This matters on the VR4300: the generic helper emits `ddiv`,
// while the oscillator-frequency domain fits comfortably in signed 32 bits
// and can use the substantially cheaper 32-bit `divu`. Callers must also know
// that a + n/2 fits in uint32_t; the audio frequency/fade domains leave ample
// headroom.
inline fixed16_t fixed16_div_int_positive(fixed16_t a, uint32_t n) {
    return (fixed16_t)(((uint32_t)a + n / 2u) / n);
}

// Fractional part of a non-negative Q16.16 value -- the fixed-point
// equivalent of fmod(v, 1.0) for v >= 0, which is the only case this
// codebase's synth math ever needs (phase/offset accumulators only ever
// grow from a non-negative start).
inline fixed16_t fixed16_frac(fixed16_t v) { return v & (FIXED16_ONE - 1); }

// General fmod(a, b) for non-negative a and positive b, where b isn't
// necessarily a power of two (e.g. SFX loop-range wraparound) -- so the
// fixed16_frac bitmask shortcut doesn't apply.
inline fixed16_t fixed16_fmod(fixed16_t a, fixed16_t b) { return a - fixed16_mul(fixed16_from_int(fixed16_to_int(fixed16_div(a, b))), b); }

inline fixed16_t fixed16_abs(fixed16_t v) { return v < 0 ? -v : v; }
inline fixed16_t fixed16_lerp(fixed16_t a, fixed16_t b, fixed16_t t) { return a + fixed16_mul(b - a, t); }
inline fixed16_t fixed16_clamp(fixed16_t v, fixed16_t lo, fixed16_t hi) { return v < lo ? lo : (v > hi ? hi : v); }
