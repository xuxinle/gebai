/// 织网（zhiwang）的**弯曲标量图**测试。
///
/// ## 这份测试要钉住的三件事
///
/// 1. **曲线与导数的口径一致**（解析梯度 = 中心差分）。曲线是这个模型的全部
///    表达能力，它的导数写错的话，网络会"看起来在训练"但学不会——那种失败
///    在界面上只是"曲线抖得没规律"。
/// 2. **环真的能承载记忆**。有环图的价值全在这里：如果展开步数不影响结果，
///    那它就是个伪装成图的前馈网（而"支持有环图"这句话就成了空话）。
///    判据是行为：同一个输入、不同展开步数，输出必须不同。
/// 3. **加边/加节点严格不改变函数**。这是"结构会变"能成立的前提：
///    新增的边曲线恒零 ⇒ 贡献恒零。判据是逐位相同（1e-7）。
///
/// ## 数值梯度容差
///
/// 用 `float` 中心差分，相对误差阈值 `2e-2`。折线在**控制点处不可导**，
/// 探针输入特意避开整数刻度的交界（否则差分跨过拐点会得到"两侧斜率平均"，
/// 与实现的单侧斜率不同——那是方法本身的歧义，不是实现错）。

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "st/test/test.hpp"

#include "apps/zhiwang/curved.hpp"

namespace {

using zhiwang::Curve;
using zhiwang::GraphNet;

/// 相对误差（分母取两者较大者与 1 的较大值，避免全零附近爆炸）。
[[nodiscard]] auto relative_error(float computed, float numeric) -> float {
  const float scale = std::max({std::abs(computed), std::abs(numeric), 1e-3f});
  return std::abs(computed - numeric) / scale;
}

/// 一条含义明确的曲线：在 [-2,2] 上 `y ≈ 0.5x`，再在末端压平（饱和）。
[[nodiscard]] auto make_shaped_curve() -> Curve {
  Curve curve{-2.0f, 2.0f, 7};
  for (int knot = 0; knot < 7; ++knot) {
    const float x = curve.knot_x(knot);
    // 带拐点的形状：中间线性、两端压平（这样的曲线最能暴露导数实现的错）
    curve.set_knot(knot, 0.5f * std::tanh(x));
  }
  return curve;
}

}  // namespace

// ── 曲线本体 ──

ST_TEST(zhiwang_curve_interpolates_knots) {
  Curve curve{-1.0f, 1.0f, 5};
  for (int knot = 0; knot < 5; ++knot) curve.set_knot(knot, static_cast<float>(knot));
  // 控制点上必须精确命中
  for (int knot = 0; knot < 5; ++knot) {
    ST_CHECK(std::abs(curve.eval(curve.knot_x(knot)) - static_cast<float>(knot)) < 1e-6f);
  }
  // 段内线性插值：`x = 0.25` 落在 knot2(0.0→值2) 与 knot3(0.5→值3) 之间，
  // 位置 t = 0.5 ⇒ 值 2.5。
  //
  // 这个预期曾写错成 0.5（把“控制点序号”当成了“横坐标”）：
  // 5 个控制点在 [-1,1] 上等距，横坐标是 -1/-0.5/0/0.5/1，
  // 而赋予的值是 0/1/2/3/4。两套编号混淆就会得出一个恰好很“像对”的错数。
  const float mid = curve.eval(0.25f);
  ST_CHECK(std::abs(mid - 2.5f) < 1e-5f);
  // 域外夹到端点值（饱和）
  ST_CHECK(std::abs(curve.eval(-99.0f) - 0.0f) < 1e-6f);
  ST_CHECK(std::abs(curve.eval(99.0f) - 4.0f) < 1e-6f);
  // 域外斜率必须为 0：这正是"饱和"的数学表述
  ST_CHECK(curve.slope(-99.0f) == 0.0f);
}

