/// 织网控制面的实现（见 `zhiwang_bridge.hpp`）。

#include "zhiwang_bridge.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <string>

#include "curved.hpp"
#include "discrete.hpp"
#include "learners.hpp"
#include "prototypes.hpp"
#include "st/core/json.hpp"
#include "st/math/geometry.hpp"
#include "structures.hpp"
#include "tasks.hpp"

namespace zhiwang {
namespace {

using st::Json;
using st::json_dump;
using st::json_parse;
using st::json_write_file;

/// 曲线对外投影的采样点数（**不是**控制点数：控制点是参数，采样点是形状）。
///
/// 为什么两者分开：控制点序列说明"参数是多少"，而 AI 判断"这条边学成了什么形状"
/// 看的是画出来那条线。采样点与视图里画的曲线同源（都是 `Curve::eval`），
/// 于是读到的形状与屏幕上看到的形状不可能不一致。
constexpr int kCurveSamples = 17;

[[nodiscard]] auto trim(std::string_view text) -> std::string_view {
  std::size_t begin = 0;
  std::size_t end = text.size();
  const auto is_space = [](char value) {
    return value == ' ' || value == '\t' || value == '\n' || value == '\r';
  };
  while (begin < end && is_space(text[begin])) ++begin;
  while (end > begin && is_space(text[end - 1])) --end;
  return text.substr(begin, end - begin);
}

/// 严格解析一个浮点（整串都被消费才算成功）。
[[nodiscard]] auto parse_float_strict(std::string_view text, float& out) -> bool {
  const std::string_view body = trim(text);
  if (body.empty()) return false;
  try {
    std::size_t used = 0;
    const float parsed = std::stof(std::string(body), &used);
    if (used != body.size()) return false;
    out = parsed;
    return true;
  } catch (...) {
    return false;
  }
}

/// 解析整数（同严格口径）。
[[nodiscard]] auto parse_int_strict(std::string_view text, int& out) -> bool {
  const std::string_view body = trim(text);
  if (body.empty()) return false;
  try {
    std::size_t used = 0;
    const int parsed = std::stoi(std::string(body), &used);
    if (used != body.size()) return false;
    out = parsed;
    return true;
  } catch (...) {
    return false;
  }
}

[[nodiscard]] auto truthy(std::string_view text) -> bool {
  return text == "1" || text == "true" || text == "on" || text == "yes";
}

[[nodiscard]] auto curve_samples(const Curve& curve) -> Json {
  Json samples = Json::array();
  const float low = curve.low();
  const float high = curve.high();
  const int steps = std::max(kCurveSamples - 1, 1);
  for (int index = 0; index < kCurveSamples; ++index) {
    const float ratio = static_cast<float>(index) / static_cast<float>(steps);
    samples.push_back(Json(curve.eval(low + (high - low) * ratio)));
  }
  return samples;
}

[[nodiscard]] auto knots_json(const Curve& curve) -> Json {
  Json values = Json::array();
  for (const float knot : curve.knots()) values.push_back(Json(knot));
  return values;
}

}  // namespace

void ZhiwangBridge::measure(const st::ui::RenderContext& context,
                        const st::ui::Constraints& constraints) {
  (void)context;
  (void)constraints;
  // 控制面不占布局：0×0（仍可被控制通道按 id 寻址）。
  measured_ = st::math::Size{0.0f, 0.0f};
}

void ZhiwangBridge::paint_content(const st::ui::RenderContext& context,
                              st::raster::Surface& canvas) const {
  (void)context;
  (void)canvas;
}

auto ZhiwangBridge::finish(std::string error) -> bool {
  last_error_ = std::move(error);
  mark_dirty();
  return last_error_.empty();
}

auto ZhiwangBridge::parse_params(std::string_view text, std::vector<float>& out) const -> std::string {
  if (source_.network == nullptr) return "网络未就绪";
  const std::string_view body = trim(text);
  if (body.empty()) return "参数为空";

  std::vector<float> values{};
  // 两种形态都收：JSON 数组（`[0.1, -0.2]`，与 `params` 属性的回读格式一致——
  // 读出来的能直接喂回去，这是"读-改-写"闭环的最低要求）与逗号/空白分隔的裸数字。
  // 方括号直接跳过，因此两种形态走同一条切分路径。
  std::string token{};
  const auto flush = [&values, &token]() -> bool {
    const std::string_view piece = trim(token);
    // ⚠ 必须**先解析再 clear**：`piece` 是指向 `token` 缓冲的视图，
    // `clear()` 之后它的内容已不可依赖。实测症状：每次写参数都被拒，
    // 而错误文案说"有无法解析的数字"（数字明明写得对）——典型的不报错的 UB。
    if (piece.empty()) {
      token.clear();
      return true;
    }
    float parsed = 0.0f;
    const bool ok = parse_float_strict(piece, parsed);
    token.clear();
    if (!ok) return false;
    values.push_back(parsed);
    return true;
  };
  for (const char value : body) {
    if (value == '[' || value == ']') continue;
    if (value == ',' || value == ' ' || value == '\t' || value == '\n' || value == '\r') {
      if (!flush()) return "参数里有无法解析的数字";
      continue;
    }
    token.push_back(value);
  }
  if (!flush()) return "参数里有无法解析的数字";
  if (values.empty()) return "参数为空";

  const int expected = ParameterCodec::size(*source_.network);
  if (static_cast<int>(values.size()) != expected) {
    return std::format("参数长度不符：给了 {} 个，当前结构需要 {} 个（结构变了旧参数就作废，"
                       "先读 params 再改）",
                       static_cast<int>(values.size()), expected);
  }
  out = std::move(values);
  return {};
}

auto ZhiwangBridge::get_property(std::string_view name) const -> std::optional<std::string> {
  const GraphNet* network = source_.network;
  const Trainer* trainer = source_.trainer;
  const Task* task = source_.task;
  if (network == nullptr) {
    // 未就绪时**不装作有值**：除诊断项外一律 nullopt，调用方据此知道还没起来。
    if (name == "last_action") return last_action_;
    if (name == "last_error") return last_error_;
    return std::nullopt;
  }

  if (name == "nodes") return std::format("{}", network->node_count());
  if (name == "edges") return std::format("{}", network->edge_count());
  if (name == "persistent_state") {
    // 持久状态（`forward_sequence_continuing` 的那一份）直接读——
    // 不看 `topology` 的 `node.value`：那个会被 `refresh_metrics` 的
    // `forward_sequence`（每次从零起跑）覆盖，拿它判“状态推没推进”会误判。
    // 空 = 尚未跑过。各值用逗号分隔。
    const std::vector<float>& state = network->persistent_state();
    if (state.empty()) return std::string{"none"};
    std::string text{};
    for (const float value : state) {
      if (!text.empty()) text.push_back(',');
      text += std::format("{:.4f}", static_cast<double>(value));
    }
    return text;
  }
  if (name == "recurrent") return std::format("{}", network->recurrent_edges());
  if (name == "layers") return std::format("{}", network->layer_count());
  if (name == "knots") return std::format("{}", network->knotted());
  if (name == "unroll") return std::format("{}", network->unroll_steps());
  if (name == "params_count") return std::format("{}", ParameterCodec::size(*network));
  if (name == "shape") {
    // 层宽从网络自身反推（不是回读启动参数）：结构生长之后
    // “每层几个节点”已经不是启动时那个 shape 了，读参数会说谎。
    std::string text{};
    for (int layer = 0; layer < network->layer_count(); ++layer) {
      int count = 0;
      for (const GraphNode& node : network->nodes()) {
        if (node.layer == layer) ++count;
      }
      if (!text.empty()) text.push_back(',');
      text += std::format("{}", count);
    }
    return text;
  }
  if (name == "task") return task != nullptr ? task->name : std::string{"none"};
  if (name == "structure") return source_.structure_key;
  if (name == "structures") {
    std::string text{};
    for (const Structure& structure : structure_catalog()) {
      if (!text.empty()) text += "\n";
      text += structure_summary(structure);
    }
    return text;
  }
  if (name == "prototypes") {
    // 穷举出来的原始原型（单车道、|E| ≤ N）：一行一个
    // `键 | 代/边数 | 性状 | 边集`——与 `prototype_edges_text` 同源。
    std::string text{};
    for (const Prototype& prototype : enumerate_prototypes(4)) {
      if (!text.empty()) text += "\n";
      text += std::format("{} | {}代 {}边 | {} | {}", prototype.key, prototype.generation,
                          static_cast<int>(prototype.edges.size()),
                          prototype_trait_text(prototype), prototype_edges_text(prototype));
    }
    return text;
  }

  // ── 离散图（「离散点 + 计算子」那条路）──
  //
  // 为何把两者分开报：`nodes`/`edges` 是旧结构的（全局参数向量），
  // `concepts`/`links` 是离散图的。数字放在一起会让人误以为是一个模型。
  if (const DiscreteGraph* discrete = source_.discrete; discrete != nullptr) {
    if (name == "concepts") return std::format("{}", discrete->count());
    if (name == "concept_names") {
      std::string text{};
      for (const Concept& c : discrete->concepts()) {
        if (!text.empty()) text += " | ";
        text += std::format("{}[{}]", c.name, operator_name(c.op));
      }
      return text;
    }
    if (name == "link_count") {
      int total = 0;
      for (const Concept& c : discrete->concepts()) total += static_cast<int>(c.links.size());
      return std::format("{}", total);
    }
    if (name == "lit") {
      // 当前被点亮（值超过阈）的概念——「这个系统此刻想到了什么」的直接答案。
      std::string text{};
      for (const Concept& c : discrete->concepts()) {
        if (std::abs(c.value) <= 0.01f) continue;
        if (!text.empty()) text += " | ";
        text += std::format("{}={:.2f}", c.name, static_cast<double>(c.value));
      }
      return text.empty() ? std::string{"（无）"} : text;
    }
  }

  if (name == "task_title") return task != nullptr ? task->title : std::string{"none"};
  if (name == "paused") return source_.paused ? "true" : "false";
  if (name == "learner") return source_.learner_key;
  if (name == "learner_label") {
    return source_.learner != nullptr ? source_.learner->name() : std::string{"梯度下降"};
  }
  if (name == "sigma") return std::format("{:.6f}", static_cast<double>(source_.sigma));
  if (name == "learning_rate") return std::format("{:.6f}", static_cast<double>(source_.lr));
  if (name == "step") return std::format("{}", trainer != nullptr ? trainer->step() : 0ULL);
  if (name == "loss") {
    return std::format("{:.6f}", static_cast<double>(trainer != nullptr ? trainer->last_loss() : 0.0f));
  }
  if (name == "accuracy") {
    return std::format("{:.4f}",
                       static_cast<double>(trainer != nullptr ? trainer->last_accuracy() : 0.0f));
  }
  if (name == "last_action") return last_action_;
  if (name == "last_error") return last_error_;
  if (name == "eval_loss") {
    return eval_loss_.has_value() ? std::format("{:.6f}", static_cast<double>(*eval_loss_))
                                  : std::string{"none"};
  }
  if (name == "converged") {
    const GraphTrace& trace = network->last_trace();
    return trace.converged ? "true" : "false";
  }
  if (name == "final_delta") {
    return std::format("{:.6f}", static_cast<double>(network->last_trace().final_delta));
  }
  if (name == "params") {
    const std::vector<float> values = ParameterCodec::encode(*network);
    return std::format("{}", json_dump(Json(values), false));
  }
  if (name == "topology" || name == "curves" || name == "snapshot") {
    // 三者在同一份结构上投影，分成三个名字是为了**按需取**：
    // `topology` 只有标量与形状（便宜、够判断结构），`curves` 带上完整采样，
    // `snapshot` 再把参数与指标一起收进去。一次全给会让"只想看有几个节点"的调用
    // 也要搬回几百个浮点。
    Json root = Json::object();
    root["task"] = task != nullptr ? task->name : std::string{"none"};
    root["structure"] = source_.structure_key;
    root["shape"] = get_property("shape").value_or(std::string{});
    root["nodes"] = network->node_count();
    root["edges"] = network->edge_count();
    root["recurrent"] = network->recurrent_edges();
    root["layers"] = network->layer_count();
    root["knots"] = network->knotted();
    root["unroll"] = network->unroll_steps();
    root["params_count"] = ParameterCodec::size(*network);
    Json nodes = Json::array();
    for (const GraphNode& node : network->nodes()) {
      Json item = Json::object();
      item["id"] = static_cast<std::int64_t>(node.id);
      item["label"] = node.label;
      item["layer"] = node.layer;
      item["value"] = node.value;
      item["bias"] = node.bias;
      item["bend"] = node.activation.bend();
      item["input"] = node.is_input;
      item["output"] = node.is_output;
      if (name == "curves") item["activation"] = curve_samples(node.activation);
      nodes.push_back(std::move(item));
    }
    root["node_list"] = std::move(nodes);
    Json edges = Json::array();
    for (const GraphEdge& edge : network->edges()) {
      Json item = Json::object();
      item["from"] = edge.from;
      item["to"] = edge.to;
      item["bend"] = edge.curve.bend();
      item["recurrent"] = edge.recurrent;
      if (name == "curves") {
        item["knots"] = knots_json(edge.curve);
        item["samples"] = curve_samples(edge.curve);
        item["at_neg1"] = edge.curve.eval(-1.0f);
        item["at_0"] = edge.curve.eval(0.0f);
        item["at_pos1"] = edge.curve.eval(1.0f);
      }
      edges.push_back(std::move(item));
    }
    root["edge_list"] = std::move(edges);
    if (name == "snapshot") {
      root["learner"] = source_.learner_key;
      root["step"] = static_cast<std::int64_t>(trainer != nullptr ? trainer->step() : 0);
      root["loss"] = trainer != nullptr ? trainer->last_loss() : 0.0f;
      root["accuracy"] = trainer != nullptr ? trainer->last_accuracy() : 0.0f;
      root["params"] = Json(ParameterCodec::encode(*network));
      Json history = Json::array();
      if (trainer != nullptr) {
        for (const double value : trainer->loss_history()) history.push_back(Json(value));
      }
      root["loss_history"] = std::move(history);
    }
    snapshot_json_ = json_dump(root, false);
    return snapshot_json_;
  }
  if (name == "inspect_edge") {
    return inspect_edge_.has_value() ? std::format("{}", *inspect_edge_) : std::string{"none"};
  }
  if (name == "curve") {
    // 选中一条边的读数：形状采样 + 三个定点值（与界面右下角那块面板同源）。
    if (!inspect_edge_.has_value()) return std::string{"none"};
    const int index = *inspect_edge_;
    if (index < 0 || index >= network->edge_count()) return std::string{"none"};
    const GraphEdge& edge = network->edges()[static_cast<std::size_t>(index)];
    Json item = Json::object();
    item["edge"] = index;
    item["from"] = edge.from;
    item["to"] = edge.to;
    item["recurrent"] = edge.recurrent;
    item["bend"] = edge.curve.bend();
    item["low"] = edge.curve.low();
    item["high"] = edge.curve.high();
    item["knots"] = knots_json(edge.curve);
    item["samples"] = curve_samples(edge.curve);
    item["at_neg1"] = edge.curve.eval(-1.0f);
    item["at_0"] = edge.curve.eval(0.0f);
    item["at_pos1"] = edge.curve.eval(1.0f);
    return json_dump(item, false);
  }
  return std::nullopt;
}

auto ZhiwangBridge::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "paused") {
    if (!hooks_.set_paused) return finish("未接线");
    return finish(hooks_.set_paused(truthy(value)));
  }
  if (name == "learning_rate" || name == "lr") {
    float parsed = 0.0f;
    if (!parse_float_strict(value, parsed)) return finish("learning_rate 需要数字");
    if (!hooks_.set_lr) return finish("未接线");
    return finish(hooks_.set_lr(parsed));
  }
  if (name == "sigma") {
    float parsed = 0.0f;
    if (!parse_float_strict(value, parsed)) return finish("sigma 需要数字");
    if (!hooks_.set_sigma) return finish("未接线");
    return finish(hooks_.set_sigma(parsed));
  }
  if (name == "unroll") {
    int parsed = 0;
    if (!parse_int_strict(value, parsed)) return finish("unroll 需要整数");
    if (!hooks_.set_unroll) return finish("未接线");
    return finish(hooks_.set_unroll(parsed));
  }
  if (name == "params") {
    std::vector<float> values{};
    const std::string error = parse_params(value, values);
    if (!error.empty()) return finish(error);
    if (!hooks_.set_params) return finish("未接线");
    last_action_ = "set_params";
    return finish(hooks_.set_params(values));
  }
  if (name == "inspect_edge") {
    const std::string_view body = trim(value);
    if (body == "none" || body.empty()) {
      inspect_edge_.reset();
      last_action_ = "inspect_edge";
      return finish({});
    }
    int parsed = 0;
    if (!parse_int_strict(body, parsed)) return finish("inspect_edge 需要整数或 none");
    if (source_.network == nullptr || parsed < 0 || parsed >= source_.network->edge_count()) {
      return finish(std::format("边下标越界：{}（共 {} 条）", parsed,
                                source_.network != nullptr ? source_.network->edge_count() : 0));
    }
    inspect_edge_ = parsed;
    last_action_ = "inspect_edge";
    return finish({});
  }
  if (name == "task") {
    if (!hooks_.set_task) return finish("未接线");
    last_action_ = "set_task";
    return finish(hooks_.set_task(std::string(trim(value))));
  }
  if (name == "structure") {
    if (!hooks_.set_structure) return finish("未接线");
    last_action_ = "set_structure";
    return finish(hooks_.set_structure(std::string(trim(value))));
  }
  if (name == "learner") {
    if (!hooks_.set_learner) return finish("未接线");
    last_action_ = "set_learner";
    return finish(hooks_.set_learner(std::string(trim(value))));
  }
  return false;
}

