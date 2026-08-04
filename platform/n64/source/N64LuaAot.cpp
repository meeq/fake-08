#include "N64LuaAot.h"

#include <cstring>

#include <libdragon.h>

#define LUA_CORE
#include "lua.h"
#include "lobject.h"
#include "lstate.h"
#include "ltable.h"
#include "luafastcall.h"

namespace {

constexpr size_t kMaxEntries = 128;
constexpr uint32_t kEaseFingerprint = 0xe68fc0f6u;
constexpr uint32_t kUpdatesawFingerprint = 0xa0e559d7u;

__attribute__((section(".bss.lua_aot_registry"), aligned(16)))
N64LuaAotEntry s_entries[kMaxEntries];
size_t s_entryCount = 0;
bool s_probeDone = false;

// E1 baseline: this is the exact fix32 body of the six-bytecode LD45 helper:
//   start + (((target - start) / framedur) * frame)
// The fast-call contract keeps this allocation-free and writes over the
// function slot (args[-1]), which is where OP_CALL expects the single result.
int aotEaseFast(lua_State* state, StkId args, int nargs) {
    (void)state;
    lua_Number framedur = fastarg_num(args, nargs, 1);
    lua_Number frame = fastarg_num(args, nargs, 2);
    lua_Number start = fastarg_num(args, nargs, 3);
    lua_Number target = fastarg_num(args, nargs, 4);
    lua_Number result = start + ((target - start) / framedur) * frame;
    setnvalue(args - 1, result);
    return 1;
}

#if defined(FAKE08_LUA_AOT_E2)

struct AotSawKeys {
    TString* i;
    TString* pos;
    TString* sp;
    TString* x1;
    TString* y1;
    TString* x2;
    TString* y2;
    TString* ox;
    TString* oy;
    TString* x;
    TString* y;
};

AotSawKeys s_sawKeys = {};

TString* internKey(lua_State* state, char const* name) {
    lua_pushstring(state, name);
    // The public pointer API intentionally returns nullptr for strings. This
    // cold install path already includes z8lua's private state layout, so read
    // the just-pushed TValue directly before popping it.
    TString* key = rawtsvalue(state->top - 1);
    lua_pop(state, 1);
    return key;
}

bool readSawNumber(Table* table, TString* key, lua_Number& value) {
    TValue const* slot = luaH_getstr(table, key);
    if (!ttisnumber(slot)) return false;
    value = nvalue(slot);
    return true;
}

void writeSawNumber(Table* table, TString* key, lua_Number value) {
    TValue* slot = const_cast<TValue*>(luaH_getstr(table, key));
    setnvalue(slot, value);
}

lua_Number sawEase(lua_Number framedur, lua_Number frame,
                   lua_Number start, lua_Number target) {
    return start + ((target - start) / framedur) * frame;
}

// E2 adapter for LD45's updatesaw. This uses the same zero-frame fast-call ABI
// as ease: the exact LD45 prototype is the guard, and the cart's entity tables
// are required to have these numeric fields. Existing keys are written in
// place, avoiding allocation and preserving table storage identity.
int aotUpdatesawFast(lua_State* state, StkId args, int nargs) {
    (void)state;
    if (nargs < 1 || !ttistable(args)) return 0;
    Table* table = hvalue(args);
    if (table == nullptr || table->metatable != nullptr) return 0;
    lua_Number i = {}, pos = {}, sp = {}, x1 = {}, y1 = {}, x2 = {},
               y2 = {}, ox = {}, oy = {}, x = {}, y = {};
    if (!readSawNumber(table, s_sawKeys.i, i) ||
        !readSawNumber(table, s_sawKeys.pos, pos) ||
        !readSawNumber(table, s_sawKeys.sp, sp) ||
        !readSawNumber(table, s_sawKeys.x1, x1) ||
        !readSawNumber(table, s_sawKeys.y1, y1) ||
        !readSawNumber(table, s_sawKeys.x2, x2) ||
        !readSawNumber(table, s_sawKeys.y2, y2) ||
        !readSawNumber(table, s_sawKeys.ox, ox) ||
        !readSawNumber(table, s_sawKeys.oy, oy) ||
        !readSawNumber(table, s_sawKeys.x, x) ||
        !readSawNumber(table, s_sawKeys.y, y))
        return 0;

    i += lua_Number(1);
    if (pos == lua_Number(0)) {
        if (i > lua_Number(15)) {
            i = lua_Number(0);
            ox = x1;
            oy = y1;
            pos = lua_Number(2);
        } else {
            x = sawEase(lua_Number(15), i, ox, x1);
            y = sawEase(lua_Number(15), i, oy, y1);
        }
    } else if (pos == lua_Number(2)) {
        if (i > sp) {
            i = lua_Number(0);
            ox = x2;
            oy = y2;
            pos = lua_Number(1);
        } else {
            x = sawEase(sp, i, ox, x2);
            y = sawEase(sp, i, oy, y2);
        }
    } else if (pos == lua_Number(1)) {
        if (i > sp) {
            i = lua_Number(0);
            ox = x1;
            oy = y1;
            pos = lua_Number(2);
        } else {
            x = sawEase(sp, i, ox, x1);
            y = sawEase(sp, i, oy, y1);
        }
    } else if (pos == lua_Number(3)) {
        if (i > lua_Number(15)) {
            i = lua_Number(0);
            ox = x1;
            oy = y1;
            pos = lua_Number(2);
        } else {
            x = sawEase(lua_Number(15), i, ox, x1);
            y = sawEase(lua_Number(15), i, oy, y1);
        }
    }

    writeSawNumber(table, s_sawKeys.i, i);
    writeSawNumber(table, s_sawKeys.pos, pos);
    writeSawNumber(table, s_sawKeys.ox, ox);
    writeSawNumber(table, s_sawKeys.oy, oy);
    writeSawNumber(table, s_sawKeys.x, x);
    writeSawNumber(table, s_sawKeys.y, y);
    return 0;
}

void initializeSawKeys(lua_State* state) {
    s_sawKeys.i = internKey(state, "i");
    s_sawKeys.pos = internKey(state, "pos");
    s_sawKeys.sp = internKey(state, "sp");
    s_sawKeys.x1 = internKey(state, "x1");
    s_sawKeys.y1 = internKey(state, "y1");
    s_sawKeys.x2 = internKey(state, "x2");
    s_sawKeys.y2 = internKey(state, "y2");
    s_sawKeys.ox = internKey(state, "ox");
    s_sawKeys.oy = internKey(state, "oy");
    s_sawKeys.x = internKey(state, "x");
    s_sawKeys.y = internKey(state, "y");
}

#endif

uint32_t mix(uint32_t hash, uint32_t value) {
    hash ^= value + 0x9e3779b9u + (hash << 6) + (hash >> 2);
    return hash * 0x85ebca6bu + 0xc2b2ae35u;
}

uint32_t bytesHash(uint32_t hash, const void* data, size_t size) {
    auto const* bytes = static_cast<unsigned char const*>(data);
    for (size_t i = 0; i < size; ++i) hash = mix(hash, bytes[i]);
    return hash;
}

uint32_t stringHash(uint32_t hash, TString const* string) {
    if (string == nullptr) return mix(hash, 0);
    hash = mix(hash, static_cast<uint32_t>(string->tsv.len));
    return bytesHash(hash, getstr(string), string->tsv.len);
}

uint32_t constantHash(uint32_t hash, TValue const* value) {
    hash = mix(hash, static_cast<uint32_t>(rttype(value)));
    switch (ttypenv(value)) {
        case LUA_TNUMBER:
            // z8lua's lua_Number is fix32. Hash its raw representation rather
            // than object padding or a host pointer.
            return mix(hash, static_cast<uint32_t>(nvalue(value).bits()));
        case LUA_TBOOLEAN:
            return mix(hash, static_cast<uint32_t>(bvalue(value)));
        case LUA_TSTRING:
            return stringHash(hash, rawtsvalue(value));
        default:
            // Unsupported constant kinds still contribute their type.
            return hash;
    }
}

uint32_t fingerprintImpl(Proto const* proto, unsigned depth) {
    if (proto == nullptr || depth > 32) return 0;

    uint32_t hash = 0x811c9dc5u;
    hash = mix(hash, static_cast<uint32_t>(proto->numparams));
    hash = mix(hash, static_cast<uint32_t>(proto->is_vararg));
    hash = mix(hash, static_cast<uint32_t>(proto->maxstacksize));
    hash = mix(hash, static_cast<uint32_t>(proto->sizeupvalues));
    hash = mix(hash, static_cast<uint32_t>(proto->sizecode));
    hash = mix(hash, static_cast<uint32_t>(proto->sizek));
    hash = mix(hash, static_cast<uint32_t>(proto->sizep));

    for (int i = 0; i < proto->sizecode; ++i)
        hash = mix(hash, static_cast<uint32_t>(proto->code[i]));
    for (int i = 0; i < proto->sizek; ++i)
        hash = constantHash(hash, &proto->k[i]);
    for (int i = 0; i < proto->sizeupvalues; ++i) {
        Upvaldesc const& upvalue = proto->upvalues[i];
        hash = mix(hash, static_cast<uint32_t>(upvalue.instack));
        hash = mix(hash, static_cast<uint32_t>(upvalue.idx));
        hash = stringHash(hash, upvalue.name);
    }
    for (int i = 0; i < proto->sizep; ++i)
        hash = mix(hash, fingerprintImpl(proto->p[i], depth + 1));

    return hash;
}

void probePrototype(Proto const* proto, char const* root,
                    Proto const** seen, size_t& seenCount) {
    if (proto == nullptr) return;
    for (size_t i = 0; i < seenCount; ++i)
        if (seen[i] == proto) return;
    if (seenCount == kMaxEntries) return;
    seen[seenCount++] = proto;

    debugf("AOT_PROTO root=%s hash=%08lx code=%d const=%d child=%d up=%d\n",
           root, (unsigned long)n64_lua_aot_fingerprint(proto),
           proto->sizecode, proto->sizek, proto->sizep,
           proto->sizeupvalues);
    for (int i = 0; i < proto->sizep; ++i)
        probePrototype(proto->p[i], root, seen, seenCount);
}

} // namespace

