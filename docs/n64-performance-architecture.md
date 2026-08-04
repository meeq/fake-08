# N64 performance architecture: the next large levers

Status: design note, 2026-08-03

This document records the architectural performance ideas that remain after
the audio pipeline, Lua fast paths, and immediate-mode rasterizers have taken
most of the inexpensive wins. It then scopes the recommended next experiment:
a deferred PICO-8 graphics command stream.

The percentage ranges below are hypotheses, not forecasts. A change only earns
its way into the shipping build through layout-matched A/B measurements over
the catalog and byte-exact correctness checks.

## Stage 1 result: CPU deferral rejected

The first CPU-only implementation was completed and measured on 2026-08-03.
It captures solid `cls`, `pset`, horizontal/vertical/diagonal lines, and filled
rectangles in a fixed 2 KiB queue, uses ordered observation barriers, and
replays directly into the packed PICO-8 framebuffer. Shapes flow through the
existing rasterizers and therefore decompose into the same low-level records.
Randomized host differential tests are byte-exact, and an LD45 direct-boot ROM
passes the ares boot/framebuffer oracle.

The layout-matched catalog A/B rejected this policy:

| Cart | Deferred Step | Deferred frame | Delivered FPS |
| --- | ---: | ---: | ---: |
| Bunny Survivor | +6.4% | +6.3% | -6.0% |
| Dice Sector | -0.4% | -0.3% | -0.4% |
| Gravitron | +1.5% | +1.4% | -1.5% |
| PWR | +2.2% | +1.9% | -1.9% |

Positive time deltas are regressions. The experiment demonstrated that a
second CPU pass over already-cheap primitives does not buy enough phase or
I-cache locality to repay recording and replay. Bunny is the clearest failure:
shape decomposition turns one API operation into many 10-byte pixel/span
records, while even carts with chunkier fills generally regress. The queue is
therefore opt-in and is not a shipping optimization.

The next graphics scope is documented in `docs/n64-rsp-text-draw.md`. It moves
the submission unit up to a whole transparent text run: the RSP renders all
glyphs into a destination row buffer and performs one DMA writeback per row.
The design keeps the canonical framebuffer and existing CPU observation
barriers; it does not revive the rejected per-pixel CPU queue.

This changes the gate below. Another CPU queue should only be attempted if its
submission unit removes substantial existing work, such as a high-level glyph,
sprite batch, or typed Lua loop. The preferred next prototype is a typed batch
that removes Lua dispatch and API crossings, or a single coarse RSP submission
that removes CPU raster work. Merely compacting these low-level records is
unlikely to reverse the measured result.

## Coarse sprite trace result: phase separation works, trigger coverage does not

A guarded trace prototype now recognizes a terminal numeric Lua loop whose only
API calls are exact `spr(n,x,y)` calls. It records at most 32 compact six-byte
items at a time and replays them in order through the existing byte blitter
before returning to the interpreter. Dynamic function identity, argument type,
and signed-16-bit range guards bail out to the interpreter at the current call;
earlier calls have already been replayed in order. The mode-off control differs
only in one initialized byte.

Three implementations isolated the useful part of the idea:

- Staging calls and replaying through a new hand-written batch blitter regressed
  Lua step by 3.6% in the first matched sample.
- Applying each specialized sprite immediately regressed step by 13.7% and
  added roughly 1,900 cache misses per step. It made the trace and the large
  blitter evict each other on every sprite.
- Staging calls and replaying through the mature blitter won. Across four Lua
  layout pads, median step fell from 6.290 ms to 5.426 ms (-13.7%), total frame
  work fell 9.7%, and delivered FPS improved 6.1% in the synthetic ceiling
  cart. This is an I-cache phase-separation win, not a faster rasterizer.

Host differential tests cover clipping, camera, palette changes, mapped
framebuffers, invalid sprite numbers, and queue-sized runs byte-for-byte. The
N64 synthetic cart compiled the eight-op trace and produced the expected
framebuffer.

The current trigger is nevertheless too narrow for shipping: LD45, Lootslime,
Bubblegum Spin, Top Speed, and Vacay Volley compiled no coarse sprite trace in
their unattended startup samples. Their real sprite loops commonly use generic
`all()` iteration, conditionals, or extended `spr` forms. The mechanism remains
opt-in research code. To test broader coverage, the next prototype moved the
same small ordered queue to the `spr` API boundary, with frame, framebuffer-read,
sprite-source-write, mapping, camera/clip, and palette barriers. That broadened
coverage to ordinary interpreter and generic-loop traffic without growing the
trace compiler into a general JIT.

That API-boundary prototype was also implemented and rejected. It reuses the
central framebuffer/source/state barriers, defers only default `spr(n,x,y)`,
and falls back in order for extended or out-of-range calls. The first generic
10-byte command form regressed every meaningful sample (up to +4.8% frame time
in Vacay Volley). Replacing it with a dedicated 32-entry, six-byte queue and a
straight replay loop removed most of the loss, but still did not produce a real
win:

