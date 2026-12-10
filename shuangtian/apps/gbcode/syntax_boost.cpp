#include "syntax_boost.hpp"

#include <algorithm>
#include <chrono>
#include <optional>
#include <utility>

#include "st/core/json.hpp"
#include "st/text/monarch.hpp"

namespace gbcode {
namespace {

/// 编辑器语言名 → Monarch 语言 id 的别名表。
///
/// ## 为什么需要这张表（不能靠 `monarch_language(name)` 自己兜）
///
/// 编辑器的语言名来自**文件扩展名**（`st::text::language_from_path`），
/// 它有一套自己的口径（`c` / `cxx` / `hpp` / `bash` / `md` / `tsx` …），
/// 而 Monarch 的定义按 VSCode 的语言 id 命名（`cpp` / `shell` / `markdown` /
/// `typescript` …）。两套名字的重合度很高，但**不重合的那几个如果直接透传，
/// 表现就是「打开 .h 文件没有颜色」**——静默、难查。
///
/// 所以：先查这张表，命中就用映射值；没命中再原样试一次（同名直通）。
struct AliasEntry {
  std::string_view editor;
  std::string_view monarch;
};

constexpr AliasEntry kAliases[] = {
    // C 与 C++ 在 Monaco 里共用一份定义（`cpp.ts` 同时注册了 `c` 和 `cpp`）。
    {"c", "cpp"},
    {"cxx", "cpp"},
    {"cc", "cpp"},
    {"hpp", "cpp"},
    {"hxx", "cpp"},
    {"hh", "cpp"},
    // Shell 家族
    {"sh", "shell"},
    {"bash", "shell"},
    {"zsh", "shell"},
    // TOML 没有独立定义，INI 那份覆盖了它的写法
    {"toml", "ini"},
    // Objective-C 的常见短名
    {"objc", "objective-c"},
    {"obj-c", "objective-c"},
    // Markdown 的常见写法
    {"md", "markdown"},
    {"mdx", "mdx"},
    // TypeScript 家族（tsx 在 Monaco 里是独立语言，但本仓没有单独提供）
    {"ts", "typescript"},
    {"tsx", "typescript"},
    // Python
    {"py", "python"},
    // JavaScript 家族
    {"js", "javascript"},
    {"jsx", "javascript"},
    {"mjs", "javascript"},
    {"cjs", "javascript"},
    {"coffeescript", "coffee"},
};

}  // namespace

auto derive_edit(std::string_view old_text, std::string_view new_text) -> DerivedEdit {
  const std::size_t shorter = std::min(old_text.size(), new_text.size());
  std::size_t prefix = 0;
  while (prefix < shorter && old_text[prefix] == new_text[prefix]) ++prefix;

  std::size_t suffix = 0;
  while (suffix < shorter - prefix &&
         old_text[old_text.size() - 1 - suffix] == new_text[new_text.size() - 1 - suffix]) {
    ++suffix;
  }

  DerivedEdit edit;
  edit.start = prefix;
  edit.old_end = old_text.size() - suffix;
  edit.new_end = new_text.size() - suffix;
  return edit;
}

auto syntax_available() -> bool { return true; }

auto syntax_language_for(std::string_view editor_language) -> std::string_view {
  if (editor_language.empty()) return {};
  for (const auto& entry : kAliases) {
    if (entry.editor == editor_language) return entry.monarch;
  }
  // 同名直通：先确认 Monarch 真的有这份定义（**不能无条件返回**——
  // 调用方拿它判「这门语言有没有语法包」，返回不存在的名字会让后面
  // 走 `monarch_language()` 拿到 nullptr，白跑一趟）。
  for (const auto& id : st::text::monarch_languages()) {
    if (id == editor_language) return editor_language;
  }
  return {};
}

auto pick_highlight_language(std::string_view page_language,
                            const std::vector<std::string>& buffer_languages,
                            std::size_t active) -> std::string {
  if (active < buffer_languages.size() && !buffer_languages[active].empty()) {
    return buffer_languages[active];
  }
  return std::string(page_language);
}

// ─────────────────────────────────────────────────────────────────────
// SyntaxRefresher —— 把连续编辑合并成停手后的一次计算
// ─────────────────────────────────────────────────────────────────────

struct SyntaxRefresher::State {
  /// 当前语言的词法器（`nullptr` = 这门语言没有定义，退回内置词法器）。
  std::shared_ptr<const st::text::MonarchLexer> lexer{};
  /// 与 `lexer` 配套的语言 id（切语言后旧状态不可复用）。
  std::string language{};
  /// 是否已经因「大文件」推迟过一次首轮计算。
  ///
  /// 作用与 tree-sitter 时代相同：让「推迟」只发生**一次**——
  /// 首轮不阻塞帧，下一轮 `poll` 就真的算。不用这个标志的话每轮都会推迟，
  /// 大文件就永远拿不到着色。
  bool needs_baseline{false};
};

SyntaxRefresher::SyntaxRefresher() : state_(std::make_unique<State>()) {}
SyntaxRefresher::~SyntaxRefresher() = default;
SyntaxRefresher::SyntaxRefresher(SyntaxRefresher&&) noexcept = default;
auto SyntaxRefresher::operator=(SyntaxRefresher&&) noexcept -> SyntaxRefresher& = default;

void SyntaxRefresher::notify_edit(std::string_view text) {
  // 存副本：编辑器传的 view 指向它自己的缓冲，下一帧可能就失效了。
  // 这里不计算——正是"合并在停手后"的关键：计算只发生一次。
  text_.assign(text);
  dirty_ = true;
  last_edit_ = std::chrono::steady_clock::now();
}

void SyntaxRefresher::notify_language(std::string_view language) {
  if (language_ != language) {
    // 切语言/切文件：旧词法器与新语言无关，必须丢。
    state_->lexer.reset();
    state_->language.clear();
    state_->needs_baseline = false;
  }
  language_.assign(language);
  // 切语言时**把待处理的编辑一并吃掉**：旧语言的结果对新语言毫无意义。
  dirty_ = true;
  last_edit_ = std::chrono::steady_clock::now();
}

void SyntaxRefresher::sync_language(std::string_view language) {
  // 幂等：相同就直接返回（理由见头文件）。
  if (language_ == language) return;
  notify_language(language);
}

auto SyntaxRefresher::poll() -> std::optional<std::vector<st::text::Token>> {
  if (!dirty_) return std::nullopt;
  if (std::chrono::steady_clock::now() - last_edit_ < kIdleDelay) return std::nullopt;

  dirty_ = false;
  return compute();
}

auto SyntaxRefresher::resolve_now(std::string_view text, std::string_view language)
    -> std::vector<st::text::Token> {
  if (language_ != language) {
    notify_language(language);
  }
  text_.assign(text);
  dirty_ = false;
  return compute();
}

auto SyntaxRefresher::compute() -> std::vector<st::text::Token> {
  if (language_.empty()) return std::vector<st::text::Token>{};

  const std::string_view monarch_id = syntax_language_for(language_);
  if (monarch_id.empty()) {
    // 这门语言没有定义：**清掉外部结果**（不是"什么都不做"）——
    // 否则切到没支持的语言后，上一门语言的着色会留在画面上。
    state_->lexer.reset();
    state_->language.clear();
    return std::vector<st::text::Token>{};
  }

  // 词法器：语言变了才重新取（进程级缓存，取一次很便宜，但仍省掉重复查找）。
  if (state_->lexer == nullptr || state_->language != std::string(monarch_id)) {
    state_->lexer = st::text::monarch_language(monarch_id);
    state_->language = std::string(monarch_id);
    state_->needs_baseline = false;
    if (state_->lexer == nullptr) {
      // 定义缺失/编译失败：**正常降级**，退回内置词法器（返回空集 = 清掉覆盖）。
      return std::vector<st::text::Token>{};
    }
  }

  // ## 大文件首轮推迟
  //
  // 2000 行约 19ms（cpp），40000 行约 380ms。首次打开时不能卡在帧里。
  // 所以首轮遇到大文件**只返回空**、把 `needs_baseline` 置上；下一轮（已经
  // 停手过一个 `kIdleDelay`）再做那一次全量。之后所有编辑都由编辑器的
  // 按行缓存承担，与文件大小基本无关。
  std::size_t lines = 1;
  for (const char ch : text_) {
    if (ch == '\n') ++lines;
  }
  if (lines > kMaxLines && !state_->needs_baseline) {
    state_->needs_baseline = true;
    dirty_ = true;  // 让下一轮 poll 继续
    last_edit_ = std::chrono::steady_clock::now();
    return std::vector<st::text::Token>{};
  }
  state_->needs_baseline = false;

  // —— 逐行扫描 ——
  //
  // 输出的是**全文绝对偏移**的 token（`MonarchLineTokens` 给的是行内相对，
  // 这里加上行首即得绝对），因为编辑器的外部覆盖按整篇字节区间套。
  std::vector<st::text::Token> tokens;
  tokens.reserve(text_.size() / 4);

  st::text::MonarchState state{};
  std::size_t line_begin = 0;
  while (line_begin <= text_.size()) {
    const std::size_t newline = text_.find('\n', line_begin);
    const bool has_eol = newline != std::string::npos;
    const std::size_t line_end = has_eol ? newline : text_.size();
    const std::string_view line(text_.data() + line_begin, line_end - line_begin);

    const auto scanned = state_->lexer->tokenize_line(line, state, has_eol);
    state = scanned.end_state;
    for (const auto& token : scanned.tokens) {
      const auto kind = static_cast<st::text::TokenKind>(
          st::text::monarch_token_kind(state_->lexer->type_name(token.type)));
      if (kind == st::text::TokenKind::Plain) continue;  // Plain 不覆盖（省内存、也让词法器说话）
      tokens.push_back(st::text::Token{kind, line_begin + token.begin, line_begin + token.end,
                                       token.bracket_level});
    }

    if (!has_eol) break;
    line_begin = line_end + 1;
  }

  parsed_text_ = text_;
  return tokens;
}

}  // namespace gbcode