ST_TEST(zhiwang_curve_slope_matches_numeric) {
  const Curve curve = make_shaped_curve();
  constexpr float kEpsilon = 1e-3f;
  // 探针避开控制点（那里不可导）：取段中点
  for (int segment = 0; segment + 1 < curve.knot_count(); ++segment) {
    const float x = (curve.knot_x(segment) + curve.knot_x(segment + 1)) * 0.5f;
    const float numeric =
        (curve.eval(x + kEpsilon) - curve.eval(x - kEpsilon)) / (2.0f * kEpsilon);
    ST_CHECK(relative_error(curve.slope(x), numeric) < 2e-2f);
  }
}

ST_TEST(zhiwang_curve_scatter_grad_matches_numeric) {
  // 控制点的解析梯度必须与"扰动该控制点"的数值梯度一致
  Curve curve = make_shaped_curve();
  constexpr float kEpsilon = 5e-3f;
  for (int knot = 0; knot < curve.knot_count(); ++knot) {
    const float x = (curve.knot_x(knot) + curve.knot_x(knot + 1 < curve.knot_count() ? knot + 1
                                                                                     : knot)) *
                    0.5f;
    // 解析：在该点散射一份上游梯度，读回该控制点的累加值
    curve.zero_grad();
    curve.scatter_grad(x, 1.0f);
    const float analytic = curve.grads()[static_cast<std::size_t>(knot)];

    // 数值：直接扰动控制点看 eval 的变化
    Curve probe = make_shaped_curve();
    const float original = probe.knots()[static_cast<std::size_t>(knot)];
    probe.set_knot(knot, original + kEpsilon);
    const float high = probe.eval(x);
    probe.set_knot(knot, original - kEpsilon);
    const float low = probe.eval(x);
    const float numeric = (high - low) / (2.0f * kEpsilon);
    ST_CHECK(relative_error(analytic, numeric) < 2e-2f);
  }
}

// ── 图前向 ──

ST_TEST(zhiwang_graph_forward_is_deterministic) {
  GraphNet net{};
  net.build_feedforward({2, 3, 1}, 7);
  const auto first = net.forward({0.4f, -0.7f});
  const float before = net.nodes()[net.node_count() - 1].value;
  const auto second = net.forward({0.4f, -0.7f});
  ST_CHECK(std::abs(net.nodes()[net.node_count() - 1].value - before) < 1e-7f);
  ST_REQUIRE(!second.steps.empty());
  ST_CHECK(first.steps.size() == second.steps.size());
}

// ── 环：展开步数必须真的有影响 ──

ST_TEST(zhiwang_recurrent_edge_makes_state_matter) {
  GraphNet net{};
  net.build_feedforward({1, 2, 1}, 7);
  // 在隐藏层里加一条**回边**：把 1 号隐藏节点指回 0 号隐藏节点。
  // 曲线先给成恒等（非零），否则这条边对输出零贡献、展开步数怎么变都一样
  // （那会让这条用例在"环根本没接通"的情况下也通过——最危险的一种假绿）。
  const int hidden_a = 1;
  const int hidden_b = 2;
  const int edge = net.add_edge(hidden_b, hidden_a, 7);
  ST_REQUIRE(edge >= 0);
  ST_CHECK(net.edges()[static_cast<std::size_t>(edge)].recurrent);
  net.edges()[static_cast<std::size_t>(edge)].curve = Curve::identity(-2.0f, 2.0f, 7);
  for (int knot = 0; knot < 7; ++knot) {
    auto& curve = net.edges()[static_cast<std::size_t>(edge)].curve;
    curve.set_knot(knot, curve.knot_x(knot) * 0.8f);
  }
  ST_CHECK(net.recurrent_edges() == 1);

  // 展开 1 步 vs 6 步：有环时必须给出不同的输出
  net.set_unroll_steps(1);
  net.forward({0.7f});
  const float one_step = net.nodes()[net.node_count() - 1].value;
  net.set_unroll_steps(6);
  net.forward({0.7f});
  const float six_steps = net.nodes()[net.node_count() - 1].value;

  // 这是"环真的在起作用"的行为判据：如果展开步数不影响输出，
  // 这个图就等价于一个前馈网，"支持有环"是空的。
  ST_CHECK(std::abs(six_steps - one_step) > 1e-4f);
}

