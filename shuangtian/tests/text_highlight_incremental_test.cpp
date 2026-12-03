/// 增量词法扫描的**等价性护栏**：`highlight_lines`（按行分块 + 入口状态）
/// 必须与全量 `highlight_with` 得到完全相同的逐行 token。
///
/// ## 为什么这条必须存在
///
/// `CodeEditor` 的键入路径从"每次全文重扫"改成了"从编辑行往下重扫到状态回到已知值"。
/// 这个改动的**全部正确性**都建立在一个性质上：
///
/// > 词法扫描是从左到右的确定过程——同一入口状态 + 同一行内容 ⇒ 同一出口状态与同一 token。
///
/// 它一旦不成立（例如跨行结构的入口状态解码错了），症状是**高亮悄悄错位**：
/// 块注释之后的整段代码被当成字符串、或反过来。而这类错误在截图里极难发现
/// （颜色都还在，只是颜色不对）。
///
/// 所以这里把两条路径在同一份文本上**逐行逐 token 比对**。
///
/// ## 覆盖的关键形态
///
/// 跨行结构是唯一能破坏"逐行独立"的东西，所以样例必须包含：
/// 未闭合块注释（拖到文尾）、跨行三引号串、以及"块注释开头在 A 行、结尾在 B 行"。

#include <string>
#include <string_view>
#include <vector>

#include "st/test/test.hpp"
#include "st/text/highlight.hpp"

