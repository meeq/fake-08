#include <cstring>
#include <string>
#include <vector>

#include "doctest.h"

#include "../source/SaveStore.h"

// A small image so the eviction tests don't have to write 63 slots: header
// block plus four slots.
static const size_t kTestBlocks = 5;
static const size_t kTestSize = SaveStore::kBlockSize * kTestBlocks;

static std::vector<uint8_t> payloadOf(uint8_t fill, size_t len = SaveStore::kPayloadSize) {
    return std::vector<uint8_t>(len, fill);
}

TEST_CASE("SaveStore formats an unrecognized image") {
    std::vector<uint8_t> image(kTestSize, 0xa5); //garbage: another game's save
    SaveStore store;

    CHECK_FALSE(store.init(image.data(), image.size()));
    CHECK_EQ(store.slotCount(), kTestBlocks - 1);
    CHECK_EQ(store.usedSlots(), 0);
    CHECK_EQ(memcmp(image.data(), "F08S", 4), 0);

    //formatting has to reach the chip, so every block is dirty
    size_t offset, len, blocks = 0;
    while (store.takeDirtyBlock(&offset, &len)) {
        blocks++;
    }
    CHECK_EQ(blocks, kTestBlocks);
}

TEST_CASE("SaveStore round trips a value") {
    std::vector<uint8_t> image(kTestSize, 0);
    SaveStore store;
    store.init(image.data(), image.size());

    auto written = payloadOf(0x42);
    CHECK(store.write("poom", written.data(), written.size()));

    uint8_t read[SaveStore::kPayloadSize];
    size_t len = 0;
    CHECK(store.read("poom", read, &len));
    CHECK_EQ(len, written.size());
    CHECK_EQ(memcmp(read, written.data(), len), 0);
    CHECK_EQ(store.usedSlots(), 1);

    CHECK_FALSE(store.read("celeste", read, &len)); //name that was never stored
}

TEST_CASE("SaveStore contents survive a remount") {
    std::vector<uint8_t> image(kTestSize, 0);
    auto written = payloadOf(0x7e, 100);
    {
        SaveStore store;
        store.init(image.data(), image.size());
        store.write("hoverboard", written.data(), written.size());
    }

    SaveStore reopened;
    CHECK(reopened.init(image.data(), image.size())); //recognized, not formatted

    uint8_t read[SaveStore::kPayloadSize];
    size_t len = 0;
    CHECK(reopened.read("hoverboard", read, &len));
    CHECK_EQ(len, 100);
    CHECK_EQ(memcmp(read, written.data(), len), 0);
}

TEST_CASE("SaveStore overwrites a name in place") {
    std::vector<uint8_t> image(kTestSize, 0);
    SaveStore store;
    store.init(image.data(), image.size());

    auto first = payloadOf(0x11);
    auto second = payloadOf(0x22);
    store.write("samurise", first.data(), first.size());
    store.write("samurise", second.data(), second.size());

    CHECK_EQ(store.usedSlots(), 1); //not a second copy

    uint8_t read[SaveStore::kPayloadSize];
    size_t len = 0;
    store.read("samurise", read, &len);
    CHECK_EQ(read[0], 0x22);
}

TEST_CASE("SaveStore recycles the oldest slot when full") {
    std::vector<uint8_t> image(kTestSize, 0);
    SaveStore store;
    store.init(image.data(), image.size());

    auto payload = payloadOf(1);
    for (size_t i = 0; i < store.slotCount(); i++) {
        store.write("game" + std::to_string(i), payload.data(), payload.size());
    }
    CHECK_EQ(store.usedSlots(), store.slotCount());

    //touching game0 again makes game1 the least recently written
    store.write("game0", payload.data(), payload.size());
    store.write("newcomer", payload.data(), payload.size());

    uint8_t read[SaveStore::kPayloadSize];
    size_t len = 0;
    CHECK(store.read("newcomer", read, &len));
    CHECK(store.read("game0", read, &len));
    CHECK_FALSE(store.read("game1", read, &len)); //evicted
    CHECK_EQ(store.usedSlots(), store.slotCount());
}

TEST_CASE("SaveStore rejects a slot the chip corrupted") {
    std::vector<uint8_t> image(kTestSize, 0);
    SaveStore store;
    store.init(image.data(), image.size());

    auto payload = payloadOf(0x5a);
    store.write("ld45", payload.data(), payload.size());

    //flip a payload byte without fixing the checksum, the way a bad chip write
    //or a half-finished write would
    image[SaveStore::kBlockSize + SaveStore::kNameSize + 8] ^= 0xff;

    uint8_t read[SaveStore::kPayloadSize];
    size_t len = 0;
    CHECK_FALSE(store.read("ld45", read, &len));
    CHECK_EQ(store.usedSlots(), 0); //the slot reads as free, so it gets reused
}

TEST_CASE("SaveStore refuses names and payloads that do not fit") {
    std::vector<uint8_t> image(kTestSize, 0);
    SaveStore store;
    store.init(image.data(), image.size());

    auto payload = payloadOf(1);
    CHECK_FALSE(store.write("", payload.data(), payload.size()));
    CHECK_FALSE(store.write(std::string(SaveStore::kNameSize, 'x'), payload.data(), payload.size()));

    std::vector<uint8_t> tooBig(SaveStore::kPayloadSize + 1, 1);
    CHECK_FALSE(store.write("big", tooBig.data(), tooBig.size()));
    CHECK_EQ(store.usedSlots(), 0);
}

TEST_CASE("SaveStore commits only the blocks a write touched") {
    std::vector<uint8_t> image(kTestSize, 0);
    SaveStore store;
    store.init(image.data(), image.size());

    size_t offset, len;
    while (store.takeDirtyBlock(&offset, &len)) { } //drain the format

    auto payload = payloadOf(3);
    store.write("dirtytest", payload.data(), payload.size());

    std::vector<size_t> blocks;
    while (store.takeDirtyBlock(&offset, &len)) {
        CHECK_EQ(len, SaveStore::kBlockSize);
        blocks.push_back(offset / SaveStore::kBlockSize);
    }
    CHECK_EQ(blocks.size(), 2); //the header and one slot
    CHECK_EQ(blocks[0], 0);
    CHECK_EQ(blocks[1], 1);
}

TEST_CASE("SaveStore needs room for a header and a slot") {
    std::vector<uint8_t> image(SaveStore::kBlockSize, 0);
    SaveStore store;

    CHECK_FALSE(store.init(image.data(), image.size()));
    CHECK_EQ(store.slotCount(), 0);

    auto payload = payloadOf(1);
    CHECK_FALSE(store.write("nowhere", payload.data(), payload.size()));
}
