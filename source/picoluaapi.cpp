
#include <string>
#include <vector>
#include <tuple>
#include <cstdio>
using namespace std;

#include "picoluaapi.h"
#include "graphics.h"
#include "Input.h"
#include "vm.h"
#include "logger.h"
#include "printHelper.h"
#include "emojiconversion.h"

//extern "C" {
  #include <lua.h>
  #include <lualib.h>
  #include <lauxlib.h>
//}

// NOTE this redefines lua_tonumber, lua_tointeger, lua_toboolean and
// lua_gettop for the rest of the file, to inline stack accessors that skip
// index2addr and the out-of-line call into lapi.c. Argument fetching is a
// measurable slice of the frame here -- every one of the ~90 functions below
// starts with it, and an API-heavy cart makes thousands of these calls per
// frame. Behaviour is unchanged: anything the fast path does not handle falls
// back to the real API. See libs/z8lua/luafastarg.h.
#include <luafastarg.h>
#include <ltable.h>
#include <lvm.h>

#if defined(__N64__)
#define PRINT_ENTRY_SECTION(name) \
    __attribute__((noinline, used, section(".lua_print." name)))
#else
#define PRINT_ENTRY_SECTION(name)
#endif

Graphics* _graphicsForLuaApi;
Input* _inputForLuaApi;
Vm* _vmForLuaApi;
Audio* _audioForLuaApi;
PicoRam* _ramForLuaApi;

#if defined(__N64__)
namespace {
    volatile uint8_t g_palTableFastMode =
#if defined(FAKE08_PAL_TABLE_FAST_OFF)
        2;
#else
        1;
#endif

    volatile uint8_t g_pokeDirectMode =
#if defined(FAKE08_POKE_DIRECT_OFF)
        2;
#else
        1;
#endif
}
#endif

static inline bool rawTableNumber(const TValue* value, lua_Number* result) {
    if (ttisnumber(value)) {
        *result = nvalue(value);
        return true;
    }

    TValue converted;
    TValue const* number = luaV_tonumber(value, &converted);
    if (number == nullptr)
        return false;
    *result = nvalue(number);
    return true;
}

static void applyPaletteTable(Table* table, int16_t palette) {
    // lua_next visits the array part first, then every occupied hash node.
    // pal() neither mutates the Lua table nor invokes Lua, so walking those
    // same storage arrays directly is safe and avoids 2 pushes, lua_next's
    // key lookup, and four generic API conversions per palette entry.
    for (int i = 0; i < table->sizearray; ++i) {
        TValue const* value = &table->array[i];
        lua_Number mapped;
        if (!ttisnil(value) && rawTableNumber(value, &mapped))
            _graphicsForLuaApi->pal((uint8_t)(i + 1), (uint8_t)mapped,
                                    (uint8_t)palette);
    }

    for (int i = 0; i < sizenode(table); ++i) {
        Node const* node = gnode(table, i);
        TValue const* value = gval(node);
        if (ttisnil(value))
            continue;

        lua_Number key, mapped;
        if (rawTableNumber(gkey(node), &key) &&
            rawTableNumber(value, &mapped))
            _graphicsForLuaApi->pal((uint8_t)key, (uint8_t)mapped,
                                    (uint8_t)palette);
    }
}

void initPicoApi(PicoRam* memory, Graphics* graphics, Input* input, Vm* vm, Audio* audio){
    _graphicsForLuaApi = graphics;
    _inputForLuaApi = input;
    _vmForLuaApi = vm;
    _audioForLuaApi = audio;
    _ramForLuaApi = memory;

    initPrintHelper(_ramForLuaApi, _graphicsForLuaApi, _vmForLuaApi, _audioForLuaApi);
}

int noop(const char * name) {
    //todo log name of unimplemented functions?
    return 0;
}

int noopreturns(lua_State *L, const char * name) {
    //todo log name of unimplemented functions?
    lua_pushnumber(L, 0);

    return 1;
}

/*functions to expose to lua*/
//Graphics
int cls(lua_State *L, StkId args, int nargs){
    if (nargs == 0) {
        _graphicsForLuaApi->cls();
    }
    else {
        int c = fastarg_num(args, nargs, 1);
        _graphicsForLuaApi->cls(c);
    }

    return 0;
}

int pset(lua_State *L, StkId args, int nargs){
    int x = fastarg_num(args, nargs, 1);
    int y = fastarg_num(args, nargs, 2);

    if (nargs <= 2) {
        _graphicsForLuaApi->pset(x, y);
        return 0;
    }

    int c = fastarg_num(args, nargs, 3);

    _graphicsForLuaApi->pset(x, y, (uint8_t)c);

    return 0;
}

int pget(lua_State *L, StkId args, int nargs){
    fix32 x = fastarg_num(args, nargs, 1);
    fix32 y = fastarg_num(args, nargs, 2);

    uint8_t color = _graphicsForLuaApi->pget((int)x, (int)y);

    setnvalue(args - 1, cast_num(color));

    return 1;
}

int color(lua_State *L, StkId args, int nargs){
    uint8_t prev = 0;
    int16_t c = 0;
    if (nargs > 0) {
        c = fastarg_num(args, nargs, 1);
        prev = _graphicsForLuaApi->color(c);
    }
    else {
        prev = _graphicsForLuaApi->color();
    }

    setnvalue(args - 1, cast_num(prev));

    return 1;
}

int line (lua_State *L, StkId args, int nargs){
    if (nargs == 0) {
        _graphicsForLuaApi->line();
    }
    else if (nargs == 1) {
        fix32 c = fastarg_num(args, nargs, 1);

        _graphicsForLuaApi->line(c);
    }
    else if (nargs == 2) {
        int x1 = fastarg_num(args, nargs, 1);
        int y1 = fastarg_num(args, nargs, 2);

        _graphicsForLuaApi->line(x1, y1);
    }
    else if (nargs == 3) {
        int x1 = fastarg_num(args, nargs, 1);
        int y1 = fastarg_num(args, nargs, 2);
        int16_t c = fastarg_num(args, nargs, 3);

        _graphicsForLuaApi->line(x1, y1, c);
    }
    else if (nargs == 4) {
        int x1 = fastarg_num(args, nargs, 1);
        int y1 = fastarg_num(args, nargs, 2);
        int x2 = fastarg_num(args, nargs, 3);
        int y2 = fastarg_num(args, nargs, 4);

        _graphicsForLuaApi->line(x1, y1, x2, y2);
    }
    else {
        int x1 = fastarg_num(args, nargs, 1);
        int y1 = fastarg_num(args, nargs, 2);
        int x2 = fastarg_num(args, nargs, 3);
        int y2 = fastarg_num(args, nargs, 4);
        int16_t c = fastarg_num(args, nargs, 5);

        _graphicsForLuaApi->line(x1, y1, x2, y2, c);
    }

    return 0;
}

