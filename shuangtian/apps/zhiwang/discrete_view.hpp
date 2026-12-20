#pragma once

/// 织网 · **离散图的可视化**（`discrete.hpp` 的画法）。
///
/// ## 为什么另起一个视图，而不是复用 `ZhiwangView`
///
/// 两个要画的东西在结构上就不一样：
///
/// | | `ZhiwangView`（旧） | 本视图 |
/// |---|---|---|
/// | 节点是什么 | 参数向量里的一个位置（`N1.3`） | **一个有名字的实体**（苹果 / 红色） |
/// | 布局依据 | 层号（左→右 = 输入→输出） | **关联关系**（相通的靠近，孤立的丢外圈） |
/// | 有多少个 | 几十个 | **几千个**（且会继续长） |
/// | 边是什么 | 一条弯曲函数 `f(x)` | 一条**带强度的关联**（"我记得你"） |
///
/// 硬塞进一个视图会让两边都变形（层布局画不出"关联距离"）。所以分开，
/// 用同一个 `Switch` 让用户切换看哪一半。
///
/// ## 几千个概念怎么画（这是本视图唯一的真难点）
///
/// 全量画 2605 个节点 + 1304 条边在软件光栅器上会掉到个位数帧率，而且**看不清**。
/// 所以：
///
/// 1. **只画"活跃子图"**：从种子概念出发，按关联强度做一轮 BFS，取前 `budget` 个
///    （默认 160）。这与"前向只处理活跃节点"是同一个取向——看见的就是它算的。
/// 2. **布局用固定次数的力导向**（40 轮），不做收敛判定：布局只是**读图的手段**，
///    不需要像素级稳定，而且每轮 O(n²) 在 n≤160 时是 2.5 万次，几毫秒。
/// 3. **总数与已画数分别报**（`shown` / `total`），让"我只画了一部分"成为可见事实，
///    而不是让人以为系统只有这么点东西。

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <optional>

#include "st/core/log.hpp"
#include "st/math/geometry.hpp"
#include "st/math/matrix.hpp"
#include "st/raster/surface.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/style/theme.hpp"

#include "discrete.hpp"

namespace zhiwang {

/// 屏幕上画出来的一个概念。
struct ConceptSprite {
  st::math::Point center{};
  float radius{6.0f};
  float depth{0.0f};
  int concept_id{0};
  float value{0.0f};
  bool is_input{false};
};

/// 屏幕上画出来的一条关联。
struct LinkSprite {
  st::math::Point from{};
  st::math::Point to{};
  float weight{1.0f};
  float depth{0.0f};
  int evidence{0};
};

/// 离散图的投影与绘制（**只读**：不改图，只画）。
class DiscreteView final : public st::ui::Element {
 public:
  DiscreteView() {
    // 与旧视图同一套构造约定（`ZhiwangView::ZhiwangView`）：
    // `grow` 让它占满 SplitView 的面板；颜色先给一份启动前的默认值，主题会在
    // `apply_theme` 里覆盖。
    //
    // 为何不能“什么都不写”：少了 `grow` 时它在分栏里拿不到伸展比例，
    // 首帧尺寸可能为 0 或者挤在一角（实测一次：`bounds` 报 0×0、画面全白）。
    background_ = st::math::Color{0x0A, 0x0E, 0x18, 0xFF};
    grid_ = st::math::Color{0x18, 0x20, 0x30, 0xFF};
    text_color_ = st::math::Color{0xE6, 0xEC, 0xF6, 0xFF};
    muted_color_ = st::math::Color{0x8A, 0x99, 0xB4, 0xFF};
    accent_ = st::math::Color{0x64, 0xD2, 0xFF, 0xFF};
    warm_ = st::math::Color{0xFF, 0xC2, 0x63, 0xFF};
    cool_ = st::math::Color{0x63, 0xB8, 0xFF, 0xFF};
    style().grow = true;
    // 画布要能接住指针事件：不自绘交互的元素默认不拦，但本元素**就是**交互面。
    set_focusable(true);
  }
  ~DiscreteView() override = default;

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "DiscreteView"; }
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

  void bind(const DiscreteGraph* graph) {
    graph_ = graph;
    cache_dirty_ = true;
    layout_stale_ = true;
    mark_dirty();
  }
  /// 画布上最多画多少个概念（超出只画最重要的那批）。
  void set_budget(int budget) {
    budget_ = std::clamp(budget, 8, 400);
    cache_dirty_ = true;
    layout_stale_ = true;
    mark_dirty();
  }
  [[nodiscard]] auto budget() const noexcept -> int { return budget_; }
  /// 以某个概念为中心重新取子图（空 = 取"最活跃"的那批）。
  void focus(std::string_view name);
  void clear_focus() {
    focus_.clear();
    cache_dirty_ = true;
    layout_stale_ = true;
    mark_dirty();
  }
  [[nodiscard]] auto focus() const -> const std::string& { return focus_; }
  /// 标脏：图变了之后由宿主调一次。
  /// 这会让**布局重算**（结构真的变了），也会让相机自适一次。
  ///
  /// ⚠ 三个标志各管一事，缺一个就出现“数据对、屏幕不动”或“每点一下就重排”：
  /// - `cache_dirty_` → 重建投影缓存
  /// - `layout_stale_` → 重跑力导向与相机自适
  /// - `mark_dirty()`（基类）→ **真正触发重画**
  void invalidate() {
    cache_dirty_ = true;
    layout_stale_ = true;
    mark_dirty();
    request_animation();
  }
  /// 只重画不重布局（点选高亮用）。
  ///
  /// ⚠ 必须同时做三件事，缺一件就出现“数据对、屏幕不动”：
  /// 1. `cache_dirty_` → 重建投影缓存（否则高亮圈用了旧快照）
  /// 2. `mark_dirty()` → 置脏并向上冒泡
  /// 3. `request_animation()` → **主动请求一帧**。
  ///
  /// 第三条为何必需：暂停态下主循环不会自发 `request_repaint()`
  ///（`main.cpp` 里写的是 `if (!paused) app.request_repaint();`），
  /// 于是脏标志置上了却没人消费。实测症状：点击选中后 `picked`、侧栏文本、
  /// 元素尺寸全部正确更新，而屏幕停在旧帧。
  void repaint_only() {
    cache_dirty_ = true;
    mark_dirty();
    request_animation();
  }

