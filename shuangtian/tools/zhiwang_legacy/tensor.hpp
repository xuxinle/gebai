#pragma once

/// 最小张量引擎：二维矩阵 + 神经网络用得上的基础算子（前向与反向）。
///
/// ## 为什么自己写，而不是接一个推理库
///
/// 本应用的全部价值在**过程可见**：每个节点的激活值、每条边的权重与梯度都要能取出来
/// 上色、并随训练逐帧变色。推理库面向「输入→输出」，这些中间量要么取不到，要么取到的
/// 是一份与可视化无关的快照。而这里的规模只有几百个参数，`float` 手算既够快（每帧
/// 几百次乘加）又能逐项断言——反向正确性由 `tests/zhiwang_tensor_test.cpp` 的
/// **数值梯度检查**钉住（解析梯度 vs 中心差分）。
///
/// ## 约定
///
/// - 一律 `float`：与光栅层同精度口径，也避免 `-Wdouble-promotion`。
/// - 矩阵**行主序**、形状 `[rows, cols]`。向量写成 `[1, n]`（行向量）或 `[n, 1]`，
///   不设「裸一维」形态——少一种形态就少一类形状错。
/// - 形状不匹配**不写坏内存**：算不出就返回**空矩阵**（`empty()` 为真），由调用方判。
/// - 每个算子都有配套的 `*_grad` 原语；链式法则的组装在 `network.hpp`。
///
/// ## 与可视化层的关系
///
/// 可视化只读本文件产出的事实（`Layer::output` 的激活、`weights` 的数值、`*_grad`
/// 的梯度模长），**不在绘制代码里做任何前反向计算**——否则「看到的」与「算出的」
/// 会漂成两件事，而这正是这类演示最容易出的错。

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <random>
#include <string_view>
#include <utility>
#include <vector>

namespace zhiwang {

/// 行主序二维矩阵（形状 `[rows, cols]`，向量用 `[1,n]` / `[n,1]`）。
struct Matrix {
  int rows{0};
  int cols{0};
  std::vector<float> data{};

  Matrix() = default;
  Matrix(int row_count, int column_count, float value = 0.0f)
      : rows{row_count},
        cols{column_count},
        data(static_cast<std::size_t>(std::max(row_count, 0)) *
                 static_cast<std::size_t>(std::max(column_count, 0)),
             value) {}

  [[nodiscard]] auto empty() const noexcept -> bool { return rows <= 0 || cols <= 0; }
  [[nodiscard]] auto size() const noexcept -> std::size_t { return data.size(); }
  /// 元素个数（`rows * cols`），与 `size()` 同值，名字更贴近数学写法。
  [[nodiscard]] auto count() const noexcept -> std::size_t { return size(); }

  [[nodiscard]] auto value(int row, int column) const -> float {
    return data[static_cast<std::size_t>(row) * static_cast<std::size_t>(cols) +
                static_cast<std::size_t>(column)];
  }
  void set(int row, int column, float value) {
    data[static_cast<std::size_t>(row) * static_cast<std::size_t>(cols) +
         static_cast<std::size_t>(column)] = value;
  }
  /// 取引用以便原地累加（`m.value(r, c) += x` 不行，这里是 `m.at_mut` 的替代）。
  [[nodiscard]] auto value_ref(int row, int column) -> float& {
    return data[static_cast<std::size_t>(row) * static_cast<std::size_t>(cols) +
                static_cast<std::size_t>(column)];
  }

  void fill(float value) { std::fill(data.begin(), data.end(), value); }
  void zero() { fill(0.0f); }

