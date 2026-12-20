#include "st/ui/components/input/segmented_control.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <optional>
#include <utility>

#include "st/core/string.hpp"
#include "st/raster/canvas.hpp"
#include "st/raster/paint.hpp"
#include "st/ui/text/text_port.hpp"
#include "st/ui/style/theme.hpp"

#include "../components_internal.hpp"

namespace st::ui {

using components_internal::fill_round_rect;
using components_internal::paint_focus_ring;
using components_internal::paint_outline;
using components_internal::text_port_of;

namespace {

/// 段内左右内边距（px）——**自然宽**时的取值。
constexpr float kSegmentPaddingX = 12.0f;
/// 未显式给宽时的自然段宽下限（单段太窄时点击目标不足）。
constexpr float kMinSegmentWidth = 56.0f;

/// 某段的实际内边距：把「段宽 - 文字宽」均分到两侧。
///
/// 落位与绘制**必须用同一个函数**算它。早先落位按自适应内边距分配，绘制顽固地按
/// 固定 12px 算可用宽，于是文字被截得比实际需要的更狠（实测：仅差 4px 时
/// “优先级”整个被截成“优…”）。
[[nodiscard]] constexpr auto segment_padding(float width, float text_width) -> float {
  const float padding = (width - text_width) * 0.5f;
  return padding > 0.0f ? padding : 0.0f;
}

}  // namespace

SegmentedControl::SegmentedControl() {
  style_.background = math::Color{0, 0, 0, 0};   // 外壳自绘（见 paint_content）
  style_.border_width = 0.0f;
  style_.direction = FlexDirection::Row;
  style_.align_items = Align::Center;
  set_focusable(true);
}

// ————————————————————————————————————————————————————————————————————————————
// 数据
// ————————————————————————————————————————————————————————————————————————————

void SegmentedControl::set_options(std::vector<std::string> labels) {
  labels_ = std::move(labels);
  widths_.clear();
  rects_.clear();
  indicator_target_ = math::Rect{};
  if (labels_.empty()) {
    index_ = -1;
  } else if (index_ < 0 || index_ >= static_cast<int>(labels_.size())) {
    index_ = 0;
  }
  mark_layout_dirty();
}

void SegmentedControl::add_option(std::string label) {
  labels_.push_back(std::move(label));
  if (index_ < 0) index_ = 0;
  widths_.clear();
  rects_.clear();
  mark_layout_dirty();
}

void SegmentedControl::clear_options() {
  if (labels_.empty()) return;
  labels_.clear();
  widths_.clear();
  rects_.clear();
  indicator_target_ = math::Rect{};
  index_ = -1;
  mark_layout_dirty();
}

auto SegmentedControl::option_label(std::size_t index) const -> std::string_view {
  return index < labels_.size() ? std::string_view(labels_[index]) : std::string_view{};
}

void SegmentedControl::set_index(int index, bool notify) {
  if (labels_.empty()) {
    index_ = -1;
    return;
  }
  const int clamped = std::clamp(index, 0, static_cast<int>(labels_.size()) - 1);
  if (clamped == index_) return;
  index_ = clamped;
  // **不在这里动动画状态**：目标矩形要等重排才知道（`rects_` 可能还是旧的）。
  // 绘制侧比对「新目标 vs 上次目标」起跑——重排/主题/缩放引起的重入因此不会重置过渡。
  mark_dirty();
  if (notify && on_change) on_change(index_);
}

auto SegmentedControl::selected_label() const -> std::string_view { return option_label(static_cast<std::size_t>(std::max(index_, 0))); }

auto SegmentedControl::select_label(std::string_view label, bool notify) -> bool {
  for (std::size_t index = 0; index < labels_.size(); ++index) {
    if (labels_[index] == label) {
      set_index(static_cast<int>(index), notify);
      return true;
    }
  }
  return false;
}

void SegmentedControl::set_stretch(bool value) {
  if (stretch_ == value) return;
  stretch_ = value;
  rects_.clear();
  mark_layout_dirty();
}

void SegmentedControl::set_orientation(FlexDirection orientation) {
  if (orientation_ == orientation) return;
  orientation_ = orientation;
  style_.direction = orientation;
  rects_.clear();
  mark_layout_dirty();
}

void SegmentedControl::nudge(int delta, bool notify) {
  if (labels_.empty()) return;
  const int count = static_cast<int>(labels_.size());
  int next = index_ + delta;
  // 循环切换：一排分段的键盘导航里「到头再按一下回到另一端」比卡住更自然。
  next = ((next % count) + count) % count;
  set_index(next, notify);
}

// ————————————————————————————————————————————————————————————————————————————
// 主题与度量
// ————————————————————————————————————————————————————————————————————————————

void SegmentedControl::apply_theme(const Theme& theme) {
  const Metrics& metrics = theme.metrics();
  style_.background = math::Color{0, 0, 0, 0};
  style_.border_width = 0.0f;
  style_.border_color = math::Color{0, 0, 0, 0};
  style_.radius = kRadius;
  style_.font_size = metrics.font_sm;
  style_.color = theme.colors().text;
  apply_text_overrides();
  widths_.clear();   // 字号可能被覆盖 → 段宽缓存作废
  rects_.clear();
}

void SegmentedControl::rebuild_widths(const RenderContext& context) const {
  if (!widths_.empty() || labels_.empty()) return;
  const TextPort& port = text_port_of(context);
  widths_.assign(labels_.size(), kMinSegmentWidth);
  text_widths_.assign(labels_.size(), 0.0f);
  for (std::size_t index = 0; index < labels_.size(); ++index) {
    // 文字宽单独存一份：容器偏窄时要靠它做“文字优先、内边距让步”的分配，
    // 否则只能按比例缩——那会把本来完整的字截成“…”。
    text_widths_[index] = port.measure_width(labels_[index], style_.font_size);
    widths_[index] = std::max(kMinSegmentWidth, text_widths_[index] + kSegmentPaddingX * 2.0f);
  }
}

void SegmentedControl::measure(const RenderContext& context, const Constraints& constraints) {
  rebuild_widths(context);
  const bool horizontal = orientation_ == FlexDirection::Row;

  float natural = 0.0f;
  for (const float width : widths_) natural += width;
  if (horizontal) natural += kInset * 2.0f;

  float width = style_.has_explicit_width() ? style_.width : natural;
  if (constraints.max_width < kUnbounded) width = std::min(width, constraints.max_width);
  width = std::clamp(width, style_.min_width, style_.max_width);

  float natural_height = horizontal ? kHeight
                                    : kHeight * static_cast<float>(labels_.size()) + kInset * 2.0f;
  float height = style_.has_explicit_height() ? style_.height : natural_height;
  if (constraints.max_height < kUnbounded) height = std::min(height, constraints.max_height);
  height = std::clamp(height, style_.min_height, style_.max_height);

  measured_ = math::Size{width, height};
}

// ————————————————————————————————————————————————————————————————————————————
// 落位
// ————————————————————————————————————————————————————————————————————————————

void SegmentedControl::relayout() const {
  rects_.assign(labels_.size(), math::Rect{});
  if (labels_.empty() || bounds_.is_empty() || widths_.size() != labels_.size()) {
    indicator_target_ = math::Rect{};
    return;
  }
  const bool horizontal = orientation_ == FlexDirection::Row;

  if (horizontal) {
    const float inner_x = bounds_.x + kInset;
    const float inner_w = std::max(bounds_.width - kInset * 2.0f, 0.0f);
    const float inner_h = std::max(bounds_.height - kInset * 2.0f, 0.0f);
    if (stretch_) {
      const float each = inner_w / static_cast<float>(labels_.size());
      for (std::size_t index = 0; index < labels_.size(); ++index) {
        rects_[index] =
            math::Rect{inner_x + each * static_cast<float>(index), bounds_.y + kInset, each, inner_h};
      }
    } else {
      // 按文本宽排；装得下时整体居中（显式给了更宽的容器时不要把段落贴左）。
      //
      // 装不下时**先削内边距，文字宽不动**。
      //
      // 为何不是直接按比例缩（首版就是这么写的，当场被截图推翻）：排序段控件放
      // “创建 | 优先级 | 到期”（文字宽 42/66/52，合计 160）在 168 可用宽里——
      // 把每段一起乘 0.94，于是“优先级”的 66px 文字只剩 62 可用宽，被截成“优…”。
      // **为了几像素的空间牺牲一个完整的词，比段间不padding 更糟。**
      //
      // 所以顺序是：先试“文字宽 + 自然内边距”；装不下就把内边距压到 0
      //（段紧贴），段宽总和恰好等于可用宽；连纯文字都装不下（字号很大 / 容器极窄）
      // 才按比例缩——那时截断是唯一选择。
      float total = 0.0f;
      float text_total = 0.0f;
      for (std::size_t index = 0; index < labels_.size(); ++index) {
        total += widths_[index];
        text_total += text_widths_[index];
      }
      if (total <= inner_w) {
        float x = inner_x + (inner_w - total) * 0.5f;   // 装得下：整体居中
        for (std::size_t index = 0; index < labels_.size(); ++index) {
          rects_[index] = math::Rect{x, bounds_.y + kInset, widths_[index], inner_h};
          x += widths_[index];
        }
      } else if (text_total <= inner_w) {
        // 文字全部放得下：剩余宽度平摊成内边距。
        const float padding_each =
            (inner_w - text_total) / static_cast<float>(labels_.size());
        float x = inner_x;
        for (std::size_t index = 0; index < labels_.size(); ++index) {
          const float width = text_widths_[index] + padding_each;
          rects_[index] = math::Rect{x, bounds_.y + kInset, width, inner_h};
          x += width;
        }
      } else {
        // 连纯文字都装不下：按比例缩（截断不可避免）。
        const float scale = inner_w / text_total;
        float x = inner_x;
        for (std::size_t index = 0; index < labels_.size(); ++index) {
          const float width = text_widths_[index] * scale;
          rects_[index] = math::Rect{x, bounds_.y + kInset, width, inner_h};
          x += width;
        }
      }
    }
  } else {
    const float inner_x = bounds_.x + kInset;
    const float inner_w = std::max(bounds_.width - kInset * 2.0f, 0.0f);
    const float inner_h = std::max(bounds_.height - kInset * 2.0f, 0.0f);
    const float each = inner_h / static_cast<float>(labels_.size());
    for (std::size_t index = 0; index < labels_.size(); ++index) {
      rects_[index] =
          math::Rect{inner_x, bounds_.y + kInset + each * static_cast<float>(index), inner_w, each};
    }
  }

  // 目标位置：当前段的矩形（无选中时为空）。
  //
  // `indicator_target_` 存的是**上一帧的目标**，只用于 `indicator_rect()` 决定
  // “要不要起动画”。动画本身的当前/起点值全在 `IndicatorPhase` 里。
  const math::Rect target =
      (index_ >= 0 && static_cast<std::size_t>(index_) < rects_.size())
          ? rects_[static_cast<std::size_t>(index_)]
          : math::Rect{};
  indicator_target_ = target;
}

void SegmentedControl::arrange(const RenderContext& context, math::Rect rect) {
  rebuild_widths(context);
  Element::arrange(context, rect);
  relayout();
}

auto SegmentedControl::segment_rect(std::size_t index) const -> math::Rect {
  return index < rects_.size() ? rects_[index] : math::Rect{};
}

/// 选中滑块的**目标矩形**（= 当前段的矩形）。
///
/// 它给的是“该在哪”，**不是**动画中间位置（那个只用于绘制）。
/// 早先把两者混在一个字段里，导致「刚点完、还没重绘时读到的还是上一段的位置」——
/// 属性面与画面不一致，且与 `index()` 矛盾。
auto SegmentedControl::indicator_rect() const -> math::Rect {
  if (index_ < 0 || static_cast<std::size_t>(index_) >= rects_.size()) return math::Rect{};
  return rects_[static_cast<std::size_t>(index_)];
}

auto SegmentedControl::slider_rect() const -> math::Rect {  // 动画中间值就是相位当前值；未起动画时它等于 `indicator_target_`。
  return indicator_phase_.value();
}

auto SegmentedControl::slider_dirty_rect() const noexcept -> math::Rect {
  // 滑块要走的那一片（**当前值与目标值的并集**，外拉 2px 收阴影与圆角抗锯齿边缘）。
  //
  // ⚠ 为何必须取并集（实测 2026-12-08）：只报**当前值**时，下一帧要画的是
  // “当前值往前走一步”那个位置——它与旧位置只重叠一部分，剩下那截新位置
  // **不在脏区里**。局部重绘模式（非整帧）下就表现为“滑块不滑，只在最后跳到位”
  // ——看起来就是“切换动画消失了”。
  //
  // 取并集后整段路径都被覆盖，与 `Switch` 的旋钮轨迹口径一致。
  const math::Rect current = indicator_phase_.value();
  const math::Rect target = indicator_target_;
  if (current.is_empty()) return target.is_empty() ? math::Rect{} : target.inflate(4.0f);
  if (target.is_empty()) return current.inflate(4.0f);
  const float left = std::min(current.x, target.x);
  const float top = std::min(current.y, target.y);
  const float right = std::max(current.x + current.width, target.x + target.width);
  const float bottom = std::max(current.y + current.height, target.y + target.height);
  // 外拉 4px：`shadow_sm` 的模糊半径与圆角抗锯齿会越过矩形边界。
  return math::Rect{left, top, right - left, bottom - top}.inflate(4.0f);
}

// ————————————————————————————————————————————————————————————————————————————
// 绘制
// ————————————————————————————————————————————————————————————————————————————

void SegmentedControl::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty() || labels_.empty()) return;
  // ⚠ 先重建段宽缓存：`apply_theme` 每帧都会清空它（字号可能被覆盖），
  // 而 `relayout()` 是 const、拿不到 `RenderContext`。不先重建的话 relayout 会
  // 因为「缓存长度 ≠ 选项数」直接返回，结果是**外壳画了、文字与滑块全无**——
  // 属性面全对、只有截图能发现（实测踩到）。
  rebuild_widths(context);
  relayout();
  const Palette& colors = context.theme.colors();
  const Metrics& metrics = context.theme.metrics();
  const TextPort& port = text_port_of(context);
  const float size = style_.font_size;

  // 外壳：凹槽底 + 发丝描边（分段控件的「容器」语义靠这一层表达）。
  fill_round_rect(canvas, bounds_, kRadius, colors.surface_sunken);
  paint_outline(canvas, bounds_, kRadius, colors.border, metrics.border_width);

  const double now = context.time_seconds;
  // 滑块：按 `motion_normal` 从旧位置滑到新位置；静态帧（时间没走）直接到位。
  //
  // 迁移到 `RectPhase`（2026-12-07）：与 `Tabs`/`Switch` 同一套统一驱动。
  // 旧实现与它们逐行同构（`kAnimIdle` / `kAnimPending` / `last_time_` /
  // `advancing`），只是多了两个边（四标量）——这正是 `RectPhase` 存在的理由。
  indicator_phase_.set_duration_ms(static_cast<double>(metrics.motion_normal));
  math::Rect slider = indicator_target_;
  if (!enabled_ || indicator_target_.is_empty()) {
    // 禁用/无选中：直接到位，不起动画。
    indicator_phase_.snap(indicator_target_);
  } else if (indicator_phase_.value().is_empty()) {
    // **首次绘制**：相位还没有值（空矩形）。此时不能 `to()`——那会从空矩形
    // 补间到目标，前几帧画出“从零尺寸长出来”的怪效果。直接定格在目标。
    indicator_phase_.snap(indicator_target_);
    slider = indicator_phase_.value();
  } else if (now <= last_time_ && !indicator_phase_.animating()) {
    // **静态帧 / 离屏首帧**：时间没走（同一 `time_seconds` 被画多次），而且
    // 当前也没有在跑的动画——此时直接到位，避免画面停在半程。
    //
    // ⚠ `!animating()` 这个条件不能省（实测 2026-12-08 踩到）：点击改 `index` 后，
    // 目标变了但这个分支仍成立（同一帧内重绘 `now` 不变），于是会把**刚起跑的
    // 动画当场 snap 到终点**——症状是“切换动画完全消失，滑块直接跳到位”，
    // 而属性面（`index` / `animation_running`）看上去都正常。
    //
    // 正在跑的动画必须让它继续跑（下面 else 分支会推进它），哪怕本帧时间没前进。
    const math::Rect cur = indicator_phase_.target();
    if (cur.x != indicator_target_.x || cur.width != indicator_target_.width ||
        cur.y != indicator_target_.y || cur.height != indicator_target_.height) {
      indicator_phase_.snap(indicator_target_);
    }
    slider = indicator_phase_.value();
  } else {
    // ⚠ **只在目标真的变了时才 `to()`**（实测 2026-12-07）：
    // `to()` 会把 `from_ = current_`、`start_seconds_ = now` 重置。
    // 无条件每帧调 → 起点每帧刷新 → `elapsed` 永远为 0 → 值永远停在起点
    // （症状：`animating=1` 但 `slider_rect()` 恒不变，看起来“卡在旧位置”）。
    const math::Rect cur_target = indicator_phase_.target();
    const bool target_changed =
        cur_target.x != indicator_target_.x || cur_target.y != indicator_target_.y ||
        cur_target.width != indicator_target_.width ||
        cur_target.height != indicator_target_.height;
    if (target_changed) (void)indicator_phase_.to(indicator_target_, now);
    // 推进 + 续帧 + 报脏区（只报滑块自己那块）。
    slider = drive_phase(indicator_phase_, context, slider_dirty_rect());
  }
  last_time_ = now;

  if (!slider.is_empty()) {
    const Shadow shadow = shadow_sm(context.theme);
    canvas.draw_shadow(slider, kRadius - kInset, shadow.blur, shadow.color,
                       math::Point{shadow.offset_x, shadow.offset_y});
    fill_round_rect(canvas, slider, std::max(kRadius - kInset, 0.0f), colors.surface);
  }

  for (std::size_t index = 0; index < labels_.size(); ++index) {
    const math::Rect rect = rects_[index];
    if (rect.is_empty()) continue;
    const bool active = static_cast<int>(index) == index_;
    const bool hovered = static_cast<int>(index) == hover_index_;
    math::Color ink = active ? colors.text : (enabled_ ? colors.text_muted : colors.text_faint);
    if (hovered && !active && enabled_) ink = colors.text;
    const std::string& label = labels_[index];
    // 内边距走**与落位同一个函数**（见 `segment_padding` 的注释：两处口径不一致
    // 会让文字被截得比实际需要的更狠）。
    const float text_width = text_widths_.size() == labels_.size() ? text_widths_[index] : 0.0f;
    const float padding = segment_padding(rect.width, text_width);
    const std::string clipped = port.ellipsize(label, size, rect.width - padding * 2.0f);
    if (clipped.empty()) continue;
    const float width = port.measure_width(clipped, size);
    const float top = centered_line_top(port, clipped, size, rect.y, rect.height);
    port.draw(canvas, clipped, math::Point{rect.center().x - width * 0.5f, top}, size, ink);
  }

  if (focused_) paint_focus_ring(context, canvas, bounds_, kRadius);
}

