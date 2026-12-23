"""霜天 Python 绑定 —— 全部自测（一份文件跑完）。

## 为什么合成一个文件

原先分 7 个文件（binding / events / longtext / callback / canvas / control / window），
各自是一个独立脚本、各自定义 `check` 和计数器。那种结构在"跑全部"时要起 7 个进程，
而且新增一组就得改 run 脚本。

现在合成一份：共用一套 `check`，一组失败不影响其余组继续跑完。

## 断言一条没少

每个 part 的主体是原文件的逐行搬运（只做了缩进与去掉重复的 check 定义）。
要核对某项具体断言，搜对应的 part_ 函数即可。

## 人工验证「测试真能抓到 bug」

README「每门语言的专属坑」里记了几个已验证过的注入实验
（例如把 `st_element_text` 的 `std::string` 改回 `std::string_view`，
本文件的 longtext part 应当立刻变红）。
"""

from __future__ import annotations

import json
import math
import os
import sys
import traceback
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import shuangtian as st
from shuangtian import AbiError

_passed = 0
_failures: list[str] = []
_current_part = ""


def check(condition: bool, what: str) -> None:
    global _passed
    if condition:
        _passed += 1
        print(f"  [ok]   {what}")
    else:
        _failures.append(f"[{_current_part}] {what}")
        print(f"  [FAIL] {what}")


def check_raises(fn, code: int, what: str) -> None:
    global _passed
    try:
        fn()
    except AbiError as error:
        if error.code == code:
            _passed += 1
            print(f"  [ok]   {what} (code={error.code} {error.name})")
        else:
            _failures.append(f"{what}: wrong code {error.code} != {code}")
            print(f"  [FAIL] {what}: got code {error.code}, want {code}")
        return
    _failures.append(f"{what}: no exception")
    print(f"  [FAIL] {what}: no exception raised")


def run_part(name: str, fn) -> None:
    """跑一组。**一组崩了不影响其余组** —— 否则前一个失败会掩盖后面的状态。"""
    global _current_part
    _current_part = name
    print(f"\n── {name} " + "─" * (60 - len(name)))
    try:
        fn()
    except Exception:
        _failures.append(f"[{name}] 抛异常中断")
        print(f"  [FAIL] {name} 抛异常：")
        traceback.print_exc()