void n64_lua_aot_reset() {
    std::memset(s_entries, 0, sizeof(s_entries));
    s_entryCount = 0;
    s_probeDone = false;
#if defined(FAKE08_LUA_AOT_E2)
    s_sawKeys = {};
#endif
}

bool n64_lua_aot_register(N64LuaAotEntry const& entry) {
    if (entry.proto == nullptr || entry.entry == nullptr ||
        s_entryCount >= kMaxEntries)
        return false;
    if (n64_lua_aot_lookup(entry.proto) != nullptr) return false;
    s_entries[s_entryCount++] = entry;
    return true;
}

const N64LuaAotEntry* n64_lua_aot_lookup(Proto const* proto) {
    for (size_t i = 0; i < s_entryCount; ++i)
        if (s_entries[i].proto == proto) return &s_entries[i];
    return nullptr;
}

uint32_t n64_lua_aot_fingerprint(Proto const* proto) {
    return fingerprintImpl(proto, 0);
}

void n64_lua_aot_probe_state(lua_State* state) {
    if (state == nullptr || s_probeDone) return;

    Proto const* seen[kMaxEntries] = {};
    size_t seenCount = 0;
    size_t tableEntries = 0;
    Proto const* easeProto = nullptr;
#if defined(FAKE08_LUA_AOT_E2)
    Proto const* updatesawProto = nullptr;
#endif
    lua_getglobal(state, "__cart_sandbox");
    if (lua_type(state, -1) == LUA_TTABLE) {
        // Enumerate the complete cart sandbox. Lifecycle roots are useful for
        // boot validation, but hot pure helpers (ease, updatesaw, etc.) are
        // where an E1 sidecar can actually remove interpreter dispatch.
        lua_pushnil(state);
        while (lua_next(state, -2) != 0) {
            ++tableEntries;
            if (lua_type(state, -1) == LUA_TFUNCTION &&
                !lua_iscfunction(state, -1)) {
                char const* name = "<anonymous>";
                if (lua_type(state, -2) == LUA_TSTRING)
                    name = lua_tostring(state, -2);
                auto const* closure =
                    static_cast<LClosure const*>(lua_topointer(state, -1));
                if (closure != nullptr) {
                    probePrototype(closure->p, name, seen, seenCount);
                    if (std::strcmp(name, "ease") == 0)
                        easeProto = closure->p;
#if defined(FAKE08_LUA_AOT_E2)
                    if (std::strcmp(name, "updatesaw") == 0)
                        updatesawProto = closure->p;
#endif
                }
            }
            // Keep the key on the stack for lua_next's continuation.
            lua_pop(state, 1);
        }
    }
    lua_pop(state, 1);

    // Install only when the live prototype is byte-for-byte the audited LD45
    // helper. The table write happens after lua_next has finished so it cannot
    // perturb traversal. A failed registration leaves the original closure in
    // place, preserving the ordinary interpreter path.
    if (easeProto != nullptr &&
        n64_lua_aot_fingerprint(easeProto) == kEaseFingerprint) {
        lua_getglobal(state, "__cart_sandbox");
        if (lua_type(state, -1) == LUA_TTABLE) {
            lua_pushfastfunction(state, aotEaseFast);
            lua_setfield(state, -2, "ease");
            debugf("AOT_E1 ease=installed hash=%08lx\n",
                   (unsigned long)kEaseFingerprint);
        }
        lua_pop(state, 1);
    }
#if defined(FAKE08_LUA_AOT_E2)
    if (updatesawProto != nullptr &&
        n64_lua_aot_fingerprint(updatesawProto) == kUpdatesawFingerprint) {
        initializeSawKeys(state);
        lua_getglobal(state, "__cart_sandbox");
        if (lua_type(state, -1) == LUA_TTABLE) {
            lua_getfield(state, -1, "updatesaw");
            if (lua_type(state, -1) == LUA_TFUNCTION &&
                !lua_iscfunction(state, -1)) {
                lua_pop(state, 1);
                lua_pushfastfunction(state, aotUpdatesawFast);
                lua_setfield(state, -2, "updatesaw");
                debugf("AOT_E2 updatesaw=installed hash=%08lx\n",
                       (unsigned long)kUpdatesawFingerprint);
            } else {
                lua_pop(state, 1);
            }
        }
        lua_pop(state, 1);
    }
#endif
    debugf("AOT_PROBE roots=4 entries=%lu unique=%lu\n",
           (unsigned long)tableEntries,
           (unsigned long)seenCount);
    s_probeDone = true;
}
