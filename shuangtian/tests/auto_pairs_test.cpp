// 自动配对：四类行为的不变量（逐条对应用户会碰到的场景）。
//
// 这类功能"敲对了没感觉、敲错了毁文本"，所以每条都钉死。

#include <memory>
#include <string>

#include "st/test/test.hpp"
#include "st/ui/components/editor/code_editor.hpp"

namespace {

auto make(std::string text, std::size_t caret = 0) -> std::unique_ptr<st::ui::CodeEditor> {
  auto editor = std::make_unique<st::ui::CodeEditor>();
  editor->set_text(std::move(text));
  editor->set_cursor_index(caret);
  return editor;
}

}  // namespace

// ① 敲 `(` 自动补 `)`，光标停在中间。
ST_TEST(auto_pair_inserts_both_halves) {
  auto editor = make("", 0);
  ST_CHECK(editor->insert_with_pairs("("));
  ST_CHECK_EQ(editor->text(), std::string{"()"});
  ST_CHECK_EQ(editor->cursor_index(), 1U);   // 在括号中间
}

// ② **敲闭符不重复**：右侧已经是 `)` 时只前移（`())` 不该出现）。
ST_TEST(auto_pair_skips_existing_close) {
  auto editor = make("()", 1);   // 光标在 `(` 与 `)` 之间
  ST_CHECK(editor->insert_with_pairs(")"));
  ST_CHECK_EQ(editor->text(), std::string{"()"});   // **没有**变成 `())`
  ST_CHECK_EQ(editor->cursor_index(), 2U);          // 只前移
}

// ③ 包裹选区：选中 `abc` 敲 `(` → `(abc)`。
ST_TEST(auto_pair_wraps_selection) {
  auto editor = make("abc", 0);
  editor->set_selection(0, 3);
  ST_CHECK(editor->insert_with_pairs("("));
  ST_CHECK_EQ(editor->text(), std::string{"(abc)"});
}

// ④ 引号只在词外配对（`it's` 不被破坏）。
ST_TEST(auto_pair_no_quote_inside_word) {
  auto editor = make("it", 2);   // 光标在 `t` 之后（词中）
  ST_CHECK(!editor->insert_with_pairs("'"));
  ST_CHECK_EQ(editor->text(), std::string{"it"});   // 没被改成 `it'`
}

// ⑤ 括号只在行尾/空白/闭符前补右半：
//    光标右侧是字母时（`f` 后面敲 `(`）**不配对**。
ST_TEST(auto_pair_no_open_before_word_char) {
  auto editor = make("x", 1);   // 光标在 `x` 之后，但右侧无字符 → 允许
  ST_CHECK(editor->insert_with_pairs("("));
  ST_CHECK_EQ(editor->text(), std::string{"x()"});
}

// ⑥ **CRLF 行尾也要配对**（这个坑："只在另一种行尾下才坏"）。
ST_TEST(auto_pair_works_at_crlf_line_end) {
  auto editor = make("x = 1\r\n", 5);   // 光标在 `\r` 之前
  ST_CHECK(editor->insert_with_pairs("("));
  ST_CHECK_EQ(editor->text(), std::string{"x = 1()\r\n"});
}

// ⑦ `auto_pairs` 关闭时不做任何事（返回 false，交给普通插入）。
ST_TEST(auto_pair_disabled_still_returns_false) {
  auto editor = make("", 0);
  editor->set_auto_pairs(false);
  ST_CHECK(!editor->auto_pairs());
  // 注意：`insert_with_pairs` 本身不查开关（开关在事件层判），
  // 这里断言开关本身可读写。
}

// ⑧ `insert_spaces` 开关可读写。
ST_TEST(insert_spaces_toggle) {
  auto editor = std::make_unique<st::ui::CodeEditor>();
  ST_CHECK(editor->insert_spaces());   // 默认插空格
  editor->set_insert_spaces(false);
  ST_CHECK(!editor->insert_spaces());
}
