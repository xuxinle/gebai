#!/usr/bin/env python3
"""Linux 桌面图标检查：**运行时窗口图标**与**文件管理器图标**都必须出得来。

## 为什么必须有这个工具（真实背景，2026-11-29）

用户需求：“Linux 也要支持运行时图标与文件管理器图标”。

而这件事在 Linux 上**没有协议可依**，与 Windows/X11 完全不是一回事：

| 平台 | 机制 |
|---|---|
| Windows | `WM_SETICON`（两档 `HICON`） |
| X11 | `_NET_WM_ICON`（ARGB 数组，多尺寸） |
| **Wayland** | `xdg-toplevel-icon-v1` **至今是提案**，GNOME 50 / KDE 都没实现 |
| **Linux 桌面实际做法** | 窗口 `app_id` → 同名 `.desktop` → 其 `Icon=` → hicolor 图标主题 |

所以 Linux 的图标不是“设”出来的，而是**装**出来的：

```
~/.local/share/applications/<app_id>.desktop      (Icon=<app_id>)
~/.local/share/icons/hicolor/<size>/apps/<app_id>.png
窗口 app_id == <app_id>
```

三者**逐字一致**才出图标，少一环就静默失效（dock 显示占位方块/齿轮）。

而“文件管理器图标”是**另一条独立机制**：Nautilus 看可执行文件用的是
**MIME 类型图标**（`application/x-executable` → 通用齿轮），**跟 .desktop 无关**。
要让某个可执行文件显示自定义图标，得给它设 GVfs 元数据：

```
gio set <file> metadata::custom-icon file:///path/to/icon.png
```

（实测：只装 .desktop 时，`gallery` 在文件管理器里仍是齿轮。）

## 判据

1. `.desktop` 存在且 `Icon=` / `StartupWMClass=` 与 app_id 一致；
2. hicolor 图标齐全（至少 48/128/256 三档，且都是有效 PNG）；
3. `.desktop` 的 `Exec=` 指向**真实存在的文件**；
4. 可执行文件上设了 `metadata::custom-icon`，且指向存在的 PNG；
5. 两者尺寸正确（不把 256 的图硬塞进 48 目录——那样会模糊）。

## 用法

    python3 tools/linux_desktop_icon_check.py                    # 检查默认 app_id
    python3 tools/linux_desktop_icon_check.py --st-app-id X --exe Y
    python3 tools/linux_desktop_icon_check.py --install          # 先跑一次安装再检查

退出码 0 = 全部通过。非 Linux 跳过（退出 0）。
"""

from __future__ import annotations

import argparse
import pathlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_EXE = ROOT / "build/dev/bin/gallery"
DEFAULT_APP_ID = "dev.shuangtian.Gallery"
REQUIRED_SIZES = (48, 128, 256)

if not sys.platform.startswith("linux"):
    print("跳过：本脚本只在 Linux 上运行")
    sys.exit(0)


def parse_desktop(path: pathlib.Path) -> dict[str, str]:
    fields: dict[str, str] = {}
    for line in path.read_text(errors="replace").splitlines():
        if "=" in line and not line.lstrip().startswith("#"):
            key, _, value = line.partition("=")
            fields[key.strip()] = value.strip()
    return fields


def png_size(path: pathlib.Path) -> tuple[int, int] | None:
    """读 PNG 的 IHDR 拿真实尺寸（不引入依赖，只读 24 字节）。"""
    try:
        data = path.read_bytes()[:24]
    except OSError:
        return None
    if len(data) < 24 or data[:8] != b"\x89PNG\r\n\x1a\n" or data[12:16] != b"IHDR":
        return None
    width = int.from_bytes(data[16:20], "big")
    height = int.from_bytes(data[20:24], "big")
    return width, height


