#include "st/ui/components/toggle.hpp"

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

#include "components_internal.hpp"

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

// ————————————————— Checkbox —————————————————

Checkbox::Checkbox(std::string label) : label_(std::move(label)) { set_focusable(true); }

void Checkbox::set_label(std::string label) {
  if (label_ == label) return;
  label_ = std::move(label);
  mark_layout_dirty();
}

void Checkbox::set_checked(bool value) noexcept {
  if (checked_ == value) return;
  checked_ = value;
  mark_dirty();
}

void Checkbox::toggle() {
  checked_ = !checked_;
  mark_dirty();
  if (on_change) on_change(checked_);
}

auto Checkbox::indicator_rect(const RenderContext& context) const -> math::Rect {
  const float pad = context.theme.metrics().space_xs;
  const float side = std::min(k_box_size, std::max(bounds_.height, 0.0f));
  return math::Rect{bounds_.x + pad, bounds_.y + (bounds_.height - side) * 0.5f, side, side};
}

void Checkbox::measure(const RenderContext& context, const Constraints& constraints) {
  const float radius = std::min(context.theme.metrics().radius_sm, k_box_radius_max);
  sync_style(*this, context, radius);
  const TextPort& port = text_port_of(context);
  measured_ = fit_size(control_size(context, port, k_box_size, label_, style_), style_, constraints);
}

void Checkbox::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty()) return;
  const Palette& colors = context.theme.colors();
  const Metrics& metrics = context.theme.metrics();
  const float radius =
      style_.radius > 0.0f ? style_.radius : std::min(metrics.radius_sm, k_box_radius_max);
  const math::Rect box = indicator_rect(context);
  if (box.is_empty()) return;

  math::Color fill = colors.surface;
  math::Color border = colors.border;
  math::Color mark = colors.on_primary;
  if (!enabled_) {
    fill = checked_ ? colors.primary_soft : colors.surface_alt;
    border = colors.border;
    mark = colors.primary;
  } else if (checked_) {
    fill = pressed_ ? colors.primary_active : (hovered_ ? colors.primary_hover : colors.primary);
    border = fill;
  } else {
    fill = pressed_ ? colors.surface_sunken : (hovered_ ? colors.surface_alt : colors.surface);
    border = hovered_ ? colors.border_strong : colors.border;
  }

  canvas.fill_rect(box, raster::Paint::solid(fill), radius);
  paint_outline(canvas, box, radius, border, metrics.border_width);

  if (checked_) {
    // 两段线对勾（描边式，圆角连接/端帽由光栅器保证）。
    math::Path tick;
    tick.move_to(math::Point{box.x + box.width * 0.27f, box.y + box.height * 0.53f});
    tick.line_to(math::Point{box.x + box.width * 0.44f, box.y + box.height * 0.71f});
    tick.line_to(math::Point{box.x + box.width * 0.74f, box.y + box.height * 0.31f});
    canvas.stroke_path(tick, raster::Paint::solid(mark), k_check_stroke);
  }

  const float gap = label_.empty() ? 0.0f : metrics.space_sm;
  paint_label(context, canvas, label_, label_box_after(box, bounds_, gap), style_.font_size,
              label_color(*this, colors));
  if (focused_) paint_focus_ring(context, canvas, box, radius);
}

auto Checkbox::on_event(const RenderContext& context, Event& event) -> bool {
  (void)context;
  if (!enabled_) return false;
  switch (event.kind) {
    case EventKind::HoverIn:
    case EventKind::HoverOut:
      mark_dirty();
      return false;
    case EventKind::MouseDown:
      cycle_consumed_ = false;  // 新的按压周期
      mark_dirty();
      return true;
    case EventKind::MouseUp:
    case EventKind::Click:
    case EventKind::DoubleClick:
    case EventKind::TripleClick:
      mark_dirty();
      if (cycle_consumed_) return true;  // 同一按压周期内只切换一次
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

void Checkbox::activate() {
  if (!enabled_) return;
  toggle();
}

auto Checkbox::semantics_text() const -> std::string { return label_; }

auto Checkbox::semantics_value() const -> std::string { return checked_ ? "true" : "false"; }

auto Checkbox::semantics_flags() const -> SemanticsFlags {
  SemanticsFlags flags = Element::semantics_flags();
  flags.checked = checked_;
  return flags;
}

auto Checkbox::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "checked" || name == "value") return std::string(checked_ ? "true" : "false");
  if (name == "label" || name == "text") return label_;
  return Element::get_property(name);
}

