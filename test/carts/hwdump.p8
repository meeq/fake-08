pico-8 cartridge // http://www.pico-8.com
version 43
__lua__
-- hardware register byte-order probe
-- drives every multi-byte pico-8 register through the api, then dumps the
-- raw bytes of the mapped register space. run on real pico-8 and on fake-08
-- and diff: any difference is an engine bug, and a byte-swapped pair is an
-- endianness bug specifically.

function hex2(v) return sub(tostr(v,true),5,6) end

function dump(label,a0,a1)
 local s=""
 for a=a0,a1 do
  s=s..hex2(peek(a))
  if (a-a0)%16==15 then
   printh(label.." "..tostr(a-15,true).." "..s)
   s=""
  end
 end
end

-- 1. values a cart sets through the api, read back as bytes
camera(64,-3)
line(0,0,300,-2)
srand(12345)
clip(3,5,100,90)
color(9)
cursor(11,13)
fillp(0b0011010101101000)
pal(4,7)
palt(2,true)
poke(0x5f5e,0xa5)
poke(0x5f54,0x80) poke(0x5f55,0x60) poke(0x5f56,0x20) poke(0x5f57,128)

dump("api",0x5f00,0x5f7f)

-- 2. bytes a cart writes, read back through the api's own accessors
poke2(0x5f28,-1000) poke2(0x5f2a,777)
printh("cam "..tostr(peek2(0x5f28)).." "..tostr(peek2(0x5f2a)))
poke(0x5f28,0x11) poke(0x5f29,0x22)
printh("cam_bytes_11_22 -> "..tostr(peek2(0x5f28)))

poke4(0x5f44,1.5)
printh("rng4 "..tostr(peek4(0x5f44),true).." bytes "
 ..hex2(peek(0x5f44))..hex2(peek(0x5f45))..hex2(peek(0x5f46))..hex2(peek(0x5f47)))

poke2(0x5f3c,-9) poke2(0x5f3e,260)
printh("line "..tostr(peek2(0x5f3c)).." "..tostr(peek2(0x5f3e)))

-- 3. the same probe on general memory, which has no struct behind it
poke4(0x4300,-2.25)
printh("mem4 "..tostr(peek4(0x4300),true).." bytes "
 ..hex2(peek(0x4300))..hex2(peek(0x4301))..hex2(peek(0x4302))..hex2(peek(0x4303)))
poke2(0x4310,-1)
printh("mem2 "..tostr(peek2(0x4310)).." bytes "..hex2(peek(0x4310))..hex2(peek(0x4311)))

-- 4. rng determinism: same seed must give the same stream everywhere
srand(42)
local r=""
for i=1,6 do r=r..tostr(rnd(1000),true).." " end
printh("rnd "..r)

printh("hwdump done")

function _draw() cls() print("hwdump: see printh",4,60,7) end
__gfx__
