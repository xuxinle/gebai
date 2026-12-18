#pragma once

/// **排版引擎（`LayoutEngine`）**——「逻辑行 → 视觉行」以及「视觉行 → 像素 Y」的**唯一实现**。
///
/// ## 为什么要有这一层
///
/// 重写前 `CodeEditor` 没有软换行能力（代码一律不折行），而「一行有多高 / 第 5 行
/// 的 y 是多少 / 可见区第一行是第几行」这类换算散落在 `paint_content`（1097 行）
/// 与若干私有函数里，各算一套。于是任何改动都要在几处同步修改。
///
/// IntelliJ IDEA 的分法（`platform/platform-impl/src/com/intellij/openapi/editor/impl/`）：
///
/// | 类 | 职责 | 行数 |
/// |---|---|---|
/// | `SoftWrap` | 只存「断点在哪 + 缩进几列」 | 接口，2 个方法 |
/// | `SoftWrapsStorage` | 按 offset 排序存断点 | 193 |
/// | `WrapElementIterator` | 按原子元素推进算视觉行 | 239 |
/// | `SoftWrapApplianceManager` | 增量重算 | 643 |
/// | `EditorCoordinateMapper` | 视觉行 ↔ Y 的换算（二分） | 846 |
///
/// **关键认知：视觉行不持久存储。** 只存断点列表（它比视觉行稳定得多——
/// 改一行文字通常只影响那一行的断点），视觉行按需算出来。
///
/// ## 默认行为：不折行
///
/// `WrapMode::None` 时 `visual_row_count() == line_count()`，每条视觉行 = 一条逻辑行。
/// 这是**有意保持**的：软换行是新能力，默认关闭，观感与重写前完全一致。
///
/// ## 行高
///
/// 支持逐行不同的行高（将来的 CBS / 大字号标题）。用**前缀和 + 二分**定位
/// （IDEA 的 `LineRooms` 思路），不是逐行累加——否则滚动到 10 万行末尾要遍历 10 万次。

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string_view>
#include <vector>

#include "st/math/geometry.hpp"
#include "st/ui/text/text_view.hpp"

namespace st::ui {

class TextPort;

/// 换行模式。
enum class WrapMode : std::uint8_t {
  None = 0,  ///< 不折行（默认；水平滚动）
  Char,      ///< 按字符折（任何位置）
  Word,      ///< 按词折（空格 / CJK 之间）
};

/// 一个软换行断点。
///
/// 照 IDEA 的 `SoftWrap`：**只有两件事**——断点位置与它之后首段的缩进。
/// 不存"这是第几个视觉行"（那是算出来的）。
struct SoftWrapPoint {
  std::size_t offset{0};         ///< 断点字节偏移（新视觉行从这里开始）
  float indent_columns{0.0f};    ///< 该视觉行首的相对缩进列数
  [[nodiscard]] auto operator==(const SoftWrapPoint& other) const -> bool = default;
};

/// 一条视觉行。
struct VisualRow {
  std::size_t logical_line{0};   ///< 所属逻辑行（0 基）
  std::size_t wrap_index{0};     ///< 该逻辑行内的第几段（0 = 首段）
  std::size_t begin{0};          ///< 本视觉行的字节起始（绝对偏移）
  std::size_t end{0};            ///< 本视觉行的字节结束（绝对偏移，不含换行）
  float y{0.0f};                 ///< 行盒顶 Y（相对内容原点，未加滚动）
  float height{0.0f};            ///< 行盒高
  float indent{0.0f};            ///< 本段左侧缩进（像素）
};

/// 排版引擎。
///
/// 生命周期里持有：断点列表（按逻辑行索引）+ 行高表（前缀和）。
/// **不持有** `TextView`——文本通过查询时传入，或订阅 `TextView::on_change` 增量更新。
class LayoutEngine {
 public:
  LayoutEngine();
  ~LayoutEngine();
  LayoutEngine(const LayoutEngine&) = delete;
  auto operator=(const LayoutEngine&) -> LayoutEngine& = delete;
  LayoutEngine(LayoutEngine&&) noexcept;
  auto operator=(LayoutEngine&&) noexcept -> LayoutEngine&;

  // ———————————————————————— 配置 ————————————————————————