auto Checkbox::set_property(std::string_view name, std::string_view value) -> bool {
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

auto Checkbox::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"checked", "value", "label"});
}

auto Checkbox::property_schema() const -> std::span<const PropertyDesc> {
  static constexpr PropertyDesc kDescs[] = {
      {.name = "checked", .type = PropertyType::Boolean, .summary = "是否勾选"},
      {.name = "label", .type = PropertyType::Text, .summary = "右侧标签文字"},
  };
  return kDescs;
}


// ————————————————— Radio —————————————————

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

Switch::Switch(std::string label) : label_(std::move(label)) {
  set_focusable(true);
}

void Switch::set_label(std::string label) {
  if (label_ == label) return;
  label_ = std::move(label);
  mark_layout_dirty();
}

void Switch::set_checked(bool value) noexcept {
  if (checked_ == value) return;
  checked_ = value;
  // ## 为何不在这里直接 `knob_.to(..., now)`
  //
  // 本方法拿不到 `RenderContext`（没有 `time_seconds`），而 `ScalarPhase::to`
  // 需要**起点时刻**才能算 `elapsed`。用墙钟代替是不行的：
  // 帧时间轴是 `Application` 从启动起的秒数，两者不同源（差一个偏移量），
  // 混用会让第一次采样得到巨大的 `elapsed` → 直接跳到位。
  //
  // 所以这里只**置意图**（`knob_target_`），真正的 `to()` 在下一帧的
  // `paint_content` 里落地（那里 `context.time_seconds` 就在手边）。
  // 为了那一帧真的会来，这里必须先报脏 + 续帧——那两件事走的是
  // `request_animation(rect)`（与 `drive_phase` 同一口径，只报轨道）。
  request_animation(track_rect().inflate(2.0f));
}

void Switch::toggle() {
  checked_ = !checked_;
  // 同 `set_checked`：置意图 + 把帧循环拉起来（落地在下一帧的绘制期）。
  request_animation(track_rect().inflate(2.0f));
  if (on_change) on_change(checked_);
}

auto Switch::track_rect(const RenderContext& context) const -> math::Rect {
  (void)context;
  return track_rect();
}

auto Switch::track_rect() const -> math::Rect {
  const float height = std::min(k_track_height, std::max(bounds_.height, 0.0f));
  const float width = std::min(k_track_width, std::max(bounds_.width, 0.0f));
  return math::Rect{bounds_.x, bounds_.y + (bounds_.height - height) * 0.5f, width, height};
}

auto Switch::hit_test(math::Point point) const noexcept -> bool {
  // 只看轨道矩形：标签文字不算可点区（理由见头文件）。
  //
  // 为何复用 `track_rect()` 而不是另算一份：绘制与命中共用同一份几何，
  // 否则调了轨道尺寸/内缩后两处会默默漂开（“看得见但点不中”）。
  if (!enabled_ || !effective_visible()) return false;
  return track_rect().contains(point);
}

