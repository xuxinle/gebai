#include "st/ui/text/caret_model.hpp"

#include <algorithm>
#include <string>
#include <utility>

namespace st::ui {

namespace {

/// 两个光标的选区是否重叠。
///
/// 语义与 IDEA `CaretImpl.overlaps()` 一致：**相邻不算重叠**
/// （`[0,2)` 与 `[2,4)` 可以共存——它们是两段相邻文本的选择，各自编辑互不干扰）。
auto overlaps(const CaretState& a, const CaretState& b) -> bool {
  const bool a_empty = !a.has_selection();
  const bool b_empty = !b.has_selection();

  if (a_empty && b_empty) {
    return a.caret == b.caret;   // 两个裸光标在同一位置 → 重复
  }
  if (a_empty) {
    return a.caret > b.selection_begin() && a.caret < b.selection_end();
  }
  if (b_empty) {
    return b.caret > a.selection_begin() && b.caret < a.selection_end();
  }
  return a.selection_begin() < b.selection_end() && b.selection_begin() < a.selection_end();
}

}  // namespace

CaretModel::CaretModel() : carets_(1, CaretState{}), primary_(0) {}

CaretModel::CaretModel(std::size_t single_offset) : carets_(1, CaretState{single_offset, single_offset}), primary_(0) {}

auto CaretModel::caret_at(std::size_t index) const -> CaretState {
  if (index >= carets_.size()) {
    return CaretState{};
  }
  return carets_[index];
}

auto CaretModel::primary() const -> CaretState {
  if (carets_.empty()) {
    return CaretState{};
  }
  return carets_[std::min(primary_, carets_.size() - 1)];
}

auto CaretModel::add(CaretState caret, bool make_primary) -> bool {
  if (carets_.size() >= kMaxCarets) {
    return false;
  }
  // 同位置的光标没有意义（插入会执行两遍）
  for (const auto& existing : carets_) {
    if (existing.caret == caret.caret && existing.anchor == caret.anchor) {
      return false;
    }
  }
  carets_.push_back(caret);
  const std::size_t added_index = carets_.size() - 1;

  // 排序前记下"新加的是哪一个"，排序后据此定位
  normalize();

  if (make_primary) {
    // 在排序后的列表里找到刚加的那个（按内容匹配；归一化可能合并了它）
    for (std::size_t i = 0; i < carets_.size(); ++i) {
      if (carets_[i].caret == caret.caret && carets_[i].anchor == caret.anchor) {
        primary_ = i;
        return true;
      }
    }
    // 被合并掉了：主光标保持指回合并后保留的那个（normalize 已处理）
    (void)added_index;
  }
  return true;
}

auto CaretModel::remove(std::size_t index) -> bool {
  if (carets_.size() <= 1 || index >= carets_.size()) {
    return false;
  }
  carets_.erase(carets_.begin() + static_cast<std::ptrdiff_t>(index));
  if (primary_ >= carets_.size()) {
    primary_ = carets_.size() - 1;
  }
  return true;
}

void CaretModel::remove_secondary() {
  if (carets_.size() <= 1) {
    return;
  }
  const CaretState keep = primary();
  carets_.assign(1, keep);
  primary_ = 0;
}

void CaretModel::reset(std::size_t offset) { reset(CaretState{offset, offset}); }

void CaretModel::reset(CaretState caret) {
  carets_.assign(1, caret);
  primary_ = 0;
}

void CaretModel::set_primary(CaretState caret) {
  if (carets_.empty()) {
    carets_.assign(1, caret);
    primary_ = 0;
    return;
  }
  carets_[std::min(primary_, carets_.size() - 1)] = caret;
  // 主光标移动后可能需要重新排序（它跑到了别的位置）
  const CaretState moved = caret;
  normalize();
  for (std::size_t i = 0; i < carets_.size(); ++i) {
    if (carets_[i].caret == moved.caret && carets_[i].anchor == moved.anchor) {
      primary_ = i;
      break;
    }
  }
}

void CaretModel::set_all(std::vector<CaretState> carets, std::size_t primary_index) {
  if (carets.empty()) {
    carets_.assign(1, CaretState{});
    primary_ = 0;
    return;
  }
  const CaretState wanted_primary =
      carets[std::min(primary_index, carets.size() - 1)];
  carets_ = std::move(carets);
  if (carets_.size() > kMaxCarets) {
    carets_.resize(kMaxCarets);
  }
  primary_ = 0;
  normalize();
  // 归一化可能改动了顺序或合并了元素 —— 按内容找回主光标
  for (std::size_t i = 0; i < carets_.size(); ++i) {
    if (carets_[i].caret == wanted_primary.caret &&
        carets_[i].anchor == wanted_primary.anchor) {
      primary_ = i;
      return;
    }
  }
  // 主光标被合并掉了：normalize 已经把角色转给了保留者，保持现状
}

void CaretModel::normalize() {
  if (carets_.empty()) {
    carets_.assign(1, CaretState{});
    primary_ = 0;
    return;
  }

  const CaretState keep_primary = primary();

  // 按 caret 升序（同位置时按选区起点）
  std::sort(carets_.begin(), carets_.end(), [](const CaretState& a, const CaretState& b) {
    if (a.caret != b.caret) {
      return a.caret < b.caret;
    }
    return a.selection_begin() < b.selection_begin();
  });

  // 合并相邻重叠的选区（与 IDEA `mergeOverlappingCaretsAndSelections` 同一语义：
  // 保留一个、把两者的选区**并**起来）
  std::vector<CaretState> merged;
  merged.reserve(carets_.size());
  for (const auto& caret : carets_) {
    if (merged.empty()) {
      merged.push_back(caret);
      continue;
    }
    auto& previous = merged.back();
    if (!overlaps(caret, previous)) {
      merged.push_back(caret);
      continue;
    }
    // 合并：选区取并集，光标落在并集的**一端**（不能留在中间——那样选区
    // 就会变成半截）。方向（正向/反向选择）按合并前那个光标保留。
    const std::size_t begin = std::min(caret.selection_begin(), previous.selection_begin());
    const std::size_t end = std::max(caret.selection_end(), previous.selection_end());
    // 合并后的方向：取"更靠后"那个光标的原方向（正向 = caret 在选区尾）
    const bool forward = caret.caret >= caret.anchor;
    merged.back() = forward ? CaretState{end, begin} : CaretState{begin, end};
  }
  carets_ = std::move(merged);

  // 主光标：按内容找回（合并可能把它吃掉）
  for (std::size_t i = 0; i < carets_.size(); ++i) {
    if (carets_[i].caret == keep_primary.caret && carets_[i].anchor == keep_primary.anchor) {
      primary_ = i;
      return;
    }
  }
  // 主光标已不存在（被合并）：选**包含它位置**的那个（IDEA 同款处理）
  for (std::size_t i = 0; i < carets_.size(); ++i) {
    if (keep_primary.caret >= carets_[i].selection_begin() &&
        keep_primary.caret <= carets_[i].selection_end()) {
      primary_ = i;
      return;
    }
  }
  primary_ = 0;
}

void CaretModel::apply_change(std::size_t offset, std::size_t removed, std::size_t inserted,
                              std::size_t text_size) {
  const std::ptrdiff_t delta =
      static_cast<std::ptrdiff_t>(inserted) - static_cast<std::ptrdiff_t>(removed);
  const std::size_t end = offset + removed;

  for (auto& caret : carets_) {
    // 光标在变更区间**之前**：不动
    if (caret.caret <= offset) {
      continue;
    }
    // 光标在变更区间**之内**：夹到区间起点
    if (caret.caret < end) {
      caret.caret = offset;
      if (caret.anchor >= offset && caret.anchor <= end) {
        caret.anchor = offset;
      }
      continue;
    }
    // 光标在变更区间**之后**：平移
    caret.caret = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(caret.caret) + delta);
    if (caret.anchor > end) {
      caret.anchor = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(caret.anchor) + delta);
    } else if (caret.anchor >= offset && caret.anchor <= end) {
      caret.anchor = offset;
    }
  }

  // 文本变了，光标不能越界
  for (auto& caret : carets_) {
    caret.caret = std::min(caret.caret, text_size);
    caret.anchor = std::min(caret.anchor, text_size);
  }
  normalize();
}

