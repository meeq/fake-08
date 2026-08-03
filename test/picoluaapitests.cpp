#include "doctest.h"

#include <vector>
#include "stubhost.h"
#include "../source/picoluaapi.h"
#include "../source/fontdata.h"
#include "../source/Input.h"
#include "../source/vm.h"

//extern "C" {
  #include <lua.h>
  #include <lauxlib.h>
  #include <lualib.h>
  #include <lstate.h>  // callfast below needs L->ci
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


// Most of the PICO-8 API is now a fast C function (LUA_TFCF): lvm.c's OP_CALL
// calls it with no CallInfo, while every indirect call goes through
// luaD_precall's LUA_TFCF case. Two routes into one function, and for these
// the answer is not a return value -- they draw, or they write memory -- so
// the oracle is the emulated machine itself: run the same call both ways and
// require PicoRam to come out byte-identical.
//
// This is the test that catches an argument read from the wrong frame. A body
// that still reaches for L->ci->func is CORRECT under precall (where L->ci is
// its own frame) and wrong under OP_CALL (where it is the caller's), so the
// two routes disagree and nothing else has to be known about the right answer.
TEST_CASE("fast API builtins behave the same by either route") {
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
  luaL_openlibs(L);

  static const struct { const char *name; lua_FastFunction f; } REG[] = {
    {"cls", cls}, {"pset", pset}, {"pget", pget}, {"color", color},
    {"line", line}, {"tline", tline}, {"circ", circ}, {"circfill", circfill},
    {"oval", oval}, {"ovalfill", ovalfill}, {"rect", rect},
    {"rectfill", rectfill}, {"rrect", rrect}, {"rrectfill", rrectfill},
    {"spr", spr}, {"sspr", sspr}, {"fget", fget}, {"fset", fset},
    {"sget", sget}, {"sset", sset}, {"mget", mget}, {"mset", mset},
    {"map", gfx_map}, {"palt", palt}, {"fillp", fillp}, {"btn", btn},
    {"btnp", btnp}, {"time", time}, {"music", music}, {"sfx", sfx},
    {"memcpy", api_memcpy}, {"memset", api_memset}, {"poke", poke},
    {"poke2", poke2}, {"poke4", poke4}, {"peek2", peek2}, {"peek4", peek4},
    {"dget", dget}, {"dset", dset}, {"srand", srand},
    {"_update_buttons", _update_buttons},
    {NULL, NULL}
  };
  for (int i = 0; REG[i].name != NULL; i++) {
    lua_pushfastfunction(L, REG[i].f);
    lua_setglobal(L, REG[i].name);
  }

  // Every converted builtin, at more than one arity where the arity changes
  // which branch runs, plus the variadic poke forms -- which is where a
  // computed argument index hides.
  static const char *const CALLS[] = {
    "cls()", "cls(3)",
    "pset(4,5)", "pset(4,5,7)", "pget(4,5)",
    "color()", "color(9)",
    "line()", "line(7)", "line(1,2)", "line(1,2,7)", "line(1,2,9,9)",
    "line(1,2,9,9,7)",
    "tline(0,0,8,8,0,0)", "tline(0,0,8,8,0,0,0.5,0.5)",
    "circ(8,8)", "circ(8,8,4)", "circ(8,8,4,7)",
    "circfill(8,8)", "circfill(8,8,4,7)",
    "oval(1,1,9,9)", "oval(1,1,9,9,7)", "ovalfill(1,1,9,9,7)",
    "rect(1,1,9,9)", "rect(1,1,9,9,7)", "rectfill(1,1,9,9,7)",
    "rrect(1,1,9,9,2)", "rrectfill(1,1,9,9,2,7)",
    "spr(1,8,8)", "spr(1,8,8,2,2)", "spr(1,8,8,2,2,true,true)",
    "sspr(0,0,8,8,16,16)", "sspr(0,0,8,8,16,16,16,16)",
    "sspr(0,0,8,8,16,16,16,16,true,true)",
    "fset(3,2)", "fset(3,1,true)", "fget(3)", "fget(3,1)",
    "sset(2,3)", "sset(2,3,9)", "sget(2,3)",
    "mset(1,1,5)", "mget(1,1)",
    "map()", "map(0,0)", "map(0,0,8,8)", "map(0,0,8,8,4,4)",
    "map(0,0,8,8,4,4,1)",
    "palt()", "palt(3,true)", "fillp()", "fillp(0x5a5a)",
    "btn()", "btn(1)", "btn(1,0)", "btnp()", "btnp(2)", "time()",
    "music(0)", "music(0,100)", "music(0,100,3)",
    "sfx(0)", "sfx(0,1)", "sfx(0,1,2)", "sfx(0,1,2,4)",
    "memcpy(0x4300,0x0,64)", "memset(0x4300,0xff,64)",
    "poke(0x4300,1)",
    "poke(0x4300,1,2,3)",
    "poke(0x4300,1,2,3,4,5,6,7,8,9,10,11,12)",
    "poke2(0x4302,513)", "poke2(0x4302,1,2,3)",
    "poke4(0x4310,7)", "poke4(0x4310,1,2,3)",
    "peek2(0x4302)", "peek4(0x4310)",
    "dset(1,9)", "dget(1)", "srand(7)", "_update_buttons(true)",
    NULL
  };

  size_t const RAMSIZE = sizeof(picoRam.data);
  std::vector<uint8_t> before(RAMSIZE), after(RAMSIZE);

  // Returns the chunk's numeric result, and fills `out` with the machine's
  // memory afterwards.
  auto run = [&](std::string const &src, std::vector<uint8_t> &out) -> int {
    picoRam.Reset();
    // Reset zeroes drawState, which means an empty clip rectangle and an
    // all-zero palette -- so without this every drawing call is clipped away
    // or mapped to colour 0, and the comparison would be between two blank
    // screens. Vm::Initialize does exactly these three after its own Reset.
    graphics->color();
    graphics->clip();
    graphics->pal();
    // Something to read back: the sprite, map and flag data the calls sample.
    for (size_t i = 0; i < 0x3200; i++) picoRam.data[i] = (uint8_t)(i * 7 + 1);
    REQUIRE_MESSAGE(luaL_dostring(L, src.c_str()) == LUA_OK,
                    lua_tostring(L, -1));
    int const res = (int) lua_tonumber(L, -1);
    lua_settop(L, 0);
    out.assign(picoRam.data, picoRam.data + RAMSIZE);
    return res;
  };

  for (int i = 0; CALLS[i] != NULL; i++) {
    std::string const expr = CALLS[i];
    size_t const open = expr.find('(');
    std::string const name = expr.substr(0, open);
    std::string const arglist = expr.substr(open + 1, expr.size() - open - 2);

    // Direct is the frameless OP_CALL path; pcall is luaD_precall's. Both the
    // memory they leave behind and how many values they hand back have to
    // match -- pcall prepends its own success flag, hence the -1.
    int const nDirect = run("return select('#', " + expr + ")", before);
    int const nPcall = run("return select('#', pcall(" + name +
        (arglist.empty() ? "" : ", " + arglist) + ")) - 1", after);

    CHECK_MESSAGE(before == after, expr);
    CHECK_MESSAGE(nDirect == nPcall, expr);
  }

  SUBCASE("an absent colour argument is not the same as colour 0") {
    // Route-against-route cannot see a mistake that is wrong in both, and
    // arity dispatch is exactly that kind: a drawing call with no colour uses
    // the current pen, with one it sets the pen, and the two are
    // indistinguishable while the pen happens to be 0 -- which it is right
    // after a reset. So set the pen first and check actual pixels. Every call
    // below is at the arity where the colour argument is absent.
    picoRam.Reset();
    graphics->color();  // see the note in `run` above
    graphics->clip();
    graphics->pal();
    REQUIRE_MESSAGE(luaL_dostring(L,
        "color(7)\n"
        "line(0, 0, 4, 0)\n"
        "rect(0, 2, 4, 2)\n"
        "rectfill(0, 4, 4, 4)\n"
        "circfill(2, 8, 1)\n"
        "pset(8, 8)\n"
        "return 1") == LUA_OK, lua_tostring(L, -1));
    CHECK_EQ(graphics->pget(0, 0), 7);
    CHECK_EQ(graphics->pget(2, 2), 7);
    CHECK_EQ(graphics->pget(2, 4), 7);
    CHECK_EQ(graphics->pget(2, 8), 7);
    CHECK_EQ(graphics->pget(8, 8), 7);
    lua_settop(L, 0);
  }

  SUBCASE("a builtin that returns nothing yields nil, not a stale register") {
    // Without OP_CALL's nil fill the caller sees whatever was in that
    // register, so the preceding call has to leave something there: both
    // calls below land on the same register, and mget puts a number in it.
    REQUIRE_MESSAGE(luaL_dostring(L,
        "local t = {}\n"
        "t[1] = mget(1, 1)\n"     /* leaves a number in the call register */
        "t[2] = pset(4, 5, 7)\n"  /* returns nothing: must read back nil */
        "t[3] = cls(0)\n"
        "return t[1] ~= nil and t[2] == nil and t[3] == nil") == LUA_OK,
        lua_tostring(L, -1));
    CHECK(lua_toboolean(L, -1));
    lua_settop(L, 0);
  }

  lua_close(L);
  delete vm;
  delete audio;
  delete graphics;
  delete input;
  delete stubHost;
}


