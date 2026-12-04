#!/usr/bin/env python3
"""源文件卫生检查（幂等）：

1. 给所有含非 ASCII 字符的自有源文件补 UTF-8 BOM。
   为什么必须有 BOM：本工程的编译器是 VS2015 RTM（cl 19.00.23026），没有
   `/source-charset:utf-8`。无 BOM 的 UTF-8 源文件会被 cl 按系统 ANSI 代码页
   （中文系统是 GBK/936）解码：UTF-8 中文每字 3 字节，GBK 每字 2 字节，一旦
   注释里高字节数量为奇数，紧跟其后的 `*/` 会被当成双字节字符的后半吞掉，
   注释一直延伸到下一个 `*/` —— 中间的整段代码被静默当成注释编译掉
   （2026-11-27 demos/baidu-search/main.cc 的 --dump 分支就这么"消失"过，
   现象是 obj 里没有新代码、程序落进消息循环）。带 BOM 后 cl 按 UTF-8 读。

2. 报告普通窄字符串字面量里的非 ASCII 字符（必须写成 u8"..."）。
   带 BOM 后 cl 把源码当 UTF-8，但普通 "..." 字面量仍会被转成系统 ANSI
   代码页：传给 tiny 的 "utf-8" 字符串在 GBK 系统上就不再是 UTF-8 了
   （窗口标题变成乱码）。u8"..." 字面量才保证是 UTF-8 字节。

sync_src.py 在同步前调用它，所以树内副本同样带 BOM。

用法: python tools/ensure_bom.py [--check]
"""
import io
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DIRS = ['src', 'demos']
EXTS = ('.cc', '.cpp', '.c', '.h', '.hpp', '.inc', '.py')  # not .gn: GN rejects a BOM
BOM = b'\xef\xbb\xbf'
LITERAL = re.compile(r'(u8)?"((?:[^"\\]|\\.)*)"')


def is_utf8_text(data):
    if not data:
        return True
    try:
        data.decode('utf-8')
    except UnicodeDecodeError:
        return False
    return b'\x00' not in data


def ensure_bom(path, check_only):
    with io.open(path, 'rb') as f:
        data = f.read()
    if data.startswith(BOM) or not is_utf8_text(data):
        return False
    # ASCII-only files are code page independent; leave them untouched
    if all(b < 0x80 for b in data):
        return False
    if check_only:
        return True
    with io.open(path, 'wb') as f:
        f.write(BOM + data)
    return True


def non_ascii_literals(data):
    """(line number, text) of plain non-ASCII "..." literals."""
    bad = []
    text = data.decode('utf-8-sig')
    for no, line in enumerate(text.split('\n'), 1):
        code = line
        cut = code.find('//')
        while cut >= 0 and code.count('"', 0, cut) % 2 == 1:
            cut = code.find('//', cut + 2)
        if cut >= 0:
            code = code[:cut]
        for m in LITERAL.finditer(code):
            if any(ord(c) > 127 for c in m.group(2)) and not m.group(1):
                bad.append((no, line.strip()[:90]))
    return bad


def main():
    check_only = '--check' in sys.argv[1:]
    touched = 0
    problems = []
    for d in DIRS:
        for dirpath, _dirnames, filenames in os.walk(os.path.join(ROOT, d)):
            for name in filenames:
                if not name.lower().endswith(EXTS):
                    continue
                path = os.path.join(dirpath, name)
                with io.open(path, 'rb') as f:
                    data = f.read()
                rel = os.path.relpath(path, ROOT)
                if data and any(b > 0x7F for b in data):
                    for no, text in non_ascii_literals(data):
                        problems.append('%s:%d: plain non-ASCII string literal '
                                        '(use u8"..."): %s' % (rel, no, text))
                if ensure_bom(path, check_only):
                    touched += 1
                    print('%s BOM: %s' % ('missing' if check_only else 'added', rel))
    print('ensure_bom: %s %d file(s)' % ('missing' if check_only else 'patched', touched))
    for p in problems:
        print('ensure_bom: ERROR ' + p, file=sys.stderr)
    return 1 if problems else 0


if __name__ == '__main__':
    sys.exit(main())
