#include "zhiwang_view.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "st/raster/paint.hpp"
#include "st/raster/surface.hpp"
#include "st/ui/text/line_layout.hpp"
#include "st/ui/text/text_port.hpp"

namespace zhiwang {
namespace {

constexpr float kNear = 0.05f;
constexpr float kMinDistance = 3.0f;
constexpr float kMaxDistance = 90.0f;
constexpr float kPitchLimit = 1.45f;

[[nodiscard]] auto text_port_of(const st::ui::RenderContext& context) -> const st::ui::TextPort& {
  return context.text != nullptr ? *context.text : st::ui::NullTextPort::instance();
}

[[nodiscard]] auto lerp(float low, float high, float t) noexcept -> float {
  return low + (high - low) * std::clamp(t, 0.0f, 1.0f);
}

[[nodiscard]] auto mix(st::math::Color from, st::math::Color to, float t) noexcept
    -> st::math::Color {
  const float ratio = std::clamp(t, 0.0f, 1.0f);
  const auto channel = [ratio](std::uint8_t low, std::uint8_t high) {
    const float value =
        static_cast<float>(low) + (static_cast<float>(high) - static_cast<float>(low)) * ratio;
    return static_cast<std::uint8_t>(std::clamp(value + 0.5f, 0.0f, 255.0f));
  };
  return st::math::Color{channel(from.r, to.r), channel(from.g, to.g), channel(from.b, to.b),
                         channel(from.a, to.a)};
}

[[nodiscard]] auto distance_to_segment(st::math::Point point, st::math::Point from,
                                       st::math::Point to) noexcept -> float {
  const float dx = to.x - from.x;
  const float dy = to.y - from.y;
  const float length_squared = dx * dx + dy * dy;
  if (length_squared <= 1e-6f) {
    const float px = point.x - from.x;
    const float py = point.y - from.y;
    return std::sqrt(px * px + py * py);
  }
  const float t =
      std::clamp(((point.x - from.x) * dx + (point.y - from.y) * dy) / length_squared, 0.0f, 1.0f);
  const float px = point.x - (from.x + dx * t);
  const float py = point.y - (from.y + dy * t);
  return std::sqrt(px * px + py * py);
}

/// 一条边的屏幕折线：普通边走层间贝塞尔，**回边走外侧车道**。
///
/// 为什么回边不能走同一条贝塞尔：它的两端在 X 上几乎重合（同层）或从后指向前，
/// 直线会横穿整个网络、把中间的节点全部盖住，读者分不清"这是一条回边"还是
/// "几层之间连线重叠"。从外侧绕过去，环才看得出来。
void build_edge_points(const ScreenEdge& edge, const ScreenEdge&, st::math::Point from,
                       st::math::Point to, int segments, std::vector<st::math::Point>& out) {
  out.clear();
  if (edge.recurrent) {
    // 回边沿**外侧车道**绕行：从源点向下拱出再回到目标。
    //
    // 为何不能走普通贝塞尔：回边两端在 X 上很近（甚至目标更靠左），直线会从
    // 网络内部穿过去、把中间节点全部盖住——那样读者分不清“这是一条回边”还是
    // “几条线重叠”。从下方拱出去，环才看得出来。
    //
    // 拱高按跨度定（|Δx| 小时也要有固定最小拱高），否则窄跨度下的回边会贴上节点。
    const float mid_x = (from.x + to.x) * 0.5f;
    const float arch = std::max(std::abs(to.x - from.x) * 0.45f, 130.0f);
    const float base_y = std::max(from.y, to.y);
    const st::math::Point c1{mid_x - arch * 0.55f, base_y + arch};
    const st::math::Point c2{mid_x + arch * 0.55f, base_y + arch};
    for (int step = 0; step <= segments; ++step) {
      const float t = static_cast<float>(step) / static_cast<float>(segments);
      const float inv = 1.0f - t;
      out.push_back(st::math::Point{inv * inv * inv * from.x + 3 * inv * inv * t * c1.x +
                                        3 * inv * t * t * c2.x + t * t * t * to.x,
                                    inv * inv * inv * from.y + 3 * inv * inv * t * c1.y +
                                        3 * inv * t * t * c2.y + t * t * t * to.y});
    }
    return;
  }
  const float dx = std::max(to.x - from.x, 1.0f);
  const float bend = dx * 0.42f;
  const st::math::Point c1{from.x + bend, from.y};
  const st::math::Point c2{to.x - bend, to.y};
  for (int step = 0; step <= segments; ++step) {
    const float t = static_cast<float>(step) / static_cast<float>(segments);
    const float inv = 1.0f - t;
    out.push_back(st::math::Point{
        inv * inv * inv * from.x + 3 * inv * inv * t * c1.x + 3 * inv * t * t * c2.x + t * t * t * to.x,
        inv * inv * inv * from.y + 3 * inv * inv * t * c1.y + 3 * inv * t * t * c2.y + t * t * t * to.y});
  }
}

}  // namespace

// —— 相机 ——

auto OrbitCamera::eye() const -> st::math::Vec3 {
  const float cos_pitch = std::cos(pitch);
  return st::math::Vec3{target.x + distance * cos_pitch * std::sin(yaw),
                        target.y + distance * std::sin(pitch),
                        target.z + distance * cos_pitch * std::cos(yaw)};
}

auto OrbitCamera::view_matrix() const -> st::math::Mat4 {
  return st::math::Mat4::look_at(eye(), target, st::math::Vec3{0.0f, 1.0f, 0.0f});
}

// —— ZhiwangView ——

ZhiwangView::ZhiwangView() {
  set_id("zhiwang-view");
  background_ = st::math::Color{0x08, 0x0C, 0x16, 0xFF};
  border_ = st::math::Color{0x22, 0x2C, 0x40, 0xFF};
  grid_ = st::math::Color{0x18, 0x20, 0x30, 0xFF};
  text_color_ = st::math::Color{0xE6, 0xEC, 0xF6, 0xFF};
  muted_color_ = st::math::Color{0x8A, 0x99, 0xB4, 0xFF};
  accent_ = st::math::Color{0x64, 0xD2, 0xFF, 0xFF};
  style().grow = true;
}

void ZhiwangView::apply_theme(const st::ui::Theme& theme) {
  const auto& colors = theme.colors();
  background_ = mix(colors.bg, st::math::Color{0x00, 0x00, 0x00, 0xFF}, 0.4f);
  border_ = colors.border;
  grid_ = mix(colors.bg, colors.border, 0.45f);
  text_color_ = colors.text;
  muted_color_ = colors.text_muted;
  accent_ = colors.primary;
  mark_dirty();
}

void ZhiwangView::measure(const st::ui::RenderContext& context, const st::ui::Constraints& constraints) {
  (void)context;
  // 宽度报固有值（让 SplitView 有东西可分），高度吃满。
  constexpr float kPreferredWidth = 820.0f;
  const float height = st::ui::fill_height(constraints, style().height, 560.0f);
  measured_ = st::math::Size{kPreferredWidth, std::max(height, 0.0f)};
}

void ZhiwangView::arrange(const st::ui::RenderContext& context, st::math::Rect rect) {
  const bool size_changed = std::abs(rect.width - bounds_.width) > 0.5f ||
                            std::abs(rect.height - bounds_.height) > 0.5f;
  Element::arrange(context, rect);
  if (layout_.empty()) return;
  if (frame_pending_ && rect.width > 0.5f && rect.height > 0.5f) {
    frame_pending_ = false;
    frame_all();
    return;
  }
  if (size_changed && rect.width > 0.5f && rect.height > 0.5f) frame_all();
}

void ZhiwangView::bind(const GraphNet* network) {
  network_ = network;
  rebuild_layout();
}

void ZhiwangView::rebuild_layout() {
  if (network_ != nullptr) {
    layout_ = build_graph_layout(*network_);
  } else {
    layout_ = GraphLayout{};
  }
  frame_pending_ = true;
  screen_dirty_ = true;
  picked_edge_.reset();
  picked_node_.reset();
  mark_layout_dirty();
  mark_dirty();
}

auto ZhiwangView::refresh() -> bool {
  if (network_ == nullptr) return false;
  // 快照：每个节点的标量值、每条边的弯曲度、回边标记、出生高亮。
  // 快照的必要性与矩阵版相同——绘制中途训练推进会让画面半新半旧。
  values_.assign(static_cast<std::size_t>(network_->node_count()), 0.0f);
  birth_glow_.assign(values_.size(), 0.0f);
  for (int index = 0; index < network_->node_count(); ++index) {
    const GraphNode& node = network_->nodes()[static_cast<std::size_t>(index)];
    values_[static_cast<std::size_t>(index)] = node.value;
    birth_glow_[static_cast<std::size_t>(index)] = node.birth_glow;
  }
  edge_curves_.clear();
  edge_ends_.clear();
  bends_.assign(static_cast<std::size_t>(network_->edge_count()), 0.0f);
  recurrent_.assign(static_cast<std::size_t>(network_->edge_count()), false);
  for (int index = 0; index < network_->edge_count(); ++index) {
    const GraphEdge& edge = network_->edges()[static_cast<std::size_t>(index)];
    bends_[static_cast<std::size_t>(index)] = edge.curve.bend();
    recurrent_[static_cast<std::size_t>(index)] = edge.recurrent;
    edge_curves_.push_back(edge.curve);
    edge_ends_.emplace_back(edge.from, edge.to);
  }
  screen_dirty_ = true;
  mark_dirty();
  return true;
}

void ZhiwangView::set_flowing(bool flowing) {
  if (flowing_ == flowing) return;
  flowing_ = flowing;
  mark_dirty();
}

void ZhiwangView::orbit(float delta_yaw, float delta_pitch) {
  camera_.yaw += delta_yaw;
  camera_.pitch = std::clamp(camera_.pitch + delta_pitch, -kPitchLimit, kPitchLimit);
  screen_dirty_ = true;
  mark_dirty();
}

void ZhiwangView::zoom_by(float factor) {
  if (factor <= 0.0f) return;
  camera_.distance = std::clamp(camera_.distance / factor, kMinDistance, kMaxDistance);
  screen_dirty_ = true;
  mark_dirty();
}

void ZhiwangView::reset_view() {
  camera_ = OrbitCamera{};
  frame_pending_ = true;
  frame_all();
}

void ZhiwangView::frame_all() {
  if (layout_.empty()) return;
  camera_.target = layout_.center;
  camera_.distance = std::clamp(layout_.radius * 1.6f, kMinDistance, kMaxDistance);
  // 用**投影后的屏幕包络**收敛取景（与矩阵版同一手法：包围球会被 X 方向主导，
  // 结果是图只占中间一小块）。迭代次数固定，避免结果依赖起始状态。
  constexpr float kFillRatio = 0.82f;
  for (int iteration = 0; iteration < 6; ++iteration) {
    float min_x = 1e9f;
    float max_x = -1e9f;
    float min_y = 1e9f;
    float max_y = -1e9f;
    for (const auto& layer : layout_.layers) {
      for (const auto& slot : layer) {
        st::math::Point point{};
        float depth = 0.0f;
        if (!project(slot.position, point, depth)) continue;
        min_x = std::min(min_x, point.x);
        max_x = std::max(max_x, point.x);
        min_y = std::min(min_y, point.y);
        max_y = std::max(max_y, point.y);
      }
    }
    if (min_x > max_x || bounds_.width < 1.0f || bounds_.height < 1.0f) break;
    const float ratio = std::max((max_x - min_x) / bounds_.width, (max_y - min_y) / bounds_.height);
    if (ratio <= 1e-4f) break;
    camera_.distance =
        std::clamp(camera_.distance * ratio / kFillRatio, kMinDistance, kMaxDistance);
    const float depth_scale =
        2.0f * camera_.distance * std::tan(std::max(camera_.fov_y, 0.05f) * 0.5f) / bounds_.height;
    if (depth_scale > 1e-6f) {
      const st::math::Vec3 forward = (camera_.target - camera_.eye()).normalized();
      const st::math::Vec3 right = forward.cross(st::math::Vec3{0.0f, 1.0f, 0.0f}).normalized();
      const st::math::Vec3 up = right.cross(forward);
      const st::math::Point center = bounds_.center();
      const float shift_right = ((min_x + max_x) * 0.5f - center.x) * depth_scale;
      const float shift_up = -((min_y + max_y) * 0.5f - center.y) * depth_scale;
      const float limit = layout_.radius;
      camera_.target = camera_.target + right * std::clamp(shift_right, -limit, limit) +
                                             up * std::clamp(shift_up, -limit, limit);
    }
  }
  screen_dirty_ = true;
  mark_dirty();
}

void ZhiwangView::clear_pick() {
  picked_edge_.reset();
  picked_node_.reset();
  mark_dirty();
  if (on_selection_changed) on_selection_changed();
}

// —— 投影与缓存 ——

auto ZhiwangView::project(const st::math::Vec3& world, st::math::Point& out, float& depth) const -> bool {
  const st::math::Mat4 view = camera_.view_matrix();
  const float vx = view.value(0, 0) * world.x + view.value(0, 1) * world.y + view.value(0, 2) * world.z +
                   view.value(0, 3);
  const float vy = view.value(1, 0) * world.x + view.value(1, 1) * world.y + view.value(1, 2) * world.z +
                   view.value(1, 3);
  const float vz = view.value(2, 0) * world.x + view.value(2, 1) * world.y + view.value(2, 2) * world.z +
                   view.value(2, 3);
  const float distance_along_view = -vz;
  if (distance_along_view <= kNear) return false;
  depth = distance_along_view;
  const float aspect = bounds_.height > 1.0f ? bounds_.width / bounds_.height : 1.0f;
  const float focal = 1.0f / std::tan(std::max(camera_.fov_y, 0.05f) * 0.5f);
  const float ndc_x = (vx * focal / std::max(aspect, 0.05f)) / distance_along_view;
  const float ndc_y = (vy * focal) / distance_along_view;
  out = st::math::Point{bounds_.x + (ndc_x * 0.5f + 0.5f) * bounds_.width,
                        bounds_.y + (0.5f - ndc_y * 0.5f) * bounds_.height};
  return true;
}

void ZhiwangView::rebuild_screen_cache() const {
  screen_nodes_.clear();
  screen_edges_.clear();
  if (layout_.empty()) {
    screen_dirty_ = false;
    return;
  }
  const float focal = 1.0f / std::tan(std::max(camera_.fov_y, 0.05f) * 0.5f);
  const auto pixels_per_unit = [&](float depth) {
    return (bounds_.height * 0.5f) * focal / std::max(depth, kNear);
  };

  // 节点
  std::vector<st::math::Point> node_points(static_cast<std::size_t>(network_ != nullptr ? network_->node_count() : 0));
  std::vector<float> node_depths(node_points.size(), 1.0f);
  std::vector<bool> visible(node_points.size(), false);
  for (const auto& layer : layout_.layers) {
    for (const auto& slot : layer) {
      st::math::Point center{};
      float depth = 0.0f;
      if (!project(slot.position, center, depth)) continue;
      ScreenNode node{};
      node.center = center;
      node.depth = depth;
      node.node = slot.node;
      node.radius = std::max(3.0f, 0.30f * pixels_per_unit(depth));
      if (static_cast<std::size_t>(slot.node) < values_.size()) {
        node.value = values_[static_cast<std::size_t>(slot.node)];
        node.born_glow = birth_glow_[static_cast<std::size_t>(slot.node)];
      }
      if (network_ != nullptr) {
        const GraphNode& source = network_->nodes()[static_cast<std::size_t>(slot.node)];
        node.is_input = source.is_input;
        node.is_output = source.is_output;
      }
      if (static_cast<std::size_t>(slot.node) < node_points.size()) {
        node_points[static_cast<std::size_t>(slot.node)] = center;
        node_depths[static_cast<std::size_t>(slot.node)] = depth;
        visible[static_cast<std::size_t>(slot.node)] = true;
      }
      screen_nodes_.push_back(node);
    }
  }

  // 边（用投影后的节点位置生成折线；回边走外侧车道）
  for (int index = 0; index < static_cast<int>(edge_ends_.size()); ++index) {
    const auto [from, to] = edge_ends_[static_cast<std::size_t>(index)];
    if (from < 0 || to < 0) continue;
    if (static_cast<std::size_t>(from) >= node_points.size() ||
        static_cast<std::size_t>(to) >= node_points.size()) {
      continue;
    }
    if (!visible[static_cast<std::size_t>(from)] || !visible[static_cast<std::size_t>(to)]) continue;
    ScreenEdge edge{};
    edge.edge = index;
    edge.from = from;
    edge.to = to;
    edge.recurrent = static_cast<std::size_t>(index) < recurrent_.size() &&
                     recurrent_[static_cast<std::size_t>(index)];
    edge.bend = static_cast<std::size_t>(index) < bends_.size() ? bends_[static_cast<std::size_t>(index)]
                                                                : 0.0f;
    edge.depth = (node_depths[static_cast<std::size_t>(from)] + node_depths[static_cast<std::size_t>(to)]) *
                 0.5f;
    const int segments = edge.recurrent ? 26 : 14;
    build_edge_points(edge, edge, node_points[static_cast<std::size_t>(from)],
                      node_points[static_cast<std::size_t>(to)], segments, edge.points);
    screen_edges_.push_back(std::move(edge));
  }

  std::sort(screen_nodes_.begin(), screen_nodes_.end(),
            [](const ScreenNode& left, const ScreenNode& right) { return left.depth > right.depth; });
  std::sort(screen_edges_.begin(), screen_edges_.end(),
            [](const ScreenEdge& left, const ScreenEdge& right) { return left.depth > right.depth; });
  screen_dirty_ = false;
}

auto ZhiwangView::node_at(st::math::Point point) const -> std::optional<int> {
  if (screen_dirty_) rebuild_screen_cache();
  float best_depth = std::numeric_limits<float>::max();
  std::optional<int> result{};
  for (const ScreenNode& node : screen_nodes_) {
    const float dx = point.x - node.center.x;
    const float dy = point.y - node.center.y;
    const float radius = std::max(node.radius + 4.0f, 9.0f);
    if (dx * dx + dy * dy > radius * radius) continue;
    if (node.depth < best_depth) {
      best_depth = node.depth;
      result = node.node;
    }
  }
  return result;
}

auto ZhiwangView::edge_at(st::math::Point point) const -> std::optional<int> {
  if (screen_dirty_) rebuild_screen_cache();
  float best = std::numeric_limits<float>::max();
  std::optional<int> result{};
  constexpr float kTolerance = 5.0f;
  for (const ScreenEdge& edge : screen_edges_) {
    float nearest = std::numeric_limits<float>::max();
    for (std::size_t index = 1; index < edge.points.size(); ++index) {
      nearest = std::min(nearest,
                         distance_to_segment(point, edge.points[index - 1], edge.points[index]));
    }
    if (nearest <= kTolerance && nearest < best) {
      best = nearest;
      result = edge.edge;
    }
  }
  return result;
}

auto ZhiwangView::cursor_at(st::math::Point point) const noexcept -> st::ui::MouseCursor {
  if (!bounds_.contains(point)) return st::ui::MouseCursor::Arrow;
  if (node_at(point).has_value()) return st::ui::MouseCursor::Hand;
  if (edge_at(point).has_value()) return st::ui::MouseCursor::Crosshair;
  return st::ui::MouseCursor::Move;
}

// —— 绘制 ——

auto ZhiwangView::value_color(float value) const -> st::math::Color {
  // 一个标量只有两件事可看：正负与大小。
  // 负 = 冷（蓝紫），正 = 暖（琥珀），接近 0 = 暗。三段的中间过渡比单色阶好读。
  const float magnitude = std::clamp(std::abs(value), 0.0f, 1.0f);
  const st::math::Color neutral{0x2A, 0x33, 0x48, 0xFF};
  const st::math::Color cold{0x5B, 0x8C, 0xFF, 0xFF};
  const st::math::Color warm{0xFF, 0xC2, 0x63, 0xFF};
  const st::math::Color target = value >= 0.0f ? warm : cold;
  return mix(neutral, target, magnitude);
}

void ZhiwangView::draw_background(st::raster::Surface& canvas, const st::ui::RenderContext& context) const {
  (void)context;
  const st::math::Rect area = bounds();
  canvas.fill_rect(area, st::raster::Paint::solid(background_));
  const auto glow = st::raster::Gradient::radial(
      area.center(), std::max(area.width, area.height) * 0.6f,
      {st::raster::GradientStop{0.0f, st::math::Color{0x18, 0x28, 0x48, 0x60}},
       st::raster::GradientStop{1.0f, st::math::Color{0x00, 0x00, 0x00, 0x00}}});
  canvas.fill_rect(area, st::raster::Paint::with_gradient(glow));
  st::math::Path grid_path;
  constexpr int kLines = 12;
  for (int index = 0; index <= kLines; ++index) {
    const float y = area.y + static_cast<float>(index) / kLines * area.height;
    grid_path.move_to(st::math::Point{area.x, y});
    grid_path.line_to(st::math::Point{area.right(), y});
  }
  canvas.stroke_path(grid_path, st::raster::Paint::solid(grid_.with_alpha(0x20)), 1.0f);
  const st::math::Path frame = st::math::make_rounded_border_ring(area, 10.0f, 1.0f);
  canvas.fill_path(frame, st::raster::Paint::solid(border_));
}

void ZhiwangView::draw_edges(st::raster::Surface& canvas, const st::ui::RenderContext& context) const {
  (void)context;
  for (const ScreenEdge& edge : screen_edges_) {
    if (edge.points.size() < 2) continue;
    const bool picked = picked_edge_.has_value() && *picked_edge_ == edge.edge;
    // 粗细 = 弯曲度：几乎直的边是"直通"，弯的边是"在这里做了判断"。
    // 这个映射是本模型最重要的一条读法，所以它要显眼（0.7 ~ 3.4 px）。
    float width = lerp(0.7f, 3.4f, std::clamp(edge.bend * 3.0f, 0.0f, 1.0f));
    if (edge.recurrent) width = std::max(width, 1.8f);
    st::math::Color color = edge.recurrent ? st::math::Color{0xC7, 0x8B, 0xFF, 0xFF}
                                           : st::math::Color{0x9A, 0xD8, 0xFF, 0xFF};
    if (picked) color = st::math::Color{0xFF, 0xD1, 0x66, 0xFF};
    auto alpha = static_cast<std::uint8_t>(
        std::clamp(lerp(40.0f, 210.0f, std::clamp(edge.bend * 3.0f, 0.0f, 1.0f)), 0.0f, 255.0f));
    if (edge.recurrent) alpha = std::max(alpha, static_cast<std::uint8_t>(150));
    if (picked) alpha = 255;
    st::math::Path path;
    path.move_to(edge.points.front());
    for (std::size_t index = 1; index < edge.points.size(); ++index) path.line_to(edge.points[index]);
    canvas.stroke_path(path, st::raster::Paint::solid(color.with_alpha(alpha)),
                       picked ? width + 1.6f : width,
                       {st::raster::LineCap::Round, st::raster::LineJoin::Round});

    // 回边加"行进方向"的小箭头：不加的话读者只能靠颜色猜哪头是源。
    if (edge.recurrent && edge.points.size() >= 6) {
      const st::math::Point tip = edge.points[edge.points.size() / 2];
      const st::math::Point before = edge.points[edge.points.size() / 2 - 2];
      const float dx = tip.x - before.x;
      const float dy = tip.y - before.y;
      const float length = std::sqrt(dx * dx + dy * dy);
      if (length > 1e-3f) {
        const float ux = dx / length;
        const float uy = dy / length;
        const float size = 6.0f;
        st::math::Path arrow;
        arrow.move_to(st::math::Point{tip.x - ux * size - uy * size * 0.6f,
                                      tip.y - uy * size + ux * size * 0.6f});
        arrow.line_to(tip);
        arrow.line_to(st::math::Point{tip.x - ux * size + uy * size * 0.6f,
                                      tip.y - uy * size - ux * size * 0.6f});
        canvas.stroke_path(arrow, st::raster::Paint::solid(color.with_alpha(230)), 1.4f,
                           {st::raster::LineCap::Round, st::raster::LineJoin::Round});
      }
    }
  }
}

void ZhiwangView::draw_flow(st::raster::Surface& canvas, const st::ui::RenderContext& context) const {
  (void)context;
  if (!flowing_ || screen_edges_.empty()) return;
  // 沿边跑的点：表示"信号正在流过这条曲线"。
  const float time = flow_clock_seconds_;
  for (const ScreenEdge& edge : screen_edges_) {
    if (edge.points.size() < 4) continue;
    if (edge.bend < 0.05f && !edge.recurrent) continue;   // 直的边不跑，避免满屏噪点
    const float phase = std::fmod(time * 0.5f + static_cast<float>(edge.edge) * 0.17f, 1.0f);
    const std::size_t index = static_cast<std::size_t>(
        std::clamp(phase * static_cast<float>(edge.points.size() - 2), 0.0f,
                   static_cast<float>(edge.points.size() - 1)));
    canvas.fill_circle(edge.points[index], 2.2f,
                       st::raster::Paint::solid(st::math::Color{0xFF, 0xF2, 0xC8, 0xD0}));
  }
}

void ZhiwangView::draw_nodes(st::raster::Surface& canvas, const st::ui::RenderContext& context) const {
  (void)context;
  for (const ScreenNode& node : screen_nodes_) {
    const st::math::Color base = value_color(node.value);
    const float radius = node.radius;
    if (radius > 4.0f) {
      const auto halo = st::raster::Gradient::radial(
          node.center, radius * 2.2f,
          {st::raster::GradientStop{0.0f, base.with_alpha(0x50)},
           st::raster::GradientStop{1.0f, base.with_alpha(0x00)}});
      canvas.fill_path(st::math::make_circle(node.center, radius * 2.2f),
                       st::raster::Paint::with_gradient(halo));
    }
    const auto ball = st::raster::Gradient::radial(
        st::math::Point{node.center.x - radius * 0.3f, node.center.y - radius * 0.35f}, radius * 1.5f,
        {st::raster::GradientStop{0.0f, mix(base, st::math::Color{255, 255, 255, 255}, 0.5f)},
         st::raster::GradientStop{0.6f, base},
         st::raster::GradientStop{1.0f, mix(base, st::math::Color{0, 0, 0, 255}, 0.4f)}});
    canvas.fill_path(st::math::make_circle(node.center, radius), st::raster::Paint::with_gradient(ball));

    // 出生高亮：新节点先亮一圈，然后淡下去（"它是什么时候出现的"可见）
    if (node.born_glow > 0.01f) {
      const auto ring = st::math::make_circle(node.center, radius * (1.4f + node.born_glow));
      canvas.stroke_path(
          ring,
          st::raster::Paint::solid(st::math::Color{0xFF, 0xFF, 0xFF,
                                                   static_cast<std::uint8_t>(
                                                       std::clamp(node.born_glow * 220.0f, 0.0f, 255.0f))}),
          1.6f);
    }
    // 输入/输出加一圈结构标识（读者要能一眼分出入口）
    if (node.is_input || node.is_output) {
      const auto ring = st::math::make_circle(node.center, radius + 2.5f);
      canvas.stroke_path(ring,
                         st::raster::Paint::solid((node.is_input ? accent_ : st::math::Color{0xFF, 0xC2, 0x63, 0xFF})
                                                      .with_alpha(0xB0)),
                         1.2f);
    }
    if (picked_node_.has_value() && *picked_node_ == node.node) {
      canvas.stroke_path(st::math::make_circle(node.center, radius + 4.0f),
                         st::raster::Paint::solid(st::math::Color{0xFF, 0xD1, 0x66, 0xFF}), 2.0f);
    }
  }
}

void ZhiwangView::draw_labels(st::raster::Surface& canvas, const st::ui::RenderContext& context) const {
  const st::ui::TextPort& port = text_port_of(context);
  if (layout_.empty() || network_ == nullptr) return;
  const float size = std::max(style().font_size * 0.76f, 9.5f);
  for (std::size_t layer = 0; layer < layout_.layers.size(); ++layer) {
    if (layout_.layers[layer].empty()) continue;
    float lowest = -1e9f;
    float sum_x = 0.0f;
    for (const auto& slot : layout_.layers[layer]) {
      st::math::Point point{};
      float depth = 0.0f;
      if (!project(slot.position, point, depth)) continue;
      lowest = std::max(lowest, point.y);
      sum_x += point.x;
    }
    if (lowest < -1e8f) continue;
    const float anchor_x = sum_x / static_cast<float>(layout_.layers[layer].size());
    const bool is_input = layer == 0;
    const bool is_output = layer + 1 == layout_.layers.size();
    // 层标签优先用任务给的名字（四层语料任务是 "字/词/短语/句"）：
    // 那几个字比 `H1` 更能说明“这一层在干什么”。没给才回退到结构名。
    std::string text;
    if (layer < layer_titles_.size() && !layer_titles_[layer].empty()) {
      text = layer_titles_[layer];
    } else {
      text = is_input ? "输入" : (is_output ? "输出" : std::format("H{}", layer));
    }
    const float width = port.measure_width(text, size);
    const st::math::Rect plate{anchor_x - width * 0.5f - 6.0f, lowest + 12.0f, width + 12.0f,
                               size + 8.0f};
    canvas.fill_rect(plate, st::raster::Paint::solid(background_.with_alpha(0xC8)), 4.0f);
    port.draw(canvas, text,
              st::math::Point{plate.x + 6.0f,
                              st::ui::centered_line_top(port, text, size, plate.y, plate.height)},
              size, muted_color_);
  }
}

void ZhiwangView::draw_pick_readout(st::raster::Surface& canvas,
                                const st::ui::RenderContext& context) const {
  const st::ui::TextPort& port = text_port_of(context);
  if (!picked_edge_.has_value() && !picked_node_.has_value()) return;
  const float size = std::max(style().font_size * 0.8f, 10.0f);
  std::string text;
  if (picked_edge_.has_value()) {
    text = std::format("边 #{} · 弯曲度 {:.3f}", *picked_edge_,
                       static_cast<double>(static_cast<std::size_t>(*picked_edge_) < bends_.size()
                                               ? bends_[static_cast<std::size_t>(*picked_edge_)]
                                               : 0.0f));
    if (static_cast<std::size_t>(*picked_edge_) < recurrent_.size() &&
        recurrent_[static_cast<std::size_t>(*picked_edge_)]) {
      text += " · 回边";
    }
  } else if (picked_node_.has_value()) {
    text = std::format("节点 #{} · 值 {:.3f}", *picked_node_,
                       static_cast<double>(static_cast<std::size_t>(*picked_node_) < values_.size()
                                               ? values_[static_cast<std::size_t>(*picked_node_)]
                                               : 0.0f));
  }
  const float width = port.measure_width(text, size);
  const st::math::Rect box{bounds_.x + 14.0f, bounds_.y + 14.0f, width + 16.0f, size + 12.0f};
  canvas.fill_rect(box, st::raster::Paint::solid(st::math::Color{0x10, 0x18, 0x28, 0xE0}), 6.0f);
  canvas.stroke_path(st::math::make_rounded_rect(box, 6.0f),
                     st::raster::Paint::solid(st::math::Color{0xFF, 0xC8, 0x5C, 0x90}), 1.0f);
  port.draw(canvas, text,
            st::math::Point{box.x + 8.0f,
                            st::ui::centered_line_top(port, text, size, box.y, box.height)},
            size, st::math::Color{0xFF, 0xD8, 0x8A, 0xFF});
}

void ZhiwangView::draw_curve_panel(st::raster::Surface& canvas,
                               const st::ui::RenderContext& context) const {
  const st::ui::TextPort& port = text_port_of(context);
  if (!picked_edge_.has_value()) return;
  const std::size_t index = static_cast<std::size_t>(*picked_edge_);
  if (index >= edge_curves_.size()) return;

  // ## 这条边的曲线本身
  //
  // 这是本模型最该被看见的东西：一条边不是"一个权重"，而是一个把输入区间
  // 映射到输出的**形状**。所以选中它就把形状画出来，连同"恒等对角线"作对照
  // （虚线）——一眼能看出它相比直通弯了多少、在哪一段压平。
  const Curve& curve = edge_curves_[index];
  const float panel_width = std::min(bounds_.width * 0.30f, 260.0f);
  const float panel_height = panel_width * 0.72f;
  const st::math::Rect panel{bounds_.right() - panel_width - 16.0f,
                             bounds_.bottom() - panel_height - 16.0f, panel_width, panel_height};
  if (panel.width < 80.0f) return;
  canvas.fill_rect(panel, st::raster::Paint::solid(st::math::Color{0x0C, 0x13, 0x22, 0xE8}), 8.0f);
  canvas.stroke_path(st::math::make_rounded_rect(panel, 8.0f),
                     st::raster::Paint::solid(st::math::Color{0xFF, 0xC8, 0x5C, 0x60}), 1.0f);

  const st::math::Rect plot{panel.x + 10.0f, panel.y + 8.0f, panel.width - 20.0f,
                            panel.height - 26.0f};
  // 值域按曲线自身的极值定（每条边的量程不同，固定量程会让小曲线看起来是直线）
  float low = 1e9f;
  float high = -1e9f;
  for (const float knot : curve.knots()) {
    low = std::min(low, knot);
    high = std::max(high, knot);
  }
  low = std::min({low, curve.low(), 0.0f});
  high = std::max({high, curve.high(), 0.0f});
  const auto to_panel = [&](float x, float y) {
    const float tx = (x - curve.low()) / std::max(curve.high() - curve.low(), 1e-6f);
    const float ty = (y - low) / std::max(high - low, 1e-6f);
    return st::math::Point{plot.x + tx * plot.width, plot.bottom() - ty * plot.height};
  };
  // 恒等对角线（对照）
  {
    st::math::Path diagonal;
    diagonal.move_to(to_panel(curve.low(), curve.low()));
    diagonal.line_to(to_panel(curve.high(), curve.high()));
    canvas.stroke_path(diagonal, st::raster::Paint::solid(muted_color_.with_alpha(0x50)), 1.0f);
  }
  // 曲线本体（采样成折线——与"边被画成折线"同一取向）
  {
    st::math::Path path;
    constexpr int kSamples = 64;
    for (int step = 0; step <= kSamples; ++step) {
      const float t = static_cast<float>(step) / kSamples;
      const float x = curve.low() + (curve.high() - curve.low()) * t;
      const st::math::Point point = to_panel(x, curve.eval(x));
      if (step == 0) {
        path.move_to(point);
      } else {
        path.line_to(point);
      }
    }
    canvas.stroke_path(path, st::raster::Paint::solid(st::math::Color{0xFF, 0xD1, 0x66, 0xFF}), 1.8f,
                       {st::raster::LineCap::Round, st::raster::LineJoin::Round});
  }
  // 轴标签
  const float size = std::max(style().font_size * 0.72f, 9.0f);
  const std::string caption = std::format("边 {} → {} · f(x)", edge_ends_[index].first,
                                          edge_ends_[index].second);
  port.draw(canvas, caption,
            st::math::Point{panel.x + 10.0f,
                            st::ui::centered_line_top(port, caption, size, panel.y + 2.0f, size)},
            size, muted_color_);
}

void ZhiwangView::paint_content(const st::ui::RenderContext& context, st::raster::Surface& canvas) const {
  const st::math::Rect area = bounds();
  if (area.is_empty()) return;
  if (screen_dirty_) rebuild_screen_cache();

  canvas.push_clip_rect(area);
  draw_background(canvas, context);
  draw_edges(canvas, context);
  draw_flow(canvas, context);
  draw_nodes(canvas, context);
  draw_labels(canvas, context);
  draw_pick_readout(canvas, context);
  draw_curve_panel(canvas, context);
  canvas.pop_clip();

  // 只有真的在动才续帧（暂停后 CPU 归零——这条在上一版实测踩过）
  if (flowing_ && !context.reduced_motion) {
    flow_clock_seconds_ += 0.016f;
    if (flow_clock_seconds_ > 1000.0f) flow_clock_seconds_ = 0.0f;
    request_animation();
  }
}

// —— 交互 ——

auto ZhiwangView::on_event(const st::ui::RenderContext& context, st::ui::Event& event) -> bool {
  (void)context;
  switch (event.kind) {
    case st::ui::EventKind::MouseDown: {
      if (event.button == 2) {
        panning_ = true;
        last_pointer_ = event.position;
        return true;
      }
      if (event.button != 1) return false;
      set_focused(true);
      if (const auto node = node_at(event.position); node.has_value()) {
        picked_node_ = node;
        picked_edge_.reset();
        mark_dirty();
        if (on_selection_changed) on_selection_changed();
        return true;
      }
      if (const auto edge = edge_at(event.position); edge.has_value()) {
        picked_edge_ = edge;
        picked_node_.reset();
        mark_dirty();
        if (on_selection_changed) on_selection_changed();
        return true;
      }
      picked_edge_.reset();
      picked_node_.reset();
      if (on_selection_changed) on_selection_changed();
      orbiting_ = true;
      last_pointer_ = event.position;
      return true;
    }
    case st::ui::EventKind::MouseMove: {
      const float dx = event.position.x - last_pointer_.x;
      const float dy = event.position.y - last_pointer_.y;
      if (orbiting_) {
        orbit(-dx * 0.008f, -dy * 0.006f);
        last_pointer_ = event.position;
        return true;
      }
      if (panning_) {
        const float scale = camera_.distance * 0.0016f;
        const float cos_yaw = std::cos(camera_.yaw);
        const float sin_yaw = std::sin(camera_.yaw);
        camera_.target.x -= (dx * cos_yaw) * scale;
        camera_.target.z += (dx * sin_yaw) * scale;
        camera_.target.y += dy * scale;
        last_pointer_ = event.position;
        screen_dirty_ = true;
        mark_dirty();
        return true;
      }
      return false;
    }
    case st::ui::EventKind::MouseUp: {
      const bool active = orbiting_ || panning_;
      orbiting_ = false;
      panning_ = false;
      return active;
    }
    case st::ui::EventKind::Wheel: {
      if (event.wheel_delta == 0.0f) return false;
      zoom_by(event.wheel_delta > 0.0f ? 1.12f : 1.0f / 1.12f);
      return true;
    }
    case st::ui::EventKind::DoubleClick: {
      reset_view();
      return true;
    }
    case st::ui::EventKind::KeyDown: {
      if (event.key == "r" || event.key == "R") {
        reset_view();
        return true;
      }
      if (event.key == "Escape") {
        clear_pick();
        return true;
      }
      return false;
    }
    default: return false;
  }
}

// —— 属性面 ——

auto ZhiwangView::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "nodes") return std::format("{}", network_ != nullptr ? network_->node_count() : 0);
  if (name == "edges") return std::format("{}", network_ != nullptr ? network_->edge_count() : 0);
  if (name == "recurrent") {
    return std::format("{}", network_ != nullptr ? network_->recurrent_edges() : 0);
  }
  if (name == "layers") return std::format("{}", static_cast<int>(layout_.layers.size()));
  if (name == "yaw") return std::format("{:.4f}", static_cast<double>(camera_.yaw));
  if (name == "pitch") return std::format("{:.4f}", static_cast<double>(camera_.pitch));
  if (name == "distance") return std::format("{:.4f}", static_cast<double>(camera_.distance));
  if (name == "flowing") return flowing_ ? "1" : "0";
  if (name == "picked_edge") {
    return picked_edge_.has_value() ? std::format("{}", *picked_edge_) : std::string{"none"};
  }
  if (name == "picked_node") {
    return picked_node_.has_value() ? std::format("{}", *picked_node_) : std::string{"none"};
  }
  if (name == "painted_nodes") return std::format("{}", static_cast<int>(screen_nodes_.size()));
  if (name == "painted_edges") return std::format("{}", static_cast<int>(screen_edges_.size()));
  if (name == "camera_eye") {
    const auto eye = camera_.eye();
    return std::format("{:.3f},{:.3f},{:.3f}", static_cast<double>(eye.x),
                       static_cast<double>(eye.y), static_cast<double>(eye.z));
  }
  if (name == "curve_bend") {
    // 选中边的弯曲度（读数与自动化断言都用它）
    if (!picked_edge_.has_value()) return std::string{"none"};
    const std::size_t index = static_cast<std::size_t>(*picked_edge_);
    return index < bends_.size() ? std::format("{:.4f}", static_cast<double>(bends_[index]))
                                 : std::string{"none"};
  }
  return Element::get_property(name);
}

