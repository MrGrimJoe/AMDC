#!/usr/bin/env python3
"""AMDT-over-HTTP end-to-end: plain clients get identity, AMDT clients get a compressed stream that decodes byte-identically,
q=0 / Range / tiny / already-compressed files fall back to identity, a damaged body is rejected. Usage: test_http.py BUILD_DIR"""
import hashlib, http.client, os, random, struct, subprocess, sys, tempfile, threading, time, socket
sys.path.insert(0, os.path.join(os.path.dirname(__file__), '..', 'tools'))
import amdt_http as H

B = sys.argv[1] if len(sys.argv) > 1 else 'build'; AMDCT = os.path.join(B, 'amdct')
if not os.path.exists(AMDCT): sys.exit('missing %s: build it first with: make build/amdct' % AMDCT)
root = tempfile.mkdtemp(); random.seed(5)
rec = bytearray(); ts = 1700000000000
for i in range(40000):
    ts += random.randint(1, 50); rec += struct.pack('<IQiH', i, ts, 1000 + random.randint(-3, 3), i * 3 & 0xFFFF)
files = {'records.bin': bytes(rec), 'text.txt': ''.join(random.choice(['alpha ', 'beta ', 'gamma\n']) for _ in range(200000)).encode(),
         'tiny.txt': b'hello', 'noise.bin': os.urandom(300000), 'archive.zip': bytes(rec)[:50000]}
for n, d in files.items(): open(os.path.join(root, n), 'wb').write(d)
s = socket.socket(); s.bind(('127.0.0.1', 0)); port = s.getsockname()[1]; s.close()
import http.server
srv = http.server.ThreadingHTTPServer(('127.0.0.1', port), H.make_handler(os.path.realpath(root), AMDCT))
threading.Thread(target=srv.serve_forever, daemon=True).start(); time.sleep(0.2)
fails = 0
def check(c, msg):
    global fails
    if not c: fails += 1; print('FAIL', msg)
def fetch(name, accept=None, rng=None, method='GET'):
    c = http.client.HTTPConnection('127.0.0.1', port, timeout=30); h = {}
    if accept is not None: h['Accept-Encoding'] = accept
    if rng: h['Range'] = rng
    c.request(method, '/' + name, headers=h); r = c.getresponse(); body = r.read(); return r, body
def frame_codecs(stream):
    cs, pos = set(), 24
    while pos + 14 <= len(stream):
        plen = struct.unpack_from('<I', stream, pos + 10)[0]
        if stream[pos] == 0: cs.add(stream[pos + 1])
        pos += 14 + plen + 8
    return cs

# 1. plain client: identity, exact bytes, Vary set
r, b = fetch('records.bin'); check(r.status == 200 and b == files['records.bin'] and not r.getheader('Content-Encoding') and r.getheader('Vary') == 'Accept-Encoding', 'identity')
# 2. amdt-z client: compressed body, header, decodes identically, uses codec 16
r, b = fetch('records.bin', 'gzip, amdt-z, amdt'); check(r.getheader('Content-Encoding') == 'amdt-z' and b[:4] == b'AMDT' and len(b) < len(files['records.bin']) // 3, 'amdt-z response')
check(16 in frame_codecs(b), 'codec 16 used for amdt-z'); open(root + '/_o', 'wb').write(b)
d = subprocess.run([AMDCT, 'dec', root + '/_o', root + '/_d'], capture_output=True); check(d.returncode == 0 and open(root + '/_d', 'rb').read() == files['records.bin'], 'amdt-z decodes identically')
# 3. amdt-only client: built-in codecs only (no codec 16)
r, b = fetch('text.txt', 'amdt'); check(r.getheader('Content-Encoding') == 'amdt' and 16 not in frame_codecs(b), 'amdt-only uses no zstd codec')
open(root + '/_o', 'wb').write(b); subprocess.run([AMDCT, 'dec', root + '/_o', root + '/_d'], check=True); check(open(root + '/_d', 'rb').read() == files['text.txt'], 'amdt-only decodes identically')
# 4. fallbacks to identity
for name, acc, rng, why in [('records.bin', 'amdt-z;q=0, amdt;q=0', None, 'q=0'), ('records.bin', 'amdt-z', 'bytes=0-99', 'Range'), ('tiny.txt', 'amdt-z', None, 'tiny file'),
                            ('archive.zip', 'amdt-z', None, 'already compressed type'), ('records.bin', 'gzip', None, 'unrelated coding')]:
    r, b = fetch(name, acc, rng); check(r.status == 200 and not r.getheader('Content-Encoding') and (len(b) == len(files[name])), 'identity fallback: ' + why)
# 5. incompressible file is not expanded beyond framing
r, b = fetch('noise.bin', 'amdt-z'); check(len(b) < len(files['noise.bin']) + 2000, 'random data not expanded'); open(root + '/_o', 'wb').write(b)
subprocess.run([AMDCT, 'dec', root + '/_o', root + '/_d'], check=True); check(open(root + '/_d', 'rb').read() == files['noise.bin'], 'random data identical')
# 6. HEAD, 404, path traversal
r, b = fetch('records.bin', 'amdt-z', method='HEAD'); check(r.status == 200 and r.getheader('Content-Encoding') == 'amdt-z' and b == b'', 'HEAD')
r, _ = fetch('nope.bin'); check(r.status == 404, '404'); r, _ = fetch('..%2f..%2fetc%2fpasswd', 'amdt-z'); check(r.status == 404, 'path traversal blocked')
# 7. client tool end to end, plain and AMDT
out = root + '/_get'; enc, wire, size = H.get('http://127.0.0.1:%d/records.bin' % port, out, AMDCT); check(enc == 'amdt-z' and open(out, 'rb').read() == files['records.bin'] and wire < size // 3, 'client get amdt-z')
enc, wire, size = H.get('http://127.0.0.1:%d/records.bin' % port, out, AMDCT, offer=False); check(enc == 'identity' and open(out, 'rb').read() == files['records.bin'], 'client get identity')
# 8. damaged body is rejected, never wrong output
r, b = fetch('records.bin', 'amdt-z'); bad = bytearray(b); bad[len(bad) // 2] ^= 0x40; open(root + '/_o', 'wb').write(bad)
d = subprocess.run([AMDCT, 'dec', root + '/_o', root + '/_d'], capture_output=True)
check(d.returncode != 0 or open(root + '/_d', 'rb').read() == files['records.bin'], 'damaged body never yields wrong output')
# 9. Accept-Encoding parsing
check(H.parse_accept_encoding('gzip;q=0.5, AMDT-Z, amdt;q=0') == {'gzip': 0.5, 'amdt-z': 1.0, 'amdt': 0.0}, 'parse_accept_encoding')
srv.shutdown(); print('http: all checks passed' if not fails else 'http: %d FAILED' % fails); sys.exit(1 if fails else 0)