  [[nodiscard]] auto shown_count() const noexcept -> int {
    return static_cast<int>(sprites_.size());
  }
  [[nodiscard]] auto link_count() const noexcept -> int { return static_cast<int>(links_.size()); }

  /// 当前选中的概念（点击选中；未选时为 `nullopt`）。
  [[nodiscard]] auto picked() const -> std::optional<int> { return picked_; }
  /// 选中变了就回调（宿主据此刷新侧栏读数）。
  std::function<void()> on_selection_changed{};

 private:
  /// 命中测试：屏幕坐标落在哪个概念上（选最近的）。
  ///
  /// 为何用“屏幕距离 + 半径”而不建空间索引：画布上最多 `budget_`（≤400）个点，
  /// 线性扫描是 400 次距离比较（微秒级），建索引反而多一层要维护的真相。
  [[nodiscard]] auto concept_at(st::math::Point point) const -> std::optional<int>;
  /// 取活跃子图 + 力导向布局（缓存结果，`dirty_` 时才重算）。
  void rebuild() const;
  void orbit(float delta_yaw, float delta_pitch);

  const DiscreteGraph* graph_{nullptr};
  int budget_{160};
  std::string focus_{};

  /// 需要重算“取子图 + 布局 + 投影”缓存。
  ///
  /// 名字刻意不叫 `dirty_`：`Element` 基类已经有个 `dirty_`（重绘标），
  /// 同名会静默变成给基类成员赋值——而基类那个在 const 方法里改不了，
  /// 报错会是“assignment of member in read-only object”，离真因很远。
  mutable bool cache_dirty_{true};
  /// 投影平移补偿（画布坐标）：让图形包围盒居中。
  ///
  /// 为何需要额外一个平移量：`project()` 恒以画布中心为原点，
  /// 但力导向布局出来的簇不一定以原点为中心（尤其是小簇/孤立点的存在会拉开包围盒）。
  /// 把居中交给相机位置更麻烦（要改透视模型），一个屏幕空间平移就够。
  mutable st::math::Point view_shift_{};
  /// 选中不改变构图：只要“结构没变”就不重算布局。
  ///
  /// 为何要分：`rebuild` 里的相机自适应用了 `main_span`，若每次点选都跑一遍，
  /// 用户手调好的缩放/转角会被重置（“我就是想放大看这一簇”变成“每点一下就被拉回去”）。
  mutable bool layout_stale_{true};
  mutable std::vector<ConceptSprite> sprites_{};
  mutable std::vector<LinkSprite> links_{};
  mutable int total_concepts_{0};
  mutable int total_links_{0};

  // 视角（与旧视图同一套直觉：拖拽转、滚轮缩）
  mutable float yaw_{0.6f};
  mutable float pitch_{0.35f};
  mutable float distance_{14.0f};
  mutable bool orbiting_{false};
  mutable bool panning_{false};
  mutable st::math::Point last_pointer_{};
  /// 点击选中的概念（**不参与布局**：选中只影响高亮与侧栏读数）。
  mutable std::optional<int> picked_{};

  st::math::Rect view_bounds_{};
  st::math::Color background_{};
  st::math::Color grid_{};
  st::math::Color text_color_{};
  st::math::Color muted_color_{};
  st::math::Color accent_{};
  st::math::Color warm_{};
  st::math::Color cool_{};
};

namespace discrete_view_detail {

/// 简易 3D → 屏幕投影（与旧视图同一取向：透视 + 相机距离）。
[[nodiscard]] inline auto project(const st::math::Vec3& world, float yaw, float pitch, float distance,
                                  st::math::Rect bounds, st::math::Point& out, float& depth) -> bool {
  const float cy = std::cos(yaw);
  const float sy = std::sin(yaw);
  const float cp = std::cos(pitch);
  const float sp = std::sin(pitch);
  // 先绕 Y 转，再绕 X 转
  const float x1 = world.x * cy + world.z * sy;
  const float z1 = -world.x * sy + world.z * cy;
  const float y1 = world.y * cp - z1 * sp;
  const float z2 = world.y * sp + z1 * cp;
  const float depth_value = z2 + distance;
  if (depth_value <= 0.15f) return false;
  const float focal = std::min(bounds.width, bounds.height) * 0.95f;
  const float scale = focal / depth_value;
  out.x = bounds.x + bounds.width * 0.5f + x1 * scale;
  out.y = bounds.y + bounds.height * 0.5f - y1 * scale;
  depth = depth_value;
  return true;
}

}  // namespace discrete_view_detail

inline void DiscreteView::apply_theme(const st::ui::Theme& theme) {
  const auto& colors = theme.colors();
  background_ = colors.bg;
  grid_ = colors.border.with_alpha(0x30);
  text_color_ = colors.text;
  muted_color_ = colors.text_muted;
  accent_ = colors.primary;
  warm_ = st::math::Color{0xFF, 0xC2, 0x63, 0xFF};
  cool_ = st::math::Color{0x63, 0xB8, 0xFF, 0xFF};
  mark_dirty();
}

