#include "AudioRsp.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

#include <libdragon.h>

#include "../../../source/Audio.h"
#include "../../../source/filter.h"
#include "../../../source/fixedpoint.h"
#include "../../../source/synth.h"

DEFINE_RSP_UCODE(rsp_synth);

#if !defined(FAKE08_AUDIO_DETAIL_PROBE)
extern "C" void n64_audio_icache_color_pad();
#endif

namespace {
    uint32_t s_synthOverlayId = 0;

    // A/B harness: run the float engine alongside the fixed one and time both.
    // The fixed path was written as an RSP oracle, not as a speed-up, yet it
    // is what this platform ships, and nothing had ever checked which of the
    // two is actually cheaper on a VR4300 -- the fixed one leans on 64-bit
    // integer divides (~69 cycles each) where the float one has a hardware FPU.
    //
    // Answer, measured with music playing: the two are within ~15% of each
    // other and which one wins depends on the build. Two builds that differed
    // only in code the float engine never executes reported it at 33.7ms and
    // then 29.3ms per fill -- this loop is sensitive enough to I-cache layout
    // that the between-engine difference is smaller than the between-build
    // noise. So: no reason to switch engines, and no way to justify one from
    // absolute timings taken across separate builds. Left in place, off, since
    // re-answering it after a real change costs one flag -- though note it is
    // no longer engine-vs-engine, since the fixed side now dispatches its back
    // half to the RSP rather than running it.
    constexpr bool kCompareFloatPath = false;

    // Sized for the largest buffer audio_get_buffer_length() can hand back at
    // kAudioSampleRate (see N64Host.cpp); the harness asserts rather than
    // silently truncating.
    constexpr size_t kMaxAudioFrames = 2048;
    alignas(8) uint32_t s_floatScratchBuffer[kMaxAudioFrames];

    // Layout must match rsp_synth.S's SynthCmd_TestFixedMul/TESTMUL_BUFFER:
    // 8 lanes, hi half (signed) then lo half (unsigned) of each Q16.16 value.
    struct TestMulBuffer {
        int16_t hi[8];
        uint16_t lo[8];
    };
    static_assert(sizeof(TestMulBuffer) == 32, "must match RSP TESTMUL_BUFFER layout");
    alignas(16) TestMulBuffer s_testMulInput;
    alignas(16) TestMulBuffer s_testMulOutput;

    // One-shot validation that the RSP vector unit can compute fixed16_mul
    // bit-exact against the CPU oracle (see fixedpoint.h) before any real
    // waveform/filter math gets ported to RSP asm -- see rsp_synth.S's
    // SynthCmd_TestFixedMul for the vmudn+vmadh idiom this exercises, lifted
    // from libdragon's own rsp_opus_comb.inc.
    void n64_audio_rsp_test_fixed_mul() {
        // Reciprocal of 9 in Q16.16 (round(65536/9)) -- matches the constant
        // baked into SynthCmd_TestFixedMul, and the ORGAN instrument's
        // runtime divide-by-9 this idiom is meant to replace (synth.cpp).
        constexpr fixed16_t kReciprocalOf9 = 7282;
        static constexpr fixed16_t kTestValues[8] = {
            FIXED16_ONE,
            -FIXED16_ONE,
            FIXED16_ONE / 2,
            -FIXED16_ONE / 2,
            FIXED16_ONE * 2,
            -FIXED16_ONE * 3,
            12345,
            -54321,
        };

        for (int i = 0; i < 8; i++) {
            s_testMulInput.hi[i] = (int16_t)(kTestValues[i] >> 16);
            s_testMulInput.lo[i] = (uint16_t)(kTestValues[i] & 0xFFFF);
        }
        // Both buffers are flushed *before* the RSP runs, not after. For the
        // input that's obvious (the RSP DMAs out of RDRAM, bypassing the
        // cache); for the output it's just as necessary, and for a subtler
        // reason -- see n64_audio_rsp_test_waveforms below.
        data_cache_hit_writeback_invalidate(&s_testMulInput, sizeof(s_testMulInput));
        data_cache_hit_writeback_invalidate(&s_testMulOutput, sizeof(s_testMulOutput));

        rspq_highpri_begin();
        rspq_write(s_synthOverlayId, 1,
            PhysicalAddr(&s_testMulInput),
            PhysicalAddr(&s_testMulOutput));
        rspq_highpri_end();
        rspq_highpri_sync();

        int failures = 0;
        for (int i = 0; i < 8; i++) {
            fixed16_t actual = ((int32_t)s_testMulOutput.hi[i] << 16) | (uint32_t)s_testMulOutput.lo[i];
            fixed16_t expected = fixed16_mul(kTestValues[i], kReciprocalOf9);
            if (actual == expected) continue;
            failures++;
            debugf("RSP fixed16_mul FAIL[%d]: a=%d expected=%d actual=%d\n",
                i, (int)kTestValues[i], (int)expected, (int)actual);
        }
        debugf("RSP fixed16_mul: %d/8 lanes match CPU oracle\n", 8 - failures);
    }

    // Must match SYNTH_WAVE_SAMPLES in rsp_synth.S.
    constexpr size_t kWaveBlockSamples = 256;

    // Layout must match rsp_synth.S's SYNTH_WAVE_BUFFER: two parallel
    // arrays, not interleaved int32, because that is what the vector unit
    // produces without an extra transpose.
    struct WaveBlockBuffer {
        int16_t hi[kWaveBlockSamples];
        uint16_t lo[kWaveBlockSamples];
    };
    alignas(16) WaveBlockBuffer s_waveOutput;
    alignas(16) WaveBlockBuffer s_wavePrefetch[4];
    bool s_wavePrefetchPending[4] = {};

#if defined(FAKE08_AUDIO_OSC_KERNEL)
    // CPU-side candidate records. The time-vector kernel selects one eligible
    // voice and copies its 16-byte descriptor into the cache-colored staging
    // arena consumed at the head of SynthCmd_FusedChain.
    alignas(16) N64AudioRspOscillatorLane s_oscillatorLanes[4];
    alignas(16) N64AudioRspOscillatorVariableLane s_oscillatorVariable[4];
    uint8_t s_oscillatorCycleMask = 0;
    N64AudioRspOscillatorEffects s_oscillatorEffects = {};
    bool s_oscillatorEffectsValid = false;
#endif

    // Packing must match SynthCmd_WaveformBlock's a3 in rsp_synth.S. The
    // instrument and filter flags share a word with the sample count because
    // rspq's first argument word also carries the command opcode, so it can
    // only hold an RDRAM address (see the ucode comment).
    constexpr uint32_t wave_block_arg(uint8_t instrument, uint8_t filters, size_t count) {
        return ((uint32_t)filters << 24) | ((uint32_t)instrument << 16) | (uint32_t)count;
    }

    // The (instrument, filters) combinations rsp_synth.S actually implements.
    // Anything else still dispatches to the triangle path there, so listing an
    // unported instrument here would report a spurious failure rather than a
    // missing feature -- keep this in step with the ucode's dispatch chain.
    struct WaveCase {
        uint8_t instrument;
        uint8_t filters;
        const char *name;
    };
    constexpr uint8_t kFilterBuzz = 0x4;
    constexpr WaveCase kWaveCases[] = {
        { z8::synth::INST_TRIANGLE, 0,           "triangle"    },
        { z8::synth::INST_SQUARE,   0,           "square"      },
        { z8::synth::INST_SQUARE,   kFilterBuzz, "square-buzz" },
        { z8::synth::INST_PULSE,    0,           "pulse"       },
        { z8::synth::INST_PULSE,    kFilterBuzz, "pulse-buzz"  },
        { z8::synth::INST_ORGAN,      0,           "organ"        },
        { z8::synth::INST_TILTED_SAW, 0,           "tiltsaw"      },
        { z8::synth::INST_TILTED_SAW, kFilterBuzz, "tiltsaw-buzz" },
        { z8::synth::INST_SAW,        0,           "saw"          },
        { z8::synth::INST_TRIANGLE,   kFilterBuzz, "triangle-buzz"},
    };

    // Checks each ported RSP oscillator against synth::waveform_fixed over a
    // whole block. Sweeping a real phase ramp rather than a handful of
    // hand-picked inputs is the point: it exercises phase wraparound and both
    // sides of every per-lane select, which isolated values would miss.
    void n64_audio_rsp_test_waveforms() {
        // Deliberately not a divisor of 1.0: ~0.0226 cycles/sample wraps the
        // phase about three times across the block, at a different lane
        // offset each time.
        constexpr fixed16_t kPhi0 = 12345;
        constexpr fixed16_t kDphi = 1483;

        for (const WaveCase &wave : kWaveCases) {
            // The destination has to be evicted from the cache *before* the
            // RSP writes it, not after. After is too late in both directions:
            // a dirty line evicted while the DMA is in flight lands on top of
            // what the RSP wrote, and a writeback issued afterwards pushes the
            // stale pre-DMA contents back out over it. The read loop below
            // pulls the whole buffer into the cache, so from the second
            // iteration on this is a live hazard, not a theoretical one --
            // ares flags exactly this ("SP DMA writing to RDRAM address ...
            // which is cached"). Nothing touches the buffer between here and
            // the sync, so the CPU reads afterwards all miss and see RDRAM.
            data_cache_hit_writeback_invalidate(&s_waveOutput, sizeof(s_waveOutput));

            rspq_highpri_begin();
            rspq_write(s_synthOverlayId, 2,
                PhysicalAddr(&s_waveOutput),
                (uint32_t)kPhi0,
                (uint32_t)kDphi,
                wave_block_arg(wave.instrument, wave.filters, kWaveBlockSamples));
            rspq_highpri_end();
            rspq_highpri_sync();

            z8::fixed_synth_param params = {};
            params.instrument = wave.instrument;
            params.filters = wave.filters;

            int failures = 0;
            for (size_t i = 0; i < kWaveBlockSamples; i++) {
                params.phi = kPhi0 + (fixed16_t)i * kDphi;
                fixed16_t expected = z8::synth::waveform_fixed(params);
                fixed16_t actual = ((int32_t)s_waveOutput.hi[i] << 16) | (uint32_t)s_waveOutput.lo[i];
                if (actual == expected) continue;
                // Only the first few mismatches are worth printing; a systematic
                // error shows up immediately and a flood just truncates the log.
                if (++failures <= 4) {
                    debugf("RSP %s FAIL[%u]: phi=%d expected=%d actual=%d\n",
                        wave.name, (unsigned)i, (int)params.phi, (int)expected, (int)actual);
                }
            }
            debugf("RSP %s: %u/%u samples match CPU oracle\n",
                wave.name, (unsigned)(kWaveBlockSamples - failures), (unsigned)kWaveBlockSamples);
        }
    }

    // One vector register's worth of Q16.16: a signed high half and an
    // unsigned low half, eight lanes each. Every RSP-side buffer in this file
    // that carries Q16.16 uses this shape, because it is what the vector unit
    // consumes without a transpose.
    using LanePair = N64AudioRspLanePair;
    using EffectPair = N64AudioRspEffectPair;
    static_assert(sizeof(LanePair) == 32, "must match the RSP's 8-lane hi/lo pair");

    inline void lane_set(LanePair &p, int lane, fixed16_t v) {
        p.hi[lane] = (int16_t)(v >> 16);
        p.lo[lane] = (uint16_t)(v & 0xFFFF);
    }
    inline fixed16_t lane_get(LanePair const &p, int lane) {
        return ((int32_t)p.hi[lane] << 16) | (uint32_t)p.lo[lane];
    }
    inline void effect_set(EffectPair &p, int lane, fixed16_t v) {
        p.hi[lane] = (int16_t)(v >> 16);
        p.lo[lane] = (uint16_t)(v & 0xFFFF);
    }
    inline fixed16_t effect_get(EffectPair const &p, int lane) {
        return ((int32_t)p.hi[lane] << 16) | (uint32_t)p.lo[lane];
    }

    // Layout must match BIQUAD_BLOCK in rsp_synth.S. The dampen amount is not
    // in here: it varies per sample, so it travels as its own block (see
    // DampBlock).
    struct BiquadBlock {
        LanePair coef[5];   // fc1..fc5
        LanePair state[4];  // flinput, fllinput, floutput, flloutput
    };
    static_assert(sizeof(BiquadBlock) == 288, "must match RSP BIQUAD_BLOCK layout");

    // Must match SYNTH_BIQUAD_SAMPLES in rsp_synth.S.
    constexpr size_t kBiquadSamples = 32;

    // The kernel reads one dampen amount per sample per lane (see
    // BIQUAD_DAMP_BUFFER in rsp_synth.S), which is what lets it reproduce a
    // fade's per-sample ramp instead of approximating it with a block-wide
    // value. Callers that do not need a ramp fill the whole block with one
    // amount per lane, via damp_block_fill.
    void damp_block_fill(LanePair *damp, size_t len, const fixed16_t *perLane, int lanes) {
        for (size_t i = 0; i < len; i++)
            for (int lane = 0; lane < 8; lane++)
                lane_set(damp[i], lane, lane < lanes ? perLane[lane] : 0);
    }

    alignas(16) BiquadBlock s_biquadBlock;
    alignas(16) LanePair s_biquadSamples[kBiquadSamples];
    alignas(16) LanePair s_biquadDamp[kBiquadSamples];

    // Checks the 8-lane biquad kernel against filter::run_fixed. This is the
    // most demanding bit-exactness check in this file: unlike the oscillator,
    // whose constants all fit in 16 bits, biquad coefficients reach ~4, so
    // every product needs a full 32x32 chain -- and all five have to be
    // truncated *separately* before summing, which is the part that would
    // silently drift if the kernel folded them into one accumulator.
    // Per-lane dampen mix used by both the biquad test and its benchmark.
    constexpr fixed16_t kDampMix[8] = {
        0, FIXED16_ONE, FIXED16_ONE / 2, FIXED16_ONE / 4,
        0, FIXED16_ONE, FIXED16_ONE / 3, (fixed16_t)(FIXED16_ONE * 3 / 4),
    };

