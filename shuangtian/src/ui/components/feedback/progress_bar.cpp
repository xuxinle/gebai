/// `ProgressBar` 的实现（从 `feedback.cpp` 聚合文件拆出，2026-12-20）。

#include "st/ui/components/feedback/progress_bar.hpp"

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

namespace {

/// 进度解析：`"0.5"` 视为比例，`"50%"` 视为百分比。
[[nodiscard]] auto parse_progress(std::string_view value) -> std::optional<float> {
  std::string_view text = st::trim(value);
  bool percent = false;
  if (!text.empty() && text.back() == '%') {
    percent = true;
    text.remove_suffix(1);
  }
  const auto parsed = st::parse_f64(st::trim(text));
  if (!parsed.has_value()) return std::nullopt;
  const auto ratio = static_cast<float>(*parsed);
  return math::clamp01(percent ? ratio / 100.0f : ratio);
}

}  // namespace

// —— ProgressBar ——

ProgressBar::ProgressBar(float value) : value_(math::clamp01(value)) {
  style_.background = math::Color{0, 0, 0, 0};
}

void ProgressBar::set_value(float value) {
  const float clamped = math::clamp01(value);
  if (clamped == value_) return;
  value_ = clamped;
  mark_dirty();
}

void ProgressBar::set_tone(Tone tone) {
  if (tone_ == tone) return;
  tone_ = tone;
  mark_dirty();
}

void ProgressBar::apply_theme(const Theme& theme) {
  const Metrics& metrics = theme.metrics();
  style_.background = math::Color{0, 0, 0, 0};
  style_.border_color = math::Color{0, 0, 0, 0};
  style_.border_width = 0.0f;
  style_.radius = kTrackHeight * 0.5f;
  style_.height = kTrackHeight;
  style_.color = theme.colors().text;
  style_.font_size = metrics.font_xs;
}

void ProgressBar::measure(const RenderContext& context, const Constraints& constraints) {
  (void)context;
  float width = constraints.max_width < kUnbounded ? constraints.max_width : 160.0f;
  if (style_.has_explicit_width()) width = style_.width;
  width = std::clamp(width, style_.min_width, style_.max_width);
  if (constraints.max_width < kUnbounded) width = std::min(width, constraints.max_width);

  float height = style_.has_explicit_height() ? style_.height : kTrackHeight;
  height = std::clamp(height, style_.min_height, style_.max_height);
  if (constraints.max_height < kUnbounded) height = std::min(height, constraints.max_height);
  measured_ = math::Size{width, height};
}

void ProgressBar::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty()) return;
  const Theme& theme = context.theme;
  const Palette& colors = theme.colors();
  const float radius = std::min(bounds_.width, bounds_.height) * 0.5f;

  fill_round_rect(canvas, bounds_, radius, colors.surface_sunken);

  const float filled = bounds_.width * value_;
  if (filled <= 0.0f) return;
  const math::Rect fill{bounds_.x, bounds_.y, filled, bounds_.height};
  const math::Color from = tone_color(theme, tone_);
  const math::Color to = tone_ == Tone::Primary ? colors.primary_hover : from.lighten(0.18f);
  const raster::Gradient gradient = raster::Gradient::linear(
      math::Point{fill.x, fill.y}, math::Point{fill.right(), fill.y},
      std::vector<raster::GradientStop>{raster::GradientStop{0.0f, from},
                                        raster::GradientStop{1.0f, to}});
  fill_round_rect(canvas, fill, radius, raster::Paint::with_gradient(gradient));
}

auto ProgressBar::semantics_text() const -> std::string { return "progress"; }

auto ProgressBar::semantics_value() const -> std::string {
  const auto percent = static_cast<int>(std::lround(value_ * 100.0f));
  return std::format("{}%", percent);
}

auto ProgressBar::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "value") return std::format("{}", value_);
  if (name == "tone") return std::string(tone_name(tone_));
  if (name == "text") return semantics_value();
  return Element::get_property(name);
}

auto ProgressBar::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "value") {
    const auto parsed = parse_progress(value);
    if (!parsed.has_value()) return false;
    set_value(*parsed);
    return true;
  }
  if (name == "tone") {
    const auto parsed = tone_from_name(value);
    if (!parsed.has_value()) return false;
    set_tone(*parsed);
    return true;
  }
  return Element::set_property(name, value);
}

auto ProgressBar::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"value", "tone", "text"});
}

auto ProgressBar::property_schema() const -> std::span<const PropertyDesc> {
  // `value` 与 `set_value` 同源（夹到 [0,1]）；`tone` 的候选就是 `Tone` 的枚举名
  // （`tone_from_name` 认的那一套）——写多了会让面板生成一个“选了不生效”的下拉。
  static constexpr std::string_view kTones[] = {"default", "muted",  "faint", "primary",
                                               "accent",  "success", "warning", "danger",
                                               "on_primary"};
  static constexpr PropertyDesc kDescs[] = {
      {.name = "value",
       .type = PropertyType::Number,
       .min_value = 0.0f,
       .max_value = 1.0f,
       .step = 0.01f,
       .summary = "完成度（0~1）"},
      {.name = "tone",
       .type = PropertyType::Choice,
       .summary = "语义色调",
       .choices = kTones},
      {.name = "text", .type = PropertyType::Text, .summary = "内联文字（空 = 只画条）"},
  };
  return kDescs;
}

auto ProgressBar::invoke_action(std::string_view action, std::string_view argument) -> bool {
  if (action == "set_value") {
    const auto parsed = parse_progress(argument);
    if (!parsed.has_value()) return false;
    set_value(*parsed);
    return true;
  }
  return Element::invoke_action(action, argument);
}

}  // namespace st::ui

ST_UI_COMPONENT_IMPL(::st::ui::ProgressBar);
