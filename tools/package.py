#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Assemble a redistributable tiny-blink folder (and optionally an SDK) from
the build output.

    python tools/package.py <out_dir> [--preset web|gui|full] [--upx] [--devtools] [--sdk] [--nodejs] [--variant full|nano]

What goes in (measured 2026-11-30):
  tiny_full.dll              30.4 MB   static CRT, only Windows system DLLs
  icudtl.dat                 trimmed by tools/trim_icu.py (web 6.9 / gui 1.8 / full 10.2 MB)
  natives_blob.bin           0.4 MB    V8 startup data, must sit next to the exe or the dll
  snapshot_blob.bin          0.6 MB
  devtools_fe/ (optional)    4.6 MB    the DevTools front-end (only for tinyWebViewOpenDevTools)
  --sdk: tiny.h + tiny_full.lib + examples + a CMakeLists.txt for consumers
  --nodejs: the kernel as nodejs/tiny-blink expects it (tiny/ + devtools_fe/)
  --upx: vendor/tools/upx.exe --best --lzma on the dll (antivirus false positives!)
  --variant nano: the trimmed kernel (tiny_nano.dll from out/nano, see docs/00 M10);
                  default ICU preset is gui (a desktop kernel rarely needs the web locales)
  --arch x86: the 32-bit build (out/x86, see tools/env.sh: gn_x86). For hosts that must be
              x86 - an NSIS plugin is, because the installer stub is 32-bit. The Node.js
              binding is x64-only. Measured 22.0 MB vs 30.4 MB for tiny_full.