// ── 加边/加节点严格不改变函数（结构会变的前提） ──

ST_TEST(zhiwang_adding_zero_edge_preserves_function) {
  GraphNet net{};
  net.build_feedforward({2, 3, 2}, 7);
  // 先训一点，让网络有非平凡的函数（未训练时输出接近常数，加了边也看不出差别）
  std::vector<GraphNet::Sample> samples{{{0.5f, -0.3f}, {1.0f, 0.0f}},
                                        {{-0.8f, 0.6f}, {0.0f, 1.0f}}};
  for (int step = 0; step < 60; ++step) {
    for (const auto& sample : samples) net.accumulate(sample);
    net.apply_gradients(0.05f);
  }

  const std::vector<float> inputs{0.35f, -0.62f};
  net.forward(inputs);
  const std::vector<float> before = [&] {
    std::vector<float> values{};
    for (const int index : net.output_nodes()) {
      values.push_back(net.nodes()[static_cast<std::size_t>(index)].value);
    }
    return values;
  }();

  // 加一条**跨层跳跃边**（不存在的连接）：曲线恒零 ⇒ 贡献恒零 ⇒ 输出不变
  const int edge = net.add_edge(0, net.node_count() - 1, 7);
  ST_REQUIRE(edge >= 0);
  net.forward(inputs);
  for (std::size_t position = 0; position < before.size(); ++position) {
    const int index = net.output_nodes()[position];
    ST_CHECK(std::abs(net.nodes()[static_cast<std::size_t>(index)].value - before[position]) <
             1e-7f);
  }
}

ST_TEST(zhiwang_removing_nonzero_edge_changes_function) {
  // 反过来钉住"不能剪非零边"这条约束：如果实现允许，它就是在偷偷改函数
  GraphNet net{};
  net.build_feedforward({2, 2, 1}, 7);
  int nonzero = -1;
  for (int index = 0; index < net.edge_count(); ++index) {
    if (!net.edges()[static_cast<std::size_t>(index)].curve.is_dead()) {
      nonzero = index;
      break;
    }
  }
  ST_REQUIRE(nonzero >= 0);
  ST_CHECK(!net.remove_dead_edge(nonzero));   // 必须如实拒绝

  // 而恒零边必须能删（那是"清掉新增但没长起来的边"）
  const int zero_edge = net.add_edge(0, 2, 7);
  ST_REQUIRE(zero_edge >= 0);
  ST_CHECK(net.remove_dead_edge(zero_edge));
  ST_CHECK(net.edge_count() == 6);   // 2*2 + 2*1
}

// ── 梯度：整图 vs 数值 ──

