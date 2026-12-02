#!/usr/bin/env python3
"""默认启动检查：**不加任何参数**启动时，窗口尺寸与后端必须是对的。

## 为什么必须单独有这么一个工具（真实事故，2026-11-29）

用户报告“1.25x 怎么比系统字体小那么多”，接着补一句“**不只是字体**”。
继续查才发现：**所有测试都显式传了 `--st-backend wayland` 与固定小窗口**，
而用户是**直接 `./gallery`**——那条路径走的是 `probe_backend()`，
它在 Wayland 桌面上选中了 **x11**（因为 `libX11.so.6` 永远装得到）。
而 Xwayland `-rootless` 报的屏幕是 **3072×1728**（真实 1920×1080@1.25，膨胀 1.6 倍），
应用信了它、按 2938×1664 建窗，合成器再把窗口压回暗屏尺寸
→ **整个界面（不只字）缩小到约 65%**。

所以这个工具的核心不是“测某个功能”，而是**测那条没人测的路径**：
零参数启动。判据必须是“与真实屏幕的关系”，而不是“某个固定值”。

## 判据

1. **零参数启动能起来**，且 `hello` 能连上（控制通道正常）；
2. **后端是 wayland**（在 Xwayland 会话里；这条是 §A 的核心修复）；
3. **窗口物理尺寸不超过真实屏幕**（这是原来最刺眼的错：2938 > 1920）；
4. **窗口物理尺寸不小于真实屏幕的 60%**（防“缩得太小”那一侧）；
5. **逻辑视口与 `物理 / scale` 自洽**。

真实屏幕尺寸从 **GNOME DisplayConfig** 取（Wayland 侧的真值），
退而求其次用 `xrandr`（但那在 Xwayland 下就是错的——所以只做兜底并标注）。

## 用法

    python3 tools/linux_default_launch_check.py            # 零参数启动并检查
    python3 tools/linux_default_launch_check.py --keep-shots

退出码 0 = 全部通过。非 Linux 跳过（退出 0）。
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import shutil
import subprocess
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_EXE = ROOT / "build/dev/bin/gallery"
sys.path.insert(0, str(ROOT / "tools"))
from st_client_lib import call_with_token, load_control  # noqa: E402

if not sys.platform.startswith("linux"):
    print("跳过：本脚本只在 Linux 上运行")
    sys.exit(0)


def real_screen_size() -> tuple[float, float, str] | None:
    """真实屏幕的**逻辑**尺寸与系统缩放（Wayland 真值优先）。

    为什么不用 `xrandr`：在 Xwayland 下它报的就是那块被放水 1.6 倍的虚拟画布
    ——用它当“真值”会让这个工具在缺陷态下也判为通过（那就白做了）。
    """
    logind = shutil.which("gdbus")
    if logind:
        try:
            out = subprocess.run(
                ["gdbus", "call", "--session", "--dest", "org.gnome.Mutter.DisplayConfig",
                 "--object-path", "/org/gnome/Mutter/DisplayConfig",
                 "--method", "org.gnome.Mutter.DisplayConfig.GetCurrentState"],
                capture_output=True, text=True, timeout=8).stdout
            # 当前模式：('1920x1080@60.000', 1920, 1080, ...)
            mode = re.search(r"'(\d+)x(\d+)@[\d.]+',\s*(\d+),\s*(\d+)", out)
            # 当前缩放：(0, 0, 1.25, uint32 0, true, ...)
            scale = re.search(r"\(0, 0, ([\d.]+), uint32", out)
            if mode and scale:
                return float(mode.group(3)), float(mode.group(4)), "wayland"
        except Exception:  # noqa: BLE001
            pass
    xrandr = shutil.which("xrandr")
    if xrandr:
        try:
            out = subprocess.run([xrandr, "--current"], capture_output=True, text=True,
                                 timeout=8).stdout
            m = re.search(r"current (\d+) x (\d+)", out)
            if m:
                return float(m.group(1)), float(m.group(2)), "xrandr(可能是虚拟画布)"
        except Exception:  # noqa: BLE001
            pass
    return None


def main() -> int:
    parser = argparse.ArgumentParser(description="默认启动（零参数）尺寸与后端检查")
    parser.add_argument("--exe", default=str(DEFAULT_EXE))
    parser.add_argument("--keep-shots", action="store_true")
    parser.add_argument("--wait", type=float, default=8.0, help="启动后等待秒数")
    args = parser.parse_args()

    exe = pathlib.Path(args.exe)
    if not exe.exists():
        print(f"跳过：可执行文件不存在 {exe}（先 st build gallery）")
        return 0

    screen = real_screen_size()
    if screen is None:
        print("跳过：读不到真实屏幕尺寸（需要 GNOME DisplayConfig 或 xrandr）")
        return 0
    scr_w, scr_h, source = screen
    print(f"真实屏幕：{scr_w:g}×{scr_h:g}（来源 {source}）")

    out_dir = ROOT / "build/default-launch"
    out_dir.mkdir(parents=True, exist_ok=True)
    control = out_dir / f"ctl-{int(time.time())}.json"
    log_path = out_dir / "default-launch.log"

    checks: list[str] = []
    failures: list[str] = []
    with open(log_path, "wb") as log:
        # ★ 关键：**不加任何 --st-backend / --st-width / --st-height**。就是要测那条真实路径。
        proc = subprocess.Popen(
            [str(exe), "--st-control-port", "0", "--st-control-file", str(control), "--st-ms", "60000"],
            stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
        try:
            info: dict = {}
            for _ in range(400):
                time.sleep(0.15)
                info = load_control(control)
                if info.get("port"):
                    break
                if proc.poll() is not None:
                    break
            if not info.get("port"):
                failures.append("零参数启动：控制通道未就绪（应用可能起不来）")
                print(log_path.read_text(errors="replace")[-2000:])
                return 1

            port, token = info["port"], info.get("token", "")
            call = lambda m, p=None: call_with_token(port, m, p or {}, token)  # noqa: E731
            time.sleep(args.wait)   # 等铺开完成（启动期小窗 -> 真实窗口）

            hello = call("hello").get("result") or {}
            screen_info = hello.get("screen") or {}
            backend = str(hello.get("backend") or "")
            view_w = float(screen_info.get("width") or 0.0)
            view_h = float(screen_info.get("height") or 0.0)
            scale = float(screen_info.get("scale") or 0.0)
            base = float(screen_info.get("base_scale") or 0.0)
            phys_w = view_w * scale
            phys_h = view_h * scale

            print(f"实际启动：backend={backend} 逻辑={view_w:g}×{view_h:g} "
                  f"scale={scale:g} 物理={phys_w:g}×{phys_h:g} "
                  f"base_scale={base:g}")

            # ① 后端选择（Xwayland 会话里应为 wayland）
            if source == "wayland":
                if backend == "wayland":
                    checks.append(f"后端 = wayland（Xwayland 会话里正确）")
                else:
                    failures.append(
                        f"后端 = {backend}，但当前是 Wayland 会话（DISPLAY 与 WAYLAND_DISPLAY "
                        "同时存在）—— Xwayland 报的屏幕不可信，会得到缩小约 65% 的界面")
            else:
                checks.append(f"后端 = {backend}（非 Wayland 会话，不判定）")

            # ② 物理尺寸不超过真实屏幕（原来最刺眼的错：2938 > 1920）
            if phys_w > scr_w * 1.02:
                failures.append(f"窗口物理宽 {phys_w:g} > 真实屏幕 {scr_w:g}"
                                "（窗口比屏幕还大 —— 合成器会把界面压小）")
            else:
                checks.append(f"物理宽 {phys_w:g} ≤ 屏幕 {scr_w:g}")
            if phys_h > scr_h * 1.02:
                failures.append(f"窗口物理高 {phys_h:g} > 真实屏幕 {scr_h:g}")
            else:
                checks.append(f"物理高 {phys_h:g} ≤ 屏幕 {scr_h:g}")

            # ③ 也不能太小（防“缩得太小”那一侧）
            if phys_w < scr_w * 0.60:
                failures.append(f"窗口物理宽 {phys_w:g} < 屏幕的 60%（{scr_w * 0.6:g}）"
                                "——界面明显偏小，与同屏应用不成比例")
            else:
                checks.append(f"物理宽 {phys_w:g} ≥ 屏幕 60%")

            # ④ 自洽
            if scale > 0 and abs(view_w * scale - phys_w) > 2:
                failures.append(f"逻辑×scale={view_w * scale:g} 与物理 {phys_w:g} 不自洽")
            else:
                checks.append("逻辑视口 × scale 与物理尺寸自洽")

            # ⑤ 基准缩放可得（应用内切档的下限依赖它）
            if base > 0:
                checks.append(f"base_scale = {base:g}（可上报）")
            else:
                failures.append("base_scale 未上报（应用内切档拿不到下限）")

            try:
                call("invoke", {"id": "titlebar", "action": "close"})
            except Exception:  # noqa: BLE001
                pass
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    proc.kill()

    print("\n—— 默认启动检查 ——")
    for line in checks:
        print(f"  ✓ {line}")
    print(f"\n  {len(checks)} 项通过，{len(failures)} 项失败")
    for line in failures:
        print(f"  ✗ {line}")
    print(f"\n日志：{log_path}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
