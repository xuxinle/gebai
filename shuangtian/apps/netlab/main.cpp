/// 视觉化神经网络演进 · 弯曲标量图版本。
///
/// ## 这个应用检验什么
///
/// 一个**不用张量**的网络：节点只是标量，多进多出靠**边上的弯曲曲线**，
/// 图里**允许有环**。它与常见的矩阵 MLP 是两种不同的表达：
///
/// - 分支点/非线性全部在边上（一条边就是一个可看的一维函数）；
/// - 环让网络能"记住前一步"——这在图上不是抽象说法，展开步数就是它的记忆长度。
///
/// ## 分层（演进阶段改哪层不牵动别人）
///
/// | 文件 | 职责 | 不做什么 |
/// |---|---|---|
/// | `curved.hpp` | 曲线 + 标量图 + 前向/截断 BPTT | 不知道坐标与像素 |
/// | `tasks.hpp` | 数据集（含"必须绕环才能做对"的任务） | 不知道网络 |
/// | `layout.hpp` | 拓扑 → 三维坐标（含回边的绕行车道） | 不知道相机 |
/// | `net_view.*` | 投影/绘制/命中/选中曲线 | 不算前后向 |
/// | `main.cpp` | 装配 + 按时间配额推进训练 | 不画像素 |
///
/// ## 运行
///
/// ```sh
/// netlab --st-headless --steps 600 --st-frames 60      # 先训好再看
/// netlab --task parity --paused                   # 看静态结构（含环）
/// netlab --task parity --unroll 12 --lr 0.03      # 展开更深（记忆更长）
/// ```

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "st/app/app.hpp"
#include "st/app/cli.hpp"
#include "st/app/icon.hpp"
#include "st/core/entry.hpp"
#include "st/core/log.hpp"
#include "st/core/time.hpp"
#include "st/ui/components/basic.hpp"
#include "st/ui/components/button.hpp"
#include "st/ui/components/panel.hpp"
#include "st/ui/components/sparkline.hpp"
#include "st/ui/components/split_view.hpp"
#include "st/ui/components/text.hpp"
#include "st/ui/components/window_frame.hpp"
#include "st/ui/theme.hpp"

#include "battery/embed.hpp"

#include "curved.hpp"
#include "learners.hpp"
#include "net_bridge.hpp"
#include "net_view.hpp"
#include "tasks.hpp"

