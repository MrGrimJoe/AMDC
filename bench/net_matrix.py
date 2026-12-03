#!/usr/bin/env python3
"""Compares raw, AMDT built-in codecs, fixed zstd and link-adaptive AMDT under IDENTICAL emulated network conditions.

sender (amdct send) -> emulating proxy -> receiver (amdct serve), all on loopback, real TCP on both legs. The proxy emulates:
  * rate        token-bucket serialisation of the forward direction
  * RTT         half of it as propagation delay in each direction (so the Hello/mode handshake really costs round trips)
  * loss        MODEL, not kernel packet loss (the sandbox has no netem): the byte stream is cut into 1460-byte segments, each lost
                independently with probability p. A loss re-sends the segment (extra serialisation) and stalls in-order delivery for
                one RTT (fast retransmit, 90%) or max(200 ms, 2 RTT) (timeout, 10%), like TCP head-of-line blocking.
  * buffering   a bounded in-flight queue (bandwidth-delay product + 128 KiB) so a streaming sender sees back-pressure.
Not modelled: congestion-window collapse after loss, slow start, reordering, bufferbloat. Treat loss rows as indicative.
The same RNG seed is used for every run, so each mode meets the same loss process."""
import argparse, collections, filecmp, os, random, socket, statistics, subprocess, sys, tempfile, threading, time

MSS = 1460

def free_port():
    s = socket.socket(); s.bind(('127.0.0.1', 0)); p = s.getsockname()[1]; s.close(); return p

class Proxy:
    def __init__(self, listen_port, target_port, rate, rtt, loss, seed):
        self.lp, self.tp, self.rate, self.d, self.rtt, self.loss = listen_port, target_port, rate, rtt / 2.0, rtt, loss
        self.rng = random.Random(seed); self.wire = 0; self.stalls = 0; self.ready = threading.Event()
        self.cap = int(rate * rtt) + 131072

    def run(self):
        ls = socket.socket(); ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); ls.bind(('127.0.0.1', self.lp)); ls.listen(1); self.ready.set()
        c, _ = ls.accept(); u = socket.create_connection(('127.0.0.1', self.tp))
        for s in (c, u): s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        q = collections.deque(); cv = threading.Condition(); inflight = [0]; closed = [False]
        def deliver():                                    # forward direction: sender -> receiver, delayed
            while True:
                with cv:
                    while not q and not closed[0]: cv.wait()
                    if not q and closed[0]: break
                    t, data = q[0]
                dt = t - time.monotonic()
                if dt > 0: time.sleep(dt)
                try: u.sendall(data)
                except OSError: break
                with cv: q.popleft(); inflight[0] -= len(data); cv.notify_all()
            try: u.shutdown(socket.SHUT_WR)
            except OSError: pass
        def back():                                       # receiver -> sender: Hello etc., delay only
            try:
                while True:
                    d = u.recv(65536)
                    if not d: break
                    time.sleep(self.d); c.sendall(d)
            except OSError: pass
            try: c.shutdown(socket.SHUT_WR)
            except OSError: pass
        threading.Thread(target=deliver, daemon=True).start(); threading.Thread(target=back, daemon=True).start()
        link_free = time.monotonic()
        try:
            while True:
                data = c.recv(16384)
                if not data: break
                with cv:
                    while inflight[0] > self.cap: cv.wait()
                    inflight[0] += len(data)
                now = time.monotonic(); link_free = max(link_free, now) + len(data) / self.rate
                if self.loss > 0:
                    for _ in range((len(data) + MSS - 1) // MSS):
                        if self.rng.random() < self.loss:
                            self.stalls += 1
                            link_free += MSS / self.rate + (self.rtt if self.rng.random() < 0.9 else max(0.2, 2 * self.rtt))
                self.wire += len(data)
                with cv: q.append((link_free + self.d, data)); cv.notify_all()
        except OSError: pass
        with cv: closed[0] = True; cv.notify_all()
        time.sleep(0.05 + self.d); ls.close()

MODES = {'raw': ['--plain'], 'amdt-lz4': ['--no-zstd', '-l', '1'], 'zstd-3': [], 'adaptive': None}

def run(amdct, path, rate_mbit, rtt_ms, loss, mode, seed):
    rate = rate_mbit * 1e6 / 8
    sp, pp = free_port(), free_port(); out = tempfile.mktemp()
    srv = subprocess.Popen([amdct, 'serve', str(sp), out], stderr=subprocess.DEVNULL); time.sleep(0.3)
    px = Proxy(pp, sp, rate, rtt_ms / 1000.0, loss, seed); th = threading.Thread(target=px.run); th.start(); px.ready.wait()
    extra = MODES[mode] if MODES[mode] is not None else ['--link', '%g' % (rate / 1e6)]
    t0 = time.monotonic()
    subprocess.run([amdct, 'send', '127.0.0.1', str(pp), path] + extra, stderr=subprocess.DEVNULL, check=True)
    th.join(); srv.wait(); dt = time.monotonic() - t0
    ok = filecmp.cmp(path, out, shallow=False); os.unlink(out)
    return dt, px.wire, ok

if __name__ == '__main__':
    ap = argparse.ArgumentParser()
    ap.add_argument('--amdct', default='build/amdct')
    ap.add_argument('--cond', action='append', required=True, help='MBIT:RTT_MS:LOSS_PCT (repeatable), e.g. 10:100:2')
    ap.add_argument('--modes', default='raw,amdt-lz4,zstd-3,adaptive'); ap.add_argument('--reps', type=int, default=1)
    ap.add_argument('files', nargs='+'); a = ap.parse_args()
    modes = a.modes.split(',')
    print('%-13s %-22s | ' % ('file', 'link') + ' '.join('%17s' % m for m in modes) + '   seconds / MB on the wire (median of %d); * = output mismatch' % a.reps, flush=True)
    for cond in a.cond:
        mbit, rtt, lossp = [float(x) for x in cond.split(':')]
        label = '%g Mb/s %gms %g%%' % (mbit, rtt, lossp)
        for f in a.files:
            cells = []
            for m in modes:
                runs = [run(a.amdct, f, mbit, rtt, lossp / 100.0, m, 1000 + i) for i in range(a.reps)]
                dts = [r[0] for r in runs]; wire = runs[0][1]; ok = all(r[2] for r in runs)
                cells.append('%6.2fs %5.2fMB%s' % (statistics.median(dts), wire / 1e6, '' if ok else '*'))
            print('%-13s %-22s | ' % (os.path.basename(f), label) + ' '.join('%17s' % c for c in cells), flush=True)
