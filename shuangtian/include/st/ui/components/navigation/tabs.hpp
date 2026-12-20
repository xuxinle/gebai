#pragma once

/// 组件库 A · 标签页（`DESIGN.md` §4.5）：`Tabs`（横向标签条）。
///
/// 依赖纪律：文本经 `context.text`（空则退化 `NullTextPort`）；颜色/间距/字号一律取
/// `context.theme` 的 token（`apply_theme` 时落进 `style_`），组件内不硬编码颜色。
/// 标签项由本组件自绘（不产生子 Element），命中区与指示条锚点经 `tab_rect` 对外暴露。
///
/// **紧凑度可调量**（观感参数，不进常量）：一个标签项的宽度 =
/// `max(文字宽, 最小标签宽) + tab_padding * 2 + 附加宽`（可关闭项加关闭区宽、
/// 有修改点再加圆点宽）；项间距 = `tab_gap`；活动胶囊的圆角 = `tab_radius`。
/// 三者缺省跟主题 token 走，调用方可用 `set_tab_padding` / `set_tab_gap` /
/// `set_tab_radius` 或属性面同名项单独调——调一档不必改代码重编。
///
/// 视觉：选中项 = `primary_soft` 圆角胶囊底 + `primary` 主色文字（2026-10-21 去掉
/// 底部指示条，见 `DESIGN.md` §4.2.17a）；未选中 `text_muted`，hover 背景 `surface_alt`，
/// disabled 统一降到 `text_faint`。
/// 可关闭项 hover 时在右侧绘制 ×（canvas 线条自绘），修改项标签旁绘制小圆点（`text_muted`）。
///
/// **尾部动作区（trailing）**：右缘固定一排宿主动作钮（不随标签滚动）——内置「+」
/// 新建（`on_add`）+ 宿主轻量按钮（`add_trailing_button`，图标 + 回调，如终端面板的
/// 中止/清屏/收起）。重活勿入：自绘控件（下拉/输入）请用 `set_trailing_content`
/// 挂自定义元素（布局与命中自动在箭头内侧）。
///
/// 交互：点击标签切换；点击 × 触发 `on_close(index)`（不直接删除——由调用方决定）；
/// `ArrowLeft`/`ArrowRight` 循环切换、`Home`/`End` 到首/末；`Enter`/`Space` 重新确认当前项；
/// 切换经 `on_change(active_index)` 通知。标签总宽超出组件宽度时显示左右箭头（点击滚动）
/// 并响应滚轮横向滚动；`active` 项自动滚动到可见。
///
/// 数据刷新用 `sync_tabs`（按 `key` 对齐复用，同 key 保持活动态；语义同 `List::sync_items`）；
/// 只改展示元数据时用 `set_tab_meta`。`set_tabs`/`add_tab` 是纯标签 API（无 key，
/// key 自动取 label 值），行为与历史版本完全一致。
///
/// 尾部动作钮在**声明式 configure**里必须用 `begin_trailing_sync`/
/// `sync_trailing_button`/`finish_trailing_sync`（每帧重建到目标态、槽内复用）；
/// `add_trailing_button` 只适用于手搭代码的**一次性**初始化——声明式里逐帧追加
/// 会堆叠（详见那组接口的说明）。
///
/// 控制通道属性面：`active`（序号或标签名，可写）、`options`（`|` 分隔的标签清单，可写）、
/// `label`（当前标签名，可写=按名选中）、`scroll`（横向滚动偏移，可读写）。

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "st/math/geometry.hpp"
#include "st/ui/core/element.hpp"

namespace st::ui {

class Tabs : public Element {
 public:
  Tabs();

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "Tabs"; }
  [[nodiscard]] auto role() const noexcept -> Role override { return Role::Tab; }

  /// 结构化标签项（`sync_tabs` 用）：`key` 是业务身份（同 key 视为同一标签）。
  struct Tab {
    std::string key{};
    std::string label{};
    bool modified{false};
    bool closable{false};
  };

  /// 整表替换（活动项夹取到合法范围，越界时回到首项）。
  void set_tabs(std::vector<std::string> labels);
  void add_tab(std::string label);
  void clear_tabs();

