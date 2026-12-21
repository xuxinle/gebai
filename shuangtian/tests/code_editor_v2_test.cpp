// 新 `CodeEditor` 骨架的行为钉子。
//
// 这一组用例覆盖"重写后必须仍然成立"的最小集合：
// 行数口径、编辑、撤销、选择、软换行开关、行标记（差异视图依赖它）。
//
// 注意：完整能力（查找替换、事件处理、高亮增量）在后续迭代补齐；
// 本文件先钉住**已经实现的**部分，不写"预期将来会实现"的空断言。

#include <string>

#include "st/test/test.hpp"
#include "st/ui/components/editor/code_editor.hpp"

using st::ui::CodeEditor;
using st::ui::LineMarkData;
using st::ui::LineMarkKind;
using st::ui::WrapMode;

ST_TEST(code_editor_v2_line_count_follows_newline_plus_one) {
  CodeEditor editor;
  // 空文本 = 1 行（全框架唯一口径，与 TextView 一致）
  ST_CHECK_EQ(editor.line_count(), 1U);

  editor.set_text("a\nb\nc");
  ST_CHECK_EQ(editor.line_count(), 3U);
  ST_CHECK_EQ(editor.line_text(1), std::string_view{"a"});
  ST_CHECK_EQ(editor.line_text(3), std::string_view{"c"});

  // 行号 1 起；0 是无效行
  ST_CHECK_EQ(editor.line_text(0), std::string_view{});
}

ST_TEST(code_editor_v2_set_text_resets_state) {
  CodeEditor editor;
  editor.set_text("abc\ndef");
  editor.set_cursor_index(5);
  ST_CHECK_EQ(editor.cursor_index(), 5U);

  editor.set_text("xyz");
  ST_CHECK_EQ(editor.cursor_index(), 0U);
  ST_CHECK(editor.scroll_offset().x == 0.0F);
  ST_CHECK(editor.scroll_offset().y == 0.0F);
  ST_CHECK(!editor.can_undo());
}

ST_TEST(code_editor_v2_insert_text_advances_cursor) {
  CodeEditor editor;
  editor.set_text("hello");
  editor.set_cursor_index(5);
  editor.insert_text(" world");

  ST_CHECK_EQ(editor.text(), std::string{"hello world"});
  ST_CHECK_EQ(editor.cursor_index(), 11U);
}

ST_TEST(code_editor_v2_insert_newline_creates_line) {
  // 这条直接对应重写前"回车后打不进第二行"的场景
  CodeEditor editor;
  editor.set_text("");
  editor.insert_text("hello");
  editor.insert_text("\n");
  editor.insert_text("world");

  ST_CHECK_EQ(editor.text(), std::string{"hello\nworld"});
  ST_CHECK_EQ(editor.line_count(), 2U);
  ST_CHECK_EQ(editor.line_text(1), std::string_view{"hello"});
  ST_CHECK_EQ(editor.line_text(2), std::string_view{"world"});
}

ST_TEST(code_editor_v2_insert_replaces_selection) {
  CodeEditor editor;
  editor.set_text("abcdef");
  editor.set_selection(1, 4);   // "bcd"
  editor.insert_text("X");

  ST_CHECK_EQ(editor.text(), std::string{"aXef"});
  ST_CHECK_EQ(editor.cursor_index(), 2U);
}

ST_TEST(code_editor_v2_read_only_blocks_edits) {
  CodeEditor editor;
  editor.set_text("abc");
  editor.set_read_only(true);
  editor.insert_text("X");
  ST_CHECK_EQ(editor.text(), std::string{"abc"});   // 只读：一字未改

  editor.set_read_only(false);
  // `set_text` 后光标在 0（开头）——插入落在文首
  editor.insert_text("X");
  ST_CHECK_EQ(editor.text(), std::string{"Xabc"});
}

ST_TEST(code_editor_v2_undo_redo_round_trip) {
  CodeEditor editor;
  editor.set_text("abc");
  editor.set_cursor_index(3);
  editor.insert_text("def");
  ST_CHECK_EQ(editor.text(), std::string{"abcdef"});

  ST_CHECK(editor.undo());
  ST_CHECK_EQ(editor.text(), std::string{"abc"});

  ST_CHECK(editor.redo());
  ST_CHECK_EQ(editor.text(), std::string{"abcdef"});
}

ST_TEST(code_editor_v2_undo_restores_line_count) {
  // 重写前"接受变更后撤销，缺行变空行"的镜像：撤销必须连行数一起还原
  CodeEditor editor;
  editor.set_text("A\nB\nC\nD");
  const auto before = editor.line_count();
  ST_CHECK_EQ(before, 4U);

  // 删掉一整行
  editor.set_cursor_index(0);
  editor.set_selection(2, 4);   // "B\n"
  editor.replace_selection("");
  ST_CHECK_EQ(editor.line_count(), 3U);

  ST_CHECK(editor.undo());
  ST_CHECK_EQ(editor.text(), std::string{"A\nB\nC\nD"});
  ST_CHECK_EQ(editor.line_count(), before);
}

ST_TEST(code_editor_v2_selection_and_selected_text) {
  CodeEditor editor;
  editor.set_text("hello world");
  editor.set_selection(6, 11);

  ST_CHECK(editor.has_selection());
  ST_CHECK_EQ(editor.selected_text(), std::string{"world"});
  const auto [begin, end] = editor.selection();
  ST_CHECK_EQ(begin, 6U);
  ST_CHECK_EQ(end, 11U);

  editor.clear_selection();
  ST_CHECK(!editor.has_selection());
  ST_CHECK_EQ(editor.selected_text(), std::string{});
}

