#include <string>
#include <vector>

#include "doctest.h"

#include "../source/vm.h"
#include "../source/hostVmShared.h"
#include "../source/host.h"
#include "stubhost.h"
#include "testHelpers.h"

#include "../source/fontdata.h"


// A member of the memory-mapped structs is also RAM the cart addresses, and
// peek2/peek4 assemble that RAM little-endian. Anything wider than a byte
// therefore has to be STORED little-endian, not in the host's order.
//
// This guard is a type check rather than a value check on purpose, because a
// value check cannot fail here: on a little-endian host native storage IS
// little-endian, so the whole suite passes either way and every peek/poke test
// below is blind to the bug. It only bites on a big-endian target, and it did
// -- see PicoRam.h for what it cost on N64. So assert the one thing that is
// visible from any host: that these members still go through picoLE.
static_assert(sizeof(picoLE<int16_t>) == 2, "picoLE must not add padding");
static_assert(sizeof(picoLE<uint32_t>) == 4, "picoLE must not add padding");
static_assert(
    std::is_same<decltype(drawState_t::camera_x), picoLE<int16_t>>::value &&
    std::is_same<decltype(drawState_t::camera_y), picoLE<int16_t>>::value &&
    std::is_same<decltype(drawState_t::line_x), picoLE<int16_t>>::value &&
    std::is_same<decltype(drawState_t::line_y), picoLE<int16_t>>::value &&
    std::is_same<decltype(hwState_t::rngState), picoLE<uint32_t>[2]>::value,
    "multi-byte PICO-8 registers must be stored little-endian; a plain "
    "int16_t/uint32_t here works on x86 and silently breaks on N64");

TEST_CASE("multi-byte registers are stored the way a cart reads them") {
    StubHost* host = new StubHost();
    Vm* vm = new Vm(host);
    PicoRam* memory = vm->getPicoRam();

    // 0x5f28 is camera x. Byte order is the whole point, so use a value whose
    // two bytes differ -- 0x0102 reads as 0x0201 under the wrong one.
    memory->drawState.camera_x = 0x0102;
    CHECK_EQ(vm->vm_peek(0x5f28), 0x02);
    CHECK_EQ(vm->vm_peek(0x5f29), 0x01);
    CHECK_EQ(vm->vm_peek2(0x5f28), 0x0102);

    // and the other direction: what a cart pokes is what the engine reads
    vm->vm_poke(0x5f2a, 0x04);
    vm->vm_poke(0x5f2b, 0x03);
    CHECK_EQ(memory->drawState.camera_y, 0x0304);

    memory->hwState.rngState[0] = 0x01020304;
    CHECK_EQ(vm->vm_peek(0x5f44), 0x04);
    CHECK_EQ(vm->vm_peek(0x5f47), 0x01);

    vm->CloseCart();
    delete vm;
    delete host;
}

// Oracle: real PICO-8 0.2.7 running test/carts/hwdump.p8, which drives these
// registers through the API and printh's the raw bytes of 0x5f00-0x5f7f. Both
// halves matter and only one of them was right -- the rnd() stream already
// matched exactly, but the two state words sat at each other's address, so a
// cart snapshotting the sequence with peek4(0x5f44) read the wrong one.
TEST_CASE("srand leaves the rng state where PICO-8 leaves it") {
    StubHost* host = new StubHost();
    Vm* vm = new Vm(host);

    vm->api_srand(fix32(12345));

    // pico-8: "api 0x5f40 00000000 b771ec5a 0c17d128 00000000"
    const uint8_t expected[8] = {0xb7, 0x71, 0xec, 0x5a, 0x0c, 0x17, 0xd1, 0x28};
    for (int i = 0; i < 8; i++) {
        CHECK_EQ((int)vm->vm_peek(0x5f44 + i), (int)expected[i]);
    }

    // and the stream itself, which was already correct and must stay so.
    // pico-8: "rnd 0x0268.ec81 0x03d6.0866 0x0068.79e2 ..." after srand(42)
    vm->api_srand(fix32(42));
    const int32_t stream[3] = {0x0268ec81, 0x03d60866, 0x006879e2};
    for (int i = 0; i < 3; i++) {
        CHECK_EQ(vm->api_rnd(fix32(1000)).bits(), stream[i]);
    }

    vm->CloseCart();
    delete vm;
    delete host;
}

