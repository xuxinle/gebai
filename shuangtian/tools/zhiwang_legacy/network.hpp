#pragma once

/// 网络模型：层 = 权重 + 偏置 + 激活，网络 = 层的序列。
///
/// ## 为什么是「层的对象」而不是「几个矩阵」
///
/// 可视化要给**每一个节点**上色（该节点此刻的激活）、给**每一条边**定粗细（该权重的
/// 绝对值），所以层与节点必须是**有身份的实体**：层的名字、节点的下标都要稳定，才能
/// 在刷新之间对应到同一块像素。矩阵只做数学容器，身份挂在 `Layer` 上。
///
/// 同一份结构也留给下一阶段的**动态演进**：演进做的是「增/删节点与边、改激活函数」，
/// 那些操作全部落在 `Layer` 这一级（`insert_node` / `drop_node` 之类），不需要重写
/// 前后向。因此这里刻意**不用**「一次 matmul 到底」的紧凑写法。
///
/// ## 分工
///
/// - `tensor.hpp`：纯数学（算子与导数），可独立单测。
/// - 本文件：把算子串成网络、累计梯度、更新参数、跑训练步。
/// - `zhiwang_view.*`：只读这里的事实画图，**不做任何前后向计算**。
///
/// ## 反向的组装方式
///
/// 反向从输出层往前逐层传播「上游梯度」：每层先按激活函数求本地导数（Hadamard），
/// 再乘权重转置得到对输入的上游梯度，同时累计权重/偏置梯度。Softmax 层例外——
/// 它只与交叉熵配对，梯度由 `softmax_cross_entropy_grad` 直接给出（融合形式），
/// 因此本引擎把「输出层用 softmax」与「损失用交叉熵」绑成一条路径（`Trainer`）。

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tensor.hpp"

namespace zhiwang {

/// 一层全连接：`output = activation(input × W + b)`。
class Layer {
 public:
  Layer() = default;
  Layer(std::string title, int fan_in, int fan_out, Activation activation)
      : title_{std::move(title)},
        fan_in_{fan_in},
        fan_out_{fan_out},
        activation_{activation},
        weights_{fan_in, fan_out, 0.0f},
        bias_{1, fan_out, 0.0f},
        weight_grad_{fan_in, fan_out, 0.0f},
        bias_grad_{1, fan_out, 0.0f},
        input_{},
        pre_{},
        output_{} {}

  [[nodiscard]] auto title() const -> const std::string& { return title_; }
  void set_title(std::string title) { title_ = std::move(title); }
  [[nodiscard]] auto fan_in() const noexcept -> int { return fan_in_; }
  [[nodiscard]] auto fan_out() const noexcept -> int { return fan_out_; }
  [[nodiscard]] auto activation() const noexcept -> Activation { return activation_; }
  void set_activation(Activation activation) noexcept { activation_ = activation; }

  [[nodiscard]] auto weights() -> Matrix& { return weights_; }
  [[nodiscard]] auto weights() const -> const Matrix& { return weights_; }
  [[nodiscard]] auto bias() -> Matrix& { return bias_; }
  [[nodiscard]] auto bias() const -> const Matrix& { return bias_; }
  [[nodiscard]] auto weight_grad() const -> const Matrix& { return weight_grad_; }
  [[nodiscard]] auto bias_grad() const -> const Matrix& { return bias_grad_; }

  /// 最近一次前向的输入 / 激活前 / 激活后（可视化与反向都用它）。
  [[nodiscard]] auto input() const -> const Matrix& { return input_; }
  [[nodiscard]] auto pre_activation() const -> const Matrix& { return pre_; }
  [[nodiscard]] auto output() const -> const Matrix& { return output_; }

  /// 前向（会写入 `input_`/`pre_`/`output_`）。
  auto forward(const Matrix& input) -> const Matrix& {
    input_ = input;
    pre_ = add_bias(matmul(input_, weights_), bias_);
    output_ = apply_activation(activation_, pre_);
    return output_;
  }