def part_binding() -> None:
    """基础 API（版本/句柄/建树/读写/截图）。"""
    print("=== Python binding self-test ===")

    # ── 1. 版本 ──
    print("\n[1] version")
    check(st.version().startswith("st-c/"), f"version = {st.version()}")
    check(st.abi_version() == 10000, f"abi_version = {st.abi_version()}")

    # ── 2. 组件自省（不需要起应用） ──
    print("\n[2] component introspection")
    components = st.App.components()
    check(len(components) >= 80, f"{len(components)} components")
    check("Text" in components, "Text present")
    check("Button" in components, "Button present")
    props = st.App.component_properties("Text")
    check("text" in props, "Text has 'text'")
    schema = st.App.component_schema("Switch")
    check(len(schema) >= 2, f"Switch schema has {len(schema)} entries")
    # 没有 schema 的组件必须返回空列表而不是报错
    empty_schema = st.App.component_schema("Panel")
    check(isinstance(empty_schema, list), f"Panel schema = {len(empty_schema)} entries (may be empty)")

    # ── 3. 起应用 ──
    print("\n[3] app lifecycle")
    options = st.AppOptions(headless=True, width=1024, height=768, title="py-test")
    app = st.App("py-test", options=options)
    check(app.headless, "headless reported")
    app.start()
    check(app.control_port > 0, f"control port = {app.control_port}")

    # ── 4. XML 建树 + 诊断 ──
    print("\n[4] XML build")
    xml = """
    <Column gap="8" padding="12">
      <Text id="title">Hello from Python</Text>
      <Button id="ok" variant="primary">OK</Button>
    </Column>
    """
    root = app.build_xml(xml)
    report = app.last_build_report
    check(root is not None and root.alive, "root element built")
    check(report.get("clean") is True, f"report clean: {report}")
    check(report.get("elements") == 3, f"elements = {report.get('elements')}")

    app.set_root(root)
    check(not root.alive, "root handle retired after set_root (Python side sees it)")

    # ── 5. 查找 + 读写 ──
    print("\n[5] find / read / write")
    title = app.find("#title")
    check(title is not None, "find('#title')")
    assert title is not None
    check(title.text == "Hello from Python", f"text = {title.text!r}")
    check(title.type == "Text", f"type = {title.type}")

    result = title.set(text="Changed from Python")
    check("text" in result["changed"], f"changed = {result['changed']}")
    check(result["rejected"] == [], "no rejected properties")
    check(title.text == "Changed from Python", "text actually changed")

    # 拼错属性名必须出现在 rejected 里（而不是静默忽略）
    typo = title.set(textt="typo")
    check(
        any(r["name"] == "textt" and r["reason"] == "unknown_name" for r in typo["rejected"]),
        f"typo lands in rejected: {typo['rejected']}",
    )

    # find 找不到 → None（不是异常）
    check(app.find("#does-not-exist") is None, "missing element returns None (no exception)")

    # ── 6. handled 语义 ──
    print("\n[6] invoke + handled")
    handled_click = title.invoke("click")
    check(isinstance(handled_click, bool), f"invoke returns bool, click handled={handled_click}")
    handled_submit = title.invoke("submit")
    check(handled_submit is False, f"submit on Text handled={handled_submit}")

    # ── 7. 快照与属性面 ──
    print("\n[7] snapshot / properties")
    snap = title.snapshot()
    check(snap.get("type") == "Text", "snapshot has type")
    check("bounds" in snap, "snapshot has bounds")
    names = title.properties()
    check("text" in names, f"property_names has {len(names)} entries")

    # ── 8. 句柄生命周期（Python RAII） ──
    print("\n[8] handle lifetime")
    temp = app.create("Text", text="temp")
    check(temp.alive, "created element alive")
    temp.release()
    check(not temp.alive, "released element dead")
    check_raises(lambda: temp.text, st._ffi.ST_ERR_HANDLE, "using released element raises")

    # 上下文管理
    with app.create("Text", text="scoped") as scoped:
        check(scoped.alive, "with-block element alive")
    check(not scoped.alive, "element auto-released on with-exit")

    # 交所有权后不能再用
    moved = app.create("Text", text="moved")
    holder = app.find("#title")
    assert holder is not None
    holder.add_child(moved)
    check(not moved.alive, "child handle retired after add_child")

    # ── 9. 主循环 ──
    print("\n[9] main loop")
    frames = 0
    for _ in range(3):
        frame = app.tick_once()
        check(frame > 0, f"tick returned frame {frame}")
        frames += 1
    check(frames == 3, "ran 3 frames")
    metrics = app.metrics()
    check("frames" in metrics or "backend" in metrics, f"metrics keys = {list(metrics)[:4]}")

    # ── 10. 截图 ──
    print("\n[10] capture")
    path = app.capture()
    check(bool(path), f"capture path = {path}")
    if path and os.path.isfile(path):
        check(os.path.getsize(path) > 0, f"screenshot exists ({os.path.getsize(path)} bytes)")
        os.remove(path)
    hash1 = app.capture_hash()
    hash2 = app.capture_hash()
    check(bool(hash1), f"capture_hash = {hash1}")
    check(hash1 == hash2, "same frame -> same hash (stable)")

    # ── 11. 主题 ──
    print("\n[11] theme")
    app.theme_mode("dark")
    check(True, "theme_mode('dark') accepted")
    app.theme_mode("light")
    check(True, "theme_mode('light') accepted")

    # ── 12. 清理 ──
    print("\n[12] destroy")
    app.request_quit()
    check(app.should_quit, "quit flag set")
    app.destroy()
    check(True, "destroy ok")

    # 上下文管理形式
    with st.App("ctx-test", options=st.AppOptions(headless=True)) as app2:
        check(app2.control_port > 0, "with-statement app started")

    print(f"\n=== {_passed} passed, {len(_failures)} failed ===")
    for item in _failures:
        print(f"  FAILED: {item}")
    return len(_failures)


