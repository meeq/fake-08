BUILD_DIR ?= build
SOURCE_DIR = ../..

# z8lua is PICO-8's Lua fork (fix32 fixed-point number type instead of
# doubles), and its .c files must be compiled as C++ -- fix32 is a C++
# class. Every other FAKE-08 platform's Makefile forces this by pointing
# CC at CXX for the whole build; here we route just libs/z8lua/*.c through
# g++ via the pattern rule below, so the submodule doesn't need renamed
# files. This rule must be defined BEFORE `include n64.mk`: GNU Make tries
# pattern rules in the order they're defined, not by shortest stem, so
# ours has to come first to beat n64.mk's own generic "%.o: %.c" rule.
$(BUILD_DIR)/libs/z8lua/%.o: $(SOURCE_DIR)/libs/z8lua/%.c
	@mkdir -p $(dir $@)
	@echo "    [CXX] $<"
	$(CXX) -c $(CXXFLAGS) -x c++ -o $@ $<

include $(N64_INST)/include/n64.mk

# 32KB of cartridge SRAM, which is where saves land when no SD card is mounted
# (platform/n64/source/N64Storage.cpp). This has to be assigned AFTER the
# include: n64.mk gives N64_ROM_* plain `=` defaults, so setting it above would
# be silently clobbered back to "no save chip" and every write would vanish.
# The token spelling is exact -- ed64romconfig rejects anything else.
N64_ROM_SAVETYPE = sram256k

FAKE08_INCLUDES = -I../../source -I../../libs/z8lua -I../../libs/simpleini \
                  -I../../libs/miniz -I../../libs/lodepng \
                  -I../../platform/n64/source

N64_CFLAGS += $(FAKE08_INCLUDES)
N64_CXXFLAGS += $(FAKE08_INCLUDES)

# Lets shared code (host.h, main.cpp) gate N64-only storage bits behind
# #if defined(__N64__), the same way platform/vita's Makefile defines
# __VITA__ -- libdragon's toolchain doesn't predefine a platform macro itself.
N64_CFLAGS += -D__N64__
N64_CXXFLAGS += -D__N64__

# FAKE-08's shared source and vendored third-party libs aren't ours to hold
# to -Werror.
N64_CFLAGS += -Wno-error
N64_CXXFLAGS += -Wno-error

# Well-defined signed overflow. fix32.h's arithmetic is now written in the
# unsigned domain so it no longer *needs* this, but z8lua is a Lua 5.2 fork
# carrying plenty of code nobody has audited for overflow UB, and the fix32
# wraparound semantics PICO-8 depends on are pervasive. Measured cost on
# lvm.c (the file that matters): 8 instructions out of 2093, 0.4%. Cheap
# insurance against another silent miscompile of the kind that got
# luaV_execute deoptimized wholesale.
N64_CFLAGS += -fwrapv
N64_CXXFLAGS += -fwrapv

# z8lua raises Lua errors with C++ `throw` whenever it is compiled as C++ (see
# ldo.c's LUAI_THROW), which is exactly what this port does. That pulls the
# whole unwinder in and makes every function in the program carry unwind tables.
# LUA_USE_LONGJMP switches it back to setjmp/longjmp, which is what lets
# -fno-exceptions apply to everything.
#
# Nothing here needs exceptions: our own code throws nowhere, lodepng's C++ API
# reports failure through return codes rather than throwing, and the one
# std::map::at in emojiconversion.cpp aborts instead of throwing out_of_range --
# which is the same outcome it already had, since nobody catches it.
#
# The longjmp caveat that matters: it does not run destructors. A lua_CFunction
# that holds a non-trivial C++ object when it raises a Lua error will leak it.
N64_CFLAGS += -DLUA_USE_LONGJMP
N64_CXXFLAGS += -DLUA_USE_LONGJMP -fno-exceptions

# Compile out Lua's debug hooks. The count/line hook check is the first thing
# luaV_execute does for *every* bytecode instruction -- a load of L->hookmask
# and a test before any opcode work -- and luaD_precall/poscall each carry
# their own. Nothing in FAKE-08 installs a hook, and no cart can: real PICO-8
# exposes no `debug` table at all, so a cart calling debug.sethook is already
# running on a nonstandard API. With LUA_NOHOOKS, lua_sethook refuses (returns
# 0) and debug.sethook raises, rather than accepting a callback that could
# never fire.
#
# Deliberately N64-only: the desktop test build keeps hooks compiled in, so
# the upstream paths stay exercised. That does mean the tests never cover this
# configuration -- acceptable only because every guard is a pure deletion of a
# branch whose condition is constantly false when no hook is installed.
N64_CFLAGS += -DLUA_NOHOOKS
N64_CXXFLAGS += -DLUA_NOHOOKS

# Numeric array reads are common in cart entity loops. Keep an explicit off
# arm for matched catalog A/Bs; make does not track flag changes, so clean or
# use a distinct BUILD_DIR when switching it.
ifndef LUA_FASTGETARRAY_OFF
N64_CFLAGS += -DFAKE08_LUA_FASTGETARRAY
N64_CXXFLAGS += -DFAKE08_LUA_FASTGETARRAY
endif

# Experimental cart-specific Lua trace tier. Its compact C-lite compiler emits
# one native handler call per supported bytecode and has precise interpreter
# bailout state. Live bytecode redirection remains disabled until the replay
# oracle covers the first hot-loop subset.
ifdef LUA_TRACE_JIT
N64_CFLAGS += -DFAKE08_LUA_TRACE_JIT
N64_CXXFLAGS += -DFAKE08_LUA_TRACE_JIT
endif

# Profile-guided AOT sidecar probe/compiler ABI. This is intentionally opt-in:
# E0 fingerprints loaded Proto objects; the first E1 adapter only redirects
# the exact audited LD45 `ease` helper after its fingerprint guard passes.
ifdef LUA_AOT
N64_CFLAGS += -DFAKE08_LUA_AOT
N64_CXXFLAGS += -DFAKE08_LUA_AOT
endif

# E2 cart adapter: replace only the fingerprinted LD45 updatesaw function.
# This is an audited, opt-in LD45 measurement tier; unexpected table shapes
# return without updating rather than claiming general Lua fallback semantics.
# Keep it separate from E1 so normal AOT smoke builds never change entity
# semantics accidentally.
ifdef LUA_AOT_E2
ifndef LUA_AOT
$(error LUA_AOT_E2 requires LUA_AOT=1)
endif
N64_CFLAGS += -DFAKE08_LUA_AOT_E2
N64_CXXFLAGS += -DFAKE08_LUA_AOT_E2
endif

ifdef LUA_TRACE_BENCH
ifndef LUA_TRACE_JIT
$(error LUA_TRACE_BENCH requires LUA_TRACE_JIT=1)
endif
N64_CFLAGS += -DFAKE08_LUA_TRACE_BENCH
N64_CXXFLAGS += -DFAKE08_LUA_TRACE_BENCH
endif

