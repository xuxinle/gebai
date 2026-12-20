#pragma once

/// 网络视图：把**弯曲标量图**画成可读的三维结构。
///
/// ## 这一版要表达的三件事（前馈图表达不了）
///
/// 1. **边是曲线，不是权重**：每条边的粗细由它「弯曲了多少」决定，选中后右侧
///    显示它的实际采样值。一条几乎直的边是「直通」，弯的边是「在这里做了判断」。
/// 2. **环是可见的**：回边不会穿过中间的层，而是沿**外侧车道**绕回去（与分层图
///    的回边同一手法）。环的存在本身就是这个网络能记事的证据。
/// 3. **节点是标量**：节点显示它此刻的一个数值（不是一片高亮），值的正负用
///    色相两端表达，大小用亮度——因为"一个数"只有这两件事可看。
///
/// ## 为什么仍然自绘投影
///
/// 要的中间量（某条边的曲线弯曲度、某个节点的当前标量、点中了哪条边）都不在
/// `ThreeView` 的对外面里。自己算一遍投影比"从图像反推"可靠得多，也让命中测试
/// 与绘制天然同源。

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "curved.hpp"
#include "st/math/matrix.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/style/theme.hpp"

namespace zhiwang {

/// 相机（球坐标 + 焦距）。
struct OrbitCamera {
  float yaw{0.62f};
  float pitch{0.40f};
  float distance{15.0f};
  st::math::Vec3 target{};
  float fov_y{0.74f};

  [[nodiscard]] auto eye() const -> st::math::Vec3;
  [[nodiscard]] auto view_matrix() const -> st::math::Mat4;
};

/// 布局：「第几层第几个节点」→ 世界坐标。
///
/// 与矩阵版同一取向：层沿 X 排开（左→右 = 输入→输出），节点摊在 YZ 圆环上。
/// 本版新增：**回边绕行车道**的横向偏移，由视图在绘制时按边计算（不进布局）。
struct GraphLayout {
  struct Slot {
    st::math::Vec3 position{};
    int node{0};
    int layer{0};
  };
  std::vector<std::vector<Slot>> layers{};
  std::vector<float> layer_x{};
  st::math::Vec3 center{};
  st::math::Vec3 bounds_min{};
  st::math::Vec3 bounds_max{};
  float radius{1.0f};

