/// 织网 · **离散点 + 计算子**的测试（`discrete.hpp`）。
///
/// ## 这份测试要钉住什么
///
/// 这一层存在的理由只有两条，所以测试也只钉这两条——其余的（可视化、控制面）都是外围：
///
/// 1. **无限扩展不破坏旧知识**：加概念 / 加关联之后，原有的关联强度与响应必须**逐位不变**。
///    这是旧结构（`curved.hpp`）做不到的事：它加节点会让参数向量长度变、
///    `ParameterCodec::signature` 变、旧解整体作废。这一条如果红，整层就没有意义。
/// 2. **一次观测就能立一条关联**（小样本）：`observe` 一次之后，`cause` 被激活就能带出
///    `effect`。不需要几百条样本、不需要全局搜索。
///
/// 另外钉住"计算子逐节点不同"：同一个输入喂给两个不同计算子的节点，输出必须不同——
/// 否则"节点自带计算规则"就退化成了"全局统一规则"（也就是旧结构）。

#include <cmath>
#include <string>
#include <vector>
#include <format>

#include "st/test/test.hpp"

#include "apps/zhiwang/discrete.hpp"

namespace {

using zhiwang::CombineMode;
using zhiwang::DiscreteGraph;
using zhiwang::Operator;

}  // namespace

ST_TEST(discrete_observation_creates_link_in_one_shot) {
  DiscreteGraph graph;
  const int apple = graph.add_concept("苹果");
  const int red = graph.add_concept("红色", Operator::Pass);
  graph.observe(apple, red, 1.0f);

  // 一次观测之后，「苹果」激活必须带出「红色」。
  const auto trace = graph.activate({{apple, 1.0f}}, 2);
  ST_CHECK(trace.values[static_cast<std::size_t>(red)] > 0.5f);
  ST_CHECK_EQ(static_cast<int>(graph.concept_at(red)->links.size()), 1);
  ST_CHECK_EQ(graph.concept_at(red)->links[0].evidence, 1);
}

ST_TEST(discrete_expansion_preserves_existing_links) {
  DiscreteGraph graph;
  const int apple = graph.add_concept("苹果");
  const int red = graph.add_concept("红色");
  const int sweet = graph.add_concept("甜");
  graph.observe(apple, red, 1.0f);
  graph.observe(apple, sweet, 0.8f);

  // 记下扩展前的一切
  const float red_before = graph.activate({{apple, 1.0f}}, 2).values[static_cast<std::size_t>(red)];
  const float sweet_before = graph.activate({{apple, 1.0f}}, 2).values[static_cast<std::size_t>(sweet)];
  const auto red_link_before = graph.link_of(red, apple);
  const auto sweet_link_before = graph.link_of(sweet, apple);
  ST_REQUIRE(red_link_before.has_value());
  ST_REQUIRE(sweet_link_before.has_value());
  const float red_weight_before = red_link_before->weight;
  const float sweet_weight_before = sweet_link_before->weight;

  // 扩展：加 50 个互不相关的新概念 + 给它们挂关联
  for (int i = 0; i < 50; ++i) {
    const int fresh = graph.add_concept(std::format("新概念{}", i));
    graph.observe(fresh, graph.ensure("公共下游"), 1.0f);
  }

  // 判据：旧关联**强度逐位不变**、旧响应**逐位不变**
  const auto red_link_after = graph.link_of(red, apple);
  const auto sweet_link_after = graph.link_of(sweet, apple);
  ST_REQUIRE(red_link_after.has_value());
  ST_REQUIRE(sweet_link_after.has_value());
  ST_CHECK_EQ(red_link_after->weight, red_weight_before);
  ST_CHECK_EQ(sweet_link_after->weight, sweet_weight_before);
  ST_CHECK_EQ(red_link_after->evidence, red_link_before->evidence);

  const auto trace_after = graph.activate({{apple, 1.0f}}, 2);
  ST_CHECK_EQ(trace_after.values[static_cast<std::size_t>(red)], red_before);
  ST_CHECK_EQ(trace_after.values[static_cast<std::size_t>(sweet)], sweet_before);
}

ST_TEST(discrete_expansion_is_linear_in_active_nodes) {
  // 「扩展是线性的」的**可数**判据：加 200 个**互不相连**的概念后，
  // 一次从单个输入出发的激活，被激活的节点数不应增长。
  DiscreteGraph graph;
  const int apple = graph.add_concept("苹果");
  const int red = graph.add_concept("红色");
  graph.observe(apple, red, 1.0f);
  const std::size_t fired_before = graph.activate({{apple, 1.0f}}, 2).fired.size();

  for (int i = 0; i < 200; ++i) {
    graph.add_concept(std::format("孤立{}", i));
  }
  const std::size_t fired_after = graph.activate({{apple, 1.0f}}, 2).fired.size();
  ST_CHECK_EQ(fired_after, fired_before);   // 孤立节点不参与，激活面不变
  ST_CHECK_EQ(graph.count(), 202);
}

ST_TEST(discrete_operator_differs_per_node) {
  // 同一个输入、同一组关联，两个节点用**不同计算子**，输出必须不同。
  // 这一条红就等于「计算子」没起作用（退回全局统一规则）。
  DiscreteGraph graph;
  const int source = graph.add_concept("源");
  const int as_pass = graph.add_concept("传导节点", Operator::Pass);
  const int as_threshold = graph.add_concept("阈值节点", Operator::Threshold);
  graph.concepts()[static_cast<std::size_t>(as_threshold)].threshold = 5.0f;   // 够不到
  graph.observe(source, as_pass, 1.0f);
  graph.observe(source, as_threshold, 1.0f);

  const auto trace = graph.activate({{source, 0.5f}}, 2);
  const float pass_value = trace.values[static_cast<std::size_t>(as_pass)];
  const float threshold_value = trace.values[static_cast<std::size_t>(as_threshold)];
  ST_CHECK(pass_value > 0.4f);
  ST_CHECK_EQ(threshold_value, 0.0f);   // 门限 5.0 没到，输出 0
}

ST_TEST(discrete_repeated_observation_averages_evidence) {
  // 重复观测 = 强化，但强度按证据数做增量平均（不是无脑相加）。
  DiscreteGraph graph;
  const int a = graph.add_concept("A");
  const int b = graph.add_concept("B");
  graph.observe(a, b, 1.0f);
  graph.observe(a, b, 0.0f);
  const auto link = graph.link_of(b, a);
  ST_REQUIRE(link.has_value());
  ST_CHECK_EQ(link->evidence, 2);
  ST_CHECK(std::abs(link->weight - 0.5f) < 1e-6f);   // (1.0 + 0.0) / 2
}

ST_TEST(discrete_combine_and_gate_semantics) {
  DiscreteGraph graph;
  const int a = graph.add_concept("A");
  const int b = graph.add_concept("B");
  const int both = graph.add_concept("A且B", Operator::Combine);
  graph.concepts()[static_cast<std::size_t>(both)].combine = CombineMode::Min;
  graph.observe(a, both, 1.0f);
  graph.observe(b, both, 1.0f);

  // 只有 A 亮：Min(1, 0) = 0（"A 且 B"不成立）
  auto trace = graph.activate({{a, 1.0f}}, 2);
  ST_CHECK_EQ(trace.values[static_cast<std::size_t>(both)], 0.0f);

  // A、B 都亮：Min(1, 1) = 1
  trace = graph.activate({{a, 1.0f}, {b, 1.0f}}, 2);
  ST_CHECK(trace.values[static_cast<std::size_t>(both)] > 0.9f);
}
