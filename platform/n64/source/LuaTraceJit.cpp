// SPDX-License-Identifier: BSD-3-Clause
//
// The arena/publication pattern and instruction encoders are adapted from
// worldrally's m64k JIT (also BSD-3-Clause). Keeping this substrate tiny and
// local lets fake-08 validate runtime code generation before coupling it to
// z8lua's interpreter state.

#include "LuaTraceJit.h"

#include <cstddef>
#include <cstdint>

#include <libdragon.h>

#include "graphics.h"

#define LUA_CORE
#include "lobject.h"
#include "lopcodes.h"
#include "lstate.h"
#include "lgc.h"
#include "ltable.h"
#include "ltm.h"

extern Graphics* _graphicsForLuaApi;
int pset(lua_State* L, StkId args, int nargs);
int spr(lua_State* L, StkId args, int nargs);

#define TRACE_PIN(name) \
    __attribute__((noinline, section(".lua_trace." name), aligned(16)))

// Keep the complete common pset path in this pinned object. Calling through
// picoluaapi.cpp -> graphics.cpp made one otherwise equivalent layout lose
// the trace win to direct-mapped I-cache conflicts. This duplicates the
// existing scalar semantics intentionally; unusual TValue types bail before
// reaching it, while unusual framebuffer mappings remain fully supported.
TRACE_PIN("pset")
void Graphics::n64TracePset(int x, int y, bool hasColor, uint8_t col) {
    auto& drawState = _memory->drawState;
    auto& hwState = _memory->hwState;
    if (hasColor) drawState.color = col;

    x -= drawState.camera_x;
    y -= drawState.camera_y;
    if (x < drawState.clip_xb || x >= drawState.clip_xe ||
        y < drawState.clip_yb || y >= drawState.clip_ye)
        return;

    x &= 127;
    y &= 127;
    uint8_t* screenBuffer;
    uint8_t const mapping = hwState.screenDataMemMapping;
    if (mapping == 0) {
        screenBuffer = _memory->spriteSheetData;
    } else if (mapping == 0x60) {
        screenBuffer = _memory->screenBuffer;
    } else if (mapping >= 0x80) {
        screenBuffer = _memory->userData + ((mapping - 0x80) << 8);
    } else {
        screenBuffer = _memory->screenBuffer;
    }

    uint8_t pen = drawState.color;
    uint8_t finalColor = pen & 0x0f;
    unsigned const bit = 15 - ((x & 3) + 4 * (y & 3));
    uint16_t const pattern =
        (static_cast<uint16_t>(drawState.fillPattern[1]) << 8) |
        drawState.fillPattern[0];
    if ((pattern >> bit) & 1) {
        if (drawState.fillPatternTransparencyBit & 1) return;
        finalColor = pen >> 4;
    }
    finalColor = drawState.drawPaletteMap[finalColor & 0x0f] & 0x0f;

    size_t const index = (y << 6) | (x >> 1);
    uint8_t destination = screenBuffer[index];
    if (hwState.colorBitmask != 0xff) {
        uint8_t const writeMask = hwState.colorBitmask & 15;
        uint8_t const readMask = hwState.colorBitmask >> 4;
        uint8_t const source = (x & 1) ? destination >> 4
                                      : destination & 0x0f;
        finalColor = (source & ~writeMask) |
                     (finalColor & writeMask & readMask);
    }
    screenBuffer[index] = (x & 1)
        ? (destination & 0x0f) | ((finalColor << 4) & 0xf0)
        : (destination & 0xf0) | (finalColor & 0x0f);
}

