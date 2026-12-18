// 专测 `#include` 之后的空格：token 边界是否把空格"吞"进了前一个 token。
//
// 背景（实测截图）：`#include <x>` 被画成 `#include<x>`——空格在视觉上消失。
// 若空格确实落在某个 token 内部，绘制端 `draw("#include ")` 会推进 x，
// 空格本身无墨迹，看起来是正常的；只有在**空格被算成 0 列**或**token 边界
// 把它跳过**时才会出现"紧贴"。

#include <string>

#include "st/test/test.hpp"
#include "st/text/highlight.hpp"

namespace {

auto dump(const std::vector<st::text::Token>& tokens, std::string_view text) -> std::string {
  std::string out;
  for (const auto& token : tokens) {
    const auto piece = text.substr(token.begin, token.end - token.begin);
    out += "[" + std::to_string(token.begin) + "," + std::to_string(token.end) + ")";
    out += "{" + std::to_string(static_cast<int>(token.kind)) + "}";
    out += "'" + std::string{piece} + "' ";
  }
  return out;
}

}  // namespace

ST_TEST(highlight_preprocessor_keeps_space_token) {
  const auto spec = st::text::global_languages().find("cpp");
  ST_REQUIRE(spec != nullptr);

  const std::string code = "#include <x>";
  const auto tokens = st::text::highlight_with(code, *spec);
  const auto report = dump(tokens, code);

  // 空格字节位置 = 8（`#include` 占 [0,8)）
  std::size_t covering = 999;
  for (const auto& token : tokens) {
    if (token.begin <= 8 && 8 < token.end) {
      covering = token.begin;
    }
  }
  // 报告实测边界，便于定位（失败时能看到真实 token 划分）
  if (covering == 999) {
    ST_FAIL("byte 8 (space) not covered; tokens=" + report);
  }
  // 空格应当**独立**成一个 token（不与 `#include` 同 token），
  // 否则绘制端按 token 着色时它的宽度可能与前后风格不一致。
  for (const auto& token : tokens) {
    if (token.begin <= 8 && 8 < token.end) {
      ST_CHECK(token.begin == 8);   // 空格 token 从 8 开始
      ST_CHECK(token.end == 9);     // 到 9 结束
    }
  }
}

ST_TEST(highlight_preprocessor_directive_with_space) {
  const auto spec = st::text::global_languages().find("cpp");
  ST_REQUIRE(spec != nullptr);

  // 真实代码里的形态（含多个空格）
  const std::string code = "#include   \"st/app/splash.hpp\"";
  const auto tokens = st::text::highlight_with(code, *spec);
  const auto report = dump(tokens, code);

  // 空格区 [8, 11) 必须被完整覆盖
  std::size_t covered = 0;
  for (const auto& token : tokens) {
    if (token.end <= 8 || token.begin >= 11) {
      continue;
    }
    covered += std::min(token.end, std::size_t{11}) - std::max(token.begin, std::size_t{8});
  }
  if (covered != 3) {
    ST_FAIL("spaces [8,11) covered=" + std::to_string(covered) + " tokens=" + report);
  }
}
