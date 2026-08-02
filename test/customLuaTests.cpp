#include "doctest.h"
#include "doctest.h"
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

#include <string>

TEST_CASE("shortprint (?)") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    //define a fake print function - returns the args (note this is different
    //from Pico-8 which returns the new x value)
    luaL_dostring(L, "function print(...) return ... end");

    SUBCASE("shortprint as assignment") {
        const char* code = 
        "local a= ?'test'\n"
        "return a";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TSTRING);
            CHECK_EQ(std::string(lua_tostring(L, -1)), "test");
        }
    }

    SUBCASE("shortprint as return") {
        const char* code = "return ?'ret'";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
             CHECK_EQ(lua_type(L, -1), LUA_TSTRING);
             CHECK_EQ(std::string(lua_tostring(L, -1)), "ret");
        }
    }

    SUBCASE("shortprint nested") {
        const char* code = 
        "local a = ?('nested')\n"
        "return a";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(std::string(lua_tostring(L, -1)), "nested");
        }
    }

    lua_close(L);
}

//IF (NOT B) I=1 J=2
TEST_CASE("IF and WHILE shorthand") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    SUBCASE("short if") {
        const char* code = 
        "b=false\n"
        "if (not b) i=1 j=2\n"
        "return j\n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TNUMBER);
            CHECK_EQ(lua_tointeger(L, -1), 2);
        }
    }

    SUBCASE("short while") {
        const char* code = 
        "x=5\n"
        "y=4\n"
        "while (x<7) x=x+1 y=y*2\n"
        "return y\n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TNUMBER);
            CHECK_EQ(lua_tointeger(L, -1), 16);
        }
    }

    lua_close(L);
}

//"+=", "-=", "*=", "/=", "%=", "^=", "\\=", "&=", "|=",
//    "^^=", "<<=", ">>=", ">>>=", "<<>=", ">><=", "..=",
TEST_CASE("Assignment operators") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    SUBCASE("addition assignment (+=)") {
        const char* code = 
        "x=6\n"
        "x+=10\n"
        "return x\n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TNUMBER);
            CHECK_EQ(lua_tointeger(L, -1), 16);
        }
    }
    SUBCASE("subtraction assignment (-=)") {
        const char* code = 
        "x=6\n"
        "x-=3\n"
        "return x\n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TNUMBER);
            CHECK_EQ(lua_tointeger(L, -1), 3);
        }
    }
    SUBCASE("multiplication assignment (*=)") {
        const char* code = 
        "x=6\n"
        "x*=7\n"
        "return x\n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TNUMBER);
            CHECK_EQ(lua_tointeger(L, -1), 42);
        }
    }
    SUBCASE("division assignment (*=)") {
        const char* code = 
        "x=6\n"
        "x/=3\n"
        "return x\n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TNUMBER);
            CHECK_EQ(lua_tointeger(L, -1), 2);
        }
    }
    SUBCASE("mod assignment (%=)") {
        const char* code = 
        "x=6\n"
        "x%=5\n"
        "return x\n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TNUMBER);
            CHECK_EQ(lua_tointeger(L, -1), 1);
        }
    }
    SUBCASE("pow assignment (^=)") {
        const char* code = 
        "x=6\n"
        "x^=3\n"
        "return x\n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TNUMBER);
            CHECK_EQ(lua_tointeger(L, -1), 216);
        }
    }
    SUBCASE("int division assignment (\\=)") {
        const char* code = 
        "x=33\n"
        "x\\=8\n"
        "return x\n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TNUMBER);
            CHECK_EQ(lua_tointeger(L, -1), 4);
        }
    }
    SUBCASE("bitwise and assignment (&=)") {
        const char* code = 
        "x=10\n"
        "x&=3\n"
        "return x\n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TNUMBER);
            CHECK_EQ(lua_tointeger(L, -1), 2);
        }
    }
    SUBCASE("bitwise or assignment (|=)") {
        const char* code = 
        "x=10\n"
        "x|=3\n"
        "return x\n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TNUMBER);
            CHECK_EQ(lua_tointeger(L, -1), 11);
        }
    }
    SUBCASE("bitwise xor assignment (^^=)") {
        const char* code = 
        "x=3\n"
        "x^^=5\n"
        "return x\n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TNUMBER);
            CHECK_EQ(lua_tointeger(L, -1), 6);
        }
    }
    SUBCASE("bitwise shift left assignment (<<=)") {
        const char* code = 
        "x=5\n"
        "x<<=2\n"
        "return x\n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TNUMBER);
            CHECK_EQ(lua_tointeger(L, -1), 20);
        }
    }
    SUBCASE("bitwise shift right assignment (>>=)") {
        const char* code = 
        "x=210\n"
        "x>>=2\n"
        "return x\n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TNUMBER);
            CHECK_EQ(lua_tointeger(L, -1), 52);
        }
    }
    SUBCASE("logical shift right assignment (>>>=)") {
        const char* code = 
        "x=12\n"
        "x>>>=2\n"
        "return x\n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TNUMBER);
            CHECK_EQ(lua_tointeger(L, -1), 3);
        }
    }
    SUBCASE("rotate left assignment (<<>=)") {
        const char* code = 
        "x=11\n"
        "x<<>=3\n"
        "return x\n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TNUMBER);
            CHECK_EQ(lua_tointeger(L, -1), 88);
        }
    }
    SUBCASE("rotate right assignment (>><=)") {
        const char* code = 
        "x=480\n"
        "x>><=3\n"
        "return x\n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TNUMBER);
            CHECK_EQ(lua_tointeger(L, -1), 60);
        }
    }
    SUBCASE("concat assignment operator (..=)") {
        const char* code = 
        "x='hello'\n"
        "x..='world'\n"
        "return x\n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TSTRING);
            CHECK_EQ(std::string(lua_tostring(L, -1)), "helloworld");
        }
    }

    
    lua_close(L);
}

TEST_CASE("Alternative xor operator") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    SUBCASE("alt xor (~)") {
        const char* code = 
        "return 10~2";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TNUMBER);
            CHECK_EQ(lua_tointeger(L, -1), 8);
        }
    }

    lua_close(L);
}

