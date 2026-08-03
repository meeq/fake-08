#pragma once

#include <cstddef>
#include <cstdint>

// Execution state shared by generated traces and their native opcode
// handlers. The pointers are opaque here so the N64 host layer does not leak
// z8lua's private headers into shared code. A trace advances pc after every
// committed opcode. On a guard failure it leaves pc at the first bytecode the
// interpreter must execute, making bailout incremental rather than requiring
// a shadow Lua stack and rollback.
struct N64LuaTraceState {
    void* luaState;
    void* base;
    const void* constants;
    const void* closure;
    const unsigned int* pc;
    uint32_t bailed;
    uint32_t repeat;
};

using N64LuaTraceEntry = void (*)(N64LuaTraceState*);

// One actually executed operation in a hot function path. Unlike the initial
// numeric-loop tier these PCs need not be contiguous: comparison bytecodes
// consume their following JMP, and a recorded path can cross either arm.
// The compiler borrows this array only while emitting native code.
struct N64LuaTracePathOp {
    const unsigned int* pc;
    unsigned int instruction;
    uintptr_t fastCallTarget;
    unsigned int tableHint;
};

// Initialize the opt-in Lua trace executable arena and prove that emitted
// VR4300 instructions survive the required D-cache/I-cache publication path
// and the generated/native ABI works with real TValue bytecode semantics.
void n64_lua_trace_jit_init();

// Reclaim generated code after the VM has restored every patched bytecode.
// The Lua state is reused across carts, so retaining old arena allocation
// would eventually make later carts lose trace coverage despite having no
// callable entries into the old code.
void n64_lua_trace_jit_reset_arena();

// Compile a straight-line bytecode span into native handler calls. Returns
// null if the span contains an opcode outside the initial trace subset.
// The returned entry remains valid until n64_lua_trace_jit_reset_arena().
N64LuaTraceEntry n64_lua_trace_jit_compile(const unsigned int* instructions,
                                           size_t count,
                                           const uintptr_t* fastCallTargets = nullptr,
                                           const unsigned int* tableHints = nullptr);

// Compile one observed, guarded path through a repeatedly called Lua
// function. exitPc is the first bytecode left to the interpreter after the
// recorded prefix. Conditional outcomes are guarded and side-exit at the
// original bytecode when the function takes another path.
N64LuaTraceEntry n64_lua_trace_jit_compile_path(
    const N64LuaTracePathOp* operations, size_t count,
    const unsigned int* exitPc);

// Admission policy for function paths. Kept next to the emitter so handler
// versus inline costs stay consistent with loop-trace profitability.
bool n64_lua_trace_jit_path_profitable(
    const N64LuaTracePathOp* operations, size_t count);

// Reclaim a failed speculative trace when it is still the arena's newest
// allocation. Compilation and the first guarded execution are synchronous,
// so an immediate shape bailout can always take this cheap stack rollback.
// Later invalidations are harmless no-ops when newer traces follow it.
bool n64_lua_trace_jit_discard(N64LuaTraceEntry entry);

// Matched-layout timing control: only the returned constant differs between
// LUA_TRACE_EXEC_OFF and live builds; the VM detector object is identical.
bool n64_lua_trace_jit_live_enabled();

// The handler-call tier only wins when it can eliminate enough general API
// machinery. Keep supported-but-slower table/arithmetic loops interpreted.
bool n64_lua_trace_jit_profitable(const unsigned int* instructions,
                                  const uintptr_t* fastCallTargets,
                                  const unsigned int* tableHints,
                                  size_t count);