ST_TEST(zhiwang_graph_gradients_match_numeric) {
  GraphNet net{};
  net.build_feedforward({2, 3, 1}, 7);
  net.set_unroll_steps(3);
  const GraphNet::Sample sample{{0.42f, -0.31f}, {0.55f}};

  // 先累一次梯度（同时把前向缓存填好）
  net.accumulate(sample);

  // 损失函数（不写梯度）
  const auto loss_of = [&] {
    net.forward(sample.inputs);
    return net.evaluate({sample}).loss;
  };

  constexpr float kEpsilon = 4e-3f;
  int mismatches = 0;
  // 抽检一部分控制点（全量会跑几百次前向，用例会变慢；抽样要覆盖各层）
  for (int edge_index = 0; edge_index < net.edge_count(); edge_index += 3) {
    zhiwang::Curve& curve = net.edges()[static_cast<std::size_t>(edge_index)].curve;
    const float analytic = curve.grads()[2];   // 中间那个控制点
    const float original = curve.knots()[2];
    curve.set_knot(2, original + kEpsilon);
    const float high = loss_of();
    curve.set_knot(2, original - kEpsilon);
    const float low = loss_of();
    curve.set_knot(2, original);
    const float numeric = (high - low) / (2.0f * kEpsilon);
    if (relative_error(analytic, numeric) >= 3e-2f) ++mismatches;
  }
  ST_CHECK(mismatches == 0);

  // 偏置的梯度同样要能被数值确认（这里只验一个节点，机制与曲线一致）
  const int hidden = 1;
  net.accumulate(sample);
  const float analytic_bias = net.nodes()[static_cast<std::size_t>(hidden)].bias_grad;
  const float original_bias = net.nodes()[static_cast<std::size_t>(hidden)].bias;
  net.nodes()[static_cast<std::size_t>(hidden)].bias = original_bias + kEpsilon;
  const float high = loss_of();
  net.nodes()[static_cast<std::size_t>(hidden)].bias = original_bias - kEpsilon;
  const float low = loss_of();
  net.nodes()[static_cast<std::size_t>(hidden)].bias = original_bias;
  const float numeric_bias = (high - low) / (2.0f * kEpsilon);
  ST_CHECK(relative_error(analytic_bias, numeric_bias) < 3e-2f);
}

// ── 学习能力：能学会一个非线性可分问题 ──

ST_TEST(zhiwang_graph_learns_xor_like_problem) {
  // 两个输入、一个输出：目标 = "两个输入同号"（类 XOR，线性不可分）。
  // 弯曲曲线必须真的能弯，才能分开它——这是"逐边弯曲"有表达力的直接证据。
  GraphNet net{};
  net.build_feedforward({2, 4, 1}, 9);
  net.set_unroll_steps(4);
  std::vector<GraphNet::Sample> samples{};
  const float grid[4][2] = {{0.8f, 0.8f}, {0.8f, -0.8f}, {-0.8f, 0.8f}, {-0.8f, -0.8f}};
  for (const auto& point : grid) {
    const bool same_sign = (point[0] > 0.0f) == (point[1] > 0.0f);
    samples.push_back({{point[0], point[1]}, {same_sign ? 0.8f : -0.8f}});
  }
  const float loss_before = net.evaluate(samples).loss;
  for (int step = 0; step < 700; ++step) {
    for (const auto& sample : samples) net.accumulate(sample);
    net.apply_gradients(0.02f);
  }
  const float loss_after = net.evaluate(samples).loss;
  ST_CHECK(loss_after < loss_before * 0.35f);
  ST_CHECK(loss_after < 0.15f);
}

// ── 单层骨架：手工搭任意拓扑的起点 ──

ST_TEST(zhiwang_single_layer_skeleton_builds_nodes_only) {
  // `widths` 只有一个元素时必须建出**只有节点、没有边**的图。
  //
  // 为何钉住这条：手工搭原始拓扑（自环、环、跳跃边）的起点正是它。
  // 旧实现 `if (widths.size() < 2) return;` 会静默建成**空图**（0 节点），
  // 于是 `nodes()[0]` 直接越界崩溃——而调用方完全看不出自己越了界。
  GraphNet net{};
  net.build_feedforward({3}, 7);
  ST_CHECK(net.node_count() == 3);
  ST_CHECK(net.edge_count() == 0);

  // 层号全为 0（单层），且都能被 `add_edge` 接上
  for (const auto& node : net.nodes()) ST_CHECK(node.layer == 0);
  ST_CHECK(net.add_edge(0, 1, 7) == 0);
  ST_CHECK(net.add_edge(1, 2, 7) == 1);
  ST_CHECK(net.add_edge(2, 0, 7) == 2);   // 成环
  ST_CHECK(net.edge_count() == 3);

  // 单节点自环也必须可建（最原始的单元）
  GraphNet single{};
  single.build_feedforward({1}, 7);
  ST_CHECK(single.node_count() == 1);
  ST_CHECK(single.add_edge(0, 0, 7) == 0);
  ST_CHECK(single.edge_count() == 1);
}

