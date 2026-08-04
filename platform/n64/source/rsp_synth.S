#include <rsp_queue.inc>

    .set noreorder
    .set at

    .data

RSPQ_BeginOverlayHeader
    RSPQ_DefineCommand SynthCmd_Passthrough, 12
    RSPQ_DefineCommand SynthCmd_TestFixedMul, 8
    RSPQ_DefineCommand SynthCmd_WaveformBlock, 16
    RSPQ_DefineCommand SynthCmd_BiquadBlock, 16
    RSPQ_DefineCommand SynthCmd_MixBlock, 12
    RSPQ_DefineCommand SynthCmd_FusedChain, 4
#if defined(FAKE08_AUDIO_OSC_KERNEL)
    RSPQ_DefineCommand SynthCmd_OscillatorStage, 12
#endif
RSPQ_EndOverlayHeader

RSPQ_EmptySavedState

    # Lane ordinals, so a block of 8 consecutive samples can derive its own
    # per-lane phase offsets (i*dphi) with a single vector multiply.
    .align 4
SYNTH_LANE_INDEX: .half 0, 1, 2, 3, 4, 5, 6, 7

    # Lane bit weights, for turning a scalar per-channel bitmask into a
    # per-lane select without eight scalar branches: vand against this, then
    # vne against zero, leaves VCC holding "this lane is enabled".
    .align 4
SYNTH_LANE_BIT: .half 1, 2, 4, 8, 16, 32, 64, 128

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

    # Samples per SynthCmd_BiquadBlock invocation. Each one is eight lanes of
    # Q16.16 held as a hi[8]/lo[8] pair, so 32 bytes -- which is why this is
    # capped by the oscillator's staging buffer rather than chosen freely.
    # DMEM is 4K in total and rspq wants a share of it, so the biquad block
    # borrows SYNTH_WAVE_BUFFER instead of claiming its own: the two commands
    # are never in flight at the same time (rspq runs one command to
    # completion before the next), so nothing is live across the reuse.
    # Samples per SynthCmd_MixBlock invocation. Deliberately the same layout
    # and count as SynthCmd_BiquadBlock -- one 8-lane hi/lo pair per sample,
    # lane = channel -- so the filter's output can be fed straight in with no
    # transpose between them. See the comment on the mix loop for why this
    # kernel gives up its 8-lane-per-sample form to make that true.
#define SYNTH_MIX_SAMPLES 32
#define SYNTH_MIX_BUFFER  SYNTH_WAVE_BUFFER

#define SYNTH_BIQUAD_SAMPLES 32
#define BIQUAD_SAMPLE_BUFFER SYNTH_WAVE_BUFFER

    # Coefficient + state block, matching struct BiquadBlock in AudioRsp.cpp.
    # Five coefficients then four state words, each an 8-lane hi[8]/lo[8]
    # pair. The coefficients are read-only; only the state tail is written
    # back. The dampen amount used to sit between them and no longer does --
    # it varies per sample, so it travels in its own buffer below.
#define BIQUAD_STATE_OFFSET 160
#define BIQUAD_STATE_SIZE   128
#define BIQUAD_BLOCK_SIZE   (BIQUAD_STATE_OFFSET + BIQUAD_STATE_SIZE)

    .bss
    # Reverb uses this as a 16-sample tap window. It originally belonged to
    # the retired passthrough command, but remains shared scratch storage.
    .align 3
SYNTH_CHUNK_BUFFER: .ds.b SYNTH_CHUNK_SIZE

    .align 4
TESTMUL_BUFFER: .ds.b 32

    .align 4
SYNTH_WAVE_BUFFER: .ds.b (SYNTH_WAVE_SAMPLES * 2 * 2)

    .align 4
BIQUAD_BLOCK: .ds.b BIQUAD_BLOCK_SIZE

#if defined(FAKE08_AUDIO_RSP_RESIDENT)
    # The resident arm keeps both damp filters in DMEM across the sequence of
    # fused chunks making up one fill. The ordinary path reuses BIQUAD_BLOCK
    # for each filter, so this second copy is only present in the experiment.
    .align 4
BIQUAD_BLOCK2: .ds.b BIQUAD_BLOCK_SIZE
#endif

    # One dampen amount per sample per lane. This cannot borrow
    # SYNTH_WAVE_BUFFER the way the sample block does -- it is live at the same
    # time as the samples, in the same loop -- so it is the one buffer here
    # that has to be its own. 1K of the 4K DMEM, which fits: rspq's share plus
    # everything above still leaves headroom.
    .align 4
BIQUAD_DAMP_BUFFER: .ds.b (SYNTH_BIQUAD_SAMPLES * 2 * 2 * 8)

    # The fused command uses compact four-lane effect planes, at most 512
    # bytes. Its descriptor lives in the otherwise-unused upper half of this
    # existing 1KB buffer, so fusion consumes no additional DMEM.
#define CHAIN_DESC_BUFFER (BIQUAD_DAMP_BUFFER + 512)
#define OSC_DESC_BUFFER   (CHAIN_DESC_BUFFER + 48)

#if defined(FAKE08_AUDIO_RSP_RESIDENT)
    # `packed` is shifted right by 16 into fp. Bit 14 is outside the
    # reverb/oscillator metadata currently used by the fused chain.
#define SYNTH_PACK_RESIDENT 0x4000
#endif

    .align 4
MIX_OUT_BUFFER: .ds.b (SYNTH_MIX_SAMPLES * 4)

    .text

    # Splats a 16-bit immediate across every lane. The RSP has no
    # vector-immediate form, so a constant has to go out through the scalar
    # unit into lane 0 and then be broadcast from there.
.macro vbroadcast vreg, imm, tmp
    li \tmp, \imm
    mtc2 \tmp, \vreg\().e0
    vor \vreg, vzero, \vreg\().e0
.endm

    #############################################################
    # SynthCmd_Passthrough (retired)
    #
    # Keep command zero as a harmless stub so every later command retains its
    # established rspq ID. The old bring-up copy loop had no callers after the
    # fused chain began writing the final audio buffer directly; removing it
    # recovers the IMEM used by common-path specializations below.
    #############################################################
SynthCmd_Passthrough:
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
#if defined(FAKE08_AUDIO_OSC_KERNEL)
#if defined(FAKE08_AUDIO_RSP_RESIDENT)
    # Resident prologue (reusing the retired command-1 body in oscillator
    # builds): a0/a1 are the two authoritative filter blocks.
    move s0, a0
    li s4, %lo(BIQUAD_BLOCK)
    jal DMAIn
    li t0, BIQUAD_BLOCK_SIZE - 1
    move s0, a1
    li s4, %lo(BIQUAD_BLOCK2)
    jal DMAIn
    li t0, BIQUAD_BLOCK_SIZE - 1
    j RSPQ_Loop
    nop
#else
    # The fused chain and live oscillator oracles cover this multiply shape.
    # Retain the command ID, not the superseded standalone test body.
    j RSPQ_Loop
    nop
#endif
#else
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
#endif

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
    # For PHASER specifically, when it is ported: the pitch-dependent detune
    # ratio is NOT a table lookup out here. It is one Q16.16 constant per
    # note, so the CPU looks it up (phaser_ratio_fixed in source/synth.cpp)
    # while building the note's parameter block and hands it over as a plain
    # argument -- no 64-entry table in DMEM, no divide, no exp2 on the RSP.
    # The second oscillator then costs two instructions, not the usual
    # four-instruction 32x32 chain, because only frac() of the product is
    # ever needed: with the ratio's high half zero and its low half >= 0x8000
    # (hence vmudl/vmadm, whose multiplier is unsigned -- vmudn/vmadh would
    # read it as negative),
    #
    #     vmudl vtmp, vadvlo, vratio    # (advance_lo * ratio) >> 16
    #     vmadm vt2,  vadvhi, vratio    # += advance_hi * ratio, ACC_LO slice
    #
    # leaves frac(advance * ratio) in vt2 directly, since Q16.16 frac() is
    # just the low 16 bits of the product's Q16.16 result.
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
#define vrun    $v01    // per-channel eligible prefix length
#define vgainl  $v02    // per-channel Q16.16 gain halves
#define vgainh  $v27
#define vbits   $v28    // lane bit weights
#define vmask   $v30    // scalar-expanded instrument mask
#define vpulsethr $v24
#define vtbias  $v14
#define vsh     $v18
#define vsl     $v19
#define vph     $v20
#define vpl     $v21
#define voldhi  $v08    // fallback scratch, rebuilt before either is reused
#define voldlo  $v07
#define vindex  $v26    // current sample ordinal, broadcast to all lanes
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
#if defined(FAKE08_AUDIO_OSC_KERNEL)
    # The live kernel no longer uses the legacy one-instrument runway. Keep
    # command 2 as a harmless compatibility stub so command IDs remain stable.
    j RSPQ_Loop
    nop
#else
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
    li t3, SYNTH_INST_ORGAN
    beq t9, t3, SynthOrganSetup
    li t3, SYNTH_INST_TILTED_SAW
    beq t9, t3, SynthTiltedSawSetup
    andi t7, s6, SYNTH_FILTER_BUZZ

    # INST_SAW has no buzz kernel -- that variant reads fmod(advance, 2.0),
    # which needs a bit of phase this command does not carry -- so it has to
    # be excluded here rather than silently rendered as the non-buzz saw,
    # which would be wrong in a way nothing would notice.
    li t3, SYNTH_INST_SAW
    bne t9, t3, SynthDispatchTriangle
    nop
    beqz t7, SynthSawSetup
    nop