  /// 按 key 同步标签数据：**保留同 key 项的次序、元数据与活动态**。
  ///
  /// - 新增的 key → 按数据顺序插入（追加在末尾）；
  /// - 保留的 key → 更新 label/modified/closable（沿用本组件内的位置）；
  /// - 消失的 key → 移除该标签；
  /// - 活动态跟随**活动项的 key** 走：活动 key 保留则索引随位置更新，
  ///   活动 key 消失则落到离它最近的位置（不派发 `on_change`，数据刷新不是用户选择）。
  /// 空表合法（清空全部标签）。未显式给 key 的项按 label 值对齐。
  void sync_tabs(const std::vector<Tab>& tabs);
  /// 更新第 `index` 项的展示元数据（越界忽略）。
  void set_tab_meta(std::size_t index, bool modified, bool closable);
  /// 第 `index` 项是否带修改点/可关闭（越界为 false）。
  [[nodiscard]] auto tab_modified(std::size_t index) const -> bool;
  [[nodiscard]] auto tab_closable(std::size_t index) const -> bool;
  /// 活动项的业务 key（无标签为空串）。
  [[nodiscard]] auto active_key() const -> std::string_view;
  /// 第 index 项的业务 key（无 key 的项回退 label 值——与 `active_key` 同口径；
  /// 越界为空串）。回调层拿业务身份用它，而不是 `tab_label`（两者在
  /// 「标签名 ≠ key」时会分叉，如 `untitled-1.txt` vs `untitled-1`）。
  [[nodiscard]] auto tab_key(std::size_t index) const -> std::string_view;
  /// 按业务 key 定位（不存在返回 `std::nullopt`）。
  [[nodiscard]] auto index_of_key(std::string_view key) const -> std::optional<std::size_t>;

  [[nodiscard]] auto tab_count() const noexcept -> std::size_t { return labels_.size(); }
  /// 越界返回空视图。
  [[nodiscard]] auto tab_label(std::size_t index) const -> std::string_view;

  /// 设置活动标签（越界自动夹取；`notify` 为 true 时触发 `on_change`）。
  void set_active(std::size_t index, bool notify = false);
  [[nodiscard]] auto active_index() const noexcept -> std::size_t { return active_; }
  [[nodiscard]] auto active_label() const -> std::string_view;

  /// 标签项最大宽度（px；超长文本省略号，绘制自动截断）。默认 200——
  /// 长标题（shell 的 OSC 标题带完整路径、长文件名）不该把别的标签挤出屏。
  /// ≤ 0 = 不限制。小于最小宽度时按最小宽度生效。
  void set_max_tab_width(float width) noexcept;
  [[nodiscard]] auto max_tab_width() const noexcept -> float { return max_tab_width_; }

  // —— 紧凑度（观感可调量：调一档不重编）——
  ///
  /// 缺省由 `apply_theme` 从主题 token 落位（内边距/间距 = `metrics.space_md` /
  /// `metrics.space_xs`，圆角 = `metrics.radius_sm`）；显式设过之后主题不再覆盖
  /// （与文本显式覆盖同一条惯例）。三项都影响布局，改后会重算宽度缓存。
  ///
  /// 标签项宽度 = `max(文字宽, 最小宽) + tab_padding * 2 + 附加宽`；
  /// 项间距 = `tab_gap`；活动胶囊圆角 = `tab_radius`。
  void set_tab_padding(float padding);
  [[nodiscard]] auto tab_padding() const noexcept -> float { return tab_padding_; }
  /// 标签项之间的间距（不包含标签左右内边距）。
  void set_tab_gap(float gap);
  [[nodiscard]] auto tab_gap() const noexcept -> float { return gap_; }
  /// 活动胶囊（与 hover 底块）的圆角半径。
  void set_tab_radius(float radius);
  [[nodiscard]] auto tab_radius() const noexcept -> float { return tab_radius_; }

  /// 标签项矩形（命中/指示条锚定/测试用；未布局或越界时为空矩形）。
  [[nodiscard]] auto tab_rect(std::size_t index) const -> math::Rect;

  /// 指针形态：落在**某个标签**上给手形，落在标签外的空白给箭头。
  /// 标签自绘（无子 Element），所以必须在这一层按位置判。
  [[nodiscard]] auto cursor_at(math::Point point) const noexcept -> MouseCursor override {
    return tab_index_at(point).has_value() ? MouseCursor::Hand : MouseCursor::Arrow;
  }
  /// 全部标签所需宽度（布局期缓存；未布局时为 0）。
  [[nodiscard]] auto tabs_width() const noexcept -> float { return total_width_; }

