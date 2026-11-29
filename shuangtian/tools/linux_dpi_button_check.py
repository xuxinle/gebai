#!/usr/bin/env python3
"""应用内 DPI 按钮验证：**每一档都必须把内容铺满整个窗口**。

## 为什么必须单独验这一条（真实事故，2026-11-29）

用户报告“应用运行后切换 DPI 有问题”。走错了好几轮才定位到真相：

- 我先去查“系统缩放变化时能不能跟随”（监听 `wl_output.scale` / `Xft.dpi`），
  又补了分数缩放协议、X11 根窗口属性订阅、应用层缓存同步；
- 而用户要的是**画廊标题栏那个 `DPI 1x` 按钮**——应用内手动切档，与系统缩放无关。

那几条修复本身是对的（系统缩放变化确实得跟随），但**真正的缺陷在按钮这条路上**，
而且症状只有看截图才能发现：

| 后端 | 缺陷 | 桌面截图现象 |
|---|---|---|
| Wayland | `buffer_scale` 声明 `ceil(scale)`，缓冲却按真实 `scale` 算 | 切到 1.5x 后界面缩成 0.75 倍、右下整片黑底 |
| Wayland | `set_window_geometry` 与缓冲尺寸不同源 | 窗口被合成器顶成工作区尺寸 |
| 两端 | `Canvas::set_device_scale` 从未被调用 | 缓冲对了，但内容仍按旧倍率只画在左上角 |
| 应用层 | `set_device_scale` 不同步布局视口 | 控件互相重叠、右侧被裁 |

`platform_win32.cpp` 里前人都踩过并写下了教训（“快路径只换缓冲尺寸，不会把新缩放
告诉画布”、“页面缩放不改窗口尺寸、只改视野”）——本轮是**把 Win32 的坑在 Linux 上
重新踩了一遍**。所以这个工具的重点不是“数值对不对”，而是**看像素是否铺满**。

## 判据（每条都可自动断言）

1. **数值自洽**：`物理尺寸 == 逻辑尺寸 × 每逻辑像素的物理倍数`
   （Wayland 是 `ceil(scale)`，X11 是 `scale`——两平台的自由度不同，见各自后端注释）；
2. **逻辑视口不随缩放变**（“窗口不动”的语义）：切档前后 `hello.screen` 宽高不变；
3. **内容铺满**（核心）：进程内截图的**非底色像素**必须覆盖 >97% 的画面，
   且四条边（各 4% 宽的边框带）内不能出现整片底色
   —— “右下整片黑底/界面缩成四分之一”正是这个判据抓出来的；
4. **截图尺寸 == 物理尺寸**（导出没再被缩放一道）。

## 用法

    python3 tools/linux_dpi_button_check.py                 # 两端都验
    python3 tools/linux_dpi_button_check.py --backend x11
    python3 tools/linux_dpi_button_check.py --keep-shots    # 保留截图供人工复核

退出码 0 = 全部通过。非 Linux 直接跳过（退出 0）。
依赖：Pillow（已经在本仓其它视觉工具里用到）。
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import subprocess
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_EXE = ROOT / "build/dev/bin/gallery"
OUT_DIR = ROOT / "build/dpi-button"
sys.path.insert(0, str(ROOT / "tools"))
from st_client_lib import call_with_token, load_control  # noqa: E402

if not sys.platform.startswith("linux"):
    print("跳过：本脚本只在 Linux 上运行")
    sys.exit(0)


def png_paint_coverage(path: pathlib.Path, ink_threshold: int = 8) -> tuple[float, list[float]]:
    """返回（**已绘制像素**占比, 四条边带内的已绘制占比）。

    判据选“是否**纯黑**”而不是“是否与底色不同”（2026-11-29 实测修正）：
    霜天的深色主题界面本身就暗（实测主色 `(21,21,26)` 占 54%、`(10,10,13)` 占 22%），
    以“与角落采样色不同”为界会把**正常界面**判成没铺满（首版就这么错，
    六个档全报 31%）。

    而“没铺满”时露出来的是**画布清屏色**——`Canvas::clear` 写的是全透明
    预乘 0，导出 PNG 就是 `(0,0,0)` → 一个非常干净、与任何主题色都不会混淆的信号
    （实测：正常画面纯黑仅 0.5%，四条边带 0.0%）。
    """
    from PIL import Image
    import numpy as np

    pixels = np.asarray(Image.open(path).convert("RGB")).astype(int)
    height, width = pixels.shape[:2]
    painted = pixels.sum(axis=2) > ink_threshold * 3
    total_ratio = float(painted.mean())

    band = 4  # 百分比
    band_w = max(1, width * band // 100)
    band_h = max(1, height * band // 100)
    edges = [
        float(painted[:, :band_w].mean()),           # 左
        float(painted[:, -band_w:].mean()),          # 右
        float(painted[:band_h, :].mean()),           # 上
        float(painted[-band_h:, :].mean()),          # 下
    ]
    return total_ratio, edges


def measure(call, exe_tag: str, backend: str, out_dir: pathlib.Path) -> tuple[dict, str]:
    metrics = call("metrics").get("result") or {}
    hello = call("hello").get("result") or {}
    screen = hello.get("screen") or {}
    shot = out_dir / f"dpi-button-{exe_tag}-{backend}-{metrics.get('device_scale')}.png"
    if shot.exists():
        shot.unlink()
    caps = call("capture", {"encode": "file", "path": str(shot)}).get("result") or {}
    pixel = caps.get("pixel_size") or {}
    record = {
        "scale": float(metrics.get("device_scale") or 0.0),
        "physical": (int(metrics.get("physical_width") or 0),
                     int(metrics.get("physical_height") or 0)),
        "viewport": (float(screen.get("width") or 0.0), float(screen.get("height") or 0.0)),
        "captured": (int(pixel.get("width") or 0), int(pixel.get("height") or 0)),
        "shot": shot,
    }
    return record, str(shot)


def check_backend(backend: str, exe: pathlib.Path, steps: int,
                  out_dir: pathlib.Path) -> tuple[list[str], list[str]]:
    checks: list[str] = []
    failures: list[str] = []
    out_dir.mkdir(parents=True, exist_ok=True)
    control = out_dir / f"ctl-{backend}-{os.getpid()}.json"
    if control.exists():
        control.unlink()
    log_path = out_dir / f"dpi-button-{backend}.log"
    log = open(log_path, "wb")  # noqa: SIM115

    # 固定小窗口 + 不铺开：判据要能直接算出期望物理尺寸，且窗口必须装得下整个界面。
    logical_w, logical_h = 800, 500
    proc = subprocess.Popen(
        [str(exe), "--backend", backend, "--no-splash",
         "--width", str(logical_w), "--height", str(logical_h), "--fill-work-area", "off",
         "--control-port", "0", "--control-file", str(control), "--ms", "180000"],
        stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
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
            failures.append(f"[{backend}] 控制通道未就绪")
            print(log_path.read_text(errors="replace")[-2000:])
            return checks, failures

        port, token = info["port"], info.get("token", "")
        call = lambda m, p=None: call_with_token(port, m, p or {}, token)  # noqa: E731
        time.sleep(4.0)

        # 反复点标题栏那个按钮，验证它循环经过的每一档。
        records = []
        for index in range(steps + 1):
            if index > 0:
                reply = call("invoke", {"id": "dpi-toggle", "action": "click"})
                handled = (reply.get("result") or {}).get("handled")
                if not handled:
                    failures.append(f"[{backend}] 第 {index} 次点击 dpi-toggle 未处理：{reply}")
                    break
                time.sleep(3.5)   # 等布局/字形重栅格化稳定
            record, shot = measure(call, "gallery", backend, out_dir)
            record["tag"] = f"档{index}"
            records.append(record)

        baseline_viewport = records[0]["viewport"] if records else (0.0, 0.0)
        # ⑤ **档位不得低于系统基准**（2026-11-29 用户报“DPI 1x 怎么那么小”）
        #
        # 旧实现把系统 1.25 “收报到 1.0”，于是按下去之后窗口里的字
        # 比旁边的终端/文件管理器都小一圈。这条只能靠“与基准值比”发现，
        # 当时就算看了截图也只觉得“好像小”，没有硬数字。
        try:
            hello = call("hello").get("result") or {}
            base = float((hello.get("screen") or {}).get("base_scale") or 0.0)
        except Exception:  # noqa: BLE001
            base = 0.0
        if base > 0.0:
            for record in records:
                if record["scale"] < base - 0.01:
                    failures.append(f"[{backend}] {record['tag']}: 档位 {record['scale']:g}"
                                    f" 低于系统基准 {base:g}"
                                    "（会比同屏其他应用小一圈）")
                else:
                    checks.append(f"[{backend}] {record['tag']}: {record['scale']:g}"
                                  f" ≥ 系统基准 {base:g} ✓")
        for record in records:
            tag = f"[{backend}] {record['tag']}"
            scale = record["scale"]
            phys_w, phys_h = record["physical"]
            view_w, view_h = record["viewport"]
            cap_w, cap_h = record["captured"]
            if scale <= 0:
                failures.append(f"{tag}: device_scale 非法")
                continue
            # ① 物理尺寸与逻辑尺寸的换算倍数：Wayland 用 ceil，X11 用真实比例。
            per_logical = float(int(scale) if float(scale).is_integer() else
                                (__import__("math").ceil(scale) if backend == "wayland" else scale))
            expect_w, expect_h = round(logical_w * per_logical), round(logical_h * per_logical)
            if abs(phys_w - expect_w) > 2 or abs(phys_h - expect_h) > 2:
                failures.append(f"{tag}: 物理 {phys_w}x{phys_h} != 逻辑 {logical_w}x{logical_h}"
                                f" × {per_logical:g}（期望 {expect_w}x{expect_h}）")
            # ② 逻辑视口不随缩放变（“窗口不动”）
            if abs(view_w - baseline_viewport[0]) > 2 or abs(view_h - baseline_viewport[1]) > 2:
                failures.append(f"{tag}: 逻辑视口 {view_w}x{view_h} 与首档"
                                f" {baseline_viewport[0]}x{baseline_viewport[1]} 不同"
                                "（切 DPI 不该改变窗口尺寸）")
            # ③ 截图尺寸 == 物理尺寸
            if (cap_w, cap_h) != (phys_w, phys_h):
                failures.append(f"{tag}: 截图 {cap_w}x{cap_h} != 物理 {phys_w}x{phys_h}")
            # ④ **内容铺满**（核心判据）
            ratio, edges = png_paint_coverage(record["shot"])
            edge_min = min(edges)
            if ratio < 0.97:
                failures.append(f"{tag}: 已绘制像素只占 {ratio * 100:.1f}% 画面"
                                f"（<97%——界面没铺满，典型是“只画在左上角/缩成几分之一”）")
            elif edge_min < 0.5:
                failures.append(f"{tag}: 边带已绘制占比最低 {edge_min * 100:.1f}%"
                                "（某条边整片是清屏色——内容没铺到那条边）")
            else:
                checks.append(f"{tag}: scale={scale:g} 物理 {phys_w}x{phys_h} "
                              f"视口 {view_w:g}x{view_h:g} 覆盖 {ratio * 100:.1f}%"
                              f" 边带最低 {edge_min * 100:.1f}%")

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
    parser = argparse.ArgumentParser(description="应用内 DPI 按钮验证")
    parser.add_argument("--exe", default=str(DEFAULT_EXE))
    parser.add_argument("--backend", choices=["x11", "wayland", "both"], default="both")
    parser.add_argument("--steps", type=int, default=2,
                        help="点几次按钮（默认 2：1.0→1.5→2.0）")
    parser.add_argument("--keep-shots", action="store_true", help="保留截图（默认也保留，此开关仅为显式确认）")
    args = parser.parse_args()

    exe = pathlib.Path(args.exe)
    if not exe.exists():
        print(f"跳过：可执行文件不存在 {exe}（先 st build gallery）")
        return 0
    try:
        import PIL  # noqa: F401
    except ImportError:
        print("跳过：需要 Pillow（pip install pillow）来做像素覆盖率判据")
        return 0

    backends = ["x11", "wayland"] if args.backend == "both" else [args.backend]
    all_checks: list[str] = []
    all_failures: list[str] = []
    for backend in backends:
        checks, failures = check_backend(backend, exe, args.steps, OUT_DIR)
        all_checks += checks
        all_failures += failures

    print("\n—— 应用内 DPI 按钮验证 ——")
    for line in all_checks:
        print(f"  ✓ {line}")
    print(f"\n  {len(all_checks)} 项通过，{len(all_failures)} 项失败")
    for line in all_failures:
        print(f"  ✗ {line}")
    print(f"\n截图与日志：{OUT_DIR}")
    return 1 if all_failures else 0


if __name__ == "__main__":
    sys.exit(main())
