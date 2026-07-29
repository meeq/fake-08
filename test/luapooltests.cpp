#include <cstring>
#include <string>
#include <vector>

#include "doctest.h"

#include "luapool.h"

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

// The pattern that motivated the pool: a string grown a byte or three at a
// time, which is how a self-decompressing cart unpacks itself. Every step
// asks for a block slightly larger than the last, and the one just freed is
// slightly too small to serve it -- which is exactly the shape that walks a
// malloc heap upward forever. Measured on device before this existed:
// praxis_fighter_x-2 held 388KB live inside a 6.4MB heap and then died.
static const char kGrowingConcat[] = R"(
  local t = ""
  for i = 1, 6000 do
    t = t .. "ab"
  end
  return #t
)";

namespace {

// Runs a chunk on a pooled state and hands back the pool's own accounting.
// The state is closed first so the numbers describe the whole run, including
// whether everything Lua took was given back.
struct PoolRun {
    LuaPoolStats afterRun;   // sampled with the state still open
    LuaPoolStats afterClose;
    int status;
    lua_Number result;
};

PoolRun runPooled(const char *chunk)
{
    PoolRun run = {};
    LuaPool *pool = fake08_lua_pool_create();
    REQUIRE(pool != nullptr);

    lua_State *L = lua_newstate(fake08_lua_alloc, pool);
    REQUIRE(L != nullptr);
    luaL_openlibs(L);

    run.status = luaL_loadstring(L, chunk);
    if (run.status == 0) {
        run.status = lua_pcall(L, 0, 1, 0);
    }
    if (run.status == 0 && lua_isnumber(L, -1)) {
        run.result = lua_tonumber(L, -1);
    }
    run.afterRun = fake08_lua_pool_stats(pool);

    lua_close(L);
    run.afterClose = fake08_lua_pool_stats(pool);
    fake08_lua_pool_destroy(pool);
    return run;
}

} // namespace

TEST_CASE("a growing-string loop reuses blocks instead of walking the heap") {
    PoolRun run = runPooled(kGrowingConcat);

    REQUIRE(run.status == 0);
    CHECK(run.result == 12000);

    // The loop asks for ~36MB across 6000 allocations on the way to a
    // 12000-byte result. What the pool may hold at its worst moment is the
    // number a fragmentation regression moves: pooling the large classes
    // instead of rounding them measured 1.5MB here. 512KB is the line.
    CHECK(run.afterRun.peakSystemBytes < 512u * 1024u);

    // And the live set really is small, so the bound above is about reuse
    // rather than about the workload being tiny.
    CHECK(run.afterRun.liveBytes < 256u * 1024u);
}

TEST_CASE("the pool gives every block back when the state closes") {
    // This is the check that Lua's osize is being honoured. A block freed into
    // the wrong size class would leave liveBytes drifting away from zero,
    // because the credit on free would not match the debit on allocation.
    PoolRun run = runPooled(R"(
        local keep = {}
        for i = 1, 400 do
          keep[i] = { i, tostring(i), string.rep("x", i * 7) }
        end
        for i = 1, 400, 2 do keep[i] = nil end
        collectgarbage()
        return 1
    )");

    REQUIRE(run.status == 0);
    CHECK(run.afterClose.liveBytes == 0);
    CHECK(run.afterClose.requestedBytes == 0);
    // Spans are held until destroy, so the memory is still ours -- it is the
    // *accounting* that must come back to zero.
    CHECK(run.afterClose.systemBytes > 0);
}

TEST_CASE("a block costs its request plus a header, not a percentage") {
    PoolRun run = runPooled(R"(
        local keep = {}
        for i = 1, 2000 do keep[i] = string.rep("q", i) end
        return #keep
    )");

    REQUIRE(run.status == 0);
    REQUIRE(run.afterRun.requestedBytes > 0);

    // Small classes step by 8 bytes; large ones cost 8 bytes of header plus
    // alignment and nothing else. The size-class rounding this replaced was
    // allowed 12.5% on every large block and measured 1.10x here, so the bound
    // is set where only the old scheme fails it.
    double const ratio = (double)run.afterRun.liveBytes / (double)run.afterRun.requestedBytes;
    CHECK(ratio >= 1.0);
    CHECK(ratio < 1.06);
}

