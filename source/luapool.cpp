#include "luapool.h"

#include <cstdlib>
#include <cstring>

namespace {

// Two regimes, because the two failure modes are different.
//
// Up to 256 bytes -- nearly every Lua object -- blocks come from per-class
// free lists carved out of spans. Sizes step by 8, so the rounding is almost
// exact, and the win is that malloc never sees the churn at all: its 8-to-16
// bytes of per-block bookkeeping would otherwise be most of a 24-byte Node.
//
// Above 256 the size is rounded to a class and handed straight to malloc.
// Pooling those too was the obvious thing and it was wrong: a workload that
// walks a size range leaves a few blocks behind in every class it passes
// through, and since a pool never returns a block, that residue is permanent.
// Measured on the growing-string test, pooling everything held 1.5MB where
// this holds a fraction of it. Rounding alone is enough up here, because it
// turns 512 consecutive one-off sizes into 512 requests for the *same* size,
// which malloc answers out of the block it was just handed back.
constexpr size_t kSmallMax = 256;
constexpr int kSmallClasses = (int)(kSmallMax / 8);   // 8..256, indices 1..32

// Eight steps per power of two above that: a block is never more than an
// eighth larger than the request. Octave 8 is the 256..512 range; the ladder
// stops at 16MB, past which the size is used as-is (nothing on a console with
// 8MB of RAM gets there, but a desktop build must not corrupt itself).
constexpr int kFirstOctave = 8;
constexpr int kLastOctave = 23;
constexpr size_t kMaxClassed = (size_t)1 << (kLastOctave + 1);

// A hot small class carves up to this much at a time, so 24-byte blocks cost
// one malloc per 340 objects rather than one per object.
constexpr size_t kSpanTarget = 8192;

// A class's first span is only this big and doubles on each refill. Seeding
// every class at kSpanTarget wastes 8KB on each one a workload touches once.
constexpr size_t kSpanSeed = 256;

// Sized so the payload keeps the 8-byte alignment Lua's value union needs.
union SpanHeader {
    SpanHeader *next;
    double align_;
};

// Free-list index for a request small enough to pool, else 0.
inline int smallClassOf(size_t n)
{
    return (n != 0 && n <= kSmallMax) ? (int)((n + 7) >> 3) : 0;
}

inline size_t smallClassSize(int cls)
{
    return (size_t)cls * 8;
}

// The size actually asked of malloc for a request too big to pool.
size_t roundLarge(size_t n)
{
    if (n > kMaxClassed) {
        return n;
    }
    // Callers only reach here when smallClassOf said no, so n is above
    // kSmallMax. The floor is not defensive dressing: `n - base` below is
    // unsigned, and a zero would wrap it into a multi-gigabyte request.
    if (n <= kSmallMax) {
        return kSmallMax;
    }
    // 2^oct < n <= 2^(oct+1). The VR4300 is MIPS III and has no clz, and this
    // only runs for allocations over 256 bytes, so a walk beats whatever
    // libgcc would substitute.
    int oct = kFirstOctave;
    while (((size_t)1 << (oct + 1)) < n) {
        ++oct;
    }
    // Shifts, not a divide by `step`: this runs on both the allocate and the
    // free path, and the VR4300's hardware divide is ~37 cycles with an mflo
    // stall behind it.
    size_t const base = (size_t)1 << oct;
    int const shift = oct - 3;
    size_t const step = (size_t)1 << shift;
    return base + (((n - base + step - 1) >> shift) << shift);
}

} // namespace

struct LuaPool {
    void *freeList[kSmallClasses + 1];
    // Blocks the next span for this class should hold; doubles per refill.
    unsigned int spanBlocks[kSmallClasses + 1];
    SpanHeader *spans;
    size_t systemBytes;
    size_t peakSystemBytes;
    size_t liveBytes;
    size_t requestedBytes;
    size_t spanCount;
    size_t directBlocks;
};

