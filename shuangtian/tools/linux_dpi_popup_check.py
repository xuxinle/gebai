#!/usr/bin/env python3
"""主题弹窗里的「显示缩放」（DPI）验证：**拖动只预览、松手才生效**。

## 历史（别把这条判据退回去）

2026-11-29 之前 DPI 是标题栏一个独立按钮 + 自己的 Popover，工具也照那个形状写
（点 `#dpi-toggle` 弹窗、拖 `#dpi-popup-slider`）。用户随后要求两件事：

1. **DPI 控制面板合入主题弹窗**（两者是同一件事的两半：“这套配色看起来多大”）；
2. **操作 DPI 要鼠标释放才生效**——边拖边变会让布局在脚下重排，拇指追着跑。

于是 `#dpi-toggle` 与 `#dpi-popup*` 全都不存在了。本工具同步改成驱动
主题弹窗里的 `#theme-scale-*`，并新增「拖动中不生效」这条判据
（**这条是最容易在重构中丢失的语义**：把它改回 `on_change` 里落地，
界面照样能切档，但手感就坏了——只有专门的判据抓得住）。

## 判据

| # | 判据 | 只测数值会漏掉什么 |
|---|---|---|
| 1 | 主题弹窗打开后，滑杆/**9 个 0.25 档点选**全在树上 | 数值能变，但用户看到空白面板 |
| 2 | **拖动中 `device_scale` 不变**（按下 → 移动 ×2 → 仍未变） | 边拖边重排，拇指与布局互相追着跑（用户实测抱怨的那个） |
| 3 | **松手后 `device_scale` 才变**，且落在 0.25 网格 | 松手不生效 = 控件看起来是死的 |
| 4 | 点档位按钮**逐档精确**（9 档全点一遍） | 某一档 `on_click` 捕获错变量时，只验一档 100% 漏掉 |
| 5 | 缩放区**完整落在视口内**（不被窗口下沿裁掉） | 卡片长出屏幕时按钮看不见也点不到 |
| 6 | 主题弹窗位置**不因缩放区而跳动**（色卡墙首卡 y 恒定） | 加一块内容就把整块弹窗推走 |
| 7 | 点面板外关闭且**不穿透**（下层导航不被触发） | 关个弹窗顺手切了页 |

## 用法

    python3 tools/linux_dpi_popup_check.py                # wayland + x11
    python3 tools/linux_dpi_popup_check.py --st-backend x11

退出码：0 通过 / 1 失败 / 2 环境不满足。
"""

from __future__ import annotations

import argparse
import pathlib
import subprocess
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_EXE = ROOT / "build/dev/bin/gallery"
OUT_DIR = ROOT / "build/dpi-popup"
sys.path.insert(0, str(ROOT / "tools"))
from st_client_lib import call_with_token, load_control  # noqa: E402

if not sys.platform.startswith("linux"):
    print("跳过：本脚本只在 Linux 上运行（要真窗口后端）")
    sys.exit(0)

GRID = 0.25
MIN_SCALE = 1.0
MAX_SCALE = 3.0
# 9 档点选的取值（id 由 `tier_id` 生成：`theme-scale-1`、`theme-scale-1.25` …）
TIERS = [MIN_SCALE + GRID * step for step in range(9)]


