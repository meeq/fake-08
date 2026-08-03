#pragma once

#include <string>

//extern "C" {
  #include <lua.h>
  #include <lualib.h>
  #include <lauxlib.h>
//}

// Most of the API below is declared as a fast C function, which takes its
// arguments directly rather than through the Lua stack API. That needs StkId
// and lua_FastFunction. See libs/z8lua/luafastcall.h for the contract.
#include <luafastcall.h>

#include "graphics.h"
#include "Input.h"
#include "vm.h"
#include "PicoRam.h"

//this can probably go away when I'm loading actual carts and just have to expose api to lua
void initPicoApi(PicoRam* memory, Graphics* graphics, Input* input, Vm* vm, Audio* audio);

//graphics api
int cls(lua_State *L, StkId args, int nargs);
int pset(lua_State *L, StkId args, int nargs);
int pget(lua_State *L, StkId args, int nargs);
int color(lua_State *L, StkId args, int nargs);
int line (lua_State *L, StkId args, int nargs);
int tline (lua_State *L, StkId args, int nargs);
int circ(lua_State *L, StkId args, int nargs);
int circfill(lua_State *L, StkId args, int nargs);
int oval(lua_State *L, StkId args, int nargs);
int ovalfill(lua_State *L, StkId args, int nargs);
int rect(lua_State *L, StkId args, int nargs);
int rectfill(lua_State *L, StkId args, int nargs);
int rrect(lua_State *L, StkId args, int nargs);
int rrectfill(lua_State *L, StkId args, int nargs);
int print(lua_State *L);
int print(lua_State *L, StkId args, int nargs);
int spr(lua_State *L, StkId args, int nargs);
int sspr(lua_State *L, StkId args, int nargs);
int fget(lua_State *L, StkId args, int nargs);
int fset(lua_State *L, StkId args, int nargs);
int sget(lua_State *L, StkId args, int nargs);
int sset(lua_State *L, StkId args, int nargs);
int camera(lua_State *L);
int clip(lua_State *L);
int mget(lua_State *L, StkId args, int nargs);
int mset(lua_State *L, StkId args, int nargs);
int gfx_map(lua_State *L, StkId args, int nargs);
int pal(lua_State *L);
int palt(lua_State *L, StkId args, int nargs);
int cursor(lua_State *L);
//todo:
int fillp(lua_State *L, StkId args, int nargs);
int flip(lua_State *L);
//end todo

//tables functions, maybe implemented in lua? 
//list from: https://pico-8.fandom.com/wiki/APIReference
/*
     add(t, v)
    all(t)
    del(t, v)
    foreach(t, f)
    pairs(t) 
*/

//input api
int btn(lua_State *L, StkId args, int nargs);
int btnp(lua_State *L, StkId args, int nargs);

//audio api
int music(lua_State *L, StkId args, int nargs);
int sfx(lua_State *L, StkId args, int nargs);

//system
int time(lua_State *L, StkId args, int nargs);
int stat(lua_State *L);

//memory api
int cstore(lua_State *L);
int api_memcpy(lua_State *L, StkId args, int nargs);
int api_memset(lua_State *L, StkId args, int nargs);
int peek(lua_State *L);
int poke(lua_State *L, StkId args, int nargs);
int peek2(lua_State *L, StkId args, int nargs);
int poke2(lua_State *L, StkId args, int nargs);
int peek4(lua_State *L, StkId args, int nargs);
int poke4(lua_State *L, StkId args, int nargs);
int reload(lua_State *L);

//cart data
int cartdata(lua_State *L);
int dget(lua_State *L, StkId args, int nargs);
int dset(lua_State *L, StkId args, int nargs);

//
int printh(lua_State *L);

//file system/vm functions
int listcarts(lua_State *L);
int listdirs(lua_State *L);
int cd(lua_State *L);
int pwd(lua_State *L);

int getbioserror(lua_State *L);
int loaddefaultcart(lua_State *L);
int loadsettingscart(lua_State *L);
int togglepausemenu(lua_State *L);
int ispaused(lua_State *L);
int resetcart(lua_State *L);

//settings functions

int getsetting(lua_State *L);
int setsetting(lua_State *L);

int installpackins(lua_State *L);

//label

int loadlabel(lua_State *L);

int getlualine(lua_State *L);

//system functions

int rnd(lua_State *L);
int srand(lua_State *L, StkId args, int nargs);
int _update_buttons(lua_State *L, StkId args, int nargs);
int run(lua_State *L);
int extcmd(lua_State *L);
int load(lua_State *L);
int reset(lua_State *L);
int setFps(lua_State *L);

//api.tonum(val)

//api.tostr(val, hex)

//api.rnd(x)

//api.srand(seed)

//api.flr=math.floor

//api.ceil=math.ceil

//api.sgn(x)

//api.abs=math.abs

//api.min(a, b)

//api.max(a, b)

//api.mid(x, y, z)

//api.cos(x)

//api.sin(x)

//api.sqrt=math.sqrt

//api.atan2(x, y)

//api.band(x, y)

//api.bor(x, y)

//api.bxor(x, y)

//api.bnot(x)

//api.shl(x, y)

//api.shr(x, y)

//api.lshr(x, y)

//api.rotl(x, y)

//api.rotr(x, y)

//sound
//api.music(n, fade_len, channel_mask)

//api.sfx(n, channel, offset)


//not to do any time soon, but don't crash?
//directory stuff
//api.load(filename)

//api.save()

//api.run()

//api.stop()

//api.reboot()

//api.shutdown()

//api.exit()

//api.info()

//api.export()

//api.import()

//api.help()

//api.folder()

//api.ls()

//api.dir=api.ls

//api.cd()

//api.mkdir()

//api.install_demos()

//api.install_games()

//api.keyconfig()

//api.splore()

//memory
//api.peek(addr)

//api.poke(addr, val)

//api.peek4(addr)

//api.poke4(addr, val)

//api.memcpy(dest_addr, source_addr, len)

//api.memset(dest_addr, val, len)

//api.reload(dest_addr, source_addr, len)

//api.cstore(dest_addr, source_addr, len)

//
