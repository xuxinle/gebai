#!/usr/bin/env python3
"""启动冒烟：每个应用**真的起一次**，确认它能起来、建出界面、再优雅退出。

## 为什么需要它（这一类缺陷只有它能抓）

「按需求链接 + 按名建组件」这条链上有一种缺陷，**任何单测和产物级断言都抓不到**：

- 单测（`st_tests`）直传所有组件源，注册表永远齐全 ⇒ 恒绿；
- 产物级 `nm` 判据（`tools/check_component_pruning.py`）只知道“该在的在不在”，
  不知道**某个便利函数（`dsl::divider`）用到的那个组件是否真的被链进来**——
  因为“谁用哪些便利函数”是应用源码的事，判据里没有人手维护的清单。

实测代价（2026-12-21）：`dsl_convenience.cpp` 的便利函数一律写
`create_element("Divider")`——**字符串名字对组件 `.o` 不产生链接引用**。
`9f8c2cec` 把聚合 cpp 拆成 1 组件 1 实现之后，“同族搭便车”消失，
`gbcode` 只调了 `dsl::divider` / `dsl::card`、从未直接引用这两个类型 ⇒
启动即 abort：`[dsl] 内部错误：create_element("Divider") 返回空`。
同一轮里 `caiyun` / `louyue` 也各有 7 个组件属于“按名创建但没链进来”，
只是它们碰巧还没被便利函数调用到（一调就炸）。

所以判据只能是**把应用起一次**：进程不死、控制通道能握手、组件树非空。

## 判据

对每个目标：

1. 进程在 `--st-headless` 下启动，`--st-control-port 0` 让系统分配端口；
2. 控制文件出现 → `hello` 握手成功（证明控制通道活着）；
3. `tree` 的节点数 > 阈值（证明界面真建出来了，而不是空壳/半死）；
4. `shutdown` 优雅退出（超时则 terminate）。

三条都过才算 pass。任何一条失败都**附上应用的 stderr 尾部**——那一行
`[dsl] 内部错误：…未覆盖该类型` 就是真因，不该让人再去猜。

## 用法

    python tools/apps_startup_smoke.py                 # dev 档，全部常见应用
    python tools/apps_startup_smoke.py gbcode caiyun   # 只跑指定应用
    python tools/apps_startup_smoke.py --profile release --min-nodes 20
    python tools/apps_startup_smoke.py --timeout 40

退出码 0 = 全部起来；1 = 有应用没起来（逐条打印原因）。
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import socket
import struct
import subprocess
import sys
import time

# 控制通道握手标识（与服务端 st::control::kAgentOnlyNotice 同一句）。
AGENT_HANDSHAKE = (
    "仅霜天子Agent 可连接本控制通道：请勿手工拼装 TCP 协议，改用霜天子工具"
    "（shuangtian_run / shuangtian_tree / shuangtian_capture / shuangtian_call …）"
)

# 非 UTF-8 控制台自愈（GBK 代码页下 print 中文会 UnicodeEncodeError 崩整跑）。
if sys.stdout.encoding and sys.stdout.encoding.lower() not in ("utf-8", "utf8"):
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")

ROOT = pathlib.Path(__file__).resolve().parent.parent

#: 默认目标：**带 GUI 的应用**——与 `st.pkg` 的 `all` 合成目标同一批。
#: 探针（`tools/*_probe.cpp`）不在此列——它们各有专门的实验驱动。
DEFAULT_APPS = ["gallery", "gbcode", "louyue", "caiyun", "jianmu", "xiangqi", "cefu", "gedou"]


class Client:
    """单连接会话：控制协议要求首帧是 `hello`，后续请求复用同一连接。"""

    def __init__(self, port: int, token: str, timeout: float) -> None:
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.counter = 0
        hello = self.call("hello", {"token": token, "agent": AGENT_HANDSHAKE})
        if not hello.get("ok"):
            raise RuntimeError(f"hello 失败: {hello.get('error')}")
        self.info = hello.get("result") or {}

    def call(self, method: str, params: dict | None = None) -> dict:
        self.counter += 1
        body = json.dumps({"id": self.counter, "method": method, "params": params or {}}).encode()
        self.sock.sendall(struct.pack(">I", len(body)) + body)
        length = struct.unpack(">I", self._read_exact(4))[0]
        if length == 0 or length > 64 * 1024 * 1024:
            raise RuntimeError(f"帧长度异常: {length}")
        return json.loads(self._read_exact(length).decode())

    def ok(self, method: str, params: dict | None = None) -> dict:
        reply = self.call(method, params)
        if not reply.get("ok"):
            raise RuntimeError(f"{method} 失败: {reply.get('error')}")
        return reply.get("result") or {}

    def _read_exact(self, size: int) -> bytes:
        buffer = b""
        while len(buffer) < size:
            chunk = self.sock.recv(size - len(buffer))
            if not chunk:
                raise RuntimeError("连接被对端关闭（进程可能已崩溃）")
            buffer += chunk
        return buffer

    def close(self) -> None:
        self.sock.close()


def executable_for(app: str, profile: str) -> pathlib.Path:
    path = ROOT / "build" / profile / "bin" / app
    return path.with_name(path.name + ".exe") if sys.platform == "win32" else path


def node_count(tree_result: dict) -> int:
    """数出组件树的节点数。

    协议形状：`result.tree` 是根节点字典，子节点在 `children`（节点自身有
    `id`/`type`/`bounds`/`state`）。不同版本可能额外给 `node_count`，优先用它。
    """
    for key in ("node_count", "count"):
        value = tree_result.get(key)
        if isinstance(value, int):
            return value
    root = tree_result.get("tree")
    if root is None:
        nodes = tree_result.get("nodes")
        if isinstance(nodes, list):
            return len(nodes)
        root = tree_result

    def walk(node) -> int:
        if not isinstance(node, dict):
            return 0
        total = 1
        children = node.get("children")
        if isinstance(children, list):
            total += sum(walk(child) for child in children)
        return total

    return walk(root)


def smoke_one(app: str, profile: str, shots: pathlib.Path, timeout: float,
              min_nodes: int) -> tuple[bool, str]:
    """起一次、握手、取树、优雅退出。返回 (是否通过, 说明)。"""
    exe = executable_for(app, profile)
    if not exe.exists():
        return False, f"未找到产物 {exe}（先 st build {app} --profile {profile}）"

    control = shots / f"startup-{app}-control.json"
    control.unlink(missing_ok=True)
    log_path = shots / f"startup-{app}.log"
    log = open(log_path, "wb")
    process = subprocess.Popen(
        [str(exe), "--st-headless", "--st-control-port", "0",
         "--st-control-file", str(control), "--st-shots", str(shots)],
        stdout=log, stderr=log, stdin=subprocess.DEVNULL, start_new_session=True,
    )
    client: Client | None = None
    try:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if process.poll() is not None:
                return False, (f"进程启动即退出（exit {process.returncode}）——"
                               f"日志尾部：{tail_text(log_path)}")
            if control.exists():
                try:
                    info = json.loads(control.read_text(encoding="utf-8"))
                except Exception:
                    info = {}
                if info.get("port"):
                    try:
                        client = Client(int(info["port"]), info.get("token", ""), timeout)
                        break
                    except (OSError, RuntimeError):
                        pass
            time.sleep(0.15)
        if client is None:
            return False, f"{timeout:.0f}s 内未能连上控制通道——日志尾部：{tail_text(log_path)}"

        # 界面是**异步建完**的（首帧可能与 hello 同时就绪），所以节点数要**重试**：
        # 一次就断言会把“刚启动”误判为“没建出来”（实测：gbcode 首次查是 0，
        # 几百毫秒后 63）。等窗与启动超时共用。
        #
        # ⚠ `depth` 要够深：`depth=3` 只能看到「root → 窗框 → 标题栏/内容槽」，
        # 正好 4 个节点——那会把所有应用都判成空壳（实测踩过）。取 8 而不是 0，
        # 是因为应用界面可能有上千节点，无上限拉树对本判据没有必要。
        nodes = 0
        while time.monotonic() < deadline:
            nodes = node_count(client.ok("tree", {"depth": 8}))
            if nodes >= min_nodes:
                break
            time.sleep(0.2)
        if nodes < min_nodes:
            return False, f"组件树只有 {nodes} 个节点（期望 ≥ {min_nodes}）——界面没建出来"
        return True, f"节点 {nodes}"
    except RuntimeError as error:
        return False, f"{error}——日志尾部：{tail_text(log_path)}"
    finally:
        if client is not None:
            try:
                client.ok("shutdown")
            except Exception:
                pass
            client.close()
        try:
            process.wait(timeout=8)
        except subprocess.TimeoutExpired:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
        log.close()


def tail_text(path: pathlib.Path, lines: int = 6) -> str:
    try:
        text = path.read_text(encoding="utf-8", errors="replace").strip().splitlines()
    except OSError:
        return "（无日志）"
    return " ⏎ ".join(line.strip() for line in text[-lines:]) or "（空）"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("apps", nargs="*", help="要跑的应用名（缺省 = 全部 GUI 应用）")
    parser.add_argument("--profile", default=os.environ.get("ST_PROFILE", "dev"))
    parser.add_argument("--timeout", type=float, default=30.0, help="单应用就绪超时秒数")
    parser.add_argument("--min-nodes", type=int, default=5,
                        help="组件树节点数下界（低于它视为界面没建出来）")
    parser.add_argument("--shots", default=None, help="日志与临时文件目录")
    args = parser.parse_args()

    shots = pathlib.Path(args.shots) if args.shots else ROOT / "build" / "startup-smoke"
    shots.mkdir(parents=True, exist_ok=True)

    targets = args.apps or DEFAULT_APPS
    # 产物不存在就跳过（不是失败）：档位未建/该应用在这台机器上不交付，
    # 报失败只会让人去查一个不存在的二进制。
    plan = []
    for app in targets:
        exe = executable_for(app, args.profile)
        if exe.exists():
            plan.append(app)
        else:
            print(f"[skip] {app} —— 无产物 {exe}")

    if not plan:
        print("没有可跑的应用（产物都缺）", file=sys.stderr)
        return 1

    print(f"=== 启动冒烟（{args.profile} 档，{len(plan)} 个应用，"
          f"单应用超时 {args.timeout:.0f}s）===\n")
    failures = 0
    for index, app in enumerate(plan, 1):
        start = time.monotonic()
        passed, detail = smoke_one(app, args.profile, shots, args.timeout, args.min_nodes)
        elapsed = time.monotonic() - start
        mark = "OK  " if passed else "FAIL"
        print(f"[{index}/{len(plan)}] {mark} {app}  {detail}  ({elapsed:.1f}s)", flush=True)
        if not passed:
            failures += 1

    print(f"\n=== 汇总：{len(plan) - failures} 起来 / {failures} 失败 ===")
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
