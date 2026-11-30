#include "st/shell/shell.hpp"

#include <algorithm>
#include <cstdlib>
#include <chrono>
#include <cmath>
#include <format>
#include <optional>

#include "st/core/fs.hpp"
#include "st/core/log.hpp"
#include "st/core/process.hpp"
#include "st/core/string.hpp"
#include "st/core/time.hpp"
#include "st/raster/canvas.hpp"
#include "st/raster/gpu.hpp"
#include "backend_util.hpp"

#if !defined(_WIN32)
#include <dlfcn.h>
#endif

namespace st::shell {
namespace {

/// 离屏后端：无窗口、无显示服务依赖，像素结果与窗口模式一致。
class HeadlessBackend final : public Backend {
 public:
  [[nodiscard]] auto name() const noexcept -> std::string_view override { return "headless"; }
  [[nodiscard]] auto headless() const noexcept -> bool override { return true; }

  auto create_window(const WindowOptions& options) -> Status override {
    width_ = options.width > 0 ? options.width : 1280;
    height_ = options.height > 0 ? options.height : 720;
    // 工作区覆盖：只有无头需要它（真后端自己查显示器），见 `WindowOptions`。
    work_area_w_ = options.work_area_width;
    work_area_h_ = options.work_area_height;
    // 未显式指定 `scale` 时**跟随系统显示缩放**：内置通道（无头）与桌面窗口默认
    // 同一像素密度——这是“内置截图与实际运行效果一致”在 DPI 维度上的前提。
    // 显式值（`--scale`/`ST_SCALE`）完全接管，用于回归与复现。
    scale_ = options.scale > 0.0f ? options.scale : system_display_scale();
    title_ = options.title;
    // 把**解析后的** scale 传下去：`create_surface` 里的物理尺寸要从它算，
    // 继续传原始的 0 会让画布按 1x 建、而 device_scale 报 1.5（尺寸与声明不一致）。
    WindowOptions resolved = options;
    resolved.scale = scale_;
    // **无头缺省软件渲染器**（2026-10-14）：无头路径（CI / 截图 / 自动化）不需要 GPU，
    // 而 `auto` 的探测会真的建一个 D3D11 设备——实测代价 +53MB 进程内存、+55 线程、
    // +4.6GB 虚拟地址（NVIDIA 驱动进程内常驻），**任何像素产生之前**就付掉了。
    //
    // 为何不是改 `WindowOptions::renderer` 的声明缺省：那个字段是**共享**的，
    // 窗口后端（win32）缺省 `auto` 是**对的**（有窗口时“谁画得更快”确实得测）。
    // 因此按后端分叉：窗口后端不碰，无头后端只把**空串**（未指定）解析为 `software`；
    // 显式 `gpu` / `auto` 照旧探测（机器无 GPU 时 `auto` 会如实回退软件并说明原因）。
    //
    // ⚠ **判据必须是“空串”而不是“空串或 auto”**（2026-10-14 修）：
    // `AppOptions::renderer` 的声明缺省本就是 `auto`，于是“没传 --renderer”与
    // “显式传 --renderer auto”在字符串上**完全不可区分**——旧条件把两者一起改写为
    // `software`，直接违背了本段注释与下面 note 文案的承诺（“显式 auto 照旧探测”）。
    // 后果不是“少了点功能”而是**量错了机器**：`--renderer auto` 的无头 GPU 基准
    // 会静默跑在软件路径上（实测 1.44 ms → 11.49 ms），差点被当成 8.8 倍性能回归。
    // 修法：`AppOptions::renderer` 的缺省改为**空串**（= 未指定），于是三态可区分：
    // 空 = 无头缺省软件；`auto` = 照旧探测；`gpu`/`software` = 按名。
    const std::string requested_renderer =
        options.renderer.empty() ? std::string("software") : options.renderer;
    const bool defaulted_to_software = requested_renderer != options.renderer;
    detail::SurfaceChoice choice = detail::create_surface(resolved, requested_renderer);
    if (choice.surface == nullptr) return unexpected(ErrorCode::Unsupported, "创建绘制面失败");
    if (defaulted_to_software) {
      // 理由要**如实**说：这是无头缺省，不是实测选出来的（与 `auto` 的实测理由
      // 混为一谈会让"为什么无头没探测 GPU"变成谜案——排查的人会去翻微基准）。
      choice.note = std::format("无头缺省软件光栅器（不探测 GPU；显式 --renderer gpu/auto 才探测）：{}",
                                choice.note);
    }
    surface_ = std::move(choice.surface);
    renderer_name_ = std::move(choice.name);
    renderer_note_ = std::move(choice.note);
    surface_->clear(math::Color{0, 0, 0, 0});
    return ok();
  }

