#include "desktop_entry.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <system_error>
#include <vector>

#include "st/core/log.hpp"

namespace st::shell::detail {

auto downscale_rgba(const codec::PngImage& source, std::uint32_t target_w,
                    std::uint32_t target_h) -> codec::PngImage {
  if (target_w == 0 || target_h == 0 || source.width == 0 || source.height == 0 ||
      target_w >= source.width || target_h >= source.height) {
    // 源图不比目标大就不用缩（放大只会糊，且图标从不会要求放大）。
    return source;
  }
  codec::PngImage out;
  out.width = target_w;
  out.height = target_h;
  out.rgba.assign(static_cast<std::size_t>(target_w) * target_h * 4, 0);
  for (std::uint32_t y = 0; y < target_h; ++y) {
    // 目标像素 y 对应的源纵向区间 [sy0, sy1)
    const auto sy0 = static_cast<std::uint32_t>(
        static_cast<std::uint64_t>(y) * source.height / target_h);
    auto sy1 = static_cast<std::uint32_t>(
        static_cast<std::uint64_t>(y + 1) * source.height / target_h);
    if (sy1 <= sy0) sy1 = sy0 + 1;
    for (std::uint32_t x = 0; x < target_w; ++x) {
      const auto sx0 = static_cast<std::uint32_t>(
          static_cast<std::uint64_t>(x) * source.width / target_w);
      auto sx1 = static_cast<std::uint32_t>(
          static_cast<std::uint64_t>(x + 1) * source.width / target_w);
      if (sx1 <= sx0) sx1 = sx0 + 1;
      // ## alpha 加权平均
      //
      // **透明的像素不能参与颜色平均**，否则边缘会发黑——这是图标缩小最典型的
      // 脏点（深色桌面上出现一圈脏边）。所以颜色按 alpha 加权、alpha 自己取均值。
      std::uint64_t sum_a = 0;
      std::uint64_t sum_r = 0;
      std::uint64_t sum_g = 0;
      std::uint64_t sum_b = 0;
      std::uint64_t count = 0;
      for (std::uint32_t sy = sy0; sy < sy1 && sy < source.height; ++sy) {
        for (std::uint32_t sx = sx0; sx < sx1 && sx < source.width; ++sx) {
          const std::size_t index =
              (static_cast<std::size_t>(sy) * source.width + sx) * 4;
          const std::uint32_t a = source.rgba[index + 3];
          sum_a += a;
          sum_r += static_cast<std::uint64_t>(source.rgba[index]) * a;
          sum_g += static_cast<std::uint64_t>(source.rgba[index + 1]) * a;
          sum_b += static_cast<std::uint64_t>(source.rgba[index + 2]) * a;
          ++count;
        }
      }
      const std::size_t target = (static_cast<std::size_t>(y) * target_w + x) * 4;
      if (count == 0 || sum_a == 0) continue;   // 保持全透明
      out.rgba[target] = static_cast<std::uint8_t>(sum_r / sum_a);
      out.rgba[target + 1] = static_cast<std::uint8_t>(sum_g / sum_a);
      out.rgba[target + 2] = static_cast<std::uint8_t>(sum_b / sum_a);
      out.rgba[target + 3] = static_cast<std::uint8_t>(sum_a / count);
    }
  }
  return out;
}

auto write_bytes_atomic(const std::string& path, std::span<const std::uint8_t> data) -> bool {
  const std::filesystem::path target{path};
  std::error_code error;
  std::filesystem::create_directories(target.parent_path(), error);
  if (error) return false;
  // 原子写：先写临时文件再 rename——避免用户同时在读时读到半截图标
  //（桌面环境会在任意时刻扫这些目录，读到 0 字节的 PNG 会显示“破损图标”）。
  auto temporary = target;
  temporary += ".tmp";
  {
    std::FILE* file = std::fopen(temporary.c_str(), "wb");  // lint-allow: L14 平台边界
    if (file == nullptr) return false;
    const std::size_t written = std::fwrite(data.data(), 1, data.size(), file);
    std::fclose(file);                                      // lint-allow: L14
    if (written != data.size()) return false;
  }
  std::filesystem::rename(temporary, target, error);
  return !error;
}

auto user_home() -> std::string {
  if (const auto* home = std::getenv("HOME"); home != nullptr && *home != '\0') {  // lint-allow: L14
    return home;
  }
  // 回退 `XDG_DATA_HOME`：它不是 HOME，但至少能给出一个可写根。
  if (const auto* xdg = std::getenv("XDG_DATA_HOME"); xdg != nullptr && *xdg != '\0') {  // lint-allow: L14
    return xdg;
  }
  return {};
}

auto install_linux_desktop_entry(std::span<const std::uint8_t> png, std::string_view app_id,
                                 std::string_view executable,
                                 DesktopEntryResult* out) -> Status {
  if (png.empty()) return unexpected(ErrorCode::Invalid, "图标数据为空");
  if (executable.empty()) {
    return unexpected(ErrorCode::Invalid, "缺少可执行文件路径（.desktop 的 Exec= 需要它）");
  }
  const std::string id = app_id.empty() ? std::string{"shuangtian"} : std::string{app_id};
  const std::string home = user_home();
  if (home.empty()) return unexpected(ErrorCode::Io, "读不到 HOME，无法安装桌面入口");

  auto decoded = codec::png_decode(png);
  if (!decoded) return forward_error(decoded.error());
  const codec::PngImage source = *decoded;

  DesktopEntryResult result;
  result.icon_root = (std::filesystem::path{home} / ".local/share/icons/hicolor").string();

  // ── 1. hicolor 图标主题：每个尺寸一张 ──
  //
  // 目录名 `<N>x<N>` 就是“这张图是 N 像素”的承诺。把 512 的图塞进 48 目录
  // 不会报错，但桌面会按 48 读再自己缩——那是最常见的“图标糊”的成因。
  for (const std::uint32_t size : kDesktopIconSizes) {
    const codec::PngImage scaled = downscale_rgba(source, size, size);
    auto encoded = codec::png_encode(scaled);
    if (!encoded) {
      ST_LOG_WARN("图标 {}px 编码失败：{}", size, encoded.error().message);
      continue;
    }
    const auto path = std::filesystem::path{home} / ".local/share/icons/hicolor" /
                      std::format("{}x{}", size, size) / "apps" /
                      std::format("{}.png", id);
    if (write_bytes_atomic(path.string(), *encoded)) {
      ++result.icons_written;
    } else {
      ST_LOG_WARN("图标写入失败：{}", path.string());
    }
  }
  if (result.icons_written == 0) {
    return unexpected(ErrorCode::Io, "一个尺寸的图标都没写成功（检查 ~/.local/share 权限）");
  }

  // ── 2. `.desktop` 条目：`Icon=` 指向上面那套图标 ──
  //
  // 这一步同时解决两件事：
  //   ① **运行时窗口图标**：合成器/窗口管理器按窗口的 app_id（Wayland）或
  //      `WM_CLASS`（X11）反查同名 `.desktop` → 取 `Icon=`；
  //   ② **文件管理器/应用列表图标**：Nautilus、GNOME 应用列表都读这个。
  //
  // `StartupWMClass` 写同一个 id 是关键：X11 下窗口的 `WM_CLASS` 由后端设成
  // app_id，桌面靠它把“正在运行的窗口”与“这个 .desktop”对上号——对不上
  // 就会在 dock 里出现**两个**图标（一个是启动器、一个是运行中窗口）。
  const std::string desktop =
      std::format("[Desktop Entry]\n"
                  "Type=Application\n"
                  "Name={0}\n"
                  "Exec={1}\n"
                  "Icon={0}\n"
                  "Terminal=false\n"
                  "Categories=Development;\n"
                  "StartupWMClass={0}\n",
                  id, executable);
  const auto desktop_path = std::filesystem::path{home} / ".local/share/applications" /
                            std::format("{}.desktop", id);
  const auto* begin = reinterpret_cast<const std::uint8_t*>(desktop.data());  // lint-allow: L6
  if (!write_bytes_atomic(desktop_path.string(),
                          std::span<const std::uint8_t>(begin, desktop.size()))) {
    return unexpected(ErrorCode::Io, std::format("写入 {} 失败", desktop_path.string()));
  }
  result.desktop_path = desktop_path.string();

  // ── 3. 文件管理器里“可执行文件本身的图标” ──
  //
  // 上面那套 hicolor 图标解决的是**应用入口**（dock / 应用列表 / .desktop 文件）。
  // 而 Nautilus 看一个可执行文件时用的是 **MIME 类型图标**
  //（`application/x-executable` → 通用齿轮），**跟 .desktop 毫无关系**。
  // 实测：装完 .desktop 后 `gallery` 在文件管理器里仍是齿轮。
  //
  // 让单个文件显示自定义图标，GNOME 系的机制是 **`metadata::custom-icon`**
  // （GVfs metadata，由 gvfsd-metadata 进程托管，**不是**文件 xattr）：
  //
  // ```
  // gio set <file> metadata::custom-icon file:///path/to/icon.png
  // ```
  //
  // 为何不手写那个元数据文件：它是 GVfs 的私有二进制格式，且常驻进程会覆盖
  // 外部改动。调 `gio` 是唯一稳定路径。
  //
  // 它是**按文件路径**记的，不是类型级的——所以只影响这一个可执行文件
  //（这正是我们想要的：不给系统上所有 ELF 换图标）。
  const std::string icon_uri = std::format(
      "file://{}", (std::filesystem::path{home} / ".local/share/icons/hicolor/256x256/apps" /
                    std::format("{}.png", id)).string());
  const std::string command = std::format("gio set '{}' metadata::custom-icon '{}' 2>/dev/null",
                                          executable, icon_uri);
  // 失败不重要（可能没装 gio / 文件系统不支持）：图标是外观资源，不该阻断启动。
  result.file_manager_icon = std::system(command.c_str()) == 0;  // lint-allow: L14 平台边界
  if (!result.file_manager_icon) {
    ST_LOG_INFO("文件管理器图标未设置（gio 不可用或元数据服务未启动）");
  }

  if (out != nullptr) *out = result;
  return ok();
}

}  // namespace st::shell::detail
