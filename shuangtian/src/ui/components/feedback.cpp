#include "st/ui/components/feedback.hpp"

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

#include "components_internal.hpp"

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


// —— Avatar ——

Avatar::Avatar(std::string name, float size)
    : name_(std::move(name)), size_(size > 0.0f ? size : kMedium) {
  style_.background = math::Color{0, 0, 0, 0};
  style_.width = size_;
  style_.height = size_;
  style_.radius = size_ * 0.5f;
  style_.text_align = TextAlign::Center;
}

void Avatar::set_name(std::string name) {
  if (name_ == name) return;
  name_ = std::move(name);
  mark_dirty();
}

void Avatar::set_size(float size) {
  const float clamped = size > 0.0f ? size : kMedium;
  if (size_ == clamped) return;
  size_ = clamped;
  style_.width = size_;
  style_.height = size_;
  style_.radius = size_ * 0.5f;
  style_.font_size = std::max(10.0f, size_ * 0.42f);
  mark_layout_dirty();
}

auto Avatar::initials() const -> std::string {
  std::size_t index = 0;
  char32_t value = 0;
  bool found = false;
  while (index < name_.size()) {
    const Codepoint codepoint = st::decode_utf8(name_, index);
    if (codepoint.bytes == 0U) break;
    if (!st::is_space_codepoint(codepoint.value)) {
      value = codepoint.value;
      found = true;
      break;
    }
  }
  if (!found) return {};
  if (value >= U'a' && value <= U'z') value = value - U'a' + U'A';
  std::string out;
  st::encode_utf8(value, out);
  return out;
}

void Avatar::apply_theme(const Theme& theme) {
  style_.background = math::Color{0, 0, 0, 0};  // 圆形底自绘（见 fill_round_rect 说明）
  style_.color = theme.colors().primary;
  style_.width = size_;
  style_.height = size_;
  style_.radius = size_ * 0.5f;
  style_.font_size = std::max(10.0f, size_ * 0.42f);
  style_.font_weight = FontWeight::SemiBold;
  style_.text_align = TextAlign::Center;
  style_.padding = math::Insets{};
  style_.border_color = math::Color{0, 0, 0, 0};
  style_.border_width = 0.0f;
  // 显式排版覆盖最后回放（与 Text/Button 同口径）：首字母走 paint_text（读 style_）。
  // 字号覆盖会盖过"按头像直径推字号"——那是显式意图，语义上应优先。
  apply_text_overrides();
}

void Avatar::measure(const RenderContext& context, const Constraints& constraints) {
  (void)context;
  float side = size_;
  if (constraints.max_width < kUnbounded) side = std::min(side, constraints.max_width);
  if (constraints.max_height < kUnbounded) side = std::min(side, constraints.max_height);
  measured_ = math::Size{side, side};
}

void Avatar::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  fill_round_rect(canvas, bounds_, style_.radius, context.theme.colors().primary_soft);
  paint_text(context, canvas, initials(), bounds_);
}

auto Avatar::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "name" || name == "text") return name_;
  if (name == "initials") return initials();
  if (name == "diameter") return std::format("{}", size_);
  return Element::get_property(name);
}

auto Avatar::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "name" || name == "text") {
    set_name(std::string(value));
    return true;
  }
  if (name == "diameter") {
    const auto parsed = st::parse_f64(value);
    if (!parsed.has_value()) return false;
    set_size(static_cast<float>(*parsed));
    return true;
  }
  return Element::set_property(name, value);
}

auto Avatar::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"name", "text", "initials", "size"});
}

auto Avatar::property_schema() const -> std::span<const PropertyDesc> {
  static constexpr PropertyDesc kDescs[] = {
      {.name = "name", .type = PropertyType::Text, .summary = "姓名（与 text 同义；取首字母/首字作头像字）"},
      {.name = "size",
       .type = PropertyType::Number,
       .min_value = 16.0f,
       .max_value = 128.0f,
       .step = 1.0f,
       .summary = "直径（px）"},
  };
  return kDescs;
}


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

// ── 组件登记（`st/ui/core/component_registry.hpp`）────────────────────────
//
// 一行一个组件，展开后包含**静态登记**（本 .o 进产物即在 main 前完成注册）
// 与**导入锚点**（`import_components<T>()` 取它的地址，把本 .o 拉进产物）。
// 所以：真的用到组件 → 自动注册；要按名字建 → 另调 import。
ST_UI_COMPONENT_IMPL(::st::ui::ProgressBar);
ST_UI_COMPONENT_IMPL(::st::ui::Spinner);
ST_UI_COMPONENT_IMPL(::st::ui::Badge);
ST_UI_COMPONENT_IMPL(::st::ui::Chip);
ST_UI_COMPONENT_IMPL(::st::ui::Avatar);
ST_UI_COMPONENT_IMPL(::st::ui::Tooltip);