| Cart | Compact API queue Step | Compact API queue frame |
| --- | ---: | ---: |
| Bubblegum Spin | +0.5% | +0.5% |
| LD45 | -0.1% | -0.0% |
| Lootslime | -0.0% | +0.0% |
| Top Speed | +0.0% | +0.0% |
| Vacay Volley | +1.2% | +0.7% |

The broad queue therefore remains opt-in research code too. The combined
result gives a sharper gate for the next attempt: phase separation is valuable
when a producer can prove a long run before submitting it, but speculative
per-call deferral does not amortize its bookkeeping on real carts. A future
coarse command should be produced by a high-level operation (`map`, glyph run),
a generic-loop trace that already knows its body, or an RSP batch large enough
to remove raster work—not by every isolated graphics API call.

The first high-level follow-up batched the visible sprites inside `map()` in
32-entry runs, keeping map/flag reads and sprite replay in separate phases. It
was byte-exact, including the screen-as-map fallback, but a layout-matched
five-cart sample was again neutral: LD45 +0.1%, Lootslime -0.1%, Bubblegum
+0.1%, Top Speed flat, and Vacay Volley +0.8% in Lua-step time (positive is
slower). The mature blitter is already hot inside `map`; eliminating its
per-tile setup is a better target than replaying the same calls later.

That replacement succeeded. The shipping `map()` path now recognizes aligned,
fully visible 8x8 tiles with the ordinary framebuffer/sprite mappings, full
color mask, and default palette. It resolves those guards and both buffer
pointers once per map call, then uses a fixed packed tile kernel. Opaque rows
become one aligned 32-bit copy; rows containing transparent nibbles retain the
canonical byte merge. At that stage, clipped edges, odd phases, mapped memory,
custom palettes/masks, RSP ownership, deferred sprites, and census builds stay
on the general renderer.

Across four link-layout pads, Bubblegum improved 1.6% in step, 1.9% in frame
work, and 1.5% in delivered FPS. Vacay Volley improved 9.3% in step, 2.8% in
frame work, and 2.8% in FPS. Top Speed was exactly neutral. A broader nine-cart
single-pad check was neutral on the seven carts without meaningful eligible
map work and reproduced Bubblegum's gain; no cart regressed materially. The
full host suite, including explicit fast/general differential coverage, remains
byte exact.

The same producer then hoisted map geometry/source bounds and replaced each
visible `mget()`/`fget()` call pair with one ordered streaming read. This is
not a snapshot: every byte is still fetched immediately before its tile is
drawn, so screen-as-map and sprite/map alias behavior remains intact. Across
four pads it improved Bubblegum step/frame by 0.9%/1.0%, Vacay by 0.9%/0.6%,
and Lootslime by 0.5%/0.4%, with no loss in delivered FPS. This smaller win is
also a shipping default with a layout-matched off switch retained.

Finally, the tile kernel was extended beyond 8-pixel-aligned maps. Even packed
phases use the same four-byte row path (with compiler-generated unaligned
accesses where necessary); odd phases merge the eight source pixels into five
destination bytes while owning only the outer boundary nibbles. Four-pad data
found the intended smooth-scrolling workload: Just One Boss improved 16.2% in
step, 7.6% in total frame work, and 6.3% in delivered FPS. Vacay gained another
0.8%/0.4% in step/frame, while Dice Sector was neutral in step and modestly
positive in frame/FPS. The remaining eight carts in the broad single-pad check
were neutral. Differential tests exercise all seven nonzero horizontal phases.

## Guarded whole-function paths: handler-call tracing rejected

The LD45 replay showed that numeric loop traces were aimed at the wrong Lua
shape. In its 6500-6800 slow interval, only about 1% of bytecodes belong to a
taken backward edge. The native `foreach` implementation repeatedly invokes
Lua callbacks instead: `updatesaw` accounts for 36% of VM opcodes, `drawsaw`
26%, `ease` 12%, and collision work 10%. `GETTABLE` alone is 34% of executed
bytecodes. Optimizing `FORLOOP` cannot cover that workload regardless of how
good its generated code becomes.

The opt-in `LUA_TRACE_FUNCTIONS=1` prototype records one actual path
from a hot function entry. Comparisons and tests guard their recorded arm and
side-exit at the original bytecode; unsupported calls end the prefix. Existing
numeric array slots and short-string hash nodes are addressed directly behind
type, bounds, key-identity, and non-nil guards. Hash code reloads `Table::node`
on every execution, so a resize safely exits instead of retaining a stale
pointer. Existing numeric writes need no GC barrier; every other mutation uses
the interpreter. A private `OP_EXTRAARG` at bytecode zero enters the native
path and is restored on cart reset or a first-operation shape failure.

This is deliberately an alternative to the legacy numeric-loop observer, not
a second tier layered on top. Both compete for the same 16 KiB direct-mapped
VR4300 I-cache, and LD45's exact profile gives the loop tier almost no dynamic
coverage. Generated code has a separate 16 KiB arena; cold recording and
compilation helpers remain outside the interpreter's reserved hot window.

