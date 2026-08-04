# N64 profile-guided AOT sidecars

Status: implementation scope, 2026-08-03

## Decision

The next large performance experiment is a profile-guided, ahead-of-time
native sidecar for selected carts. This is deliberately not a general Lua
static recompiler and not a runtime JIT. The original cart bytecode remains
authoritative; generated VR4300 code is installed only when the cart hash,
prototype fingerprint, and runtime guards match. Any unsupported operation
returns to the normal interpreter at an exact bytecode PC.

This shape fits the N64 better than a runtime JIT. Compilation happens on the
host, so the VR4300 does not pay for code generation, writable code publication,
or a second large runtime compiler working set. The generated object can be
linked into a cache-colored ROM region beside the existing Lua hot window.

It also matches the port's correctness model. PICO-8 RAM remains observable,
dynamic globals remain legal, and framebuffer/audio barriers remain in force.
The native tier is an optimization of proven hot paths, not a replacement for
the VM.

## Why this is necessary

The LD45 heavy replay is not limited by one small helper. Its difficult window
has approximately 11.4--13.3 ms of audio, 5.5--5.8 ms of Lua, and roughly 1--2
ms of draw/synchronization work. A Lua-only win cannot create reliable 60 Hz
headroom. The AOT tier must remove several milliseconds of interpreter and
table/API overhead, while the event-driven RSP audio path must overlap CPU
control work and eliminate avoidable staging.

The goal is sustained 60 Hz on the important replay and a positive catalog
median, not a claim that arbitrary unbounded Lua programs can meet a frame
budget.

## Architecture

```text
cart.p8 -> host loader/compiler -> ld45.aot.o + manifest
                                      |
                         direct-boot ROM link/cache placement
                                      |
loaded Proto ---- hash/shape guards + native entry ---- VM fallback
```

### Sidecar manifest

Each generated sidecar carries:

- cart content hash;
- compiler/runtime ABI version;
- prototype fingerprint and bytecode range;
- native entry address and code size;
- required table/global/API guard description;
- deoptimization map from native blocks to bytecode PCs.

The manifest is data for validation and diagnostics. Native pointers are
resolved by the ROM link; heap pointers are never baked into generated code.

### Native entry ABI

The first runtime ABI is a frame-oriented entry rather than a bytecode patch:

```text
N64AotFrame { lua_State, CallInfo, base, saved PC, spill area }
entry(frame) -> return | deopt-at-PC | interpreter-error
```

The VM establishes the ordinary Lua call frame first. A native entry may keep
numeric values in VR4300 registers across basic blocks. On a guard or semantic
fallback it spills the committed state, writes `CallInfo::u.l.savedpc`, and
returns to `luaV_execute`. This keeps stack unwinding, return values, and Lua
errors in one place.

The current `LuaTraceJit` arena and linker reservations are useful substrate,
but a shipping AOT entry must emit real basic blocks. One native call per
opcode retains most interpreter overhead and is explicitly not the target.

### Initial compilable subset

The first compiler accepts:

- numeric constants, locals, arithmetic, comparisons, and branches;
- bounded numeric loops;
- stable numeric array/table fields;
- direct calls to a small no-allocation PICO intrinsic ABI;
- ordinary return values.

It rejects or deoptimizes on allocation, unknown calls, closures, coroutine
and yield operations, metatables, string construction, `load`/`pcall`, and
memory operations that require an observation barrier. These restrictions are
intentional: a narrow native block that stays native is more valuable than a
large block that side-exits every few instructions.

### Table and global guards

Compiled field access records the table identity, shape generation, array/hash
layout, and key identity. A shape generation changes when table storage is
resized or rehashed. The first implementation may use a small side table keyed
by `Table*`; adding hidden-class machinery to every Lua table is not required.

Global/API references are guarded by the sandbox table and function identity.
If a cart redefines `spr`, `all`, or a captured global, the native entry exits
and the interpreter resumes. No semantic assumption is made permanent.

### Fused PICO intrinsics

The first worthwhile generated block should fuse entity arithmetic with one
graphics call, for example a saw update followed by `spr`. The intrinsic must
use the existing canonical graphics barriers and immediate/map kernels. It may
append a compact command only after the CPU command-stream experiment passes
its whole-frame catalog gate.

The same rule applies to audio: generated Lua code may enqueue compact control
events, but it must not bypass the authoritative audio state or sample oracle.

## Host build pipeline

1. Load the cart through the existing z8lua loader and enumerate `Proto`
   objects, including nested functions.
2. Fingerprint code, constants, upvalue descriptors, and child-prototype
   structure. Emit hotness and edge data from the exact replay window.
3. Lower eligible prototypes to a small SSA/basic-block IR.
4. Run guards, register allocation, and deoptimization-PC assignment.
5. Emit VR4300 assembly/object code and a manifest.
6. Link the sidecar into a dedicated cache-colored ROM region.
7. At cart load, match the manifest against live prototypes and attach native
   entries. Unmatched functions stay interpreted.

The first sidecar is direct-boot only. General menu integration can follow
once the ABI and catalog gates are stable.

## N64 layout constraints

Generated code must not evict the established Lua dispatch window or the
audio-control hot region. The linker should reserve a complete I-cache period
for the sidecar and sweep its color independently. Cold compiler metadata and
fallback helpers belong outside the hot region.

The sidecar should initially target 4--16 KiB of native code per cart. A full
native copy of a cart is both unnecessary and likely harmful to the VR4300's
16 KiB direct-mapped I-cache.

## Audio companion

The AOT experiment is paired with event-buffered RSP audio:

```text
CPU: prepare event block N+1 and run Lua
RSP: render event block N
CPU: submit N+1 while N is active
```

