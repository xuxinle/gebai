// `LineStore` 的行为钉子：行属性只有一份、平移只有一个入口。
//
// 这些用例直接对应重写前的几起实测缺陷：
//   · "撤销后填充身份全丢"     → 行数变化后属性必须跟着平移，不能丢
//   · "接受变更后缺行变空行"   → 行数还原后属性也要还原
//   · "行号显示错位"           → display_number 的三态（真实号 / 不显示 / 指定号）

#include <string>

#include "st/test/test.hpp"
#include "st/ui/text/line_store.hpp"
#include "st/ui/text/text_view.hpp"

using st::ui::LineMarkData;
using st::ui::LineMarkKind;
using st::ui::LineStore;
using st::ui::TextView;

namespace {

auto make_mark(LineMarkKind kind, std::size_t display = st::ui::kUseRealLineNumber)
    -> LineMarkData {
  LineMarkData data;
  data.kind = kind;
  data.display_number = display;
  return data;
}

}  // namespace

ST_TEST(line_store_default_is_empty) {
  LineStore store;
  ST_CHECK(store.empty());
  ST_CHECK_EQ(store.size(), 0U);
  ST_CHECK(store.mark_at(1) == nullptr);
}

ST_TEST(line_store_set_and_read) {
  LineStore store;
  store.set(3, make_mark(LineMarkKind::Added));
  ST_CHECK(!store.empty());
  ST_CHECK_EQ(store.size(), 1U);

  const auto* mark = store.mark_at(3);
  ST_CHECK(mark != nullptr);
  if (mark != nullptr) {
    ST_CHECK(mark->kind == LineMarkKind::Added);
  }
  ST_CHECK(store.mark_at(2) == nullptr);
}

ST_TEST(line_store_set_default_data_erases) {
  LineStore store;
  store.set(3, make_mark(LineMarkKind::Added));
  // 设为"全默认"等价于清除——稀疏表不该为默认值占位
  store.set(3, LineMarkData{});
  ST_CHECK(store.empty());
}

ST_TEST(line_store_display_number_three_states) {
  LineStore store;
  // 1) 未设置 → 用真实行号
  ST_CHECK_EQ(store.display_number(7), 7U);
  // 2) 显式指定 → 用指定值（差异视图显示"对侧那一行的行号"）
  store.set(7, make_mark(LineMarkKind::Added, 42));
  ST_CHECK_EQ(store.display_number(7), 42U);
  // 3) 不显示
  store.set(7, make_mark(LineMarkKind::Added, st::ui::kNoLineNumber));
  ST_CHECK_EQ(store.display_number(7), st::ui::kNoLineNumber);
}

ST_TEST(line_store_line_zero_is_ignored) {
  // 行号 1 基；0 是"没有这一行"的哨兵，静默忽略而不是写进表里（防后续错位）
  LineStore store;
  store.set(0, make_mark(LineMarkKind::Added));
  ST_CHECK(store.empty());
}

ST_TEST(line_store_apply_change_same_line_count_keeps_all) {
  TextView view{"a\nb\nc"};
  LineStore store;
  store.set(1, make_mark(LineMarkKind::Added));
  store.set(3, make_mark(LineMarkKind::Removed));

  // 行内编辑（行数不变）
  view.insert(1, "X");
  const auto change = TextView::Change{1, 0, 1, 3, 3, 0};
  store.apply_change(change);

  ST_CHECK_EQ(store.size(), 2U);
  ST_CHECK(store.mark_at(1) != nullptr);
  ST_CHECK(store.mark_at(3) != nullptr);
}

ST_TEST(line_store_apply_change_shifts_lines_after_insert) {
  // 在第 1 行行尾插入换行 → 原来第 2、3 行变成第 3、4 行
  LineStore store;
  store.set(1, make_mark(LineMarkKind::Added));
  store.set(2, make_mark(LineMarkKind::Removed));
  store.set(3, make_mark(LineMarkKind::Modified));

  // old_line = 0（0 基，变更发生在第 1 行）；old 3 行 → new 4 行
  store.apply_change(TextView::Change{1, 0, 1, 3, 4, 0});

  // 第 1 行（变更所在行）保留
  ST_CHECK(store.mark_at(1) != nullptr);
  // 原来的第 2、3 行平移到 3、4
  ST_CHECK(store.mark_at(2) == nullptr);
  ST_CHECK(store.mark_at(3) != nullptr);
  ST_CHECK(store.mark_at(4) != nullptr);
  if (const auto* mark = store.mark_at(3)) {
    ST_CHECK(mark->kind == LineMarkKind::Removed);
  }
  if (const auto* mark = store.mark_at(4)) {
    ST_CHECK(mark->kind == LineMarkKind::Modified);
  }
}

ST_TEST(line_store_apply_change_shifts_lines_after_delete) {
  LineStore store;
  store.set(1, make_mark(LineMarkKind::Added));
  store.set(4, make_mark(LineMarkKind::Removed));

  // 删除第 2 行 → 4 行变 3 行，原第 4 行变第 3 行
  store.apply_change(TextView::Change{2, 2, 0, 4, 3, 1});

  ST_CHECK(store.mark_at(1) != nullptr);
  ST_CHECK(store.mark_at(4) == nullptr);
  ST_CHECK(store.mark_at(3) != nullptr);
}

ST_TEST(line_store_apply_change_drops_lines_out_of_range) {
  LineStore store;
  store.set(1, make_mark(LineMarkKind::Added));
  store.set(5, make_mark(LineMarkKind::Removed));

  // 5 行删到 2 行：第 5 行不再存在 → 丢弃
  store.apply_change(TextView::Change{10, 30, 0, 5, 2, 1});

  ST_CHECK(store.mark_at(1) != nullptr);
  ST_CHECK(store.mark_at(5) == nullptr);
  ST_CHECK_EQ(store.size(), 1U);
}

ST_TEST(line_store_invariant_check_catches_out_of_range_line) {
  LineStore store;
  store.set(10, make_mark(LineMarkKind::Added));

  // 行数只有 5 时，第 10 行是违规
  const auto violation = store.find_invariant_violation(5);
  ST_CHECK(!violation.empty());

  // 行数 10 时合法
  ST_CHECK(store.find_invariant_violation(10).empty());
}

ST_TEST(line_store_lines_returns_sorted_keys) {
  LineStore store;
  store.set(9, make_mark(LineMarkKind::Added));
  store.set(2, make_mark(LineMarkKind::Added));
  store.set(5, make_mark(LineMarkKind::Added));

  const auto lines = store.lines();
  ST_CHECK_EQ(lines.size(), 3U);
  ST_CHECK_EQ(lines[0], 2U);
  ST_CHECK_EQ(lines[1], 5U);
  ST_CHECK_EQ(lines[2], 9U);
}
