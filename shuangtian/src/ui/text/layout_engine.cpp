#include "st/ui/text/layout_engine.hpp"

#include <algorithm>
#include <memory>
#include <string>

#include "st/core/string.hpp"
#include "st/ui/text/line_layout.hpp"
#include "st/ui/text/text_port.hpp"

namespace st::ui {

namespace {

/// 折行时可用于文本的宽度（左右各留一点，避免贴边）。
constexpr float kTextInsetX = 2.0f;

/// 可换行的位置判定（`WrapMode::Word` 用）。
///
/// 规则（与主流编辑器一致，且对中文友好）：
/// * 空格/制表符**之后**可以换（词间断点）；
/// * 两个 CJK 字符**之间**可以换（中文没有空格，必须允许逐字断）；
/// * CJK 与拉丁之间可以换。
///
/// 为什么必须有 CJK 规则：中文整段没有空格，只按空格断会让一整段中文"无法折行"，
/// 于是横向撑出视口——这是软换行实现最常见的第一版缺陷。
auto is_break_after(std::string_view text, std::size_t index) noexcept -> bool {
  if (index >= text.size()) {
    return false;
  }
  const auto current = static_cast<unsigned char>(text[index]);
  // 空格/制表符之后可断
  if (current == ' ' || current == '\t') {
    return true;
  }
  // CJK 判定：3 字节 UTF-8（U+0800 以上）且属于常见 CJK/全角区间
  const auto next_index = index + 1;
  if (next_index >= text.size()) {
    return false;
  }
  const auto next = static_cast<unsigned char>(text[next_index]);
  const bool current_wide = (current & 0xE0U) == 0xE0U;  // 3 字节起始
  const bool next_wide = (next & 0xE0U) == 0xE0U;
  // 宽字符（CJK）之间或其边界可断
  return current_wide || next_wide;
}

}  // namespace

struct LayoutEngine::Impl {};

LayoutEngine::LayoutEngine() : impl_(std::make_unique<Impl>()) {
  recompute_metrics();
  rebuild_prefixes();
}

LayoutEngine::~LayoutEngine() = default;
LayoutEngine::LayoutEngine(LayoutEngine&&) noexcept = default;
auto LayoutEngine::operator=(LayoutEngine&&) noexcept -> LayoutEngine& = default;

void LayoutEngine::set_wrap_mode(WrapMode mode) { wrap_mode_ = mode; }

void LayoutEngine::set_viewport_width(float width) { viewport_width_ = width; }

void LayoutEngine::set_font_size(float size) {
  font_size_ = size;
  recompute_metrics();
}

void LayoutEngine::set_char_width_override(float width) { char_width_override_ = width; }

void LayoutEngine::set_text_port(const TextPort* port) {
  port_ = port;
  recompute_metrics();
}

void LayoutEngine::set_line_spacing(float spacing) {
  line_spacing_ = spacing > 0.0F ? spacing : 1.0F;
  recompute_metrics();
}

void LayoutEngine::set_folded_lines(const std::vector<char>* folded) { folded_ = folded; }

void LayoutEngine::recompute_metrics() {
  if (port_ != nullptr) {
    if (char_width_override_ > 0.0F) {
      char_width_ = char_width_override_;
    } else {
      // 代码编辑器永远是**等宽**字体（Fira Code）——必须显式传 `Monospace`。
      //
      // 为何（실测两个问题同源）：不传 role 时端口默认用 `Proportional`，于是
      //   · 量到的是比例字体的宽度（数值偏小）→ 字符间距偏窄、整体字不对；
      //   · 行号列宽度按"比例字体的数字宽"算 → 行号栏太窄、代码贴到行号上。
      //
      // 又：量一个 `'0'` 而不是"参考样本除以长度"——`kInkReferenceSample` 是
      // `"Ag(\|)"`，其中 `(`/`|` 与字母同宽（等宽字体下），但除以长度再均摊
      // 在每个端口实现上不一定精确；直接量单字符才是定义。
      char_width_ = port_->measure_width("0", font_size_, text::FontRole::Monospace);
      if (char_width_ <= 0.0F) {
        // 端口不支持时回退经验比例（等宽字体典型 0.6em）
        char_width_ = font_size_ * 0.6F;
      }
    }
    line_height_ = port_->line_height(font_size_) * line_spacing_;
  } else {
    // 无端口（纯数据测试）：用经验比例，保证几何自洽（不要求视觉真实）。
    char_width_ = char_width_override_ > 0.0F ? char_width_override_ : font_size_ * 0.6F;
    line_height_ = font_size_ * 1.3F * line_spacing_;
  }
  if (line_height_ <= 0.0F) {
    line_height_ = 1.0F;
  }
  if (char_width_ <= 0.0F) {
    char_width_ = 1.0F;
  }
}

void LayoutEngine::rebuild(const TextView& text) {
  const std::size_t line_count = text.line_count();
  wraps_.assign(line_count, {});
  for (std::size_t line = 0; line < line_count; ++line) {
    wrap_line(text, line);
  }
  rebuild_prefixes();
}

void LayoutEngine::on_change(const TextView& text, const TextView::Change& change) {
  const std::size_t line_count = text.line_count();

  // 行数变了 → 断点表要跟着改尺寸（插入/删除的行）。
  if (wraps_.size() != line_count) {
    std::vector<std::vector<SoftWrapPoint>> next(line_count);
    const std::size_t old_size = wraps_.size();
    // 变更点之前的行原样保留
    const std::size_t keep = std::min(change.old_line, std::min(old_size, line_count));
    for (std::size_t i = 0; i < keep; ++i) {
      next[i] = std::move(wraps_[i]);
    }
    // 变更点所在行及其后：全部重算（正确性优先；软换行的断点受内容影响，
    // 逐行判断"是否真的变了"需要比较文本，代价与重算相当）
    wraps_ = std::move(next);
    const std::size_t from = std::min(change.old_line, line_count);
    for (std::size_t line = from; line < line_count; ++line) {
      wrap_line(text, line);
    }
  } else {
    // 行数不变：只重算变更所在行（行内编辑只影响那一行）
    const std::size_t line = std::min(change.old_line, line_count == 0 ? 0 : line_count - 1);
    if (line_count > 0) {
      wrap_line(text, line);
    }
  }

  rebuild_prefixes();
}

void LayoutEngine::wrap_line(const TextView& text, std::size_t line) {
  auto& points = wraps_[line];
  points.clear();

  if (wrap_mode_ == WrapMode::None || viewport_width_ <= 0.0F || char_width_ <= 0.0F) {
    return;  // 不折行：视觉行 = 逻辑行
  }

  const auto content = text.line_text(line);
  if (content.empty()) {
    return;
  }

  const float available = viewport_width_ - kTextInsetX * 2.0F;
  if (available <= char_width_) {
    return;  // 视口太窄，折了也没意义
  }
  const std::size_t columns =
      std::max<std::size_t>(1, static_cast<std::size_t>(available / char_width_));

  // 逐码点推进，按列数断行。
  const std::size_t line_begin = text.line_begin(line);
  std::size_t index = 0;
  std::size_t columns_used = 0;
  std::size_t last_break = 0;          // 最近一个可断点（相对 content）
  std::size_t last_break_columns = 0;  // 到该点用掉的列数

  while (index < content.size()) {
    const std::size_t next = utf8_next(content, index);
    const std::size_t bytes = next - index;

    // 列宽：宽字符（3+ 字节 UTF-8，大致对应 CJK）算 2 列，其余 1 列。
    // 精确做法是问 TextPort 量这一段的宽度——但逐码点取址会退化成 O(n²)；
    // 而代码编辑器的等宽语义下"宽字符占 2 列"已足够准（与终端同一口径）。
    const auto columns_for_char = bytes >= 3 ? 2.0F : 1.0F;

    if (columns_used + static_cast<std::size_t>(columns_for_char) > columns) {
      // 需要断行：优先断在最近的可断点（Word 模式），否则就地断
      std::size_t break_at = index;
      if (wrap_mode_ == WrapMode::Word && last_break > 0 && last_break < index) {
        break_at = last_break;
        points.push_back(SoftWrapPoint{line_begin + break_at, 0.0F});
        // 从断点继续（跳过断点处的空格）
        index = break_at;
        while (index < content.size() && content[index] == ' ') {
          index = utf8_next(content, index);
        }
        columns_used = 0;
        last_break = index;
        last_break_columns = 0;
        continue;
      }
      // 找不到可断点（长串无空格）→ 硬断
      if (break_at == 0) {
        break_at = next;  // 至少推进一个码点，避免死循环
      }
      points.push_back(SoftWrapPoint{line_begin + break_at, 0.0F});
      index = break_at;
      columns_used = 0;
      last_break = index;
      last_break_columns = 0;
      continue;
    }

    columns_used += static_cast<std::size_t>(columns_for_char);
    if (is_break_after(content, index)) {
      last_break = next;
      last_break_columns = columns_used;
    }
    index = next;
  }

  (void)last_break_columns;
}

void LayoutEngine::rebuild_prefixes() {
  const std::size_t line_count = wraps_.size() == 0 ? 1 : wraps_.size();
  row_prefix_.assign(line_count + 1, 0);  y_prefix_.assign(line_count + 1, 0.0F);

  std::size_t rows = 0;
  float y = 0.0F;
  for (std::size_t line = 0; line < line_count; ++line) {
    row_prefix_[line] = rows;
    y_prefix_[line] = y;

    const bool folded = folded_ != nullptr && line < folded_->size() && (*folded_)[line] != 0;
    if (folded) {
      continue;  // 折叠掉的行不产生视觉行
    }
    const std::size_t line_rows = 1 + (line < wraps_.size() ? wraps_[line].size() : 0);
    rows += line_rows;
    y += static_cast<float>(line_rows) * line_height_;
  }
  row_prefix_[line_count] = rows;
  y_prefix_[line_count] = y;

  row_count_ = rows == 0 ? 1 : rows;
  content_height_ = y;
}

auto LayoutEngine::row(std::size_t index) const -> VisualRow {
  VisualRow result;
  if (index >= row_count_) {
    return result;
  }

  // 二分找该视觉行所属的逻辑行（row_prefix_ 单调递增）
  std::size_t lo = 0;
  std::size_t hi = row_prefix_.empty() ? 0 : row_prefix_.size() - 1;
  while (lo + 1 < hi) {
    const std::size_t mid = (lo + hi) / 2;
    if (row_prefix_[mid] <= index) {
      lo = mid;
    } else {
      hi = mid;
    }
  }
  result.logical_line = lo;
  result.wrap_index = index - row_prefix_[lo];
  result.y = y_prefix_[lo] + static_cast<float>(result.wrap_index) * line_height_;
  result.height = line_height_;
  return result;
}

auto LayoutEngine::row_count_of_line(std::size_t logical_line) const -> std::size_t {
  if (logical_line >= wraps_.size()) {
    return 1;
  }
  return 1 + wraps_[logical_line].size();
}

auto LayoutEngine::row_index_of(std::size_t logical_line, std::size_t wrap_index) const
    -> std::size_t {
  if (logical_line >= row_prefix_.size()) {
    return row_count_ - 1;
  }
  return row_prefix_[logical_line] + wrap_index;
}

auto LayoutEngine::wraps_of_line(std::size_t logical_line) const -> const std::vector<SoftWrapPoint>& {
  static const std::vector<SoftWrapPoint> kEmpty{};
  if (logical_line >= wraps_.size()) {
    return kEmpty;
  }
  return wraps_[logical_line];
}

auto LayoutEngine::row_index_of_offset(std::size_t offset) const -> std::size_t {
  // 偏移所在的逻辑行由调用方给文本；这里只能用断点反推。
  // 简化实现：线性扫断点找最后一个 offset <= 目标的断点所在行。
  // 对无折行的常见情形（wraps_ 全空）是 O(行数) 的常数极小循环。
  for (std::size_t line = 0; line < wraps_.size(); ++line) {
    const auto& points = wraps_[line];
    if (points.empty()) {
      continue;
    }
    for (std::size_t i = 0; i < points.size(); ++i) {
      if (points[i].offset > offset) {
        return row_prefix_[line] + i;
      }
    }
  }
  return 0;
}

auto LayoutEngine::row_y(std::size_t index) const -> float {
  return row(index).y;
}

auto LayoutEngine::row_at_y(float y) const -> std::size_t {
  if (y <= 0.0F || row_count_ == 0) {
    return 0;
  }
  // 行高等距时可直接除（最常见路径）
  const auto guess = static_cast<std::size_t>(y / line_height_);
  if (guess < row_count_) {
    // 校验一下（折叠会让等距假设失效）
    if (row(guess).y <= y && (guess + 1 >= row_count_ || row(guess + 1).y > y)) {
      return guess;
    }
  }
  // 退化：二分
  std::size_t lo = 0;
  std::size_t hi = row_count_ - 1;
  while (lo < hi) {
    const std::size_t mid = (lo + hi + 1) / 2;
    if (row(mid).y <= y) {
      lo = mid;
    } else {
      hi = mid - 1;
    }
  }
  return lo;
}

auto LayoutEngine::content_height() const -> float { return content_height_; }

auto LayoutEngine::verify() const -> std::string {
  // 1) 前缀和单调
  for (std::size_t i = 1; i < row_prefix_.size(); ++i) {
    if (row_prefix_[i] < row_prefix_[i - 1]) {
      return "row_prefix not monotonic at " + std::to_string(i);
    }
  }
  for (std::size_t i = 1; i < y_prefix_.size(); ++i) {
    if (y_prefix_[i] < y_prefix_[i - 1]) {
      return "y_prefix not monotonic at " + std::to_string(i);
    }
  }

  // 2) 视觉行号连续（row() 能取到每一条）
  for (std::size_t i = 0; i < row_count_; ++i) {
    const auto r = row(i);
    if (r.logical_line >= row_prefix_.size()) {
      return "row " + std::to_string(i) + " has out-of-range logical line";
    }
    if (r.wrap_index >= row_count_of_line(r.logical_line)) {
      return "row " + std::to_string(i) + " has out-of-range wrap index";
    }
    if (r.height <= 0.0F) {
      return "row " + std::to_string(i) + " has non-positive height";
    }
  }

  // 3) 断点必须升序且落在行内（无法在此校验行内，只校验升序）
  for (const auto& points : wraps_) {
    for (std::size_t i = 1; i < points.size(); ++i) {
      if (points[i].offset <= points[i - 1].offset) {
        return "soft wrap points not ascending";
      }
    }
  }

  return {};
}

}  // namespace st::ui