  /// 整张矩阵的最大绝对值（可视化归一化用；空矩阵返回 0）。
  [[nodiscard]] auto max_abs() const noexcept -> float {
    float best = 0.0f;
    for (const float value : data) best = std::max(best, std::abs(value));
    return best;
  }
  /// 各行求和压成一行 `[1, cols]`（偏置梯度的形状就是它）。
  [[nodiscard]] auto column_sum() const -> Matrix {
    if (empty()) return Matrix{};
    Matrix result{1, cols, 0.0f};
    for (int row = 0; row < rows; ++row) {
      for (int column = 0; column < cols; ++column) result.value_ref(0, column) += value(row, column);
    }
    return result;
  }
};

// —— 基础算子 ——

/// 矩阵乘：`[m,k] × [k,n] → [m,n]`。维度不接返回空矩阵。
[[nodiscard]] inline auto matmul(const Matrix& left, const Matrix& right) -> Matrix {
  if (left.empty() || right.empty() || left.cols != right.rows) return Matrix{};
  Matrix result{left.rows, right.cols, 0.0f};
  for (int row = 0; row < left.rows; ++row) {
    for (int inner = 0; inner < left.cols; ++inner) {
      const float scale = left.value(row, inner);
      if (scale == 0.0f) continue;
      for (int column = 0; column < right.cols; ++column) {
        result.value_ref(row, column) += scale * right.value(inner, column);
      }
    }
  }
  return result;
}

/// 逐元素相加（形状必须完全一致）。
[[nodiscard]] inline auto add(const Matrix& left, const Matrix& right) -> Matrix {
  if (left.rows != right.rows || left.cols != right.cols) return Matrix{};
  Matrix result = left;
  for (std::size_t index = 0; index < result.data.size(); ++index) {
    result.data[index] += right.data[index];
  }
  return result;
}

/// 逐元素相乘（Hadamard）。
[[nodiscard]] inline auto hadamard(const Matrix& left, const Matrix& right) -> Matrix {
  if (left.rows != right.rows || left.cols != right.cols) return Matrix{};
  Matrix result = left;
  for (std::size_t index = 0; index < result.data.size(); ++index) {
    result.data[index] *= right.data[index];
  }
  return result;
}

[[nodiscard]] inline auto scale(const Matrix& source, float factor) -> Matrix {
  Matrix result = source;
  for (float& value : result.data) value *= factor;
  return result;
}

[[nodiscard]] inline auto transpose(const Matrix& source) -> Matrix {
  if (source.empty()) return Matrix{};
  Matrix result{source.cols, source.rows, 0.0f};
  for (int row = 0; row < source.rows; ++row) {
    for (int column = 0; column < source.cols; ++column) {
      result.value_ref(column, row) = source.value(row, column);
    }
  }
  return result;
}

/// 把一行偏置广播加到每一行上（`bias` 必须 `[1, cols]`）。
[[nodiscard]] inline auto add_bias(const Matrix& source, const Matrix& bias) -> Matrix {
  if (source.empty() || bias.rows != 1 || bias.cols != source.cols) return Matrix{};
  Matrix result = source;
  for (int row = 0; row < result.rows; ++row) {
    for (int column = 0; column < result.cols; ++column) {
      result.value_ref(row, column) += bias.value(0, column);
    }
  }
  return result;
}

// —— 激活函数 ——

enum class Activation : std::uint8_t {
  None,
  Relu,
  Tanh,
  Sigmoid,
  /// 行内归一。**只允许出现在输出层**：本引擎的反向把它与交叉熵融合
  /// （`softmax_cross_entropy_grad`），隐藏层用它会得到错梯度。
  Softmax,
};

[[nodiscard]] constexpr auto to_string(Activation activation) noexcept -> std::string_view {
  switch (activation) {
    case Activation::None: return "none";
    case Activation::Relu: return "relu";
    case Activation::Tanh: return "tanh";
    case Activation::Sigmoid: return "sigmoid";
    case Activation::Softmax: return "softmax";
  }
  return "none";
}

[[nodiscard]] constexpr auto activation_from_name(std::string_view name) noexcept
    -> std::optional<Activation> {
  if (name == "none") return Activation::None;
  if (name == "relu") return Activation::Relu;
  if (name == "tanh") return Activation::Tanh;
  if (name == "sigmoid") return Activation::Sigmoid;
  if (name == "softmax") return Activation::Softmax;
  return std::nullopt;
}

[[nodiscard]] inline auto sigmoid_of(float value) noexcept -> float {
  // 两侧截断：`exp(-x)` 在 x 很负时上溢成 inf，`1/(1+inf)` 虽然数学上是 0，
  // 但 inf 一旦扩散到梯度里就成 NaN（NaN 在像素上表现为整块黑，很难查）。
  if (value >= 0.0f) return 1.0f / (1.0f + std::exp(-value));
  const float shifted = std::exp(value);
  return shifted / (1.0f + shifted);
}

/// 行内 softmax（每行减自己的最大值，保证 `exp` 不上溢）。
[[nodiscard]] inline auto softmax(const Matrix& logits) -> Matrix {
  if (logits.empty()) return Matrix{};
  Matrix result{logits.rows, logits.cols, 0.0f};
  for (int row = 0; row < logits.rows; ++row) {
    float peak = logits.value(row, 0);
    for (int column = 1; column < logits.cols; ++column) {
      peak = std::max(peak, logits.value(row, column));
    }
    float total = 0.0f;
    for (int column = 0; column < logits.cols; ++column) {
      const float value = std::exp(logits.value(row, column) - peak);
      result.value_ref(row, column) = value;
      total += value;
    }
    if (total <= 0.0f) continue;  // 全零通道：保持全 0，不产出 NaN
    for (int column = 0; column < logits.cols; ++column) result.value_ref(row, column) /= total;
  }
  return result;
}

/// 逐元素激活（Softmax 按行归一）。
[[nodiscard]] inline auto apply_activation(Activation activation, const Matrix& pre) -> Matrix {
  if (pre.empty()) return Matrix{};
  switch (activation) {
    case Activation::None: return pre;
    case Activation::Softmax: return softmax(pre);
    case Activation::Relu: {
      Matrix result = pre;
      for (float& value : result.data) value = std::max(value, 0.0f);
      return result;
    }
    case Activation::Tanh: {
      Matrix result = pre;
      for (float& value : result.data) value = std::tanh(value);
      return result;
    }
    case Activation::Sigmoid: {
      Matrix result = pre;
      for (float& value : result.data) value = sigmoid_of(value);
      return result;
    }
  }
  return pre;
}

/// 激活函数的逐元素导数（**不**乘上游梯度；调用方做 Hadamard）。
///
/// Softmax 返回全 1：它的雅可比是稠密的，本引擎只在「softmax + 交叉熵」的融合
/// 形态里处理它（`softmax_cross_entropy_grad`），单独求导在这里没有正确含义。
[[nodiscard]] inline auto activation_derivative(Activation activation, const Matrix& pre,
                                                const Matrix& activated) -> Matrix {
  if (pre.empty() || activated.empty()) return Matrix{};
  if (pre.rows != activated.rows || pre.cols != activated.cols) return Matrix{};
  switch (activation) {
    case Activation::None:
    case Activation::Softmax: return Matrix{pre.rows, pre.cols, 1.0f};
    case Activation::Relu: {
      Matrix result{pre.rows, pre.cols, 0.0f};
      for (int row = 0; row < pre.rows; ++row) {
        for (int column = 0; column < pre.cols; ++column) {
          result.value_ref(row, column) = pre.value(row, column) > 0.0f ? 1.0f : 0.0f;
        }
      }
      return result;
    }
    case Activation::Tanh: {
      Matrix result = activated;
      for (float& value : result.data) value = 1.0f - value * value;
      return result;
    }
    case Activation::Sigmoid: {
      Matrix result = activated;
      for (float& value : result.data) value = value * (1.0f - value);
      return result;
    }
  }
  return Matrix{pre.rows, pre.cols, 1.0f};
}

// —— 损失 ——

/// 均方误差（对全部元素取平均）。
[[nodiscard]] inline auto mean_squared_error(const Matrix& predicted, const Matrix& target)
    -> float {
  if (predicted.rows != target.rows || predicted.cols != target.cols || predicted.empty()) {
    return 0.0f;
  }
  float total = 0.0f;
  for (std::size_t index = 0; index < predicted.data.size(); ++index) {
    const float difference = predicted.data[index] - target.data[index];
    total += difference * difference;
  }
  return total / static_cast<float>(predicted.data.size());
}

/// MSE 对预测值的梯度：`2(p - y) / N`。
[[nodiscard]] inline auto mean_squared_error_grad(const Matrix& predicted, const Matrix& target)
    -> Matrix {
  if (predicted.rows != target.rows || predicted.cols != target.cols || predicted.empty()) {
    return Matrix{};
  }
  const float factor = 2.0f / static_cast<float>(predicted.data.size());
  Matrix result = predicted;
  for (std::size_t index = 0; index < result.data.size(); ++index) {
    result.data[index] = (predicted.data[index] - target.data[index]) * factor;
  }
  return result;
}

/// softmax 的反向：给定输出的上游梯度 `g`（对**概率**求导），返回对**未归一 logits** 的梯度。
///
/// 行内 softmax 的雅可比是稠密的：`J^T g = p ⊙ (g - (g·p) 1)`。
/// 不写这一条就会出现「损失用概率算、梯度却当成 logits 的」这种错位——
/// 表现为训练**不降反升**，而数值上看不出任何 NaN。
[[nodiscard]] inline auto softmax_backward(const Matrix& probabilities, const Matrix& grad)
    -> Matrix {
  if (probabilities.rows != grad.rows || probabilities.cols != grad.cols || probabilities.empty()) {
    return Matrix{};
  }
  Matrix result{probabilities.rows, probabilities.cols, 0.0f};
  for (int row = 0; row < probabilities.rows; ++row) {
    float inner = 0.0f;
    for (int column = 0; column < probabilities.cols; ++column) {
      inner += grad.value(row, column) * probabilities.value(row, column);
    }
    for (int column = 0; column < probabilities.cols; ++column) {
      result.value_ref(row, column) = probabilities.value(row, column) * (grad.value(row, column) - inner);
    }
  }
  return result;
}

/// 行内 softmax + 交叉熵（多分类的定式损失，数值上等价于 -log p[正确类]）。
///
/// **入参是未归一 logits**（不是概率）：内部自己归一。把概率再传进来会变成
/// 「softmax 两次」，而损失仍是个合理的数——这类口径错位只能靠数值梯度检查发现。
[[nodiscard]] inline auto softmax_cross_entropy(const Matrix& logits, const Matrix& one_hot)
    -> float {
  if (logits.rows != one_hot.rows || logits.cols != one_hot.cols || logits.empty()) return 0.0f;
  const Matrix probabilities = softmax(logits);
  float total = 0.0f;
  for (std::size_t index = 0; index < probabilities.data.size(); ++index) {
    const float probability = probabilities.data[index];
    const float weight = one_hot.data[index];
    if (weight <= 0.0f) continue;
    // `max(p, 1e-7)`：标签置信为 0 时 `log(0) = -inf`，会把一条样本的损失变成 inf。
    total -= weight * std::log(std::max(probability, 1e-7f));
  }
  return total / static_cast<float>(logits.rows);
}

/// softmax + 交叉熵对**未归一 logits** 的梯度（已按批大小平均）：`(p - y) / batch`。
///
/// 这是整个引擎里最值得单独写一个函数的地方：`softmax` 的雅可比乘上交叉熵的导数，
/// 化简后正好是 `p - y`。手推一遍能省掉一次矩阵乘，也让输出层的反向少一层出错机会。
[[nodiscard]] inline auto softmax_cross_entropy_grad(const Matrix& logits, const Matrix& one_hot)
    -> Matrix {
  if (logits.rows != one_hot.rows || logits.cols != one_hot.cols || logits.empty()) {
    return Matrix{};
  }
  Matrix result = softmax(logits);
  const float factor = 1.0f / static_cast<float>(logits.rows);
  for (std::size_t index = 0; index < result.data.size(); ++index) {
    result.data[index] = (result.data[index] - one_hot.data[index]) * factor;
  }
  return result;
}

/// 一行里最大值的列号（分类准确率与「谁被点亮」都看它）。
[[nodiscard]] inline auto argmax_row(const Matrix& source, int row) -> int {
  if (source.empty() || row < 0 || row >= source.rows) return -1;
  int best = 0;
  for (int column = 1; column < source.cols; ++column) {
    if (source.value(row, column) > source.value(row, best)) best = column;
  }
  return best;
}

// —— 随机初始化 ——

/// 可复现的随机源：同一 seed 出同一张网络（可视化要能重放同一条训练曲线）。
class Rng {
 public:
  explicit Rng(std::uint32_t seed = 20260101U) : engine_{seed} {}

