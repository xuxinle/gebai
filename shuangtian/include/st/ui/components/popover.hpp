#pragma once

/// @file popover.hpp
/// @brief `Popover`：**锚定式弹出面板**——内容是真的子元素（不是自绘文字）。
///
/// ## 为什么需要它（不是"再包一层 Dialog"）
///
/// 框架里已有两个浮层容器，但它们都**不承载子元素**：
///
/// | 组件 | 内容来源 | 能否放任意控件 |
/// |---|---|---|
/// | `Dialog` | 自绘 title/body/actions 三个字符串 | ✗（想放滑杆只能改它的绘制代码）|
/// | `ContextMenu` | 自绘菜单项（`MenuItem` 列表）| ✗（`add_child` 进去不会被 measure/paint）|
///
/// 而"点一下按钮弹出一个小面板，面板里放滑杆/开关/一排按钮"是最常见的浮层形态
/// （DPI 选择、颜色微调、字号档位…）。没有这个组件时，每个调用方都要自己写
/// 遮罩命中 + 锚点越界翻转 + 点外关闭 + 摘除 overlay——**这几件事每一件都能写错**
/// （遮罩不拦点击会点穿到下层；锚点不翻转会让面板跑出屏幕；点外不关闭会叠出多层）。
///
/// 所以本组件的价值不在"多一个容器"，而在**把那四件事收成一份**：
///
/// 1. **遮罩透明但拦点击**（`intercepts_input` = 可见时全 bounds 拦截）：
///    面板外点击被本元素吃掉 → 转成 `on_close`，**不会穿透**到下层按钮；
/// 2. **锚点定位 + 越界翻转 + 夹取**（与 `ContextMenu` 同一套数学，见 `arrange`）；
/// 3. **Esc 关闭**（键盘先到浮层，见 `UiRoot` 的派发顺序）；
/// 4. **内容尺寸驱动面板尺寸**：面板大小 = 子元素测量值 + 内边距，
///    所以内容改了面板跟着变（不需要调用方算高度）。
///
/// ## 用法
///
/// ```cpp
/// auto popover = std::make_unique<Popover>(anchor_point);
/// popover->set_id("my-popover");
/// popover->content()->add_child(std::move(slider));
/// popover->on_close = [root, raw]() { root->remove_overlay(raw); };
/// root->add_overlay(std::move(popover), UiRoot::OverlayLayout::FillViewport);
/// ```
///
/// 挂 `FillViewport`（不是 `Stack`）：遮罩必须铺满整个视口才能"接住面板外的点击"，
/// 而面板自身由锚点定位在这个大矩形里的某一处。
///
/// ## 依赖纪律
///
/// 文本/颜色/间距一律取 `context.theme`（`apply_theme` 时落进 `style_`），
/// 组件内不硬编码颜色（`CONVENTIONS.md`）。

#include <functional>
#include <optional>

#include "st/math/geometry.hpp"
#include "st/ui/core/component_registry.hpp"
#include "st/ui/core/element.hpp"

namespace st::ui {

/// 锚定式弹出面板：透明遮罩 + 内容面板（内容是真的子元素）。
class Popover : public Element {
 public:
  /// 关闭请求（Esc / 面板外点击）：由调用方摘除 overlay。
  std::function<void()> on_close{};

  /// `anchor` 是面板**左上角**的期望位置（通常是触发按钮的左下角）。
  ///
  /// 为什么是"期望"：`arrange` 会做越界翻转与夹取——贴右缘/贴底边时面板会翻到
  /// 锚点的上方/左侧，而不是被屏幕裁掉一半（裁掉的那一半里可能正好是"确定"按钮）。
  explicit Popover(math::Point anchor);

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "Popover"; }
  [[nodiscard]] auto role() const noexcept -> Role override { return Role::Dialog; }

  /// 可见时**全 bounds 拦截**：面板外点击要能被接住（转成关闭），而不是穿透到下层。
  /// 不可见时放行（与 `Dialog` 同一条契约，见 `Element::intercepts_input`）。
  [[nodiscard]] auto intercepts_input() const noexcept -> bool override { return visible(); }

  /// 内容容器（**拥有**，不是 add_child 进来的）：调用方往里 `add_child` 任意组件。
  ///
  /// 为何单独一个容器而不是让调用方直接 `popover->add_child(...)`：
  /// 面板需要内边距与固定宽度策略，而这些属于"面板"而不是"内容"——
  /// 混在一起调用方就得自己写 padding，写错就是内容贴边。
  [[nodiscard]] auto content() noexcept -> Element* { return content_; }
  [[nodiscard]] auto content() const noexcept -> const Element* { return content_; }

  /// 设定面板宽度（`0` = 按内容测量值，夹在 `[kMinWidth, kMaxWidth]`）。
  void set_panel_width(float width);
  [[nodiscard]] auto panel_width() const noexcept -> float { return panel_width_; }

  /// 面板矩形（`arrange` 后有效；`hit_test` 与绘制都以它为准）。
  [[nodiscard]] auto panel_rect() const noexcept -> math::Rect { return panel_; }
  /// 锚点（越界翻转前的期望位置；属性面 `anchor` 读它）。
  [[nodiscard]] auto anchor() const noexcept -> math::Point { return anchor_; }
  void set_anchor(math::Point anchor);

  /// 关闭请求（调用 `on_close`；是否真正摘除由调用方决定）。
  void dismiss();

  void apply_theme(const Theme& theme) override;
  void measure(const RenderContext& context, const Constraints& constraints) override;
  void arrange(const RenderContext& context, math::Rect rect) override;
  void paint_content(const RenderContext& context, raster::Surface& canvas) const override;
  auto on_event(const RenderContext& context, Event& event) -> bool override;

  [[nodiscard]] auto get_property(std::string_view name) const
      -> std::optional<std::string> override;
  [[nodiscard]] auto property_names() const -> std::vector<std::string_view> override;

  static constexpr float kMinWidth{200.0f};
  static constexpr float kMaxWidth{420.0f};
  static constexpr float kPadding{16.0f};

 private:
  math::Point anchor_{};
  math::Rect panel_{};
  float panel_width_{0.0f};
  /// 内容测量出的尺寸（`measure` 填、`arrange` 用——两者必须同一轮，
  /// 否则面板会按上一帧的内容大小定位）。
  math::Size panel_content_size_{};
  /// 本次按放是否始于“面板外”（= 正在关闭）。见 `popover.cpp` 的 `on_event`：
  /// 它让同一手势的 `MouseUp`/`Click` 也被本元素吃掉，不会漏给下层控件。
  bool outside_press_{false};
  /// 内容容器（拥有；不走 `add_child`，所以不会被外部按子元素顺序改到）。
  Element* content_{nullptr};
  /// 是否已经 `arrange` 过一次（首帧前 `panel_` 为空，命中要如实返回未命中）。
  bool arranged_{false};
};

}  // namespace st::ui

// ## 不登记到组件注册表（与 `Slider` 不同，这里**登记不了**）
//
// `ST_UI_COMPONENT` 会生成 `std::make_unique<T>()`——而 `Popover` 的锚点是
// **必需参数**（只有调用方知道“这个面板贴哪个按钮弹”）。强行给它一个无参构造
// 会得到一个锚在 (0,0) 的面板（= 永远弹在屏幕左上角），那比不登记更不好。
//
// 所以它只经 C++ 接口用（这是它唯一的真实用法：应用里“点某个按钮弹一个面板”）。
// 若将来真的需要 XML/脚本构造，正确做法是给锚点一个属性面
// （`set_property("anchor", "x,y")`）再登记，而不是偷偷编一个默认值。
