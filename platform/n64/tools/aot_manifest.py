#!/usr/bin/env python3
"""Convert E0 AOT_PROTO lines from an N64 log into a sidecar manifest.

The manifest is descriptive only. It contains no live heap addresses and is
safe to compare across identical cart loads and replay pads.
"""

from __future__ import annotations

import argparse
import json
import re
from pathlib import Path


PROTO_RE = re.compile(
    r"AOT_PROTO root=(?P<root>\S+) hash=(?P<hash>[0-9a-fA-F]+) "
    r"code=(?P<code>\d+) const=(?P<const>\d+) child=(?P<child>\d+) "
    r"up=(?P<up>\d+)"
)
PROBE_RE = re.compile(
    r"AOT_PROBE roots=(?P<roots>\d+)"
    r"(?: entries=(?P<entries>\d+))?"
    r" unique=(?P<unique>\d+)"
)


def parse_log(path: Path) -> dict:
    prototypes: list[dict] = []
    probe: dict | None = None
    for line in path.read_text(errors="replace").splitlines():
        match = PROTO_RE.search(line)
        if match:
            item = match.groupdict()
            item["hash"] = int(item["hash"], 16)
            for key in ("code", "const", "child", "up"):
                item[key] = int(item[key])
            prototypes.append(item)
            continue
        match = PROBE_RE.search(line)
        if match:
            probe = {
                key: int(value)
                for key, value in match.groupdict().items()
                if value is not None
            }

    if not prototypes:
        raise ValueError(f"{path}: no AOT_PROTO records found")
    if probe is None:
        raise ValueError(f"{path}: no AOT_PROBE summary found")
    if probe["unique"] != len(prototypes):
        raise ValueError(
            f"{path}: probe says {probe['unique']} prototypes, "
            f"but parsed {len(prototypes)}"
        )
    return {"source": str(path), "probe": probe, "prototypes": prototypes}


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("log", type=Path)
    parser.add_argument("-o", "--output", type=Path, required=True)
    parser.add_argument("--cart-hash", default="")
    args = parser.parse_args()

    manifest = parse_log(args.log)
    manifest["format"] = 1
    manifest["compiler_abi"] = 1
    if args.cart_hash:
        manifest["cart_hash"] = args.cart_hash
    args.output.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
