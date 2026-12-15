#pragma once

/// 任务与训练器（弯曲标量图版）。
///
/// ## 为什么任务要挑「必须靠环」的
///
/// 一个前馈网能做的任务，环参与与否看不出来。要让「支持有环图」这条能力在界面上
/// **可验证**，任务本身得依赖记忆：
///
/// | 任务 | 判据 |
/// |---|---|
/// | `parity` 奇偶校验 | 输出 = 输入里"正数个数"的奇偶。**分段读入**——每一步给一个数，网络要靠环记住"到目前为止的奇偶"，最后一步才读出 |
/// | `xor` 同号异号 | 两个输入一次性给齐，前馈就能做（对照组：说明环不是万能的） |
///
/// 判据是行为：`parity` 上展开步数太浅（记忆太短）必然学不好，`xor` 则不受影响。
/// 训练器只负责"喂样本 + 按批更新"，不判断任务难不难。

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <format>
#include <string>
#include <utility>
#include <vector>

#include "curved.hpp"

namespace zhiwang {

/// 可复现的随机源。
///
/// 为什么自己写而不接 `std::random` 用法：可视化要能重放同一条曲线，
/// 于是“同种子同数据”必须是一条硬约束（而不是“恰好都一样”）。
/// 这里用最小的 LCG：实现确定、跨编译器逐位一致（`std::uniform_*` 的分布
/// 实现在不同标准库间**不保证**逐位相同，而本应用需要跨平台可重现）。
class Rng {
 public:
  explicit Rng(std::uint32_t seed = 20260101U) : state_(seed * 2654435761U + 1U) {}

  /// `[0, 1)`。
  [[nodiscard]] auto next() -> float {
    state_ = state_ * 1664525U + 1013904223U;
    // 取高 23 位 / 2^23：float 的尾数精度内均匀
    return static_cast<float>((state_ >> 9) & 0x7FFFFFU) / 8388608.0f;
  }
  [[nodiscard]] auto uniform(float low, float high) -> float {
    return low + (high - low) * next();
  }
  /// 近似正态（Box-Muller 的一半 + 绝对值，够用于小初始值）。
  [[nodiscard]] auto normal() -> float {
    const float a = std::max(next(), 1e-7f);
    const float b = next();
    const float magnitude = std::sqrt(-2.0f * std::log(a)) * std::cos(6.28318f * b);
    return magnitude;
  }

