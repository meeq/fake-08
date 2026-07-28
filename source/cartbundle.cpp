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

        size_t contentOffset = offset + entryHeaderSize;
        if (contentOffset + contentSize > size) {
            clear();
            return fail(err, "pod entry '" + name + "' runs past the end");
        }

        std::string canonical = canonicalName(name);
        bool isCart = canonical.length() > 3 &&
            canonical.compare(canonical.length() - 3, 3, ".p8") == 0;
        if (isCart) {
            _carts[canonical] = std::vector<uint8_t>(
                data + contentOffset, data + contentOffset + contentSize);
            if (_bootCart.empty()) {
                _bootCart = canonical;
            }
        }

        offset = contentOffset + contentSize;
    }

    if (_carts.empty()) {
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