"""
import argparse
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
CR = os.path.join(ROOT, 'vendor', 'chromium-49.0.2623.112')
BUILD = os.path.join(CR, 'out', 'smoke')   # x64, tiny_full
# where each (variant, arch) is built; keys not here have no build directory
BUILDS = {
    ('full', 'x64'): BUILD,
    ('full', 'x86'): os.path.join(CR, 'out', 'x86'),
    ('nano', 'x64'): os.path.join(CR, 'out', 'nano'),
}
ICU_SRC = os.path.join(CR, 'third_party', 'icu', 'source', 'data', 'in', 'icudtl.dat')
sys.path.insert(0, HERE)
import trim_icu  # noqa: E402


def size_mb(path):
    if os.path.isdir(path):
        return sum(os.path.getsize(os.path.join(d, f)) for d, _, fs in os.walk(path) for f in fs) / 1e6
    return os.path.getsize(path) / 1e6


def write_cmake(out, kernel):
    text = '''cmake_minimum_required(VERSION 3.10)
project(tiny_app CXX)

# tiny-blink kernel: %(k)s.dll + %(k)s.lib + tiny.h live in tiny/ next
# to this file; icudtl.dat / natives_blob.bin / snapshot_blob.bin must sit next
# to the executable (or next to the dll).
add_executable(tiny_app main.cc)
target_compile_features(tiny_app PRIVATE cxx_std_11)
target_include_directories(tiny_app PRIVATE tiny)
target_link_libraries(tiny_app PRIVATE ${CMAKE_SOURCE_DIR}/tiny/%(k)s.lib)

add_custom_command(TARGET tiny_app POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_SOURCE_DIR}/tiny/%(k)s.dll
          ${CMAKE_SOURCE_DIR}/tiny/icudtl.dat
          ${CMAKE_SOURCE_DIR}/tiny/natives_blob.bin
          ${CMAKE_SOURCE_DIR}/tiny/snapshot_blob.bin
          $<TARGET_FILE_DIR:tiny_app>)
''' % {'k': kernel}
    with open(os.path.join(out, 'CMakeLists.txt'), 'w', encoding='utf-8', newline='\n') as f:
        f.write(text)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('out')
    ap.add_argument('--preset', choices=['web', 'gui', 'full'], default=None,
                    help='ICU data preset (default: web for tiny_full, gui for tiny_nano)')
    ap.add_argument('--upx', action='store_true', help='compress the dll with UPX (antivirus false positives)')
    ap.add_argument('--devtools', action='store_true', help='ship the DevTools front-end (devtools_fe/)')
    ap.add_argument('--sdk', action='store_true', help='also tiny.h / <kernel>.lib / examples / CMakeLists.txt')
    ap.add_argument('--nodejs', action='store_true',
                    help='lay the folder out as the Node.js package kernel (tiny/ + devtools_fe/, see nodejs/tiny-blink)')
    ap.add_argument('--variant', choices=['full', 'nano'], default='full',
                    help='full = tiny_full.dll from out/smoke, nano = tiny_nano.dll from out/nano (docs/00 M10)')
    ap.add_argument('--arch', choices=['x64', 'x86'], default='x64',
                    help='x86 takes the 32-bit build from out/x86 (tools/env.sh: gn_x86); '
                         'for 32-bit hosts such as an NSIS plugin. Default x64.')
    args = ap.parse_args()
    if args.nodejs:
        args.devtools = True
    if args.preset is None:
        args.preset = 'gui' if args.variant == 'nano' else 'web'
    build = BUILDS.get((args.variant, args.arch))
    if not build:
        sys.exit('no %s build of the %s variant (only %s)' % (
            args.arch, args.variant, ', '.join('%s/%s' % k for k in sorted(BUILDS))))
    kernel = 'tiny_' + args.variant

    need = [kernel + '.dll', 'natives_blob.bin', 'snapshot_blob.bin']
    for n in need:
        if not os.path.exists(os.path.join(build, n)):
            sys.exit('missing %s in %s - build %s first' % (n, build, kernel))
    out = os.path.abspath(args.out)
    os.makedirs(out, exist_ok=True)
    if args.nodejs:
        # the package folder holds sources + build/: only the kernel and the
        # front-end are ours to replace
        for f in ('tiny', 'devtools_fe'):
            p = os.path.join(out, f)
            if os.path.isdir(p):
                shutil.rmtree(p)
    else:
        for f in os.listdir(out):  # a fresh folder every time
            p = os.path.join(out, f)
            shutil.rmtree(p) if os.path.isdir(p) else os.remove(p)

    dll = os.path.join(out, kernel + '.dll')
    shutil.copy2(os.path.join(build, kernel + '.dll'), dll)
    for n in need[1:]:
        shutil.copy2(os.path.join(build, n), os.path.join(out, n))
    data = open(ICU_SRC, 'rb').read()
    header, names, blobs = trim_icu.parse(data)
    langs = set(trim_icu.LANGS_WEB if args.preset == 'web' else trim_icu.LANGS_GUI)
    keep = trim_icu.make_keep(args.preset, langs)
    kept = [n for n in names if args.preset == 'full' or keep(n)]
    with open(os.path.join(out, 'icudtl.dat'), 'wb') as f:
        f.write(trim_icu.build(data[:header], kept, blobs) if args.preset != 'full' else data)
    if args.upx:
        upx = os.path.join(ROOT, 'vendor', 'tools', 'upx.exe')
        p = subprocess.run([upx, '--best', '--lzma', dll], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        sys.stdout.write(p.stdout.decode('mbcs', 'replace')[-400:])
        if p.returncode:
            sys.exit('upx failed')
    if args.devtools:
        fe = os.path.join(CR, 'out', 'devtools_fe')
        if not os.path.isdir(fe):
            sys.exit('missing %s - build the DevTools front-end first (docs/00 M4)' % fe)
        shutil.copytree(fe, os.path.join(out, 'devtools_fe'))
        # the embedder bridge of the BUILT-IN DevTools window: the loader injects
        # <script src="devtools.js"> into inspector.html, but the file lives in
        # the source front_end, not in the release build. Without it the
        # window cannot start anywhere but next to a source tree.
        bridge = os.path.join(CR, 'third_party', 'WebKit', 'Source', 'devtools', 'front_end', 'devtools.js')
        if not os.path.exists(bridge):
            sys.exit('missing %s - the DevTools embedder bridge' % bridge)
        shutil.copy2(bridge, os.path.join(out, 'devtools_fe', 'devtools.js'))
        # the front-end's images (toolbar glyphs, panel icons) are not part of the
        # release build either; in the tree they were fetched from the source
        # front_end, which produced 27 "resource missing" errors per DevTools
        # window everywhere else. 90 files, 331 KB.
        images = os.path.join(CR, 'third_party', 'WebKit', 'Source', 'devtools', 'front_end', 'Images')
        if not os.path.isdir(images):
            sys.exit('missing %s - the DevTools front-end images' % images)
        shutil.copytree(images, os.path.join(out, 'devtools_fe', 'Images'), dirs_exist_ok=True)
        # the look of the built-in DevTools window: the kernel runs tiny_theme.js
        # right after inspector.js when it sits next to it, and that overlays
        # tiny_theme.css on the front-end (tools/devtools_theme)
        theme = os.path.join(ROOT, 'tools', 'devtools_theme')
        for name in ('tiny_theme.js', 'tiny_theme.css'):
            if not os.path.exists(os.path.join(theme, name)):
                sys.exit('missing %s - the DevTools theme' % os.path.join(theme, name))
            shutil.copy2(os.path.join(theme, name), os.path.join(out, 'devtools_fe', name))
    if args.sdk or args.nodejs:
        os.makedirs(os.path.join(out, 'tiny'))
        shutil.copy2(os.path.join(ROOT, 'src', 'tiny.h'), os.path.join(out, 'tiny', 'tiny.h'))
        lib = os.path.join(build, kernel + '.dll.lib')
        if os.path.exists(lib):
            shutil.copy2(lib, os.path.join(out, 'tiny', kernel + '.lib'))
        shutil.move(dll, os.path.join(out, 'tiny', kernel + '.dll'))
        for n in ('icudtl.dat', 'natives_blob.bin', 'snapshot_blob.bin'):
            shutil.move(os.path.join(out, n), os.path.join(out, 'tiny', n))
    if args.sdk:
        write_cmake(out, kernel)
        shutil.copy2(os.path.join(ROOT, 'demos', 'baidu-search', 'main.cc'), os.path.join(out, 'main.cc'))
        shutil.copy2(os.path.join(ROOT, 'demos', 'baidu-search', 'baidu.html'), os.path.join(out, 'baidu.html'))

    print('%s  (kernel %s %s, preset %s):' % (out, kernel, args.arch, args.preset))
    total = 0.0
    for d, _, fs in sorted(os.walk(out)):
        for f in sorted(fs):
            p = os.path.join(d, f)
            total += size_mb(p)
            print('  %8.2f MB  %s' % (size_mb(p), os.path.relpath(p, out)))
    print('  -------- %.2f MB total' % total)


if __name__ == '__main__':
    main()