 private:
  std::uint32_t state_{1U};
};

/// 一条训练样本。
struct Sample {
  std::vector<float> inputs{};
  std::vector<float> targets{};
  /// 只在**读出步**才有目标（其余步的损失不参与，见 `Trainer`）。
  ///
  /// 为什么要有这个位：奇偶校验的中间步“当前奇偶是多少”是一个**内部状态**，
  /// 把当它当作训练目标等于把答案逐帧嗂给网络——网络不需要记，只需把当前输入
  /// 转成当前状态就行。那样环就成了装饰（实测：加不加环、展开几步，损失完全相同）。
  /// 真正的目标任务只监督**读出步**，中间信息必须自己存在环里。
  bool supervised{true};
};

/// 一个任务：一组**序列**。
///
/// ## 为什么是“序列”而不是“一条条独立样本”
///
/// 环的价值全在“跨步传递”。如果把每一步当独立样本训练，网络每步都从零状态开始，
/// 它就**不可能**学到“把前面的结果记住”——那不是网络不行，是训练口径把环废掉了。
/// 所以任务的基本单位是序列：喂完整序列、只在读出步算损失、沿展开链反传。
struct Sequence {
  /// 每一步的输入（长度 = `unroll + 1`）。
  std::vector<std::vector<float>> steps{};
  /// 只在最后一步（读出步）才有目标。
  std::vector<float> targets{};
};

/// 一个任务：名字 + 序列集 + 是否需要环。
struct Task {
  std::string name{};
  std::string title{};
  std::string description{};
  std::vector<Sequence> sequences{};
  /// 真 = 这个任务**必须**靠环才能做对（界面据此说明“环在干什么”）。
  bool needs_recurrence{false};
  /// 每条序列的步数（= 网络应采用的展开步数）。
  int sequence_steps{0};
  int input_count{0};
  int output_count{0};
  /// 各层在界面上的标签（画在网络图下方，按层序）。
  ///
  /// 为什么放在任务上而不是视图上：标签**属于任务的语义**（"字/词/短语/句"是
  /// 四层语料任务的分级），而视图只负责画。合成任务（时序异或 / 同号异号）
  /// 留空，视图照旧回退到 `输入` / `H1` / `输出`——老行为一字不变。
  std::vector<std::string> layer_titles{};
};

/// 生成任务。`seed` 保证同种子同数据。
[[nodiscard]] inline auto make_task(const std::string& name, std::uint32_t seed) -> Task {
  Rng rng{seed};
  Task task{};
  if (name == "xor") {
    task.name = "xor";
    task.title = "同号异号";
    task.description = "两个输入，输出 = 两个数是否同号。前馈网即可做（对照组）";
    // 不装环：实测（gradient 3000 步、shape 2,6,6,1）不装环 loss=0.28129 acc=100%，
    // 装了环反而 loss=0.72250 acc=0%——环给这条 2 拍序列带来的是干扰而不是记忆。
    task.needs_recurrence = false;
    task.input_count = 2;
    task.output_count = 1;
    task.sequence_steps = 2;
    const float grid[4][2] = {{0.85f, 0.85f}, {0.85f, -0.85f}, {-0.85f, 0.85f}, {-0.85f, -0.85f}};
    for (int copy = 0; copy < 28; ++copy) {
      const auto& base = grid[copy % 4];
      Sequence sequence{};
      // 第一步给第一个数、第二步给第二个数：网络需要两步才能看完两个输入。
      // （这本身就是“双输入单标量”的表达：用时间维代替输入维。）
      sequence.steps = {{base[0] + rng.uniform(-0.08f, 0.08f), 0.9f},
                        {base[1] + rng.uniform(-0.08f, 0.08f), 0.9f}};
      const bool same = (base[0] > 0.0f) == (base[1] > 0.0f);
      sequence.targets = {same ? 0.85f : -0.85f};
      task.sequences.push_back(std::move(sequence));
    }
    return task;
  }

  // 默认：**时序异或**（必须靠环）
  //
  // ## 为什么不用奇偶校验
  //
  // 奇偶校验的 4 步奇偶组合的“正类/负类”样本各占一半，而输出只有一个标量。
  // 实测：一正一负两条序列的**梯度方向余弦 = -1.0000**（完全相反，模长相近），
  // 于是 16 条一起训练时梯度精确抵消，损失恒为 0.64（= 全输出 0 时的平方误差）。
  // 那不是模型不行（逐条训练 16/16 全学会），是**任务用单输出回归表达奇偶
  // 时本质上有冲突**：奇偶是“状态的函数”，而状态的更新规则对正例与反例的
  // 修正方向就是相反的。
  //
  // 换成时序异或：`out_t = parity(u_t ⊕ u_{t-1})`，两类样本比例均衡、
  // 且同一个局部状态既可能对应正也可能对应负（不存在全局限性），
  // 仍是“必须靠环记上一拍”。
  task.name = "temporal-xor";
  task.title = "时序异或";
  task.description =
      "依次读入一串数，每步输出 = 本步与上一步是否异号。必须靠环记住上一拍（展开步数 = 记忆长度）";
  task.needs_recurrence = true;
  task.input_count = 2;
  task.output_count = 1;
  task.sequence_steps = 5;
  // ## 任务的定义与“为什么必须靠环”
  //
  // 读入 4 个数，**输出 = 最后两个数是否异号**。
  //
  // 为何这个才是真正需要记忆的：读出步的输入是 0（没有信息），网络必须
  // 把“上一个数”与“当前数”都比出来。它不能用“把所有入边线性加起来”完成：
  // 最后一个数的符号必须与上一个数分开保留，而两者在同一个输入通道上——
  // 只能把其中一个**存在环里**。
  //
  // 为何不用奇偶校验：实测一正一负两条序列的梯度方向余弦 = -1.0000，
  // 16 条同时训练时精确抵消、loss 恒为 0.64，而逐条训是 16/16 全学会。
  // 那是任务表达有冲突（单一输出回归奇偶），不是模型缺陷。
  for (int pattern = 0; pattern < 16; ++pattern) {
    Sequence sequence{};
    for (int step = 0; step < 4; ++step) {
      const float value = ((pattern & (1 << step)) != 0) ? 0.8f : -0.8f;
      sequence.steps.push_back({value, 0.9f});
    }
    sequence.steps.push_back({0.0f, -0.9f});   // 读出步
    const bool last = (pattern & (1 << 3)) != 0;      // 第 4 个数
    const bool previous = (pattern & (1 << 2)) != 0;   // 第 3 个数
    const bool different = last != previous;
    sequence.targets = {different ? 0.8f : -0.8f};
    task.sequences.push_back(std::move(sequence));
  }

  return task;
}

/// 给网络装上**真正的环**（让“记住上一步”成为可能）。
///
/// ## 为什么不是“同层两点连一条边”
///
/// 那是本轮踩过的坑：同层两点 X 坐标相同，而前向是**同步**更新（所有节点读上
/// 一步的 `current`），于是那条边只是一条“同层连线”，**不构成任何时序回路**。
/// 判决性实测：装上与不装，奇偶校验的准确率**完全相同**（都是 0.50，即
/// “全部输出同一个值”）——环是装饰，而且没有任何报错。
///
/// ## 真正的环长什么样
///
/// 把一个**隐藏节点**的内部状态拆成两个：
/// - `src`（在下一层）接收“外部输入 + 上一时刻的状态”，是算出新状态的地方；
/// - `dst`（在上一层，靠前）是那个状态的**寄存器**。
/// 两者之间两条边：`src → dst`（写入）与 `dst → src`（下一步读回）。
/// 于是 `dst → src` 在 X 上是**向后**走（从靠后的层指回靠前的层）——这才是
/// 一个真正的时序回路，展开时才有“上一步的状态影响下一步”这回事。
inline void install_recurrence(GraphNet& network, std::uint32_t seed) {
  (void)seed;
  const int layers = network.layer_count();
  if (layers < 3) return;
  // 取两个**不同层**的隐藏节点作寄存器对。
  //
  // `src` 是较靠后的隐藏层（它算新状态），`dst` 是较靠前的（它做寄存器）。
  // 两条边：`src → dst`（向后 = 回边）与 `dst → src`（向前 = 普通边）。
  // 只要两条都在，环就成立；只装一边的话 `recurrent_edges()` 只报 1，
  // 看起来“有环”，但状态只在同一步内传递（展开几步结果都一样）。
  const int src_layer = layers - 2;   // 最后一个隐藏层（靠后）
  const int dst_layer = std::max(src_layer - 1, 0);
  int src = -1;
  int dst = -1;
  for (int index = 0; index < network.node_count(); ++index) {
    const GraphNode& node = network.nodes()[static_cast<std::size_t>(index)];
    if (node.layer == src_layer && !node.is_input && !node.is_output) src = index;
    if (node.layer == dst_layer && !node.is_input && !node.is_output) dst = index;
  }
  if (src < 0 || dst < 0 || src == dst) return;

  // 写入：src → dst（向后一层，天然就是回边）
  // 读回：dst → src（向前一层，让它参与 src 的下一次计算）
  //
  // 两条边是一对：少了任何一条，这个环就只是“同层旁路”，不会跨步传状态。
  // 实测：只装上一条时 `recurrent_edges()` 报 1，看起来“有环”，但状态只在同一步
  // 内传递，展开几步结果都一样。
  const int write_edge = network.add_edge(src, dst, network.knotted());
  const int read_edge = network.add_edge(dst, src, network.knotted());
  for (const int edge : {write_edge, read_edge}) {
    if (edge < 0) continue;
    Curve& curve = network.edges()[static_cast<std::size_t>(edge)].curve;
    for (int knot = 0; knot < curve.knot_count(); ++knot) {
      curve.set_knot(knot, curve.knot_x(knot) * 0.85f);
    }
  }
}

/// 训练器：按批喂样本、按步更新。
///
/// 与矩阵版的差别：这里**没有"批大小"这个概念的必要性**（一条样本就要展开
/// `unroll` 步做一次 BPTT，代价已经不低）；但仍然按"每步一条样本 + 梯度累积
/// `accumulate_count` 条后更新"来做，理由与矩阵版相同：批越小损失噪声越大，
/// 曲线会抖得看不出趋势。
class Trainer {
 public:
  Trainer() = default;

