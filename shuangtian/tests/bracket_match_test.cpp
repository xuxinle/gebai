// 配对括号：算法不变量。
//
// 这是「光标在括号上时显示配对」的数据层，画错/配错都不会报错，
// 所以把「配对到哪、跳过字符串注释」钉成可断言的数字。

#include <string>

#include "st/test/test.hpp"
#include "st/ui/text/indent_guide_model.hpp"
#include "st/ui/text/text_view.hpp"

namespace {

auto model() -> st::ui::IndentGuideModel {
  st::ui::IndentGuideModel m;
  st::ui::TextView text;
  text.set_text("placeholder {}\n");   // 触发一次 rebuild 以建立内部状态
  m.rebuild(text, 4);
  return m;
}

}  // namespace

// 光标在 `{` 之后 → 配到对应的 `}`
ST_TEST(bracket_match_forward_from_after_open) {
  st::ui::TextView text;
  const std::string src = "void f() {\n    int a;\n}\n";
  text.set_text(src);
  const auto m = model();
  // `{` 的下标
  const auto open = src.find('{');
  ST_REQUIRE(open != std::string::npos);
  // 光标在 `{` 之后（刚打完括号的常见情形）
  const auto match = m.match_bracket_at(text, open + 1, 4);
  ST_REQUIRE(match.has_value());
  ST_CHECK_EQ(match->open_offset, open);
  ST_CHECK_EQ(match->close_offset, src.rfind('}'));
  ST_CHECK_EQ(match->open_line, 0U);
  ST_CHECK_EQ(match->close_line, 2U);
}

// 光标在 `{` 之前 → 同样配到它（光标“对着”括号的情形）
ST_TEST(bracket_match_from_before_open) {
  st::ui::TextView text;
  const std::string src = "void f() {\n    int a;\n}\n";
  text.set_text(src);
  const auto m = model();
  const auto open = src.find('{');
  const auto match = m.match_bracket_at(text, open, 4);
  ST_REQUIRE(match.has_value());
  ST_CHECK_EQ(match->open_offset, open);
}

// 反向：光标在 `}` 上 → 配回 `{`
ST_TEST(bracket_match_backward_from_close) {
  st::ui::TextView text;
  const std::string src = "void f() {\n    int a;\n}\n";
  text.set_text(src);
  const auto m = model();
  const auto close = src.rfind('}');
  const auto match = m.match_bracket_at(text, close + 1, 4);
  ST_REQUIRE(match.has_value());
  ST_CHECK_EQ(match->open_offset, src.find('{'));
  ST_CHECK_EQ(match->close_offset, close);
}

// 嵌套时必须配到**正确的那一层**（不是最近的那个）
ST_TEST(bracket_match_respects_nesting) {
  st::ui::TextView text;
  const std::string src =
      "void f() {\n"
      "    if (x) {\n"
      "        g();\n"
      "    }\n"
      "}\n";
  text.set_text(src);
  const auto m = model();
  // 外层 `{`（第 0 行那个）
  const auto outer_open = src.find('{');
  const auto match = m.match_bracket_at(text, outer_open + 1, 4);
  ST_REQUIRE(match.has_value());
  ST_CHECK_EQ(match->open_line, 0U);
  ST_CHECK_EQ(match->close_line, 4U);   // 配到最后一行的 `}`
}

// 括号没有配对 → 返回 nullopt（不假装找到）
ST_TEST(bracket_match_unbalanced_returns_none) {
  st::ui::TextView text;
  const std::string src = "void f() {\n    int a;\n";
  text.set_text(src);
  const auto m = model();
  const auto open = src.find('{');
  ST_CHECK(!m.match_bracket_at(text, open + 1, 4).has_value());
}

// **字符串里的括号不参与配对**（否则 `f("(")` 会配错）
ST_TEST(bracket_match_skips_strings) {
  st::ui::TextView text;
  const std::string src =
      "void f() {\n"
      "    const char* s = \"}\";\n"
      "    int a;\n"
      "}\n";
  text.set_text(src);
  const auto m = model();
  const auto open = src.find('{');
  const auto match = m.match_bracket_at(text, open + 1, 4);
  ST_REQUIRE(match.has_value());
  // 必须配到最后一行的 `}`，而不是字符串里的那个
  ST_CHECK_EQ(match->close_line, 3U);
}

// 光标不在括号上 → 不返回（平时不打扰）
ST_TEST(bracket_match_none_when_not_on_bracket) {
  st::ui::TextView text;
  const std::string src = "void f() {\n    int a;\n}\n";
  text.set_text(src);
  const auto m = model();
  const auto pos = src.find("int");
  ST_CHECK(!m.match_bracket_at(text, pos, 4).has_value());
}
