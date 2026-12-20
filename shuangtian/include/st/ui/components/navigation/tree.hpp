#pragma once

/// 组件库 B · 树（`Tree`）：文件树/导航树的自绘组件（无子 Element，扁平数组驱动）。
///
/// 数据契约：调用方维护「**可见行**扁平数组」——收起的子树不进数组（展开状态由数据
/// 表达，本组件不持有层级）。刷新用 `sync_nodes`（按 key 对齐：同 key 视为同一行，
/// 选中态跟 key 走而不是索引），语义与 `List::sync_items` 同源。
///
/// 懒加载：点击目录行（或 → 键展开）只触发 `on_toggle(key, expanded)`，由调用方
/// `list_dir` 后重新 `sync_nodes` 追加子节点行——大工程首屏不卡。
///
/// 视觉（与 `List` 同规格）：行高 26（默认密度，宿主可用 `set_row_height` 改）、
/// `radius_sm`、hover `surface_alt`、选中 `primary_soft` + 左侧 2px `primary` 指示条。
///
/// 行首是**固定格子列**：目录行第一格放展开指示（收起 `chevron-right`、展开
/// `chevron-down`），`TreeNode::icon` 非空再占一格；文件行首格放图标。**格子数只
/// 取决于数据**（有无箭头/图标），与“这格画没画东西”无关——所以同一 `depth` 的
/// 目录与文件文字列对齐（`lead_slot_count`）。行内容随 `depth` 缩进（每级 14px）。
///
/// 交互：点击目录行 toggle（`on_toggle`）；点击文件行选中（`on_select`）；
/// 键盘 ↑/↓ 移动选中（可见行间）、Enter 激活（文件=选中、目录=toggle）、
/// ←/→ 收起/展开（目录行）。

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "st/math/geometry.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/style/theme.hpp"

namespace st::ui {

/// 一行树数据（扁平数组元素；`key` 是业务身份，同 key 视为同一行）。
struct TreeNode {
  std::string key{};
  std::string label{};
  bool expanded{false};  ///< 目录当前是否展开（数据表达状态，组件不改写）
  bool is_dir{false};    ///< 目录行（有展开指示、点击 toggle）；文件行点击选中
  int depth{0};          ///< 缩进深度（每级 16px）
  /// 行首图标（`ui::Icon` 的名字，空 = 不画）。
  ///
  /// 为何放在数据里而不是让宿主自己拼：行内容是**组件自绘**的（行矩形、缩进、
  /// 悬停/选中底色都在 `paint_content` 里），宿主要插一个图标进去只能去改
  /// 缩进常量——那会把“数据”揉进“样式”。把名字交给组件，图标宽度/位置/着色
  /// 由组件按行高统一决定，文件树看着才整齐。
  std::string icon{};
  /// 图标着色档位（区分“文件夹”与“文件”的语气）；缺省 Muted。
  std::optional<Tone> icon_tone{};
};

class Tree : public Element {
 public:
  /// 默认行高（桌面文件管理器的密度量级；旧值 40 太松——用户报“条目间距太大”）。
  static constexpr float kRowHeight{26.0f};
  static constexpr float kDefaultRowHeight{kRowHeight};
  static constexpr float kIndentStep{14.0f};
  static constexpr float kIndicatorWidth{2.0f};
  static constexpr float kChevronSize{12.0f};
  /// 无选中哨兵（与 `List::kNoSelection` 同值；本组件不依赖 list.hpp）。
  static constexpr std::size_t kNoSelection = static_cast<std::size_t>(-1);

  Tree();

  /// 行高（px）。密度是**宿主场景的属性**，不是组件的：资源管理器要密（贴近
  /// 桌面文件管理器），设置面板的可点清单可以松（触屏/大屏），两边不该互相绑死。
  /// 非正值忽略（行高 0 会让命中与视口计算全失效）。
  void set_row_height(float height) noexcept;
  [[nodiscard]] auto row_height() const noexcept -> float { return row_height_; }

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "Tree"; }
  [[nodiscard]] auto role() const noexcept -> Role override { return Role::Tree; }

  /// 按行同步数据：同 key 行保持逻辑身份（选中态跟随 key）；消失的 key 移除。
  /// 行序完全由数组顺序决定（扁平化由调用方负责）。
  void sync_nodes(const std::vector<TreeNode>& nodes);
  void clear_nodes();

  [[nodiscard]] auto node_count() const noexcept -> std::size_t { return rows_.size(); }
  /// 越界返回 nullptr。
  [[nodiscard]] auto node_at(std::size_t index) const -> const TreeNode*;
  /// 按 key 定位行号（不存在返回 nullopt）。
  [[nodiscard]] auto index_of_key(std::string_view key) const -> std::optional<std::size_t>;

