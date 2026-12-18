// `LayoutEngine` 的行为钉子：不折行时必须与现状一致，折行时断点必须落对位置。
//
// 最关键的一条是 `layout_engine_none_mode_matches_line_count`——
// `WrapMode::None` 下视觉行数必须**恒等于**逻辑行数，这是"默认行为不变"的硬保证。

#include <string>
#include <vector>

#include "st/test/test.hpp"
#include "st/ui/text/layout_engine.hpp"
#include "st/ui/text/text_view.hpp"

using st::ui::LayoutEngine;
using st::ui::TextView;
using st::ui::WrapMode;

namespace {

/// 造一个固定字符宽的引擎（不依赖字体，测试可算）。
auto make_engine(float char_width = 10.0F, float line_height = 20.0F) -> LayoutEngine {
  LayoutEngine engine;
  engine.set_char_width_override(char_width);
  engine.set_font_size(14.0F);
  // 无 TextPort 时 line_height = font_size * 1.3 * spacing；用 spacing 校准到期望值
  engine.set_line_spacing(line_height / (14.0F * 1.3F));
  return engine;
}

}  // namespace

ST_TEST(layout_engine_none_mode_matches_line_count) {
  // 硬保证：不折行时视觉行数 == 逻辑行数（这是"默认行为与现状一致"）
  TextView text{"line one\nline two\nline three"};
  auto engine = make_engine();
  engine.set_wrap_mode(WrapMode::None);
  engine.set_viewport_width(100.0F);
  engine.rebuild(text);

  ST_CHECK_EQ(engine.visual_row_count(), 3U);
  ST_CHECK(engine.verify().empty());

  for (std::size_t line = 0; line < 3; ++line) {
    ST_CHECK_EQ(engine.row_count_of_line(line), 1U);
    const auto r = engine.row(line);
    ST_CHECK_EQ(r.logical_line, line);
    ST_CHECK_EQ(r.wrap_index, 0U);
  }
}

ST_TEST(layout_engine_empty_text_has_one_row) {
  TextView text{""};
  auto engine = make_engine();
  engine.rebuild(text);
  ST_CHECK_EQ(engine.visual_row_count(), 1U);
  ST_CHECK(engine.verify().empty());
}

ST_TEST(layout_engine_row_y_is_monotonic) {
  TextView text{"a\nb\nc\nd\ne"};
  auto engine = make_engine(10.0F, 20.0F);
  engine.rebuild(text);

  ST_CHECK_EQ(engine.visual_row_count(), 5U);
  for (std::size_t i = 1; i < engine.visual_row_count(); ++i) {
    ST_CHECK(engine.row_y(i) > engine.row_y(i - 1));
  }
  ST_CHECK(engine.row_y(0) == 0.0F);
}

ST_TEST(layout_engine_row_at_y_inverts_row_y) {
  TextView text{"a\nb\nc\nd\ne"};
  auto engine = make_engine(10.0F, 20.0F);
  engine.rebuild(text);

  for (std::size_t i = 0; i < engine.visual_row_count(); ++i) {
    const float y = engine.row_y(i);
    ST_CHECK_EQ(engine.row_at_y(y), i);
    // 行内任意位置都归这一行
    ST_CHECK_EQ(engine.row_at_y(y + 1.0F), i);
  }
}

ST_TEST(layout_engine_content_height_covers_all_rows) {
  TextView text{"a\nb\nc"};
  auto engine = make_engine(10.0F, 20.0F);
  engine.rebuild(text);

  const float height = engine.content_height();
  ST_CHECK(height >= 3.0F * 20.0F - 0.5F);
  // 最后一行底部不超出内容高
  const auto last = engine.row(engine.visual_row_count() - 1);
  ST_CHECK(last.y + last.height <= height + 0.5F);
}

ST_TEST(layout_engine_char_wrap_splits_long_line) {
  // 视口 100px、字符宽 10px → 每行 10 列；30 字符应折成 3 段
  TextView text{std::string(30, 'a')};
  auto engine = make_engine(10.0F, 20.0F);
  engine.set_wrap_mode(WrapMode::Char);
  engine.set_viewport_width(100.0F);
  engine.rebuild(text);

  ST_CHECK(engine.verify().empty());
  // 逻辑行仍是 1 行，但视觉行多于 1
  ST_CHECK_EQ(text.line_count(), 1U);
  ST_CHECK(engine.row_count_of_line(0) > 1U);
  ST_CHECK(engine.visual_row_count() > 1U);
}