SynthDispatchTriangle:
    bnez t7, SynthTriangleBuzzSetup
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

    j SynthWaveBlockStore
    nop

    #########################################################
    # INST_ORGAN (non-buzz)
    #
    # Two triangles of different slope, spliced at t = 0.5:
    #
    #     ret = t < 0.5 ? 3.0 - abs(24*t - 6.0)
    #                   : 1.0 - abs(16*t - 12.0)
    #     return ret * (1/9)
    #
    # Both halves are evaluated for every lane and then merged. There is no
    # per-lane branching to be had, and each half is only a dozen
    # instructions, so computing the one that gets thrown away is cheaper
    # than any alternative.
    #
    # The closing (1/9) is why this instrument could not be ported until the
    # CPU oracle changed. The RSP cannot divide, and multiplying by
    # round(65536/9) does not agree with dividing by 9 to the last bit --
    # 1.0/9 truncates to 7281 one way and 7282 the other. synth.cpp now
    # multiplies by this same reciprocal, so the two agree exactly.
    #########################################################

#define vk24    $v18
#define vk6     $v19
#define vk12    $v20
#define vk3     $v21
#define vrecip9 $v22
#define valo    $v23    // the t < 0.5 branch's value
#define vahi    $v24
#define vblo    $v25    // the t >= 0.5 branch's value
#define vbhi    $v26

SynthOrganSetup:
    vbroadcast vk24, 24, t3
    vbroadcast vk6, 6, t3
    vbroadcast vk12, 12, t3
    vbroadcast vk3, 3, t3
    vbroadcast vrecip9, 7282, t3        # fixed16_recip(fixed16_from_int(9))
    vaddc vone, vzero, K1

SynthOrganLoop:
    vaddc vfrac, vphase, voff

    # 3.0 - abs(24*t - 6.0)
    vmudn vacc, vfrac, vk24
    vsar valo, COP2_ACC_LO
    vsar vahi, COP2_ACC_MD
    vsubc valo, valo, vzero
    vsub  vahi, vahi, vk6
    vsubc vnlo, vzero, valo
    vsub  vnhi, vzero, vahi
    vlt   vacc, vahi, vzero
    vmrg  vahi, vnhi, vahi
    vmrg  valo, vnlo, valo
    vsubc valo, vzero, valo
    vsub  vahi, vk3, vahi

    # 1.0 - abs(16*t - 12.0)
    vmudn vacc, vfrac, K16
    vsar vblo, COP2_ACC_LO
    vsar vbhi, COP2_ACC_MD
    vsubc vblo, vblo, vzero
    vsub  vbhi, vbhi, vk12
    vsubc vnlo, vzero, vblo
    vsub  vnhi, vzero, vbhi
    vlt   vacc, vbhi, vzero
    vmrg  vbhi, vnhi, vbhi
    vmrg  vblo, vnlo, vblo
    vsubc vblo, vzero, vblo
    vsub  vbhi, vone, vbhi

    # Splice. "t < 0.5" unsigned is exactly "the top bit of t is clear", i.e.
    # t read as a signed 16-bit value is non-negative -- so unlike the
    # duty-cycle compare above, this one needs no bias at all.
    vge   vacc, vfrac, vzero
    vmrg  vrhi, vahi, vbhi
    vmrg  vrlo, valo, vblo

    # * (1/9), via the signed 32x16 chain: reading {ACC_HI:ACC_MD} is the >>16.
    vmudn vacc, vrlo, vrecip9
    vmadh vacc, vrhi, vrecip9
    vsar vrlo, COP2_ACC_MD
    vsar vrhi, COP2_ACC_HI

    sqv vrhi, 0x00,t5
    sqv vrlo, 0x00,t6
    addi t5, t5, 16
    addi t6, t6, 16

    vaddc vphase, vphase, vstep
    addi t8, t8, -8
    bgtz t8, SynthOrganLoop
    nop

    j SynthWaveBlockStore
    nop

    #########################################################
    # INST_TILTED_SAW
    #
    #     ret = t < a ? 2*t / a - 1.0
    #                 : 2*(1-t) / (1-a) - 1.0
    #     return ret * 0.5
    #
    # with a = 0.875, or 0.975 when buzzing. This is the case that makes the
    # reciprocal approach earn its keep: 1/a is about 1.14 and 1/(1-a) is 8.0
    # (40.0 when buzzing), so none of these reciprocals fit the 16-bit
    # multiplier at all. They don't have to. Splitting a reciprocal r into
    # its integer and fractional parts is exact,
    #
    #     fixed16_mul(v, r) == (r >> 16) * v + fixed16_mul(v, r & 0xFFFF)
    #
    # because the integer part contributes a whole number of Q16.16 units and
    # so passes through the truncation untouched. Better still, the two terms
    # need no explicit add: the fractional part is computed with the unsigned
    # 32x16 chain (vmudl/vmadm) into {ACC_MD:ACC_LO}, and the integer part is
    # then accumulated into that same pair by vmadn/vmadh, which is where an
    # untruncated product lands. Four multiplies, no adds, exactly
    # fixed16_mul(v, r) as fixedpoint.h defines it.
    #########################################################

#define vulo    $v07    // u = 2*t                     (reuses the triangle's
#define vuhi    $v08    //                              scratch registers)
#define vwlo    $v09    // w = 2*(1-t)
#define vwhi    $v10
#define vna     $v18    // integer part of 1/a         (reuses the organ's)
#define vfa     $v19    // fractional part of 1/a
#define vnb     $v20    // integer part of 1/(1-a)
#define vfb     $v21    // fractional part of 1/(1-a)

SynthTiltedSawSetup:
    andi t3, s6, SYNTH_FILTER_BUZZ
    bnez t3, SynthTiltedSawBuzz
    nop

    # a = 0.875: 1/a = 74898 = 1*65536 + 9362, 1/(1-a) = 524288 = 8*65536 + 0
    li t4, 57344
    vbroadcast vna, 1, t3
    vbroadcast vfa, 9362, t3
    vbroadcast vnb, 8, t3
    vbroadcast vfb, 0, t3
    j SynthTiltedSawCommon
    nop

SynthTiltedSawBuzz:
    # a = 0.975: 1/a = 67217 = 1*65536 + 1681, 1/(1-a) = 2620480 = 39*65536 + 64576
    li t4, 63897
    vbroadcast vna, 1, t3
    vbroadcast vfa, 1681, t3
    vbroadcast vnb, 39, t3
    vbroadcast vfb, 64576, t3

SynthTiltedSawCommon:
    # a is above 0.5, so comparing against it needs the same unsigned-to-signed
    # bias the duty-cycle kernel uses.
    xori t4, t4, 0x8000
    mtc2 t4, vthr.e0
    vor  vthr, vzero, vthr.e0
    vaddc vone, vzero, K1

SynthTiltedSawLoop:
    vaddc vfrac, vphase, voff

    # u = 2*t, as a full 32-bit product rather than a truncated one, so read
    # back from {ACC_MD:ACC_LO}.
    vmudn vacc, vfrac, K2
    vsar vulo, COP2_ACC_LO
    vsar vuhi, COP2_ACC_MD

    # u * (1/a)
    vmudl vacc, vulo, vfa
    vmadm vacc, vuhi, vfa
    vmadn vacc, vulo, vna
    vmadh vacc, vuhi, vna
    vsar valo, COP2_ACC_LO
    vsar vahi, COP2_ACC_MD

    # w = 2*(1-t). The borrow out of the low half is what carries 1.0 - t
    # correctly when t is zero, which is why this is a vsubc/vsub pair.
    vsubc vwlo, vzero, vfrac
    vsub  vwhi, vone, vzero
    vmudn vacc, vwlo, K2
    vmadh vacc, vwhi, K2
    vsar vwlo, COP2_ACC_LO
    vsar vwhi, COP2_ACC_MD

    # w * (1/(1-a))
    vmudl vacc, vwlo, vfb
    vmadm vacc, vwhi, vfb
    vmadn vacc, vwlo, vnb
    vmadh vacc, vwhi, vnb
    vsar vblo, COP2_ACC_LO
    vsar vbhi, COP2_ACC_MD

    vxor vtbias, vfrac, K32768
    vlt  vacc, vtbias, vthr
    vmrg vrhi, vahi, vbhi
    vmrg vrlo, valo, vblo

    # Both branches end in -1.0, so it is subtracted once after the merge.
    vsubc vrlo, vrlo, vzero
    vsub  vrhi, vrhi, vone

    # * 0.5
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
    bgtz t8, SynthTiltedSawLoop
    nop

    j SynthWaveBlockStore
    nop

    #########################################################
    # INST_SAW (non-buzz)
    #
    #     ret = t < 0.5 ? t : t - 1.0
    #     return 0.653 * ret
    #
    # The cheapest kernel here, because of an accident of the format: t and
    # t - 1.0 have identical low halves (subtracting 1.0 only borrows out of
    # the high half), so the branch reduces to choosing 0 or -1 for the high
    # half and nothing else. The buzz variant is missing on purpose -- it
    # reads fmod(advance, 2.0), which needs bit 16 of the unwrapped phase,
    # and this kernel only tracks the low 16.
    #########################################################

#define vk653   $v18    // 0.653 (reuses the tilted saw's 1/a register)

SynthSawSetup:
    vbroadcast vk653, 42795, t3     # fixed16_from_float(0.653f)
    vnor vneghi, vzero, vzero       # -1 in every lane

SynthSawLoop:
    vaddc vfrac, vphase, voff
    vge  vacc, vfrac, vzero
    vmrg vrhi, vzero, vneghi

    # 42795 overflows a signed 16-bit operand, so this is the unsigned form
    # of the 32x16 chain, result read from {ACC_MD:ACC_LO}.
    vmudl vacc, vfrac, vk653
    vmadm vacc, vrhi, vk653
    vsar vrlo, COP2_ACC_LO
    vsar vrhi, COP2_ACC_MD

    sqv vrhi, 0x00,t5
    sqv vrlo, 0x00,t6
    addi t5, t5, 16
    addi t6, t6, 16

    vaddc vphase, vphase, vstep
    addi t8, t8, -8
    bgtz t8, SynthSawLoop
    nop

    j SynthWaveBlockStore
    nop

    #########################################################
    # INST_TRIANGLE, buzz variant
    #
    #     ret = triangle(t) * 0.75 + tilted_saw(t, 0.875) * 0.25
    #     return ret * 0.5
    #
    # Both of the earlier kernels, run back to back on the same t. The tilt
    # constant is 0.875, i.e. exactly the non-buzz INST_TILTED_SAW curve,
    # which is why the oracle shares one function between them.
    #########################################################