ifdef LUA_TRACE_LIVE
ifndef LUA_TRACE_JIT
$(error LUA_TRACE_LIVE requires LUA_TRACE_JIT=1)
endif
N64_CFLAGS += -DFAKE08_LUA_TRACE_LIVE
N64_CXXFLAGS += -DFAKE08_LUA_TRACE_LIVE
# Runtime detection helpers sit ahead of the fixed interpreter window. Let
# this opt-in experiment advance the VM instead of overlapping its anchor;
# shipping remains at its measured cache color until the trace tier wins.
LDFLAGS += --defsym=__fake08_relax_lua_layout=1
LDFLAGS += --defsym=__fake08_lua_trace_layout=1
endif

# Record a guarded entry path and one hot side continuation through functions
# called densely within a short frame window, then patch each path head to a
# private OP_EXTRAARG sentinel.
# This replaces the legacy numeric-FOR trace policy rather than combining two
# interpreter observers. It remains opt-in pending a full multi-pad catalog
# sweep; use LUA_TRACE_EXEC_OFF=1 for the identical-layout control.
ifdef LUA_TRACE_FUNCTIONS
ifndef LUA_TRACE_LIVE
$(error LUA_TRACE_FUNCTIONS requires LUA_TRACE_LIVE=1)
endif
N64_CFLAGS += -DFAKE08_LUA_TRACE_FUNCTIONS
N64_CXXFLAGS += -DFAKE08_LUA_TRACE_FUNCTIONS
endif

ifdef LUA_TRACE_EXEC_OFF
ifndef LUA_TRACE_LIVE
$(error LUA_TRACE_EXEC_OFF requires LUA_TRACE_LIVE=1)
endif
N64_CFLAGS += -DFAKE08_LUA_TRACE_EXEC_OFF
N64_CXXFLAGS += -DFAKE08_LUA_TRACE_EXEC_OFF
endif

ifdef LUA_TRACE_PSET_OFF
ifndef LUA_TRACE_LIVE
$(error LUA_TRACE_PSET_OFF requires LUA_TRACE_LIVE=1)
endif
N64_CXXFLAGS += -DFAKE08_LUA_TRACE_PSET_OFF
endif

ifdef LUA_TRACE_SETTABLE_OFF
N64_CXXFLAGS += -DFAKE08_LUA_TRACE_SETTABLE_OFF
endif

ifdef LUA_TRACE_ARITH_OFF
N64_CXXFLAGS += -DFAKE08_LUA_TRACE_ARITH_OFF
endif

ifdef LUA_TRACE_RECORDED_CALLS_OFF
N64_CXXFLAGS += -DFAKE08_LUA_TRACE_RECORDED_CALLS_OFF
endif

# Matched-layout control for the coarse sprite-only trace batch. Both builds
# retain the batch renderer and trace handlers; the control changes one mode
# byte so any timing delta is not an I-cache relocation artifact.
ifdef LUA_TRACE_SPRITE_BATCH_OFF
ifndef LUA_TRACE_LIVE
$(error LUA_TRACE_SPRITE_BATCH_OFF requires LUA_TRACE_LIVE=1)
endif
N64_CXXFLAGS += -DFAKE08_LUA_TRACE_SPRITE_BATCH_OFF
endif

ifdef LUA_TRACE_DATA_PAD
N64_CXXFLAGS += -DFAKE08_LUA_TRACE_DATA_PAD=$(LUA_TRACE_DATA_PAD)
endif

# Matched-layout control for print's no-frame/no-allocation fast builtin.
# Both implementations remain linked; this changes only sandbox registration.
ifdef PRINT_FAST_OFF
N64_CXXFLAGS += -DFAKE08_PRINT_FAST_OFF
endif

# Retain both print entry points in a full I-cache-period window so the
# registration A/B is genuinely matched under --gc-sections. Moving the pair
# within this window changes only their cache color; all later text/data stays
# at the same address. Values are byte offsets and must be 32-byte aligned.
PRINT_FAST_OFFSET ?= 0
LDFLAGS += --defsym=__fake08_print_layout=1
LDFLAGS += --defsym=__fake08_print_offset=$(PRINT_FAST_OFFSET)

# Matched control for raw traversal of pal({...}) tables.  As above, both
# variants retain both paths and differ only in one initialized data byte.
ifdef PAL_TABLE_FAST_OFF
N64_CFLAGS += -DFAKE08_PAL_TABLE_FAST_OFF
N64_CXXFLAGS += -DFAKE08_PAL_TABLE_FAST_OFF
endif

# Matched control for direct array-part copies in table.unpack().  Both arms
# retain the path and differ only in one initialized byte.
ifdef UNPACK_FAST_OFF
N64_CFLAGS += -DFAKE08_UNPACK_FAST_OFF
N64_CXXFLAGS += -DFAKE08_UNPACK_FAST_OFF
endif

# Direct poke() writes which cannot overlap SFX RAM. Both paths remain in the
# binary so this one-byte mode switch gives layout-identical A/B ROMs.
ifdef POKE_DIRECT_OFF
N64_CFLAGS += -DFAKE08_POKE_DIRECT_OFF
N64_CXXFLAGS += -DFAKE08_POKE_DIRECT_OFF
endif

# Whole-rectangle clipping and packed-row fill. The volatile mode byte keeps
# control/live code layout identical for I-cache-safe A/B measurements.
ifdef RECT_SOLID_FAST_OFF
N64_CFLAGS += -DFAKE08_RECT_SOLID_FAST_OFF
N64_CXXFLAGS += -DFAKE08_RECT_SOLID_FAST_OFF
endif

# Precomputed full-mask pen state for diagonal Bresenham lines.
ifdef LINE_DIRECT_FAST_OFF
N64_CFLAGS += -DFAKE08_LINE_DIRECT_FAST_OFF
N64_CXXFLAGS += -DFAKE08_LINE_DIRECT_FAST_OFF
endif

# Experimental RSP-owned PICO framebuffer probe. Solid spans and default
# sprites are emitted as compact rspq commands; CPU readers synchronize only
# at PICO-8 observation barriers. Catalog results keep this opt-in: stretched
# and general-palette CPU blits still cause 8 KiB ownership transitions, and
# long graphics commands increase audio's RSPQ wait.
ifdef GFX_RSP_CMDS
N64_CFLAGS += -DFAKE08_GFX_RSP_CMDS
N64_CXXFLAGS += -DFAKE08_GFX_RSP_CMDS
endif

# CPU-deferred graphics prototype. Stage-1 measurements rejected its current
# per-primitive record/replay policy (see docs/n64-performance-architecture.md),
# so it remains opt-in research code. Both live and control ROMs contain the
# same queue/replay code; GFX_CPU_CMDS_OFF changes only the initialized mode
# byte so timing comparisons retain identical code and data layout.
ifdef GFX_CPU_CMDS
ifdef GFX_RSP_CMDS
$(error GFX_CPU_CMDS and GFX_RSP_CMDS are alternative framebuffer owners)
endif
N64_CFLAGS += -DFAKE08_GFX_CPU_CMDS
N64_CXXFLAGS += -DFAKE08_GFX_CPU_CMDS
endif
ifdef GFX_CPU_CMDS_OFF
ifndef GFX_CPU_CMDS
$(error GFX_CPU_CMDS_OFF requires GFX_CPU_CMDS=1)
endif
N64_CFLAGS += -DFAKE08_GFX_CPU_CMDS_OFF
N64_CXXFLAGS += -DFAKE08_GFX_CPU_CMDS_OFF
endif
ifdef GFX_CPU_CMD_BYTES
ifndef GFX_CPU_CMDS
$(error GFX_CPU_CMD_BYTES requires GFX_CPU_CMDS=1)
endif
N64_CFLAGS += -DFAKE08_GFX_CPU_CMD_BYTES=$(GFX_CPU_CMD_BYTES)
N64_CXXFLAGS += -DFAKE08_GFX_CPU_CMD_BYTES=$(GFX_CPU_CMD_BYTES)
endif