  void present() override { ++frames_; }

  [[nodiscard]] auto poll_event() -> std::optional<ui::Event> override { return std::nullopt; }

  void set_title(std::string_view title) override { title_ = std::string(title); }

  [[nodiscard]] auto clipboard_text() -> Result<std::string> override {
    // 进程内剪贴板（2026-10-12 补齐读侧）：`set_clipboard_text` 一直在存 `clipboard_`，
    // 但读侧报 Unsupported——于是 headless 下「复制→粘贴」永远不通（写进去的
    // 东西读不出来）。与 CodeEditor 的进程内剪贴板同姿态：无头与有窗口行为一致。
    return clipboard_;
  }

  [[nodiscard]] auto set_clipboard_text(std::string_view text) -> Status override {
    clipboard_ = std::string(text);
    return ok();
  }

  [[nodiscard]] auto framebuffer() -> raster::Surface& override { return *surface_; }
  [[nodiscard]] auto renderer_name() const noexcept -> std::string_view override {
    return renderer_name_;
  }
  [[nodiscard]] auto renderer_note() const -> std::string override { return renderer_note_; }
  [[nodiscard]] auto frame_count() const noexcept -> std::uint64_t override { return frames_; }
  [[nodiscard]] auto device_scale() const noexcept -> float override { return scale_; }
  /// 逻辑视口（= 物理尺寸 / device_scale）——**不能**返回构造时那个 `width_`：
  ///
  /// 页内缩放换的是“同一个物理面上放多少逻辑单位”，构造时那个数字是
  /// 首次创建时的逻辑尺寸，切档后它不再是当前视口。返回它会让布局停在旧视野、
  /// 内容只画在左上角（与 win32 那边“逻辑尺寸要跟着 scale 反比变”是同一回事）。
  [[nodiscard]] auto logical_size() const noexcept -> math::Size override {
    const float s = scale_ > 0.0f ? scale_ : 1.0f;
    if (surface_ == nullptr) {
      return math::Size{static_cast<float>(width_), static_cast<float>(height_)};
    }
    return math::Size{static_cast<float>(surface_->physical_width()) / s,
                      static_cast<float>(surface_->physical_height()) / s};
  }
  /// 无头没有真显示器；但为了能**复现“小屏 + 高 DPI”**的场景，这里把逻辑尺寸
  /// 当作工作区（于是 `work_area_override` 能驱动真正的夹取逻辑），
  /// 而 `fit_window_to_work_area` 按需重建面大小。
  [[nodiscard]] auto work_area_logical() const noexcept -> math::Size override {
    // 未设覆盖 ⇒ “窗口就是全部可用空间”（不改变既有行为）。
    if (work_area_w_ <= 0 || work_area_h_ <= 0) return logical_size();
    return math::Size{static_cast<float>(work_area_w_), static_cast<float>(work_area_h_)};
  }
  [[nodiscard]] auto min_logical_size() const noexcept -> math::Size override {
    return math::Size{640.0f, 400.0f};
  }
  auto fit_window_to_work_area() -> Status override {
    // **无头不存自适应这件事**：没有真显示器，就没有“工作区”这个概念。
    //
    // 旧实现拿 `work_area_logical()`（未设覆盖时 = 窗口自身的逻辑尺寸）去算
    // “自身的 92%”——那是一次**自指的无意义运算**：任何显式 `--width 900 --height 600`
    // 都会被悄声缩成 828×552。危害不在真窗口（真后端会读真实工作区，口径正确），
    // 而在**所有无头验证**：截图尺寸永远不等于请求尺寸，于是
    // “无头与真窗口逐像素一致”这条核心承诺在尺寸上先就断了，
    // 而按尺寸断言的 e2e/视觉用例全在拿一个缩过水的基准做比较。
    //
    // 现在：给了 `work_area_override`（要复现“小屏高 DPI”的场景）才铺开；
    // 没给就如实报 `Unsupported`——上层会退回请求尺寸（应用注释里正是这么写的：
    // “无头/拿不到屏幕不是错误：退回请求尺寸”）。
    if (work_area_w_ <= 0 || work_area_h_ <= 0) {
      return unexpected(ErrorCode::Unsupported, "无头后端没有工作区概念（未设置覆盖值）");
    }
    const math::Size work = work_area_logical();
    const math::Size min_size = min_logical_size();
    if (work.width <= 0.0f || work.height <= 0.0f) {
      return unexpected(ErrorCode::Unsupported, "未设置工作区");
    }
    const float limit_w = std::max(min_size.width, work.width * 0.92f);
    const float limit_h = std::max(min_size.height, work.height * 0.92f);
    // 与 win32 同口径：**铺开到工作区**，不是“只夹上限”。
    const int target_w = static_cast<int>(std::lround(limit_w));
    const int target_h = static_cast<int>(std::lround(limit_h));
    if (target_w == width_ && target_h == height_) return ok();
    width_ = std::max(1, target_w);
    height_ = std::max(1, target_h);
    // 重建面（与 set_device_scale 同一条路径）。
    WindowOptions options;
    options.width = width_;
    options.height = height_;
    options.scale = scale_;
    options.renderer = renderer_name_;
    detail::SurfaceChoice choice = detail::create_surface(options, renderer_name_);
    if (choice.surface == nullptr) return unexpected(ErrorCode::Unsupported, "重建绘制面失败");
    surface_ = std::move(choice.surface);
    return ok();
  }
  /// 无头没有“屏幕位置”这个概念：如实报 `Unsupported`（不假装做了）。
  auto center_window() -> Status override {
    return unexpected(ErrorCode::Unsupported, "无头后端没有屏幕位置");
  }
  /// 工作区尺寸（由 Application 通过 WindowOptions 传入；0 = 等同逻辑尺寸）。
  void set_work_area(int w, int h) noexcept {
    work_area_w_ = w > 0 ? w : width_;
    work_area_h_ = h > 0 ? h : height_;
  }