The first admission rule—32 calls over the life of a prototype—was wrong.
Once-per-frame helpers eventually became “hot” merely by getting old. In a
single-pad five-cart A/B this compiled short paths that regressed Lua time by
1.1% in Bubblegum Spin, 1.6% in Just One Boss, and 2.0% in Vacay Volley. The
correct signal is call density: the VM now admits a function only after 32
calls within an eight-frame window, using one frame epoch update rather than a
timer read at every entry.

With that gate, the same five-cart check became neutral (all Lua-step deltas
between -0.0% and +0.2%), but the apparent LD45 result exposed two measurement
bugs. First, a cleanup between control and candidate removed retained legacy
trace state and changed the D-cache color of Lua profiler storage. Comparing
across that source change made 3.871 ms appear to become roughly 2.14 ms.
Second, generated paths bypass `luaprof_op`, so PROFILE=4 charged one global
counter update per bytecode only to the interpreter arm. Such a build is valid
for discovering hot bytecode, not timing code that removes dispatch.

The replay oracle now has a timing-only mode: `PROFILE_F`/`PROFILE_N` can be
used without `PROFILE`, retaining only two COP0 reads around each measured
frame region. Live traces are execution-disabled automatically in Lua-profile
builds so opcode and C-call reports cannot silently under-count. With that
correction, the exact LD45 slow window measured 2.079 ms Lua / 13.132 ms frame
for the execution-disabled control and 2.078 ms / 13.104 ms live. The linear
function tier is neutral.

The failure is structural rather than a missing arithmetic micro-optimization.
LD45's compiled saw callbacks repeatedly side-exit at bytecode offset +4 on an
early `EQ` or `LT`. The tier therefore removes only four dispatches before
paying sentinel dispatch, native-state setup, generated prologue/epilogue, and
the return to the interpreter. A longer recorded tail exists but is usually
unreachable through the first path guard in the scene that matters.

The next prototype attached one level of rate-gated side traces at those exact
exits. A side path patches the original comparison PC with its own sentinel,
so the entry trace can return to normal dispatch and immediately enter the
alternate continuation without changing Lua frame state. LD45 exercised the
intended design: the saw callbacks compiled alternate paths at +4 (11 and 17
operations), and the full replay reached the 6500-6800 oracle interval with
zero input drift in that interval.

It still did not win. The identical-layout execution-off control measured
12.900 ms/frame and 2.061 ms in Lua; live entry plus side traces measured
12.911 ms/frame and 2.063 ms in Lua. Both deltas are a 0.1% regression and
well inside run noise. Covering the alternate arm did not repay two sentinel
dispatches, two native entries/returns, and handler calls for the operations
that were not emitted inline.

The prototype remains opt-in research and is not a shipping default. This
closes the handler-call trace family, not the whole-function compilation idea.
A credible next compiler must be a real small CFG baseline tier: emit native
branches for both hot arms, keep numeric values in registers across blocks,
and call the interpreter only on a true type/shape side exit. Adding more
handlers, sentinels, or linear paths cannot create that missing amortization.
Acceptance still requires timing-only replay A/Bs, multi-pad catalog coverage,
and exact interpreter profiling in separate execution-disabled builds.

## What the recent work taught us

The N64 port is not at a universal performance floor, but it is at the floor
for small, isolated substitutions in several already-optimized loops.

- Coarse specialization still pays. Packed solid and patterned `rectfill`
  reduced Gravitron's Lua time by about 18% in the matched test and improved
  Just One Boss by about 4%. The latest group of graphics/API changes moved the
  nine-cart broad-sweep median Lua time by about 2.5%.
- Small broad wins remain. Direct safe-RAM `poke`, direct `table.unpack`, and a
  direct diagonal-line path each saved low single-digit or sub-percent time on
  affected carts.
- Dispatch reduction by itself does not pay reliably. The tested
  `GETTABUP+GETTABLE` superinstruction enlarged the interpreter by roughly 380
  bytes and was neutral at the catalog level. On a direct-mapped cache, code
  footprint and placement can erase the saved branch.
- RSP acceleration works when it removes a coherent span of CPU work. The
  event-driven audio design is useful because it batches state and sample work;
  fine-grained per-operation offload pays command, DMA, synchronization, and
  cache-ownership costs too often.
- Moving time between profiler buckets is not a win. Deferred rendering will
  move work out of the Lua `Step` bucket. The only primary metric is equivalent
  replay/catalog frame time; submit time, execute time, and barriers are
  diagnostics.
- PICO-8 RAM is an API. Screen bytes, sprite bytes, draw state, mappings, and
  palettes can all be observed or changed through memory functions. Any
  deferred architecture that treats the framebuffer as an opaque host surface
  will eventually draw the wrong image.

The hardware rewards compact, sequential work. The VR4300 has a small,
direct-mapped data cache and a small instruction cache relative to the combined
Lua VM, PICO APIs, audio control code, and rasterizers. RDRAM and cache misses
are expensive. The RSP has only 4 KiB each of IMEM and DMEM, is not cache
coherent with the CPU, and is already shared with audio. These constraints
favor phase separation, fixed-size records, streaming access, and chunky DMA;
they punish large helper graphs and one RSP command per PICO primitive.

