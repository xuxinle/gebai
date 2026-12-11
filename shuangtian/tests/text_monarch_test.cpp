/// **Monarch 词法器**的应用层护栏：语义对齐 + 引擎不变量 + 类型映射。
///
/// ## 为什么这三类断言都要有
///
/// 1. **语义对齐**——期望值逐条抄自 Monaco 仓库的官方用例
///    （`src/languages/definitions/<lang>/<lang>.test.ts`）。这套高亮的价值
///    全在「和 VSCode 看到的一样」，所以必须拿官方期望当基准，而不是自己觉得对。
/// 2. **引擎不变量**——`CodeEditor` 的两条核心机制依赖它们：
///    行内 token 无空洞（外部覆盖按字节区间套，空洞 = 随机字符颜色不对）、
///    状态可复现（增量重扫「状态回到旧值就收尾」的正确性前提）。
/// 3. **类型映射**——`monarch_token_kind` 用整数常量表达 `TokenKind` 的取值
///    （避免头文件互相包含），所以这条对应关系必须被钉死。

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "st/test/test.hpp"
#include "st/text/highlight.hpp"
#include "st/text/monarch.hpp"

namespace {

using st::text::MonarchState;
using st::text::MonarchToken;

/// 一行的 token 折成 `(起始列, 类型名)`，便于与官方期望逐项对照。
[[nodiscard]] auto summarize(const st::text::MonarchLexer& lexer, std::string_view line,
                             MonarchState& state)
    -> std::vector<std::pair<std::size_t, std::string>> {
  std::vector<std::pair<std::size_t, std::string>> out;
  const auto tokens = lexer.tokenize_line(line, state, true);
  state = tokens.end_state;
  for (const auto& token : tokens.tokens) {
    out.emplace_back(token.begin, std::string(lexer.type_name(token.type)));
  }
  return out;
}

/// 覆盖区间是否**无空洞、不重叠、升序**拼满 `[0, length)`。
[[nodiscard]] auto covers_whole_line(const std::vector<MonarchToken>& tokens, std::size_t length)
    -> bool {
  std::size_t expect = 0;
  for (const auto& token : tokens) {
    if (token.begin != expect) return false;
    if (token.end <= token.begin) return false;
    expect = token.end;
  }
  return expect == length;
}

/// 没有该语言定义时跳过（构建机上缺数据不应让用例变红）。
[[nodiscard]] auto require_lexer(std::string_view id) -> std::shared_ptr<const st::text::MonarchLexer> {
  return st::text::monarch_language(id);
}

}  // namespace

// ============================ 定义表 ============================

ST_TEST(monarch_languages_loaded) {
  const auto languages = st::text::monarch_languages();
  // **不写死总数**：新增一份定义不该让这条用例变红（那是维护噪音）。
  // 只钉「必须有的那几门」——缺了它们才是真问题。
  //
  // 数据来源：Monaco 的 `languages/definitions/*`（80 门），加上
  // `javascript`（Monaco 里从 typescript 再导出，需单独求值）与
  // `json`（Monaco 的 JSON 高亮是手写 tokenizer，没有 Monarch 定义，
  // 这里按等价语义补了一份声明式定义，见 `third_party/monarch/json.json`）。
  ST_CHECK(languages.size() >= 80);
  for (const std::string_view required :
       {"cpp", "python", "rust", "json", "javascript", "typescript", "markdown", "html", "css",
        "yaml", "java", "go", "csharp", "php", "shell"}) {
    bool found = false;
    for (const auto& id : languages) {
      if (id == required) found = true;
    }
    ST_CHECK(found);
  }
}

