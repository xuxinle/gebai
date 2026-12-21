// `DiffView` 的行为钉子：**没有填充行**。
//
// 这一组用例直接对应重写前的 8 个实测缺陷。关键判据是：
//   两侧编辑器里装的文本**必须逐字节等于各自的真实内容**。
// 只要这一条成立，"撤销后缺行变空行 / 凭空多一行 / 点了打不进字"这类
// 缺陷从架构上就不可能发生。

#include <string>

#include "st/test/test.hpp"
#include "st/ui/components/editor/diff_view.hpp"
#include "st/ui/text/diff_model.hpp"

using st::ui::DiffModel;
using st::ui::DiffView;
using st::ui::Side;

ST_TEST(diff_view_texts_are_real_content_no_filler) {
  // **本组最重要的一条**：编辑器文本 = 真实内容，一个字符都不多。
  DiffView view;
  view.set_texts("a\nb\nc", "a\nc");

  ST_CHECK_EQ(view.old_text(), std::string{"a\nb\nc"});
  ST_CHECK_EQ(view.new_text(), std::string{"a\nc"});
  // 行数也必须是真实行数（3 / 2），而不是对齐后的行数
  ST_CHECK_EQ(view.editor(Side::Left)->line_count(), 3U);
  ST_CHECK_EQ(view.editor(Side::Right)->line_count(), 2U);
}

ST_TEST(diff_view_one_side_empty_shows_one_line) {
  // 缺陷 #6 的镜像：左 1 行 / 右空 → 不能凭空多行
  DiffView view;
  view.set_texts("1", "");

  ST_CHECK_EQ(view.old_text(), std::string{"1"});
  ST_CHECK_EQ(view.new_text(), std::string{});
  ST_CHECK_EQ(view.editor(Side::Left)->line_count(), 1U);
  ST_CHECK_EQ(view.editor(Side::Right)->line_count(), 1U);   // 空文本 = 1 个空行
}

ST_TEST(diff_view_both_sides_editable) {
  // 缺陷 #5 / #7 的镜像：两侧都**没有不可编辑的行**
  DiffView view;
  view.set_texts("a", "");

  auto* left = view.editor(Side::Left);
  auto* right = view.editor(Side::Right);
  ST_REQUIRE(left != nullptr);
  ST_REQUIRE(right != nullptr);

  // 右栏那个空行必须能输入（重写前它是"填充行"，打不进字）
  right->set_cursor_index(0);
  right->insert_text("X");
  ST_CHECK_EQ(right->text(), std::string{"X"});

  // 左栏也能输入
  left->set_cursor_index(1);
  left->insert_text("Y");
  ST_CHECK_EQ(left->text(), std::string{"aY"});
}

ST_TEST(diff_view_line_counts_match_model) {
  // 缺陷 #2 的镜像：行号项数必须等于各自行数（不是对侧行数）
  DiffView view;
  view.set_texts("1\n2\n3\n4\n5\n6\n7", "1\n2\n3\n4\n5\n6\n7\n8");

  ST_CHECK_EQ(view.editor(Side::Left)->line_count(), 7U);
  ST_CHECK_EQ(view.editor(Side::Right)->line_count(), 8U);
  ST_CHECK_EQ(view.model().old_line_count(), 7U);
  ST_CHECK_EQ(view.model().new_line_count(), 8U);
  ST_CHECK(view.model().verify().empty());
}

ST_TEST(diff_view_undo_restores_exact_text) {
  // 缺陷 #3 的镜像：接受变更后撤销，文本必须逐字节回起点
  DiffView view;
  view.set_texts("A\nB\nC\nD", "A\nC\nD");

  // 接受第一块（把左栏的 B 插到右栏）
  ST_CHECK(view.change_count() > 0);
  const auto right_before = view.new_text();

  ST_CHECK(view.accept_change(0));
  ST_CHECK(view.new_text() != right_before);

  // 撤销：回起点
  ST_CHECK(view.editor(Side::Right)->undo());
  ST_CHECK_EQ(view.new_text(), right_before);
}

ST_TEST(diff_view_identical_texts_have_no_changes) {
  DiffView view;
  view.set_texts("same\ntext", "same\ntext");
  ST_CHECK_EQ(view.change_count(), 0U);
  ST_CHECK_EQ(view.additions(), 0U);
  ST_CHECK_EQ(view.deletions(), 0U);
}

ST_TEST(diff_view_additions_and_deletions_counts) {
  DiffView view;
  // 左 3 行 → 右 4 行：删 1（b）+ 加 2（X,Y 的位置）
  view.set_texts("a\nb\nc", "a\nX\nY\nc");

  // 至少有一处改动
  ST_CHECK(view.change_count() > 0);
  // 增删计数来自 model，不应为负/溢出
  ST_CHECK(view.additions() > 0);
  ST_CHECK(view.deletions() > 0);
}

ST_TEST(diff_view_navigation_clamps_at_ends) {
  DiffView view;
  view.set_texts("a\nb\nc\nd\ne", "a\nX\nc\nY\ne");

  const auto count = view.change_count();
  ST_CHECK(count >= 1U);

  // 起始在第一个改动块
  ST_CHECK_EQ(view.current_change(), 0U);
  // 向前到头 → 不再移动
  ST_CHECK(!view.goto_previous_change());

  // 向后走到底
  std::size_t steps = 0;
  while (view.goto_next_change()) {
    ++steps;
    if (steps > 100) {
      break;   // 防死循环
    }
  }
  ST_CHECK_EQ(view.current_change(), count - 1);
}

ST_TEST(diff_view_revert_change_moves_right_to_left) {
  DiffView view;
  view.set_texts("a\nc", "a\nb\nc");

  const auto left_before = view.old_text();
  ST_CHECK(view.revert_change(0));
  // 右栏的 b 被还原到左栏 → 左栏内容变了
  ST_CHECK(view.old_text() != left_before);
  ST_CHECK_EQ(view.old_text(), std::string{"a\nb\nc"});
}

