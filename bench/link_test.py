#!/usr/bin/env python3
"""Real wall-clock transfers over a rate-limited TCP link (loopback + throttling proxy), not a model.
sender (amdct send) -> throttling proxy (token bucket, forward direction only) -> receiver (amdct serve).
Modes: plain (no AMDT), lz4 (AMDT LZ4 codec, zstd off), zstd (fixed level 3 + transforms), adaptive (--link RATE).
Caveat: sender, proxy and receiver share this machine's CPUs, so CPU-bound cases understate what separate hosts would do."""
import argparse, os, socket, subprocess, sys, tempfile, threading, time, filecmp

def free_port():
    s = socket.socket(); s.bind(('127.0.0.1', 0)); p = s.getsockname()[1]; s.close(); return p

def proxy(listen_port, target_port, rate, stats, ready):
    ls = socket.socket(); ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.bind(('127.0.0.1', listen_port)); ls.listen(1); ready.set()
    c, _ = ls.accept(); u = socket.create_connection(('127.0.0.1', target_port))
    c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1); u.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    def back():                                   # receiver -> sender (tiny hello/acks), unthrottled
        try:
            while True:
                d = u.recv(65536)
                if not d: break
                c.sendall(d)
        except OSError: pass
        try: c.shutdown(socket.SHUT_WR)
        except OSError: pass
    threading.Thread(target=back, daemon=True).start()
    nxt = time.monotonic(); total = 0
    try:
        while True:
            d = c.recv(16384)
            if not d: break
            u.sendall(d); total += len(d)
            nxt += len(d) / rate
            dt = nxt - time.monotonic()
            if dt > 0: time.sleep(dt)
            elif dt < -0.5: nxt = time.monotonic()    # never "save up" credit: this is a link, not a burst
    except OSError: pass
    stats['wire'] = total
    try: u.shutdown(socket.SHUT_WR)
    except OSError: pass
    time.sleep(0.05); ls.close()

def run(amdct, path, rate_mbit, mode):
    rate = rate_mbit * 1e6 / 8
    sp, pp = free_port(), free_port(); out = tempfile.mktemp()
    stats = {}; ready = threading.Event()
    srv = subprocess.Popen([amdct, 'serve', str(sp), out] + [], stderr=subprocess.DEVNULL)
    time.sleep(0.3)
    th = threading.Thread(target=proxy, args=(pp, sp, rate, stats, ready)); th.start(); ready.wait()
    extra = {'plain': ['--plain'], 'lz4': ['--no-zstd', '-l', '1'], 'zstd': [], 'adaptive': ['--link', '%g' % (rate / 1e6)]}[mode]
    t0 = time.monotonic()
    subprocess.run([amdct, 'send', '127.0.0.1', str(pp), path] + extra, stderr=subprocess.DEVNULL, check=True)
    th.join(); srv.wait(); dt = time.monotonic() - t0
    ok = filecmp.cmp(path, out, shallow=False); os.unlink(out)
    return dt, stats.get('wire', 0), ok

if __name__ == '__main__':
    ap = argparse.ArgumentParser(); ap.add_argument('--amdct', default='build/amdct'); ap.add_argument('--rates', default='10,100,400')
    ap.add_argument('--modes', default='plain,lz4,zstd,adaptive'); ap.add_argument('files', nargs='+'); a = ap.parse_args()
    modes = a.modes.split(',')
    print('%-14s %9s | ' % ('file', 'link') + ' '.join('%18s' % m for m in modes) + '   (seconds / wire MB; * = output mismatch)')
    for f in a.files:
        for r in [float(x) for x in a.rates.split(',')]:
            cells = []
            for m in modes:
                dt, wire, ok = run(a.amdct, f, r, m)
                cells.append('%7.2fs %6.2fMB%s' % (dt, wire / 1e6, '' if ok else '*'))
            print('%-14s %6g Mb/s | ' % (os.path.basename(f), r) + ' '.join('%18s' % c for c in cells), flush=True)