// ————————————————————————————————————————————————————————————————————————————
// 交互
// ————————————————————————————————————————————————————————————————————————————

auto SegmentedControl::segment_at(math::Point point) const -> std::optional<std::size_t> {
  for (std::size_t index = 0; index < rects_.size(); ++index) {
    if (rects_[index].contains(point)) return index;
  }
  return std::nullopt;
}

auto SegmentedControl::on_event(const RenderContext& context, Event& event) -> bool {
  (void)context;
  if (!enabled_) return false;
  switch (event.kind) {
    case EventKind::HoverIn:
      mark_dirty();
      return false;
    case EventKind::HoverOut:
      // ⚠ **必须清掉 `hover_index_`**（实测 2026-12-08，用户报“悬浮高亮释放有 bug”）：
      // 指针离开整个控件后，鼠标就不再传来 `MouseMove` 了——只 `mark_dirty()`
      // 会把最后悬停的那一段**永久留着悬停高亮**（看起来像“高亮释放不掉”）。
      // 重绘一帧让它按“无悬停”重画，不能只标脏。
      if (hover_index_ != -1) {
        hover_index_ = -1;
        mark_dirty();
      }
      return false;
    case EventKind::MouseMove: {
      const auto hit = segment_at(event.position);
      const int next = hit.has_value() ? static_cast<int>(*hit) : -1;
      if (next != hover_index_) {
        hover_index_ = next;
        mark_dirty();
      }
      return false;
    }
    case EventKind::Click:
    case EventKind::DoubleClick:
    case EventKind::TripleClick: {
      const auto hit = segment_at(event.position);
      if (!hit.has_value()) return false;
      if (static_cast<int>(*hit) == index_) {
        // 已选中的段再点一下：不算变化，但算「处理了」（否则事件会冒泡到外层容器，
        // 那个容器可能正好是可点的卡片——用户看到的是“点分段却打开了详情”）。
        event.handled = true;
        return true;
      }
      set_index(static_cast<int>(*hit), true);
      event.handled = true;
      return true;
    }
    case EventKind::KeyDown: {
      const std::string& key = event.key;
      const bool horizontal = orientation_ == FlexDirection::Row;
      if (key == (horizontal ? "ArrowLeft" : "ArrowUp")) {
        nudge(-1, true);
        return true;
      }
      if (key == (horizontal ? "ArrowRight" : "ArrowDown")) {
        nudge(1, true);
        return true;
      }
      if (key == "Home" && !labels_.empty()) {
        set_index(0, true);
        return true;
      }
      if (key == "End" && !labels_.empty()) {
        set_index(static_cast<int>(labels_.size()) - 1, true);
        return true;
      }
      return false;
    }
    default: return false;
  }
}

