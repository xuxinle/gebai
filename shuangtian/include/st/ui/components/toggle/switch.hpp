#pragma once

/// @file switch.hpp
/// @brief `Switch`：开关：40×22 胶囊轨道 + 22px 圆形滑块；开=`primary`，关=`surface_sunken`+边框。。
///
/// 从 `toggle.hpp` 拆出（**一组件一头**）。拆分规则与理由见 `st/ui/components/README.md`：
/// 一个头一个组件 → 依赖关系写在组件自己身上 → include 谁就只有谁进产物。
/// `toggle.hpp` 仍保留**聚合**（只 include 各子头），既有引用不必一次改完。

#include <functional>
#include <string>
#include <string_view>
#include <optional>
#include "st/ui/core/component_registry.hpp"
#include "st/ui/core/element.hpp"

namespace st::ui {

/// 开关：40×22 胶囊轨道 + 22px 圆形滑块；开=`primary`，关=`surface_sunken`+边框。
/// 位置随 `context.time_seconds` 以 `metrics.motion_normal`（180ms）插值（缓出）。
class Switch : public Element {
 public:
  explicit Switch(std::string label = {});

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "Switch"; }
  [[nodiscard]] auto role() const noexcept -> Role override { return Role::Switch; }

  void set_label(std::string label);
  void set_checked(bool value) noexcept;
  void toggle();

  [[nodiscard]] auto label() const noexcept -> const std::string& { return label_; }
  [[nodiscard]] auto checked() const noexcept -> bool { return checked_; }

  void measure(const RenderContext& context, const Constraints& constraints) override;
  void paint_content(const RenderContext& context, raster::Surface& canvas) const override;
  auto on_event(const RenderContext& context, Event& event) -> bool override;
  /// **只有轨道矩形可点**，标签文字不参与命中。
  ///
  /// 为何不沿用基类的整个 `bounds_`：`Switch` 的 bounds 包含右侧标签文字
  /// （"应用启动时自动拉起" 这类可宽达 200px），而那片区域看起来只是说明文字。
  /// 在它上面点击等于“无意中改了一个设置”——行内多个开关相邻时更明显
  /// （点到隔壁的标签却切了自己的开关）。
  [[nodiscard]] auto hit_test(math::Point point) const noexcept -> bool override;
  void activate() override;
  [[nodiscard]] auto semantics_text() const -> std::string override;
  [[nodiscard]] auto semantics_value() const -> std::string override;
  [[nodiscard]] auto semantics_flags() const -> SemanticsFlags override;
  [[nodiscard]] auto get_property(std::string_view name) const -> std::optional<std::string> override;
  auto set_property(std::string_view name, std::string_view value) -> bool override;
  [[nodiscard]] auto property_names() const -> std::vector<std::string_view> override;
  /// 属性**描述**（数据驱动面板用；范围与布尔语义与 `set_property` 同源）。
  [[nodiscard]] auto property_schema() const -> std::span<const PropertyDesc> override;

  /// 开关状态变化回调。
  std::function<void(bool)> on_change{};

  /// **动画由框架驱动**（`Element::drive_phase` + `ScalarPhase`）。
  ///
  /// 这里刻意**不**重写 `on_time_advance()`：推进点就在 `paint_content` 里
  /// （组件唯一知道“我要画什么”的地方），`drive_phase` 在那里同时完成
  /// “推进 + 续帧 + 报脏区”三件事。重写只在帧首跑，拿不到本帧的绘制决定。

 private:
  [[nodiscard]] auto track_rect(const RenderContext& context) const -> math::Rect;
  /// 轨道矩形（不依赖渲染上下文；`hit_test` 与绘制共用同一份几何）。
  [[nodiscard]] auto track_rect() const -> math::Rect;
  /// 当前滑块进度 [0,1]（按 `time_seconds` 推演；绘制期间推进动画状态）。
  [[nodiscard]] auto knob_progress(const RenderContext& context) const -> float;

  std::string label_{};
  bool checked_{false};
  bool cycle_consumed_{false};
  /// 滑块相位（0 = 关、1 = 开）。
  ///
  /// `mutable`：推进发生在 `paint_content`（const 方法）里。
  /// 续帧、脏区、收敛全由 `Element::drive_phase` 负责——
  /// 组件不再自己维护时间状态机（2026-12-07 实测：自写状态机漏一环就会
  /// “卡在中间 / 只出一帧 / 整帧重绘”，三个症状都不同且都不报错）。
  mutable ScalarPhase knob_;
  /// 上一次推进看到的帧时间（只用于识别“静态帧”——时间没往前走）。
  mutable double last_time_{0.0};
};

}  // namespace st::ui

ST_UI_COMPONENT_WITH(::st::ui::Switch, "Switch", std::make_unique<::st::ui::Switch>(""))
