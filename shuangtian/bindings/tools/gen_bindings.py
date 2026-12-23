#!/usr/bin/env python3
"""绑定生成器：从 `st_c.h` 生成六种语言的 FFI 声明。

## 为什么需要它

手工维护 6 语言 × 54 个函数 = 324 个绑定点。加一个 C 函数要改 6 处，
漏一处的症状是"某门语言某个功能莫名其妙不可用"——最难查的那类。

## 设计边界（明确不做什么）

| 生成 | 不生成 |
|---|---|
| FFI 原始声明（extern / DllImport / cgo / koffi / FFM / Rust extern） | 惯用封装（App/Element 的手写部分，语言习惯差异大） |
| 常量与错误码 | 组件类（84 个 × 1830 属性，违反"加组件不改 ABI"） |
| `.def` 导出表 | 业务示例 |

**实测依据**：`PropertyDesc`（强类型 schema）只有 44/84 组件有，
所以"按 schema 生成组件类"只能覆盖一半，不值得做。

## 解析策略：不引入 libclang

`st_c.h` 是我们自己写的，格式受控——用正则 + 约定即可。
若将来头文件复杂化（出现宏展开、多行签名嵌套），再上 libclang 不迟。
现在上 libclang 等于为"可能永远不发生的复杂度"付构建依赖。

## 用法

    python tools/gen_bindings.py --check          # 只检查：生成结果与已有文件是否一致
    python tools/gen_bindings.py --write          # 覆盖写入（绑定层 FFI 段）
    python tools/gen_bindings.py --emit-def       # 生成 src/c/st_c_exports.def
"""

from __future__ import annotations

import argparse
import re
import sys
from dataclasses import dataclass, field
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
HEADER = REPO / "include" / "st" / "c" / "st_c.h"
DEF_FILE = REPO / "src" / "c" / "st_c_exports.def"


# ══════════════════════════════════════════════════════════════════════════════
# 解析 st_c.h
# ══════════════════════════════════════════════════════════════════════════════


@dataclass
class CType:
    """一个 C 类型。`pointer` 表示是否为指针（void* / const char*）。"""

    base: str            # "int" / "void" / "char" / "st_app" / "st_element"
    is_pointer: bool = False
    is_const: bool = False

    def canonical(self) -> str:
        return f"{self.base}{'*' if self.is_pointer else ''}"


@dataclass
class Param:
    name: str
    ctype: CType


@dataclass
class Function:
    name: str
    return_type: CType
    params: list[Param] = field(default_factory=list)
    group: str = ""      # 所属分组（从注释里的 `── xxx ──` 推断，用于文档组织）

    def arity(self) -> int:
        return len(self.params)


@dataclass
class ErrorCode:
    name: str    # ST_OK
    value: int


TYPE_PATTERNS = [
    # (正则, 基础类型, 是否指针, 是否 const)
    #
    # ⚠ 顺序有意义：带 `*` 的模式必须在无 `*` 的模式**之前**，否则
    # `const char*` 会被 `char` 那条先吃掉（把指针误判成值）。
    (r"const\s+char\s*\*", "char", True, True),
    (r"char\s*\*", "char", True, False),
    (r"void\s*\*", "void", True, False),
    # 函数指针：`st_callback_fn` 是 typedef 出来的，在参数位置不带 `*`
    #（真实声明是 `typedef const char* (*st_callback_fn)(...)`）。
    # 把它当成一个“指针型不透明值”：跨语言侧就是函数地址。
    (r"\bst_callback_fn\b", "callback", False, False),
    # `st_app` / `st_element` 本身就是**不透明指针的 typedef**
    #（`typedef struct st_app_t* st_app;`）——所以按指针类型处理。
    # 踩过的坑：把它们当值类型，于是 `st_app_set_callback(st_app app, …)` 里的
    # `st_app` 参数找不到映射，整个生成器崩在 KeyError 上。
    (r"\bst_app_t\s*\*", "st_app", True, False),
    (r"\bst_element_t\s*\*", "st_element", True, False),
    (r"\bst_app\b", "st_app", True, False),
    (r"\bst_element\b", "st_element", True, False),
    (r"\bint\b", "int", False, False),
    (r"\bvoid\b", "void", False, False),
]