ST_TEST(diff_view_marks_do_not_change_text) {
  // 行标记是**附加信息**，绝不能影响文本内容
  DiffView view;
  view.set_texts("a\nb\nc", "a\nX\nc");

  ST_CHECK_EQ(view.old_text(), std::string{"a\nb\nc"});
  ST_CHECK_EQ(view.new_text(), std::string{"a\nX\nc"});
  ST_CHECK_EQ(view.editor(Side::Left)->line_count(), 3U);
  ST_CHECK_EQ(view.editor(Side::Right)->line_count(), 3U);
}

ST_TEST(diff_view_multi_line_change) {
  DiffView view;
  view.set_texts("1\n2\n3", "1\n2\n3\n4\n5");
  ST_CHECK_EQ(view.editor(Side::Left)->line_count(), 3U);
  ST_CHECK_EQ(view.editor(Side::Right)->line_count(), 5U);
  ST_CHECK(view.model().verify().empty());
}

ST_TEST(diff_view_trailing_newline_difference) {
  DiffView view;
  view.set_texts("a\n", "a");
  ST_CHECK_EQ(view.editor(Side::Left)->line_count(), 2U);
  ST_CHECK_EQ(view.editor(Side::Right)->line_count(), 1U);
  ST_CHECK(view.change_count() > 0);
}

ST_TEST(diff_view_set_side_text_recomputes) {
  DiffView view;
  view.set_texts("a\nb", "a\nb");
  ST_CHECK_EQ(view.change_count(), 0U);

  view.set_side_text(Side::Right, "a\nX");
  ST_CHECK(view.change_count() > 0);
  ST_CHECK_EQ(view.new_text(), std::string{"a\nX"});
}

// ───────────────────────── 接受/还原的**行边界** ─────────────────────────
//
// 用户 2026-12-21 报图实测：devtools 对比页左 `1\n2` / 右 `1`，点接受后右栏变成
// `12`——新行被**追加到上一行后面**，而不是新起一行。
//
// 根因：`DiffModel` 的行区间是**半开**的（`[start,end)`、0 基），而 `start == end`
// 有**两种完全不同的含义**：
//
//   `[1,2)` = 第 1 行（1 行），要取 `[line_begin(1), line_begin(2))`——含末尾换行；
//   `[1,1)` = 第 1 行**之前插入**（0 行），插入内容得自己带换行。
//
// 旧实现只算了前者（`substr(offset(start), offset(end)-offset(start))`），于是
// 纯新增行那一侧拿到空串 ⇒ 插在文末得到 `"1" + "2"` = `"12"`。
// 纯删除行那一侧同理，而且还有个「删整行却只删了行内容 ⇒ 留个空行」的变体。

ST_TEST(diff_view_accept_new_line_does_not_join_previous_line) {
  // 左侧多出一行（纯新增）：接受后右栏应当是 `1\n2`，**不是** `12`。
  DiffView view;
  view.set_full_texts("1\n2", "1");
  view.set_both_sides_editable(true);
  ST_CHECK_EQ(view.change_count(), 1U);
  ST_CHECK(view.accept_change(0));
  ST_CHECK_EQ(view.new_text(), std::string{"1\n2"});
  // 接完两侧一致 ⇒ 差异归零
  ST_CHECK_EQ(view.change_count(), 0U);
}

ST_TEST(diff_view_accept_new_line_in_middle_keeps_following_lines) {
  // 插在**中间**（不是文末）：换行该在行尾，后面那行不能粘上来。
  DiffView view;
  view.set_full_texts("a\nb\nc", "a\nc");
  view.set_both_sides_editable(true);
  ST_CHECK(view.change_count() >= 1U);
  ST_CHECK(view.accept_change(0));
  ST_CHECK_EQ(view.new_text(), std::string{"a\nb\nc"});
  ST_CHECK_EQ(view.change_count(), 0U);
}

ST_TEST(diff_view_revert_new_line_does_not_join_previous_line) {
  // 反方向：右栏多一行，还原到左栏，左栏要新起一行而不是粘成 `12`。
  DiffView view;
  view.set_full_texts("1", "1\n2");
  view.set_both_sides_editable(true);
  ST_CHECK(view.revert_change(0));
  ST_CHECK_EQ(view.old_text(), std::string{"1\n2"});
  ST_CHECK_EQ(view.change_count(), 0U);
}

ST_TEST(diff_view_accept_deleted_line_leaves_no_blank_line) {
  // 删整行，不是“删行内容”：删完不能留一个空行（`1\n2` 删第 2 行 → `1`，不是 `1\n`）。
  DiffView view;
  view.set_full_texts("1\n2", "1");
  view.set_both_sides_editable(true);
  // 方向反过来：把右栏还原到左栏 = 删掉左栏多出的那行
  ST_CHECK(view.revert_change(0));
  ST_CHECK_EQ(view.old_text(), std::string{"1"});
  ST_CHECK_EQ(view.change_count(), 0U);
}

ST_TEST(diff_view_accept_modified_line_keeps_trailing_structure) {
  // 既有改动（不是纯增删）：行数与末尾结构都不该动。
  DiffView view;
  view.set_full_texts("a\nB\nc\nd", "a\nb\nc\nd");
  view.set_both_sides_editable(true);
  ST_CHECK(view.accept_change(0));
  ST_CHECK_EQ(view.new_text(), std::string{"a\nB\nc\nd"});
  ST_CHECK_EQ(view.change_count(), 0U);
  ST_CHECK_EQ(view.editor(Side::Right)->line_count(), 4U);
}

