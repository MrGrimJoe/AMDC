#!/usr/bin/env python3
"""Reference AMDT-over-HTTP: standard Accept-Encoding / Content-Encoding negotiation (see docs/AMDT-over-HTTP.md).

  amdt_http.py serve --root DIR [--port 8080] [--amdct build/amdct]
  amdt_http.py get URL OUT [--amdct build/amdct] [--no-amdt]

Content-coding tokens (private, not IANA-registered):
  amdt-z  AMDT stream that may use every codec this build knows, including codec 16 (zstd + transforms)
  amdt    AMDT stream restricted to the built-in codecs (raw / LZ4-format / fill)
A client that does not offer either token gets the file unchanged (identity), so plain clients (curl, browsers) keep working.
The server compresses on the fly by piping the file through `amdct enc`, so output starts flowing immediately; the client pipes
the body into `amdct dec` as it arrives. AMDT's per-block checks mean a damaged or truncated body can never produce wrong data."""
import argparse, http.client, http.server, os, re, shutil, subprocess, sys, urllib.parse

SKIP_EXT = {'.gz', '.tgz', '.zip', '.7z', '.rar', '.xz', '.bz2', '.zst', '.jpg', '.jpeg', '.png', '.gif', '.webp', '.mp3', '.mp4',
            '.mkv', '.webm', '.ogg', '.aac', '.pdf', '.docx', '.xlsx', '.pptx', '.apk', '.jar'}
MIN_SIZE = 1024   # below this the framing is not worth it

def parse_accept_encoding(h):
    """-> {token: q} (lower-cased). Missing q means 1.0; q=0 means "not acceptable"."""
    out = {}
    for part in (h or '').split(','):
        m = re.match(r'^\s*([A-Za-z0-9._*-]+)\s*(?:;\s*q\s*=\s*([0-9.]+))?\s*$', part)
        if m:
            try: out[m.group(1).lower()] = float(m.group(2)) if m.group(2) else 1.0
            except ValueError: pass
    return out

def choose_coding(accept, path, size, has_range):
    """Pick 'amdt-z', 'amdt' or None (identity)."""
    if has_range or size < MIN_SIZE or os.path.splitext(path)[1].lower() in SKIP_EXT: return None
    for tok in ('amdt-z', 'amdt'):
        if accept.get(tok, 0) > 0: return tok
    return None

def make_handler(root, amdct):
    class H(http.server.BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'
        server_version = 'amdt-http/0.1'
        def log_message(self, fmt, *a): pass
        def _file(self):
            p = os.path.normpath(os.path.join(root, urllib.parse.unquote(urllib.parse.urlparse(self.path).path).lstrip('/')))
            if not (p == root or p.startswith(root + os.sep)) or not os.path.isfile(p): return None
            return p
        def do_HEAD(self): self._serve(head=True)
        def do_GET(self): self._serve(head=False)
        def _serve(self, head):
            p = self._file()
            if p is None:
                self.send_response(404); self.send_header('Content-Length', '0'); self.end_headers(); return
            size = os.path.getsize(p)
            coding = choose_coding(parse_accept_encoding(self.headers.get('Accept-Encoding')), p, size, 'Range' in self.headers)
            self.send_response(200)
            self.send_header('Vary', 'Accept-Encoding')
            self.send_header('Content-Type', 'application/octet-stream')
            if coding is None:
                self.send_header('Content-Length', str(size)); self.end_headers()
                if not head:
                    with open(p, 'rb') as f: shutil.copyfileobj(f, self.wfile, 1 << 20)
                return
            # compressed length is not known up front: close-delimited body, original size advertised separately
            self.send_header('Content-Encoding', coding)
            self.send_header('X-Original-Length', str(size))
            self.send_header('Connection', 'close'); self.close_connection = True
            self.end_headers()
            if head: return
            args = [amdct, 'enc', '-j', '1'] + (['-z', '3'] if coding == 'amdt-z' else ['-l', '1']) + [p, '-']
            enc = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
            try:
                shutil.copyfileobj(enc.stdout, self.wfile, 1 << 18)
            except (BrokenPipeError, ConnectionResetError): enc.kill()
            finally: enc.wait()
    return H

def get(url, out, amdct, offer=True):
    u = urllib.parse.urlparse(url)
    conn = http.client.HTTPConnection(u.hostname, u.port or 80, timeout=60)
    conn.request('GET', u.path or '/', headers={'Accept-Encoding': 'amdt-z, amdt' if offer else 'identity'})
    r = conn.getresponse()
    if r.status != 200: raise SystemExit('HTTP %d' % r.status)
    enc = (r.getheader('Content-Encoding') or '').lower()
    if enc in ('amdt', 'amdt-z'):
        dec = subprocess.Popen([amdct, 'dec', '-', out], stdin=subprocess.PIPE, stderr=subprocess.PIPE)
        wire = 0
        try:
            while True:
                b = r.read(1 << 16)
                if not b: break
                dec.stdin.write(b); wire += len(b)
            dec.stdin.close()
        except BrokenPipeError: pass
        err = dec.stderr.read().decode(); rc = dec.wait()
        if rc != 0:
            try: os.unlink(out)
            except OSError: pass
            raise SystemExit('decode failed (%s): %s' % (enc, err.strip()))
        return enc, wire, os.path.getsize(out)
    with open(out, 'wb') as f: n = shutil.copyfileobj(r, f)
    return 'identity', os.path.getsize(out), os.path.getsize(out)

if __name__ == '__main__':
    ap = argparse.ArgumentParser(); sub = ap.add_subparsers(dest='cmd', required=True)
    s = sub.add_parser('serve'); s.add_argument('--root', required=True); s.add_argument('--port', type=int, default=8080); s.add_argument('--amdct', default='build/amdct')
    g = sub.add_parser('get'); g.add_argument('url'); g.add_argument('out'); g.add_argument('--amdct', default='build/amdct'); g.add_argument('--no-amdt', action='store_true')
    a = ap.parse_args()
    if a.cmd == 'serve':
        srv = http.server.ThreadingHTTPServer(('127.0.0.1', a.port), make_handler(os.path.realpath(a.root), a.amdct))
        print('serving %s on http://127.0.0.1:%d (Accept-Encoding: amdt-z / amdt)' % (a.root, a.port), flush=True); srv.serve_forever()
    else:
        enc, wire, size = get(a.url, a.out, a.amdct, not a.no_amdt)
        print('%s: %d bytes on the wire -> %d bytes written' % (enc, wire, size))
