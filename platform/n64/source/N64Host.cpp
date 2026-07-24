#include <cstdlib>

#include <libdragon.h>

#include "../../../source/host.h"
#include "../../../source/hostVmShared.h"
#include "../../../source/nibblehelpers.h"
#include "../../../source/filehelpers.h"

// PICO-8's native framebuffer is a fixed 128x128 4bpp indexed image. Rather
// than fight VI's 4:3 stretch math for a first pass, pick a custom
// resolution that's an exact 2x multiple so drawFrame can nearest-neighbor
// double every pixel with no distortion and no per-row remainder handling.
static const resolution_t kN64Resolution = {
    .width = 256,
    .height = 256,
    .interlaced = INTERLACE_OFF,
    .aspect_ratio = 1.0f,
    .overscan_margin = 0,
};

static const int kPicoScreenSize = 128;

// PICO-8's synth always mixes at a fixed 22050Hz (see source/Audio.cpp) --
// libdragon's audio_init() plays back at whatever rate it's given, so no
// resampling is needed. 4 buffers matches libdragon's own audioplayer/
// videoplayer examples' choice for glitch-free playback headroom.
static const int kAudioSampleRate = 22050;
static const int kAudioNumBuffers = 4;

static uint32_t targetFrameTimeMs = 0;
static uint64_t lastFrameTimeMs = 0;

// Kiosk/flashcart-loader direct-boot: platform/n64/Makefile's `directboot`
// target can append a single cart to the ROM image at this fixed PI offset,
// preceded by an 8-byte big-endian [magic][size] header (see the Makefile
// for the exact layout). This mirrors the wonderswan sister port's
// PI-DMA-at-+0x200000 convention, except PICO-8 carts have no self-describing
// footer to validate against like WonderSwan ROMs do, so we write our own
// magic+size header instead of size-probing candidate lengths.
static const uint32_t kCartPiBase = 0x10000000u;
static const uint32_t kDirectBootOffset = 0x00200000u;
static const uint32_t kDirectBootMagic = 0x46384e36u; // "F8N6"
static const uint32_t kDirectBootHeaderSize = 8;
static const size_t kDirectBootMaxSize = 8 * 1024 * 1024;

static unsigned char* s_directBootCartData = nullptr;
static size_t s_directBootCartSize = 0;

static bool dirHasCarts(const char* path) {
    dir_t entry;
    int result = dir_findfirst(path, &entry);
    while (result == 0) {
        if (entry.d_type == DT_REG && isCartFile(entry.d_name)) {
            return true;
        }
        result = dir_findnext(path, &entry);
    }
    return false;
}

// dma_read() writes through the uncached alias, so the CPU's cached view of
// dst would otherwise return stale lines -- invalidate before every read,
// same as the wonderswan port's ws_romstream.c does around its cart DMA.
static void directBootDmaRead(void* dst, uint32_t offset, size_t len) {
    data_cache_hit_invalidate(dst, len);
    dma_read(dst, kCartPiBase + kDirectBootOffset + offset, len);
}

static void probeDirectBootCart() {
    // data_cache_hit_invalidate() (called by directBootDmaRead) asserts both
    // the buffer address and length are 16-byte aligned/sized, so the probe
    // reads a full 16-byte block even though only the first 8 bytes (the
    // magic+size header) are meaningful.
    alignas(16) uint8_t probe[16];
    directBootDmaRead(probe, 0, sizeof(probe));

    uint32_t magic = ((uint32_t)probe[0] << 24) | ((uint32_t)probe[1] << 16) |
                      ((uint32_t)probe[2] << 8) | (uint32_t)probe[3];
    if (magic != kDirectBootMagic) {
        return;
    }

    uint32_t size = ((uint32_t)probe[4] << 24) | ((uint32_t)probe[5] << 16) |
                     ((uint32_t)probe[6] << 8) | (uint32_t)probe[7];
    if (size == 0 || size > kDirectBootMaxSize) {
        debugf("N64Host: directboot header found but size %u looks bogus, ignoring\n", size);
        return;
    }

    // Same alignment requirement applies to the cart-data buffer/read below,
    // so round the allocation up to a 16-byte multiple; the exact cart size
    // (not the padded one) is still what gets stored/returned.
    size_t alignedSize = (size + 15) & ~size_t(15);
    unsigned char* buffer = (unsigned char*)aligned_alloc(16, alignedSize);
    if (buffer == nullptr) {
        debugf("N64Host: directboot cart is %u bytes, aligned_alloc failed\n", size);
        return;
    }

    directBootDmaRead(buffer, kDirectBootHeaderSize, alignedSize);

    s_directBootCartData = buffer;
    s_directBootCartSize = size;
    debugf("N64Host: directboot cart found, %u bytes\n", size);
}

