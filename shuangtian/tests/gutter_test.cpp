// `Gutter` 的行为钉子：列是声明式装配的，各列自己算宽度/画/判命中。
//
// 这组用例锁住的是"加一类新标记不改编辑器"这个结构性质：
// 宽度按需、隐藏列不占位、命中归画它的那一列。

#include <string>
#include <vector>

#include "st/test/test.hpp"
#include "st/ui/text/gutter.hpp"
#include "st/ui/text/layout_engine.hpp"
#include "st/ui/text/line_store.hpp"
#include "st/ui/text/text_view.hpp"

using st::ui::Gutter;
using st::ui::GutterArea;

namespace {

/// 造一个固定宽度的测试列。
auto make_area(std::string id, float width, bool visible = true) -> GutterArea {
  GutterArea area;
  area.id = std::move(id);
  area.width = [width]() { return width; };
  area.show_if = [visible]() { return visible; };
  return area;
}

}  // namespace

ST_TEST(gutter_empty_has_zero_width) {
  Gutter gutter;
  ST_CHECK_EQ(gutter.total_width(), 0.0F);
  ST_CHECK_EQ(gutter.area_count(), 0U);
}

ST_TEST(gutter_total_width_sums_areas) {
  Gutter gutter;
  gutter.add(make_area("a", 10.0F));
  gutter.add(make_area("b", 25.0F));
  gutter.add(make_area("c", 5.0F));

  ST_CHECK_EQ(gutter.total_width(), 40.0F);
  ST_CHECK_EQ(gutter.area_count(), 3U);
}

ST_TEST(gutter_hidden_area_takes_no_space) {
  Gutter gutter;
  gutter.add(make_area("visible", 10.0F));
  gutter.add(make_area("hidden", 50.0F, false));

  ST_CHECK_EQ(gutter.total_width(), 10.0F);
  // 隐藏列在 `area_x` 里也不占位置
  ST_CHECK_EQ(gutter.area_x("hidden"), 10.0F);   // 落在末尾
}

ST_TEST(gutter_zero_width_area_is_invisible) {
  Gutter gutter;
  gutter.add(make_area("zero", 0.0F));
  gutter.add(make_area("real", 12.0F));

  ST_CHECK_EQ(gutter.total_width(), 12.0F);
  // 宽度 0 的列不会被 area_at 命中
  const auto* hit = gutter.area_at(0.0F);
  ST_CHECK(hit != nullptr);
  if (hit != nullptr) {
    ST_CHECK_EQ(hit->id, std::string{"real"});
  }
}

ST_TEST(gutter_area_x_is_cumulative) {
  Gutter gutter;
  gutter.add(make_area("first", 10.0F));
  gutter.add(make_area("second", 20.0F));
  gutter.add(make_area("third", 30.0F));

  ST_CHECK_EQ(gutter.area_x("first"), 0.0F);
  ST_CHECK_EQ(gutter.area_x("second"), 10.0F);
  ST_CHECK_EQ(gutter.area_x("third"), 30.0F);
  ST_CHECK_EQ(gutter.area_x("missing"), 60.0F);   // 未知 id → 总宽
}

ST_TEST(gutter_area_at_finds_correct_column) {
  Gutter gutter;
  gutter.add(make_area("first", 10.0F));
  gutter.add(make_area("second", 20.0F));

  const auto* a = gutter.area_at(5.0F);    // 第一列中间
  ST_CHECK(a != nullptr);
  if (a != nullptr) {
    ST_CHECK_EQ(a->id, std::string{"first"});
  }

  const auto* b = gutter.area_at(15.0F);   // 第二列中间
  ST_CHECK(b != nullptr);
  if (b != nullptr) {
    ST_CHECK_EQ(b->id, std::string{"second"});
  }

  // 边界：第一列右缘（10.0）属于第二列
  const auto* edge = gutter.area_at(10.0F);
  ST_CHECK(edge != nullptr);
  if (edge != nullptr) {
    ST_CHECK_EQ(edge->id, std::string{"second"});
  }

  // 超出总宽 → 无命中
  ST_CHECK(gutter.area_at(999.0F) == nullptr);
}

ST_TEST(gutter_add_same_id_replaces_not_duplicates) {
  Gutter gutter;
  gutter.add(make_area("numbers", 10.0F));
  gutter.add(make_area("numbers", 42.0F));

  ST_CHECK_EQ(gutter.area_count(), 1U);
  ST_CHECK_EQ(gutter.total_width(), 42.0F);
}