    void n64_audio_rsp_test_biquad() {
        static z8::filter oracle[8];

        // Eight deliberately different filters. Identical ones would hide a
        // lane mix-up completely, and the mixture of shelf and lowpass spreads
        // the coefficients across both signs and both sides of magnitude 1.
        for (int lane = 0; lane < 8; lane++) {
            oracle[lane].init(lane < 4 ? z8::filter::type::highshelf : z8::filter::type::lpf,
                              1200.0f + 300.0f * lane, 1.0f, -6.0f + 1.5f * lane);
        }

        for (int lane = 0; lane < 8; lane++) {
            lane_set(s_biquadBlock.coef[0], lane, oracle[lane].fc1);
            lane_set(s_biquadBlock.coef[1], lane, oracle[lane].fc2);
            lane_set(s_biquadBlock.coef[2], lane, oracle[lane].fc3);
            lane_set(s_biquadBlock.coef[3], lane, oracle[lane].fc4);
            lane_set(s_biquadBlock.coef[4], lane, oracle[lane].fc5);
            lane_set(s_biquadBlock.state[0], lane, oracle[lane].flinput);
            lane_set(s_biquadBlock.state[1], lane, oracle[lane].fllinput);
            lane_set(s_biquadBlock.state[2], lane, oracle[lane].floutput);
            lane_set(s_biquadBlock.state[3], lane, oracle[lane].flloutput);
        }

        // Pseudo-random input rather than a ramp: a biquad fed a smooth ramp
        // barely exercises the sign and carry paths, which is exactly where a
        // 32-bit hi/lo split goes wrong. Kept inside roughly +-1.0, the range
        // the real engine works in.
        static fixed16_t inputs[kBiquadSamples][8];
        uint32_t rng = 0x1234567;
        for (size_t i = 0; i < kBiquadSamples; i++) {
            for (int lane = 0; lane < 8; lane++) {
                rng = rng * 1664525u + 1013904223u;
                inputs[i][lane] = (fixed16_t)((int32_t)(rng >> 15) - 65536);
                lane_set(s_biquadSamples[i], lane, inputs[i][lane]);
            }
        }

        // Constant per lane here: the per-sample ramp gets its own test, in
        // n64_audio_rsp_test_damp_ramp. Spread across the interesting values --
        // fully dry (where the CPU skips the lerp entirely), fully wet, and
        // partial. Dry is the case most likely to expose a wrong lerp, since
        // the kernel computes it unconditionally where the CPU branches around
        // it.
        damp_block_fill(s_biquadDamp, kBiquadSamples, kDampMix, 8);

        // Both buffers are written by the RSP, so both are evicted before the
        // dispatch, never after -- see n64_audio_rsp_test_waveforms.
        data_cache_hit_writeback_invalidate(&s_biquadBlock, sizeof(s_biquadBlock));
        data_cache_hit_writeback_invalidate(s_biquadSamples, sizeof(s_biquadSamples));
        data_cache_hit_writeback_invalidate(s_biquadDamp, sizeof(s_biquadDamp));

        rspq_highpri_begin();
        rspq_write(s_synthOverlayId, 3,
            PhysicalAddr(&s_biquadBlock),
            PhysicalAddr(s_biquadSamples),
            (uint32_t)kBiquadSamples,
            PhysicalAddr(s_biquadDamp));
        rspq_highpri_end();
        rspq_highpri_sync();

        int failures = 0;
        for (size_t i = 0; i < kBiquadSamples; i++) {
            for (int lane = 0; lane < 8; lane++) {
                // Mirrors Audio.cpp: the filter runs on the raw value, then
                // the result is mixed back in by the dampen amount.
                fixed16_t filtered = oracle[lane].run_fixed(inputs[i][lane]);
                fixed16_t expected = fixed16_lerp(inputs[i][lane], filtered, kDampMix[lane]);
                fixed16_t actual = lane_get(s_biquadSamples[i], lane);
                if (actual == expected) continue;
                if (++failures <= 4) {
                    debugf("RSP biquad FAIL[s=%u,l=%d]: in=%d expected=%d actual=%d\n",
                        (unsigned)i, lane, (int)inputs[i][lane], (int)expected, (int)actual);
                }
            }
        }

        // The filters carry state, so a kernel that got the arithmetic right
        // but failed to write its state back would still pass the sample
        // comparison above on a single block. Check it explicitly.
        int stateFailures = 0;
        for (int lane = 0; lane < 8; lane++) {
            if (lane_get(s_biquadBlock.state[0], lane) != oracle[lane].flinput) stateFailures++;
            if (lane_get(s_biquadBlock.state[1], lane) != oracle[lane].fllinput) stateFailures++;
            if (lane_get(s_biquadBlock.state[2], lane) != oracle[lane].floutput) stateFailures++;
            if (lane_get(s_biquadBlock.state[3], lane) != oracle[lane].flloutput) stateFailures++;
        }

        debugf("RSP biquad: %u/%u lane-samples match CPU oracle, state %d/32 wrong\n",
            (unsigned)(kBiquadSamples * 8 - failures), (unsigned)(kBiquadSamples * 8),
            stateFailures);
    }

    // Must match SYNTH_MIX_SAMPLES in rsp_synth.S -- and deliberately the same
    // layout as the biquad kernel's sample block, lane = channel, so the
    // filter's output feeds the mix with no transpose in between.
    constexpr size_t kMixSamples = 32;

    alignas(16) LanePair s_mixInput[kMixSamples];
    alignas(8) uint32_t s_mixOutput[kMixSamples];

    // Checks the output stage against the closing lines of
    // Audio::FillAudioBufferFixed. The inputs deliberately run to +-1.5, well
    // outside the +-0.99 clamp, because the clamp is a 32-bit compare done by
    // sign-testing a subtraction and an input that never trips it would prove
    // nothing. Negative values with fractions matter just as much: the
    // conversion truncates toward zero, not toward -infinity, and those two
    // differ by exactly one there.
    void n64_audio_rsp_test_mix() {
        static fixed16_t values[kMixSamples][4];
        uint32_t rng = 0xC0FFEE;
        for (size_t i = 0; i < kMixSamples; i++) {
            for (int chan = 0; chan < 4; chan++) {
                rng = rng * 1664525u + 1013904223u;
                fixed16_t v = (fixed16_t)((int32_t)(rng % 196608u) - 98304);
                values[i][chan] = v;
                lane_set(s_mixInput[i], chan, v);
            }
            // Lanes 4-7 are never read by the mix, and the kernel's horizontal
            // sum is built so nothing in them can reach lane 0. Fill them with
            // large values rather than zeros, so that if that ever stops being
            // true the test fails loudly instead of silently adding nothing.
            for (int lane = 4; lane < 8; lane++) {
                lane_set(s_mixInput[i], lane, fixed16_from_int(7) + lane);
            }
        }

        data_cache_hit_writeback_invalidate(s_mixInput, sizeof(s_mixInput));
        data_cache_hit_writeback_invalidate(s_mixOutput, sizeof(s_mixOutput));

        rspq_highpri_begin();
        rspq_write(s_synthOverlayId, 4,
            PhysicalAddr(s_mixOutput),
            PhysicalAddr(s_mixInput),
            (uint32_t)kMixSamples);
        rspq_highpri_end();
        rspq_highpri_sync();

        int failures = 0;
        int clamped = 0;
        for (size_t i = 0; i < kMixSamples; i++) {
            int32_t channel_mix = 0;
            for (int chan = 0; chan < 4; chan++) {
                fixed16_t v = values[i][chan];
                if (v > fixed16_from_float(0.99f) || v < fixed16_from_float(-0.99f)) clamped++;
                fixed16_t vc = fixed16_clamp(v, fixed16_from_float(-0.99f), fixed16_from_float(0.99f));
                int16_t cs = (int16_t)fixed16_trunc(fixed16_mul(fixed16_from_int(32767), vc));
                channel_mix += cs;
            }
            int32_t sample = channel_mix < -32767 ? -32767 : (channel_mix > 32767 ? 32767 : channel_mix);
            uint32_t expected = ((uint32_t)(uint16_t)sample << 16) | (uint16_t)sample;
            if (s_mixOutput[i] == expected) continue;
            if (++failures <= 4) {
                debugf("RSP mix FAIL[%u]: expected=%08lx actual=%08lx (mix=%d)\n",
                    (unsigned)i, (unsigned long)expected, (unsigned long)s_mixOutput[i],
                    (int)channel_mix);
            }
        }
        debugf("RSP mix: %u/%u frames match CPU oracle (%d of %u channel values needed clamping)\n",
            (unsigned)(kMixSamples - failures), (unsigned)kMixSamples,
            clamped, (unsigned)(kMixSamples * 4));
    }

    alignas(16) BiquadBlock s_chainDamp1;
    alignas(16) BiquadBlock s_chainDamp2;
    alignas(16) LanePair s_chainDampAmt1[kMixSamples];
    alignas(16) LanePair s_chainDampAmt2[kMixSamples];
    alignas(16) LanePair s_chainSamples[kMixSamples];
    alignas(8) uint32_t s_chainOutput[kMixSamples];

    // The back half of the audio chain, end to end on the RSP with no CPU in
    // the middle: damp1 -> damp2 -> mix, three commands in one batch, matching
    // Audio::FillAudioBufferFixed from the dampen filters through to the packed
    // stereo frame.
    //
    // This is the test the individual kernels could not be: each of them passed
    // against its own oracle while being unable to consume the other's output,
    // because they disagreed about whether a lane was a filter or a sample.
    // Passing separately proves the arithmetic; only this proves they compose.
    void n64_audio_rsp_test_chain() {
        static z8::filter d1[4], d2[4];
        // The real engine's dampen pair (see Audio::resetAudioState).
        for (int chan = 0; chan < 4; chan++) {
            d1[chan].init(z8::filter::type::highshelf, 2400.0f, 1.0f, -6.0f);
            d2[chan].init(z8::filter::type::lpf, 1600.0f + 200.0f * chan, 1.0f, 0.0f);
        }
        // Per-channel dampen amounts, including a dry channel -- the case where
        // the CPU skips the mix entirely and the kernel does it anyway.
        constexpr fixed16_t kD1[4] = { 0, FIXED16_ONE, FIXED16_ONE / 2, FIXED16_ONE / 4 };
        constexpr fixed16_t kD2[4] = { FIXED16_ONE, 0, FIXED16_ONE / 3, FIXED16_ONE };

        auto pack = [](BiquadBlock &blk, z8::filter *f, LanePair *damp, const fixed16_t *amt) {
            blk = BiquadBlock{};
            for (int chan = 0; chan < 4; chan++) {
                lane_set(blk.coef[0], chan, f[chan].fc1);
                lane_set(blk.coef[1], chan, f[chan].fc2);
                lane_set(blk.coef[2], chan, f[chan].fc3);
                lane_set(blk.coef[3], chan, f[chan].fc4);
                lane_set(blk.coef[4], chan, f[chan].fc5);
            }
            damp_block_fill(damp, kMixSamples, amt, 4);
        };
        pack(s_chainDamp1, d1, s_chainDampAmt1, kD1);
        pack(s_chainDamp2, d2, s_chainDampAmt2, kD2);

        static fixed16_t values[kMixSamples][4];
        uint32_t rng = 0xBEEF01;
        for (size_t i = 0; i < kMixSamples; i++) {
            for (int chan = 0; chan < 4; chan++) {
                rng = rng * 1664525u + 1013904223u;
                fixed16_t v = (fixed16_t)((int32_t)(rng % 163840u) - 81920);  // ~ +-1.25
                values[i][chan] = v;
                lane_set(s_chainSamples[i], chan, v);
            }
            for (int lane = 4; lane < 8; lane++) lane_set(s_chainSamples[i], lane, 0);
        }

        data_cache_hit_writeback_invalidate(&s_chainDamp1, sizeof(s_chainDamp1));
        data_cache_hit_writeback_invalidate(&s_chainDamp2, sizeof(s_chainDamp2));
        data_cache_hit_writeback_invalidate(s_chainDampAmt1, sizeof(s_chainDampAmt1));
        data_cache_hit_writeback_invalidate(s_chainDampAmt2, sizeof(s_chainDampAmt2));
        data_cache_hit_writeback_invalidate(s_chainSamples, sizeof(s_chainSamples));
        data_cache_hit_writeback_invalidate(s_chainOutput, sizeof(s_chainOutput));

        // One batch: the samples stay in RDRAM between commands and the CPU
        // never looks at them. This is the shape the live path would use.
        rspq_highpri_begin();
        rspq_write(s_synthOverlayId, 3, PhysicalAddr(&s_chainDamp1),
            PhysicalAddr(s_chainSamples), (uint32_t)kMixSamples,
            PhysicalAddr(s_chainDampAmt1));
        rspq_write(s_synthOverlayId, 3, PhysicalAddr(&s_chainDamp2),
            PhysicalAddr(s_chainSamples), (uint32_t)kMixSamples,
            PhysicalAddr(s_chainDampAmt2));
        rspq_write(s_synthOverlayId, 4, PhysicalAddr(s_chainOutput),
            PhysicalAddr(s_chainSamples), (uint32_t)kMixSamples);
        rspq_highpri_end();
        rspq_highpri_sync();

        int failures = 0;
        for (size_t i = 0; i < kMixSamples; i++) {
            int32_t channel_mix = 0;
            for (int chan = 0; chan < 4; chan++) {
                fixed16_t v = values[i][chan];
                v = fixed16_lerp(v, d1[chan].run_fixed(v), kD1[chan]);
                v = fixed16_lerp(v, d2[chan].run_fixed(v), kD2[chan]);
                fixed16_t vc = fixed16_clamp(v, fixed16_from_float(-0.99f), fixed16_from_float(0.99f));
                channel_mix += (int16_t)fixed16_trunc(fixed16_mul(fixed16_from_int(32767), vc));
            }
            int32_t sample = channel_mix < -32767 ? -32767 : (channel_mix > 32767 ? 32767 : channel_mix);
            uint32_t expected = ((uint32_t)(uint16_t)sample << 16) | (uint16_t)sample;
            if (s_chainOutput[i] == expected) continue;
            if (++failures <= 4) {
                debugf("RSP chain FAIL[%u]: expected=%08lx actual=%08lx\n",
                    (unsigned)i, (unsigned long)expected, (unsigned long)s_chainOutput[i]);
            }
        }
        debugf("RSP chain (damp1->damp2->mix, one batch): %u/%u frames match CPU oracle\n",
            (unsigned)(kMixSamples - failures), (unsigned)kMixSamples);
    }

    alignas(16) BiquadBlock s_rampBlock;
    alignas(16) LanePair s_rampSamples[kMixSamples];
    alignas(16) LanePair s_rampDamp[kMixSamples];

