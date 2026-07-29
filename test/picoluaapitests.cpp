#include "doctest.h"
#include "stubhost.h"
#include "../source/picoluaapi.h"
#include "../source/fontdata.h"
#include "../source/Input.h"
#include "../source/vm.h"

//extern "C" {
  #include <lua.h>
  #include <lauxlib.h>
  #include <lualib.h>
//}

TEST_CASE("audio stats") {
  // setup
  PicoRam picoRam;
  picoRam.Reset();
  Audio* audio = new Audio(&picoRam);
  std::string fontdata = get_font_data();
  Graphics* graphics = new Graphics(fontdata, &picoRam);
  //audioState_t* audioState = audio->getAudioState();
  Input * input = new Input(&picoRam);
  StubHost* stubHost = new StubHost();
  Vm* vm = new Vm(stubHost, &picoRam, graphics, input, audio);
  initPicoApi(&picoRam, graphics,  input, vm, audio);
  lua_State *L = luaL_newstate();

  SUBCASE("get sfx 0") {
    audio->api_sfx(5,0,0,31);
    audio->api_sfx(6,1,0,31);
    audio->api_sfx(7,2,0,31);
    audio->api_sfx(8,3,0,31);

    lua_pushnumber(L, 16);
    stat(L);
    CHECK_EQ((int) lua_tonumber(L, -1), 5);
  }
  SUBCASE("get sfx 1") {
    audio->api_sfx(5,0,0,31);
    audio->api_sfx(6,1,0,31);
    audio->api_sfx(7,2,0,31);
    audio->api_sfx(8,3,0,31);

    lua_pushnumber(L, 17);
    stat(L);
    CHECK_EQ((int) lua_tonumber(L, -1), 6);
  }
  SUBCASE("get sfx 2") {
    audio->api_sfx(5,0,0,31);
    audio->api_sfx(6,1,0,31);
    audio->api_sfx(7,2,0,31);
    audio->api_sfx(8,3,0,31);

    lua_pushnumber(L, 18);
    stat(L);
    CHECK_EQ((int) lua_tonumber(L, -1), 7);
  }
  SUBCASE("get sfx 3") {
    audio->api_sfx(5,0,0,31);
    audio->api_sfx(6,1,0,31);
    audio->api_sfx(7,2,0,31);
    audio->api_sfx(8,3,0,31);

    lua_pushnumber(L, 19);
    stat(L);
    CHECK_EQ((int) lua_tonumber(L, -1), 8);
  }

  SUBCASE("get sfx 0 updated") {
    audio->api_sfx(5,0,0,31);
    audio->api_sfx(6,1,0,31);
    audio->api_sfx(7,2,0,31);
    audio->api_sfx(8,3,0,31);

    lua_pushnumber(L, 46);
    stat(L);
    CHECK_EQ((int) lua_tonumber(L, -1), 5);
  }
  SUBCASE("get sfx 1 updated") {
    audio->api_sfx(5,0,0,31);
    audio->api_sfx(6,1,0,31);
    audio->api_sfx(7,2,0,31);
    audio->api_sfx(8,3,0,31);

    lua_pushnumber(L, 47);
    stat(L);
    CHECK_EQ((int) lua_tonumber(L, -1), 6);
  }
  SUBCASE("get sfx 2 updated") {
    audio->api_sfx(5,0,0,31);
    audio->api_sfx(6,1,0,31);
    audio->api_sfx(7,2,0,31);
    audio->api_sfx(8,3,0,31);

    lua_pushnumber(L, 48);
    stat(L);
    CHECK_EQ((int) lua_tonumber(L, -1), 7);
  }
  SUBCASE("get sfx 3 updated") {
    audio->api_sfx(5,0,0,31);
    audio->api_sfx(6,1,0,31);
    audio->api_sfx(7,2,0,31);
    audio->api_sfx(8,3,0,31);

    lua_pushnumber(L, 49);
    stat(L);
    CHECK_EQ((int) lua_tonumber(L, -1), 8);
  }

  SUBCASE("get note 0") {
    audio->api_sfx(5,0,0,31);
    lua_pushnumber(L, 20);
    stat(L);
    CHECK_EQ((int) lua_tonumber(L, -1), 0);
  }

  SUBCASE("get note 0 updated") {
    audio->api_sfx(5,0,0,31);
    lua_pushnumber(L, 20);
    stat(L);
    CHECK_EQ((int) lua_tonumber(L, -1), 0);
  }

  SUBCASE("get music") {
    audio->api_music(5,0,0);
    lua_pushnumber(L, 24);
    stat(L);
    CHECK_EQ((int) lua_tonumber(L, -1), 5);

  }

  SUBCASE("get music updated") {
    audio->api_music(5,0,0);
    lua_pushnumber(L, 54);
    stat(L);
    CHECK_EQ((int) lua_tonumber(L, -1), 5);
  }

  SUBCASE("get music pattern count") {
    audio->api_music(5,0,0);
    lua_pushnumber(L, 25);
    stat(L);
    CHECK_EQ((int) lua_tonumber(L, -1), 0);
  }

  SUBCASE("get music pattern count updated") {
    audio->api_music(5,0,0);
    lua_pushnumber(L, 55);
    stat(L);
    CHECK_EQ((int) lua_tonumber(L, -1), 0);
  }

  SUBCASE("get music tick count") {
    audio->api_music(5,0,0);
    lua_pushnumber(L, 26);
    stat(L);
    CHECK_EQ((int) lua_tonumber(L, -1), 0);
  }

  SUBCASE("get music tick count updated") {
    audio->api_music(5,0,0);
    lua_pushnumber(L, 56);
    stat(L);
    CHECK_EQ((int) lua_tonumber(L, -1), 0);
  }

}