#define vtrlo   $v27    // the plain triangle, held while the saw is computed
#define vtrhi   $v28
#define vk75    $v22    // 0.75 (reuses the organ's reciprocal register)
#define vk25    $v15    // 0.25 (reuses the duty cycle's +0.25 register)

SynthTriangleBuzzSetup:
    li t4, 57344
    vbroadcast vna, 1, t3
    vbroadcast vfa, 9362, t3
    vbroadcast vnb, 8, t3
    vbroadcast vfb, 0, t3
    vbroadcast vk75, 49152, t3
    vbroadcast vk25, 16384, t3
    xori t4, t4, 0x8000
    mtc2 t4, vthr.e0
    vor  vthr, vzero, vthr.e0
    vaddc vone, vzero, K1

SynthTriangleBuzzLoop:
    vaddc vfrac, vphase, voff

    # 1.0 - abs(4*t - 2.0), stashed while the saw runs.
    vmudn vacc, vfrac, K4
    vsar vxlo, COP2_ACC_LO
    vsar vxhi, COP2_ACC_MD
    vsubc vxlo, vxlo, vzero
    vsub  vxhi, vxhi, K2
    vsubc vnlo, vzero, vxlo
    vsub  vnhi, vzero, vxhi
    vlt   vacc, vxhi, vzero
    vmrg  vxhi, vnhi, vxhi
    vmrg  vxlo, vnlo, vxlo
    vsubc vtrlo, vzero, vxlo
    vsub  vtrhi, vone, vxhi

    # The tilted saw at a = 0.875, exactly as above.
    vmudn vacc, vfrac, K2
    vsar vulo, COP2_ACC_LO
    vsar vuhi, COP2_ACC_MD
    vmudl vacc, vulo, vfa
    vmadm vacc, vuhi, vfa
    vmadn vacc, vulo, vna
    vmadh vacc, vuhi, vna
    vsar valo, COP2_ACC_LO
    vsar vahi, COP2_ACC_MD
    vsubc vwlo, vzero, vfrac
    vsub  vwhi, vone, vzero
    vmudn vacc, vwlo, K2
    vmadh vacc, vwhi, K2
    vsar vwlo, COP2_ACC_LO
    vsar vwhi, COP2_ACC_MD
    vmudl vacc, vwlo, vfb
    vmadm vacc, vwhi, vfb
    vmadn vacc, vwlo, vnb
    vmadh vacc, vwhi, vnb
    vsar vblo, COP2_ACC_LO
    vsar vbhi, COP2_ACC_MD
    vxor vtbias, vfrac, K32768
    vlt  vacc, vtbias, vthr
    vmrg vrhi, vahi, vbhi
    vmrg vrlo, valo, vblo
    vsubc vrlo, vrlo, vzero
    vsub  vrhi, vrhi, vone

    # Each product is truncated on its own, because the oracle is two
    # separate fixed16_mul calls. Accumulating both into one slice pair
    # instead would floor their sum, which is not the same number whenever
    # the two fractional parts happen to add up past 1.
    #
    # Both use the unsigned form of the chain. 0.75 is raw 49152, i.e. 0xC000,
    # which a vmudn/vmadh pair would read as -16384 -- the multiplier there is
    # signed, so any constant at or above 0.5 has to come through vmudl/vmadm
    # instead. 0.25 would fit either way; it goes the same route for symmetry.
    vmudl vacc, vtrlo, vk75
    vmadm vacc, vtrhi, vk75
    vsar valo, COP2_ACC_LO
    vsar vahi, COP2_ACC_MD
    vmudl vacc, vrlo, vk25
    vmadm vacc, vrhi, vk25
    vsar vblo, COP2_ACC_LO
    vsar vbhi, COP2_ACC_MD
    vaddc vrlo, valo, vblo
    vadd  vrhi, vahi, vbhi

    # * 0.5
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
    bgtz t8, SynthTriangleBuzzLoop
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
#endif

 #if defined(FAKE08_AUDIO_OSC_KERNEL)
    #############################################################
    # SynthCmd_OscillatorStage
    #
    # One descriptor represents one live voice. Eight vector lanes are eight
    # consecutive samples, which matches ld45's observed one-eligible-voice
    # workload and uses the complete vector unit. Results scatter directly to
    # that channel's element in eight consecutive SYNTH_MIX_BUFFER records.
    #
    # Descriptor: {phi,dphi,gain,instrument,filters,samples} (16 bytes).
    # High-byte metadata carries destination channel in bits 1:0 and the
    # SAW-buzz two-cycle phase bit in bit 2. `s6` is the chunk length.
    #############################################################
SynthCmd_OscillatorStage:
    move s0, a0
    li s4, %lo(OSC_DESC_BUFFER)
    jal DMAIn
    li t0, 16 - 1

    # Expand the CPU fallback first; the time-vector pass replaces one voice.
    sll s0, a2, 8
    srl s0, s0, 8
    srl s3, a2, 24
    move s6, a1
    move s5, zero
SynthOscPopulate:
    sll t0, s6, 4
    li s4, %lo(BIQUAD_DAMP_BUFFER)
    jal DMAIn
    addi t0, t0, -1
    li t4, %lo(BIQUAD_DAMP_BUFFER)
    li t5, %lo(SYNTH_MIX_BUFFER)
    move t8, s6
SynthOscExpand:
    ldv voldhi.e0, 0x00,t4
    ldv voldlo.e0, 0x08,t4
    sqv voldhi, 0x00,t5
    sqv voldlo, 0x10,t5
    addi t4, t4, 16
    addi t5, t5, 32
    addi t8, t8, -1
    bgtz t8, SynthOscExpand
    nop

    andi t0, s3, 0x80
    bnez t0, SynthOscEventLanes
    nop

    li a0, %lo(OSC_DESC_BUFFER)
    andi t0, s3, 3
    sll t0, t0, 1
    li a1, %lo(SYNTH_MIX_BUFFER)
    add a1, a1, t0
    move a2, s6
    srl a3, s3, 2
    jal SynthOscTimeVoice
    andi a3, a3, 1

    b SynthOscDone
    nop

SynthOscEventLanes:
    move s3, zero
SynthOscEventLaneLoop:
    sll t0, s3, 4
    li a0, %lo(OSC_DESC_BUFFER)
    add a0, a0, t0
    lbu a2, 14(a0)
    beqz a2, SynthOscEventNextLane
    nop

    lbu t0, 15(a0)
    beqz t0, SynthOscEventTableReady
    nop
    li t4, %lo(CHAIN_DESC_BUFFER)
    lw s0, 44(t4)
    sll s0, s0, 8
    srl s0, s0, 8
    sll t0, s3, 7
    add s0, s0, t0
    addi s0, s0, 64
    li s4, %lo(BIQUAD_DAMP_BUFFER)
    jal DMAIn
    li t0, 128 - 1
SynthOscEventTableReady:
    li a1, %lo(SYNTH_MIX_BUFFER)
    sll t0, s3, 1
    add a1, a1, t0
    lw t0, 0(a0)
    srl a3, t0, 16
    andi a3, a3, 1
    lbu t0, 15(a0)
    sll t0, t0, 1
    or a3, a3, t0
    jal SynthOscTimeVoice
    andi a3, a3, 3

SynthOscEventNextLane:
    addi s3, s3, 1
    slti t0, s3, 4
    bnez t0, SynthOscEventLaneLoop
    nop

SynthOscDone:
    beqz s5, RSPQ_Loop
    nop
    j SynthChainSkipExpand
    nop

    #############################################################
    # Time-vector oscillator: a0 descriptor, a1 channel element in the mix
    # plane, a2 sample count, a3 SAW-buzz cycle bit.
    #############################################################
SynthOscTimeVoice:
    # frac(phi + lane*dphi), then advance the vector by 8*dphi per group.
    andi t6, a3, 2
    bnez t6, SynthOscVariableInputs
    nop
    li t4, %lo(SYNTH_LANE_INDEX)
    lqv vidx, 0x00,t4
    lhu t0, 6(a0)
    mtc2 t0, vstep.e0
    vor vstep, vzero, vstep.e0
    vmudn vacc, vstep, vidx
    vsar voff, COP2_ACC_LO
    sll t0, t0, 3
    mtc2 t0, vstep.e0
    vor vstep, vzero, vstep.e0
    lhu t0, 2(a0)
    mtc2 t0, vphase.e0
    vor vphase, vzero, vphase.e0

    # Full Q16.16 gain, broadcast once per voice.
    lh t0, 8(a0)
    mtc2 t0, $v27.e0
    vor $v27, vzero, $v27.e0
    lhu t0, 10(a0)
    mtc2 t0, $v28.e0
    vor $v28, vzero, $v28.e0
    j SynthOscInputsReady
    nop

SynthOscVariableInputs:
    li t4, %lo(BIQUAD_DAMP_BUFFER)
    lqv vphase, 0x00,t4
    vxor voff, voff, voff
    vxor vstep, vstep, vstep
    vxor $v27, $v27, $v27
    lqv $v28, 0x40,t4