    // The dampen amount ramping per sample, as an active fade produces it.
    //
    // This test used to assert the opposite. The kernel loaded one dampen
    // amount per block, so it could not follow a ramp, and the test existed to
    // prove that limitation was real rather than assumed -- 124 of 128
    // lane-samples diverged, by up to 13365 raw, about 0.2 of full scale and
    // plainly audible. That divergence was the sole reason the live path
    // needed a CPU fallback at all.
    //
    // The kernel now reads the amount per sample (BIQUAD_DAMP_BUFFER in
    // rsp_synth.S), so the same construction has to come out bit-exact, and
    // the polarity flips: this passes when the two paths AGREE. The ramp is
    // deliberately the same shape as before, so the number it reports is
    // directly comparable to the one the limitation used to produce.
    void n64_audio_rsp_test_damp_ramp() {
        static z8::filter oracle[4];
        for (int chan = 0; chan < 4; chan++)
            oracle[chan].init(z8::filter::type::highshelf, 2400.0f, 1.0f, -6.0f);

        // A fade ramps the dampen amount sample by sample; this mimics one.
        // Per-channel offsets so a kernel that read lane 0's amount for every
        // lane -- the most likely way to get this wrong -- still fails.
        auto damp_at = [](size_t i, int chan) -> fixed16_t {
            fixed16_t d = (fixed16_t)(FIXED16_ONE - (fixed16_t)(i * (FIXED16_ONE / 64)))
                        - (fixed16_t)(chan * (FIXED16_ONE / 512));
            return d < 0 ? 0 : d;
        };

        s_rampBlock = BiquadBlock{};
        for (int chan = 0; chan < 4; chan++) {
            lane_set(s_rampBlock.coef[0], chan, oracle[chan].fc1);
            lane_set(s_rampBlock.coef[1], chan, oracle[chan].fc2);
            lane_set(s_rampBlock.coef[2], chan, oracle[chan].fc3);
            lane_set(s_rampBlock.coef[3], chan, oracle[chan].fc4);
            lane_set(s_rampBlock.coef[4], chan, oracle[chan].fc5);
        }

        static fixed16_t values[kMixSamples][4];
        uint32_t rng = 0x5EED42;
        for (size_t i = 0; i < kMixSamples; i++) {
            for (int chan = 0; chan < 4; chan++) {
                rng = rng * 1664525u + 1013904223u;
                fixed16_t v = (fixed16_t)((int32_t)(rng % 131072u) - 65536);
                values[i][chan] = v;
                lane_set(s_rampSamples[i], chan, v);
                lane_set(s_rampDamp[i], chan, damp_at(i, chan));
            }
            for (int lane = 4; lane < 8; lane++) {
                lane_set(s_rampSamples[i], lane, 0);
                lane_set(s_rampDamp[i], lane, 0);
            }
        }

        data_cache_hit_writeback_invalidate(&s_rampBlock, sizeof(s_rampBlock));
        data_cache_hit_writeback_invalidate(s_rampSamples, sizeof(s_rampSamples));
        data_cache_hit_writeback_invalidate(s_rampDamp, sizeof(s_rampDamp));

        rspq_highpri_begin();
        rspq_write(s_synthOverlayId, 3, PhysicalAddr(&s_rampBlock),
            PhysicalAddr(s_rampSamples), (uint32_t)kMixSamples,
            PhysicalAddr(s_rampDamp));
        rspq_highpri_end();
        rspq_highpri_sync();

        int failures = 0, maxDiff = 0, distinct = 0;
        for (size_t i = 0; i < kMixSamples; i++) {
            if (i > 0 && damp_at(i, 0) != damp_at(i - 1, 0)) distinct++;
            for (int chan = 0; chan < 4; chan++) {
                fixed16_t filtered = oracle[chan].run_fixed(values[i][chan]);
                fixed16_t expected = fixed16_lerp(values[i][chan], filtered, damp_at(i, chan));
                fixed16_t actual = lane_get(s_rampSamples[i], chan);
                if (expected == actual) continue;
                failures++;
                int diff = (int)(expected > actual ? expected - actual : actual - expected);
                if (diff > maxDiff) maxDiff = diff;
            }
        }

        // distinct counts the steps in the ramp: if it were ever 0 the test
        // would be checking a constant and would pass no matter what.
        debugf("RSP damp-ramp: %u/%u lane-samples match CPU oracle over %d ramp steps (max diff %d)\n",
            (unsigned)(kMixSamples * 4 - failures), (unsigned)(kMixSamples * 4), distinct, maxDiff);
    }

    // Hardware distort (PICO-8's 0x5f42), variant A. Enabled on channels 0 and
    // 2 only, so the per-lane select is exercised in both directions in the
    // same block -- a mask that is all-on would pass just as well with the
    // select stuck.
    //
    // The values are chosen, not random. The effect quantizes to levels of
    // 4096 and the C reference divides *toward zero*, so everything that can
    // go wrong lives at the level boundaries and around zero: +-4095/+-4096/
    // +-4097 straddle a boundary, and the whole open interval (-4096, 4096)
    // collapses to silence, which is the asymmetry an arithmetic shift would
    // get wrong. Random sampling would hit these only by luck.
    void n64_audio_rsp_test_distort() {
        static const fixed16_t kEdges[] = {
            0, 1, -1, 4095, 4096, 4097, -4095, -4096, -4097,
            8191, 8192, 8193, -8191, -8192, -8193,
            12288, -12288, 20480, -20480, 28672, -28672, 32439, -32439,
            2048, -2048, 6000, -6000, 16000, -16000, 24000, -24000, 30000,
        };
        // Variant A on channels 0 and 2, variant B on 1 and 3: both variants
        // and both per-lane selects exercised in one block.
        constexpr uint8_t kMaskA = 0b0101;
        constexpr uint8_t kMaskB = 0b1010;

        // These are pre-scaling sample values, so feed them in as the Q16.16
        // value that scales to exactly that int16: v such that trunc(32767*v)
        // is the edge. Dividing by 32767 in Q16.16 gets there.
        for (size_t i = 0; i < kMixSamples; i++) {
            for (int chan = 0; chan < 4; chan++) {
                fixed16_t target = kEdges[(i + chan * 7) % (sizeof(kEdges) / sizeof(kEdges[0]))];
                lane_set(s_mixInput[i], chan, fixed16_div_int(target << 16, 32767));
            }
            for (int lane = 4; lane < 8; lane++) lane_set(s_mixInput[i], lane, 0);
        }

        data_cache_hit_writeback_invalidate(s_mixInput, sizeof(s_mixInput));
        data_cache_hit_writeback_invalidate(s_mixOutput, sizeof(s_mixOutput));

        rspq_highpri_begin();
        rspq_write(s_synthOverlayId, 4, PhysicalAddr(s_mixOutput),
            PhysicalAddr(s_mixInput),
            ((uint32_t)kMaskB << 12) | ((uint32_t)kMaskA << 8) | (uint32_t)kMixSamples);
        rspq_highpri_end();
        rspq_highpri_sync();

        int failures = 0, distorted = 0, zeroed = 0;
        for (size_t i = 0; i < kMixSamples; i++) {
            int32_t channel_mix = 0;
            for (int chan = 0; chan < 4; chan++) {
                fixed16_t v = lane_get(s_mixInput[i], chan);
                fixed16_t vc = fixed16_clamp(v, fixed16_from_float(-0.99f), fixed16_from_float(0.99f));
                int16_t cs = (int16_t)fixed16_trunc(fixed16_mul(fixed16_from_int(32767), vc));
                if (kMaskA & (1 << chan)) {
                    int16_t before = cs;
                    int32_t mag = cs < 0 ? -(int32_t)cs : (int32_t)cs;
                    mag &= 0xf000;
                    cs = (int16_t)(cs < 0 ? -mag : mag);
                    distorted++;
                    if (cs == 0 && before != 0) zeroed++;
                } else if (kMaskB & (1 << chan)) {
                    cs = (int16_t)(cs & 0xf007);
                    distorted++;
                }
                channel_mix += cs;
            }
            int32_t sample = channel_mix < -32767 ? -32767 : (channel_mix > 32767 ? 32767 : channel_mix);
            uint32_t expected = ((uint32_t)(uint16_t)sample << 16) | (uint16_t)sample;
            if (s_mixOutput[i] == expected) continue;
            if (++failures <= 4) {
                debugf("RSP distort FAIL[%u]: expected=%08lx actual=%08lx\n",
                    (unsigned)i, (unsigned long)expected, (unsigned long)s_mixOutput[i]);
            }
        }
        debugf("RSP distort: %u/%u frames match CPU oracle (%d values crushed, %d fell into the dead zone)\n",
            (unsigned)(kMixSamples - failures), (unsigned)kMixSamples, distorted, zeroed);
    }

    // The dampen filters are ~30% of the audio fill on this platform (see
    // Audio.cpp's stage profiling), the largest single stage after the state
    // machine, so this is the number that decides whether the RSP chain is
    // worth building out. Batched rather than dispatch-and-wait per block,
    // since a real fill wants a whole buffer at once.
    void n64_audio_rsp_benchmark_biquad() {
        constexpr int kBlocks = 32;
        constexpr int kTotal = kBlocks * (int)kBiquadSamples;
        static z8::filter cpuFilters[8];
        for (int lane = 0; lane < 8; lane++) {
            cpuFilters[lane].init(lane < 4 ? z8::filter::type::highshelf : z8::filter::type::lpf,
                                  1200.0f + 300.0f * lane, 1.0f, -6.0f + 1.5f * lane);
        }

        fixed16_t acc = 0;
        uint32_t start = TICKS_READ();
        for (int i = 0; i < kTotal; i++) {
            for (int lane = 0; lane < 8; lane++) {
                // Must include the dampen lerp, or this times strictly less
                // work than the kernel it is being compared against.
                fixed16_t in = (fixed16_t)((i * 7919) & 0xFFFF) - 32768;
                fixed16_t filtered = cpuFilters[lane].run_fixed(in);
                acc += fixed16_lerp(in, filtered, kDampMix[lane]);
            }
        }
        int cpuTicks = TICKS_SINCE(start);

        start = TICKS_READ();
        damp_block_fill(s_biquadDamp, kBiquadSamples, kDampMix, 8);
        data_cache_hit_writeback_invalidate(&s_biquadBlock, sizeof(s_biquadBlock));
        data_cache_hit_writeback_invalidate(s_biquadSamples, sizeof(s_biquadSamples));
        data_cache_hit_writeback_invalidate(s_biquadDamp, sizeof(s_biquadDamp));
        rspq_highpri_begin();
        for (int block = 0; block < kBlocks; block++) {
            rspq_write(s_synthOverlayId, 3,
                PhysicalAddr(&s_biquadBlock), PhysicalAddr(s_biquadSamples),
                (uint32_t)kBiquadSamples, PhysicalAddr(s_biquadDamp));
        }
        rspq_highpri_end();
        rspq_highpri_sync();
        int rspTicks = TICKS_SINCE(start);

        debugf("RSP biquad bench, %d samples x 8 filters: cpu=%dus rsp=%dus (sum=%d)\n",
            kTotal, TIMER_MICROS(cpuTicks), TIMER_MICROS(rspTicks), (int)acc);
    }

    // Bit-exactness says nothing about throughput, and throughput is the only
    // reason to move this work off the CPU at all. An 8-lane vector unit only
    // pays off if the per-block dispatch and DMA round trip don't eat the
    // gain, so time the RSP against the same oracle the check above uses.
    //
    // Two RSP numbers, because they answer different questions. Dispatching
    // and waiting per block is latency-bound and is what the harness above
    // does; queueing everything and waiting once is throughput-bound and is
    // what a real audio callback would do, since it wants a whole buffer's
    // worth of samples rather than 128 at a time.
    void n64_audio_rsp_benchmark() {
        constexpr fixed16_t kPhi0 = 12345;
        constexpr fixed16_t kDphi = 1483;
        constexpr int kBlocks = 16;
        constexpr int kSamples = kBlocks * (int)kWaveBlockSamples;
        const uint32_t kArg = wave_block_arg(z8::synth::INST_TRIANGLE, 0, kWaveBlockSamples);

        z8::fixed_synth_param params = {};
        params.instrument = z8::synth::INST_TRIANGLE;

        // Summed, and printed below, so the loop can't be optimised away.
        fixed16_t acc = 0;
        uint32_t start = TICKS_READ();
        for (int i = 0; i < kSamples; i++) {
            params.phi = kPhi0 + (fixed16_t)i * kDphi;
            acc += z8::synth::waveform_fixed(params);
        }
        int cpuTicks = TICKS_SINCE(start);

        start = TICKS_READ();
        for (int block = 0; block < kBlocks; block++) {
            data_cache_hit_writeback_invalidate(&s_waveOutput, sizeof(s_waveOutput));
            rspq_highpri_begin();
            rspq_write(s_synthOverlayId, 2, PhysicalAddr(&s_waveOutput),
                (uint32_t)kPhi0, (uint32_t)kDphi, kArg);
            rspq_highpri_end();
            rspq_highpri_sync();
        }
        int rspPerBlockTicks = TICKS_SINCE(start);

        // Every block lands in the same buffer here, which would be useless
        // for real output but is exactly right for measuring dispatch cost.
        start = TICKS_READ();
        data_cache_hit_writeback_invalidate(&s_waveOutput, sizeof(s_waveOutput));
        rspq_highpri_begin();
        for (int block = 0; block < kBlocks; block++) {
            rspq_write(s_synthOverlayId, 2, PhysicalAddr(&s_waveOutput),
                (uint32_t)kPhi0, (uint32_t)kDphi, kArg);
        }
        rspq_highpri_end();
        rspq_highpri_sync();
        int rspBatchedTicks = TICKS_SINCE(start);

        debugf("RSP bench, %d triangle samples: cpu=%dus rsp_per_block=%dus rsp_batched=%dus (sum=%d)\n",
            kSamples, TIMER_MICROS(cpuTicks), TIMER_MICROS(rspPerBlockTicks),
            TIMER_MICROS(rspBatchedTicks), (int)acc);
    }

    // --- the live back half (see AudioRsp.h) ------------------------------

    // The two dampen blocks the live path carries from chunk to chunk. The
    // CPU seeds the coefficients and state; the RSP writes the state back
    // every chunk and the CPU reads it again at fill_end, so this is genuinely
    // shared read-write memory rather than a one-way buffer.
    //
    // Accessed uncached, through a view of static storage rather than
    // malloc_uncached. That distinction is not stylistic: malloc_uncached
    // hands back heap memory whose *allocator metadata* lives in the
    // neighbouring bytes and is written cached, by free(). When one of those
    // writes lands on a cache line the RSP is also reading uncached, the two
    // views of RDRAM disagree and the queue gets corrupted -- which is what
    // this originally did, and ares diagnosed it exactly: "Uncached reading
    // from RDRAM address ... which is modified in the cache", with both
    // reported PCs inside free(). Static storage has no allocator metadata,
    // and the alignment assert below keeps the blocks from sharing a cache
    // line with anything else.
    //
    // Uncached rather than cached-plus-writeback because the CPU and RSP write
    // *different fields of the same struct*: a cached CPU store followed by
    // the writeback the RSP's DMA needs would carry the stale neighbouring
    // lanes back out to RDRAM, undoing what the RSP had just written there.
    static_assert(sizeof(BiquadBlock) % 16 == 0,
        "BiquadBlock must be a whole number of cache lines, or the uncached "
        "view below shares a line with whatever the linker puts next to it");
#if !defined(FAKE08_AUDIO_OSC_KERNEL)
    alignas(16) BiquadBlock s_liveDamp1Storage;
    alignas(16) BiquadBlock s_liveDamp2Storage;
#endif
    BiquadBlock *s_liveDamp1 = nullptr;   // uncached views of the two above
    BiquadBlock *s_liveDamp2 = nullptr;

    // Destination for n64_audio_rsp_test_chunk_continuity. Uncached for the
    // same reason the live path's real destination is: the RSP writes it and
    // the CPU reads it back with no chance to invalidate in between.
    constexpr int kContinuityChunks = 4;
    alignas(16) uint32_t s_continuityStorage[kContinuityChunks * kMixSamples];
    uint32_t *s_continuityOut = nullptr;

