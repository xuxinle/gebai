#!/usr/bin/env python3
"""求 VSCode 主题的**真实生效值**（含 include 链与 TextMate 匹配语义）。

## 为什么需要它

给霜天的 `SyntaxPalette` 填"对齐 VSCode 某主题"的色值时，**只读主题 JSON 是不够的**，
实测踩过两次（详见 `src/ui/style/theme.cpp` 里 `Theme::light()` 的注释与
`tests/ui_syntax_palette_matches_vscode_test.cpp` 的用例头）：

1. **include 链**：`2026-light.json` 只覆盖了一部分，`number`/`operator`/`builtin`
   全在更底层的 `light_vs.json` 里；只读单文件会拿到"看起来像"但实际不生效的值。
2. **TextMate 匹配语义**：规则里的 scope 是**前缀**匹配
   （`keyword` 命中 `keyword.control.directive.include.cpp`），同一 scope 命中多条时
   取 **specificity 最高**的那条。把某个 scope 直接当"这个 token 的色"是错的——
   同一个 `keyword` scope 在不同语法里落到的规则经常不同。
   C++ 的 `#include` 打的是 `keyword.control.directive.include.cpp`，
   在 2026 链里命中 `keyword.control → #0550AE`，**不是**单文件里那条 `keyword → #CF222E`。

## 用法

    python3 tools/vscode_theme_truth.py                 # 自动找安装目录
    python3 tools/vscode_theme_truth.py <themes 目录>   # 显式指定
    python3 tools/vscode_theme_truth.py --c-check       # 额外校验 theme.cpp 是否一致

输出是一张表：token → scope → light/dark 生效色 → 命中的规则（供回溯）。
`--c-check` 会读 `src/ui/style/theme.cpp` 里 `Theme::light()/dark()` 的赋值，
逐项比对并在不一致时打印差值与退出码 1（可直接当 CI 护栏用）。

## 权威源在哪

VSCode 安装目录下（Windows 有版本号子目录）：

    <VSCode>/<版本哈希>/resources/app/extensions/theme-defaults/themes/

用安装目录里的那份，**不要用别处拷来的 JSON**——它们可能是不同版本
（实测：拷来的 `2026-light.json` 里 `keyword` 是 `#CF222E`，安装目录里同名文件
 是 `keyword, keyword.control → #0550AE`，两者渲染出来完全不是一回事）。
"""

import json
import os
import re
import sys

# —— 主题链里每一层的 token 类别 → 霜天字段 ——

# (霜天字段, VSCode scope, 人类可读说明)
#
# ⚠ 这里列的是**霜天真的会去取色的那个 scope**，不是"语法理论上会打的 scope"。
# 两者不一致时必须按霜天走（否则表对了、画面还是不对），并在下面注明差异。
CPP_TOKENS = [
    ("plain", "variable.other.cpp", "变量/正文默认"),
    ("keyword", "keyword.control.directive.include.cpp", "预处理指令 #include"),
    ("keyword", "storage.type.class.cpp", "class 关键字"),
    ("keyword", "keyword.other.namespace.cpp", "namespace 关键字"),
    ("keyword", "storage.type.modifier.access.control.cpp", "public:/private:"),
    ("keyword", "keyword.control.return.cpp", "return 等控制流"),
    # 指令**本身**（`#include` / `#define`）是 keyword.control.directive。
    # ⚠ 旧引擎是“整行 `Preprocessor`”，那时应取裸 `meta.preprocessor`
    # （亮色 #0000FF / 暗色 #569CD6）；现在引擎会**拆行**——`#`+指令名归
    # Preprocessor，行内其余部分（头文件名/宏名）走常规规则，
    # 所以 Preprocessor 这个色位现在只服务“指令本身” → 取 directive 那一档。
    ("preprocessor", "keyword.control.directive.define.cpp", "预处理指令 #define"),
    ("type", "entity.name.type.cpp", "类型名"),
    ("type", "entity.name.type.class.cpp", "类名"),
    ("function", "entity.name.function.cpp", "函数名"),
    ("string", "string.quoted.double.cpp", "普通字符串"),
    ("string", "string.quoted.other.lt-gt.include.cpp", "#include 头文件"),
    ("number", "constant.numeric.cpp", "数字"),
    ("comment", "comment.line.double-slash.cpp", "单行注释"),
    ("comment", "comment.block.cpp", "块注释"),
    ("operator_", "keyword.operator.assignment.cpp", "赋值 ="),
    ("operator_", "keyword.operator.arithmetic.cpp", "算术操作符"),
    ("punctuation", "punctuation.section.parens.begin.cpp", "括号 ("),
    ("punctuation", "punctuation.terminator.statement.cpp", "分号"),
    # 语言常量（true/nullptr）。⚠ `this` 在 VSCode 是 `variable.language.this`
    # （暗色 #79C0FF，与常量的 #569CD6 不同）；霜天把 `this` 归 Builtin，
    # 所以它拿到的是与 true/nullptr 同一档色——这是**有意的取舍**（不为一个词多开一档色位），
    # 差异只在暗色主题下可见。
    ("builtin", "constant.language.cpp", "true/nullptr"),
    # ⚠ `this` 在 VSCode 是 `variable.language.this`（亮色 #0550AE / 暗色 #79C0FF，
    # 比常量暗色那档亮），霜天已为它单开 `syntax.self` 色位。
    ("self", "variable.language.this.cpp", "this"),
]


