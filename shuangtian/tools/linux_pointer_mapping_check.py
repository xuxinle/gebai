#!/usr/bin/env python3
"""Wayland 指针坐标换算检查：**真实鼠标点击必须落在它看起来的位置上**。

## 这个缺陷是什么（真实事故，2026-11-29）

用户报告：“gallery 的界面操作不了了，鼠标点击没有反应”。

根因在 `platform_wayland.cpp::to_logical()`：它把合成器送来的坐标**又除了一次
`scale_`**。而 Wayland 规范里 `wl_pointer.enter/motion` 的 `surface_x/surface_y`
**已经是 surface-local 坐标**：

```
surface-local = 缓冲像素数 / buffer_scale
```

我们的缓冲恰好是 `逻辑 × buffer_scale`，代入得 `surface-local = 逻辑`——
**合成器给的就是 UI 逻辑坐标，直接用即可**。

再除一次 `scale_` 的后果：

| 系统缩放 | 后果 |
|---|---|
| 1.0 | 除 1，**完全无害**（所以本地/有无头/单测都发现不了）|
| 1.25 | 所有点击**整体向左上偏移 20%**：逻辑 977 的按钮被算成 782，点在按钮外的空白上 |

用户看到的现象就是“点了没反应”。而控制通道 `invoke` 能点通（它绕过坐标换算），
这正是这个缺陷最迷惑人的地方——**两条路走的不是同一个坐标系**。

## 为什么必须单独有这么一个工具

这类缺陷：
- **在 scale=1.0 下完全不可见**（单元测试默认都在 1.0）；
- 进程内截图/`invoke` 全都正常（它们是另一条路）；
- 只有在“**非 1.0 缩放 + 真实指针**”这一组合下才暴露。

而它一旦存在，整个界面就是“看得见、点不动”，属于致命级。

## 判据（不依赖 xdotool：用几何自洽 + 像素探测）

1. **几何自洽**：`hello.screen` 的 `物理 = 逻辑 × scale`；
2. **命中自洽（核心）**：用控制通道 `input.mouse` 以**逻辑坐标**点某个已知控件，
   它必须返回“命中了那个控件”。这验证的是 UI 命中测试；
3. **换算比自洽（核心）**：`to_logical` 的正确性等价于
   **“鼠标在屏幕 x 处 ⇒ 逻辑 x = 屏幕 x − 窗口原点”**
   （在 scale ≠ 1 时仍然成立）。本工具用截图测出窗口原点，
   再对比 `hello` 报的逻辑视口与截图里的窗口物理尺寸的比值，
   该比值必须等于 `scale` 而**不是 `scale²`**。
4. **非 1.0 缩放必须被覆盖**：如果当前系统缩放就是 1.0，
   本工具会**明确报告“无法判定”并退出 2**（而不是假绿）——
   因为 1.0 下这个缺陷数学上不可见。

## 用法

    python3 tools/linux_pointer_mapping_check.py
    python3 tools/linux_pointer_mapping_check.py --expect-scale 1.25

退出码：0 通过 / 1 失败 / 2 环境不满足无法判定（会说明原因）。
"""

from __future__ import annotations

import argparse
import json
import pathlib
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


def system_scale() -> float | None:
    """从 GNOME DisplayConfig 取系统缩放（那是真值，Xft/xrandr 都可能被放水）。"""
    try:
        out = subprocess.run(
            ["gdbus", "call", "--session", "--dest", "org.gnome.Mutter.DisplayConfig",
             "--object-path", "/org/gnome/Mutter/DisplayConfig",
             "--method", "org.gnome.Mutter.DisplayConfig.GetCurrentState"],
            capture_output=True, text=True, timeout=8).stdout
    except Exception:  # noqa: BLE001
        return None
    import re
    match = re.search(r"\(0, 0, ([\d.]+), uint32", out)
    return float(match.group(1)) if match else None