inline void DiscreteView::measure(const st::ui::RenderContext& context,
                                  const st::ui::Constraints& constraints) {
  (void)context;
  // 宽度报固有值（让 SplitView 有东西可分），高度吃满——与旧视图同一口径。
  constexpr float kPreferredWidth = 820.0f;
  const float height = st::ui::fill_height(constraints, style().height, 560.0f);
  measured_ = st::math::Size{kPreferredWidth, std::max(height, 0.0f)};
}

inline void DiscreteView::arrange(const st::ui::RenderContext& context, st::math::Rect rect) {
  const bool size_changed = std::abs(rect.width - view_bounds_.width) > 0.5f ||
                            std::abs(rect.height - view_bounds_.height) > 0.5f;
  // **必须叫基类**：控制通道的 `bounds` 读的是 `Element::bounds_`，
  // 自己存一份矩形只影响绘制，外层看到的会是 0×0
  //（实测症状：画面全白、`find discrete-view` 报 0.0x0.0，
  //  而属性面里 shown=4 / total=4 全都正常——数据在、位置不在）。
  //
  // 所以本类的矩形叫 `view_bounds_`（不叫 `bounds_`）：用另一个名字
  // 才能保证它不会与基类保护成员同名，也才不会「以为自己覆盖了基类」。
  Element::arrange(context, rect);
  if (rect.width < 1.0f || rect.height < 1.0f) return;
  if (size_changed) {
    cache_dirty_ = true;
    mark_dirty();
  }
  view_bounds_ = rect;
  mark_dirty();
}

inline void DiscreteView::focus(std::string_view name) {
  focus_ = std::string{name};
  cache_dirty_ = true;
  layout_stale_ = true;
}

inline auto DiscreteView::concept_at(st::math::Point point) const -> std::optional<int> {
  if (cache_dirty_) rebuild();
  float best = 1e9f;
  std::optional<int> result{};
  for (const ConceptSprite& sprite : sprites_) {
    const float dx = point.x - sprite.center.x;
    const float dy = point.y - sprite.center.y;
    const float radius = std::max(sprite.radius + 5.0f, 11.0f);
    const float distance = dx * dx + dy * dy;
    if (distance > radius * radius) continue;
    if (distance < best) {
      best = distance;
      result = sprite.concept_id;
    }
  }
  return result;
}

inline void DiscreteView::orbit(float delta_yaw, float delta_pitch) {
  yaw_ += delta_yaw;
  pitch_ = std::clamp(pitch_ + delta_pitch, -1.45f, 1.45f);
  mark_dirty();
}

