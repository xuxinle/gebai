#pragma once

/// 菜单组件（`DESIGN.md` §4.5）：`MenuBar`（顶部菜单栏）与 `ContextMenu`（右键上下文菜单）。
///
/// 数据是声明式的（`Menu`/`MenuItem` 嵌套结构），视觉是自绘的（不产生子 Element）：
/// 面板 = `surface` 底 + `shadow_md` + `radius_md`，条目行高 32（与列表项 40 同视觉语言），
/// hover `surface_alt`、键盘选中 `primary_soft`，选中态在面板打开期间由键盘导航维护。
///
/// 挂载模型（要点）：
/// - `MenuBar` 只画"标题条"；点开某个标题时由**调用方**把 `open_menu(index)` 返回的
///   下拉面板以 `UiRoot::add_overlay(panel, OverlayLayout::Stack)` 挂上（面板定位到
///   标题下方已由 `MenuBar` 计算好，面板 `bounds` 即最终位置）。这样面板天然盖在
///   内容之上、键盘事件先于焦点元素（浮层派发），且 MenuBar 无需持有 UiRoot 反指。
/// - `ContextMenu::make(anchor, items)` 工厂构造后以 `OverlayLayout::FillViewport`
///   挂载：面板矩形外不拦截命中（`intercepts_input`/`hit_test` 双口径），点击面板外
///   或按 Esc 触发 `on_close`（由调用方摘除 overlay）。
///
/// 依赖纪律：文本经 `context.text`（空则 `NullTextPort`）；颜色/字号/圆角一律取
/// `context.theme` token；勾选标记与展开三角用 canvas 路径自绘（不依赖字体图标）。

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <optional>

#include "st/math/geometry.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/style/theme.hpp"

namespace st::ui {

/// 菜单条目（可递归：`children` 非空表示有子菜单；本版子面板展开一层）。
struct MenuItem {
  std::string id{};
  std::string label{};
  bool separator{false};  ///< 分隔线（其余字段忽略）
  bool checked{false};    ///< 左侧画勾
  std::vector<MenuItem> children{};

  /// 相等（`MenuPanel::set_items` 的早退判据——声明式每帧重设，内容没变就不动）。
  /// 只比**可感知字段**（id/label/separator）：checked 由宿主随业务重算，
  /// children 尚无交互实现（不参与——改它不影响当前可感知行为）。
  friend bool operator==(const MenuItem& a, const MenuItem& b) {
    return a.id == b.id && a.label == b.label && a.separator == b.separator;
  }
};

/// 菜单栏的顶级菜单（标题 + 条目）。
struct Menu {
  std::string id{};
  std::string label{};
  std::vector<MenuItem> items{};

  /// 相等（`MenuBar::set_menus` 的早退判据——声明式每帧重设，内容没变就不动）。
  /// 只比可感知字段（id/label/separator），children 不参与：子菜单尚无交互实现。
  friend bool operator==(const Menu& a, const Menu& b) {
    if (a.id != b.id || a.label != b.label || a.items.size() != b.items.size()) return false;
    for (std::size_t index = 0; index < a.items.size(); ++index) {
      const MenuItem& x = a.items[index];
      const MenuItem& y = b.items[index];
      if (x.id != y.id || x.label != y.label || x.separator != y.separator) return false;
    }
    return true;
  }
};

/// 下拉/弹出面板共享的条目绘制与键盘导航（自绘；高 32）。
class MenuPanel : public Element {
 public:
  static constexpr float kItemHeight{32.0f};
  static constexpr float kItemPaddingX{12.0f};
  static constexpr float kMinPanelWidth{160.0f};
  /// 勾选/图标位宽（左侧固定列；无勾也占位，文本才对得齐）。
  ///
  /// **测量与绘制必须引用同一个常量**：两侧各写一份魔法数字时，
  /// 少算这个位宽会让每个条目都被截掉 16px（实测代价见 `paint_content`）。
  static constexpr float kCheckSlotWidth{16.0f};
  /// 面板宽度上限（自适应，按最宽条目算）。
  ///
  /// 它只是**保护上限**（防止一条错到离谱的条目把菜单拉到满屏宽），
  /// 不应成为常见标签的“截断器”：280px 装不下中文长条目
  /// （实测「强制删除（丢未合并提交）」被截成「强制删除（丢未合并提…」），
  /// 而菜单被截断比菜单略宽难受得多——后者只是多占点空间。
  static constexpr float kMaxPanelWidth{420.0f};

  explicit MenuPanel(std::vector<MenuItem> items);

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "MenuPanel"; }
  [[nodiscard]] auto role() const noexcept -> Role override { return Role::Menu; }

