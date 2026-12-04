/// 高亮 token **重叠/乱序**时，逐段绘制不能错位。
///
/// ## 缺陷形态（用户报「高亮错位」，2026-12-04）
///
/// 截图里一行显示成「代码 + 同一段代码 + 注释」，后半段整体右移——
/// 看起来像**重复绘制**。
///
/// 根因在 `paint_content` 的 token → 色块分段：
///
/// ```cpp
/// std::size_t consumed = 0;
/// for (const auto& token : tokens) {
///   const std::size_t token_begin = std::min(token.begin, row.size());
///   if (token_begin > consumed) push(consumed, token_begin, plain);
///   push(token_begin, token_end, color);     // ← token_begin 可能 < consumed
///   consumed = token_end;                    // ← consumed 被**回退**
/// }
/// ```
///
/// 而 `pen` 是**逐段累加**的（`pen += measure_width(slice)`）。一旦某段起点早于
/// 已消费位置，`consumed` 回退、`pen` 却继续往前走 ⇒ 该段被画在右边，且
/// 它覆盖的字符**又画了一遍**。
///
/// 重叠不是理论可能：`highlight_lines` 对跨行结构（块注释/多行串）做
/// `slice_begin = max(token.begin, begin)` 夹取，同一行的 token 列表里
/// 完全可以出现「覆盖整段的大 token + 行内细 token」并存。
///
/// ## 判据（这条用例钉的语义）
///
/// 分段序列必须**严格单调不重叠**：`seg[i].end <= seg[i+1].begin`，且首段从 0 起、
/// 末段到行尾——只有这样 `pen` 的累加才等于「画到第几个字符」。

#include <format>
#include <string>
#include <vector>

#include "st/test/test.hpp"
#include "st/text/highlight.hpp"

namespace {

struct Segment {
  std::size_t begin{0};
  std::size_t end{0};
  st::text::TokenKind kind{st::text::TokenKind::Plain};
};

/// **与 `CodeEditor::paint_content` 里的分段算法同一份语义**（改那边时这里要跟）。
///
/// 抽出成函数是为了能脱离渲染器验证：这条缺陷的属性面（token 范围）全对，
/// 只有「分段序列」错了——所以判据必须落在分段上，不能落在 token 上。
auto build_segments(const std::vector<st::text::Token>& tokens, std::size_t row_size)
    -> std::vector<Segment> {
  std::vector<Segment> segments;
  const auto push = [&](std::size_t seg_begin, std::size_t seg_end, st::text::TokenKind kind) {
    if (seg_end <= seg_begin) return;
    // **只有同色才合并**（不同色边界必须留段，否则 token 着色就没了）。
    if (!segments.empty() && segments.back().kind == kind && segments.back().end == seg_begin) {
      segments.back().end = seg_end;
      return;
    }
    segments.push_back(Segment{seg_begin, seg_end, kind});
  };
  std::size_t consumed = 0;
  for (const auto& token : tokens) {
    const std::size_t token_begin = std::max(consumed, std::min(token.begin, row_size));
    if (token_begin > consumed) push(consumed, token_begin, st::text::TokenKind::Plain);
    const std::size_t token_end = std::min(token.end, row_size);
    if (token_end <= token_begin) continue;
    push(token_begin, token_end, token.kind);
    consumed = token_end;
  }
  if (consumed < row_size) push(consumed, row_size, st::text::TokenKind::Plain);
  return segments;
}

}  // namespace

ST_TEST(code_editor_tokens_overlapping_must_not_replay_text) {
  // 一行 30 字符，token 列表里放一个**覆盖整段**的（模拟跨行块注释的夹取结果），
  // 后面再跟行内细 token —— 后者起点早于 `consumed`，旧算法会重复绘制。
  constexpr std::size_t kRow = 30U;
  std::vector<st::text::Token> tokens{
      st::text::Token{st::text::TokenKind::Comment, 0, 12},    // 大段注释
      st::text::Token{st::text::TokenKind::Keyword, 4, 8},     // ← 与大段**重叠**
      st::text::Token{st::text::TokenKind::Number, 20, 25},
  };

  const auto segments = build_segments(tokens, kRow);

  ST_CHECK(!segments.empty());
  // 首段从 0 起、末段到行尾：整行必须被完整覆盖，不重不漏。
  ST_CHECK_EQ(segments.front().begin, std::size_t{0});
  ST_CHECK_EQ(segments.back().end, kRow);
  // 严格单调不重叠 —— 这正是缺陷的判据（旧算法在这里 `end > next.begin`）。
  for (std::size_t i = 1; i < segments.size(); ++i) {
    ST_CHECK(segments[i].begin >= segments[i - 1].end);
  }
}

ST_TEST(code_editor_tokens_out_of_range_are_clamped) {
  // token 越出行长（解析器给出超长区间）时，只能截到行尾，不能把 `pen` 推出界。
  constexpr std::size_t kRow = 10U;
  std::vector<st::text::Token> tokens{
      st::text::Token{st::text::TokenKind::Keyword, 2, 999},   // 远超行尾
      st::text::Token{st::text::TokenKind::Plain, 0, 3},       // 起点更早（乱序）
  };

  const auto segments = build_segments(tokens, kRow);
  ST_CHECK_EQ(segments.front().begin, std::size_t{0});
  ST_CHECK_EQ(segments.back().end, kRow);
  for (std::size_t i = 1; i < segments.size(); ++i) {
    ST_CHECK(segments[i].begin >= segments[i - 1].end);
  }
}

ST_TEST(code_editor_tokens_normal_case_merges_adjacent) {
  // 正常递增、相邻同色：应合并成尽量少的段（这是 40000 行文件 107ms/帧的优化点，
  // 不能被上面的重叠防护顺手退化成「每 token 一段」）。
  constexpr std::size_t kRow = 12U;
  std::vector<st::text::Token> tokens{
      st::text::Token{st::text::TokenKind::Keyword, 0, 2},
      st::text::Token{st::text::TokenKind::Keyword, 2, 4},   // 紧邻
      st::text::Token{st::text::TokenKind::Number, 5, 8},
  };
  const auto segments = build_segments(tokens, kRow);
  // 0-4（两个 Keyword 紧邻合并）、4-5（token 间隙 → plain）、5-8（Number）、
  // 8-12（行尾 plain） → 4 段。**间隙必须是独立段**：否则"没有 token 的地方"
  // 会被相邻 token 的颜色吞掉。
  ST_CHECK_EQ(segments.size(), std::size_t{4});
  ST_CHECK_EQ(segments[0].begin, std::size_t{0});
  ST_CHECK_EQ(segments[0].end, std::size_t{4});
  ST_CHECK_EQ(segments[1].end, std::size_t{5});
  ST_CHECK_EQ(segments.back().end, kRow);
}