ST_TEST(monarch_cpp_compiles) {
  const auto cpp = require_lexer("cpp");
  ST_REQUIRE(cpp != nullptr);
  ST_CHECK_EQ(std::string(cpp->language_id()), std::string("cpp"));
  // 类型名已带 tokenPostfix。
  //
  // ⚠ 类型是**惰性驻留**的：编译期只登记「动作里字面出现的 token 名」，
  // 含 `$n` 替换的那类（`keyword.$0`）要等真正产出 token 时才确定名字。
  // 所以先跑一行，再查——这也符合实际使用（着色后才建颜色表）。
  MonarchState probe{};
  (void)cpp->tokenize_line("// c", probe, true);
  (void)cpp->tokenize_line("int f(int x);", probe, true);
  ST_CHECK(cpp->find_type("comment.cpp") != st::text::kNoType);
  // 括号类型由 `@brackets` 在**运行期**按命中字符选（编译期只登记 `delimiter`），
  // 所以上面那行必须真的含一个括号才能把它驻留下来。
  ST_CHECK(cpp->find_type("delimiter.parenthesis.cpp") != st::text::kNoType);
  // 单门语言编译应在几十毫秒量级（首次打开该语言文件时才付这笔钱）
  ST_CHECK(cpp->compile_milliseconds() < 500.0);
  // 降级规则数应远小于总规则数（实测 45/3475）
  ST_CHECK(cpp->diagnostics().size() < 20);
}

ST_TEST(monarch_unknown_language_is_null) {
  // 没有定义 → nullptr（**正常降级**，不是错误）
  ST_CHECK(st::text::monarch_language("no-such-language") == nullptr);
}

// ============================ 与 Monaco 官方期望对照 ============================
//
// 期望逐条抄自 `cpp.test.ts`（`startIndex` → 本仓 `begin`；类型名带 `.cpp`）。

ST_TEST(monarch_cpp_keywords_and_delimiters) {
  const auto cpp = require_lexer("cpp");
  ST_REQUIRE(cpp != nullptr);
  MonarchState state{};
  const auto tokens = summarize(*cpp, "int _tmain(int argc, _TCHAR* argv[])", state);
  ST_REQUIRE(tokens.size() >= 5);
  // 官方期望里空白也是**独立**的一项（`{ startIndex: 3, type: '' }`），
  // 所以这里按「起始列 → 类型」逐项对照，而不是只数非空项。
  const auto type_at = [&tokens](std::size_t column) -> std::string {
    for (const auto& [begin, name] : tokens) {
      if (begin == column) return name;
    }
    return "<missing>";
  };
  ST_CHECK_EQ(type_at(0), std::string("keyword.int.cpp"));
  ST_CHECK_EQ(type_at(3), std::string(""));
  ST_CHECK_EQ(type_at(4), std::string("identifier.cpp"));
  ST_CHECK_EQ(type_at(10), std::string("delimiter.parenthesis.cpp"));
  ST_CHECK_EQ(type_at(11), std::string("keyword.int.cpp"));
}

ST_TEST(monarch_cpp_comments) {
  const auto cpp = require_lexer("cpp");
  ST_REQUIRE(cpp != nullptr);
  MonarchState state{};
  {
    const auto tokens = summarize(*cpp, "//", state);
    ST_REQUIRE(!tokens.empty());
    ST_CHECK_EQ(tokens[0].first, static_cast<std::size_t>(0));
    ST_CHECK_EQ(tokens[0].second, std::string("comment.cpp"));
  }
  {
    // 前导空白是独立的一项（官方期望同），注释从第 4 列起。
    const auto tokens = summarize(*cpp, "    // a comment", state);
    ST_REQUIRE(!tokens.empty());
    bool found_at_4 = false;
    for (const auto& [begin, name] : tokens) {
      if (begin == 4 && name == "comment.cpp") found_at_4 = true;
    }
    ST_CHECK(found_at_4);
  }
  {
    // `/* //*/ a`：块注释结束后 `a` 必须回到标识符（状态机得回到 root）
    const auto tokens = summarize(*cpp, "/* //*/ a", state);
    ST_REQUIRE(tokens.size() >= 2);
    ST_CHECK_EQ(tokens[0].second, std::string("comment.cpp"));
    ST_CHECK_EQ(tokens.back().second, std::string("identifier.cpp"));
  }
}

