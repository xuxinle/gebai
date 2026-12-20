#pragma once

/// 组件库 · 主题选择器（`ThemePicker`）：内置主题库**色卡墙**，模态弹窗形态。
///
/// 定位：把「**运行时切主题**」做成框架通用能力——`ThemePicker` 作为窗口级组件
/// 由 `TitleBar` 默认自带（标题栏右上角调色板按钮，与窗口控制按钮同组同规格，
/// 默认开启，`show_controls` 同一开关控制）。点击弹**模态色卡墙**：
///
/// - 半透明遮罩铺满视口（`colors.overlay`），点击遮罩 / Esc / 选定即收起；
/// - 居中卡片：10 套主题各一张三段拼色样品卡（主题底色 + 主色粗带 + 主色洗色），
///   中文名在卡下——选主题像挑涂料样品，而不是背英文名读下拉列表；
/// - 当前主题：主色描边 + 洗底 + 打勾；hover：亮面；点击即选。
///
/// ## 自模态（为什么不走 `Select` 的 overlay 注入惯例）
///
/// 标题栏按钮拿不到应用装配层——ThemePicker 的弹/收经 **宿主契约**
/// （`Element::host()->host_add_overlay/host_remove_overlay`，UiRoot 实现）：
/// 未上树/宿主没接时 `open()` 如实返回 false（不抛、不静默）。挂载形态
/// `FillViewport`（遮罩铺满、组件自己居中卡片）。
///
/// ## 切主题的唯一真切换点
///
/// 选定 → `host()->host_apply_theme(name)`（UiRoot→`Application::set_theme_name`
/// 管线：合成主题/覆盖叠加/换调色一致）；无宿主时回落 `on_change`（宿主自接）。
///
/// ## 属性/动作面（控制通道与自动化）
///
/// - `value`（当前主题名，可写=程序化选中**不触发回调**）、`options`（只读枚举）、
///   `open`（弹窗开/关）；
/// - 动作 `change`（**等同用户选择**）/ `open` / `close` / `toggle`。

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "st/ui/core/element.hpp"
#include "st/ui/core/ui_root.hpp"

// `ThemePanel` 的“显示缩放”区用**真控件**（滑杆 + 档位按钮），
// 而不是自绘：拖动/键盘/焦点那套交互重写一遍必漏。
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/basic/text.hpp"
#include "st/ui/components/navigation/toolbar.hpp"
#include "st/ui/components/input/slider.hpp"

namespace st::ui {

/// 主题模态色卡墙：遮罩 + 居中卡片，内含 5×2 主题色卡网格。
/// 由 `ThemePicker` 创建并经宿主契约挂为 FillViewport 浮层；所有权在 UiRoot。
class ThemePanel : public Element {
 public:
  ThemePanel(std::vector<std::string> theme_names, std::string current);

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "ThemePanel"; }
  [[nodiscard]] auto role() const noexcept -> Role override { return Role::Dialog; }
  /// 模态：在场即拦截输入（遮罩吃掉对下层的点击；见 `Element::intercepts_input`）。
  [[nodiscard]] auto intercepts_input() const noexcept -> bool override { return visible(); }

  void set_current(const std::string& name);
  /// 卡片矩形（命中/测试用；arrange 后有效）。
  [[nodiscard]] auto card_rect(std::size_t index) const -> math::Rect;
  [[nodiscard]] auto card_count() const noexcept -> std::size_t { return names_.size(); }

  /// 属性面：给验证工具读几何（色卡是**自绘**的，没有子元素 id 可寻址）。
  ///
  /// - `panel`：居中卡片矩形 `x,y,w,h`；
  /// - `card0`：首张色卡的 y（“弹窗位置有没有被新加的内容推走”的代理）；
  /// - `swatch_bottom`：色卡墙下沿 y；
  /// - `scale_top`：缩放区标题行上沿 y（`swatch_bottom < scale_top` 即两者不重叠）；
  /// - `scale`：当前缩放值（只读）。
  ///
  /// 为何要开这个口：`theme-scale-*` 子元素可以按 id 找到，而**色卡墙不能**
  /// ——它是一张拼色图。于是“弹窗位置不动”这条判据就没有观测点
  ///（工具只能报“无法验证弹窗是否被推动”，那是判据缺失，不是实现正确）。
  [[nodiscard]] auto get_property(std::string_view name) const
      -> std::optional<std::string> override;
  [[nodiscard]] auto readonly_property_names() const
      -> std::vector<std::string_view> override;

  void apply_theme(const Theme& theme) override;
  void measure(const RenderContext& context, const Constraints& constraints) override;
  void arrange(const RenderContext& context, math::Rect rect) override;
  void paint_content(const RenderContext& context, raster::Surface& canvas) const override;
  auto on_event(const RenderContext& context, Event& event) -> bool override;

