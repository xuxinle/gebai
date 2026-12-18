#pragma once

/// 织网 · 无梯度学习器（`gradient-free learning`）
///
/// ## 为什么这个模型特别适合无梯度
///
/// 梯度下降在这个模型上有两处天然不利：
/// 1. **环让梯度有偏**——截断 BPTT 只回传 `unroll_steps` 步，环里的记忆越远越失真；
/// 2. **结构生长是离散的**——"加一个节点/加一条边"没有导数，用梯度那套根本没法搜索。
///
/// 所以这里把学习重新表述成**参数向量的搜索问题**：
/// 把网络的全部可调量（每条边的控制点、每个节点的偏置与激活控制点）摊平成**一个 float 向量**，
/// 然后用不依赖导数的算法在它上面搜。给一个参数向量就能算出整库损失——这是个纯黑箱函数。
///
/// ## 参数向量的两条硬规矩
///
/// - **顺序 = 结构**：向量按「先所有边、再所有节点」拼，每段内按索引顺序。
///   结构一变（加节点/剪边），向量长度就变，所以每次应用前都要 `sync`。
/// - **结构指纹**：`signature()` 给出（边数, 节点数, 每条边控制点数, 每节点控制点数）的摘要。
///   学习器靠它判断"我手里的解还是不是有效解"——否则会拿旧向量往新结构上套，
///   症状是"改了结构之后训练立刻变垃圾"，而不是崩。
///
/// ## 算法一览（都只用"给参数 → 得损失"这一个接口）
///
/// | 算法 | 想法 | 适合什么 |
/// |---|---|---|
/// | `evolution` | (μ+λ) 进化：保留最好的 μ 个，反复从它们变异出 λ 个子代 | 稳定、容易理解，慢 |
/// | `annealing` | 模拟退火：一次改一个参数，变好就收，变差按温度概率收 | 局部细调有效 |
/// | `random_search` | 纯随机采样（对照基线） | 判断"这个任务到底难不难" |
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "apps/zhiwang/curved.hpp"
#include "apps/zhiwang/tasks.hpp"

namespace zhiwang {

/// 参数向量的结构指纹：结构一变，之前搜到的解就作废。
struct TopologySignature {
  int nodes{0};
  int edges{0};
  int edge_knots{0};
  int node_knots{0};

  [[nodiscard]] auto operator==(const TopologySignature&) const -> bool = default;
};

/// 把网络的参数摊平成向量、再写回（无梯度学习器的唯一接口层）。
class ParameterCodec {
 public:
  [[nodiscard]] static auto signature(const GraphNet& network) -> TopologySignature {
    TopologySignature signature{};
    signature.nodes = network.node_count();
    signature.edges = network.edge_count();
    if (signature.edges > 0) {
      signature.edge_knots = network.edges().front().curve.knot_count();
    }
    if (signature.nodes > 0) {
      signature.node_knots = network.nodes().front().activation.knot_count();
    }
    return signature;
  }

  [[nodiscard]] static auto size(const GraphNet& network) -> int {
    int total = 0;
    for (const auto& edge : network.edges()) total += edge.curve.knot_count();
    for (const auto& node : network.nodes()) total += node.activation.knot_count() + 1;  // +1 偏置
    return total;
  }

  /// 网络 → 向量
  [[nodiscard]] static auto encode(const GraphNet& network) -> std::vector<float> {
    std::vector<float> values{};
    values.reserve(static_cast<std::size_t>(size(network)));
    for (const auto& edge : network.edges()) {
      for (const float knot : edge.curve.knots()) values.push_back(knot);
    }
    for (const auto& node : network.nodes()) {
      for (const float knot : node.activation.knots()) values.push_back(knot);
      values.push_back(node.bias);
    }
    return values;
  }

