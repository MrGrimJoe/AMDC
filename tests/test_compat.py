#!/usr/bin/env python3
"""Cross-version compatibility matrix. Needs binaries built from older commits (see docs/COMPATIBILITY.md for how):
  test_compat.py NEW_BUILD_DIR --old-amdt OLD_AMDT_BUILD_DIR [--old-main OLD_MAIN_BUILD_DIR]
OLD_AMDT = the first AMDT release (commit 'AMDT: streaming transfer format ...'); OLD_MAIN = the commit before AMDT existed (AMDC-F only).
Checks that old and new builds decode each other's AMDT streams and AMDC-F containers, that a stream using a codec the old build does not
know is rejected cleanly (never wrong output), and that TCP negotiation between mixed versions falls back correctly."""
import argparse, hashlib, os, random, socket, struct, subprocess, sys, tempfile, time

ap = argparse.ArgumentParser(); ap.add_argument('new'); ap.add_argument('--old-amdt'); ap.add_argument('--old-main'); a = ap.parse_args()
NEW = os.path.join(a.new, 'amdct'); NEWF = os.path.join(a.new, 'amdcf'); tmp = tempfile.mkdtemp()
for _p in [NEW] + ([NEWF] if a.old_main else []) + ([os.path.join(a.old_amdt, 'amdct')] if a.old_amdt else []) + ([os.path.join(a.old_main, 'amdcf')] if a.old_main else []):
    if not os.path.exists(_p): sys.exit('missing binary %s: build it first (make build/amdct build/amdcf in that tree)' % _p)
fails = 0; rows = []
def check(c, m, detail=''):
    global fails
    rows.append(('PASS' if c else 'FAIL', m, detail))
    if not c: fails += 1

random.seed(21)
rec = bytearray(); ts = 1700000000000
for i in range(20000):
    ts += random.randint(1, 50); rec += struct.pack('<IQiH', i, ts, 1000 + random.randint(-3, 3), i * 3 & 0xFFFF)
files = {'text': ''.join(random.choice(['alpha ', 'beta ', 'gamma\n', 'delta ']) for _ in range(150000)).encode(), 'records': bytes(rec),
         'random': random.randbytes(150000), 'zeros': bytes(600000), 'empty': b'', 'mixed': bytes(rec[:50000]) + random.randbytes(30000) + b'xyz' * 20000}
for n, d in files.items(): open(os.path.join(tmp, n), 'wb').write(d)
def run(cmd, **kw): return subprocess.run(cmd, capture_output=True, **kw)
def mask_id(b): return b[:8] + b[16:]          # bytes 8..15 of the stream header are a clock-derived stream id
def read(p): return open(p, 'rb').read() if os.path.exists(p) else b''