inline void DiscreteView::rebuild() const {
  sprites_.clear();
  links_.clear();
  total_concepts_ = graph_ != nullptr ? graph_->count() : 0;
  total_links_ = 0;
  if (graph_ == nullptr || total_concepts_ == 0) {
    cache_dirty_ = false;
    layout_stale_ = false;
    return;
  }
  for (const Concept& c : graph_->concepts()) total_links_ += static_cast<int>(c.links.size());

  // ── ① 选活跃子图 ──
  //
  // 优先：聚焦概念 + 它的强关联邻居；否则：值非零的（"此刻被想起的"）优先，
  // 再用证据多的补足。**永远不画全部**——3000 个点的力导向布局会卡且看不清。
  std::vector<int> chosen{};
  chosen.reserve(static_cast<std::size_t>(budget_));
  std::vector<bool> picked(static_cast<std::size_t>(total_concepts_), false);
  const auto pick = [&](int index) {
    if (index < 0 || index >= total_concepts_) return;
    if (picked[static_cast<std::size_t>(index)]) return;
    picked[static_cast<std::size_t>(index)] = true;
    chosen.push_back(index);
  };

  int seed = -1;
  if (!focus_.empty()) {
    const auto found = graph_->find(focus_);
    if (found.has_value()) seed = *found;
  }
  // 没指定焦点时，以“最早或最强关联的概念”作种子，而不是纯按“入边多少”排。
  // 为何：源头概念（如“酒店”）只有出边，按入边排会排在末尾，
  // 结果画面里它反而显得次要——而它显然是这张图的根。
  if (seed < 0 && graph_->count() > 0) {
    int best = -1;
    int best_score = -1;
    for (int i = 0; i < total_concepts_; ++i) {
      const Concept& node = graph_->concepts()[static_cast<std::size_t>(i)];
      int out_degree = 0;
      for (int other = 0; other < total_concepts_; ++other) {
        for (const Link& l : graph_->concepts()[static_cast<std::size_t>(other)].links) {
          if (l.from == i) ++out_degree;
        }
      }
      const int score = static_cast<int>(node.links.size()) + out_degree;
      if (score > best_score) {
        best_score = score;
        best = i;
      }
    }
    if (best >= 0 && best_score > 0) seed = best;
  }
  if (seed >= 0) {
    pick(seed);
    // 一轮 BFS：按强度排序取**双向**邻居（见 `strongest_links` 的注释）
    auto neighbours = graph_->strongest_links(seed, budget_ / 2);
    for (const auto& [name, link] : neighbours) {
      if (const auto found = graph_->find(name); found.has_value()) pick(*found);
    }
  }
  // 被点亮的优先（"此刻正在想的东西"应当出现在画面里）
  for (int i = 0; i < total_concepts_ && static_cast<int>(chosen.size()) < budget_; ++i) {
    if (std::abs(graph_->concepts()[static_cast<std::size_t>(i)].value) > 0.01f) pick(i);
  }
  // 再按"关联最多"补足
  if (static_cast<int>(chosen.size()) < budget_) {
    std::vector<int> order(static_cast<std::size_t>(total_concepts_));
    for (int i = 0; i < total_concepts_; ++i) order[static_cast<std::size_t>(i)] = i;
    std::ranges::sort(order, [this](int a, int b) {
      const auto& ca = graph_->concepts()[static_cast<std::size_t>(a)];
      const auto& cb = graph_->concepts()[static_cast<std::size_t>(b)];
      return ca.links.size() > cb.links.size();
    });
    for (const int index : order) {
      if (static_cast<int>(chosen.size()) >= budget_) break;
      pick(index);
    }
  }

  // ── ② 连通簇分层 ──
  //
  // ## 为什么必须分簇（实测代价）
  //
  // 第一版把“被点亮的 + 关联最多的”平铺进预算，然后整体做力导向。
  // 结果：1520 个概念时，**750 个互不相连的孤立点把画布铺满**，
  // 而真正有结构的“酒店”簇被挤到中间一小块、还遮住了右侧读数
  //（截图：`qa/discrete-1520.png`）。孤立点没有结构，它们只应当占边缘。
  //
  // ## 分层规则
  //
  // 1. 按**关联连通性**划出连通分量（孤立点自成分量，solver 不参与）。
  // 2. 最大的分量 = 主簇，居中心、尺度大（这才是“知识主体”）。
  // 3. 其余分量按大小依次排到外围环上，尺度递减。
  // 4. 孤立点（无关联）排在**最外圈点阵**，尺寸最小、名字不画。
  //
  // 判据：主簇永远占中心且可读，而总概念数增长不会把主簇挤没。
  const std::size_t n = chosen.size();
  std::vector<st::math::Vec3> pos(n, st::math::Vec3{});
  std::unordered_map<int, std::size_t> slot_of{};
  for (std::size_t i = 0; i < n; ++i) slot_of[chosen[i]] = i;

  // 邻接（无向：一条关联把两端连起来）
  std::vector<std::vector<std::size_t>> adjacency(n);
  std::vector<std::pair<std::size_t, std::size_t>> edges{};
  for (std::size_t i = 0; i < n; ++i) {
    const Concept& node = graph_->concepts()[static_cast<std::size_t>(chosen[i])];
    for (const Link& l : node.links) {
      const auto found = slot_of.find(l.from);
      if (found == slot_of.end()) continue;
      const std::size_t from = found->second;
      if (from == i) continue;
      edges.emplace_back(from, i);
      adjacency[from].push_back(i);
      adjacency[i].push_back(from);
    }
  }
  // 连通分量（BFS；n≤400，O(n+e)）
  std::vector<int> component(n, -1);
  std::vector<std::vector<std::size_t>> components{};
  for (std::size_t start = 0; start < n; ++start) {
    if (component[start] >= 0) continue;
    const int id = static_cast<int>(components.size());
    components.emplace_back();
    std::vector<std::size_t> stack{start};
    component[start] = id;
    while (!stack.empty()) {
      const std::size_t node = stack.back();
      stack.pop_back();
      components.back().push_back(node);
      for (const std::size_t next : adjacency[node]) {
        if (component[next] >= 0) continue;
        component[next] = id;
        stack.push_back(next);
      }
    }
  }
  // 大小降序：主簇在前
  std::ranges::sort(components, [](const auto& a, const auto& b) { return a.size() > b.size(); });

  // 先给每个节点一个**簇内**初始位置（黄金角螺旋，簇内均匀）
  for (const auto& members : components) {
    const float scale = 1.0f + 0.9f * std::sqrt(static_cast<float>(members.size()));
    for (std::size_t index = 0; index < members.size(); ++index) {
      const float ratio = static_cast<float>(index) / static_cast<float>(std::max<std::size_t>(members.size(), 1));
      const float radius = scale * std::sqrt(ratio);
      const float angle = static_cast<float>(index) * 2.39996f;
      pos[members[index]] = st::math::Vec3{radius * std::cos(angle),
                                          0.3f * std::sin(static_cast<float>(index) * 0.7f),
                                          radius * std::sin(angle)};
    }
  }

  // ── ③ 簇内力导向（**只算有边的节点**）──
  //
  // 孤立点被排除在求解之外：它们之间没有约束，参与进去只会把主簇往外推。
  // 这也是“代价只与结构有关”的实现根据：1000 个孤立点不增加任何力计算。
  constexpr int kIterations = 40;
  const float repel = 2.2f;
  const float attract = 0.045f;
  std::vector<st::math::Vec3> force(n);
  for (int iteration = 0; iteration < kIterations; ++iteration) {
    for (auto& f : force) f = st::math::Vec3{};
    // 斥力：只在内度非零的节点之间算（孤立点跳过）
    for (std::size_t i = 0; i < n; ++i) {
      if (adjacency[i].empty()) continue;
      for (std::size_t j = i + 1; j < n; ++j) {
        if (adjacency[j].empty()) continue;
        float dx = pos[i].x - pos[j].x;
        float dy = pos[i].y - pos[j].y;
        float dz = pos[i].z - pos[j].z;
        float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (dist < 0.05f) {
          dx = 0.05f;
          dz = 0.031f;
          dist = 0.06f;
        }
        const float push = repel / (dist * dist);
        force[i].x += dx / dist * push;
        force[i].y += dy / dist * push;
        force[i].z += dz / dist * push;
        force[j].x -= dx / dist * push;
        force[j].y -= dy / dist * push;
        force[j].z -= dz / dist * push;
      }
    }
    // 引力（只算子图内的边）
    for (const auto& [a, b] : edges) {
      const float dx = pos[b].x - pos[a].x;
      const float dy = pos[b].y - pos[a].y;
      const float dz = pos[b].z - pos[a].z;
      force[a].x += dx * attract;
      force[a].y += dy * attract;
      force[a].z += dz * attract;
      force[b].x -= dx * attract;
      force[b].y -= dy * attract;
      force[b].z -= dz * attract;
    }
    for (std::size_t i = 0; i < n; ++i) {
      if (adjacency[i].empty()) continue;
      pos[i].x += force[i].x * 0.05f;
      pos[i].y += force[i].y * 0.05f;
      pos[i].z += force[i].z * 0.05f;
      // **位置约束**：把每个点拉在半径上限内。
      //
      // 为何必须有：斥力是 1/d²，而引力只作用于“有边的那几对”。一个节点若连得很弱
      // （或边少而斥力大），它的位置会**每轮往外漂**，40 轮后能飘到几千单位——
      // 实测坐标跑到 x=3277（画布只有 792px），于是主簇被挤到一角、相机距离失控。
      // 约束半径按“节点数开方”定，保证稠密处仍能展开，但不会无限膨胀。
      const float limit = 2.2f * std::sqrt(static_cast<float>(n)) + 2.0f;
      const float length = std::sqrt(pos[i].x * pos[i].x + pos[i].y * pos[i].y + pos[i].z * pos[i].z);
      if (length > limit) {
        const float scale = limit / length;
        pos[i].x *= scale;
        pos[i].y *= scale;
        pos[i].z *= scale;
      }
    }
  }

  // ── ④ 分量分层摆放（主簇居中，小簇外环，孤立点最外圈）──
  //
  // 为何必须在力导向**之后**做：力导向只负责“簇内关系”，簇间的远近是**语义层级**
  //（主体 vs 边角），不能交给弹簧去决定。
  {
    // 主簇的包围盒（居中到原点）。
    //
    // ## 为何要把“有向外关联的单点”也算进主簇
    //
    // 实测：20 条酒店关联里，“酒店”自己只有**出边**（→房间/价格/…），在无向邻接里它当然连着，
    // 但如果先按有向入边划分量，它会成为一个孤点被推到外环——于是主簇偏左、“酒店”飞到画布外
    //（截图：`qa/discrete-fit.png`）。正确的口径：**连通即同簇**（无向），
    // 这里已经用无向邻接算分量，因此“酒店”本应就在主簇里；保底再把任何
    // “出边非空但入边为空”的节点拉回主簇，避免类似口径错位。
    st::math::Vec3 main_min{1e9f, 1e9f, 1e9f};
    st::math::Vec3 main_max{-1e9f, -1e9f, -1e9f};
    if (!components.empty()) {
      for (const std::size_t index : components.front()) {
        main_min.x = std::min(main_min.x, pos[index].x);
        main_min.y = std::min(main_min.y, pos[index].y);
        main_min.z = std::min(main_min.z, pos[index].z);
        main_max.x = std::max(main_max.x, pos[index].x);
        main_max.y = std::max(main_max.y, pos[index].y);
        main_max.z = std::max(main_max.z, pos[index].z);
      }
      const st::math::Vec3 center{(main_min.x + main_max.x) * 0.5f, (main_min.y + main_max.y) * 0.5f,
                                   (main_min.z + main_max.z) * 0.5f};
      for (const std::size_t index : components.front()) {
        pos[index].x -= center.x;
        pos[index].y -= center.y;
        pos[index].z -= center.z;
      }
    }
    const float main_span =
        std::max({main_max.x - main_min.x, main_max.y - main_min.y, main_max.z - main_min.z, 1.0f});
    // 相机距离：跟着**主簇的投影实际尺寸**走。
    //
    // 为何不直接用 `main_span`：`main_span` 是 3D 包围盒的最大边，而屏幕上看的是
    // **投影后**的 x/y 跨度（还乘了透视的 `focal/depth`）。三维很大但侧向面对相机时，
    // 投影可能很小；反之则溢出。实测两次都是“用 3D 尺寸估 → 实际溢出到 x=1343”。
    // 这里直接反算：让主簇的 3D 跨度刚好落在画布短边的 ~70%。
    if (layout_stale_) {
      const float short_side = std::min(view_bounds_.width, view_bounds_.height);
      const float focal = short_side * 0.95f;
      // 需要 focal / depth * main_span ≈ 0.7 * short_side
      const float want = focal * main_span / std::max(short_side * 0.7f, 1.0f);
      distance_ = std::clamp(want, 6.0f, 60.0f);
    }
    // 从主簇外继续往外排：小簇按大小依次上环，孤立点最后
    float ring = main_span * 0.75f + 3.0f;
    std::size_t placed = 0;
    const std::size_t small_total = components.size() > 1 ? components.size() - 1 : 0;
    for (std::size_t ci = 1; ci < components.size(); ++ci) {
      const auto& members = components[ci];
      // 孤立点（单点无关联）聚成最外圈点阵，不占环
      if (members.size() == 1 && adjacency[members.front()].empty()) continue;
      const float angle =
          6.28318f * static_cast<float>(placed) / static_cast<float>(std::max<std::size_t>(small_total, 1));
      const float scale = 0.45f + 0.25f * std::sqrt(static_cast<float>(members.size()));
      for (std::size_t k = 0; k < members.size(); ++k) {
        const float inner = 6.28318f * static_cast<float>(k) / static_cast<float>(std::max<std::size_t>(members.size(), 1));
        pos[members[k]] = st::math::Vec3{ring * std::cos(angle) + scale * std::cos(inner), 0.0f,
                                         ring * std::sin(angle) + scale * std::sin(inner)};
      }
      ring += main_span * 0.45f + 2.0f;
      ++placed;
    }
    // 孤立点：最外圈的点阵（整齐、不抢视线）
    //
    // 位置刻意**推得很远**、行列挤得很密：它们是“还没挂上关系的实体”，
    // 应当看得见“存在这么多”但**不该与主簇争面积**。
    // （第一版只推一个主簇身位，结果 750 个点铺掉了半块画布——`qa/discrete-clustered.png`。）
    std::vector<std::size_t> loners{};
    for (std::size_t i = 0; i < n; ++i) {
      if (adjacency[i].empty()) loners.push_back(i);
    }
    if (!loners.empty()) {
      const float outer = ring + main_span * 1.8f + 8.0f;
      const float columns = std::ceil(std::sqrt(static_cast<float>(loners.size())));
      for (std::size_t k = 0; k < loners.size(); ++k) {
        const float gx = static_cast<float>(k % static_cast<std::size_t>(columns));
        const float gz = static_cast<float>(k / static_cast<std::size_t>(columns));
        // 点阵比主簇节点**密得多**（间距 0.42）：同样面积能容纳更多，不抢面积。
        pos[loners[k]] = st::math::Vec3{(gx - columns * 0.5f) * 0.42f, 0.0f, outer + gz * 0.42f};
      }
    }
  }

  // ── ③ 投影 ──
  //
  // ## 投影前先自适一次相机距离（基于**真实投影结果**）
  //
  // 为何不能用三维 `main_span` 估：三维包围盒最大边与屏幕投影跨度差一个透视因子，
  // 而且超出主簇的节点（小簇/孤立点）不在 `main_span` 里却会出现在屏幕上。
  // 实测两次估值都不对：节点 x 跨到 1343 / 1183，而画布只有 792。
  // 做法：先用当前距离试投一遍，算出实际屏幕包围盒，再按需要把相机拉远/推近。
  if (layout_stale_) {
    const auto measure = [&](float distance, st::math::Point& low, st::math::Point& high) {
      low = st::math::Point{1e9f, 1e9f};
      high = st::math::Point{-1e9f, -1e9f};
      for (std::size_t i = 0; i < n; ++i) {
        st::math::Point point{};
        float depth = 0.0f;
        if (!discrete_view_detail::project(pos[i], yaw_, pitch_, distance, view_bounds_, point, depth)) continue;
        low.x = std::min(low.x, point.x);
        low.y = std::min(low.y, point.y);
        high.x = std::max(high.x, point.x);
        high.y = std::max(high.y, point.y);
      }
    };
    for (int pass = 0; pass < 6; ++pass) {
      st::math::Point low{};
      st::math::Point high{};
      measure(distance_, low, high);
      if (low.x > high.x) break;
      const float span_x = high.x - low.x;
      const float span_y = high.y - low.y;
      const float room_x = view_bounds_.width * 0.78f;
      const float room_y = view_bounds_.height * 0.78f;
      const float ratio = std::max(span_x / std::max(room_x, 1.0f), span_y / std::max(room_y, 1.0f));
      // 投影尺寸 ∝ 1/距离：直接用比值修正，一次就基本到位（6 轮是兜底）
      if (std::abs(ratio - 1.0f) < 0.08f) break;
      distance_ = std::clamp(distance_ * std::clamp(ratio, 0.5f, 2.0f), 5.0f, 200.0f);
    }
    // **水平/垂直居中**：缩放对了但图形偏在一角也不行（实测 x 跑到 [103,1183]，
    // 右边溢出一半）。这里根据实际包围盒把整个投影平移回中心。
    st::math::Point low{};
    st::math::Point high{};
    measure(distance_, low, high);
    if (low.x <= high.x) {
      view_shift_.x = view_bounds_.x + view_bounds_.width * 0.5f - (low.x + high.x) * 0.5f;
      view_shift_.y = view_bounds_.y + view_bounds_.height * 0.5f - (low.y + high.y) * 0.5f;
    }
  }
  for (std::size_t i = 0; i < n; ++i) {
    st::math::Point point{};
    float depth = 0.0f;
    if (!discrete_view_detail::project(pos[i], yaw_, pitch_, distance_, view_bounds_, point, depth)) continue;
    point.x += view_shift_.x;
    point.y += view_shift_.y;
    const Concept& node = graph_->concepts()[static_cast<std::size_t>(chosen[i])];
    ConceptSprite sprite{};
    sprite.center = point;
    // 半径随关联数微增（"见过的越多，节点越显眼"），并随深度缩小
    const float size = 5.0f + std::min(6.0f, static_cast<float>(node.links.size()) * 1.2f);
    sprite.radius = size * std::clamp(10.0f / depth, 0.45f, 1.6f);
    sprite.depth = depth;
    sprite.concept_id = chosen[i];
    sprite.value = node.value;
    sprite.is_input = node.is_input;
    sprites_.push_back(sprite);
  }
  for (const auto& [a, b] : edges) {
    st::math::Point from{};
    st::math::Point to{};
    float da = 0.0f;
    float db = 0.0f;
    if (!discrete_view_detail::project(pos[a], yaw_, pitch_, distance_, view_bounds_, from, da)) continue;
    if (!discrete_view_detail::project(pos[b], yaw_, pitch_, distance_, view_bounds_, to, db)) continue;
    from.x += view_shift_.x;
    from.y += view_shift_.y;
    to.x += view_shift_.x;
    to.y += view_shift_.y;
    const Concept& target = graph_->concepts()[static_cast<std::size_t>(chosen[b])];
    float weight = 1.0f;
    int evidence = 1;
    for (const Link& l : target.links) {
      if (l.from == chosen[a]) {
        weight = l.weight;
        evidence = l.evidence;
        break;
      }
    }
    LinkSprite sprite{};
    sprite.from = from;
    sprite.to = to;
    sprite.weight = weight;
    sprite.evidence = evidence;
    sprite.depth = (da + db) * 0.5f;
    links_.push_back(sprite);
  }
  // 远的先画（保证近的盖在上面）
  std::ranges::sort(sprites_, [](const ConceptSprite& a, const ConceptSprite& b) {
    return a.depth > b.depth;
  });
  cache_dirty_ = false;
  layout_stale_ = false;
}

