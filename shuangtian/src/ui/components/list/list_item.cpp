/// `ListItem` 的实现（从 `list.cpp` 聚合文件拆出，2026-12-20）。

#include "st/ui/components/list/list_item.hpp"

#include <algorithm>
#include <format>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <optional>
#include "st/raster/paint.hpp"
#include "st/ui/graphics/icon.hpp"
#include "../components_internal.hpp"

namespace st::ui {

using components_internal::text_port_of;

namespace {

/// 单行文本绘制（省略号截断 + 对齐），不修改 `style_`（同一节点可有多种字号/颜色）。
void draw_text(const RenderContext& context, raster::Surface& canvas, std::string_view text,
               math::Rect box, float size, math::Color color, TextAlign align) {
  if (text.empty() || box.width <= 0.0f || box.height <= 0.0f) return;
  const TextPort& port = text_port_of(context);
  const std::string clipped = port.ellipsize(text, size, box.width);
  if (clipped.empty()) return;
  const float width = port.measure_width(clipped, size);
  float x = box.x;
  if (align == TextAlign::Center) {
    x = box.x + (box.width - width) * 0.5f;
  } else if (align == TextAlign::End) {
    x = box.right() - width;
  }
  const float line = port.line_height(size);
  const float y = box.y + (box.height - line) * 0.5f;
  port.draw(canvas, clipped, math::Point{x, y}, size, color);
}

constexpr float kTextInset{14.0f};  ///< 文本左边距 = space_md(12) + 指示条留白
/// 图标槽宽（图标 16 + 间距 4）。固定值而非按图标量：见 `ListItem::icon()` 的说明。
constexpr float kIconSlot{20.0f};

}  // namespace

ListItem::ListItem(std::string label, std::string subtitle)
    : label_(std::move(label)), subtitle_(std::move(subtitle)) {
  // 列表项 = 可点选 → 手形指针。
  set_cursor(MouseCursor::Hand);
  style_.radius = 6.0f;
  // 列表项的悬浮反馈是"整行提亮"，不上浮（上浮会让行间跳动、列表看着在抖）
  // 悬浮特效：背景提亮 + 上浮（"可点"的手感）；参数由主题令牌统一给，
  // 组件只声明要哪几项——这样按钮/列表/表格的悬浮反馈不会各走一套。
  set_hover_effect(HoverEffect{.enabled = true, .background = true, .border = false, .lift = false, .glow = false, .cursor = true});

}

void ListItem::set_icon(std::string icon) {
  if (icon_ == icon) return;
  icon_ = std::move(icon);
  mark_layout_dirty();
}

void ListItem::set_label(std::string label) {
  if (label_ == label) return;
  label_ = std::move(label);
  label_width_ = -1.0F;  // 文案变了：宽度缓存作废（见 hpp 里 label_width_ 的说明）
  mark_layout_dirty();
}

void ListItem::set_subtitle(std::string subtitle) {
  if (subtitle_ == subtitle) return;
  subtitle_ = std::move(subtitle);
  subtitle_width_ = -1.0F;
  mark_layout_dirty();
}

void ListItem::set_selected(bool value) {
  if (selected_ == value) return;
  selected_ = value;
  mark_dirty();
}

void ListItem::apply_theme(const Theme& theme) {
  // 基类实现里已含 apply_text_overrides（本组件不重算字号/字色，主题态即默认态）；
  // 覆盖在 Element::apply_theme 末尾统一回放进 style_，measure/paint 从 style_ 取。
  //（容器 List 的下放覆盖会写进本项的 extras，见 List::apply_theme_to_items。）
  Element::apply_theme(theme);
}

void ListItem::measure(const RenderContext& context, const Constraints& constraints) {
  const TextPort& port = text_port_of(context);
  const Metrics& metrics = context.theme.metrics();
  // **文本宽度缓存**（见 hpp）：只量文案本身（不含内边距与夹取），
  // 它只取决于 `(文案, 字号)`。文案变由 `set_label`/`set_subtitle` 失效；
  // 字号变（主题换档 / `scale_fonts` / 排版覆盖）由这里比对字号失效。
  //
  // ⚠ 不从 style_.font_size 取：既有调用方（如 width-cache 测试）可不经过
  // apply_theme 直接 measure，style_ 停在构造默认值；度量口径必须与
  //「无覆盖 = 主题 font_base」保持一致（直接向意图侧问，不依赖回放时机）。
  const float label_font =
      text_size_override() > 0.0f ? text_size_override() : metrics.font_base;
  const float subtitle_font = label_font * (metrics.font_xs / metrics.font_base);
  if (label_width_ < 0.0F || label_width_font_size_ != label_font) {
    label_width_ = port.measure_width(label_, label_font);
    label_width_font_size_ = label_font;
  }
  float width = label_width_;
  if (!subtitle_.empty()) {
    if (subtitle_width_ < 0.0F || subtitle_width_font_size_ != subtitle_font) {
      subtitle_width_ = port.measure_width(subtitle_, subtitle_font);
      subtitle_width_font_size_ = subtitle_font;
    }
    width = std::max(width, subtitle_width_);
  }
  // 图标槽：宽度固定（不是按图标名量），让"带图标/不带图标"两种行的文本起点
  // 在同一列表里可预测（混排时不会一行偏左一行偏右）。
  if (!icon_.empty()) width += kIconSlot;
  width += kTextInset * 2.0f;
  width = std::max(width, 80.0f);
  if (constraints.max_width < kUnbounded) width = std::min(width, constraints.max_width);
  width = std::clamp(width, style_.min_width, style_.max_width);

  float height = style_.has_explicit_height() ? style_.height : kHeight;
  height = std::clamp(height, style_.min_height, style_.max_height);
  if (constraints.max_height < kUnbounded) height = std::min(height, constraints.max_height);
  measured_ = math::Size{width, height};
}

void ListItem::arrange(const RenderContext& context, math::Rect rect) {
  (void)context;
  bounds_ = rect;
  layout_dirty_ = false;
}

void ListItem::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty()) return;
  const auto& colors = context.theme.colors();
  const auto& metrics = context.theme.metrics();

  if (selected_) {
    canvas.fill_rect(bounds_, raster::Paint::solid(colors.primary_soft), metrics.radius_sm);
    const float bar_height = std::max(0.0f, bounds_.height - metrics.space_lg);
    const math::Rect indicator{bounds_.x + 1.0f, bounds_.y + (bounds_.height - bar_height) * 0.5f,
                               kIndicatorWidth, bar_height};
    canvas.fill_rect(indicator, raster::Paint::solid(colors.primary), kIndicatorWidth * 0.5f);
  } else if (hovered_) {
    canvas.fill_rect(bounds_, raster::Paint::solid(colors.surface_alt), metrics.radius_sm);
  }

  const math::Color label_color = [this, &colors]() {
    // 显式文字色覆盖（DSL `BoxProps::color/hex_color`）盖过选中/常态色
    //（与 Tree 行文本同口径）。lambda 而非直写：选中色的优先级在覆盖之下，
    // 直接三元表达式会把覆盖写法搞成两分支都问一遍。
    if (const auto& override_color = text_color_override(); override_color.has_value()) {
      return *override_color;
    }
    return selected_ ? colors.primary : colors.text;
  }();
  const math::Rect text_area = bounds_.inset(math::Insets::symmetric(
      kTextInset, metrics.space_xs));
  // 前置图标：垂直居中、与文本同一色调（选中态跟随标签色，视觉上是一行的）。
  math::Rect icon_area = text_area;
  if (!icon_.empty()) {
    const float icon_size = std::min(kIconSlot - 4.0f, text_area.height);
    icon_area = math::Rect{text_area.x, text_area.y + (text_area.height - icon_size) * 0.5f,
                           icon_size, icon_size};
    Icon::draw(canvas, icon_, icon_area, label_color, 0.0f);
  }
  // 与 measure 同一口径：向意图侧问字号（不依赖 apply_theme 回放时机）。
  const float label_size =
      text_size_override() > 0.0f ? text_size_override() : metrics.font_base;
  const math::Rect body_area =
      icon_.empty() ? text_area
                    : math::Rect{text_area.x + kIconSlot, text_area.y,
                                 std::max(0.0f, text_area.width - kIconSlot), text_area.height};
  if (subtitle_.empty()) {
    draw_text(context, canvas, label_, body_area, label_size, label_color, TextAlign::Start);
    return;
  }
  const float label_height = label_size * metrics.line_height_body;
  const math::Rect label_box{body_area.x, body_area.y, body_area.width, label_height};
  const math::Rect subtitle_box{body_area.x, label_box.bottom(), body_area.width,
                                body_area.bottom() - label_box.bottom()};
  draw_text(context, canvas, label_, label_box, label_size, label_color, TextAlign::Start);
  draw_text(context, canvas, subtitle_, subtitle_box, label_size * 0.75f, colors.text_muted,
            TextAlign::Start);
}