Host::Host(int windowWidth, int windowHeight) {
    debug_init(DEBUG_FEATURE_LOG_EMU | DEBUG_FEATURE_FILE_SD);
    debugf("N64Host: debug_init done\n");

    dfs_init(DFS_DEFAULT_LOCATION);
    debugf("N64Host: dfs_init done\n");

    display_init(kN64Resolution, DEPTH_32_BPP, 2, GAMMA_NONE, FILTERS_DISABLED);
    debugf("N64Host: display_init done\n");

    joypad_init();
    debugf("N64Host: joypad_init done\n");

    // Storage priority, mirroring the wonderswan sister port's cascade:
    // - DFS-baked carts under rom:/carts (a "menu" build with bundled
    //   carts) skip the direct-boot probe entirely, since a real cart
    //   could otherwise false-positive against baked ROM bytes.
    // - Otherwise, probe for a flashcart-loader-style direct-boot cart
    //   appended at +0x200000.
    // Either way, listcarts()/listdirs() browse whichever of sd:/p8carts
    // or rom:/carts actually has content, preferring the SD card since
    // it's writable/swappable without a rebuild.
    bool dfsHasCarts = dirHasCarts("rom:/carts");
    if (!dfsHasCarts) {
        probeDirectBootCart();
    }

    std::string cartDirectory = dirHasCarts("sd:/p8carts") ? "sd:/p8carts" : "rom:/carts";

    setPlatformParams(
        kN64Resolution.width,
        kN64Resolution.height,
        0,
        0,
        0,
        "",
        "",
        cartDirectory
    );

    debugf("N64Host: booted, display %dx%d, cart directory %s\n",
        kN64Resolution.width, kN64Resolution.height, cartDirectory.c_str());
}

void Host::setPlatformParams(
    int windowWidth,
    int windowHeight,
    uint32_t sdlWindowFlags,
    uint32_t sdlRendererFlags,
    uint32_t sdlPixelFormat,
    std::string logFilePrefix,
    std::string customBiosLua,
    std::string cartDirectory)
{
    (void)windowWidth;
    (void)windowHeight;
    (void)sdlWindowFlags;
    (void)sdlRendererFlags;
    (void)sdlPixelFormat;

    _logFilePrefix = logFilePrefix;
    _customBiosLua = customBiosLua;
    _cartDirectory = cartDirectory;
}

const char* Host::logFilePrefix() {
    return _logFilePrefix.c_str();
}

std::string Host::customBiosLua() {
    return _customBiosLua;
}

std::string Host::getCartDirectory() {
    return _cartDirectory;
}

void Host::oneTimeSetup(Audio* audio) {
    (void)audio; // Vm::GameLoop calls back into Audio::FillAudioBuffer directly; Host never touches it.
    audio_init(kAudioSampleRate, kAudioNumBuffers);
    debugf("N64Host: audio_init done (%d Hz, %d buffers)\n", kAudioSampleRate, kAudioNumBuffers);
}

void Host::oneTimeCleanup() {
    audio_close();
    display_close();
}

void Host::setTargetFps(int targetFps) {
    targetFrameTimeMs = 1000 / targetFps;
}

bool Host::shouldRunMainLoop() {
    return true;
}

bool Host::shouldQuit() {
    return false;
}

void Host::changeStretch() {
    // N64 has no windowed/keyboard resize concept; stretch is fixed.
}

void Host::forceStretch(StretchOption newStretch) {
    (void)newStretch;
}

void Host::waitForTargetFps() {
    uint64_t now = get_ticks_ms();
    uint64_t elapsed = now - lastFrameTimeMs;

    if (elapsed < targetFrameTimeMs) {
        wait_ms(targetFrameTimeMs - elapsed);
    }

    lastFrameTimeMs = get_ticks_ms();
}