def part_events() -> None:
    """事件回调（UI → 宿主代码）。"""
    print("=== Python 事件回调自测 ===")

    app = st.App("ev-py", options=st.AppOptions(headless=True))
    root = app.build_xml("""
    <Column>
      <Button id="save" text="保存" />
      <Button id="cancel" text="取消" />
      <Input id="name" />
    </Column>
    """)
    app.set_root(root)
    app.start()
    app.tick_once()
    app.poll_events()   # 清空启动期事件

    print("\n[1] 合成事件能被宿主收到")
    ok = app.find("#save")
    ok.invoke("click")
    app.tick_once()
    events = app.poll_events()
    check(len(events) == 1, f"收到 {len(events)} 条事件")
    check(events[0]["kind"] == "click", f"kind = {events[0].get('kind')}")
    check(events[0]["id"] == "save", f"id = {events[0].get('id')}")
    check(events[0]["type"] == "Button", f"type = {events[0].get('type')}")

    print("\n[2] 焦点事件也在（不同 kind）")
    inp = app.find("#name")
    inp.invoke("focus")
    app.tick_once()
    events = app.poll_events()
    kinds = [e["kind"] for e in events]
    check("focus_in" in kinds, f"kinds = {kinds}")

    print("\n[3] 订阅过滤（C 侧丢弃，不进队列）")
    app.subscribe(["click"])
    ok.invoke("click")
    inp.invoke("focus")
    app.tick_once()
    events = app.poll_events()
    kinds = [e["kind"] for e in events]
    check(all(k == "click" for k in kinds) and len(kinds) >= 1,
          f"只收到 click: {kinds}")
    app.subscribe(None)

    print("\n[4] 分派器（on / pump）")
    received = []
    app.on("click", "#save", lambda e: received.append(("save", e["kind"])))
    app.on("click", "*", lambda e: received.append(("any", e["id"])))
    ok.invoke("click")
    app.tick_once()
    count = app.pump()
    check(count == 2, f"分派了 {count} 个处理器（精确匹配 + 通配）")
    check(("save", "click") in received, f"精确匹配命中了: {received}")
    check(("any", "save") in received, "通配符也命中了")

    print("\n[5] 不该命中的选择器不触发")
    received.clear()
    cancel = app.find("#cancel")
    cancel.invoke("click")
    app.tick_once()
    app.pump()
    check(("save", "click") not in received, f"点 cancel 不触发 save 的处理器: {received}")

    print("\n[6] off 注销")
    removed = app.off("click", "#save")
    check(removed == 1, f"移除 {removed} 个")
    received.clear()
    ok.invoke("click")
    app.tick_once()
    app.pump()
    check(("save", "click") not in received, "注销后不再触发")
    check(("any", "save") in received, "通配符仍有效")

    print("\n[7] 队列上限（丢旧留新 + 不静默）")
    app.off("click")
    app.on("click", "*", lambda e: None)
    for _ in range(800):
        ok.invoke("click")
    app.tick_once()
    events = app.poll_events()
    check(len(events) == 512, f"队列上限 512，实际 {len(events)}")
    check(app.last_dropped > 0, f"丢弃数被报告: {app.last_dropped}")
    print(f"         （800 次点击 → 保留 512 条，丢弃 {app.last_dropped} 条）")

    print("\n[8] run_events 主循环")
    app2 = st.App("ev-py-2", options=st.AppOptions(headless=True))
    app2.set_root(app2.build_xml('<Column><Button id="b" text="B" /></Column>'))
    hits = []
    app2.on("click", "*", lambda e: hits.append(e["id"]))
    app2.start()
    app2.tick_once()
    app2.poll_events()
    app2.find("#b").invoke("click")
    frames = app2.run_events(fps=0, max_frames=3)
    check(frames == 3, f"跑了 {frames} 帧")
    check(any(h == "b" for h in hits), f"主循环里分派到了: {hits}")
    app2.destroy()

    app.destroy()


