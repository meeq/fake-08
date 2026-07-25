#include "AudioRsp.h"

#include <cstdint>

#include <libdragon.h>

#include "../../../source/Audio.h"
#include "../../../source/filter.h"
#include "../../../source/fixedpoint.h"
#include "../../../source/synth.h"

DEFINE_RSP_UCODE(rsp_synth);

namespace {
    uint32_t s_synthOverlayId = 0;

    // Scratch buffer the CPU fixed-point oracle (Audio::FillAudioBufferFixed)
    // fills, which the RSP then DMAs unchanged into the real libdragon audio
    // buffer (see rsp_synth.S). One uint32_t per stereo frame, matching
    // FillAudioBufferFixed's L=R=mono packing. Sized for the largest buffer
    // audio_get_buffer_length() can hand back at kAudioSampleRate (see
    // N64Host.cpp); the passthrough asserts rather than silently truncating.
    constexpr size_t kMaxAudioFrames = 2048;
    alignas(8) uint32_t s_scratchBuffer[kMaxAudioFrames];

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
    // re-answering it after a real change costs one flag.
    constexpr bool kCompareFloatPath = false;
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
    struct LanePair {
        int16_t hi[8];
        uint16_t lo[8];
    };
    static_assert(sizeof(LanePair) == 32, "must match the RSP's 8-lane hi/lo pair");

    inline void lane_set(LanePair &p, int lane, fixed16_t v) {
        p.hi[lane] = (int16_t)(v >> 16);
        p.lo[lane] = (uint16_t)(v & 0xFFFF);
    }
    inline fixed16_t lane_get(LanePair const &p, int lane) {
        return ((int32_t)p.hi[lane] << 16) | (uint32_t)p.lo[lane];
    }

    // Layout must match BIQUAD_BLOCK in rsp_synth.S.
    struct BiquadBlock {
        LanePair coef[5];   // fc1..fc5
        LanePair damp;      // the dampen mix amount this stage lerps toward
        LanePair state[4];  // flinput, fllinput, floutput, flloutput
    };
    static_assert(sizeof(BiquadBlock) == 320, "must match RSP BIQUAD_BLOCK layout");

    // Must match SYNTH_BIQUAD_SAMPLES in rsp_synth.S.
    constexpr size_t kBiquadSamples = 32;

    alignas(16) BiquadBlock s_biquadBlock;
    alignas(16) LanePair s_biquadSamples[kBiquadSamples];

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
            // Spread the mix across the interesting values: fully dry (where
            // the CPU skips the lerp entirely), fully wet, and partial. Dry is
            // the case most likely to expose a wrong lerp, since the kernel
            // computes it unconditionally where the CPU branches around it.
            lane_set(s_biquadBlock.damp, lane, kDampMix[lane]);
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

        // Both buffers are written by the RSP, so both are evicted before the
        // dispatch, never after -- see n64_audio_rsp_test_waveforms.
        data_cache_hit_writeback_invalidate(&s_biquadBlock, sizeof(s_biquadBlock));
        data_cache_hit_writeback_invalidate(s_biquadSamples, sizeof(s_biquadSamples));

        rspq_highpri_begin();
        rspq_write(s_synthOverlayId, 3,
            PhysicalAddr(&s_biquadBlock),
            PhysicalAddr(s_biquadSamples),
            (uint32_t)kBiquadSamples);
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

        auto pack = [](BiquadBlock &blk, z8::filter *f, const fixed16_t *damp) {
            blk = BiquadBlock{};
            for (int chan = 0; chan < 4; chan++) {
                lane_set(blk.coef[0], chan, f[chan].fc1);
                lane_set(blk.coef[1], chan, f[chan].fc2);
                lane_set(blk.coef[2], chan, f[chan].fc3);
                lane_set(blk.coef[3], chan, f[chan].fc4);
                lane_set(blk.coef[4], chan, f[chan].fc5);
                lane_set(blk.damp, chan, damp[chan]);
            }
        };
        pack(s_chainDamp1, d1, kD1);
        pack(s_chainDamp2, d2, kD2);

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
        data_cache_hit_writeback_invalidate(s_chainSamples, sizeof(s_chainSamples));
        data_cache_hit_writeback_invalidate(s_chainOutput, sizeof(s_chainOutput));

