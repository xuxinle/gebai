"""霜天六语言示例（Python 版）。

## 这套示例要证明什么

六种语言跑**同一份界面**、画**同一张图**，产物应当一致。所以：
  · 界面用同一段 XML（语言无关）
  · 画布用同一串绘制指令（同样的几何）
  · 最后各存一张 PNG，横向对比

## 示例本身展示的能力

  ① XML 建界面（含内建组件）
  ② Canvas 自定义绘制（宿主语言算数据、C++ 光栅化）
  ③ 事件轮询 + 交互（按钮点击）
  ④ 快捷键（推事件，不回调）
  ⑤ 焦点 / 命中 / 无障碍查询
  ⑥ 多窗口（主窗 + 子窗，各持独立界面树）
"""

from __future__ import annotations

import math
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import shuangtian as st

# ══════════════════════════════════════════════════════════════════════════
# 界面：同一段 XML（六语言完全一致）
# ══════════════════════════════════════════════════════════════════════════
UI_XML = """
<Column gap="10" padding="16">
  <Text id="title" size="20" weight="bold">霜天 · Python 示例</Text>
  <Text id="hint" size="12" color="#8b949e">点按钮看事件；Ctrl+S 触发快捷键</Text>
  <Row gap="8">
    <Button id="btn-a" text="加一次点击" />
    <Button id="btn-b" text="换个颜色" />
  </Row>
  <Canvas id="chart" width="360" height="180" label="正弦波形图" />
  <Text id="status" size="12" color="#58a6ff">等待操作…</Text>
</Column>
"""


def chart_commands(phase: float = 0.0) -> list[dict]:
    """造一张波形图：背景 + 网格 + 折线 + 标记圆。

    数据（正弦值）在**宿主语言**算，绘制在 C++ 发生，中间只过一串 JSON。
    """
    commands: list[dict] = [{"op": "clear", "color": "#0d1117"}]

    # 网格
    for index in range(1, 4):
        y = 180 * index / 4
        commands.append(
            {"op": "line", "x1": 0, "y1": y, "x2": 360, "y2": y,
             "stroke": "#21262d", "width": 1}
        )
    for index in range(1, 6):
        x = 360 * index / 6
        commands.append(
            {"op": "line", "x1": x, "y1": 0, "x2": x, "y2": 180,
             "stroke": "#21262d", "width": 1}
        )

    # 正弦波
    points = []
    for index in range(64):
        x = 360.0 * index / 63
        y = 90.0 - 55.0 * math.sin(index / 64 * 4 * math.pi + phase)
        points.append([round(x, 2), round(y, 2)])
    commands.append({"op": "polyline", "points": points, "stroke": "#38bdf8", "width": 2})

    # 中线
    commands.append(
        {"op": "line", "x1": 0, "y1": 90, "x2": 360, "y2": 90,
         "stroke": "#30363d", "width": 1}
    )

    # 右侧标记圆
    commands.append({"op": "circle", "cx": 360, "cy": 90, "r": 5, "fill": "#f87171"})
    return commands