  [[nodiscard]] auto empty() const noexcept -> bool { return layers.empty(); }
  [[nodiscard]] auto node_count() const noexcept -> std::size_t {
    std::size_t total = 0;
    for (const auto& layer : layers) total += layer.size();
    return total;
  }
};

/// 按网络的层结构算布局（节点身份由 `node id` 决定，与它落在哪层无关）。
[[nodiscard]] inline auto build_graph_layout(const GraphNet& network, float layer_spacing = 3.6f,
                                            float ring_spacing = 0.95f) -> GraphLayout {
  GraphLayout layout{};
  const int layers = network.layer_count();
  if (layers <= 0) return layout;
  layout.layers.resize(static_cast<std::size_t>(layers));
  layout.layer_x.resize(static_cast<std::size_t>(layers));
  const float span = static_cast<float>(layers - 1) * layer_spacing;
  for (int layer = 0; layer < layers; ++layer) {
    layout.layer_x[static_cast<std::size_t>(layer)] =
        -0.5f * span + static_cast<float>(layer) * layer_spacing;
  }
  // 先统计每层有多少节点（决定圆环怎么摊）
  std::vector<std::vector<int>> by_layer(static_cast<std::size_t>(layers));
  for (int index = 0; index < network.node_count(); ++index) {
    const int layer = std::clamp(network.nodes()[static_cast<std::size_t>(index)].layer, 0,
                                 layers - 1);
    by_layer[static_cast<std::size_t>(layer)].push_back(index);
  }
  st::math::Vec3 minimum{1e9f, 1e9f, 1e9f};
  st::math::Vec3 maximum{-1e9f, -1e9f, -1e9f};
  for (int layer = 0; layer < layers; ++layer) {
    const auto& members = by_layer[static_cast<std::size_t>(layer)];
    const float x = layout.layer_x[static_cast<std::size_t>(layer)];
    if (members.size() == 1) {
      GraphLayout::Slot slot{};
      slot.position = st::math::Vec3{x, 0.0f, 0.0f};
      slot.node = members.front();
      slot.layer = layer;
      layout.layers[static_cast<std::size_t>(layer)].push_back(slot);
      continue;
    }
    // 单圈摊开：节点数不多（每层通常 ≤ 8），一圈够用，比多圈更好读。
    const float radius = std::max(0.55f, ring_spacing * static_cast<float>(members.size()) / 4.6f);
    for (std::size_t index = 0; index < members.size(); ++index) {
      const float angle =
          6.28318f * static_cast<float>(index) / static_cast<float>(std::max(members.size(), std::size_t{1}));
      GraphLayout::Slot slot{};
      slot.position = st::math::Vec3{x, radius * std::sin(angle), radius * std::cos(angle)};
      slot.node = members[index];
      slot.layer = layer;
      layout.layers[static_cast<std::size_t>(layer)].push_back(slot);
    }
  }
  for (const auto& layer : layout.layers) {
    for (const auto& slot : layer) {
      minimum.x = std::min(minimum.x, slot.position.x);
      minimum.y = std::min(minimum.y, slot.position.y);
      minimum.z = std::min(minimum.z, slot.position.z);
      maximum.x = std::max(maximum.x, slot.position.x);
      maximum.y = std::max(maximum.y, slot.position.y);
      maximum.z = std::max(maximum.z, slot.position.z);
    }
  }
  if (minimum.x > maximum.x) {
    minimum = st::math::Vec3{-1.0f, -1.0f, -1.0f};
    maximum = st::math::Vec3{1.0f, 1.0f, 1.0f};
  }
  layout.bounds_min = minimum;
  layout.bounds_max = maximum;
  layout.center = st::math::Vec3{(minimum.x + maximum.x) * 0.5f, (minimum.y + maximum.y) * 0.5f,
                                 (minimum.z + maximum.z) * 0.5f};
  const float half_x = (maximum.x - minimum.x) * 0.5f + 0.9f;
  const float half_y = (maximum.y - minimum.y) * 0.5f + 0.8f;
  const float half_z = (maximum.z - minimum.z) * 0.5f + 0.8f;
  layout.radius = std::sqrt(half_x * half_x + half_y * half_y + half_z * half_z);
  return layout;
}

/// 屏幕上的节点（投影结果 + 上色所需的量）。
struct ScreenNode {
  st::math::Point center{};
  float radius{6.0f};
  float depth{0.0f};
  int node{0};
  float value{0.0f};
  float born_glow{0.0f};
  bool is_input{false};
  bool is_output{false};
};

/// 屏幕上的边（含曲线采样点，供绘制与命中共用）。
struct ScreenEdge {
  std::vector<st::math::Point> points{};
  float depth{0.0f};
  float bend{0.0f};
  bool recurrent{false};
  int edge{0};
  int from{0};
  int to{0};
};

/// 自绘的弯曲标量图视图。
class ZhiwangView final : public st::ui::Element {
 public:
  ZhiwangView();
  ~ZhiwangView() override = default;

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "ZhiwangView"; }
  [[nodiscard]] auto role() const noexcept -> st::ui::Role override { return st::ui::Role::Panel; }

  void apply_theme(const st::ui::Theme& theme) override;
  void measure(const st::ui::RenderContext& context, const st::ui::Constraints& constraints) override;
  void arrange(const st::ui::RenderContext& context, st::math::Rect rect) override;
  void paint_content(const st::ui::RenderContext& context, st::raster::Surface& canvas) const override;
  auto on_event(const st::ui::RenderContext& context, st::ui::Event& event) -> bool override;
  [[nodiscard]] auto cursor_at(st::math::Point point) const noexcept -> st::ui::MouseCursor override;
  [[nodiscard]] auto get_property(std::string_view name) const -> std::optional<std::string> override;
  auto set_property(std::string_view name, std::string_view value) -> bool override;
  [[nodiscard]] auto property_names() const -> std::vector<std::string_view> override;
  [[nodiscard]] auto readonly_property_names() const -> std::vector<std::string_view> override;

