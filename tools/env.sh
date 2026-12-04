#!/bin/bash
# tiny-blink 构建环境 —— 所有构建命令前必须 source 本文件
# 用法: source tools/env.sh && ninja -C "$CR/out/smoke" base
#
# 关键点:
# - python2.7 必须排在 PATH 最前: gn 的 exec_script 会调 `python` 跑树内 py2 脚本,
#   落到 py3 上会 SyntaxError (except SyntaxError, e / print xxx)
# - DEPOT_TOOLS_WIN_TOOLCHAIN=0: 不用 Google 内部工具链包, 用本机 VS2015
# - GYP_MSVS_VERSION=2015: 锁定 VS2015 (M49 官方工具链)

TINY_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
export TINY_ROOT
export CR="$TINY_ROOT/vendor/chromium-49.0.2623.112"   # chromium 源树根
export PATH="$TINY_ROOT/vendor/tools/python27:$TINY_ROOT/vendor/tools/ninja:$PATH"
export DEPOT_TOOLS_WIN_TOOLCHAIN=0
export GYP_MSVS_VERSION=2015

# 快捷函数: 在源树内执行 gn
gn() { "$CR/buildtools/win/gn.exe" "$@"; }

# nanoblink (docs/00 M10): 生成精简变体的 out/nano. 用法:
#   source tools/env.sh && gn_nano && ninja -C "$CR/out/nano" -j4 tiny_nano tiny_hello_nano tiny_e2e_nano
# 与 out/smoke 同树同补丁同源码, 只是 args.gn 多三个开关; tiny_full 不受影响.
gn_nano() {
  mkdir -p "$CR/out/nano"
  cat > "$CR/out/nano/args.gn" <<'EOF'
is_debug = false
target_cpu = "x64"
tiny_nano = true
tiny_global_defines = [ "TINY_NANO" ]
tiny_optimize_size_everywhere = true
tiny_ltcg = false              # /GL + /LTCG: measured no size gain here (+15 min link, 7 GB RAM)
tiny_size_flags = false        # /Oy + /Ob1 measured +0.25 MB here (auto-inlining at /Os already shrinks); off
root_extra_deps = [ "//tiny:tiny_nano", "//tiny:tiny_hello_nano", "//tiny:tiny_e2e_nano" ]
EOF
  (cd "$CR" && gn gen out/nano)
}

# NOTE on incremental builds: ninja tracks header dependencies by parsing
# cl's "Note: including file:" lines. This VS2015 has no English resources
# (VSLANG=1033 does nothing), cl prints the prefix localized (GBK), and ninja
# records NO dependencies: a changed .h never triggers a recompile and stale
# objects get linked. tools/sync_src.py compensates: whenever a header
# changes it touches every synced source so ninja rebuilds all of //tiny.
#
# NEVER `ninja -t clean <target>`: it deletes the outputs of the whole
# dependency closure (every obj the target links), not just that target. To
# force one relink, delete just the output file (rm out/nano/tiny_nano.dll)
# and run ninja again; `ninja -d keeprsp` keeps the link response file.
