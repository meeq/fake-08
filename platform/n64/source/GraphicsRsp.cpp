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
    alignas(16) uint8_t s_textStaging[kTextSlotCount][kTextSlotBytes];
    alignas(16) TextParams s_textParams[kTextSlotCount];
    unsigned s_textSlotsInFlight;
    unsigned s_textSlot;
    const uint8_t* s_textFontSource;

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
    s_textFontSource = nullptr;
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
    std::memcpy(s_textStaging[slot], text, length);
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
    // The slots are 16-byte aligned. Write back the complete slot so a DMA
    // implementation that rounds a transfer up to a cache line never sees a
    // stale tail from a previous, longer string.
    cacheWritebackRange(s_textStaging[slot], kTextSlotBytes);
    cacheWritebackRange(&params, sizeof(params));
    if (s_textFontSource != defaultFontBinaryData) {
        cacheWritebackRange(defaultFontBinaryData, 2048);
        s_textFontSource = defaultFontBinaryData;
    }

    rspq_write(s_overlayId, kCmdTextRun,
               PhysicalAddr(framebuffer), PhysicalAddr(defaultFontBinaryData),
               PhysicalAddr(s_textStaging[slot]), PhysicalAddr(&params));
    rspq_flush();
    s_pending = true;
    ++s_textSlotsInFlight;
    s_textSlot = (s_textSlot + 1) % kTextSlotCount;
    return true;
}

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