ST_TEST(monarch_cpp_numbers) {
  const auto cpp = require_lexer("cpp");
  ST_REQUIRE(cpp != nullptr);
  const auto check = [&cpp](std::string_view line, std::string_view expected) {
    MonarchState fresh{};
    const auto tokens = summarize(*cpp, line, fresh);
    ST_REQUIRE_OR(!tokens.empty(), static_cast<void>(0));
    ST_CHECK_EQ(tokens[0].first, static_cast<std::size_t>(0));
    ST_CHECK_EQ(tokens[0].second, std::string(expected));
  };
  check("0", "number.cpp");
  check("12l", "number.cpp");
  check("0x123", "number.hex.cpp");
  check("23.5e3", "number.float.cpp");
}

ST_TEST(monarch_cpp_preprocessor_include) {
  const auto cpp = require_lexer("cpp");
  ST_REQUIRE(cpp != nullptr);
  MonarchState state{};
  const auto tokens = summarize(*cpp, "#include<iostream>", state);
  // 官方期望：0 keyword.directive.include / 8 ...include.begin /
  //           9 string.include.identifier / 17 ...include.end
  ST_REQUIRE(tokens.size() >= 4);
  ST_CHECK_EQ(tokens[0].second, std::string("keyword.directive.include.cpp"));
  ST_CHECK_EQ(tokens[1].first, static_cast<std::size_t>(8));
  ST_CHECK_EQ(tokens[1].second, std::string("keyword.directive.include.begin.cpp"));
  ST_CHECK_EQ(tokens[2].second, std::string("string.include.identifier.cpp"));
}

ST_TEST(monarch_python_def_keyword) {
  const auto python = require_lexer("python");
  ST_REQUIRE(python != nullptr);
  MonarchState state{};
  const auto tokens = summarize(*python, "def foo(x):  # comment", state);
  ST_REQUIRE(tokens.size() >= 3);
  ST_CHECK_EQ(tokens[0].first, static_cast<std::size_t>(0));
  // `def` 走官方 python 定义的 `@keywords` 分支，类型是 `keyword.python`
  ST_CHECK_EQ(tokens[0].second, std::string("keyword.python"));
  // 行尾注释必须是 comment
  bool has_comment = false;
  for (const auto& [begin, name] : tokens) {
    (void)begin;
    if (name.starts_with("comment")) has_comment = true;
  }
  ST_CHECK(has_comment);
}

ST_TEST(monarch_json_keys) {
  const auto json = require_lexer("json");
  ST_REQUIRE(json != nullptr);
  MonarchState state{};
  const auto tokens = summarize(*json, R"({"key": 123})", state);
  ST_REQUIRE(tokens.size() >= 3);
  // Monaco 的 JSON 高亮把键标成 `string.key`（值才是 `string.value`），
  // 见 `languages/features/json/tokenization.ts` 的 `TOKEN_PROPERTY_NAME`。
  const auto type_at = [&tokens](std::size_t column) -> std::string {
    for (const auto& [begin, name] : tokens) {
      if (begin == column) return name;
    }
    return "<missing>";
  };
  ST_CHECK_EQ(type_at(1), std::string("string.key.json"));
  ST_CHECK_EQ(type_at(8), std::string("number.json"));
}

ST_TEST(monarch_rust_fn_keyword) {
  const auto rust = require_lexer("rust");
  ST_REQUIRE(rust != nullptr);
  MonarchState state{};
  const auto tokens = summarize(*rust, "fn main() { let x = 1; }", state);
  ST_REQUIRE(!tokens.empty());
  ST_CHECK_EQ(tokens[0].first, static_cast<std::size_t>(0));
  // rust 的 `fn` 在官方定义里由 `@keywords` 命中，类型就是 `keyword.rust`
  // （不是 `keyword.control.rust`——那是 tree-sitter 的口径）。
  ST_CHECK_EQ(tokens[0].second, std::string("keyword.rust"));
}

