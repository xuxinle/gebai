// `Popover`：锚定式弹出面板（内容是真的子元素）。
//
// 设计理由与用法见 `include/st/ui/components/overlay/popover.hpp` 的头部注释——
// 这里只记**实现上必须守住的两条**：
//
// 1. **遮罩透明但不透点击**：`intercepts_input()` 在可见时返回 true，且
//    `on_event` 对落在面板外的 `MouseDown` 调 `dismiss()` 并**消费**该事件。
//    漏掉消费的后果是"点面板外既没关闭、又点穿了下面的按钮"——
//    那是两个 bug 叠在一起，而画面上只表现为"下面那个东西莫名其妙被触发了"。
//
// 2. **面板尺寸由内容驱动**：`measure` 先量内容、再加内边距；`arrange` 只决定
//    面板**放在哪**。反过来（先定面板大小再把内容塞进去）会让内容被裁——
//    而裁剪在这里没有任何视觉提示（面板背景照常画满）。
#include "st/ui/components/overlay/popover.hpp"

#include <algorithm>
#include <format>
#include <optional>

#include "st/raster/canvas.hpp"
#include "st/ui/style/theme.hpp"

#include "../components_internal.hpp"

namespace st::ui {

using components_internal::paint_raised_surface;

Popover::Popover(math::Point anchor) : anchor_(anchor) {
  // 内容容器：**普通 `Panel`**（列布局），不参与本元素的 `children()`，
  // 由本元素在 measure/arrange/paint 里显式驱动。
  auto panel = std::make_unique<Panel>(FlexDirection::Column);
  panel->style().gap = 8.0f;
  auto* raw = panel.get();
  // ⚠ 这里用 `owned_` 语义：`Element` 没有"私有子元素"设施，所以直接用
  // `add_child` 会把它变成本元素的子元素——那**正是我们要的**（子元素会
  // 正常参与 measure/arrange/paint/命中）。区别只在于：我们要能拿到它的指针。
  add_child(std::move(panel));
  content_ = raw;
}

void Popover::set_panel_width(float width) {
  panel_width_ = width > 0.0f ? width : 0.0f;
  mark_layout_dirty();
}

void Popover::set_anchor(math::Point anchor) {
  anchor_ = anchor;
  mark_layout_dirty();
}

void Popover::dismiss() {
  if (on_close) on_close();
}

void Popover::apply_theme(const Theme& theme) {
  // ## 遮罩**必须完全透明**（否则整个后景会被压暗）
  //
  // 本元素的 `bounds_` 是**整个视口**（`FillViewport`），而 `paint` 默认会按
  // `style().background` 铺满 bounds——把 `surface_raised` 写到那里，后景
  // 就整片变暗了（实测截图就是这样：弹窗周围灰了一圈）。
  //
  // 面板底色改在 `paint_content` 里**按 `panel_` 矩形**单独画。
  style().background = math::Color{0, 0, 0, 0};
  style().radius = 0.0f;
  style().border_width = 0.0f;
  // 子元素各自 `apply_theme`（`Element::apply_theme` 的默认链会往下走，
  // 但本元素重写了它，所以必须显式转一次）。
  Element::apply_theme(theme);
}

void Popover::measure(const RenderContext& context, const Constraints& constraints) {
  apply_theme(context.theme);
  const Metrics& metrics = context.theme.metrics();
  // 遮罩铺满分到的矩形（`FillViewport` 给的就是整个视口）。
  float width = constraints.max_width < kUnbounded ? constraints.max_width : 640.0f;
  float height = constraints.max_height < kUnbounded ? constraints.max_height : 480.0f;
  measured_ = math::Size{width, height};

  // 内容按“面板可用宽 - 两侧内边距”来量：这样长文本会正确换行，
  // 而不是先按视口宽排好、再被面板裁掉。
  float inner_limit = panel_width_ > 0.0f ? panel_width_ - kPadding * 2.0f : kMaxWidth - kPadding * 2.0f;
  if (inner_limit < 0.0f) inner_limit = 0.0f;
  Constraints inner = constraints;
  inner.max_width = inner_limit;
  // 高度不设上限：内容有多高面板就多高（`arrange` 会做越界夹取）。
  inner.max_height = kUnbounded;
  if (content_ != nullptr) {
    content_->measure(context, inner);
    panel_content_size_ = content_->measured_size();
  } else {
    panel_content_size_ = math::Size{0.0f, 0.0f};
  }
  (void)metrics;
}

void Popover::arrange(const RenderContext& context, math::Rect rect) {
  bounds_ = rect;
  const float content_w = panel_content_size_.width;
  // 面板宽：显式设定优先，否则按内容 + 内边距，夹在 [kMinWidth, kMaxWidth]。
  float width = panel_width_ > 0.0f ? panel_width_ : content_w + kPadding * 2.0f;
  width = std::clamp(width, kMinWidth, kMaxWidth);
  if (rect.width > 0.0f) width = std::min(width, rect.width);
  const float height = panel_content_size_.height + kPadding * 2.0f;

  // 锚点右下展开 → 越界**翻转** → 仍越界就夹取（与 `ContextMenu::arrange` 同一套数学）。
  //
  // 为什么翻转而不是直接夹取：夹取会让面板盖住锚点（那个按钮），用户在拖动时看不到
  // 自己点的是哪个控件；翻转则保证面板始终在锚点的"另一侧"。
  float x = anchor_.x;
  float y = anchor_.y;
  if (rect.width > 0.0f && x + width > rect.right()) {
    x = std::max(rect.x, anchor_.x - width);
  }
  if (rect.height > 0.0f && y + height > rect.bottom()) {
    y = std::max(rect.y, anchor_.y - height);
  }
  if (rect.width > 0.0f) x = std::min(x, std::max(rect.x, rect.right() - width));
  if (rect.height > 0.0f) y = std::min(y, std::max(rect.y, rect.bottom() - height));
  panel_ = math::Rect{x, y, width, height};
  arranged_ = true;

  if (content_ != nullptr) {
    content_->arrange(context, math::Rect{x + kPadding, y + kPadding, width - kPadding * 2.0f,
                                          content_w == 0.0f ? 0.0f : panel_content_size_.height});
  }
  layout_dirty_ = false;
}

void Popover::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (panel_.is_empty()) return;
  // 面板：阴影 + `surface_raised` 底 + 玻璃边缘（与 `Dialog`/`MenuPanel` 同一套
  // “亚克力抬升三件套”，所以弹层的观感在三种容器之间是一致的）。
  paint_raised_surface(context, canvas, panel_, context.theme.metrics().radius_md,
                       shadow_lg(context.theme));
  // 内容由 `Element::paint` 的常规链路画（本元素是它的父，子元素自然被遍历）。
  // 遮罩**不铺色**：弹层后面那层界面要继续可见（用户要看着它调 DPI，
  // 铺一层遮罩会让“调整效果”看不见——那正是这个面板存在的意义）。
}