  void attach(GraphNet* network, Task task) {
    network_ = network;
    task_ = std::move(task);
    step_ = 0;
    cursor_ = 0;
    // 梯度累积计数也是“一次训练会话”的状态：不归零就会跨 attach 泄漏，
    // 使同一串操作（reset → step 4 ×2）在第二次恰好凑够 accumulate_count 而提前
    // 应用梯度——复跑结果不可复现（实测：两面值交替 2.523068 / 2.676312）。
    accumulated_ = 0;
    loss_history_.clear();
    last_loss_ = 0.0f;
    last_accuracy_ = 0.0f;
  }

  [[nodiscard]] auto task() const -> const Task& { return task_; }
  void set_learning_rate(float value) { learning_rate_ = value; }
  [[nodiscard]] auto learning_rate() const noexcept -> float { return learning_rate_; }
  void set_paused(bool paused) { paused_ = paused; }
  [[nodiscard]] auto paused() const noexcept -> bool { return paused_; }
  void set_accumulate_count(int count) { accumulate_count_ = std::clamp(count, 1, 64); }
  [[nodiscard]] auto step() const noexcept -> std::uint64_t { return step_; }
  [[nodiscard]] auto last_loss() const noexcept -> float { return last_loss_; }
  [[nodiscard]] auto last_accuracy() const noexcept -> float { return last_accuracy_; }
  [[nodiscard]] auto loss_history() const -> const std::vector<double>& { return loss_history_; }