SynthOscInputsReady:
    lbu t7, 12(a0)                 # instrument
    lbu t9, 13(a0)
    andi t9, t9, SYNTH_FILTER_BUZZ
    addi t8, a2, 7
    srl t8, t8, 3                  # ceil(samples / 8)

    li t0, SYNTH_INST_ORGAN
    beq t7, t0, SynthOscOrganSetup
    nop
    li t0, SYNTH_INST_TILTED_SAW
    beq t7, t0, SynthOscTiltedSawSetup
    nop

    # Shared SAW/rectangular-wave constants. fixed16_from_float truncates.
    vaddc $v05, vzero, K1          # 1.0 high half for plain triangle
    vnor vneghi, vzero, vzero
    vbroadcast $v18, 42795, t0      # 0.653
    vbroadcast $v19, 54394, t0      # 0.83
    vbroadcast $v20, 5570, t0       # 0.085
    vxor $v10, vzero, K32768        # exact 0.5 endpoint
    sll t0, a3, 15
    mtc2 t0, $v09.e0
    vor $v09, vzero, $v09.e0       # cycle bit as frac sign bit
    vaddc $v15, vzero, K16384       # +0.25 low
    vsubc $v16, vzero, K16384       # -0.25 low

    # SQUARE/PULSE threshold is biased once so signed vlt implements unsigned
    # order. SAW does not consume it, but shares this setup to keep the hot
    # time loop free of scalar filter branches.
    li t0, 20709                    # PULSE plain: 0.316
    li t2, SYNTH_INST_SQUARE
    bne t7, t2, SynthOscThresholdBuzz
    nop
    li t0, 32768                    # SQUARE plain: 0.5
SynthOscThresholdBuzz:
    beqz t9, SynthOscThresholdReady
    nop
    li t0, 16711                    # PULSE buzz: 0.255
    bne t7, t2, SynthOscThresholdReady
    nop
    li t0, 26214                    # SQUARE buzz: 0.4
SynthOscThresholdReady:
    xori t0, t0, 0x8000
    mtc2 t0, $v21.e0
    vor $v21, vzero, $v21.e0
    j SynthOscTimeLoop
    nop

SynthOscOrganSetup:
    # Exact constants shared with the older block-vector organ kernel. The
    # live planner admits only the plain variant; buzz needs another piecewise
    # cut and remains on the CPU until it earns its IMEM.
    vbroadcast $v18, 24, t0
    vbroadcast $v19, 6, t0
    vbroadcast $v20, 12, t0
    vbroadcast $v21, 3, t0
    vbroadcast $v22, 7282, t0       # fixed16_recip(9.0)
    vaddc $v05, vzero, K1
    j SynthOscTimeLoop
    nop

SynthOscTiltedSawSetup:
    # Exact reciprocal decomposition from the retired block-vector kernel.
    # The integer and unsigned fractional halves avoid an RSP divide while
    # preserving fixed16_mul's truncation exactly.
    bnez t9, SynthOscTiltedSawBuzzSetup
    nop
    li t0, 57344                    # a = 0.875
    vbroadcast $v18, 1, t2
    vbroadcast $v19, 9362, t2
    vbroadcast $v20, 8, t2
    vbroadcast $v21, 0, t2
    j SynthOscTiltedSawCommonSetup
    nop
SynthOscTiltedSawBuzzSetup:
    li t0, 63897                    # a = 0.975
    vbroadcast $v18, 1, t2
    vbroadcast $v19, 1681, t2
    vbroadcast $v20, 39, t2
    vbroadcast $v21, 64576, t2
SynthOscTiltedSawCommonSetup:
    xori t0, t0, 0x8000
    mtc2 t0, $v13.e0
    vor $v13, vzero, $v13.e0
    vaddc $v05, vzero, K1
    j SynthOscTimeLoop
    nop

SynthOscTimeLoop:
    vaddc vfrac, vphase, voff
    li t0, SYNTH_INST_ORGAN
    beq t7, t0, SynthOscTimeOrgan
    nop
    li t0, SYNTH_INST_TILTED_SAW
    beq t7, t0, SynthOscTimeTiltedSaw
    nop
    li t0, SYNTH_INST_TRIANGLE
    beq t7, t0, SynthOscTimeTriangle
    nop
    li t0, SYNTH_INST_PULSE
    beq t7, t0, SynthOscTimeRect
    nop
    li t0, SYNTH_INST_SQUARE
    beq t7, t0, SynthOscTimeRect
    nop

    # SAW: (frac interpreted in [-0.5,0.5)) * 0.653.
    vge vacc, vfrac, vzero
    vmrg $v22, vzero, vneghi
    vmudl vacc, vfrac, $v18
    vmadm vacc, $v22, $v18
    vsar vrlo, COP2_ACC_LO
    vsar vrhi, COP2_ACC_MD
    beqz t9, SynthOscTimeGain
    nop

    # Buzz SAW's cut interval depends on bit 16 of the phase. The CPU rejects
    # chunks that cross that bit, so one scalar descriptor bit covers all 32
    # samples. Preserve the oracle's strict behavior at exactly frac==0.5.
    vmudl vacc, vfrac, $v19
    vmadm vacc, $v22, $v19
    vsar $v23, COP2_ACC_LO
    vsar $v24, COP2_ACC_MD
    vor $v07, vzero, $v24
    vor $v08, vzero, $v23
    vsubc $v25, $v23, $v20
    vsub $v31, $v24, vzero
    vxor vtbias, vfrac, $v09
    vlt vacc, vtbias, vzero
    vmrg $v24, $v31, $v24
    vmrg $v23, $v25, $v23
    vaddc $v25, vzero, vzero       # clear sticky VCO before equality
    veq vacc, vfrac, $v10
    vmrg $v24, $v07, $v24
    vmrg $v23, $v08, $v23
    vmudl vacc, $v23, $v18
    vmadm vacc, $v24, $v18
    vsar vrlo, COP2_ACC_LO
    vsar vrhi, COP2_ACC_MD
    j SynthOscTimeGain
    nop

SynthOscTimeTiltedSaw:
    # u = 2*t, then multiply by split 1/a without losing the low half.
    vmudn vacc, vfrac, K2
    vsar $v07, COP2_ACC_LO
    vsar $v08, COP2_ACC_MD
    vmudl vacc, $v07, $v19
    vmadm vacc, $v08, $v19
    vmadn vacc, $v07, $v18
    vmadh vacc, $v08, $v18
    vsar $v23, COP2_ACC_LO
    vsar $v24, COP2_ACC_MD

    # w = 2*(1-t), then multiply by split 1/(1-a).
    vsubc $v09, vzero, vfrac
    vsub  $v10, $v05, vzero
    vmudn vacc, $v09, K2
    vmadh vacc, $v10, K2
    vsar $v09, COP2_ACC_LO
    vsar $v10, COP2_ACC_MD
    vmudl vacc, $v09, $v21
    vmadm vacc, $v10, $v21
    vmadn vacc, $v09, $v20
    vmadh vacc, $v10, $v20
    vsar $v25, COP2_ACC_LO
    vsar $v26, COP2_ACC_MD

    # Select at unsigned t<a, subtract 1.0, and multiply by 0.5.
    vxor vtbias, vfrac, K32768
    vlt  vacc, vtbias, $v13
    vmrg vrhi, $v24, $v26
    vmrg vrlo, $v23, $v25
    vsubc vrlo, vrlo, vzero
    vsub  vrhi, vrhi, $v05
    vmudl vacc, vrlo, K32768
    vmadm vacc, vrhi, K32768
    vsar vrlo, COP2_ACC_LO
    vsar vrhi, COP2_ACC_MD
    j SynthOscTimeGain
    nop

SynthOscTimeOrgan:
    # first = 3 - abs(24*t - 6)
    vmudn vacc, vfrac, $v18
    vsar $v23, COP2_ACC_LO
    vsar $v24, COP2_ACC_MD
    vsubc $v23, $v23, vzero
    vsub  $v24, $v24, $v19
    vsubc $v07, vzero, $v23
    vsub  $v08, vzero, $v24
    vlt   vacc, $v24, vzero
    vmrg  $v24, $v08, $v24
    vmrg  $v23, $v07, $v23
    vsubc $v23, vzero, $v23
    vsub  $v24, $v21, $v24

    # second = 1 - abs(16*t - 12)
    vmudn vacc, vfrac, K16
    vsar $v25, COP2_ACC_LO
    vsar $v26, COP2_ACC_MD
    vsubc $v25, $v25, vzero
    vsub  $v26, $v26, $v20
    vsubc $v07, vzero, $v25
    vsub  $v08, vzero, $v26
    vlt   vacc, $v26, vzero
    vmrg  $v26, $v08, $v26
    vmrg  $v25, $v07, $v25
    vsubc $v25, vzero, $v25
    vsub  $v26, $v05, $v26

    # Splice at t=0.5, then multiply by the oracle's reciprocal of nine.
    vge   vacc, vfrac, vzero
    vmrg  vrhi, $v24, $v26
    vmrg  vrlo, $v23, $v25
    vmudn vacc, vrlo, $v22
    vmadh vacc, vrhi, $v22
    vsar  vrlo, COP2_ACC_MD
    vsar  vrhi, COP2_ACC_HI
    j SynthOscTimeGain
    nop

SynthOscTimeTriangle:
    # 0.5 * (1.0 - abs(4*t - 2.0)), matching waveform_fixed's
    # full Q16.16 intermediate rather than approximating it in one half.
    vmudn vacc, vfrac, K4
    vsar $v07, COP2_ACC_LO
    vsar $v08, COP2_ACC_MD
    vsubc $v07, $v07, vzero
    vsub  $v08, $v08, K2

    vsubc $v09, vzero, $v07
    vsub  $v10, vzero, $v08
    vlt   vacc, $v08, vzero
    vmrg  $v08, $v10, $v08
    vmrg  $v07, $v09, $v07

    vsubc vrlo, vzero, $v07
    vsub  vrhi, $v05, $v08
    vmudl vacc, vrlo, K32768
    vmadm vacc, vrhi, K32768
    vsar vrlo, COP2_ACC_LO
    vsar vrhi, COP2_ACC_MD
    j SynthOscTimeGain
    nop