def strip_comments(text):
    """去掉 JSONC 的注释（字符串内的 `//` 不能动）。"""
    out = []
    i = 0
    n = len(text)
    in_str = False
    esc = False
    while i < n:
        ch = text[i]
        if in_str:
            out.append(ch)
            if esc:
                esc = False
            elif ch == "\\":
                esc = True
            elif ch == '"':
                in_str = False
            i += 1
            continue
        if ch == '"':
            in_str = True
            out.append(ch)
            i += 1
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            while i < n and text[i] not in "\r\n":
                i += 1
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            i += 2
            while i + 1 < n and not (text[i] == "*" and text[i + 1] == "/"):
                i += 1
            i += 2
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def load_jsonc(path):
    text = open(path, encoding="utf-8-sig").read()
    text = strip_comments(text)
    text = re.sub(r",(\s*[}\]])", r"\1", text)   # 尾逗号
    return json.loads(text)


def chain(themes_dir, name):
    """返回从最底层到自身的文件序列（include 先展开）。"""
    data = load_jsonc(os.path.join(themes_dir, name))
    files = []
    include = data.get("include")
    if include:
        files.extend(chain(themes_dir, os.path.basename(include)))
    files.append((name, data))
    return files


def effective(themes_dir, name):
    """逐层合并：colors 按键覆盖，tokenColors 按文件顺序累加（后者优先）。"""
    colors = {}
    rules = []
    for filename, data in chain(themes_dir, name):
        colors.update(data.get("colors") or {})
        for entry in data.get("tokenColors") or []:
            scope = entry.get("scope")
            if isinstance(scope, str):
                selectors = [s.strip() for s in scope.split(",")]
            else:
                selectors = [s.strip() for s in (scope or [""])]
            rules.append((selectors, entry.get("settings") or {}, filename))
    return colors, rules


def resolve(scope, rules):
    """TextMate 语义求值，返回 (颜色, (命中选择器, 来源文件))。"""
    parts = scope.split(".")
    prefixes = [".".join(parts[: i + 1]) for i in range(len(parts))]
    best_color = None
    best_hit = None
    best_score = -1
    for selectors, settings, source in rules:
        color = settings.get("foreground")
        if color is None:
            continue
        for selector in selectors:
            tokens = selector.split()
            if not tokens:
                continue
            joined = ".".join(tokens)
            # 前缀匹配：选择器必须命中 scope 的某个前缀
            if not any(p == joined or p.startswith(joined + ".") for p in prefixes):
                continue
            # specificity：段数优先（祖先链越长越具体），同类取更长的名字
            score = len(tokens) * 1000 + len(joined)
            if score >= best_score:
                best_score = score
                best_color = color
                best_hit = (selector, source)
    return best_color, best_hit


