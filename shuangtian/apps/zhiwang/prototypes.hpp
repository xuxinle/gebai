#pragma once

/// 织网 · **原始原型网络**（primordial prototypes）：从最基本的神经系统穷举起的基础原型。
///
/// ## 为什么是穷举，而不是再手挑一批
///
/// `structures.hpp` 的 20 个结构是**按人的直觉挑**的（宽/深/瓶颈/环…），可能漏掉
/// 小规模下本来就能长出来的形态。这里换一种生成方式：从**最少节点**开始，
/// 把"活拓扑"穷举一遍，得到一张**有代际的**原型谱系（第 N 代 = N 个节点）。
///
/// ## 枚举口径（写在代码里，随测试可验）
///
/// - **单车道**：每层 1 个节点（输入 → H1 → … → 输出），共 N 个节点 = 第 N 代；
/// - **边预算**：`|E| ≤ N`（每个节点最多一条边的预算）——"最基本"的稀疏形态；
/// - **活拓扑**：每个节点都必须落在某条「输入 → 输出」通路上（没有死节点/死边）；
/// - **输入不回指**：输入节点是钳位端（`forward` 里 `is_input` 直接跳过求和），
///   指向它的边会被覆盖，所以不枚举入边，也不枚举它的自环；
/// - 边是有向的，允许自环（同层 = 记忆）、回边（后层指向前层 = 环）、跨层跳边；
/// - 同层节点互换视为同一个原型（同构去重，按层内置换取字典序最小）。
///
/// ## "可以持续演进"的四条判据（测试逐原型验证）
///
/// 1. 加**恒零边** ⇒ 损失逐位不变（结构能长大而不破坏已学到的函数）；
/// 2. 加**恒零节点**（及其零边）⇒ 损失逐位不变；
/// 3. 结构生长时按节点 label 搬回持久状态 ⇒ 继续前向与"不动结构"逐位一致；
/// 4. 新长出的边在一步梯度之后**真的变成非零曲线** ⇒ 生长不是死重，能被继续塑造。
///
/// 四条合起来才是"可演进"：不只是静态拓扑多一种，而是它可以继续长、不打断、新部分能学。
///
/// 结果数字记在 `PROTOTYPE_LEDGER.md`（持续记录台账；测试会核对 ledger 覆盖每个键）。

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <format>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "curved.hpp"

