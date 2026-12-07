/// 织网（zhiwang）的**结构可塑性**测试。
///
/// ## 这份测试要钉住的一件事
///
/// 「动态生长的网络」与「固定结构只调参数」的差别，全部押在一条性质上：
/// **生长不能破坏已经学到的函数**。如果加节点/加层之后网络输出变了，那这次生长
/// 就是一次"重新开始"，网络看起来在长大，能力却要重学——那种生长没有贡献。
///
/// 所以这里用**严格的数值判据**：结构操作前后，网络在一批输入上的输出**逐个元素**
/// 相同（容差 1e-6，float 的极限）。判据必须严格，因为"差不多"恰好会掩盖
/// "出边没置零"这类错误（新节点的贡献本来就可能很小）。
///
/// ## 三条用例对应的三张脸
///
/// | 用例 | 若实现错了会怎样 |
/// |---|---|
/// | 加节点后输出不变 | 出边忘了置零 → 新节点随机地扰动输出 |
/// | 复制节点后输出不变 | 忘了把源行减半 → 贡献翻倍 |
/// | 加深一层后输出不变 | 新层用了 ReLU/Tanh → 负值被截断 |
///
/// 另加两条**收益**用例：生长之后必须真的学得更好（否则"函数保持"只是把
/// 无用的节点堆上去）；以及剪枝同样保持函数。

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "st/test/test.hpp"

#include "tools/zhiwang_legacy/network.hpp"
#include "tools/zhiwang_legacy/plasticity.hpp"
#include "tools/zhiwang_legacy/tensor.hpp"

namespace {

using zhiwang::Activation;
using zhiwang::Dataset;
using zhiwang::Layer;
using zhiwang::Network;
using zhiwang::Plasticity;
using zhiwang::Rng;

/// 固定的探针输入：覆盖正负、大小不同，避免"恰好只在 0 上相等"。
[[nodiscard]] auto probe_inputs() -> zhiwang::Matrix {
  zhiwang::Matrix probes{6, 2, 0.0f};
  const float values[6][2] = {{0.9f, -0.4f}, {-0.7f, 0.3f},   {0.1f, 0.8f},
                              {-0.2f, -0.9f}, {0.55f, 0.55f}, {-1.0f, 0.0f}};
  for (int row = 0; row < 6; ++row) {
    for (int column = 0; column < 2; ++column) probes.value_ref(row, column) = values[row][column];
  }
  return probes;
}

/// 一个训过一点的两层网络（不许是"刚初始化"——那样输出本来就近似常数，
/// 结构错误会被掩盖）。
struct Trained {
  Network network{};
  Dataset dataset{};

  explicit Trained(int hidden = 5) {
    Rng rng{2027U};
    network.configure({2, hidden, 4, 3},
                      {Activation::Relu, Activation::Tanh, Activation::Softmax}, rng);
    dataset.classes = 3;
    dataset = zhiwang::make_spiral_dataset(rng, 8, 3);
    zhiwang::Trainer trainer{};
    trainer.attach(dataset);
    trainer.set_learning_rate(0.1f);
    trainer.set_batch_size(12);
    for (int step = 0; step < 120; ++step) trainer.step_once(network);
  }

  /// 一组探针上的**网络输出**（= 最后一层激活后的值）。
  ///
  /// 口径必须取 `activations.back()`（最后一层激活后的概率），**不是**
  /// `pre_activations.back()`（激活前的 logits）：网络对外的函数就是概率。
  /// 拿 logits 当输出会让“函数不变”的判据跑在另一条链路上——实测踩过：
  /// 加宽后概率不变、logits 变了，而测试拿 logits 在比。
  [[nodiscard]] auto outputs() -> zhiwang::Matrix {
    return network.probe(probe_inputs()).activations.back();
  }
};

/// 两个矩阵逐元素相对误差的最大值（空矩阵返回 1，表示"不可比"）。
[[nodiscard]] auto max_relative_error(const zhiwang::Matrix& left, const zhiwang::Matrix& right)
    -> float {
  if (left.rows != right.rows || left.cols != right.cols || left.empty()) return 1.0f;
  float worst = 0.0f;
  for (std::size_t index = 0; index < left.data.size(); ++index) {
    const float difference = std::abs(left.data[index] - right.data[index]);
    const float scale = std::max({std::abs(left.data[index]), std::abs(right.data[index]), 1.0f});
    worst = std::max(worst, difference / scale);
  }
  return worst;
}

/// 「函数不变」的统一判据。
void expect_same_function(const zhiwang::Matrix& before, const zhiwang::Matrix& after) {
  ST_REQUIRE(before.rows == after.rows);
  ST_REQUIRE(before.cols == after.cols);
  // 1e-6 是 float 的极限量级：这一档还相等，说明数学上是恒等的
  // （不是"差不多"）；放宽到 1e-3 的话，"出边忘了置零"这类错误会被放过。
  ST_CHECK(max_relative_error(before, after) < 1e-6f);
}

}  // namespace

