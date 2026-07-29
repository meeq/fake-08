#!/bin/sh
# Run the test suite on a BIG-ENDIAN machine.
#
# Why this exists: the N64 is big-endian MIPS, and every host this suite
# normally runs on is little-endian. PICO-8's RAM is little-endian and carts
# peek/poke it directly, so a value stored in the host's native order agrees
# with the cart's view on x86 and disagrees on an N64 -- a whole class of bug
# that a green `make -C test` says nothing about. One shipped that way: the
# camera registers, which blanked Lemmings' terrain the moment it scrolled.
#
# s390x is the big-endian target Docker emulates out of the box, so no
# toolchain install is needed. It is 64-bit, so this covers byte order but
# NOT the other N64-only width trap -- size_t is 32-bit under -mabi=o64 and
# 64-bit here, so overflow checks that wrap on device still cannot wrap here.
# Write those to subtract rather than add and review them by hand.
#
# Usage: test/bigendian.sh          (from the repo root or from test/)
# Takes a few minutes: every object is compiled under emulation.
set -e

root=$(cd "$(dirname "$0")/.." && pwd)
image=${BE_IMAGE:-gcc:13}

command -v docker >/dev/null || { echo "bigendian.sh needs docker"; exit 1; }

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cat > "$work/run.sh" <<'EOF'
set -e
cp -r /src /work
cd /work/test
rm -rf build ./*.o ./*.d testrunner.a
printf '\n== host: '; uname -m
make -j"$(nproc)" 2>&1 | tail -3
echo "===== suite, big-endian ====="
./testrunner.a
EOF

exec docker run --rm --platform linux/s390x \
    -v "$root":/src:ro -v "$work/run.sh":/run.sh:ro \
    "$image" sh /run.sh