## Remaining architectural options

These ideas are ordered by expected value divided by implementation risk.

| Idea | Mechanism | Plausible upside | Main risk |
| --- | --- | ---: | --- |
| Deferred graphics command stream | Make hot graphics APIs append compact records, then rasterize them in an ordered, cache-hot pass | 5-20% on draw-call-heavy carts | Barriers and source/destination aliasing can destroy coverage |
| Typed intrinsic blocks | Fuse guarded Lua bytecode plus a PICO API call into one typed native operation, such as numeric `line` submission | 5-15% | Guard/side-exit complexity and I-cache growth |
| Whole-function baseline Lua-to-MIPS compiler | Keep numeric values and loop state in registers, call slow helpers only on side exits | 15-40% on Lua-bound carts | Large compiler and correctness project |
| Versioned object shapes | Give stable entity tables hidden-class-like field slots and guard a shape version | 10-25% on object-heavy carts | PICO-8 tables remain fully dynamic |
| Guarded global localization | Cache stable globals/PICO APIs per prototype behind an environment generation | 3-10% | Runtime redefinition must invalidate precisely |
| Cache-colored Lua arenas | Separate and sweep stack, array, hash, string, closure, and graphics-buffer address colors | 5-15% in conflict-heavy phases | Gains are layout-sensitive and allocator changes are invasive |
| Cart-specific native sidecars | Compile hot direct-boot cart functions offline to MIPS with Lua fallback | Potentially the largest | Not a general emulator optimization; tooling and compatibility burden |

The first two ideas reinforce each other. A compact graphics submission ABI is
a much better target for a typed Lua intrinsic than the current deep immediate
rasterizer call graph. The command stream should therefore come first.

## Deferred graphics command stream

### Goal

Replace repeated transitions from Lua/API code into scattered rasterizer code
with two short phases:

```text
Lua / PICO API                    Ordered renderer              Presentation
---------------------------      --------------------------    ----------------
normalize + append commands  ->  replay compact command run -> nibble swap + RDP
         |                                ^                         ^
         +------ flush on observation ----+-------------------------+
```

The first backend should remain on the CPU. This isolates the value of
deferral, coalescing, and instruction locality from RSP DMA and ownership
costs. Once the CPU stream wins broadly, the same records become a candidate
for one frame- or chunk-sized RSP submission.

This is not a display list that changes PICO-8's memory model. The canonical
4-bpp framebuffer remains in `PicoRam`, with PICO-8 nibble order, and is fully
materialized at every observable boundary.

### Why this can win

An immediate call currently interleaves the Lua interpreter, argument
conversion, graphics state handling, clipping, palette work, and one of many
raster loops. A deferred stream can:

1. Keep the submit path small enough to coexist with the VM in I-cache.
2. Normalize clipping, mapping, and cheap no-op rejection once.
3. Execute a consecutive run of raster kernels after Lua, when evicting VM code
   is comparatively harmless.
4. Resolve palette/pattern state once per state change rather than per
   primitive.
5. Coalesce safe adjacent operations and turn runs of pixels into packed spans.
6. Give a future RSP backend one DMA-able batch instead of one `rspq_write` and
   ownership transition per primitive.

Deferral is not automatically faster. The current packed `rectfill` is already
cheap, so record creation plus replay could regress a cart dominated by a few
large rectangles. Instrumentation and an immediate-mode escape threshold are
part of the design, not optional follow-up work.

### Relationship to the existing RSP graphics prototype

The opt-in `FAKE08_GFX_RSP_CMDS` prototype currently submits solid rectangles
and default sprites directly to `rspq`, flushes after each command, and moves
the entire 8 KiB PICO framebuffer between CPU and RSP ownership. It established
several useful facts:

- `pget`, framebuffer memory access, CPU fallback rasterizers, sprite-source
  writes, remapping, and presentation need synchronization.
- CPU cache writeback/invalidation must cover complete 16-byte lines.
- Audio can preempt graphics only at safe RSP command boundaries.
- Partial eligibility is costly when each fallback causes an 8 KiB ownership
  transition.

The proposed stream supersedes rather than extends that submission policy. It
reuses the barrier knowledge and eventually may reuse RSP kernels, but it does
not send a command to the RSP from each graphics API call.

### Stage 0 census results

The non-rendering `FAKE08_GFX_CMD_CENSUS` observer was run over representative
64-frame steady windows from the nine-cart catalog on 2026-08-03. It executes
the existing immediate renderer unchanged while simulating 1, 2, and 4 KiB
queues, state records, capacity flushes, observation barriers, and a deliberately
narrow first command vocabulary. The observer perturbs code layout and emits a
large amount of logging, so none of its timings are performance measurements.

The important result is that commands form useful runs, but the originally
proposed narrow vocabulary is too narrow:

| Cart/phase | Eligible pixel work | Commands in batches of 16+ | Dominant omitted work |
| --- | ---: | ---: | --- |
| Air Delivery | 91% | 100% | text |
| Beeswax | 96% | 95% | text |
| Bubblegum Spin | 65% | 84% | stretched blits, text |
| Bunny Survivor | 48% | 75% | shapes, text |
| Dice Sector | 89% | 99% | text |
| Gravitron | 97% | 72% | text, shapes |
| Just One Boss | 93% | 97% | stretched blits, text |
| PWR | 60% | 74% | stretched blits, text, shapes |
| Tinyhawk gameplay | 93% | 97% | text |

Singleton `cls` and text phases make the unweighted median batch length look
misleadingly small in several carts. Command-weighted batch coverage is the
useful metric: 71-100% of eligible commands in active gameplay fell in runs of
at least 16. Tinyhawk's static title screen is the expected exception, not a
reason to optimize the renderer around one-command frames.

No sampled phase generated a `pget`, framebuffer memory-read/write, mapping,
pending-source-write, or source/destination-alias barrier. All observed
mid-frame fragmentation came from unsupported drawing operations. That does
not make the memory barriers optional; it says that broadening the renderer
vocabulary has much higher expected value than weakening PICO-8 semantics.

The omitted pixel mix gives a concrete implementation decision:

- Queue glyph stamps early. Text is often a small share of pixels but a very
  large share of calls, so making every glyph an immediate fallback cuts runs
  apart disproportionately. The built-in font can use an immutable stamp;
  custom font RAM needs the ordinary pending-source lifetime rule.
- Queue stretched blits early. They account for a large fraction of Bubblegum,
  PWR, and Just One Boss pixels. Preserve integer source stepping exactly and
  use the same source-write and alias barriers as ordinary blits.
- Decompose circles, ovals, outlined rectangles, and rounded rectangles into
  the shared low-level span/pixel sink during submission. They dominate Bunny,
  but do not justify duplicating every high-level shape algorithm in the
  replayer.
- Do not prioritize geometric coalescing. Compatible adjacent `rectfill`
  candidates were zero in the sampled windows; consecutive `pset` runs were
  material only in Gravitron.

Adding stretched-blit and shape work alone raises the three weak carts from
48-65% eligible pixels to about 89-96%; accepting glyph stamps removes nearly
all remaining sampled fallback work. This is strong enough to proceed to a
CPU command-stream prototype, but not to skip the CPU A/B gate and jump to the
RSP.

Queue sizing is still an experiment. Four KiB avoided most capacity flushes,
while 1 KiB filled in Beeswax, Dice Sector, Just One Boss, and Tinyhawk. A
4 KiB queue also occupies half of the VR4300's 8 KiB D-cache, so the real
backend must retain layout-matched 1/2/4 KiB variants rather than selecting the
largest buffer from the simulation alone.

Finally, the initial state encoding estimate is too verbose for PWR and
Tinyhawk: state records represented roughly 29-34% of estimated stream bytes
in their changing-material workloads. Common solid full-mask primitives should
carry their mapped four-bit material directly in the command. Reserve explicit
fill-state records for patterns/read-write masks and keep sprite palette state
in its own domain.

The LD45 heavy replay was built with this observer, but ares exited before a
usable replay run on 2026-08-03. Do not substitute an attract-mode sample:
rerun `platform/n64/replays/ld45-heavy.replay` as a required validation workload
for the real prototype, especially over its late music-heavy action interval.

## Semantic model

### Ordered commands and renderer state

Commands execute in original program order. Reordering by primitive type is
incorrect because overdraw, transparency, fill patterns, screen-as-sprite
mapping, and color bitmasks are observable.

At the start of an empty stream, capture the relevant raster material into a
small renderer-state snapshot. Normal state APIs (`color`, `camera`, `clip`,
`pal`, `palt`, and `fillp`) continue to update canonical `PicoRam` immediately
so their return values and memory representation stay correct. A mutation marks
the affected state domain dirty; the next command that needs that domain first
appends a compact state delta. The renderer consumes those deltas in order.

Separate submission state from renderer state. Camera and clip are consumed
while geometry is normalized, so they need no replay record. The screen palette
is consumed by presentation, so it also needs no raster record. Renderer state
contains only what replay still needs: draw-palette/transparency material, fill
material, pen color, and color read/write masks. Sprite and fill material should
be separate domains so a `fillp` change does not copy a 16-entry sprite palette.

Geometry commands should contain coordinates after camera application,
clipping, coordinate sorting, and no-op rejection. Screen coordinates then fit
in seven bits. Color and pattern interpretation remains in renderer state; a
solid fast command may carry an already-mapped four-bit color when doing so
removes work without changing semantics.

Direct writes to draw-state RAM do not quietly edit the renderer snapshot.
The centralized memory-write hook marks the corresponding domain dirty, just
like an API setter; the next dependent command emits the new value. This avoids
an unnecessary flush for carts that poke camera, clip, palette, or fill state.
Framebuffer/source mappings are different because they change the identity of
memory referenced by commands, so mapping writes remain conservative barriers.

### Initial command vocabulary

Use aligned 32-bit words and variable records whose length is encoded in the
header. The exact bit layout should be chosen after the census, but the target
sizes are:

| Record | Target size | Notes |
| --- | ---: | --- |
| `SET_STATE` delta | 8-24 bytes | Pattern/mask or sprite-palette domain; avoid for common solid material |
| `CLS` | 4-8 bytes | May discard older pending pixel commands for the same destination |
| `PSET` / pixel run | 4-8 bytes | Solid form carries mapped color; coalescing is optional |
| `HSPAN` / `VSPAN` | 8 bytes | Normalized inclusive endpoints and compact material |
| `RECT_FILL` | 8 bytes | Packed 7-bit bounds; compact solid and stateful patterned forms |
| `LINE` | 8 bytes | Packed endpoints; renderer selects horizontal, vertical, or diagonal kernel |
| `BLIT` | 12-16 bytes | Source/destination bounds, flips, and source mapping identity |
| `STRETCH_BLIT` | 16-20 bytes | Exact integer source stepping; same source lifetime rules as `BLIT` |
| `GLYPH_STAMP` | 8-16 bytes | Built-in font by value/id; custom font source protected until replay |
| `BARRIER_END` | 4 bytes or implicit | Mainly useful for instrumentation/debugging |

Do not add high-level `map`, circle, oval, or rounded-rectangle opcodes. Route
their existing algorithms through a capture sink that emits ordinary blits,
spans, and pixels. `print` is the exception only at the low level: a glyph stamp
record is justified because the census shows that per-glyph fallback barriers
would otherwise dominate call count. Unsupported rare modes still flush and
use the immediate sink.

### Queue storage

Use a fixed-capacity, allocation-free, 32-bit-aligned buffer owned by
`Graphics`. Start by sweeping 1, 2, and 4 KiB capacities rather than assuming a
full-frame list is best. A 4 KiB stream holds roughly 256-512 common commands,
but walking it also competes with the framebuffer and Lua data in the VR4300's
8 KiB D-cache.

When full, execute the accumulated chunk in order and continue. Chunking bounds
memory and cache damage while retaining locality within useful runs. Record the
high-water mark and full-queue flush count so capacity is selected from data.
Do not allocate commands from the Lua heap.

Keep submission routines in a compact N64 linker section near the fast PICO API
entry points. Keep the much larger replay kernels in a separate section: they
run after the VM phase and need not share its I-cache working set.

## Observation and mutation barriers

A flush means: execute all pending commands into the canonical framebuffer,
then return with no deferred reader or writer outstanding. The CPU backend does
not need cache maintenance; a future RSP backend adds ownership synchronization
inside the same interface.

| Event | Required behavior | Reason |
| --- | --- | --- |
| End of guest frame before `Host::drawFrame` | Flush | Presentation reads the complete mapped framebuffer |
| `pget` | Flush before read | It observes prior draws |
| Public `GetP8FrameBuffer()` | Flush before returning pointer | Caller can read or write arbitrary screen bytes |
| Unsupported/unsafe graphics primitive | Flush, then execute immediately | Preserves ordering during incremental rollout |
| `peek`, `peek2`, `peek4` overlapping mapped framebuffer | Flush before read | PICO-8 screen RAM is observable |
| `poke`, `poke2`, `poke4`, `memset`, `reload` overlapping destination framebuffer | Flush before write | Prevents old queued pixels overwriting the write |
| `memcpy` source overlapping destination framebuffer | Flush before copy | Copy observes prior pixels |
| Any memory write overlapping a source range referenced by a pending `BLIT` | Flush before write | Deferred blit must see source bytes as of its program-order execution |
| Write to camera/clip/draw material registers | Mark the affected state domain dirty | Earlier commands retain emitted state; the next command captures the new value |
| Write to the screen-palette registers | No raster action | Presentation consumes the final screen palette after the stream flushes |
| Write to framebuffer or sprite mapping registers | Flush before write | Changes the address associated with future commands and can introduce aliasing |
| `sset` or sprite `reload` while pending blits use that mapped source | Flush before write | Same source-lifetime rule |
| Cart change, reset, pause-state restore, or save-state capture | Flush or discard only where reset semantics permit | No command may outlive its `PicoRam` state |

Range checks must use the active PICO-8 mappings, not hard-coded `0x6000` and
`0x0000` assumptions:

- `screenDataMemMapping == 0x00`: framebuffer is `0x0000..0x1fff`.
- `screenDataMemMapping == 0x60`: framebuffer is `0x6000..0x7fff`.
- Mapping `0x80..0xe0`: framebuffer begins at `mapping << 8` and spans 8 KiB.
- Sprite-sheet mapping follows the corresponding sprite mapping rules and may
  alias the framebuffer.

Use half-open `[begin, end)` range arithmetic widened to at least 32 bits. The
current VM APIs have wrap and boundary behavior that must not be accidentally
changed while adding overlap checks.

For the first implementation, be conservative: if any pending blit exists,
flush on writes to its complete mapped 8 KiB source. A later source-page bitmap
can reduce false barriers if measurements justify it. The memory hook must also
cover the direct N64 `poke` fast path; otherwise it can bypass both this source
barrier and the draw-state dirty marker.

### Aliasing rules

