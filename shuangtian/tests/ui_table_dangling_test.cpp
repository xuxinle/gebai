/// `Table` 的**悬空箭头**：终点尚未加载的边要画成带箭头的短线，且可点击。
///
/// ## 守的是什么
///
/// `--date-order` 会把拓扑上的父子拉开很远（实测本仓 `8d30ae69` 在第 31 条，
/// 它的第一个父在第 **427** 条）。在那之前，如果什么都不画，用户看到的就是
/// “合并提交只有一条出线，另一条线丢了”——这是真实报障。
///
/// 两件事都要钉住：
/// 1. **画出来了**（像素上有墨，且形态是“线 + 箭头”而非只是一根线）；
/// 2. **点得中**（命中区与绘制几何同源——实测过“看得见却点不中”）。
#include <memory>
#include <string>
#include <vector>
#include <format>

#include "st/core/log.hpp"
#include "st/math/color.hpp"
#include "st/math/geometry.hpp"
#include "st/raster/canvas.hpp"
#include "st/test/test.hpp"
#include "st/ui/components/data/table.hpp"
#include "st/ui/style/theme.hpp"

namespace {

using st::math::Color;
using st::math::Rect;
using st::raster::Canvas;
using st::ui::Table;
using st::ui::TableColumn;
using st::ui::Theme;

constexpr int kCanvasW = 420;
constexpr int kCanvasH = 300;

[[nodiscard]] auto is_lane_ink(const Color& color) -> bool {
  const int maximum =
      std::max({static_cast<int>(color.r), static_cast<int>(color.g), static_cast<int>(color.b)});
  const int minimum =
      std::min({static_cast<int>(color.r), static_cast<int>(color.g), static_cast<int>(color.b)});
  return maximum - minimum > 40;
}

[[nodiscard]] auto render(Table& table, Rect box, const Theme& theme) -> Canvas {
  st::ui::RenderContext context{theme, nullptr, 0.0};
  table.apply_theme(theme);
  table.arrange(context, box);
  Canvas canvas = Canvas::for_logical_size(kCanvasW, kCanvasH, 1.0f);
  canvas.clear(Color::rgb(0xF7, 0xF8, 0xFA));
  table.paint(context, canvas);
  return canvas;
}

/// 某个矩形区域内的墨迹像素数。
[[nodiscard]] auto ink_count(const Canvas& canvas, Rect rect) -> int {
  int count = 0;
  for (int y = static_cast<int>(rect.y); y < static_cast<int>(rect.y + rect.height); ++y) {
    for (int x = static_cast<int>(rect.x); x < static_cast<int>(rect.x + rect.width); ++x) {
      if (is_lane_ink(canvas.pixel_at(x, y))) ++count;
    }
  }
  return count;
}

[[nodiscard]] auto make_table(std::size_t rows) -> std::unique_ptr<Table> {
  std::vector<TableColumn> columns{TableColumn{.name = "提交信息", .width = 300.0f}};
  auto table = std::make_unique<Table>(std::move(columns));
  table->set_row_height(28.0f);
  for (std::size_t index = 0; index < rows; ++index) {
    table->add_row({std::format("commit {}", index)});
  }
  return table;
}

}  // namespace

/// **悬空箭头画出来了**：起点行下方有墨，且形态是“线 + 箭头”（比一根线宽）。
///
/// 判据不是“看起来像不像箭头”（那种没法复算），而是：
/// - 起点行**下方**有一段墨（线延伸下去了）；
/// - 那段墨的**横向跨度** ≥ 箭头宽度（纯竖线的跨度只有线宽 2px）。
ST_TEST(table_dangling_arrow_is_drawn_below_its_row) {
  const Theme theme = Theme::dark();
  auto table = make_table(6);
  // 一行一节点，全在 lane 0；悬空边从第 0 行出发去 lane 0（同道，最简单）。
  table->set_graph(std::vector<Table::GraphNodeSpec>{{.row = 0, .lane = 0},
                                                     {.row = 1, .lane = 0}},
                   std::vector<Table::GraphEdgeSpec>{
                       {.from_row = 0, .from_lane = 0, .to_row = 1, .to_lane = 0}});
  table->set_dangling_edges(std::vector<Table::GraphDanglingSpec>{
      {.from_row = 1, .from_lane = 0, .lane = 0, .to_hash = "deadbeef", .branch = false}});
  ST_REQUIRE(table->dangling_count() == static_cast<std::size_t>(1));

  const Rect box{0.0f, 0.0f, 380.0f, 260.0f};
  const Canvas canvas = render(*table, box, theme);

  const Rect row = table->row_rect(1);
  const float lane_x = box.x + table->lane_inset();
  // 起点行下缘到再往下 0.6 行高：箭头就在这一段里。
  const Rect below{row.x, row.y + row.height - 2.0f, 40.0f, row.height * 0.8f};
  const int ink = ink_count(canvas, below);
  st::log::out("[table] 悬空箭头区墨量={}（行 y={:.1f} h={:.1f} lane_x={:.1f}）\n", ink,
               static_cast<double>(row.y), static_cast<double>(row.height),
               static_cast<double>(lane_x));
  ST_CHECK(ink > 0);   // 有墨：线确实延伸到了下一行

  // 箭头比纯竖线宽：在那一小段里找横向跨度。
  int widest = 0;
  for (int y = static_cast<int>(row.y + row.height); y < static_cast<int>(below.y + below.height);
       ++y) {
    int left = -1;
    int right = -1;
    for (int x = static_cast<int>(below.x); x < static_cast<int>(below.x + below.width); ++x) {
      if (!is_lane_ink(canvas.pixel_at(x, y))) continue;
      if (left < 0) left = x;
      right = x;
    }
    if (left >= 0) widest = std::max(widest, right - left + 1);
  }
  st::log::out("[table] 悬空箭头最大横向跨度={}px（纯竖线应≈2px）\n", widest);
  ST_CHECK(widest >= 5);   // 箭头张开的宽度
}

