#include <cstring>
#include <string>
#include <vector>

#include "doctest.h"

#include "../source/cartbundle.h"
#include "../source/vm.h"
#include "../source/host.h"

// Build a minimal CPODD pod (the container inside every PICO-8 multi-cart
// export) from named entries. Synthetic pods stand in for real exports so
// no PICO-8 system assets land in the repo; the layout is the measured
// 0.2.7 one: 0x4c-byte file header with the entry count at 0x2c, then
// per entry "CFIL" + u32 zero + u32 size + name[64] + content.
static std::vector<uint8_t> buildPod(
    const std::vector<std::pair<std::string, std::vector<uint8_t>>>& entries)
{
    std::vector<uint8_t> pod(0x4c, 0);
    memcpy(pod.data(), "CPODD\0\0\0", 8);
    pod[8] = 1;
    pod[0x2c] = (uint8_t)entries.size();

    for (auto& entry : entries) {
        size_t base = pod.size();
        pod.resize(base + 76, 0);
        memcpy(pod.data() + base, "CFIL", 4);
        uint32_t size = (uint32_t)entry.second.size();
        pod[base + 8] = size & 0xff;
        pod[base + 9] = (size >> 8) & 0xff;
        pod[base + 10] = (size >> 16) & 0xff;
        pod[base + 11] = (size >> 24) & 0xff;
        memcpy(pod.data() + base + 12, entry.first.c_str(),
            entry.first.length());
        pod.insert(pod.end(), entry.second.begin(), entry.second.end());
    }
    return pod;
}

static std::vector<uint8_t> textCart(const std::string& lua) {
    std::string cart =
        "pico-8 cartridge // http://www.pico-8.com\nversion 43\n__lua__\n"
        + lua + "\n__gfx__\n";
    return std::vector<uint8_t>(cart.begin(), cart.end());
}

TEST_CASE("multi-cart bundles resolve load and reload") {
    // c.p8 is a bare 32KB rom image (the format real pods carry): sprite
    // byte 0 is 0x21 and the code section holds raw, uncompressed text.
    std::vector<uint8_t> romImage(0x8000, 0);
    romImage[0] = 0x21;
    const char* code = "-- c";
    memcpy(romImage.data() + 0x4300, code, strlen(code));

    auto pod = buildPod({
        {"a.p8", textCart(
            "function _init()\n"
            " load(\"b.p8\", \"back to a\")\n"
            "end\n"
            "function _update() end")},
        {"b.p8", textCart(
            "reload(0x0, 0x0, 0x2000, \"c.p8\")\n"
            "got_c_gfx = peek(0x0)\n"
            "function _update() end")},
        {"c.p8", romImage},
    });

    std::string err;
    REQUIRE_MESSAGE(CartBundle::loadPod(pod.data(), pod.size(), &err), err);
    CHECK_EQ(CartBundle::bootCart(), "a.p8");
    CHECK_EQ(CartBundle::cartCount(), 3);

    Host* host = new Host();
    Vm* vm = new Vm(host);

    vm->LoadCart(CartBundle::bootCart());
    vm->vm_run();
    vm->Step(); // a's _init issues the load; the queued change runs here
    vm->Step(); // first tick of b, which runs its top-level reload

    SUBCASE("load() chains to a bundled cart") {
        CHECK_EQ(vm->CurrentCartFilename(), "b.p8");
    }

    SUBCASE("reload() pulls data from a bundled rom-image cart") {
        CHECK(vm->ExecuteLuaGlobal("assert(__cart_sandbox.got_c_gfx == 0x21)"));
    }

    vm->CloseCart();
    delete vm;
    delete host;
    CartBundle::clear();
}