int tline (lua_State *L, StkId args, int nargs){
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    fix32 mx = 0, my = 0, mdx = fix32::frombits(0x2000), mdy = 0;

    if (nargs >= 6) {
        x0 = fastarg_num(args, nargs, 1);
        y0 = fastarg_num(args, nargs, 2);
        x1 = fastarg_num(args, nargs, 3);
        y1 = fastarg_num(args, nargs, 4);
        mx = fastarg_num(args, nargs, 5);
        my = fastarg_num(args, nargs, 6);
    }
    if (nargs > 7){
        mdx = fastarg_num(args, nargs, 7);
        mdy = fastarg_num(args, nargs, 8);
    }

    _graphicsForLuaApi->tline(x0, y0, x1, y1, mx, my, mdx, mdy);

    return 0;
}

int circ(lua_State *L, StkId args, int nargs){
    int ox = fastarg_num(args, nargs, 1);
    int oy = fastarg_num(args, nargs, 2);

    if (nargs == 2) {
        _graphicsForLuaApi->circ(ox, oy);
    } 
    else if (nargs == 3){
        int r = fastarg_num(args, nargs, 3);
        _graphicsForLuaApi->circ(ox, oy, r);
    }
    else if (nargs > 3){
        int r = fastarg_num(args, nargs, 3);
        int16_t c = fastarg_num(args, nargs, 4);

        _graphicsForLuaApi->circ(ox, oy, r, c);
    }

    return 0;
}

int circfill(lua_State *L, StkId args, int nargs){
    int ox = fastarg_num(args, nargs, 1);
    int oy = fastarg_num(args, nargs, 2);

    if (nargs == 2) {
        _graphicsForLuaApi->circfill(ox, oy);
    } 
    else if (nargs == 3){
        int r = fastarg_num(args, nargs, 3);
        _graphicsForLuaApi->circfill(ox, oy, r);
    }
    else if (nargs > 3){
        int r = fastarg_num(args, nargs, 3);
        int16_t c = fastarg_num(args, nargs, 4);

        _graphicsForLuaApi->circfill(ox, oy, r, c);
    }

    return 0;
}

int oval(lua_State *L, StkId args, int nargs){

    if (nargs >= 4) {
        int x1 = fastarg_num(args, nargs, 1);
        int y1 = fastarg_num(args, nargs, 2);
        int x2 = fastarg_num(args, nargs, 3);
        int y2 = fastarg_num(args, nargs, 4);

        if (nargs == 4){
            _graphicsForLuaApi->oval(x1, y1, x2, y2);

        }
        else {
            int16_t c = fastarg_num(args, nargs, 5);

            _graphicsForLuaApi->oval(x1, y1, x2, y2, c);
        }
    }

    return 0;
}

int ovalfill(lua_State *L, StkId args, int nargs){
    if (nargs >= 4) {
        int x1 = fastarg_num(args, nargs, 1);
        int y1 = fastarg_num(args, nargs, 2);
        int x2 = fastarg_num(args, nargs, 3);
        int y2 = fastarg_num(args, nargs, 4);

        if (nargs == 4){
            _graphicsForLuaApi->ovalfill(x1, y1, x2, y2);

        }
        else {
            int16_t c = fastarg_num(args, nargs, 5);

            _graphicsForLuaApi->ovalfill(x1, y1, x2, y2, c);
        }
    }

    return 0;
}

int rect(lua_State *L, StkId args, int nargs){

    if (nargs >= 4) {
        int x1 = fastarg_num(args, nargs, 1);
        int y1 = fastarg_num(args, nargs, 2);
        int x2 = fastarg_num(args, nargs, 3);
        int y2 = fastarg_num(args, nargs, 4);

        if (nargs == 4){
            _graphicsForLuaApi->rect(x1, y1, x2, y2);

        }
        else {
            int16_t c = fastarg_num(args, nargs, 5);

            _graphicsForLuaApi->rect(x1, y1, x2, y2, c);
        }
    }

    return 0;
}

int rectfill(lua_State *L, StkId args, int nargs){
    if (nargs >= 4) {
        int x1 = fastarg_num(args, nargs, 1);
        int y1 = fastarg_num(args, nargs, 2);
        int x2 = fastarg_num(args, nargs, 3);
        int y2 = fastarg_num(args, nargs, 4);

        if (nargs == 4){
            _graphicsForLuaApi->rectfill(x1, y1, x2, y2);

        }
        else {
            int16_t c = fastarg_num(args, nargs, 5);

            _graphicsForLuaApi->rectfill(x1, y1, x2, y2, c);
        }
    }

    return 0;
}

int rrect(lua_State *L, StkId args, int nargs){

    if (nargs >= 5) {
        int x = fastarg_num(args, nargs, 1);
        int y = fastarg_num(args, nargs, 2);
        int w = fastarg_num(args, nargs, 3);
        int h = fastarg_num(args, nargs, 4);
        int r = fastarg_num(args, nargs, 5);

        if (nargs == 5){
            _graphicsForLuaApi->rrect(x, y, w, h, r);
        }
        else {
            int16_t c = fastarg_num(args, nargs, 6);

            _graphicsForLuaApi->rrect(x, y, w, h, r, c);
        }
    }

    return 0;
}

int rrectfill(lua_State *L, StkId args, int nargs){
    if (nargs >= 5) {
        int x = fastarg_num(args, nargs, 1);
        int y = fastarg_num(args, nargs, 2);
        int w = fastarg_num(args, nargs, 3);
        int h = fastarg_num(args, nargs, 4);
        int r = fastarg_num(args, nargs, 5);

        if (nargs == 5){
            _graphicsForLuaApi->rrectfill(x, y, w, h, r);
        }
        else {
            int16_t c = fastarg_num(args, nargs, 6);

            _graphicsForLuaApi->rrectfill(x, y, w, h, r, c);
        }
    }

    return 0;
}

