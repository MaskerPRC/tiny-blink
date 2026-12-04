#!/usr/bin/env python3
"""Compile ONE of our sources with the exact flags of the tiny_full target,
without touching the real build outputs.

For iterating on a new .cc until it is warning-free (the target builds with
/WX): edit, run this, fix, repeat. Nothing is linked or copied into the
chromium tree; the .obj goes to %TEMP%/tiny_cc_check.

usage:
  python tools/cc_check.py src/tiny_theme.cc [more.cc ...]

Exit code: 0 when every file compiled clean (warnings allowed are only the
/WX-neutral ones the target already carries), 1 otherwise. Prints the
diagnostics with file:line.
"""
import json
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CR = os.path.join(ROOT, 'vendor', 'chromium-49.0.2623.112')
OUT = os.path.join(CR, 'out', 'smoke')
COMPDB_JSON = os.path.join(ROOT, 'out_logs', 'probe', 'cxx_tiny_full.json')
TMPDIR = os.path.join(os.environ.get('TEMP', '.'), 'tiny_cc_check')


def win(p):
    return os.path.abspath(p).replace('/', '\\')


def main():
    files = [a for a in sys.argv[1:] if not a.startswith('-')]
    extra = [a for a in sys.argv[1:] if a.startswith('-')]  # e.g. -I<dir>: appended to cl
    if not files:
        print(__doc__)
        return 1
    with open(COMPDB_JSON) as f:
        cmd = f.read().strip()
    prefix = cmd.split(' /c ')[0].replace('/showIncludes ', '') + ' ' + ' '.join(extra)
    os.makedirs(TMPDIR, exist_ok=True)
    failed = 0
    for src in files:
        src = os.path.join(ROOT, src) if not os.path.isabs(src) else src
        obj = os.path.join(TMPDIR, os.path.splitext(os.path.basename(src))[0] + '.obj')
        full = '%s /c "%s" /Fo"%s" /Fd"%s"' % (
            prefix, win(src), win(obj), win(os.path.join(TMPDIR, 'cc.pdb')))
        env = dict(os.environ)
        env['VSLANG'] = '1033'  # english diagnostics
        p = subprocess.run(full, cwd=OUT, shell=True, env=env,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        text = p.stdout.decode('mbcs', 'replace')
        lines = [l for l in text.splitlines()
                 if re.search(r'(error|warning)\s+[A-Z]+\d+', l)
                 and 'D9025' not in l]  # D9025: /WX- overridden by /WX (target default)
        # cl prints "file(line): diag" lines; drop the /showIncludes noise
        if p.returncode != 0 or lines:
            failed += 1
            print('=== %s: FAIL (rc=%d)' % (os.path.basename(src), p.returncode))
            for l in lines[:80]:
                print(l)
        else:
            print('=== %s: OK' % os.path.basename(src))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