ST_TEST(monarch_javascript_keyword) {
  const auto js = require_lexer("javascript");
  ST_REQUIRE(js != nullptr);
  MonarchState state{};
  const auto tokens = summarize(*js, "const x = function() { };", state);
  ST_REQUIRE(!tokens.empty());
  ST_CHECK_EQ(tokens[0].second, std::string("keyword.js"));
}

// ============================ 引擎不变量 ============================

ST_TEST(monarch_tokens_cover_line_in_order) {
  // 每行的 token 必须无空洞、不重叠、升序拼满整行。
  //
  // 为什么钉这条：`CodeEditor::apply_external_highlight_overlay` 按字节区间覆盖
  // 词法结果；区间出现空洞就表现为「随机几个字符颜色不对」，且极难归因。
  for (const std::string_view id : {"cpp", "python", "rust", "javascript", "markdown", "json"}) {
    const auto lexer = require_lexer(id);
    ST_REQUIRE(lexer != nullptr);
    MonarchState state{};
    for (const std::string_view line :
         {"int main() { return 0; }", "  # 注释", "\t\tlet x = \"a\\\"b\";", "/// doc",
          "{\"a\": [1, 2]}", "**bold** and `code`"}) {
      const auto tokens = lexer->tokenize_line(line, state, true);
      state = tokens.end_state;
      if (!line.empty()) ST_CHECK(covers_whole_line(tokens.tokens, line.size()));
    }
  }
}

ST_TEST(monarch_state_is_repeatable) {
  // 同一入口状态 + 同一行 ⇒ 同一出口状态与同一 token。
  const auto cpp = require_lexer("cpp");
  ST_REQUIRE(cpp != nullptr);
  const std::string_view line = "  // a comment with \"quote\"";
  const MonarchState initial{};
  const auto first = cpp->tokenize_line(line, initial, true);
  const auto second = cpp->tokenize_line(line, initial, true);
  ST_CHECK(first.end_state == second.end_state);
  ST_REQUIRE(first.tokens.size() == second.tokens.size());
  for (std::size_t index = 0; index < first.tokens.size(); ++index) {
    ST_CHECK_EQ(first.tokens[index].begin, second.tokens[index].begin);
    ST_CHECK_EQ(first.tokens[index].end, second.tokens[index].end);
    ST_CHECK_EQ(first.tokens[index].type, second.tokens[index].type);
  }
}