PRINT_ENTRY_SECTION("ordinary") int print(lua_State *L){
    int numArgs = lua_gettop(L);
    if (numArgs == 0){
        return 0;
    }

    const char * charArray = "";
    size_t len = 0;
    int newx = 0;

    //todo: handle other cases, maybe move this somewhere else
    //learned this from zepto8 https://github.com/samhocevar/zepto8/blob/27f83fe0626d4823fe2a33568d8310d8def84ae9/src/pico8/vm.cpp
    if (lua_isnil(L, 1)){
        charArray = "[nil]";
        len = 5;
    }
    else if (lua_isstring(L, 1)){
        charArray = lua_tolstring(L, 1, &len);
    }
    else if (lua_isnumber(L, 1)){
        charArray = lua_tolstring(L, 1, &len);
    }
    else if (lua_isboolean(L, 1)){
        int boolVal = lua_toboolean(L, 1);
        charArray = boolVal ? "true" : "false";
        len = boolVal ? 4 : 5;
    }
    else if (lua_isfunction(L, 1)){
        charArray = "[function]";
        len = 10;
    }

    std::string str = std::string(charArray, len);

    if (numArgs < 2) {
        newx = print(str);
    }
    else if (numArgs == 2) {
        int16_t c = lua_tonumber(L,2);

        _graphicsForLuaApi->color(c);
        newx = print(str);
    }
    else if (numArgs == 3) {
        int x = lua_tonumber(L,2);
        int y = lua_tonumber(L,3);

        newx = print(str, x, y);
    }
    else {
        int x = lua_tonumber(L,2);
        int y = lua_tonumber(L,3);

        int16_t c = lua_tonumber(L,4);

        newx = print(str, x, y, c);
    }

    lua_pushinteger(L, newx);
    return 1;
}

/* Common print calls need neither a Lua C frame nor a temporary std::string.
 * Format numbers into caller-local storage instead of coercing the TValue to
 * a GC string; the renderer consumes an explicit byte span and therefore
 * preserves embedded P8SCII NUL/control bytes. */
PRINT_ENTRY_SECTION("fast") int print(lua_State *L, StkId args, int nargs) {
    (void)L;
    if (nargs == 0) return 0;

    const TValue* value = args;
    const char* chars = "";
    size_t length = 0;
    char number[LUAI_MAXNUMBER2STR];
    if (ttisnil(value)) {
        chars = "[nil]";
        length = 5;
    } else if (ttisstring(value)) {
        chars = svalue(value);
        length = tsvalue(value)->len;
    } else if (ttisnumber(value)) {
        length = static_cast<size_t>(lua_number2str(number, nvalue(value)));
        chars = number;
    } else if (ttisboolean(value)) {
        bool const truth = bvalue(value) != 0;
        chars = truth ? "true" : "false";
        length = truth ? 4 : 5;
    } else if (ttisfunction(value)) {
        chars = "[function]";
        length = 10;
    }

    int newx;
    if (nargs < 2) {
        newx = printSpan(chars, length);
    } else if (nargs == 2) {
        _graphicsForLuaApi->color(static_cast<int>(fastarg_num(args, nargs, 2)));
        newx = printSpan(chars, length);
    } else if (nargs == 3) {
        int const x = static_cast<int>(fastarg_num(args, nargs, 2));
        int const y = static_cast<int>(fastarg_num(args, nargs, 3));
        newx = printSpan(chars, length, x, y);
    } else {
        int const x = static_cast<int>(fastarg_num(args, nargs, 2));
        int const y = static_cast<int>(fastarg_num(args, nargs, 3));
        uint8_t const color = static_cast<uint8_t>(
            static_cast<int>(fastarg_num(args, nargs, 4)));
        newx = printSpan(chars, length, x, y, color);
    }
    setnvalue(args - 1, cast_num(newx));
    return 1;
}

#undef PRINT_ENTRY_SECTION

int spr(lua_State *L, StkId args, int nargs) {
    if (nargs < 3) {
        return 0;
    }

    int n = fastarg_num(args, nargs, 1);
    int x = fastarg_num(args, nargs, 2);
    int y = fastarg_num(args, nargs, 3);
    fix32 w = 1.0;
    fix32 h = 1.0;
    bool flip_x = false;
    bool flip_y = false;


    if (nargs > 3){
        w = fastarg_num(args, nargs, 4);
    }
    if (nargs > 4) {
        h = fastarg_num(args, nargs, 5);
    }
    if (nargs > 5) {
        flip_x = fastarg_bool(args, nargs, 6);
    }
    if (nargs > 6) {
        flip_y = fastarg_bool(args, nargs, 7);
    }

    _graphicsForLuaApi->spr(n, x, y, w, h, flip_x, flip_y);

    return 0;
}

int sspr(lua_State *L, StkId args, int nargs) {
    if (nargs < 6) {
        return 0;
    }

    int sx = fastarg_num(args, nargs, 1);
    int sy = fastarg_num(args, nargs, 2);
    int sw = fastarg_num(args, nargs, 3);
    int sh = fastarg_num(args, nargs, 4);
    int dx = fastarg_num(args, nargs, 5);
    int dy = fastarg_num(args, nargs, 6);

    int dw = sw;
    int dh = sh;
    bool flip_x = false;
    bool flip_y = false;

    if (nargs > 6){
        dw = fastarg_num(args, nargs, 7);
    }
    if (nargs > 7){
        dh = fastarg_num(args, nargs, 8);
    }
    if (nargs > 8){
        flip_x = fastarg_bool(args, nargs, 9);
    }
    if (nargs > 9){
        flip_y = fastarg_bool(args, nargs, 10);
    }

    _graphicsForLuaApi->sspr(
        sx,
        sy,
        sw,
        sh,
        dx,
        dy,
        dw,
        dh,
        flip_x,
        flip_y);

    return 0;
}

