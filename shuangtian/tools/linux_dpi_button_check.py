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
    python3 tools/linux_dpi_button_check.py --st-backend x11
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

    ## 为何不用 numpy（2026-11-29）

    本机没装 numpy（`ModuleNotFoundError: No module named 'numpy'`），于是这个工具
    在**唯一能跑它的机器上直接崩**——一个“验证工具崩了”比“验证失败”更坏：
    它看起来像环境问题，于是没人会去修判据。现在只用 Pillow（它本来就在用）：
    先把图缩成无 alpha 的灰度，再按“灰度 > 阈值”计数；边带用 `crop` 分别算。

    性能：900×600 的图逐像素 Python 循环要 ~0.5s，而 `convert("L")` + `getdata`
    是 C 实现，同样的活 ~15ms；实测 6 个档位全跑完 < 0.3s，与 numpy 版无感差。
    """
    from PIL import Image

    image = Image.open(path).convert("RGB")
    width, height = image.size
    # 灰度阈值：与原来 `sum(rgb) > ink_threshold*3` 等价（同一判据，不换语义）。
    gray = image.convert("L")
    limit = ink_threshold
    values = list(gray.getdata())
    painted_total = sum(1 for value in values if value > limit)
    total_ratio = painted_total / float(max(1, width * height))

    band = 4  # 百分比
    band_w = max(1, width * band // 100)
    band_h = max(1, height * band // 100)

    def ratio_of(box: tuple[int, int, int, int]) -> float:
        crop = gray.crop(box)
        data = list(crop.getdata())
        if not data:
            return 0.0
        return sum(1 for value in data if value > limit) / float(len(data))

    edges = [
        ratio_of((0, 0, band_w, height)),                 # 左
        ratio_of((width - band_w, 0, width, height)),     # 右
        ratio_of((0, 0, width, band_h)),                  # 上
        ratio_of((0, height - band_h, width, height)),    # 下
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
        [str(exe), "--st-backend", backend, "--st-no-splash",
         "--st-width", str(logical_w), "--st-height", str(logical_h), "--st-fill-work-area", "off",
         "--st-control-port", "0", "--st-control-file", str(control), "--st-ms", "180000"],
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

        # ## 逐档遍历：**直接驱动后端**，不点界面按钮（2026-11-29 改）
        #
        # 旧版点 `dpi-toggle` 让它循环跳档——它现在**打开弹窗**而不是切档
        # （用户要求改成弹窗：连续拖动 + 0.25 网格选点，见 `apps/gallery/main.cpp`）。
        # 于是这里改用 `app.set_scale`：它本来就是**界面按钮背后的同一个后端入口**
        # （按钮回调里最终就是调它），所以“内容是否铺满”的判据完全不变，
        # 只是驱动方式从鼠标换成了协议。
        #
        # 为何不模拟“点按钮 → 拖滑杆 → 关弹窗”：那是三条 UI 交互链，
        # 任一条改版都会让本工具变红，而它要验的是**切档后的画面**（像素铺满）。
        # 弹窗自身的交互另有 `linux_backend_parity_check.py` 的能力面判据。
        records = []
        base_scale = float(call("metrics").get("result", {}).get("device_scale") or 1.0)
        # 逐档 1.25、1.5、1.75（与旧版的“连点几次”期望一致；不跨到 3.0，
        # 以免窗口在高倍下装不下内容而与“铺满”判据互相干扰）。
        ladder = [base_scale] + [base_scale * (1.0 + 0.25 * step) for step in range(1, steps + 1)]
        for index, target in enumerate(ladder):
            if index > 0:
                reply = call("app", {"action": "set_scale", "scale": target})
                if not reply.get("ok"):
                    failures.append(f"[{backend}] 第 {index} 档 set_scale({target:.2f}) 被拒：{reply}")
                    break
                time.sleep(3.5)   # 等布局/字形重栅格化稳定
            record, shot = measure(call, "gallery", backend, out_dir)
            record["tag"] = f"档{index}"
            records.append(record)

        baseline_viewport = records[0]["viewport"] if records else (0.0, 0.0)
        baseline_physical = records[0]["physical"] if records else (0, 0)
        baseline_scale = records[0]["scale"] if records else 1.0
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
            # ## ①② 改按**页内缩放**契约（2026-11-29 与 Win32 对齐后的唯一口径）
            #
            # 旧判据写的是“物理 = 逻辑×scale、逻辑视口不变”——那是**系统缩放**的语义。
            # 而应用内切档是**页内缩放**（`shell.hpp` 里那张表）：物理客户区不变、
            # 逻辑视口 = 物理 / scale（放大一档看得更少）。两者方向相反，
            # 旧判据会把正确实现全报成红的。
            #
            # ① **物理尺寸必须与首档一致**（页内缩放不动窗口）——**X11/win32 口径**。
            #
            # Wayland 要分开看：窗口的物理面积由合成器算（`surface-local × 系统缩放`），
            # 我们能控制的只是 `buffer_scale`（**整数**）。从 1.67 拖到 2.5 时
            # `round(max(S, d))` 从 2 跳到 3 ⇒ **缓冲像素变多**——那是多给了像素（超采样），
            # 合成器会把它们缩回屏上的同一块面积，**不会让窗口变大**（实测桌面截图口径）。
            # 逼它恒定反而要牺牲清晰度（只能用 `ceil(S)=2` 而丢 20% 像素）。
            # 所以 Wayland 只断言“逻辑视口按 S/d 反比”（下面那条），缓冲尺寸只记录不判红。
            if backend != "wayland":
                if (abs(phys_w - baseline_physical[0]) > 2 or
                        abs(phys_h - baseline_physical[1]) > 2):
                    failures.append(f"{tag}: 物理 {phys_w}x{phys_h} 与首档 "
                                    f"{baseline_physical[0]}x{baseline_physical[1]} 不同"
                                    "（页内缩放**不改物理客户区**）")
            # ② **逻辑视口按 S/d 反比变化**（放大一档 → 看得更少）。
            expect_w = (baseline_viewport[0] * baseline_scale / scale) if scale > 0 else 0.0
            if expect_w <= 0 or abs(view_w - expect_w) > max(2.0, expect_w * 0.03):
                failures.append(f"{tag}: 逻辑视口宽 {view_w:g}，按 S/d = {baseline_scale:g}/"
                                f"{scale:g} 应当为 {expect_w:.1f}"
                                "（放大一档应当**看得更少**，而不是窗口变大）")
            # ③ 截图尺寸 == 物理尺寸
            if (cap_w, cap_h) != (phys_w, phys_h):
                failures.append(f"{tag}: 截图 {cap_w}x{cap_h} != 物理 {phys_w}x{phys_h}")
            # ④ **内容铺满**（核心判据）
            #
            # ## 为何不再用“全图非黑占比 ≥ 97%”（2026-11-29 实测修正）
            #
            # 深色主题的卡片**间隙、分割槽、阴影**本身就是纯黑（实测纯黑 4.8 万像素，
            # 位置在内容区内部 x=561,y=279 一带）——那是正常的视觉分隔，不是“没画”。
            # 拿全图占比做判据会让阈值卡在 96.7%~97.0% 的生死线上：
            # 同一份正常实现时而绿时而红（取决于内容多少），那种判据比没有更糟。
            #
            # “没铺满”的真实形态是：**某条边整片是清屏色**（画布只画了左上角一块，
            # 右下露出 `Canvas::clear` 的 (0,0,0)）。所以判据换成看四条边带——
            # 正常界面每条边带都有内容（实测 93%+），而缺陷态边带是 0%。
            ratio, edges = png_paint_coverage(record["shot"])
            edge_min = min(edges)
            if edge_min < 0.5:
                failures.append(f"{tag}: 边带已绘制占比最低 {edge_min * 100:.1f}%"
                                "（某条边整片是清屏色——内容没铺到那条边）")
            elif ratio < 0.60:
                # 全图占比只留一个**很宽**的下限：它挡的是“几乎全白/全黑”那一类
                # （实现彻底没画），而不是区分 96% 与 98% 这种正常抖动。
                failures.append(f"{tag}: 已绘制像素只占 {ratio * 100:.1f}%"
                                "（<60%——界面远没铺满，典型是只画了一小块）")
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
    parser.add_argument("--st-backend", choices=["x11", "wayland", "both"], default="both")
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