SynthOscTimeRect:
    vxor vtbias, vfrac, K32768
    vlt vacc, vtbias, $v21
    vmrg vrhi, vzero, vneghi
    vmrg vrlo, $v15, $v16

SynthOscTimeGain:
    vmudl vacc, vrlo, $v28
    vmadm vacc, vrhi, $v28
    vmadn vacc, vrlo, $v27
    vmadh vacc, vrhi, $v27
    vsar vrlo, COP2_ACC_LO
    vsar vrhi, COP2_ACC_MD

    # Scatter the eight time lanes into one channel element of eight native
    # sample records. SSV's offsets are bytes; each record is 32 bytes.
    ssv vrhi.e0, 0x000,a1
    ssv vrlo.e0, 0x010,a1
    ssv vrhi.e1, 0x020,a1
    ssv vrlo.e1, 0x030,a1
    ssv vrhi.e2, 0x040,a1
    ssv vrlo.e2, 0x050,a1
    ssv vrhi.e3, 0x060,a1
    ssv vrlo.e3, 0x070,a1
    addi a1, a1, 128
    ssv vrhi.e4, 0x000,a1
    ssv vrlo.e4, 0x010,a1
    ssv vrhi.e5, 0x020,a1
    ssv vrlo.e5, 0x030,a1
    ssv vrhi.e6, 0x040,a1
    ssv vrlo.e6, 0x050,a1
    ssv vrhi.e7, 0x060,a1
    ssv vrlo.e7, 0x070,a1

    addi a1, a1, 128
    addi t8, t8, -1
    blez t8, SynthOscTimeReturn
    nop
    beqz t6, SynthOscTimeAdvanceConstant
    nop
    addi t4, t4, 16
    lqv vphase, 0x00,t4
    lqv $v28, 0x40,t4
    j SynthOscTimeLoop
    nop
SynthOscTimeAdvanceConstant:
    vaddc vphase, vphase, vstep
    j SynthOscTimeLoop
    nop
SynthOscTimeReturn:
    jr ra
    nop
#endif

    # The oscillator aliases above describe a different register allocation
    # from the filter and mix kernels below. End their preprocessor lifetime
    # here so later allocations are explicit rather than silent redefinitions.
#undef vph
#undef vpl
#undef vsh
#undef vsl
#undef vbits

    #############################################################
    # SynthCmd_BiquadBlock
    #
    # Runs eight independent biquads -- one per vector lane -- over a block of
    # samples, bit-exact against filter::run_fixed (source/filter.cpp):
    #
    #   out = c1*in + c2*lin + c3*llin - c4*lout - c5*llout
    #
    # Eight lanes is exactly the shape the audio chain wants: four channels
    # times two dampen stages. They are not eight *independent* filters there
    # -- damp2 consumes damp1's output -- so the caller runs this twice with
    # four lanes live each time. The kernel itself does not care; it just runs
    # whatever eight filters it is handed.
    #
    # Each of the five products is truncated *separately*, because that is what
    # fixed16_mul does before they are summed. Accumulating all five into one
    # RSP accumulator would floor their sum instead, which differs whenever the
    # discarded fractions carry past 1 -- so this is five independent 32x32
    # chains plus explicit 32-bit adds, not one long multiply-accumulate. That
    # is the whole reason this kernel is as long as it is.
    #
    # The 32x32 chain is exact for (a*b)>>16. The four partial products land at
    # exactly the right accumulator weights, and the only rounding is the
    # >>16 of the unsigned lo*lo term, which matches the arithmetic shift in
    # fixed16_mul. Unlike the oscillator's constants, the full 32x32 form is
    # needed here: biquad coefficients routinely exceed magnitude 0.5 (they
    # reach ~4), so neither operand fits the 16-bit shortcut.
    #
    # The dampen mix amount is read per sample, not once per block. That costs
    # two loads in the loop and a second DMA, and it is what lets this kernel
    # cover the whole chain with no CPU fallback: the engine recomputes the
    # amount every sample and lerps it against an active fade, so a block-wide
    # amount is wrong -- measurably, by up to 0.2 of full scale -- for any note
    # that fades while dampening is on. Hoisting the load was the only thing
    # that ever forced a sample back onto the CPU.
    #
    # ARGS:
    #   a0: RDRAM addr of the coefficient+state block (BIQUAD_BLOCK_SIZE bytes)
    #   a1: RDRAM addr of the sample block, filtered in place
    #   a2: sample count (<= SYNTH_BIQUAD_SAMPLES)
    #   a3: RDRAM addr of the per-sample dampen amounts, same 8-lane hi/lo
    #       layout as the samples
    #############################################################

#define vc1h    $v01
#define vc1l    $v02
#define vc2h    $v03
#define vc2l    $v04
#define vc3h    $v05
#define vc3l    $v06
#define vc4h    $v07
#define vc4l    $v08
#define vc5h    $v09
#define vc5l    $v10
#define vlih    $v11    // linput
#define vlil    $v12
#define vllih   $v13    // llinput
#define vllil   $v14
#define vloh    $v15    // loutput
#define vlol    $v16
#define vlloh   $v17    // lloutput
#define vllol   $v18
#define vinh    $v19    // the sample being filtered
#define vinl    $v20
#define vph     $v21    // one product, before it joins the sum
#define vpl     $v22
#define vsh     $v23    // the running sum, i.e. the raw filter output
#define vsl     $v24
#define vdh     $v25    // dampen mix amount
#define vdl     $v26

    # One product of the biquad: dst = (src * coef) >> 16, truncated on its
    # own, as a Q16.16 hi/lo pair.
.macro biquad_mul dsth, dstl, srch, srcl, coefh, coefl
    vmudl vacc, \srcl, \coefl
    vmadm vacc, \srch, \coefl
    vmadn vacc, \srcl, \coefh
    vmadh vacc, \srch, \coefh
    vsar \dstl, COP2_ACC_LO
    vsar \dsth, COP2_ACC_MD
.endm

SynthCmd_BiquadBlock:
#if defined(FAKE08_AUDIO_OSC_KERNEL)
#if defined(FAKE08_AUDIO_RSP_RESIDENT)
    # Resident epilogue (reusing the retired command-3 body): a0/a1 are the
    # two authoritative filter blocks and only their state tails are written.
    move s0, a0
    addi s0, s0, BIQUAD_STATE_OFFSET
    li s4, %lo(BIQUAD_BLOCK + BIQUAD_STATE_OFFSET)
    jal DMAOut
    li t0, BIQUAD_STATE_SIZE - 1
    move s0, a1
    addi s0, s0, BIQUAD_STATE_OFFSET
    li s4, %lo(BIQUAD_BLOCK2 + BIQUAD_STATE_OFFSET)
    jal DMAOut
    li t0, BIQUAD_STATE_SIZE - 1
    j RSPQ_Loop
    nop
#else
    # Live audio enters the in-DMEM SynthChainBiquad helper below. Keeping a
    # second DMA-in/DMA-out command for startup-only tests wastes scarce IMEM.
    j RSPQ_Loop
    nop
#endif
#else
    move s7, a2
    move s8, a3

    move s0, a0
    li s4, %lo(BIQUAD_BLOCK)
    jal DMAIn
    li t0, BIQUAD_BLOCK_SIZE - 1

    # 32 bytes per sample: hi[8] then lo[8].
    sll t1, s7, 5
    move s0, a1
    li s4, %lo(BIQUAD_SAMPLE_BUFFER)
    jal DMAIn
    addi t0, t1, -1

    # Same shape again, one dampen amount per sample per lane.
    sll t1, s7, 5
    move s0, s8
    li s4, %lo(BIQUAD_DAMP_BUFFER)
    jal DMAIn
    addi t0, t1, -1

    li t4, %lo(BIQUAD_BLOCK)
    lqv vc1h,  0x00,t4
    lqv vc1l,  0x10,t4
    lqv vc2h,  0x20,t4
    lqv vc2l,  0x30,t4
    lqv vc3h,  0x40,t4
    lqv vc3l,  0x50,t4
    lqv vc4h,  0x60,t4
    lqv vc4l,  0x70,t4
    lqv vc5h,  0x80,t4
    lqv vc5l,  0x90,t4
    lqv vlih,  0xA0,t4
    lqv vlil,  0xB0,t4
    lqv vllih, 0xC0,t4
    lqv vllil, 0xD0,t4
    lqv vloh,  0xE0,t4
    lqv vlol,  0xF0,t4
    lqv vlloh, 0x100,t4
    lqv vllol, 0x110,t4

    li t5, %lo(BIQUAD_SAMPLE_BUFFER)
    li t6, %lo(BIQUAD_DAMP_BUFFER)
    move t8, s7

