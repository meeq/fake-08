pico-8 cartridge // http://www.pico-8.com
version 29
__lua__
caught = 0
function _update()
 if btnp(4) then
  caught += 1
 end
end

function _draw()
 cls()
end
