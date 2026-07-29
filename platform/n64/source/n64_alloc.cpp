// A non-throwing operator new for the N64 build.
//
// The port is built -fno-exceptions (see the Makefile for why), but the
// libstdc++ that ships with the toolchain is not: its operator new still
// raises std::bad_alloc when malloc returns null. That exception is thrown
// into a program with no unwind tables and no handler anywhere, so it walks
// straight off the end of the stack into std::terminate -- which on this
// platform means an abort with no message about memory at all, just a
// register dump from whichever frame the unwinder gave up in.
//
// Replacing operator new fixes the diagnosis. An allocation failure here is
// still fatal -- a function that must return an object cannot decline to --
// but it now names itself, reports the size that could not be served, and
// says how much the heap had already taken, which is the number that tells a
// fragmentation failure apart from a genuinely-too-big cart. It also keeps
// the unwinder out of the link entirely.
//
// The recovery that actually keeps FAKE-08 alive is elsewhere: Vm::CloseCart
// returns the outgoing cart's Lua heap before the replacement is built, so
// the path most likely to arrive here -- falling back to the menu after a
// cart ran out of memory -- has room to run. This file is what happens when
// that is not enough.

#include <cstddef>
#include <cstdlib>
#include <malloc.h>   // memalign, for the over-aligned new
#include <new>

#include <libdragon.h>

extern "C" {
// newlib mallocr.c's own accounting, renamed by its INTERNAL_NEWLIB block.
// The types are not interchangeable even though both are 4 bytes here: the
// first is `unsigned long max_sbrked_mem`, a byte count, and only the second
// is `char *sbrk_base`.
extern unsigned long __malloc_max_sbrked_mem;
extern char *__malloc_sbrk_base;
}

namespace {

void *allocateOrReport(void *p, size_t size)
{
    if (p != nullptr) {
        return p;
    }

    unsigned const taken = (unsigned)__malloc_max_sbrked_mem;
    unsigned const base = (unsigned)(size_t)__malloc_sbrk_base;
    debugf("out of memory: new(%u) failed with %u bytes of heap taken\n",
        (unsigned)size, taken);
    // Asserting on `p` rather than on false so the inspector's "failed
    // expression" line reads as the allocation it was, not as a bare false.
    assertf(p != nullptr,
        "out of memory\n\n"
        "asked for %u bytes\n"
        "heap high-water %u bytes from 0x%08x\n\n"
        "if the heap is large and the request is small,\n"
        "this is fragmentation, not a cart that is too big",
        (unsigned)size, taken, base);

    // assertf does not return, but the compiler cannot know that from here
    // and operator new is declared __attribute__((malloc)).
    abort();
}

// malloc(0) may legitimately return null; operator new must not.
inline void *plainAlloc(size_t size) { return malloc(size != 0 ? size : 1); }

inline void *alignedAlloc(size_t size, size_t align)
{
    return memalign(align, size != 0 ? size : 1);
}

} // namespace

void *operator new(size_t size) { return allocateOrReport(plainAlloc(size), size); }
void *operator new[](size_t size) { return allocateOrReport(plainAlloc(size), size); }

// The over-aligned forms have to be replaced too, or a `new` of a type with a
// bigger alignment requirement than the default would go to libstdc++'s own
// aligned new -- which still throws, reintroducing the exact crash this file
// exists to remove, just on a path nobody would think to look at. Nothing in
// FAKE-08 heap-allocates an over-aligned type today; the alignment work in
// AudioRsp.cpp is all static storage.
void *operator new(size_t size, std::align_val_t align)
{
    return allocateOrReport(alignedAlloc(size, (size_t)align), size);
}
void *operator new[](size_t size, std::align_val_t align)
{
    return allocateOrReport(alignedAlloc(size, (size_t)align), size);
}

// The nothrow forms mean what they say: the caller is prepared for null, so
// they must not take the fatal path.
void *operator new(size_t size, const std::nothrow_t &) noexcept
{
    return plainAlloc(size);
}
void *operator new[](size_t size, const std::nothrow_t &) noexcept
{
    return plainAlloc(size);
}
void *operator new(size_t size, std::align_val_t align, const std::nothrow_t &) noexcept
{
    return alignedAlloc(size, (size_t)align);
}
void *operator new[](size_t size, std::align_val_t align, const std::nothrow_t &) noexcept
{
    return alignedAlloc(size, (size_t)align);
}

// Replacing new without replacing delete would pair our malloc'd blocks with
// libstdc++'s deallocator. They happen to agree today; relying on that is not
// worth the lines. newlib's free accepts a memalign'd block, so the aligned
// forms need no separate deallocator.
void operator delete(void *p) noexcept { free(p); }
void operator delete[](void *p) noexcept { free(p); }
void operator delete(void *p, size_t) noexcept { free(p); }
void operator delete[](void *p, size_t) noexcept { free(p); }
void operator delete(void *p, const std::nothrow_t &) noexcept { free(p); }
void operator delete[](void *p, const std::nothrow_t &) noexcept { free(p); }
void operator delete(void *p, std::align_val_t) noexcept { free(p); }
void operator delete[](void *p, std::align_val_t) noexcept { free(p); }
void operator delete(void *p, size_t, std::align_val_t) noexcept { free(p); }
void operator delete[](void *p, size_t, std::align_val_t) noexcept { free(p); }
void operator delete(void *p, std::align_val_t, const std::nothrow_t &) noexcept { free(p); }
void operator delete[](void *p, std::align_val_t, const std::nothrow_t &) noexcept { free(p); }