namespace {
// Whole-function paths coexist with the original loop traces. Eight KiB was
// enough for a proof-of-concept loop tier but let once-per-frame _update/_draw
// prefixes crowd out the much hotter foreach callbacks. This arena is present
// in both live and matched execution-off builds, so its data layout remains
// comparable; only published code consumes the additional half.
constexpr size_t kArenaBytes = 16 * 1024;
__attribute__((section(".bss.lua_trace_arena"), aligned(32)))
uint32_t s_codeArena[kArenaBytes / sizeof(uint32_t)];
size_t s_codeWords;
size_t s_lastBlockStart;
size_t s_lastBlockEnd;

volatile uint8_t s_spriteBatchMode =
#if defined(FAKE08_LUA_TRACE_SPRITE_BATCH_OFF)
    2;
#else
    1;
#endif

// A small queue separates the Lua/trace working set from the sprite blitter's
// much larger instruction footprint. This is CPU phase separation, not an
// asynchronous renderer: every queued call is replayed in order before the
// trace returns, and a full chunk is drained before recording continues.
constexpr unsigned kSpriteBatchCapacity = 32;
__attribute__((section(".bss.lua_trace_sprite_batch"), aligned(16)))
Graphics::SpriteBatchItem s_spriteBatch[kSpriteBatchCapacity];
unsigned s_spriteBatchCount;
bool s_spriteBatchActive;

/* Keep later mutable Lua state at the data-cache colors measured by the
 * Lemmings replay. A temporary 24-entry call diagnostic originally supplied
 * these 192 bytes by accident; removing it left every code address unchanged
 * but raised Step cache misses from ~16.7k to ~26.6k and cost about 10%.
 * Keep the offset sweepable instead of retaining logging machinery in a hot
 * handler. The broad four-cart sweep selected zero as the median-safe default;
 * 192 remains useful for reproducing the stripped Lemmings cache-color win. */
#ifndef FAKE08_LUA_TRACE_DATA_PAD
#define FAKE08_LUA_TRACE_DATA_PAD 0
#endif
#if FAKE08_LUA_TRACE_DATA_PAD > 0
__attribute__((used, section(".bss.lua_trace_data_pad"), aligned(16)))
uint8_t s_dataLayoutPad[FAKE08_LUA_TRACE_DATA_PAD];
#endif

constexpr unsigned kRegV0 = 2;
constexpr unsigned kRegA0 = 4;
constexpr unsigned kRegA1 = 5;
constexpr unsigned kRegT0 = 8;
constexpr unsigned kRegT1 = 9;
constexpr unsigned kRegT2 = 10;
constexpr unsigned kRegS0 = 16;
constexpr unsigned kRegS1 = 17;
constexpr unsigned kRegS2 = 18;
constexpr unsigned kRegSp = 29;
constexpr unsigned kRegRa = 31;

using TraceHandler = void (*)(N64LuaTraceState*, uint32_t);

uint32_t encodeLui(unsigned rt, uint16_t immediate) {
    return (0x0fu << 26) | ((rt & 31u) << 16) | immediate;
}

uint32_t encodeOri(unsigned rt, unsigned rs, uint16_t immediate) {
    return (0x0du << 26) | ((rs & 31u) << 21) | ((rt & 31u) << 16)
         | immediate;
}

uint32_t encodeAndi(unsigned rt, unsigned rs, uint16_t immediate) {
    return (0x0cu << 26) | ((rs & 31u) << 21) | ((rt & 31u) << 16)
         | immediate;
}

uint32_t encodeJr(unsigned rs) {
    return ((rs & 31u) << 21) | 0x08u;
}

uint32_t encodeDaddiu(unsigned rt, unsigned rs, int16_t immediate) {
    return (0x19u << 26) | ((rs & 31u) << 21) | ((rt & 31u) << 16)
         | static_cast<uint16_t>(immediate);
}

uint32_t encodeDaddu(unsigned rd, unsigned rs, unsigned rt) {
    return ((rs & 31u) << 21) | ((rt & 31u) << 16) | ((rd & 31u) << 11)
         | 0x2du;
}

uint32_t encodeSd(unsigned rt, unsigned base, int16_t offset) {
    return (0x3fu << 26) | ((base & 31u) << 21) | ((rt & 31u) << 16)
         | static_cast<uint16_t>(offset);
}

uint32_t encodeLd(unsigned rt, unsigned base, int16_t offset) {
    return (0x37u << 26) | ((base & 31u) << 21) | ((rt & 31u) << 16)
         | static_cast<uint16_t>(offset);
}

uint32_t encodeLw(unsigned rt, unsigned base, int16_t offset) {
    return (0x23u << 26) | ((base & 31u) << 21) | ((rt & 31u) << 16)
         | static_cast<uint16_t>(offset);
}

uint32_t encodeSw(unsigned rt, unsigned base, int16_t offset) {
    return (0x2bu << 26) | ((base & 31u) << 21) | ((rt & 31u) << 16)
         | static_cast<uint16_t>(offset);
}

uint32_t encodeAddiu(unsigned rt, unsigned rs, int16_t immediate) {
    return (0x09u << 26) | ((rs & 31u) << 21) | ((rt & 31u) << 16)
         | static_cast<uint16_t>(immediate);
}

uint32_t encodeAddu(unsigned rd, unsigned rs, unsigned rt) {
    return ((rs & 31u) << 21) | ((rt & 31u) << 16) | ((rd & 31u) << 11)
         | 0x21u;
}

uint32_t encodeSubu(unsigned rd, unsigned rs, unsigned rt) {
    return ((rs & 31u) << 21) | ((rt & 31u) << 16) | ((rd & 31u) << 11)
         | 0x23u;
}

uint32_t encodeSll(unsigned rd, unsigned rt, unsigned amount) {
    return ((rt & 31u) << 16) | ((rd & 31u) << 11)
         | ((amount & 31u) << 6);
}

uint32_t encodeSra(unsigned rd, unsigned rt, unsigned amount) {
    return ((rt & 31u) << 16) | ((rd & 31u) << 11)
         | ((amount & 31u) << 6) | 0x03u;
}

uint32_t encodeSlt(unsigned rd, unsigned rs, unsigned rt) {
    return ((rs & 31u) << 21) | ((rt & 31u) << 16) | ((rd & 31u) << 11)
         | 0x2au;
}

uint32_t encodeSltu(unsigned rd, unsigned rs, unsigned rt) {
    return ((rs & 31u) << 21) | ((rt & 31u) << 16) | ((rd & 31u) << 11)
         | 0x2bu;
}

uint32_t encodeSb(unsigned rt, unsigned base, int16_t offset) {
    return (0x28u << 26) | ((base & 31u) << 21) | ((rt & 31u) << 16)
         | static_cast<uint16_t>(offset);
}

uint32_t encodeBeq(unsigned rs, unsigned rt, int16_t offset) {
    return (0x04u << 26) | ((rs & 31u) << 21) | ((rt & 31u) << 16)
         | static_cast<uint16_t>(offset);
}

uint32_t encodeBne(unsigned rs, unsigned rt, int16_t offset) {
    return (0x05u << 26) | ((rs & 31u) << 21) | ((rt & 31u) << 16)
         | static_cast<uint16_t>(offset);
}

uint32_t encodeJal(const void* target) {
    uintptr_t const address = reinterpret_cast<uintptr_t>(target);
    assertf((address & 3u) == 0 && address >= 0x80000000u &&
            address < 0x90000000u,
            "Lua trace handler %p is not directly JAL-reachable", target);
    return (0x03u << 26) | ((address >> 2) & 0x03ffffffu);
}

void emit(uint32_t instruction) {
    assertf(s_codeWords < kArenaBytes / sizeof(uint32_t),
            "Lua trace arena overflow at word %lu",
            (unsigned long)s_codeWords);
    s_codeArena[s_codeWords++] = instruction;
}

void emitLoad32(unsigned reg, uint32_t value) {
    emit(encodeLui(reg, value >> 16));
    emit(encodeOri(reg, reg, value & 0xffffu));
}

void publish(void* start, size_t bytes) {
    // Emission writes cached KSEG0. RAM must first receive those stores, then
    // any old instructions at the same virtual addresses must be discarded.
    data_cache_hit_writeback_invalidate(start, bytes);
    inst_cache_hit_invalidate(start, bytes);
}

__attribute__((noinline)) void selfTestAdd(uint32_t* accumulator,
                                           uint32_t operand) {
    *accumulator += operand;
}

void emitHandlerCall(const void* handler, uint32_t operand) {
    // The operand setup is independent of the call. Restoring a0 from the
    // callee-save context register occupies JAL's otherwise wasted delay slot.
    emitLoad32(kRegA1, operand);
    emit(encodeJal(handler));
    emit(encodeDaddu(kRegA0, kRegS0, 0));
}


void emitPrologue() {
    emit(encodeDaddiu(kRegSp, kRegSp, -16));
    emit(encodeSd(kRegRa, kRegSp, 0));
    emit(encodeSd(kRegS0, kRegSp, 8));
    emit(encodeDaddu(kRegS0, kRegA0, 0));
}

void emitEpilogue() {
    emit(encodeLd(kRegS0, kRegSp, 8));
    emit(encodeLd(kRegRa, kRegSp, 0));
    emit(encodeDaddiu(kRegSp, kRegSp, 16));
    emit(encodeJr(kRegRa));
    emit(0);
}

void emitTracePrologue() {
    static_assert(sizeof(void*) == 4, "trace emitter assumes N64 32-bit pointers");
    static_assert(sizeof(TValue) == 8, "trace emitter assumes two-word TValue");
    emit(encodeDaddiu(kRegSp, kRegSp, -32));
    emit(encodeSd(kRegRa, kRegSp, 0));
    emit(encodeSd(kRegS0, kRegSp, 8));
    emit(encodeSd(kRegS1, kRegSp, 16));
    emit(encodeSd(kRegS2, kRegSp, 24));
    emit(encodeDaddu(kRegS0, kRegA0, 0));
    emit(encodeLw(kRegS1, kRegS0, offsetof(N64LuaTraceState, base)));
    emit(encodeLw(kRegS2, kRegS0, offsetof(N64LuaTraceState, constants)));
}

void emitTraceEpilogue() {
    emit(encodeLd(kRegS2, kRegSp, 24));
    emit(encodeLd(kRegS1, kRegSp, 16));
    emit(encodeLd(kRegS0, kRegSp, 8));
    emit(encodeLd(kRegRa, kRegSp, 0));
    emit(encodeDaddiu(kRegSp, kRegSp, 32));
    emit(encodeJr(kRegRa));
    emit(0);
}

void emitAdvancePc() {
    constexpr int16_t kPcOffset = offsetof(N64LuaTraceState, pc);
    emit(encodeLw(kRegT0, kRegS0, kPcOffset));
    emit(encodeAddiu(kRegT0, kRegT0, sizeof(Instruction)));
    emit(encodeSw(kRegT0, kRegS0, kPcOffset));
}

void emitTValueCopy(unsigned destinationBase, int16_t destinationOffset,
                    unsigned sourceBase, int16_t sourceOffset) {
    emit(encodeLw(kRegT0, sourceBase, sourceOffset));
    emit(encodeLw(kRegT1, sourceBase, sourceOffset + 4));
    emit(encodeSw(kRegT0, destinationBase, destinationOffset));
    emit(encodeSw(kRegT1, destinationBase, destinationOffset + 4));
}

// The arena admission estimate permits at most this many operations, and the
// most guarded inline operation (an existing numeric table write) emits seven
// exits. Size the fixup list from those same limits so a valid candidate can
// never trip a bookkeeping assertion while it is being compiled.
constexpr size_t kTraceFixedAllowanceWords = 24;
constexpr size_t kTraceAllowanceWordsPerOp = 48;
constexpr size_t kMaxTraceOpsByArena =
    (kArenaBytes / sizeof(uint32_t) - kTraceFixedAllowanceWords) /
    kTraceAllowanceWordsPerOp;
constexpr size_t kMaxGuardBranches = kMaxTraceOpsByArena * 7;
size_t s_guardBranches[kMaxGuardBranches];
size_t s_guardBranchCount;

void emitGuardBranch(unsigned valueRegister) {
    assertf(s_guardBranchCount < kMaxGuardBranches,
            "Lua trace has too many guard branches");
    s_guardBranches[s_guardBranchCount++] = s_codeWords;
    emit(encodeBne(valueRegister, kRegT2, 0));
    emit(0);
}

void emitGuardNonZero(unsigned valueRegister) {
    assertf(s_guardBranchCount < kMaxGuardBranches,
            "Lua trace has too many guard branches");
    s_guardBranches[s_guardBranchCount++] = s_codeWords;
    emit(encodeBne(valueRegister, 0, 0));
    emit(0);
}

void emitGuardZero(unsigned valueRegister) {
    assertf(s_guardBranchCount < kMaxGuardBranches,
            "Lua trace has too many guard branches");
    s_guardBranches[s_guardBranchCount++] = s_codeWords;
    emit(encodeBeq(valueRegister, 0, 0));
    emit(0);
}

void patchBranch(size_t branchWord, size_t targetWord) {
    ptrdiff_t const displacement = static_cast<ptrdiff_t>(targetWord)
                                 - static_cast<ptrdiff_t>(branchWord + 1);
    assertf(displacement >= -32768 && displacement <= 32767,
            "Lua trace branch displacement %ld is out of range",
            (long)displacement);
    s_codeArena[branchWord] = (s_codeArena[branchWord] & 0xffff0000u)
                            | static_cast<uint16_t>(displacement);
}

bool traceOperandOffset(unsigned operand, int16_t* offset) {
    unsigned const byteOffset = (ISK(operand) ? INDEXK(operand) : operand)
                              * sizeof(TValue);
    if (byteOffset > 32760u) return false;
    *offset = static_cast<int16_t>(byteOffset);
    return true;
}

bool emitInlineAddSub(uint32_t instruction, bool subtract) {
    int16_t leftOffset;
    int16_t rightOffset;
    if (!traceOperandOffset(GETARG_B(instruction), &leftOffset) ||
        !traceOperandOffset(GETARG_C(instruction), &rightOffset)) return false;
    unsigned const leftBase = ISK(GETARG_B(instruction)) ? kRegS2 : kRegS1;
    unsigned const rightBase = ISK(GETARG_C(instruction)) ? kRegS2 : kRegS1;
    int16_t const destination = static_cast<int16_t>(
        GETARG_A(instruction) * sizeof(TValue));

    // TValues are two words: fixed-point bits followed by the tag. Guard
    // both inputs before committing anything. A failure branches to one
    // shared stub which sets bailed and returns with pc still on this opcode.
    emit(encodeAddiu(kRegT2, 0, LUA_TNUMBER));
    emit(encodeLw(kRegT0, leftBase, leftOffset + 4));
    emitGuardBranch(kRegT0);
    emit(encodeLw(kRegT1, rightBase, rightOffset + 4));
    emitGuardBranch(kRegT1);
    emit(encodeLw(kRegT0, leftBase, leftOffset));
    emit(encodeLw(kRegT1, rightBase, rightOffset));
    emit(subtract ? encodeSubu(kRegT0, kRegT0, kRegT1)
                  : encodeAddu(kRegT0, kRegT0, kRegT1));
    emit(encodeSw(kRegT0, kRegS1, destination));
    emit(encodeSw(kRegT2, kRegS1, destination + 4));
    emitAdvancePc();
    return true;
}

/* Guard the common PICO entity-array lookup and leave &table->array[index]
 * in t1. All exits precede mutation, so the shared bailout can resume at the
 * same bytecode with ordinary metamethod/new-key semantics intact. */
bool emitInlineArrayAddress(int16_t tableOffset, unsigned keyOperand) {
    int16_t keyOffset;
    if (!traceOperandOffset(keyOperand, &keyOffset)) return false;
    unsigned const keyBase = ISK(keyOperand) ? kRegS2 : kRegS1;

    emit(encodeAddiu(kRegT2, 0, ctb(LUA_TTABLE)));
    emit(encodeLw(kRegT0, kRegS1, tableOffset + 4));
    emitGuardBranch(kRegT0);
    emit(encodeAddiu(kRegT2, 0, LUA_TNUMBER));
    emit(encodeLw(kRegT0, keyBase, keyOffset + 4));
    emitGuardBranch(kRegT0);

    emit(encodeLw(kRegT0, keyBase, keyOffset));
    emit(encodeAndi(kRegT1, kRegT0, 0xffffu));
    emitGuardNonZero(kRegT1);
    emit(encodeSra(kRegT0, kRegT0, 16));
    emit(encodeAddiu(kRegT0, kRegT0, -1));
    emit(encodeSlt(kRegT1, kRegT0, 0));
    emitGuardNonZero(kRegT1);

    emit(encodeLw(kRegT2, kRegS1, tableOffset));
    emit(encodeLw(kRegT1, kRegT2, offsetof(Table, sizearray)));
    emit(encodeSltu(kRegT1, kRegT0, kRegT1));
    emitGuardZero(kRegT1);
    emit(encodeLw(kRegT1, kRegT2, offsetof(Table, array)));
    emit(encodeSll(kRegT0, kRegT0, 3));
    emit(encodeAddu(kRegT1, kRegT1, kRegT0));
    return true;
}

constexpr uint32_t kArrayTableHint = 0xffffffffu;
constexpr uint32_t kHashTableHint = 0x80000000u;
constexpr uint32_t kHashTableIndexMask = 0x7fffffffu;

/* Guard a recorded short-string hash slot. A table resize is harmless: the
 * node array is reloaded on every execution and the key pointer at the
 * recorded index must still match before the value is touched. This is a
 * compact hidden-shape guard without adding a version word to every Table. */
bool emitInlineHashAddress(int16_t tableOffset, unsigned keyOperand,
                           uint32_t tableHint) {
    if ((tableHint & kHashTableHint) == 0 ||
        tableHint == kArrayTableHint) return false;
    uint32_t const index = tableHint & kHashTableIndexMask;
    uint64_t const byteOffset = static_cast<uint64_t>(index) * sizeof(Node);
    if (byteOffset > 32767u) return false;

    int16_t keyOffset;
    if (!traceOperandOffset(keyOperand, &keyOffset)) return false;
    unsigned const keyBase = ISK(keyOperand) ? kRegS2 : kRegS1;

    emit(encodeAddiu(kRegT2, 0, ctb(LUA_TTABLE)));
    emit(encodeLw(kRegT0, kRegS1, tableOffset + 4));
    emitGuardBranch(kRegT0);
    emit(encodeAddiu(kRegT2, 0, ctb(LUA_TSHRSTR)));
    emit(encodeLw(kRegT0, keyBase, keyOffset + 4));
    emitGuardBranch(kRegT0);

    emit(encodeLw(kRegT0, kRegS1, tableOffset));
    emit(encodeLw(kRegT1, kRegT0, offsetof(Table, node)));
    emit(encodeAddiu(kRegT1, kRegT1, static_cast<int16_t>(byteOffset)));
    // Interned short strings compare by TString pointer. Keep the live key
    // pointer in t2 while validating the recorded node's key.
    emit(encodeLw(kRegT2, keyBase, keyOffset));
    emit(encodeLw(kRegT0, kRegT1, offsetof(Node, i_key)));
    emitGuardBranch(kRegT0);
    emit(encodeAddiu(kRegT2, 0, ctb(LUA_TSHRSTR)));
    emit(encodeLw(kRegT0, kRegT1, offsetof(Node, i_key) + 4));
    emitGuardBranch(kRegT0);
    return true;
}

bool emitInlineTableAddress(int16_t tableOffset, unsigned keyOperand,
                            uint32_t tableHint) {
    if (tableHint == kArrayTableHint)
        return emitInlineArrayAddress(tableOffset, keyOperand);
    return emitInlineHashAddress(tableOffset, keyOperand, tableHint);
}

bool emitInlineGetTable(uint32_t instruction, uint32_t tableHint) {
    int16_t const tableOffset = static_cast<int16_t>(
        GETARG_B(instruction) * sizeof(TValue));
    int16_t const destination = static_cast<int16_t>(
        GETARG_A(instruction) * sizeof(TValue));
    if (!emitInlineTableAddress(tableOffset, GETARG_C(instruction),
                                tableHint))
        return false;
    emit(encodeLw(kRegT0, kRegT1, 4));
    emitGuardZero(kRegT0);  // nil preserves __index/metatable semantics
    emit(encodeLw(kRegT2, kRegT1, 0));
    emit(encodeSw(kRegT2, kRegS1, destination));
    emit(encodeSw(kRegT0, kRegS1, destination + 4));
    emitAdvancePc();
    return true;
}

bool emitInlineSetTable(uint32_t instruction, uint32_t tableHint) {
    int16_t const tableOffset = static_cast<int16_t>(
        GETARG_A(instruction) * sizeof(TValue));
    int16_t valueOffset;
    if (!traceOperandOffset(GETARG_C(instruction), &valueOffset) ||
        !emitInlineTableAddress(tableOffset, GETARG_B(instruction),
                                tableHint))
        return false;
    unsigned const valueBase = ISK(GETARG_C(instruction)) ? kRegS2 : kRegS1;
    emit(encodeLw(kRegT0, kRegT1, 4));
    emitGuardZero(kRegT0);  // do not create a new table key in a trace
    emit(encodeAddiu(kRegT2, 0, LUA_TNUMBER));
    emit(encodeLw(kRegT0, valueBase, valueOffset + 4));
    emitGuardBranch(kRegT0);
    emit(encodeLw(kRegT0, valueBase, valueOffset));
    emit(encodeSw(kRegT0, kRegT1, 0));
    emit(encodeSw(kRegT2, kRegT1, 4));
    // Existing numeric values need no GC barrier. Preserve invalidateTMcache.
    emit(encodeLw(kRegT0, kRegS1, tableOffset));
    emit(encodeSb(0, kRegT0, offsetof(Table, flags)));
    emitAdvancePc();
    return true;
}

bool emitInlineOpcode(uint32_t instruction, uint32_t tableHint) {
    constexpr int kTValueBytes = sizeof(TValue);
    switch (GET_OPCODE(instruction)) {
        case OP_MOVE: {
            int const destination = GETARG_A(instruction) * kTValueBytes;
            int const source = GETARG_B(instruction) * kTValueBytes;
            emitTValueCopy(kRegS1, destination, kRegS1, source);
            emitAdvancePc();
            return true;
        }
        case OP_LOADK: {
            int const destination = GETARG_A(instruction) * kTValueBytes;
            unsigned const source = GETARG_Bx(instruction) * kTValueBytes;
            if (source > 32760u) return false;
            emitTValueCopy(kRegS1, destination, kRegS2,
                           static_cast<int16_t>(source));
            emitAdvancePc();
            return true;
        }
        case OP_GETTABLE:
            return tableHint != 0 &&
                   emitInlineGetTable(instruction, tableHint);
        case OP_SETTABLE:
            return tableHint != 0 &&
                   emitInlineSetTable(instruction, tableHint);
        case OP_ADD:
            return emitInlineAddSub(instruction, false);
        case OP_SUB:
            return emitInlineAddSub(instruction, true);
        default:
            return false;
    }
}

TValue* traceBase(N64LuaTraceState* state) {
    return static_cast<TValue*>(state->base);
}

const TValue* traceConstants(N64LuaTraceState* state) {
    return static_cast<const TValue*>(state->constants);
}

const TValue* traceRK(N64LuaTraceState* state, unsigned operand) {
    return ISK(operand) ? traceConstants(state) + INDEXK(operand)
                        : traceBase(state) + operand;
}

void traceAdvance(N64LuaTraceState* state) {
    ++state->pc;
}

void traceCopy(TValue* destination, const TValue* source) {
    // Stack writes need no GC barrier. The interpreter's setobj macro adds a
    // debug liveness assertion, but the representation copy is the semantic
    // operation and is safe for both scalar and collectable TValues.
    destination->value_ = source->value_;
    destination->tt_ = source->tt_;
}

__attribute__((noinline)) void traceMove(N64LuaTraceState* state,
                                          uint32_t instruction) {
    if (state->bailed) return;
    traceCopy(traceBase(state) + GETARG_A(instruction),
              traceBase(state) + GETARG_B(instruction));
    traceAdvance(state);
}

__attribute__((noinline)) void traceLoadK(N64LuaTraceState* state,
                                           uint32_t instruction) {
    if (state->bailed) return;
    traceCopy(traceBase(state) + GETARG_A(instruction),
              traceConstants(state) + GETARG_Bx(instruction));
    traceAdvance(state);
}

TRACE_PIN("tableread")
bool traceTableRead(N64LuaTraceState* state, TValue* destination,
                    const TValue* tableValue, const TValue* key) {
    if (!ttistable(tableValue)) return false;
    Table* table = hvalue(tableValue);
    const TValue* result = nullptr;
    // Mirror the N64 interpreter's two profitable probes here. In particular,
    // entity/render loops overwhelmingly use one-based integral array keys;
    // routing those through generic luaH_get erased the trace's dispatch win.
    if (ttisnumber(key)) {
        int32_t const bits = nvalue(key).bits();
        if ((static_cast<uint32_t>(bits) & 0xffffu) == 0) {
            unsigned int const index = static_cast<unsigned int>(
                (bits >> 16) - 1);
            if (index < static_cast<unsigned int>(table->sizearray)) {
                const TValue* candidate = &table->array[index];
                if (!ttisnil(candidate)) result = candidate;
            }
        }
    } else if (ttisshrstring(key)) {
        const TValue* candidate = luaH_getstr(table, rawtsvalue(key));
        if (!ttisnil(candidate)) result = candidate;
    }
    if (result == nullptr) result = luaH_get(table, key);
    // A miss may enter __index or FAKE-08's _ENV sandbox fallback. Bail
    // before changing the destination and let the interpreter distinguish
    // those slow cases. Existing nil-free entity arrays stay on the trace.
    if (ttisnil(result)) return false;
    traceCopy(destination, result);
    return true;
}

TRACE_PIN("gettable")
void traceGetTable(N64LuaTraceState* state, uint32_t instruction) {
    if (state->bailed) return;
    TValue* base = traceBase(state);
    if (!traceTableRead(state, base + GETARG_A(instruction),
                        base + GETARG_B(instruction),
                        traceRK(state, GETARG_C(instruction)))) {
        state->bailed = 1;
        return;
    }
    traceAdvance(state);
}

TRACE_PIN("gettabup")
void traceGetTabUp(N64LuaTraceState* state, uint32_t instruction) {
    if (state->bailed) return;
    lua_State* L = static_cast<lua_State*>(state->luaState);
    LClosure* closure = const_cast<LClosure*>(
        static_cast<const LClosure*>(state->closure));
    int const upvalue = GETARG_B(instruction);
    TValue* destination = traceBase(state) + GETARG_A(instruction);
    const TValue* key = traceRK(state, GETARG_C(instruction));
    if (closure && traceTableRead(state, destination,
                                  closure->upvals[upvalue]->v, key)) {
        traceAdvance(state);
        return;
    }
    // PICO-8 globals deliberately live in a registry sandbox rather than in
    // every cart's _ENV. The interpreter retries a missing true _ENV upvalue
    // there; without the same retry a trace repeatedly side-exits halfway
    // through numeric loops and leaves their register lifetime assumptions
    // exposed. This is lookup-only and cannot allocate or invoke a metamethod.
    if (L && closure && closure->p->upvalues[upvalue].isenv &&
        ttistable(closure->upvals[upvalue]->v)) {
        global_State* global = G(L);
        Table* registry = hvalue(&global->l_registry);
        const TValue* sandbox = luaH_getstr(registry, global->sandboxname);
        if (ttistable(sandbox)) {
            const TValue* result = luaH_get(hvalue(sandbox), key);
            if (!ttisnil(result)) {
                traceCopy(destination, result);
                traceAdvance(state);
                return;
            }
        }
    }
    state->bailed = 1;
}

template <bool Subtract>
__attribute__((noinline)) void traceAddSub(N64LuaTraceState* state,
                                            uint32_t instruction) {
    if (state->bailed) return;
    const TValue* left = traceRK(state, GETARG_B(instruction));
    const TValue* right = traceRK(state, GETARG_C(instruction));
    if (!ttisnumber(left) || !ttisnumber(right)) {
        state->bailed = 1;
        return;
    }
    TValue* destination = traceBase(state) + GETARG_A(instruction);
    setnvalue(destination, Subtract ? nvalue(left) - nvalue(right)
                                    : nvalue(left) + nvalue(right));
    traceAdvance(state);
}

__attribute__((noinline)) void traceAdd(N64LuaTraceState* state,
                                         uint32_t instruction) {
    traceAddSub<false>(state, instruction);
}

__attribute__((noinline)) void traceSub(N64LuaTraceState* state,
                                         uint32_t instruction) {
    traceAddSub<true>(state, instruction);
}

enum class TraceArithmetic { Multiply, Divide, Modulo, IntegerDivide };

template <TraceArithmetic Operation>
__attribute__((noinline)) void traceArithmetic(N64LuaTraceState* state,
                                                uint32_t instruction) {
    if (state->bailed) return;
    const TValue* left = traceRK(state, GETARG_B(instruction));
    const TValue* right = traceRK(state, GETARG_C(instruction));
    if (!ttisnumber(left) || !ttisnumber(right)) {
        state->bailed = 1;
        return;
    }
    // Route through Lua's canonical arithmetic helper. Besides keeping this
    // tier bit-identical to the interpreter on fixed-point overflow edges, it
    // makes aliasing (RA == RB/RC) follow the exact core implementation.
    int const operation = Operation == TraceArithmetic::Multiply ? LUA_OPMUL
                        : Operation == TraceArithmetic::Divide ? LUA_OPDIV
                        : Operation == TraceArithmetic::Modulo ? LUA_OPMOD
                                                              : LUA_OPIDIV;
    setnvalue(traceBase(state) + GETARG_A(instruction),
              luaO_arith(static_cast<lua_State*>(state->luaState), operation,
                         nvalue(left), nvalue(right)));
    traceAdvance(state);
}

__attribute__((noinline)) void traceMul(N64LuaTraceState* state,
                                         uint32_t instruction) {
    traceArithmetic<TraceArithmetic::Multiply>(state, instruction);
}

__attribute__((noinline)) void traceDiv(N64LuaTraceState* state,
                                         uint32_t instruction) {
    traceArithmetic<TraceArithmetic::Divide>(state, instruction);
}

__attribute__((noinline)) void traceMod(N64LuaTraceState* state,
                                         uint32_t instruction) {
    traceArithmetic<TraceArithmetic::Modulo>(state, instruction);
}

__attribute__((noinline)) void traceIDiv(N64LuaTraceState* state,
                                          uint32_t instruction) {
    traceArithmetic<TraceArithmetic::IntegerDivide>(state, instruction);
}

__attribute__((noinline)) void traceNot(N64LuaTraceState* state,
                                         uint32_t instruction) {
    if (state->bailed) return;
    const TValue* source = traceBase(state) + GETARG_B(instruction);
    setbvalue(traceBase(state) + GETARG_A(instruction), l_isfalse(source));
    traceAdvance(state);
}

__attribute__((noinline)) void traceLoadBool(N64LuaTraceState* state,
                                              uint32_t instruction) {
    if (state->bailed) return;
    setbvalue(traceBase(state) + GETARG_A(instruction),
              GETARG_B(instruction));
    state->pc += GETARG_C(instruction) ? 2 : 1;
}

enum class TraceComparison { Equal, LessThan, LessEqual };

bool traceRawEqual(const TValue* left, const TValue* right, bool* known) {
    *known = true;
    if (ttisnumber(left) && ttisnumber(right))
        return nvalue(left) == nvalue(right);
    if (!ttisequal(left, right)) return false;
    if (ttisnil(left)) return true;
    if (ttisboolean(left)) return bvalue(left) == bvalue(right);
    if (ttislightuserdata(left)) return pvalue(left) == pvalue(right);
    if (ttisshrstring(left)) return rawtsvalue(left) == rawtsvalue(right);
    // Distinct tables/userdata can invoke __eq. Identical objects are always
    // equal without doing so; everything else side-exits to the interpreter.
    if (iscollectable(left) && gcvalue(left) == gcvalue(right)) return true;
    *known = false;
    return false;
}

template <TraceComparison Comparison, bool ExpectedTaken>
TRACE_PIN("compare")
void traceCompare(N64LuaTraceState* state, uint32_t instruction) {
    if (state->bailed) return;
    const TValue* left = traceRK(state, GETARG_B(instruction));
    const TValue* right = traceRK(state, GETARG_C(instruction));
    bool condition = false;
    bool known = true;
    if constexpr (Comparison == TraceComparison::Equal) {
        condition = traceRawEqual(left, right, &known);
    } else {
        if (!ttisnumber(left) || !ttisnumber(right)) {
            known = false;
        } else if constexpr (Comparison == TraceComparison::LessThan) {
            condition = nvalue(left) < nvalue(right);
        } else {
            condition = nvalue(left) <= nvalue(right);
        }
    }
    if (!known || (condition == (GETARG_A(instruction) != 0)) !=
                      ExpectedTaken) {
        state->bailed = 1;
        return;
    }
    const Instruction* pc = state->pc;
    Instruction const jump = pc[1];
    if (GET_OPCODE(jump) != OP_JMP) {
        state->bailed = 1;
        return;
    }
    state->pc = ExpectedTaken ? pc + 2 + GETARG_sBx(jump) : pc + 2;
}

template <bool ExpectedTaken, bool SetValue>
TRACE_PIN("test")
void traceTest(N64LuaTraceState* state, uint32_t instruction) {
    if (state->bailed) return;
    TValue* base = traceBase(state);
    const TValue* value = SetValue ? base + GETARG_B(instruction)
                                   : base + GETARG_A(instruction);
    bool const skip = GETARG_C(instruction) ? l_isfalse(value)
                                            : !l_isfalse(value);
    bool const taken = !skip;
    if (taken != ExpectedTaken) {
        state->bailed = 1;
        return;
    }
    const Instruction* pc = state->pc;
    Instruction const jump = pc[1];
    if (GET_OPCODE(jump) != OP_JMP) {
        state->bailed = 1;
        return;
    }
    if constexpr (SetValue) {
        if (ExpectedTaken)
            traceCopy(base + GETARG_A(instruction), value);
    }
    state->pc = ExpectedTaken ? pc + 2 + GETARG_sBx(jump) : pc + 2;
}

TRACE_PIN("jump")
void traceJump(N64LuaTraceState* state, uint32_t instruction) {
    if (state->bailed) return;
    state->pc += 1 + GETARG_sBx(instruction);
}

TRACE_PIN("settable")
void traceSetTable(N64LuaTraceState* state, uint32_t instruction) {
    if (state->bailed) return;
    TValue* base = traceBase(state);
    TValue* tableValue = base + GETARG_A(instruction);
    const TValue* key = traceRK(state, GETARG_B(instruction));
    const TValue* value = traceRK(state, GETARG_C(instruction));
    if (!ttistable(tableValue)) {
        state->bailed = 1;
        return;
    }
    Table* table = hvalue(tableValue);
    TValue* destination = nullptr;
    if (ttisnumber(key)) {
        int32_t const bits = nvalue(key).bits();
        if ((static_cast<uint32_t>(bits) & 0xffffu) == 0) {
            unsigned int const index = static_cast<unsigned int>(
                (bits >> 16) - 1);
            if (index < static_cast<unsigned int>(table->sizearray) &&
                !ttisnil(&table->array[index]))
                destination = &table->array[index];
        }
    } else if (ttisshrstring(key)) {
        TValue* candidate = const_cast<TValue*>(
            luaH_getstr(table, rawtsvalue(key)));
        if (!ttisnil(candidate)) destination = candidate;
    }
    // A new key can resize or invoke __newindex. Existing array/short-string
    // slots have neither hazard and can be overwritten without allocation.
    if (destination == nullptr) {
        state->bailed = 1;
        return;
    }
    traceCopy(destination, value);
    invalidateTMcache(table);
    luaC_barrierback(static_cast<lua_State*>(state->luaState),
                     obj2gco(table), value);
    traceAdvance(state);
}

TRACE_PIN("forloop")
void traceForLoop(N64LuaTraceState* state, uint32_t instruction) {
    if (state->bailed) return;
    TValue* indexValue = traceBase(state) + GETARG_A(instruction);
    TValue* limitValue = indexValue + 1;
    TValue* stepValue = indexValue + 2;
    if (!ttisnumber(indexValue) || !ttisnumber(limitValue) ||
        !ttisnumber(stepValue)) {
        state->bailed = 1;
        state->repeat = 0;
        return;
    }
    lua_Number const oldIndex = nvalue(indexValue);
    lua_Number const step = nvalue(stepValue);
    lua_Number const index = oldIndex + step;
    lua_Number const limit = nvalue(limitValue);
    bool const positive = lua_Number(0) < step;
    bool const noWrap = positive ? oldIndex <= index : index <= oldIndex;
    bool const inRange = positive ? index <= limit : limit <= index;
    if (noWrap && inRange) {
        setnvalue(indexValue, index);
        setnvalue(indexValue + 3, index);
        state->pc = state->pc + 1 + GETARG_sBx(instruction);
        state->repeat = 1;
    } else {
        traceAdvance(state);
        state->repeat = 0;
    }
}

__attribute__((noinline)) bool tracePsetEnabled() {
#if defined(FAKE08_LUA_TRACE_PSET_OFF)
    return false;
#else
    return true;
#endif
}

TRACE_PIN("fastcall")
void traceFastCall(N64LuaTraceState* state, uint32_t instruction) {
    if (state->bailed) return;
    lua_State* L = static_cast<lua_State*>(state->luaState);
    TValue* function = traceBase(state) + GETARG_A(instruction);
    int const arguments = GETARG_B(instruction);
    int const results = GETARG_C(instruction) - 1;
    // B==0 depends on a prior open-result instruction, which the initial
    // trace subset deliberately excludes. General C/Lua calls can allocate,
    // move the stack, yield or replace CallInfo and must stay interpreted.
    if (!L || arguments == 0 || results > 1 || !ttisfastcf(function)) {
        state->bailed = 1;
        return;
    }
    L->top = function + arguments;
    lua_FastFunction fastFunction = fastfvalue(function);
#if !defined(FAKE08_GFX_RSP_CMDS)
    // Numeric pset is a dominant API call in several render-heavy carts. Its
    // general fast-C wrapper still crosses multiple independently colored
    // text regions, so keep this guarded specialization beside the trace.
    if (tracePsetEnabled() && fastFunction == &pset && results == 0) {
        int const nargs = arguments - 1;
        TValue* args = function + 1;
        if (nargs >= 2 && ttisnumber(args) && ttisnumber(args + 1) &&
            (nargs < 3 || ttisnumber(args + 2))) {
            _graphicsForLuaApi->n64TracePset(
                static_cast<int>(nvalue(args)),
                static_cast<int>(nvalue(args + 1)), nargs >= 3,
                nargs >= 3 ? static_cast<uint8_t>(
                                 static_cast<int>(nvalue(args + 2)))
                           : 0);
            L->top = L->ci->top;
            traceAdvance(state);
            return;
        }
        state->bailed = 1;
        return;
    }
#endif
    int const produced = (*fastFunction)(
        L, function + 1, static_cast<int>(L->top - function) - 1);
    if (results < 0) {
        L->top = function + produced;
    } else {
        if (produced < results) setnilvalue(function);
        L->top = L->ci->top;
    }
    traceAdvance(state);
}

void flushTraceSpriteBatch() {
    if (s_spriteBatchCount != 0) {
        _graphicsForLuaApi->drawSpriteBatch(s_spriteBatch, s_spriteBatchCount);
        s_spriteBatchCount = 0;
    }
}

TRACE_PIN("spritebegin")
void traceSpriteBatchBegin(N64LuaTraceState*, uint32_t) {
    // Traces cannot nest: the admitted fast calls do not invoke Lua. Keep the
    // assertion cheap and recover safely in release builds if that invariant
    // is ever broadened.
    if (s_spriteBatchActive) flushTraceSpriteBatch();
    s_spriteBatchCount = 0;
    s_spriteBatchActive = true;
}

TRACE_PIN("spritecall")
void traceSpriteBatchCall(N64LuaTraceState* state, uint32_t instruction) {
    if (state->bailed) return;
    lua_State* L = static_cast<lua_State*>(state->luaState);
    TValue* function = traceBase(state) + GETARG_A(instruction);
    TValue* args = function + 1;
    if (!L || !s_spriteBatchActive || GETARG_B(instruction) != 4 ||
        GETARG_C(instruction) != 1 || !ttisfastcf(function) ||
        fastfvalue(function) != &spr || !ttisnumber(args) ||
        !ttisnumber(args + 1) || !ttisnumber(args + 2)) {
        state->bailed = 1;
        return;
    }

    int const sprite = static_cast<int>(nvalue(args));
    int const x = static_cast<int>(nvalue(args + 1));
    int const y = static_cast<int>(nvalue(args + 2));
    if (sprite < -32768 || sprite > 32767 || x < -32768 || x > 32767 ||
        y < -32768 || y > 32767) {
        state->bailed = 1;
        return;
    }
    if (s_spriteBatchCount == kSpriteBatchCapacity)
        flushTraceSpriteBatch();
    Graphics::SpriteBatchItem& item = s_spriteBatch[s_spriteBatchCount++];
    item.sprite = static_cast<int16_t>(sprite);
    item.x = static_cast<int16_t>(x);
    item.y = static_cast<int16_t>(y);

    // Match the zero-result fast-call convention. The shared trace epilogue
    // materializes every recorded item before control reaches the interpreter.
    L->top = L->ci->top;
    traceAdvance(state);
}

TRACE_PIN("spriteend")
void traceSpriteBatchEnd(N64LuaTraceState*, uint32_t) {
    if (!s_spriteBatchActive) return;
    flushTraceSpriteBatch();
    s_spriteBatchActive = false;
}

#if !defined(FAKE08_GFX_RSP_CMDS)
/* The hot-loop recorder has already observed the exact fast-C identity. Keep
 * a guard because a cart can overwrite the register between iterations, but
 * skip the generic result-count/call dispatch path for the overwhelmingly
 * common numeric pset shape. */
TRACE_PIN("psetcall")
void tracePsetCall(N64LuaTraceState* state, uint32_t instruction) {
    if (state->bailed) return;
    lua_State* L = static_cast<lua_State*>(state->luaState);
    TValue* function = traceBase(state) + GETARG_A(instruction);
    int const arguments = GETARG_B(instruction);
    int const nargs = arguments - 1;
    TValue* args = function + 1;
    if (!L || GETARG_C(instruction) != 1 || nargs < 2 ||
        !ttisfastcf(function) || fastfvalue(function) != &pset ||
        !ttisnumber(args) || !ttisnumber(args + 1) ||
        (nargs >= 3 && !ttisnumber(args + 2))) {
        state->bailed = 1;
        return;
    }
    L->top = function + arguments;
    _graphicsForLuaApi->n64TracePset(
        static_cast<int>(nvalue(args)), static_cast<int>(nvalue(args + 1)),
        nargs >= 3,
        nargs >= 3 ? static_cast<uint8_t>(static_cast<int>(nvalue(args + 2)))
                   : 0);
    L->top = L->ci->top;
    traceAdvance(state);
}
#endif

TraceHandler handlerFor(OpCode opcode) {
    switch (opcode) {
        case OP_MOVE: return &traceMove;
        case OP_LOADK: return &traceLoadK;
        case OP_LOADBOOL: return &traceLoadBool;
        case OP_GETTABUP: return &traceGetTabUp;
        case OP_GETTABLE: return &traceGetTable;
#if !defined(FAKE08_LUA_TRACE_SETTABLE_OFF)
        case OP_SETTABLE: return &traceSetTable;
#endif
        case OP_ADD: return &traceAdd;
        case OP_SUB: return &traceSub;
#if !defined(FAKE08_LUA_TRACE_ARITH_OFF)
        case OP_MUL: return &traceMul;
        case OP_DIV: return &traceDiv;
        case OP_MOD: return &traceMod;
        case OP_IDIV: return &traceIDiv;
#endif
        case OP_NOT: return &traceNot;
        case OP_CALL: return &traceFastCall;
        case OP_FORLOOP: return &traceForLoop;
        default: return nullptr;
    }
}

bool isSpriteBatchTrace(const unsigned int* instructions,
                        const uintptr_t* fastCallTargets, size_t count) {
    if (s_spriteBatchMode != 1 || fastCallTargets == nullptr) return false;
    uintptr_t const spriteTarget = reinterpret_cast<uintptr_t>(&spr);
    bool sawSprite = false;
    for (size_t i = 0; i < count; ++i) {
        if (GET_OPCODE(instructions[i]) != OP_CALL) continue;
        if (fastCallTargets[i] != spriteTarget ||
            GETARG_B(instructions[i]) != 4 ||
            GETARG_C(instructions[i]) != 1)
            return false;
        sawSprite = true;
    }
    return sawSprite;
}

TraceHandler handlerForInstruction(uint32_t instruction,
                                   uintptr_t fastCallTarget,
                                   bool spriteBatch = false) {
#if !defined(FAKE08_GFX_RSP_CMDS) && \
    !defined(FAKE08_LUA_TRACE_RECORDED_CALLS_OFF)
    if (spriteBatch && GET_OPCODE(instruction) == OP_CALL &&
        fastCallTarget == reinterpret_cast<uintptr_t>(&spr))
        return &traceSpriteBatchCall;
    if (GET_OPCODE(instruction) == OP_CALL && tracePsetEnabled() &&
        fastCallTarget == reinterpret_cast<uintptr_t>(&pset))
        return &tracePsetCall;
#else
    (void)fastCallTarget;
#endif
    return handlerFor(GET_OPCODE(instruction));
}

TraceHandler pathHandlerForInstruction(uint32_t instruction,
                                       const unsigned int* pc,
                                       const unsigned int* nextPc,
                                       uintptr_t fastCallTarget) {
    OpCode const opcode = GET_OPCODE(instruction);
    if (opcode == OP_EQ || opcode == OP_LT || opcode == OP_LE ||
        opcode == OP_TEST || opcode == OP_TESTSET) {
        // JMP A closes upvalues before changing control flow. The initial
        // path tier has no equivalent helper/state update, so only consume
        // the ordinary A==0 branch form.
        if (GET_OPCODE(pc[1]) != OP_JMP || GETARG_A(pc[1]) != 0)
            return nullptr;
        const unsigned int* const target = pc + 2 + GETARG_sBx(pc[1]);
        const unsigned int* const skipped = pc + 2;
        bool const taken = nextPc == target;
        if (!taken && nextPc != skipped) return nullptr;
        if (opcode == OP_EQ)
            return taken ? &traceCompare<TraceComparison::Equal, true>
                         : &traceCompare<TraceComparison::Equal, false>;
        if (opcode == OP_LT)
            return taken ? &traceCompare<TraceComparison::LessThan, true>
                         : &traceCompare<TraceComparison::LessThan, false>;
        if (opcode == OP_LE)
            return taken ? &traceCompare<TraceComparison::LessEqual, true>
                         : &traceCompare<TraceComparison::LessEqual, false>;
        if (opcode == OP_TEST)
            return taken ? &traceTest<true, false>
                         : &traceTest<false, false>;
        return taken ? &traceTest<true, true>
                     : &traceTest<false, true>;
    }
    if (opcode == OP_JMP) {
        if (GETARG_A(instruction) != 0) return nullptr;
        return nextPc == pc + 1 + GETARG_sBx(instruction)
             ? &traceJump : nullptr;
    }
    TraceHandler const handler = handlerForInstruction(
        instruction, fastCallTarget, false);
    if (handler == nullptr) return nullptr;
    if (opcode == OP_LOADBOOL) {
        return nextPc == pc + (GETARG_C(instruction) ? 2 : 1)
             ? handler : nullptr;
    }
    return nextPc == pc + 1 ? handler : nullptr;
}

#if defined(FAKE08_LUA_TRACE_BENCH)
__attribute__((noinline)) void runSwitchTrace(N64LuaTraceState* state,
                                               const unsigned int* instructions,
                                               size_t count) {
    for (size_t i = 0; i < count; ++i) {
        TraceHandler handler = handlerFor(GET_OPCODE(instructions[i]));
        handler(state, instructions[i]);
    }
}

template <typename Runner>
uint32_t benchmarkTrace(Runner runner, N64LuaTraceState* state,
                        const unsigned int* bytecode, size_t count,
                        unsigned rounds) {
    uint32_t const start = TICKS_READ();
    for (unsigned i = 0; i < rounds; ++i) {
        state->pc = bytecode;
        state->bailed = 0;
        runner(state, bytecode, count);
    }
    return TICKS_READ() - start;
}
#endif
}