namespace {

using netlab::Curve;
using netlab::GraphNet;
using netlab::NetView;

struct Options {
  st::app::CommonOptions common{};
  /// 任务名（见 `tasks.hpp`）：parity = 奇偶校验（必须靠环记忆），xor = 同号异号。
  std::string task{"temporal-xor"};
  int steps{0};
  bool paused{false};
  std::uint32_t seed{20260101U};
  float learning_rate{0.05f};
  /// 无梯度学习器名（空 = 用梯度下降）。见 `learners.hpp`。
  std::string learner{};
  /// 无梯度搜索的探索步幅。
  float sigma{0.12f};
  /// 展开步数 = 环能承载的记忆长度。
  int unroll{8};
  /// 每层宽度（逗号分隔），默认 2,4,4,1。
  std::vector<int> shape{};
  int knots{9};
  bool trace_loss{false};
};

[[nodiscard]] auto netlab_options() -> std::vector<st::app::AppOption> {
  return {st::app::takes_value("--task", "任务：temporal-xor（时序异或，必须用环）或 xor", {"temporal-xor", "xor"}),
          st::app::takes_value("--steps", "启动时先训练的步数（0=一直训练）"),
          st::app::takes_value("--seed", "随机种子（同种子=同一条曲线）"),
          st::app::takes_value("--lr", "学习率（默认 0.05）"),
        st::app::takes_value("--learner", "无梯度学习器：evolution / annealing / random（缺省用梯度下降）"),
        st::app::takes_value("--sigma", "无梯度搜索的探索步幅（默认 0.12）"),
          st::app::takes_value("--unroll", "展开步数（环的记忆长度，默认 8）"),
          st::app::takes_value("--shape", "各层宽度，逗号分隔（默认 2,4,4,1）"),
          st::app::takes_value("--knots", "每条曲线的控制点数（默认 9）"),
          st::app::flag("--paused", "启动即暂停（看静态结构）"),
          st::app::flag("--trace-loss", "逐批打印损失（一次性量尺）")};
}

[[nodiscard]] auto parse_shape(std::string_view text) -> std::vector<int> {
  std::vector<int> shape{};
  std::string_view rest = text;
  while (!rest.empty()) {
    const std::size_t comma = rest.find(',');
    const std::string_view piece = rest.substr(0, comma);
    if (!piece.empty()) {
      try {
        const int value = std::stoi(std::string(piece));
        if (value > 0 && value <= 32) shape.push_back(value);
      } catch (...) {
        return {};
      }
    }
    if (comma == std::string_view::npos) break;
    rest = rest.substr(comma + 1);
  }
  if (shape.size() < 2 || shape.size() > 7) return {};
  return shape;
}

[[nodiscard]] auto parse_options(int argc, char** argv)
    -> st::Result<std::pair<Options, st::app::AppOptions>> {
  st::app::CommonOptions common;
  st::app::AppOptionValues values;
  auto parsed = st::app::parse_options(argc, argv, netlab_options(), common, values);
  if (!parsed) return st::forward_error(parsed.error());
  if (common.show_help) return std::make_pair(Options{}, st::app::AppOptions{});

  Options options{};
  options.common = common;
  if (const std::string task = values.get("--task"); !task.empty()) options.task = task;
  const auto read_int = [&values](std::string_view name, int fallback) {
    const std::string text = values.get(name);
    if (text.empty()) return fallback;
    try {
      return std::stoi(text);
    } catch (...) {
      return fallback;
    }
  };
  const auto read_float = [&values](std::string_view name, float fallback) {
    const std::string text = values.get(name);
    if (text.empty()) return fallback;
    try {
      return std::stof(text);
    } catch (...) {
      return fallback;
    }
  };
  options.steps = read_int("--steps", 0);
  options.seed = static_cast<std::uint32_t>(read_int("--seed", 20260101));
  options.learning_rate = read_float("--lr", 0.05f);
  if (const std::string text = values.get("--learner"); !text.empty()) options.learner = text;
  options.sigma = std::clamp(read_float("--sigma", 0.12f), 1e-4f, 2.0f);
  options.unroll = std::clamp(read_int("--unroll", 8), 1, 32);
  options.knots = std::clamp(read_int("--knots", 9), 4, 21);
  if (const std::string text = values.get("--shape"); !text.empty()) {
    options.shape = parse_shape(text);
    if (options.shape.empty()) {
      return st::unexpected(st::ErrorCode::Invalid,
                            "--shape 需要形如 2,4,4,1 的列表（2~7 层，每层 1~32）");
    }
  }
  if (options.shape.empty()) options.shape = {2, 4, 4, 1};
  options.paused = values.has("--paused");
  options.trace_loss = values.has("--trace-loss");
  return std::make_pair(std::move(options), std::move(common.app));
}

int run_app(int argc, char** argv) {
  auto parsed = parse_options(argc, argv);
  if (!parsed) {
    st::log::err("netlab: {}\n", parsed.error().to_string());
    return 2;
  }
  const Options options = std::move(parsed->first);
  if (options.common.show_help) {
    std::fputs(st::app::options_usage("netlab", netlab_options()).c_str(), stdout);
    return 0;
  }

  st::app::AppOptions app_options = std::move(parsed->second);
  app_options.title = "织网 · 弯曲标量图";
  if (app_options.theme_name.empty()) app_options.theme_name = "tokyo-night";
  app_options.theme = st::ui::ThemeMode::Dark;
  app_options.width = 1320.0f;
  app_options.height = 860.0f;
  app_options.fill_work_area = false;
  if (app_options.app_id.empty()) app_options.app_id = "dev.shuangtian.Netlab";
  st::app::icon::attach_png(app_options.window_icon_png,
                            b::embed<"apps/netlab/assets/netlab-icon.png">());
  st::app::icon::register_svg("netlab-logo",
                              b::embed<"apps/netlab/assets/netlab-logo.svg">());

  st::app::Application app("netlab", "0.2.0", app_options);

  // ── 任务与网络 ──
  netlab::Task task = netlab::make_task(options.task, options.seed);
  GraphNet network{};
  network.build_feedforward(options.shape, options.knots);
  network.set_unroll_steps(options.unroll);
  // 若任务需要环，就把隐藏层里加一条回边（"记住上一步"）。
  // 曲线上给一个非零初值，否则这条边暂时是旁路（恒零），环学不到东西。
  if (task.needs_recurrence) {
    netlab::install_recurrence(network, options.seed);
  }

  netlab::Trainer trainer{};
  trainer.attach(&network, task);
  trainer.set_learning_rate(options.learning_rate);
  trainer.set_paused(options.paused);

  // ── 学习模式：梯度下降 / 无梯度搜索 ──
  //
  // 两套并存，而不是换掉梯度：梯度下降在本模型上仍是个快而准的对照，
  // 留着才能回答“无梯度差多少、差在哪里”。
  //
  // 声明在这里（早于界面回调）：回调要捕获它。
  std::unique_ptr<netlab::Learner> learner{};
  auto use_gradient = options.learner.empty();
  if (!use_gradient) {
    learner = netlab::make_learner(options.learner);
    learner->set_sigma(options.sigma);
    learner->reset(network, task);
  }

  // ── 界面 ──
  auto frame = std::make_unique<st::ui::WindowFrame>("织网 · 弯曲标量图");
  frame->set_id("window-frame");
  frame->set_window_control(&app);
  if (frame->title_bar() != nullptr) {
    frame->title_bar()->set_id("titlebar");
    st::app::icon::apply_brand(frame->title_bar(), "netlab-logo");
  }

  auto root = std::make_unique<st::ui::Panel>(st::ui::FlexDirection::Column);
  root->set_id("app-root");
  root->style().grow = true;

  // ── 控制面：`#netlab`（0×0，不占布局）──
  //
  // 放在根列**第一个**：任何布局下都存在、都能被控制通道 `find id=netlab` 寻址。
  // 它是 AI 的"实验台动作面"（训练步进/算法/超参/结构生长/参数与曲线读取），
  // 与 `#netlab-view` 的分工：视图负责**看**（相机、命中），这里负责**算**。
  auto bridge = std::make_unique<netlab::NetBridge>();
  bridge->set_id("netlab");
  auto* bridge_ptr = bridge.get();
  root->add_child(std::move(bridge));

  auto bar = std::make_unique<st::ui::Panel>(st::ui::FlexDirection::Row);
  bar->set_id("toolbar");
  bar->style().gap = 8.0f;
  bar->style().padding = st::math::Insets::symmetric(12.0f, 8.0f);
  bar->style().height = 48.0f;
  bar->set_surface(st::ui::Element::Surface::Alt);

  auto title = std::make_unique<st::ui::Text>("织网");
  title->set_id("app-title");
  title->set_font_size(17.0f);
  title->set_weight(st::ui::FontWeight::SemiBold);
  bar->add_child(std::move(title));

  auto subtitle = std::make_unique<st::ui::Text>(
      std::format("弯曲标量图 · {} · 节点是标量，多进多出靠边上的曲线", task.title));
  subtitle->set_id("app-subtitle");
  subtitle->set_tone(st::ui::Tone::Muted);
  subtitle->style().grow = true;
  bar->add_child(std::move(subtitle));

  auto pause_button = std::make_unique<st::ui::Button>(options.paused ? "继续" : "暂停",
                                                      st::ui::Variant::Neutral);
  pause_button->set_id("btn-pause");
  auto* pause_ptr = pause_button.get();
  bar->add_child(std::move(pause_button));

  auto fit_button = std::make_unique<st::ui::Button>("复位视角", st::ui::Variant::Ghost);
  fit_button->set_id("btn-fit");
  auto* fit_ptr = fit_button.get();
  bar->add_child(std::move(fit_button));

  root->add_child(std::move(bar));

  auto split = std::make_unique<st::ui::SplitView>();
  split->set_id("main-split");
  split->set_ratio(0.72f, false);
  split->set_min_ratio(0.4f);
  split->set_min_first_size(560.0f);
  split->style().grow = true;

  auto view = std::make_unique<NetView>();
  view->bind(&network);
  view->frame_all();
  auto* view_ptr = view.get();
  split->set_first(std::move(view));

  auto side = std::make_unique<st::ui::Panel>(st::ui::FlexDirection::Column);
  side->set_id("side-panel");
  side->style().gap = 10.0f;
  side->style().padding = st::math::Insets::all(12.0f);
  side->style().grow = true;

  auto side_title = std::make_unique<st::ui::Text>("训练");
  side_title->set_id("side-title");
  side_title->set_font_size(14.0f);
  side_title->set_weight(st::ui::FontWeight::SemiBold);
  side->add_child(std::move(side_title));

  auto loss_chart = std::make_unique<st::ui::Sparkline>(std::vector<double>{0.0, 0.0});
  loss_chart->set_id("loss-chart");
  loss_chart->set_shape(st::ui::Sparkline::Shape::Area);
  loss_chart->set_tone(st::ui::Tone::Primary);
  loss_chart->set_range(0.0, 1.2);
  loss_chart->style().height = 92.0f;
  auto* chart_ptr = loss_chart.get();
  side->add_child(std::move(loss_chart));

  auto metrics = std::make_unique<st::ui::Text>("");
  metrics->set_id("metrics");
  metrics->set_font_size(13.0f);
  metrics->set_multiline(true);
  metrics->set_max_lines(8);
  auto* metrics_ptr = metrics.get();
  side->add_child(std::move(metrics));

  // ── 实验台：所有可调量都能在运行中改，让你亲手试 ──
  //
  // 为什么不做成"启动参数"：调参需要**边看边改**——改一次重启一次会打断
  // “刚看到曲线往哪个方向拐”这个直觉。所以这些量做成按钮与属性面，
  // 改完立刻在下一次训练步生效，不需要重编。
  auto lab_title = std::make_unique<st::ui::Text>("实验台");
  lab_title->set_id("lab-title");
  lab_title->set_font_size(14.0f);
  lab_title->set_weight(st::ui::FontWeight::SemiBold);
  side->add_child(std::move(lab_title));

  // 每行一个 `Panel(Row)`：按钮必须真的**装在行里**，否则它们直接挂在列容器的
  // 子项上，每个占一行（实测：五个按钮竖向排开、被拉到头尾两端）。
  const auto make_row = [&side](const char* id) -> st::ui::Panel* {
    auto row = std::make_unique<st::ui::Panel>(st::ui::FlexDirection::Row);
    row->set_id(id);
    row->style().gap = 6.0f;
    row->style().height = 30.0f;
    auto* raw = row.get();
    side->add_child(std::move(row));
    return raw;
  };
  const auto add_button = [](st::ui::Panel* row, const char* id, const char* label)
      -> st::ui::Button* {
    auto button = std::make_unique<st::ui::Button>(label, st::ui::Variant::Ghost,
                                                    st::ui::Button::Size::Small);
    button->set_id(id);
    auto* raw = button.get();
    row->add_child(std::move(button));
    return raw;
  };

  st::ui::Panel* step_row = make_row("row-step");
  auto* step_ptr = add_button(step_row, "btn-step", "+1 步");
  auto* step_ten_ptr = add_button(step_row, "btn-step10", "+100 步");
  auto* reset_ptr = add_button(step_row, "btn-reset", "重置");

  st::ui::Panel* param_row = make_row("row-param");
  auto* lr_down = add_button(param_row, "btn-lr-down", "lr ÷2");
  auto* lr_up = add_button(param_row, "btn-lr-up", "lr ×2");
  auto* unroll_down = add_button(param_row, "btn-unroll-down", "展开 −");
  auto* unroll_up = add_button(param_row, "btn-unroll-up", "展开 +");

  st::ui::Panel* struct_row = make_row("row-struct");
  auto* grow_ptr = add_button(struct_row, "btn-grow", "加节点+环路");
  auto* prune_ptr = add_button(struct_row, "btn-prune", "剪零边");

  // 学习算法切换（这一行是本轮新增的重点：无梯度探索）
  st::ui::Panel* learn_row = make_row("row-learn");
  auto* learn_label = add_button(learn_row, "btn-learner", "算法：梯度");
  auto* sigma_down = add_button(learn_row, "btn-sigma-down", "步幅 −");
  auto* sigma_up = add_button(learn_row, "btn-sigma-up", "步幅 +");
  auto* restart_ptr = add_button(learn_row, "btn-restart", "重启搜索");

  // 结构变更日志（“刚才那一下到底改了什么”必须可查）
  auto event_log = std::make_unique<st::ui::Text>("(尚未发生结构变更)");
  event_log->set_id("event-log");
  event_log->set_tone(st::ui::Tone::Muted);
  event_log->set_font_size(11.5f);
  event_log->set_multiline(true);
  event_log->set_max_lines(5);
  auto* log_ptr = event_log.get();
  side->add_child(std::move(event_log));

  // 选中边的曲线读数（这是本模型的核心可视化：看到"这条边把 x 弯成了什么"）
  auto curve_info = std::make_unique<st::ui::Text>("点一条边看它的曲线");
  curve_info->set_id("curve-info");
  curve_info->set_tone(st::ui::Tone::Accent);
  curve_info->set_font_size(12.0f);
  curve_info->set_multiline(true);
  curve_info->set_max_lines(6);
  auto* curve_ptr = curve_info.get();
  side->add_child(std::move(curve_info));

  auto hint = std::make_unique<st::ui::Text>(
      "拖拽旋转 · 滚轮缩放 · 中键平移 · 双击复位\n点击边：看它的弯曲曲线 · 点击节点：看它的值与曲线");
  hint->set_id("hint");
  hint->set_tone(st::ui::Tone::Muted);
  hint->set_font_size(12.0f);
  hint->set_multiline(true);
  hint->set_max_lines(3);
  side->add_child(std::move(hint));

  split->set_second(std::move(side));
  root->add_child(std::move(split));

  auto status = std::make_unique<st::ui::Text>("初始化…");
  status->set_id("status");
  status->set_tone(st::ui::Tone::Muted);
  status->set_font_size(12.0f);
  status->style().padding = st::math::Insets::symmetric(12.0f, 6.0f);
  auto* status_ptr = status.get();
  root->add_child(std::move(status));

  if (frame->content() != nullptr) frame->content()->add_child(std::move(root));
  app.set_content(std::move(frame));

  if (auto started = app.start(); !started) {
    std::fprintf(stderr, "启动失败：%s\n", started.error().message.c_str());
    return 1;
  }

  // ── 回调 ──
  //
  // 实验台动作只在**这里**实现一份（下面的 `lab` 结构），界面按钮与 AI 控制面
  // （`#netlab` 的 set/invoke）都调用它。
  //
  // 为何不能各写一份：“改模型 + 刷视图 + 更新读数/曲线/日志”是一组**原子**动作，
  // 两份实现迟早分家（症状：模型真的变了，而屏幕上的曲线还是旧的、读数说没变——
  // 比报错难查得多）。每个方法返回**失败原因**（空 = 成功），供控制面原样回给调用方。
  struct Lab {
    netlab::GraphNet& network;
    netlab::Trainer& trainer;
    netlab::Task& task;
    NetView* view;
    st::ui::Sparkline* chart;
    st::ui::Text* log;
    st::ui::Button* pause_button;
    st::ui::Button* learn_button;
    std::unique_ptr<netlab::Learner>& learner;
    bool& paused;
    bool& use_gradient;
    const Options& options;
    /// 当前算法的**键名**（`gradient`/`evolution`/`annealing`/`random`）。
    ///
    /// 为何单独存一份而不是从 `learner->name()` 反推：那名字是中文展示名
    ///（「进化搜索」「模拟退火」），反推需要一张字符串映射表且随文案一变就错；
    /// 控制面要的是**协议名**，两者不该互相派生。
    std::string learner_key{};

    /// 训练一步（梯度或学习器“一次候选生成 + 评估”）。
    void train_once() {
      if (learner) {
        learner->step(network, task);
        trainer.bump_step();
      } else {
        trainer.step_once();
      }
    }

    /// 训练完的统一收尾：重算**整库**指标 + 视图快照 + 损失曲线。
    ///
    /// ## 为何必须重算整库指标（实测）
    ///
    /// `Trainer::step_once()` 写的 `last_loss_/last_accuracy_` 是**那一条序列**的，
    /// 而不是整库的。直接把它当“当前损失”读出去会出现自相矛盾的数：
    /// 实测 `loss=0.640000`（= 0.8²，即输出恒为 0 时的单条平方误差）
    /// 与 `accuracy=1.0000`（= 这一条恰好符号对）同时出现——两个数都对，
    /// 但它们说的是**同一个样本**，而不是“模型现在多好”。
    ///
    /// 对人是可容忍的（曲线在动、他自己看得见是在训；按钮一次只走一步），
    /// 对 AI 是致命的：它会据此判定“已学会 100%”而停手。所以控制面的读数一律整库口径，
    /// 与 `evaluate` 同一张公式（也才能“读到的 loss ≈ evaluate 回来的值”相互印证）。
    ///
    /// 无梯度模式下 `refresh_metrics` 同样成立：学习器每一步都把最好解 decode 回网络，
    /// 网络当前就是那个解。
    void settle() {
      trainer.refresh_metrics();
      view->refresh();
      chart->set_values(trainer.loss_history());
    }

    auto step(int count) -> std::string {
      const int times = std::clamp(count, 1, 100000);
      for (int index = 0; index < times; ++index) train_once();
      settle();
      return {};
    }

    auto set_paused(bool value) -> std::string {
      paused = value;
      trainer.set_paused(paused);
      view->set_flowing(!paused);
      pause_button->set_label(paused ? "继续" : "暂停");
      return {};
    }

    /// 重建网络与任务。学习器也要跟着重建：它的参数向量与旧结构不匹配，
    /// 留着就是“在换新网络后用旧解”（`ParameterCodec::decode` 会整体拒绝，搜索原地不动）。
    auto reset() -> std::string {
      network = netlab::GraphNet{};
      network.build_feedforward(options.shape, options.knots);
      network.set_unroll_steps(options.unroll);
      if (task.needs_recurrence) netlab::install_recurrence(network, options.seed);
      trainer.attach(&network, task);
      trainer.set_learning_rate(options.learning_rate);
      trainer.set_paused(true);
      paused = true;
      view->set_flowing(false);
      pause_button->set_label("继续");
      if (learner) learner->reset(network, task);
      view->bind(&network);
      settle();
      return {};
    }

    auto switch_task(const std::string& name) -> std::string {
      if (name != "temporal-xor" && name != "xor") {
        return std::format("未知任务：{}（可选 temporal-xor / xor）", name);
      }
      task = netlab::make_task(name, options.seed);
      const std::string error = reset();
      if (error.empty()) {
        log->set_content(std::format("换任务：{}（{} 条序列）", task.title,
                                     static_cast<int>(task.sequences.size())));
      }
      return error;
    }

    /// 换算法：`gradient` 清掉学习器；其余按名新建并**从当前参数继续**搜。
    auto switch_learner(const std::string& key) -> std::string {
      if (key == "gradient" || key == "none") {
        learner.reset();
        use_gradient = true;
        learner_key = "gradient";
        learn_button->set_label("算法：梯度");
        log->set_content("已切回梯度下降");
        return {};
      }
      if (key != "evolution" && key != "annealing" && key != "random") {
        return std::format("未知算法：{}（可选 gradient / evolution / annealing / random）", key);
      }
      learner = netlab::make_learner(key);
      learner->reset(network, task);   // 从当前参数出发，不清零
      use_gradient = false;
      learner_key = key;
      learn_button->set_label("算法：" + learner->name());
      log->set_content(std::format("切到「{}」：从当前参数继续搜索", learner->name()));
      settle();
      return {};
    }

    auto set_sigma(float value) -> std::string {
      if (!learner) return "步幅只对无梯度算法有效（当前是梯度下降）";
      learner->set_sigma(std::clamp(value, 1e-4f, 2.0f));
      log->set_content(std::format("探索步幅 = {:.4f}", static_cast<double>(learner->sigma())));
      return {};
    }

    auto set_lr(float value) -> std::string {
      trainer.set_learning_rate(std::clamp(value, 1e-5f, 2.0f));
      return {};
    }

    auto set_unroll(int steps) -> std::string {
      network.set_unroll_steps(steps);
      view->refresh();
      return {};
    }

    /// 加节点 + 环路（入/出边曲线恒零 ⇒ 函数不变）。
    auto grow() -> std::string {
      const int layers = network.layer_count();
      if (layers < 3) return "层数不足 3，无处加隐藏节点";
      const int hidden = layers - 2;
      const int fresh = network.add_node(hidden, network.knotted());
      if (fresh < 0) return "加节点失败";
      int incoming = 0;
      for (int index = 0; index < network.node_count(); ++index) {
        if (network.nodes()[static_cast<std::size_t>(index)].layer == hidden - 1) {
          network.add_edge(index, fresh, network.knotted());
          ++incoming;
        }
      }
      int outgoing = 0;
      for (int index = 0; index < network.node_count(); ++index) {
        if (network.nodes()[static_cast<std::size_t>(index)].layer == hidden + 1) {
          network.add_edge(fresh, index, network.knotted());
          ++outgoing;
        }
      }
      // 结构变了：学习器带的参数向量长度与结构指纹都不对了，必须重建
      if (learner) learner->reset(network, task);
      view->bind(&network);
      log->set_content(std::format("加节点 #{}：{} 条入边（恒零）+ {} 条出边（恒零）\n函数不变，曲线等训练塑形",
                                   fresh, incoming, outgoing));
      return {};
    }

    auto prune() -> std::string {
      int removed = 0;
      for (int index = network.edge_count() - 1; index >= 0; --index) {
        if (network.remove_dead_edge(index)) ++removed;
      }
      if (learner) learner->reset(network, task);
      view->bind(&network);
      log->set_content(
          removed > 0 ? std::format("剪掉 {} 条恒零边（函数不变）", removed)
                      : std::string("没有恒零边可剪（所有边都在参与计算）"));
      return {};
    }

    auto restart() -> std::string {
      if (!learner) return "重启只对无梯度算法有效（当前是梯度下降）";
      learner->restart(network, task);
      settle();
      log->set_content(
          std::format("已重启搜索（随机新起点）· loss {:.5f}", static_cast<double>(trainer.last_loss())));
      return {};
    }

    /// 把参数向量写进网络（长度不符整体拒绝——半新半旧的网络比不动更糟）。
    auto set_params(const std::vector<float>& values) -> std::string {
      if (values.empty()) return {};
      if (!netlab::ParameterCodec::decode(network, values)) {
        return std::format("参数长度不符：给了 {} 个，当前结构需要 {} 个",
                           static_cast<int>(values.size()), netlab::ParameterCodec::size(network));
      }
      // 学习器的“最好解”随之作废：它记的是另一组参数。
      if (learner) learner->reset(network, task);
      trainer.refresh_metrics();
      settle();
      return {};
    }

    /// 评估：只做前向（**不碰梯度、不改网络**）。参数为空 = 评估当前模型。
    auto evaluate(const std::vector<float>& values, float& loss) -> std::string {
      if (!values.empty()) {
        const std::string error = set_params(values);
        if (!error.empty()) return error;
      }
      loss = netlab::evaluate(network, task);
      return {};
    }

    /// 刷新给控制面看的只读快照（见 `NetStateSource`：桥不缓存副本）。
    auto source() -> netlab::NetStateSource {
      netlab::NetStateSource state{};
      state.network = &network;
      state.trainer = &trainer;
      state.task = &task;
      state.learner = learner.get();
      state.learner_key = learner_key;
      state.shape = options.shape;
      state.knots = network.knotted();
      state.sigma = learner ? learner->sigma() : options.sigma;
      state.lr = trainer.learning_rate();
      state.paused = paused;
      return state;
    }

    /// 把按钮动作接到控制面钩子上（两边同一实现）。
    void bind_bridge(netlab::NetBridge& bridge) {
      netlab::NetBridge::Hooks hooks{};
      hooks.step = [this](int count) { return step(count); };
      hooks.set_paused = [this](bool value) { return set_paused(value); };
      hooks.reset = [this] { return reset(); };
      hooks.set_task = [this](const std::string& name) { return switch_task(name); };
      hooks.set_learner = [this](const std::string& key) { return switch_learner(key); };
      hooks.set_sigma = [this](float value) { return set_sigma(value); };
      hooks.set_lr = [this](float value) { return set_lr(value); };
      hooks.set_unroll = [this](int value) { return set_unroll(value); };
      hooks.grow = [this] { return grow(); };
      hooks.prune = [this] { return prune(); };
      hooks.restart = [this] { return restart(); };
      hooks.set_params = [this](const std::vector<float>& values) { return set_params(values); };
      hooks.evaluate = [this](const std::vector<float>& values, float& loss) {
        return evaluate(values, loss);
      };
      bridge.set_hooks(std::move(hooks));
    }
  };

  bool paused = options.paused;
  Lab lab{network, trainer, task,       view_ptr,  chart_ptr, log_ptr,
          pause_ptr, learn_label, learner, paused, use_gradient, options,
          options.learner.empty() ? std::string{"gradient"} : options.learner};
  lab.bind_bridge(*bridge_ptr);
  // 启动前先抬一次状态：否则第一轮 `app.tick()` 里到达的指令会读到空网络指针。
  bridge_ptr->set_source(lab.source());

  pause_ptr->on_click = [&lab] { (void)lab.set_paused(!lab.paused); };
  view_ptr->set_flowing(!paused);
  fit_ptr->on_click = [view_ptr] { view_ptr->reset_view(); };

  // ── 实验台回调（全部转给 `lab`）──
  step_ptr->on_click = [&lab] { (void)lab.step(1); };
  step_ten_ptr->on_click = [&lab] { (void)lab.step(100); };
  reset_ptr->on_click = [&lab] { (void)lab.reset(); };
  lr_down->on_click = [&lab] { (void)lab.set_lr(std::max(lab.trainer.learning_rate() * 0.5f, 1e-4f)); };
  lr_up->on_click = [&lab] { (void)lab.set_lr(std::min(lab.trainer.learning_rate() * 2.0f, 2.0f)); };
  unroll_down->on_click = [&lab] { (void)lab.set_unroll(lab.network.unroll_steps() - 1); };
  unroll_up->on_click = [&lab] { (void)lab.set_unroll(lab.network.unroll_steps() + 1); };
  grow_ptr->on_click = [&lab] { (void)lab.grow(); };
  prune_ptr->on_click = [&lab] { (void)lab.prune(); };

  // 算法切换：梯度 → 进化 → 退火 → 随机 → 梯度（循环）。
  //
  // 切到无梯度时**保留当前参数当初始解**（不从零开始），这样能在“梯度已经学到一半”
  // 的基础上继续搜，也能回头对比两种方法谁更好。切到哪一档仍由这里判断，
  // 真正动手在 `lab.switch_learner`（控制面的 `invoke learner <name>` 走同一个函数）。
  learn_label->on_click = [&lab, learn_label, log_ptr] {
    // 当前在第几档：“梯度”算 0 档
    int position = 0;
    if (lab.learner) {
      const std::string now = lab.learner->name();
      if (now == "进化搜索") position = 1;
      else if (now == "模拟退火") position = 2;
      else position = 3;
    }
    switch (position + 1 == 4 ? 0 : position + 1) {
      case 0: (void)lab.switch_learner("gradient"); break;
      case 1: (void)lab.switch_learner("evolution"); break;
      case 2: (void)lab.switch_learner("annealing"); break;
      default: (void)lab.switch_learner("random"); break;
    }
    (void)learn_label;
    (void)log_ptr;
  };

  // 探索步幅：无梯度搜索一次改多大的量。
  //
  // 太小 = 原地打转（改不动函数）；太大 = 把已经学好的拆碎。
  // 这是无梯度方法最需要手调的一个量，所以做成按钮。
  sigma_down->on_click = [&lab] {
    if (!lab.learner) {
      (void)lab.set_sigma(lab.source().sigma);   // 报“只对无梯度有效”
      return;
    }
    (void)lab.set_sigma(lab.learner->sigma() * 0.5f);
  };
  sigma_up->on_click = [&lab] {
    if (!lab.learner) {
      (void)lab.set_sigma(lab.source().sigma);
      return;
    }
    (void)lab.set_sigma(lab.learner->sigma() * 2.0f);
  };
  restart_ptr->on_click = [&lab] { (void)lab.restart(); };

  // 选中变化时刷新曲线读数（元素只读快照，读数在宿主拼）
  view_ptr->on_selection_changed = [curve_ptr, view_ptr, &network] {
    const auto picked = view_ptr->picked_edge();
    const auto node = view_ptr->picked_node();
    if (picked.has_value()) {
      if (*picked < 0 || *picked >= network.edge_count()) return;
      const netlab::GraphEdge& edge = network.edges()[static_cast<std::size_t>(*picked)];
      const Curve& curve = edge.curve;
      std::string text = std::format("边 {} → {}",
                                     network.nodes()[static_cast<std::size_t>(edge.from)].label,
                                     network.nodes()[static_cast<std::size_t>(edge.to)].label);
      if (edge.recurrent) text += "（回边）";
      text += std::format("\n弯曲度 {:.3f} · 定义域 [{:.1f}, {:.1f}]\n",
                          static_cast<double>(curve.bend()), static_cast<double>(curve.low()),
                          static_cast<double>(curve.high()));
      // 曲线采样成一行数字：这就是"这条边把 x 变成了什么"的直接读数
      text += "输入 -1 → ";
      text += std::format("{:.2f}", static_cast<double>(curve.eval(-1.0f)));
      text += " ，0 → ";
      text += std::format("{:.2f}", static_cast<double>(curve.eval(0.0f)));
      text += " ，+1 → ";
      text += std::format("{:.2f}", static_cast<double>(curve.eval(1.0f)));
      if (edge.recurrent) text += "\n（回边：构成环，承载记忆）";
      curve_ptr->set_content(text);
      return;
    }
    if (node.has_value()) {
      if (*node < 0 || *node >= network.node_count()) return;
      const netlab::GraphNode& picked_node = network.nodes()[static_cast<std::size_t>(*node)];
      curve_ptr->set_content(std::format(
          "节点 {}\n当前值 {:.3f} · 偏置 {:.3f}\n激活曲线弯曲度 {:.3f}", picked_node.label,
          static_cast<double>(picked_node.value), static_cast<double>(picked_node.bias),
          static_cast<double>(picked_node.activation.bend())));
      return;
    }
    curve_ptr->set_content("点一条边看它的曲线");
  };

  // ── 预热 ──
  if (options.steps > 0) {
    for (int step = 0; step < options.steps; ++step) {
      trainer.step_once();
      if (options.trace_loss) {
        st::log::out("{:5} loss={:.6f}\n", step, static_cast<double>(trainer.last_loss()));
      }
    }
    st::log::out("netlab：预热 {} 步，loss={:.5f} acc={:.1f}%\n", options.steps,
                 static_cast<double>(trainer.last_loss()),
                 static_cast<double>(trainer.last_accuracy()) * 100.0);
  }
  // 启动时先跑一次前向：否则暂停态下所有节点值都是 0，画面上一片灰——
  // 那不是“网络没学到”，是“还没算过”。这个区别对观察者很重要。
  if (!task.sequences.empty()) {
    network.forward_sequence(task.sequences.front().steps);
  }
  view_ptr->refresh();
  chart_ptr->set_values(trainer.loss_history());

  // ── 主循环 ──
  const std::int64_t started_ms = st::time::now_ms();
  std::uint64_t ticks = 0;
  std::uint64_t last_step_count = trainer.step();
  std::string last_status{};
  std::string last_metrics{};
  int frames_since_refresh = 0;

  while (!app.quit_requested()) {
    if (options.common.max_frames > 0 && ticks >= options.common.max_frames) break;
    if (options.common.max_ms > 0 &&
        st::time::now_ms() - started_ms >= static_cast<std::int64_t>(options.common.max_ms)) {
      break;
    }
    const std::int64_t frame_start = st::time::now_ms();

    if (!paused) {
      // 每帧给训练 3ms：算力花在"学"上，剩下的留给"看"。
      constexpr std::int64_t kTrainBudgetMs = 3;
      int steps_this_frame = 0;
      while (st::time::now_ms() - frame_start < kTrainBudgetMs && steps_this_frame < 48) {
        if (learner) {
          // 无梯度：一步 = 一次“生成候选 + 评估”，没有 gradient 参与
          learner->step(network, task);
          trainer.bump_step();
        } else if (!trainer.step_once()) {
          break;
        }
        ++steps_this_frame;
      }
      if (steps_this_frame > 0 && ++frames_since_refresh >= 5) {
        frames_since_refresh = 0;
        // 与按钮/控制面同一口径：整库指标（不是“最后一条序列”的）。
        trainer.refresh_metrics();
        view_ptr->refresh();
        app.request_repaint();
      }
    } else {
      frames_since_refresh = 0;
      // 暂停时仍要推进生长高亮的衰减，否则"新节点"永远亮着
      app.request_repaint();
    }

    if (trainer.step() != last_step_count) {
      last_step_count = trainer.step();
      chart_ptr->set_values(trainer.loss_history());
    }

    const std::string metrics_text = std::format(
        "步数 {}\n损失 {:.5f}\n准确率 {:.1f}%\n算法 {}\n展开 {} 步 · 曲线 {} 点\n参数 {}",
        trainer.step(), static_cast<double>(trainer.last_loss()),
        static_cast<double>(trainer.last_accuracy()) * 100.0,
        learner ? learner->name()
                : std::format("梯度下降 lr={:.3f}", static_cast<double>(trainer.learning_rate())),
        network.unroll_steps(), network.knotted(), network.parameter_count());
    if (metrics_text != last_metrics) {
      metrics_ptr->set_content(metrics_text);
      last_metrics = metrics_text;
      app.request_repaint();
    }

    const std::string status_text = std::format(
        "{} · 节点 {} / 边 {}（回边 {}）· 层 {} · 探针 delta {:.4f}{}",
        paused ? "已暂停" : "训练中", network.node_count(), network.edge_count(),
        network.recurrent_edges(), network.layer_count(),
        static_cast<double>(network.last_trace().final_delta),
        network.last_trace().converged ? " · 已收敛" : "");
    if (status_text != last_status) {
      status_ptr->set_content(status_text);
      last_status = status_text;
      app.request_repaint();
    }

    // 控制面状态刷新：`app.tick()` 里会 `server->poll()` 处理外部命令，
    // 所以**必须在 tick 之前**把当前状态抬给桥——否则这一轮的命令读到的是
    // 上一帧的步数/损失（第一次则为空）。开销是几个指针赋值，无拷贝。
    bridge_ptr->set_source(lab.source());

    if (!paused) app.request_repaint();
    app.tick();
    ++ticks;
    app.pace_loop(frame_start);
  }

  st::log::out("netlab 退出：{} 帧，{} 步，loss={:.5f} acc={:.1f}%\n", static_cast<int>(ticks),
               static_cast<int>(trainer.step()), static_cast<double>(trainer.last_loss()),
               static_cast<double>(trainer.last_accuracy()) * 100.0);
  return 0;
}

}  // namespace

ST_MAIN(run_app)
