/// `Dialog` 的实现（从 `overlay.cpp` 聚合文件拆出，2026-12-20）。

#include "st/ui/components/overlay/dialog.hpp"

#include <algorithm>
#include <format>
#include <span>
#include <utility>
#include <optional>

#include "st/core/string.hpp"
#include "st/raster/paint.hpp"
#include "st/math/path.hpp"
// `Dialog` 要用 `Button` 当默认按钮——依赖写在用它的那个实现文件里
// （“一组件一头”：谁用谁 include，而不是整个组件族连带）。
#include "st/ui/components/basic/button.hpp"
#include "st/ui/text/text_port.hpp"

#include "../components_internal.hpp"

namespace st::ui {

using components_internal::draw_line;
using components_internal::fill_round_rect;
using components_internal::paint_raised_surface;
using components_internal::text_port_of;
using components_internal::tone_from_name;

namespace {

/// 正文最多折行数（超出以省略号收尾）。
inline constexpr std::size_t kMaxBodyLines = 12;

}  // namespace

// —— Dialog ——

Dialog::Dialog(std::string title, std::string body)
    : title_(std::move(title)), body_(std::move(body)) {
  style_.background = math::Color{0, 0, 0, 0};
  set_focusable(true);  // Esc 需要键盘焦点
}

void Dialog::set_title(std::string title) {
  if (title_ == title) return;
  title_ = std::move(title);
  mark_layout_dirty();
}

void Dialog::set_body(std::string body) {
  if (body_ == body) return;
  body_ = std::move(body);
  mark_layout_dirty();
}

void Dialog::set_actions(std::vector<std::string> actions) {
  actions_ = std::move(actions);
  buttons_.clear();
  clear_children();
  const std::size_t count = actions_.size();
  for (std::size_t index = 0; index < count; ++index) {
    const bool primary = index + 1U == count;  // 末项为主按钮
    auto button = std::make_unique<Button>(
        actions_[index], primary ? Button::Variant::Primary : Button::Variant::Neutral,
        Button::Size::Medium);
    // 可预测 id：控制通道/自动化要能**点到**确认按钮。
    // 没有 id 时“确认对话框”只能靠坐标戳——“危险操作先确认”这条安全路径
    // 就成了唯一无法回归验证的路径（而它最该被验证）。
    // 对话框自己没设 id 时用基名 `dialog`。
    const std::string base = id().empty() ? std::string("dialog") : std::string(id());
    if (primary) {
      button->set_id(base + "-action-primary");
    } else {
      button->set_id(std::format("{}-action-{}", base, index));
    }
    button->on_click = [this, index]() {
      if (on_action) on_action(index);
    };
    buttons_.push_back(add_child(std::move(button)));
  }
  mark_layout_dirty();
}

void Dialog::set_viewport_rect(math::Rect rect) {
  viewport_ = rect;
  mark_layout_dirty();
}

auto Dialog::action_rect(std::size_t index) const noexcept -> math::Rect {
  if (index >= buttons_.size() || buttons_[index] == nullptr) return math::Rect{};
  return buttons_[index]->bounds();
}

void Dialog::dismiss() {
  if (on_dismiss) on_dismiss();
}

void Dialog::apply_theme(const Theme& theme) {
  const Metrics& metrics = theme.metrics();
  style_.background = math::Color{0, 0, 0, 0};
  style_.border_color = math::Color{0, 0, 0, 0};
  style_.border_width = 0.0f;
  style_.radius = metrics.radius_xl;
  style_.color = theme.colors().text;
  style_.font_size = metrics.font_base;
  style_.padding = math::Insets{};
}

void Dialog::measure(const RenderContext& context, const Constraints& constraints) {
  (void)context;
  float width = viewport_.width > 0.0f
                    ? viewport_.width
                    : (constraints.max_width < kUnbounded ? constraints.max_width : 640.0f);
  float height = viewport_.height > 0.0f
                     ? viewport_.height
                     : (constraints.max_height < kUnbounded ? constraints.max_height : 480.0f);
  if (constraints.max_width < kUnbounded) width = std::min(width, constraints.max_width);
  if (constraints.max_height < kUnbounded) height = std::min(height, constraints.max_height);
  measured_ = math::Size{width, height};
}

auto Dialog::body_lines(const RenderContext& context, float width) const -> std::vector<std::string> {
  if (body_.empty() || width <= 0.0f) return {};
  const TextPort& port = text_port_of(context);
  return port.wrap_limited(body_, context.theme.metrics().font_base, width, kMaxBodyLines);
}

void Dialog::arrange(const RenderContext& context, math::Rect rect) {
  bounds_ = rect;
  const Metrics& metrics = context.theme.metrics();
  const TextPort& port = text_port_of(context);

  // 卡片宽：420~520（视口过窄时退让到视口内）。
  const float available_width = std::max(0.0f, rect.width - metrics.space_lg * 2.0f);
  float card_width = std::clamp(rect.width * 0.82f, kMinWidth, kMaxWidth);
  if (card_width > available_width) card_width = available_width;
  if (card_width <= 0.0f) card_width = rect.width;

  const float content_width = std::max(0.0f, card_width - kPadding * 2.0f);
  const float title_line = title_.empty() ? 0.0f : port.line_height(metrics.font_xl);
  const std::vector<std::string> lines = body_lines(context, content_width);
  const float body_line = port.line_height(metrics.font_base);
  const auto line_count = static_cast<float>(lines.size());
  const float body_height = body_line * line_count;
  const float actions_height = buttons_.empty() ? 0.0f : metrics.control_height;

  float card_height = kPadding * 2.0f + title_line + body_height + actions_height;
  if (!title_.empty() && !lines.empty()) card_height += metrics.space_md;
  if (!buttons_.empty() && (title_line > 0.0f || body_height > 0.0f)) {
    card_height += metrics.space_xl;
  }
  const float max_height = std::max(0.0f, rect.height - metrics.space_lg * 2.0f);
  card_height = std::min(card_height, max_height);
  card_ = math::Rect{rect.x + (rect.width - card_width) * 0.5f,
                     rect.y + (rect.height - card_height) * 0.5f, card_width, card_height};

  // 底部按钮行：右对齐、间距 space_sm（末项在最右）。
  const float button_y = card_.bottom() - kPadding - actions_height;
  float cursor = card_.right() - kPadding;
  for (std::size_t index = buttons_.size(); index > 0; --index) {
    Element* button = buttons_[index - 1U];
    if (button == nullptr) continue;
    const Constraints unbounded;
    button->measure(context, unbounded);
    const math::Size size = button->measured_size();
    const float x = cursor - size.width;
    button->arrange(context, math::Rect{x, button_y, size.width, size.height});
    cursor = x - metrics.space_sm;
  }
  layout_dirty_ = false;
}

void Dialog::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty()) return;
  const Palette& colors = context.theme.colors();
  const Metrics& metrics = context.theme.metrics();

  // 遮罩（覆盖整个视口；半透明，底层内容仍可见）。
  canvas.fill_rect(bounds_, raster::Paint::solid(colors.overlay));
  if (card_.is_empty()) return;

  // 卡片：阴影 + `surface_raised` 底 + 玻璃边缘（亚克力抬升三件套，见 `paint_raised_surface`）。
  // 对话框是最高的一层，必须与它压着的遮罩/内容拉出层次——深色下尤其只能靠底色。
  paint_raised_surface(context, canvas, card_, metrics.radius_xl, shadow_lg(context.theme));

  const TextPort& port = text_port_of(context);
  const float content_width = std::max(0.0f, card_.width - kPadding * 2.0f);
  const float title_line = port.line_height(metrics.font_xl);
  const math::Rect title_box{card_.x + kPadding, card_.y + kPadding, content_width, title_line};
  // 注：TextPort 无字重概念，`font_xl` 的层级感由字号体现（权重语义在 style_ 中保留）。
  draw_line(context, canvas, title_, title_box, metrics.font_xl, colors.text);

  if (body_.empty()) return;
  const float body_line = port.line_height(metrics.font_base);
  float y = title_box.bottom() + metrics.space_md;
  const float limit = card_.bottom() - kPadding - (buttons_.empty() ? 0.0f : metrics.control_height) -
                      (buttons_.empty() ? 0.0f : metrics.space_xl);
  for (const std::string& line : body_lines(context, content_width)) {
    if (y + body_line > limit) break;
    port.draw(canvas, line, math::Point{card_.x + kPadding, y}, metrics.font_base, colors.text_muted);
    y += body_line;
  }
}

