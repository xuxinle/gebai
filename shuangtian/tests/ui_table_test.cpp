#include "st/test/test.hpp"

#include <cmath>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "st/core/string.hpp"
#include "st/math/color.hpp"
#include "st/math/geometry.hpp"
#include "st/raster/canvas.hpp"
#include "st/ui/components/data/table.hpp"
#include "st/ui/text/text_port.hpp"
#include "st/ui/style/theme.hpp"
#include "st/ui/core/ui_root.hpp"
#include "tests/support/text_port_fixtures.hpp"

// 测试在匿名命名空间内，`st::test::X` 得写全；用具名别名让用例读起来干净。
using st::test::FixedAdvanceTextPort;

namespace {


[[nodiscard]] auto contains(const std::vector<std::string>& items, std::string_view needle) -> bool {
  for (const std::string& item : items) {
    if (item == needle) return true;
  }
  return false;
}

[[nodiscard]] auto contains_ellipsis(const std::vector<std::string>& items) -> bool {
  for (const std::string& item : items) {
    if (item.find("…") != std::string::npos) return true;
  }
  return false;
}

}  // namespace

// —— ① 行列布局（bounds 逐个断言）+ 斑马纹像素 + 超长省略 ——

ST_TEST(ui_table_layout_zebra_and_ellipsis) {
  st::ui::Theme theme = st::ui::Theme::light();
  FixedAdvanceTextPort port;
  st::ui::RenderContext context{theme, &port, 0.0};

  st::ui::Table table;
  table.set_columns({{"名称", 120.0f, st::ui::TextAlign::Start},
                     {"说明", 0.0f, st::ui::TextAlign::End}});
  const std::string long_text(40, 'x');
  table.add_row({long_text, "ok"});
  table.add_row({"beta", "2"});
  table.set_zebra(true);
  table.set_row_height(32.0f);
  table.apply_theme(theme);

  ST_CHECK_EQ(table.row_count(), 2U);
  ST_CHECK_EQ(table.column_count(), 2U);
  ST_CHECK_EQ(table.zebra(), true);
  ST_CHECK_NEAR(table.row_height(), 32.0f, 0.01f);
  ST_CHECK_EQ(table.cell(1U, 0U), std::string_view{"beta"});
  ST_CHECK_EQ(std::string{st::ui::to_string(table.role())}, std::string{"table"});
  ST_CHECK_EQ(table.semantics_value(), std::string{"2x2"});

  table.arrange(context, st::math::Rect{0.0f, 0.0f, 400.0f, 100.0f});

  // 列宽：固定 120 + 自适应 280（恰好填满容器）
  ST_CHECK_NEAR(table.column_width(0U), 120.0f, 0.01f);
  ST_CHECK_NEAR(table.column_width(1U), 280.0f, 0.01f);
  ST_CHECK_NEAR(table.total_width(), 400.0f, 0.01f);
  ST_CHECK_NEAR(table.max_scroll(), 0.0f, 0.01f);

  // 表头带（36px）与行带（32px）逐条断言
  const st::math::Rect header = table.header_rect();
  ST_CHECK_NEAR(header.x, 0.0f, 0.01f);
  ST_CHECK_NEAR(header.y, 0.0f, 0.01f);
  ST_CHECK_NEAR(header.width, 400.0f, 0.01f);
  ST_CHECK_NEAR(header.height, 36.0f, 0.01f);
  const st::math::Rect row0 = table.row_rect(0U);
  ST_CHECK_NEAR(row0.y, 36.0f, 0.01f);
  ST_CHECK_NEAR(row0.height, 32.0f, 0.01f);
  const st::math::Rect row1 = table.row_rect(1U);
  ST_CHECK_NEAR(row1.y, 68.0f, 0.01f);
  ST_CHECK_NEAR(row1.height, 32.0f, 0.01f);

  // 单元格 x = 前序列宽之和
  const st::math::Rect c00 = table.cell_rect(0U, 0U);
  ST_CHECK_NEAR(c00.x, 0.0f, 0.01f);
  ST_CHECK_NEAR(c00.y, 36.0f, 0.01f);
  ST_CHECK_NEAR(c00.width, 120.0f, 0.01f);
  ST_CHECK_NEAR(c00.height, 32.0f, 0.01f);
  const st::math::Rect c01 = table.cell_rect(0U, 1U);
  ST_CHECK_NEAR(c01.x, 120.0f, 0.01f);
  ST_CHECK_NEAR(c01.width, 280.0f, 0.01f);
  const st::math::Rect c10 = table.cell_rect(1U, 0U);
  ST_CHECK_NEAR(c10.x, 0.0f, 0.01f);
  ST_CHECK_NEAR(c10.y, 68.0f, 0.01f);
  const st::math::Rect hc1 = table.header_cell_rect(1U);
  ST_CHECK_NEAR(hc1.x, 120.0f, 0.01f);
  ST_CHECK_NEAR(hc1.y, 0.0f, 0.01f);
  ST_CHECK_NEAR(hc1.height, 36.0f, 0.01f);

  // 像素取色：表头 / 无斑马行 / 斑马行
  st::raster::Canvas canvas(400, 100);
  canvas.clear(theme.colors().bg);
  table.paint(context, canvas);
  ST_CHECK(canvas.pixel_at_point(st::math::Point{200.0f, 18.0f}) == theme.colors().surface_alt);
  ST_CHECK(canvas.pixel_at_point(st::math::Point{200.0f, 52.0f}) == theme.colors().bg);
  ST_CHECK(canvas.pixel_at_point(st::math::Point{200.0f, 84.0f}) == theme.colors().surface_alt);
  ST_CHECK(!(theme.colors().surface_alt == theme.colors().bg));

  // 超长文本被省略：原文未绘制，且出现省略号
  ST_CHECK(!contains(port.drawn(), long_text));
  ST_CHECK(contains_ellipsis(port.drawn()));
  ST_CHECK(contains(port.drawn(), "名称"));
  ST_CHECK(contains(port.drawn(), "beta"));

  // 属性面
  ST_CHECK_EQ(table.get_property("columns").value_or(""), std::string{"名称:120:start,说明:0:end"});
  ST_CHECK_EQ(table.get_property("zebra").value_or(""), std::string{"true"});
  ST_CHECK(table.set_property("row_height", "48"));
  ST_CHECK_NEAR(table.row_height(), 48.0f, 0.01f);
  ST_CHECK(table.set_property("zebra", "false"));
  ST_CHECK_EQ(table.zebra(), false);
}