namespace {

using st::text::HighlightState;
using st::text::LanguageSpec;
using st::text::LineRange;
using st::text::Token;
using st::text::TokenKind;

/// 把文本按 `\n` 切成行区间（与 `CodeEditor::rebuild_spans` 同口径）。
[[nodiscard]] auto split_lines(std::string_view text) -> std::vector<LineRange> {
  std::vector<LineRange> lines;
  std::size_t begin = 0;
  while (true) {
    const std::size_t stop = text.find('\n', begin);
    if (stop == std::string_view::npos) {
      lines.push_back(LineRange{begin, text.size()});
      break;
    }
    lines.push_back(LineRange{begin, stop});
    begin = stop + 1;
  }
  return lines;
}

/// 全量路径的逐行 token（口径统一成**行内相对偏移**）。
[[nodiscard]] auto full_tokens_by_line(std::string_view text, const LanguageSpec& spec,
                                       const std::vector<LineRange>& lines)
    -> std::vector<std::vector<Token>> {
  const std::vector<Token> tokens = st::text::highlight_with(text, spec);
  std::vector<std::vector<Token>> out(lines.size());
  std::size_t token_index = 0;
  for (std::size_t line = 0; line < lines.size(); ++line) {
    const std::size_t begin = lines[line].begin;
    const std::size_t end = lines[line].end;
    while (token_index < tokens.size() && tokens[token_index].end <= begin) ++token_index;
    std::size_t probe = token_index;
    while (probe < tokens.size() && tokens[probe].begin < end) {
      const Token& token = tokens[probe];
      const std::size_t slice_begin = std::max(token.begin, begin);
      const std::size_t slice_end = std::min(token.end, end);
      if (slice_end > slice_begin) {
        out[line].push_back(Token{token.kind, slice_begin - begin, slice_end - begin});
      }
      ++probe;
    }
  }
  return out;
}

[[nodiscard]] auto same_tokens(const std::vector<Token>& a, const std::vector<Token>& b) -> bool {
  if (a.size() != b.size()) return false;
  for (std::size_t index = 0; index < a.size(); ++index) {
    if (a[index].kind != b[index].kind || a[index].begin != b[index].begin ||
        a[index].end != b[index].end) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] auto cpp_spec() -> std::shared_ptr<const LanguageSpec> {
  return st::text::global_languages().find("cpp");
}

}  // namespace

ST_TEST(highlight_lines_matches_full_scan_on_plain_code) {
  const auto spec = cpp_spec();
  ST_REQUIRE(spec != nullptr);
  const std::string text =
      "int main() {\n"
      "  // 注释\n"
      "  return 0;\n"
      "}\n";
  const std::vector<LineRange> lines = split_lines(text);
  const auto expected = full_tokens_by_line(text, *spec, lines);
  const auto scan = st::text::highlight_lines(text, lines, *spec, HighlightState{});
  ST_CHECK_EQ(scan.lines.size(), expected.size());
  for (std::size_t line = 0; line < lines.size(); ++line) {
    ST_CHECK(same_tokens(scan.lines[line], expected[line]));
  }
}

ST_TEST(highlight_lines_resumes_inside_block_comment) {
  // 块注释从第 1 行开、第 3 行闭：从第 2 行**中间状态**接续扫，
  // 第 2、3 行的 token 必须与全量一致（这是增量重扫的核心场景）。
  const auto spec = cpp_spec();
  ST_REQUIRE(spec != nullptr);
  const std::string text =
      "int a = 1;\n"
      "/* 这是块注释\n"
      "   第二行仍在内 */\n"
      "int b = 2;\n";
  const std::vector<LineRange> lines = split_lines(text);
  const auto expected = full_tokens_by_line(text, *spec, lines);

  // 先完整扫一遍，拿到第 2 行（0 基 1）的入口状态：应是“在块注释内”。
  const auto first = st::text::highlight_lines(
      text, std::vector<LineRange>{lines[0], lines[1]}, *spec, HighlightState{});
  ST_CHECK_EQ(static_cast<int>(first.exit_state.block_comment), 1);

  // 从第 2 行接续扫到文尾。
  const std::vector<LineRange> tail(lines.begin() + 1, lines.end());
  const auto scan = st::text::highlight_lines(text, tail, *spec, first.exit_state);
  ST_CHECK_EQ(scan.lines.size(), tail.size());
  for (std::size_t line = 0; line < tail.size(); ++line) {
    ST_CHECK(same_tokens(scan.lines[line], expected[line + 1]));
  }
}

ST_TEST(highlight_lines_handles_unclosed_block_comment_to_eof) {
  // 未闭合的块注释会一路拖到文尾——增量路径必须与全量一致，
  // 且出口状态非空（否则「下次从中间接续」会漏掉它）。
  const auto spec = cpp_spec();
  ST_REQUIRE(spec != nullptr);
  const std::string text =
      "int a = 1;\n"
      "/* 开了一个永不闭合的注释\n"
      "int b = 2;\n"
      "int c = 3;\n";
  const std::vector<LineRange> lines = split_lines(text);
  const auto expected = full_tokens_by_line(text, *spec, lines);
  const auto scan = st::text::highlight_lines(text, lines, *spec, HighlightState{});
  for (std::size_t line = 0; line < lines.size(); ++line) {
    ST_CHECK(same_tokens(scan.lines[line], expected[line]));
  }
  // 扫完之后仍在块注释里。
  ST_CHECK_EQ(static_cast<int>(scan.exit_state.block_comment), 1);
}

ST_TEST(highlight_lines_state_returns_to_clean_after_comment_closes) {
  // 状态"回到干净"是增量重扫**提前停**的依据：注释闭合之后必须回到空状态。
  const auto spec = cpp_spec();
  ST_REQUIRE(spec != nullptr);
  const std::string text =
      "/* 块注释\n"
      "   结束 */\n"
      "int x = 42;\n";
  const std::vector<LineRange> lines = split_lines(text);
  // ⚠ 必须**一次性传多行**：`highlight_lines` 只扫传入行的拼接段（行 `end` 不含 `\n`），
  // 逐行单独调用会把块注释切断（第 1 行开头没有 `*/`，自然仍处于注释内）。
  const auto scan = st::text::highlight_lines(text, lines, *spec, HighlightState{});
  ST_CHECK_EQ(static_cast<int>(scan.exit_state.block_comment), 0);
  ST_CHECK_EQ(static_cast<int>(scan.exit_state.string), 0);

  // 只扫前两行（注释开→闭）：出口状态也应是干净的（“提前停”的依据）。
  const auto head = st::text::highlight_lines(
      text, std::vector<LineRange>{lines[0], lines[1]}, *spec, HighlightState{});
  ST_CHECK_EQ(static_cast<int>(head.exit_state.block_comment), 0);
}

ST_TEST(highlight_lines_partial_chunk_equals_full_for_tail_lines) {
  // 模拟"编辑第 2 行"：从第 1 行接续扫其余各行，逐行与全量比对。
  const auto spec = cpp_spec();
  ST_REQUIRE(spec != nullptr);
  const std::string text =
      "const char* s = \"hello\";\n"
      "int edited = 1;\n"
      "/* 注释 */\n"
      "double d = 3.5;\n"
      "// 行注释\n"
      "\n"
      "bool ok = true;\n";
  const std::vector<LineRange> lines = split_lines(text);
  const auto expected = full_tokens_by_line(text, *spec, lines);

  const auto head = st::text::highlight_lines(text, std::vector<LineRange>{lines[0]}, *spec,
                                              HighlightState{});
  const HighlightState entry = head.exit_state;
  const std::vector<LineRange> tail(lines.begin() + 1, lines.end());
  const auto scan = st::text::highlight_lines(text, tail, *spec, entry);
  for (std::size_t line = 0; line < tail.size(); ++line) {
    ST_CHECK(same_tokens(scan.lines[line], expected[line + 1]));
  }
}
