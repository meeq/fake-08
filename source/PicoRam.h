#pragma once

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <string>
#include <type_traits>
#include "filter.h"
#include "synth.h"

//Every field in the structs below is also a PICO-8 address: a cart peeks and
//pokes the very bytes these members spell out, and vm_peek2/vm_peek4 assemble
//those bytes little-endian, because that is the order real PICO-8's memory
//reads in. A multi-byte member stored in the host's native order therefore
//agrees with the cart's view only on a little-endian host.
//
//It did not agree on N64. With the camera at x=64 the bytes at 0x5f28 read
//back 0x00,0x40, so peek2(0x5f28) returned 16384. Lemmings' tile canvas reads
//%0x5f28 to decide which tiles to place, so every lookup missed and the whole
//terrain layer drew as nothing -- but only once the screen scrolled, since at
//camera 0 both byte orders agree. Store multi-byte members little-endian.
//(Same class of bug as the song/sfx bitfields below, and the same fix shape.)
template <typename T>
struct picoLE {
    using U = typename std::make_unsigned<T>::type;
    uint8_t bytes[sizeof(T)];

    operator T() const {
        U value = 0;
        for (size_t i = 0; i < sizeof(T); i++) {
            value |= (U)bytes[i] << (8 * i);
        }
        return (T)value;
    }

    picoLE& operator=(T in) {
        U value = (U)in;
        for (size_t i = 0; i < sizeof(T); i++) {
            bytes[i] = (uint8_t)(value >> (8 * i));
        }
        return *this;
    }
};

/*
0x0 	0x0fff 	Sprite sheet (0-127)
0x1000 	0x1fff 	Sprite sheet (128-255) / Map (rows 32-63) (shared)
0x2000 	0x2fff 	Map (rows 0-31)
0x3000 	0x30ff 	Sprite flags
0x3100 	0x31ff 	Music
0x3200 	0x42ff 	Sound effects
0x4300 	0x5dff 	General use (or work RAM)
0x5e00 	0x5eff 	Persistent cart data (64 numbers = 256 bytes)
0x5f00 	0x5f3f 	Draw state
0x5f40 	0x5f7f 	Hardware state
0x5f80 	0x5fff 	GPIO pins (128 bytes)
0x6000 	0x7fff 	Screen data (8k) 
*/


//used to use a bitfield union for song and sfx. but this caused problems on big endian platforms
//now use specific getter/setters that make sure bits are in the right spot
struct song {
    // The four song channels that should play, 0…63 (each msb holds a flag)
    uint8_t data[4];

    uint8_t getSfx0()const {
        return (data[0] & 0b01111111);
    }
    uint8_t getSfx1()const {
        return (data[1] & 0b01111111);
    }
    uint8_t getSfx2()const {
        return (data[2] & 0b01111111);
    }
    uint8_t getSfx3()const {
        return (data[3] & 0b01111111);
    }

    uint8_t getStart()const {
        return (data[0] & 0b10000000) >> 7;
    }
    uint8_t getLoop()const {
        return (data[1] & 0b10000000) >> 7;
    }
    uint8_t getStop()const {
        return (data[2] & 0b10000000) >> 7;
    }
    uint8_t getMode()const {
        return (data[3] & 0b10000000) >> 7;
    }
};

struct note {
    uint8_t data[2];

    void setKey(uint8_t val){
        uint8_t mask = 0b00111111;
        data[0] = (data[0] & ~mask) | (val & mask);
    }
    void setWaveform(uint8_t val){
        //waveform spans both bytes
        uint8_t val0 = val << 6;
        uint8_t mask0 = 0b11000000;
        data[0] = (data[0] & ~mask0) | (val0 & mask0);

        uint8_t val1 = val >> 2;
        uint8_t mask1 = 0b00000001;
        data[1] = (data[1] & ~mask1) | (val1 & mask1);
    }
    void setVolume(uint8_t val){
        uint8_t mask = 0b00001110;
        data[1] = (data[1] & ~mask) | ((val << 1) & mask);
    }
    void setEffect(uint8_t val){
        uint8_t mask = 0b01110000;
        data[1] = (data[1] & ~mask) | ((val << 4) & mask);
    }
    void setCustom(uint8_t val){
        uint8_t mask = 0b10000000;
        data[1] = (data[1] & ~mask) | ((val << 7) & mask);
    }


