#!/usr/bin/env python3
"""把三方 C 库的源码**用命名空间包起来**，避免全局符号污染。

## 为什么不用 `extern "C"`

`extern "C"` 的名字在**所有命名空间里指向同一个实体**——命名空间只是个名字
查找的壳，符号仍是全局 C 符号。实测（本仓库 2026-12-04）：

    namespace a { extern "C" { void f(); } }
    namespace b { extern "C" { void f(); } }   // → conflicting C language linkage

所以正确形态是：**整份代码当 C++ 编，且不写 `extern "C"`**。符号被 mangle 成
`_ZN2st10tree_sitter...`，链接层面就不可能冲突；两个同名库可以共存（实测通过）。

## 它做什么

1. 读原始 `.h` / `.c` 文件；
2. 剥掉 `extern "C"` 的包裹（`#ifdef __cplusplus` 块里的那些）；
3. 把整份内容裹进 `namespace <目标命名空间> { ... }`；
4. 写出去（`.h` → 放在封装目录；`.c` 改后缀为 `.cpp`，因为要当 C++ 编）。

## 它**不做什么**

- 不改 C 语法。C 代码当 C++ 编有几处会报错（`void*` 隐式转换、指定初始化器顺序、
  复合字面量），这些**由上游/我们的一处 `-fpermissive` 或小补丁解决**，不做源码重写
  （重写上游会让「变更可追溯」失效）。

用法：
    python tools/gen_c_namespace_shim.py \\
        --input deps/tree-sitter/lib/src \\
        --output third_party_shims/tree_sitter/src \\
        --namespace st::tree_sitter
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

# `extern "C" {` / `extern "C"` 的两种写法都要能剥掉。
EXTERN_C_BLOCK = re.compile(r'extern\s+"C"\s*\{', re.MULTILINE)
EXTERN_C_SINGLE = re.compile(r'extern\s+"C"\s+(?=\w)', re.MULTILINE)

# `#ifdef __cplusplus` 包裹 extern "C" 的常见三段式：
#     #ifdef __cplusplus
#     extern "C" {
#     #endif
# 剥掉 extern "C" 之后这两个 #ifdef/#endif 就成了空壳，一并清掉更可读，
# 但**不清也正确**（空的条件编译块无害）——所以这里只处理 extern "C" 本身。
CPP_GUARD_OPEN = re.compile(r"^\s*#\s*ifdef\s+__cplusplus\s*$", re.MULTILINE)
CPP_GUARD_ELSE = re.compile(r"^\s*#\s*else\s*$", re.MULTILINE)
CPP_GUARD_END = re.compile(r"^\s*#\s*endif\b.*$", re.MULTILINE)


def strip_extern_c(text: str) -> tuple[str, int]:
    """剥掉 `extern "C"` 包裹，返回（新文本, 剥掉的个数）。

    只剥**包裹头**，不处理与之配对的 `}`——因为把整份内容裹进命名空间后，
    那个 `}` 会变成命名空间的收尾，多一个就语法错误。

    做法：把 `extern "C" {` 换成空，并记住需要丢弃配对的 `}`。
    为简单且安全，改用**整块替换**：`extern "C" { ... }` → `...`（配平扫描）。
    """
    out = []
    index = 0
    removed = 0
    while True:
        match = EXTERN_C_BLOCK.search(text, index)
        if match is None:
            out.append(text[index:])
            break
        out.append(text[index : match.start()])
        # 从 `{` 开始配平，找到配对的 `}`
        depth = 0
        cursor = match.end() - 1        # 指向 `{`
        while cursor < len(text):
            if text[cursor] == "{":
                depth += 1
            elif text[cursor] == "}":
                depth -= 1
                if depth == 0:
                    break
            cursor += 1
        out.append(text[match.end() : cursor])   # 块内内容
        index = cursor + 1                        # 跳过配对的 `}`
        removed += 1
    stripped = "".join(out)
    # 剩下的单行形态（`extern "C" int foo(void);`）
    stripped, singles = EXTERN_C_SINGLE.subn("", stripped)
    stripped = drop_empty_cplusplus_guards(stripped)
    return stripped, removed + singles


def drop_empty_cplusplus_guards(text: str) -> str:
    """清掉被剥空的 `#ifdef __cplusplus` / `#endif` 对。

    剥掉 `extern "C" { ... }` 后，常见的三段式只剩：

        #ifdef __cplusplus
        <空>
        #endif

    语法上无害（空条件块），但读起来像“这里本来有东西”——
    会让人怀疑生成器漏了内容。连**内部只有空白**的那一对一并删。
    """
    pattern = re.compile(
        r"^\s*#\s*ifdef\s+__cplusplus\s*\n(?:\s*\n)*\s*#\s*endif\b[^\n]*\n",
        re.MULTILINE,
    )
    previous = None
    while previous != text:
        previous = text
        text = pattern.sub("", text)
    return text


def wrap_namespace(text: str, namespace: str) -> str:
    """把整份内容裹进命名空间，并加一行来源说明。

    ## 关键：`#include` 必须留在命名空间**外**

    第一版把整个文件（含 `#include <stdlib.h>`）都裹进了命名空间，实测直接炸：

        error: 'abs' has not been declared in '::'
        error: 'div_t' has not been declared in '::'

    原因：系统头里的 `abs`/`div_t` 会被拉进 `st::xxx` 命名空间，而标准库的
    `cstdlib` 写的是 `using ::abs;`（找全局）。

    所以：**先聚所有 `#include` 行到命名空间之前，其余内容再裹**。
    我们自己的头（`#include "x.h"`）同理——它们也被一起包装过，
    在命名空间外用引号 include 照样能找到（路径相对于输出目录）。
    """
    lines = text.splitlines()
    includes: list[str] = []
    body: list[str] = []
    for line in lines:
        # `#include` 与 `#include_next` 都要提出来；条件编译包裹的 include
        # （`#ifdef _WIN32` → `#include <windows.h>`）也一并提到最前面——
        # 系统头本身不关心在哪个命名空间，提前 include 是安全的。
        if re.match(r"\s*#\s*include\b", line):
            includes.append(line.strip())
        else:
            body.append(line)
    header = (
        "// ⚠ 本文件由 `tools/gen_c_namespace_shim.py` 生成，**不要手改**。\n"
        "//\n"
        f"// 用途：把三方 C 库的代码包进 `{namespace}`，避免其全局符号污染。\n"
        "// 生成方式：剥掉 `extern \"C\"`（它会让命名空间失效），整份裹进命名空间，\n"
        "// 并按 C++ 编译（符号因此被 mangle，链接期不会与其它库冲突）。\n"
        "// 上游更新时重跑生成器即可，不需要人工维护转换代码。\n"
        "\n"
    )
    include_block = "\n".join(includes)
    if include_block:
        include_block += "\n\n"
    return (
        f"{header}{include_block}"
        f"namespace {namespace} {{\n\n{chr(10).join(body).strip()}\n\n}}  // namespace {namespace}\n"
    )


def process(source: Path, destination: Path, namespace: str, suffix: str) -> bool:
    try:
        text = source.read_text(encoding="utf-8", errors="replace")
    except OSError as error:
        print(f"  读失败 {source}: {error}", file=sys.stderr)
        return False

    stripped, removed = strip_extern_c(text)
    wrapped = wrap_namespace(stripped, namespace)

    destination.parent.mkdir(parents=True, exist_ok=True)
    destination.write_text(wrapped, encoding="utf-8", newline="\n")
    print(f"  {source.name} → {destination.name}（剥掉 {removed} 处 extern \"C\"）")
    return True


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--input", required=True, help="原始源码目录")
    parser.add_argument("--output", required=True, help="封装输出目录")
    parser.add_argument("--namespace", required=True, help="目标命名空间（如 st::tree_sitter）")
    parser.add_argument("--include", default="*.h,*.c", help="要处理的文件 glob（逗号分隔）")
    args = parser.parse_args()

    source_root = Path(args.input)
    output_root = Path(args.output)
    if not source_root.is_dir():
        print(f"输入目录不存在：{source_root}", file=sys.stderr)
        return 1

    patterns = [item.strip() for item in args.include.split(",") if item.strip()]
    files: list[Path] = []
    for pattern in patterns:
        files.extend(sorted(source_root.rglob(pattern)))
    # 去重（多个 glob 可能命中同一文件）
    files = sorted({path.resolve() for path in files})

    if not files:
        print(f"没有匹配到文件（glob: {args.include}）", file=sys.stderr)
        return 1

    print(f"包装 {len(files)} 个文件到 namespace {args.namespace}")
    ok = 0
    for source in files:
        relative = source.relative_to(source_root)
        # `.c` 改名为 `.cpp`：要当 C++ 编，扩展名必须一致，
        # 否则构建系统会按 C 规则调编译器（`extern "C"` 就白剥了）。
        name = relative.name
        if name.endswith(".c"):
            name = name[:-2] + ".cpp"
        if not process(source, output_root / relative.parent / name, args.namespace, name):
            continue
        ok += 1

    print(f"完成：{ok}/{len(files)}")
    return 0 if ok == len(files) else 1


if __name__ == "__main__":
    sys.exit(main())