TEST_CASE("Alternative not equal (!=)") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    SUBCASE("alt not equal (!=)") {
        const char* code = 
        "return 10!=2";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_type(L, -1), LUA_TBOOLEAN);
            CHECK_EQ(lua_toboolean(L, -1), true);
        }
    }

    lua_close(L);
}
TEST_CASE("Nested Shorthand IF logic") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    SUBCASE("shorthand if with shortprint swallowing next line") {
        const char* code = 
        "res=0 c=2\n"
        "if c==1 then\n"
        "  if (1==1) ? 'test'\n"
        "elseif c==2 then\n"
        "  res=2\n"
        "end\n"
        "return res";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            // Prior to a bug fix in lparser.c, the 'elseif' is swallowed by the inner 'if',
            // resulting in res remaining 0.
            CHECK_EQ(lua_tointeger(L, -1), 2);
        }
    }

    SUBCASE("shorthand if with else on same line") {
        const char* code = 
        "if (1==0) return 1 else return 2";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_tointeger(L, -1), 2);
        }
    }

    SUBCASE("shorthand if nested with outer else if (same line recursion)") {
        const char* code = 
        "res=0 if(1==0) res=1 else if(1==1) res=2\n"
        "return res";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_tointeger(L, -1), 2);
        }
    }

    lua_close(L);
}

TEST_CASE("Shorthand IF braces logic") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    SUBCASE("shorthand if with braces") {
        const char* code = 
        "x=0 if (1==1) x=1\n"
        "return x";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_tointeger(L, -1), 1);
        }
    }

    SUBCASE("shorthand if without braces") {
        const char* code = 
        "x=0 if 1==1 x=1\n"
        "return x";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(lua_tointeger(L, -1), 1);
        }
    }

    lua_close(L);
}

// Regression test for the numeric-for wrap-around guard in lvm.c's OP_FORLOOP.
//
// fix32 saturates at 32767.99998, so a loop whose counter steps past the top
// of the range wraps to -32768 and would otherwise run forever. lvm.c guards
// against this by checking whether the incremented index moved *backwards*.
// That check is only meaningful if the overflow it observes is well-defined,
// which is why fix32's arithmetic is written in the unsigned domain -- on
// int32_t it was undefined behaviour, and the compiler was free to conclude
// that i+step > i always and delete the guard. That is exactly what used to
// happen, and the workaround was to build the whole interpreter at -O0.
//
// Both loops are bounded by an explicit break so that a regression fails the
// assertion instead of hanging the test run.
TEST_CASE("numeric for loop terminates when the counter wraps") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    SUBCASE("ascending past fix32's maximum") {
        const char* code =
        "local n = 0\n"
        "for i = 32760, 32767 do\n"
        "  n = n + 1\n"
        "  if n > 100 then break end\n"
        "end\n"
        "return n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ((int)lua_tonumber(L, -1), 8);
        }
    }

    SUBCASE("descending past fix32's minimum") {
        const char* code =
        "local n = 0\n"
        "for i = -32760, -32767, -1 do\n"
        "  n = n + 1\n"
        "  if n > 100 then break end\n"
        "end\n"
        "return n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ((int)lua_tonumber(L, -1), 8);
        }
    }

    lua_close(L);
}

//Lua error propagation. This was previously untested, which mattered because
//ldo.c implements it two entirely different ways depending on build flags:
//C++ `throw`/`catch` by default when compiled as C++ (what this port does), or
//setjmp/longjmp under LUA_USE_LONGJMP. The N64 build takes the longjmp path so
//it can compile with -fno-exceptions, and nothing else in the suite raises a
//Lua error, so a broken unwind there would have shown up only as a cart
//crashing on hardware. Run the suite both ways to check the switch:
//    make && ./testrunner.a
//    make clean && make DEFINES=-DLUA_USE_LONGJMP && ./testrunner.a
TEST_CASE("lua errors unwind and the state stays usable") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    SUBCASE("pcall catches error() and returns the message") {
        const char* code =
        "local ok, err = pcall(function() error('boom') end)\n"
        "return tostring(ok) .. '|' .. tostring(err)";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            //the message carries a chunk:line prefix, so match on the tail
            std::string got = lua_tostring(L, -1);
            CHECK(got.rfind("false|", 0) == 0);
            CHECK(got.find("boom") != std::string::npos);
        }
    }

    SUBCASE("pcall catches a runtime error, not just an explicit error()") {
        const char* code =
        "local ok = pcall(function() local x = nil return x.y end)\n"
        "return tostring(ok)";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(std::string(lua_tostring(L, -1)), "false");
        }
    }

    SUBCASE("error unwinds through several frames") {
        const char* code =
        "local function c() error('deep') end\n"
        "local function b() c() end\n"
        "local function a() b() end\n"
        "local ok, err = pcall(a)\n"
        "return tostring(ok) .. '|' .. tostring(err)";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            std::string got = lua_tostring(L, -1);
            CHECK(got.rfind("false|", 0) == 0);
            CHECK(got.find("deep") != std::string::npos);
        }
    }

    SUBCASE("nested pcall: inner catches, outer sees success") {
        const char* code =
        "local ok = pcall(function()\n"
        "  local inner = pcall(function() error('inner') end)\n"
        "  if inner then error('inner should have failed') end\n"
        "end)\n"
        "return tostring(ok)";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(std::string(lua_tostring(L, -1)), "true");
        }
    }

    SUBCASE("a non-string error value survives the unwind") {
        const char* code =
        "local ok, err = pcall(function() error({code = 42}) end)\n"
        "return tostring(ok) .. '|' .. tostring(type(err)) .. '|' .. tostring(err.code)";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ(std::string(lua_tostring(L, -1)), "false|table|42");
        }
    }

    SUBCASE("an error raised inside a C function is catchable") {
        //luaL_error is the path every PICO-8 API function uses to reject bad
        //arguments, and it longjmps out of C rather than out of Lua.
        lua_pushcfunction(L, [](lua_State *l) -> int {
            return luaL_error(l, "from-c");
        });
        lua_setglobal(L, "boomc");

        const char* code =
        "local ok, err = pcall(boomc)\n"
        "return tostring(ok) .. '|' .. tostring(err)";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            std::string got = lua_tostring(L, -1);
            CHECK(got.rfind("false|", 0) == 0);
            CHECK(got.find("from-c") != std::string::npos);
        }
    }

    SUBCASE("the state still works after an uncaught error") {
        //luaL_dostring's own pcall is what the VM's main loop relies on to
        //survive a cart erroring in _update, so the state has to be reusable.
        int failed = luaL_dostring(L, "error('uncaught')");
        CHECK(failed != LUA_OK);
        lua_pop(L, 1);

        int result = luaL_dostring(L, "return 1 + 1");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ((int)lua_tonumber(L, -1), 2);
        }
    }

    SUBCASE("many caught errors in a row do not exhaust the stack") {
        //a longjmp that failed to restore the C stack would drift here rather
        //than fail on the first iteration
        const char* code =
        "local n = 0\n"
        "for i = 1, 500 do\n"
        "  local ok = pcall(function() error('x' .. i) end)\n"
        "  if not ok then n = n + 1 end\n"
        "end\n"
        "return n";
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        if (result == LUA_OK) {
            CHECK_EQ((int)lua_tonumber(L, -1), 500);
        }
    }

    lua_close(L);
}