void ListItem::activate() {
  if (on_activate_) on_activate_(index_);
}

auto ListItem::on_event(const RenderContext& context, Event& event) -> bool {
  (void)context;
  // 点击族同权（一次按放恰好一条，见 `is_click_family`）：只认 `Click` 会让双击/三击
  // 落在行上时“点了没反应”。
  if (!is_click_family(event.kind)) return false;
  // 与 `invoke(click)` / 脚本 `ui_invoke` 共用同一条路径（见头文件注释）
  activate();
  event.handled = true;
  return true;
}

auto ListItem::semantics_text() const -> std::string {
  if (subtitle_.empty()) return label_;
  return std::format("{} · {}", label_, subtitle_);
}

auto ListItem::semantics_flags() const -> SemanticsFlags {
  SemanticsFlags flags = Element::semantics_flags();
  flags.selected = selected_;
  return flags;
}

// —— List ——

// —— 列表项的排版覆盖下放（与四先例的"各组件自己接"同口径）——

void ListItem::apply_container_text_overrides(const Element& container) {
  // 容器（List）记的排版覆盖镜像到本项（字是项画的，见 List::apply_theme_to_items
  // 的说明）。容器没设的那项镜像为空（`nullopt`/`-1`，即"无覆盖"），而不是保留
  // 旧值——每帧镜像一次，不会累积，也保证容器撤掉覆盖后项跟着回退。
  const auto& color = container.text_color_override();
  const float size = container.text_size_override();
  RenderExtras& state = extras();
  state.text_color_override = color;
  state.text_size_override = size;
  mark_layout_dirty();
}

// —— List（容器：自身不画字，排版覆盖下放给项）——

}  // namespace st::ui

ST_UI_COMPONENT_IMPL(::st::ui::ListItem);
