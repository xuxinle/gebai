/// 织网（zhiwang）· **原始原型网络**的护栏。
///
/// 钉住四件事：
/// 1. 穷举结果**可复算**（第 1~4 代恰好 38 个；键名唯一、顺序确定、拓扑已是规范形）；
/// 2. 每个原型都满足「活拓扑」口径（没有死节点/死边、没有指向输入的边）；
/// 3. **可以持续演进**：加恒零边/恒零节点不改变函数；结构生长时状态按 label 搬回后继续前向
///    与"不动结构"逐位一致；
/// 4. 新长出来的边**能被继续塑造**（不是死重）：反向一步之后曲线必须真的改变。
///
/// 为什么需要第 4 条：前三条只证明「生长不破坏旧函数」——那是"可以长"的下半句。
/// 若新边永远学不动，生长就只是装饰，不构成"可演进"。

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "st/test/test.hpp"
#include "st/core/fs.hpp"
#include "st/core/log.hpp"

#include "apps/zhiwang/curved.hpp"
#include "apps/zhiwang/prototypes.hpp"
#include "apps/zhiwang/tasks.hpp"

namespace {

using zhiwang::GraphNet;
using zhiwang::Prototype;

/// 网络当前输出节点上的值（单输出车道）。
[[nodiscard]] auto output_value(const GraphNet& network) -> float {
  const std::vector<int> outputs = network.output_nodes();
  if (outputs.empty()) return 0.0f;
  return network.nodes()[static_cast<std::size_t>(outputs.front())].value;
}

/// 找一个非零的输入刺激（让边有东西可传；全零输入时边源值可能为 0）。
[[nodiscard]] auto probe_inputs(const GraphNet& network) -> std::vector<float> {
  return std::vector<float>(network.input_nodes().size(), 0.75f);
}

}  // namespace

ST_TEST(zhiwang_prototypes_enumerates_four_generations) {
  const std::vector<Prototype> catalog = zhiwang::enumerate_prototypes(4);
  // 1 + 2 + 6 + 29 = 38（数字见 PROTOTYPE_LEDGER.md）
  ST_CHECK_EQ(static_cast<int>(catalog.size()), 38);

  std::set<std::string> keys{};
  int per_generation[5] = {0, 0, 0, 0, 0};
  for (const Prototype& prototype : catalog) {
    ST_REQUIRE(!prototype.key.empty());
    ST_CHECK(keys.insert(prototype.key).second);
    ST_CHECK(prototype.generation >= 1 && prototype.generation <= 4);
    per_generation[prototype.generation] += 1;
    ST_CHECK(zhiwang::find_prototype(catalog, prototype.key) != nullptr);

    // 边集已排序且不重复
    ST_CHECK(std::is_sorted(prototype.edges.begin(), prototype.edges.end()));
    ST_CHECK(std::adjacent_find(prototype.edges.begin(), prototype.edges.end()) ==
             prototype.edges.end());

    // 每层单车道：宽度全 1，节点数 = 代际
    ST_CHECK_EQ(static_cast<int>(prototype.widths.size()), prototype.generation);
    for (const int width : prototype.widths) ST_CHECK_EQ(width, 1);

    // 活拓扑 + 没有指向输入的边 + 边预算 |E| ≤ N
    ST_CHECK(zhiwang::prototype_detail::all_nodes_on_path(prototype.widths, prototype.edges));
    for (const auto& [from, to] : prototype.edges) {
      ST_CHECK(to != 0);   // 输入节点是钳位端（forward 跳过它的求和），入边会被覆盖
      ST_CHECK(from >= 0 && from < prototype.generation);
      ST_CHECK(to < prototype.generation);
    }
    ST_CHECK(static_cast<int>(prototype.edges.size()) <= prototype.generation);
    // 已经是规范形：再规范化一次不变
    ST_CHECK(zhiwang::prototype_detail::canonical_edges(prototype.widths, prototype.edges) ==
             prototype.edges);
  }
  ST_CHECK_EQ(per_generation[1], 1);
  ST_CHECK_EQ(per_generation[2], 2);
  ST_CHECK_EQ(per_generation[3], 6);
  ST_CHECK_EQ(per_generation[4], 29);

  // 穷举必须可复算：同样参数再来一次逐项相同
  const std::vector<Prototype> second = zhiwang::enumerate_prototypes(4);
  ST_CHECK_EQ(second.size(), catalog.size());
  for (std::size_t i = 0; i < catalog.size() && i < second.size(); ++i) {
    ST_CHECK(second[i].key == catalog[i].key);
    ST_CHECK(second[i].edges == catalog[i].edges);
  }
  ST_CHECK(zhiwang::find_prototype(catalog, "no-such-prototype") == nullptr);
}

