/// `Canvas` 的实现：自由绘制区域（绘制指令驱动）。

#include "st/ui/components/basic/canvas.hpp"

#include <algorithm>
#include <format>

#include "st/core/json.hpp"
#include "st/math/path.hpp"
#include "st/raster/paint.hpp"
#include "st/raster/surface.hpp"
#include "st/ui/graphics/svg.hpp"   // parse_color：色值解析的唯一实现
#include "st/ui/text/text_port.hpp"

namespace st::ui {

namespace {

/// 从 JSON 取一个浮点（缺省或类型不符则用 fallback）。
[[nodiscard]] auto number_of(const Json& value, std::string_view key, float fallback) -> float {
  const Json* found = value.find(key);
  if (found == nullptr || !found->is_number()) return fallback;
  return static_cast<float>(found->get<double>());
}

/// 从 JSON 取一个字符串（缺省则空）。
[[nodiscard]] auto string_of(const Json& value, std::string_view key) -> std::string {
  const Json* found = value.find(key);
  if (found == nullptr || !found->is_string()) return {};
  return found->get<std::string>();
}

/// 从 JSON 取颜色。缺省或解析失败返回 false。
[[nodiscard]] auto color_of(const Json& value, std::string_view key, math::Color& out) -> bool {
  const std::string text = string_of(value, key);
  if (text.empty()) return false;
  const auto parsed = svg::parse_color(text);
  if (!parsed.has_value()) return false;
  out = *parsed;
  return true;
}

/// 解析 `points: [[x,y], …]`。
[[nodiscard]] auto points_of(const Json& value) -> std::vector<math::Point> {
  std::vector<math::Point> points;
  const Json* found = value.find("points");
  if (found == nullptr || !found->is_array()) return points;
  for (const auto& item : *found) {
    if (!item.is_array() || item.size() < 2) continue;
    if (!item[0].is_number() || !item[1].is_number()) continue;
    points.push_back(math::Point{static_cast<float>(item[0].get<double>()),
                                 static_cast<float>(item[1].get<double>())});
  }
  return points;
}

/// 一条指令的 op 名字 → 枚举。
[[nodiscard]] auto op_of(const std::string& name, std::string& out) -> bool {
  static constexpr std::string_view kKnown[] = {"clear",  "rect",  "circle", "line",
                                                "polyline", "polygon", "text"};
  for (const auto known : kKnown) {
    if (name == known) {
      out = name;
      return true;
    }
  }
  return false;
}

/// 从对齐名取 0/1/2。
[[nodiscard]] auto align_of(const std::string& name) -> int {
  if (name == "center") return 1;
  if (name == "right") return 2;
  return 0;
}

}  // namespace

Canvas::Canvas() = default;

void Canvas::apply_theme(const Theme& theme) {
  // Canvas 的背景不跟主题走：内容是自己画的，主题色反而会串。
  // 只取一个"未画区域的兜底色"（与文本区一致），让空白部分看起来不是破损。
  style_.background = theme.colors().surface;
}

void Canvas::measure(const RenderContext& context, const Constraints& constraints) {
  (void)context;
  // 尺寸走 `style_.width/height`（与所有组件同口径）。
  //
  // XML 的 `width`/`height` 属性由**通用 box 属性机制**填进 style_，
  // **不经 set_property**。踩过的坑：自造 `explicit_width_` 字段并想在
  // set_property 里处理它们，结果 XML 建的 canvas 恒为 0×0，
  // 表现为“提交了指令但一条都没画、截图也不变”。
  //
  // ⚠ 未指定时用 `max_*` 而不是 `available_*`：后者在无界时是调用方主轴空间的
  // 全部，会让 canvas 在行里吃掉整行。无界时退回 0，由父容器决定。
  if (style_.width == kAuto) {
    style_.width = constraints.max_width == kUnbounded ? 0.0f : constraints.max_width;
  }
  if (style_.height == kAuto) {
    style_.height = constraints.max_height == kUnbounded ? 0.0f : constraints.max_height;
  }
}

auto Canvas::set_commands(std::string_view commands_json) -> Status {
  const auto parsed = Json::parse(commands_json);
  if (parsed.is_discarded()) {
    // 保留旧指令：把已经能正常显示的画面因为一次笔误清空，是更坏的结果。
    return unexpected(ErrorCode::Parse, "canvas commands is not valid JSON");
  }
  if (!parsed.is_array()) {
    return unexpected(ErrorCode::Parse, "canvas commands must be a JSON array");
  }

  std::vector<Command> next;
  std::vector<std::string> diagnostics;
  next.reserve(parsed.size());

  for (std::size_t index = 0; index < parsed.size(); ++index) {
    const auto& item = parsed[index];
    if (!item.is_object()) {
      diagnostics.push_back(std::format("指令 #{}：不是对象，已跳过", index));
      continue;
    }
    const std::string raw_op = string_of(item, "op");
    std::string op;
    if (!op_of(raw_op, op)) {
      diagnostics.push_back(
          std::format("指令 #{}：未知 op \"{}\"，已跳过", index, raw_op));
      continue;
    }

    Command command;
    if (op == "clear") {
      command.op = Command::Op::Clear;
      if (!color_of(item, "color", command.fill)) {
        diagnostics.push_back(std::format("指令 #{}（clear）：color 缺失或非法", index));
        continue;
      }
      command.has_fill = true;
    } else if (op == "rect") {
      command.op = Command::Op::Rect;
      command.x = number_of(item, "x", 0.0f);
      command.y = number_of(item, "y", 0.0f);
      command.w = number_of(item, "w", 0.0f);
      command.h = number_of(item, "h", 0.0f);
      command.radius = number_of(item, "radius", 0.0f);
      command.has_fill = color_of(item, "fill", command.fill);
      command.has_stroke = color_of(item, "stroke", command.stroke);
      command.stroke_width = number_of(item, "width", 1.0f);
      if (!command.has_fill && !command.has_stroke) {
        diagnostics.push_back(std::format("指令 #{}（rect）：fill 与 stroke 都没有", index));
        continue;
      }
    } else if (op == "circle") {
      command.op = Command::Op::Circle;
      command.x = number_of(item, "cx", 0.0f);
      command.y = number_of(item, "cy", 0.0f);
      command.radius = number_of(item, "r", 0.0f);
      command.has_fill = color_of(item, "fill", command.fill);
      command.has_stroke = color_of(item, "stroke", command.stroke);
      command.stroke_width = number_of(item, "width", 1.0f);
      if (!command.has_fill && !command.has_stroke) {
        diagnostics.push_back(std::format("指令 #{}（circle）：fill 与 stroke 都没有", index));
        continue;
      }
    } else if (op == "line") {
      command.op = Command::Op::Line;
      command.x = number_of(item, "x1", 0.0f);
      command.y = number_of(item, "y1", 0.0f);
      command.w = number_of(item, "x2", 0.0f);
      command.h = number_of(item, "y2", 0.0f);
      command.has_stroke = color_of(item, "stroke", command.stroke);
      command.stroke_width = number_of(item, "width", 1.0f);
      if (!command.has_stroke) {
        diagnostics.push_back(std::format("指令 #{}（line）：stroke 缺失或非法", index));
        continue;
      }
    } else if (op == "polyline" || op == "polygon") {
      command.op = op == "polyline" ? Command::Op::Polyline : Command::Op::Polygon;
      command.points = points_of(item);
      command.has_fill = color_of(item, "fill", command.fill);
      command.has_stroke = color_of(item, "stroke", command.stroke);
      command.stroke_width = number_of(item, "width", 1.0f);
      if (command.points.size() < 2) {
        diagnostics.push_back(
            std::format("指令 #{}（{}）：points 少于 2 个", index, op));
        continue;
      }
      if (command.op == Command::Op::Polyline && !command.has_stroke) {
        diagnostics.push_back(std::format("指令 #{}（polyline）：stroke 缺失或非法", index));
        continue;
      }
      if (command.op == Command::Op::Polygon && !command.has_fill && !command.has_stroke) {
        diagnostics.push_back(std::format("指令 #{}（polygon）：fill 与 stroke 都没有", index));
        continue;
      }
    } else if (op == "text") {
      command.op = Command::Op::Text;
      command.text = string_of(item, "text");
      if (command.text.empty()) {
        diagnostics.push_back(std::format("指令 #{}（text）：text 为空", index));
        continue;
      }
      command.x = number_of(item, "x", 0.0f);
      command.y = number_of(item, "y", 0.0f);
      command.text_size = number_of(item, "size", 12.0f);
      command.align = align_of(string_of(item, "align"));
      if (!color_of(item, "color", command.fill)) {
        command.fill = math::Color{255, 255, 255, 255};
      }
      command.has_fill = true;
    }

    next.push_back(std::move(command));
  }

  // 只有解析成功才替换（且清掉 diagnostics 里的旧内容）。
  commands_json_ = std::string(commands_json);
  commands_ = std::move(next);
  diagnostics_ = std::move(diagnostics);
  mark_dirty();
  return {};
}

void Canvas::invalidate() { mark_dirty(); }

void Canvas::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  // `last_painted_commands_` 是 const 方法里要写的诊断计数，用 mutable 之外的
  // 办法——把它声明成 mutable（见头文件），这样 const paint 也能记。
  last_painted_commands_ = 0;

