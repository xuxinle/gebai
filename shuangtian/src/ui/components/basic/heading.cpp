/// `Heading` 的实现（从 `basic.cpp` 聚合文件拆出，2026-12-20）。

#include "st/ui/components/basic/heading.hpp"

#include <algorithm>
#include <format>
#include <optional>
#include <string>

#include "st/raster/paint.hpp"
#include "st/math/path.hpp"
#include "../components_internal.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/text/text_port.hpp"
#include "st/ui/components/basic/text.hpp"

namespace st::ui {

using components_internal::text_port_of;
using components_internal::paint_focus_ring;

Heading::Heading(std::string content, std::uint32_t level) : Text(std::move(content)) {
  set_level(level);
}

void Heading::set_level(std::uint32_t level) {
  level_ = level < 1 ? 1 : (level > 6 ? 6 : level);
  mark_layout_dirty();
  request_theme_refresh();   // 标题字号/字重由 `apply_theme` 按 `level_` 查 token
}

void Heading::apply_theme(const Theme& theme) {
  const Metrics& metrics = theme.metrics();
  float size = metrics.font_2xl;
  switch (level_) {
    case 1: size = metrics.font_3xl; break;
    case 2: size = metrics.font_2xl; break;
    case 3: size = metrics.font_xl; break;
    case 4: size = metrics.font_lg; break;
    default: size = metrics.font_base; break;
  }
  style_.font_size = size;
  style_.font_weight = level_ <= 2 ? FontWeight::Bold : FontWeight::SemiBold;
  style_.color = theme.colors().text;
  style_.background = math::Color{0, 0, 0, 0};
  apply_text_overrides();
}

// `Heading` 的属性面。
//
// 此前它**只有 `set_level` 而没有属性面入口**，于是 XML 里写
// `<Heading level="2">` 会被判为「值没被接受」（严格模式直接建树失败）、
// 控制通道 `set level=2` 报未知名——而组件明明支持这件事。
// 这类「能力存在但用不了」是框架缺口：三条入口（XML / 协议 / 脚本）共用属性面，
// 缺一个入口就等于这个能力只对 C++ 可见。

auto Heading::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "level") return std::format("{}", level_);
  return Text::get_property(name);
}

auto Heading::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "level") {
    // 值必须是 1..6 的整数。越界**拒**而不是夹取：夹取会让 `level="9"`
    // 静默变成 6，调用方以为写对了（与 `set_level` 的夹取分工不同——
    // 那是 C++ 内部的宽容，属性面是外部契约）。
    const std::string text{value};
    char* end = nullptr;
    // 定宽 `int64` 而不是 `long`（Windows 上 `long` 是 32 位，跨平台口径不一致）。
    const std::int64_t parsed = std::strtoll(text.c_str(), &end, 10);
    if (end == text.c_str() || parsed < 1 || parsed > 6) return false;
    set_level(static_cast<std::uint32_t>(parsed));
    return true;
  }
  return Text::set_property(name, value);
}

auto Heading::property_names() const -> std::vector<std::string_view> {
  std::vector<std::string_view> names = Text::property_names();
  names.push_back("level");
  return names;
}

auto Heading::property_schema() const -> std::span<const PropertyDesc> {
  // 继承 Text 的全部描述（标题也是文本），再加 'level'。
  // **必须真拼 Text 的表**而不是抄一遍：抄一份就有两处真相，Text 加了描述这里会漏。
  static thread_local std::vector<PropertyDesc> merged;
  merged.assign(Text::property_schema().begin(), Text::property_schema().end());
  static constexpr PropertyDesc kLevel = {
      .name = "level",
      .type = PropertyType::Integer,
      .min_value = 1.0f,
      .max_value = 6.0f,
      .step = 1.0f,
      .summary = "标题层级（1~6，决定字号与字重）"};
  merged.push_back(kLevel);
  return merged;
}


// —— IconView ——

}  // namespace st::ui

ST_UI_COMPONENT_IMPL(::st::ui::Heading);