  auto set_device_scale(float scale) -> Status override {
    if (scale <= 0.0f) return unexpected(ErrorCode::Invalid, "DPI 缩放必须为正数");
    // ## 语义：**页内缩放**（与 `platform_win32.cpp::set_device_scale` 逐字同源）
    //
    // ```
    // 物理尺寸 A = 常量（**不重建**绘制面）
    // 逻辑视口 U = A / scale      ← 放大一档 U 变小 → 视野变小
    // 绘制倍率 d = A / U = scale
    // ```
    //
    // 旧实现把逻辑尺寸当常量、按 `逻辑 × scale` **重建面**（那是系统缩放语义），
    // 于是三个后端对同一个调用有三个结果，而“页面缩放”这条语义在 Linux 上
    // 根本不存在（`tools/linux_dpi_button_check.py` 第②条判据把错的那个写成了契约）。
    //
    // 为何无头必须与 win32 同口径：无头是所有 e2e/视觉用例的基准，
    // “无头与真窗口一致”是框架承诺；两条路径分家就会让“切档后内容铺满”这种判据
    // 在两个后端得出**相反**结论。
    scale_ = scale;
    if (surface_ == nullptr) return ok();
    // 绘制面保持**物理尺寸不变**，只把绘制倍率换掉（逻辑视口随之变小/变大）。
    surface_->set_device_scale(scale);
    // 内容整帧失效（旧内容是按旧倍率画的，留着就是“字与布局两套密度”）。
    surface_->clear(math::Color{0, 0, 0, 0});
    // 应用接管绘制倍率：之后系统缩放只记录不叠加（见 `apply_system_scale`）。
    app_scale_override_ = true;
    return ok();
  }