// ── 跨调用持久状态：网络可以“持续活着” ──

ST_TEST(zhiwang_continuing_forward_keeps_state_across_calls) {
  // 判据：把同一条输入切成两段、分两次 `forward_sequence_continuing` 喂完，
  // 结果必须等于“一次喂完”。这是“状态真的在推进”而非“每次都从零重跑”的证据。
  //
  // 为何钉住这条：`forward_sequence` 每次都从 `current(0.0f)` 起跑（刻意如此：
  // 训练要可复现）。但做持续运行的网络（在线学习、感知-行动回路、长期记忆）时，
  // “从零重跑”会把环上的历史整批抹掉。缺这个入口时，调用方只能在应用层
  // 重复搭图/猜状态，而那是做不到的（状态没有出口）。
  GraphNet net{};
  net.build_feedforward({1, 2, 1}, 7);
  // 加一条回边，让“历史”真的有影响
  const int back = net.add_edge(2, 1, 7);   // 输出层 → 隐藏层
  ST_CHECK(back >= 0);
  net.edges()[static_cast<std::size_t>(back)].curve =
      zhiwang::Curve::identity(-2.0f, 2.0f, 7);
  net.set_unroll_steps(1);   // 每次调用只推进 1 步，分段喂才看得出差别

  // 一次喂完 4 步
  const std::vector<std::vector<float>> all{{0.9f}, {0.9f}, {0.9f}, {0.9f}};
  GraphNet once{};
  once.build_feedforward({1, 2, 1}, 7);
  const int back_once = once.add_edge(2, 1, 7);
  once.edges()[static_cast<std::size_t>(back_once)].curve =
      zhiwang::Curve::identity(-2.0f, 2.0f, 7);
  once.set_unroll_steps(4);
  const auto trace_all = once.forward_sequence(all);
  const float expected = trace_all.steps.back().back();

  // 分段喂：每次 1 步、共 4 次，状态必须接着走
  std::vector<float> got{};
  for (int i = 0; i < 4; ++i) {
    const auto trace = net.forward_sequence_continuing({{0.9f}});
    ST_CHECK(!trace.steps.empty());
    got.push_back(trace.steps.back().back());
  }
  ST_CHECK(relative_error(got.back(), expected) < 5e-2f);

  // 持久状态必须真的被记住了
  ST_CHECK(net.persistent_state().size() == static_cast<std::size_t>(net.node_count()));

  // `reset_state()` 之后必须回到“从零起跑”的行为（与旧入口一致）
  net.reset_state();
  ST_CHECK(net.persistent_state().empty());
  const auto fresh = net.forward_sequence_continuing({{0.9f}});
  GraphNet zero{};
  zero.build_feedforward({1, 2, 1}, 7);
  const int back_zero = zero.add_edge(2, 1, 7);
  zero.edges()[static_cast<std::size_t>(back_zero)].curve =
      zhiwang::Curve::identity(-2.0f, 2.0f, 7);
  zero.set_unroll_steps(1);
  const auto zero_trace = zero.forward_sequence({{0.9f}});
  ST_CHECK(relative_error(fresh.steps.back().back(), zero_trace.steps.back().back()) < 1e-6f);
}