  /// 面板定位（锚定在菜单标题正下方；由 `ContextMenu`/`MenuBar` 计算后调用）。
  void set_anchor(math::Rect anchor_rect);
  [[nodiscard]] auto anchor_rect() const noexcept -> math::Rect { return anchor_; }
  /// **惰性锚点**：每次布局时调用它取锚点矩形（而不是在 `set_anchor` 时拍死）。
  ///
  /// 为什么需要：声明式重建发生在**测量之前**，那时 `MenuBar::title_widths_` 还是空，
  /// 直接 `set_anchor(title_rect(i))` 会得到 `x=栏左, width=0`——面板永远停在最左边
  ///（实测用户报「菜单激活列表要跟随菜单按钮的位置」）。回调在布局时求值，
  /// 拿到的必然是本轮的真实标题矩形。
  void set_anchor_source(std::function<math::Rect()> source);
  /// 属性面：`anchor`（`x,y,w,h`）——自动化核“面板跟不跟随按钮”用。
  /// 不读它就只能从视觉树反推，而视觉树里浮层宿主的矩形会干扰判断。
  [[nodiscard]] auto get_property(std::string_view name) const
      -> std::optional<std::string> override;
  [[nodiscard]] auto property_names() const -> std::vector<std::string_view> override;
  /// 动作面：`activate_item`（参数=item id）——自动化按键精确驱动，与鼠标
  /// Click 同链（`on_activate` → `on_close`，高亮跟选）；未知 id 如实 false，
  /// 分隔线不参与。与既有下标激活（Click 坐标 / Enter 键盘）共存。
  [[nodiscard]] auto invoke_action(std::string_view action, std::string_view argument)
      -> bool override;

  [[nodiscard]] auto item_count() const noexcept -> std::size_t;
  [[nodiscard]] auto item_id(std::size_t index) const -> std::string_view;
  /// 替换条目清单（越界的高亮夹回合法值并重排）。
  ///
  /// 为何需要（2026-10-06，来自 gbcode 右键菜单实战）：面板的条目原本只能在
  /// 构造时给（`MenuPanel(items)`），而声明式创建路径要求**无参构造**——
  /// 于是“同 key 复用宿主面板、只在打开时填条目”这条路走不通（只能整块重建，
  /// 面板内的高亮/尺寸缓存全丢）。有了它，两种创建路径共用同一个更新入口。
  void set_items(std::vector<MenuItem> items);
  /// 键盘导航选中序号（无选中为 `kNoIndex`）。
  [[nodiscard]] auto highlighted() const noexcept -> std::size_t { return highlighted_; }
  /// 高亮移动（跳过分隔线；越界夹取；`notify` 触发 hover 视觉刷新）。
  void set_highlighted(std::size_t index);

  /// 条目行矩形（命中/测试；`arrange` 后有效）。
  [[nodiscard]] auto item_rect(std::size_t index) const -> math::Rect;

  void apply_theme(const Theme& theme) override;
  void measure(const RenderContext& context, const Constraints& constraints) override;
  void arrange(const RenderContext& context, math::Rect rect) override;
  void paint_content(const RenderContext& context, raster::Surface& canvas) const override;
  auto on_event(const RenderContext& context, Event& event) -> bool override;
  [[nodiscard]] auto semantics_text() const -> std::string override;
  [[nodiscard]] auto semantics_flags() const -> SemanticsFlags override;

  /// 条目激活（点击或 Enter）：参数为条目在面板中的序号。
  std::function<void(std::size_t)> on_activate{};
  /// 关闭请求（Esc / 点击面板外 / 激活条目后）：面板应被摘除，调用方决定。
  std::function<void()> on_close{};

  /// 无选中哨兵。
  static constexpr std::size_t kNoIndex{static_cast<std::size_t>(-1)};

 private:
  [[nodiscard]] auto item_at_point(math::Point point) const -> std::size_t;

  std::vector<MenuItem> items_{};
  math::Rect anchor_{};
  /// 惰性锚点来源（见 `set_anchor_source`）：非空时每次布局都重新求值。
  std::function<math::Rect()> anchor_source_{};
  std::size_t highlighted_{kNoIndex};
  float item_height_{kItemHeight};
};

