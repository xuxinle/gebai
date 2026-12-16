#pragma once

/// 弯曲标量网络：**没有张量**，每个节点只存一个数，多进多出靠边上的弯曲曲线。
///
/// ## 与「矩阵网络」的根本差异
///
/// | | 矩阵网络（常见的 MLP） | 本文件 |
/// |---|---|---|
/// | 一个节点是什么 | 一行/一列浮点数里的一个分量 | **一个标量** |
/// | 一条边做什么 | 乘一个权重，贡献相加 | **把自己那个数"弯曲"一遍**，贡献相加 |
/// | 非线性在哪 | 单独的激活函数（整层共用） | **每条边自己的曲线**（逐边独立） |
/// | 计算形态 | 矩阵乘 | 每个节点一次求和 + 若干次一维曲线求值 |
///
/// 为什么这样设计：一个标量节点能做的事只有"把收到的数再弯一下"，于是
/// **每一条边都是一个独立的、可看的一维函数**。选中一条边就能看到它到底把
/// 0.3 变成了几、在哪个区间饱和、拐点在哪——这是矩阵权重给不出的东西
/// （一个权重只是个倍数，它"弯曲"不了任何东西）。
///
/// ## 弯曲函数：分段线性，控制点可学
///
/// 用 `K` 个等距控制点构成一条折线（定义域 `[lo, hi]`），只学控制点的纵坐标。
///
/// - **为什么是分段线性而不是三次样条**：反向传播要对控制点求导。折线的导数
///   就是一个插值权重（`1-t` 与 `t`），解析式一眼可验、数值梯度能对齐；
///   样条的导数要把整条基函数链算一遍，而它的额外平滑在这里换不到等价的好处
///   （可视化上 K=7 时折线已经看着就是曲线）。
/// - **定义域外夹到端点值**：这是"饱和"。夹取段导数恒为 0，表示"再大的输入
///   也不再改变输出"——正是逻辑门/阈值行为需要的那段平台。
///
/// ## 有环图
///
/// 环靠**时间展开**处理：前向跑 `unroll_steps` 步，每步所有节点用上一步的值
/// 更新一次。这不是近似——它就是循环网络的定义（`x_{t+1} = F(x_t)`）；
/// 展开多少步，就等于"允许信息绕环走几圈"。
///
/// 反向是**截断 BPTT**：沿展开链反传同样多步，每步的梯度都累加。
/// 环上的梯度会指数衰减或爆炸，所以展开步数本身是一个容量旋钮
/// （步数越多，环能承载的逻辑链越长，也越难训）。
///
/// ## 为什么"加东西"能不破坏已学到的函数
///
/// 新边的曲线初始化成**恒等于 0**（所有控制点都是 0）——它对下游的贡献恒为 0，
/// 无论上游是什么。于是加一条边、加一个节点（连同它的入边）都是**严格**
/// 不改变输出的（不像矩阵网络那样要依赖"把出边置零"这种更绕的说法）。
///
/// 这一点是「结构会变」能成立的前提：变结构不该等于重新训练。

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace zhiwang {

/// 单变量弯曲函数：`K` 个等距控制点，定义域 `[lo, hi]`，域外夹到端点值。
///
/// 所有权重都是**控制点的纵坐标**（横坐标等距固定）——这样一条曲线的"形状"
/// 就是那 `K` 个数的形状，可视化和参数是同一个东西。
class Curve {
 public:
  Curve() = default;

  /// 建一条曲线。`knots` 个控制点铺在 `[low, high]` 上。
  Curve(float low, float high, int knot_count)
      : low_{low}, high_{high}, knots_(static_cast<std::size_t>(std::max(knot_count, 2)), 0.0f) {
    grads_.assign(knots_.size(), 0.0f);
  }

  /// 恒零曲线：新加的东西用它，才能"不影响下游"。
  [[nodiscard]] static auto zero(float low, float high, int knot_count) -> Curve {
    return Curve{low, high, knot_count};
  }

  /// 恒等曲线（对角线）：控制点取自身的横坐标。
  ///
  /// 用途是**基线**：一条恒等边表示"原样传过去"，于是"这条边学弯了多少"
  /// 就有了一个可读的参照（可视化里恒等曲线画成虚线）。
  [[nodiscard]] static auto identity(float low, float high, int knot_count) -> Curve {
    Curve curve{low, high, knot_count};
    for (std::size_t index = 0; index < curve.knots_.size(); ++index) {
      curve.knots_[index] = curve.knot_x(static_cast<int>(index));
    }
    return curve;
  }

  [[nodiscard]] auto knot_count() const noexcept -> int {
    return static_cast<int>(knots_.size());
  }
  [[nodiscard]] auto low() const noexcept -> float { return low_; }
  [[nodiscard]] auto high() const noexcept -> float { return high_; }
  [[nodiscard]] auto knots() const noexcept -> const std::vector<float>& { return knots_; }
  [[nodiscard]] auto grads() const noexcept -> const std::vector<float>& { return grads_; }

  /// 第 `index` 个控制点的横坐标（等距）。
  [[nodiscard]] auto knot_x(int index) const noexcept -> float {
    const int count = std::max(knot_count(), 2);
    const float ratio = static_cast<float>(index) / static_cast<float>(count - 1);
    return low_ + (high_ - low_) * ratio;
  }

  void set_knots(std::vector<float> values) {
    if (values.size() < 2) return;
    knots_ = std::move(values);
    grads_.assign(knots_.size(), 0.0f);
  }

  void set_knot(int index, float value) {
    if (index < 0 || index >= knot_count()) return;
    knots_[static_cast<std::size_t>(index)] = value;
  }

  /// 求值（含域外夹取）。
  [[nodiscard]] auto eval(float x) const noexcept -> float {
    const int count = knot_count();
    if (count < 2) return 0.0f;
    if (x <= low_) return knots_.front();
    if (x >= high_) return knots_.back();
    const float span = high_ - low_;
    const float scaled = (x - low_) / span * static_cast<float>(count - 1);
    const int index = std::clamp(static_cast<int>(std::floor(scaled)), 0, count - 2);
    const float t = scaled - static_cast<float>(index);
    const float left = knots_[static_cast<std::size_t>(index)];
    const float right = knots_[static_cast<std::size_t>(index) + 1];
    return left + (right - left) * t;
  }

  /// 导数 `f'(x)`（折线的段斜率；域外为 0 = 饱和）。
  [[nodiscard]] auto slope(float x) const noexcept -> float {
    const int count = knot_count();
    if (count < 2) return 0.0f;
    if (x <= low_ || x >= high_) return 0.0f;
    const float span = high_ - low_;
    const float scaled = (x - low_) / span * static_cast<float>(count - 1);
    const int index = std::clamp(static_cast<int>(std::floor(scaled)), 0, count - 2);
    const float dx = span / static_cast<float>(count - 1);
    return (knots_[static_cast<std::size_t>(index) + 1] -
            knots_[static_cast<std::size_t>(index)]) /
           dx;
  }

  /// 反向：给定 `x` 处的上游梯度，累加每个控制点的梯度。
  ///
  /// 折线对控制点是**双线性**的：段内两个端点各拿 `1-t` 与 `t`。
  void scatter_grad(float x, float upstream) noexcept {
    const int count = knot_count();
    if (count < 2) return;
    if (x <= low_) {
      grads_.front() += upstream;   // 夹取段：整份梯度记在端点
      return;
    }
    if (x >= high_) {
      grads_.back() += upstream;
      return;
    }
    const float span = high_ - low_;
    const float scaled = (x - low_) / span * static_cast<float>(count - 1);
    const int index = std::clamp(static_cast<int>(std::floor(scaled)), 0, count - 2);
    const float t = scaled - static_cast<float>(index);
    grads_[static_cast<std::size_t>(index)] += upstream * (1.0f - t);
    grads_[static_cast<std::size_t>(index) + 1] += upstream * t;
  }

  void zero_grad() { std::fill(grads_.begin(), grads_.end(), 0.0f); }

  /// SGD 一步（曲线是唯一被学的东西之一，另一处是节点偏置）。
  void apply_gradients(float learning_rate) {
    for (std::size_t index = 0; index < knots_.size() && index < grads_.size(); ++index) {
      knots_[index] -= learning_rate * grads_[index];
    }
  }

  /// 形状摘要（属性面/状态栏：一条曲线"弯"了多少，用一个数说清）。
  ///
  /// 定义：控制点与恒等对角线的**平均绝对偏差**，再除以定义域跨度——于是
  /// 0 = 完全直通，1 = 偏离了一整个量程。这个量让"这条边学弯了多少"可比较。
  [[nodiscard]] auto bend() const -> float {
    const int count = knot_count();
    if (count < 2) return 0.0f;
    const float span = high_ - low_;
    if (span <= 0.0f) return 0.0f;
    float total = 0.0f;
    for (int index = 0; index < count; ++index) {
      total += std::abs(knots_[static_cast<std::size_t>(index)] - knot_x(index));
    }
    return total / static_cast<float>(count) / span;
  }

  /// 曲线是否几乎恒零（剪枝判据：这样的边可以安全移除，函数不变）。
  [[nodiscard]] auto is_dead(float epsilon = 1e-4f) const -> bool {
    for (const float value : knots_) {
      if (std::abs(value) > epsilon) return false;
    }
    return true;
  }

 private:
  float low_{-1.0f};
  float high_{1.0f};
  std::vector<float> knots_{};
  std::vector<float> grads_{};
};

/// 一个有向图里的节点：**只是一个标量**。
struct GraphNode {
  std::uint32_t id{0};
  std::string label{};
  int layer{0};             ///< 布局用的层（环上回边的 from 层 >= to 层即可能形成环）
  float value{0.0f};        ///< 当前值（前向的终态）
  float bias{0.0f};         ///< 常数项（也学）
  float bias_grad{0.0f};    ///< 偏置的梯度累加位
  Curve activation{};       ///< 节点自己的弯曲：把所有入边之和压一遍
  bool is_input{false};     ///< 输入节点的值由数据给定，不由入边决定
  bool is_output{false};
  /// 出生步数（可视化用它区分新老节点）。
  std::uint64_t born_step{0};
  float birth_glow{0.0f};
};

/// 一条边：把源节点的标量**弯曲**成对目标节点的贡献。
struct GraphEdge {
  int from{0};
  int to{0};
  Curve curve{};
  /// 是否为环上的回边（`from` 的层不低于 `to`）。可视化里要画得不一样：
  /// 回边的存在本身就是"这个网络能记住/能循环"的证据。
  bool recurrent{false};
};

/// 一次前向的中间态（可视化与反向都要）。
struct GraphTrace {
  /// `steps[t][i]`：第 `t` 步结束时节点 `i` 的值。第 0 步是初始值（输入已填入）。
  std::vector<std::vector<float>> steps{};
  /// `pre[t][i]`：第 `t` 步入边之和 + 偏置（激活曲线**之前**的值）。
  std::vector<std::vector<float>> pre{};
  /// 收敛信息：最后两步的最大变化量（有环时判断"是否安静下来"）。
  float final_delta{0.0f};
  bool converged{false};
};

/// 弯曲标量图网络。
///
/// 前向：同步迭代 `steps` 步（`x_{t+1} = act_i(Σ_j curve_{j→i}(x_t[j]) + b_i)`）。
/// 输入节点的值在每一步都被强制为输入值（它们不是"算出来的"）。
///
/// 反向：沿展开链反传，累加每条边/每个节点的梯度（截断 BPTT）。
class GraphNet {
 public:
  GraphNet() = default;

  // ── 结构 ──

  /// 建一个分层骨架：`widths` 从输入到输出，层间全连接。
  ///
  /// 曲线定义域取 `[-1, 1]`：节点值经过 `tanh` 之类的夹取后本来就落在这个区间，
  /// 域外那段夹取平台正好用来表达"饱和"。
  ///
  /// `widths` 只有一个元素时建出**单层、无边**的图（所有节点同在第 0 层）。
  /// 那是手工搭原始拓扑的起点：先用它拿到干净的节点与空的 `incoming_`，
  /// 再用 `add_node` / `add_edge` 自己接线。
  void build_feedforward(std::vector<int> widths, int knot_count, float activation_scale = 1.6f);

  /// 加一条边（曲线初始为**恒零**：于是加边不改变任何输出）。
  auto add_edge(int from, int to, int knot_count) -> int;
  /// 在 `layer` 层追加一个节点（入边曲线恒零、出边曲线恒零 ⇒ 不改变输出）。
  auto add_node(int layer, int knot_count) -> int;
  /// 移除一条**恒零**的边（`is_dead` 为真才允许，否则返回 false——见文件头）。
  auto remove_dead_edge(int edge_index) -> bool;

  [[nodiscard]] auto node_count() const noexcept -> int {
    return static_cast<int>(nodes_.size());
  }
  [[nodiscard]] auto edge_count() const noexcept -> int {
    return static_cast<int>(edges_.size());
  }
  [[nodiscard]] auto nodes() noexcept -> std::vector<GraphNode>& { return nodes_; }
  [[nodiscard]] auto nodes() const noexcept -> const std::vector<GraphNode>& { return nodes_; }
  [[nodiscard]] auto edges() noexcept -> std::vector<GraphEdge>& { return edges_; }
  [[nodiscard]] auto edges() const noexcept -> const std::vector<GraphEdge>& { return edges_; }
  [[nodiscard]] auto layer_count() const -> int;
  [[nodiscard]] auto knotted() const noexcept -> int { return knot_count_; }
  [[nodiscard]] auto unroll_steps() const noexcept -> int { return unroll_steps_; }
  void set_unroll_steps(int steps) { unroll_steps_ = std::clamp(steps, 1, 32); }
  [[nodiscard]] auto recurrent_edges() const -> int;

  /// 输入/输出节点下标（按层序）。
  [[nodiscard]] auto input_nodes() const -> std::vector<int>;
  [[nodiscard]] auto output_nodes() const -> std::vector<int>;

  // ── 前向 ──

  /// 跑一次前向。`inputs` 长度必须等于输入节点数。
  auto forward(const std::vector<float>& inputs) -> GraphTrace;
  /// 跑一条**序列**：逐步喂输入，状态在步之间自然传递（这就是环在起作用）。
  ///
  /// 当 `unroll_steps` 多于序列长度时，最后一项会被重复嗂到剩下的步（= 保持输入）。
  ///
  /// **每次调用都从全零初值起跑**（见 `reset_state`）。要让状态跨调用延续，
  /// 用 `forward_sequence_continuing`。
  auto forward_sequence(const std::vector<std::vector<float>>& inputs_per_step) -> GraphTrace;

  /// 与 `forward_sequence` 相同，但**从上次的终态继续**（不重置）。
  ///
  /// 这是"网络持续活着"的语义：
  /// - 先把本段输入逐步喂完，末态写回 `state_`；
  /// - 下一次调用从那个末态接着跑。
  ///
  /// 为什么需要它：`forward_sequence` 每次都从 `current(0.0f)` 起跑，
  /// 于是"重复调用、每次只喂一小段"得到的是"从零迭代了若干步"，不是时间在推进。
  /// 真实的持续运行（在线学习、感智-行动回路、长期记忆）必须用这个入口，
  /// 否则环上的历史每次都被抹掉。
  ///
  /// ⚠ 训练路径（`accumulate_sequence`）**不读也不写** `state_`：
  /// 它必须从确定初值出发才能重跑一致的结果。
  ///
  /// ⚠ **`{}` 与 `{{}}` 是两个不同的东西，别混用**：
  ///
  /// | 传参 | 含义 | 行为 |
  /// |---|---|---|
  /// | `{ {} }`（即 `{{}}`） | **一拍、输入通道全 0** | 推进一拍，写回 `state_` |
  /// | `{}` | **零步**（没有任何步） | 返回空 trace，**不推进也不写状态** |
  ///
  /// 这个区分是刻意保留的：数据结构的长度就应当对应步数，不能让空表暗含“跑一步”。
  /// 但它有个坑：**无输入节点的自发网络**（振荡环、积分器）的输入向量本来长为 0，
  /// 很容易把 `{}` 当成“一拍零输入”传进去，于是拿到空 trace、状态不动，
  /// 现象是“网络全 0、根本不动”，看上去像模型或算法坏了。
  /// 自发图要推进一拍，就写 `{{}}`（一行的空 vector）。
  auto forward_sequence_continuing(const std::vector<std::vector<float>>& inputs_per_step)
      -> GraphTrace;

  /// 把持久状态清零（下次 `forward_sequence_continuing` 从零起跑）。
  void reset_state() { state_.clear(); }
  /// 当前持久状态（长度 = 节点数；空 = 尚未跑过）。
  [[nodiscard]] auto persistent_state() const noexcept -> const std::vector<float>& { return state_; }

  /// 把当前状态按**节点身份**保存下来（用 label 作为身份）。
  ///
  /// 用途：结构变更会清空 `state_`（因为节点/边的下标会变）。
  /// 想在“边跑边长”时把旧节点的值接住，就先调它存一份，
  /// 结构改完再 `restore_state_by_label` 搬回去：**同名节点拿回旧值，新节点从 0 开始**。
  ///
  /// 为何需要它：没有这一步，“运行中加节点”必然打断正在演化的轨迹
  /// （实测：振荡环跑到第 12 拍加一条恒零边，状态被清空、从零重跑，
  /// 三个节点的值从 [-0.47, -0.44, -0.41] 直接回成 [0.6, 0, 0]）。
  /// 而“加东西不破坏已有函数”正是这个模型“结构可演进”的卖点——
  /// 函数不变但状态被重置，卖点就只成立了一半。
  [[nodiscard]] auto capture_state_by_label() const -> std::vector<std::pair<std::string, float>>;

  /// 按 label 把状态搬回当前节点（同名拿旧值，无同名则 0）；返回匹配到的节点数。
  auto restore_state_by_label(const std::vector<std::pair<std::string, float>>& snapshot) -> int;

  /// 上一次前向的轨迹（可视化读，避免重复算）。
  [[nodiscard]] auto last_trace() const -> const GraphTrace& { return trace_; }

  // ── 反向与训练 ──

  /// 一次训练样本：输入 + 每个输出节点的目标值。
  struct Sample {
    std::vector<float> inputs{};
    std::vector<float> targets{};
  };

  /// 对一个样本做前向 + 反向，返回平方损失。梯度**累加**（不清零）。
  auto accumulate(const Sample& sample) -> float;
  /// 对一条**序列**做前向（状态逐步传递）并在末步反向。
  ///
  /// `inputs_per_step` 比展开步数短时把最后一项重复嗂到剩下的步（= “保持输入”）；
  /// 长时多余部分不嗂（网络只走 `unroll_steps` 步）。
  ///
  /// 为何要区分“序列”与“单样本”：把每一步当独立样本，网络每步都从零状态开始，
  /// 它就**不可能**学到“把前面的结果记住”——那不是网络不行，是训练口径把环废掉了。
  auto accumulate_sequence(const std::vector<std::vector<float>>& inputs_per_step,
                           const std::vector<float>& targets) -> float;
  /// 按累加的梯度走一步，然后清零。
  void apply_gradients(float learning_rate);
  void zero_grad();

  /// 整批评估（不写梯度）：返回平均损失与正确数（输出取"最接近目标"的那个）。
  struct Report {
    float loss{0.0f};
    float accuracy{0.0f};
  };
  [[nodiscard]] auto evaluate(const std::vector<Sample>& samples) -> Report;

  /// 参数规模（控制点 + 偏置）。
  [[nodiscard]] auto parameter_count() const -> std::size_t;

 private:
  /// 反向传播用的中间量（第 t 步的 pre 与 value）。
  void backward_from(const GraphTrace& trace, const std::vector<float>& output_grads);

  /// `forward_sequence` / `forward_sequence_continuing` 的共用实现。
  /// `start` 是起始状态，`save_state` 为真时把终态写回 `state_`。
  auto run_sequence(const std::vector<std::vector<float>>& inputs_per_step,
                    std::vector<float> start, bool save_state) -> GraphTrace;

  std::vector<GraphNode> nodes_{};
  std::vector<GraphEdge> edges_{};
  std::vector<std::vector<int>> incoming_{};   ///< 每个节点的入边下标
  /// 跨调用持久的节点状态（`forward_sequence_continuing` 读写；空 = 尚未初始化）。
  std::vector<float> state_{};
  int knot_count_{7};
  int unroll_steps_{8};
  GraphTrace trace_{};
};

// ── 实现 ──

inline auto GraphNet::layer_count() const -> int {
  int best = 0;
  for (const GraphNode& node : nodes_) best = std::max(best, node.layer + 1);
  return best;
}

inline auto GraphNet::input_nodes() const -> std::vector<int> {
  std::vector<int> result{};
  for (int index = 0; index < node_count(); ++index) {
    if (nodes_[static_cast<std::size_t>(index)].is_input) result.push_back(index);
  }
  return result;
}

inline auto GraphNet::output_nodes() const -> std::vector<int> {
  std::vector<int> result{};
  for (int index = 0; index < node_count(); ++index) {
    if (nodes_[static_cast<std::size_t>(index)].is_output) result.push_back(index);
  }
  return result;
}

inline auto GraphNet::recurrent_edges() const -> int {
  int total = 0;
  for (const GraphEdge& edge : edges_) {
    if (edge.recurrent) ++total;
  }
  return total;
}

inline void GraphNet::build_feedforward(std::vector<int> widths, int knot_count,
                                        float activation_scale) {
  nodes_.clear();
  edges_.clear();
  incoming_.clear();
  state_.clear();   // 结构重建 ⇒ 旧状态的长度已不符，必须丢弃
  knot_count_ = std::max(knot_count, 2);
  // 空表建不出任何东西；**单层**是合法的最小骨架（只有节点、没有边）。
  if (widths.empty()) return;

  const float activation_gain = activation_scale;
  for (std::size_t layer = 0; layer < widths.size(); ++layer) {
    const bool first = layer == 0;
    const bool last = layer + 1 == widths.size();
    for (int position = 0; position < std::max(widths[layer], 1); ++position) {
      GraphNode node{};
      node.id = static_cast<std::uint32_t>(nodes_.size());
      node.layer = static_cast<int>(layer);
      node.label = std::format("N{}.{}", layer, position);
      node.is_input = first;
      node.is_output = last;
      // 节点激活曲线：初始取"增益乘对角线"（近似线性但有一点弯曲空间）。
      //
      // **按层内下标微调增益**：如果同层所有节点一模一样（同曲线、同偏置、同入边尺度），
      // 那它们会一直保持相同——同步更新下对称性**永不打破**，这一层就等于只有 1 个节点。
      // 实测代价：奇偶校验任务下最后隐藏层 4 个节点全部输出同一个值、
      // 4 条入边曲线弯曲度逐位相同（0.1391），整个网络只能输出常数（acc 恒 0.50）。
      // 这是本轮最贵的一个缺陷：它看起来像"训练不足"，实际是初始化把模型压缩了。
      node.activation = Curve::identity(-activation_gain, activation_gain, knot_count_);
      const float per_node_gain = 0.9f + 0.06f * static_cast<float>(position);
      for (std::size_t index = 0; index < node.activation.knots().size(); ++index) {
        const int knot = static_cast<int>(index);
        node.activation.set_knot(knot, node.activation.knot_x(knot) * per_node_gain);
      }
      // 偏置也给一点按位置的差异（同理：全同偏置也是对称的一个来源）
      node.bias = 0.02f * static_cast<float>(position % 3) - 0.02f;
      nodes_.push_back(std::move(node));
    }
  }

  // 层间全连接（只连相邻层，先不含环；环由 `add_edge` 显式加）
  int offset_from = 0;
  int offset_to = widths[0];
  for (std::size_t layer = 0; layer + 1 < widths.size(); ++layer) {
    const int count_from = std::max(widths[layer], 1);
    const int count_to = std::max(widths[layer + 1], 1);
    for (int from = 0; from < count_from; ++from) {
      for (int to = 0; to < count_to; ++to) {
        GraphEdge edge{};
        edge.from = offset_from + from;
        edge.to = offset_to + to;
        // **恒等**初值（不是零）：新网络的边要先能把信号传到输出，
        // 否则整个网络从"全零"起步，学得极慢。零初值是给"后来新增的边"的，
        // 那时它必须不影响已有函数。
        edge.curve = Curve::identity(-2.0f, 2.0f, knot_count_);
        // 压到约 1/√fan_in：全连接下恒等会让每层信号放大 fan_in 倍，立刻饱和。
        //
        // **再加一个按（from, to）错开的微小差异**：否则同层所有边逐位相同，
        // 同步更新下它们永远保持相同（对称不破），目标层的每个节点都收到同一份和，“宽度”就白给了。
        // 实测：不破对称时最后隐藏层 4 个节点的入边弯曲度全是 0.1391。
        const float damp = 1.0f / std::sqrt(static_cast<float>(std::max(count_from, 1)));
        const float skew = 1.0f + 0.12f * static_cast<float>((from * 7 + to * 13) % 5 - 2) / 2.0f;
        for (int knot = 0; knot < edge.curve.knot_count(); ++knot) {
          edge.curve.set_knot(knot, edge.curve.knot_x(knot) * damp * skew);
        }
        edge.recurrent = false;
        edges_.push_back(std::move(edge));
      }
    }
    offset_from = offset_to;
    offset_to += count_to;
  }
  incoming_.assign(nodes_.size(), {});
  for (int index = 0; index < edge_count(); ++index) {
    incoming_[static_cast<std::size_t>(edges_[static_cast<std::size_t>(index)].to)].push_back(index);
  }
}

inline auto GraphNet::add_edge(int from, int to, int knot_count) -> int {
  if (from < 0 || to < 0 || from >= node_count() || to >= node_count()) return -1;
  GraphEdge edge{};
  edge.from = from;
  edge.to = to;
  // **恒零** ⇒ 对目标节点的贡献恒为 0 ⇒ 加这条边不改变任何输出。
  edge.curve = Curve::zero(-2.0f, 2.0f, std::max(knot_count, 2));
  // 回边：源在目标同层或更后（信息往回走 = 形成环）
  edge.recurrent = nodes_[static_cast<std::size_t>(from)].layer >=
                   nodes_[static_cast<std::size_t>(to)].layer;
  edges_.push_back(std::move(edge));
  if (incoming_.size() < nodes_.size()) incoming_.resize(nodes_.size());
  incoming_[static_cast<std::size_t>(to)].push_back(edge_count() - 1);
  state_.clear();   // 拓扑变了 ⇒ 旧状态不再对应同一个网络
  return edge_count() - 1;
}

inline auto GraphNet::add_node(int layer, int knot_count) -> int {
  GraphNode node{};
  node.id = static_cast<std::uint32_t>(nodes_.size());
  node.layer = std::clamp(layer, 0, std::max(layer_count() - 1, 0));
  node.label = std::format("N{}.+{}", node.layer, nodes_.size());
  node.activation = Curve::identity(-1.6f, 1.6f, std::max(knot_count, 2));
  nodes_.push_back(std::move(node));
  incoming_.resize(nodes_.size());
  state_.clear();   // 拓扑变了 ⇒ 旧状态长度已不符
  return node_count() - 1;
}

inline auto GraphNet::remove_dead_edge(int edge_index) -> bool {
  if (edge_index < 0 || edge_index >= edge_count()) return false;
  // 只允许删除**恒零**的边：那条边对输出零贡献，删掉它函数严格不变。
  // 删一条非零边必然改变输出（这是可证明的，不是保守）。
  if (!edges_[static_cast<std::size_t>(edge_index)].curve.is_dead()) return false;
  const int to = edges_[static_cast<std::size_t>(edge_index)].to;
  edges_.erase(edges_.begin() + edge_index);
  // 重建入边索引（边下标全变了；图很小，重建比逐个修补清楚）
  incoming_.assign(nodes_.size(), {});
  for (int index = 0; index < edge_count(); ++index) {
    const int target = edges_[static_cast<std::size_t>(index)].to;
    if (target >= 0 && target < node_count()) {
      incoming_[static_cast<std::size_t>(target)].push_back(index);
    }
  }
  state_.clear();   // 拓扑变了（边下标已重排）
  (void)to;
  return true;
}

inline auto GraphNet::forward(const std::vector<float>& inputs) -> GraphTrace {
  GraphTrace trace{};
  if (nodes_.empty()) return trace;
  const int steps = std::max(unroll_steps_, 1);
  const std::size_t count = nodes_.size();
  trace.steps.assign(static_cast<std::size_t>(steps), std::vector<float>(count, 0.0f));
  trace.pre.assign(static_cast<std::size_t>(steps), std::vector<float>(count, 0.0f));

  const std::vector<int> inputs_index = input_nodes();
  std::vector<float> current(count, 0.0f);
  for (std::size_t position = 0; position < inputs_index.size(); ++position) {
    const float value = position < inputs.size() ? inputs[position] : 0.0f;
    current[static_cast<std::size_t>(inputs_index[position])] = value;
  }

  std::vector<float> next(count, 0.0f);
  for (int step = 0; step < steps; ++step) {
    for (int index = 0; index < node_count(); ++index) {
      const GraphNode& node = nodes_[static_cast<std::size_t>(index)];
      if (node.is_input) {
        next[static_cast<std::size_t>(index)] = current[static_cast<std::size_t>(index)];
        continue;
      }
      float sum = node.bias;
      for (const int edge_index : incoming_[static_cast<std::size_t>(index)]) {
        const GraphEdge& edge = edges_[static_cast<std::size_t>(edge_index)];
        sum += edge.curve.eval(current[static_cast<std::size_t>(edge.from)]);
      }
      trace.pre[static_cast<std::size_t>(step)][static_cast<std::size_t>(index)] = sum;
      next[static_cast<std::size_t>(index)] = node.activation.eval(sum);
    }
    // 记录本步结果
    trace.steps[static_cast<std::size_t>(step)] = next;
    float delta = 0.0f;
    for (std::size_t index = 0; index < count; ++index) {
      delta = std::max(delta, std::abs(next[index] - current[index]));
    }
    trace.final_delta = delta;
    current.swap(next);
    if (delta < 1e-5f) {
      // 收敛：后面几步不再变化（有环时常见的"安静下来"）。
      // 仍要把剩余步数填满，否则反向的链长短不一致（会让梯度口径随数据变）。
      for (int rest = step + 1; rest < steps; ++rest) {
        trace.steps[static_cast<std::size_t>(rest)] = current;
        trace.pre[static_cast<std::size_t>(rest)] = trace.pre[static_cast<std::size_t>(step)];
      }
      trace.converged = true;
      break;
    }
  }
  for (int index = 0; index < node_count(); ++index) {
    nodes_[static_cast<std::size_t>(index)].value = current[static_cast<std::size_t>(index)];
  }
  trace_ = trace;
  return trace;
}

inline void GraphNet::backward_from(const GraphTrace& trace, const std::vector<float>& output_grads) {
  const int steps = static_cast<int>(trace.steps.size());
  if (steps == 0) return;
  const std::size_t count = nodes_.size();
  std::vector<float> grad(count, 0.0f);        // dL/d(value) 在当前步
  const std::vector<int> outputs = output_nodes();
  for (std::size_t position = 0; position < outputs.size() && position < output_grads.size();
       ++position) {
    grad[static_cast<std::size_t>(outputs[position])] += output_grads[position];
  }

  // 反向遍历展开链：第 t 步的值由第 t-1 步算出，所以逐层回推。
  //
  // ⚠ **`step = 0` 也必须反传**：它的 `pre` 是真实的（第一次计算），
  // 对应的边（第 0 层 → 第 1 层）应该有梯度。
  //
  // 这里曾经写的是 `if (step == 0) break;`（当时以为“第 0 步是初始值、不是算出来的”），
  // 后果是**输入层到第一个隐藏层的那一整批边永远拿不到梯度**——
  // 症状极具欺骗性：单序列能学会（输出节点能把任意输入映射成正负两值），
  // 但多序列全学不动（输入→隐藏的通道没被塑形，隐藏层收不到区分信息）。
  // 实测：改前 16 条序列准确率恒为 0.50（输出常数），改后才真的开始学。
  std::vector<float> next_grad(count, 0.0f);
  for (int step = steps - 1; step >= 0; --step) {
    const std::vector<float>& pre = trace.pre[static_cast<std::size_t>(step)];
    // 上一步的状态：step 0 没有“上一步”，用全零（输入节点的值会从外部填）
    const std::vector<float> previous =
        step > 0 ? trace.steps[static_cast<std::size_t>(step - 1)] : std::vector<float>(count, 0.0f);
    std::fill(next_grad.begin(), next_grad.end(), 0.0f);
    for (int index = 0; index < node_count(); ++index) {
      const GraphNode& node = nodes_[static_cast<std::size_t>(index)];
      if (node.is_input) continue;
      const float upstream = grad[static_cast<std::size_t>(index)];
      if (upstream == 0.0f) continue;
      // 1) 过激活曲线：把梯度分给它的控制点，同时得到“pre 处的上游梯度”
      const float pre_value = pre[static_cast<std::size_t>(index)];
      nodes_[static_cast<std::size_t>(index)].activation.scatter_grad(pre_value, upstream);
      const float pre_grad = upstream * node.activation.slope(pre_value);
      // 2) pre = Σ curve(prev[j]) + bias：分给每条入边
      for (const int edge_index : incoming_[static_cast<std::size_t>(index)]) {
        GraphEdge& edge = edges_[static_cast<std::size_t>(edge_index)];
        const float source_value = previous[static_cast<std::size_t>(edge.from)];
        edge.curve.scatter_grad(source_value, pre_grad);
        next_grad[static_cast<std::size_t>(edge.from)] += pre_grad * edge.curve.slope(source_value);
      }
      // 3) 偏置：`pre` 对它是一阶的，梯度就是 `pre_grad` 本身（每步累加）
      nodes_[static_cast<std::size_t>(index)].bias_grad += pre_grad;
    }
    grad = next_grad;
  }
}

inline auto GraphNet::accumulate(const Sample& sample) -> float {
  const GraphTrace trace = forward(sample.inputs);
  const std::vector<int> outputs = output_nodes();
  std::vector<float> output_grads(outputs.size(), 0.0f);
  float loss = 0.0f;
  for (std::size_t position = 0; position < outputs.size(); ++position) {
    const float predicted = nodes_[static_cast<std::size_t>(outputs[position])].value;
    const float target = position < sample.targets.size() ? sample.targets[position] : 0.0f;
    const float difference = predicted - target;
    loss += difference * difference;
    output_grads[position] = 2.0f * difference;
  }
  loss /= static_cast<float>(std::max(outputs.size(), static_cast<std::size_t>(1)));
  backward_from(trace, output_grads);
  return loss;
}

inline auto GraphNet::forward_sequence(const std::vector<std::vector<float>>& inputs_per_step)
    -> GraphTrace {
  if (nodes_.empty() || inputs_per_step.empty()) return GraphTrace{};
  const std::size_t count = nodes_.size();
  return run_sequence(inputs_per_step, std::vector<float>(count, 0.0f), /*save_state=*/false);
}

inline auto GraphNet::forward_sequence_continuing(
    const std::vector<std::vector<float>>& inputs_per_step) -> GraphTrace {
  if (nodes_.empty() || inputs_per_step.empty()) return GraphTrace{};
  const std::size_t count = nodes_.size();
  // 首次调用（或结构变了导致长度不符）从零起跑；否则接上次的末态。
  const bool stale = state_.size() != count;
  const std::vector<float> start = stale ? std::vector<float>(count, 0.0f) : state_;
  return run_sequence(inputs_per_step, start, /*save_state=*/true);
}

inline auto GraphNet::capture_state_by_label() const
    -> std::vector<std::pair<std::string, float>> {
  std::vector<std::pair<std::string, float>> snapshot{};
  snapshot.reserve(nodes_.size());
  for (const GraphNode& node : nodes_) {
    // 状态未初始化时（还没跑过）只能存节点当前值；两者语义相同（终态就写在 value 上）
    snapshot.emplace_back(node.label, node.value);
  }
  return snapshot;
}

inline auto GraphNet::restore_state_by_label(
    const std::vector<std::pair<std::string, float>>& snapshot) -> int {
  // 先把快照建成 map（label 在同一个图里唯一）
  std::map<std::string, float> saved{};
  for (const auto& [label, value] : snapshot) saved[label] = value;

  state_.assign(nodes_.size(), 0.0f);
  int matched = 0;
  for (std::size_t index = 0; index < nodes_.size(); ++index) {
    const auto it = saved.find(nodes_[index].label);
    if (it == saved.end()) continue;   // 新节点：保持 0
    state_[index] = it->second;
    nodes_[index].value = it->second;  // 同步到可视/读取面
    ++matched;
  }
  return matched;
}

inline auto GraphNet::run_sequence(const std::vector<std::vector<float>>& inputs_per_step,
                                   std::vector<float> start, bool save_state) -> GraphTrace {
  const int steps = std::max(unroll_steps_, 1);
  const std::size_t count = nodes_.size();
  GraphTrace trace{};
  trace.steps.assign(static_cast<std::size_t>(steps), std::vector<float>(count, 0.0f));
  trace.pre.assign(static_cast<std::size_t>(steps), std::vector<float>(count, 0.0f));
  const std::vector<int> inputs_index = input_nodes();

  std::vector<float> current = std::move(start);
  if (current.size() != count) current.assign(count, 0.0f);
  std::vector<float> next(count, 0.0f);
  for (int step = 0; step < steps; ++step) {
    // 本步输入：按步序号取；超过序列长度就重复最后一项（保持输入）
    const std::vector<float>& step_input =
        inputs_per_step[std::min(static_cast<std::size_t>(step), inputs_per_step.size() - 1)];
    for (int index = 0; index < node_count(); ++index) {
      const GraphNode& node = nodes_[static_cast<std::size_t>(index)];
      if (node.is_input) continue;
      float sum = node.bias;
      for (const int edge_index : incoming_[static_cast<std::size_t>(index)]) {
        const GraphEdge& edge = edges_[static_cast<std::size_t>(edge_index)];
        sum += edge.curve.eval(current[static_cast<std::size_t>(edge.from)]);
      }
      trace.pre[static_cast<std::size_t>(step)][static_cast<std::size_t>(index)] = sum;
      next[static_cast<std::size_t>(index)] = node.activation.eval(sum);
    }
    for (std::size_t position = 0; position < inputs_index.size(); ++position) {
      next[static_cast<std::size_t>(inputs_index[position])] =
          position < step_input.size() ? step_input[position] : 0.0f;
    }
    trace.steps[static_cast<std::size_t>(step)] = next;
    current.swap(next);
  }
  trace.final_delta = 0.0f;
  trace.converged = false;
  for (int index = 0; index < node_count(); ++index) {
    nodes_[static_cast<std::size_t>(index)].value = current[static_cast<std::size_t>(index)];
  }
  if (save_state) state_ = current;
  trace_ = trace;
  return trace;
}

inline auto GraphNet::accumulate_sequence(const std::vector<std::vector<float>>& inputs_per_step,
                                         const std::vector<float>& targets) -> float {
  const GraphTrace trace = forward_sequence(inputs_per_step);
  if (trace.steps.empty()) return 0.0f;
  const std::vector<int> outputs = output_nodes();
  std::vector<float> output_grads(outputs.size(), 0.0f);
  float loss = 0.0f;
  for (std::size_t position = 0; position < outputs.size(); ++position) {
    const float predicted = nodes_[static_cast<std::size_t>(outputs[position])].value;
    const float target = position < targets.size() ? targets[position] : 0.0f;
    const float difference = predicted - target;
    loss += difference * difference;
    output_grads[position] = 2.0f * difference;
  }
  loss /= static_cast<float>(std::max(outputs.size(), static_cast<std::size_t>(1)));
  backward_from(trace, output_grads);
  return loss;
}

inline void GraphNet::apply_gradients(float learning_rate) {
  for (GraphNode& node : nodes_) {
    node.activation.apply_gradients(learning_rate);
    node.activation.zero_grad();
    node.bias -= learning_rate * node.bias_grad;
    node.bias_grad = 0.0f;
  }
  for (GraphEdge& edge : edges_) {
    edge.curve.apply_gradients(learning_rate);
    edge.curve.zero_grad();
  }
}

inline void GraphNet::zero_grad() {
  for (GraphNode& node : nodes_) {
    node.activation.zero_grad();
    node.bias_grad = 0.0f;
  }
  for (GraphEdge& edge : edges_) edge.curve.zero_grad();
}

inline auto GraphNet::evaluate(const std::vector<Sample>& samples) -> Report {
  Report report{};
  if (samples.empty()) return report;
  for (const Sample& sample : samples) {
    const GraphTrace trace = forward(sample.inputs);
    const std::vector<int> outputs = output_nodes();
    float loss = 0.0f;
    int best = 0;
    float best_distance = 1e9f;
    for (std::size_t position = 0; position < outputs.size(); ++position) {
      const float predicted = nodes_[static_cast<std::size_t>(outputs[position])].value;
      const float target = position < sample.targets.size() ? sample.targets[position] : 0.0f;
      const float difference = predicted - target;
      loss += difference * difference;
      if (std::abs(difference) < best_distance) {
        best_distance = std::abs(difference);
        best = static_cast<int>(position);
      }
    }
    loss /= static_cast<float>(std::max(outputs.size(), static_cast<std::size_t>(1)));
    report.loss += loss;
    // 正确 = 取"最接近目标"的那个输出恰好是目标最大的那个（分类口径）
    int truth = 0;
    float best_target = -1e9f;
    for (std::size_t position = 0; position < outputs.size(); ++position) {
      const float target = position < sample.targets.size() ? sample.targets[position] : 0.0f;
      if (target > best_target) {
        best_target = target;
        truth = static_cast<int>(position);
      }
    }
    if (best == truth) report.accuracy += 1.0f;
  }
  report.loss /= static_cast<float>(samples.size());
  report.accuracy /= static_cast<float>(samples.size());
  return report;
}

inline auto GraphNet::parameter_count() const -> std::size_t {
  std::size_t total = 0;
  for (const GraphNode& node : nodes_) total += node.activation.knots().size() + 1;   // 控制点 + 偏置
  for (const GraphEdge& edge : edges_) total += edge.curve.knots().size();
  return total;
}

}  // namespace zhiwang
