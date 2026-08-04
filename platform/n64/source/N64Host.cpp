#include <cstdlib>
#include <cstring>

#include <libdragon.h>

#include "../../../source/host.h"
#include "../../../source/hostVmShared.h"
#include "../../../source/cartbundle.h"
#include "../../../source/filehelpers.h"

#include "AudioRsp.h"
#if defined(FAKE08_GFX_RSP_CMDS)
#include "GraphicsRsp.h"
#endif
#if defined(FAKE08_LUA_TRACE_JIT)
#include "LuaTraceJit.h"
#endif

#if defined(FAKE08_N64_REPLAY_COUNTER)
extern "C" {
volatile uint32_t g_n64_replay_poll = 0;
#if defined(FAKE08_N64_REPLAY_CONTRACT)
volatile uint32_t g_n64_replay_f = 0;
volatile uint16_t g_n64_replay_raw = 0;
volatile int8_t g_n64_replay_sx = 0;
volatile int8_t g_n64_replay_sy = 0;
// 0xffff holds a replay build before its first controller poll. This gives
// n64-ares time to attach and arm an early input span without shifting the
// recorded game timeline; the helper writes n last when it arms the span.
volatile uint16_t g_n64_replay_n = 0xffff;
volatile uint32_t g_n64_replay_seq = 0;
#if defined(FAKE08_N64_REPLAY_TABLE)
struct N64ReplayTableEvent {
    uint32_t frame;
    uint32_t input;
};
// The table is loaded once by the host debugger while the first poll is
// parked.  Thereafter the guest selects events locally; no per-transition
// debugger rendezvous can perturb the replay or the timing profile.
volatile N64ReplayTableEvent g_n64_replay_table[1024];
volatile uint32_t g_n64_replay_table_count = 0xffffffffu;
#endif
__attribute__((noinline)) void n64_replay_sync() {
    asm volatile("" ::: "memory");
}
#endif
}
#endif

// Keep a standard 320x240 scanout even though PICO-8 is 128x128. On NTSC N64
// hardware, 16-bit framebuffers narrower than 320 pixels cannot safely use
// FILTERS_DISABLED (libdragon guards the VI hardware bug). The PICO-8 image is
// therefore drawn unscaled in the center, with the RDP clearing the border.
static const resolution_t kN64Resolution = {
    .width = 320,
    .height = 240,
    .interlaced = INTERLACE_OFF,
    .aspect_ratio = 4.0f / 3.0f,
    .overscan_margin = 0,
};

static const int kPicoScreenSize = 128;
static const int kPicoScreenX = (320 - kPicoScreenSize) / 2;
static const int kPicoScreenY = (240 - kPicoScreenSize) / 2;

// drawFrame hands the whole 128x128 PICO-8 screen to the RDP as a CI4
// (4bpp paletted) texture and lets the texture unit do the palette lookup
// in hardware, instead of a CPU loop doing a lookup+write per pixel. PICO-8's
// own nibble packing (nibblehelpers.cpp: even x -> low
// nibble, odd x -> high nibble) is the mirror image of RDP's CI4 convention
// (leftmost pixel -> high nibble, confirmed against libdragon's
// tools/mksprite/mksprite.c), so picoFb can't be handed to RDP as-is --
// s_ci4Buffer holds a nibble-swapped copy, refreshed every frame.
static const int kPicoCi4BufferSize = kPicoScreenSize * kPicoScreenSize / 2;
static const int kDisplayBuffers = 2;
alignas(8) static uint8_t s_ci4Buffer[kDisplayBuffers][kPicoCi4BufferSize];

struct N64FrameUpload {
    surface_t* display;
    volatile bool busy;
};

static N64FrameUpload s_frameUploads[kDisplayBuffers] {};
static unsigned s_ci4Slot = 0;

// The 16-entry TLUT (screenPaletteMap+palette resolved down to one RGBA16
// color per nibble value) that gives the CI4 texture its colors.
alignas(8) static uint16_t s_tlut[16];
alignas(8) static uint16_t s_tlutUpload[kDisplayBuffers][16];
static bool s_tlutValid = false;

