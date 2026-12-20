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
/// | `zhiwang_view.*` | 投影/绘制/命中/选中曲线 | 不算前后向 |
/// | `main.cpp` | 装配 + 按时间配额推进训练 | 不画像素 |
///
/// ## 运行
///
/// ```sh
/// zhiwang --st-headless --steps 600 --st-frames 60      # 先训好再看
/// zhiwang --task parity --paused                   # 看静态结构（含环）
/// zhiwang --task parity --unroll 12 --lr 0.03      # 展开更深（记忆更长）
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
#include "st/app/app_icon.hpp"
#include "st/core/entry.hpp"
#include "st/core/log.hpp"
#include "st/core/time.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/basic/text.hpp"
#include "st/ui/components/navigation/toolbar.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/panel/panel.hpp"
#include "st/ui/components/feedback/sparkline.hpp"
#include "st/ui/components/layout/split_view.hpp"
#include "st/ui/components/basic/text.hpp"
#include "st/ui/components/layout/window_frame.hpp"
#include "st/ui/style/theme.hpp"

#include "battery/embed.hpp"

#include "corpus.hpp"
#include "curved.hpp"
#include "discrete.hpp"
#include "discrete_view.hpp"
#include "learners.hpp"
#include "prototypes.hpp"
#include "structures.hpp"
#include "zhiwang_bridge.hpp"
#include "zhiwang_view.hpp"
#include "tasks.hpp"

