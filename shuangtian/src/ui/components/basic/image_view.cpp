#include "st/ui/components/basic/image_view.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <memory>
#include <optional>
#include <utility>

#include "st/codec/image.hpp"
#include "st/core/string.hpp"
#include "st/raster/canvas.hpp"
#include "st/raster/paint.hpp"
#include "st/ui/text/text_port.hpp"
#include "st/ui/style/theme.hpp"

#include "../components_internal.hpp"

namespace st::ui {

using components_internal::fill_round_rect;
using components_internal::text_port_of;

ImageView::ImageView() = default;
ImageView::~ImageView() = default;

// ————————————————————————————————————————————————————————————————————————————
// 内容源
// ————————————————————————————————————————————————————————————————————————————

auto ImageView::set_source_file(std::string_view path) -> bool {
  const std::string trimmed(st::trim(path));
  if (trimmed.empty()) {
    clear_source();
    return true;   // “设成空”是合法请求，不是失败
  }
  auto decoded = st::codec::decode_image_file(trimmed);
  if (!decoded.has_value()) {
    // **保留旧图**：加载失败让已有画面消失，比留着上一张更难用
    //（用户重选文件时往往先点错一次）。
    //
    // 路径**仍写进去**："src 是这个值"与"这张图解码成功"是两件事，
    // 而 `set_property("src")` 返回 true 的语义是前者（失败原因在 `error` 里）。
    // 不写的话 `get src` 读回旧路径，而用户看到的报错说的是新选的路径——
    // 两处信息矛盾，排查时无从下手。
    path_ = trimmed;
    error_ = decoded.error().to_string();
    mark_dirty();
    return false;
  }
  const st::codec::DecodedImage& image = *decoded;
  auto canvas = std::make_unique<raster::Canvas>(image.width, image.height, 1.0f);
  if (!canvas->replace_rgba8(image.rgba, image.width, image.height)) {
    error_ = std::format("图片缓冲尺寸不符：{}x{}", image.width, image.height);
    mark_dirty();
    return false;
  }
  bitmap_ = std::move(canvas);
  path_ = trimmed;
  format_ = image.format;
  error_.clear();
  compute_image_rect();
  mark_layout_dirty();   // 固有尺寸变了 → 父级排版要重来（`contain` 下尤其）
  return true;
}

auto ImageView::set_source_bytes(std::span<const std::uint8_t> bytes) -> bool {
  if (bytes.empty()) {
    clear_source();
    return true;
  }
  auto decoded = st::codec::decode_image(bytes);
  if (!decoded.has_value()) {
    error_ = decoded.error().to_string();
    mark_dirty();
    return false;
  }
  const st::codec::DecodedImage& image = *decoded;
  auto canvas = std::make_unique<raster::Canvas>(image.width, image.height, 1.0f);
  if (!canvas->replace_rgba8(image.rgba, image.width, image.height)) {
    error_ = std::format("图片缓冲尺寸不符：{}x{}", image.width, image.height);
    mark_dirty();
    return false;
  }
  bitmap_ = std::move(canvas);
  path_.clear();
  format_ = image.format;
  error_.clear();
  compute_image_rect();
  mark_layout_dirty();
  return true;
}

void ImageView::clear_source() {
  bitmap_.reset();
  path_.clear();
  format_.clear();
  error_.clear();
  image_rect_ = math::Rect{};
  mark_layout_dirty();
}

auto ImageView::has_image() const noexcept -> bool { return bitmap_ != nullptr; }

auto ImageView::source_size() const noexcept -> math::Size {
  if (bitmap_ == nullptr) return math::Size{0.0f, 0.0f};
  return math::Size{static_cast<float>(bitmap_->physical_width()),
                    static_cast<float>(bitmap_->physical_height())};
}

// ————————————————————————————————————————————————————————————————————————————
// 展示
// ————————————————————————————————————————————————————————————————————————————

void ImageView::set_fit(Fit fit) {
  if (fit_ == fit) return;
  fit_ = fit;
  compute_image_rect();
  mark_dirty();
}

void ImageView::set_placeholder(std::string text) {
  if (placeholder_ == text) return;
  placeholder_ = std::move(text);
  mark_dirty();
}

void ImageView::compute_image_rect() {
  image_rect_ = math::Rect{};
  if (bitmap_ == nullptr) return;
  const math::Size source = source_size();
  if (source.width <= 0.0f || source.height <= 0.0f) return;
  const float box_w = bounds_.width;
  const float box_h = bounds_.height;
  if (box_w <= 0.0f || box_h <= 0.0f) return;

  switch (fit_) {
    case Fit::Fill:
      image_rect_ = bounds_;
      return;
    case Fit::None:
      // 原始尺寸、居中、超出裁切（与 CSS `object-fit: none` 同口径）。
      image_rect_ = math::Rect{bounds_.x + (box_w - source.width) * 0.5f,
                               bounds_.y + (box_h - source.height) * 0.5f, source.width,
                               source.height};
      return;
    case Fit::Contain:
    case Fit::Cover: {
      const float scale_x = box_w / source.width;
      const float scale_y = box_h / source.height;
      // contain 取小（整图装得下）、cover 取大（铺满）。
      const float scale = fit_ == Fit::Contain ? std::min(scale_x, scale_y)
                                               : std::max(scale_x, scale_y);
      const float draw_w = source.width * scale;
      const float draw_h = source.height * scale;
      image_rect_ = math::Rect{bounds_.x + (box_w - draw_w) * 0.5f,
                               bounds_.y + (box_h - draw_h) * 0.5f, draw_w, draw_h};
      return;
    }
  }
}

// ————————————————————————————————————————————————————————————————————————————
// 布局
// ————————————————————————————————————————————————————————————————————————————

void ImageView::apply_theme(const Theme& theme) {
  style_.background = math::Color{0, 0, 0, 0};
  style_.border_color = math::Color{0, 0, 0, 0};
  style_.border_width = 0.0f;
  style_.color = theme.colors().text_muted;
  placeholder_color_ = theme.colors().text_faint;
  style_.font_size = theme.metrics().font_sm;
}

void ImageView::measure(const RenderContext& context, const Constraints& constraints) {
  // 有图时用**源图的固有尺寸**做首选（无约束下就该按原尺寸摆）；
  // 没图时给一个能看见占位文案的方块。
  math::Size preferred{160.0f, 120.0f};
  if (bitmap_ != nullptr) {
    preferred = source_size();
    if (preferred.width <= 0.0f || preferred.height <= 0.0f) preferred = math::Size{160.0f, 120.0f};
  }
  float width = style_.has_explicit_width() ? style_.width : preferred.width;
  float height = style_.has_explicit_height() ? style_.height : preferred.height;
  // 无约束的那一轴按宽高比反算（否则拉伸 stretch 会让 `contain` 变成"先变形再装"）。
  if (bitmap_ != nullptr && !style_.has_explicit_width() && !style_.has_explicit_height() &&
      constraints.max_width < kUnbounded && constraints.max_height < kUnbounded) {
    const float source_w = preferred.width;
    const float source_h = preferred.height;
    if (source_w > 0.0f && source_h > 0.0f) {
      const float scale = std::min(constraints.max_width / source_w, constraints.max_height / source_h);
      width = source_w * scale;
      height = source_h * scale;
    }
  }
  if (constraints.max_width < kUnbounded) width = std::min(width, constraints.max_width);
  if (constraints.max_height < kUnbounded) height = std::min(height, constraints.max_height);
  width = std::clamp(width, style_.min_width, style_.max_width);
  height = std::clamp(height, style_.min_height, style_.max_height);
  // 没图但给了占位文案：高度至少容下一行（否则文案会被裁成半行）。
  if (bitmap_ == nullptr) {
    const TextPort& port = text_port_of(context);
    const float line = port.line_height(style_.font_size);
    if (height < line) height = line;
  }
  measured_ = math::Size{width, height};
}

void ImageView::arrange(const RenderContext& context, math::Rect rect) {
  Element::arrange(context, rect);
  compute_image_rect();
}

// ————————————————————————————————————————————————————————————————————————————
// 绘制
// ————————————————————————————————————————————————————————————————————————————

void ImageView::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty()) return;
  // 圆角裁切：图片自己不会照顾容器圆角（实测：不裁时四角是直角，看着像
  // “卡片的圆角没画出来”）。`ScrollView` / `HtmlView` 同一手法。
  const float radius = std::max(style_.radius, 0.0f);
  if (radius > 0.0f) {
    canvas.push_clip_rounded_rect(bounds_, radius);
  } else {
    canvas.push_clip_rect(bounds_);
  }
  if (bitmap_ != nullptr && !image_rect_.is_empty()) {
    // `draw_canvas` 的 destination 是**逻辑坐标**（内部按 device_scale 换算）——
    // 用 `draw_canvas_at` 会把 x/y 再乘一次缩放（那是物理像素入口）。
    canvas.draw_canvas(*bitmap_, image_rect_);
  } else if (!placeholder_.empty()) {
    const TextPort& port = text_port_of(context);
    const float line = port.line_height(style_.font_size);
    const float width = port.measure_width(placeholder_, style_.font_size);
    const math::Point at{bounds_.x + std::max((bounds_.width - width) * 0.5f, 0.0f),
                         bounds_.y + std::max((bounds_.height - line) * 0.5f, 0.0f)};
    port.draw(canvas, placeholder_, at, style_.font_size, placeholder_color_);
  }
  canvas.pop_clip();
}

