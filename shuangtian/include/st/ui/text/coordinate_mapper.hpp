#pragma once

/// **坐标映射（`CoordinateMapper`）**——四种坐标互转的**唯一实现**。
///
/// ## 为什么要有这一层
///
/// 重写前，编辑器里「某个字节偏移在屏幕的哪里」「鼠标点在哪一行哪个字」
/// 各有一份实现（`x_for_index` / `index_at_point` / `caret_screen_rect` /
/// `line_y`…），每份都自己做「行号 × 行高 + 列宽」的推导。后果是：
/// 加软换行、改行高、改内边距时，必然有一两处漏改——症状是"光标位置对但选区错"
/// 或"点击命中了上一行"这类难以归因的偏差。
///
/// ## 四个坐标系（混一次就全错）
///
/// | 坐标 | 单位 | 谁用 |
/// |---|---|---|
/// | **offset** | 字节（UTF-8，落在码点边界） | 文本模型、撤销、查找 |
/// | **logical** | (逻辑行, 码点列) | 语法高亮、行属性、诊断 |
/// | **visual** | (视觉行, 码点列) | 软换行后的绘制、光标、命中 |
/// | **point** | 像素（内容坐标，未减滚动） | 鼠标事件、绘制 |
///
/// 换算只在本类里做。**不要**让调用方自己 `line * line_height`——
/// 软换行、折叠、行高差异都会让那条公式失真。
///
/// ## 与 `LayoutEngine` 的分工
///
/// `LayoutEngine` 负责「逻辑行 → 视觉行」与「视觉行 → Y」；
/// 本类负责「行内字节位置 → 像素 X」以及把它们组合成四坐标互转。
/// 行内 X 需要逐字符量宽（等宽字体可直接用 `char_width` 乘列数）。

#include <cstddef>
#include <optional>

#include "st/math/geometry.hpp"

namespace st::ui {

class LayoutEngine;
class TextView;

/// 逻辑位置：行 + 行内**码点**列（不是字节列）。
///
/// 为什么是码点列而不是字节列：语法高亮、诊断区间都以"第几个字符"表达
/// （LSP 也是这个口径）；字节列在含中文时与视觉列差 3 倍。
struct LogicalPosition {
  std::size_t line{0};    ///< 0 基
  std::size_t column{0};  ///< 码点列（0 基）
  [[nodiscard]] auto operator==(const LogicalPosition& other) const -> bool = default;
};

/// 视觉位置：视觉行 + 行内码点列。
struct VisualPosition {
  std::size_t line{0};    ///< 视觉行（0 基）
  std::size_t column{0};  ///< 码点列（0 基）
  [[nodiscard]] auto operator==(const VisualPosition& other) const -> bool = default;
};

/// 四种坐标互转。
///
/// 无状态：每次都从 `TextView` + `LayoutEngine` 现算（它们各自有缓存）。
/// 因此不存在"映射表过期"这一整类缺陷。
class CoordinateMapper {
 public:
  CoordinateMapper(const TextView* text, const LayoutEngine* layout);
  ~CoordinateMapper();

  CoordinateMapper(const CoordinateMapper&) = delete;
  auto operator=(const CoordinateMapper&) -> CoordinateMapper& = delete;
  CoordinateMapper(CoordinateMapper&&) noexcept;
  auto operator=(CoordinateMapper&&) noexcept -> CoordinateMapper&;

  // ———————————————— offset ↔ logical ————————————————

  /// 字节偏移 → 逻辑位置。偏移被夹到 `[0, size]` 并退到码点边界。
  [[nodiscard]] auto offset_to_logical(std::size_t offset) const -> LogicalPosition;
  /// 逻辑位置 → 字节偏移。行/列越界时夹取。
  [[nodiscard]] auto logical_to_offset(LogicalPosition pos) const -> std::size_t;

  // ———————————————— logical ↔ visual ————————————————

  /// 逻辑位置 → 视觉位置（软换行后，同一逻辑行的不同列会落在不同视觉行）。
  [[nodiscard]] auto logical_to_visual(LogicalPosition pos) const -> VisualPosition;
  /// 视觉位置 → 逻辑位置。
  [[nodiscard]] auto visual_to_logical(VisualPosition pos) const -> LogicalPosition;

  // ———————————————— offset ↔ point ————————————————

  /// 字节偏移 → 像素点（**内容坐标**：未减滚动，原点为内容左上角）。
  ///
  /// 返回的点在字符**左缘**、行盒**顶部**——调用方要画光标就自己加
  /// `glyph_top` 之类的行内偏移（见 `layout_line`）。
  [[nodiscard]] auto offset_to_point(std::size_t offset) const -> math::Point;
  /// 像素点 → 字节偏移（命中测试）。点的列位置取**最近**的码点边界
  /// （点在一个字符的中间偏右时就归到它后面那个边界）。
  [[nodiscard]] auto point_to_offset(math::Point point) const -> std::size_t;

  // ———————————————— 便捷 ————————————————

  /// 某视觉行的顶 Y（内容坐标）。
  [[nodiscard]] auto visual_row_y(std::size_t visual_line) const -> float;
  /// 某逻辑行的首条视觉行顶 Y（内容坐标）。
  [[nodiscard]] auto logical_line_y(std::size_t logical_line) const -> float;
  /// 某个 Y（内容坐标）落在哪条视觉行。
  [[nodiscard]] auto y_to_visual_row(float y) const -> std::size_t;
  /// 某个 X（内容坐标）落在某视觉行内的哪一列（码点列，夹取到行尾）。
  [[nodiscard]] auto x_to_column(std::size_t visual_line, float x) const -> std::size_t;
  /// 某视觉行第 `column` 列的 X（内容坐标）。
  [[nodiscard]] auto column_to_x(std::size_t visual_line, std::size_t column) const -> float;

  /// 一行的字节区间（视觉行）——软换行后一条逻辑行有多段。
  [[nodiscard]] auto visual_row_span(std::size_t visual_line) const
      -> std::pair<std::size_t, std::size_t>;

 private:
  const TextView* text_{nullptr};
  const LayoutEngine* layout_{nullptr};
};

}  // namespace st::ui
