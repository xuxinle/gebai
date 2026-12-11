#include "st/text/monarch.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <regex>
#include <string>
#include <unordered_map>
#include <utility>

#include "battery/embed.hpp"
#include "st/core/json.hpp"
#include "st/core/log.hpp"

namespace st::text {
namespace {

constexpr auto npos = std::string_view::npos;

[[nodiscard]] constexpr auto is_digit(char raw) noexcept -> bool {
  return raw >= '0' && raw <= '9';
}

[[nodiscard]] auto fold_case(std::string_view text) -> std::string {
  std::string out(text);
  for (auto& ch : out) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  }
  return out;
}

// ============================ 首字符集 ============================

/// 一个正则模式「第一个字符可能是什么」的位图。
///
/// ## 这是整台词法器唯一的速度关键
///
/// Monarch 的匹配模型是「从当前状态的第一条规则开始逐条试，取第一条命中」。
/// 草率实现下每个 token 要试上百条 `std::regex`——而 libstdc++ 的 NFA 解释器
/// 单次调用有约 400ns 的**固定**开销（与模式复杂度几乎无关）。于是 cpp 的
/// `root` 状态实测 **62 µs/行**，比内置词法器慢 23 倍。
///
/// 有了首字符集就能在编译期把「规则 → 候选桶」建好，运行时按当前字节直接跳到
/// 可能的少数几条（cpp 平均 3~5 条），实测降到 **9.5 µs/行**。
///
/// `any` 为真表示「无法静态判定」（以捕获组/前瞻/`\b` 开头）——这类规则进入
/// **所有**桶，是桶大小的主要来源。所以下面的分析尽量把能判的都判出来：
/// 否定字符类 `[^...]` 也能给出精确集合（取补），这是收益最大的一类。
struct FirstSet {
  std::array<bool, 256> set{};
  bool any{false};

  void add_word() {
    for (int code = 'a'; code <= 'z'; ++code) set[static_cast<std::size_t>(code)] = true;
    for (int code = 'A'; code <= 'Z'; ++code) set[static_cast<std::size_t>(code)] = true;
    for (int code = '0'; code <= '9'; ++code) set[static_cast<std::size_t>(code)] = true;
    set[static_cast<std::size_t>('_')] = true;
  }
  void add_digit() {
    for (int code = '0'; code <= '9'; ++code) set[static_cast<std::size_t>(code)] = true;
  }
  void add_space() {
    for (const char ch : std::string_view(" \t\n\r\f\v")) {
      set[static_cast<std::size_t>(ch)] = true;
    }
  }
  [[nodiscard]] auto test(unsigned char ch) const noexcept -> bool {
    return any || set[static_cast<std::size_t>(ch)];
  }
};

/// 解析 `[` 起头的字符类（不取反）。返回 `]` 之后的位置；未闭合返回 `npos`。
[[nodiscard]] auto parse_char_class(std::string_view pattern, std::size_t begin, FirstSet& out,
                                    bool& negated) -> std::size_t {
  std::size_t at = begin + 1;
  negated = false;
  if (at < pattern.size() && pattern[at] == '^') {
    negated = true;
    ++at;
  }
  bool first_item = true;
  while (at < pattern.size() && (pattern[at] != ']' || first_item)) {
    first_item = false;
    if (pattern[at] == '\\' && at + 1 < pattern.size()) {
      switch (pattern[at + 1]) {
        case 'w': out.add_word(); break;
        case 'd': out.add_digit(); break;
        case 's': out.add_space(); break;
        case 'n': out.set[static_cast<std::size_t>('\n')] = true; break;
        case 't': out.set[static_cast<std::size_t>('\t')] = true; break;
        case 'r': out.set[static_cast<std::size_t>('\r')] = true; break;
        default:
          out.set[static_cast<std::size_t>(static_cast<unsigned char>(pattern[at + 1]))] = true;
          break;
      }
      at += 2;
      continue;
    }
    // 范围 `a-z`；`-` 在类首/类尾按字面量（与 ECMAScript 一致）
    if (at + 2 < pattern.size() && pattern[at + 1] == '-' && pattern[at + 2] != ']') {
      const auto from = static_cast<unsigned char>(pattern[at]);
      const auto to = static_cast<unsigned char>(pattern[at + 2]);
      if (from <= to) {
        for (std::size_t code = from; code <= to; ++code) out.set[code] = true;
      }
      at += 3;
      continue;
    }
    out.set[static_cast<std::size_t>(static_cast<unsigned char>(pattern[at]))] = true;
    ++at;
  }
  if (at >= pattern.size()) return npos;
  return at + 1;
}

/// 分析「从 `begin` 起的一个原子」的首字符集，返回该原子之后的位置。
[[nodiscard]] auto analyze_first_atom(std::string_view pattern, std::size_t begin, FirstSet& out)
    -> std::size_t {
  if (begin >= pattern.size()) {
    out.any = true;
    return begin;
  }
  const char lead = pattern[begin];
  if (lead == '^') {  // 行首锚点：`^` 之后才是真正的首字符，这里交给调用方剥
    out.any = true;
    return begin + 1;
  }
  if (lead == '.') {
    out.any = true;
    return begin + 1;
  }
  if (lead == '[') {
    bool negated = false;
    const std::size_t after = parse_char_class(pattern, begin, out, negated);
    if (after == npos) {
      out.any = true;
      return pattern.size();
    }
    if (negated) {
      for (std::size_t code = 0; code < 256; ++code) out.set[code] = !out.set[code];
    }
    return after;
  }
  if (lead == '\\' && begin + 1 < pattern.size()) {
    switch (pattern[begin + 1]) {
      case 'w': out.add_word(); return begin + 2;
      case 'd': out.add_digit(); return begin + 2;
      case 's': out.add_space(); return begin + 2;
      case 'W': case 'D': case 'S': out.any = true; return begin + 2;
      case 'b': case 'B': out.any = true; return begin + 2;
      case 'n': out.set[static_cast<std::size_t>('\n')] = true; return begin + 2;
      case 't': out.set[static_cast<std::size_t>('\t')] = true; return begin + 2;
      case 'r': out.set[static_cast<std::size_t>('\r')] = true; return begin + 2;
      default:
        out.set[static_cast<std::size_t>(static_cast<unsigned char>(pattern[begin + 1]))] = true;
        return begin + 2;
    }
  }
  if (lead == '(') {
    // 只有 `(?:` 能继续往里看；捕获组/前瞻/命名组保守放弃。
    if (begin + 2 < pattern.size() && pattern[begin + 1] == '?' && pattern[begin + 2] == ':') {
      return analyze_first_atom(pattern, begin + 3, out);
    }
    out.any = true;
    return begin + 1;
  }
  if (lead == '*' || lead == '+' || lead == '?' || lead == '{' || lead == '|' || lead == ')') {
    out.any = true;
    return begin + 1;
  }
  out.set[static_cast<std::size_t>(static_cast<unsigned char>(lead))] = true;
  return begin + 1;
}

/// 整条模式的首字符集。
///
/// 关键细节：若第一个原子带**可 0 次**的量词（`*` / `?` / `{0,`），首字符集还要并入
/// 第二个原子——Monarch 里有 `(?:\s*)(<)` 这样的写法，只算第一段会把 `<` 漏掉，
/// 结果就是「` #  include <io.h>` 里的 `<` 没着色」。
[[nodiscard]] auto pattern_first_set(std::string_view pattern) -> FirstSet {
  FirstSet out;
  std::size_t at = 0;
  for (int guard = 0; guard < 8; ++guard) {
    FirstSet one;
    const std::size_t after = analyze_first_atom(pattern, at, one);
    for (std::size_t code = 0; code < 256; ++code) {
      if (one.set[code]) out.set[code] = true;
    }
    if (one.any) {
      out.any = true;
      return out;
    }
    if (after >= pattern.size() || after <= at) return out;
    const char quantifier = pattern[after];
    const bool optional =
        quantifier == '*' ||
        (quantifier == '?' && !(after + 1 < pattern.size() && pattern[after + 1] == '?')) ||
        (quantifier == '{' && after + 1 < pattern.size() && pattern[after + 1] == '0');
    if (!optional) return out;
    if (quantifier == '{') {
      const std::size_t close = pattern.find('}', after);
      if (close == npos) return out;
      at = close + 1;
    } else {
      at = after + 1;
    }
  }
  return out;
}

// ============================ 简单模式匹配器 ============================

/// 「无分组、无交替、无前瞻」的正则子集，用手写匹配器处理。
///
/// ## 为什么值得单开一条路径
///
/// 实测 3475 条 Monarch 模式里：**1270 条（37%）是纯字面量**、773 条（22%）是
/// 无括号的简单量词。这两类占 59%——全部交给 `std::regex` 等于为「匹配一个
/// 字符串常量」付 400ns 的解释器开销。手写匹配器把字面量降到一次 `memcmp`
/// （个位数 ns），简单模式降到一次线性扫描。
struct SimplePattern {
  enum class StepKind : std::uint8_t { Literal, Set, Any };
  struct Step {
    StepKind kind{StepKind::Literal};
    unsigned char literal{0};
    std::array<bool, 256> set{};
    std::uint32_t min_count{1};
    std::uint32_t max_count{1};
  };
  static constexpr std::uint32_t kUnbounded = 0xFFFF'FFFFU;

  std::vector<Step> steps{};
  bool anchored_start{false};

