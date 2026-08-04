#pragma once

#include <cstdint>

struct lua_State;
struct Proto;

// The first AOT ABI keeps the VM frame opaque to generated objects. The
// runtime will establish an ordinary Lua CallInfo before entering native code;
// a future compiler fills these fields at a deoptimization boundary.
struct N64LuaAotFrame {
    void* luaState;
    void* callInfo;
    void* base;
    const uint32_t* pc;
    uint32_t deoptPc;
    uint32_t status;
};

enum class N64LuaAotResult : uint32_t {
    Return = 0,
    Deopt = 1,
    Error = 2,
};

using N64LuaAotEntryPoint = N64LuaAotResult (*)(N64LuaAotFrame*);

struct N64LuaAotEntry {
    const Proto* proto;
    uint32_t protoHash;
    uint32_t guardVersion;
    N64LuaAotEntryPoint entry;
    uint16_t codeBytes;
    uint16_t flags;
};

// E0 registry API. Registration is deliberately opt-in and does not change
// VM dispatch yet; it gives the compiler/runtime ABI a stable place to attach
// generated entries after prototype fingerprints have been validated.
void n64_lua_aot_reset();
bool n64_lua_aot_register(const N64LuaAotEntry& entry);
const N64LuaAotEntry* n64_lua_aot_lookup(const Proto* proto);

// Fingerprint a live z8lua prototype without retaining heap addresses. The
// hash covers code, scalar/string constants, closure shape, and children.
uint32_t n64_lua_aot_fingerprint(const Proto* proto);

// Probe exported lifecycle functions and emit one machine-readable line per
// unique prototype. This is the E0 extraction path; generated code is not
// executed by this function.
void n64_lua_aot_probe_state(lua_State* state);