// —— 横向滚动（内部 offset + Shift 滚轮）——

ST_TEST(ui_table_horizontal_scroll) {
  st::ui::Theme theme = st::ui::Theme::light();
  FixedAdvanceTextPort port;
  st::ui::RenderContext context{theme, &port, 0.0};

  st::ui::Table table;
  table.set_columns({{"A", 300.0f, st::ui::TextAlign::Start}, {"B", 300.0f, st::ui::TextAlign::End}});
  table.add_row({"a", "b"});
  table.apply_theme(theme);
  table.arrange(context, st::math::Rect{0.0f, 0.0f, 400.0f, 68.0f});

  ST_CHECK_NEAR(table.total_width(), 600.0f, 0.01f);
  ST_CHECK_NEAR(table.max_scroll(), 200.0f, 0.01f);
  ST_CHECK(table.semantics_flags().scrollable);

  // 普通滚轮不滚动（Shift + 滚轮才滚）
  st::ui::Event plain;
  plain.kind = st::ui::EventKind::Wheel;
  plain.position = st::math::Point{10.0f, 40.0f};
  plain.wheel_delta = 1.0f;
  ST_CHECK(!table.on_event(context, plain));
  ST_CHECK_NEAR(table.scroll_offset(), 0.0f, 0.01f);

  st::ui::Event shifted = plain;
  shifted.shift = true;
  // **`wheel_delta = 1.0f` 是“向上滚” → 内容向左移（offset 减小）**。
  // 本用例原先用 `plain`（delta = +1）却断言 `offset == 48`（offset 增大）——
  // 那是与 `scroll.cpp` 的明文约定（“向上为正、向下为负；offset 变大 = 看到
  // 更靠右的列”）相反，把 `table.cpp` 的反向 bug **固化成了期望值**（2026-10-14 一并修）。
  // 改成 delta 为负（向下滚），才是“看到更靠右的列”的方向。
  shifted.wheel_delta = -1.0f;
  ST_CHECK(table.on_event(context, shifted));
  ST_CHECK(shifted.handled);
  ST_CHECK_NEAR(table.scroll_offset(), 48.0f, 0.01f);
  ST_CHECK_NEAR(table.cell_rect(0U, 1U).x, 252.0f, 0.01f);  // 300 - 48

  // 反向（向上滚）必须回到左端——方向对错的直接体征。
  st::ui::Event back = plain;
  back.shift = true;
  back.wheel_delta = 1.0f;
  ST_CHECK(table.on_event(context, back));
  ST_CHECK_NEAR(table.scroll_offset(), 0.0f, 0.01f);

  // 键盘：End 到最大偏移、Home 回零
  st::ui::Event key;
  key.kind = st::ui::EventKind::KeyDown;
  key.key = "End";
  ST_CHECK(table.on_event(context, key));
  ST_CHECK_NEAR(table.scroll_offset(), 200.0f, 0.01f);
  key.key = "Home";
  ST_CHECK(table.on_event(context, key));
  ST_CHECK_NEAR(table.scroll_offset(), 0.0f, 0.01f);

  // 偏移夹取 + 属性面（属性名已统一为 `scroll`；旧的 `scroll_offset` 名已废）
  ST_CHECK(table.set_property("scroll", "9999"));
  ST_CHECK_NEAR(table.scroll_offset(), 200.0f, 0.01f);
  ST_CHECK(table.invoke_action("scroll_to", "60"));
  ST_CHECK_NEAR(table.scroll_offset(), 60.0f, 0.01f);
  ST_CHECK(table.invoke_action("add_row", "c|d"));
  ST_CHECK_EQ(table.row_count(), 2U);
  ST_CHECK_EQ(table.cell(1U, 1U), std::string_view{"d"});
  ST_CHECK(table.invoke_action("clear_rows", ""));
  ST_CHECK_EQ(table.row_count(), 0U);
}

