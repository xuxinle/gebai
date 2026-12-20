#pragma once

/// **行号槽（`Gutter`）**——编辑器左侧那一列的**声明式装配**。
///
/// ## 为什么要有这一层
///
/// 重写前，行号、行内动作箭头、诊断坏标、git 改动条全都揉在 `CodeEditor` 里：
/// `gutter` 相关代码散布 **cpp 139 处 / hpp 41 处**，宽度算法、命中判定、绘制
/// 各写一遍，还靠 `mutable` 成员缓存"上一帧算出的按钮矩形"给 `cursor_at` 用
/// （因为指针查询拿不到 `RenderContext`）。加一类新标记就要动 4 个地方。
///
/// IntelliJ IDEA 的分法（`platform/platform-impl/src/com/intellij/openapi/editor/
/// impl/EditorGutterLayout.java:61-101`）：
///
/// ```java
/// static final class GutterArea {
///     private final String id;                          // "Line numbers" / "Annotations" / ...
///     private final Supplier<Integer> widthFunc;        // 宽度按需算
///     private EditorMouseEventArea mouseEventAreaType;  // 命中归哪个语义区
///     private Supplier<Boolean> showIfFunc;             // 显示条件
/// }
/// ```
///
/// 布局就是**声明式装配一个 `List<GutterArea>`**；绘制按区拆成独立方法
/// （`paintLineNumbers` / `paintAnnotations` / `paintLineMarkers` / `paintIcons`）。
///
/// ## 设计要点
///
/// * **列自己算宽度**（`width` 回调）：行号列的宽度取决于最大行号位数，
///   它是数据相关的，不能写死，也不该由编辑器统一算。
/// * **列自己判定命中**（`hit_test`）：谁画的谁认，不需要一个中心化的
///   "按钮矩形缓存"（重写前那个 `mutable math::Rect gutter_action_rect_` 就是缺这一层）。
/// * **可以不加**：没有诊断就不装诊断列，宽度自然是 0，不占位置。

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "st/math/geometry.hpp"
#include "st/ui/core/element.hpp"

namespace st::ui {

class CoordinateMapper;
class LayoutEngine;
class LineStore;
class TextView;

/// 行号槽里的一列。
///
/// 每个回调都是**可选**的：只给 `width` 就是纯占位；给 `paint` 就会画。
struct GutterArea {
  /// 稳定标识（`"line_numbers"` / `"git_bar"` / `"diagnostics"` / `"fold"` …）。
  /// 用于 `remove()` 与调试输出；不参与绘制顺序（顺序由 `add` 的次序决定）。
  std::string id{};

  /// 本列宽度（逻辑像素）。**按需调用**：绘制与布局时各算一次，所以实现要便宜。
  /// 返回 0 = 本列当前不占位置（等价于隐藏）。
  std::function<float()> width{};

  /// 是否显示。省略 = 始终显示（只要 `width > 0`）。
  std::function<bool()> show_if{};

  /// 画一列。参数：
  /// * `context` —— 渲染上下文（主题/字体/时间）
  /// * `canvas`  —— 目标表面
  /// * `rect`    —— **本列的矩形**（由 `Gutter` 算好，垂直覆盖整个槽）
  /// * `first_visual_row` / `last_visual_row` —— 可见视觉行区间（含端点，已夹取）
  ///
  /// 列自己按 `LayoutEngine` 的分行结果去画每一行——`Gutter` 不替它拆行，
  /// 因为有的列是逐行画（行号），有的是跨行画（git 改动条、折叠块）。
  std::function<void(const RenderContext& context, raster::Surface& canvas,
                     const math::Rect& rect, std::size_t first_visual_row,
                     std::size_t last_visual_row)>
      paint{};

  /// 命中测试：给定相对本列左缘的 x 与视觉行，返回是否消费这次点击。
  /// 省略 = 本列不接收点击（点击穿透到编辑器）。
  std::function<bool(float local_x, std::size_t visual_row)> hit_test{};

  /// 鼠标悬停在本列上时的光标形状提示（`"pointer"` / `"help"` / 空 = 默认）。
  /// 供宿主查询；`Gutter` 自己不设光标。
  std::function<std::string(std::size_t visual_row)> cursor_hint{};
};

/// 行号槽。
///
/// 使用顺序：`add()` 若干列 → `arrange()` 算总宽 → `paint()` 画 → `hit_test()` 判定。
/// 列的顺序就是**从左到右**的视觉顺序（与 IDEA 一致：行号在最左，图标在中间，
/// 折叠三角最右）。
class Gutter {
 public:
  Gutter();
  ~Gutter();

  Gutter(const Gutter&) = delete;
  auto operator=(const Gutter&) -> Gutter& = delete;
  Gutter(Gutter&&) noexcept;
  auto operator=(Gutter&&) noexcept -> Gutter&;

  // ———————————————————————— 装配 ————————————————————————

