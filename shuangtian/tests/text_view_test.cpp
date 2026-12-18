// `TextView` 的行为钉子：行口径、编辑、撤销、变更描述。
//
// 这些用例是重写的安全网——任何一条红了都说明新文本模型与预期不符，
// 而所有上层（LineStore / LayoutEngine / 编辑器 / 差异视图）都建立在它之上。

#include <string>
#include <vector>

#include "st/ui/text/text_view.hpp"
#include "st/test/test.hpp"

using st::ui::TextView;
using st::ui::count_newlines;

namespace {

/// 收集一段时间内的全部 Change（用于断言"每条编辑恰好通知一次、内容正确"）。
struct ChangeLog {
  std::vector<TextView::Change> entries{};
  std::size_t subscribe(TextView& view) {
    return view.on_change([this](const TextView::Change& change) {
      entries.push_back(change);
    });
  }
};

}  // namespace

ST_TEST(text_view_line_count_follows_newline_plus_one) {
  // 全框架唯一的行口径：空文本也是 1 行（光标停在那唯一的空行上）。
  {
    TextView view{""};
    ST_CHECK_EQ(view.line_count(), 1U);
    ST_CHECK_EQ(view.line_text(0), std::string_view{});
  }
  {
    TextView view{"a"};
    ST_CHECK_EQ(view.line_count(), 1U);
    ST_CHECK_EQ(view.line_text(0), std::string_view{"a"});
  }
  {
    TextView view{"a\n"};
    ST_CHECK_EQ(view.line_count(), 2U);
    ST_CHECK_EQ(view.line_text(0), std::string_view{"a"});
    ST_CHECK_EQ(view.line_text(1), std::string_view{});
  }
  {
    TextView view{"a\nb"};
    ST_CHECK_EQ(view.line_count(), 2U);
    ST_CHECK_EQ(view.line_text(1), std::string_view{"b"});
  }
  {
    TextView view{"\n\n\n"};
    ST_CHECK_EQ(view.line_count(), 4U);
  }
}

ST_TEST(text_view_line_span_excludes_newline) {
  TextView view{"ab\ncd\n"};
  ST_CHECK_EQ(view.line_count(), 3U);
  const auto first = view.line_span(0);
  ST_CHECK_EQ(first.begin, 0U);
  ST_CHECK_EQ(first.end, 2U);
  ST_CHECK_EQ(first.size(), 2U);
  const auto second = view.line_span(1);
  ST_CHECK_EQ(second.begin, 3U);
  ST_CHECK_EQ(second.end, 5U);
  const auto third = view.line_span(2);
  ST_CHECK_EQ(third.begin, 6U);
  ST_CHECK_EQ(third.end, 6U);
}

ST_TEST(text_view_offset_and_line_column_round_trip) {
  TextView view{"abc\nde\nf"};
  // offset 在行内
  ST_CHECK_EQ(view.line_column(1).first, 0U);
  ST_CHECK_EQ(view.line_column(1).second, 1U);
  // offset 正好落在 '\n' 上 → 属于它前面那一行
  ST_CHECK_EQ(view.line_column(3).first, 0U);
  ST_CHECK_EQ(view.line_column(3).second, 3U);
  // offset 在第二行首
  ST_CHECK_EQ(view.line_column(4).first, 1U);
  ST_CHECK_EQ(view.line_column(4).second, 0U);

  // 往返
  for (std::size_t offset = 0; offset <= view.size(); ++offset) {
    const auto [line, column] = view.line_column(offset);
    ST_CHECK_EQ(view.offset_of(line, column), offset);
  }
}

ST_TEST(text_view_insert_notifies_once_with_accurate_change) {
  TextView view{"ab"};
  ChangeLog log;
  log.subscribe(view);

  view.insert(1, "XY");

  ST_CHECK_EQ(view.text(), std::string{"aXYb"});
  ST_CHECK_EQ(log.entries.size(), 1U);
  if (!log.entries.empty()) {
    const auto& change = log.entries.front();
    ST_CHECK_EQ(change.offset, 1U);
    ST_CHECK_EQ(change.removed, 0U);
    ST_CHECK_EQ(change.inserted, 2U);
    ST_CHECK_EQ(change.old_line_count, 1U);
    ST_CHECK_EQ(change.new_line_count, 1U);
  }
}