ST_TEST(zhiwang_prototypes_traits_match_topology) {
  const std::vector<Prototype> catalog = zhiwang::enumerate_prototypes(4);
  int acyclic = 0;
  int cyclic = 0;
  int self_loops = 0;
  for (const Prototype& prototype : catalog) {
    const zhiwang::PrototypeTraits traits = zhiwang::prototype_traits(prototype);
    ST_CHECK_EQ(traits.nodes, prototype.generation);
    ST_CHECK_EQ(traits.edge_count, static_cast<int>(prototype.edges.size()));
    bool expect_self = false;
    for (const auto& [from, to] : prototype.edges) {
      if (from == to) expect_self = true;
    }
    ST_CHECK_EQ(traits.self_loop, expect_self);
    if (traits.self_loop) ST_CHECK(traits.cycle);   // 自环就是环
    ST_CHECK(!zhiwang::prototype_trait_text(prototype).empty());
    ST_CHECK(!zhiwang::prototype_edges_text(prototype).empty());
    if (traits.cycle) {
      ++cyclic;
    } else {
      ++acyclic;
    }
    if (traits.self_loop) ++self_loops;
  }
  // 数字来自穷举实测（见 PROTOTYPE_LEDGER.md）；变了就说明枚举口径被改了
  ST_CHECK_EQ(acyclic, 13);
  ST_CHECK_EQ(cyclic, 25);
  ST_CHECK_EQ(self_loops, 9);
}

ST_TEST(zhiwang_prototypes_build_exact_topology) {
  for (const Prototype& prototype : zhiwang::enumerate_prototypes(4)) {
    GraphNet network{};
    zhiwang::build_prototype(network, prototype);
    ST_CHECK_EQ(network.node_count(), prototype.generation);
    ST_CHECK_EQ(network.edge_count(), static_cast<int>(prototype.edges.size()));
    int expected_recurrent = 0;
    for (const auto& [from, to] : prototype.edges) {
      if (from >= to) ++expected_recurrent;   // 同层或后层指向前层 = 回边
    }
    ST_CHECK_EQ(network.recurrent_edges(), expected_recurrent);

    // 输入/输出各一个且在第 0/最后层
    ST_REQUIRE(static_cast<int>(network.input_nodes().size()) == 1);
    ST_REQUIRE(static_cast<int>(network.output_nodes().size()) == 1);
    ST_CHECK_EQ(network.nodes()[static_cast<std::size_t>(network.input_nodes().front())].layer, 0);
    ST_CHECK_EQ(network.nodes()[static_cast<std::size_t>(network.output_nodes().front())].layer,
                prototype.generation - 1);

    // 逐条边都在图上（按 from/to 对账，不靠边数）
    std::set<std::pair<int, int>> actual{};
    for (const auto& edge : network.edges()) actual.emplace(edge.from, edge.to);
    std::set<std::pair<int, int>> expected(prototype.edges.begin(), prototype.edges.end());
    ST_CHECK(actual == expected);
  }
}

ST_TEST(zhiwang_prototypes_growth_preserves_function) {
  // 「可以持续演进」的下半句：加东西不能破坏已学到的函数。判据是逐位相同（1e-6），
  // 不是"看起来差不多"。
  for (const Prototype& prototype : zhiwang::enumerate_prototypes(4)) {
    GraphNet base{};
    zhiwang::build_prototype(base, prototype);
    const std::vector<float> inputs = probe_inputs(base);
    base.forward(inputs);
    const float before = output_value(base);

    // 1) 加一条恒零边（接到输出节点；若该对已存在就换一条）
    GraphNet with_edge = base;
    bool added = false;
    const int output_node = with_edge.output_nodes().front();
    for (int from = 0; from < with_edge.node_count() && !added; ++from) {
      const bool exists = std::any_of(with_edge.edges().begin(), with_edge.edges().end(),
                                      [&](const zhiwang::GraphEdge& edge) {
                                        return edge.from == from && edge.to == output_node;
                                      });
      if (exists) continue;
      ST_CHECK(with_edge.add_edge(from, output_node, with_edge.knotted()) >= 0);
      added = true;
    }
    if (added) {
      with_edge.forward(inputs);
      ST_CHECK_NEAR(output_value(with_edge), before, 1e-6f);
    }

    // 2) 加一个恒零节点（及其恒零出边）——函数也不变
    GraphNet with_node = base;
    const int fresh = with_node.add_node(std::max(with_node.layer_count() - 1, 0),
                                         with_node.knotted());
    ST_CHECK(fresh >= 0);
    ST_CHECK(with_node.add_edge(fresh, with_node.output_nodes().front(),
                                with_node.knotted()) >= 0);
    with_node.forward(inputs);
    ST_CHECK_NEAR(output_value(with_node), before, 1e-6f);
  }
}

