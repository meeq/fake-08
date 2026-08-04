#include "GraphicsRsp.h"

#include <cassert>
#include <cstddef>
#include <cstring>

#include <libdragon.h>

#include "fontdata.h"

DEFINE_RSP_UCODE(rsp_graphics);

namespace {
    constexpr size_t kFramebufferBytes = 128 * 128 / 2;
    constexpr unsigned kTextSlotCount = 8;
    constexpr unsigned kTextSlotBytes = 64;
    constexpr unsigned kTextGlyphRows = 5;
    constexpr unsigned kTextGlyphSlotBytes = kTextSlotBytes * kTextGlyphRows;
    constexpr unsigned kCmdFillRect = 0;
    constexpr unsigned kCmdBlitSprite = 1;
    constexpr unsigned kCmdTextRun = 2;

    struct TextParams {
        int16_t x;
        int16_t y;
        uint8_t length;
        uint8_t foreground;
        uint8_t clipX0;
        uint8_t clipY0;
        uint8_t clipX1;
        uint8_t clipY1;
        uint8_t reserved[4];
    } __attribute__((packed, aligned(4)));
    static_assert(sizeof(TextParams) == 16, "text params must be one DMA line");

    uint32_t s_overlayId;
    uint8_t* s_rspFramebuffer;
    const uint8_t* s_rspSpriteSource;
    bool s_pending;
    alignas(16) uint8_t s_textStaging[kTextSlotCount][kTextGlyphSlotBytes];
    alignas(16) TextParams s_textParams[kTextSlotCount];
    unsigned s_textSlotsInFlight;
    unsigned s_textSlot;

    void cacheWritebackInvalidateFramebuffer(uint8_t* framebuffer) {
        // PicoRam promises 8-byte alignment because the CPU presentation path
        // uses ld/sd, while libdragon's cache API intentionally requires whole
        // 16-byte cache lines. Preserve any neighbor sharing the first/last
        // line by writing it back before invalidation.
        uintptr_t const first = (uintptr_t)framebuffer & ~(uintptr_t)15;
        uintptr_t const last = ((uintptr_t)framebuffer + kFramebufferBytes + 15)
                             & ~(uintptr_t)15;
        data_cache_hit_writeback_invalidate((void*)first, last - first);
    }

    void cacheInvalidateFramebuffer(uint8_t* framebuffer) {
        uintptr_t const first = (uintptr_t)framebuffer & ~(uintptr_t)15;
        uintptr_t const last = ((uintptr_t)framebuffer + kFramebufferBytes + 15)
                             & ~(uintptr_t)15;
        data_cache_hit_invalidate((void*)first, last - first);
    }

    void cacheWritebackRange(const void* data, size_t size) {
        uintptr_t const first = (uintptr_t)data & ~(uintptr_t)15;
        uintptr_t const last = ((uintptr_t)data + size + 15) & ~(uintptr_t)15;
        data_cache_hit_writeback((void*)first, last - first);
    }

    void claimFramebuffer(uint8_t* framebuffer) {
        if (s_pending && framebuffer != s_rspFramebuffer)
            n64_graphics_rsp_sync_for_cpu();
        if (!s_pending) {
            cacheWritebackInvalidateFramebuffer(framebuffer);
            s_rspFramebuffer = framebuffer;
            s_rspSpriteSource = nullptr;
        }
    }
}

void n64_graphics_rsp_init() {
    rspq_init();
    s_overlayId = rspq_overlay_register(&rsp_graphics);
    s_textSlotsInFlight = 0;
    s_textSlot = 0;
}

bool n64_graphics_rsp_fill_rect(uint8_t* framebuffer,
                                int x1, int y1, int x2, int y2,
                                uint8_t color) {
    assert(framebuffer != nullptr);
    assert(x1 >= 0 && x1 <= x2 && x2 < 128);
    assert(y1 >= 0 && y1 <= y2 && y2 < 128);

    // Hand ownership of the PICO framebuffer to the RSP. Invalidate as well
    // as writing back: a later CPU access must not evict an old line over
    // pixels the RSP has produced in the meantime.
    claimFramebuffer(framebuffer);

    uint32_t const bounds = ((uint32_t)x1 << 24)
                          | ((uint32_t)x2 << 16)
                          | ((uint32_t)y1 << 8)
                          | (uint32_t)y2;
    rspq_write(s_overlayId, kCmdFillRect,
               PhysicalAddr(framebuffer), bounds, color & 15u);
    rspq_flush();
    s_pending = true;
    return true;
}