N64LuaTraceEntry n64_lua_trace_jit_compile(const unsigned int* instructions,
                                           size_t count,
                                           const uintptr_t* fastCallTargets,
                                           const unsigned int* tableHints) {
    bool const spriteBatch =
        isSpriteBatchTrace(instructions, fastCallTargets, count);
    // Validate before advancing the arena. A failed compile must not
    // invalidate any currently callable trace.
    for (size_t i = 0; i < count; ++i) {
        uintptr_t const fastTarget = fastCallTargets ? fastCallTargets[i] : 0;
        if (handlerForInstruction(instructions[i], fastTarget,
                                  spriteBatch) == nullptr)
            return nullptr;
        if (GET_OPCODE(instructions[i]) == OP_FORLOOP) {
            // The initial tier supports a single terminal numeric loop. Its
            // backedge must target the trace head so generated code can chain
            // iterations without returning through the interpreter.
            if (i + 1 != count ||
                GETARG_sBx(instructions[i]) != -static_cast<int>(count))
                return nullptr;
        }
    }
    // Keep entries on separate 32-byte I-cache lines, then append. Rejected
    // or out-of-space compiles leave every published entry callable.
    size_t const blockStart = (s_codeWords + 7) & ~size_t(7);
    size_t const allowance = kTraceFixedAllowanceWords +
                             count * kTraceAllowanceWordsPerOp;
    if (blockStart + allowance > kArenaBytes / sizeof(uint32_t)) return nullptr;

    s_codeWords = blockStart;
    s_guardBranchCount = 0;
    emitTracePrologue();
    if (spriteBatch)
        emitHandlerCall(reinterpret_cast<const void*>(&traceSpriteBatchBegin),
                        0);
    size_t const bodyWord = s_codeWords;
    for (size_t i = 0; i < count; ++i) {
        uint32_t const tableHint = tableHints == nullptr
                                 ? kArrayTableHint : tableHints[i];
        if (!emitInlineOpcode(instructions[i], tableHint)) {
            uintptr_t const fastTarget = fastCallTargets ? fastCallTargets[i] : 0;
            emitHandlerCall(reinterpret_cast<const void*>(
                                handlerForInstruction(instructions[i], fastTarget,
                                                      spriteBatch)),
                            instructions[i]);
            // Native handlers can reject a dynamic type/function identity.
            // Exit immediately: later inline opcodes do not consult bailed and
            // must not commit effects after the first failed instruction.
            emit(encodeLw(kRegT0, kRegS0,
                          offsetof(N64LuaTraceState, bailed)));
            emitGuardNonZero(kRegT0);
        }
        if (GET_OPCODE(instructions[i]) == OP_FORLOOP) {
            // traceForLoop sets repeat only when it committed the numeric
            // index update and rewound pc. Clear it in the branch delay slot,
            // ready for the next iteration or the caller's next invocation.
            emit(encodeLw(kRegT0, kRegS0,
                          offsetof(N64LuaTraceState, repeat)));
            size_t const repeatBne = s_codeWords;
            emit(encodeBne(kRegT0, 0, 0));
            emit(encodeSw(0, kRegS0, offsetof(N64LuaTraceState, repeat)));
            patchBranch(repeatBne, bodyWord);
        }
    }
    // Successful traces skip the bailout store. Every failed guard lands on
    // it and then shares the ordinary ABI epilogue.
    size_t const normalExitBranch = s_codeWords;
    emit(encodeBeq(0, 0, 0));
    emit(0);
    size_t const bailoutWord = s_codeWords;
    emit(encodeAddiu(kRegT0, 0, 1));
    emit(encodeSw(kRegT0, kRegS0, offsetof(N64LuaTraceState, bailed)));
    size_t const cleanupWord = s_codeWords;
    patchBranch(normalExitBranch, cleanupWord);
    for (size_t i = 0; i < s_guardBranchCount; ++i)
        patchBranch(s_guardBranches[i], bailoutWord);
    if (spriteBatch)
        emitHandlerCall(reinterpret_cast<const void*>(&traceSpriteBatchEnd), 0);
    emitTraceEpilogue();
    publish(s_codeArena + blockStart,
            (s_codeWords - blockStart) * sizeof(uint32_t));
    s_lastBlockStart = blockStart;
    s_lastBlockEnd = s_codeWords;
    if (spriteBatch)
        debugf("Lua trace JIT: compiled coarse sprite batch (%lu ops)\n",
               (unsigned long)count);
    return reinterpret_cast<N64LuaTraceEntry>(s_codeArena + blockStart);
}

