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
// The fix is to stop making Lua share an address space with everything else.
// Fragmentation here is not a defect in newlib's malloc -- that is dlmalloc,
// and it bins and coalesces perfectly well. It is two populations with
// different lifetimes and size distributions interleaving: the cart loader's
// 50KB objects land between Lua's leftovers and Lua's leftovers land between
// them, so neither one's holes can ever merge.
//
// So Lua gets rooms of its own, one shape per regime:
//
//   up to 256 bytes -- per-class free lists carved out of spans. Lua allocates
//   a small set of fixed shapes over and over down here (nodes, TValues, short
//   strings), which is the textbook case for a slab, and it keeps malloc's
//   8-to-16 bytes of per-block bookkeeping off a 24-byte Node.
//
//   above 256 bytes -- arenas carved by a boundary-tag allocator, so a freed
//   block merges with its physical neighbours. No size classes and no
//   rounding: a block costs its request plus an 8-byte header.
//
// The growing-string pattern then cures itself, by arithmetic rather than by
// cleverness. With nothing foreign interleaved, each abandoned generation is
// adjacent to the ones before it and merges with them, so behind the write
// head sits one free run holding the sum of several previous generations --
// always comfortably larger than the next one. Peak footprint falls from
// quadratic to linear, and nothing outside Lua pays anything.
//
// This replaced a scheme that rounded large requests onto ~150 size classes.
// That also fixed praxis, for a narrower reason (repeated sizes are ones
// malloc can answer out of the block it just took back), but it charged every
// large allocation up to 12.5% and did nothing about the interleaving, since
// rounded blocks still went into the shared heap. Measured on device against
// praxis_fighter_x-2, three builds run side by side:
//
//                          rounding      arenas
//     heap taken            3.14 MB     3.59 MB      +14%
//     free holes                216          30
//     average hole            288 B      2452 B      8.5x
//     Lua blocks loose
//       in the shared heap       408           0
//
// So the arenas cost 14% more reserved memory and buy back an average free
// block 8.5 times larger. That is the trade, and it is the right way round:
// 288 bytes is too small to serve almost any request, so under the old scheme
// a large allocation had to extend the heap however much was free -- which is
// the original bug, still present, just no longer fatal. Total footprint is
// demand; hole size is whether the next allocation can be served at all.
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
    size_t liveBytes;     // block size of what Lua is holding, headers included
    size_t requestedBytes;// what Lua asked for, before headers and alignment
    size_t spanCount;     // spans carved for the pooled small classes
    size_t arenaCount;    // arenas carved for the large regime
    size_t directBlocks;  // blocks too large to arena, left to malloc
};

LuaPoolStats fake08_lua_pool_stats(const LuaPool *pool);
