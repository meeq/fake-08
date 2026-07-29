#!/usr/bin/env python3
"""Build a CPODD cart bundle for games real PICO-8 cannot export.

PICO-8's own `export game.bin main.p8 extra.p8` is the preferred way to
make a bundle (its data.pod boots as-is), but it caps at 16 carts and
enforces the token limit -- POOM's 28-cart standalone tree fails both.
This writes the same container (FAKE-08's reader accepts .p8 text as
well as 32KB rom-image entries, and registers .lua entries so #include
resolves in-bundle): a 0x4c-byte CPODD header with the entry count at
0x2c, then per entry "CFIL" + u32 zero + u32 size + name[64] + content.

Usage: mkpod.py out.pod boot.p8 [more.p8 | file.lua | file.p8.png ...]
The first .p8 argument is the boot cart.

.p8.png entries are converted to the 32KB rom image they hide, keeping
their filename. PICO-8's own exports already carry rom images; ours
carried the PNG, and the device then ran lodepng on it -- see
png_to_rom() for what that cost.
"""

import sys
import zlib
from pathlib import Path


def fnv1a(data: bytes) -> int:
    h = 2166136261
    for b in data:
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


def unfilter(raw: bytes, width: int, height: int) -> bytes:
    """Undo the PNG per-scanline filters for 8-bit RGBA, no interlace."""
    stride = width * 4
    out = bytearray()
    prev = bytes(stride)
    pos = 0
    for _ in range(height):
        ft = raw[pos]
        pos += 1
        line = bytearray(raw[pos:pos + stride])
        pos += stride
        if ft == 1:
            for i in range(4, stride):
                line[i] = (line[i] + line[i - 4]) & 0xFF
        elif ft == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 0xFF
        elif ft == 3:
            for i in range(stride):
                a = line[i - 4] if i >= 4 else 0
                line[i] = (line[i] + ((a + prev[i]) >> 1)) & 0xFF
        elif ft == 4:
            for i in range(stride):
                a = line[i - 4] if i >= 4 else 0
                c = prev[i - 4] if i >= 4 else 0
                b = prev[i]
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                line[i] = (line[i] + pr) & 0xFF
        elif ft != 0:
            raise SystemExit(f"unsupported PNG filter type {ft}")
        out += line
        prev = line
    return bytes(out)


def png_to_rom(data: bytes) -> bytes:
    """Extract the cart rom PICO-8 hides in a .p8.png's low colour bits.

    One rom byte per pixel: (a & 3) << 6 | (r & 3) << 4 | (g & 3) << 2 |
    (b & 3), which is exactly what Cart::loadCartFromPng reads back. Doing
    it here means the device never has to. Measured on N64: a cold
    reload() from a .p8.png source costs 85.8ms, against 4.3ms from the
    same cart as a rom image -- the PNG decode is 95% of it, and a
    multi-cart game pays that per call while streaming level data.

    Cart PNGs are always 160x205 8-bit RGBA and non-interlaced. Anything
    else is not a cart, so refuse it rather than guess.
    """
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise SystemExit("not a PNG")
    pos = 8
    width = height = 0
    idat = bytearray()
    while pos + 8 <= len(data):
        length = int.from_bytes(data[pos:pos + 4], "big")
        kind = data[pos + 4:pos + 8]
        body = data[pos + 8:pos + 8 + length]
        pos += 12 + length  # length + type + body + crc
        if kind == b"IHDR":
            width = int.from_bytes(body[0:4], "big")
            height = int.from_bytes(body[4:8], "big")
            depth, colour, _, _, interlace = body[8:13]
            if (depth, colour, interlace) != (8, 6, 0):
                raise SystemExit(
                    f"not an 8-bit RGBA non-interlaced PNG: "
                    f"depth {depth} colour {colour} interlace {interlace}")
        elif kind == b"IDAT":
            idat += body
        elif kind == b"IEND":
            break
    px = unfilter(zlib.decompress(bytes(idat)), width, height)
    rom = bytes(((px[i + 3] & 3) << 6) | ((px[i] & 3) << 4) |
                ((px[i + 1] & 3) << 2) | (px[i + 2] & 3)
                for i in range(0, len(px), 4))
    if len(rom) not in (0x8000, 0x8020):
        raise SystemExit(
            f"{width}x{height} png yields {len(rom)} rom bytes, "
            f"not the 0x8000 or 0x8020 a cart has")
    return rom


def entry(name: bytes, data: bytes) -> bytes:
    if len(name) > 63:
        raise SystemExit(f"name too long for the 64-byte field: {name}")
    head = bytearray(76)
    head[0:4] = b"CFIL"
    head[8:12] = len(data).to_bytes(4, "little")
    head[12:12 + len(name)] = name
    return bytes(head) + data


def cart_bytes(path: Path) -> bytes:
    data = path.read_bytes()
    if path.name.endswith(".p8.png"):
        return png_to_rom(data)
    return data


def build_pod(paths: list[Path]) -> bytes:
    pod = bytearray(0x4c)
    pod[0:5] = b"CPODD"
    pod[8] = 1
    pod[0x2c] = len(paths) + 1
    for p in paths:
        # the name is kept as-is: the reader registers a ".p8.png" entry
        # under both that and its ".p8" form, so either spelling still
        # resolves whatever the content now is
        pod += entry(p.name.encode(), cart_bytes(p))
    # trailing integrity entry: fnv-1a of everything before it, so the
    # reader can halt on transport corruption right where it happened.
    # real PICO-8 exports lack this entry, so verification is opt-in.
    pod += entry(b"checksum.f08", fnv1a(bytes(pod)).to_bytes(4, "little"))
    return bytes(pod)


def main() -> int:
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    out = Path(sys.argv[1])
    paths = [Path(a) for a in sys.argv[2:]]
    if len(paths) > 64:
        raise SystemExit("more than 64 entries (reader cap)")
    for p in paths:
        if not p.is_file():
            raise SystemExit(f"not a file: {p}")
    out.write_bytes(build_pod(paths))
    print(f"{out}: {len(paths)} entries, {out.stat().st_size} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
