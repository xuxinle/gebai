#pragma once

/// 结构可塑性：网络的**拓扑**会变，而不只是权重在动。
///
/// ## 为什么这里要写「函数保持」四个字
///
/// 传统的生长式训练很容易变成这样：想加一个神经元就随机初始化，然后继续训——
/// 结果是**每次生长都把已学到的函数打乱一次**。那种网络"看起来在长大"，
/// 但它的能力是重新学回来的，生长本身没有贡献。
///
/// 所以本文件的三种结构操作都满足 **function-preserving**：
/// 生长前后，网络在**任何输入**上的输出完全相同。然后靠后续的梯度下降让这个
/// 新容量**慢慢用上**。判据是严格的（`grow_test` 用 1e-6 容差逐样本比对），
/// 不是"差不多"。
///
/// ## 三种操作，三种不同的功能保持手法
///
/// | 操作 | 怎么做才能不改变函数 |
/// |---|---|
/// | **加一个隐藏节点**（宽化） | 入边取小随机值、出边**置零**；偏置取原层偏置均值。出边为零 ⇒ 新节点对下一层的贡献恒为 0（且它的激活不会穿过零权重） |
/// | **复制一个节点**（等价于分裂） | 入边与偏置**逐位复制**（于是激活完全相同），出边**减半**（于是两者贡献之和仍等于原来的一份） |
/// | **加一层**（加深） | 新层为**恒等映射**：权重取单位阵、偏置零、激活必须是**线性**（用 ReLU/Tanh 会立刻改变函数） |
///
/// 剪枝是另一种方向：把某个隐藏节点的**出边置零**、偏置置零，它就成了死节点
/// （对输出零贡献），可以安全移除——函数同样保持。
///
/// ## 为什么"复制节点"比"小随机初始化"更强
///
/// 小随机初始化只保证"不破坏函数"，而复制节点额外保证**新节点立刻是有用的**
/// （它承担同一个特征，随后在梯度下分化成两个——这正是 Net2Net 的洞察）。
/// 两种都提供，是因为它们观感不同：随机初始化能看出"新东西被点亮"，
/// 复制在网络已收敛时更有效（梯度信号来自已有的分工）。
///
/// ## 与可视化的关系
///
/// 每个节点带 `age`（出生时的步数）与 `birth_hit`（出生瞬间的高亮衰减）。
/// 节点 id 不变时位置不变——因为布局按 `(layer, index)` 定位，而生长是**追加**
/// 到层尾，所以已有节点不会跳动（这条对观感是硬要求：跳动的图说不清谁是谁）。

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <format>
#include <string>
#include <utility>
#include <vector>

#include "network.hpp"
#include "tensor.hpp"

namespace zhiwang {

/// 一次结构变更的记录（画生长事件时间线与状态栏用）。
///
/// 三种操作对**函数**的影响不同，这里必须分清（否则文档会骗人）：
///
/// | 操作 | 函数 |
/// |---|---|
/// | 加节点（随机入边）/ 加节点（复制）/ 加深层 | **严格不变**（数值上逐位相同） |
/// | 剪边 | 只能剪**已近似为零**的边：变的是那些本来就被当 0 用的项，
///   所以是“在测量阈值内不变”，不是数学恒等 |
///
/// 把剪枝当“和生长一样严格保持”写进注释，是一个会传下去的误解：
/// 剪掉一个非零权重的节点必然改变输出，这是可证明的。
struct MutationEvent {
  enum class Kind : std::uint8_t {
    GrowNode,      ///< 加一个隐藏节点
    DuplicateNode, ///< 复制一个隐藏节点
    GrowLayer,     ///< 加深一层（恒等映射）
    PruneEdge,     ///< 剪掉一条边
    PruneNode,     ///< 移除一个死节点
  };

  Kind kind{Kind::GrowNode};
  std::uint64_t step{0};
  int layer{0};
  int node{0};
  /// 人读的一句话（状态栏/事件线直接显示）。
  std::string note{};