// lvm.c's fastgetstr shortcuts OP_GETTABUP/OP_GETTABLE/OP_SELF past
// luaV_gettable when the table holds the short-string key being read. Every
// case it declines to handle has to keep reaching the general path, and the
// declines are what is worth pinning: a fast path that wrongly *answers* a
// lookup returns a plausible wrong value rather than crashing.
TEST_CASE("table reads keep their semantics on the fast path") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    auto eval = [&](const char* code) {
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        return result;
    };

    SUBCASE("a present key wins over __index, which is never consulted") {
        eval("t = setmetatable({hit = 'raw'}, {__index = function() return 'meta' end})\n"
             "return t.hit");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "raw");
    }

    SUBCASE("an absent key still reaches an __index function") {
        eval("t = setmetatable({}, {__index = function(_, k) return 'meta:' .. k end})\n"
             "return t.miss");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "meta:miss");
    }

    SUBCASE("an absent key still reaches an __index table") {
        eval("t = setmetatable({}, {__index = {inherited = 42}})\n"
             "return t.inherited");
        CHECK_EQ((int) lua_tonumber(L, -1), 42);
    }

    SUBCASE("a key holding nil is absent, so __index still runs") {
        // Distinct from "never set": the slot exists but reads as nil, and
        // fastgetstr must treat that as a miss exactly as luaH_get does.
        eval("t = setmetatable({}, {__index = function() return 'meta' end})\n"
             "t.k = 'v' t.k = nil\n"
             "return t.k");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "meta");
    }

    SUBCASE("long string keys are not short strings and still work") {
        // LUAI_MAXSHORTLEN is 40; past that a string is LUA_TLNGSTR and is not
        // interned, so ttisshrstring fails and the fast path must decline.
        eval("local k = string.rep('x', 64)\n"
             "local t = {}\n"
             "t[k] = 'long'\n"
             "return t[k]");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "long");
    }

    SUBCASE("numeric keys still work") {
        eval("local t = {10, 20, 30}\n"
             "return t[2] + t[3]");
        CHECK_EQ((int) lua_tonumber(L, -1), 50);
    }

    SUBCASE("string indexing still works") {
        // z8lua extension: luaV_gettable handles s[i] on a string before it
        // ever looks at tables, so fastgetstr's ttistable guard is what keeps
        // this reachable.
        eval("local s = 'abc'\n"
             "return s[2]");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "b");
    }

    SUBCASE("globals read through OP_GETTABUP, present and absent") {
        eval("gpresent = 'here'\n"
             "return gpresent");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "here");

        eval("return gabsent");
        CHECK(lua_isnil(L, -1));

        eval("setmetatable(_G, {__index = function(_, k) return 'g:' .. k end})\n"
             "return gstillabsent");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "g:gstillabsent");
        eval("setmetatable(_G, nil) return 1");
    }

    SUBCASE("method lookup via OP_SELF, present and inherited") {
        eval("local base = {greet = function(self) return 'base' end}\n"
             "local obj = setmetatable({}, {__index = base})\n"
             "local own = {greet = function(self) return 'own' end}\n"
             "return obj:greet() .. ',' .. own:greet()");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "base,own");
    }

    lua_close(L);
}


// Each of these reads a key, changes it by a *different* route, and reads
// again. They pass on stock z8lua, and exist to catch the one optimisation
// that keeps looking attractive here: memoising t[k] to skip the hash probe.
// Any such cache has to be invalidated from every site that writes a table
// value, and the failure mode of missing one is silent -- the first value
// comes back twice, with no crash and no assertion. That is what these pin.
//
// (One was built and measured: see the FAKE-08 performance notes. It cost
// 6-14% of Step rather than saving any, because the node lines it avoided
// were already resident. The tests are worth keeping even though the cache
// is not, since the next attempt will start from the same premise.)
TEST_CASE("table reads see writes made by every route") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    auto eval = [&](const char* code) {
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        return result;
    };

    SUBCASE("reassigning a global is visible (OP_GETTABUP, luaV_settable)") {
        eval("function f() return 1 end\n"
             "local a = f()\n"
             "function f() return 2 end\n"
             "return a .. ',' .. f()");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "1,2");
    }

    SUBCASE("overwriting a field in place is visible (luaV_settable)") {
        eval("local t = {x = 1}\n"
             "local a = t.x\n"
             "t.x = 2\n"
             "return a .. ',' .. t.x");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "1,2");
    }

    SUBCASE("clearing a cached field yields nil, then reaches __index") {
        eval("local base = {x = 'base'}\n"
             "local t = setmetatable({x = 'own'}, {__index = base})\n"
             "local a = t.x\n"
             "t.x = nil\n"
             "return a .. ',' .. t.x");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "own,base");
    }

    SUBCASE("rawset is visible (luaH_set)") {
        eval("local t = {x = 1}\n"
             "local a = t.x\n"
             "rawset(t, 'x', 2)\n"
             "return a .. ',' .. t.x");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "1,2");
    }

    SUBCASE("a rehash relocates nodes without stranding a cached read") {
        // Inserting past the free positions runs luaH_newkey's Brent variation
        // and then rehash(), both of which move existing nodes.
        eval("local t = {a = 1}\n"
             "local before = t.a\n"
             "for i = 1, 200 do t['k' .. i] = i end\n"
             "local during = t.a\n"
             "t.a = 99\n"
             "return before .. ',' .. during .. ',' .. t.a");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "1,1,99");
    }

    SUBCASE("the same key on different tables does not alias") {
        eval("local a = {x = 'a'}\n"
             "local b = {x = 'b'}\n"
             "return a.x .. b.x .. a.x .. b.x");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "abab");
    }

    SUBCASE("reassigning a method is visible (OP_SELF)") {
        eval("local o = {}\n"
             "function o:m() return 1 end\n"
             "local a = o:m()\n"
             "function o:m() return 2 end\n"
             "return a .. ',' .. o:m()");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "1,2");
    }

    SUBCASE("an own method added later shadows the inherited one") {
        eval("local base = {}\n"
             "function base:m() return 'base' end\n"
             "local o = setmetatable({}, {__index = base})\n"
             "local a = o:m()\n"
             "o.m = function() return 'own' end\n"
             "return a .. ',' .. o:m()");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "base,own");
    }

    SUBCASE("a local _ENV routes globals through OP_GETTABLE and still updates") {
        eval("local function run()\n"
             "  local _ENV = {y = 1}\n"
             "  local a = y\n"
             "  y = 2\n"
             "  return a .. ',' .. y\n"
             "end\n"
             "return run()");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "1,2");
    }

    SUBCASE("more live (table, key) pairs than the cache holds") {
        // Far more than LUAI_STRCACHESIZE entries, read repeatedly, so entries
        // are evicted and refilled constantly. Checked per-read rather than by
        // summing: these are PICO-8 fix32 numbers, and a sum over 500 entries
        // would wrap 16.16 and hide a wrong value behind an expected one.
        eval("local ts = {}\n"
             "for i = 1, 500 do ts[i] = {v = i} end\n"
             "for pass = 1, 3 do\n"
             "  for i = 1, 500 do\n"
             "    if ts[i].v ~= i then return 'wrong at ' .. i end\n"
             "  end\n"
             "end\n"
             "return 'ok'");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "ok");
    }

    SUBCASE("a collected table does not resurrect through a stale entry") {
        eval("local keep = {x = 'keep'}\n"
             "for i = 1, 200 do local dead = {x = 'dead:' .. i} local _ = dead.x end\n"
             "collectgarbage('collect')\n"
             "for i = 1, 200 do local fresh = {x = 'fresh'} assert(fresh.x == 'fresh') end\n"
             "return keep.x");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "keep");
    }

    lua_close(L);
}


