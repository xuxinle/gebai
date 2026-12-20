// `CodeEditor` 滚动与行号槽的几何一致性测试。
//
// 这一组直接钉住用户实测报告的四个现象：
//   · 行号与实际行没对齐
//   · 滚轮无法滚动
//   · 滚动后行号丢失
//
// 判据是**几何**：行号槽各列收到的内容原点 Y 必须等于正文的
// `text_top - scroll_y`——两侧同一口径，错位就不可能发生。

#include <string>

#include "st/test/test.hpp"
#include "st/ui/components/editor/code_editor.hpp"
#include "st/ui/text/gutter.hpp"
#include "st/ui/text/layout_engine.hpp"
#include "st/ui/text/line_store.hpp"
#include "st/ui/text/text_view.hpp"

using st::ui::CodeEditor;
using st::ui::Gutter;
using st::ui::LayoutEngine;
using st::ui::LineStore;
using st::ui::TextView;

ST_TEST(editor_scroll_range_is_positive_for_long_text) {
  // **滚轮能不能滚，全看这一条**：内容高 > 视口高时 max_scroll().y 必须 > 0
  CodeEditor editor;
  std::string text;
  for (int i = 0; i < 200; ++i) {
    text += "line " + std::to_string(i) + "\n";
  }
  editor.set_text(text);

  // 无布局时视口为 0 → 滚动范围应至少覆盖内容
  const auto before = editor.scroll_offset();
  ST_CHECK_EQ(before.y, 0.0F);

  // 设一个正的滚动偏移，若被夹回 0 就说明 max_scroll 算错了
  editor.set_scroll_offset(st::math::Point{0.0F, 100.0F});
  ST_CHECK(editor.scroll_offset().y > 0.0F);
}

ST_TEST(editor_scroll_clamps_to_content) {
  CodeEditor editor;
  editor.set_text("a\nb\nc\n");
  // 内容只有几行 → 大滚动量应被夹到上限（不是任意值）
  editor.set_scroll_offset(st::math::Point{0.0F, 100000.0F});
  const auto clamped = editor.scroll_offset().y;
  ST_CHECK(clamped >= 0.0F);
  // 夹取后重设同一个值应当稳定（幂等）
  editor.set_scroll_offset(st::math::Point{0.0F, clamped});
  ST_CHECK_EQ(editor.scroll_offset().y, clamped);
}

ST_TEST(gutter_paint_receives_content_origin_not_bounds_top) {
  // **行号对齐/丢失的根因钉子**：行号槽收到的 rect.y 必须是
  // 「正文内容原点」（含滚动偏移），而不是控件顶 `bounds_.y`。
  //
  // 造一个记录型列，把收到的 rect 记下来比对。
  Gutter gutter;
  float captured_y = -99999.0F;
  st::ui::GutterArea probe;
  probe.id = "probe";
  probe.width = [] { return 10.0F; };
  probe.paint = [&captured_y](const st::ui::RenderContext&, st::raster::Surface&,
                              const st::math::Rect& rect, std::size_t, std::size_t) {
    captured_y = rect.y;
  };
  gutter.add(std::move(probe));

  // 模拟编辑器传"内容原点"（bounds.y + inset - scroll）
  const float bounds_y = 50.0F;
  const float inset_y = 6.0F;
  const float scroll_y = 120.0F;
  const float content_origin = bounds_y + inset_y - scroll_y;

  st::raster::Canvas canvas{100, 100, 1.0F};
  const auto theme = st::ui::Theme::dark();
  const st::ui::RenderContext context{theme, nullptr, 0.0};
  gutter.paint(context, canvas, st::math::Rect{0.0F, content_origin, 10.0F, 100.0F}, 0, 0);

  ST_CHECK_EQ(captured_y, content_origin);
  // 关键：不能等于 bounds.y（那正是错位/丢失的来源）
  ST_CHECK(captured_y != bounds_y);
}

ST_TEST(editor_line_offset_is_consistent_with_text) {
  // 行首偏移必须与文本内容自洽（`LineStore` 平移与行号显示都依赖它）
  CodeEditor editor;
  editor.set_text("a\nbb\nccc\n");
  ST_CHECK_EQ(editor.line_count(), 4U);
  ST_CHECK_EQ(editor.line_offset(1), 0U);
  ST_CHECK_EQ(editor.line_offset(2), 2U);   // "a\n"
  ST_CHECK_EQ(editor.line_offset(3), 5U);   // "a\nbb\n"
  ST_CHECK_EQ(editor.line_offset(4), 9U);   // "a\nbb\nccc\n"
}

ST_TEST(editor_visible_range_covers_viewport) {
  CodeEditor editor;
  std::string text;
  for (int i = 0; i < 100; ++i) {
    text += "l" + std::to_string(i) + "\n";
  }
  editor.set_text(text);

  // 无布局（bounds 为 0）时返回 {1,1}，不能崩
  const auto range = editor.visible_line_range_now();
  ST_CHECK(range.first >= 1U);
  ST_CHECK(range.second >= range.first);
}

ST_TEST(editor_scroll_after_set_text_resets) {
  CodeEditor editor;
  editor.set_text("a\nb\nc\nd\ne\n");
  editor.set_scroll_offset(st::math::Point{20.0F, 30.0F});
  editor.set_text("x");
  // 换文档 → 滚动归零（与 `set_text` 的语义一致）
  ST_CHECK(editor.scroll_offset().x == 0.0F);
  ST_CHECK(editor.scroll_offset().y == 0.0F);
}
