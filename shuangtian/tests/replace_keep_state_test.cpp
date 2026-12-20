// `replace_text_keep_state` / `replace_text_as_edit`：保住视图状态的不变量。
//
// 这是「七类高危缺陷」之一（`set_text` 被当成“更新文本”用 → 光标跳回行首、
// 撤销历史消失、视口回顶）。这里把它守成可断言的数字。

#include <memory>
#include <string>

#include "st/test/test.hpp"
#include "st/ui/components/editor/code_editor.hpp"

namespace {

auto make(std::string text) -> std::unique_ptr<st::ui::CodeEditor> {
  auto editor = std::make_unique<st::ui::CodeEditor>();
  editor->set_text(std::move(text));
  return editor;
}

}  // namespace

// 光标按（行, 列）保住，不跳回行首。
ST_TEST(replace_keep_state_preserves_cursor) {
  auto editor = make("aaa\nbbb\nccc\n");
  // 光标放到第 2 行第 2 列（0 基：行1 列1 → 偏移 4+1 = 5）
  editor->set_cursor_index(5);
  ST_CHECK_EQ(editor->cursor_line(), 2U);
  ST_CHECK_EQ(editor->cursor_column(), 2U);

  // 重排（内容略变，行结构不变）
  editor->replace_text_keep_state("aaa\nbXb\nccc\n");
  ST_CHECK_EQ(editor->cursor_line(), 2U);
  ST_CHECK_EQ(editor->cursor_column(), 2U);
}

// **对照**：`set_text` 会把光标打回行首（这就是不能用它的原因）
ST_TEST(set_text_resets_cursor_but_replace_does_not) {
  auto editor = make("aaa\nbbb\nccc\n");
  editor->set_cursor_index(5);
  editor->set_text("aaa\nbXb\nccc\n");
  ST_CHECK_EQ(editor->cursor_line(), 1U);   // 回到第一行

  auto editor2 = make("aaa\nbbb\nccc\n");
  editor2->set_cursor_index(5);
  editor2->replace_text_keep_state("aaa\nbXb\nccc\n");
  ST_CHECK_EQ(editor2->cursor_line(), 2U);   // 保住
}

// 前面插入行：光标位置按（行, 列）保，不崩且行号合法。
ST_TEST(replace_keep_state_follows_inserted_lines) {
  auto editor = make("aaa\nbbb\n");
  editor->set_cursor_index(5);   // 第 2 行第 2 列
  editor->replace_text_keep_state("new\naaa\nbbb\n");
  // 该 API 保“位置”不保“内容”（同 IDEA 的 `Document` 重排语义）：
  // 第 2 行现在是 `aaa`，光标仍在第 2 行第 2 列。
  ST_CHECK_EQ(editor->cursor_line(), 2U);
  ST_CHECK_EQ(editor->cursor_column(), 2U);
}

// 滚动位置保住了（不会回顶）。
ST_TEST(replace_keep_state_preserves_scroll) {
  auto editor = make("1\n2\n3\n4\n5\n6\n7\n8\n9\n10\n11\n12\n13\n14\n15\n");
  editor->set_scroll_offset(st::math::Point{0.0F, 40.0F});
  const auto before = editor->scroll_offset().y;
  editor->replace_text_keep_state("1\n2\n3\n4\n5\n6\n7\n8\n9\n10\n11\n12\n13\n14\n16\n");
  ST_CHECK_EQ(editor->scroll_offset().y, before);
}

// `as_edit` 版本可被撤销；`keep_state` 版本不进撤销栈。
ST_TEST(replace_as_edit_is_undoable) {
  auto a = make("aaa\n");
  a->replace_text_as_edit("bbb\n");
  ST_CHECK_EQ(a->text(), std::string{"bbb\n"});
  ST_CHECK(a->can_undo());   // 可撤销
  ST_CHECK(a->undo());
  ST_CHECK_EQ(a->text(), std::string{"aaa\n"});

  auto b = make("aaa\n");
  b->replace_text_keep_state("bbb\n");
  ST_CHECK_EQ(b->text(), std::string{"bbb\n"});
  ST_CHECK(!b->can_undo());   // **不进撤销栈**（宿主重排不是用户编辑）
}

// 文本没变时不动任何状态（幂等）。
ST_TEST(replace_keep_state_noop_when_unchanged) {
  auto editor = make("aaa\nbbb\n");
  editor->set_cursor_index(5);
  editor->replace_text_keep_state("aaa\nbbb\n");
  ST_CHECK_EQ(editor->cursor_index(), 5U);
}
