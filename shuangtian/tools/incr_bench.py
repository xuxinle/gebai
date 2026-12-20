#!/usr/bin/env python3
"""增量编译速度量尺（霜天）。

## 为什么要有它

日常内循环的痛点是「改一行 → 看到结果」的墙钟，而不是全量构建。
本仓已经踩过多次「换一个口径就得出相反方向」的结论（见 CONVENTIONS §11.4），
所以把量尺固化成脚本：**每次改完构建逻辑都用同一把尺子复测**，数字落盘才有可比性。

## 量什么（四个固定场景）

| 场景 | 做什么 | 期望 |
|---|---|---|
| `noop` | 无任何改动 `st build gallery --profile dev` | 秒级、PCH 不重建、不重链 |
| `fw_cpp` | 改 1 个框架 .cpp（`src/geom/primitives.cpp` 追加一行注释） | 只重编该单元 + 链接 |
| `header` | 改 1 个被广传染的头（`include/st/ui/core/element.hpp` 追加注释） | 只重编依赖它的单元 |
| `self` | 无改动 `st build st --profile dev`（工具自目标） | 不触发自重建 |

## 从构建输出里抽什么

- `wall`：子进程墙钟（秒）
- `pch_built`：**本轮真的建了几次** PCH（verbose 输出里的「预编译头已生成」）
  —— 它应当 ≤ 1；> 1 就是身份漂移（见 docs/INCR_SPEED_BASE.md）
- `fw_rebuilt`：框架库重编单元数（「框架库 更新：N 单元（重编 M）」里的 M）
- `units` / `rebuilt`：目标侧编译段的 单元数 / 重编数
- `self_rebuild`：是否触发了「检测到构建工具源码有更新 → 自动重建」

## 用法

    py -3 tools/incr_bench.py                    # 四个场景全跑（会改文件后原样还原）
    py -3 tools/incr_bench.py --cases noop,self  # 只跑子集
    py -3 tools/incr_bench.py --json out.json    # 机器可读结果

`header` 场景会重编上百个 TU（可能数分钟），按需单跑。
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ST = ROOT / "build" / "bin" / ("st.exe" if os.name == "nt" else "st")

RE_PCH = re.compile(r"预编译头已生成")
RE_FW = re.compile(r"框架库(?: 更新)?：(\d+) 单元（重编 (\d+)）")
RE_UNITS = re.compile(r"编译段：单元 (\d+)（重编 (\d+)")
RE_SELF = re.compile(r"检测到构建工具源码有更新")

# 场景 → (目标, 是否要改文件, 改哪个文件)
CASES = {
    "noop": {"target": "gallery"},
    "fw_cpp": {"target": "gallery", "mutate": "src/geom/primitives.cpp"},
    "header": {"target": "gallery", "mutate": "include/st/ui/core/element.hpp"},
    "self": {"target": "st"},
}


def run_build(target: str) -> tuple[int, float, str]:
    args = [str(ST), "build", target, "--profile", "dev", "--verbose"]
    start = time.perf_counter()
    proc = subprocess.run(args, cwd=str(ROOT), capture_output=True, text=True,
                          encoding="utf-8", errors="ignore")
    wall = time.perf_counter() - start
    return proc.returncode, wall, (proc.stdout or "") + (proc.stderr or "")


def analyse(out: str) -> dict:
    m_fw = RE_FW.search(out)
    m_units = RE_UNITS.search(out)
    return {
        "pch_built": len(RE_PCH.findall(out)),
        "fw_rebuilt": int(m_fw.group(2)) if m_fw else None,
        "units": int(m_units.group(1)) if m_units else None,
        "rebuilt": int(m_units.group(2)) if m_units else None,
        "self_rebuild": bool(RE_SELF.search(out)),
    }


def with_mutation(path: Path, body) -> None:
    """临时改文件（原样还原字节，含行尾）。"""
    if not path.is_file():
        raise SystemExit(f"缺文件：{path}")
    original = path.read_bytes()
    try:
        # 追加一行注释（不改既有字节，行尾用文件自身风格）
        eol = b"\r\n" if b"\r\n" in original[:2048] else b"\n"
        path.write_bytes(original + eol + b"// incr-bench probe" + eol)
        return body()
    finally:
        path.write_bytes(original)


def run_case(name: str) -> dict:
    cfg = CASES[name]
    if "mutate" in cfg:
        result = {}
        def act():
            code, wall, out = run_build(cfg["target"])
            result.update({"exit": code, "wall": wall, **analyse(out), "tail": tail(out)})
        with_mutation(ROOT / cfg["mutate"], act)
        return {"case": name, **result}
    code, wall, out = run_build(cfg["target"])
    return {"case": name, "exit": code, "wall": wall, **analyse(out), "tail": tail(out)}


def tail(out: str, n: int = 12) -> str:
    lines = [ln for ln in out.splitlines() if ln.strip()]
    return "\n".join(lines[-n:])


def main() -> int:
    ap = argparse.ArgumentParser(description="霜天增量编译速度量尺")
    ap.add_argument("--cases", default="noop,fw_cpp,header,self")
    ap.add_argument("--json", default="")
    ns = ap.parse_args()

    if not ST.is_file():
        print(f"缺 {ST}（先 bootstrap）", file=sys.stderr)
        return 2

    names = [x.strip() for x in ns.cases.split(",") if x.strip()]
    results = []
    for name in names:
        if name not in CASES:
            print(f"未知场景: {name}", file=sys.stderr)
            return 2
        print(f"—— 场景 {name} ——", flush=True)
        r = run_case(name)
        results.append(r)
        print(f"  wall={r['wall']:.2f}s exit={r['exit']} pch_built={r['pch_built']} "
              f"fw_rebuilt={r['fw_rebuilt']} units={r['units']} rebuilt={r['rebuilt']} "
              f"self_rebuild={r['self_rebuild']}")
        if r.get("self_rebuild"):
            print("  ⚠ 本轮触发了 st 自重建（数据不代表稳态）")

    if ns.json:
        Path(ns.json).write_text(json.dumps(results, ensure_ascii=False, indent=1), encoding="utf-8")
        print(f"结果已写 {ns.json}")

    print("\n汇总：")
    print(f"{'场景':<8} {'墙钟s':>8} {'PCH建':>6} {'框架重编':>8} {'目标重编':>8} {'自重建':>7}")
    for r in results:
        print(f"{r['case']:<8} {r['wall']:>8.2f} {r['pch_built']:>6} "
              f"{str(r['fw_rebuilt']):>8} {str(r['rebuilt']):>8} {str(r['self_rebuild']):>7}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
