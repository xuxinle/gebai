#include "st/ui/text/coordinate_mapper.hpp"

#include <algorithm>

#include "st/core/string.hpp"
#include "st/ui/text/layout_engine.hpp"
#include "st/ui/text/text_view.hpp"
#include "st/ui/text/text_port.hpp"   // `measure_width`（X 坐标的量尺，见 `column_to_x`）

namespace st::ui {

namespace {

/// 数一段 UTF-8 里的码点数。
auto codepoint_count(std::string_view text) noexcept -> std::size_t {
  std::size_t count = 0;
  std::size_t index = 0;
  while (index < text.size()) {
    index = utf8_next(text, index);
    ++count;
  }
  return count;
}

/// 把行内字节偏移换算成码点列。
///
/// `byte_offset` 落在码点中间时**向下退到该码点的起点**（向下取整）：
/// 光标不可能停在半个字里，所以「偏移 → 列」必须是向下取整的映射。
auto byte_to_codepoint_column(std::string_view line, std::size_t byte_offset) noexcept
    -> std::size_t {
  const std::size_t limit = std::min(byte_offset, line.size());
  std::size_t count = 0;
  std::size_t index = 0;
  while (index < limit) {
    const std::size_t next = utf8_next(line, index);
    if (next > limit) {
      break;  // limit 落在这个码点内部 → 不把它算进去（退到它的起点）
    }
    index = next;
    ++count;
  }
  return count;
}

/// 把码点列换算成行内字节偏移。
auto codepoint_column_to_byte(std::string_view line, std::size_t column) noexcept
    -> std::size_t {
  std::size_t index = 0;
  for (std::size_t i = 0; i < column && index < line.size(); ++i) {
    index = utf8_next(line, index);
  }
  return index;
}

}  // namespace

CoordinateMapper::CoordinateMapper(const TextView* text, const LayoutEngine* layout)
    : text_(text), layout_(layout) {}

CoordinateMapper::~CoordinateMapper() = default;
CoordinateMapper::CoordinateMapper(CoordinateMapper&&) noexcept = default;
auto CoordinateMapper::operator=(CoordinateMapper&&) noexcept -> CoordinateMapper& = default;

auto CoordinateMapper::offset_to_logical(std::size_t offset) const -> LogicalPosition {
  LogicalPosition pos;
  if (text_ == nullptr) {
    return pos;
  }
  const std::size_t clamped = std::min(offset, text_->size());
  const auto [line, byte_column] = text_->line_column(clamped);
  pos.line = line;
  // 字节列 → 码点列时**退到码点边界**（向下取整）：
  // UTF-8 里一个汉字占 3 字节但只算 1 列，偏移落在汉字中间时没有对应的码点列。
  // 退到边界是本方法的定义（光标不可能停在半个字里）；因此
  // `offset → logical → offset` 对码点内部偏移**不恒等**，这是坐标系的性质，
  // 不是缺陷。落点已在边界上的偏移（所有合法的光标位置）则严格恒等。
  pos.column = byte_to_codepoint_column(text_->line_text(line), byte_column);
  return pos;
}

auto CoordinateMapper::logical_to_offset(LogicalPosition pos) const -> std::size_t {
  if (text_ == nullptr) {
    return 0;
  }
  const auto line_text = text_->line_text(pos.line);
  const std::size_t byte_column = codepoint_column_to_byte(line_text, pos.column);
  return text_->line_begin(pos.line) + byte_column;
}

auto CoordinateMapper::logical_to_visual(LogicalPosition pos) const -> VisualPosition {
  VisualPosition result;
  if (text_ == nullptr || layout_ == nullptr) {
    return result;
  }
  // 逻辑列 → 行内字节
  const auto line_text = text_->line_text(pos.line);
  const std::size_t byte_column = codepoint_column_to_byte(line_text, pos.column);
  const std::size_t absolute = text_->line_begin(pos.line) + byte_column;

  // 在该逻辑行的断点里找 pos 落在哪一段
  const auto& points = layout_->wraps_of_line(pos.line);
  std::size_t wrap_index = 0;
  for (std::size_t i = 0; i < points.size(); ++i) {
    if (points[i].offset <= absolute) {
      wrap_index = i + 1;
    } else {
      break;
    }
  }

  result.line = layout_->row_index_of(pos.line, wrap_index);
  // 视觉列 = 从本段起点到 absolute 的码点数
  const std::size_t segment_begin =
      wrap_index == 0 ? text_->line_begin(pos.line) : points[wrap_index - 1].offset;
  const std::size_t within = absolute >= segment_begin ? absolute - segment_begin : 0;
  const std::string_view segment = std::string_view{text_->text()}.substr(
      segment_begin, within + 1 > text_->text().size() - segment_begin
                         ? text_->text().size() - segment_begin
                         : within);
  result.column = codepoint_count(segment);
  return result;
}

auto CoordinateMapper::visual_to_logical(VisualPosition pos) const -> LogicalPosition {
  LogicalPosition result;
  if (text_ == nullptr || layout_ == nullptr) {
    return result;
  }
  const auto row = layout_->row(pos.line);
  result.line = row.logical_line;

  // 该视觉行的段起点
  const auto& points = layout_->wraps_of_line(row.logical_line);
  const std::size_t segment_begin =
      row.wrap_index == 0 ? text_->line_begin(row.logical_line)
                          : (row.wrap_index - 1 < points.size()
                                 ? points[row.wrap_index - 1].offset
                                 : text_->line_begin(row.logical_line));

  const auto line_text = text_->line_text(row.logical_line);
  const std::size_t segment_offset = segment_begin - text_->line_begin(row.logical_line);
  const std::string_view segment = line_text.substr(
      std::min(segment_offset, line_text.size()),
      line_text.size() - std::min(segment_offset, line_text.size()));

  const std::size_t bytes = codepoint_column_to_byte(segment, pos.column);
  const std::size_t absolute = segment_begin + bytes;
  result.column = byte_to_codepoint_column(line_text, absolute - text_->line_begin(row.logical_line));
  return result;
}

auto CoordinateMapper::offset_to_point(std::size_t offset) const -> math::Point {
  math::Point point{};
  if (text_ == nullptr || layout_ == nullptr) {
    return point;
  }
  const auto visual = logical_to_visual(offset_to_logical(offset));
  point.x = column_to_x(visual.line, visual.column);
  point.y = visual_row_y(visual.line);
  return point;
}

auto CoordinateMapper::point_to_offset(math::Point point) const -> std::size_t {
  if (text_ == nullptr || layout_ == nullptr) {
    return 0;
  }
  const std::size_t visual_line = y_to_visual_row(point.y);
  const std::size_t column = x_to_column(visual_line, point.x);
  return logical_to_offset(visual_to_logical(VisualPosition{visual_line, column}));
}

auto CoordinateMapper::visual_row_y(std::size_t visual_line) const -> float {
  return layout_ == nullptr ? 0.0F : layout_->row_y(visual_line);
}

auto CoordinateMapper::logical_line_y(std::size_t logical_line) const -> float {
  if (layout_ == nullptr) {
    return 0.0F;
  }
  return layout_->row_y(layout_->row_index_of(logical_line));
}

auto CoordinateMapper::y_to_visual_row(float y) const -> std::size_t {
  return layout_ == nullptr ? 0 : layout_->row_at_y(y);
}

auto CoordinateMapper::x_to_column(std::size_t visual_line, float x) const -> std::size_t {
  if (layout_ == nullptr || layout_->char_width() <= 0.0F) {
    return 0;
  }
  const float char_width = layout_->char_width();
  if (x <= 0.0F) {
    return 0;
  }

  // 与 `column_to_x` **同一把量尺**（否则“看得到的位置”与“点得到的位置”不一致）：
  // 逐个字形累加 `measure_width`，找光标应该插在哪两个字形之间。
  //
  // 为何不直接 `x / char_width`：中文宽字符的实际画宽与“2 格”不等，
  // 除法反查会在含中文的行上系统性偏移（点击位置与落点对不上）。
  const TextPort* port = layout_->text_port();
  const auto span = visual_row_span(visual_line);
  if (text_ != nullptr && port != nullptr) {
    const std::string_view raw = text_->text();
    const std::size_t end = std::min(span.second, raw.size());
    if (span.first >= end) {
      return 0;
    }
    const std::string_view segment = raw.substr(span.first, end - span.first);
    std::size_t index = 0;
    std::size_t count = 0;
    while (index < segment.size()) {
      const std::size_t next = utf8_next(segment, index);
      const float w = port->measure_width(segment.substr(0, next), layout_->font_size(),
                                          text::FontRole::Monospace);
      if (x < w) {
        return count;   // 落在本字中心之前 → 停在本字左侧
      }
      ++count;   // 单位是**码点数**（与 `column_to_x` 同口径）
      index = next;
    }
    return count;
  }

  const auto column = static_cast<std::size_t>(x / char_width + 0.5F);
  // 夹取到该视觉行的实际列数（长行被折行后，一行的列数有限）
  if (text_ != nullptr) {
    const std::string_view segment = std::string_view{text_->text()}.substr(
        span.first, std::min(span.second, text_->text().size()) - span.first);
    const std::size_t max_column = codepoint_count(segment);
    return std::min(column, max_column);
  }
  return column;
}

auto CoordinateMapper::column_to_x(std::size_t visual_line, std::size_t column) const -> float {
  if (layout_ == nullptr) {
    return 0.0F;
  }
  const float char_width = layout_->char_width();

  // ## `column` 的单位是**码点数**（不是显示列）
  //
  // 这一点是坐标系的基础定义（见 `logical_to_visual` 的"视觉列 = 码点数"），
  // 中文一个字算 **1 列**、画出来却占约 2 格宽。
  //
  // X 必须用**与绘制同一把量尺** `measure_width(前 N 个码点)`：
  // 曾经写成「列数 × char_width」并按宽字符 +2 列算，于是光标按 2 格推进、
  // 文字只占 ~1.3 格，偏移随中文字数线性累积（用户报的"有中文的行光标位置偏移"）。
  //
  // 旧实现（`_legacy/code_editor.cpp.legacy:2591` 的 `x_for_index`）用的就是
  // `measure_width(前缀)`，并在注释里点名："这条路径是全部 x 坐标的量尺，
  // `paint_content` 的 pen 递推跟它同源，两者不能分家"。
  if (text_ == nullptr) {
    return static_cast<float>(column) * char_width;
  }
  const TextPort* port = layout_->text_port();
  const auto span = visual_row_span(visual_line);
  const std::string_view text = text_->text();
  const std::size_t end = std::min(span.second, text.size());
  if (span.first >= end) {
    return 0.0F;
  }
  const std::string_view segment = text.substr(span.first, end - span.first);

  // 走到第 `column` 个**码点**对应的字节位置
  std::size_t index = 0;
  std::size_t count = 0;
  while (count < column && index < segment.size()) {
    index = utf8_next(segment, index);
    ++count;
  }
  if (port == nullptr) {
    // 无文本层（纯数据测试）：退回网格估算，保证几何自洽
    return static_cast<float>(count) * char_width;
  }
  return port->measure_width(segment.substr(0, index), layout_->font_size(),
                             text::FontRole::Monospace);
}

auto CoordinateMapper::visual_row_span(std::size_t visual_line) const
    -> std::pair<std::size_t, std::size_t> {
  if (text_ == nullptr || layout_ == nullptr) {
    return {0, 0};
  }
  const auto row = layout_->row(visual_line);
  const std::size_t line_begin = text_->line_begin(row.logical_line);
  const std::size_t line_end = line_begin + text_->line_text(row.logical_line).size();

  const auto& points = layout_->wraps_of_line(row.logical_line);
  const std::size_t begin =
      row.wrap_index == 0
          ? line_begin
          : (row.wrap_index - 1 < points.size() ? points[row.wrap_index - 1].offset : line_begin);
  const std::size_t end = row.wrap_index < points.size() ? points[row.wrap_index].offset : line_end;
  return {std::min(begin, line_end), std::min(end, line_end)};
}

}  // namespace st::ui
