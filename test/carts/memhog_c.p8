pico-8 cartridge // http://www.pico-8.com
version 43
__lua__
-- same hog as memhog_a, but this one hands over by calling load() itself.
-- that is the path where the memory CANNOT come back immediately: this cart
-- is still executing underneath the load, so its coroutine and its sandbox
-- are both still GC roots. it has to come back on the following tick.
hog = {}
function _init()
 local chunk = ""
 for i = 1, 12 do chunk = chunk .. chunk .. "0123456789abcdef" end
 for i = 1, 48 do hog[i] = chunk .. i end
 load("memhog_b.p8")
end
function _update() end
function _draw() end
__gfx__
