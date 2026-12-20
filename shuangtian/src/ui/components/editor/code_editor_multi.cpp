
// ─────────────────────────────────────────────────────────────────────
// 多光标：接口实现 + 同步编辑
//
// 四条不变量（排序/去重/合并/主光标）由 `CaretModel` 保证，本文件只做
// 「按不变量正确使用它」：编辑从后往前、新光标不乱序、Esc 只留主光标。
//
// 交互约定（与 VSCode / IDEA 一致，用户明确指定）：
//   · Alt+点击   → 在点击处**加一个光标**
//   · Ctrl+点击  → **跳转**（交给宿主，比如跳到定义），不加光标
// ─────────────────────────────────────────────────────────────────────

#include "st/ui/components/editor/code_editor.hpp"

#include <algorithm>
#include <string>
#include <vector>

#include "st/core/string.hpp"

namespace st::ui {

// ————————————————————————————— 接口实现 —————————————————————————————


// 主光标语义的接口（cursor_index / selection / select_all / goto_line …）
// 定义在 `code_editor.cpp`（它们与文本、布局同处一文件更易读）。

auto CodeEditor::add_caret(std::size_t offset, bool make_primary) -> bool {
  const std::size_t clamped = std::min(offset, text_.size());
  const bool added = carets_.add(CaretState{clamped, clamped}, make_primary);
  if (added) {
    scroll_cursor_into_view();
  }
  return added;
}

auto CodeEditor::remove_caret(std::size_t index) -> bool {
  return carets_.remove(index);
}

void CodeEditor::remove_secondary_carets() { carets_.remove_secondary(); }

void CodeEditor::set_carets(std::vector<CaretState> states, std::size_t primary_index) {
  for (auto& state : states) {
    state.caret = std::min(state.caret, text_.size());
    state.anchor = std::min(state.anchor, text_.size());
  }
  carets_.set_all(std::move(states), primary_index);
  scroll_cursor_into_view();
}

auto CodeEditor::select_all_occurrences() -> std::size_t {
  // 样本：主光标的选区；无选区时取光标处的词
  auto sample = selected_text();
  if (sample.empty()) {
    const auto [begin, end] = word_bounds(carets_.primary().caret);
    sample = text_.text().substr(begin, end - begin);
  }
  if (sample.empty()) {
    return 0;
  }

  // 扫全文找相同文本（字面比较、大小写敏感——"选中同类词"的通行语义）
  std::vector<CaretState> states;
  const std::string& haystack = text_.text();
  std::size_t at = 0;
  while (at + sample.size() <= haystack.size()) {
    const auto found = haystack.find(sample, at);
    if (found == std::string::npos) {
      break;
    }
    states.push_back(CaretState{found + sample.size(), found});
    if (states.size() >= CaretModel::kMaxCarets) {
      break;   // 大文件上别有几千个光标，一帧要插入几千次
    }
    at = found + sample.size();
  }
  if (states.size() <= 1) {
    return 0;
  }

  const std::size_t added = states.size() - 1;
  set_carets(std::move(states), 0);
  return added;
}

// ————————————————————————————— 多光标同步编辑 —————————————————————————————

auto CodeEditor::insert_text_multi(std::string_view inserted) -> bool {
  if (read_only_ || inserted.empty()) {
    return false;
  }
  if (!carets_.has_multiple()) {
    insert_text(inserted);   // 单光标走原路径（撤销合并等语义在那里）
    return true;
  }

  // 多光标：**从后往前**执行（顺序错了前面的插入会顶掉后面的偏移）。
  // `edit_offsets` 已按 offset 降序排好，直接依序执行。
  const auto edits = carets_.edit_offsets(text_.text(), inserted);

  // 每个光标的最终位置要在**所有编辑完成后**统一换算：
  //
  // 从后往前做时，某次编辑只影响"它之前"的偏移；后续（更前面的）编辑会再把这
  // 一段往后推。若在循环里直接记 `offset + inserted.size()`，靠前的光标就得到
  // 一个"只算了它自己那次插入"的位置（实测就是这里错：3 而不是 5）。
  //
  // 正确算法：先把每次编辑的**原始 offset** 记下，全部执行完后按
  // "前面一共有多少次插入" 逐次累加。
  struct Pending { std::size_t original_offset; };
  std::vector<std::size_t> original_offsets;
  original_offsets.reserve(edits.size());
  for (const auto& edit : edits) {
    original_offsets.push_back(edit.offset);
    text_.replace(edit.offset, edit.length, inserted);
  }

  // 按**升序**重新算每个光标：它的位置 = 原始 offset + (它之前的所有插入长度之和)
  std::vector<std::size_t> sorted_offsets = original_offsets;
  std::sort(sorted_offsets.begin(), sorted_offsets.end());

  std::vector<CaretState> after;
  after.reserve(sorted_offsets.size());
  std::size_t accumulated = 0;
  for (const std::size_t offset : sorted_offsets) {
    // 新位置 = 原始 offset
    //         + 它**之前**那些插入的总长（把前面的偏移往后推）
    //         + 它自己这次插入的长度（光标落在插入内容之后）
    const std::size_t new_position = offset + accumulated + inserted.size();
    after.push_back(CaretState{new_position, new_position});
    accumulated += inserted.size();
  }

  carets_.set_all(std::move(after), 0);

  geometry_dirty_ = true;
  refresh_find_after_edit();
  scroll_cursor_into_view();
  notify_change();
  return true;
}

auto CodeEditor::erase_backward_multi() -> bool {
  if (read_only_) {
    return false;
  }
  if (!carets_.has_multiple()) {
    erase_backward();
    return true;
  }

  // 每个光标删它前面一个码点（有选区的删选区），**从后往前**
  struct Deletion {
    std::size_t offset;
    std::size_t length;
  };
  std::vector<Deletion> deletions;
  deletions.reserve(carets_.size());
  for (const auto& caret : carets_.all()) {
    if (caret.has_selection()) {
      deletions.push_back(Deletion{caret.selection_begin(), caret.selection_length()});
    } else if (caret.caret > 0) {
      const std::size_t prev = utf8_prev(text_.text(), caret.caret);
      deletions.push_back(Deletion{prev, caret.caret - prev});
    }
  }
  if (deletions.empty()) {
    return true;
  }
  std::sort(deletions.begin(), deletions.end(),
            [](const Deletion& a, const Deletion& b) { return a.offset > b.offset; });

  // 记下每次删除的原始起点（升序），全部执行完后按累计删除量换算光标位置。
  std::vector<std::size_t> original_offsets;
  original_offsets.reserve(deletions.size());
  for (const auto& deletion : deletions) {
    original_offsets.push_back(deletion.offset);
    text_.erase(deletion.offset, deletion.length);
  }

  // 光标位置重算：每个光标落在它删除段的**起点**，并补上前面所有删除的长度。
  //
  // 为何要补：删除是**从后往前**做的，而光标的最终位置用的是"编辑后文本"坐标系——
  // 若直接用原始 offset，靠前的光标会得到一个偏大的值（中间那几段还没被删掉）。
  std::sort(original_offsets.begin(), original_offsets.end());
  std::vector<CaretState> after;
  after.reserve(original_offsets.size());
  std::size_t accumulated = 0;
  for (std::size_t i = 0; i < original_offsets.size(); ++i) {
    const std::size_t new_position = original_offsets[i] - accumulated;
    after.push_back(CaretState{new_position, new_position});
    // 找到该起点对应的删除长度（deletions 已按降序排列，按 offset 反查）
    for (const auto& deletion : deletions) {
      if (deletion.offset == original_offsets[i]) {
        accumulated += deletion.length;
        break;
      }
    }
  }
  carets_.set_all(std::move(after), 0);

  geometry_dirty_ = true;
  refresh_find_after_edit();
  scroll_cursor_into_view();
  notify_change();
  return true;
}

}  // namespace st::ui