TEST_CASE("print") {
  // setup
  PicoRam picoRam;
  picoRam.Reset();
  Audio* audio = new Audio(&picoRam);
  std::string fontdata = get_font_data();
  Graphics* graphics = new Graphics(fontdata, &picoRam);
  //audioState_t* audioState = audio->getAudioState();
  Input * input = new Input(&picoRam);
  StubHost* stubHost = new StubHost();
  Vm* vm = new Vm(stubHost, &picoRam, graphics, input, audio);
  initPicoApi(&picoRam, graphics,  input, vm, audio);
  lua_State *L = luaL_newstate();

  SUBCASE("print puts a newline at the end implicitly") {
    lua_pushstring(L, "hello world");
    print(L);
    
    CHECK_EQ(picoRam.drawState.text_x, 0);
    CHECK_EQ(picoRam.drawState.text_y, 6);
  }
  
  SUBCASE("print gets the whole string including nulls") {
    lua_pushlstring(L, "hello world\0", 12);
    print(L);
    
    CHECK_EQ(picoRam.drawState.text_x, 11*4);
    CHECK_EQ(picoRam.drawState.text_y, 0);
  }
}


TEST_CASE("peek with large count") {
  // setup
  PicoRam picoRam;
  picoRam.Reset();
  Audio* audio = new Audio(&picoRam);
  std::string fontdata = get_font_data();
  Graphics* graphics = new Graphics(fontdata, &picoRam);
  Input* input = new Input(&picoRam);
  StubHost* stubHost = new StubHost();
  Vm* vm = new Vm(stubHost, &picoRam, graphics, input, audio);
  initPicoApi(&picoRam, graphics, input, vm, audio);
  lua_State *L = luaL_newstate();

  SUBCASE("peek with 1000 return values does not crash") {
    // Write known values to memory
    for (int i = 0; i < 1000; i++) {
      picoRam.data[0x1000 + i] = (uint8_t)(i & 0xFF);
    }

    lua_pushnumber(L, 0x1000);  // addr
    lua_pushnumber(L, 1000);     // count
    int numResults = peek(L);

    CHECK_EQ(numResults, 1000);
  }

  SUBCASE("peek with 8192 return values (PICO-8 max) does not crash") {
    // Write known values to memory
    for (int i = 0; i < 8192; i++) {
      picoRam.data[0x1000 + i] = (uint8_t)(i & 0xFF);
    }

    lua_pushnumber(L, 0x1000);  // addr
    lua_pushnumber(L, 8192);    // count (PICO-8 max)
    int numResults = peek(L);

    CHECK_EQ(numResults, 8192);
  }

  delete vm;
  delete audio;
  delete graphics;
  delete input;
  delete stubHost;
}


