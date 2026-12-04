#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Turn a modified vendor-tree file into a replayable patch.

    python tools/make_patch.py <path relative to the chromium tree> <out.patch>

The pristine copy is extracted from the official tarball (vendor/
chromium-49.0.2623.112.tar.xz), diffed against the working tree with LF
line endings, and written in `git apply -p1` format - the format
tools/apply_patches.py replays. Run it after editing a tree file by hand;
the patch file is the durable record of the change.

Line endings are normalized to LF on both sides so the patch never carries
CRLF noise, and the result is checked by `git apply --check -R` against the
tree (the tree already contains the change).
"""
import io
import os
import subprocess
import sys
import tarfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CR = os.path.join(ROOT, 'vendor', 'chromium-49.0.2623.112')
TARBALL = os.path.join(ROOT, 'vendor', 'chromium-49.0.2623.112.tar.xz')
MEMBER_ROOT = 'chromium-49.0.2623.112'


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 1
    rel, out = sys.argv[1].replace('\\', '/'), os.path.abspath(sys.argv[2])
    cur_path = os.path.join(CR, rel)
    if not os.path.isfile(cur_path):
        print('no such tree file:', cur_path, file=sys.stderr)
        return 1
    pristine = None
    with tarfile.open(TARBALL, 'r|xz') as tar:
        for member in tar:
            if member.name == MEMBER_ROOT + '/' + rel:
                pristine = tar.extractfile(member).read()
                break
    if pristine is None:
        print('not in tarball:', rel, file=sys.stderr)
        return 1
    with io.open(cur_path, 'rb') as f:
        current = f.read()
    BOM = bytes([0xEF, 0xBB, 0xBF])
    if current.startswith(BOM) and not pristine.startswith(BOM):
        current = current[3:]  # stray BOM from an editor: not part of the change
    if pristine.replace(b'\r\n', b'\n') == current.replace(b'\r\n', b'\n'):
        print('unchanged:', rel)
        return 1
    tmp = os.path.join(ROOT, 'out_logs', 'make_patch')
    os.makedirs(os.path.join(tmp, 'a', os.path.dirname(rel) or '.'), exist_ok=True)
    os.makedirs(os.path.join(tmp, 'b', os.path.dirname(rel) or '.'), exist_ok=True)
    pa = os.path.join(tmp, 'a', rel)
    pb = os.path.join(tmp, 'b', rel)
    with io.open(pa, 'wb') as f:
        f.write(pristine.replace(b'\r\n', b'\n'))
    with io.open(pb, 'wb') as f:
        f.write(current.replace(b'\r\n', b'\n'))
    p = subprocess.run(['git', '-c', 'core.autocrlf=false', 'diff', '--no-index',
                        '--no-prefix', '--binary', '--', 'a/' + rel, 'b/' + rel],
                       cwd=tmp, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    text = p.stdout.decode('utf-8', 'surrogateescape')
    text = text.replace('--- a/', '--- a/', 1).replace('+++ b/', '+++ b/', 1)
    if not text.startswith('diff --git a/'):
        print('unexpected diff output', p.stderr.decode('utf-8', 'replace'), file=sys.stderr)
        return 1
    with io.open(out, 'w', encoding='utf-8', newline='\n', errors='surrogateescape') as f:
        f.write(text)
    # replay check: the patch must reverse-apply cleanly to the modified tree
    q = subprocess.run(['git', '-c', 'core.autocrlf=false', 'apply', '-p1', '-R',
                        '--check', '--whitespace=nowarn', out], cwd=CR,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if q.returncode != 0:
        print('patch does not reverse-apply to the tree:', q.stderr.decode('utf-8', 'replace'),
              file=sys.stderr)
        return 1
    added = sum(1 for l in text.split('\n') if l.startswith('+') and not l.startswith('+++'))
    removed = sum(1 for l in text.split('\n') if l.startswith('-') and not l.startswith('---'))
    print('%s: %s (+%d -%d), replay check ok' % (os.path.basename(out), rel, added, removed))
    return 0


if __name__ == '__main__':
    sys.exit(main())