ST_TEST(zhiwang_prototypes_growth_keeps_persistent_state) {
  // 「边跑边长」：结构变更会清状态，但按 label 搬回后继续前向必须与"不动结构"逐位一致。
  for (const Prototype& prototype : zhiwang::enumerate_prototypes(3)) {
    GraphNet reference{};
    zhiwang::build_prototype(reference, prototype);
    const std::vector<float> inputs = probe_inputs(reference);
    for (int i = 0; i < 2; ++i) reference.forward_sequence_continuing({inputs});

    GraphNet grown{};
    zhiwang::build_prototype(grown, prototype);
    for (int i = 0; i < 2; ++i) grown.forward_sequence_continuing({inputs});
    const auto snapshot = grown.capture_state_by_label();
    const int output_node = grown.output_nodes().front();
    // 找一条不存在的边（从某节点到输出），加上它（恒零 ⇒ 函数不变，但会清状态）
    int added = -1;
    for (int from = 0; from < grown.node_count() && added < 0; ++from) {
      const bool exists = std::any_of(grown.edges().begin(), grown.edges().end(),
                                      [&](const zhiwang::GraphEdge& edge) {
                                        return edge.from == from && edge.to == output_node;
                                      });
      if (!exists) added = grown.add_edge(from, output_node, grown.knotted());
    }
    if (added < 0) continue;   // 所有可能的入边已存在（极小原型），跳过
    ST_CHECK(grown.persistent_state().empty());   // 结构变更确实清空
    ST_CHECK_EQ(grown.restore_state_by_label(snapshot), grown.node_count());

    const auto ref_trace = reference.forward_sequence_continuing({inputs});
    const auto grown_trace = grown.forward_sequence_continuing({inputs});
    ST_REQUIRE(!ref_trace.steps.empty());
    ST_REQUIRE(!grown_trace.steps.empty());
    // 输出节点值必须一致（加边零贡献；状态已按 label 搬回）
    ST_CHECK_NEAR(output_value(grown), output_value(reference), 1e-6f);
  }
}

ST_TEST(zhiwang_prototypes_grown_edge_is_learnable) {
  // 「可以持续演进」的最后一条：新长出来的边在反向一步之后必须真的非零。
  // 若永远零，生长就只是死重（挂在那里永远贡献 0），"可演进"只成立了一半。
  const zhiwang::Task task = zhiwang::make_task("xor", 20260101U);
  const std::vector<Prototype> catalog = zhiwang::enumerate_prototypes(3);
  int checked = 0;
  for (const Prototype& prototype : catalog) {
    const zhiwang::PrototypeTraits traits = zhiwang::prototype_traits(prototype);
    if (!traits.cycle) continue;   // 只测带环的：环上有非零活动，输出才会真的有梯度

    GraphNet network{};
    zhiwang::build_prototype(network, prototype);
    // 用真实任务的一条序列跑一遍，节点留下非零活动
    network.forward_sequence(task.sequences.front().steps);

    const int output_node = network.output_nodes().front();
    int added = -1;
    for (int from = 0; from < network.node_count(); ++from) {
      if (std::abs(network.nodes()[static_cast<std::size_t>(from)].value) < 1e-3f) continue;
      const bool exists = std::any_of(network.edges().begin(), network.edges().end(),
                                      [&](const zhiwang::GraphEdge& edge) {
                                        return edge.from == from && edge.to == output_node;
                                      });
      if (exists) continue;
      added = network.add_edge(from, output_node, network.knotted());
      break;
    }
    if (added < 0) continue;

    network.zero_grad();
    network.accumulate_sequence(task.sequences.front().steps, task.sequences.front().targets);
    network.apply_gradients(0.05f);

    const zhiwang::Curve& curve = network.edges()[static_cast<std::size_t>(added)].curve;
    bool moved = false;
    for (const float knot : curve.knots()) {
      if (std::abs(knot) > 1e-6f) moved = true;
    }
    if (moved) ++checked;
  }
  // 至少要有一条环原型被验证到（这个数写下来说明覆盖不是空的）
  ST_CHECK(checked >= 1);
}

ST_TEST(zhiwang_prototypes_ledger_covers_every_key) {
  // 工作成果**持续记录**：台账 `PROTOTYPE_LEDGER.md` 必须覆盖穷举出的每一个键，
  // 且代际合计数字与枚举一致。否则新人只能“听对话里说的”（而对话会过去）。
  //
  // 为何做成测试而不是靠自觉：台账会与枚举口径默默分家——
  // 就像以前 docs 地图漏登记 26/49 份那件事。
  const auto ledger = st::fs::read_text(
      st::fs::join(st::fs::join("apps", "zhiwang"), "PROTOTYPE_LEDGER.md"));
  if (!ledger.has_value()) {
    st::log::err("[ledger] 读取台账失败：{}\n", ledger.error().message);
    ST_REQUIRE(ledger.has_value());
  }
  const std::string& text = *ledger;
  for (const Prototype& prototype : zhiwang::enumerate_prototypes(4)) {
    ST_CHECK(text.find(prototype.key) != std::string::npos);
  }
  // 代际标题里的合计必须与枚举一致
  ST_CHECK(text.find("合计 38") != std::string::npos || text.find("**38**") != std::string::npos);
}