TEST_CASE("table length cache is invalidated by every integer write route") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    auto eval = [&](const char* code) {
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        return result;
    };

    SUBCASE("VM stores grow and shrink the boundary") {
        eval("local t={1,2} local a=#t t[3]=3 local b=#t t[3]=nil "
             "return a..','..b..','..#t");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "2,3,2");
    }

    SUBCASE("rawset invalidates an already cached boundary") {
        eval("local t={1,2} local a=#t rawset(t,3,3) local b=#t "
             "rawset(t,3,nil) return a..','..b..','..#t");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "2,3,2");
    }

    SUBCASE("table helpers invalidate through luaH_setint") {
        eval("local t={1,2} local a=#t table.insert(t,3) local b=#t "
             "table.remove(t,3) return a..','..b..','..#t");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "2,3,2");
    }

    SUBCASE("rehashing does not preserve a stale boundary") {
        eval("local t={1,2,3} local a=#t "
             "for i=1,200 do t[1000+i]=i end "
             "t[4]=4 return a..','..#t");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "3,4");
    }

    lua_close(L);
}


// Node packs its collision link as a *self-relative* offset (see the Node
// comment in lobject.h), which means copying a Node does not copy a valid
// link -- luaH_newkey has to rebase it after moving a colliding node into a
// free slot. Get that wrong and a chain loses or duplicates entries, which is
// invisible until a table happens to collide. So these deliberately build long
// chains and then churn them.
TEST_CASE("hash chains survive collision, deletion and rehash") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    auto eval = [&](const char* code) {
        int result = luaL_dostring(L, code);
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        return result;
    };

    SUBCASE("every key is still readable after growth forces rehashes") {
        eval("local t = {}\n"
             "for i = 1, 500 do t['k' .. i] = i end\n"
             "for i = 1, 500 do\n"
             "  if t['k' .. i] ~= i then return 'lost k' .. i end\n"
             "end\n"
             "return 'ok'");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "ok");
    }

    SUBCASE("deleting half the keys leaves the other half reachable") {
        // Deletion leaves dead keys in the chain; the survivors must still be
        // found by walking past them.
        eval("local t = {}\n"
             "for i = 1, 400 do t['k' .. i] = i end\n"
             "for i = 1, 400, 2 do t['k' .. i] = nil end\n"
             "for i = 1, 400 do\n"
             "  local want = (i % 2 == 0) and i or nil\n"
             "  if t['k' .. i] ~= want then return 'wrong at ' .. i end\n"
             "end\n"
             "return 'ok'");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "ok");
    }

    SUBCASE("re-adding deleted keys reuses dead slots correctly") {
        eval("local t = {}\n"
             "for i = 1, 300 do t['k' .. i] = i end\n"
             "for i = 1, 300 do t['k' .. i] = nil end\n"
             "for i = 1, 300 do t['k' .. i] = i * 2 end\n"
             "for i = 1, 300 do\n"
             "  if t['k' .. i] ~= i * 2 then return 'wrong at ' .. i end\n"
             "end\n"
             "return 'ok'");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "ok");
    }

    SUBCASE("pairs visits every entry exactly once") {
        // next() walks the node array by index and follows chains to resolve
        // the current key, so a broken link shows up as a short or looping
        // traversal.
        eval("local t = {}\n"
             "for i = 1, 300 do t['k' .. i] = i end\n"
             "local seen, count = {}, 0\n"
             "for k, v in pairs(t) do\n"
             "  if seen[k] then return 'duplicate ' .. k end\n"
             "  seen[k] = true\n"
             "  count = count + 1\n"
             "end\n"
             "if count ~= 300 then return 'saw ' .. count end\n"
             "return 'ok'");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "ok");
    }

    SUBCASE("keys of every type coexist in one table") {
        // Exercises each arm of mainposition, and the getnodekey path that
        // luaH_get uses for keys that are not short strings or numbers.
        eval("local kt, kf = {}, function() end\n"
             "local t = {}\n"
             "t['s'] = 'str'  t[42] = 'num'  t[true] = 'bool'\n"
             "t[kt] = 'table'  t[kf] = 'func'  t[1.5] = 'frac'\n"
             "for i = 1, 200 do t['pad' .. i] = i end\n"
             "return t['s'] .. t[42] .. t[true] .. t[kt] .. t[kf] .. t[1.5]");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "strnumbooltablefuncfrac");
    }

    SUBCASE("collected weak values clear without breaking the chain") {
        eval("local t = setmetatable({}, {__mode = 'v'})\n"
             "for i = 1, 200 do t['k' .. i] = {i} end\n"
             "local keep = t.k7\n"
             "collectgarbage('collect')\n"
             "collectgarbage('collect')\n"
             "if t.k7 ~= keep then return 'kept entry lost' end\n"
             "local count = 0\n"
             "for k, v in pairs(t) do count = count + 1 end\n"
             "for i = 1, 200 do t['k' .. i] = i end\n"
             "for i = 1, 200 do\n"
             "  if t['k' .. i] ~= i then return 'wrong at ' .. i end\n"
             "end\n"
             "return 'ok'");
        CHECK_EQ(std::string(lua_tostring(L, -1)), "ok");
    }

    lua_close(L);
}