def part_longtext() -> None:
    """长文本往返（不截断、不返回垃圾）。"""
    def payload(size: int) -> str:
        """造一段**可校验**的文本：每个位置字符不同，错位一定能发现。

        用纯 'A' 填不出问题——截断、错位、乱码都可能恰好还是 'A'。
        这里用 0-9A-Za-z 的循环模式，任何偏移或损坏都会让 CRC 不符。
        """
        alphabet = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
        return "".join(alphabet[i % len(alphabet)] for i in range(size))


    def crc(text: str) -> int:
        return zlib.crc32(text.encode("utf-8")) & 0xFFFFFFFF


    def main() -> int:
        print("=== 长文本往返自测（逐字节 + CRC 校验）===")

        app = st.App("longtext", options=st.AppOptions(headless=True))
        app.set_root(app.build_xml('<Column><Text id="big"></Text></Column>'))
        app.start()
        app.tick_once()
        big = app.find("#big")
        check(big is not None, "元素就位")

        # ── 1. 短文本基线（旧测试只覆盖到这里）──
        print("\n[1] 短文本基线")
        big.set(text="hello")
        check(big.text == "hello", f"短文本往返: {big.text!r}")

        # ── 2. 三档数据量，逐字节校验 ──
        print("\n[2] 三档数据量（逐字节 + CRC）")
        for size in (1024, 128 * 1024, 256 * 1024):
            expected = payload(size)
            res = big.set(text=expected)
            if "text" not in res.get("changed", []):
                check(False, f"{size} 字节：set 未生效 {res}")
                continue
            actual = big.text
            same_len = len(actual) == size
            same_crc = crc(actual) == crc(expected)
            first_diff = -1
            if not (same_len and same_crc):
                for index in range(min(len(actual), size)):
                    if actual[index] != expected[index]:
                        first_diff = index
                        break
            check(
                same_len and same_crc,
                f"{size:>7} 字节：长度 {len(actual)}/{size}"
                + ("" if same_len and same_crc else f" 首个差异位置={first_diff}"),
            )

        # ── 3. 快照里的 text 字段也必须正确（另一条读取路径）──
        print("\n[3] 快照路径（st_element_get）")
        expected = payload(4096)
        big.set(text=expected)
        snapshot = big.snapshot()
        check(
            snapshot.get("text") == expected,
            f"快照 text 字段完整（{len(snapshot.get('text', ''))}/{len(expected)}）",
        )

        # ── 4. 缓冲边界（cap = 0 / 1 / needed / needed+1）──
        #
        # 契约：返回**所需长度**；cap 不足时 out[0]='\0' 但长度是真的。
        # 这一步直接打 C ABI，绕开封装层——封装层自己会算缓冲，掩盖边界行为。
        print("\n[4] 缓冲边界（直接打 C ABI）")
        import ctypes

        from shuangtian import _ffi as ffi

        handle = big._require()
        expected = payload(100)
        big.set(text=expected)

        for cap in (0, 1, 50, 100, 101, 1024):
            buffer = ctypes.create_string_buffer(max(cap, 1))
            needed = ffi._lib.st_element_text(handle, buffer if cap else None, cap)
            ok = needed == 100
            if cap > 100:
                ok = ok and buffer.value.decode("utf-8") == expected
            elif cap > 0:
                # cap 不足：数据被截断，但必须以 NUL 结尾（不越界）
                ok = ok and buffer.value == b""
            check(ok, f"cap={cap:<5} needed={needed:<5} 行为符合契约")

        # ── 5. 写入超长后不影响其它元素 ──
        print("\n[5] 相邻元素不受影响")
        app2 = st.App("longtext2", options=st.AppOptions(headless=True))
        app2.set_root(
            app2.build_xml(
                '<Column><Text id="a">A</Text><Text id="b">B</Text>'
                '<Text id="big2"></Text></Column>'
            )
        )
        app2.start()
        app2.tick_once()
        app2.find("#big2").set(text=payload(300 * 1024))
        check(app2.find("#a").text == "A", "前一个元素未被污染")
        check(app2.find("#b").text == "B", "中间元素未被污染")
        app2.destroy()

        app.destroy()
    main()


