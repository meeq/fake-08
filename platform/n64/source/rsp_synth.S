#include <rsp_queue.inc>

    .set noreorder
    .set at

    .data

RSPQ_BeginOverlayHeader
    RSPQ_DefineCommand SynthCmd_Passthrough, 12
    RSPQ_DefineCommand SynthCmd_TestFixedMul, 8
    RSPQ_DefineCommand SynthCmd_WaveformBlock, 16
RSPQ_EndOverlayHeader

RSPQ_EmptySavedState

    # Lane ordinals, so a block of 8 consecutive samples can derive its own
    # per-lane phase offsets (i*dphi) with a single vector multiply.
    .align 4
SYNTH_LANE_INDEX: .half 0, 1, 2, 3, 4, 5, 6, 7

#define SYNTH_CHUNK_SIZE 512

    # Samples per SynthCmd_WaveformBlock invocation. Must match
    # kWaveBlockSamples in AudioRsp.cpp. Output is two parallel int16 arrays
    # (see the command below), hence the *2*2 for the DMEM staging buffer.
    #
    # This is a throughput knob, not just a buffer size: the oscillator loop
    # itself costs under two RSP cycles per sample, so the per-block command
    # dispatch and the two closing DMAs dominate. Going 128 -> 256 cut the
    # dispatch-and-wait-per-block time by ~30% (841us -> 600us for 4096
    # samples; see n64_audio_rsp_benchmark in AudioRsp.cpp). The batched case
    # barely moved, so beyond this it looks bandwidth-bound rather than
    # dispatch-bound -- and DMEM is only 4K in total.
#define SYNTH_WAVE_SAMPLES 256

    .bss
    .align 3
SYNTH_CHUNK_BUFFER: .ds.b SYNTH_CHUNK_SIZE

    .align 4
TESTMUL_BUFFER: .ds.b 32

    .align 4
SYNTH_WAVE_BUFFER: .ds.b (SYNTH_WAVE_SAMPLES * 2 * 2)

    .text

    #############################################################
    # SynthCmd_Passthrough
    #
    # Scaffolding no-op: DMAs `size` bytes from `src` to `dst` unchanged,
    # streamed through a small DMEM staging buffer (SYNTH_CHUNK_BUFFER)
    # since neither RDRAM-side buffer is DMEM-resident -- this mirrors
    # libdragon's own rsp_mixer.S DMEM_SAMPLE_CACHE technique, which the
    # real synth ucode will need too (see AudioRsp.cpp/Audio.cpp for the
    # planned oscillator/reverb/filter work this scaffold stands in for).
    # Proves the rspq registration/dispatch/DMA plumbing end-to-end before
    # any of that real synth math moves here.
    #
    # ARGS:
    #   a0: src RDRAM physical address (CPU-written scratch PCM buffer)
    #   a1: dst RDRAM physical address (the real audio_write_begin() buffer)
    #   a2: byte count
    #############################################################
SynthCmd_Passthrough:
    move s5, a0
    move s6, a1
    # Round up to a multiple of 8: DMA addresses/lengths are 8-byte aligned
    # at the hardware level, and both buffers have slack for it (the scratch
    # buffer is oversized; audio.c's malloc_uncached pads its buffers by 8
    # bytes for exactly this reason), so overreading/overwriting a few
    # trailing bytes here is harmless.
    addi s7, a2, 7
    andi s7, 0xFFF8

SynthPassthroughLoop:
    blez s7, SynthPassthroughDone
    nop

    li t4, SYNTH_CHUNK_SIZE
    sub t3, s7, t4
    bgtz t3, SynthPassthroughChunkReady
    nop
    move t4, s7
SynthPassthroughChunkReady:

    move s0, s5
    li s4, %lo(SYNTH_CHUNK_BUFFER)
    jal DMAIn
    addi t0, t4, -1

    move s0, s6
    li s4, %lo(SYNTH_CHUNK_BUFFER)
    jal DMAOut
    addi t0, t4, -1

    add s5, s5, t4
    add s6, s6, t4
    j SynthPassthroughLoop
    sub s7, s7, t4

