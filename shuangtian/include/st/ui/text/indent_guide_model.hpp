// 缩进参考线：数据层（**严格移植 IDEA** 的 `IndentGuideCalculator.calculate`
// 与 `IndentGuides.buildDescriptors`）。
//
// ## 一条线 = 一个缩进块（不是「每列一条」）
//
// 「每列都画」是这类组件最容易犯的错：缩进 4 的块会在列 4、8、12… 各出一条，
// 而只有列 4 是块边界，其余列是块**内部内容**的起始位置——线画在那里正好压在
// `g()`、`total += i;` 的第一个字上。
//
// IDEA 的模型：一个 `IndentGuideDescriptor{indentLevel, startLine, endLine}` 就是
// **一条线**，画在 `indentLevel` 列，覆盖 `[startLine, endLine)` 这些行。
//
// ## 三层（对应 IDEA 的三个类）
//
// ① `calculate()` → `lineIndents`：每行缩进列数；
//    **空行/注释行记为负值**，绝对值是从上下文推断的缩进。
// ② `buildDescriptors()` → 栈算法把「缩进加深的区间」配对成块。
// ③ `IndentGuidePainter` → 按块画一条竖线（在 `code_editor.cpp` 里）。
//
// ## 为何 ① 要用「负值」这个技巧
//
// 空行自己没有缩进，但它的线必须与前后的内容连成一条。IDEA 的做法是把空行的
// 「缩进」记成负数——绝对值 = 从上下文推断的值，负号只是标记「这是推断出来的」。
// 这样 ② 的算法完全不必特判空行。

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "st/ui/text/text_view.hpp"

namespace st::ui {

/// 一个缩进块 = 一条缩进参考线（IDEA 的 `IndentGuideDescriptor`）。
struct IndentGuide {
  /// 线的列（0 基视觉列）。这就是块内容的缩进列。
  std::uint32_t indent_level{0};
  /// 块的开口行（0 基，含）。通常是 `{` 所在行。
  std::size_t start_line{0};
  /// 块的结束行（0 基，**不含**）。通常是 `}` 所在行。
  std::size_t end_line{0};

  [[nodiscard]] auto operator==(const IndentGuide& rhs) const noexcept -> bool = default;
};

/// 缩进参考线模型（一份文本算一次；纯语义，与折行/视口/滚动无关）。
class IndentGuideModel {
 public:
  /// 重算。`tab_width` 必须与绘制用的 tab 宽度一致。
  void rebuild(const TextView& text, std::uint32_t tab_width);

  void clear();

  /// 全部块（按开口行升序）。
  [[nodiscard]] auto guides() const noexcept -> const std::vector<IndentGuide>& { return guides_; }

  [[nodiscard]] auto empty() const noexcept -> bool { return guides_.empty(); }

  /// 每行的缩进列数（绝对值；空行/注释行是按上下文**推断**的）。
  [[nodiscard]] auto line_indents() const noexcept -> const std::vector<std::uint32_t>& {
    return line_indents_;
  }

  [[nodiscard]] auto indent_of(std::size_t line) const -> std::uint32_t;

  /// 某行属于的**最内层**块（用于「当前作用域高亮」，IDEA 的 `getCaretIndentGuide`）。
  [[nodiscard]] auto deepest_guide_at(std::size_t line) const -> const IndentGuide*;

  /// 光标位置的**配对括号**（IDEA 的 `BraceMatchingUtil` + `HighlightBraceUsages`）。
  ///
  /// 输入：光标字节偏移与全文（需要文本才能双向查找）。
  /// 返回：两层结果——`first` 是光标紧邻的括号，`second` 是它的配对括号。
  /// 光标不在括号上（或找不到配对）时返回 `std::nullopt`。
  struct BracketMatch {
    std::size_t open_offset{0};    ///< 开括号字节偏移
    std::size_t close_offset{0};   ///< 闭括号字节偏移
    std::size_t open_line{0};
    std::size_t close_line{0};
    std::uint32_t open_column{0};   ///< 0 基视觉列
    std::uint32_t close_column{0};
  };
  [[nodiscard]] auto match_bracket_at(const TextView& text, std::size_t caret,
                                      std::uint32_t tab_width) const
      -> std::optional<BracketMatch>;

 private:
  /// ① IDEA `IndentGuideCalculator.calculate()`：每行缩进（**空行/注释行为负值**）。
  [[nodiscard]] static auto compute_line_indents(const TextView& text, std::uint32_t tab_width)
      -> std::vector<std::int64_t>;

  /// ② 块生成：括号配对定**行范围与列**（照搬旧实现的三者取最小）。
  void build_descriptors(const TextView& text, const std::vector<std::int64_t>& indents,
                         std::uint32_t tab_width);

  std::vector<IndentGuide> guides_;
  std::vector<std::uint32_t> line_indents_;
};

}  // namespace st::ui