def part_callback() -> None:
    """跨语言真回调（宿主函数注册为处理器）。"""
    print("=== Python 跨语言回调自测 ===")

    options = st.AppOptions(headless=True)
    options.enable_script = True
    app = st.App("cbtest", options=options)

    print("\n[0] 能力声明")
    check(st.expose_supported(), "expose_supported() 为真")

    print("\n[1] 注册回调（start 之前也能注册）")
    events: list = []
    app.callback("test.echo", lambda args: {"echo": args})
    app.callback("test.count", lambda args: events.append(1) or {"n": len(events)})
    check(len(app.callbacks()) == 2, f"callbacks() = {app.callbacks()}")

    app.set_root(app.build_xml('<Column><Text id="label">initial</Text></Column>'))
    app.start()
    app.tick_once()

    print("\n[2] JS 调宿主并拿到返回值")
    result = app.script_eval("JSON.stringify(app.test.echo('hi', 42))")
    check(result is not None, f"eval 返回: {str(result)[:80]}")
    # script_eval 返回的是 JSON 值；这里我们让它返回 JSON.stringify 的字符串
    if isinstance(result, str):
        parsed = json.loads(result)
    else:
        parsed = result
    check(parsed.get("echo") == ["hi", 42], f"回调收到参数 {parsed}")

    print("\n[3] 未注册的名字在 JS 侧不可见")
    check(
        app.script_eval("typeof app.test.nosuch") == "undefined",
        "未注册名字是 undefined（不存在全量轮询）",
    )

    print("\n[4] 多次调用累积状态")
    events.clear()
    for _ in range(3):
        app.script_eval("app.test.count()")
    check(len(events) == 3, f"回调被调 {len(events)} 次")

    print("\n[5] 返回值 None -> null")
    app.callback("test.null", lambda args: None)
    check(
        app.script_eval("app.test.null() === null") is True,
        "None 返回 -> null",
    )

    print("\n[6] Python 异常 -> JS catch")
    def boom(args):
        raise ValueError("intentional failure")

    app.callback("test.boom", boom)
    caught = app.script_eval(
        "try { app.test.boom(); 'no-error' } catch (e) { 'caught' }"
    )
    check(caught == "caught", f"JS 侧 catch 到了: {caught}")

    print("\n[7] 回调里改界面（重入）")
    def mutate(args):
        check(app.in_callback(), "回调内 in_callback() 为真")
        app.find("#label").set(text="changed by python")
        return {"ok": True}

    app.callback("test.mutate", mutate)
    app.script_eval("app.test.mutate()")
    app.tick_once()
    check(app.find("#label").text == "changed by python", "界面被回调改动")
    check(not app.in_callback(), "回调外 in_callback() 为假")

    print("\n[8] 注销")
    app.remove_callback("test.echo")
    check(
        app.script_eval("try { app.test.echo('x'); 'no-error' } catch (e) { 'caught' }")
        == "caught",
        "注销后调用报错",
    )

    print("\n[9] 大量调用稳定性")
    events.clear()
    for _ in range(300):
        app.script_eval("app.test.count()")
    app.tick_once()
    check(len(events) == 300, f"300 次回调全部执行（实际 {len(events)}）")

    app.destroy()


