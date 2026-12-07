/// 织网 · **干扰测量**（`interference_test`）——对着持续学习的核心难题做基线。
///
/// ## 这份测试要量什么
///
/// `discrete.hpp` 的卖点是"加新概念不破坏旧知识"，那条性质由"学习只新增/更新局部关联"
/// **结构性保证**（见 `zhiwang_discrete_expansion_test.cpp`）。但"不覆盖"不等于
/// "不干扰"——两者是不同的失败机制：
///
/// | 失败机制 | 症状 | 本图 |
/// |---|---|---|
/// | **灾难性遗忘**（覆盖式更新） | 学新任务后旧任务准确率崩到 0 | ✅ 结构上免疫（只累加不覆盖） |
/// | **表示干扰**（同一概念承载冲突语义） | 旧知识还在，但判断变得含糊或无法归因 | ⚠ **取决于节点的计算子** |
///
/// 第二行才是当前设计与"分离 + 巩固"那条前沿方向之间的真实差距。
///
/// ## 一个实测出来的关键结论：干扰由**计算子**决定，不是由数据决定
///
/// 第一版测试假设"冲突证据会相消成 0"，实测**没有**：因为 `Pass` 计算子取的是
/// **绝对值最大的那一条**（winner-take-all），不是求和。于是：
///
/// | 计算子 | 冲突证据（+1 与 −1 同时激活） | 后果 |
/// |---|---|---|
/// | `Pass`（取最大） | 输出 +1（先到的那条赢） | **不相消**，但**无法归因**：说不出是谁赢的、几条支持它 |
/// | `Association`（求和） | 输出 0（+1 与 −1 相消） | 相消，判断直接失效 |
///
/// 两者都不是"分离"：一个被最强输入绑架、一个被平均抹平。
/// 真正的分离（HiCL 的稀疏模式正交化 / CA3 情景痕迹反演）要求**按语境分开表示**，
/// 而不是在同一标量上比大小或求和——这正是本图还缺的那一层。
///
/// ⚠ 本文件是**度量**：数字变了（改善或恶化）都应当更新这里的期望值与注释。

#include <cmath>
#include <format>
#include <string>
#include <utility>
#include <vector>

#include "st/test/test.hpp"

#include "apps/zhiwang/discrete.hpp"

namespace {

using zhiwang::DiscreteGraph;
using zhiwang::Operator;

/// 在指定计算子下测"同一概念被两个相反语境支撑"时的输出。
[[nodiscard]] auto probe_conflict(Operator op) -> float {
  DiscreteGraph graph;
  const int praise = graph.add_concept("好评", op);
  const int clean = graph.add_concept("干净");
  const int dirty = graph.add_concept("脏");
  graph.observe(clean, praise, 1.0f);    // 语境 A：正
  graph.observe(dirty, praise, -1.0f);   // 语境 B：负
  // 两个语境证据**同时**呈现
  return graph.activate({{clean, 1.0f}, {dirty, 1.0f}}, 2).values[static_cast<std::size_t>(praise)];
}

}  // namespace

ST_TEST(interference_is_operator_determined) {
  // 同一份数据、两种计算子，冲突表现完全不同——这是"节点自带计算规则"的价值，
  // 也是**为什么干扰不能靠调数据解决**：它是计算语义的后果。
  const float as_pass = probe_conflict(Operator::Pass);
  const float as_association = probe_conflict(Operator::Association);

  // `Pass` = 取绝对值最大：不相消，先激活的那条（干净，+1）赢
  ST_CHECK(as_pass > 0.9f);
  // `Association` = 求和：+1 与 −1 精确相消
  ST_CHECK(std::abs(as_association) < 0.05f);
  // 两者都不是"分离"：一个被最强输入绑架，一个被平均抹平
  ST_CHECK(std::abs(as_pass - as_association) > 0.9f);
}

