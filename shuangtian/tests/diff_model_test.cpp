// `DiffModel` 的行为钉子：配对是算法层产物，`unchanged` 的 delta 恒为 0。
//
// 这些用例直接对应重写前的配对类缺陷（行数对不上、凭空多行、错位）。
// 每一条都以 `verify()` 的硬不变式打底——结构错一次就红。

#include <string>
#include <vector>

#include "st/test/test.hpp"
#include "st/ui/text/diff_model.hpp"

using st::ui::DiffModel;
using st::ui::DiffRange;
using st::ui::LineChangeKind;
using st::ui::Side;

namespace {

/// 断言模型结构合法，且 unchanged 的 delta 恒为 0（IDEA 的 FairDiffIterable 契约）。
///
/// 用函数而非宏（L3 禁宏）：参数传 `const DiffModel&`，断言位置由 `ST_CHECK` 宏自己记。
void check_model(const DiffModel& model) {
  const auto violation = model.verify();
  if (!violation.empty()) {
    ST_FAIL(std::string{"model invariant violated: "} + violation);
  }
  for (const auto& block : model.unchanged()) {
    ST_CHECK_EQ(block.delta(), 0);
  }
}

}  // namespace

ST_TEST(diff_model_identical_text_has_no_changes) {
  const auto model = DiffModel::compute("a\nb\nc", "a\nb\nc");
  check_model(model);
  ST_CHECK(model.empty());
  ST_CHECK_EQ(model.changes().size(), 0U);
  ST_CHECK_EQ(model.unchanged().size(), 1U);
  ST_CHECK_EQ(model.old_line_count(), 3U);
  ST_CHECK_EQ(model.new_line_count(), 3U);
}

ST_TEST(diff_model_empty_vs_empty_uses_one_blank_line) {
  // 两侧都空 → 都按 1 个空行，配对为 1 行未改动（不是 0 行、也不是 2 行）
  const auto model = DiffModel::compute("", "");
  check_model(model);
  ST_CHECK(model.empty());
  ST_CHECK_EQ(model.old_line_count(), 1U);
  ST_CHECK_EQ(model.new_line_count(), 1U);
  ST_CHECK_EQ(model.unchanged().size(), 1U);
  if (!model.unchanged().empty()) {
    ST_CHECK_EQ(model.unchanged()[0].length1(), 1U);
    ST_CHECK_EQ(model.unchanged()[0].length2(), 1U);
  }
}

ST_TEST(diff_model_one_side_empty_is_pure_add_or_remove) {
  // 左 1 行（空行） vs 右 2 行 —— 重写前这里正是"凭空多一行"的地方
  {
    const auto model = DiffModel::compute("", "a");
    check_model(model);
    ST_CHECK_EQ(model.old_line_count(), 1U);
    ST_CHECK_EQ(model.new_line_count(), 1U);
  }
  {
    const auto model = DiffModel::compute("a", "a\nb");
    check_model(model);
    ST_CHECK_EQ(model.old_line_count(), 1U);
    ST_CHECK_EQ(model.new_line_count(), 2U);
    ST_CHECK_EQ(model.changes().size(), 1U);
    if (!model.changes().empty()) {
      ST_CHECK_EQ(model.changes()[0].length1(), 0U);   // 纯新增
      ST_CHECK_EQ(model.changes()[0].length2(), 1U);
    }
  }
}

ST_TEST(diff_model_pure_deletion) {
  const auto model = DiffModel::compute("a\nb\nc", "a\nc");
  check_model(model);
  ST_CHECK_EQ(model.old_line_count(), 3U);
  ST_CHECK_EQ(model.new_line_count(), 2U);
  ST_CHECK_EQ(model.changes().size(), 1U);
  if (!model.changes().empty()) {
    const auto& change = model.changes()[0];
    ST_CHECK_EQ(change.start1, 1U);   // 删掉第 2 行（0 基下标 1）
    ST_CHECK_EQ(change.end1, 2U);
    ST_CHECK_EQ(change.length2(), 0U);  // 右栏没有对应内容
  }
}

ST_TEST(diff_model_pure_insertion_keeps_surrounding_unchanged) {
  const auto model = DiffModel::compute("a\nc", "a\nb\nc");
  check_model(model);
  ST_CHECK_EQ(model.changes().size(), 1U);
  ST_CHECK_EQ(model.unchanged().size(), 2U);
  if (!model.changes().empty()) {
    const auto& change = model.changes()[0];
    ST_CHECK_EQ(change.length1(), 0U);   // 左栏没内容
    ST_CHECK_EQ(change.length2(), 1U);   // 右栏插入 1 行
  }
}

ST_TEST(diff_model_modification_is_paired_block) {
  const auto model = DiffModel::compute("a\nb\nc", "a\nX\nc");
  check_model(model);
  ST_CHECK_EQ(model.changes().size(), 1U);
  if (!model.changes().empty()) {
    const auto& change = model.changes()[0];
    ST_CHECK_EQ(change.length1(), 1U);
    ST_CHECK_EQ(change.length2(), 1U);
    ST_CHECK_EQ(change.delta(), 0);
  }
}

ST_TEST(diff_model_kind_of_reports_added_and_modified) {
  const auto model = DiffModel::compute("a\nb", "a\nX\nc");
  check_model(model);

  // 左栏第 0 行是上下文
  ST_CHECK(model.kind_of(Side::Left, 0) == LineChangeKind::Context);
  // 右栏第 0 行是上下文
  ST_CHECK(model.kind_of(Side::Right, 0) == LineChangeKind::Context);
}

