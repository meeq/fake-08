#include "AudioRsp.h"

#include <cstdint>

#include <libdragon.h>

#include "../../../source/Audio.h"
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

void n64_audio_rsp_init() {
    // rspq_init() is idempotent (rdpq_init(), already called by N64Host.cpp's
    // constructor, calls it too) -- calling it here as well keeps this driver
    // self-contained rather than relying on that as an implicit side effect.
    rspq_init();
    s_synthOverlayId = rspq_overlay_register(&rsp_synth);

    n64_audio_rsp_test_fixed_mul();
    n64_audio_rsp_test_waveforms();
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
