/// `ScrollBar` 的实现（从 `scroll.cpp` 聚合文件拆出，2026-12-20）。

#include "st/ui/components/scroll/scroll_bar.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <optional>
#include "st/raster/paint.hpp"
#include "st/raster/surface.hpp"
#include "st/math/path.hpp"
#include "st/ui/core/wheel.hpp"

namespace st::ui {

namespace {

[[nodiscard]] auto clamp_scroll(float offset, float maximum) noexcept -> float {
  if (maximum <= 0.0f) return 0.0f;
  if (offset < 0.0f) return 0.0f;
  return offset > maximum ? maximum : offset;
}

}  // namespace

ScrollBar::ScrollBar() {
  style_.width = kBarWidth;
  style_.background = math::Color{0, 0, 0, 0};
}

auto ScrollBar::max_offset() const noexcept -> float {
  const float value = content_height_ - viewport_height_;
  return value > 0.0f ? value : 0.0f;
}

auto ScrollBar::thumb_ratio() const noexcept -> float {
  if (content_height_ <= 0.0f || viewport_height_ <= 0.0f) return 1.0f;
  return std::clamp(viewport_height_ / content_height_, 0.08f, 1.0f);
}

auto ScrollBar::thumb_length() const noexcept -> float {
  const float track = bounds_.height;
  if (track <= 0.0f) return 0.0f;
  const float length = track * thumb_ratio();
  return std::clamp(length, std::min(kMinThumbLength, track), track);
}

auto ScrollBar::thumb_rect() const noexcept -> math::Rect {
  if (bounds_.is_empty()) return math::Rect{};
  const float length = thumb_length();
  const float travel = bounds_.height - length;
  float y = bounds_.y;
  const float maximum = max_offset();
  if (travel > 0.0f && maximum > 0.0f) y += (offset_ / maximum) * travel;
  const float width = hovered_width();
  return math::Rect{bounds_.right() - width, y, width, length};
}

void ScrollBar::set_scroll_geometry(float content_height, float viewport_height,
                                    float offset) noexcept {
  content_height_ = content_height > 0.0f ? content_height : 0.0f;
  viewport_height_ = viewport_height > 0.0f ? viewport_height : 0.0f;
  offset_ = clamp_scroll(offset, max_offset());
  mark_dirty();
}

void ScrollBar::measure(const RenderContext& context, const Constraints& constraints) {
  (void)context;
  float width = kBarWidth;
  if (style_.has_explicit_width()) width = style_.width;
  width = std::clamp(width, style_.min_width, style_.max_width);
  float height = constraints.max_height < kUnbounded ? constraints.max_height : 200.0f;
  if (style_.has_explicit_height()) height = style_.height;
  height = std::clamp(height, style_.min_height, style_.max_height);
  measured_ = math::Size{width, height};
}

void ScrollBar::arrange(const RenderContext& context, math::Rect rect) {
  (void)context;
  bounds_ = rect;
  layout_dirty_ = false;
}

void ScrollBar::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty()) return;
  const auto& colors = context.theme.colors();
  const float pill = context.theme.metrics().radius_pill;
  const bool active = hovered_ || dragging_;
  if (active) {
    canvas.fill_rect(bounds_, raster::Paint::solid(colors.surface_alt), pill,
                     raster::DrawOptions{.opacity = 0.7f});
  }
  canvas.fill_rect(thumb_rect(),
                   raster::Paint::solid(active ? colors.text_faint : colors.border_strong), pill);
}

void ScrollBar::apply_pointer(float pointer_y) {
  const float track = bounds_.height;
  const float length = thumb_length();
  const float travel = track - length;
  if (travel <= 0.0f) return;
  float ratio = (pointer_y - grab_ - bounds_.y) / travel;
  ratio = std::clamp(ratio, 0.0f, 1.0f);
  offset_ = ratio * max_offset();
  mark_dirty();
  if (on_scroll_) on_scroll_(offset_);
}

auto ScrollBar::on_event(const RenderContext& context, Event& event) -> bool {
  (void)context;
  if (event.kind == EventKind::MouseDown) {
    if (!bounds_.contains(event.position)) return false;
    const math::Rect thumb = thumb_rect();
    dragging_ = true;
    if (event.position.y >= thumb.y && event.position.y <= thumb.bottom()) {
      grab_ = event.position.y - thumb.y;
    } else {
      grab_ = thumb.height * 0.5f;
      apply_pointer(event.position.y);
    }
    mark_dirty();
    return true;
  }
  if (event.kind == EventKind::MouseMove) {
    if (!dragging_) return false;
    apply_pointer(event.position.y);
    return true;
  }
  if (event.kind == EventKind::MouseUp || event.kind == EventKind::Click) {
    if (!dragging_) return false;
    dragging_ = false;
    mark_dirty();
    return true;
  }
  return false;
}

auto ScrollBar::hit_test(math::Point point) const noexcept -> bool {
  if (!visible_ || !enabled_) return false;
  return bounds_.inflate(2.0f).contains(point);
}

auto ScrollBar::semantics_value() const -> std::string {
  return std::format("offset={:.0f}", offset_);
}

// —— ScrollView ——

}  // namespace st::ui

ST_UI_COMPONENT_IMPL(::st::ui::ScrollBar);