SynthPassthroughDone:
    j RSPQ_Loop
    nop

    #############################################################
    # SynthCmd_TestFixedMul
    #
    # Validates the RSP vector-unit fixed16_mul idiom this port leans on for
    # the real synth math: multiplying a 32-bit Q16.16 value (split into a
    # signed hi and unsigned lo 16-bit half) by a 16-bit-wide fixed constant
    # is just vmudn+vmadh -- no 4-instruction vmudl/vmadm/vmadn/vmadh 32x32
    # chain needed, since the constant's own hi half is zero. This idiom is
    # lifted directly from libdragon's own rsp_opus_comb.inc FIR-tap code
    # (proven, shipped fixed-point audio DSP), not derived from scratch.
    #
    # It only works when the constant's raw Q16.16 value fits in an int16
    # (|value| < 0.5), which covers every compile-time reciprocal this port
    # plans to substitute for waveform_fixed's divide-by-constant instruments
    # (ORGAN's /9, PHASER's /6, etc -- see synth.cpp). The constant baked in
    # below is round(65536/9), the ORGAN case. See AudioRsp.cpp's
    # n64_audio_rsp_test_fixed_mul for the CPU-side fixed16_mul oracle this
    # gets compared against.
    #
    # ARGS:
    #   a0: src RDRAM addr -- 32 bytes: hi[8] (int16_t), lo[8] (uint16_t)
    #   a1: dst RDRAM addr -- 32 bytes: result_hi[8] (int16_t), result_lo[8] (uint16_t)
    #############################################################
SynthCmd_TestFixedMul:
    move s0, a0
    li s4, %lo(TESTMUL_BUFFER)
    jal DMAIn
    li t0, DMA_SIZE(32, 1)

    li t4, %lo(TESTMUL_BUFFER)
    lqv $v01, 0x00,t4
    lqv $v02, 0x10,t4

    # Reciprocal of 9 in Q16.16 (65536/9, rounded), broadcast to all 8 lanes.
    li t1, 7282
    mtc2 t1, $v03.e0
    vor $v06, vzero, $v03.e0

    vmudn $v29, $v02, $v06
    vmadh $v29, $v01, $v06

    vsar $v04, COP2_ACC_MD
    vsar $v05, COP2_ACC_HI

    sqv $v05, 0x00,t4
    sqv $v04, 0x10,t4

    move s0, a1
    li s4, %lo(TESTMUL_BUFFER)
    jal DMAOut
    li t0, DMA_SIZE(32, 1)

    j RSPQ_Loop
    nop

    #############################################################
    # SynthCmd_WaveformBlock
    #
    # The real oscillator kernel: generates a block of samples for one
    # instrument, 8 at a time, bit-exact against the CPU oracle
    # synth::waveform_fixed (source/synth.cpp).
    #
    # It vectorises cleanly because the only per-sample input is the phase:
    # the instrument and filter flags are constant for a whole block, so
    # what are branches on the CPU become either a one-time scalar dispatch
    # (instrument, buzz) or per-lane selects (the comparisons on t).
    #
    # Values stay in Q16.16 the whole way through, carried as a signed high
    # half plus an unsigned low half in two parallel vector registers -- the
    # same representation SynthCmd_TestFixedMul validated, and the same one
    # libdragon's rsp_opus_comb.inc uses for its own 32-bit audio state.
    # Note the RSP vector unit has no shift instruction: shifts here are
    # multiplies by a power of two, reading back the accumulator slice that
    # lands the result where it is wanted.
    #
    # The phase is tracked as its low 16 bits only, i.e. as frac(phi): a
    # carry out of the low half can never propagate back into it, so this is
    # exact modulo-2^16 arithmetic rather than an approximation (hence vaddc
    # throughout, which wraps, and not vadd, which saturates). It does mean
    # only instruments whose output depends solely on frac(phi) can live
    # here -- the ones that also read the unwrapped advance (SAW's buzz
    # variant, PHASER) would need a full 32-bit phase pair, and are not
    # implemented yet.
    #
    # ARGS:
    #   a0: dst RDRAM addr -- int16_t hi[count] followed by uint16_t lo[count]
    #       (two parallel arrays rather than interleaved int32, because that
    #       is the layout the vector unit produces for free)
    #   a1: starting phase, Q16.16
    #   a2: per-sample phase delta, Q16.16
    #   a3: (filters << 24) | (instrument << 16) | count. Packed into one
    #       word because a0-a3 are already full and a0 cannot hold arbitrary
    #       bits: rspq puts the overlay/command opcode in the top byte of the
    #       first word, which is harmless for an RDRAM address (the DMA
    #       engine only takes the low 24 bits) but not for anything else.
    #       count is a non-zero multiple of 8, at most SYNTH_WAVE_SAMPLES.
    #############################################################

    # Must match the instrument enum in source/synth.h and the filter bits
    # waveform_fixed tests (params.filters & 0x2 / & 0x4).
