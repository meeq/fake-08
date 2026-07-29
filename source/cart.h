#pragma once

#include <string>
#include <vector>

#include "graphics.h"


struct CartRomData
{
    union
    {
        struct 
        {
            uint8_t SpriteSheetData[128 * 64];
            uint8_t MapData[128 * 32];
            uint8_t SpriteFlagsData[256];
            struct song SongData[64];
            struct sfx SfxData[64];
        };

        uint8_t data[0x4300];
    };
};

// initCartRom() zeroes the rom through the byte view, and vm_reload()
// bounds a reload against it, so the named members must tile data[]
// exactly with no padding either side.
static_assert(sizeof(CartRomData) == 0x4300, "cart rom must match PICO-8's");
static_assert(alignof(CartRomData) == 1, "cart rom must stay byte-aligned");

class Cart {
    std::string fullCartText;

    // reload() only ever reads CartRom, so a cart loaded for one skips
    // everything that exists to produce LuaString: the pxa/legacy code
    // decompression, the per-line #include regex, and the copy of the
    // whole cart text. On a .p8.png that is most of the parse, and on a
    // 100KB .p8 it is nearly all of it.
    bool dataOnly = false;

    void initCartRom();

    void setSpriteSheet(std::string spriteSheetString);
	void setSpriteFlags(std::string spriteFlagsString);
	void setMapData(std::string mapString);

    void setSfx(std::string sfxString);
    void setMusic(std::string musicString);

    bool loadCartFromPng(std::string filename);
    bool loadCartFromPng(const unsigned char* cartData, size_t size);
    bool loadCartFromPng(std::vector<unsigned char> image);

    bool loadCartFromRom(const uint8_t* rom, size_t size);

    bool loadCartFromString(std::string cartStr);

    bool loadCartFromMemory(const unsigned char* cartData, size_t size);
	
    public:
    // dataOnly loads the cart rom without its Lua; see the member above.
    Cart (std::string filename, std::string cartDirectory,
          bool dataOnly = false);
    Cart (const unsigned char* cartData, size_t size);
    ~Cart();

    std::string FullCartPath;

    std::string LuaString;

    std::string LoadError;

    std::string SpriteSheetString;
    std::string SpriteFlagsString;
    std::string MapString;
    std::string SfxString;
    std::string MusicString;
    std::string LabelString;

    CartRomData CartRom;
    
    //used to be 15616
    //32768 + 5 (6)
    uint8_t CartLuaData[32774];
};
