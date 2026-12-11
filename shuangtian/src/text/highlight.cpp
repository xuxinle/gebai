#include "st/text/highlight.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <initializer_list>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <optional>

#include "st/core/string.hpp"

namespace st::text {
namespace {

inline constexpr std::size_t npos = std::string_view::npos;

// ============================ 字符分类 ============================

[[nodiscard]] constexpr auto is_digit(char raw) noexcept -> bool {
  return raw >= '0' && raw <= '9';
}

[[nodiscard]] constexpr auto is_hex_digit(char raw) noexcept -> bool {
  return is_digit(raw) || (raw >= 'a' && raw <= 'f') || (raw >= 'A' && raw <= 'F');
}

[[nodiscard]] constexpr auto is_ident_start(char raw) noexcept -> bool {
  return (raw >= 'a' && raw <= 'z') || (raw >= 'A' && raw <= 'Z') || raw == '_' ||
         static_cast<unsigned char>(raw) >= 0x80U;
}

[[nodiscard]] constexpr auto is_ident_continue(char raw) noexcept -> bool {
  return is_ident_start(raw) || is_digit(raw);
}

[[nodiscard]] constexpr auto is_operator_char(char raw) noexcept -> bool {
  switch (raw) {
    case '+': case '-': case '*': case '/': case '%': case '=': case '<': case '>':
    case '!': case '&': case '|': case '^': case '~': case '?': case ':':
      return true;
    default:
      return false;
  }
}

[[nodiscard]] constexpr auto is_punct_char(char raw) noexcept -> bool {
  switch (raw) {
    case '(': case ')': case '[': case ']': case '{': case '}': case ',': case ';': case '.':
      return true;
    default:
      return false;
  }
}

/// 忽略大小写比较（`case_insensitive` 语言用；ASCII 范围）。
[[nodiscard]] auto equal_fold(std::string_view a, std::string_view b) noexcept -> bool {
  if (a.size() != b.size()) return false;
  for (std::size_t index = 0; index < a.size(); ++index) {
    const char lhs = a[index];
    const char rhs = b[index];
    const char lowered_lhs = (lhs >= 'A' && lhs <= 'Z') ? static_cast<char>(lhs + 32) : lhs;
    const char lowered_rhs = (rhs >= 'A' && rhs <= 'Z') ? static_cast<char>(rhs + 32) : rhs;
    if (lowered_lhs != lowered_rhs) return false;
  }
  return true;
}

/// 词表命中判定：表按字典序排好 → 二分；`fold` 时忽略大小写。
[[nodiscard]] auto in_table(std::span<const std::string> table, std::string_view word, bool fold)
    -> bool {
  if (table.empty() || word.empty()) return false;
  if (!fold) {
    return std::ranges::binary_search(table, word) ||
           std::ranges::find(table, word) != table.end();
  }
  return std::ranges::any_of(table, [word](const std::string& item) {
    return equal_fold(item, word);
  });
}

// ============================ 词法扫描器 ============================

/// 单趟线性扫描：输出**升序、互不重叠**的 token 序列（未着色字节为 `Plain`）。
///
/// 与"语法分析"无关，只做词法；因此对半截代码、混合语言内嵌片段（HTML 里的 CSS/JS）也不会失败——
/// 这正是编辑器能"边打字边高亮"的前提。
class Lexer {
 public:
  Lexer(std::string_view code, const LanguageSpec& spec) noexcept : code_(code), spec_(spec) {}

  /// 从给定入口状态继续扫（增量着色用）。
  ///
  /// 入口状态的语义：那一行**开头**已处于某种跨行结构内部（块注释/多行串）。
  /// 具体的“哪种”由调用方从 `HighlightState` 里解码成结束定界符（见 `highlight_lines`）。
  Lexer(std::string_view code, const LanguageSpec& spec, HighlightState entry,
        std::string_view open_terminator, TokenKind open_kind) noexcept
      : code_(code), spec_(spec), entry_(entry), open_terminator_(open_terminator),
        open_kind_(open_kind) {}

  [[nodiscard]] auto run() -> std::vector<Token> {
    if (spec_.diff_like) return run_diff();
    if (spec_.markdown_like) return run_markdown();
    // 入口就处在跨行结构里：把它当成从位置 0 开始的一个 token，一直到找到结束符。
    if (entry_ != HighlightState{}) {
      const std::size_t stop = open_terminator_.empty()
                                   ? code_.size()
                                   : code_.find(open_terminator_, 0);
      pos_ = stop == npos ? code_.size() : stop + open_terminator_.size();
      emit(open_kind_, 0, pos_);
      if (pos_ >= code_.size()) {
        exit_ = entry_;
        return std::move(out_);
      }
    }
    while (pos_ < code_.size()) {
      if (!step()) break;
    }
    flush_plain(pos_);
    return std::move(out_);
  }

  /// 扫完后停在哪个跨行结构里（`HighlightState{}` = 无）。
  [[nodiscard]] auto exit_state() const noexcept -> HighlightState { return exit_; }

 private:
  // —— 通用扫描 ——

  [[nodiscard]] auto matches(std::string_view text) const -> bool {
    return code_.size() - pos_ >= text.size() && code_.compare(pos_, text.size(), text) == 0;
  }

  [[nodiscard]] auto at_line_start() const -> bool {
    std::size_t index = pos_;
    while (index > 0) {
      const char raw = code_[index - 1];
      if (raw == '\n') return true;
      if (raw != ' ' && raw != '\t') return false;
      --index;
    }
    return true;
  }

  void flush_plain(std::size_t stop) {
    if (stop > plain_begin_) push(TokenKind::Plain, plain_begin_, stop);
    plain_begin_ = stop;
  }

  void push(TokenKind kind, std::size_t begin, std::size_t end) {
    if (end <= begin) return;
    if (!out_.empty() && out_.back().kind == kind && out_.back().end == begin) {
      out_.back().end = end;
      return;
    }
    out_.push_back(Token{kind, begin, end});
  }

  void emit(TokenKind kind, std::size_t begin, std::size_t end) {
    flush_plain(begin);
    push(kind, begin, end);
    plain_begin_ = end;
  }

