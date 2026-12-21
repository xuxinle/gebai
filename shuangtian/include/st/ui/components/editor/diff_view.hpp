#pragma once

/// 差异视图（两栏对照）：把两份文本并排显示、标出改动、支持逐块接受/还原。
///
/// ## 架构（2026-12-17 重写）
///
/// **编辑器文本 = 真实内容，一个字符都不多。** 对齐与行号显示是两件独立的机制：
///
/// | 关注点 | 机制 | 依据 |
/// |---|---|---|
/// | 配对 | `DiffModel` 的 `changes` / `unchanged` 区间 | IDEA `FairDiffIterable` |
/// | 行号 | `CodeEditor::set_line_mark` 写 `display_number` | IDEA `LineNumberConverter` |
/// | 垂直对齐 | `DiffModel::transfer_line`（边界对 + 线性插值） | IDEA `BaseSyncScrollable` |
///
/// ## 为什么不再有"填充行"
///
/// 重写前本组件往编辑器文本里塞空行来对齐两栏，于是"哪几行是填充"要同时被
/// 5 份数据描述（`text` / `numbers` / `real` / `marks` / 编辑器内部行标记），
/// 任何一处漏更新就是一个缺陷——实测出过 8 个（撤销后缺行变空行、凭空多行、
/// 点了打不进字…）。
///
/// 现在两侧编辑器各自只装真实文本，对齐靠**滚动同步**、行号靠**映射**。
/// 于是"填充行"这个概念不存在，那一类缺陷从架构上不可能发生。

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include <optional>

#include "st/ui/core/child_pool.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/editor/code_editor.hpp"
#include "st/ui/components/layout/split_view.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/text/diff_model.hpp"

namespace st::ui {

/// 差异视图的布局方式。
enum class DiffLayout : std::uint8_t {
  SideBySide = 0,   ///< 两栏并排（默认）
  Unified,          ///< 单栏统一视图（± 前缀）
};

class DiffView : public Element {
 public:
  /// 哪一侧（复用 `DiffModel` 的枚举）。
  using Side = st::ui::Side;

  DiffView();
  ~DiffView() override;
  DiffView(const DiffView&) = delete;
  auto operator=(const DiffView&) -> DiffView& = delete;

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "DiffView"; }
  [[nodiscard]] auto role() const noexcept -> Role override { return Role::Code; }

  // ———————————————————————— 内容 ————————————————————————

  /// 设定两侧文本（重新计算配对、重建行号与标记）。
  void set_texts(std::string old_text, std::string new_text)
      ;
  /// 同义（旧宿主更习惯的名字）。
  void set_diff_texts(std::string old_text, std::string new_text) {
    set_texts(std::move(old_text), std::move(new_text));
  }
  /// 同义（旧宿主用的名字；第三个参数是文档路径，供标题/语言推断）。
  ///
  /// `keep_numbers` 为兼容旧签名而保留：新实现不存"对齐填充行"，
  /// 也没有行号副本，因此它无实际作用（行号永远按各自真实行号算）。
  void set_full_texts(std::string old_text, std::string new_text, std::string path = {},
                      bool keep_numbers = false);
  /// 某一侧的真实文本（旧宿主名 `logical_text`）。
  ///
  /// 新实现里"逻辑文本"就是编辑器文本本身——没有填充行，两者不再有区别。
  /// 参数：`true` = 右（新）/ `false` = 左（旧）。
  [[nodiscard]] auto logical_text(bool right_side) const -> std::string;
  /// 只改一侧（保留另一侧与配对结果）。
  void set_side_text(Side side, std::string text);

  [[nodiscard]] auto old_text() const -> const std::string&;
  [[nodiscard]] auto new_text() const -> const std::string&;
  [[nodiscard]] auto model() const -> const DiffModel&;

  // ———————————————————————— 外观 ————————————————————————

  /// 字号（0 = 跟随主题）。
  void set_font_size(float size);
  [[nodiscard]] auto font_size() const noexcept -> float { return font_size_; }

  /// 语言（两侧共用）。
  void set_language(std::string name);
  void set_read_only(bool value);
  /// 两侧都可编辑（= 反转 `set_read_only(false)`；保留旧名便于宿主阅读）。
  void set_both_sides_editable(bool value) { set_read_only(!value); }

