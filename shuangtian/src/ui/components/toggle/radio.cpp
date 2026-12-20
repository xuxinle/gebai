/// `Radio` 的实现（从 `toggle.cpp` 聚合文件拆出，2026-12-20）。

#include "st/ui/components/toggle/radio.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>
#include <optional>
#include "st/core/string.hpp"
#include "st/raster/canvas.hpp"
#include "st/raster/paint.hpp"
#include "st/math/path.hpp"
#include "st/ui/text/text_port.hpp"
#include "../components_internal.hpp"

namespace st::ui {

using components_internal::paint_focus_ring;
using components_internal::paint_outline;
using components_internal::text_port_of;

namespace {

// —— 几何常量（颜色/间距/字号一律取自 `context.theme` 的 token，此处只留几何与动效常量）——
constexpr float k_box_size = 18.0f;         // 复选框/单选框指示器边长
constexpr float k_box_radius_max = 5.0f;    // 指示器圆角上限（`min(radius_sm, 5)`）
constexpr float k_check_stroke = 2.0f;      // 对勾线宽
constexpr float k_ring_stroke = 2.0f;       // 单选框外圈线宽（选中态加粗）
constexpr float k_radio_dot_radius = 4.5f;  // 单选框内点半径
constexpr float k_track_width = 40.0f;      // 开关轨道宽
constexpr float k_track_height = 22.0f;     // 开关轨道高
constexpr float k_knob_size = 20.0f;        // 开关滑块直径
constexpr float k_knob_inset = 1.0f;        // 滑块外缘与轨道内缘的留白
constexpr float k_glow_alpha = 0.24f;       // 按压时指示器的柔光（primary 派生）

/// 缓出曲线已上提到 `st::ui::ease_out(theme, t)`（主题令牌驱动）。
/// 原先这里是私有实现，而 `tabs.cpp` 另写了一份——两份只要有一处被调成
/// `²` 或 `⁴`，两个控件的节奏就不一致了（见 `Metrics::motion_ease_out_power`）。

/// 左对齐、垂直居中的单行标签（超出以省略号收尾）。
void paint_label(const RenderContext& context, raster::Surface& canvas, std::string_view text,
                 math::Rect box, float size, math::Color color) {
  if (text.empty() || box.is_empty() || box.width <= 0.0f) return;
  const TextPort& port = text_port_of(context);
  const std::string clipped = port.ellipsize(text, size, box.width);
  if (clipped.empty()) return;
  const float line = port.line_height(size);
  port.draw(canvas, clipped, math::Point{box.x, box.y + (box.height - line) * 0.5f}, size, color);
}

/// 指示器旁的标签盒（与指示器同行，左侧让出 gap）。
[[nodiscard]] auto label_box_after(math::Rect indicator, math::Rect bounds, float gap) -> math::Rect {
  const float left = indicator.right() + gap;
  return math::Rect{left, bounds.y, std::max(0.0f, bounds.right() - left), bounds.height};
}

/// 控件自身尺寸（指示器 + 间距 + 标签 + 上下留白，留白容纳焦点环）。
/// 标签字号用回放后的 `style_.font_size`（排版覆盖生效时宽度跟着变，不截字）。
[[nodiscard]] auto control_size(const RenderContext& context, const TextPort& port, float marker_width,
                                const std::string& label, const Style& style) -> math::Size {
  const Metrics& metrics = context.theme.metrics();
  const float pad = metrics.space_xs;
  const float font = style.font_size > 0.0f ? style.font_size : metrics.font_base;
  const float line = port.line_height(font);
  float width = pad * 2.0f + marker_width;
  if (!label.empty()) width += metrics.space_sm + port.measure_width(label, font);
  return math::Size{width, std::max(k_box_size, line) + pad * 2.0f};
}

/// 标签取色：显式文字色覆盖（DSL `BoxProps::color/hex_color`）盖过可用/禁用色
///（Checkbox/Radio/Switch 三件共用，与 Badge 同口径）。
[[nodiscard]] auto label_color(const Element& element, const Palette& colors) -> math::Color {
  if (const auto& override_color = element.text_color_override();
      override_color.has_value()) {
    return *override_color;
  }
  return element.enabled() ? colors.text : colors.text_faint;
}

/// 夹取到布局约束（组件自算尺寸后自行收敛，与容器约束保持一致）。
[[nodiscard]] auto fit_size(math::Size size, const Style& style, const Constraints& constraints)
    -> math::Size {
  float width = std::clamp(size.width, style.min_width, style.max_width);
  float height = std::clamp(size.height, style.min_height, style.max_height);
  if (constraints.max_width < kUnbounded) width = std::min(width, constraints.max_width);
  if (constraints.max_height < kUnbounded) height = std::min(height, constraints.max_height);
  return math::Size{width, height};
}

/// 把主题 token 落到 `style_`（外观真相由 `paint_content` 按四态解析；此处固定字体/圆角/透明底色）。
void sync_style(Element& element, const RenderContext& context, float radius) {
  const Palette& colors = context.theme.colors();
  Style& style = element.style();
  style.font_size = context.theme.metrics().font_base;
  // 字重 **Regular**：开关旁边的标签是常规控件文案（用户：“除了特别需要
  // 突出的 UI 元素都不要用黑体”）。
  style.font_weight = FontWeight::Regular;
  style.color = element.enabled() ? colors.text : colors.text_faint;
  style.radius = radius;
  style.background = math::Color{0, 0, 0, 0};  // 指示器自绘，控件自身透明
  style.border_width = 0.0f;
  style.border_color = math::Color{0, 0, 0, 0};
  style.align_items = Align::Center;
  // 显式排版覆盖最后回放（与 Text/Button 同口径；三件套 Checkbox/Radio/Switch
  // 共用本助手，一处回放三件生效）。字号覆盖同步改标签度量（control_size
  // 在本函数之后跑，读的是回放后的 style_.font_size，宽度跟随不截字）。
  element.apply_text_overrides();
}

}  // namespace

Radio::Radio(std::string label) : label_(std::move(label)) { set_focusable(true); }

void Radio::set_label(std::string label) {
  if (label_ == label) return;
  label_ = std::move(label);
  mark_layout_dirty();
}

void Radio::set_checked(bool value) noexcept {
  if (checked_ == value) return;
  checked_ = value;
  mark_dirty();
}

/// 单选语义：点击/激活即「选中」，已选中时为幂等空操作（不会取消选中）。

void Radio::toggle() {
  if (checked_ || !enabled_) return;
  checked_ = true;
  mark_dirty();
  if (on_change) on_change(true);
}

auto Radio::indicator_rect(const RenderContext& context) const -> math::Rect {
  const float pad = context.theme.metrics().space_xs;
  const float side = std::min(k_box_size, std::max(bounds_.height, 0.0f));
  return math::Rect{bounds_.x + pad, bounds_.y + (bounds_.height - side) * 0.5f, side, side};
}

void Radio::measure(const RenderContext& context, const Constraints& constraints) {
  sync_style(*this, context, k_box_size * 0.5f);  // 圆形：圆角 = 半径
  const TextPort& port = text_port_of(context);
  measured_ = fit_size(control_size(context, port, k_box_size, label_, style_), style_, constraints);
}

void Radio::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty()) return;
  const Palette& colors = context.theme.colors();
  const Metrics& metrics = context.theme.metrics();
  const math::Rect box = indicator_rect(context);
  if (box.is_empty()) return;

  const float radius = std::min(box.width, box.height) * 0.5f;
  math::Color face = colors.surface;
  math::Color border = colors.border;
  math::Color dot = colors.primary;
  if (!enabled_) {
    face = checked_ ? colors.primary_soft : colors.surface_alt;
    border = colors.border;
    dot = colors.text_faint;
  } else if (checked_) {
    face = colors.surface;
    border = pressed_ ? colors.primary_active
                      : (hovered_ ? colors.primary_hover : colors.primary);
    dot = border;
  } else {
    face = pressed_ ? colors.surface_sunken : (hovered_ ? colors.surface_alt : colors.surface);
    border = hovered_ ? colors.border_strong : colors.border;
  }

  canvas.fill_circle(box.center(), radius, raster::Paint::solid(face));
  math::Path circle;
  circle.add_circle(box.center(), std::max(radius - k_ring_stroke * 0.5f, 0.0f));
  canvas.stroke_path(circle, raster::Paint::solid(border), k_ring_stroke);
  if (checked_) {
    const float inner = std::max(radius - k_ring_stroke, 0.0f);
    canvas.fill_circle(box.center(), std::min(k_radio_dot_radius, inner), raster::Paint::solid(dot));
  }

  const float gap = label_.empty() ? 0.0f : metrics.space_sm;
  paint_label(context, canvas, label_, label_box_after(box, bounds_, gap), style_.font_size,
              label_color(*this, colors));
  if (focused_ && box.width > 0.0f) {
    // 圆弧描边在交点处靠圆头连接补形，故环画在指示器外沿（半径夹取见 `paint_focus_ring`）。
    paint_focus_ring(context, canvas, box, radius);
  }
}