TEST_CASE("Vm memory functions") {
    StubHost* stubHost = new StubHost();
    PicoRam* memory = new PicoRam();
    memory->Reset();
    Graphics* graphics = new Graphics(get_font_data(), memory);
    Input* input = new Input(memory);
    Audio* audio = new Audio(memory);

    Vm* vm = new Vm(stubHost, memory, graphics, input, audio);

    SUBCASE("memory data stats with 0"){
        CHECK(memory->data[0] == 0);
    }
    SUBCASE("resetting memory zeroes out everything except general use, color bitmask, screen data mapping, and map width"){
        for(int i = 0; i < 0x10000; ++i) {
            memory->data[i] = i & 255;
        }

        memory->Reset();

        bool correctValues = true;
        for(int i = 0; i < 0x8000; ++i) {
            if (i == 0x5f5e) {
                correctValues &= memory->data[i] == 255;
            }
            else if (i == 0x5f55) {
                correctValues &= memory->data[i] == 0x60;
            }
            else if (i == 0x5f56) {
                correctValues &= memory->data[i] == 0x20;
            }
            else if (i == 0x5f57) {
                correctValues &= memory->data[i] == 128;
            }
            else if (i < 0x4300 || i > 0x5eff) {
                correctValues &= memory->data[i] == 0;
            }
        }

        CHECK(correctValues);
    }
    SUBCASE("size of PicoRam struct corrct"){
        CHECK(sizeof(PicoRam) == 0x10000);
    }
    SUBCASE("size of data correct"){
        CHECK(sizeof(memory->data) == 0x10000);
    }
    SUBCASE("simple peek and poke"){
        vm->vm_poke(2, 232);

        CHECK(vm->vm_peek(2) == 232);
    }
    SUBCASE("simple peek2 and poke2"){
        vm->vm_poke2(41, -1031);

        CHECK(vm->vm_peek2(41) == -1031);
    }
    SUBCASE("simple peek4 and poke4"){
        vm->vm_poke4(0x7123, 3584.0059);

        CHECK(vm->vm_peek4(0x7123).bits() == ((z8::fix32)3584.0059).bits());
    }
    SUBCASE("poking spritesheet"){
        //147: 1001 0011
        //left pixel: 0011 = 3
        //right pixel: 1001 = 9
        vm->vm_poke(0, 147);

        CHECK_EQ(graphics->sget(0, 0), 3);
        CHECK_EQ(graphics->sget(1, 0), 9);
    }
    SUBCASE("poking map"){
        vm->vm_poke(0x2000, 201);
        vm->vm_poke(0x2003, 11);

        CHECK_EQ(graphics->mget(0, 0), 201);
        CHECK_EQ(graphics->mget(3, 0), 11);
    }
    SUBCASE("poking sprite flags"){
        //39: 0010 0111
        vm->vm_poke(0x3000, 39);

        CHECK_EQ(graphics->fget(0), 39);
        CHECK_EQ(graphics->fget(0, 0), true);
        CHECK_EQ(graphics->fget(0, 3), false);
    }
    SUBCASE("poking music"){
        //78: 0100 1110
        vm->vm_poke(0x3100, 78);

        CHECK_EQ(memory->songs[0].getSfx0(), 78);
        CHECK_EQ(memory->songs[0].getStart(), 0);
    }
    SUBCASE("poking sfx"){
        //97: 0110 0001
        //key is first 6 bits: 10 0001 : 33
        //waveform is next 3: (0) 01 : 1
        vm->vm_poke(0x3200, 97);

        CHECK_EQ(memory->sfx[0].notes[0].getKey(), 33);
        CHECK_EQ(memory->sfx[0].notes[0].getWaveform(), 1);
    }
    SUBCASE("poking general use ram"){
        vm->vm_poke(0x4300, 215);

        CHECK_EQ(memory->generalUseRam[0], 215);
    }
    SUBCASE("setting cart data"){
        vm->vm_cartdata("dummy");
        vm->vm_dset(13, 56);

        CHECK_EQ(vm->vm_dget(13), (fix32)56);
    }
    SUBCASE("poking cart data"){
        //need to poke after cartdata is called to set the current key, otherwise it will get wiped
        vm->vm_cartdata("dummy");
        vm->vm_poke(0x5e02, 56);

        CHECK_EQ(memory->cartData[2], 56);
        CHECK_EQ(vm->vm_dget(0), (fix32)56);
    }
    SUBCASE("poking and peeking cart data"){
        vm->vm_cartdata("dummy");
        vm->vm_poke4(0x5e80, (fix32)133);

        CHECK_EQ(vm->vm_peek4(0x5e80), (fix32)133);
        CHECK_EQ(vm->vm_dget(32), (fix32)133);
    }
    SUBCASE("poking draw palette data"){
        //21 : 0001 0101 (transparet: true) (color mapped 5)
        vm->vm_poke(0x5f02, 21);

        CHECK_EQ(memory->drawState.drawPaletteMap[2], 21);
        CHECK_EQ(graphics->getDrawPalMappedColor(2), 5);
        CHECK_EQ(graphics->isColorTransparent(2), true);
    }
    SUBCASE("poking clip data"){
        //7 : 0000 0111
        vm->vm_poke(0x5f21, 89);

        CHECK_EQ(memory->drawState.clip_yb, 89);
    }
    SUBCASE("poking unknown ram at 0x5f24"){
        //7 : 0000 0111
        vm->vm_poke(0x5f24, 254);

        CHECK_EQ(memory->drawState.unknown05f24, 254);
    }
    SUBCASE("poking color"){
        vm->vm_poke(0x5f25, 12);

        CHECK_EQ(memory->drawState.color, 12);
    }
    SUBCASE("poking text cursor"){
        vm->vm_poke(0x5f26, 74);

        CHECK_EQ(memory->drawState.text_x, 74);
    }
    SUBCASE("poking camera position"){
        vm->vm_poke2(0x5f2a, -72);

        CHECK_EQ(memory->drawState.camera_y, -72);
    }
    SUBCASE("poking draw mode"){
        vm->vm_poke(0x5f2c, 2);

        CHECK_EQ(memory->drawState.drawMode, 2);
    }
    SUBCASE("poking dev kit mode"){
        vm->vm_poke(0x5f2d, 2);

        CHECK_EQ(memory->drawState.devkitMode, 2);
    }
    SUBCASE("poking persist palette"){
        vm->vm_poke(0x5f2e, 1);

        CHECK_EQ(memory->drawState.persistPalette, 1);
    }
    SUBCASE("poking sound pause state"){
        vm->vm_poke(0x5f2f, 4);

        CHECK_EQ(memory->drawState.soundPauseState, 4);
    }
    SUBCASE("poking suppress pause"){
        vm->vm_poke(0x5f30, 1);

        CHECK_EQ(memory->drawState.suppressPause, 1);
    }
    SUBCASE("poking fill pattern"){
        vm->vm_poke(0x5f31, 24);

        CHECK_EQ(memory->drawState.fillPattern[0], 24);
    }
    SUBCASE("poking fill pattern transparency bit"){
        vm->vm_poke(0x5f33, 1);

        CHECK_EQ(memory->drawState.fillPatternTransparencyBit, 1);
    }
    SUBCASE("poking color setting flag"){
        /*
-- bit  0x1000.0000 means the non-colour bits should be observed
-- bit  0x0100.0000 transparency bit
-- bits 0x00FF.0000 are the usual colour bits
-- bits 0x0000.FFFF are interpreted as the fill pattern
        */
        vm->vm_poke(0x5f34, 36);

        CHECK_EQ(memory->drawState.colorSettingFlag, 36);
    }
    SUBCASE("poking line invalid"){
        vm->vm_poke(0x5f35, 1);

        CHECK_EQ(memory->drawState.lineInvalid, 1);
    }
    SUBCASE("poking tline width"){
        vm->vm_poke(0x5f38, 65);

        CHECK_EQ(memory->drawState.tlineMapWidth, 65);
    }
    SUBCASE("poking tline height"){
        vm->vm_poke(0x5f39, 66);

        CHECK_EQ(memory->drawState.tlineMapHeight, 66);
    }
    SUBCASE("poking tline x"){
        vm->vm_poke(0x5f3a, 67);

        CHECK_EQ(memory->drawState.tlineMapXOffset, 67);
    }
    SUBCASE("poking tline y"){
        vm->vm_poke(0x5f3b, 68);

        CHECK_EQ(memory->drawState.tlineMapYOffset, 68);
    }
    SUBCASE("poking line x"){
        vm->vm_poke2(0x5f3c, -3);

        CHECK_EQ(memory->drawState.line_x, -3);
    }
    SUBCASE("poking line y"){
        vm->vm_poke2(0x5f3e, 262);

        CHECK_EQ(memory->drawState.line_y, 262);
    }
    SUBCASE("poking audio hardware state half rate") {
        vm->vm_poke(0x5f40, 3);

        CHECK_EQ(memory->hwState.half_rate, 3);
    }
    SUBCASE("poking audio hardware state distort") {
        vm->vm_poke(0x5f42, 5);

        CHECK_EQ(memory->hwState.distort, 5);
    }
    SUBCASE("poking rng state") {
        //rng gets seeded, we need to zero it out to test this easier
        memory->hwState.rngState[0] = 0;
        vm->vm_poke(0x5f44, 20);

        CHECK_EQ(memory->hwState.rngState[0], 20);
    }
    SUBCASE("poking button state doesn't affect input") {
        //0000 1010
        vm->vm_poke(0x5f4c, 10);

        CHECK_EQ(memory->hwState.buttonStates[0], 10);
        CHECK_EQ(input->btn(), 0);
    }
    SUBCASE("poking print attributes") {
        vm->vm_poke(0x5f58, 53);

        CHECK_EQ(memory->hwState.printAttributes, 53);
    }
    SUBCASE("poking btnp repeat delay") {
        vm->vm_poke(0x5f5c, 10);

        CHECK_EQ(memory->hwState.btnpRepeatDelay, 10);
    }
    SUBCASE("poking btnp repeat interval") {
        vm->vm_poke(0x5f5d, 25);

        CHECK_EQ(memory->hwState.btnpRepeatInterval, 25);
    }
    SUBCASE("poking color bitmask") {
        vm->vm_poke(0x5f5e, 42);

        CHECK_EQ(memory->hwState.colorBitmask, 42);
    }
    SUBCASE("poking alternate palette flag") {
        vm->vm_poke(0x5f5f, 10);

        CHECK_EQ(memory->hwState.alternatePaletteFlag, 10);
    }
    SUBCASE("poking alternate palette map") {
        vm->vm_poke(0x5f60, 11);

        CHECK_EQ(memory->hwState.alternatePaletteMap[0], 11);
    }
    SUBCASE("poking alternate palette map") {
        vm->vm_poke(0x5f70, 7);

        CHECK_EQ(memory->hwState.alternatePaletteScreenLineBitfield[0], 7);
    }
    SUBCASE("poking gpio pins") {
        vm->vm_poke(0x5f80, 192);

        CHECK_EQ(memory->hwState.gpioPins[0], 192);
    }
    SUBCASE("poking screen data (first two pixels)") {
        //195: 1100 0011 (left pixel 3, right pixel 12)
        vm->vm_poke(0x6000, 195);

        CHECK_EQ(memory->screenBuffer[0], 195);
        CHECK_EQ(graphics->pget(0, 0), 3);
        CHECK_EQ(graphics->pget(1, 0), 12);
    }
    SUBCASE("poking screen data (last two pixels)") {
        //210: 1101 0010
        vm->vm_poke(0x7fff, 210);

        CHECK_EQ(memory->screenBuffer[8191], 210);
        CHECK_EQ(graphics->pget(126, 127), 2);
        CHECK_EQ(graphics->pget(127, 127), 13);
    }
    SUBCASE("poking user data (first byte)") {
        vm->vm_poke(0x8000, 129);

        CHECK_EQ(memory->data[0x8000], 129);
        CHECK_EQ(memory->userData[0], 129);
    }
    SUBCASE("poking user data (last byte)") {
        vm->vm_poke(0xffff, 211);

        CHECK_EQ(memory->data[0xffff], 211);
        CHECK_EQ(memory->userData[32767], 211);
    }
    SUBCASE("Loading cart copies cart rom to memory") {
        vm->LoadCart("cartparsetest.p8.png");

        SUBCASE("Gfx data is populated") {
            CHECK(memory->spriteSheetData[0] == 255);
            CHECK(memory->spriteSheetData[1] == 1);
            CHECK(memory->spriteSheetData[2] == 2);
            CHECK(memory->spriteSheetData[3] == 3);
        }
        SUBCASE("Sprite flags is populated") {
            CHECK(memory->spriteFlags[0] == 0);
            CHECK(memory->spriteFlags[1] == 1);
        }
        SUBCASE("Map data is populated") {
            CHECK(memory->mapData[0] == 1);
            CHECK(memory->mapData[1] == 0);
        }
        SUBCASE("Sfx data is populated") {
            CHECK(memory->sfx[0].data[0] == 13);
            CHECK(memory->sfx[0].filters == 0);
            CHECK(memory->sfx[0].loopRangeEnd == 0);
            CHECK(memory->sfx[0].loopRangeEnd == 0);
            CHECK(memory->sfx[0].speed == 29);

            CHECK(memory->sfx[0].notes[0].getWaveform() == 0);
            CHECK(memory->sfx[0].notes[0].getEffect() == 0);
            CHECK(memory->sfx[0].notes[0].getKey() == 13);
            CHECK(memory->sfx[0].notes[0].getVolume() == 3);
            CHECK(memory->sfx[0].notes[0].data[0] == 13);
            CHECK(memory->sfx[0].notes[0].data[1] == 6);
        }
        SUBCASE("Music data is populated") {
            CHECK(memory->songs[0].getSfx0() == 1);
            CHECK(memory->songs[0].getStart() == 0);
            CHECK(memory->songs[0].getSfx1() == 66);
            CHECK(memory->songs[0].getLoop() == 0);
            CHECK(memory->songs[0].getSfx2() == 67);
            CHECK(memory->songs[0].getStop() == 0);
            CHECK(memory->songs[0].getSfx3() == 68);
            CHECK(memory->songs[0].getMode() == 0);
        }
    }
    SUBCASE("reload writes cart rom over changes") {
        vm->LoadCart("cartparsetest.p8.png");

        graphics->sset(0, 0, 4);
        graphics->fset(0, 3);
        graphics->mset(0, 0, 10);

        vm->vm_reload(0, 0, 0x4300, "");

        CHECK_EQ(graphics->sget(0, 0), 15);
        CHECK_EQ(graphics->fget(0), 0);
        CHECK_EQ(graphics->mget(0, 0), 1);
    }
    SUBCASE("memset sets memory") {
        vm->vm_memset(0x3000, 13, 4);

        CHECK_EQ(graphics->fget(0), 13);
        CHECK_EQ(graphics->fget(3), 13);
    }
    SUBCASE("memcpy copies memory") {
        vm->LoadCart("cartparsetest.p8.png");
        vm->vm_memcpy(0x3000, 0, 4);

        CHECK_EQ(memory->spriteSheetData[1], 1);
    }
    SUBCASE("dget before setting cart data is allowed for backward compat") {
        vm->vm_dset(34, 1925);

        CHECK_EQ(vm->vm_dget(34), (fix32)1925);
    }
    SUBCASE("dget after setting cart data key stores value") {
        vm->vm_cartdata("uniquekey");
        vm->vm_dset(34, 1923);

        CHECK_EQ(vm->vm_dget(34), (fix32)1923);
    }
    SUBCASE("pico driller style input"){
        vm->LoadCart("drillerinputtest.p8");
        //this loads the cart + glue code into a coroutine, but does not execute anything yet
        //should probably get renamed. Same as typing LOAD() in pico 8
        vm->vm_run(); 
        vm->Step(); //this will call the cart code, init, and update once
        //30 fps game loop requires 1 step to update and update buttons, and another to draw

        SUBCASE("initial state"){
            bool btnbits = vm->ExecuteLua(
                "function btnbitsinitialtest()\n"
                " return btnbits == 0\n"
                "end\n",
                "btnbitsinitialtest");

            CHECK(btnbits);
        }

        SUBCASE("no buttons gives 0"){
            vm->Step();
            bool btnbits = vm->ExecuteLua(
                "function btnbitstest0()\n"
                " return btnbits == 0\n"
                "end\n",
                "btnbitstest0");

            CHECK(btnbits);
        }
        SUBCASE("left pushed returns 1"){
            stubHost->stubInput(1, 1);
            //requires two loops to ensure the button state is updated on 30 fps game
            vm->Step();
            vm->Step();
            bool btnbits = vm->ExecuteLua(
                "function btnbitstest1()\n"
                " return btnbits == 1\n"
                "end\n",
                "btnbitstest1");

            CHECK(btnbits);
        }
        SUBCASE("right pushed returns 2"){
            stubHost->stubInput(2, 2);
            //requires two loops to ensure the button state is updated on 30 fps game
            vm->Step();
            vm->Step();
            bool btnbits = vm->ExecuteLua(
                "function btnbitstest2()\n"
                " return btnbits == 2\n"
                "end\n",
                "btnbitstest2");

            CHECK(btnbits);
        }
        SUBCASE("right pushed detected by band op"){
            stubHost->stubInput(2, 2);
            //requires two loops to ensure the button state is updated on 30 fps game
            vm->Step();
            vm->Step();
            bool btnbits = vm->ExecuteLua(
                "function rightbandtest()\n"
                " return rightband == 2\n"
                "end\n",
                "rightbandtest");

            CHECK(btnbits);
        }
        vm->CloseCart();
    }

    SUBCASE("emoji button variables are available in sandbox"){
        vm->LoadCart("emojibuttons.p8");
        vm->vm_run();
        vm->Step();

        SUBCASE("emoji button variables resolve to correct numeric values"){
            // Test that ⬅️ = 0, ➡️ = 1, ⬆️ = 2, ⬇️ = 3, 🅾️ = 4, ❎ = 5
            bool left_correct = vm->ExecuteLua(
                "function test_left_val()\n"
                " return left_val == 0\n"
                "end\n",
                "test_left_val");
            CHECK(left_correct);

            bool right_correct = vm->ExecuteLua(
                "function test_right_val()\n"
                " return right_val == 1\n"
                "end\n",
                "test_right_val");
            CHECK(right_correct);

            bool up_correct = vm->ExecuteLua(
                "function test_up_val()\n"
                " return up_val == 2\n"
                "end\n",
                "test_up_val");
            CHECK(up_correct);

            bool down_correct = vm->ExecuteLua(
                "function test_down_val()\n"
                " return down_val == 3\n"
                "end\n",
                "test_down_val");
            CHECK(down_correct);

            bool o_correct = vm->ExecuteLua(
                "function test_o_val()\n"
                " return o_val == 4\n"
                "end\n",
                "test_o_val");
            CHECK(o_correct);

            bool x_correct = vm->ExecuteLua(
                "function test_x_val()\n"
                " return x_val == 5\n"
                "end\n",
                "test_x_val");
            CHECK(x_correct);
        }

        SUBCASE("btn with emoji argument checks correct button"){
            // Press O button (bit 4 = 16) and verify btn(🅾️) returns true but btn(❎) returns false
            stubHost->stubInput(16, 16); // O button pressed
            vm->Step();
            vm->Step();

            bool o_pressed = vm->ExecuteLua(
                "function test_btn_o()\n"
                " return btn_o == true\n"
                "end\n",
                "test_btn_o");
            CHECK(o_pressed);

            bool x_not_pressed = vm->ExecuteLua(
                "function test_btn_x_not()\n"
                " return btn_x == false\n"
                "end\n",
                "test_btn_x_not");
            CHECK(x_not_pressed);

            bool left_not_pressed = vm->ExecuteLua(
                "function test_btn_left_not()\n"
                " return btn_left == false\n"
                "end\n",
                "test_btn_left_not");
            CHECK(left_not_pressed);
        }

        SUBCASE("left button does not trigger O or X button checks"){
            // Press left button (bit 0 = 1) and verify btn(🅾️) and btn(❎) return false
            stubHost->stubInput(1, 1); // Left button pressed
            vm->Step();
            vm->Step();

            bool left_pressed = vm->ExecuteLua(
                "function test_left_pressed()\n"
                " return btn_left == true\n"
                "end\n",
                "test_left_pressed");
            CHECK(left_pressed);

            bool o_not_pressed = vm->ExecuteLua(
                "function test_o_not_pressed()\n"
                " return btn_o == false\n"
                "end\n",
                "test_o_not_pressed");
            CHECK(o_not_pressed);

            bool x_not_pressed = vm->ExecuteLua(
                "function test_x_not_pressed()\n"
                " return btn_x == false\n"
                "end\n",
                "test_x_not_pressed");
            CHECK(x_not_pressed);
        }

        vm->CloseCart();
    }

    SUBCASE("togglepausemenu resets and restores draw state") {
        graphics->pal(10, 12, 0);
        graphics->fillp(25);
        graphics->clip(11, 12, 21, 22);
        graphics->camera(1, 2);
        graphics->color(3);

        SUBCASE("togglepausemenu resets draw state"){
            vm->togglePauseMenu();
            
            CHECK_EQ(10, graphics->getDrawPalMappedColor(10));

            CHECK_EQ(0, memory->drawState.fillPattern[0]);

            CHECK_EQ(0, memory->drawState.clip_xb);
            CHECK_EQ(0, memory->drawState.clip_yb);
            CHECK_EQ(128, memory->drawState.clip_xe);
            CHECK_EQ(128, memory->drawState.clip_ye);

            CHECK_EQ(0, memory->drawState.camera_x);
            CHECK_EQ(0, memory->drawState.camera_y);

            CHECK_EQ(6, memory->drawState.color);
        }
        SUBCASE("togglepausemenu second time restores draw state"){
            vm->togglePauseMenu();
            vm->togglePauseMenu();
            
            CHECK_EQ(12, graphics->getDrawPalMappedColor(10));

            CHECK_EQ(25, memory->drawState.fillPattern[0]);

            CHECK_EQ(11, memory->drawState.clip_xb);
            CHECK_EQ(12, memory->drawState.clip_yb);
            CHECK_EQ(32, memory->drawState.clip_xe);
            CHECK_EQ(34, memory->drawState.clip_ye);

            CHECK_EQ(1, memory->drawState.camera_x);
            CHECK_EQ(2, memory->drawState.camera_y);

            CHECK_EQ(3, memory->drawState.color);
        }
    }

    SUBCASE("getSerializedCartData for all zeroes"){
        vm->vm_cartdata("serializeTest");
        for(int i = 0; i < 256; i++) {
            memory->cartData[i] = 0;
        }

        auto result = vm->getSerializedCartData();

        std::string expected = 
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n";

        CHECK_EQ(expected, result);
    }
    SUBCASE("getSerializedCartData with 0-255"){
        vm->vm_cartdata("serializeTest");
        for(int i = 0; i < 256; i++) {
            memory->cartData[i] = (uint8_t)i;
        }

        auto result = vm->getSerializedCartData();

        std::string expected = 
            "03020100070605040b0a09080f0e0d0c13121110171615141b1a19181f1e1d1c\n"
            "23222120272625242b2a29282f2e2d2c33323130373635343b3a39383f3e3d3c\n"
            "43424140474645444b4a49484f4e4d4c53525150575655545b5a59585f5e5d5c\n"
            "63626160676665646b6a69686f6e6d6c73727170777675747b7a79787f7e7d7c\n"
            "83828180878685848b8a89888f8e8d8c93929190979695949b9a99989f9e9d9c\n"
            "a3a2a1a0a7a6a5a4abaaa9a8afaeadacb3b2b1b0b7b6b5b4bbbab9b8bfbebdbc\n"
            "c3c2c1c0c7c6c5c4cbcac9c8cfcecdccd3d2d1d0d7d6d5d4dbdad9d8dfdedddc\n"
            "e3e2e1e0e7e6e5e4ebeae9e8efeeedecf3f2f1f0f7f6f5f4fbfaf9f8fffefdfc\n";

        CHECK_EQ(expected, result);
    }
    SUBCASE("deserializeCartDataToMemory for all zeroes"){
        vm->vm_cartdata("serializeTest");
        for(int i = 0; i < 256; i++) {
            memory->cartData[i] = 1;
        }

        std::string allZeroes = 
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n";

        vm->deserializeCartDataToMemory(allZeroes);

        bool matches = true;
        for(int i = 0; i < 256; i++) {
            matches &= memory->cartData[i] == 0;
        }

        CHECK(matches);
    }
    SUBCASE("deserializeCartDataToMemory with 0-255"){
        vm->vm_cartdata("serializeTest");
        for(int i = 0; i < 256; i++) {
            memory->cartData[i] = 1;
        }

        std::string values = 
            "03020100070605040b0a09080f0e0d0c13121110171615141b1a19181f1e1d1c\n"
            "23222120272625242b2a29282f2e2d2c33323130373635343b3a39383f3e3d3c\n"
            "43424140474645444b4a49484f4e4d4c53525150575655545b5a59585f5e5d5c\n"
            "63626160676665646b6a69686f6e6d6c73727170777675747b7a79787f7e7d7c\n"
            "83828180878685848b8a89888f8e8d8c93929190979695949b9a99989f9e9d9c\n"
            "a3a2a1a0a7a6a5a4abaaa9a8afaeadacb3b2b1b0b7b6b5b4bbbab9b8bfbebdbc\n"
            "c3c2c1c0c7c6c5c4cbcac9c8cfcecdccd3d2d1d0d7d6d5d4dbdad9d8dfdedddc\n"
            "e3e2e1e0e7e6e5e4ebeae9e8efeeedecf3f2f1f0f7f6f5f4fbfaf9f8fffefdfc\n";

        vm->deserializeCartDataToMemory(values);

        bool matches = true;
        for(int i = 0; i < 256; i++) {
            matches &= memory->cartData[i] == i;
        }

        CHECK(matches);
    }
    SUBCASE("dset then getSerializedCartData returns correct values"){
        vm->vm_cartdata("serializeTest");
        vm->vm_dset(32, 128);
        vm->vm_dset(0, 1);
        vm->vm_dset(1, 2);

        auto actual = vm->getSerializedCartData();

        std::string expected = 
            "0001000000020000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0080000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n";

        CHECK_EQ(expected, actual);
    }
    SUBCASE("dset then getSerializedCartData with negatives returns correct values"){
        vm->vm_cartdata("serializeTest");
        vm->vm_dset(0, -1);
	    vm->vm_dset(1, 1);
	    vm->vm_dset(2, 32767);
	    vm->vm_dset(3, -32768);

        auto actual = vm->getSerializedCartData();

        std::string expected = 
            "ffff0000000100007fff00008000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n";

        CHECK_EQ(expected, actual);
    }
    SUBCASE("multiple cartdata keys can be used (up to 4)"){
        vm->vm_cartdata("key1");
        vm->vm_dset(0, 100);
        vm->vm_cartdata("key2");
        vm->vm_cartdata("key3");
        vm->vm_cartdata("key4");
        vm->vm_dset(0, 400);

        CHECK_EQ(vm->vm_dget(0), (fix32)400);
        
        vm->vm_cartdata("key2");
        CHECK_EQ(vm->vm_dget(0), (fix32)0);
        
        vm->vm_dset(0, 200);
        CHECK_EQ(vm->vm_dget(0), (fix32)200);
        
        vm->vm_cartdata("key1");
        CHECK_EQ(vm->vm_dget(0), (fix32)100);
    }
    SUBCASE("error when trying to use more than 4 cartdata keys"){
        vm->vm_cartdata("key1");
        vm->vm_cartdata("key2");
        vm->vm_cartdata("key3");
        vm->vm_cartdata("key4");
        
        // 5th key should fail
        CHECK_FALSE(vm->vm_cartdata("key5"));
        CHECK_EQ(vm->GetBiosError(), "too many cart data keys (max 4)");
    }
    SUBCASE("switching between different cartdata keys works correctly"){
        vm->vm_cartdata("save1");
        vm->vm_dset(0, 111);
        vm->vm_dset(1, 222);
        
        vm->vm_cartdata("save2");
        vm->vm_dset(0, 333);
        vm->vm_dset(1, 444);
        
        vm->vm_cartdata("save1");
        CHECK_EQ(vm->vm_dget(0), (fix32)111);
        CHECK_EQ(vm->vm_dget(1), (fix32)222);
        
        vm->vm_cartdata("save2");
        CHECK_EQ(vm->vm_dget(0), (fix32)333);
        CHECK_EQ(vm->vm_dget(1), (fix32)444);
    }
    SUBCASE("reusing same cartdata key multiple times works"){
        // Use the same key multiple times - should work fine
        vm->vm_cartdata("sharedkey");
        vm->vm_dset(0, 555);
        
        vm->vm_cartdata("sharedkey");
        CHECK_EQ(vm->vm_dget(0), (fix32)555);
        
        vm->vm_dset(1, 666);
        
        vm->vm_cartdata("sharedkey");
        CHECK_EQ(vm->vm_dget(0), (fix32)555);
        CHECK_EQ(vm->vm_dget(1), (fix32)666);
    }
    SUBCASE("backward compatibility - single key usage still works"){
        vm->vm_cartdata("singlekey");
        vm->vm_dset(0, 777);
        vm->vm_dset(1, 888);
        
        CHECK_EQ(vm->vm_dget(0), (fix32)777);
        CHECK_EQ(vm->vm_dget(1), (fix32)888);
        
        vm->vm_cartdata("singlekey");
        CHECK_EQ(vm->vm_dget(0), (fix32)777);
        CHECK_EQ(vm->vm_dget(1), (fix32)888);
    }
    SUBCASE("current active key is tracked correctly for serialization"){
        vm->vm_cartdata("active1");
        vm->vm_dset(0, 999);
        vm->vm_dset(1, 1111);
        
        vm->vm_cartdata("active2");
        vm->vm_dset(0, 2222);
        vm->vm_dset(1, 3333);
        
        vm->vm_cartdata("active1");
        CHECK_EQ(vm->vm_dget(0), (fix32)999);
        CHECK_EQ(vm->vm_dget(1), (fix32)1111);

        vm->vm_dset(0, 4444);
        vm->vm_dset(1, 5555);
        
        auto serialized = vm->getSerializedCartData();
        
        // 4444 = 0x115C, 5555 = 0x15B3 (in little-endian format)
        std::string expected = 
            "115c000015b30000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n";
        
        CHECK_EQ(expected, serialized);
    }
    SUBCASE("deserializeCartDataToMemory with negative ints"){
        vm->vm_cartdata("serializeTest");
        for(int i = 0; i < 256; i++) {
            memory->cartData[i] = 0;
        }

        std::string values = 
            "ffff0000000100007fff00008000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n"
            "0000000000000000000000000000000000000000000000000000000000000000\n";

        vm->deserializeCartDataToMemory(values);

        CHECK_EQ(vm->vm_dget(0), (fix32)-1);
        CHECK_EQ(vm->vm_dget(1), (fix32)1);
        CHECK_EQ(vm->vm_dget(2), (fix32)32767);
        CHECK_EQ(vm->vm_dget(3), (fix32)-32768);
    }
    SUBCASE("SFX Note getters match expected values"){
        memory->sfx[0].notes[0].data[0] = 205;
        memory->sfx[0].notes[0].data[1] = 233;

        CHECK(memory->sfx[0].notes[0].getWaveform() == 7);
        CHECK(memory->sfx[0].notes[0].getEffect() == 6);
        CHECK(memory->sfx[0].notes[0].getKey() == 13);
        CHECK(memory->sfx[0].notes[0].getVolume() == 4);
        CHECK(memory->sfx[0].notes[0].getCustom() == 1);
    }
    SUBCASE("SFX Note settiers set correct values"){
        memory->sfx[0].notes[0].setWaveform(7);
        memory->sfx[0].notes[0].setEffect(6);
        memory->sfx[0].notes[0].setKey(13);
        memory->sfx[0].notes[0].setVolume(4);
        memory->sfx[0].notes[0].setCustom(1);

        CHECK(memory->sfx[0].notes[0].data[0] == 205);
        CHECK(memory->sfx[0].notes[0].data[1] == 233);
    }
    SUBCASE("cartlist gets sorted"){
        std::vector<std::string> vec = { "Qcart.p8", "Acart.p8", "Zcart.p8.png", "Jcart.p8.png" };
        vm->SetCartList(vec);
        auto sorted = vm->GetCartList();

        CHECK_EQ("Acart.p8", sorted[0]);
        CHECK_EQ("Jcart.p8.png", sorted[1]);
        CHECK_EQ("Qcart.p8", sorted[2]);
        CHECK_EQ("Zcart.p8.png", sorted[3]);
    }
    SUBCASE("reset sets hw and draw state back to defaults"){
        graphics->pal(4, 5, 0);
        graphics->color(14);

        memory->hwState.widthOfTheMap = 17;
        memory->hwState.alternatePaletteFlag = 2;

        vm->vm_reset();

        CHECK_EQ(128, memory->hwState.widthOfTheMap);
        CHECK_EQ(6, memory->drawState.color);
        CHECK_EQ(4, graphics->getDrawPalMappedColor(4));
        CHECK_EQ(0, memory->hwState.alternatePaletteFlag);
    }
    SUBCASE("pause menu - initial state is not paused") {
        CHECK(vm->IsPaused() == false);
    }
    SUBCASE("pause menu - togglePauseMenu toggles state") {
        CHECK(vm->IsPaused() == false);
        vm->togglePauseMenu();
        CHECK(vm->IsPaused() == true);
        vm->togglePauseMenu();
        CHECK(vm->IsPaused() == false);
    }
    SUBCASE("picoluaapi handles negative colors correctly"){
        SUBCASE("pset negative number gets set correctly"){
            vm->LoadCart("cartparsetest.p8");

            vm->vm_run(); 
            vm->Step();

            bool result = vm->ExecuteLua(
                "function psetnegativetest()\n"
                " pset(0, 0, -1)\n"
                " return pget(0, 0) == 15\n"
                "end\n",
                "psetnegativetest");

            CHECK(result);

        }
        SUBCASE("pal negative number gets set correctly"){
            vm->LoadCart("cartpalnegativetest.p8");

            vm->vm_run(); 
            vm->Step();


            bool result = vm->ExecuteLua(
                "function palnegativetest()\n"
                " pal(0, -1, 0)\n"
                " pset(0, 0, 0)\n"
                " return pget(0, 0) == 15\n"
                "end\n",
                "palnegativetest");

            CHECK(result);

        }
    }

    delete stubHost;
    delete graphics;
    delete input;
    delete audio;

    delete vm;

    delete memory;
}

