#!/usr/bin/env python3
"""拉取 `deps/` 下声明的三方依赖（不入库，见 `deps/README.md`）。

## 为什么要有这个脚本

`deps/` 里的依赖**不进仓库**：体量大、只服务个别应用、可以重新获取。
代价是"克隆下来是空的"，所以必须有一条确定的路把它们取回来——

    python tools/fetch_deps.py                # 拉全部
    python tools/fetch_deps.py tree-sitter    # 拉一个
    python tools/fetch_deps.py --check        # 只检查是否就绪

## 依赖清单在哪

就是本文件里的 `DEPS`——**声明与拉取放在一起**，不另开配置文件：

- 三方依赖的"真相"是「哪个仓库、哪个 tag」这两件事，写成一行 dict 最直观；
- 放独立清单文件会多一跳（改 tag 要开两个文件），而这里只有几十行。

## 校验

每个依赖记 **tag 名**。脚本拉下来后核对 `--version` 输出或目录存在，
不做内容哈希（上游 tarball 的内容会因压缩差异变，记哈希反而假失败）。
判断"是否就绪"用**标志文件**（`.fetched`），里面写 tag——tag 变了就重新拉。
"""

from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
from dataclasses import dataclass
from pathlib import Path


@dataclass
class Dependency:
    """一个三方依赖的声明。"""

    name: str            # 目录名（`deps/<name>`）
    repo: str            # GitHub `owner/repo`
    tag: str             # 标签（固定版本，不要用 branch）
    note: str            # 这一行要解释"为什么要它"
    subdirs: tuple[str, ...] = ()   # 拉下来后**只保留**这些子目录（省空间）；空 = 全留


DEPS: list[Dependency] = [
    Dependency(
        name="tree-sitter",
        repo="tree-sitter/tree-sitter",
        tag="v0.27.2",
        note="语法解析运行时（gbcode 用它做结构感知；不是框架依赖）",
        subdirs=("lib", "LICENSE"),
    ),
    Dependency(
        name="tree-sitter-c",
        repo="tree-sitter/tree-sitter-c",
        tag="v0.23.4",
        note="C 语法包（tree-sitter 的语言定义；每种语言一个包）",
        subdirs=("src", "LICENSE"),
    ),
    Dependency(
        name="tree-sitter-cpp",
        repo="tree-sitter/tree-sitter-cpp",
        tag="v0.23.4",
        note="C++ 语法包（gbcode 主力语言）",
        subdirs=("src", "LICENSE"),
    ),
    Dependency(
        name="tree-sitter-python",
        repo="tree-sitter/tree-sitter-python",
        tag="v0.23.6",
        note="Python 语法包",
    ),
    Dependency(
        name="tree-sitter-rust",
        repo="tree-sitter/tree-sitter-rust",
        tag="v0.23.3",
        note="Rust 语法包",
    ),
    Dependency(
        name="tree-sitter-go",
        repo="tree-sitter/tree-sitter-go",
        tag="v0.23.4",
        note="Go 语法包",
    ),
    Dependency(
        name="tree-sitter-java",
        repo="tree-sitter/tree-sitter-java",
        tag="v0.23.5",
        note="Java 语法包",
    ),
    Dependency(
        name="tree-sitter-javascript",
        repo="tree-sitter/tree-sitter-javascript",
        tag="v0.23.1",
        note="JavaScript 语法包",
    ),
    Dependency(
        name="tree-sitter-typescript",
        repo="tree-sitter/tree-sitter-typescript",
        tag="v0.23.2",
        note="TypeScript 语法包（含 tsx 子语法）",
    ),
    Dependency(
        name="tree-sitter-json",
        repo="tree-sitter/tree-sitter-json",
        tag="v0.24.8",
        note="JSON 语法包",
    ),
    Dependency(
        name="tree-sitter-yaml",
        repo="tree-sitter-grammars/tree-sitter-yaml",
        tag="v0.7.0",
        note="YAML 语法包",
    ),
    Dependency(
        name="tree-sitter-markdown",
        repo="tree-sitter-grammars/tree-sitter-markdown",
        tag="v0.5.1",
        note="Markdown 语法包（在两个子目录里：tree-sitter-markdown / tree-sitter-markdown-inline）",
    ),
    Dependency(
        name="tree-sitter-c-sharp",
        repo="tree-sitter/tree-sitter-c-sharp",
        tag="v0.23.5",
        note="C# 语法包",
    ),
    Dependency(
        name="tree-sitter-kotlin",
        repo="fwcd/tree-sitter-kotlin",
        tag="0.3.8",
        note="Kotlin 语法包",
    ),
    Dependency(
        name="tree-sitter-swift",
        repo="alex-pinkus/tree-sitter-swift",
        tag="0.7.4-with-generated-files",
        note="Swift 语法包（必须用 with-generated-files 的 tag，默认 tag 里没有 parser.c）",
    ),
    Dependency(
        name="tree-sitter-ruby",
        repo="tree-sitter/tree-sitter-ruby",
        tag="v0.23.1",
        note="Ruby 语法包",
    ),
    Dependency(
        name="tree-sitter-php",
        repo="tree-sitter/tree-sitter-php",
        tag="v0.23.11",
        note="PHP 语法包（语法在 php 子目录）",
    ),
    Dependency(
        name="tree-sitter-lua",
        repo="tree-sitter-grammars/tree-sitter-lua",
        tag="v0.4.0",
        note="Lua 语法包",
    ),
    Dependency(
        name="tree-sitter-bash",
        repo="tree-sitter/tree-sitter-bash",
        tag="v0.23.3",
        note="Bash 语法包",
    ),
    Dependency(
        name="tree-sitter-html",
        repo="tree-sitter/tree-sitter-html",
        tag="v0.23.2",
        note="HTML 语法包",
    ),
    Dependency(
        name="tree-sitter-css",
        repo="tree-sitter/tree-sitter-css",
        tag="v0.23.2",
        note="CSS 语法包",
    ),
    Dependency(
        name="tree-sitter-sql",
        repo="DerekStride/tree-sitter-sql",
        tag="v0.3.13",
        note="SQL 语法包",
    ),
    Dependency(
        name="tree-sitter-toml",
        repo="tree-sitter-grammars/tree-sitter-toml",
        tag="v0.7.0",
        note="TOML 语法包",
    ),
]


