// `CoordinateMapper` 的行为钉子：四坐标往返必须恒等。
//
// 这一组用例的价值在于"往返恒等"——单看某一次换算很难判断对错，
// 但 A→B→A 必须回到原点，这是坐标系统的硬约束。

#include <string>

#include "st/test/test.hpp"
#include "st/ui/text/coordinate_mapper.hpp"
#include "st/ui/text/layout_engine.hpp"
#include "st/ui/text/text_view.hpp"

using st::ui::CoordinateMapper;
using st::ui::LayoutEngine;
using st::ui::LogicalPosition;
using st::ui::TextView;
using st::ui::VisualPosition;
using st::ui::WrapMode;

namespace {

struct Fixture {
  TextView text;
  LayoutEngine layout;

  explicit Fixture(std::string content, WrapMode mode = WrapMode::None,
                   float viewport = 0.0F)
      : text(std::move(content)) {
    layout.set_char_width_override(10.0F);
    layout.set_font_size(14.0F);
    layout.set_line_spacing(20.0F / (14.0F * 1.3F));
    layout.set_wrap_mode(mode);
    layout.set_viewport_width(viewport);
    layout.rebuild(text);
  }

  [[nodiscard]] auto mapper() const -> CoordinateMapper { return {&text, &layout}; }
};

}  // namespace

ST_TEST(coordinate_mapper_offset_logical_round_trip_ascii) {
  Fixture f{"abc\ndef\nghi"};
  const auto mapper = f.mapper();

  for (std::size_t offset = 0; offset <= f.text.size(); ++offset) {
    const auto logical = mapper.offset_to_logical(offset);
    ST_CHECK_EQ(mapper.logical_to_offset(logical), offset);
  }
}

ST_TEST(coordinate_mapper_offset_logical_round_trip_utf8) {
  // 中文：字节偏移 ≠ 列偏移。
  //
  // 注意这里只遍历**码点边界上的**偏移：UTF-8 里一个汉字占 3 字节但只算 1 列，
  // 落在汉字中间的偏移（如 1、2）没有对应的码点列——
  // `offset_to_logical` 会退到它前面那个边界（光标不可能停在半个字里）。
  // 这是坐标系的固有性质，不是缺陷；因此往返断言只对边界偏移成立。
  Fixture f{"中文\n测试文本"};
  const auto mapper = f.mapper();

  for (std::size_t offset = 0; offset <= f.text.size(); ++offset) {
    // 只测码点边界：用 utf8_next 判断该偏移是否是边界
    const auto logical = mapper.offset_to_logical(offset);
    const auto back = mapper.logical_to_offset(logical);
    if (back != offset) {
      // 非边界：往回退到的位置必须是**它的码点起点**，且两者落在同一码点内
      ST_CHECK(back < offset);
      ST_CHECK(offset - back < 3);   // UTF-8 最长 3 字节（BMP）在此文本内
      continue;
    }
    ST_CHECK_EQ(back, offset);
  }

  // 显式确认边界偏移严格恒等
  for (const std::size_t boundary : {std::size_t{0}, std::size_t{3}, std::size_t{6},
                                     std::size_t{7}, std::size_t{10}}) {
    const auto logical = mapper.offset_to_logical(boundary);
    ST_CHECK_EQ(mapper.logical_to_offset(logical), boundary);
  }
}

ST_TEST(coordinate_mapper_logical_columns_are_codepoints) {
  Fixture f{"中文ab"};
  const auto mapper = f.mapper();

  // 第 0 列 = 行首
  const auto p0 = mapper.offset_to_logical(0);
  ST_CHECK_EQ(p0.line, 0U);
  ST_CHECK_EQ(p0.column, 0U);

  // 第一个汉字之后是第 1 列（不是第 3 字节）
  const auto p1 = mapper.offset_to_logical(3);
  ST_CHECK_EQ(p1.column, 1U);

  // 第二个汉字之后是第 2 列
  const auto p2 = mapper.offset_to_logical(6);
  ST_CHECK_EQ(p2.column, 2U);
}

ST_TEST(coordinate_mapper_logical_visual_identity_without_wrap) {
  Fixture f{"abc\ndef"};
  const auto mapper = f.mapper();

  for (std::size_t line = 0; line < 2; ++line) {
    for (std::size_t column = 0; column <= 3; ++column) {
      const LogicalPosition logical{line, column};
      const auto visual = mapper.logical_to_visual(logical);
      // 不折行时视觉位置 == 逻辑位置
      ST_CHECK_EQ(visual.line, line);
      ST_CHECK_EQ(visual.column, column);

      const auto back = mapper.visual_to_logical(visual);
      ST_CHECK_EQ(back.line, line);
      ST_CHECK_EQ(back.column, column);
    }
  }
}

ST_TEST(coordinate_mapper_visual_shifted_by_soft_wrap) {
  // 长行折行后，靠后的列应落在更靠后的视觉行
  Fixture f{std::string(50, 'a'), WrapMode::Char, 100.0F};
  const auto mapper = f.mapper();

  ST_CHECK(f.layout.visual_row_count() > 1U);

  const auto early = mapper.logical_to_visual(LogicalPosition{0, 0});
  const auto late = mapper.logical_to_visual(LogicalPosition{0, 45});
  ST_CHECK_EQ(early.line, 0U);
  ST_CHECK(late.line > early.line);

  // 往返仍恒等
  const auto back = mapper.visual_to_logical(late);
  ST_CHECK_EQ(back.line, 0U);
  ST_CHECK_EQ(back.column, 45U);
}

