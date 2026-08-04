#include <string>
#include <functional>
#include <chrono>
#include <math.h>
#include <setjmp.h>
#include <algorithm>

#include <string.h>
#include <sstream>
#include <iostream>
#include <iomanip>
#include <ctime>

#include "vm.h"
#include "graphics.h"
#include "fontdata.h"
#include "cart.h"
#include "stringToDataHelpers.h"
#include "picoluaapi.h"
#include "logger.h"
#include "luapool.h"
#include "Input.h"
#include "p8GlobalLuaFunctions.h"
#include "hostVmShared.h"
#include "emojiconversion.h"
#include "filehelpers.h"

#if defined(__N64__) && defined(FAKE08_GFX_RSP_CMDS)
#include "../platform/n64/source/GraphicsRsp.h"
#endif

#if defined(__N64__) && defined(FAKE08_LUA_AOT)
#include "../platform/n64/source/N64LuaAot.h"
#endif

#if defined(__N64__) && (defined(FAKE08_GFX_RSP_CMDS) || \
                        defined(FAKE08_GFX_CMD_CENSUS) || \
                        defined(FAKE08_GFX_CPU_CMDS))
static inline void n64GraphicsMemoryRead(Graphics* graphics,
                                         int addr, int len) {
#if defined(FAKE08_GFX_CPU_CMDS)
    graphics->cpuCommandMemoryRead(addr, len);
#endif
#if defined(FAKE08_GFX_RSP_CMDS)
    uint32_t const regions = graphics->classifyMemoryRange(addr, len);
    if (regions & GraphicsMemoryFramebuffer)
        n64_graphics_rsp_sync_for_cpu();
#endif
#if defined(FAKE08_GFX_CMD_CENSUS)
    graphics->n64CommandCensusMemoryRead(addr, len);
#endif
}

static inline void n64GraphicsMemoryWrite(Graphics* graphics,
                                          int addr, int len) {
#if defined(FAKE08_GFX_CPU_CMDS)
    graphics->cpuCommandMemoryWrite(addr, len);
#endif
#if defined(FAKE08_GFX_RSP_CMDS)
    uint32_t const regions = graphics->classifyMemoryRange(addr, len);
    if (regions & (GraphicsMemoryFramebuffer | GraphicsMemorySpriteSource |
                   GraphicsMemoryMapping))
        n64_graphics_rsp_sync_for_cpu();
#endif
#if defined(FAKE08_GFX_CMD_CENSUS)
    graphics->n64CommandCensusMemoryWrite(addr, len);
#endif
}
#endif

#include "NoLabel.h"

static fix32 vmInitialRandomSeed() {
#if defined(FAKE08_PERF_SEED)
    return fix32::frombits((int32_t)FAKE08_PERF_SEED);
#else
    auto const now = std::chrono::high_resolution_clock::now();
    return fix32::frombits((int32_t)now.time_since_epoch().count());
#endif
}

//extern "C" {
  #include <lua.h>
  #include <lualib.h>
  #include <lauxlib.h>
  #include <fix32.h>
  #include <luaprof.h>
#if defined(FAKE08_LUA_TRACE_LIVE)
  #include <lvm.h>
#endif
//}

// Most of the PICO-8 API is registered as a fast C function (LUA_TFCF), which
// OP_CALL calls without building a CallInfo. See libs/z8lua/luafastcall.h for
// what those promise; the ones that allocate, throw, walk a table or return a
// variable number of results stay ordinary lua_register calls below.
// The cast is not decoration: `time` also names C's time(), so without it the
// profiler's void* argument cannot pick an overload.
#define lua_register_fast(L,n,f) \
    (luaprof_name((void *)(lua_FastFunction)(f), (n)), \
     lua_pushfastfunction(L, (f)), lua_setglobal(L, (n)))

#if defined(LUA_PROFILE)
// The profiler can only see a bare function pointer at the call site in
// luaD_precall (or in OP_CALL's fast path), so names have to be captured where
// they're still known. luaL_setfuncs covers the batch-registered libraries;
// this covers the individually-registered PICO-8 API functions below without
// touching each call, since lua_register is itself just a macro over
// pushcfunction+setglobal. lua_register_fast above does its own naming.
#undef lua_register
#define lua_register(L,n,f) \
    (luaprof_name((void *)(lua_CFunction)(f), (n)), \
     lua_pushcfunction(L, (f)), lua_setglobal(L, (n)))
#endif

#if defined(__N64__)
#include <profile.h>
#include "../platform/n64/source/AudioRsp.h"

#if defined(FAKE08_REPLAY_TIMING)
#include <libdragon.h>
#endif

#if (defined(LUA_PROFILE) || defined(FAKE08_REPLAY_TIMING)) && \
    defined(FAKE08_LUA_PROFILE_REPLAY_F)
extern "C" volatile uint32_t g_n64_replay_poll;
#endif

#if defined(FAKE08_HEAPLOG)
#include <malloc.h>
#include <libdragon.h>

// Where the C heap actually stands. Nothing else reports this, and until a
// cart dies there is no sign of it at all: praxis_fighter_x-2 held 388KB live
// inside a 6.4MB heap for a whole load screen before the allocation that
// failed. `arena` is what malloc has taken from the system, which it never
// hands back; `fordblks - keepcost` is the free space trapped in holes rather
// than sitting in the one expandable chunk at the top. A heap with a large
// trapped figure is one allocation away from failing however much is free.
//
// Only fields common to every version of LuaPoolStats are printed, so this
// still compiles when the pool is swapped out for an older one to A/B it.
static void heapLog(const LuaPool *pool)
{
    struct mallinfo mi = mallinfo();
    LuaPoolStats const s = fake08_lua_pool_stats(pool);
    // `holes` and the average hole size are the closest thing to the number
    // that actually predicts an allocation failure -- the largest free block --
    // without probing for it, which would perturb the very heap being
    // measured. Free bytes spread over many small holes is the shape that
    // kills a cart; the same bytes in a few large ones is harmless.
    int const holes = mi.ordblks > 0 ? mi.ordblks : 1;
    debugf("heap: arena %d used %d free %d trapped %d holes %d avghole %d | "
           "lua live %u reserved %u peak %u direct %u\n",
           mi.arena, mi.uordblks, mi.fordblks, mi.fordblks - mi.keepcost,
           mi.ordblks, (mi.fordblks - mi.keepcost) / holes,
           (unsigned)s.liveBytes, (unsigned)s.systemBytes,
           (unsigned)s.peakSystemBytes, (unsigned)s.directBlocks);
}
#endif

// Slots for GameLoop's per-frame libdragon profile.h instrumentation (see
// GameLoop below). Frame is the whole loop body (nest 0); Step/Draw/Audio
// are its sub-regions (nest 1) so profile_dump()'s indented tree shows what
// fraction of the frame each one ate. RSP/RDP/VI/joybus wait time is broken
// out automatically by profile.h itself (see its "[sys] ..." rows) and
// deliberately isn't double-counted here.
//
// READ THE AUDIO BUCKET WITH CARE: it is not an independent cost, and diffing
// it between two builds will mislead you. Audio has to produce one frame's
// worth of samples per frame, so a longer frame needs proportionally more of
// them -- Audio is very nearly a fixed fraction k of Frame, and
//
//     Frame = (Step + Draw) / (1 - k)
//
// holds to within 0.05% on both reference carts. Two consequences:
//
//   - Only Step+Draw is under the code's control, and only a change in *k*
//     means the audio code itself got cheaper or dearer. A build where Step
//     grew 12% and Audio grew 8% did not regress in two places; it regressed
//     in one, and the Audio row is that same regression counted twice.
//   - A Step delta lands in the frame multiplied by 1/(1-k). That is 1.13x on
//     a Lua-bound cart but 6.2x on ld45, which is ~84% audio -- so ld45's fps
//     swings violently on Lua changes that barely touch its 2.3ms of Step, and
//     it is the wrong cart to judge one on. Use a Lua-bound cart for that.
enum VmProfileSlot {
    kProfileFrame,
    kProfileStep,
    kProfileDraw,
    kProfileAudio,
#if defined(FAKE08_AUDIO_RSP_EVENTS)
    kProfileAudioWait,
#endif
    kProfileSlotCount,
};
#endif

using namespace z8;

static const char DefaultCartName[] = "__FAKE08-DEFAULT.p8";
static const char SettingsCartName[] = "__FAKE08-SETTINGS.p8";