SynthBiquadLoop:
    lqv vinh, 0x00,t5
    lqv vinl, 0x10,t5
    lqv vdh,  0x00,t6
    lqv vdl,  0x10,t6

    biquad_mul vsh, vsl, vinh, vinl, vc1h, vc1l

    biquad_mul vph, vpl, vlih, vlil, vc2h, vc2l
    vaddc vsl, vsl, vpl
    vadd  vsh, vsh, vph

    biquad_mul vph, vpl, vllih, vllil, vc3h, vc3l
    vaddc vsl, vsl, vpl
    vadd  vsh, vsh, vph

    biquad_mul vph, vpl, vloh, vlol, vc4h, vc4l
    vsubc vsl, vsl, vpl
    vsub  vsh, vsh, vph

    biquad_mul vph, vpl, vlloh, vllol, vc5h, vc5l
    vsubc vsl, vsl, vpl
    vsub  vsh, vsh, vph

    # Shift the delay line along. Order matters: the older word has to be
    # copied before the newer one overwrites it.
    vor vllih, vzero, vlih
    vor vllil, vzero, vlil
    vor vlih,  vzero, vinh
    vor vlil,  vzero, vinl
    vor vlloh, vzero, vloh
    vor vllol, vzero, vlol
    vor vloh,  vzero, vsh
    vor vlol,  vzero, vsl

    # What the chain actually wants is the dampen mix, not the raw filter
    # output: value = lerp(value, filtered, damp). Note the state above was
    # updated with the *raw* output, which is what filter::run_fixed feeds back
    # -- mixing into the feedback path would make this a different filter.
    #
    # The CPU guards this with `if (damp > 0)`, but the guard is redundant:
    # lerp(a, b, 0) is a + (b-a)*0, and the product is exactly zero, so the
    # unconditional form matches bit-for-bit and costs no select.
    vsubc vpl, vsl, vinl
    vsub  vph, vsh, vinh
    biquad_mul vph, vpl, vph, vpl, vdh, vdl
    vaddc vpl, vinl, vpl
    vadd  vph, vinh, vph

    sqv vph, 0x00,t5
    sqv vpl, 0x10,t5

    addi t6, t6, 32
    addi t8, t8, -1
    bgtz t8, SynthBiquadLoop
    addi t5, t5, 32

    # Only the state tail goes back; the coefficients were never written.
    li t4, %lo(BIQUAD_BLOCK)
    sqv vlih,  0xA0,t4
    sqv vlil,  0xB0,t4
    sqv vllih, 0xC0,t4
    sqv vllil, 0xD0,t4
    sqv vloh,  0xE0,t4
    sqv vlol,  0xF0,t4
    sqv vlloh, 0x100,t4
    sqv vllol, 0x110,t4

    sll t1, s7, 5

    addi s0, a0, BIQUAD_STATE_OFFSET
    li s4, %lo(BIQUAD_BLOCK + BIQUAD_STATE_OFFSET)
    jal DMAOut
    li t0, BIQUAD_STATE_SIZE - 1

    move s0, a1
    li s4, %lo(BIQUAD_SAMPLE_BUFFER)
    jal DMAOut
    addi t0, t1, -1

    j RSPQ_Loop
    nop
#endif

    #############################################################
    # SynthCmd_FusedChain
    #
    # Runs reverb-short -> reverb-long -> damp1 -> damp2 -> mix as one
    # command. The CPU supplies a 48-byte base descriptor because rspq's direct
    # argument window is only four words:
    #   +00 out       +04 samples    +08 rev1      +12 rev2
    #   +16 damp1     +20 damp2      +24 filter1   +28 filter2
    #   +32 ring-long +36 ring-short +40 packed    +44 oscillator sidecar
    # The sidecar word packs a 24-bit physical pointer plus metadata in its
    # high byte. Bit 7 selects a 64-byte four-lane event vector; otherwise the
    # low bits select the legacy single-lane oscillator/effect sidecar. Zero
    # means the ordinary compact stage path.
    #
    # `packed` is MixBlock's existing distortB:distortA:len word. The CPU
    # splits chunks at both circular-buffer wrap points, so each tap is one
    # contiguous RDRAM span.
    #############################################################
SynthCmd_FusedChain:
    move s0, a0
    li s4, %lo(CHAIN_DESC_BUFFER)
    jal DMAIn
    li t0, 48 - 1

    li t4, %lo(CHAIN_DESC_BUFFER)
    lw s0, 4(t4)                        # staged dry samples
    lw s7, 40(t4)
    andi s6, s7, 0xFF                   # sample count
    srl fp, s7, 16                      # reverb-pass mask
    lw t9, 44(t4)
    beqz t9, SynthChainExpandStage
    nop

#if defined(FAKE08_AUDIO_OSC_KERNEL)
    bltz t9, SynthChainEventSidecar
    nop

    # Fetch the optional tail and populate SYNTH_MIX_BUFFER in place. This is
    # the same oscillator body used by command 6's synthetic oracle, but it
    # returns directly to this command's effect tail: no second rspq dispatch,
    # no duplicate staging writeback, and no RDRAM intermediate waveform.
    sll s0, t9, 8
    srl s0, s0, 8
    li s4, %lo(OSC_DESC_BUFFER)
    jal DMAIn
    li t0, 32 - 1
    li t4, %lo(CHAIN_DESC_BUFFER)
    lw s0, 4(t4)
    lw t9, 44(t4)
    srl s3, t9, 24
    # Keep oscillator metadata above the two reverb-mask bits in fp so all
    # four effect helpers can see the selected channel and constant-gain flag.
    sll t0, s3, 8
    or fp, fp, t0
    move a1, s6
    li s5, 1
    j SynthOscPopulate
    nop

SynthChainEventSidecar:
    # Four 16-byte oscillator lanes. They are rendered into the native mix
    # plane immediately after the CPU fallback is expanded, so generated
    # samples never make a round trip through RDRAM.
    sll s0, t9, 8
    srl s0, s0, 8
    li s4, %lo(OSC_DESC_BUFFER)
    jal DMAIn
    li t0, 64 - 1
    li t4, %lo(CHAIN_DESC_BUFFER)
    lw s0, 4(t4)
    li s3, 0x80
    move a1, s6
    li s5, 1
    j SynthOscPopulate
    nop
#endif

SynthChainExpandStage:
    # The CPU stages only the four live channel lanes: 16 bytes/sample rather
    # than the vector unit's 32-byte eight-lane shape. DMA that compact plane
    # into the lower half of BIQUAD_DAMP_BUFFER (the descriptor begins exactly
    # at +512), then expand in DMEM. This halves the VR4300's stores, writeback,
    # and staging-ring footprint while leaving the serial filter/mix kernels in
    # their native lane-per-channel shape.
    sll t1, s6, 4
    li s4, %lo(BIQUAD_DAMP_BUFFER)
    jal DMAIn
    addi t0, t1, -1

    li t5, %lo(BIQUAD_DAMP_BUFFER)
    li t6, %lo(SYNTH_MIX_BUFFER)
    move t8, s6
    vxor vinh, vinh, vinh
    vxor vinl, vinl, vinl
SynthChainExpandValues:
    ldv vinh.e0, 0x00,t5
    ldv vinl.e0, 0x08,t5
    sqv vinh, 0x00,t6
    sqv vinl, 0x10,t6
    addi t5, t5, 16
    addi t6, t6, 32
    addi t8, t8, -1
    bgtz t8, SynthChainExpandValues
    nop
SynthChainSkipExpand:

    # Short reverb tap.
    andi t3, fp, 1
    beqz t3, SynthChainSkipRev1
    nop
    li t4, %lo(CHAIN_DESC_BUFFER)
    lw a0, 8(t4)
    lw a1, 36(t4)
#if defined(FAKE08_AUDIO_OSC_KERNEL)
    li a3, 16
#endif
    jal SynthChainReverbPass
    move a2, s6
SynthChainSkipRev1:

    # Long reverb tap. Reload len: the helper owns the scalar scratch regs.
    andi t3, fp, 2
    beqz t3, SynthChainSkipRev2
    nop
    li t4, %lo(CHAIN_DESC_BUFFER)
    lw a0, 12(t4)
    lw a1, 32(t4)
#if defined(FAKE08_AUDIO_OSC_KERNEL)
    li a3, 20
#endif
    lw a2, 40(t4)
    jal SynthChainReverbPass
    andi a2, a2, 0xFF
SynthChainSkipRev2:

    # The reverb ring stores the value entering the dampen filters.
    li t4, %lo(CHAIN_DESC_BUFFER)
    lw s0, 32(t4)
    lw t1, 40(t4)
    andi t1, t1, 0xFF
    sll t1, t1, 5
    li s4, %lo(SYNTH_MIX_BUFFER)
    jal DMAOut
    addi t0, t1, -1

    li t4, %lo(CHAIN_DESC_BUFFER)
    lw a0, 24(t4)
    lw a1, 16(t4)
    lw a2, 40(t4)
#if defined(FAKE08_AUDIO_OSC_KERNEL)
    li a3, 24
#endif
    jal SynthChainBiquad
    andi a2, a2, 0xFF

    li t4, %lo(CHAIN_DESC_BUFFER)
    lw a0, 28(t4)
    lw a1, 20(t4)
    lw a2, 40(t4)
#if defined(FAKE08_AUDIO_OSC_KERNEL)
    li a3, 28
#endif
    jal SynthChainBiquad
    andi a2, a2, 0xFF

    # Reuse MixBlock from the point after its sample DMA.
    li t4, %lo(CHAIN_DESC_BUFFER)
    lw a0, 0(t4)
    lw a2, 40(t4)
    j SynthMixLoaded
    andi s7, a2, 0xFF

#define vrev_valh  $v01
#define vrev_vall  $v02
#define vrev_taph  $v03
#define vrev_tapl  $v04
#define vrev_amth  $v05
#define vrev_amtl  $v06
#define vrev_halfh $v07
#define vrev_halfl $v08
#define vrev_prodh $v09
#define vrev_prodl $v10

    # a0 compact effect plane, a1 interleaved ring tap, a2 sample count.
    # Processes at most 16 tap samples per DMA so the 512-byte scratch buffer
    # suffices. The compact plane stays resident in BIQUAD_DAMP_BUFFER.
SynthChainReverbPass:
    move k1, ra

    sll t1, a2, 4                     # 16 bytes/effect sample
    move s0, a0
    li s4, %lo(BIQUAD_DAMP_BUFFER)
    jal DMAIn
    addi t0, t1, -1

#if defined(FAKE08_AUDIO_OSC_KERNEL)
    # A steady oscillator's effects are invariant for the whole chunk. Patch
    # only its selected lane in the compact plane after DMA; all other voices
    # retain their CPU-staged values. fp bit 11 is metadata bit 3.
    andi t0, fp, 0x800
    beqz t0, SynthChainReverbEffectsReady
    srl t1, fp, 8
    andi t1, t1, 3
    sll t1, t1, 1
    li t4, %lo(OSC_DESC_BUFFER)
    add t4, t4, a3
    lh t0, 0(t4)
    lhu t3, 2(t4)
    li t4, %lo(BIQUAD_DAMP_BUFFER)
    add t4, t4, t1
    move t5, a2