  // —— 横向溢出滚动 ——
  /// 当前滚动偏移（px，非负；未溢出时恒 0）。
  [[nodiscard]] auto scroll_offset() const noexcept -> float { return scroll_offset_; }
  /// 设置滚动偏移（自动夹取到 `[0, max_scroll]`；重排后超出会再夹取）。
  void set_scroll_offset(float offset);
  /// 最大可滚动距离（`tabs_width - bounds.width`，不足为 0）。
  [[nodiscard]] auto max_scroll() const noexcept -> float;
  /// × 关闭区矩形（命中优先级高于标签本体；非 closable 或不可见项为空矩形）。
  [[nodiscard]] auto close_rect(std::size_t index) const -> math::Rect;
  /// 溢出箭头命中区（不溢出为空矩形；测试与自动化定位用）。
  [[nodiscard]] auto overflow_arrow_rect(bool right) const -> math::Rect;

  // —— 「+」新建按钮 ——
  /// 是否显示尾部「+」（默认 false；终端/编辑器标签栏的惯例）。装了 `on_add`
  /// 才有意义——按钮只是把意图交回调用方。
  void set_show_add_button(bool show) noexcept { show_add_ = show; }
  [[nodiscard]] auto show_add_button() const noexcept -> bool { return show_add_; }
  /// 「+」命中区（不显示或无回调为空矩形；测试与自动化定位用）。
  /// 溢出箭头与「+」同时占右侧时，「+」排在箭头**内侧**（箭头贴边、常驻语义）。
  [[nodiscard]] auto add_rect() const -> math::Rect;

  // —— 尾部动作钮（trailing buttons，通用轻量机制）——
  /// 挂一个图标按钮到尾部动作区（「+」左侧，不随标签滚动）。
  /// 返回槽位 id（`trailing_rect(slot)` 定位用）。适合一击动作（中止/清屏/收起…）；
  /// 需要复杂控件的场景用 `set_trailing_content`。
  /// 按钮由本组件自绘（图标 + hover 提亮），`enabled = false` 时置灰不接命中。
  auto add_trailing_button(std::string icon, std::string tooltip,
                           std::function<void()> on_click, bool enabled = true,
                           bool active = false) -> std::size_t;
  /// 改某个槽的可用态（如"中止"只在忙时可用）。
  void set_trailing_enabled(std::size_t slot, bool enabled);
  /// 摘除某个槽（越界忽略；后续槽位前移）。
  void remove_trailing(std::size_t slot);
  /// 尾部动作钮命中区（越界为空矩形）。
  [[nodiscard]] auto trailing_rect(std::size_t slot) const -> math::Rect;
  /// 尾部动作区总宽（含「+」与自定义内容；0 = 无任何尾部内容）——布局与命中共用。
  [[nodiscard]] auto trailing_width() const -> float;
  /// 摘除全部尾部动作钮（不动「+」与自定义内容）。
  void clear_trailing_buttons();

  // —— 声明式每帧重建尾部区（与 `sync_tabs` 同一套「按目标态对齐」契约）——
  //
  // `add_trailing_button` 是**可变追加**：声明式重组每帧跳同一个 configure 时会
  // 每帧追加一个（实测：gbcode 的 md 预览钮「越点越多」）。本对接口把「先清后加」
  // 的惯例内化进组件——手搭代码一次性初始化仍可用 add/enable/remove；
  // **声明式 configure 里必须用这一对**（槽内复用，hover 态保留，不堆叠）。
  //
  // 用法：`begin_trailing_sync(); sync_trailing_button(...); …; finish_trailing_sync();`
  /// 开启一轮目标态对齐（重置槽位计数；上一轮未覆盖的旧槽在 finish 时收掉）。
  void begin_trailing_sync();
  /// 声明一个尾部钮：落在当前槽——已有则**复用并更新**（icon/tooltip/callback/enabled），
  /// 没有则追加。在 begin/finish 之外调用会退化为追加并告警（手搭路径兼容）。
  auto sync_trailing_button(std::string icon, std::string tooltip,
                            std::function<void()> on_click, bool enabled = true,
                            bool active = false) -> std::size_t;
  /// 结束本轮：本轮未覆盖到的尾部槽移除（目标态比旧态短时收尾）。
  void finish_trailing_sync();