    uint8_t getKey()const {
        return (data[0] & 0b00111111);
    }
    uint8_t getWaveform()const {
        //waveform spans both bytes
        return ((data[1] & 0b00000001) << 2) + ((data[0] & 0b11000000) >> 6);
    }
    uint8_t getVolume()const {
        return ((data[1] & 0b00001110) >> 1);
    }
    uint8_t getEffect()const {
        return ((data[1] & 0b01110000) >> 4);
    }
    uint8_t getCustom()const {
        return ((data[1] & 0b10000000) >> 7);
    }
};

struct sfx {
    union
    {
        struct 
        {
            note notes[32];

            // 0: filters + editor flag
            // 1: speed (1-255)
            // 2: loop start
            // 3: loop end
            uint8_t filters;
            uint8_t speed;
            uint8_t loopRangeStart;
            uint8_t loopRangeEnd;
        };

        uint8_t data[68];
    };
};

// Audio states: music channel
struct musicChannel {
    int16_t count = -1;
    int16_t pattern = -1;
    uint8_t mask = 0;
    float volume_music = 0.5f;
    float volume_sfx = 0.5f;
    float fade_volume = 0.f;
    float fade_volume_step = 0.f;
    double offset = -1;
    float length = 0;
};

// SFX playback state
struct sfx_state {
    int16_t sfx = -1;
    double offset = 0;
    double time = 0;
    int8_t prev_key = 0;
    float prev_vol = 0;
};

// Audio channel state
struct sfxChannel {
    sfx_state main_sfx;
    sfx_state custom_sfx;

    int16_t sfx_music = -1;
    float length = 0;
    bool can_loop = true;
    bool is_music = false;

    z8::synth_param last_synth;
    z8::synth_param fade_synth;
    float fade = 0.0f;
    uint8_t last_main_instrument = 0;
    uint8_t last_main_key = 0;

    int reverb_index = 0;
    float reverb_2[366] = {};
    float reverb_4[732] = {};

    z8::filter damp1;
    z8::filter damp2;
};

struct audioState_t {
    musicChannel _musicChannel;
    sfxChannel _sfxChannels[4];
};

struct drawState_t {
    uint8_t drawPaletteMap[16];
	uint8_t screenPaletteMap[16];

    uint8_t clip_xb;
	uint8_t clip_yb;
	uint8_t clip_xe;
	uint8_t clip_ye;

    uint8_t unknown05f24;

    uint8_t color;

    uint8_t text_x;
	uint8_t text_y;

    picoLE<int16_t> camera_x;
	picoLE<int16_t> camera_y;

    uint8_t drawMode;

    uint8_t devkitMode;

    uint8_t persistPalette;

    uint8_t soundPauseState;

    uint8_t suppressPause;

    uint8_t fillPattern[2];

    uint8_t fillPatternTransparencyBit;

    uint8_t colorSettingFlag;

    uint8_t lineInvalid;

    //hardware extension
    uint8_t unknown05f36;
    uint8_t unknown05f37;

    uint8_t tlineMapWidth;
    uint8_t tlineMapHeight;
    uint8_t tlineMapXOffset;
    uint8_t tlineMapYOffset;

    picoLE<int16_t> line_x;
    picoLE<int16_t> line_y;
};


