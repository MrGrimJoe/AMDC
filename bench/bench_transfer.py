#!/usr/bin/env python3
"""End-to-end transfer time: MEASURED per-block codec times + MODELLED link.

Per-block compress and decompress times are measured on this machine (single thread, 256 KiB blocks, best of N).
The network is a model, not a measurement: sender CPU -> link (rate, one-way latency) -> receiver CPU, all pipelined
block by block, which is how a streaming sender/receiver behaves. Sender and receiver are assumed to be separate
machines with the same per-core speed as the one measuring. No packet loss / congestion control is modelled.

  python3 bench/bench_transfer.py [--amdct build/amdct] [--rtt-ms 40] FILE...
"""
import argparse, os, subprocess, sys, time
try:
    import lz4.block, zstandard
except ImportError:
    sys.exit("pip install lz4 zstandard")

BS = 1 << 18
FRAME_OVERHEAD = 22  # AMDT: 14 B frame header + 8 B check; charged to every codec for a fair comparison

def timed(fn, reps):
    best = 1e9
    for _ in range(reps):
        t = time.perf_counter(); r = fn(); best = min(best, time.perf_counter() - t)
    return r, best

def blocks_amdt(amdct, path, level, reps, extra=()):
    rows = None
    for _ in range(reps):
        out = subprocess.run([amdct, 'blocks', '-l', str(level), *extra, path], capture_output=True, text=True, check=True).stdout.splitlines()[1:]
        cur = [tuple(float(x) for x in l.split('\t')) for l in out]
        rows = cur if rows is None else [(a[0], a[1], min(a[2], b[2]), min(a[3], b[3])) for a, b in zip(rows, cur)]
    # (raw, wire, enc_s, dec_s)
    return [(int(r[0]), int(r[1]), r[2] / 1e9, r[3] / 1e9) for r in rows]

def blocks_lib(data, comp, dec, reps):
    res = []
    for off in range(0, len(data), BS):
        b = data[off:off + BS]
        z, ct = timed(lambda: comp(b), reps)
        if len(z) * 100 >= len(b) * 97:            # same store-if-it-doesn't-pay rule as AMDT
            res.append((len(b), len(b) + FRAME_OVERHEAD, ct, 0.0)); continue
        _, dt = timed(lambda: dec(z), reps)
        res.append((len(b), len(z) + FRAME_OVERHEAD, ct, dt))
    return res

def simulate(blocks, mbit, one_way_s, enc_threads=1, dec_threads=1):
    rate = mbit * 1e6 / 8
    enc_done = tx_done = dec_done = 0.0
    for raw, wire, e, d in blocks:
        enc_done += e / enc_threads
        tx_done = max(enc_done, tx_done) + wire / rate
        dec_done = max(tx_done + one_way_s, dec_done) + d / dec_threads
    return dec_done

def main():
    ap = argparse.ArgumentParser(); ap.add_argument('files', nargs='+'); ap.add_argument('--amdct', default='build/amdct')
    ap.add_argument('--rtt-ms', type=float, default=40); ap.add_argument('--reps', type=int, default=3)
    ap.add_argument('--rates', default='10,50,100,1000,10000'); ap.add_argument('--zstd', action='store_true', help='also model AMDT codec 16 (zstd + transforms)'); a = ap.parse_args()
    rates = [float(x) for x in a.rates.split(',')]
    ow = a.rtt_ms / 2000
    print(f"link model: one-way latency {a.rtt_ms/2:.0f} ms, pipelined per 256 KiB block; times in seconds (lower is better)")
    for path in a.files:
        data = open(path, 'rb').read()
        plain = [(min(BS, len(data) - o), min(BS, len(data) - o), 0.0, 0.0) for o in range(0, len(data), BS)]
        cands = {'plain': plain}
        cands['amdt-1'] = blocks_amdt(a.amdct, path, 1, a.reps)
        cands['amdt-2'] = blocks_amdt(a.amdct, path, 2, a.reps)
        if a.zstd:   # optional zstd backend (codec 16) with and without the per-block transform search
            for zl in (1, 3):
                cands[f'amdt-z{zl}'] = blocks_amdt(a.amdct, path, 1, a.reps, ('-z', str(zl)))
            cands['amdt-z3nx'] = blocks_amdt(a.amdct, path, 1, a.reps, ('-z', '3', '--no-xf'))
        cands['lz4-1'] = blocks_lib(data, lambda x: lz4.block.compress(x, store_size=False), lambda z: lz4.block.decompress(z, uncompressed_size=BS), a.reps)
        for L in (1, 3):
            c = zstandard.ZstdCompressor(level=L); d = zstandard.ZstdDecompressor()
            cands[f'zstd-{L}'] = blocks_lib(data, c.compress, d.decompress, a.reps)
        print(f"\n{os.path.basename(path)}  ({len(data)/1e6:.1f} MB)")
        print("%-9s %8s %9s %9s | " % ('codec', 'wire %', 'enc MB/s', 'dec MB/s') + ' '.join('%8s' % (f'{r:g}Mb/s') for r in rates))
        for name, bl in cands.items():
            wire = sum(b[1] for b in bl); et = sum(b[2] for b in bl); dt = sum(b[3] for b in bl)
            print("%-9s %8.2f %9s %9s | " % (name, 100 * wire / len(data), '-' if not et else f'{len(data)/1e6/et:.0f}', '-' if not dt else f'{len(data)/1e6/dt:.0f}')
                  + ' '.join('%8.3f' % simulate(bl, r, ow) for r in rates))
        # what a link-adaptive sender could achieve: the best candidate (including plain) at each link speed
        best = [min(cands, key=lambda n: simulate(cands[n], r, ow)) for r in rates]
        print("%-9s %8s %9s %9s | " % ('best', '', '', '') + ' '.join('%8s' % b for b in best))
main()