def parse_type(text: str) -> CType | None:
    text = text.strip()
    for pattern, base, is_pointer, is_const in TYPE_PATTERNS:
        if re.fullmatch(pattern, text):
            return CType(base, is_pointer, is_const)
    return None


def strip_comments(text: str) -> str:
    """去掉注释**与预处理行**。

    为什么也要去掉 `#` 行：头文件第一条函数声明前面跟着
    `#pragma once` / `#include <stdint.h>` / `#ifdef __cplusplus` / `extern "C" {`，
    按分号切句时它们全被粘在那条声明前方（只有分号才分隔），
    于是整条**匹配失败**。实测后果：`st_version` 被静默漏掉 →
    生成的 .def 少了它 → DLL 不导出 → Python 报
    `AttributeError: function 'st_version' not found`。
    """
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    # 预处理行（#pragma / #include / #ifdef / #endif …）
    text = re.sub(r"^[ \t]*#.*$", "", text, flags=re.M)
    # `extern "C" {` 块标记（后面那个 `}` 留着无妨，它不会构成以 st_ 开头的语句）
    text = re.sub(r'extern\s+"C"\s*\{', "", text)
    return text


def parse_header(path: Path) -> tuple[list[Function], list[ErrorCode]]:
    source = path.read_text(encoding="utf-8")

    # ── 错误码 enum ──
    errors: list[ErrorCode] = []
    for match in re.finditer(r"^\s*(ST_[A-Z_]+)\s*=\s*(-?\d+)", source, re.M):
        errors.append(ErrorCode(match.group(1), int(match.group(2))))

    # ── 函数声明：匹配 `返回类型 名字(参数);`，跨行 ──
    clean = strip_comments(source)
    functions: list[Function] = []

    # 先按分号切语句（头文件里没有函数体，所以分号即声明结束）
    for statement in clean.split(";"):
        statement = " ".join(statement.split())
        if "(" not in statement or ")" not in statement:
            continue
        # 只认 st_ 开头的函数（其余是 typedef / struct / extern "C" 块）。
        #
        # 正则的难点：返回类型可能含空格（`const char*`）也可能不含（`int`），
        # 而且 `*` 与函数名之间可能没有空格（`const char* st_version`）。
        #
        # 尝试过的错写法（两个都是真踩过的）：
        #   ① 要求 `ret` 后必须有空白 → 所有指针返回值的函数被漏掉；
        #   ② 用 `(?:\s+[A-Za-z_]\w*)*` 让类型可重复 → 贪婪跨过函数名边界，
        #      把 `void st_app_request_quit` 切成 ret=`void st_app_reque` + name=`st_quit`，
        #      于是该函数被静默丢弃。
        #
        # 正解：函数名用 `st_[a-z0-9_]+` 且**左侧用惰性匹配 + 末尾只允许一个 `*`**，
        # 靠 “名字必须以 `st_` 开头 + 后面紧跟 `(`” 这两个约束定界。
        match = re.match(
            r"^(?P<ret>.+?\**)\s*(?P<name>st_[a-z0-9_]+)\s*\((?P<params>.*)\)$",
            statement,
        )
        if not match:
            continue

        return_type = parse_type(match.group("ret"))
        if return_type is None:
            continue

        params: list[Param] = []
        raw_params = match.group("params").strip()
        if raw_params and raw_params != "void":
            for piece in raw_params.split(","):
                piece = piece.strip()
                # 参数形如 `int cap` / `const char* id_utf8`
                param_match = re.match(r"^(?P<type>.+?)\s+(?P<name>[A-Za-z_][A-Za-z0-9_]*)$", piece)
                if not param_match:
                    continue
                param_type = parse_type(param_match.group("type"))
                if param_type is None:
                    continue
                params.append(Param(param_match.group("name"), param_type))

        functions.append(Function(match.group("name"), return_type, params))

    # 去重（同一函数可能被两次正则都命中）
    seen: set[str] = set()
    unique: list[Function] = []
    for fn in functions:
        if fn.name in seen:
            continue
        seen.add(fn.name)
        unique.append(fn)

    # 按头文件出现顺序排序（保序，便于人工核对）
    order = {fn.name: source.index(fn.name) for fn in unique}
    unique.sort(key=lambda f: order[f.name])
    return unique, errors


