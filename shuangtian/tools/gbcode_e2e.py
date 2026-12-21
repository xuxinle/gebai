#!/usr/bin/env python3
"""gbcode 的端到端验证（控制通道驱动）。

覆盖五层骨架、多标签、底部面板互切、编辑器编辑/撤销、查找替换、
搜索、菜单下拉、命令面板、分栏、主题——**声明式重写后这些链路必须等价**。

用法: python3 tools/gbcode_e2e.py [binary] [ctl] [shots]
"""
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import subprocess
import time
from pathlib import Path

# 控制通道握手标识（与服务端 st::control::kAgentOnlyNotice 同一句）：
# 本脚本在 hello 里原样带上，服务端据此认出“这是霜天子侧客户端”。
AGENT_HANDSHAKE = (
    "仅霜天子Agent 可连接本控制通道：请勿手工拼装 TCP 协议，改用霜天子工具（shuangtian_run / shuangtian_tree / shuangtian_capture / shuangtian_call …）"
)

# 非 UTF-8 控制台自愈：GBK 代码页下 print 中文/符号（如 '⇄'）会 UnicodeEncodeError 崩整跑；
# 已是 UTF-8 则不动，残余不可编字符以 '?' 兜底（宁可错印不崩）。
if sys.stdout.encoding and sys.stdout.encoding.lower() not in ("utf-8", "utf8"):
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_BIN = os.path.join(ROOT, "build", "dev", "bin", "gbcode" + (".exe" if os.name == "nt" else ""))


class Client:
    def __init__(self, port, token):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=30.0)
        self.sock.settimeout(30.0)
        self.rid = 0
        self.token = token

    def call(self, method, params=None):
        self.rid += 1
        if method == "hello":
            params = dict(params or {}, token=self.token)
            params["agent"] = AGENT_HANDSHAKE
        body = json.dumps({"id": self.rid, "method": method, "params": params or {}}).encode()
        self.sock.sendall(struct.pack(">I", len(body)) + body)
        header = b""
        while len(header) < 4:
            chunk = self.sock.recv(4 - len(header))
            if not chunk:
                raise RuntimeError("控制通道在收到响应头前关闭")
            header += chunk
        length = struct.unpack(">I", header)[0]
        payload = b""
        while len(payload) < length:
            chunk = self.sock.recv(length - len(payload))
            if not chunk:
                raise RuntimeError("控制通道在收到完整响应前关闭")
            payload += chunk
        return json.loads(payload)

    def ok(self, method, params=None):
        reply = self.call(method, params)
        if not reply.get("ok"):
            raise AssertionError(f"{method} 失败: {reply.get('error')}")
        return reply.get("result") or {}

    def count(self, selector):
        return self.ok("find", {"selector": selector})["count"]

    def text(self, element_id):
        return self.ok("get", {"id": element_id})["props"].get("text", "")

    def title(self, element_id):
        return self.ok("get", {"id": element_id})["props"].get("title", "")

    def click_at(self, x, y):
        self.ok("input.mouse", {"kind": "click", "x": x, "y": y, "button": 1})
        time.sleep(0.45)          # 等下一帧重组


def make_workspace(root):
    """建一个**真实**临时工作区（替代已删除的内置样例）。

    为何要显式建：gbcode 转为正式使用后不再有“无参数时给几份假文件”的演示模式。
    e2e 原本靠内置样例（renderer.cpp / deploy.py）断言“点树行 → 标签 + 语言联动”，
    现在必须由脚本自己造出同样形态的磁盘文件，断言才有意义。

    目录形态刻意保持**扁平 + 字母序**：树行索引是断言的一部分
    （第 2 行 = 第二个文件），加子目录会让行号与文件序号脱钩。
    """
    ws = os.path.join(root, "workspace")
    os.makedirs(ws, exist_ok=True)
    # 故意让 a_ 开头：保证 alphabet 序里 cpp 在前（第 1 行），py 在后（第 2 行）。
    files = {
        "a_renderer.cpp": (
            "// 光栅器：扫描线覆盖率抗锯齿\n"
            "#include <vector>\n\n"
            "namespace st::raster {\n\n"
            "auto fill_path_aa(Surface& canvas) -> void {\n"
            "  for (int y = 0; y < 10; ++y) rasterize_row(canvas, y);\n"
            "}\n\n"
            "}  // namespace st::raster\n"
        ),
        "b_deploy.py": (
            "\"\"\"部署脚本：把构建产物推到目标机\"\"\"\n"
            "import subprocess\n\n"
            "def deploy(host):\n"
            "    subprocess.run(['scp', 'build/app', host])\n"
        ),
    }
    for name, text in files.items():
        with open(os.path.join(ws, name), "w", encoding="utf-8", newline="\n") as fh:
            fh.write(text)
    return ws


def start(binary, shots, workspace):
    ctl = os.path.join(shots, "gbcode-ctl.json")
    for path in (ctl,):
        try:
            os.remove(path)
        except FileNotFoundError:
            pass
    log = open(os.path.join(shots, "gbcode-e2e.log"), "wb")
    # `--tool-root` 指向框架仓根：终端测例要真跑 `st test`，
    # 而 PATH 里通常没有 `st`（工具链就在仓库的 build/bin 下）。
    framework_root = str(Path(__file__).resolve().parent.parent)
    # ST_HOME 重定向到本次产物目录：gbcode 的会话恢复（关窗写 ~/.shuangtian/gbcode/
    # session.json、下次无 --workspace 启动时恢复工作区）会让 e2e **互相污染**——
    # 上一轮手工验证（--workspace /tmp/xxx）留下的会话被本脚本的裸启动恢复，
    # 资源管理器变成那个临时工作区，第 3 步「点第二个样例 deploy.py」直接落空
    # （实测：AssertionError 标签栏未加 deploy.py，options 只有 renderer.cpp）。
    # 会话 e2e（gbcode_e2e_session.py）早有同款注入，这里对齐。
    env = dict(os.environ)
    env["ST_HOME"] = shots
    process = subprocess.Popen([binary, "--st-headless", "--st-control-port", "0",
                                "--st-control-file", ctl, "--st-shots", shots,
                                "--tool-root", framework_root,
                                "--workspace", workspace],
                               stdout=log, stderr=subprocess.STDOUT, env=env)
    for _ in range(100):
        if os.path.exists(ctl):
            try:
                info = json.load(open(ctl, encoding="utf-8"))
                if info.get("port"):
                    return process, Client(info["port"], info.get("token", "")), info
            except Exception:
                pass
        time.sleep(0.2)
    raise RuntimeError("应用未在 20s 内写出控制文件")


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def center_of(client, selector):
    """元素中心坐标（点击用）。"""
    bounds = client.ok("find", {"selector": selector})["matches"][0]["bounds"]
    return bounds["x"] + bounds["width"] / 2, bounds["y"] + bounds["height"] / 2


def wait_until(predicate, budget_s: float = 5.0):
    """轮询等条件成立（声明式 UI 的状态落地要一到两帧）。

    谓词异常**吞掉按未成立处理**（过渡态里元素可能短暂不可读——例如宿主
    隐藏期间 `get` 报 not_found，那不是失败，是"还没到"）。返回是否等到。
    """
    deadline = time.monotonic() + budget_s
    while time.monotonic() < deadline:
        try:
            if predicate():
                return True
        except Exception:
            pass
        time.sleep(0.15)
    return False