ST_TEST(interference_pass_cannot_attribute_support) {
  // `Pass` 不相消，但代价是**无法归因**：k 条支撑与 1 条支撑输出**完全相同**。
  //
  // 这是"单标量节点无表示分离"的直接读数：节点只有一个数，
  // 于是"被 16 条证据支持"与"被 1 条证据支持"在输出上不可区分。
  // 真正的分离机制（稀疏模式 / 情景痕迹）要求这一点可区分。
  struct Point {
    int supports{0};
    float value{0.0f};
  };
  std::vector<Point> curve{};
  for (const int supports : {1, 4, 16}) {
    DiscreteGraph graph;
    const int target = graph.add_concept("结论");
    std::vector<std::pair<int, float>> all{};
    for (int i = 0; i < supports; ++i) {
      const int source = graph.add_concept(std::format("证据{}", i));
      graph.observe(source, target, 1.0f);
      all.emplace_back(source, 1.0f);
    }
    curve.push_back({supports, graph.activate(all, 2).values[static_cast<std::size_t>(target)]});
  }
  // 判据：输出恒为 1.0，与支撑条数**无关**（= 不可归因）。
  for (const Point& point : curve) {
    ST_CHECK(std::abs(point.value - 1.0f) < 1e-6f);
  }

  // 但**证据数**作为旁路读数仍可用（界面/控制面读的就是它）。
  DiscreteGraph graph;
  const int target = graph.add_concept("结论");
  const int a = graph.add_concept("A");
  const int b = graph.add_concept("B");
  graph.observe(a, target, 1.0f);
  graph.observe(b, target, 1.0f);
  int total_evidence = 0;
  for (const auto& link : graph.concept_at(target)->links) total_evidence += link.evidence;
  ST_CHECK_EQ(total_evidence, 2);
}

ST_TEST(interference_old_knowledge_survives_conflicting_new) {
  // 持续学习的第一道坎（灾难性遗忘）：本图**结构上免疫**——旧关联的强度与证据数
  // 不会被后续观测改动。
  //
  // ⚠ 这条测试的第一版写错了，值得记下：它先观测 `clean→praise`，然后往
  // **另一条**关联（`dirty→praise`）灌新证据，于是即使把 `observe` 改成
  // “覆盖旧值”也仍然绿——因为覆盖的永远是另一条。
  // 正确口径：新证据必须打在**同一条关联**上（这才是“同一知识被反复修正”的场景）。
  DiscreteGraph graph;
  const int praise = graph.add_concept("好评");
  const int clean = graph.add_concept("干净");
  for (int i = 0; i < 5; ++i) graph.observe(clean, praise, 1.0f);
  const auto before = graph.link_of(praise, clean);
  ST_REQUIRE(before.has_value());
  const float weight_before = before->weight;
  const int evidence_before = before->evidence;
  ST_CHECK_EQ(evidence_before, 5);

  // 后续观测**同一条关联**（强度不同：0.2）：若实现是覆盖，强度会被改成 0.2；
  // 若是有意设计的增量平均，则应为 (1.0×5 + 0.2)/6 ≈ 0.8667。
  graph.observe(clean, praise, 0.2f);

  const auto after = graph.link_of(praise, clean);
  ST_REQUIRE(after.has_value());
  // 判据：**不会被覆盖成 0.2**（若被覆盖，说明会发生灾难性遗忘）
  ST_CHECK(after->weight > 0.8f);
  // 证据数继续累加（一次观测就是一次支持）
  ST_CHECK_EQ(after->evidence, evidence_before + 1);
  // 且数值符合增量平均（而不是“保留旧值不动”）
  const float expected = (weight_before * static_cast<float>(evidence_before) + 0.2f) /
                          static_cast<float>(evidence_before + 1);
  ST_CHECK(std::abs(after->weight - expected) < 1e-6f);

  // 旧知识仍可单独召回
  ST_CHECK(graph.activate({{clean, 1.0f}}, 2).values[static_cast<std::size_t>(praise)] > 0.5f);
}