  // ———————————————————————— 导航与操作 ————————————————————————

  /// 无改动块的哨兵值。
  static constexpr std::size_t kNoHunk = static_cast<std::size_t>(-1);

  /// 跳到下一个/上一个改动块。返回是否移动了。
  auto goto_next_change() -> bool;
  auto goto_previous_change() -> bool;
  /// 同义（旧宿主用的名字："hunk" = 改动块）。
  auto next_hunk() -> bool { return goto_next_change(); }
  auto previous_hunk() -> bool { return goto_previous_change(); }
  /// 跳到第 `index` 个改动块。越界返回 false。
  auto goto_hunk(std::size_t index) -> bool;
  /// 当前改动块下标（0 起；无改动返回 `kNoHunk`）。
  [[nodiscard]] auto current_change() const -> std::size_t;
  /// 同义（旧宿主名字）。
  [[nodiscard]] auto current_hunk() const -> std::size_t;
  [[nodiscard]] auto change_count() const -> std::size_t;
  [[nodiscard]] auto hunk_count() const -> std::size_t { return change_count(); }

  /// 把第 `index` 块从左栏应用到右栏（`Side::Right` = 接受新版本）。
  ///
  /// 走编辑器的撤销栈——用户按 Ctrl+Z 能撤回这次接受。
  auto accept_change(std::size_t index) -> bool;
  /// 把第 `index` 块从右栏还原到左栏。
  auto revert_change(std::size_t index) -> bool;

  /// 把**当前块**从对侧覆盖到 `target` 侧（自带操作栏的"接受"按钮用它）。
  ///
  /// 与 `accept_change` 的分工：那个是"左侧→右侧"的定向操作（固定语义），
  /// 本方法按 `target` 决定方向，并额外触发 `on_accept_hunk`（宿主据此回写状态）。
  auto accept_hunk_to(Side target) -> bool;

  /// 交换两侧文本（自带操作栏的"交换"按钮用它）。触发 `on_swap_sides`。
  auto swap_sides() -> bool;

  /// 侧边改动计数（供标题栏显示 `+12 −3`）。
  [[nodiscard]] auto additions() const -> std::size_t;
  [[nodiscard]] auto deletions() const -> std::size_t;

  // ———————————————————————— 自带操作栏 ————————————————————————

  /// 顶部操作栏里要显示哪些项（按位组合）。
  ///
  /// 为何是**组件自带**而不是宿主摆按钮：导航（上一处/下一处）、交换两侧、
  /// 接受差异都是**差异语义**的操作，每个宿主都要一份；摆在外面就是同一件事
  /// 在两个地方各实现一遍（devtools 的 `page_diff.cpp` 里那句注释即此意）。
  /// 数据来源类（打开文件/清空/粘贴）不属于差异语义，仍归宿主。
  enum class ToolbarItem : std::uint8_t {
    None = 0,
    Summary = 1U << 0U,    ///< `+12 −3` 统计
    Navigation = 1U << 1U, ///< 上一处 / 下一处 + 当前位置
    Swap = 1U << 2U,       ///< 交换两侧
    Accept = 1U << 3U,     ///< 接受当前块
    All = Summary | Navigation | Swap | Accept,
  };