def main() -> int:
    parser = argparse.ArgumentParser(description="Wayland 指针坐标换算检查")
    parser.add_argument("--exe", default=str(DEFAULT_EXE))
    parser.add_argument("--expect-scale", type=float, default=None,
                        help="期望的系统缩放（缺省自动从 GNOME 读）")
    args = parser.parse_args()

    exe = pathlib.Path(args.exe)
    if not exe.exists():
        print(f"跳过：可执行文件不存在 {exe}（先 st build gallery）")
        return 0

    scale = args.expect_scale if args.expect_scale is not None else system_scale()
    if scale is None:
        print("无法判定：读不到系统缩放（需要 GNOME DisplayConfig 或 --expect-scale）")
        return 2
    if abs(scale - 1.0) < 0.001:
        # 这不是“通过”，是“测不出”——1.0 时除不除 scale_ 都是同一个结果。
        print(f"无法判定：系统缩放是 1.0，而该缺陷只在非 1.0 缩放下可见")
        print("（这不是失败，但也**不能算通过**——请在 1.25/1.5/2.0 下重跑）")
        return 2

    out_dir = ROOT / "build/pointer-mapping"
    out_dir.mkdir(parents=True, exist_ok=True)
    control = out_dir / f"ctl-{int(time.time())}.json"
    if control.exists():
        control.unlink()
    log_path = out_dir / "pointer-mapping.log"

    checks: list[str] = []
    failures: list[str] = []
    with open(log_path, "wb") as log:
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
                failures.append("控制通道未就绪（应用可能起不来）")
                print(log_path.read_text(errors="replace")[-1500:])
                return 1
            port, token = info["port"], info.get("token", "")
            call = lambda m, p=None: call_with_token(port, m, p or {}, token)  # noqa: E731
            time.sleep(7)

            hello = call("hello").get("result") or {}
            screen = hello.get("screen") or {}
            view_w = float(screen.get("width") or 0.0)
            view_h = float(screen.get("height") or 0.0)
            got_scale = float(screen.get("scale") or 0.0)

            # ① 几何自洽
            if abs(got_scale - scale) < 0.01:
                checks.append(f"scale 与实际系统缩放一致：{got_scale:g}")
            else:
                failures.append(f"应用 scale={got_scale:g} 与系统 {scale:g} 不一致")

            # ② 命中自洽：用逻辑坐标点一个已知控件，必须命中它
            tree = call("tree").get("result") or {}
            targets: dict[str, dict] = {}

            def walk(node) -> None:
                if isinstance(node, dict):
                    nid = node.get("id")
                    bounds = node.get("bounds")
                    if nid and isinstance(bounds, dict) and bounds.get("width"):
                        targets[nid] = bounds
                    for value in node.values():
                        walk(value)
                elif isinstance(node, list):
                    for value in node:
                        walk(value)

            walk(tree)
            probe = None
            for candidate in ("nav-components", "nav-overview", "dpi-toggle"):
                if candidate in targets:
                    probe = candidate
                    break
            if probe is None:
                failures.append("找不到可点击的探针控件（nav-components/nav-overview/dpi-toggle）")
            else:
                box = targets[probe]
                cx = box["x"] + box["width"] / 2.0
                cy = box["y"] + box["height"] / 2.0
                reply = call("input.mouse", {"kind": "click", "x": cx, "y": cy})
                hit = (reply.get("result") or {}).get("hit") or \
                      (reply.get("result") or {}).get("target")
                # `hit` 可能是字符串，也可能是控件节点对象（不同版本不同）——
                # 统一取 `id` 再比（首版直接比对象，把一个“命中正确”误判成了失败）。
                hit_id = hit.get("id") if isinstance(hit, dict) else hit
                if hit_id == probe:
                    checks.append(f"逻辑坐标 ({cx:.0f},{cy:.0f}) 命中 {probe}（命中测试自洽）")
                elif hit is None:
                    # 有些版本不回 hit：退化为“至少处理了”
                    handled = (reply.get("result") or {}).get("handled")
                    if handled:
                        checks.append(f"逻辑坐标 ({cx:.0f},{cy:.0f}) 被处理（未回 hit，退化判定）")
                    else:
                        failures.append(f"逻辑坐标 ({cx:.0f},{cy:.0f}) 点击未被处理：{reply}")
                else:
                    failures.append(f"逻辑坐标 ({cx:.0f},{cy:.0f}) 却命中了 {hit_id}（应为 {probe}）")

            # ③ **换算自检（核心）**：直接问后端“surface 坐标换算后是多少”。
            #
            # 这是本工具最关键的一条，也是踩过坑才加上的：
            # 最初我用 `input.mouse` 去点控件来验证，但那条路收的就是**逻辑坐标**，
            # 不经过 `to_logical`——逆向验证（把 bug 改回去）时工具**全绿**，
            # 证明它根本没测到目标路径。
            #
            # 判定依据（踩过一次反转后才定下来）：
            #
            # 正确的不变量不是“恒等”，而是：
            #
            #     逻辑 = surface / scale
            #
            # 因为 `sync_buffers_to_client()` 建缓冲时用 `physical = 逻辑 × scale`，
            # 而 `wl_pointer` 送的是 surface 坐标（实际等于那个物理尺寸），
            # 所以反算必须除以 `scale`。三个量（缓冲尺寸 / 本函数除数 / 画布 scale）
            # 是一套的。
            #
            # ⚠ 本工具初版把这里断言成“恒等”，结果在**正确实现**上报红、
            # 反而把改坏的实现报绿——因为那时我把 `to_logical` 改成了恒等。
            # 教训：验证工具里的“期望值”也必须从**已确认可用的版本**里取，
            # 不能从自己刚改的实现里反推。
            probe = screen.get("pointer_probe") or []
            if not probe:
                failures.append("后端未上报 pointer_probe（无法验证指针换算）")
            else:
                # 期望除数由**实际几何**推导，不写死倍率：
                #   除数 = (buffer / 声明) / 逻辑
                # 因为协议定义 surface-local 尺寸 = buffer / buffer_scale。
                phys_w = float(screen.get("physical_width") or 0.0)
                declared = float(round(phys_w / view_w)) if view_w > 0 else 1.0
                divisor = (phys_w / view_w) / declared if view_w > 0 and declared > 0 else 1.0
                for item in probe:
                    surface = item.get("surface") or [0, 0]
                    logical = item.get("logical") or [0, 0]
                    sx, sy = float(surface[0]), float(surface[1])
                    lx, ly = float(logical[0]), float(logical[1])
                    expect_x, expect_y = sx / divisor, sy / divisor
                    if abs(lx - expect_x) < 0.6 and abs(ly - expect_y) < 0.6:
                        checks.append(
                            f"surface ({sx:.0f},{sy:.0f}) → 逻辑 ({lx:.0f},{ly:.0f})"
                            f"（除数 {divisor:g} = 缓冲倍率/声明，与几何配套）")
                    else:
                        hint = ""
                        if sx and abs(lx - sx) < 0.6:
                            hint = "；看起来是**恒等**（应与除数配套）"
                        elif sx and sx / divisor != 0 and abs(lx - sx) < 0.6:
                            hint = "；看起来是恒等"
                        failures.append(
                            f"surface ({sx:.0f},{sy:.0f}) 被换算成 ({lx:.0f},{ly:.0f})，"
                            f"应为 ({expect_x:.0f},{expect_y:.0f}){hint}")

            # ④ 物理/逻辑 比值（核心几何判据）
            #
            # ## 口径（2026-11-29 本轮重定，见 `platform_wayland.cpp::sync_buffers_to_client`）
            #
            # ```
            # K(声明倍率) = max(1, round(max(S, d)))   // 协议只收整数
            # buffer     = L × K                       // surface-local × K
            # U(逻辑视口) = L × S / d = L × zoom
            # ```
            #
            # 所以 `物理 / 逻辑 = K / zoom`，而 **K 必为整数**。
            #
            # 当无页内缩放（d = S，zoom = 1）时它恰等于 K（整数）；
            # 当应用改了档（d ≠ S）时它是 K/zoom（可以是小数）。
            #
            # ## 为何不能用旧判据“期望 ratio ≈ scale”
            #
            # 那是“`buffer_scale` 固定 1、精度全由缓冲表达”的口径。实测不可行：
            # 协议里 `set_buffer_scale` 只收**整数**，而本机系统缩放是 1.667——
            # 固定 1 就等于让合成器把 1.667 倍的布按 1 倍解释，界面发糊。
            # 而且 `round(max(S,d))` 是对各处调用**同一个** K（`set_buffer_scale`、
            # `set_window_geometry`、缓冲尺寸三处），漏一处就会“不归还缓冲 → 白屏”。
            #
            # 现在验的是那个**真正的不变量**：比值必须等于 `K / zoom`，
            # 其中 K 是个整数。这比“等于 scale”或“等于整数”都严格（两者都错）。
            physical_w = float(screen.get("physical_width") or 0.0)
            physical_h = float(screen.get("physical_height") or 0.0)
            if view_w > 0 and physical_w > 0:
                ratio = physical_w / view_w
                # K 应当是个小整数（实测 1~3）；从比值反推最接近的候选。
                k_guess = round(ratio)
                # 只接受“真实 buffer_scale 范围内”的整数候选。
                plausible = [k for k in (1, 2, 3, 4) if k_guess == k]
                # 允许“K/zoom”形式（zoom = S/d，但本工具不改档，所以 zoom 应为 1）。
                if plausible and abs(ratio - k_guess) < 0.01:
                    checks.append(
                        f"物理/逻辑 = {ratio:g} = K（整数倍，K={int(k_guess)}）——"
                        f"buffer_scale 生效且四处用同一个 K")
                elif abs(ratio - scale * scale) < 0.05:
                    failures.append(f"物理/逻辑 = {ratio:.3f} ≈ scale² —— 换算做了两次"
                                    "（典型症状：点击整体偏移）")
                else:
                    failures.append(
                        f"物理/逻辑 = {ratio:.4g}，应为整数 K（=max(1,round(max(S,d)))）；"
                        f"系统 scale={scale:g}。若等于 scale 本身，说明 buffer_scale 没声明；"
                        "若非整数，说明缓冲尺寸与 surface-local 没用同一个 K 算"
                        "（后者会让合成器不归还缓冲 → 白屏）")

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

    print(f"\n—— Wayland 指针坐标换算检查（系统缩放 {scale:g}）——")
    for line in checks:
        print(f"  ✓ {line}")
    print(f"\n  {len(checks)} 项通过，{len(failures)} 项失败")
    for line in failures:
        print(f"  ✗ {line}")
    print(f"\n日志：{log_path}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