TEST_CASE("a freed block merges with the neighbours on both sides") {
    // The load-bearing mechanism, stated on its own. Fill an arena, hand three
    // adjacent blocks back, and ask for their combined size: only coalescing
    // can serve that out of the same arena, because each hole on its own is a
    // third of the request. Drop either direction of the merge in regionFree
    // and this needs a second arena.
    LuaPool *pool = fake08_lua_pool_create();
    REQUIRE(pool != nullptr);

    // Small relative to the arena grain, so plenty of them land in the first
    // arena whatever that grain is set to.
    size_t const block = 600;
    std::vector<void *> held;
    while (fake08_lua_pool_stats(pool).arenaCount < 2) {
        void *p = fake08_lua_alloc(pool, nullptr, 0, block);
        REQUIRE(p != nullptr);
        held.push_back(p);
        REQUIRE(held.size() < 4000);   // the arena has to fill in bounded time
    }
    REQUIRE(held.size() > 6);

    // Three from the middle, so they are certainly all inside the first arena
    // and certainly adjacent: each allocation splits the front off the one
    // free run the arena had left.
    //
    // Freed middle-last on purpose, so that one call has a free neighbour on
    // each side and has to merge in both directions at once.
    size_t const at = held.size() / 2;
    fake08_lua_alloc(pool, held[at + 2], block, 0);
    fake08_lua_alloc(pool, held[at], block, 0);
    fake08_lua_alloc(pool, held[at + 1], block, 0);

    // Landing on held[at] is the whole assertion: that address is only
    // available to a request this size if all three holes became one run, and
    // it is the merged run rather than the second arena's roomy tail because
    // the search prefers the smallest block that fits. Checking the arena
    // count instead would prove nothing -- the tail could serve this too.
    void *big = fake08_lua_alloc(pool, nullptr, 0, block * 3 - 64);
    REQUIRE(big != nullptr);
    CHECK(big == held[at]);

    fake08_lua_alloc(pool, big, block * 3 - 64, 0);
    for (size_t i = 0; i < held.size(); ++i) {
        if (i < at || i >= at + 3) {
            fake08_lua_alloc(pool, held[i], block, 0);
        }
    }
    CHECK(fake08_lua_pool_stats(pool).liveBytes == 0);
    fake08_lua_pool_destroy(pool);
}

TEST_CASE("blocks too large to arena still round-trip") {
    // Past a quarter megabyte a block gets its own malloc rather than being
    // carved out of an arena, so it takes the one path that has no physical
    // neighbours to merge with. A desktop build must not corrupt its heap
    // there, and both sides of the boundary have to agree on the size or the
    // free path charges the wrong amount back.
    LuaPool *pool = fake08_lua_pool_create();
    REQUIRE(pool != nullptr);

    size_t const huge = 17u * 1024u * 1024u;
    void *p = fake08_lua_alloc(pool, nullptr, 0, huge);
    REQUIRE(p != nullptr);
    CHECK(fake08_lua_pool_stats(pool).directBlocks == 1);

    ((char *)p)[0] = 'a';
    ((char *)p)[huge - 1] = 'z';

    // Shrinking all the way back into the pooled regime must copy the data.
    void *small = fake08_lua_alloc(pool, p, huge, 64);
    REQUIRE(small != nullptr);
    CHECK(((char *)small)[0] == 'a');
    CHECK(fake08_lua_pool_stats(pool).directBlocks == 0);

    fake08_lua_alloc(pool, small, 64, 0);
    CHECK(fake08_lua_pool_stats(pool).liveBytes == 0);
    CHECK(fake08_lua_pool_stats(pool).systemBytes > 0);   // the span remains
    fake08_lua_pool_destroy(pool);
}

TEST_CASE("a large block grows into the free space above it") {
    // Lua grows tables and stacks by reallocating, and the block above a
    // freshly-carved one is the rest of the arena, so that growth should cost
    // no copy at all. This is the counterpart to the merge test: the same
    // physical adjacency, used on the allocate side.
    LuaPool *pool = fake08_lua_pool_create();
    REQUIRE(pool != nullptr);

    void *p = fake08_lua_alloc(pool, nullptr, 0, 300);
    REQUIRE(p != nullptr);
    memset(p, 0x5a, 300);

    void *same = fake08_lua_alloc(pool, p, 300, 4000);
    CHECK(same == p);                              // absorbed the space above
    CHECK(((unsigned char *)same)[299] == 0x5a);
    CHECK(fake08_lua_pool_stats(pool).arenaCount == 1);

    // Shrinking hands the tail back, and the block stays put.
    void *shrunk = fake08_lua_alloc(pool, same, 4000, 320);
    CHECK(shrunk == p);
    CHECK(((unsigned char *)shrunk)[299] == 0x5a);
    CHECK(fake08_lua_pool_stats(pool).liveBytes < 400);

    // A block walled in by a live neighbour has to move instead.
    void *wall = fake08_lua_alloc(pool, nullptr, 0, 512);
    REQUIRE(wall != nullptr);
    void *moved = fake08_lua_alloc(pool, shrunk, 320, 5000);
    REQUIRE(moved != nullptr);
    CHECK(moved != shrunk);
    CHECK(((unsigned char *)moved)[299] == 0x5a);

    fake08_lua_alloc(pool, moved, 5000, 0);
    fake08_lua_alloc(pool, wall, 512, 0);
    CHECK(fake08_lua_pool_stats(pool).liveBytes == 0);
    fake08_lua_pool_destroy(pool);
}

TEST_CASE("a resize inside one size class keeps the same block") {
    LuaPool *pool = fake08_lua_pool_create();
    REQUIRE(pool != nullptr);

    // 100 and 104 both round to the 104-byte class, so Lua's incremental
    // growth of a stack or an array part costs nothing at all here.
    void *p = fake08_lua_alloc(pool, nullptr, 0, 100);
    REQUIRE(p != nullptr);
    void *q = fake08_lua_alloc(pool, p, 100, 104);
    CHECK(q == p);

    // 105 crosses into the next class and must move.
    void *r = fake08_lua_alloc(pool, q, 104, 105);
    REQUIRE(r != nullptr);
    CHECK(r != q);

    fake08_lua_alloc(pool, r, 105, 0);
    CHECK(fake08_lua_pool_stats(pool).liveBytes == 0);
    fake08_lua_pool_destroy(pool);
}

