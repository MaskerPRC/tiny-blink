#!/usr/bin/env python3
"""tiny-blink 手术第一层：把 patches/*.patch 依序应用到 vendor 源树。

原则：vendor 源树保持"原味 tarball + 补丁"状态，任何源码修改都必须以
patch 文件存在（删除目录等结构手术走 tools/surgery/*.py），保证可重放、
可 diff、可回滚。

实现注意（都是踩过的坑）：
- 用原生 git.exe 且每次 -c core.autocrlf=false：vendor 树在本仓库内，
  全局 core.autocrlf=true 会把补丁落盘成 CRLF 污染行尾。
- 不用 MSYS 的 patch.exe：原生进程 spawn MSYS 二进制 + 继承 stdin 会挂死。
- stdout/stderr 必须 PIPE：不要让子进程继承流。

用法: python tools/apply_patches.py          # 应用所有补丁（幂等，已应用的跳过）
      python tools/apply_patches.py --revert # 逆序全部回滚
"""
import glob
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CR = os.path.join(ROOT, 'vendor', 'chromium-49.0.2623.112')

BASE = ['git', '-c', 'core.autocrlf=false', '-c', 'core.safecrlf=false',
        'apply', '-p1', '--whitespace=nowarn']


def run_git_apply(patch, reverse=False, check_only=False):
    cmd = BASE + (['-R'] if reverse else []) + (['--check'] if check_only else []) + [patch]
    p = subprocess.run(cmd, cwd=CR, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if p.returncode != 0 and not check_only:
        sys.stderr.write(p.stderr.decode('utf-8', 'replace'))
    return p.returncode


def main():
    revert = '--revert' in sys.argv
    patches = sorted(glob.glob(os.path.join(ROOT, 'patches', '*.patch')))
    if not patches:
        print('no patches found')
        return 0
    if revert:
        patches.reverse()

    for p in patches:
        name = os.path.basename(p)
        if revert:
            if run_git_apply(p, reverse=True, check_only=True) == 0:
                run_git_apply(p, reverse=True)
                print('reverted:', name)
            else:
                print('not applied, skip:', name)
            continue
        # "already applied" is tested first on purpose: a hunk that appends at
        # the end of a function (0007) still has matching context after it was
        # applied - a forward check succeeds too, and applying again would
        # paste the block in a second time.
        if run_git_apply(p, reverse=True, check_only=True) == 0:
            if run_git_apply(p, check_only=True) == 0:
                print('warning: %s passes both checks (append-at-end hunk), treating as applied' % name,
                      file=sys.stderr)
            print('already applied, skip:', name)
        elif run_git_apply(p, check_only=True) == 0:
            run_git_apply(p)
            print('applied:', name)
        else:
            print('FAILED to apply (tree drifted?):', name, file=sys.stderr)
            return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