auto ImageView::semantics_text() const -> std::string {
  if (!error_.empty()) return std::format("图片加载失败：{}", error_);
  if (bitmap_ == nullptr) return placeholder_;
  const math::Size size = source_size();
  return std::format("图片 {}x{}{}", static_cast<int>(size.width), static_cast<int>(size.height),
                     path_.empty() ? std::string() : std::format(" · {}", path_));
}

// ————————————————————————————————————————————————————————————————————————————
// 属性面
// ————————————————————————————————————————————————————————————————————————————

auto ImageView::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "src" || name == "path") return path_;
  if (name == "fit") return std::string(fit_name(fit_));
  if (name == "placeholder") return placeholder_;
  if (name == "loaded") return std::string(bitmap_ != nullptr ? kFlagTrue : "false");
  if (name == "format") return format_;
  if (name == "error") return error_;
  // ⚠ **不能叫 `width` / `height`**：那两个是基类的**几何**属性（元素自己的
  // 布局尺寸），本组件声明成“源图像素宽高”会让 `get width` 的回答取决于
  // 谁先 branch——两处同名、两种含义，调试时永远会错一次。
  if (name == "image_width") return std::format("{}", static_cast<int>(source_size().width));
  if (name == "image_height") return std::format("{}", static_cast<int>(source_size().height));
  return Element::get_property(name);
}