bool _initializeLuaState(lua_State* luaState) {
    // initialize Lua interpreter
    
    // load Lua base libraries (print / math / etc)
    luaL_openlibs(luaState);
    lua_pushglobaltable(luaState);

    //system
    //must be registered before loading globals for pause menu to work
    lua_register(luaState, "__listcarts", listcarts);
    lua_register(luaState, "__listdirs", listdirs);
    lua_register(luaState, "__cd", cd);
    lua_register(luaState, "__pwd", pwd);
    lua_register(luaState, "__getbioserror", getbioserror);
    lua_register(luaState, "__loaddefaultcart", loaddefaultcart);
    lua_register(luaState, "__loadsettingscart", loadsettingscart);
    lua_register(luaState, "__togglepausemenu", togglepausemenu);
    lua_register(luaState, "__ispaused", ispaused);
    lua_register(luaState, "__resetcart", resetcart);
    lua_register(luaState, "__load", load);
	
    //settings
    lua_register(luaState, "__getsetting", getsetting);
    lua_register(luaState, "__setsetting", setsetting);
    
    lua_register(luaState, "__installpackins", installpackins);
    
    //label
    lua_register(luaState, "__loadlabel", loadlabel);
    
    lua_register(luaState, "__getlualine", getlualine);
    
    //register global functions first, they will get local aliases when
    //the rest of the api is registered
    //graphics
    lua_register_fast(luaState, "cls", cls);
    lua_register_fast(luaState, "pset", pset);
    lua_register_fast(luaState, "pget", pget);
    lua_register_fast(luaState, "color", color);
    lua_register_fast(luaState, "line", line);
    lua_register_fast(luaState, "tline", tline);
    lua_register_fast(luaState, "circ", circ);
    lua_register_fast(luaState, "circfill", circfill);
    lua_register_fast(luaState, "oval", oval);
    lua_register_fast(luaState, "ovalfill", ovalfill);
    lua_register_fast(luaState, "rect", rect);
    lua_register_fast(luaState, "rectfill", rectfill);
    lua_register_fast(luaState, "rrect", rrect);
    lua_register_fast(luaState, "rrectfill", rrectfill);
#if defined(FAKE08_PRINT_FAST_OFF)
    lua_register(luaState, "print", static_cast<lua_CFunction>(print));
#else
    lua_register_fast(luaState, "print", static_cast<lua_FastFunction>(print));
#endif
    lua_register(luaState, "cursor", cursor);
    lua_register_fast(luaState, "spr", spr);
    lua_register_fast(luaState, "sspr", sspr);
    lua_register_fast(luaState, "fget", fget);
    lua_register_fast(luaState, "fset", fset);
    lua_register_fast(luaState, "sget", sget);
    lua_register_fast(luaState, "sset", sset);
    lua_register(luaState, "camera", camera);
    lua_register(luaState, "clip", clip);

    lua_register(luaState, "pal", pal);
    lua_register_fast(luaState, "palt", palt);

    lua_register_fast(luaState, "mget", mget);
    lua_register_fast(luaState, "mset", mset);
    lua_register_fast(luaState, "map", gfx_map);
    lua_register_fast(luaState, "mapdraw", gfx_map);

    //stubbed in graphics:
    lua_register_fast(luaState, "fillp", fillp);

    //input
    lua_register_fast(luaState, "btn", btn);
    lua_register_fast(luaState, "btnp", btnp);

    lua_register_fast(luaState, "time", time);
    lua_register_fast(luaState, "t", time);

    //audio:
    lua_register_fast(luaState, "music", music);
    lua_register_fast(luaState, "sfx", sfx);

    //memory
    lua_register(luaState, "cstore", cstore);
    lua_register_fast(luaState, "memcpy", api_memcpy);
    lua_register_fast(luaState, "memset", api_memset);
    lua_register(luaState, "peek", peek);
    lua_register_fast(luaState, "poke", poke);
    lua_register_fast(luaState, "peek2", peek2);
    lua_register_fast(luaState, "poke2", poke2);
    lua_register_fast(luaState, "peek4", peek4);
    lua_register_fast(luaState, "poke4", poke4); 
    lua_register(luaState, "reload", reload);
    lua_register(luaState, "reset", reset);

    //cart data
    // lua_register(luaState, "cartdata", cartdata);
    lua_register(luaState, "__cartdata", cartdata);
    lua_register_fast(luaState, "dget", dget);
    lua_register_fast(luaState, "dset", dset);

    //
    lua_register(luaState, "printh", printh);
    lua_register(luaState, "stat", stat);
    lua_register_fast(luaState, "_update_buttons", _update_buttons);
    lua_register(luaState, "run", run);
    lua_register(luaState, "extcmd", extcmd);
    lua_register(luaState, "_set_fps", setFps);

    //rng
    lua_register(luaState, "rnd", rnd);
    lua_register_fast(luaState, "srand", srand);

    //load in global lua fuctions for pico 8- part of this is setting a local variable
    //with the same name as all the globals we just registered
    //auto convertedGlobalLuaFunctions = convert_emojis(p8GlobalLuaFunctions);
    
    auto convertedP8Bios = charset::utf8_to_pico8(p8Bios);
    
    int loadedBiosResult = luaL_dostring(luaState, convertedP8Bios.c_str());

    if (loadedBiosResult != LUA_OK) {
        Logger_Write("ERROR loading pico 8 bios\n");
        Logger_Write("Error: %s\n", lua_tostring(luaState, -1));
        lua_pop(luaState, 1);

        return false;
    }

    // Push the eris.init_persist_all function on the top of the lua stack (or nil if it doesn't exist)
    // we call this function to establish the default global state of things not to save in the save state
    // needs to be called after globals are loaded but before the cart is run, or _init is called
    //TODO: move these calls to the glue code?
    // lua_getglobal(luaState, "eris");
	// lua_getfield(luaState, -1, "init_persist_all");

    // if (lua_pcall(luaState, 0, 0, 0)){
    //     Logger_Write("Error setting up lua persistence: %s\n", lua_tostring(luaState, -1));
    //     lua_pop(luaState, 1);
    //     return false;
    // }

    // //pop the eris.init_persist_all fuction off the stack now that we're done with it
    // lua_pop(luaState, 1);


    return true;
}

int panic_hook(lua_State* l) {
    char const *message = lua_tostring(l, -1);
    printf("Lua panic: %s\n", message);
    Logger_Write("ERROR: Lua panic: %s\n", message);
    return 0;
}

void printLuaStack(lua_State* L) {
    int top = lua_gettop(L);

    std::string str = "From top to bottom, the lua stack is \n";
    for (unsigned index = top; index > 0; index--)
    {
        int type = lua_type(L, index);
        switch (type)
        {
            // booleans
            case LUA_TBOOLEAN:
                str = str + (lua_toboolean(L, index) ? "true" : "false") + "\n";
                break;

            // numbers
            case LUA_TNUMBER:
                str = str + std::to_string(lua_tonumber(L, index)) + "\n";
                break;

        // strings
            case LUA_TSTRING:
                str = str + lua_tostring(L, index) + "\n";
                break;

            // other
            default:
                str = str + lua_typename(L, type) + "\n";
                break;
        }
    }

    str = str + "\n";
    std::cout << str;
}


Vm::Vm(
    Host* host,
    PicoRam* memory,
    Graphics* graphics,
    Input* input,
    Audio* audio) :
        _loadedCart(nullptr),
        _luaState(nullptr),
        _cleanupDeps(false),
        //_targetFps(30),
        _picoFrameCount(0),
        _cartChangeQueued(false),
        _nextCartKey(""),
        _cartLoadError(""),
        _cartdataKeyCount(0),
        _currentCartdataKey("")
{
    _host = host;

    if (memory == nullptr) {
        memory = new PicoRam();
        _cleanupDeps = true;
    }
    _memory = memory;

    _pauseMenu = false;
    _clearInputOnResume = false;
    memset(_drawStateCopy, 0, sizeof(drawState_t));
    
    if (graphics == nullptr) {
        graphics = new Graphics(get_font_data(), _memory);
        _cleanupDeps = true;
    }
    _graphics = graphics;

    if (input == nullptr){
        input = new Input(memory);
        _cleanupDeps = true;
    }
    _input = input;

    if (audio == nullptr) {
        audio = new Audio(_memory);
        _cleanupDeps = true;
    }
    _audio = audio;

    //this can probably go away when I'm loading actual carts and just have to expose api to lua
    Logger_Write("Initializing global api\n");
    initPicoApi(_memory, _graphics, _input, this, _audio);
    //initGlobalApi(_graphics);

    //reset memory (may have to be more selective about zeroing out to be accurate?)
    _memory->Reset();

    //seed rng
    api_srand(vmInitialRandomSeed());

    //set graphics state
    _graphics->color();
    _graphics->clip();
    _graphics->pal();

    //reset audio
    _audio->resetAudioState();

    // Not luaL_newstate(): that wires Lua straight to malloc, and Lua's churn
    // fragments a fixed-size heap badly enough to kill carts that have plenty
    // of room. See luapool.h. `make LUAPOOL=0` restores the old wiring so the
    // two can be timed against each other.
#if defined(FAKE08_NO_LUA_POOL)
    _luaState = luaL_newstate();
#else
    _luaPool = fake08_lua_pool_create();
    _luaState = lua_newstate(fake08_lua_alloc, _luaPool);
#endif
    lua_atpanic(_luaState, panic_hook);

    lua_setpico8memory(_luaState, (uint8_t *)&_memory->data);
    _initializeLuaState(_luaState);
}

Vm::~Vm(){
    CloseCart();

    if (_luaState != nullptr) {
        Logger_Write("closing lua state\n");
    
        lua_close(_luaState);
        _luaState = nullptr;
        Logger_Write("closed lua state\n");
    }
    else {
        Logger_Write("lua state was null\n");
    }

    // Only after lua_close: that is what returns every object to the pool.
    fake08_lua_pool_destroy(_luaPool);
    _luaPool = nullptr;


    if (_cleanupDeps){
        if (_input != nullptr) {
            delete _input;
        }
        if (_graphics != nullptr) {
            delete _graphics;
        }
        if (_audio != nullptr) {
            delete _audio;
        }
        if (_memory != nullptr) {
            delete _memory;
        }
    }
}

PicoRam* Vm::getPicoRam(){
    return _memory;
}

jmp_buf place;
bool abortLua;