  /// 反向：给定输出的上游梯度，返回输入的上游梯度，并**累加**权重/偏置梯度。
  ///
  /// `accumulate = false` 时先清零再写（一个训练步的第一次反应用它）。
  /// softmax **不在**这里求导（见文件头）：若被这样调用，本地导数按全 1 处理，
  /// 调用方必须自己给对上游梯度。
  auto backward(const Matrix& output_grad, bool accumulate) -> Matrix {
    if (output_.empty() || output_grad.rows != output_.rows || output_grad.cols != output_.cols) {
      return Matrix{};
    }
    const Matrix local = activation_derivative(activation_, pre_, output_);
    const Matrix delta = hadamard(output_grad, local);
    if (accumulate) {
      weight_grad_ = add(weight_grad_, matmul(transpose(input_), delta));
      bias_grad_ = add(bias_grad_, delta.column_sum());
    } else {
      weight_grad_ = matmul(transpose(input_), delta);
      bias_grad_ = delta.column_sum();
    }
    return matmul(delta, transpose(weights_));
  }

  /// 直接设置输出的上游梯度（softmax + 交叉熵的融合路径用）。
  ///
  /// 它跳过了激活函数的本地导数：`logits_grad` 已经是「对未归一 logits」的梯度，
  /// 再乘一次 softmax 的导数就错了。
  auto backward_from_logits(const Matrix& logits_grad, bool accumulate) -> Matrix {
    if (logits_grad.rows != output_.rows || logits_grad.cols != output_.cols) return Matrix{};
    if (accumulate) {
      weight_grad_ = add(weight_grad_, matmul(transpose(input_), logits_grad));
      bias_grad_ = add(bias_grad_, logits_grad.column_sum());
    } else {
      weight_grad_ = matmul(transpose(input_), logits_grad);
      bias_grad_ = logits_grad.column_sum();
    }
    return matmul(logits_grad, transpose(weights_));
  }

  void zero_grad() {
    weight_grad_.zero();
    bias_grad_.zero();
  }

  /// 形状变了（生长/剪枝）之后重建优化器状态与缓存。
  ///
  /// 为什么必须调：动量矩阵的形状绑定旧的列数，不重建的话下一次
  /// `apply_gradients` 会按旧形状逐元素写——写越界或漏写都是静默的。
  void reset_optimizer_state() {
    velocity_w_ = Matrix{};
    velocity_b_ = Matrix{};
    weight_grad_ = Matrix{weights_.rows, weights_.cols, 0.0f};
    bias_grad_ = Matrix{1, bias_.cols, 0.0f};
    input_ = Matrix{};
    pre_ = Matrix{};
    output_ = Matrix{};
  }

  /// 直接替换权重（加深时插入恒等层用；会同步重置优化器状态）。
  void reset_weights(Matrix weights, Matrix bias) {
    weights_ = std::move(weights);
    bias_ = std::move(bias);
    fan_in_ = weights_.rows;
    fan_out_ = weights_.cols;
    reset_optimizer_state();
  }

  /// 一个 SGD 步（带动量）。`momentum` 为 0 即纯 SGD。
  ///
  /// 动量存在的理由与可视化直接相关：纯 SGD 下损失曲线抖得厉害，逐帧上色的激活
  /// 也跟着抖，「网络在学」这件事反而看不清。
  void apply_gradients(float learning_rate, float momentum) {
    if (weights_.empty() || weight_grad_.rows != weights_.rows ||
        weight_grad_.cols != weights_.cols) {
      return;
    }
    if (velocity_w_.rows != weights_.rows || velocity_w_.cols != weights_.cols) {
      velocity_w_ = Matrix{weights_.rows, weights_.cols, 0.0f};
      velocity_b_ = Matrix{1, weights_.cols, 0.0f};
    }
    for (std::size_t index = 0; index < weights_.data.size(); ++index) {
      velocity_w_.data[index] = momentum * velocity_w_.data[index] - learning_rate * weight_grad_.data[index];
      weights_.data[index] += velocity_w_.data[index];
    }
    for (std::size_t index = 0; index < bias_.data.size() && index < bias_grad_.data.size(); ++index) {
      velocity_b_.data[index] = momentum * velocity_b_.data[index] - learning_rate * bias_grad_.data[index];
      bias_.data[index] += velocity_b_.data[index];
    }
  }

  /// 参数规模（状态栏与「这一层多大」的显示都用它）。
  [[nodiscard]] auto parameter_count() const noexcept -> std::size_t {
    return weights_.size() + bias_.size();
  }

  /// 权重矩阵里**绝对值最大**的那一项（画边时用来归一化粗细）。
  [[nodiscard]] auto weight_scale() const noexcept -> float { return weights_.max_abs(); }
  /// 梯度矩阵里绝对值最大的一项（「这一层还在学吗」的量尺）。
  [[nodiscard]] auto gradient_scale() const noexcept -> float { return weight_grad_.max_abs(); }