namespace zhiwang {

/// 一个原始原型：分层宽度 + 边集（节点用全局下标 0..N-1，按层序排）。
struct Prototype {
  std::string key{};                        ///< 稳定键名：`p{代}-{序号}`（如 `p3-02`）
  int generation{1};                        ///< 代际 = 节点数 N
  std::vector<int> widths{};                ///< 每层宽度（单车道即 {1, 1, …}）
  std::vector<std::pair<int, int>> edges{}; ///< 有向边集（无序对集合，按字典序排）
};

/// 从拓扑算出来的性状（供台账/筛选，不存进 Prototype 本体，避免与边集不同步）。
struct PrototypeTraits {
  int nodes{0};
  int edge_count{0};
  bool self_loop{false};  ///< 有自环（同节点 → 同节点）
  bool cycle{false};      ///< 有有向环（含自环）
  bool skip{false};       ///< 有跨层跳边（层差 ≥ 2）
  bool back{false};       ///< 有回边（源层 > 目标层）
  bool branch{false};     ///< 有分叉（某节点入度或出度 > 1）
};

namespace prototype_detail {

/// 每一层的起始节点下标（按 widths 累加）。
[[nodiscard]] inline auto layer_offsets(const std::vector<int>& widths) -> std::vector<int> {
  std::vector<int> offsets(widths.size(), 0);
  for (std::size_t layer = 1; layer < widths.size(); ++layer) {
    offsets[layer] = offsets[layer - 1] + std::max(widths[layer - 1], 1);
  }
  return offsets;
}

[[nodiscard]] inline auto node_count_of(const std::vector<int>& widths) -> int {
  int total = 0;
  for (const int width : widths) total += std::max(width, 1);
  return total;
}

[[nodiscard]] inline auto layer_of(const std::vector<int>& widths, int node) -> int {
  const std::vector<int> offsets = layer_offsets(widths);
  for (std::size_t layer = 0; layer < widths.size(); ++layer) {
    const int start = offsets[layer];
    const int end = start + std::max(widths[layer], 1);
    if (node >= start && node < end) return static_cast<int>(layer);
  }
  return -1;
}

/// 某节点能否沿边到达（`reverse=true` 时沿反方向走）；返回可达节点数。
[[nodiscard]] inline auto reach_count(int nodes, const std::vector<std::pair<int, int>>& edges,
                                      int start, bool reverse) -> int {
  std::vector<char> seen(static_cast<std::size_t>(nodes), 0);
  std::vector<int> stack{start};
  seen[static_cast<std::size_t>(start)] = 1;
  while (!stack.empty()) {
    const int current = stack.back();
    stack.pop_back();
    for (const auto& [a, b] : edges) {
      const int from = reverse ? b : a;
      const int to = reverse ? a : b;
      if (from != current) continue;
      if (to < 0 || to >= nodes || seen[static_cast<std::size_t>(to)] != 0) continue;
      seen[static_cast<std::size_t>(to)] = 1;
      stack.push_back(to);
    }
  }
  int total = 0;
  for (const char flag : seen) total += flag != 0 ? 1 : 0;
  return total;
}

/// 活拓扑：每个节点都在某条「输入 → 输出」通路上。
///
/// 输入 = 第 0 层的全部节点，输出 = 最后一层的全部节点（本题单车道所以各 1 个）。
[[nodiscard]] inline auto all_nodes_on_path(const std::vector<int>& widths,
                                            const std::vector<std::pair<int, int>>& edges) -> bool {
  const int nodes = node_count_of(widths);
  if (nodes <= 0) return false;
  const int sources = std::max(widths.front(), 1);
  const int outputs = std::max(widths.back(), 1);
  const int last_start = layer_offsets(widths).back();
  // 正向：从每个输入节点都能流到所有节点？——要求整张图从输入集合出发可达全部节点。
  // 反向：从输出集合出发能逆流回到全部节点。
  int forward = 0;
  for (int index = 0; index < sources; ++index) {
    forward = std::max(forward, reach_count(nodes, edges, index, false));
  }
  if (forward != nodes) return false;
  int backward = 0;
  for (int index = 0; index < outputs; ++index) {
    backward = std::max(backward, reach_count(nodes, edges, last_start + index, true));
  }
  return backward == nodes;
}

/// 同层节点互换视为同一个原型：取所有层内置换里字典序最小的边集。
[[nodiscard]] inline auto canonical_edges(const std::vector<int>& widths,
                                          const std::vector<std::pair<int, int>>& edges)
    -> std::vector<std::pair<int, int>> {
  const int nodes = node_count_of(widths);
  const std::vector<int> offsets = layer_offsets(widths);
  std::vector<std::vector<int>> groups{};
  for (std::size_t layer = 1; layer + 1 < widths.size(); ++layer) {
    std::vector<int> group{};
    for (int slot = 0; slot < std::max(widths[layer], 1); ++slot) {
      group.push_back(offsets[layer] + slot);
    }
    groups.push_back(std::move(group));
  }

  std::vector<int> mapping(static_cast<std::size_t>(nodes), 0);
  for (int index = 0; index < nodes; ++index) mapping[static_cast<std::size_t>(index)] = index;
  std::vector<std::pair<int, int>> best{};
  bool have = false;

  const auto record = [&] {
    std::vector<std::pair<int, int>> mapped{};
    mapped.reserve(edges.size());
    for (const auto& [a, b] : edges) {
      mapped.emplace_back(mapping[static_cast<std::size_t>(a)], mapping[static_cast<std::size_t>(b)]);
    }
    std::sort(mapped.begin(), mapped.end());
    if (!have || mapped < best) {
      best = std::move(mapped);
      have = true;
    }
  };
  const auto recurse = [&](auto&& self, std::size_t group_index) -> void {
    if (group_index == groups.size()) {
      record();
      return;
    }
    std::vector<int> permutation = groups[group_index];
    std::sort(permutation.begin(), permutation.end());
    do {
      for (std::size_t slot = 0; slot < permutation.size(); ++slot) {
        mapping[static_cast<std::size_t>(groups[group_index][slot])] = permutation[slot];
      }
      self(self, group_index + 1);
    } while (std::next_permutation(permutation.begin(), permutation.end()));
  };
  recurse(recurse, 0);
  return best;
}

/// 有向环检测（含自环）。
[[nodiscard]] inline auto has_directed_cycle(int nodes,
                                             const std::vector<std::pair<int, int>>& edges) -> bool {
  std::vector<int> color(static_cast<std::size_t>(nodes), 0);
  const auto visit = [&](auto&& self, int node) -> bool {
    color[static_cast<std::size_t>(node)] = 1;
    for (const auto& [from, to] : edges) {
      if (from != node) continue;
      if (to < 0 || to >= nodes) continue;
      if (color[static_cast<std::size_t>(to)] == 1) return true;
      if (color[static_cast<std::size_t>(to)] == 0 && self(self, to)) return true;
    }
    color[static_cast<std::size_t>(node)] = 2;
    return false;
  };
  for (int node = 0; node < nodes; ++node) {
    if (color[static_cast<std::size_t>(node)] == 0 && visit(visit, node)) return true;
  }
  return false;
}

/// 枚举「边数 ≤ max_edges 且活拓扑」的所有边集（未去同构）。
[[nodiscard]] inline auto valid_edge_sets(const std::vector<int>& widths,
                                          const std::vector<std::pair<int, int>>& allowed,
                                          int max_edges)
    -> std::set<std::vector<std::pair<int, int>>> {
  std::set<std::vector<std::pair<int, int>>> found{};
  std::vector<std::pair<int, int>> current{};
  const auto recurse = [&](auto&& self, std::size_t start, int budget) -> void {
    if (all_nodes_on_path(widths, current)) found.insert(current);
    if (budget <= 0) return;
    for (std::size_t index = start; index < allowed.size(); ++index) {
      current.push_back(allowed[index]);
      self(self, index + 1, budget - 1);
      current.pop_back();
    }
  };
  recurse(recurse, 0, max_edges);
  return found;
}

}  // namespace prototype_detail

/// 穷举第 1..max_generation 代的全部原始原型（单车道、边预算 |E| ≤ N、活拓扑、同构去重）。
///
/// 顺序稳定：按「代际 → 边数 → 边集字典序」排列，于是同一个键在每次调用里指向同一个拓扑
/// （台账与测试可以直接按 key 对账）。
[[nodiscard]] inline auto enumerate_prototypes(int max_generation = 4) -> std::vector<Prototype> {
  std::vector<Prototype> result{};
  const int limit = std::clamp(max_generation, 1, 6);
  for (int generation = 1; generation <= limit; ++generation) {
    const std::vector<int> widths(static_cast<std::size_t>(generation), 1);
    // 允许边：目标不是输入节点（第 0 层）——输入是钳位端，入边会被 forward 跳过。
    std::vector<std::pair<int, int>> allowed{};
    for (int from = 0; from < generation; ++from) {
      for (int to = 1; to < generation; ++to) allowed.emplace_back(from, to);
    }
    std::set<std::vector<std::pair<int, int>>> unique{};
    for (const auto& edges :
         prototype_detail::valid_edge_sets(widths, allowed, generation)) {
      unique.insert(prototype_detail::canonical_edges(widths, edges));
    }
    std::vector<std::vector<std::pair<int, int>>> sorted(unique.begin(), unique.end());
    std::sort(sorted.begin(), sorted.end(),
              [](const std::vector<std::pair<int, int>>& a,
                 const std::vector<std::pair<int, int>>& b) {
                if (a.size() != b.size()) return a.size() < b.size();
                return a < b;
              });
    int index = 0;
    for (auto& edges : sorted) {
      Prototype prototype{};
      prototype.generation = generation;
      prototype.widths = widths;
      prototype.edges = std::move(edges);
      prototype.key = std::format("p{}-{:02d}", generation, index);
      ++index;
      result.push_back(std::move(prototype));
    }
  }
  return result;
}

/// 按键名找一个原型（找不到返回 nullptr）。
[[nodiscard]] inline auto find_prototype(const std::vector<Prototype>& catalog,
                                         std::string_view key) -> const Prototype* {
  for (const Prototype& prototype : catalog) {
    if (prototype.key == key) return &prototype;
  }
  return nullptr;
}

/// 从拓扑算出性状。
[[nodiscard]] inline auto prototype_traits(const Prototype& prototype) -> PrototypeTraits {
  PrototypeTraits traits{};
  traits.nodes = prototype_detail::node_count_of(prototype.widths);
  traits.edge_count = static_cast<int>(prototype.edges.size());
  std::vector<int> indegree(static_cast<std::size_t>(std::max(traits.nodes, 1)), 0);
  std::vector<int> outdegree(static_cast<std::size_t>(std::max(traits.nodes, 1)), 0);
  for (const auto& [from, to] : prototype.edges) {
    if (from == to) traits.self_loop = true;
    const int from_layer = prototype_detail::layer_of(prototype.widths, from);
    const int to_layer = prototype_detail::layer_of(prototype.widths, to);
    if (from_layer > to_layer) traits.back = true;
    if (to_layer - from_layer >= 2) traits.skip = true;
    if (from >= 0 && from < traits.nodes) outdegree[static_cast<std::size_t>(from)] += 1;
    if (to >= 0 && to < traits.nodes) indegree[static_cast<std::size_t>(to)] += 1;
  }
  for (int node = 0; node < traits.nodes; ++node) {
    if (indegree[static_cast<std::size_t>(node)] > 1 ||
        outdegree[static_cast<std::size_t>(node)] > 1) {
      traits.branch = true;
    }
  }
  traits.cycle = prototype_detail::has_directed_cycle(traits.nodes, prototype.edges);
  return traits;
}

/// 一句话性状（台账/日志用）。
[[nodiscard]] inline auto prototype_trait_text(const Prototype& prototype) -> std::string {
  const PrototypeTraits traits = prototype_traits(prototype);
  if (traits.nodes <= 1) return "单节点直通";
  std::vector<std::string_view> parts{};
  if (traits.self_loop) parts.push_back("自环");
  if (traits.back) parts.push_back("回边");
  if (traits.cycle && !traits.self_loop && !traits.back) parts.push_back("环");
  if (traits.skip) parts.push_back("跳连");
  if (traits.branch) parts.push_back("分叉");
  if (parts.empty()) return "直链";
  std::string text{};
  for (const std::string_view part : parts) {
    if (!text.empty()) text.push_back('+');
    text += part;
  }
  return text;
}

/// 边集文本（如 `0→1, 1→2`；无边为 `（无边）`）。
[[nodiscard]] inline auto prototype_edges_text(const Prototype& prototype) -> std::string {
  if (prototype.edges.empty()) return "（无边）";
  std::string text{};
  for (const auto& [from, to] : prototype.edges) {
    if (!text.empty()) text += ", ";
    text += std::format("{}→{}", from, to);
  }
  return text;
}

/// 按原型建网：节点/层/边都照 `edges` 精确还原（**不**加层间全连接）。
///
/// 新网每条边初值 = 按入度归一化并微小错开的恒等曲线（与 `build_feedforward` 同一套口径，
/// 避免同层对称不破）；展开步数默认取节点数（= 第 N 代，记忆长度随代际增长）。
inline auto build_prototype(GraphNet& network, const Prototype& prototype, int knot_count = 9)
    -> void {
  network = GraphNet{};
  const int nodes = prototype_detail::node_count_of(prototype.widths);
  if (nodes <= 0) return;

  // 单层骨架：先建出 N 个节点、0 条边，再靠改 layer/label/输入输出位把它排回分层。
  network.build_feedforward({nodes}, knot_count);
  const std::vector<int> offsets = prototype_detail::layer_offsets(prototype.widths);
  const int layers = static_cast<int>(prototype.widths.size());
  for (int layer = 0; layer < layers; ++layer) {
    for (int slot = 0; slot < std::max(prototype.widths[static_cast<std::size_t>(layer)], 1);
         ++slot) {
      const int index = offsets[static_cast<std::size_t>(layer)] + slot;
      GraphNode& node = network.nodes()[static_cast<std::size_t>(index)];
      node.layer = layer;
      node.label = std::format("N{}.{}", layer, slot);
      node.is_input = layer == 0;
      node.is_output = layer == layers - 1;
    }
  }

  std::vector<int> indegree(static_cast<std::size_t>(nodes), 0);
  for (const auto& [from, to] : prototype.edges) {
    if (to >= 0 && to < nodes) indegree[static_cast<std::size_t>(to)] += 1;
  }
  for (const auto& [from, to] : prototype.edges) {
    const int index = network.add_edge(from, to, knot_count);
    if (index < 0) continue;
    GraphEdge& edge = network.edges()[static_cast<std::size_t>(index)];
    const float damp =
        1.0f / std::sqrt(static_cast<float>(std::max(indegree[static_cast<std::size_t>(to)], 1)));
    const float skew = 1.0f + 0.12f * static_cast<float>((from * 7 + to * 13) % 5 - 2) / 2.0f;
    for (int knot = 0; knot < edge.curve.knot_count(); ++knot) {
      edge.curve.set_knot(knot, edge.curve.knot_x(knot) * damp * skew);
    }
  }
  network.set_unroll_steps(std::clamp(nodes, 1, 32));
}

}  // namespace zhiwang