// Calls a fast C function (LUA_TFCF) the way lvm.c's OP_CALL does, so that
// these tests drive the same path a cart does. The frame is laid out
// [function][arg1]..[argN] and the result is written back over the function
// slot, so index 1 is a placeholder standing in for the function and the
// result reads back at index 1 afterwards. Push the placeholder first.
static int callfast(lua_State *L, lua_FastFunction f) {
  int const nargs = lua_gettop(L) - 1;
  REQUIRE(nargs >= 0);
  return f(L, L->ci->func + 2, nargs);
}

TEST_CASE("fast print preserves ordinary print semantics") {
  PicoRam picoRam;
  picoRam.Reset();
  Audio* audio = new Audio(&picoRam);
  std::string fontdata = get_font_data();
  Graphics* graphics = new Graphics(fontdata, &picoRam);
  Input* input = new Input(&picoRam);
  StubHost* stubHost = new StubHost();
  Vm* vm = new Vm(stubHost, &picoRam, graphics, input, audio);
  initPicoApi(&picoRam, graphics, input, vm, audio);
  lua_State* L = luaL_newstate();
  lua_FastFunction const fastPrint =
      static_cast<lua_FastFunction>(print);

  SUBCASE("numbers are formatted without allocating a Lua string") {
    lua_pushnil(L);
    lua_pushnumber(L, 12.5);
    REQUIRE_EQ(callfast(L, fastPrint), 1);
    CHECK_EQ((int)lua_tonumber(L, 1), 16);
    CHECK_EQ(picoRam.drawState.text_x, 0);
    CHECK_EQ(picoRam.drawState.text_y, 6);
  }

  SUBCASE("embedded NUL stops at the same byte and returns its x") {
    lua_pushnil(L);
    lua_pushlstring(L, "ab\0cd", 5);
    REQUIRE_EQ(callfast(L, fastPrint), 1);
    CHECK_EQ((int)lua_tonumber(L, 1), 8);
    CHECK_EQ(picoRam.drawState.text_x, 8);
    CHECK_EQ(picoRam.drawState.text_y, 0);
  }

  SUBCASE("coordinate strings retain Lua numeric coercion") {
    lua_pushnil(L);
    lua_pushstring(L, "a");
    lua_pushstring(L, "8");
    lua_pushstring(L, "9");
    REQUIRE_EQ(callfast(L, fastPrint), 1);
    CHECK_EQ((int)lua_tonumber(L, 1), 12);
    CHECK_EQ(picoRam.drawState.text_y, 15);
  }

  lua_close(L);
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

    lua_pushnil(L);  // the function slot
    lua_pushnumber(L, 4);
    lua_pushnumber(L, 5);
    lua_pushnumber(L, 12);
    lua_settop(L, 3);
    REQUIRE_EQ(lua_gettop(L), 3);

    callfast(L, sset);  // sset(4, 5) -- the colour argument is absent

    CHECK_EQ(graphics->sget(4, 5), 0);
  }

  SUBCASE("string arguments still coerce to numbers") {
    graphics->sset(6, 7, 9);

    lua_pushnil(L);  // the function slot
    lua_pushstring(L, "6");
    lua_pushstring(L, "7");
    REQUIRE_EQ(callfast(L, sget), 1);

    CHECK_EQ((int) lua_tonumber(L, 1), 9);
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

    lua_pushnil(L);  // the function slot
    lua_pushnumber(L, 3);
    REQUIRE_EQ(callfast(L, fget), 1);
    CHECK_EQ((int) lua_tonumber(L, 1), 0x02);

    lua_settop(L, 0);
    lua_pushnil(L);
    lua_pushnumber(L, 3);
    lua_pushnumber(L, 1);
    REQUIRE_EQ(callfast(L, fget), 1);
    CHECK(lua_isboolean(L, 1));
    CHECK(lua_toboolean(L, 1));
  }

  SUBCASE("peek returns a long run whole") {
    // peek used to call lua_checkstack on every call and throw the answer
    // away. It now only asks past LUA_MINSTACK, where Lua's own guarantee
    // runs out -- so a run that crosses that boundary is the case to pin,
    // and a refusal must return nothing rather than push past the stack.
    for (int i = 0; i < 25; i++) {
      lua_settop(L, 0);
      lua_pushnil(L);  // the function slot
      lua_pushnumber(L, 0x1000 + i);
      lua_pushnumber(L, i + 1);
      REQUIRE_EQ(callfast(L, poke), 0);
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