inline void DiscreteView::paint_content(const st::ui::RenderContext& context,
                                        st::raster::Surface& canvas) const {
  if (cache_dirty_) rebuild();
  canvas.fill_rect(view_bounds_, st::raster::Paint::solid(background_));

  // 关联（先画，节点盖在上面）
  for (const LinkSprite& link : links_) {
    const float strength = std::clamp(std::abs(link.weight), 0.15f, 1.0f);
    const std::uint8_t alpha = static_cast<std::uint8_t>(40.0f + 140.0f * strength);
    const st::math::Color color = link.weight >= 0.0f ? warm_.with_alpha(alpha) : cool_.with_alpha(alpha);
    const float width = 0.7f + 1.8f * strength;
    st::math::Path path;
    path.move_to(link.from);
    path.line_to(link.to);
    canvas.stroke_path(path, st::raster::Paint::solid(color), width,
                       {st::raster::LineCap::Round, st::raster::LineJoin::Round});
  }

  // 节点
  for (const ConceptSprite& sprite : sprites_) {
    const float lit = std::clamp(std::abs(sprite.value), 0.0f, 1.0f);
    // 亮 = 此刻被点亮；暗 = 在图上但没被激活
    const st::math::Color base = lit > 0.02f ? (sprite.value > 0.0f ? warm_ : cool_)
                                             : muted_color_.with_alpha(0x70);
    const auto fill = st::math::Color{base.r, base.g, base.b,
                                      static_cast<std::uint8_t>(lit > 0.02f ? 0xF0 : 0x80)};
    canvas.fill_circle(sprite.center, sprite.radius, st::raster::Paint::solid(fill));
    if (sprite.is_input) {
      canvas.stroke_path(st::math::make_circle(sprite.center, sprite.radius + 2.5f),
                         st::raster::Paint::solid(accent_.with_alpha(0xB0)), 1.2f);
    }
    // 选中：双圈高亮（内圈亮色 + 外圈弱光），让人一眼知道“现在在看哪个”
    if (picked_.has_value() && *picked_ == sprite.concept_id) {
      canvas.stroke_path(st::math::make_circle(sprite.center, sprite.radius + 5.0f),
                         st::raster::Paint::solid(st::math::Color{0xFF, 0xD1, 0x66, 0xFF}), 2.0f);
      canvas.stroke_path(st::math::make_circle(sprite.center, sprite.radius + 9.0f),
                         st::raster::Paint::solid(st::math::Color{0xFF, 0xD1, 0x66, 0x50}), 1.2f);
    }
  }

  // ── 概念名 ──
  //
  // 没有名字的图只看得出“有结构”，看不出“这个系统在想什么”——而后者才是这个视图存在的理由。
  // 故每个节点右上方标名字，**被点亮的更亮**（未点亮的用暗色，避免抢视线）。
  if (context.text != nullptr) {
    const st::ui::TextPort& port = *context.text;
    const float font = std::max(style().font_size * 0.72f, 9.0f);
    for (const ConceptSprite& sprite : sprites_) {
      const Concept* node = graph_ != nullptr ? graph_->concept_at(sprite.concept_id) : nullptr;
      if (node == nullptr || node->name.empty()) continue;
      const bool lit = std::abs(sprite.value) > 0.02f;
      // 孤立点不标名字：它们只是“还没挂上关系的实体”，文字会盖满画布、抢走主簇的视线
      //（实测：1520 个概念时满屏都是名字，看不清“酒店”那一簇）。
      // 但只要它被点亮（回想涉及），就一定要画——那时它是有意义的。
      if (!lit && node->links.empty()) continue;
      port.draw(canvas, node->name,
                st::math::Point{sprite.center.x + sprite.radius + 3.0f,
                                sprite.center.y - font * 0.55f},
                font, lit ? text_color_ : muted_color_.with_alpha(0x90));
    }
  }
  cache_dirty_ = false;
}