 private:
  std::string title_{};
  int fan_in_{0};
  int fan_out_{0};
  Activation activation_{Activation::Relu};

  Matrix weights_{};
  Matrix bias_{};
  Matrix weight_grad_{};
  Matrix bias_grad_{};
  Matrix velocity_w_{};
  Matrix velocity_b_{};

  Matrix input_{};
  Matrix pre_{};
  Matrix output_{};
};

/// 一份可复现的数据集：本应用用「三色螺旋」——二维输入、三类标签。
///
/// 为什么是螺旋而不是 XOR：XOR 只有 4 个点，隐藏层再多的容量也「一眼看完」，
/// 可视化上分不出「网络学到了结构」与「背下了四个点」。螺旋的类间边界是弯的，
/// 判据肉眼可辨（决策面/激活分布随训练从糊成一片到分得开）。
struct Dataset {
  Matrix inputs{};   ///< `[samples, 2]`
  Matrix targets{};  ///< `[samples, classes]`（one-hot）
  std::vector<int> labels{};   ///< 每行的正确类（画散点与算准确率）
  int classes{0};
};

/// 生成三臂螺旋：每类 `per_class` 个点，半径随角度线性增长并加一点抖动。
///
/// **行顺序在生成后打乱**：按类别依次生成会把同一类的样本挤在一起，
/// 于是训练时「取一段连续行」的批次经常整批同色——损失曲线会出现周期性尖刺、
/// 准确率在 0 与 100% 之间跳（曾经被误判成「学习率太大」）。
/// 乱序是训练正确性的一部分，不是好看。
///
/// ## 四个参数各管什么
///
/// - `per_class`：每类点数（太少的话网络在背样本而不是学结构）
/// - `classes`：类别数（也是输出层宽度）
/// - `noise`：沿臂的**横向**抖动幅度（径向不加噪：半径本身携带「沿臂进度」这个信息，
///   动了它就等于给标签添了矛盾样本）
/// - `noise` 随半径放大：靠近圆心的点互相靠得很近，同量级抖动会把三类搅在一起；
///   外圈本来就散，不放大则看不出泛化。
[[nodiscard]] inline auto make_spiral_dataset(Rng& rng, int per_class, int classes,
                                             float noise = 0.08f) -> Dataset {
  const int total = std::max(per_class, 0) * std::max(classes, 0);
  Dataset dataset{};
  if (total <= 0) return dataset;
  dataset.classes = classes;
  dataset.inputs = Matrix{total, 2, 0.0f};
  dataset.targets = Matrix{total, classes, 0.0f};
  dataset.labels.assign(static_cast<std::size_t>(total), 0);

  int row = 0;
  for (int class_index = 0; class_index < classes; ++class_index) {
    for (int step = 0; step < per_class; ++step) {
      // 每类各占一条臂，臂内 t 从 0 走到 1。
      const float t = static_cast<float>(step) / static_cast<float>(std::max(per_class - 1, 1));
      const float radius = 0.15f + 0.85f * t;
      const float angle =
          2.0f * 3.14159265358979f * (static_cast<float>(class_index) / static_cast<float>(classes)) +
          2.2f * t;
      const float jitter_x = rng.uniform(-noise, noise) * (0.3f + t);
      const float jitter_y = rng.uniform(-noise, noise) * (0.3f + t);
      dataset.inputs.value_ref(row, 0) = radius * std::sin(angle) + jitter_x;
      dataset.inputs.value_ref(row, 1) = radius * std::cos(angle) + jitter_y;
      dataset.targets.value_ref(row, class_index) = 1.0f;
      dataset.labels[static_cast<std::size_t>(row)] = class_index;
      ++row;
    }
  }

  // 洗牌（同一种子下可复现：交换只取决于 rng 的序列）
  for (std::size_t index = dataset.labels.size(); index-- > 1;) {
    // `uniform(0, index)` 可能恰好返回 index（闭区间），夹到 `index - 1` 以内
    const std::size_t drawn = static_cast<std::size_t>(
        rng.uniform(0.0f, static_cast<float>(index)));
    const std::size_t swap_index = std::min(drawn, index - 1);
    std::swap(dataset.labels[index], dataset.labels[swap_index]);
    for (int column = 0; column < dataset.inputs.cols; ++column) {
      std::swap(dataset.inputs.value_ref(static_cast<int>(index), column),
                dataset.inputs.value_ref(static_cast<int>(swap_index), column));
    }
    for (int column = 0; column < dataset.targets.cols; ++column) {
      std::swap(dataset.targets.value_ref(static_cast<int>(index), column),
                dataset.targets.value_ref(static_cast<int>(swap_index), column));
    }
  }
  return dataset;
}

/// 一条训练样本的前向记录（可视化直接读它上色）。
struct ProbeTrace {
  Matrix input{};
  /// 每层激活后的值（长度 = 层数；`[classes]` 的输出层就是分类概率）。
  std::vector<Matrix> activations{};
  std::vector<Matrix> pre_activations{};
  int predicted{-1};
};

/// 一次训练步的统计（状态栏与曲线）。
struct StepStats {
  float loss{0.0f};
  float accuracy{0.0f};
  std::uint64_t step{0};
  /// 这一步**实际**用了几个样本。
  ///
  /// 为何要报它：批量如果把越界部分截掉，尾批只剩几个样本，损失均值噪声变成“每轮一次
  /// 尖刺”——看着像梯度爆炸。这个字段让“批大小恒等于设的值”成为一条可断言的事实
  /// （只看损失趋势的话，两种实现都能通过）。
  int batch_count{0};
};

/// 网络：层的序列 + 训练状态。
///
/// 「拓扑」是 `layers_` 的长度与各层 `fan_out()`；改拓扑（演进阶段）会同步重建
/// 相邻层的形状。本版只提供固定的 `configure`，但所有状态都挂在层上——
/// 演进时不需要动可视化代码。
class Network {
 public:
  Network() = default;

