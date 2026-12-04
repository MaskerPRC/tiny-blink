#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Batch version of make_patch.py: one pass through the tarball.

    python tools/make_patches.py <first_number> <name-slug> <rel path> [<rel path> ...]

Writes patches/<NNNN>-<slug>-<n>.patch for every modified tree file (same
format and replay check as make_patch.py). Skips unchanged files.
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
    if len(sys.argv) < 4:
        print(__doc__)
        return 1
    first = int(sys.argv[1])
    slug = sys.argv[2]
    rels = [p.replace('\\', '/') for p in sys.argv[3:]]
    pristine = {}
    with tarfile.open(TARBALL, 'r|xz') as tar:
        wanted = set(MEMBER_ROOT + '/' + r for r in rels)
        for member in tar:
            if member.name in wanted:
                pristine[member.name[len(MEMBER_ROOT) + 1:]] = tar.extractfile(member).read()
    tmp = os.path.join(ROOT, 'out_logs', 'make_patch')
    n = first
    ok = 0
    for rel in rels:
        cur_path = os.path.join(CR, rel)
        if not os.path.isfile(cur_path):
            print('no such tree file:', rel, file=sys.stderr)
            continue
        if rel not in pristine:
            print('not in tarball:', rel, file=sys.stderr)
            continue
        with io.open(cur_path, 'rb') as f:
            current = f.read()
        BOM = bytes([0xEF, 0xBB, 0xBF])
        if current.startswith(BOM) and not pristine[rel].startswith(BOM):
            current = current[3:]
        if pristine[rel].replace(b'\r\n', b'\n') == current.replace(b'\r\n', b'\n'):
            print('unchanged:', rel)
            continue
        for side, data in (('a', pristine[rel]), ('b', current)):
            d = os.path.join(tmp, side, os.path.dirname(rel) or '.')
            os.makedirs(d, exist_ok=True)
            with io.open(os.path.join(tmp, side, rel), 'wb') as f:
                f.write(data.replace(b'\r\n', b'\n'))
        p = subprocess.run(['git', '-c', 'core.autocrlf=false', 'diff', '--no-index',
                            '--no-prefix', '--binary', '--', 'a/' + rel, 'b/' + rel],
                           cwd=tmp, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        text = p.stdout.decode('utf-8', 'surrogateescape')
        if not text.startswith('diff --git a/'):
            print('unexpected diff output for', rel, p.stderr.decode('utf-8', 'replace'), file=sys.stderr)
            continue
        # name = slug + the file's path below third_party/WebKit/Source/ (or
        # build/), so modules/modules.gni and bindings/modules/modules.gni,
        # web/BUILD.gn and modules/BUILD.gn ... never collide
        base = rel
        for pre in ('third_party/WebKit/Source/', 'third_party/WebKit/public/', 'build/'):
            if base.startswith(pre):
                base = base[len(pre):]
                break
        out = os.path.join(ROOT, 'patches', '%04d-%s-%s.patch' % (n, slug, base.replace('/', '_').replace('.', '-')))
        with io.open(out, 'w', encoding='utf-8', newline='\n', errors='surrogateescape') as f:
            f.write(text)
        q = subprocess.run(['git', '-c', 'core.autocrlf=false', 'apply', '-p1', '-R',
                            '--check', '--whitespace=nowarn', out], cwd=CR,
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if q.returncode != 0:
            print('does not reverse-apply:', out, q.stderr.decode('utf-8', 'replace'), file=sys.stderr)
            continue
        plus = sum(1 for l in text.splitlines() if l.startswith('+') and not l.startswith('+++'))
        minus = sum(1 for l in text.splitlines() if l.startswith('-') and not l.startswith('---'))
        print('%s: %s (+%d -%d), replay check ok' % (os.path.basename(out), rel, plus, minus))
        n += 1
        ok += 1
    print('%d patch(es), next number %d' % (ok, n))
    return 0


if __name__ == '__main__':
    sys.exit(main())