    // Staging ring. The CPU runs ahead into the next chunk's front half while
    // the RSP is still reading the previous chunk out of RDRAM, so a single
    // buffer would be rewritten underneath it -- the overlap that makes this
    // worth doing is exactly what makes one buffer unsafe. Wrapping is handled
    // by syncing before a slot is reused, so any size is correct.
    //
    // Two is measured, not chosen for headroom, and this has now been wrong
    // twice in opposite directions. Sixteen slots looked obviously right -- a
    // whole 448-frame fill is 14 chunks, so the ring never wraps and the CPU
    // never waits. It made the switchover a net LOSS: 28.6ms per fill against
    // the pure-CPU path's 25.0ms, with cache misses in the audio region up 67%.
    // Three buffers per slot at 1K each means sixteen slots stream 48K through
    // an 8K direct-mapped D-cache every fill, and the misses cost more than
    // the biquads the RSP had just taken away.
    //
    // Measured on the bundled cart, per fill / audio share of frame / fps:
    //     16 slots  28.6ms  74.3%  28.3      (CPU path: 25.0ms  78.3%  31.3)
    //      4 slots  26.4ms  72.0%  30.0
    //      3 slots  22.0ms  68.3%  34.9
    //      2 slots  22.1ms  68.5%  34.7
    //
    // That table picked 3, and it was measured through a mistake: mix_chunk
    // ended with an unconditional rspq_highpri_sync(), so the CPU never
    // actually ran ahead and no slot was ever live but the one in hand. The
    // ring's whole cost -- its footprint against the D-cache -- was being paid
    // while none of its benefit was, and the 126us-vs-82us waiting gap that
    // made 2 look worse than 3 was measuring queue drain, not overlap. With
    // that sync gone (see mix_chunk) the ordering inverts, because now all the
    // slots really are live at once and 9K does not fit in 8K where 6K does:
    //      3 slots  12.56ms/fill   lootslime: Step +5.2%, Step misses +8.7%
    //      2 slots  12.75ms/fill   lootslime: Step -5.2%, Step misses -9.6%
    // Three is marginally the faster fill and decisively the slower frame --
    // the extra 3K comes straight out of the cache the Lua step is using, and
    // Step is far bigger than the fill it was stealing from. Whole-frame, 2
    // slots: bundled cart 26.96ms -> 22.73ms and 33.7 -> 42.9 fps; lootslime
    // 192.1ms -> 183.2ms and 5.1 -> 5.5 fps.
    //
    // The value plane now carries only the four live lanes too. One slot is
    // 5 * 512 = 2560 bytes, so three slots occupy 7680 bytes rather than the
    // old 3 * 3072 = 9216 that overflowed the 8KB D-cache. This recovers the
    // third in-flight chunk without restoring the cache thrash that made the
    // old three-slot result lose whole-frame time.
    //
    // If this buffer ever grows, re-measure -- the right size is whatever keeps
    // the working set under the D-cache, not whatever avoids a wrap. And
    // measure it on the frame, not on the fill: this constant trades against
    // every other cache user in the program, not just against itself.
    constexpr size_t kLiveStageChunks = 3;

    // One RDRAM descriptor is the fused command's entire queue payload. RSPQ
    // only presents four scalar arguments directly; keeping the remaining
    // pointers here turns three commands into one without copying any sample
    // data. Keep this layout in lockstep with CHAIN_DESC_* in rsp_synth.S.
    struct ChainDescriptor {
        uint32_t out;
        uint32_t stage;
        uint32_t reverb1;
        uint32_t reverb2;
        uint32_t damp1;
        uint32_t damp2;
        uint32_t filter1;
        uint32_t filter2;
        uint32_t ringLong;
        uint32_t ringShort;
        uint32_t packed;
        uint32_t reserved;
    };
    static_assert(sizeof(ChainDescriptor) == 48,
                  "must match the RSP fused-chain descriptor");

#if defined(FAKE08_AUDIO_RSP_RESIDENT)
    // Resident builds reuse the retired standalone command bodies (command 1
    // and command 3) so the oscillator overlay stays within its 4 KiB IMEM.
    // `packed` is shifted by 16 in the RSP; bit 14 is reserved for the
    // fill-local resident arm.
    constexpr uint32_t kSynthCmdResidentBegin = 1;
    constexpr uint32_t kSynthCmdResidentEnd = 3;
    constexpr uint32_t kResidentPackedFlag = 1u << 30;
    bool s_residentFillQueued = false;
#endif

#if defined(FAKE08_AUDIO_RSP_EVENTS)
    // One descriptor per control-rate span. Four independent time-vector
    // voices fit naturally in one 64-byte DMA. SynthCmd_FusedChain expands the
    // CPU fallback once, overwrites every eligible lane in DMEM, and continues
    // directly into the effect/mix tail without an intermediate RDRAM plane.
    struct EventChunkDescriptor {
        N64AudioRspOscillatorLane lane[4];
        N64AudioRspOscillatorVariableLane variable[4];
    };
    static_assert(sizeof(EventChunkDescriptor) == 576,
                  "must match rsp_synth event sidecar");

    // The five CPU-authored planes below already live in the cache-coloured
    // three-slot runway. Only the four-lane oscillator descriptor is extra.
    // It follows the same slot lifetime: a wrap syncs before reuse, and the
    // tail remains stable until n64_audio_rsp_event_wait retires the fill.
    alignas(16) EventChunkDescriptor s_eventDescriptor[kLiveStageChunks];
    size_t s_eventFramesExpected = 0;
    size_t s_eventFrameNext = 0;
    bool s_eventFillActive = false;
    bool s_eventFillPending = false;
    z8::filter *s_eventPendingF1[4] = {};
    z8::filter *s_eventPendingF2[4] = {};
    uint32_t s_eventFills = 0;
    uint32_t s_eventLanes = 0;
    uint32_t s_eventSamples = 0;
#endif

#if defined(FAKE08_AUDIO_OSC_KERNEL)
    // The VR4300 D$ is 8 KiB and direct mapped. Merely adding the oscillator
    // code moved this TU's BSS by 0x4c0 and made an inactive kernel cost about
    // 1.4 ms/fill. Pin the entire CPU-touched staging runway to the exact
    // replay-proven cache colors of the baseline build. The padding also puts
    // the new 32-byte-per-slot oscillator/effect sidecar immediately before
    // the descriptor, consuming an otherwise empty part of the color window.
    struct OscillatorSidecar {
        N64AudioRspOscillatorLane oscillator;
        N64AudioRspOscillatorEffects effects;
    };
    static_assert(sizeof(OscillatorSidecar) == 32);
    struct alignas(8 * 1024) LiveStageArena {
        uint8_t colorPad[0x1390];
        OscillatorSidecar oscillator[kLiveStageChunks];
        ChainDescriptor descriptor[kLiveStageChunks];
        EffectPair dampAmt2[kLiveStageChunks][kMixSamples];
        EffectPair dampAmt1[kLiveStageChunks][kMixSamples];
        EffectPair reverbAmt2[kLiveStageChunks][kMixSamples];
        EffectPair reverbAmt1[kLiveStageChunks][kMixSamples];
        EffectPair stage[kLiveStageChunks][kMixSamples];
        BiquadBlock damp2Storage;
        BiquadBlock damp1Storage;
    };
    static_assert(offsetof(LiveStageArena, oscillator) == 0x1390);
    static_assert(offsetof(LiveStageArena, descriptor) == 0x13f0);
    static_assert(offsetof(LiveStageArena, dampAmt2) == 0x1480);
    static_assert(offsetof(LiveStageArena, dampAmt1) == 0x1a80);
    static_assert((offsetof(LiveStageArena, reverbAmt2) & 0x1fff) == 0x0080);
    static_assert((offsetof(LiveStageArena, reverbAmt1) & 0x1fff) == 0x0680);
    static_assert((offsetof(LiveStageArena, stage) & 0x1fff) == 0x0c80);
    static_assert((offsetof(LiveStageArena, damp2Storage) & 0x1fff) == 0x1280);
    static_assert((offsetof(LiveStageArena, damp1Storage) & 0x1fff) == 0x13a0);
    LiveStageArena s_liveStageArena;
#define s_liveOscillatorDescriptor s_liveStageArena.oscillator
#define s_liveDescriptor           s_liveStageArena.descriptor
#define s_liveDampAmt2             s_liveStageArena.dampAmt2
#define s_liveDampAmt1             s_liveStageArena.dampAmt1
#define s_liveReverbAmt2           s_liveStageArena.reverbAmt2
#define s_liveReverbAmt1           s_liveStageArena.reverbAmt1
#define s_liveStage                s_liveStageArena.stage
#define s_liveDamp2Storage         s_liveStageArena.damp2Storage
#define s_liveDamp1Storage         s_liveStageArena.damp1Storage
#else
    alignas(16) EffectPair s_liveStage[kLiveStageChunks][kMixSamples];
    // Four compact effect planes ride the same ring. Each has only the four
    // live channel lanes; together with the value plane they consume 2.5KB
    // per slot.
    alignas(16) EffectPair s_liveReverbAmt1[kLiveStageChunks][kMixSamples];
    alignas(16) EffectPair s_liveReverbAmt2[kLiveStageChunks][kMixSamples];
    alignas(16) EffectPair s_liveDampAmt1[kLiveStageChunks][kMixSamples];
    alignas(16) EffectPair s_liveDampAmt2[kLiveStageChunks][kMixSamples];
#endif
    static_assert(kLiveStageChunks * kMixSamples * sizeof(EffectPair) * 5
                      <= 8 * 1024,
                  "live audio staging ring must fit the VR4300 D-cache");

#if !defined(FAKE08_AUDIO_OSC_KERNEL)
    alignas(16) ChainDescriptor s_liveDescriptor[kLiveStageChunks];
#endif

    // Reverb is serial across samples but parallel across channels, exactly
    // the RSP's preferred shape. One interleaved LanePair per ring position
    // lets each tap arrive as a contiguous DMA. The RSP is the sole live
    // reader/writer; the CPU touches this uncached view only when resetting.
    constexpr size_t kReverbRingSize = sfxChannel_fixed::kReverbRingSize;
    constexpr size_t kReverbShortTap = sfxChannel_fixed::kReverbShortTap;
    alignas(16) LanePair s_liveReverbRingStorage[kReverbRingSize];
    LanePair *s_liveReverbRing = nullptr;
    size_t s_liveReverbIndex = 0;
    bool s_rspInitialized = false;
    size_t s_liveStageNext = 0;

    // Where the authoritative dampen filter state currently is: in the RSP
    // blocks (true) or back in the caller's z8::filter objects (false).
    bool s_liveStateInBlocks = false;

    uint32_t s_liveChunksRsp = 0, s_liveSyncTicks = 0, s_liveFills = 0;
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
    // CPU-side handoff costs. These are deliberately absent from shipping
    // builds: the extra COP0 reads would perturb the small regions they are
    // trying to measure. AUDIO_PROBE prints each bucket per fill below.
    uint32_t s_livePackTicks = 0;
    uint32_t s_liveWritebackTicks = 0;
    uint32_t s_liveQueueTicks = 0;
    uint32_t s_liveWrapSyncTicks = 0;
    uint32_t s_liveFinalSyncTicks = 0;
    uint32_t s_liveUnpackTicks = 0;
#endif

    void live_pack(BiquadBlock *blk, z8::filter *const *f) {
        for (int chan = 0; chan < 4; chan++) {
            lane_set(blk->coef[0], chan, f[chan]->fc1);
            lane_set(blk->coef[1], chan, f[chan]->fc2);
            lane_set(blk->coef[2], chan, f[chan]->fc3);
            lane_set(blk->coef[3], chan, f[chan]->fc4);
            lane_set(blk->coef[4], chan, f[chan]->fc5);
            lane_set(blk->state[0], chan, f[chan]->flinput);
            lane_set(blk->state[1], chan, f[chan]->fllinput);
            lane_set(blk->state[2], chan, f[chan]->floutput);
            lane_set(blk->state[3], chan, f[chan]->flloutput);
        }
        // Lanes 4-7 carry no channel, but the kernel is an 8-lane machine and
        // runs them regardless. Zeroed so they stay quiet.
        for (int lane = 4; lane < 8; lane++) {
            for (int c = 0; c < 5; c++) lane_set(blk->coef[c], lane, 0);
            for (int st = 0; st < 4; st++) lane_set(blk->state[st], lane, 0);
        }
    }

    void live_unpack(BiquadBlock const *blk, z8::filter *const *f) {
        for (int chan = 0; chan < 4; chan++) {
            f[chan]->flinput   = lane_get(blk->state[0], chan);
            f[chan]->fllinput  = lane_get(blk->state[1], chan);
            f[chan]->floutput  = lane_get(blk->state[2], chan);
            f[chan]->flloutput = lane_get(blk->state[3], chan);
        }
    }

    // Wait for everything in flight and hand the filter state back to the
    // caller's objects. Cheap and idempotent when the RSP does not hold it.
    void live_sync_out(z8::filter *const *f1, z8::filter *const *f2) {
        if (!s_liveStateInBlocks) return;
        uint32_t const t0 = TICKS_READ();
        rspq_highpri_sync();
        uint32_t const syncTicks = TICKS_SINCE(t0);
        s_liveSyncTicks += syncTicks;
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
        s_liveFinalSyncTicks += syncTicks;
        uint32_t const unpackStart = TICKS_READ();
#endif
        live_unpack(s_liveDamp1, f1);
        live_unpack(s_liveDamp2, f2);
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
        s_liveUnpackTicks += TICKS_SINCE(unpackStart);
#endif
        s_liveStateInBlocks = false;
    }

    // --- live verification -----------------------------------------------
    //
    // Re-derives a whole fill with an independent CPU implementation and diffs
    // the finished buffer against it, on real cart audio.
    //
    // The synthetic tests in this file already prove the kernels' arithmetic
    // (test_chain runs the same three commands and matches bit for bit), so
    // what this is actually aimed at is everything the switchover added
    // *around* that arithmetic and which no synthetic block can reach: filter
    // state surviving the pack/unpack boundary and many chunks in a row, the
    // uncached-block hazard the declaration above describes, staging slots
    // being reused while the RSP may still be reading them, the damp-varies
    // fallback handing state over correctly, and each chunk's output landing
    // at the right offset in the audio buffer. A wrong answer to any of those
    // is silent -- it sounds like nothing, or like a filter slowly drifting.
    //
    // Deliberately its own implementation rather than a call into Audio.cpp's
    // loop: two implementations that agree is evidence, one implementation
    // compared against itself is not.
    //
    // It models the whole fill, running its own filter chain straight through
    // without ever resyncing from the live one, and diffs the entire finished
    // buffer at fill_end rather than chunk by chunk. Resyncing per chunk would
    // have been the easy version and a much weaker one: it would re-seed the
    // model from the very state it is supposed to be checking, so filter state
    // drifting across chunk boundaries -- the failure this is most for --
    // would be invisible.
    //
    // Costs the CPU model plus one buffer compare per fill, and forces no
    // extra sync (fill_end syncs regardless). Still off by default: it re-does
    // on the CPU precisely the work the RSP was brought in to take away, so
    // any timing measured with it on is meaningless.
#if defined(FAKE08_AUDIO_RSP_VERIFY)
    constexpr bool kVerifyLiveChunks = true;
#else
    constexpr bool kVerifyLiveChunks = false;
#endif

    z8::filter s_verifyF1[4], s_verifyF2[4];
#if defined(FAKE08_AUDIO_RSP_VERIFY)
    fixed16_t s_verifyReverb[4][kReverbRingSize] = {};
    size_t s_verifyReverbIndex = 0;
#endif
    bool s_verifyValid = false;
    uint32_t s_verifyChunks = 0, s_verifyMismatches = 0, s_verifyFills = 0;
    uint32_t const *s_verifyOutBase = nullptr;
    size_t s_verifyCount = 0;
    alignas(8) uint32_t s_verifyExpected[kMaxAudioFrames];

