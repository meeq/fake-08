
//
//  ZEPTO-8 — Fantasy console emulator
//
//  Copyright © 2016—2020 Sam Hocevar <sam@hocevar.net>
//
//  This program is free software. It comes without any warranty, to
//  the extent permitted by applicable law. You can redistribute it
//  and/or modify it under the terms of the Do What the Fuck You Want
//  to Public License, Version 2, as published by the WTFPL Task Force.
//  See http://www.wtfpl.net/ for more details.
//


#include <cstdint>
#include <string>
#include <cstring>
#include <string_view>
#include <map>

#include "emojiconversion.h"


std::string_view charset::to_utf8[256];
std::u32string_view charset::to_utf32[256];

static uint8_t multibyte_start[256];
static int16_t first_candidate[256];
static int16_t next_candidate[256];
bool charset::initialized = charset::static_init();

static size_t utf8CodepointLength(uint8_t ch) {
    if (ch < 0x80) return 1;
    if ((ch & 0xe0) == 0xc0) return 2;
    if ((ch & 0xf0) == 0xe0) return 3;
    if ((ch & 0xf8) == 0xf0) return 4;
    return 1;
}

static char32_t decodeUtf8(char const *p, size_t len) {
    uint8_t const c0 = (uint8_t)p[0];
    if (len == 1) return c0;
    if (len == 2)
        return ((char32_t)(c0 & 0x1f) << 6)
             | ((char32_t)((uint8_t)p[1] & 0x3f));
    if (len == 3)
        return ((char32_t)(c0 & 0x0f) << 12)
             | ((char32_t)((uint8_t)p[1] & 0x3f) << 6)
             | ((char32_t)((uint8_t)p[2] & 0x3f));
    return ((char32_t)(c0 & 0x07) << 18)
         | ((char32_t)((uint8_t)p[1] & 0x3f) << 12)
         | ((char32_t)((uint8_t)p[2] & 0x3f) << 6)
         | ((char32_t)((uint8_t)p[3] & 0x3f));
}

bool charset::static_init()
{
    for (int16_t &candidate : first_candidate) candidate = -1;
    for (int16_t &candidate : next_candidate) candidate = -1;

    // The complete PICO-8 charmap, from 0 to 255. We cannot just store
    // codepoints because some emoji glyphs are combinations of several
    // codepoints, e.g. ⬇️ is U+2B07 (down arrow) + U+FE0F (variation
    // selector-16).
    static char const utf8_chars[] =
        "\0¹²³⁴⁵⁶⁷⁸\t\nᵇᶜ\rᵉᶠ▮■□⁙⁘‖◀▶「」¥•、。゛゜"
        " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNO"
        "PQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~○"
        "█▒🐱⬇️░✽●♥☉웃⌂⬅️😐♪🅾️◆…➡️★⧗⬆️ˇ∧❎▤▥あいうえおか"
        "きくけこさしすせそたちつてとなにぬねのはひふへほまみむめもやゆよ"
        "らりるれろわをんっゃゅょアイウエオカキクケコサシスセソタチツテト"
        "ナニヌネノハヒフヘホマミムメモヤユヨラリルレロワヲンッャュョ◜◝";
    static char32_t utf32_chars[512];
    size_t utf32Count = 0;

    // Create all sorts of lookup tables for PICO-8 character conversions
    char const *p8 = utf8_chars;
    char const *const utf8End = utf8_chars + sizeof(utf8_chars);
    for (int i = 0; i < 256; ++i)
    {
        size_t const firstLen = utf8CodepointLength((uint8_t)*p8);
        bool const hasVariationSelector =
            p8 + firstLen + 3 <= utf8End
            && (uint8_t)p8[firstLen + 0] == 0xef
            && (uint8_t)p8[firstLen + 1] == 0xb8
            && (uint8_t)p8[firstLen + 2] == 0x8f;
        size_t const len32 = hasVariationSelector ? 2 : 1;
        size_t const len8 = firstLen + (hasVariationSelector ? 3 : 0);

        char32_t *const p32 = &utf32_chars[utf32Count];
        p32[0] = decodeUtf8(p8, firstLen);
        if (hasVariationSelector) p32[1] = 0xfe0f;
        to_utf8[i] = std::string_view(p8, len8);
        to_utf32[i] = std::u32string_view(p32, len32);

        if (len8 > 1) {
            multibyte_start[(uint8_t)*p8] = 1;
            uint8_t const first = (uint8_t)*p8;
            next_candidate[i] = first_candidate[first];
            first_candidate[first] = i;
        }

        p8 += len8;
        utf32Count += len32;
    }
    return true;
}

std::string charset::utf8_to_pico8(std::string const &str)
{
    std::string ret;

    for (size_t p = 0; p < str.size(); ) {
        bool converted = false;
        uint8_t const first = (uint8_t)str[p];
        if (multibyte_start[first]) {
            int best = -1;
            size_t bestLength = 0;
            for (int candidate = first_candidate[first]; candidate >= 0;
                 candidate = next_candidate[candidate]) {
                std::string_view const glyph = to_utf8[candidate];
                if (glyph.size() <= bestLength || p + glyph.size() > str.size())
                    continue;
                if (std::memcmp(str.data() + p, glyph.data(), glyph.size()) == 0) {
                    best = candidate;
                    bestLength = glyph.size();
                }
            }
            if (best >= 0) {
                ret += (char)best;
                p += bestLength;
                converted = true;
            }
        }
        if (!converted) ret += str[p++];
    }

    return ret;
}

std::string charset::pico8_to_utf8(std::string const &str)
{
    std::string ret;
    for (uint8_t ch : str)
        ret += std::string(to_utf8[ch]);
    return ret;
}



std::string charset::upper_to_emoji(std::string str)
{

	std::map<std::string,std::string> uemap = {
		{"A","█"},
		{"B","▒"},
		{"C","🐱"},
		{"D","⬇️"},
		{"E","░"},
		{"F","✽"},
		{"G","●"},
		{"H","♥"},
		{"I","☉"},
		{"J","웃"},
		{"K","⌂"},
		{"L","⬅️"},
		{"M","😐"},
		{"N","♪"},
		{"O","🅾️"},
		{"P","◆"},
		{"Q","…"},
		{"R","➡️"},
		{"S","★"},
		{"T","⧗"},
		{"U","⬆️"},
		{"V","ˇ"},
		{"W","∧"},
		{"X","❎"},
		{"Y","▤"},
		{"Z","▥"}
	};
	
	
	std::string newstring = "";
	
	for(unsigned i = 0; i < str.length(); i++){
		
		std::string c = "";
		c += str.at(i);
		auto loc = uemap.find(c);
		
		if(loc == uemap.end()){
			newstring += c;
			
		}else{
			newstring += uemap.at(c);
		}
	}
	
    return charset::utf8_to_pico8(newstring);
}
