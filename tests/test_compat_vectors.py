#!/usr/bin/env python3
"""Decodes the committed golden vectors (produced by OLDER builds) with the CURRENT build and checks the plaintext hash.
Needs build/amdct and build/amdcf (make build/amdct build/amdcf).
Usage: test_compat_vectors.py BUILD_DIR"""
import json, os, subprocess, sys, tempfile
sys.path.insert(0, os.path.dirname(__file__)); import compat_data as D
B = sys.argv[1] if len(sys.argv) > 1 else 'build'
for _t in ('amdct', 'amdcf'):
    if not os.path.exists(os.path.join(B, _t)):
        sys.exit('missing %s/%s: build it first with: make build/amdct build/amdcf' % (B, _t))
V = os.path.join(os.path.dirname(__file__), 'vectors', 'v0.1')
man = json.load(open(os.path.join(V, 'manifest.json'))); inputs = D.make_inputs(); tmp = tempfile.mkdtemp(); fails = 0; n = 0
for name, m in man.items():
    check_plain = D.sha(inputs[name]) == m['plain_sha256']
    if not check_plain: print('FAIL: generator no longer reproduces', name); fails += 1
    for f, kind in m['files'].items():
        out = os.path.join(tmp, 'o'); tool = os.path.join(B, 'amdct' if kind == 'amdt' else 'amdcf')
        r = subprocess.run([tool, 'dec' if kind == 'amdt' else 'decompress', os.path.join(V, f), out], capture_output=True)
        got = open(out, 'rb').read() if os.path.exists(out) else b''
        n += 1
        if r.returncode != 0 or D.sha(got) != m['plain_sha256'] or len(got) != m['size']: fails += 1; print('FAIL:', f)
        if os.path.exists(out): os.unlink(out)
print('compat vectors: %d old-build files decoded by the current build, %d failed' % (n, fails)); sys.exit(1 if fails else 0)