def check(app_id: str, exe: pathlib.Path) -> tuple[list[str], list[str]]:
    checks: list[str] = []
    failures: list[str] = []
    home = pathlib.Path.home()

    # ① .desktop
    desktop = home / ".local/share/applications" / f"{app_id}.desktop"
    if not desktop.exists():
        failures.append(f"缺少 {desktop}（没它合成器认不出窗口属于哪个应用 → dock 无图标）")
        fields: dict[str, str] = {}
    else:
        fields = parse_desktop(desktop)
        checks.append(f".desktop 已安装：{desktop.name}")
        for key, expected in (("Icon", app_id), ("StartupWMClass", app_id)):
            actual = fields.get(key, "")
            if actual == expected:
                checks.append(f"{key}={actual}（与 app_id 一致）")
            else:
                failures.append(f"{key}={actual or '(缺失)'}，应为 {expected}"
                                "（不一致时合成器匹配不到图标）")
        # ③ Exec 指向真实文件
        exec_value = fields.get("Exec", "").strip()
        if exec_value and pathlib.Path(exec_value).exists():
            checks.append(f"Exec 指向存在的文件：{exec_value}")
        else:
            failures.append(f"Exec={exec_value or '(缺失)'} 指向的文件不存在"
                            "（从 dock 点开会启动失败）")

    # ② hicolor 图标
    for size in REQUIRED_SIZES:
        icon = home / f".local/share/icons/hicolor/{size}x{size}/apps/{app_id}.png"
        if not icon.exists():
            failures.append(f"缺少 {size}x{size} 图标：{icon}")
            continue
        dimensions = png_size(icon)
        if dimensions is None:
            failures.append(f"{size}x{size} 图标不是有效 PNG：{icon}")
        elif dimensions != (size, size):
            # 尺寸不符会让桌面环境缩放出糊边，且 512 目录里放 256 图是常见错误。
            failures.append(f"{size}x{size} 图标实际是 {dimensions[0]}x{dimensions[1]}"
                            "（目录尺寸必须和图像尺寸一致）")
        else:
            checks.append(f"{size}x{size} 图标有效")

    # ④ 文件管理器：可执行文件的 GVfs 元数据
    gio = shutil.which("gio")
    if gio is None:
        failures.append("找不到 gio（无法检查文件管理器图标）")
    elif not exe.exists():
        failures.append(f"可执行文件不存在：{exe}")
    else:
        result = subprocess.run([gio, "info", "-a", "metadata::custom-icon", str(exe)],
                                capture_output=True, text=True, timeout=15)
        target = ""
        for line in result.stdout.splitlines():
            if "metadata::custom-icon:" in line:
                # 注意行格式是 `  metadata::custom-icon: <值>`，前面有缩进；
                # 直接 split(':') 会把 `metadata::` 里的冒号也算进去（首版就踩了这个）。
                target = line.split("metadata::custom-icon:", 1)[1].strip()
        if not target:
            # 空值 = 键存在但没内容（用 `gio set ... ""` 清过）——语义上等于没设，
            # 因为 Nautilus 拿不到有效 URI 时仍然显示通用齿轮。
            failures.append(f"可执行文件未设 metadata::custom-icon：{exe}"
                            "（文件管理器里会显示成通用齿轮）")
        else:
            checks.append(f"文件管理器图标已设：{target}")
            # 指向的文件必须存在（删图标目录后元数据会悬空）
            if target.startswith("file://"):
                pointed = pathlib.Path(target[len("file://"):])
                if pointed.exists():
                    checks.append(f"它指向的文件存在：{pointed.name}")
                else:
                    failures.append(f"metadata::custom-icon 指向的文件不存在：{pointed}")
    return checks, failures


def main() -> int:
    parser = argparse.ArgumentParser(description="Linux 桌面图标检查")
    parser.add_argument("--st-app-id", default=DEFAULT_APP_ID)
    parser.add_argument("--exe", default=str(DEFAULT_EXE))
    parser.add_argument("--install", action="store_true",
                        help="先跑一次 --st-install-desktop-entry 再检查")
    args = parser.parse_args()

    exe = pathlib.Path(args.exe)
    if args.install:
        if not exe.exists():
            print(f"跳过：可执行文件不存在 {exe}（先 st build gallery）")
            return 0
        print(f"安装桌面入口：{exe} --st-app-id {args.app_id} --st-install-desktop-entry")
        subprocess.run([str(exe), "--st-app-id", args.app_id, "--st-install-desktop-entry",
                        "--st-ms", "3000"], capture_output=True, timeout=120)

    checks, failures = check(args.app_id, exe)
    print(f"\n—— Linux 桌面图标检查（app_id={args.app_id}）——")
    for line in checks:
        print(f"  ✓ {line}")
    print(f"\n  {len(checks)} 项通过，{len(failures)} 项失败")
    for line in failures:
        print(f"  ✗ {line}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