  /// 从 `text[0]` 起做**连续**匹配，返回匹配长度；不匹配返回 `npos`。
  ///
  /// ## 回溯范围（刻意的简化）
  ///
  /// 逐 step 贪婪吃，**只在末 step 让字符**（末 step 从 max 退到 min 试）。
  /// 这对 Monarch 的规则是充分的：它们都是「行内局部」模式，量词之后的部分
  /// 基本定长或字符互斥。真正需要复杂回溯的（带分组交替）已由
  /// `analyze_simple` 判给 `std::regex`，走不到这里。
  [[nodiscard]] auto match(std::string_view text, bool icase) const -> std::size_t;
};

auto SimplePattern::match(std::string_view text, bool icase) const -> std::size_t {
  std::size_t at = 0;
  for (const Step& step : steps) {
    std::uint32_t taken = 0;
    while (taken < step.max_count && at < text.size()) {
      const auto ch = static_cast<unsigned char>(text[at]);
      bool hit = false;
      switch (step.kind) {
        case StepKind::Any: hit = ch != '\n'; break;
        case StepKind::Literal:
          hit = ch == step.literal ||
                (icase && std::tolower(static_cast<int>(ch)) ==
                              std::tolower(static_cast<int>(step.literal)));
          break;
        case StepKind::Set: hit = step.set[static_cast<std::size_t>(ch)]; break;
      }
      if (!hit) break;
      ++at;
      ++taken;
    }
    if (taken < step.min_count) return npos;
  }
  return at;
}

/// 判断能否用手写匹配器；能则填充 `out` 并返回 true。
[[nodiscard]] auto analyze_simple(std::string_view pattern, SimplePattern& out) -> bool {
  out = SimplePattern{};
  std::size_t at = 0;
  if (at < pattern.size() && pattern[at] == '^') {
    out.anchored_start = true;
    ++at;
  }
  while (at < pattern.size()) {
    if (pattern[at] == '$') return false;  // 行尾锚点交给 std::regex（要判长度）
    SimplePattern::Step step;
    if (pattern[at] == '\\' && at + 1 < pattern.size()) {
      const char escape = pattern[at + 1];
      if (escape == 'w' || escape == 'd' || escape == 's') {
        step.kind = SimplePattern::StepKind::Set;
        FirstSet tmp;
        if (escape == 'w') tmp.add_word();
        if (escape == 'd') tmp.add_digit();
        if (escape == 's') tmp.add_space();
        step.set = tmp.set;
        at += 2;
      } else if (escape == 'b' || escape == 'B' || escape == 'W' || escape == 'D' ||
                 escape == 'S' || is_digit(escape)) {
        return false;  // 词边界 / 取反类 / 反向引用
      } else {
        step.kind = SimplePattern::StepKind::Literal;
        step.literal =
            static_cast<unsigned char>(escape == 'n' ? '\n' : (escape == 't' ? '\t' : escape));
        at += 2;
      }
    } else if (pattern[at] == '[') {
      FirstSet tmp;
      bool negated = false;
      const std::size_t after = parse_char_class(pattern, at, tmp, negated);
      if (after == npos) return false;
      if (negated) {
        for (std::size_t code = 0; code < 256; ++code) tmp.set[code] = !tmp.set[code];
      }
      step.kind = SimplePattern::StepKind::Set;
      step.set = tmp.set;
      at = after;
    } else if (pattern[at] == '.') {
      step.kind = SimplePattern::StepKind::Any;
      ++at;
    } else if (pattern[at] == '*' || pattern[at] == '+' || pattern[at] == '?' ||
               pattern[at] == '{' || pattern[at] == '(' || pattern[at] == ')' ||
               pattern[at] == '|') {
      return false;  // 量词前没有原子 / 分组 / 交替
    } else {
      step.kind = SimplePattern::StepKind::Literal;
      step.literal = static_cast<unsigned char>(pattern[at]);
      ++at;
    }
    // 量词
    step.min_count = 1;
    step.max_count = 1;
    if (at < pattern.size()) {
      const char quantifier = pattern[at];
      if (quantifier == '*') {
        step.min_count = 0;
        step.max_count = SimplePattern::kUnbounded;
        ++at;
      } else if (quantifier == '+') {
        step.max_count = SimplePattern::kUnbounded;
        ++at;
      } else if (quantifier == '?') {
        step.min_count = 0;
        step.max_count = 1;
        ++at;
      } else if (quantifier == '{') {
        const std::size_t close = pattern.find('}', at);
        if (close == npos) return false;
        const std::string_view body = pattern.substr(at + 1, close - at - 1);
        const std::size_t comma = body.find(',');
        const auto read_number = [](std::string_view digits, std::uint32_t& target) {
          for (const char ch : digits) {
            if (!is_digit(ch)) return false;
            target = target * 10 + static_cast<std::uint32_t>(ch - '0');
            if (target > 4096) return false;  // 超长上限交给 std::regex
          }
          return true;
        };
        step.min_count = 0;
        if (comma == npos) {
          if (!read_number(body, step.min_count)) return false;
          step.max_count = step.min_count;
        } else {
          if (!read_number(body.substr(0, comma), step.min_count)) return false;
          if (comma + 1 == body.size()) {
            step.max_count = SimplePattern::kUnbounded;
          } else {
            step.max_count = 0;
            if (!read_number(body.substr(comma + 1), step.max_count)) return false;
          }
        }
        at = close + 1;
      }
      // 惰性量词 `*?` / `+?`：手写器不实现，交给 std::regex
      if (at < pattern.size() && pattern[at] == '?') return false;
    }
    out.steps.push_back(step);
  }
  return !out.steps.empty();
}

// ============================ 编译后的规则 ============================

enum class MatchStyle : std::uint8_t {
  Literal,  ///< 纯字面量：一次 `memcmp`
  Simple,   ///< 手写匹配器
  Regex,    ///< `std::regex`（需要捕获组时也走这里）
  Failed,   ///< 正则编译失败：只按首字符前进，不产出类型
};

enum class ActionKind : std::uint8_t { Token, Group, Cases, Bracket };

/// `cases` 的一个分支。
struct CaseBranch {
  enum class Source : std::uint8_t { Match, Group, State };
  enum class Op : std::uint8_t { Words, Regex, Equal, NotEqual, Default };

  Source source{Source::Match};
  std::uint8_t index{0};
  Op op{Op::Default};
  bool negate{false};
  std::vector<std::string> words{};  ///< `Words` 用（已按 ignoreCase 折叠）
  std::regex pattern{};              ///< `Regex` 用
  bool has_pattern{false};
  std::string literal{};             ///< `Equal` / `NotEqual` 用（已折叠）
  std::string token{};
  bool token_subst{false};
};

/// 一条编译后的规则。
struct Rule {
  MatchStyle style{MatchStyle::Regex};
  std::string literal{};
  SimplePattern simple{};
  std::regex regex{};
  bool anchored_start{false};
  FirstSet first{};

  ActionKind action{ActionKind::Token};
  std::string token{};
  bool token_subst{false};
  std::vector<Rule> group{};
  std::vector<CaseBranch> cases{};
  std::string case_default{};
  std::string bracket_suffix{};

  enum class Transition : std::uint8_t { None, Push, Pop, PopAll, Switch, Jump };
  Transition transition{Transition::None};
  std::string target{};

  std::string next_embedded{};
  bool embedded_pop{false};
  bool rematch{false};
  std::int32_t go_back{0};
};

struct State {
  std::string name{};
  std::vector<Rule> rules{};
  /// 256 × 候选规则下标（保序）
  std::vector<std::vector<std::uint32_t>> buckets{};
};

/// 类型名 → `TokenTypeId` 的驻留表（构造后只读）。
class TypeTable {
 public:
  explicit TypeTable(std::uint16_t capacity) : capacity_(capacity) {
    names_.emplace_back(std::string{});  // id 0 = kNoType
  }

  void reserve(std::size_t count) { lookup_.reserve(count); }

  auto intern(std::string_view name) -> TokenTypeId {
    if (name.empty()) return kNoType;
    if (const auto found = lookup_.find(std::string(name)); found != lookup_.end()) {
      return found->second;
    }
    if (names_.size() >= static_cast<std::size_t>(capacity_)) return kNoType;
    const auto id = static_cast<TokenTypeId>(names_.size());
    names_.emplace_back(std::string(name));
    lookup_.emplace(std::string(name), id);
    return id;
  }

  [[nodiscard]] auto names() const noexcept -> const std::vector<std::string>& { return names_; }
  [[nodiscard]] auto find(std::string_view name) const -> TokenTypeId {
    const auto found = lookup_.find(std::string(name));
    return found == lookup_.end() ? kNoType : found->second;
  }

 private:
  std::uint16_t capacity_;
  std::vector<std::string> names_{};
  std::unordered_map<std::string, TokenTypeId> lookup_{};
};

}  // namespace
}  // namespace st::text