  /// **系统缩放跟随**：逻辑视口不变，物理尺寸 = 逻辑 × 新 scale（重建绘制面）。
  ///
  /// 与上面那条的差别正是“谁不变”：这里不变的是**布局**（窗口里的东西不会
  /// 因为换屏或少显示几行）。
  ///
  /// ⚠ 但它仍然遵守“不叠加”：应用调过 `set_device_scale` 后，本方法只记新值不改渲染
  /// （否则用户按了 2x、系统又是 1.25，两者相乘变 2.5x——那不是任何一个按钮上的数字）。
  auto apply_system_scale(float scale) -> Status override {
    if (scale <= 0.0f) return unexpected(ErrorCode::Invalid, "DPI 缩放必须为正数");
    if (app_scale_override_) {
      // 只记新值不改渲染（不叠加）。
      return ok();
    }
    scale_ = scale;
    if (surface_ == nullptr) return ok();
    // 逻辑尺寸是常量 ⇒ 换 DPI 就是换整块面（与旧 `set_device_scale` 同一实现）。
    WindowOptions options;
    options.width = width_;
    options.height = height_;
    options.scale = scale_;
    options.renderer = renderer_name_;
    detail::SurfaceChoice choice = detail::create_surface(options, renderer_name_);
    if (choice.surface == nullptr) return unexpected(ErrorCode::Unsupported, "重建绘制面失败");
    surface_ = std::move(choice.surface);
    renderer_note_ = std::move(choice.note);
    surface_->clear(math::Color{0, 0, 0, 0});
    return ok();
  }

