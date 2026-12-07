#!/usr/bin/env python3
"""把仓库 src/ 同步进 chromium 树的 tiny/ 目录（vendor 树保持
"原味 + patches + synced-tiny" 三层状态；我们自己的代码永远以仓库为准）。

用法: python tools/sync_src.py   # 幂等；只更新有差异的文件
"""
import os
import shutil
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, 'src')
DEMOS = os.path.join(ROOT, 'demos')
DEST = os.path.join(ROOT, 'vendor', 'chromium-49.0.2623.112', 'tiny')
THEME = os.path.join(ROOT, 'tools', 'devtools_theme')
FRONTEND = os.path.join(ROOT, 'vendor', 'chromium-49.0.2623.112', 'out', 'devtools_fe')


HEADER_EXTS = ('.h', '.hpp', '.hh', '.inc')
SOURCE_EXTS = ('.cc', '.cpp', '.c')
_header_changed = [False]


def sync_dir(src_dir, dest_dir, keep=()):
    """Mirror src_dir into dest_dir. Names listed in `keep` (and everything
    under them) belong to another synced root and are never removed."""
    copied = skipped = removed = 0
    os.makedirs(dest_dir, exist_ok=True)
    src_names = set(os.listdir(src_dir))
    for name in src_names:
        s = os.path.join(src_dir, name)
        d = os.path.join(dest_dir, name)
        if os.path.isdir(s):
            c, k, r = sync_dir(s, d)
            copied += c
            skipped += k
            removed += r
            continue
        if os.path.exists(d) and open(s, 'rb').read() == open(d, 'rb').read():
            skipped += 1
            continue
        shutil.copyfile(s, d)
        copied += 1
        if s.lower().endswith(HEADER_EXTS):
            _header_changed[0] = True
    # remove stale files in dest that no longer exist in src
    for name in os.listdir(dest_dir):
        if name in src_names or name in keep:
            continue
            path = os.path.join(dest_dir, name)
            if os.path.isdir(path):
                shutil.rmtree(path)
            else:
                os.remove(path)
            removed += 1
    return copied, skipped, removed


def touch_sources(path):
    """ninja has no header dependencies in this environment (see env.sh):
    when a header changed, make it recompile every source."""
    n = 0
    for dirpath, _dirs, files in os.walk(path):
        for name in files:
            if name.lower().endswith(SOURCE_EXTS):
                os.utime(os.path.join(dirpath, name), None)
                n += 1
    return n


def sync_theme():
    """The built-in DevTools window wears its theme only when tiny_theme.js is
    next to the inspector.html it loads (the kernel injects it when the file is
    there). The front-end loaded from this tree is out/devtools_fe, built by
    Chromium's own script, which knows nothing of the theme - so the test suite
    (and anything else run from the tree) showed the front-end without it,
    while packages got it from tools/package.py --devtools. Keep the two theme
    files there too: what the tests load is then what ships."""
    if not os.path.isdir(FRONTEND):
        return 0
    copied = 0
    for name in ('tiny_theme.js', 'tiny_theme.css'):
        src = os.path.join(THEME, name)
        dst = os.path.join(FRONTEND, name)
        if not os.path.exists(src):
            continue
        if os.path.exists(dst) and open(src, 'rb').read() == open(dst, 'rb').read():
            continue
        shutil.copyfile(src, dst)
        copied += 1
    return copied


def main():
    if not os.path.isdir(SRC):
        print('no src/ dir', file=sys.stderr)
        return 1
    # cl 19.00 reads BOM-less UTF-8 as GBK and can silently comment out code
    # (see tools/ensure_bom.py); keep every synced source BOM-ed.
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import ensure_bom
    ensure_bom.main()
    copied, skipped, removed = sync_dir(SRC, DEST, keep=('demos',))
    print('synced src/ -> tiny/: %d copied, %d unchanged, %d removed' %
          (copied, skipped, removed))
    if os.path.isdir(DEMOS):
        d, s, r = sync_dir(DEMOS, os.path.join(DEST, 'demos'))
        print('synced demos/ -> tiny/demos/: %d copied, %d unchanged, %d removed' % (d, s, r))
    if _header_changed[0]:
        print('header changed: touched %d sources so ninja recompiles them' % touch_sources(DEST))
    themed = sync_theme()
    if os.path.isdir(FRONTEND):
        print('theme -> out/devtools_fe: %d copied, %d already there' %
              (themed, 2 - themed))
    return 0


if __name__ == '__main__':
    sys.exit(main())