SynthChainReverbEffectScatter:
    sh t0, 0(t4)
    sh t3, 8(t4)
    addi t4, t4, 16
    addi t5, t5, -1
    bgtz t5, SynthChainReverbEffectScatter
    nop
SynthChainReverbEffectsReady:
#endif

    vbroadcast vrev_halfl, 32768, t3  # Q16.16 0.5 low half
    move s3, zero                     # processed
    move s2, a2                       # remaining

SynthChainReverbChunk:
    li s1, 16
    sub t3, s2, s1
    bgez t3, SynthChainReverbChunkSizeReady
    nop
    move s1, s2
SynthChainReverbChunkSizeReady:
    sll t3, s3, 5
    add s0, a1, t3
    li s4, %lo(SYNTH_CHUNK_BUFFER)
    sll t1, s1, 5
    jal DMAIn
    addi t0, t1, -1

    sll t3, s3, 5
    li t5, %lo(SYNTH_MIX_BUFFER)
    add t5, t5, t3
    li t6, %lo(SYNTH_CHUNK_BUFFER)
    sll t3, s3, 4
    li t7, %lo(BIQUAD_DAMP_BUFFER)
    add t7, t7, t3
    move t8, s1

SynthChainReverbLoop:
    lqv vrev_valh, 0x00,t5
    lqv vrev_vall, 0x10,t5
    lqv vrev_taph, 0x00,t6
    lqv vrev_tapl, 0x10,t6
    ldv vrev_amth.e0, 0x00,t7
    ldv vrev_amtl.e0, 0x08,t7

    # value += amount * fixed16_mul(tap, 0.5), with each product
    # truncated separately exactly like fixedpoint.h.
    biquad_mul vrev_prodh, vrev_prodl, vrev_taph, vrev_tapl, vzero, vrev_halfl
    biquad_mul vrev_prodh, vrev_prodl, vrev_prodh, vrev_prodl, vrev_amth, vrev_amtl
    vaddc vrev_vall, vrev_vall, vrev_prodl
    vadd  vrev_valh, vrev_valh, vrev_prodh
    sqv vrev_valh, 0x00,t5
    sqv vrev_vall, 0x10,t5

    addi t5, t5, 32
    addi t6, t6, 32
    addi t7, t7, 16
    addi t8, t8, -1
    bgtz t8, SynthChainReverbLoop
    nop

    add s3, s3, s1
    sub s2, s2, s1
    bgtz s2, SynthChainReverbChunk
    nop
    jr k1
    nop

    # a0 coefficient/state block, a1 compact damp plane (or zero for a dry
    # state-only pass), a2 sample count. Samples are already resident in
    # SYNTH_MIX_BUFFER and stay there.
SynthChainBiquad:
    move k1, ra
    move s5, a0

#if defined(FAKE08_AUDIO_RSP_RESIDENT)
    # Resident fills keep filter blocks in DMEM across the sequence of fused
    # chunks. The two call sites pass 24/28 in a3; use that existing selector
    # to choose the first or second resident block without growing the ABI.
    andi t0, fp, SYNTH_PACK_RESIDENT
    beqz t0, SynthChainBiquadLoadRdram
    nop
    li t4, %lo(BIQUAD_BLOCK)
    li t0, 28
    bne a3, t0, SynthChainBiquadBlockReady
    nop
    li t4, %lo(BIQUAD_BLOCK2)
SynthChainBiquadBlockReady:
    move s1, t4
    b SynthChainBiquadBlockLoaded
    nop
SynthChainBiquadLoadRdram:
#endif
    move s0, s5
    li s4, %lo(BIQUAD_BLOCK)
    jal DMAIn
    li t0, BIQUAD_BLOCK_SIZE - 1
#if defined(FAKE08_AUDIO_RSP_RESIDENT)
    move s1, s4
#endif

SynthChainBiquadBlockLoaded:

    # A null plane still advances the biquad's delay line exactly, but skips
    # the DMA and the zero-weight lerp. This is the common PICO-8 path: damp
    # effects are rare, while preserving their dormant history is required for
    # a later note that turns one on.
    beqz a1, SynthChainBiquadNoDampDma
    sll t1, a2, 4
    move s0, a1
    li s4, %lo(BIQUAD_DAMP_BUFFER)
    jal DMAIn
    addi t0, t1, -1
SynthChainBiquadNoDampDma:

#if defined(FAKE08_AUDIO_OSC_KERNEL)
    # The same compact-plane scatter serves each damp pass. A null damp plane
    # cannot coincide with a positive constant gain: sample zero activated its
    # mask and pointer before later CPU staging writes were skipped.
    beqz a1, SynthChainBiquadEffectsReady
    andi t0, fp, 0x800
    beqz t0, SynthChainBiquadEffectsReady
    srl t1, fp, 8
    andi t1, t1, 3
    sll t1, t1, 1
    li t4, %lo(OSC_DESC_BUFFER)
    add t4, t4, a3
    lh t0, 0(t4)
    lhu t3, 2(t4)
    li t4, %lo(BIQUAD_DAMP_BUFFER)
    add t4, t4, t1
    move t5, a2
SynthChainBiquadEffectScatter:
    sh t0, 0(t4)
    sh t3, 8(t4)
    addi t4, t4, 16
    addi t5, t5, -1
    bgtz t5, SynthChainBiquadEffectScatter
    nop
SynthChainBiquadEffectsReady:
#endif

#if defined(FAKE08_AUDIO_RSP_RESIDENT)
    # The effect scatter above uses t4 as scratch; restore the selected block.
    move t4, s1
#else
    li t4, %lo(BIQUAD_BLOCK)
#endif
    lqv vc1h,  0x00,t4
    lqv vc1l,  0x10,t4
    lqv vc2h,  0x20,t4
    lqv vc2l,  0x30,t4
    lqv vc3h,  0x40,t4
    lqv vc3l,  0x50,t4
    lqv vc4h,  0x60,t4
    lqv vc4l,  0x70,t4
    lqv vc5h,  0x80,t4
    lqv vc5l,  0x90,t4
    lqv vlih,  0xA0,t4
    lqv vlil,  0xB0,t4
    lqv vllih, 0xC0,t4
    lqv vllil, 0xD0,t4
    lqv vloh,  0xE0,t4
    lqv vlol,  0xF0,t4
    lqv vlloh, 0x100,t4
    lqv vllol, 0x110,t4

    li t5, %lo(SYNTH_MIX_BUFFER)
    li t6, %lo(BIQUAD_DAMP_BUFFER)
    move t8, a2

SynthChainBiquadLoop:
    lqv vinh, 0x00,t5
    beqz a1, SynthChainBiquadDampLoaded
    lqv vinl, 0x10,t5
    ldv vdh.e0, 0x00,t6
    ldv vdl.e0, 0x08,t6
SynthChainBiquadDampLoaded:

    biquad_mul vsh, vsl, vinh, vinl, vc1h, vc1l
    biquad_mul vph, vpl, vlih, vlil, vc2h, vc2l
    vaddc vsl, vsl, vpl
    vadd  vsh, vsh, vph
    biquad_mul vph, vpl, vllih, vllil, vc3h, vc3l
    vaddc vsl, vsl, vpl
    vadd  vsh, vsh, vph
    biquad_mul vph, vpl, vloh, vlol, vc4h, vc4l
    vsubc vsl, vsl, vpl
    vsub  vsh, vsh, vph
    biquad_mul vph, vpl, vlloh, vllol, vc5h, vc5l
    vsubc vsl, vsl, vpl
    vsub  vsh, vsh, vph

    vor vllih, vzero, vlih
    vor vllil, vzero, vlil
    vor vlih,  vzero, vinh
    vor vlil,  vzero, vinl
    vor vlloh, vzero, vloh
    vor vllol, vzero, vlol
    vor vloh,  vzero, vsh
    beqz a1, SynthChainBiquadStoreDry
    vor vlol,  vzero, vsl

    vsubc vpl, vsl, vinl
    vsub  vph, vsh, vinh
    biquad_mul vph, vpl, vph, vpl, vdh, vdl
    vaddc vpl, vinl, vpl
    vadd  vph, vinh, vph
    b SynthChainBiquadStore
    nop
SynthChainBiquadStoreDry:
    vor vph, vzero, vinh
    vor vpl, vzero, vinl
SynthChainBiquadStore:
    sqv vph, 0x00,t5
    sqv vpl, 0x10,t5

    addi t5, t5, 32
    addi t6, t6, 16
    addi t8, t8, -1
    bgtz t8, SynthChainBiquadLoop
    nop

#if defined(FAKE08_AUDIO_RSP_RESIDENT)
    move t4, s1
#else
    li t4, %lo(BIQUAD_BLOCK)
#endif
    sqv vlih,  0xA0,t4
    sqv vlil,  0xB0,t4
    sqv vllih, 0xC0,t4
    sqv vllil, 0xD0,t4
    sqv vloh,  0xE0,t4
    sqv vlol,  0xF0,t4
    sqv vlloh, 0x100,t4
    sqv vllol, 0x110,t4

#if defined(FAKE08_AUDIO_RSP_RESIDENT)
    andi t0, fp, SYNTH_PACK_RESIDENT
    bnez t0, SynthChainBiquadResidentDone
    nop
#endif
    addi s0, s5, BIQUAD_STATE_OFFSET
    li s4, %lo(BIQUAD_BLOCK + BIQUAD_STATE_OFFSET)
    jal DMAOut
    li t0, BIQUAD_STATE_SIZE - 1
