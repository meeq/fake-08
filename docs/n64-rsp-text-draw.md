# RSP-owned text and draw commands

Status: opt-in prototype, 2026-08-03

## Why this is the next graphics lever

The current N64 graphics experiments show that recording individual low-level
pixel/span operations is not profitable. The CPU queue adds bookkeeping and a
second raster pass, and regresses shape-heavy carts. The LD45 replay gives a
more promising target: `print` is about 31% of measured Lua time in the exact
slow interval, roughly two calls per frame at 19k VR4300 cycles per call.

The useful unit is therefore a high-level text run (or a complete draw phase),
not one command per glyph or pixel. The RSP should own the framebuffer for the
run, DMA each covered row once, render several glyphs into that row in DMEM,
and DMA the row back once. This removes the VR4300 glyph loop and avoids a
CPU/RSP ownership transition between every glyph.

This is an optimization of the canonical packed PICO-8 framebuffer. It must
not introduce a second framebuffer or make `pget`, `peek`/`poke`, aliases, or
overlapping source/destination operations observe stale pixels.

## M0 census result

The observer is now implemented behind `GFX_CMD_CENSUS` and adds no work to
shipping builds. In the LD45 direct-boot replay, after the startup blocks, each
60-frame census window contained 60 ordinary text calls and 990 glyph bytes
(16.5 glyphs/frame), all eligible for the first transparent-font subset. The
same windows contained no control bytes and about 1.0--1.1 million VR4300
cycles of measured `printSpan` work. This is sufficient workload to justify an
M1 command, but the census must still run across the catalog before enabling
it by default; text-heavy startup/menu frames are not the whole workload.

## M1 implementation

`GFX_RSP_CMDS=1 GFX_RSP_TEXT=1` now enables a bounded `TextRun` overlay command.
It stages up to 64 ordinary P8SCII bytes in one of eight write-back-safe RDRAM
slots, keeps the default 2 KiB font atlas resident, and renders five glyph rows
per covered framebuffer row in DMEM. The command is deliberately opt-in: the
shipping build and all unsupported print modes remain on the CPU path.

The implementation builds cleanly and the host suite remains green (106 test
cases, 29,187 assertions). Ares startup/replay smoke runs did not report an
RSP assertion, but the framebuffer differential gate below is still required
before treating the command as correctness-proven or default-ready.

For hardware/emulator validation, `GFX_RSP_TEXT_TEST=1` adds a startup oracle:
it renders patterned packed framebuffers through both the CPU reference and
the RSP command, then compares after an explicit sync. It is diagnostic-only
and is never enabled by the normal build.

## Command shape

The existing `rsp_graphics` overlay already has ordered `FillRect` and
`BlitSprite` commands. Add a third command for the first narrow text subset:

```text
GraphicsCmd_TextRun {
    framebuffer physical address
    font-atlas physical address
    text/staging physical address
    x, y, byte length
    mapped foreground/background nibbles
    clip rectangle
    mode bits (currently transparent, ordinary 4x5 font only)
}
```

The command is submitted once for a contiguous P8SCII run. The source text is
copied into a per-frame RDRAM staging slab before submission; the RSP must not
retain a pointer to a collectible Lua string. The default 256-glyph, 8-row
font is copied once into a 2 KiB aligned RDRAM atlas at graphics init. Custom
fonts, control sequences, wide/tall/stripey/solid-background modes, and runs
that contain unsupported bytes fall back to the existing CPU renderer.

The first RSP kernel should:

1. DMA the destination rows covering the run into a DMEM row buffer.
2. Read the text bytes and font rows from RDRAM.
3. Expand each glyph into the packed low/high nibbles, preserving transparent
   pixels and clipping at both glyph and run boundaries.
4. DMA each modified row back once, then return to the ordered RSPQ loop.

Rendering a whole row rather than a glyph at a time is important. A glyph-level
command would preserve the current ownership churn and spend more RSPQ
header/DMA overhead than it saves.

## CPU contract and barriers

The CPU remains responsible for all PICO-8 observable state:

- Resolve camera, clip, draw palette, framebuffer mapping, cursor advancement,
  wrapping, and scroll behavior before enqueueing the run.
- Write back the text staging slab and font atlas before the RSP reads them.
- Preserve command order relative to fills and sprites in the same RSPQ stream.
- Synchronize before any CPU read or write of the framebuffer: `pget`, screen
  `peek`/`poke`, `sget`/`sset` aliases, CPU blitters, cart reloads, and VI
  presentation. The existing `n64_graphics_rsp_sync_for_cpu()` is the single
  ownership barrier.
- If a print call would scroll the framebuffer, synchronize first and perform
  the memmove on the CPU; queue only the post-scroll run.

This preserves the important PICO-8 rule that a later observation sees all
earlier drawing, while allowing a draw-only section to overlap the CPU's next
Lua work. A command is never emitted for a call whose semantics require an
immediate CPU pixel result.

## Cache and RSP resource constraints

The text atlas and staging slab live in RDRAM, not DMEM. DMEM should hold only
one or two 64-byte destination rows plus a small source/glyph scratch area.
The overlay must fit beside the existing sprite/fill kernel in the 4 KiB RSP
IMEM budget; cold validation and fallback code stays on the VR4300. Text
commands are bounded (for example, 64 P8SCII bytes per command) so a malformed
cart cannot monopolize the RSP queue or starve the high-priority audio overlay.

The RSP path should be enabled only for the ordinary framebuffer mapping and
identity/default palette in its first version. Mapping or palette changes are
already cheap CPU fallbacks and are preferable to adding more branches to the
RSP inner loop. Later variants can carry a 16-byte palette map pointer if the
catalog shows enough mapped text to justify it.

## Measurement and correctness gates

### M0: census

Add counters for text bytes, runs, covered rows, CPU glyph cycles, RSP DMA
bytes, and ownership barriers. Run the catalog and the exact LD45 interval
without changing behavior.

### M1: transparent ordinary text

The opt-in command is implemented. Differential-test every glyph at both x
parities, all clip edges, all 16 foreground colors, transparent pixels, and
framebuffer aliases. Compare the packed framebuffer after an explicit RSP sync
against the CPU renderer before enabling it for shipping.

### M2: real strings and barriers

Cover static and dynamically allocated strings, cursor advancement, repeated
calls, command-queue overflow, and a `pget` immediately after `print`. Any
unsupported control byte must take the CPU path without changing ordering.

### M3: shipping decision

Require at least 0.5 ms lower effective LD45 frame time in the corrected
6500--6800 replay window, no audio underruns or increased RSP wait, and no
catalog cart regressing above 1%. If it only helps text-heavy carts but is
neutral elsewhere, retain it as an opt-in graphics mode rather than making it
the default.

## Larger draw-phase fusion

Once text is correct, a cart-specific AOT/draw sidecar can emit one ordered
draw packet containing text runs and default sprites from `_draw`. That is the
only version likely to remove both Lua API crossings and repeated CPU/RSP
ownership checks. It must be guarded by the cart/prototype fingerprints and
the same framebuffer barriers; it cannot be a generic “ignore the framebuffer
until vblank” mode.
