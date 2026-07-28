pico-8 cartridge // http://www.pico-8.com
version 43
__lua__
poke(0x8001, peek(0x8000) + 1)
extcmd("breadcrumb")
function _update() end
__gfx__