N64LuaTraceEntry n64_lua_trace_jit_compile_path(
    const N64LuaTracePathOp* operations, size_t count,
    const unsigned int* exitPc) {
    if (operations == nullptr || exitPc == nullptr || count == 0)
        return nullptr;
    for (size_t i = 0; i < count; ++i) {
        const unsigned int* const nextPc = i + 1 < count
                                         ? operations[i + 1].pc : exitPc;
        if (pathHandlerForInstruction(operations[i].instruction,
                                      operations[i].pc, nextPc,
                                      operations[i].fastCallTarget) == nullptr)
            return nullptr;
    }

    size_t const blockStart = (s_codeWords + 7) & ~size_t(7);
    size_t const allowance = kTraceFixedAllowanceWords +
                             count * kTraceAllowanceWordsPerOp;
    if (blockStart + allowance > kArenaBytes / sizeof(uint32_t)) return nullptr;

    s_codeWords = blockStart;
    s_guardBranchCount = 0;
    emitTracePrologue();
    for (size_t i = 0; i < count; ++i) {
        N64LuaTracePathOp const& operation = operations[i];
        const unsigned int* const nextPc = i + 1 < count
                                         ? operations[i + 1].pc : exitPc;
        TraceHandler const handler = pathHandlerForInstruction(
            operation.instruction, operation.pc, nextPc,
            operation.fastCallTarget);
        if (!emitInlineOpcode(operation.instruction, operation.tableHint)) {
            emitHandlerCall(reinterpret_cast<const void*>(handler),
                            operation.instruction);
            emit(encodeLw(kRegT0, kRegS0,
                          offsetof(N64LuaTraceState, bailed)));
            emitGuardNonZero(kRegT0);
        }
    }

    size_t const normalExitBranch = s_codeWords;
    emit(encodeBeq(0, 0, 0));
    emit(0);
    size_t const bailoutWord = s_codeWords;
    emit(encodeAddiu(kRegT0, 0, 1));
    emit(encodeSw(kRegT0, kRegS0, offsetof(N64LuaTraceState, bailed)));
    size_t const cleanupWord = s_codeWords;
    patchBranch(normalExitBranch, cleanupWord);
    for (size_t i = 0; i < s_guardBranchCount; ++i)
        patchBranch(s_guardBranches[i], bailoutWord);
    emitTraceEpilogue();
    publish(s_codeArena + blockStart,
            (s_codeWords - blockStart) * sizeof(uint32_t));
    s_lastBlockStart = blockStart;
    s_lastBlockEnd = s_codeWords;
    return reinterpret_cast<N64LuaTraceEntry>(s_codeArena + blockStart);
}