  /// 选中指定行（key 不存在则清空选中）；`notify` 为 true 时触发 `on_select`。
  void select_key(std::string_view key, bool notify = false);
  /// 当前选中行的 key（无选中为空串）。
  [[nodiscard]] auto selected_key() const -> std::string_view { return selected_key_; }
  /// 当前选中行号（无选中为 `kNoSelection`）。
  [[nodiscard]] auto selected_index() const noexcept -> std::size_t;

  /// 整行命中矩形（含缩进区；未布局/不存在为空矩形）。
  [[nodiscard]] auto node_rect(std::string_view key) const -> math::Rect;
  /// 第 `index` 行的命中矩形（越界为空矩形）。
  [[nodiscard]] auto row_rect(std::size_t index) const -> math::Rect;
  /// 某行的内容缩进（depth × 16px；不存在为 0）——深度断言与测试用。
  [[nodiscard]] auto node_indent(std::string_view key) const -> float;

  void apply_theme(const Theme& theme) override;
  void measure(const RenderContext& context, const Constraints& constraints) override;
  void paint_content(const RenderContext& context, raster::Surface& canvas) const override;
  auto on_event(const RenderContext& context, Event& event) -> bool override;
  void activate() override;
  [[nodiscard]] auto semantics_text() const -> std::string override;
  [[nodiscard]] auto semantics_value() const -> std::string override;
  [[nodiscard]] auto semantics_flags() const -> SemanticsFlags override;

  // —— 属性面：**列表类组件的通用视口契约** ——
  //
  // `rows`（总行数）/ `first_visible`（首可见行，0 起）/ `visible_rows`（视口能容几行）/
  // `scroll`（滚动偏移像素）。四个量回答同一类问题：**用户现在看得到哪一块**。
  //
  // 为什么值得统一成契约：这是 AI 驱动界面时最常做的判断（“跳过去了吗”“列表多长”
  // “还要不要再滚”），而之前**列表类组件完全没有属性面**（`get_property` 计数为 0），
  // 只能靠截图猜——“不可断言的效果 = 不可复用”。
  [[nodiscard]] auto get_property(std::string_view name) const -> std::optional<std::string> override;
  auto set_property(std::string_view name, std::string_view value) -> bool override;
  [[nodiscard]] auto property_names() const -> std::vector<std::string_view> override;
  /// 属性**描述**（数据驱动面板用；范围/步进必须与 `set_property` 同源）。
  [[nodiscard]] auto property_schema() const -> std::span<const PropertyDesc> override;
  /// 视口能整行容纳的行数（至少 1；未布局时退化为总行数）。
  [[nodiscard]] auto visible_row_count() const noexcept -> std::size_t;

  /// 按行缓存的标签宽度（与 `rows_` 一一对应），供 `measure` 复用。
  ///
  /// 为何需要它（2026-10-14，实测）：`Tree::measure` 每次遍历全部行调
  /// `TextPort::measure_width`，而文本层的宽度缓存**只有 4096 条**且满了会
  /// **整表清空**（`text.cpp` 的 `if (cache_->widths.size() > 4096) clear();`）。
  /// 于是超过 4096 行时，每轮 measure 都在一个“刚被清空”的缓存上做顺序扫描——
  /// 命中率≈ 0，**断崖式**退化（实测 4000 行 0.136 ms → 4200 行 9.885 ms，
  /// 5000 行 11.853 ms）。这是经典的「顺序扫描击穿 LRU」：工作集 > 容量时，
  /// 无论 LRU 还是全清，每轮都全 miss。
  ///
  /// 为何由组件自己缓存而不是把文本层缓存调大：组件知道**自己的行什么时候变**
  ///（`sync_nodes` / `clear_nodes`）与**尺寸什么时候变**（`set_row_height`、
  /// `apply_theme` 改字号），所以它能做到精确失效；而文本层只能猜。
  /// 调大阈值只是把崖推远（工作集终会超过它），且会全局抬高峰值内存。
  ///
  /// 失效契约（三条，缺一条就会“改了标签宽度却没变”）：
  /// 刷新行 / 清空行 / 主题字号或本组件字号变化 → 整表重算。
  /// 宽度只取决于 `(label, font_size)`，两者都被这三条覆盖。
   mutable std::vector<float> row_label_widths_{};
 /// 缓存对应的字号；与 `style_.font_size` 不符时整表重算。
 mutable float label_widths_font_size_{-1.0F};
 /// 缓存对应的主题度量（缩进/箭头尺寸从中来，换主题要重算最大宽）。
 mutable const void* cached_width_metrics_{nullptr};
 /// 已缓存的“最宽行所需宽”（含缩进/箭头/内边距）。
 ///
 /// 为何单缓一个标量（2026-10-18，与 `CodeEditor` 同一种缺陷）：
 /// 只缓存逐行宽的话，求最大值那一步仍要**每帧扫全部行**——
 /// 于是“缓存生效”只省了 `measure_width`，总成本仍是 O(总行数)，
 /// 而行数不变的稳态（滚动/悬停/焦点变化）本该是 O(1)。
 mutable float cached_max_row_width_{0.0F};