LUAI_HOTSEC int fget(lua_State *L, StkId args, int nargs) {
    fix32 n = fastarg_num(args, nargs, 1);

    if (nargs == 1) {
        uint8_t result = _graphicsForLuaApi->fget((uint8_t)n);
        setnvalue(args - 1, cast_num(result));
    }
    else {
        fix32 f = fastarg_num(args, nargs, 2);
        bool result = _graphicsForLuaApi->fget((uint8_t)n, (uint8_t)f);
        setbvalue(args - 1, (result) != 0);
    }

    return 1;
}

int fset(lua_State *L, StkId args, int nargs) {
    fix32 n = fastarg_num(args, nargs, 1);

    if (nargs > 2) {
        fix32 f = fastarg_num(args, nargs, 2);
        bool v = fastarg_bool(args, nargs, 3);
        _graphicsForLuaApi->fset((uint8_t)n, (uint8_t)f, v);
    }
    else {
        fix32 v = fastarg_num(args, nargs, 2);
        _graphicsForLuaApi->fset((uint8_t)n, (uint8_t)v);
    }

    return 0;
}

int sget(lua_State *L, StkId args, int nargs) {
    int x = fastarg_num(args, nargs, 1);
    int y = fastarg_num(args, nargs, 2);
    uint8_t result = _graphicsForLuaApi->sget((uint8_t)x, (uint8_t)y);
    setnvalue(args - 1, cast_num(result));

    return 1;
}

int sset(lua_State *L, StkId args, int nargs) {
    int x = fastarg_num(args, nargs, 1);
    int y = fastarg_num(args, nargs, 2);
    int16_t c = fastarg_num(args, nargs, 3);
    _graphicsForLuaApi->sset(x, y, c);

    return 0;
}

int camera(lua_State *L) {
    int16_t x = 0;
    int16_t y = 0;
    if (lua_gettop(L) > 0) {
        x = lua_tointeger(L,1);
    }
    if (lua_gettop(L) > 1) {
        y = lua_tointeger(L,2);
    }
    
    auto prev = _graphicsForLuaApi->camera(x, y);

    lua_pushnumber(L, get<0>(prev));
    lua_pushnumber(L, get<1>(prev));

    return 2;
}

int clip(lua_State *L) {

    std::tuple<uint8_t, uint8_t, uint8_t, uint8_t> prev;

    if (lua_gettop(L) >= 4) {
        int x = lua_tonumber(L,1);
        int y = lua_tonumber(L,2);
        int w = lua_tonumber(L,3);
        int h = lua_tonumber(L,4);

        prev = _graphicsForLuaApi->clip(x, y, w, h);
    }
    else {
        prev = _graphicsForLuaApi->clip();
    }

    lua_pushnumber(L, get<0>(prev));
    lua_pushnumber(L, get<1>(prev));
    lua_pushnumber(L, get<2>(prev));
    lua_pushnumber(L, get<3>(prev));

    return 4;
}

LUAI_HOTSEC int mget(lua_State *L, StkId args, int nargs) {
    int celx = fastarg_num(args, nargs, 1);
    int cely = fastarg_num(args, nargs, 2);

    uint8_t result = _graphicsForLuaApi->mget(celx, cely);
    setnvalue(args - 1, cast_num(result));

    return 1;
}

int mset(lua_State *L, StkId args, int nargs) {
    int celx = fastarg_num(args, nargs, 1);
    int cely = fastarg_num(args, nargs, 2);
    int16_t snum = fastarg_num(args, nargs, 3);

    _graphicsForLuaApi->mset(celx, cely, snum);

    return 0;
}

int gfx_map(lua_State *L, StkId args, int nargs) {
    const Graphics::MapGeometry& geo = _graphicsForLuaApi->getMapGeometry();

    int celx = 0, cely = 0, sx = 0, sy = 0, celw = geo.mapW, celh = geo.mapH, argc;
    argc = nargs;
    if (argc > 0) {
        celx = fastarg_num(args, nargs, 1);
    }
    if (argc > 1) {
        cely = fastarg_num(args, nargs, 2);
    }
    if (argc > 2) {
        sx = fastarg_num(args, nargs, 3);
    }
    if (argc > 3) {
        sy = fastarg_num(args, nargs, 4);
    }
    if (argc > 4) {
        celw = fastarg_num(args, nargs, 5);
    }
    if (argc > 5) {
        celh = fastarg_num(args, nargs, 6);
    }
    int16_t layer = 0;

    if (argc > 6){
        layer = fastarg_num(args, nargs, 7);
    }

    _graphicsForLuaApi->map(celx, cely, sx, sy, celw, celh, layer);

    return 0;
}

