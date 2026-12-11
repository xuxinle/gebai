#!/usr/bin/env python3
"""打开指定文件并截图（核验着色/行尾渲染用）。

用法: python3 tools/gbcode_shot_file.py <文件> [输出png]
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

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BINARY = os.path.join(ROOT, "build", "release", "bin", "gbcode.exe")


def call(sock, rid, method, params, token=None):
    if method == "hello":
        params = dict(params, token=token, agent=AGENT_HANDSHAKE)
    body = json.dumps({"id": rid, "method": method, "params": params}).encode()
    sock.sendall(struct.pack(">I", len(body)) + body)
    header = b""
    while len(header) < 4:
        header += sock.recv(4 - len(header))
    length = struct.unpack(">I", header)[0]
    payload = b""
    while len(payload) < length:
        payload += sock.recv(length - len(payload))
    return json.loads(payload)


def main():
    target = Path(sys.argv[1]).resolve()
    out = Path(sys.argv[2] if len(sys.argv) > 2
               else os.path.join(tempfile.gettempdir(), "gbcode-shot.png"))

    ctl = Path(tempfile.gettempdir()) / f"gbcode-shot-{os.getpid()}.json"
    home = Path(tempfile.gettempdir()) / f"gbcode-shot-home-{os.getpid()}"
    home.mkdir(parents=True, exist_ok=True)
    if ctl.exists():
        ctl.unlink()
    env = dict(os.environ)
    env["ST_HOME"] = str(home)
    proc = subprocess.Popen(
        [BINARY, "--st-headless", "--st-control-port", "0", "--st-control-file", str(ctl),
         "--workspace", str(target.parent)] +
        (["--st-theme", os.environ["GBCODE_SHOT_THEME"]] if os.environ.get("GBCODE_SHOT_THEME") else []),
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
    try:
        for _ in range(400):
            if ctl.exists():
                try:
                    info = json.loads(ctl.read_text(encoding="utf-8"))
                    if info.get("port"):
                        break
                except Exception:
                    pass
            time.sleep(0.1)
        sock = socket.create_connection(("127.0.0.1", info["port"]), timeout=30)
        sock.settimeout(30)
        rid = 0
        rid += 1
        call(sock, rid, "hello", {}, info["token"])
        time.sleep(1.5)

        box = None
        got = call(sock, rid := rid + 1, "find", {"selector": "#sidebar"})
        hits = got.get("result", {}).get("matches") or []
        if hits:
            box = hits[0]["bounds"]

        siblings = sorted(p.name for p in target.parent.iterdir() if p.is_file())
        index = siblings.index(target.name)

        def title_now():
            tabs = call(sock, rid_holder[0], "get", {"id": "editor-tabs"})
            return str(tabs.get("result", {}).get("props", {}).get("title") or "")

        rid_holder = [rid]
        # 行高/偏移不是常数（随字号与主题变），所以**扫一遍**：
        # 从 index 附近逐个候选 y 点过去，直到标签标题对上目标文件。
        hit_y = None
        for row_h in (36.4, 26.0, 30.0, 32.0, 34.0, 38.0):
            for offset in (84, 12, 46, 60):
                for shift in (0, -1, 1, -2, 2):
                    y = box["y"] + offset + row_h * (index + shift)
                    if y < box["y"] or y > box["y"] + box["height"]:
                        continue
                    rid_holder[0] += 1
                    call(sock, rid_holder[0], "input.mouse",
                         {"kind": "click", "x": box["x"] + 60, "y": y, "button": 1})
                    time.sleep(0.45)
                    rid_holder[0] += 1
                    if target.name in title_now():
                        hit_y = y
                        break
                if hit_y is not None:
                    break
            if hit_y is not None:
                break
        print(f"命中 y={hit_y}")
        time.sleep(1.4)

        props = call(sock, rid := rid + 1, "get", {"id": "editor"}).get("result", {}).get("props", {})
        print(f"language={props.get('language')} 进度={props.get('highlight_progress')}")
        call(sock, rid := rid + 1, "capture", {"path": str(out)})
        print(f"截图 → {out}")
    finally:
        try:
            proc.kill()
        except Exception:
            pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