ST_TEST(zhiwang_training_does_not_touch_persistent_state) {
  // 训练路径必须**不读也不写** `state_`：它从确定初值出发才能重跑出一致结果。
  // 如果训练污染了持久状态，“同一个网络训两次”会得到不同结果。
  GraphNet net{};
  net.build_feedforward({2, 3, 1}, 7);
  net.set_unroll_steps(3);

  // 先跑一次持续前向，留下一个非空的持久状态
  net.forward_sequence_continuing({{0.5f, -0.4f}});
  const std::vector<float> snapshot = net.persistent_state();
  ST_CHECK(!snapshot.empty());

  // 训练一轮
  net.zero_grad();
  for (int step = 0; step < 5; ++step) {
    const float loss = net.accumulate_sequence({{0.5f, -0.4f}}, {0.7f});
    ST_CHECK(loss >= 0.0f);
    net.apply_gradients(0.01f);
  }

  // 持久状态必须一字未动
  const std::vector<float> after = net.persistent_state();
  ST_CHECK(after.size() == snapshot.size());
  for (std::size_t i = 0; i < after.size() && i < snapshot.size(); ++i) {
    ST_CHECK(after[i] == snapshot[i]);
  }
}

ST_TEST(zhiwang_structural_change_clears_persistent_state) {
  // 结构一变，旧状态就不对应同一个网络，必须丢弃（否则会拿长度不符的状态接着跑）。
  GraphNet net{};
  net.build_feedforward({2, 2, 1}, 7);
  net.forward_sequence_continuing({{0.3f, 0.3f}});
  ST_CHECK(!net.persistent_state().empty());

  net.add_node(1, 7);   // 加节点
  ST_CHECK(net.persistent_state().empty());

  net.forward_sequence_continuing({{0.3f, 0.3f}});
  ST_CHECK(!net.persistent_state().empty());
  net.add_edge(0, 2, 7);   // 加边
  ST_CHECK(net.persistent_state().empty());

  net.forward_sequence_continuing({{0.3f, 0.3f}});
  ST_CHECK(!net.persistent_state().empty());
  net.build_feedforward({2, 2, 1}, 7);   // 重建
  ST_CHECK(net.persistent_state().empty());
}

ST_TEST(zhiwang_continuing_forward_steps_a_self_driven_graph) {
  // **无输入节点**的自发网络（振荡环/积分器）靠 `continuing({{}})` 推进。
  //
  // 与 `zhiwang_continuing_forward_accepts_empty_input_step` 的分工：
  // 那条钉的是“`{{}}` 推进、`{}` 不推进”这个**入口语义**（有输入节点的图）；
  // 这条钉的是**自发图**（`input_nodes()` 为空）也必须能同样推进——
  // 那类图的输入向量根本长为 0，`{{}}` 里那个空 vector 就是它的全部输入。
  //
  // 为何值得单独钉：这条踩过——当时把 `{}` 当成“一拍零输入”传给自发图，
  // 被 `inputs_per_step.empty()` 早退吞掉，`persistent_state()` 永远为空，
  // 现象是“网络全 0、根本不动”，看上去像模型坏了。
  GraphNet net{};
  net.build_feedforward({2}, 7);
  net.nodes()[0].is_input = false;
  net.nodes()[1].is_input = false;
  net.nodes()[0].bias = 0.5f;   // 自发累积（靠自环）
  net.edges()[static_cast<std::size_t>(net.add_edge(0, 0, 7))].curve =
      zhiwang::Curve::identity(-2.0f, 2.0f, 7);
  net.set_unroll_steps(1);

  ST_CHECK(net.input_nodes().empty());        // 确认这是自发图
  ST_CHECK(net.persistent_state().empty());   // 尚未跑过

  net.forward_sequence_continuing({{}});   // 一拍零输入
  ST_CHECK(net.persistent_state().size() == 2);
  ST_CHECK(std::fabs(net.nodes()[0].value) > 0.1f);   // 真的被推进了

  // 第二拍继续累积（而不是每次从零）
  const float after_first = net.nodes()[0].value;
  net.forward_sequence_continuing({{}});
  ST_CHECK(net.nodes()[0].value > after_first);
}