  // —— 宿主接口 ——
  void bind(const GraphNet* network);
  /// 各层标签（按层序）。传空则回退到 `输入` / `H<n>` / `输出`。
  ///
  /// 为何单独一个接口而不从 `network` 推：层标签是**任务的语义**（四层语料任务的
  /// "字/词/短语/句"），网络结构本身不知道自己在处理什么。
  void set_layer_titles(std::vector<std::string> titles) {
    layer_titles_ = std::move(titles);
    mark_dirty();
  }
  /// 拓扑变了之后重算布局（节点数/层数变了才需要）。
  void rebuild_layout();
  /// 把网络当前状态快照进视图并标脏。返回是否发生了变化。
  auto refresh() -> bool;

  /// 数据流是否在跑（由宿主按训练状态设置）。暂停后不续帧，CPU 归零。
  void set_flowing(bool flowing);
  [[nodiscard]] auto flowing() const noexcept -> bool { return flowing_; }

  void orbit(float delta_yaw, float delta_pitch);
  void zoom_by(float factor);
  void reset_view();
  void frame_all();
  [[nodiscard]] auto camera() const -> const OrbitCamera& { return camera_; }

  [[nodiscard]] auto picked_edge() const -> std::optional<int> { return picked_edge_; }
  [[nodiscard]] auto picked_node() const -> std::optional<int> { return picked_node_; }
  void clear_pick();

  /// 选中变了就回调（宿主据此刷新右侧读数）。
  std::function<void()> on_selection_changed{};

  [[nodiscard]] auto painted_node_count() const noexcept -> std::size_t { return screen_nodes_.size(); }
  [[nodiscard]] auto painted_edge_count() const noexcept -> std::size_t { return screen_edges_.size(); }

 private:
  [[nodiscard]] auto project(const st::math::Vec3& world, st::math::Point& out, float& depth) const -> bool;
  void rebuild_screen_cache() const;
  [[nodiscard]] auto node_at(st::math::Point point) const -> std::optional<int>;
  [[nodiscard]] auto edge_at(st::math::Point point) const -> std::optional<int>;

  void draw_background(st::raster::Surface& canvas, const st::ui::RenderContext& context) const;
  void draw_edges(st::raster::Surface& canvas, const st::ui::RenderContext& context) const;
  void draw_flow(st::raster::Surface& canvas, const st::ui::RenderContext& context) const;
  void draw_nodes(st::raster::Surface& canvas, const st::ui::RenderContext& context) const;
  void draw_labels(st::raster::Surface& canvas, const st::ui::RenderContext& context) const;
  void draw_pick_readout(st::raster::Surface& canvas, const st::ui::RenderContext& context) const;
  void draw_curve_panel(st::raster::Surface& canvas, const st::ui::RenderContext& context) const;

  [[nodiscard]] auto value_color(float value) const -> st::math::Color;

  const GraphNet* network_{nullptr};
  /// 各层标签（空 = 回退到 `输入` / `H<n>` / `输出`）。见 `Task::layer_titles`。
  std::vector<std::string> layer_titles_{};
  OrbitCamera camera_{};
  GraphLayout layout_{};

  // 快照（刷新时写入；绘制/命中只读）
  std::vector<float> values_{};
  std::vector<float> bends_{};
  std::vector<bool> recurrent_{};
  std::vector<std::pair<int, int>> edge_ends_{};
  std::vector<Curve> edge_curves_{};
  std::vector<float> birth_glow_{};

  mutable std::vector<ScreenNode> screen_nodes_{};
  mutable std::vector<ScreenEdge> screen_edges_{};
  mutable bool screen_dirty_{true};

  std::optional<int> picked_edge_{};
  std::optional<int> picked_node_{};

  bool flowing_{false};
  bool orbiting_{false};
  bool panning_{false};
  st::math::Point last_pointer_{};
  bool frame_pending_{true};
  mutable float flow_clock_seconds_{0.0f};

  st::math::Color background_{};
  st::math::Color border_{};
  st::math::Color grid_{};
  st::math::Color text_color_{};
  st::math::Color muted_color_{};
  st::math::Color accent_{};
};

}  // namespace zhiwang
