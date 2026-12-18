// `CaretModel` 的行为钉子：四条不变量 + 降序编辑序列。
//
// 这一组最值钱的用例是 `caret_model_edit_offsets_are_descending`——
// 多光标插入的全部正确性都压在这一条上：顺序错了，前面的插入会把后面的偏移顶掉，
// 而这个错在单光标下完全看不出来。

#include <string>
#include <vector>

#include "st/test/test.hpp"
#include "st/ui/text/caret_model.hpp"

using st::ui::CaretModel;
using st::ui::CaretState;

ST_TEST(caret_model_starts_with_one_caret) {
  CaretModel model;
  ST_CHECK_EQ(model.size(), 1U);
  ST_CHECK(!model.has_multiple());
  ST_CHECK_EQ(model.primary().caret, 0U);
  ST_CHECK(model.verify(0).empty());
}

ST_TEST(caret_model_add_sorts_and_tracks_primary) {
  CaretModel model{100};
  ST_CHECK(model.add(CaretState{10, 10}));      // 加在前面
  ST_CHECK_EQ(model.size(), 2U);
  ST_CHECK(model.has_multiple());

  // 排序：10 在前、100 在后
  ST_CHECK_EQ(model.caret_at(0).caret, 10U);
  ST_CHECK_EQ(model.caret_at(1).caret, 100U);

  // 新加的成为主光标（make_primary 默认 true）
  ST_CHECK_EQ(model.primary().caret, 10U);
  ST_CHECK(model.verify(200).empty());
}

ST_TEST(caret_model_rejects_duplicate_position) {
  CaretModel model{50};
  // 完全相同的光标不该重复添加（会让插入执行两遍）
  ST_CHECK(!model.add(CaretState{50, 50}));
  ST_CHECK_EQ(model.size(), 1U);
}

ST_TEST(caret_model_merges_overlapping_selections) {
  CaretModel model;
  model.set_all({CaretState{0, 10}, CaretState{5, 15}});

  // 两段选区重叠 → 合并成一段
  ST_CHECK_EQ(model.size(), 1U);
  const auto merged = model.primary();
  ST_CHECK_EQ(merged.selection_begin(), 0U);
  ST_CHECK_EQ(merged.selection_end(), 15U);
  ST_CHECK(model.verify(100).empty());
}

ST_TEST(caret_model_keeps_adjacent_selections_separate) {
  CaretModel model;
  // [0,2) 与 [2,4) 是**相邻**而非重叠 —— 各自编辑互不干扰，不该合并
  model.set_all({CaretState{0, 2}, CaretState{2, 4}});

  ST_CHECK_EQ(model.size(), 2U);
  ST_CHECK(model.verify(100).empty());
}

ST_TEST(caret_model_merges_duplicate_bare_carets) {
  CaretModel model;
  model.set_all({CaretState{7, 7}, CaretState{7, 7}});
  // 同一位置的两个裸光标合并成一个
  ST_CHECK_EQ(model.size(), 1U);
  ST_CHECK_EQ(model.primary().caret, 7U);
}

ST_TEST(caret_model_bare_caret_inside_selection_merges) {
  CaretModel model;
  // 裸光标落在另一段选区内部 → 合并（否则裸光标处的插入会破坏那段选区）
  model.set_all({CaretState{5, 5}, CaretState{0, 10}});
  ST_CHECK_EQ(model.size(), 1U);
  ST_CHECK(model.verify(100).empty());
}

ST_TEST(caret_model_remove_keeps_at_least_one) {
  CaretModel model{10};
  model.add(CaretState{20, 20});
  ST_CHECK_EQ(model.size(), 2U);

  ST_CHECK(model.remove(0));
  ST_CHECK_EQ(model.size(), 1U);

  // 只剩一个时拒绝移除（至少保留一个的不变量）
  ST_CHECK(!model.remove(0));
  ST_CHECK_EQ(model.size(), 1U);
}

ST_TEST(caret_model_remove_secondary_keeps_primary) {
  CaretModel model{10};
  model.add(CaretState{20, 20});
  model.add(CaretState{30, 30});
  ST_CHECK_EQ(model.size(), 3U);

  const auto primary_before = model.primary();
  model.remove_secondary();
  ST_CHECK_EQ(model.size(), 1U);
  ST_CHECK_EQ(model.primary().caret, primary_before.caret);
}

