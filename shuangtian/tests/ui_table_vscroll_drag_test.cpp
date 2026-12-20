/// `Table` 的**竖向滚动条可拖动**。
///
/// ## 守的是什么
///
/// 滚动条曾经**只有绘制、没有事件处理**：`paint` 里算出滑块矩形并画出来，
/// 而 `on_event` 里一个字都没提。于是它看起来是个滑块，却完全拖不动
/// （用户原话：“这个滑块不能拖动”）。
///
/// 这比“根本没有滚动条”更糟：后者会让人去用滚轮，前者让人以为界面卡死了。
///
/// ## 判据
///
/// 1. 按下滑块 → `dragging_scrollbar()` 为真，且 `scroll_y` 不变（抓住而不是跳）；
/// 2. 向下拖 → `scroll_y` 增大；
/// 3. 松手 → 不再 dragging。
///
/// 还要钉住两个“易错但不会报错”的点：
/// - **抓取偏移**：按下滑块中部再拖，滑块不该跳到指针中心（要保相对位置）；
/// - **几何同源**：拖拽命中与绘制必须读同一个 `vscroll_thumb_rect()`
///   （各算一套就会“看得见滑块却拖不动”，同类缺陷在悬空箭头上已踩过）。
#include <memory>
#include <string>
#include <vector>
#include <format>

#include "st/core/log.hpp"
#include "st/math/geometry.hpp"
#include "st/test/test.hpp"
#include "st/ui/components/data/table.hpp"
#include "st/ui/style/theme.hpp"

namespace {

using st::math::Point;
using st::math::Rect;
using st::ui::Table;
using st::ui::TableColumn;
using st::ui::Theme;

constexpr int kCanvasW = 420;
constexpr int kCanvasH = 400;

/// 造一张足够长、能出竖向滚动条的表。
[[nodiscard]] auto make_long_table(std::size_t rows) -> std::unique_ptr<Table> {
  std::vector<TableColumn> columns{TableColumn{.name = "提交信息", .width = 300.0f}};
  auto table = std::make_unique<Table>(std::move(columns));
  table->set_row_height(28.0f);
  for (std::size_t index = 0; index < rows; ++index) {
    table->add_row({std::format("commit {}", index)});
  }
  return table;
}

/// 发一个事件（返回是否被处理）。
[[nodiscard]] auto send(Table& table, const Theme& theme, st::ui::EventKind kind, Point at,
                        int button = 1) -> bool {
  st::ui::RenderContext context{theme, nullptr, 0.0};
  st::ui::Event event{};
  event.kind = kind;
  event.position = at;
  event.button = button;
  return table.on_event(context, event);
}

}  // namespace

/// **拖滑块会滚动**：按下 → 拖 → 松手，`scroll_y` 真的变了。
///
/// 没有这条时，「滚动条只有绘制」这个缺陷可以一直存在——因为它不报错、
/// 也不影响任何属性面的值。
ST_TEST(table_vscroll_thumb_drags) {
  const Theme theme = Theme::dark();
  auto table = make_long_table(200);
  st::ui::RenderContext context{theme, nullptr, 0.0};
  table->apply_theme(theme);
  table->arrange(context, Rect{0.0f, 0.0f, 380.0f, 200.0f});

  // 几何一律读组件自己的（与绘制同源），不在用例里重算。
  const Rect thumb = table->vscroll_thumb_rect();
  ST_REQUIRE(thumb.width > 0.0f);   // 内容超高，必须有滚动条
  ST_REQUIRE(table->max_scroll_y() > 0.0f);

  const Point grab{thumb.x + thumb.width * 0.5f, thumb.y + thumb.height * 0.5f};
  const float before = table->scroll_offset_y();
  ST_CHECK(send(*table, theme, st::ui::EventKind::MouseDown, grab));
  ST_CHECK(table->dragging_scrollbar());
  // 抓住不放：偏移不该动（滑块不该“跳到指针处”）。
  ST_CHECK(std::abs(table->scroll_offset_y() - before) < 0.5f);

  // 向下拖到轨道底部附近。
  const float step = (table->bounds().height - table->header_height()) * 0.5f;
  (void)send(*table, theme, st::ui::EventKind::MouseMove,
             Point{grab.x, grab.y + step});
  const float after_drag = table->scroll_offset_y();
  st::log::out("[table] 拖拽：scroll_y {:.1f} -> {:.1f}（步长 {:.1f}）\n",
               static_cast<double>(before), static_cast<double>(after_drag),
               static_cast<double>(step));
  ST_CHECK(after_drag > before);

  // 松手：不再 dragging。
  ST_CHECK(send(*table, theme, st::ui::EventKind::MouseUp,
                Point{grab.x, grab.y + step}));
  ST_CHECK(!table->dragging_scrollbar());
}