  /// 取一个字符（不消费）。
  [[nodiscard]] auto peek(std::size_t offset) const -> char {
    return pos_ + offset < code_.size() ? code_[pos_ + offset] : '\0';
  }

  [[nodiscard]] auto has(std::string_view text) const noexcept -> bool {
    return !text.empty();
  }

  /// 一次词法判定；返回 false 表示已到末尾（提前结束）。
  auto step() -> bool {
    const char raw = code_[pos_];
    if (raw == ' ' || raw == '\t' || raw == '\n' || raw == '\r' || raw == '\f' || raw == '\v') {
      ++pos_;
      return true;
    }
    // 注释
    if (has(spec_.line_comment) && matches(spec_.line_comment)) {
      line_comment();
      return true;
    }
    if (has(spec_.line_comment_alt) && matches(spec_.line_comment_alt)) {
      line_comment();
      return true;
    }
    if (has(spec_.block_comment_begin) && has(spec_.block_comment_end) &&
        matches(spec_.block_comment_begin)) {
      block_comment();
      return true;
    }
    // 预处理
    if (spec_.preprocessor && raw == '#' && at_line_start()) {
      preprocessor_line();
      return true;
    }
    // 标记语言标签
    if (has(spec_.tag_begin) && matches(spec_.tag_begin)) {
      tag();
      return true;
    }
    // 带前缀的原始字符串（`R"(`、`r#"`、`f"`、`@"`…）
    for (const std::string& prefix : spec_.string_prefixes) {
      if (!has(prefix) || !matches(prefix)) continue;
      prefixed_string(prefix);
      return true;
    }
    // 字符串
    if (spec_.triple_quote && (matches("\"\"\"") || matches("'''"))) {
      delimited_string(matches("\"\"\"") ? "\"\"\"" : "'''");
      return true;
    }
    if (raw == '"' && spec_.double_quote) {
      const std::size_t begin = pos_;
      quoted_string('"');
      reclassify_string_key(begin);
      return true;
    }
    if (raw == '\'' && spec_.single_quote) {
      const std::size_t begin = pos_;
      quoted_string('\'');
      reclassify_string_key(begin);
      return true;
    }
    if (raw == '`' && spec_.backtick_string) {
      quoted_string('`');
      return true;
    }
    // 属性/装饰器（`@Override`、`@media`）
    if (has(spec_.attribute_prefix) && matches(spec_.attribute_prefix)) {
      attribute();
      return true;
    }
    // 数字
    if (is_digit(raw) || (raw == '.' && is_digit(peek(1)))) {
      number();
      return true;
    }
    // 标识符
    if (is_ident_start(raw) || (spec_.css_like && (raw == '#' || raw == '.' || raw == '-') &&
                                is_ident_start(peek(1)))) {
      identifier();
      return true;
    }
    if (is_operator_char(raw)) {
      run_of(TokenKind::Operator, is_operator_char);
      return true;
    }
    if (is_punct_char(raw)) {
      run_of(TokenKind::Punctuation, is_punct_char);
      return true;
    }
    ++pos_;
    return true;
  }

  // —— 各类词法单元 ——

  /// 从当前位置吃到行尾（可选：吞掉行尾续行符 `\` 连起的下一行）。
  void line_of(TokenKind kind, bool join_continuations) {
    const std::size_t begin = pos_;
    while (pos_ < code_.size() && code_[pos_] != '\n') ++pos_;
    if (join_continuations) {
      while (pos_ > begin && code_[pos_ - 1] == '\\' && pos_ < code_.size() &&
             code_[pos_] == '\n') {
        ++pos_;
        while (pos_ < code_.size() && code_[pos_] != '\n') ++pos_;
      }
    }
    emit(kind, begin, pos_);
  }

  void line_comment() { line_of(TokenKind::Comment, false); }

  /// 预处理行：`#` 起。
  ///
  /// ## 两种形态（由 `LanguageSpec::preprocessor_directives` 决定）
  ///
  /// - **表为空**（默认，其它语言的 Shebang / `<?php` / Shell 注释）→ 整行
  ///   `Preprocessor`（旧行为，零改动）。
  /// - **表非空**（C/C++，表里是 `include`/`define`/`ifdef`…）→ 逐段分类：
  ///   · `#` 与指令名（含两者之间的空白）→ `Preprocessor`（VSCode 的
  ///     `keyword.control.directive.*`，`#include` / `#define` 都是这个）；
  ///   · 行内其余部分交给**常规规则**（所以头文件名是字符串、宏名是普通标识符）
  ///     ——否则整行一个色，而真实编辑器里 `#include "x.h"` 是**三种颜色**。
  ///   · 续行（行尾 `\`）跟着一起走，避免把第二行当成普通代码。
  void preprocessor_line() {
    if (spec_.preprocessor_directives.empty()) {
      line_of(TokenKind::Preprocessor, true);
      return;
    }
    const std::size_t begin = pos_;
    const std::size_t line_end = [&] {
      std::size_t at = code_.find('\n', pos_);
      return at == npos ? code_.size() : at;
    }();
    // `#` + 其后的空白 + 指令名（三者合起来才是“指令本身”）。
    std::size_t at = pos_ + 1;
    while (at < line_end && (code_[at] == ' ' || code_[at] == '\t')) ++at;
    const std::size_t name_begin = at;
    while (at < line_end && is_ident_continue(code_[at])) ++at;
    const std::string_view name = code_.substr(name_begin, at - name_begin);
    if (name.empty()) {
      // `#` 后面没有指令名（单行 `#` 或 `#!`）：整行归 Preprocessor，按旧口径。
      line_of(TokenKind::Preprocessor, true);
      return;
    }
    // 只对**认识的指令**拆开（未知的 `#foo` 仍整行上色，与旧行为一致）。
    const bool known = in_table(spec_.preprocessor_directives, name, false);
    if (!known) {
      line_of(TokenKind::Preprocessor, true);
      return;
    }
    pos_ = at;
    emit(TokenKind::Preprocessor, begin, at);
    // 行内其余部分由主循环接着处理（它会走常规规则：字符串/标识符/标点…）
    (void)line_end;
  }