  /// 主题被选中（点击/Enter）。回调返回后本对象可能已被摘除，实现内已先隐藏。
  std::function<void(std::string_view)> on_pick{};
  /// 请求收起（Esc / 点遮罩）。
  std::function<void()> on_dismiss{};
  /// **显示缩放（DPI）变更**：值为缩放倍率（1.0～3.0）。
  ///
  /// 面板只报告“用户选了多大”，真切换由宿主契约做
  ///（`HostFocus::host_set_device_scale`）。这样面板不持全局状态。
  std::function<void(float)> on_scale_change{};

  /// 当前缩放（驱动滑杆位置与档位高亮）。不触发回调。
  void set_scale(float scale);
  [[nodiscard]] auto scale() const noexcept -> float { return scale_; }
  /// 缩放区控件可用性（无窗口后端时置 false：控件变灰、不响应）。
  void set_scale_enabled(bool enabled);
  /// **落地后的回写**：把宿主回读的实际值同步到标题/滑杆/档位（不触发回调）。
  ///
  /// 为何与 `set_scale` 分开：`set_scale` 是“预设初始值”，而这里是“宿主给回来的
  /// 答案”——后端可能拒绝或修正请求（1.5 → 1.50001 这类取整差异），界面必须停在
  /// 实际值上，否则用户看到“说已到 3x、实际还是 2.5x”。
  void apply_scale(float scale);

 private:
  /// 网格列数（10 套主题 = 5×2）。
  [[nodiscard]] auto columns() const -> std::size_t;
  /// 色卡墙自身高（行数 × 卡高 + 行缝，**不含**内边距/标题）。
  [[nodiscard]] auto swatch_wall_height() const -> float;
  /// 居中卡片矩形（arrange 算定后缓存）。
  [[nodiscard]] auto center_card() const -> math::Rect;
  /// 缩放区高度（标题 + 滑杆 + 3×3 档位 + 行间隙；**不含**上方呼吸位）。
  [[nodiscard]] static auto scale_section_height() -> float;
  /// 缩放区矩形（居中卡片底部那一块）。
  [[nodiscard]] auto scale_area() const -> math::Rect;
  /// 用户选了一个缩放值（滑杆松手 / 点档位）：更新预览，真变了才上报。
  void request_scale(float scale);
  /// 把当前 `scale_` 同步到滑杆与档位按钮（不触发回调）。
  void sync_scale_widgets();

  std::vector<std::string> names_{};   ///< 主题英文名（id）
  std::optional<std::size_t> selected_{};
  std::size_t hover_index_{static_cast<std::size_t>(-1)};
  /// 按下/结算簿记（点击穿透与“开模态的 Click 尾巴”两坑都靠它）：
  /// - `pressed_inside_`：是否收到过本面板的 MouseDown（点遮罩按下算 true；
  ///   false = Click 没有先导 down——那是标题栏开模态那一下的尾巴，不许关）；
  /// - `pressed_on_card_`：按下时落在哪张卡（-1 = 卡外/遮罩）；**仅当
  ///   pressed_inside_ 为 true 时有效**。
  bool pressed_inside_{false};
  std::size_t pressed_on_card_{static_cast<std::size_t>(-1)};
  math::Rect card_area_{};             ///< 网格区（居中卡片内、标题下方）
  /// 缩放区（真子元素：滑杆 + 9 个档位按钮）。
  ///
  /// 为何是子元素而色卡不是：色卡是“拼色缩略图”（三段拼色 + 名字），自绘最直接；
  /// 而滑杆/按钮是**有交互状态的控件**，自绘等于重写拖动/键盘/焦点逻辑。
  Slider* scale_slider_{nullptr};
  std::vector<Button*> scale_buttons_{};
  float scale_{1.0f};
  /// 拖动中的**预览值**（已吸附到 0.25 网格）。
  ///
  /// 与 `scale_` 分开存是因为拖动中不能落地（会重排整个界面，拇指跟着跑）；
  /// 标题与档位高亮读预览值，松手时它才被赋给 `scale_` 并上报。
  float scale_preview_{1.0f};
  bool scale_enabled_{true};
  /// 缩放区的标题行（自绘，不用 `Text` 子元素：它不交互）。
  math::Rect scale_title_box_{};
  /// **定位用的视口高**：首次 `arrange` 时锁定，之后**不再跟随缩放变化**。
  ///
  /// 为何要锁：页内缩放会改逻辑视口（物理 900×600 在 1.67x 下是 540×360，
  /// 2.5x 下只有 360×240），而色卡墙本身 258px 高——用实时视口算居中，
  /// 换一档就跳一次（实测首卡 y 从 239 跳到 439/539）。
  /// 锁在“打开那一刻”的视口，位置就与当前档位无关了。
  float anchor_viewport_height_{0.0f};
};