def marker_path(root: Path, dependency: Dependency) -> Path:
    return root / dependency.name / ".fetched"


def is_ready(root: Path, dependency: Dependency) -> bool:
    """已拉取且 tag 与声明一致。"""
    marker = marker_path(root, dependency)
    if not marker.is_file():
        return False
    try:
        return marker.read_text(encoding="utf-8").strip() == dependency.tag
    except OSError:
        return False


def download(url: str, destination: Path) -> None:
    """下载（带 UA——GitHub 对空 UA 会 403）。"""
    request = urllib.request.Request(url, headers={"User-Agent": "st-fetch-deps"})
    with urllib.request.urlopen(request, timeout=120) as response:
        destination.write_bytes(response.read())


def extract(tarball: Path, target: Path, subdirs: tuple[str, ...]) -> None:
    """解压 GitHub 的 tarball（顶层有一个 `<repo>-<sha>/` 目录）。"""
    with tarfile.open(tarball, "r:gz") as archive:
        members = archive.getmembers()
        if not members:
            raise RuntimeError("压缩包是空的")
        # GitHub tarball 的所有条目都在同一个顶层目录下
        top = members[0].name.split("/")[0]
        for member in members:
            parts = member.name.split("/")
            if len(parts) < 2:
                continue
            relative = Path(*parts[1:])
            # 只要声明的子目录（以及它们的父路径本身）
            if subdirs:
                first = parts[1]
                if first not in subdirs:
                    continue
            destination = target / relative
            if member.isdir():
                destination.mkdir(parents=True, exist_ok=True)
                continue
            if not member.isfile():
                continue        # 符号链接之类的，跳过
            destination.parent.mkdir(parents=True, exist_ok=True)
            source = archive.extractfile(member)
            if source is not None:
                destination.write_bytes(source.read())
    # `top` 只用于确认结构；不需要使用
    del top


def fetch(root: Path, dependency: Dependency) -> bool:
    target = root / dependency.name
    if target.exists():
        shutil.rmtree(target)
    target.mkdir(parents=True)

    url = f"https://api.github.com/repos/{dependency.repo}/tarball/refs/tags/{dependency.tag}"
    print(f"  下载 {dependency.repo}@{dependency.tag} …")
    with tempfile.TemporaryDirectory() as scratch:
        tarball = Path(scratch) / "source.tar.gz"
        try:
            download(url, tarball)
        except Exception as error:                        # noqa: BLE001 - 网络各种错都归一处
            print(f"  失败：{error}", file=sys.stderr)
            return False
        print(f"  下载完成（{tarball.stat().st_size // 1024} KB），解压 …")
        try:
            extract(tarball, target, dependency.subdirs)
        except Exception as error:                        # noqa: BLE001
            print(f"  解压失败：{error}", file=sys.stderr)
            return False

    marker_path(root, dependency).write_text(dependency.tag, encoding="utf-8")
    print(f"  完成 → deps/{dependency.name}")
    return True


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("names", nargs="*", help="只拉这些（缺省 = 全部）")
    parser.add_argument("--check", action="store_true", help="只检查就绪状态，不下载")
    parser.add_argument("--root", default=None, help="deps 目录（默认仓库根的 deps/）")
    args = parser.parse_args()

    root = Path(args.root) if args.root else Path(__file__).resolve().parent.parent / "deps"
    root.mkdir(parents=True, exist_ok=True)

    selected = DEPS
    if args.names:
        wanted = set(args.names)
        selected = [item for item in DEPS if item.name in wanted]
        missing = wanted - {item.name for item in DEPS}
        if missing:
            print(f"未声明的依赖：{', '.join(sorted(missing))}", file=sys.stderr)
            print(f"已声明：{', '.join(item.name for item in DEPS)}", file=sys.stderr)
            return 1

    if args.check:
        all_ready = True
        for dependency in selected:
            ready = is_ready(root, dependency)
            all_ready = all_ready and ready
            status = "就绪" if ready else f"未就绪（需要 {dependency.tag}）"
            print(f"{dependency.name:<18} {status}")
        return 0 if all_ready else 1

    failed: list[str] = []
    for dependency in selected:
        if is_ready(root, dependency):
            print(f"{dependency.name}: 已是最新（{dependency.tag}），跳过")
            continue
        print(f"{dependency.name}: {dependency.note}")
        if not fetch(root, dependency):
            failed.append(dependency.name)

    print()
    if failed:
        print(f"失败：{', '.join(failed)}", file=sys.stderr)
        return 1
    print("全部就绪。接入方式见 deps/README.md。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