bool n64_graphics_rsp_blit_sprite(const uint8_t* spriteSheet,
                                  uint8_t* framebuffer,
                                  int sourceX, int sourceY,
                                  int destX, int destY,
                                  int width, int height,
                                  bool flipX, bool flipY) {
    assert(spriteSheet != nullptr && framebuffer != nullptr);
    assert(sourceX >= 0 && sourceX < 128 && sourceY >= 0 && sourceY < 128);
    assert(destX >= 0 && destX + width <= 128);
    assert(destY >= 0 && destY + height <= 128);
    assert(width > 0 && width <= 128 && height > 0 && height <= 128);

    claimFramebuffer(framebuffer);
    if (spriteSheet != s_rspSpriteSource) {
        // Source pixels are read-only while commands are in flight. CPU reads
        // may continue, but sset/reload/memory writes are observation barriers.
        cacheWritebackRange(spriteSheet, kFramebufferBytes);
        s_rspSpriteSource = spriteSheet;
    }

    uint32_t const dest = ((uint32_t)destX << 24)
                        | ((uint32_t)destY << 16)
                        | ((uint32_t)width << 8)
                        | (uint32_t)height;
    uint32_t const source = ((uint32_t)sourceX << 24)
                          | ((uint32_t)sourceY << 16)
                          | ((uint32_t)flipX << 1)
                          | (uint32_t)flipY;
    rspq_write(s_overlayId, kCmdBlitSprite,
               PhysicalAddr(spriteSheet), PhysicalAddr(framebuffer),
               dest, source);
    rspq_flush();
    s_pending = true;
    return true;
}

bool n64_graphics_rsp_text_run(const char* text, uint32_t length,
                               uint8_t* framebuffer, int x, int y,
                               uint8_t foreground,
                               int clipX0, int clipY0,
                               int clipX1, int clipY1) {
    if (text == nullptr || framebuffer == nullptr || length == 0 ||
        length > kTextSlotBytes || x < -127 || x > 127 ||
        y < -127 || y > 127)
        return false;
    if (clipX0 < 0 || clipY0 < 0 || clipX1 > 127 || clipY1 > 127 ||
        clipX0 > clipX1 || clipY0 > clipY1)
        return false;

    claimFramebuffer(framebuffer);
    if (s_textSlotsInFlight == kTextSlotCount) {
        n64_graphics_rsp_sync_for_cpu();
        s_textSlotsInFlight = 0;
    }

    unsigned const slot = s_textSlot;
    for (unsigned row = 0; row < kTextGlyphRows; ++row) {
        int const py = y + (int)row;
        for (unsigned glyph = 0; glyph < length; ++glyph) {
            unsigned char const ch = (unsigned char)text[glyph];
            uint8_t bits = defaultFontBinaryData[ch * 8u + row];
            for (unsigned col = 0; col < 4; ++col) {
                int const px = x + (int)glyph * 4 + (int)col;
                if (py < clipY0 || py > clipY1 ||
                    px < clipX0 || px > clipX1)
                    bits = (uint8_t)(bits & ~(uint8_t)(1u << col));
            }
            s_textStaging[slot][row * kTextSlotBytes + glyph] = bits;
        }
    }
    TextParams &params = s_textParams[slot];
    params.x = (int16_t)x;
    params.y = (int16_t)y;
    params.length = (uint8_t)length;
    params.foreground = foreground & 0x0f;
    params.clipX0 = (uint8_t)clipX0;
    params.clipY0 = (uint8_t)clipY0;
    params.clipX1 = (uint8_t)clipX1;
    params.clipY1 = (uint8_t)clipY1;
    std::memset(params.reserved, 0, sizeof(params.reserved));
    // The slots are 16-byte aligned. Write back the complete expanded slot so
    // a DMA implementation that rounds a transfer up to a cache line never
    // sees a stale tail from a previous, longer string.
    cacheWritebackRange(s_textStaging[slot], kTextGlyphSlotBytes);
    cacheWritebackRange(&params, sizeof(params));

    rspq_write(s_overlayId, kCmdTextRun,
               PhysicalAddr(framebuffer), 0,
               PhysicalAddr(s_textStaging[slot]), PhysicalAddr(&params));
    rspq_flush();
    s_pending = true;
    ++s_textSlotsInFlight;
    s_textSlot = (s_textSlot + 1) % kTextSlotCount;
    return true;
}

#if defined(FAKE08_GFX_RSP_TEXT_TEST)
namespace {
    alignas(16) uint8_t s_textTestCpu[kFramebufferBytes];
    alignas(16) uint8_t s_textTestRsp[kFramebufferBytes];