    // Models one chunk -- taken or declined -- into s_verifyExpected.
    void live_verify_chunk(const fixed16_t (*value)[4],
                           const fixed16_t (*reverb1)[4],
                           const fixed16_t (*reverb2)[4],
                           const fixed16_t (*damp1)[4],
                           const fixed16_t (*damp2)[4], size_t len,
                           uint8_t distortA, uint8_t distortB,
                           uint32_t const *out) {
        if (s_verifyCount == 0) s_verifyOutBase = out;
        if (s_verifyCount + len > kMaxAudioFrames) return;
        uint32_t *expected_out = &s_verifyExpected[s_verifyCount];
        s_verifyCount += len;

        s_verifyChunks++;
        for (size_t k = 0; k < len; k++) {
            int32_t channel_mix = 0;
            for (int chan = 0; chan < 4; chan++) {
                fixed16_t v = value[k][chan];
#if defined(FAKE08_AUDIO_RSP_VERIFY)
                size_t shortTap = s_verifyReverbIndex + kReverbShortTap;
                if (shortTap >= kReverbRingSize) shortTap -= kReverbRingSize;
                if (reverb1[k][chan] > 0)
                    v += fixed16_mul(
                        reverb1[k][chan],
                        fixed16_mul(s_verifyReverb[chan][shortTap],
                                    fixed16_from_float(0.5f)));
                if (reverb2[k][chan] > 0)
                    v += fixed16_mul(
                        reverb2[k][chan],
                        fixed16_mul(s_verifyReverb[chan][s_verifyReverbIndex],
                                    fixed16_from_float(0.5f)));
                s_verifyReverb[chan][s_verifyReverbIndex] = v;
#else
                (void)reverb1;
                (void)reverb2;
#endif
                v = fixed16_lerp(v, s_verifyF1[chan].run_fixed(v), damp1[k][chan]);
                v = fixed16_lerp(v, s_verifyF2[chan].run_fixed(v), damp2[k][chan]);
                fixed16_t vc = fixed16_clamp(v, fixed16_from_float(-0.99f), fixed16_from_float(0.99f));
                int16_t cs = (int16_t)fixed16_trunc(fixed16_mul(fixed16_from_int(32767), vc));
                if (distortA & (1 << chan)) {
                    int32_t mag = cs < 0 ? -(int32_t)cs : (int32_t)cs;
                    mag &= 0xf000;
                    cs = (int16_t)(cs < 0 ? -mag : mag);
                } else if (distortB & (1 << chan)) {
                    cs = (int16_t)(cs & 0xf007);
                }
                channel_mix += cs;
            }
            int32_t s = channel_mix < -32767 ? -32767 : (channel_mix > 32767 ? 32767 : channel_mix);
            expected_out[k] = ((uint32_t)(uint16_t)s << 16) | (uint16_t)s;
#if defined(FAKE08_AUDIO_RSP_VERIFY)
            if (++s_verifyReverbIndex == kReverbRingSize)
                s_verifyReverbIndex = 0;
#endif
        }
    }

    // Diffs the finished fill. Called from fill_end, after the sync.
    void live_verify_fill() {
        for (size_t i = 0; i < s_verifyCount; i++) {
            if (s_verifyOutBase[i] == s_verifyExpected[i]) continue;
            if (s_verifyMismatches++ < 8) {
                debugf("RSP live MISMATCH fill=%lu frame=%u cpu=%08lx rsp=%08lx\n",
                    s_verifyFills, (unsigned)i, (unsigned long)s_verifyExpected[i],
                    (unsigned long)s_verifyOutBase[i]);
            }
        }
        s_verifyCount = 0;

        if (++s_verifyFills % 256 == 0) {
            debugf("RSP live verify: %lu fills, %lu chunks, %lu mismatched frames\n",
                s_verifyFills, s_verifyChunks, s_verifyMismatches);
        }
    }
    // Filter state carried across several chunks in a row, the way a real fill
    // does it -- the one property of the live path that no single-block test
    // can reach.
    //
    // It needs its own test rather than riding on cart audio, and the reason is
    // worth recording. Verifying the live path against a CPU model on the
    // bundled cart looked like strong evidence (14336 chunks, zero mismatches)
    // and was not: that cart peaks around 7 of 32767, so a filter-state error
    // stays far below the one-LSB granularity of the int16 output and is
    // invisible no matter how wrong it is. Deliberately re-seeding the RSP's
    // state from a stale copy on every chunk changed nothing there. This runs
    // full-scale values through four consecutive chunks with the blocks
    // retained between them, exactly as the live path does, and compares
    // against a CPU chain that never restarts -- so a broken hand-off shows up
    // as a large difference rather than a rounding one.
    void n64_audio_rsp_test_chunk_continuity() {
        constexpr int kChunks = kContinuityChunks;
        constexpr uint8_t kDistortA = 0b0101;
        constexpr uint8_t kDistortB = 0b1010;
        static z8::filter d1[4], d2[4];
        for (int chan = 0; chan < 4; chan++) {
            d1[chan].init(z8::filter::type::highshelf, 2400.0f, 1.0f, -6.0f);
            d2[chan].init(z8::filter::type::lpf, 1600.0f + 200.0f * chan, 1.0f, 0.0f);
        }
        z8::filter *f1[4], *f2[4];
        for (int chan = 0; chan < 4; chan++) { f1[chan] = &d1[chan]; f2[chan] = &d2[chan]; }

        static fixed16_t values[kChunks][kMixSamples][4];
        static fixed16_t reverbs[kChunks][kMixSamples][4][2];
        static fixed16_t damps[kChunks][kMixSamples][4][2];
        uint32_t rng = 0xC0DE99;
        for (int c = 0; c < kChunks; c++)
            for (size_t i = 0; i < kMixSamples; i++)
                for (int chan = 0; chan < 4; chan++) {
                    rng = rng * 1664525u + 1013904223u;
                    // Full scale, so a state error cannot hide under a rounding
                    // step the way it does on the bundled cart.
                    values[c][i][chan] = (fixed16_t)((int32_t)(rng % 131072u) - 65536);
                    reverbs[c][i][chan][0] =
                        (fixed16_t)((i * 3 + chan * 7 + c) & 31)
                        * (FIXED16_ONE / 32);
                    reverbs[c][i][chan][1] =
                        FIXED16_ONE
                        - (fixed16_t)((i + chan * 5 + c * 3) & 31)
                          * (FIXED16_ONE / 32);
                    // Ramping, and different per channel, so the per-sample
                    // dampen path is live throughout.
                    damps[c][i][chan][0] = FIXED16_ONE - (fixed16_t)(i * (FIXED16_ONE / 64));
                    damps[c][i][chan][1] = (fixed16_t)(i * (FIXED16_ONE / 128))
                                         + (fixed16_t)(chan * (FIXED16_ONE / 8));
                }

        // Drive the real entry point, so this tests the shipping code path and
        // not a copy of it.
        n64_audio_rsp_reset();
        static fixed16_t cpuReverb[4][kReverbRingSize];
        for (size_t pos = 0; pos < kReverbRingSize; ++pos) {
            for (int chan = 0; chan < 4; ++chan) {
                fixed16_t const seed =
                    (fixed16_t)((int)((pos * 97 + chan * 811) & 0xFFFF) - 32768);
                cpuReverb[chan][pos] = seed;
                lane_set(s_liveReverbRing[pos], chan, seed);
#if defined(FAKE08_AUDIO_RSP_VERIFY)
                s_verifyReverb[chan][pos] = seed;
#endif
            }
        }
#if defined(FAKE08_AUDIO_RSP_VERIFY)
        s_verifyReverbIndex = 0;
#endif
        live_pack(s_liveDamp1, f1);
        live_pack(s_liveDamp2, f2);
        s_liveStateInBlocks = true;
        s_liveStageNext = 0;
        for (int c = 0; c < kChunks; c++) {
            N64AudioRspChunk chunk = n64_audio_rsp_begin_chunk(f1, f2);
            for (size_t i = 0; i < kMixSamples; i++) {
                for (int chan = 0; chan < 4; chan++) {
                    effect_set(chunk.value[i], chan, values[c][i][chan]);
                    n64_audio_rsp_stage_reverb(
                        chunk, i, chan,
                        reverbs[c][i][chan][0], reverbs[c][i][chan][1]);
                    n64_audio_rsp_stage_damp(
                        chunk, i, chan,
                        damps[c][i][chan][0], damps[c][i][chan][1]);
                }
            }
            n64_audio_rsp_submit_chunk(
                chunk, kMixSamples, kDistortA, kDistortB,
                &s_continuityOut[c * kMixSamples]);
        }
        rspq_highpri_sync();
        live_unpack(s_liveDamp1, f1);
        live_unpack(s_liveDamp2, f2);
        s_liveStateInBlocks = false;
        s_liveStageNext = 0;

        // CPU chain, run straight through all four chunks with no restart.
        static z8::filter c1[4], c2[4];
        for (int chan = 0; chan < 4; chan++) {
            c1[chan].init(z8::filter::type::highshelf, 2400.0f, 1.0f, -6.0f);
            c2[chan].init(z8::filter::type::lpf, 1600.0f + 200.0f * chan, 1.0f, 0.0f);
        }
        int failures = 0, maxDiff = 0;
        size_t reverbIndex = 0;
        for (int c = 0; c < kChunks; c++) {
            for (size_t i = 0; i < kMixSamples; i++) {
                int32_t mix = 0;
                for (int chan = 0; chan < 4; chan++) {
                    fixed16_t x = values[c][i][chan];
                    size_t shortTap = reverbIndex + kReverbShortTap;
                    if (shortTap >= kReverbRingSize)
                        shortTap -= kReverbRingSize;
                    x += fixed16_mul(
                        reverbs[c][i][chan][0],
                        fixed16_mul(cpuReverb[chan][shortTap],
                                    fixed16_from_float(0.5f)));
                    x += fixed16_mul(
                        reverbs[c][i][chan][1],
                        fixed16_mul(cpuReverb[chan][reverbIndex],
                                    fixed16_from_float(0.5f)));
                    cpuReverb[chan][reverbIndex] = x;
                    x = fixed16_lerp(x, c1[chan].run_fixed(x), damps[c][i][chan][0]);
                    x = fixed16_lerp(x, c2[chan].run_fixed(x), damps[c][i][chan][1]);
                    fixed16_t xc = fixed16_clamp(x, fixed16_from_float(-0.99f), fixed16_from_float(0.99f));
                    int16_t cs = (int16_t)fixed16_trunc(
                        fixed16_mul(fixed16_from_int(32767), xc));
                    if (kDistortA & (1 << chan)) {
                        int32_t mag = cs < 0 ? -(int32_t)cs : (int32_t)cs;
                        mag &= 0xf000;
                        cs = (int16_t)(cs < 0 ? -mag : mag);
                    } else if (kDistortB & (1 << chan)) {
                        cs = (int16_t)(cs & 0xf007);
                    }
                    mix += cs;
                }
                int32_t sm = mix < -32767 ? -32767 : (mix > 32767 ? 32767 : mix);
                uint32_t expected = ((uint32_t)(uint16_t)sm << 16) | (uint16_t)sm;
                uint32_t actual = s_continuityOut[c * kMixSamples + i];
                if (++reverbIndex == kReverbRingSize) reverbIndex = 0;
                if (expected == actual) continue;
                failures++;
                int d = (int)((int16_t)(expected & 0xFFFF) - (int16_t)(actual & 0xFFFF));
                if (d < 0) d = -d;
                if (d > maxDiff) maxDiff = d;
            }
        }
        debugf("RSP fused reverb/filter/distort/mix: %u/%u frames match CPU oracle across %d chunks (max diff %d)\n",
            (unsigned)(kChunks * kMixSamples - failures), (unsigned)(kChunks * kMixSamples),
            kChunks, maxDiff);

        // Exercise the common no-reverb branch explicitly. The arithmetic
        // oracle above deliberately keeps both taps active; without this
        // dispatch, a bad branch around them only appears on the cart's first
        // live chunk and looks like an unrelated emulator exit.
        static fixed16_t zeroV[kMixSamples][4];
        static fixed16_t zeroDamp1[kMixSamples][4];
        static fixed16_t zeroDamp2[kMixSamples][4];
        for (size_t i = 0; i < kMixSamples; ++i)
            for (int chan = 0; chan < 4; ++chan) {
                zeroV[i][chan] = values[0][i][chan];
                zeroDamp1[i][chan] = damps[0][i][chan][0];
                zeroDamp2[i][chan] = damps[0][i][chan][1];
            }
        n64_audio_rsp_mix_chunk(
            zeroV, zeroDamp1, zeroDamp2, kMixSamples, 0, 0,
            s_continuityOut, f1, f2);
        rspq_highpri_sync();
        debugf("RSP fused zero-reverb branch: dispatch completed\n");

        // This drove the real entry point, so it also drove the live verifier:
        // it left 128 modelled frames and a seed taken from this test's
        // filters in there. Clear it, or the first real fill diffs its own
        // output against this test's leftovers and reports mismatches that are
        // pure bookkeeping.
        s_verifyCount = 0;
        s_verifyChunks = 0;
        s_verifyValid = false;
        s_verifyOutBase = nullptr;
    }

#if defined(FAKE08_AUDIO_OSC_KERNEL) && defined(FAKE08_AUDIO_RSP_VERIFY)
    void n64_audio_rsp_test_oscillator_stage() {
        struct OscCase {
            uint8_t instrument;
            uint8_t filters;
            fixed16_t phi;
            fixed16_t dphi;
            uint8_t samples;
            const char *name;
        };
        constexpr fixed16_t kPhi0 = 12345;
        constexpr fixed16_t kDphi = 1483;
        constexpr OscCase cases[] = {
            { z8::synth::INST_TRIANGLE, 0, kPhi0,              kDphi, 32, "triangle" },
            { z8::synth::INST_SAW, 0,   kPhi0,                kDphi, 32, "saw" },
            { z8::synth::INST_SAW, 0x4, kPhi0,                kDphi, 32, "saw-buzz-c0" },
            { z8::synth::INST_SAW, 0x4, FIXED16_ONE + kPhi0,  kDphi, 32, "saw-buzz-c1" },
            { z8::synth::INST_SAW, 0x5, kPhi0,                kDphi, 32, "saw-buzz-fx-c0" },
            { z8::synth::INST_SAW, 0x5, FIXED16_ONE + kPhi0,  kDphi, 32, "saw-buzz-fx-c1" },
            { z8::synth::INST_PULSE, 0, kPhi0,                kDphi, 32, "pulse" },
            { z8::synth::INST_PULSE, 0x4, kPhi0,              kDphi, 32, "pulse-buzz" },
            { z8::synth::INST_SQUARE, 0, kPhi0,               kDphi, 32, "square" },
            { z8::synth::INST_SQUARE, 0x4, kPhi0,             kDphi, 32, "square-buzz" },
            { z8::synth::INST_TILTED_SAW, 0, kPhi0,          kDphi, 32, "tiltsaw" },
            { z8::synth::INST_TILTED_SAW, 0x4, kPhi0,        kDphi, 32, "tiltsaw-buzz" },
            { z8::synth::INST_TILTED_SAW, 0, 57344,          1,     32, "tiltsaw-edge-plain" },
            { z8::synth::INST_TILTED_SAW, 0x4, 63897,        1,     32, "tiltsaw-edge-buzz" },
            { z8::synth::INST_ORGAN, 0, kPhi0,                kDphi, 32, "organ" },
            { z8::synth::INST_ORGAN, 0, 0,                    1,     32, "organ-edge-zero" },
            { z8::synth::INST_ORGAN, 0, FIXED16_ONE / 2,      1,     32, "organ-edge-half" },
            { z8::synth::INST_ORGAN, 0, FIXED16_ONE - 16,     1,     32, "organ-edge-wrap" },
            { z8::synth::INST_SAW, 0x4, FIXED16_ONE / 2,      1,     32, "saw-buzz-edge-c0" },
            { z8::synth::INST_SAW, 0x4, FIXED16_ONE * 3 / 2,  1,     32, "saw-buzz-edge-c1" },
        };
        static z8::filter d1[4], d2[4];
        z8::filter *f1[4], *f2[4];
        for (int chan = 0; chan < 4; ++chan) {
            d1[chan].init(z8::filter::type::highshelf,
                          2400.0f, 1.0f, -6.0f);
            d2[chan].init(z8::filter::type::lpf,
                          1600.0f, 1.0f, 0.0f);
            f1[chan] = &d1[chan];
            f2[chan] = &d2[chan];
        }

        for (OscCase const &c : cases) {
          for (int testChannel = 0; testChannel < 4; ++testChannel) {
            n64_audio_rsp_reset();
            N64AudioRspChunk chunk = n64_audio_rsp_begin_chunk(f1, f2);
            for (size_t i = 0; i < kMixSamples; ++i)
                for (int chan = 0; chan < 4; ++chan)
                    effect_set(chunk.value[i], chan, 0);

            N64AudioRspOscillatorLane lanes[4] = {};
            lanes[testChannel].phi = c.phi;
            lanes[testChannel].dphi = c.dphi;
            lanes[testChannel].gain = FIXED16_ONE;
            lanes[testChannel].instrument = c.instrument;
            lanes[testChannel].filters = c.filters;
            lanes[testChannel].samples = c.samples;
            bool const queued = n64_audio_rsp_queue_oscillator_stage(
                lanes, kMixSamples, chunk.value);
            n64_audio_rsp_submit_chunk(
                chunk, kMixSamples, 0, 0, s_continuityOut, queued);
            n64_audio_rsp_fill_end(f1, f2);

            z8::fixed_synth_param synth = {};
            synth.instrument = c.instrument;
            synth.filters = c.filters;
            unsigned failures = 0;
            for (size_t i = 0; i < kMixSamples; ++i) {
                synth.phi = c.phi + (fixed16_t)i * c.dphi;
                fixed16_t value = i < c.samples
                    ? z8::synth::waveform_fixed(synth) : 0;
                value = fixed16_clamp(value,
                    fixed16_from_float(-0.99f),
                    fixed16_from_float(0.99f));
                int16_t const sample = (int16_t)fixed16_trunc(
                    fixed16_mul(fixed16_from_int(32767), value));
                uint32_t const expected =
                    ((uint32_t)(uint16_t)sample << 16)
                    | (uint16_t)sample;
                if (s_continuityOut[i] != expected) {
                    if (++failures <= 3)
                        debugf("RSP oscillator-stage %s ch%d FAIL[%u]: cpu=%08lx rsp=%08lx\n",
                            c.name, testChannel, (unsigned)i, (unsigned long)expected,
                            (unsigned long)s_continuityOut[i]);
                }
            }
            debugf("RSP oscillator-stage %s ch%d: %u/%u frames match CPU oracle\n",
                c.name, testChannel, (unsigned)(kMixSamples - failures),
                (unsigned)kMixSamples);
          }
        }

        // The cart that motivated the time-vector kernel is dry in its heavy
        // interval, so its long replay cannot validate the constant-effect
        // scatter. Drive one wet voice through both reverb passes and both
        // damp filters here. The live verifier is an independent CPU model of
        // that complete chain and catches either the wrong selected lane or a
        // bad hi/lo sidecar offset.
        n64_audio_rsp_reset();
        for (int chan = 0; chan < 4; ++chan) {
            d1[chan].init(z8::filter::type::highshelf,
                          2400.0f, 1.0f, -6.0f);
            d2[chan].init(z8::filter::type::lpf,
                          1600.0f, 1.0f, 0.0f);
        }
        N64AudioRspChunk wetChunk = n64_audio_rsp_begin_chunk(f1, f2);
        for (size_t i = 0; i < kMixSamples; ++i)
            for (int chan = 0; chan < 4; ++chan)
                effect_set(wetChunk.value[i], chan, 0);
        constexpr int kWetChannel = 2;
        N64AudioRspOscillatorLane wetLanes[4] = {};
        wetLanes[kWetChannel] = {
            kPhi0, kDphi, FIXED16_ONE, z8::synth::INST_SAW, 0,
            (uint8_t)kMixSamples, 0
        };
        N64AudioRspOscillatorEffects const wetEffects = {
            FIXED16_ONE / 4, FIXED16_ONE / 8,
            FIXED16_ONE / 2, FIXED16_ONE / 3
        };
        n64_audio_rsp_stage_reverb(
            wetChunk, 0, kWetChannel,
            wetEffects.reverb1, wetEffects.reverb2);
        n64_audio_rsp_stage_damp(
            wetChunk, 0, kWetChannel,
            wetEffects.damp1, wetEffects.damp2);
        uint32_t const mismatchesBefore = s_verifyMismatches;
        bool const wetQueued = n64_audio_rsp_queue_oscillator_stage(
            wetLanes, kMixSamples, wetChunk.value, &wetEffects);
        n64_audio_rsp_submit_chunk(
            wetChunk, kMixSamples, 0, 0, s_continuityOut, wetQueued);
        n64_audio_rsp_fill_end(f1, f2);
        debugf("RSP oscillator constant effects: %u/%u frames match CPU oracle\n",
            (unsigned)(kMixSamples
                - (s_verifyMismatches - mismatchesBefore)),
            (unsigned)kMixSamples);

        s_verifyCount = 0;
        s_verifyChunks = 0;
        s_verifyValid = false;
        s_verifyOutBase = nullptr;
    }

#if defined(FAKE08_AUDIO_RSP_EVENTS)
    // Exercise the shipping event path across a complete 448-frame buffer.
    // Fifteen commands wrap the three-slot runway repeatedly; a reverb tap
    // boundary splits one nominal block, just as it does in a real fill. An
    // omitted reuse fence or descriptor/plane lifetime mistake becomes a
    // live-oracle mismatch before the cart starts rather than an intermittent
    // audio fault.
    void n64_audio_rsp_test_event_stream() {
        constexpr size_t kFrames = 448;
        alignas(16) static uint32_t outStorage[kFrames];
        data_cache_hit_writeback_invalidate(outStorage, sizeof(outStorage));
        uint32_t *out = (uint32_t *)UncachedAddr(outStorage);

        static z8::filter d1[4], d2[4];
        z8::filter *f1[4], *f2[4];
        for (int chan = 0; chan < 4; ++chan) {
            d1[chan].init(z8::filter::type::highshelf,
                          2400.0f, 1.0f, -6.0f);
            d2[chan].init(z8::filter::type::lpf,
                          1600.0f + 200.0f * chan, 1.0f, 0.0f);
            f1[chan] = &d1[chan];
            f2[chan] = &d2[chan];
        }

        n64_audio_rsp_reset();
        uint32_t const mismatchesBefore = s_verifyMismatches;
        n64_audio_rsp_event_fill_begin(kFrames);
        size_t base = 0;
        unsigned chunks = 0;
        while (base < kFrames) {
            size_t const len = std::min(
                std::min(kMixSamples, kFrames - base),
                n64_audio_rsp_chunk_limit());
            N64AudioRspChunk chunk = n64_audio_rsp_begin_chunk(f1, f2);
            for (size_t i = 0; i < len; ++i) {
                for (int chan = 0; chan < 3; ++chan)
                    effect_set(chunk.value[i], chan, 0);
                fixed16_t const fallback =
                    (fixed16_t)((int32_t)(((base + i) * 811) & 0xffff)
                                - 32768);
                effect_set(chunk.value[i], 3, fallback);
            }

            N64AudioRspOscillatorLane lanes[4] = {};
            constexpr uint8_t instruments[3] = {
                z8::synth::INST_SAW,
                z8::synth::INST_PULSE,
                z8::synth::INST_SQUARE,
            };
            for (int chan = 0; chan < 3; ++chan) {
                lanes[chan].phi =
                    (fixed16_t)(12345 + base * 1709 + chan * 8192);
                lanes[chan].dphi = (fixed16_t)(997 + chan * 211);
                lanes[chan].gain =
                    FIXED16_ONE - chan * (FIXED16_ONE / 8);
                lanes[chan].instrument = instruments[chan];
                lanes[chan].samples = (uint8_t)len;
            }
            N64AudioRspOscillatorVariableLane variable[4] = {};
            lanes[0].instrument = z8::synth::INST_TILTED_SAW;
            lanes[0].phi = lanes[0].dphi = lanes[0].gain = 0;
            lanes[0].reserved = 1;
            for (size_t i = 0; i < len; ++i) {
                variable[0].phase[i] = (uint16_t)(
                    12345 + (base + i) * 1709);
                variable[0].gain[i] = (uint16_t)(
                    FIXED16_ONE / 2 + (fixed16_t)i * 123);
            }
            bool const queued = n64_audio_rsp_queue_oscillator_stage(
                lanes, len, chunk.value, nullptr, variable);
            assertf(queued, "RSP event-stream test rejected mixed lanes");
            n64_audio_rsp_submit_chunk(
                chunk, len, 0, 0, &out[base], queued);
            base += len;
            ++chunks;
        }
        n64_audio_rsp_fill_end(f1, f2);
        assertf(n64_audio_rsp_event_wait(),
                "RSP event-stream test lost its completion fence");

        uint32_t const mismatches = s_verifyMismatches - mismatchesBefore;
        debugf("RSP streaming event ring: %u/%u frames match CPU oracle across %u chunks\n",
            (unsigned)(kFrames - mismatches), (unsigned)kFrames,
            chunks);
    }
#endif
#endif

}

