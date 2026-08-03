#include <rsp_queue.inc>

    .set noreorder
    .set at

    .data

RSPQ_BeginOverlayHeader
    RSPQ_DefineCommand GraphicsCmd_FillRect, 12
    RSPQ_DefineCommand GraphicsCmd_BlitSprite, 16
RSPQ_EndOverlayHeader

RSPQ_EmptySavedState

    .bss
    # One screen row is 64 bytes.  DMA helpers may extend an unaligned
    # transfer to its surrounding 8-byte boundary, hence the extra 16 bytes.
    .balign 8
GRAPHICS_ROW_BUFFER: .ds.b 80
    .balign 8
GRAPHICS_SPRITE_ROW: .ds.b 64
    .balign 8
GRAPHICS_DEST_ROW: .ds.b 64

    .text

    #############################################################
    # GraphicsCmd_FillRect
    #
    # Fill an inclusive solid-color rectangle in PICO-8's native 4-bpp
    # framebuffer (even x in the low nibble, odd x in the high nibble).
    # Clipping, camera translation, palette mapping, and fill-pattern checks
    # stay on the CPU, so this command is deliberately small and branch-light.
    #
    # ARGS:
    #   a0: framebuffer physical address
    #   a1: x1:x2:y1:y2, one unsigned byte each
    #   a2: mapped color nibble
    #############################################################
GraphicsCmd_FillRect:
    move s7, a0                    # framebuffer base
    srl  s5, a1, 24               # x1
    srl  s6, a1, 16
    andi s6, s6, 0xff             # x2
    srl  s1, a1, 8
    andi s1, s1, 0xff             # current y
    andi s2, a1, 0xff             # final y
    andi s3, a2, 0x0f
    sll  t0, s3, 4
    or   s3, s3, t0               # repeated color byte

GraphicsFillRow:
    # RDRAM address and byte count for this row's minimal enclosing range.
    sll  t0, s1, 6
    srl  t1, s5, 1
    addu s0, s7, t0
    addu s0, s0, t1
    srl  t2, s6, 1
    subu s4, t2, t1
    addiu s4, s4, 1               # byte count, preserved across DMA helper

    li   t1, 0                    # contiguous transfer pitch
    addiu t0, s4, -1
    li   s4, %lo(GRAPHICS_ROW_BUFFER)
    jal  DMAIn
    nop

    # DMAIn adjusts s4 to the exact first requested byte. Recompute the byte
    # count into t7; the helper intentionally owns t0/t1/t2/at.
    srl  t0, s5, 1
    srl  t1, s6, 1
    subu t7, t1, t0
    addiu t7, t7, 1
    li   t6, 1
    beq  t7, t6, GraphicsFillSingleByte
    move t5, s4

    # Odd x1 starts in the high nibble, so preserve the low neighbor.
    andi t0, s5, 1
    beqz t0, GraphicsFillInteriorSetup
    nop
    lbu  t1, 0(t5)
    andi t1, t1, 0x0f
    srl  t2, s3, 4
    sll  t2, t2, 4
    or   t1, t1, t2
    sb   t1, 0(t5)
    addiu t5, t5, 1
    addiu t7, t7, -1

GraphicsFillInteriorSetup:
    # Even x2 ends in the low nibble; reserve its byte for a partial write.
    andi t8, s6, 1
    xori t8, t8, 1                # 1 when final byte is partial
    subu t7, t7, t8               # count of whole bytes
    beqz t7, GraphicsFillLast
    nop

GraphicsFillInterior:
    sb   s3, 0(t5)
    addiu t5, t5, 1
    addiu t7, t7, -1
    bgtz t7, GraphicsFillInterior
    nop

GraphicsFillLast:
    beqz t8, GraphicsFillWriteback
    nop
    lbu  t1, 0(t5)
    andi t1, t1, 0xf0
    andi t2, s3, 0x0f
    or   t1, t1, t2
    sb   t1, 0(t5)
    b    GraphicsFillWriteback
    nop

GraphicsFillSingleByte:
    lbu  t1, 0(s4)
    andi t0, s5, 1
    bnez t0, GraphicsFillSingleHigh
    andi t2, s6, 1
    bnez t2, GraphicsFillSingleFull
    andi t1, t1, 0xf0
    andi t2, s3, 0x0f
    or   t1, t1, t2
    sb   t1, 0(s4)
    b    GraphicsFillWriteback
    nop

GraphicsFillSingleHigh:
    andi t1, t1, 0x0f
    srl  t2, s3, 4
    sll  t2, t2, 4
    or   t1, t1, t2
    sb   t1, 0(s4)
    b    GraphicsFillWriteback
    nop