if a.old_amdt:
    OLD = os.path.join(a.old_amdt, 'amdct')
    for name, data in files.items():
        for lvl in ('1', '2'):
            src = os.path.join(tmp, name); o_old, o_new = os.path.join(tmp, 'o_old'), os.path.join(tmp, 'o_new')
            run([OLD, 'enc', '-l', lvl, src, o_old]); run([NEW, 'enc', '-l', lvl, '--no-zstd', src, o_new])
            r = run([NEW, 'dec', o_old, os.path.join(tmp, 'd1')]); check(r.returncode == 0 and read(os.path.join(tmp, 'd1')) == data, 'old encoder -> new decoder', '%s -l%s' % (name, lvl))
            r = run([OLD, 'dec', o_new, os.path.join(tmp, 'd2')]); check(r.returncode == 0 and read(os.path.join(tmp, 'd2')) == data, 'new encoder (built-in codecs) -> old decoder', '%s -l%s' % (name, lvl))
            check(mask_id(read(o_old)) == mask_id(read(o_new)), 'old and new encoders produce identical bytes (stream id masked)', '%s -l%s' % (name, lvl))
    # a stream that uses codec 16 must be refused by a build that does not know it, with only verified bytes written
    src = os.path.join(tmp, 'records'); z = os.path.join(tmp, 'z16'); run([NEW, 'enc', '-z', '3', src, z])
    out = os.path.join(tmp, 'd3');
    if os.path.exists(out): os.unlink(out)
    r = run([OLD, 'dec', z, out]); got = read(out)
    check(r.returncode != 0 and files['records'].startswith(got), 'codec-16 stream -> old decoder: rejected cleanly, output is a correct prefix', (r.stderr.decode().strip().splitlines() or [''])[-1][:80])
    # TCP negotiation between mixed versions
    def tcp(server, client, cargs, expect, name, fname='records'):
        s = socket.socket(); s.bind(('127.0.0.1', 0)); port = s.getsockname()[1]; s.close(); out = os.path.join(tmp, 'net_out')
        if os.path.exists(out): os.unlink(out)
        srv = subprocess.Popen([server, 'serve', str(port), out], stderr=subprocess.DEVNULL); time.sleep(0.4)
        r = run([client, 'send', '127.0.0.1', str(port), os.path.join(tmp, fname)] + cargs); srv.wait(timeout=30)
        log = r.stderr.decode()
        check(read(out) == files[fname] and all(e in log for e in expect), name, [l for l in log.splitlines() if 'mode=' in l][-1:][0][:100] if 'mode=' in log else log[:80])
    tcp(NEW, OLD, [], ['mode=amdt'], 'old sender -> new receiver (receiver offers codec 16, old sender ignores it)')
    tcp(OLD, NEW, [], ['mode=amdt', 'codecs=0x7 '], 'new sender -> old receiver (zstd must be dropped by negotiation)')
    tcp(NEW, NEW, [], ['mode=amdt', 'codecs=0x1'], 'new sender -> new receiver (zstd negotiated)')
    tcp(NEW, NEW, ['--no-zstd'], ['mode=amdt', 'codecs=0x7 '], 'new sender with zstd disabled -> new receiver')

if a.old_main:
    OLDF = os.path.join(a.old_main, 'amdcf')
    for name, data in files.items():
        for lvl in ('1', '2'):
            src = os.path.join(tmp, name); c_old, c_new = os.path.join(tmp, 'c_old'), os.path.join(tmp, 'c_new')
            run([OLDF, 'compress', '-l', lvl, '-j', '1', src, c_old]); run([NEWF, 'compress', '-l', lvl, '-j', '1', src, c_new])
            check(read(c_old) == read(c_new) and len(read(c_old)) > 0, 'AMDC-F container: old and new compressors produce identical bytes', '%s -l%s' % (name, lvl))
            r = run([NEWF, 'decompress', c_old, os.path.join(tmp, 'f1')]); check(r.returncode == 0 and read(os.path.join(tmp, 'f1')) == data, 'AMDC-F: old container -> new decompressor', '%s -l%s' % (name, lvl))
            r = run([OLDF, 'decompress', c_new, os.path.join(tmp, 'f2')]); check(r.returncode == 0 and read(os.path.join(tmp, 'f2')) == data, 'AMDC-F: new container -> old decompressor', '%s -l%s' % (name, lvl))
            run([OLDF, 'rawc', '-l', lvl, src, os.path.join(tmp, 'r_old')]); run([NEWF, 'rawc', '-l', lvl, src, os.path.join(tmp, 'r_new')])
            check(read(os.path.join(tmp, 'r_old')) == read(os.path.join(tmp, 'r_new')), 'AMDC-F raw LZ4 block: identical bytes', '%s -l%s' % (name, lvl))

width = max(len(r[1]) for r in rows)
agg = {}
for st, m, d in rows: agg.setdefault(m, [0, 0]); agg[m][0 if st == 'PASS' else 1] += 1
for m, (p, f) in agg.items(): print('%-4s %-*s  %d passed%s' % ('PASS' if not f else 'FAIL', width, m, p, ('  %d FAILED' % f) if f else ''))
for st, m, d in rows:
    if st == 'FAIL': print('  FAILED:', m, d)
print('compat: %d checks, %d failed' % (len(rows), fails)); sys.exit(1 if fails else 0)
