#!/usr/bin/env python3
"""盘点：用了标准库的类型/函数，但没 include 对应头的源文件。

## 为什么这件事必须自动化（2026-11-29）

三处真实缺陷（theme_picker.cpp / detail_cache.cpp / detail_cache.hpp 缺
`<format>` `<optional>`）平时**编得过**——因为 PCH 或别的头间接把它们带进来了。
只有"不吃 PCH 的独立编译"才会暴露，而那类用例默认是 slow（不跑）。

于是缺陷藏在"看起来一切正常"的状态里，代价是：**换个构建配置就炸**，
而报错点（某个 std::format 不是 std 成员）在别人看来毫无征兆。

本脚本是**静态**盘底：不编译、不吃 PCH，靠文本匹配找出"用了却没 include"。
它故意做得偏保守（宁可少报，不误报），因为误报会让人不再信任它。

## 用法

    python3 tools/std_include_audit.py            # 只列清单
    python3 tools/std_include_audit.py --fix      # 顺带补上 include
    python3 tools/std_include_audit.py --check    # CI 用：有缺口就退出 1

退出码：--check 模式下 0 = 无缺口 / 1 = 有缺口；其它模式恒 0（除内部错误）。
"""

from __future__ import annotations

import argparse
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent

# ── 规则表 ────────────────────────────────────────────────────────────────
#
# 每条：`需要的头` → `触发它的用法正则`。
#
# 规则只收**确定属于该头**的符号（`std::format` / `std::optional` 这种唯一归属），
# 不收"多个头都提供"的（如 `std::move` 在 <utility>，但 <algorithm> 也常带）——
# 那类误报率高，宁可漏。
RULES: list[tuple[str, str]] = [
    # ── 只收"符号唯一归属、缺了就一定编不过"的头 ──
    #
    # ## 为什么白名单这么短（2026-11-29 第一版教训）
    #
    # 第一版把 `<vector>` `<string>` `<cstdint>` `<utility>` 这些也收进来了，结果
    # 扫出 1047 个文件 / 2656 处——几乎全是**误报**。原因：这些头里的符号
    # （`std::size_t`、`std::move`、`std::string`）由**大量其他头**间接提供
    # （`<vector>` 就带 `<utility>`，任何容器都带 `<cstddef>`），实际永远不会缺。
    #
    # 而误报的代价是致命的：一个天天喊假警报的工具，两天后所有人都会 -w 掉它。
    # 所以现在只留"唯一归属"的：`std::format` 只在 `<format>`，`std::optional`
    # 只在 `<optional>`，`std::span` 只在 `<span>`——这类缺了必然编不过。
    #
    # 本轮三个真实缺陷（theme_picker/detail_cache 缺 `<format>`、detail_cache.hpp
    # 缺 `<optional>`）全部落在下面这份短名单里，说明收窄没有丢失真实检出。
    ("<format>", r"\bstd::format\b|\bstd::format_to\b|\bstd::vformat\b|\bstd::formatter\b"
                 r"|\bstd::make_format_args\b"),
    ("<optional>", r"\bstd::optional\b|\bstd::nullopt\b|\bstd::make_optional\b"),
    ("<variant>", r"\bstd::variant\b|\bstd::get_if\b|\bstd::visit\b|\bstd::monostate\b"),
    ("<expected>", r"\bstd::expected\b|\bstd::unexpected\b"),
    ("<print>", r"\bstd::print\b|\bstd::println\b"),
    ("<bit>", r"\bstd::bit_cast\b|\bstd::popcount\b|\bstd::countl_zero\b|\bstd::endian\b"),
    ("<charconv>", r"\bstd::from_chars\b|\bstd::to_chars\b"),
    ("<filesystem>", r"\bstd::filesystem\b"),
    ("<regex>", r"\bstd::regex\b|\bstd::smatch\b|\bstd::regex_search\b|\bstd::regex_match\b"),
    ("<random>", r"\bstd::mt19937\b|\bstd::random_device\b"
                 r"|\bstd::uniform_int_distribution\b|\bstd::uniform_real_distribution\b"),
    ("<sstream>", r"\bstd::ostringstream\b|\bstd::istringstream\b|\bstd::stringstream\b"),
    ("<bitset>", r"\bstd::bitset\b"),
]

# 不检查的目录（第三方、生成物、构建产物）
SKIP_DIRS = {"build", "third_party", "vendor", "node_modules", ".git", ".st",
             "packages", "dist", "external"}

# 本仓库约定的"总入口"头：它们**就是要**集中转出标准库头，自身缺 include 不算缺陷。
# （`prelude`/`common` 这类名字；按需扩充）
UMBRELLA_HINTS = ("prelude", "common.hpp", "pch")