// A pod's boot cart has to be loaded by NAME. Only the filename
// constructor resolves through CartBundle and records FullCartPath, which
// is what CurrentCartFilename() reports and what extcmd("breadcrumb")
// jumps back to. Booting the identical bytes anonymously leaves it empty,
// and then nothing the boot cart load()s can return -- snekburd's
// spritesheet installer dead-ended on "please start from another snekburd
// cart" that way, on a pod whose carts were all present and correct.
TEST_CASE("a pod's boot cart can be returned to with extcmd breadcrumb") {
    auto pod = buildPod({
        {"hub.p8", textCart(
            "function _init()\n"
            " if (peek(0x8000) == 0) load(\"installer.p8\", \"hub\")\n"
            "end\n"
            "function _update() end")},
        {"installer.p8", textCart(
            "poke(0x8000, 1)\n"
            "extcmd(\"breadcrumb\")\n"
            "function _update() end")},
    });

    std::string err;
    REQUIRE_MESSAGE(CartBundle::loadPod(pod.data(), pod.size(), &err), err);
    REQUIRE_EQ(CartBundle::bootCart(), "hub.p8");

    Host* host = new Host();
    Vm* vm = new Vm(host);

    SUBCASE("booted by name, the installer comes back to the hub") {
        vm->LoadCart(CartBundle::bootCart());
        vm->vm_run();
        CHECK_EQ(vm->CurrentCartFilename(), "hub.p8");

        vm->Step(); // hub's _init loads the installer
        REQUIRE_EQ(vm->CurrentCartFilename(), "installer.p8");
        vm->Step(); // the installer's extcmd("breadcrumb") queues the return

        CHECK_EQ(vm->CurrentCartFilename(), "hub.p8");
        // and the hub does not bounce straight back out, because upper
        // memory survived the round trip
        CHECK_EQ(vm->vm_peek(0x8000), 1);
    }

    SUBCASE("booted from raw bytes, it has no name to come back to") {
        auto boot = CartBundle::find(CartBundle::bootCart());
        REQUIRE(boot != nullptr);
        vm->LoadCart(boot->data(), boot->size());
        vm->vm_run();
        CHECK_EQ(vm->CurrentCartFilename(), "");

        vm->Step();
        REQUIRE_EQ(vm->CurrentCartFilename(), "installer.p8");
        vm->Step();

        // the breadcrumb has nowhere to go, so the installer is a dead end
        CHECK_EQ(vm->CurrentCartFilename(), "installer.p8");
    }

    vm->CloseCart();
    delete vm;
    delete host;
    CartBundle::clear();
}

TEST_CASE("pod parsing rejects garbage and skips non-cart entries") {
    std::string err;

    SUBCASE("wrong magic") {
        std::vector<uint8_t> junk(0x100, 0xab);
        CHECK_FALSE(CartBundle::loadPod(junk.data(), junk.size(), &err));
    }

    SUBCASE("truncated entry") {
        auto pod = buildPod({{"a.p8", textCart("function _update() end")}});
        pod.resize(pod.size() - 10);
        CHECK_FALSE(CartBundle::loadPod(pod.data(), pod.size(), &err));
        CHECK_EQ(CartBundle::cartCount(), 0);
    }

    SUBCASE("an entry size that would overflow the bounds check is rejected") {
        // A corrupt size near the top of its range makes offset + contentSize
        // wrap where size_t is 32 bits -- N64's ABI, not the host's -- landing
        // the sum back inside the pod and waving a wildly out-of-range read
        // through. The check subtracts instead of adding, so this is rejected
        // on any word size; only a 32-bit host can prove it the hard way.
        auto pod = buildPod({{"a.p8", textCart("function _update() end")}});
        const size_t sizeField = 0x4c + 8;
        pod[sizeField + 0] = 0xf0; pod[sizeField + 1] = 0xff;
        pod[sizeField + 2] = 0xff; pod[sizeField + 3] = 0xff;
        CHECK_FALSE(CartBundle::loadPod(pod.data(), pod.size(), &err));
        CHECK_EQ(CartBundle::cartCount(), 0);
    }

    SUBCASE("unnamed system entries are skipped") {
        auto pod = buildPod({
            {"", {1, 2, 3, 4}},
            {"a.p8", textCart("function _update() end")},
        });
        REQUIRE(CartBundle::loadPod(pod.data(), pod.size(), &err));
        CHECK_EQ(CartBundle::bootCart(), "a.p8");
        CHECK_EQ(CartBundle::cartCount(), 1);
        CartBundle::clear();
    }

    SUBCASE("#include resolves against bundled .lua entries") {
        std::string lua = "included_flag = 99\nfunction _update() end";
        auto pod = buildPod({
            {"inc.lua", std::vector<uint8_t>(lua.begin(), lua.end())},
            {"a.p8", textCart("#include inc.lua")},
        });
        REQUIRE(CartBundle::loadPod(pod.data(), pod.size(), &err));
        CHECK_EQ(CartBundle::bootCart(), "a.p8");

        Host* host = new Host();
        Vm* vm = new Vm(host);
        vm->LoadCart(CartBundle::bootCart());
        vm->vm_run();
        vm->Step();
        CHECK(vm->ExecuteLuaGlobal("assert(__cart_sandbox.included_flag == 99)"));
        vm->CloseCart();
        delete vm;
        delete host;
        CartBundle::clear();
    }

    SUBCASE(".p8.png entry names resolve under their .p8 name") {
        // exporting a splore download keeps its .p8.png filename, but the
        // pod content is the same bare rom image (measured, PICO-8 0.2.7)
        auto pod = buildPod({
            {"lvl.p8.png", textCart("function _update() end")},
        });
        REQUIRE(CartBundle::loadPod(pod.data(), pod.size(), &err));
        CHECK_EQ(CartBundle::bootCart(), "lvl.p8");
        CHECK(CartBundle::find("lvl.p8") != nullptr);
        CHECK(CartBundle::find("lvl.p8.png") != nullptr);
        CartBundle::clear();
    }

    SUBCASE("no carts at all") {
        auto pod = buildPod({{"", {1, 2, 3, 4}}});
        CHECK_FALSE(CartBundle::loadPod(pod.data(), pod.size(), &err));
    }
}