A queued command may read only immutable host data or guest ranges protected by
the source barrier. If a blit's source overlaps its destination, execute it
immediately after flushing. That includes screen-as-sprite configurations and
upper-memory mappings whose 8 KiB windows overlap. Ordered tile rendering and
RSP offload are unsafe for such commands because a write in one tile can change
the source consumed by another tile.

`map` should initially read tile IDs and flags immediately and emit/execute
ordinary sprite operations. Queuing one high-level map command would extend the
protected source set to map and flag RAM and make barriers much more frequent.

## CPU replay backend

Refactor the proven packed paths into small internal kernels that accept an
explicit framebuffer pointer and renderer state. The immediate API and command
replayer should call the same kernels; maintaining two rasterizers would make
the optimization impossible to validate or eventually retire.

The replay loop should be a compact switch over aligned records. Optimize runs,
not isolated dispatches:

- Cache the framebuffer row pointer and packed palette/pattern material across
  adjacent commands with the same state generation.
- Convert adjacent `PSET`s into a span during submission.
- Merge consecutive same-state rectangles only when their union is exactly one
  rectangle (same vertical interval with touching horizontal intervals, or the
  converse). Never reorder overlapping commands.
- A full-screen opaque `CLS` can discard earlier pending pixel commands for the
  same target. Restart the stream from a fresh state snapshot plus `CLS`.
- Consider tile bins only after the ordered stream wins. Per-16x16-tile command
  lists can improve framebuffer locality while preserving order within each
  tile, but commands crossing tiles are duplicated and source/destination
  aliasing must opt out.

An adaptive immediate threshold is allowed, but it must be deterministic and
simple. For example, a single large solid rectangle may remain immediate when
the stream is empty, while small draw calls queue. Establish that threshold
with matched measurements rather than intuition.

## Stage 0 instrumentation

`FAKE08_GFX_CMD_CENSUS` now adds a census mode to the existing immediate
renderer without enqueueing or altering pixels. Per cart/replay interval it
reports:

- calls and estimated command bytes by primitive;
- pixels or source texels touched by primitive;
- commands eligible for the initial vocabulary;
- state changes and how many could be compact deltas;
- barriers by reason;
- queued commands/bytes that each simulated barrier would force out;
- source/destination alias events;
- simulated 1/2/4 KiB high-water marks and capacity flushes;
- safe coalescing counts (`PSET` runs, compatible rectangles, superseded work
  before `CLS`);
- fallback calls and their reason (unsupported primitive, partial color mask,
  mapping, alias, or unusual palette/pattern mode).

The simulated queue must advance exactly as a real queue would. A plain global
call histogram cannot reveal whether `pget` or sprite mutations break batches
every few commands.

The catalog run is summarized above. The exact LD45 replay remains outstanding
because the profiling ares launch failed before playback. Use more than one
controller-pad layout where the timing oracle requires it. Retain distributions,
not just totals, in future sweeps.

Proceed to implementation if the first vocabulary covers most submitted work
on a majority of healthy catalog carts and produces useful batches. A sensible
initial gate is:

- at least 70% of draw calls or rasterized pixels eligible on 7 of the current
  9 healthy comparison carts;
- at least 70% of eligible commands in batches of 16 or more on carts expected
  to benefit (the unweighted median is distorted by singleton phase changes);
- fewer than one non-capacity mid-frame barrier per frame at the catalog
  median.

These are experiment gates, not compatibility requirements. Carts below them
remain correct through immediate fallback.

## Implementation stages

### Stage 0: census and barrier oracle

Complete except for the LD45 replay rerun:

1. `FAKE08_GFX_CMD_CENSUS` records workload data behind an N64-only profiling
   flag.
2. `Graphics::classifyMemoryRange` is the centralized mapped-range classifier
   used by the VM's RSP synchronization and census hooks.
3. The observer simulates queue occupancy and barriers while retaining the
   immediate output.
4. The nine-cart catalog data and resulting vocabulary decision are published
   above.

This stage should be small and independently committable.

### Stage 1: shared capture sink and CPU queue

1. Introduce an internal graphics sink interface used by high-level shapes and
   text. The immediate sink preserves current behavior; the capture sink emits
   normalized low-level records. This avoids maintaining two shape algorithms.
2. Add the fixed queue, compact material encoding, renderer-state domains, and
   one `flush()` entry point.
3. Queue `CLS`, `PSET`, spans, all lines, `RECT_FILL`, ordinary `BLIT`,
   `STRETCH_BLIT`, and built-in `GLYPH_STAMP` records. Route shapes through the
   span/pixel sink and `map` through immediate tile lookup plus blit submission.
4. Flush and use the immediate sink for unsupported custom-font/print modes,
   aliases, and rare paths.
5. Wire frame-end, `pget`, public framebuffer access, VM range operations,
   reset/cart transitions, and draw-state/mapping writes to the centralized
   barrier.
6. Retain an N64 layout-matched mode byte for immediate/deferred A/B ROMs and
   sweep 1/2/4 KiB queue capacities.

### Stage 2: correctness and CPU A/B gate