# Coarse default-sprite phase separation. Reuse the proven CPU command/barrier
# plumbing, but leave rejected solid-primitive capture disabled unless the
# caller explicitly requested GFX_CPU_CMDS as well. The control retains every
# helper and changes only the initialized sprite mode byte.
ifdef GFX_SPRITE_BATCH
ifdef GFX_CPU_CMDS
$(error GFX_SPRITE_BATCH and GFX_CPU_CMDS use alternative CPU queues)
endif
ifdef GFX_RSP_CMDS
$(error GFX_SPRITE_BATCH and GFX_RSP_CMDS are alternative framebuffer owners)
endif
N64_CFLAGS += -DFAKE08_GFX_CPU_CMDS -DFAKE08_GFX_CPU_CMDS_OFF
N64_CXXFLAGS += -DFAKE08_GFX_CPU_CMDS -DFAKE08_GFX_CPU_CMDS_OFF
N64_CFLAGS += -DFAKE08_GFX_SPRITE_BATCH
N64_CXXFLAGS += -DFAKE08_GFX_SPRITE_BATCH
endif
ifdef GFX_SPRITE_BATCH_OFF
ifndef GFX_SPRITE_BATCH
$(error GFX_SPRITE_BATCH_OFF requires GFX_SPRITE_BATCH=1)
endif
N64_CFLAGS += -DFAKE08_GFX_SPRITE_BATCH_OFF
N64_CXXFLAGS += -DFAKE08_GFX_SPRITE_BATCH_OFF
endif

# Fixed default-material map tile kernel. The high-level map producer proves
# the 8x8, unflipped geometry and prepares mappings/material once per call. It
# is a shipping default; the matched control keeps it linked and changes only
# its mode byte. RSP ownership, sprite deferral, and census builds disable it
# internally so their ordering/accounting remains authoritative.
ifdef MAP_TILE_KERNEL_OFF
N64_CFLAGS += -DFAKE08_MAP_TILE_KERNEL_OFF
N64_CXXFLAGS += -DFAKE08_MAP_TILE_KERNEL_OFF
endif

# Extend the fixed map kernel to arbitrary packed-pixel horizontal phases. The
# control retains the code but restricts eligibility to the original 8-pixel
# aligned path.
ifdef MAP_PHASED_TILE_OFF
N64_CFLAGS += -DFAKE08_MAP_PHASED_TILE_OFF
N64_CXXFLAGS += -DFAKE08_MAP_PHASED_TILE_OFF
endif

# Hoist map geometry and source bounds once per map() call, then stream cells
# directly in draw order. The off switch changes one initialized byte so its
# timing control retains identical code and layout.
ifdef MAP_DIRECT_READ_OFF
N64_CFLAGS += -DFAKE08_MAP_DIRECT_READ_OFF
N64_CXXFLAGS += -DFAKE08_MAP_DIRECT_READ_OFF
endif

# Stage-0 deferred-graphics workload census. The immediate renderer remains
# authoritative; this only simulates command bytes, queue capacity, state
# records, observation barriers, fallbacks, and safe coalescing. Pair with a
# normal PROFILE level when using catalog_sweep.py so the runner retains its
# ordinary progress/dump oracle.
ifdef GFX_CMD_CENSUS
N64_CFLAGS += -DFAKE08_GFX_CMD_CENSUS
N64_CXXFLAGS += -DFAKE08_GFX_CMD_CENSUS
# This observer adds substantial generic graphics text and does not produce
# timing intended for shipping comparisons. Let the Lua window relax just as
# detailed Lua observers do, so an unrelated hot-helper growth cannot make the
# profiling ROM fail its shipping cache-color reservation at link time.
LDFLAGS += --defsym=__fake08_relax_lua_layout=1
endif
ifdef GFX_CMD_CENSUS_DUMP_N
N64_CFLAGS += -DFAKE08_GFX_CMD_CENSUS_DUMP_FRAMES=$(GFX_CMD_CENSUS_DUMP_N)
N64_CXXFLAGS += -DFAKE08_GFX_CMD_CENSUS_DUMP_FRAMES=$(GFX_CMD_CENSUS_DUMP_N)
endif

# First RSP text command: ordinary transparent default-font runs only. Keep
# this separate from the census until differential and replay gates pass.
ifdef GFX_RSP_TEXT
ifndef GFX_RSP_CMDS
$(error GFX_RSP_TEXT requires GFX_RSP_CMDS=1)
endif
N64_CFLAGS += -DFAKE08_GFX_RSP_TEXT
N64_CXXFLAGS += -DFAKE08_GFX_RSP_TEXT
endif

# Run the packed-framebuffer RSP text oracle once during host setup. This is
# intentionally separate from GFX_RSP_TEXT so a diagnostic build cannot leak
# into shipping or performance measurements.
ifdef GFX_RSP_TEXT_TEST
ifndef GFX_RSP_TEXT
$(error GFX_RSP_TEXT_TEST requires GFX_RSP_TEXT=1)
endif
N64_CFLAGS += -DFAKE08_GFX_RSP_TEXT_TEST
N64_CXXFLAGS += -DFAKE08_GFX_RSP_TEXT_TEST
endif