  /// 跑一步（一条**序列**；累积够了才更新参数）。返回 false = 没有数据。
  auto step_once() -> bool {
    if (network_ == nullptr || task_.sequences.empty()) return false;
    const std::size_t total = task_.sequences.size();
    const Sequence& sequence = task_.sequences[cursor_ % total];
    last_loss_ = network_->accumulate_sequence(sequence.steps, sequence.targets);
    // 这条序列对不对（分类口径：输出符号 vs 目标符号）
    const std::vector<int> outputs = network_->output_nodes();
    if (!outputs.empty()) {
      const float predicted = network_->nodes()[static_cast<std::size_t>(outputs.front())].value;
      const bool truth = !sequence.targets.empty() && sequence.targets.front() > 0.0f;
      const bool answer = predicted > 0.0f;
      last_accuracy_ = truth == answer ? 1.0f : 0.0f;
    }

    ++cursor_;
    ++accumulated_;
    if (accumulated_ >= accumulate_count_) {
      network_->apply_gradients(learning_rate_ / static_cast<float>(accumulate_count_));
      accumulated_ = 0;
    }
    ++step_;
    if (step_ % 4 == 0 || loss_history_.empty()) {
      loss_history_.push_back(static_cast<double>(last_loss_));
      if (loss_history_.size() > 240) loss_history_.erase(loss_history_.begin());
    }
    return true;
  }

  /// 整库指标（状态栏用）。
  void refresh_metrics() {
    if (network_ == nullptr || task_.sequences.empty()) return;
    float loss = 0.0f;
    int correct = 0;
    const std::vector<int> outputs = network_->output_nodes();
    for (const Sequence& sequence : task_.sequences) {
      const GraphTrace trace = network_->forward_sequence(sequence.steps);
      (void)trace;
      if (outputs.empty() || sequence.targets.empty()) continue;
      const float predicted = network_->nodes()[static_cast<std::size_t>(outputs.front())].value;
      const float target = sequence.targets.front();
      const float difference = predicted - target;
      loss += difference * difference;
      if ((predicted > 0.0f) == (target > 0.0f)) ++correct;
    }
    last_loss_ = loss / static_cast<float>(task_.sequences.size());
    last_accuracy_ = static_cast<float>(correct) / static_cast<float>(task_.sequences.size());
  }

  /// 无梯度学习器直接给指标（它自己维护 best loss，不走梯度那套历史）。
  void set_metrics_from_learner(float loss, float accuracy_value) {
    last_loss_ = loss;
    last_accuracy_ = accuracy_value;
    loss_history_.push_back(static_cast<double>(loss));
    if (loss_history_.size() > 240) loss_history_.erase(loss_history_.begin());
  }

  /// 无梯度模式下由宿主推进步数计数（不经过 step_once，因为它里面会累积梯度）。
  void bump_step() { ++step_; }

 private:
  GraphNet* network_{nullptr};
  Task task_{};
  std::uint64_t step_{0};
  std::size_t cursor_{0};
  int accumulated_{0};
  int accumulate_count_{8};
  float learning_rate_{0.05f};
  float last_loss_{0.0f};
  float last_accuracy_{0.0f};
  bool paused_{false};
  std::vector<double> loss_history_{};
};

}  // namespace zhiwang
