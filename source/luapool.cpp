#include "luapool.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace {

// Two regimes, because the two failure modes are different.
//
// Up to 256 bytes -- nearly every Lua object -- blocks come from per-class
// free lists carved out of spans. Sizes step by 8, so the rounding is almost
// exact, and the win is that malloc never sees the churn at all: its 8-to-16
// bytes of per-block bookkeeping would otherwise be most of a 24-byte Node.
// Lua allocates a small set of fixed shapes over and over down here, which is
// the textbook case for a slab.
//
// Above 256 there are no classes at all. Blocks are carved out of arenas that
// belong to Lua alone, with boundary tags so a freed block merges with its
// physical neighbours. See kArenaMin for why that ownership is the whole
// point, and why the size rounding this code used to do was the wrong shape.
constexpr size_t kSmallMax = 256;
constexpr int kSmallClasses = (int)(kSmallMax / 8);   // 8..256, indices 1..32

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


// ---------------------------------------------------------------------------
// The region: arenas that only Lua allocates from.
//
// The pathology this exists for is a cart decompressing itself with
// `t = t .. c`. Lua strings are immutable, so every iteration builds a whole
// new string one byte longer than the last (luaV_concat -> luaS_newlstr ->
// luaC_newobj, always a fresh object, never a resize). The block just freed is
// therefore always a byte or two too small to serve the next request, and no
// fitting allocator on earth can hand you 901 bytes out of a 900-byte hole.
// Every request falls through to the end of the heap and extends it, so a
// 12KB result costs O(n^2) address space on the way there. Measured on device
// before any of this existed: praxis_fighter_x-2 held 388KB live inside a
// 6.4MB heap and then died with 6.3MB free and no block over 16KB.
//
// What makes that fatal rather than merely wasteful is that Lua's churn shares
// an address space with the rest of the program. The cart loader's 50KB
// objects land between Lua's leftovers and Lua's leftovers land between them,
// so neither population's holes can merge. That is the whole disease:
// fragmentation is two crowds with different lifetimes in one room, not a
// defect in newlib's malloc, which is dlmalloc and is fine.
//
// Given a room of its own the pattern cures itself, and the reason is
// arithmetic rather than cleverness. With nothing foreign interleaved, each
// freed generation is physically adjacent to the ones before it and merges
// with them, so behind the write head sits a single free run holding the sum
// of several previous generations -- and a sum of earlier generations is
// comfortably larger than the next one. First fit finds it, splits it, and the
// arena stops growing. Peak footprint falls from quadratic to linear with no
// size rounding and so no waste on anyone else's allocations.
//
// This replaced a size-class rounding scheme that also fixed praxis. Rounding
// worked for a narrower reason (it turned a run of one-off sizes into repeated
// requests for one size, which malloc answers out of the block it just took
// back) and it charged every large allocation in the program up to 12.5% to do
// it, while doing nothing at all about the two-crowds problem, because rounded
// blocks still went into the shared heap.

constexpr size_t kAlign = 8;

inline size_t alignUp(size_t n)
{
    return (n + (kAlign - 1)) & ~(kAlign - 1);
}

// Low bits of BlockHeader::size. Sizes are always multiples of 8, so two bits
// are free.
constexpr uint32_t kInUse = 1u;
// Set on a block that came straight from malloc rather than out of an arena,
// so free knows to hand it back rather than merge it into neighbours it does
// not have. This is what lets the free path work off the header alone instead
// of trusting Lua's osize to reproduce the allocate path's branch.
constexpr uint32_t kDirect = 2u;
constexpr uint32_t kFlagMask = 3u;

struct BlockHeader {
    // Total bytes of this block including the header, plus the flags above.
    uint32_t size;
    // Total bytes of the physically previous block in this arena, or 0 when
    // this is the arena's first block. Backward coalescing needs to find that
    // neighbour's header without a footer on every block.
    uint32_t prevSize;
};

// A free block threads the list through its own payload, so an idle block
// costs no bookkeeping anywhere else. Every region block is over 256 bytes,
// so there is always room.
struct FreeLinks {
    BlockHeader *next;
    BlockHeader *prev;
};

constexpr size_t kBlockHeader = sizeof(BlockHeader);

