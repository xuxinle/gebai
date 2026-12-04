#include "syntax_boost.hpp"

#include <optional>
#include <string>

#if __has_include("st/treesitter/treesitter.hpp")
#include "st/treesitter/treesitter.hpp"
#define GBCODE_HAS_TREESITTER 1
#else
#define GBCODE_HAS_TREESITTER 0
#endif

#if GBCODE_HAS_TREESITTER
// 语言包导出的入口（静态链接）。按需增删——每加一种语言要同时加它的
// 语法包源（见 `st.pkg` 的 `optional_sources`）与这里的一行。
extern "C" const void* tree_sitter_cpp(void);
#endif

namespace gbcode {
namespace {

#if GBCODE_HAS_TREESITTER
/// 语言名 → （语言包入口, tree-sitter 用的语言名）。
///
/// 两处名字**不一样**：编辑器叫 `"cpp"`，而 `Kind` 映射表里的语言键也必须是
/// `"cpp"`（表按它匹配专属项）。语言包入口则是 C 符号 `tree_sitter_cpp`。
struct LanguageEntry {
  std::string_view editor_name;
  const void* (*entry)();
  std::string_view tree_sitter_name;
};

constexpr LanguageEntry kLanguages[] = {
    {"cpp", &tree_sitter_cpp, "cpp"},
    // 注：没有 `"c"`。C 语法包（`tree-sitter-c`）没编进 gbcode——它只多覆盖
    // 几千行 C 代码，却要多带一份几百 KB 的语法表。要加就同时加
    // `st.pkg` 的 `optional_sources` 与这里一行，缺一项就是链接期 `undefined symbol`。
};

/// 把 tree-sitter 的 `Kind` 映射到编辑器的 `TokenKind`。
///
/// 只映射**本模块负责的那几类**；其余返回 `Plain` 表示"不表态"
/// （调用方会保留词法器给它的结论）。
auto to_token_kind(st::treesitter::Kind kind) -> st::text::TokenKind {
  switch (kind) {
    case st::treesitter::Kind::Comment: return st::text::TokenKind::Comment;
    case st::treesitter::Kind::String: return st::text::TokenKind::String;
    case st::treesitter::Kind::Char: return st::text::TokenKind::String;
    case st::treesitter::Kind::Number: return st::text::TokenKind::Number;
    default: return st::text::TokenKind::Plain;
  }
}
#endif

}  // namespace

auto syntax_available() -> bool {
#if GBCODE_HAS_TREESITTER
  return st::treesitter::available();
#else
  return false;
#endif
}

auto syntax_language_for(std::string_view editor_language) -> std::string_view {
#if GBCODE_HAS_TREESITTER
  for (const auto& item : kLanguages) {
    if (item.editor_name == editor_language) return item.tree_sitter_name;
  }
#else
  (void)editor_language;
#endif
  return {};
}

auto syntax_spans(std::string_view editor_language, std::string_view text)
    -> std::vector<st::text::Token> {
  std::vector<st::text::Token> tokens;
#if GBCODE_HAS_TREESITTER
  if (!st::treesitter::available()) return tokens;
  if (text.empty()) return tokens;

  // 找语言包入口。找不到就是"本编辑器语言没有语法包"——返回空，调用方退词法器。
  const void* (*entry)() = nullptr;
  std::string_view tree_sitter_name;
  for (const auto& item : kLanguages) {
    if (item.editor_name == editor_language) {
      entry = item.entry;
      tree_sitter_name = item.tree_sitter_name;
      break;
    }
  }
  if (entry == nullptr) return tokens;

  const auto language = st::treesitter::Language::from_handle(
      const_cast<void*>(entry()), tree_sitter_name);
  if (!language.valid()) return tokens;

  const auto spans = st::treesitter::lexical_spans(language, text);
  tokens.reserve(spans.size());
  for (const auto& span : spans) {
    const auto kind = to_token_kind(span.kind);
    if (kind == st::text::TokenKind::Plain) continue;   // 不表态的类别不输出
    tokens.push_back(st::text::Token{kind, span.begin, span.end});
  }
#else
  (void)editor_language;
  (void)text;
#endif
  return tokens;
}

// ─────────────────────────────────────────────────────────────────────
// SyntaxRefresher —— 把连续编辑合并成停手后的一次解析
// ─────────────────────────────────────────────────────────────────────

void SyntaxRefresher::notify_edit(std::string_view text) {
  // 存副本：编辑器传的 view 指向它自己的缓冲，下一帧可能就失效了。
  // 这里不解析——正是"合并在停手后"的关键：解析只发生一次。
  text_.assign(text);
  dirty_ = true;
  last_edit_ = std::chrono::steady_clock::now();
}

void SyntaxRefresher::notify_language(std::string_view language) {
  language_.assign(language);
  // 切语言时**把待处理的编辑一并吃掉**：旧语言的重解结果对新语言毫无意义。
  // 不这么做的话，切完语言会先被上一次编辑的旧结果覆盖一次（看起来像"高亮闪一下"）。
  dirty_ = true;
  last_edit_ = std::chrono::steady_clock::now();
}

auto SyntaxRefresher::poll() -> std::optional<std::vector<st::text::Token>> {
  if (!dirty_) return std::nullopt;
  if (std::chrono::steady_clock::now() - last_edit_ < kIdleDelay) return std::nullopt;

  dirty_ = false;

  // 行数超限：**返回空 vector**（明确表示"该清掉了"），而不是 nullopt。
  // 二者语义不同——nullopt 是"我没意见，别动"，空 vector 是"我查过了，没有"。
  // 超限时若返回 nullopt，上一次大文件的覆盖会一直留在画面上。
  std::size_t lines = 1;
  for (const char ch : text_) {
    if (ch == '\n') ++lines;
  }
  if (lines > kMaxLines) return std::vector<st::text::Token>{};
  if (language_.empty()) return std::vector<st::text::Token>{};

  return syntax_spans(language_, text_);
}

}  // namespace gbcode
