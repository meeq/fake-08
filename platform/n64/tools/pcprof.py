#!/usr/bin/env python3
"""Turn the on-device Lua PC histogram into a flat profile.

lvm.c's LUA_PROFILE sampler (see the "statistical PC sampling" block there)
dumps raw <bucket>:<hits> pairs over debugf, because the ROM carries no
symbol table and shipping one would cost more RDRAM than the histogram it
explains.  This resolves those pairs against the ELF the ROM was built from.

    make PROFILE=3
    ... capture a log from ares or sc64 ...
    platform/n64/tools/pcprof.py build/fake08.elf /tmp/run.log

Only Step() is sampled, so the percentages here are shares *of the Lua
bucket*, not of the frame -- they subdivide the "vm/capi/gc" line that the
same dump prints just above.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
from collections import defaultdict

HDR = re.compile(
    r"pcs:\s*base=([0-9a-fA-F]+)\s+shift=(\d+)\s+buckets=(\d+)\s+hits=(\d+)\s+out=(\d+)"
)
ROW = re.compile(r"\bpc\s+((?:[0-9a-f]+:[0-9a-f]+\s*)+)")


def tool(name):
    """Find a binutil, preferring the toolchain the ROM was built with."""
    inst = os.environ.get("N64_INST")
    if inst:
        p = os.path.join(inst, "bin", "mips64-elf-" + name)
        if os.path.exists(p):
            return p
    p = shutil.which("mips64-elf-" + name)
    if p:
        return p
    sys.exit("could not find mips64-elf-%s; set N64_INST" % name)


def parse(log):
    """Yield one dict per sampler dump found in the log."""
    dumps, cur = [], None
    for line in log:
        h = HDR.search(line)
        if h:
            if cur:
                dumps.append(cur)
            cur = {
                "base": int(h.group(1), 16),
                "shift": int(h.group(2)),
                "buckets": int(h.group(3)),
                "hits": int(h.group(4)),
                "out": int(h.group(5)),
                "hist": defaultdict(int),
            }
            continue
        if cur is None:
            continue
        r = ROW.search(line)
        if r:
            for pair in r.group(1).split():
                b, n = pair.split(":")
                cur["hist"][int(b, 16)] += int(n, 16)
    if cur:
        dumps.append(cur)
    return dumps


def symbols(elf):
    """Sorted [(addr, size, name)] for every function symbol in the ELF."""
    out = subprocess.run(
        [tool("nm"), "-C", "-S", "--defined-only", elf],
        capture_output=True, text=True, check=True).stdout
    syms = []
    for line in out.splitlines():
        f = line.split(" ", 3)
        # "addr [size] type name"; -S only emits size for sized symbols.
        if len(f) == 4 and len(f[1]) > 1:
            addr, size, typ, name = int(f[0], 16), int(f[1], 16), f[2], f[3]
        elif len(f) >= 3:
            addr, size, typ, name = int(f[0], 16), 0, f[1], f[2] if len(f) > 2 else "?"
        else:
            continue
        if typ in "tTwW":
            syms.append((addr, size, name))
    syms.sort()
    return syms


def lookup(syms, addr):
    """Symbol containing addr, by binary search over the sorted table."""
    lo, hi = 0, len(syms)
    while lo < hi:
        mid = (lo + hi) // 2
        if syms[mid][0] <= addr:
            lo = mid + 1
        else:
            hi = mid
    if lo == 0:
        return None
    return syms[lo - 1]


def sources(elf, addrs):
    """file:line for a batch of addresses, via addr2line (one process)."""
    if not addrs:
        return {}
    out = subprocess.run(
        [tool("addr2line"), "-e", elf], input="\n".join("%x" % a for a in addrs),
        capture_output=True, text=True).stdout.splitlines()
    res = {}
    for a, l in zip(addrs, out):
        l = l.strip()
        if l and not l.startswith("??"):
            res[a] = os.path.basename(l)
    return res


def report(elf, d, top, show_buckets):
    syms = symbols(elf)
    total = sum(d["hist"].values())
    if not total:
        print("no samples in this dump")
        return

    # A bucket is named by the symbol containing its first byte, so anything
    # wider than the function alignment can straddle two functions and credit
    # one with the other's samples. libdragon builds with -falign-functions=32.
    if (1 << d["shift"]) > 32:
        print("warning: %d-byte buckets exceed the 32-byte function alignment; "
              "attribution near function boundaries is unreliable"
              % (1 << d["shift"]), file=sys.stderr)

    per_sym = defaultdict(int)
    start_of = {}
    unknown = 0
    for b, n in d["hist"].items():
        addr = d["base"] + (b << d["shift"])
        s = lookup(syms, addr)
        # A symbol with a known size that the address falls past is a gap
        # (padding, or a section boundary), not that symbol's code.
        if s is None or (s[1] and addr >= s[0] + s[1]):
            unknown += n
            continue
        per_sym[s[2]] += n
        start_of[s[2]] = s[0]

    ranked = sorted(per_sym.items(), key=lambda kv: -kv[1])[:top]
    src = sources(elf, [start_of[n] for n, _ in ranked])

    print("samples=%d in-text=%d out-of-text=%d (%.1f%%)  unresolved=%d" % (
        total, d["hits"], d["out"],
        100.0 * d["out"] / max(1, d["hits"] + d["out"]), unknown))
    print("%6s  %7s  %-38s %s" % ("share", "samples", "symbol", "source"))
    cum = 0
    for name, n in ranked:
        cum += n
        print("%5.1f%%  %7d  %-38s %s" % (
            100.0 * n / total, n, name[:38], src.get(start_of[name], "")))
    print("%5.1f%%  cumulative over top %d" % (100.0 * cum / total, len(ranked)))

    if show_buckets:
        print()
        print("hottest %d-byte buckets (for finding the hot loop inside a symbol)"
              % (1 << d["shift"]))
        for b, n in sorted(d["hist"].items(), key=lambda kv: -kv[1])[:top]:
            addr = d["base"] + (b << d["shift"])
            s = lookup(syms, addr)
            print("  %08x %6d  %5.1f%%  %s+0x%x" % (
                addr, n, 100.0 * n / total,
                s[2] if s else "?", addr - s[0] if s else 0))


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("elf")
    ap.add_argument("log", nargs="?", default="-")
    ap.add_argument("--dump", type=int, default=-1,
                    help="which dump to report (default: the last one)")
    ap.add_argument("--sum", action="store_true", help="aggregate every dump")
    ap.add_argument("--top", type=int, default=30)
    ap.add_argument("--buckets", action="store_true",
                    help="also list the hottest individual buckets")
    a = ap.parse_args()

    with (sys.stdin if a.log == "-" else open(a.log, errors="replace")) as f:
        dumps = parse(f)
    if not dumps:
        sys.exit("no 'lua pcs:' dumps in that log -- was it built with PROFILE=3?")

    if a.sum:
        d = dict(dumps[0])
        d["hist"] = defaultdict(int)
        d["hits"] = d["out"] = 0
        for x in dumps:
            for b, n in x["hist"].items():
                d["hist"][b] += n
            d["hits"] += x["hits"]
            d["out"] += x["out"]
        print("== %d dumps summed ==" % len(dumps))
    else:
        d = dumps[a.dump]
        print("== dump %d of %d ==" % (a.dump % len(dumps) + 1, len(dumps)))
    report(a.elf, d, a.top, a.buckets)


if __name__ == "__main__":
    main()
