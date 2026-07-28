#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string>

// A fixed-slot key/value store for consoles whose only writable storage is a
// raw save chip (the N64's 32KB cartridge SRAM). PICO-8 cartdata is keyed by a
// string the cart picks, so a filesystem with a fixed file table (libdragon's
// eepfs) can't hold it -- this keeps a name with every slot instead.
//
// Layout, all multi-byte fields little-endian so a test on any host reads what
// the console wrote:
//   block 0        header: "F08S", version, block count, next sequence, crc
//   block 1..n     slot:   name[64], sequence, length, crc, payload[256]
//
// The caller owns a RAM mirror of the whole chip; writes land there and mark
// the touched 512-byte blocks dirty, so committing a save costs one small
// chip write plus the header, not a full rewrite.
class SaveStore {
    public:
    static constexpr size_t kBlockSize = 512;
    static constexpr size_t kNameSize = 64;    //63 chars plus a terminator
    static constexpr size_t kPayloadSize = 256; //exactly one PICO-8 cartdata block
    static constexpr size_t kMaxBlocks = 64;   //32KB of SRAM

    // Point the store at a mirror of the chip. Returns false if the image did
    // not hold a store we recognize and was formatted -- expected on a chip
    // that has never been used, or one that last held another game's save.
    bool init(uint8_t* image, size_t size);

    bool read(const std::string& name, uint8_t* dest, size_t* len) const;
    bool write(const std::string& name, const uint8_t* src, size_t len);

    // Pops one dirty block per call, so the caller can write just those bytes
    // back to the chip. Returns false once everything is committed.
    bool takeDirtyBlock(size_t* offset, size_t* len);

    size_t slotCount() const { return _slotCount; }
    size_t usedSlots() const;

    private:
    uint8_t* slotAt(size_t i) const;
    bool slotIsValid(size_t i) const;
    bool slotNameMatches(size_t i, const std::string& name) const;
    void markDirty(size_t block);
    void format();
    void writeHeader();

    uint8_t* _image = nullptr;
    size_t _slotCount = 0;
    uint32_t _nextSeq = 1;
    uint64_t _dirty = 0;
};
