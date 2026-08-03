#!/usr/bin/env python3

import argparse
import re
import subprocess
import sys
from pathlib import Path


NM = "/Users/cdb/Projects/n64/toolchain/bin/mips64-elf-nm"
ICACHE_SIZE = 16 * 1024
MAX_GAP = 32
# luaV_execute is deliberately pinned at I-cache color 0x1940 by n64.ld.  Its
# preceding reservation is allowed to grow when an optimization shrinks those
# helpers; the linker separately fails if they grow past the pinned start or
# if the complete hot span exceeds I-cache.  Keep a finite ceiling so a
# missing/mis-sectioned helper still fails this independent audit.
MAX_EXECUTE_GAP = 256
RESERVED_GAPS = {
    # Shrunk hot functions retain their successors' replay-swept cache colors.
    ("rnd", "luaD_poscall"): 48,
    ("luaV_gettable", "luaV_settable"): 56,
}
REQUIRED_HOT_SYMBOLS = (
    "fget",
    "mget",
    "time",
    "rnd",
    "pico8_flr",
    "pico8_cos",
    "pico8_sin",
    "pico8_sqrt",
    "luaD_precall",
    "luaD_poscall",
    "luaD_call",
    "luaH_getstr",
    "luaH_getint",
    "luaH_get",
    "fastgetstr",
    "luaV_gettable",
    "luaV_settable",
    "luaV_execute",
)
OPTIONAL_HOT_SYMBOLS = (
    # Absent only in the explicit LUA_FASTGETARRAY_OFF benchmark arm. When
    # present it must participate in the same span/overlap checks.
    "fastgetarray",
)
HOT_SYMBOLS = REQUIRED_HOT_SYMBOLS + OPTIONAL_HOT_SYMBOLS
NM_LINE = re.compile(
    r"^([0-9a-fA-F]+)\s+([0-9a-fA-F]+)\s+([Tt])\s+(.+)$"
)


def parse_args():
    parser = argparse.ArgumentParser(
        description="Check the N64 Step-hot Lua function layout"
    )
    parser.add_argument("elf", type=Path)
    parser.add_argument("--nm", default=NM, help="path to mips64-elf-nm")
    return parser.parse_args()


def read_symbols(nm, elf):
    try:
        result = subprocess.run(
            [nm, "-S", "-C", "--defined-only", str(elf)],
            check=True,
            capture_output=True,
            text=True,
        )
    except (OSError, subprocess.CalledProcessError) as error:
        detail = getattr(error, "stderr", "") or str(error)
        raise RuntimeError(f"could not read {elf} with {nm}: {detail.strip()}")

    candidates = {name: [] for name in HOT_SYMBOLS}
    for line in result.stdout.splitlines():
        match = NM_LINE.match(line)
        if not match:
            continue
        address, size, _, demangled = match.groups()
        for expected in HOT_SYMBOLS:
            if demangled.startswith(expected + "("):
                candidates[expected].append(
                    (int(address, 16), int(size, 16), demangled)
                )
                break

    errors = []
    symbols = []
    for expected, matches in candidates.items():
        if not matches and expected in OPTIONAL_HOT_SYMBOLS:
            continue
        if not matches:
            errors.append(f"missing marked function: {expected}")
        elif len(matches) != 1:
            found = ", ".join(match[2] for match in matches)
            errors.append(f"ambiguous marked function {expected}: {found}")
        elif matches[0][1] == 0:
            errors.append(f"marked function has zero size: {expected}")
        else:
            address, size, demangled = matches[0]
            symbols.append((address, size, expected, demangled))
    if errors:
        raise RuntimeError("\n".join(errors))
    return sorted(symbols)


def cache_intervals(address, size):
    start = address & (ICACHE_SIZE - 1)
    end = start + size
    if end <= ICACHE_SIZE:
        return [(start, end)]
    return [(start, ICACHE_SIZE), (0, end - ICACHE_SIZE)]


def format_cache_range(address, size):
    ranges = cache_intervals(address, size)
    return ",".join(f"0x{start:04x}-0x{end - 1:04x}" for start, end in ranges)


def intervals_overlap(left, right):
    return left[0] < right[1] and right[0] < left[1]


def main():
    args = parse_args()
    if not args.elf.is_file():
        print(f"error: ELF not found: {args.elf}", file=sys.stderr)
        return 2

    try:
        symbols = read_symbols(args.nm, args.elf)
    except RuntimeError as error:
        print(f"error: {error}", file=sys.stderr)
        return 2

    print("address    size   I-cache sets       function")
    for address, size, expected, _ in symbols:
        print(
            f"0x{address:08x}  0x{size:04x}  "
            f"{format_cache_range(address, size):<18} {expected}"
        )

    failures = []
    for left, right in zip(symbols, symbols[1:]):
        gap = right[0] - (left[0] + left[1])
        max_gap = (
            MAX_EXECUTE_GAP if right[2] == "luaV_execute"
            else RESERVED_GAPS.get((left[2], right[2]), MAX_GAP)
        )
        if gap < 0:
            failures.append(
                f"{left[2]} and {right[2]} overlap by {-gap} address bytes"
            )
        elif gap > max_gap:
            failures.append(
                f"gap from {left[2]} to {right[2]} is {gap} bytes "
                f"(maximum {max_gap})"
            )

    first = symbols[0][0]
    last = symbols[-1][0] + symbols[-1][1]
    span = last - first
    if span > ICACHE_SIZE:
        failures.append(
            f"hot span is {span} bytes (maximum {ICACHE_SIZE})"
        )

    for index, left in enumerate(symbols):
        left_ranges = cache_intervals(left[0], left[1])
        for right in symbols[index + 1:]:
            right_ranges = cache_intervals(right[0], right[1])
            if any(
                intervals_overlap(a, b)
                for a in left_ranges
                for b in right_ranges
            ):
                failures.append(
                    f"I-cache set overlap: {left[2]} and {right[2]}"
                )

    print(
        f"\n{len(symbols)} functions, {sum(item[1] for item in symbols)} "
        f"bytes of code, 0x{first:08x}-0x{last:08x} "
        f"({span} byte span)"
    )
    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        return 1

    print(
        f"PASS: contiguous (ordinary gaps <= {MAX_GAP} bytes, "
        f"pre-execute gap <= {MAX_EXECUTE_GAP} bytes), span <= "
        f"{ICACHE_SIZE} bytes, zero pairwise I-cache set overlap"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
