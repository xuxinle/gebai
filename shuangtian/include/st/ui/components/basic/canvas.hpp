#pragma once

/// @file canvas.hpp
/// @brief `Canvas`：一块可由宿主语言或 JS 自由绘制的区域。
///
/// ## 为什么需要它（这是跨语言方案的一块硬缺口）
///
/// 霜天的 84 个内建组件够搭绝大多数界面，但"我想自己画点东西"没有出口：
/// 波形图、图表、甘特图、流程图、自定义进度环……这些只能回 C++ 写 `Element` 子类
/// 并覆写 `paint_content`。对六种语言的使用者来说，那等于**这条路走不通**。
///
/// `Canvas` 把"自定义绘制"降级成"发一串绘制指令"，于是任何语言都能用：
///
/// ```xml
/// <Canvas id="wave" width="400" height="200" />
/// ```
///
/// ```c
/// st_canvas_set_commands(wave, "[{\"op\":\"clear\",\"color\":\"#111\"},"
///                              "{\"op\":\"polyline\",\"points\":[[0,50],[10,60]],"
///                              "\"stroke\":\"#0ff\",\"width\":2}]");
/// ```
///
/// ## 为什么是"指令列表"而不是"跨语言虚函数"
///
/// 另一个方案是让宿主实现 `paint(Canvas&)` 虚函数——那需要跨语言函数指针
/// 在**每帧、每元素**被调用，而绘制发生在光栅化循环里（一帧几十次）。
/// 跨语言调用一次是纳秒级，但它的代价不只是时间：
/// 宿主一旦在 paint 里做重活、分配内存、抛异常，都会直接毁掉帧时间与稳定性。
///
/// 指令列表则是一次性提交、C++ 侧自己消化：
///   · 宿主算完数据推指令（典型用法：每帧一次或数据变化时一次）；
///   · 绘制阶段的复杂度与语言无关，也不受宿主拖累。
///
/// JS 侧另有 `onPaint` 钩子（由 `ScriptBridge` 暴露），适合需要交互式绘制的场景；
/// 两者共用同一套指令形状，所以学会了哪个都能迁到另一个。
///
/// ## 指令形状（宿主与 JS 共用）
///
/// | op | 字段 | 说明 |
/// |---|---|---|
/// | `clear` | `color` | 用纯色填满整个 canvas |
/// | `rect` | `x,y,w,h,fill,radius,stroke,width` | 矩形（可圆角） |
/// | `circle` | `cx,cy,r,fill,stroke,width` | 圆 |
/// | `line` | `x1,y1,x2,y2,stroke,width` | 直线 |
/// | `polyline` | `points:[[x,y],…],stroke,width` | 折线（不闭合） |
/// | `polygon` | `points:[[x,y],…],fill,stroke,width` | 多边形（闭合） |
/// | `text` | `x,y,text,size,color,align` | 文本 |
///
/// 颜色接受 `#rgb` / `#rrggbb` / `#aarrggbb`（与主题同一口径）。
/// 单条指令不合法时**跳过它并记录诊断**，不影响其余指令——
/// 一条笔误不该让整张图空白（那是"看不出错在哪"的一类故障）。
///
/// ## 与 a11y 的关系
///
/// Canvas 的内容对无障碍完全不可见（绘制指令不是语义树的一部分）。
/// 所以它带 `label` 属性：**必须给一句描述**，否则读屏用户面对一块空白。
/// 这不是可选的礼貌，是这类控件的正确性要求。

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "st/core/error.hpp"
#include "st/math/geometry.hpp"
#include "st/raster/paint.hpp"
#include "st/ui/core/component_registry.hpp"
#include "st/ui/core/element.hpp"

namespace st::ui {

/// 自由绘制区域（内容由绘制指令驱动）。
class Canvas : public Element {
 public:
  Canvas();

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "Canvas"; }
  /// `Role::Image` 而不是 `None`：对辅助技术而言这是一张"图"，
  /// 有 `label` 时用 label 描述它画的是什么。
  [[nodiscard]] auto role() const noexcept -> Role override { return Role::Image; }

  void apply_theme(const Theme& theme) override;
  void measure(const RenderContext& context, const Constraints& constraints) override;
  void paint_content(const RenderContext& context, raster::Surface& canvas) const override;
  [[nodiscard]] auto semantics_text() const -> std::string override;

  [[nodiscard]] auto property_names() const -> std::vector<std::string_view> override;
  [[nodiscard]] auto get_property(std::string_view name) const
      -> std::optional<std::string> override;
  auto set_property(std::string_view name, std::string_view value) -> bool override;
  [[nodiscard]] auto property_schema() const -> std::span<const PropertyDesc> override;

  /// 设置绘制指令（JSON 数组文本）。
  ///
  /// 解析失败时**保留旧指令**并返回错误信息——把已经能正常显示的画面
  /// 因为一次笔误清空是更坏的结果。
  auto set_commands(std::string_view commands_json) -> Status;

  /// 当前指令（JSON 数组文本，供自省与测试）。
  [[nodiscard]] auto commands_json() const -> const std::string& { return commands_json_; }

  /// 主动标记需要重绘（指令没变但外部数据变了时用；改了指令则自动标记）。
  void invalidate();

  /// 绘制时的诊断（跳过了哪几条指令、为什么）。
  [[nodiscard]] auto diagnostics() const -> const std::vector<std::string>& {
    return diagnostics_;
  }

  /// 无障碍描述（canvas 内容对读屏不可见，必须给一句说明）。
  void set_label(std::string text) { label_ = std::move(text); }
  [[nodiscard]] auto label() const -> const std::string& { return label_; }

  /// 给测试用的确定性计数：本帧实际画了多少条指令。
  [[nodiscard]] auto last_painted_commands() const noexcept -> std::size_t {
    return last_painted_commands_;
  }

 private:
  /// 解析后的单条指令。
  ///
  /// 用**结构体 + 枚举**而不是每帧重新解析 JSON：绘制发生在光栅化循环里，
  /// 每帧 parse 一次 JSON 是纯浪费（且 canvas 可能很多）。
  struct Command {
    enum class Op { Clear, Rect, Circle, Line, Polyline, Polygon, Text };
    Op op{Op::Clear};
    math::Color fill{};
    math::Color stroke{};
    bool has_fill{false};
    bool has_stroke{false};
    float x{0.0f};
    float y{0.0f};
    float w{0.0f};
    float h{0.0f};
    float radius{0.0f};
    float stroke_width{1.0f};
    std::vector<math::Point> points;
    std::string text;
    float text_size{12.0f};
    int align{0};   // 0=left 1=center 2=right
  };

  std::string commands_json_;
  std::vector<Command> commands_;
  std::vector<std::string> diagnostics_;
  std::string label_;
  // mutable：`paint_content` 是 const，但它要记录「本帧画了几条」（诊断用）。
  mutable std::size_t last_painted_commands_{0};
};

}  // namespace st::ui
