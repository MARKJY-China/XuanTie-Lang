#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""构建 NUI 的 LVGL 静态库(liblvgl.a)。

用法(在仓库任意位置运行,路径都按脚本位置推算):
  python lib/NUI/构建-lvgl.py
      Windows 默认用 C:/TDM-GCC-64 的 gcc(必须与玄铁链接器同 ABI),源码取 temp/lvgl-src,
      目录不存在时用 git 克隆 LVGL v9.6.0。源码不入库。
  python lib/NUI/构建-lvgl.py --cc gcc --arch linux-amd64
  python lib/NUI/构建-lvgl.py --cc clang --arch darwin-arm64 --extra "-target arm64-apple-darwin11"

产物:lib/NUI/liblvgl.<arch>.a(windows 版名为 liblvgl.a,与 libraylib.a 的命名约定一致)。
退出码:0 = 成功;1 = 编译/打包失败或版本不符。
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

LVGL_TAG = "v9.6.0"
LVGL_REPO = "https://github.com/lvgl/lvgl.git"

# 这些目录依赖特定平台或外部库,NUI 用不到(窗口层走 raylib),不参与编译
EXCLUDED_DIRS = {
    os.path.normpath("src/drivers"),
    os.path.normpath("src/libs/vg_lite_driver"),
    os.path.normpath("src/debugging/vg_lite_tvg"),
}


def fail(msg):
    print("错误: " + msg, file=sys.stderr)
    sys.exit(1)


def repo_root():
    return os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def ensure_source(lvgl_dir):
    if os.path.isfile(os.path.join(lvgl_dir, "lv_version.h")):
        return
    if os.path.exists(lvgl_dir):
        fail("目录已存在但不是 LVGL 源码: " + lvgl_dir)
    print("克隆 LVGL " + LVGL_TAG + " -> " + lvgl_dir)
    rc = subprocess.call(["git", "clone", "--depth", "1", "--branch", LVGL_TAG, LVGL_REPO, lvgl_dir])
    if rc != 0:
        fail("git clone 失败(退出码 %d)。也可手动下载 LVGL %s 源码后用 --lvgl 指定目录" % (rc, LVGL_TAG))


def check_version(lvgl_dir):
    path = os.path.join(lvgl_dir, "include", "lvgl", "lv_version.h")
    try:
        with open(path, "r", encoding="utf-8") as f:
            text = f.read()
    except OSError as e:
        fail("读不到版本文件 %s:%s" % (path, e))
    nums = []
    for key in ("MAJOR", "MINOR", "PATCH"):
        m = re.search(r"#define\s+LVGL_VERSION_%s\s+(\d+)" % key, text)
        if not m:
            fail("版本文件里找不到 LVGL_VERSION_%s" % key)
        nums.append(m.group(1))
    ver = ".".join(nums)
    want = LVGL_TAG.lstrip("v")
    if ver != want:
        fail("LVGL 源码版本是 %s,本库锁定 %s(lib/NUI/lv_conf.h 与 NUI桥.c 只对标该版本)" % (ver, want))
    return ver


def list_sources(lvgl_dir):
    src = os.path.join(lvgl_dir, "src")
    out = []
    for root, _dirs, files in os.walk(src):
        rel = os.path.normpath(os.path.relpath(root, lvgl_dir))
        if rel in EXCLUDED_DIRS or any(rel.startswith(d + os.sep) for d in EXCLUDED_DIRS):
            continue
        for name in files:
            if name.endswith(".c"):
                out.append(os.path.join(root, name))
    out.sort()
    return src, out