INCLUDE_RE = re.compile(r"^\s*#\s*include\s*[<\"]", re.M)
INCLUDE_LINE_RE = re.compile(r"^\s*#\s*include\s*([<\"])([^>\"]+)[>\"]", re.M)


def strip_comments_and_strings(text: str) -> str:
    """去掉注释与字符串字面量，保留**行结构**（换行不删）。

    ## 为什么要自己写（而不是用现成的 lexer）

    只需要"注释与字符串里的名字不算使用"这一条，不需要完整 C++ 词法。自写可控。

    ## 原始字符串判定为什么不用 `text[i-1] == "R"`（2026-11-29 的真实 bug）

    第一版用"前一个字符是 R"判定原始字符串 `R"(...)"`。结果 `st::ui::timeline`
    这类名字里的 `r` 之后若紧跟 `"`… 更常见的是 **`R"` 出现在标识符内部**
    （如 `EXPR"` 之类的宏残片），就会把后续大段代码当成原始字符串吞掉。

    实测：`src/ui/graphics/timeline.cpp` 9253 字符被吞到只剩 375，导致整文件漏检——
    而"漏检"比"误报"更危险：它会让人以为已经干净了。

    现在改成**严格的词法边界判定**：`R` 前必须是"分界符"（行首 / 空白 /
    标点），且 `R` 后紧跟 `"` 与分隔符再 `(`。
    """
    out: list[str] = []
    i = 0
    n = len(text)

    def is_ident_char(ch: str) -> bool:
        return ch.isalnum() or ch == "_"

    while i < n:
        ch = text[i]
        # 行注释：删内容，保留换行（行结构不能丢）
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            while i < n and text[i] != "\n":
                i += 1
            continue
        # 块注释：删内容，但**保留其中的换行**（否则行号会漂）
        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            i += 2
            while i + 1 < n and not (text[i] == "*" and text[i + 1] == "/"):
                if text[i] == "\n":
                    out.append("\n")
                i += 1
            i += 2
            continue
        # 原始字符串 R"delim(...)delim"
        if ch == "R" and i + 1 < n and text[i + 1] == '"':
            prev_ok = i == 0 or not is_ident_char(text[i - 1])
            if prev_ok:
                j = i + 2
                delim = ""
                while j < n and text[j] != "(" and len(delim) <= 16:
                    delim += text[j]
                    j += 1
                if j < n and text[j] == "(":
                    closing = ")" + delim + '"'
                    k = text.find(closing, j + 1)
                    if k >= 0:
                        # 原始字符串内部的换行保留（行号要对得上）
                        out.append("" .join("\n" if c == "\n" else "" for c in text[i:k + len(closing)]))
                        i = k + len(closing)
                        continue
        # 普通字符串 / 字符字面量
        if ch in ('"', "'"):
            quote = ch
            i += 1
            while i < n:
                if text[i] == "\\":
                    i += 2
                    continue
                if text[i] == "\n":   # 未闭合（坏代码）：不越行
                    break
                if text[i] == quote:
                    i += 1
                    break
                i += 1
            out.append('""')
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def included_headers(text: str) -> set[str]:
    return {m.group(2) for m in INCLUDE_LINE_RE.finditer(text)}


def has_include(headers: set[str], wanted: str) -> bool:
    """`wanted` 形如 `<format>`；`headers` 是 `#include` 里的裸名字。"""
    name = wanted.strip("<>")
    return name in headers


def audit_file(path: pathlib.Path) -> list[tuple[str, str]]:
    """返回 [(需要的头, 触发用法样例), ...]（去重按头）。"""
    try:
        raw = path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return []
    if any(hint in path.name for hint in UMBRELLA_HINTS):
        return []
    code = strip_comments_and_strings(raw)
    headers = included_headers(raw)
    missing: dict[str, str] = {}
    for header, pattern in RULES:
        if has_include(headers, header):
            continue
        match = re.search(pattern, code)
        if match:
            missing.setdefault(header, match.group(0))
    return sorted(missing.items())


def scan(roots: list[pathlib.Path]) -> list[tuple[pathlib.Path, list[tuple[str, str]]]]:
    findings: list[tuple[pathlib.Path, list[tuple[str, str]]]] = []
    for root in roots:
        for path in sorted(root.rglob("*")):
            if not path.is_file() or path.suffix not in (".cpp", ".hpp", ".cc", ".h"):
                continue
            if any(part in SKIP_DIRS for part in path.parts):
                continue
            missing = audit_file(path)
            if missing:
                findings.append((path, missing))
    return findings


