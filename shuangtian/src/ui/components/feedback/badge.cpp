/// `Badge` 的实现（从 `feedback.cpp` 聚合文件拆出，2026-12-20）。

#include "st/ui/components/feedback/badge.hpp"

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

// —— Badge ——

Badge::Badge(std::string text, Tone tone) : text_(std::move(text)), tone_(tone) {
  set_text_selectable(true);
}

void Badge::set_text(std::string text) {
  if (text_ == text) return;
  text_ = std::move(text);
  mark_layout_dirty();
}

void Badge::set_tone(Tone tone) {
  if (tone_ == tone) return;
  tone_ = tone;
  mark_dirty();
  request_theme_refresh();
}

void Badge::apply_theme(const Theme& theme) {
  const Metrics& metrics = theme.metrics();
  style_.background = math::Color{0, 0, 0, 0};  // 胶囊底自绘（见 fill_round_rect 说明）
  style_.color = tone_color(theme, tone_);
  style_.radius = metrics.radius_pill;
  style_.font_size = metrics.font_xs;
  style_.font_weight = FontWeight::Medium;
  style_.text_align = TextAlign::Center;
  style_.height = kHeight;
  style_.padding = math::Insets::symmetric(kPaddingX, 0.0f);
  style_.border_color = math::Color{0, 0, 0, 0};
  style_.border_width = 0.0f;
  // 显式排版覆盖最后回放（与 Text/Button 同口径）：Badge 画字走 paint_text（读
  // style_），覆盖不回放就是"设了颜色首帧对、下一帧被主题盖回"。
  apply_text_overrides();
}

void Badge::measure(const RenderContext& context, const Constraints& constraints) {
  const TextPort& port = text_port_of(context);
  float width = port.measure_width(text_, style_.font_size) + style_.padding.horizontal();
  width = std::max(width, kHeight);
  if (constraints.max_width < kUnbounded) width = std::min(width, constraints.max_width);
  width = std::clamp(width, style_.min_width, style_.max_width);

  float height = style_.has_explicit_height() ? style_.height : kHeight;
  height = std::clamp(height, style_.min_height, style_.max_height);
  if (constraints.max_height < kUnbounded) height = std::min(height, constraints.max_height);
  measured_ = math::Size{width, height};
}

void Badge::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  fill_round_rect(canvas, bounds_, style_.radius, tone_soft_color(context.theme, tone_));
  paint_text(context, canvas, text_, content_box());
}

auto Badge::semantics_value() const -> std::string { return std::string(tone_name(tone_)); }

auto Badge::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "text" || name == "value") return text_;
  if (name == "tone") return std::string(tone_name(tone_));
  return Element::get_property(name);
}

auto Badge::set_property(std::string_view name, std::string_view value) -> bool {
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
  return Element::set_property(name, value);
}

auto Badge::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"text", "value", "tone"});
}

auto Badge::property_schema() const -> std::span<const PropertyDesc> {
  static constexpr std::string_view kTones[] = {"default", "muted",   "faint",  "primary",
                                               "accent",  "success", "warning", "danger",
                                               "on_primary"};
  static constexpr PropertyDesc kDescs[] = {
      {.name = "text", .type = PropertyType::Text, .summary = "文字（与 value 同义）"},
      {.name = "tone",
       .type = PropertyType::Choice,
       .summary = "语义色调",
       .choices = kTones},
  };
  return kDescs;
}

}  // namespace st::ui

ST_UI_COMPONENT_IMPL(::st::ui::Badge);
