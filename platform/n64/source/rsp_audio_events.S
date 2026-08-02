#include <rsp_queue.inc>

    .set noreorder
    .set at

    .data

RSPQ_BeginOverlayHeader
    RSPQ_DefineCommand AudioEventCmd_RenderFill, 4
RSPQ_EndOverlayHeader

RSPQ_EmptySavedState

    .align 4
AUDIO_EVENT_LANE_INDEX: .half 0, 1, 2, 3, 4, 5, 6, 7

#define AUDIO_EVENT_MAX_SAMPLES 32
#define AUDIO_EVENT_STAGE_BYTES (AUDIO_EVENT_MAX_SAMPLES * 16)
#define AUDIO_EVENT_CHUNK_BYTES 80

#define SYNTH_INST_SAW          2
#define SYNTH_INST_SQUARE       3
#define SYNTH_INST_PULSE        4
#define SYNTH_FILTER_BUZZ       0x4

    .bss
    .align 4
AUDIO_EVENT_FILL:  .ds.b 16
AUDIO_EVENT_CHUNK: .ds.b AUDIO_EVENT_CHUNK_BYTES
AUDIO_EVENT_STAGE: .ds.b AUDIO_EVENT_STAGE_BYTES

    .text

    # Splat a 16-bit immediate across all vector lanes.
.macro event_vbroadcast vreg, imm, tmp
    li \tmp, \imm
    mtc2 \tmp, \vreg\().e0
    vor \vreg, vzero, \vreg\().e0
.endm

    #############################################################
    # AudioEventCmd_RenderFill
    #
    # The CPU has already resolved note/control boundaries and authored an
    # exact fallback value plane. This command walks the complete fill once,
    # replacing every eligible steady built-in lane. The completed compact
    # four-channel plane stays in RDRAM for rsp_synth's fused tail; switching
    # overlays once per fill is the point of this ABI.
    #
    # Fill descriptor (16 bytes):
    #   +00 compact value/fallback plane
    #   +04 chunk descriptor array
    #   +08 chunk count
    #   +12 frame count (diagnostic/reserved for later event kinds)
    #
    # Chunk descriptor (80 bytes):
    #   +00 four 16-byte oscillator lane descriptors
    #   +64 sample count
    #############################################################
AudioEventCmd_RenderFill:
    move s0, a0
    li s4, %lo(AUDIO_EVENT_FILL)
    jal DMAIn
    li t0, 16 - 1

    li t4, %lo(AUDIO_EVENT_FILL)
    lw fp, 0(t4)                    # current compact stage RDRAM address
    lw s1, 4(t4)                    # current chunk descriptor address
    lw s2, 8(t4)                    # chunks remaining

AudioEventChunkLoop:
    beqz s2, RSPQ_Loop
    nop

    move s0, s1
    li s4, %lo(AUDIO_EVENT_CHUNK)
    jal DMAIn
    li t0, AUDIO_EVENT_CHUNK_BYTES - 1

    li t4, %lo(AUDIO_EVENT_CHUNK)
    lw s3, 64(t4)

    # Start from the CPU oracle. Candidate lanes contain zero placeholders;
    # unsupported lanes and boundary suffixes already contain final values.
    move s0, fp
    li s4, %lo(AUDIO_EVENT_STAGE)
    sll t0, s3, 4
    jal DMAIn
    addi t0, t0, -1

    move s5, zero                   # channel
AudioEventLaneLoop:
    sll t0, s5, 4
    li a0, %lo(AUDIO_EVENT_CHUNK)
    add a0, a0, t0
    lbu a2, 14(a0)                  # eligible prefix length
    beqz a2, AudioEventNextLane
    nop

    # All live Phase-1 spans cover their complete control-rate chunk. Keeping
    # the count in the descriptor makes shorter event kinds ABI-compatible;
    # their masked final vector is a later implementation step.
    bne a2, s3, AudioEventNextLane
    nop

    li a1, %lo(AUDIO_EVENT_STAGE)
    sll t0, s5, 1
    add a1, a1, t0                 # channel's hi element in sample zero
    lw t0, 0(a0)
    srl a3, t0, 16
    jal AudioEventTimeVoice
    andi a3, a3, 1                 # SAW-buzz two-cycle phase bit

AudioEventNextLane:
    addi s5, s5, 1
    slti t0, s5, 4
    bnez t0, AudioEventLaneLoop
    nop

    move s0, fp
    li s4, %lo(AUDIO_EVENT_STAGE)
    sll t0, s3, 4
    jal DMAOut
    addi t0, t0, -1

    sll t0, s3, 4
    add fp, fp, t0
    addi s1, s1, AUDIO_EVENT_CHUNK_BYTES
    addi s2, s2, -1
    j AudioEventChunkLoop
    nop

    #############################################################
    # Eight time lanes render one channel, then scatter into the compact
    # {hi[4],lo[4]} sample records consumed by rsp_synth. The math is the
    # bit-exact SAW/SQUARE/PULSE body proven by rsp_synth's oscillator oracle;
    # this overlay changes only scheduling and destination layout.
    #############################################################
#define e_idx    $v01
#define e_off    $v02
#define e_step   $v03
#define e_phase  $v04
#define e_frac   $v06
#define e_lo     $v11
#define e_hi     $v12
#define e_bias   $v14
#define e_neghi  $v17
#define e_acc    $v29