struct hwState_t {
    //audio hardware mods
    //0x5f40
    uint8_t half_rate;
    //0x5f41 
    uint8_t reverb;
    //0x5f42
    uint8_t distort;
    //0x5f43
    uint8_t lowpass;
    //0x5f44..0x5f4b
    picoLE<uint32_t> rngState[2];
    //0x5f4c..0x5f53
    uint8_t buttonStates[8];
    //0x5f54
    uint8_t spriteSheetMemMapping;
    //0x5f55
    uint8_t screenDataMemMapping;
    //0x5f56
    uint8_t mapMemMapping;
    //0x5f57
    uint8_t widthOfTheMap;
    //0x5f58
    uint8_t printAttributes;
    //0x5f59
    uint8_t printCharDimensions;
    //0x5f5a
    uint8_t printTabWidth;
    //0x5f5b
    uint8_t printOffsetDimensions;
    //0x5f5c
    uint8_t btnpRepeatDelay;
    //0x5f5d
    uint8_t btnpRepeatInterval;
    //0x5f5e
    uint8_t colorBitmask;
    //0x5f5f
    uint8_t alternatePaletteFlag;
    //0x5f60..0x5f6f
    uint8_t alternatePaletteMap[16];
    //0x5f70..0x5f7f
    uint8_t alternatePaletteScreenLineBitfield[16];
    //0x5f80..0x5fff
    uint8_t gpioPins[128];

};



// alignas(8): every member of the union below is a uint8_t array or a struct
// of them, so PicoRam's natural alignment would be 1. The N64 port's drawFrame
// nibble-swaps the framebuffer a word at a time, and an unaligned lw on MIPS is
// an address exception rather than merely a slow path -- so the alignment has
// to be guaranteed, not incidental. Costs nothing on a 64KB struct.
struct alignas(8) PicoRam
{
    void Reset() {
        memset(data, 0, 0x4300);
        //leave general use memory
        memset(data + 0x5f00, 0, 0x8000 - 0x5f00);
        //colorBitmask starts at 255
        hwState.colorBitmask = 0xff;
        hwState.spriteSheetMemMapping = 0x00;
        hwState.screenDataMemMapping = 0x60;
        hwState.mapMemMapping = 0x20;
        hwState.widthOfTheMap = 128;
    }
    
    union
    {
        struct 
        {
            //0x0     0x0fff    Sprite sheet (0-127)
            //0x1000  0x1fff    Sprite sheet (128-255) / Map (rows 32-63) (shared) 
            uint8_t spriteSheetData[128 * 64];
            //0x2000  0x2fff    Map (rows 0-31) 
            uint8_t mapData[128 * 32];
            //0x3000  0x30ff    Sprite flags 
            uint8_t spriteFlags[256];
            //0x3100  0x31ff    Music
            struct song songs[64];
            //0x3200  0x42ff    Sound effects
            struct sfx sfx[64];
            //0x4300  0x5dff    General use (or work RAM)
            uint8_t generalUseRam[6912];
            //0x5e00  0x5eff    Persistent cart data (64 numbers = 256 bytes)
            uint8_t cartData[256];
            
            drawState_t drawState;

            hwState_t hwState;

            uint8_t screenBuffer[128 * 64];

            uint8_t userData[0x8000];
        };

        uint8_t data[0x10000];
    };
};

// Graphics::GetP8FrameBuffer can hand back a pointer to any of these three
// (userData offset by a 256-byte multiple, per the screenDataMemMapping
// decode), and the N64's drawFrame reads whichever it gets a word at a time.
// alignas(8) above fixes the struct base; these fix the offsets within it, so
// the word-at-a-time read stays legal no matter which mapping a cart selects.
static_assert(offsetof(PicoRam, spriteSheetData) % 8 == 0, "framebuffer mapping must stay 8-aligned");
static_assert(offsetof(PicoRam, screenBuffer) % 8 == 0, "framebuffer mapping must stay 8-aligned");
static_assert(offsetof(PicoRam, userData) % 8 == 0, "framebuffer mapping must stay 8-aligned");

