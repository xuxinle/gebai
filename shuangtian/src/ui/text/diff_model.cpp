#include "st/ui/text/diff_model.hpp"

#include <algorithm>
#include <string>

#include "st/text/diff.hpp"
#include "st/ui/text/text_view.hpp"

namespace st::ui {

namespace {

/// 两侧行数按 `TextView` 口径（`'\n'` 数 + 1，空文本 = 1 行）。
///
/// 为什么不用 `text::split_lines`：它对空文本返回 **0** 行，而编辑器一侧认为是 1 行。
/// 这个不一致正是重写前「左 1 行 / 右空 → 显示成 2 行」的根因。
/// 现在两侧都过 `TextView` 的同一口径。
auto line_count_of(std::string_view text) noexcept -> std::size_t {
  // ## 口径：`换行数 + 1`（**不是** `split_lines().size()`）
  //
  // 这条口径被既有测试钉住（`diff_model_test.cpp`：`"a\n"` 必须是 2 行 ——
  // 末尾换行之后还有一行空的，与 `TextView` 的可视行一致）。
  // 曾试图改成 `split_lines().size()` 去对齐 hunk 解析，结果把既有语义改掉了
  //（`old_line_count()` 从 2 变 1），那是**改错了方向**。
  //
  // 真正的修法在 `clamp_ranges`：hunk 侧的 0 基行号与这里的"行数"相差一，
  // 只要夹取时保证 `start <= end <= 行数`，就不会出现反向区间与下溢。
  return count_newlines(text) + 1;
}


/// 把一组改动块夹进「两侧各有多少行」的合法范围，并**保证方向合法**
/// （`start <= end <= 行数`）。
///
/// 两条构造路径（`compute` 与 `from_hunks`）都必须过这一步：
/// `compute` 的输入来自 hunk 解析（行数口径可能不符），`from_hunks` 的输入
/// 直接来自外部（可能压根没夹过）。
///
/// ⚠ 为什么"先夹 end 再夹 start"：独立取 min 会让 `start` 停在 end 之外，
/// 得到 `start=20 / end=19` 这种"两个数都合法、区间是反的"结果，
/// 而 `length()` 是无符号减法 —— 直接下溢成 2^64-1。
void clamp_ranges(std::vector<DiffRange>& ranges, std::size_t old_lines,
                  std::size_t new_lines) {
  for (auto& range : ranges) {
    range.end1 = std::min(range.end1, old_lines);
    range.start1 = std::min(range.start1, range.end1);
    range.end2 = std::min(range.end2, new_lines);
    range.start2 = std::min(range.start2, range.end2);
  }
}

}  // namespace

auto DiffModel::compute(std::string_view old_text, std::string_view new_text) -> DiffModel {
  DiffModel model;
  model.old_lines_ = line_count_of(old_text);
  model.new_lines_ = line_count_of(new_text);

  // 直接比较原文：完全相同则没有任何改动块（也避免了 LCS 的退路：
  // 两侧都为空时 split_lines 各给 0 行，走 LCS 会得到一个空 hunk 列表，
  // 而 unchanged 需要覆盖两侧的 1 个空行）。
  if (old_text == new_text) {
    model.rebuild_unchanged();
    return model;
  }

  const auto hunks = text::diff_hunks(old_text, new_text);

  // hunk 的 `old_start`/`new_start` 是 1 起行号，`*_count` 是块内行数。
  // 注意 hunk **只包含改动块及其上下文**（默认 3 行），不是全部行——
  // 因此不能把 hunk 列表直接当成 changes，而要取其中的**改动子区间**。
  //
  // hunk 内的行序列已经带 kind（Context/Added/Removed），按顺序扫一遍，
  // 连续的非 Context 行构成一个改动块。
  std::size_t cursor1 = 0;  // 左栏游标（0 基，当前 hunk 的行位置）
  std::size_t cursor2 = 0;  // 右栏游标
  for (const auto& hunk : hunks) {
    // ## hunk 起点换算成 0 基，**必须防 0 下溢**
    //
    // `old_start`/`new_start` 是 **1 基**，所以减 1 得 0 基；但上游可能给 0
    //（`diff_hunks` 对空文件写 0，而"空文件"与"count==0"不是同一件事）。
    // 曾经的写法 `new_count == 0 ? new_start : new_start - 1` 在
    // `new_start=0 && new_count>0` 时算出 `0 - 1`，`size_t` 下溢成 SIZE_MAX，
    // 整块位置被夹到文件末尾——实测症状：右栏 20 行只被认成 1 行新增，
    // 摘要显示 `+1 −30`（正确值 `+20 −30`）。
    //
    // 判据：起点取 `max(start, 1) - 1`，天然落在 0 基合法区间。
    const std::size_t hunk_start1 =
        hunk.old_count == 0 ? hunk.old_start : (hunk.old_start == 0 ? 0 : hunk.old_start - 1);
    const std::size_t hunk_start2 =
        hunk.new_count == 0 ? hunk.new_start : (hunk.new_start == 0 ? 0 : hunk.new_start - 1);

    // 前进到该 hunk 的起点（中间是未改动区，由 rebuild_unchanged 补）
    cursor1 = std::max(cursor1, hunk_start1);
    cursor2 = std::max(cursor2, hunk_start2);

    // 在 hunk 内找连续的非 Context 段
    std::size_t change_begin1 = 0;
    std::size_t change_begin2 = 0;
    bool in_change = false;

    for (const auto& line : hunk.lines) {
      const bool changed = line.kind != text::DiffLineKind::Context;
      if (changed && !in_change) {
        change_begin1 = cursor1;
        change_begin2 = cursor2;
        in_change = true;
      }
      if (!changed && in_change) {
        model.changes_.push_back(DiffRange{change_begin1, cursor1, change_begin2, cursor2});
        in_change = false;
      }
      if (line.kind != text::DiffLineKind::Added) {
        ++cursor1;
      }
      if (line.kind != text::DiffLineKind::Removed) {
        ++cursor2;
      }
    }
    if (in_change) {
      model.changes_.push_back(DiffRange{change_begin1, cursor1, change_begin2, cursor2});
    }
  }

  // 夹取到合法范围并保证区间方向（与 `from_hunks` 共用同一实现）。
  clamp_ranges(model.changes_, model.old_lines_, model.new_lines_);

  model.rebuild_unchanged();
  return model;
}

auto DiffModel::from_hunks(const std::vector<DiffRange>& changes, std::size_t old_lines,
                           std::size_t new_lines) -> DiffModel {
  DiffModel model;
  model.old_lines_ = std::max<std::size_t>(old_lines, 1);
  model.new_lines_ = std::max<std::size_t>(new_lines, 1);
  model.changes_ = changes;
  std::sort(model.changes_.begin(), model.changes_.end(),
            [](const DiffRange& a, const DiffRange& b) { return a.start1 < b.start1; });
  // ## 这里**不夹取**（与 `compute` 有意不同）
  //
  // `from_hunks` 的语义是"如实构造调用方给的数据"：越界、空洞、反向区间
  // 都由 `verify()` 报出来，而不是在这里被静默修正掉。
  // 既有测试 `diff_model_verify_detects_gap` 正是靠这一点做逆向验证
  //（传 `DiffRange{5,6,5,6}` + 3 行，期望 `verify()` 非空）。
  //
  // 夹取只属于 `compute`：那条路径的区间是**本模块自己算出来的**，
  // 算错时要保证产出的模型仍然自洽（否则下溢会一路传到 UI）。
  model.rebuild_unchanged();
  return model;
}

void DiffModel::rebuild_unchanged() {
  unchanged_.clear();

  std::size_t pos1 = 0;
  std::size_t pos2 = 0;

  for (const auto& change : changes_) {
    // 改动块之前的空隙是"未改动"，且两侧长度必然相等（LCS 的性质）。
    // 若不等（外部传入的 changes 不自洽），取**较小的长度**作为真正的未改动段，
    // 剩余部分归入一个补的改动块——绝不让 unchanged 出现非零 delta，
    // 因为那会让显示层算出的对齐是错的（重写前的错位正是如此）。
    if (change.start1 > pos1 && change.start2 > pos2) {
      const std::size_t gap = std::min(change.start1 - pos1, change.start2 - pos2);
      if (gap > 0) {
        unchanged_.push_back(DiffRange{pos1, pos1 + gap, pos2, pos2 + gap});
      }
      pos1 += gap;
      pos2 += gap;
      if (pos1 < change.start1 || pos2 < change.start2) {
        changes_.push_back(DiffRange{pos1, change.start1, pos2, change.start2});
      }
    }
    pos1 = std::max(pos1, change.end1);
    pos2 = std::max(pos2, change.end2);
  }

  // 末尾剩余：只有两侧**同时**还有行时才是未改动；一侧多出的行是删/增。
  if (pos1 < old_lines_ || pos2 < new_lines_) {
    const std::size_t tail = std::min(old_lines_ - std::min(pos1, old_lines_),
                                      new_lines_ - std::min(pos2, new_lines_));
    if (tail > 0) {
      unchanged_.push_back(DiffRange{pos1, pos1 + tail, pos2, pos2 + tail});
      pos1 += tail;
      pos2 += tail;
    }
    if (pos1 < old_lines_ || pos2 < new_lines_) {
      changes_.push_back(DiffRange{pos1, old_lines_, pos2, new_lines_});
      pos1 = old_lines_;
      pos2 = new_lines_;
    }
  }

  // 上述过程可能在 changes_ 尾部追加"补齐块"（外部传入不自洽时），
  // 统一排序以保证后续二分/线性扫描看到的都是升序。
  std::sort(changes_.begin(), changes_.end(), [](const DiffRange& a, const DiffRange& b) {
    return a.start1 < b.start1;
  });
}

auto DiffModel::range_of(Side side, std::size_t line) const -> DiffRange {
  const std::size_t limit = side == Side::Left ? old_lines_ : new_lines_;
  if (line >= limit) {
    return DiffRange{limit, limit, limit, limit};
  }

  // 在 changes 与 unchanged 合并后的"块序列"里找 line 所属的块。
  // 两者按行号交错——用两个游标线性前进（块数远小于行数，且调用方多为单调扫描）。
  std::size_t ci = 0;
  std::size_t ui = 0;
  while (ci < changes_.size() || ui < unchanged_.size()) {
    const bool take_change =
        ui >= unchanged_.size() ||
        (ci < changes_.size() && changes_[ci].start1 < unchanged_[ui].start1);

    if (take_change) {
      const auto& block = changes_[ci];
      const std::size_t start = side == Side::Left ? block.start1 : block.start2;
      const std::size_t end = side == Side::Left ? block.end1 : block.end2;
      if (line >= start && line < end) {
        return block;
      }
      if (line < start) {
        // line 落在前一个块与本块之间（理论上不会发生，块是连续的）
        return DiffRange{start, start, end, end};
      }
      ++ci;
    } else {
      const auto& block = unchanged_[ui];
      const std::size_t start = side == Side::Left ? block.start1 : block.start2;
      const std::size_t end = side == Side::Left ? block.end1 : block.end2;
      if (line >= start && line < end) {
        return block;
      }
      if (line < start) {
        return DiffRange{start, start, start, start};
      }
      ++ui;
    }
  }

  // 落在末尾之后：1:1 延伸
  return DiffRange{line, line + 1, line, line + 1};
}

auto DiffModel::transfer_line(Side from, std::size_t line) const -> std::size_t {
  const DiffRange range = range_of(from, line);

  // 与 IDEA `BaseSyncScrollable.transferLine()` 逐字一致：
  // 块首/块尾精确对应，块后按偏移平移，块内线性映射并夹到块尾。
  const std::size_t start_from = from == Side::Left ? range.start1 : range.start2;
  const std::size_t end_from = from == Side::Left ? range.end1 : range.end2;
  const std::size_t start_to = from == Side::Left ? range.start2 : range.start1;
  const std::size_t end_to = from == Side::Left ? range.end2 : range.end1;

  if (start_from == line) {
    return start_to;
  }
  if (end_from == line) {
    return end_to;
  }
  if (end_from < line) {
    return (line - end_from) + end_to;
  }
  return std::min(start_to + (line - start_from), end_to);
}

auto DiffModel::kind_of(Side side, std::size_t line) const -> LineChangeKind {
  for (const auto& change : changes_) {
    const std::size_t start = side == Side::Left ? change.start1 : change.start2;
    const std::size_t end = side == Side::Left ? change.end1 : change.end2;
    if (line < start || line >= end) {
      continue;
    }
    const bool has_left = change.length1() > 0;
    const bool has_right = change.length2() > 0;
    if (has_left && has_right) {
      return LineChangeKind::Modified;
    }
    if (has_right) {
      return LineChangeKind::Added;
    }
    return LineChangeKind::Removed;
  }
  return LineChangeKind::Context;
}

auto DiffModel::counterpart_line(Side side, std::size_t line) const -> std::size_t {
  const DiffRange range = range_of(side, line);
  const std::size_t start_from = side == Side::Left ? range.start1 : range.start2;
  const std::size_t end_from = side == Side::Left ? range.end1 : range.end2;
  const std::size_t start_to = side == Side::Left ? range.start2 : range.start1;
  const std::size_t end_to = side == Side::Left ? range.end2 : range.end1;

  if (line < start_from || line >= end_from) {
    return 0;
  }
  // 块内：只有对侧在同偏移处有行时才给出对应行号；否则表明"对侧此处无内容"
  if (start_to + (line - start_from) >= end_to) {
    return 0;
  }
  return start_to + (line - start_from) + 1;  // 1 起
}

auto DiffModel::verify() const -> std::string {
  // 1) unchanged 每块两侧等长
  for (const auto& block : unchanged_) {
    if (block.delta() != 0) {
      return "unchanged block has non-zero delta: [" + std::to_string(block.start1) + ", " +
             std::to_string(block.end1) + ") vs [" + std::to_string(block.start2) + ", " +
             std::to_string(block.end2) + ")";
    }
  }

  // 2) 每块 start <= end
  for (const auto& block : changes_) {
    if (block.start1 > block.end1 || block.start2 > block.end2) {
      return "change block has start > end";
    }
  }
  for (const auto& block : unchanged_) {
    if (block.start1 > block.end1 || block.start2 > block.end2) {
      return "unchanged block has start > end";
    }
  }

  // 3) 按行号升序
  for (std::size_t i = 1; i < changes_.size(); ++i) {
    if (changes_[i].start1 < changes_[i - 1].end1) {
      return "change blocks overlap or are out of order";
    }
  }

  // 4) changes + unchanged 完整覆盖两侧（无空洞、无越界）
  std::size_t pos1 = 0;
  std::size_t pos2 = 0;
  std::size_t ci = 0;
  std::size_t ui = 0;
  while (ci < changes_.size() || ui < unchanged_.size()) {
    const bool take_change =
        ui >= unchanged_.size() ||
        (ci < changes_.size() && changes_[ci].start1 <= unchanged_[ui].start1);
    const DiffRange& block = take_change ? changes_[ci] : unchanged_[ui];
    if (block.start1 != pos1 || block.start2 != pos2) {
      return "coverage gap at [" + std::to_string(pos1) + ", " + std::to_string(pos2) +
             ") (block starts at [" + std::to_string(block.start1) + ", " +
             std::to_string(block.start2) + "))";
    }
    pos1 = block.end1;
    pos2 = block.end2;
    if (take_change) {
      ++ci;
    } else {
      ++ui;
    }
  }
  if (pos1 != old_lines_ || pos2 != new_lines_) {
    return "coverage incomplete: ended at [" + std::to_string(pos1) + ", " +
           std::to_string(pos2) + ") expected [" + std::to_string(old_lines_) + ", " +
           std::to_string(new_lines_) + ")";
  }

  return {};
}

}  // namespace st::ui