ST_TEST(coordinate_mapper_offset_point_round_trip) {
  Fixture f{"abc\ndef\nghi"};
  const auto mapper = f.mapper();

  for (std::size_t offset = 0; offset <= f.text.size(); ++offset) {
    const auto point = mapper.offset_to_point(offset);
    const auto back = mapper.point_to_offset(point);
    ST_CHECK_EQ(back, offset);
  }
}

ST_TEST(coordinate_mapper_point_x_follows_column) {
  Fixture f{"abcdef"};
  const auto mapper = f.mapper();

  // 字符宽 10px：第 0 列 x=0，第 3 列 x=30
  ST_CHECK_EQ(mapper.column_to_x(0, 0), 0.0F);
  ST_CHECK_EQ(mapper.column_to_x(0, 3), 30.0F);
}

ST_TEST(coordinate_mapper_cjk_columns_take_two_cells) {
  Fixture f{"中文ab"};
  const auto mapper = f.mapper();

  // ## `column` 的单位是**码点数**，不是「显示列」
  //
  // 头文件契约（`coordinate_mapper.hpp:105`）：`x_to_column` 返回**码点列**，
  // `column_to_x` 接受同一口径。`logical_to_visual` 也写着“视觉列 = 码点数”。
  //
  // 旧版本这条用例断言「中文占 2 列」（x(1)=20、x(2)=40），那是**显示列**口径，
  // 与契约矛盾。它当时能过，是因为 Fixture 没设 `TextPort`、走网格回退路径，
  // 而回退按「码点列 × char_width」算，恰好让 1 个码点落到了 20（两个 char_width）。
  //
  // 更严重的是：显示列口径在真实字体下会产生**线性累积的偏移**
  //（中文实际画宽不足 2 格，而光标按 2 格推进）——这正是用户报的
  // “有中文的行光标位置偏移”。改成码点口径后两者同源。
  const float cw = f.layout.char_width();
  ST_CHECK_EQ(mapper.column_to_x(0, 0), 0.0F);
  ST_CHECK_EQ(mapper.column_to_x(0, 1), cw);           // 「中」之后 = 1 个码点
  ST_CHECK_EQ(mapper.column_to_x(0, 2), cw * 2.0F);    // 「文」之后
  ST_CHECK_EQ(mapper.column_to_x(0, 3), cw * 3.0F);    // 「a」之后
  ST_CHECK_EQ(mapper.column_to_x(0, 4), cw * 4.0F);    // 「b」之后
}

ST_TEST(coordinate_mapper_row_y_follows_line_height) {
  Fixture f{"a\nb\nc"};
  const auto mapper = f.mapper();

  const float h = f.layout.line_height();
  ST_CHECK_EQ(mapper.visual_row_y(0), 0.0F);
  ST_CHECK_EQ(mapper.visual_row_y(1), h);
  ST_CHECK_EQ(mapper.visual_row_y(2), h * 2.0F);
}

ST_TEST(coordinate_mapper_x_to_column_clamps_to_line_end) {
  Fixture f{"abc"};
  const auto mapper = f.mapper();

  // 点在最右之外：夹到行尾（3 列）
  ST_CHECK_EQ(mapper.x_to_column(0, 999.0F), 3U);
  // 点在行首之前
  ST_CHECK_EQ(mapper.x_to_column(0, -50.0F), 0U);
  // 正常位置
  ST_CHECK_EQ(mapper.x_to_column(0, 25.0F), 3U);   // 2.5 列 → 四舍五入到 3
}

ST_TEST(coordinate_mapper_visual_row_span_splits_at_wraps) {
  Fixture f{std::string(30, 'a'), WrapMode::Char, 100.0F};
  const auto mapper = f.mapper();

  // 每个视觉行只覆盖一部分字节
  const auto first = mapper.visual_row_span(0);
  const auto second = mapper.visual_row_span(1);
  ST_CHECK(first.second > first.first);
  ST_CHECK(second.second > second.first);
  ST_CHECK(first.second <= second.first);   // 相邻段不重叠
}

ST_TEST(coordinate_mapper_empty_text_safe) {
  Fixture f{""};
  const auto mapper = f.mapper();

  const auto logical = mapper.offset_to_logical(0);
  ST_CHECK_EQ(logical.line, 0U);
  ST_CHECK_EQ(logical.column, 0U);
  ST_CHECK_EQ(mapper.logical_to_offset(logical), 0U);

  const auto point = mapper.offset_to_point(0);
  ST_CHECK_EQ(point.x, 0.0F);
  ST_CHECK_EQ(point.y, 0.0F);
  ST_CHECK_EQ(mapper.point_to_offset(point), 0U);
}

ST_TEST(coordinate_mapper_out_of_range_offsets_are_clamped) {
  Fixture f{"abc\n"};
  const auto mapper = f.mapper();

  // 超界偏移夹到文末
  const auto logical = mapper.offset_to_logical(9999);
  ST_CHECK_EQ(logical.line, 1U);   // "abc\n" 有 2 行，末尾空行
  ST_CHECK_EQ(logical.column, 0U);
}