bool n64_lua_trace_jit_path_profitable(
    const N64LuaTracePathOp* operations, size_t count) {
    if (operations == nullptr || count < 5) return false;
    size_t inlineOps = 0;
    size_t handlerOps = 0;
    for (size_t i = 0; i < count; ++i) {
        switch (GET_OPCODE(operations[i].instruction)) {
            case OP_MOVE:
            case OP_LOADK:
            case OP_ADD:
            case OP_SUB:
                ++inlineOps;
                break;
            case OP_GETTABLE:
            case OP_SETTABLE:
                if (operations[i].tableHint != 0)
                    ++inlineOps;
                else
                    ++handlerOps;
                break;
            case OP_MUL:
            case OP_DIV:
            case OP_MOD:
            case OP_IDIV:
            case OP_CALL:
            case OP_EQ:
            case OP_LT:
            case OP_LE:
            case OP_TEST:
            case OP_TESTSET:
                ++handlerOps;
                break;
            default:
                ++handlerOps;
                break;
        }
    }
    // Function paths pay one sentinel dispatch and one native entry instead
    // of one backedge per whole loop. Require at least two operations that
    // remain in generated code and enough total work to amortize that entry;
    // path variability is handled separately by the VM's bailout ratio.
    return inlineOps >= 2 && inlineOps + handlerOps >= 5;
}