namespace {

using zhiwang::Curve;
using zhiwang::GraphNet;
using zhiwang::DiscreteView;
using zhiwang::ZhiwangView;

struct Options {
  st::app::CommonOptions common{};
  /// 任务名（见 `tasks.hpp`）：temporal-xor / xor / corpus-4level（真实语料四层）。
  std::string task{"temporal-xor"};
  /// 四层任务开哪几级粒度（`c` 字 / `w` 词 / `p` 短语）——对照实验的旋钮。
  /// 缺省三级全开；`--levels c` 就只用字。
  std::string levels{"cwp"};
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
  /// 用户是否**显式**给了 `--shape`。
  ///
  /// 为何不能靠 `shape.empty()` 判断：`parse_options` 会把默认值 `2,4,4,1` 填进去，
  /// 于是到这里 `shape` 永远非空——四层语料任务就永远拿不到它该有的层宽
  /// （实测：`--task corpus-4level` 下 `layers` 仍是 4、`shape` 仍是 `2,4,4,1`，
  /// 而层标签是四个粒度名，画出来对不上车道）。
  bool shape_from_user{false};
  int knots{9};
  bool trace_loss{false};
  /// 结构原型键名（`structures.hpp` 目录；`custom` = 按 `--shape` 自建）。
  std::string structure{"custom"};
};

/// 结构原型的键名清单（给命令行白名单与错误文案共用）。
///
/// 包含 `custom`、`structures.hpp` 的 20 个结构、以及 `prototypes.hpp` 的 38 个
/// 穷举原始原型（`p{代}-{序号}`）。三者读的是同一份名单——命令行、控制面、测试同源。
[[nodiscard]] auto structure_keys() -> std::vector<std::string_view> {
  // 穷举原型是临时容器，string_view 必须指向**静态**存下的那份——
  // 否则取完 key 临时对象析构，白名单里全变成悬垂指针（症状是随机报“未知结构”）。
  static const std::vector<zhiwang::Prototype> prototypes = zhiwang::enumerate_prototypes(4);
  std::vector<std::string_view> keys{"custom"};
  for (const zhiwang::Structure& structure : zhiwang::structure_catalog()) {
    keys.push_back(structure.key);
  }
  for (const zhiwang::Prototype& prototype : prototypes) {
    keys.push_back(prototype.key);
  }
  return keys;
}

/// 按当前选项建网：结构原型优先，`custom` 时回落到 `--shape` + 任务驱动的环。
///
/// 这是**唯一**的建网入口（启动与 `reset()` 共用）：两处各写一遍必然分家，
/// 症状是「换了结构、重置后又回去」。
///
/// 先查 `structures.hpp` 的 20 个结构，再查 `prototypes.hpp` 的穷举原始原型（`p{代}-{序号}`）。
/// 穷举原型是**单车道**（单输入单输出）：只接任务第一个输入通道，输出也只有一个——
/// 因此它用来研究「拓扑自身能干什么」，不是拿来替多通道任务的。
void build_network(zhiwang::GraphNet& network, Options& options, const zhiwang::Task& task) {
  if (options.structure != "custom") {
    if (const zhiwang::Structure* structure = zhiwang::find_structure(options.structure);
        structure != nullptr) {
      zhiwang::build_structure(network, *structure, task.input_count, task.output_count);
      // 展开步数不低于序列长度（否则后段输入重复最后一拍，多序列会混在一起）。
      network.set_unroll_steps(std::max(structure->unroll, task.sequence_steps));
      return;
    }
    const std::vector<zhiwang::Prototype> prototypes = zhiwang::enumerate_prototypes(4);
    if (const zhiwang::Prototype* prototype = zhiwang::find_prototype(prototypes, options.structure);
        prototype != nullptr) {
      zhiwang::build_prototype(network, *prototype);
      network.set_unroll_steps(std::max(network.unroll_steps(), task.sequence_steps));
      return;
    }
  }
  network.build_feedforward(options.shape, options.knots);
  network.set_unroll_steps(options.unroll);
  if (task.needs_recurrence) zhiwang::install_recurrence(network, options.seed);
}

[[nodiscard]] auto zhiwang_options() -> std::vector<st::app::AppOption> {
  return {st::app::takes_value("--task", "任务：temporal-xor / xor / corpus-4level（字词短语句）",
                               {"temporal-xor", "xor", "corpus-4level"}),
          st::app::takes_value("--structure",
                       "网络结构原型（20 种手挑结构 + 38 种穷举原始原型；缺省 custom = 按 --shape 自建）",
                               structure_keys()),
          st::app::takes_value("--levels", "四层任务开哪几级粒度：c 字 / w 词 / p 短语（缺省 cwp）",
                               {"cwp", "cw", "wp", "c", "w", "p"}),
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
  auto parsed = st::app::parse_options(argc, argv, zhiwang_options(), common, values);
  if (!parsed) return st::forward_error(parsed.error());
  if (common.show_help) return std::make_pair(Options{}, st::app::AppOptions{});

  Options options{};
  options.common = common;
  if (const std::string task = values.get("--task"); !task.empty()) options.task = task;
  if (const std::string levels = values.get("--levels"); !levels.empty()) options.levels = levels;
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
    options.shape_from_user = true;
  }
  if (options.shape.empty()) options.shape = {2, 4, 4, 1};
  if (const std::string text = values.get("--structure"); !text.empty()) options.structure = text;
  options.paused = values.has("--paused");
  options.trace_loss = values.has("--trace-loss");
  return std::make_pair(std::move(options), std::move(common.app));
}

int run_app(int argc, char** argv) {
  auto parsed = parse_options(argc, argv);
  if (!parsed) {
    st::log::err("zhiwang: {}\n", parsed.error().to_string());
    return 2;
  }
  Options options = std::move(parsed->first);
  if (options.common.show_help) {
    std::fputs(st::app::options_usage("zhiwang", zhiwang_options()).c_str(), stdout);
    return 0;
  }

  st::app::AppOptions app_options = std::move(parsed->second);
  app_options.title = "织网 · 弯曲标量图";
  if (app_options.theme_name.empty()) app_options.theme_name = "tokyo-night";
  app_options.theme = st::ui::ThemeMode::Dark;
  app_options.width = 1320.0f;
  app_options.height = 860.0f;
  app_options.fill_work_area = false;
  if (app_options.app_id.empty()) app_options.app_id = "dev.shuangtian.Zhiwang";
  st::app::icon::attach_png(app_options.window_icon_png,
                            b::embed<"apps/zhiwang/assets/zhiwang-icon.png">());
  st::app::icon::register_svg("zhiwang-logo",
                              b::embed<"apps/zhiwang/assets/zhiwang-logo.svg">());

  st::app::Application app("zhiwang", "0.2.0", app_options);

  // ── 任务与网络 ──
  //
  // 四层语料任务要**外部语料文件**（`corpus/zhiwang-4level.json`）：它是用户可反复改的
  // 工作对象，所以不进 exe（与建木的场景脚本同类）。找不到时退回合成任务而不是启动失败——
  // 否则单文件分发就再也跑不起来。
  zhiwang::Corpus corpus{};
  zhiwang::Task task = zhiwang::make_task(options.task, options.seed);
  std::vector<int> shape = options.shape;
  if (options.task == "corpus-4level") {
    corpus = zhiwang::load_corpus();
    if (corpus.sentences.empty()) {
      st::log::err("织网：找不到四层语料（apps/zhiwang/corpus/zhiwang-4level.json），"
                   "退回时序异或任务\n");
      task = zhiwang::make_task("temporal-xor", options.seed);
    } else {
      task = zhiwang::make_corpus_task(corpus, 32, options.levels);
      // 四层任务必须**四层宽**（字/词/短语/句），否则层标签画不到对应的车道上；
      // 用户显式给了 `--shape` 且不是四层时不抢他的决定，但会在日志里说清楚。
      if (options.shape_from_user && shape.size() != task.layer_titles.size()) {
        st::log::out("织网：四层语料任务是 {} 层网络（字/词/短语/句），当前 --shape 给了 {} 层\n",
                     static_cast<int>(task.layer_titles.size()), static_cast<int>(shape.size()));
      } else if (!options.shape_from_user) {
        // 四层要与四个粒度**一一对应**：输入层=字、隐层=词、隐层=短语、输出层=句。
        // 输入层宽度**必须等于输入通道数**（`kSymbolBits + 1 = 7`）：每拍进 7 个标量，
        // 网络只有 7 个输入节点才能逐通道接住。给少了就丢位（字就分不开，实测 acc 卡 53%）。
        shape = {zhiwang::kSymbolBits + 1, 10, 8, 1};
      }
      // 展开步数要与序列长度对齐：序列比展开长时后段输入会被“重复最后一拍”（见 forward_sequence），
      // 那会让字/词/短语三块混在一起。四层任务的序列长度是宿主算出来的，直接用上。
      options.unroll = std::max(options.unroll, task.sequence_steps);
      // 四层任务的网络宽度与展开步数在这里定下来（见上方装配段）——
      // 写回 `options` 而不是另存一份：`reset()` 与装配段用的是同一个来源。
      options.shape = shape;
    }
  }
  GraphNet network{};
  build_network(network, options, task);

  zhiwang::Trainer trainer{};
  trainer.attach(&network, task);
  trainer.set_learning_rate(options.learning_rate);
  trainer.set_paused(options.paused);

  // ── 离散图：**离散点 + 计算子**（本次要做的那条路）──
  //
  // 初始世界刻意很小：4 个概念、5 条关联，**每条只观测一次**。
  // 这就是「小样本」的字面展示：一个概念只需“被看见过一次”就能参与推理。
  // 它与 `network` 并存，不互相影响——两者是两条路的对照。
  zhiwang::DiscreteGraph discrete{};
  {
    const int apple = discrete.add_concept("苹果");
    const int red = discrete.add_concept("红色");
    const int sweet = discrete.add_concept("甜");
    const int fruit = discrete.add_concept("水果");
    discrete.concepts()[static_cast<std::size_t>(apple)].is_input = true;
    discrete.observe(apple, red, 1.0f);      // 苹果是红的
    discrete.observe(apple, sweet, 1.0f);    // 苹果是甜的
    discrete.observe(apple, fruit, 1.0f);    // 苹果是水果
    discrete.activate({{apple, 1.0f}}, 3);
  }

  // ── 学习模式：梯度下降 / 无梯度搜索 ──
  //
  // 两套并存，而不是换掉梯度：梯度下降在本模型上仍是个快而准的对照，
  // 留着才能回答“无梯度差多少、差在哪里”。
  //
  // 声明在这里（早于界面回调）：回调要捕获它。
  std::unique_ptr<zhiwang::Learner> learner{};
  auto use_gradient = options.learner.empty();
  if (!use_gradient) {
    learner = zhiwang::make_learner(options.learner);
    learner->set_sigma(options.sigma);
    learner->reset(network, task);
  }

  // ── 界面 ──
  auto frame = std::make_unique<st::ui::WindowFrame>("织网 · 弯曲标量图");
  frame->set_id("window-frame");
  frame->set_window_control(&app);
  if (frame->title_bar() != nullptr) {
    frame->title_bar()->set_id("titlebar");
    st::app::icon::apply_brand(frame->title_bar(), "zhiwang-logo");
  }

  auto root = std::make_unique<st::ui::Panel>(st::ui::FlexDirection::Column);
  root->set_id("app-root");
  root->style().grow = true;

  // ── 控制面：`#zhiwang`（0×0，不占布局）──
  //
  // 放在根列**第一个**：任何布局下都存在、都能被控制通道 `find id=zhiwang` 寻址。
  // 它是 AI 的"实验台动作面"（训练步进/算法/超参/结构生长/参数与曲线读取），
  // 与 `#zhiwang-view` 的分工：视图负责**看**（相机、命中），这里负责**算**。
  auto bridge = std::make_unique<zhiwang::ZhiwangBridge>();
  bridge->set_id("zhiwang");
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
      std::format("离散点 + 计算子 · {} · 概念靠关联相连，加新的不动旧的", task.title));
  subtitle->set_id("app-subtitle");
  subtitle->set_tone(st::ui::Tone::Muted);
  subtitle->style().grow = true;
  bar->add_child(std::move(subtitle));