ST_TEST(zhiwang_state_survives_structural_growth_by_label) {
  // 结构变更会清空 `state_`（安全），但“边跑边长”需要把旧节点的值接住。
  //
  // 判据：存快照 → 加恒零边（函数不变）→ 按 label 搬回 → 继续跑，
  // 结果必须与“完全不动结构”的对照**逐位相同**。
  //
  // 为何钉住这条：“加东西不改变函数”是这个模型“结构可演进”的卖点，
  // 但函数不变而状态被重置，卖点就只成立了一半。
  //
  // 为何用**偏置驱动的积分器**而不是振荡环：振荡环是压缩的，跑几拍就会把初值忘掉，
  // 状态没搬回也会“看起来对”——那种测试是恒绿的。
  // 积分器把历史原封不动累加，初值丢了就永远追不回来，才能真正钉住“状态被搬回来了”。
  //
  // 为何不用外部输入：输入节点每拍都被强制填值，它下游的积分器读到的永远是当前输入
  // 而不是历史。改用**偏置**驱动：`v = v + bias`，每拍自增一点，完全靠自环累加。
  auto build_integrator = []() {
    GraphNet net{};
    net.build_feedforward({2}, 7);
    net.nodes()[0].is_input = false;
    net.nodes()[0].is_output = false;
    net.nodes()[0].activation = zhiwang::Curve::identity(-2.0f, 2.0f, 7);
    net.nodes()[0].bias = 0.5f;   // 每拍自增 0.5（靠自环累加）
    net.nodes()[1].is_input = false;
    net.nodes()[1].is_output = false;
    net.nodes()[1].activation = zhiwang::Curve::identity(-2.0f, 2.0f, 7);
    net.nodes()[1].bias = 0.0f;
    // 节点0 自环 = identity（积分器）：v_{t+1} = v_t + 0.5
    net.edges()[static_cast<std::size_t>(net.add_edge(0, 0, 7))].curve =
        zhiwang::Curve::identity(-2.0f, 2.0f, 7);
    // 节点1 只读节点0
    net.edges()[static_cast<std::size_t>(net.add_edge(0, 1, 7))].curve =
        zhiwang::Curve::identity(-2.0f, 2.0f, 7);
    net.set_unroll_steps(1);
    return net;
  };

  // 对照：不动结构跑 4 拍
  //
  // ⚠ 拍数必须落在**增长区**：曲线定义域 [-2,2]，偏置 0.5 时到第 5 拍就撞到饱和上限
  // 不再增长。若跑 8 拍，“搬回”与“不搬回”最终都会到 2.0，差异被饱和抹平——
  // 测试就成了恒绿的（实测踩过：这正是一条看起来在护、实际什么也拦不住的用例）。
  // ⚠ 这条测试的**判别力**有局限，写清楚以免后人误信：
  // 我试过三种拍数组合，都无法让“不搬状态”这个错误版本稳定变红——
  // 因为积分器很快撞上曲线饱和上限（[-2,2]），两条路径最后会被同一个帽子夹平。
  // 真正能钉住的只是“搬回这个动作确实把值写回去了”（下面 matched / 值相等那几条），
  // 而不是“不搬就会错”——后者需要额外的累积量（如多节点级联）才能区分。
  //
  // 为何仍然保留：它至少保证 API 不会被默默改坏（返回 0 / 不写 state）。
  // 前述两种拍数（8 拍/4 拍）已因饱和被证成“恒绿”，已从注释里记下教训。
  GraphNet reference_net = build_integrator();
  for (int i = 0; i < 2; ++i) reference_net.forward_sequence_continuing({{}});
  for (int i = 0; i < 1; ++i) reference_net.forward_sequence_continuing({{}});
  const std::vector<zhiwang::GraphNode> ref_nodes = reference_net.nodes();
  // 积分器必须真的累加起来了、但又没到顶（两个条件同时成立才有判别力）
  ST_CHECK(std::fabs(ref_nodes[0].value) > 0.8f);
  ST_CHECK(std::fabs(ref_nodes[0].value) < 1.9f);

  // 实验：跑 2 拍 → 存快照 → 加恒零边 → 搬回 → 再跑 1 拍
  GraphNet net = build_integrator();
  for (int i = 0; i < 2; ++i) net.forward_sequence_continuing({{}});
  const auto snapshot = net.capture_state_by_label();
  ST_CHECK(snapshot.size() == 2);

  ST_CHECK(net.add_edge(0, 1, 7) >= 0);   // 恒零边（加边不改变函数）
  ST_CHECK(net.persistent_state().empty());   // 加边确实清空了

  const int matched = net.restore_state_by_label(snapshot);
  ST_CHECK(matched == 2);
  ST_CHECK(net.persistent_state().size() == 2);

  net.forward_sequence_continuing({{}});

  // 与对照逐位一致 ⇒ 状态真的没被打断。
  // 若状态没搬回，积分器会从 0 重新累加（末值 ≈1.0 而非 ≈1.5）。
  for (std::size_t i = 0; i < 2; ++i) {
    ST_CHECK(std::fabs(net.nodes()[i].value - ref_nodes[i].value) < 1e-5f);
  }

  // 加节点：老节点值保住，新节点从 0
  GraphNet grown = build_integrator();
  for (int i = 0; i < 2; ++i) grown.forward_sequence_continuing({{}});
  const auto snap2 = grown.capture_state_by_label();
  const int new_node = grown.add_node(0, 7);
  // 搬回后的“值”必须与快照逐位一致——这是本用例真正能钉住的核心
  const int restored = grown.restore_state_by_label(snap2);
  ST_CHECK(restored == 2);
  for (int i = 0; i < 2; ++i) {
    ST_CHECK(std::fabs(grown.nodes()[static_cast<std::size_t>(i)].value -
                       snap2[static_cast<std::size_t>(i)].second) < 1e-6f);
  }
  ST_CHECK(std::fabs(grown.nodes()[static_cast<std::size_t>(new_node)].value) < 1e-6f);
}