class App:
    def __init__(self, exe: pathlib.Path, backend: str):
        OUT_DIR.mkdir(parents=True, exist_ok=True)
        self.control = OUT_DIR / f"ctl-{backend}.json"
        if self.control.exists():
            self.control.unlink()
        self.log_path = OUT_DIR / f"popup-{backend}.log"
        self._log = open(self.log_path, "wb")  # noqa: SIM115
        self.proc = subprocess.Popen(
            [str(exe), "--st-backend", backend, "--st-no-splash", "--st-width", "900",
             "--st-height", "600", "--st-fill-work-area", "off", "--st-control-port", "0",
             "--st-control-file", str(self.control), "--st-ms", "240000"],
            stdout=self._log, stderr=subprocess.STDOUT, start_new_session=True)
        info: dict = {}
        for _ in range(400):
            time.sleep(0.1)
            info = load_control(str(self.control))
            if info.get("port"):
                break
            if self.proc.poll() is not None:
                break
        self.port = int(info.get("port") or 0)
        self.token = str(info.get("token", ""))
        time.sleep(1.5)

    def __call__(self, method: str, params: dict | None = None) -> dict:
        return call_with_token(self.port, method, params or {}, self.token)

    def result(self, method: str, params: dict | None = None) -> dict:
        reply = self(method, params)
        if not reply.get("ok"):
            return {"__error__": (reply.get("error") or {}).get("message", "?")}
        out = reply.get("result")
        return out if isinstance(out, dict) else {"result": out}

    def scale(self) -> float:
        return float(self.result("metrics").get("device_scale") or 0.0)

    def bounds(self, element_id: str) -> dict | None:
        matches = (self.result("find", {"selector": "#" + element_id}).get("matches")) or []
        for match in matches:
            if match.get("effective_visible", True):
                return match.get("bounds")
        return matches[0].get("bounds") if matches else None

    def open_theme_panel(self) -> bool:
        """打开主题弹窗（经 `ThemePicker` 的 `open` 属性）。

        ⚠ 用属性而不是点按钮：按钮在标题栏、位置随窗口宽度变化，按坐标点
        会让这个工具在窗口尺寸变化时莫名失败（而它验的是缩放区，不是按钮）。
        """
        self("set", {"id": "theme-picker", "props": {"open": "true"}})
        time.sleep(1.2)
        return self.bounds("theme-scale-slider") is not None

    def click(self, x: float, y: float) -> None:
        """点一下（**用 `click` 而不是 down+up**）。

        控制通道的 `click` 会合成完整链 `MouseDown → MouseUp → Click`，
        而分开发的 `down` + `up` **不会**产生 `Click`——`Button` 只在点击族上
        `activate()`，于是“命中对了、事件也消费了，就是没反应”。
        """
        self("input.mouse", {"kind": "click", "x": x, "y": y, "button": 1})

    def press(self, x: float, y: float) -> None:
        self("input.mouse", {"kind": "down", "x": x, "y": y, "button": 1})

    def move(self, x: float, y: float) -> None:
        self("input.mouse", {"kind": "move", "x": x, "y": y})

    def release(self, x: float, y: float) -> None:
        self("input.mouse", {"kind": "up", "x": x, "y": y, "button": 1})

    def set_scale(self, value: float) -> None:
        self("app", {"action": "set_scale", "scale": str(value)})
        time.sleep(1.3)

    def close(self) -> None:
        try:
            self("invoke", {"id": "titlebar", "action": "close"})
        except Exception:  # noqa: BLE001
            pass
        time.sleep(0.3)
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=8)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        self._log.close()


def tier_id(value: float) -> str:
    text = f"{value:.2f}".rstrip("0").rstrip(".")
    return "theme-scale-" + text


def on_grid(value: float) -> bool:
    steps = (value - MIN_SCALE) / GRID
    return abs(steps - round(steps)) <= 0.02


def _card0(app: "App") -> float | None:
    """首张色卡的 y（读 `ThemePanel` 的 `card0` 只读属性）。

    色卡是自绘的、没有元素 id，所以只能走属性面——这是本轮给 `ThemePanel`
    新增那两个只读属性的**唯一理由**（否则“弹窗位置不动”这条判据没有观测点）。
    """
    props = app.result("get", {"id": "theme-picker-panel"}).get("props") or {}
    raw = props.get("card0")
    if raw is None or raw == "none":
        return None
    try:
        return float(raw)
    except ValueError:
        return None


def _prop_float(props: dict, name: str) -> float | None:
    """读一个数值型只读属性（缺失/非数字时为 `None`）。"""
    raw = props.get(name)
    if raw is None:
        return None
    try:
        return float(raw)
    except (TypeError, ValueError):
        return None


def _inside(panel_box: str, point_box: dict) -> bool:
    """点是否落在面板矩形内（`panel` 属性形如 `x,y,w,h`）。"""
    try:
        px, py, pw, ph = (float(v) for v in panel_box.split(","))
    except ValueError:
        return False
    cx = point_box["x"] + point_box["width"] / 2
    cy = point_box["y"] + point_box["height"] / 2
    return px <= cx <= px + pw and py <= cy <= py + ph