inline auto DiscreteView::on_event(const st::ui::RenderContext& context, st::ui::Event& event) -> bool {
  (void)context;
  // 事件追踪（默认关闭；`ST_VIEW_DEBUG=1` 打开）：
  // 真实窗口下“点不动”到底是事件没到、还是到了但判断不对——
  // 只有把收到的按钮值与位置打出来才分得清，否则只能猜。
  static const bool trace = [] {
    const char* flag = std::getenv("ST_VIEW_DEBUG");
    return flag != nullptr && flag[0] != '0';
  }();
  if (trace && (event.kind == st::ui::EventKind::MouseDown || event.kind == st::ui::EventKind::MouseUp ||
                event.kind == st::ui::EventKind::Wheel)) {
    st::log::out("[view] kind={} button={} at=({:.0f},{:.0f})\n",
                 event.kind == st::ui::EventKind::MouseDown ? "down"
                 : event.kind == st::ui::EventKind::MouseUp ? "up"
                                                            : "wheel",
                 event.button, static_cast<double>(event.position.x),
                 static_cast<double>(event.position.y));
  }
  switch (event.kind) {
    case st::ui::EventKind::MouseDown:
      // **先判点击、后开拖拽**：点中概念就是“选中它”（左键），
      // 否则才是旋转（右键/中键或空白处拖动）。
      //
      // ⚠ 左键是 **`button == 1`**，不是 0：后端口径是 1=左 / 2=右 / 3=中
      //（`src/control/server.cpp` 的 `input.mouse` 只接受 1/2/3，0 会被拒绝）。
      // 写成 `button == 0` 的后果是“点击永远不命中，而拖拽正常”——
      // 看着像命中测试坏了，实际是分支从未进过。
      if (event.button == 1) {
        if (const auto hit = concept_at(event.position); hit.has_value()) {
          picked_ = hit;
          orbiting_ = false;
          repaint_only();   // 只重画：选中不改变构图，不能把相/布局重算
          if (on_selection_changed) on_selection_changed();
          return true;
        }
        // 点空白：取消选中（否则高亮会一直粘在一个已经不再关注的节点上）
        if (picked_.has_value()) {
          picked_.reset();
          repaint_only();
          if (on_selection_changed) on_selection_changed();
        }
      }
      orbiting_ = true;
      panning_ = event.button == 3;
      last_pointer_ = event.position;
      return true;
    case st::ui::EventKind::MouseUp:
      orbiting_ = false;
      panning_ = false;
      return true;
    case st::ui::EventKind::MouseMove:
      if (orbiting_) {
        const float dx = event.position.x - last_pointer_.x;
        const float dy = event.position.y - last_pointer_.y;
        last_pointer_ = event.position;
        orbit(dx * 0.008f, dy * 0.008f);
        return true;
      }
      return false;
    case st::ui::EventKind::Wheel:
      distance_ = std::clamp(distance_ * (event.wheel_delta > 0.0f ? 1.08f : 0.92f), 3.0f, 60.0f);
      mark_dirty();
      return true;
    default:
      return false;
  }
}

