/// 打印一段 C++ 源码的逐 token 分类，用来核对"语法元素够不够细"。
///
/// 用途（观感类改动的**量尺**）：用户说"元素不够细"时，
/// 不能靠读词法器代码猜哪些没分类——直接把真实片段的分类打出来，
/// 与 VSCode 里同一行的观感逐段对照。

#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "st/text/highlight.hpp"

namespace {

auto kind_name(st::text::TokenKind kind) -> const char* {
  switch (kind) {
    case st::text::TokenKind::Plain: return "Plain";
    case st::text::TokenKind::Keyword: return "Keyword";
    case st::text::TokenKind::Type: return "Type";
    case st::text::TokenKind::String: return "String";
    case st::text::TokenKind::Number: return "Number";
    case st::text::TokenKind::Comment: return "Comment";
    case st::text::TokenKind::Function: return "Function";
    case st::text::TokenKind::Operator: return "Operator";
    case st::text::TokenKind::Punctuation: return "Punctuation";
    case st::text::TokenKind::Preprocessor: return "Preprocessor";
    case st::text::TokenKind::Builtin: return "Builtin";
    case st::text::TokenKind::Attribute: return "Attribute";
    case st::text::TokenKind::Key: return "Key";
    case st::text::TokenKind::Tag: return "Tag";
    case st::text::TokenKind::Inserted: return "Inserted";
    case st::text::TokenKind::Deleted: return "Deleted";
  }
  return "?";
}

}  // namespace

int main() {
  // 用户截图里觉得"不够细"的那几行
  const std::string code =
      "#include <string>\n"
      "namespace st::app {\n"
      "struct CommonOptions {\n"
      "  AppOptions app{};\n"
      "  std::uint32_t max_frames{0};\n"
      "  std::uint32_t max_ms{0};\n"
      "  bool show_help{false};\n"
      "  std::string perf_report{};\n"
      "  bool perf_on_exit{false};\n"
      "};\n"
      "[[nodiscard]] auto parse_common_options(int argc, char** argv, CommonOptions& options) -> Status;\n"
      "auto finish_with_report(Application& app, const CommonOptions& options) -> bool;\n";

  auto spec = st::text::global_languages().find("cpp");
  if (spec == nullptr) {
    std::printf("找不到 cpp 规格\n");
    return 1;
  }

  const auto tokens = st::text::highlight_with(code, *spec);
  std::printf("%-28s %-13s %s\n", "文本", "分类", "区间");
  std::printf("%s\n", std::string(66, '-').c_str());
  for (const auto& token : tokens) {
    const std::string_view slice = std::string_view(code).substr(token.begin, token.end - token.begin);
    std::string shown(slice);
    for (char& ch : shown) {
      if (ch == '\n') ch = ' ';
    }
    if (shown.size() > 26) shown = shown.substr(0, 24) + "..";
    std::printf("%-28s %-13s [%zu,%zu)\n", shown.c_str(), kind_name(token.kind), token.begin,
                token.end);
  }
  return 0;
}
