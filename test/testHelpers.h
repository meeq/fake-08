#pragma once

#include <string>
#include <vector>

#include "../source/hostVmShared.h"
#include "../source/graphics.h"

// Wraps a Lua expression so that a false result actually fails the test.
//
// The obvious spelling, ExecuteLuaGlobal("assert(x)"), does not: PICO-8's
// assert is not Lua's. It prints "assertion failed" to the pico screen and
// calls stop(), and never raises -- so luaL_dostring returns LUA_OK and
// ExecuteLuaGlobal reports success for any x at all, including false. Every
// check written that way was passing unconditionally.
//
// error() is untouched by the PICO-8 globals, so this raises for real.
inline std::string luaCheck(const std::string& expression)
{
    return "if not (" + expression + ") then error([[check failed: " +
           expression + "]]) end";
}

struct coloredPoint {
    uint8_t x;
    uint8_t y;
    uint8_t c;
};

bool colorsEqual(Color* lhs, Color* rhs);

void debugScreen(Graphics* graphics);

void checkPoints(Graphics* graphics, std::vector<coloredPoint> expectedPoints);