// rdpq_detach_show protects the display surface until RDP finishes, but it
// knows nothing about the separate CI4/TLUT buffers that supplied the texture.
// Tie each upload slot to that same RDP-full callback so the CPU cannot rewrite
// a texture while RDP is still loading it. The callback still presents the
// framebuffer asynchronously, preserving CPU/RDP overlap.
static void n64_frame_upload_done(void* arg) {
    N64FrameUpload* upload = static_cast<N64FrameUpload*>(arg);
    display_show(upload->display);
    upload->busy = false;
}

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

static const unsigned char* s_directBootCartData = nullptr;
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

// A PICO-8 multi-cart export's data.pod, appended verbatim at the direct-boot
// offset. The pod has no total-length field, so walk its CFIL entries (76-byte
// header: magic, u32 zero, u32 content size, name[64]) to size it, then DMA
// the whole thing and hand it to CartBundle. Entry offsets are unaligned and
// directBootDmaRead requires 16-byte-aligned windows, so each header read
// pulls an aligned 96-byte window around it.
static void probeDirectBootPod() {
    const size_t kPodHeaderSize = 0x4c;
    const size_t kEntryHeaderSize = 76;
    alignas(16) uint8_t win[96];

    directBootDmaRead(win, 0x20, 32);
    uint32_t count = (uint32_t)win[0xc] | ((uint32_t)win[0xd] << 8) |
                     ((uint32_t)win[0xe] << 16) | ((uint32_t)win[0xf] << 24);
    // The CPODD magic already matched, so from here every anomaly is real
    // corruption (bad build, bad SD copy, PI trouble) -- halt at the point
    // of deviance instead of limping into a Lua error three layers later.
    assertf(count > 0 && count <= 64,
        "direct-boot pod entry count %lu is not in 1..64", (unsigned long)count);

    size_t offset = kPodHeaderSize;
    for (uint32_t entry = 0; entry < count; entry++) {
        size_t base = offset & ~(size_t)15;
        size_t delta = offset - base;
        directBootDmaRead(win, base, sizeof(win));
        assertf(memcmp(win + delta, "CFIL", 4) == 0,
            "direct-boot pod entry %lu at +0x%x is missing its CFIL magic",
            (unsigned long)entry, (unsigned)offset);
        uint32_t contentSize =
            (uint32_t)win[delta + 8] | ((uint32_t)win[delta + 9] << 8) |
            ((uint32_t)win[delta + 10] << 16) |
            ((uint32_t)win[delta + 11] << 24);
        //Check before adding, not after. size_t is 32 bits here, contentSize
        //comes straight off the cartridge, and offset + kEntryHeaderSize +
        //contentSize wraps for a corrupt size near 0xffffffff -- which would
        //land the sum back under the cap and wave the entry through.
        assertf(offset + kEntryHeaderSize <= kDirectBootMaxSize &&
                contentSize <= kDirectBootMaxSize - offset - kEntryHeaderSize,
            "direct-boot pod entry %lu runs past the %u-byte payload cap",
            (unsigned long)entry, (unsigned)kDirectBootMaxSize);
        offset += kEntryHeaderSize + contentSize;
    }

    size_t total = offset;
    size_t alignedSize = (total + 15) & ~(size_t)15;
    uint8_t* buffer = (uint8_t*)aligned_alloc(16, alignedSize);
    if (buffer == nullptr) {
        debugf("N64Host: pod is %u bytes, aligned_alloc failed\n",
            (unsigned)total);
        return;
    }
    directBootDmaRead(buffer, 0, alignedSize);

    std::string err;
    bool loaded = CartBundle::loadPod(buffer, total, &err);
    free(buffer);
    assertf(loaded, "direct-boot pod rejected: %s", err.c_str());

    const std::vector<uint8_t>* boot = CartBundle::find(CartBundle::bootCart());
    s_directBootCartData = boot->data();
    s_directBootCartSize = boot->size();
    debugf("N64Host: direct-boot pod found, %u bytes, %u carts, booting %s\n",
        (unsigned)total, (unsigned)CartBundle::cartCount(),
        CartBundle::bootCart().c_str());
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
        if (memcmp(probe, "CPODD", 5) == 0) {
            probeDirectBootPod();
        }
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

    display_init(kN64Resolution, DEPTH_16_BPP, kDisplayBuffers,
                 GAMMA_NONE, FILTERS_DISABLED);
    debugf("N64Host: display_init done\n");

    rdpq_init();
    debugf("N64Host: rdpq_init done\n");

#if defined(FAKE08_LUA_TRACE_JIT)
    n64_lua_trace_jit_init();
#endif

#if defined(FAKE08_GFX_RSP_CMDS)
    n64_graphics_rsp_init();
    debugf("N64Host: RSP graphics overlay registered\n");
#if defined(FAKE08_GFX_RSP_TEXT_TEST)
    n64_graphics_rsp_text_selftest();
#endif
#endif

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

    //after setPlatformParams, which would otherwise clear the prefix this sets
    initStorage(cartDirectory);
    loadSettingsIni();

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
    (void)audio; // n64_audio_rsp_fill_buffer (called from vm.cpp) takes the Audio* directly; Host never touches it.
    audio_init(kAudioSampleRate, kAudioNumBuffers);
    debugf("N64Host: audio_init done (%d Hz, %d buffers)\n", kAudioSampleRate, kAudioNumBuffers);

    n64_audio_rsp_init();
    debugf("N64Host: RSP synth overlay registered\n");
}