ST_TEST(monarch_bracket_depth_increments_per_nesting_level) {
  // 嵌套括号的彩虹配色靠**深度**，而深度必须由词法器给出：
  // 光凭 TokenKind 只知道“这是标点”，分不出 `f(g(h(x)))` 里哪对括对应哪对。
  //
  // 本用例钉住三件事：
  //  ① 开括号深度递增（最外层 = 1），闭括号与对应的开括号同层；
  //  ② 深度跨行延续（函数体跨几十行时不能逐行归零，否则颜色逐行乱跳）；
  //  ③ `<>` **不参与**（C++ 模板实参与尖括号词法上无法区分，
  //    算进去会让 `#include <map>` 上色）。
  const auto cpp = require_lexer("cpp");
  ST_REQUIRE(cpp != nullptr);

  MonarchState state{};
  const auto line1 = cpp->tokenize_line("f(g(h(x)))", state, true);
  state = line1.end_state;
  std::vector<std::uint8_t> levels;
  for (const auto& token : line1.tokens) {
    if (token.bracket_level > 0) levels.push_back(token.bracket_level);
  }
  // `f( g( h( x ) ) )` → 开 1 2 3，闭 3 2 1
  ST_REQUIRE(levels.size() == 6U);
  ST_CHECK_EQ(levels[0], static_cast<std::uint8_t>(1));
  ST_CHECK_EQ(levels[1], static_cast<std::uint8_t>(2));
  ST_CHECK_EQ(levels[2], static_cast<std::uint8_t>(3));
  ST_CHECK_EQ(levels[3], static_cast<std::uint8_t>(3));
  ST_CHECK_EQ(levels[4], static_cast<std::uint8_t>(2));
  ST_CHECK_EQ(levels[5], static_cast<std::uint8_t>(1));

  // 跨行延续：上面结束时深度回到 0；这里开一个不复位的层级验证延续
  MonarchState open{};
  const auto a = cpp->tokenize_line("void f() {", open, true);
  open = a.end_state;
  ST_CHECK_EQ(open.bracket_depth, static_cast<std::uint16_t>(1));   // `{` 还开着
  const auto b = cpp->tokenize_line("  if (x) { y(); }", open, true);
  // `(` 应接在第 2 层（外层 `{` + 本行 `(`）
  std::vector<std::uint8_t> inner;
  for (const auto& token : b.tokens) {
    if (token.bracket_level > 0) inner.push_back(token.bracket_level);
  }
  ST_REQUIRE(!inner.empty());
  ST_CHECK_EQ(inner[0], static_cast<std::uint8_t>(2));   // `(` 在 `{` 里
  ST_CHECK_EQ(b.end_state.bracket_depth, static_cast<std::uint16_t>(1));

  // `<>` 不参与：include 行不应产出任何带深度（level > 0）的 token
  MonarchState angle{};
  const auto inc = cpp->tokenize_line("#include <map>", angle, true);
  for (const auto& token : inc.tokens) {
    ST_CHECK_EQ(token.bracket_level, static_cast<std::uint8_t>(0));
  }
}

ST_TEST(monarch_include_splits_into_four_segments_and_pops) {
  // `#include <x>` 必须分成四段：指令 / `<` / 文件名 / `>`。
  //
  // 这条规则的形式是**组动作 + 组内元素自带 `next: "@pop"`**：
  //   ["(\\s*)(<)([^<>]*)(>)",
  //    ["", "keyword.directive.include.begin", "string.include.identifier",
  //     {"token": "keyword.directive.include.end", "next": "@pop"}]]
  //
  // 早期实现有两个缺陷，都是用户实测报出来的：
  //  ① 组内元素的 `next` 被丢掉 → 状态卡在 `include` 里，
  //     从**第二条** `#include` 起整行被逐字节打成 plain；
  //  ② 行尾 `\r` 落回未覆盖区间 → 渲染成可见方块。
  const auto cpp = require_lexer("cpp");
  ST_REQUIRE(cpp != nullptr);

  MonarchState state{};
  const char* lines[] = {
      // 用 LF 行尾：归一后的正常形态（`read_text` 已不允许 `\r` 进缓冲）
      "#include <cstdint>", "#include <optional>", "#include <span>",
      "#include <string>", "#include <string_view>", "#include <vector>",
  };
  for (const char* line : lines) {
    const std::string_view text(line);
    const auto out = cpp->tokenize_line(text, state, true);
    state = out.end_state;

    // 四段都必须在（且顺序/边界正确）
    const auto type_at = [&out, cpp](std::size_t column) -> std::string {
      for (const auto& token : out.tokens) {
        if (token.begin == column) return std::string(cpp->type_name(token.type));
      }
      return "<missing>";
    };
    // 列位置按官方定义的实际语义：`#include` 是 8 字符，
    // 然后 `(\s*)` 吃到空格（1 字节），`<` 因此从第 9 列开始。
    ST_CHECK_EQ(type_at(0), std::string("keyword.directive.include.cpp"));
    ST_CHECK_EQ(type_at(8), std::string(""));  // `(\\s*)` 这组 token 为空
    ST_CHECK_EQ(type_at(9), std::string("keyword.directive.include.begin.cpp"));
    ST_CHECK_EQ(type_at(10), std::string("string.include.identifier.cpp"));
    const std::size_t close_at = text.size() - 1;  // 最后一个字符就是 `>`
    ST_CHECK_EQ(type_at(close_at), std::string("keyword.directive.include.end.cpp"));

    // **整行必须被覆盖满**，不留空洞（空洞会让渲染侧凭空画点什么）。
    std::size_t covered = 0;
    for (const auto& token : out.tokens) {
      ST_CHECK_EQ(token.begin, covered);
      covered = token.end;
    }
    ST_CHECK_EQ(covered, text.size());
  }
}