# Lua profiling (libs/z8lua/luaprof.h). Step() is otherwise a single opaque
# bucket in kProfileStep, which cannot tell a VM problem from a graphics
# problem. Three levels, each perturbing a different thing -- don't read two
# of them as one picture:
#
#   PROFILE=1  splits Step() into interpreter / C-API / GC and attributes the
#              C-API share per PICO-8 function. Costs two clock reads and a
#              hash probe per C call.
#   PROFILE=2  as 1, plus per-opcode and per-Lua-prototype histograms
#              (source line ranges identify hot cart entity/update loops).
#   PROFILE=3  statistical PC sampling of Step() -- resolve the dump with
#              tools/pcprof.py. Deliberately has no per-call timers OR exact
#              opcode/C-call counters: each observer is hot enough to distort
#              the VR4300 profile it is meant to explain. The summary's exact
#              ops/ccalls fields are therefore zero; use PROFILE=2 or 4 for
#              counts and PROFILE=3 strictly for sampled attribution.
#   PROFILE=4  interval timing and exact opcode/C-call totals only. This is the
#              low-disturbance arm for matched layout sweeps: no per-C-call
#              clocks, opcode histogram, or sampling interrupt.
#   PROFILE=5  PROFILE=2 plus short-string table chain depth and a simulated
#              node-offset cache. This probe is intentionally heavy: use its
#              counts, never its Step timing.
#   PROFILE_PAIRS=1 with PROFILE=2 or 5 ranks exact, statically adjacent
#              opcode pairs. Its 11 KiB observer matrix is for selecting
#              superinstructions; never compare its timing with shipping.
#   PROFILE_LOOPS=1 with PROFILE=2 or 5 counts taken backward bytecode edges
#              and ranks their static spans. This is the low-frequency probe
#              for deciding whether a small per-cart trace compiler can cover
#              enough dispatches to justify executable-code machinery.
#
# NOTE make does not track flag changes, so switching PROFILE levels -- or
# turning it off -- needs a `make clean` first, or you get a ROM whose object
# files disagree about whether the profiler exists.
ifdef PROFILE
N64_CFLAGS += -DLUA_PROFILE
N64_CXXFLAGS += -DLUA_PROFILE
# Observer builds may grow the Lua hot section beyond the shipping 16 KiB
# window. Mark that layout explicitly so the linker can relax only the
# observer assertion; live trace experiments retain the hard shipping guard.
LDFLAGS += --defsym=__fake08_profile_layout=1
# The detailed observers expand helpers collected ahead of luaV_execute. Let
# those images advance past the shipping cache-color reservation instead of
# making the linker move backwards. PROFILE=4 deliberately has no such helper
# instrumentation, however, and exists for matched timing sweeps: keep its VM
# at the shipping 0x1940 I-cache color or a small helper-size change can turn
# into a much larger, entirely observer-induced result.
ifneq ($(PROFILE),4)
LDFLAGS += --defsym=__fake08_relax_lua_layout=1
endif
ifeq ($(PROFILE),3)
N64_CFLAGS += -DLUA_PROFILE_PC
N64_CXXFLAGS += -DLUA_PROFILE_PC
else ifneq ($(PROFILE),4)
N64_CFLAGS += -DLUA_PROFILE_CAPI
N64_CXXFLAGS += -DLUA_PROFILE_CAPI
endif
ifneq ($(filter $(PROFILE),2 5),)
N64_CFLAGS += -DLUA_PROFILE_OPCODES
N64_CXXFLAGS += -DLUA_PROFILE_OPCODES
endif
ifdef PROFILE_PAIRS
ifneq ($(filter $(PROFILE),2 5),)
N64_CFLAGS += -DLUA_PROFILE_PAIRS
N64_CXXFLAGS += -DLUA_PROFILE_PAIRS
else
$(error PROFILE_PAIRS requires PROFILE=2 or PROFILE=5)
endif
endif
ifdef PROFILE_LOOPS
ifneq ($(filter $(PROFILE),2 5),)
N64_CFLAGS += -DLUA_PROFILE_LOOPS
N64_CXXFLAGS += -DLUA_PROFILE_LOOPS
else
$(error PROFILE_LOOPS requires PROFILE=2 or PROFILE=5)
endif
endif
ifdef PROFILE_ALL_OPS
N64_CFLAGS += -DLUA_PROFILE_ALL_OPS
N64_CXXFLAGS += -DLUA_PROFILE_ALL_OPS
endif
ifeq ($(PROFILE),5)
N64_CFLAGS += -DLUA_PROFILE_TABLES
N64_CXXFLAGS += -DLUA_PROFILE_TABLES
endif
# Slow carts may not reach the normal 128-PICO-frame Lua dump before an
# unattended catalog sample completes. A shorter observer cadence is useful
# for multi-phase probes such as PROFILE_LOOPS; it changes logging only.
ifdef PROFILE_DUMP_N
N64_CFLAGS += -DFAKE08_LUA_PROFILE_DUMP_FRAMES=$(PROFILE_DUMP_N)
N64_CXXFLAGS += -DFAKE08_LUA_PROFILE_DUMP_FRAMES=$(PROFILE_DUMP_N)
endif
endif

# Restrict Lua profiling to an exact deterministic-replay poll interval. This
# avoids smearing a short pathological scene across the default 128-PICO-frame
# buckets. Both values are controller-poll ordinals from a REPLAY build;
# PROFILE_F is inclusive and PROFILE_F+PROFILE_N is exclusive.
ifdef PROFILE_F
ifndef PROFILE_N
$(error PROFILE_F requires PROFILE_N)
endif
ifndef REPLAY
$(error PROFILE_F/PROFILE_N require REPLAY=1)
endif
N64_CFLAGS += -DFAKE08_LUA_PROFILE_REPLAY_F=$(PROFILE_F) -DFAKE08_LUA_PROFILE_REPLAY_N=$(PROFILE_N)
N64_CXXFLAGS += -DFAKE08_LUA_PROFILE_REPLAY_F=$(PROFILE_F) -DFAKE08_LUA_PROFILE_REPLAY_N=$(PROFILE_N)
N64_CFLAGS += -DFAKE08_REPLAY_TIMING
N64_CXXFLAGS += -DFAKE08_REPLAY_TIMING
else ifdef PROFILE_N
$(error PROFILE_N requires PROFILE_F)
endif

# Exact replay-window frame timing without Lua's per-opcode/per-C-call
# observers. This is the performance oracle for code that bypasses interpreter
# dispatch (such as generated traces), since PROFILE=4 would otherwise charge
# one global counter update only to the control arm. Set PROFILE_F/PROFILE_N
# with no PROFILE value to select this timing-only build; the same timer also
# accompanies detailed Lua profiles as their whole-frame cross-check.

# Matched cache-color sweep for the two sprite blitters that alternate with
# luaV_execute during spr()/sspr(). A complementary tail keeps every later
# text/data address identical across arms; compare PAD=0 against other values,
# never against a normal build that lacks the fixed 16 KiB observer window.
ifdef LUA_GFX_ICACHE_PAD
N64_CXXFLAGS += -DFAKE08_LUA_GFX_ICACHE_PAD=$(LUA_GFX_ICACHE_PAD)
LDFLAGS += --undefined=n64_lua_gfx_icache_pad
LDFLAGS += --undefined=n64_lua_gfx_icache_tail
endif

# Shift only the compact resident interpreter inside its reserved Lua window.
# The helpers before it and the tail/generic text after it stay fixed, so this
# isolates VM case color from unrelated code/data layout. Values must be
# 32-byte multiples and must leave the interpreter below the fixed tail anchor;
# n64.ld enforces both conditions. This is a sweep control, not a source-level
# optimization by itself.
ifdef LUA_EXEC_ICACHE_PAD
LDFLAGS += --defsym=__fake08_lua_execute_pad=$(LUA_EXEC_ICACHE_PAD)
endif

# Controlled Lua-helper experiments need to hold the much larger generic/API
# region fixed.  This reserves one 16 KiB I-cache period after the shipping
# interpreter-end anchor; both arms then share all later text, rodata, and data
# addresses instead of measuring an implementation change plus recoloring.
ifdef LUA_POST_LAYOUT_LOCK
LDFLAGS += --defsym=__fake08_lock_post_lua_layout=1
endif

