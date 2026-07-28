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