        // One batch: the samples stay in RDRAM between commands and the CPU
        // never looks at them. This is the shape the live path would use.
        rspq_highpri_begin();
        rspq_write(s_synthOverlayId, 3, PhysicalAddr(&s_chainDamp1),
            PhysicalAddr(s_chainSamples), (uint32_t)kMixSamples);
        rspq_write(s_synthOverlayId, 3, PhysicalAddr(&s_chainDamp2),
            PhysicalAddr(s_chainSamples), (uint32_t)kMixSamples);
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

    // --- Shadow validation state (see AudioRsp.h) ------------------------
    alignas(16) BiquadBlock s_shadowD1, s_shadowD2;
    alignas(16) LanePair s_shadowSamples[kMixSamples];
    alignas(8) uint32_t s_shadowOutput[kMixSamples];
    bool s_shadowDampVaries = false;
    fixed16_t s_shadowDamp[4][2];
    uint32_t s_shadowFills = 0, s_shadowMismatches = 0, s_shadowSkipped = 0;

    // Proves the one limitation the shadow run could not exercise: the kernel
    // carries a single dampen amount per block, while the CPU recomputes it
    // every sample and lerps it against an active fade.
    //
    // The bundled cart never ran a fade with dampening mid-block, so the
    // shadow counter for it stayed at zero -- which is absence of coverage,
    // not absence of the problem. Rather than leave that as an argument, this
    // constructs the case deliberately and checks two things: that the results
    // really do diverge (so the fallback is load-bearing, not superstition),
    // and that comparing each sample's dampen against the block's first value
    // detects it (so the guard actually fires).
    void n64_audio_rsp_test_damp_varies() {
        static z8::filter oracle[4];
        for (int chan = 0; chan < 4; chan++)
            oracle[chan].init(z8::filter::type::highshelf, 2400.0f, 1.0f, -6.0f);

        // A fade ramps the dampen amount sample by sample; this mimics one.
        auto damp_at = [](size_t i) -> fixed16_t {
            return (fixed16_t)(FIXED16_ONE - (fixed16_t)(i * (FIXED16_ONE / 64)));
        };

        s_shadowD1 = BiquadBlock{};
        for (int chan = 0; chan < 4; chan++) {
            lane_set(s_shadowD1.coef[0], chan, oracle[chan].fc1);
            lane_set(s_shadowD1.coef[1], chan, oracle[chan].fc2);
            lane_set(s_shadowD1.coef[2], chan, oracle[chan].fc3);
            lane_set(s_shadowD1.coef[3], chan, oracle[chan].fc4);
            lane_set(s_shadowD1.coef[4], chan, oracle[chan].fc5);
            // The kernel can only take one value: the block's first.
            lane_set(s_shadowD1.damp, chan, damp_at(0));
        }

        static fixed16_t values[kMixSamples][4];
        uint32_t rng = 0x5EED42;
        for (size_t i = 0; i < kMixSamples; i++) {
            for (int chan = 0; chan < 4; chan++) {
                rng = rng * 1664525u + 1013904223u;
                fixed16_t v = (fixed16_t)((int32_t)(rng % 131072u) - 65536);
                values[i][chan] = v;
                lane_set(s_shadowSamples[i], chan, v);
            }
            for (int lane = 4; lane < 8; lane++) lane_set(s_shadowSamples[i], lane, 0);
        }

        data_cache_hit_writeback_invalidate(&s_shadowD1, sizeof(s_shadowD1));
        data_cache_hit_writeback_invalidate(s_shadowSamples, sizeof(s_shadowSamples));

        rspq_highpri_begin();
        rspq_write(s_synthOverlayId, 3, PhysicalAddr(&s_shadowD1),
            PhysicalAddr(s_shadowSamples), (uint32_t)kMixSamples);
        rspq_highpri_end();
        rspq_highpri_sync();

        int diverged = 0, maxDiff = 0;
        bool guardFires = false;
        for (size_t i = 0; i < kMixSamples; i++) {
            if (i > 0 && damp_at(i) != damp_at(0)) guardFires = true;
            for (int chan = 0; chan < 4; chan++) {
                fixed16_t filtered = oracle[chan].run_fixed(values[i][chan]);
                fixed16_t expected = fixed16_lerp(values[i][chan], filtered, damp_at(i));
                fixed16_t actual = lane_get(s_shadowSamples[i], chan);
                if (expected == actual) continue;
                diverged++;
                int diff = (int)(expected > actual ? expected - actual : actual - expected);
                if (diff > maxDiff) maxDiff = diff;
            }
        }

        // A pass here means the results DIVERGE. If they ever stop diverging,
        // the fallback is no longer needed and this test should be revisited --
        // it is asserting the existence of a limitation, not its absence.
        debugf("RSP damp-varies: %d/%u lane-samples diverge (max %d raw), guard fires: %s\n",
            diverged, (unsigned)(kMixSamples * 4), maxDiff, guardFires ? "yes" : "NO -- BUG");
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
        data_cache_hit_writeback_invalidate(&s_biquadBlock, sizeof(s_biquadBlock));
        data_cache_hit_writeback_invalidate(s_biquadSamples, sizeof(s_biquadSamples));
        rspq_highpri_begin();
        for (int block = 0; block < kBlocks; block++) {
            rspq_write(s_synthOverlayId, 3,
                PhysicalAddr(&s_biquadBlock), PhysicalAddr(s_biquadSamples),
                (uint32_t)kBiquadSamples);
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
}

void n64_audio_rsp_shadow_sample(int chan, size_t index, fixed16_t value,
                                 fixed16_t damp1, fixed16_t damp2,
                                 const z8::filter *f1, const z8::filter *f2) {
    if (index >= kMixSamples) return;

    if (index == 0) {
        if (chan == 0) s_shadowDampVaries = false;
        // Snapshot the filters before this block runs. The CPU is about to
        // advance their state, so this is the only moment the RSP's starting
        // point is available.
        lane_set(s_shadowD1.coef[0], chan, f1->fc1);
        lane_set(s_shadowD1.coef[1], chan, f1->fc2);
        lane_set(s_shadowD1.coef[2], chan, f1->fc3);
        lane_set(s_shadowD1.coef[3], chan, f1->fc4);
        lane_set(s_shadowD1.coef[4], chan, f1->fc5);
        lane_set(s_shadowD1.state[0], chan, f1->flinput);
        lane_set(s_shadowD1.state[1], chan, f1->fllinput);
        lane_set(s_shadowD1.state[2], chan, f1->floutput);
        lane_set(s_shadowD1.state[3], chan, f1->flloutput);
        lane_set(s_shadowD2.coef[0], chan, f2->fc1);
        lane_set(s_shadowD2.coef[1], chan, f2->fc2);
        lane_set(s_shadowD2.coef[2], chan, f2->fc3);
        lane_set(s_shadowD2.coef[3], chan, f2->fc4);
        lane_set(s_shadowD2.coef[4], chan, f2->fc5);
        lane_set(s_shadowD2.state[0], chan, f2->flinput);
        lane_set(s_shadowD2.state[1], chan, f2->fllinput);
        lane_set(s_shadowD2.state[2], chan, f2->floutput);
        lane_set(s_shadowD2.state[3], chan, f2->flloutput);
        lane_set(s_shadowD1.damp, chan, damp1);
        lane_set(s_shadowD2.damp, chan, damp2);
        s_shadowDamp[chan][0] = damp1;
        s_shadowDamp[chan][1] = damp2;
        for (int lane = 4; lane < 8; lane++) {
            lane_set(s_shadowD1.damp, lane, 0);
            lane_set(s_shadowD2.damp, lane, 0);
        }
    } else if (damp1 != s_shadowDamp[chan][0] || damp2 != s_shadowDamp[chan][1]) {
        // The kernel carries one dampen amount for a whole block, but the CPU
        // recomputes it per sample and lerps it against the fade. When a fade
        // is running mid-block the two cannot agree, and that is a real
        // limitation to record rather than a mismatch to explain away.
        s_shadowDampVaries = true;
    }

    lane_set(s_shadowSamples[index], chan, value);
    for (int lane = 4; lane < 8; lane++) lane_set(s_shadowSamples[index], lane, 0);
}

void n64_audio_rsp_shadow_verify(const void *cpuOutput, size_t size) {
    if (size < kMixSamples) return;
    s_shadowFills++;

    if (s_shadowDampVaries) {
        s_shadowSkipped++;
    } else {
        data_cache_hit_writeback_invalidate(&s_shadowD1, sizeof(s_shadowD1));
        data_cache_hit_writeback_invalidate(&s_shadowD2, sizeof(s_shadowD2));
        data_cache_hit_writeback_invalidate(s_shadowSamples, sizeof(s_shadowSamples));
        data_cache_hit_writeback_invalidate(s_shadowOutput, sizeof(s_shadowOutput));

        rspq_highpri_begin();
        rspq_write(s_synthOverlayId, 3, PhysicalAddr(&s_shadowD1),
            PhysicalAddr(s_shadowSamples), (uint32_t)kMixSamples);
        rspq_write(s_synthOverlayId, 3, PhysicalAddr(&s_shadowD2),
            PhysicalAddr(s_shadowSamples), (uint32_t)kMixSamples);
        rspq_write(s_synthOverlayId, 4, PhysicalAddr(s_shadowOutput),
            PhysicalAddr(s_shadowSamples), (uint32_t)kMixSamples);
        rspq_highpri_end();
        rspq_highpri_sync();

        const uint32_t *cpu = (const uint32_t *)cpuOutput;
        for (size_t i = 0; i < kMixSamples; i++) {
            if (cpu[i] == s_shadowOutput[i]) continue;
            if (s_shadowMismatches++ < 4) {
                debugf("RSP shadow MISMATCH fill=%lu frame=%u cpu=%08lx rsp=%08lx\n",
                    s_shadowFills, (unsigned)i, (unsigned long)cpu[i],
                    (unsigned long)s_shadowOutput[i]);
            }
            break;
        }
    }

    if ((s_shadowFills % 128) == 0) {
        debugf("RSP shadow: %lu fills, %lu with a mismatched frame, %lu skipped (per-sample dampen)\n",
            s_shadowFills, s_shadowMismatches, s_shadowSkipped);
    }
}

void n64_audio_rsp_init() {
    // rspq_init() is idempotent (rdpq_init(), already called by N64Host.cpp's
    // constructor, calls it too) -- calling it here as well keeps this driver
    // self-contained rather than relying on that as an implicit side effect.
    rspq_init();
    s_synthOverlayId = rspq_overlay_register(&rsp_synth);

    n64_audio_rsp_test_fixed_mul();
    n64_audio_rsp_test_waveforms();
    n64_audio_rsp_test_biquad();
    n64_audio_rsp_test_mix();
    n64_audio_rsp_test_chain();
    n64_audio_rsp_test_damp_varies();
    n64_audio_rsp_test_distort();
    n64_audio_rsp_benchmark_biquad();
    n64_audio_rsp_benchmark();
}

void n64_audio_rsp_fill_buffer(Audio *audio, void *audioBuffer, size_t offset, size_t size) {
    assertf(size <= kMaxAudioFrames, "n64_audio_rsp_fill_buffer: %zu frames > scratch capacity %zu", size, kMaxAudioFrames);

    if (kCompareFloatPath) {
        static uint32_t fixedTicks = 0, floatTicks = 0, calls = 0, frames = 0;

        uint32_t t0 = TICKS_READ();
        audio->FillAudioBufferFixed(s_scratchBuffer, offset, size);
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
        audio->FillAudioBufferFixed(s_scratchBuffer, offset, size);
    }

    size_t byteCount = size * sizeof(uint32_t);
    // The RSP ucode DMAs s_scratchBuffer straight out of RDRAM, bypassing the
    // CPU cache -- without this writeback it could still read the previous
    // callback's contents (mirrors libdragon's own mixer.c, which does the
    // same writeback_invalidate on Mixer.ucode_settings before its rspq_write).
    data_cache_hit_writeback_invalidate(s_scratchBuffer, byteCount);

    // audioBuffer comes from audio_write_begin(), which is malloc_uncached
    // (see libdragon's audio.c) -- no cache maintenance needed on the
    // destination side.
    rspq_highpri_begin();
    rspq_write(s_synthOverlayId, 0,
        PhysicalAddr(s_scratchBuffer),
        PhysicalAddr(audioBuffer),
        (uint32_t)byteCount);
    rspq_highpri_end();
    rspq_highpri_sync();
}
