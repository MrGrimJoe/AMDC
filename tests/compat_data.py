"""Deterministic test inputs shared by gen_compat_vectors.py and test_compat_vectors.py. Pure integer math (no `random`) so the bytes are
identical on every Python version and platform."""
import hashlib, struct

class Rng:
    def __init__(self, seed): self.s = seed & (2**64 - 1)
    def next(self):
        s = self.s; s ^= s >> 12; s ^= (s << 25) & (2**64 - 1); s ^= s >> 27; self.s = s
        return (s * 2685821657736338717) & (2**64 - 1)
    def below(self, n): return (self.next() >> 33) % n

def make_inputs():
    r = Rng(12345)
    words = [b'alpha ', b'beta ', b'gamma\n', b'delta ', b'transfer ', b'block ']
    text = b''.join(words[r.below(len(words))] for _ in range(20000))[:100000]
    rec = bytearray(); ts = 1700000000000
    for i in range(6000):
        ts += 1 + r.below(50); rec += struct.pack('<IQiH', i, ts, 1000 + r.below(7) - 3, (i * 3) & 0xFFFF)
    noise = bytes(r.below(256) for _ in range(20000))
    mixed = bytes(rec[:30000]) + noise[:10000] + b'xyz' * 10000
    return {'text': text, 'records': bytes(rec), 'random': noise, 'zeros': bytes(300000), 'empty': b'', 'mixed': mixed}

def sha(b): return hashlib.sha256(b).hexdigest()