  /// 按形状重建：`shape = {2, 8, 8, 3}` + `activations` 逐层给出激活函数。
  ///
  /// `activations` 允许**少给一层**：少了就自动补 `Softmax`（输出层与交叉熵配套）。
  /// 早期版本把「少给一层」写成了「多给一层」的判定，于是常规写法（每层都给）反而
  /// 被判非法、整个网络建不出来——症状是界面上一片空白而日志一条错也没有。
  void configure(std::vector<int> shape, std::vector<Activation> activations, Rng& rng) {
    layers_.clear();
    if (shape.size() < 2) return;
    if (activations.size() + 2 == shape.size()) activations.push_back(Activation::Softmax);
    if (activations.size() != shape.size() - 1) return;
    for (std::size_t index = 0; index + 1 < shape.size(); ++index) {
      const int fan_in = shape[index];
      const int fan_out = shape[index + 1];
      const Activation activation = activations[index];
      const std::string title = std::format("L{}", index);
      Layer layer{title, fan_in, fan_out, activation};
      layer.weights() = init_weights(rng, fan_in, fan_out, activation == Activation::Relu);
      layer.bias().fill(0.02f);   // 极小的正偏置：全零偏置下 ReLU 层有一部分永远不激活
      layers_.push_back(std::move(layer));
    }
  }

  [[nodiscard]] auto empty() const noexcept -> bool { return layers_.empty(); }
  [[nodiscard]] auto layer_count() const noexcept -> std::size_t { return layers_.size(); }
  [[nodiscard]] auto layers() -> std::vector<Layer>& { return layers_; }
  [[nodiscard]] auto layers() const -> const std::vector<Layer>& { return layers_; }
  [[nodiscard]] auto layer_at(std::size_t index) -> Layer* {
    return index < layers_.size() ? &layers_[index] : nullptr;
  }
  [[nodiscard]] auto layer_at(std::size_t index) const -> const Layer* {
    return index < layers_.size() ? &layers_[index] : nullptr;
  }