int pal(lua_State *L) {
    int numArgs = lua_gettop(L);
    if (numArgs == 0) {
        _graphicsForLuaApi->pal();

        return 0;
    }

    int16_t p = 0;
    int16_t c0 = 0;
    int16_t c1 = 0;

    if (lua_istable(L, 1)){
        if (numArgs > 1) {
            p = lua_tonumber(L,2);
        }

#if defined(__N64__)
        if (g_palTableFastMode == 1) {
#else
        {
#endif
            StkId const first = luafast_addr(L, 1);
            applyPaletteTable(hvalue(first), p);
            return 0;
        }

        /* table is in the stack at index 't'.
        **
        ** One entry per palette slot, and carts call this per sprite, so the
        ** per-entry cost is the whole cost: tinyhawk-2 issues 169 of these a
        ** frame. It used to ask lua_isnumber and then lua_tonumber for both
        ** the key and the value -- four out-of-line calls into lapi.c, each
        ** re-deriving the same two stack slots through index2addr, to read
        ** two numbers. lua_tonumberx answers "is it a number" and "what is
        ** it" together, and luafastarg.h now inlines it for the negative
        ** indices lua_next leaves behind. */
        lua_pushnil(L);  /* first key */
        while (lua_next(L, 1) != 0) {
            int haveKey = 0, haveValue = 0;
            lua_Number const key = lua_tonumberx(L, -2, &haveKey);
            lua_Number const value = lua_tonumberx(L, -1, &haveValue);
            if (haveKey && haveValue) {
                c0 = key;
                c1 = value;

                _graphicsForLuaApi->pal(c0, c1, p);
            }
            lua_pop(L, 1);
        }

        return 0;
    } else if (numArgs == 1) {
        p = lua_tonumber(L, 1);
        
        _graphicsForLuaApi->pal(p);

        return 0;
    }


    c0 = lua_tonumber(L,1);
    c1 = c0;
    if (lua_gettop(L) > 1) {
        c1 = lua_tonumber(L,2);
    }

    if (lua_gettop(L) > 2){
        p = lua_tonumber(L,3);
    }

    uint8_t prev =_graphicsForLuaApi->pal(c0, c1, p);

    lua_pushnumber(L, prev);

    return 1;
}

int palt(lua_State *L, StkId args, int nargs) {
    int16_t prev = 0;
    //only 0th color is set to transparent if called with no args
    int16_t c = 0;
    c |= 1UL << 15;
    if (nargs < 2) {
        if (nargs == 1){
            c = fastarg_num(args, nargs, 1);
        }
        //c is a bitfield of what colors should be transparent
        for (int i = 0; i < 16; i++){
            //get single bit
            bool bit = (c >> (15 - i)) & 1U;
            auto singlePrev = _graphicsForLuaApi->palt(i, bit);
            //update prev single bit
            if (singlePrev) {
                prev |= 1UL << (15 - i);
            }
        }
    }
    else {
        c = fastarg_num(args, nargs, 1);
        bool t = fastarg_bool(args, nargs, 2);
        prev = _graphicsForLuaApi->palt(c, t);
    }

    setnvalue(args - 1, cast_num(prev));

    return 1;
}

int cursor(lua_State *L) {
    int x = lua_tonumber(L,1);
    int y = lua_tonumber(L,2);

    std::tuple<uint8_t, uint8_t> prev;

    if (lua_gettop(L) < 3) {
        prev = _graphicsForLuaApi->cursor(x, y);
    }
    else{
        int16_t c = lua_tonumber(L,3);

        prev =_graphicsForLuaApi->cursor(x, y, c);
    }

    lua_pushnumber(L, get<0>(prev));
    lua_pushnumber(L, get<1>(prev));

    return 2;
}

int fillp(lua_State *L, StkId args, int nargs) {
    fix32 pat = 0;
    if (nargs > 0) {
        pat = fastarg_num(args, nargs, 1);
    }

    fix32 prev = _graphicsForLuaApi->fillp(pat);

    setnvalue(args - 1, cast_num(prev));

    return 1;
}

// int flip(lua_State *L) {
//     _vmForLuaApi->vm_flip();

//     return 0;
// }

//Input

//input api
int btn(lua_State *L, StkId args, int nargs){
    int numArgs = nargs;
    if (numArgs == 0) {
        uint8_t btnstate = _inputForLuaApi->btn();

        setnvalue(args - 1, cast_num(btnstate));
    }
    else {
        fix32 i = fastarg_num(args, nargs, 1);
        int p = 0;
        if (numArgs > 1){
            p = fastarg_num(args, nargs, 2);
        };

        bool pressed = _inputForLuaApi->btn((int)i, p);

        setbvalue(args - 1, (pressed) != 0);
    }

    return 1;
}
int btnp(lua_State *L, StkId args, int nargs){
    int numArgs = nargs;
    if (numArgs == 0) {
        uint8_t btnpstate = _inputForLuaApi->btnp();

        setnvalue(args - 1, cast_num(btnpstate));
    }
    else {
        fix32 i = fastarg_num(args, nargs, 1);
        int p = 0;
        if (numArgs > 1){
            p = fastarg_num(args, nargs, 2);
        };

        bool pressed = _inputForLuaApi->btnp((int)i, p);

        setbvalue(args - 1, (pressed) != 0);
    }

    return 1;
}

//System
LUAI_HOTSEC int time(lua_State *L, StkId args, int nargs) {
    int frameCount = _vmForLuaApi->GetFrameCount();
    int targetFps = _vmForLuaApi->GetTargetFps();

    fix32 seconds = (fix32)frameCount / (fix32)targetFps;

    setnvalue(args - 1, cast_num(seconds));

    return 1;
}

int stat(lua_State *L) {
    int n = (int)lua_tonumber(L, 1);

    switch(n){
        //0 memory usage
        case 0:
            //TODO: get from z8lua
            lua_pushnumber(L, 1);
            return 1;
        break;
        //cpu usage
        case 1:
            // stubbed to return 50%
            lua_pushnumber(L, 0.5);
            return 1;
        break;
        //cpu usage (without system calls)
        case 2:
            // stubbed to return 50%
            lua_pushnumber(L, 0.5);
            return 1;
        break;
        //clipboard contents
        case 4:
            // no clipboard support currently
            lua_pushstring(L, "");
            return 1;
        break;
        //version
        case 5:
            // no clipboard support currently
            lua_pushnumber(L, 22);
            return 1;
        break;
        //argument
        case 6:
            // no args or loading other cards currently supported
            lua_pushstring(L, _vmForLuaApi->getCartParam().c_str());
            return 1;
        break;
        //frame rate
        case 7:
            lua_pushnumber(L, _vmForLuaApi->getFps());
            return 1;
        break;
        //target framerate
        case 8:
            //lua_pushnumber(L, _vmForLuaApi->getTargetFps());
            lua_pushnumber(L, _vmForLuaApi->getFps());
            return 1;
        break;
        //16-19 audio sfx currently playing
        case 16:
        case 46:
            lua_pushnumber(L, _audioForLuaApi->getCurrentSfxId(0));
            return 1;
        break;
        case 17:
        case 47:
            lua_pushnumber(L, _audioForLuaApi->getCurrentSfxId(1));
            return 1;
        break;
        case 18:
        case 48:
            lua_pushnumber(L, _audioForLuaApi->getCurrentSfxId(2));
            return 1;
        break;
        case 19:
        case 49:
            lua_pushnumber(L, _audioForLuaApi->getCurrentSfxId(3));
            return 1;
        break;
        //20-23 note idx of sfx currently playing
        case 20:
        case 50:
            lua_pushnumber(L, _audioForLuaApi->getCurrentNoteNumber(0));
            return 1;
        break;
        case 21:
        case 51:
            lua_pushnumber(L, _audioForLuaApi->getCurrentNoteNumber(1));
            return 1;
        break;
        case 22:
        case 52:
            lua_pushnumber(L, _audioForLuaApi->getCurrentNoteNumber(2));
            return 1;
        break;
        case 23:
        case 53:
            lua_pushnumber(L, _audioForLuaApi->getCurrentNoteNumber(3));
            return 1;
        break;
        //current music pattern
        case 24:
        case 54:
            lua_pushnumber(L, _audioForLuaApi->getCurrentMusic());
            return 1;
        break;
        //current music count
        case 25:
        case 55:
            lua_pushnumber(L, _audioForLuaApi->getMusicPatternCount());
            return 1;
        break;
        //current music tick count
        case 56:
        case 26:
            lua_pushnumber(L, _audioForLuaApi->getMusicTickCount());
            return 1;
        break;
        //if SDL scancode is pressed. always false for now
        case 28:
            lua_pushboolean(L, false);
            return 1;
        break;
        //unknown. appears to always be 0
        case 29:
            lua_pushnumber(L, 0);
            return 1;
        break;
        //was a key pressed 
        case 30:
            lua_pushboolean(L, _inputForLuaApi->getKeyDown());			
            return 1;
        break;
        //string of key pressed
        case 31:
            lua_pushstring(L, _inputForLuaApi->getKey());
            return 1;
        break;
        //mouse x
        case 32:
            lua_pushnumber(L, _inputForLuaApi->getMouseX());
            return 1;
        break;
        //mouse y
        case 33:
            lua_pushnumber(L, _inputForLuaApi->getMouseY());
            return 1;
        break;
        //mouse btn state
        case 34:
            lua_pushnumber(L, _inputForLuaApi->getMouseBtnState());
            return 1;
        break;
        //Current Year
        case 90:
            lua_pushnumber(L, _vmForLuaApi->getYear());
            return 1;
        break;
        //Current month
        case 91:
            lua_pushnumber(L, _vmForLuaApi->getMonth());
            return 1;
        break;
        //Current day
        case 92:
            lua_pushnumber(L, _vmForLuaApi->getDay());
            return 1;
        break;
        //Current Hour
        case 93:
            lua_pushnumber(L, _vmForLuaApi->getHour());
            return 1;
        break;
        //Current Minute
        case 94:
            lua_pushnumber(L, _vmForLuaApi->getMinute());
            return 1;
        break;
        //Current second
        case 95:
            lua_pushnumber(L, _vmForLuaApi->getSecond());
            return 1;
        break;
        case 100:
            lua_pushstring(L, _vmForLuaApi->getCartBreadcrumb().c_str());
            return 1;
        //101 and 102 are something to do with the bbs - 
        case 101:
            lua_pushnil(L);
            return 1;
        case 102:
            lua_pushnumber(L, 0);
            return 1;
        //unknown? used by serial carts
        case 108:
            lua_pushnumber(L, 32);
            return 1;
        break;
        //bytestream availability (dropped file or image. not supported)
        case 120:
            lua_pushboolean(L, false);
            return 1;
        break;
        case 121:
            lua_pushboolean(L, false);
            return 1;
        break;
        case 122:
            lua_pushboolean(L, false);
            return 1;
        break;
    }


    return noopreturns(L, "stat");
}

//Audio
int music(lua_State *L, StkId args, int nargs) {
    int n = fastarg_num(args, nargs, 1);
    int fadems = 0;
    if (nargs > 1) {
        fadems = (int)fastarg_num(args, nargs, 2);
    }
    int channelmask = 0;
    if (nargs > 2) {
        channelmask = (int)fastarg_num(args, nargs, 3);
    }

    _audioForLuaApi->api_music(n, fadems, channelmask);
    return 0;
}

int sfx(lua_State *L, StkId args, int nargs) {
    fix32 n = fastarg_num(args, nargs, 1);
    int channel = -1;
    if (nargs > 1) {
        channel = (int)fastarg_num(args, nargs, 2);
    }
    int offset = 0;
    if (nargs > 2) {
        offset = (int)fastarg_num(args, nargs, 3);
    }
    int length = -1;
    if (nargs > 3) {
        length = (int)fastarg_num(args, nargs, 4);
    }

    int result = _audioForLuaApi->api_sfx((int)n, channel, offset, length);
    setnvalue(args - 1, cast_num(result));

    return 1;
}

//Memory
int cstore(lua_State *L) {
    //this is supposed to copy data from ram to the file.
    //for now, not implementing this
    return noop("cstore");
}

int api_memcpy(lua_State *L, StkId args, int nargs) {
    uint16_t dest = (uint16_t)fastarg_int(args, nargs, 1);
    uint16_t src = (uint16_t)fastarg_int(args, nargs, 2);
    uint16_t len = (uint16_t)fastarg_int(args, nargs, 3);

    _vmForLuaApi->vm_memcpy(dest, src, len);

    return 0;
}

int api_memset(lua_State *L, StkId args, int nargs) {
    uint16_t dest = (uint16_t)fastarg_int(args, nargs, 1);
    uint16_t val = (uint16_t)fastarg_int(args, nargs, 2);
    uint16_t len = (uint16_t)fastarg_int(args, nargs, 3);

    _vmForLuaApi->vm_memset(dest, val, len);

    return 0;
}

int peek(lua_State *L) {
    int numArgs = lua_gettop(L);
    int numToReturn = 1;

    uint16_t addr = (uint16_t)lua_tointeger(L,1);

    if (numArgs > 1) {
        int tmpNumToReturn = lua_tonumber(L,2);
        //pico 8 docs say up to 8192 - clamp to this limit
        if (tmpNumToReturn > 0) {
            numToReturn = tmpNumToReturn > 8192 ? 8192 : tmpNumToReturn;
        }
    }

    // Lua guarantees LUA_MINSTACK free slots on entry to a C function, so the
    // ordinary one-byte peek() needs no check; only a long run has to ask.
    // The answer is now honoured too -- pushing 8192 values into a stack that
    // refused to grow was writing off the end of it. See ord() in lpico8lib.c.
    if (numToReturn > LUA_MINSTACK && !lua_checkstack(L, numToReturn)) {
        return 0;
    }

    for(int i = 0; i < numToReturn; i++) {
        uint8_t val = _vmForLuaApi->vm_peek(addr + i);

        lua_pushinteger(L, val);
    }

    return numToReturn;
}

static inline void pokeByte(unsigned int address, uint8_t value) {
#if defined(__N64__) && !defined(FAKE08_GFX_RSP_CMDS)
    /* The fast ABI has already converted poke's address to uint16_t.  Outside
    ** SFX RAM no subsystem observes byte writes on the shipping CPU graphics
    ** path, so avoid a Vm call plus the audio-overlap test. */
    if (g_pokeDirectMode == 1 && address < 0x10000u &&
        (address < 0x3200u || address >= 0x4300u)) {
#if defined(FAKE08_GFX_CMD_CENSUS)
        _graphicsForLuaApi->n64CommandCensusMemoryWrite((int)address, 1);
#endif
#if defined(FAKE08_GFX_CPU_CMDS)
        _graphicsForLuaApi->cpuCommandMemoryWrite((int)address, 1);
#endif
        _ramForLuaApi->data[address] = value;
        return;
    }
#endif
    _vmForLuaApi->vm_poke((int)address, value);
}

int poke(lua_State *L, StkId args, int nargs) {
    int numArgs = nargs;

    uint16_t dest = (uint16_t)fastarg_int(args, nargs, 1);
    uint8_t val = 0;
    if (numArgs > 1) {
        val = fastarg_num(args, nargs, 2);
    }

    pokeByte(dest, val);

    if (numArgs > 2) {
        //pico 8 docs say up to 8192
        int effectiveNumArgs = numArgs - 2;
        if (effectiveNumArgs > 8192) {
            effectiveNumArgs = 8192;
        }
        for(int i = 1; i <= effectiveNumArgs; i++) {
            val = fastarg_num(args, nargs, 2 + i);
            pokeByte((unsigned int)dest + (unsigned int)i, val);
        }
    }

    return 0;
}

int peek2(lua_State *L, StkId args, int nargs) {
    uint16_t addr = (uint16_t)fastarg_int(args, nargs, 1);

    int16_t val = _vmForLuaApi->vm_peek2(addr);

    setnvalue(args - 1, cast_num(val));

    return 1;
}

int poke2(lua_State *L, StkId args, int nargs) {
    int numArgs = nargs;

    uint16_t dest = (uint16_t)fastarg_int(args, nargs, 1);

    int val = 0;
    if (numArgs > 1) {
        val = fastarg_num(args, nargs, 2);
    }

    _vmForLuaApi->vm_poke2(dest, (int16_t)val);

    if (numArgs > 2) {
        for(int i = 1; i <= (numArgs - 2); i++) {
            val = fastarg_num(args, nargs, 2 + i);
            _vmForLuaApi->vm_poke2(dest + i, (int16_t)val);
        }
    }

    return 0;
}

int peek4(lua_State *L, StkId args, int nargs) {
    uint16_t addr = (uint16_t)fastarg_int(args, nargs, 1);

    fix32 val = _vmForLuaApi->vm_peek4(addr);

    setnvalue(args - 1, cast_num(val));

    return 1;
}

int poke4(lua_State *L, StkId args, int nargs) {
    int numArgs = nargs;

    uint16_t dest = (uint16_t)fastarg_int(args, nargs, 1);

    fix32 val = 0;
    if (numArgs > 1) {
        val = fastarg_num(args, nargs, 2);
    }

    _vmForLuaApi->vm_poke4(dest, val);

    if (numArgs > 2) {
        for(int i = 1; i <= (numArgs - 2); i++) {
            val = fastarg_num(args, nargs, 2 + i);
            _vmForLuaApi->vm_poke4(dest + i, val);
        }
    }

    return 0;
}

int reload(lua_State *L) {
    uint16_t dest = 0;
    uint16_t src = 0;
    uint16_t len = 0x4300;
    const char * str = "";
    if (lua_gettop(L) > 0) {
        dest = (uint16_t)lua_tointeger(L,1);
    }
    if (lua_gettop(L) > 1) {
        src = (uint16_t)lua_tointeger(L,2);
    }
    if (lua_gettop(L) > 2) {
        len = (uint16_t)lua_tointeger(L,3);
    }
    if (lua_gettop(L) > 3) {
        str = lua_tolstring(L, 4, nullptr);
        if (str == nullptr) {
            str = "";
        }
    }

    _vmForLuaApi->vm_reload(dest, src, len, str);

    return 0;
}

//cart data
int cartdata(lua_State *L) {
    bool result = false;

    if (lua_gettop(L) > 0 && lua_isstring(L, 1)) {
        std::string key = lua_tolstring(L, 1, nullptr);
        result = _vmForLuaApi->vm_cartdata(key);
    }

    lua_pushboolean(L, result);

    return 1;
}

int dget(lua_State *L, StkId args, int nargs) {
    int addr = fastarg_num(args, nargs, 1);

    fix32 val = _vmForLuaApi->vm_dget(addr);

    setnvalue(args - 1, cast_num(val));

    return 1;
}

int dset(lua_State *L, StkId args, int nargs) {
    int dest = fastarg_num(args, nargs, 1);
    fix32 val = fastarg_num(args, nargs, 2);

    _vmForLuaApi->vm_dset(dest, val);

    return 0;
}

int printh(lua_State *L) {
    if (lua_isstring(L, 1)){
        const char * str = "";
        str = lua_tolstring(L, 1, nullptr);
        std::string utf8str = charset::pico8_to_utf8(str);
        #if defined(__N64__)
        // Only stderr reaches libdragon's ISViewer/debugf device (see
        // Logger_Initialize); stdout goes nowhere, which made cart Lua
        // errors -- the BIOS reports them via printh -- invisible.
        fprintf(stderr, "%s\n", utf8str.c_str());
        #else
        printf("%s\n", utf8str.c_str());
        #endif
    }
    return 0;
}

LUAI_HOTSEC int rnd(lua_State *L) {
    if (lua_gettop(L) == 0) {
        fix32 val = _vmForLuaApi->api_rnd();

        lua_pushnumber(L, val);
    }
    else {
        if (lua_istable(L, 1)){
            size_t len = lua_rawlen(L,1);
            fix32 range = (fix32)len;
            int idx = (int)(_vmForLuaApi->api_rnd(range)) + 1;
            
            lua_rawgeti(L, 1, idx);
        }
        else {
            fix32 range = lua_tonumber(L,1);
            fix32 val = _vmForLuaApi->api_rnd(range);

            lua_pushnumber(L, val);
        }
    }

    return 1;
}

int srand(lua_State *L, StkId args, int nargs) {
    fix32 seed = fastarg_num(args, nargs, 1);
    _vmForLuaApi->api_srand(seed);

    return 0;
}

int _update_buttons(lua_State *L, StkId args, int nargs) {
    //truthy arg marks the scan whose presses the cart's _update consumes
    _vmForLuaApi->update_buttons(fastarg_bool(args, nargs, 1));

    return 0;
}

int run(lua_State *L) {
    _vmForLuaApi->vm_run();
    
    return 0;
}

int extcmd(lua_State *L){
    const char * str = "";

    if (lua_isstring(L, 1)){
        str = lua_tolstring(L, 1, nullptr);
    }

    _vmForLuaApi->vm_extcmd(str);

    return 0;
}

int load(lua_State *L) {
    const char* filename = "";
    const char* breadcrumb = "";
    const char* param = "";
    int argC = lua_gettop(L);
    if (argC > 0 && lua_isstring(L, 1)){
        filename = lua_tolstring(L, 1, nullptr);
        if (argC > 1 && lua_isstring(L, 2)){
            breadcrumb = lua_tolstring(L, 2, nullptr);
        }
        if (argC > 2 && lua_isstring(L, 3)){
            param = lua_tolstring(L, 3, nullptr);
        }

        bool result = _vmForLuaApi->vm_load(filename, breadcrumb, param);
        if (result) {
            //todo: abort current cart?
        }
        lua_pushboolean(L, result);

        return 1;
    }

    return 0;
}

int reset(lua_State *L) {
    _vmForLuaApi->vm_reset();

    return 0;
}

int setFps(lua_State *L){
    //_vmForLuaApi->setTargetFps(lua_tointeger(L, 1));

    return 0;
}

int listcarts(lua_State *L) {
    //get cart list from VM (who should get it from host)
    vector<string> carts = _vmForLuaApi->GetCartList();

    lua_createtable(L, carts.size(), 0);
    int newTable = lua_gettop(L);
    int index = 1;

    for(size_t i = 0; i < carts.size(); i++){
        lua_pushstring(L, carts[i].c_str());
        lua_rawseti(L, newTable, index);
        
        ++index;
    }

    return 1;
}

int listdirs(lua_State *L) {
    vector<string> dirs = _vmForLuaApi->GetDirList();

    lua_createtable(L, dirs.size(), 0);
    int newTable = lua_gettop(L);
    int index = 1;

    for(size_t i = 0; i < dirs.size(); i++){
        lua_pushstring(L, dirs[i].c_str());
        lua_rawseti(L, newTable, index);
        
        ++index;
    }

    return 1;
}

int cd(lua_State *L) {
    const char* dir = "";
    if (lua_gettop(L) > 0 && lua_isstring(L, 1)){
        dir = lua_tolstring(L, 1, nullptr);
    }

    bool result = _vmForLuaApi->ChangeDirectory(dir);
    lua_pushboolean(L, result);

    return 1;
}

int pwd(lua_State *L) {
    string dir = _vmForLuaApi->GetCurrentDirectory();
    lua_pushstring(L, dir.c_str());

    return 1;
}



int getbioserror(lua_State *L) {
    string error = _vmForLuaApi->GetBiosError();

    lua_pushstring(L, error.c_str());

    return 1;
}

int loaddefaultcart(lua_State *L) {
    _vmForLuaApi->QueueCartChange("__FAKE08-DEFAULT.p8");

    return 0;
}

int loadsettingscart(lua_State *L) {
    _vmForLuaApi->QueueCartChange("__FAKE08-SETTINGS.p8");

    return 0;
}

int togglepausemenu(lua_State *L) {
    _vmForLuaApi->togglePauseMenu();

    return 0;
}

int ispaused(lua_State *L) {
    lua_pushboolean(L, _vmForLuaApi->IsPaused());

    return 1;
}

int resetcart(lua_State *L) {
    _vmForLuaApi->QueueCartChange(_vmForLuaApi->CurrentCartFilename());

    return 0;
}


int getsetting(lua_State *L) {
    //get setting from host
	
	const char * str = "";
	if (lua_isstring(L, 1)){
        str = lua_tolstring(L, 1, nullptr);
    }
	Logger_Write("loading setting ");
	Logger_Write(str);
	Logger_Write("\n");
	//std::string sname = str;
	
	int val = _vmForLuaApi->getSetting(str);
	
	lua_pushnumber(L, val);

    return 1;
}

int setsetting(lua_State *L) {
    //get setting from host
	const char * str = "";
	if (lua_isstring(L, 1)){
        str = lua_tolstring(L, 1, nullptr);
    }
	Logger_Write("setting setting ");
	Logger_Write(str);
	Logger_Write("\n");
	
	int sval = lua_tonumber(L,2);
	
	_vmForLuaApi->setSetting(str,sval);
	
    return 1;
}



int installpackins(lua_State *L) {
    #if LOAD_PACK_INS
	_vmForLuaApi->installPackins();
	#endif
    return 1;
}


int loadlabel(lua_State *L) {
	
	const char * cartname = "";
	if (lua_isstring(L, 1)){
        cartname = lua_tolstring(L, 1, nullptr);
    }
	std::string filename = cartname;
	
	bool mini = lua_toboolean(L,2);
	int minioffset = lua_tonumber(L,3);
	
	_vmForLuaApi->loadLabel(filename, mini, minioffset);
	return 1;
}


int getlualine(lua_State *L) {	
	const char * cartname = "";
	if (lua_isstring(L, 1)){
        cartname = lua_tolstring(L, 1, nullptr);
    }
	std::string filename = cartname;
	
	int linenumber = lua_tonumber(L,2);
	
	std::string resultstring = _vmForLuaApi->getLuaLine(filename, linenumber);
	
	lua_pushstring(L, resultstring.c_str());
	
	return 1;
}
