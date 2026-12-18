#!/usr/bin/env python3
"""**构建新鲜度自检**：确认你改的源码真的编进了产物。

## 为什么需要它（这条代价最高）

2026-12-17 实测：删掉某个 `.o` 后 `st build` 仍报「重编 0 / 对象复用 16」，
`--no-build` 的测试照旧通过、截图照旧正常——而**产物里根本没有新符号**。
表现是"我明明改了、验证也过了、功能就是没有"。前后约 4 轮验证全部作废。

台账（`.meta`）里记录的哈希与源文件内容**一致**，只是 `.o` 已经不在了。
也就是说：**"台账说有" 不等于 "产物里有"**。

## 用法

    py -3 tools/check_build_freshness.py <可执行文件> <源码文件> [源码文件...]

从每个源码里挑一个字符串字面量（含中文的优先——它们几乎不可能被优化掉，
且不会出现在标准库里），在可执行文件里搜。搜不到 → 退出码 1，
并提示先跑 `st build <target> --force`。

## 局限

* 依赖该字面量**留在产物里**。含中文的 UI 文案几乎总在；
  纯 ASCII 短串可能被合并/去掉，所以脚本会优先挑中文串。
* 它回答的是"这个文件的改动进产物了吗"，不是"逻辑对不对"。
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

# 去掉 // 行注释与 /* */ 块注释（不追求完整词法分析：
# 目标只是别把注释里的句子当探针——第一版就是这么假红的）。
_LINE_COMMENT = re.compile(r"//[^\n]*")
_BLOCK_COMMENT = re.compile(r"/\*.*?\*/", re.S)


def strip_comments(source: str) -> str:
    return _LINE_COMMENT.sub("", _BLOCK_COMMENT.sub("", source))


def probe_for(path: Path) -> tuple[bytes, str]:
    """挑探针：优先「含中文的字符串字面量」，其次「蛇形标识串」，最后函数名。"""
    source = strip_comments(path.read_text(encoding="utf-8", errors="ignore"))
    literals = re.findall(r'"([^"\\\n]{4,})"', source)

    # 含中文的最可靠（不会被标准库或别的文件里重复出现）
    for text in sorted(literals, key=len, reverse=True):
        if re.search(r"[\u4e00-\u9fff]", text):
            return text.encode("utf-8"), text

    # 属性名/动作名这类：蛇形且够长
    for text in sorted(literals, key=len, reverse=True):
        if re.fullmatch(r"[a-z][a-z0-9_]{6,}", text):
            return text.encode("utf-8"), text

    # 退回函数名（可能被内联/改名，弱信号）
    match = re.search(r"\b(\w{8,})::(\w{6,})\s*\(", source)
    if match:
        return match.group(2).encode(), f"{match.group(2)} (weak)"
    return b"", ""


def main(argv: list[str]) -> int:
    if len(argv) < 3:
        print(__doc__)
        return 2

    binary = Path(argv[1])
    if not binary.is_file():
        print(f"产物不存在：{binary}")
        return 2
    blob = binary.read_bytes()

    failures = 0
    for raw in argv[2:]:
        path = Path(raw)
        if not path.is_file():
            print(f"源码不存在：{path}")
            failures += 1
            continue
        probe, label = probe_for(path)
        if not probe:
            print(f"?    {path.name}: 取不到探针（跳过）")
            continue
        weak = "(weak)" in label
        if probe in blob:
            print(f"OK   {path.name}: 产物含 {label!r}")
        elif weak:
            # 弱信号（函数名/类名）会被内联或改名，搜不到**不能证明**没编进去。
            # 这种情况只提示，不判失败——否则工具自己制造假红，没人会再用它。
            print(f"?    {path.name}: 弱探针搜不到（可能被内联/改名，不判失败）")
        else:
            print(f"FAIL {path.name}: 产物不含 {label!r} —— 改动没编进去")
            failures += 1

    if failures:
        print()
        print("修复：`st build <target> --force`（全量重编）。")
        print("增量构建对**缺失的 .o** 会误报「对象复用」，这是已知缺陷。")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