  /// 在 `index` 处插入一层（加深用）。要求新层与上下层的宽度接得上。
  ///
  /// 返回是否插入成功；**不校验函数是否不变**——那是调用方（`Plasticity`）的责任，
  /// 它插入的是恒等映射，并用数值测试钉住“插入前后输出逐位相同”。
  auto insert_layer(std::size_t index, Layer layer) -> bool {
    if (index > layers_.size()) return false;
    if (index > 0) {
      const Layer& below = layers_[index - 1];
      if (below.fan_out() != layer.fan_in()) return false;
    }
    if (index < layers_.size()) {
      const Layer& above = layers_[index];
      if (layer.fan_out() != above.fan_in()) return false;
    }
    layers_.insert(layers_.begin() + static_cast<std::ptrdiff_t>(index), std::move(layer));
    // 插入后重标各层标题（L0/L1/… 跟着位置走，可视化上不会出现重复的层号）
    for (std::size_t position = 0; position < layers_.size(); ++position) {
      layers_[position].set_title(std::format("L{}", position));
    }
    return true;
  }
  [[nodiscard]] auto input_size() const noexcept -> int {
    return layers_.empty() ? 0 : layers_.front().fan_in();
  }
  [[nodiscard]] auto output_size() const noexcept -> int {
    return layers_.empty() ? 0 : layers_.back().fan_out();
  }
  [[nodiscard]] auto parameter_count() const noexcept -> std::size_t {
    std::size_t total = 0;
    for (const Layer& layer : layers_) total += layer.parameter_count();
    return total;
  }

  /// 前向（记录每层激活，供可视化读）。
  auto forward(const Matrix& input) -> Matrix {
    Matrix current = input;
    for (Layer& layer : layers_) current = layer.forward(current);
    return current;
  }

  /// 一次探针前向（单样本），返回可视化要的全部中间量。
  [[nodiscard]] auto probe(const Matrix& sample) const -> ProbeTrace {
    ProbeTrace trace{};
    trace.input = sample;
    if (layers_.empty()) return trace;
    // 前向会写层的缓存，这里必须走一次非 const 路径；`probe` 因此是「只读语义、
    // 内部复用层缓存」的方法——调用方把它当作查询用即可（本应用单线程）。
    Matrix current = sample;
    for (auto& layer : const_cast<std::vector<Layer>&>(layers_)) {
      current = layer.forward(current);
      trace.pre_activations.push_back(layer.pre_activation());
      trace.activations.push_back(current);
    }
    if (!current.empty()) trace.predicted = argmax_row(current, 0);
    return trace;
  }

  /// 整批的损失与准确率（训练曲线与状态栏）。
  [[nodiscard]] auto evaluate(const Dataset& dataset, bool use_cross_entropy) const -> StepStats {
    StepStats stats{};
    if (dataset.inputs.empty() || layers_.empty()) return stats;
    const Matrix outputs = const_cast<Network*>(this)->forward(dataset.inputs);
    if (outputs.empty()) return stats;
    // 与 `train_step` 同口径：损失与概率都从未归一 logits 出发
    const Matrix& logits = layers_.back().pre_activation();
    const Matrix probabilities = softmax(logits);
    float loss = 0.0f;
    int correct = 0;
    // 损失在**双精度**里累加：交叉熵单样本约 1.1，四项相加后的 float 舍入
    // 相对误差约 1e-7，而数值梯度检查用的是两次损失之差（量级 1e-5）——
    // 用 float 累加时那个差会被舍入噪声吃掉一半，梯度检查会随机红。
    double loss_accumulator = 0.0;
    for (int row = 0; row < logits.rows; ++row) {
      const int predicted = argmax_row(probabilities, row);
      const int truth = dataset.labels[static_cast<std::size_t>(row)];
      if (predicted == truth) ++correct;
      if (use_cross_entropy) {
        loss_accumulator -= std::log(static_cast<double>(std::max(probabilities.value(row, truth), 1e-7f)));
      } else {
        for (int column = 0; column < logits.cols; ++column) {
          // MSE 对比的是概率与 one-hot（与 `train_step` 的 MSE 路径一致）
          const double difference = static_cast<double>(probabilities.value(row, column)) -
                                    static_cast<double>(dataset.targets.value(row, column));
          loss_accumulator += difference * difference;
        }
      }
    }
    const double normalization = use_cross_entropy ? 1.0 : static_cast<double>(logits.cols);
    loss = static_cast<float>(loss_accumulator /
                             static_cast<double>(std::max(logits.rows, 1)) / normalization);
    stats.loss = loss;
    stats.accuracy = static_cast<float>(correct) / static_cast<float>(std::max(logits.rows, 1));
    return stats;
  }

