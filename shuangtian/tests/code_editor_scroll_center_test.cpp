// **跳转滚动必须真的把目标行放到视口中线**。
//
// 守的真实缺陷（2026-12-18）：`goto_hunk` 调 `scroll_to_line`，而它直接写
// `scroll_.y` —— 数据变了、画面一帧没动。实测：`get scroll_y` 回读 51592，
// 截图仍是第 1-29 行；用户看到的因此是"点了箭头没反应"。
//
// 根因是 `Element::record_damage()` 在 `paint_margin_hint < 0` 时不上报整帧，
// 而事件处理器里只 `mark_dirty()` 不足以触达重绘。正确入口是 `set_scroll_offset`
// （内部 `mark_dirty` + `record_damage_rect` + `reposition_gutter_buttons`）。
//
// ⚠ 测试必须**真正布局**（measure + arrange）：否则 `bounds_.height = 0`，
// 视口高成负数，滚动算出来的全是无效数据（实测 `visible_line_count() = 1`）
// ——那样断言测的是别的东西，不是滚动。

#include <string>

#include "st/test/test.hpp"
#include "st/ui/components/editor/code_editor.hpp"
#include "st/ui/style/theme.hpp"

namespace {

auto make_text(const char* prefix, std::size_t count) -> std::string {
  std::string text;
  for (std::size_t i = 0; i < count; ++i) {
    text += prefix;
    text += std::to_string(i);
    text += '\n';
  }
  return text;
}

/// 造一个**已布局**的编辑器（600×400）。布局是前提：不 arrange 就没有视口高。
void layout_editor(st::ui::CodeEditor& editor) {
  const auto theme = st::ui::Theme::dark();
  const st::ui::RenderContext context{theme, nullptr, 0.0};
  editor.measure(context, st::ui::Constraints{600.0F, 400.0F});
  editor.arrange(context, st::math::Rect{0.0F, 0.0F, 600.0F, 400.0F});
}

}  // namespace

// 居中滚动：目标行落在视口垂直中部，而不是贴到底边。
ST_TEST(code_editor_scroll_to_line_centered_puts_line_in_middle) {
  st::ui::CodeEditor editor;
  editor.set_text(make_text("LINE_", 2000));
  layout_editor(editor);

  const float line_height = editor.line_height();
  ST_CHECK(line_height > 0.0F);
  const std::size_t visible = editor.visible_line_count();
  ST_CHECK(visible > 5U);   // 布局真的生效了（未布局时是 1）

  const std::size_t target_line = 1000;
  editor.scroll_to_line_centered(target_line);

  // 目标行顶部在内容坐标系里的位置
  const float line_y = static_cast<float>(target_line - 1) * line_height;
  const float offset_in_view = line_y - editor.scroll_y();
  const float viewport = static_cast<float>(visible) * line_height;

  // 判据：目标行落在视口中间 1/2 区间内（排除"贴顶/贴底"）。
  // 最小滚动会把它压到接近 viewport 处，所以这条能真正区分两种行为。
  ST_CHECK(offset_in_view > viewport * 0.25F);
  ST_CHECK(offset_in_view < viewport * 0.75F);
}

// 反向判据：最小滚动对**已可见**的行不该动滚动位置。
// 守住"跟随光标"的语义不被居中滚动污染（否则每敲一个字画面都会跳）。
ST_TEST(code_editor_scroll_to_line_keeps_visible_line_still) {
  st::ui::CodeEditor editor;
  editor.set_text(make_text("LINE_", 2000));
  layout_editor(editor);
  ST_CHECK(editor.line_height() > 0.0F);
  ST_CHECK(editor.visible_line_count() > 5U);

  editor.scroll_to_line_centered(1000);
  const float after_center = editor.scroll_y();

  // 1000 行此刻在视口中部，属于"已可见" ⇒ 最小滚动不该改变滚动位置
  editor.scroll_to_line(1002);
  ST_CHECK(editor.scroll_y() == after_center);
}