#if defined(FAKE08_AUDIO_RSP_RESIDENT)
SynthChainBiquadResidentDone:
#endif
    jr k1
    nop

    #############################################################
    # SynthCmd_MixBlock
    #
    # The tail of the audio chain: takes four channels of Q16.16 post-filter
    # values and produces the finished stereo buffer, matching the closing
    # lines of Audio::FillAudioBufferFixed exactly:
    #
    #   v  = clamp(value, -0.99, 0.99)
    #   cs = trunc(32767 * v)                 // toward zero, not floor
    #   mix = sum of cs over four channels
    #   out = clamp(mix, -32767, 32767), duplicated into both stereo halves
    #
    # Unlike the filters, nothing here depends on the previous sample, so all
    # eight lanes go to *samples* rather than channels and the four channels
    # are folded in as four passes over the same group of eight.
    #
    # Two things need care. The clamp is a genuine 32-bit compare, done by
    # subtracting and testing the sign of the result's high half (both operands
    # are far inside 32 bits, so the subtraction cannot overflow and the sign is
    # exact). And the conversion truncates *toward zero*, which is not the >>16
    # floor the rest of this ucode gets for free from an accumulator read -- for
    # a negative value with a non-zero fraction the two differ by one, so the
    # sign and the fraction are tested separately and the correction added back.
    #
    # Per-channel hardware distortion (hwState.distort) is applied after the
    # fixed-point conversion, matching the CPU chain. The fused command enters
    # this same kernel after its reverb and filter passes.
    #
    # ARGS:
    #   a0: dst RDRAM addr -- SYNTH_MIX_SAMPLES stereo uint32 frames
    #   a1: src RDRAM addr -- 4 channels, each hi[N] (int16) then lo[N] (uint16)
    #   a2: sample count (<= SYNTH_MIX_SAMPLES, and a multiple of 8)
    #############################################################

#define vmixh   $v01
#define vmixl   $v02
#define vposh   $v03    // +0.99
#define vposl   $v04
#define vnegh   $v05    // -0.99
#define vnegl   $v06
#define vcmph   $v07    // v - bound, for the 32-bit compares
#define vcmpl   $v08
#define vscah   $v09    // 32767 * v
#define vscal   $v10
#define vfix    $v11    // toward-zero correction
#define vsamp   $v12
#define vsext   $v13    // sign extension of vsamp
#define vsumh   $v14
#define vsuml   $v15
#define vunit   $v16    // 1
#define vallf   $v17    // 0xFFFF
#define vfull   $v18    // 32767
#define vlimh   $v19    // +32767
#define vliml   $v20
#define vnlimh  $v21    // -32767
#define vnliml  $v22
#define vmf000  $v23    // 0xF000, variant A's magnitude mask
#define vmf007  $v24    // 0xF007, variant B's mask
#define vselA   $v25    // per-lane variant A enable
#define vselB   $v28    // per-lane variant B enable
#define vbits   $v26    // lane bit weights
#define vdist   $v27    // the distorted sample

    # v = min(v, bound): keep v when v - bound is negative.
.macro clamp_upper vh, vl, bh, bl
    vsubc vcmpl, \vl, \bl
    vsub  vcmph, \vh, \bh
    vlt   vacc, vcmph, vzero
    vmrg  \vh, \vh, \bh
    vmrg  \vl, \vl, \bl
.endm

    # v = max(v, bound): take the bound when v - bound is negative.
.macro clamp_lower vh, vl, bh, bl
    vsubc vcmpl, \vl, \bl
    vsub  vcmph, \vh, \bh
    vlt   vacc, vcmph, vzero
    vmrg  \vh, \bh, \vh
    vmrg  \vl, \bl, \vl
.endm

SynthCmd_MixBlock:
#if defined(FAKE08_AUDIO_OSC_KERNEL)
    # The fused command jumps to SynthMixLoaded with its samples resident.
    # Preserve the old command number as a stub without retaining its DMA-in.
    j RSPQ_Loop
    nop
#else
    andi s7, a2, 0xFF               # sample count

    move s0, a1
    li s4, %lo(SYNTH_MIX_BUFFER)
    jal DMAIn
    # 32 bytes per sample (an 8-lane hi/lo pair), not 4 channels x 4 bytes --
    # this length has to track the layout, and got left behind when the kernel
    # moved onto the biquad's sample-major form.
    li t0, (SYNTH_MIX_SAMPLES * 32) - 1
#endif

SynthMixLoaded:
    vbroadcast vposl, 64880, t3         # fixed16_from_float(0.99f)
    vor   vposh, vzero, vzero
    vbroadcast vnegl, 0x0290, t3        # low half of -64880
    vnor  vnegh, vzero, vzero
    vbroadcast vunit, 1, t3
    vnor  vallf, vzero, vzero
    vbroadcast vfull, 32767, t3
    vbroadcast vliml, 32767, t3
    vor   vlimh, vzero, vzero
    vbroadcast vnliml, 0x8001, t3       # low half of -32767
    vnor  vnlimh, vzero, vzero

    # Per-channel hardware distort (PICO-8's 0x5f42, low nibble). Turn the
    # scalar mask into a per-lane select once, outside the loop.
    li t4, %lo(SYNTH_LANE_BIT)
    lqv vbits, 0x00,t4
    srl t2, a2, 8
    andi t2, t2, 0xF
    mtc2 t2, vselA.e0
    vor  vselA, vzero, vselA.e0
    vand vselA, vselA, vbits
    srl t2, a2, 12
    andi t2, t2, 0xF
    mtc2 t2, vselB.e0
    vor  vselB, vzero, vselB.e0
    vand vselB, vselB, vbits
    vbroadcast vmf000, 0xF000, t3
    vbroadcast vmf007, 0xF007, t3

    li t5, %lo(SYNTH_MIX_BUFFER)
    li t6, %lo(MIX_OUT_BUFFER)
    move t8, s7

    # One sample per iteration, with the four channels sitting in lanes 0-3.
    #
    # That is a worse shape than eight samples per iteration, which is what
    # this stage would prefer -- nothing here depends on the previous sample.
    # It takes it anyway so that the biquad's output can be consumed directly:
    # a biquad is serial across samples, so its lanes *must* be filters, and
    # putting a transpose between the two stages would cost more than the eight
    # lanes are worth here. The mix is a small fraction of the chain; the
    # filters are not.
SynthMixLoop:
    lqv vmixh, 0x00,t5
    lqv vmixl, 0x10,t5

    clamp_upper vmixh, vmixl, vposh, vposl
    clamp_lower vmixh, vmixl, vnegh, vnegl

    # 32767 * v, read unshifted from {ACC_MD:ACC_LO} -- the constant's own low
    # half is zero, so the two-instruction form is enough.
    vmudn vacc, vmixl, vfull
    vmadh vacc, vmixh, vfull
    vsar  vscal, COP2_ACC_LO
    vsar  vscah, COP2_ACC_MD

    # Truncate toward zero: floor is in the high half already, and a negative
    # value with a non-zero fraction needs one added back.
    vlt   vacc, vscah, vzero
    vmrg  vfix, vunit, vzero
    vne   vacc, vscal, vzero
    vmrg  vfix, vfix, vzero
    vadd  vsamp, vscah, vfix

    # Hardware distort (PICO-8's 0x5f42). Both variants are bitmasks that
    # clear low precision bits; neither rescales the result back toward full
    # scale. Confirmed by recording PICO-8 0.2.7's own audio output: variant A
    # produced exactly {0, +-4096, +-8192} from a sawtooth peaking at 10752,
    # and variant B produced values of the form (top nibble | 0..7).
    #
    # A masks the *magnitude*, so it can never make a sample louder. B is a
    # plain AND and is not sign-aware, so for negatives it rounds away from
    # zero and can grow -- on the same input B reached -12288 where A stopped
    # at -8192, which is what pins the two formulas apart. A wins when both
    # bits are set, matching the reference's if/else-if.
    vsubc vscah, vzero, vsamp           # -sample, modular
    vlt   vacc, vsamp, vzero
    vmrg  vdist, vscah, vsamp           # |sample|
    vand  vdist, vdist, vmf000
    vsubc vscal, vzero, vdist
    vlt   vacc, vsamp, vzero            # re-established rather than assumed
    vmrg  vdist, vscal, vdist           # variant A
    vand  vscah, vsamp, vmf007          # variant B
    vne   vacc, vselB, vzero
    vmrg  vsamp, vscah, vsamp
    vne   vacc, vselA, vzero
    vmrg  vsamp, vdist, vsamp

    vlt   vacc, vsamp, vzero
    vmrg  vsext, vallf, vzero

    # Sum lanes 0..3 into lane 0. The vector unit has no horizontal add, but
    # the element specifiers give one in two steps: .q1 selects
    # (1,1,3,3,5,5,7,7), so lane 0 becomes ch0+ch1 and lane 2 becomes ch2+ch3;
    # .h2 then selects (2,2,2,2,...), folding lane 2 into lane 0. Lanes 4-7 can
    # hold anything -- nothing they contain ever reaches lane 0.
    vaddc vsuml, vsamp, vsamp.q1
    vadd  vsumh, vsext, vsext.q1
    vaddc vsuml, vsuml, vsuml.h2
    vadd  vsumh, vsumh, vsumh.h2

    clamp_upper vsumh, vsuml, vlimh, vliml
    clamp_lower vsumh, vsuml, vnlimh, vnliml

    # Both stereo halves carry the same sample, so it goes out twice. Lane 0
    # only -- everything above collapsed into it.
    ssv vsuml.e0, 0x00,t6
    ssv vsuml.e0, 0x02,t6

    addi t5, t5, 32
    addi t6, t6, 4
    addi t8, t8, -1
    bgtz t8, SynthMixLoop
    nop

    sll t1, s7, 2
    move s0, a0
    li s4, %lo(MIX_OUT_BUFFER)
    jal DMAOut
    addi t0, t1, -1

    j RSPQ_Loop
    nop
