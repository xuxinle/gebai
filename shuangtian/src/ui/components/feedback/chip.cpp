/// `Chip` 的实现（从 `feedback.cpp` 聚合文件拆出，2026-12-20）。

#include "st/ui/components/feedback/chip.hpp"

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

// —— Chip ——

Chip::Chip(std::string text, bool closable) : text_(std::move(text)), closable_(closable) {
  style_.background = math::Color{0, 0, 0, 0};
  set_text_selectable(true);
}

void Chip::set_text(std::string text) {
  if (text_ == text) return;
  text_ = std::move(text);
  mark_layout_dirty();
}

void Chip::set_dot(bool dot) {
  if (dot_ == dot) return;
  dot_ = dot;
  mark_layout_dirty();
}

void Chip::set_closable(bool closable) {
  if (closable_ == closable) return;
  closable_ = closable;
  mark_layout_dirty();
}

void Chip::set_tone(Tone tone) {
  if (tone_ == tone) return;
  tone_ = tone;
  mark_dirty();
  request_theme_refresh();
}

auto Chip::close_area() const noexcept -> math::Rect {
  const float x = bounds_.right() - kPaddingX - kCloseArea;
  return math::Rect{x, bounds_.y + (bounds_.height - kCloseArea) * 0.5f, kCloseArea, kCloseArea};
}

auto Chip::text_area() const noexcept -> math::Rect {
  float x = bounds_.x + kPaddingX;
  if (dot_) x += kDotSize + kGap;
  float right = bounds_.right() - kPaddingX;
  if (closable_) right = close_area().x - kGap;
  const float width = right - x;
  return math::Rect{x, bounds_.y, width > 0.0f ? width : 0.0f, bounds_.height};
}

void Chip::apply_theme(const Theme& theme) {
  const Metrics& metrics = theme.metrics();
  style_.background = math::Color{0, 0, 0, 0};  // 胶囊底自绘（见 fill_round_rect 说明）
  style_.color = tone_color(theme, tone_);
  style_.radius = metrics.radius_pill;
  style_.font_size = metrics.font_sm;
  style_.font_weight = FontWeight::Medium;
  style_.text_align = TextAlign::Start;
  style_.height = kHeight;
  style_.padding = math::Insets{};
  style_.border_color = math::Color{0, 0, 0, 0};
  style_.border_width = 0.0f;
  // 显式排版覆盖最后回放（与 Text/Button 同口径）：Chip 的文本同样走 paint_text。
  apply_text_overrides();
}

void Chip::measure(const RenderContext& context, const Constraints& constraints) {
  const TextPort& port = text_port_of(context);
  float width = kPaddingX + port.measure_width(text_, style_.font_size);
  if (dot_) width += kDotSize + kGap;
  if (closable_) width += kGap + kCloseArea;
  width += kPaddingX;
  width = std::max(width, kHeight * 2.0f);
  if (constraints.max_width < kUnbounded) width = std::min(width, constraints.max_width);
  width = std::clamp(width, style_.min_width, style_.max_width);

  float height = style_.has_explicit_height() ? style_.height : kHeight;
  height = std::clamp(height, style_.min_height, style_.max_height);
  if (constraints.max_height < kUnbounded) height = std::min(height, constraints.max_height);
  measured_ = math::Size{width, height};
}

void Chip::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty()) return;
  const Palette& colors = context.theme.colors();
  fill_round_rect(canvas, bounds_, style_.radius, tone_soft_color(context.theme, tone_));
  if (dot_) {
    const math::Point center{bounds_.x + kPaddingX + kDotSize * 0.5f, bounds_.center().y};
    const math::Rect dot{center.x - kDotSize * 0.5f, center.y - kDotSize * 0.5f, kDotSize, kDotSize};
    fill_round_rect(canvas, dot, kDotSize * 0.5f, tone_color(context.theme, tone_));
  }
  paint_text(context, canvas, text_, text_area());
  if (closable_) {
    const math::Rect area = close_area();
    const math::Rect glyph{area.center().x - kCloseGlyph * 0.5f,
                           area.center().y - kCloseGlyph * 0.5f, kCloseGlyph, kCloseGlyph};
    Icon::draw(canvas, "close", glyph, hovered_ ? colors.text : colors.text_faint, 1.5f);
  }
}

auto Chip::on_event(const RenderContext& context, Event& event) -> bool {
  (void)context;
  const bool clicked = is_click_family(event.kind);
  if (event.kind == EventKind::MouseDown || clicked) {
    if (closable_ && close_area().contains(event.position)) {
      if (on_close) on_close();
      event.handled = true;
      return true;
    }
    if (clicked && bounds_.contains(event.position)) {
      if (on_click) on_click();
      event.handled = true;
      return true;
    }
    return bounds_.contains(event.position);
  }
  return false;
}

auto Chip::hit_test(math::Point point) const noexcept -> bool { return bounds_.contains(point); }

auto Chip::semantics_value() const -> std::string { return std::string(tone_name(tone_)); }

auto Chip::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "text" || name == "value") return text_;
  if (name == "tone") return std::string(tone_name(tone_));
  if (name == "dot") return std::string(dot_ ? kFlagTrue : "false");
  if (name == "closable") return std::string(closable_ ? kFlagTrue : "false");
  return Element::get_property(name);
}

auto Chip::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "text" || name == "value") {
    set_text(std::string(value));
    return true;
  }
  if (name == "tone") {
    const auto parsed = tone_from_name(value);
    if (!parsed.has_value()) return false;
    set_tone(*parsed);
    return true;
  }
  if (name == "dot" || name == "closable") {
    const auto parsed = st::parse_bool(value);
    if (!parsed.has_value()) return false;
    if (name == "dot") {
      set_dot(*parsed);
    } else {
      set_closable(*parsed);
    }
    return true;
  }
  return Element::set_property(name, value);
}

auto Chip::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"text", "value", "tone", "dot", "closable"});
}

auto Chip::property_schema() const -> std::span<const PropertyDesc> {
  static constexpr std::string_view kTones[] = {"default", "muted",   "faint",  "primary",
                                               "accent",  "success", "warning", "danger",
                                               "on_primary"};
  static constexpr PropertyDesc kDescs[] = {
      {.name = "text", .type = PropertyType::Text, .summary = "文字（与 value 同义）"},
      {.name = "tone",
       .type = PropertyType::Choice,
       .summary = "语义色调",
       .choices = kTones},
      {.name = "dot", .type = PropertyType::Boolean, .summary = "前置状态圆点"},
      {.name = "closable", .type = PropertyType::Boolean, .summary = "是否显示关闭按钮"},
  };
  return kDescs;
}

}  // namespace st::ui

ST_UI_COMPONENT_IMPL(::st::ui::Chip);
