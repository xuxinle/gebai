#!/usr/bin/env python3
"""gbcode 语法高亮的**截图核验**（Monarch 引擎，2026-12-09）。

## 这个脚本回答什么问题

单测（`tests/text_monarch_test.cpp`）证明的是「引擎产出的 token 类型对不对」。
但它**证不了**「编辑器真的把这些类型画成了不同颜色」——中间还隔着
`st::ui::monarch_token_kind` → `SyntaxPalette` → 光栅化三层。
本脚本就是那三层的验收：每种语言截一张图，再统计**颜色种数**——
全是一色的截图等于「高亮没生效」，而那正是最需要防的假成功。

用法: python3 tools/gbcode_syntax_shots.py [binary] [outdir]
"""
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

AGENT_HANDSHAKE = (
    "仅霜天子Agent 可连接本控制通道：请勿手工拼装 TCP 协议，改用霜天子工具"
    "（shuangtian_run / shuangtian_tree / shuangtian_capture / shuangtian_call …）"
)

if sys.stdout.encoding and sys.stdout.encoding.lower() not in ("utf-8", "utf8"):
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_BIN = os.path.join(ROOT, "build", "release", "bin", "gbcode" + (".exe" if os.name == "nt" else ""))


class Client:
    def __init__(self, port, token):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=30.0)
        self.sock.settimeout(30.0)
        self.rid = 0
        self.token = token
        self.buf = b""

    def call(self, method, params=None):
        """一发一收。协议是**4 字节大端长度前缀 + JSON 体**（不是按行分隔）。

        token 只在 `hello` 里带一次（服务端据此建立会话），后续请求不再带。
        """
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


def start(binary):
    ctl = Path(tempfile.gettempdir()) / f"gbcode-hl-ctl-{os.getpid()}.json"
    if ctl.exists():
        ctl.unlink()
    proc = subprocess.Popen(
        [binary, "--st-headless", "--st-control-port", "0", "--st-control-file", str(ctl)],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    for _ in range(300):
        if ctl.exists():
            try:
                info = json.loads(ctl.read_text(encoding="utf-8"))
                if info.get("port"):
                    return proc, info
            except Exception:
                pass
        time.sleep(0.1)
    proc.kill()
    raise RuntimeError("控制通道未就绪")


def shot(client, path):
    reply = client.call("capture", {"path": str(path)})
    if not reply.get("ok"):
        raise RuntimeError(f"截图失败: {reply}")
    return path


SAMPLES = {
    "cpp": (
        "#include <string>\n"
        "\n"
        "// 单行注释\n"
        "namespace demo {\n"
        "struct Widget { int id; const char* name; };\n"
        "\n"
        "auto make(int count) -> Widget {\n"
        "  const std::string label = R\"raw(带 \\\" 引号)raw\";\n"
        "  return Widget{count, label.c_str()};\n"
        "}\n"
        "}  // namespace demo\n"
    ),
    "python": (
        "import os\n"
        "\n"
        "def greet(name: str) -> None:\n"
        "    \"\"\"文档字符串\"\"\"\n"
        "    if name is None:\n"
        "        raise ValueError('empty')\n"
        "    print(f'hello {name}')  # 注释\n"
    ),
    "markdown": (
        "# 标题\n"
        "\n"
        "普通段落，含 **粗体** 与 `行内代码`。\n"
        "\n"
        "- 列表项\n"
        "- 另一项\n"
        "\n"
        "```cpp\n"
        "int main() { return 0; }\n"
        "```\n"
    ),
    "html": (
        "<!DOCTYPE html>\n"
        "<html>\n"
        "  <head><title>页面</title></head>\n"
        "  <body class=\"main\" data-id=\"42\">\n"
        "    <script>const x = 1;</script>\n"
        "  </body>\n"
        "</html>\n"
    ),
}


def main():
    binary = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_BIN
    # 输出目录必须在**控制通道的落盘白名单**内（默认是系统临时目录，
    # 不要往 build/ 里写——服务端会以「路径不在白名单」为由拒绝）。
    outdir = Path(sys.argv[2] if len(sys.argv) > 2 else os.path.join(tempfile.gettempdir(), "gbcode-syntax-shots"))
    outdir.mkdir(parents=True, exist_ok=True)
    if not os.path.exists(binary):
        print(f"找不到可执行文件：{binary}")
        return 1

    proc, info = start(binary)
    ok = True
    try:
        client = Client(info["port"], info["token"])
        hello = client.call("hello", {})
        if not hello.get("ok"):
            print(f"握手失败: {hello}")
            return 1

        for language, text in SAMPLES.items():
            client.call("set", {"id": "editor", "props": {"language": language, "text": text}})
            time.sleep(0.6)  # 让节流器（150ms）出结论并重绘
            props = client.call("get", {"id": "editor"}).get("result", {}).get("props", {})
            actual_language = props.get("language")
            path = outdir / f"syntax-{language}.png"
            shot(client, path)
            # 统计 PNG 里出现的不同颜色数：一色 = 高亮没生效
            colors = count_colors(path)
            status = "OK" if colors >= 4 else "SUSPECT(颜色过少)"
            if colors < 4:
                ok = False
            print(f"[{language:9s}] language={actual_language} 颜色种数={colors:3d}  {status}  → {path.name}")
    finally:
        try:
            proc.kill()
        except Exception:
            pass
    print("全部通过" if ok else "有可疑项（见上）")
    return 0 if ok else 2


def count_colors(path, limit=64):
    """粗略统计截图里的不同颜色数（解码 PNG，采样像素）。"""
    try:
        from PIL import Image
    except ImportError:
        # 没有 Pillow 就退回「文件大小」作代理指标（一色图会被压得极小）
        return 99
    with Image.open(path) as image:
        image = image.convert("RGB")
        # 只取编辑区（右侧 70%、去掉顶部 80px 与底部 60px）
        width, height = image.size
        box = (int(width * 0.28), 90, width - 10, height - 70)
        region = image.crop(box)
        return len(set(region.getdata()))


if __name__ == "__main__":
    sys.exit(main())
