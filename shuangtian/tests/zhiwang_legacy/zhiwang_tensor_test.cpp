/// 织网（zhiwang）的**算子与训练**测试。
///
/// ## 这份测试要钉住什么
///
/// 可视化应用最容易出的错不是"画错了"，而是**算错了却画得很像那么回事**：激活值
/// 一片一片地亮、损失曲线在抖、准确率不动——每一条都能被解释成"网络还没学到"。
/// 所以这里不测像素，只测三件不能靠眼睛判断的事：
///
/// 1. **解析梯度 = 数值梯度**（中心差分）。前向写错、反向少乘一项、激活导数用错，
///    都会在这里现形，而在截图上一模一样。
/// 2. **训练真的在降损失**。固定种子、固定数据跑若干步，损失必须显著下降——
///    "损失不降"曾经被误判成"学习率太小"，而真因是配置把网络建成了 2 层（见
///    `Network::configure` 的注释）。
/// 3. **布局的可数事实**（每层节点数、包围盒、节点不重叠）。三维坐标看不出来，
///    但"两个节点落在同一个点上"在图上就是"少了一个节点"。
///
/// 数值梯度用 `float` 中心差分，相对误差阈值放到 2e-2：`float` 的有效位只有 7 位，
/// 差分步长与曲率会让更严的阈值变成噪声断言（实测 1e-3 会随机红）。

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <vector>

#include "st/test/test.hpp"

#include "apps/zhiwang/layout.hpp"
#include "tools/zhiwang_legacy/network.hpp"
#include "tools/zhiwang_legacy/tensor.hpp"

namespace {

using zhiwang::Activation;
using zhiwang::Dataset;
using zhiwang::Matrix;
using zhiwang::Network;
using zhiwang::Rng;

/// 相对误差（分母取两者绝对值的较大者，全零时用 1）。
[[nodiscard]] auto relative_error(float computed, float numeric) -> float {
  const float scale = std::max({std::abs(computed), std::abs(numeric), 1e-4f});
  return std::abs(computed - numeric) / scale;
}

/// 一个两层网络 + 固定数据：梯度检查的靶子。
struct Fixture {
  Network network{};
  Dataset dataset{};

  explicit Fixture(bool use_tanh = false) {
    Rng rng{4242U};
    network.configure({3, 4, 2},
                      {use_tanh ? Activation::Tanh : Activation::Relu, Activation::Softmax}, rng);
    dataset.classes = 2;
    dataset.inputs = Matrix{4, 3, 0.0f};
    dataset.targets = Matrix{4, 2, 0.0f};
    dataset.labels = {0, 1, 0, 1};
    for (int row = 0; row < 4; ++row) {
      for (int column = 0; column < 3; ++column) {
        dataset.inputs.value_ref(row, column) = rng.uniform(-1.0f, 1.0f);
      }
      dataset.targets.value_ref(row, dataset.labels[static_cast<std::size_t>(row)]) = 1.0f;
    }
  }

  /// 当前参数下的交叉熵损失（用整批）。
  [[nodiscard]] auto loss() -> float {
    network.train_step(dataset, 0, 4, 0.0f, 0.0f, true);   // 学习率为 0：只算梯度不动参数
    return network.evaluate(dataset, true).loss;
  }
};

}  // namespace

// ── 算子层 ──

ST_TEST(zhiwang_legacy_matmul_and_shapes) {
  const Matrix left{2, 3, 1.0f};
  const Matrix right{3, 2, 2.0f};
  const Matrix product = zhiwang::matmul(left, right);
  ST_REQUIRE(product.rows == 2);
  ST_REQUIRE(product.cols == 2);
  // 每个元素 = 三个 1.0 乘三个 2.0 的和
  ST_CHECK(std::abs(product.value(0, 0) - 6.0f) < 1e-5f);

  // 形状不接时返回空矩阵，而不是写坏内存
  ST_CHECK(zhiwang::matmul(left, left).empty());
  ST_CHECK(zhiwang::add(left, right).empty());
}

ST_TEST(zhiwang_legacy_softmax_is_distribution) {
  Matrix logits{2, 3, 0.0f};
  logits.value_ref(0, 0) = 2.0f;
  logits.value_ref(0, 1) = 1.0f;
  logits.value_ref(1, 0) = -5.0f;
  const Matrix probabilities = zhiwang::softmax(logits);
  ST_REQUIRE(probabilities.rows == 2);
  for (int row = 0; row < 2; ++row) {
    float total = 0.0f;
    for (int column = 0; column < 3; ++column) {
      ST_CHECK(probabilities.value(row, column) >= 0.0f);
      total += probabilities.value(row, column);
    }
    ST_CHECK(std::abs(total - 1.0f) < 1e-5f);   // 数值下溢也不该破归一
  }
  // 极端值不该产出 NaN（`exp` 上溢会让整块像素变黑，最难查）
  Matrix extreme{1, 2, 0.0f};
  extreme.value_ref(0, 0) = -1000.0f;
  extreme.value_ref(0, 1) = 1000.0f;
  const Matrix saturated = zhiwang::softmax(extreme);
  ST_CHECK(std::isfinite(saturated.value(0, 0)));
  ST_CHECK(std::isfinite(saturated.value(0, 1)));
  ST_CHECK(saturated.value(0, 1) > 0.99f);
}