# `make AUDIO_STRESS=1` forces both dampen stages on, ramping per sample and
# offset per channel (see FAKE08_AUDIO_STRESS in Audio.cpp). Carts rarely use
# dampening -- the bundled one never does -- which leaves the RSP biquads a
# transparent passthrough and any verification of them vacuous. This is the
# workload that makes them load-bearing. Debug only: it overrides what the
# cart asked for, so it does not sound like the cart.
ifdef AUDIO_STRESS
N64_CFLAGS += -DFAKE08_AUDIO_STRESS
N64_CXXFLAGS += -DFAKE08_AUDIO_STRESS
endif

# `make AUDIO_PROBE=1` adds the diagnostic marks that explain the audio stage
# numbers rather than produce them: the instrument's own floor, a repeat of
# the first active channel's state machine with its caches already hot, and
# the CPU-side costs of packing, flushing and dispatching RSP chunks. It
# re-partitions the channel loop and adds calls, so a probe build's stage
# totals only compare against themselves.
ifdef AUDIO_PROBE
N64_CFLAGS += -DFAKE08_AUDIO_DETAIL_PROBE
N64_CXXFLAGS += -DFAKE08_AUDIO_DETAIL_PROBE
endif

# Experimental live oscillator runway: stable built-in voices are rendered in
# 256-sample blocks by the RSP, with the CPU state machine and all unsupported
# waveforms still authoritative. Keep it opt-in while measuring dispatch and
# cache costs against the shipping path.
ifdef AUDIO_RSP_OSC
N64_CFLAGS += -DFAKE08_AUDIO_RSP_OSC
N64_CXXFLAGS += -DFAKE08_AUDIO_RSP_OSC
endif

# Single-voice time-vector kernel. It spends all eight vector lanes on eight
# consecutive samples and is kept separately gated as an explicit benchmark.
ifdef AUDIO_RSP_OSC_KERNEL
N64_CFLAGS += -DFAKE08_AUDIO_OSC_KERNEL
N64_CXXFLAGS += -DFAKE08_AUDIO_OSC_KERNEL
N64_RSPASFLAGS += -DFAKE08_AUDIO_OSC_KERNEL
endif

# Streaming event renderer. The CPU remains authoritative for note/control
# boundaries, but submits each steady built-in oscillator span as soon as its
# 32-sample front half is ready. SynthCmd_FusedChain expands the CPU fallback
# and renders every eligible channel directly into its DMEM mix plane before
# the filter/mix tail. A three-slot runway bounds the handoff footprint inside
# the VR4300 D-cache while CPU preparation overlaps the preceding RSP command.
# This remains opt-in until replay and hardware measurements prove the win.
ifdef AUDIO_RSP_EVENTS
N64_CFLAGS += -DFAKE08_AUDIO_OSC_KERNEL -DFAKE08_AUDIO_RSP_EVENTS
N64_CXXFLAGS += -DFAKE08_AUDIO_OSC_KERNEL -DFAKE08_AUDIO_RSP_EVENTS
N64_RSPASFLAGS += -DFAKE08_AUDIO_OSC_KERNEL
endif

# Fill-local resident audio context. The RSP loads both damp-filter blocks
# once, consumes the existing event/fused chunks while they remain resident in
# DMEM, and writes the state back once at fill completion. This is deliberately
# an opt-in arm: DMEM is shared by RSP overlays, so the resident lifetime ends
# at the audio-fill boundary rather than pretending to survive arbitrary RSPQ
# traffic.
ifdef AUDIO_RSP_RESIDENT
N64_CFLAGS += -DFAKE08_AUDIO_OSC_KERNEL -DFAKE08_AUDIO_RSP_EVENTS -DFAKE08_AUDIO_RSP_RESIDENT
N64_CXXFLAGS += -DFAKE08_AUDIO_OSC_KERNEL -DFAKE08_AUDIO_RSP_EVENTS -DFAKE08_AUDIO_RSP_RESIDENT
N64_RSPASFLAGS += -DFAKE08_AUDIO_OSC_KERNEL -DFAKE08_AUDIO_RSP_RESIDENT
endif

# Layout-matched control for the event-owned steady-lane state shortcut. Both
# builds contain the boundary pre-advance, global music-clock placement and
# early-exit code; this flag changes only a nonzero byte in .data. It therefore
# isolates the removed per-sample channel visits from the VR4300 I$ lottery.
ifdef AUDIO_RSP_EVENT_STATE_OFF
N64_CFLAGS += -DFAKE08_AUDIO_RSP_EVENT_STATE_OFF
N64_CXXFLAGS += -DFAKE08_AUDIO_RSP_EVENT_STATE_OFF
endif

# Layout-matched control arm for the chunk-level steady-state advance used by
# the oscillator kernel. The implementation and its branch remain present;
# only one volatile data initializer changes, so ON/OFF ROMs have identical
# code placement for replay A/B measurements.
ifdef AUDIO_RSP_BULK_OFF
N64_CFLAGS += -DFAKE08_AUDIO_RSP_BULK_OFF
N64_CXXFLAGS += -DFAKE08_AUDIO_RSP_BULK_OFF
endif

# Layout-identical control for nested custom-instrument span planning. Only
# the volatile initializer differs, so measured deltas isolate the two-clock
# bulk advance from Audio.cpp code placement.
ifdef AUDIO_RSP_CUSTOM_SPAN_OFF
N64_CFLAGS += -DFAKE08_AUDIO_RSP_CUSTOM_SPAN_OFF
N64_CXXFLAGS += -DFAKE08_AUDIO_RSP_CUSTOM_SPAN_OFF
endif

# Layout-matched control for exact variable phase/gain custom spans.
ifdef AUDIO_RSP_VARIABLE_OFF
N64_CFLAGS += -DFAKE08_AUDIO_RSP_VARIABLE_OFF
N64_CXXFLAGS += -DFAKE08_AUDIO_RSP_VARIABLE_OFF
endif

# Expensive semantic oracle for the specialized custom-effect table author.
# This runs the retired generic double-sequencer beside every admitted span;
# keep it separate from ordinary live RSP output verification and profiling.
ifdef AUDIO_RSP_VARIABLE_ORACLE
N64_CFLAGS += -DFAKE08_AUDIO_RSP_VARIABLE_ORACLE
N64_CXXFLAGS += -DFAKE08_AUDIO_RSP_VARIABLE_ORACLE
endif

# Layout-matched control for the samples 2..32 bulk-lane front-half shortcut.
# As above, both values are nonzero so the switch stays in .data and only its
# initializer differs between benchmark ROMs.
ifdef AUDIO_RSP_FRONT_OFF
N64_CFLAGS += -DFAKE08_AUDIO_RSP_FRONT_OFF
N64_CXXFLAGS += -DFAKE08_AUDIO_RSP_FRONT_OFF
endif

# Layout-matched control for oscillator constant-effect sidecars. The branch
# and RSP support remain present; only a volatile initializer changes.
ifdef AUDIO_RSP_EFFECT_OFF
N64_CFLAGS += -DFAKE08_AUDIO_RSP_EFFECT_OFF
N64_CXXFLAGS += -DFAKE08_AUDIO_RSP_EFFECT_OFF
endif

