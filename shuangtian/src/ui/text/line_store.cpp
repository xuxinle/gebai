#include "st/ui/text/line_store.hpp"

#include <algorithm>
#include <utility>

namespace st::ui {

auto LineMarkData::is_empty() const noexcept -> bool {
  return kind == LineMarkKind::None && display_number == kUseRealLineNumber &&
         gutter_bar_color == 0 && end_text.empty() && inline_ranges.empty() &&
         diagnostics.empty();
}

auto LineStore::mark_at(std::size_t line) const -> const LineMarkData* {
  const auto it = marks_.find(line);
  return it == marks_.end() ? nullptr : &it->second;
}

auto LineStore::display_number(std::size_t line) const -> std::size_t {
  const auto* mark = mark_at(line);
  if (mark == nullptr || mark->display_number == kUseRealLineNumber) {
    return line;
  }
  return mark->display_number;
}

void LineStore::set(std::size_t line, LineMarkData data) {
  if (line == 0) {
    return;  // 行号 1 基；0 是"没有这一行"的哨兵，静默忽略而不是写进表里
  }
  if (data.is_empty()) {
    marks_.erase(line);
    return;
  }
  marks_[line] = std::move(data);
}

void LineStore::clear(std::size_t line) { marks_.erase(line); }

void LineStore::clear_all() { marks_.clear(); }

void LineStore::apply_change(const TextView::Change& change) {
  if (marks_.empty()) {
    return;
  }

  const auto old_count = change.old_line_count;
  const auto new_count = change.new_line_count;

  // 变更点所在的**旧行号**（1 基）。`change.old_line` 是 0 基，由 TextView 在
  // 改文本**之前**拍下——订阅者拿到 Change 时旧文本已经没了，算不出来。
  const std::size_t split_line = change.old_line + 1;

  // 变更涉及的新旧行数差。
  const std::ptrdiff_t line_delta = static_cast<std::ptrdiff_t>(new_count) -
                                    static_cast<std::ptrdiff_t>(old_count);

  if (line_delta == 0) {
    // 行数不变：行号仍然有效，标注原样保留。
    return;
  }

  // 被这次变更**吃掉**的旧行区间（1 基、左闭右开）：
  //   变更从 split_line 行内开始，一直到 `old_line + 1 + 被删掉的行数` 行结。
  //   行数差为负时（删行），区间就是 [split_line+1, split_line+1+|delta|)；
  //   行数差为正时（插行），没有行被吃掉。
  const std::size_t eaten_end =
      line_delta < 0
          ? split_line + 1 + static_cast<std::size_t>(-line_delta)
          : split_line + 1;

  auto next = decltype(marks_){};
  next.reserve(marks_.size());
  for (auto& [line, data] : marks_) {
    if (line <= split_line) {
      // 变更点**之前**（含所在行）：行号不变。
      next.emplace(line, std::move(data));
      continue;
    }
    if (line < eaten_end) {
      // 这些旧行已被删除 → 标注随之消失。
      // （只靠 line_delta 平移不够：删两行时紧随其后的那一行也要丢，
      //   否则它会被挪到前面去、与实际内容错位——实测踩过。）
      continue;
    }
    // 变更点之后：整体平移。
    const auto moved = static_cast<std::ptrdiff_t>(line) + line_delta;
    if (moved >= 1 && static_cast<std::size_t>(moved) <= new_count) {
      next.emplace(static_cast<std::size_t>(moved), std::move(data));
    }
  }
  marks_ = std::move(next);
}

auto LineStore::find_invariant_violation(std::size_t line_count) const -> std::string {
  for (const auto& [line, data] : marks_) {
    if (line == 0) {
      return "line 0 in store (lines are 1-based)";
    }
    if (line > line_count) {
      return "line " + std::to_string(line) + " exceeds line_count " +
             std::to_string(line_count);
    }
    (void)data;
  }
  return {};
}

auto LineStore::lines() const -> std::vector<std::size_t> {
  std::vector<std::size_t> out;
  out.reserve(marks_.size());
  for (const auto& [line, data] : marks_) {
    (void)data;
    out.push_back(line);
  }
  std::sort(out.begin(), out.end());
  return out;
}

}  // namespace st::ui