// The smallest block worth existing: header plus somewhere to keep the free
// links. A split that would leave less than this hands the slack to the
// allocated block instead, which caps the waste at a few dozen bytes rather
// than at a percentage.
inline size_t minBlockBytes()
{
    size_t const n = alignUp(kBlockHeader + sizeof(FreeLinks));
    return n < 32 ? 32 : n;
}

// An arena has to be several times the largest block it will hold, because the
// self-healing argument needs room for two or three abandoned generations to
// sit merged behind the write head. Four times is measurably enough.
//
// It must NOT be much more than that, and arenas must not double in size on
// each refill the way a growing buffer would. An arena is a room, not a block:
// space reserved and not used is not available to anything else. Swept on
// device against praxis_fighter_x-2 (one build batch, so the rows compare):
//
//     grain     heap taken
//      16KB       3.36 MB
//      32KB       3.40 MB
//      64KB       3.66 MB
//     256KB       3.95 MB
//     512KB       4.21 MB
//
// Monotone, and the free space left in the shared heap moves the opposite way
// (a later batch read 30 holes averaging 2452 bytes at 16KB against 26
// averaging 1884 at 64KB). 16KB is the best of both and is what ships. For the
// comparison against the size-class scheme this replaced, see luapool.h.
constexpr size_t kArenaGrain = 16u * 1024u;
constexpr size_t kArenaMax = 512u * 1024u;
constexpr size_t kArenaHeadroom = 4;

// Past this a block gets its own malloc. Carving these out of arenas would
// mean sizing every arena for the largest block any cart ever makes, and a
// block this size is not part of a churning population anyway -- there are a
// handful of them and they live a long time. It has to stay well above the
// largest string a self-decompressing cart builds, or that string lands back
// on the shared heap and the whole exercise is undone.
constexpr size_t kDirectFrom = 128u * 1024u;

// Buckets are one per power of two from 256 bytes up. A request looks in its
// own bucket first and then upward, so the first block it finds is always big
// enough and the search never walks past a size that cannot serve it.
constexpr int kBucketBase = 8;      // 2^8 == 256
constexpr int kBuckets = 16;        // up to 2^23, well past kArenaMax

struct Arena {
    Arena *next;
    uint32_t bytes;
};

inline size_t arenaHeaderBytes()
{
    return alignUp(sizeof(Arena));
}

inline size_t blockBytes(const BlockHeader *b)
{
    return (size_t)(b->size & ~kFlagMask);
}

inline void *payloadOf(BlockHeader *b)
{
    return (char *)b + kBlockHeader;
}

inline BlockHeader *headerOf(void *payload)
{
    return (BlockHeader *)((char *)payload - kBlockHeader);
}

inline BlockHeader *nextBlock(BlockHeader *b)
{
    return (BlockHeader *)((char *)b + blockBytes(b));
}

// Every arena ends in an 8-byte block that is permanently in use, which is
// what stops forward coalescing at the arena's edge without anyone having to
// know where the edge is. No real block can be mistaken for it: the smallest
// one this allocator ever writes is minBlockBytes().
inline bool isTerminator(const BlockHeader *b)
{
    return blockBytes(b) == kBlockHeader;
}

// Null at the start of an arena, where there is nothing to merge backward
// into.
inline BlockHeader *prevBlock(BlockHeader *b)
{
    return b->prevSize == 0 ? nullptr
                            : (BlockHeader *)((char *)b - (size_t)b->prevSize);
}

inline FreeLinks *linksOf(BlockHeader *b)
{
    return (FreeLinks *)payloadOf(b);
}

// The VR4300 is MIPS III and has no count-leading-zeros, and this runs on both
// the allocate and the free path, so it is a shift walk rather than anything
// libgcc would substitute for a log.
int bucketOf(size_t bytes)
{
    int bucket = 0;
    size_t threshold = (size_t)1 << (kBucketBase + 1);
    while (bucket < kBuckets - 1 && bytes >= threshold) {
        ++bucket;
        threshold <<= 1;
    }
    return bucket;
}

} // namespace


struct LuaPool {
    void *freeList[kSmallClasses + 1];
    // Blocks the next span for this class should hold; doubles per refill.
    unsigned int spanBlocks[kSmallClasses + 1];
    SpanHeader *spans;