auto SegmentedControl::hit_test(math::Point point) const noexcept -> bool {
  return bounds_.contains(point);
}

auto SegmentedControl::cursor_at(math::Point point) const noexcept -> MouseCursor {
  return segment_at(point).has_value() ? MouseCursor::Hand : MouseCursor::Arrow;
}

auto SegmentedControl::semantics_text() const -> std::string {
  std::string out;
  for (std::size_t index = 0; index < labels_.size(); ++index) {
    if (index > 0) out += " | ";
    out += labels_[index];
  }
  return out;
}

auto SegmentedControl::semantics_value() const -> std::string {
  return std::string(selected_label());
}

auto SegmentedControl::semantics_flags() const -> SemanticsFlags {
  SemanticsFlags flags = Element::semantics_flags();
  flags.selected = index_ >= 0;
  flags.focused = focused_;
  return flags;
}

// ————————————————————————————————————————————————————————————————————————————
// 属性面
// ————————————————————————————————————————————————————————————————————————————

auto SegmentedControl::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "options" || name == "items" || name == "segments") {
    std::string out;
    for (std::size_t index = 0; index < labels_.size(); ++index) {
      if (index > 0) out += '|';
      out += labels_[index];
    }
    return out;
  }
  if (name == "index" || name == "active" || name == "value") return std::to_string(index_);
  if (name == "text" || name == "label" || name == "current") return std::string(selected_label());
  if (name == "count") return std::to_string(labels_.size());
  if (name == "stretch") return std::string(stretch_ ? kFlagTrue : "false");
  if (name == "orientation") {
    return std::string(orientation_ == FlexDirection::Row ? "horizontal" : "vertical");
  }
  return Element::get_property(name);
}