void Host::oneTimeCleanup() {
    saveSettingsIni();
    audio_close();
    rdpq_close();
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
#if defined(FAKE08_N64_REPLAY_COUNTER)
#if defined(FAKE08_N64_REPLAY_TABLE)
    while (g_n64_replay_table_count == 0xffffffffu) {
        wait_ms(1);
    }
#else
#if defined(FAKE08_N64_REPLAY_CONTRACT)
    // A replay build deliberately parks before poll 1. The contract writer
    // can attach after ares' readiness probes, arm the first span, and then
    // release us without losing the early title-screen inputs.
    while (g_n64_replay_n == 0xffff) {
        // Do not tight-spin here: yielding to the timer keeps VI, audio, and
        // emulator-side event processing alive while gdb is attaching.
        wait_ms(1);
    }
#endif
#endif
    // n64-ares stops at joypad_poll's entry. Increment immediately before the
    // call so the value it observes and the value recorded after return name
    // the same physical poll, even when one PICO-8 frame performs two scans.
    ++g_n64_replay_poll;
#endif
    joypad_poll();

    joypad_buttons_t held = joypad_get_buttons(JOYPAD_PORT_1);
    joypad_buttons_t pressed = joypad_get_buttons_pressed(JOYPAD_PORT_1);
    joypad_inputs_t inputs = joypad_get_inputs(JOYPAD_PORT_1);

#if defined(FAKE08_N64_REPLAY_CONTRACT)
#if defined(FAKE08_N64_REPLAY_TABLE)
    static uint32_t replayTableCursor = 0;
    static uint16_t previousTableRaw = 0;
    uint16_t replayRaw = held.raw;
    uint32_t const replayTableCount = g_n64_replay_table_count;
    if (replayTableCount != 0xffffffffu && replayTableCount != 0) {
        while (replayTableCursor + 1 < replayTableCount
               && g_n64_replay_poll >= g_n64_replay_table[replayTableCursor + 1].frame) {
            ++replayTableCursor;
        }
        if (g_n64_replay_poll >= g_n64_replay_table[0].frame) {
            N64ReplayTableEvent const event = {
                g_n64_replay_table[replayTableCursor].frame,
                g_n64_replay_table[replayTableCursor].input,
            };
            replayRaw = event.input & 0xffff;
            inputs.stick_x = (int8_t)(event.input >> 16);
            inputs.stick_y = (int8_t)(event.input >> 24);
            held.raw = replayRaw;
            pressed.raw = replayRaw & (uint16_t)~previousTableRaw;
            previousTableRaw = replayRaw;
        }
    }
#else
    // The replay helper arms absolute input spans. Between spans input is
    // forced neutral; at a span boundary the hook lets gdb arm the next one
    // while the CPU is stopped before this poll is consumed.
    static uint16_t previousReplayRaw = 0;
    uint16_t replayN = g_n64_replay_n;
    if (replayN != 0) {
        uint32_t replayF = g_n64_replay_f;
        if (g_n64_replay_poll >= replayF + replayN) {
            uint32_t const oldF = replayF;
            uint16_t const oldN = replayN;
            ++g_n64_replay_seq;
            n64_replay_sync();
            replayF = g_n64_replay_f;
            replayN = g_n64_replay_n;
            // If the debugger disappeared while stopped in the hook, return
            // control to the live pad instead of leaving a stale span armed.
            if (replayF == oldF && replayN == oldN) {
                g_n64_replay_n = replayN = 0;
            }
        }

        if (replayN != 0) {
            uint16_t replayRaw = 0;
            if (g_n64_replay_poll >= replayF
                && g_n64_replay_poll < replayF + replayN) {
                replayRaw = g_n64_replay_raw;
                inputs.stick_x = g_n64_replay_sx;
                inputs.stick_y = g_n64_replay_sy;
            } else {
                inputs.stick_x = 0;
                inputs.stick_y = 0;
            }
            held.raw = replayRaw;
            pressed.raw = replayRaw & (uint16_t)~previousReplayRaw;
            previousReplayRaw = replayRaw;
        }
    } else {
        previousReplayRaw = 0;
    }
#endif
#endif

#if defined(FAKE08_N64_REPLAY_TRACE)
    // n64-ares consumes transition-only traces in this exact format. The
    // fixed performance seed and poll ordinal make the resulting script a
    // deterministic input timeline rather than a wall-clock recording.
    static bool traceInitialized = false;
    static uint16_t previousRaw = 0;
    static int8_t previousStickX = 0;
    static int8_t previousStickY = 0;
    uint16_t const raw = held.raw;
    if (!traceInitialized || raw != previousRaw
        || inputs.stick_x != previousStickX
        || inputs.stick_y != previousStickY) {
        debugf("[input] f=%lu raw=0x%04x sx=%d sy=%d\n",
               (unsigned long)g_n64_replay_poll, (unsigned)raw,
               (int)inputs.stick_x, (int)inputs.stick_y);
        traceInitialized = true;
        previousRaw = raw;
        previousStickX = inputs.stick_x;
        previousStickY = inputs.stick_y;
    }
#endif

    // The stick only sets level (held) state, so btnp() -- which menus
    // navigate with -- never fired for it. Track threshold crossings and
    // synthesize press edges ourselves.
    static uint8_t prevStickDirs = 0;
    uint8_t stickDirs = 0;
    if (inputs.stick_x < -32) stickDirs |= P8_KEY_LEFT;
    if (inputs.stick_x > 32)  stickDirs |= P8_KEY_RIGHT;
    if (inputs.stick_y > 32)  stickDirs |= P8_KEY_UP;
    if (inputs.stick_y < -32) stickDirs |= P8_KEY_DOWN;

    uint8_t kHeld = stickDirs;
    if (held.d_left)  kHeld |= P8_KEY_LEFT;
    if (held.d_right) kHeld |= P8_KEY_RIGHT;
    if (held.d_up)    kHeld |= P8_KEY_UP;
    if (held.d_down)  kHeld |= P8_KEY_DOWN;
    if (held.a)     kHeld |= P8_KEY_O;
    // Z doubles as the second action button: PICO-8 shooters put fire on
    // X, and an N64 thumb expects fire on the trigger.
    if (held.b || held.z) kHeld |= P8_KEY_X;
    if (held.start) kHeld |= P8_KEY_PAUSE;

    uint8_t kDown = stickDirs & (uint8_t)~prevStickDirs;
    prevStickDirs = stickDirs;
    if (pressed.d_left)  kDown |= P8_KEY_LEFT;
    if (pressed.d_right) kDown |= P8_KEY_RIGHT;
    if (pressed.d_up)    kDown |= P8_KEY_UP;
    if (pressed.d_down)  kDown |= P8_KEY_DOWN;
    if (pressed.a)       kDown |= P8_KEY_O;
    if (pressed.b || pressed.z) kDown |= P8_KEY_X;
    if (pressed.start)   kDown |= P8_KEY_PAUSE;

    // C buttons map to PICO-8's player-2 button set (the "extra keys"
    // convention: S/F/E/D on keyboard). POOM binds strafe left/right and
    // forward/back there, which lands them DOOM64-style on the C pad.
    uint8_t kHeld2 = 0;
    if (held.c_left)  kHeld2 |= P8_KEY_LEFT;
    if (held.c_right) kHeld2 |= P8_KEY_RIGHT;
    if (held.c_up)    kHeld2 |= P8_KEY_UP;
    if (held.c_down)  kHeld2 |= P8_KEY_DOWN;

    uint8_t kDown2 = 0;
    if (pressed.c_left)  kDown2 |= P8_KEY_LEFT;
    if (pressed.c_right) kDown2 |= P8_KEY_RIGHT;
    if (pressed.c_up)    kDown2 |= P8_KEY_UP;
    if (pressed.c_down)  kDown2 |= P8_KEY_DOWN;

    InputState_t state { kDown, kHeld, 0, 0, 0, false, "" };
    state.KDown2 = kDown2;
    state.KHeld2 = kHeld2;
    return state;
}

