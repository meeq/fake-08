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
"""

import sys
from pathlib import Path


def fnv1a(data: bytes) -> int:
    h = 2166136261
    for b in data:
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


def entry(name: bytes, data: bytes) -> bytes:
    if len(name) > 63:
        raise SystemExit(f"name too long for the 64-byte field: {name}")
    head = bytearray(76)
    head[0:4] = b"CFIL"
    head[8:12] = len(data).to_bytes(4, "little")
    head[12:12 + len(name)] = name
    return bytes(head) + data


def build_pod(paths: list[Path]) -> bytes:
    pod = bytearray(0x4c)
    pod[0:5] = b"CPODD"
    pod[8] = 1
    pod[0x2c] = len(paths) + 1
    for p in paths:
        pod += entry(p.name.encode(), p.read_bytes())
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
