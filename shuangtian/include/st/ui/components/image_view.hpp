#pragma once

/// @file image_view.hpp
/// @brief `ImageView`：位图展示（PNG / JPEG，按**魔数**识别，不信扩展名）。
///
/// ## 为什么需要它
///
/// 框架里此前没有任何"把一张图摆到界面上"的通用组件。各处需要图片时只能自己
/// 用 `codec::decode_image_file` + `raster::Canvas` + `draw_canvas` 拼一遍，
/// 而这一路上有三件容易各写错的事：
///
/// 1. **坐标系**：`Canvas::draw_canvas_at` 收**物理像素**、`draw_canvas` 收**逻辑坐标**
///    ——直接混用会让贴图在高 DPI 下向右下溢出（`title_bar` 那条真实缺陷）；
/// 2. **缩放策略**：`contain`（整图可见、留白）/ `cover`（铺满、裁切）/ `fill`
///    （拉伸变形）/ `none`（原始尺寸、超出裁切）四者语义不同，混着写就会出现
///    "预览图被拉扁"或"缩略图把主体裁掉了"；
/// 3. **解码失败如实上报**：把失败当成"空图"画出来，界面上只是一块空白——
///    用户无从知道是文件坏了、格式不支持，还是路径写错了。
///
/// ## 内容源（两档，都是一等）
///
/// ```cpp
/// view.set_source_file("shot.png");   // 从磁盘读（解码一次，缓存 RGBA）
/// view.set_source_bytes(png_bytes);   // 内存字节（截图、剪贴板、生成的图）
/// ```
///
/// 两者都是"打开一个新源"：成功则清掉旧的失败原因，失败则**保留**旧图并置
/// `error()`（与主流图片控件一致——加载失败不该让已有画面消失）。
///
/// ## 缩放策略（`fit`，属性面可写）
///
/// | 值 | 语义 |
/// |---|---|
/// | `contain`（默认） | 保持宽高比，整图可见，留白居中 |
/// | `cover` | 保持宽高比，铺满视口，超出裁切（居中） |
/// | `fill` | 拉伸到视口，**不保持**宽高比 |
/// | `none` | 原始尺寸，超出裁切（居中） |
///
/// 全部策略都按组件的圆角（`style_.radius`）裁切：图片不裁会盖住卡片的圆角，
/// 看着像"边框没画"。
///
/// ## 属性面
///
/// **可写**：`src`（文件路径，写空 = 清空）、`fit`、`placeholder`（无图时显示的文案）。
/// **只读**：`image_width` / `image_height`（源图像素尺寸）、`format`、`loaded`（`true`/`false`）、
/// `error`（最后一次失败原因，成功时为空）。
///
/// 为何源图尺寸叫 `image_width` 而不是 `width`：`width` / `height` 是**基类的几何属性**
/// （元素自己的布局尺寸）。同名两种含义会让 `get width` 的回答取决于谁先返回——
/// 调试时永远会错一次。

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "st/math/geometry.hpp"
#include "st/raster/canvas.hpp"
#include "st/ui/core/component_registry.hpp"
#include "st/ui/core/element.hpp"

namespace st::ui {

/// 位图展示组件。
class ImageView : public Element {
 public:
  /// 缩放策略（见文件头那张表）。
  enum class Fit : std::uint8_t {
    Contain,
    Cover,
    Fill,
    None,
  };

  ImageView();
  ~ImageView() override;

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "ImageView"; }
  [[nodiscard]] auto role() const noexcept -> Role override { return Role::Image; }

  // ── 内容源 ──

  /// 从磁盘文件加载（按**内容**识别 PNG/JPEG，不看扩展名）。
  /// 返回 false 时 `error()` 给出原因，且**保留**上一次成功的图。
  auto set_source_file(std::string_view path) -> bool;
  /// 从内存字节加载（截图 / 剪贴板 / 程序生成）。
  auto set_source_bytes(std::span<const std::uint8_t> bytes) -> bool;
  /// 清空内容（`error()` 一并清掉）。
  void clear_source();

  [[nodiscard]] auto has_image() const noexcept -> bool;
  /// 源图尺寸（逻辑像素无关；就是解码出来的像素数）。无图时为 0。
  [[nodiscard]] auto source_size() const noexcept -> math::Size;
  /// 识别到的格式（`"png"` / `"jpeg"`；无图时为空）。
  [[nodiscard]] auto format() const -> const std::string& { return format_; }
  /// 最后一次失败原因（成功加载后清空）。
  [[nodiscard]] auto error() const -> const std::string& { return error_; }
  /// 当前文件路径（用 `set_source_bytes` 时为空）。
  [[nodiscard]] auto source_path() const -> const std::string& { return path_; }

  // ── 展示 ──

  void set_fit(Fit fit);
  [[nodiscard]] auto fit() const noexcept -> Fit { return fit_; }
  void set_placeholder(std::string text);
  [[nodiscard]] auto placeholder() const -> const std::string& { return placeholder_; }

  /// 图在组件内的落点（`arrange` 后有效；自动化可据它断言"有没有居中/有没有裁掉"）。
  [[nodiscard]] auto image_rect() const noexcept -> math::Rect { return image_rect_; }

  void apply_theme(const Theme& theme) override;
  void measure(const RenderContext& context, const Constraints& constraints) override;
  void arrange(const RenderContext& context, math::Rect rect) override;
  void paint_content(const RenderContext& context, raster::Surface& canvas) const override;
  [[nodiscard]] auto semantics_text() const -> std::string override;
  [[nodiscard]] auto get_property(std::string_view name) const -> std::optional<std::string> override;
  auto set_property(std::string_view name, std::string_view value) -> bool override;
  [[nodiscard]] auto property_names() const -> std::vector<std::string_view> override;
  /// 只读属性（`get` 能读、`set` 不生效）：源图尺寸 / 格式 / 加载结果 / 失败原因。
  [[nodiscard]] auto readonly_property_names() const -> std::vector<std::string_view> override;
  /// 属性**描述**（数据驱动面板用；与 `set_property` 同源）。
  [[nodiscard]] auto property_schema() const -> std::span<const PropertyDesc> override;
  auto invoke_action(std::string_view action, std::string_view argument) -> bool override;

  /// 策略短名（稳定；属性面与日志共用）。
  [[nodiscard]] static constexpr auto fit_name(Fit fit) noexcept -> std::string_view {
    switch (fit) {
      case Fit::Contain: return "contain";
      case Fit::Cover: return "cover";
      case Fit::Fill: return "fill";
      case Fit::None: return "none";
    }
    return "contain";
  }

 private:
  /// 把源图摆进 `bounds_`（`arrange`/`paint` 共用同一份算法——两处各算一遍
  /// 必然漂移，而漂移的表现是"图看着偏了半像素"这种没法追的观感差异）。
  void compute_image_rect();

  /// 解码产物的软件画布（`draw_canvas` 需要 `Surface` 源）。
  ///
  /// 为何用 `Canvas` 而不是自己存 RGBA 再逐像素贴：`Canvas` 就是框架的画布类型，
  /// `replace_rgba8` 一条调用就把直通 RGBA 变成可合成的预乘缓冲，而
  /// `draw_canvas` 的双线性缩放/不透明度/混合模式全部现成。
  std::unique_ptr<raster::Canvas> bitmap_{};
  std::string path_{};
  std::string format_{};
  std::string error_{};
  std::string placeholder_{"（无图片）"};
  Fit fit_{Fit::Contain};
  math::Color placeholder_color_{};
  mutable math::Rect image_rect_{};
};

}  // namespace st::ui

ST_UI_COMPONENT(::st::ui::ImageView, "ImageView")
