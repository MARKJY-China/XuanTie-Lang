#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""NUI 库测试驱动:真实编译并运行同目录的 .xt 测试(全程不弹窗口)。

用法(必须在仓库根目录运行,测试里的字体与位图路径按仓库根相对书写):
  python lib/NUI/测试/运行测试.py [--xtc 编译器]
      --xtc  指定玄铁编译器,默认 build/xtc_s4.exe(自举链顶)

测试清单与判定:
  基础测试.xt      退出码 0,输出含「NUI 基础 PASS」,不含 FAIL
  字体测试.xt      退出码 0,输出含「NUI 字体 PASS」,不含 FAIL
  嵌入字体测试.xt  退出码 0,输出含「NUI 嵌入字体 PASS」,不含 FAIL（NUI.导入字体 编译期嵌入 TTF,在无 assets 的临时目录运行,离屏）
  加载测试.xt      退出码 0,输出含「NUI 界面加载 PASS」,不含 FAIL（.nui 加载 + 信号派发,离屏）
  加载扩充测试.xt  退出码 0,输出含「NUI 加载扩充 PASS」,不含 FAIL（滚筒/数值框/字对齐/透明度,离屏）
  输入适配测试.xt  退出码 0,输出含「NUI 输入适配 PASS」,不含 FAIL（按键/右键事件/滚动/焦点/输入属性,离屏）
  界面切换测试.xt  退出码 0,输出含「NUI 界面切换 PASS」,不含 FAIL（单窗口进入/返回/无动画/渐入/状态保留,离屏）
  新格式界面测试.xt 退出码 0,输出含「NUI 新格式界面 PASS」,不含 FAIL（新术语 窗口/interfaces/四段式信号/切换界面(空)/切换窗口,离屏）
  自绘标题栏测试.xt 退出码 0,输出含「NUI 自绘标题栏 PASS」,不含 FAIL（nativeTitleBar=false 自绘标题栏/圆角/按钮/内容区下移,离屏）
  标题栏非法测试.xt 退出码 1,输出含「titleBar 不支持字段 '不存在'」,不含 FAIL（titleBar 未知字段明确报错退出）
  切换窗口非法测试.xt 退出码 1,输出含「关闭旧窗口 必须为 真」,不含 FAIL（单活动系统窗口限制）
  选项未知成员测试.xt 退出码 1,输出含「选项包含不支持的成员 '不存在的选项'」,不含 FAIL（选项字典未知成员明确报错）
  界面切换失效测试.xt 退出码 1,输出含「[NUI][错误] 控件句柄无效」,不含 FAIL（返回后旧界面释放）
  界面切换非法测试.xt 退出码 1,输出含「当前可用: 无、渐入」,不含 FAIL（不支持的动画名必须报错退出）
  界面切换尺寸不一致测试.xt 退出码 1,输出含「同一窗口内切换的界面必须使用相同的 width/height」,不含 FAIL（尺寸不一致必须报错退出）
  返回空栈测试.xt  退出码 1,输出含「没有可返回的上一界面」,不含 FAIL（空返回栈必须报错退出）
  多窗口测试.xt    退出码 0,输出含「NUI 多窗口 PASS」,不含 FAIL（{ windows: [...] } 按窗口名加载与信号派发,离屏）
  多窗口默认测试.xt 退出码 0,输出含「NUI 多窗口默认 PASS」,不含 FAIL（缺省加载 windows[0],离屏）
  多窗口序号测试.xt 退出码 0,输出含「NUI 多窗口序号 PASS」,不含 FAIL（按 0 起的 窗口序号 选择,离屏）
  多窗口非法测试.xt 退出码 1,输出含「没有名为 '不存在的窗口' 的界面」,不含 FAIL（非法界面/旧窗口名必须报错退出）
  失效句柄测试.xt  退出码 1,输出含「[NUI][错误] 控件句柄无效」,不含 FAIL