  void block_comment() {
    const std::size_t begin = pos_;
    pos_ += spec_.block_comment_begin.size();
    const std::size_t stop = code_.find(spec_.block_comment_end, pos_);
    if (stop == npos) {
      // 未闭合：一直拖到文末——记下“本块结束时仍在块注释内”（增量着色靠它接续）。
      exit_.block_comment = 1;
      pos_ = code_.size();
    } else {
      pos_ = stop + spec_.block_comment_end.size();
    }
    emit(TokenKind::Comment, begin, pos_);
  }

  /// 定界字符串（三引号 / 原始串）：可跨行，未闭合则到文末。
  void delimited_string(std::string_view delimiter) {
    const std::size_t begin = pos_;
    pos_ += delimiter.size();
    const std::size_t stop = code_.find(delimiter, pos_);
    pos_ = stop == npos ? code_.size() : stop + delimiter.size();
    emit(TokenKind::String, begin, pos_);
  }

  /// 带前缀的原始字符串：`前缀` 形如 `R"(` / `r#"` / `f"` / `@"`。
  /// 收尾定界按「引号前 `#` 的逆序 + 引号」推导（`R"(` → `)"`；`r#"` → `"#`；`f"` → `"`）。
  void prefixed_string(const std::string& prefix) {
    const std::size_t begin = pos_;
    std::size_t quote_index = prefix.size();
    while (quote_index > 0 && prefix[quote_index - 1] != '"' && prefix[quote_index - 1] != '\'') {
      --quote_index;
    }
    if (quote_index == 0) {
      // 前缀里没有引号（配置错误）→ 按普通标识符处理，避免吞掉整份代码
      ++pos_;
      return;
    }
    const char quote = prefix[quote_index - 1];
    std::size_t hashes = 0;
    while (quote_index >= 1 + hashes + 1 && prefix[quote_index - 1 - 1 - hashes] == '#') ++hashes;
    std::string closing;
    closing.append(hashes, '#');
    closing.push_back(quote);
    pos_ += prefix.size();
    const std::size_t stop = code_.find(closing, pos_);
    pos_ = stop == npos ? code_.size() : stop + closing.size();
    emit(TokenKind::String, begin, pos_);
  }

  /// 引号串；`multiline_quoted` 为真时可跨行（模板串），否则未闭合止于行尾。
  void quoted_string(char quote) {
    const std::size_t begin = pos_;
    const bool escapes = quote == '\'' ? spec_.escape_in_single : true;
    ++pos_;
    while (pos_ < code_.size()) {
      const char raw = code_[pos_];
      if (escapes && raw == '\\') {
        pos_ += 2;
        continue;
      }
      if (raw == quote) {
        ++pos_;
        break;
      }
      if (raw == '\n' && !spec_.multiline_quoted) break;
      ++pos_;
    }
    if (pos_ > code_.size()) pos_ = code_.size();
    emit(TokenKind::String, begin, pos_);
  }

  /// 标记语言标签：`<name attr="v">` —— 名字按 `Tag`、属性名按 `Attribute`、值按 `String`。
  void tag() {
    const std::size_t begin = pos_;
    emit(TokenKind::Punctuation, begin, begin + spec_.tag_begin.size());
    pos_ += spec_.tag_begin.size();
    // `/` 与 `!`/`?`（注释、声明）前缀
    while (pos_ < code_.size() && (code_[pos_] == '/' || code_[pos_] == '!' || code_[pos_] == '?')) {
      ++pos_;
    }
    // 标签名
    const std::size_t name_begin = pos_;
    while (pos_ < code_.size() && (is_ident_continue(code_[pos_]) || code_[pos_] == '-' ||
                                   code_[pos_] == ':')) {
      ++pos_;
    }
    if (pos_ > name_begin) emit(TokenKind::Tag, name_begin, pos_);
    // 标签内部：属性名 / 字符串值 / `=`
    while (pos_ < code_.size() && !matches(spec_.tag_end)) {
      const char raw = code_[pos_];
      if (raw == '"' || raw == '\'') {
        quoted_string(raw);
        continue;
      }
      if (is_ident_start(raw)) {
        const std::size_t attr_begin = pos_;
        while (pos_ < code_.size() && (is_ident_continue(code_[pos_]) || code_[pos_] == '-' ||
                                       code_[pos_] == ':')) {
          ++pos_;
        }
        emit(TokenKind::Attribute, attr_begin, pos_);
        continue;
      }
      if (raw == '=') {
        ++pos_;
        emit(TokenKind::Operator, pos_ - 1, pos_);
        continue;
      }
      if (raw == ' ' || raw == '\t' || raw == '\n' || raw == '\r') {
        ++pos_;
        continue;
      }
      ++pos_;
    }
    if (pos_ < code_.size() && matches(spec_.tag_end)) {
      const std::size_t mark = pos_;
      pos_ += spec_.tag_end.size();
      emit(TokenKind::Punctuation, mark, pos_);
    }
  }

