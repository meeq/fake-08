#pragma once

#include <cstddef>

// A size-class pool standing between Lua and the C allocator.
//
// Why this exists: FAKE-08 on N64 could not run carts that build a string by
// repeated concatenation, which is exactly what a self-decompressing cart does
// (`t ..= c` per output byte). Every iteration asks for a block one to three
// bytes larger than the last, and the block just released is always slightly
// too small to answer the next request, so newlib's malloc walks the break
// upward and never reuses anything. Measured on praxis_fighter_x-2: Lua held
// 388KB live while malloc had taken 6.4MB from the system, and the largest
// block it could still hand out was under 16KB. The cart died with 6.3MB free.
//
// The fix is to stop showing the C allocator a chaotic size distribution.
// Requests are rounded up to one of ~150 size classes and served from
// per-class free lists, so the 1000-byte block a concatenation frees is
// exactly the block its 1003-byte successor takes. The allocator underneath
// then only ever sees whole spans, all identical per class.
//
// Rounding costs at most 12.5% of a large block and 8 bytes of a small one.
// That is the trade: bounded internal waste in exchange for no external
// fragmentation at all.
//
// Only the small classes are actually pooled. Blocks over 256 bytes are
// rounded and handed to malloc, because a pool never gives a block back and a
// workload that walks a size range strands a few in every class it passes --
// permanently. Rounding alone is enough up there: it turns a run of one-off
// sizes into repeated requests for one size, which malloc answers out of the
// block it was just handed back.
struct LuaPool;

LuaPool *fake08_lua_pool_create();

// Frees every span. Call only after lua_close() has returned the objects.
void fake08_lua_pool_destroy(LuaPool *pool);

// A lua_Alloc. Pass the pool as lua_newstate's `ud`.
//
// Note osize is only a size when ptr is non-null; Lua passes a type tag there
// for fresh allocations, so this never reads it in that case.
void *fake08_lua_alloc(void *ud, void *ptr, size_t osize, size_t nsize);

struct LuaPoolStats {
    size_t systemBytes;     // taken from malloc and still held
    size_t peakSystemBytes; // the high-water of the above
    size_t liveBytes;     // rounded size of the blocks Lua is holding
    size_t requestedBytes;// what Lua asked for, before rounding
    size_t spanCount;     // spans carved for the pooled small classes
    size_t directBlocks;  // blocks over 256 bytes, rounded and left to malloc
};

LuaPoolStats fake08_lua_pool_stats(const LuaPool *pool);