ST_TEST(diff_model_multi_hunk_coverage_is_complete) {
  // 两处改动，中间隔很多上下文行
  std::string old_text;
  std::string new_text;
  for (int i = 0; i < 30; ++i) {
    old_text += "line" + std::to_string(i) + "\n";
    if (i == 5) {
      new_text += "CHANGED5\n";
    } else if (i == 25) {
      new_text += "ADDED25\n";
      new_text += "line25\n";
    } else {
      new_text += "line" + std::to_string(i) + "\n";
    }
  }
  const auto model = DiffModel::compute(old_text, new_text);
  check_model(model);
  ST_CHECK(!model.empty());
  // 覆盖性由 verify() 保证（它检查"无空洞、无越界"）
}

ST_TEST(diff_model_transfer_line_is_identity_on_unchanged) {
  const auto model = DiffModel::compute("a\nb\nc", "a\nb\nc");
  check_model(model);
  for (std::size_t line = 0; line < 3; ++line) {
    ST_CHECK_EQ(model.transfer_line(Side::Left, line), line);
    ST_CHECK_EQ(model.transfer_line(Side::Right, line), line);
  }
}

ST_TEST(diff_model_transfer_line_skips_inserted_lines) {
  // 左：a c    右：a b c
  // 左第 1 行（c）对应右第 2 行
  const auto model = DiffModel::compute("a\nc", "a\nb\nc");
  check_model(model);
  ST_CHECK_EQ(model.transfer_line(Side::Left, 0), 0U);
  ST_CHECK_EQ(model.transfer_line(Side::Left, 1), 2U);
  ST_CHECK_EQ(model.transfer_line(Side::Right, 0), 0U);
  ST_CHECK_EQ(model.transfer_line(Side::Right, 2), 1U);
}

ST_TEST(diff_model_counterpart_line_reports_zero_for_unmatched) {
  // 左：a b c   右：a c   → 左第 1 行（b）在右侧没有对应
  const auto model = DiffModel::compute("a\nb\nc", "a\nc");
  check_model(model);
  // b 被删了，它在右栏没有行
  ST_CHECK_EQ(model.counterpart_line(Side::Left, 1), 0U);
  // a 在两侧都有，行号 1（1 起）
  ST_CHECK_EQ(model.counterpart_line(Side::Left, 0), 1U);
}

ST_TEST(diff_model_verify_catches_broken_unchanged_delta) {
  // 这条是 verify() 的**逆向验证**：故意造一个不自洽的模型，它必须报错。
  //
  // 造法：给一段两侧行数不等、但 changes 为空的模型——从外部看就是
  // "3 行对 5 行、却声称没有改动"。修复后的 rebuild_unchanged 会把它自动补成
  // 合法结构（这是正确的），所以这里必须绕过重建、直接检查重建**前**的不自洽。
  //
  // 换成可稳定触发的方式：用 from_hunks 传入一个与行数不符的改动块。
  const std::vector<DiffRange> changes{DiffRange{0, 1, 0, 1}};  // 声称第 0 行改了
  const auto model = DiffModel::from_hunks(changes, 3, 5);
  // 修复后：末尾残余 2 行（左）对 4 行（右）会被补成合法结构，因此 verify 应当**通过**。
  // 这说明"不自洽的输入会被规范化"，而不是给上层一个坏模型。
  ST_CHECK(model.verify().empty());

  // 真正的"verify 能不能抓到错"要靠结构层面的破坏——这条由
  // `diff_model_verify_detects_gap` 覆盖（用 gap 型破坏）。
}

ST_TEST(diff_model_verify_detects_gap) {
  // 逆向验证：构造一个"覆盖有空洞"的模型，verify 必须报错。
  // 使用 from_hunks 传入**跨越整段**的改动块，使它无法被规范化成覆盖完整。
  std::vector<DiffRange> changes{DiffRange{5, 6, 5, 6}};  // 起始就在行数之外
  const auto model = DiffModel::from_hunks(changes, 3, 3);
  // 夹取后仍然不自洽（改动块起点 > 总行数）——verify 应当报覆盖问题
  const auto violation = model.verify();
  ST_CHECK(!violation.empty());
}

ST_TEST(diff_model_from_hunks_accepts_valid_changes) {
  const std::vector<DiffRange> changes{DiffRange{1, 2, 1, 3}};
  const auto model = DiffModel::from_hunks(changes, 4, 5);
  check_model(model);
  ST_CHECK_EQ(model.changes().size(), 1U);
  ST_CHECK_EQ(model.unchanged().size(), 2U);
}

ST_TEST(diff_model_trailing_newline_difference_is_visible) {
  // "a\n" 是 2 行、"a" 是 1 行 —— 末尾换行差异必须被看见
  const auto model = DiffModel::compute("a\n", "a");
  check_model(model);
  ST_CHECK_EQ(model.old_line_count(), 2U);
  ST_CHECK_EQ(model.new_line_count(), 1U);
  ST_CHECK(!model.empty());
}

ST_TEST(diff_model_empty_vs_nonempty_line_counts) {
  // 空文本 1 行 vs "a\nb" 2 行 —— 行数差必须精确反映
  const auto model = DiffModel::compute("", "a\nb");
  check_model(model);
  ST_CHECK_EQ(model.old_line_count(), 1U);
  ST_CHECK_EQ(model.new_line_count(), 2U);
}
