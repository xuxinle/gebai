#pragma once

/// 织网（zhiwang）· **AI 控制面**（`#zhiwang` 元素）。
///
/// ## 为什么需要它
///
/// 织网原本只有**画布级**控制面（`#zhiwang-view` 的相机与选中）——AI 能转视角、能截图，
/// 却动不了它真正的主角：**训练本身**。而"动态神经模型"的价值全在训练过程里
/// （换算法、步步看损失、改结构、看某条边学成了什么形状），只靠相机等于让人
/// 站在实验室门外。
///
/// 所以这个元素的定位是**实验台的动作面**：把界面上那十几个按钮（+1 步 / 重置 /
/// 算法切换 / 步幅 / 展开 / 加节点 / 剪零边 / 重启搜索）变成可被脚本寻址的属性与动作，
/// 并把模型内部状态（拓扑、每条边的曲线、参数向量、损失）变成可读的 JSON。
///
/// ## 与 `#zhiwang-view` 的分工
///
/// | 元素 | 面 |
/// |---|---|
/// | `#zhiwang-view` | **看**：相机（yaw/pitch/distance）、命中（picked_edge/picked_node）、数据流相位 |
/// | `#zhiwang`（本元素） | **算**：训练步进、算法、超参、结构生长、参数读写、指标 |
///
/// 两者共享同一个 `GraphNet`（视图只是它的投影），不存在"模型一套、画面一套"。
///
/// ## 为什么 `evaluate` 这个动作是核心
///
/// 织网的参数面是一个**纯黑箱函数**（给参数向量 → 给整库损失），学习器就是这么做的
/// （见 `learners.hpp`）。把这条通道对脚本开放之后，外部就可以自己写搜索策略：
/// 读 `params` → 改一批 → `evaluate` 看损失 → 决定收不收。这不是"绕过界面"，
/// 而是把界面本来就在用的那条通道亮出来——它也正是让 AI 能**自己改进学习算法**的入口。

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "st/ui/core/element.hpp"

namespace zhiwang {

class GraphNet;
class Learner;
class Trainer;
class DiscreteGraph;
struct Task;

/// 只读状态的来源（非拥有指针；生命周期由宿主 `main` 保证）。
///
/// 写成"宿主每帧/每次刷新时填一遍"而不是让桥自己持有：训练状态的真值在 `main` 的
/// 局部变量里（`paused` 是纯局部量、`learner` 是可随时换掉的智能指针），
/// 桥若缓存副本就会立刻开始说谎。
struct ZhiwangStateSource {
  const GraphNet* network{nullptr};
  const Trainer* trainer{nullptr};
  const Task* task{nullptr};
  const Learner* learner{nullptr};   ///< `nullptr` = 梯度下降模式
  /// 离散图（`discrete.hpp`）。与 `network` 并存：一个是「全局参数向量」那条路，
  /// 一个是「离散实体 + 局部关联」那条路。
  const DiscreteGraph* discrete{nullptr};
  std::string learner_key{"gradient"};
  /// 当前结构原型的键名（`structures.hpp` 的目录；空 = 自定义形状）。
  std::string structure_key{"custom"};
  std::vector<int> shape{};
  int knots{9};
  float sigma{0.12f};
  float lr{0.05f};
  bool paused{false};
};

/// 织网的控制面元素（0×0，只做协议面，不占布局）。
class ZhiwangBridge final : public st::ui::Element {
 public:
  ZhiwangBridge() = default;

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "ZhiwangBridge"; }
  [[nodiscard]] auto role() const noexcept -> st::ui::Role override { return st::ui::Role::None; }

  /// 宿主注入的能力（桥内不做业务判断；每个钩子返回**失败原因**，空串 = 成功）。
  ///
  /// ## 为什么是钩子而不是让桥直接握住 `Trainer*`
  ///
  /// 界面上每个按钮都必须在**同一处**完成"改模型 + 刷视图 + 更新读数/日志"这一组动作。
  /// 若桥自己改模型，就等于把同一件事写两遍，两边迟早分家（实测过的那类缺陷：
  /// 桥点了按钮模型变了，但屏幕上的曲线还是旧的，读数显示"没变"）。
  /// 钩子让桥只能"请求"，真正动手的仍是宿主那一份实现。
  struct Hooks {
    /// 跑 `count` 步（梯度或学习器一步；与「+1 步 / +100 步」按钮同一路径）。
    std::function<std::string(int)> step{};
    std::function<std::string(bool)> set_paused{};
    /// 重建网络与任务（同「重置」按钮）。
    std::function<std::string()> reset{};
    /// 换任务（`temporal-xor` / `xor`）：重建任务 + 网络。
    std::function<std::string(const std::string&)> set_task{};
    /// 换结构原型（`structures.hpp` 的键名；空/`custom` = 回自定义形状）。
    std::function<std::string(const std::string&)> set_structure{};
    /// 换算法：`gradient` / `evolution` / `annealing` / `random`。
    std::function<std::string(const std::string&)> set_learner{};
    std::function<std::string(float)> set_sigma{};
    std::function<std::string(float)> set_lr{};
    std::function<std::string(int)> set_unroll{};
    /// 加节点 + 环路（函数不变），同「加节点+环路」按钮。
    std::function<std::string()> grow{};
    std::function<std::string()> prune{};
    std::function<std::string()> restart{};