TEST_CASE("nested one-line if shorthands all end at the same newline") {
    // The PICO-8 `if (cond) stmt` shorthand ends at the newline, which the
    // lexer delivers as a single synthetic EOL token. When two shorthands
    // share a line, the inner one used to eat that token, so the outer one
    // swallowed every following statement up to a real `end`. In lootslime
    // that gated the player's x update behind `grounded and hit_top`: the
    // slime could turn and jump but never walk. LexState.shortstat now
    // counts open short statements and only the outermost consumes the EOL.
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    SUBCASE("nested, both false: next line still runs") {
        int result = luaL_dostring(L,
            "local a,b = 0,0\n"
            "if(false)if(false)a=1\n"
            "b=1\n"
            "return a, b");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(lua_tointeger(L, -2), 0);
        CHECK_EQ(lua_tointeger(L, -1), 1);
    }

    SUBCASE("nested with else, outer false: else is skipped, next line runs") {
        int result = luaL_dostring(L,
            "local a,b = 0,0\n"
            "if(false)if(false)a=1 else a=2\n"
            "b=1\n"
            "return a, b");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(lua_tointeger(L, -2), 0);
        CHECK_EQ(lua_tointeger(L, -1), 1);
    }

    SUBCASE("nested with else, outer true inner false: else binds to inner") {
        int result = luaL_dostring(L,
            "local a,b = 0,0\n"
            "if(true)if(false)a=1 else a=2\n"
            "b=1\n"
            "return a, b");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(lua_tointeger(L, -2), 2);
        CHECK_EQ(lua_tointeger(L, -1), 1);
    }

    SUBCASE("nested with else, both true: then-arm of inner runs") {
        int result = luaL_dostring(L,
            "local a,b = 0,0\n"
            "if(true)if(true)a=1 else a=2\n"
            "b=1\n"
            "return a, b");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(lua_tointeger(L, -2), 1);
        CHECK_EQ(lua_tointeger(L, -1), 1);
    }

    SUBCASE("three deep") {
        int result = luaL_dostring(L,
            "local a,b = 0,0\n"
            "if(false)if(false)if(false)a=1 else a=2\n"
            "b=1\n"
            "return a, b");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(lua_tointeger(L, -2), 0);
        CHECK_EQ(lua_tointeger(L, -1), 1);
    }

    SUBCASE("the lootslime em() shape: statements after the line still run") {
        // shorthand-if line, then a normal if..end, then a call -- the call
        // must execute (this exact shape froze the player's x).
        int result = luaL_dostring(L,
            "local moved = false\n"
            "local function apply() moved = true end\n"
            "local grounded, hit_top, vely = true, false, 0\n"
            "if(grounded and hit_top)if(false)vely=1 else vely=2\n"
            "if grounded and vely > 0 then vely = 0 end\n"
            "apply()\n"
            "return moved");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("short while nested in short if") {
        int result = luaL_dostring(L,
            "local c,b = 0,0\n"
            "if(true)while(c<3)c+=1\n"
            "b=1\n"
            "return c, b");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(lua_tointeger(L, -2), 3);
        CHECK_EQ(lua_tointeger(L, -1), 1);
    }

    SUBCASE("shortprint inside a short if leaves the newline for the if") {
        int result = luaL_dostring(L,
            "function print(...) end\n"
            "local a,b = 0,0\n"
            "if(false)?'skipped'\n"
            "b=1\n"
            "return a, b");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(lua_tointeger(L, -2), 0);
        CHECK_EQ(lua_tointeger(L, -1), 1);
    }

    lua_close(L);
}

// The operators below (peek/rotate/shift family, and the constructor,
// closure and vararg paths) had no direct coverage: an experiment that
// relocated their luaV_execute bodies passed the whole suite before these
// were written. The relocation was reverted on perf grounds, but any future
// reshuffle of these opcodes has to keep this behavior.
TEST_CASE("rare opcodes keep their semantics") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    SUBCASE("mod, pow and integer divide") {
        int result = luaL_dostring(L, "return 7%3 + 2^10 + 7\\2");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(lua_tointeger(L, -1), 1028);
    }

    SUBCASE("mod keeps the fraction") {
        int result = luaL_dostring(L, "return (7.5 % 2) * 2");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(lua_tointeger(L, -1), 3);
    }

    SUBCASE("band, bor and bxor") {
        int result = luaL_dostring(L, "return (12&10) + (12|10) + (12~10)");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(lua_tointeger(L, -1), 28);
    }

    SUBCASE("shifts and rotates") {
        int result = luaL_dostring(L,
            "return (3<<4) + (256>>4) + (2>>>1) + (1<<>1) + (2>><1)");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(lua_tointeger(L, -1), 68);
    }

    SUBCASE("bnot round-trips") {
        int result = luaL_dostring(L, "return ~~5");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(lua_tointeger(L, -1), 5);
    }

    SUBCASE("peek operators read as zero with no memory attached") {
        int result = luaL_dostring(L, "return @0 + %0 + $0");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(lua_tointeger(L, -1), 0);
    }

    SUBCASE("concat") {
        int result = luaL_dostring(L, "return 'a'..'b'..'c'");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(std::string(lua_tostring(L, -1)), "abc");
    }

    SUBCASE("setlist fills the constructor") {
        int result = luaL_dostring(L, "local t={1,2,3,4,5} return t[5]");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(lua_tointeger(L, -1), 5);
    }

    SUBCASE("closure captures its upvalue") {
        int result = luaL_dostring(L,
            "local function mk(n) return function() return n end end\n"
            "return mk(7)()");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(lua_tointeger(L, -1), 7);
    }

    SUBCASE("vararg, fixed and open") {
        int result = luaL_dostring(L,
            "local function f(...) local a,b = ... return b end\n"
            "local function g(...) return select('#', ...) end\n"
            "return f(10,20) + g(1,2,3)");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(lua_tointeger(L, -1), 23);
    }

    lua_close(L);
}