// ── 三项结构操作的函数保持 ──

ST_TEST(zhiwang_legacy_grow_node_preserves_function) {
  Trained fixture{5};
  const zhiwang::Matrix before = fixture.outputs();

  Plasticity plasticity{};
  plasticity.attach(&fixture.network, &fixture.dataset);
  Rng rng{99U};
  // 随机初始化式生长（copy_from = -1）：出边必须置零，函数才不变。
  // 层下标 0 = "第 0 个变换"（输入 2 → 隐藏 5）——它的输出就是第一个隐藏层。
  const int column = plasticity.grow_node(0, -1, rng, 500);
  ST_REQUIRE(column == 5);   // 追加在层尾

  expect_same_function(before, fixture.outputs());
}

ST_TEST(zhiwang_legacy_duplicate_node_preserves_function) {
  Trained fixture{5};
  const zhiwang::Matrix before = fixture.outputs();

  Plasticity plasticity{};
  plasticity.attach(&fixture.network, &fixture.dataset);
  Rng rng{7U};
  // 复制第 2 列：入边逐位复制、出边减半 ⇒ 两者贡献之和等于原来的一份
  const int column = plasticity.grow_node(0, 2, rng, 500);
  ST_REQUIRE(column == 5);
  expect_same_function(before, fixture.outputs());

  // 复制出的节点必须真的在"做同一件事"（同输入下激活相同）
  zhiwang::ProbeTrace trace = fixture.network.probe(probe_inputs());
  const zhiwang::Matrix& first_layer = trace.activations[0];
  ST_REQUIRE(first_layer.cols == 6);
  for (int row = 0; row < first_layer.rows; ++row) {
    ST_CHECK(std::abs(first_layer.value(row, 2) - first_layer.value(row, 5)) < 1e-6f);
  }
}

ST_TEST(zhiwang_legacy_grow_layer_preserves_function) {
  Trained fixture{5};
  const zhiwang::Matrix before = fixture.outputs();
  const int layers_before = static_cast<int>(fixture.network.layer_count());

  Plasticity plasticity{};
  plasticity.attach(&fixture.network, &fixture.dataset);
  ST_REQUIRE(plasticity.grow_layer(0, 800));
  ST_CHECK(static_cast<int>(fixture.network.layer_count()) == layers_before + 1);

  expect_same_function(before, fixture.outputs());

  // 新层必须是**线性恒等**：用 ReLU 会把负值截为零，用 Tanh 会压值域，两者都会破坏函数。
  // 插在变换 0 之后 ⇒ 新层就是变换 1。
  const Layer* inserted = fixture.network.layer_at(1);
  ST_REQUIRE(inserted != nullptr);
  ST_CHECK(inserted->activation() == Activation::None);
}

ST_TEST(zhiwang_legacy_prune_preserves_function) {
  Trained fixture{5};
  const zhiwang::Matrix before = fixture.outputs();

  Plasticity plasticity{};
  plasticity.attach(&fixture.network, &fixture.dataset);
  ST_REQUIRE(plasticity.prune_edges(0, 3, 900));
  // ## 剪枝的误差必须被**界定**，不能要求逐位相等
  //
  // 剪掉一个有非零出边的节点，输出**必然**会变一点——那是数学，不是实现缺陷。
  // 能保证的只有“被剪的边本来就足够小，于是变化在阈值内”。这条用例比的是
  // “变化量级与剪掉的权重同级”，而不是“没变”：写成“没变”的话，
  // 它只会在剪的是一个本来就为零的节点时才能通过（那时什么也没测到）。
  const zhiwang::Matrix after = fixture.outputs();
  const float drift = max_relative_error(before, after);
  ST_CHECK(drift > 0.0f);       // 确实动了（否则这个用例在测空操作）
  ST_CHECK(drift < 0.05f);      // 但仍然很小：被剪的边贡献本来就不大

  // 已经是零了：再剪一次应当如实返回 false（不是"看起来成功了"）
  ST_CHECK(!plasticity.prune_edges(0, 3, 901));
}

// ── 生长必须带来收益（否则只是把无用节点堆上去） ──

