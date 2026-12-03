#!/usr/bin/env python3
"""Regenerates tests/vectors/v0.1/ with binaries from OLDER commits (how the golden vectors were made):
  gen_compat_vectors.py --old-amdt DIR_WITH_AMDCT --old-main DIR_WITH_AMDCF
They are committed so CI can prove that today's build still decodes what yesterday's build produced, without building old commits."""
import argparse, json, os, subprocess, sys
sys.path.insert(0, os.path.dirname(__file__)); import compat_data as D
ap = argparse.ArgumentParser(); ap.add_argument('--old-amdt', required=True); ap.add_argument('--old-main', required=True)
ap.add_argument('--out', default=os.path.join(os.path.dirname(__file__), 'vectors', 'v0.1')); a = ap.parse_args()
os.makedirs(a.out, exist_ok=True); man = {}
tmp = os.path.join(a.out, '_in')
for name, data in D.make_inputs().items():
    open(tmp, 'wb').write(data); man[name] = {'plain_sha256': D.sha(data), 'size': len(data), 'files': {}}
    for lvl in ('1', '2'):
        f = '%s.l%s.amdt' % (name, lvl)
        subprocess.run([os.path.join(a.old_amdt, 'amdct'), 'enc', '-l', lvl, tmp, os.path.join(a.out, f)], check=True, capture_output=True); man[name]['files'][f] = 'amdt'
        f = '%s.l%s.amdcf' % (name, lvl)
        subprocess.run([os.path.join(a.old_main, 'amdcf'), 'compress', '-l', lvl, '-j', '1', tmp, os.path.join(a.out, f)], check=True, capture_output=True); man[name]['files'][f] = 'amdcf'
os.unlink(tmp)
json.dump(man, open(os.path.join(a.out, 'manifest.json'), 'w'), indent=1, sort_keys=True); print('wrote', len(man), 'inputs')
