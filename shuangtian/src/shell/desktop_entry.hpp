#pragma once

/// 桌面集成（**Linux 专有**）的内部实现：hicolor 图标 + `.desktop` 入口 +
/// 文件管理器图标。不进公开头——它是 `Backend::install_desktop_entry` 的实现细节。
///
/// ## 为什么要收成一份（2026-11-29）
///
/// Wayland 后端先有了这套逻辑（因为 Wayland **没有**“设置窗口图标”的协议，
/// 唯一标准路径是 `app_id → 同名 .desktop → Icon= → hicolor/<尺寸>/apps/`）。
/// X11 后端则只实现了 `_NET_WM_ICON`（运行时窗口图标），**桌面入口与文件管理器
/// 图标完全缺失**——同一个应用在 X11 会话下 dock 认得它、文件管理器里仍是齿轮。
///
/// 两份实现要一致的三件事（任何一处不一致都不出图标）：
///
/// 1. **身份串**：`app_id` == `.desktop` 文件名 == hicolor 图标文件名；
/// 2. **尺寸集合**：hicolor 的目录名就是它承诺的像素尺寸，缺档会让桌面自己缩（糊）；
/// 3. **`Exec=`**：必须是真实存在的可执行文件路径，否则入口点了不启动。
///
/// 所以把“写文件”那一半抽出来共享，两个后端只各自负责“拿到 PNG 字节 + app_id”。
///
/// ## 为什么不放进 `backend_util.hpp`
///
/// 那个文件是**跨平台**的后端装配工具（绘制面选型）。本文件只在 Linux 上有意义
/// （写 `~/.local/share`、调 `gio`），摆在一起会让“哪些代码与平台有关”变得含糊。
/// 而它又不进 `platform_*.cpp` 是为了让 X11 / Wayland **用同一份**——那正是本轮
/// 要消除的分叉。

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "st/codec/png.hpp"
#include "st/core/error.hpp"

namespace st::shell::detail {

/// hicolor 主题的尺寸档位（freedesktop 约定里实际会被用到的那些）。
///
/// dock 用 48~64、概览/切换器用 128、应用列表用 32、属性页用 256。
/// **每档都真的写一张**（不是写一张让桌面缩）：桌面的缩放是双线性的，
/// 256 缩到 48 会明显发糊。
inline constexpr std::uint32_t kDesktopIconSizes[] = {16, 24, 32, 48, 64, 128, 256, 512};

/// 纯 CPU 的区域平均降采样（RGBA8、非预乘）。
///
/// 为何自己做而不依赖 ImageMagick / rsvg-convert：图标安装是启动路径上的一步，
/// 不能假定用户装了那些包（实测本机就没有）。盒式平均在缩小时质量足够。
/// 放大不支持（图标永远从源图缩小）：源图比目标小就直接返回原图。
[[nodiscard]] auto downscale_rgba(const codec::PngImage& source, std::uint32_t target_w,
                                  std::uint32_t target_h) -> codec::PngImage;

/// 把字节写入文件（父目录自动创建；先写 `.tmp` 再 rename，避免读到半截图标）。
[[nodiscard]] auto write_bytes_atomic(const std::string& path,
                                      std::span<const std::uint8_t> data) -> bool;

/// 用户主目录（`$HOME`，回退 `$XDG_DATA_HOME` 的上一级；都拿不到返回空）。
[[nodiscard]] auto user_home() -> std::string;

/// 桌面集成安装的完整结果（供日志与验证工具读）。
struct DesktopEntryResult {
  std::string desktop_path;   ///< `~/.local/share/applications/<id>.desktop`
  std::string icon_root;      ///< `~/.local/share/icons/hicolor`
  int icons_written{0};       ///< 真的写成功的档数
  bool file_manager_icon{false};  ///< `gio set metadata::custom-icon` 是否成功
};

/// 安装 `app_id` 对应的 hicolor 图标 + `.desktop` + 文件管理器图标。
///
/// 三者共用同一个身份串（见文件头第 1 条），所以必须一起做——只做其中一两件
/// 会得到“dock 有图标但文件管理器没有”这类半成品状态。
///
/// `executable` 是可执行文件的**绝对路径**（`Exec=` 与 `gio set` 都要它）。
/// 空则如实报错：写不出有意义的 `Exec=`。
[[nodiscard]] auto install_linux_desktop_entry(std::span<const std::uint8_t> png,
                                               std::string_view app_id,
                                               std::string_view executable,
                                               DesktopEntryResult* out)
    -> st::Status;

}  // namespace st::shell::detail