  // 两个视图的切换（离散图 / 弯曲标量图对照）
  auto switch_view_button = std::make_unique<st::ui::Button>("切到弯曲图", st::ui::Variant::Ghost);
  switch_view_button->set_id("btn-switch-view");
  auto* switch_view_ptr = switch_view_button.get();
  bar->add_child(std::move(switch_view_button));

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

  // 两个视图共用一个**槽**：在树上的那块归 `SplitView`，不在树上的那块归槽。
  // 槽的字段是 `unique_ptr<Element>`（不是某个具体视图类型）：切走时从
  // `SplitView` 摘下交回槽，切回来时再挂上去——所有权始终唯一。
  struct ViewSlot {
    std::unique_ptr<st::ui::Element> discrete{};
    std::unique_ptr<st::ui::Element> graph{};
    bool showing_discrete{true};
  };
  auto slot = std::make_shared<ViewSlot>();

  // ── 主视图：**离散图的画布**（「离散点 + 计算子」那条路）──
  //
  // 为何把它当主视图、把 `ZhiwangView` 退为对照：用户要的是「关联认知」而不是
  // 「参数向量拟合」。把看不见的那一半（真正在长的那一半）放到眼皮底下，
  // 才能让人一眼看到“又多了多少概念、最早学的还在不在”。
  auto discrete_view = std::make_unique<DiscreteView>();
  discrete_view->set_id("discrete-view");
  discrete_view->bind(&discrete);
  // 指针会在“切视图”时随 `unique_ptr` 进出树，所以存一个**可变槽**，
  // Lab 读的是槽里的当前值，而不是构造时的快照。
  auto discrete_slot = std::make_shared<DiscreteView*>(discrete_view.get());
  auto* discrete_ptr = discrete_view.get();
  split->set_first(std::move(discrete_view));