  /// 设置操作栏项（会同步顶部留白高度）。
  /// 位运算（`ToolbarItem` 是可组合的开关集）。
  friend constexpr auto operator|(ToolbarItem a, ToolbarItem b) noexcept -> ToolbarItem {
    return static_cast<ToolbarItem>(static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b));
  }
  friend constexpr auto operator&(ToolbarItem a, ToolbarItem b) noexcept -> ToolbarItem {
    return static_cast<ToolbarItem>(static_cast<std::uint8_t>(a) & static_cast<std::uint8_t>(b));
  }
  /// `(items & ToolbarItem::X) == ToolbarItem::X` 的可读写法。
  [[nodiscard]] static constexpr auto has(ToolbarItem items, ToolbarItem bit) noexcept -> bool {
    return (items & bit) == bit;
  }

  void set_toolbar_items(ToolbarItem items);
  [[nodiscard]] auto toolbar_items() const noexcept -> ToolbarItem { return toolbar_items_; }

  /// 能力开关（**默认全部关闭**，由宿主决定要不要）。
  ///
  /// 为何默认关：不同宿主对"能不能改"的语义不同（只读预览 vs 可写编辑器），
  /// 能力与默认值在组件，用不用、怎么接由宿主决定。
  void set_hunk_navigation(bool value) noexcept { hunk_navigation_ = value; }
  [[nodiscard]] auto hunk_navigation() const noexcept -> bool { return hunk_navigation_; }

  void set_swappable(bool value) noexcept { swappable_ = value; }
  [[nodiscard]] auto swappable() const noexcept -> bool { return swappable_; }

  /// 行号是否靠**中缝**（两栏行号都贴中间，像 IDEA 的并排对比）。
  void set_line_numbers_inside(bool value);
  [[nodiscard]] auto line_numbers_inside() const noexcept -> bool { return line_numbers_inside_; }

  /// 是否在中缝提供"接受对侧差异"的按钮。
  void set_accept_hunks(bool value) noexcept { accept_hunks_ = value; }
  [[nodiscard]] auto accept_hunks() const noexcept -> bool { return accept_hunks_; }

  /// `set_full_texts` 是否已经生效过（宿主用它决定"要不要再灌一次"）。
  ///
  /// 存在的理由（devtools 实测）：`set_full_texts` 每次都会重算并**重置滚动**，
  /// 所以不能每帧无条件调；但只用"数据版本号"也不行——切页签会销毁重建元素树，
  /// 版本号相等而新实例从没被灌过，两栏就一片空白。
  [[nodiscard]] auto full_texts_enabled() const noexcept -> bool { return full_texts_enabled_; }

  // ———————————————————————— 外观开关 ————————————————————————

  void set_layout(DiffLayout layout);
  [[nodiscard]] auto layout() const noexcept -> DiffLayout { return layout_; }

  void set_show_hunk_separators(bool value) noexcept { show_separators_ = value; }
  [[nodiscard]] auto show_hunk_separators() const noexcept -> bool { return show_separators_; }

  void set_show_header(bool value);
  [[nodiscard]] auto show_header() const noexcept -> bool { return show_header_; }

  void set_show_overview(bool value) noexcept { show_overview_ = value; }
  [[nodiscard]] auto show_overview() const noexcept -> bool { return show_overview_; }

  /// 跳到第一个改动块（聚焦"从差异开始看"的场景）。
  void request_focus_first_hunk() { (void)goto_hunk(0); }

  /// 内容变化回调（接受/还原/直接编辑后触发）。
  std::function<void()> on_change{};
  /// 文本被编辑的回调（参数 = 被编辑那一栅的**全文**）。
  ///
  /// 与 `on_change` 的分工：`on_change` 无参（“有事发生了，你自己去看看”），
  /// 本回调带全文。
  ///
  /// ⚠ **不知道是哪一栅时不要用它** —— 两个栅被编辑都会触发它，而它不告诉你是哪边。
  /// 旧宿主（gbcode / devtools）把它当“右栅变了”用，结果是**编辑左栅也写进右栏**；
  /// 而它曾经还有第二个坑：**声明了但组件里一次都不调**（只在注释里写着
  /// “由组件自己调”）——那等于任何依赖它的宿主都**静默失效**，
  /// 表现为“右侧永远是空文本”（实测 gbcode 摘要 `+0 −3`）。
  ///
  /// 新代码请直接用下面两个分侧回调（它们一定有调用点）。
  std::function<void(std::string_view)> on_text_edit{};
  /// 分侧版本：只在**左/右**栏被编辑时触发（宿主据此区分"改了旧版/新版"）。
  /// **这是有方向的编辑的首选接口**：两栏各调各的，不会互相污染。
  std::function<void(std::string_view)> on_left_text_edit{};
  std::function<void(std::string_view)> on_right_text_edit{};
  /// 当前改动块变化的回调（参数 = 新的下标；无改动时为 `kNoHunk`）。
  std::function<void(std::size_t)> on_hunk_change{};

  /// 接受某一块后的回调：`(块下标, 是否应用到了左侧, 被改动那一侧的全文)`。
  ///
  /// 宿主**必须**把全文写回自己的状态——否则下一帧 `set_full_texts`
  /// 会把界面拽回旧内容（devtools 的 `page_diff.cpp` 里记着这条）。
  std::function<void(std::size_t, bool, std::string_view)> on_accept_hunk{};

  /// 交换两侧后的回调：`(新的左全文, 新的右全文)`。
  std::function<void(std::string_view, std::string_view)> on_swap_sides{};

  // ———————————————————————— Element ————————————————————————

  void measure(const RenderContext& context, const Constraints& constraints) override;
  void arrange(const RenderContext& context, math::Rect rect) override;
  void paint_content(const RenderContext& context, raster::Surface& canvas) const override;
  /// 重写 `paint_impl` 的唯一目的：**在子节点之后**再画一层中缝连线。
  ///
  /// 为什么不能用 `paint_content`：它在子节点（两个编辑器）**之前**执行，
  /// 画出来的东西会被编辑器整块盖住（实测：中缝连线完全不显示）。
  /// IDEA 的 `DiffDividerDrawUtil` 也是合成在编辑器**之上**的那一层。
  void paint_impl(const RenderContext& context, raster::Surface& canvas) const override;
  auto on_event(const RenderContext& context, Event& event) -> bool override;
  void apply_theme(const Theme& theme) override;
  [[nodiscard]] auto get_property(std::string_view name) const
      -> std::optional<std::string> override;
  [[nodiscard]] auto property_names() const -> std::vector<std::string_view> override;
  [[nodiscard]] auto readonly_property_names() const -> std::vector<std::string_view> override;

  // ———————————————————————— 子元素 ————————————————————————

  /// 编辑器是**子元素**（构造时真的 `add_child` 进元素树，不搞"内嵌自绘"）。
  ///
  /// 为何这样分：两侧编辑器需要能独立获得焦点、响应键盘、被控制通道按 id 查询。
  /// 若把它们的绘制揉进 `paint_content`，这些能力全都要重新实现一遍。
  ///
  /// ⚠ **不要在这里再声明一个 `children()` 返回 `vector<Element*>`**。
  /// `Element::children()` 是**非虚的存储访问器**（返回 `children_` 容器），
  /// 基类的画树/命中/事件都走它。曾经本类声明了同名函数返回裸指针数组，
  /// 看着"提供了子元素"，实际两个编辑器**从未进过元素树**——
  /// 症状是 `DiffView` 区域里只有一条分隔缝，两栏全空
  ///（`find CodeEditor` 返回 0 个）。子元素请用 `add_child` 真正挂上。
  [[nodiscard]] auto editor(Side side) -> CodeEditor*;

 private:
  /// 工具栏上的按钮（命中测试与绘制共用的标识）。
  /// 工具栏按钮。
  ///
  /// `AcceptLeft` / `AcceptRight` 拆成两个（IDEA 的做法）：
  /// 一个"接受"按钮说不清**方向**——是把我这边给对方，还是把对方给我？
  /// 拆成 `←`（搬到左侧）/ `→`（搬到右侧）后方向自明。
  enum class ToolbarButton : std::uint8_t { Previous, Next, Swap, AcceptLeft, AcceptRight };

  /// 工具栏带子高度（0 = 不占位）。
  [[nodiscard]] auto toolbar_height() const -> float;
  /// 内容区顶（= 工具栏之下）。编辑器在它下面。
  [[nodiscard]] auto content_top() const -> float;
  /// 某按钮的矩形（不在工具栏里时返回空矩形）。
  ///
  /// 依赖 `summary_width_`（摘要文本宽）：那只能在绘制时算（需要 `TextPort`），
  /// 所以按钮位置**在绘制那一帧确定**。首帧之前摘要宽为 0，导航按钮会临时
  /// 贴左——首帧就会画一次摘要，因此实际看不到这个中间态。
  [[nodiscard]] auto toolbar_button_rect(ToolbarButton button) const -> math::Rect;
  /// 工具栏按钮的复用池（key = 按钮身份，如 `diff-toolbar-prev`）。
  ChildPool toolbar_buttons_;
  /// 最近一次 `apply_theme` 的主题快照。
  ///
  /// 用途：内容变化时（`rebuild_marks`）要按主题取差异色，而那时没有
  /// `RenderContext`。存一份是最小代价——主题变化频率低，且本来就要往下传。
  Theme theme_snapshot_{};
  /// 中缝上"接受对侧"标记的矩形（`paint_toolbar` 每次填写；空 = 当前位置没有块）。
  ///
  /// 为何要在绘制时回填：它落在**改动块**的 Y 上，而那是"行号 × 行高 − 滚动量"，
  /// 只有绘制帧有这些值（与 `CodeEditor` 里 `last_v_bar_rect_` 同一手法）。
  mutable math::Rect accept_mark_rect_{};
  /// 画工具栏（摘要 / 导航 / 交换 / 接受）。
  void paint_toolbar(const RenderContext& context, raster::Surface& canvas) const;
  /// 让 `style().padding.top` 与当前工具栏高度一致（开关变化后调）。
  void sync_toolbar_padding();
  /// 按当前状态重建/复用工具栏按钮（**真实 `Button` 子元素**，不自绘）。
  void sync_toolbar_buttons(const RenderContext& context);
  /// 装/卸两侧 gutter 上的"接受对侧"箭头（IDEA `SimpleDiffViewerHighlighters`）。
  void install_gutter_arrows();
  /// 把"本侧缺失内容"的位置交给编辑器的**行间分隔线**能力。
  void apply_separators_to_editor(Side side, CodeEditor& editor);
  /// 编辑后就地重算模型与标记（**不回灌文本**，见实现里的说明）。
  void refresh_diff_from_editors();
  /// 画中缝上的**缺失块连线**（IDEA `DiffDividerDrawUtil` 的 `DividerPolygon`）。
  void paint_divider_links(const RenderContext& context, raster::Surface& canvas) const;

  /// 工具栏高度常量：与 `Button` 的小号档一致，避免自己发明尺寸。
  static constexpr float kToolbarHeight = 28.0F;
  static constexpr float kToolbarPad = 8.0F;
  static constexpr float kToolbarGap = 6.0F;
  static constexpr float kToolbarButtonSize = 20.0F;

  /// 滚动同步的**防重入**标志。
  ///
  /// 一侧滚动 → 设置对侧 → 对侧触发 `on_scroll` → 又设回来 …
  /// 不拦会无限往返。这类回调环靠一个布尔位解决，不要用"比较浮点是否相等"
  /// （`scroll_to_line` 内部会夹取/取整，设进去的值和读出来的不一定相同）。
  bool syncing_{false};

  // —— 自带操作栏与能力开关 ——
  ToolbarItem toolbar_items_{ToolbarItem::All};
  bool hunk_navigation_{true};
  bool swappable_{true};
  bool line_numbers_inside_{false};
  bool accept_hunks_{false};
  /// `set_full_texts` 至少生效过一次（宿主据它决定要不要重灌）。
  bool full_texts_enabled_{false};

  struct Impl;
  std::unique_ptr<Impl> impl_;

  /// 分隔容器（可拖动调整两栏比例）——IDEA 的 `DiffSplitter`。
  ///
  /// 结构与 IDEA 一致：`DiffView` 持有 toolbar + splitter，
  /// splitter 的两个面板里各放一个编辑器。
  SplitView* split_{nullptr};
  /// 两侧编辑器：**观察指针**（所有权在元素树里）。
  ///
  /// 为何不是 `unique_ptr`：它们必须通过 `add_child` 落到元素树，
  /// 否则画树/命中/事件/布局都不会遍历到（见构造函数里的说明）。
  CodeEditor* left_{nullptr};
  CodeEditor* right_{nullptr};
  DiffModel model_{};
  std::size_t current_{0};
  float font_size_{0.0F};
  std::string path_{};
  DiffLayout layout_{DiffLayout::SideBySide};
  bool show_separators_{true};
  bool show_header_{false};
  bool show_overview_{false};

  void rebuild_marks();
  void sync_scroll(Side master);
  void apply_marks_to_editor(Side side, CodeEditor& editor);
};

}  // namespace st::ui

#include "st/ui/core/component_registry.hpp"
ST_UI_COMPONENT(::st::ui::DiffView, "DiffView")