InputState_t Host::scanInput() {
    joypad_poll();

    joypad_buttons_t held = joypad_get_buttons(JOYPAD_PORT_1);
    joypad_buttons_t pressed = joypad_get_buttons_pressed(JOYPAD_PORT_1);
    joypad_inputs_t inputs = joypad_get_inputs(JOYPAD_PORT_1);

    uint8_t kHeld = 0;
    if (held.d_left  || inputs.stick_x < -32) kHeld |= P8_KEY_LEFT;
    if (held.d_right || inputs.stick_x > 32)  kHeld |= P8_KEY_RIGHT;
    if (held.d_up    || inputs.stick_y > 32)  kHeld |= P8_KEY_UP;
    if (held.d_down  || inputs.stick_y < -32) kHeld |= P8_KEY_DOWN;
    if (held.a)     kHeld |= P8_KEY_O;
    if (held.b)     kHeld |= P8_KEY_X;
    if (held.start) kHeld |= P8_KEY_PAUSE;

    uint8_t kDown = 0;
    if (pressed.d_left)  kDown |= P8_KEY_LEFT;
    if (pressed.d_right) kDown |= P8_KEY_RIGHT;
    if (pressed.d_up)    kDown |= P8_KEY_UP;
    if (pressed.d_down)  kDown |= P8_KEY_DOWN;
    if (pressed.a)       kDown |= P8_KEY_O;
    if (pressed.b)       kDown |= P8_KEY_X;
    if (pressed.start)   kDown |= P8_KEY_PAUSE;

    return InputState_t { kDown, kHeld, 0, 0, 0, false, "" };
}

void Host::drawFrame(uint8_t* picoFb, uint8_t* screenPaletteMap, uint8_t drawMode) {
    (void)drawMode; // TODO(task 10): honor pause-menu shrink/rotate draw modes.

    surface_t* disp = display_get();
    uint32_t stride = disp->stride;

    for (int y = 0; y < kPicoScreenSize; y++) {
        uint8_t* rowA = (uint8_t*)disp->buffer + (size_t)(y * 2) * stride;
        uint8_t* rowB = rowA + stride;

        for (int x = 0; x < kPicoScreenSize; x++) {
            uint8_t c = getPixelNibble(x, y, picoFb);
            Color col = GetPaletteColors()[screenPaletteMap[c] & 0x8f];
            uint32_t packed = color_to_packed32(RGBA32(col.Red, col.Green, col.Blue, col.Alpha));

            uint32_t* pA = (uint32_t*)rowA + (x * 2);
            uint32_t* pB = (uint32_t*)rowB + (x * 2);
            pA[0] = packed;
            pA[1] = packed;
            pB[0] = packed;
            pB[1] = packed;
        }
    }

    display_show(disp);
}

bool Host::shouldFillAudioBuff() {
    return audio_can_write();
}

void* Host::getAudioBufferPointer() {
    // Only called right after shouldFillAudioBuff() returned true, so the
    // blocking wait audio_write_begin() documents is never actually hit.
    return audio_write_begin();
}

size_t Host::getAudioBufferSize() {
    return audio_get_buffer_length();
}

void Host::playFilledAudioBuffer() {
    audio_write_end();
}

std::vector<std::string> Host::listcarts() {
    std::vector<std::string> carts;

    dir_t entry;
    int result = dir_findfirst(_cartDirectory.c_str(), &entry);
    while (result == 0) {
        if (entry.d_type == DT_REG && isCartFile(entry.d_name)) {
            carts.push_back(entry.d_name);
        }
        result = dir_findnext(_cartDirectory.c_str(), &entry);
    }

    return carts;
}

std::vector<std::string> Host::listdirs() {
    std::vector<std::string> dirs;

    dir_t entry;
    int result = dir_findfirst(_cartDirectory.c_str(), &entry);
    while (result == 0) {
        if (entry.d_type == DT_DIR && entry.d_name[0] != '.') {
            dirs.push_back(entry.d_name);
        }
        result = dir_findnext(_cartDirectory.c_str(), &entry);
    }

    return dirs;
}

bool Host::getDirectBootCart(const unsigned char** cartData, size_t* cartSize) {
    if (s_directBootCartData == nullptr) {
        return false;
    }

    *cartData = s_directBootCartData;
    *cartSize = s_directBootCartSize;
    return true;
}