TEST_CASE("a press surfacing only in the post-draw scan still reaches _update") {
    // Edge-triggered hosts (N64 joypad, console SDKs) report a press in
    // exactly one scan. The glue scans twice per 30fps cart frame -- once
    // before _update and once after _draw -- and an edge surfacing in the
    // post-draw scan used to be overwritten before the cart read it, eating
    // ~half of all real taps. Vm::update_buttons now buffers edges across
    // scans and delivers them on the consuming scan.
    PicoRam* memory = new PicoRam();
    memory->Reset();
    Audio* audio = new Audio(memory);
    std::string fontdata = get_font_data();
    Graphics* graphics = new Graphics(fontdata, memory);
    Input* input = new Input(memory);
    StubHost* stubHost = new StubHost();
    Vm* vm = new Vm(stubHost, memory, graphics, input, audio);

    vm->LoadCart("btnpedgetest.p8");
    vm->vm_run();
    stubHost->stubInput(0, 0);
    for (int i = 0; i < 4; i++) { vm->Step(); }

    // scans alternate consume, poll, consume, ... and between Steps the next
    // scan is always a consuming one, so entry 2 lands on the post-draw poll
    stubHost->stubInputScanQueue({
        {0x00, 0x00},  // consume scan: nothing yet
        {0x10, 0x10},  // post-draw poll: the O press edge surfaces here
        {0x00, 0x10},  // next consume scan: button now merely held
        {0x00, 0x10},  // following poll: still held
    });
    stubHost->stubInput(0, 0x10);
    for (int i = 0; i < 6; i++) { vm->Step(); }

    bool caughtOnce = vm->ExecuteLua(
        "function _qcaught()\n"
        " return caught == 1\n"
        "end\n", "_qcaught");
    CHECK(caughtOnce);

    vm->CloseCart();
    delete vm;
    delete stubHost;
    delete input;
    delete graphics;
    delete audio;
    delete memory;
}