size_t n64_audio_rsp_chunk_limit() {
    size_t const shortIndex =
        (s_liveReverbIndex + kReverbShortTap) % kReverbRingSize;
    size_t const longRemain = kReverbRingSize - s_liveReverbIndex;
    size_t const shortRemain = kReverbRingSize - shortIndex;
    return std::min(kMixSamples, std::min(longRemain, shortRemain));
}

N64AudioRspChunk n64_audio_rsp_begin_chunk(z8::filter *const *f1,
                                           z8::filter *const *f2) {
    if (kVerifyLiveChunks && !s_verifyValid) {
        // Once, ever: adopt the live filter state as the model's starting
        // point. From here it runs on its own and never resyncs -- that
        // independence is what makes a match mean something.
        for (int chan = 0; chan < 4; chan++) {
            s_verifyF1[chan] = *f1[chan];
            s_verifyF2[chan] = *f2[chan];
        }
        s_verifyValid = true;
    }

    if (!s_liveStateInBlocks) {
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
        uint32_t const packStart = TICKS_READ();
#endif
        live_pack(s_liveDamp1, f1);
        live_pack(s_liveDamp2, f2);
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
        s_livePackTicks += TICKS_SINCE(packStart);
#endif
        s_liveStateInBlocks = true;
    }

#if defined(FAKE08_AUDIO_RSP_RESIDENT)
    // The first chunk is the safe point at which the CPU-authored filter
    // blocks are complete. Queue the resident prologue before any fused tail;
    // all following chunks in this fill then reuse the two DMEM blocks until
    // fill_end queues the matching state writeback.
    if (s_eventFillActive && !s_residentFillQueued) {
        rspq_highpri_begin();
        rspq_write(s_synthOverlayId, kSynthCmdResidentBegin,
            (uint32_t)PhysicalAddr(s_liveDamp1),
            (uint32_t)PhysicalAddr(s_liveDamp2));
        rspq_highpri_end();
        s_residentFillQueued = true;
    }
#endif

    if (s_liveStageNext >= kLiveStageChunks) {
        // Wrapped: the slot about to be reused may still be in flight. Only
        // three chunks can be in flight because this ring deliberately fits
        // in the VR4300's 8KB D-cache, so a normal 448-frame fill wraps often.
        uint32_t const t0 = TICKS_READ();
        rspq_highpri_sync();
        uint32_t const syncTicks = TICKS_SINCE(t0);
        s_liveSyncTicks += syncTicks;
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
        s_liveWrapSyncTicks += syncTicks;
#endif
        s_liveStageNext = 0;
    }
    size_t const slot = s_liveStageNext++;
    EffectPair *stage = s_liveStage[slot];
    EffectPair *reverbA = s_liveReverbAmt1[slot];
    EffectPair *reverbB = s_liveReverbAmt2[slot];
    EffectPair *dampA = s_liveDampAmt1[slot];
    EffectPair *dampB = s_liveDampAmt2[slot];
    return {
        stage, reverbA, reverbB, dampA, dampB, slot,
        false, 0, false, 0
    };
}

