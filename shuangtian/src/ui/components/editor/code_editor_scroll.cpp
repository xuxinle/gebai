
// ─────────────────────────────────────────────────────────────────────
// 滚动条（绘制 + 拖拽）
//
// 两条滚动条的几何在**绘制时算好并缓存一个矩形**，因为 `cursor_at`（指针光标查询）
// 拿不到 `RenderContext`——而滚动条可见性依赖内容尺寸（要量文本）。
// 缓存的滞后期只有一帧，且滚动条的出现/消失不由鼠标驱动。
// ─────────────────────────────────────────────────────────────────────

#include "st/ui/components/editor/code_editor.hpp"

#include <algorithm>

namespace st::ui {

namespace {

/// 滚动条粗细（逻辑像素）。
/// 滚动条相对边缘的留白。
/// 滑块最小长度（否则长文件里会细得抓不住）。
constexpr float kMinThumbLength = 24.0F;

}  // namespace

auto CodeEditor::content_size() const -> math::Size {
  ensure_geometry_for_layout();
  return math::Size{layout_.content_width(), layout_.content_height()};
}

auto CodeEditor::viewport_size() const -> math::Size {
  return math::Size{content_width(), bounds_.height - kEditorInsetY * 2.0F};
}

auto CodeEditor::max_scroll() const -> math::Point {
  const auto content = content_size();
  const auto viewport = viewport_size();
  // `scroll_beyond_last_line`：允许末行滚到视口顶部（下方留白），
  // 而不是停在“最后一行刚好贴底”。写作时这很有用——光标在最后一行时
  // 屏幕上还是能留出几行空白，不让它贴底。
  const float extra = scroll_beyond_last_line_ ? viewport.height : 0.0F;
  return math::Point{std::max(0.0F, content.width - viewport.width),
                     std::max(0.0F, content.height - viewport.height + extra)};
}

void CodeEditor::scroll_by(float dx, float dy) {
  const float before_x = scroll_.x;
  const float before_y = scroll_.y;
  scroll_.x += dx;
  scroll_.y += dy;
  clamp_scroll();
  if (scroll_.x != before_x || scroll_.y != before_y) {
    mark_dirty();
    record_damage_rect(bounds_);
    reposition_gutter_buttons();
    if (on_scroll) {
      on_scroll();
    }
  }
}

void CodeEditor::set_scroll_beyond_last_line(bool value) {
  if (scroll_beyond_last_line_ == value) {
    return;
  }
  scroll_beyond_last_line_ = value;
  clamp_scroll();
  mark_dirty();
}

auto CodeEditor::first_visible_line() const -> std::size_t {
  ensure_geometry_for_layout();
  if (layout_.visual_row_count() == 0) {
    return 1;
  }
  // 取“最后一个行起点 ≤ scroll_.y 的视觉行”。
  //
  // `scroll_.y == 0` 时不能写成 `scroll_.y > 0 ? row_at_y(...) : 0` 就完事：
  // 若外层的 `logical_line + 1` 落到了三元式之外，回 0 那支就被当成了
  // “逻辑行号 0”，对外就多了个 `0`（实测：未滚动的编辑器 `first_visible_line` 回 0）。
  const std::size_t row = layout_.row_at_y(std::max(0.0F, scroll_.y));
  return layout_.row(std::min(row, layout_.visual_row_count() - 1)).logical_line + 1;
}

auto CodeEditor::last_visible_line() const -> std::size_t {
  ensure_geometry_for_layout();
  const auto viewport = viewport_size();
  const std::size_t rows = layout_.visual_row_count();
  if (rows == 0) {
    return 1;
  }
  const auto row = std::min(layout_.row_at_y(scroll_.y + viewport.height), rows - 1);
  return layout_.row(row).logical_line + 1;
}

auto CodeEditor::visible_line_count() const -> std::size_t {
  const auto first = first_visible_line();
  const auto last = last_visible_line();
  return last >= first ? last - first + 1 : 0;
}

auto CodeEditor::caret_offset_x() const -> float {
  const auto mapper = make_mapper();
  return mapper.offset_to_point(carets_.primary().caret).x;
}

auto CodeEditor::v_scroll_bar_rect() const -> math::Rect {
  const auto content = content_size();
  const auto viewport = viewport_size();
  if (content.height <= viewport.height || viewport.width <= 0.0F) {
    return {};   // 不需要滚动条
  }
  // ## 滚动条贴**外侧**，不是贴正文右缘
  //
  // 差异视图里两栏各自贴中缝：左栏的正文在左、行号槽在右，若滚动条还贴
  // "正文右缘"就会落在**中缝那一侧**（实测：两条滚动条挤在中缝两边，
  // 用户指出"滚动条没有调整到另一方向"）。滚动条属于"窗口边框"性质的
  // 控件，应始终贴**编辑器的外侧边缘**。
  //
  // 判据：行号在右边（`mirror_gutter_`）⇒ 外侧是**左缘**；否则外侧是右缘。
  const float track_x = mirror_gutter_
                            ? (bounds_.x + kScrollBarMargin)
                            : (bounds_.x + bounds_.width - kScrollBarThickness - kScrollBarMargin);
  return math::Rect{track_x, bounds_.y + kScrollBarMargin, kScrollBarThickness,
                    bounds_.height - kScrollBarMargin * 2.0F};
}

auto CodeEditor::h_scroll_bar_rect() const -> math::Rect {
  const auto content = content_size();
  const auto viewport = viewport_size();
  if (content.width <= viewport.width || viewport.width <= 0.0F) {
    return {};
  }
  // 只跨正文区（不横穿两侧行号槽）
  const auto body = content_rect();
  return math::Rect{body.x + kScrollBarMargin,
                    bounds_.y + bounds_.height - kScrollBarThickness - kScrollBarMargin,
                    std::max(0.0F, body.width - kScrollBarMargin * 2.0F), kScrollBarThickness};
}

auto CodeEditor::v_scroll_thumb_rect() const -> math::Rect {
  const auto track = v_scroll_bar_rect();
  if (track.width <= 0.0F) {
    return {};
  }
  const auto content = content_size();
  const auto viewport = viewport_size();
  if (content.height <= 0.0F) {
    return {};
  }
  const float ratio = std::min(1.0F, viewport.height / content.height);
  const float thumb_height = std::max(kMinThumbLength, track.height * ratio);
  const float max_offset = std::max(0.1F, content.height - viewport.height);
  const float travel = track.height - thumb_height;
  const float y = track.y + std::clamp(scroll_.y / max_offset, 0.0F, 1.0F) * travel;
  return math::Rect{track.x, y, track.width, thumb_height};
}

auto CodeEditor::h_scroll_thumb_rect() const -> math::Rect {
  const auto track = h_scroll_bar_rect();
  if (track.height <= 0.0F) {
    return {};
  }
  const auto content = content_size();
  const auto viewport = viewport_size();
  if (content.width <= 0.0F) {
    return {};
  }
  const float ratio = std::min(1.0F, viewport.width / content.width);
  const float thumb_width = std::max(kMinThumbLength, track.width * ratio);
  const float max_offset = std::max(0.1F, content.width - viewport.width);
  const float travel = track.width - thumb_width;
  const float x = track.x + std::clamp(scroll_.x / max_offset, 0.0F, 1.0F) * travel;
  return math::Rect{x, track.y, thumb_width, track.height};
}

void CodeEditor::paint_scroll_bars(const RenderContext& context, raster::Surface& canvas) const {
  const auto& colors = context.theme.colors();

  // 几何**总是**算并存下（`cursor_at` 靠它做分区判定）：
  // 否则一旦“不显形就不存矩形”，指针移到原本的滚动条位置时
  // `cursor_at` 报 `Text`，而用户看到的是“移到那里没反应”。
  const auto v_track = v_scroll_bar_rect();
  const auto h_track = h_scroll_bar_rect();
  last_v_bar_rect_ = v_track;
  last_h_bar_rect_ = h_track;

  // ## 颜色用**主题令牌**（`scrollbar_thumb` / `scrollbar_track`）
  //
  // 这两个色位是专为滚动条新开的（见 `Palette::scrollbar_thumb` 的注释），
  // 不借 `text_muted`（它是对比度 ≥4.5:1 的弱文字色，拿来画装饰性指示会过重）。
  //
  // ## 三档强度照搬 IDEA（`IntUiScrollbarStyling.kt` windowsAndLinux）
  //
  // IDEA 的静默与激活档**同一色相**，只提 alpha——所以切换时不会“变色”，
  // 只觉得“变实了一点”。 令牌里存的是**基数 alpha**（浅色 0.20 / 暗色 0.35），
  // 这里按状态乘一个系数：
  //
  // | 状态 | 滑块 | 轨道底 |
  // |---|---|---|
  // | 静默 | 基数（IDEA 0.20）| 不画（IDEA `trackBackground` alpha 就是 0）|
  // | 悬浮 | ×1.4 | 淡显 |
  // | 拖动 | ×2.0 | 淡显 |
  //
  // 曾经的实现有两个问题：静默档直接用**不透明** `text_muted`（常态过
  // 重、扮戏），悬浮档换成完全不透明的 `text`（色相突变）；实测两者像素
  // 只差 3/255，档次没拉开，反而常态很脏。
  const auto thumb_base = colors.scrollbar_thumb;
  const auto track_base = colors.scrollbar_track;

  const bool v_active = v_bar_hovered_ || v_dragging_;
  if (v_track.width > 0.0F) {
    if (v_active) {
      // 轨道：静默不画（令牌 alpha 0），激活才显形
      canvas.fill_rect(v_track, raster::Paint::solid(track_base), 0.0F);
    }
    const auto thumb = v_scroll_thumb_rect();
    if (thumb.width > 0.0F) {
      const float factor = v_dragging_ ? 2.0F : (v_bar_hovered_ ? 1.4F : 1.0F);
      canvas.fill_rect(thumb, raster::Paint::solid(thumb_base.scale_alpha(factor)),
                       thumb.width * 0.5F);
    }
  }

  const bool h_active = h_bar_hovered_ || h_dragging_;
  if (h_track.height > 0.0F) {
    if (h_active) {
      canvas.fill_rect(h_track, raster::Paint::solid(track_base), 0.0F);
    }
    const auto thumb = h_scroll_thumb_rect();
    if (thumb.height > 0.0F) {
      const float factor = h_dragging_ ? 2.0F : (h_bar_hovered_ ? 1.4F : 1.0F);
      canvas.fill_rect(thumb, raster::Paint::solid(thumb_base.scale_alpha(factor)),
                       thumb.height * 0.5F);
    }
  }
}

void CodeEditor::apply_v_scroll_drag(float pointer_y) {
  const auto track = v_scroll_bar_rect();
  const auto thumb = v_scroll_thumb_rect();
  if (track.height <= 0.0F) {
    return;
  }
  const auto content = content_size();
  const auto viewport = viewport_size();
  const float travel = track.height - thumb.height;
  if (travel <= 0.0F) {
    return;
  }
  const float relative = std::clamp(pointer_y - v_drag_offset_ - track.y, 0.0F, travel);
  const float max_offset = std::max(0.1F, content.height - viewport.height);
  const float before = scroll_.y;
  scroll_.y = (relative / travel) * max_offset;
  clamp_scroll();
  if (scroll_.y != before) {
    mark_dirty();
    record_damage_rect(bounds_);
  }
}

void CodeEditor::apply_h_scroll_drag(float pointer_x) {
  const auto track = h_scroll_bar_rect();
  const auto thumb = h_scroll_thumb_rect();
  if (track.width <= 0.0F) {
    return;
  }
  const auto content = content_size();
  const auto viewport = viewport_size();
  const float travel = track.width - thumb.width;
  if (travel <= 0.0F) {
    return;
  }
  const float relative = std::clamp(pointer_x - h_drag_offset_ - track.x, 0.0F, travel);
  const float max_offset = std::max(0.1F, content.width - viewport.width);
  const float before = scroll_.x;
  scroll_.x = (relative / travel) * max_offset;
  clamp_scroll();
  if (scroll_.x != before) {
    mark_dirty();
    record_damage_rect(bounds_);
  }
}

}  // namespace st::ui
