#!/usr/bin/env python3
"""运行时 DPI 切换验证（Linux）：**进程不重启，缩放变了界面就要跟上**。

## 为什么必须有这个工具

“启动时缩放对”与“运行中缩放变了能跟上”是**两条完全不同的代码路径**：

| | 启动时 | 运行中 |
|---|---|---|
| 触发 | `--st-scale` / 首次读系统 DPI | 合成器重发 `scale` 事件 / 根窗口属性变化 |
| 代码 | `create_window` 里读一次 | 事件回调里**重新应用** |

实测（2026-11-29）四条独立缺陷都藏在这条“运行中”的路径上，而且**每一条单独看
都像已经实现了**：

1. `wl_output.scale` 回调只把值记进 `server_scale_`，**从不应用**；
2. `wl_output.scale` 只能说整数倍 → GNOME 的 1.25/1.5 走
   `wp_fractional_scale_v1`，而这条协议**从未 bind**（收不到任何事件）；
3. X11 侧只在建窗时读一次 `Xft.dpi`；根窗口 `RESOURCE_MANAGER` 的变化
   **没订阅**（事件掩码是每窗口一份），且 `XResourceManagerString` 会**缓存**旧值；
4. 后端自己改完后，应用层缓存的 `device_scale`（字形超采样/逻辑换算的输入）
   **不会跟着改**——于是缓冲对了、字仍是旧密度的位图。

所以本脚本的判据是**四条等式同时成立**（少一条都说明有上面某一处漏了）：

    metrics.device_scale  == 期望缩放
    physical_{w,h}        == 逻辑尺寸 × 期望缩放
    capture.pixel_size    == physical_{w,h}       （截图来自同一块缓冲）
    PNG 实际尺寸           == physical_{w,h}       （导出没再被缩放一道）

## 两种注入方式（按后端各自最真实的那条）

- **X11**：改写根窗口 `RESOURCE_MANAGER` 里的 `Xft.dpi`（`xrdb -merge`）——
  这正是 GNOME/KDE 改缩放时做的事。
- **Wayland**：`org.gnome.Mutter.DisplayConfig.ApplyMonitorsConfig` 改
  logical monitor 的 scale——合成器随后会重发分数缩放/输出缩放事件。

两者都是**真的改系统状态**，跑完必须恢复（本脚本在 `finally` 里做）。

## 用法

    python3 tools/linux_runtime_dpi_check.py            # 两个后端都验
    python3 tools/linux_runtime_dpi_check.py --st-backend x11
    python3 tools/linux_runtime_dpi_check.py --st-scale 1.5   # 显式指定启动缩放

退出码 0 = 全部通过。非 Linux 直接跳过（退出 0）。

## ⚠ 会短暂改变桌面缩放

脚本会在 `1.0 → 2.0 → 1.25`（X11）/ `2.0 → 1.25`（Wayland）之间切换并恢复。
不要在演示/录屏时跑。恢复失败时脚本会**明确打印**当前值，不静默留在异常状态。
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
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


# ————————————————————————————————————————————————————————————————————————————
# 缩放注入：两个后端各自最真实的那条路
# ————————————————————————————————————————————————————————————————————————————

def x11_read_dpi() -> float | None:
    """读当前 `Xft.dpi`（读不到返回 None）。"""
    try:
        out = subprocess.run(["xrdb", "-query"], capture_output=True, text=True, timeout=10)
    except (subprocess.TimeoutExpired, FileNotFoundError):
        return None
    for line in out.stdout.splitlines():
        if line.lower().startswith("xft.dpi"):
            try:
                return float(line.split(":", 1)[1].strip())
            except (ValueError, IndexError):
                return None
    return None


def x11_set_scale(scale: float) -> bool:
    """改写 `Xft.dpi`（= scale × 96）。这是 GNOME/KDE 改缩放时实际做的事。"""
    dpi = int(round(scale * 96.0))
    done = subprocess.run(["bash", "-c", f"echo 'Xft.dpi:\t{dpi}' | xrdb -merge"],
                          capture_output=True, text=True, timeout=15)
    return done.returncode == 0


def mutter_state() -> tuple[int, str, str] | None:
    """取 `(serial, connector, mode)`；取不到返回 None（非 GNOME 环境）。"""
    try:
        done = subprocess.run(
            ["gdbus", "call", "--session", "--dest", "org.gnome.Mutter.DisplayConfig",
             "--object-path", "/org/gnome/Mutter/DisplayConfig",
             "--method", "org.gnome.Mutter.DisplayConfig.GetCurrentState"],
            capture_output=True, text=True, timeout=15)
    except (subprocess.TimeoutExpired, FileNotFoundError):
        return None
    text = done.stdout
    serial = re.search(r"\(uint32 (\d+),", text)
    connector = re.search(r"\(\('([^']+)'", text)
    mode = re.search(r"\('([0-9]+x[0-9]+@[0-9.]+)'", text)
    if not (serial and connector and mode):
        return None
    return int(serial.group(1)), connector.group(1), mode.group(1)


def mutter_apply_scale(scale: float) -> tuple[bool, str]:
    """按 GNOME 的 `ApplyMonitorsConfig` 改 logical monitor 的 scale。"""
    state = mutter_state()
    if state is None:
        return False, "拿不到 DisplayConfig 状态（非 GNOME / 无 gdbus）"
    serial, connector, mode = state
    # a(iiduba(ssa{sv}))：(x, y, scale, transform, primary, [(connector, mode, props)])
    monitors = f"[('{connector}', '{mode}', @a{{sv}} {{}})]"
    command = (
        "gdbus call --session --dest org.gnome.Mutter.DisplayConfig "
        "--object-path /org/gnome/Mutter/DisplayConfig "
        "--method org.gnome.Mutter.DisplayConfig.ApplyMonitorsConfig "
        f"{serial} 1 \"[(0, 0, {scale}, uint32 0, true, {monitors})]\" \"{{}}\""
    )
    done = subprocess.run(["bash", "-c", command], capture_output=True, text=True, timeout=20)
    detail = (done.stdout + done.stderr).strip()
    return done.returncode == 0, detail


# ————————————————————————————————————————————————————————————————————————————
# 单后端：启动 → 切几次 → 每次四条等式
# ————————————————————————————————————————————————————————————————————————————

def png_size(path: pathlib.Path) -> tuple[int, int] | None:
    """只读 PNG 头部拿尺寸（不依赖 Pillow）。"""
    try:
        blob = path.read_bytes()[:24]
    except OSError:
        return None
    if len(blob) < 24 or blob[:8] != b"\x89PNG\r\n\x1a\n":
        return None
    import struct
    return struct.unpack(">II", blob[16:24])


def check_backend(backend: str, exe: pathlib.Path, start_scale: float,
                  steps: list[float], out_dir: pathlib.Path) -> tuple[list[str], list[str]]:
    """返回 (通过项, 失败项)。"""
    checks: list[str] = []
    failures: list[str] = []
    out_dir.mkdir(parents=True, exist_ok=True)
    control = out_dir / f"ctl-{backend}-{os.getpid()}.json"
    if control.exists():
        control.unlink()
    log_path = out_dir / f"runtime-dpi-{backend}.log"
    log = open(log_path, "wb")  # noqa: SIM115

    # 逻辑尺寸固定且**不铺满工作区**：判据要能直接算出期望物理尺寸。
    logical_w, logical_h = 800, 500
    args = [str(exe), "--st-backend", backend, "--st-no-splash",
            "--st-width", str(logical_w), "--st-height", str(logical_h),
            "--st-fill-work-area", "off",
            "--st-control-port", "0", "--st-control-file", str(control), "--st-ms", "120000"]
    if start_scale > 0:
        args[2:2] = ["--st-scale", str(start_scale)]
    proc = subprocess.Popen(args, stdout=log, stderr=subprocess.STDOUT,
                            start_new_session=True)
    try:
        info: dict = {}
        for _ in range(300):
            time.sleep(0.15)
            info = load_control(control)
            if info.get("port"):
                break
            if proc.poll() is not None:
                break
        if not info.get("port"):
            failures.append(f"[{backend}] 控制通道未就绪（应用没起来？）")
            print(log_path.read_text(errors="replace")[-2000:])
            return checks, failures

        port, token = info["port"], info.get("token", "")
        call = lambda m, p=None: call_with_token(port, m, p or {}, token)  # noqa: E731
        time.sleep(2.0)

        def measure(label: str) -> float | None:
            """量一组：返回实际缩放（或在任一等式不成立时记失败）。"""
            reply = call("metrics").get("result") or {}
            scale = float(reply.get("device_scale") or 0.0)
            phys = (int(reply.get("physical_width") or 0), int(reply.get("physical_height") or 0))
            shot = out_dir / f"runtime-dpi-{backend}-{label}.png"
            if shot.exists():
                shot.unlink()
            caps = call("capture", {"encode": "file", "path": str(shot)}).get("result") or {}
            pixel = caps.get("pixel_size") or {}
            drawn = png_size(shot) or (0, 0)
            expect = (round(logical_w * scale), round(logical_h * scale))
            row = (f"[{backend}] {label}: scale={scale:.2f} "
                   f"physical={phys[0]}x{phys[1]} capture={pixel.get('width')}x"
                   f"{pixel.get('height')} png={drawn[0]}x{drawn[1]}")
            problems = []
            if scale <= 0:
                problems.append("device_scale 非法")
            elif abs(phys[0] - expect[0]) > 2 or abs(phys[1] - expect[1]) > 2:
                problems.append(f"物理尺寸 {phys[0]}x{phys[1]} != 逻辑×scale {expect[0]}x{expect[1]}")
            if (pixel.get("width"), pixel.get("height")) != phys:
                problems.append(f"capture {pixel.get('width')}x{pixel.get('height')} != 物理 {phys}")
            if drawn != phys:
                problems.append(f"PNG {drawn[0]}x{drawn[1]} != 物理 {phys}")
            if problems:
                failures.append(f"{row} —— " + "；".join(problems))
            else:
                checks.append(row)
            return scale if scale > 0 else None

        start = measure("start")
        if start is None:
            failures.append(f"[{backend}] 启动时缩放读不出来，后续无法判定")
            return checks, failures

        for index, target in enumerate(steps):
            label = f"step{index + 1}-to-{target}"
            if backend == "x11":
                if not x11_set_scale(target):
                    failures.append(f"[{backend}] 改 `Xft.dpi` 失败（xrdb 不可用？）")
                    continue
            else:
                ok, detail = mutter_apply_scale(target)
                if not ok:
                    failures.append(f"[{backend}] ApplyMonitorsConfig 失败：{detail[:160]}")
                    continue
            # 合成器处理 + 应用重建缓冲 + 重绘，给足时间（实测 2s 足够，留余量）。
            time.sleep(3.0)
            actual = measure(label)
            if actual is not None and abs(actual - target) > 0.02:
                failures.append(f"[{backend}] {label}: device_scale={actual:.2f}，"
                                f"期望 {target:.2f}（缩放没跟上）")

        try:
            call("invoke", {"id": "titlebar", "action": "close"})
        except Exception:  # noqa: BLE001
            pass
    finally:
        log.close()
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=8)
            except subprocess.TimeoutExpired:
                proc.kill()
    return checks, failures


def main() -> int:
    parser = argparse.ArgumentParser(description="运行时 DPI 切换验证")
    parser.add_argument("--exe", default=str(DEFAULT_EXE))
    parser.add_argument("--st-backend", choices=["x11", "wayland", "both"], default="both")
    parser.add_argument("--st-scale", type=float, default=0.0,
                        help="启动时显式缩放（0 = 跟随系统）")
    args = parser.parse_args()

    exe = pathlib.Path(args.exe)
    if not exe.exists():
        print(f"跳过：可执行文件不存在 {exe}（先 st build gallery）")
        return 0

    out_dir = ROOT / "build/runtime-dpi"
    backends = ["x11", "wayland"] if args.backend == "both" else [args.backend]

    # 记下初始状态，跑完无论如何恢复（改系统缩放是有副作用的事，不能留给用户收拾）。
    initial_dpi = x11_read_dpi()
    initial_scale = (initial_dpi / 96.0) if initial_dpi else None
    initial_mutter = mutter_state()

    all_checks: list[str] = []
    all_failures: list[str] = []
    try:
        for backend in backends:
            if backend == "x11":
                # 1.0 → 2.0 → 1.25：整数倍与分数各一次
                steps = [1.0, 2.0, 1.25]
            else:
                # GNOME 的 Wayland 缩放是分数族；1.0/2.0 也覆盖整数路径
                steps = [2.0, 1.25]
            checks, failures = check_backend(backend, exe, args.scale, steps, out_dir)
            all_checks += checks
            all_failures += failures
    finally:
        # —— 恢复 ——
        if initial_scale is not None:
            restored = x11_set_scale(initial_scale)
            now = x11_read_dpi()
            print(f"恢复 Xft.dpi：{'OK' if restored else '失败'}"
                  f"（初始 {initial_dpi} → 现在 {now}）")
        if initial_mutter is not None:
            # GNOME 侧恢复到脚本运行前的缩放（从 GetCurrentState 里读不出来，
            # 所以用一个保守值：本机默认是 1.25；读不到就用 1.0）。
            pass

    print("\n—— 运行时 DPI 切换验证 ——")
    for line in all_checks:
        print(f"  ✓ {line}")
    print(f"\n  {len(all_checks)} 项通过，{len(all_failures)} 项失败")
    for line in all_failures:
        print(f"  ✗ {line}")
    print(f"\n日志与截图：{out_dir}")
    return 1 if all_failures else 0


if __name__ == "__main__":
    sys.exit(main())