TEST_CASE("load() with a breadcrumb wires up the pause-menu entry") {
    Host* host = new Host();
    Vm* vm = new Vm(host);

    vm->LoadCart("breadcrumb_a.p8");
    vm->vm_run();
    vm->Step(); // _init calls load("breadcrumb_b.p8", "back to a"); the
                // queued change is processed at the end of this Step
    vm->Step(); // first tick of cart B, which runs its top-level code

    SUBCASE("the target cart is now running") {
        CHECK_EQ(vm->CurrentCartFilename(), "carts/breadcrumb_b.p8");
        CHECK(vm->ExecuteLuaGlobal(luaCheck("__cart_sandbox.loaded_b")));
    }

    SUBCASE("the breadcrumb landed in the real global menu table") {
        // __addbreadcrumb lives outside the cart sandbox; running it there
        // used to fail with "attempt to call global (a nil value)"
        CHECK(vm->ExecuteLuaGlobal(
            luaCheck("__f08_menu_items[8][1] == 'back to a'")));
        CHECK(vm->ExecuteLuaGlobal(
            luaCheck("type(__f08_menu_items[8][2]) == 'function'")));
    }

    vm->CloseCart();
    delete vm;
    delete host;
}

// Measured against real PICO-8 0.2.7 (2026-07-28): count on a non-table
// returns nil, it does not raise. samurise's parens8 code depends on this.
TEST_CASE("count on a non-table returns nil") {
    Host* host = new Host();
    Vm* vm = new Vm(host);

    vm->LoadCart("cartparsetest.p8");
    vm->vm_run();
    vm->Step();

    bool ok = vm->ExecuteLua(
        "function counttest()\n"
        " return count(5) == nil and count('abc') == nil\n"
        "  and count(nil) == nil and count({1,2}) == 2\n"
        "end\n",
        "counttest");
    CHECK(ok);

    vm->CloseCart();
    delete vm;
    delete host;
}

