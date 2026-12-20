/// `Tooltip` 的实现（从 `feedback.cpp` 聚合文件拆出，2026-12-20）。

#include "st/ui/components/feedback/tooltip.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <span>
#include <utility>
#include <optional>

#include "st/core/string.hpp"
#include "st/raster/paint.hpp"
#include "st/math/path.hpp"
#include "st/ui/graphics/icon.hpp"
#include "st/ui/text/text_port.hpp"

#include "../components_internal.hpp"

namespace st::ui {

using components_internal::fill_round_rect;
using components_internal::text_port_of;
using components_internal::tone_from_name;

// —— Tooltip ——

Tooltip::Tooltip(std::string text) : text_(std::move(text)) {
  style_.background = math::Color{0, 0, 0, 0};
}

void Tooltip::set_text(std::string text) {
  if (text_ == text) return;
  text_ = std::move(text);
  mark_layout_dirty();
}

void Tooltip::set_target_rect(math::Rect rect) {
  target_ = rect;
  mark_layout_dirty();
}

void Tooltip::set_viewport(math::Size size) {
  if (viewport_.width == size.width && viewport_.height == size.height) return;
  viewport_ = size;
  mark_layout_dirty();
}

void Tooltip::set_active(bool active) {
  if (active_ == active) return;
  active_ = active;
  mark_dirty();
}

void Tooltip::apply_theme(const Theme& theme) {
  const Metrics& metrics = theme.metrics();
  style_.background = math::Color{0, 0, 0, 0};  // 气泡底自绘（见 fill_round_rect 说明）
  style_.color = theme.colors().text;
  style_.border_color = math::Color{0, 0, 0, 0};
  style_.border_width = 0.0f;
  style_.radius = kRadius;
  style_.shadow = shadow_md(theme);
  style_.font_size = metrics.font_xs;
  // **Regular，不用 Medium**：提示气泡是一小块实色底，Medium 的合成加粗在它上面
  // 会压得发脏（用户：“活动栏按钮提示和侧栏面板标题不要用黑体，看起来有点脏”）。
  // 气泡只需“看得清”，不需要“加重”——轻一点反而更干净。
  style_.font_weight = FontWeight::Regular;
  style_.text_align = TextAlign::Center;
  style_.padding = math::Insets::symmetric(kPaddingX, kPaddingY);
  // 显式排版覆盖最后回放（与 Text/Button 同口径）：气泡文本走 paint_text（读 style_）。
  apply_text_overrides();
}

void Tooltip::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty()) return;
  fill_round_rect(canvas, bounds_, style_.radius, context.theme.colors().surface);
  paint_text(context, canvas, text_, content_box());
}

void Tooltip::measure(const RenderContext& context, const Constraints& constraints) {
  const TextPort& port = text_port_of(context);
  float width = port.measure_width(text_, style_.font_size) + kPaddingX * 2.0f;
  float height = port.line_height(style_.font_size) + kPaddingY * 2.0f;
  if (constraints.max_width < kUnbounded) width = std::min(width, constraints.max_width);
  if (constraints.max_height < kUnbounded) height = std::min(height, constraints.max_height);
  measured_ = math::Size{width, height};
}