bool Vm::loadCart(Cart* cart) {
    _picoFrameCount = 0;

    _cartdataKeyCount = 0;
    _currentCartdataKey = "";

    // Reset replaces the framebuffer, including any deferred pixels from the
    // outgoing cart. Do not replay those pixels into a now-stale mapping.
#if defined(FAKE08_GFX_CPU_CMDS)
    _graphics->discardCpuCommands();
#endif
    //reset memory (may have to be more selective about zeroing out to be accurate?)
    _memory->Reset();

    //seed rng
    api_srand(vmInitialRandomSeed());

    //set graphics state
    _graphics->color();
    _graphics->clip();
    _graphics->pal();

    if (cart->LuaString == "") {
        if (_cartLoadError == "") {
            _cartLoadError = "No Lua to load. Aborting cart load";
        }
        Logger_Write("%s\n", _cartLoadError.c_str());
        
        // Clear cart change queue to prevent infinite loop
        _cartChangeQueued = false;

        return false;
    }

    //reset audio
    _audio->resetAudioState();

    //copy data from cart rom to ram
    vm_reload(0, 0, sizeof(cart->CartRom), cart);

    _loadedCart = cart;
    _cartChangeQueued = false;
    abortLua = false;


    //customize bios per host's requirements
    if (cart->FullCartPath == DefaultCartName || cart->FullCartPath == SettingsCartName) {
        std::string customBiosLua = _host->customBiosLua();

        if (customBiosLua.length() > 0) {
            int doStrRes = luaL_dostring(_luaState, customBiosLua.c_str());

            if (doStrRes != LUA_OK){
                //bad lua passed
                Logger_Write("Error: %s\n", lua_tostring(_luaState, -1));
                lua_pop(_luaState, 1);
            }
        }
    }

    //move this to cart glue code?
    if (_cartBreadcrumb.length() > 0) {
        // __addbreadcrumb and the __f08_menu_items table it mutates live in
        // the real global environment; the cart sandbox ExecuteLua targets
        // deliberately excludes them, so running this there always failed
        // with "attempt to call global '__addbreadcrumb' (a nil value)".
        ExecuteLuaGlobal("__addbreadcrumb(\"" + _cartBreadcrumb +"\", \"" + _prevCartKey +"\")");
    }

    // Only clear error if we successfully loaded a non-default cart
    // (preserve error when loading default cart to display it)
    if (cart->FullCartPath != DefaultCartName) {
        _cartLoadError = "";
    }

    return true;
}

bool Vm::LoadBiosCart(){
    CloseCart();
    Cart *cart = new Cart(DefaultCartName, "");

    bool success = loadCart(cart);

    if (!success) {
        CloseCart();
    }
    return success;
}

void Vm::LoadSettingsCart(){
    CloseCart();

    Cart *cart = new Cart(SettingsCartName, "");

    bool success = loadCart(cart);

    if (!success) {
        CloseCart();
    }
}

bool Vm::LoadCart(std::string filename, bool loadBiosOnFail){
    // if (filename == "__FAKE08-DEFAULT.p8") {
    //     LoadBiosCart();
    //     return;
    // }
    if (filename == "__FAKE08-SETTINGS.p8") {
        LoadSettingsCart();
        return true;
    }
    Logger_Write("Loading cart %s\n", filename.c_str());
    CloseCart();

    // If the filename is an absolute path, update the cart directory
    if (isAbsolutePath(filename)) {
        std::string dir = getDirectory(filename);
        if (dir.length() > 0) {
            Logger_Write("Setting cart directory to %s\n", dir.c_str());
            _host->setCartDirectory(dir);
            // Also update the cart list for the default cart
            SetCartList(_host->listcarts());
        }
    }

    Logger_Write("Calling Cart Constructor\n");
    auto cartDir = _host->getCartDirectory();
    Cart *cart = new Cart(filename, cartDir);
    Logger_Write("Cart Constructor called\n");

    _cartLoadError = cart->LoadError;

    // If cart has a load error (file not found, etc.), load default cart with error
    if (cart->LoadError.length() > 0) {
        Logger_Write("Cart load error: %s\n", cart->LoadError.c_str());
        // Save the error message so default cart can display it
        _cartLoadError = cart->LoadError;
        delete cart;
        // Load default cart to display error
        LoadBiosCart();
        return false;
    }

    bool success = loadCart(cart);
    Logger_Write("Loaded cart into vm\n");

    if (!success) {
        delete cart;
        if (_cartLoadError.length() == 0) {
            _cartLoadError = "Cart file has no Lua code";
        }
        LoadBiosCart();
    }

    return success;
}

bool Vm::LoadCart(const unsigned char* cartData, size_t size, bool loadBiosOnFail){
    Logger_Write("Loading cart from memory\n");
    CloseCart();

    Logger_Write("Calling Cart Constructor\n");
    Cart *cart = new Cart(cartData, size);

    _cartLoadError = cart->LoadError;

    bool success = loadCart(cart);

    if (loadBiosOnFail && !success) {
        // This has to actually load the bios, not just close. CloseCart now
        // releases the outgoing cart's coroutine, so leaving nothing in its
        // place means __z8_tick has nothing to resume and returns -1 for
        // every frame from here on -- a frozen screen with no error on it.
        // The path is live: source/main.cpp:116 boots an N64 direct-boot cart
        // this way, and libretro.cpp:763 loads a frontend-supplied ROM this
        // way, so a corrupt cart from either lands here.
        delete cart;
        if (_cartLoadError.length() == 0) {
            _cartLoadError = "Cart data has no Lua code";
        }
        LoadBiosCart();
    }

    return success;
}

void Vm::togglePauseMenu(){
    _input->SetState(0, 0);
    if (_memory->drawState.suppressPause) {    
        _memory->drawState.suppressPause = 0;
        return;
    }

    _pauseMenu = !_pauseMenu;

    if (_pauseMenu){
        //save old draw state
        //0x5f00-0x5f3f - 64 bytes
        memcpy(_drawStateCopy, &_memory->drawState, 64);

        _graphics->pal();
        _graphics->fillp(0);
        _graphics->clip();
        _graphics->camera();
        _graphics->color();

        // Pause audio
        _audio->setPaused(true);
    }
    else{
        //restore old draw state
        memcpy(&_memory->drawState, _drawStateCopy, 64);
        // Clear input on next update so the button press that closed the menu
        // doesn't get passed to the cart
        _clearInputOnResume = true;

        // Resume audio
        _audio->setPaused(false);
    }
    
}

bool Vm::IsPaused(){
    return _pauseMenu;
}


//https://stackoverflow.com/a/30606613
std::vector<uint8_t> HexToBytes(std::string hex) {
  std::vector<uint8_t> bytes;

  hex.erase(std::remove(hex.begin(), hex.end(), '\n'), hex.end());
  hex.erase(std::remove(hex.begin(), hex.end(), '\r'), hex.end());

  for (unsigned int i = 0; i < hex.length(); i += 2) {
    std::string byteString = hex.substr(i, 2);
    uint8_t byte = (uint8_t) strtol(byteString.c_str(), NULL, 16);
    bytes.push_back(byte);
  }

  return bytes;
}

std::string Vm::getSerializedCartData() {
    std::string outputstr = "";

    char hex_string[9] = "00000000";

    //ATTN: writing one byte at a time instead of one 32 bit int at a time
    //to ensure same behavior across platforms and cpu architectures
    for(int i = 0; i < 64; i++){
        for(int b = 3; b >= 0; b--){
            uint8_t byte = _memory->data[0x5e00 + (i*4) + b];

            sprintf(hex_string, "%02x", byte);

            outputstr.append(hex_string);
        }

        if ((i + 1) % 8 == 0) {
            outputstr.append("\n");
        }
    }

    return outputstr;
}

void Vm::deserializeCartDataToMemory(std::string cartDataStr) {
    //populate from string (assume correct length? TODO: validation)
    std::vector<uint8_t> bytesVector = HexToBytes(cartDataStr);

    //ATTN: writing one byte at a time instead of one 32 bit int at a time
    //to ensure same behavior across platforms and cpu architectures
    for(size_t i = 0; i < 64; i++){
        size_t idxStart = (i*4);
        size_t idxEnd = idxStart + 3;
        if (idxEnd < bytesVector.size()){
            _memory->data[0x5e00 + idxStart + 0] = bytesVector[idxEnd];
            _memory->data[0x5e00 + idxStart + 1] = bytesVector[idxEnd - 1];
            _memory->data[0x5e00 + idxStart + 2] = bytesVector[idxEnd - 2];
            _memory->data[0x5e00 + idxStart + 3] = bytesVector[idxEnd - 3];
        }
    }
}

bool Vm::Step(){
    // A cart that handed over by calling load() left its whole heap behind
    // (see releaseCartLuaMemory). This is the first point at which that cart
    // has unwound and become unreachable, so it is the first point the memory
    // can actually be taken back. One hitch on the frame after a cart change,
    // which already costs far more than this in parsing.
    if (_luaCollectionDeferred && _luaState != nullptr) {
        _luaCollectionDeferred = false;
        // Both still name the cart that just handed over; the incoming cart
        // replaces them from inside its own coroutine, which has not been
        // resumed yet. __z8_loop is left alone -- that one is already the
        // incoming cart's.
        dropCartSandboxRefs();
        lua_gc(_luaState, LUA_GCCOLLECT, 0);
    }

    _picoFrameCount++;
#if defined(FAKE08_LUA_TRACE_LIVE)
    // Function traces are admitted by call density, not lifetime call count:
    // a once-per-frame helper is old, not hot. Keep the epoch in z8lua so the
    // entry probe needs no timer read and dense foreach callbacks stand out.
    luaV_tracejit_frame();
#endif
    bool ret = false;
    lua_getglobal(_luaState, "__z8_tick");
    int status = lua_pcall(_luaState, 0, 1, 0);
    if (status != LUA_OK)
    {
        char const *message = lua_tostring(_luaState, -1);
        Logger_Write("error calling tick function: %s\n", message);
        _cartLoadError = "Error in main loop: " + std::string(message);
        lua_pop(_luaState, 1);
        // Return to menu on error
        QueueCartChange(DefaultCartName);
        return false;
    }
    else
    {
#if defined(__N64__) && defined(FAKE08_LUA_AOT)
        // __z8_run_cart only creates the coroutine. The cart sandbox and its
        // lifecycle closures are materialized when __z8_tick first resumes
        // that coroutine, so probe after this completed tick rather than at
        // vm_run time (which would correctly find zero prototypes).
        n64_lua_aot_probe_state(_luaState);
#endif
        int tickResult = (int)lua_tonumber(_luaState, -1);
        ret = tickResult >= 0;
        // If __z8_tick returned -1, it means there was an error (already handled in Lua)
        // but we should ensure error message is set if it's not already
        if (tickResult == -1 && _cartLoadError.empty()) {
            _cartLoadError = "Error in cart execution";
        }
    }
    lua_pop(_luaState, 1);

    // A console gets powered off mid-game rather than quit from a menu, so a
    // save that only lands at a cart boundary would lose the run that earned
    // it. Commit a couple of seconds after the writing stops instead, which
    // collapses a burst of dsets into one write.
    if (_cartdataDirty && ++_cartdataIdleFrames >= 120) {
        saveCurrentCartData();
    }

    // Process any queued cart change (from reset, load, etc.)
    if (_cartChangeQueued) {
        Logger_Write("Processing cart change, _pauseMenu = %s\n", _pauseMenu ? "true" : "false");
        _prevCartKey = CurrentCartFilename();
        if (_nextCartSize > 0){
            LoadCart(_nextCartData, _nextCartSize);
        }
        else {
            LoadCart(_nextCartKey);
        }
        // Only run if cart loaded successfully (has Lua code)
        if (_loadedCart && !_loadedCart->LuaString.empty()) {
            Logger_Write("Before vm_run, _pauseMenu = %s\n", _pauseMenu ? "true" : "false");
            vm_run();
            Logger_Write("After vm_run, _pauseMenu = %s\n", _pauseMenu ? "true" : "false");
        }
        else {
            Logger_Write("Cart load failed, not running vm_run()\n");
            // Clear cart change queue to prevent infinite retry loop
            _cartChangeQueued = false;
        }
    }

    return ret;
}