  /// 向量 → 网络（长度或结构不匹配则整体拒绝，绝不部分写入）
  static auto decode(GraphNet& network, const std::vector<float>& values) -> bool {
    if (static_cast<int>(values.size()) != size(network)) return false;
    std::size_t cursor = 0;
    for (auto& edge : network.edges()) {
      const int count = edge.curve.knot_count();
      for (int index = 0; index < count; ++index) {
        edge.curve.set_knot(index, values[cursor + static_cast<std::size_t>(index)]);
      }
      cursor += static_cast<std::size_t>(count);
    }
    for (auto& node : network.nodes()) {
      const int count = node.activation.knot_count();
      for (int index = 0; index < count; ++index) {
        node.activation.set_knot(index, values[cursor + static_cast<std::size_t>(index)]);
      }
      cursor += static_cast<std::size_t>(count);
      node.bias = values[cursor];
      ++cursor;
    }
    return true;
  }
};

/// 给一个参数向量，算出它在整个任务上的平均损失（黑箱目标函数）。
///
/// **不累积梯度、不调 apply_gradients**——它只做前向。这正是无梯度学习的前提。
[[nodiscard]] inline auto evaluate(GraphNet& network, const Task& task) -> float {
  if (task.sequences.empty()) return 0.0f;
  const std::vector<int> outputs = network.output_nodes();
  if (outputs.empty()) return 0.0f;
  float total = 0.0f;
  for (const Sequence& sequence : task.sequences) {
    network.forward_sequence(sequence.steps);
    float sample = 0.0f;
    for (std::size_t position = 0; position < outputs.size() && position < sequence.targets.size();
         ++position) {
      const float predicted = network.nodes()[static_cast<std::size_t>(outputs[position])].value;
      const float difference = predicted - sequence.targets[position];
      sample += difference * difference;
    }
    total += sample / static_cast<float>(std::max<std::size_t>(outputs.size(), 1));
  }
  return total / static_cast<float>(task.sequences.size());
}

/// 准确率（分类口径：输出符号 vs 目标符号）。
[[nodiscard]] inline auto accuracy(GraphNet& network, const Task& task) -> float {
  if (task.sequences.empty()) return 0.0f;
  const std::vector<int> outputs = network.output_nodes();
  if (outputs.empty()) return 0.0f;
  int correct = 0;
  for (const Sequence& sequence : task.sequences) {
    network.forward_sequence(sequence.steps);
    if (sequence.targets.empty()) continue;
    const float predicted = network.nodes()[static_cast<std::size_t>(outputs.front())].value;
    if ((predicted > 0.0f) == (sequence.targets.front() > 0.0f)) ++correct;
  }
  return static_cast<float>(correct) / static_cast<float>(task.sequences.size());
}

/// 学习器共同接口。
class Learner {
 public:
  virtual ~Learner() = default;

  /// 搜一步。返回这一步之后**当前最好**的损失。
  virtual auto step(GraphNet& network, const Task& task) -> float = 0;
  /// 当前最好参数（应用回网络用）。
  [[nodiscard]] virtual auto best() const -> const std::vector<float>& = 0;
  [[nodiscard]] virtual auto name() const -> std::string = 0;
  [[nodiscard]] virtual auto best_loss() const noexcept -> float = 0;
  /// 这一步是"变好了"还是"没变好"（界面按这个上色，能直观看到搜索在不在动）。
  [[nodiscard]] virtual auto last_accepted() const noexcept -> bool = 0;
  /// 探索强度（进化=变异步幅，退火=温度）。界面可调。
  virtual void set_sigma(float sigma) = 0;
  [[nodiscard]] virtual auto sigma() const noexcept -> float = 0;
  /// 把当前网络参数接进来当初始解。
  virtual void reset(GraphNet& network, const Task& task) = 0;

  /// 重新开始搜索（丢掉已有的解，从当前网络重新出发）。
  ///
  /// 为什么需要它：无梯度搜索很容易停在“平凡解”（网络全在 0 附近，输出恒为 0）。
  /// 一旦陷入，继续微调只会原地打转——必须能从新的起点重来。
  /// 界面上的“重启搜索”按钮就是它。
  virtual void restart(GraphNet& network, const Task& task) { reset(network, task); }
};

/// (μ+λ) 进化搜索。
///
/// 每代：从最好的 μ 个父代里随机挑，叠加高斯噪声产生 λ 个子代，
/// 然后把「父代 + 子代」按损失排序，只留最好的 μ 个。
///
/// 为什么用 (μ+λ) 而不是纯随机：纯随机在高维上是"每次从零开始"，几乎不可能变好；
/// 而保留父代再小步变异，等于自动拼出"哪一段参数不能碰"的信息——
/// 这正是无梯度方法里最便宜的结构知识来源。
class EvolutionLearner final : public Learner {
 public:
  EvolutionLearner() { reseed(0x9E3779B9U); }

  void reseed(std::uint32_t seed) {
    engine_.seed(seed);
    parents_.clear();
    best_.clear();
    best_loss_ = 0.0f;
  }