1. Add randomized immediate-versus-capture differential tests, forced-capacity
   boundaries, mapping/alias tests, and framebuffer hashes at replay barriers.
2. Run the full catalog plus LD45 heavy replay in immediate and deferred modes.
3. Select queue capacity from whole-frame A/B results, not census capacity
   alone. Stop here if catalog median or LD45 does not improve.

### Stage 3: coalescing and typed Lua submission

1. Add only coalescing justified by the real stream profile; the Stage 0
   census says this is not an initial lever.
2. Add typed Lua intrinsic blocks that validate numeric arguments and append a
   record directly, guarded by global/environment generations.
3. Keep the ordinary PICO API fallback for redefined functions, unusual types,
   and errors.

This is where the command stream can remove VM dispatch and C-call overhead in
addition to rasterizer I-cache churn.

### Stage 4: optional RSP backend

Only attempt this if the CPU stream wins and measurements show meaningful CPU
raster time remains.

1. DMA a complete chunk of records once; do not call `rspq_flush` per
   primitive.
2. Process bounded tiles/spans so high-priority audio can preempt at frequent,
   explicit boundaries.
3. Keep the command decoder and hottest solid/span kernels inside the 4 KiB
   IMEM budget; stream state/records through DMEM.
4. Submit graphics before CPU-side audio control work where possible, then let
   the high-priority audio overlay interrupt graphics. Wait for both before the
   CI4 presentation copy.
5. Transfer framebuffer ownership once per batch, with full cache-line-safe
   writeback/invalidation.
6. Reject or CPU-flush source/destination alias commands.

RSP success is a reduction in whole-frame CPU plus wait time. Lower CPU raster
time accompanied by equal RSPQ wait is not a win. Audio starvation and command
latency remain hard regressions.

## Correctness plan

The command stream needs stronger tests than screenshots.

1. Build a host differential test that sends randomized ordered graphics calls
   to an immediate reference and a deferred instance. Include camera, clip,
   palette, transparency, fill patterns, color bitmasks, negative/out-of-range
   coordinates, mapping changes, and unsupported fallbacks.
2. Compare all 8 KiB of the mapped framebuffer after every simulated barrier
   and at frame end, not only after the whole sequence.
3. Add directed alias tests for screen-as-sprite, upper-memory overlapping
   windows, `memcpy` from/to screen, `reload`, `sset`, and state-register pokes.
4. Add queue-capacity tests that force a flush at every possible record
   boundary and compare with a queue large enough not to fill.
5. Hash the framebuffer at every frame of deterministic N64 replays and compare
   immediate and deferred builds. A final-frame match can hide transient
   ordering bugs.
6. On the RSP backend, run the same replay oracle plus cache-line neighbor
   sentinels and audio starvation/rate probes.

## Performance acceptance criteria

Use layout-matched controls and equivalent replay intervals. Report:

- whole-frame time and delivered FPS;
- command submission time;
- CPU replay time;
- barrier wait/execute time by reason;
- host presentation time;
- queue occupancy and fallback coverage;
- RSP graphics time, RSPQ wait, and audio delivery only when testing the RSP
  backend.

The CPU stream should ship only if it improves the catalog median and does not
materially regress low-draw-call carts. A reasonable first bar is at least a 3%
median whole-frame improvement among affected carts, no unexplained regression
above 1%, byte-exact replay output, and no new audio underruns.

If the census shows short batches or the CPU implementation merely relocates
time, stop before the RSP stage. The command ABI may still be valuable as the
target for typed Lua intrinsic blocks, but offloading a bad batch shape will
not fix it.

## Concrete integration points

- `source/graphics.{h,cpp}`: queue owner, state snapshot/deltas, normalized
  submission, immediate/replay shared kernels, and public framebuffer barrier.
- `source/vm.cpp`: frame-end flush and centralized range barriers for
  `peek`/`poke`/`memcpy`/`memset`/`reload`, cart transitions, and state restore.
- `source/picoluaapi.cpp`: the direct `poke` fast path must consult the same
  graphics range/barrier helper instead of bypassing it.
- `source/printHelper.cpp`: immediate fallback barrier initially; later text
  decomposition if the census supports it.
- `platform/n64/source/N64Host.cpp`: assertion/last-resort flush before the
  nibble-swap presentation read.
- `platform/n64/source/GraphicsRsp.*` and `rsp_graphics.S`: retire the current
  per-call submission policy; reuse kernels only in Stage 4.
- `test/graphicstests.cpp`, `test/vmtests.cpp`, and end-to-end replay tooling:
  differential, mapping, memory-barrier, capacity, and per-frame hash oracles.

## Recommended next action

Commit Stage 0 as an observer-only profiling change, then implement the shared
immediate/capture sink and CPU queue from Stage 1. Begin with compact solid
material plus spans/rectangles/lines, but make glyph stamps, stretched blits,
and shape decomposition part of the first performance-complete backend rather
than optional follow-ups. Keep it CPU-only until the catalog and LD45 replay
prove that deferral itself wins; only then evaluate typed Lua submission or an
RSP consumer of the same command ABI.