/// 顶部菜单栏：水平排布顶级标题（高 32、hover `surface_alt`、点击打开下拉）。
///
/// 打开模型：`on_open_menu(index)` 回调里调用方取 `make_panel(index)` 造面板、
/// `add_overlay` 挂载；面板自身的 `on_activate`/`on_close` 由调用方接线。
/// 键盘：聚焦后 ←→ 切换标题、Enter/ArrowDown 打开当前标题的面板。
class MenuBar : public Element {
 public:
  static constexpr float kBarHeight{32.0f};
  static constexpr float kTitlePaddingX{12.0f};
  /// 悬浮/展开**高亮块**相对标题矩形的上下内缩（见 `highlight_rect`）。
  /// 非 0 才能与容器底边的分隔线共存——撑满会把线盖掉（实测断口 46 逻辑 px）。
  ///
  /// 4 → **2**（2026-10-21，按 IDEA 新 UI 调）：内缩 4 时块高 32、文字高约 15，
  /// 块上下各多出 8px 空白——用户看到“文字偏上、块偏下”其实是块太高、上下留白过大。
  /// 收窄到 2 后块更高（36）、几乎贴满菜单栏高度，文字在块里视觉居中。
  /// 底边仍留 2（避让分隔线，断口问题见 `highlight_rect` 注释）。
  static constexpr float kHighlightInsetY{2.0f};

  MenuBar();

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "MenuBar"; }
  [[nodiscard]] auto role() const noexcept -> Role override { return Role::Menu; }

  /// 整表替换。
  void set_menus(const std::vector<Menu>& menus);
  [[nodiscard]] auto menu_count() const noexcept -> std::size_t { return menus_.size(); }
  [[nodiscard]] auto menu_label(std::size_t index) const -> std::string_view;
  [[nodiscard]] auto menu_id(std::size_t index) const -> std::string_view;
  /// 顶级标题矩形（命中/锚定；arrange 后有效）。
  [[nodiscard]] auto title_rect(std::size_t index) const -> math::Rect;
  /// 当前悬停的标题序号（`kNoIndex` = 无）。自动化核“移动是否到达菜单栏”用——
  /// 面板开着时它能被更新，才说明屏障没有把 `MouseMove` 吞掉。
  [[nodiscard]] auto hover_index() const noexcept -> int { return hover_index_; }
  /// 高亮块（悬浮/展开的底色）——比 `title_rect` 上下内缩，不碰容器边框。
  [[nodiscard]] auto highlight_rect(const math::Rect& title) const -> math::Rect;
  /// 当前打开的菜单序号（无打开为 `kNoIndex`；由 `set_open_index` 维护）。
  [[nodiscard]] auto open_index() const noexcept -> std::size_t { return open_index_; }
  void set_open_index(std::size_t index);

  /// 为第 `index` 个菜单造下拉面板（已锚定到标题下方、接线 `on_activate`/`on_close`）。
  /// 激活转发到 `on_action(menu_id, item_id)`；面板打开期间 `open_index_` 由本类维护
  /// （面板 on_close 时自动清 `open_index_`，摘除 overlay 仍由调用方完成）。
  [[nodiscard]] auto make_panel(std::size_t index) -> std::unique_ptr<MenuPanel>;
 /// 把面板重新绑定到第 `index` 项（**条目 + 回调 + 锚点同进同出**）。
 ///
 /// 菜单栏只有**一个**下拉面板，切换菜单时调它。三样必须一起刷——实测各漏过一遍：
 /// 漏锚点 ⇒ 面板不跟随按钮；漏回调 ⇒ 执行上一个菜单的动作；漏条目 ⇒ 显示旧内容。
 void bind_panel(MenuPanel& panel, std::size_t index);

  void apply_theme(const Theme& theme) override;
  void measure(const RenderContext& context, const Constraints& constraints) override;
  void paint_content(const RenderContext& context, raster::Surface& canvas) const override;
  auto on_event(const RenderContext& context, Event& event) -> bool override;
  void activate() override;
  [[nodiscard]] auto semantics_text() const -> std::string override;
  [[nodiscard]] auto semantics_flags() const -> SemanticsFlags override;

  /// 菜单动作回调（顶级菜单 id + 条目 id；分隔线不会激活）。
  std::function<void(const std::string&, const std::string&)> on_action{};
  /// 标题被点击/键盘打开/悬停切换（调用方在此 `make_panel` + `add_overlay`）。
  ///
  /// **先关旧后开新**：实现会在调用前把 `open_index_` 改到目标标题并触发
  /// `on_menu_close`（若有旧面板），因此调用方只需“尽掉当前面板 + 挂上新面板”。
  std::function<void(std::size_t)> on_open_menu{};
  /// 下拉面板关闭请求（激活条目 / Esc / 点面板外 / 点菜单栏空白）：调用方应尽除面板。
  /// 不接它 = 关闭路径彻底静默（面板留在屏上）。
  std::function<void()> on_menu_close{};

  /// 请求关闭当前打开的下拉面板（外部关闭源的**公开入口**：点面板外、窗口失焦…）。
  ///
  /// 为什么要暴露：`on_menu_close` 是**出向**回调（面板告诉调用方“我关了”），
  /// 而“点面板外”这类由 **overlay 宿主**发现的手势需要一个**入向**入口——
  /// 宿主与 MenuBar 共同构成“下拉菜单”这一个交互体，它得有个名字。
  void close_panel() {
    if (open_index_ == kNoIndex) return;
    set_open_index(kNoIndex);
    if (on_menu_close) on_menu_close();
  }

  static constexpr std::size_t kNoIndex{static_cast<std::size_t>(-1)};

 private:
  std::vector<Menu> menus_{};
  std::vector<float> title_widths_{};  ///< 布局缓存（measure 期算好）
  std::size_t open_index_{kNoIndex};
  int hover_index_{-1};
};

