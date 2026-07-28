#include <string.h>

#include "SaveStore.h"

namespace {
    const size_t kOffMagic = 0;
    const size_t kOffVersion = 4;
    const size_t kOffBlockCount = 6;
    const size_t kOffNextSeq = 8;
    const size_t kOffHeaderCrc = 12;
    const size_t kHeaderCovered = 12; //bytes the header crc covers

    const size_t kSlotOffName = 0;
    const size_t kSlotOffSeq = SaveStore::kNameSize;
    const size_t kSlotOffLen = SaveStore::kNameSize + 4;
    const size_t kSlotOffCrc = SaveStore::kNameSize + 6;
    const size_t kSlotOffPayload = SaveStore::kNameSize + 8;

    const uint16_t kVersion = 1;

    void put16(uint8_t* p, uint16_t v) {
        p[0] = (uint8_t)v;
        p[1] = (uint8_t)(v >> 8);
    }

    uint16_t get16(const uint8_t* p) {
        return (uint16_t)(p[0] | (p[1] << 8));
    }

    void put32(uint8_t* p, uint32_t v) {
        p[0] = (uint8_t)v;
        p[1] = (uint8_t)(v >> 8);
        p[2] = (uint8_t)(v >> 16);
        p[3] = (uint8_t)(v >> 24);
    }

    uint32_t get32(const uint8_t* p) {
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    }

    //CRC-16/CCITT-FALSE, same polynomial libdragon's eeprom filesystem uses
    uint16_t crc16(const uint8_t* data, size_t len, uint16_t crc = 0xffff) {
        for (size_t i = 0; i < len; i++) {
            crc ^= (uint16_t)data[i] << 8;
            for (int bit = 0; bit < 8; bit++) {
                crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
            }
        }
        return crc;
    }

    uint16_t slotCrc(const uint8_t* slot) {
        //everything but the crc field itself: name, sequence, length, payload
        uint16_t crc = crc16(slot + kSlotOffName, SaveStore::kNameSize + 6);
        return crc16(slot + kSlotOffPayload, SaveStore::kPayloadSize, crc);
    }
}

uint8_t* SaveStore::slotAt(size_t i) const {
    return _image + (i + 1) * kBlockSize;
}

bool SaveStore::slotIsValid(size_t i) const {
    const uint8_t* slot = slotAt(i);
    if (slot[0] == 0) {
        return false; //never written
    }
    if (get16(slot + kSlotOffLen) > kPayloadSize) {
        return false;
    }
    return get16(slot + kSlotOffCrc) == slotCrc(slot);
}

bool SaveStore::slotNameMatches(size_t i, const std::string& name) const {
    const uint8_t* slot = slotAt(i);
    return strncmp((const char*)slot + kSlotOffName, name.c_str(), kNameSize) == 0;
}

void SaveStore::markDirty(size_t block) {
    _dirty |= (uint64_t)1 << block;
}

void SaveStore::writeHeader() {
    memcpy(_image + kOffMagic, "F08S", 4);
    put16(_image + kOffVersion, kVersion);
    put16(_image + kOffBlockCount, (uint16_t)(_slotCount + 1));
    put32(_image + kOffNextSeq, _nextSeq);
    put16(_image + kOffHeaderCrc, crc16(_image, kHeaderCovered));
    markDirty(0);
}

void SaveStore::format() {
    memset(_image, 0, (_slotCount + 1) * kBlockSize);
    _nextSeq = 1;
    writeHeader();
    //every block changed, so the whole image has to reach the chip
    for (size_t i = 1; i <= _slotCount; i++) {
        markDirty(i);
    }
}

bool SaveStore::init(uint8_t* image, size_t size) {
    _image = image;
    _dirty = 0;

    size_t blocks = size / kBlockSize;
    if (blocks > kMaxBlocks) {
        blocks = kMaxBlocks;
    }
    //one block for the header, so a usable store needs at least two
    _slotCount = blocks > 1 ? blocks - 1 : 0;
    if (_slotCount == 0) {
        return false;
    }

    bool recognized =
        memcmp(_image + kOffMagic, "F08S", 4) == 0 &&
        get16(_image + kOffVersion) == kVersion &&
        get16(_image + kOffBlockCount) == (uint16_t)(_slotCount + 1) &&
        get16(_image + kOffHeaderCrc) == crc16(_image, kHeaderCovered);

    if (!recognized) {
        format();
        return false;
    }

    _nextSeq = get32(_image + kOffNextSeq);
    if (_nextSeq == 0) {
        _nextSeq = 1;
    }
    return true;
}

bool SaveStore::read(const std::string& name, uint8_t* dest, size_t* len) const {
    if (_slotCount == 0 || name.length() == 0 || name.length() >= kNameSize) {
        return false;
    }

    for (size_t i = 0; i < _slotCount; i++) {
        if (!slotIsValid(i) || !slotNameMatches(i, name)) {
            continue;
        }
        const uint8_t* slot = slotAt(i);
        size_t stored = get16(slot + kSlotOffLen);
        memcpy(dest, slot + kSlotOffPayload, stored);
        *len = stored;
        return true;
    }

    return false;
}

bool SaveStore::write(const std::string& name, const uint8_t* src, size_t len) {
    if (_slotCount == 0 || name.length() == 0 || name.length() >= kNameSize) {
        return false;
    }
    if (len > kPayloadSize) {
        return false;
    }

    //replace this name if it is already stored, else take a free slot, else
    //recycle the one written longest ago
    size_t target = _slotCount;
    size_t oldest = 0;
    uint32_t oldestSeq = 0xffffffff;

    for (size_t i = 0; i < _slotCount; i++) {
        bool valid = slotIsValid(i);
        if (valid && slotNameMatches(i, name)) {
            target = i;
            break;
        }
        if (!valid) {
            if (target == _slotCount) {
                target = i;
            }
            continue;
        }
        uint32_t seq = get32(slotAt(i) + kSlotOffSeq);
        if (seq < oldestSeq) {
            oldestSeq = seq;
            oldest = i;
        }
    }

    if (target == _slotCount) {
        target = oldest;
    }

    uint8_t* slot = slotAt(target);
    memset(slot, 0, kBlockSize);
    memcpy(slot + kSlotOffName, name.c_str(), name.length());
    put32(slot + kSlotOffSeq, _nextSeq++);
    put16(slot + kSlotOffLen, (uint16_t)len);
    memcpy(slot + kSlotOffPayload, src, len);
    put16(slot + kSlotOffCrc, slotCrc(slot));

    markDirty(target + 1);
    writeHeader(); //the sequence counter moved

    return true;
}

bool SaveStore::takeDirtyBlock(size_t* offset, size_t* len) {
    if (_dirty == 0) {
        return false;
    }

    size_t block = 0;
    while (((_dirty >> block) & 1) == 0) {
        block++;
    }
    _dirty &= ~((uint64_t)1 << block);

    *offset = block * kBlockSize;
    *len = kBlockSize;
    return true;
}

size_t SaveStore::usedSlots() const {
    size_t used = 0;
    for (size_t i = 0; i < _slotCount; i++) {
        if (slotIsValid(i)) {
            used++;
        }
    }
    return used;
}