# ══════════════════════════════════════════════════════════════════════════════
# 各语言类型映射
# ══════════════════════════════════════════════════════════════════════════════


def c_decl(fn: Function) -> str:
    ret = format_c_type(fn.return_type)
    params = ", ".join(f"{format_c_type(p.ctype)} {p.name}" for p in fn.params) or "void"
    return f"{ret} {fn.name}({params})"


def format_c_type(t: CType) -> str:
    if t.is_pointer:
        prefix = "const " if t.is_const else ""
        base = {"void": "void", "char": "char"}.get(t.base, t.base)
        return f"{prefix}{base}*"
    return t.base


# ── Python ctypes ──

PY_TYPES = {
    ("char", True, True): "S",
    ("char", True, False): "S",
    ("void", True, False): "P",
    ("st_app", True, False): "P",
    ("st_element", True, False): "P",
    ("int", False, False): "I",
    ("void", False, False): "None",
    # 函数指针：ctypes 里真正的类型是 CFUNCTYPE 实例，但 argtypes 声明用 c_void_p
    # 占位即可（真正的 CFUNCTYPE 由封装层自己设）。
    ("callback", False, False): "P",
}


def python_signature(fn: Function) -> str:
    ret = PY_TYPES[(fn.return_type.base, fn.return_type.is_pointer, fn.return_type.is_const)]
    args = ", ".join(
        PY_TYPES[(p.ctype.base, p.ctype.is_pointer, p.ctype.is_const)] for p in fn.params
    )
    return f'_sig("{fn.name}", {ret}, [{args}])'


# ── C# DllImport ──

CS_TYPES = {
    ("char", True, True): 'string',
    ("char", True, False): 'string',
    ("void", True, False): "IntPtr",
    ("st_app", True, False): "IntPtr",
    ("st_element", True, False): "IntPtr",
    ("int", False, False): "int",
    ("void", False, False): "void",
    # 函数指针在 C# 侧用一个同签名的 delegate 类型（在 Native.cs 里定义）
    ("callback", False, False): "IntPtr",
}


# C# 关键字：参数名撞上时必须加 @ 前缀，否则编译报
# "应输入标识符；out 是关键字"（实测：st_app_callbacks_list 的参数就叫 out）。
CSHARP_KEYWORDS = {
    "abstract", "as", "base", "bool", "break", "byte", "case", "catch", "char",
    "checked", "class", "const", "continue", "decimal", "default", "delegate",
    "do", "double", "else", "enum", "event", "explicit", "extern", "false",
    "finally", "fixed", "float", "for", "foreach", "goto", "if", "implicit",
    "in", "int", "interface", "internal", "is", "lock", "long", "namespace",
    "new", "null", "object", "operator", "out", "override", "params", "private",
    "protected", "public", "readonly", "ref", "return", "sbyte", "sealed",
    "short", "sizeof", "stackalloc", "static", "string", "struct", "switch",
    "this", "throw", "true", "try", "typeof", "uint", "ulong", "unchecked",
    "unsafe", "ushort", "using", "virtual", "void", "volatile", "while",
}


def csharp_name(name: str) -> str:
    """参数名撞 C# 关键字时加 @ 前缀（@out 是合法标识符，绑定层不关心名字）。"""
    return "@" + name if name in CSHARP_KEYWORDS else name


