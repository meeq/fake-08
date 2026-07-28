pico-8 cartridge // http://www.pico-8.com
version 43
__lua__
if peek(0x8000) == 0 then
 poke(0x8000, 7)
 load("breadcrumb_ret_b.p8", "back")
end
function _update() end
function _draw() end
__gfx__