bool n64_lua_trace_jit_discard(N64LuaTraceEntry entry) {
    if (entry != reinterpret_cast<N64LuaTraceEntry>(
                     s_codeArena + s_lastBlockStart) ||
        s_codeWords != s_lastBlockEnd)
        return false;
    s_codeWords = s_lastBlockStart;
    s_lastBlockEnd = s_lastBlockStart;
    return true;
}

bool n64_lua_trace_jit_live_enabled() {
#if defined(FAKE08_LUA_TRACE_EXEC_OFF) || defined(LUA_PROFILE)
    // Generated paths do not enter the interpreter's per-opcode observer.
    // Executing them in a Lua-profile build would under-count exactly the
    // work the tier removed and make both its attribution and timing lie.
    // Use PROFILE_F/PROFILE_N without PROFILE for a timing-only replay A/B.
    return false;
#else
    return true;
#endif
}

bool n64_lua_trace_jit_profitable(const unsigned int* instructions,
                                  const uintptr_t* fastCallTargets,
                                  const unsigned int* tableHints,
                                  size_t count) {
#if !defined(FAKE08_GFX_RSP_CMDS) && \
    !defined(FAKE08_LUA_TRACE_RECORDED_CALLS_OFF)
    if (isSpriteBatchTrace(instructions, fastCallTargets, count)) return true;
    uintptr_t const psetTarget = reinterpret_cast<uintptr_t>(&pset);
    size_t inlineOps = 0;
    size_t handlerOps = 0;
    for (size_t i = 0; i < count; ++i)
        if (fastCallTargets[i] == psetTarget) return true;
    for (size_t i = 0; i < count; ++i) {
        switch (GET_OPCODE(instructions[i])) {
            case OP_MOVE:
            case OP_LOADK:
            case OP_ADD:
            case OP_SUB:
                ++inlineOps;
                break;
            case OP_GETTABLE:
            case OP_SETTABLE:
                if (tableHints != nullptr && tableHints[i])
                    ++inlineOps;
                else
                    ++handlerOps;
                break;
            case OP_CALL:
                // Statically recovered fast-C calls retain a runtime identity
                // guard. Count their native handler crossing honestly; only
                // surrounding generated work can make the trace worthwhile.
                if (fastCallTargets[i] == 0) return false;
                ++handlerOps;
                break;
            case OP_IDIV:
                // Fixed-point integer division routes through floor and is
                // measurably dearer than an ordinary trace handler crossing.
                // Tinyhawk's exactly-2:1 loop regressed 1.6% when this counted
                // as one unit; require one extra native pair to amortize it.
                handlerOps += 2;
                break;
            default:
                ++handlerOps;
                break;
        }
    }
    // One out-of-line FORLOOP/helper call is cheap when at least three body
    // operations remain in generated code. Speculative table shapes deopt on
    // their first failed guard, so this policy cannot tax a cart forever.
    return inlineOps >= 3 && inlineOps >= handlerOps * 2;
#else
    (void)instructions;
    (void)fastCallTargets;
    (void)tableHints;
    (void)count;
#endif
    return false;
}