  [[nodiscard]] auto kind_name() const -> std::string_view {
    switch (kind) {
      case Kind::GrowNode: return "生长";
      case Kind::DuplicateNode: return "复制";
      case Kind::GrowLayer: return "加深";
      case Kind::PruneEdge: return "剪边";
      case Kind::PruneNode: return "剪点";
    }
    return "?";
  }
};

/// 一个隐藏节点的可塑状态（与 `Layer` 的列一一对应）。
struct NodeMeta {
  std::uint64_t age{0};      ///< 出生时的步数（可视化用它算"新老"）
  std::uint64_t born_step{0};
  bool born_by_duplication{false};
  /// 出生高亮：从 1 衰减到 0（可视化里新节点先亮后静）。
  float birth_glow{0.0f};
};

/// 结构策略的开关与阈值。
struct PlasticityConfig {
  /// 宽化上限（每层隐藏节点数上限）。到了就只剪不生长。
  int max_layer_width{14};
  /// 总层数上限（含输入与输出层）。
  int max_layers{6};
  /// 停滞判据：连续多少步损失没有刷新最优值，就认为"现有容量不够"。
  int stall_steps{120};
  /// 每次触发时加几个节点（>1 时逐个加，每次都能保持函数）。
  int nodes_per_growth{1};
  /// 生长方式：true = 优先复制已有节点（收敛后更有效），false = 随机小初始化。
  bool prefer_duplication{true};
  /// 剪枝阈值：隐藏节点所有出边的绝对值都小于它，就认为这个节点是死的。
  float prune_threshold{1.5e-3f};
  /// 是否允许剪枝（默认开：只有剪得掉，图才是"会长也会瘦"的）。
  bool enable_pruning{true};
};

/// 生长控制器：看训练状态，决定要不要动结构，并执行结构操作。
///
/// 它**不持有网络**（`attach` 拿指针），因为它做的事就是"改别人的结构"——
/// 网络是唯一事实源。这样可视化/训练/生长三方看的是同一份拓扑。
class Plasticity {
 public:
  Plasticity() = default;

  void attach(Network* network, Dataset* dataset);
  void configure(PlasticityConfig config) { config_ = config; }
  [[nodiscard]] auto config() const -> const PlasticityConfig& { return config_; }
  [[nodiscard]] auto enabled() const noexcept -> bool { return enabled_; }
  void set_enabled(bool enabled) { enabled_ = enabled; }

  /// 每步训练后调用：喂当前损失与步数，内部判断是否需要动结构。
  ///
  /// 返回**是否发生了结构变更**——宿主据此重排布局（布局只依赖各层宽度）。
  auto observe(std::uint64_t step, float loss) -> bool;

  /// 内部记录（事件线、可视化读）。
  [[nodiscard]] auto events() const -> const std::deque<MutationEvent>& { return events_; }
  [[nodiscard]] auto growth_count() const noexcept -> int { return growth_count_; }
  [[nodiscard]] auto prune_count() const noexcept -> int { return prune_count_; }
  /// 各隐藏层的节点元数据（可视化读；与 `Layer` 的列一一对应）。
  [[nodiscard]] auto node_meta() const -> const std::vector<std::vector<NodeMeta>>& {
    return node_meta_;
  }
  /// 最近一次最优损失（停滞判据用）。
  [[nodiscard]] auto best_loss() const noexcept -> float { return best_loss_; }

  /// 出生高亮衰减（宿主每帧推进；元素只读值）。
  void tick_glow(float delta_seconds);

  // —— 三种结构操作（都可单独调用，供测试与命令行使用）——

  /// 在 `layer` 的**末尾追加**一个新节点（保持函数）。
  ///
  /// `copy_from >= 0` 时是"复制该列"（等价分裂）；否则小随机初始化 + 出边置零。
  /// 返回新节点的列下标；`layer` 越界或层宽到上限时返回 -1。
  auto grow_node(int layer, int copy_from, Rng& rng, std::uint64_t step) -> int;

  /// 在 `at_layer` 位置插入一层恒等映射（保持函数）。返回是否成功。
  auto grow_layer(int at_layer, std::uint64_t step) -> bool;

  /// 把 `layer` 的 `column` 节点出边清零（变成死节点，保持函数）。返回是否真的改了。
  auto prune_edges(int layer, int column, std::uint64_t step) -> bool;

 private:
  /// 一次完整判定：停滞 → 决定加节点还是加层 → 执行。
  auto try_grow(std::uint64_t step, float loss) -> bool;
  /// 找"最该长"的隐藏层（宽度最小且未到上限）。
  [[nodiscard]] auto pick_growth_layer() const -> int;
  /// 隐藏层的索引范围（不含输入层索引 0 与输出层）。
  [[nodiscard]] auto hidden_layers() const -> std::vector<int>;
  void push_event(MutationEvent event);
  /// 把元数据对齐到当前拓扑（层数/宽度变了就补齐）。
  void sync_meta();

