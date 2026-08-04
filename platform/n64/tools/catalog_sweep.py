#!/usr/bin/env python3
"""Run unattended FAKE-08 cart-catalog performance sweeps in ares.

Mirrors the wonderswan sister port's tools/catalog_sweep.py: stage one
direct-boot ROM per cart, soak each in a hidden ares instance until enough
profiler dumps have arrived, and reduce the dumps to per-cart medians in
catalog.json / catalog.csv. Differences from the sister tool, driven by
this port's measurement discipline (see the perf memory notes):

- The kiosk ROM is compiled ONCE per padding value and shared by every
  cart image -- only the 8-byte header + cart bytes at PI +0x200000
  differ, so cross-cart comparisons within a pad share one code layout.
- A single build is one sample from a layout distribution. `--pads
  0,208,416,624` rebuilds with inert padding (the cart.cpp LAYOUTPAD
  knob) and reports every (cart, pad) row; `--compare A B` averages over
  matching pads. Single-pad deltas smaller than the layout noise are
  called out as such.
- Each run is health-checked: the "directboot cart found, N bytes" boot
  marker must match the staged cart's exact size (a missing marker is the
  launcher-menu failure mode), and the log is scanned for crash and cart
  Lua-error markers (visible since printh started routing to stderr).
- Carts whose file ends inside __lua__ trip a direct-boot corruption bug
  (a stray byte enters the Lua source); such carts are staged as patched
  copies with a trailing __gfx__ section appended.
- A catalog entry may be a single .p8/.p8.png, a .pod bundle, or a
  DIRECTORY of loose carts belonging to one multi-cart game. Directories
  are packed into a pod at staging time (see bundle_folder), so all four
  shapes reduce to one appended payload.

The user's cart catalog and the repository are read-only during the soak
phase; builds restore cart.cpp's pad to zero on exit.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import csv
import hashlib
import json
import os
import re
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import mkpod  # sibling tool; reused to bundle cart folders into pods


ROOT = Path(__file__).resolve().parents[3]
N64 = ROOT / "platform" / "n64"
DEFAULT_CATALOG = ROOT / "carts"
DEFAULT_ARES = Path("/Applications/ares.app/Contents/MacOS/ares")
CART_CPP = ROOT / "source" / "cart.cpp"
PAD_TAG = "/*LAYOUTPAD*/"
PAD_MARKER = "bool Cart::loadCartFromPng(std::vector<unsigned char> image) {"

DUMP_RE = re.compile(r"Profiled frames:\s+(\d+)")
FPS_RE = re.compile(r"Frames per second:\s+([\d.]+)")
WALL_RE = re.compile(r"Average frame \(wall\):\s*(\d+) us")
ROW_RE = re.compile(
    r"^\s*- (Frame|Step \(lua\)|Draw|Audio)\s+\d+\s+(\d+)\s*"
    r"\(\s*[\d.]+%\)\s+(\d+)"
)
BOOT_RE = re.compile(r"direct-?boot (?:cart|pod) found, (\d+) bytes")
LUAERR_RE = re.compile(
    r"syntax error|attempt to |stack overflow|out of memory|"
    r"unexpected symbol|'[^']+' expected"
)
ROW_KEYS = {
    "Frame": "frame", "Step (lua)": "step", "Draw": "draw", "Audio": "audio",
}


def is_cart_file(p: Path) -> bool:
    return p.is_file() and (
        p.suffix.lower() in (".p8", ".pod")
        or p.name.lower().endswith(".p8.png")
    )


def catalog_carts(catalog: Path) -> list[Path]:
    # Four shapes live side by side in a catalog: a single .p8, a single
    # .p8.png, a .pod (a PICO-8 multi-cart export's data.pod, appended to
    # the ROM verbatim and booted through the CartBundle path), and a
    # DIRECTORY holding a multi-cart game's loose carts -- which is how
    # they arrive when the game was never exported as a bundle. Directories
    # are bundled into a pod at staging time; see bundle_folder.
    return sorted(
        p for p in catalog.iterdir()
        if not p.name.startswith(".") and (
            is_cart_file(p)
            or (p.is_dir() and any(is_cart_file(c) for c in p.iterdir()))
        )
    )


def percentile(values: list, pct: float):
    vals = sorted(values)
    return vals[min(len(vals) - 1, int((len(vals) - 1) * pct))]


def parse_log(path: Path, warmup: int) -> dict:
    blocks: list[dict] = []
    cur: dict = {}
    boot_size = None
    for line in path.read_text(errors="replace").splitlines():
        if m := BOOT_RE.search(line):
            boot_size = int(m.group(1))
            continue
        if m := DUMP_RE.search(line):
            if "step_us" in cur:
                blocks.append(cur)
            cur = {"frames": int(m.group(1))}
            continue
        if m := FPS_RE.search(line):
            cur["fps"] = float(m.group(1))
            continue
        if m := WALL_RE.search(line):
            cur["wall_us"] = int(m.group(1))
            continue
        if m := ROW_RE.match(line):
            key = ROW_KEYS[m.group(1)]
            cur[f"{key}_us"] = int(m.group(2))
            cur[f"{key}_miss"] = int(m.group(3))
    if "step_us" in cur:
        blocks.append(cur)

    result: dict = {
        "boot_size": boot_size,
        "dumps_total": len(blocks),
        "dumps_used": max(0, len(blocks) - warmup),
    }
    used = blocks[warmup:]
    for field in ("fps", "wall_us", "frame_us", "frame_miss", "step_us",
                  "step_miss", "draw_us", "draw_miss", "audio_us",
                  "audio_miss"):
        vals = [b[field] for b in used if field in b]
        if vals:
            result[field] = {
                "median": round(statistics.median(vals), 3),
                "p90": percentile(vals, 0.90),
            }
    return result


def metric(result: dict, name: str, stat: str = "median"):
    value = result.get(name, {})
    return value.get(stat, "") if isinstance(value, dict) else ""


def write_csv(results: list[dict], path: Path) -> None:
    fields = [
        "title", "cart", "pad", "status", "patched_tail", "dumps_used",
        "fps_median", "frame_us_median", "frame_us_p90", "frame_miss_median",
        "step_us_median", "step_us_p90", "step_miss_median",
        "draw_us_median", "audio_us_median", "wall_us_median",
    ]
    with path.open("w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fields)
        w.writeheader()
        for r in results:
            w.writerow({
                "title": r["title"], "cart": r["cart"], "pad": r["pad"],
                "status": r["status"],
                "patched_tail": r.get("patched_tail", False),
                "dumps_used": r.get("dumps_used", 0),
                "fps_median": metric(r, "fps"),
                "frame_us_median": metric(r, "frame_us"),
                "frame_us_p90": metric(r, "frame_us", "p90"),
                "frame_miss_median": metric(r, "frame_miss"),
                "step_us_median": metric(r, "step_us"),
                "step_us_p90": metric(r, "step_us", "p90"),
                "step_miss_median": metric(r, "step_miss"),
                "draw_us_median": metric(r, "draw_us"),
                "audio_us_median": metric(r, "audio_us"),
                "wall_us_median": metric(r, "wall_us"),
            })


def set_layout_pad(n: int) -> None:
    src = CART_CPP.read_text()
    src = "\n".join(l for l in src.split("\n") if PAD_TAG not in l)
    assert PAD_MARKER in src, f"LAYOUTPAD marker missing in {CART_CPP}"
    if n > 0:
        pad = (f'  {PAD_TAG} __asm__ volatile '
               f'("b 1f\\n\\tnop\\n\\t.space {n}\\n1:");')
        src = src.replace(PAD_MARKER, PAD_MARKER + "\n" + pad)
    CART_CPP.write_text(src)


def bundle_folder(folder: Path, stage_dir: Path) -> Path:
    """Pack a directory of loose carts into a pod so it can direct boot.

    CartBundle takes the pod's FIRST named .p8 entry as the boot cart
    (.p8.png names canonicalize to .p8), so the boot cart has to be
    written first. Which one that is cannot be read off the files -- it is
    the cart no other cart load()s, and proving that would mean decoding
    and parsing every companion. Two naming conventions cover how these
    games actually ship, and anything else is an error rather than a
    guess, because booting the wrong cart of a set fails in confusing ways
    (a level cart with no game state around it):
      1. the cart named after its folder -- snekburd/snekburd.p8.png
      2. else the single cart whose name ends in _0 -- poom_1.9/poom_0.p8,
         PICO-8's own numbering for an exported multi-cart tree
    #include .lua files are bundled too; CartBundle registers them so
    includes resolve without a filesystem.
    """
    members = sorted(
        p for p in folder.iterdir()
        if not p.name.startswith(".")
        and (is_cart_file(p) or p.suffix.lower() == ".lua")
    )
    carts = [p for p in members if is_cart_file(p)]

    def stem(p: Path) -> str:
        return p.name.removesuffix(".png").removesuffix(".p8")

    boot = [p for p in carts if stem(p) == folder.name]
    if not boot:
        boot = [p for p in carts if stem(p).endswith("_0")]
    if len(boot) != 1:
        raise SystemExit(
            f"{folder}: cannot tell which cart boots ("
            + ("no candidate" if not boot else
               "ambiguous: " + ", ".join(p.name for p in boot))
            + f"). Rename the boot cart to {folder.name}.p8 (or .p8.png), "
            "or pre-bundle the folder with mkpod.py and drop the .pod in "
            "the catalog instead. Folder holds: "
            + ", ".join(p.name for p in members))
    ordered = boot[:1] + [p for p in members if p != boot[0]]
    if len(ordered) > 63:  # mkpod's 64-entry cap, minus the checksum entry
        raise SystemExit(f"{folder}: {len(ordered)} entries, pod cap is 63")
    staged = stage_dir / f"{folder.name}.pod"
    staged.write_bytes(mkpod.build_pod(ordered))
    return staged


def stage_cart(cart: Path, stage_dir: Path) -> tuple[Path, bool]:
    """Copy the cart, appending a __gfx__ tail when the file ends inside
    __lua__ (works around the direct-boot stray-byte corruption bug)."""
    if cart.is_dir():
        # a pod carries mkpod's checksum entry as its last bytes, so the
        # tail-corruption bug this patches for surfaces as a loud checksum
        # failure instead, and no per-cart patching is needed
        return bundle_folder(cart, stage_dir), False
    staged = stage_dir / cart.name
    data = cart.read_bytes()
    patched = False
    if cart.suffix.lower() == ".p8":
        sections = re.findall(rb"^__[a-z]+__\s*$", data, re.MULTILINE)
        if sections and sections[-1].strip() == b"__lua__":
            if not data.endswith(b"\n"):
                data += b"\n"
            data += b"__gfx__\n"
            patched = True
    staged.write_bytes(data)
    return staged, patched


def stage_images(
    carts: list[Path], pads: list[int], stage_dir: Path, jobs: int,
    make_args: list[str], artifact_dir: Path,
) -> dict:
    """One clean kiosk build per pad; per-cart images are embed-only."""
    staged: dict = {}
    try:
        for pad in pads:
            set_layout_pad(pad)
            print(f"[build] pad={pad}: clean kiosk build", flush=True)
            subprocess.run(["make", "clean"], cwd=N64, check=True,
                           capture_output=True)
            for i, cart in enumerate(carts):
                cart_path, patched = stage_cart(cart, stage_dir)
                subprocess.run(
                    ["make", f"-j{jobs}", "directboot",
                     f"CART={cart_path}", *make_args],
                    cwd=N64, check=True, capture_output=True,
                )
                image = stage_dir / f"{pad:04d}_{i:02d}.z64"
                shutil.copy2(N64 / "build" / "fake08-directboot.z64", image)
                staged[(cart, pad)] = {
                    "image": image, "patched": patched,
                    "cart_size": cart_path.stat().st_size,
                }
            hot = subprocess.run(
                ["python3", str(N64 / "tools" / "hotcheck.py"),
                 str(N64 / "build" / "fake08-kiosk.elf")],
                capture_output=True, text=True,
            )
            if hot.returncode != 0:
                print(f"[build] pad={pad}: HOTCHECK FAILED\n{hot.stdout}"
                      f"{hot.stderr}", flush=True)
            pad_artifacts = artifact_dir / f"pad-{pad:04d}"
            pad_artifacts.mkdir(parents=True, exist_ok=True)
            for name in (
                "fake08-kiosk.elf", "fake08.map",
                "fake08-kiosk.elf.sym", "rsp_synth.map",
            ):
                source = N64 / "build" / name
                if source.exists():
                    shutil.copy2(source, pad_artifacts / name)
    finally:
        set_layout_pad(0)

    digests = {k: hashlib.md5(v["image"].read_bytes()).hexdigest()
               for k, v in staged.items()}
    if len(set(digests.values())) != len(digests):
        raise AssertionError(
            "duplicate staged ROMs -- some builds or embeds were no-ops:\n"
            + "\n".join(f"  {c.name} pad={p}: {d}"
                        for (c, p), d in sorted(digests.items()))
        )
    return staged


def run_one(
    cart: Path, pad: int, info: dict, ares: Path, out_dir: Path,
    dumps: int, warmup: int, timeout: int, hide_ares: bool,
) -> dict:
    title = cart.name.removesuffix(".png").removesuffix(".p8")
    title = title.removesuffix(".pod")
    slug = re.sub(r"[^A-Za-z0-9._-]+", "_", title).strip("_")[:96]
    log = out_dir / f"{pad:04d}_{slug}.log"
    run_dir = Path(tempfile.mkdtemp(prefix="f8-sweep-"))
    rom = run_dir / "fake08-directboot.z64"
    shutil.copy2(info["image"], rom)
    settings = run_dir / "settings.bml"
    # Ares treats a missing settings override as a fatal launcher error on
    # current macOS builds. Touch the per-run file before passing it so the
    # requested command-line settings can be applied to a clean profile.
    settings.touch()
    args = [
        str(ares), "--system", "Nintendo 64", "--no-file-prompt",
        # ISViewer/debugf output only reaches stdout in Homebrew Mode, and
        # the fresh per-run settings file starts with it off.
        "--setting", "General/HomebrewMode=true",
        # The window is born hidden; without Defocus=Allow ares pauses the
        # unfocused emulator and no dumps ever arrive.
        "--setting", "Input/Defocus=Allow",
        "--setting", "Video/Blocking=false",
        "--setting", "Audio/Blocking=false",
        "--setting", "Audio/Mute=true",
        "--settings-file", str(settings), str(rom),
    ]
    if log.exists():
        log.unlink()
    # Keep launch failures diagnosable: `parse_log` still runs when `open` or
    # ares exits before connecting stdout, so guarantee that it has an empty
    # log to parse instead of replacing the real exit status with ENOENT.
    log.touch()
    if hide_ares and sys.platform == "darwin":
        # Same LaunchServices recipe as the wonderswan tool: -g/-j keep the
        # window hidden and unfocused, -n isolates parallel instances, -W
        # keeps `open` alive, NSUnbufferedIO keeps diagnostics flowing to
        # the explicit output files.
        app = ares.parents[2] if ares.parent.name == "MacOS" else ares
        launch = [
            "open", "-n", "-g", "-j", "-W",
            "--env", "NSUnbufferedIO=YES",
            "-o", str(log), "--stderr", str(log),
            "-a", str(app), "--args", *args[1:],
        ]
    else:
        launch = ["script", "-q", "-F", "-t", "0", str(log), *args]

    status = "timeout"
    target = warmup + dumps
    with open(os.devnull, "w") as devnull:
        proc = subprocess.Popen(
            launch, cwd=run_dir, stdout=devnull, stderr=subprocess.STDOUT,
            start_new_session=True,
        )
        deadline = time.monotonic() + timeout
        try:
            while time.monotonic() < deadline:
                time.sleep(0.5)
                if proc.poll() is not None:
                    status = f"exit-{proc.returncode}"
                    break
                text = log.read_text(errors="replace") if log.exists() else ""
                for marker in ("ASSERTION FAILED", "CPU EXCEPTION"):
                    if marker in text:
                        detail = text.rsplit(marker, 1)[1].splitlines()[0]
                        status = f"crash: {marker}{detail.strip()}"
                        break
                else:
                    if m := LUAERR_RE.search(text):
                        line = text[:m.end()].rsplit("\n", 1)[-1]
                        status = f"lua-error: {line.strip()[:120]}"
                    elif "Cart load error:" in text:
                        detail = text.split("Cart load error:", 1)[1]
                        status = ("cart-error: "
                                  + detail.splitlines()[0].strip()[:120])
                    elif "Loading cart __FAKE08-DEFAULT.p8" in text:
                        # the launcher menu cart took over mid-run; its dumps
                        # would otherwise be mistaken for the cart's
                        status = "fell-back-to-menu"
                    elif len(DUMP_RE.findall(text)) >= target:
                        boot = BOOT_RE.search(text)
                        if not boot:
                            status = "no-cart: launcher menu is profiling"
                        elif int(boot.group(1)) != info["cart_size"]:
                            status = (f"size-mismatch: booted "
                                      f"{boot.group(1)} bytes, staged "
                                      f"{info['cart_size']}")
                        else:
                            status = "ok"
                    else:
                        continue
                break
        finally:
            if proc.poll() is None:
                # LaunchServices, not `open`, owns the GUI process; select
                # this instance by its unique settings-file argument.
                for sig in (signal.SIGINT, signal.SIGKILL):
                    found = subprocess.run(
                        ["pgrep", "-f", str(settings)],
                        capture_output=True, text=True, check=False,
                    )
                    for pid in found.stdout.split():
                        try:
                            os.kill(int(pid), sig)
                        except (ProcessLookupError, ValueError):
                            pass
                    try:
                        os.killpg(proc.pid, sig)
                    except ProcessLookupError:
                        pass
                    try:
                        proc.wait(timeout=5)
                        break
                    except subprocess.TimeoutExpired:
                        continue
            shutil.rmtree(run_dir, ignore_errors=True)
    result = parse_log(log, warmup)
    result.update({
        "title": title, "cart": str(cart), "pad": pad, "status": status,
        "patched_tail": info["patched"],
    })
    return result


def load_results(path: Path) -> list[dict]:
    f = path / "catalog.json"
    if not f.is_file():
        raise SystemExit(f"compare: {f} not found")
    return json.loads(f.read_text())


def compare(dir_a: Path, dir_b: Path) -> int:
    a_all, b_all = load_results(dir_a), load_results(dir_b)

    def by_title(rows):
        out: dict = {}
        for r in rows:
            if r["status"] == "ok":
                out.setdefault(r["title"], {})[r["pad"]] = r
        return out

    a_map, b_map = by_title(a_all), by_title(b_all)
    print(f"{'cart':<18}{'pads':>5} {'StepA us':>9} {'StepB us':>9} "
          f"{'Step':>7} {'Frame':>7} {'fps':>7}")
    pad_counts = set()
    for title in sorted(set(a_map) & set(b_map)):
        pads = sorted(set(a_map[title]) & set(b_map[title]))
        if not pads:
            continue
        pad_counts.add(len(pads))

        def mean(side, field):
            return statistics.mean(
                side[title][p][field]["median"] for p in pads
            )

        sa, sb = mean(a_map, "step_us"), mean(b_map, "step_us")
        fa, fb = mean(a_map, "frame_us"), mean(b_map, "frame_us")
        pa, pb = mean(a_map, "fps"), mean(b_map, "fps")
        print(f"{title:<18}{len(pads):>5} {sa:>9.0f} {sb:>9.0f} "
              f"{100 * (sb - sa) / sa:>+6.1f}% {100 * (fb - fa) / fa:>+6.1f}% "
              f"{100 * (pb - pa) / pa:>+6.1f}%")
    for title in sorted(set(a_map) ^ set(b_map)):
        side = "A" if title in a_map else "B"
        print(f"{title:<18}  only in {side}")
    bad = [r for r in a_all + b_all if r["status"] != "ok"]
    for r in bad:
        print(f"[unhealthy] {r['title']} pad={r['pad']}: {r['status']}")
    if pad_counts == {1}:
        print("\nNOTE: single-pad comparison. One build is one sample from "
              "the layout distribution;\nsweep --pads 0,208,416,624 on both "
              "sides before trusting deltas within the noise.")
    return 1 if bad else 0


def main() -> int:
    ap = argparse.ArgumentParser(
        description=__doc__.splitlines()[0],
    )
    ap.add_argument("carts", nargs="*", type=Path,
                    help="carts to sweep (default: every cart in --catalog)")
    ap.add_argument("--catalog", type=Path, default=DEFAULT_CATALOG)
    ap.add_argument("--ares", type=Path, default=DEFAULT_ARES)
    ap.add_argument("--output", type=Path,
                    default=N64 / "perf-results" / "latest")
    ap.add_argument("--pads", default="0",
                    help="comma-separated LAYOUTPAD bytes; each value is a "
                         "clean rebuild (A/B verdicts want 0,208,416,624)")
    ap.add_argument("--dumps", type=int, default=20,
                    help="profiler dumps measured per run (default: 20)")
    ap.add_argument("--warmup", type=int, default=10,
                    help="leading dumps discarded per run (default: 10)")
    ap.add_argument("--timeout", type=int, default=300)
    ap.add_argument("-j", "--jobs", type=int, default=1,
                    help="parallel ares instances (builds stay serial)")
    ap.add_argument("--show-ares", action="store_true",
                    help="let ares windows appear (hidden by default)")
    ap.add_argument("--make-args", default="",
                    help="extra make variables, e.g. 'PROFILE=1'")
    ap.add_argument("--seed", type=lambda value: int(value, 0), default=0xf08,
                    help="fixed guest RNG seed (default: 0xf08)")
    ap.add_argument("--compare", nargs=2, type=Path, metavar=("A", "B"),
                    help="compare two result dirs instead of sweeping")
    args = ap.parse_args()

    if args.compare:
        return compare(*[p.resolve() for p in args.compare])

    carts = ([p.resolve() for p in args.carts]
             or catalog_carts(args.catalog.resolve()))
    if not carts:
        ap.error("no carts found")
    pads = [int(p) for p in args.pads.split(",")]
    if args.jobs < 1:
        ap.error("--jobs must be at least 1")
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    make_args = args.make_args.split()
    make_args.append(f"PERF_SEED={args.seed}")
    revision = subprocess.run(
        ["git", "rev-parse", "HEAD"], cwd=ROOT, check=True,
        capture_output=True, text=True,
    ).stdout.strip()
    (out / "build-manifest.json").write_text(json.dumps({
        "revision": revision,
        "pads": pads,
        "seed": args.seed,
        "make_args": make_args,
    }, indent=2) + "\n")

    results: list[dict] = []
    had_failures = False
    with tempfile.TemporaryDirectory(prefix="f8-images-") as stage:
        staged = stage_images(carts, pads, Path(stage), os.cpu_count() or 4,
                              make_args, out / "build-artifacts")
        work = [(cart, pad) for pad in pads for cart in carts]
        # LaunchServices on macOS is not thread-safe: starting an Ares app
        # from a ThreadPoolExecutor worker can return exit-1 before the app
        # has written a byte of its log, even though the same command works
        # from the main thread.  The default smoke path is serial, so keep it
        # on the main thread; explicit --jobs N still gets parallel Ares
        # instances for users who have validated that mode on their host.
        if args.jobs == 1:
            futures = None
            completed = ((cart, pad, None) for cart, pad in work)
        else:
            pool = concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs)
            futures = {
                pool.submit(
                    run_one, cart, pad, staged[(cart, pad)],
                    args.ares.resolve(), out, args.dumps, args.warmup,
                    args.timeout, not args.show_ares,
                ): (cart, pad)
                for cart, pad in work
            }
            completed = ((
                *futures[future], future
            ) for future in concurrent.futures.as_completed(futures))

        by_key: dict = {}
        try:
            for done, item in enumerate(completed, 1):
                if futures is None:
                    cart, pad, future = item
                    try:
                        result = run_one(
                            cart, pad, staged[(cart, pad)],
                            args.ares.resolve(), out, args.dumps, args.warmup,
                            args.timeout, not args.show_ares,
                        )
                    except Exception as exc:
                        result = {
                            "title": cart.stem, "cart": str(cart), "pad": pad,
                            "status": f"error: {exc}", "dumps_used": 0,
                        }
                else:
                    cart, pad, future = item
                    try:
                        result = future.result()
                    except Exception as exc:
                        result = {
                            "title": cart.stem, "cart": str(cart), "pad": pad,
                            "status": f"error: {exc}", "dumps_used": 0,
                        }
                by_key[(cart, pad)] = result
                if result["status"] != "ok":
                    had_failures = True
                results = [by_key[k] for k in work if k in by_key]
                (out / "catalog.json").write_text(
                    json.dumps(results, indent=2) + "\n"
                )
                write_csv(results, out / "catalog.csv")
                print(
                    f"[run {done}/{len(work)}] {cart.name} pad={pad}: "
                    f"{result['status']} dumps={result.get('dumps_used', 0)} "
                    f"step={metric(result, 'step_us')}us "
                    f"fps={metric(result, 'fps')}",
                    flush=True,
                )
        finally:
            if futures is not None:
                pool.shutdown(wait=True)
    return 1 if had_failures else 0


if __name__ == "__main__":
    sys.exit(main())