  // 对照视图（旧的弯曲标量图）：建好但**先不进树**，切过去时再挂。
  // 为何不两棵一起挂再切 visible：`SplitView` 只给两个面板位，塞第三个需要
  // 额外的容器层；而这两个视图的价值只在“对比看”，来回切就够。
  auto graph_view = std::make_unique<ZhiwangView>();
  graph_view->bind(&network);
  graph_view->set_layer_titles(task.layer_titles);
  graph_view->frame_all();
  graph_view->set_id("graph-view");
  auto* view_ptr = graph_view.get();
  slot->graph = std::move(graph_view);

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

  // 结构原型切换：20 种手挑结构 + 38 种穷举原始原型逐个循环。
  st::ui::Panel* shape_row = make_row("row-shape");
  auto* structure_button = add_button(shape_row, "btn-structure", std::format("结构：{}", options.structure).c_str());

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

  // 选中项读数：“点一个概念 → 它和谁有关”。
  //
  // 为何与旧视图的 `curve-info` 共用同一个元素：两者都是“选中了什么就显示什么”，
  // 而界面上同时只需要一份读数。切到弯曲图时写曲线，切回离散图时写关联。
  auto curve_info = std::make_unique<st::ui::Text>("点一个概念看它和谁有关");
  curve_info->set_id("curve-info");
  curve_info->set_tone(st::ui::Tone::Accent);
  curve_info->set_font_size(12.0f);
  curve_info->set_multiline(true);
  curve_info->set_max_lines(6);
  auto* curve_ptr = curve_info.get();
  side->add_child(std::move(curve_info));

  // 点一个概念 → 侧栏写出“它和谁有关”。
  //
  // 为何放在视图回调里：选中的**真值在视图里**（命中测试在那里做），
  // 宿主只把“刚选中的东西”渲染成可读文本——与旧视图的 `curve-info` 同一分工。
  // 一次性拿到的指针：视图切走/换回时机不变，而 `curve_ptr` 的寿命与整棵界面一致。
  if (auto** view_slot = discrete_slot.get(); *view_slot != nullptr) {
    (*view_slot)->on_selection_changed = [view_slot, curve_ptr, &discrete] {
      DiscreteView* view = *view_slot;
      if (view == nullptr) return;
      const auto picked = view->picked();
      if (!picked.has_value()) {
        curve_ptr->set_content("点一个概念看它和谁有关");
        return;
      }
      const zhiwang::Concept* node = discrete.concept_at(*picked);
      if (node == nullptr) return;
      std::string text = std::format("{} · {}", node->name, zhiwang::operator_name(node->op));
      // 三条最有说服力的读数：自身值、关联数、被证据强化过多少次
      int evidence = 0;
      for (const zhiwang::Link& l : node->links) evidence += l.evidence;
      text += std::format("\n值 {:.2f} · 入关联 {} 条 · 累计证据 {}", static_cast<double>(node->value),
                          static_cast<int>(node->links.size()), evidence);
      const auto links = discrete.strongest_links(*picked, 5);
      if (links.empty()) {
        text += "\n（还没有关联：给它挂一条就成知识）";
      } else {
        text += "\n";
        for (std::size_t i = 0; i < links.size(); ++i) {
          const auto& [source, link] = links[i];
          if (i > 0) text += "\n";
          text += std::format("← {}   {:.2f}×{}", source, static_cast<double>(link.weight), link.evidence);
        }
      }
      curve_ptr->set_content(text);
    };
  }

  auto hint = std::make_unique<st::ui::Text>(
      "拖拽旋转 · 滚轮缩放 · 中键平移 · 双击复位\n点击概念：看它和谁有关（强度×证据数）");
  hint->set_id("hint");
  hint->set_tone(st::ui::Tone::Muted);
  hint->set_font_size(12.0f);
  hint->set_multiline(true);
  hint->set_max_lines(3);
  side->add_child(std::move(hint));

  split->set_second(std::move(side));
  auto* split_ptr = split.get();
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
  // （`#zhiwang` 的 set/invoke）都调用它。
  //
  // 为何不能各写一份：“改模型 + 刷视图 + 更新读数/曲线/日志”是一组**原子**动作，
  // 两份实现迟早分家（症状：模型真的变了，而屏幕上的曲线还是旧的、读数说没变——
  // 比报错难查得多）。每个方法返回**失败原因**（空 = 成功），供控制面原样回给调用方。
  struct Lab {
    zhiwang::GraphNet& network;
    zhiwang::Trainer& trainer;
    zhiwang::Task& task;
    ZhiwangView* view;
    st::ui::Sparkline* chart;
    st::ui::Text* log;
    st::ui::Button* pause_button;
    st::ui::Button* learn_button;
    std::unique_ptr<zhiwang::Learner>& learner;
    bool& paused;
    bool& use_gradient;
    /// 四层语料（只在 `--task corpus-4level` 时非空）。
    ///
    /// 为何作为成员而不是外层局部：`switch_task` 要用它重建任务，而 Lab 是聚合体，
    /// 不能隐式捕获外层局部——写成 `Corpus& corpus` 引用更直接。
    zhiwang::Corpus& corpus;
    /// **离散视图**（可空：视图被切走时它不在树上）。
    ///
    /// 为何存可变槽而不是裸指针：切视图时 `unique_ptr` 会进出树，指针会变；
    /// 而图变了必须**立即**标脏——否则界面停在旧快照上（实测：`relate` 成功、
    /// `concepts` 从 4 涨到 20，而画面上的点还是 4 个——数据在长、看得见的那半没跟上）。
    std::shared_ptr<DiscreteView*> view_discrete;
    /// **离散图**（「离散点 + 计算子」那条路）。与 `network` 平级并存：
    /// 前者是「全局参数向量 + 曲线」的对照，后者是本次要做的那条路。
    zhiwang::DiscreteGraph& discrete;
    /// 非 const：四层语料任务切换时要改 `shape`/`unroll`（层宽与展开步数必须跟任务一起变），
    /// 而 `reset()` 用的是同一份来源——若拆成两处，迟早会出现“任务换了、宽度没换”的分家。
    Options& options;
    /// 当前算法的**键名**（`gradient`/`evolution`/`annealing`/`random`）。
    ///
    /// 为何单独存一份而不是从 `learner->name()` 反推：那名字是中文展示名
    ///（「进化搜索」「模拟退火」），反推需要一张字符串映射表且随文案一变就错；
    /// 控制面要的是**协议名**，两者不该互相派生。
    std::string learner_key{};