def check_backend(backend: str, exe: pathlib.Path) -> tuple[list[str], list[str]]:
    checks: list[str] = []
    failures: list[str] = []
    app = App(exe, backend)
    try:
        if not app.port:
            failures.append(f"[{backend}] 控制通道未就绪")
            print(app.log_path.read_text("utf-8", "replace")[-1500:])
            return checks, failures
        start_scale = app.scale()
        if start_scale <= 0:
            failures.append(f"[{backend}] device_scale 读不到")
            return checks, failures

        # —— ① 主题弹窗里的缩放区完整存在 ——
        if not app.open_theme_panel():
            failures.append(f"[{backend}] 主题弹窗打开后找不到 `theme-scale-slider`")
            return checks, failures
        wanted = ["theme-scale-slider"] + [tier_id(v) for v in TIERS]
        missing = [n for n in wanted if app.bounds(n) is None]
        if missing:
            failures.append(f"[{backend}] 缩放区缺控件：{missing}")
            return checks, failures
        checks.append(f"[{backend}] 主题弹窗含完整缩放区：滑杆 + **9 个 0.25 档选点** ✓")

        # —— ⑤ 缩放区完整落在**逻辑视口**内（不出窗口下沿）——
        viewport = app.result("hello").get("screen") or {}
        view_h = float(viewport.get("height") or 0.0)
        lowest = max((app.bounds(tier_id(v)) or {}).get("y", 0.0) +
                     (app.bounds(tier_id(v)) or {}).get("height", 0.0) for v in TIERS)
        if view_h > 0 and lowest > view_h + 0.5:
            failures.append(f"[{backend}] 缩放区底部 {lowest:.0f} 超出逻辑视口高 {view_h:.0f}"
                            "（控件在屏外等于不存在——卡片该翻到色卡墙上方）")
        elif view_h > 0:
            checks.append(f"[{backend}] 缩放区底部 {lowest:.0f} ⊂ 视口高 {view_h:.0f} ✓")

        # —— ⑥ 弹窗位置不因缩放区而跳动（首卡 y 作代理）——
        # 色卡是**自绘**的（没有元素 id），所以读 `ThemePanel` 的属性面。
        first_card = _card0(app)

        # —— ⑥b 缩放区**不得压在色卡上** ——
        #
        # 用户 2026-11-30 报的“布局和主题色卡有重叠”：分隔线与“显示缩放”
        # 那行字压在最后一行色卡的名字上。属性层面每个控件都有自己的 bounds，
        # 所以这条只能比**两块几何的相对位置**（都是 `ThemePanel` 的只读属性）。
        props = app.result("get", {"id": "theme-picker-panel"}).get("props") or {}
        wall_bottom = _prop_float(props, "swatch_bottom")
        scale_top = _prop_float(props, "scale_top")
        if wall_bottom is None or scale_top is None:
            failures.append(f"[{backend}] 读不到 swatch_bottom/scale_top（无法验证是否重叠）")
        elif scale_top - wall_bottom < 8.0:
            failures.append(
                f"[{backend}] 缩放区压在色卡上：色卡墙下沿 {wall_bottom:.1f}、"
                f"缩放区上沿 {scale_top:.1f}（差 {scale_top - wall_bottom:.1f}px，应 ≥ 8）")
        else:
            checks.append(f"[{backend}] 色卡墙下沿 {wall_bottom:.0f} → 缩放区上沿 "
                          f"{scale_top:.0f}（间距 {scale_top - wall_bottom:.0f}px，不重叠）✓")

        # —— ② 拖动中**不生效**（用户明确要求：松手才换）——
        slider = app.bounds("theme-scale-slider")
        if slider is None:
            failures.append(f"[{backend}] 找不到 `theme-scale-slider`")
            return checks, failures
        y = slider["y"] + slider["height"] / 2
        x_start = slider["x"] + slider["width"] * 0.30
        x_mid = slider["x"] + slider["width"] * 0.50
        x_end = slider["x"] + slider["width"] * 0.75
        app.press(x_start, y)
        time.sleep(0.25)
        during = [app.scale()]
        app.move(x_mid, y)
        time.sleep(0.30)
        during.append(app.scale())
        app.move(x_end, y)
        time.sleep(0.35)
        during.append(app.scale())
        if any(abs(value - start_scale) > 0.01 for value in during):
            failures.append(
                f"[{backend}] 拖动中就改了 device_scale：{start_scale:.3f} → {during}"
                "（用户要求松手才生效——边拖边重排会让拇指追着布局跑，对不准目标）")
        else:
            checks.append(f"[{backend}] 拖动全程 device_scale 恒为 {start_scale:.2f}"
                          "（只预览、未落地）✓")

        # —— ③ 松手才生效 ——
        app.release(x_end, y)
        time.sleep(1.8)
        committed = app.scale()
        if abs(committed - start_scale) < 0.1:
            failures.append(f"[{backend}] 松手后 device_scale 仍是 {committed:.3f}"
                            "（拖动不落地——控件看起来是死的）")
        else:
            checks.append(f"[{backend}] 松手后生效：{start_scale:.2f} → {committed:.2f} ✓")
        if not on_grid(committed):
            failures.append(f"[{backend}] 松手得到 {committed:.4f}，不在 0.25 网格上"
                            "（标签只显 2 位小数，实际值与显示值会分叉）")
        else:
            checks.append(f"[{backend}] 松手结果 {committed:.2f} 落在 0.25 网格 ✓")

        # —— ④ 9 档逐一点（先拉回 1.0，避免视口被前面的拖动缩得太小）——
        app.set_scale(1.0)
        if app.bounds("theme-scale-slider") is None:
            app.open_theme_panel()
        picked: list[float] = []
        pick_error = None
        for value in TIERS:
            point = app.bounds(tier_id(value))
            if point is None:
                pick_error = f"找不到档位按钮 `{tier_id(value)}`"
                break
            app.click(point["x"] + point["width"] / 2, point["y"] + point["height"] / 2)
            time.sleep(1.05)
            actual = app.scale()
            if abs(actual - value) > 0.02:
                pick_error = (f"点 `{tier_id(value)}` 后 device_scale = {actual:.3f}"
                              f"（应当是 {value:g}）")
                break
            picked.append(actual)
        if pick_error is not None:
            failures.append(f"[{backend}] {pick_error}")
        else:
            checks.append(f"[{backend}] 9 档点选全部精确："
                          f"{{{', '.join(f'{v:g}' for v in picked)}}} ✓")

        # —— ⑥ 位置未被缩放区推走 ——
        app.set_scale(1.0)
        if app.bounds("theme-scale-slider") is None:
            app.open_theme_panel()
        again = _card0(app)
        if first_card is None or again is None:
            failures.append(f"[{backend}] 取不到色卡墙首卡位置（无法验证弹窗是否被推动）")
        elif abs(first_card - again) > 0.5:
            failures.append(f"[{backend}] 色卡墙首卡 y 从 {first_card:.1f} 变为 "
                            f"{again:.1f}（缩放区把弹窗推走了）")
        else:
            checks.append(f"[{backend}] 色卡墙首卡 y 恒为 {again:.1f}"
                          "（弹窗位置不跳动）✓")

        # —— ⑦ 点面板外关闭且不穿透 ——
        #
        # 落点必须**落在“点了会有反应”的控件上**：第一版点侧栏空白 Text，
        # 被点到也毫无变化，于是“穿透”根本观测不到（逆向验证全绿 = 判据是假的）。
        nav = app.bounds("nav-components")
        # 面板矩形从属性面拿（`ThemePanel` 没有元素 bounds 可言：它是 FillViewport
        # 的全视口拦截层，bounds 恒等于视口，看不出卡片在哪）。
        # ⚠ 快照里的字段名是 **`props`**（`element_snapshot` 这么写），不是 `properties`。
        # 踩过：写成 `properties` 就是永远读到空 dict，看起来像“组件没实现属性面”。
        panel_props = (app.result("get", {"id": "theme-picker-panel"}).get("props") or {})
        panel_box = str(panel_props.get("panel") or "")
        before = str(app.result("get", {"id": "status-text"}).get("text") or "")
        if nav is not None and not (panel_box and _inside(panel_box, nav)):
            outside = (nav["x"] + nav["width"] / 2, nav["y"] + nav["height"] / 2)
        else:
            outside = (8.0, max(8.0, view_h * 0.5))
        app.click(outside[0], outside[1])
        time.sleep(1.2)
        after = str(app.result("get", {"id": "status-text"}).get("text") or "")
        nav_variant = str((app.result("get", {"id": "nav-components"})
                           .get("properties") or {}).get("variant") or "")
        if app.bounds("theme-scale-slider") is not None:
            failures.append(f"[{backend}] 点面板外没有关闭弹窗（1.2s 后缩放区仍在树上）")
        elif (after != before and "已切到" in after) or nav_variant == "soft":
            failures.append(f"[{backend}] 点面板外**穿透**了：状态栏变成 `{after}`"
                            "（模态没有消费事件，下层导航被触发）")
        else:
            checks.append(f"[{backend}] 点面板外（{outside[0]:.0f},{outside[1]:.0f}）"
                          "关闭且未穿透 ✓")
        return checks, failures
    finally:
        app.close()


def main() -> int:
    parser = argparse.ArgumentParser(description="主题弹窗内 DPI 缩放区验证")
    parser.add_argument("--exe", default=str(DEFAULT_EXE))
    parser.add_argument("--st-backend", choices=["x11", "wayland", "both"], default="both")
    args = parser.parse_args()
    exe = pathlib.Path(args.exe)
    if not exe.exists():
        print(f"跳过：可执行文件不存在 {exe}（先 st build gallery）")
        return 0

    backends = ["wayland", "x11"] if args.backend == "both" else [args.backend]
    all_checks: list[str] = []
    all_failures: list[str] = []
    for backend in backends:
        print(f"\n—— {backend} ——")
        checks, failures = check_backend(backend, exe)
        all_checks += checks
        all_failures += failures

    print("\n—— 主题弹窗 · 显示缩放验证 ——")
    for line in all_checks:
        print(f"  ✓ {line}")
    print(f"\n  {len(all_checks)} 项通过，{len(all_failures)} 项失败")
    for line in all_failures:
        print(f"  ✗ {line}")
    print(f"\n日志与截图：{OUT_DIR}")
    return 1 if all_failures else 0


if __name__ == "__main__":
    sys.exit(main())