// —— 行 hover 高亮 ——

ST_TEST(ui_table_hover_row) {
  st::ui::Theme theme = st::ui::Theme::light();
  FixedAdvanceTextPort port;
  st::ui::RenderContext context{theme, &port, 0.0};

  st::ui::Table table;
  table.set_columns({{"名称", 0.0f, st::ui::TextAlign::Start}});
  table.add_row({"a"});
  table.add_row({"b"});
  table.apply_theme(theme);
  table.arrange(context, st::math::Rect{0.0f, 0.0f, 200.0f, 100.0f});

  st::ui::Event move;
  move.kind = st::ui::EventKind::MouseMove;
  move.position = st::math::Point{10.0f, 52.0f};  // 第 0 行
  ST_CHECK(table.on_event(context, move));
  ST_CHECK_EQ(table.hovered_row(), 0U);

  st::raster::Canvas canvas(200, 100);
  canvas.clear(theme.colors().bg);
  table.paint(context, canvas);
  ST_CHECK(canvas.pixel_at_point(st::math::Point{100.0f, 52.0f}) == theme.colors().surface_alt);
  ST_CHECK(canvas.pixel_at_point(st::math::Point{100.0f, 84.0f}) == theme.colors().bg);

  // 点击行触发回调
  std::size_t clicked = 99U;
  table.set_on_row_click([&clicked](std::size_t index) { clicked = index; });
  st::ui::Event click;
  click.kind = st::ui::EventKind::Click;
  click.position = st::math::Point{10.0f, 84.0f};  // 第 1 行
  ST_CHECK(table.on_event(context, click));
  ST_CHECK_EQ(clicked, 1U);

  // 表头区不触发回调
  clicked = 99U;
  click.position = st::math::Point{10.0f, 10.0f};
  ST_CHECK(!table.on_event(context, click));
  ST_CHECK_EQ(clicked, 99U);
}

// —— ⑦ 选中行（v0.1.5：视觉 + 语义 + 属性面 + 越界拒绝）——