退出码:0 = 全部通过;1 = 有用例失败或桥对象陈旧;2 = 环境/参数错误。
非 Windows 平台没有对应的预编译对象(liblvgl.a / NUI桥.o 目前只有 Windows x64 版),
此时直接报告 SKIP 并退出 0。
"""

import os
import subprocess
import sys

if hasattr(sys.stdout, "reconfigure"):
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", ".."))
LIB = os.path.join(ROOT, "lib", "NUI")
OUT = os.path.join(ROOT, "temp", "nui_test")
NO_WINDOW = 0x08000000 if os.name == "nt" else 0

CASES = [
    ("基础测试", 0, "NUI 基础 PASS"),
    ("字体测试", 0, "NUI 字体 PASS"),
    ("嵌入字体测试", 0, "NUI 嵌入字体 PASS"),
    ("加载测试", 0, "NUI 界面加载 PASS"),
    ("加载扩充测试", 0, "NUI 加载扩充 PASS"),
    ("输入适配测试", 0, "NUI 输入适配 PASS"),
    ("界面切换测试", 0, "NUI 界面切换 PASS"),
    ("新格式界面测试", 0, "NUI 新格式界面 PASS"),
    ("自绘标题栏测试", 0, "NUI 自绘标题栏 PASS"),
    ("标题栏非法测试", 1, "titleBar 不支持字段 '不存在'"),
    ("切换窗口非法测试", 1, "关闭旧窗口 必须为 真"),
    ("选项未知成员测试", 1, "选项包含不支持的成员 '不存在的选项'"),
    ("界面切换失效测试", 1, "[NUI][错误] 控件句柄无效"),
    ("界面切换非法测试", 1, "当前可用: 无、渐入"),
    ("界面切换尺寸不一致测试", 1, "同一窗口内切换的界面必须使用相同的 width/height"),
    ("返回空栈测试", 1, "没有可返回的上一界面"),
    ("多窗口测试", 0, "NUI 多窗口 PASS"),
    ("多窗口默认测试", 0, "NUI 多窗口默认 PASS"),
    ("多窗口序号测试", 0, "NUI 多窗口序号 PASS"),
    ("多窗口非法测试", 1, "没有名为 '不存在的窗口' 的界面"),
    ("失效句柄测试", 1, "[NUI][错误] 控件句柄无效"),
]


def fail_env(msg):
    print("错误: " + msg, file=sys.stderr)
    sys.exit(2)


def run(argv, timeout, cwd=None):
    try:
        p = subprocess.run(argv, cwd=(cwd or ROOT), timeout=timeout, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, creationflags=NO_WINDOW)
        return p.returncode, p.stdout.decode("utf-8", "replace")
    except subprocess.TimeoutExpired:
        return "TIMEOUT", "[RUNNER] 超时终止"


def main():
    xtc = os.path.join(ROOT, "build", "xtc_s4.exe")
    for i, a in enumerate(sys.argv):
        if a == "--xtc" and i + 1 < len(sys.argv):
            xtc = os.path.abspath(sys.argv[i + 1])
    if os.name != "nt":
        print("SKIP: NUI 的预编译对象目前只有 Windows x64 版,本平台无法链接运行")
        return 0
    if not os.path.isfile(xtc):
        fail_env("编译器不存在: %s(先自举,或用 --xtc 指定)" % xtc)

    src = os.path.join(LIB, "NUI桥.c")
    obj = os.path.join(LIB, "NUI桥.o")
    for p in (src, obj, os.path.join(LIB, "liblvgl.a")):
        if not os.path.isfile(p):
            fail_env("缺少文件: %s(库尚未构建完成)" % os.path.relpath(p, ROOT))
    if os.path.getmtime(obj) < os.path.getmtime(src):
        print("FAIL: NUI桥.o 比 NUI桥.c 旧(只改 .c 不重建 .o 等于没改)")
        print("      重建命令见 NUI桥.c 文件头注释")
        return 1

    os.makedirs(OUT, exist_ok=True)
    bad = 0
    for idx, (name, want_rc, marker) in enumerate(CASES):
        xt = os.path.join(LIB, "测试", name + ".xt")
        if not os.path.isfile(xt):
            fail_env("找不到测试源文件: " + xt)
        # 产物名只用 ASCII:MinGW 的 gcc/ld 按本地代码页解析输出路径,中文文件名会落成乱码名
        exe = os.path.join(OUT, "nui_case%d.exe" % idx)
        if os.path.exists(exe):
            os.remove(exe)
        rc, out = run([xtc, "铁", xt, "-sc", exe], 300)
        if rc != 0 or not os.path.isfile(exe):
            bad += 1
            print("[FAIL] %s: 编译失败(退出码 %s)" % (name, rc))
            print("\n".join("    " + ln for ln in out.splitlines()[:12]))
            continue
        # 嵌入字体测试必须在没有 assets/ 的临时目录运行,才能证明字体来自二进制嵌入表而非磁盘
        run_cwd = OUT if name == "嵌入字体测试" else ROOT
        rc, out = run([exe], 120, run_cwd)
        ok = (rc == want_rc) and (marker in out) and ("FAIL" not in out)
        if ok:
            print("[PASS] %s(退出码 %s,共 %d 行输出)" % (name, rc, len(out.splitlines())))
        else:
            bad += 1
            print("[FAIL] %s: 期望退出码 %d 且含「%s」,实际退出码 %s" % (name, want_rc, marker, rc))
            print("\n".join("    " + ln for ln in out.splitlines()[:30]))
    print("---")
    print("NUI 测试: %d/%d 通过" % (len(CASES) - bad, len(CASES)))
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