void n64_audio_rsp_submit_chunk(N64AudioRspChunk chunk,
                                size_t len, uint8_t distortA, uint8_t distortB,
                                void *out, bool oscillatorStage) {
    if (len == 0) return;
    assertf(len <= kMixSamples, "n64_audio_rsp_submit_chunk: %zu > kernel block %zu",
            len, kMixSamples);
    assertf(len <= n64_audio_rsp_chunk_limit(),
            "n64_audio_rsp_submit_chunk: %zu crosses reverb ring boundary", len);

    EffectPair *stage = chunk.value;
    EffectPair *reverbA = chunk.reverb1;
    EffectPair *reverbB = chunk.reverb2;
    EffectPair *dampA = chunk.damp1;
    EffectPair *dampB = chunk.damp2;

    if (kVerifyLiveChunks) {
        fixed16_t value[kMixSamples][4];
        fixed16_t reverb1[kMixSamples][4];
        fixed16_t reverb2[kMixSamples][4];
        fixed16_t damp1[kMixSamples][4];
        fixed16_t damp2[kMixSamples][4];
        for (size_t k = 0; k < len; ++k) {
            for (int chan = 0; chan < 4; ++chan) {
                value[k][chan] = effect_get(stage[k], chan);
#if defined(FAKE08_AUDIO_OSC_KERNEL)
                if (oscillatorStage
                    && k < s_oscillatorLanes[chan].samples) {
                    z8::fixed_synth_param synth = {};
                    fixed16_t gain = s_oscillatorLanes[chan].gain;
                    if (s_oscillatorLanes[chan].reserved != 0) {
                        synth.phi =
                            s_oscillatorVariable[chan].phase[k];
                        gain = s_oscillatorVariable[chan].gain[k];
                    } else {
                        synth.phi = s_oscillatorLanes[chan].phi
                            + (fixed16_t)k
                                * s_oscillatorLanes[chan].dphi;
                    }
                    synth.instrument =
                        s_oscillatorLanes[chan].instrument;
                    synth.filters = s_oscillatorLanes[chan].filters;
                    fixed16_t const waveform =
                        z8::synth::waveform_fixed(synth);
                    value[k][chan] = fixed16_clamp(
                        fixed16_mul(waveform,
                                    gain),
                        -FIXED16_ONE, FIXED16_ONE);
                }
#endif
                reverb1[k][chan] =
                    chunk.reverbStaged ? effect_get(reverbA[k], chan) : 0;
                reverb2[k][chan] =
                    chunk.reverbStaged ? effect_get(reverbB[k], chan) : 0;
                damp1[k][chan] =
                    chunk.dampStaged ? effect_get(dampA[k], chan) : 0;
                damp2[k][chan] =
                    chunk.dampStaged ? effect_get(dampB[k], chan) : 0;
#if defined(FAKE08_AUDIO_OSC_KERNEL)
                if (oscillatorStage && s_oscillatorEffectsValid
                    && s_oscillatorLanes[chan].samples != 0) {
                    reverb1[k][chan] = s_oscillatorEffects.reverb1;
                    reverb2[k][chan] = s_oscillatorEffects.reverb2;
                    damp1[k][chan] = s_oscillatorEffects.damp1;
                    damp2[k][chan] = s_oscillatorEffects.damp2;
                }
#endif
            }
        }
        live_verify_chunk(value, reverb1, reverb2, damp1, damp2, len,
                          distortA, distortB, (uint32_t const *)out);
    }

    // The staging ring is cached (unlike the filter blocks above): the CPU
    // writes it and the RSP only reads it, so one writeback per chunk is all
    // the coherency it needs, and cached stores are several times cheaper
    // than uncached ones for the 128 lane writes this loop just did.
    //
    // Do not invalidate these lines. The RSP never writes them, and slot reuse
    // is fenced above, so their cached contents cannot become stale. Keeping
    // the clean value planes resident is important on the VR4300: the full
    // three-slot value ring is only 1.5KB, while writeback+invalidate forced
    // every subsequent staging store to refill a line we were about to
    // overwrite.
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
    uint32_t const writebackStart = TICKS_READ();
#endif
    data_cache_hit_writeback(stage, len * sizeof(EffectPair));
    // The compact value planes are the always-hot 1.5KB ring and stay cached.
    // Effect planes are rare, but retaining all four across three slots would
    // consume another 6KB and leave essentially none of the 8KB D-cache for
    // the state machine. Write them back and evict them after a wet chunk;
    // refilling on the next effect is cheaper than poisoning every later dry
    // sample and the Lua step.
    if (chunk.reverbMask & 1)
        data_cache_hit_writeback_invalidate(
            reverbA, len * sizeof(EffectPair));
    if (chunk.reverbMask & 2)
        data_cache_hit_writeback_invalidate(
            reverbB, len * sizeof(EffectPair));
    if (chunk.dampMask & 1)
        data_cache_hit_writeback_invalidate(dampA, len * sizeof(EffectPair));
    if (chunk.dampMask & 2)
        data_cache_hit_writeback_invalidate(dampB, len * sizeof(EffectPair));

    size_t const shortIndex =
        (s_liveReverbIndex + kReverbShortTap) % kReverbRingSize;
    ChainDescriptor &desc = s_liveDescriptor[chunk.slot];
    desc.out = (uint32_t)PhysicalAddr(out);
    desc.stage = (uint32_t)PhysicalAddr(stage);
    desc.reverb1 = (uint32_t)PhysicalAddr(reverbA);
    desc.reverb2 = (uint32_t)PhysicalAddr(reverbB);
    // A null damp plane tells the RSP to advance that biquad's state but keep
    // the dry sample, avoiding the plane DMA and zero-weight lerp.
    desc.damp1 =
        (chunk.dampMask & 1) ? (uint32_t)PhysicalAddr(dampA) : 0;
    desc.damp2 =
        (chunk.dampMask & 2) ? (uint32_t)PhysicalAddr(dampB) : 0;
    desc.filter1 = (uint32_t)PhysicalAddr(s_liveDamp1);
    desc.filter2 = (uint32_t)PhysicalAddr(s_liveDamp2);
    desc.ringLong =
        (uint32_t)PhysicalAddr(&s_liveReverbRing[s_liveReverbIndex]);
    desc.ringShort =
        (uint32_t)PhysicalAddr(&s_liveReverbRing[shortIndex]);
    desc.packed =
        ((uint32_t)chunk.reverbMask << 16)
        | ((uint32_t)distortB << 12) | ((uint32_t)distortA << 8)
        | (uint32_t)len;
#if defined(FAKE08_AUDIO_RSP_RESIDENT)
    if (s_eventFillActive)
        desc.packed |= kResidentPackedFlag;
#endif
    // An active oscillator sidecar runs at the head of SynthCmd_FusedChain.
    // Its physical address occupies the low 24 bits; the high byte carries
    // its destination channel and bit 16 of its starting phase.
    desc.reserved = 0;
#if defined(FAKE08_AUDIO_OSC_KERNEL)
#if defined(FAKE08_AUDIO_RSP_EVENTS)
    if (s_eventFillActive) {
        if (oscillatorStage) {
            EventChunkDescriptor &event = s_eventDescriptor[chunk.slot];
            std::memcpy(event.lane, s_oscillatorLanes,
                        sizeof(event.lane));
            for (int channel = 0; channel < 4; ++channel) {
                if (event.lane[channel].samples == 0) continue;
                ++s_eventLanes;
                s_eventSamples += event.lane[channel].samples;
                if (event.lane[channel].reserved != 0) {
                    event.variable[channel] =
                        s_oscillatorVariable[channel];
                    data_cache_hit_writeback_invalidate(
                        &event.variable[channel],
                        sizeof(event.variable[channel]));
                }
            }
            // High bit marks the sidecar as a four-lane event vector. Physical
            // RDRAM addresses occupy only the low 24 bits on N64.
            desc.reserved =
                ((uint32_t)PhysicalAddr(&event) & 0x00ffffffu)
                | 0x80000000u;
            data_cache_hit_writeback_invalidate(
                event.lane, sizeof(event.lane));
        }
    } else
#endif
    if (oscillatorStage) {
        OscillatorSidecar *sidecar =
            &s_liveOscillatorDescriptor[chunk.slot];
        int channel = 0;
        while (channel < 4 && s_oscillatorLanes[channel].samples == 0)
            ++channel;
        assertf(channel < 4,
                "oscillator stage queued without an eligible voice");
        sidecar->oscillator = s_oscillatorLanes[channel];
        sidecar->effects = s_oscillatorEffects;
        data_cache_hit_writeback_invalidate(
            sidecar, sizeof(*sidecar));
        // High-byte metadata: bits 1:0 select the destination channel and
        // bit 2 carries the SAW-buzz two-cycle phase bit. Bit 3 asks each
        // effect pass to scatter the constant gains from the sidecar.
        uint8_t const metadata = (uint8_t)channel
            | (uint8_t)(((s_oscillatorCycleMask >> channel) & 1u) << 2)
            | (s_oscillatorEffectsValid ? 0x08u : 0u);
        desc.reserved =
            ((uint32_t)PhysicalAddr(sidecar) & 0x00ffffffu)
            | ((uint32_t)metadata << 24);
    }
#endif
    // Descriptors are tiny and sit near rspq's own hot queue state in the
    // direct-mapped cache. Invalidate them after writeback: retaining the
    // staging value planes matters, retaining these descriptor lines does not.
    data_cache_hit_writeback_invalidate(&desc, sizeof(desc));
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
    s_liveWritebackTicks += TICKS_SINCE(writebackStart);
    uint32_t const queueStart = TICKS_READ();
#endif

    // Queued, not waited on: the CPU returns to the next chunk's front half
    // while the RSP works. rspq_highpri_begin explicitly supports stacking
    // sequences like this (it skips the epilog to enqueue more than one), and
    // rspq_highpri_end flushes, so the RSP starts on this chunk immediately.
    rspq_highpri_begin();
    rspq_write(s_synthOverlayId, 5, PhysicalAddr(&desc));
    rspq_highpri_end();
#if defined(FAKE08_AUDIO_RSP_EVENTS)
    if (s_eventFillActive) {
        s_eventFrameNext += len;
    }
#endif
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
    s_liveQueueTicks += TICKS_SINCE(queueStart);
#endif

    s_liveChunksRsp++;
    s_liveReverbIndex += len;
    if (s_liveReverbIndex == kReverbRingSize) s_liveReverbIndex = 0;
}

void n64_audio_rsp_mix_chunk(const fixed16_t (*value)[4],
                             const fixed16_t (*damp1)[4],
                             const fixed16_t (*damp2)[4],
                             size_t len, uint8_t distortA, uint8_t distortB,
                             void *out,
                             z8::filter *const *f1, z8::filter *const *f2) {
    if (len == 0) return;
    assertf(len <= kMixSamples, "n64_audio_rsp_mix_chunk: %zu > kernel block %zu", len, kMixSamples);

    N64AudioRspChunk chunk = n64_audio_rsp_begin_chunk(f1, f2);
    for (size_t k = 0; k < len; k++) {
        for (int chan = 0; chan < 4; chan++) {
            effect_set(chunk.value[k], chan, value[k][chan]);
            effect_set(chunk.reverb1[k], chan, 0);
            effect_set(chunk.reverb2[k], chan, 0);
            n64_audio_rsp_stage_damp(
                chunk, k, chan, damp1[k][chan], damp2[k][chan]);
        }
    }
    n64_audio_rsp_submit_chunk(chunk, len, distortA, distortB, out);

}

bool n64_audio_rsp_queue_waveform(int slot, fixed16_t phi, fixed16_t dphi,
                                  uint8_t instrument, uint8_t filters,
                                  size_t count) {
    if (slot < 0 || slot >= 4 || count == 0 || count > kWaveBlockSamples ||
        instrument >= z8::synth::INST_NOISE || (filters & ~kFilterBuzz) != 0)
        return false;
    // A pending slot is never overwritten: the consumer owns the only wait
    // for it. This also makes accidental descriptor churn fall back cleanly.
    if (s_wavePrefetchPending[slot]) return false;
    data_cache_hit_writeback_invalidate(&s_wavePrefetch[slot],
                                        sizeof(s_wavePrefetch[slot]));
    rspq_highpri_begin();
    rspq_write(s_synthOverlayId, 2,
        PhysicalAddr(&s_wavePrefetch[slot]), (uint32_t)phi, (uint32_t)dphi,
        wave_block_arg(instrument, filters, count));
    rspq_highpri_end();
    s_wavePrefetchPending[slot] = true;
    return true;
}

bool n64_audio_rsp_wait_waveform(int slot, fixed16_t *out, size_t count) {
    if (slot < 0 || slot >= 4 || !out || count == 0 ||
        count > kWaveBlockSamples || !s_wavePrefetchPending[slot])
        return false;
    rspq_highpri_sync();
    for (size_t i = 0; i < count; ++i)
        out[i] = ((int32_t)s_wavePrefetch[slot].hi[i] << 16) |
                 (uint32_t)s_wavePrefetch[slot].lo[i];
    s_wavePrefetchPending[slot] = false;
    return true;
}

bool n64_audio_rsp_queue_oscillator_stage(
    const N64AudioRspOscillatorLane lanes[4], size_t count,
    N64AudioRspEffectPair *fallbackStage,
    const N64AudioRspOscillatorEffects *constantEffects,
    const N64AudioRspOscillatorVariableLane *variableLanes) {
#if !defined(FAKE08_AUDIO_OSC_KERNEL)
    (void)lanes;
    (void)count;
    (void)fallbackStage;
    (void)constantEffects;
    (void)variableLanes;
    return false;
#else
    if (!lanes || !fallbackStage || count == 0 || count > 32 ||
        !s_synthOverlayId)
        return false;
    bool any = false;
    bool multiple = false;
    uint8_t cycleMask = 0;
    for (int chan = 0; chan < 4; ++chan) {
        if (lanes[chan].samples != 0 && lanes[chan].samples != count)
            return false;
        if (lanes[chan].samples != 0) {
            if (lanes[chan].reserved > 1
                || (lanes[chan].reserved != 0 && !variableLanes))
                return false;
            multiple |= any;
            any = true;
        }
        if ((lanes[chan].phi & FIXED16_ONE) != 0)
            cycleMask |= (uint8_t)(1u << chan);
    }
    // The original in-overlay kernel consumes all eight vector lanes for one
    // voice. The event overlay runs those time-vector passes serially before
    // the fused tail starts, so it accepts all four simultaneous candidates.
#if defined(FAKE08_AUDIO_RSP_EVENTS)
    if (!any) return false;
#else
    if (!any || multiple) return false;
#endif
    std::memcpy(s_oscillatorLanes, lanes, sizeof(s_oscillatorLanes));
    if (variableLanes) {
        for (int channel = 0; channel < 4; ++channel) {
            if (lanes[channel].reserved == 0) continue;
            s_oscillatorVariable[channel] = variableLanes[channel];
        }
    }
    s_oscillatorCycleMask = cycleMask;
    s_oscillatorEffectsValid = constantEffects != nullptr;
    if (constantEffects) s_oscillatorEffects = *constantEffects;
    // submit_chunk copies this tail into its per-slot chain descriptor. The
    // fallback plane is already the descriptor's normal `stage` pointer, so
    // no second flush or rspq command is needed here.
    (void)fallbackStage;
    return true;
#endif
}

#if defined(FAKE08_AUDIO_OSC_KERNEL)
namespace {
    __attribute__((noinline))
    void render_oscillator_lane_to_fallback(
        N64AudioRspOscillatorLane const &lane, size_t samples,
        N64AudioRspChunk &chunk, int channel,
        N64AudioRspOscillatorVariableLane const *variable) {
        z8::fixed_synth_param synth = {};
        synth.instrument = lane.instrument;
        synth.filters = lane.filters;
        for (size_t sample = 0; sample < samples; ++sample) {
            fixed16_t gain = lane.gain;
            if (lane.reserved != 0 && variable) {
                synth.phi = variable->phase[sample];
                gain = variable->gain[sample];
            } else {
                synth.phi = (fixed16_t)(
                    (uint32_t)lane.phi
                    + (uint32_t)sample * (uint32_t)lane.dphi);
            }
            fixed16_t const waveform = z8::synth::waveform_fixed(synth);
            fixed16_t const value = fixed16_clamp(
                fixed16_mul(waveform, gain),
                -FIXED16_ONE, FIXED16_ONE);
            n64_audio_rsp_stage_set(
                chunk.value, sample, channel, value);
        }
    }
}
#endif

