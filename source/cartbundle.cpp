#include <cstdio>
#include <cstring>
#include <map>

#include "cartbundle.h"
#include "logger.h"

namespace {
    std::map<std::string, std::vector<uint8_t>> _carts;
    std::string _bootCart;

    bool fail(std::string* err, const std::string& message) {
        if (err != nullptr) {
            *err = message;
        }
        Logger_Write("CartBundle: %s\n", message.c_str());
        return false;
    }

    // Pods keep whatever filename the exporter was given. splore downloads
    // are .p8.png, but their pod content is the same bare 32KB rom image,
    // so fold both spellings onto the .p8 name for registration and lookup
    // (a cart's load("#foo") normalizes to "foo.p8").
    std::string canonicalName(const std::string& name) {
        if (name.length() > 7 &&
            name.compare(name.length() - 7, 7, ".p8.png") == 0) {
            return name.substr(0, name.length() - 4);
        }
        return name;
    }
}

namespace CartBundle {

bool loadPod(const uint8_t* data, size_t size, std::string* err) {
    clear();

    const size_t headerSize = 0x4c;
    const size_t entryHeaderSize = 76;  // "CFIL" + u32 zero + u32 size + name[64]

    if (data == nullptr || size < headerSize || memcmp(data, "CPODD", 5) != 0) {
        return fail(err, "not a CPODD pod");
    }

    size_t offset = headerSize;
    while (offset + entryHeaderSize <= size) {
        if (memcmp(data + offset, "CFIL", 4) != 0) {
            // entries are contiguous; anything else is trailing data
            break;
        }
        uint32_t contentSize =
            (uint32_t)data[offset + 8] | ((uint32_t)data[offset + 9] << 8) |
            ((uint32_t)data[offset + 10] << 16) |
            ((uint32_t)data[offset + 11] << 24);

        const char* nameField = (const char*)(data + offset + 12);
        size_t nameLen = 0;
        while (nameLen < 64 && nameField[nameLen] != '\0') {
            nameLen++;
        }
        std::string name(nameField, nameLen);

        // Subtract rather than add: contentSize comes straight off the wire,
        // and size_t is 32-bit on N64 (mips64-elf -mabi=o64) but 64-bit on the
        // desktop hosts the tests run on. A corrupt size near 0xffffffff makes
        // contentOffset + contentSize wrap to something small there and only
        // there, sliding a wildly out-of-bounds read past this very check.
        // contentOffset <= size is guaranteed by the loop condition above.
        size_t contentOffset = offset + entryHeaderSize;
        if (contentSize > size - contentOffset) {
            clear();
            return fail(err, "pod entry '" + name + "' runs past the end");
        }

        std::string canonical = canonicalName(name);
        if (canonical == "checksum.f08") {
            // trailing integrity entry written by mkpod.py (real PICO-8
            // exports don't carry one): fnv-1a of every byte before it
            if (contentSize != 4) {
                clear();
                return fail(err, "checksum entry is malformed");
            }
            uint32_t stored =
                (uint32_t)data[contentOffset] |
                ((uint32_t)data[contentOffset + 1] << 8) |
                ((uint32_t)data[contentOffset + 2] << 16) |
                ((uint32_t)data[contentOffset + 3] << 24);
            uint32_t h = 2166136261u;
            for (size_t i = 0; i < offset; i++) {
                h = (h ^ data[i]) * 16777619u;
            }
            if (h != stored) {
                clear();
                char buf[96];
                snprintf(buf, sizeof(buf),
                    "pod checksum mismatch: stored %08lx, computed %08lx",
                    (unsigned long)stored, (unsigned long)h);
                return fail(err, buf);
            }
        }
        else if (!canonical.empty()) {
            // every named entry registers (carts AND their #include .lua
            // files); only .p8 entries are boot candidates
            _carts[canonical] = std::vector<uint8_t>(
                data + contentOffset, data + contentOffset + contentSize);
            bool isCart = canonical.length() > 3 &&
                canonical.compare(canonical.length() - 3, 3, ".p8") == 0;
            if (isCart && _bootCart.empty()) {
                _bootCart = canonical;
            }
        }

        offset = contentOffset + contentSize;
    }

    if (_bootCart.empty()) {
        clear();
        return fail(err, "pod contains no named .p8 carts");
    }

    Logger_Write("CartBundle: %d carts, boot cart %s\n",
        (int)_carts.size(), _bootCart.c_str());
    return true;
}

const std::vector<uint8_t>* find(const std::string& name) {
    auto it = _carts.find(canonicalName(name));
    return it == _carts.end() ? nullptr : &it->second;
}

std::string bootCart() {
    return _bootCart;
}

size_t cartCount() {
    return _carts.size();
}

void clear() {
    _carts.clear();
    _bootCart.clear();
}

}
