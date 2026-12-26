// 缩进参考线：算法实现。
//
// **严格移植 IDEA**，两个方法逐行对应：
//   ① `calculate()`          → `compute_line_indents()`
//   ② `buildDescriptors()`   → `build_descriptors()`
//
// 为何逐行移植而不是「按语义重写」：这两段代码里的每个细节都是被真实文件
// 打磨过的（负值约定、`> 1` 的差值判据、`level != abs(...)` 的过滤），
// 按直觉重写会丢掉其中一个，症状是「某些代码块完全不画线」——而那类问题
// 从代码本身看不出来，只能靠肉眼在真实文件上发现。

#include "st/ui/text/indent_guide_model.hpp"

#include <algorithm>
#include <cmath>  // std::abs（libc++ 不会从别的头间接带入；libstdc++ 靠传递包含会漏报）
#include <cstddef>
#include <optional>

namespace st::ui {

namespace {

[[nodiscard]] auto tab_width_or_default(std::uint32_t tab_width) -> std::uint32_t {
  return tab_width > 0 ? tab_width : 4;
}

/// 判断某个偏移处是否处于「代码」（不在字符串/注释里）。
///
/// 为何需要（而不是直接看字符）：`f("(")` 里的括号在字符串里，
/// 不参与配对；`// }` 同理。否则括号配对会跳到字符串里去。
///
/// 做法：从文件开头扫到目标偏移，维护「是否在字符串/注释」状态。
/// 复杂度 O(offset)，但只在光标位置变时调一次，且只在用户操作时触发（不是每帧）。
[[nodiscard]] auto bracket_is_code(const std::string& source, std::size_t target) -> bool {
  bool in_line_comment = false;
  bool in_block_comment = false;
  char quote = '\0';
  for (std::size_t i = 0; i < target && i < source.size(); ++i) {
    const char ch = source[i];
    const char next = i + 1 < source.size() ? source[i + 1] : '\0';
    if (in_line_comment) {
      if (ch == '\n') {
        in_line_comment = false;
      }
      continue;
    }
    if (in_block_comment) {
      if (ch == '*' && next == '/') {
        in_block_comment = false;
        ++i;
      }
      continue;
    }
    if (quote != '\0') {
      if (ch == '\\' && next != '\0') {
        ++i;
      } else if (ch == quote) {
        quote = '\0';
      }
      continue;
    }
    if (ch == '/' && next == '/') {
      in_line_comment = true;
      ++i;
      continue;
    }
    if (ch == '/' && next == '*') {
      in_block_comment = true;
      ++i;
      continue;
    }
    if (ch == '"' || ch == '\'') {
      quote = ch;
      continue;
    }
  }
  // 目标字符本身若处于上述状态中间 → 不是代码
  if (target < source.size()) {
    const char ch = source[target];
    if (in_line_comment || in_block_comment || quote != '\0') {
      // 特例：目标正好是字符串的结束引号 / 块注释的 `*/`，它本身不属于“代码”
      (void)ch;
      return false;
    }
  }
  return true;
}

/// 该行是否为「空行」（去掉空白后没有内容）。
[[nodiscard]] auto is_blank(std::string_view content) -> bool {
  for (const char ch : content) {
    if (ch != ' ' && ch != '\t' && ch != '\r') {
      return false;
    }
  }
  return true;
}

/// 该行去掉空白后是否以注释开头（IDEA 把注释行与空行同等对待）。
[[nodiscard]] auto starts_with_comment(std::string_view content) -> bool {
  std::size_t index = 0;
  while (index < content.size() && (content[index] == ' ' || content[index] == '\t')) {
    ++index;
  }
  if (index >= content.size()) {
    return false;
  }
  if (content[index] == '/' && index + 1 < content.size()) {
    const char next = content[index + 1];
    return next == '/' || next == '*';
  }
  if (content[index] == '#') {
    return true;   // shell / python 行注释
  }
  if (content[index] == '*' && index + 1 < content.size() && content[index + 1] == '/') {
    return true;   // 块注释尾
  }
  return false;
}

/// 该行首个非空白字符是否为右花括号（IDEA `isRBraceToken` 的轻量替代）。
[[nodiscard]] auto starts_with_close_brace(std::string_view content) -> bool {
  for (const char ch : content) {
    if (ch == ' ' || ch == '\t') {
      continue;
    }
    return ch == '}';
  }
  return false;
}

/// 一行首部空白的视觉列数（tab 按制表位对齐）。
[[nodiscard]] auto leading_columns(std::string_view content, std::uint32_t tab_width)
    -> std::uint32_t {
  const std::uint32_t width = tab_width_or_default(tab_width);
  std::uint32_t columns = 0;
  for (const char ch : content) {
    if (ch == ' ') {
      ++columns;
    } else if (ch == '\t') {
      columns = (columns / width + 1) * width;
    } else {
      break;
    }
  }
  return columns;
}

}  // namespace

void IndentGuideModel::clear() {
  guides_.clear();
  line_indents_.clear();
}

// ————————————————————————————————————————————————————————————————
// ① IDEA `IndentGuideCalculator.calculate()`
// ————————————————————————————————————————————————————————————————
auto IndentGuideModel::compute_line_indents(const TextView& text, std::uint32_t tab_width)
    -> std::vector<std::int64_t> {
  const std::size_t line_count = text.line_count();
  std::vector<std::int64_t> indents(line_count, 0);
  const std::uint32_t width = tab_width_or_default(tab_width);

  // 逐行：数首部空白；空行/注释行记 **-1**（负数 = 「这是推断出来的」）
  for (std::size_t line = 0; line < line_count; ++line) {
    const auto content = text.line_text(line);
    const std::uint32_t columns = leading_columns(content, width);
    // 该行只有空白，或首个非空白是注释 → 按空行处理
    const bool blank = is_blank(content) || starts_with_comment(content);
    indents[line] = blank ? -1 : static_cast<std::int64_t>(columns);
  }

  // 空行段推断（IDEA 的后半段）
  //
  // 连续空行段用同一个缩进：`min(top, bottom)`；例外见下。
  std::int64_t top_indent = 0;
  std::size_t line = 0;
  while (line < line_count) {
    if (indents[line] >= 0) {
      top_indent = indents[line];
      ++line;
      continue;
    }
    const std::size_t start = line;
    while (line < line_count && indents[line] < 0) {
      ++line;
    }
    const std::int64_t bottom_indent =
        line < line_count ? indents[line] : top_indent;

    std::int64_t indent = std::min(top_indent, bottom_indent);
    if (bottom_indent < top_indent && line < line_count &&
        starts_with_close_brace(text.line_text(line))) {
      // 下方是收块的 `}`：它退回了外层，不代表块内缩进。
      // 用它会算出一条「提前收窄」的线，所以保持上方缩进。
      indent = top_indent;
    }
    for (std::size_t blank_line = start; blank_line < line; ++blank_line) {
      indents[blank_line] = -indent;
    }
    // `line` 已指向下一行的实心行，外层 while 会处理它
  }
  return indents;
}

// ————————————————————————————————————————————————————————————————
// ② 块生成：**括号配对定行范围 + 缩进定列**
//
// ## 为何不只用 IDEA 的 `buildDescriptors`
//
// 它靠“缩进加深”开栈，因此**顶格块（`namespace foo {` 成员不缩进）只能开一次那行就关**
// （每一新行的 `current <= 栈顶` 都成立）。但用户明确要求“顶层也要画线”，
// 而顶层块恰好属于这个情形。
//
// 所以行范围改用**括号配对**（`{` 对 `}`），这是块的真实边界、不依赖缩进；
// 缩进只在第二步用来定“线画在哪列”。两者的职责分开后：
//   · 顶格块：行范围正确（`{` 到 `}`），列 = 0（代码区左边界）；
//   · 普通块：行范围同上，列 = 开口行的缩进（= 段开头）。
void IndentGuideModel::build_descriptors(const TextView& text,
                                         const std::vector<std::int64_t>& indents,
                                         std::uint32_t tab_width) {
  guides_.clear();
  const std::size_t line_count = indents.size();
  if (line_count == 0) {
    return;
  }

  // ## 算法：照搬旧实现（`_legacy/code_editor.cpp.legacy` 的
  //    `rebuild_bracket_guide_pairs`）
  //
  // 旧版是三轮实测打磨出来的，这里的每条规则都对应用户报过的一个现象：
  //
  // ① **一条线 = 一个括号对**，不是每层一条。
  // ② 线的列 = **min(开括列, 闭括列, 块内最小缩进)**，不是「开口行的缩进」。
  //    为何取三者最小：真实代码的缩进不严格按层递增（`namespace` 的内容常顶格、
  //    参数续行又缩进很深），「深度 × 单位」那种假设会全错位。
  // ③ **块内容顶格（min_indent 为 0）→ 整条线不画**：线会落在列 0 压住首字符。
  // ④ **开括行与闭括行都不画**，但块内空行要画（否则线断成两截）。

  struct Open {
    std::size_t line{0};
    std::uint32_t column{0};   // 开括符的视觉列（1 基，与旧实现一致）
  };
  std::vector<Open> stack;
  bool in_block_comment = false;

  // 一个字节宽度占一列（多字节 UTF-8 首字节也算 1 列起点——只用于“这里有没有字”）
  for (std::size_t line = 0; line < line_count; ++line) {
    const auto content = text.line_text(line);
    std::uint32_t column = 1;   // **1 基**：与旧实现的 `open.column + 1` 口径一致
    for (std::size_t at = 0; at < content.size(); ++at) {
      const char ch = content[at];
      const char next = at + 1 < content.size() ? content[at + 1] : '\0';

      if (in_block_comment) {
        if (ch == '*' && next == '/') {
          in_block_comment = false;
          ++at;
          column += 2;
        } else {
          ++column;
        }
        continue;
      }
      if (ch == '/' && next == '/') {
        break;   // 行注释：本行到此为止
      }
      if (ch == '/' && next == '*') {
        in_block_comment = true;
        ++at;
        column += 2;
        continue;
      }
      if (ch == '"' || ch == '\'') {   // 字符串：跳到配对引号
        const char quote = ch;
        ++column;
        ++at;
        while (at < content.size()) {
          if (content[at] == '\\' && at + 1 < content.size()) {
            at += 2;
            column += 2;
            continue;
          }
          if (content[at] == quote) {
            ++column;
            ++at;
            break;
          }
          ++column;
          ++at;
        }
        // 外层 for 会再 ++at；`at` 可能已越过末尾（未闭合的引号），
        // 先退一格——用 `>= 1` 判定避开无符号下溢（`at` 是 size_t）。
        if (at >= 1) {
          --at;
        }
        continue;
      }
      if (ch == '{') {
        stack.push_back(Open{line, column});
        ++column;
        continue;
      }
      if (ch == '}') {
        if (!stack.empty()) {
          const Open open = stack.back();
          stack.pop_back();
          // 开闭括不同行才成块（`{}` 同行没有可画的竖直空间）
          if (line != open.line) {
            // **块内容行的最小缩进**（不含开/闭括行本身）
            // Monaco 的 `minVisibleColumnIndentation + 1` 就是这个。
            std::uint32_t min_indent = 0xFFFF'FFFFU;
            for (std::size_t probe = open.line + 1; probe < line; ++probe) {
              const auto probe_content = text.line_text(probe);
              if (probe_content.empty()) {
                continue;   // 空行不参与最小缩进
              }
              std::uint32_t indent = 0;
              for (const char pc : probe_content) {
                if (pc == ' ') {
                  ++indent;
                } else if (pc == '\t') {
                  const std::uint32_t width = tab_width_or_default(tab_width);
                  indent += width - (indent % width);
                } else {
                  break;
                }
              }
              if (indent < min_indent) {
                min_indent = indent;
              }
            }
            if (min_indent != 0xFFFF'FFFFU) {
              // **三者取最小**（1 基列号）
              const std::uint32_t column_min =
                  std::min({open.column, column, min_indent + 1});
              // **块内容顶格 → 不画**：线会落在列 0 压住首字符
              if (column_min > 1) {
                IndentGuide guide;
                guide.indent_level = column_min - 1;   // 转回 0 基
                guide.start_line = open.line;
                guide.end_line = line;
                guides_.push_back(guide);
              }
            }
          }
        }
        ++column;
        continue;
      }
      ++column;
    }
  }

  std::sort(guides_.begin(), guides_.end(), [](const IndentGuide& lhs, const IndentGuide& rhs) {
    if (lhs.start_line != rhs.start_line) {
      return lhs.start_line < rhs.start_line;
    }
    return lhs.indent_level < rhs.indent_level;
  });
}

void IndentGuideModel::rebuild(const TextView& text, std::uint32_t tab_width) {
  const auto indents = compute_line_indents(text, tab_width);
  line_indents_.clear();
  line_indents_.reserve(indents.size());
  for (const auto value : indents) {
    line_indents_.push_back(static_cast<std::uint32_t>(std::abs(value)));
  }
  build_descriptors(text, indents, tab_width);
}

auto IndentGuideModel::indent_of(std::size_t line) const -> std::uint32_t {
  return line < line_indents_.size() ? line_indents_[line] : 0U;
}

auto IndentGuideModel::deepest_guide_at(std::size_t line) const -> const IndentGuide* {
  const IndentGuide* best = nullptr;
  for (const auto& guide : guides_) {
    if (line < guide.start_line || line > guide.end_line) {
      continue;
    }
    // 最内层 = 缩进最深（`indent_level` 最大）
    if (best == nullptr || guide.indent_level > best->indent_level) {
      best = &guide;
    }
  }
  return best;
}

auto IndentGuideModel::match_bracket_at(const TextView& text, std::size_t caret,
                                        std::uint32_t tab_width) const
    -> std::optional<BracketMatch> {
  const std::string& source = text.text();
  if (source.empty()) {
    return std::nullopt;
  }

  // 光标位置的两个候选：光标**右边**那个字符，或**左边**那个。
  //
  // 为何两个都查（IDEA 的 `BraceMatchingUtil.findMatchingBrace` 同一语义）：
  //   · 光标在 `{` 之前（偏移等于 `{` 的下标）—— 用户刚跳到这里要看配对；
  //   · 光标在 `{` 之后（偏移是 `{` 下标 + 1）—— 刚打完 `{`，最常见的情形。
  // 两者都应该是“这个括号”，否则打完括号看不到高亮。
  const auto is_bracket = [](char ch) -> bool {
    return ch == '(' || ch == ')' || ch == '[' || ch == ']' || ch == '{' || ch == '}';
  };
  const auto matching = [](char open) -> char {
    switch (open) {
      case '(': return ')';
      case '[': return ']';
      case '{': return '}';
      default: return '\0';
    }
  };
  const auto is_open = [](char ch) -> bool {
    return ch == '(' || ch == '[' || ch == '{';
  };

  std::size_t probe = source.size();   // 光标所对的括号偏移
  if (caret < source.size() && is_bracket(source[caret])) {
    probe = caret;
  } else if (caret > 0 && is_bracket(source[caret - 1])) {
    probe = caret - 1;
  }
  if (probe >= source.size()) {
    return std::nullopt;
  }

  const char ch = source[probe];
  const bool forward = is_open(ch);
  const char target = forward ? matching(ch) : ch;

  // 双向扫描：向前找配对，向后找配对。
  //
  // 必须**跳过字符串与注释**：`"{"` 里的括号不参与配对，否则
  // `f("(")` 这种代码会配到字符串里去（IDEA 用词法器判 token 类型，
  // 这里用轻量扫描做同一件事）。
  std::size_t mate = source.size();
  if (forward) {
    int depth = 0;
    for (std::size_t i = probe; i < source.size(); ++i) {
      if (!bracket_is_code(source, i)) {
        continue;
      }
      const char c = source[i];
      if (c == ch) {
        ++depth;
      } else if (c == target) {
        --depth;
        if (depth == 0) {
          mate = i;
          break;
        }
      }
    }
  } else {
    int depth = 0;
    for (std::size_t i = probe + 1; i-- > 0;) {
      if (!bracket_is_code(source, i)) {
        continue;
      }
      const char c = source[i];
      if (c == ch) {
        ++depth;
      } else if (matching(c) == ch) {
        --depth;
        if (depth == 0) {
          mate = i;
          break;
        }
      }
    }
  }
  if (mate >= source.size()) {
    return std::nullopt;
  }

  BracketMatch match;
  match.open_offset = forward ? probe : mate;
  match.close_offset = forward ? mate : probe;

  // 算行号与列（列按 tab 制表位）
  const auto locate = [&text, tab_width](std::size_t offset, std::size_t& line,
                                         std::uint32_t& column) {
    line = text.line_of_offset(offset);
    const std::size_t begin = text.line_begin(line);
    const auto content = text.line_text(line);
    const std::uint32_t width = tab_width > 0 ? tab_width : 4;
    column = 0;
    for (std::size_t i = 0; i + begin < offset && i < content.size(); ++i) {
      if (content[i] == '\t') {
        column = (column / width + 1) * width;
      } else {
        ++column;
      }
    }
  };
  locate(match.open_offset, match.open_line, match.open_column);
  locate(match.close_offset, match.close_line, match.close_column);
  return match;
}

}  // namespace st::ui
