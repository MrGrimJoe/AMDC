#!/usr/bin/env python3
"""Transport-level interruption test: the connection is cut after N bytes (graceful FIN, and abrupt RST) at many points, for raw,
AMDT built-in and AMDT zstd transfers. Requirements for AMDT: the receiver's output is ALWAYS a correct prefix of the file, the
receiver exits non-zero whenever the stream is incomplete, and it reports where to resume. Raw TCP gives no such guarantee
(a truncated plain transfer looks like a successful short file) which is exactly what this test documents for comparison.
Usage: test_interrupt.py BUILD_DIR"""
import os, random, re, socket, struct, subprocess, sys, tempfile, threading, time

B = sys.argv[1] if len(sys.argv) > 1 else 'build'; AMDCT = os.path.join(B, 'amdct')
if not os.path.exists(AMDCT): sys.exit('missing %s: build it first with: make build/amdct' % AMDCT)
random.seed(11)
rec = bytearray(); ts = 1700000000000
for i in range(30000):
    ts += random.randint(1, 50); rec += struct.pack('<IQiH', i, ts, 1000 + random.randint(-3, 3), i * 3 & 0xFFFF)
data = bytes(rec) + bytes(random.getrandbits(8) for _ in range(40000)) + (b'abc ' * 30000)   # structured + noise + text
tmp = tempfile.mkdtemp(); src = os.path.join(tmp, 'in'); open(src, 'wb').write(data)

def free_port():
    s = socket.socket(); s.bind(('127.0.0.1', 0)); p = s.getsockname()[1]; s.close(); return p

def transfer(mode, cut=None, rst=False):
    """Returns (wire_bytes_forwarded, serve_rc, serve_stderr, received_bytes)."""
    out = os.path.join(tmp, 'out')
    if os.path.exists(out): os.unlink(out)
    lsock = socket.socket(); lsock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); lsock.bind(('127.0.0.1', 0)); lsock.listen(1)   # held, so no port race
    pp = lsock.getsockname()[1]
    for attempt in range(8):                                  # the receiver binds its own port: retry if it lost a race for it
        sp = free_port(); srv = subprocess.Popen([AMDCT, 'serve', str(sp), out], stderr=subprocess.PIPE); time.sleep(0.3)
        if srv.poll() is None: break
    state = {'wire': 0}; ready = threading.Event()
    def proxy():
        ls = lsock; ready.set()
        c, _ = ls.accept(); u = socket.create_connection(('127.0.0.1', sp))
        def back():
            try:
                while True:
                    d = u.recv(65536)
                    if not d: break
                    c.sendall(d)
            except OSError: pass
        bt = threading.Thread(target=back, daemon=True); bt.start()
        try:
            while True:
                d = c.recv(16384)
                if not d: break
                if cut is not None and state['wire'] + len(d) > cut: d = d[:cut - state['wire']]; u.sendall(d); state['wire'] += len(d); break
                u.sendall(d); state['wire'] += len(d)
        except OSError: pass
        # An RST is only sent when the LAST reference to the socket is closed, so first wake and retire the relay thread that
        # is blocked reading `u` (otherwise close() silently leaves the connection open and the receiver waits forever).
        try: u.shutdown(socket.SHUT_RD)
        except OSError: pass
        bt.join(5)
        for s in (c, u):
            try:
                if rst: s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
                else: s.shutdown(socket.SHUT_WR)
                s.close()
            except OSError: pass
        ls.close()
    th = threading.Thread(target=proxy); th.start(); ready.wait()
    extra = {'raw': ['--plain'], 'amdt-lz4': ['--no-zstd', '-l', '1'], 'zstd': []}[mode]
    snd = subprocess.run([AMDCT, 'send', '127.0.0.1', str(pp), src] + extra, stderr=subprocess.DEVNULL, timeout=60)
    th.join(); err = srv.communicate(timeout=60)[1].decode(); rc = srv.returncode
    got = open(out, 'rb').read() if os.path.exists(out) else b''
    return state['wire'], rc, err, got

fails = 0
def check(c, m):
    global fails
    if not c: fails += 1; print('FAIL', m)

summary = {}
for mode in ('zstd', 'amdt-lz4', 'raw'):
    W, rc, err, got = transfer(mode)
    check(rc == 0 and got == data, '%s: uncut transfer must be identical' % mode)
    cuts = sorted(set([0, 3, 11, 12, 13, 24, 25, 40, 60] + [int(W * f) for f in (0.01, 0.05, 0.1, 0.25, 0.5, 0.75, 0.9, 0.99)] + [W - 30, W - 8, W - 1]))
    cuts = [c for c in cuts if 0 <= c < W]
    stats = {'cases': 0, 'prefix_ok': 0, 'nonzero_exit': 0, 'silent_short': 0, 'reported_resume': 0}
    for cut in cuts:
        for rst in (False, True):
            wire, rc, err, got = transfer(mode, cut, rst)
            stats['cases'] += 1
            ok_prefix = data.startswith(got); stats['prefix_ok'] += ok_prefix
            check(ok_prefix, '%s cut=%d rst=%s: output is not a prefix of the file (%d bytes)' % (mode, cut, rst, len(got)))
            if mode == 'raw':
                if rc == 0 and len(got) < len(data): stats['silent_short'] += 1
            else:
                stats['nonzero_exit'] += rc != 0
                check(rc != 0, '%s cut=%d rst=%s: incomplete AMDT stream accepted (rc=0)' % (mode, cut, rst))
                m = re.search(r'verified (\d+) bytes, resume at block (\d+)', err)
                if m:
                    stats['reported_resume'] += 1
                    check(int(m.group(1)) == len(got), '%s cut=%d: reported %s verified bytes but file has %d' % (mode, cut, m.group(1), len(got)))
    summary[mode] = (W, stats)
for mode, (W, s) in summary.items():
    print('%-9s wire=%7d B  cases=%2d  output-is-correct-prefix=%2d  receiver-exit-nonzero=%2d  silently-accepted-short-file=%2d  resume-point-reported=%2d'
          % (mode, W, s['cases'], s['prefix_ok'], s['nonzero_exit'], s['silent_short'], s['reported_resume']))
for mode in ('zstd', 'amdt-lz4'):
    check(summary[mode][1]['reported_resume'] >= summary[mode][1]['cases'] - 8, '%s: receiver should report the resume point in nearly all cut cases' % mode)
print('interrupt: all checks passed' if not fails else 'interrupt: %d FAILED' % fails)
sys.exit(1 if fails else 0)
