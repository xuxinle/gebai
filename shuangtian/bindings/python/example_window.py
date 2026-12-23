"""霜天常驻窗口示例（Python）。

与 headless 示例的区别：这个**真的弹出一个窗口**，一直活着，直到你关掉它。

## 用法

    python example_window.py            # 弹窗
    python example_window.py --frames 60  # 只跑 60 帧就退出（自动化用）

## 主循环怎么写

    while not app.should_quit:
        app.tick_once()
        app.pump()
        time.sleep(1/60)

三个动作各管一件事，一个都不能省：
  · tick_once() —— 排版 + 绘制 + 送显（不调就等于没画）
  · pump()      —— 把事件分派给 on() 注册的处理器（不调按钮就没反应）
  · sleep       —— 让出 CPU（不睡就是 100% 占一个核，风扇会叫）
"""

from __future__ import annotations

import math
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import shuangtian as st

# 波形绘制逻辑只有一份，在 example_demo 里
from example_demo import chart_commands

UI_XML = """
<Column gap="10" padding="16">
  <Text id="title" size="20" weight="bold">霜天 · 常驻窗口</Text>
  <Text id="hint" size="12" color="#8b949e">点按钮、按 Ctrl+S、关窗口都能看到反应</Text>
  <Row gap="8">
    <Button id="btn-add" text="点我 +1" />
    <Button id="btn-wave" text="切换波形" />
  </Row>
  <Canvas id="chart" width="360" height="180" label="波形图" />
  <Text id="status" size="12" color="#58a6ff">等待操作…</Text>
</Column>
"""


# 波形绘制复用 example_demo.chart_commands，**本文件不写波形代码**。
#
# 早先本文件有一份 34 行的 build_wave，与 demo 那份是同一算法的两次手写
# （只差画布尺寸与采样数）。两处并存的实际代价：改一处忘一处，
# 两个示例画出的图就对不上——而"对不上"用眼睛很难发现。
#
# 尺寸也统一到 demo 的 360×180：与其为 440×200 再写一层缩放包装
# （实测那反而多 3 行，且引入了"缩放系数对不对"的新问题），
# 不如让两个示例用同一块画布——示例要展示的是"能画"，不是"画多大"。
from example_demo import chart_commands


def main() -> int:
    # ── 命令行参数 ──
    max_frames = 0
    if "--frames" in sys.argv:
        max_frames = int(sys.argv[sys.argv.index("--frames") + 1])

    # ── 建应用 ──
    #
    # 三个必须显式给的选项：
    #   fill_work_area=False —— 默认 true 会把窗口铺满整个工作区，
    #                           "我要一个 520×560 的窗口"就没有意义了。
    #   decorations=True     —— 默认 false 是无边框窗口（框架自绘窗框），
    #                           想用系统标题栏/关闭按钮就显式要。
    #   headless 不传          —— 交给框架自动选平台后端（有显示就用 win32）。
    options = st.AppOptions(width=520, height=560)
    options.title = "霜天 · 常驻窗口"
    options.fill_work_area = False
    options.decorations = True
    app = st.App("resident-window", options=options)

    app.start()
    metrics = app.metrics()
    print(f"后端 = {metrics.get('backend')}  headless = {metrics.get('headless')}")
    if metrics.get("headless"):
        print("!! 落到 headless 了：没有可用显示，窗口不会出现")
        print("   （此时仍会正常渲染并截图，只是不上屏）")
    print(f"视口 = {app.viewport}")

    app.set_root(app.build_xml(UI_XML))
    app.tick_once()

    # ── 状态 ──
    state = {"clicks": 0, "phase": 0.0, "running": True}
    chart = app.find("#chart")
    status = app.find("#status")

    def repaint() -> None:
        chart.set_commands(chart_commands(state["phase"]))

    repaint()
    app.tick_once()

    # ── 事件处理器 ──
    #
    # 注意：处理器在 pump() 里被调用，此时**不能**再调 pump()（会重入）。
    # 改完界面标记后，下一个 tick 自然会画出来。
    def on_add(event: dict) -> None:
        state["clicks"] += 1
        status.set(text=f"被点了 {state['clicks']} 次")
        print(f"  点击 #{state['clicks']}")

    def on_wave(event: dict) -> None:
        state["phase"] += math.pi / 2
        repaint()
        status.set(text=f"波形相位 {state['phase']:.2f}")
        print(f"  切换波形 → 相位 {state['phase']:.2f}")

    app.on("click", "#btn-add", on_add)
    app.on("click", "#btn-wave", on_wave)

    # 快捷键：命中时推一条 kind="shortcut" 的事件
    app.register_shortcut("s", st.MOD_CTRL, "demo.save")

    def on_shortcut_event(event: dict) -> None:
        if event.get("kind") == "shortcut" and event.get("key") == "demo.save":
            status.set(text="Ctrl+S 被按下")
            print("  Ctrl+S 命中")

    app.on("shortcut", "*", on_shortcut_event)

    print("\n窗口已弹出，关掉它或按 Ctrl+C 退出。\n")

    # ── 主循环 ──
    frame = 0
    started = time.time()
    try:
        while state["running"] and not app.should_quit:
            app.tick_once()      # 排版 + 绘制 + 送显
            app.pump()           # 分派事件给 on() 的处理器
            frame += 1
            if max_frames and frame >= max_frames:
                print(f"\n跑满 {max_frames} 帧，按参数退出")
                break
            time.sleep(1.0 / 60.0)
    except KeyboardInterrupt:
        print("\nCtrl+C 退出")

    elapsed = time.time() - started
    fps = frame / elapsed if elapsed > 0 else 0.0
    print(f"\n共 {frame} 帧 / {elapsed:.1f} 秒 ≈ {fps:.0f} fps")
    print(f"点击 {state['clicks']} 次，最后状态文本 = {status.text!r}")

    app.destroy()
    print("窗口已关闭")
    return 0


if __name__ == "__main__":
    sys.exit(main())