ST_TEST(text_view_insert_newline_reports_old_line) {
  TextView view{"ab\ncd"};
  ChangeLog log;
  log.subscribe(view);

  // 在第二行中间插一个换行 → 三行
  view.insert(4, "\n");

  ST_CHECK_EQ(view.line_count(), 3U);
  ST_CHECK_EQ(log.entries.size(), 1U);
  if (!log.entries.empty()) {
    const auto& change = log.entries.front();
    ST_CHECK_EQ(change.old_line_count, 2U);
    ST_CHECK_EQ(change.new_line_count, 3U);
    // 变更发生在**旧文本**的第 1 行（0 基）——正是 LineStore 平移需要的分界
    ST_CHECK_EQ(change.old_line, 1U);
  }
}

ST_TEST(text_view_erase_and_replace) {
  TextView view{"hello world"};
  ST_CHECK_EQ(view.erase(5, 6), 6U);
  ST_CHECK_EQ(view.text(), std::string{"hello"});

  ST_CHECK_EQ(view.replace(0, 5, "HI"), true);
  ST_CHECK_EQ(view.text(), std::string{"HI"});

  // 内容相同 → 不返回改动（避免把撤销栈塞满）
  ST_CHECK_EQ(view.replace(0, 2, "HI"), false);
  ST_CHECK_EQ(view.text(), std::string{"HI"});
}

ST_TEST(text_view_undo_redo_restores_text_exactly) {
  TextView view{"a\nb\nc"};
  std::size_t cursor_after_undo = 999;
  view.on_undo_redo([&](std::size_t cursor) { cursor_after_undo = cursor; });

  view.insert(2, "XY");
  ST_CHECK_EQ(view.text(), std::string{"a\nXYb\nc"});

  ST_CHECK_EQ(view.undo(), true);
  ST_CHECK_EQ(view.text(), std::string{"a\nb\nc"});
  ST_CHECK_EQ(cursor_after_undo, 2U);

  ST_CHECK_EQ(view.redo(), true);
  ST_CHECK_EQ(view.text(), std::string{"a\nXYb\nc"});

  ST_CHECK_EQ(view.undo(), true);
  ST_CHECK_EQ(view.text(), std::string{"a\nb\nc"});
}

ST_TEST(text_view_undo_multi_line_edit_restores_line_count) {
  // 这正是重写前"撤销后缺行变空行"的镜像：撤销必须把行数也还原。
  // "A\nB\nC\nD" 的字节：0='A' 1='\n' 2='B' 3='\n' 4='C' 5='\n' 6='D'
  TextView view{"A\nB\nC\nD"};
  const auto before_lines = view.line_count();
  ST_CHECK_EQ(before_lines, 4U);

  view.erase(2, 2);   // 删掉 "B\n" → "A\nC\nD"（3 行）
  ST_CHECK_EQ(view.text(), std::string{"A\nC\nD"});
  ST_CHECK_EQ(view.line_count(), 3U);

  ST_CHECK_EQ(view.undo(), true);
  ST_CHECK_EQ(view.text(), std::string{"A\nB\nC\nD"});
  ST_CHECK_EQ(view.line_count(), before_lines);
}

ST_TEST(text_view_set_text_clears_undo) {
  TextView view{"abc"};
  view.insert(3, "d");
  ST_CHECK_EQ(view.undo_depth(), 1U);

  view.set_text("xyz");
  ST_CHECK_EQ(view.undo_depth(), 0U);
  ST_CHECK_EQ(view.redo_depth(), 0U);
  ST_CHECK_EQ(view.undo(), false);
}

ST_TEST(text_view_merge_group_collapses_typing) {
  TextView view{""};
  view.begin_merge_group(1, 1000);
  view.insert(0, "a");
  view.insert(1, "b");
  view.insert(2, "c");
  view.end_merge_group();

  ST_CHECK_EQ(view.text(), std::string{"abc"});
  // 三次相邻插入合并成一步撤销
  ST_CHECK_EQ(view.undo_depth(), 1U);
  ST_CHECK_EQ(view.undo(), true);
  ST_CHECK_EQ(view.text(), std::string{});
}

ST_TEST(text_view_count_newlines_helper) {
  ST_CHECK_EQ(count_newlines(""), 0U);
  ST_CHECK_EQ(count_newlines("a"), 0U);
  ST_CHECK_EQ(count_newlines("a\n"), 1U);
  ST_CHECK_EQ(count_newlines("\n\n"), 2U);
}