auto Dialog::on_event(const RenderContext& context, Event& event) -> bool {
  (void)context;
  switch (event.kind) {
    case EventKind::KeyDown:
      if (event.key == "Escape" || event.key == "Esc") {
        event.handled = true;
        dismiss();
        return true;
      }
      return false;
    case EventKind::MouseDown:
    case EventKind::Click:
    case EventKind::DoubleClick:
    case EventKind::TripleClick: {
      if (!card_.is_empty() && card_.contains(event.position)) {
        return true;  // 卡片内部：按钮已先行命中，其余区域不响应
      }
      event.handled = true;
      dismiss();
      return true;
    }
    case EventKind::MouseMove:
    case EventKind::Wheel:
      return true;  // 模态：吞掉指针与滚轮，避免穿透到底层内容
    default:
      return false;
  }
}

auto Dialog::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "title" || name == "text") return title_;
  if (name == "body" || name == "value") return body_;
  if (name == "actions") {
    std::string out;
    for (std::size_t index = 0; index < actions_.size(); ++index) {
      if (index > 0) out.push_back('|');
      out.append(actions_[index]);
    }
    return out;
  }
  if (name == "viewport") {
    return std::format("{},{},{},{}", viewport_.x, viewport_.y, viewport_.width, viewport_.height);
  }
  if (name == "card") {
    return std::format("{},{},{},{}", card_.x, card_.y, card_.width, card_.height);
  }
  return Element::get_property(name);
}