// ── 激活函数的导数（逐元素，用中心差分核） ──

ST_TEST(zhiwang_legacy_activation_derivatives_match_numeric) {
  constexpr float kEpsilon = 1e-2f;
  for (const Activation activation :
       {Activation::Relu, Activation::Tanh, Activation::Sigmoid}) {
    for (const float value : {-1.3f, -0.4f, 0.2f, 0.9f, 1.7f}) {
      Matrix high{1, 1, value + kEpsilon};
      Matrix low{1, 1, value - kEpsilon};
      const float numeric = (zhiwang::apply_activation(activation, high).value(0, 0) -
                             zhiwang::apply_activation(activation, low).value(0, 0)) /
                            (2.0f * kEpsilon);
      const Matrix point{1, 1, value};
      const Matrix activated = zhiwang::apply_activation(activation, point);
      const Matrix derivative = zhiwang::activation_derivative(activation, point, activated);
      const float analytic = derivative.value(0, 0);
      ST_CHECK(relative_error(analytic, numeric) < 2e-2f);
    }
  }
}

// ── 端到端：解析梯度 vs 数值梯度 ──

ST_TEST(zhiwang_legacy_network_gradients_match_numeric) {
  for (const bool use_tanh : {false, true}) {
    Fixture fixture{use_tanh};
    // 先跑一次训练步，让各层缓存（input_/pre_/output_）就位并把梯度写出来
    fixture.network.train_step(fixture.dataset, 0, 4, 0.0f, 0.0f, true);

    constexpr float kEpsilon = 8e-3f;
    int mismatches = 0;
    for (std::size_t layer_index = 0; layer_index < fixture.network.layer_count(); ++layer_index) {
      zhiwang::Layer* layer = fixture.network.layer_at(layer_index);
      ST_REQUIRE(layer != nullptr);
      const Matrix analytic = layer->weight_grad();
      ST_REQUIRE(analytic.rows == layer->fan_in());
      ST_REQUIRE(analytic.cols == layer->fan_out());
      for (int row = 0; row < layer->fan_in(); ++row) {
        for (int column = 0; column < layer->fan_out(); ++column) {
          const float original = layer->weights().value(row, column);
          layer->weights().value_ref(row, column) = original + kEpsilon;
          const float loss_high = fixture.loss();
          layer->weights().value_ref(row, column) = original - kEpsilon;
          const float loss_low = fixture.loss();
          layer->weights().value_ref(row, column) = original;
          const float numeric = (loss_high - loss_low) / (2.0f * kEpsilon);
          if (relative_error(analytic.value(row, column), numeric) >= 2e-2f) ++mismatches;
        }
      }
    }
    // 不是逐项断言：失败时要知道「错了多少项」，而 26 条同样的红字
    // 看不出是「全错」还是「边界附近几个值偏了」（ReLU 的 kink 会让个别点
    // 的数值梯度无定义——那是方法本身的误差，不是实现错）。
    ST_CHECK(mismatches == 0);
  }
}

// ── 训练真在学 ──

ST_TEST(zhiwang_legacy_training_reduces_loss_and_raises_accuracy) {
  Rng rng{777U};
  Dataset dataset = zhiwang::make_spiral_dataset(rng, 30, 3);
  ST_REQUIRE(dataset.inputs.rows == 90);
  Network network{};
  network.configure({2, 10, 10, 3}, {Activation::Relu, Activation::Relu, Activation::Softmax},
                    rng);
  // 配置必须真的建出 3 层：曾经这里只建出 1 层，而界面上一片空白、日志一声不响。
  ST_REQUIRE(network.layer_count() == 3);

  const float loss_before = network.evaluate(dataset, true).loss;
  zhiwang::Trainer trainer{};
  trainer.attach(dataset);
  trainer.set_learning_rate(0.05f);
  trainer.set_momentum(0.85f);
  trainer.set_batch_size(16);
  for (int step = 0; step < 600; ++step) trainer.step_once(network);

  const zhiwang::StepStats after = network.evaluate(dataset, true);
  // 损失明显下降（不是"降了一点点"：螺旋数据的初始损失约 1.1，学起来应当到 0.4 以下）
  ST_CHECK(after.loss < loss_before * 0.9f);
  ST_CHECK(after.loss < 0.9f);
  // 准确率必须显著高于随机猜（三类 = 33%）
  ST_CHECK(after.accuracy > 0.6f);
  // 参数有限：梯度爆炸会产出 inf/NaN，而那在界面上只是"节点色阶糊成一片"
  ST_CHECK(std::isfinite(network.weight_norm()));
  for (const zhiwang::Layer& layer : network.layers()) {
    for (const float value : layer.weights().data) ST_CHECK(std::isfinite(value));
  }
}