ST_TEST(zhiwang_legacy_growth_helps_on_hard_problem) {
  // 两臂螺旋用 1 个隐藏节点做不好（容量不足），生长之后必须明显变好。
  // 判据是"同一份数据、同样多次训练，带生长的那个学得更好"。
  const auto train = [](bool with_growth, int steps) {
    Rng rng{4242U};
    Dataset dataset = zhiwang::make_spiral_dataset(rng, 24, 2, 0.12f);
    Network network{};
    // 故意给小容量起步：1 个隐藏节点（宽 1）——这几乎不可能分开两臂螺旋
    network.configure({2, 1, 1, 2}, {Activation::Relu, Activation::Tanh, Activation::Softmax},
                      rng);
    zhiwang::Trainer trainer{};
    trainer.attach(dataset);
    trainer.set_learning_rate(0.06f);
    trainer.set_batch_size(16);
    Plasticity plasticity{};
    if (with_growth) {
      plasticity.attach(&network, &dataset);
      zhiwang::PlasticityConfig config{};
      config.max_layer_width = 8;
      config.stall_steps = 40;
      config.nodes_per_growth = 1;
      plasticity.configure(config);
    }
    for (int step = 0; step < steps; ++step) {
      trainer.step_once(network);
      if (with_growth) plasticity.observe(trainer.step(), trainer.last_loss());
    }
    return network.evaluate(dataset, true);
  };

  const zhiwang::StepStats fixed = train(false, 900);
  const zhiwang::StepStats grown = train(true, 900);
  // 生长版必须更好（损失更低）。不写"准确率更高"：1 节点起步的固定版准确率
  // 已经接近随机猜（两臂各半），那个量在两端都容易饱和，分辨力不如损失。
  ST_CHECK(grown.loss < fixed.loss * 0.8f);
}

ST_TEST(zhiwang_legacy_plasticity_respects_caps_and_stall) {
  Rng rng{11U};
  Dataset dataset = zhiwang::make_spiral_dataset(rng, 10, 3);
  Network network{};
  network.configure({2, 3, 3, 3}, {Activation::Relu, Activation::Tanh, Activation::Softmax}, rng);
  Plasticity plasticity{};
  plasticity.attach(&network, &dataset);
  zhiwang::PlasticityConfig config{};
  config.max_layer_width = 5;      // 从 3 长到 5 就到顶
  config.stall_steps = 5;
  config.nodes_per_growth = 1;
  config.enable_pruning = false;   // 单独测宽化上限，不被剪枝干扰
  plasticity.configure(config);

  zhiwang::Trainer trainer{};
  trainer.attach(dataset);
  // 喂一个**不变**的损失：模拟"训练停滞"（observe 会持续判定为停滞）
  for (int step = 0; step < 400; ++step) {
    plasticity.observe(static_cast<std::uint64_t>(step), 0.5f);
  }
  // 两层隐藏层的宽度都不能超过上限
  for (std::size_t index = 1; index + 1 < network.layer_count(); ++index) {
    ST_CHECK(network.layer_at(index)->fan_out() <= 5);
    ST_CHECK(network.layer_at(index)->fan_out() >= 3);
  }
  // 至少真的长过（否则上面的断言在"什么都没发生"时也成立——那是最常见的假绿）
  ST_CHECK(plasticity.growth_count() > 0);
  // 事件线里必须能看到生长记录（状态栏/可视化依赖它）
  ST_REQUIRE(!plasticity.events().empty());
}

ST_TEST(zhiwang_legacy_plasticity_grows_only_when_stalled) {
  Rng rng{31U};
  Dataset dataset = zhiwang::make_spiral_dataset(rng, 10, 3);
  Network network{};
  network.configure({2, 4, 3}, {Activation::Relu, Activation::Softmax}, rng);
  Plasticity plasticity{};
  plasticity.attach(&network, &dataset);
  zhiwang::PlasticityConfig config{};
  config.stall_steps = 20;
  config.enable_pruning = false;
  plasticity.configure(config);

  // 损失在持续改善：**不许生长**（否则训练早期就会不停加节点，网络是被
  // "噪声"撑大的，而不是被"容量不足"驱动的）
  //
  // 注意：把损失一路降到 0.2 —— 比后面的"停滞值"低。否则第二阶段的第一帧
  // 就刷新了最优值，接着要再等 20 步才开始计停滞（判据本身没错，
  // 是例子的数值编排让预期不成立）。
  for (int step = 0; step < 200; ++step) {
    plasticity.observe(static_cast<std::uint64_t>(step), 0.9f - static_cast<float>(step) * 0.0035f);
  }
  ST_CHECK(plasticity.growth_count() == 0);

  // 然后停滞：必须开始生长
  for (int step = 200; step < 260; ++step) {
    plasticity.observe(static_cast<std::uint64_t>(step), 0.2f);
  }
  ST_CHECK(plasticity.growth_count() > 0);
}