auto CaretModel::edit_offsets(std::string_view /*text*/, std::string_view insert) const
    -> std::vector<Edit> {
  std::vector<Edit> edits;
  edits.reserve(carets_.size());
  for (const auto& caret : carets_) {
    const auto [begin, end] = std::pair{caret.selection_begin(), caret.selection_end()};
    edits.push_back(Edit{begin, end - begin, begin + insert.size()});
  }
  // **降序**：从后往前执行，前面的编辑不会影响后面的偏移。
  // 排序错了就是"多个光标插入后位置全错"，而这个错在单光标下看不出来。
  std::sort(edits.begin(), edits.end(),
            [](const Edit& a, const Edit& b) { return a.offset > b.offset; });
  return edits;
}

auto CaretModel::offsets_after_insert(std::string_view /*text*/, std::string_view insert) const
    -> std::vector<CaretState> {
  std::vector<CaretState> result;
  result.reserve(carets_.size());
  for (const auto& caret : carets_) {
    const std::size_t begin = caret.selection_begin();
    result.push_back(CaretState{begin + insert.size(), begin + insert.size()});
  }
  // 插入后可能产生重叠（两个光标选中相邻内容、插入后挨在一起）→ 归一化
  CaretModel temp;
  temp.set_all(std::move(result), 0);
  return temp.all();
}

auto CaretModel::verify(std::size_t text_size) const -> std::string {
  if (carets_.empty()) {
    return "no caret (at least one required)";
  }
  for (const auto& caret : carets_) {
    if (caret.caret > text_size) {
      return "caret " + std::to_string(caret.caret) + " exceeds text size " +
             std::to_string(text_size);
    }
    if (caret.anchor > text_size) {
      return "anchor " + std::to_string(caret.anchor) + " exceeds text size " +
             std::to_string(text_size);
    }
  }
  // 升序
  for (std::size_t i = 1; i < carets_.size(); ++i) {
    if (carets_[i].caret < carets_[i - 1].caret) {
      return "carets not sorted at index " + std::to_string(i);
    }
  }
  // 不重叠
  for (std::size_t i = 1; i < carets_.size(); ++i) {
    if (overlaps(carets_[i], carets_[i - 1])) {
      return "carets overlap at index " + std::to_string(i);
    }
  }
  // 主光标下标有效
  if (primary_ >= carets_.size()) {
    return "primary index out of range";
  }
  return {};
}

void CaretModel::fix_primary_after_sort() {
  // 保留占位：排序策略已内联在 `normalize()`（需要按内容找回主光标）。
}

}  // namespace st::ui
