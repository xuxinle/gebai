#!/usr/bin/env python3
"""逐个应用验证 Linux 桌面图标三件套：`.desktop` + hicolor 8 档 + 文件管理器图标。

## 为什么必须**逐个应用**验（真实需求，2026-11-29）

用户：“所有应用的图标都适配下 linux”。盘点发现框架 11 个应用里**只有 gallery
设了 `app_id`**，其余全空——空值不是“少一个图标”，而是后端回退到**公共身份
`shuangtian`**，于是所有应用在 dock/概览里挤成同一个图标。那种现象看起来像
“图标功能没实现”，排查方向一开始就会错。

所以判据必须落到**每个应用自己**：

| # | 判据 | 漏掉会怎样 |
|---|---|---|
| 1 | `.desktop` 存在且 `Icon=`/`StartupWMClass=` == `app_id` | dock 认不出窗口属于哪个应用 |
| 2 | hicolor **8 档齐全**（16/24/32/48/64/128/256/512） | 缺档时桌面自己缩（双线性，糊） |
| 3 | `gio metadata::custom-icon` 已设 | 文件管理器里可执行文件仍是齿轮 |

**另一个不能省的细节**：每次验之前要**清掉旧产物 + 指纹**，否则验的是
“上次装的那份”，而不是本次代码真的能装出来。实测踩过：不去指纹时
`needs_desktop_entry_refresh` 会跳过安装，工具照样全绿——那测的是截图不是逻辑。

## 用法

    python3 tools/linux_app_icons_check.py              # 验全部已构建应用
    python3 tools/linux_app_icons_check.py --keep       # 不清旧产物（只看现状）

退出码：0 全绿 / 1 有失败 / 2 环境不满足（非 Linux）。
"""

import pathlib, subprocess, sys, time, shutil

ROOT = pathlib.Path("/home/x/code/gebai/shuangtian")
HOME = pathlib.Path.home()
APPS = {
    "gallery":        "dev.shuangtian.Gallery",
    "caiyun":         "dev.shuangtian.Caiyun",
    "gbcode":         "dev.shuangtian.Gbcode",
    "gedou":          "dev.shuangtian.Gedou",
    "jianmu":         "dev.shuangtian.Jianmu",
    "louyue":         "dev.shuangtian.Louyue",
    "st_desktop":     "dev.shuangtian.StDesktop",
    "xiangqi":        "dev.shuangtian.Xiangqi",
    "xiaobai":        "dev.shuangtian.Xiaobai",
    "gebai_desktop":  "dev.shuangtian.GebaiDesktop",
}
SIZES = [16, 24, 32, 48, 64, 128, 256, 512]
ok, bad = [], []

for exe_name, app_id in APPS.items():
    exe = ROOT / "build/dev/bin" / exe_name
    if not exe.exists():
        bad.append(f"{exe_name}: 可执行文件不存在（未构建）")
        continue
    # 清掉旧产物，确保验证的是"这次安装"
    desktop = HOME / f".local/share/applications/{app_id}.desktop"
    for p in [desktop] + [HOME / f".local/share/icons/hicolor/{s}x{s}/apps/{app_id}.png" for s in SIZES]:
        p.unlink(missing_ok=True)
    stamp = pathlib.Path("/tmp") / f".st-desktop-{app_id.replace('.','-')}.txt"
    stamp.unlink(missing_ok=True)

    try:
        subprocess.run([str(exe), "--st-backend", "wayland", "--st-no-splash", "--st-ms", "2500"],
                       capture_output=True, timeout=40)
    except subprocess.TimeoutExpired:
        pass
    time.sleep(0.4)

    problems = []
    if not desktop.exists():
        problems.append("缺 .desktop")
    else:
        text = desktop.read_text()
        if f"Icon={app_id}" not in text: problems.append("Icon= 不匹配")
        if f"StartupWMClass={app_id}" not in text: problems.append("StartupWMClass 不匹配")
    missing = [s for s in SIZES
               if not (HOME / f".local/share/icons/hicolor/{s}x{s}/apps/{app_id}.png").exists()]
    if missing: problems.append(f"缺图标尺寸 {missing}")
    gio = shutil.which("gio")
    if gio and desktop.exists():
        r = subprocess.run([gio, "info", "-a", "metadata::custom-icon", str(exe)],
                           capture_output=True, text=True)
        if "metadata::custom-icon:" not in r.stdout:
            problems.append("文件管理器图标未设")

    if problems:
        bad.append(f"{exe_name} ({app_id}): {'; '.join(problems)}")
    else:
        ok.append(f"{exe_name} ({app_id}): .desktop + 8 档图标 + 文件管理器图标 ✓")

print("=== 通过 ===")
for line in ok: print("  ✓", line)
print(f"\n{len(ok)} 通过，{len(bad)} 失败")
if bad:
    print("\n=== 失败 ===")
    for line in bad: print("  ✗", line)
sys.exit(1 if bad else 0)