def csharp_decl(fn: Function) -> str:
    ret = CS_TYPES[(fn.return_type.base, fn.return_type.is_pointer, fn.return_type.is_const)]
    parts = []
    for p in fn.params:
        cs = CS_TYPES[(p.ctype.base, p.ctype.is_pointer, p.ctype.is_const)]
        if cs == "string":
            parts.append(f'[MarshalAs(UnmanagedType.LPUTF8Str)] string {csharp_name(p.name)}')
        else:
            parts.append(f"{cs} {csharp_name(p.name)}")
    args = ", ".join(parts)
    return (
        f"        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]\n"
        f"        internal static extern {ret} {fn.name}({args});"
    )


# ── Node koffi ──

KOFFI_TYPES = {
    ("char", True, True): "const char*",
    ("char", True, False): "char*",
    ("void", True, False): "void*",
    ("st_app", True, False): "void*",
    ("st_element", True, False): "void*",
    ("int", False, False): "int",
    ("void", False, False): "void",
    ("callback", False, False): "void*",
}


def node_decl(fn: Function) -> str:
    """生成 koffi 签名。

    ⚠ `st_callback_fn` 参数必须原样写成 **`st_callback_fn*`**，不能套查表：

        - 查表会把 base="callback" 映射成某个标量类型（早先落成 `void*`），
          于是 `st_app_set_callback` 的第三个参数成了 void*；
        - koffi 侧传函数进去会报 `TypeError: Cannot pass function to type void *`
          ——报错指向调用点，看不出是声明生成错了。

    `st_callback_fn` 是 ffi.js 里用 `koffi.proto(...)` 注册的命名类型，
    签名里引用它要带 `*`（不带会报 `Type st_callback_fn cannot be used as a parameter`）。
    """
    ret = KOFFI_TYPES[(fn.return_type.base, fn.return_type.is_pointer, fn.return_type.is_const)]
    params = ", ".join(
        "st_callback_fn* " + p.name if p.ctype.base == "callback"
        else f"{KOFFI_TYPES[(p.ctype.base, p.ctype.is_pointer, p.ctype.is_const)]} {p.name}"
        for p in fn.params
    )
    return f"  {fn.name}: bind('{fn.name}', '{ret} {fn.name}({params})'),"


# ── Go cgo ──

GO_CALL_CAST = {
    "int": "C.int",
    "void": "C.int",
    "st_app": "C.st_app",
    "st_element": "C.st_element",
    "char": "C.st_element",
}


def go_decl(fn: Function) -> str:
    """Go 侧的声明只需要名字（cgo 直接可调 C.xxx），这里生成注释清单。"""
    params = ", ".join(f"{format_c_type(p.ctype)} {p.name}" for p in fn.params) or "void"
    return f"//   C.{fn.name}({params}) -> {format_c_type(fn.return_type)}"


# ── Rust extern "C" ──

RUST_TYPES = {
    ("char", True, True): "*const c_char",
    ("char", True, False): "*mut c_char",
    ("void", True, False): "*mut c_void",
    ("st_app", True, False): "st_app",
    ("st_element", True, False): "st_element",
    ("int", False, False): "c_int",
    ("void", False, False): "()",
    ("callback", False, False): "st_callback_fn",
}


def rust_decl(fn: Function) -> str:
    ret = RUST_TYPES[(fn.return_type.base, fn.return_type.is_pointer, fn.return_type.is_const)]
    params = ", ".join(
        f"{p.name}: {RUST_TYPES[(p.ctype.base, p.ctype.is_pointer, p.ctype.is_const)]}"
        for p in fn.params
    )
    return f"    pub fn {fn.name}({params}) -> {ret};"


# ── Java FFM ──