  void set_wrap_mode(WrapMode mode);
  [[nodiscard]] auto wrap_mode() const noexcept -> WrapMode { return wrap_mode_; }
  /// 可用宽度（= 视口宽 − 行号槽宽 − 滚动条宽 − 内边距）。`<= 0` 视为不折行。
  void set_viewport_width(float width);
  [[nodiscard]] auto viewport_width() const noexcept -> float { return viewport_width_; }
  /// 字号（影响行高与字符宽）。
  void set_font_size(float size);
  [[nodiscard]] auto font_size() const noexcept -> float { return font_size_; }
  /// 字符宽测量：默认用 `measure_width(kInkReferenceSample, ...) / 样本长度`。
  /// 显式传入时为自定义（等宽字体场景直接给固定值更快）。
  void set_char_width_override(float width);
  /// 文本层（量宽用）。必须比本对象活得更久。
  void set_text_port(const TextPort* port);
  /// 当前文本层（可能为空：纯数据测试不设端口）。
  ///
  /// 暴露它是为了让 `CoordinateMapper` 用**同一把量尺**算 X：
  /// 光标/选区/查找高亮的 X 必须是 `measure_width(前缀文本)`，
  /// 而不是「列数 × char_width」——后者对中文（宽字符实际画宽
  /// 不足 2 格）会累积偏移，实测 `ab中文cd` 行尾光标偏 ~14px。
  [[nodiscard]] auto text_port() const noexcept -> const TextPort* { return port_; }
  /// 行间距倍数（1.0 = 默认）。
  void set_line_spacing(float spacing);
  /// 折叠区间（可选的额外能力：折叠掉的行不产生视觉行）。
  void set_folded_lines(const std::vector<char>* folded);

  // ———————————————————————— 内容 ————————————————————————

  /// 全文变化（重算全部断点）。`text` 必须与 `TextView::text()` 一致。
  void rebuild(const TextView& text);
  /// 增量更新（从变更点所在视觉行起重算）。比 `rebuild` 快，但结果必须与它一致。
  void on_change(const TextView& text, const TextView::Change& change);

  // ———————————————————————— 查询 ————————————————————————

  /// 视觉行总数。
  [[nodiscard]] auto visual_row_count() const noexcept -> std::size_t { return row_count_; }
  /// 取第 `index` 条视觉行（0 基）。越界返回空行。
  [[nodiscard]] auto row(std::size_t index) const -> VisualRow;
  /// 某逻辑行有多少条视觉行（不折行时恒为 1）。
  [[nodiscard]] auto row_count_of_line(std::size_t logical_line) const -> std::size_t;
  /// 某逻辑行的第 `wrap_index` 条视觉行在全局的序号。
  [[nodiscard]] auto row_index_of(std::size_t logical_line, std::size_t wrap_index = 0) const
      -> std::size_t;
  /// 某逻辑行的全部断点（升序）。
  [[nodiscard]] auto wraps_of_line(std::size_t logical_line) const
      -> const std::vector<SoftWrapPoint>&;
  /// 某字节偏移所在的视觉行序号。
  [[nodiscard]] auto row_index_of_offset(std::size_t offset) const -> std::size_t;

  /// 第 `index` 条视觉行的行盒顶 Y（相对内容原点）。
  [[nodiscard]] auto row_y(std::size_t index) const -> float;
  /// 某个 Y 落在哪条视觉行（二分；行高可不同）。
  [[nodiscard]] auto row_at_y(float y) const -> std::size_t;
  /// 内容总高。
  [[nodiscard]] auto content_height() const -> float;
  /// **最宽视觉行的宽度**（不折行时用于算水平滚动范围）。
  ///
  /// 为何要外部设：本层不持文本（只看断点），算不出每行多宽。
  /// 调用方（`CodeEditor`）在重建几何时根据自己的文本算好传进来。
  void set_content_width(float width) { content_width_ = width; }
  [[nodiscard]] auto content_width() const -> float {
    if (wrap_mode_ != WrapMode::None) {
      return viewport_width_;  // 折行后内容不超视口
    }
    return content_width_;
  }

  /// 行高（`set_font_size` / `set_line_spacing` 决定）。
  [[nodiscard]] auto line_height() const noexcept -> float { return line_height_; }
  /// 单字符宽（等宽字体）。
  [[nodiscard]] auto char_width() const noexcept -> float { return char_width_; }

  // ———————————————————————— 自检 ————————————————————————

  /// 校验不变式（测试用）：返回第一条违规；空串 = 通过。
  ///
  /// 检查：视觉行序号连续、每行 `begin <= end`、Y 单调递增、行数与逻辑行数自洽。
  [[nodiscard]] auto verify() const -> std::string;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;

  WrapMode wrap_mode_{WrapMode::None};
  float viewport_width_{0.0f};
  float font_size_{14.0f};
  float line_spacing_{1.0f};
  float line_height_{18.0f};
  float char_width_{8.0f};
  float char_width_override_{0.0f};
  const TextPort* port_{nullptr};
  const std::vector<char>* folded_{nullptr};

  /// `rows_[line]` = 该逻辑行的断点列表（不含行首那一段，只存断点）。
  /// 空 vector = 不折行（最常见）。
  std::vector<std::vector<SoftWrapPoint>> wraps_{};
  /// `row_prefix_[line]` = 该逻辑行之前有多少条视觉行（前缀和，用于 O(1) 定位）。
  std::vector<std::size_t> row_prefix_{};
  /// `y_prefix_[line]` = 该逻辑行之前的累计高度（前缀和，用于 O(log n) 或 O(1) 定位 Y）。
  std::vector<float> y_prefix_{};
  std::size_t row_count_{1};
  float content_height_{0.0f};
  float content_width_{0.0f};

  void recompute_metrics();
  void wrap_line(const TextView& text, std::size_t line);
  void rebuild_prefixes();
};

}  // namespace st::ui