// foreach used to compose all()'s closure iterator. Keep the direct-loop
// replacement pinned to the mutation behavior carts rely on: deleting the
// current item shifts the next item into the same slot, so it must not be
// skipped, while items appended by the callback are still visited.
TEST_CASE("foreach preserves PICO-8 list mutation semantics") {
    Host* host = new Host();
    Vm* vm = new Vm(host);

    vm->LoadCart("cartparsetest.p8");
    vm->vm_run();
    vm->Step();

    bool ok = vm->ExecuteLua(
        "function foreachtest()\n"
        " local src={1,2,3,4}\n"
        " local seen={}\n"
        " foreach(src,function(v)\n"
        "  add(seen,v)\n"
        "  if v==2 then del(src,v) end\n"
        "  if v==4 then add(src,5) end\n"
        " end)\n"
        " local replaced={1}\n"
        " local replaced_seen={}\n"
        " foreach(replaced,function(v)\n"
        "  add(replaced_seen,v)\n"
        "  if v==1 then replaced[1]='x' end\n"
        " end)\n"
        " local empty_calls=0\n"
        " foreach(nil,function() empty_calls+=1 end)\n"
        " foreach({},nil)\n"
        " return #seen==5 and seen[1]==1 and seen[2]==2\n"
        "  and seen[3]==3 and seen[4]==4 and seen[5]==5\n"
        "  and #replaced_seen==2 and replaced_seen[1]==1\n"
        "  and replaced_seen[2]=='x'\n"
        "  and empty_calls==0\n"
        "end\n",
        "foreachtest");
    CHECK(ok);

    vm->CloseCart();
    delete vm;
    delete host;
}

