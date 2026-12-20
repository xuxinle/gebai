#include "st/app/text_port_adapter.hpp"

#include <algorithm>
#include <cmath>
#include <optional>

namespace st::app {

auto RendererTextPort::measure(std::string_view utf8, float size) const -> math::Size {
  return renderer_.measure(utf8, size);
}

auto RendererTextPort::measure_width(std::string_view utf8, float size,
                                     text::FontRole role) const -> float {
  return renderer_.measure_width(utf8, size, role);
}

auto RendererTextPort::line_height(float size) const -> float {
  return renderer_.line_height(size);
}

auto RendererTextPort::ascent(float size) const -> float { return renderer_.ascent(size); }

auto RendererTextPort::descent(float size) const -> float {
  // 由行高与基线位反推（渲染器不单独暴露 descent）：行盒 = ascent + descent。
  const float height = renderer_.line_height(size);
  const float top = renderer_.ascent(size);
  return height > top ? height - top : 0.0f;
}

auto RendererTextPort::shaped_ascent(std::string_view utf8, float size, text::FontRole role) const
    -> float {
  return renderer_.shaped_ascent(utf8, size, role);
}

auto RendererTextPort::ink_metrics(std::string_view utf8, float size, text::FontRole role) const
    -> std::optional<InkMetrics> {
  // `text` 与 `ui` 两层各自声明了同名结构（`ui` 层刻意不依赖 `text` 层的类型，
  // 见 `text_port.hpp` 的依赖倒置说明）——这里显式转换，不靠隐式。
  const auto ink = renderer_.ink_metrics(utf8, size, role);
  if (!ink) return std::nullopt;
  return InkMetrics{ink->above, ink->below};
}

void RendererTextPort::draw(raster::Surface& canvas, std::string_view utf8, math::Point origin,
                            float size, math::Color color, text::FontRole role,
                            float embolden, bool bold, ui::TextDrawOptions options) const {
  // 字重已由 `Element::paint_text` 换算成**物理像素半径**，采样格步数由渲染器
  // 按自己的模式换算（端口无从得知采样格）——此处只负责转发。
  //
  // 像素吸附是**逐调用**决定的：`Inherit` 交给渲染器的全局策略，
  // `On`/`Off` 覆盖它。覆盖用 `Snapshot` 在本次调用结束后自动还原，
  // 因此它不会泄漏到同一帧里的其它文本（那不是"改状态"，是"本次绘制的一种参数"）。
  (void)renderer_.draw(canvas, utf8, origin, size, color, role, embolden, bold,
                       (options.pixel_snap == ui::TextDrawOptions::PixelSnap::On
                            ? text::TextRenderer::PixelSnap::On
                            : text::TextRenderer::PixelSnap::Off));
}

auto RendererTextPort::ellipsize(std::string_view utf8, float size, float max_width) const
    -> std::string {
  return renderer_.ellipsize(utf8, size, max_width);
}

auto RendererTextPort::ellipsize_middle(std::string_view utf8, float size,
                                       float max_width) const -> std::string {
  return renderer_.ellipsize_middle(utf8, size, max_width);
}

auto RendererTextPort::wrap(std::string_view utf8, float size, float max_width) const
    -> std::vector<std::string_view> {
  return renderer_.wrap(utf8, size, max_width);
}

auto RendererTextPort::wrap_limited(std::string_view utf8, float size, float max_width,
                                    std::size_t max_lines) const -> std::vector<std::string> {
  std::vector<std::string> lines;
  for (const auto& line : renderer_.wrap(utf8, size, max_width)) lines.emplace_back(line);
  if (lines.size() <= max_lines) return lines;
  lines.resize(max_lines);
  lines.back() = renderer_.ellipsize(lines.back(), size, max_width);
  return lines;
}

}  // namespace st::app