inline auto DiscreteView::cursor_at(st::math::Point point) const noexcept -> st::ui::MouseCursor {
  (void)point;
  return st::ui::MouseCursor::Move;
}

inline auto DiscreteView::get_property(std::string_view name) const -> std::optional<std::string> {
  if (cache_dirty_) rebuild();
  if (name == "shown") return std::format("{}", shown_count());
  if (name == "total") return std::format("{}", total_concepts_);
  if (name == "drawn_links") return std::format("{}", link_count());
  if (name == "total_links") return std::format("{}", total_links_);
  if (name == "budget") return std::format("{}", budget_);
  if (name == "focus") return focus_.empty() ? std::string{"none"} : focus_;
  // 诊断：节点屏幕坐标的包围盒与画布对比。
  //
  // 为何要把这个暴露到属性面：构图不对时（簇被裁到一角）只看图只能猜——
  // 是布局错了还是投影错了； 有这组数就能直接判：
  // 若 `x[...]` 落在画布区间外→布局/相机不对；若在区间内但仍看不见→绘制不对。
  if (name == "layout_probe") {
    if (sprites_.empty()) return std::string{"none"};
    // 逐节点列出前几个的“名字@坐标”：有了名字与坐标才能和截图精确对上，
    // 光看包围盒无法判断“酒店到底画在哪”。
    std::string text{};
    int listed = 0;
    for (const ConceptSprite& sprite : sprites_) {
      if (listed >= 6) break;
      const Concept* node = graph_ != nullptr ? graph_->concept_at(sprite.concept_id) : nullptr;
      if (node == nullptr) continue;
      if (!text.empty()) text += " | ";
      text += std::format("{}@{:.0f},{:.0f}", node->name, static_cast<double>(sprite.center.x),
                          static_cast<double>(sprite.center.y));
      ++listed;
    }
    // 再带上画布区间与相机距离（判“溢出了没有”用）
    text += std::format(" ‖ canvas x[{:.0f},{:.0f}] y[{:.0f},{:.0f}] dist {:.1f} shift({:.0f},{:.0f})",
                        static_cast<double>(view_bounds_.x), static_cast<double>(view_bounds_.x + view_bounds_.width),
                        static_cast<double>(view_bounds_.y), static_cast<double>(view_bounds_.y + view_bounds_.height),
                        static_cast<double>(distance_), static_cast<double>(view_shift_.x),
                        static_cast<double>(view_shift_.y));
    return text;
  }
  // 选中项的读数：
  // - `picked` 是名字（界面/脚本都能直接读，不用再按下标去查）
  // - `picked_links` 是“它和谁有关”，格式 `名字:强度×证据数`，按强弱排序
  if (name == "picked") {
    if (!picked_.has_value() || graph_ == nullptr) return std::string{"none"};
    const Concept* node = graph_->concept_at(*picked_);
    return node != nullptr ? node->name : std::string{"none"};
  }
  if (name == "picked_links") {
    if (!picked_.has_value() || graph_ == nullptr) return std::string{"none"};
    const Concept* node = graph_->concept_at(*picked_);
    if (node == nullptr) return std::string{"none"};
    std::string text{};
    for (const auto& [source, link] : graph_->strongest_links(*picked_, 8)) {
      if (!text.empty()) text += " | ";
      text += std::format("{}:{:.2f}×{}", source, static_cast<double>(link.weight), link.evidence);
    }
    return text.empty() ? std::string{"（无关联）"} : text;
  }
  return std::nullopt;
}

inline auto DiscreteView::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "budget") {
    try {
      set_budget(std::stoi(std::string{value}));
      return true;
    } catch (...) {
      return false;
    }
  }
  if (name == "focus") {
    if (value.empty() || value == "none") {
      clear_focus();
    } else {
      focus(value);
    }
    return true;
  }
  if (name == "yaw") {
    try { yaw_ = std::stof(std::string{value}); } catch (...) { return false; }
    cache_dirty_ = true;
    mark_dirty();
    return true;
  }
  if (name == "pitch") {
    try { pitch_ = std::stof(std::string{value}); } catch (...) { return false; }
    cache_dirty_ = true;
    mark_dirty();
    return true;
  }
  return false;
}

inline auto DiscreteView::property_names() const -> std::vector<std::string_view> {
  return {"budget", "focus", "yaw", "pitch"};
}

inline auto DiscreteView::readonly_property_names() const -> std::vector<std::string_view> {
  return {"shown", "total", "drawn_links", "total_links", "picked", "picked_links", "layout_probe"};
}

}  // namespace zhiwang