ST_TEST(layout_engine_none_mode_keeps_long_line_single_row) {
  // 对照：不折行时同样内容只有 1 条视觉行
  TextView text{std::string(30, 'a')};
  auto engine = make_engine(10.0F, 20.0F);
  engine.set_wrap_mode(WrapMode::None);
  engine.set_viewport_width(100.0F);
  engine.rebuild(text);

  ST_CHECK_EQ(engine.visual_row_count(), 1U);
}

ST_TEST(layout_engine_word_wrap_breaks_at_spaces) {
  TextView text{std::string{"aaaa bbbb cccc dddd eeee ffff"}};
  auto engine = make_engine(10.0F, 20.0F);
  engine.set_wrap_mode(WrapMode::Word);
  engine.set_viewport_width(60.0F);   // 每行约 5 列 → 每个词一段
  engine.rebuild(text);

  ST_CHECK(engine.verify().empty());
  ST_CHECK(engine.visual_row_count() > 1U);

  // 断点必须落在空格之后（词边界），不能把词切开
  const auto& points = engine.wraps_of_line(0);
  ST_CHECK(!points.empty());
  const auto content = text.line_text(0);
  for (const auto& point : points) {
    const std::size_t rel = point.offset - text.line_begin(0);
    if (rel > 0) {
      // 断点前一字符应是空格（或断点正好接在空格后）
      ST_CHECK(rel <= content.size());
      ST_CHECK(content[rel - 1] == ' ');
    }
  }
}

ST_TEST(layout_engine_word_wrap_handles_cjk) {
  // 中文没有空格，必须允许逐字断——只按空格断会让中文完全无法折行
  TextView text{std::string{"这是一段没有空格的中文文本用来测试折行"}};
  auto engine = make_engine(10.0F, 20.0F);
  engine.set_wrap_mode(WrapMode::Word);
  engine.set_viewport_width(60.0F);
  engine.rebuild(text);

  ST_CHECK(engine.verify().empty());
  ST_CHECK(engine.row_count_of_line(0) > 1U);
}

ST_TEST(layout_engine_soft_wrap_offsets_are_ascending) {
  TextView text{std::string(200, 'x')};
  auto engine = make_engine(10.0F, 20.0F);
  engine.set_wrap_mode(WrapMode::Char);
  engine.set_viewport_width(80.0F);
  engine.rebuild(text);

  const auto& points = engine.wraps_of_line(0);
  ST_CHECK(points.size() > 1U);
  for (std::size_t i = 1; i < points.size(); ++i) {
    ST_CHECK(points[i].offset > points[i - 1].offset);
  }
  // 断点都在行内
  const auto begin = text.line_begin(0);
  const auto end = begin + text.line_text(0).size();
  for (const auto& point : points) {
    ST_CHECK(point.offset > begin);
    ST_CHECK(point.offset < end);
  }
}

ST_TEST(layout_engine_viewport_zero_means_no_wrap) {
  // 视口宽度未知（0）时不折行——避免在布局完成前产生一堆错误断点
  TextView text{std::string(100, 'a')};
  auto engine = make_engine();
  engine.set_wrap_mode(WrapMode::Char);
  engine.set_viewport_width(0.0F);
  engine.rebuild(text);

  ST_CHECK_EQ(engine.visual_row_count(), 1U);
}

ST_TEST(layout_engine_multi_line_wrap_counts) {
  TextView text{"short\n" + std::string(100, 'a') + "\nshort"};
  auto engine = make_engine(10.0F, 20.0F);
  engine.set_wrap_mode(WrapMode::Char);
  engine.set_viewport_width(100.0F);
  engine.rebuild(text);

  ST_CHECK(engine.verify().empty());
  // 第 0 行不折，第 1 行折成多段，第 2 行不折
  ST_CHECK_EQ(engine.row_count_of_line(0), 1U);
  ST_CHECK(engine.row_count_of_line(1) > 1U);
  ST_CHECK_EQ(engine.row_count_of_line(2), 1U);

  // 视觉行序号必须能定位到各逻辑行
  ST_CHECK_EQ(engine.row_index_of(0), 0U);
  ST_CHECK_EQ(engine.row_index_of(1), 1U);
  ST_CHECK_EQ(engine.row_index_of(2), 1U + engine.row_count_of_line(1));
}

ST_TEST(layout_engine_change_only_affects_changed_line) {
  TextView text{"aaa\nbbb\nccc"};
  auto engine = make_engine(10.0F, 20.0F);
  engine.set_wrap_mode(WrapMode::None);
  engine.rebuild(text);
  ST_CHECK_EQ(engine.visual_row_count(), 3U);

  // 改中间行（行数不变）
  text.insert(4, "X");
  TextView::Change change{4, 0, 1, 3, 3, 1};
  engine.on_change(text, change);

  ST_CHECK_EQ(engine.visual_row_count(), 3U);
  ST_CHECK(engine.verify().empty());
}