GraphicsFillSingleFull:
    sb   s3, 0(s4)

GraphicsFillWriteback:
    # Recreate the original unaligned RDRAM address and transfer size. DMAOut
    # uses the untouched base of the row buffer so its alignment adjustment
    # mirrors DMAIn and preserves neighboring nibbles/bytes.
    sll  t0, s1, 6
    srl  t1, s5, 1
    addu s0, s7, t0
    addu s0, s0, t1
    srl  t2, s6, 1
    subu t2, t2, t1
    addiu t2, t2, 1
    addiu t0, t2, -1
    li   t1, 0
    li   s4, %lo(GRAPHICS_ROW_BUFFER)
    jal  DMAOut
    nop

    addiu s1, s1, 1
    sltu t0, s2, s1
    beqz t0, GraphicsFillRow
    nop

    j RSPQ_Loop
    nop

    #############################################################
    # GraphicsCmd_BlitSprite
    #
    # Default PICO sprite blit: identity draw palette, color zero transparent,
    # and full read/write mask. Each source/destination row is DMA'd once;
    # scalar nibble selection is cheaper than forcing the CPU to reclaim the
    # entire 8 KiB framebuffer between queued solid spans.
    #
    # ARGS:
    #   a0: sprite-sheet physical address
    #   a1: framebuffer physical address
    #   a2: destX:destY:width:height
    #   a3: sourceX:sourceY:000000:flipX:flipY
    #############################################################
GraphicsCmd_BlitSprite:
    move s7, a0                    # source base
    move s6, a1                    # destination base
    srl  s5, a2, 24               # destination x
    srl  s3, a2, 16
    andi s3, s3, 0xff             # current destination y
    srl  s2, a2, 8
    andi s2, s2, 0xff             # width
    andi s1, a2, 0xff             # rows remaining
    srl  t8, a3, 24               # current source x
    srl  t9, a3, 16
    andi t9, t9, 0xff             # current source y
    andi t0, a3, 2
    beqz t0, GraphicsSpriteXForward
    li   t6, -1
    b    GraphicsSpriteXReady
    nop
GraphicsSpriteXForward:
    li   t6, 1
GraphicsSpriteXReady:
    andi t0, a3, 1
    beqz t0, GraphicsSpriteYForward
    li   t7, -1
    b    GraphicsSpriteRow
    nop
GraphicsSpriteYForward:
    li   t7, 1

GraphicsSpriteRow:
    sll  t0, t9, 6
    addu s0, s7, t0
    li   s4, %lo(GRAPHICS_SPRITE_ROW)
    li   t0, DMA_SIZE(64, 1)
    li   t1, 0
    jal  DMAIn
    nop

    sll  t0, s3, 6
    addu s0, s6, t0
    li   s4, %lo(GRAPHICS_DEST_ROW)
    li   t0, DMA_SIZE(64, 1)
    li   t1, 0
    jal  DMAIn
    nop

    move t5, t8                    # source x for this pixel
    move t4, s5                    # destination x for this pixel
    move t3, s2                    # pixels remaining

GraphicsSpritePixel:
    srl  t0, t5, 1
    addiu t0, t0, %lo(GRAPHICS_SPRITE_ROW)
    lbu  t1, 0(t0)
    andi t2, t5, 1
    beqz t2, GraphicsSpriteSourceLow
    nop
    srl  t1, t1, 4
GraphicsSpriteSourceLow:
    andi t1, t1, 0x0f
    beqz t1, GraphicsSpriteNext
    nop

    srl  t0, t4, 1
    addiu t0, t0, %lo(GRAPHICS_DEST_ROW)
    lbu  t2, 0(t0)
    andi v0, t4, 1
    beqz v0, GraphicsSpriteDestLow
    nop
    andi t2, t2, 0x0f
    sll  t1, t1, 4
    or   t2, t2, t1
    b    GraphicsSpriteStore
    nop
GraphicsSpriteDestLow:
    andi t2, t2, 0xf0
    or   t2, t2, t1
GraphicsSpriteStore:
    sb   t2, 0(t0)

GraphicsSpriteNext:
    addu t5, t5, t6
    addiu t4, t4, 1
    addiu t3, t3, -1
    bgtz t3, GraphicsSpritePixel
    nop

    sll  t0, s3, 6
    addu s0, s6, t0
    li   s4, %lo(GRAPHICS_DEST_ROW)
    li   t0, DMA_SIZE(64, 1)
    li   t1, 0
    jal  DMAOut
    nop

    addu t9, t9, t7
    addiu s3, s3, 1
    addiu s1, s1, -1
    bgtz s1, GraphicsSpriteRow
    nop

    j RSPQ_Loop
    nop
