/// `SelectPanel` 的实现（从 `select.cpp` 聚合文件拆出，2026-12-20）。

#include "st/ui/components/select/select_panel.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <string>
#include <utility>
#include <vector>
#include <optional>
#include "st/core/string.hpp"
#include "st/raster/canvas.hpp"
#include "st/raster/paint.hpp"
#include "st/math/path.hpp"
#include "st/ui/graphics/icon.hpp"
#include "st/ui/text/text_port.hpp"
#include "st/ui/core/wheel.hpp"
#include "../components_internal.hpp"

namespace st::ui {

using components_internal::paint_focus_ring;
using components_internal::paint_outline;
using components_internal::text_port_of;

namespace {


// —— 几何常量（颜色/间距/圆角/字号一律取自 `context.theme` 的 token）——
constexpr float k_row_height = 32.0f;      // 选项行高
constexpr float k_chevron_size = 16.0f;    // 右侧下三角盒尺寸
constexpr float k_check_size = 14.0f;      // 选中行对勾盒尺寸
constexpr float k_min_control_width = 160.0f;

/// 选项显示文本（`label` 空则回落到 `value`）。
[[nodiscard]] auto shown_label(const SelectOption& option) -> std::string_view {
  return option.label.empty() ? std::string_view(option.value) : std::string_view(option.label);
}

/// 左对齐、垂直居中的单行文本。
void paint_line(const RenderContext& context, raster::Surface& canvas, std::string_view text,
                math::Rect box, float size, math::Color color) {
  if (text.empty() || box.is_empty() || box.width <= 0.0f) return;
  const TextPort& port = text_port_of(context);
  const std::string clipped = port.ellipsize(text, size, box.width);
  if (clipped.empty()) return;
  const float line = port.line_height(size);
  port.draw(canvas, clipped, math::Point{box.x, box.y + (box.height - line) * 0.5f}, size, color);
}

}  // namespace

SelectPanel::SelectPanel(std::vector<SelectOption> options, std::optional<std::size_t> selected)
    : options_(std::move(options)), selected_(selected) {}

auto SelectPanel::option_rect(std::size_t index) const -> math::Rect {
  if (index >= options_.size()) return math::Rect{};
  const math::Rect content = bounds_.inset(style_.padding);
  // 减去滚动偏移：面板限高后内容可能比可见区高（见 `measure`）。
  const float y = content.y + static_cast<float>(index) * k_row_height - scroll_offset_;
  return math::Rect{content.x, y, content.width, k_row_height};
}

auto SelectPanel::index_at(math::Point point) const -> int {
  if (point.x < bounds_.x || point.x >= bounds_.right()) return -1;
  // 先排除可见区之外：面板限高后，滚出上下边的行**看不见但矩形还存在**，
  // 不先判就会“点到没显示的那个选项”（实测：滚动后点击错位）。
  const math::Rect visible = bounds_.inset(style_.padding);
  if (point.y < visible.y || point.y >= visible.bottom()) return -1;
  for (std::size_t index = 0; index < options_.size(); ++index) {
    const math::Rect row = option_rect(index);
    if (point.y >= row.y && point.y < row.bottom()) return static_cast<int>(index);
  }
  return -1;
}

void SelectPanel::apply_theme(const Theme& theme) {
  const Palette& colors = theme.colors();
  const Metrics& metrics = theme.metrics();
  style_.background = colors.surface;
  style_.border_color = colors.border;
  style_.border_width = metrics.border_width;
  style_.radius = metrics.radius_md;
  style_.shadow = shadow_md(theme);
  style_.padding = math::Insets::all(metrics.space_xs);
  style_.font_size = metrics.font_base;
  style_.font_weight = FontWeight::Regular;
  style_.color = colors.text;
  style_.direction = FlexDirection::Column;
}

void SelectPanel::measure(const RenderContext& context, const Constraints& constraints) {
  apply_theme(context.theme);
  const Metrics& metrics = context.theme.metrics();
  const TextPort& port = text_port_of(context);

  float width = panel_width_ > 0.0f ? panel_width_ : style_.width;
  if (width <= 0.0f) {
    float widest = 0.0f;
    for (const auto& option : options_) {
      widest = std::max(widest, port.measure_width(shown_label(option), style_.font_size));
    }
    width = widest + metrics.space_md * 2.0f + k_chevron_size;
  }
  const float rows = static_cast<float>(options_.size());
  content_height_ = rows * k_row_height + style_.padding.vertical();
  float height = content_height_;
  width = std::clamp(width, style_.min_width, style_.max_width);
  height = std::clamp(height, style_.min_height, style_.max_height);
  // **限制在“锚点往下还剩多少”之内**。
  //
  // 浮层宿主传下来的是**整个窗口矩形**（`OverlayHost::arrange` 用满幅重测），
  // 所以 `constraints.max_height` 就是窗口高——它不直接等于“从锚点往下还剩多少”，
  // 但两者一减就得到了。按选项数硬算高度会直接溢出窗口底边
  //（实测：模型下拉 12 项越出屏幕，底部选项永远看不到也滚不到）。
  const float viewport_height =
      viewport_height_ > 0.0f ? viewport_height_
                              : (constraints.max_height < kUnbounded ? constraints.max_height : 0.0f);
  if (viewport_height > 0.0f) {
    const float below = viewport_height - anchor_.y - style_.padding.vertical();
    // 至少留一行的高度，否则“向下展开”退化成一条细缝（不如向上翻）。
    const float usable = std::max(below, k_row_height);
    if (height > usable) height = usable;
  }
  if (constraints.max_width < kUnbounded) width = std::min(width, constraints.max_width);
  if (constraints.max_height < kUnbounded) height = std::min(height, constraints.max_height);
  measured_ = math::Size{width, height};
}

void SelectPanel::arrange(const RenderContext& context, math::Rect rect) {
  const float width = measured_.width > 0.0f ? measured_.width : rect.width;
  const float height = measured_.height > 0.0f ? measured_.height : rect.height;
  // 叠加层容器只负责尺寸与生命周期，面板按锚点自行定位（贴控件下沿）。
  Element::arrange(context, math::Rect{anchor_.x, anchor_.y, width, height});
  // 限制在量完新几何之后：`max_scroll()` 依赖 `bounds_.height`。
  clamp_scroll();
}

void SelectPanel::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty() || options_.empty()) return;
  const Palette& colors = context.theme.colors();
  const Metrics& metrics = context.theme.metrics();
  const float radius = metrics.radius_sm;

  // 面板限高后内容可能比可见区高：超出部分必须裁剪，否则会画到面板之外。
  canvas.push_clip_rect(bounds_.inset(style_.padding));
  for (std::size_t index = 0; index < options_.size(); ++index) {
    const math::Rect row = option_rect(index);
    const bool is_selected = selected_.has_value() && *selected_ == index;
    const bool is_hovered = static_cast<int>(index) == hover_index_;
    if (is_selected) {
      canvas.fill_rect(row, raster::Paint::solid(colors.primary_soft), radius);
    } else if (is_hovered) {
      canvas.fill_rect(row, raster::Paint::solid(colors.surface_alt), radius);
    }

    const std::string_view label = shown_label(options_[index]);
    const float trailing = k_check_size + metrics.space_sm;
    const math::Rect text_box{row.x + metrics.space_md, row.y,
                              std::max(row.width - metrics.space_md * 2.0f - trailing, 0.0f),
                              row.height};
    paint_line(context, canvas, label, text_box, style_.font_size,
               is_selected ? colors.primary : colors.text);

    if (is_selected) {
      const math::Rect box{row.right() - metrics.space_md - k_check_size,
                           row.y + (row.height - k_check_size) * 0.5f, k_check_size, k_check_size};
      Icon::draw(canvas, "check", box, colors.primary);
    }
  }
  canvas.pop_clip();
}