ST_TEST(monarch_crlf_line_endings_do_not_break_dollar_rules) {
  // CRLF 文件的每一行都带着尾部的 `\r`。若引擎把它原样交给匹配器，
  // 所有以 `$` 结尾的规则（注释、行长断言等）都会失配——症状是
  // 「注释没颜色 + 中文逐字节变白」，而词法状态看起来完全正常。
  // 实测踩过：`include/st/core/fs.hpp`（CRLF）整片注释不着色。
  const auto cpp = require_lexer("cpp");
  ST_REQUIRE(cpp != nullptr);

  MonarchState state{};
  const std::string_view text = "/// 文件系统与路径工具\r";
  const auto out = cpp->tokenize_line(text, state, true);
  ST_REQUIRE(!out.tokens.empty());
  ST_CHECK_EQ(std::string(cpp->type_name(out.tokens[0].type)), std::string("comment.cpp"));
  // 整行只应有**一个** token：注释本体。
  //
  // 不允许多出占位 token：真正的修法在 `st::fs::read_text` 把 CRLF 归一成 LF，
  // 缓冲里根本不会有 `\r`。引擎这里剥 `\r` 只是防御（防止别的调用方漏归一），
  // 但在被剥掉的位置**不补占位**——补了就是掩盖「文本没归一」这个真问题。
  ST_CHECK_EQ(out.tokens.size(), static_cast<std::size_t>(1));

  MonarchState probe{};
  const std::string_view text2 = "// 说明\r";
  const auto line2 = cpp->tokenize_line(text2, probe, true);
  ST_REQUIRE(!line2.tokens.empty());
  ST_CHECK_EQ(std::string(cpp->type_name(line2.tokens[0].type)), std::string("comment.cpp"));
  ST_CHECK_EQ(line2.tokens.size(), static_cast<std::size_t>(1));
}

ST_TEST(monarch_block_comment_carries_across_lines) {
  // 跨行块注释：状态必须带到下一行——这正是内置词法器会判错、
  // 需要结构高亮补的地方（本次改造存在的理由之一）。
  const auto cpp = require_lexer("cpp");
  ST_REQUIRE(cpp != nullptr);
  MonarchState state{};
  const auto open = cpp->tokenize_line("/* start", state, true);
  state = open.end_state;
  ST_CHECK(!(state == MonarchState{}));
  const auto middle = cpp->tokenize_line("   still comment", state, true);
  state = middle.end_state;
  ST_REQUIRE(!middle.tokens.empty());
  ST_CHECK_EQ(std::string(cpp->type_name(middle.tokens[0].type)), std::string("comment.cpp"));
  const auto close = cpp->tokenize_line("  end */ int x;", state, true);
  // 块注释收尾后状态必须回到「与文件开头等价」——注意不是全零：
  // 栈里始终压着起始状态（深度 1），所以与 `MonarchState{}` 比较会假红。
  // 正确的判据是「同一入口从零开始时得到的出口状态」。
  const auto fresh = cpp->tokenize_line("  end */ int x;", MonarchState{}, true);
  ST_CHECK(close.end_state == fresh.end_state);
}

// ============================ 类型映射 ============================