// picoluaapi.cpp reads its arguments through the inline accessors in
// libs/z8lua/luafastarg.h rather than through lapi.c. Those are meant to be
// indistinguishable from the real API, so what is worth pinning here is the
// handful of cases the fast path deliberately does not handle itself -- if
// any of them stops falling back correctly, the failure is silent and
// data-dependent rather than a crash.
TEST_CASE("api argument fetch") {
  PicoRam picoRam;
  picoRam.Reset();
  Audio* audio = new Audio(&picoRam);
  std::string fontdata = get_font_data();
  Graphics* graphics = new Graphics(fontdata, &picoRam);
  Input* input = new Input(&picoRam);
  StubHost* stubHost = new StubHost();
  Vm* vm = new Vm(stubHost, &picoRam, graphics, input, audio);
  initPicoApi(&picoRam, graphics, input, vm, audio);
  lua_State *L = luaL_newstate();

  SUBCASE("an argument that was not passed reads as zero, not as a stale slot") {
    // Shrinking the stack moves L->top without clearing what is above it, so
    // the slot a previous call left at index 3 still holds a live-looking
    // number. Reading it would paint with a colour the caller never asked
    // for -- the bounds test in luafast_slot's callers is what prevents it.
    graphics->sset(4, 5, 3);
    REQUIRE_EQ(graphics->sget(4, 5), 3);

    lua_pushnumber(L, 4);
    lua_pushnumber(L, 5);
    lua_pushnumber(L, 12);
    lua_settop(L, 2);
    REQUIRE_EQ(lua_gettop(L), 2);

    sset(L);  // sset(4, 5) -- the colour argument is absent

    CHECK_EQ(graphics->sget(4, 5), 0);
  }

  SUBCASE("string arguments still coerce to numbers") {
    graphics->sset(6, 7, 9);

    lua_pushstring(L, "6");
    lua_pushstring(L, "7");
    sget(L);

    CHECK_EQ((int) lua_tonumber(L, -1), 9);
  }

  SUBCASE("the table form of pal reaches its arguments by negative index") {
    // pal(t) walks the table with lua_next and reads the key and value at
    // -2 and -1. Those are the stack-relative indices luafast_addr handles,
    // so this is the fast path rather than a fall-through to lapi.c.
    lua_newtable(L);
    lua_pushnumber(L, 1);
    lua_pushnumber(L, 12);
    lua_settable(L, -3);

    pal(L);

    CHECK_EQ(picoRam.drawState.drawPaletteMap[1], 12);
  }

  SUBCASE("the table form of pal remaps every entry it is given") {
    // A cart passes a whole palette per sprite, so the loop matters as much
    // as the single entry above does.
    lua_newtable(L);
    for (int c = 0; c < 16; c++) {
      lua_pushnumber(L, c);
      lua_pushnumber(L, 15 - c);
      lua_settable(L, -3);
    }

    pal(L);

    for (int c = 0; c < 16; c++) {
      CHECK_EQ(picoRam.drawState.drawPaletteMap[c] & 0x0f, 15 - c);
    }
  }

  SUBCASE("the table form of pal coerces string keys and values") {
    // The fast path only answers for slots already holding a number, so a
    // string has to fall back to lua_tonumberx and convert -- which is what
    // the lua_isnumber test it replaced did.
    lua_newtable(L);
    lua_pushstring(L, "3");
    lua_pushstring(L, "9");
    lua_settable(L, -3);

    pal(L);

    CHECK_EQ(picoRam.drawState.drawPaletteMap[3] & 0x0f, 9);
  }

  SUBCASE("the table form of pal skips entries that are not numbers") {
    uint8_t const before = picoRam.drawState.drawPaletteMap[4];

    lua_newtable(L);
    lua_pushnumber(L, 4);
    lua_pushboolean(L, 1);  /* value is not a number and cannot coerce */
    lua_settable(L, -3);
    lua_pushstring(L, "notanumber");  /* nor is this key */
    lua_pushnumber(L, 7);
    lua_settable(L, -3);

    pal(L);

    CHECK_EQ(picoRam.drawState.drawPaletteMap[4], before);
  }

  SUBCASE("the table form of pal honours the palette argument") {
    lua_newtable(L);
    lua_pushnumber(L, 2);
    lua_pushnumber(L, 11);
    lua_settable(L, -3);
    lua_pushnumber(L, 1);  /* p == 1 selects the screen palette */

    pal(L);

    CHECK_EQ(picoRam.drawState.screenPaletteMap[2], 11);
    CHECK_EQ(picoRam.drawState.drawPaletteMap[2] & 0x0f, 2);
  }

  SUBCASE("argument count still selects the overload") {
    // fget returns the whole flag byte for one argument and a boolean for
    // two, so lua_gettop has to agree with lapi.c about where the frame
    // starts, not just about how many values are on the stack.
    graphics->fset(3, 0x02);

    lua_pushnumber(L, 3);
    fget(L);
    CHECK_EQ((int) lua_tonumber(L, -1), 0x02);

    lua_settop(L, 0);
    lua_pushnumber(L, 3);
    lua_pushnumber(L, 1);
    fget(L);
    CHECK(lua_isboolean(L, -1));
    CHECK(lua_toboolean(L, -1));
  }

  SUBCASE("peek returns a long run whole") {
    // peek used to call lua_checkstack on every call and throw the answer
    // away. It now only asks past LUA_MINSTACK, where Lua's own guarantee
    // runs out -- so a run that crosses that boundary is the case to pin,
    // and a refusal must return nothing rather than push past the stack.
    for (int i = 0; i < 25; i++) {
      lua_settop(L, 0);
      lua_pushnumber(L, 0x1000 + i);
      lua_pushnumber(L, i + 1);
      poke(L);
    }

    lua_settop(L, 0);
    lua_pushnumber(L, 0x1000);
    lua_pushnumber(L, 25);
    REQUIRE_EQ(peek(L), 25);
    CHECK_EQ((int) lua_tonumber(L, -25), 1);
    CHECK_EQ((int) lua_tonumber(L, -1), 25);

    lua_settop(L, 0);
    lua_pushnumber(L, 0x1000);
    REQUIRE_EQ(peek(L), 1);
    CHECK_EQ((int) lua_tonumber(L, -1), 1);
  }

  lua_close(L);
  delete vm;
  delete audio;
  delete graphics;
  delete input;
  delete stubHost;
}