// void Vm::UpdateAndDraw() {
//     update_buttons();

//     _picoFrameCount++;

//     if (_cartChangeQueued) {
//         _prevCartKey = CurrentCartFilename();
//         if (_nextCartSize > 0){
//             LoadCart(_nextCartData, _nextCartSize);
//         }
//         else {
//             LoadCart(_nextCartKey);
//         }
//     }

//     if (_pauseMenu){

//         lua_getglobal(_luaState, "__f08_menu_update");
//         lua_call(_luaState, 0, 0);
//         lua_pop(_luaState, 0);

//         lua_getglobal(_luaState, "__f08_menu_draw");
//         lua_call(_luaState, 0, 0);
//         lua_pop(_luaState, 0);
//     }
//     else{
//         // Push the _update function on the top of the lua stack
//         if (_targetFps == 60) {
//             lua_getglobal(_luaState, "_update60");
//             if (!lua_isfunction(_luaState, -1)) {
//                 lua_getglobal(_luaState, "_update");
//             }
//         } else {
//             lua_getglobal(_luaState, "_update");
//             if (!lua_isfunction(_luaState, -1)) {
//                 lua_getglobal(_luaState, "_update60");
//             }
//         }

//         if (lua_isfunction(_luaState, -1)) {
//             if (lua_pcall(_luaState, 0, 0, 0)){
//                 _cartLoadError = lua_tostring(_luaState, -1);
//                 Logger_Write("Error: %s\n", lua_tostring(_luaState, -1));
//                 lua_pop(_luaState, 1);
//                 QueueCartChange(BiosCartName);
//                 return;
//             }
//         }
//         //pop the update fuction off the stack now that we're done with it
//         lua_pop(_luaState, 0);

//         lua_getglobal(_luaState, "_draw");
//         if (lua_isfunction(_luaState, -1)) {
//             if (lua_pcall(_luaState, 0, 0, 0)){
//                 _cartLoadError = lua_tostring(_luaState, -1);
//                 Logger_Write("Error: %s\n", lua_tostring(_luaState, -1));
//                 lua_pop(_luaState, 1);
//                 QueueCartChange(BiosCartName);
//                 return;
//             }
//         }
//         lua_pop(_luaState, 0);

//         if (_input->btnp(6)) {
//             togglePauseMenu();
//         }
//     }

// }

uint8_t* Vm::GetPicoInteralFb(){
    return _graphics->GetP8FrameBuffer();
}

uint8_t* Vm::GetScreenPaletteMap(){
    return _graphics->GetScreenPaletteMap();
}

void Vm::FillAudioBuffer(void *audioBuffer, size_t offset, size_t size){
#if defined(__N64__)
   n64_audio_rsp_fill_buffer(_audio, audioBuffer, offset, size);
#else
   _audio->FillAudioBuffer(audioBuffer, offset, size);
#endif
}

// Drops the two references that name the outgoing cart's sandbox: the global
// that was its _ENV and the registry copy luaV_execute's _ENV fallback reads.
// __z8_run_cart overwrites both when the incoming cart's coroutine first runs,
// which is too late to matter and, on the deferred path, has not happened yet.
void Vm::dropCartSandboxRefs() {
    lua_pushnil(_luaState);
    lua_setglobal(_luaState, "__cart_sandbox");

    lua_pushnil(_luaState);
    lua_setfield(_luaState, LUA_REGISTRYINDEX, LUA_PICO8_SANDBOX);
}

// Hands back everything the outgoing cart's Lua code was holding.
//
// Nothing else does this in time. The Lua state outlives every cart, and a
// finished cart stays wholly reachable from three places: the __cart_sandbox
// global that was its _ENV, the registry copy luaV_execute's _ENV fallback
// reads, and the suspended __z8_loop coroutine, whose stack still holds the
// cart's locals. __z8_run_cart does drop all three -- but not until it is
// already running, which is after the replacement Cart has been allocated.
//
// On a fixed 8MB heap that ordering is the difference between a cart change
// and a hard death, and the place it bites is the recovery path: a cart that
// exhausts memory falls back to the menu, and the menu is then built against
// a heap the cart that just died still owns. Freeing first makes the fallback
// an ordinary load. Measured on device: 5.2MB -> 60KB, 7.7ms.
//
// Discarding cart globals across a load is also what PICO-8 does -- only the
// memory map survives one -- so this costs no fidelity.
void Vm::releaseCartLuaMemory() {
    if (_luaState == nullptr) {
        return;
    }

    // Except when the outgoing cart is the one that asked for the change. A
    // cart calling load() is suspended in the C frame directly below this
    // one, so its coroutine is still a GC root -- the main thread's stack
    // holds it as the argument to the coresume that is still in progress --
    // and so is its sandbox, through the _ENV upvalue of the function running
    // there. None of the three references above is what keeps it alive, so
    // dropping them frees nothing and the full collection would walk the
    // whole heap for it.
    //
    // It cannot simply be left to the incremental collector either. Lua paces
    // collection by allocation, and the cart being loaded into is usually
    // quiet -- measured on the desktop suite, a 3.5MB outgoing cart was still
    // entirely resident 60 ticks after the handover, and creeping upward. So
    // the collection is deferred to the next Step instead, which is the first
    // moment the caller has actually unwound.
    if (_loadCalledFromRunningCart) {
        _luaCollectionDeferred = true;
        return;
    }

    dropCartSandboxRefs();

    // Safe only here. On the deferred path __z8_run_cart has already pointed
    // this at the incoming cart's coroutine by the time the collection runs.
    lua_pushnil(_luaState);
    lua_setglobal(_luaState, "__z8_loop");

    // A step will not do: these are large old objects, and the point is to
    // have the memory back before the next allocation rather than eventually.
    lua_gc(_luaState, LUA_GCCOLLECT, 0);
}

void Vm::CloseCart() {
#if defined(FAKE08_GFX_CPU_CMDS)
    // A closed cart has no presentation boundary at which its unfinished draw
    // batch should become visible.
    _graphics->discardCpuCommands();
#endif
#if defined(FAKE08_LUA_TRACE_LIVE)
    // The Lua state outlives carts and its pool can recycle Proto addresses.
    // Drop native identities before releasing the outgoing sandbox.
    luaV_tracejit_reset();
#endif
#if defined(__N64__) && defined(FAKE08_LUA_AOT)
    n64_lua_aot_reset();
#endif
    if (_loadedCart){
        Logger_Write("deleting cart\n");
        delete _loadedCart;
        _loadedCart = nullptr;
    }

    releaseCartLuaMemory();

    // if (_luaState) {
    //     Logger_Write("closing lua state\n");
    //     lua_close(_luaState);
    //     _luaState = nullptr;
    // }

    Logger_Write("writing cart data\n");
    saveCurrentCartData();

    Logger_Write("resetting state\n");
    _targetFps = 60;
    _picoFrameCount = 0;
    //the next game's carts are different files under the same names
    clearReloadCache();
}

void Vm::QueueCartChange(std::string filename){
    _nextCartKey = filename;
    _nextCartData = nullptr;
    _nextCartSize = 0;
    _cartChangeQueued = true;
    _pauseMenu = false;
    _clearInputOnResume = true;
    _audio->setPaused(false);
}

void Vm::QueueCartChange(const unsigned char* cartData, size_t size){
    _nextCartKey = "";
    _nextCartData = cartData;
    _nextCartSize = size;
    _cartChangeQueued = true;
    _pauseMenu = false;
    _clearInputOnResume = true;
    _audio->setPaused(false);
}

int Vm::GetTargetFps() {
    return _targetFps;
}

std::string Vm::CurrentCartFilename(){
    if (_loadedCart){
        return _loadedCart->FullCartPath;
    }

    return "";
}

int Vm::GetFrameCount() {
    return _picoFrameCount;
}

void Vm::SetCartList(vector<string> cartList){
    std::sort(cartList.begin(), cartList.end());
    _cartList = cartList;
}

vector<string> Vm::GetCartList(){
    return _cartList;
}

vector<string> Vm::GetDirList(){
    return _host->listdirs();
}

bool Vm::ChangeDirectory(string dir){
    std::string currentDir = _host->getCartDirectory();
    std::string newDir;
    
    if (dir == "..") {
        // Go up one directory
        size_t lastSlash = currentDir.find_last_of("/\\");
        if (lastSlash != std::string::npos && lastSlash > 0) {
            newDir = currentDir.substr(0, lastSlash);
        } else {
            return false; // Already at root
        }
    } else if (dir.length() > 0 && (dir[0] == '/' || dir.find(':') != std::string::npos)) {
        // Absolute path
        newDir = dir;
    } else {
        // Relative path
        newDir = currentDir + "/" + dir;
    }
    
    // Verify the directory exists by trying to list its contents
    _host->setCartDirectory(newDir);
    vector<string> testList = _host->listcarts();
    
    // Update cart list even if empty (the directory might only contain subdirs)
    SetCartList(testList);
    
    Logger_Write("Changed directory to: %s\n", newDir.c_str());
    return true;
}

