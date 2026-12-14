/// 织网（zhiwang）**二十个网络结构原型**的护栏。
///
/// 钉住四件事：
/// 1. 目录有恰好 20 个原型、键名唯一、都能找到；
/// 2. 每个原型都能按给定输入/输出通道数建出网，且 **节点/边/回边数与定义一致**；
/// 3. 原型的特性**真的落到图上**（稀疏边恒零、跳跃边跨层、环成对、细/粗曲线控制点数）；
/// 4. 改结构后的函数约束：恒零旁路不改变输出（可被剪零边剪掉）。

#include <algorithm>
#include <cstddef>
#include <set>
#include <string>
#include <vector>

#include "st/test/test.hpp"

#include "apps/zhiwang/curved.hpp"
#include "apps/zhiwang/structures.hpp"

namespace {

using zhiwang::GraphNet;
using zhiwang::Structure;

/// 按原型建网（与 main.cpp 的 build_network 同一入口）。
[[nodiscard]] auto make_from(const Structure& structure, int inputs = 2, int outputs = 1) -> GraphNet {
  GraphNet network{};
  zhiwang::build_structure(network, structure, inputs, outputs);
  return network;
}

/// 相邻层之间的边数（层间全连接部分）。
[[nodiscard]] auto adjacent_edge_count(const GraphNet& network) -> int {
  int total = 0;
  for (const auto& edge : network.edges()) {
    const int a = network.nodes()[static_cast<std::size_t>(edge.from)].layer;
    const int b = network.nodes()[static_cast<std::size_t>(edge.to)].layer;
    if (b == a + 1) ++total;
  }
  return total;
}

/// 跨层跳跃边数（层差 ≥ 2）。
[[nodiscard]] auto skip_edge_count(const GraphNet& network) -> int {
  int total = 0;
  for (const auto& edge : network.edges()) {
    const int a = network.nodes()[static_cast<std::size_t>(edge.from)].layer;
    const int b = network.nodes()[static_cast<std::size_t>(edge.to)].layer;
    if (b >= a + 2) ++total;
  }
  return total;
}

}  // namespace

ST_TEST(zhiwang_structure_catalog_has_twenty_unique_entries) {
  const auto& catalog = zhiwang::structure_catalog();
  ST_CHECK_EQ(static_cast<int>(catalog.size()), 20);
  std::set<std::string> keys{};
  for (const Structure& structure : catalog) {
    ST_CHECK(!structure.key.empty());
    ST_CHECK(!structure.title.empty());
    ST_CHECK(!structure.character.empty());
    ST_CHECK(keys.insert(structure.key).second);
    ST_REQUIRE(zhiwang::find_structure(structure.key) != nullptr);
    ST_CHECK(zhiwang::find_structure(structure.key)->title == structure.title);
  }
  ST_CHECK(zhiwang::find_structure("no-such-structure") == nullptr);
}

ST_TEST(zhiwang_structure_each_builds_with_expected_topology) {
  for (const Structure& structure : zhiwang::structure_catalog()) {
    const GraphNet network = make_from(structure, 2, 1);
    // 节点数 = 输入 + Σ隐层 + 输出
    int expected_nodes = 2 + 1;
    for (const int width : structure.hidden) expected_nodes += width;
    ST_CHECK_EQ(network.node_count(), expected_nodes);

    // 层间全连接边数（输入→隐→…→输出）；回边对的「读回」边也是向前邻层边，
    // 所以多出 recurrent_pairs 条。
    std::vector<int> widths{2};
    for (const int width : structure.hidden) widths.push_back(width);
    widths.push_back(1);
    int expected_adjacent = 0;
    for (std::size_t layer = 0; layer + 1 < widths.size(); ++layer) {
      expected_adjacent += widths[layer] * widths[layer + 1];
    }
    expected_adjacent += structure.recurrent_pairs;
    ST_CHECK_EQ(adjacent_edge_count(network), expected_adjacent);

    // 跳跃边（含恒零旁路）
    ST_CHECK_EQ(skip_edge_count(network), structure.skip_edges + structure.zero_skip_edges);

    // 回边（每对 = 1 条回边 + 1 条读回边）与配对数一致
    ST_CHECK_EQ(network.recurrent_edges(), structure.recurrent_pairs);
    int backward_total = 0;
    for (const auto& edge : network.edges()) {
      const int a = network.nodes()[static_cast<std::size_t>(edge.from)].layer;
      const int b = network.nodes()[static_cast<std::size_t>(edge.to)].layer;
      if (a >= b && edge.recurrent) ++backward_total;
    }
    ST_CHECK_EQ(backward_total, structure.recurrent_pairs);

    // 控制点数与展开步数跟原型一致
    ST_CHECK_EQ(network.knotted(), structure.knots);
    ST_CHECK_EQ(network.unroll_steps(), structure.unroll);
  }
}