/// 右键上下文菜单：`FillViewport` overlay 形态，面板锚定到屏幕坐标。
///
/// 拦截语义（dismiss barrier，与 Flutter modal barrier / Web overlay-backdrop 同款）：
/// - 鼠标按下/点击：全视口拦截——面板内走条目激活，面板外触发 `on_close` 并消费
///   （框架无事件捕获机制，只有拦下这次点击才能可靠地「点外关闭」）；
/// - 鼠标移动：面板外穿透（`on_event` 返回 false，下层 hover 照带）；
/// - Esc → `on_close`；↑↓/Enter 转面板键盘导航；
/// - 定位：优先锚点右下展开；越出视口时向左/上翻转（仍越界则夹入）。
class ContextMenu : public Element {
 public:
  /// 关闭请求（Esc / 面板外点击 / 条目激活后）：由调用方摘除 overlay。
  std::function<void()> on_close{};

  /// 工厂：`anchor` 为期望的面板左上角（通常是鼠标位置）。
  [[nodiscard]] static auto make(math::Point anchor, std::vector<MenuItem> items)
      -> std::unique_ptr<ContextMenu>;

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "ContextMenu"; }
  [[nodiscard]] auto role() const noexcept -> Role override { return Role::Menu; }

  /// 面板内条目面板（非拥有指针，生命周期随本元素）。
  [[nodiscard]] auto panel() noexcept -> MenuPanel* { return panel_; }
  [[nodiscard]] auto panel() const noexcept -> const MenuPanel* { return panel_; }

  /// dismiss barrier：全 bounds 拦截（面板外点击要能到这儿才能转关闭，见类注释）。

  void apply_theme(const Theme& theme) override;
  void measure(const RenderContext& context, const Constraints& constraints) override;
  void arrange(const RenderContext& context, math::Rect rect) override;
  void paint_content(const RenderContext& context, raster::Surface& canvas) const override;
  auto on_event(const RenderContext& context, Event& event) -> bool override;

  /// 构造公开（`make` 工厂仍提供，两者等价）。
  ContextMenu(math::Point anchor, std::vector<MenuItem> items);

  // —— 条目面（**转发给内部面板**）——
  //
  // 为何要转发：菜单条目的正确派发口是 **id**（分隔线占数组下标，按序号派发
  // 会错位到别的条目——“点重命名却删了文件”就是这么发生的）。不把这条链路
  // 暴露到控制通道，就无法在**真应用**上验证它到底走对了没。
  [[nodiscard]] auto get_property(std::string_view name) const
      -> std::optional<std::string> override;
  [[nodiscard]] auto property_names() const -> std::vector<std::string_view> override;
  [[nodiscard]] auto invoke_action(std::string_view action, std::string_view argument)
      -> bool override;

  math::Point anchor_{};
  MenuPanel* panel_{nullptr};             ///< 非拥有（指向 owned_panel_）
  std::unique_ptr<MenuPanel> owned_panel_{};  ///< 拥有（不走 add_child，免 Flex 挪位）
};

}  // namespace st::ui

// ── 自注册声明（`st/ui/core/component_registry.hpp`）───────────────────────
// 只声明导入函数；真正的登记在实现文件里（静态初始化在静态库中不可靠，
// 见 component_registry.hpp 文件头的实测记录）。
//
// ⚠ include 本头 + 调用 `st::ui::import_components<类名>()` 才真正可用；
//   `st/ui/components/all.hpp` 一次做完全部导入。
#include "st/ui/core/component_registry.hpp"

ST_UI_COMPONENT_WITH(::st::ui::MenuPanel, "MenuPanel", std::make_unique<::st::ui::MenuPanel>(std::vector<::st::ui::MenuItem>{}))
ST_UI_COMPONENT(::st::ui::MenuBar, "MenuBar")
ST_UI_COMPONENT_WITH(::st::ui::ContextMenu, "ContextMenu", std::make_unique<::st::ui::ContextMenu>(::st::math::Point{},
        std::vector<::st::ui::MenuItem>{}))