auto ImageView::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "src" || name == "path") {
    (void)set_source_file(value);
    // 加载失败也返回 true：**“把 src 设成这个值”这件事已经生效**，
    // 失败原因在 `error` 里如实暴露（返回 false 会让 `set` 回包说“没写进去”，
    // 而实际路径已写、只是解码失败——那是两种不同的状态，不能混）。
    return true;
  }
  if (name == "fit") {
    const std::string text(st::trim(value));
    if (text == "contain") set_fit(Fit::Contain);
    else if (text == "cover") set_fit(Fit::Cover);
    else if (text == "fill" || text == "stretch") set_fit(Fit::Fill);
    else if (text == "none" || text == "original") set_fit(Fit::None);
    else return false;
    return true;
  }
  if (name == "placeholder") {
    set_placeholder(std::string(value));
    return true;
  }
  return Element::set_property(name, value);
}

auto ImageView::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"src", "path", "fit", "placeholder"});
}

auto ImageView::readonly_property_names() const -> std::vector<std::string_view> {
  return Element::with_universal_readonly(
      {"loaded", "format", "error", "image_width", "image_height"});
}

auto ImageView::property_schema() const -> std::span<const PropertyDesc> {
  static constexpr std::string_view kFits[] = {"contain", "cover", "fill", "none"};
  static constexpr PropertyDesc kDescs[] = {
      {.name = "src", .type = PropertyType::Text, .summary = "图片文件路径（空 = 清空）"},
      {.name = "fit",
       .type = PropertyType::Choice,
       .summary = "缩放策略（contain 整图可见 / cover 铺满裁切 / fill 拉伸 / none 原始）",
       .choices = kFits},
      {.name = "placeholder", .type = PropertyType::Text, .summary = "无图时的文案"},
  };
  return kDescs;
}

auto ImageView::invoke_action(std::string_view action, std::string_view argument) -> bool {
  if (action == "clear") {
    clear_source();
    return true;
  }
  if (action == "reload") {
    if (path_.empty()) return false;
    return set_source_file(path_);
  }
  if (action == "load") {
    (void)set_source_file(argument);
    return true;
  }
  return Element::invoke_action(action, argument);
}

}  // namespace st::ui

// ── 组件登记（`st/ui/core/component_registry.hpp`）────────────────────────
ST_UI_COMPONENT_IMPL(::st::ui::ImageView);