def main() -> int:
    print("=== 霜天 Python 示例 ===")

    app = st.App("demo-python", options=st.AppOptions(headless=True, width=440, height=420))
    app.start()

    # ① 建界面
    app.set_root(app.build_xml(UI_XML))
    app.tick_once()
    print(f"① 界面已建：window_count={app.window_count}, viewport={app.viewport}")

    # ② 画图
    chart = app.find("#chart")
    chart.set_commands(chart_commands(0.0))
    app.tick_once()
    print(f"② Canvas 已画：{chart.painted_count} 条指令，诊断={chart.canvas_diagnostics()}")

    # ③ 事件 + 交互
    clicks = {"count": 0}

    def on_click(event: dict) -> None:
        clicks["count"] += 1
        status = app.find("#status")
        status.set(text=f"按钮 A 被点了 {clicks['count']} 次")
        app.tick_once()

    app.on("click", "#btn-a", on_click)
    # 触发动作走元素级 invoke（ABI 没有"按坐标模拟点击"的入口；
    # invoke("click") 直接问控件"你处理了吗"，返回值是权威答复）
    btn_a = app.find("#btn-a")
    handled_click = False
    for _ in range(2):
        handled_click = btn_a.invoke("click")
        app.tick_once()
        app.pump()          # pump() 取事件并分派给 on() 注册的处理器
    print(f"③ 事件：点击处理了 {clicks['count']} 次（invoke 返回 {handled_click}），"
          f"状态文本 = {app.find('#status').text!r}")

    # ④ 快捷键（推事件，不回调）
    app.register_shortcut("s", st.MOD_CTRL, "demo.save")
    app.poll_events()                      # 清掉启动期事件
    handled = app.simulate_shortcut("s", st.MOD_CTRL)
    app.tick_once()
    events = app.poll_events()
    shortcut_names = [e.get("key") for e in events if e.get("kind") == "shortcut"]
    # 若这一批里没有，再 pump 一轮（合成事件可能在下一帧才进队列）
    if not shortcut_names:
        app.tick_once()
        shortcut_names = [e.get("key") for e in app.poll_events()
                          if e.get("kind") == "shortcut"]
    print(f"④ 快捷键：Ctrl+S handled={handled}, 事件里的登记名={shortcut_names}")

    # ⑤ 焦点 / 命中 / 无障碍
    focused = btn_a.focus()
    app.tick_once()
    bounds = btn_a.bounds
    hit = app.hit_test(
        int(bounds["x"] + bounds["width"] / 2),
        int(bounds["y"] + bounds["height"] / 2),
    )
    semantics = chart.semantics
    print(f"⑤ 焦点={focused}/{app.focused_id}, 命中={hit!r}, "
          f"光标={btn_a.cursor_at()!r}, 画布无障碍={semantics.get('role')!r}")

    # ⑥ 多窗口
    palette = app.create_window("palette", "调色板", 240, 160)
    app.set_window_root(
        palette,
        app.build_xml('<Column padding="12"><Text id="p-title">子窗口</Text>'
                      '<Canvas id="p-viz" width="180" height="80" /></Column>'),
    )
    app.tick_once()
    sub_viz = app.window_find(palette, "#p-viz")
    sub_viz.set_commands([
        {"op": "clear", "color": "#161b22"},
        {"op": "circle", "cx": 90, "cy": 40, "r": 30, "fill": "#238636"},
        {"op": "text", "x": 8, "y": 20, "text": "子窗口", "size": 12, "color": "#e6edf3"},
    ])
    app.tick_once()
    print(f"⑥ 多窗口：ids={app.window_ids}, 子窗画布画了 {sub_viz.painted_count} 条")

    # ⑦ 换颜色（证明指令真的驱动画面）
    hash_before = app.capture_hash()
    chart.set_commands(chart_commands(math.pi / 2))
    app.tick_once()
    hash_after = app.capture_hash()
    print(f"⑦ 改指令后画面变化：{hash_before} → {hash_after} "
          f"({'变了' if hash_before != hash_after else '没变！'})")

    # ⑧ 落盘截图
    #
    # 输出路径取命令行第一个参数（与另外五种语言的示例一致）；
    # 不给就落在当前目录。**不要**写死某个绝对路径——
    # 那样批量跑脚本时图会散落到别处，而脚本只报告"成功"。
    shot = app.capture()
    target = sys.argv[1] if len(sys.argv) > 1 else "demo-python.png"
    target = os.path.abspath(target)
    if os.path.dirname(target):
        os.makedirs(os.path.dirname(target), exist_ok=True)
    if os.path.exists(shot):
        os.replace(shot, target)
    print(f"⑧ 截图：{target}")

    # 子窗口截图（当前 ABI 明确不支持，如实报告而不是静默返回主窗画面）
    from shuangtian import _ffi as ffi_mod
    buf = ffi_mod.ctypes.create_string_buffer(512)
    code = ffi_mod._lib.st_window_capture(app._handle, b"palette", None, buf, 512)
    if code == 0:
        print(f"   子窗口截图：支持 → {buf.value.decode()}")
    else:
        print(f"   子窗口截图：明确不支持（码 {code}：{ffi_mod.last_error()}）")

    app.destroy()
    print("\n=== Python 示例完成 ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