/// 滑块进度 [0,1]。**推进走框架的 `ScalarPhase`**（见 `st/ui/core/scalar_phase.hpp`）。
///
/// 历史（2026-12-07，三轮返工）：这里曾是组件自写的一套状态机
/// （`toggle_time_` / `last_time_` / `animation_from_` 三个哨兵值），
/// 它漏了统一驱动的三个动作（起点续帧 / 绘制期重立 / 只报脏区），
/// 用户依次看到「卡在中间」→「背景变了钮没动」→「还是不丝滑」。
/// 现在只剩一句 `drive_phase`：推进、续帧、报脏区都在框架里做，
/// 而“只报轨道而不是整个 bounds”由传参解决。
auto Switch::knob_progress(const RenderContext& context) const -> float {
  const float target = checked_ ? 1.0f : 0.0f;
  const bool time_advancing = context.time_seconds > last_time_;

  // ## 静态帧（离屏首帧 / 测试单帧）：直接到位，不起动画
  //
  // “静态”的判据是**时间轴没往前走**。这种帧里起动画只会得到
  // `elapsed == 0` 的首帧（值恒等于起点），然后没有下一帧——画面就停在半程。
  // 旧实现在这里也有同样的早退（`!advancing`），但因为它还要维护三个哨兵值，
  // 那条早退与后面的构建逻辑纠缠在一起。现在只做“落到目标”一件事。
  if (!time_advancing) {
    knob_.snap(target);
    return knob_.value();
  }
  last_time_ = context.time_seconds;

  // ## 落地意图（只有时间在走时才起动画）
  //
  // `set_checked` / `toggle` 拿不到 `RenderContext`，所以只能在这里落地：
  // 这是唯一同时拥有「新目标（`checked_`）」与「当前帧时刻」的地方。
  //
  // 时长跟随主题的 `motion_normal`：主题改“全局动效快慢”时开关应当同步。
  knob_.set_duration_ms(static_cast<double>(context.theme.metrics().motion_normal));
  if (target != knob_.target()) (void)knob_.to(target, context.time_seconds);

  // ## 推进 + 续帧 + 报脏区
  //
  // 只报**轨道**：`Switch` 的 `bounds_` 含右侧标签（可达 200px），
  // 报整块会在整页尺度上撞 `damage_too_large` 而退化成整帧——那正是“不丝滑”的成因。
  return drive_phase(knob_, context, track_rect().inflate(2.0f));
}

void Switch::measure(const RenderContext& context, const Constraints& constraints) {
  sync_style(*this, context, k_track_height * 0.5f);
  const TextPort& port = text_port_of(context);
  measured_ = fit_size(control_size(context, port, k_track_width, label_, style_), style_, constraints);
}

void Switch::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty()) return;
  const Palette& colors = context.theme.colors();
  const Metrics& metrics = context.theme.metrics();
  const math::Rect track = track_rect(context);
  if (track.is_empty()) return;
  const float progress = knob_progress(context);
  const float radius = track.height * 0.5f;

  math::Color fill = colors.surface_sunken;
  if (!enabled_) {
    fill = checked_ ? colors.primary_soft : colors.surface_alt;
  } else if (checked_) {
    fill = pressed_ ? colors.primary_active : (hovered_ ? colors.primary_hover : colors.primary);
  } else if (pressed_) {
    fill = colors.surface_sunken;
  } else if (hovered_) {
    fill = colors.border;
  }
  canvas.fill_rect(track, raster::Paint::solid(fill), radius);
  if (!checked_ || !enabled_) {
    // 关态轨道与水底接近，需描边勾出边界（开态由 primary 自身承担）。
    paint_outline(canvas, track, radius, colors.border, metrics.border_width);
  }

  const float knob = std::min(k_knob_size, std::max(track.height - k_knob_inset * 2.0f, 0.0f));
  const float travel = std::max(track.width - knob - k_knob_inset * 2.0f, 0.0f);
  const math::Rect slider{track.x + k_knob_inset + travel * progress,
                          track.y + (track.height - knob) * 0.5f, knob, knob};
  const float knob_radius = knob * 0.5f;
  if (pressed_ && enabled_) {
    // 按压光圈（primary 派生，先画再压滑块，避免给滑块染色）。
    canvas.fill_circle(slider.center(), knob_radius + metrics.space_xs,
                       raster::Paint::solid(colors.primary.with_alpha_f(k_glow_alpha)));
  }
  const Shadow shadow = shadow_sm(context.theme);
  canvas.draw_shadow(slider, knob_radius, shadow.blur, shadow.color,
                     math::Point{shadow.offset_x, shadow.offset_y});
  canvas.fill_circle(slider.center(), knob_radius, raster::Paint::solid(colors.on_primary));
  // 发丝描边：深色主题下滑块与轨道同调时仍可辨识轮廓。
  math::Path knob_edge;
  knob_edge.add_circle(slider.center(),
                       std::max(knob_radius - metrics.border_width * 0.5f, 0.0f));
  canvas.stroke_path(knob_edge, raster::Paint::solid(colors.border_strong), metrics.border_width);

  const float gap = label_.empty() ? 0.0f : metrics.space_sm;
  paint_label(context, canvas, label_, label_box_after(track, bounds_, gap), style_.font_size,
              label_color(*this, colors));
  if (focused_) paint_focus_ring(context, canvas, track, radius);
}

