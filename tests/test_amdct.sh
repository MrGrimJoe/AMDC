#!/bin/sh
# End-to-end check of amdct: file round trips, TCP transfer, fallback to plain, damaged stream. Usage: sh tests/test_amdct.sh BUILD_DIR
set -e
B=${1:-build}; T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
python3 - "$T" <<'PY'
import os, sys, random
d = sys.argv[1]; random.seed(5)
open(d + '/text', 'w').write(''.join(random.choice(['alpha ', 'beta ', 'gamma\n', 'delta ']) for _ in range(400000)))
open(d + '/rand', 'wb').write(os.urandom(700000))
open(d + '/zero', 'wb').write(bytes(1 << 20))
open(d + '/empty', 'wb').close()
open(d + '/odd', 'wb').write(os.urandom(262144 * 2 + 17) [:500000] + bytes(30001))
PY
for f in text rand zero empty odd; do
  for l in 1 2; do
    "$B/amdct" enc -l $l -j 3 "$T/$f" "$T/$f.amdt" 2>/dev/null
    "$B/amdct" dec "$T/$f.amdt" "$T/$f.out"; cmp "$T/$f" "$T/$f.out"
  done
done
echo "files: round trips identical"
PORT=$((20000 + $$ % 20000))
"$B/amdct" serve $PORT "$T/net1" 2>/dev/null & sleep 1; "$B/amdct" send 127.0.0.1 $PORT "$T/text" 2>/dev/null; wait; cmp "$T/text" "$T/net1"
echo "tcp amdt: identical"
PORT=$((PORT + 1))
"$B/amdct" serve $PORT "$T/net2" --no-amdt 2>/dev/null & sleep 1; "$B/amdct" send 127.0.0.1 $PORT "$T/text" 2>"$T/log"; wait; cmp "$T/text" "$T/net2"; grep -q "mode=plain" "$T/log"
echo "tcp fallback to plain: identical"
python3 - "$T" <<'PY'
import sys; d = sys.argv[1]; b = bytearray(open(d + '/text.amdt', 'rb').read()); b[len(b) // 2] ^= 0x04; open(d + '/bad.amdt', 'wb').write(b)
PY
if "$B/amdct" dec "$T/bad.amdt" "$T/bad.out" 2>/dev/null; then echo "damaged stream was accepted"; exit 1; fi
echo "damaged stream: rejected"
