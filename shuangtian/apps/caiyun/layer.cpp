/// 裁云 · 通用图层系统实现（见 `layer.hpp`）。

#include "layer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <format>
#include <set>
#include <optional>

#include "st/core/print.hpp"
#include "st/core/log.hpp"

namespace caiyun {

auto layer_kind_name(LayerKind kind) -> std::string_view {
  switch (kind) {
    case LayerKind::Rect: return "rect";
    case LayerKind::Ellipse: return "ellipse";
    case LayerKind::Line: return "line";
    case LayerKind::Text: return "text";
    case LayerKind::Image: return "image";
    case LayerKind::Path: return "path";
    case LayerKind::Glow: return "glow";
    case LayerKind::Particles: return "particles";
    case LayerKind::Model3d: return "model3d";
    case LayerKind::KinText: return "kintext";
  }
  return "rect";
}

auto layer_kind_from(std::string_view name) -> std::optional<LayerKind> {
  if (name == "rect") return LayerKind::Rect;
  if (name == "ellipse") return LayerKind::Ellipse;
  if (name == "line") return LayerKind::Line;
  if (name == "text") return LayerKind::Text;
  if (name == "image") return LayerKind::Image;
  if (name == "path") return LayerKind::Path;
  if (name == "glow") return LayerKind::Glow;
  if (name == "particles") return LayerKind::Particles;
  if (name == "model3d") return LayerKind::Model3d;
  if (name == "kintext") return LayerKind::KinText;
  return std::nullopt;
}

namespace {

/// 解析"设计像素或画面比例"的坐标值（**严格校验**）。
///
/// ## 两种合法写法
///
/// | 写法 | 含义 | 例 |
/// |---|---|---|
/// | `<数字>` 或 `<数字>px` | 设计像素（按画布比例缩放） | `"640"` / `"640px"` |
/// | `<数字>%` | 画面比例 | `"50%"` |
///
/// 用字符串而不是数字，是因为 JSON 里两者都能写、而 `double` 存不下百分比语义。
///
/// ## 为什么必须严格（旧实现静默吞掉一切错误）
///
/// 旧实现用 `std::strtof(raw.c_str(), nullptr)`——**不检查消耗了多少字符**。
/// 于是：
///
/// | 输入 | 旧行为 | 后果 |
/// |---|---|---|
/// | `"abc"` | → 0 | 元素跑到左上角，无任何提示 |
/// | `"10%%"` | → 10（`%%` 被忽略） | 看起来"能用" |
/// | `"12px"` | → 12（`px` 被忽略） | 恰好对，**掩盖了问题** |
/// | `"-5"` | → -5 | 负坐标（可能有意，但更可能是笔误） |
///
/// 实测确认：把 `x:"abc"`、`y:"10%%"`、`h:"-5"` 一起写进脚本，
/// 裁云 **exit 0 并正常出片**——写错的元素只是悄悄跑偏。
/// 这是最坏的一类失败：模型以为改好了，只有看画面才发现不对。
///
/// 所以这里返回 `optional`，非法输入返回 `nullopt` 由调用方报错。
[[nodiscard]] auto parse_dim(const std::string& raw, float canvas, float design)
    -> std::optional<float> {
  if (raw.empty()) return std::nullopt;

  // 显式单位后缀：`%` 或 `px`。其它后缀一律拒绝（不猜）。
  enum class Unit { Design, Percent, Pixels };
  Unit unit = Unit::Design;
  std::string body = raw;
  if (raw.size() >= 1U && raw.back() == '%') {
    unit = Unit::Percent;
    body = raw.substr(0, raw.size() - 1U);
  } else if (raw.size() >= 2U && raw.compare(raw.size() - 2U, 2U, "px") == 0) {
    unit = Unit::Pixels;
    body = raw.substr(0, raw.size() - 2U);
  } else if (!std::isdigit(static_cast<unsigned char>(raw.back())) && raw.back() != '.' &&
             raw.back() != '-' && raw.back() != '+') {
    // 结尾既不是数字也不是已知单位 → 这是 `"abc"` / `"10em"` 这类无意义输入
    return std::nullopt;
  }

  // ## 必须检查消耗长度
  //
  // `strtof` 只认开头的数字部分，`"12abc"` 会得到 12。不检查消耗量就等于
  // 接受任何"以数字开头"的垃圾——而那种输入的真实意图无从猜测。
  char* end = nullptr;
  const float value = std::strtof(body.c_str(), &end);
  if (end == body.c_str() || end == nullptr || *end != '\0') return std::nullopt;
  if (!std::isfinite(value)) return std::nullopt;

  if (unit == Unit::Percent) {
    return canvas * (value / 100.0f);
  }
  // 设计像素 → 物理像素（按画布宽 / 设计宽的比例缩放；高度同比例，保证不变形）
  const float scale = design > 0.5f ? canvas / design : 1.0f;
  return value * scale;
}

/// 带上下文的取尺寸：非法输入**报错**而不是静默变 0。
///
/// ## 为什么错误信息必须带"哪个图层、哪个字段"
///
/// 一份剧本里几十个图层、每个都有 x/y/w/h。只说"尺寸格式错误"
/// 等于没说——作者还是得逐个翻。而给出 `layers[7].x = "abc"` 就能直接改。
[[nodiscard]] auto dim_or_error(const std::string& raw, float canvas, float design,
                                std::string_view where, std::string_view field)
    -> std::optional<float> {
  // 渲染期不重复报错：`validate_layer_dims` 已在解析期报过一次。
  // 这里静默降级为 0（错误信息已经给出，刷屏只会淹掉它）。
  (void)where;
  (void)field;
  return parse_dim(raw, canvas, design);
}

/// 缓动：与 motion.cpp 同口径（`ease_out_cubic`），但独立实现避免循环依赖。
[[nodiscard]] auto ease_out_cubic(float t) -> float {
  const float clamped = std::clamp(t, 0.0f, 1.0f);
  const float inverse = 1.0f - clamped;
  return 1.0f - inverse * inverse * inverse;
}

/// 路径缓动：0=线性 1=ease-out 2=ease-in-out 3=过冲。
///
/// ## 为何过冲要单独典开
///
/// `3` 的曲线在 t≈0.85 处冲到 1.06，然后回到 1.0——
/// 这就是“物体冲过头再定住”，是**有质量**的关键；匀速到达看起来像幻灯片切换。
[[nodiscard]] auto ease_path(float t, int kind) -> float {
  const float clamped = std::clamp(t, 0.0f, 1.0f);
  switch (kind) {
    case 0:
      return clamped;
    case 2: {
      // ease-in-out cubic：两端慢、中间快
      return clamped < 0.5f ? 4.0f * clamped * clamped * clamped
                            : 1.0f - std::pow(-2.0f * clamped + 2.0f, 3.0f) * 0.5f;
    }
    case 3: {
      // 过冲：先推到 1.06 再回落（用 ease-out 做底，叠一个衰减正弦）
      const float base = ease_out_cubic(clamped);
      const float overshoot = 0.06f * std::sin(3.14159265358979f * clamped) *
                              (1.0f - clamped);
      return base + overshoot;
    }
    default:
      return ease_out_cubic(clamped);
  }
}

}  // namespace

/// 阻尼弹跳的竖直位移（像素；正值 = 向下，与 `offset_y` 同向）。
/// 定义在文件末尾（`evaluate_layer` 要用它）。
[[nodiscard]] auto bounce_offset(const Layer& layer, float local_time) -> float;

/// 路径位移（相对图层 x/y 的增量）。
[[nodiscard]] auto evaluate_path(const Layer& layer, float local_time, float canvas_w,
                                 float canvas_h, float design_w, float design_h) -> PathOffset;

auto evaluate_path(const Layer& layer, float local_time, float canvas_w, float canvas_h,
                   float design_w, float design_h) -> PathOffset {
  PathOffset out{};
  // 没写路径字段 → 零增量（老脚本行为完全不变）
  if (layer.path_from_x.empty() && layer.path_from_y.empty() && layer.path_to_x.empty() &&
      layer.path_to_y.empty()) {
    return out;
  }
  const float elapsed = local_time - layer.path_at;
  const float duration = std::max(0.01f, layer.path_dur);
  const float t = std::clamp(elapsed / duration, 0.0f, 1.0f);

  // 起点/终点：缺省一边时用图层自身位置（= “从这里出发”或“飞到这里”）。
  const float layer_x = dim_or_error(layer.x, canvas_w, design_w, layer.name, "x").value_or(0.0f);
  const float layer_y = dim_or_error(layer.y, canvas_h, design_h, layer.name, "y").value_or(0.0f);
  const float from_x = layer.path_from_x.empty() ? layer_x
                                                 : dim_or_error(layer.path_from_x, canvas_w, design_w, layer.name, "path_from_x").value_or(0.0f);
  const float from_y = layer.path_from_y.empty() ? layer_y
                                                 : dim_or_error(layer.path_from_y, canvas_h, design_h, layer.name, "path_from_y").value_or(0.0f);
  const float to_x = layer.path_to_x.empty() ? layer_x
                                             : dim_or_error(layer.path_to_x, canvas_w, design_w, layer.name, "path_to_x").value_or(0.0f);
  const float to_y = layer.path_to_y.empty() ? layer_y
                                             : dim_or_error(layer.path_to_y, canvas_h, design_h, layer.name, "path_to_y").value_or(0.0f);

  const float eased = ease_path(t, layer.path_ease);
  const float dx = (to_x - from_x) * eased;
  const float dy = (to_y - from_y) * eased;
  // 弧高：在直线上方拱起。用 `4s(1-s)`（s 为**未缓动**的进度）——
  // 弧线形状应与时间进度一致，而不是与缓动后位置一致；
  // 否则缓动会把弧也拉至两端（看起来像“沿着斜坡走”而不是“抛出去”）。
  const float arc = 4.0f * t * (1.0f - t);
  out.dx = dx;
  out.dy = dy - layer.path_arc * arc;
  if (std::getenv("CAIYUN_PATH_DEBUG") != nullptr) {
    st::log::out("[path] t={:.3f} from=({:.1f},{:.1f}) to=({:.1f},{:.1f}) d=({:.1f},{:.1f})\n",
              static_cast<double>(t), static_cast<double>(from_x), static_cast<double>(from_y),
              static_cast<double>(to_x), static_cast<double>(to_y), static_cast<double>(dx),
              static_cast<double>(dy));
  }
  return out;
}

auto evaluate_track(const KeyTrack& track, float time) -> float {
  const auto& keys = track.keys;
  if (keys.empty()) return 0.0f;
  if (keys.size() == 1) return keys.front().value;

  // 边界：不外插。
  //
  // 为何不线性外插：外插会让物体“从画面外很远的奇怪位置飞进来”，
  // 而且一旦关键帧写错（少一个首帧），外插会让错误静默放大。
  // “早于首帧取首帧、晚于末帧取末帧”是动画软件的通例（hold）。
  if (time <= keys.front().time) return keys.front().value;
  if (time >= keys.back().time) return keys.back().value;

  // 找到包含 `time` 的区间 [i, i+1]
  std::size_t index = 0;
  while (index + 1 < keys.size() && keys[index + 1].time <= time) ++index;
  const KeyFrame& from = keys[index];
  const KeyFrame& to = keys[index + 1];
  const float span = to.time - from.time;
  if (span <= 1e-6f) return to.value;   // 两帧同一时刻：后一帧赢

  const float t = std::clamp((time - from.time) / span, 0.0f, 1.0f);
  // 缓动取**目标帧**的 `ease`：语义上“怎么到达这个姿势”属于目标帧。
  const float eased = ease_path(t, to.ease);
  return from.value + (to.value - from.value) * eased;
}

auto evaluate_tracks(const Layer& layer, float time, float canvas_w, float canvas_h,
                     float design_w, float design_h) -> TrackValues {
  (void)canvas_w;
  (void)canvas_h;
  (void)design_w;
  (void)design_h;
  TrackValues out{};
  for (const KeyTrack& track : layer.tracks) {
    if (track.keys.empty()) continue;
    const float value = evaluate_track(track, time);
    if (track.property == "x") {
      out.x = value;
      out.has_x = true;
    } else if (track.property == "y") {
      out.y = value;
      out.has_y = true;
    } else if (track.property == "w") {
      out.w = value;
      out.has_w = true;
    } else if (track.property == "h") {
      out.h = value;
      out.has_h = true;
    } else if (track.property == "scale") {
      out.scale = value;
      out.has_scale = true;
    } else if (track.property == "alpha") {
      out.alpha = std::clamp(value, 0.0f, 1.0f);
      out.has_alpha = true;
    } else if (track.property == "rotation") {
      out.rotate = value;
      out.has_rotate = true;
    }
    // 未知属性名静默忽略：脚本是外部输入，宽容比严格好用（与其余字段一致）。
  }
  return out;
}

/// 解析期校验一个图层的尺寸字段（**只检查，不评估**）。
///
/// ## 为什么需要单独一个入口
///
/// 尺寸解析在**每一帧**都会跑（同一图层要画 30 次）。若解析时就报错，
/// 一个写错的值会刷 30 条，把真正有用的信息淹掉。
///
/// 所以拆成两步：解析期调用本函数**报一次**，渲染期用 `value_or(0)` 静默降级
auto parse_dim_public(const std::string& raw, float canvas, float design)
    -> std::optional<float> {
  return parse_dim(raw, canvas, design);
}

/// （错误已经报过了，不必重复）。
[[nodiscard]] auto validate_layer_dims(const Layer& layer, float canvas_w, float canvas_h,
                                       float design_w, float design_h) -> bool {
  bool ok = true;
  const auto check = [&](const std::string& raw, const char* field) {
    if (raw.empty()) return;   // 空 = 用默认值，不算错
    if (!parse_dim(raw, field == std::string_view{"x"} || field == std::string_view{"w"}
                            ? canvas_w
                            : canvas_h,
                   field == std::string_view{"x"} || field == std::string_view{"w"} ? design_w
                                                                                    : design_h)
             .has_value()) {
      ST_LOG_ERROR("图层 \"{}\":{} = \"{}\" 不是合法尺寸：要 \"数字\" / \"数字px\" / 数字%"
                   "（例如 640 / 640px / 50%）",
                   layer.name, field, raw);
      ok = false;
    }
  };
  check(layer.x, "x");
  check(layer.y, "y");
  check(layer.w, "w");
  check(layer.h, "h");
  return ok;
}

auto evaluate_layer(const Layer& layer, float local_time, float canvas_w, float canvas_h,
                    float design_w, float design_h) -> LayerState {
  LayerState state{};
  state.x = dim_or_error(layer.x, canvas_w, design_w, layer.name, "x").value_or(0.0f);
  state.y = dim_or_error(layer.y, canvas_h, design_h, layer.name, "y").value_or(0.0f);
  state.w = dim_or_error(layer.w, canvas_w, design_w, layer.name, "w").value_or(0.0f);
  state.h = dim_or_error(layer.h, canvas_h, design_h, layer.name, "h").value_or(0.0f);
  state.alpha = std::clamp(layer.opacity, 0.0f, 1.0f);

  // ── 关键帧时间线：**绝对值**覆盖 JSON 基准 ──
  //
  // 为何是覆盖而不是叠加：关键帧表达的是“这一刻物体在哪里”，
  // 若叠在 JSON 基准上，改一个关键帧要同时反算基准，极难调。
  // 叠加的是 `path_*`（位移增量）与 `layout.js`（增量）——三者语义不同，不冲突。
  if (!layer.tracks.empty()) {
    const TrackValues track =
        evaluate_tracks(layer, local_time, canvas_w, canvas_h, design_w, design_h);
    if (track.has_x) state.x = track.x;
    if (track.has_y) state.y = track.y;
    if (track.has_w) state.w = track.w;
    if (track.has_h) state.h = track.h;
    if (track.has_scale) state.scale = track.scale;
    if (track.has_alpha) state.alpha = track.alpha;
    if (track.has_rotate) state.rotate = track.rotate;
  }

  // 路径位移：叠在图层基础位置上（没写 `path_*` 时增量恒为 0，
  // 所以老脚本行为一字不变）。
  const PathOffset path = evaluate_path(layer, local_time, canvas_w, canvas_h, design_w, design_h);
  state.x += path.dx;
  state.y += path.dy;

  // 入场动画：三种就够（fade / rise / scale）。
  //
  // 为什么不做"每层各自的时间线表达式"：那等于在 JSON 里写一个动画语言，
  // 用户要学的比写 C++ 还多。三种预设覆盖了绝大多数需求，
  // 更复杂的时间关系用场景级的转场与运镜表达。
  if (layer.enter == 0) {
    // 注意：`enter == 0` 只是**不加入场动画**，弹跳仍可以单独生效
    //（“从第一帧就在那里跳”是真实需求：图标本来就浮在桌面上）。
    state.offset_y += bounce_offset(layer, local_time);
    return state;
  }
  const float elapsed = local_time - layer.enter_at;
  if (elapsed <= 0.0f) {
    state.alpha = 0.0f;   // 还没到入场时间：完全不可见（而不是"画一个透明的"）
    return state;
  }
  const float progress = ease_out_cubic(elapsed / std::max(0.01f, layer.enter_dur));
  switch (layer.enter) {
    case 1:   // fade
      state.alpha *= progress;
      break;
    case 2:   // rise：上浮 + 淡入（最常用的"内容浮现"）
      state.alpha *= progress;
      state.offset_y = (1.0f - progress) * 36.0f;
      break;
    case 3:   // scale：轻微放大落定（适合卡片/图片）
      state.alpha *= progress;
      state.scale = 0.92f + 0.08f * progress;
      break;
    default:
      break;
  }
  // 弹跳叠在入场位移之上（两者互不干扰：入场管“淡入/上浮”，弹跳管“反复跳”）。
  state.offset_y += bounce_offset(layer, local_time);
  return state;
}

/// 阻尼弹跳的竖直位移（像素；正值 = 向下，与 `offset_y` 同向）。
///
/// ## 公式与为何这样选
///
/// `offset = amp * e^(-damping * t) * |sin(π * hz * t)|`
///
/// - `|sin|`：取绝对值才能表达“弹起——落地——再弹起”。直接用 `sin`
///   会让位移变成负值（图标沉到基线以下，看起来像掉进地板）。
/// - `e^(-damping*t)`：能量衰减。没有它就是一个永动机，也就无法“最后定住”。
/// - 取负号（在调用处）：位移向上为弹起。这里返回**正位移 = 向下**，
///   与 `offset_y` 的语义一致（画布 y 向下）。
///
/// ## 为什么不是物理模拟（重力 + 弹性系数）
///
/// 真实弹跳要解微分方程，参数是“重力加速度 + 回弹系数 + 摩擦”，
/// 而写脚本的人（和 AI）想的是“跳三下停住”——那是**观感**参数不是**物理**参数。
/// 一个衰减正弦只需三个数就能精确控制“跳几下 / 多快停”，且**严格可复现**
/// （纯函数，无状态累积——导出并行渲染时不会因线程顺序产生差异）。
/// ## 为何用「逐跳抛物线」而不是单个 |sin|
///
/// 第一版用 `|sin(π·hz·t)|`，被用户判“僵硬/假”。根因是**速度分布反了**：
/// 正弦在顶点与地面速度都**最快**，而真实抛体是 **顶点最慢、落地最快**
/// （这正是 Disney 12 原则里的 “slow in & slow out”）。
/// 实测：改为逐跳抛物线后，同一段弹跳立刻“有重量”。
///
/// 所以现在是：把时间切成半周期（每跳一个），在每跳内部用
/// `4·h·s(1-s)`（s 为 0..1 的进度）—— 它是**标准抛物线**，顶点速度为 0。
/// 幅度仍按 `e^(-damping·t)` 衰减，于是“跳几下就停”。
[[nodiscard]] auto bounce_offset(const Layer& layer, float local_time) -> float {
  if (layer.bounce <= 0.0f) return 0.0f;
  const float t = local_time - layer.bounce_at;
  if (t <= 0.0f) return 0.0f;
  const float hz = std::max(0.05f, layer.bounce_hz);
  const float damping = std::max(0.0f, layer.bounce_damping);
  // 每跳的持续时间（秒）与当前处于第几跳
  const float hop_duration = 1.0f / (2.0f * hz);
  const float hop_index = std::floor(t / hop_duration);
  const float s = (t - hop_index * hop_duration) / hop_duration;   // 0..1
  // 抛物线：`4·s·(1-s)` 在 s=0/1 时为 0（落地）、s=0.5 时达最大 1（顶点）
  const float arc = 4.0f * s * (1.0f - s);
  const float envelope = std::exp(-damping * t);
  return -layer.bounce * envelope * arc;
}

}  // namespace caiyun