def apply_fix(path: pathlib.Path, headers: list[str]) -> bool:
    """把缺的头插进 include 区。**只插入，且逐行保留原有行尾。**

    ## 两次踩坑换来的三条硬约束

    **① 不许改已有行（含行尾）**。第一版用 `read_text`/`write_text` 把 CRLF 转成
    LF，一个只加一行的文件在 diff 里显示 9690 行改动。

    **② 不许重排**。第二版把标准库 include 块整体排序，结果把 `platform_net.cpp`
    的 `#if defined(_WIN32)` 分支内 `<winsock2.h>` 挪进了 `#else` —— 破坏语义。

    **③ 不许"整个文件统一行尾"**。第三版按 `b"\r\n" in raw` 判定"这是 CRLF 文件"，
    但本仓有些文件是**混合行尾**（`director_bridge.cpp` 只有 4 行 CRLF、116 行 LF）。
    统一成 CRLF 又制造出全文件 diff。

    现在的做法：按行切分时**记录每行的行尾**，写回时逐行还原；新插入的行
    用相邻行的行尾。
    """
    raw = path.read_bytes()
    # 按"保留行尾"的方式切分：每项 = (内容, 行尾)
    parts = re.findall(r"[^\r\n]*(?:\r\n|\n|\r|$)", raw.decode("utf-8"))
    # 末尾会有一个空串（若文件以换行结尾），去掉
    if parts and parts[-1] == "":
        parts.pop()
    rows: list[tuple[str, str]] = []
    for chunk in parts:
        if chunk.endswith("\r\n"):
            rows.append((chunk[:-2], "\r\n"))
        elif chunk.endswith("\n"):
            rows.append((chunk[:-1], "\n"))
        elif chunk.endswith("\r"):
            rows.append((chunk[:-1], "\r"))
        else:
            rows.append((chunk, ""))

    text_lines = [content for content, _ in rows]
    existing = included_headers("\n".join(text_lines))
    wanted = [h for h in headers if h.strip("<>") not in existing]
    if not wanted:
        return False

    # 找"连续的标准库 include 块"
    block_end = -1
    started = False
    for index, line in enumerate(text_lines):
        stripped = line.strip()
        if re.match(r"^\s*#\s*include\s*<", line):
            started = True
            block_end = index
        elif started:
            if stripped == "" or stripped.startswith("//"):
                continue
            break
    if block_end < 0:
        return False

    # 条件编译安全阀：插入点处 #if 深度必须为 0
    depth = 0
    for index in range(block_end + 1):
        stripped = text_lines[index].strip()
        if re.match(r"^#\s*if", stripped):
            depth += 1
        elif re.match(r"^#\s*endif", stripped):
            depth = max(0, depth - 1)
    if depth != 0:
        return False

    # 新行沿用**插入点那一行**的行尾
    eol = rows[block_end][1] or "\n"
    new_rows = [(f"#include {h}", eol) for h in wanted]
    rows[block_end + 1:block_end + 1] = new_rows

    out = "".join(content + ending for content, ending in rows)
    path.write_bytes(out.encode("utf-8"))
    return True


def main() -> int:
    parser = argparse.ArgumentParser(description="盘点缺失的标准库 include")
    parser.add_argument("--fix", action="store_true", help="顺带补上 include")
    parser.add_argument("--check", action="store_true", help="有缺口就退出 1")
    parser.add_argument("--path", default=None, help="只查某个子目录")
    args = parser.parse_args()

    if args.path:
        # 只查指定子树：直接把它当根本身（早先写成 base/src 拼出 ROOT/src/src，恒为空）
        given = pathlib.Path(args.path)
        roots = [given if given.is_absolute() else ROOT / given]
        roots = [root for root in roots if root.is_dir()]
        if not roots:
            print(f"跳过：目录不存在 {args.path}")
            return 0
    else:
        roots = [ROOT / name for name in ("src", "include", "apps", "tests", "tools")]
        roots = [root for root in roots if root.is_dir()]
    findings = scan(roots)

    total = 0
    fixed = 0
    for path, missing in findings:
        rel = path.relative_to(ROOT)
        detail = "  ".join(f"{header}(因 `{usage}`)" for header, usage in missing)
        print(f"{rel}: {detail}")
        total += len(missing)
        if args.fix:
            if apply_fix(path, [header for header, _ in missing]):
                fixed += len(missing)

    print(f"\n扫描完毕：{len(findings)} 个文件有缺口，共 {total} 处")
    if args.fix:
        print(f"已补 {fixed} 处")
    if args.check and total > 0:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