def part_canvas() -> None:
    """Canvas 自定义绘制。"""
    def build_wave_commands(samples: int = 60) -> list[dict]:
        """造一张波形图：背景 + 网格 + 中线 + 折线 + 标签。

        这段代码是"宿主语言算数据 → 推指令"这个模式的样板：
        数据（正弦值）在 Python 里算，绘制在 C++ 里发生，
        中间只过一串 JSON。
        """
        commands: list[dict] = [{"op": "clear", "color": "#0d1117"}]

        # 网格（横向 4 条、纵向 6 条）
        for index in range(1, 4):
            y = 200 * index / 4
            commands.append(
                {"op": "line", "x1": 0, "y1": y, "x2": 400, "y2": y,
                 "stroke": "#1f2937", "width": 1}
            )
        for index in range(1, 6):
            x = 400 * index / 6
            commands.append(
                {"op": "line", "x1": x, "y1": 0, "x2": x, "y2": 200,
                 "stroke": "#1f2937", "width": 1}
            )

        # 正弦波
        points = []
        for index in range(samples):
            x = 400.0 * index / (samples - 1)
            y = 100.0 - 60.0 * math.sin(index / samples * 4 * math.pi)
            points.append([round(x, 2), round(y, 2)])
        commands.append(
            {"op": "polyline", "points": points, "stroke": "#38bdf8", "width": 2}
        )

        # 中线
        commands.append(
            {"op": "line", "x1": 0, "y1": 100, "x2": 400, "y2": 100,
             "stroke": "#475569", "width": 1}
        )

        # 一个标记圆
        commands.append(
            {"op": "circle", "cx": 400, "cy": 100, "r": 4,
             "fill": "#f87171"}
        )

        # 标题
        commands.append(
            {"op": "text", "x": 8, "y": 20, "text": "signal", "size": 14,
             "color": "#e6edf3"}
        )
        return commands


    def main() -> int:
        print("=== Canvas 绘制演示（Python）===")

        app = st.App(
            "canvas-demo", options=st.AppOptions(headless=True, width=480, height=320)
        )
        app.start()

        root = app.build_xml(
            """
    <Column gap="8">
      <Text id="title">Canvas demo</Text>
      <Canvas id="wave" width="400" height="200" label="正弦波形" />
    </Column>
    """
        )
        app.set_root(root)
        app.tick_once()

        wave = app.find("#wave")
        check(wave is not None, "Canvas 元素就位")

        print("\n[1] 提交绘制指令")
        commands = build_wave_commands()
        wave.set_commands(commands)
        diagnostics = wave.canvas_diagnostics()
        check(diagnostics == [], f"无诊断（{len(commands)} 条指令全部合法）")

        print("\n[2] 读回指令")
        readback = wave.commands
        check(len(readback) == len(commands), f"读回 {len(readback)} 条")
        check(
            any(item.get("op") == "polyline" for item in readback),
            "含 polyline",
        )

        print("\n[3] 绘制计数")
        app.tick_once()
        painted = wave.painted_count
        check(painted == len(commands), f"本帧画了 {painted} 条（期望 {len(commands)}）")

        print("\n[4] 截图核验")
        shot = app.capture()
        check(bool(shot), f"截图落盘: {shot}")
        if shot:
            from pathlib import Path as _Path

            path = _Path(shot)
            if path.is_file():
                check(path.stat().st_size > 1000, f"截图大小 {path.stat().st_size} 字节")
                # 删掉临时产物（演示不留垃圾）
                path.unlink()

        print("\n[5] 改指令 → 画面变化")
        hash_before = app.capture_hash()
        wave.set_commands([{"op": "clear", "color": "#ffffff"}])
        app.tick_once()
        hash_after = app.capture_hash()
        check(hash_before != hash_after, f"哈希变化（{hash_before} → {hash_after}）")

        print("\n[6] 一条笔误不让整张图空白")
        wave.set_commands(
            [
                {"op": "clear", "color": "#101010"},
                {"op": "nosuchop", "x": 1},          # 未知 op → 跳过
                {"op": "line", "x1": 0, "y1": 0, "x2": 50, "y2": 50, "stroke": "#fff"},
                {"op": "rect", "x": 0, "y": 0, "w": 10, "h": 10},  # 缺 fill/stroke → 跳过
            ]
        )
        diagnostics = wave.canvas_diagnostics()
        check(len(diagnostics) == 2, f"记录了 {len(diagnostics)} 条诊断")
        app.tick_once()
        check(wave.painted_count == 2, f"合法指令照画（{wave.painted_count} 条）")

        app.destroy()
    main()