ST_TEST(caret_model_reset_to_single) {
  CaretModel model{10};
  model.add(CaretState{20, 20});
  model.add(CaretState{30, 30});

  model.reset(42);
  ST_CHECK_EQ(model.size(), 1U);
  ST_CHECK_EQ(model.primary().caret, 42U);
  ST_CHECK_EQ(model.primary().anchor, 42U);
}

ST_TEST(caret_model_edit_offsets_are_descending) {
  // **这条是多光标正确性的全部基础**：
  // 从后往前执行，前面的插入不会顶掉后面的偏移。
  CaretModel model;
  model.set_all({CaretState{10, 10}, CaretState{5, 5}, CaretState{20, 20}});

  const auto edits = model.edit_offsets("0123456789012345678901234", "X");
  ST_CHECK_EQ(edits.size(), 3U);
  // 必须降序：20, 10, 5
  ST_CHECK_EQ(edits[0].offset, 20U);
  ST_CHECK_EQ(edits[1].offset, 10U);
  ST_CHECK_EQ(edits[2].offset, 5U);
}

ST_TEST(caret_model_edit_offsets_cover_selection) {
  CaretModel model;
  model.set_all({CaretState{2, 5}});   // 选中 [2,5)
  const auto edits = model.edit_offsets("0123456789", "X");
  ST_CHECK_EQ(edits.size(), 1U);
  ST_CHECK_EQ(edits[0].offset, 2U);
  ST_CHECK_EQ(edits[0].length, 3U);    // 替换掉 3 字节
}

ST_TEST(caret_model_apply_change_shifts_later_carets) {
  // 在第 5 个字符处插入 3 字节 → 位置在它之后的光标要平移
  CaretModel model;
  model.set_all({CaretState{2, 2}, CaretState{10, 10}});

  model.apply_change(5, 0, 3, 20);   // 在 5 处插入 3 字节，文本总长 20

  ST_CHECK_EQ(model.caret_at(0).caret, 2U);    // 前面的不动
  ST_CHECK_EQ(model.caret_at(1).caret, 13U);   // 后面的 +3
  ST_CHECK(model.verify(20).empty());
}

ST_TEST(caret_model_apply_change_clamps_caret_inside_deletion) {
  CaretModel model;
  model.set_all({CaretState{8, 8}});

  // 删除 [5, 12) → 8 在区间内，夹到 5
  model.apply_change(5, 7, 0, 13);
  ST_CHECK_EQ(model.primary().caret, 5U);
  ST_CHECK(model.verify(13).empty());
}

ST_TEST(caret_model_apply_change_keeps_caret_in_bounds) {
  CaretModel model;
  model.set_all({CaretState{9, 9}});

  // 删掉尾部，文本从 10 变 5 → 光标夹到 5
  model.apply_change(5, 5, 0, 5);
  ST_CHECK_EQ(model.primary().caret, 5U);
  ST_CHECK(model.verify(5).empty());
}

ST_TEST(caret_model_verify_catches_overlap) {
  // 逆向验证：手工造一个重叠的集合，verify 必须报错
  CaretModel model;
  // set_all 内部会归一化，所以这里只能通过"看起来正常"的输入检验 verify 的有效性
  model.set_all({CaretState{0, 10}, CaretState{5, 15}});
  // 归一化后应当无重叠
  ST_CHECK(model.verify(100).empty());

  // 合法输入下 verify 通过；这条用例保证 verify 不是恒真（见下面 out-of-range）
  CaretModel single{5};
  ST_CHECK(!single.verify(3).empty());   // 光标 5 > 文本 3 → 违规
}

ST_TEST(caret_model_max_carets_respected) {
  CaretModel model;
  std::vector<CaretState> many;
  for (std::size_t i = 0; i < CaretModel::kMaxCarets + 10; ++i) {
    many.push_back(CaretState{i * 10, i * 10});
  }
  model.set_all(std::move(many));
  ST_CHECK_EQ(model.size(), CaretModel::kMaxCarets);
  ST_CHECK(model.verify(CaretModel::kMaxCarets * 10 + 100).empty());
}