auto SegmentedControl::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "options" || name == "items" || name == "segments") {
    std::vector<std::string> next;
    for (const std::string_view part : st::split(value, '|')) {
      next.emplace_back(st::trim(part));
    }
    set_options(std::move(next));
    return true;
  }
  if (name == "index" || name == "active" || name == "value") {
    const auto parsed = st::parse_i64(st::trim(value));
    if (!parsed.has_value()) return false;
    set_index(static_cast<int>(*parsed));
    return true;
  }
  if (name == "text" || name == "label" || name == "current") {
    return select_label(st::trim(value));
  }
  if (name == "stretch") {
    const auto parsed = st::parse_bool(value);
    if (!parsed.has_value()) return false;
    set_stretch(*parsed);
    return true;
  }
  if (name == "orientation") {
    const std::string text(st::trim(value));
    if (text == "horizontal" || text == "row" || text == "h") {
      set_orientation(FlexDirection::Row);
    } else if (text == "vertical" || text == "column" || text == "v") {
      set_orientation(FlexDirection::Column);
    } else {
      return false;
    }
    return true;
  }
  return Element::set_property(name, value);
}

auto SegmentedControl::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"options", "index", "stretch", "orientation"});
}

auto SegmentedControl::property_schema() const -> std::span<const PropertyDesc> {
  // `index` 的上界随 `options` 变，而 `PropertyDesc` 是**静态表**（不能每帧重算）——
  // 所以给一个宽区间，真正的越界拒绝在 `set_property` 里。这是本契约的已知局限
  // （描述表达不了"依赖另一个属性"），如实写在这里而不是装作没有。
  static constexpr std::string_view kOrientations[] = {"row", "column"};
  static constexpr PropertyDesc kDescs[] = {
      {.name = "options",
       .type = PropertyType::Text,
       .summary = "分段标签（用 | 分隔，如 紧凑|标准|宽松）"},
      {.name = "index",
       .type = PropertyType::Integer,
       .min_value = -1.0f,
       .max_value = 32.0f,
       .step = 1.0f,
       .summary = "当前选中段（-1 = 无；上限随 options 变，越界由 set_property 拒绝）"},
      {.name = "stretch", .type = PropertyType::Boolean, .summary = "等宽分段（吃满可用宽）"},
      {.name = "orientation",
       .type = PropertyType::Choice,
       .summary = "排列方向",
       .choices = kOrientations},
  };
  return kDescs;
}