string Vm::GetCurrentDirectory(){
    return _host->getCartDirectory();
}

string Vm::GetBiosError() {
    return _cartLoadError;
}

void Vm::GameLoop() {
    Logger_Write("Start of GameLoop()\n");

    #if defined(__N64__)
    profile_init(NULL);
    profile_register(kProfileFrame, "Frame", 0);
    profile_register(kProfileStep, "Step (lua)", 1);
    profile_register(kProfileDraw, "Draw", 1);
    profile_register(kProfileAudio, "Audio", 1);
#if defined(FAKE08_AUDIO_RSP_EVENTS)
    profile_register(kProfileAudioWait, "Audio wait", 1);
#endif
    #endif

    #if defined(LUA_PROFILE) && defined(FAKE08_LUA_PROFILE_REPLAY_F)
    bool luaProfileStarted = false;
    bool luaProfileFinished = false;
    #endif
    #if defined(FAKE08_REPLAY_TIMING) && \
        defined(FAKE08_LUA_PROFILE_REPLAY_F)
    bool replayFrameTimingStarted = false;
    bool replayFrameTimingFinished = false;
    struct ReplayFrameTiming {
        uint64_t frame = 0;
        uint64_t step = 0;
        uint64_t draw = 0;
        uint32_t frames = 0;
    } replayFrameTiming;
    #endif

    while (_host->shouldRunMainLoop())
    {
        //shouldn't need to set this every frame
        //_host->setTargetFps(_targetFps);

        //is this better at the end of the loop?
        _host->waitForTargetFps();

        if (_host->shouldQuit()) break; // break in order to return to hbmenu
        //this should probably be handled just in the host class
        _host->changeStretch();

        #if defined(__N64__)
        PROFILE_START(kProfileFrame);
        PROFILE_START(kProfileStep);
        #endif

        // Measured in the same COP0 tick domain as the C-call and GC
        // accumulators inside z8lua, so the three-way split is internally
        // consistent. profile.h's kProfileStep covers the same region but
        // isn't readable programmatically, so it stays as the cross-check
        // rather than the source of the ratios.
        #if defined(LUA_PROFILE) && defined(FAKE08_LUA_PROFILE_REPLAY_F)
        // The replay counter is the stable cross-build clock: gameplay gets
        // slower in exactly the scene we need to compare, so wall time and
        // broad PICO-frame buckets do not identify equivalent work. Counters
        // outside the interval are harmless; reset at the first boundary and
        // dump before one post-window opcode can enter the result.
        uint32_t const luaProfileEnd =
            FAKE08_LUA_PROFILE_REPLAY_F + FAKE08_LUA_PROFILE_REPLAY_N;
        if (!luaProfileStarted &&
            g_n64_replay_poll >= FAKE08_LUA_PROFILE_REPLAY_F) {
            luaprof_reset();
            luaProfileStarted = true;
            debugf("lua replay profile: begin poll=%lu end=%lu\n",
                   (unsigned long)g_n64_replay_poll,
                   (unsigned long)luaProfileEnd);
        }
        bool const luaProfileThisStep =
            luaProfileStarted && !luaProfileFinished &&
            g_n64_replay_poll < luaProfileEnd;
        if (luaProfileThisStep) luaprof_step_begin();
        #else
        luaprof_step_begin();
        #endif

        #if defined(FAKE08_REPLAY_TIMING) && \
            defined(FAKE08_LUA_PROFILE_REPLAY_F)
        uint32_t const replayTimingEnd =
            FAKE08_LUA_PROFILE_REPLAY_F + FAKE08_LUA_PROFILE_REPLAY_N;
        if (!replayFrameTimingStarted &&
            g_n64_replay_poll >= FAKE08_LUA_PROFILE_REPLAY_F) {
            replayFrameTimingStarted = true;
            debugf("replay frame timing: begin poll=%lu end=%lu\n",
                   (unsigned long)g_n64_replay_poll,
                   (unsigned long)replayTimingEnd);
        }
        bool const replayTimingThisFrame =
            replayFrameTimingStarted && !replayFrameTimingFinished &&
            g_n64_replay_poll < replayTimingEnd;
        uint32_t const replayFrameStart = replayTimingThisFrame
            ? TICKS_READ() : 0;
        uint32_t const replayStepStart = replayFrameStart;
        #endif

        //update buttons needs to be callable from the cart, and also flip
        //it should update call the pico part of scanInput and set the values in memory
        //then we don't need to pass them in here
        //UpdateAndDraw();
        Step();

        #if defined(FAKE08_REPLAY_TIMING) && \
            defined(FAKE08_LUA_PROFILE_REPLAY_F)
        if (replayTimingThisFrame)
            replayFrameTiming.step += TICKS_SINCE(replayStepStart);
        #endif

        #if defined(LUA_PROFILE) && defined(FAKE08_LUA_PROFILE_REPLAY_F)
        if (luaProfileThisStep) {
            luaprof_step_end();
        }
        #else
        luaprof_step_end();
        #endif

        #if defined(__N64__)
        PROFILE_STOP(kProfileStep);
        #endif

        #if defined(LUA_PROFILE)
        // Dumped outside the kProfileStep region: debugf goes out over
        // ISViewer and is far too slow to charge to the thing being measured.
        #if defined(FAKE08_LUA_PROFILE_REPLAY_F)
        // The exact-window dump is deferred until the end of this frame. In
        // addition to being outside Step, that keeps slow ISViewer output out
        // of the replay-aligned whole-frame timer below.
        #else
        // 128 frames ~= 2s at 60fps, matching Audio.cpp's dump cadence -- long
        // enough that a single GC spike doesn't dominate a report, short
        // enough to see a cart's phases (title vs gameplay) separately. Slow
        // catalog probes can override this so a two-phase observer completes
        // before the harness has collected its ordinary timing dumps.
        #if defined(FAKE08_LUA_PROFILE_DUMP_FRAMES)
        constexpr unsigned kLuaProfileDumpFrames =
            FAKE08_LUA_PROFILE_DUMP_FRAMES;
        #else
        constexpr unsigned kLuaProfileDumpFrames = 128;
        #endif
        static_assert(kLuaProfileDumpFrames > 0,
                      "Lua profile dump cadence must be positive");
        if (_picoFrameCount % kLuaProfileDumpFrames == 0) luaprof_dump();
        #endif
        #endif

        #if defined(__N64__) && defined(FAKE08_HEAPLOG)
        if (_picoFrameCount % 128 == 0) heapLog(_luaPool);
        #endif

#if defined(FAKE08_GFX_CPU_CMDS)
        _graphics->flushCpuCommands();
#endif
#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
        _graphics->n64CommandCensusEndFrame();
#endif
        uint8_t* picoFb = GetPicoInteralFb();
        uint8_t* screenPaletteMap = GetScreenPaletteMap();

#if defined(__N64__) && defined(FAKE08_AUDIO_RSP_EVENTS)
        // Produce the CPU/control-rate half before Draw, but leave the queued
        // event + fused RSP passes in flight. Host drawing does not mutate
        // sound state, and its ~1.2 ms CPU command-generation window is useful
        // work that can cover most of the whole-fill RSP barrier.
        bool eventAudioPending = false;
        int fillsThisFrame = 0;
        if (_host->shouldFillAudioBuff()) {
            PROFILE_START(kProfileAudio);
            FillAudioBuffer(_host->getAudioBufferPointer(), 0,
                            _host->getAudioBufferSize());
            PROFILE_STOP(kProfileAudio);
            eventAudioPending = true;
            fillsThisFrame = 1;
        }
#endif

        #if defined(__N64__)
        PROFILE_START(kProfileDraw);
        #endif

        #if defined(FAKE08_REPLAY_TIMING) && \
            defined(FAKE08_LUA_PROFILE_REPLAY_F)
        uint32_t const replayDrawStart = replayTimingThisFrame
            ? TICKS_READ() : 0;
        #endif

        _host->drawFrame(picoFb, screenPaletteMap, _memory->drawState.drawMode);

        #if defined(FAKE08_REPLAY_TIMING) && \
            defined(FAKE08_LUA_PROFILE_REPLAY_F)
        if (replayTimingThisFrame)
            replayFrameTiming.draw += TICKS_SINCE(replayDrawStart);
        #endif

        #if defined(__N64__)
        PROFILE_STOP(kProfileDraw);
        #endif

#if defined(__N64__) && defined(FAKE08_AUDIO_RSP_EVENTS)
        if (eventAudioPending) {
            PROFILE_START(kProfileAudioWait);
            n64_audio_rsp_event_wait();
            _host->playFilledAudioBuffer();
            PROFILE_STOP(kProfileAudioWait);
        }

        // Catch-up fills reuse the streaming runway, so they retire serially
        // after Draw. This check also covers a buffer that became writable
        // during Draw: testing only before Draw could defer it for a complete
        // guest frame and needlessly reduce the AI queue's margin.
        while (fillsThisFrame < 4 && _host->shouldFillAudioBuff()) {
            PROFILE_START(kProfileAudio);
            FillAudioBuffer(_host->getAudioBufferPointer(), 0,
                            _host->getAudioBufferSize());
            PROFILE_STOP(kProfileAudio);
            PROFILE_START(kProfileAudioWait);
            n64_audio_rsp_event_wait();
            _host->playFilledAudioBuffer();
            PROFILE_STOP(kProfileAudioWait);
            ++fillsThisFrame;
        }
#else
        if (_host->shouldFillAudioBuff()) {
            #if defined(__N64__)
            PROFILE_START(kProfileAudio);
            #endif

            // A slow guest frame can consume several DMA buffers. Drain every
            // writable slot before returning to Lua; one-fill-per-frame caps
            // delivered audio at fps * buffer_length and guarantees starvation
            // below ~49.2 fps for the N64's 448-frame buffers.
#if defined(__N64__)
            int fillsThisFrame = 0;
#endif
            do {
                FillAudioBuffer(_host->getAudioBufferPointer(), 0,
                                _host->getAudioBufferSize());
                _host->playFilledAudioBuffer();
#if defined(__N64__)
                ++fillsThisFrame;
                // Never let an audio workload slower than real time turn this
                // into an infinite producer loop. Four mirrors the N64 DMA
                // ring depth: after that, give the guest one chance to advance.
            } while (fillsThisFrame < 4 && _host->shouldFillAudioBuff());
#else
            } while (false);
#endif

            #if defined(__N64__)
            PROFILE_STOP(kProfileAudio);
            #endif
        }
#endif

        #if defined(FAKE08_REPLAY_TIMING) && \
            defined(FAKE08_LUA_PROFILE_REPLAY_F)
        if (replayTimingThisFrame) {
            replayFrameTiming.frame += TICKS_SINCE(replayFrameStart);
            ++replayFrameTiming.frames;
        }
        #endif

        #if defined(__N64__)
        PROFILE_STOP(kProfileFrame);
        profile_next_frame();
        #endif

        #if defined(FAKE08_REPLAY_TIMING) && \
            defined(FAKE08_LUA_PROFILE_REPLAY_F)
        if (replayFrameTimingStarted && !replayFrameTimingFinished
            && g_n64_replay_poll >= replayTimingEnd) {
            uint32_t const frames = replayFrameTiming.frames;
            if (frames != 0) {
                uint32_t const frameTicks =
                    (uint32_t)(replayFrameTiming.frame / frames);
                uint32_t const stepTicks =
                    (uint32_t)(replayFrameTiming.step / frames);
                uint32_t const drawTicks =
                    (uint32_t)(replayFrameTiming.draw / frames);
                uint32_t const restTicks =
                    frameTicks - stepTicks - drawTicks;
                debugf("replay frame profile: %lu frames frame=%dus step=%dus draw=%dus audio/rest=%dus\n",
                       (unsigned long)frames,
                       TIMER_MICROS(frameTicks), TIMER_MICROS(stepTicks),
                       TIMER_MICROS(drawTicks), TIMER_MICROS(restTicks));
            } else {
                debugf("replay frame profile: empty interval\n");
            }
            replayFrameTimingFinished = true;
        }
        #endif

        #if defined(LUA_PROFILE) && defined(FAKE08_LUA_PROFILE_REPLAY_F)
        if (luaProfileStarted && !luaProfileFinished
            && g_n64_replay_poll >= luaProfileEnd) {
            debugf("lua replay profile: end poll=%lu\n",
                   (unsigned long)g_n64_replay_poll);
            luaprof_dump();
            luaProfileFinished = true;
        }
        #endif
    }
}