def java_descriptor(fn: Function) -> str:
    """生成 FFM 的 FunctionDescriptor 与 bind 调用。"""
    arg_layouts = []
    for p in fn.params:
        if p.ctype.is_pointer:
            arg_layouts.append("P")
        elif p.ctype.base == "int":
            arg_layouts.append("I")
    ret = "P" if fn.return_type.is_pointer else ("I" if fn.return_type.base == "int" else "V")
    descriptor = ", ".join(["P"] + arg_layouts) if arg_layouts else "P"
    if ret == "V":
        return f'    static final MethodHandle {fn.name} = bind("{fn.name}", FunctionDescriptor.ofVoid({descriptor}));'
    return f'    static final MethodHandle {fn.name} = bind("{fn.name}", FunctionDescriptor.of({ret}, {descriptor}));'


# ══════════════════════════════════════════════════════════════════════════════
# .def 导出表
# ══════════════════════════════════════════════════════════════════════════════


def emit_def(functions: list[Function]) -> str:
    lines = ["LIBRARY st_c", "EXPORTS"]
    for fn in sorted(functions, key=lambda f: f.name):
        lines.append("    " + fn.name)
    return "\r\n".join(lines) + "\r\n"


# ══════════════════════════════════════════════════════════════════════════════
# 入口
# ══════════════════════════════════════════════════════════════════════════════



# ── `--sync`：就地更新各语言 FFI 文件里的声明块 ─────────────────────────
#
# 标记用注释，因为三种语言（C#/JS/Java/C++）都是 // 或 /* */ 系；
# Rust 用 //，Python 用 #。各语言各自的标记串定义在下面。

# 路径相对 REPO（shuangtian/ 根），绑定在 bindings/ 下。
#
# ⚠ 只有 Python 与 Node 两个纳入自动同步。其余四个**刻意排除**，各有实测原因：
#
#   C#    `Native.cs`      手写版把零参函数（st_version / st_abi_version）
#                          与带参函数分两处声明（为了复用同一个 DllImport 形式），
#                          生成器只发一份连续清单 → 同步后同一符号定义两次
#                          （CS0111），且 CallbackFn 委托类型也会丢。
#   Rust  `src/ffi.rs`     生成器产出的参数名 `fn` 是 Rust 关键字
#                          （`fn: st_callback_fn` 编译不过）；extern 块层级
#                          也与生成器假设不同，插入后撞重复定义（E0428）。
#   Java  `Shuangtian.java` 手写版把 MethodHandle 声明与 bind() 调用
#                          写在不同位置，生成器只发一种 → 同步后重复定义。
#   Go    没有独立声明层（cgo 直接 C.st_xxx），无从同步。
#
# 这四个文件仍需手改；但漏加函数不会静默——测试会以
# `function 'st_xxx' not found` 立刻暴露。
SYNC_TARGETS = [
    # (语言, 相对路径, 起始标记, 结束标记)
    ("python", "bindings/python/shuangtian/_ffi.py", "# <st-abi:begin>", "# <st-abi:end>"),
    ("node", "bindings/node/ffi.js", "// <st-abi:begin>", "// <st-abi:end>"),
]


def render_decls(language: str, functions: list[Function]) -> str:
    """按语言生成声明块正文（不含标记行）。"""
    lines: list[str] = []
    for fn in functions:
        if language == "python":
            lines.append(python_signature(fn))
        elif language == "csharp":
            lines.append(csharp_decl(fn))
        elif language == "node":
            lines.append(node_decl(fn))
        elif language == "rust":
            lines.append(rust_decl(fn))
        elif language == "java":
            lines.append(java_descriptor(fn))
    return "\n".join(lines)


def sync_one(language: str, rel_path: str, begin: str, end: str,
             functions: list[Function]) -> tuple[bool, str]:
    """就地更新一个文件。返回 (是否改动, 说明)。"""
    path = REPO / rel_path
    if not path.is_file():
        return False, f"  [SKIP] {rel_path}：文件不存在"

    source = path.read_text(encoding="utf-8")
    start = source.find(begin)
    finish = source.find(end)
    if start < 0 or finish < 0 or finish < start:
        return False, (f"  [SKIP] {rel_path}：没有 {begin} / {end} 标记\n"
                       f"         在声明块前后各加一行标记即可纳入同步")

    body_start = source.index("\n", start) + 1
    body = render_decls(language, functions)
    updated = source[:body_start] + body + "\n" + source[finish:]

    if updated == source:
        return False, f"  [OK]   {rel_path}：已是最新"

    path.write_text(updated, encoding="utf-8", newline="\n")
    return True, f"  [SYNC] {rel_path}：已更新"