    Arena *arenas;
    BlockHeader *bucket[kBuckets];

    size_t systemBytes;
    size_t peakSystemBytes;
    size_t liveBytes;
    size_t requestedBytes;
    size_t spanCount;
    size_t arenaCount;
    size_t directBlocks;
};

namespace {

// The high-water is the number that matters: on device it is what the C
// allocator had to take from the system, and it is what a fragmentation
// regression would move.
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


// --- region free-list bookkeeping ------------------------------------------

void unlinkFree(LuaPool *pool, BlockHeader *b)
{
    FreeLinks *l = linksOf(b);
    if (l->prev != nullptr) {
        linksOf(l->prev)->next = l->next;
    } else {
        pool->bucket[bucketOf(blockBytes(b))] = l->next;
    }
    if (l->next != nullptr) {
        linksOf(l->next)->prev = l->prev;
    }
}

void linkFree(LuaPool *pool, BlockHeader *b)
{
    int const k = bucketOf(blockBytes(b));
    FreeLinks *l = linksOf(b);
    l->prev = nullptr;
    l->next = pool->bucket[k];
    if (l->next != nullptr) {
        linksOf(l->next)->prev = b;
    }
    pool->bucket[k] = b;
}

// Writes a block's header and, because prevSize is the only way back to a
// physical neighbour, keeps the following block's copy of it in step. The
// terminator counts here: it is a real block, it just never leaves kInUse.
void setBlock(BlockHeader *b, size_t bytes, uint32_t prevBytes, uint32_t flags)
{
    b->size = (uint32_t)bytes | flags;
    b->prevSize = prevBytes;
    BlockHeader *after = nextBlock(b);
    after->prevSize = (uint32_t)bytes;
}

// Marks `bytes` at the front of a block in use and returns the tail to the
// free lists, unless the tail would be too small to be worth tracking -- in
// which case the block keeps the slack. The caller has already taken `b` off
// whatever free list it was on.
void splitFree(LuaPool *pool, BlockHeader *b, size_t bytes)
{
    size_t const whole = blockBytes(b);
    size_t const rest = whole - bytes;
    if (rest < minBlockBytes()) {
        setBlock(b, whole, b->prevSize, kInUse);
        return;
    }
    setBlock(b, bytes, b->prevSize, kInUse);
    BlockHeader *tail = nextBlock(b);
    setBlock(tail, rest, (uint32_t)bytes, 0);
    linkFree(pool, tail);
}

// Adds one arena to the region. Returns the arena's single free block, or null
// if malloc cannot serve even the minimum useful size.
BlockHeader *growRegion(LuaPool *pool, size_t need)
{
    size_t const overhead = arenaHeaderBytes() + kBlockHeader;   // + terminator
    size_t const floorBytes = alignUp(need + overhead);

    // Round the headroom up to the grain, so a workload of small large-blocks
    // asks for one predictable size over and over -- which is the same
    // courtesy toward malloc that this whole file is about extending to Lua.
    size_t want = need * kArenaHeadroom + overhead;
    want = (want + kArenaGrain - 1) / kArenaGrain * kArenaGrain;
    if (want > kArenaMax) {
        want = kArenaMax;
    }
    if (want < floorBytes) {
        want = floorBytes;
    }

    // A large arena is exactly the request most likely to fail on a heap that
    // is already tight, and failing to get the preferred size is no reason to
    // fail the allocation. Step down to what the caller actually needs before
    // giving up.
    Arena *arena = nullptr;
    for (;;) {
        arena = (Arena *)malloc(want);
        if (arena != nullptr) {
            break;
        }
        if (want <= floorBytes) {
            return nullptr;
        }
        want = want / 2 < floorBytes ? floorBytes : want / 2;
    }

    arena->next = pool->arenas;
    arena->bytes = (uint32_t)want;
    pool->arenas = arena;
    pool->arenaCount++;
    pool->systemBytes += want;
    notePeak(pool);

    // One free block spanning the arena, capped by a terminator that is
    // permanently in use. That terminator is what stops forward coalescing at
    // the arena's edge without anyone having to know where the edge is.
    char *base = (char *)arena + arenaHeaderBytes();
    size_t const usable = want - arenaHeaderBytes() - kBlockHeader;
    BlockHeader *first = (BlockHeader *)base;
    first->size = (uint32_t)usable;
    first->prevSize = 0;
    BlockHeader *terminator = (BlockHeader *)(base + usable);
    terminator->size = (uint32_t)kBlockHeader | kInUse;
    terminator->prevSize = (uint32_t)usable;
    return first;
}

// Best fit inside the request's own bucket, then the head of the first
// non-empty bucket above it.
//
// Only the request's own bucket can hold blocks too small to serve it, so only
// that one needs looking through, and best fit there keeps the remainder small
// enough not to be stranded. Every block in a higher bucket is at least
// 2^(base+k) >= 2^(base+start+1) > bytes, so its head always fits and there is
// nothing to search. The bounded scan can therefore only cost a slightly
// roomier block, never a wrong one.
BlockHeader *takeFree(LuaPool *pool, size_t bytes)
{
    int const start = bucketOf(bytes);
    BlockHeader *best = nullptr;
    size_t bestBytes = 0;
    int seen = 0;
    for (BlockHeader *b = pool->bucket[start]; b != nullptr && seen < 32;
         b = linksOf(b)->next, ++seen) {
        size_t const have = blockBytes(b);
        if (have < bytes) {
            continue;
        }
        if (best == nullptr || have < bestBytes) {
            best = b;
            bestBytes = have;
            if (have == bytes) {
                break;
            }
        }
    }
    if (best == nullptr) {
        for (int k = start + 1; k < kBuckets && best == nullptr; ++k) {
            best = pool->bucket[k];
        }
    }
    if (best != nullptr) {
        unlinkFree(pool, best);
    }
    return best;
}

void *regionAlloc(LuaPool *pool, size_t nsize, size_t *chargedBytes)
{
    size_t const bytes = alignUp(nsize + kBlockHeader);

    // Big enough that it is not part of a churning population; give it its own
    // malloc rather than sizing every arena for it.
    if (bytes >= kDirectFrom) {
        BlockHeader *b = (BlockHeader *)malloc(bytes);
        if (b == nullptr) {
            return nullptr;
        }
        b->size = (uint32_t)bytes | kInUse | kDirect;
        b->prevSize = 0;
        pool->systemBytes += bytes;
        notePeak(pool);
        pool->directBlocks++;
        *chargedBytes = bytes;
        return payloadOf(b);
    }

    BlockHeader *b = takeFree(pool, bytes);
    if (b == nullptr) {
        b = growRegion(pool, bytes);
        if (b == nullptr) {
            // No arena to be had. One block straight from malloc still beats
            // failing the allocation and killing the cart.
            BlockHeader *direct = (BlockHeader *)malloc(bytes);
            if (direct == nullptr) {
                return nullptr;
            }
            direct->size = (uint32_t)bytes | kInUse | kDirect;
            direct->prevSize = 0;
            pool->systemBytes += bytes;
            notePeak(pool);
            pool->directBlocks++;
            *chargedBytes = bytes;
            return payloadOf(direct);
        }
    }
    splitFree(pool, b, bytes);
    *chargedBytes = blockBytes(b);
    return payloadOf(b);
}

// Merges a just-freed block with whichever physical neighbours are also free.
// This is the step the whole design rests on: it is what turns the abandoned
// generations of a growing string back into one run large enough to serve the
// next one.
size_t regionFree(LuaPool *pool, void *payload)
{
    BlockHeader *b = headerOf(payload);
    size_t const charged = blockBytes(b);

    if ((b->size & kDirect) != 0) {
        pool->systemBytes -= charged;
        pool->directBlocks--;
        free(b);
        return charged;
    }

    size_t bytes = charged;
    uint32_t prevBytes = b->prevSize;

    BlockHeader *after = nextBlock(b);
    if ((after->size & kInUse) == 0) {
        unlinkFree(pool, after);
        bytes += blockBytes(after);
    }
    BlockHeader *before = prevBlock(b);
    if (before != nullptr && (before->size & kInUse) == 0) {
        unlinkFree(pool, before);
        bytes += blockBytes(before);
        prevBytes = before->prevSize;
        b = before;
    }

    setBlock(b, bytes, prevBytes, 0);

    // An arena that has emptied out goes back to malloc. Without this the
    // region is a high-water mark that never recedes, and a cart that
    // decompresses itself at load and then plays quietly would hold its whole
    // unpacking footprint for the rest of the session.
    //
    // The last arena is kept whatever happens. The pathological workload here
    // sits inside one arena for its whole life, and releasing that one at the
    // moment it drains would mean re-asking malloc for it a microsecond later,
    // every time.
    if (b->prevSize == 0 && isTerminator(nextBlock(b)) && pool->arenaCount > 1) {
        Arena *arena = (Arena *)((char *)b - arenaHeaderBytes());
        Arena **link = &pool->arenas;
        while (*link != nullptr && *link != arena) {
            link = &(*link)->next;
        }
        if (*link == arena) {
            *link = arena->next;
            pool->systemBytes -= arena->bytes;
            pool->arenaCount--;
            free(arena);
            return charged;
        }
    }

    linkFree(pool, b);
    return charged;
}

// Grows or shrinks in place where the physical layout allows it, which is what
// keeps Lua's incremental array and stack growth from copying. Returns false
// if the block has to move; the caller then does the allocate-copy-free.
bool regionResizeInPlace(LuaPool *pool, void *payload, size_t nsize,
                         ptrdiff_t *chargedDelta)
{
    BlockHeader *b = headerOf(payload);
    if ((b->size & kDirect) != 0) {
        return false;
    }
    size_t const want = alignUp(nsize + kBlockHeader);
    size_t const have = blockBytes(b);

    if (want <= have) {
        size_t const rest = have - want;
        if (rest < minBlockBytes()) {
            *chargedDelta = 0;
            return true;   // the slack is not worth tracking; keep it
        }
        setBlock(b, want, b->prevSize, kInUse);
        BlockHeader *tail = nextBlock(b);
        setBlock(tail, rest, (uint32_t)want, 0);
        // The block after the new tail may itself be free, in which case the
        // two have to merge or the tail is stranded between them.
        BlockHeader *after = nextBlock(tail);
        if ((after->size & kInUse) == 0) {
            unlinkFree(pool, after);
            setBlock(tail, rest + blockBytes(after), (uint32_t)want, 0);
        }
        linkFree(pool, tail);
        *chargedDelta = -(ptrdiff_t)rest;
        return true;
    }

    BlockHeader *after = nextBlock(b);
    if ((after->size & kInUse) != 0 || have + blockBytes(after) < want) {
        return false;
    }
    size_t const merged = have + blockBytes(after);
    unlinkFree(pool, after);
    setBlock(b, merged, b->prevSize, kInUse);
    splitFree(pool, b, want);
    *chargedDelta = (ptrdiff_t)(blockBytes(b) - have);
    return true;
}

// Releases a block whose size Lua reported as osize. Which regime it belongs
// to follows from that size alone -- Lua guarantees osize is the size the
// block was allocated with, and the liveBytes-returns-to-zero test in
// test/luapooltests.cpp is what holds that guarantee honest. Note the region
// side does not trust osize for anything beyond picking the regime: the amount
// charged back comes out of the block's own header.
void release(LuaPool *pool, void *ptr, size_t osize)
{
    int const cls = smallClassOf(osize);
    if (cls != 0) {
        *(void **)ptr = pool->freeList[cls];
        pool->freeList[cls] = ptr;
        pool->liveBytes -= smallClassSize(cls);
    } else {
        pool->liveBytes -= regionFree(pool, ptr);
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
    Arena *arena = pool->arenas;
    while (arena != nullptr) {
        Arena *next = arena->next;
        free(arena);
        arena = next;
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
            ptrdiff_t delta = 0;
            if (regionResizeInPlace(pool, ptr, nsize, &delta)) {
                if (delta < 0) {
                    pool->liveBytes -= (size_t)(-delta);
                } else {
                    pool->liveBytes += (size_t)delta;
                }
                pool->requestedBytes += nsize - osize;
                return ptr;
            }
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
        size_t charged = 0;
        fresh = regionAlloc(pool, nsize, &charged);
        if (fresh == nullptr) {
            return nullptr;
        }
        pool->liveBytes += charged;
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
        s.arenaCount = pool->arenaCount;
        s.directBlocks = pool->directBlocks;
    }
    return s;
}