// mkpod.py appends a trailing "checksum.f08" entry (fnv-1a of every byte
// before it) so transport corruption halts at load instead of surfacing
// as a Lua syntax error deep inside a cart. Real exports lack the entry.
TEST_CASE("pod checksum entry is verified when present") {
    std::string err;
    std::string lua = "function _update() end";

    // build with a placeholder, then patch in the fnv-1a of everything
    // before the checksum entry's header, the way mkpod.py lays it out
    auto pod = buildPod(
        {{"a.p8", textCart(lua)}, {"checksum.f08", {0, 0, 0, 0}}});
    size_t sumHeader = pod.size() - 76 - 4;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < sumHeader; i++) h = (h ^ pod[i]) * 16777619u;
    pod[pod.size() - 4] = (uint8_t)h;
    pod[pod.size() - 3] = (uint8_t)(h >> 8);
    pod[pod.size() - 2] = (uint8_t)(h >> 16);
    pod[pod.size() - 1] = (uint8_t)(h >> 24);

    SUBCASE("intact pod verifies") {
        CHECK(CartBundle::loadPod(pod.data(), pod.size(), &err));
        CHECK_EQ(CartBundle::bootCart(), "a.p8");
        CartBundle::clear();
    }

    SUBCASE("one flipped byte is rejected") {
        pod[0x4c + 76 + 20] ^= 0x40;
        CHECK_FALSE(CartBundle::loadPod(pod.data(), pod.size(), &err));
        CHECK(err.find("checksum mismatch") != std::string::npos);
        CHECK_EQ(CartBundle::cartCount(), 0);
    }
}

// reload() used to re-parse its whole source cart on every single call --
// for a .p8.png source that meant decoding the PNG again, measured at
// 85.8ms per call on N64, while multi-cart games call reload several
// times a frame to stream level data. The rom is cached now. These pin
// what the cache still has to get right: each source's own data, correct
// data after an eviction, and nothing carried into the next game.
// Everything lands in upper memory, which is the one region no draw or
// flip writes behind the test's back.
static std::vector<uint8_t> romImageTagged(uint8_t tag) {
    std::vector<uint8_t> rom(0x8000, 0);
    rom[0] = tag;                            // first sprite byte
    rom[0x2000] = (uint8_t)(tag + 0x10);     // first map byte
    return rom;
}