  // —— 尾部自定义内容（重活入口）——
  /// 把一个自定义元素挂到尾部动作区最左侧（在动作钮与「+」之前；不随标签滚动）。
  /// 归本组件布局：高取标签条内容高、宽取元素自然尺寸。传 nullptr 摘除。
  void set_trailing_content(std::unique_ptr<Element> content);
  [[nodiscard]] auto trailing_content() const -> Element* { return trailing_content_; }

  void apply_theme(const Theme& theme) override;
  void measure(const RenderContext& context, const Constraints& constraints) override;
  /// 排布后夹取滚动偏移（容器变窄时旧偏移可能超出新的 max_scroll）。
  void arrange(const RenderContext& context, math::Rect rect) override;
  void paint_content(const RenderContext& context, raster::Surface& canvas) const override;
  auto on_event(const RenderContext& context, Event& event) -> bool override;
  void activate() override;
  [[nodiscard]] auto semantics_text() const -> std::string override;
  [[nodiscard]] auto semantics_value() const -> std::string override;
  [[nodiscard]] auto semantics_flags() const -> SemanticsFlags override;
  [[nodiscard]] auto get_property(std::string_view name) const -> std::optional<std::string> override;
  auto set_property(std::string_view name, std::string_view value) -> bool override;
  [[nodiscard]] auto property_names() const -> std::vector<std::string_view> override;
  /// 属性**描述**（数据驱动面板用；范围/步进必须与 `set_property` 同源）。
  [[nodiscard]] auto property_schema() const -> std::span<const PropertyDesc> override;
  [[nodiscard]] auto invoke_action(std::string_view action, std::string_view argument)
      -> bool override;

  /// 活动标签变化回调。
  std::function<void(std::size_t)> on_change{};
  /// 关闭请求回调（点击 ×；组件不删除标签，由调用方决定）。
  std::function<void(std::size_t)> on_close{};
  /// 新建请求回调（点击「+」；`show_add_` 只在装了它时才显示按钮）。
  std::function<void()> on_add{};
  /// **右键标签**回调（参数 = 标签下标；与 `Tree::on_context_menu` 同一形态）。
  ///
  /// 从 `MouseDown`(button==2) 上报而不等 `Click`：右键是否产生 `Click` 取决于
  /// 后端，而“按下”在所有后端上都是确定的（`Tree` 已因同一个原因这样做）。
  /// 组件只报“右键了第几个”，菜单内容与行为全归调用方。
  std::function<void(std::size_t)> on_context_menu{};

 private:
  /// 重算标签项宽度缓存（布局期调用；文本度量依赖 `context.text`）。
  void rebuild_widths(const RenderContext& context) const;
  [[nodiscard]] auto tab_index_at(math::Point point) const -> std::optional<std::size_t>;
  /// 指示条当前位置（180ms 滑动；静态帧直接到位）。
  [[nodiscard]] auto resolve_indicator(const RenderContext& context, math::Rect target) const
      -> math::Rect;
  /// 按标签名定位（不存在返回 nullopt）。
  [[nodiscard]] auto index_of_label(std::string_view label) const -> std::optional<std::size_t>;
  /// 滚动到让第 `index` 个标签尽量可见（越界忽略；布局后有效）。
  void scroll_to_visible(std::size_t index);
  /// 溢出时两侧箭头区（不溢出为空矩形）。
  [[nodiscard]] auto arrow_left_rect() const -> math::Rect;
  [[nodiscard]] auto arrow_right_rect() const -> math::Rect;

