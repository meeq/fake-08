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
