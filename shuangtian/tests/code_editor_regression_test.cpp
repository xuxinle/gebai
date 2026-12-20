// 编辑器冒烟测试：把重写后的关键行为钉成不变量。
//
// 这轮返工（无头截图）暴露的四个缺陷各有其**判据**，写在这里防止再犯：
//   ① 空格/缩进丢失 —— 分段绘制时的 X 推进与 `draw` 度量不一致
//   ② 滚轮改了 `scroll_y` 但画面不动 —— 漏 `mark_dirty` + damage 上报
//   ③ 滚动后行号与正文错位 —— 两侧坐标系不同口径
//   ④ 控制通道属性面缺口 —— 重写时漏掉旧契约的属性

#include <algorithm>
#include <string>

#include "st/test/test.hpp"
#include "st/text/highlight.hpp"
#include "st/ui/components/editor/code_editor.hpp"

namespace {

auto make_editor(std::string text) -> std::unique_ptr<st::ui::CodeEditor> {
  auto editor = std::make_unique<st::ui::CodeEditor>();
  editor->set_text(std::move(text));
  return editor;
}

}  // namespace

// ① 空格与缩进必须**逐字节保留**（绘制端不能吞）
ST_TEST(code_editor_preserves_spaces_and_indent) {
  const std::string source =
      "int main() {\n"
      "    if (x) {\n"
      "        return 1;\n"
      "    }\n"
      "    return 0;\n"
      "}\n";
  const auto editor = make_editor(source);
  ST_CHECK_EQ(editor->text(), source);
  // 空格总数 26（每行缩进 4/8/4/4 = 20，加 `int main` 与 `if (x)`/`return` 行内的 6 个）
  ST_CHECK_EQ(std::count(source.begin(), source.end(), ' '), std::ptrdiff_t{26});
  // 末尾换行产生第 7 个空逻辑行（TextBuffer 的既有语义）
  ST_CHECK_EQ(editor->line_count(), std::size_t{7});
}

// ② 滚动偏移可读回（clamp 不得反向吞掉合法值）
ST_TEST(code_editor_scroll_offset_round_trips) {
  std::string many;
  for (int i = 1; i <= 30; ++i) {
    many += "L" + std::to_string(i) + "\n";
  }
  const auto editor = make_editor(many);
  editor->set_scroll_offset(st::math::Point{0.0F, 60.0F});
  ST_CHECK(editor->scroll_offset().y > 0.0F);
}

// ③ 首可见行必须随滚动前进（行号与正文共用同一口径）
ST_TEST(code_editor_first_visible_line_follows_scroll) {
  std::string many;
  for (int i = 1; i <= 60; ++i) {
    many += "L" + std::to_string(i) + "\n";
  }
  const auto editor = make_editor(many);
  editor->set_scroll_offset(st::math::Point{0.0F, 0.0F});
  const auto read_first = [&editor]() {
    const auto value = editor->get_property("first_visible_line");
    return value ? std::stoul(*value) : std::size_t{0};
  };
  const auto first_before = read_first();
  editor->set_scroll_offset(st::math::Point{0.0F, 200.0F});
  const auto first_after = read_first();
  // 滚动 200px 后首可见行必须后移（相等 = 行号没跟随滚动）
  ST_CHECK(first_after > first_before);
}

// ④ 控制通道属性面：重写不得丢掉既有契约
ST_TEST(code_editor_keeps_control_protocol_properties) {
  const auto editor = make_editor("abc\ndef\n");
  // **可写与只读都要查**：属性面分成两个列表（`property_names` /
  // `readonly_property_names`，契约要求互不重叠），而"既有属性不能丢"
  // 这条对两者同样成立。只查前一个会让"把属性从可写挪到只读"看起来像丢失
  //（实测：`first_visible_line` 明明是纯查询，移到只读列表后这条测试变红）。
  const auto names = editor->property_names();
  const auto readonly_names = editor->readonly_property_names();
  const auto has = [&names, &readonly_names](std::string_view name) {
    for (auto candidate : names) {
      if (candidate == name) return true;
    }
    for (auto candidate : readonly_names) {
      if (candidate == name) return true;
    }
    return false;
  };
  // 这些是控制通道/对账测试依赖的既有属性名
  ST_CHECK(has("text"));
  ST_CHECK(has("line_count"));
  ST_CHECK(has("lines"));
  ST_CHECK(has("language"));
  ST_CHECK(has("cursor_line"));
  ST_CHECK(has("cursor_column"));
  ST_CHECK(has("selection"));
  ST_CHECK(has("scroll"));
  ST_CHECK(has("scroll_y"));
  ST_CHECK(has("first_visible_line"));
  ST_CHECK(has("visible_lines"));
  ST_CHECK(has("indent_guides"));
  ST_CHECK(has("auto_pairs"));

  // 动作面：`set_text` / `select_all` 必须可用
  ST_CHECK(editor->invoke_action("set_text", "hello"));
  ST_CHECK_EQ(editor->text(), std::string{"hello"});
  ST_CHECK(editor->invoke_action("select_all", {}));
  const auto [begin, end] = editor->selection();
  ST_CHECK_EQ(begin, std::size_t{0});
  ST_CHECK_EQ(end, std::size_t{5});
}

// ⑤ 高亮必须覆盖全部字节（含空白）——绘制端按 token 分段的前提
ST_TEST(code_editor_highlight_covers_all_bytes) {
  const auto spec = st::text::global_languages().find("cpp");
  ST_REQUIRE(spec != nullptr);
  const std::string code =
      "#include \"st/app/splash.hpp\"\n"
      "int  main( ) { return 0; }\n";
  const auto tokens = st::text::highlight_with(code, *spec);
  std::size_t expect = 0;
  for (const auto& token : tokens) {
    ST_CHECK(token.begin <= expect);   // 不许有间隙
    expect = std::max(expect, token.end);
  }
  ST_CHECK(expect >= code.size());
}