ST_TEST(gutter_remove_by_id) {
  Gutter gutter;
  gutter.add(make_area("keep", 10.0F));
  gutter.add(make_area("drop", 20.0F));

  ST_CHECK(gutter.remove("drop"));
  ST_CHECK_EQ(gutter.area_count(), 1U);
  ST_CHECK_EQ(gutter.total_width(), 10.0F);

  // 再删一次 → false
  ST_CHECK(!gutter.remove("drop"));
}

ST_TEST(gutter_find_returns_mutable_area) {
  Gutter gutter;
  gutter.add(make_area("numbers", 10.0F));

  auto* area = gutter.find("numbers");
  ST_CHECK(area != nullptr);
  if (area != nullptr) {
    // 可以就地改（宿主调参不必重建整列）
    area->width = []() { return 99.0F; };
    ST_CHECK_EQ(gutter.total_width(), 99.0F);
  }
  ST_CHECK(gutter.find("nope") == nullptr);
}

ST_TEST(gutter_hit_test_is_per_area) {
  Gutter gutter;

  auto first = make_area("first", 10.0F);
  first.hit_test = [](float local_x, std::size_t row) {
    (void)local_x;
    return row == 3;   // 只在第 3 行消费
  };
  gutter.add(std::move(first));

  auto second = make_area("second", 20.0F);
  second.hit_test = [](float local_x, std::size_t row) {
    (void)row;
    return local_x > 5.0F;
  };
  gutter.add(std::move(second));

  // 第一列：只认第 3 行
  ST_CHECK(gutter.hit_test(5.0F, 3));
  ST_CHECK(!gutter.hit_test(5.0F, 4));

  // 第二列：只看 x（局部坐标 x-10 > 5 → 屏幕 x > 15）
  ST_CHECK(gutter.hit_test(20.0F, 0));
  ST_CHECK(!gutter.hit_test(12.0F, 0));
}

ST_TEST(gutter_hit_test_without_area_returns_false) {
  Gutter gutter;
  gutter.add(make_area("plain", 10.0F));   // 没有 hit_test
  ST_CHECK(!gutter.hit_test(5.0F, 0));
  ST_CHECK(!gutter.hit_test(999.0F, 0));   // 落在空白
}

ST_TEST(gutter_cursor_hint_comes_from_area) {
  Gutter gutter;
  auto area = make_area("pointer_area", 10.0F);
  area.cursor_hint = [](std::size_t row) {
    return row == 0 ? std::string{"pointer"} : std::string{};
  };
  gutter.add(std::move(area));

  ST_CHECK_EQ(gutter.cursor_hint(5.0F, 0), std::string{"pointer"});
  ST_CHECK_EQ(gutter.cursor_hint(5.0F, 1), std::string{});
  ST_CHECK_EQ(gutter.cursor_hint(99.0F, 0), std::string{});   // 无列
}

ST_TEST(gutter_width_is_recomputed_not_cached) {
  // 关键性质：宽度按需算。行号列宽度依赖最大行号位数，
  // 文本变长后必须立刻反映（重写前靠缓存，滚动到第 100 行时列会突然变宽）。
  std::size_t simulated_line_count = 9;
  Gutter gutter;
  GutterArea area;
  area.id = "dynamic";
  area.width = [&simulated_line_count]() {
    return simulated_line_count >= 100 ? 40.0F : 20.0F;
  };
  gutter.add(std::move(area));

  ST_CHECK_EQ(gutter.total_width(), 20.0F);
  simulated_line_count = 150;
  ST_CHECK_EQ(gutter.total_width(), 40.0F);   // 没有缓存，立即变
}

ST_TEST(gutter_install_line_numbers_reports_width) {
  st::ui::TextView text{"a\nb\nc"};
  st::ui::LayoutEngine layout;
  layout.set_char_width_override(8.0F);
  layout.rebuild(text);
  st::ui::LineStore store;

  Gutter gutter;
  gutter.install_line_numbers(&text, &store, &layout);

  // 3 行 → 1 位数 → 宽 = 1*8 + 6*2 = 20
  ST_CHECK(gutter.total_width() > 0.0F);
  ST_CHECK(gutter.find("line_numbers") != nullptr);
}

ST_TEST(gutter_install_change_bars_hidden_without_marks) {
  st::ui::LayoutEngine layout;
  layout.set_char_width_override(8.0F);
  st::ui::LineStore store;

  Gutter gutter;
  gutter.install_change_bars(&store, &layout);

  // 没有任何带色条的行 → 整列不占位置
  ST_CHECK_EQ(gutter.total_width(), 0.0F);

  // 加一条带色条的行 → 列出现
  st::ui::LineMarkData mark;
  mark.gutter_bar_color = 0xFF00FF00U;
  store.set(1, mark);
  ST_CHECK(gutter.total_width() > 0.0F);
}