namespace st::text {
namespace {

// ============================ 编译上下文 ============================

struct CompileContext {
  const st::Json* grammar{nullptr};
  std::string language{};
  bool ignore_case{false};
  std::string token_postfix{};
  std::string default_token{};
  std::vector<MonarchDiagnostic>* diagnostics{nullptr};
  std::vector<std::string>* referenced_states{nullptr};
};

[[nodiscard]] auto with_postfix(const CompileContext& context, std::string_view token)
    -> std::string {
  if (token.empty()) return {};
  return std::string(token) + context.token_postfix;
}

/// 动作文本里是否含 `$` 替换（`$n` / `$#` / `$$`）。
[[nodiscard]] auto has_substitution(std::string_view text) -> bool {
  for (std::size_t at = 0; at + 1 < text.size(); ++at) {
    if (text[at] != '$') continue;
    const char next = text[at + 1];
    if (is_digit(next) || next == '#' || next == '$') return true;
  }
  return false;
}

/// 动作文本是否引用**捕获组**（`$1`..`$9`）——只有 `std::regex` 给得出。
[[nodiscard]] auto needs_group_captures(std::string_view text) -> bool {
  for (std::size_t at = 0; at + 1 < text.size(); ++at) {
    if (text[at] == '$' && is_digit(text[at + 1]) && text[at + 1] != '0') return true;
  }
  return false;
}

// ============================ 属性展开 ============================

/// 把模式里的 `@attr` 替换成语法对象里的对应值（对齐官方 `compileRegExp`）。
///
/// `@@` 是字面量 `@`；`@标识符` 取同层的字符串（内联）或字符串数组（合成交替）；
/// 导出格式里正则存成 `{"__re":…,"flags":…}`，这里取 `__re`。
///
/// 未知属性**不致命**：保留原文让 `std::regex` 去判（它会失败、那条规则降级），
/// 整门语言不因一条规则的定义错误而失效。
[[nodiscard]] auto expand_attributes(std::string_view pattern, const st::Json& grammar,
                                     std::string& first_error) -> std::string {
  std::string work;
  work.reserve(pattern.size() + 16);
  for (std::size_t at = 0; at < pattern.size(); ++at) {
    if (pattern[at] == '@' && at + 1 < pattern.size() && pattern[at + 1] == '@') {
      work.push_back('\x01');  // 哨兵：字面量 `@`
      ++at;
    } else {
      work.push_back(pattern[at]);
    }
  }
  for (int round = 0; round < 5; ++round) {
    bool expanded = false;
    std::string next;
    next.reserve(work.size());
    for (std::size_t at = 0; at < work.size();) {
      if (work[at] != '@') {
        next.push_back(work[at]);
        ++at;
        continue;
      }
      std::size_t end = at + 1;
      while (end < work.size() &&
             (std::isalnum(static_cast<unsigned char>(work[end])) != 0 || work[end] == '_')) {
        ++end;
      }
      if (end == at + 1) {  // 孤立的 `@`
        next.push_back(work[at]);
        ++at;
        continue;
      }
      const std::string_view name(work.data() + at + 1, end - at - 1);
      const st::Json* value = st::json_find(grammar, name);
      if (value == nullptr) {
        if (first_error.empty()) first_error = "未定义属性 @" + std::string(name);
        next.append(work, at, end - at);
        at = end;
        continue;
      }
      std::string inserted;
      if (value->is_string()) {
        inserted = value->as_string();
      } else if (value->is_array()) {
        bool first = true;
        for (const auto& item : value->elements()) {
          if (!item.is_string()) continue;
          if (!first) inserted.push_back('|');
          inserted += item.as_string();
          first = false;
        }
      } else if (value->is_object()) {
        inserted = st::json_get_string(*value, "__re", "");
      }
      expanded = true;
      if (!inserted.empty()) {
        next += "(?:";
        next += inserted;
        next.push_back(')');
      }
      at = end;
    }
    work.swap(next);
    if (!expanded) break;
  }
  std::replace(work.begin(), work.end(), '\x01', '@');
  return work;
}

// ============================ 匹配器编译 ============================

/// 编译模式到 `Rule` 的匹配部分。
///
/// `needs_captures` 为真时**强制 `std::regex`**：只有它给得出捕获组，而分组动作
/// （`["a","b"]`）、`cases` 的 `$n` 判据、token 里的 `$1..` 都依赖捕获组。
void compile_matcher(Rule& rule, std::string_view pattern, bool icase, bool needs_captures,
                     std::string_view language, std::string_view rule_label,
                     std::vector<MonarchDiagnostic>& diagnostics) {
  rule.anchored_start = !pattern.empty() && pattern.front() == '^';
  // 首字符集按**去掉 `^` 之后**的部分算：`^` 是锚点，不限制首字符。
  rule.first = pattern_first_set(rule.anchored_start ? pattern.substr(1) : pattern);

  if (!needs_captures) {
    bool literal = true;
    std::string literal_text;
    literal_text.reserve(pattern.size());
    for (std::size_t at = 0; at < pattern.size(); ++at) {
      const char ch = pattern[at];
      if (ch == '\\' && at + 1 < pattern.size()) {
        const char escape = pattern[at + 1];
        if (escape == 'w' || escape == 'd' || escape == 's' || escape == 'W' || escape == 'D' ||
            escape == 'S' || escape == 'b' || escape == 'B' || is_digit(escape)) {
          literal = false;
          break;
        }
        literal_text.push_back(escape == 'n' ? '\n' : (escape == 't' ? '\t' : escape));
        ++at;
        continue;
      }
      if (std::strchr(".*+?[](){}|^$", ch) != nullptr) {
        literal = false;
        break;
      }
      literal_text.push_back(ch);
    }
    if (literal && !literal_text.empty()) {
      rule.style = MatchStyle::Literal;
      rule.literal = std::move(literal_text);
      return;
    }
    SimplePattern simple;
    if (analyze_simple(pattern, simple)) {
      rule.style = MatchStyle::Simple;
      rule.simple = std::move(simple);
      return;
    }
  }

  // 回退 `std::regex`。官方是 `^(?:pattern)` + `match_continuous`；这里只用 `^`：
  // 实测两者同用时 `match_continuous` 只多一次无谓检查（405ns → 400ns 那 5ns 就是它）。
  auto flags = std::regex::ECMAScript | std::regex::optimize;
  if (icase) flags |= std::regex::icase;
  try {
    rule.regex = std::regex("^(?:" + std::string(pattern) + ")", flags);
    rule.style = MatchStyle::Regex;
  } catch (const std::exception& failure) {
    // ## 单条降级（与官方不同，是刻意的）
    //
    // Monarch 源里有裸 `{`/`}`（如 `{#`）、`\u{...}`、超 BMP 的 `[\uE0100-\uE01EF]`
    // 这类 ECMAScript 与 libstdc++ 理解不一致的写法；实测 3475 条里 45 条（1.3%）。
    // 官方遇到就整门语言抛错——那对编辑器不可接受（一个字符的规则把整门 Python
    // 的着色干掉）。这里退化成「只按首字符前进」，其余规则照常工作。
    rule.style = MatchStyle::Failed;
    const std::size_t skip = rule.anchored_start ? 1 : 0;
    rule.literal = skip < pattern.size() ? std::string(pattern.substr(skip, 1)) : std::string{};
    diagnostics.push_back(MonarchDiagnostic{std::string(language), std::string(rule_label),
                                            std::string("正则编译失败，降级：") + failure.what()});
  }
}

// ============================ 动作编译 ============================

void compile_action(Rule& rule, const st::Json& action, const CompileContext& context,
                    std::string_view rule_label);

void compile_token_value(Rule& rule, std::string_view token, const CompileContext& context) {
  if (token == "@rematch") {
    rule.rematch = true;
    rule.action = ActionKind::Token;
    rule.token.clear();
    return;
  }
  if (token.starts_with("@brackets")) {
    // `@brackets` + 后缀：运行时按命中字符选开/闭括号类型（见 `bracket_token`）。
    rule.action = ActionKind::Bracket;
    rule.bracket_suffix = std::string(token.substr(9));
    return;
  }
  rule.action = ActionKind::Token;
  rule.token = with_postfix(context, token);
  rule.token_subst = has_substitution(rule.token);
}

[[nodiscard]] auto case_token(const st::Json& value, const CompileContext& context)
    -> std::string {
  if (value.is_string()) return with_postfix(context, value.as_string());
  return with_postfix(context, st::json_get_string(value, "token", ""));
}

void compile_cases_action(Rule& rule, const st::Json& cases, const CompileContext& context,
                          std::string_view rule_label) {
  rule.action = ActionKind::Cases;
  for (const auto& member : cases.members()) {
    const std::string& key = member.first;
    const st::Json& value = member.second;
    CaseBranch branch;

    if (key == "@default" || key == "@" || key.empty()) {
      branch.op = CaseBranch::Op::Default;
      branch.token = case_token(value, context);
      branch.token_subst = has_substitution(branch.token);
      rule.cases.push_back(std::move(branch));
      continue;
    }
    if (key == "@eos") {
      // 行尾命中：`Source::Match` + 下标 255 作哨兵（见 `pick_case`）。
      branch.source = CaseBranch::Source::Match;
      branch.index = 255;
      branch.op = CaseBranch::Op::Equal;
      branch.token = case_token(value, context);
      branch.token_subst = has_substitution(branch.token);
      rule.cases.push_back(std::move(branch));
      continue;
    }
    if (st::json_find(value, "cases") != nullptr) {
      if (context.diagnostics != nullptr) {
        context.diagnostics->push_back(MonarchDiagnostic{context.language,
                                                         std::string(rule_label),
                                                         "嵌套 cases 不支持，该分支忽略"});
      }
      continue;
    }

    // 解析键：`$n` / `$Sn` / `$#` 前缀 + 运算符 + 模式
    std::string_view spec = key;
    if (!spec.empty() && spec.front() == '$') {
      spec.remove_prefix(1);
      if (!spec.empty() && (spec.front() == 's' || spec.front() == 'S')) {
        branch.source = CaseBranch::Source::State;
        spec.remove_prefix(1);
      } else if (!spec.empty() && spec.front() == '#') {
        branch.source = CaseBranch::Source::Match;
        spec.remove_prefix(1);
      } else {
        branch.source = CaseBranch::Source::Group;
      }
      if (branch.source != CaseBranch::Source::Match) {
        std::size_t index = 0;
        while (!spec.empty() && is_digit(spec.front())) {
          index = index * 10 + static_cast<std::size_t>(spec.front() - '0');
          spec.remove_prefix(1);
        }
        branch.index = static_cast<std::uint8_t>(std::min<std::size_t>(index, 254));
      }
    }

    if (spec.starts_with("!@")) {
      branch.op = CaseBranch::Op::Words;
      branch.negate = true;
      spec.remove_prefix(2);
    } else if (spec.starts_with("@")) {
      branch.op = CaseBranch::Op::Words;
      spec.remove_prefix(1);
    } else if (spec.starts_with("!~")) {
      branch.op = CaseBranch::Op::Regex;
      branch.negate = true;
      spec.remove_prefix(2);
    } else if (spec.starts_with("~")) {
      branch.op = CaseBranch::Op::Regex;
      spec.remove_prefix(1);
    } else if (spec.starts_with("!=")) {
      branch.op = CaseBranch::Op::NotEqual;
      spec.remove_prefix(2);
    } else if (spec.starts_with("==")) {
      branch.op = CaseBranch::Op::Equal;
      spec.remove_prefix(2);
    } else if (spec.empty()) {
      branch.op = CaseBranch::Op::NotEqual;
    } else {
      branch.op = CaseBranch::Op::Equal;
    }

    if (branch.op == CaseBranch::Op::Words) {
      const st::Json* words =
          context.grammar != nullptr ? st::json_find(*context.grammar, spec) : nullptr;
      if (words != nullptr && words->is_array()) {
        for (const auto& item : words->elements()) {
          if (!item.is_string()) continue;
          branch.words.push_back(context.ignore_case ? fold_case(item.as_string())
                                                     : item.as_string());
        }
      }
    } else if (branch.op == CaseBranch::Op::Regex) {
      auto flags = std::regex::ECMAScript | std::regex::optimize;
      if (context.ignore_case) flags |= std::regex::icase;
      try {
        branch.pattern = std::regex("^(?:" + std::string(spec) + ")$", flags);
        branch.has_pattern = true;
      } catch (const std::exception&) {
        branch.has_pattern = false;
        if (context.diagnostics != nullptr) {
          context.diagnostics->push_back(MonarchDiagnostic{context.language,
                                                           std::string(rule_label),
                                                           "cases 的 ~ 模式编译失败"});
        }
      }
    } else {
      branch.literal = context.ignore_case ? fold_case(spec) : std::string(spec);
    }
    branch.token = case_token(value, context);
    branch.token_subst = has_substitution(branch.token);
    rule.cases.push_back(std::move(branch));
  }
  rule.case_default = context.default_token;
}

void compile_transition(Rule& rule, const st::Json& action, const CompileContext& context) {
  const std::string next = st::json_get_string(action, "next", "");
  if (!next.empty()) {
    if (next == "@push") {
      rule.transition = Rule::Transition::Push;
    } else if (next == "@pop") {
      rule.transition = Rule::Transition::Pop;
    } else if (next == "@popall") {
      rule.transition = Rule::Transition::PopAll;
    } else {
      rule.transition = Rule::Transition::Jump;
      rule.target = next.starts_with('@') ? next.substr(1) : next;
      if (context.referenced_states != nullptr) context.referenced_states->push_back(rule.target);
    }
  }
  const std::string switch_to = st::json_get_string(action, "switchTo", "");
  if (!switch_to.empty()) {
    rule.transition = Rule::Transition::Switch;
    rule.target = switch_to;
    if (context.referenced_states != nullptr) context.referenced_states->push_back(rule.target);
  }
  const std::string embedded = st::json_get_string(action, "nextEmbedded", "");
  if (!embedded.empty()) {
    if (embedded == "@pop") {
      rule.embedded_pop = true;
    } else {
      rule.next_embedded = embedded;
    }
  }
  if (st::json_find(action, "goBack") != nullptr) {
    rule.go_back = static_cast<std::int32_t>(st::json_get_i64(action, "goBack", 0));
  }
}

void compile_action(Rule& rule, const st::Json& action, const CompileContext& context,
                    std::string_view rule_label) {
  if (action.is_string()) {
    compile_token_value(rule, action.as_string(), context);
    return;
  }
  if (action.is_array()) {
    // 分组动作：每个捕获组各一个类型（要求 `matches.size() == groups.size() + 1`）。
    //
    // ## 组元素**可以自带 `next`/`switchTo`/`nextEmbedded`**
    //
    // 这不是可选优化，是 cpp 的 include 依赖的写实：
    //
    // ```json
    // ["(\\s*)(<)([^<>]*)(>)",
    //  ["", "keyword.directive.include.begin", "string.include.identifier",
    //   {"token": "keyword.directive.include.end", "next": "@pop"}]]
    // ```
    //
    // 状态回退挂在**第四组**上。早期实现只取了每组的 `token` 而丢掉 `next`，
    // 后果是状态永远卡在 `include` 里：第二条 `#include` 起匹配不到任何规则，
    // 整个 `#include` 和尖括号前一串被打成 plain（用户实测看到的正是这个）。
    rule.action = ActionKind::Group;
    for (const auto& item : action.elements()) {
      Rule part;
      part.action = ActionKind::Token;
      if (item.is_string()) {
        part.token = with_postfix(context, item.as_string());
      } else {
        part.token = with_postfix(context, st::json_get_string(item, "token", ""));
        // 组里的状态变换（`@pop` / `@push` / 具体状态名）——必须一并带上。
        // `nextEmbedded` 的登记由调用方做（这里拿不到语法对象）。
        compile_transition(part, item, context);
      }
      part.token_subst = has_substitution(part.token);
      rule.group.push_back(std::move(part));
    }
    return;
  }
  if (!action.is_object()) {
    compile_token_value(rule, {}, context);
    return;
  }
  if (const st::Json* cases = st::json_find(action, "cases"); cases != nullptr) {
    compile_cases_action(rule, *cases, context, rule_label);
  } else {
    compile_token_value(rule, st::json_get_string(action, "token", ""), context);
  }
  compile_transition(rule, action, context);
}

/// 一条规则是否**必须** `std::regex`（要捕获组）。
[[nodiscard]] auto rule_needs_captures(const Rule& rule) -> bool {
  if (rule.action == ActionKind::Group && !rule.group.empty()) return true;
  if (rule.token_subst && needs_group_captures(rule.token)) return true;
  if (rule.action == ActionKind::Cases) {
    for (const auto& branch : rule.cases) {
      if (branch.token_subst && needs_group_captures(branch.token)) return true;
      if (branch.source == CaseBranch::Source::Group) return true;
      if (branch.op == CaseBranch::Op::Words && !branch.words.empty()) return true;
    }
  }
  return false;
}

}  // namespace
}  // namespace st::text

