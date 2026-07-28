// Where N64 saves go.
//
// PICO-8 carts persist through cartdata(), which real PICO-8 backs with a file
// per save id. The N64 may have no filesystem at all: DragonFS (rom:/) is read
// only by construction, and a flashcart's SD card is only there if a flashcart
// booted us. So this picks a backend once at boot:
//
//   1. an SD card, when one is mounted and writable -- files stay in PICO-8's
//      own cdata/<id>.p8d.txt format, so a card is interchangeable with desktop
//      PICO-8 and with FAKE-08 on other platforms
//   2. the cartridge's SRAM, through SaveStore's named slots (the ROM header
//      declares sram256k; see platform/n64/Makefile)
//   3. nothing, in which case the Vm's session cache still carries cartdata
//      from cart to cart within one power-on
#include <malloc.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include <libdragon.h>

#include "../../../source/host.h"
#include "../../../source/SaveStore.h"
#include "../../../source/filehelpers.h"
#include "../../../source/logger.h"

namespace {
    enum class Backend { None, Files, Chip };

    Backend s_backend = Backend::None;
    SaveStore s_store;
    uint8_t* s_image = nullptr;
    size_t s_imageSize = 0;

    //cartdata ids are cart-chosen, and PICO-8 rejects ones over 64 chars, so a
    //name with a character it cannot produce can never collide with one
    const char* kSettingsSlot = "\x01settings";

    //Both directions of PICO-8's cartdata file: 64 values, high byte first,
    //two hex chars each, a newline every 8 values. 520 chars <-> 256 bytes.
    std::string hexEncode(const uint8_t* data, size_t len) {
        std::string out;
        char pair[3] = "00";
        for (size_t i = 0; i < len; i++) {
            snprintf(pair, sizeof(pair), "%02x", data[i]);
            out.append(pair);
            if ((i + 1) % 32 == 0) {
                out.append("\n");
            }
        }
        return out;
    }

    size_t hexDecode(const std::string& hex, uint8_t* dest, size_t maxLen) {
        size_t count = 0;
        int nibbles = 0;
        uint8_t byte = 0;
        for (char c : hex) {
            int value;
            if (c >= '0' && c <= '9')      value = c - '0';
            else if (c >= 'a' && c <= 'f') value = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') value = c - 'A' + 10;
            else continue; //newlines and anything else the file picked up

            byte = (uint8_t)((byte << 4) | value);
            if (++nibbles == 2) {
                if (count >= maxLen) {
                    break;
                }
                dest[count++] = byte;
                nibbles = 0;
                byte = 0;
            }
        }
        return count;
    }

    //Push everything SaveStore changed out to the chip. One 512 byte write per
    //touched block, so a save costs the slot plus the header, not 32KB.
    void commitChip() {
        size_t offset, len;
        while (s_store.takeDirtyBlock(&offset, &len)) {
            if (offset + len > s_imageSize) {
                len = s_imageSize - offset;
            }
            int written = sram_write(s_image + offset, offset, len);
            assertf(written == (int)len,
                "SRAM write of %u bytes at %u returned %d",
                (unsigned)len, (unsigned)offset, written);

            //Read it straight back. A save the chip did not actually take is
            //worse than no save at all -- the game would show progress that
            //silently vanishes at the next power cycle -- and this is also
            //what catches a DMA that landed short or shifted.
            uint8_t check[SaveStore::kBlockSize];
            int got = sram_read(check, offset, len);
            assertf(got == (int)len,
                "SRAM read back of %u bytes at %u returned %d",
                (unsigned)len, (unsigned)offset, got);
            assertf(memcmp(check, s_image + offset, len) == 0,
                "SRAM did not keep the %u bytes written at %u",
                (unsigned)len, (unsigned)offset);
        }
    }

    bool chipRead(const std::string& name, std::string& out) {
        uint8_t payload[SaveStore::kPayloadSize];
        size_t len = 0;
        if (!s_store.read(name, payload, &len)) {
            return false;
        }
        out.assign((const char*)payload, len);
        return true;
    }

    bool tryFiles(const std::string& dir) {
        //one level at a time: the SD layer has no recursive create
        mkdir(dir.c_str(), 0777);
        std::string cdata = dir + "cdata";
        mkdir(cdata.c_str(), 0777);

        //a directory can exist and still be unwritable (rom:/ has no write hook
        //at all), so prove it by writing
        std::string probe = cdata + "/.f08write";
        FILE* file = fopen(probe.c_str(), "w");
        if (file == NULL) {
            return false;
        }
        bool ok = fputc('1', file) != EOF;
        fclose(file);
        remove(probe.c_str());
        return ok;
    }