bool Vm::ExecuteLuaGlobal(string luaString) {
    if (luaL_dostring(_luaState, luaString.c_str()) != LUA_OK) {
        Logger_Write("Error executing global Lua code: %s\n", lua_tostring(_luaState, -1));
        lua_pop(_luaState, 1);
        return false;
    }
    return true;
}

bool Vm::ExecuteLua(string luaString, string callbackFunction) {
    // Get the sandbox environment
    lua_getglobal(_luaState, "__cart_sandbox");
    
    if (!lua_istable(_luaState, -1)) {
        fprintf(stderr, "__cart_sandbox is not a table\n");
        lua_pop(_luaState, 1);
        return false;
    }
    
    // Load the Lua code with the sandbox as its environment
    if (luaL_loadstring(_luaState, luaString.c_str()) != LUA_OK) {
        fprintf(stderr, "Error loading Lua code: %s\n", lua_tostring(_luaState, -1));
        lua_pop(_luaState, 2); // Remove the error message and sandbox table
        return false;
    }
    
    // Set the environment of the loaded function to the sandbox
    lua_pushvalue(_luaState, -2); // Duplicate the sandbox table
    lua_setupvalue(_luaState, -2, 1); // Set it as the first upvalue of the function (environment)
    
    // Execute the loaded Lua code in the sandbox environment
    if (lua_pcall(_luaState, 0, 0, 0) != LUA_OK) {
        fprintf(stderr, "Error executing Lua code: %s\n", lua_tostring(_luaState, -1));
        lua_pop(_luaState, 2); // Remove the error message and sandbox table
        return false;
    }
    
    if (callbackFunction.length() > 0) {
        // Get the callback function from the sandbox
        lua_getfield(_luaState, -1, callbackFunction.c_str());
        
        if (!lua_isfunction(_luaState, -1)) {
            fprintf(stderr, "Callback function '%s' not found in sandbox\n", callbackFunction.c_str());
            lua_pop(_luaState, 2); // Remove the nil value and sandbox table
            return false;
        }
        
        // Call the function
        if (lua_pcall(_luaState, 0, 1, 0) != LUA_OK) {
            fprintf(stderr, "Error calling callback function: %s\n", lua_tostring(_luaState, -1));
            lua_pop(_luaState, 2); // Remove the error message and sandbox table
            return false;
        }
        
        // Get the result
        bool result = lua_toboolean(_luaState, -1);
        lua_pop(_luaState, 2); // Remove the result and sandbox table
        
        return result;
    }
    
    // Clean up the sandbox table
    lua_pop(_luaState, 1);
    
    return true;
}
const int MemoryUpperBound = 0x10000;

uint8_t Vm::vm_peek(int addr){
    if (addr < 0 || addr > MemoryUpperBound){
        return 0;
    }

#if defined(__N64__) && (defined(FAKE08_GFX_RSP_CMDS) || \
                        defined(FAKE08_GFX_CMD_CENSUS) || \
                        defined(FAKE08_GFX_CPU_CMDS))
    n64GraphicsMemoryRead(_graphics, addr, 1);
#endif
    return _memory->data[addr];
}

int16_t Vm::vm_peek2(int addr){
#if defined(__N64__) && (defined(FAKE08_GFX_RSP_CMDS) || \
                        defined(FAKE08_GFX_CMD_CENSUS) || \
                        defined(FAKE08_GFX_CPU_CMDS))
    n64GraphicsMemoryRead(_graphics, addr, 2);
#endif
    //zepto8
    int16_t bits = 0;
    for (int i = 0; i < 2; ++i)
    {
        /* This code handles partial reads by adding zeroes */
        if (addr + i < MemoryUpperBound)
            bits |= _memory->data[addr + i] << (8 * i);
        else if (addr + i >= MemoryUpperBound)
            bits |= _memory->data[addr + i - MemoryUpperBound] << (8 * i);
    }

    return bits;
}

//note: this should return a 32 bit fixed point number
fix32 Vm::vm_peek4(int addr){
#if defined(__N64__) && (defined(FAKE08_GFX_RSP_CMDS) || \
                        defined(FAKE08_GFX_CMD_CENSUS) || \
                        defined(FAKE08_GFX_CPU_CMDS))
    n64GraphicsMemoryRead(_graphics, addr, 4);
#endif
    //zepto8
    int32_t bits = 0;
    for (int i = 0; i < 4; ++i)
    {
        /* This code handles partial reads by adding zeroes */
        if (addr + i < MemoryUpperBound)
            bits |= _memory->data[addr + i] << (8 * i);
        else if (addr + i >= MemoryUpperBound)
            bits |= _memory->data[addr + i - MemoryUpperBound] << (8 * i);
    }

    return fix32::frombits(bits);
} 

void Vm::vm_poke(int addr, uint8_t value){
    //todo: check how pico 8 handles out of bounds
    if (addr < 0 || addr > MemoryUpperBound){
        return;
    }
    
#if defined(__N64__) && (defined(FAKE08_GFX_RSP_CMDS) || \
                        defined(FAKE08_GFX_CMD_CENSUS) || \
                        defined(FAKE08_GFX_CPU_CMDS))
    n64GraphicsMemoryWrite(_graphics, addr, 1);
#endif
    _memory->data[addr] = value;
    _audio->notifyMemoryWrite(addr, 1);
}

void Vm::vm_poke2(int addr, int16_t value){
    if (addr < 0 || addr > MemoryUpperBound - 1){
        return;
    }

#if defined(__N64__) && (defined(FAKE08_GFX_RSP_CMDS) || \
                        defined(FAKE08_GFX_CMD_CENSUS) || \
                        defined(FAKE08_GFX_CPU_CMDS))
    n64GraphicsMemoryWrite(_graphics, addr, 2);
#endif
    _memory->data[addr] = (uint8_t)value;
    _memory->data[addr + 1] = (uint8_t)(value >> 8);
    _audio->notifyMemoryWrite(addr, 2);

}

void Vm::vm_poke4(int addr, fix32 value){
    if (addr < 0 || addr > MemoryUpperBound - 3){
        return;
    }

#if defined(__N64__) && (defined(FAKE08_GFX_RSP_CMDS) || \
                        defined(FAKE08_GFX_CMD_CENSUS) || \
                        defined(FAKE08_GFX_CPU_CMDS))
    n64GraphicsMemoryWrite(_graphics, addr, 4);
#endif
    uint32_t ubits = (uint32_t)value.bits();
    _memory->data[addr + 0] = (uint8_t)ubits;
    _memory->data[addr + 1] = (uint8_t)(ubits >> 8);
    _memory->data[addr + 2] = (uint8_t)(ubits >> 16);
    _memory->data[addr + 3] = (uint8_t)(ubits >> 24);
    _audio->notifyMemoryWrite(addr, 4);
}

//Real PICO-8 flushes cartdata to disk on every dset, so a multi-cart game can
//hand settings and progress from one cart to the next through it -- POOM saves
//its control scheme this way, and reads it back in the game cart. Hosts with no
//writable filesystem (N64: libdragon only opens rom:/ and sd:/ paths, and DFS is
//read only) drop that write, and the next cart read all-zero bindings: fire came
//back as button 0, so turning left also fired. Keep a session copy alongside the
//host write so the handoff survives regardless of what the platform can store.
void Vm::saveCurrentCartData() {
    _cartdataDirty = false;
    _cartdataIdleFrames = 0;

    if (_currentCartdataKey.length() == 0) {
        return;
    }

    auto serialized = getSerializedCartData();
    _cartdataCache[_currentCartdataKey] = serialized;
    _host->saveCartData(_currentCartdataKey, serialized);
}