ST_TEST(ui_table_selected_row) {
  st::ui::Theme theme = st::ui::Theme::light();
  FixedAdvanceTextPort port;
  st::ui::RenderContext context{theme, &port, 0.0};

  st::ui::Table table;
  table.set_columns({{"名称", 0.0f, st::ui::TextAlign::Start}});
  table.add_row({"a"});
  table.add_row({"b"});
  table.set_zebra(true);  // 选中行应压过斑马纹
  table.apply_theme(theme);
  table.arrange(context, st::math::Rect{0.0f, 0.0f, 200.0f, 100.0f});

  // 初始无选中：语义 flags 与属性面
  ST_CHECK(!table.semantics_flags().selected);
  ST_CHECK_EQ(table.get_property("selected_row").value_or(""), std::string{"-1"});

  // 属性面选中第 0 行 → 像素（primary_soft 底 + 主色左缘条）+ 语义
  ST_CHECK(table.set_property("selected_row", "0"));
  ST_CHECK(table.selected_row().has_value() && *table.selected_row() == 0U);
  ST_CHECK(table.semantics_flags().selected);
  ST_CHECK_EQ(table.semantics_value(), std::string{"2x1 sel=0"});
  ST_CHECK_EQ(table.get_property("selected_row").value_or(""), std::string{"0"});

  st::raster::Canvas canvas(200, 100);
  canvas.clear(theme.colors().bg);
  table.paint(context, canvas);
  ST_CHECK(canvas.pixel_at_point(st::math::Point{100.0f, 52.0f}) == theme.colors().primary_soft);
  ST_CHECK(canvas.pixel_at_point(st::math::Point{1.0f, 52.0f}) == theme.colors().primary);
  // 未选中的第 1 行：斑马纹（奇数行 surface_alt）
  ST_CHECK(canvas.pixel_at_point(st::math::Point{100.0f, 84.0f}) == theme.colors().surface_alt);

  // API 选中第 1 行 → 语义值跟随；旧选中行（第 0 行，偶数 → 无斑马）恢复画布底色
  table.set_selected_row(1U);
  ST_CHECK_EQ(table.semantics_value(), std::string{"2x1 sel=1"});
  st::raster::Canvas canvas2(200, 100);
  canvas2.clear(theme.colors().bg);
  table.paint(context, canvas2);
  ST_CHECK(canvas2.pixel_at_point(st::math::Point{100.0f, 52.0f}) == theme.colors().bg);
  ST_CHECK(canvas2.pixel_at_point(st::math::Point{100.0f, 84.0f}) == theme.colors().primary_soft);

  // 越界拒绝（不改不变）；-1 清除
  table.set_selected_row(9U);
  ST_CHECK(table.selected_row().has_value() && *table.selected_row() == 1U);
  ST_CHECK(!table.set_property("selected_row", "9"));
  ST_CHECK(table.set_property("selected_row", "-1"));
  ST_CHECK(!table.selected_row().has_value());
  ST_CHECK(!table.semantics_flags().selected);

  // clear_rows 清空选中（索引悬空）
  table.set_selected_row(0U);
  table.clear_rows();
  ST_CHECK(!table.selected_row().has_value());
}

// —— ⑥ 空 TextPort 下不崩溃（UiRoot 集成路径）——

ST_TEST(ui_table_null_text_port_via_root) {
  st::ui::Theme dark = st::ui::Theme::dark();
  st::ui::UiRoot root;
  root.set_theme(dark);
  root.set_viewport(st::math::Size{400.0f, 200.0f});
  root.set_text_port(nullptr);  // 无字体环境

  auto table = std::make_unique<st::ui::Table>();
  table->set_columns({{"name", 0.0f, st::ui::TextAlign::Start},
                      {"value", 120.0f, st::ui::TextAlign::End}});
  table->add_row({"alpha", "1"});
  table->set_row_height(32.0f);
  st::ui::Table* added = table.get();
  root.set_content(std::move(table));
  root.layout(true);

  ST_CHECK_NEAR(added->bounds().width, 400.0f, 0.5f);
  // 根内容按「至少铺满视口」排布（`UiRoot::layout`）：表格自然高 68 < 视口 200，
  // 因此拿到的是视口高度——这是根节点语义（否则根层的 `grow` 无法生效，整页会"缩在上半截"）。
  ST_CHECK_NEAR(added->bounds().height, 200.0f, 0.5f);
  ST_CHECK_NEAR(added->measured_size().height, 68.0f, 0.5f);  // 自然高度仍如实记录

  st::raster::Canvas canvas(400, 200);
  canvas.clear(dark.colors().bg);
  root.paint(canvas);
  // 表头（surface_alt）与行底（无斑马 → 透明，露出画布底色）都在，且过程无崩溃
  ST_CHECK(canvas.pixel_at_point(st::math::Point{200.0f, 18.0f}) == dark.colors().surface_alt);
  ST_CHECK(canvas.pixel_at_point(st::math::Point{200.0f, 52.0f}) == dark.colors().bg);
}