    // ── 跨调用持久状态（「网络持续活着」）──
    //
    // 默认**关**：保持旧行为（每次前向从零起跑，训练可复现、指标可对比）。
    // 打开后，`step` 之间的状态会延续，于是“网络一直在跑”才成立。
    /// 是否跨 `step` 延续状态。
    bool keep_state{false};
    /// 最近一次 `save_state` 的快照（按节点 label）。
    std::vector<std::pair<std::string, float>> state_snapshot{};
    /// 最近一条人工说明（动作成功后的提示文本）。
    ///
    /// 为何需要：`finish` 的约定是“**空串 = 成功**，非空 = 错误原因”，
    /// 所以成功路径**不能**把说明文本当返回值（否则动作会被当成失败）。
    /// 说明放这里，供后续查证。
    std::string last_note{};
    void set_status(std::string note) { last_note = std::move(note); }

    /// 训练一步（梯度或学习器“一次候选生成 + 评估”）。
    void train_once() {
      if (learner) {
        learner->step(network, task);
        trainer.bump_step();
      } else {
        trainer.step_once();
      }
      // 持久状态打开时，让前向接着上次的末态跑（“网络持续活着”）。
      //
      // 为何放在训练一步之后而不是每帧：训练本身必须从确定初值出发
      // （`accumulate_sequence` 刻意不读 `state_`），否则重跑同一份数据得不到同一结果。
      // 这里只是额外推进“活的”那一份状态，供观查与后续在线实验用。
      //
      // ⚠ 空序列 `{}` 会被 `forward_sequence_continuing` 的早退直接挡掉
      //（`inputs_per_step.empty()` → 返回空 trace），因此必须给它**一拍零输入**：
      // `{{}}` = 1 拍、输入通道全 0。否则 `keep_state` 是空操作（实测：开着它，
      // `step` 前后节点值一格不动）。
      // ⚠ 还要把展开步数**还原成原值**（`network.unroll_steps()`）——
      // 不能写 `options.unroll`：`deep-memory` 等结构原型自己的 unroll=16，
      // 而 options.unroll 是 8，还原成它会把结构的展开步数改错（实测 16→8）。
      if (keep_state) {
        const int saved_unroll = network.unroll_steps();
        network.set_unroll_steps(1);
        network.forward_sequence_continuing({{}});
        network.set_unroll_steps(saved_unroll);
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
      // 暂停瞬间要重新按整库口径算一次：主循环里 `step_once` 会把 last_loss_/
      // last_accuracy_ 写成“刚跑的那一条序列”的读数，不重新算就会把那一串数字冻结在
      // 面板上（实测：temporal-xor 暂停后显示 loss=0.640000/acc=100%，而整库实际是 acc=50%）。
      if (paused) settle();
      return {};
    }

    /// 重建网络与任务。学习器也要跟着重建：它的参数向量与旧结构不匹配，
    /// 留着就是“在换新网络后用旧解”（`ParameterCodec::decode` 会整体拒绝，搜索原地不动）。
    auto reset() -> std::string {
      network = zhiwang::GraphNet{};
      build_network(network, options, task);
      trainer.attach(&network, task);
      trainer.set_learning_rate(options.learning_rate);
      trainer.set_paused(true);
      paused = true;
      view->set_flowing(false);
      pause_button->set_label("继续");
      if (learner) learner->reset(network, task);
      view->bind(&network);
      // 层标签跟着任务走：换任务不换标签的画法会让老名字（字/词/短语/句）留在
      // 合成任务的图上——那是**在说另一个任务的事**，比不画更糟。
      view->set_layer_titles(task.layer_titles);
      settle();
      return {};
    }

    auto switch_task(const std::string& name) -> std::string {
      if (name != "temporal-xor" && name != "xor" && name != "corpus-4level") {
        return std::format("未知任务：{}（可选 temporal-xor / xor / corpus-4level）", name);
      }
      if (name == "corpus-4level") {
        if (corpus.sentences.empty()) {
          return std::string("找不到四层语料文件（apps/zhiwang/corpus/zhiwang-4level.json）");
        }
        task = zhiwang::make_corpus_task(corpus, 32, options.levels);
        // 切到四层任务时网络必须跟着改宽（与装配段同一套参数），否则序列喂进去
        // 对不上输入通道数，报的错会是“越界”——离真因很远。
        options.shape = {zhiwang::kSymbolBits + 1, 10, 8, 1};
        options.unroll = std::max(options.unroll, task.sequence_steps);
      } else {
        task = zhiwang::make_task(name, options.seed);
      }
      const std::string error = reset();
      if (error.empty()) {
        log->set_content(std::format("换任务：{}（{} 条序列）", task.title,
                                     static_cast<int>(task.sequences.size())));
      }
      return error;
    }

    /// 换结构原型：设 `options.structure` 后重建网络。
    /// `custom`（或空）= 回到按 `--shape` 自建（保留现有形状作为起点）。
    /// 先查 20 个手挑结构，再查 38 个穷举原始原型（`p{代}-{序号}`）。
    auto switch_structure(const std::string& key) -> std::string {
      const std::vector<zhiwang::Prototype> prototypes = zhiwang::enumerate_prototypes(4);
      if (key.empty() || key == "custom") {
        options.structure = "custom";
      } else if (zhiwang::find_structure(key) == nullptr &&
                 zhiwang::find_prototype(prototypes, key) == nullptr) {
        return std::format("未知结构：{}（可用 --structure 列出 20 种结构原型与 38 种穷举原始原型；"
                           "custom 为自建形状）",
                           key);
      } else {
        options.structure = key;
      }
      const std::string error = reset();
      if (!error.empty()) return error;
      std::string title{"自建形状"};
      if (options.structure != "custom") {
        if (const zhiwang::Structure* structure = zhiwang::find_structure(options.structure);
            structure != nullptr) {
          title = structure->title;
        } else if (const zhiwang::Prototype* prototype =
                       zhiwang::find_prototype(prototypes, options.structure);
                   prototype != nullptr) {
          title = std::format("{}（{} 代 · {} 边 · {}）", prototype->key, prototype->generation,
                              static_cast<int>(prototype->edges.size()),
                              zhiwang::prototype_trait_text(*prototype));
        }
      }
      log->set_content(std::format("换结构：{} · {} 节点 / {} 边（回边 {}）", title,
                                   network.node_count(), network.edge_count(),
                                   network.recurrent_edges()));
      return {};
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
      learner = zhiwang::make_learner(key);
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
      if (!zhiwang::ParameterCodec::decode(network, values)) {
        return std::format("参数长度不符：给了 {} 个，当前结构需要 {} 个",
                           static_cast<int>(values.size()), zhiwang::ParameterCodec::size(network));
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
      loss = zhiwang::evaluate(network, task);
      return {};
    }

    /// 刷新给控制面看的只读快照（见 `ZhiwangStateSource`：桥不缓存副本）。
    auto source() -> zhiwang::ZhiwangStateSource {
      zhiwang::ZhiwangStateSource state{};
      state.network = &network;
      state.trainer = &trainer;
      state.task = &task;
      state.learner = learner.get();
      state.learner_key = learner_key;
      state.shape = options.shape;
      state.discrete = &discrete;
      state.structure_key = options.structure;
      state.knots = network.knotted();
      state.sigma = learner ? learner->sigma() : options.sigma;
      state.lr = trainer.learning_rate();
      state.paused = paused;
      return state;
    }

    /// 把按钮动作接到控制面钩子上（两边同一实现）。
    void bind_bridge(zhiwang::ZhiwangBridge& bridge) {
      zhiwang::ZhiwangBridge::Hooks hooks{};
      hooks.step = [this](int count) { return step(count); };
      hooks.set_paused = [this](bool value) { return set_paused(value); };
      hooks.reset = [this] { return reset(); };
      hooks.set_task = [this](const std::string& name) { return switch_task(name); };
      hooks.set_structure = [this](const std::string& key) { return switch_structure(key); };
      hooks.set_learner = [this](const std::string& key) { return switch_learner(key); };
      hooks.set_sigma = [this](float value) { return set_sigma(value); };
      hooks.set_lr = [this](float value) { return set_lr(value); };
      hooks.set_unroll = [this](int value) { return set_unroll(value); };
          hooks.grow = [this] { return grow(); };
    hooks.prune = [this] { return prune(); };
    hooks.restart = [this] { return restart(); };
    // 持久状态：「网络持续活着」
    hooks.set_keep_state = [this](bool enabled) -> std::string {
      keep_state = enabled;
      if (!enabled) network.reset_state();
      // ⚠ 返回**空串 = 成功**（`finish` 的约定：非空就是错误原因）。
      // 不要在成功路径返回说明文本，否则动作会被当成失败（实测踩过：
      // 返回“持久状态：开”导致 `handled=false`，而 `last_error` 里却写着成功文案）。
      set_status(enabled ? "持久状态：开（step 之间延续）" : "持久状态：关");
      return {};
    };
    hooks.reset_state = [this]() -> std::string {
      network.reset_state();
      set_status("持久状态已清零");
      return {};
    };
    hooks.save_state = [this]() -> std::string {
      state_snapshot = network.capture_state_by_label();
      set_status(std::format("已存下 {} 个节点状态", state_snapshot.size()));
      return {};
    };
    hooks.restore_state = [this]() -> std::string {
      if (state_snapshot.empty()) return "没有快照（先 save_state）";
      const int matched = network.restore_state_by_label(state_snapshot);
      set_status(std::format("已搬回 {} 个节点状态", matched));
      return {};
    };
      hooks.set_params = [this](const std::vector<float>& values) { return set_params(values); };
      hooks.evaluate = [this](const std::vector<float>& values, float& loss) {
        return evaluate(values, loss);
      };
      hooks.add_concept = [this](const std::string& arg) {
        const std::string error = add_concept(arg);
        invalidate_view();
        return error;
      };
      hooks.relate = [this](const std::string& arg) {
        const std::string error = relate(arg);
        invalidate_view();
        return error;
      };
      hooks.recall = [this](const std::string& arg) {
        const std::string error = recall(arg);
        invalidate_view();
        return error;
      };
      bridge.set_hooks(std::move(hooks));
    }

    // ── 离散图的三个人口（界面与 AI 共用）──

    /// 图变了之后让离散视图重算布局（槽里是当前挂在树上的那个视图，可能为空）。
    void invalidate_view() {
      if (view_discrete == nullptr || *view_discrete == nullptr) return;
      (*view_discrete)->invalidate();
    }

    /// 加一个概念。参数形如 `苹果` 或 `苹果:关联`（冒号后是计算子名）。
    auto add_concept(const std::string& arg) -> std::string {
      std::string name = arg;
      zhiwang::Operator op = zhiwang::Operator::Pass;
      if (const std::size_t colon = arg.rfind(':'); colon != std::string::npos) {
        name = arg.substr(0, colon);
        const std::string_view key{arg.data() + colon + 1, arg.size() - colon - 1};
        if (key == "pass" || key == "传导") op = zhiwang::Operator::Pass;
        else if (key == "constant" || key == "常量") op = zhiwang::Operator::Constant;
        else if (key == "threshold" || key == "阈值") op = zhiwang::Operator::Threshold;
        else if (key == "association" || key == "关联") op = zhiwang::Operator::Association;
        else if (key == "combine" || key == "组合") op = zhiwang::Operator::Combine;
        else if (key == "gate" || key == "门控") op = zhiwang::Operator::Gate;
        else return std::format("未知计算子：{}（可选 pass/constant/threshold/association/combine/gate）", key);
      }
      if (name.empty()) name = std::format("概念{}", discrete.count());
      const int index = discrete.ensure(name, op);
      // 新概念默认当“外部输入”：它由观测给值，不被关联改写。
      discrete.concepts()[static_cast<std::size_t>(index)].is_input = true;
      log->set_content(std::format("加概念：{}（{}）· 共 {} 个", name,
                                   zhiwang::operator_name(discrete.concepts()[static_cast<std::size_t>(index)].op),
                                   discrete.count()));
      return {};
    }

    /// 挂一条关联：`源 → 目标`，可带强度。**这就是一次观测。**
    auto relate(const std::string& arg) -> std::string {
      // 词法：`A>B` / `A>B:0.8` / `A->B`
      std::string text = arg;
      for (const char* arrow : {"->", "→"}) {
        while (true) {
          const std::size_t at = text.find(arrow);
          if (at == std::string::npos) break;
          text.replace(at, std::string{arrow}.size(), ">");
        }
      }
      const std::size_t arrow = text.find('>');
      if (arrow == std::string::npos) return "relate 需要「源>目标」，例：苹果>红色";
      std::string from = text.substr(0, arrow);
      std::string rest = text.substr(arrow + 1);
      float weight = 1.0f;
      if (const std::size_t colon = rest.rfind(':'); colon != std::string::npos) {
        const std::string piece = rest.substr(colon + 1);
        rest = rest.substr(0, colon);
        try { weight = std::stof(piece); } catch (...) { return "强度不是数字"; }
      }
      if (from.empty() || rest.empty()) return "relate 需要「源>目标」";
      const int a = discrete.ensure(from);
      const int b = discrete.ensure(rest);
      discrete.observe(a, b, weight);
      log->set_content(std::format("观测：{} → {}（强度 {:.2f}）· 共 {} 条关联", from, rest,
                                   static_cast<double>(weight), count_links()));
      return {};
    }

    /// 从某概念（或全部输入概念）激活一次，把点亮的概念写进日志与 `lit` 属性。
    auto recall(const std::string& arg) -> std::string {
      std::vector<std::pair<int, float>> seeds;
      if (!arg.empty()) {
        const auto found = discrete.find(arg);
        if (!found.has_value()) return std::format("没有这个概念：{}", arg);
        seeds.emplace_back(*found, 1.0f);
      } else {
        for (int i = 0; i < discrete.count(); ++i) {
          if (discrete.concepts()[static_cast<std::size_t>(i)].is_input) seeds.emplace_back(i, 1.0f);
        }
      }
      const auto trace = discrete.activate(seeds, 3);
      std::string text{};
      for (const int index : trace.fired) {
        const zhiwang::Concept* node = discrete.concept_at(index);
        if (node == nullptr) continue;
        if (!text.empty()) text += " | ";
        text += std::format("{}={:.2f}", node->name, static_cast<double>(node->value));
      }
      log->set_content(std::format("回想{}：{}", arg.empty() ? "全部" : ("「" + arg + "」"),
                                   text.empty() ? std::string{"（无）"} : text));
      return {};
    }

    [[nodiscard]] auto count_links() const -> int {
      int total = 0;
      for (const zhiwang::Concept& c : discrete.concepts()) total += static_cast<int>(c.links.size());
      return total;
    }
  };

  bool paused = options.paused;
  Lab lab{network, trainer, task,        view_ptr,  chart_ptr, log_ptr,
          pause_ptr, learn_label, learner, paused, use_gradient, corpus, discrete_slot, discrete,
          options, options.learner.empty() ? std::string{"gradient"} : options.learner};
  lab.bind_bridge(*bridge_ptr);
  // 启动前先抬一次状态：否则第一轮 `app.tick()` 里到达的指令会读到空网络指针。
  bridge_ptr->set_source(lab.source());

  pause_ptr->on_click = [&lab] { (void)lab.set_paused(!lab.paused); };
  view_ptr->set_flowing(!paused);
  fit_ptr->on_click = [view_ptr] { view_ptr->reset_view(); };

  // 结构原型循环：custom → 20 种 → 38 种穷举原始原型 → custom。按钮文案跟当前键名。
  structure_button->on_click = [&lab, structure_button] {
    std::vector<std::string> keys{"custom"};
    for (const zhiwang::Structure& structure : zhiwang::structure_catalog()) {
      keys.push_back(structure.key);
    }
    for (const zhiwang::Prototype& prototype : zhiwang::enumerate_prototypes(4)) {
      keys.push_back(prototype.key);
    }
    std::size_t position = 0;
    for (std::size_t index = 0; index < keys.size(); ++index) {
      if (keys[index] == lab.options.structure) position = index;
    }
    const std::string next = keys[(position + 1) % keys.size()];
    (void)lab.switch_structure(next);
    structure_button->set_label(std::format("结构：{}", lab.options.structure));
  };

  // ── 两个视图来回切 ──
  //
  // 为何是“替面板”而不是“切 visible”：`SplitView` 只给两个面板位，
  // 把第三个视图塞进去要多一层容器；而这两个视图只在“对比看”时有用，
  // 交替挂着就够，且不在树上的那个不参与布局/绘制（零开销）。
  //
  // 所有权：在树上的那块归 `SplitView`，不在树上的那块归槽（见上方 `ViewSlot`）。
  // 切换时**先把当前面板从分栏摘下收回槽**，再把另一块挂上去——两边都有主，
  // 不会出现“挂上去的那块是空指针、旧面板已被销毁”的丢视图。
  switch_view_ptr->on_click = [slot, switch_view_ptr, split_ptr, discrete_slot, discrete_ptr] {
    if (st::ui::Element* current = split_ptr->first(); current != nullptr) {
      std::unique_ptr<st::ui::Element> taken = split_ptr->remove_child(current);
      if (slot->showing_discrete) {
        slot->discrete = std::move(taken);
      } else {
        slot->graph = std::move(taken);
      }
    }
    slot->showing_discrete = !slot->showing_discrete;
    // 直接插回位置 0（**不能用 `set_first`**：它会把当时占据 0 号的 `side` 面板当
    // “旧面板”销毁）。此处 first 已经摘走，只剩 side 占着 0 号，插到它前面即可。
    if (slot->showing_discrete) {
      split_ptr->insert_child(0, std::move(slot->discrete));
      switch_view_ptr->set_label("切到弯曲图");
    } else {
      split_ptr->insert_child(0, std::move(slot->graph));
      switch_view_ptr->set_label("切到离散图");
    }
    // 槽里的裸指针跟着走：切走后它不在树上，保持 nullptr 以免 Lab 去标脏一个已移走的视图。
    *discrete_slot = slot->showing_discrete ? discrete_ptr : nullptr;
  };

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
      const zhiwang::GraphEdge& edge = network.edges()[static_cast<std::size_t>(*picked)];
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
      const zhiwang::GraphNode& picked_node = network.nodes()[static_cast<std::size_t>(*node)];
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
    st::log::out("zhiwang：预热 {} 步，loss={:.5f} acc={:.1f}%\n", options.steps,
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
      // 多行文本的 `set_content` 只走 `mark_layout_dirty()`（框架层刻意不报损坏区），
      // 而暂停后主循环不再续帧；行数不变时几何签名也不变 ⇒ 这一帧被当成空帧，
      // 画面停在旧数字上。补一条 `mark_dirty()` 把本元素报进损坏区。
      metrics_ptr->mark_dirty();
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
      status_ptr->mark_dirty();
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

  st::log::out("zhiwang 退出：{} 帧，{} 步，loss={:.5f} acc={:.1f}%\n", static_cast<int>(ticks),
               static_cast<int>(trainer.step()), static_cast<double>(trainer.last_loss()),
               static_cast<double>(trainer.last_accuracy()) * 100.0);
  return 0;
}

}  // namespace

ST_MAIN(run_app)