  /// 属性/装饰器：前缀符（`@`）起，其后标识符按 `Attribute` 着色。
  ///
  /// 两种形态都要支持（用户可稳定判定的语法，不需要猜测）：
  ///   · `@decorator`（Java/Python/TypeScript）：前缀后**直接**跟名字；
  ///   · `#[derive]`（Rust）：前缀后跟一个**方括号包裹**的名字列表。
  ///     旧实现只把 `#` 当成 Operator 发出去，`derive` 本体 **保持 Plain**——
  ///     代码注释里已经写了"如 Rust 的 `#[derive]`"，但没真的给它着色。
  void attribute() {
    const std::size_t begin = pos_;
    pos_ += spec_.attribute_prefix.size();
    // `#[…]`：把方括号内的名字列表都当属性（括号本身走标点色）。
    if (pos_ < code_.size() && code_[pos_] == '[') {
      emit(TokenKind::Operator, begin, pos_);   // 前缀符号
      emit(TokenKind::Punctuation, pos_, pos_ + 1);
      ++pos_;
      const std::size_t inner_begin = pos_;
      while (pos_ < code_.size() && code_[pos_] != ']' && code_[pos_] != '\n') {
        // 名字之间可能夹着 `(` 参数（`#[cfg(target_os = "linux")]`）：
        // 名字本身照常着，括号/字串/等号交给各自的分支。
        if (is_ident_start(code_[pos_])) {
          const std::size_t name_begin = pos_;
          while (pos_ < code_.size() && (is_ident_continue(code_[pos_]) || code_[pos_] == ':')) {
            ++pos_;
          }
          emit(TokenKind::Attribute, name_begin, pos_);
        } else if (code_[pos_] == '"') {
          quoted_string('"');
        } else {
          const std::size_t mark = pos_;
          ++pos_;
          emit(TokenKind::Operator, mark, pos_);
        }
      }
      if (pos_ > inner_begin && pos_ < code_.size() && code_[pos_] == ']') {
        emit(TokenKind::Punctuation, pos_, pos_ + 1);
        ++pos_;
      }
      return;
    }
    // 属性名允许带命名空间点与连字符（`@kotlin.jvm.JvmStatic`、`@data-test`）
    const std::size_t name_begin = pos_;
    while (pos_ < code_.size() && (is_ident_continue(code_[pos_]) || code_[pos_] == '.' ||
                                   code_[pos_] == '-')) {
      ++pos_;
    }
    if (pos_ == name_begin) {
      // 前缀后什么都没有：只把前缀按运算符着色，别把后面的结构吞掉。
      emit(TokenKind::Operator, begin, pos_);
      return;
    }
    emit(TokenKind::Attribute, begin, pos_);
  }

  /// 引号串后若紧跟键分隔符（`:` / `=`），把它从 String 改写为 Key（JSON/YAML/TOML 的对象键）。
  void reclassify_string_key(std::size_t begin) {
    if (!spec_.key_value_keys) return;
    if (!next_is_key_separator()) return;
    if (out_.empty() || out_.back().begin != begin) return;
    out_.back().kind = TokenKind::Key;
  }

  void number() {
    const std::size_t begin = pos_;
    const bool radix_prefix =
        code_[pos_] == '0' && pos_ + 1 < code_.size() &&
        (code_[pos_ + 1] == 'x' || code_[pos_ + 1] == 'X' || code_[pos_ + 1] == 'b' ||
         code_[pos_ + 1] == 'B' || code_[pos_ + 1] == 'o' || code_[pos_ + 1] == 'O');
    if (radix_prefix) {
      pos_ += 2;
      while (pos_ < code_.size() && (is_hex_digit(code_[pos_]) || code_[pos_] == '_')) ++pos_;
    } else {
      while (pos_ < code_.size() && (is_digit(code_[pos_]) || code_[pos_] == '_')) ++pos_;
      if (pos_ + 1 < code_.size() && code_[pos_] == '.' && is_digit(code_[pos_ + 1])) {
        ++pos_;
        while (pos_ < code_.size() && (is_digit(code_[pos_]) || code_[pos_] == '_')) ++pos_;
      }
      if (pos_ < code_.size() && (code_[pos_] == 'e' || code_[pos_] == 'E')) {
        const std::size_t exponent_begin = pos_;
        ++pos_;
        if (pos_ < code_.size() && (code_[pos_] == '+' || code_[pos_] == '-')) ++pos_;
        if (pos_ < code_.size() && is_digit(code_[pos_])) {
          while (pos_ < code_.size() && is_digit(code_[pos_])) ++pos_;
        } else {
          pos_ = exponent_begin;
        }
      }
    }
    // 数值后缀（`f`/`u`/`l`/`i32u8`）与 `#hex` 颜色一并吞掉，避免半截着色
    while (pos_ < code_.size() && (is_ident_continue(code_[pos_]) || code_[pos_] == '.')) {
      if (code_[pos_] == '.' && !(pos_ + 1 < code_.size() && is_digit(code_[pos_ + 1]))) break;
      ++pos_;
    }
    emit(TokenKind::Number, begin, pos_);
  }

  /// 标识符 → 关键字/类型/内建/属性/键/函数名；都不匹配则保持 `Plain`。
  void identifier() {
    const std::size_t begin = pos_;
    // CSS 风格的选择器：`#id` / `.class` 前导符号
    if (spec_.css_like && (code_[pos_] == '#' || code_[pos_] == '.')) ++pos_;
    while (pos_ < code_.size() && (is_ident_continue(code_[pos_]) ||
                                   (spec_.css_like && code_[pos_] == '-'))) {
      ++pos_;
    }
    const std::string_view word = code_.substr(begin, pos_ - begin);
    const bool fold = spec_.case_insensitive;

    if (in_table(spec_.keywords, word, fold) || in_table(spec_.definition_keywords, word, fold)) {
      // 定义关键字（`fn`/`def`/`class`）即使在关键字表里缺席也按关键字着色：
      // 它同时是"其后标识符是函数/类型名"的判定依据（见 `follows_definition_keyword`）。
      emit(TokenKind::Keyword, begin, pos_);
      last_keyword_ = word;
      last_keyword_end_ = pos_;
      return;
    }
    if (in_table(spec_.types, word, fold)) {
      emit(TokenKind::Type, begin, pos_);
      last_keyword_ = {};
      return;
    }
    if (in_table(spec_.self_keywords, word, fold)) {
      emit(TokenKind::Self, begin, pos_);
      last_keyword_ = {};
      return;
    }
    if (in_table(spec_.builtins, word, fold)) {
      emit(TokenKind::Builtin, begin, pos_);
      last_keyword_ = {};
      return;
    }
    // **定义关键字之后的名字**（`class Foo` / `struct Point` / `fn run`）——
    // 这是**语法事实**（不需要符号表），因此可靠。
    //
    // ⚠ 这里踩过一个"永远不生效"的坑（2026-12-04）：旧代码在**进本函数之后立刻**
    // `last_keyword_ = {}`（为了"未命中就清掉"），结果等到这一行判断时
    // `last_keyword_` **已经被自己清空** ⇒ `follows_definition_keyword` 恒为假。
    // 实测：`struct Point` 的 `Point`、`class Widget` 的 `Widget` 全是 Plain。
    //
    // 修法：把清空推到"已确定不是定义关键字之后"的每个返回分支里。
    //
    // 分类规则（同样是语法事实，不是猜）：
    //   · 名后紧跟 `(` ⇒ **函数定义**（`def method(`、`fn run(`、`func helper(`）；
    //   · 否则 ⇒ **类型定义**（`class Foo`、`struct Point`、`trait Display`）。
    if (follows_definition_keyword(begin)) {
      emit(next_is_paren() ? TokenKind::Function : TokenKind::Type, begin, pos_);
      last_keyword_ = {};
      return;
    }
    if (spec_.key_value_keys && next_is_key_separator()) {
      emit(TokenKind::Key, begin, pos_);
      last_keyword_ = {};
      return;
    }
    if (spec_.function_call && next_is_paren()) {
      emit(TokenKind::Function, begin, pos_);
      last_keyword_ = {};
      return;
    }
    last_keyword_ = {};   // 未命中任何规则：下一个标识符不再与旧关键字关联
    // 到这就结束了：**未收录的标识符保持 `Plain`，不猜**。
    //
    // 曾经加过两条按命名约定的启发式（首字母大写 → Type、小写开头 → Key），
    // 目的是让用户自定义的 `CommonOptions` / `app` 也有颜色。已按用户要求撤除：
    //
    //   · **不可靠**：`NULL`、`MAX_SIZE`、`HTTP_OK` 这类宏会被当成类型；
    //     而 `myType`、`m_value` 这类命名习惯反过来会被当成变量——观感不一致，
    //     且完全无法预测（取决于命名风格）；
    //   · **不是真信息**：Monaco 靠 semantic tokens（符号表）才知道 `CommonOptions`
    //     是 class，而本引擎是单行词法器，没有符号表——用命名约定去顶替符号表，
    //     得到的是"看起来有层次、实际上随机"的结果。
    //
    // 现在的原则：**只渲染能稳定判定的元素**（关键词表 / 类型表 / 内建表 /
    // 后接括号的函数名 / 字符串 / 数字 / 注释 / 预处理）。判不出来就不上色，
    // 宁可少一层颜色，不要一层不可信的色。
  }