auto Dialog::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "title" || name == "text") {
    set_title(std::string(value));
    return true;
  }
  if (name == "body" || name == "value") {
    set_body(std::string(value));
    return true;
  }
  if (name == "actions") {
    std::vector<std::string> actions;
    if (value.empty()) {
      set_actions(std::move(actions));
      return true;
    }
    for (std::string_view part : st::split(value, '|')) actions.emplace_back(part);
    set_actions(std::move(actions));
    return true;
  }
  if (name == "viewport") {
    const std::vector<std::string_view> parts = st::split(value, ',');
    if (parts.size() != 4U) return false;
    float numbers[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    for (std::size_t index = 0; index < 4U; ++index) {
      const auto parsed = st::parse_f64(st::trim(parts[index]));
      if (!parsed.has_value()) return false;
      numbers[index] = static_cast<float>(*parsed);
    }
    set_viewport_rect(math::Rect{numbers[0], numbers[1], numbers[2], numbers[3]});
    return true;
  }
  return Element::set_property(name, value);
}

auto Dialog::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"title", "body", "actions", "viewport", "card", "value"});
}

auto Dialog::invoke_action(std::string_view action, std::string_view argument) -> bool {
  if (action == "dismiss" || action == "close") {
    dismiss();
    return true;
  }
  if (action == "action" || action == "invoke") {
    const auto parsed = st::parse_u64(argument);
    if (!parsed.has_value() || *parsed >= actions_.size()) return false;
    if (on_action) on_action(static_cast<std::size_t>(*parsed));
    return true;
  }
  return Element::invoke_action(action, argument);
}

}  // namespace st::ui

ST_UI_COMPONENT_IMPL(::st::ui::Dialog);