  /// 整批梯度 + 更新一步。
  auto train_step(const Dataset& dataset, std::size_t batch_offset, int batch_size,
                  float learning_rate, float momentum, bool use_cross_entropy) -> StepStats {
    StepStats stats{};
    if (layers_.empty() || dataset.inputs.empty()) return stats;
    const int total = dataset.inputs.rows;
    batch_size = std::clamp(batch_size, 1, total);
    const int start = static_cast<int>(batch_offset % static_cast<std::size_t>(total));
    // **批量始终取满**：越界部分回绕到开头。
    //
    // 曾经写的是「截到数据集末尾」（`min(batch, total - start)`），于是每轮的**尾批**只剩
    // 几个样本——损失是这批的平均，小批的均值噪声大得多，表现为「每轮一次尖刺」的
    // 周期波形（看着像梯度爆炸，实际是采样口径）。回绕既消掉尖刺，也让“批大小”这个
    // 参数真的恒等于用户设的值。
    const int count = batch_size;
    stats.batch_count = count;

    Matrix batch_input{count, dataset.inputs.cols, 0.0f};
    Matrix batch_target{count, dataset.targets.cols, 0.0f};
    for (int row = 0; row < count; ++row) {
      const int source = (start + row) % total;
      for (int column = 0; column < dataset.inputs.cols; ++column) {
        batch_input.value_ref(row, column) = dataset.inputs.value(source, column);
      }
      for (int column = 0; column < dataset.targets.cols; ++column) {
        batch_target.value_ref(row, column) = dataset.targets.value(source, column);
      }
    }

    const Matrix outputs = forward(batch_input);
    if (outputs.empty()) return stats;

    // 梯度在**步首**清零，步尾保留——两个后果都重要：
    // · 步首清：本步的梯度从零开始累加（与 `accumulate` 语义一致）；
    // · 步尾**不**清：`gradient_scale()` 才能报出「这一层刚刚的梯度有多大」，
    //   那正是可视化里「这层还在学吗」的判据。曾经写在步尾清零，
    //   于是那个指标恒为 0（而界面上看不出任何异常）。
    for (Layer& layer : layers_) layer.zero_grad();

    // 损失与输出层梯度
    //
    // **口径必须统一在「未归一 logits」上**：`forward()` 返回的是最后一层激活后的
    // 值（输出层是 softmax → 概率）。交叉熵及其融合梯度要的是 logits，所以这里
    // 取该层的 `pre_activation()`。曾经直接拿 `logits`（实际是概率）去算，
    // 症状是损失曲线剧烈尖刺、准确率恒为 0，而数值上没有任何 NaN。
    const Layer& output_layer = layers_.back();
    const Matrix& logits = output_layer.pre_activation();
    Matrix upstream{};
    if (use_cross_entropy) {
      stats.loss = softmax_cross_entropy(logits, batch_target);
      upstream = softmax_cross_entropy_grad(logits, batch_target);
    } else {
      // MSE 路径：损失对**概率**求梯度，再过一道 softmax 的反向
      const Matrix probabilities_for_loss = softmax(logits);
      stats.loss = mean_squared_error(probabilities_for_loss, batch_target);
      upstream = softmax_backward(
          probabilities_for_loss, mean_squared_error_grad(probabilities_for_loss, batch_target));
    }

    // 反向：输出层走 logits 直给，隐藏层走链式（步首已清零，一律累加）
    for (std::size_t index = layers_.size(); index-- > 0;) {
      Layer& layer = layers_[index];
      if (index + 1 == layers_.size()) {
        upstream = layer.backward_from_logits(upstream, true);
      } else {
        upstream = layer.backward(upstream, true);
      }
    }

    for (Layer& layer : layers_) layer.apply_gradients(learning_rate, momentum);

    // 这一步的分类准确率（用同一批）
    const Matrix probabilities = softmax(logits);
    int correct = 0;
    for (int row = 0; row < count; ++row) {
      const int source = (start + row) % total;
      if (argmax_row(probabilities, row) == dataset.labels[static_cast<std::size_t>(source)]) {
        ++correct;
      }
    }
    stats.accuracy = static_cast<float>(correct) / static_cast<float>(std::max(count, 1));
    return stats;
  }

  /// 权重的整体模长（「网络是不是在长大」的粗量；演进阶段会用到）。
  [[nodiscard]] auto weight_norm() const -> float {
    float total = 0.0f;
    for (const Layer& layer : layers_) {
      for (const float value : layer.weights().data) total += value * value;
    }
    return std::sqrt(total);
  }