ST_TEST(monarch_token_kind_mapping) {
  using st::text::TokenKind;
  const auto kind_of = [](std::string_view name) {
    return static_cast<TokenKind>(st::text::monarch_token_kind(name));
  };
  ST_CHECK(kind_of("comment.cpp") == TokenKind::Comment);
  ST_CHECK(kind_of("keyword.directive.include.cpp") == TokenKind::Keyword);
  ST_CHECK(kind_of("string.include.identifier.cpp") == TokenKind::String);
  ST_CHECK(kind_of("number.hex.cpp") == TokenKind::Number);
  ST_CHECK(kind_of("regexp.js") == TokenKind::Regexp);
  ST_CHECK(kind_of("variable.other.php") == TokenKind::Variable);
  ST_CHECK(kind_of("variable.language.this.cpp") == TokenKind::Self);
  ST_CHECK(kind_of("meta.preprocessor.php") == TokenKind::Meta);
  ST_CHECK(kind_of("delimiter.parenthesis.cpp") == TokenKind::Punctuation);
  ST_CHECK(kind_of("operator.sql") == TokenKind::Operator);
  ST_CHECK(kind_of("tag.html") == TokenKind::Tag);
  ST_CHECK(kind_of("attribute.name.html") == TokenKind::Attribute);
  ST_CHECK(kind_of("type.json") == TokenKind::Type);
  ST_CHECK(kind_of("identifier.cpp") == TokenKind::Plain);
  ST_CHECK(kind_of("") == TokenKind::Plain);
  ST_CHECK(kind_of("somethingUnknown.xx") == TokenKind::Plain);
}

ST_TEST(monarch_enum_order_matches_highlight) {
  // `monarch_token_kind` 用整数常量表达 `TokenKind` 的取值（避免头文件互相包含）。
  // 这条把对应关系钉死：改了 `highlight.hpp` 的顺序而忘了同步，这里立刻红。
  using st::text::TokenKind;
  ST_CHECK_EQ(static_cast<int>(TokenKind::Plain), 0);
  ST_CHECK_EQ(static_cast<int>(TokenKind::Keyword), 1);
  ST_CHECK_EQ(static_cast<int>(TokenKind::Type), 2);
  ST_CHECK_EQ(static_cast<int>(TokenKind::String), 3);
  ST_CHECK_EQ(static_cast<int>(TokenKind::Number), 4);
  ST_CHECK_EQ(static_cast<int>(TokenKind::Comment), 5);
  ST_CHECK_EQ(static_cast<int>(TokenKind::Function), 6);
  ST_CHECK_EQ(static_cast<int>(TokenKind::Operator), 7);
  ST_CHECK_EQ(static_cast<int>(TokenKind::Punctuation), 8);
  ST_CHECK_EQ(static_cast<int>(TokenKind::Preprocessor), 9);
  ST_CHECK_EQ(static_cast<int>(TokenKind::Builtin), 10);
  ST_CHECK_EQ(static_cast<int>(TokenKind::Attribute), 11);
  ST_CHECK_EQ(static_cast<int>(TokenKind::Key), 12);
  ST_CHECK_EQ(static_cast<int>(TokenKind::Tag), 13);
  ST_CHECK_EQ(static_cast<int>(TokenKind::Inserted), 14);
  ST_CHECK_EQ(static_cast<int>(TokenKind::Deleted), 15);
  ST_CHECK_EQ(static_cast<int>(TokenKind::Regexp), 16);
  ST_CHECK_EQ(static_cast<int>(TokenKind::Variable), 17);
  ST_CHECK_EQ(static_cast<int>(TokenKind::Meta), 18);
  ST_CHECK_EQ(static_cast<int>(TokenKind::Self), 19);
}

ST_TEST(monarch_token_kind_names) {
  using st::text::TokenKind;
  ST_CHECK_EQ(std::string(st::text::to_string(TokenKind::Regexp)), std::string("regexp"));
  ST_CHECK_EQ(std::string(st::text::to_string(TokenKind::Variable)), std::string("variable"));
  ST_CHECK_EQ(std::string(st::text::to_string(TokenKind::Meta)), std::string("meta"));
  ST_CHECK_EQ(std::string(st::text::to_string(TokenKind::Self)), std::string("self"));
}