def part_control() -> None:
    """控制面（快捷键/DPI/焦点/命中/无障碍/WebView）。"""
    print("=== 阶段 3 控制面自测（Python）===")

    app = st.App("stage3", options=st.AppOptions(headless=True))
    app.start()
    app.set_root(
        app.build_xml(
            '<Column gap="8">'
            '<Text id="title">控制面</Text>'
            '<Input id="field" />'
            '<Button id="save" text="保存" />'
            '<Canvas id="viz" width="120" height="60" label="可视化" />'
            "</Column>"
        )
    )
    app.tick_once()

    # ── 1. 快捷键 ──
    print("\n[1] 快捷键")
    app.register_shortcut("s", st.MOD_CTRL, "file.save")
    shortcuts = app.shortcuts()
    check(any(item["key"] == "s" for item in shortcuts), "注册后出现在 shortcuts() 里")

    events = app.poll_events()          # 清空启动期事件
    handled = app.simulate_shortcut("s", st.MOD_CTRL)
    check(handled, "模拟 Ctrl+S 被处理")

    app.tick_once()
    events = app.poll_events()
    names = [e.get("key") for e in events]
    check("file.save" in names, f"事件里带登记名（实际 {names}）")

    check(not app.simulate_shortcut("x", st.MOD_CTRL), "未注册的 Ctrl+X 不命中")

    app.unregister_shortcut("s", st.MOD_CTRL)
    check(
        not any(item["key"] == "s" for item in app.shortcuts()),
        "注销后从 shortcuts() 消失",
    )

    # ── 2. DPI / 视口 ──
    print("\n[2] DPI / 视口")
    check(app.device_scale > 0, f"device_scale = {app.device_scale}")
    check(app.buffer_scale > 0, f"buffer_scale = {app.buffer_scale}")

    viewport = app.viewport
    check(viewport["width"] > 0 and viewport["height"] > 0,
          f"viewport = {viewport}")
    work_area = app.work_area
    check(work_area["width"] > 0, f"work_area = {work_area}")

    # ── 3. 焦点 ──
    print("\n[3] 焦点")
    field = app.find("#field")
    title = app.find("#title")

    check(field.is_focusable, "Input 可聚焦")
    check(not title.is_focusable, "Text 不可聚焦")

    check(field.focus(), "Input 接受焦点")
    app.tick_once()
    check(field.is_focused, "Input 现在是聚焦态")
    check(app.focused_id == "field", f"focused_id = {app.focused_id}")

    # 不可聚焦的必须拒绝（返回 False 而不是静默成功）
    check(not title.focus(), "Text 拒绝焦点（返回 False）")

    # ── 4. 命中 / 几何 ──
    print("\n[4] 命中 / 几何")
    bounds = field.bounds
    check(bounds["width"] > 0, f"field.bounds = {bounds}")

    # 在自己矩形中心点必须命中自己
    center_x = int(bounds["x"] + bounds["width"] / 2)
    center_y = int(bounds["y"] + bounds["height"] / 2)
    hit = app.hit_test(center_x, center_y)
    check(hit == "field", f"矩形中心命中自己（实际 {hit!r}）")

    check(app.hit_test(99999, 99999) == "", "窗口外不命中")

    # ── 5. 光标 ──
    print("\n[5] 光标")
    cursor = field.cursor_at()
    check(cursor == "text", f"Input 上是文本光标（实际 {cursor}）")
    save_cursor = app.find("#save").cursor_at()
    check(save_cursor == "hand", f"Button 上是手形（实际 {save_cursor}）")

    # ── 6. 无障碍 ──
    print("\n[6] 无障碍")
    viz = app.find("#viz")
    semantics = viz.semantics
    check(semantics["role"] == "image", f"Canvas role = {semantics['role']}")
    check(semantics["text"] == "可视化", "Canvas 的 label 出现在语义里")

    viz.set_semantics_text("改过的描述")
    check(viz.semantics["text"] == "改过的描述", "新描述生效")

    tree = app.semantics_tree
    check("children" in tree, "语义树含 children")
    check("role" in tree, "语义树含 role")

    # ── 7. WebView 降级 ──
    print("\n[7] WebView（可选能力降级）")
    check(not app.webview_supported, "headless 下如实报告不支持")
    reason = app.webview_unsupported_reason
    check(bool(reason), f"给出人话原因：{reason}")

    state = app.webview_state
    check(state.get("supported") is False, "state 里 supported=false")
    check("reason" in state, "state 里带 reason（免二次查询）")

    # 不支持时每个操作都要明确报错，而不是静默无效
    try:
        app.webview_navigate("https://example.com")
        check(False, "不支持时 webview_navigate 应该抛错")
    except st.AbiError as error:
        check("webview" in str(error).lower(), f"抛出的错误说明是 webview 能力不足")

    app.destroy()