// snekburd's installer cart fills general-use memory (0x8000+, which
// PicoRam::Reset deliberately leaves alone across load()) and then jumps
// back to the hub with extcmd("breadcrumb"), which used to be a noop.
TEST_CASE("extcmd breadcrumb returns to the loading cart") {
    Host* host = new Host();
    Vm* vm = new Vm(host);

    vm->LoadCart("breadcrumb_ret_a.p8");
    vm->vm_run();
    vm->Step(); // a pokes 0x8000 and loads b
    vm->Step(); // b reads 0x8000, pokes 0x8001, extcmd("breadcrumb")
    vm->Step(); // back on a, whose guard sees 0x8000 already set

    CHECK_EQ(vm->CurrentCartFilename(), "carts/breadcrumb_ret_a.p8");
    CHECK_EQ(vm->vm_peek(0x8001), 8); // b saw a's poke across the load
    CHECK_EQ(vm->vm_peek(0x8000), 7); // and the round trip preserved it

    vm->CloseCart();
    delete vm;
    delete host;
}

// POOM's title cart dsets its control scheme and the game cart dgets it back,
// which real PICO-8 makes work by flushing cartdata to disk on every write. On
// a host that can't write, the game cart used to read zeros -- fire bound to
// button 0 meant turning left also fired.
TEST_CASE("cartdata survives a load() when the host cannot store it") {
    StubHost* host = new StubHost();
    host->stubReadOnlyCartData(true);
    Vm* vm = new Vm(host);

    vm->LoadCart("cartdata_hand_a.p8");
    vm->vm_run();
    vm->Step(); // a: cartdata + dset(35, 5), then load b
    vm->Step(); // b: cartdata + dget(35) -> 0x8000

    CHECK_EQ(vm->CurrentCartFilename(), "carts/cartdata_hand_b.p8");
    CHECK_EQ(vm->vm_peek(0x8000), 5);

    vm->CloseCart();
    delete vm;
    delete host;
}