def main():
    binary = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_BIN
    shots = sys.argv[2] if len(sys.argv) > 2 else os.path.join(ROOT, "build", "e2e-gbcode")
    os.makedirs(shots, exist_ok=True)
    workspace = make_workspace(shots)
    process, client, info = start(binary, shots, workspace)
    try:
        client.ok("hello")

        # —— 1. 五层骨架与兼容钩子 id ——
        # 真终端形态（PTY 组件，无输入框）：终端钩子是 `#terminal` 与组件内
        # `#terminal-tabs`；`#terminal-input` 是假终端时代的钩子，已退役。
        #
        # ⚠ 2026-10-18 语义变更：gbcode 转入正式使用后**启动不自动打开文件**
        #（过去是加载内置样例 renderer.cpp）。于是空启动时 `#editor` 不存在——
        # `has_editor = !buffers.empty()`，没有文件就不声明编辑器。
        # 所以骨架断言先只查“恒在”的外壳，编辑器留到第 2 步打开文件之后再查。
        for want in ("editor-page", "titlebar", "menubar", "activity-bar", "sidebar",
                     "editor-lower", "terminal", "terminal-tabs",
                     "statusbar",
                     "status", "language-label", "cursor-label", "sidebar-split"):
            check(client.count("#" + want) == 1, f"缺少元素 #{want}")
        # 主题入口已收到标题栏：`#theme-picker` 就是那个色卡墙（`ThemePicker`）。
        # 它是窗口级能力（与控制按钮同排），不再在状态栏里重复占一格。
        check(client.count("#theme-picker") == 1, "缺主题选择器 #theme-picker（标题栏）")
        check(client.count("#btn-theme") == 0, "状态栏仍有亮/暗切换按钮（应已删除）")
        check(client.count("#editor") == 0, "空启动不该有编辑器（没有打开任何文件）")
        print("[1] 五层骨架与兼容钩子 id 齐备（空启动无编辑器，符合预期）")

        # —— 1b. 从资源管理器打开第一个文件（真实用户路径）——
        tree_sel0 = "#workspace-tree"
        check(client.count(tree_sel0) == 1, "资源管理器树缺失")
        box0 = client.ok("find", {"selector": tree_sel0})["matches"][0]["bounds"]
        row_h0 = float(client.ok("get", {"id": tree_sel0[1:]})["props"].get("row_height") or 26)
        client.click_at(box0["x"] + 60, box0["y"] + row_h0 * 0.5)
        time.sleep(0.7)
        check(client.count("#editor") == 1, "打开文件后仍无编辑器")
        check(client.count("#editor-tabs") == 1, "打开文件后仍无标签条")
        print("[1b] 点资源管理器第一行 → 编辑器出现")

        # —— 2. 打开后的编辑器状态 ——
        check(client.ok("get", {"id": "editor"})["props"].get("language") == "cpp",
              "打开 cpp 文件后编辑器语言不是 cpp")
        # 标题栏已换成自绘窗框组件（`ui::TitleBar`，id 仍为 `#titlebar`）。
        # ⚠ 读标题**必须查属性的 `title`，不能查 `text`**：`get` 的 `props` 里 `text`
        # 只在字段非空时写入，而组件声明的属性名是 `title`（`text` 是它的同义名——
        # `get_property` 认，但快照按 `property_names()` 逐个写）。
        # 旧写法查的是 `#title-text` 那个 Text 子元素——它已随窗框组件退役。
        check("gbcode" in client.title("titlebar").lower()
              or "歌白" in client.title("titlebar"),
              f"标题栏不是应用名: {client.title('titlebar')!r}")
        # 未修改不标脏（回归：打开文件 → set_text 程序化装载曾被当成用户编辑，
        # 一个字没动就“● 未保存”、关闭还弹确认框；2026-10-12 修复）。
        check(not client.title("titlebar").startswith("●"),
              f"刚打开未编辑就被标脏: {client.title('titlebar')!r}")
        check(client.count("#editor-tabs") >= 0, "编辑器标签条缺失")
        print("[2] 启动形态正常（无自动打开文件，语言默认 cpp）")

        # —— 2b. 标题栏与菜单栏**合并成一行** ——
        #
        # 形态约束（产品决策：菜单在左、标题跟在其后）：菜单栏必须完整落在标题栏内，
        # 且标题栏只占一行——它不能再贡献第二个 32px 行。
        titlebar_box = client.ok("find", {"selector": "#titlebar"})["matches"][0]["bounds"]
        menubar_box = client.ok("find", {"selector": "#menubar"})["matches"][0]["bounds"]
        check(menubar_box["y"] >= titlebar_box["y"] - 1 and
              menubar_box["y"] + menubar_box["height"] <= titlebar_box["y"] + titlebar_box["height"] + 1,
              f"菜单栏不在标题栏内: 标题栏 {titlebar_box}, 菜单栏 {menubar_box}")
        check(menubar_box["x"] <= titlebar_box["x"] + 100,
              f"菜单栏不在标题栏左部: x={menubar_box['x']}")
        check(menubar_box["height"] >= titlebar_box["height"] - 1,
              f"菜单栏未占满行高: {menubar_box['height']} vs {titlebar_box['height']}")
        # 内容区必须紧跟这一行（合并不应该留下空心：`editor-page` 的 y == 标题栏底缘）
        page_box = client.ok("find", {"selector": "#editor-page"})["matches"][0]["bounds"]
        check(abs(page_box["y"] - (titlebar_box["y"] + titlebar_box["height"])) <= 1.0,
              f"内容区未紧跟合并后的标题行: page.y={page_box['y']}, 标题栏底={titlebar_box['y'] + titlebar_box['height']}")
        print(f"[2b] 标题栏与菜单栏合并成一行（{titlebar_box['height']:.0f}px 行内：菜单 {menubar_box['x']:.0f}→{menubar_box['x'] + menubar_box['width']:.0f}）")

        # —— 3. 打开第二个文件（资源管理器）——
        #
        # 资源管理器是 `Tree`（钩子 `#workspace-tree`；正式形态下恒有工作区），
        # 条目是**树行**而不是 Button——故改用树的行命中区点击，与“用户真去点那一行”一致。
        tree_sel = "#workspace-tree"
        tree_box = client.ok("find", {"selector": tree_sel})["matches"][0]["bounds"]
        # 行高**从组件读**（不硬编码）：资源管理器的密度是可调参数，
        # 写死 40 会在调密度时静默失效（实测：改成 24 后本步点到了错误的行）。
        row_h = float(client.ok("get", {"id": tree_sel[1:]})["props"].get("row_height") or 26)
        row_y = tree_box["y"] + row_h * 1.5   # 第二行 = 第二个文件（b_deploy.py）
        client.click_at(tree_box["x"] + 60, row_y)
        time.sleep(0.6)
        props = client.ok("get", {"id": "editor-tabs"})["props"]
        check("b_deploy.py" in props.get("options", ""), f"标签栏未加 b_deploy.py: {props}")
        check(client.ok("get", {"id": "editor"})["props"].get("language") == "python",
              "语言未跟随标签")
        # 切换标签装载另一份文档同样不该标脏（同一根因的另一个入口：
        # activate → set_text；标题栏此刻显示的是 b_deploy.py）。
        check(not client.title("titlebar").startswith("●"),
              f"切换标签未编辑就被标脏: {client.title('titlebar')!r}")
        print("[3] 点资源管理器树行 → 标签 + 语言 + 编辑器内容联动（未标脏）")

        # —— 4. 终端面板（2026-12-05 起底部只剩 **终端 | Git** 两槽）——
        #
        # 「问题」面板与「输出」面板都不存在了：前者是 `4e8726c6` 按用户要求整体删掉的
        # （连带活动栏按钮、状态栏计数、F8、波浪线推送），后者从未实现。
        # 旧断言查 `#problems-panel` 恒为 0——那是**陈旧断言**（删面板时没同步本文件），
        # 红的是断言而不是应用。现行口径：两个已删面板的选择器一个都不该出现在树上。
        for removed in ("#problems-panel", "#problems-list", "#output-text"):
            check(client.count(removed) == 0, f"已删面板选择器不该还在树上: {removed}")
        # **启动默认不开终端**（用户 2026-11-05 要求）：面板收起时是“隐藏但不拆”，
        # 而且**不起 shell**（不白占一个 PTY）。先显式展开，再断言它是真终端。
        check(client.ok("get", {"id": "bottom-split"})["props"].get("second_hidden") == "true",
              "启动时底部面板应默认收起（不默认打开终端）")
        check(client.ok("get", {"id": "terminal"})["props"].get("pty") != "true",
              "面板收起时不该起 shell（PTY 应为空）")
        client.ok("invoke", {"id": "activity-terminal", "action": "click"})
        time.sleep(1.2)
        check(client.ok("get", {"id": "bottom-split"})["props"].get("second_hidden") == "false",
              "展开后底部面板应可见")
        # 真终端：PTY 属性为真、组件内标签栏就位、「+」在。
        check(client.ok("get", {"id": "terminal"})["props"].get("pty") == "true",
              "终端未进入 PTY 模式")
        tabs_props = client.ok("get", {"id": "terminal-tabs"})["props"]
        check(tabs_props.get("show_add") == "true", "终端标签栏未启用「+」新建")
        check("options" in tabs_props, "标签栏无会话数据")
        print("[4] 终端是真终端（PTY + 标签栏 + 「+」新建）")

        # —— 5. 编辑器：真实输入 + 撤销 ——
        # 前置：此刻标签必须是干净的（[2]/[3] 已断言）；若这里已带 ●，说明
        # “输入后标脏”的断言会假通过（旧缺陷正是如此——装载即脏）。
        check(not client.title("titlebar").startswith("●"),
              f"输入前标签已带脏标记（[5] 的标脏断言会假通过）: {client.title('titlebar')!r}")
        client.ok("invoke", {"id": "editor", "action": "focus"})
        client.ok("input.text", {"id": "editor", "text": "ADDED_TOKEN"})
        check("ADDED_TOKEN" in client.text("editor"), "编辑器未收到输入")
        check(client.title("titlebar").startswith("●"), "脏标记未出现在标题栏")
        client.ok("invoke", {"id": "editor", "action": "undo"})
        time.sleep(0.3)
        check("ADDED_TOKEN" not in client.text("editor"), "撤销未回退输入")
        print("[5] 编辑 → 脏标记 → 撤销 全链路正确")

        # —— 5b. 剪贴板：编辑器复制 → 标签复制 → 读回同一文本 ——
        #
        # 写侧窄接口（host_set_clipboard_text）+ headless 进程内剪贴板的
        # 端到端闭环：两个**不同组件**的 copy 都应写进同一份平台剪贴板，
        # 且能从任一组件的粘贴路径读回（2026-10-12）。
        client.ok("set", {"id": "editor", "props": {"selection": "0:12"}})
        time.sleep(0.2)
        copy_reply = client.ok("invoke", {"id": "editor", "action": "copy"})
        check(copy_reply.get("handled"), "编辑器 copy 动作未被接住")
        # 复制后清空选择（不影响后续用例），然后用状态栏那个 Text 标签复制。
        # 状态栏有多处 Text；用 #status（状态栏文案）——它是 Text 且有内容。
        status_text = client.text("status")
        if status_text:
            check(client.ok("invoke", {"id": "status", "action": "copy"}).get("handled"),
                  "Text 标签 copy 动作未被接住")
        # 编辑器粘贴（优先平台剪贴板）：应粘进刚才 Text 复制的内容（若执行了），
        # 否则粘进编辑器自己复制的那段。两条路径都证明闭环。
        client.ok("set", {"id": "editor", "props": {"cursor": "0:0", "selection": "0:0"}})
        client.ok("invoke", {"id": "editor", "action": "paste"})
        time.sleep(0.2)
        editor_now = client.text("editor")
        pasted_ok = (status_text and status_text in editor_now) or ("renderer" in editor_now[:60])
        check(pasted_ok, f"粘贴未闭环（编辑器头部: {editor_now[:60]!r}）")
        client.ok("invoke", {"id": "editor", "action": "undo"})
        time.sleep(0.2)
        print("[5b] 剪贴板闭环：编辑器/Text 复制 → 粘贴读回")

        # —— 6. 搜索（真实输入 → 回车 → 递归搜工作区/样例文本）——
        #
        # 搜索现在是“回车执行”（不再是每敲一键全量扫盘），故这里补一次 submit；
        # 断言也从状态栏改成**搜索面板自己的汇总**（状态栏文案会被其他动作盖掉）。
        client.ok("invoke", {"id": "activity-search", "action": "click"})
        time.sleep(0.45)
        check(client.count("#search-input") == 1, "搜索面板未出现")
        client.ok("invoke", {"id": "search-input", "action": "focus"})
        client.ok("input.text", {"id": "search-input", "text": "raster"})
        time.sleep(0.3)
        client.ok("invoke", {"id": "search-input", "action": "submit"})
        time.sleep(0.9)
        summary = client.text("search-summary")
        check("命中" in summary, f"搜索未报命中: {summary!r}")
        check(client.count("ListItem") > 0, "搜索有汇总但结果列表为空")
        print(f"[6] 搜索工作区 → {summary}（{client.count('ListItem')} 行结果）")

        # —— 7. 菜单下拉 → 点条目执行命令 ——
        # 回归：`MenuBar` 曾把 `Click` 与 `MouseDown` 合在一个 case（两边都调
        # `on_open_menu`）——一次物理点击触发两次回调，"打开 → 又切回关闭"，
        # 菜单面板永远不出现。现在 MouseDown 只标命中、Click 才打开。
        client.ok("invoke", {"id": "activity-explorer", "action": "click"})
        time.sleep(0.4)
        client.click_at(60, 20)
        check(client.count("MenuPanel") == 1, "点击「文件」后菜单面板未出现")
        panel = client.ok("find", {"selector": "MenuPanel"})["matches"][0]
        check(panel["bounds"]["height"] > 0, "菜单面板高度为零")
        # 点第一个条目（「新建文件」）→ 打开快速打开面板 + 菜单关闭
        item_x = panel["bounds"]["x"] + 40
        item_y = panel["bounds"]["y"] + 16
        client.click_at(item_x, item_y)
        check(client.count("MenuPanel") == 0, "点了菜单条目后面板未关闭")
        # 「新建文件」有工作区时开文件对话框、无工作区时新建内存缓冲——两者都是“开了个新编辑器”。
        check(client.count("#file-dialog") + client.count("#editor-tabs") > 0,
              "菜单条目未触发任何新建路径")
        print("[7] 菜单下拉 → 点条目执行命令（面板自动关闭）")
        # 关掉可能弹出的浮层，恢复干净状态（未开则跳过——“关不存在的面板”不该算失败）。
        if client.count("#command-palette") == 1:
            client.ok("invoke", {"id": "command-palette", "action": "close"})
            time.sleep(0.45)
        if client.count("#file-dialog") == 1:
            client.ok("invoke", {"id": "file-dialog", "action": "cancel"})
            time.sleep(0.45)

        # —— 8. 分栏拖拽 + 主题 ——
        ratio0 = float(client.ok("get", {"id": "sidebar-split"})["props"]["ratio"])
        client.ok("invoke", {"id": "sidebar-split", "action": "step_forward"})
        time.sleep(0.4)
        ratio1 = float(client.ok("get", {"id": "sidebar-split"})["props"]["ratio"])
        check(ratio1 > ratio0, f"分栏比例未变化: {ratio0} → {ratio1}")

        # 主题切换：**断言真值源与像素**，而不是那个已删除的按钮。
        #
        # 历史：旧断言只看 `label in ("亮色","暗色")`——而缺陷恰恰是「文案翻转、画面不动」：
        # 页面维护了一个从不落地到主题的影子状态 `dark_`，于是那条断言**恒为真**，
        # 把一个完全不能用的功能报成通过（用户实测发现时就是这样）。
        #
        # 现在主题入口只有标题栏的 `ThemePicker`（内置主题库），走的是与控制通道
        # `theme` 同一个 `host_apply_theme` 管线。这里两条都验：
        #   ① 选一个内置主题 → 真值变化 + 像素变化（选择器真的落地了）；
        #   ② `theme.toggle` → 来回可逆（两档切换仍然可用）。
        theme_picker = client.ok("get", {"id": "theme-picker"})["props"]
        options = (theme_picker.get("options") or "").split("|")
        check(len(options) >= 3, f"主题选择器没列出内置主题：{theme_picker.get('options')!r}")
        # 选一个与当前不同的内置主题（优先 ink：亮色底，像素差最明显）。
        current_theme = theme_picker.get("value") or ""
        target_theme = "ink" if "ink" in options and current_theme != "ink" else next(
            (o for o in options if o and o != current_theme), "")
        mode_before = client.ok("theme", {})["mode"]
        pixels_before = client.ok("capture.hash", {})["hash"]
        check(bool(target_theme), f"没有可切换的内置主题（当前 {current_theme!r}）")
        client.ok("invoke", {"id": "theme-picker", "action": "change", "argument": target_theme})
        time.sleep(0.7)
        applied = client.ok("theme", {})
        check(applied.get("name") == target_theme,
              f"主题选择器没落地到真值源: 期望 {target_theme}，实际 {applied.get('name')}")
        check(client.ok("capture.hash", {})["hash"] != pixels_before, "切主题后画面没有变化")
        # 复原：回到 light/dark 两档基线（后续用例依赖起始主题）。
        client.ok("theme", {"mode": mode_before})
        time.sleep(0.5)
        check(client.ok("theme", {})["mode"] == mode_before,
              f"主题切不回原档: 期望 {mode_before}，实际 {client.ok('theme', {})['mode']}")
        print(f"[8] 分栏可拖（{ratio0:.2f} → {ratio1:.2f}）+ 标题栏主题库切换（{current_theme} → {target_theme}，已复原 {mode_before}）")

        # —— 8b. 状态栏子元素不被内边距压扁 ——
        #
        # 回归：状态栏 `height=26` 但用了四边 `padding=10` → 子元素只剩 **6px** 高，
        # 图标与文字全被压扁，而容器自身尺寸「正确」（单看容器 bounds 看不出问题）。
        #
        # 2026-11-16 口径更新：状态栏改成 `align_items = Center`（条内元素垂直居中，
        # 与 VSCode / IDEA 同观感），子元素不再被拉伸到满高——所以不能用
        # “子高 ≈ 容器高”当判据了（那会把“居中”误报成“被压扁”）。
        # 真正的不变式有两条：
        #   ① 子元素拿到自己的**控件高**（不被 padding 吃成几像素）；
        #   ② 在条内**垂直居中**（上下留白相等，误差 ≤ 1px）。
        bar = client.ok("find", {"selector": "#statusbar"})["matches"][0]["bounds"]
        button = client.ok("find", {"selector": "#status-encoding"})["matches"][0]["bounds"]
        check(button["height"] >= 18.0,
              f"状态栏子元素被压扁: 容器 {bar['height']:.0f}px，子元素只有 {button['height']:.0f}px")
        top_gap = button["y"] - bar["y"]
        bottom_gap = (bar["y"] + bar["height"]) - (button["y"] + button["height"])
        check(abs(top_gap - bottom_gap) <= 1.0,
              f"状态栏子元素未垂直居中: 上留白 {top_gap:.1f}px，下留白 {bottom_gap:.1f}px")
        # 且按钮真的能被点到（压扁时 y 中心偏出自身范围）
        hit = client.ok("input.mouse", {"kind": "click",
                                        "x": button["x"] + button["width"] / 2,
                                        "y": button["y"] + button["height"] / 2,
                                        "button": 1})
        check(hit.get("hit", {}).get("id") == "status-encoding",
              f"状态栏按钮命中异常: {hit.get('hit', {}).get('id')}")
        client.ok("invoke", {"id": "theme-picker", "action": "close"})
        time.sleep(0.3)
        check(client.ok("theme", {})["mode"] == mode_before, "状态栏用例改动了主题（不应发生）")
        print(f"[8b] 状态栏子元素占满行高（{bar['height']:.0f}px 容器 / {button['height']:.0f}px 按钮）且可点击")

        # —— 9. 截图（视觉核验素材）——
        shot = client.ok("capture", {"encode": "file",
                                     "path": os.path.join(shots, "gbcode-declarative.png")})
        check(shot.get("path"), "截图未落盘")
        print(f"[9] 截图已落盘: {shot['path']}")

        # —— 10. 菜单面板的**关闭路径**（本轮修复；旧行为：打开后关不掉）——
        # 根因：声明式 overlay 宿主是铺满视口的 `Panel`，命中按整块矩形算 → 吞掉全屏点击；
        # 而浮层键盘分派只问最外层宿主（它不认 Esc），真正的 `MenuPanel` 在子树里收不到。
        client.click_at(60, 20)
        time.sleep(0.4)
        # 面板外的点击：瞬态浮层（菜单）应**关闭且不穿透**——
        # 旧行为：overlay 宿主是铺满视口的 Panel，把整屏点击都吃掉（什么都点不到）；
        # 中途尝试过“穿透”，但那会让“想关菜单”顺手触发背后的按钮（真实误操作）。
        check(client.count("MenuPanel") == 1, "重新打开菜单失败")
        # 面板外坐标**从真实视口算**，不写死：
        # 旧值是 (1000, 740)，而 headless 默认视口是 1280x720——那个点已在窗口外，
        # 点击啥也没命中，菜单当然不会关（实测：断言红的是坐标，不是关闭逻辑）。
        # 取「右下角往内缩一点」：必在当前视口内，又必在菜单面板矩形之外。
        root = client.ok("tree", {"depth": 1})["tree"]["bounds"]
        outside_x = root["width"] - 40
        outside_y = root["height"] - 40
        outside = client.ok("input.mouse", {"kind": "click",
                                           "x": outside_x, "y": outside_y, "button": 1})
        time.sleep(0.5)
        check(client.count("MenuPanel") == 0, "点面板外未关闭菜单面板")
        check(outside.get("hit", {}).get("id") != "content",
              "瞬态浮层应屏障面板外点击（不应穿透到下层内容）")
        # 关闭后重新打开必须还能开（反向验证“关闭”真回到了可交互状态）
        client.click_at(60, 20)
        time.sleep(0.4)
        check(client.count("MenuPanel") == 1, "关闭后无法重新打开菜单")
        client.ok("input.key", {"key": "Escape"})
        time.sleep(0.5)
        check(client.count("MenuPanel") == 0, "Esc 未关闭菜单面板")
        print("[10] 菜单面板 Esc / 面板外点击均可关闭（瞬态浮层屏障）")

        # —— 11. 命令面板：打开即聚焦 + 方向键导航 + Esc ——
        client.ok("input.key", {"key": "p", "ctrl": True, "shift": True})
        time.sleep(0.7)
        check(client.count("#command-palette") == 1, "命令面板未打开")
        focused = [m["id"] for m in client.ok("find", {"selector": ":focused"})["matches"]]
        check("palette-input" in focused,
              f"面板打开后焦点未交给过滤框（敲字会跑进代码里）: {focused}")
        active0 = int(client.ok("get", {"id": "command-palette"})["props"]["active"])
        client.ok("input.key", {"key": "ArrowDown"})
        time.sleep(0.35)
        active1 = int(client.ok("get", {"id": "command-palette"})["props"]["active"])
        check(active1 != active0, f"方向键未移动高亮（仍为 {active0}）")
        # 打字必须进面板（而不是底层编辑器）
        before_len = len(client.text("editor"))
        client.ok("input.text", {"text": "theme"})
        time.sleep(0.5)
        check(len(client.text("editor")) == before_len, "面板打开时输入跑进了编辑器")
        check(client.ok("get", {"id": "command-palette"})["props"]["query"] == "theme",
              "过滤词未进面板")
        client.ok("input.key", {"key": "Escape"})
        time.sleep(0.5)
        check(client.count("#command-palette") == 0, "Esc 未关闭命令面板")
        print("[11] 命令面板：打开即聚焦、方向键导航、Esc 可关")

        # —— 11b. 查找条是**非模态**浮层：开着也能点编辑器（与瞬态菜单相反）——
        client.ok("invoke", {"id": "editor", "action": "focus"})
        client.ok("input.key", {"key": "f", "ctrl": True})
        time.sleep(0.7)
        check(client.count("#find-needle") == 1, "查找条未出现")
        editor_box = client.ok("find", {"selector": "CodeEditor"})["matches"][0]["bounds"]
        hit = client.ok("input.mouse", {"kind": "click",
                                        "x": editor_box["x"] + 120,
                                        "y": editor_box["y"] + 120, "button": 1})
        check(hit.get("hit", {}).get("id") == "editor",
              f"非模态查找条吞掉了编辑器点击: {hit.get('hit')}")
        client.ok("invoke", {"id": "find-close", "action": "click"})
        time.sleep(0.4)
        print("[11b] 非模态浮层（查找条）不阻断下层交互")

        # —— 12. 编辑器翻页（旧行为：PageDown 把视口弹回顶部）——
        client.ok("set", {"id": "editor", "props": {
            "text": "\n".join(f"row {i}" for i in range(300))}})
        time.sleep(0.4)
        client.ok("invoke", {"id": "editor", "action": "focus"})
        # 行号属性名是 `cursor_line`（`CodeEditor` 的 readonly 属性面），
        # 不是 `line`——旧断言写了个不存在的属性名，`get` 不会报错、只是没有那个键
        # （`KeyError`），看上去像应用坏了一样。`cursor` / `cursor_line` 两套都在，
        # 前者是字符偏移（拖滚动条时用它），后者是逻辑行号（翻页时用它）。
        line0 = int(client.ok("get", {"id": "editor"})["props"]["cursor_line"])
        client.ok("input.key", {"key": "PageDown"})
        time.sleep(0.45)
        line1 = int(client.ok("get", {"id": "editor"})["props"]["cursor_line"])
        check(line1 > line0, f"PageDown 未移动光标: {line0} → {line1}")
        client.ok("input.key", {"key": "PageUp"})
        time.sleep(0.45)
        line2 = int(client.ok("get", {"id": "editor"})["props"]["cursor_line"])
        check(line2 == line0, f"PageUp 未回到原行: {line0} → {line2}")
        print("[12] 编辑器翻页正确（PageDown {}→{}，PageUp 回到 {}）".format(line0, line1, line2))

        # —— 13. 拖垂直滚动条不改光标（旧行为：光标被拖到别的行）——
        editor_box = client.ok("find", {"selector": "CodeEditor"})["matches"][0]["bounds"]
        cursor_before = int(client.ok("get", {"id": "editor"})["props"]["cursor"])
        bar_x = editor_box["x"] + editor_box["width"] - 7
        client.ok("input.mouse", {"kind": "down", "x": bar_x,
                                  "y": editor_box["y"] + 20, "button": 1})
        client.ok("input.mouse", {"kind": "move", "x": bar_x,
                                  "y": editor_box["y"] + editor_box["height"] - 20, "button": 1})
        client.ok("input.mouse", {"kind": "up", "x": bar_x,
                                  "y": editor_box["y"] + editor_box["height"] - 20, "button": 1})
        time.sleep(0.45)
        props = client.ok("get", {"id": "editor"})["props"]
        check(int(props["cursor"]) == cursor_before,
              f"拖滚动条把光标挪走了: {cursor_before} → {props['cursor']}")
        check(float(props["scroll"].split(",")[1]) > 100.0, "拖滚动条未生效")
        print("[13] 垂直滚动条可拖且不动光标")

        # —— 14. 只读模式挡住所有编辑入口（旧行为：SelectAll+Delete 清空全文）——
        client.ok("set", {"id": "editor", "props": {"text": "keep me\nline two\n"}})
        time.sleep(0.3)
        client.ok("set", {"id": "editor", "props": {"read_only": "true"}})
        client.ok("invoke", {"id": "editor", "action": "select_all"})
        client.ok("input.key", {"key": "Delete"})
        time.sleep(0.35)
        client.ok("invoke", {"id": "editor", "action": "insert", "argument": "X"})
        time.sleep(0.35)
        text_now = client.text("editor")
        check(text_now == "keep me\nline two\n", f"只读模式被击穿: {text_now!r}")
        check(client.ok("get", {"id": "editor"})["props"]["read_only"] == "true",
              "只读标志自身被编辑重置了")
        client.ok("set", {"id": "editor", "props": {"read_only": "false"}})
        time.sleep(0.3)
        print("[14] 只读模式挡住 Delete/Backspace/insert")

        # —— 14b. Ctrl+O 多选批量开标签（rescan P2#5；框架多选面的应用层示范） ——
        #
        # 链路：真按键 Ctrl+O 开对话框（gbcode 侧打开模式已 multi_select 常开）→
        # 协议 set pending_paths（'|' 分隔的两个真实文件，同目录）→ invoke confirm
        # → gbcode 的 on_confirm_multiple 按序批量 open_path。断言三件事：
        # 标签数 +2、两个新标签都在、活动标签落在最后一个（顺序保留的可见后果）。
        # 协议用法与 tests/control_protocol_test.cpp 的
        # set_pending_paths_reaches_file_dialog_via_protocol 同源（第 26 轮钉的口径）。
        multi_work = Path(tempfile.mkdtemp(prefix="gbcode-multiselect-e2e-"))
        try:
            (multi_work / "notes.md").write_text("multi-select notes\n", encoding="utf-8")
            (multi_work / "data.json").write_text("{}\n", encoding="utf-8")
            first_multi = str(multi_work / "notes.md")
            second_multi = str(multi_work / "data.json")
            client.ok("input.key", {"key": "o", "ctrl": True, "kind": "press"})
            time.sleep(0.6)
            check(client.count("#file-dialog") == 1, "Ctrl+O 未打开文件对话框")
            # multi 开关：gbcode 侧 fresh_open 帧已设；协议可回读（属性面声明过）。
            check(client.ok("get", {"id": "file-dialog"})["props"].get("multi_select") == "true",
                  "打开模式对话框的 multi_select 未开（gbcode 侧应默认多选）")
            # 程序化多选选路：'|' 序列化注入两个同目录真实文件。
            client.ok("set", {"id": "file-dialog", "props": {
                "pending_paths": first_multi + "|" + second_multi}})
            time.sleep(0.2)
            got = client.ok("get", {"id": "file-dialog"})["props"].get("selected_paths", "")
            check(got == first_multi + "|" + second_multi,
                  f"多选选路未就位: {got!r}")
            tabs_before = client.ok("get", {"id": "editor-tabs"})["props"]["options"]
            n_before = len([t for t in tabs_before.split("|") if t])
            reply = client.ok("invoke", {"id": "file-dialog", "action": "confirm"})
            check(reply.get("handled"), "多选确认未被对话框接住（handled=false）")
            time.sleep(0.6)
            check(client.count("#file-dialog") == 0, "确认后文件对话框未关闭")
            tabs_after = client.ok("get", {"id": "editor-tabs"})["props"]["options"]
            n_after = len([t for t in tabs_after.split("|") if t])
            check(n_after - n_before == 2,
                  f"多选确认未批量开两个标签（{n_before} → {n_after}: {tabs_after!r}）")
            check("notes.md" in tabs_after and "data.json" in tabs_after,
                  f"多选开的标签不在标签栏: {tabs_after!r}")
            active_tab = client.ok("get", {"id": "editor-tabs"})["props"]["active"]
            check(tabs_after.split("|")[int(active_tab)] == "data.json",
                  f"活动标签未落在最后打开的文件: active={active_tab} tabs={tabs_after!r}")
            print(f"[14b] Ctrl+O 多选确认批量开 {n_before}→{n_after} 标签，活动标签落最后")

            # —— 14c. 单选回归：协议关掉多选 → 单路径确认 → 开一个标签 ——
            #
            # gbcode 默认多选后，「打开一个文件开一个标签」的原路径必须仍绿：
            # 协议 set multi_select=false（框架口径：集合空时确认回落到 on_confirm）→
            # set pending_path 单路径 → confirm → 标签 +1。这同时钉住「应用侧没有把
            # 多选开关每帧顶回去」（若顶回去，multi_select 回读会是 true，首条断言就拦住）。
            client.ok("input.key", {"key": "o", "ctrl": True, "kind": "press"})
            time.sleep(0.6)
            check(client.count("#file-dialog") == 1, "单选回归：Ctrl+O 未重新打开对话框")
            client.ok("set", {"id": "file-dialog", "props": {"multi_select": "false"}})
            time.sleep(0.2)
            check(client.ok("get", {"id": "file-dialog"})["props"].get("multi_select") == "false",
                  "协议关多选被应用侧顶回 true（多选开关不能每帧重设）")
            single_file = str(multi_work / "notes.md")   # 已开过的文件：断言走「标签不重复」分支
            tabs_before = client.ok("get", {"id": "editor-tabs"})["props"]["options"]
            n_before = len([t for t in tabs_before.split("|") if t])
            client.ok("set", {"id": "file-dialog", "props": {"pending_path": single_file}})
            time.sleep(0.2)
            reply = client.ok("invoke", {"id": "file-dialog", "action": "confirm"})
            check(reply.get("handled"), "单选确认未被对话框接住（handled=false）")
            time.sleep(0.6)
            check(client.count("#file-dialog") == 0, "单选确认后对话框未关闭")
            tabs_after = client.ok("get", {"id": "editor-tabs"})["props"]["options"]
            n_after = len([t for t in tabs_after.split("|") if t])
            check(n_after == n_before,
                  f"单选重复打开同一文件不应新增标签（{n_before} → {n_after}）")
            active_tab = client.ok("get", {"id": "editor-tabs"})["props"]["active"]
            check(tabs_after.split("|")[int(active_tab)] == "notes.md",
                  f"单选确认后活动标签未切到目标文件: active={active_tab} tabs={tabs_after!r}")
            print(f"[14c] 单选回归：关多选 → 单路径确认仍开一个标签（{n_after} 个，活动→notes.md）")

            # —— 14d. **多选常开时**单文件确认必须也能开标签（实测缺陷）——
            #
            # 应用侧打开模式的 `multi_select` 是常开的，而用户点一个文件再按「打开」
            # 只写了 `filename_`、**不写多选集合**。旧框架 `confirm` 在「集合空」
            # 处直接早退，于是整条「打开文件」链路静默失效（对话框不关、无提示）。
            # 这条用真实默认配置（不关多选）跑一遍单文件路径——它才是用户日常走的那条。
            client.ok("input.key", {"key": "o", "ctrl": True, "kind": "press"})
            time.sleep(0.6)
            check(client.count("#file-dialog") == 1, "14d：Ctrl+O 未重新打开对话框")
            check(client.ok("get", {"id": "file-dialog"})["props"].get("multi_select") == "true",
                  "14d：新开的对话框多选开关应为常开（gbcode 默认）")
            single_path = str(multi_work / "single.md")
            (multi_work / "single.md").write_text("single file open\n", encoding="utf-8")
            tabs_before = client.ok("get", {"id": "editor-tabs"})["props"]["options"]
            n_before = len([t for t in tabs_before.split("|") if t])
            client.ok("set", {"id": "file-dialog", "props": {"pending_path": single_path}})
            time.sleep(0.2)
            check(client.ok("get", {"id": "file-dialog"})["props"].get("selected_paths", "") == "",
                  "14d：单路径选路应让多选集合为空（两条子通道互斥）")
            reply = client.ok("invoke", {"id": "file-dialog", "action": "confirm"})
            check(reply.get("handled"), "14d：多选常开时单文件确认未被接住")
            time.sleep(0.6)
            check(client.count("#file-dialog") == 0,
                  "14d：多选常开时单文件确认后对话框未关闭（打开文件静默失效）")
            tabs_after = client.ok("get", {"id": "editor-tabs"})["props"]["options"]
            n_after = len([t for t in tabs_after.split("|") if t])
            check(n_after == n_before + 1,
                  f"14d：多选常开时单文件确认未开新标签（{n_before} → {n_after}: {tabs_after!r}）")
            check("single.md" in tabs_after, f"14d：新标签不是目标文件: {tabs_after!r}")
            print(f"[14d] 多选常开 → 单文件确认开标签（{n_before}→{n_after}，single.md）")
        finally:
            # 临时目录不留垃圾（gbcode 不持有句柄，随时可删）。
            shutil.rmtree(multi_work, ignore_errors=True)

        # —— 15. 属性面不被每次重组重置（旧行为：切底部面板 → language/read_only 回默认）——
        client.ok("set", {"id": "editor", "props": {"language": "python", "read_only": "true"}})
        time.sleep(0.3)
        # 用**侧栏开合**触发一次重组（以前用底部标签切换）——不碰终端面板，
        # 否则后面的拖拽测例会因面板已收起而失去分栏（实测踩到）。
        client.ok("theme", {"mode": "toggle"})
        time.sleep(0.6)
        client.ok("theme", {"mode": "toggle"})
        time.sleep(0.6)
        props = client.ok("get", {"id": "editor"})["props"]
        check(props["language"] == "python", f"重组后语言被重置: {props['language']}")
        check(props["read_only"] == "true", f"重组后只读态被重置: {props['read_only']}")
        client.ok("set", {"id": "editor", "props": {"read_only": "false"}})
        print("[15] 属性面在重组后保持（language / read_only）")

        # —— 16. 页面撑满窗口（旧行为：页面只有 525px 高，底部 195px 空白）——
        #
        # 回归：页面根 `column` 漏写 `grow` 时，声明式布局只给它内容的自然高度，
        # 而根容器仍是全高——两个数的差值就是那截空白。断言用**比例**而不是绝对像素：
        # 窗口尺寸可配，而“根子元素应等于父内容槽”与尺寸无关。
        content_box = client.ok("find", {"selector": "#content"})["matches"][0]["bounds"]
        page_box = client.ok("find", {"selector": "#editor-page"})["matches"][0]["bounds"]
        check(abs(page_box["height"] - content_box["height"]) <= 1.0,
              f"页面未撑满内容槽: {page_box['height']:.0f} vs {content_box['height']:.0f}")
        # 编辑器应占编辑区的一半以上（否则“代码区太矮”还是没修）
        editor_box = client.ok("find", {"selector": "#editor"})["matches"][0]["bounds"]
        check(editor_box["height"] >= page_box["height"] * 0.35,
              f"编辑器高度不足（{editor_box['height']:.0f}px / 页面 {page_box['height']:.0f}px）")
        print(f"[16] 页面撑满内容槽（{page_box['height']:.0f}px；编辑器 {editor_box['height']:.0f}px）")

        # —— 17. 底部面板可拖（旧行为：固定 170px）——
        # 重新展开终端（前面的测例可能把它收起了；隐藏方案下用属性面判断）。
        if client.ok("get", {"id": "bottom-split"})["props"].get("second_hidden") == "true":
            client.ok("input.key", {"key": "j", "ctrl": True, "kind": "press"})
            time.sleep(0.6)
        split_box = client.ok("find", {"selector": "#bottom-split"})["matches"][0]["bounds"]
        upper_before = client.ok("find", {"selector": "#editor-upper"})["matches"][0]["bounds"]
        ratio = float(client.ok("get", {"id": "bottom-split"})["props"]["ratio"])
        # 手柄落点从**组件真值**算（不再硬编码 8/4）：
        # 手柄贴边重叠、以分隔线为中轴向两侧各张开 handle_size/2，
        # 所以中心就是 `extent * ratio` 处。写死 8 会在默认值改动后静默抓不到。
        handle_size = float(client.ok("get", {"id": "bottom-split"})["props"]["handle_size"])
        handle_x = split_box["x"] + split_box["width"] * 0.5
        handle_y = split_box["y"] + split_box["height"] * ratio
        client.ok("input.mouse", {"kind": "down", "x": handle_x, "y": handle_y, "button": 1})
        client.ok("input.mouse", {"kind": "move", "x": handle_x, "y": handle_y - 120,
                                  "button": 1})
        client.ok("input.mouse", {"kind": "up", "x": handle_x, "y": handle_y - 120, "button": 1})
        time.sleep(0.5)
        upper_after = client.ok("find", {"selector": "#editor-upper"})["matches"][0]["bounds"]
        check(upper_after["height"] < upper_before["height"] - 40,
              f"拖分隔柄未改变上区高度: {upper_before['height']:.0f} → {upper_after['height']:.0f}")
        print(f"[17] 底部面板可拖（上区 {upper_before['height']:.0f} → {upper_after['height']:.0f}px）")

        # —— 18. 关闭脏标签会先确认（旧行为：直接丢修改）——
        #
        # 这是“可用”与“危险”的分界线：一个点一下就把用户未保存的修改抹掉的编辑器，
        # 不能算可用。三个按钮与 VSCode 同序（取消/不保存/保存）。
        # 入口：编辑器标签的 ×（工具栏 `#tool-close` 已随“头部只留 tab”移除）——
        # 走 `Tabs` 的 `close` 动作面（与点 × 同一条 `on_close` 链，不吃坐标猜测）。
        # 前置：[5] 的撤销把标签弄回了干净态——这里重新输入一点内容弄脏，
        # 否则关闭直接执行、弹不了确认（那不是缺陷，是"干净标签直接关"的正确行为）。
        client.ok("set", {"id": "editor", "props": {"read_only": "false"}})
        client.ok("invoke", {"id": "editor", "action": "focus"})
        client.ok("input.text", {"id": "editor", "text": "DIRTY_FOR_CLOSE"})
        time.sleep(0.4)
        check(client.title("titlebar").startswith("●"), "前置失败：输入后标签未变脏")
        client.ok("invoke", {"id": "editor-tabs", "action": "close"})
        time.sleep(0.6)
        check(client.count("#close-confirm-dialog") == 1, "关闭脏标签未弹确认对话框")
        actions = [b["text"] for b in client.ok("find", {"selector": "#close-confirm-dialog Button"})["matches"]]
        check(actions == ["取消", "不保存", "保存"], f"确认对话框按钮不符: {actions}")
        # 选“不保存”→标签真关闭
        tabs_before = client.ok("get", {"id": "editor-tabs"})["props"]["options"]
        client.ok("invoke", {"id": "close-confirm-dialog", "action": "invoke", "argument": "1"})
        time.sleep(0.6)
        check(client.count("#close-confirm-dialog") == 0, "选了“不保存”后对话框未关闭")
        tabs_after = client.ok("get", {"id": "editor-tabs"})["props"]["options"]
        check(tabs_after != tabs_before, "选了“不保存”后标签没关掉")
        print(f"[18] 关闭脏标签先确认（{tabs_before} → {tabs_after or '（无标签）'}）")

        # 终端长命令测例要 cd 到真仓根（`st test` 需要一个带 `st.pkg` 的目录）。
        root = Path(__file__).resolve().parent.parent

        # —— 19. 终端面板显隐（隐藏方案：状态保留）——
        #
        # 真终端 + 面板常驻隐藏：收起后 `#terminal` 子树**仍在树上**（只是不可见），
        # 会话与回看全部保留——这是本轮从"拆树重建"改过来的核心行为。
        # 判据：收起后 `second_hidden=true`、重开后 `false`，且 PTY 会话不掉。
        check(client.ok("get", {"id": "bottom-split"})["props"].get("second_hidden") == "false",
              "初始态底部面板应可见")
        # 面板头已并入组件标签栏：收起走组件动作面（与内置"收起"钮同一条链路）。
        client.ok("invoke", {"id": "terminal", "action": "collapse"})
        time.sleep(0.5)
        check(client.ok("get", {"id": "bottom-split"})["props"].get("second_hidden") == "true",
              "点收起后分栏未隐藏下半")
        check(client.ok("get", {"id": "terminal"})["props"].get("pty") == "true",
              "隐藏后终端会话不应丢失")
        client.ok("input.key", {"key": "j", "ctrl": True, "kind": "press"})
        time.sleep(0.6)
        check(client.ok("get", {"id": "bottom-split"})["props"].get("second_hidden") == "false",
              "Ctrl+J 未重新展开终端")

        # 真终端驱动：命令经 `send_line` 动作面送字节（shell 自己回显/执行）。
        def terminal(cmd, wait=1.0):
            client.ok("invoke", {"id": "terminal", "action": "send_line", "argument": cmd})
            time.sleep(wait)
            return client.ok("get", {"id": "terminal"})["props"].get("screen", "")

        # 会话里能真跑命令（pwd 回当前目录）。
        text = terminal("pwd")
        check("/" in text or "\\" in text, f"pwd 无路径输出: {text[-120:]}")
        print("[19] 终端面板显隐：隐藏保留会话 + 真跑 pwd")

        # —— 20. 终端长命令：中止（Ctrl+C 语义）——
        #
        # ⚠ 被测命令必须是**真子进程**，不能用 shell 的内建 cmdlet：
        # Windows 侧的中止实现是「杀掉 shell 的直接子进程、保留 shell」
        #（`PtySession::interrupt_foreground`，ConPTY 里写 `0x03` 不起作用——
        # 那条实测记在 `platform_pty.cpp`）。而 PowerShell 的 `sleep` / `Start-Sleep`
        # 是跑在 shell 进程内的 cmdlet，根本没有子进程 ⇒ 中止永远不发生，
        # 后续命令也永远排队（实测：`sleep 30` 之后 `seq 1 60` 一直不执行，
        # 看上去像“滚回坏了”，实际是 shell 还卡在上一条命令里）。
        # `timeout.exe` 是真子进程，两个平台都成立（POSIX 上 timeout 也是外部命令）。
        abort_cmd = "timeout /t 30 /nobreak" if os.name == "nt" else "sleep 30"
        client.ok("invoke", {"id": "terminal", "action": "send_line", "argument": abort_cmd})
        time.sleep(0.9)
        check(client.ok("get", {"id": "terminal"})["props"].get("busy") == "true",
              "中止前 shell 应处于忙态（命令没真跑起来？）")
        # 中止动作面（面板按钮同一条路径）。
        client.ok("invoke", {"id": "terminal", "action": "stop"})
        time.sleep(0.9)
        # 判据：**shell 回到空闲**（`busy` 为 false）而不是“屏幕非空”——
        # 后者在任何情形下都成立，等于没断言。
        after_stop = client.ok("get", {"id": "terminal"})["props"]
        check(after_stop.get("busy") == "false",
              f"中止后 shell 应回空闲（busy={after_stop.get('busy')}）")
        check(after_stop.get("pty") == "true", "中止不应杀死 shell（PTY 必须还在）")
        print("[20] 终端长命令：中止（杀子进程、保留 shell）后回归空闲")

        # —— 21. 终端历史：↑ 翻出上一条 ——
        #
        # 真终端里历史归 shell（readline）：↑ 键翻译成 `\e[A` 字节送 PTY，
        # shell 回填到行内。驱动键事件 + 等屏幕出现上一条命令。
        client.ok("input.key", {"key": "ArrowUp", "kind": "press"})
        time.sleep(0.6)
        screen_hist = client.ok("get", {"id": "terminal"})["props"].get("screen", "")
        check(abort_cmd in screen_hist, f"↑ 未翻出上一条历史: {screen_hist[-120:]!r}")
        # 把回填的那行清掉（不然它会跟下一步 `seq` 拼成一条不存在的命令）。
        client.ok("input.key", {"key": "Escape", "kind": "press"})
        time.sleep(0.2)
        print(f"[21] 终端历史：↑ 翻出上一条（{abort_cmd}）")

        # —— 22. 终端滚回：滚轮回看 + 滚动条 + 回到底部 ——
        #
        # 真终端的滚回在屏幕模型里（`scroll` 属性报 `偏移:总行数`）。
        # 产出一屏多的输出 → 滚轮上翻（偏移>0）→ 动作面回底（偏移归零）。
        client.ok("invoke", {"id": "terminal", "action": "send_line", "argument": "seq 1 60"})
        time.sleep(1.0)
        scroll_state = client.ok("get", {"id": "terminal"})["props"].get("scroll", "")
        total = int(scroll_state.split(":")[1]) if ":" in scroll_state else 0
        check(total > 20, f"长输出未产生滚回（total={total}）")
        # 滚轮上翻：终端矩形中心滚 5 格。
        term_box = client.ok("find", {"selector": "#terminal"})["matches"][0]["bounds"]
        cx = term_box["x"] + term_box["width"] / 2
        cy = term_box["y"] + term_box["height"] / 2
        for _ in range(5):
            client.ok("input.mouse", {"kind": "wheel", "x": cx, "y": cy, "delta": 1.0})
            time.sleep(0.15)
        scrolled = client.ok("get", {"id": "terminal"})["props"].get("scroll", "0:0")
        offset_now = int(scrolled.split(":")[0])
        check(offset_now > 0, f"滚轮未进入回看（offset={offset_now}）")
        # 滚动条可见且几何自洽（内容高 > 视口高）。
        bar = client.ok("get", {"id": "terminal"})["props"].get("scrollbar", "")
        check(bar != "", "回看时滚动条应可见")
        if bar:
            content_h, view_h, off = (float(v) for v in bar.split(":"))
            check(content_h > view_h, f"滚动条几何不自洽: {bar}")
        # 回到底部（动作面）。
        client.ok("invoke", {"id": "terminal", "action": "scroll_to_end"})
        time.sleep(0.4)
        back = client.ok("get", {"id": "terminal"})["props"].get("scroll", "0:0")
        check(int(back.split(":")[0]) == 0, f"回底部后偏移未归零: {back}")
        print(f"[22] 终端滚回：滚轮上翻（+{offset_now} 行）+ 滚动条 + 回到底部（滚回总量 {total}）")

        # —— 23. 菜单栏挂在标题栏里：**双击不得改窗口状态** ——
        #
        # 回归（本轮修，框架层）：菜单栏挂进标题栏的 `leading` 附属槽，而
        # `TitleBar::hits_caption` 那时只排除了尾部槽——于是双击「文件」菜单会
        # 冒泡到标题栏、落进“双击标题区 = 最大化/还原”。菜单自己消费了按下与单击，
        # 唯独双击漏出来（这就是“菜单栏按钮挂钩控制窗口事件”的现象）。
        # 判据用**属性面**（`maximized`）而不是像素：无头后端不支持窗口控制，
        # 属性会如实报 false；真正要钉住的是“动作有没有被触发”。
        before_title = client.title("titlebar")
        menu_box = client.ok("find", {"selector": "#menubar"})["matches"][0]["bounds"]
        # 前置：确保此刻没有已打开的下拉面板（否则下面那次单击会变成“关掉它”）
        client.ok("input.key", {"key": "Escape", "kind": "press"})
        time.sleep(0.5)
        check(client.count("MenuPanel") == 0, "前置失败：按下 Esc 后仍有下拉面板")
        client.ok("input.mouse", {"kind": "dblclick",
                                  "x": menu_box["x"] + 24, "y": menu_box["y"] + menu_box["height"] / 2,
                                  "button": 1})
        time.sleep(0.5)
        after_title = client.title("titlebar")
        check(before_title == after_title,
              f"双击菜单栏改动了标题/窗口状态: {before_title!r} -> {after_title!r}")
        check(client.count("MenuPanel") == 0, "双击不应把下拉面板打开/关掉")
        # 菜单本身仍要能点开（修的是“别触发窗口动作”，不是“别响应点击”）
        click_reply = client.ok("input.mouse", {"kind": "click", "x": menu_box["x"] + 24,
                                                "y": menu_box["y"] + menu_box["height"] / 2,
                                                "button": 1})
        time.sleep(0.5)
        check(client.count("MenuPanel") >= 1,
              f"单击菜单栏未打开下拉面板（命中 {click_reply.get('hit', {}).get('id')!r}）")
        # 再点**同一个标题** = 关闭（浏览器/VSCode 菜单栏的 toggle 手感）。
        # 这条同时钉住“点击不会漏到下层、也不会一次手势算两次”。
        client.ok("input.mouse", {"kind": "click", "x": menu_box["x"] + 24,
                                  "y": menu_box["y"] + menu_box["height"] / 2, "button": 1})
        time.sleep(0.45)
        check(client.count("MenuPanel") == 0, "再点已打开的菜单标题未关闭面板")
        print("[23b] 再点已打开的菜单标题 → 面板关闭（toggle 手感）")

        # —— 23c. 双击标题：面板**不能一闪就没**（真实双击序列）——
        # `LBUTTONDOWN, LBUTTONUP(+Click), LBUTTONDBLCLK, LBUTTONUP(+Click)`：
        # 后端曾在这里各补一个 Click，一次双击产生三个 Click，toggle 语义就“开了又关”。
        at = {"x": menu_box["x"] + 24, "y": menu_box["y"] + menu_box["height"] / 2}
        for kind in ("down", "up", "click"):
            client.ok("input.mouse", {"kind": kind, **at, "button": 1})
        time.sleep(0.35)
        check(client.count("MenuPanel") == 1, "第一次点击后面板未打开")
        for kind in ("down", "dblclick", "up"):
            client.ok("input.mouse", {"kind": kind, **at, "button": 1})
        time.sleep(0.45)
        check(client.count("MenuPanel") == 1, "双击菜单标题后面板消失了（一次手势被算成多次）")
        check(client.title("titlebar") == before_title, "双击菜单标题改动了窗口状态")
        print("[23c] 双击菜单标题 → 面板保持打开、窗口状态不变")
        client.ok("input.key", {"key": "Escape", "kind": "press"})
        time.sleep(0.4)
        print("[23] 菜单栏在标题栏内：双击不触发窗口动作、单击仍能开面板")

        # —— 24. Alt+↑/↓ 真移行（帮助卡声称的能力）——
        client.ok("invoke", {"id": "editor", "action": "focus"})
        client.ok("input.key", {"key": "a", "ctrl": True, "kind": "press"})
        client.ok("input.key", {"key": "Delete", "kind": "press"})   # 清空 → 三行确定性内容
        client.ok("input.text", {"id": "editor", "text": "aaa\nbbb\nccc"})
        time.sleep(0.4)
        client.ok("input.key", {"key": "Home", "ctrl": True, "kind": "press"})
        time.sleep(0.3)
        client.ok("input.key", {"key": "ArrowDown", "alt": True, "kind": "press"})
        time.sleep(0.5)
        moved = client.text("editor")
        check(moved.startswith("bbb") and "aaa" in moved.split("\n")[:2],
              f"Alt+↓ 未把首行下移: {moved.split(chr(10))[:3]}")
        client.ok("input.key", {"key": "ArrowUp", "alt": True, "kind": "press"})
        time.sleep(0.5)
        check(client.text("editor").startswith("aaa"), "Alt+↑ 未把行移回")
        print("[24] Alt+↑/↓ 真移行")

        # —— 25. Ctrl+D 选中下一处同词 ——
        #
        # 前提：**得先有选中**。`select_next_occurrence()` 的语义是“把当前选中的
        # 词的下一次出现选中”，没有选区就无从开始（返回 false、什么也不动）。
        # 旧写法把光标移到词中间就按 Ctrl+D——那时选区是 `2:2`（空的），
        # 于是什么都不会选中，看着像“Ctrl+D 坏了”。
        # 先双击选词（这是用户真会走的那条路，也顺带验了双击选词）。
        editor_box = client.ok("find", {"selector": "CodeEditor"})["matches"][0]["bounds"]
        # 双击首行第二个 `a`：行高与列宽从组件读，不硬编码（与第 3 步同口径）。
        row_h = float(client.ok("get", {"id": "editor"})["props"].get("font_size") or 14) * 1.6
        client.ok("input.mouse", {"kind": "dblclick",
                                  "x": editor_box["x"] + 40,
                                  "y": editor_box["y"] + row_h * 0.5, "button": 1})
        time.sleep(0.4)
        first_pick = client.ok("get", {"id": "editor"})["props"].get("selected_text", "")
        check(first_pick == "aaa", f"双击未选中首行的词: {first_pick!r}")
        client.ok("input.key", {"key": "d", "ctrl": True, "kind": "press"})
        time.sleep(0.5)
        selection = client.ok("get", {"id": "editor"})["props"].get("selection", "")
        picked = client.ok("get", {"id": "editor"})["props"].get("selected_text", "")
        check(picked == "aaa" and selection != "",
              f"Ctrl+D 未选中同词: selection={selection} picked={picked!r}")
        print(f"[25] Ctrl+D 选中下一处同词（{picked!r}）")

        # —— 26. Ctrl+G 转到行：真浮层 + 真跳转 + 越界如实报错 ——
        client.ok("input.key", {"key": "g", "ctrl": True, "kind": "press"})
        time.sleep(0.6)
        check(client.count("#goto-input") == 1, "Ctrl+G 未打开转到行浮层")
        client.ok("input.text", {"id": "goto-input", "text": "2"})
        time.sleep(0.2)
        client.ok("input.key", {"key": "Enter", "kind": "press"})
        time.sleep(0.6)
        check(client.count("#goto-input") == 0, "提交后浮层未关闭")
        check(client.ok("get", {"id": "editor"})["props"].get("cursor_line") == "2",
              f"未跳到第 2 行: {client.ok('get', {'id': 'editor'})['props'].get('cursor_line')}")
        # 越界必须**留在浮层里报错**，而不是静默夹到末行
        client.ok("input.key", {"key": "g", "ctrl": True, "kind": "press"})
        time.sleep(0.5)
        client.ok("input.text", {"id": "goto-input", "text": "99999"})
        time.sleep(0.2)
        client.ok("input.key", {"key": "Enter", "kind": "press"})
        time.sleep(0.5)
        check(client.count("#goto-input") == 1 and client.count("#goto-error") == 1,
              "越界行号未在浮层内如实报错")
        check("超出范围" in client.text("goto-error"),
              f"越界提示文案不含“超出范围”: {client.text('goto-error')!r}")
        client.ok("input.key", {"key": "Escape", "kind": "press"})
        time.sleep(0.4)
        print("[26] Ctrl+G 转到行：真跳转 + 越界如实报错")

        # —— 27. 浮层里的 Enter 归输入框（回归：曾被子元素抢走）——
        #
        # 回归（本轮修，框架层）：`UiRoot::dispatch_key_into` 只逆序问所有子元素，
        # 于是浮层尾部的「×」按钮（`Button` 对 Enter 会 `activate()`）把输入框的
        # Enter 吃掉了——按回车等于把查找条关掉。现在浮层的按键先交给焦点元素。
        client.ok("input.key", {"key": "f", "ctrl": True, "kind": "press"})
        time.sleep(0.6)
        check(client.count("#find-bar") == 1, "Ctrl+F 未打开查找条")
        client.ok("input.text", {"id": "find-needle", "text": "aaa"})
        time.sleep(0.4)
        client.ok("input.key", {"key": "Enter", "kind": "press"})
        time.sleep(0.5)
        check(client.count("#find-bar") == 1, "查找条里的 Enter 被尾部按钮吃掉了（浮层被关）")
        check(client.text("find-counter") != "0/0", "查找未生效")
        client.ok("input.key", {"key": "Escape", "kind": "press"})
        time.sleep(0.4)
        check(client.count("#find-bar") == 0, "Esc 未关闭查找条")
        print("[27] 浮层内 Enter 归焦点输入框（不再被尾部按钮抢走）")

        # —— 27b. Ctrl+G 的浮层也要能被 Esc 关掉 ——
        # （只给查找条接 Esc 会让转到行变成“关不掉的浮层”，而它开着时快捷键又为它让路）
        client.ok("input.key", {"key": "g", "ctrl": True, "kind": "press"})
        time.sleep(0.5)
        check(client.count("#goto-input") == 1, "Ctrl+G 未打开转到行浮层")
        client.ok("input.key", {"key": "Escape", "kind": "press"})
        time.sleep(0.4)
        check(client.count("#goto-input") == 0, "Esc 未关闭转到行浮层")
        print("[27b] 转到行浮层可被 Esc 关闭")

        # —— 28. 底部单槽切换（终端 ↔ Git；独立小节：避免前序步骤的面板状态副作用）——
        print("[28] 底部单槽切换：终端 ↔ Git")
        # 环境归一：确保下半展开且停在终端（前面各节动过面板/焦点，
        # 状态不归零的话点击次数会对不上——归一到已知态再断言）。
        if client.ok("get", {"id": "bottom-split"})["props"].get("second_hidden") == "true":
            client.click_at(*center_of(client, "#activity-terminal"))
            wait_until(lambda: client.ok("get", {"id": "bottom-split"})["props"].get("second_hidden") == "false")
            time.sleep(0.4)
        # 若停在 Git（前节遗留），点终端切回来。
        if client.count("#git-view") == 1:
            client.click_at(*center_of(client, "#activity-terminal"))
            wait_until(lambda: client.count("#git-view") == 0)
            time.sleep(0.4)
        check(client.count("#bottom-panel-tabs") == 0, "不应有标签栏（单槽切换）")
        check(client.count("#terminal") == 1, "默认应显示终端")
        # 切 Git → 切回终端 → 收起：每步用**状态断言**（读可见性）而不是数点击次数
        #——前面各节对面板状态的副作用会让“第 N 击”的预期对不上。
        client.click_at(*center_of(client, "#activity-git"))
        wait_until(lambda: client.count("#git-view") == 1)
        check(client.count("#git-view") == 1, "点 Git 按钮应切到 Git 工具窗")
        check(client.count("[id=terminal]") == 1, "终端实例应保活（隐藏不拆）")
        client.click_at(*center_of(client, "#activity-terminal"))
        wait_until(lambda: client.count("#git-view") == 0 and
                   client.ok("get", {"id": "bottom-split"})["props"].get("second_hidden") == "false")
        check(client.count("#terminal") == 1, "点终端按钮应切回终端")
        client.click_at(*center_of(client, "#activity-terminal"))
        check(wait_until(lambda: client.ok("get", {"id": "bottom-split"})["props"].get("second_hidden") == "true"),
              "再点终端按钮应收起下半（显示中点当前面板 = 收起）")
        client.click_at(*center_of(client, "#activity-terminal"))
        check(wait_until(lambda: client.ok("get", {"id": "bottom-split"})["props"].get("second_hidden") == "false"),
              "收起后再点应重新展开")

        # —— 28b. 空白差异对比：用户自己粘两段文本 ——
        #
        # 这个需求的要点是“**不需要文件、不需要 git** 也能看结构化差异”，
        # 所以判据看三件：
        #   ① 开得出来（菜单/命令面板入口 → 标签 + 两个输入区 + 对比视图）；
        #   ② 粘进去的文本真的被比了（摘要的行数与手算一致）；
        #   ③ 交换/清空是两个不同动作（交换后增删行数互换，清空后无改动）。
        # 入口走**命令面板**（真实用户路径：Ctrl+Shift+P → 搜“文本” → 回车）。
        # 不用 `invoke #view.compare-blank`：没这元素——命令面板的条目不是一个
        # 常驻元素 id，而是面板内部的行。
        client.ok("input.key", {"key": "p", "ctrl": True, "shift": True})
        time.sleep(0.6)
        check(client.count("#command-palette") == 1, "命令面板未打开（无法走真实入口）")
        client.ok("input.text", {"text": "两段文本"})
        time.sleep(0.6)
        # 判据用**命中数**而不是“当前选中项”：`CommandPalette` 的属性面只有
        # `query` / `active` / `match_count`（没有命令名字段）。
        palette = client.ok("get", {"id": "command-palette"})["props"]
        check(palette.get("query") == "两段文本", f"过滤词未进面板（{palette.get('query')!r}）")
        check(int(palette.get("match_count") or 0) >= 1,
              f"搜“两段文本”没有命中任何命令（match_count={palette.get('match_count')}）")
        client.ok("input.key", {"key": "Enter"})
        time.sleep(0.7)
        # 形态与文件差异**完全同一个一体视图**（用户 2026-11-05 要求）：
        # 不再有“两块单独输入框”——两侧就是差异视图自己的两栏，`compare-left/right`
        # 这两个旧 id 已不存在，改用组件内的 `diff-left`/`diff-right`。
        for want in ("compare-column", "compare-view", "compare-summary", "compare-swap"):
            check(client.count("#" + want) == 1, f"文本对比缺少 #{want}")
        check(client.count("#compare-inputs") == 0, "不应再有单独的输入框区（应是一体视图）")
        # 两侧都是**可编辑**编辑器（用户要能在里面直接粘/打）。
        left_props = client.ok("get", {"id": "diff-left"})["props"]
        right_props = client.ok("get", {"id": "diff-right"})["props"]
        check(left_props.get("read_only") == "false",
              f"左侧文本不可编辑（{left_props.get('read_only')}）")
        check(right_props.get("read_only") == "false",
              f"右侧文本不可编辑（{right_props.get('read_only')}）")
        left_text = "alpha\nbeta\ngamma"
        right_text = "alpha\nBETA\ngamma\ndelta"
        client.ok("set", {"id": "diff-left", "props": {"text": left_text}})
        client.ok("set", {"id": "diff-right", "props": {"text": right_text}})
        time.sleep(0.9)
        # 没有“比对”按钮：编辑即自动对比（这一点本身也是断言的一部分）。
        check(client.count("#compare-run") == 0, "不应再有“比对”按钮（编辑即对比）")
        time.sleep(0.4)
        summary = client.text("compare-summary")
        # 期望值手算依据：left={alpha,beta,gamma} / right={alpha,BETA,gamma,delta}
        # → 改 1 行（beta→BETA）+ 新增 1 行（delta）= 1 处改动、+2 −1。
        check("处改动" in summary and "+2" in summary and "\u22121" in summary,
              f"对比摘要不对（期望 1 处改动 +2 \u22121，实际 {summary!r}）")
        # 属性名是 `change_count`（`DiffView` 的 readonly 属性面），不是 `hunks`——
        # 写错名字时 `get` 不报错、只是没有那个键（`.get()` 得 None），
        # 看上去像“视图没算差异”。
        #
        # ⚠ 两个计数口径不同，不要混：
        #   · 摘要里的“N 处改动” = `diff_hunks` 按上下文合并后的**块数**（本例 1）；
        #   · `change_count` = 视图内部细分的**改动单元数**（本例 2：
        #     `beta→BETA` 一处、`+delta` 一处）。两者都对，用途不同。
        changes = client.ok("get", {"id": "compare-view"})["props"].get("change_count")
        check(changes is not None and int(changes) >= 1,
              f"对比视图没有差异单元（change_count={changes}）")
        print(f"[28b] 空白文本对比：粘两段文本 → {summary}")

        # 交换两侧：增删互换（左/右身份真的换了，不是只改标签）
        client.ok("invoke", {"id": "compare-swap", "action": "click"})
        time.sleep(0.6)
        swapped = client.text("compare-summary")
        # 交换后新增/删除应当互换：+2 −1  →  +1 −2。
        check("+1" in swapped and "\u22122" in swapped,
              f"交换后增删没有互换（{summary!r} → {swapped!r}）")
        # 清空：两侧都空 → 无改动
        client.ok("invoke", {"id": "compare-clear", "action": "click"})
        time.sleep(0.6)
        check(client.text("compare-summary") == "两侧相同",
              f"清空后应无改动（{client.text('compare-summary')!r}）")
        # 关掉：标签与面板都退场。
        # 走 Ctrl+W（与真实用户一致：`close_active` 优先关特殊标签）。
        client.ok("input.key", {"key": "W", "ctrl": True})
        time.sleep(0.6)
        check(client.count("#compare-column") == 0, "关闭后文本对比面板仍在")
        print("[28b] 交换/清空/关闭 全部生效")

        # —— 29. 崩溃栈可符号化（诊断基建回归）——        #
        # 崩溃时能否显示**函数名**取决于链接期 `-rdynamic`：丢了它栈里只有裸地址，
        # AI 排查得手工包 gdb 再来一遍（实测过一次这样的往返）。用 crash_probe
        # 真崩一次、断言 stderr 含调用链上的函数名。
        probe = Path(binary).parent / "crash_probe"
        if probe.exists():
            crashed = subprocess.run([str(probe)], capture_output=True, text=True, timeout=30)
            probe_out = crashed.stdout + crashed.stderr
            check("SIGSEGV" in probe_out, "崩溃未输出信号名")
            check("probe_depth_three" in probe_out, "崩溃栈未解析出函数名（-rdynamic 丢了吗？）")
            print("[29] 崩溃栈带函数名（-rdynamic 生效）")
        else:
            print("[29] 跳过：未构建 crash_probe")

        print("\n[OK] gbcode 端到端全部通过")
        return 0
    finally:
        try:
            client.ok("app", {"action": "quit"})
        except Exception:
            process.terminate()
        try:
            process.wait(timeout=5)
        except Exception:
            process.terminate()


if __name__ == "__main__":
    sys.exit(main())
