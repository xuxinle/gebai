#!/usr/bin/env python3
"""分层层级违规扫描：下层 include 上层 → 报清单（`docs/STRUCTURE.md` 的复现脚本）。

## 为什么需要它

`docs/STRUCTURE.md` 的 §5「复现」原先只写了一句「脚本见 tools/（按需现写）」——
于是那份 8 处违规的基线**没人能复现**，只能读文档相信它。这份脚本把它钉住。

## 口径（写死，别再各自定义）

- **层号**来自 `docs/STRUCTURE.md` §1 的分层表（下方 `LAYER`）。
- **主键**：`src/<层>/…` 取第 2 段；`include/st/<层>/…` 取第 3 段（`st` 之后）。
  ⚠ 曾写错成「取 `rel` 第 2 段」——那样 `include/st/ui/text/gutter.hpp` 的层会算成
  `text`（子包名）而误报 4 处；必须先按 `include/` 前缀剥一层。
- **只看真 `#include`**：先去注释（`//`、`/* */`），但**保留字符串**——
  include 路径就在引号里（曾把字符串也替掉 → 扫出「0 处违规」的假结论）。
- 只算「下层 → 上层」（`LAYER[other] > LAYER[own]`）；反向（上层→下层）是正常的。

## 用法

    py -3 tools/layer_check.py            # 人读清单
    py -3 tools/layer_check.py --count     # 只报汇总（给门禁/脚本用）
    py -3 tools/layer_check.py --json x.json
"""
from __future__ import annotations

import argparse
import json
import os
import re
import sys
from collections import defaultdict
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent

# `docs/STRUCTURE.md` §1 的分层表（改那里必须同步这里——两边是同一份事实）
LAYER = {
    'core': 0,
    'math': 1, 'codec': 1, 'xml': 1, 'net': 1, 'edit': 1, 'md': 1, 'lsp': 1,
    'pkg': 1, 'git': 1, 'html': 1, 'search': 1, 'perf': 1,
    'text': 2,
    'raster': 3, 'ext': 3, 'geom': 3, 'python': 3,
    'control': 4,
    'ui': 5,
    'app': 6, 'shell': 6,
}

INC_RE = re.compile(r'^\s*#\s*include\s*[<"]st/([a-z0-9_]+)/[^">]+[">]', re.M)


def strip_comments_keep_strings(text: str) -> str:
    """去掉 `//` 与 `/* */` 注释，**保留字符串字面量**（include 路径在引号里）。"""
    out: list[str] = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c == '/' and i + 1 < n and text[i + 1] == '/':
            j = text.find('\n', i)
            i = n if j < 0 else j
            continue
        if c == '/' and i + 1 < n and text[i + 1] == '*':
            j = text.find('*/', i + 2)
            i = n if j < 0 else j + 2
            continue
        if c == '"':
            j = i + 1
            while j < n and text[j] != '"':
                j += 2 if text[j] == '\\' else 1
            out.append(text[i:j + 1])
            i = j + 1
            continue
        out.append(c)
        i += 1
    return ''.join(out)


def scan(repo: Path) -> list[dict]:
    rows: list[dict] = []
    for root, prefix in ((repo / 'src', 'src'), (repo / 'include', 'include')):
        if not root.is_dir():
            continue
        for base, dirs, files in os.walk(root):
            dirs[:] = [d for d in dirs if d not in ('tmp', '__pycache__', 'build')]
            for name in files:
                if not name.endswith(('.cpp', '.hpp')):
                    continue
                path = Path(base) / name
                rel = path.relative_to(repo).as_posix()
                parts = rel.split('/')
                if prefix == 'src':
                    own = parts[1] if len(parts) > 1 else ''
                else:                       # include/st/<层>/…
                    own = parts[2] if len(parts) > 2 and parts[1] == 'st' else ''
                if own not in LAYER:
                    continue
                text = strip_comments_keep_strings(
                    path.read_text(encoding='utf-8', errors='ignore'))
                for m in INC_RE.finditer(text):
                    other = m.group(1)
                    if other in LAYER and LAYER[other] > LAYER[own]:
                        rows.append({
                            'file': rel,
                            'line': text[:m.start()].count('\n') + 1,
                            'own': own,
                            'other': other,
                            'text': m.group(0).strip(),
                        })
    return rows


def main() -> int:
    ap = argparse.ArgumentParser(description='分层层级违规扫描（下层 include 上层）')
    ap.add_argument('--count', action='store_true', help='只报汇总')
    ap.add_argument('--json', help='落盘 JSON')
    args = ap.parse_args()

    rows = scan(REPO)
    grouped: dict[str, list[dict]] = defaultdict(list)
    for r in rows:
        grouped[f"{r['own']}→{r['other']}"].append(r)

    if args.json:
        Path(args.json).write_text(
            json.dumps(rows, ensure_ascii=False, indent=1), encoding='utf-8')

    if args.count:
        print(f'分层违规 {len(rows)} 处（{len(set(r["file"] for r in rows))} 个文件）')
        for k, v in sorted(grouped.items(), key=lambda kv: -len(kv[1])):
            print(f'  {k}: {len(v)}')
        return 0

    print(f'分层违规 {len(rows)} 处 / {len(set(r["file"] for r in rows))} 个文件')
    for k, v in sorted(grouped.items(), key=lambda kv: -len(kv[1])):
        print(f'\n== {k}  {len(v)} 处')
        for r in v:
            print(f"    {r['file']}:{r['line']}  {r['text']}")
    print('\n（判据见 docs/STRUCTURE.md §1/§2；反向 include 是正常的，不计）')
    return 0


if __name__ == '__main__':
    sys.exit(main())
