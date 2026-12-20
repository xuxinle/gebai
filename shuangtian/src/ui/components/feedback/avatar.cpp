/// `Avatar` 的实现（从 `feedback.cpp` 聚合文件拆出，2026-12-20）。

#include "st/ui/components/feedback/avatar.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <span>
#include <utility>
#include <optional>

#include "st/core/string.hpp"
#include "st/raster/paint.hpp"
#include "st/math/path.hpp"
#include "st/ui/graphics/icon.hpp"
#include "st/ui/text/text_port.hpp"

#include "../components_internal.hpp"

namespace st::ui {

using components_internal::fill_round_rect;
using components_internal::text_port_of;
using components_internal::tone_from_name;

// —— Avatar ——

Avatar::Avatar(std::string name, float size)
    : name_(std::move(name)), size_(size > 0.0f ? size : kMedium) {
  style_.background = math::Color{0, 0, 0, 0};
  style_.width = size_;
  style_.height = size_;
  style_.radius = size_ * 0.5f;
  style_.text_align = TextAlign::Center;
}

void Avatar::set_name(std::string name) {
  if (name_ == name) return;
  name_ = std::move(name);
  mark_dirty();
}

void Avatar::set_size(float size) {
  const float clamped = size > 0.0f ? size : kMedium;
  if (size_ == clamped) return;
  size_ = clamped;
  style_.width = size_;
  style_.height = size_;
  style_.radius = size_ * 0.5f;
  style_.font_size = std::max(10.0f, size_ * 0.42f);
  mark_layout_dirty();
}

auto Avatar::initials() const -> std::string {
  std::size_t index = 0;
  char32_t value = 0;
  bool found = false;
  while (index < name_.size()) {
    const Codepoint codepoint = st::decode_utf8(name_, index);
    if (codepoint.bytes == 0U) break;
    if (!st::is_space_codepoint(codepoint.value)) {
      value = codepoint.value;
      found = true;
      break;
    }
  }
  if (!found) return {};
  if (value >= U'a' && value <= U'z') value = value - U'a' + U'A';
  std::string out;
  st::encode_utf8(value, out);
  return out;
}

void Avatar::apply_theme(const Theme& theme) {
  style_.background = math::Color{0, 0, 0, 0};  // 圆形底自绘（见 fill_round_rect 说明）
  style_.color = theme.colors().primary;
  style_.width = size_;
  style_.height = size_;
  style_.radius = size_ * 0.5f;
  style_.font_size = std::max(10.0f, size_ * 0.42f);
  style_.font_weight = FontWeight::SemiBold;
  style_.text_align = TextAlign::Center;
  style_.padding = math::Insets{};
  style_.border_color = math::Color{0, 0, 0, 0};
  style_.border_width = 0.0f;
  // 显式排版覆盖最后回放（与 Text/Button 同口径）：首字母走 paint_text（读 style_）。
  // 字号覆盖会盖过"按头像直径推字号"——那是显式意图，语义上应优先。
  apply_text_overrides();
}

void Avatar::measure(const RenderContext& context, const Constraints& constraints) {
  (void)context;
  float side = size_;
  if (constraints.max_width < kUnbounded) side = std::min(side, constraints.max_width);
  if (constraints.max_height < kUnbounded) side = std::min(side, constraints.max_height);
  measured_ = math::Size{side, side};
}

void Avatar::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  fill_round_rect(canvas, bounds_, style_.radius, context.theme.colors().primary_soft);
  paint_text(context, canvas, initials(), bounds_);
}

auto Avatar::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "name" || name == "text") return name_;
  if (name == "initials") return initials();
  if (name == "diameter") return std::format("{}", size_);
  return Element::get_property(name);
}

auto Avatar::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "name" || name == "text") {
    set_name(std::string(value));
    return true;
  }
  if (name == "diameter") {
    const auto parsed = st::parse_f64(value);
    if (!parsed.has_value()) return false;
    set_size(static_cast<float>(*parsed));
    return true;
  }
  return Element::set_property(name, value);
}

auto Avatar::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"name", "text", "initials", "size"});
}

auto Avatar::property_schema() const -> std::span<const PropertyDesc> {
  static constexpr PropertyDesc kDescs[] = {
      {.name = "name", .type = PropertyType::Text, .summary = "姓名（与 text 同义；取首字母/首字作头像字）"},
      {.name = "size",
       .type = PropertyType::Number,
       .min_value = 16.0f,
       .max_value = 128.0f,
       .step = 1.0f,
       .summary = "直径（px）"},
  };
  return kDescs;
}

}  // namespace st::ui

ST_UI_COMPONENT_IMPL(::st::ui::Avatar);
