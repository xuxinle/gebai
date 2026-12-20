#pragma once

/// 组件库 A · 连续取值（`DESIGN.md` §4.5）：`Slider`（单值滑杆）。
///
/// 依赖纪律：文本经 `context.text`（空则退化 `NullTextPort`）；颜色/间距/圆角/字号一律取
/// `context.theme` 的 token（`apply_theme` 时落进 `style_`），组件内不硬编码颜色。
///
/// 交互：按下与按住拖动（`MouseDown` 后跟随 `MouseMove`）即时更新取值，并按轨道内缘映射后
/// 夹取到 `[0,1]`；`ArrowLeft`/`ArrowRight` 按 `step` 步进、`Home`/`End` 到两端；
/// 取值变化经 `on_change` 通知（拖拽过程中逐次通知）。
///
/// 控制通道属性面：`value`（浮点字符串，写回即夹取）、`label`（无障碍名称）、`step`。

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "st/math/geometry.hpp"
#include "st/ui/core/element.hpp"

namespace st::ui {

/// 单值滑杆：6px 圆角轨道 + 已选段 `primary` + 16px 圆滑块（`shadow_sm`，拖拽时主色光圈）。
class Slider : public Element {
 public:
  explicit Slider(float value = 0.0f);

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "Slider"; }
  [[nodiscard]] auto role() const noexcept -> Role override { return Role::Slider; }

  /// 设置取值（夹取到 `[0,1]`；`notify` 为 true 时触发 `on_change`）。
  void set_value(float value, bool notify = false);
  [[nodiscard]] auto value() const noexcept -> float { return value_; }

  /// 无障碍名称（`semantics_text`；不绘制）。
  void set_label(std::string label);
  [[nodiscard]] auto label() const noexcept -> const std::string& { return label_; }

  /// 键盘步进量（夹取到 `(0,1]`）。
  void set_step(float step);
  [[nodiscard]] auto step() const noexcept -> float { return step_; }

  void apply_theme(const Theme& theme) override;
  void measure(const RenderContext& context, const Constraints& constraints) override;
  void paint_content(const RenderContext& context, raster::Surface& canvas) const override;
  auto on_event(const RenderContext& context, Event& event) -> bool override;
  void activate() override;
  [[nodiscard]] auto semantics_text() const -> std::string override { return label_; }
  [[nodiscard]] auto semantics_value() const -> std::string override;
  [[nodiscard]] auto semantics_flags() const -> SemanticsFlags override;
  [[nodiscard]] auto get_property(std::string_view name) const -> std::optional<std::string> override;
  auto set_property(std::string_view name, std::string_view value) -> bool override;
  [[nodiscard]] auto property_names() const -> std::vector<std::string_view> override;
  /// 属性**描述**（数据驱动面板用：`build_property_panel`）。
  ///
  /// 三条数值必须与 `set_property` **同源**（`value` 夹取到 `[0,1]`、`step` 夹到
  /// `(0,1]`），否则面板会生成一个"拖到底也不动"的控件——那比没有面板更难查。
  [[nodiscard]] auto property_schema() const -> std::span<const PropertyDesc> override;
  [[nodiscard]] auto invoke_action(std::string_view action, std::string_view argument)
      -> bool override;

  /// 取值变化回调（拖拽过程中**逐次**触发，键盘也逐次）。
  std::function<void(float)> on_change{};
  /// **一次拖拽/一次按放结束**时回调（值为最终取值）。
  ///
  /// ## 为何需要它与 `on_change` 共存（2026-11-29）
  ///
  /// 有些取值“改了就生效”代价极大：DPI 缩放会重排整个界面。若跟着 `on_change`
  /// 逐帧落地，用户拖到一半时布局就在脚下变——控件跟着缩放跑、拇指与内容
  /// 互相追着变，根本无法对准目标。
  ///
  /// 所以分成两道：`on_change` 做**轻量预览**（改个数字/高亮），
  /// `on_commit` 做**真正落地**（重建绘制面）。用户松手时看到的就是最终结果。
  std::function<void(float)> on_commit{};

 private:
  [[nodiscard]] auto track_rect(const RenderContext& context) const -> math::Rect;
  [[nodiscard]] auto knob_center(const RenderContext& context) const -> math::Point;
  /// 横坐标 → 取值（按滑块中心可移动范围映射，夹取到 `[0,1]`）。
  [[nodiscard]] auto value_at_x(const RenderContext& context, float x) const -> float;
  /// 步进取值（`notify` 控制是否回调）。
  void nudge(float delta, bool notify);

  float value_{0.0f};
  float step_{0.05f};
  std::string label_{};
};

}  // namespace st::ui

// ── 自注册声明（`st/ui/core/component_registry.hpp`）───────────────────────
// 只声明导入函数；真正的登记在实现文件里（静态初始化在静态库中不可靠，
// 见 component_registry.hpp 文件头的实测记录）。
//
// ⚠ include 本头 + 调用 `st::ui::import_components<类名>()` 才真正可用；
//   `st/ui/components/all.hpp` 一次做完全部导入。
#include "st/ui/core/component_registry.hpp"

ST_UI_COMPONENT(::st::ui::Slider, "Slider")