/// 主题选择按钮：通常由 `TitleBar` 默认创建（标题栏命令按钮形态）；
/// 也可独立摆放（图标按钮，点击弹模态色卡墙）。
class ThemePicker : public Element {
 public:
  ThemePicker();
  ~ThemePicker() override;

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "ThemePicker"; }
  [[nodiscard]] auto role() const noexcept -> Role override { return Role::Select; }

  /// 用内置主题库重设选项（含当前选中）。默认构造已填好，装配层可选调用。
  void populate_builtins(std::string_view current);

  /// 设置当前主题（无匹配项则保持原状；不触发回调——状态同步用）。
  void set_current(std::string_view name);

  /// 主题变更通知（用户点了某张色卡）。**选中即通知**（无论是否有宿主）：
  /// 真切换由宿主契约完成（`host_apply_theme`，无宿主时需宿主在此自接），
  /// 持久化等副作用也在这里做。形参指向内部存储，仅回调期间有效。
  std::function<void(std::string_view)> on_change{};

  /// **显示缩放（DPI）变更**：用户拖动滑杆**松手**或点了档位按钮时触发。
  ///
  /// ## 真切换走宿主契约，本回调只做应用侧的副作用
  ///
  /// 选定值经 `HostFocus::host_set_device_scale` 落地（`Application::start()`
  /// 统一接线）——所以**每个应用不用自己接**：`gbcode`/`xiangqi`/`louyue`
  /// 这些只把标题栏摆上去的应用，缩放区也是活的。
  ///
  /// 本回调收到的是**回读的实际值**（后端可能拒绝/修正请求），用途是刷新
  /// 应用自己的显示（状态栏 DPI 数字、概览统计卡这类）。
  ///
  /// 为何不在拖动中逐次触发：DPI 会重排整个界面，而滑杆自己也在重排范围内——
  /// 边拖边生效会让拇指向着反方向跑（用户实测反馈：“一边拖一边变导致混乱”）。
  /// 所以拖动中只改面板里的预览数字/高亮，**松手才回调**。
  std::function<void(float)> on_scale_change{};

  /// 缩放区控件是否可用。默认按宿主能力自动判定（`host_scale_supported()`）；
  /// 应用显式传 false 则强制置灰（额外开关，不是必接项）。
  void set_scale_enabled(bool enabled);
  /// 当前缩放（面板打开时滑杆的初始位置与档位高亮）。不触发回调。
  void set_scale(float scale);
  [[nodiscard]] auto scale() const noexcept -> float { return scale_; }

  /// 打开/关闭模态色卡墙。经宿主契约挂 FillViewport 浮层；
  /// 未上树/宿主未接时 open 如实返回 false。
  auto open() -> bool;
  void close();
  [[nodiscard]] auto is_open() const noexcept -> bool { return open_; }

  /// 当前选中主题名（无选中为空）。
  [[nodiscard]] auto current() const -> std::string_view { return current_; }

  void apply_theme(const Theme& theme) override;
  void measure(const RenderContext& context, const Constraints& constraints) override;
  void arrange(const RenderContext& context, math::Rect rect) override;
  void paint_content(const RenderContext& context, raster::Surface& canvas) const override;
  auto on_event(const RenderContext& context, Event& event) -> bool override;
  void activate() override;
  [[nodiscard]] auto semantics_text() const -> std::string override;
  [[nodiscard]] auto semantics_value() const -> std::string override;
  [[nodiscard]] auto get_property(std::string_view name) const -> std::optional<std::string> override;
  auto set_property(std::string_view name, std::string_view value) -> bool override;
  [[nodiscard]] auto property_names() const -> std::vector<std::string_view> override;
  [[nodiscard]] auto invoke_action(std::string_view action, std::string_view argument)
      -> bool override;

 private:
  /// 内部选中变化（用户点击/`change` 动作）→ 换主题（宿主契约优先）。
  void handle_pick(std::string_view name);
  /// 缩放区当前是否可用（宿主能力 + 应用开关）。
  [[nodiscard]] auto scale_available() const -> bool;
  /// 缩放区当前值（宿主回读优先）。
  [[nodiscard]] auto current_scale() const -> float;
  /// 落地一个新缩放值：宿主契约优先，**回读实际值**再回写控件与应用回调。
  void apply_scale(float scale);

  std::vector<std::string> names_{};          ///< 内置主题英文名清单
  std::string current_{"light"};
  bool open_{false};
  /// 显示缩放区的状态（`ThemePanel` 每次 `open` 新建并销毁，所以真值存在这里）。
  float scale_{1.0f};
  /// 应用层显式开关（默认 true = 听宿主的）。
  bool scale_enabled_{true};
  // 面板生命周期簿记：观察指针 + 摘除延迟到绘制期（const 路径也要推进，
  // 同 Select 的 dismiss_pending_/panel_ 惯例）。
  mutable ThemePanel* panel_{nullptr};
  mutable bool dismiss_pending_{false};

  /// 摘除延迟推进（const 绘制路径上也会被调）。
  void flush_dismiss() const;
};

}  // namespace st::ui

// ── 自注册声明（`st/ui/core/component_registry.hpp`）───────────────────────
// 只声明导入函数；真正的登记在实现文件里（静态初始化在静态库中不可靠，
// 见 component_registry.hpp 文件头的实测记录）。
//
// ⚠ include 本头 + 调用 `st::ui::import_components<类名>()` 才真正可用；
//   `st/ui/components/all.hpp` 一次做完全部导入。
#include "st/ui/core/component_registry.hpp"

ST_UI_COMPONENT(::st::ui::ThemePicker, "ThemePicker")