auto SelectPanel::on_event(const RenderContext& context, Event& event) -> bool {
  switch (event.kind) {
    case EventKind::Wheel: {
      // 面板被限高后内容可能超高（见 `measure`）：让滚轮能看底下的选项。
      // 自身不可滚时返回 false，把滚轮让给外层（嵌套滚动的正解）。
      const float next = wheel_target(scroll_offset_, event, max_scroll(), context.theme);
      if (next < 0.0f) return false;
      if (next != scroll_offset_) {
        scroll_offset_ = next;
        // 滚动后行位置变了：悬停项重新按光标算，否则高亮会停在别的行上。
        mark_layout_dirty();
        mark_dirty();
      }
      return true;
    }
    case EventKind::MouseMove: {
      const int index = index_at(event.position);
      if (index != hover_index_) {
        hover_index_ = index;
        mark_dirty();
      }
      return true;
    }
    case EventKind::HoverOut:
      if (hover_index_ != -1) {
        hover_index_ = -1;
        mark_dirty();
      }
      return false;
    case EventKind::HoverIn:
      mark_dirty();
      return false;
    case EventKind::MouseDown:
    case EventKind::MouseUp:
    case EventKind::Click:
    case EventKind::DoubleClick:
    case EventKind::TripleClick: {
      const int index = index_at(event.position);
      if (index < 0) return true;
      // 先自我隐藏再回调：回调可能触发摘除（甚至析构本对象）。
      set_visible(false);
      const auto pick = on_pick;
      const auto target = static_cast<std::size_t>(index);
      if (pick) pick(target);
      return true;
    }
    case EventKind::KeyDown:
      if (event.key == "Escape") {
        set_visible(false);
        const auto dismiss = on_dismiss;
        if (dismiss) dismiss();
        return true;
      }
      return false;
    default: return false;
  }
}

auto SelectPanel::semantics_flags() const -> SemanticsFlags {
  SemanticsFlags flags = Element::semantics_flags();
  flags.selected = selected_.has_value();
  return flags;
}

// ————————————————— Select —————————————————

}  // namespace st::ui

ST_UI_COMPONENT_IMPL(::st::ui::SelectPanel);