ST_TEST(zhiwang_structure_features_land_on_the_graph) {
  // 稀疏：相邻层间每第 sparse_mod 条边被置零（恒零边确实存在）
  for (const Structure& structure : zhiwang::structure_catalog()) {
    if (structure.sparse_mod <= 0) continue;
    const GraphNet network = make_from(structure, 2, 1);
    int zero_adjacent = 0;
    int adjacent = 0;
    for (const auto& edge : network.edges()) {
      const int a = network.nodes()[static_cast<std::size_t>(edge.from)].layer;
      const int b = network.nodes()[static_cast<std::size_t>(edge.to)].layer;
      if (b != a + 1) continue;
      ++adjacent;
      if (edge.curve.is_dead()) ++zero_adjacent;
    }
    ST_CHECK(adjacent > 0);
    ST_CHECK(zero_adjacent > 0);
    ST_CHECK(zero_adjacent < adjacent);
  }

  // 跳跃边：残差/密集/混合 真的跨层；零旁路 的跳跃边是恒零的
  for (const Structure& structure : zhiwang::structure_catalog()) {
    if (structure.skip_edges > 0) {
      const GraphNet network = make_from(structure, 2, 1);
      int live_skips = 0;
      for (const auto& edge : network.edges()) {
        const int a = network.nodes()[static_cast<std::size_t>(edge.from)].layer;
        const int b = network.nodes()[static_cast<std::size_t>(edge.to)].layer;
        if (b >= a + 2 && !edge.curve.is_dead()) ++live_skips;
      }
      ST_CHECK(live_skips >= 1);
    }
    if (structure.zero_skip_edges > 0) {
      const GraphNet network = make_from(structure, 2, 1);
      int dead_skips = 0;
      for (const auto& edge : network.edges()) {
        const int a = network.nodes()[static_cast<std::size_t>(edge.from)].layer;
        const int b = network.nodes()[static_cast<std::size_t>(edge.to)].layer;
        if (b >= a + 2 && edge.curve.is_dead()) ++dead_skips;
      }
      ST_CHECK_EQ(dead_skips, structure.zero_skip_edges);
    }
  }

  // 环成对：回边（from.layer >= to.layer）的源在靠后层，读回边是向前边
  for (const Structure& structure : zhiwang::structure_catalog()) {
    if (structure.recurrent_pairs <= 0) continue;
    const GraphNet network = make_from(structure, 2, 1);
    int recurrent = 0;
    for (const auto& edge : network.edges()) {
      if (!edge.recurrent) continue;
      const int a = network.nodes()[static_cast<std::size_t>(edge.from)].layer;
      const int b = network.nodes()[static_cast<std::size_t>(edge.to)].layer;
      ST_CHECK(a > b);
      ++recurrent;
    }
    ST_CHECK_EQ(recurrent, structure.recurrent_pairs);
  }
}

ST_TEST(zhiwang_structure_zero_bypass_does_not_change_function) {
  // 零旁路：加上去的跳跃边曲线恒零 ⇒ 输出与无旁路基线逐位相同（可剪、不改函数）。
  const Structure* baseline = zhiwang::find_structure("residual");
  ST_REQUIRE(baseline != nullptr);
  const Structure* bypass = zhiwang::find_structure("zero-bypass");
  ST_REQUIRE(bypass != nullptr);

  GraphNet base{};
  base.build_feedforward({2, 6, 6, 1}, bypass->knots);
  base.set_unroll_steps(bypass->unroll);
  GraphNet with_bypass = make_from(*bypass, 2, 1);

  // 让两网在同一组输入下执行同一段前向（形状相同：2,6,6,1）
  ST_CHECK_EQ(with_bypass.node_count(), base.node_count());
  const std::vector<float> inputs{0.7f, -0.4f};
  const auto base_trace = base.forward(inputs);
  const auto bypass_trace = with_bypass.forward(inputs);
  (void)base_trace;
  (void)bypass_trace;
  const std::vector<int> outputs = base.output_nodes();
  for (const int index : outputs) {
    ST_CHECK(std::abs(base.nodes()[static_cast<std::size_t>(index)].value -
                      with_bypass.nodes()[static_cast<std::size_t>(index)].value) < 1e-6f);
  }

  // 恒零旁路可被剪掉（剪完边数回到基线）
  int removed = 0;
  for (int edge = with_bypass.edge_count() - 1; edge >= 0; --edge) {
    if (with_bypass.remove_dead_edge(edge)) ++removed;
  }
  ST_CHECK_EQ(removed, bypass->zero_skip_edges);
  ST_CHECK_EQ(with_bypass.edge_count(), base.edge_count());
}

ST_TEST(zhiwang_structure_variants_are_distinct) {
  // 二十个原型必须真的彼此不同：拓扑签名（节点/边/回边/控制点数/展开）不得重复。
  std::set<std::string> signatures{};
  for (const Structure& structure : zhiwang::structure_catalog()) {
    const GraphNet network = make_from(structure, 2, 1);
    const std::string signature = std::to_string(network.node_count()) + "/" +
                                  std::to_string(network.edge_count()) + "/" +
                                  std::to_string(network.recurrent_edges()) + "/" +
                                  std::to_string(network.knotted()) + "/" +
                                  std::to_string(network.unroll_steps());
    ST_CHECK(signatures.insert(signature).second);
  }
  ST_CHECK_EQ(static_cast<int>(signatures.size()), 20);
}