  [[nodiscard]] auto next_is_paren() const -> bool {
    std::size_t index = pos_;
    while (index < code_.size() && (code_[index] == ' ' || code_[index] == '\t')) ++index;
    return index < code_.size() && code_[index] == '(';
  }

  /// 下一个非空白字符是否为键分隔符（`:` / `=`）——JSON/YAML/TOML/INI 的键判定。
  [[nodiscard]] auto next_is_key_separator() const -> bool {
    std::size_t index = pos_;
    while (index < code_.size() && (code_[index] == ' ' || code_[index] == '\t')) ++index;
    if (index >= code_.size()) return false;
    return code_[index] == ':' || code_[index] == '=';
  }

  [[nodiscard]] auto follows_definition_keyword(std::size_t begin) const -> bool {
    if (last_keyword_.empty() || last_keyword_end_ > begin) return false;
    for (std::size_t index = last_keyword_end_; index < begin; ++index) {
      if (code_[index] != ' ' && code_[index] != '\t') return false;
    }
    return in_table(spec_.definition_keywords, last_keyword_, spec_.case_insensitive);
  }

  void run_of(TokenKind kind, auto predicate) {
    const std::size_t begin = pos_;
    while (pos_ < code_.size() && predicate(code_[pos_])) ++pos_;
    emit(kind, begin, pos_);
  }

  // —— Markdown 风格（行级标记 + 行内强调）——

  [[nodiscard]] auto run_markdown() -> std::vector<Token> {
    while (pos_ < code_.size()) {
      const std::size_t line_begin = pos_;
      const std::size_t line_end = [this]() {
        const std::size_t stop = code_.find('\n', pos_);
        return stop == npos ? code_.size() : stop;
      }();
      const std::string_view line = code_.substr(line_begin, line_end - line_begin);
      const std::string_view trimmed = [line]() {
        std::size_t index = 0;
        while (index < line.size() && (line[index] == ' ' || line[index] == '\t')) ++index;
        return line.substr(index);
      }();
      const bool fence = trimmed.starts_with("```") || trimmed.starts_with("~~~");
      if (fence) {
        pos_ = line_end;
        emit(TokenKind::Keyword, line_begin, line_end);
      } else if (trimmed.starts_with("#")) {
        pos_ = line_end;
        emit(TokenKind::Keyword, line_begin, line_end);
      } else if (trimmed.starts_with(">")) {
        pos_ = line_end;
        emit(TokenKind::Comment, line_begin, line_end);
      } else if (trimmed.starts_with("- ") || trimmed.starts_with("* ") ||
                 trimmed.starts_with("+ ") || trimmed.starts_with("- [") ||
                 trimmed.starts_with("* [")) {
        pos_ = line_end;
        emit(TokenKind::Builtin, line_begin, line_end);
      } else if (trimmed.starts_with("---") || trimmed.starts_with("***")) {
        pos_ = line_end;
        emit(TokenKind::Punctuation, line_begin, line_end);
      } else {
        inline_markdown(line_end);
      }
      if (pos_ < code_.size() && code_[pos_] == '\n') ++pos_;
    }
    flush_plain(pos_);
    return std::move(out_);
  }

  void inline_markdown(std::size_t line_end) {
    while (pos_ < line_end) {
      const char raw = code_[pos_];
      if (raw == '`') {
        const std::size_t begin = pos_;
        const std::size_t stop = code_.find('`', pos_ + 1);
        pos_ = (stop == npos || stop > line_end) ? line_end : stop + 1;
        emit(TokenKind::String, begin, pos_);
        continue;
      }
      if (raw == '*' || raw == '_') {
        std::size_t count = 0;
        while (pos_ + count < line_end && code_[pos_ + count] == raw) ++count;
        const std::string_view marker = code_.substr(pos_, count);
        const std::size_t stop = code_.find(marker, pos_ + count);
        if (stop != npos && stop < line_end) {
          const std::size_t begin = pos_;
          pos_ = stop + count;
          emit(TokenKind::Type, begin, pos_);
          continue;
        }
      }
      if (raw == '[') {
        const std::size_t stop = code_.find("](", pos_);
        if (stop != npos && stop < line_end) {
          const std::size_t begin = pos_;
          const std::size_t close = code_.find(')', stop + 2);
          pos_ = close == npos || close > line_end ? line_end : close + 1;
          emit(TokenKind::Function, begin, pos_);
          continue;
        }
      }
      ++pos_;
    }
  }