  const math::Rect box = bounds();
  for (const auto& command : commands_) {
    switch (command.op) {
      case Command::Op::Clear: {
        canvas.fill_rect(box, raster::Paint::solid(command.fill));
        break;
      }
      case Command::Op::Rect: {
        const math::Rect target{box.x + command.x, box.y + command.y, command.w, command.h};
        if (command.has_fill) {
          canvas.fill_rect(target, raster::Paint::solid(command.fill), command.radius);
        }
        if (command.has_stroke) {
          math::Path path;
          // 用四条边拼矩形（stroke 不做圆角：圆角描边在光栅化里是另一套逻辑，
          // 而这里的目标是"能画东西"而不是像素级对齐设计稿）。
          path.move_to({target.x, target.y});
          path.line_to({target.x + target.width, target.y});
          path.line_to({target.x + target.width, target.y + target.height});
          path.line_to({target.x, target.y + target.height});
          path.close();
          canvas.stroke_path(path, raster::Paint::solid(command.stroke), command.stroke_width);
        }
        break;
      }
      case Command::Op::Circle: {
        // 圆用 4 段贝塞尔近似（误差 < 0.03%，肉眼看不出）。
        constexpr float kKappa = 0.5522847498f;
        const float radius = command.radius;
        if (radius <= 0.0f) break;
        const float cx = box.x + command.x;
        const float cy = box.y + command.y;
        const float k = radius * kKappa;
        math::Path path;
        path.move_to({cx, cy - radius});
        path.cubic_to({cx + k, cy - radius}, {cx + radius, cy - k}, {cx + radius, cy});
        path.cubic_to({cx + radius, cy + k}, {cx + k, cy + radius}, {cx, cy + radius});
        path.cubic_to({cx - k, cy + radius}, {cx - radius, cy + k}, {cx - radius, cy});
        path.cubic_to({cx - radius, cy - k}, {cx - k, cy - radius}, {cx, cy - radius});
        path.close();
        if (command.has_fill) {
          canvas.fill_path(path, raster::Paint::solid(command.fill));
        }
        if (command.has_stroke) {
          canvas.stroke_path(path, raster::Paint::solid(command.stroke), command.stroke_width);
        }
        break;
      }
      case Command::Op::Line: {
        math::Path path;
        path.move_to({box.x + command.x, box.y + command.y});
        path.line_to({box.x + command.w, box.y + command.h});
        canvas.stroke_path(path, raster::Paint::solid(command.stroke), command.stroke_width);
        break;
      }
      case Command::Op::Polyline:
      case Command::Op::Polygon: {
        if (command.points.size() < 2) break;
        math::Path path;
        path.move_to({box.x + command.points[0].x, box.y + command.points[0].y});
        for (std::size_t i = 1; i < command.points.size(); ++i) {
          path.line_to({box.x + command.points[i].x, box.y + command.points[i].y});
        }
        if (command.op == Command::Op::Polygon) path.close();
        if (command.has_fill) {
          canvas.fill_path(path, raster::Paint::solid(command.fill));
        }
        if (command.has_stroke) {
          canvas.stroke_path(path, raster::Paint::solid(command.stroke), command.stroke_width);
        }
        break;
      }
      case Command::Op::Text: {
        const auto* port = context.text;
        if (port == nullptr) break;
        const float x = box.x + command.x;
        const float y = box.y + command.y;
        // 对齐：宽度由文本端口量出来（没有宽度就没法居中/右对齐）。
        const auto measured = port->measure(command.text, command.text_size);
        float draw_x = x;
        if (command.align == 1) draw_x = x - measured.width * 0.5f;
        else if (command.align == 2) draw_x = x - measured.width;
        port->draw(canvas, command.text, math::Point{draw_x, y}, command.text_size,
                   command.fill);
        break;
      }
    }
    ++last_painted_commands_;
  }
}