void Host::drawFrame(uint8_t* picoFb, uint8_t* screenPaletteMap, uint8_t drawMode) {
    (void)drawMode; // TODO(task 10): honor pause-menu shrink/rotate draw modes.

    unsigned const slot = s_ci4Slot;
    s_ci4Slot = (s_ci4Slot + 1) % kDisplayBuffers;
    N64FrameUpload* upload = &s_frameUploads[slot];
    while (upload->busy) {
        // This is only a back-pressure path. Normally two upload slots cover
        // the RDP latency; yielding keeps VI/audio interrupts live if they do
        // not. A blind round-robin was not a lifetime proof because display
        // surfaces and upload buffers are independent resources.
        wait_ms(1);
    }
    surface_t* disp = display_get();

    // Collapse screenPaletteMap+palette down to one RGBA16 color per nibble
    // value (16 entries total) -- the per-pixel version of this lookup that
    // used to run 128*128 times now only runs 16 times per frame.
    uint16_t nextTlut[16];
    for (int c = 0; c < 16; c++) {
        Color col = GetPaletteColors()[screenPaletteMap[c] & 0x8f];
        nextTlut[c] = color_to_packed16(
            RGBA32(col.Red, col.Green, col.Blue, col.Alpha));
    }
    bool const tlutChanged =
        !s_tlutValid || std::memcmp(s_tlut, nextTlut, sizeof(s_tlut)) != 0;
    if (tlutChanged) {
        std::memcpy(s_tlut, nextTlut, sizeof(s_tlut));
        std::memcpy(s_tlutUpload[slot], nextTlut, sizeof(nextTlut));
        s_tlutValid = true;
    }

    // Nibble-swap picoFb into RDP's CI4 byte order (see s_ci4Buffer's comment).
    // The swap is a per-byte bit permutation with no carry between bytes, so a
    // doubleword does eight of them with the same three operations the byte
    // version needed for one: 1024 iterations per frame instead of 8192, and
    // one eighth the load/store traffic. Both sides are 8-aligned by construction --
    // s_ci4Buffer is alignas(8), and PicoRam is alignas(8) with every mapping
    // GetP8FrameBuffer can return sitting at a multiple of 8 within it (there
    // are static_asserts on that in PicoRam.h). That alignment is load-bearing
    // rather than incidental: an unaligned ld on MIPS traps.
    static_assert(kPicoCi4BufferSize % 8 == 0,
                  "nibble swap runs a doubleword at a time");
    const uint64_t* src = reinterpret_cast<const uint64_t*>(picoFb);
    uint64_t* dst = reinterpret_cast<uint64_t*>(s_ci4Buffer[slot]);
    for (int i = 0; i < kPicoCi4BufferSize / 8; i++) {
        const uint64_t w = src[i];
        dst[i] = ((w & 0x0f0f0f0f0f0f0f0full) << 4)
               | ((w >> 4) & 0x0f0f0f0f0f0f0f0full);
    }

    // RDP addresses physical RDRAM; it is not coherent with the VR4300's
    // write-back data cache. Without this, a moving image can be assembled
    // from whichever 16-byte lines happened to have been evicted, which looks
    // exactly like horizontal tearing on hardware. rdpq_tex_blit deliberately
    // does not flush arbitrary surface buffers for the caller.
    data_cache_hit_writeback(s_ci4Buffer[slot], kPicoCi4BufferSize);
    if (tlutChanged)
        data_cache_hit_writeback(s_tlutUpload[slot], sizeof(s_tlutUpload[slot]));

    surface_t ci4Surf = surface_make_linear(
        s_ci4Buffer[slot], FMT_CI4, kPicoScreenSize, kPicoScreenSize);
    rdpq_attach(disp, NULL);

    rdpq_clear(RGBA32(0, 0, 0, 255));
    rdpq_set_mode_standard();
    rdpq_mode_tlut(TLUT_RGBA16);
    rdpq_mode_filter(FILTER_POINT);
    if (tlutChanged)
        rdpq_tex_upload_tlut(s_tlutUpload[slot], 0, 16);

    rdpq_tex_blit(&ci4Surf, kPicoScreenX, kPicoScreenY, NULL);

    upload->display = disp;
    upload->busy = true;
    rdpq_detach_cb(n64_frame_upload_done, upload);
}