  auto name() const -> std::string override { return "进化搜索"; }

  void reset(GraphNet& network, const Task& task) override {
    best_ = ParameterCodec::encode(network);
    best_loss_ = evaluate(network, task);
    segments_ = segments_of(network);
    parents_.assign(static_cast<std::size_t>(mu_), {best_, best_loss_});
    last_accepted_ = false;
  }

  auto step(GraphNet& network, const Task& task) -> float override {
    if (parents_.empty()) reset(network, task);
    last_accepted_ = false;
    // 每代从当前父代里挑变异源（父代已按损失升序）
    for (int child = 0; child < lambda_; ++child) {
      const int pick = static_cast<int>(std::min<std::size_t>(
          parents_.size() - 1, static_cast<std::size_t>(child) % parents_.size()));
      std::vector<float> candidate = parents_[static_cast<std::size_t>(pick)].values;
      perturb(candidate, segments_);
      if (!ParameterCodec::decode(network, candidate)) continue;
      const float loss = evaluate(network, task);
      if (loss < parents_.back().loss) {
        parents_.push_back({std::move(candidate), loss});
        std::sort(parents_.begin(), parents_.end(),
                  [](const Individual& a, const Individual& b) { return a.loss < b.loss; });
        if (static_cast<int>(parents_.size()) > mu_) parents_.pop_back();
        last_accepted_ = true;
      }
    }
    if (!parents_.empty() && parents_.front().loss <= best_loss_) {
      best_ = parents_.front().values;
      best_loss_ = parents_.front().loss;
    }
    ParameterCodec::decode(network, best_);
    return best_loss_;
  }

  [[nodiscard]] auto best() const -> const std::vector<float>& override { return best_; }
  [[nodiscard]] auto best_loss() const noexcept -> float override { return best_loss_; }
  [[nodiscard]] auto last_accepted() const noexcept -> bool override { return last_accepted_; }
  void set_sigma(float sigma) override { sigma_ = std::max(sigma, 1e-5f); }
  [[nodiscard]] auto sigma() const noexcept -> float override { return sigma_; }
  [[nodiscard]] auto best_size() const noexcept -> std::size_t { return best_.size(); }
  void set_population(int mu, int lambda) {
    mu_ = std::clamp(mu, 1, 64);
    lambda_ = std::clamp(lambda, 1, 256);
  }

  /// 重新开始：把整个种群换成**随机初始解**。
  ///
  /// 不是从当前的最优解重来——那还是同一个坑。而是真的重新随机，
  /// 让这次搜索能落到另一个吸引域里。这是进化算法面对多模态损失面的标准动作。
  void restart(GraphNet& network, const Task& task) override {
    std::uniform_real_distribution<float> spread(-1.0f, 1.0f);
    std::vector<float> fresh = ParameterCodec::encode(network);
    for (auto& value : fresh) value = spread(engine_);
    ParameterCodec::decode(network, fresh);
    reset(network, task);
  }

 private:
  struct Individual {
    std::vector<float> values{};
    float loss{1e30f};
  };