#define SYNTH_INST_TRIANGLE     0
#define SYNTH_INST_TILTED_SAW   1
#define SYNTH_INST_SAW          2
#define SYNTH_INST_SQUARE       3
#define SYNTH_INST_PULSE        4
#define SYNTH_INST_ORGAN        5
#define SYNTH_INST_NOISE        6
#define SYNTH_INST_PHASER       7

#define SYNTH_FILTER_NOIZ       0x2
#define SYNTH_FILTER_BUZZ       0x4

    # Shared by every instrument path.
#define vidx    $v01    // lane ordinals 0..7
#define voff    $v02    // i*dphi for i in 0..7, low 16 bits (loop invariant)
#define vstep   $v03    // 8*dphi, low 16 bits
#define vphase  $v04    // phase at the start of the current group of 8
#define vfrac   $v06    // t = frac(phi)
#define vrlo    $v11    // the sample being built, as a Q16.16 hi/lo pair
#define vrhi    $v12
#define vacc    $v29    // write-only accumulator target

    # INST_TRIANGLE scratch.
#define vone    $v05    // 1 in every lane: the high half of Q16.16 1.0
#define vxlo    $v07    // 4*t - 2.0
#define vxhi    $v08
#define vnlo    $v09    // -(4*t - 2.0)
#define vnhi    $v10

    # INST_SQUARE / INST_PULSE scratch.
#define vthr    $v13    // duty-cycle threshold, biased for a signed compare
#define vtbias  $v14    // t, biased the same way
#define vposlo  $v15    // 0x4000: low half of +0.25
#define vneglo  $v16    // 0xC000: low half of -0.25
#define vneghi  $v17    // 0xFFFF: high half of -0.25

SynthCmd_WaveformBlock:
    andi s7, a3, 0xFFFF             # sample count
    srl  t9, a3, 16
    andi t9, t9, 0xFF               # instrument
    srl  s6, a3, 24                 # filter flags

    # Per-lane phase offsets i*dphi: one vector multiply against a table of
    # lane ordinals, hoisted out of the loop since it never changes.
    li t4, %lo(SYNTH_LANE_INDEX)
    lqv vidx, 0x00,t4

    mtc2 a2, vstep.e0
    vor  vstep, vzero, vstep.e0
    vmudn vacc, vstep, vidx
    vsar voff, COP2_ACC_LO

    # ...after which a whole group of 8 advances by 8*dphi at a time.
    sll t1, a2, 3
    mtc2 t1, vstep.e0
    vor  vstep, vzero, vstep.e0

    mtc2 a1, vphase.e0
    vor  vphase, vzero, vphase.e0

    li t5, %lo(SYNTH_WAVE_BUFFER)
    li t6, %lo(SYNTH_WAVE_BUFFER + SYNTH_WAVE_SAMPLES * 2)
    move t8, s7

    # Instrument dispatch: a compare chain rather than a jump table. It runs
    # once per block rather than once per sample, so its cost is noise, and
    # it keeps the overlay from having to assume anything about where rspq
    # relocates the text segment. Instruments that aren't ported yet fall
    # through to the triangle instead of running off into garbage.
    li t3, SYNTH_INST_SQUARE
    beq t9, t3, SynthSquareSetup
    li t3, SYNTH_INST_PULSE
    beq t9, t3, SynthPulseSetup
    nop

    #########################################################
    # INST_TRIANGLE (non-buzz)
    #
    #     ret = 1.0 - abs(4*t - 2.0)
    #     return ret * 0.5
    #########################################################
SynthTriangleSetup:
    vaddc vone, vzero, K1