auto Radio::on_event(const RenderContext& context, Event& event) -> bool {
  (void)context;
  if (!enabled_) return false;
  switch (event.kind) {
    case EventKind::HoverIn:
    case EventKind::HoverOut:
      mark_dirty();
      return false;
    case EventKind::MouseDown:
      cycle_consumed_ = false;
      mark_dirty();
      return true;
    case EventKind::MouseUp:
    case EventKind::Click:
    case EventKind::DoubleClick:
    case EventKind::TripleClick:
      mark_dirty();
      if (cycle_consumed_) return true;
      cycle_consumed_ = true;
      toggle();
      return true;
    case EventKind::KeyDown:
      if (event.key == "Enter" || event.key == " " || event.key == "Space") {
        toggle();
        return true;
      }
      return false;
    default: return false;
  }
}

void Radio::activate() { toggle(); }

auto Radio::semantics_text() const -> std::string { return label_; }

auto Radio::semantics_value() const -> std::string { return checked_ ? "true" : "false"; }

auto Radio::semantics_flags() const -> SemanticsFlags {
  SemanticsFlags flags = Element::semantics_flags();
  flags.checked = checked_;
  return flags;
}

auto Radio::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "checked" || name == "value") return std::string(checked_ ? "true" : "false");
  if (name == "label" || name == "text") return label_;
  return Element::get_property(name);
}

auto Radio::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "checked" || name == "value") {
    const auto flag = parse_bool(value);
    if (!flag.has_value()) return false;
    set_checked(*flag);
    return true;
  }
  if (name == "label" || name == "text") {
    set_label(std::string(value));
    return true;
  }
  return Element::set_property(name, value);
}

auto Radio::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"checked", "value", "label"});
}

auto Radio::property_schema() const -> std::span<const PropertyDesc> {
  static constexpr PropertyDesc kDescs[] = {
      {.name = "checked", .type = PropertyType::Boolean, .summary = "是否选中（同组单选由 RadioGroup 管）"},
      {.name = "label", .type = PropertyType::Text, .summary = "右侧标签文字"},
  };
  return kDescs;
}


// ————————————————— Switch —————————————————

}  // namespace st::ui

ST_UI_COMPONENT_IMPL(::st::ui::Radio);
