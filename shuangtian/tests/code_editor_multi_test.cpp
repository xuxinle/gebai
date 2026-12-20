// 多光标集成测试：同步编辑的正确性。
//
// 全部价值压在「从后往前执行」这一条上——顺序错了，前面的插入会把后面的偏移顶掉，
// 而这个错在单光标下完全看不出来。所以这里用"插入后文本必须精确等于预期"来钉。

#include <string>
#include <vector>

#include "st/test/test.hpp"
#include "st/ui/components/editor/code_editor.hpp"
#include "st/ui/text/caret_model.hpp"

using st::ui::CaretModel;
using st::ui::CaretState;
using st::ui::CodeEditor;

ST_TEST(editor_multi_starts_single) {
  CodeEditor editor;
  editor.set_text("hello world");
  ST_CHECK_EQ(editor.caret_count(), 1U);
  ST_CHECK(!editor.has_multiple_carets());
}

ST_TEST(editor_multi_add_caret) {
  CodeEditor editor;
  editor.set_text("aaa bbb ccc");
  editor.set_cursor_index(0);

  ST_CHECK(editor.add_caret(4));
  ST_CHECK_EQ(editor.caret_count(), 2U);
  ST_CHECK(editor.has_multiple_carets());
  ST_CHECK(editor.carets().verify(editor.text().size()).empty());
}

ST_TEST(editor_multi_add_same_position_rejected) {
  CodeEditor editor;
  editor.set_text("abc");
  editor.set_cursor_index(1);
  // 同一位置加光标没有意义（插入会执行两遍）
  ST_CHECK(!editor.add_caret(1));
  ST_CHECK_EQ(editor.caret_count(), 1U);
}

ST_TEST(editor_multi_insert_at_every_caret) {
  // **核心用例**：三个光标各插入一个字符，顺序必须从后往前
  CodeEditor editor;
  editor.set_text("aaa");
  editor.set_cursor_index(1);   // 在 a|aa
  editor.add_caret(2);          // aa|a
  editor.add_caret(3);          // aaa|
  ST_CHECK_EQ(editor.caret_count(), 3U);

  ST_CHECK(editor.insert_text_multi("X"));

  // 每个光标处插入一个 X
  ST_CHECK_EQ(editor.text(), std::string{"aXaXaX"});
  ST_CHECK_EQ(editor.caret_count(), 3U);
  ST_CHECK(editor.carets().verify(editor.text().size()).empty());
}

ST_TEST(editor_multi_insert_keeps_caret_after_inserted_text) {
  CodeEditor editor;
  editor.set_text("ab");
  editor.set_cursor_index(0);
  editor.add_caret(2);

  (void)editor.insert_text_multi("Z");
  ST_CHECK_EQ(editor.text(), std::string{"ZabZ"});   // 长度 4

  // 光标落在各自插入内容之后：位置 1 与 4（文本末尾）
  const auto& carets = editor.carets().all();
  ST_CHECK_EQ(carets.size(), 2U);
  ST_CHECK_EQ(carets[0].caret, 1U);
  ST_CHECK_EQ(carets[1].caret, 4U);
}

ST_TEST(editor_multi_insert_replaces_selections) {
  CodeEditor editor;
  editor.set_text("aaa bbb ccc");
  // 光标 1：选中 "aaa"；光标 2：选中 "ccc"
  editor.set_selection(0, 3);
  editor.add_caret(8);
  editor.set_carets({CaretState{3, 0}, CaretState{11, 8}}, 0);
  ST_CHECK_EQ(editor.caret_count(), 2U);

  (void)editor.insert_text_multi("Z");
  ST_CHECK_EQ(editor.text(), std::string{"Z bbb Z"});
}