auto Canvas::semantics_text() const -> std::string {
  // canvas 的内容（绘制指令）对读屏不可见，所以这个描述是**唯一**的可访问信息。
  // 空 label 时给一句默认话，避免读屏用户面对完全空白。
  if (!label_.empty()) return label_;
  return "画布";
}

auto Canvas::property_names() const -> std::vector<std::string_view> {
  return {"commands", "label"};
}

auto Canvas::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "commands") return commands_json_;
  // 注意：`width`/`height` **不在这里**——它们是 box 属性，由通用机制写进 style_，
  // 不走 set_property。在属性表里声明它们会让 XML 报「读了不生效」。
  if (name == "label") return label_;
  return std::nullopt;
}

auto Canvas::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "commands") {
    // 属性写入路径**不报错**（`set_property` 只有 bool）：失败时保留旧指令，
    // 诊断记在 `diagnostics()` 里。这与 XML 的"坏属性只让界面少一块"同口径。
    (void)set_commands(value);
    return true;
  }
  if (name == "label") {
    label_ = std::string(value);
    return true;
  }
  return false;
}

auto Canvas::property_schema() const -> std::span<const PropertyDesc> {
  static constexpr PropertyDesc kDescs[] = {
      {.name = "commands",
       .type = PropertyType::Multiline,
       .summary = "绘制指令（JSON 数组）。op ∈ clear/rect/circle/line/polyline/polygon/text"},
      {.name = "label",
       .type = PropertyType::Text,
       .summary = "无障碍描述（canvas 内容对读屏不可见，必须给一句说明）"},
  };
  return kDescs;
}

}  // namespace st::ui

ST_UI_COMPONENT(::st::ui::Canvas, "Canvas");
ST_UI_COMPONENT_IMPL(::st::ui::Canvas);