# Layout-matched control for the RSP-owned lane's early continuation after
# music-clock maintenance. Both arms retain identical hot code placement.
ifdef AUDIO_RSP_EARLY_OFF
N64_CFLAGS += -DFAKE08_AUDIO_RSP_EARLY_OFF
N64_CXXFLAGS += -DFAKE08_AUDIO_RSP_EARLY_OFF
endif

# Layout-matched control for square-wave admission to the time-vector kernel.
# The ucode and CPU predicate are identical; only a volatile initializer
# changes, so the replay measures coverage rather than code placement.
ifdef AUDIO_RSP_SQUARE_OFF
N64_CFLAGS += -DFAKE08_AUDIO_RSP_SQUARE_OFF
N64_CXXFLAGS += -DFAKE08_AUDIO_RSP_SQUARE_OFF
endif

# Layout-matched control for plain-triangle admission to the time-vector
# kernel. As with square, only a volatile data initializer changes.
ifdef AUDIO_RSP_TRIANGLE_OFF
N64_CFLAGS += -DFAKE08_AUDIO_RSP_TRIANGLE_OFF
N64_CXXFLAGS += -DFAKE08_AUDIO_RSP_TRIANGLE_OFF
endif

# Layout-matched control for tilted-saw admission to the time-vector kernel.
ifdef AUDIO_RSP_TILTED_OFF
N64_CFLAGS += -DFAKE08_AUDIO_RSP_TILTED_OFF
N64_CXXFLAGS += -DFAKE08_AUDIO_RSP_TILTED_OFF
endif

ifdef AUDIO_RSP_ORGAN_OFF
N64_CFLAGS += -DFAKE08_AUDIO_RSP_ORGAN_OFF
N64_CXXFLAGS += -DFAKE08_AUDIO_RSP_ORGAN_OFF
endif

# Ares-only cache attribution around the complete fixed-point audio fill.
# This uses emux profiling opcodes, which intentionally trap on real hardware;
# it is a layout-sweep diagnostic, never a shipping option. The report splits
# a fill into retired instructions (where supported), instruction fetches,
# I$ misses, D$ misses, and total emulated cycles so a source-level
# "optimization" cannot hide an adverse cache roll.
ifdef AUDIO_ARESPROF
N64_CFLAGS += -DFAKE08_AUDIO_ARESPROF
N64_CXXFLAGS += -DFAKE08_AUDIO_ARESPROF
endif

# Shift synth.o after Audio.o without changing the audio implementation.
# A complementary reservation at the end of synth.o keeps all later text and
# data at a fixed cache phase, making this an I$ experiment rather than an
# accidental I$ + D$ recoloring. The normal shipping default is the
# replay-swept 9760-byte front reservation, adjusted to retain that waveform
# phase after the arpeggio spacer, compact state helper, and cold phaser split.
# The oscillator-kernel build uses 9600: square admission grows its preceding
# fill by one 32-byte link quantum. synth.cpp reduces the complete complementary
# window by the same amount so all later addresses remain fixed.
# Pass another multiple of 32 to re-sweep the VR4300's 16 KiB direct-mapped I$.
# Every sweep arm must use a distinct BUILD_DIR because n64.mk does not track
# command-line flag changes as object prerequisites.
ifdef AUDIO_ICACHE_PAD
N64_CFLAGS += -DFAKE08_AUDIO_ICACHE_PAD=$(AUDIO_ICACHE_PAD)
N64_CXXFLAGS += -DFAKE08_AUDIO_ICACHE_PAD=$(AUDIO_ICACHE_PAD)
endif

# `used` keeps the compiler from deleting the tail reservation; this linker
# root keeps --gc-sections from deleting it without adding a runtime reference
# that would perturb AudioRsp.o's own I-cache phase.
ifndef AUDIO_PROBE
LDFLAGS += --undefined=n64_audio_icache_color_tail
LDFLAGS += --undefined=n64_audio_detune_layout_pad
endif

# The old lock described one particular monolithic FillAudioBufferFixed layout
# and had become stale enough that an ordinary clean build did not link. The
# chunk-planner refactor intentionally changes every address it covered, so
# enforcing those historical values by default would turn a profiling result
# into a build-system dependency. Keep the script as an explicit audit arm;
# after the new hot working set stabilizes, a fresh cache-color sweep can update
# it without making normal builds hostage to yesterday's function sizes.
ifdef AUDIO_ICACHE_LOCK
LDFLAGS += --defsym=__fake08_preserve_audio_layout=1
LDFLAGS += -T$(CURDIR)/audio_icache_layout.ld
endif

# `make AUDIO_MEMO_PROBE=1` is the paired on/off experiment that originally
# justified the note/rate memo. It intentionally makes every other fill slow.
# Keep it separate from AUDIO_PROBE: mixing that artificial workload into a
# stage profile produces timings for neither the shipping path nor the old
# path.
ifdef AUDIO_MEMO_PROBE
N64_CFLAGS += -DFAKE08_AUDIO_MEMOPROBE
N64_CXXFLAGS += -DFAKE08_AUDIO_MEMOPROBE
endif

# Paired, layout-identical timing of the steady-note harsh-change proof. The
# two arms alternate inside one ROM so the VR4300 cache phase and replayed
# material are shared; only the redundant comparisons differ.
ifdef AUDIO_STEADY_PROBE
N64_CFLAGS += -DFAKE08_AUDIO_STEADY_PROBE
N64_CXXFLAGS += -DFAKE08_AUDIO_STEADY_PROBE
endif

# Paired timing of the VR4300 32-bit positive divide and fade-decay hoist.
# Both arms produce identical samples; the slow arm retains the old signed
# 64-bit divide and per-sample fade decrement for an in-ROM cost comparison.
ifdef AUDIO_FASTDIV_PROBE
N64_CFLAGS += -DFAKE08_AUDIO_FASTDIV_PROBE
N64_CXXFLAGS += -DFAKE08_AUDIO_FASTDIV_PROBE
else
# Root the dead spacer that preserves the replay-swept hot audio layout after
# the arpeggio common-path shrink. `used` reaches the assembler; -u survives
# section GC without adding an executed reference.
LDFLAGS += -u n64_audio_arp_layout_pad
endif

# Paired timing for the compact ordinary-note state advance. Both arms are
# sample-identical; alternating fills isolates the instruction reduction from
# the VR4300's unusually layout-sensitive direct-mapped I-cache.
ifdef AUDIO_STATEFAST_PROBE
N64_CFLAGS += -DFAKE08_AUDIO_STATEFAST_PROBE
N64_CXXFLAGS += -DFAKE08_AUDIO_STATEFAST_PROBE
endif

# `make HEAPLOG=1` reports where the C heap stands every 128 frames. The
# numbers a fragmentation bug moves are otherwise invisible until a cart dies:
# newlib's own __malloc_max_sbrked_mem counters are never written in this
# toolchain's build of it (verified on device -- they read 0 and (char*)-1),
# so mallinfo is the only source. Off by default because debugf goes out over
# ISViewer and is far too slow to leave in a shipped ROM.
ifdef HEAPLOG
N64_CFLAGS += -DFAKE08_HEAPLOG
N64_CXXFLAGS += -DFAKE08_HEAPLOG
endif