namespace st::text {
namespace {

// ============================ 编译产物 ============================

struct CompiledGrammar {
  std::string language_id{};
  bool ignore_case{false};
  bool include_lf{false};
  std::string token_postfix{};
  std::string default_token{};
  std::uint32_t start_state{0};
  std::unordered_map<std::string, std::uint32_t> state_ids{};
  std::deque<State> states{};
  /// 类型驻留表：`tokenize_line` 是 `const`，但首次遇到新类型名要登记。
  /// **只在 UI 线程调用**（见 `monarch.hpp` 的线程模型说明），因此 `mutable` 安全。
  mutable TypeTable types{512};
  std::vector<MonarchDiagnostic> diagnostics{};
  double compile_ms{0.0};
  /// `@brackets`：字符 → 类型名（未带 postfix）
  std::vector<std::pair<std::string, std::string>> bracket_open{};
  std::vector<std::pair<std::string, std::string>> bracket_close{};
  /// 规则里出现的嵌入语言名（编译期收集）
  std::vector<std::string> embedded_names{};
};

/// 展开 `@include`，把被引状态的规则按序摊平。
void flatten_rules(const st::Json& tokenizer, const st::Json& rules,
                   std::vector<const st::Json*>& out, int depth) {
  if (depth > 8) return;
  for (const auto& rule : rules.elements()) {
    if (rule.is_object()) {
      const std::string include = st::json_get_string(rule, "include", "");
      if (!include.empty()) {
        std::string_view target = include;
        if (target.starts_with('@')) target.remove_prefix(1);
        if (const st::Json* included = st::json_find(tokenizer, target);
            included != nullptr && included->is_array()) {
          flatten_rules(tokenizer, *included, out, depth + 1);
        }
        continue;
      }
      if (st::json_find(rule, "regex") == nullptr) continue;
    }
    out.push_back(&rule);
  }
}

/// 编译一条规则。
[[nodiscard]] auto compile_one_rule(const st::Json& raw, std::string_view state_name,
                                    const CompileContext& context, CompiledGrammar& grammar)
    -> std::optional<Rule> {
  Rule rule;
  std::string pattern;
  st::Json owned_action = st::Json::object();
  const st::Json* action = nullptr;
  std::string label(state_name);

  if (raw.is_array()) {
    const auto& items = raw.elements();
    if (items.empty() || items.size() > 3) return std::nullopt;
    if (items[0].is_string()) {
      pattern = items[0].as_string();
    } else if (items[0].is_object()) {
      pattern = st::json_get_string(items[0], "__re", "");
    }
    if (pattern.empty()) return std::nullopt;
    label += ": " + pattern;
    if (items.size() >= 3) {
      // 第三项是 next：合成成对象动作
      owned_action = st::Json::object();
      if (items[1].is_string()) {
        owned_action["token"] = items[1].as_string();
      } else if (items[1].is_object()) {
        for (const auto& member : items[1].members()) {
          owned_action[member.first] = member.second;
        }
      }
      owned_action["next"] = items[2].is_string()
                                 ? items[2].as_string()
                                 : st::json_get_string(items[2], "__re", "");
      action = &owned_action;
    } else if (items.size() == 2) {
      action = &items[1];
    }
  } else if (raw.is_object()) {
    const auto& regex_value = st::json_child(raw, "regex");
    pattern = regex_value.is_string() ? regex_value.as_string()
                                      : st::json_get_string(regex_value, "__re", "");
    if (pattern.empty()) return std::nullopt;
    label += ": " + pattern;
    action = &raw;
  } else {
    return std::nullopt;
  }

  std::string expand_error;
  pattern = expand_attributes(pattern, *context.grammar, expand_error);
  if (!expand_error.empty() && context.diagnostics != nullptr) {
    context.diagnostics->push_back(MonarchDiagnostic{context.language, label, expand_error});
  }

  if (action == nullptr) {
    compile_token_value(rule, {}, context);
  } else {
    compile_action(rule, *action, context, label);
  }
  if (!rule.next_embedded.empty()) {
    grammar.embedded_names.push_back(rule.next_embedded);
  }

  compile_matcher(rule, pattern, context.ignore_case, rule_needs_captures(rule), context.language,
                  label, grammar.diagnostics);
  return rule;
}

/// 建分桶表：对每个字节列出可能命中的规则下标（保序）。
void build_buckets(State& state) {
  state.buckets.assign(256, {});
  for (std::size_t index = 0; index < state.rules.size(); ++index) {
    const Rule& rule = state.rules[index];
    if (rule.first.any) {
      for (auto& bucket : state.buckets) bucket.push_back(static_cast<std::uint32_t>(index));
      continue;
    }
    for (std::size_t code = 0; code < 256; ++code) {
      if (rule.first.set[code]) state.buckets[code].push_back(static_cast<std::uint32_t>(index));
    }
  }
}

}  // namespace

// ============================ MonarchLexer::Impl ============================

struct MonarchLexer::Impl {
  CompiledGrammar grammar{};
};

namespace {

// —— 状态栈打包 ——
//
// 低 3 位是深度，其上每 8 位一级状态 id（最多 7 级）。上限 7 不是随便定的：
// 实测 81 份官方语法里最大嵌套深度是 5（scss/protobuf 的嵌套插值），留 2 级余量。
// 超深时**不再压栈**（保持当前状态）——宁可着色退一步，也不让打包溢出把状态搅乱。
constexpr std::uint32_t kMaxStackDepth = 7;

/// 空栈的表示：`stack == 0` 等同于「深度 0」。
[[nodiscard]] auto stack_depth(std::uint64_t packed) noexcept -> std::uint32_t {
  return static_cast<std::uint32_t>(packed & 0x7U);
}
[[nodiscard]] auto stack_top(std::uint64_t packed) noexcept -> std::uint32_t {
  const auto depth = stack_depth(packed);
  if (depth == 0) return 0;
  return static_cast<std::uint32_t>((packed >> (3U + 8U * (depth - 1U))) & 0xFFU);
}
[[nodiscard]] auto stack_push(std::uint64_t packed, std::uint32_t state_id) noexcept
    -> std::uint64_t {
  const auto depth = stack_depth(packed);
  if (depth >= kMaxStackDepth) return packed;
  const auto slot = 3U + 8U * depth;
  const auto with_entry = packed | (static_cast<std::uint64_t>(state_id & 0xFFU) << slot);
  return (with_entry & ~0x7ULL) | (depth + 1U);
}
[[nodiscard]] auto stack_pop(std::uint64_t packed) noexcept -> std::uint64_t {
  const auto depth = stack_depth(packed);
  if (depth == 0) return 0;
  if (depth == 1) return 0;
  const auto slot = 3U + 8U * (depth - 1U);
  const auto cleared = packed & ~(static_cast<std::uint64_t>(0xFFU) << slot);
  return (cleared & ~0x7ULL) | (depth - 1U);
}
[[nodiscard]] auto stack_replace_top(std::uint64_t packed, std::uint32_t state_id) noexcept
    -> std::uint64_t {
  if (stack_depth(packed) == 0) return stack_push(0, state_id);
  const auto slot = 3U + 8U * (stack_depth(packed) - 1U);
  const auto cleared = packed & ~(static_cast<std::uint64_t>(0xFFU) << slot);
  return cleared | (static_cast<std::uint64_t>(state_id & 0xFFU) << slot);
}

/// 状态名按 `.` 分段取第 `index` 段（`$Sn` 用）。
[[nodiscard]] auto state_segment(std::string_view name, std::size_t index) -> std::string_view {
  std::size_t start = 0;
  for (std::size_t current = 0; current < index; ++current) {
    const std::size_t dot = name.find('.', start);
    if (dot == npos) return {};
    start = dot + 1;
  }
  const std::size_t dot = name.find('.', start);
  return name.substr(start, dot == npos ? npos : dot - start);
}

/// 从 `cases` 里选出命中的分支。
[[nodiscard]] auto pick_case(const Rule& rule, std::string_view matched,
                             const std::vector<std::string>& groups, std::string_view state_name,
                             bool at_eos, bool ignore_case) -> const CaseBranch* {
  for (const auto& branch : rule.cases) {
    if (branch.op == CaseBranch::Op::Default) return &branch;
    // `@eos`：`Match` + index 255 作哨兵
    if (branch.source == CaseBranch::Source::Match && branch.index == 255) {
      if (at_eos) return &branch;
      continue;
    }
    std::string_view subject;
    switch (branch.source) {
      case CaseBranch::Source::Match: subject = matched; break;
      case CaseBranch::Source::Group:
        if (branch.index < groups.size()) subject = groups[branch.index];
        break;
      case CaseBranch::Source::State: subject = state_segment(state_name, branch.index); break;
    }
    bool hit = false;
    switch (branch.op) {
      case CaseBranch::Op::Words: {
        const std::string folded = ignore_case ? fold_case(subject) : std::string(subject);
        hit = std::ranges::find(branch.words, folded) != branch.words.end();
        break;
      }
      case CaseBranch::Op::Regex: {
        if (!branch.has_pattern) break;
        std::match_results<std::string_view::const_iterator> result;
        hit = std::regex_search(subject.begin(), subject.end(), result, branch.pattern);
        break;
      }
      case CaseBranch::Op::Equal:
        hit = (ignore_case ? fold_case(subject) : std::string(subject)) == branch.literal;
        break;
      case CaseBranch::Op::NotEqual:
        hit = (ignore_case ? fold_case(subject) : std::string(subject)) != branch.literal;
        break;
      case CaseBranch::Op::Default: hit = true; break;
    }
    if (branch.negate) hit = !hit;
    if (hit) return &branch;
  }
  return nullptr;
}

/// 把 `$n` / `$#` / `$Sn` 替换进 token 文本（对齐官方 `substituteMatches`）。
[[nodiscard]] auto substitute(std::string_view text, std::string_view matched,
                              const std::vector<std::string>& groups, std::string_view state_name,
                              bool ignore_case) -> std::string {
  std::string out;
  out.reserve(text.size() + 8);
  for (std::size_t at = 0; at < text.size(); ++at) {
    if (text[at] != '$' || at + 1 >= text.size()) {
      out.push_back(text[at]);
      continue;
    }
    const char next = text[at + 1];
    if (next == '$') {
      out.push_back('$');
      ++at;
      continue;
    }
    if (next == '#') {
      out += ignore_case ? fold_case(matched) : std::string(matched);
      ++at;
      continue;
    }
    if (next == 's' || next == 'S') {
      std::size_t index = 0;
      std::size_t cursor = at + 2;
      bool any_digit = false;
      while (cursor < text.size() && is_digit(text[cursor])) {
        index = index * 10 + static_cast<std::size_t>(text[cursor] - '0');
        ++cursor;
        any_digit = true;
      }
      if (!any_digit) {
        out.push_back(text[at]);
        continue;
      }
      const std::string_view segment = state_segment(state_name, index);
      out += ignore_case ? fold_case(segment) : std::string(segment);
      at = cursor - 1;
      continue;
    }
    if (is_digit(next)) {
      std::size_t index = 0;
      std::size_t cursor = at + 1;
      while (cursor < text.size() && is_digit(text[cursor]) && index < 100) {
        index = index * 10 + static_cast<std::size_t>(text[cursor] - '0');
        ++cursor;
      }
      if (index < groups.size()) {
        out += ignore_case ? fold_case(groups[index]) : groups[index];
      }
      at = cursor - 1;
      continue;
    }
    out.push_back(text[at]);
  }
  return out;
}

/// `@brackets`：按命中字符选开/闭括号类型。
[[nodiscard]] auto bracket_token(const CompiledGrammar& grammar, std::string_view matched,
                                 std::string_view suffix) -> std::string {
  for (const auto& [open, token] : grammar.bracket_open) {
    if (matched == open) return token + std::string(suffix) + grammar.token_postfix;
  }
  for (const auto& [close, token] : grammar.bracket_close) {
    if (matched == close) return token + std::string(suffix) + grammar.token_postfix;
  }
  return {};
}

/// 该字符是否是**开**括号（用于嵌套深度计数）。
///
/// 以语法定义里的 `brackets` 表为准，而不是写死 `([{`：某些语言用 `«»` 等。
/// **但排除 `<>`**：C++ 模板实参与尖括号在词法上无法区分，
/// 把它算进嵌套会让 `#include <map>` 上色、模板参数逐层变色，
/// 而它们并不是“嵌套”（VSCode 默认括号配色同样不处理 `<>`）。
[[nodiscard]] auto is_open_bracket(const CompiledGrammar& grammar, std::string_view matched)
    -> bool {
  if (matched == "<") return false;
  for (const auto& [open, token] : grammar.bracket_open) {
    if (matched == open) return true;
  }
  return false;
}

/// 该字符是否是**闭**括号（与 `is_open_bracket` 同口径，同样排除 `>`）。
[[nodiscard]] auto is_close_bracket(const CompiledGrammar& grammar, std::string_view matched)
    -> bool {
  if (matched == ">") return false;
  for (const auto& [close, token] : grammar.bracket_close) {
    if (matched == close) return true;
  }
  return false;
}

[[nodiscard]] auto state_id(const CompiledGrammar& grammar, std::string_view name)
    -> std::uint32_t {
  const auto found = grammar.state_ids.find(std::string(name));
  return found == grammar.state_ids.end() ? 0 : found->second;
}

/// 对一条规则做连续匹配，返回匹配长度；捕获组写入 `groups`（`groups[0]` = 整个匹配）。
///
/// 非 `std::regex` 路径不产出捕获组（`groups` 留空）——那几条规则的动作本来就不需要它们。
/// 执行一条（规则级或组内元素级）状态变换。
///
/// 抽成函数是因为**组内元素也能带变换**：cpp 的 include 把 `@pop` 挂在第四组上，
/// `html` / `php` 这类嵌套语法更普遍。规则级与组内元素级的语义完全一致，
/// 只是参与 `$n` 替换的 `matched` 不同（组内用**该组的文本**）。
void apply_transition(const Rule& rule, std::uint64_t& stack, std::string_view matched,
                      const std::vector<std::string>& groups, std::string_view state_name,
                      const CompiledGrammar& grammar) {
  switch (rule.transition) {
    case Rule::Transition::None: break;
    case Rule::Transition::Push:
      stack = stack_push(stack, stack_top(stack));
      break;
    case Rule::Transition::Pop: stack = stack_pop(stack); break;
    case Rule::Transition::PopAll: stack = stack_push(0, grammar.start_state); break;
    case Rule::Transition::Switch:
      stack = stack_replace_top(stack, state_id(grammar, rule.target));
      break;
    case Rule::Transition::Jump: {
      std::string target =
          substitute(rule.target, matched, groups, state_name, grammar.ignore_case);
      if (!target.empty() && target.front() == '@') target.erase(0, 1);
      const auto id = state_id(grammar, target);
      if (id != 0) stack = stack_push(stack, id);
      break;
    }
  }
}

[[nodiscard]] auto match_rule(const Rule& rule, std::string_view rest, bool ignore_case,
                              std::vector<std::string>& groups) -> std::size_t {
  groups.clear();
  switch (rule.style) {
    case MatchStyle::Literal:
      if (rest.size() >= rule.literal.size() &&
          rest.compare(0, rule.literal.size(), rule.literal) == 0) {
        return rule.literal.size();
      }
      return 0;
    case MatchStyle::Simple: {
      // ⚠ `SimplePattern::match` 失败时返回 `npos`（不是 0）。
      //
      // 这里必须归一成 0：调用方只检查 `take == 0`，把 `npos` 当成匹配长度
      // 会让 `at += npos` 溢出成一个巨大的值，随即被截成负数区间——
      // 症状是 token 区间倒挂 + `@rematch` 式乒乓（实测刷满 20000 token）。
      const std::size_t taken = rule.simple.match(rest, ignore_case);
      return taken == npos ? 0 : taken;
    }
    case MatchStyle::Failed:
      // 降级规则：**只当首字符吻合时才吃 1 字节**。
      //
      // ## 为什么必须这么保守（实测教训）
      //
      // 一开始写成「不吻合也吃掉 1 字节以保证前进」，结果 cpp 的 `annotation` 状态
      // 直接坏掉：那里的降级规则是 `"(?:[^"\\]|\\.)*(?<!\\)$`（能匹配任意文本，
      // 只是 libstdc++ 不支持后行断言），它排在 `[a-zA-Z0-9_]+` **之前**，于是
      // 每个字符都被降级规则吃掉一个，后面的真实规则永远轮不到——`int` 被拆成
      // 一堆 `annotation` token（实测一个 34 字节的行产出 20000 个 token）。
      //
      // 前进性由**调用方的“没命中就吐单字符”分支**保证（那条路径虽然不产出类型，
      // 但它确实推进了 `at`）。降级规则只需保证“不误吃”。
      if (!rule.literal.empty() && !rest.empty() && rest.front() == rule.literal.front()) return 1;
      return 0;
    case MatchStyle::Regex: {
      std::match_results<std::string_view::const_iterator> result;
      if (!std::regex_search(rest.begin(), rest.end(), result, rule.regex)) return 0;
      groups.reserve(result.size());
      for (std::size_t index = 0; index < result.size(); ++index) {
        groups.emplace_back(result[index].matched ? result[index].str() : std::string{});
      }
      return static_cast<std::size_t>(result.length(0));
    }
  }
  return 0;
}

}  // namespace

auto MonarchLexer::tokenize_line(std::string_view line, const MonarchState& entry_state,
                                 bool has_eol) const -> MonarchLineTokens {
  MonarchLineTokens out;
  out.end_state = entry_state;
  if (impl_ == nullptr) return out;
  const CompiledGrammar& grammar = impl_->grammar;

  // —— 嵌入语言：把控制权整体交给子语言 ——
  //
  // 这是 81 份官方定义里 10 门语言必需的能力（html 宿主里的 JS/CSS、markdown 里的
  // 代码块、php/razor/twig/handlebars 同理）。子语言拿同一行文本，但它有独立状态栈。
  if (entry_state.embedded_language != 0) {
    const auto child = monarch_language_by_index(entry_state.embedded_language);
    if (child != nullptr) {
      MonarchState child_state{};
      child_state.stack = entry_state.embedded_state;
      const auto nested = child->tokenize_line(line, child_state, has_eol);
      out.tokens = nested.tokens;
      out.end_state.embedded_state = nested.end_state.stack;
      return out;
    }
    // 子语言不可用：清掉嵌入上下文，按本语言继续（降级，不能让整行失色）。
    out.end_state.embedded_language = 0;
    out.end_state.embedded_state = 0;
  }

  // ## 行尾的 `\r` 要在匹配前剥掉
  //
  // 调用方按 `\n` 切行时，CRLF 文件的每行都可能带尾部 `\r`。而 Monarch 规则里
  // 大量以 `$` 结尾（`\/\/.*$` …），libstdc++ 的 `$` 要求字符串**真末尾**，
  // `\r` 挡在中间就让整条规则失配——注释会整片变色、退化成一堆 plain token。
  //
  // 这个防御仍然保留（引擎不能假定调用方一定先把文本归一了），但**正常路径上
  // 它不再触发**：`st::fs::read_text` 已把 CRLF 统一成 LF（那才是真正的位置，
  // 因为保留 `\r` 会让编辑器按字节偏移算的光标/选区全部错位）。
  std::string_view work = line;
  while (!work.empty() && (work.back() == '\r' || work.back() == '\n')) {
    work.remove_suffix(1);
  }
  // `includeLF` 的语言把换行也算进文本（heredoc/原始串需要）。
  static thread_local std::string lf_buffer;
  if (grammar.include_lf && has_eol) {
    lf_buffer.assign(work);
    lf_buffer.push_back('\n');
    work = lf_buffer;
  }

  std::uint64_t stack = out.end_state.stack;
  if (stack_depth(stack) == 0) stack = stack_push(0, grammar.start_state);
  // 括号深度从上一行末尾接着数（跨行保持，见 `MonarchState::bracket_depth`）。
  std::uint32_t bracket_depth = out.end_state.bracket_depth;
  std::size_t at = 0;
  const std::size_t length = work.size();
  bool force_evaluation = true;
  /// 逐 token 跟踪开关（`ST_MONARCH_TRACE=1` 开）。只在单个用例级场景打开，
  /// 每行文本只读一次环境变量，不进热路径。
  static const bool trace_enabled = std::getenv("ST_MONARCH_TRACE") != nullptr;
  std::vector<std::string> groups;

  // 单行 token 上限：防坏规则造成死循环时无限增长（也保证内存可控）。
  constexpr std::size_t kMaxTokensPerLine = 20000;
  std::size_t guard = 0;

  while ((force_evaluation || at < length) && guard++ < kMaxTokensPerLine) {
    force_evaluation = false;
    const std::uint32_t current_id = stack_top(stack);
    if (current_id == 0 || current_id >= grammar.states.size()) break;
    const State& state = grammar.states[current_id];
    const bool at_end = at >= length;
    const auto first_byte = at_end ? 0U : static_cast<unsigned char>(work[at]);

    const Rule* hit = nullptr;
    std::size_t matched_length = 0;
    for (const std::uint32_t index : state.buckets[first_byte]) {
      const Rule& rule = state.rules[index];
      if (rule.anchored_start && at != 0) continue;
      std::vector<std::string> candidate_groups;
      const std::size_t take =
          match_rule(rule, work.substr(std::min(at, length)), grammar.ignore_case, candidate_groups);
      // 空匹配一律不采纳：官方用「进度检查」处理，这里直接跳过。
      // 实测 81 份定义里没有依赖空行空匹配产出 token 的规则，而允许它会带来死循环风险。
      if (take == 0) continue;
      hit = &rule;
      matched_length = take;
      groups = std::move(candidate_groups);
      break;
    }

    if (hit == nullptr) {
      if (at_end) break;
      // 没有规则命中：吐一个字符（无类型），保证前进
      out.tokens.push_back(MonarchToken{at, at + 1, kNoType});
      ++at;
      continue;
    }

    const std::string_view matched = work.substr(at, matched_length);
    const std::size_t token_begin = at;
    at += matched_length;
    if (hit->go_back > 0) {
      const auto back = static_cast<std::size_t>(hit->go_back);
      at = at > back ? at - back : 0;
    }
    const std::size_t token_end = at;
    // ## 逐 token 跟踪（排查「颜色不对」的第一手手段）
    //
    // 建这个开关的起因很具体：`@rematch` 乒乓与 `npos` 当匹配长度两个 bug
    // 都表现为「token 区间倒挂」，而单看最终结果根本判断不出是哪一步出问题。
    // 打开后每条命中都打一行（起点/终点/匹配长度/状态名/动作种类）。
    //
    // 默认关：逐 token 打印会把日志淹掉。走 `st::log`（不裸 printf）——
    // 那是本仓唯一合法的输出通道（`CONVENTIONS.md` L18）。
    if (trace_enabled) {
      st::log::out("[monarch] at={}..{} matched={} goBack={} state={} style={} trans={} "
                   "rematch={} token={}\n",
                   token_begin, token_end, matched_length, hit->go_back, state.name,
                   static_cast<int>(hit->style), static_cast<int>(hit->transition),
                   static_cast<int>(hit->rematch), hit->token);
    }

    // —— 产出类型（`@rematch` 不产出：它只是换状态重试）——
    if (!hit->rematch && token_end > token_begin) {
      switch (hit->action) {
        case ActionKind::Token: {
          std::string name = hit->token;
          if (hit->token_subst) {
            name = substitute(hit->token, matched, groups, state.name, grammar.ignore_case);
          }
          out.tokens.push_back(MonarchToken{token_begin, token_end, grammar.types.intern(name)});
          break;
        }
        case ActionKind::Bracket: {
          const std::string name = bracket_token(grammar, matched, hit->bracket_suffix);
          // 括号深度：开括先自增再赋值（最外层 = 1），闭括用当前层再自减。
          //
          // 为何在**这里**算而不是事后根据 token 序列重建：此刻才知道这个
          // 字符确实被语法认定为括号（而不是字符串/注释里的同名符号），
          // 事后重建则拿不到这个判断，只能按字符猜。
          std::uint8_t level = 0;
          if (is_open_bracket(grammar, matched)) {
            ++bracket_depth;
            level = static_cast<std::uint8_t>(bracket_depth > 255 ? 255 : bracket_depth);
          } else if (is_close_bracket(grammar, matched)) {
            level = static_cast<std::uint8_t>(bracket_depth > 255 ? 255 : bracket_depth);
            if (bracket_depth > 0) --bracket_depth;
          }
          // `<>` 等不算嵌套的符号：`level` 保持 0，渲染侧走普通标点色。
          out.tokens.push_back(
              MonarchToken{token_begin, token_end, grammar.types.intern(name), level});
          break;
        }
        case ActionKind::Group: {
          // 分色：要求 `groups.size() == group.size() + 1`，各段连续拼满整个匹配。
          if (groups.size() == hit->group.size() + 1) {
            std::size_t cursor = token_begin;
            for (std::size_t index = 0; index < hit->group.size(); ++index) {
              const std::string& text = groups[index + 1];
              if (text.empty()) continue;
              std::string name = hit->group[index].token;
              if (hit->group[index].token_subst) {
                name = substitute(hit->group[index].token, text, groups, state.name,
                                  grammar.ignore_case);
              }
              out.tokens.push_back(
                  MonarchToken{cursor, cursor + text.size(), grammar.types.intern(name)});
              cursor += text.size();
            }
          } else {
            out.tokens.push_back(MonarchToken{token_begin, token_end, kNoType});
          }
          break;
        }
        case ActionKind::Cases: {
          const CaseBranch* branch =
              pick_case(*hit, matched, groups, state.name, at >= length, grammar.ignore_case);
          std::string name = branch != nullptr ? branch->token : hit->case_default;
          if (branch != nullptr && branch->token_subst) {
            name = substitute(branch->token, matched, groups, state.name, grammar.ignore_case);
          }
          out.tokens.push_back(MonarchToken{token_begin, token_end, grammar.types.intern(name)});
          break;
        }
      }
    }

    // —— 状态变换 ——
    // —— 状态变换 ——
    //
    // ## 两个来源，**都要执行**
    //
    // 1. **规则级**变换（`{token, next}` 直接写在动作上）；
    // 2. **组内元素级**变换（cpp 的 include 就靠这个：
    //    `["(\\s*)(<)([^<>]*)(>)", ["", "…begin", "…identifier",
    //     {"token": "…end", "next": "@pop"}]]`——回退挂在**第四组**上）。
    //
    // 早期只做了 ①，于是 `include` 状态永远退不回来：第二条 `#include`
    // 匹配不到任何规则，整行被逐字节打成 plain。
    if (hit->action == ActionKind::Group && groups.size() == hit->group.size() + 1) {
      for (std::size_t index = 0; index < hit->group.size(); ++index) {
        apply_transition(hit->group[index], stack, groups[index + 1], groups, state.name, grammar);
      }
    }
    apply_transition(*hit, stack, work.substr(token_begin, token_end - token_begin), groups,
                     state.name, grammar);

    if (!hit->next_embedded.empty()) {
      // 进入嵌入语言：把**本行剩余文本**交给子语言，本行到此为止。
      out.end_state.stack = stack;
      const auto index = monarch_language_index(hit->next_embedded);
      if (index != 0) {
        out.end_state.embedded_language = index;
        out.end_state.embedded_state = 0;
        if (const auto child = monarch_language_by_index(index); child != nullptr) {
          const std::size_t rest_at = std::min(at, length);
          MonarchState child_state{};
          const auto nested = child->tokenize_line(work.substr(rest_at), child_state, has_eol);
          for (auto token : nested.tokens) {
            token.begin += rest_at;
            token.end += rest_at;
            out.tokens.push_back(token);
          }
          out.end_state.embedded_state = nested.end_state.stack;
        }
      }
      return out;
    }
    if (hit->embedded_pop) {
      out.end_state.stack = stack;
      out.end_state.embedded_language = 0;
      out.end_state.embedded_state = 0;
      return out;
    }

    if (hit->rematch) {
      // `@rematch`：回到本 token 起点、**换状态后再匹配一次**。
      //
      // 官方语义（`monarchLexer.js`）：`pos -= matched.length` 后 `continue`，
      // 下一轮用**新栈**重新找规则。与这里唯一的差别是：官方在结果为空或与
      // 上一轮完全相同时会靠「进度检查」报错，而我们必须保证前进——
      // 否则 cpp 的 `annotation` 状态（那里有一条降级规则能匹配任意文本）
      // 会在同一位置无限乒乓（实测刷到 `kMaxTokensPerLine` 上限）。
      const std::uint32_t retry_state = stack_top(stack);
      if (retry_state == current_id) {
        at = token_end;  // 换状态失败：不再回拨，接受本轮的消费（保证前进）
      } else {
        at = token_begin;
      }
    }
  }

  out.end_state.stack = stack;
  // 括号深度回写（跨行延续）；上限截到 `uint16` 避免异常文本把它撞满。
  out.end_state.bracket_depth =
      static_cast<std::uint16_t>(bracket_depth > 0xFFFFU ? 0xFFFFU : bracket_depth);
  return out;
}

}  // namespace st::text

