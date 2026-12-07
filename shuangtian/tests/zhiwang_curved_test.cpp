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