void Tooltip::arrange(const RenderContext& context, math::Rect rect) {
  (void)context;
  bounds_ = rect;
  if (!target_.is_empty()) {
    const float width = measured_.width > 0.0f ? measured_.width : rect.width;
    const float height = measured_.height > 0.0f ? measured_.height : rect.height;
    const bool has_viewport = viewport_.width > 0.0f && viewport_.height > 0.0f;
    const float limit_w = has_viewport ? viewport_.width : 0.0f;
    const float limit_h = has_viewport ? viewport_.height : 0.0f;

    // —— 水平定位：优先**向外展开到目标右/左侧**，而不是居中 ——
    //
    // 居中适合工具栏图标（上下都有空间），但活动栏是**贴左缘的竖条**：
    // 居中后气泡会盖住它上方/下方的其他按钮（用户明确要求：“提示要放到右侧，
    // 不要遮挡活动栏的其他按钮”）。
    //
    // 规则：
    //   · 目标中心在左半屏 → 放它**右侧**（`target.right + kGap`）；
    //   · 在右半屏 → 放**左侧**（`target.x - width - kGap`）；
    //   · 居中（±kCenterBand 内，如标题栏中间的菜单）→ 仍用居中。
    // 垂直方向对侧向气泡**与目标垂直居中**（贴边栏时气泡对着那一行，指向最清楚）。
    constexpr float kCenterBand = 60.0f;   // 目标中心距中线多少以内算“居中”
    const float center_x = has_viewport ? limit_w * 0.5f : target_.center().x;
    const float off = target_.center().x - center_x;
    float x = 0.0f;
    float y = 0.0f;
    bool sideways = false;
    if (has_viewport && std::abs(off) > kCenterBand) {
      sideways = true;
      if (off < 0.0f) {
        x = target_.right() + kGap;          // 左半屏：向右展开
        if (x + width > limit_w) x = target_.x - width - kGap;   // 右边放不下 → 反过来
      } else {
        x = target_.x - width - kGap;        // 右半屏：向左展开
        if (x < 0.0f) x = target_.right() + kGap;                // 左边放不下 → 反过来
      }
      y = target_.center().y - height * 0.5f;   // 侧向：与目标垂直居中
    } else {
      // 居中风格：上方放，放不下则放下方
      x = target_.center().x - width * 0.5f;
      y = target_.y - height - kGap;
      if (y < 0.0f) y = target_.bottom() + kGap;
    }

    // 夹到**视口内**（`viewport_` 由调用方给）。
    //
    // ⚠ 不能用 `arrange` 收到的 `rect` 当视口：`OverlayLayout::Stack` 传的是
    // **气泡自身尺寸**的矩形，拿它算 `right()-width` 恒为 0，x 会被钉在 0。
    //
    // 未设视口（`viewport_` 为零，如单测/离屏）时**不做钳制**。
    if (has_viewport) {
      const float max_x = std::max(0.0f, limit_w - width);
      const float max_y = std::max(0.0f, limit_h - height);
      if (!sideways) {
        // 居中风格才需要“贴边时改为靠边对齐”，侧向放置已经向外展开了
        const float centered_x = x;
        x = std::clamp(x, 0.0f, max_x);
        if (x - centered_x > 0.5f) {
          x = std::clamp(target_.x, 0.0f, max_x);
        } else if (centered_x > max_x) {
          x = std::clamp(target_.right() - width, 0.0f, max_x);
        }
      } else {
        x = std::clamp(x, 0.0f, max_x);
      }
      y = std::clamp(y, 0.0f, max_y);
    }
    bounds_ = math::Rect{x, y, width, height};
  }
  layout_dirty_ = false;
}

void Tooltip::paint_impl(const RenderContext& context, raster::Surface& canvas) const {
  if (!active_ && !hovered_) return;
  // ⚠ 这里必须是 `Element::paint_impl`（直接画基类内容），**不是** `Element::paint`：
  // `paint` 会再虚派发到本函数 → 无限递归 → 栈溢出（0xC00000FD）。
  // 实测（2026-11-02）：`ui_badge_chip_avatar` 的嵌套 Tooltip 触发，分片 4 整片崩溃；
  // 单跑不崩只是栈余量碰巧够——加了几帧栈开销（帧剖析埋点）就过临界了。
  // 这也说明该缺陷一直存在，只是藏在栈余量里。
  Element::paint_impl(context, canvas);
}

auto Tooltip::hit_test(math::Point point) const noexcept -> bool {
  if (!active_ && !hovered_) return false;
  return bounds_.contains(point);
}

auto Tooltip::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "text" || name == "value") return text_;
  if (name == "active") return std::string(active_ ? kFlagTrue : "false");
  if (name == "target") {
    return std::format("{},{},{},{}", target_.x, target_.y, target_.width, target_.height);
  }
  return Element::get_property(name);
}

auto Tooltip::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "text" || name == "value") {
    set_text(std::string(value));
    return true;
  }
  if (name == "active") {
    const auto parsed = st::parse_bool(value);
    if (!parsed.has_value()) return false;
    set_active(*parsed);
    return true;
  }
  if (name == "target") {
    const std::vector<std::string_view> parts = st::split(value, ',');
    if (parts.size() != 4U) return false;
    math::Rect rect;
    const auto parse = [&parts](std::size_t index) -> std::optional<float> {
      const auto parsed = st::parse_f64(st::trim(parts[index]));
      if (!parsed.has_value()) return std::nullopt;
      return static_cast<float>(*parsed);
    };
    const auto x = parse(0);
    const auto y = parse(1);
    const auto width = parse(2);
    const auto height = parse(3);
    if (!x.has_value() || !y.has_value() || !width.has_value() || !height.has_value()) return false;
    rect.x = *x;
    rect.y = *y;
    rect.width = *width;
    rect.height = *height;
    set_target_rect(rect);
    return true;
  }
  return Element::set_property(name, value);
}

auto Tooltip::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"text", "value", "active", "target"});
}

auto Tooltip::property_schema() const -> std::span<const PropertyDesc> {
  static constexpr PropertyDesc kDescs[] = {
      {.name = "text", .type = PropertyType::Text, .summary = "提示文字（与 value 同义）"},
      {.name = "active", .type = PropertyType::Boolean, .summary = "是否显示"},
      {.name = "target",
       .type = PropertyType::Text,
       .summary = "锚点矩形（x,y,w,h 四段逗号分隔；与 target_id 二选一）"},
  };
  return kDescs;
}

}  // namespace st::ui

ST_UI_COMPONENT_IMPL(::st::ui::Tooltip);