// ── 布局的可数事实 ──

ST_TEST(zhiwang_legacy_layout_places_every_node_distinctly) {
  zhiwang::LayoutParams params{};
  const std::vector<int> widths{2, 8, 8, 3};
  const zhiwang::GraphLayout layout = zhiwang::build_layout(widths, params);
  ST_REQUIRE(layout.layers.size() == widths.size());
  for (std::size_t index = 0; index < widths.size(); ++index) {
    ST_CHECK(static_cast<int>(layout.layers[index].size()) == widths[index]);
    // 同一层的节点不能落在同一个点上（重叠 = 视觉上少一个节点）
    for (std::size_t left = 0; left < layout.layers[index].size(); ++left) {
      for (std::size_t right = left + 1; right < layout.layers[index].size(); ++right) {
        const auto& a = layout.layers[index][left].position;
        const auto& b = layout.layers[index][right].position;
        const float dx = a.x - b.x;
        const float dy = a.y - b.y;
        const float dz = a.z - b.z;
        ST_CHECK(std::sqrt(dx * dx + dy * dy + dz * dz) > params.node_radius * 0.5f);
      }
    }
  }
  // 层沿 X 单调递增（从左到右 = 从输入到输出）
  for (std::size_t index = 1; index < layout.layer_x.size(); ++index) {
    ST_CHECK(layout.layer_x[index] > layout.layer_x[index - 1]);
  }
  // 边数 = 相邻层宽度的乘积之和（可视化上「画了多少条」要与这个数对得上）
  ST_CHECK(layout.edge_count() == 2u * 8u + 8u * 8u + 8u * 3u);
  ST_CHECK(layout.node_count() == 21u);
}

// ── 数据与可复现性 ──

ST_TEST(zhiwang_legacy_batch_wraps_and_keeps_size) {
  // 尾批必须回绕、批量始终取满：否则损失曲线会出现「每轮一次尖刺」的周期波形
  //（小批均值噪声大），而那在图上看起来像梯度爆炸。
  Rng rng{91U};
  Dataset dataset = zhiwang::make_spiral_dataset(rng, 5, 3);
  ST_REQUIRE(dataset.inputs.rows == 15);
  Network network{};
  network.configure({2, 6, 3}, {Activation::Relu, Activation::Softmax}, rng);
  zhiwang::Trainer trainer{};
  trainer.attach(dataset);
  trainer.set_batch_size(8);   // 与 15 行不整除：正是尾批会被截断的那个情形
  std::vector<float> losses{};
  for (int step = 0; step < 30; ++step) {
    ST_REQUIRE(trainer.step_once(network));
    losses.push_back(trainer.last_loss());
    // **直接断言批量大小**：截断实现下尾批会小于 8（15 行 + 批 8 → 第三批只剩 7）。
    // 只看损失趋势对两种实现都能通过（实测：回退成截断后那条趋势断言仍绿）——
    // 所以判据必须是“每步到底用了几个样本”这个可数事实。
    ST_CHECK(trainer.last_batch_count() == 8);
  }
  // 学得动：后 10 步的平均损失必须低于前 10 步
  float early = 0.0f;
  float late = 0.0f;
  for (int index = 0; index < 10; ++index) {
    early += losses[static_cast<std::size_t>(index)];
    late += losses[losses.size() - 1 - static_cast<std::size_t>(index)];
  }
  ST_CHECK(late < early);
  for (const float value : losses) ST_CHECK(std::isfinite(value));
}

ST_TEST(zhiwang_legacy_spiral_dataset_is_reproducible) {
  Rng first_rng{1234U};
  const Dataset first = zhiwang::make_spiral_dataset(first_rng, 10, 3);
  Rng second_rng{1234U};
  const Dataset second = zhiwang::make_spiral_dataset(second_rng, 10, 3);
  ST_REQUIRE(first.inputs.rows == second.inputs.rows);
  for (std::size_t index = 0; index < first.inputs.data.size(); ++index) {
    ST_CHECK(first.inputs.data[index] == second.inputs.data[index]);
  }
  // 每类样本数相等，且标签覆盖三类
  std::vector<int> counts(3, 0);
  for (const int label : first.labels) ++counts[static_cast<std::size_t>(label)];
  for (const int count : counts) ST_CHECK(count == 10);
}
