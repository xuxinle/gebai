// **hunk 解析必须覆盖全部改动行**：全不同的两份文本，左 30 行 / 右 20 行
// 应产出"左 30 行全删 + 右 20 行全加"，而不是只认 1 行新增。
//
// 守的真实缺陷（`DiffModel::compute`）：实测得到
//   old=31 new=21 changes=2
//     L[0,30]x30  R[19,19]x0     ← 左 30 行全删（对）
//     L[31,31]x0  R[20,21]x1     ← 只认 1 行新增，且起点偏到 19
// 摘要因此显示 `+1 −30`，而正确值是 `+20 −30`。
//
// 根因：hunk 的 `new_start` 是 **1 基**，`cursor2` 是 **0 基**；
// 当 `new_count != 0` 时取 `new_start - 1` 是对的，但当 hunk 覆盖到文件尾，
// `new_start + new_count` 会越过 0 基上限（`new_count` 与"行数"差一），
// 于是 `cursor2` 被夹取拉回，块边界对不上。

#include <cstdio>
#include <string>

#include "st/test/test.hpp"
#include "st/text/diff.hpp"
#include "st/ui/text/diff_model.hpp"

namespace {

auto build_lines(const char* prefix, int count) -> std::string {
  std::string text;
  for (int i = 1; i <= count; ++i) {
    text += prefix;
    text += std::to_string(i);
    text += '\n';
  }
  return text;
}

}  // namespace

// 全不同的两份文本：右侧**每一行**都要落在某个改动块里。
ST_TEST(diff_compute_covers_all_right_lines) {
  const auto model = st::ui::DiffModel::compute(build_lines("L", 30), build_lines("R", 20));

  // 右栏 20 行（0 基 0..19）必须全部被 changes 覆盖
  std::size_t covered = 0;
  for (const auto& change : model.changes()) {
    covered += change.length2();
  }
  // 先看 `diff_hunks` 的原始输出：`DiffModel` 是在它之上组装的，
  // 分清"hunk 就错了"还是"组装错了"。
  const auto hunks = st::text::diff_hunks(build_lines("L", 30), build_lines("R", 20));
  std::printf("  hunks=%zu\n", hunks.size());
  for (const auto& hunk : hunks) {
    std::printf("    hunk old_start=%zu old_count=%zu new_start=%zu new_count=%zu lines=%zu\n",
                hunk.old_start, hunk.old_count, hunk.new_start, hunk.new_count, hunk.lines.size());
  }

  // 打印每个块的明细：定位"是哪一块把行数吃掉了"
  for (const auto& change : model.changes()) {
    std::printf("  block L[%zu,%zu)x%zu R[%zu,%zu)x%zu\n", change.start1, change.end1,
                change.length1(), change.start2, change.end2, change.length2());
  }
  std::printf("  old=%zu new=%zu\n", model.old_line_count(), model.new_line_count());
  std::printf("  覆盖的右栏行数 = %zu（期望 20）\n", covered);
  ST_CHECK_EQ(covered, 20U);
}

// 左栏同样：30 行全删。
ST_TEST(diff_compute_covers_all_left_lines) {
  const auto model = st::ui::DiffModel::compute(build_lines("L", 30), build_lines("R", 20));

  std::size_t covered = 0;
  for (const auto& change : model.changes()) {
    covered += change.length1();
  }
  std::printf("  覆盖的左栏行数 = %zu（期望 30）\n", covered);
  ST_CHECK_EQ(covered, 30U);
}