    // ── 跨调用持久状态（「网络持续活着」）──
    //
    // 让“网络一直在跑”变成可实验的：状态在两次 `step` 之间继续演化。
    // 之前每次前向都从零起跑，“持续运行 / 在线学习 / 长期记忆”都无从谈起。
    /// 是否让状态跨 `step` 延续（默认关 = 与旧行为一致）。
    std::function<std::string(bool)> set_keep_state{};
    /// 清空持久状态（从零重新开始演化）。
    std::function<std::string()> reset_state{};
    /// 把当前状态按节点身份存一份（结构变更后可用 `restore_state` 搬回）。
    std::function<std::string()> save_state{};
    /// 把上次 `save_state` 的快照搬回当前图（同名节点拿回旧值，新节点从 0）。
    std::function<std::string()> restore_state{};
    /// 把参数向量写进网络（长度必须与结构匹配；学习器的最好解不变）。
    std::function<std::string(const std::vector<float>&)> set_params{};
    /// 写入参数并评估：返回失败原因（`out_loss` 写回整库损失）。
    std::function<std::string(const std::vector<float>&, float&)> evaluate{};
    /// 把当前模型落盘成 JSON（拓扑 + 曲线 + 指标 + 参数）。
    std::function<std::string(const std::string&)> snapshot{};

    // ── 离散图（`discrete.hpp`）：节点是实体、关联长在节点上 ──
    //
    // 为何与上面那套并存而不是替换：`GraphNet` 是「全局参数向量 + 曲线」那条路的对照，
    // 这一套是「离散实体 + 局部关联」那条路。哪条能生长要用同一批实验去比，
    // 而界面上能同时看到两者是**比的前提**。
    /// 加一个概念（`名字` 或 `名字:计算子`）。空参 = 自动命名。
    std::function<std::string(const std::string&)> add_concept{};
    /// 挂一条关联（`源 → 目标`，缺强度 1.0）。这就是「一次观测」。
    std::function<std::string(const std::string&)> relate{};
    /// 从某概念激活一次，返回被点亮的概念清单。空参 = 从全部输入概念出发。
    std::function<std::string(const std::string&)> recall{};
  };

  void set_hooks(Hooks hooks) { hooks_ = std::move(hooks); }
  /// 每次调协议面之前宿主刷新一次（见 `ZhiwangStateSource` 的说明）。
  void set_source(ZhiwangStateSource source) { source_ = std::move(source); }

  void measure(const st::ui::RenderContext& context, const st::ui::Constraints& constraints) override;
  void paint_content(const st::ui::RenderContext& context, st::raster::Surface& canvas) const override;
  [[nodiscard]] auto get_property(std::string_view name) const -> std::optional<std::string> override;
  auto set_property(std::string_view name, std::string_view value) -> bool override;
  [[nodiscard]] auto property_names() const -> std::vector<std::string_view> override;
  [[nodiscard]] auto readonly_property_names() const -> std::vector<std::string_view> override;
  auto invoke_action(std::string_view action, std::string_view argument) -> bool override;

  /// 最近一次动作的失败原因（空 = 成功）。控制通道侧据此判断成败。
  [[nodiscard]] auto last_error() const -> const std::string& { return last_error_; }
  /// 最近一次 `evaluate` 得到的损失（无则 `none`）。
  [[nodiscard]] auto eval_loss() const -> std::optional<float> { return eval_loss_; }

 private:
  /// 统一收尾：记错误、标脏、按成败返回。
  auto finish(std::string error) -> bool;
  /// 参数文本 → 向量（长度与当前结构比对；失败时返回原因）。
  [[nodiscard]] auto parse_params(std::string_view text, std::vector<float>& out) const
      -> std::string;

  Hooks hooks_{};
  ZhiwangStateSource source_{};
  /// `inspect_edge` 的选中项（**桥自己的**，与视图的鼠标选中相互独立）。
  ///
  /// 为什么不复用视图的 `picked_edge`：视图选中是"鼠标点到的"，会被下一次点击
  /// 或拖拽起手清掉；脚本要读某条边的曲线时不该依赖"当前没人动鼠标"。
  /// 两条通道各自记，但选的都是同一个边下标，读的是同一份 `edges()`。
  std::optional<int> inspect_edge_{};
  /// 最近一次序列化的 `snapshot` 文本（`snapshot` 动作落盘用的就是它）。
  mutable std::string snapshot_json_{};
  std::string last_action_{};
  std::string last_error_{};
  std::optional<float> eval_loss_{};
};

}  // namespace zhiwang
