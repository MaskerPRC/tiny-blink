#!/usr/bin/env python3
"""tiny-blink 二进制依赖获取器。

官方 tarball 不含任何二进制（当年由 depot_tools hooks 下载）。本脚本按
DEPS 里钉死的 revision 从 googlesource +archive 通道拉取，落到源树内
路径必须与 BUILD.gn 引用一致。幂等：已存在则跳过。

用法: python tools/fetch_bindeps.py [name ...]   # 不带参数 = 全部
"""
import os
import subprocess
import sys
import tarfile
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CR = os.path.join(ROOT, 'vendor', 'chromium-49.0.2623.112')

GS = 'https://chromium.googlesource.com'

# name -> (archive_url, dest_in_tree)
# revision 一律与 M49 DEPS 钉死的 hash 一致，禁止用 HEAD。
DEPS = {
    'bison': (GS + '/chromium/deps/bison/+archive/083c9a45e4affdd5464ee2b224c2df649c6e26c3.tar.gz',
              'third_party/bison'),
    'gperf': (GS + '/chromium/deps/gperf/+archive/d892d79f64f9449770443fb06da49b5a1e5d33c1.tar.gz',
              'third_party/gperf'),
    # 按需追加：cygwin 等只在实际报缺时再补。
}


def fetch(name, url, dest):
    dest_abs = os.path.join(CR, dest)
    if os.path.exists(dest_abs) and os.listdir(dest_abs):
        print('exists, skip:', name, '->', dest)
        return True
    print('fetching:', name)
    with tempfile.TemporaryFile() as tmp:
        rc = subprocess.run(['curl', '-sS', '-L', '--retry', '3', '-o', '-', url],
                            stdout=tmp).returncode
        if rc != 0:
            print('download failed:', name, file=sys.stderr)
            return False
        tmp.seek(0)
        os.makedirs(dest_abs, exist_ok=True)
        try:
            with tarfile.open(fileobj=tmp, mode='r:gz') as tar:
                tar.extractall(dest_abs)
        except tarfile.ReadError:
            print('not a tar.gz (repo may need git clone fallback):', name,
                  file=sys.stderr)
            return False
    print('fetched:', name, '->', dest)
    return True


def main():
    wanted = sys.argv[1:] or list(DEPS)
    ok = True
    for name in wanted:
        if name not in DEPS:
            print('unknown dep:', name, file=sys.stderr)
            ok = False
            continue
        url, dest = DEPS[name]
        if not fetch(name, url, dest):
            ok = False
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
