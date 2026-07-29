pico-8 cartridge // http://www.pico-8.com
version 43
__lua__
-- holds a few megabytes in cart globals and in a table the cart's coroutine
-- is still standing on. none of it may survive the switch to another cart:
-- it is reachable from the cart sandbox, from the registry copy of it, and
-- from the suspended __z8_loop, and a load clears none of those by itself.
hog = {}
function _init()
 local chunk = ""
 for i = 1, 12 do chunk = chunk .. chunk .. "0123456789abcdef" end
 for i = 1, 48 do hog[i] = chunk .. i end
end
function _update() end
function _draw() end
__gfx__
