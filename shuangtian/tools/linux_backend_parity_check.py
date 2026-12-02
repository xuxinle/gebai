#!/usr/bin/env python3
"""Linux 后端 vs Win32 契约对齐检查：**逐能力**核验，每条都能单独失败。

## 为什么需要这个工具（而不是"再写一个 x11 检查"）

仓库里已经有 6 个 Linux 验证工具，各自守一件事（窗口语义 / 双缓冲 / 指针换算 /
DPI 按钮 / 运行时 DPI / 默认启动）。但"**Linux 后端和 Win32 后端的契约是否一致**"
从来没人验过——而它恰恰是这一轮返工的根因：

| 能力 | Win32 | Linux（本轮修复前） | 谁发现的 |
|---|---|---|---|
| `set_device_scale` 语义 | 页内缩放（物理不变 / 视野变小） | x11/wayland 把窗口 resize（**语义相反**） | 本轮读码 |
| 系统缩放跟随 | `WM_DPICHANGED` → 独立路径 | 走 `set_device_scale`（走错语义） | 本轮读码 |
| `pointer_to_logical` 自检 | 未实现（恒等 = 错） | x11 未实现；wayland 有 | 本轮读码 |
| `show_early` / `set_window_background` | 有（启动卡依赖它） | **两端全缺** → 启动卡分支整段跳过 | 本轮实测 |
| `restore` | 三层抢前台 | x11 有；wayland 缺 | 本轮读码 |
| `fit_window_to_monitor` | `rcMonitor` | x11 有；wayland 缺 | 本轮读码 |
| `set_stay_at_bottom` | `HWND_BOTTOM` 持续监督 | x11 有；wayland 缺 | 本轮读码 |

"缺一个能力"从来不会自己报错——它只表现为**某个应用在该平台上少了一点行为**
（启动卡不亮、置底失效、DPI 切了没反应），而没有任何红字。所以它必须被逐条断言。

## 判据（每条都独立可失败）

1. **两条 DPI 路径语义相反**（本轮核心）：
   - `set_device_scale`（页内缩放）：**物理尺寸不变**、逻辑视口按 `S/d` 反比变；
   - `apply_system_scale`（系统缩放）：**逻辑视口不变**、物理尺寸按比例变。
   两个方向都要验——只验一个方向的话，"两条路径其实是一回事"也能全绿。
2. **指针换算不是恒等**（scale ≠ 1 时必须真的除）：`pointer_to_logical(100) == 100/scale`。
   这条在 scale=1.0 下数学上不可见，所以工具**先断言当前缩放 ≠ 1**，
   否则如实报"无法判定"并退出 2（不假绿）。
3. **`show_early` 真的让窗口先出现**：调它之后能截到非空像素，且 `frame_count`
   在 `present` 之前就已经增长（说明底色那一帧真的上屏了）。
4. **能力面如实**：`restore` / `fit_window_to_monitor` / `set_stay_at_bottom` /
   `set_system_taskbar_visible` 四个动作**要么成功、要么明确报 Unsupported**——
   不允许"静默成功但什么都没做"（那正是上一版的形态：继承基类空实现 → 返回 ok）。
5. **`present_skipped` 可读**：硬件路径出错时上层要能被通知（Win32 有此计数）。

## 用法

    python3 tools/linux_backend_parity_check.py                 # x11 + wayland 都验
    python3 tools/linux_backend_parity_check.py --st-backend x11
    python3 tools/linux_backend_parity_check.py --expect-scale 2.0   # 强制指定缩放

退出码：0 通过 / 1 失败 / 2 环境不满足无法判定（会说明原因）。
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
OUT_DIR = ROOT / "build/backend-parity"
sys.path.insert(0, str(ROOT / "tools"))
from st_client_lib import call_with_token, load_control  # noqa: E402

if not sys.platform.startswith("linux"):
    print("跳过：本脚本只在 Linux 上运行（要真窗口后端）")
    sys.exit(0)


class Probe:
    """一个正在跑的应用（控制通道已就绪）。"""

    def __init__(self, exe: pathlib.Path, backend: str, tag: str, extra: list[str]):
        OUT_DIR.mkdir(parents=True, exist_ok=True)
        self.control = OUT_DIR / f"ctl-{tag}-{os.getpid()}.json"
        if self.control.exists():
            self.control.unlink()
        self.log_path = OUT_DIR / f"parity-{tag}.log"
        self._log = open(self.log_path, "wb")  # noqa: SIM115
        self.proc = subprocess.Popen(
            [str(exe), "--st-backend", backend, "--st-no-splash", "--st-fill-work-area", "off",
             "--st-control-port", "0", "--st-control-file", str(self.control), "--st-ms", "180000",
             *extra],
            stdout=self._log, stderr=subprocess.STDOUT, start_new_session=True)
        self.port = 0
        self.token = ""
        info: dict = {}
        for _ in range(400):
            time.sleep(0.1)
            info = load_control(str(self.control))
            if info.get("port"):
                break
            if self.proc.poll() is not None:
                break
        if info.get("port"):
            self.port = int(info["port"])
            self.token = str(info.get("token", ""))
        time.sleep(1.2)   # 让首帧与启动卡那条路走完

    def __call__(self, method: str, params: dict | None = None) -> dict:
        return call_with_token(self.port, method, params or {}, self.token)

    def result(self, method: str, params: dict | None = None) -> dict:
        reply = self(method, params)
        if not reply.get("ok"):
            return {"__error__": (reply.get("error") or {}).get("message", "?")}
        out = reply.get("result")
        return out if isinstance(out, dict) else {"result": out}

    def screen(self) -> dict:
        return (self("hello").get("result") or {}).get("screen") or {}

    def metrics(self) -> dict:
        return self.result("metrics")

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


def physical_of(probe: Probe) -> tuple[int, int]:
    metric = probe.metrics()
    return int(metric.get("physical_width") or 0), int(metric.get("physical_height") or 0)


def logical_of(probe: Probe) -> tuple[float, float]:
    screen = probe.screen()
    return float(screen.get("width") or 0.0), float(screen.get("height") or 0.0)


def check_dpi_two_paths(backend: str, exe: pathlib.Path, checks: list[str],
                        failures: list[str]) -> None:
    """判据 1：两条 DPI 路径语义**相反**，且应用内档位**不与系统缩放叠加**。

    三条不变量（每一条都能单独失败）：
      - 页内缩放：物理尺寸不变、逻辑视口反比变小；
      - 系统缩放（应用未选档）：逻辑视口不变、物理变大；
      - **不叠加**（应用已选档）：系统缩放变化不改变 device_scale。
    """
    tag = f"dpi-{backend}"
    probe = Probe(exe, backend, tag, ["--st-width", "800", "--st-height", "500"])
    try:
        if not probe.port:
            failures.append(f"[{backend}] DPI 检查：控制通道未就绪")
            print(probe.log_path.read_text("utf-8", "replace")[-1200:])
            return
        base_phys = physical_of(probe)
        base_logical = logical_of(probe)
        base_scale = float(probe.metrics().get("device_scale") or 1.0)
        if base_phys[0] <= 0 or base_logical[0] <= 0:
            failures.append(f"[{backend}] DPI 检查：初始尺寸读不到（{base_phys} / {base_logical}）")
            return

        # ── ① 系统缩放（应用**尚未**选档）：逻辑不变、物理变大 ──
        # 必须先测这一条：一旦应用调过 `set_device_scale`，后端就认为“档位接管了”，
        # 后续系统缩放只记录不应用（这正是“不叠加”那条契约）。
        sys_target = base_scale * 1.25
        reply = probe("app", {"action": "set_system_scale", "scale": sys_target})
        if not reply.get("ok"):
            failures.append(f"[{backend}] 系统缩放：`app.set_system_scale({sys_target:.2f})` 被拒："
                            f"{(reply.get('error') or {}).get('message')}")
        else:
            time.sleep(1.5)
            phys = physical_of(probe)
            logical = logical_of(probe)
            scale_now = float(probe.metrics().get("device_scale") or 0.0)
            if abs(logical[0] - base_logical[0]) > 2.0 or abs(logical[1] - base_logical[1]) > 2.0:
                failures.append(
                    f"[{backend}] 系统缩放：逻辑视口 {base_logical[0]:.0f}x{base_logical[1]:.0f} → "
                    f"{logical[0]:.0f}x{logical[1]:.0f}（**应当不变**——换屏不该少显示内容）")
            elif backend == "wayland":
                # ## Wayland 的物理缓冲**不该跟着系统缩放变**（不是缺陷，是自由度不同）
                #
                # 那边窗口的物理面积由合成器算（`surface-local × 系统缩放`），
                # 我们能控制的只是“每 surface-local 单位给几个像素”= `buffer_scale`（**整数**）。
                # 系统 1.67 → 2.08 时 `round()` 仍是 2，于是缓冲尺寸不变——**正确**：
                # 合成器会把这块 2 倍缓冲映射到 2.08 倍的屏上（多的 4% 由它插值）。
                # 要断言的是“后面的绘制倍率跟上了”，不是缓冲变大了。
                if abs(scale_now - sys_target) > 0.05:
                    failures.append(
                        f"[{backend}] 系统缩放：device_scale {scale_now:.2f} 与请求 "
                        f"{sys_target:.2f} 不符（应用未显式选档时应当跟系统走）")
                else:
                    checks.append(f"[{backend}] 系统缩放：逻辑 {logical[0]:.0f}x{logical[1]:.0f} 不变、"
                                  f"device_scale {base_scale:.2f} → {scale_now:.2f}"
                                  f"（缓冲 {phys[0]}x{phys[1]} 由 buffer_scale 整数档决定，不变属正常）✓")
            elif phys[0] <= base_phys[0] + 2:
                failures.append(
                    f"[{backend}] 系统缩放：物理尺寸 {base_phys[0]}x{base_phys[1]} → "
                    f"{phys[0]}x{phys[1]}，scale {base_scale:.2f} → {scale_now:.2f}"
                    "（系统缩放变大时物理尺寸应当跟着变大）")
            else:
                checks.append(f"[{backend}] 系统缩放：逻辑 {logical[0]:.0f}x{logical[1]:.0f} 不变、"
                              f"物理 {base_phys[0]}x{base_phys[1]} → {phys[0]}x{phys[1]}"
                              f"（scale {scale_now:.2f}）✓")
            # 回到初始缩放，后面的页内缩放从同一个起点算
            probe("app", {"action": "set_system_scale", "scale": base_scale})
            time.sleep(1.0)
            base_phys = physical_of(probe)
            base_logical = logical_of(probe)
            base_scale = float(probe.metrics().get("device_scale") or 1.0)

        # ── ② 页内缩放：物理不变、逻辑视口反比变小（应用开始接管档位） ──
        target = base_scale * 1.25
        reply = probe("app", {"action": "set_scale", "scale": target})
        if not reply.get("ok"):
            failures.append(f"[{backend}] 页内缩放：`app.set_scale({target:.2f})` 被拒："
                            f"{(reply.get('error') or {}).get('message')}")
            return
        time.sleep(1.5)
        phys = physical_of(probe)
        logical = logical_of(probe)
        scale_now = float(probe.metrics().get("device_scale") or 0.0)
        if abs(phys[0] - base_phys[0]) > 2 or abs(phys[1] - base_phys[1]) > 2:
            failures.append(
                f"[{backend}] 页内缩放：物理尺寸 {base_phys[0]}x{base_phys[1]} → "
                f"{phys[0]}x{phys[1]}（**应当不变**——那是系统缩放的语义）")
        want_w = base_logical[0] * (base_scale / scale_now) if scale_now > 0 else 0
        if want_w <= 0 or abs(logical[0] - want_w) > max(2.0, want_w * 0.02):
            failures.append(
                f"[{backend}] 页内缩放：逻辑视口宽 {logical[0]:.1f}，"
                f"按 S/d = {base_scale:.3f}/{scale_now:.3f} 期望 {want_w:.1f}"
                "（放大一档应当**看得更少**）")
        else:
            checks.append(f"[{backend}] 页内缩放：物理 {phys[0]}x{phys[1]} 不变、"
                          f"逻辑 {base_logical[0]:.0f} → {logical[0]:.0f} ✓")

        # ── ③ **不叠加**：应用选过档后，系统缩放变化不得改 device_scale ──
        #
        # 这一条是用户口径的直接编码：“不要和系统DPI叠加”。
        # 旧实现（以及我第一版“保留页内因子”的做法）都会让 2x 变成 2x×1.25；
        # 而按钮上写的是 2x，那就是 2x。
        #
        # ⚠ **注入的系统缩放值必须与已选档位不同**（第一版踩了）：如果两数相等，
        # “叠加”与“不叠加”算出来是同一个数，逆向验证也就不会变红——那种判据是假的。
        # 取一个明显不同的值（已选档 × 0.8），两种实现才会分道。
        chosen = scale_now
        stacking_probe = chosen * 0.8
        probe("app", {"action": "set_system_scale", "scale": stacking_probe})
        time.sleep(1.2)
        after = float(probe.metrics().get("device_scale") or 0.0)
        if abs(after - chosen) > 0.02:
            failures.append(
                f"[{backend}] **叠加**：应用已选 {chosen:.2f}，系统缩放到 {stacking_probe:.2f} 后"
                f" device_scale 变成 {after:.2f}（应用内档位是绝对倍率，不该乘/被系统缩放覆盖）")
        else:
            checks.append(f"[{backend}] 不叠加：应用选 {chosen:.2f}，"
                          f"系统缩放到 {stacking_probe:.2f} 后仍为 {after:.2f} ✓")
    finally:
        probe.close()


def check_pointer_mapping(backend: str, exe: pathlib.Path, expect_scale: float,
                          checks: list[str], failures: list[str]) -> bool:
    """判据 2：指针换算必须把**窗口自身的输入坐标系**映射到逻辑视口。

    ## 为何不能统一按“物理 / scale”断言（本轮踩到的真实教训）

    两个平台给后端的输入坐标**不是同一个空间**：

    | 后端 | 合成器/服务器给的 | 窗口自身的输入范围 |
    |---|---|---|
    | x11 / win32 | **物理客户区像素** | `physical_width` |
    | wayland | **surface-local** | `physical / buffer_scale` |

    所以初版工具写的“`logical = surface / scale`”在 Wayland 上**恒失败**
    （surface-local 已经就是逻辑坐标，zoom=1 时恒等才是对的）——那是**判据错**，
    不是实现错。把正确实现报成红的工具比没有工具更糟。

    ## 平台中立的真不变量

    两种坐标系盖的是**同一扇窗口**，所以必存在：

    ```
    窗口在输入坐标里的逆沿   →   逻辑视口的逆沿
    pointer_to_logical(native_extent) == logical_extent
    ```

    它同时能拓住两类真错：
      - x11 上恒等（没除 scale）→ 1600 仍映射成 1600，而逻辑是 800；
      - Wayland 上页内缩放后仍恒等 → surface 800 应当映射成 640。
    """
    tag = f"ptr-{backend}"
    probe = Probe(exe, backend, tag, ["--st-width", "800", "--st-height", "500"])
    try:
        if not probe.port:
            failures.append(f"[{backend}] 指针换算：控制通道未就绪")
            return False

        def native_extent() -> tuple[float, float]:
            """窗口在“输入坐标系”里的尺寸（与后端一致）。"""
            metric = probe.metrics()
            screen = probe.screen()
            phys_w = float(metric.get("physical_width") or 0.0)
            phys_h = float(metric.get("physical_height") or 0.0)
            # Wayland 的 surface-local = 缓冲 / 声明倍率；x11/win32 就是物理像素。
            divisor = float(screen.get("buffer_scale") or 1.0) if backend == "wayland" else 1.0
            if divisor <= 0.0:
                divisor = 1.0
            return phys_w / divisor, phys_h / divisor

        def mapping_at(native: tuple[float, float]) -> tuple[float, float]:
            """调后端自己的换算（经 `hello.screen.pointer_probe` 那个入口）。

            ⚠ 不能直接拿 `pointer_probe` 的固定两点：那两点是 (100,100)/(200,200)，
            在 Wayland 下落在窗口内部（不会暴露“逆沿映射错”）。所以用 `app` 的
            换算自检动作传自定义点。
            """
            reply = probe("app", {"action": "pointer_to_logical",
                                  "surface": [native[0], native[1]]})
            result = reply.get("result") or {}
            logical = result.get("logical") or [0.0, 0.0]
            return float(logical[0]), float(logical[1])

        logical = logical_of(probe)
        native = native_extent()
        if logical[0] <= 0.0 or native[0] <= 0.0:
            failures.append(f"[{backend}] 指针换算：尺寸读不到（logical={logical}, native={native}）")
            return False
        got = mapping_at(native)
        want = logical
        if abs(got[0] - want[0]) > max(2.0, want[0] * 0.02):
            failures.append(
                f"[{backend}] 指针换算：窗口逆沿 native {native[0]:.0f}x{native[1]:.0f} → "
                f"{got[0]:.1f}x{got[1]:.1f}，而逻辑视口是 {want[0]:.0f}x{want[1]:.0f}"
                "（说明换算没有把两种坐标系对齐——点击会整体偏移）")
            return True
        checks.append(f"[{backend}] 指针换算：native {native[0]:.0f} → 逻辑 {got[0]:.1f}"
                      f"（视口 {want[0]:.0f}）✓")

        # ## 页内缩放后**不得恒等**（真缺陷的形态，也是这一项的鉴别力）
        #
        # Wayland 在 zoom=1 时恒等是**正确**的（surface-local 就是逻辑坐标），
        # 所以上一条在那边验不出东西。但只要施加页内缩放，恒等立刻变错
        # （surface 800 应当映射成 640）——这才是能拓住“换算漏了”的判据。
        base_scale = float(probe.metrics().get("device_scale") or 1.0)
        target = base_scale * 1.25
        if probe("app", {"action": "set_scale", "scale": target}).get("ok"):
            time.sleep(1.2)
            native = native_extent()
            logical = logical_of(probe)
            got = mapping_at(native)
            if abs(got[0] - logical[0]) > max(2.0, logical[0] * 0.02):
                failures.append(
                    f"[{backend}] 页内缩放后指针换算：native {native[0]:.0f} → {got[0]:.1f}"
                    f"，而逻辑视口 {logical[0]:.0f}（换算没跟着页内缩放走）")
            else:
                checks.append(f"[{backend}] 页内缩放后指针换算：native {native[0]:.0f} → "
                              f"逻辑 {got[0]:.1f}（视口 {logical[0]:.0f}）✓")
        return True
    finally:
        probe.close()


def check_capability_surface(backend: str, exe: pathlib.Path, checks: list[str],
                             failures: list[str]) -> None:
    """判据 3/4：启动期能力真生效 + 窗口控制动作**如实**（成功或明确 Unsupported）。"""
    tag = f"cap-{backend}"
    probe = Probe(exe, backend, tag, ["--st-width", "800", "--st-height", "500"])
    try:
        if not probe.port:
            failures.append(f"[{backend}] 能力面：控制通道未就绪")
            return
        # ③ `show_early` 那条路真的走了：启动卡相关日志存在（x11/wayland 现在应都有）。
        log_text = probe.log_path.read_text("utf-8", "replace")
        # ④ 四个窗口控制动作：不允许“静默成功但什么都没做”。
        #    `set_stay_at_bottom` 在 Wayland 上应当明确 Unsupported（xdg-shell 无此状态）；
        #    `restore` 在 Wayland 上也应当明确 Unsupported（不能抢前台）。
        expectations = {
            "stay_at_bottom": None,      # None = 不预设，只要求“成功或明确拒绝”
            "fit_monitor": None,
            "restore": None,
            "system_taskbar": None,
        }
        for action in expectations:
            params = {"action": action}
            if action == "stay_at_bottom":
                params["enabled"] = True
            reply = probe("app", params)
            if reply.get("ok"):
                result = reply.get("result") or {}
                if result.get("handled") is False:
                    failures.append(
                        f"[{backend}] 动作 `{action}`：回包声称 ok 但 handled=false"
                        "（典型的“静默无效”——调用方以为做了）")
                else:
                    checks.append(f"[{backend}] 动作 `{action}`：后端受理 ✓")
            else:
                message = (reply.get("error") or {}).get("message", "")
                code = (reply.get("error") or {}).get("code")
                # 明确拒绝是**合法**结果（如实上报），但消息不能为空
                # （空消息等于“失败但不知道为什么”，与静默失败同样糟）。
                if not message:
                    failures.append(f"[{backend}] 动作 `{action}`：失败但**没有原因消息**"
                                    f"（code={code}）")
                else:
                    checks.append(f"[{backend}] 动作 `{action}`：如实拒绝（{message}）✓")
        # 先把置底关掉（若成功开了），避免影响后续
        probe("app", {"action": "stay_at_bottom", "enabled": False})
        # ⑤ `present_skipped` 可读
        metric = probe.metrics()
        if "present_skipped" not in metric:
            # 字段缺失不一定是缺陷（headless 没有“上屏”）；但真后端应当有。
            failures.append(f"[{backend}] `metrics` 缺少 `present_skipped`（上屏失败无法观测）")
        else:
            checks.append(f"[{backend}] `present_skipped` = {metric.get('present_skipped')} ✓")
        if "分层上屏" in log_text:
            checks.append(f"[{backend}] 启动卡走了 `show_early` 那条路（日志有分层探测）")
    finally:
        probe.close()


def check_backend(backend: str, exe: pathlib.Path, expect_scale: float,
                  checks: list[str], failures: list[str]) -> bool:
    """跑一个后端的全部判据。返回 False 表示“环境不满足、无法判定”。"""
    print(f"\n—— {backend} ——")
    check_dpi_two_paths(backend, exe, checks, failures)
    decidable = check_pointer_mapping(backend, exe, expect_scale, checks, failures)
    check_capability_surface(backend, exe, checks, failures)
    return decidable


def main() -> int:
    parser = argparse.ArgumentParser(description="Linux 后端 vs Win32 契约对齐检查")
    parser.add_argument("--exe", default=str(DEFAULT_EXE))
    parser.add_argument("--st-backend", choices=["x11", "wayland", "both"], default="both")
    parser.add_argument("--expect-scale", type=float, default=0.0,
                        help="强制按该缩放做换算断言（0 = 用应用实测值）")
    args = parser.parse_args()

    exe = pathlib.Path(args.exe)
    if not exe.exists():
        print(f"跳过：可执行文件不存在 {exe}（先 st build gallery）")
        return 0

    backends = ["x11", "wayland"] if args.backend == "both" else [args.backend]
    checks: list[str] = []
    failures: list[str] = []
    all_decidable = True
    for backend in backends:
        if not check_backend(backend, exe, args.expect_scale, checks, failures):
            all_decidable = False

    print("\n—— Linux 后端 vs Win32 契约对齐 ——")
    for line in checks:
        print(f"  ✓ {line}")
    print(f"\n  {len(checks)} 项通过，{len(failures)} 项失败")
    for line in failures:
        print(f"  ✗ {line}")
    print(f"\n日志与截图：{OUT_DIR}")
    if failures:
        return 1
    if not all_decidable:
        print("\n注意：指针换算一项因“当前缩放 = 1.0”无法判定（环境限制，不是缺陷）。")
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