namespace st::text {
namespace {

// ============================ 内嵌语法表 ============================
//
// 81 份 Monaco 语法定义（`third_party/monarch/*.json`，MIT，来源见那里的 README）。
// 体量合计约 320KB，全部嵌进 exe —— 相比被它替代的 7.2MB tree-sitter 语法表，
// 这是本次改动的核心收益之一。
//
// ## 为什么要一张显式的表而不是"运行时扫描嵌入资源"
//
// `b::embed<"...">()` 的键是**编译期字符串字面量**，只能逐项书写。这与
// `st::ui::builtin_themes` 的做法一致（那里也逐项列主题）。
// 代价是新加一门语言要改两处（导出脚本 + 这张表）；收益是拼错路径**编译期**就报错。
//
// 表按语言 id 升序，`monarch_languages()` 直接返回它维护的顺序清单。
struct EmbeddedLanguage {
  std::string_view id;
  std::string_view json;
  /// 该语言 id 的稳定序号（`1` 起；`0` 保留给「无嵌入」）。`MonarchState::embedded_language` 存它。
  std::uint32_t index;
};

[[nodiscard]] auto embedded_languages() -> const std::vector<EmbeddedLanguage>& {
  static const std::vector<EmbeddedLanguage> table = [] {
    std::vector<EmbeddedLanguage> list;
    std::uint32_t next = 1;
    const auto add = [&list, &next](std::string_view id, auto file) {
      list.push_back(EmbeddedLanguage{id, std::string_view(file.data(), file.length()), next++});
    };
    add("abap", b::embed<"third_party/monarch/abap.json">());
    add("apex", b::embed<"third_party/monarch/apex.json">());
    add("azcli", b::embed<"third_party/monarch/azcli.json">());
    add("bat", b::embed<"third_party/monarch/bat.json">());
    add("bicep", b::embed<"third_party/monarch/bicep.json">());
    add("cameligo", b::embed<"third_party/monarch/cameligo.json">());
    add("clojure", b::embed<"third_party/monarch/clojure.json">());
    add("coffee", b::embed<"third_party/monarch/coffee.json">());
    add("cpp", b::embed<"third_party/monarch/cpp.json">());
    add("csharp", b::embed<"third_party/monarch/csharp.json">());
    add("csp", b::embed<"third_party/monarch/csp.json">());
    add("css", b::embed<"third_party/monarch/css.json">());
    add("cypher", b::embed<"third_party/monarch/cypher.json">());
    add("dart", b::embed<"third_party/monarch/dart.json">());
    add("diff", b::embed<"third_party/monarch/diff.json">());
    add("dockerfile", b::embed<"third_party/monarch/dockerfile.json">());
    add("ecl", b::embed<"third_party/monarch/ecl.json">());
    add("elixir", b::embed<"third_party/monarch/elixir.json">());
    add("flow9", b::embed<"third_party/monarch/flow9.json">());
    add("fsharp", b::embed<"third_party/monarch/fsharp.json">());
    add("go", b::embed<"third_party/monarch/go.json">());
    add("graphql", b::embed<"third_party/monarch/graphql.json">());
    add("handlebars", b::embed<"third_party/monarch/handlebars.json">());
    add("hcl", b::embed<"third_party/monarch/hcl.json">());
    add("html", b::embed<"third_party/monarch/html.json">());
    add("ini", b::embed<"third_party/monarch/ini.json">());
    add("java", b::embed<"third_party/monarch/java.json">());
    add("javascript", b::embed<"third_party/monarch/javascript.json">());
    // `json` 不在 Monaco 的 `languages/definitions/` 下（它的 JSON 高亮是手写 tokenizer，
    // 见 `languages/features/json/tokenization.ts`）。这份声明式定义按等价语义重写，
    // 类型名与官方一致（`string.key` / `string.value` / `delimiter.bracket` …）。
    add("json", b::embed<"third_party/monarch/json.json">());
    add("julia", b::embed<"third_party/monarch/julia.json">());
    add("kotlin", b::embed<"third_party/monarch/kotlin.json">());
    add("less", b::embed<"third_party/monarch/less.json">());
    add("lexon", b::embed<"third_party/monarch/lexon.json">());
    add("liquid", b::embed<"third_party/monarch/liquid.json">());
    add("lua", b::embed<"third_party/monarch/lua.json">());
    add("m3", b::embed<"third_party/monarch/m3.json">());
    add("markdown", b::embed<"third_party/monarch/markdown.json">());
    add("mdx", b::embed<"third_party/monarch/mdx.json">());
    add("mips", b::embed<"third_party/monarch/mips.json">());
    add("msdax", b::embed<"third_party/monarch/msdax.json">());
    add("mysql", b::embed<"third_party/monarch/mysql.json">());
    add("objective-c", b::embed<"third_party/monarch/objective-c.json">());
    add("pascal", b::embed<"third_party/monarch/pascal.json">());
    add("pascaligo", b::embed<"third_party/monarch/pascaligo.json">());
    add("perl", b::embed<"third_party/monarch/perl.json">());
    add("pgsql", b::embed<"third_party/monarch/pgsql.json">());
    add("php", b::embed<"third_party/monarch/php.json">());
    add("pla", b::embed<"third_party/monarch/pla.json">());
    add("postiats", b::embed<"third_party/monarch/postiats.json">());
    add("powerquery", b::embed<"third_party/monarch/powerquery.json">());
    add("powershell", b::embed<"third_party/monarch/powershell.json">());
    add("protobuf", b::embed<"third_party/monarch/protobuf.json">());
    add("pug", b::embed<"third_party/monarch/pug.json">());
    add("python", b::embed<"third_party/monarch/python.json">());
    add("qsharp", b::embed<"third_party/monarch/qsharp.json">());
    add("r", b::embed<"third_party/monarch/r.json">());
    add("razor", b::embed<"third_party/monarch/razor.json">());
    add("redis", b::embed<"third_party/monarch/redis.json">());
    add("redshift", b::embed<"third_party/monarch/redshift.json">());
    add("restructuredtext", b::embed<"third_party/monarch/restructuredtext.json">());
    add("ruby", b::embed<"third_party/monarch/ruby.json">());
    add("rust", b::embed<"third_party/monarch/rust.json">());
    add("sb", b::embed<"third_party/monarch/sb.json">());
    add("scala", b::embed<"third_party/monarch/scala.json">());
    add("scheme", b::embed<"third_party/monarch/scheme.json">());
    add("scilab", b::embed<"third_party/monarch/scilab.json">());
    add("scss", b::embed<"third_party/monarch/scss.json">());
    add("shell", b::embed<"third_party/monarch/shell.json">());
    add("solidity", b::embed<"third_party/monarch/solidity.json">());
    add("sophia", b::embed<"third_party/monarch/sophia.json">());
    add("sparql", b::embed<"third_party/monarch/sparql.json">());
    add("sql", b::embed<"third_party/monarch/sql.json">());
    add("st", b::embed<"third_party/monarch/st.json">());
    add("swift", b::embed<"third_party/monarch/swift.json">());
    add("systemverilog", b::embed<"third_party/monarch/systemverilog.json">());
    add("tcl", b::embed<"third_party/monarch/tcl.json">());
    add("twig", b::embed<"third_party/monarch/twig.json">());
    add("typescript", b::embed<"third_party/monarch/typescript.json">());
    add("typespec", b::embed<"third_party/monarch/typespec.json">());
    add("vb", b::embed<"third_party/monarch/vb.json">());
    add("wgsl", b::embed<"third_party/monarch/wgsl.json">());
    add("xml", b::embed<"third_party/monarch/xml.json">());
    add("yaml", b::embed<"third_party/monarch/yaml.json">());
    return list;
  }();
  return table;
}

/// 编译缓存：语言 id → 词法器（失败也记，避免反复重试）。
struct LanguageCache {
  std::mutex mutex{};
  std::unordered_map<std::string, std::shared_ptr<const MonarchLexer>> lexers{};
  /// 序号 → 语言 id（`embedded_language` 的解码表）
  std::unordered_map<std::uint32_t, std::string> index_to_id{};
};

[[nodiscard]] auto language_cache() -> LanguageCache& {
  // 进程级缓存：编译产物只读、按需编译一次。
  // lint-allow: L8 进程级语法缓存（按设计跨实例共享，持有不可变数据）
  static LanguageCache cache;  // NOLINT(cppcoreguidelines-avoid-non-const-global-vars)
  return cache;
}

}  // namespace

/// 内部：按序号取子语言（`MonarchState::embedded_language` 解码后转发）。
///
/// 声明在 .cpp 内部使用、不暴露到头文件——它是嵌入语言机制的实现细节。
[[nodiscard]] auto monarch_language_by_index(std::uint32_t index)
    -> std::shared_ptr<const MonarchLexer>;

[[nodiscard]] auto monarch_language_by_index(std::uint32_t index)
    -> std::shared_ptr<const MonarchLexer> {
  if (index == 0) return nullptr;
  for (const auto& entry : embedded_languages()) {
    if (entry.index == index) return monarch_language(entry.id);
  }
  return nullptr;
}

auto monarch_language_index(std::string_view language_id) -> std::uint32_t;

auto monarch_language_index(std::string_view language_id) -> std::uint32_t {
  for (const auto& entry : embedded_languages()) {
    if (entry.id == language_id) return entry.index;
  }
  return 0;
}

auto monarch_languages() -> std::vector<std::string> {
  std::vector<std::string> out;
  out.reserve(embedded_languages().size());
  for (const auto& entry : embedded_languages()) out.emplace_back(entry.id);
  return out;
}

auto monarch_compile(std::string_view language_id, const st::Json& definition,
                     const MonarchOptions& options)
    -> Result<std::shared_ptr<const MonarchLexer>> {
  const auto started = std::chrono::steady_clock::now();
  auto compiled = std::make_shared<CompiledGrammar>();
  compiled->language_id = std::string(language_id);
  compiled->ignore_case = st::json_get_bool(definition, "ignoreCase", false);
  compiled->include_lf = st::json_get_bool(definition, "includeLF", false);
  compiled->token_postfix =
      st::json_get_string(definition, "tokenPostfix", "." + std::string(language_id));
  compiled->default_token = st::json_get_string(definition, "defaultToken", "source");

  const st::Json* tokenizer = st::json_find(definition, "tokenizer");
  if (tokenizer == nullptr || !tokenizer->is_object()) {
    return Err{Error{ErrorCode::Parse, "语法定义缺少 tokenizer 对象"}};
  }

  CompileContext context{};
  context.grammar = &definition;
  context.language = compiled->language_id;
  context.ignore_case = compiled->ignore_case;
  context.token_postfix = compiled->token_postfix;
  context.default_token = compiled->default_token;
  context.diagnostics = &compiled->diagnostics;

  // 先给每个状态分配 id（`next` 引用的状态名要在编译期就能解析）
  compiled->states.emplace_back();  // 索引 0 保留给「未知状态」
  for (const auto& member : tokenizer->members()) {
    const auto id = static_cast<std::uint32_t>(compiled->states.size());
    if (id > 255) break;  // 打包状态下限（8 位）；实测最多 48 个状态，富余
    compiled->state_ids.emplace(member.first, id);
    State state;
    state.name = member.first;
    compiled->states.push_back(std::move(state));
  }

  // 起点
  std::string start = st::json_get_string(definition, "start", "");
  if (start.empty() && !tokenizer->members().empty()) start = tokenizer->members().front().first;
  if (const auto found = compiled->state_ids.find(start); found != compiled->state_ids.end()) {
    compiled->start_state = found->second;
  } else {
    compiled->start_state = 1;
  }

  // 逐状态编译
  for (const auto& member : tokenizer->members()) {
    const auto found = compiled->state_ids.find(member.first);
    if (found == compiled->state_ids.end()) continue;
    State& state = compiled->states[found->second];
    if (!member.second.is_array()) continue;
    std::vector<const st::Json*> flattened;
    flatten_rules(*tokenizer, member.second, flattened, 0);
    state.rules.reserve(flattened.size());
    for (const st::Json* raw : flattened) {
      if (auto rule = compile_one_rule(*raw, member.first, context, *compiled)) {
        state.rules.push_back(std::move(*rule));
      }
    }
    build_buckets(state);
  }

  // 括号表（`@brackets` 用）
  if (const st::Json* brackets = st::json_find(definition, "brackets");
      brackets != nullptr && brackets->is_array()) {
    for (const auto& item : brackets->elements()) {
      std::string open;
      std::string close;
      std::string token;
      if (item.is_array() && item.elements().size() == 3) {
        open = item.elements()[0].as_string();
        close = item.elements()[1].as_string();
        token = item.elements()[2].as_string();
      } else if (item.is_object()) {
        open = st::json_get_string(item, "open", "");
        close = st::json_get_string(item, "close", "");
        token = st::json_get_string(item, "token", "");
      }
      if (open.empty() || close.empty() || token.empty()) continue;
      compiled->bracket_open.emplace_back(open, token);
      compiled->bracket_close.emplace_back(close, token);
    }
  }

  compiled->compile_ms = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - started)
                             .count();

