/// `Spinner` 的实现（从 `feedback.cpp` 聚合文件拆出，2026-12-20）。

#include "st/ui/components/feedback/spinner.hpp"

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

/// 圆弧采样点（几何用 `math::Path::add_arc` 求，再取折线点用于环形填充）。
[[nodiscard]] auto arc_points(math::Point center, float radius, float start_degrees,
                             float end_degrees) -> std::vector<math::Point> {
  math::Path arc;
  arc.add_arc(center, radius, start_degrees, end_degrees);
  std::vector<math::Point> points;
  for (const math::Polyline& polyline : arc.flatten(0.25f)) {
    points.insert(points.end(), polyline.points.begin(), polyline.points.end());
  }
  return points;
}

}  // namespace

// —— Spinner ——

Spinner::Spinner(float diameter) : diameter_(diameter > 0.0f ? diameter : kDiameter) {}

void Spinner::set_diameter(float diameter) {
  const float clamped = diameter > 0.0f ? diameter : kDiameter;
  if (diameter_ == clamped) return;
  diameter_ = clamped;
  mark_layout_dirty();
  request_theme_refresh();
}

void Spinner::set_tone(Tone tone) {
  if (tone_ == tone) return;
  tone_ = tone;
  mark_dirty();
  request_theme_refresh();
}

auto Spinner::phase_degrees(double time_seconds) const noexcept -> float {
  const double turns = time_seconds / static_cast<double>(kPeriodSeconds);
  const double fraction = turns - std::floor(turns);
  return static_cast<float>(fraction * 360.0);
}

void Spinner::apply_theme(const Theme& theme) {
  style_.background = math::Color{0, 0, 0, 0};
  style_.border_color = math::Color{0, 0, 0, 0};
  style_.border_width = 0.0f;
  style_.radius = 0.0f;
  style_.width = diameter_;
  style_.height = diameter_;
  style_.color = tone_color(theme, tone_);
  style_.font_size = theme.metrics().font_xs;
}

void Spinner::measure(const RenderContext& context, const Constraints& constraints) {
  (void)context;
  float side = diameter_;
  if (constraints.max_width < kUnbounded) side = std::min(side, constraints.max_width);
  if (constraints.max_height < kUnbounded) side = std::min(side, constraints.max_height);
  measured_ = math::Size{side, side};
}

void Spinner::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  const float side = std::min(bounds_.width, bounds_.height);
  if (side <= 0.0f) return;
  const float thickness = std::min(kStroke, side * 0.25f);
  const float radius = (side - thickness) * 0.5f;
  if (radius <= 0.0f) return;

  // 3/4 圆弧：内外两条 `add_arc` 折线闭合成环形（raster 层 stroke 在曲线顶点处
  // 的圆头子路径现况下会被负绕向抵消，故直接闭合成可填充的环形，端点更干净）。
  const float start = phase_degrees(context.time_seconds);
  const float end = start + kSweepDegrees;
  const math::Point center = bounds_.center();
  const auto outer_points = arc_points(center, radius + thickness * 0.5f, start, end);
  const auto inner_points =
      arc_points(center, std::max(0.5f, radius - thickness * 0.5f), end, start);
  if (outer_points.size() < 2U || inner_points.size() < 2U) return;

  math::Path ring;
  ring.move_to(outer_points.front());
  for (std::size_t index = 1; index < outer_points.size(); ++index) {
    ring.line_to(outer_points[index]);
  }
  for (const math::Point& point : inner_points) ring.line_to(point);
  ring.close();
  canvas.fill_path(ring, raster::Paint::solid(tone_color(context.theme, tone_)));
}

auto Spinner::semantics_text() const -> std::string { return "loading"; }
auto Spinner::semantics_value() const -> std::string { return "loading"; }

auto Spinner::get_property(std::string_view name) const -> std::optional<std::string> {
  // 直径类：主名 `diameter`（旧 `size` 兼容）
  if (name == "diameter") return std::format("{}", diameter_);
  if (name == "tone") return std::string(tone_name(tone_));
  return Element::get_property(name);
}

auto Spinner::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "diameter") {
    const auto parsed = st::parse_f64(value);
    if (!parsed.has_value()) return false;
    set_diameter(static_cast<float>(*parsed));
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

auto Spinner::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"size", "diameter", "tone"});
}

auto Spinner::property_schema() const -> std::span<const PropertyDesc> {
  static constexpr std::string_view kTones[] = {"default", "muted",   "faint",  "primary",
                                               "accent",  "success", "warning", "danger",
                                               "on_primary"};
  static constexpr PropertyDesc kDescs[] = {
      {.name = "diameter",
       .type = PropertyType::Number,
       .min_value = 8.0f,
       .max_value = 96.0f,
       .step = 1.0f,
       .summary = "直径（px，不是字号）"},
      {.name = "tone",
       .type = PropertyType::Choice,
       .summary = "语义色调",
       .choices = kTones},
  };
  return kDescs;
}

}  // namespace st::ui

ST_UI_COMPONENT_IMPL(::st::ui::Spinner);