SynthTriangleLoop:
    vaddc vfrac, vphase, voff

    # x = 4*t - 2.0. The multiply widens to 32 bits (4*t needs 18), so the
    # product is read back as a high/low pair; subtracting 2.0 (raw
    # 0x00020000) then only touches the high half, but is still written as a
    # borrow-propagating vsubc/vsub pair so the shape generalises.
    vmudn vacc, vfrac, K4
    vsar vxlo, COP2_ACC_LO
    vsar vxhi, COP2_ACC_MD
    vsubc vxlo, vxlo, vzero
    vsub  vxhi, vxhi, K2

    # abs(): negate the pair unconditionally, then pick per lane on the sign
    # of the high half. vlt leaves the result in VCC, which both vmrg's read.
    vsubc vnlo, vzero, vxlo
    vsub  vnhi, vzero, vxhi
    vlt   vacc, vxhi, vzero
    vmrg  vxhi, vnhi, vxhi
    vmrg  vxlo, vnlo, vxlo

    # ret = 1.0 - abs(x)
    vsubc vrlo, vzero, vxlo
    vsub  vrhi, vone, vxhi

    # ret * 0.5. The multiplier is 0x8000, which does not fit a signed 16-bit
    # operand, so this uses the unsigned-fraction form of the 32x16 chain
    # (vmudl/vmadm, result read from ACC_MD:ACC_LO) rather than the signed
    # vmudn/vmadh form. Both compute (a * b) >> 16; only the operand
    # signedness and which accumulator slices hold the result differ.
    vmudl vacc, vrlo, K32768
    vmadm vacc, vrhi, K32768
    vsar vrlo, COP2_ACC_LO
    vsar vrhi, COP2_ACC_MD

    sqv vrhi, 0x00,t5
    sqv vrlo, 0x00,t6
    addi t5, t5, 16
    addi t6, t6, 16

    vaddc vphase, vphase, vstep
    addi t8, t8, -8
    bgtz t8, SynthTriangleLoop
    nop

    j SynthWaveBlockStore
    nop

    #########################################################
    # INST_SQUARE / INST_PULSE
    #
    # One kernel for both: each is a bare comparator against a duty-cycle
    # threshold, differing only in the constant chosen here.
    #
    #     return t < threshold ? 0.25 : -0.25
    #
    # The thresholds are the raw Q16.16 values of the floats the CPU oracle
    # uses -- 0.5/0.4 for SQUARE and 0.316/0.255 for PULSE, non-buzz/buzz --
    # so the comparison is identical, not merely equivalent.
    #########################################################
SynthSquareSetup:
    li t4, 32768                    # 0.5
    andi t3, s6, SYNTH_FILTER_BUZZ
    beqz t3, SynthDutyCycleSetup
    nop
    j SynthDutyCycleSetup
    li t4, 26214                    # 0.4

SynthPulseSetup:
    li t4, 20709                    # 0.316
    andi t3, s6, SYNTH_FILTER_BUZZ
    beqz t3, SynthDutyCycleSetup
    nop
    li t4, 16711                    # 0.255

SynthDutyCycleSetup:
    # t is an unsigned 16-bit fraction, but vlt compares signed. Biasing both
    # sides by 0x8000 maps unsigned order onto signed order without
    # disturbing it, so one vlt still answers the original question.
    xori t4, t4, 0x8000
    mtc2 t4, vthr.e0
    vor  vthr, vzero, vthr.e0

    # +-0.25 as Q16.16, split into halves: 0x0000_4000 and 0xFFFF_C000.
    vaddc vposlo, vzero, K16384
    vsubc vneglo, vzero, K16384
    vnor  vneghi, vzero, vzero

SynthDutyCycleLoop:
    vaddc vfrac, vphase, voff
    vxor  vtbias, vfrac, K32768

    # vlt leaves the per-lane answer in VCC, which both vmrg's then read --
    # the high and low halves of the result are selected independently, but
    # by the same predicate. (vmrg consumes VCC without clearing it.)
    vlt   vacc, vtbias, vthr
    vmrg  vrhi, vzero, vneghi
    vmrg  vrlo, vposlo, vneglo

    sqv vrhi, 0x00,t5
    sqv vrlo, 0x00,t6
    addi t5, t5, 16
    addi t6, t6, 16

    vaddc vphase, vphase, vstep
    addi t8, t8, -8
    bgtz t8, SynthDutyCycleLoop
    nop

    #########################################################
    # Shared epilogue: hand the block back to RDRAM.
    #########################################################
SynthWaveBlockStore:
    # Both halves go out as their own DMA: the two arrays are adjacent in
    # RDRAM but not in DMEM, since the DMEM staging buffer is sized for
    # SYNTH_WAVE_SAMPLES regardless of how many samples were asked for.
    # DMAIn/DMAOut only clobber t2/at, so t1 survives the first transfer.
    sll t1, s7, 1
    move s0, a0
    li s4, %lo(SYNTH_WAVE_BUFFER)
    jal DMAOut
    addi t0, t1, -1

    add s0, a0, t1
    li s4, %lo(SYNTH_WAVE_BUFFER + SYNTH_WAVE_SAMPLES * 2)
    jal DMAOut
    addi t0, t1, -1

    j RSPQ_Loop
    nop