// PICO-8's second button set (btn(i,1), keyboard SFED) is how carts like
// POOM bind extra actions; the N64 host maps the C buttons there.
TEST_CASE("player-2 buttons reach the cart") {
    StubHost* host = new StubHost();
    PicoRam* memory = new PicoRam();
    memory->Reset();
    Graphics* graphics = new Graphics(get_font_data(), memory);
    Input* input = new Input(memory);
    Audio* audio = new Audio(memory);
    Vm* vm = new Vm(host, memory, graphics, input, audio);

    vm->LoadCart("drillerinputtest.p8");
    vm->vm_run();
    vm->Step();

    host->stubInputP2(1 << 2, 1 << 2); // press+hold P2 up
    vm->Step();
    vm->Step();
    bool seen = vm->ExecuteLua(
        "function p2test()\n"
        " return btn(2,1) and not btn(2,0) and not btn(3,1)\n"
        "end\n",
        "p2test");
    CHECK(seen);

    host->stubInputP2(0, 0);
    // one extra frame: an edge scanned before the release is buffered in
    // _pendingKDown2 and delivered at the next consume scan
    for (int i = 0; i < 4; i++) vm->Step();
    bool released = vm->ExecuteLua(
        "function p2test2()\n"
        " return not btn(2,1) and not btnp(2,1)\n"
        "end\n",
        "p2test2");
    CHECK(released);

    vm->CloseCart();
    delete vm;
    delete input; delete graphics; delete audio; delete memory;
    delete host;
}

