// 诊断查询面 + 滚动补全。
//
// 注意：`arrange` 需要 `RenderContext`（布局路径），测试里不搭。所以这里测的是
// **不依赖几何的公开行为**——诊断查询、开关语义、`scroll_by` 的夹取下限。
// 几何相关（可见行/最大滚动）由无头截图核对（见会话里的截图验证）。

#include <memory>
#include <string>
#include <vector>

#include "st/test/test.hpp"
#include "st/ui/components/editor/code_editor.hpp"

namespace {

auto make(std::string text) -> std::unique_ptr<st::ui::CodeEditor> {
  auto editor = std::make_unique<st::ui::CodeEditor>();
  editor->set_text(std::move(text));
  return editor;
}

auto diag(std::size_t line, std::size_t begin, std::size_t end, std::uint8_t severity,
          std::string message) -> st::ui::EditorDiagnostic {
  st::ui::EditorDiagnostic d;
  d.line = line;
  d.begin = begin;
  d.end = end;
  d.severity = severity;
  d.message = std::move(message);
  return d;
}

}  // namespace

// `severity_on_line`：无诊断 0；有则返回最严重（数值最小）的那级。
ST_TEST(diagnostics_severity_on_line) {
  auto editor = make("aaa\nbbb\nccc\n");
  editor->set_diagnostics({diag(2, 0, 3, 2, "warn"), diag(2, 1, 2, 1, "err")});
  ST_CHECK_EQ(editor->severity_on_line(2), 1);   // 最严重是 error
  ST_CHECK_EQ(editor->severity_on_line(1), 0);
  ST_CHECK_EQ(editor->severity_on_line(3), 0);
  ST_CHECK_EQ(editor->diagnostic_count_on_line(2), 2U);
}

// `diagnostic_at(offset)`：按（行, 列）命中；区间外回 nullptr。
ST_TEST(diagnostics_at_offset) {
  auto editor = make("aaa\nbbb\nccc\n");
  editor->set_diagnostics({diag(2, 1, 3, 1, "err")});
  const auto* hit = editor->diagnostic_at(5);   // 第 2 行第 1 列
  ST_CHECK(hit != nullptr);
  if (hit != nullptr) {
    ST_CHECK_EQ(hit->message, std::string{"err"});
  }
  ST_CHECK(editor->diagnostic_at(4) == nullptr);   // 第 2 行第 0 列，区间外
  ST_CHECK(editor->diagnostic_at(0) == nullptr);   // 第 1 行
}

// `begin == end` 视为整行（无具体范围时的惯例）
ST_TEST(diagnostics_whole_line_when_empty_range) {
  auto editor = make("aaa\nbbb\n");
  editor->set_diagnostics({diag(1, 0, 0, 2, "whole")});
  ST_CHECK(editor->diagnostic_at(0) != nullptr);
  ST_CHECK(editor->diagnostic_at(2) != nullptr);
}

// 重新设置诊断整体替换（旧的不残留）
ST_TEST(diagnostics_replace) {
  auto editor = make("aaa\nbbb\nccc\n");
  editor->set_diagnostics({diag(1, 0, 3, 1, "first")});
  ST_CHECK_EQ(editor->severity_on_line(1), 1);
  editor->set_diagnostics({diag(3, 0, 3, 2, "second")});
  ST_CHECK_EQ(editor->severity_on_line(1), 0);
  ST_CHECK_EQ(editor->severity_on_line(3), 2);
}

// `scroll_by` 往上滚夹到 0（下限不依赖布局）。
ST_TEST(scroll_by_clamps_at_zero) {
  auto editor = make("1\n2\n3\n");
  editor->scroll_by(0.0F, 40.0F);
  ST_CHECK_EQ(editor->scroll_offset().y, 40.0F);
  editor->scroll_by(0.0F, -1000.0F);
  ST_CHECK_EQ(editor->scroll_offset().y, 0.0F);   // 夹到 0，不会负
  editor->scroll_by(-1000.0F, 0.0F);
  ST_CHECK_EQ(editor->scroll_offset().x, 0.0F);
}

// `scroll_beyond_last_line` 开关可读写（默认关）
ST_TEST(scroll_beyond_last_line_toggle) {
  auto editor = make("1\n2\n3\n");
  ST_CHECK(!editor->scroll_beyond_last_line());
  editor->set_scroll_beyond_last_line(true);
  ST_CHECK(editor->scroll_beyond_last_line());
  editor->set_scroll_beyond_last_line(false);
  ST_CHECK(!editor->scroll_beyond_last_line());
}

// 可见行查询的下限不变量：**永远 ≥ 1**（行号是 1 起，回 0 是对外契约破了）。
//
// 这条守的是一个真实回退：`first_visible_line` 曾在未滚动时回 0
//（`scroll_.y == 0` 那支把“视觉行索引”当成了“逻辑行号”）。
// 它不依赖布局尺寸，所以能在单测里直接钉。
ST_TEST(visible_line_lower_bound_is_one) {
  auto editor = make("a\nb\nc\n");
  ST_CHECK(editor->first_visible_line() >= 1U);
  ST_CHECK(editor->last_visible_line() >= 1U);
  ST_CHECK(editor->last_visible_line() >= editor->first_visible_line());

  // 滚一段再查，仍然 ≥ 1
  editor->scroll_by(0.0F, 100.0F);
  ST_CHECK(editor->first_visible_line() >= 1U);
  ST_CHECK(editor->last_visible_line() >= 1U);
}

// `on_scroll` 只在真的动了以后回调（夹取后没变则不回调）
ST_TEST(scroll_on_scroll_callback) {
  auto editor = make("1\n2\n3\n");
  int calls = 0;
  editor->on_scroll = [&calls] { ++calls; };
  editor->scroll_by(0.0F, 30.0F);
  ST_CHECK_EQ(calls, 1);
  editor->scroll_by(0.0F, -1000.0F);   // 从 30 回到 0，变了 → 回调
  ST_CHECK_EQ(calls, 2);
  editor->scroll_by(0.0F, -1000.0F);   // 已在 0，没变 → 不回调
  ST_CHECK_EQ(calls, 2);
}
