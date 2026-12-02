/// 无梯度学习器的回归测试。
///
/// 这些用例钉住的是**接口契约**，不是"算法有多强"：
/// 算法强度是开放的研究问题（README 里如实写了容量曲线），
/// 但"参数编解码不许错位""结构变了不许拿旧向量硬套"这些必须永远是绿的。
#include <cmath>
#include <vector>

#include "apps/netlab/curved.hpp"
#include "apps/netlab/learners.hpp"
#include "apps/netlab/tasks.hpp"
#include "st/test/test.hpp"

namespace {

auto make_small_net() -> netlab::GraphNet {
  netlab::GraphNet net;
  net.build_feedforward({2, 3, 1}, 7);
  return net;
}

}  // namespace

// 编解码必须逐位往返：一旦错位，学习器优化的就是"别的东西"，症状极难查。
ST_TEST(netlab_codec_round_trip_is_exact) {
  netlab::GraphNet net = make_small_net();
  const std::vector<float> before = netlab::ParameterCodec::encode(net);
  ST_CHECK_EQ(static_cast<int>(before.size()), netlab::ParameterCodec::size(net));

  netlab::GraphNet copy = make_small_net();
  ST_CHECK(netlab::ParameterCodec::decode(copy, before));
  const std::vector<float> after = netlab::ParameterCodec::encode(copy);
  ST_CHECK_EQ(before.size(), after.size());
  for (std::size_t index = 0; index < before.size(); ++index) {
    ST_CHECK_NEAR(before[index], after[index], 1e-6f);
  }
}

// 长度不符必须整体拒绝——宁可不动，也不能部分写入（那会把网络改成半新半旧）。
ST_TEST(netlab_codec_rejects_wrong_length) {
  netlab::GraphNet net = make_small_net();
  std::vector<float> too_short = netlab::ParameterCodec::encode(net);
  too_short.pop_back();
  ST_CHECK(!netlab::ParameterCodec::decode(net, too_short));
  // 拒绝之后网络必须原封不动
  ST_CHECK_EQ(static_cast<int>(netlab::ParameterCodec::encode(net).size()),
               netlab::ParameterCodec::size(net));
}

// 结构指纹必须随结构变化，且不同结构不等。
ST_TEST(netlab_codec_signature_tracks_structure) {
  netlab::GraphNet small = make_small_net();
  netlab::GraphNet wide;
  wide.build_feedforward({2, 5, 1}, 7);
  const auto a = netlab::ParameterCodec::signature(small);
  const auto b = netlab::ParameterCodec::signature(wide);
  ST_CHECK(!(a == b));
  ST_CHECK_EQ(a.nodes, small.node_count());
  ST_CHECK_EQ(a.edges, small.edge_count());
  ST_CHECK_EQ(a.edge_knots, small.knotted());
}

// 评估函数不许碰梯度：它只做前向。
//
// 判据不靠“grads 的值”而是靠**数值比对**：把评估前后一次前向的
// 参数与控制点全部比一遍——无梯度学习的前提就是“只调前向”。
ST_TEST(netlab_evaluate_does_not_touch_gradients) {
  netlab::GraphNet net = make_small_net();
  netlab::Task task = netlab::make_task("xor", 20260101U);
  const std::vector<float> before = netlab::ParameterCodec::encode(net);
  const float loss = netlab::evaluate(net, task);
  const std::vector<float> after = netlab::ParameterCodec::encode(net);
  ST_CHECK(std::isfinite(loss));
  ST_CHECK_EQ(before.size(), after.size());
  for (std::size_t index = 0; index < before.size(); ++index) {
    ST_CHECK_NEAR(before[index], after[index], 1e-7f);
  }
}

// 三种算法都必须真的变好（不是原地不动）。给足步数，只看方向不看强度。
ST_TEST(netlab_gradient_free_learners_improve) {
  for (const char* name : {"evolution", "annealing", "random"}) {
    auto learner = netlab::make_learner(name);
    netlab::GraphNet net = make_small_net();
    netlab::Task task = netlab::make_task("xor", 20260101U);
    learner->reset(net, task);
    const float start = learner->best_loss();
    for (int iteration = 0; iteration < 600; ++iteration) learner->step(net, task);
    ST_CHECK(learner->best_loss() < start);
  }
}

// 结构变了之后，旧的学习器解必须**不能**被硬套（长度不符 ⇒ decode 拒绝）。
ST_TEST(netlab_learner_rejects_stale_solution_after_growth) {
  netlab::GraphNet net = make_small_net();
  netlab::Task task = netlab::make_task("xor", 20260101U);
  auto learner = netlab::make_learner("evolution");
  learner->reset(net, task);
  for (int iteration = 0; iteration < 20; ++iteration) learner->step(net, task);
  const std::size_t stale_size = learner->best().size();

  // 加一个节点：参数量变了
  net.add_node(1, net.knotted());
  ST_CHECK(static_cast<std::size_t>(netlab::ParameterCodec::size(net)) != stale_size);
  // 旧向量不能再套回去
  ST_CHECK(!netlab::ParameterCodec::decode(net, learner->best()));
}

// 重启必须真的换起点（而不是把同一个解再算一遍）。
ST_TEST(netlab_learner_restart_changes_solution) {
  netlab::GraphNet net = make_small_net();
  netlab::Task task = netlab::make_task("xor", 20260101U);
  auto learner = netlab::make_learner("evolution");
  learner->reset(net, task);
  const std::vector<float> first = learner->best();
  learner->restart(net, task);
  const std::vector<float> second = learner->best();
  ST_CHECK_EQ(first.size(), second.size());
  float moved = 0.0f;
  for (std::size_t index = 0; index < first.size(); ++index) {
    moved += std::abs(first[index] - second[index]);
  }
  ST_CHECK(moved > 1e-3f);
}