TEST_CASE("every size class returns a block big enough and aligned") {
    LuaPool *pool = fake08_lua_pool_create();
    REQUIRE(pool != nullptr);

    // Walk sizes across the whole ladder, including both sides of each
    // boundary, and prove each block can hold what was asked for by writing
    // its last byte. A class-size-too-small bug corrupts the next block, which
    // the round-trip check at the end then catches.
    std::vector<size_t> sizes;
    for (size_t n = 1; n <= 512; ++n) {
        sizes.push_back(n);
    }
    for (size_t n = 512; n <= 1u << 20; n = n + n / 5 + 1) {
        sizes.push_back(n);
        sizes.push_back(n + 1);
    }

    std::vector<void *> held;
    for (size_t n : sizes) {
        void *p = fake08_lua_alloc(pool, nullptr, 0, n);
        REQUIRE(p != nullptr);
        CHECK(((uintptr_t)p & 7u) == 0);
        memset(p, 0xa5, n);
        held.push_back(p);
    }
    for (size_t i = 0; i < held.size(); ++i) {
        unsigned char const *b = (unsigned char *)held[i];
        CHECK(b[0] == 0xa5);
        CHECK(b[sizes[i] - 1] == 0xa5);
    }
    for (size_t i = 0; i < held.size(); ++i) {
        fake08_lua_alloc(pool, held[i], sizes[i], 0);
    }
    CHECK(fake08_lua_pool_stats(pool).liveBytes == 0);
    fake08_lua_pool_destroy(pool);
}

TEST_CASE("an arena that empties out goes back to malloc") {
    // A region that only ever grows is a high-water mark that never recedes.
    // A cart that unpacks itself at load and then plays quietly would hold its
    // whole unpacking footprint for the rest of the session, which is most of
    // what made the original bug fatal rather than merely untidy.
    //
    // One arena is always kept. The pathological workload lives inside a
    // single arena, and handing that one back the instant it drains would mean
    // asking malloc for it again immediately, over and over.
    LuaPool *pool = fake08_lua_pool_create();
    REQUIRE(pool != nullptr);

    size_t const block = 4000;
    std::vector<void *> held;
    while (fake08_lua_pool_stats(pool).arenaCount < 3) {
        void *p = fake08_lua_alloc(pool, nullptr, 0, block);
        REQUIRE(p != nullptr);
        held.push_back(p);
        REQUIRE(held.size() < 2000);
    }
    size_t const busyBytes = fake08_lua_pool_stats(pool).systemBytes;

    for (size_t i = 0; i < held.size(); ++i) {
        fake08_lua_alloc(pool, held[i], block, 0);
    }

    LuaPoolStats const s = fake08_lua_pool_stats(pool);
    CHECK(s.liveBytes == 0);
    CHECK(s.arenaCount == 1);
    CHECK(s.systemBytes < busyBytes);
    fake08_lua_pool_destroy(pool);
}

TEST_CASE("a monotone-growing sequence costs linear space, not quadratic") {
    // The anti-fragmentation property itself, stated as the thing that
    // actually matters and without any reference to what malloc does with it.
    //
    // This is the exact shape of `t = t .. c`: allocate the next generation,
    // then drop the previous one, forever, with every request bigger than
    // every block ever freed. No fitting allocator can serve request k+1 out
    // of the k-sized hole beside it, so if the holes cannot merge the
    // footprint is the *sum* of every generation. Here that sum is ~37MB on
    // the way to a 12KB result.
    //
    // Because Lua owns these arenas outright, the holes are adjacent and do
    // merge, and the run behind the write head stays larger than the next
    // request. The footprint should therefore track the largest generation,
    // not the sum of all of them.
    LuaPool *pool = fake08_lua_pool_create();
    REQUIRE(pool != nullptr);

    size_t asked = 0;
    void *cur = nullptr;
    size_t curSize = 0;
    for (size_t n = 300; n < 12300; n += 2) {
        void *p = fake08_lua_alloc(pool, nullptr, 0, n);
        REQUIRE(p != nullptr);
        asked += n;
        // Lua builds the new string before the old one becomes garbage, so the
        // two are briefly live together. Freeing after allocating is what
        // makes the next request unservable by the block it is about to get.
        if (cur != nullptr) {
            fake08_lua_alloc(pool, cur, curSize, 0);
        }
        cur = p;
        curSize = n;
    }
    fake08_lua_alloc(pool, cur, curSize, 0);

    LuaPoolStats const s = fake08_lua_pool_stats(pool);
    CHECK(asked > 30u * 1024u * 1024u);          // the quadratic total
    CHECK(s.peakSystemBytes < 512u * 1024u);     // what it actually cost
    CHECK(s.liveBytes == 0);
    fake08_lua_pool_destroy(pool);
}
