// **差异摘要必须是合法行数**：`additions`/`deletions` 不该出现无符号下溢。
//
// 守的真实缺陷：工具栏摘要显示 `+18446744073709551615`（= 2^64-1 = -1）。
// 那是某个 `DiffRange` 的 `end2 < start2`，`length2()` 做无符号减法直接下溢。
//
// 三层断言（由内到外，出问题时能直接指出坏在哪一层）：
//   ① 每个区间 `end >= start`（下溢的唯一来源）；
//   ② 区间不越界（`end <= 行数`）；
//   ③ 摘要落在合理范围（≤ 两侧行数）。

#include <cstdio>
#include <string>

#include "st/test/test.hpp"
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

/// 与 `DiffView::additions/deletions` 同一算法。
auto summarize(const st::ui::DiffModel& model) -> std::pair<std::size_t, std::size_t> {
  std::size_t add = 0;
  std::size_t del = 0;
  for (const auto& change : model.changes()) {
    add += change.length2();
    del += change.length1();
  }
  return {add, del};
}

}  // namespace

// ① 区间方向：`end >= start`。下溢只可能从这里来。
ST_TEST(diff_range_direction_is_valid) {
  const auto model = st::ui::DiffModel::compute(build_lines("L", 30), build_lines("R", 20));

  for (const auto& change : model.changes()) {
    // 失败时打印具体区间——否则只知道"某一处坏了"，查不到是哪一处
    //（`ST_CHECK` 只报文件名与行号）。
    if (change.end1 < change.start1 || change.end2 < change.start2) {
      std::printf("  坏区间: L[%zu,%zu) R[%zu,%zu)\n", change.start1, change.end1,
                  change.start2, change.end2);
    }
    ST_CHECK(change.end1 >= change.start1);
    ST_CHECK(change.end2 >= change.start2);
  }
  for (const auto& kept : model.unchanged()) {
    ST_CHECK(kept.end1 >= kept.start1);
    ST_CHECK(kept.end2 >= kept.start2);
  }
}

// ② 区间不越界。
ST_TEST(diff_range_stays_within_line_count) {
  const auto model = st::ui::DiffModel::compute(build_lines("L", 30), build_lines("R", 20));

  for (const auto& change : model.changes()) {
    ST_CHECK(change.end1 <= model.old_line_count());
    ST_CHECK(change.end2 <= model.new_line_count());
  }
  for (const auto& kept : model.unchanged()) {
    ST_CHECK(kept.end1 <= model.old_line_count());
    ST_CHECK(kept.end2 <= model.new_line_count());
  }
}

// ③ 全不同的两份文本：摘要必须是**有限值**且不超过两侧行数。
//
// 这里不断言精确数字：`DiffModel` 的行数口径是 `换行数 + 1`（末尾换行后
// 还有一行空的，与 `TextView` 一致），所以 30 行文本算 31 行。
// 精确值由 `diff_model_test.cpp` 钉；本测试只守**不下溢**这条。
ST_TEST(diff_summary_is_finite_for_fully_different_files) {
  const auto model = st::ui::DiffModel::compute(build_lines("L", 30), build_lines("R", 20));
  const auto [add, del] = summarize(model);

  // 下溢时这两个值会是 2^64-1 量级；合法值必然 ≤ 两侧行数（31 / 21）。
  ST_CHECK(del <= model.old_line_count());
  ST_CHECK(add <= model.new_line_count());
}

// 一侧为空：同样只守"不下溢 + 落在行数内"。
ST_TEST(diff_summary_is_finite_for_one_sided_files) {
  const auto only_right = st::ui::DiffModel::compute("", build_lines("R", 5));
  const auto [add_r, del_r] = summarize(only_right);
  ST_CHECK(del_r <= only_right.old_line_count());
  ST_CHECK(add_r <= only_right.new_line_count());

  const auto only_left = st::ui::DiffModel::compute(build_lines("L", 5), "");
  const auto [add_l, del_l] = summarize(only_left);
  ST_CHECK(add_l <= only_left.new_line_count());
  ST_CHECK(del_l <= only_left.old_line_count());
}
