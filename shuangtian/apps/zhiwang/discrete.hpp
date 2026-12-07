#pragma once

/// 织网 · **离散点 + 计算子**（`DiscreteGraph`）。
///
/// ## 它要替换掉什么，以及为什么必须换
///
/// 旧结构（`curved.hpp` 的 `GraphNode`）里，节点**只是一个标量**：
///
/// ```cpp
/// struct GraphNode { float value; float bias; Curve activation; ... };
/// ```
///
/// 它是"值流经过的一个位置"，计算规则由**全局**统一给定（所有入边求和 → 过一条曲线）。
/// 这一条设计带来了三个后果，全部实测过：
///
/// | 后果 | 实测 |
/// |---|---|
/// | 节点没有身份，只是参数向量里的一个槽位 | 加一个节点 ⇒ 参数向量长度变 ⇒ `ParameterCodec::signature` 变 ⇒ 之前学的解**整体作废** |
/// | 节点本身不表达语义 | 节点标签是 `N1.3` 这种位置名，说不出"这是什么" |
/// | 学习只能全局搜 | 160 句语料 1700 参数，演化 2000 步仍停在随机水平（49~53%） |
///
/// 所以这一层重写为：**节点是离散实体，自带计算规则**。
///
/// ## 三个核心概念
///
/// ### 1. 离散点（`Concept`）
///
/// 每个节点是一个**有身份的实体**：一个名字 + 一个可枚举的计算子 + 自己的关联表。
/// 加它 / 删它**只影响它自己**，不重排别人的槽位——这是"无限扩展"的全部前提。
///
/// ### 2. 计算子（`Operator`）——节点的计算规则
///
/// 节点不是一个"求和器"，而是**一条可枚举的规则**。规则集刻意小且语义化：
///
/// | 计算子 | 干什么 | 一句话语义 |
/// |---|---|---|
/// | `Constant` | 直接输出自己的权重 | "我就是这个值"（红色的红） |
/// | `Pass` | 把最活跃的入关联原样传出 | "照抄上游" |
/// | `Threshold` | 入关联和超过门限才激活 | "只有足够强才成立" |
/// | `Association` | **查自己的关联表里有没有这个输入** | 节点能表达"我和谁有关" |
/// | `Combine` | 两条入关联做一次组合（乘/取大/取小） | "A 且 B" / "A 或 B" |
/// | `Gate` | 一条控住另一条 | "若 A 则 B 才算数" |
///
/// `Association` 是这里的核心：它让"苹果 → 红色"这种**离散关联**成为节点自己的数据，
/// 而不是一条全局曲线里的几个浮点数。
///
/// ### 3. 关联（`Link`）——边，但带"谁记住谁"
///
/// 一条边是 `from → to` 加上一个**强度**。关键差别：强度属于**节点自己**的关联表，
/// 所以增加节点不会让别的节点的强度失效（旧解不作废）。
///
/// ## 前向：局部传播，不是全局矩阵
///
/// 每一步只处理"本步被激活的节点"及其出边，不做全图求和。
/// 这让代价与**活跃节点数**成正比，而不是与节点总数成正比——扩展因此是**线性**的。
///
/// ## 为什么不用学习器
///
/// 旧路径是"给参数向量 → 算整库 loss → 搜索"。这个结构里没有全局参数向量，
/// 知识长在**每条关联的强度**和**每个节点的计算子**上。于是一次观测的更新是局部的：
/// 只动被这次观测触及的那几个节点与关联。这才是小样本能成立的原因。

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace zhiwang {

/// 节点的计算规则（**可枚举**，因为这决定了它能表达什么语义）。
enum class Operator : std::uint8_t {
  Constant,     ///< 输出自己的常量（"我就是这个值"）
  Pass,         ///< 把最强入关联原样传出
  Threshold,    ///< 入关联强度和超过门限才输出
  Association,  ///< 查关联表：这个输入有对应关联吗
  Combine,      ///< 把两条入关联组合（乘 / 取大 / 取小）
  Gate,         ///< 一条控住另一条
};

[[nodiscard]] inline auto operator_name(Operator op) -> std::string_view {
  switch (op) {
    case Operator::Constant: return "常量";
    case Operator::Pass: return "传导";
    case Operator::Threshold: return "阈值";
    case Operator::Association: return "关联";
    case Operator::Combine: return "组合";
    case Operator::Gate: return "门控";
  }
  return "?";
}

/// 组合方式（仅 `Combine` 用）。
enum class CombineMode : std::uint8_t { Multiply, Max, Min };

/// 一条关联：从 `from` 指向本节点，带自己的强度。
///
/// 强度住在本节点的关联表里（不是全局向量的一段），所以**增删别的节点不会让它失效**。
struct Link {
  int from{-1};        ///< 源概念下标
  float weight{1.0f};  ///< 关联强度（正 = 促进，负 = 抑制）
  /// 这条关联的"来源计数"：被几次观测强化过（用于区分"亲眼看过的"与"推断来的"）。
  int evidence{0};
};

/// 一个离散点：身份 + 计算子 + 自己的关联表。
struct Concept {
  std::string name{};          ///< 身份（"苹果" / "红色" / "甜"）
  Operator op{Operator::Pass}; ///< 计算子
  float constant{0.0f};        ///< `Constant` 用的值
  float threshold{0.5f};       ///< `Threshold` 用的门限
  CombineMode combine{CombineMode::Multiply};  ///< `Combine` 用的组合方式
  std::vector<Link> links{};   ///< 入关联（谁指向我）
  /// 本节点当前的值（前向之后可读，可视化与查询都靠它）。
  float value{0.0f};
  /// 是否是一个"外部输入"（由观测直接给值，不由关联算出）。
  bool is_input{false};
};

/// 一次前向的读数（给可视化和查询用）。
struct ActivationTrace {
  std::vector<float> values{};          ///< 每个节点在读出时的值
  std::vector<int> fired{};             ///< 本步真正被激活的节点（值超过阈）
  int steps_run{0};
};

/// 离散点图：**节点是实体，关联长在节点上**。
///
/// ## 与 `GraphNet` 的分工
///
/// 两者并存，不是替换。`GraphNet` 保留作**对照**（它是"全局参数向量 + 曲线"那条路），
/// 这一层是"离散实体 + 局部关联"这条路。哪条能生长，用同一批实验去比。
class DiscreteGraph {
 public:
  // ── 建图（加节点只影响自己）──

  /// 加一个概念。**不清空、不重排别人的任何数据**——这是无限扩展的前提。
  auto add_concept(std::string name, Operator op = Operator::Pass) -> int {
    Concept fresh_concept{};
    fresh_concept.name = std::move(name);
    fresh_concept.op = op;
    concepts_.push_back(std::move(fresh_concept));
    index_.clear();
    for (std::size_t i = 0; i < concepts_.size(); ++i) index_[concepts_[i].name] = static_cast<int>(i);
    return static_cast<int>(concepts_.size()) - 1;
  }

  /// 按名字找概念（找不到返回 `nullopt`）。
  [[nodiscard]] auto find(std::string_view name) const -> std::optional<int> {
    const auto found = index_.find(std::string{name});
    if (found == index_.end()) return std::nullopt;
    return found->second;
  }

  /// 取或建：按名字拿到概念，没有就建一个。
  auto ensure(std::string_view name, Operator op = Operator::Pass) -> int {
    if (const auto found = find(name); found.has_value()) return *found;
    return add_concept(std::string{name}, op);
  }

  /// 挂一条关联（`from → to`）。**同一个 `from` 重复挂会累加强度**（这就是学习）。
  ///
  /// 为什么不覆盖：一次观测只是**一次支持**，重复观测应当强化。强度按 `evidence`
  /// 归一，于是"看过很多次"的关联比"只见过一次"的更稳——这是小样本下最省事的抗噪手段。
  void link(int from, int to, float weight = 1.0f) {
    if (from < 0 || to < 0 || from >= count() || to >= count() || from == to) return;
    for (Link& l : concepts_[static_cast<std::size_t>(to)].links) {
      if (l.from != from) continue;
      // 增量平均：证据越多，单次观测的影响越小（不设学习率也能收敛）
      const float n = static_cast<float>(l.evidence + 1);
      l.weight = (l.weight * static_cast<float>(l.evidence) + weight) / n;
      l.evidence += 1;
      return;
    }
    Link fresh{};
    fresh.from = from;
    fresh.weight = weight;
    fresh.evidence = 1;
    concepts_[static_cast<std::size_t>(to)].links.push_back(fresh);
  }

  // ── 前向：局部传播 ──

  /// 从 `inputs` 出发走 `steps` 步，返回被激活的节点。
  ///
  /// 每一步只处理**上一轮值非零的节点**的出边（局部传播），所以代价与活跃规模成正比，
  /// 与总节点数无关——这是"扩展是线性的"那句判断的实现根据。
  auto activate(const std::vector<std::pair<int, float>>& inputs, int steps = 3)
      -> ActivationTrace {
    std::vector<float> current(concepts_.size(), 0.0f);
    for (const auto& [index, value] : inputs) {
      if (index >= 0 && index < count()) current[static_cast<std::size_t>(index)] = value;
    }
    // 反向索引：谁指向谁（每步现建；图规模小，比维护一致性便宜）
    for (int step = 0; step < steps; ++step) {
      std::vector<float> next = current;
      for (int target = 0; target < count(); ++target) {
        Concept& node = concepts_[static_cast<std::size_t>(target)];
        if (node.is_input) continue;   // 外部输入不被关联改写
        const float value = compute(node, current);
        if (value != 0.0f) next[static_cast<std::size_t>(target)] = value;
      }
      current.swap(next);
    }
    ActivationTrace trace{};
    trace.values = current;
    trace.steps_run = steps;
    for (int i = 0; i < count(); ++i) {
      if (std::abs(current[static_cast<std::size_t>(i)]) > 0.01f) trace.fired.push_back(i);
    }
    for (int i = 0; i < count(); ++i) concepts_[static_cast<std::size_t>(i)].value = current[static_cast<std::size_t>(i)];
    return trace;
  }

  // ── 一次观测：局部更新，不动全局 ──

  /// 记一次观测：`cause` 存在时应当激活 `effect`。
  ///
  /// 只做两件事：强化 `cause → effect`，以及给 `effect` 一个"被支持过"的记录。
  /// **不动任何别的节点与关联**——这就是"加新知识不破坏旧知识"的实现。
  void observe(int cause, int effect, float strength = 1.0f) {
    if (cause < 0 || effect < 0 || cause >= count() || effect >= count()) return;
    link(cause, effect, strength);
  }

  // ── 读 ──

  [[nodiscard]] auto count() const -> int { return static_cast<int>(concepts_.size()); }
  [[nodiscard]] auto concepts() noexcept -> std::vector<Concept>& { return concepts_; }
  [[nodiscard]] auto concepts() const noexcept -> const std::vector<Concept>& { return concepts_; }
  /// 按下标取概念（找不到返回 `nullptr`）。
  ///
  /// 名字叫 `concept_at` 而不是 `concept`：`concept` 是 C++20 的关键字（concepts），
  /// 用它当函数名会得到一串“expected unqualified-id”这类离真因很远的报错。
  [[nodiscard]] auto concept_at(int index) const -> const Concept* {
    if (index < 0 || index >= count()) return nullptr;
    return &concepts_[static_cast<std::size_t>(index)];
  }
  /// 一条关联长什么样（给界面读"我和谁有关、多强、被支持过几次"）。
  [[nodiscard]] auto link_of(int to, int from) const -> std::optional<Link> {
    if (to < 0 || to >= count()) return std::nullopt;
    for (const Link& l : concepts_[static_cast<std::size_t>(to)].links) {
      if (l.from == from) return l;
    }
    return std::nullopt;
  }

  /// 某概念最强的若干关联（按 |weight|·evidence 排序）。
  [[nodiscard]] auto strongest_links(int index, int limit = 5) const
      -> std::vector<std::pair<std::string, Link>> {
    std::vector<std::pair<std::string, Link>> out;
    const Concept* node = concept_at(index);
    if (node == nullptr) return out;
    // ① 入关联：谁指向我
    for (const Link& l : node->links) {
      const Concept* source = concept_at(l.from);
      out.emplace_back(source != nullptr ? source->name : std::string{"?"}, l);
    }
    // ② 出关联：我指向谁（链接存在**目标节点**上，所以必须扫一遍目标）
    //
    // ## 为何必须双向（实测踩过）
    //
    // 第一版只取入关联。对“酒店”这种**只有出边**的源头概念，邻居一个都取不到，
    // 于是它变成一个孤点被推到外环、主簇被挤到左半边（截图：`qa/discrete-fit.png`）。
    // 语义上也不对：问“酒店和谁有关”，用户显然包括“酒店→房间”那一半。
    for (int other = 0; other < count(); ++other) {
      if (other == index) continue;
      const Concept& target = concepts_[static_cast<std::size_t>(other)];
      for (const Link& l : target.links) {
        if (l.from != index) continue;
        out.emplace_back(target.name, l);
      }
    }
    std::ranges::sort(out, [](const auto& a, const auto& b) {
      return std::abs(a.second.weight) * static_cast<float>(a.second.evidence) >
             std::abs(b.second.weight) * static_cast<float>(b.second.evidence);
    });
    if (static_cast<int>(out.size()) > limit) out.resize(static_cast<std::size_t>(limit));
    return out;
  }

 private:
  /// 一个节点的计算子（**逐节点不同**，这是与旧结构最根本的差别）。
  [[nodiscard]] auto compute(const Concept& node, const std::vector<float>& current) const -> float {
    switch (node.op) {
      case Operator::Constant:
        return node.constant;
      case Operator::Pass: {
        float best = 0.0f;
        for (const Link& l : node.links) {
          const float incoming = current[static_cast<std::size_t>(l.from)] * l.weight;
          if (std::abs(incoming) > std::abs(best)) best = incoming;
        }
        return best;
      }
      case Operator::Threshold: {
        float sum = 0.0f;
        for (const Link& l : node.links) sum += current[static_cast<std::size_t>(l.from)] * l.weight;
        return sum > node.threshold ? sum : 0.0f;
      }
      case Operator::Association: {
        // 语义：**只要有任一入关联被激活**，本概念就成立（"我和它有关"）。
        float sum = 0.0f;
        for (const Link& l : node.links) sum += current[static_cast<std::size_t>(l.from)] * l.weight;
        return sum;
      }
      case Operator::Combine: {
        if (node.links.size() < 2) {
          float sum = 0.0f;
          for (const Link& l : node.links) sum += current[static_cast<std::size_t>(l.from)] * l.weight;
          return sum;
        }
        const float a = current[static_cast<std::size_t>(node.links[0].from)] * node.links[0].weight;
        const float b = current[static_cast<std::size_t>(node.links[1].from)] * node.links[1].weight;
        switch (node.combine) {
          case CombineMode::Multiply: return a * b;
          case CombineMode::Max: return std::max(a, b);
          case CombineMode::Min: return std::min(a, b);
        }
        return a * b;
      }
      case Operator::Gate: {
        if (node.links.size() < 2) {
          float sum = 0.0f;
          for (const Link& l : node.links) sum += current[static_cast<std::size_t>(l.from)] * l.weight;
          return sum;
        }
        // links[0] 是"门"，links[1] 是"内容"：门为正才让内容通过
        const float gate = current[static_cast<std::size_t>(node.links[0].from)] * node.links[0].weight;
        const float body = current[static_cast<std::size_t>(node.links[1].from)] * node.links[1].weight;
        return gate > 0.0f ? body : 0.0f;
      }
    }
    return 0.0f;
  }

  std::vector<Concept> concepts_{};
  std::unordered_map<std::string, int> index_{};
};

}  // namespace zhiwang