    bool tryChip() {
        sram_init();
        int size = sram_detect();
        if (size <= 0) {
            return false;
        }

        s_imageSize = (size_t)size;
        if (s_imageSize > SaveStore::kBlockSize * SaveStore::kMaxBlocks) {
            s_imageSize = SaveStore::kBlockSize * SaveStore::kMaxBlocks;
        }

        //16-byte aligned: sram_read/sram_write hand the buffer to PI DMA after
        //a cache writeback-invalidate, and a buffer that straddles cache lines
        //loses whatever else shares the line at either end
        s_image = (uint8_t*)memalign(16, s_imageSize);
        assertf(s_image != NULL, "out of memory mirroring %u bytes of SRAM", (unsigned)s_imageSize);

        int read = sram_read(s_image, 0, s_imageSize);
        assertf(read == (int)s_imageSize,
            "SRAM read of %u bytes returned %d", (unsigned)s_imageSize, read);

        bool recognized = s_store.init(s_image, s_imageSize);
        if (!recognized) {
            //first use, or the chip last held another game -- the store
            //formatted the mirror, so write that fresh image out
            debugf("N64Storage: formatting %u bytes of SRAM\n", (unsigned)s_imageSize);
        }
        commitChip();
        return true;
    }
}

void Host::initStorage(std::string cartDirectory) {
    //A build can pin saves somewhere specific; otherwise they sit next to the
    //carts when those are on the card, and in a fixed place when they are not.
    #ifdef FAKE08_SAVEDIR
    const std::string configured = FAKE08_SAVEDIR;
    #else
    const std::string configured = "";
    #endif

    std::string dir = configured;
    if (dir.length() == 0) {
        if (cartDirectory.rfind("sd:/", 0) == 0) {
            dir = cartDirectory + "/";
        } else {
            dir = "sd:/fake08/";
        }
    } else if (dir.back() != '/') {
        dir += "/";
    }

    if (tryFiles(dir)) {
        s_backend = Backend::Files;
        _logFilePrefix = dir;
        debugf("N64Storage: saving to %s\n", dir.c_str());
        return;
    }

    if (tryChip()) {
        s_backend = Backend::Chip;
        debugf("N64Storage: saving to %u bytes of cartridge SRAM, %u/%u slots used\n",
            (unsigned)s_imageSize, (unsigned)s_store.usedSlots(), (unsigned)s_store.slotCount());
        return;
    }

    s_backend = Backend::None;
    debugf("N64Storage: no SD card and no save chip -- saves last until power off\n");
}

std::string Host::readSettingsBlob() {
    if (s_backend == Backend::Files) {
        return get_file_contents(_logFilePrefix + "settings.ini");
    }

    std::string out;
    if (s_backend == Backend::Chip && chipRead(kSettingsSlot, out)) {
        return out;
    }
    return "";
}

void Host::writeSettingsBlob(std::string contents) {
    if (s_backend == Backend::Files) {
        FILE* file = fopen((_logFilePrefix + "settings.ini").c_str(), "w");
        if (file != NULL) {
            fprintf(file, "%s", contents.c_str());
            fflush(file);
            fclose(file);
        }
        return;
    }

    if (s_backend == Backend::Chip) {
        if (contents.length() > SaveStore::kPayloadSize) {
            debugf("N64Storage: settings blob is %u bytes, too big for a slot\n",
                (unsigned)contents.length());
            return;
        }
        s_store.write(kSettingsSlot, (const uint8_t*)contents.data(), contents.length());
        commitChip();
    }
}

std::string Host::getCartDataFileContents(std::string cartDataKey) {
    if (s_backend == Backend::Files) {
        return get_file_contents(getCartDataFile(cartDataKey));
    }

    if (s_backend == Backend::Chip) {
        std::string raw;
        if (chipRead(cartDataKey, raw)) {
            return hexEncode((const uint8_t*)raw.data(), raw.length());
        }
    }

    return "";
}

void Host::saveCartData(std::string cartDataKey, std::string contents) {
    if (s_backend == Backend::Files) {
        FILE* file = fopen(getCartDataFile(cartDataKey).c_str(), "w");
        if (file != NULL) {
            fprintf(file, "%s", contents.c_str());
            fflush(file);
            fclose(file);
        }
        return;
    }

    if (s_backend == Backend::Chip) {
        //the chip stores the 256 bytes themselves, not the 520 byte hex text
        uint8_t payload[SaveStore::kPayloadSize];
        memset(payload, 0, sizeof(payload));
        size_t len = hexDecode(contents, payload, sizeof(payload));
        if (len == 0) {
            return;
        }
        if (!s_store.write(cartDataKey, payload, len)) {
            debugf("N64Storage: cannot store save id '%s'\n", cartDataKey.c_str());
            return;
        }
        commitChip();
    }
}
