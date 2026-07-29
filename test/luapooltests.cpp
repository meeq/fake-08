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

TEST_CASE("rounding waste stays inside the size-class ladder's bound") {
    PoolRun run = runPooled(R"(
        local keep = {}
        for i = 1, 2000 do keep[i] = string.rep("q", i) end
        return #keep
    )");

    REQUIRE(run.status == 0);
    REQUIRE(run.afterRun.requestedBytes > 0);

    // Small classes step by 8 bytes and large ones by an eighth, so no block
    // is more than 12.5% larger than asked for -- plus 8 bytes on the small
    // ones, which dominates for tiny objects. 1.5x leaves room for that and
    // for the free blocks a span carries.
    double const ratio = (double)run.afterRun.liveBytes / (double)run.afterRun.requestedBytes;
    CHECK(ratio >= 1.0);
    CHECK(ratio < 1.5);
}

TEST_CASE("blocks past the size-class ladder still round-trip") {
    // Past 16MB the size is used unrounded. Nothing on a console with 8MB of
    // RAM reaches that, but a desktop build must not corrupt its heap, and
    // both sides of the boundary have to agree on the size or the free path
    // charges the wrong amount back.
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

TEST_CASE("a large block is grown in place while it stays in one class") {
    // 300 and 320 both round to 320, so Lua's buffer growth costs nothing;
    // 321 crosses into 352 and has to move. This is the path that made the
    // difference on device -- a cart decompressing itself walks it thousands
    // of times.
    LuaPool *pool = fake08_lua_pool_create();
    REQUIRE(pool != nullptr);

    void *p = fake08_lua_alloc(pool, nullptr, 0, 300);
    REQUIRE(p != nullptr);
    memset(p, 0x5a, 300);
    CHECK(fake08_lua_pool_stats(pool).liveBytes == 320);

    void *same = fake08_lua_alloc(pool, p, 300, 320);
    CHECK(same == p);
    CHECK(fake08_lua_pool_stats(pool).liveBytes == 320);

    void *moved = fake08_lua_alloc(pool, same, 320, 321);
    REQUIRE(moved != nullptr);
    CHECK(((unsigned char *)moved)[299] == 0x5a);
    CHECK(fake08_lua_pool_stats(pool).liveBytes == 352);

    fake08_lua_alloc(pool, moved, 321, 0);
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

TEST_CASE("nearby large sizes collapse onto one block size") {
    // This is the anti-fragmentation property itself, stated without any
    // reference to what malloc does with it: a run of one-off request sizes
    // has to become a much shorter run of repeated block sizes, because a
    // repeated size is one malloc can answer from the block it just took
    // back. Dropping the rounding leaves every request its own size again,
    // which is the original bug.
    LuaPool *pool = fake08_lua_pool_create();
    REQUIRE(pool != nullptr);

    // 4096..8192 is one octave, so eight steps and no more.
    std::vector<size_t> blockSizes;
    for (size_t n = 4097; n <= 8192; ++n) {
        void *p = fake08_lua_alloc(pool, nullptr, 0, n);
        REQUIRE(p != nullptr);
        size_t const block = fake08_lua_pool_stats(pool).liveBytes;
        CHECK(block >= n);
        if (blockSizes.empty() || blockSizes.back() != block) {
            blockSizes.push_back(block);
        }
        fake08_lua_alloc(pool, p, n, 0);
    }
    CHECK(blockSizes.size() == 8);
    CHECK(blockSizes.front() == 4608);
    CHECK(blockSizes.back() == 8192);

    // And the same holds for the concatenation shape that started all this:
    // 6000 growing sizes must not produce 6000 distinct block sizes.
    size_t distinct = 0, previous = 0;
    for (size_t n = 300; n < 12300; n += 2) {
        void *p = fake08_lua_alloc(pool, nullptr, 0, n);
        REQUIRE(p != nullptr);
        size_t const block = fake08_lua_pool_stats(pool).liveBytes;
        if (block != previous) {
            distinct++;
            previous = block;
        }
        fake08_lua_alloc(pool, p, n, 0);
    }
    CHECK(distinct <= 48);

    CHECK(fake08_lua_pool_stats(pool).liveBytes == 0);
    fake08_lua_pool_destroy(pool);
}