def find_themes_dir(explicit=None):
    if explicit:
        return explicit
    candidates = []
    if os.name == "nt":
        local = os.environ.get("LOCALAPPDATA", "")
        for root in (local and os.path.join(local, "Programs", "Microsoft VS Code"),
                     os.environ.get("PROGRAMFILES", "") and
                     os.path.join(os.environ["PROGRAMFILES"], "Microsoft VS Code")):
            if not root or not os.path.isdir(root):
                continue
            # 带版本哈希子目录的情况
            for entry in os.listdir(root):
                candidates.append(os.path.join(root, entry, "resources", "app", "extensions",
                                               "theme-defaults", "themes"))
            candidates.append(os.path.join(root, "resources", "app", "extensions",
                                           "theme-defaults", "themes"))
    else:
        for root in ("/usr/share/code", "/usr/lib/code", "/opt/visual-studio-code",
                     "/Applications/Visual Studio Code.app/Contents/Resources"):
            candidates.append(os.path.join(root, "resources", "app", "extensions",
                                           "theme-defaults", "themes"))
            candidates.append(os.path.join(root, "app", "extensions",
                                           "theme-defaults", "themes"))
    for path in candidates:
        if os.path.isdir(path) and os.path.exists(os.path.join(path, "2026-light.json")):
            return path
    return None


def compute(themes_dir):
    """返回 {目标主题: {字段: {scope: (color, hit)}}}。"""
    result = {}
    for target in ("2026-light.json", "2026-dark.json"):
        colors, rules = effective(themes_dir, target)
        table = {}
        for field, scope, _label in CPP_TOKENS:
            color, hit = resolve(scope, rules)
            table.setdefault(field, {})[scope] = (color or colors.get("foreground"), hit)
        result[target] = table
    return result


def print_table(result):
    for target, table in result.items():
        print("=" * 100)
        print(target)
        print(f'{"字段":14s} {"scope":48s} {"生效值":10s} 命中规则')
        print("-" * 100)
        for field, scope, label in CPP_TOKENS:
            color, hit = table[field][scope]
            src = f"{hit[1]}:{hit[0]}" if hit else "(默认前景)"
            print(f"{field:14s} {scope:48s} {color:10s} {src}   # {label}")


def check_cpp(themes_dir, cpp_path):
    """把 theme.cpp 里 `Theme::light()/dark()` 的 syntax_ 赋值与真值比对。"""
    if not os.path.exists(cpp_path):
        print(f"找不到 {cpp_path}")
        return 1
    src = open(cpp_path, encoding="utf-8").read()

    def block(fn_name):
        start = src.index(f"auto Theme::{fn_name}() -> Theme")
        end = src.index("return theme;", start)
        return src[start:end]

    blocks = {"2026-light.json": block("light"), "2026-dark.json": block("dark")}
    result = compute(themes_dir)
    mismatches = 0
    for target, text in blocks.items():
        table = result[target]
        print("=" * 80)
        print(f"{target}  ←→  theme.cpp（{'Theme::light' if 'light' in target else 'Theme::dark'}）")
        for field, scope, label in CPP_TOKENS:
            expected, _hit = table[field][scope]
            match = re.search(rf"syntax_\.{field}\s*=\s*hex\(0x([0-9A-Fa-f]{{8}})U?\)", text)
            actual = "#" + match.group(1)[:6].lower() if match else "(缺失)"
            ok = actual.lower() == expected.lower()
            if not ok:
                mismatches += 1
                print(f"  ✗ {field:14s} {scope:46s} 期望 {expected} 实际 {actual}   # {label}")
        if mismatches == 0:
            print("  全部一致")
    print()
    print(f"不一致 {mismatches} 项" if mismatches else "全部一致 ✓")
    return 0 if mismatches == 0 else 1


def main(argv):
    do_check = "--c-check" in argv
    args = [a for a in argv[1:] if not a.startswith("--")]
    themes_dir = find_themes_dir(args[0] if args else None)
    if themes_dir is None:
        print("找不到 VSCode 的 theme-defaults/themes 目录。")
        print("请显式给出：python3 tools/vscode_theme_truth.py <themes 目录>")
        return 2
    print(f"主题目录：{themes_dir}\n")
    if do_check:
        root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        return check_cpp(themes_dir, os.path.join(root, "src", "ui", "theme.cpp"))
    print_table(compute(themes_dir))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