ST_TEST(editor_multi_backspace_deletes_at_every_caret) {
  CodeEditor editor;
  editor.set_text("XXYY");
  // 光标在 1 和 3（各在一个 X/Y 之后）
  editor.set_carets({CaretState{1, 1}, CaretState{3, 3}}, 0);
  ST_CHECK_EQ(editor.caret_count(), 2U);

  ST_CHECK(editor.erase_backward_multi());

  // 各删掉前面一个字符：X 与 Y 各去一个
  ST_CHECK_EQ(editor.text(), std::string{"XY"});
  ST_CHECK(editor.carets().verify(editor.text().size()).empty());
}

ST_TEST(editor_multi_select_all_occurrences) {
  CodeEditor editor;
  editor.set_text("foo bar foo baz foo");
  editor.set_cursor_index(0);
  editor.set_selection(0, 3);   // 选中第一个 "foo"

  const auto added = editor.select_all_occurrences();
  ST_CHECK_EQ(added, 2U);        // 另外两处
  ST_CHECK_EQ(editor.caret_count(), 3U);
  ST_CHECK(editor.carets().verify(editor.text().size()).empty());
}

ST_TEST(editor_multi_select_all_occurrences_from_word) {
  CodeEditor editor;
  editor.set_text("x = 1; y = 2;");
  editor.set_cursor_index(0);   // 光标在 "x" 上，无选区

  const auto added = editor.select_all_occurrences();
  // "x" 出现在 "x" 与 ";" 后的 "y" 里没有 x...实际只有 1 处 "x" 独立出现
  // 但 find 是字面匹配，所以 "x" 也匹配不到别处 → added = 0
  ST_CHECK_EQ(added, 0U);
  (void)editor;
}

ST_TEST(editor_multi_remove_caret_keeps_one) {
  CodeEditor editor;
  editor.set_text("abcdef");
  editor.set_cursor_index(0);
  editor.add_caret(3);
  ST_CHECK_EQ(editor.caret_count(), 2U);

  ST_CHECK(editor.remove_caret(0));
  ST_CHECK_EQ(editor.caret_count(), 1U);
  ST_CHECK(!editor.remove_caret(0));   // 只剩一个时拒绝
}

ST_TEST(editor_multi_escape_collapses_to_primary) {
  CodeEditor editor;
  editor.set_text("abcdef");
  editor.set_cursor_index(0);
  editor.add_caret(3);
  editor.add_caret(5);
  ST_CHECK_EQ(editor.caret_count(), 3U);

  editor.remove_secondary_carets();
  ST_CHECK_EQ(editor.caret_count(), 1U);
  ST_CHECK(editor.carets().verify(editor.text().size()).empty());
}

ST_TEST(editor_multi_single_caret_insert_unchanged) {
  // 单光标时 `insert_text_multi` 必须与 `insert_text` 完全一致
  CodeEditor a;
  a.set_text("abc");
  a.set_cursor_index(1);
  a.insert_text("Z");

  CodeEditor b;
  b.set_text("abc");
  b.set_cursor_index(1);
  (void)b.insert_text_multi("Z");

  ST_CHECK_EQ(a.text(), b.text());
  ST_CHECK_EQ(a.text(), std::string{"aZbc"});
  ST_CHECK_EQ(a.cursor_index(), b.cursor_index());
}

ST_TEST(editor_multi_overlapping_selections_merge) {
  CodeEditor editor;
  editor.set_text("abcdefghij");
  // 两段重叠选区 → 合并成一段（否则插入会执行两遍、重复插入）
  editor.set_carets({CaretState{5, 2}, CaretState{8, 4}}, 0);

  ST_CHECK_EQ(editor.caret_count(), 1U);
  const auto [begin, end] = editor.selection();
  ST_CHECK_EQ(begin, 2U);
  ST_CHECK_EQ(end, 8U);
}

ST_TEST(editor_multi_insert_after_delete_stays_valid) {
  CodeEditor editor;
  editor.set_text("0123456789");
  editor.set_carets({CaretState{2, 2}, CaretState{5, 5}, CaretState{8, 8}}, 0);

  (void)editor.insert_text_multi("-");
  ST_CHECK_EQ(editor.text(), std::string{"01-234-567-89"});
  ST_CHECK(editor.carets().verify(editor.text().size()).empty());
}