def run_sync(functions: list[Function]) -> int:
    changed = 0
    skipped = 0
    for language, rel_path, begin, end in SYNC_TARGETS:
        did_change, message = sync_one(language, rel_path, begin, end, functions)
        print(message)
        if did_change:
            changed += 1
        elif "SKIP" in message:
            skipped += 1
    print(f"\n同步完成：改动 {changed} 个，跳过 {skipped} 个")
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="从 st_c.h 生成六语言 FFI 声明")
    parser.add_argument("--check", action="store_true", help="只检查 .def 是否与头文件一致")
    parser.add_argument("--emit-def", action="store_true", help="写 src/c/st_c_exports.def")
    parser.add_argument("--print", choices=["python", "csharp", "node", "rust", "java", "go", "def"],
                        help="打印某语言的声明")
    parser.add_argument("--sync", action="store_true",
                        help="把生成的声明就地替换进各语言 FFI 文件（只动标记之间的内容）")
    args = parser.parse_args(argv)

    if not HEADER.is_file():
        print(f"找不到头文件：{HEADER}", file=sys.stderr)
        return 1

    functions, errors = parse_header(HEADER)
    if not functions:
        print("解析不出任何函数——头文件格式变了？", file=sys.stderr)
        return 1

    print(f"解析 {HEADER.name}：{len(functions)} 个函数，{len(errors)} 个错误码")

    if args.check:
        expected = emit_def(functions)
        if not DEF_FILE.is_file():
            print(f"缺少 {DEF_FILE.relative_to(REPO)}——用 --emit-def 生成", file=sys.stderr)
            return 1
        actual = DEF_FILE.read_text(encoding="utf-8").replace("\r\n", "\n")
        if actual != expected.replace("\r\n", "\n"):
            print(f"{DEF_FILE.relative_to(REPO)} 与头文件不一致——用 --emit-def 重新生成",
                  file=sys.stderr)
            return 1
        print("导出表与头文件一致 ✓")
        return 0

    if args.emit_def:
        DEF_FILE.write_text(emit_def(functions), encoding="utf-8", newline="")
        print(f"已写入 {DEF_FILE.relative_to(REPO)}（{len(functions)} 个导出）")
        return 0

    if args.sync:
        return run_sync(functions)

    if args.print:
        if args.print == "def":
            print(emit_def(functions))
        elif args.print == "python":
            for fn in functions:
                print(python_signature(fn))
        elif args.print == "csharp":
            for fn in functions:
                print(csharp_decl(fn))
        elif args.print == "node":
            for fn in functions:
                print(node_decl(fn))
        elif args.print == "rust":
            for fn in functions:
                print(rust_decl(fn))
        elif args.print == "java":
            for fn in functions:
                print(java_descriptor(fn))
        elif args.print == "go":
            for fn in functions:
                print(go_decl(fn))
        return 0

    # 默认：打印摘要
    print("\n按返回类型分组：")
    by_return: dict[str, list[str]] = {}
    for fn in functions:
        by_return.setdefault(format_c_type(fn.return_type), []).append(fn.name)
    for ret, names in sorted(by_return.items()):
        print(f"  {ret:16s} {len(names):3d} 个")

    print("\n按参数个数：")
    by_arity: dict[int, int] = {}
    for fn in functions:
        by_arity[fn.arity()] = by_arity.get(fn.arity(), 0) + 1
    for arity in sorted(by_arity):
        print(f"  {arity} 参数: {by_arity[arity]} 个")

    print("\n错误码：")
    for error in errors:
        print(f"  {error.name:24s} = {error.value}")

    print("\n提示：--check 校验导出表；--print <lang> 打印某语言的 FFI 声明")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
