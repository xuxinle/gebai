
// ─────────────────────────────────────────────────────────────────────
// 查找与替换
//
// 命中表是"字符区间 + 行索引"两份，**同批重建**：一旦分家，高亮就会画到
// 别的行上（而画面上不易察觉）。这是重写前踩过的坑，这里用结构写死。
// ─────────────────────────────────────────────────────────────────────

#include "st/ui/components/editor/code_editor.hpp"

#include <algorithm>
#include <string>

#include "st/core/string.hpp"

namespace st::ui {

namespace {

/// 全词匹配判定用的"词字符"（与 Ctrl+左右同一口径）。
auto is_word_char(char c) noexcept -> bool {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

/// 大小写无关比较（只处理 ASCII；搜索词通常是 ASCII 标识符）。
auto iequals_at(std::string_view haystack, std::size_t at, std::string_view needle) noexcept
    -> bool {
  if (at + needle.size() > haystack.size()) {
    return false;
  }
  for (std::size_t i = 0; i < needle.size(); ++i) {
    char a = haystack[at + i];
    char b = needle[i];
    if (a >= 'A' && a <= 'Z') {
      a = static_cast<char>(a - 'A' + 'a');
    }
    if (b >= 'A' && b <= 'Z') {
      b = static_cast<char>(b - 'A' + 'a');
    }
    if (a != b) {
      return false;
    }
  }
  return true;
}

/// 全词边界检查：匹配区间两端不能紧邻词字符。
auto is_whole_word(std::string_view text, std::size_t begin, std::size_t end) noexcept -> bool {
  if (begin > 0 && is_word_char(text[begin - 1])) {
    return false;
  }
  if (end < text.size() && is_word_char(text[end])) {
    return false;
  }
  return true;
}

}  // namespace

auto CodeEditor::set_find(std::string needle, FindOptions options) -> std::size_t {
  find_needle_ = std::move(needle);
  find_case_ = options.case_sensitive;
  find_word_ = options.whole_word;
  find_enabled_ = !find_needle_.empty();
  rebuild_find_matches();

  // 有命中时选第一处（主流编辑器：输入查找词即选中首个结果）
  if (!find_matches_.empty()) {
    find_active_ = 0;
    const auto [begin, end] = find_matches_[0];
    carets_.set_primary(CaretState{end, begin});
    scroll_cursor_into_view();
  } else {
    find_active_ = kNoFindMatch;
  }
  return find_matches_.size();
}

auto CodeEditor::set_find(std::string needle) -> std::size_t {
  return set_find(std::move(needle), FindOptions{});
}

void CodeEditor::clear_find() {
  find_needle_.clear();
  find_matches_.clear();
  find_line_ranges_.clear();
  find_enabled_ = false;
  find_active_ = kNoFindMatch;
}

void CodeEditor::rebuild_find_matches() {
  find_matches_.clear();
  find_line_ranges_.clear();

  if (find_needle_.empty()) {
    return;
  }

  const std::string& haystack = text_.text();
  const std::string& needle = find_needle_;

  std::size_t at = 0;
  while (at + needle.size() <= haystack.size()) {
    bool matched = false;
    if (find_case_) {
      matched = haystack.compare(at, needle.size(), needle) == 0;
    } else {
      matched = iequals_at(haystack, at, needle);
    }
    if (matched && find_word_ && !is_whole_word(haystack, at, at + needle.size())) {
      matched = false;
    }
    if (matched) {
      find_matches_.emplace_back(at, at + needle.size());
      at += needle.size();   // 不重叠（主流查找语义）
    } else {
      at = utf8_next(haystack, at);
    }
  }

  // 行索引：与命中表**同批建**（分家就会画错行）
  find_line_ranges_.assign(text_.line_count(), {0, 0});
  std::size_t line = 0;
  std::size_t first_of_line = 0;
  for (std::size_t i = 0; i < find_matches_.size(); ++i) {
    const std::size_t match_line = text_.line_of_offset(find_matches_[i].first);
    // 中间跳过的行：区间为空
    for (std::size_t fill = line; fill < match_line && fill < find_line_ranges_.size(); ++fill) {
      if (fill >= first_of_line) {
        find_line_ranges_[fill] = {i, i};
      }
    }
    line = match_line;
    first_of_line = i;
  }
  // 补最后一批
  if (!find_matches_.empty() && line < find_line_ranges_.size()) {
    find_line_ranges_[line] = {first_of_line, find_matches_.size()};
    for (std::size_t fill = line + 1; fill < find_line_ranges_.size(); ++fill) {
      find_line_ranges_[fill] = {find_matches_.size(), find_matches_.size()};
    }
    // 前面没填到的行区间指向自身位置（空）
    std::size_t cursor_index = 0;
    for (std::size_t fill = 0; fill < find_line_ranges_.size(); ++fill) {
      if (find_line_ranges_[fill].first == 0 && find_line_ranges_[fill].second == 0 &&
          fill > 0) {
        find_line_ranges_[fill] = {cursor_index, cursor_index};
      }
      cursor_index = find_line_ranges_[fill].second;
    }
  }
}

auto CodeEditor::find_range_of_line(std::size_t line) const -> std::pair<std::size_t, std::size_t> {
  if (line >= find_line_ranges_.size()) {
    return {find_matches_.size(), find_matches_.size()};
  }
  return find_line_ranges_[line];
}

auto CodeEditor::find_next(bool reverse) -> bool {
  if (find_matches_.empty()) {
    return false;
  }
  const std::size_t count = find_matches_.size();
  if (find_active_ == kNoFindMatch) {
    find_active_ = reverse ? count - 1 : 0;
  } else if (reverse) {
    find_active_ = find_active_ == 0 ? count - 1 : find_active_ - 1;
  } else {
    find_active_ = (find_active_ + 1) % count;
  }

  const auto [begin, end] = find_matches_[find_active_];
  carets_.set_primary(CaretState{end, begin});
  scroll_cursor_into_view();
  if (on_cursor_change) {
    on_cursor_change();
  }
  return true;
}

auto CodeEditor::replace_current(std::string_view replacement) -> bool {
  if (read_only_ || find_matches_.empty() || find_active_ == kNoFindMatch) {
    return false;
  }
  const auto [begin, end] = find_matches_[find_active_];
  text_.replace(begin, end - begin, replacement);
  carets_.set_primary_bare(begin + replacement.size());
  geometry_dirty_ = true;

  // 命中表要重建（内容变了），并尽量停在同一处
  const std::size_t previous = find_active_;
  rebuild_find_matches();
  find_active_ = find_matches_.empty() ? kNoFindMatch : std::min(previous, find_matches_.size() - 1);
  notify_change();
  return true;
}

auto CodeEditor::replace_all(std::string_view replacement) -> std::size_t {
  if (read_only_ || find_matches_.empty()) {
    return 0;
  }
  // 从后往前替换：前面的偏移不受影响，一次遍历即可
  const std::size_t count = find_matches_.size();
  for (std::size_t i = count; i > 0; --i) {
    const auto [begin, end] = find_matches_[i - 1];
    text_.replace(begin, end - begin, replacement);
  }
  carets_.set_primary_bare(std::min(carets_.primary().caret, text_.size()));
  geometry_dirty_ = true;
  rebuild_find_matches();
  find_active_ = kNoFindMatch;
  notify_change();
  return count;
}

auto CodeEditor::find_match_count() const -> std::size_t { return find_matches_.size(); }

void CodeEditor::refresh_find_after_edit() {
  if (!find_enabled_) {
    return;
  }
  rebuild_find_matches();
  if (find_matches_.empty()) {
    find_active_ = kNoFindMatch;
  } else if (find_active_ >= find_matches_.size()) {
    find_active_ = find_matches_.size() - 1;
  }
}

}  // namespace st::ui
