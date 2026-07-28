#pragma once

#include <cstdint>
#include <string>
#include <vector>

// In-memory registry of the carts inside a PICO-8 multi-cart export bundle
// (the data.pod file every desktop export contains, byte-identical across
// platforms). Once a pod is loaded, Cart's filename constructor resolves
// load()/reload() targets here before touching any filesystem, so bundled
// games work on hosts with no cart directory at all (N64 direct boot).
//
// Pod layout (PICO-8 0.2.7, little-endian): "CPODD\0\0\0" header with a
// u32 entry count at 0x2c; entries start at 0x4c. Each entry is a 76-byte
// header -- "CFIL", u32 zero, u32 content size, char name[64] -- followed
// by the content. Unnamed entries are PICO-8 system data and are skipped.
// Named *.p8 entries are the carts, in export order; the first is the
// boot cart, and their content is the raw 32KB rom image (same format as
// inside a .p8.png, code section pxa-compressed).
namespace CartBundle {
    // Parse a pod and register its carts, replacing any previous bundle.
    // Returns false (and sets err if given) on anything malformed.
    bool loadPod(const uint8_t* data, size_t size, std::string* err = nullptr);

    // The registered content for a cart filename, or nullptr. The name
    // should already be normalized the way Cart's constructor does it
    // ('#' stripped, ".p8" appended when there is no extension).
    const std::vector<uint8_t>* find(const std::string& name);

    // Name of the bundle's boot cart ("" when no bundle is loaded).
    std::string bootCart();

    size_t cartCount();

    void clear();
}
