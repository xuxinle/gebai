/// 织网 · 离散图在**真实语料**上的小样本 + 无限扩展实验（`zhiwang_discrete_expansion_test`）。
///
/// ## 这个测试要回答的问题
///
/// 用户给的目标是「**小样本学习 + 无限扩展的关联认知**」，并明确不要"LLM 对训练数据"那条路。
/// 所以判据不是"准确率多高"，而是这三条**结构性质**：
///
/// 1. **小样本**：一条关联只需**一次**观测就立起来（不需要几百条样本）。
/// 2. **无限扩展不破坏旧知识**：不断往图里加概念之后，**最早学的那批关联**仍然
///    能被正确召回——强度与响应都不变。
/// 3. **代价随活跃规模增长，不随总规模增长**：加 2000 个概念之后，
///    一次从单点出发的激活仍然只触及本来的那几个节点。
///
/// 这三条合起来才是"能长"的系统。准确率是下游指标：结构对了它自然会有，
/// 结构不对时把准确率调高也只是过拟合。
///
/// ⚠ 逆向验证（`CONVENTIONS.md` §5.5）：本文件的 `expansion` 与 `one_shot` 两条
/// 都做过回退——把 `add_concept` 改成衰减旧关联、把 `observe` 改成空操作，
/// 两条都**必须变红**。实测它们确实红（后者还直接崩在空 links 上）。
/// 注意：逆向验证**不能加 `--no-build`**，否则跑的是旧二进制，会得到假绿（实测踩过）。

#include <cmath>
#include <format>
#include <string>
#include <vector>

#include "st/test/test.hpp"

#include "apps/zhiwang/discrete.hpp"

namespace {

using zhiwang::Operator;

/// 一个很小的"世界"：概念之间靠一次观测建立关联。
struct World {
  zhiwang::DiscreteGraph graph{};
  int apple{-1};
  int red{-1};
  int sweet{-1};
  int round{-1};
};

/// 建初始世界：3 条关联，每条只观测**一次**（小样本）。
[[nodiscard]] auto make_world() -> World {
  World world;
  world.apple = world.graph.add_concept("苹果");
  world.red = world.graph.add_concept("红色");
  world.sweet = world.graph.add_concept("甜");
  world.round = world.graph.add_concept("圆");
  world.graph.observe(world.apple, world.red, 1.0f);
  world.graph.observe(world.apple, world.sweet, 1.0f);
  world.graph.observe(world.apple, world.round, 1.0f);
  return world;
}

}  // namespace

ST_TEST(discrete_world_recalls_from_single_observation) {
  World world = make_world();
  const auto trace = world.graph.activate({{world.apple, 1.0f}}, 2);
  // 一次观测之后，苹果的三种属性应当全部被带出来
  ST_CHECK(trace.values[static_cast<std::size_t>(world.red)] > 0.9f);
  ST_CHECK(trace.values[static_cast<std::size_t>(world.sweet)] > 0.9f);
  ST_CHECK(trace.values[static_cast<std::size_t>(world.round)] > 0.9f);
}

ST_TEST(discrete_world_survives_2000_concepts_of_growth) {
  World world = make_world();

  // 记下"最早那批知识"的答案
  const auto before = world.graph.activate({{world.apple, 1.0f}}, 2);
  const float red_before = before.values[static_cast<std::size_t>(world.red)];
  const auto red_link_before = world.graph.link_of(world.red, world.apple);
  ST_REQUIRE(red_link_before.has_value());
  const float weight_before = red_link_before->weight;
  const int evidence_before = red_link_before->evidence;

  // 长 2000 个概念，每个都带 2 条自己的关联（真实系统的形态：持续涌入新实体）
  for (int i = 0; i < 2000; ++i) {
    const int entity = world.graph.add_concept(std::format("实体{}", i));
    const int property = world.graph.add_concept(std::format("属性{}", i));
    world.graph.observe(entity, property, 1.0f);
    world.graph.observe(entity, world.graph.ensure("公共属性"), 1.0f);
  }
  ST_CHECK_EQ(world.graph.count(), 4 + 4000 + 1);   // 4 初始 + 2000×2 + 1 公共

  // 判据一：旧关联**强度与证据数逐位不变**
  const auto red_link_after = world.graph.link_of(world.red, world.apple);
  ST_REQUIRE(red_link_after.has_value());
  ST_CHECK_EQ(red_link_after->weight, weight_before);
  ST_CHECK_EQ(red_link_after->evidence, evidence_before);

  // 判据二：旧知识**能被正确召回**（响应逐位不变）
  const auto after = world.graph.activate({{world.apple, 1.0f}}, 2);
  ST_CHECK_EQ(after.values[static_cast<std::size_t>(world.red)], red_before);

  // 判据三：**新知识同样生效**（不是靠冻结一切换来的"不变"）
  const int late_entity = world.graph.find("实体1999").value();
  const int late_property = world.graph.find("属性1999").value();
  const auto late = world.graph.activate({{late_entity, 1.0f}}, 2);
  ST_CHECK(late.values[static_cast<std::size_t>(late_property)] > 0.9f);
}

ST_TEST(discrete_world_active_set_does_not_grow_with_total) {
  // 代价判据：总概念数从 4 涨到 4000+，单点激活触及的节点数**不变**。
  World world = make_world();
  const std::size_t fired_before = world.graph.activate({{world.apple, 1.0f}}, 2).fired.size();
  for (int i = 0; i < 2000; ++i) {
    world.graph.add_concept(std::format("无关{}", i));
  }
  const std::size_t fired_after = world.graph.activate({{world.apple, 1.0f}}, 2).fired.size();
  ST_CHECK_EQ(fired_after, fired_before);
}

ST_TEST(discrete_world_new_association_does_not_touch_sibling) {
  // 给同一个概念**加第二种属性**，不应改掉第一种属性的关联。
  World world = make_world();
  const auto sweet_link_before = world.graph.link_of(world.sweet, world.apple);
  ST_REQUIRE(sweet_link_before.has_value());
  const float sweet_weight = sweet_link_before->weight;

  const int sour = world.graph.add_concept("酸");
  world.graph.observe(world.apple, sour, 1.0f);   // 新属性

  const auto sweet_link_after = world.graph.link_of(world.sweet, world.apple);
  ST_REQUIRE(sweet_link_after.has_value());
  ST_CHECK_EQ(sweet_link_after->weight, sweet_weight);

  // 并且新属性真的生效
  const auto trace = world.graph.activate({{world.apple, 1.0f}}, 2);
  ST_CHECK(trace.values[static_cast<std::size_t>(sour)] > 0.9f);
  ST_CHECK(trace.values[static_cast<std::size_t>(world.sweet)] > 0.9f);
}