auto Switch::on_event(const RenderContext& context, Event& event) -> bool {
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

void Switch::activate() {
  if (!enabled_) return;
  toggle();
}

auto Switch::semantics_text() const -> std::string { return label_; }

auto Switch::semantics_value() const -> std::string { return checked_ ? "true" : "false"; }

auto Switch::semantics_flags() const -> SemanticsFlags {
  SemanticsFlags flags = Element::semantics_flags();
  flags.checked = checked_;
  return flags;
}

auto Switch::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "checked" || name == "value") return std::string(checked_ ? "true" : "false");
  if (name == "label" || name == "text") return label_;
  // `knob`：滑块相位的**当前状态**（`idle` = 已到位、`running` = 动画进行中）。
  //
  // 为何需要它（自动化与回归靠它）：`ScalarPhase` 是组件自持的相位，
  // 不经过 `Element` 的通用动画通道，所以 `animation_running` 不可依赖。
  // 这一项是“它现在在不在动”的唯一直接读数。
  //
  // 旧实现里还有个 `pending`（“待起步”）——那是个哨兵值，反映的是
  // “已记下意图、等下一帧落地”的中间态。现在意图与相位合并（`checked_` →
  // 目标），落地就在同一帧的 `knob_progress` 里，不再有可观测的中间态。
  if (name == "knob") {
    return std::string(knob_.animating() ? "running" : "idle");
  }
  return Element::get_property(name);
}

auto Switch::set_property(std::string_view name, std::string_view value) -> bool {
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

auto Switch::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"checked", "value", "label", "knob"});
}

auto Switch::property_schema() const -> std::span<const PropertyDesc> {
  // `value` 是 `checked` 的别名（`set_property` 两者都认），所以描述里也只写
  // 主名 `checked`——两写会在面板上生成两个联动的开关（用户看到“同一个量有两行”）。
  static constexpr PropertyDesc kDescs[] = {
      {.name = "checked", .type = PropertyType::Boolean, .summary = "是否打开"},
      {.name = "label", .type = PropertyType::Text, .summary = "右侧标签文字"},
  };
  return kDescs;
}

}  // namespace st::ui

// ── 组件登记（`st/ui/core/component_registry.hpp`）────────────────────────
//
// 一行一个组件，展开后包含**静态登记**（本 .o 进产物即在 main 前完成注册）
// 与**导入锚点**（`import_components<T>()` 取它的地址，把本 .o 拉进产物）。
// 所以：真的用到组件 → 自动注册；要按名字建 → 另调 import。
ST_UI_COMPONENT_IMPL(::st::ui::Checkbox);
ST_UI_COMPONENT_IMPL(::st::ui::Radio);
ST_UI_COMPONENT_IMPL(::st::ui::Switch);