void n64_lua_trace_jit_reset_arena() {
    s_codeWords = 0;
    s_lastBlockStart = 0;
    s_lastBlockEnd = 0;
    // Keep the data-color pad live under --gc-sections.
#if FAKE08_LUA_TRACE_DATA_PAD > 0
    s_dataLayoutPad[0] = 0;
#endif
}

void n64_lua_trace_jit_init() {
    constexpr uint32_t kSentinel = 0x5a17c0deu;
    s_codeWords = 0;
    emit(encodeLui(kRegV0, kSentinel >> 16));
    emit(encodeOri(kRegV0, kRegV0, kSentinel & 0xffffu));
    emit(encodeJr(kRegRa));
    emit(0); // branch delay slot

    size_t const emittedBytes = s_codeWords * sizeof(uint32_t);
    publish(s_codeArena, emittedBytes);

    using SelfTest = uint32_t (*)();
    uint32_t const result = reinterpret_cast<SelfTest>(s_codeArena)();
    assertf(result == kSentinel,
            "Lua trace JIT cache self-test returned %08lx, expected %08lx",
            (unsigned long)result, (unsigned long)kSentinel);
    // Prove the C-lite execution shape as well: an emitted block holds its
    // context in a callee-save register and calls one native handler per
    // compact operation. This is much closer to a Lua trace than returning a
    // constant, and catches stack/RA/register-contract mistakes immediately.
    s_codeWords = 0;
    emitPrologue();
    emitHandlerCall(reinterpret_cast<const void*>(&selfTestAdd), 7);
    emitHandlerCall(reinterpret_cast<const void*>(&selfTestAdd), 11);
    emitHandlerCall(reinterpret_cast<const void*>(&selfTestAdd), 13);
    emitEpilogue();

    size_t const blockBytes = s_codeWords * sizeof(uint32_t);
    publish(s_codeArena, blockBytes);
    uint32_t accumulator = 0;
    using HandlerBlock = void (*)(uint32_t*);
    reinterpret_cast<HandlerBlock>(s_codeArena)(&accumulator);
    assertf(accumulator == 31,
            "Lua trace JIT handler block returned %lu, expected 31",
            (unsigned long)accumulator);

    // Compile and execute actual Lua bytecodes over TValue storage. This
    // checks operand decoding, RK constants, fixed-point arithmetic, precise
    // pc advancement and generated handler dispatch as one end-to-end unit.
    TValue constants[3];
    TValue stack[5];
    for (TValue& value : stack) setnilvalue(&value);
    setnvalue(&constants[0], lua_Number(7));
    setnvalue(&constants[1], lua_Number(11));
    setnvalue(&constants[2], lua_Number(5));
    const unsigned int bytecode[] = {
        CREATE_ABx(OP_LOADK, 0, 0),
        CREATE_ABx(OP_LOADK, 1, 1),
        CREATE_ABC(OP_ADD, 2, 0, 1),
        CREATE_ABC(OP_MOVE, 3, 2, 0),
        CREATE_ABC(OP_SUB, 4, 3, RKASK(2)),
    };
    N64LuaTraceEntry trace = n64_lua_trace_jit_compile(
        bytecode, sizeof(bytecode) / sizeof(bytecode[0]));
    assertf(trace != nullptr, "Lua trace JIT rejected its core opcode probe");
    N64LuaTraceState state = {
        nullptr, stack, constants, nullptr, bytecode, 0, 0
    };
    trace(&state);
    assertf(!state.bailed && state.pc == bytecode + 5 &&
            ttisnumber(&stack[4]) && nvalue(&stack[4]) == lua_Number(13),
            "Lua trace JIT TValue probe failed at pc %ld (bail %lu)",
            (long)(state.pc - bytecode), (unsigned long)state.bailed);

#if defined(FAKE08_LUA_TRACE_BENCH)
    constexpr unsigned kRounds = 4096;
    auto generatedRunner = [trace](N64LuaTraceState* traceState,
                                   const unsigned int*, size_t) {
        trace(traceState);
    };
    auto switchRunner = [](N64LuaTraceState* traceState,
                           const unsigned int* code, size_t count) {
        runSwitchTrace(traceState, code, count);
    };
    // Warm both paths, then take two alternating samples of each to reduce
    // compulsory I-cache and order bias. This is a shape benchmark, not a
    // shipping profiler; C0 Count ticks are directly comparable as a ratio.
    benchmarkTrace(generatedRunner, &state, bytecode, 5, 64);
    benchmarkTrace(switchRunner, &state, bytecode, 5, 64);
    uint32_t generatedTicks = benchmarkTrace(
        generatedRunner, &state, bytecode, 5, kRounds);
    uint32_t switchTicks = benchmarkTrace(
        switchRunner, &state, bytecode, 5, kRounds);
    uint32_t const generatedTicks2 = benchmarkTrace(
        generatedRunner, &state, bytecode, 5, kRounds);
    uint32_t const switchTicks2 = benchmarkTrace(
        switchRunner, &state, bytecode, 5, kRounds);
    if (generatedTicks2 < generatedTicks) generatedTicks = generatedTicks2;
    if (switchTicks2 < switchTicks) switchTicks = switchTicks2;
    debugf("Lua trace JIT bench: generated=%lu switch=%lu ticks/op (%lu%%)\n",
           (unsigned long)(generatedTicks / (kRounds * 5)),
           (unsigned long)(switchTicks / (kRounds * 5)),
           (unsigned long)(switchTicks ?
               (100ull * generatedTicks) / switchTicks : 0));
#endif

    const unsigned int guardedAdd[] = { CREATE_ABC(OP_ADD, 2, 0, 1) };
    trace = n64_lua_trace_jit_compile(guardedAdd, 1);
    assertf(trace != nullptr, "Lua trace JIT rejected guarded ADD probe");
    N64LuaTraceEntry const guardedTrace = trace;
    setnvalue(&stack[0], lua_Number(7));
    setnilvalue(&stack[1]);
    setnvalue(&stack[2], lua_Number(99));
    state.pc = guardedAdd;
    state.bailed = 0;
    guardedTrace(&state);
    assertf(state.bailed && state.pc == guardedAdd &&
            ttisnumber(&stack[2]) && nvalue(&stack[2]) == lua_Number(99),
            "Lua trace JIT guard did not bail precisely");
#if !defined(FAKE08_LUA_TRACE_ARITH_OFF)
    const unsigned int arithmetic[] = {
        CREATE_ABC(OP_MUL, 2, 0, 1),
        CREATE_ABC(OP_DIV, 3, 0, 1),
        CREATE_ABC(OP_MOD, 4, 0, RKASK(2)),
    };
    setnvalue(&stack[0], lua_Number(12));
    setnvalue(&stack[1], lua_Number(3));
    state.pc = arithmetic;
    state.bailed = 0;
    trace = n64_lua_trace_jit_compile(arithmetic, 3);
    assertf(trace != nullptr, "Lua trace JIT rejected arithmetic probe");
    trace(&state);
    assertf(!state.bailed && state.pc == arithmetic + 3 &&
            nvalue(&stack[2]) == lua_Number(36) &&
            nvalue(&stack[3]) == lua_Number(4) &&
            nvalue(&stack[4]) == lua_Number(2),
            "Lua trace JIT arithmetic probe failed");
#endif

#if !defined(FAKE08_LUA_TRACE_SETTABLE_OFF)
    TValue arraySlot;
    Table table = {};
    setnvalue(&arraySlot, lua_Number(1));
    table.sizearray = 1;
    table.array = &arraySlot;
    sethvalue(nullptr, &stack[0], &table);
    setnvalue(&stack[1], lua_Number(1));
    setnvalue(&stack[2], lua_Number(42));
    const unsigned int existingSet[] = {
        CREATE_ABC(OP_SETTABLE, 0, 1, 2),
    };
    state.pc = existingSet;
    state.bailed = 0;
    trace = n64_lua_trace_jit_compile(existingSet, 1);
    assertf(trace != nullptr, "Lua trace JIT rejected SETTABLE probe");
    trace(&state);
    assertf(!state.bailed && state.pc == existingSet + 1 &&
            nvalue(&arraySlot) == lua_Number(42),
            "Lua trace JIT existing SETTABLE probe failed");
    setnvalue(&stack[1], lua_Number(2));
    state.pc = existingSet;
    state.bailed = 0;
    trace(&state);
    assertf(state.bailed && state.pc == existingSet &&
            nvalue(&arraySlot) == lua_Number(42),
            "Lua trace JIT new-key SETTABLE did not bail precisely");
#endif

    // A recorded entity-field lookup may address a short-string hash node
    // directly. Prove the fast hit, then move the node array as a resize would
    // and require a precise bailout instead of following the stale address.
    TString fieldKey = {};
    fieldKey.tsv.tt = LUA_TSHRSTR;
    Node fieldNode = {};
    Node movedNode = {};
    Table fieldTable = {};
    setsvalue(nullptr, gkey(&fieldNode), &fieldKey);
    setnvalue(gval(&fieldNode), lua_Number(37));
    setnilvalue(gkey(&movedNode));
    setnilvalue(gval(&movedNode));
    fieldTable.node = &fieldNode;
    fieldTable.nodemask = 0;
    sethvalue(nullptr, &stack[0], &fieldTable);
    setsvalue(nullptr, &stack[1], &fieldKey);
    const unsigned int fieldGet[] = {
        CREATE_ABC(OP_GETTABLE, 2, 0, 1),
    };
    N64LuaTracePathOp fieldPath = {
        fieldGet, fieldGet[0], 0, kHashTableHint
    };
    trace = n64_lua_trace_jit_compile_path(
        &fieldPath, 1, fieldGet + 1);
    assertf(trace != nullptr, "Lua function trace rejected hash-field probe");
    state.pc = fieldGet;
    state.bailed = 0;
    trace(&state);
    assertf(!state.bailed && state.pc == fieldGet + 1 &&
            ttisnumber(&stack[2]) && nvalue(&stack[2]) == lua_Number(37),
            "Lua function trace hash-field probe failed");
    fieldTable.node = &movedNode;
    state.pc = fieldGet;
    state.bailed = 0;
    trace(&state);
    assertf(state.bailed && state.pc == fieldGet,
            "Lua function trace stale hash shape did not bail precisely");

    const unsigned int unsupported[] = { CREATE_ABC(OP_POW, 0, 0, 0) };
    assertf(n64_lua_trace_jit_compile(unsupported, 1) == nullptr,
            "Lua trace JIT accepted unsupported POW");
    // A rejected compile validates before touching the arena. Prove that the
    // previous guarded trace remains callable, which the eventual trace cache
    // relies on when a hot span contains an unsupported operation.
    setnilvalue(&stack[1]);
    setnvalue(&stack[2], lua_Number(99));
    state.pc = guardedAdd;
    state.bailed = 0;
    guardedTrace(&state);
    assertf(state.bailed && state.pc == guardedAdd,
            "Lua trace JIT rejection invalidated the prior trace");

    // A terminal FORLOOP must remain inside generated code. Start at a Lua
    // numeric-for body whose prepared index is 1, run through 3, and prove
    // both the body effect and the interpreter-visible exit pc/index state.
    const unsigned int countedLoop[] = {
        CREATE_ABC(OP_ADD, 4, 4, RKASK(0)),
        CREATE_ABx(OP_FORLOOP, 0, MAXARG_sBx - 2),
    };
    setnvalue(&constants[0], lua_Number(1));
    setnvalue(&stack[0], lua_Number(1));
    setnvalue(&stack[1], lua_Number(3));
    setnvalue(&stack[2], lua_Number(1));
    setnvalue(&stack[3], lua_Number(1));
    setnvalue(&stack[4], lua_Number(0));
    trace = n64_lua_trace_jit_compile(countedLoop, 2);
    assertf(trace != nullptr, "Lua trace JIT rejected terminal FORLOOP probe");
    state.pc = countedLoop;
    state.bailed = 0;
    state.repeat = 0;
    trace(&state);
    assertf(!state.bailed && state.pc == countedLoop + 2 &&
            nvalue(&stack[0]) == lua_Number(3) &&
            nvalue(&stack[3]) == lua_Number(3) &&
            nvalue(&stack[4]) == lua_Number(3),
            "Lua trace JIT FORLOOP chaining failed at pc %ld",
            (long)(state.pc - countedLoop));

    // Function paths are non-contiguous: a comparison consumes its following
    // JMP and lands directly on the recorded arm. Prove both the expected arm
    // and a precise side exit when the same function later chooses another.
    const unsigned int guardedPathCode[] = {
        CREATE_ABC(OP_EQ, 1, 0, RKASK(0)),
        CREATE_ABx(OP_JMP, 0, MAXARG_sBx + 1),
        CREATE_ABx(OP_LOADK, 1, 1),
        CREATE_ABC(OP_RETURN, 0, 1, 0),
    };
    N64LuaTracePathOp guardedPath = {
        guardedPathCode, guardedPathCode[0], 0, 0
    };
    trace = n64_lua_trace_jit_compile_path(
        &guardedPath, 1, guardedPathCode + 3);
    assertf(trace != nullptr, "Lua function trace rejected branch probe");
    setnvalue(&constants[0], lua_Number(7));
    setnvalue(&stack[0], lua_Number(7));
    state.pc = guardedPathCode;
    state.bailed = 0;
    trace(&state);
    assertf(!state.bailed && state.pc == guardedPathCode + 3,
            "Lua function trace took wrong recorded branch");
    setnvalue(&stack[0], lua_Number(8));
    state.pc = guardedPathCode;
    state.bailed = 0;
    trace(&state);
    assertf(state.bailed && state.pc == guardedPathCode,
            "Lua function trace branch side exit was imprecise");

    // A nonzero JMP A closes upvalues. Reject both a standalone close-jump
    // and the implicit JMP consumed by a comparison until generated paths
    // explicitly reproduce luaF_close.
    const unsigned int closingJumpCode[] = {
        CREATE_ABx(OP_JMP, 1, MAXARG_sBx),
    };
    N64LuaTracePathOp closingJumpPath = {
        closingJumpCode, closingJumpCode[0], 0, 0
    };
    assertf(n64_lua_trace_jit_compile_path(
                &closingJumpPath, 1, closingJumpCode + 1) == nullptr,
            "Lua function trace accepted an upvalue-closing JMP");
    const unsigned int guardedCloseCode[] = {
        CREATE_ABC(OP_EQ, 1, 0, RKASK(0)),
        CREATE_ABx(OP_JMP, 1, MAXARG_sBx + 1),
        CREATE_ABC(OP_RETURN, 0, 1, 0),
        CREATE_ABC(OP_RETURN, 0, 1, 0),
    };
    N64LuaTracePathOp guardedClosePath = {
        guardedCloseCode, guardedCloseCode[0], 0, 0
    };
    assertf(n64_lua_trace_jit_compile_path(
                &guardedClosePath, 1, guardedCloseCode + 3) == nullptr,
            "Lua function trace consumed an upvalue-closing branch");

    debugf("Lua trace JIT: arena + real bytecodes ok (%lu bytes at %p)\n",
           (unsigned long)kArenaBytes, s_codeArena);

    // Reclaim the self-test bytes. A future trace is published before it can
    // become callable, so stale I-cache contents at the arena head are safe.
    s_codeWords = 0;
}