  [[nodiscard]] auto uniform(float low, float high) -> float {
    std::uniform_real_distribution<float> distribution{low, high};
    return distribution(engine_);
  }
  [[nodiscard]] auto normal() -> float {
    std::normal_distribution<float> distribution{0.0f, 1.0f};
    return distribution(engine_);
  }
  void reseed(std::uint32_t seed) { engine_.seed(seed); }

 private:
  std::mt19937 engine_;
};

/// 权重初始化：ReLU 层用 He（√(2/in)），其余用 Xavier（√(1/in)）。
///
/// 为何要区分：ReLU 把一半激活压成 0，方差按 1/2 衰减，沿用 Xavier 会让靠后的层
/// 激活整体趋零——可视化上就是「越深的层越暗」，看着像训练失败，实际是初始化口径不对。
[[nodiscard]] inline auto init_weights(Rng& rng, int fan_in, int fan_out, bool relu_like)
    -> Matrix {
  if (fan_in <= 0 || fan_out <= 0) return Matrix{};
  const float stddev = std::sqrt((relu_like ? 2.0f : 1.0f) / static_cast<float>(fan_in));
  Matrix result{fan_in, fan_out, 0.0f};
  for (float& value : result.data) value = rng.normal() * stddev;
  return result;
}

}  // namespace zhiwang
