#include "st/ui/text/gutter.hpp"

#include <algorithm>
#include <string>
#include <utility>

#include "st/ui/text/line_layout.hpp"
#include "st/ui/text/layout_engine.hpp"
#include "st/ui/text/line_store.hpp"
#include "st/ui/text/text_view.hpp"
#include "st/ui/text/text_port.hpp"

namespace st::ui {

namespace {

/// 行号列的内边距（左右各一半，视觉上与文本隔开）。
///
/// 取 10 而不是 6（实测截图：行号栏过窄，代码几乎贴着行号）。
constexpr float kNumberPaddingX = 10.0F;
/// 行号字号相对正文字号的缩放。
constexpr float kNumberFontScale = 0.92F;
/// git 改动条宽度。
constexpr float kChangeBarWidth = 3.0F;
/// 行内动作列（接受箭头/诊断点）的宽度。
constexpr float kActionColumnWidth = 16.0F;

/// 算行号列宽度：最大行号位数 × 数字宽 + 内边距。
auto line_number_width(std::size_t max_line, float char_width) -> float {
  std::size_t digits = 1;
  while (max_line >= 10) {
    max_line /= 10;
    ++digits;
  }
  return static_cast<float>(digits) * char_width + kNumberPaddingX * 2.0F;
}

}  // namespace

Gutter::Gutter() = default;
Gutter::~Gutter() = default;
Gutter::Gutter(Gutter&&) noexcept = default;
auto Gutter::operator=(Gutter&&) noexcept -> Gutter& = default;

void Gutter::add(GutterArea area) {
  // 同 id 覆盖（避免反复 install 时越堆越多）
  if (!area.id.empty()) {
    auto& areas = areas_;
    const auto it = std::find_if(areas.begin(), areas.end(),
                                 [&area](const GutterArea& item) { return item.id == area.id; });
    if (it != areas.end()) {
      *it = std::move(area);
      return;
    }
  }
  areas_.push_back(std::move(area));
}

auto Gutter::remove(std::string_view id) -> bool {
  const auto it = std::find_if(areas_.begin(), areas_.end(),
                               [id](const GutterArea& item) { return item.id == id; });
  if (it == areas_.end()) {
    return false;
  }
  areas_.erase(it);
  return true;
}

void Gutter::clear() { areas_.clear(); }

auto Gutter::find(std::string_view id) -> GutterArea* {
  for (auto& area : areas_) {
    if (area.id == id) {
      return &area;
    }
  }
  return nullptr;
}

auto Gutter::area_width(std::string_view id) const -> float {
  for (const auto& area : areas_) {
    if (area.id != id) {
      continue;
    }
    if (area.show_if && !area.show_if()) {
      return 0.0F;
    }
    return area.width ? std::max(0.0F, area.width()) : 0.0F;
  }
  return 0.0F;
}

void Gutter::install_spacer(std::string_view id, std::function<float()> width_fn) {
  GutterArea area;
  area.id = std::string{id};
  area.width = std::move(width_fn);
  // 不设 `paint` / `hit_test`：本列只贡献宽度，绘制与命中都交给宿主的真实控件。
  //
  // ## 追加到末尾 ⇒ 列序是「行号 → 动作」
  //
  // 这正是两侧都要的形态（IDEA 的 `» 93` / `93 «`）：
  //   · 正向槽（行号靠左，右栏用）：从左往右排 ⇒ 行号在左、动作在它**右边** ✔
  //   · 反向槽（行号靠右，左栏用）：列序倒过来读 ⇒ 行号在**最右**（贴中缝）、
  //     动作在它**左边** ✔
  //
  // ⚠ 别插到 `begin()`：那会让动作列成为"最靠中缝"的那一格，行号被挤到外侧
  // ——实测左栏箭头贴着中缝、行号跑到箭头左边，与 IDEA 恰好相反。
  areas_.push_back(std::move(area));
}

auto Gutter::total_width() const -> float {
  float total = 0.0F;
  for (const auto& area : areas_) {
    if (area.show_if && !area.show_if()) {
      continue;
    }
    if (area.width) {
      total += std::max(0.0F, area.width());
    }
  }
  return total;
}

auto Gutter::area_x(std::string_view id) const -> float {
  // 反向时坐标要相对**右缘**算：本列右边界 = 总宽 − 前面（列序更靠前）各列宽度。
  // 于是"最靠前的列"落在最右边，整条槽的内容因此紧贴右缘。
  const float total = total_width();
  float consumed = 0.0F;
  for (const auto& area : areas_) {
    const bool visible = !(area.show_if && !area.show_if());
    const float width = visible && area.width ? std::max(0.0F, area.width()) : 0.0F;
    if (area.id == id) {
      return reverse_ ? (total - consumed - width) : consumed;
    }
    consumed += width;
  }
  return total;
}

auto Gutter::area_at(float x) const -> const GutterArea* {
  // 直接按 `area_x` 的口径逐列比对——**不要**在这里再写一套递增逻辑：
  // 两套递增规则在反向模式下极容易错开，症状是"画在这儿、点在那儿"。
  for (const auto& area : areas_) {
    if (area.show_if && !area.show_if()) {
      continue;
    }
    const float width = area.width ? std::max(0.0F, area.width()) : 0.0F;
    if (width <= 0.0F) {
      continue;
    }
    const float start = area_x(area.id);
    if (x >= start && x < start + width) {
      return &area;
    }
  }
  return nullptr;
}

void Gutter::paint(const RenderContext& context, raster::Surface& canvas, const math::Rect& rect,
                   std::size_t first_visual_row, std::size_t last_visual_row) const {
  for (const auto& area : areas_) {
    if (area.show_if && !area.show_if()) {
      continue;
    }
    const float width = area.width ? std::max(0.0F, area.width()) : 0.0F;
    if (width <= 0.0F) {
      continue;
    }
    if (area.paint) {
      // 用 `area_x` 统一口径（反向模式下它会从右缘回算）。
      const math::Rect area_rect{rect.x + area_x(area.id), rect.y, width, rect.height};
      area.paint(context, canvas, area_rect, first_visual_row, last_visual_row);
    }
  }
}

auto Gutter::hit_test(float x, std::size_t visual_row) const -> bool {
  const auto* area = area_at(x);
  if (area == nullptr || !area->hit_test) {
    return false;
  }
  const float local_x = x - area_x(area->id);
  return area->hit_test(local_x, visual_row);
}

auto Gutter::cursor_hint(float x, std::size_t visual_row) const -> std::string {
  const auto* area = area_at(x);
  if (area == nullptr || !area->cursor_hint) {
    return {};
  }
  return area->cursor_hint(visual_row);
}

void Gutter::install_line_numbers(const TextView* text, const LineStore* store,
                                  const LayoutEngine* layout,
                                  std::function<bool()> visible) {
  GutterArea area;
  area.id = "line_numbers";
  // 显示开关：由宿主决定（`set_show_line_numbers`）。省略 = 始终显示。
  area.show_if = std::move(visible);

  area.width = [text, store, layout]() -> float {
    if (text == nullptr || layout == nullptr) {
      return 0.0F;
    }
    // 宽度按**最大行号**算（不是可见区最大）——否则滚动到第 100 行时
    // 左侧列会突然变宽，整个文本区跳动（重写前的一个实测缺陷）。
    //
    // ⚠ 必须取**转换后**的最大显示号，不是 `line_count()`：
    // 装了行号转换器时（差异视图）显示号可能比行数大（合并视图的行号）
    // 也可能小（只看改动区），按行数算会宽度不符 → 数字被裁或右侧留空。
    // 这正是 IDEA `DiffLineNumberConverter.getMaxLineNumber()` 遍历转换结果的原因。
    std::size_t max_shown = 0;
    const std::size_t count = text->line_count();
    // `LineStore` 行号 1 基，所以从 1 循环到 count。
    for (std::size_t line = 1; line <= count; ++line) {
      const std::size_t shown = store != nullptr ? store->display_number(line) : line;
      if (shown != kNoLineNumber && shown > max_shown) {
        max_shown = shown;
      }
    }
    return line_number_width(max_shown > 0 ? max_shown : count, layout->char_width());
  };

  area.paint = [text, store, layout, local = std::weak_ptr<int>{}](
                   const RenderContext& context, raster::Surface& canvas,
                   const math::Rect& rect, std::size_t first_row, std::size_t last_row) {
    (void)local;
    if (text == nullptr || layout == nullptr) {
      return;
    }
    const TextPort& port =
        context.text != nullptr ? *context.text : NullTextPort::instance();
    const float font_size = layout->font_size();
    const float number_size = font_size * kNumberFontScale;
    const float line_height = layout->line_height();

    // **行几何提到循环外**：同字号/同行高下它是常量，而 `layout_line` 内部要 shape
    // 参考样本（三次字体测量）——放循环里就是每行都白付一次（实测卡顿来源）。
    const auto geometry =
        layout_line(port, kInkReferenceSample, number_size, line_height,
                    text::FontRole::Monospace);
    const float digit_width =
        port.measure_width("0", number_size, text::FontRole::Monospace);

    for (std::size_t row = first_row; row <= last_row && row < layout->visual_row_count();
         ++row) {
      const auto visual = layout->row(row);
      // 只在每条逻辑行的**首段**画行号（软换行产生的续行不重复编号）
      if (visual.wrap_index != 0) {
        continue;
      }

      const std::size_t line_1based = visual.logical_line + 1;
      std::size_t display = line_1based;
      if (store != nullptr) {
        display = store->display_number(line_1based);
        if (display == kNoLineNumber) {
          continue;
        }
      }

      const std::string label = std::to_string(display);

      // 右对齐（行号靠右）。宽度用**等宽估算**（每个数字一列）——
      // 比逐段 `measure_width` 便宜，且等宽字体下两者一致。
      const float text_width = digit_width * static_cast<float>(label.size());
      const float text_x = rect.x + rect.width - kNumberPaddingX - text_width;
      const float row_y = rect.y + visual.y;

      // 与正文同口径（`PixelSnap::On`，见 `code_editor.cpp` 的说明）。
      // 两侧必须一致，否则“行号比正文实/虚”会显得不是同一套字。
      port.draw(canvas, label, math::Point{text_x, row_y + geometry.origin_y}, number_size,
                context.theme.colors().text_muted, text::FontRole::Monospace, 0.0F, false,
                TextDrawOptions{.pixel_snap = TextDrawOptions::PixelSnap::On});
    }
  };

  area.cursor_hint = [](std::size_t) -> std::string { return {}; };

  add(std::move(area));
}

void Gutter::install_change_bars(const LineStore* store, const LayoutEngine* layout) {
  GutterArea area;
  area.id = "change_bars";

  area.width = []() -> float { return kChangeBarWidth; };
  area.show_if = [store]() -> bool {
    if (store == nullptr) {
      return false;
    }
    // 没有任何带色条的行 → 整列不占位置
    for (const auto line : store->lines()) {
      const auto* mark = store->mark_at(line);
      if (mark != nullptr && mark->gutter_bar_color != 0) {
        return true;
      }
    }
    return false;
  };

  area.paint = [store, layout](const RenderContext& context, raster::Surface& canvas,
                               const math::Rect& rect, std::size_t first_row,
                               std::size_t last_row) {
    (void)context;
    if (store == nullptr || layout == nullptr) {
      return;
    }
    for (std::size_t row = first_row; row <= last_row && row < layout->visual_row_count();
         ++row) {
      const auto visual = layout->row(row);
      if (visual.wrap_index != 0) {
        continue;
      }
      const auto* mark = store->mark_at(visual.logical_line + 1);
      if (mark == nullptr || mark->gutter_bar_color == 0) {
        continue;
      }
      const math::Rect bar{rect.x, rect.y + visual.y, rect.width, visual.height};
      const auto color = mark->gutter_bar_color;
      const auto argb = math::Color::rgba(static_cast<std::uint8_t>((color >> 24) & 0xFFU),
                                          static_cast<std::uint8_t>((color >> 16) & 0xFFU),
                                          static_cast<std::uint8_t>((color >> 8) & 0xFFU),
                                          static_cast<std::uint8_t>(color & 0xFFU));
      canvas.fill_rect(bar, raster::Paint::solid(argb), 0.0F);
    }
  };

  add(std::move(area));
}

void Gutter::install_line_action(const LineStore* store, const LayoutEngine* layout,
                                 std::function<std::string(std::size_t)> glyph,
                                 std::function<bool(std::size_t)> activated) {
  GutterArea area;
  area.id = "line_action";

  area.width = [glyph, store, layout]() -> float {
    (void)store;
    (void)layout;
    // 只有存在动作时才占位（没有箭头时不应白占一条竖区）
    if (!glyph) {
      return 0.0F;
    }
    return kActionColumnWidth;
  };

  area.paint = [glyph, store, layout](const RenderContext& context, raster::Surface& canvas,
                                      const math::Rect& rect, std::size_t first_row,
                                      std::size_t last_row) {
    if (!glyph || store == nullptr || layout == nullptr) {
      return;
    }
    const TextPort& port = context.text != nullptr ? *context.text : NullTextPort::instance();
    const float line_height = layout->line_height();
    for (std::size_t row = first_row; row <= last_row && row < layout->visual_row_count();
         ++row) {
      const auto visual = layout->row(row);
      if (visual.wrap_index != 0) {
        continue;
      }
      const auto symbol = glyph(visual.logical_line + 1);
      if (symbol.empty()) {
        continue;
      }
      const math::Rect row_box{rect.x, rect.y + visual.y, rect.width, line_height};
      const float symbol_width = port.measure_width(symbol, line_height * 0.6F);
      port.draw(canvas, symbol,
                math::Point{row_box.x + (row_box.width - symbol_width) * 0.5F,
                            row_box.y + (line_height - line_height * 0.6F) * 0.5F},
                line_height * 0.6F, context.theme.colors().text_muted,
                text::FontRole::Monospace, 0.0F, false,
                TextDrawOptions{.pixel_snap = TextDrawOptions::PixelSnap::On});
    }
  };

  area.hit_test = [activated, layout](float local_x, std::size_t visual_row) -> bool {
    (void)local_x;
    if (!activated || layout == nullptr) {
      return false;
    }
    const auto row = layout->row(visual_row);
    return activated(row.logical_line + 1);
  };
  area.cursor_hint = [glyph, layout](std::size_t visual_row) -> std::string {
    if (!glyph || layout == nullptr) {
      return {};
    }
    return glyph(layout->row(visual_row).logical_line + 1).empty() ? std::string{}
                                                                  : std::string{"pointer"};
  };

  add(std::move(area));
}

void Gutter::install_diagnostics(const LineStore* store, const LayoutEngine* layout) {
  GutterArea area;
  area.id = "diagnostics";

  area.show_if = [store]() -> bool {
    if (store == nullptr) {
      return false;
    }
    for (const auto line : store->lines()) {
      const auto* mark = store->mark_at(line);
      if (mark != nullptr && !mark->diagnostics.empty()) {
        return true;
      }
    }
    return false;
  };
  area.width = []() -> float { return kActionColumnWidth * 0.75F; };

  area.paint = [store, layout](const RenderContext& context, raster::Surface& canvas,
                               const math::Rect& rect, std::size_t first_row,
                               std::size_t last_row) {
    if (store == nullptr || layout == nullptr) {
      return;
    }
    for (std::size_t row = first_row; row <= last_row && row < layout->visual_row_count();
         ++row) {
      const auto visual = layout->row(row);
      if (visual.wrap_index != 0) {
        continue;
      }
      const auto* mark = store->mark_at(visual.logical_line + 1);
      if (mark == nullptr || mark->diagnostics.empty()) {
        continue;
      }
      // 取最严重的那条
      std::uint8_t severity = 3;
      for (const auto& diagnostic : mark->diagnostics) {
        severity = std::min(severity, diagnostic.severity);
      }
      const auto& syntax = context.theme.syntax();
      const math::Color color = severity == 1   ? syntax.deleted
                                : severity == 2 ? syntax.number
                                                : syntax.comment;
      const float radius = 3.0F;
      const float center_x = rect.x + rect.width * 0.5F;
      const float center_y = rect.y + visual.y + visual.height * 0.5F;
      canvas.fill_rect(
          math::Rect{center_x - radius, center_y - radius, radius * 2.0F, radius * 2.0F},
          raster::Paint::solid(color), radius);
    }
  };

  add(std::move(area));
}


}  // namespace st::ui