// The recovery path that motivated this: a cart that runs out of memory falls
// back to the menu, and the menu is a cart load like any other. If the dead
// cart's Lua heap is still held when that load allocates, the fallback is the
// allocation that fails -- and on N64 a failed `new` is fatal, so the console
// dies instead of showing the error it was on its way to display.
//
// Nothing in the cart-change path used to free that heap in time. The cart's
// globals are the __cart_sandbox table, the _ENV fallback keeps a second
// reference in the registry, and the suspended coroutine still holds the
// cart's locals; __z8_run_cart clears all three, but only once it is running,
// which is after the replacement Cart has been built.
TEST_CASE("switching carts gives the previous cart's Lua memory back") {
    Host* host = new Host();
    Vm* vm = new Vm(host);

    vm->LoadCart("memhog_a.p8");
    vm->vm_run();
    vm->Step(); // _init parks about 3MB in cart globals

    // collectgarbage returns KB. Confirm the hog is really there first, or
    // the check below would pass on a cart that never allocated anything.
    CHECK(vm->ExecuteLuaGlobal(luaCheck("collectgarbage('count') > 2048")));

    vm->LoadCart("memhog_b.p8");
    vm->vm_run();
    vm->Step();

    // What may remain is the interpreter, the PICO-8 glue and cart B: a few
    // hundred KB. Anything near the 3MB above means cart A is still resident.
    CHECK(vm->ExecuteLuaGlobal(luaCheck("collectgarbage('count') < 1024")));
    CHECK(vm->ExecuteLuaGlobal(luaCheck("__cart_sandbox.loaded_b")));

    vm->CloseCart();
    delete vm;
    delete host;
}

// The other half of the contract, and the one that is easy to get wrong in
// the comments: when the cart itself calls load(), its memory CANNOT come
// back at that moment. The calling cart is suspended in the C frame below
// CloseCart, so its coroutine is still a GC root (the main thread's stack
// holds it as the in-progress coresume argument) and so is its sandbox,
// through the _ENV upvalue of the function running there. Forcing a
// collection there would walk the whole heap and free none of it, which is
// why releaseCartLuaMemory declines. What must hold instead is that the
// memory comes back on the following tick, once the replacement coroutine is
// installed and the old one has run out.
TEST_CASE("a cart that load()s another gives its memory back a tick later") {
    Host* host = new Host();
    Vm* vm = new Vm(host);

    vm->LoadCart("memhog_c.p8");
    vm->vm_run();
    vm->Step(); // _init parks about 3MB, then calls load()

    CHECK(vm->ExecuteLuaGlobal(luaCheck("collectgarbage('count') > 2048")));

    vm->Step(); // the deferred collection runs here, before cart B's tick

    CHECK(vm->ExecuteLuaGlobal(luaCheck("collectgarbage('count') < 1024")));
    CHECK(vm->ExecuteLuaGlobal(luaCheck("__cart_sandbox.loaded_b")));

    vm->CloseCart();
    delete vm;
    delete host;
}

// A cart handed over as bytes rather than a filename -- an N64 direct-boot
// image (source/main.cpp) or a ROM from a libretro frontend -- used to leave
// the VM with nothing running when it failed to parse. That was survivable
// only because the previous cart's coroutine was still installed; once
// CloseCart started releasing it, __z8_tick had nothing to resume and
// returned -1 forever, which is a frozen screen with no error on it.
TEST_CASE("a corrupt in-memory cart falls back to the menu, not a frozen VM") {
    Host* host = new Host();
    Vm* vm = new Vm(host);

    unsigned char garbage[64];
    memset(garbage, 0xa5, sizeof(garbage));
    CHECK_FALSE(vm->LoadCart(garbage, sizeof(garbage), true));

    // The bios cart is what should be running, and it should still be
    // running several frames later rather than ticking on an empty VM.
    CHECK_EQ(vm->CurrentCartFilename(), "__FAKE08-DEFAULT.p8");
    vm->vm_run();
    for (int i = 0; i < 5; i++) {
        vm->Step();
    }
    CHECK(vm->ExecuteLuaGlobal(luaCheck("__z8_loop ~= nil")));
    CHECK(vm->ExecuteLuaGlobal(luaCheck("costatus(__z8_loop) ~= 'dead'")));

    vm->CloseCart();
    delete vm;
    delete host;
}

// main.cpp calls vm_run() unconditionally after the boot load, so a load that
// left no cart used to take the null pointer straight into lua_pushstring.
TEST_CASE("vm_run with no cart loaded returns instead of dereferencing null") {
    Host* host = new Host();
    Vm* vm = new Vm(host);

    vm->vm_run();

    CHECK_EQ(vm->CurrentCartFilename(), "");
    delete vm;
    delete host;
}
