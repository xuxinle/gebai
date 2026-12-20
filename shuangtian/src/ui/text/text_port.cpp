/// `NullTextPort` 的实现（从 `src/ui/core/element.cpp` 迁出，2026-12-20）。
///
/// 为什么归这里：它实现的是 `st/ui/text/text_port.hpp` 的接口（无字体环境的兜底端口），
/// 此前住在 `ui/core/element.cpp` 里——「头在 ui/text、实现在 ui/core」的跨包错位，
/// 按目录组织审查的 C 项归位。

#include "st/ui/text/text_port.hpp"

namespace st::ui {

// —— NullTextPort ——

auto NullTextPort::instance() -> const NullTextPort& {
  static const NullTextPort port;
  return port;
}

auto NullTextPort::measure(std::string_view utf8, float size) const -> math::Size {
  (void)utf8;
  return math::Size{0.0f, size * 1.45f};
}

auto NullTextPort::measure_width(std::string_view utf8, float size, text::FontRole role) const -> float {
  (void)role;  // 无字体环境：角色无意义
  (void)utf8;
  (void)size;
  return 0.0f;
}

auto NullTextPort::line_height(float size) const -> float { return size * 1.45f; }

/// 无字体环境下的基线位：按常见的 ascent/descent 比例给（约 0.8 / 0.2）。
/// 布局单测用不上精确值，但**垂直居中**的公式需要它，否则除数会是 0。
auto NullTextPort::ascent(float size) const -> float { return size * 1.16f; }

auto NullTextPort::descent(float size) const -> float { return size * 0.29f; }

void NullTextPort::draw(raster::Surface& canvas, std::string_view utf8, math::Point origin, float size,
                        math::Color color, text::FontRole role, float embolden, bool bold,
                        TextDrawOptions options) const {
  (void)role;  // 无字体环境：角色与字重都无意义
  (void)embolden;
  (void)bold;
  (void)options;
  (void)canvas;
  (void)utf8;
  (void)origin;
  (void)size;
  (void)color;
}

auto NullTextPort::ellipsize(std::string_view utf8, float size, float max_width) const
    -> std::string {
  (void)size;
  (void)max_width;
  return std::string(utf8);
}

// 无字体环境没有字宽概念，中段省略与尾部省略行为一致（量宽恒 0，也就无从省略）。
auto NullTextPort::ellipsize_middle(std::string_view utf8, float size,
                                   float max_width) const -> std::string {
  return ellipsize(utf8, size, max_width);
}

auto NullTextPort::wrap(std::string_view utf8, float size, float max_width) const
    -> std::vector<std::string_view> {
  (void)size;
  (void)max_width;
  return {utf8};
}

auto NullTextPort::wrap_limited(std::string_view utf8, float size, float max_width,
                                std::size_t max_lines) const -> std::vector<std::string> {
  (void)size;
  (void)max_width;
  (void)max_lines;
  return {std::string(utf8)};
}

}  // namespace st::ui