ST_TEST(table_lane_band_reserves_width_for_the_first_column) {
  // 泳道（分支线 + 圆点）是画在表格**最左侧**的图形，而单元格文本也从左缘开始——
  // 不给泳道留宽度的话，圆点与竖线会直接压在首列文字上。
  //
  // 实测症状（gbcode 的 Git 日志表）：每个提交信息的首字被竖线遮住半截。
  st::ui::Theme theme = st::ui::Theme::light();
  st::ui::RenderContext context{theme, nullptr, 0.0};
  st::ui::Table table;
  table.set_columns({{.name = "subject", .width = 0.0f},
                     {.name = "author", .width = 120.0f}});
  table.add_row({"first commit", "E2E"});
  table.add_row({"second commit", "E2E"});

  table.arrange(context, st::math::Rect{0.0f, 0.0f, 400.0f, 200.0f});
  const st::math::Rect no_lane = table.cell_rect(0U, 0U);
  ST_CHECK_NEAR(no_lane.x, 0.0f, 0.01f);   // 没开泳道：零影响（旧行为不变）

  // 开泳道：两个节点同道、一条同道边（等价于旧 `set_row_lanes({0,0})` 的几何）。
  table.set_graph(std::vector<st::ui::Table::GraphNodeSpec>{{.row = 0, .lane = 0},
                                                           {.row = 1, .lane = 0}},
                  std::vector<st::ui::Table::GraphEdgeSpec>{
                      {.from_row = 0, .from_lane = 0, .to_row = 1, .to_lane = 0}});
  table.set_lane_column_width(34.0f);
  table.arrange(context, st::math::Rect{0.0f, 0.0f, 400.0f, 200.0f});
  const st::math::Rect with_lane = table.cell_rect(0U, 0U);
  // 首列从泳道带**之后**开始（而不是与圆点重叠）。
  //
  // 预期值不写死 34：`set_lane_column_width` 是**带宽上限**，而 `lane_inset()`
  // 返回“按道数分格后的总宽 + 8px 右撇边”（见 `Table::lane_inset`）。
  // 两道的表：cell = min(14, 34/2) = 14，故 inset = 14×2 + 8 = 36。
  // 断言用inset 本身作参照：要钉的是“列真的让了位、且表头与列对齐”，
  // 而那个公式已经有自己的用例（
  // `table_graph_draws_lines_and_reserves_inset`）。写死数字反而会把
  // “公式改了”误报成“泳道没让位”。
  // 经属性面读（`lane_inset` 是私有成员，测试不从外部拆）。
  const auto inset_property = table.get_property("lane_inset");
  ST_REQUIRE(inset_property.has_value());
  const float inset = std::stof(*inset_property);
  ST_CHECK(inset > 0.0f);
  ST_CHECK_NEAR(with_lane.x, inset, 0.01f);
  ST_CHECK_NEAR(with_lane.width, 400.0f - inset - 120.0f, 0.5f);
  // 列必须整体右移同样的量（否则列与表头错位）
  ST_CHECK_NEAR(table.header_cell_rect(0U).x, with_lane.x, 0.01f);
  ST_CHECK_NEAR(table.cell_rect(0U, 1U).x, 400.0f - 120.0f, 0.5f);
}