N64AudioRspOscillatorStageResult
n64_audio_rsp_prepare_oscillator_stage(
    N64AudioRspOscillatorLane lanes[4], size_t count,
    uint8_t rspEligibleMask, N64AudioRspChunk &chunk,
    int constantEffectLane,
    const N64AudioRspOscillatorEffects *constantEffects,
    const N64AudioRspOscillatorVariableLane *variableLanes) {
#if !defined(FAKE08_AUDIO_OSC_KERNEL)
    (void)lanes;
    (void)count;
    (void)rspEligibleMask;
    (void)chunk;
    (void)constantEffectLane;
    (void)constantEffects;
    (void)variableLanes;
    return {false, 0, 0};
#else
    if (!lanes || count == 0 || count > 32)
        return {false, 0, 0};

    unsigned laneCount = 0;
    unsigned sampleCount = 0;
#if !defined(FAKE08_AUDIO_RSP_EVENTS)
    int selectedLane = -1;
#endif

    for (int channel = 0; channel < 4; ++channel) {
        uint8_t const samples = lanes[channel].samples;
        if (samples == 0)
            continue;

        // A short prefix, or a steady instrument the live microcode does not
        // implement, remains CPU-owned. Both are reconstructed from the same
        // semantic descriptor; the sequencer no longer revisits every sample
        // just because the selected execution backend is the VR4300.
        if (samples != count
            || (rspEligibleMask & (uint8_t)(1u << channel)) == 0) {
            render_oscillator_lane_to_fallback(
                lanes[channel], samples, chunk, channel,
                variableLanes ? &variableLanes[channel] : nullptr);
            lanes[channel].samples = 0;
            continue;
        }

#if defined(FAKE08_AUDIO_RSP_EVENTS)
        ++laneCount;
        sampleCount += samples;
#else
        if (selectedLane < 0) {
            selectedLane = channel;
            laneCount = 1;
            sampleCount = (unsigned)count;
            continue;
        }

        // The legacy time-vector command spends all eight SIMD lanes on one
        // voice. Preserve simultaneous candidates in the shared compact
        // fallback plane rather than invoking the old under-utilised
        // channel-vector command.
        render_oscillator_lane_to_fallback(
            lanes[channel], count, chunk, channel,
            variableLanes ? &variableLanes[channel] : nullptr);
        lanes[channel].samples = 0;
#endif
    }

    N64AudioRspOscillatorEffects const *effectSidecar = nullptr;
#if defined(FAKE08_AUDIO_RSP_EVENTS)
    // Event descriptors carry all eligible lanes. Effect gains remain in the
    // ordinary compact planes until the event ABI grows a per-lane constant
    // sidecar.
    (void)constantEffectLane;
    (void)constantEffects;
#else
    if (constantEffectLane >= 0 && constantEffects) {
        if (selectedLane == constantEffectLane) {
            effectSidecar = constantEffects;
        } else {
            // The lane whose repeated effect-plane stores were skipped did not
            // win the one-voice RSP kernel. Restore those values before the
            // fused tail consumes the CPU fallback plane.
            for (size_t sample = 1; sample < count; ++sample) {
                n64_audio_rsp_stage_reverb(
                    chunk, sample, constantEffectLane,
                    constantEffects->reverb1, constantEffects->reverb2);
                n64_audio_rsp_stage_damp(
                    chunk, sample, constantEffectLane,
                    constantEffects->damp1, constantEffects->damp2);
            }
        }
    }
#endif

    bool const queued = laneCount != 0
        && n64_audio_rsp_queue_oscillator_stage(
            lanes, count, chunk.value, effectSidecar, variableLanes);
    if (!queued) {
        // The sequencer has already staged zero placeholders for every
        // descriptor lane. If the live overlay is unavailable (or later grows
        // another rejection condition), reconstruct all still-RSP-owned lanes
        // before submitting the fused tail. Backend failure must never turn
        // into silent audio.
        for (int channel = 0; channel < 4; ++channel) {
            uint8_t const samples = lanes[channel].samples;
            if (samples == 0)
                continue;
            render_oscillator_lane_to_fallback(
                lanes[channel], samples, chunk, channel,
                variableLanes ? &variableLanes[channel] : nullptr);
            lanes[channel].samples = 0;
        }
#if !defined(FAKE08_AUDIO_RSP_EVENTS)
        if (effectSidecar && constantEffectLane >= 0) {
            for (size_t sample = 1; sample < count; ++sample) {
                n64_audio_rsp_stage_reverb(
                    chunk, sample, constantEffectLane,
                    constantEffects->reverb1, constantEffects->reverb2);
                n64_audio_rsp_stage_damp(
                    chunk, sample, constantEffectLane,
                    constantEffects->damp1, constantEffects->damp2);
            }
        }
#endif
        return {false, 0, 0};
    }
    return {
        true,
        (uint8_t)laneCount,
        (uint16_t)sampleCount,
    };
#endif
}

void n64_audio_rsp_fill_end(z8::filter *const *f1, z8::filter *const *f2) {
#if defined(FAKE08_AUDIO_RSP_EVENTS)
    if (s_eventFillActive) {
        assertf(s_eventFrameNext == s_eventFramesExpected,
                "RSP event fill recorded %zu/%zu frames",
                s_eventFrameNext, s_eventFramesExpected);

#if defined(FAKE08_AUDIO_RSP_RESIDENT)
        // Close the DMEM-resident filter lifetime after the final fused chunk
        // has been queued. The end command is ordered after every preceding
        // high-priority audio command and before event_wait's single fence.
        if (s_residentFillQueued) {
            rspq_highpri_begin();
            rspq_write(s_synthOverlayId, kSynthCmdResidentEnd,
                (uint32_t)PhysicalAddr(s_liveDamp1),
                (uint32_t)PhysicalAddr(s_liveDamp2), 0, 0);
            rspq_highpri_end();
        }
#endif

        // Every chunk was submitted as soon as its CPU front half completed.
        // Leave the tail in flight across Draw; event_wait owns the one final
        // barrier and returns the authoritative filter state to the CPU.
        ++s_eventFills;
        for (int channel = 0; channel < 4; ++channel) {
            s_eventPendingF1[channel] = f1[channel];
            s_eventPendingF2[channel] = f2[channel];
        }
        s_eventFillActive = false;
        s_eventFillPending = true;
        return;
    }
#endif
    live_sync_out(f1, f2);
    s_liveStageNext = 0;
#if defined(FAKE08_AUDIO_RSP_EVENTS)
    if (s_eventFills >= 256) {
        debugf("RSP audio events: %lu lanes, %lu samples in 256 fills\n",
               (unsigned long)s_eventLanes,
               (unsigned long)s_eventSamples);
        s_eventFills = s_eventLanes = s_eventSamples = 0;
    }
#endif

    // After the sync, so everything the RSP wrote has landed.
    if (kVerifyLiveChunks) live_verify_fill();

    if (++s_liveFills >= 256) {
        // sync time is the part that would quietly eat the win: it is what
        // the CPU spent waiting for a back half it had handed off. If it ever
        // approaches the CPU cost of doing the work, the overlap is not
        // happening and the chunking needs revisiting.
        debugf("RSP audio: %lu chunks, all on RSP, %dus/fill waiting on RSP\n",
            s_liveChunksRsp, TIMER_MICROS(s_liveSyncTicks / s_liveFills));
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
        debugf("RSP handoff: pack=%dus flush=%dus queue=%dus wrap_wait=%dus final_wait=%dus unpack=%dus per fill\n",
            TIMER_MICROS(s_livePackTicks / s_liveFills),
            TIMER_MICROS(s_liveWritebackTicks / s_liveFills),
            TIMER_MICROS(s_liveQueueTicks / s_liveFills),
            TIMER_MICROS(s_liveWrapSyncTicks / s_liveFills),
            TIMER_MICROS(s_liveFinalSyncTicks / s_liveFills),
            TIMER_MICROS(s_liveUnpackTicks / s_liveFills));
        s_livePackTicks = s_liveWritebackTicks = s_liveQueueTicks = 0;
        s_liveWrapSyncTicks = s_liveFinalSyncTicks = s_liveUnpackTicks = 0;
#endif
        s_liveChunksRsp = s_liveSyncTicks = s_liveFills = 0;
    }
}

void n64_audio_rsp_reset() {
    // resetAudioState can run while a previous cart's final buffer is still
    // queued. Drain it before clearing memory the command may still touch.
    if (s_rspInitialized) rspq_highpri_sync();
    s_liveStateInBlocks = false;
    s_liveStageNext = 0;
    s_liveReverbIndex = 0;
#if defined(FAKE08_AUDIO_RSP_EVENTS)
    s_eventFillActive = false;
    s_eventFillPending = false;
    s_eventFramesExpected = s_eventFrameNext = 0;
#endif
#if defined(FAKE08_AUDIO_RSP_RESIDENT)
    s_residentFillQueued = false;
#endif
    if (s_liveReverbRing)
        std::memset(s_liveReverbRing, 0,
                    kReverbRingSize * sizeof(*s_liveReverbRing));
#if defined(FAKE08_AUDIO_RSP_VERIFY)
    std::memset(s_verifyReverb, 0, sizeof(s_verifyReverb));
    s_verifyReverbIndex = 0;
#endif
    s_verifyValid = false;
    s_verifyCount = 0;
    s_verifyOutBase = nullptr;
}

void n64_audio_rsp_init() {
    // rspq_init() is idempotent (rdpq_init(), already called by N64Host.cpp's
    // constructor, calls it too) -- calling it here as well keeps this driver
    // self-contained rather than relying on that as an implicit side effect.
    rspq_init();
    s_synthOverlayId = rspq_overlay_register(&rsp_synth);
#if !defined(FAKE08_AUDIO_DETAIL_PROBE)
    // Retains and executes the one-time I-cache color pad documented at its
    // definition in Audio.cpp. Never put this in the per-fill path.
    n64_audio_icache_color_pad();
#endif

    // See the declaration for why these are uncached views of static storage
    // rather than malloc_uncached. Evict the cached alias first: anything the
    // startup code left in those lines would otherwise be written back on top
    // of the RSP's state later.
    data_cache_hit_writeback_invalidate(&s_liveDamp1Storage, sizeof(BiquadBlock));
    data_cache_hit_writeback_invalidate(&s_liveDamp2Storage, sizeof(BiquadBlock));
    s_liveDamp1 = (BiquadBlock *)UncachedAddr(&s_liveDamp1Storage);
    s_liveDamp2 = (BiquadBlock *)UncachedAddr(&s_liveDamp2Storage);
    *s_liveDamp1 = BiquadBlock{};
    *s_liveDamp2 = BiquadBlock{};
    data_cache_hit_writeback_invalidate(
        s_liveReverbRingStorage, sizeof(s_liveReverbRingStorage));
    s_liveReverbRing =
        (LanePair *)UncachedAddr(s_liveReverbRingStorage);
    s_rspInitialized = true;
    n64_audio_rsp_reset();

#if defined(FAKE08_AUDIO_RSP_VERIFY)
    data_cache_hit_writeback_invalidate(s_continuityStorage, sizeof(s_continuityStorage));
    s_continuityOut = (uint32_t *)UncachedAddr(s_continuityStorage);
#if !defined(FAKE08_AUDIO_OSC_KERNEL)
    n64_audio_rsp_test_fixed_mul();
    n64_audio_rsp_test_waveforms();
    n64_audio_rsp_test_biquad();
    n64_audio_rsp_test_mix();
    n64_audio_rsp_test_chain();
    n64_audio_rsp_test_damp_ramp();
    n64_audio_rsp_test_distort();
#endif
    // The fused-chain oracle below covers the same multiply, biquad, mix, and
    // distort arithmetic through the shipping command. Oscillator builds
    // deliberately retire the duplicate standalone command bodies to reserve
    // IMEM for live instruments, so only legacy builds run their command-level
    // tests.
    n64_audio_rsp_test_chunk_continuity();
#if defined(FAKE08_AUDIO_OSC_KERNEL)
    n64_audio_rsp_test_oscillator_stage();
#if defined(FAKE08_AUDIO_RSP_EVENTS)
    n64_audio_rsp_test_event_stream();
#endif
#endif
#if !defined(FAKE08_AUDIO_OSC_KERNEL)
    n64_audio_rsp_benchmark_biquad();
    n64_audio_rsp_benchmark();
#endif
#endif
    // Oracle tests drive the real live entry point and therefore advance
    // reverb/filter ownership. The cart must begin from the same zero state
    // regardless of whether verification was compiled in.
    n64_audio_rsp_reset();
}

void n64_audio_rsp_fill_buffer(Audio *audio, void *audioBuffer, size_t offset, size_t size) {
    // Straight into the real buffer now. audioBuffer comes from
    // audio_write_begin(), which is malloc_uncached (see libdragon's audio.c),
    // so the frames the CPU writes itself need no cache maintenance and the
    // frames the RSP writes are visible the moment its DMA lands. The
    // scratch-buffer round trip this used to do -- fill a cached buffer, write
    // it back, then have the ucode DMA it across unchanged -- existed only to
    // prove the plumbing while the ucode was a no-op passthrough, and is pure
    // cost now that the RSP produces the output itself.
    if (kCompareFloatPath) {
        static uint32_t fixedTicks = 0, floatTicks = 0, calls = 0, frames = 0;
        assertf(size <= kMaxAudioFrames, "float A/B: %zu frames > scratch capacity %zu", size, kMaxAudioFrames);

        // Note the fixed number now covers dispatching the back half to the
        // RSP and waiting for it, not doing that work on the CPU, so this is
        // no longer a like-for-like comparison of two CPU engines.
        uint32_t t0 = TICKS_READ();
        audio->FillAudioBufferFixed(audioBuffer, offset, size);
        fixedTicks += TICKS_SINCE(t0);

        t0 = TICKS_READ();
        audio->FillAudioBuffer(s_floatScratchBuffer, offset, size);
        floatTicks += TICKS_SINCE(t0);

        frames += size;
        if (++calls >= 128) {
            debugf("audio engine A/B over %lu frames: fixed=%dus float=%dus per fill (%lu frames each)\n",
                frames, TIMER_MICROS(fixedTicks / calls), TIMER_MICROS(floatTicks / calls),
                frames / calls);
            fixedTicks = floatTicks = calls = frames = 0;
        }
    } else {
        audio->FillAudioBufferFixed(audioBuffer, offset, size);
    }
}

void n64_audio_rsp_event_fill_begin(size_t frames) {
#if defined(FAKE08_AUDIO_RSP_EVENTS)
    assertf(!s_eventFillActive, "nested RSP event fill");
    assertf(!s_eventFillPending,
            "RSP event runway reused before the queued fill retired");
    assertf(frames > 0, "RSP event fill cannot be empty");
    s_eventFramesExpected = frames;
    s_eventFrameNext = 0;
    s_eventFillActive = true;
#else
    (void)frames;
#endif
}

bool n64_audio_rsp_event_wait() {
#if defined(FAKE08_AUDIO_RSP_EVENTS)
    if (!s_eventFillPending) return false;
    live_sync_out(s_eventPendingF1, s_eventPendingF2);
    s_liveStageNext = 0;
    s_eventFillPending = false;
#if defined(FAKE08_AUDIO_RSP_RESIDENT)
    s_residentFillQueued = false;
#endif

    if (kVerifyLiveChunks) live_verify_fill();

    if (s_eventFills >= 256) {
        debugf("RSP audio events: %lu lanes, %lu samples in 256 fills\n",
               (unsigned long)s_eventLanes,
               (unsigned long)s_eventSamples);
        s_eventFills = s_eventLanes = s_eventSamples = 0;
    }
    if (++s_liveFills >= 256) {
        debugf("RSP audio: %lu chunks, all on RSP, %dus/fill waiting on RSP\n",
            s_liveChunksRsp, TIMER_MICROS(s_liveSyncTicks / s_liveFills));
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
        debugf("RSP handoff: pack=%dus flush=%dus queue=%dus wrap_wait=%dus final_wait=%dus unpack=%dus per fill\n",
            TIMER_MICROS(s_livePackTicks / s_liveFills),
            TIMER_MICROS(s_liveWritebackTicks / s_liveFills),
            TIMER_MICROS(s_liveQueueTicks / s_liveFills),
            TIMER_MICROS(s_liveWrapSyncTicks / s_liveFills),
            TIMER_MICROS(s_liveFinalSyncTicks / s_liveFills),
            TIMER_MICROS(s_liveUnpackTicks / s_liveFills));
        s_livePackTicks = s_liveWritebackTicks = s_liveQueueTicks = 0;
        s_liveWrapSyncTicks = s_liveFinalSyncTicks = s_liveUnpackTicks = 0;
#endif
        s_liveChunksRsp = s_liveSyncTicks = s_liveFills = 0;
    }
    return true;
#else
    return false;
#endif
}