/// **箭头可点击**：点在箭头位置上，回调拿到目标 hash。
///
/// ⚠ 这条守的是一个真实缺陷：`CommitLog::set_on_dangling_activate` 曾把同一个
/// `std::function` 连续 `std::move` 两次（先给自己、再给 `Table`），于是
/// `Table` 拿到**空回调**——箭头画出来了，怎么点都没反应，而且不报错。
///
/// ⚠⚠ 还有第二个，是**本用例自己差点漏掉的**：命中区的 x 曾用
/// `bounds_.x + lane_inset()` 算，而 `lane_inset` 是**整条带的宽度**（不是
/// 起始偏移）——于是命中区整体右移了几百像素，落到文字列上。
/// 用户报的“点击没反应”就是这个。
///
/// 所以**不能自己算坐标**：一律用 `dangling_rect()`——它就是绘制与命中
/// 共用的那一份几何。本用例也改成用它，否则测的是一个用户永远不会点的位置。
ST_TEST(table_dangling_arrow_is_clickable) {
  const Theme theme = Theme::dark();
  auto table = make_table(6);
  table->set_graph(std::vector<Table::GraphNodeSpec>{{.row = 0, .lane = 0}},
                   std::vector<Table::GraphEdgeSpec>{});
  table->set_dangling_edges(std::vector<Table::GraphDanglingSpec>{
      {.from_row = 0, .from_lane = 0, .lane = 0, .to_hash = "target-hash", .branch = false}});

  std::string clicked;
  table->set_on_dangling_activate([&clicked](const std::string& hash) { clicked = hash; });

  const Rect box{0.0f, 0.0f, 380.0f, 260.0f};
  (void)render(*table, box, theme);

  // **用组件自己的几何**（与绘制/命中同源），不在这里重算公式。
  const Rect hit = table->dangling_rect(table->dangling_edges().front());
  ST_REQUIRE(hit.width > 0.0f);

  // ⚠ **独立判据**：箭头必须落在泳道带**里面**。
  //
  // 为何只测“点了有回调”不够：命中区与绘制共用 `dangling_rect()`，
  // 一旦那个公式算错（曾用 `lane_inset` 当带起点，把整个命中区推到文字列上），
  // 用例里“拿同一个函数算坐标再点”仍然会通过——两边一起错，自洽了。
  // 实测：变异成 `lane_inset` 后，上一条断言照样绿。
  //
  // 带的范围是 `[bounds.x, bounds.x + lane_inset)`：箭头跑到这之外，
  // 就是落在内容列上（用户点到的是文字，不是箭头）。
  const float band_left = box.x;
  const float band_right = box.x + table->lane_inset();
  st::log::out("[table] 箭头中心 x={:.1f} 泳道带=[{:.1f}, {:.1f})\n",
               static_cast<double>(hit.x + hit.width * 0.5f), static_cast<double>(band_left),
               static_cast<double>(band_right));
  ST_CHECK(hit.x + hit.width * 0.5f > band_left);
  ST_CHECK(hit.x + hit.width * 0.5f < band_right);

  const float tip_x = hit.x + hit.width * 0.5f;
  const float tip_y = hit.y + hit.height * 0.5f;

  st::ui::RenderContext context{theme, nullptr, 0.0};
  st::ui::Event event{};
  event.kind = st::ui::EventKind::Click;
  event.position = st::math::Point{tip_x, tip_y};
  const bool handled = table->on_event(context, event);

  st::log::out("[table] 点箭头中心=({:.1f},{:.1f}) handled={} 收到 hash=\"{}\"\n",
               static_cast<double>(tip_x), static_cast<double>(tip_y), handled, clicked);
  ST_CHECK(handled);
  ST_CHECK_EQ(clicked, std::string("target-hash"));
}