 private:
  int width_{1280};
  int height_{720};
  /// 工作区尺寸（无头模拟“屏幕多大”；0 表未设）——见 `work_area_logical`。
  int work_area_w_{0};
  int work_area_h_{0};
  float scale_{1.0f};
  /// 应用是否已显式选过档位（= 它接管了绘制倍率，系统缩放不再叠加）。
  bool app_scale_override_{false};
  std::string title_{};
  std::string clipboard_{};
  std::uint64_t frames_{0};
  std::unique_ptr<raster::Surface> surface_{};
  std::string renderer_name_{"software"};
  std::string renderer_note_{};
};

}  // namespace

namespace detail {

/// 运行时库探测（**不产生链接期依赖**）：候选名用 `:` 分隔（如
/// `libX11.so.6:libX11.so`），返回第一个可加载的名字；都不行返回空串。
///
/// 先试带版本号的 soname（发行版安装的形态），再试无版本的开发名。
/// 两者都探不到就如实返回空串，调用方据此报"未探测到"，而不是链接期炸掉。
///
/// 落点说明：本文件是 L14 的**已登记豁免点**（`CONVENTIONS.md` §8：「需 `dlopen`
/// 做运行时后端探测——而这正是 §10 第 1 条『平台后端一律运行时探测（不产生链接期依赖）』
/// 的实现处」）。四个后端共用这一份，避免"探测口径分家"（两处对同一台机器给出
/// 不同答案是最难查的一类不一致）。
[[nodiscard]] auto library_available(std::string_view candidates) -> std::string {
#if defined(_WIN32)
  // Windows 平台库由系统保证存在，用系统目录下的存在性判断即可
  const std::string name(candidates.substr(0, candidates.find(':')));
  const std::string path = fs::join("C:/Windows/System32", name);
  return fs::exists(path) ? name : std::string{};
#else
  for (const auto candidate : st::split(candidates, ':')) {
    if (candidate.empty()) continue;
    void* handle = ::dlopen(std::string(candidate).c_str(), RTLD_LAZY | RTLD_LOCAL);
    if (handle != nullptr) {
      ::dlclose(handle);
      return std::string(candidate);
    }
  }
  return {};
#endif
}

}  // namespace detail

auto has_display() noexcept -> bool {
#if defined(_WIN32)
  // Windows 有窗口系统是常态（无 DISPLAY 概念）；真正的"无头"由 `--headless` 显式指定。
  return true;
#else
  const auto check = [](const char* name) {
    const auto value = fs::read_env(name);
    return value.has_value() && !value->empty();
  };
  return check("DISPLAY") || check("WAYLAND_DISPLAY");
#endif
}

auto is_xwayland_session() noexcept -> bool {
#if defined(_WIN32)
  return false;
#else
  const auto has_env = [](const char* name) {
    const auto value = fs::read_env(name);
    return value.has_value() && !value->empty();
  };
  return has_env("DISPLAY") && has_env("WAYLAND_DISPLAY");
#endif
}

auto probe_backend() -> std::string {
  if (!has_display()) return "headless";
#if defined(_WIN32)
  return "win32";
#else
  // ## Xwayland 会话必须优先走 Wayland（2026-11-29 实测定论，用户报“不只是字体”）
  //
  // `DISPLAY` 与 `WAYLAND_DISPLAY` **同时存在**，基本只意味着一种情况：当前是
  // Wayland 会话，X 应用跑在 **Xwayland** 上（真 X11 会话里没有 WAYLAND_DISPLAY）。
  //
  // 而 Xwayland 以 `-rootless` 运行时，它的 `DisplayWidth/Height` **不是真实分辨率**，
  // 而是一块合成器划给它的虚拟画布。实测（GNOME 46 / 1920×1080@1.25）：
  //   `xrandr` 报 **3072×1728**（= 1920×1.6，既不是 1.0 也不是 1.25，靠猜算不出来）
  // 而应用信了它：要铺满工作区就按 3072 建窗 → 合成器再把整个窗口压回暗屏尺寸
  // → **界面（不只字）整体缩小到约 65%**，与同屏原生应用完全不成比例。
  //
  // 旧实现只问“libX11 在不在库”——那在 Wayland 桌面上**永远为真**（一般装了
  // Xwayland 兼容层），于是默认总是选中 x11，Wayland 后端永远走不到。
  // 这正是为什么“所有测试都指定了 `--backend wayland`”掩盖了这个缺陷。
  if (is_xwayland_session() &&
      !detail::library_available("libwayland-client.so.0").empty()) {
    return "wayland";
  }
  if (!detail::library_available("libX11.so.6:libX11.so").empty()) return "x11";
  if (!detail::library_available("libwayland-client.so.0").empty()) return "wayland";
  return "headless";
#endif
}

auto system_display_scale() noexcept -> float {
#if defined(_WIN32)
  return win32_display_scale();
#else
  // 无“系统显示缩放”概念：1.0（与窗口后端在无 DPI 概念平台上的默认一致）。
  return 1.0f;
#endif
}

auto resolve_present_area(math::IntRect region, float scale, int width, int height) noexcept
    -> math::IntRect {
  const auto clamp_axis = [](int value, int limit) { return std::clamp(value, 0, limit); };
  if (width <= 0 || height <= 0) return math::IntRect{};
  if (region.is_empty()) return math::IntRect{0, 0, width, height};
  const double factor = scale > 0.0f ? static_cast<double>(scale) : 1.0;
  // 左/上向下取整、右/下向上取整：**向外取整**——宁可多发一列也不能漏一条边缘
  // （`round` 会把 100.4 的右缘收成 100，漏掉半像素，表现为“动一下边缘就缺一条”）。
  const int left = clamp_axis(static_cast<int>(std::floor(static_cast<double>(region.x) * factor)),
                              width);
  const int top = clamp_axis(static_cast<int>(std::floor(static_cast<double>(region.y) * factor)),
                             height);
  const int right = clamp_axis(
      static_cast<int>(std::ceil(static_cast<double>(region.x + region.width) * factor)), width);
  const int bottom = clamp_axis(
      static_cast<int>(std::ceil(static_cast<double>(region.y + region.height) * factor)), height);
  if (right <= left || bottom <= top) return math::IntRect{};
  return math::IntRect{left, top, right - left, bottom - top};
}

auto centered_origin(math::IntRect window, math::IntRect work_area) noexcept -> math::IntPoint {
  // 空或无效输入：退回工作区左上角（“至少不要把窗口推出去”）。
  if (work_area.is_empty()) return math::IntPoint{0, 0};
  // 剩余空间的一半；摆不下时为负 → 夹到 0（贴齐工作区左上角，不推到屏外）。
  const int slack_x = (work_area.width - window.width) / 2;
  const int slack_y = (work_area.height - window.height) / 2;
  const int offset_x = slack_x > 0 ? slack_x : 0;
  const int offset_y = slack_y > 0 ? slack_y : 0;
  // 工作区本身的偏移要加上：多显示器下副屏的工作区原点不在 (0,0)。
  return math::IntPoint{work_area.x + offset_x, work_area.y + offset_y};
}

auto monitor_fill_rect(math::IntRect monitor) noexcept -> math::IntRect {
  // “铺满”= 直接用显示器矩形：位置与尺寸都不动。
  //
  // 这里**故意什么都不算**：曾经想“留 1px 避免 DWM 圆角”——圆角是 DWM 给**有边框窗口**
  // 加的，自绘窗框（`decorations=false`）本来就申请不到它（`apply_dwm_window_shadow`
  // 里同时关掉了 Win11 圆角）；留边反而是自找的一条缝。
  //
  // 唯一要处理的是空输入：退化尺寸的显示器（虚拟显示器/远程会话偶发 0×0）
  // 传进来时返回空矩形，调用方据此**跳过**而不是拿一个畸形矩形去 SetWindowPos。
  return monitor;
}

auto create_backend(std::string_view name) -> Result<std::unique_ptr<Backend>> {
  const std::string requested = name.empty() ? probe_backend() : std::string(name);
  if (requested == "headless") {
    return std::unique_ptr<Backend>(std::make_unique<HeadlessBackend>());
  }
  if (requested == "x11") {
#if defined(_WIN32)
    return unexpected(ErrorCode::Unsupported, "x11 后端仅在 POSIX 宿主可用");
#else
    if (!has_display()) {
      return unexpected(ErrorCode::Unsupported, "存在 libX11 但无 DISPLAY 环境变量（无桌面会话）");
    }
    return create_x11_backend();
#endif
  }
  if (requested == "wayland") {
#if defined(_WIN32)
    return unexpected(ErrorCode::Unsupported, "wayland 后端仅在 POSIX 宿主可用");
#else
    return create_wayland_backend();
#endif
  }
  if (requested == "win32") {
#if defined(_WIN32)
    return create_win32_backend();
#else
    return unexpected(ErrorCode::Unsupported, "win32 后端仅在 Windows 宿主可用");
#endif
  }
  return unexpected(ErrorCode::Invalid, std::format("未知后端: {}", requested));
}

/// 公共入口（声明见 `shell.hpp`）：四个后端共用的"更快"判据。
/// 实现住 `backend_util.cpp`（单一真源），这里只做转发——于是"更快怎么算"
/// 只定义一处，窗口与离屏、四个后端不会得出不同结论。
[[nodiscard]] auto benchmark_surface(raster::Surface& target, int runs) -> double {
  return detail::benchmark_surface_impl(target, runs);
}

}  // namespace st::shell
