#!/bin/sh
# End-to-end check of the zstd backend through amdct: file round trips (fixed and link-adaptive), negotiation over TCP
# in every capability combination, damaged stream. Usage: sh tests/test_amdct_zstd.sh BUILD_DIR
set -e
B=${1:-build}; T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
python3 - "$T" <<'PY'
import os, sys, random, struct
d = sys.argv[1]; random.seed(9)
open(d + '/text', 'w').write(''.join(random.choice(['alpha ', 'beta ', 'gamma\n', 'delta ']) for _ in range(500000)))
open(d + '/rand', 'wb').write(os.urandom(700000))
open(d + '/zero', 'wb').write(bytes(1 << 20))
open(d + '/empty', 'wb').close()
open(d + '/odd', 'wb').write(os.urandom(500000) + bytes(30001) + b'tail')
# fixed-size binary records with slowly changing fields (what the transform chains are for)
rec = bytearray(); ts = 1700000000000; v = 1000
for i in range(60000):
    ts += random.randint(1, 50); v += random.randint(-3, 3)
    rec += struct.pack('<IQiiHxxxxxxxx', i, ts, v, v * 2, i * 3 & 0xFFFF)
open(d + '/records', 'wb').write(rec)
PY
for f in text rand zero empty odd records; do
  "$B/amdct" enc -z 3 -j 3 "$T/$f" "$T/$f.amdt" 2>/dev/null
  "$B/amdct" dec "$T/$f.amdt" "$T/$f.out"; cmp "$T/$f" "$T/$f.out"
  "$B/amdct" enc -z 5 --link 20 -j 2 "$T/$f" "$T/$f.l.amdt" 2>/dev/null
  "$B/amdct" dec "$T/$f.l.amdt" "$T/$f.l.out"; cmp "$T/$f" "$T/$f.l.out"
done
echo "files: zstd (fixed and link-adaptive) round trips identical"
for f in text records; do
  "$B/amdct" enc -l 1 "$T/$f" "$T/$f.lz" 2>/dev/null
  [ "$(wc -c < "$T/$f.amdt")" -lt "$(wc -c < "$T/$f.lz")" ] || { echo "zstd stream not smaller than LZ4 on $f"; exit 1; }
done
[ "$(wc -c < "$T/rand.amdt")" -lt 700400 ] || { echo "random data expanded"; exit 1; }
echo "sizes: zstd smaller than LZ4 on text and records; random data not expanded"
PORT=$((21000 + $$ % 20000))
run() {  # run SERVE_ARGS SEND_ARGS EXPECT_REGEX FILE
  PORT=$((PORT + 1))
  "$B/amdct" serve $PORT "$T/net.out" $1 2>/dev/null & sleep 1
  "$B/amdct" send 127.0.0.1 $PORT "$T/$4" $2 2>"$T/log"; wait
  cmp "$T/$4" "$T/net.out"; grep -Eq "$3" "$T/log" || { echo "unexpected negotiation:"; cat "$T/log"; exit 1; }
}
run ""          ""          "codecs=0x1" records
echo "tcp both zstd: negotiated codec 16, identical"
run "--no-zstd" ""          "codecs=0x7 " records
echo "tcp receiver without zstd: falls back to LZ4/raw, identical"
run ""          "--no-zstd" "codecs=0x7 " text
echo "tcp sender without zstd: LZ4/raw, identical"
run ""          "--link 1 -j 2"      "codecs=0x1" text
run ""          "--link 100000 -j 2" "codecs=0x1" text
echo "tcp link-adaptive (slow and very fast link): identical"
run "--no-amdt" ""          "mode=plain" text
echo "tcp peer without AMDT: plain fallback, identical"
python3 - "$T" <<'PY'
import sys; d = sys.argv[1]; b = bytearray(open(d + '/records.amdt', 'rb').read()); b[len(b) // 3] ^= 0x10; open(d + '/bad.amdt', 'wb').write(b)
PY
if "$B/amdct" dec "$T/bad.amdt" "$T/bad.out" 2>/dev/null; then
  cmp -s "$T/records" "$T/bad.out" || { echo "damaged zstd stream produced wrong output"; exit 1; }
fi
echo "damaged zstd stream: never wrong output"