AudioEventTimeVoice:
    li t4, %lo(AUDIO_EVENT_LANE_INDEX)
    lqv e_idx, 0x00,t4
    lhu t0, 6(a0)
    mtc2 t0, e_step.e0
    vor e_step, vzero, e_step.e0
    vmudn e_acc, e_step, e_idx
    vsar e_off, COP2_ACC_LO
    sll t0, t0, 3
    mtc2 t0, e_step.e0
    vor e_step, vzero, e_step.e0
    lhu t0, 2(a0)
    mtc2 t0, e_phase.e0
    vor e_phase, vzero, e_phase.e0

    # Full Q16.16 gain, broadcast once per voice.
    lh t0, 8(a0)
    mtc2 t0, $v27.e0
    vor $v27, vzero, $v27.e0
    lhu t0, 10(a0)
    mtc2 t0, $v28.e0
    vor $v28, vzero, $v28.e0

    lbu t7, 12(a0)
    lbu t9, 13(a0)
    andi t9, t9, SYNTH_FILTER_BUZZ
    addi t8, a2, 7
    srl t8, t8, 3

    vnor e_neghi, vzero, vzero
    event_vbroadcast $v18, 42795, t0 # 0.653
    event_vbroadcast $v19, 54394, t0 # 0.83
    event_vbroadcast $v20, 5570, t0  # 0.085
    vxor $v10, vzero, K32768         # exact 0.5 endpoint
    sll t0, a3, 15
    mtc2 t0, $v09.e0
    vor $v09, vzero, $v09.e0
    vaddc $v15, vzero, K16384        # +0.25 low
    vsubc $v16, vzero, K16384        # -0.25 low

    li t0, 20709                     # PULSE plain: 0.316
    li t2, SYNTH_INST_SQUARE
    bne t7, t2, AudioEventThresholdBuzz
    nop
    li t0, 32768                     # SQUARE plain: 0.5
AudioEventThresholdBuzz:
    beqz t9, AudioEventThresholdReady
    nop
    li t0, 16711                     # PULSE buzz: 0.255
    bne t7, t2, AudioEventThresholdReady
    nop
    li t0, 26214                     # SQUARE buzz: 0.4
AudioEventThresholdReady:
    xori t0, t0, 0x8000
    mtc2 t0, $v21.e0
    vor $v21, vzero, $v21.e0

AudioEventTimeLoop:
    vaddc e_frac, e_phase, e_off
    li t0, SYNTH_INST_PULSE
    beq t7, t0, AudioEventTimeRect
    nop
    li t0, SYNTH_INST_SQUARE
    beq t7, t0, AudioEventTimeRect
    nop

    # SAW: signed frac(phi) * 0.653.
    vge e_acc, e_frac, vzero
    vmrg $v22, vzero, e_neghi
    vmudl e_acc, e_frac, $v18
    vmadm e_acc, $v22, $v18
    vsar e_lo, COP2_ACC_LO
    vsar e_hi, COP2_ACC_MD
    beqz t9, AudioEventTimeGain
    nop

    # Buzz SAW's cut interval depends on bit 16 of phase. CPU span admission
    # rejects any chunk crossing that bit, so one descriptor bit is exact.
    vmudl e_acc, e_frac, $v19
    vmadm e_acc, $v22, $v19
    vsar $v23, COP2_ACC_LO
    vsar $v24, COP2_ACC_MD
    vor $v07, vzero, $v24
    vor $v08, vzero, $v23
    vsubc $v25, $v23, $v20
    vsub $v31, $v24, vzero
    vxor e_bias, e_frac, $v09
    vlt e_acc, e_bias, vzero
    vmrg $v24, $v31, $v24
    vmrg $v23, $v25, $v23
    vaddc $v25, vzero, vzero
    veq e_acc, e_frac, $v10
    vmrg $v24, $v07, $v24
    vmrg $v23, $v08, $v23
    vmudl e_acc, $v23, $v18
    vmadm e_acc, $v24, $v18
    vsar e_lo, COP2_ACC_LO
    vsar e_hi, COP2_ACC_MD
    j AudioEventTimeGain
    nop

AudioEventTimeRect:
    vxor e_bias, e_frac, K32768
    vlt e_acc, e_bias, $v21
    vmrg e_hi, vzero, e_neghi
    vmrg e_lo, $v15, $v16

AudioEventTimeGain:
    vmudl e_acc, e_lo, $v28
    vmadm e_acc, e_hi, $v28
    vmadn e_acc, e_lo, $v27
    vmadh e_acc, e_hi, $v27
    vsar e_lo, COP2_ACC_LO
    vsar e_hi, COP2_ACC_MD

    # Compact sample records are 16 bytes: hi[4] then lo[4]. Adjust the base
    # after four samples so every SSV immediate remains in its short range.
    ssv e_hi.e0, 0x00,a1
    ssv e_lo.e0, 0x08,a1
    ssv e_hi.e1, 0x10,a1
    ssv e_lo.e1, 0x18,a1
    ssv e_hi.e2, 0x20,a1
    ssv e_lo.e2, 0x28,a1
    ssv e_hi.e3, 0x30,a1
    ssv e_lo.e3, 0x38,a1
    addi a1, a1, 64
    ssv e_hi.e4, 0x00,a1
    ssv e_lo.e4, 0x08,a1
    ssv e_hi.e5, 0x10,a1
    ssv e_lo.e5, 0x18,a1
    ssv e_hi.e6, 0x20,a1
    ssv e_lo.e6, 0x28,a1
    ssv e_hi.e7, 0x30,a1
    ssv e_lo.e7, 0x38,a1

    addi a1, a1, 64
    vaddc e_phase, e_phase, e_step
    addi t8, t8, -1
    bgtz t8, AudioEventTimeLoop
    nop
    jr ra
    nop