/// **反方向也能拖**：向下拖了再向上拖，偏移要变小。
///
/// 为何单独一条：只测“变了”会被“永远往一个方向跑”的实现蒙过去
/// （方向写反时偏移仍在变，只是反了）。
ST_TEST(table_vscroll_thumb_drags_back_up) {
  const Theme theme = Theme::dark();
  auto table = make_long_table(200);
  st::ui::RenderContext context{theme, nullptr, 0.0};
  table->apply_theme(theme);
  table->arrange(context, Rect{0.0f, 0.0f, 380.0f, 200.0f});

  const Rect thumb = table->vscroll_thumb_rect();
  ST_REQUIRE(thumb.width > 0.0f);
  const Point grab{thumb.x + thumb.width * 0.5f, thumb.y + thumb.height * 0.5f};
  const float track = table->bounds().height - table->header_height();

  ST_REQUIRE(send(*table, theme, st::ui::EventKind::MouseDown, grab));
  (void)send(*table, theme, st::ui::EventKind::MouseMove, Point{grab.x, grab.y + track * 0.6f});
  const float low = table->scroll_offset_y();
  ST_REQUIRE(low > 0.0f);
  // 拖回去（往上）
  (void)send(*table, theme, st::ui::EventKind::MouseMove, Point{grab.x, grab.y - track * 0.3f});
  const float high = table->scroll_offset_y();
  st::log::out("[table] 拖回：{:.1f} -> {:.1f}\n", static_cast<double>(low),
               static_cast<double>(high));
  ST_CHECK(high < low);
  (void)send(*table, theme, st::ui::EventKind::MouseUp, Point{grab.x, grab.y - track * 0.3f});
}

/// **滑块的可拖区域在表内右缘**：这是“几何同源”的独立判据。
///
/// 只测“拖了会动”不够：若命中区与绘制各算一套，两边一起偏移仍然自洽，
/// 用户却拖的是别的位置。这里独立断言滑块落在右缘一条窄带里。
ST_TEST(table_vscroll_thumb_sits_at_right_edge) {
  const Theme theme = Theme::dark();
  auto table = make_long_table(200);
  st::ui::RenderContext context{theme, nullptr, 0.0};
  table->apply_theme(theme);
  table->arrange(context, Rect{0.0f, 0.0f, 380.0f, 200.0f});

  const Rect thumb = table->vscroll_thumb_rect();
  ST_REQUIRE(thumb.width > 0.0f);
  const Rect box = table->bounds();
  st::log::out("[table] 滑块 x={:.1f} w={:.1f}；表右缘={:.1f}\n", static_cast<double>(thumb.x),
               static_cast<double>(thumb.width), static_cast<double>(box.right()));
  // 滑块右缘贴近表右缘（留 2px 边距）；整块都在表内。
  ST_CHECK(thumb.right() <= box.right() + 0.5f);
  ST_CHECK(thumb.right() >= box.right() - 6.0f);
  // 且窄（是滚动条，不是装饰大块）。
  ST_CHECK(thumb.width <= 8.0f);
}