def part_window() -> None:
    """多窗口。"""
    print("=== 多窗口自测（Python）===")

    app = st.App("multiwindow", options=st.AppOptions(headless=True))
    app.start()
    app.set_root(app.build_xml('<Column><Text id="main-label">主窗口</Text></Column>'))
    app.tick_once()

    # ── 1. 初始状态 ──
    print("\n[1] 初始状态")
    check(app.window_count == 1, "只有主窗口（count == 1）")
    check(app.window_ids == ["main"], f"ids = {app.window_ids}")
    check(app.window_state("main")["id"] == "main", "main 的 state 可读")

    # ── 2. 创建子窗口 ──
    print("\n[2] 创建子窗口")
    palette = app.create_window("palette", "调色板", 320, 240)
    check(palette == "palette", f"创建成功，id = {palette}")
    check(app.window_count == 2, "窗口数变成 2")
    check("palette" in app.window_ids, "ids 里含 palette")

    auto_id = app.create_window("", "自动命名", 200, 150)
    check(auto_id.startswith("win-"), f"自动命名 = {auto_id}")
    check(app.window_count == 3, "窗口数变成 3")

    # ── 3. id 校验 ──
    print("\n[3] id 校验")
    try:
        app.create_window("palette", "重复", 100, 100)
        check(False, "重复 id 应该被拒绝")
    except st.AbiError as error:
        check(True, f"重复 id 被拒绝：{str(error)[:40]}...")

    try:
        app.create_window("main", "占用保留名", 100, 100)
        check(False, "保留名 main 应该被拒绝")
    except st.AbiError:
        check(True, "保留名 main 被拒绝")

    # ── 4. 各窗口独立的界面树 ──
    print("\n[4] 独立的界面树")
    palette_root = app.build_xml('<Column><Text id="palette-label">色板</Text></Column>')
    app.set_window_root("palette", palette_root)
    app.tick_once()

    found = app.window_find("palette", "#palette-label")
    check(found is not None, "在 palette 里找得到 palette-label")

    # 关键断言：主窗口的树里不该有 palette 的元素
    cross = app.window_find("main", "#palette-label")
    check(cross is None, "在主窗口里找不到 palette 的元素（树是独立的）")

    main_label = app.window_find("main", "#main-label")
    check(main_label is not None, "主窗口自己的元素仍在")

    # ── 5. 单次 tick 驱动全部窗口 ──
    print("\n[5] 单次 tick 驱动全部窗口")
    sub_root = app.build_xml(
        '<Column><Canvas id="sub-viz" width="100" height="50" /></Column>'
    )
    app.set_window_root("palette", sub_root)
    app.tick_once()

    sub_viz = app.window_find("palette", "#sub-viz")
    check(sub_viz is not None, "子窗口里的 Canvas 就位")

    sub_viz.set_commands(
        [
            {"op": "clear", "color": "#000"},
            {"op": "line", "x1": 0, "y1": 0, "x2": 50, "y2": 50, "stroke": "#fff"},
        ]
    )
    app.tick_once()   # 一次 tick 应同时驱动主窗口与子窗口
    check(
        sub_viz.painted_count == 2,
        f"子窗口的 Canvas 在同一 tick 里被绘制（painted = {sub_viz.painted_count}）",
    )

    # ── 6. 主窗口保护 ──
    print("\n[6] 主窗口保护")
    try:
        app.destroy_window("main")
        check(False, "销毁 main 应该被拒绝")
    except st.AbiError as error:
        check(True, f"销毁 main 被拒绝：{str(error)[:40]}...")
    check(app.window_count == 3, "拒绝后窗口数不变")

    # ── 7. 销毁子窗口 ──
    print("\n[7] 销毁子窗口")
    app.destroy_window("palette")
    check(app.window_count == 2, "窗口数回到 2")
    check("palette" not in app.window_ids, "ids 里不再有 palette")

    # 销毁后同名 id 可复用（"关一个开一个"的正常用法）
    again = app.create_window("palette", "复用", 200, 200)
    check(again == "palette", "销毁后同名 id 可复用")

    # ── 8. 找不到窗口时明确报错 ──
    print("\n[8] 找不到窗口的处理")
    check(app.window_find("nosuchwindow", "#x") is None, "find 返回 None")
    state = app.window_state("nosuchwindow")
    check(state.get("id") == "nosuchwindow", "state 仍返回结构化信息（便于排障）")
    check(state.get("visible") is False, "未知窗口 visible = False")

    # ── 9. 关闭请求 / 焦点窗口 ──
    print("\n[9] 关闭请求 / 焦点窗口")
    check(not app.window_close_requested("main"), "主窗口未请求关闭")
    check(not app.window_close_requested("nosuchwindow"), "未知窗口不算请求关闭")
    check(app.focused_window == "main", f"焦点窗口 = {app.focused_window}")

    app.destroy()


def main() -> int:
    print("=== 霜天 Python 绑定 · 全部自测 ===")
    run_part("binding", part_binding)
    run_part("events", part_events)
    run_part("longtext", part_longtext)
    run_part("callback", part_callback)
    run_part("canvas", part_canvas)
    run_part("control", part_control)
    run_part("window", part_window)

    print()
    print("=" * 68)
    print(f"  {_passed} passed, {len(_failures)} failed")
    for failure in _failures:
        print(f"    FAILED: {failure}")
    print("=" * 68)
    return len(_failures)


if __name__ == "__main__":
    sys.exit(main())