  /// 上一帧**实际绘制过**的首/末可见行（半开区间 `[首, 末)`；从未绘制过为空区间）。
  ///
  /// 为何要它（与 `CodeEditor::visible_line_range_now()` 同一手法）：宿主想在
  /// **帧首**做「只取看得见那些行的数据」（懒加载/注解）时拿不到 `RenderContext`，
  /// 而帧内那趟算出的可见区间正好是答案——缓存上一帧的值就够（一帧的滞后在
  /// 滚动补注解的场景里不可见）。属性面的 `first_visible` 也从这里回读真值。
  [[nodiscard]] auto visible_row_range_now() const noexcept
      -> std::pair<std::size_t, std::size_t> {
    return {last_visible_first_, last_visible_last_};
  }

  /// 目录行展开状态切换（点击目录行 / Enter / ← →）：调用方据此加载子节点并
  /// 重新 `sync_nodes`。`expanded` 是**目标状态**。
  std::function<void(std::string_view key, bool expanded)> on_toggle{};
  /// 文件行激活（点击/Enter/`invoke(click)`）：参数为行 key。
  std::function<void(std::string_view key)> on_select{};

  /// **右键行**（参数为该行 key；未点在行上则为空串）：宿主据此弹上下文菜单。
  ///
  /// 为何需要：`Tree` 把左键归给“选中/展开”（那是文件管理器的左键语义），
  /// 而「在此处新建 / 重命名 / 删除」这类**针对具体行**的动作没有落点。
  /// 没有这个回调时，宿主只能让侧栏头部按钮作用于“当前选中项”——
  /// 而“右键哪一行就操作哪一行”是文件树的基本手感。
  ///
  /// 右键**不改选中**（与 `CodeEditor::on_context_menu` 同一条约定）：
  /// 改选中会让“右键一个文件、菜单却作用在另一个上”，那是文件管理器里最恼人的那类错。
  std::function<void(std::string_view key)> on_context_menu{};

 private:
  /// 行命中（含展开指示区的整行判定）；返回行号。
  [[nodiscard]] auto row_index_at(math::Point point) const -> std::optional<std::size_t>;

  /// 指针形态：落在**某一行**上给手形（可点选/可展开），落在行间的空白给箭头。
  ///
  /// 为何不整个 Tree 一律 Hand：树的下半部分常有空白区（行数不满一屏），
  /// 那里什么都点不到，显示手形是误导。
  [[nodiscard]] auto cursor_at(math::Point point) const noexcept -> MouseCursor override {
    return row_index_at(point).has_value() ? MouseCursor::Hand : MouseCursor::Arrow;
  }
  /// 使行宽缓存失效（行集变化时调用；见 `row_label_widths_` 的失效契约）。
  void invalidate_label_widths() const noexcept;
  /// 对某行执行「激活」语义（文件=选中、目录=toggle）——点击/Enter/invoke 共用。
  void activate_row(std::size_t index);
  /// 触发 toggle（目标状态 = 当前行数据的反值）。
  void toggle_row(std::size_t index);

  struct Row {
    TreeNode data{};
  };
  std::vector<Row> rows_{};
  float row_height_{kDefaultRowHeight};   ///< 行高（宿主可调，见 set_row_height）
  std::string selected_key_{};
  int hover_index_{-1};

  /// 上一帧实际绘制的可见行区间（半开；见 `visible_row_range_now()`）。
  /// `mutable`：`paint_content` 是 const 方法（「绘制不改元素状态」是框架硬约束），
  /// 与 `CodeEditor::last_visible_first_` 同一套做法。
  mutable std::size_t last_visible_first_{0};
  mutable std::size_t last_visible_last_{0};
};

}  // namespace st::ui

// ── 自注册声明（`st/ui/core/component_registry.hpp`）───────────────────────
// 只声明导入函数；真正的登记在实现文件里（静态初始化在静态库中不可靠，
// 见 component_registry.hpp 文件头的实测记录）。
//
// ⚠ include 本头 + 调用 `st::ui::import_components<类名>()` 才真正可用；
//   `st/ui/components/all.hpp` 一次做完全部导入。
#include "st/ui/core/component_registry.hpp"

ST_UI_COMPONENT(::st::ui::Tree, "Tree")