def main():
    if os.name == "nt":
        default_cc = "C:/TDM-GCC-64/bin/gcc.exe"
        if not os.path.isfile(default_cc):
            default_cc = "gcc"
    else:
        default_cc = "cc"

    ap = argparse.ArgumentParser(description="构建 NUI 的 LVGL 静态库")
    ap.add_argument("--cc", default=default_cc, help="C 编译器(默认 Windows 用 TDM-GCC,其余用 cc)")
    ap.add_argument("--arch", default="windows", help="产物架构标签:windows / linux-amd64 / darwin-arm64")
    ap.add_argument("--lvgl", default=None, help="LVGL 源码目录(默认 <仓库>/temp/lvgl-src)")
    ap.add_argument("--extra", default="", help="追加给编译器的参数(如 -target 三元组)")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4, help="并行编译数")
    args = ap.parse_args()

    root = repo_root()
    lib_dir = os.path.join(root, "lib", "NUI")
    lvgl_dir = args.lvgl or os.path.join(root, "temp", "lvgl-src")
    ensure_source(lvgl_dir)
    ver = check_version(lvgl_dir)
    src_dir, sources = list_sources(lvgl_dir)
    if not sources:
        fail("在 %s 下没有找到 .c 源文件" % src_dir)

    out_name = "liblvgl.a" if args.arch == "windows" else "liblvgl.%s.a" % args.arch
    out_path = os.path.join(lib_dir, out_name)
    build_dir = os.path.join(root, "temp", "lvgl-build-" + args.arch)

    cc_dir = os.path.dirname(shutil.which(args.cc) or args.cc)
    cc_base = os.path.basename(shutil.which(args.cc) or args.cc)
    stem = {"gcc": "ar", "cc": "ar", "clang": "llvm-ar"}.get(cc_base.replace(".exe", "").lower())
    ar = None
    if stem:
        cand = os.path.join(cc_dir, stem + (".exe" if os.name == "nt" else ""))
        if os.path.isfile(cand):
            ar = cand
    if ar is None:
        found = shutil.which("ar")
        if not found:
            fail("找不到与编译器配套的 ar")
        ar = found

    flags = ["-c", "-O2", "-std=gnu11", "-fno-strict-aliasing",
             "-DLV_CONF_INCLUDE_SIMPLE",
             "-I", lib_dir, "-I", lvgl_dir, "-I", src_dir] + (args.extra.split() if args.extra else [])

    def compile_one(cfile):
        rel = os.path.relpath(cfile, src_dir)[:-2] + ".o"
        ofile = os.path.join(build_dir, "obj", rel)
        if os.path.isfile(ofile) and os.path.getmtime(ofile) > os.path.getmtime(cfile) \
                and os.path.getmtime(ofile) > os.path.getmtime(os.path.join(lib_dir, "lv_conf.h")):
            return None
        os.makedirs(os.path.dirname(ofile), exist_ok=True)
        cmd = [args.cc] + flags + [cfile, "-o", ofile]
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if p.returncode != 0:
            return (cfile, p.stdout.decode("utf-8", "replace"))
        return None

    print("LVGL %s:%d 个源文件,编译器 %s,并行 %d" % (ver, len(sources), args.cc, args.jobs))
    errors = []
    with ThreadPoolExecutor(max_workers=args.jobs) as ex:
        for r in ex.map(compile_one, sources):
            if r is not None:
                errors.append(r)
    if errors:
        for cfile, log in errors:
            print("编译失败: " + os.path.relpath(cfile, lvgl_dir))
            print(log.rstrip())
        fail("%d 个文件编译失败" % len(errors))

    objects = [os.path.join(build_dir, "obj", os.path.relpath(c, src_dir)[:-2] + ".o") for c in sources]
    missing = [o for o in objects if not os.path.isfile(o)]
    if missing:
        fail("缺少目标文件: " + missing[0])
    if os.path.exists(out_path):
        os.remove(out_path)
    p = subprocess.run([ar, "rcs", out_path] + objects, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if p.returncode != 0:
        print(p.stdout.decode("utf-8", "replace"))
        fail("ar 打包失败: " + ar)
    size = os.path.getsize(out_path)
    print("完成: %s(%d 个目标,%.1f MB)" % (os.path.relpath(out_path, root), len(objects), size / 1048576.0))


if __name__ == "__main__":
    main()
