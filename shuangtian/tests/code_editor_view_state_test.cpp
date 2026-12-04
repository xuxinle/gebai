/// `CodeEditor` 视图状态快照：切标签时"看到哪儿、能撤回什么"必须保住。
///
/// 起因（2026-12-04 实测）：多标签切换走 `set_text(buffer.text)`，而按设计它清
/// `cursor_`/`scroll_x/y_`/`undo_stack_`/`redo_stack_`。用户在第 800 行改了几处、
/// 撤销栈里有 10 步，切去另一个文件再切回来就**回到第 1 行、历史全没**。
///
/// 这不是性能问题（字形缓存跨文档共享，重灌后滚回仍是 0 字栅格化），
/// 纯粹是**状态没地方存**。`ViewState` 就是那个地方。
///
/// 这两条用例钉住的是**语义**（存了什么、恢复成什么），不是 UI 交互——
/// 切标签的接线（`activate` / `build` 里调它们）由 gbcode 侧保证。

#include "st/test/test.hpp"

#include <memory>
#include <string>

#include "st/core/log.hpp"
#include "st/text/text.hpp"
#include "st/ui/components/code_editor.hpp"

namespace {

using st::ui::CodeEditor;

/// 编辑器要一个 `TextPort` 才能排版；本用例只验证**状态存取**（不读几何），
/// 所以给一个够用的最小实现即可。
class StubPort final : public st::ui::TextPort {
 public:
  [[nodiscard]] auto measure(std::string_view utf8, float size) const -> st::math::Size override {
    return st::math::Size{static_cast<float>(utf8.size()) * size * 0.6f, size * 1.4f};
  }
  [[nodiscard]] auto measure_width(std::string_view utf8, float size,
                                   st::text::FontRole = st::text::FontRole::Proportional) const
      -> float override {
    return static_cast<float>(utf8.size()) * size * 0.6f;
  }
  [[nodiscard]] auto line_height(float size) const -> float override { return size * 1.4f; }
  [[nodiscard]] auto ascent(float size) const -> float override { return size * 1.1f; }
  [[nodiscard]] auto descent(float size) const -> float override { return size * 0.3f; }
  void draw(st::raster::Surface&, std::string_view, st::math::Point, float, st::math::Color,
            st::text::FontRole = st::text::FontRole::Proportional, float = 0.0f, bool = false,
            st::ui::TextDrawOptions = st::ui::TextDrawOptions{}) const override {}
  [[nodiscard]] auto ellipsize(std::string_view utf8, float, float) const
      -> std::string override {
    return std::string(utf8);
  }
};

}  // namespace

ST_TEST(code_editor_view_state_keeps_cursor_and_scroll) {
  CodeEditor editor;
  editor.set_text("line1\nline2\nline3\nline4\nline5\n");
  editor.set_cursor_index(12);
  editor.set_scroll_offset(0.0f, 40.0f);

  const CodeEditor::ViewState state = editor.capture_view_state();
  ST_CHECK_EQ(state.cursor, std::size_t{12});
  ST_CHECK_EQ(state.scroll_y, 40.0f);

  // 换一份文档：按设计把光标与滚动归零
  editor.set_text("other\n");
  ST_CHECK_EQ(editor.cursor_index(), std::size_t{0});

  // 恢复（真实流程里文本会先被灌回原内容；`restore_view_state` 不碰文本，
  // 只按字节偏移恢复视图——所以这里也先把文本灌回来）
  editor.set_text("line1\nline2\nline3\nline4\nline5\n");
  editor.restore_view_state(state);
  ST_CHECK_EQ(editor.cursor_index(), std::size_t{12});
}

ST_TEST(code_editor_view_state_keeps_undo_history) {
  // 这是本轮修的核心：**撤销历史能跨"换文档"保住**。
  //
  // 旧实现只存 `scroll_y` + `cursor_index` 两个标量，撤销栈被 `set_text` 清掉后
  // 无从恢复——用户切走再切回，改动就撤不回来了。
  CodeEditor editor;
  editor.set_text("alpha\nbeta\n");
  ST_CHECK(!editor.can_undo());

  // 造一条撤销历史：在末尾插一个字（`insert` 走 `notify_change`，会压栈）
  editor.insert_text("X");
  ST_CHECK(editor.can_undo());
  const std::string edited = editor.text();
  ST_CHECK(edited != std::string("alpha\nbeta\n"));

  const CodeEditor::ViewState state = editor.capture_view_state();
  ST_CHECK(!state.undo.empty());

  // 换一份文档（撤销栈被清）
  editor.set_text("other\n");
  ST_CHECK(!editor.can_undo());

  // 灌回原文并恢复状态 ⇒ 撤销栈回来，且**真的能撤销**
  editor.set_text(edited);
  editor.restore_view_state(state);
  ST_CHECK(editor.can_undo());
  ST_CHECK(editor.undo());
  ST_CHECK_EQ(editor.text(), std::string("alpha\nbeta\n"));
}

ST_TEST(code_editor_view_state_clamps_cursor_to_text) {
  // 恢复时若文本比存的时候短（比如另一份文件被外部截断），光标不能越界——
  // 越界的光标会让后续 `insert` 写进 `std::string` 的未定义区域。
  CodeEditor editor;
  editor.set_text("a long enough text\nline2\n");
  editor.set_cursor_index(15);
  const CodeEditor::ViewState state = editor.capture_view_state();

  editor.set_text("short\n");
  editor.restore_view_state(state);   // 存的光标 15 > 新文本长度
  ST_CHECK(editor.cursor_index() <= editor.text().size());
}