TEST_CASE("reload serves each bundled cart's own data through the cache") {
    // more source carts than the cache has slots, walked twice, so the
    // second pass reads carts the first pass evicted
    std::vector<std::pair<std::string, std::vector<uint8_t>>> entries = {
        {"boot.p8", textCart(
            "names={\"d1.p8\",\"d2.p8\",\"d3.p8\",\"d4.p8\",\"d5.p8\",\"d6.p8\"}\n"
            "bad=0\n"
            "passes=0\n"
            "function check()\n"
            " for i=1,#names do\n"
            "  reload(0x8000, 0x0, 0x10, names[i])\n"
            "  reload(0x8100, 0x2000, 0x10, names[i])\n"
            "  if (peek(0x8000)~=i) bad+=1\n"
            "  if (peek(0x8100)~=i+0x10) bad+=1\n"
            " end\n"
            " passes+=1\n"
            "end\n"
            "function _update()\n"
            " check()\n"
            " check()\n"
            "end")},
    };
    for (int i = 1; i <= 6; i++) {
        entries.push_back({"d" + std::to_string(i) + ".p8",
                           romImageTagged((uint8_t)i)});
    }

    std::string err;
    auto pod = buildPod(entries);
    REQUIRE_MESSAGE(CartBundle::loadPod(pod.data(), pod.size(), &err), err);

    Host* host = new Host();
    Vm* vm = new Vm(host);
    vm->LoadCart(CartBundle::bootCart());
    vm->vm_run();
    vm->Step();   // _init
    vm->Step();   // first _update, which is where the reloads happen

    CHECK(vm->ExecuteLuaGlobal("assert(__cart_sandbox.passes == 2)"));
    CHECK(vm->ExecuteLuaGlobal(
        "assert(__cart_sandbox.bad == 0, \"bad=\"..tostr(__cart_sandbox.bad))"));
    // the last reload of the run was d6, and it landed
    CHECK_EQ(vm->vm_peek(0x8000), 6);
    CHECK_EQ(vm->vm_peek(0x8100), 6 + 0x10);

    vm->CloseCart();
    delete vm;
    delete host;
    CartBundle::clear();
}

TEST_CASE("a cached reload source does not survive into the next game") {
    Host* host = new Host();
    Vm* vm = new Vm(host);
    std::string err;
    const char* bootLua =
        "function _update()\n"
        " reload(0x8000, 0x0, 0x10, \"data.p8\")\n"
        "end";

    // first game: data.p8's first sprite byte is 1
    auto podA = buildPod({
        {"boot.p8", textCart(bootLua)},
        {"data.p8", romImageTagged(1)},
    });
    REQUIRE_MESSAGE(CartBundle::loadPod(podA.data(), podA.size(), &err), err);
    vm->LoadCart(CartBundle::bootCart());
    vm->vm_run();
    vm->Step();   // _init
    vm->Step();   // first _update
    CHECK_EQ(vm->vm_peek(0x8000), 1);
    vm->CloseCart();
    CartBundle::clear();

    // second game, same cart names, different contents
    auto podB = buildPod({
        {"boot.p8", textCart(bootLua)},
        {"data.p8", romImageTagged(2)},
    });
    REQUIRE_MESSAGE(CartBundle::loadPod(podB.data(), podB.size(), &err), err);
    vm->LoadCart(CartBundle::bootCart());
    vm->vm_run();
    vm->Step();   // _init
    vm->Step();   // first _update
    CHECK_EQ(vm->vm_peek(0x8000), 2);

    vm->CloseCart();
    delete vm;
    delete host;
    CartBundle::clear();
}

// The cart rom ends at 0x4300. Nothing bounded a reload against that, so
// a long one read on past the rom into whatever followed it -- the cart's
// own Lua bytes before, and the next cache slot now.
TEST_CASE("a reload is bounded by the end of the cart rom") {
    std::vector<uint8_t> rom(0x8000, 0);
    for (size_t i = 0; i < 0x4300; i++) rom[i] = 0xa5;
    for (size_t i = 0x4300; i < 0x8000; i++) rom[i] = 0x5c;  // code section

    auto pod = buildPod({
        {"boot.p8", textCart(
            "function _update()\n"
            " memset(0x8000, 0x11, 0x400)\n"
            " reload(0x8000, 0x4200, 0x400, \"data.p8\")\n"
            "end")},
        {"data.p8", rom},
    });

    std::string err;
    REQUIRE_MESSAGE(CartBundle::loadPod(pod.data(), pod.size(), &err), err);

    Host* host = new Host();
    Vm* vm = new Vm(host);
    vm->LoadCart(CartBundle::bootCart());
    vm->vm_run();
    vm->Step();   // _init
    vm->Step();   // first _update

    // the 0x100 bytes still inside the rom arrive
    CHECK_EQ(vm->vm_peek(0x8000), 0xa5);
    CHECK_EQ(vm->vm_peek(0x80ff), 0xa5);
    // and the rest is dropped rather than filled from beyond the rom
    CHECK_EQ(vm->vm_peek(0x8100), 0x11);
    CHECK_EQ(vm->vm_peek(0x83ff), 0x11);

    vm->CloseCart();
    delete vm;
    delete host;
    CartBundle::clear();
}