  /// 变异：以「段」为单位，而不是逐个参数。
  ///
  /// ## 为何必须按段（这是无梯度方法在此模型上的关键）
  ///
  /// 实测：逐参数随机抖动时，三种算法都停在 loss≈0.64 不动，而 0.64 恰好是
  /// “输出恒为 0”时的平方误差（目标 ±0.8）。原因不是算法弱，是**维度灾难**：
  /// 要让输出跟随输入变化，必须让一大批参数**协同**改向；而逐点抖动在高维下
  /// 几乎必然整体变差，于是搜索不动地被吸到“什么都不变”的平凡解上。
  ///
  /// 按段变异把“一条边的整条曲线”当成一个动作：要么整条缩放（改强度）、
  /// 要么整条平移（改阈值）、要么只动一个控制点（改形状）。
  /// 这样一次改动就**保持曲线形状**，不会把已经学好的部分拆碎——
  /// 这是无梯度搜索里唯一便宜的结构知识。
  void perturb(std::vector<float>& values, const std::vector<int>& segments) {
    // `segments` 是**边界数组**：N 个段需要 N+1 个边界（最后一个是总长）。
    // 所以可选段号是 `[0, segments.size() - 2]`——用 `segments.size() - 1` 会让
    // 最后一次 `segments[segment + 1]` 越界读到垃圾，进而把 `end` 当成巨大下标写坏堆。
    // （实测症状：堆损坏 0xC0000374，且只在第 0 步之后才发作。）
    if (segments.size() < 2 || values.empty()) return;
    std::uniform_int_distribution<std::size_t> pick(0, segments.size() - 2);
    std::uniform_real_distribution<float> uniform(0.0f, 1.0f);
    std::normal_distribution<float> noise(0.0f, 1.0f);

    const int changes = 1 + (uniform(engine_) < 0.3f ? 1 : 0);
    for (int change = 0; change < changes; ++change) {
      const std::size_t segment = pick(engine_);
      const int begin = segments[segment];
      const int end = segments[segment + 1];
      if (end <= begin) continue;
      // 再夹一道：参数向量与段表理论上同源，但结构变了就会错位。
      const int limit = static_cast<int>(values.size());
      if (begin < 0 || end > limit) continue;
      const float mode = uniform(engine_);
      if (mode < 0.45f) {
        // 整条缩放：保持形状，只改强度
        const float scale = 1.0f + noise(engine_) * sigma_ * 4.0f;
        for (int index = begin; index < end; ++index) {
          values[static_cast<std::size_t>(index)] *= scale;
        }
      } else if (mode < 0.8f) {
        // 整条平移：上下挪（改阈值/偏置）
        const float shift = noise(engine_) * sigma_ * 2.0f;
        for (int index = begin; index < end; ++index) {
          values[static_cast<std::size_t>(index)] += shift;
        }
      } else {
        // 只改一个控制点：局部改形状（细调）
        std::uniform_int_distribution<int> knot(begin, end - 1);
        values[static_cast<std::size_t>(knot(engine_))] += noise(engine_) * sigma_ * 3.0f;
      }
    }
  }

  /// 把参数向量切成一「段」一段：每条边的曲线一段，每个节点的曲线+偏置一段。
  [[nodiscard]] static auto segments_of(const GraphNet& network) -> std::vector<int> {
    std::vector<int> segments{0};
    for (const auto& edge : network.edges()) {
      segments.push_back(segments.back() + edge.curve.knot_count());
    }
    for (const auto& node : network.nodes()) {
      segments.push_back(segments.back() + node.activation.knot_count() + 1);
    }
    return segments;
  }

  std::mt19937 engine_{};
  std::vector<Individual> parents_{};
  std::vector<int> segments_{};
  std::vector<float> best_{};
  float best_loss_{0.0f};
  float sigma_{0.12f};
  int mu_{6};
  int lambda_{12};
  bool last_accepted_{false};
};

/// 模拟退火：一次只改一个参数，变好就收，变差按 `exp(-Δ/T)` 概率收。
///
/// 与进化的分工：进化擅长**粗搜**（大范围找好区域），退火擅长**细调**
/// （在好区域里逐个参数打磨）。两者用同一个黑箱接口，可以交替使用。
class AnnealingLearner final : public Learner {
 public:
  AnnealingLearner() { reseed(0x85EBCA6BU); }

  void reseed(std::uint32_t seed) {
    engine_.seed(seed);
    best_.clear();
    best_loss_ = 0.0f;
  }

  auto name() const -> std::string override { return "模拟退火"; }

  void reset(GraphNet& network, const Task& task) override {
    best_ = ParameterCodec::encode(network);
    best_loss_ = evaluate(network, task);
    temperature_ = 0.1f;
    last_accepted_ = false;
  }

  auto step(GraphNet& network, const Task& task) -> float override {
    if (best_.empty()) reset(network, task);
    if (best_.empty()) return 0.0f;
    std::uniform_int_distribution<std::size_t> pick(0, best_.size() - 1);
    std::normal_distribution<float> noise(0.0f, 1.0f);
    const std::size_t index = pick(engine_);
    std::vector<float> candidate = best_;
    candidate[index] += noise(engine_) * sigma_;

    if (!ParameterCodec::decode(network, candidate)) {
      last_accepted_ = false;
      return best_loss_;
    }
    const float loss = evaluate(network, task);
    const float delta = loss - best_loss_;
    bool accept = delta <= 0.0f;
    if (!accept && temperature_ > 1e-6f) {
      std::uniform_real_distribution<float> uniform(0.0f, 1.0f);
      accept = uniform(engine_) < std::exp(-delta / temperature_);
    }
    if (accept) {
      best_ = std::move(candidate);
      best_loss_ = loss;
    }
    last_accepted_ = accept;
    temperature_ = std::max(temperature_ * 0.9995f, 1e-4f);
    return best_loss_;
  }