bool Vm::vm_cartdata(string key) {
    //match pico 8 errors
    if (key.length() == 0 || key.length() > 64) {
        QueueCartChange(DefaultCartName);
        _cartLoadError = "cart data id too long";
        return false;
    }
    //todo: validate chars

    // If we have a current key, save its data before switching
    saveCurrentCartData();

    // Check if this key is already in our list
    bool keyExists = false;
    for (int i = 0; i < _cartdataKeyCount; i++) {
        if (_cartdataKeys[i] == key) {
            keyExists = true;
            break;
        }
    }

    // If it's a new key, add it to our list (up to 4 keys max)
    if (!keyExists) {
        if (_cartdataKeyCount >= 4) {
            QueueCartChange(DefaultCartName);
            _cartLoadError = "too many cart data keys (max 4)";
            return false;
        }
        _cartdataKeys[_cartdataKeyCount] = key;
        _cartdataKeyCount++;
    }

    // Only clear memory if we're switching to a different key
    if (_currentCartdataKey != key) {
        // Clear the cart data memory (0x5e00-0x5eff)
        memset(&_memory->data[0x5e00], 0, 0x100);
    }

    // Set this as the current active key
    _currentCartdataKey = key;

    // Try to load data for this key: what this session already wrote wins over
    // the host's copy, which may be stale or may not exist at all
    auto cached = _cartdataCache.find(_currentCartdataKey);
    auto cartDataStr = cached != _cartdataCache.end()
        ? cached->second
        : _host->getCartDataFileContents(_currentCartdataKey);

    //todo: validate hex format
    if (cartDataStr.length() > 0) {
        deserializeCartDataToMemory(cartDataStr);
        return true;
    } else {
        return false;
    }
}

fix32 Vm::vm_dget(uint8_t n) {
    if (n < 64) {
        return vm_peek4(0x5e00 + 4 * n);
    }

    return 0;
}

void Vm::vm_dset(uint8_t n, fix32 value){
    if (n < 64) {
        vm_poke4(0x5e00 + 4 * n, value);
        _cartdataDirty = true;
        _cartdataIdleFrames = 0;
    }
}

void Vm::vm_reload(int destaddr, int sourceaddr, int len, Cart* cart){
    if (len <= 0) {
        return;
    }
#if defined(__N64__) && (defined(FAKE08_GFX_RSP_CMDS) || \
                        defined(FAKE08_GFX_CMD_CENSUS) || \
                        defined(FAKE08_GFX_CPU_CMDS))
    n64GraphicsMemoryWrite(_graphics, destaddr, len);
#endif
    memcpy(&_memory->data[destaddr], &cart->CartRom.data[sourceaddr], len);
    _audio->notifyMemoryWrite(destaddr, len);
}

void Vm::clearReloadCache(){
    for (int i = 0; i < kReloadCacheSlots; i++) {
        _reloadCache[i].key.clear();
        _reloadCache[i].used = 0;
    }
    _reloadCacheClock = 0;
}

// The rom of the cart named, parsed at most once however many times a
// running cart reloads from it. Returns nullptr if it cannot be loaded.
const CartRomData* Vm::reloadSource(const string& filename){
    for (int i = 0; i < kReloadCacheSlots; i++) {
        if (_reloadCache[i].used > 0 && _reloadCache[i].key == filename) {
            _reloadCache[i].used = ++_reloadCacheClock;
            return &_reloadCache[i].rom;
        }
    }

    //miss: parse it, but without its Lua -- reload never reads that
    Cart* cart = new Cart(filename, _host->getCartDirectory(), true);
    if (cart->LoadError.length() > 0) {
        //Say so. A reload that finds nothing leaves the destination as it
        //was, so the only symptom is data that never arrives -- a level's
        //graphics silently missing -- with nothing in the log to chase.
        Logger_Write("reload from '%s' failed: %s\n",
            filename.c_str(), cart->LoadError.c_str());
        delete cart;
        return nullptr;
    }

    //evict the least recently used slot; empty slots have used == 0
    int slot = 0;
    for (int i = 1; i < kReloadCacheSlots; i++) {
        if (_reloadCache[i].used < _reloadCache[slot].used) {
            slot = i;
        }
    }
    memcpy(&_reloadCache[slot].rom, &cart->CartRom, sizeof(CartRomData));
    _reloadCache[slot].key = filename;
    _reloadCache[slot].used = ++_reloadCacheClock;
    delete cart;

    return &_reloadCache[slot].rom;
}

void Vm::vm_reload(int destaddr, int sourceaddr, int len, string filename){
    if (len <= 0) {
        return;
    }
    if (destaddr < 0 || destaddr > (int)sizeof(PicoRam)) {
        //invalid dest address
        return;
    }
    if (sourceaddr < 0 || sourceaddr > (int)sizeof(CartRomData)) {
        //invalid source address
        return;
    }
    if (len < 0 || destaddr + len > (int)sizeof(PicoRam)) {
        //invalid length address
        return;
    }
    if (sourceaddr + len > (int)sizeof(CartRomData)) {
        //the cart rom ends at 0x4300, and nothing said so until now: the
        //read ran on into whatever followed CartRom in memory
        len = (int)sizeof(CartRomData) - sourceaddr;
        if (len <= 0) {
            return;
        }
    }

    if (filename.length() > 0) {
        const CartRomData* rom = reloadSource(filename);
        if (rom == nullptr) {
            //error, can't load cart
            //todo: see what kind of error pico 8 throws, emulate
            return;
        }
#if defined(__N64__) && (defined(FAKE08_GFX_RSP_CMDS) || \
                        defined(FAKE08_GFX_CMD_CENSUS) || \
                        defined(FAKE08_GFX_CPU_CMDS))
        n64GraphicsMemoryWrite(_graphics, destaddr, len);
#endif
        memcpy(&_memory->data[destaddr], &rom->data[sourceaddr], len);
        _audio->notifyMemoryWrite(destaddr, len);
        return;
    }

    vm_reload(destaddr, sourceaddr, len, _loadedCart);
}

void Vm::vm_memset(int destaddr, uint8_t val, int len){
    if (len <= 0) {
        return;
    }
    if (destaddr < 0 || destaddr + len > (int)sizeof(PicoRam)) {
        return;
    }

#if defined(__N64__) && (defined(FAKE08_GFX_RSP_CMDS) || \
                        defined(FAKE08_GFX_CMD_CENSUS) || \
                        defined(FAKE08_GFX_CPU_CMDS))
    n64GraphicsMemoryWrite(_graphics, destaddr, len);
#endif
    memset(&_memory->data[destaddr], val, len);
    _audio->notifyMemoryWrite(destaddr, len);

}
void Vm::vm_memcpy(int destaddr, int sourceaddr, int len){
    if (len <= 0) {
        return;
    }
    if (sourceaddr < 0 || sourceaddr + len > (int)sizeof(PicoRam)) {
        return;
    }
    if (destaddr < 0 || destaddr + len > (int)sizeof(PicoRam)) {
        return;
    }

#if defined(__N64__) && (defined(FAKE08_GFX_RSP_CMDS) || \
                        defined(FAKE08_GFX_CMD_CENSUS) || \
                        defined(FAKE08_GFX_CPU_CMDS))
    n64GraphicsMemoryRead(_graphics, sourceaddr, len);
    n64GraphicsMemoryWrite(_graphics, destaddr, len);
#endif
    memcpy(&_memory->data[destaddr], &_memory->data[sourceaddr], len);
    _audio->notifyMemoryWrite(destaddr, len);
}

//The two rng words are also RAM at 0x5f44 and 0x5f48, and carts peek4/poke4
//them to snapshot or force the sequence. Which word lives at which address is
//therefore observable, and ours were the wrong way round: the stream matched
//real PICO-8 exactly, but a cart reading 0x5f44 got the word PICO-8 keeps at
//0x5f48. Named by address here, and pinned by the oracle test in vmtests.cpp.
//(Step through locals rather than a pointer -- picoLE stores bytes.)
void Vm::update_prng()
{
    uint32_t at5f44 = _memory->hwState.rngState[0];
    uint32_t at5f48 = _memory->hwState.rngState[1];
    at5f44 = at5f48 + ((at5f44 >> 16) | (at5f44 << 16));
    at5f48 += at5f44;
    _memory->hwState.rngState[0] = at5f44;
    _memory->hwState.rngState[1] = at5f48;
}

fix32 Vm::api_rnd()
{
    return api_rnd((fix32)1);
}

fix32 Vm::api_rnd(fix32 in_range)
{
    update_prng();
    uint32_t b = _memory->hwState.rngState[0];
    uint32_t range = in_range.bits();
    return fix32::frombits(range > 0 ? b % range : 0);
}

void Vm::api_srand(fix32 seed)
{
    uint32_t seedBits = seed ? seed.bits() : 0xdeadbeef;
    _memory->hwState.rngState[1] = seedBits;
    _memory->hwState.rngState[0] = seedBits ^ 0xbead29ba;
    for (int i = 0; i < 32; ++i) {
        update_prng();
    }
}