  /// 追加一列（在最右）。
  void add(GutterArea area);
  /// 按 id 移除。返回是否找到。
  auto remove(std::string_view id) -> bool;
  /// 清空全部列。
  void clear();
  /// 按 id 取列（改回调用；返回 nullptr = 没有）。
  [[nodiscard]] auto find(std::string_view id) -> GutterArea*;
  [[nodiscard]] auto area_count() const noexcept -> std::size_t { return areas_.size(); }

  // ———————————————————————— 几何 ————————————————————————

  /// ## 反向排布（列从**右往左**摆）
  ///
  /// 差异视图的两栏各自贴中缝：左栏的槽在编辑器右边，它的内容要**紧贴右边**，
  /// 也就是列序倒过来（行号在最内侧 = 最右，动作列在它外侧）。
  ///
  /// 为何不在 `DiffView` 层手工拼 x：列的位置、命中、绘制三处都按同一套
  /// 递增规则算（`area_x` / `area_at` / `paint` / `hit_test`）。在外面绕过去
  /// 就等于把这套规则复制一遍，四处迟早不一致（"画在这儿、点在那儿"）。
  ///
  /// 实现上只改**遍历方向**：反向时先算出总宽，再从右缘往左累减。
  void set_reverse(bool value) noexcept { reverse_ = value; }
  [[nodiscard]] auto reverse() const noexcept -> bool { return reverse_; }

  /// 总宽（只计 `show_if` 通过且 `width > 0` 的列）。
  [[nodiscard]] auto total_width() const -> float;
  /// 某列在本槽内的左缘 X。找不到返回 `total_width()`。
  [[nodiscard]] auto area_x(std::string_view id) const -> float;
  /// 某列的实际宽度（0 = 不显示）。
  [[nodiscard]] auto area_width(std::string_view id) const -> float;
  /// 按 X 找列。返回 nullptr = 落在空白上。
  [[nodiscard]] auto area_at(float x) const -> const GutterArea*;

  // ———————————————————————— 绘制与命中 ————————————————————————

  /// 画整个槽（按列从左到右）。
  void paint(const RenderContext& context, raster::Surface& canvas, const math::Rect& rect,
             std::size_t first_visual_row, std::size_t last_visual_row) const;

  /// 命中测试。`x` 相对槽左缘；`row` 是视觉行。
  /// 返回 `true` = 某列消费了这次点击（宿主不应再交给编辑器）。
  auto hit_test(float x, std::size_t visual_row) const -> bool;

  /// 悬停光标提示（空串 = 默认箭头）。
  [[nodiscard]] auto cursor_hint(float x, std::size_t visual_row) const -> std::string;

  // ———————————————————————— 内置列 ————————————————————————

  /// 装一个行号列。
  ///
  /// 行号来自 `LineStore::display_number(line)`（`kNoLineNumber` 不画），
  /// 这使差异视图能把"对侧的行号"显示在这一侧，而**不需要**往文本里塞填充行。
  ///
  /// `store` / `layout` 必须比本 `Gutter` 活得久。
  /// `visible` 给定行号列的显示开关（省略 = 始终显示）。
  void install_line_numbers(const TextView* text, const LineStore* store,
                            const LayoutEngine* layout,
                            std::function<bool()> visible = {});
  /// 装一个 git 改动条（读 `LineMarkData::gutter_bar_color`）。
  void install_change_bars(const LineStore* store, const LayoutEngine* layout);

  /// 装一个**行内动作列**（如差异视图的接受/还原箭头）。
  ///
  /// `glyph` 给定行号（1 起）返回符号（空串 = 不显示）；`activated` 是点击回调。
  ///
  /// 命中判据**不读上一帧画出的矩形**（重写前踩过：那个矩形是上一帧写的，
  /// 而点击可能发生在没画箭头的帧上 —— 于是"看得见箭头、点不动"）。
  /// 这里按**当前列几何现算**：只要落在本列内就交给回调判可不可以接受。
  void install_line_action(const LineStore* store, const LayoutEngine* layout,
                           std::function<std::string(std::size_t)> glyph,
                           std::function<bool(std::size_t)> activated);

  /// 装一个诊断列（行尾小圆点，颜色按严重级别）。
  void install_diagnostics(const LineStore* store, const LayoutEngine* layout);

  /// 装一个**占位列**：只占宽度，不画任何东西。
  ///
  /// 用途：槽里的某一段由**真实控件**（子元素）来渲染，但槽的几何仍要把它算进去
  /// ——否则控件会盖住相邻列（行号）。典型场景是 `CodeEditor` 的"接受对侧"按钮：
  /// 按钮是 `Button` 子元素（带命中/指针/悬浮态），但它的那一格宽度必须由槽
  /// 预留出来，槽的 `total_width`、`content_left`、命中区间才对得上。
  ///
  /// `width_fn` 每次调用都会重新求值（与其它列一致：列宽是数据相关的）。
  void install_spacer(std::string_view id, std::function<float()> width_fn);

 private:
  std::vector<GutterArea> areas_{};
  /// 反向排布（见 `set_reverse`）。
  bool reverse_{false};
};

}  // namespace st::ui