// These two guard the whole big-endian/layout bug class at once, so read them
// before adding a member above.
//
// Alignment 1 is the load-bearing one. A struct whose alignment is 1 cannot
// contain a natively-stored multi-byte member (any such member would raise the
// alignment), and a compiler cannot insert padding into it. So this single
// check mechanically rules out BOTH failure modes: a member that disagrees with
// peek2/peek4 about byte order on a big-endian host, and a member that shifts
// every field after it to the wrong PICO-8 address under a different ABI.
// Adding `int16_t foo;` here fails this assert on x86, where the bug itself
// would not have shown up until it reached an N64. Use picoLE<T> instead.
static_assert(alignof(drawState_t) == 1,
    "drawState must stay byte-aligned: use picoLE<T> for multi-byte registers");
static_assert(alignof(hwState_t) == 1,
    "hwState must stay byte-aligned: use picoLE<T> for multi-byte registers");

// And the addresses themselves, since every one of these is documented in
// PICO-8's memory map and carts hardcode them.
static_assert(offsetof(PicoRam, spriteSheetData) == 0x0000, "PICO-8 memory map");
static_assert(offsetof(PicoRam, mapData) == 0x2000, "PICO-8 memory map");
static_assert(offsetof(PicoRam, spriteFlags) == 0x3000, "PICO-8 memory map");
static_assert(offsetof(PicoRam, songs) == 0x3100, "PICO-8 memory map");
static_assert(offsetof(PicoRam, sfx) == 0x3200, "PICO-8 memory map");
static_assert(offsetof(PicoRam, generalUseRam) == 0x4300, "PICO-8 memory map");
static_assert(offsetof(PicoRam, cartData) == 0x5e00, "PICO-8 memory map");
static_assert(offsetof(PicoRam, drawState) == 0x5f00, "PICO-8 memory map");
static_assert(offsetof(PicoRam, hwState) == 0x5f40, "PICO-8 memory map");
static_assert(offsetof(PicoRam, screenBuffer) == 0x6000, "PICO-8 memory map");
static_assert(offsetof(PicoRam, userData) == 0x8000, "PICO-8 memory map");
static_assert(sizeof(PicoRam) == 0x10000, "PICO-8 memory map");

#define FAKE08_REG_AT(s, m, addr) static_assert( \
    offsetof(PicoRam, s) + offsetof(s##_t, m) == addr, "PICO-8 register address")
FAKE08_REG_AT(drawState, drawPaletteMap, 0x5f00);
FAKE08_REG_AT(drawState, screenPaletteMap, 0x5f10);
FAKE08_REG_AT(drawState, clip_xb, 0x5f20);
FAKE08_REG_AT(drawState, color, 0x5f25);
FAKE08_REG_AT(drawState, text_x, 0x5f26);
FAKE08_REG_AT(drawState, camera_x, 0x5f28);
FAKE08_REG_AT(drawState, camera_y, 0x5f2a);
FAKE08_REG_AT(drawState, drawMode, 0x5f2c);
FAKE08_REG_AT(drawState, fillPattern, 0x5f31);
FAKE08_REG_AT(drawState, tlineMapWidth, 0x5f38);
FAKE08_REG_AT(drawState, line_x, 0x5f3c);
FAKE08_REG_AT(drawState, line_y, 0x5f3e);
FAKE08_REG_AT(hwState, half_rate, 0x5f40);
FAKE08_REG_AT(hwState, rngState, 0x5f44);
FAKE08_REG_AT(hwState, buttonStates, 0x5f4c);
FAKE08_REG_AT(hwState, spriteSheetMemMapping, 0x5f54);
FAKE08_REG_AT(hwState, screenDataMemMapping, 0x5f55);
FAKE08_REG_AT(hwState, mapMemMapping, 0x5f56);
FAKE08_REG_AT(hwState, printAttributes, 0x5f58);
FAKE08_REG_AT(hwState, colorBitmask, 0x5f5e);
FAKE08_REG_AT(hwState, alternatePaletteMap, 0x5f60);
FAKE08_REG_AT(hwState, gpioPins, 0x5f80);
#undef FAKE08_REG_AT
