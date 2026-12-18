// 验证 `highlight_with` 是否覆盖**全部字节**（含空白）。
//
// 这个假设是绘制端的前提：如果 token 之间存在未覆盖的空隙，
// 而绘制只画 token，那么空隙里的空格就永远不会被画出来——
// 表现为"空格和缩进没有显示"。

#include <string>

#include "st/test/test.hpp"
#include "st/text/highlight.hpp"

namespace {

/// 检查一组 token 是否完整覆盖 `[0, size)`，返回第一处空隙。
auto find_gap(const std::vector<st::text::Token>& tokens, std::size_t size) -> std::string {
  std::size_t expect = 0;
  for (const auto& token : tokens) {
    if (token.begin > expect) {
      return "gap [" + std::to_string(expect) + ", " + std::to_string(token.begin) + ")";
    }
    expect = std::max(expect, token.end);
  }
  if (expect < size) {
    return "tail gap [" + std::to_string(expect) + ", " + std::to_string(size) + ")";
  }
  return {};
}

}  // namespace

ST_TEST(highlight_covers_every_byte_including_whitespace) {
  const auto spec = st::text::global_languages().find("cpp");
  ST_REQUIRE(spec != nullptr);

  const std::string code =
      "#include \"st/app/splash.hpp\"\n"
      "#include<algorithm>\n"
      "int  main( ) {\n"
      "    return 0;\n"
      "}\n";

  const auto tokens = st::text::highlight_with(code, *spec);
  const auto gap = find_gap(tokens, code.size());
  if (!gap.empty()) {
    ST_FAIL("highlight_with left a hole: " + gap);
  }
}

ST_TEST(highlight_covers_whitespace_after_preprocessor) {
  // 专测 `#include` 之后的空格（截图里的丢空格位置）
  const auto spec = st::text::global_languages().find("cpp");
  ST_REQUIRE(spec != nullptr);

  const std::string code = "#include \"x.hpp\"";
  const auto tokens = st::text::highlight_with(code, *spec);

  // 打印实测情况，便于判断
  std::string report;
  for (const auto& token : tokens) {
    report += "[" + std::to_string(token.begin) + "," + std::to_string(token.end) + ")";
  }
  const auto gap = find_gap(tokens, code.size());
  if (!gap.empty()) {
    ST_FAIL("hole " + gap + " tokens=" + report);
  }

  // 空格字节（位置 8）必须被某个 token 覆盖
  bool covered = false;
  for (const auto& token : tokens) {
    if (token.begin <= 8 && 8 < token.end) {
      covered = true;
    }
  }
  ST_CHECK(covered);
}