namespace {

// The high-water is the number that matters: on device it is what the C
// allocator had to take from the system, and it is what a fragmentation
// regression would move. systemBytes alone reads low, because a direct block
// is handed straight back on free.
inline void notePeak(LuaPool *pool)
{
    if (pool->systemBytes > pool->peakSystemBytes) {
        pool->peakSystemBytes = pool->systemBytes;
    }
}

// Pulls one span from malloc and threads its blocks onto the class's free
// list. Spans are the only thing malloc sees from the small regime, and they
// come in a handful of distinct sizes.
bool growClass(LuaPool *pool, int cls)
{
    size_t const blockSize = smallClassSize(cls);
    size_t const maxPerSpan = kSpanTarget / blockSize;
    size_t perSpan = pool->spanBlocks[cls];
    if (perSpan == 0) {
        perSpan = kSpanSeed / blockSize;
        if (perSpan == 0) {
            perSpan = 1;
        }
    }
    if (perSpan > maxPerSpan) {
        perSpan = maxPerSpan;
    }
    size_t const bytes = sizeof(SpanHeader) + perSpan * blockSize;

    SpanHeader *span = (SpanHeader *)malloc(bytes);
    if (span == nullptr) {
        return false;
    }
    span->next = pool->spans;
    pool->spans = span;
    pool->systemBytes += bytes;
    notePeak(pool);
    pool->spanCount++;
    pool->spanBlocks[cls] =
        (unsigned int)(perSpan * 2 > maxPerSpan ? maxPerSpan : perSpan * 2);

    char *p = (char *)span + sizeof(SpanHeader);
    for (size_t i = 0; i < perSpan; ++i) {
        void *block = p + i * blockSize;
        *(void **)block = pool->freeList[cls];
        pool->freeList[cls] = block;
    }
    return true;
}

// Releases a block whose size Lua reported as osize. Which regime it belongs
// to follows from that size alone, so no per-block header is needed -- Lua
// guarantees osize is the size the block was allocated with, and the
// liveBytes-returns-to-zero test in test/luapooltests.cpp is what holds that
// guarantee honest.
void release(LuaPool *pool, void *ptr, size_t osize)
{
    int const cls = smallClassOf(osize);
    if (cls != 0) {
        *(void **)ptr = pool->freeList[cls];
        pool->freeList[cls] = ptr;
        pool->liveBytes -= smallClassSize(cls);
    } else {
        size_t const bytes = roundLarge(osize);
        pool->systemBytes -= bytes;
        pool->liveBytes -= bytes;
        pool->directBlocks--;
        free(ptr);
    }
}

} // namespace

LuaPool *fake08_lua_pool_create()
{
    return (LuaPool *)calloc(1, sizeof(LuaPool));
}

void fake08_lua_pool_destroy(LuaPool *pool)
{
    if (pool == nullptr) {
        return;
    }
    SpanHeader *span = pool->spans;
    while (span != nullptr) {
        SpanHeader *next = span->next;
        free(span);
        span = next;
    }
    free(pool);
}

void *fake08_lua_alloc(void *ud, void *ptr, size_t osize, size_t nsize)
{
    LuaPool *pool = (LuaPool *)ud;

    if (nsize == 0) {
        if (ptr != nullptr) {
            pool->requestedBytes -= osize;
            release(pool, ptr, osize);
        }
        return nullptr;
    }

    // osize is a type tag rather than a size when ptr is null, so it is only
    // ever read as a size for a block that actually exists.
    int const newCls = smallClassOf(nsize);
    if (ptr != nullptr) {
        int const oldCls = smallClassOf(osize);
        // A resize that lands in the same class is not an allocation at all,
        // which covers most of Lua's incremental stack and array growth.
        if (oldCls != 0 && oldCls == newCls) {
            pool->requestedBytes += nsize - osize;
            return ptr;
        }
        if (oldCls == 0 && newCls == 0) {
            size_t const oldBytes = roundLarge(osize);
            size_t const newBytes = roundLarge(nsize);
            if (oldBytes == newBytes) {
                pool->requestedBytes += nsize - osize;
                return ptr;
            }
            void *grown = realloc(ptr, newBytes);
            if (grown == nullptr) {
                return nullptr;
            }
            pool->systemBytes += newBytes - oldBytes;
            notePeak(pool);
            pool->liveBytes += newBytes - oldBytes;
            pool->requestedBytes += nsize - osize;
            return grown;
        }
    }

    void *fresh;
    if (newCls != 0) {
        if (pool->freeList[newCls] == nullptr && !growClass(pool, newCls)) {
            return nullptr;
        }
        fresh = pool->freeList[newCls];
        pool->freeList[newCls] = *(void **)fresh;
        pool->liveBytes += smallClassSize(newCls);
    } else {
        size_t const bytes = roundLarge(nsize);
        fresh = malloc(bytes);
        if (fresh == nullptr) {
            return nullptr;
        }
        pool->systemBytes += bytes;
        notePeak(pool);
        pool->liveBytes += bytes;
        pool->directBlocks++;
    }

    if (ptr != nullptr) {
        memcpy(fresh, ptr, osize < nsize ? osize : nsize);
        release(pool, ptr, osize);
        pool->requestedBytes -= osize;
    }
    pool->requestedBytes += nsize;
    return fresh;
}

LuaPoolStats fake08_lua_pool_stats(const LuaPool *pool)
{
    LuaPoolStats s = {};
    if (pool != nullptr) {
        s.systemBytes = pool->systemBytes;
        s.peakSystemBytes = pool->peakSystemBytes;
        s.liveBytes = pool->liveBytes;
        s.requestedBytes = pool->requestedBytes;
        s.spanCount = pool->spanCount;
        s.directBlocks = pool->directBlocks;
    }
    return s;
}