The RSP retains oscillator/envelope/filter state and consumes compact events.
The CPU must not rebuild or transpose per-sample state for every refill. The
audio gate is effective frame time and underrun-free output, not merely lower
CPU audio accounting.

## Milestones and stop conditions

### E0: ABI and fingerprint probe

- Register and validate a disabled-by-default native-entry table.
- Fingerprint `_init`, `_update`, `_update60`, `_draw`, and nested prototypes.
- Produce a manifest without executing generated code.

The first real direct-boot probe passed on ares after moving the probe to the
first completed `__z8_tick()` (the cart sandbox does not exist when
`__z8_run_cart()` merely creates its coroutine). The probe now walks the full
`__cart_sandbox`, not just lifecycle roots. LD45 contains 191 table entries and
31 unique Lua prototypes; the complete capture is retained at
`platform/n64/build/ld45-aot-inventory.json`. The largest likely native
targets are `levelsetup` (405 bytecodes), `_update` (973), and `_draw` (215),
while the smallest pure numeric helper is `ease`:

| Root | Bytecodes | Constants | Fingerprint |
| --- | ---: | ---: | ---: |
| `_init` | 48 | 40 | `6778de35` |
| `_update` | 973 | 82 | `a85878f2` |
| `_draw` | 215 | 70 | `03e8bde5` |
| `ease` | 6 | 0 | `e68fc0f6` |

The probe is one-shot per cart after fixing an initial every-frame logging bug.
The machine-readable capture is retained at
`platform/n64/build/ld45-aot-probe.json` (lifecycle-only) and
`platform/n64/build/ld45-aot-inventory.json` (full sandbox). No arbitrary
generated native code executes in this milestone.

Stop if fingerprints are unstable across identical cart loads or if cart load
cannot identify function prototypes without retaining unsafe heap pointers.

### E1: one pure numeric native function

Compile a hand-selected numeric helper with no allocation or API calls.

Required:

- byte-exact result and stack state;
- precise deoptimization at every supported exit;
- no regression when the entry is disabled;
- at least 20% reduction in the helper's own measured time.

The first E1 baseline is now live for the audited LD45 `ease` prototype. Its
fingerprint is checked before the sandbox field is replaced with a native
`LUA_TFCF` implementation, so the VM's existing zero-frame fast-call ABI does
the dispatch bypass. The implementation is allocation-free and uses the same
fix32 operation order as the source expression. This is an adapter baseline,
not yet the general `N64LuaAotFrame` deoptimization entry: arbitrary carts and
all other LD45 helpers remain on the interpreter path until the replay oracle
establishes a win.

### E2: fused LD45 entity/API block

Compile one `updatesaw`/`drawsaw`-shaped path and run the exact heavy replay.
Require at least 10% lower Lua time and 3% lower whole-frame time, with no
catalog cart regressing above 1%.

An opt-in adapter now covers the numeric portion of `updatesaw` (117 bytecodes,
fingerprint `a0e559d7`). Build it with `LUA_AOT=1 LUA_AOT_E2=1`. This is an
audited LD45-only adapter: it assumes a plain table with the eleven numeric
fields used by that cart and returns without updating anything for another
shape. It is not a general semantic fallback, so the normal `LUA_AOT=1`
build does not install it. A direct-mapped field-slot cache was also measured;
the complete replay was `13.394 ms`/frame and `2.146 ms` Lua versus the E1
baseline's `13.241 ms`/frame and `2.063 ms` Lua. That is neutral-to-worse and
does not meet the E2 gate, so this remains a measurement tier rather than a
shipping claim.

The interval-limited `PROFILE=5 PROFILE_PAIRS=1 PROFILE_LOOPS=1` pass provides
the next targeting signal without being treated as a timing comparison. In
the same 300-frame window it saw 183 bytecodes/frame: `GETTABUP` 37%,
`GETTABLE` 13%, and `CALL`/`EQ` 9% each. The most frequent adjacent pair was
`GETTABUP+GETTABLE` at 24/frame, too sparse for a general superinstruction.
The dominant native cost was `print` at 31% of measured Lua time (two calls per
frame, about 19k cycles/call), followed by `cls` at 7%. A simple print
framebuffer-batch experiment measured `13.287 ms`/frame and `2.076 ms` Lua,
versus `13.241`/`2.063` for the E1 baseline, so it was removed. A meaningful
print win will require an RSP text command or cart-level draw fusion, not more
per-call VM plumbing.

### E3: overlapped event audio

Require at least 2 ms lower effective frame time, no audio underruns, and
byte-exact sample output against the fixed-point oracle.

### E4: shipping decision

Ship only if the combined AOT/audio build improves the catalog median and
maintains sustained 60 Hz through the LD45 replay. Otherwise retain the
sidecar as an opt-in direct-boot experiment and stop expanding the compiler.

## Deliberately deferred ideas

- A full arbitrary-cart static compiler: too large and incompatible with
  dynamic Lua without a substantial deoptimization system.
- Runtime JIT: code-generation and I-cache costs are poorly matched to the
  VR4300.
- Lua-to-RSP compilation: 4 KiB IMEM/DMEM and dynamic memory semantics make it
  a later, narrow-loop option only.
- A renderer that bypasses canonical PICO-8 framebuffer RAM: incorrect for
  `pget`, `peek`/`poke`, aliases, and source/destination overlap.
- More linear handler traces: the LD45 side-trace result already showed that
  they do not amortize their entry/exit costs.

## Recommended implementation order

1. Add the opt-in native-entry/fingerprint scaffold.
2. Build the host extractor and manifest validator.
3. Implement one real baseline compiler block and exact VM deoptimization.
4. Fuse the first LD45 entity/API path.
5. Finish audio event overlap and measure the combined replay.
6. Run the multi-pad catalog before generalizing the compiler.