  if (options.log_diagnostics && !compiled->diagnostics.empty()) {
    // 用 `log::out`（默认级别下也进日志）：这是排查「着色为什么不对」的第一手证据。
    st::log::out("[monarch] {}：{} 条规则降级 / {} 个状态\n", compiled->language_id,
                 compiled->diagnostics.size(), compiled->states.size() - 1);
    for (const auto& diagnostic : compiled->diagnostics) {
      st::log::out("[monarch]   · {} → {}\n", diagnostic.rule, diagnostic.reason);
    }
  }

  // 装进对外类型
  // `impl_` 是私有的：装配走头文件里的 `attach_impl`（唯一入口）。
  auto impl = std::make_unique<MonarchLexer::Impl>();
  impl->grammar = std::move(*compiled);
  auto lexer = std::make_shared<MonarchLexer>();
  lexer->attach_impl(std::move(impl));
  return std::shared_ptr<const MonarchLexer>{std::move(lexer)};
}

auto monarch_language(std::string_view language_id) -> std::shared_ptr<const MonarchLexer> {
  auto& cache = language_cache();
  {
    const std::scoped_lock lock(cache.mutex);
    if (const auto found = cache.lexers.find(std::string(language_id));
        found != cache.lexers.end()) {
      return found->second;
    }
  }

  const EmbeddedLanguage* entry = nullptr;
  for (const auto& candidate : embedded_languages()) {
    if (candidate.id == language_id) {
      entry = &candidate;
      break;
    }
  }
  if (entry == nullptr) {
    // 没有这门语言的定义：**正常情形**（调用方退回内置词法器），不是错误。
    const std::scoped_lock lock(cache.mutex);
    cache.lexers.emplace(std::string(language_id), nullptr);
    return nullptr;
  }

  auto parsed = st::json_parse(entry->json);
  if (!parsed.has_value()) {
    st::log::out("[monarch] {} 的定义解析失败：{}\n", language_id, parsed.error().message);
    const std::scoped_lock lock(cache.mutex);
    cache.lexers.emplace(std::string(language_id), nullptr);
    return nullptr;
  }
  auto compiled = monarch_compile(language_id, *parsed, MonarchOptions{});
  if (!compiled.has_value()) {
    st::log::out("[monarch] {} 编译失败：{}\n", language_id, compiled.error().message);
    const std::scoped_lock lock(cache.mutex);
    cache.lexers.emplace(std::string(language_id), nullptr);
    return nullptr;
  }

  const std::scoped_lock lock(cache.mutex);
  cache.index_to_id.emplace(entry->index, std::string(language_id));
  const auto result = *compiled;
  cache.lexers.emplace(std::string(language_id), result);
  return result;
}

}  // namespace st::text