ST_TEST(table_narrow_container_shrinks_fixed_columns_by_priority) {
  // 窄容器：固定列要按 `shrink` 优先级**让位**，而不是把主列压到最小宽。
  //
  // 旧行为：固定列只拉伸不压缩 —— 380px 宽的日志表里，作者110+日期130+哈希76
  // 把宽度全吃光，主列（提交信息）被压到 72px 以下，文字全成省略号，
  // 而三个背景信息列一字不少（用户报的“日志看不到提交信息”）。
  st::ui::Theme theme = st::ui::Theme::light();
  st::ui::RenderContext context{theme, nullptr, 0.0};
  st::ui::Table table;
  table.set_columns({
      {.name = "subject", .width = 0.0f},
      {.name = "author", .width = 110.0f, .min_width = 76.0f, .shrink = 3},
      {.name = "date", .width = 130.0f, .min_width = 96.0f, .shrink = 1},
      {.name = "hash", .width = 76.0f, .min_width = 62.0f, .shrink = 2},
  });
  table.add_row({"subject text", "E2E", "2026-11-06 15:04", "a92b1c2"});

  // ① 宽容器：不压缩（固定列拿满声明宽，主列拿剩下的）
  table.arrange(context, st::math::Rect{0.0f, 0.0f, 900.0f, 200.0f});
  ST_CHECK_NEAR(table.column_width(1U), 110.0f, 0.01f);
  ST_CHECK_NEAR(table.column_width(2U), 130.0f, 0.01f);
  ST_CHECK_NEAR(table.column_width(3U), 76.0f, 0.01f);
  ST_CHECK_NEAR(table.column_width(0U), 900.0f - 316.0f, 0.5f);
  ST_CHECK_NEAR(table.max_scroll(), 0.0f, 0.01f);   // 装得下：不滚

  // ② 380px（刚装不下）：先压日期（shrink=1），额度全部从它出
  table.arrange(context, st::math::Rect{0.0f, 0.0f, 380.0f, 200.0f});
  // deficit = 316 + 72 - 380 = 8 ⇒ 日期 130 → 122
  ST_CHECK_NEAR(table.column_width(2U), 122.0f, 0.5f);
  ST_CHECK_NEAR(table.column_width(3U), 76.0f, 0.5f);
  ST_CHECK_NEAR(table.column_width(1U), 110.0f, 0.5f);
  ST_CHECK_NEAR(table.column_width(0U), st::ui::Table::kMinColumnWidth, 0.5f);
  ST_CHECK_NEAR(table.max_scroll(), 0.0f, 0.01f);   // 压完装得下：不滚

  // ③ 340px：日期到下限后继续压哈希，作者仍不动
  table.arrange(context, st::math::Rect{0.0f, 0.0f, 340.0f, 200.0f});
  // deficit = 388 - 340 = 48 ⇒ 日期让 34（到 96），哈希再让 14（到 62）
  ST_CHECK_NEAR(table.column_width(2U), 96.0f, 0.5f);
  ST_CHECK_NEAR(table.column_width(3U), 62.0f, 0.5f);
  ST_CHECK_NEAR(table.column_width(1U), 110.0f, 0.5f);   // 作者未动（优先级最后）
  ST_CHECK_NEAR(table.max_scroll(), 0.0f, 0.01f);

  // ④ 300px：三个固定列全让到限，仍装不下 ⇒ 主列保持最小宽，触发横向滚动
  table.arrange(context, st::math::Rect{0.0f, 0.0f, 300.0f, 200.0f});
  ST_CHECK_NEAR(table.column_width(0U), st::ui::Table::kMinColumnWidth, 0.5f);
  ST_CHECK_NEAR(table.column_width(2U), 96.0f, 0.5f);
  ST_CHECK_NEAR(table.column_width(3U), 62.0f, 0.5f);
  ST_CHECK_NEAR(table.column_width(1U), 76.0f, 0.5f);    // 最后才轮到作者，且到下限
  ST_CHECK(table.max_scroll() > 0.0f);
}

ST_TEST(table_columns_without_min_width_never_shrink) {
  // 没声明 `min_width` 的固定列**不参与压缩**（默认零影响）。
  //
  // 这一条是“别把老表的列宽悄悄改掉”的护栏：给 `TableColumn` 加字段很容易
  // 顺手把“固定宽”改成“可压缩”，而存量表格靠固定宽对齐。
  st::ui::Theme theme = st::ui::Theme::light();
  st::ui::RenderContext context{theme, nullptr, 0.0};
  st::ui::Table table;
  table.set_columns({{.name = "a", .width = 0.0f}, {.name = "b", .width = 200.0f}});
  table.add_row({"x", "y"});
  table.arrange(context, st::math::Rect{0.0f, 0.0f, 260.0f, 120.0f});
  ST_CHECK_NEAR(table.column_width(1U), 200.0f, 0.01f);
  // 自适应列拿到最小宽（72），总宽 272 > 260 ⇒ 横向滚动（这是原有行为，不是压缩）
  ST_CHECK_NEAR(table.column_width(0U), st::ui::Table::kMinColumnWidth, 0.01f);
  ST_CHECK_NEAR(table.max_scroll(), 12.0f, 0.5f);
}