    void textTestRenderCpu(const char* text, unsigned length,
                           uint8_t* framebuffer, int x, int y,
                           uint8_t foreground,
                           int clipX0, int clipY0,
                           int clipX1, int clipY1) {
        for (unsigned row = 0; row < 5; ++row) {
            int const py = y + (int)row;
            if (py < 0 || py > 127 || py < clipY0 || py > clipY1)
                continue;
            for (unsigned glyph = 0; glyph < length; ++glyph) {
                uint8_t const bits = defaultFontBinaryData[
                    (unsigned char)text[glyph] * 8u + row];
                for (unsigned col = 0; col < 4; ++col) {
                    int const px = x + (int)glyph * 4 + (int)col;
                    if (px < 0 || px > 127 || px < clipX0 || px > clipX1 ||
                        !(bits & (uint8_t)(1u << col)))
                        continue;
                    uint8_t &dst = framebuffer[py * 64 + px / 2];
                    if (px & 1)
                        dst = (uint8_t)((dst & 0x0f) | (foreground << 4));
                    else
                        dst = (uint8_t)((dst & 0xf0) | foreground);
                }
            }
        }
    }

    bool textTestCase(const char* text, unsigned length, int x, int y,
                      uint8_t foreground,
                      int clipX0, int clipY0, int clipX1, int clipY1,
                      unsigned caseNo) {
        for (size_t i = 0; i < kFramebufferBytes; ++i) {
            uint8_t const value = (uint8_t)((i * 37u + caseNo * 11u + 0x5a) & 0xff);
            s_textTestCpu[i] = value;
            s_textTestRsp[i] = value;
        }
        textTestRenderCpu(text, length, s_textTestCpu, x, y, foreground,
                          clipX0, clipY0, clipX1, clipY1);
        if (!n64_graphics_rsp_text_run(text, length, s_textTestRsp, x, y,
                                       foreground, clipX0, clipY0,
                                       clipX1, clipY1))
            return false;
        n64_graphics_rsp_sync_for_cpu();
        bool const match = std::memcmp(s_textTestCpu, s_textTestRsp,
                                       kFramebufferBytes) == 0;
        if (!match) {
            size_t first = 0;
            while (first < kFramebufferBytes &&
                   s_textTestCpu[first] == s_textTestRsp[first])
                ++first;
            debugf("RSP text diff FAIL case=%u x=%d y=%d color=%u clip=%d..%d,%d..%d\n",
                   caseNo, x, y, foreground, clipX0, clipX1, clipY0, clipY1);
            debugf("RSP text diff first=%u cpu=%02x rsp=%02x\n",
                   (unsigned)first, s_textTestCpu[first], s_textTestRsp[first]);
        }
        return match;
    }
}

void n64_graphics_rsp_text_selftest() {
    static const char kGlyphs[] = {
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
        0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
        0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
        0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f,
        0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37,
        0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f,
        0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47,
        0x48, 0x49, 0x4a, 0x4b, 0x4c, 0x4d, 0x4e, 0x4f
    };
    unsigned passed = 0;
    unsigned total = 0;
    for (int x : {-3, 0, 1, 5, 123}) {
        for (int y : {-2, 0, 1, 120, 126}) {
            for (uint8_t color = 0; color < 16; ++color) {
                for (int clip : {0, 1, 31, 64, 127}) {
                    ++total;
                    if (textTestCase(kGlyphs, sizeof(kGlyphs), x, y, color,
                                     clip, clip, 127, 127, total))
                        ++passed;
                }
            }
        }
    }
    // Exercise the fixed-stride staging path with a short run as well as the
    // full 64-character stress case above.
    ++total;
    if (textTestCase(kGlyphs, 7, 3, 4, 5, 0, 0, 127, 127, total))
        ++passed;
    debugf("RSP text diff: %u/%u packed framebuffer cases match\n", passed, total);
}
#endif

void n64_graphics_rsp_sync_for_cpu() {
    if (!s_pending)
        return;

    // A syncpoint waits for our last framebuffer command without waiting for
    // the RDP to finish presenting older frames.  This is the observation
    // barrier used by pget, CPU blitters, screen-memory access, and VI upload.
    rspq_syncpoint_t const done = rspq_syncpoint_new();
    rspq_syncpoint_wait(done);
    cacheInvalidateFramebuffer(s_rspFramebuffer);
    s_pending = false;
    s_textSlotsInFlight = 0;
    s_rspFramebuffer = nullptr;
    s_rspSpriteSource = nullptr;
}