auto ZhiwangView::set_property(std::string_view name, std::string_view value) -> bool {
  const auto parse_float = [](std::string_view text, float& out) {
    try {
      std::size_t used = 0;
      const float parsed = std::stof(std::string(text), &used);
      if (used != text.size()) return false;
      out = parsed;
      return true;
    } catch (...) {
      return false;
    }
  };
  if (name == "yaw") {
    float parsed = 0.0f;
    if (!parse_float(value, parsed)) return false;
    camera_.yaw = parsed;
    screen_dirty_ = true;
    mark_dirty();
    return true;
  }
  if (name == "pitch") {
    float parsed = 0.0f;
    if (!parse_float(value, parsed)) return false;
    camera_.pitch = std::clamp(parsed, -kPitchLimit, kPitchLimit);
    screen_dirty_ = true;
    mark_dirty();
    return true;
  }
  if (name == "distance") {
    float parsed = 0.0f;
    if (!parse_float(value, parsed)) return false;
    camera_.distance = std::clamp(parsed, kMinDistance, kMaxDistance);
    screen_dirty_ = true;
    mark_dirty();
    return true;
  }
  if (name == "flowing") {
    set_flowing(value == "1" || value == "true");
    return true;
  }
  if (name == "fit") {
    frame_all();
    return true;
  }
  if (name == "reset") {
    reset_view();
    return true;
  }
  if (name == "clear_pick") {
    clear_pick();
    return true;
  }
  return Element::set_property(name, value);
}

auto ZhiwangView::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"yaw", "pitch", "distance", "flowing", "fit", "reset",
                                  "clear_pick"});
}

auto ZhiwangView::readonly_property_names() const -> std::vector<std::string_view> {
  return Element::with_universal_readonly({"nodes", "edges", "recurrent", "layers", "picked_edge",
                                           "picked_node", "painted_nodes", "painted_edges",
                                           "camera_eye", "curve_bend"});
}

}  // namespace zhiwang