TEST_CASE("native foreach callbacks can yield") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    int result = luaL_dostring(L,
        "local co=coroutine.create(function()\n"
        " local seen={}\n"
        " foreach({1,2,3},function(v)\n"
        "  seen[#seen+1]=v\n"
        "  coroutine.yield(v)\n"
        " end)\n"
        " return #seen,seen[1]+seen[2]+seen[3]\n"
        "end)\n"
        "local ok,a=coroutine.resume(co)\n"
        "local ok2,b=coroutine.resume(co)\n"
        "local ok3,c=coroutine.resume(co)\n"
        "local ok4,n,sum=coroutine.resume(co)\n"
        "return ok and ok2 and ok3 and ok4\n"
        " and a==1 and b==2 and c==3 and n==3 and sum==6\n");
    CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
    if (result == LUA_OK)
        CHECK(lua_toboolean(L, -1));

    lua_close(L);
}

// The registry's __PICO8_SANDBOX table backs a VM-level fallback that keeps
// the PICO-8 API reachable from code whose _ENV was replaced (real PICO-8
// 0.2.7 behaves this way for its classic API -- measured 2026-07-28 with an
// oracle cart). The fallback must fire ONLY for reads through a variable
// named _ENV: applied to every table read it poisons ordinary tables with
// API values, which broke samurise's parens8 symbol tables (t["deli"]
// returned the deli function instead of nil).
TEST_CASE("sandbox fallback applies to _ENV reads only") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);
    int setup = luaL_dostring(L,
        "debug.getregistry().__PICO8_SANDBOX = {circfill='SB'}");
    REQUIRE(setup == LUA_OK);

    SUBCASE("plain table read of an API name stays nil") {
        int result = luaL_dostring(L,
            "local t = {}\n"
            "return t.circfill == nil");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("upvalue table read of an API name stays nil") {
        int result = luaL_dostring(L,
            "local t = {}\n"
            "local function f() return t.circfill end\n"
            "return f() == nil");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("read through a local _ENV falls back") {
        int result = luaL_dostring(L,
            "local function f() local _ENV = {} return circfill end\n"
            "return f()");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(std::string(lua_tostring(L, -1)), "SB");
    }

    SUBCASE("read through an upvalue _ENV falls back") {
        int result = luaL_dostring(L,
            "local function outer()\n"
            "  local _ENV = {}\n"
            "  local function f() return circfill end\n"
            "  return f()\n"
            "end\n"
            "return outer()");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(std::string(lua_tostring(L, -1)), "SB");
    }

    SUBCASE("missing global falls back too") {
        int result = luaL_dostring(L, "return circfill");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(std::string(lua_tostring(L, -1)), "SB");
    }

    // The parser is not the only thing that builds a Proto. lundump (via
    // string.dump/load) and eris (save states) rebuild one from a byte
    // stream, and both have to re-derive the _ENV markers the parser set --
    // otherwise a reloaded function silently loses the fallback. See
    // luaF_markenvnames.
    SUBCASE("a function reloaded through string.dump keeps the fallback") {
        int result = luaL_dostring(L,
            "local f = load('local _ENV = {} return circfill')\n"
            "return load(string.dump(f))()");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(std::string(lua_tostring(L, -1)), "SB");
    }

    SUBCASE("a reloaded function still reads its _ENV upvalue") {
        int result = luaL_dostring(L,
            "local f = load('return circfill')\n"
            "return load(string.dump(f))()");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(std::string(lua_tostring(L, -1)), "SB");
    }

    SUBCASE("a function round-tripped through eris keeps the fallback") {
        // eris is how save states are written (vm.cpp), and it rebuilds
        // prototypes field by field. It only records names when asked, so
        // this asks -- without debug info there are no names to mark, which
        // is the same as the parser never having seen an _ENV.
        int result = luaL_dostring(L,
            // The chunk gets an empty _ENV so that persisting it does not
            // drag in _G, which is full of light C functions eris refuses
            // to write without a permanents table.
            "eris.settings('debug', true)\n"
            "local f = load('local _ENV = {} return circfill', 'c', 't', {})\n"
            "return eris.unpersist({}, eris.persist({}, f))()");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK_EQ(std::string(lua_tostring(L, -1)), "SB");
    }

    SUBCASE("a reloaded ordinary table read is still not a fallback") {
        int result = luaL_dostring(L,
            "local f = load('local t = {} return t.circfill')\n"
            "return load(string.dump(f))() == nil");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("names absent from the sandbox stay nil") {
        int result = luaL_dostring(L,
            "local function f() local _ENV = {} return notanapi end\n"
            "return f() == nil");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK(lua_toboolean(L, -1));
    }

    lua_close(L);
}

TEST_CASE("inext accepts a missing index") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    SUBCASE("one-argument call starts at the front") {
        // samurise's parens8 code calls (inext fields) with no index
        int result = luaL_dostring(L,
            "local i, v = inext({7, 8})\n"
            "return i == 1 and v == 7");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("explicit index still advances") {
        int result = luaL_dostring(L,
            "local i, v = inext({7, 8}, 1)\n"
            "return i == 2 and v == 8");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("empty table yields nil") {
        int result = luaL_dostring(L, "return inext({}) == nil");
        CHECK_MESSAGE(result == LUA_OK, lua_tostring(L, -1));
        CHECK(lua_toboolean(L, -1));
    }

    lua_close(L);
}

// chr writes through a 64-byte buffer and joins the pieces, because the
// 8192-byte buffer it used to declare cost an 8192-byte memset per call
// under libdragon's -ftrivial-auto-var-init=pattern. So the cases worth
// pinning are the chunk boundary, either side of it, and the byte values
// that are not text.
TEST_CASE("chr builds a string of any length") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    SUBCASE("one argument") {
        REQUIRE_EQ(luaL_dostring(L, "return chr(65)"), LUA_OK);
        CHECK_EQ(std::string(lua_tostring(L, -1)), "A");
    }

    SUBCASE("no arguments give the empty string") {
        REQUIRE_EQ(luaL_dostring(L, "return chr() == ''"), LUA_OK);
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("several arguments") {
        REQUIRE_EQ(luaL_dostring(L, "return chr(72,101,108,108,111)"), LUA_OK);
        CHECK_EQ(std::string(lua_tostring(L, -1)), "Hello");
    }

    SUBCASE("lengths around and well past the chunk boundary") {
        for (int n : {63, 64, 65, 127, 128, 129, 700}) {
            std::string const src =
                "local t = {} for i = 1, " + std::to_string(n) +
                " do t[i] = 65 + i % 26 end return chr(table.unpack(t))";
            REQUIRE_MESSAGE(luaL_dostring(L, src.c_str()) == LUA_OK,
                            lua_tostring(L, -1));
            std::string expected;
            for (int i = 1; i <= n; i++) {
                expected += (char)(65 + i % 26);
            }
            size_t len = 0;
            const char *got = lua_tolstring(L, -1, &len);
            CHECK_EQ(std::string(got, len), expected);
            lua_settop(L, 0);
        }
    }

    SUBCASE("bytes that are not printable survive") {
        REQUIRE_EQ(luaL_dostring(L, "return chr(0, 255, 128, 10)"), LUA_OK);
        size_t len = 0;
        const char *got = lua_tolstring(L, -1, &len);
        REQUIRE_EQ(len, 4u);
        CHECK_EQ((unsigned char)got[0], 0);
        CHECK_EQ((unsigned char)got[1], 255);
        CHECK_EQ((unsigned char)got[2], 128);
        CHECK_EQ((unsigned char)got[3], 10);
    }

    lua_close(L);
}

// lpico8lib.c reads its arguments through libs/z8lua/luafastarg.h, which now
// answers lua_type and lua_isnumber inline as well. Those two decide which
// overload a PICO-8 builtin takes, so getting them wrong is silent: the wrong
// branch runs and returns a plausible answer. What needs pinning is what the
// inline versions have to reproduce by hand -- LUA_TNONE for an argument that
// was never passed (rather than whatever the slot above the frame holds), and
// "yes" for a string that only becomes a number after coercion.
TEST_CASE("PICO-8 library argument tests agree with the slow API") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    SUBCASE("tostr with no argument at all is the empty string") {
        REQUIRE_EQ(luaL_dostring(L, "return tostr() == ''"), LUA_OK);
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("tostr with no flags argument formats plainly") {
        REQUIRE_EQ(luaL_dostring(L, "return tostr(1) == '1'"), LUA_OK);
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("tostr takes its flags as a boolean or as a number") {
        REQUIRE_EQ(luaL_dostring(L, "return tostr(1, true)"), LUA_OK);
        CHECK_EQ(std::string(lua_tostring(L, -1)), "0x0001.0000");
        lua_settop(L, 0);
        REQUIRE_EQ(luaL_dostring(L, "return tostr(1, 3)"), LUA_OK);
        CHECK_EQ(std::string(lua_tostring(L, -1)), "0x00010000");
    }

    SUBCASE("a string flags argument still counts as a number") {
        REQUIRE_EQ(luaL_dostring(L,
            "return tostr(1, '3') == tostr(1, 3)"), LUA_OK);
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("tonum dispatches on the argument's own type") {
        REQUIRE_EQ(luaL_dostring(L,
            "return tonum('12') == 12 and tonum(12) == 12"
            " and tonum(true) == 1 and tonum(false) == 0"
            " and tonum({}) == nil and tonum() == nil"), LUA_OK);
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("split tells a chunk size from a separator string") {
        REQUIRE_EQ(luaL_dostring(L,
            "local a = split('abc', 1)\n"
            "local b = split('a|b', '|')\n"
            "return #a == 3 and a[1] == 'a' and #b == 2 and b[2] == 'b'"),
            LUA_OK);
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("split's conversion flag defaults on and can be turned off") {
        // split pushes its result table before testing arguments 2 and 3, so
        // this also pins that a positive index keeps naming the argument and
        // not the value just pushed above it.
        REQUIRE_EQ(luaL_dostring(L,
            "local on = split('1,2')\n"
            "local off = split('1,2', ',', false)\n"
            "return on[1] == 1 and off[1] == '1'"), LUA_OK);
        CHECK(lua_toboolean(L, -1));
    }

    lua_close(L);
}

// The PICO-8 math and bit builtins are LUA_TFCF: lvm.c's OP_CALL calls them
// with no CallInfo, while every indirect call still arrives through
// luaD_precall's LUA_TFCF case. So there are two routes into every one of
// them and the whole change rests on the routes agreeing. See
// libs/z8lua/luafastcall.h.
TEST_CASE("fast C functions behave the same by either route") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    SUBCASE("flr really is fast-tagged, and not quietly an ordinary one") {
        // Without this the rest of the case passes just as well against a
        // plain lua_CFunction, and the whole point would go untested.
        lua_getglobal(L, "flr");
        CHECK(lua_iscfunction(L, -1));
        CHECK_EQ(lua_type(L, -1), LUA_TFUNCTION);
        CHECK_MESSAGE(lua_tocfunction(L, -1) == NULL,
                      "a fast C function has no lua_CFunction form");
        lua_settop(L, 0);

        lua_getglobal(L, "tostr");  /* stayed ordinary: it allocates */
        CHECK(lua_tocfunction(L, -1) != NULL);
        lua_settop(L, 0);
    }

    SUBCASE("direct calls: one result, no result, and many results") {
        REQUIRE_EQ(luaL_dostring(L,
            "local one = flr(3.7)\n"          /* nresults == 1 */
            "flr(3.7)\n"                      /* nresults == 0 */
            "local t = {flr(3.7), flr(9.2)}\n"
            "local m = {flr(3.7)}\n"          /* nresults == MULTRET */
            "local a, b = flr(3.7)\n"         /* nresults == 2, via precall */
            "return one == 3 and t[1] == 3 and t[2] == 9 and #m == 1"
            " and a == 3 and b == nil"), LUA_OK);
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("indirect calls go the slow way and agree") {
        REQUIRE_EQ(luaL_dostring(L,
            "local held = flr\n"
            "local ok, v = pcall(flr, 3.7)\n"
            "local viaselect = select(1, flr(3.7))\n"
            "local mt = setmetatable({}, {__index = function(t, k)"
            " return flr(k) end})\n"
            "return held(3.7) == 3 and ok and v == 3"
            " and viaselect == 3 and mt[3.7] == 3"), LUA_OK);
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("a fast function as a generic-for iterator") {
        // OP_TFORCALL goes through luaD_call, so this is the precall route
        // with three arguments and two results wanted.
        REQUIRE_EQ(luaL_dostring(L,
            "local n = 0\n"
            "for v in flr, 0, 0 do n = n + 1 if n > 3 then break end end\n"
            "return n"), LUA_OK);
        CHECK_EQ((int) lua_tonumber(L, -1), 4);
    }

    SUBCASE("missing arguments read as zero by either route") {
        REQUIRE_EQ(luaL_dostring(L,
            "local _, direct = pcall(function() return flr() end)\n"
            "local _, indirect = pcall(flr)\n"
            "return direct == 0 and indirect == 0"
            " and min(5) == 0 and max(5) == 5"), LUA_OK);
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("a missing argument is not read from the slot above the frame") {
        // The fast path takes its argument count from L->top rather than
        // from a CallInfo, and the slot just past the arguments is not nil:
        // it holds whatever the previous call at that stack depth left
        // behind, which routinely still looks like a live number. Two calls
        // at the same register depth, the first with more arguments than the
        // second, are what expose an argument count that is one too high --
        // and an "is it zero" check alone will not, because the leftover has
        // to be something other than zero to be visible.
        REQUIRE_EQ(luaL_dostring(L,
            "local t = {}\n"
            "t[1] = max(9, 9)\n"   /* leaves a 9 one slot past arg 1 */
            "t[2] = min(5)\n"      /* min(5, absent) is 0, not min(5, 9) */
            "t[3] = max(5)\n"      /* max(5, absent) is 5, not max(5, 9) */
            "return t[2] == 0 and t[3] == 5"), LUA_OK);
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("string arguments still coerce") {
        REQUIRE_EQ(luaL_dostring(L,
            "return flr('3.7') == 3 and band('12', '10') == 8"
            " and shl('1', '4') == 16"), LUA_OK);
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("arguments that cannot convert read as zero, and do not throw") {
        REQUIRE_EQ(luaL_dostring(L,
            "return flr({}) == 0 and flr(nil) == 0 and abs('zz') == 0"),
            LUA_OK);
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("identity, equality and use as a table key") {
        // These reach luaV_equalobj and ltable.c's mainposition, both of
        // which switch on the type tag and needed a LUA_TFCF arm.
        REQUIRE_EQ(luaL_dostring(L,
            "local t = {}\n"
            "t[flr] = 'floor'\n"
            "t[cos] = 'cosine'\n"
            "return flr == flr and flr ~= cos and t[flr] == 'floor'"
            " and t[cos] == 'cosine' and type(flr) == 'function'"
            " and #tostring(flr) > 0"), LUA_OK);
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("every converted builtin answers the same both ways") {
        // One table drives both routes so that a body which reads its
        // arguments from the wrong place cannot pass by accident.
        static const char *const calls[] = {
            "max(3, 7)", "min(3, 7)", "mid(3, 7, 5)", "ceil(3.2)",
            "flr(3.7)", "cos(0.25)", "sin(0.25)", "atan2(1, 1)",
            "sqrt(16)", "abs(-3.5)", "sgn(-2)", "band(12, 10)",
            "bor(12, 10)", "bxor(12, 10)", "bnot(12)", "shl(1, 4)",
            "shr(16, 2)", "lshr(16, 2)", "rotl(1, 4)", "rotr(16, 4)",
            NULL
        };
        for (int i = 0; calls[i] != NULL; i++) {
            std::string const expr = calls[i];
            size_t const open = expr.find('(');
            std::string const src =
                "local direct = " + expr + "\n"
                "local ok, indirect = pcall(" + expr.substr(0, open) + ", " +
                expr.substr(open + 1, expr.size() - open - 2) + ")\n"
                "return ok and direct == indirect";
            REQUIRE_MESSAGE(luaL_dostring(L, src.c_str()) == LUA_OK,
                            lua_tostring(L, -1));
            CHECK_MESSAGE(lua_toboolean(L, -1), expr);
            lua_settop(L, 0);
        }
    }

    lua_close(L);
}

// ord() is called once per byte by carts that unpack data through it, so it
// used to spend a lua_checkstack on every single character. It now only asks
// past LUA_MINSTACK -- and honours the answer, which the old code did not.
TEST_CASE("ord reads a slice of a string") {
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    SUBCASE("no index reads the first character") {
        REQUIRE_EQ(luaL_dostring(L, "return ord('abc') == 97"), LUA_OK);
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("an index picks a character, as a number or as a string") {
        REQUIRE_EQ(luaL_dostring(L,
            "return ord('abc', 2) == 98 and ord('abc', '2') == 98"), LUA_OK);
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("a count returns that many, clamped to the string") {
        REQUIRE_EQ(luaL_dostring(L,
            "local a = {ord('abc', 1, 3)}\n"
            "local b = {ord('abc', 2, 10)}\n"
            "return #a == 3 and a[3] == 99 and #b == 2 and b[2] == 99"),
            LUA_OK);
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("slices on both sides of the guaranteed stack space") {
        for (int n : {19, 20, 21, 100, 5000}) {
            std::string const len = std::to_string(n);
            std::string const src =
                "local s = string.rep('x', " + len + ")\n"
                "local t = {ord(s, 1, " + len + ")}\n"
                "return #t == " + len + " and t[1] == 120 and t[#t] == 120";
            REQUIRE_MESSAGE(luaL_dostring(L, src.c_str()) == LUA_OK,
                            lua_tostring(L, -1));
            CHECK(lua_toboolean(L, -1));
            lua_settop(L, 0);
        }
    }

    SUBCASE("an index outside the string gives nothing") {
        REQUIRE_EQ(luaL_dostring(L,
            "return select('#', ord('abc', 4)) == 0"
            " and select('#', ord('abc', 0)) == 0"
            " and select('#', ord('abc', 1, 0)) == 0"), LUA_OK);
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("an index that is not a number gives nothing") {
        REQUIRE_EQ(luaL_dostring(L,
            "return select('#', ord('abc', {})) == 0"), LUA_OK);
        CHECK(lua_toboolean(L, -1));
    }

    SUBCASE("nil gives nil, and a number is read as its digits") {
        REQUIRE_EQ(luaL_dostring(L,
            "return ord(nil) == nil and ord() == nil and ord(123) == 49"),
            LUA_OK);
        CHECK(lua_toboolean(L, -1));
    }

    lua_close(L);
}