 private:
  std::vector<Layer> layers_{};
};

/// 训练驱动：把「按步训练」与「按时间推进」分开，可视化才有稳定的刷新节奏。
///
/// 为什么不让渲染线程自己算训练：绘制一帧的预算必须只花在画上。训练步由主循环
/// **按时间配额**推进（每帧至多若干步），渲染只读当前状态——两侧互不阻塞，
/// 帧率也就不会被训练量拖垮。
class Trainer {
 public:
  Trainer() = default;

  void attach(Dataset dataset) {
    dataset_ = std::move(dataset);
    loss_history_.clear();
    step_ = 0;
    epoch_ = 0;
    last_offset_ = 0;
  }

  [[nodiscard]] auto dataset() const -> const Dataset& { return dataset_; }
  [[nodiscard]] auto step() const noexcept -> std::uint64_t { return step_; }
  [[nodiscard]] auto epoch() const noexcept -> int { return epoch_; }
  [[nodiscard]] auto last_loss() const noexcept -> float { return last_loss_; }
  [[nodiscard]] auto last_accuracy() const noexcept -> float { return last_accuracy_; }
  /// 上一步实际用的样本数（批大小若被截断，这里会小于设定值——是可断言的事实）。
  [[nodiscard]] auto last_batch_count() const noexcept -> int { return last_batch_count_; }
  [[nodiscard]] auto loss_history() const -> const std::vector<double>& { return loss_history_; }

  void set_learning_rate(float value) { learning_rate_ = value; }
  [[nodiscard]] auto learning_rate() const noexcept -> float { return learning_rate_; }
  void set_momentum(float value) { momentum_ = value; }
  [[nodiscard]] auto momentum() const noexcept -> float { return momentum_; }
  void set_batch_size(int value) { batch_size_ = std::max(value, 1); }
  [[nodiscard]] auto batch_size() const noexcept -> int { return batch_size_; }
  void set_paused(bool paused) { paused_ = paused; }
  [[nodiscard]] auto paused() const noexcept -> bool { return paused_; }
  [[nodiscard]] auto running() const noexcept -> bool { return !paused_ && !dataset_.inputs.empty(); }

  /// 跑一步；返回 false 表示没有数据可训。
  ///
  /// 注意：批指针在**本步开始前**推进（所以第一步用的不是 offset 0 那一批）——
  /// 这是刻意保留的（与损失曲线的起点对齐），不是循环变量错位。
  auto step_once(Network& network) -> bool {
    if (dataset_.inputs.empty() || network.empty()) return false;
    const int total = dataset_.inputs.rows;
    const std::size_t advance = static_cast<std::size_t>(batch_size_);
    const std::size_t next_offset = last_offset_ + advance;
    if (next_offset >= static_cast<std::size_t>(total)) ++epoch_;
    last_offset_ = next_offset % static_cast<std::size_t>(total);
    const StepStats stats = network.train_step(dataset_, last_offset_, batch_size_, learning_rate_,
                                               momentum_, use_cross_entropy_);
    last_loss_ = stats.loss;
    last_accuracy_ = stats.accuracy;
    last_batch_count_ = stats.batch_count;
    ++step_;
    // 曲线按步采样：每步都存会让曲线在几万步后变成一条糊线
    if (step_ % kHistoryStride == 0 || loss_history_.empty()) {
      loss_history_.push_back(static_cast<double>(stats.loss));
      if (loss_history_.size() > kHistoryCapacity) loss_history_.erase(loss_history_.begin());
    }
    return true;
  }

  /// 重算整库指标（状态栏里的「全局损失/准确率」，比单批更稳）。
  void refresh_metrics(const Network& network) {
    const StepStats stats = network.evaluate(dataset_, use_cross_entropy_);
    last_loss_ = stats.loss;
    last_accuracy_ = stats.accuracy;
  }

 private:
  static constexpr std::uint64_t kHistoryStride = 4;
  static constexpr std::size_t kHistoryCapacity = 240;

  Dataset dataset_{};
  std::uint64_t step_{0};
  int epoch_{0};
  std::size_t last_offset_{0};
  float last_loss_{0.0f};
  float last_accuracy_{0.0f};
  int last_batch_count_{0};
  float learning_rate_{0.06f};
  float momentum_{0.85f};
  int batch_size_{16};
  bool paused_{false};
  bool use_cross_entropy_{true};
  std::vector<double> loss_history_{};
};

}  // namespace zhiwang