  // —— Diff 风格（整行着色）——

  [[nodiscard]] auto run_diff() -> std::vector<Token> {
    while (pos_ < code_.size()) {
      const std::size_t line_begin = pos_;
      const std::size_t stop = code_.find('\n', pos_);
      const std::size_t line_end = stop == npos ? code_.size() : stop;
      const std::string_view line = code_.substr(line_begin, line_end - line_begin);
      TokenKind kind = TokenKind::Plain;
      if (line.starts_with("+++") || line.starts_with("---") || line.starts_with("@@") ||
          line.starts_with("diff ") || line.starts_with("index ")) {
        kind = TokenKind::Keyword;
      } else if (line.starts_with("+")) {
        kind = TokenKind::Inserted;
      } else if (line.starts_with("-")) {
        kind = TokenKind::Deleted;
      }
      if (kind != TokenKind::Plain) emit(kind, line_begin, line_end);
      pos_ = line_end;
      if (pos_ < code_.size() && code_[pos_] == '\n') ++pos_;
    }
    flush_plain(pos_);
    return std::move(out_);
  }

  std::string_view code_{};
  const LanguageSpec& spec_;
  std::size_t pos_{0};
  std::size_t plain_begin_{0};
  std::string_view last_keyword_{};
  std::size_t last_keyword_end_{0};
  std::vector<Token> out_{};
  /// 入口状态（增量着色：从某行开头接续）。空 = 全新扫描。
  HighlightState entry_{};
  /// 入口状态对应的结束定界符与 token 类（由 `highlight_lines` 解码）。
  std::string_view open_terminator_{};
  TokenKind open_kind_{TokenKind::Plain};
  /// 扫完后的状态（末行仍在跨行结构里时非空）。
  HighlightState exit_{};
};

/// 规范名比较（注册表用）。
[[nodiscard]] auto same_name(std::string_view a, std::string_view b) noexcept -> bool {
  return equal_fold(st::trim(a), st::trim(b));
}

/// 词表规范化：去空、去重、按字典序排序（供二分查找）；`fold` 时统一小写。
void normalize_table(std::vector<std::string>& table, bool fold) {
  std::erase_if(table, [](const std::string& item) { return item.empty(); });
  if (fold) {
    for (auto& item : table) item = st::ascii_lower(item);
  }
  std::ranges::sort(table);
  table.erase(std::unique(table.begin(), table.end()), table.end());
}

void normalize_spec(LanguageSpec& spec) {
  spec.name = st::ascii_lower(st::trim(spec.name));
  for (auto& alias : spec.aliases) alias = st::ascii_lower(st::trim(alias));
  std::erase_if(spec.aliases, [](const std::string& item) { return item.empty(); });
  std::ranges::sort(spec.aliases);
  spec.aliases.erase(std::unique(spec.aliases.begin(), spec.aliases.end()), spec.aliases.end());

  const bool fold = spec.case_insensitive;
  normalize_table(spec.keywords, fold);
  normalize_table(spec.types, fold);
  normalize_table(spec.builtins, fold);
  normalize_table(spec.definition_keywords, fold);
  std::ranges::sort(spec.string_prefixes);
}

[[nodiscard]] auto spec_matches(const LanguageSpec& spec, std::string_view query) -> bool {
  if (same_name(spec.name, query)) return true;
  return std::ranges::any_of(spec.aliases, [query](const std::string& alias) {
    return same_name(alias, query);
  });
}

}  // namespace

// ============================ 注册表 ============================

struct LanguageRegistry::Impl {
  mutable std::shared_mutex mutex{};
  std::vector<std::shared_ptr<const LanguageSpec>> specs{};
};

LanguageRegistry::LanguageRegistry() : impl_(std::make_shared<Impl>()) {}

auto LanguageRegistry::register_language(LanguageSpec spec, bool replace) -> bool {
  normalize_spec(spec);
  if (spec.name.empty()) return false;
  auto stored = std::make_shared<const LanguageSpec>(std::move(spec));
  const std::scoped_lock lock(impl_->mutex);
  const auto existing = std::ranges::find_if(impl_->specs, [&stored](const auto& item) {
    return spec_matches(*item, stored->name);
  });
  if (existing != impl_->specs.end()) {
    if (!replace) return false;
    *existing = std::move(stored);
    // 覆盖后可能与其他语言的别名冲突：清掉那些以同一名字命名的旧条目（保留最新注册者）
    return true;
  }
  impl_->specs.push_back(std::move(stored));
  return true;
}

auto LanguageRegistry::unregister(std::string_view name) -> bool {
  const std::scoped_lock lock(impl_->mutex);
  const auto removed = std::erase_if(impl_->specs, [name](const auto& item) {
    return spec_matches(*item, name);
  });
  return removed > 0;
}

auto LanguageRegistry::find(std::string_view name_or_alias) const
    -> std::shared_ptr<const LanguageSpec> {
  if (st::trim(name_or_alias).empty()) return {};
  const std::shared_lock lock(impl_->mutex);
  for (const auto& spec : impl_->specs) {
    if (spec_matches(*spec, name_or_alias)) return spec;
  }
  return {};
}

auto LanguageRegistry::names() const -> std::vector<std::string> {
  const std::shared_lock lock(impl_->mutex);
  std::vector<std::string> out;
  out.reserve(impl_->specs.size());
  for (const auto& spec : impl_->specs) out.push_back(spec->name);
  std::ranges::sort(out);
  return out;
}

auto LanguageRegistry::specs() const -> std::vector<std::shared_ptr<const LanguageSpec>> {
  const std::shared_lock lock(impl_->mutex);
  std::vector<std::shared_ptr<const LanguageSpec>> out = impl_->specs;
  std::ranges::sort(out, [](const auto& a, const auto& b) { return a->name < b->name; });
  return out;
}

auto LanguageRegistry::size() const -> std::size_t {
  const std::shared_lock lock(impl_->mutex);
  return impl_->specs.size();
}

void LanguageRegistry::clear() {
  const std::scoped_lock lock(impl_->mutex);
  impl_->specs.clear();
}

void LanguageRegistry::reset_to_builtin() {
  std::vector<std::shared_ptr<const LanguageSpec>> fresh;
  for (auto& spec : builtin_languages()) {
    normalize_spec(spec);
    fresh.push_back(std::make_shared<const LanguageSpec>(std::move(spec)));
  }
  const std::scoped_lock lock(impl_->mutex);
  impl_->specs = std::move(fresh);
}

/// 进程级语言注册表（内置 30+ 语言 + 应用自定义）。
///
/// **故意永不析构**（`new` 之后不 delete）：它是进程生存期的共享单例。若作为函数内
/// `static` 对象构造，它会在 `main` 退出后与其它翻译单元的静态对象（`text.cpp` /
/// `font.cpp` 的字形缓存等）一同析构——而**跨翻译单元的析构顺序是未定义的**。
/// 一旦某个静态对象在自己的析构里还调用 `highlight()` / `language_from_path()`
/// （例如某个带 markdown 渲染的 UI 组件的静态析构），就会用到已析构的注册表（UB），
/// 表现为“退出时偶发崩溃”，极难复现。
///
/// 进程级单例用堆分配、不析构是标准做法：泄漏的只是 OS 在进程退出时必回收的一份内存，
/// 换来的是“退出期不可能用到死对象”。
///
/// 注：成员里的 `std::shared_mutex` 也随之永不析构——这正是要的效果（不存在“锁已毁、
/// 线程还在用”的窗口）。
auto global_languages() -> LanguageRegistry& {
  static LanguageRegistry* const registry = [] {
    auto* instance = new LanguageRegistry();  // lint-allow: L1 进程级单例，故意不析构（理由见上）
    instance->reset_to_builtin();
    return instance;
  }();
  return *registry;
}

// ============================ 顶层 API ============================

auto highlight_with(std::string_view code, const LanguageSpec& spec) -> std::vector<Token> {
  if (code.empty()) return std::vector<Token>{Token{TokenKind::Plain, 0, 0}};
  Lexer lexer(code, spec);
  return lexer.run();
}

auto highlight_lines(std::string_view text, const std::vector<LineRange>& lines,
                     const LanguageSpec& spec, HighlightState entry_state) -> HighlightScan {
  HighlightScan scan;
  scan.lines.resize(lines.size());
  if (lines.empty()) {
    scan.exit_state = entry_state;
    return scan;
  }
  // 把要扫的那几行**拼成一段**交给扫描器：跨行结构（块注释/多行串）
  // 只在拼接后的连续文本里才正确，逐行扫会把它们切断。
  const std::size_t span_begin = lines.front().begin;
  const std::size_t span_end = lines.back().end;
  if (span_begin > span_end || span_end > text.size()) return scan;
  const std::string_view span = text.substr(span_begin, span_end - span_begin);

  // 入口状态 → 结束定界符。目前只识别块注释与定界多行串两种
  // （它们分别是 `block_comment` / `delimited_string` 产生的）；其余值视为无状态入口。
  std::string_view terminator{};
  TokenKind open_kind = TokenKind::Plain;
  if (entry_state.block_comment != 0) {
    terminator = spec.block_comment_end;
    open_kind = TokenKind::Comment;
  } else if (entry_state.string != 0) {
    terminator = "\"\"\"";   // 三引号是唯一会被 `delimited_string` 带出状态的常见形态
    open_kind = TokenKind::String;
  }

  Lexer lexer(span, spec, entry_state, terminator, open_kind);
  const std::vector<Token> tokens = lexer.run();
  scan.exit_state = lexer.exit_state();

  // ## 括号嵌套深度（给渲染侧的彩虹配色用）
  //
  // 为什么在这里算而不是在词法器里：内建词法器把连续的标点打成**一个**
  // `Punctuation` token（`is_punct_char` 的 `run_of`），单个括号的边界在里面
  // 已经丢了；而 Monarch 那边是按字符逐个出 token。两边口径不同，
  // 所以深度必须是**对 token 序列的独立一遍标注**，才能让两条路径一致。
  //
  // 规则：把整个 `span` 里落在 `Punctuation`/非文本类之外的括号字符找出来，
  // 开符号前自增、闭符号后自减（最外层 = 1）。只在 token 范围内数，
  // 字符串/注释里的同名字符自然被排除。
  std::unordered_map<std::size_t, std::uint8_t> bracket_levels;
  {
    std::uint32_t depth = entry_state.bracket_depth;
    // 块深度（`{` `[`）：与 bracket_depth 分开是因为用途不同——
    // 后者要覆盖 `(`（`f(g(h(x)))` 分层配色靠它），而**缩进参考线只该反映块**。
    std::uint32_t block_depth = entry_state.block_depth;

    for (const Token& token : tokens) {
      if (token.kind != TokenKind::Punctuation) continue;
      for (std::size_t at = token.begin; at < token.end && at < span.size(); ++at) {
        const char ch = span[at];
        // 只认 `()[]{}`：**不包含 `<>`**。
        //
        // C++ 模板实参与“尖括号”在词法上无法区分，把它算进去会让
        // `#include <map>` 变成第 1 层、`std::map<a, b>` 也上色——
        // 而模板参数并不是“嵌套”，VSCode 的默认括号配色同样不处理 `<>`。
        if (ch == '(' || ch == '[' || ch == '{') {
          ++depth;
          if (ch == '{' || ch == '[') ++block_depth;
          bracket_levels.emplace(at, static_cast<std::uint8_t>(depth > 255 ? 255 : depth));
        } else if (ch == ')' || ch == ']' || ch == '}') {
          bracket_levels.emplace(at, static_cast<std::uint8_t>(depth > 255 ? 255 : depth));
          if (depth > 0) --depth;
          if ((ch == '}' || ch == ']') && block_depth > 0) --block_depth;
        }
      }
    }
    scan.exit_state.bracket_depth = static_cast<std::uint16_t>(depth > 0xFFFFU ? 0xFFFFU : depth);
    scan.exit_state.block_depth =
        static_cast<std::uint16_t>(block_depth > 0xFFFFU ? 0xFFFFU : block_depth);
  }

  // 按行切分（偏移回到**行内相对**口径）。
  std::size_t token_index = 0;
  for (std::size_t index = 0; index < lines.size(); ++index) {
    const std::size_t begin = lines[index].begin - span_begin;
    const std::size_t end = lines[index].end - span_begin;
    while (token_index < tokens.size() && tokens[token_index].end <= begin) ++token_index;
    std::size_t probe = token_index;
    while (probe < tokens.size() && tokens[probe].begin < end) {
      const Token& token = tokens[probe];
      const std::size_t slice_begin = std::max(token.begin, begin);
      const std::size_t slice_end = std::min(token.end, end);
      if (slice_end > slice_begin) {
        // 取本段内第一个括号的深度作为整段的层级。
        //
        // `Punctuation` token 可能把 `(){` 这种一串括合成一段，此时取首字符
        // 的层级——因为渲染侧接下来会按色块合并，同色不会因为这一选择而错乱；
        // 真正需要逐字符分级的情况（Monarch 路径）那边本来就是一个括号一个 token。
        std::uint8_t level = 0;
        for (std::size_t probe_at = slice_begin; probe_at < slice_end; ++probe_at) {
          if (const auto found = bracket_levels.find(probe_at); found != bracket_levels.end()) {
            level = found->second;
            break;
          }
        }
        scan.lines[index].push_back(
            Token{token.kind, slice_begin - begin, slice_end - begin, level});
      }
      ++probe;
    }
  }
  return scan;
}

auto highlight(std::string_view code, std::string_view language) -> std::vector<Token> {
  const auto spec = global_languages().find(language);
  if (!spec) return std::vector<Token>{Token{TokenKind::Plain, 0, code.size()}};
  return highlight_with(code, *spec);
}

auto language_from_path(std::string_view path) -> std::optional<std::string> {
  const std::string_view trimmed = st::trim(path);
  if (trimmed.empty()) return std::nullopt;
  const std::size_t slash = trimmed.find_last_of("/\\");
  const std::string_view base = slash == npos ? trimmed : trimmed.substr(slash + 1);
  // 无扩展名的常见文件名（优先按全名匹配）
  static constexpr std::array kByBaseName{
      std::pair{"makefile", "makefile"},      std::pair{"gnumakefile", "makefile"},
      std::pair{"dockerfile", "dockerfile"},  std::pair{"containerfile", "dockerfile"},
      std::pair{"cmakelists.txt", "cmake"},   std::pair{"cargo.toml", "toml"},
      std::pair{".gitignore", "ini"},         std::pair{".env", "ini"},
      std::pair{"changelog.md", "markdown"},
  };
  const std::string lowered_base = st::ascii_lower(base);
  for (const auto& [key, language] : kByBaseName) {
    if (lowered_base == key) {
      auto spec = global_languages().find(language);
      if (spec) return spec->name;
    }
  }
  const std::size_t dot = base.find_last_of('.');
  if (dot == npos || dot + 1 >= base.size()) return std::nullopt;
  const std::string extension = st::ascii_lower(base.substr(dot + 1));
  if (const auto spec = global_languages().find(extension); spec) return spec->name;
  return std::nullopt;
}

auto supported_languages() -> std::vector<std::string> {
  std::vector<std::string> names;
  for (const auto& spec : global_languages().specs()) {
    names.push_back(spec->name);
    for (const auto& alias : spec->aliases) names.push_back(alias);
  }
  std::ranges::sort(names);
  names.erase(std::unique(names.begin(), names.end()), names.end());
  return names;
}

// ============================ 便捷构造 ============================

auto make_language(std::string name) -> LanguageSpec {
  LanguageSpec spec;
  spec.name = std::move(name);
  return spec;
}

namespace {

auto append_words(std::vector<std::string>& target, std::initializer_list<std::string_view> words)
    -> void {
  for (const std::string_view word : words) target.emplace_back(word);
}

}  // namespace

auto with_keywords(LanguageSpec& spec, std::initializer_list<std::string_view> words) -> LanguageSpec& {
  append_words(spec.keywords, words);
  return spec;
}

auto with_types(LanguageSpec& spec, std::initializer_list<std::string_view> words) -> LanguageSpec& {
  append_words(spec.types, words);
  return spec;
}

auto with_builtins(LanguageSpec& spec, std::initializer_list<std::string_view> words) -> LanguageSpec& {
  append_words(spec.builtins, words);
  return spec;
}

auto with_self_keywords(LanguageSpec& spec, std::initializer_list<std::string_view> words)
    -> LanguageSpec& {
  append_words(spec.self_keywords, words);
  return spec;
}

auto with_definition_keywords(LanguageSpec& spec, std::initializer_list<std::string_view> words)
    -> LanguageSpec& {
  append_words(spec.definition_keywords, words);
  return spec;
}

auto with_aliases(LanguageSpec& spec, std::initializer_list<std::string_view> names) -> LanguageSpec& {
  for (const std::string_view name : names) spec.aliases.emplace_back(name);
  return spec;
}

auto with_c_comments(LanguageSpec& spec) -> LanguageSpec& {
  spec.line_comment = "//";
  spec.block_comment_begin = "/*";
  spec.block_comment_end = "*/";
  return spec;
}

auto with_line_comment(LanguageSpec& spec, std::string_view marker) -> LanguageSpec& {
  spec.line_comment = std::string(marker);
  return spec;
}

auto with_block_comment(LanguageSpec& spec, std::string_view begin, std::string_view end)
    -> LanguageSpec& {
  spec.block_comment_begin = std::string(begin);
  spec.block_comment_end = std::string(end);
  return spec;
}

auto with_tags(LanguageSpec& spec, std::string_view begin, std::string_view end) -> LanguageSpec& {
  spec.tag_begin = std::string(begin);
  spec.tag_end = std::string(end);
  return spec;
}

}  // namespace st::text
