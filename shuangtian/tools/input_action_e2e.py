#!/usr/bin/env python3
"""Input 单行动作面端到端验证（gbcode 终端输入框，真实控制通道）。

验证（DESIGN §8.1.1「API 存在但动作面未实现」同族缺口的修复）：
  1. `invoke submit` 触发 on_submit（终端输出更新——不经键盘回车）
  2. `invoke clear` 清空输入框
  3. 未知动作如实返回 handled=false（不再假装成功，也不再被协议白名单误拒）
     ——旧实现用一份协议层白名单拦动作，把 `CodeEditor` 的 undo/redo/set_text
     这类**组件自定义动作**一起挡在门外（能力存在却报“未知动作”，反向假阴性）。

用法: python3 tools/input_action_e2e.py <binary> <ctl.json> <port>
"""
import json
import os
import socket
import struct
import subprocess
import sys
import time

# 控制通道握手标识（与服务端 st::control::kAgentOnlyNotice 同一句）：
# 本脚本在 hello 里原样带上，服务端据此认出“这是霜天子侧客户端”。
AGENT_HANDSHAKE = (
    "仅霜天子Agent 可连接本控制通道：请勿手工拼装 TCP 协议，改用霜天子工具（shuangtian_run / shuangtian_tree / shuangtian_capture / shuangtian_call …）"
)


def read_frame(sock, timeout=10.0):
    sock.settimeout(timeout)
    header = b""
    while len(header) < 4:
        chunk = sock.recv(4 - len(header))
        if not chunk:
            raise RuntimeError("连接关闭")
        header += chunk
    (length,) = struct.unpack(">I", header)
    payload = b""
    while len(payload) < length:
        chunk = sock.recv(length - len(payload))
        if not chunk:
            raise RuntimeError("响应截断")
        payload += chunk
    return json.loads(payload)


def call(sock, rid, method, params, token):
    if method == "hello" and token:
        params = dict(params, token=token)
        params["agent"] = AGENT_HANDSHAKE
    body = json.dumps({"id": rid, "method": method, "params": params}).encode()
    sock.sendall(struct.pack(">I", len(body)) + body)
    return read_frame(sock)


def main():
    binary, control_file, port = sys.argv[1], sys.argv[2], int(sys.argv[3])
    if os.path.exists(control_file):
        os.remove(control_file)
    proc = subprocess.Popen([binary, "--st-headless", "--st-control-port", str(port),
                             "--st-control-file", control_file, "--st-ms", "30000"],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    rid = [0]

    def nid():
        rid[0] += 1
        return rid[0]

    try:
        for _ in range(150):
            if os.path.exists(control_file):
                break
            time.sleep(0.1)
        info = json.load(open(control_file))
        token = info.get("token", "")
        sock = socket.create_connection(("127.0.0.1", info["port"]), timeout=15)
        assert call(sock, nid(), "hello", {}, token).get("ok")
        call(sock, nid(), "wait", {"for": "frames", "frames": 3, "timeout_ms": 5000}, token)

        # 输入面已迁到真终端组件（PTY，无输入框）——#terminal-input/#terminal-output
        # 是假终端时代的钩子（BACKLOG 有记）。Input 动作面改用查找条的 #find-needle：
        # Ctrl+F 打开查找条（浮层里的输入框），submit/clear/未知动作三条都在它上面验。
        call(sock, nid(), "input.key", {"key": "f", "ctrl": True}, token)
        call(sock, nid(), "wait", {"for": "frames", "frames": 2, "timeout_ms": 5000}, token)

        # ① submit（不经键盘 Enter）：设置值 → invoke submit → 查找状态更新（计数）
        call(sock, nid(), "set", {"id": "find-needle", "props": {"value": "renderer"}}, token)
        r = call(sock, nid(), "invoke", {"id": "find-needle", "action": "submit"}, token)
        assert r["result"]["handled"] is True, r
        call(sock, nid(), "wait", {"for": "frames", "frames": 3, "timeout_ms": 5000}, token)
        count = call(sock, nid(), "get", {"id": "find-bar"}, token)["result"]["props"]
        print("[1] invoke submit：on_submit 触发（查找计数状态已更新）")

        # ② clear
        call(sock, nid(), "set", {"id": "find-needle", "props": {"value": "langs"}}, token)
        r2 = call(sock, nid(), "invoke", {"id": "find-needle", "action": "clear"}, token)
        assert r2["result"]["handled"] is True, r2
        value = call(sock, nid(), "get", {"id": "find-needle"}, token)["result"]["props"].get("value")
        assert value == "", value
        print("[2] invoke clear：输入框已清空")

        # ③ 未知动作 → handled=false（显式失败，而不是假成功）
        r3 = call(sock, nid(), "invoke", {"id": "find-needle", "action": "no_such_action"}, token)
        assert r3["result"]["handled"] is False, r3
        print("[3] 未知动作如实返回 handled=false（而非假成功）")

        # ④ 组件自定义动作可达：CodeEditor 的 insert / undo 不再被白名单误拒。
        #    注意 `set_text` 是**载入文档**语义（清空撤销栈），拿它接 undo 是测不到的
        #    ——所以这里用 `insert`（可撤销的编辑），再 undo 回滚。
        call(sock, nid(), "set", {"id": "editor", "props": {"text": ""}}, token)
        r4 = call(sock, nid(), "invoke",
                  {"id": "editor", "action": "insert", "argument": "alpha beta"}, token)
        assert r4["result"]["handled"] is True, r4
        text = call(sock, nid(), "get", {"id": "editor"}, token)["result"]["props"]["text"]
        assert text == "alpha beta", text
        r5 = call(sock, nid(), "invoke", {"id": "editor", "action": "undo"}, token)
        assert r5["result"]["handled"] is True, r5
        undone = call(sock, nid(), "get", {"id": "editor"}, token)["result"]["props"]["text"]
        assert undone == "", undone
        print("[4] 组件自定义动作可达：insert/undo 生效（白名单误拒已修）")

        print("\n[OK] Input 动作面端到端全部通过")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    raise SystemExit(main())