  Network* network_{nullptr};
  Dataset* dataset_{nullptr};
  PlasticityConfig config_{};
  bool enabled_{true};

  std::uint64_t best_step_{0};
  float best_loss_{1e9f};
  int growth_count_{0};
  int prune_count_{0};
  std::deque<MutationEvent> events_{};
  std::vector<std::vector<NodeMeta>> node_meta_{};
};

// ── 实现 ──

namespace detail {

/// 给某一层的列追加一列（权重、偏置、梯度、动量都要同步，否则下一次训练会写坏形状）。
inline void append_column(Layer& layer, float weight_fill, Rng* rng, float init_scale,
                          bool out_edges_zero) {
  Matrix& weights = layer.weights();
  const int rows = weights.rows;
  const int old_cols = weights.cols;
  Matrix grown{rows, old_cols + 1, 0.0f};
  for (int row = 0; row < rows; ++row) {
    for (int column = 0; column < old_cols; ++column) {
      grown.value_ref(row, column) = weights.value(row, column);
    }
    grown.value_ref(row, old_cols) =
        out_edges_zero ? 0.0f : (rng != nullptr ? rng->normal() * init_scale : weight_fill);
  }
  weights = std::move(grown);

  // 偏置：追加一个（随机初值时给 0 — 新节点的 pre-activation 由入边的随机值决定；
  // 复制节点时调用方会在之后逐位覆盖）
  Matrix& bias = layer.bias();
  Matrix grown_bias{1, bias.cols + 1, 0.0f};
  for (int column = 0; column < bias.cols; ++column) {
    grown_bias.value_ref(0, column) = bias.value(0, column);
  }
  bias = std::move(grown_bias);

  // 梯度/速度矩阵跟形状：不重建的话下一次 `backward` 会按旧形状累加。
  layer.reset_optimizer_state();
}

}  // namespace detail

inline void Plasticity::attach(Network* network, Dataset* dataset) {
  network_ = network;
  dataset_ = dataset;
  best_loss_ = 1e9f;
  growth_count_ = 0;
  prune_count_ = 0;
  events_.clear();
  sync_meta();
}

inline void Plasticity::sync_meta() {
  if (network_ == nullptr) {
    node_meta_.clear();
    return;
  }
  // 每层的元数据长度 = 该层的**输出**宽度（即下一层的输入宽度，也是可视化里的节点数）
  node_meta_.resize(network_->layer_count());
  for (std::size_t index = 0; index < network_->layer_count(); ++index) {
    const Layer* layer = network_->layer_at(index);
    const std::size_t width = layer != nullptr ? static_cast<std::size_t>(layer->fan_out()) : 0;
    node_meta_[index].resize(width, NodeMeta{});
  }
}

inline void Plasticity::push_event(MutationEvent event) {
  events_.push_back(std::move(event));
  // 只留最近的若干条（事件线只显示一屏；历史靠 `growth_count_` 计数）
  constexpr std::size_t kCapacity = 40;
  while (events_.size() > kCapacity) events_.pop_front();
}

inline auto Plasticity::hidden_layers() const -> std::vector<int> {
  std::vector<int> result{};
  if (network_ == nullptr) return result;
  // 层的下标口径：`layer i` 是"第 i 层 → i+1 层"的变换，所以 `layer_count()` 个变换
  // 对应 `layer_count()+1` 个节点层（含输入层）。
  //
  // 隐藏层的判据是**它变了不改变输出形状**：输出层的宽度 = 类别数，改它会破坏函数；
  // 其余变换的输出宽度都是自由参量。所以是 `0 .. layer_count-2`，
  // **不是**从 1 开始。
  //
  // 这个下标推导错过一次，症状极有欺骗性：默认 `{2,8,8,3}` 时只剩 L1 可长，
  // 而 L1 已到宽上限 → 整个演进“看着在跑、从不改变拓扑”；`{2,4,3}` 这种
  // 只有一层隐藏的直接网络则**永远长不了**（列表为空）。两处都一条错也不报。
  //
  // 输入层不需要排除：`grow_node(0, …)` 加的是第 0 个变换的**输出**列，
  // 而那本来就是一个隐藏节点（输入宽度 2 由数据决定，动不得；输出的 8 可以）。
  for (int index = 0; index + 1 < static_cast<int>(network_->layer_count()); ++index) {
    result.push_back(index);
  }
  return result;
}

inline auto Plasticity::pick_growth_layer() const -> int {
  int best = -1;
  int best_width = config_.max_layer_width + 1;
  for (const int index : hidden_layers()) {
    const Layer* layer = network_->layer_at(static_cast<std::size_t>(index));
    if (layer == nullptr) continue;
    // 宽度 = 该层的**输出**宽度（也是下一层的输入宽度）
    const int width = layer->fan_out();
    if (width >= config_.max_layer_width) continue;
    if (width < best_width) {
      best_width = width;
      best = index;
    }
  }
  return best;
}

inline auto Plasticity::grow_node(int layer_index, int copy_from, Rng& rng, std::uint64_t step)
    -> int {
  if (network_ == nullptr) return -1;
  if (layer_index < 0 || layer_index >= static_cast<int>(network_->layer_count())) return -1;
  Layer* layer = network_->layer_at(static_cast<std::size_t>(layer_index));
  Layer* next = network_->layer_at(static_cast<std::size_t>(layer_index) + 1);
  if (layer == nullptr || next == nullptr) return -1;
  if (layer->fan_out() >= config_.max_layer_width) return -1;

  const int new_column = layer->fan_out();
  // ## 入边（本层权重矩阵的新列）
  //
  // 复制模式：逐位复制源列（于是新节点与源节点 pre-activation 完全相同）；
  // 随机模式：**出边置零**（本层权重是新节点的"出边"，见下方口径说明）。
  const bool duplicating = copy_from >= 0 && copy_from < layer->fan_out();
  if (duplicating) {
    Matrix& weights = layer->weights();
    Matrix grown{weights.rows, weights.cols + 1, 0.0f};
    for (int row = 0; row < weights.rows; ++row) {
      for (int column = 0; column < weights.cols; ++column) {
        grown.value_ref(row, column) = weights.value(row, column);
      }
      grown.value_ref(row, weights.cols) = weights.value(row, copy_from);
    }
    weights = std::move(grown);
    Matrix& bias = layer->bias();
    Matrix grown_bias{1, bias.cols + 1, 0.0f};
    for (int column = 0; column < bias.cols; ++column) {
      grown_bias.value_ref(0, column) = bias.value(0, column);
    }
    grown_bias.value_ref(0, bias.cols) = bias.value(0, copy_from);
    bias = std::move(grown_bias);
  } else {
    // 随机入边：`1/sqrt(fan_in)` 量级（与初始化同口径），尺度小到不会让新节点一上来就饱和
    const float scale = 1.0f / std::sqrt(static_cast<float>(std::max(layer->fan_in(), 1)));
    detail::append_column(*layer, 0.0f, &rng, scale, /*out_edges_zero=*/false);
    // 偏置取原层偏置的均值：ReLU 层里"全零偏置"会让一部分新节点一出生就死（输出恒 0），
    // 而均值偏置让它一开始就在工作区。
    const Matrix& bias = layer->bias();
    float mean = 0.0f;
    for (int column = 0; column + 1 < bias.cols; ++column) mean += bias.value(0, column);
    if (bias.cols > 1) mean /= static_cast<float>(bias.cols - 1);
    layer->bias().value_ref(0, bias.cols - 1) = mean;
  }
  layer->reset_optimizer_state();

  // ## 出边（下一层权重矩阵的新行）
  //
  // 复制模式：源行**减半**、新行填同样的值 ⇒ 两者之和等于原来的贡献（函数不变）。
  // 随机模式：新行全零 ⇒ 新节点对下一层零贡献（函数不变）。
  {
    Matrix& next_weights = next->weights();
    Matrix grown{next_weights.rows + 1, next_weights.cols, 0.0f};
    for (int row = 0; row < next_weights.rows; ++row) {
      for (int column = 0; column < next_weights.cols; ++column) {
        grown.value_ref(row, column) = next_weights.value(row, column);
      }
    }
    if (duplicating) {
      for (int column = 0; column < next_weights.cols; ++column) {
        const float half = next_weights.value(copy_from, column) * 0.5f;
        grown.value_ref(copy_from, column) = half;
        grown.value_ref(next_weights.rows, column) = half;
      }
    }
    next_weights = std::move(grown);
    next->reset_optimizer_state();
  }

  // 元数据
  if (node_meta_.size() <= static_cast<std::size_t>(layer_index)) {
    node_meta_.resize(network_->layer_count());
  }
  auto& meta = node_meta_[static_cast<std::size_t>(layer_index)];
  NodeMeta fresh{};
  fresh.age = step;
  fresh.born_step = step;
  fresh.born_by_duplication = duplicating;
  fresh.birth_glow = 1.0f;
  meta.push_back(fresh);

  ++growth_count_;
  MutationEvent event{};
  event.kind = duplicating ? MutationEvent::Kind::DuplicateNode : MutationEvent::Kind::GrowNode;
  event.step = step;
  event.layer = layer_index;
  event.node = new_column;
  event.note = duplicating
                   ? std::format("复制 L{}#{} → L{}#{}", layer_index, copy_from, layer_index, new_column)
                   : std::format("生长 L{}#{}（随机入边、出边置零）", layer_index, new_column);
  push_event(std::move(event));
  return new_column;
}

inline auto Plasticity::grow_layer(int at_layer, std::uint64_t step) -> bool {
  if (network_ == nullptr) return false;
  // `at_layer` 是"插在这个变换**之后**"（0 也合法：插在第 0 个变换与第 1 个之间，
  // 于是凭空造出一个隐藏层）。只把"插在输出层之后"排除掉——那会改变输出宽度。
  if (at_layer < 0 || at_layer + 1 >= static_cast<int>(network_->layer_count())) return false;
  if (static_cast<int>(network_->layer_count()) + 1 > config_.max_layers) return false;
  Layer* below = network_->layer_at(static_cast<std::size_t>(at_layer));
  if (below == nullptr) return false;
  // 恒等层的宽度 = **插槽处的信号通道数** = 下方变换的 `fan_out()`。
  //
  // 这里取错过一次（取 `fan_in()`），症状是插不进去、而原因被一条断言挡在里面：
  // `insert_layer` 校验“新层宽度必须等于上方层的输入宽”，尺寸不接它便如实返回 false。
  const int width = below->fan_out();
  if (width <= 0) return false;
  const Layer* above = network_->layer_at(static_cast<std::size_t>(at_layer) + 1);
  if (above != nullptr && above->fan_in() != width) return false;

  // **恒等映射**：W = I、b = 0、激活 = None。
  //
  // 为什么激活必须是线性的：ReLU 会把负值截成 0，Tanh 会把值压进 (-1,1)——
  // 两者都会立刻改变函数。要让"加一层"不改变任何输出，它只能什么都不做。
  Layer identity{std::format("L{}id", at_layer), width, width, Activation::None};
  for (int index = 0; index < width; ++index) {
    identity.weights().value_ref(index, index) = 1.0f;
  }
  identity.bias().fill(0.0f);
  identity.reset_optimizer_state();
  if (!network_->insert_layer(static_cast<std::size_t>(at_layer) + 1, std::move(identity))) {
    return false;   // 宽度接不上：如实失败，不要假装插进去了
  }

  sync_meta();   // 层数变了，元数据的下标含义也变了

  ++growth_count_;
  MutationEvent event{};
  event.kind = MutationEvent::Kind::GrowLayer;
  event.step = step;
  event.layer = at_layer + 1;
  event.note = std::format("加深：在 L{} 后插入 {}×{} 恒等层", at_layer, width, width);
  push_event(std::move(event));
  return true;
}

inline auto Plasticity::prune_edges(int layer_index, int column, std::uint64_t step) -> bool {
  if (network_ == nullptr) return false;
  Layer* layer = network_->layer_at(static_cast<std::size_t>(layer_index));
  Layer* next = network_->layer_at(static_cast<std::size_t>(layer_index) + 1);
  if (layer == nullptr || next == nullptr) return false;
  if (column < 0 || column >= layer->fan_out()) return false;

  bool changed = false;
  // 清掉这个节点**对下一层**的全部贡献（下一层权重矩阵的对应行）。
  //
  // 只清这一处就够：函数的输出只经由它流向下一层。把本层权重也清掉是多余的
  // （那样反而看不出"这个节点还在、但已经被旁路"这个中间态）。
  Matrix& next_weights = next->weights();
  for (int column_next = 0; column_next < next_weights.cols; ++column_next) {
    if (next_weights.value(column, column_next) != 0.0f) {
      next_weights.value_ref(column, column_next) = 0.0f;
      changed = true;
    }
  }
  if (!changed) return false;
  next->reset_optimizer_state();
  ++prune_count_;
  MutationEvent event{};
  event.kind = MutationEvent::Kind::PruneEdge;
  event.step = step;
  event.layer = layer_index;
  event.node = column;
  event.note = std::format("剪枝：L{}#{} 的出边清零（变成死节点）", layer_index, column);
  push_event(std::move(event));
  return true;
}

inline auto Plasticity::observe(std::uint64_t step, float loss) -> bool {
  if (!enabled_ || network_ == nullptr) return false;
  if (!std::isfinite(loss)) {
    // 损失炸了先不生长：结构变更救不了发散，只会让"哪一步坏的"更难查。
    return false;
  }
  if (loss < best_loss_ - 1e-6f) {
    best_loss_ = loss;
    best_step_ = step;
    return false;
  }
  const std::uint64_t stalled = step - best_step_;
  if (stalled < static_cast<std::uint64_t>(config_.stall_steps)) return false;
  // 停滞足够久：判定"现有拓扑不够用"，动结构。
  // 触发后重置计数（否则会每步都生长，一次长出几十个节点）。
  best_step_ = step;
  return try_grow(step, loss);
}

inline auto Plasticity::try_grow(std::uint64_t step, float) -> bool {
  if (network_ == nullptr) return false;

  // 先剪再长：死节点占着宽度上限却没有任何贡献，剪掉它才能腾出生长空间。
  bool mutated = false;
  if (config_.enable_pruning) {
    for (const int layer_index : hidden_layers()) {
      Layer* layer = network_->layer_at(static_cast<std::size_t>(layer_index));
      Layer* next = network_->layer_at(static_cast<std::size_t>(layer_index) + 1);
      if (layer == nullptr || next == nullptr) continue;
      for (int column = 0; column < layer->fan_out(); ++column) {
        float strongest = 0.0f;
        for (int column_next = 0; column_next < next->weights().cols; ++column_next) {
          strongest = std::max(strongest, std::abs(next->weights().value(column, column_next)));
        }
        if (strongest < config_.prune_threshold) {
          if (prune_edges(layer_index, column, step)) mutated = true;
        }
      }
    }
  }

  // 宽度已到上限且层数也到上限：只能剪，剪完就停。
  const int layer_index = pick_growth_layer();
  if (layer_index < 0) {
    // 所有隐藏层都到宽上限 → 尝试**加深**。
    //
    // 没有隐藏层时（直连网络）必须插在**输出层之前**，而不是拿空列表的
    // `back()`（那是未定义行为）；插在里面才能造出隐藏层。
    const std::vector<int> hidden = hidden_layers();
    const int at = hidden.empty() ? static_cast<int>(network_->layer_count()) - 2
                                  : hidden.back();
    if (at >= 0 && static_cast<int>(network_->layer_count()) + 1 <= config_.max_layers) {
      mutated = grow_layer(at, step) || mutated;
    }
    return mutated;
  }

  for (int count = 0; count < std::max(config_.nodes_per_growth, 1); ++count) {
    const Layer* layer = network_->layer_at(static_cast<std::size_t>(layer_index));
    if (layer == nullptr || layer->fan_out() >= config_.max_layer_width) break;
    // 复制对象：出边**绝对值最强**的那个节点（它的特征最"有用"，复制它收益最大）；
    // 若该层还是随机初始化的（全都接近零），就退回随机初始化。
    int copy_from = -1;
    if (config_.prefer_duplication) {
      const Layer* next = network_->layer_at(static_cast<std::size_t>(layer_index) + 1);
      float best = 0.0f;
      if (next != nullptr) {
        for (int column = 0; column < layer->fan_out(); ++column) {
          float strongest = 0.0f;
          for (int column_next = 0; column_next < next->weights().cols; ++column_next) {
            strongest = std::max(strongest, std::abs(next->weights().value(column, column_next)));
          }
          if (strongest > best) {
            best = strongest;
            copy_from = column;
          }
        }
      }
    }
    // `Rng` 在这里不需要可复现的种子：随机初值的尺度固定、内容无关紧要，
    // 用一个由步数派生的种子即可（同一 seed 的同一条曲线仍然可复现）。
    Rng rng{static_cast<std::uint32_t>(step * 2654435761ULL + 12345ULL)};
    if (grow_node(layer_index, copy_from, rng, step) < 0) break;
    mutated = true;
  }
  return mutated;
}

inline void Plasticity::tick_glow(float delta_seconds) {
  for (auto& layer : node_meta_) {
    for (NodeMeta& meta : layer) {
      if (meta.birth_glow > 0.0f) {
        meta.birth_glow = std::max(meta.birth_glow - delta_seconds * 0.45f, 0.0f);
      }
    }
  }
}

}  // namespace zhiwang