  [[nodiscard]] auto best() const -> const std::vector<float>& override { return best_; }
  [[nodiscard]] auto best_loss() const noexcept -> float override { return best_loss_; }
  [[nodiscard]] auto last_accepted() const noexcept -> bool override { return last_accepted_; }
  void set_sigma(float sigma) override { sigma_ = std::max(sigma, 1e-5f); }
  [[nodiscard]] auto sigma() const noexcept -> float override { return sigma_; }
  [[nodiscard]] auto temperature() const noexcept -> float { return temperature_; }
  [[nodiscard]] auto best_size() const noexcept -> std::size_t { return best_.size(); }

  /// 重新开始：随机初始化 + 把温度提回去。
  void restart(GraphNet& network, const Task& task) override {
    std::uniform_real_distribution<float> spread(-1.0f, 1.0f);
    std::vector<float> fresh = ParameterCodec::encode(network);
    for (auto& value : fresh) value = spread(engine_);
    ParameterCodec::decode(network, fresh);
    reset(network, task);
  }

 private:
  std::mt19937 engine_{};
  std::vector<float> best_{};
  float best_loss_{0.0f};
  float sigma_{0.15f};
  float temperature_{0.1f};
  bool last_accepted_{false};
};

/// 纯随机搜索（**对照基线**）。
///
/// 它存在的意义不是"好用"，而是回答一个关键问题：
/// 这个任务交给无梯度方法时，是"算法不够好"还是"搜索空间本身太难"。
/// 如果连它也能撞上解，那说明之前的方法只是效率低，方向没错。
class RandomSearchLearner final : public Learner {
 public:
  RandomSearchLearner() { reseed(0xC2B2AE35U); }
  void reseed(std::uint32_t seed) { engine_.seed(seed); best_.clear(); }

  auto name() const -> std::string override { return "随机搜索"; }

  void reset(GraphNet& network, const Task& task) override {
    best_ = ParameterCodec::encode(network);
    best_loss_ = evaluate(network, task);
    last_accepted_ = false;
  }

  auto step(GraphNet& network, const Task& task) -> float override {
    if (best_.empty()) reset(network, task);
    if (best_.empty()) return 0.0f;
    std::normal_distribution<float> noise(0.0f, 1.0f);
    std::vector<float> candidate = best_;
    for (auto& value : candidate) value += noise(engine_) * sigma_;
    if (!ParameterCodec::decode(network, candidate)) return best_loss_;
    const float loss = evaluate(network, task);
    last_accepted_ = loss < best_loss_;
    if (last_accepted_) {
      best_ = std::move(candidate);
      best_loss_ = loss;
    }
    return best_loss_;
  }

  [[nodiscard]] auto best() const -> const std::vector<float>& override { return best_; }
  [[nodiscard]] auto best_loss() const noexcept -> float override { return best_loss_; }
  [[nodiscard]] auto last_accepted() const noexcept -> bool override { return last_accepted_; }
  void set_sigma(float sigma) override { sigma_ = std::max(sigma, 1e-5f); }
  [[nodiscard]] auto sigma() const noexcept -> float override { return sigma_; }
  [[nodiscard]] auto best_size() const noexcept -> std::size_t { return best_.size(); }

  void restart(GraphNet& network, const Task& task) override {
    std::uniform_real_distribution<float> spread(-1.0f, 1.0f);
    std::vector<float> fresh = ParameterCodec::encode(network);
    for (auto& value : fresh) value = spread(engine_);
    ParameterCodec::decode(network, fresh);
    reset(network, task);
  }

 private:
  std::mt19937 engine_{};
  std::vector<float> best_{};
  float best_loss_{0.0f};
  float sigma_{0.3f};
  bool last_accepted_{false};
};

/// 按名字造学习器（命令行与界面共用同一张表）。
[[nodiscard]] inline auto make_learner(const std::string& name) -> std::unique_ptr<Learner> {
  if (name == "annealing") return std::make_unique<AnnealingLearner>();
  if (name == "random") return std::make_unique<RandomSearchLearner>();
  return std::make_unique<EvolutionLearner>();
}

}  // namespace zhiwang