  std::vector<std::string> labels_{};
  std::vector<std::string> keys_{};      ///< 与 labels_ 同序的业务 key（空 = 用 label 值）
  std::vector<char> modified_{};         ///< 修改点标记（与 labels_ 同序）
  std::vector<char> closable_{};         ///< 可关闭标记（与 labels_ 同序）
  mutable std::vector<float> widths_{};  ///< 每个标签项宽（含内边距），布局期缓存
  /// `widths_` 的**前缀和**（`offsets_[i]` = 第 i 个标签左缘相对标签区起点的 x）。
  ///
  /// 为何要它（2026-10-14，实测被规模门禁抓住）：`tab_rect(index)` 原本用
  /// `for (cursor < index)` 累加前面所有标签的宽——而 `paint_content` 对**每个** index
  /// 都调它，于是绘制是 **O(N²)**：50 个标签 0.212 ms → 1000 个 **2.437 ms**（比值 11.48）。
  /// 前缀和把 `tab_rect` 变成 O(1)，整帧回到线性。
  mutable std::vector<float> offsets_{};
  mutable float total_width_{0.0f};      ///< 标签条总宽（含项间距）
  std::size_t active_{0};
  float gap_{0.0f};         ///< 标签项间距（`metrics.space_xs`；可调：`tab_gap`）
  float tab_padding_{0.0f}; ///< 标签项左右内边距（可调：`tab_padding`）
  /// 活动胶囊（与 hover 底块）的圆角（可调：`tab_radius`）。
  ///
  /// 为何独立于 `style_.radius`：那一个量的是“组件本体”的圆角（透明背景，看不见），
  /// 而用户看到的圆角是**每个标签项底块**的——旧实现直接借 `metrics.radius_md`（10），
  /// 在 26~34px 高的胶囊上已经是“圆润的胶囊”，与旁边方正的标签不一致。
  float tab_radius_{0.0f};
  /// 是否由调用方**显式设过**紧凑度（设过之后 `apply_theme` 不再用主题 token 覆盖）。
  bool tab_padding_explicit_{false};
  bool tab_gap_explicit_{false};
  bool tab_radius_explicit_{false};
  int hover_index_{-1};     ///< 指针悬停项（-1 无）
  bool hover_add_{false};   ///< 「+」悬停（高亮它）
  int hover_trailing_{-1};  ///< 尾部动作钮悬停（-1 无）
  float scroll_offset_{0.0f};  ///< 横向滚动偏移（溢出时 > 0）
  bool show_add_{false};    ///< 尾部「+」是否显示
  float max_tab_width_{200.0f};  ///< 标签项最大宽度（≤0 = 不限；缺省 200）

  /// 尾部动作钮（自绘轻量按钮：图标 + 回调 + hover 提亮）。
  struct TrailingButton {
    std::string icon{};
    std::string tooltip{};
    std::function<void()> on_click{};
    bool enabled{true};
    /// **开关型**尾部钮的激活态（如 gbcode 的 Markdown 预览钮）。
    ///
    /// 为何需要：尾部钮原本只有「禁用 / hover / 常态」三态，于是把一个
    /// **持续状态**（预览开着）藏在 tooltip 文案里——用户看不到“它在生效”，
    /// 只能靠点一下画面变没变来判断。激活态与活动标签胶囊同一套 token
    ///（`primary_soft` 底 + `primary` 图标），三处同一个视觉语言。
    bool active{false};
    mutable bool hovered{false};
  };
  std::vector<TrailingButton> trailing_{};
  /// `begin/sync/finish_trailing_sync` 的轮次状态（见那组接口的说明）。
  bool trailing_sync_open_{false};
  std::size_t trailing_sync_used_{0U};
  /// 尾部自定义内容（重活入口；归 `children_` 所有，这里只持指针）。
  Element* trailing_content_{nullptr};

  /// 指示条相位（旧位置 → 新位置的矩形补间）。
  ///
  /// 为何用 `RectPhase` 而不是四个 `ScalarPhase`：指示条是一个**整体**
  /// 从旧位置滑到新位置，四个边必须共用同一个时钟与曲线
  /// （各持时钟会让“左边先动、右边跟牛”）。
  ///
  /// `mutable`：推进发生在 `resolve_indicator`（const，从 `paint_content` 调）。
  mutable RectPhase indicator_phase_;
  /// 上一次推进看到的帧时间（只用于识别“静态帧”——时间没往前走）。
  mutable double last_time_{0.0};
};

}  // namespace st::ui

// ── 自注册声明（`st/ui/core/component_registry.hpp`）───────────────────────
// 只声明导入函数；真正的登记在实现文件里（静态初始化在静态库中不可靠，
// 见 component_registry.hpp 文件头的实测记录）。
//
// ⚠ include 本头 + 调用 `st::ui::import_components<类名>()` 才真正可用；
//   `st/ui/components/all.hpp` 一次做完全部导入。
#include "st/ui/core/component_registry.hpp"

ST_UI_COMPONENT(::st::ui::Tabs, "Tabs")