auto ZhiwangBridge::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"paused", "step", "learning_rate", "sigma", "unroll", "params",
                                  "inspect_edge", "task", "learner", "structure"});
}

auto ZhiwangBridge::readonly_property_names() const -> std::vector<std::string_view> {
  return Element::with_universal_readonly(
      {"nodes", "edges", "recurrent", "layers", "knots", "shape", "params_count", "task_title",
       "learner_label", "step", "loss", "accuracy", "converged", "final_delta", "topology",
       "curves", "snapshot", "curve", "eval_loss", "last_action", "last_error",
       "structures", "persistent_state", "prototypes",
       // 离散图（「离散点 + 计算子」）：与上面那套是**两个模型**，属性名刻意不重。
       "concepts", "concept_names", "link_count", "lit"});
}

auto ZhiwangBridge::invoke_action(std::string_view action, std::string_view argument) -> bool {
  last_action_ = std::string(action);
  const std::string_view arg = trim(argument);

  if (action == "step") {
    int count = 1;
    if (!arg.empty() && !parse_int_strict(arg, count)) return finish("step 需要整数步数");
    count = std::clamp(count, 1, 100000);
    if (!hooks_.step) return finish("未接线");
    return finish(hooks_.step(count));
  }
  if (action == "pause" || action == "resume") {
    const bool pause = action == "pause" ? !truthy(arg) : false;
    if (!hooks_.set_paused) return finish("未接线");
    return finish(hooks_.set_paused(pause));
  }
  if (action == "reset") {
    if (!hooks_.reset) return finish("未接线");
    return finish(hooks_.reset());
  }
  if (action == "task" || action == "set_task") {
    if (arg.empty()) return finish("task 需要任务名（temporal-xor / xor）");
    if (!hooks_.set_task) return finish("未接线");
    return finish(hooks_.set_task(std::string(arg)));
  }
  if (action == "structure" || action == "set_structure") {
    if (!hooks_.set_structure) return finish("未接线");
    return finish(hooks_.set_structure(std::string(arg)));
  }
  if (action == "learner" || action == "set_learner") {
    if (arg.empty()) return finish("learner 需要算法名（gradient / evolution / annealing / random）");
    if (!hooks_.set_learner) return finish("未接线");
    return finish(hooks_.set_learner(std::string(arg)));
  }
  if (action == "sigma") {
    float parsed = 0.0f;
    if (!parse_float_strict(arg, parsed)) return finish("sigma 需要数字");
    if (!hooks_.set_sigma) return finish("未接线");
    return finish(hooks_.set_sigma(parsed));
  }
  if (action == "lr" || action == "learning_rate") {
    float parsed = 0.0f;
    if (!parse_float_strict(arg, parsed)) return finish("lr 需要数字");
    if (!hooks_.set_lr) return finish("未接线");
    return finish(hooks_.set_lr(parsed));
  }
  if (action == "unroll") {
    int parsed = 0;
    if (!parse_int_strict(arg, parsed)) return finish("unroll 需要整数");
    if (!hooks_.set_unroll) return finish("未接线");
    return finish(hooks_.set_unroll(parsed));
  }
  if (action == "grow" || action == "add_node") {
    if (!hooks_.grow) return finish("未接线");
    return finish(hooks_.grow());
  }
  if (action == "prune") {
    if (!hooks_.prune) return finish("未接线");
    return finish(hooks_.prune());
  }
  if (action == "restart") {
    if (!hooks_.restart) return finish("未接线");
    return finish(hooks_.restart());
  }
  // ── 持久状态：「网络持续活着」──
  if (action == "keep_state") {
    // 参数：`on` / `off` / `1` / `0`（无参数 = on）
    bool enabled = true;
    if (!arg.empty()) {
      if (arg == "off" || arg == "0" || arg == "false") enabled = false;
    }
    if (!hooks_.set_keep_state) return finish("未接线");
    return finish(hooks_.set_keep_state(enabled));
  }
  if (action == "reset_state") {
    if (!hooks_.reset_state) return finish("未接线");
    return finish(hooks_.reset_state());
  }
  if (action == "save_state") {
    if (!hooks_.save_state) return finish("未接线");
    return finish(hooks_.save_state());
  }
  if (action == "restore_state") {
    if (!hooks_.restore_state) return finish("未接线");
    return finish(hooks_.restore_state());
  }
  if (action == "params" || action == "set_params") {
    std::vector<float> values{};
    const std::string error = parse_params(arg, values);
    if (!error.empty()) return finish(error);
    if (!hooks_.set_params) return finish("未接线");
    return finish(hooks_.set_params(values));
  }
  if (action == "add_concept") {
    if (!hooks_.add_concept) return finish("未接线");
    return finish(hooks_.add_concept(std::string{arg}));
  }
  if (action == "relate") {
    if (!hooks_.relate) return finish("未接线");
    return finish(hooks_.relate(std::string{arg}));
  }
  if (action == "recall") {
    if (!hooks_.recall) return finish("未接线");
    return finish(hooks_.recall(std::string{arg}));
  }
  if (action == "evaluate") {
    // 不给参数 = 评估当前模型（**不动网络**，纯前向）。
    std::vector<float> values{};
    if (!arg.empty() && arg != "current") {
      const std::string error = parse_params(arg, values);
      if (!error.empty()) return finish(error);
    }
    if (!hooks_.evaluate) return finish("未接线");
    float loss = 0.0f;
    const std::string error = hooks_.evaluate(values, loss);
    if (error.empty()) eval_loss_ = loss;
    return finish(error);
  }
  if (action == "inspect_edge" || action == "select_edge") {
    return set_property("inspect_edge", arg.empty() ? std::string_view{"none"} : arg);
  }
  if (action == "snapshot") {
    // `snapshot` 动作 = 把 `snapshot` 属性落的 JSON 写盘。
    //
    // 为何不单独给一份序列化：那会变成“读到的”与“落盘的”两份可能分家的字符串。
    // 直接取属性、解析、写盘后，落盘内容就是调用方能读到的同一份。
    if (arg.empty()) return finish("snapshot 需要落盘路径");
    const std::optional<std::string> text = get_property("snapshot");
    if (!text.has_value()) return finish("网络未就绪");
    const st::Status written = json_write_file(std::string(arg), json_parse(*text).value_or(Json::object()));
    return finish(written ? std::string{} : written.error().to_string());
  }
  return finish(std::format("未知动作：{}", action));
}

}  // namespace zhiwang