auto SegmentedControl::invoke_action(std::string_view action, std::string_view argument) -> bool {
  if (action == "select" || action == "set") {
    // 参数可以是序号，也可以是标签名。
    if (const auto parsed = st::parse_i64(st::trim(argument)); parsed.has_value()) {
      const int target = static_cast<int>(*parsed);
      if (target < 0 || target >= static_cast<int>(labels_.size())) return false;
      set_index(target, true);
      return true;
    }
    return select_label(st::trim(argument), true);
  }
  if (action == "step_forward" || action == "next") {
    if (labels_.empty()) return false;
    nudge(1, true);
    return true;
  }
  if (action == "step_backward" || action == "prev" || action == "previous") {
    if (labels_.empty()) return false;
    nudge(-1, true);
    return true;
  }
  return Element::invoke_action(action, argument);
}

}  // namespace st::ui

// ── 组件登记（`st/ui/core/component_registry.hpp`）────────────────────────
//
// 一行一个组件，展开后包含**静态登记**（本 .o 进产物即在 main 前完成注册）
// 与**导入锚点**（`import_components<T>()` 取它的地址，把本 .o 拉进产物）。
// 所以：真的用到组件 → 自动注册；要按名字建 → 另调 import。
ST_UI_COMPONENT_IMPL(::st::ui::SegmentedControl);