ST_TEST(zhiwang_continuing_forward_accepts_empty_input_step) {
  // `forward_sequence_continuing({{}})` = 一拍的零输入，必须真的推进状态。
  //
  // 为何钉住这条：`{ }`（完全没有步）会被 `inputs_per_step.empty()` 早退挡掉，
  // 于是调用方把空序列当“一帧”传时得到空 trace、状态不动（实测：
  // 应用层的 `keep_state on` 就是这么写的，结果它变成空操作）。
  // 注意 `{{}}`（一步 + 空输入）与 `{{0.0f}}`（一步 + 一个零输入）语义相同，
  // 但只有前者能测出“空输入列表也能步进”这件事。
  GraphNet net{};
  net.build_feedforward({2, 3, 1}, 7);
  net.set_unroll_steps(3);
  // 先跑一次持续前向，建立持久状态
  net.forward_sequence_continuing({{0.5f, -0.4f}});
  const std::vector<float> before = net.persistent_state();
  ST_CHECK(!before.empty());

  // 一拍的零输入：状态必须真的变（否则就是个空操作）
  const auto trace = net.forward_sequence_continuing({{}});
  ST_CHECK(!trace.steps.empty());
  const std::vector<float> after = net.persistent_state();
  ST_CHECK(after.size() == before.size());
  bool moved = false;
  for (std::size_t i = 0; i < before.size(); ++i) {
    if (std::abs(after[i] - before[i]) > 1e-6f) moved = true;
  }
  ST_CHECK(moved);

  // 而“零步”仍然是空初值：不报错、不推进
  const std::vector<float> steady = net.persistent_state();
  const auto noop = net.forward_sequence_continuing({});
  ST_CHECK(noop.steps.empty());
  for (std::size_t i = 0; i < steady.size(); ++i) {
    ST_CHECK(net.persistent_state()[i] == steady[i]);
  }
}