namespace st::text {

// ============================ MonarchLexer 成员 ============================

MonarchLexer::MonarchLexer() = default;
MonarchLexer::~MonarchLexer() = default;
MonarchLexer::MonarchLexer(MonarchLexer&&) noexcept = default;
auto MonarchLexer::operator=(MonarchLexer&&) noexcept -> MonarchLexer& = default;

auto MonarchLexer::language_id() const -> std::string_view {
  return impl_ != nullptr ? std::string_view(impl_->grammar.language_id) : std::string_view{};
}

auto MonarchLexer::type_name(TokenTypeId id) const -> std::string_view {
  if (impl_ == nullptr) return {};
  const auto& names = impl_->grammar.types.names();
  return id < names.size() ? std::string_view(names[id]) : std::string_view{};
}

auto MonarchLexer::type_names() const -> const std::vector<std::string>& {
  static const std::vector<std::string> kEmpty{};
  return impl_ != nullptr ? impl_->grammar.types.names() : kEmpty;
}

auto MonarchLexer::embedded_languages() const -> const std::vector<std::string>& {
  static const std::vector<std::string> kEmpty{};
  return impl_ != nullptr ? impl_->grammar.embedded_names : kEmpty;
}

auto MonarchLexer::find_type(std::string_view name) const -> TokenTypeId {
  return impl_ != nullptr ? impl_->grammar.types.find(name) : kNoType;
}

auto MonarchLexer::diagnostics() const -> const std::vector<MonarchDiagnostic>& {
  static const std::vector<MonarchDiagnostic> kEmpty{};
  return impl_ != nullptr ? impl_->grammar.diagnostics : kEmpty;
}

auto MonarchLexer::compile_milliseconds() const noexcept -> double {
  return impl_ != nullptr ? impl_->grammar.compile_ms : 0.0;
}

// ============================ 类型名 → TokenKind ============================

auto monarch_token_kind(std::string_view type_name) -> std::uint8_t {
  // 取值来自 `st::text::TokenKind` 的声明顺序（见 highlight.hpp）。
  // **本函数不 include highlight.hpp**：monarch 头被 code_editor 包含，
  // 而 highlight 头里有一整套 LanguageSpec（编译期依赖更重），
  // 为此多拉一遍不值得。顺序在 `tests/text_monarch_test.cpp` 里被钉住。
  enum : std::uint8_t {
    kPlain = 0,
    kKeyword = 1,
    kType = 2,
    kString = 3,
    kNumber = 4,
    kComment = 5,
    kFunction = 6,
    kOperator = 7,
    kPunctuation = 8,
    kPreprocessor = 9,
    kBuiltin = 10,
    kAttribute = 11,
    kKey = 12,
    kTag = 13,
    kInserted = 14,
    kDeleted = 15,
    kRegexp = 16,
    kVariable = 17,
    kMeta = 18,
    kSelf = 19,
  };

  if (type_name.empty()) return kPlain;
  // 首段（到第一个 `.`）决定类别——与 VSCode 的 token scope 匹配一致。
  const std::size_t dot = type_name.find('.');
  const std::string_view head = type_name.substr(0, dot);

  // ## 判据顺序的用意
  //
  // 先匹配**长而具体**的几类（`delimiter` / `metatag` / `string` …），再落到通用。
  // 这里的每一项都对应官方定义里实际出现过的首段（实测 41 个），
  // 未列出的（如 `someWord`、`acos` 这类被 `$0` 替换出来的值）落到 `Plain`。
  if (head == "comment") return kComment;
  if (head == "string") return kString;
  if (head == "regexp") return kRegexp;
  if (head == "number") return kNumber;
  if (head == "keyword") return kKeyword;
  if (head == "type" || head == "typeKeyword" || head == "typeKeywords") return kType;
  if (head == "identifier") return kPlain;
  if (head == "delimiter") {
    // `delimiter.curly` / `.parenthesis` / `.square` / `.angle` 都是括号；
    // `delimiter`（无后缀）是运算符/分隔符，VSCode 里两者同色。
    return kPunctuation;
  }
  if (head == "operator") return kOperator;
  if (head == "tag") return kTag;
  if (head == "attribute" || head == "attributes") return kAttribute;
  if (head == "metatag") return kKeyword;
  if (head == "meta") return kMeta;
  if (head == "annotation") return kAttribute;
  if (head == "predefined") return kBuiltin;
  if (head == "constant") return kBuiltin;
  if (head == "variable" || head == "variableName") {
    // `variable.language.*` 是**语言自指关键字**（`this`/`self`/`super`），
    // 在 VSCode 里与普通变量不同色（暗色 `#79C0FF` vs `#C9D1D9`），单开一档。
    if (type_name.starts_with("variable.language")) return kSelf;
    return kVariable;
  }
  if (head == "key" || head == "atoms") return kKey;
  if (head == "white" || head == "whitespace") return kPlain;
  if (head == "invalid") return kBuiltin;
  if (head == "emphasis" || head == "strong") return kKeyword;
  if (head == "inserted" || head == "markupinserted") return kInserted;
  if (head == "deleted" || head == "markupdeleted") return kDeleted;
  // `@brackets` 的产物走这里（`delimiter.*`）已覆盖；其余一律按默认前景色。
  return kPlain;
}

void MonarchLexer::attach_impl(std::unique_ptr<Impl> impl) { impl_ = std::move(impl); }

}  // namespace st::text
// 强制重编标记（2026-12-09）：embed 表新增 third_party/monarch/json.json