# `make AUDIO_RATEPROBE=1` reports whether the main loop actually keeps the DAC
# fed. The loop fills at most one buffer per frame (see vm.cpp), so the sample
# rate it can deliver is capped at fps * audio_get_buffer_length(); below that
# break-even frame rate the queue drains and playback starves. This measures
# the delivered rate directly instead of inferring it.
ifdef AUDIO_RATEPROBE
N64_CFLAGS += -DFAKE08_AUDIO_RATEPROBE
N64_CXXFLAGS += -DFAKE08_AUDIO_RATEPROBE
endif

# The RSP oracle suite and microbenchmarks are valuable while changing ucode,
# but they execute before the first cart frame and are not shipping work.
# `make AUDIO_RSP_VERIFY=1` restores all startup checks.
ifdef AUDIO_RSP_VERIFY
N64_CFLAGS += -DFAKE08_AUDIO_RSP_VERIFY
N64_CXXFLAGS += -DFAKE08_AUDIO_RSP_VERIFY
endif

# Fix the guest RNG stream for repeatable performance runs. This is deliberately
# opt-in for normal builds; catalog_sweep.py supplies it by default.
ifdef PERF_SEED
N64_CFLAGS += -DFAKE08_PERF_SEED=$(PERF_SEED)
N64_CXXFLAGS += -DFAKE08_PERF_SEED=$(PERF_SEED)
# Keep Lua table topology deterministic as well as the guest-visible RNG.
# Override separately when sweeping hash quality for a replay workload.
ifndef LUA_HASH_SEED
N64_CFLAGS += -DFAKE08_LUA_HASH_SEED=$(PERF_SEED)
N64_CXXFLAGS += -DFAKE08_LUA_HASH_SEED=$(PERF_SEED)
endif
endif

ifdef LUA_HASH_SEED
N64_CFLAGS += -DFAKE08_LUA_HASH_SEED=$(LUA_HASH_SEED)
N64_CXXFLAGS += -DFAKE08_LUA_HASH_SEED=$(LUA_HASH_SEED)
endif

# Export the controller-poll counter used by n64-ares deterministic replays.
# Keep this out of shipping/performance builds unless they are explicitly
# being replay-driven: fake-08 may poll more than once per PICO-8 frame.
ifdef REPLAY
N64_CFLAGS += -DFAKE08_N64_REPLAY_COUNTER -DFAKE08_N64_REPLAY_CONTRACT
N64_CXXFLAGS += -DFAKE08_N64_REPLAY_COUNTER -DFAKE08_N64_REPLAY_CONTRACT
endif

ifdef REPLAY_TABLE
N64_CFLAGS += -DFAKE08_N64_REPLAY_TABLE
N64_CXXFLAGS += -DFAKE08_N64_REPLAY_TABLE
endif

# Also emit controller transitions in n64-ares replay-record format. A trace
# build necessarily includes the counter that coordinates recording/playback.
ifdef REPLAY_TRACE
N64_CFLAGS += -DFAKE08_N64_REPLAY_COUNTER -DFAKE08_N64_REPLAY_TRACE
N64_CXXFLAGS += -DFAKE08_N64_REPLAY_COUNTER -DFAKE08_N64_REPLAY_TRACE
endif

# `make LUAPOOL=0` puts Lua back on plain malloc (luaL_newstate). Only for
# A/B'ing the pool against what it replaced -- the pool is what ships, because
# without it a cart that grows a string in a loop exhausts an 8MB heap while
# holding 388KB. See source/luapool.h.
ifeq ($(LUAPOOL),0)
N64_CFLAGS += -DFAKE08_NO_LUA_POOL
N64_CXXFLAGS += -DFAKE08_NO_LUA_POOL
endif

CORE_SRCS = source/Audio.cpp source/cart.cpp source/cartbundle.cpp \
            source/emojiconversion.cpp \
            source/filehelpers.cpp source/filter.cpp source/fontdata.cpp \
            source/graphics.cpp source/hostCommonFunctions.cpp \
            source/Input.cpp source/logger.cpp source/luapool.cpp \
            source/main.cpp \
            source/mathhelpers.cpp source/nibblehelpers.cpp \
            source/picoluaapi.cpp source/printHelper.cpp source/SaveStore.cpp \
            source/stringToDataHelpers.cpp source/synth.cpp source/vm.cpp

# linit/lcorolib/ldblib/eris are needed here (unlike the throwaway luabench
# harness) because vm.cpp calls luaL_openlibs() and uses eris for
# save-state (de)serialization.
Z8LUA_STEMS = lapi lauxlib lbaselib lcode lcorolib lctype ldblib ldebug ldo \
              ldump eris lfunc lgc linit llex lmem lobject lopcodes lparser \
              lpico8lib lstate lstring lstrlib ltable ltablib ltm lundump \
              lvm lzio
Z8LUA_SRCS = $(addprefix libs/z8lua/,$(addsuffix .c,$(Z8LUA_STEMS)))

MINIZ_SRCS = libs/miniz/miniz.c
SIMPLEINI_SRCS = libs/simpleini/ConvertUTF.c
LODEPNG_SRCS = libs/lodepng/lodepng.cpp

N64PLAT_SRCS = platform/n64/source/N64Host.cpp \
               platform/n64/source/N64Storage.cpp \
               platform/n64/source/n64_alloc.cpp \
               platform/n64/source/n64_getopt_shim.c \
               platform/n64/source/AudioRsp.cpp

ifdef LUA_TRACE_JIT
N64PLAT_SRCS += platform/n64/source/LuaTraceJit.cpp
endif

ifdef LUA_AOT
N64PLAT_SRCS += platform/n64/source/N64LuaAot.cpp
endif

# n64.mk's generic %.o: %.S rule auto-detects RSP ucode by filename prefix
# ("rsp"*), so rsp_synth.S needs no special Makefile handling beyond being
# listed as a source -- see AudioRsp.cpp's DEFINE_RSP_UCODE(rsp_synth).
N64PLAT_ASM_SRCS = platform/n64/source/rsp_synth.S

ifdef GFX_RSP_CMDS
N64PLAT_SRCS += platform/n64/source/GraphicsRsp.cpp
N64PLAT_ASM_SRCS += platform/n64/source/rsp_graphics.S
endif

CPP_SRCS = $(CORE_SRCS) $(LODEPNG_SRCS) $(filter %.cpp,$(N64PLAT_SRCS))
C_SRCS = $(MINIZ_SRCS) $(SIMPLEINI_SRCS) $(filter %.c,$(N64PLAT_SRCS))

OBJS = $(addprefix $(BUILD_DIR)/,$(CPP_SRCS:.cpp=.o)) \
       $(addprefix $(BUILD_DIR)/,$(C_SRCS:.c=.o)) \
       $(addprefix $(BUILD_DIR)/,$(Z8LUA_SRCS:.c=.o)) \
       $(addprefix $(BUILD_DIR)/,$(N64PLAT_ASM_SRCS:.S=.o))

all: fake08.z64

fake08.z64: N64_ROM_TITLE = "FAKE-08"
fake08.z64: $(BUILD_DIR)/fake08.dfs

