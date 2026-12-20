#!/usr/bin/env python3
"""增量编译门禁：守住两条「曾静默退化过」的不变量。

## 为什么需要门禁（而不是只留一篇文档）

`docs/INCR_SPEED_BASE.md` 记录了两条实测缺陷：

1. **PCH 身份漂移** —— `build()` 与 `build_target` 对「PCH 创建口径包含目录」
   各算一份，同一份 `.gch` 每轮被互判无效而**重建两次**（每次 ~4 s）。
   它不报错、构建照样成功，只有墙钟变慢——最典型的静默退化。
2. **无改动构建要快** —— 稳态 `st build gallery --profile dev` 应当秒级。

本脚本跑 `tools/incr_bench.py --cases noop`，断言：

| 判据 | 阈值 |
|---|---|
| `pch_built`（一轮里真的建了几次 PCH） | **== 0**（已命中缓存，不需要重建） |
| `noop` 墙钟 | **<= 5 s**（本机基线 ~0.4 s；留 10 倍余量防机器忙） |

## 用法

    py -3 tools/check_incr_gate.py            # 门禁（exit 0 = 通过）
    py -3 tools/check_incr_gate.py --json x   # 顺带把结果落盘

## 口径注意事项

- 跑前先确认上一次构建是空的（`st build gallery` 至少跑过一次，让 PCH/对象都在），
  否则第一次会真的重编——那不是回归。脚本会先做一次「预热」构建，再量。
- `pch_built` 来自 `--verbose` 输出里「预编译头已生成」的行数；
  某次没开 verbose 就抓不到，所以脚本**自己**用 `--verbose` 调 `incr_bench.run_build`。
"""
from __future__ import annotations

import json
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import incr_bench  # noqa: E402  (同目录工具，直接复用它的分析器)


def measure() -> dict:
    """先预热一次（确保缓存就绪），再量 noop。"""
    incr_bench.run_build("gallery")           # 预热：不计入判据
    code, wall, out = incr_bench.run_build("gallery")
    stats = incr_bench.analyse(out)
    return {"exit": code, "wall": wall, **stats}


def main() -> int:
    text = measure()
    failures: list[str] = []
    if text["exit"] != 0:
        failures.append(f"构建退出码 {text['exit']}")
    if text["pch_built"] != 0:
        failures.append(f"PCH 被重建了 {text['pch_built']} 次（应为 0）——身份漂移回来了？")
    if text["wall"] > 5.0:
        failures.append(f"无改动构建墙钟 {text['wall']:.2f}s > 5s")

    print(f"noop 墙钟={text['wall']:.2f}s  pch_built={text['pch_built']}  "
          f"rebuilt={text['rebuilt']}")
    if "--json" in sys.argv:
        i = sys.argv.index("--json")
        path = sys.argv[i + 1] if i + 1 < len(sys.argv) else "incr_gate.json"
        Path(path).write_text(json.dumps(text, ensure_ascii=False, indent=1), encoding="utf-8")
    if failures:
        for f in failures:
            print("  ✗", f)
        return 1
    print("  ✓ 增量门禁通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