#if defined(FAKE08_AUDIO_RATEPROBE)
// Is the one-fill-per-frame main loop actually keeping the DAC fed? Counts the
// gate's answers and the delivered sample rate. See AUDIO_RATEPROBE in the
// Makefile for what the numbers mean.
static uint32_t s_probeGateTrue = 0, s_probeGateFalse = 0;
static uint32_t s_probeFills = 0, s_probeStart = 0;
// A separate flag rather than `s_probeStart == 0`: TICKS_READ is the COP0 count
// register, so zero is a value it really does return once per wrap.
static bool s_probeStarted = false;
#endif

bool Host::shouldFillAudioBuff() {
    bool const can = audio_can_write();
#if defined(FAKE08_AUDIO_RATEPROBE)
    if (can && !s_probeStarted) {
        // Start before the first measured fill. Starting in
        // playFilledAudioBuffer counted that fill but omitted its production
        // time, biasing the first 128-fill window high.
        s_probeStart = TICKS_READ();
        s_probeFills = s_probeGateTrue = s_probeGateFalse = 0;
        s_probeStarted = true;
    }
    // If this never comes back false, the queue never fills, which means the
    // loop is producing samples slower than the DAC drains them.
    can ? ++s_probeGateTrue : ++s_probeGateFalse;
#endif
    return can;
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
#if defined(FAKE08_AUDIO_RATEPROBE)
    if (++s_probeFills >= 128) {
        uint32_t const us = TIMER_MICROS(TICKS_SINCE(s_probeStart));
        uint32_t const len = (uint32_t)audio_get_buffer_length();
        // 128 fills is seconds of guest time, so `us` is never really zero --
        // but this is a diagnostic, and a diagnostic that can divide by zero is
        // worse than no diagnostic.
        debugf("audio rate: %lu fills x %lu smp in %luus = %lu smp/s of %d "
               "(gate true %lu / false %lu)\n",
            (unsigned long)s_probeFills, (unsigned long)len,
            (unsigned long)us,
            us ? (unsigned long)((uint64_t)s_probeFills * len * 1000000ull / us) : 0ul,
            kAudioSampleRate,
            (unsigned long)s_probeGateTrue, (unsigned long)s_probeGateFalse);
        s_probeFills = s_probeGateTrue = s_probeGateFalse = 0;
        s_probeStart = TICKS_READ();
    }
#endif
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