auto Popover::on_event(const RenderContext& context, Event& event) -> bool {
  (void)context;
  if (!visible()) return false;
  // Esc：关闭（与 Dialog/ContextMenu 同一按键口径）。
  if (event.kind == EventKind::KeyDown && event.key == "escape") {
    dismiss();
    event.handled = true;
    return true;
  }
  // 面板外的按下：关闭并**消费**（不消费就会点穿到下层，见文件头第 1 条）。
  if (event.kind == EventKind::MouseDown && !panel_.contains(event.position)) {
    dismiss();
    event.handled = true;
    return true;
  }
  return false;
}

auto Popover::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "anchor") {
    return std::format("{:.1f},{:.1f}", static_cast<double>(anchor_.x),
                       static_cast<double>(anchor_.y));
  }
  if (name == "panel") {
    return std::format("{:.1f},{:.1f},{:.1f},{:.1f}", static_cast<double>(panel_.x),
                       static_cast<double>(panel_.y), static_cast<double>(panel_.width),
                       static_cast<double>(panel_.height));
  }
  if (name == "panel_width") return std::format("{:.1f}", static_cast<double>(panel_width_));
  return std::nullopt;
}

auto Popover::property_names() const -> std::vector<std::string_view> {
  return {"anchor", "panel", "panel_width"};
}

}  // namespace st::ui