void Vm::update_buttons(bool consumeFrameInput) {
    //get button states from hardware
    auto inputState = _host->scanInput();

    // Hosts whose scan reports edge-triggered presses (a press shows up in
    // exactly one scan) interact badly with the glue scanning more than once
    // per cart frame: an edge surfacing in the post-_draw scan was
    // overwritten before the cart's _update ever read it, eating ~half of
    // all real taps. Accumulate edges here and hand the batch to Input only
    // on the scan the glue marks as the one _update consumes.
    _pendingKDown |= inputState.KDown;
    _pendingKDown2 |= inputState.KDown2;

    // If we just resumed from pause menu, clear input so the button press
    // that closed the menu doesn't get passed to the cart.
    // Keep clearing until the user releases all buttons.
    if (_clearInputOnResume) {
        // Check if action buttons (4=O, 5=X) are still held
        if ((inputState.KHeld & 0x30) == 0) {
            _clearInputOnResume = false;
        }
        _pendingKDown = 0;
        _pendingKDown2 = 0;
        _input->SetState(0, 0);
        _input->SetPlayer2(0, 0);
        _input->SetMouse(0, 0, 0);
        _input->SetKeyboard(false, "");
        return;
    }

    if (!consumeFrameInput) {
        // mid-frame scan: keep held state fresh (the pause-resume release
        // check above reads it) but leave presses buffered, and don't let
        // Input's per-game-frame btnp repeat counters advance
        _input->SetHeld(inputState.KHeld);
        return;
    }

    _input->SetState(_pendingKDown, inputState.KHeld);
    _input->SetPlayer2(_pendingKDown2, inputState.KHeld2);
    _pendingKDown = 0;
    _pendingKDown2 = 0;
    if (_memory->drawState.devkitMode) {
        _input->SetMouse(inputState.mouseX, inputState.mouseY, inputState.mouseBtnState);
        _input->SetKeyboard(inputState.KBdown,inputState.KBkey);
    }
    else {
        _input->SetMouse(0, 0, 0);
        _input->SetKeyboard(false,"");
    }

    // Check for pause button (bit 6 / 0x40)
    if (_input->btnp(6)) {
        togglePauseMenu();
    }
}

// void Vm::vm_flip() {
//     if (!_host->shouldRunMainLoop()){
//         abortLua = true;
//         if (abortLua){
//             longjmp(place, 1);
//         }
//     }

//     if (!_host->shouldQuit() && !_cartChangeQueued) {
//         update_buttons();

//         _picoFrameCount++;

//         //todo: pause menu here, but for now just load bios
//         if (_input->btnp(6)) {
//             //QueueCartChange(BiosCartName);
//             togglePauseMenu();

//             //shouldn't get here
//             return;
//         }

//         _host->changeStretch();

//         _host->setTargetFps(_targetFps);

//         uint8_t* picoFb = GetPicoInteralFb();
//         uint8_t* screenPaletteMap = GetScreenPaletteMap();

//         if (_pauseMenu){
//             //pause menu probably needs refactor out of lua. For now this is better than just quitting
//             lua_getglobal(_luaState, "__f08_menu_update");
//             lua_call(_luaState, 0, 0);
//             lua_pop(_luaState, 0);

//             lua_getglobal(_luaState, "__f08_menu_draw");
//             lua_call(_luaState, 0, 0);
//             lua_pop(_luaState, 0);
//         }

//         _host->drawFrame(picoFb, screenPaletteMap, _memory->drawState.drawMode);

//         //is this better at the end of the loop?
//         _host->waitForTargetFps();
//     }
// }

void Vm::vm_run() {
    // main.cpp calls this unconditionally after the boot load, and Step's
    // cart-change block is the only caller that checks first. A load that
    // failed leaves no cart, and the lua_pushstring below would then read
    // through a null pointer -- a segfault on desktop, a TLB exception on
    // N64, at boot, on nothing worse than a corrupt cart image.
    if (_loadedCart == nullptr) {
        Logger_Write("vm_run: no cart loaded, nothing to run\n");
        return;
    }

    //should combine this with other memory reset code
#if defined(FAKE08_GFX_CPU_CMDS)
    _graphics->discardCpuCommands();
#endif
    _memory->Reset();

    //seed rng
    api_srand(vmInitialRandomSeed());

    //set graphics state
    _graphics->color();
    _graphics->clip();
    _graphics->pal();

    _audio->resetAudioState();

    // Clear any pending input so button presses from pause menu don't
    // get seen by the cart's _init() function. The flag stays set so the
    // first _update_buttons() call will also return cleared input.
    if (_clearInputOnResume) {
        _input->SetState(0, 0);
    }

    lua_getglobal(_luaState, "__z8_run_cart");
    lua_pushstring(_luaState, _loadedCart->LuaString.c_str());
    int status = lua_pcall(_luaState, 1, 0, 0);
    if (status != LUA_OK)
    {
        char const *message = lua_tostring(_luaState, -1);
        Logger_Write("error in vm_run: %s\n", message);
        _cartLoadError = "Error loading cart: " + std::string(message);
        lua_pop(_luaState, 1);
        // Return to menu on error
        QueueCartChange(DefaultCartName);
    }

}

void Vm::vm_extcmd(std::string cmd){
    //screenshots and recording not supported
    if (cmd == "reset"){
        QueueCartChange(CurrentCartFilename());
    }
    else if (cmd == "pause") {
        togglePauseMenu();
    }
    else if (cmd == "shutdown") {
        QueueCartChange(DefaultCartName);
    }
    else if (cmd == "breadcrumb") {
        // jump back to the cart that load()ed us -- snekburd's installer
        // cart returns to the hub this way after filling upper memory
        if (_prevCartKey.length() > 0) {
            QueueCartChange(_prevCartKey);
        }
    }
}

bool Vm::vm_load(std::string filename, std::string breadcrumb, std::string param){
    Logger_Write("vm_load: loading %s\n", filename.c_str());
    
    _cartBreadcrumb = breadcrumb;
    if (param.length() > 0) {
        _cartParam = param;
    }

    saveCurrentCartData();

    _prevCartKey = CurrentCartFilename();

    // Tells CloseCart that the cart it is closing is the one still executing
    // below us, so there is nothing it can hand back. Nothing between here
    // and the reset raises: LoadCart only reaches Lua through luaL_dostring,
    // which is protected.
    _loadCalledFromRunningCart = true;
    bool success = LoadCart(filename);
    _loadCalledFromRunningCart = false;

    // Only run if cart loaded successfully
    if (success) {
        vm_run();
        return true;
    } else {
        return false;
    }
}

void Vm::vm_reset(){
    memset(&_memory->data[0x5f00], 0, 0x7f);

    _memory->hwState.colorBitmask = 0xff;
    _memory->hwState.spriteSheetMemMapping = 0x00;
    _memory->hwState.screenDataMemMapping = 0x60;
    _memory->hwState.mapMemMapping = 0x20;
    _memory->hwState.widthOfTheMap = 128;

    _graphics->color();
    _graphics->clip();
    _graphics->pal();
}

void Vm::setTargetFps(int targetFps){
    //currently handled by lua loop?
    //_targetFps = targetFps;
}

int Vm::getFps(){
    //TODO: return actual fps (as fix32?)
    return _targetFps;
}

int Vm::getTargetFps(){
    return _targetFps;
}

int Vm::getYear(){
    std::time_t t = std::time(0);
    std::tm* now = std::localtime(&t);

    return now->tm_year + 1900;
}

int Vm::getMonth(){
    std::time_t t = std::time(0);
    std::tm* now = std::localtime(&t);

    return now->tm_mon + 1;
}

int Vm::getDay(){
    std::time_t t = std::time(0);
    std::tm* now = std::localtime(&t);

    return now->tm_mday;
}

int Vm::getHour(){
    std::time_t t = std::time(0);
    std::tm* now = std::localtime(&t);

    return now->tm_hour;
}

int Vm::getMinute(){
    std::time_t t = std::time(0);
    std::tm* now = std::localtime(&t);

    return now->tm_min;
}

int Vm::getSecond(){
    std::time_t t = std::time(0);
    std::tm* now = std::localtime(&t);

    return now->tm_sec;
}

std::string Vm::getCartBreadcrumb() {
    return _cartBreadcrumb;
}

std::string Vm::getCartParam() {
    return _cartParam;
}


//settings 
int Vm::getSetting(std::string sname) {
    
    return _host->getSetting(sname);
    
}

void Vm::setSetting(std::string sname, int sval) {
    
    _host->setSetting(sname,sval);
    
}


void Vm::installPackins() {
    #if LOAD_PACK_INS
    _host->setSetting("packinloaded",0);
    _host->unpackCarts();
    #endif
}




void Vm::loadLabel(std::string filename, bool mini, int minioffset) {
    
    auto cartDir = _host->getCartDirectory();
    Cart *labelcart = new Cart(filename, cartDir);
    std::string labelstr = labelcart->LabelString;
    if(labelstr.length() == 0){
        labelstr = NoLabelString;
    }
    if (mini) {
        copy_mini_label_to_sprite_memory(_memory->spriteSheetData, labelstr, minioffset);
    } else {
        copy_string_to_sprite_memory(_memory->spriteSheetData, labelstr);
    }
    delete labelcart;
    
}

std::string Vm::getLuaLine(string filename, int linenumber) {
    
    auto cartDir = _host->getCartDirectory();
    Cart *luacart = new Cart(filename, cartDir);
    std::string luastr = luacart->LuaString;
    
    std::string line;
    std::istringstream luastream(luastr);
    
    while (linenumber-- >= 0){
        std::getline(luastream,line);
    }
    
    delete luacart;
    
    return line;
    
}


size_t Vm::serializeLuaState(char* dest) {
    lua_getglobal(_luaState, "eris");
	lua_getfield(_luaState, -1, "persist_all");

	if (lua_pcall(_luaState, 0, 1, 0) != 0) {
		std::string e = lua_tostring(_luaState, -1);
		lua_pop(_luaState, 1);
		return 0;
	}

	size_t len;
	const char* result = lua_tolstring(_luaState, -1, &len);
    memcpy(dest, result, len);
	lua_pop(_luaState, 2);

    return len;
}

void Vm::deserializeLuaState(const char* src, size_t len) {
    lua_getglobal(_luaState, "eris");
	lua_getfield(_luaState, -1, "restore_all");
	lua_pushlstring(_luaState, src, len);

	if (lua_pcall(_luaState, 1, 0, 0) != 0) {
		std::string e = lua_tostring(_luaState, -1);
		lua_pop(_luaState, 1);
		return;
	}
	lua_pop(_luaState, 1);
}