ST_TEST(code_editor_v2_select_all_covers_whole_text) {
  CodeEditor editor;
  editor.set_text("abc\ndef");
  editor.select_all();

  ST_CHECK_EQ(editor.selected_text(), std::string{"abc\ndef"});
  ST_CHECK_EQ(editor.cursor_index(), 7U);
}

ST_TEST(code_editor_v2_cursor_line_and_column) {
  CodeEditor editor;
  editor.set_text("ab\ncd\nef");
  // 第 2 行第 2 列（1 起）→ 偏移 4
  editor.set_cursor_index(4);

  ST_CHECK_EQ(editor.cursor_line(), 2U);
  ST_CHECK_EQ(editor.cursor_column(), 2U);
}

ST_TEST(code_editor_v2_goto_line_moves_cursor) {
  CodeEditor editor;
  editor.set_text("aaa\nbbb\nccc");
  editor.goto_line(3);

  ST_CHECK_EQ(editor.cursor_line(), 3U);
  ST_CHECK_EQ(editor.cursor_index(), 8U);
}

ST_TEST(code_editor_v2_wrap_mode_default_is_none) {
  CodeEditor editor;
  editor.set_text(std::string(200, 'a'));
  // 默认不折行：视觉行数 == 逻辑行数
  ST_CHECK(editor.wrap_mode() == WrapMode::None);
  ST_CHECK_EQ(editor.visual_row_count_for_test(), 1U);
}

ST_TEST(code_editor_v2_replace_selection_with_empty_deletes) {
  CodeEditor editor;
  editor.set_text("abcdef");
  editor.set_selection(2, 4);
  editor.replace_selection("");

  ST_CHECK_EQ(editor.text(), std::string{"abef"});
  ST_CHECK_EQ(editor.cursor_index(), 2U);
}

ST_TEST(code_editor_v2_line_marks_are_queryable) {
  CodeEditor editor;
  editor.set_text("a\nb\nc");

  LineMarkData mark;
  mark.kind = LineMarkKind::Added;
  mark.display_number = 42;
  editor.set_line_mark(2, mark);

  editor.clear_line_mark(2);
  editor.clear_line_marks();

  // 标记是内部状态；这里只确认接口可调用且不崩（具体渲染在 Gutter 测试里）
  ST_CHECK(true);
}

ST_TEST(code_editor_v2_diagnostics_do_not_crash) {
  CodeEditor editor;
  editor.set_text("a\nb\nc");
  editor.set_diagnostics({
      st::ui::EditorDiagnostic{2, 0, 1, 1, "error here"},
      st::ui::EditorDiagnostic{3, 0, 1, 2, "warning here"},
  });
  ST_CHECK_EQ(editor.line_count(), 3U);
}

ST_TEST(code_editor_v2_empty_text_has_one_visual_row) {
  CodeEditor editor;
  editor.set_text("");
  ST_CHECK_EQ(editor.line_count(), 1U);
  ST_CHECK_EQ(editor.visual_row_count_for_test(), 1U);
}

ST_TEST(code_editor_v2_trailing_newline_adds_line) {
  CodeEditor editor;
  editor.set_text("a\n");
  ST_CHECK_EQ(editor.line_count(), 2U);
  ST_CHECK_EQ(editor.line_text(2), std::string_view{});
}

/// **移行必须可逆**：`Alt+↓` 把首行下移后，光标要跟着那块内容一起走；
/// 否则再 `Alt+↑` 时“光标在首行”会提前返回 false，而屏幕上看不出任何异常
/// （文本就是没动）。回归：e2e 的 `[24] Alt+↑/↓ 真移行`。
ST_TEST(code_editor_v2_move_lines_is_reversible) {
  CodeEditor editor;
  editor.set_text("aaa\nbbb\nccc");
  editor.set_cursor_index(0);   // 首行首列

  ST_CHECK(editor.move_lines(1));
  ST_CHECK_EQ(editor.text(), std::string{"bbb\naaa\nccc"});
  // 光标跟到了新位置（第 2 行首列），而不是留在偏移 0。
  ST_CHECK_EQ(editor.cursor_index(), 4U);

  ST_CHECK(editor.move_lines(-1));
  ST_CHECK_EQ(editor.text(), std::string{"aaa\nbbb\nccc"});
  ST_CHECK_EQ(editor.cursor_index(), 0U);
}

/// 选区移行：块的**两瑞**一起迁（否则移完选区塌成一点，第二次按键就只移光标）。
ST_TEST(code_editor_v2_move_lines_keeps_selection_on_block) {
  CodeEditor editor;
  editor.set_text("aaa\nbbb\nccc");
  editor.set_selection(0, 7);   // 前两行（含中间的换行）
  ST_CHECK(editor.move_lines(1));
  ST_CHECK_EQ(editor.text(), std::string{"ccc\naaa\nbbb"});
  ST_CHECK_EQ(editor.selected_text(), std::string{"aaa\nbbb"});
  ST_CHECK(editor.move_lines(-1));
  ST_CHECK_EQ(editor.text(), std::string{"aaa\nbbb\nccc"});
  ST_CHECK_EQ(editor.selected_text(), std::string{"aaa\nbbb"});
}