$(BUILD_DIR)/fake08.elf: $(OBJS)

# DFS-baked carts: n64.mk's built-in `%.dfs:` rule bakes the whole
# N64_MKDFS_ROOT tree (default `filesystem`, i.e. this directory's
# filesystem/) into a rompak filesystem image, mounted at runtime as
# `rom:/` via N64Host.cpp's dfs_init() call. filesystem/carts/ld45.p8 is a
# bundled demo cart so a fresh checkout has something to boot into; drop
# more .p8/.p8.png files in there for a "menu" build. Declaring the cart as
# a prerequisite (mirroring the wonderswan sister port's Makefile) is what
# makes `make` rebuild the .dfs when cart contents change.
$(BUILD_DIR)/fake08.dfs: filesystem

filesystem:
	@mkdir -p filesystem
	@rsync -a ../../carts filesystem/
.PHONY: filesystem

# Kiosk/flashcart-loader direct-boot: append a single cart to the ROM at PI
# offset 0x200000 (2MB), preceded by an 8-byte big-endian [magic="F8N6"]
# [size] header -- see N64Host.cpp's probeDirectBootCart() for the runtime
# PI-DMA reader. This mirrors the wonderswan sister port's `direct.z64`
# target/PI-DMA-at-+0x200000 convention; unlike WonderSwan ROMs, PICO-8
# carts have no self-describing footer to size-probe, so we write our own
# header instead. Usage: `make directboot CART=path/to/game.p8`.
#
# Built on an EMPTY-DFS variant of the ROM (fake08-kiosk.z64), not the dev
# fake08.z64 above -- N64Host.cpp's dfsHasCarts check skips the direct-boot
# probe whenever rom:/carts already has bundled carts, same as the
# wonderswan sister port gates its own PI probe off for its DFS-populated
# dev build. The kiosk ELF is identical to fake08.elf; only the appended
# DFS content (here, none) differs.
N64_DIRECTBOOT_OFFSET = 2097152

$(BUILD_DIR)/fake08-kiosk.elf: $(BUILD_DIR)/fake08.elf
	cp $< $@

$(BUILD_DIR)/fake08-kiosk.dfs: N64_MKDFS_ROOT = $(BUILD_DIR)/fs-kiosk
$(BUILD_DIR)/fake08-kiosk.dfs:
	@rm -rf $(N64_MKDFS_ROOT) && mkdir -p $(N64_MKDFS_ROOT)
	@echo "    [DFS] $@"
	@$(N64_MKDFS) $@ "$(N64_MKDFS_ROOT)" >/dev/null

fake08-kiosk.z64: N64_ROM_TITLE = "FAKE-08"
fake08-kiosk.z64: $(BUILD_DIR)/fake08-kiosk.dfs

# fake08-kiosk.z64 is built by a recursive sub-make rather than named as a
# prerequisite, to dodge a linker-script doubling -- the same trap the
# wonderswan sister port documents on its `direct.z64` rule. This target
# matches n64.mk's `%.z64: LDFLAGS += $(N64_LDFLAGS)` (which carries
# -Tn64.ld), and %.z64 target-specific values are INHERITED by prerequisites.
# Naming fake08-kiosk.z64 (also a %.z64) as one would have it inherit this
# target's copy AND append its own, so fake08.elf down the chain links with
# -Tn64.ld twice and dies with "linker script file 'n64.ld' appears multiple
# times". The sub-make links it in a fresh variable scope with exactly one
# N64_LDFLAGS. Dropping the prerequisite edge costs nothing here: `directboot`
# is .PHONY, so the recipe runs every time regardless.
$(BUILD_DIR)/fake08-directboot.z64:
	@test -n "$(CART)" || { echo "directboot: set CART=<path to .p8/.p8.png>"; exit 1; }
	@$(MAKE) --no-print-directory fake08-kiosk.z64
	@sz=$$(wc -c < fake08-kiosk.z64 | tr -d ' '); test $$sz -le $(N64_DIRECTBOOT_OFFSET) || \
	  { echo "directboot: fake08-kiosk.z64 is $$sz bytes > $(N64_DIRECTBOOT_OFFSET); cart offset would be wrong"; exit 1; }
	@mkdir -p $(dir $@)
	@dd if=/dev/zero of=$@ bs=1024 count=$$(($(N64_DIRECTBOOT_OFFSET) / 1024)) 2>/dev/null
	@dd if=fake08-kiosk.z64 of=$@ conv=notrunc 2>/dev/null
# A PICO-8 multi-cart export's data.pod is self-describing (CPODD magic,
# sized CFIL entries), so it is appended verbatim with no F8N6 header.
# CART is resolved against platform/n64, not the repo root, because `make -C`
# has already chdir'd -- so a repo-root-relative path silently missed. It has
# to be an error: `wc -c` on a missing file yields an empty size, which the
# printf below turned into a valid F8N6 header claiming zero bytes, and the
# ROM then booted the launcher menu while make reported success.
	@test -e "$(CART)" || { echo "directboot: no such cart: $(CART) (paths are relative to platform/n64)"; exit 1; }
	@case "$(CART)" in \
	  *.pod) \
	    cp "$(CART)" $(BUILD_DIR)/directboot-payload.bin;; \
	  *) \
	    cartsz=$$(wc -c < "$(CART)" | tr -d ' '); \
	    printf '46384e36%08x' $$cartsz | xxd -r -p > $(BUILD_DIR)/directboot-header.bin; \
	    cat $(BUILD_DIR)/directboot-header.bin "$(CART)" > $(BUILD_DIR)/directboot-payload.bin;; \
	  esac; \
	  dd if=$(BUILD_DIR)/directboot-payload.bin of=$@ bs=$(N64_DIRECTBOOT_OFFSET) seek=1 conv=notrunc 2>/dev/null
# Pad the ROM to a power of two. ares serves corrupted bytes for PI reads
# near the tail of an oddly-sized ROM image: POOM's 3.1MB ROM came back
# with a byte-perfect first megabyte and a silently mangled tail (measured
# 2026-07-28 by fingerprinting the same pod on host and device -- padding
# to 4MB made the images identical). This is also the likely mechanism
# behind the older "stray byte corrupts carts that end inside __lua__"
# direct-boot bug.
	@sz=$$(wc -c < $@ | tr -d ' '); pad=4194304; \
	  while [ $$pad -lt $$sz ]; do pad=$$((pad * 2)); done; \
	  dd if=/dev/zero of=$@ bs=1 count=0 seek=$$pad 2>/dev/null
	@echo "    [directboot] $@ = fake08-kiosk.z64 + '$(CART)' at +0x200000"

directboot: $(BUILD_DIR)/fake08-directboot.z64

clean:
	rm -rf $(BUILD_DIR) *.z64 *.z64.sym

-include $(shell find $(BUILD_DIR) -name '*.d' 2>/dev/null)

# fake08-directboot.z64 is .PHONY too: it has no prerequisites left (see the
# sub-make comment above), so without this make would call an existing file
# up to date and silently keep serving a ROM built from a different CART=.
.PHONY: all clean directboot $(BUILD_DIR)/fake08-directboot.z64
