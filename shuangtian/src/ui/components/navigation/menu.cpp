#include "st/ui/components/navigation/menu.hpp"
#include <algorithm>
#include <format>
#include <utility>
#include <optional>
#include "st/core/log.hpp"
#include "st/raster/paint.hpp"
#include "st/math/path.hpp"
#include "st/ui/text/text_port.hpp"

#include "../components_internal.hpp"

namespace st::ui {

using components_internal::draw_line;
using components_internal::fill_round_rect;
using components_internal::paint_raised_surface;
using components_internal::text_port_of;

namespace {

/// 勾选标记（✓：两段折线，笔画宽 1.6；颜色由调用方给）。
void draw_check(raster::Surface& canvas, math::Rect box, float size, math::Color color) {
  const float arm = size * 0.28f;
  const math::Point center{box.x + box.width * 0.5f - arm * 0.2f,
                           box.y + box.height * 0.5f + arm * 0.1f};
  math::Path check;
  check.move_to(math::Point{center.x - arm, center.y - arm * 0.1f});
  check.line_to(math::Point{center.x - arm * 0.25f, center.y + arm * 0.7f});
  check.line_to(math::Point{center.x + arm, center.y - arm * 0.8f});
  canvas.stroke_path(check, raster::Paint::solid(color), 1.6f);
}

/// 子菜单指示箭头（▸：小三角填充）。
void draw_submenu_arrow(raster::Surface& canvas, math::Rect box, math::Color color) {
  const float size = 8.0f;
  const math::Point center{box.right() - size, box.y + box.height * 0.5f};
  math::Path arrow;
  arrow.move_to(math::Point{center.x - size * 0.5f, center.y - size * 0.5f});
  arrow.line_to(math::Point{center.x + size * 0.5f, center.y});
  arrow.line_to(math::Point{center.x - size * 0.5f, center.y + size * 0.5f});
  arrow.close();
  canvas.fill_path(arrow, raster::Paint::solid(color));
}

/// 面板条目是否可激活（分隔线不可；`id`/`label` 全空的项视为分隔线兑底）。
[[nodiscard]] auto is_activatable(const MenuItem& item) noexcept -> bool {
  return !item.separator && !(item.id.empty() && item.label.empty());
}

}  // namespace

// —— MenuPanel ——

MenuPanel::MenuPanel(std::vector<MenuItem> items) : items_(std::move(items)) {
  style_.background = math::Color{0, 0, 0, 0};  // 面板底自绘（含阴影）
  set_focusable(true);
}

auto MenuPanel::item_count() const noexcept -> std::size_t { return items_.size(); }

void MenuPanel::set_items(std::vector<MenuItem> items) {
  // 相等早退（2026-10-12，兑现 dsl.cpp `menu_panel_overlay` 里的那条注释——
  // 它一直声称本函数「带 0 值早退」，而实现没有；gbcode 动态菜单（最近打开）
  // 让声明式每帧重设条目成了常态，无早退会每帧 mark_layout_dirty）。
  if (items_ == items) return;
  items_ = std::move(items);
  if (highlighted_ != kNoIndex && highlighted_ >= items_.size()) highlighted_ = kNoIndex;
  mark_layout_dirty();
}

auto MenuPanel::item_id(std::size_t index) const -> std::string_view {
  if (index >= items_.size()) return {};
  return items_[index].id;
}

void MenuPanel::set_anchor(math::Rect anchor_rect) {
  anchor_ = anchor_rect;
  mark_layout_dirty();
}

// 锚点属于“当前打开的是哪一个菜单”——自动化需要能核“面板跟不跟随按钮”，
// 所以把锚点放到属性面（否则只能从视觉树反推，而视觉树里有浮层宿主的干扰）。
// 见 `menu_bar_highlight_does_not_touch_the_container_border` 同批的锚点回归。
//
auto MenuPanel::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "anchor") {
    return std::format("{:.2f},{:.2f},{:.2f},{:.2f}", anchor_.x, anchor_.y, anchor_.width,
                       anchor_.height);
  }
  // `items`：**可激活项的 id 列表**（`|` 分隔，不含分隔线）。
  //
  // 为何需要它：菜单动作的正确派发口是 id（分隔线占下标，按序号派发会错位到
  // 别的条目——资源管理器菜单那次“点重命名却删了文件”就是这么来的）。
  // 自动化要验“id → 动作”这条链，就必须能先读到这一份 id 清单；
  // 而 `text` 给的是 label（带中文与快捷键），不能当身份用。
  if (name == "items") {
    std::string joined;
    for (const auto& item : items_) {
      if (item.separator) continue;
      if (!joined.empty()) joined += '|';
      joined += item.id;
    }
    return joined;
  }
  // `count`：条目总数（含分隔线）——用于自动化判“菜单出来了”与条目数量变化。
  if (name == "count") return std::to_string(items_.size());
  return Element::get_property(name);
}

auto MenuPanel::property_names() const -> std::vector<std::string_view> {
  auto names = Element::property_names();
  names.push_back("anchor");
  names.push_back("items");
  names.push_back("count");
  return Element::with_universal(names);
}

auto MenuPanel::invoke_action(std::string_view action, std::string_view argument) -> bool {
  if (action == "activate_item") {
    // 按 id 激活（与鼠标 Click 同一条链：`set_highlighted` → `on_activate` →
    // `on_close`）：自动化不再 `bounds.y + 16 + i*32` 数行序点击——菜单动态化
    // （最近打开）后行序会变，坐标法脆（gbcode e2e 亲历）。id 找不到时
    // **如实 false**（不抛错不静默），分隔线（无 id）不参与。
    //
    // `on_close` 不能省：Click/Enter 都是“激活后关闭”（`on_close` 是声明式
    // overlay 的“不认领”信号，宿主据此摘面板）。动作面若只激活不关闭，
    // 面板就留在屏上挡住后续交互——与 CommandPalette `invoke(close)` 那条
    // “关不掉的遮罩”（e2e 里“关了面板再点菜单”永远失败）是同一个坑。
    for (std::size_t index = 0; index < items_.size(); ++index) {
      if (items_[index].separator || items_[index].id.empty()) continue;
      if (items_[index].id != argument) continue;
      set_highlighted(index);         // 高亮跟选（与 Click 同视觉，也是读回面）
      if (on_activate) on_activate(index);
      if (on_close) on_close();       // 激活后关闭（与 Click/Enter 同链）
      return true;
    }
    return false;
  }
  return Element::invoke_action(action, argument);
}

void MenuPanel::set_highlighted(std::size_t index) {
  if (index >= items_.size()) index = kNoIndex;
  if (index != kNoIndex && items_[index].separator) index = kNoIndex;
  if (highlighted_ == index) return;
  highlighted_ = index;
  mark_dirty();
}

auto MenuPanel::item_rect(std::size_t index) const -> math::Rect {
  if (index >= items_.size()) return math::Rect{};
  const float y = bounds_.y + static_cast<float>(index) * item_height_;
  return math::Rect{bounds_.x, y, bounds_.width, item_height_};
}

auto MenuPanel::item_at_point(math::Point point) const -> std::size_t {
  if (!bounds_.contains(point)) return kNoIndex;
  const auto index = static_cast<std::size_t>((point.y - bounds_.y) / item_height_);
  if (index >= items_.size()) return kNoIndex;
  return index;
}

void MenuPanel::apply_theme(const Theme& theme) {
  const Metrics& metrics = theme.metrics();
  item_height_ = kItemHeight;
  style_.background = math::Color{0, 0, 0, 0};
  style_.radius = metrics.radius_md;
  style_.color = theme.colors().text;
  style_.font_size = metrics.font_base;
}

void MenuPanel::measure(const RenderContext& context, const Constraints& constraints) {
  const TextPort& port = text_port_of(context);
  const Metrics& metrics = context.theme.metrics();
  float text_width = 0.0f;
  for (const auto& item : items_) {
    if (item.separator) continue;
    text_width = std::max(text_width, port.measure_width(item.label, metrics.font_base));
    if (!item.children.empty()) text_width += 16.0f;  // 子菜单箭头位
  }
  // 宽度口径（与 `paint_content` 的文字框**严格对称**）：
  //   面板宽 = 文字宽 + 左内边距 + 勾选位 + 右内边距
  // 少算任一项，文字框就会比文字窄、末尾被省略号吃掉。
  float width = text_width + kItemPaddingX * 2.0f + kCheckSlotWidth;
  width = std::max(width, kMinPanelWidth);
  if (constraints.max_width < kUnbounded) width = std::min(width, constraints.max_width);
  width = std::clamp(width, kMinPanelWidth, kMaxPanelWidth);

  const float height = static_cast<float>(items_.size()) * item_height_;
  measured_ = math::Size{width, height};
}

void MenuPanel::arrange(const RenderContext& context, math::Rect rect) {
  (void)context;
  // 锚定优先：挂 Stack overlay 时 UiRoot 分到的是「顶部左对齐 + 自身尺寸」矩形，
  // 不是标题下方——面板必须自己落到 anchor（标题正下方、左对齐；无锚时用分到的矩形）。
  //
  // **锚点在布局时才求值**（`anchor_source_` 回调），而不是 `set_anchor` 时拍死：
  // 声明式重建（`build()`）发生在**测量之前**，那时 `MenuBar::title_widths_` 还是空的，
  // 直接取 `title_rect()` 会得到 `x = 栏左、width = 0`——实测面板永远停在最左边
  // （用户报「菜单激活列表要跟随菜单按钮的位置，不再都是在最左边弹出」）。
  // 惰性求值让它拿到的必然是**本轮布局后**的真实标题矩形。
  if (anchor_source_) anchor_ = anchor_source_();
  if (anchor_.width > 0.0f || anchor_.height > 0.0f) {
    bounds_ = math::Rect{anchor_.x, anchor_.bottom(), measured_.width, measured_.height};
    // **越界内收**：面板贴右缘时（“帮助”这类靠右的标题）不能探出视口。
    if (rect.width > 0.0f && bounds_.x + bounds_.width > rect.right()) {
      bounds_.x = std::max(rect.x, rect.right() - bounds_.width);
    }
  } else {
    bounds_ = rect;
  }
  layout_dirty_ = false;
}

void MenuPanel::set_anchor_source(std::function<math::Rect()> source) {
  anchor_source_ = std::move(source);
  mark_layout_dirty();
}

void MenuPanel::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty()) return;
  const auto& colors = context.theme.colors();
  const auto& metrics = context.theme.metrics();

  // 面板：阴影 + `surface_raised` 底 + 玻璃边缘（亚克力抬升三件套，见 `paint_raised_surface`）。
  // 用 `surface_raised` 而不是 `surface`：弹层必须比它下的面板**更亮一档**——
  // 深色主题下阴影几乎不可见，层次只能靠底色本身拉开（歌白 `--bg-elev-2` 同理）。
  paint_raised_surface(context, canvas, bounds_, metrics.radius_md, shadow_md(context.theme));

  // **可见区间**（视口剔除）。
  //
  // 为何不用 `bounds_.bottom()` 做判据：面板挂了锚点时 `bounds_` 高度是
  // `measured_.height`——**完整内容高**（与 `Table` 置入 `ScrollView` 时的情形同理）。
  // 拿它当底边的话，`row.y >= bounds_.bottom()` 一次都不会触发，仍然逐项全画。
  //
  // 正确口径与 `Element::paint` / `Table::visible_row_range` 一致：
  // 用画布的 `clip_rect()`（当前可见区），按 `device_scale` 折回逻辑坐标。
  const math::IntRect physical = canvas.clip_rect();
  const float scale = canvas.device_scale();
  const float inv = scale > 0.0f ? 1.0f / scale : 1.0f;
  const float clip_top = static_cast<float>(physical.y) * inv;
  const float clip_bottom = static_cast<float>(physical.y + physical.height) * inv;
  // 画布未设裁剪（高到容下全部内容）时退化为全量——与旧行为一致。
  const bool clip_valid = clip_bottom > clip_top;

  for (std::size_t index = 0; index < items_.size(); ++index) {
    const MenuItem& item = items_[index];
    const math::Rect row = item_rect(index);
    // `item_rect` 的 y 随 index 单调递增 → 完全落在可见区下方时可以**提前退出**。
    // 屏上只能看见面板高度内那几行，而逐项画勾选/文字/箭头是 O(N)。
    // 实测（scale_gate）：5 项 → 0.112ms，100 项 → 0.730ms（6.5×，上限 5×）。
    if (clip_valid && row.y >= clip_bottom) break;
    // 完全在可见区上方：跳过（不画），但不退出（后面的行可能进入可见区）。
    if (clip_valid && row.bottom() <= clip_top) continue;
    if (item.separator) {
      const math::Rect line{row.x + kItemPaddingX,
                            row.y + row.height * 0.5f - 0.5f,
                            std::max(0.0f, row.width - kItemPaddingX * 2.0f), 1.0f};
      canvas.fill_rect(line, raster::Paint::solid(colors.border));
      continue;
    }
    const bool highlighted = index == highlighted_;
    if (highlighted) {
      fill_round_rect(canvas,
                      math::Rect{row.x + 2.0f, row.y + 1.0f,
                                 std::max(0.0f, row.width - 4.0f), row.height - 2.0f},
                      metrics.radius_sm, raster::Paint::solid(colors.primary_soft));
    }
    // 勾选位（固定左列；无勾也占位，文本对齐一致）。
    const math::Rect check_box{row.x + kItemPaddingX, row.y, kCheckSlotWidth, row.height};
    if (item.checked) draw_check(canvas, check_box, metrics.font_base, colors.primary);
    // 文字框：右侧只留 `kItemPaddingX`，**左侧刚好接管勾选位**。
    //
    // 这里的表达式与 `measure` 里的宽度公式必须同口径：
    // `文字宽 = 面板宽 − kItemPaddingX(左) − kCheckSlotWidth − kItemPaddingX(右)`。
    // 两侧曾各写一份魔法数字（绘制 `− kItemPaddingX − 20 − (kItemPaddingX + 16)`，
    // 测量 `+ kItemPaddingX*2 + 20`）——少算一个 16 的勾选位，于是
    // **每个菜单条都必然被截掉 16px**（实测：「强制删除（会丢提交）」显示成
    // 「强制删除（会丢提…」，而上限调多大都没用）。
    const math::Rect text_box{check_box.right(), row.y,
                              std::max(0.0f, row.width - kItemPaddingX * 2.0f - kCheckSlotWidth),
                              row.height};
    draw_line(context, canvas, item.label, text_box, metrics.font_base,
              highlighted ? colors.primary : colors.text);
    if (!item.children.empty()) {
      draw_submenu_arrow(canvas, row, colors.text_muted);
    }
  }
}

auto MenuPanel::on_event(const RenderContext& context, Event& event) -> bool {
  (void)context;
  switch (event.kind) {
    case EventKind::MouseMove: {
      const std::size_t index = item_at_point(event.position);
      if (index != kNoIndex && !items_[index].separator) set_highlighted(index);
      return true;  // 面板内悬停跟踪
    }
    // 悬浮链离开通知（2026-11-02）**有意不清** `highlighted_`：它是键盘导航
    // （↑↓/Enter）与鼠标悬停共用的"当前项"状态——键盘选中的项在鼠标掠过再
    // 离开面板后必须仍高亮（否则 Enter 不知道会激活哪项）。面板本身是模态
    // 浮层：失焦/外点即关，不存在"高亮残留到下一次打开"的窗口。
    case EventKind::Click:
    case EventKind::DoubleClick:
    case EventKind::TripleClick:
    case EventKind::MouseDown: {
      const std::size_t index = item_at_point(event.position);
      if (index == kNoIndex) return true;  // 面板空白：吞掉（模态）
      if (items_[index].separator) return true;
      set_highlighted(index);
      // **只有 `Click` 才激活**：一次物理点击会依次到达 `MouseDown` / `MouseUp` /
      // `Click`（真实后端在松开时补发 Click，见 `input.mouse` 的同序序列），
      // 三者都激活就是“一次点击执行三次”。
      //
      // 更难得的是**时机**：在 `MouseDown` 就执行会连面板一起关掉，而鼠标还没松开——
      // 随后的 `MouseUp`/`Click` 就落到下面那个元素上，用户感受是“点菜单秒退，
      // 而且透着点到了下层”。与 `MenuBar`/`Button` 同一套约定：
      // MouseDown 只做悬停/按下视觉，Click 才 activate。
      if (event.kind == EventKind::MouseDown) return true;
      event.handled = true;
      if (on_activate) on_activate(index);
      if (on_close) on_close();
      return true;
    }
    case EventKind::KeyDown: {
      if (event.key == "Escape" || event.key == "Esc") {
        event.handled = true;
        if (on_close) on_close();
        return true;
      }
      if (items_.empty()) return false;
      // ↑↓ 键盘导航（跳过分隔线）。
      if (event.key == "ArrowDown" || event.key == "ArrowUp") {
        const std::ptrdiff_t step = event.key == "ArrowDown" ? 1 : -1;
        std::ptrdiff_t next = highlighted_ == kNoIndex
                                  ? (step > 0 ? 0 : static_cast<std::ptrdiff_t>(items_.size()) - 1)
                                  : static_cast<std::ptrdiff_t>(highlighted_) + step;
        while (next >= 0 && next < static_cast<std::ptrdiff_t>(items_.size()) &&
               items_[static_cast<std::size_t>(next)].separator) {
          next += step;
        }
        if (next >= 0 && next < static_cast<std::ptrdiff_t>(items_.size())) {
          set_highlighted(static_cast<std::size_t>(next));
        }
        return true;
      }
      if (event.key == "Enter") {
        if (highlighted_ != kNoIndex && is_activatable(items_[highlighted_])) {
          event.handled = true;
          if (on_activate) on_activate(highlighted_);
          if (on_close) on_close();
          return true;
        }
        return true;  // 面板开着：Enter 无选中也不下沉
      }
      return false;
    }
    case EventKind::Wheel:
      return true;  // 面板不滚动（条目多时由数据方裁剪）
    default:
      return false;
  }
}

auto MenuPanel::semantics_text() const -> std::string {
  std::string out;
  for (std::size_t index = 0; index < items_.size(); ++index) {
    if (items_[index].separator) continue;
    if (!out.empty()) out.append(" | ");
    out.append(items_[index].label);
  }
  return out;
}

auto MenuPanel::semantics_flags() const -> SemanticsFlags {
  SemanticsFlags flags = Element::semantics_flags();
  flags.selected = highlighted_ != kNoIndex;
  return flags;
}

// —— MenuBar ——

MenuBar::MenuBar() {
  style_.direction = FlexDirection::Row;
  style_.background = math::Color{0, 0, 0, 0};
  set_focusable(true);
}

void MenuBar::set_menus(const std::vector<Menu>& menus) {
  // 相等早退（2026-10-12，来自 gbcode「最近打开」动态菜单）：声明式宿主每帧
  // 重设菜单表；无早退会（a）每帧 mark_layout_dirty，（b）把 open_index_ 重置——
  // 菜单正开着的那一帧数据被重设，面板内容与回调还挂着旧菜单的，而标题高亮
  // 已经没了（状态与视觉分岔）。内容没变就不动。
  if (menus_ == menus) return;
  menus_ = menus;
  title_widths_.assign(menus_.size(), 0.0f);
  open_index_ = kNoIndex;
  mark_layout_dirty();
}

auto MenuBar::menu_label(std::size_t index) const -> std::string_view {
  if (index >= menus_.size()) return {};
  return menus_[index].label;
}

auto MenuBar::menu_id(std::size_t index) const -> std::string_view {
  if (index >= menus_.size()) return {};
  return menus_[index].id;
}

auto MenuBar::title_rect(std::size_t index) const -> math::Rect {
  float x = bounds_.x;
  for (std::size_t position = 0; position < index && position < title_widths_.size(); ++position) {
    x += title_widths_[position];
  }
  if (index >= title_widths_.size()) return math::Rect{};
  return math::Rect{x, bounds_.y, title_widths_[index], bounds_.height};
}

auto MenuBar::highlight_rect(const math::Rect& title) const -> math::Rect {
  // **悬浮/展开高亮不能撑满容器高**：那会盖住底部那条分隔线，圆角的抗锯齿
  // 把线“啃”出一个弧形缺口（用户报：「菜单悬浮时，下边框线断开」。
  // 实测断口 46 逻辑 px，正好是被悬浮那一项的宽度）。
  //
  // 上下各留 `kHighlightInsetY`，高亮就是一块“安静的块”，不碰容器边框。
  // 同时它也修了“高亮块看着比文字大一圈”的观感。
  const float inset = std::min(kHighlightInsetY, title.height * 0.5f);
  return math::Rect{title.x, title.y + inset, title.width,
                    std::max(0.0f, title.height - inset * 2.0f)};
}

void MenuBar::set_open_index(std::size_t index) {
  if (index >= menus_.size()) index = kNoIndex;
  if (open_index_ == index) return;
  open_index_ = index;
  mark_dirty();
}

auto MenuBar::make_panel(std::size_t index) -> std::unique_ptr<MenuPanel> {
  if (index >= menus_.size()) return nullptr;
  auto panel = std::make_unique<MenuPanel>(menus_[index].items);
  bind_panel(*panel, index);
  open_index_ = index;
  return panel;
}

void MenuBar::bind_panel(MenuPanel& panel, std::size_t index) {
  // 面板**每次切菜单都要重新绑定**：条目、回调、锚点三样都属于“当前那一项”。
  //
  // 为什么收进这里（而不是让 dsl 层的切换路径自己拼）：这三样必须**同进同出**——
  // 一次切换里漏掉任何一样就是一个缺陷（实测各踩过一遍）：
  //   * 漏 `set_anchor` ⇒ 面板停在**上一次**的位置（用户报「要跟随菜单按钮的位置」）；
  //   * 漏回调重绑 ⇒ 执行的是**上一个菜单**的动作；
  //   * 漏 `set_items` ⇒ 显示上一个菜单的条目（用户报「不能直接切换列表」）。
  if (index >= menus_.size()) return;
  panel.set_items(menus_[index].items);
  const std::string menu_id = menus_[index].id;
  const std::size_t menu_index = index;
  // 锚定：标题正下方、与标题左对齐。**惰性**——`bind_panel` 在声明式重建里调用，
  // 那时 `title_widths_` 还没算（测量在重建之后），直接取会拿到 `width=0` 的标题矩形，
  // 面板就永远停在最左边。回调在布局时求值，拿到的是本轮真实几何。
  panel.set_anchor_source([this, menu_index]() { return title_rect(menu_index); });
  panel.on_activate = [this, menu_id, menu_index](std::size_t item_index) {
    if (item_index >= menus_[menu_index].items.size()) return;
    if (on_action) on_action(menu_id, menus_[menu_index].items[item_index].id);
  };
  // 关闭的两条路径（激活条目 / Esc / 点面板外）都走 `on_menu_close` 通知调用方
  // 摘掉 overlay。
  //
  // 这里踩过一个**真缺陷**：早期把 `panel->on_close` 直接接到 `set_open_index`，
  // 于是“关闭”只更新了菜单栏自己的状态，调用方**永远收不到通知** →
  // overlay 留在屏上（再加一次 `on_open_menu` 叠成两张，实测菜单选完不消失）。
  //
  // ⚠ 回调里比对的是**本面板绑定的那个 index** 而不是 `open_index_` 的当前值：
  // 切换后旧面板的闭包若不比对，会把新菜单也一并关掉（切换瞬间“面板消失”）。
  panel.on_close = [this, menu_index]() {
    if (open_index_ == menu_index) set_open_index(kNoIndex);
    if (on_menu_close) on_menu_close();
  };
}

void MenuBar::apply_theme(const Theme& theme) {
  const Metrics& metrics = theme.metrics();
  style_.background = math::Color{0, 0, 0, 0};
  style_.color = theme.colors().text;
  style_.font_size = metrics.font_base;
  style_.height = kBarHeight;
}

void MenuBar::measure(const RenderContext& context, const Constraints& constraints) {
  const TextPort& port = text_port_of(context);
  const Metrics& metrics = context.theme.metrics();
  title_widths_.assign(menus_.size(), 0.0f);
  float total = 0.0f;
  for (std::size_t index = 0; index < menus_.size(); ++index) {
    const float width = port.measure_width(menus_[index].label, metrics.font_base) +
                        kTitlePaddingX * 2.0f;
    title_widths_[index] = width;
    total += width;
  }
  if (constraints.max_width < kUnbounded) total = std::min(total, constraints.max_width);
  measured_ = math::Size{total, kBarHeight};
}

void MenuBar::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty()) return;
  const auto& colors = context.theme.colors();
  const auto& metrics = context.theme.metrics();
  for (std::size_t index = 0; index < menus_.size(); ++index) {
    const math::Rect title = title_rect(index);
    const bool open = index == open_index_;
    const bool hovered = static_cast<int>(index) == hover_index_;
    if (open) {
      fill_round_rect(canvas, highlight_rect(title), metrics.radius_sm,
                      raster::Paint::solid(colors.primary_soft));
    } else if (hovered) {
      // ⚠ 悬浮块**不能用 `surface_alt`**：菜单栏自身的底色就是 `surface_alt`
      //（它与标题栏同属“外壳”），同色 = 悬停时**完全看不出变化**。
      // 用户反馈：“菜单栏和活动栏的悬浮响应太慢，效果也不好”——“没变化”被
      // 读成“没响应”，于是觉得慢。
      //
      // 用**半透明白光**（暗色）/ 黑光（亮色）：它在任何底色上都能拉开亮度，
      // 强度与描边/分割线同一口径；且比展开态的 `primary_soft` 弱一档——
      // 悬浮是“路过”，展开是“选中”，两者不该一样重。
      const bool dark = colors.surface_alt.r < 128U;
      const std::uint8_t channel = dark ? 255U : 0U;
      const auto alpha = static_cast<std::uint8_t>(dark ? 26U : 20U);
      fill_round_rect(canvas, highlight_rect(title), metrics.radius_sm,
                      raster::Paint::solid(math::Color{channel, channel, channel, alpha}));
    }
    // 文字**水平居中**在 title 矩形内（而不是贴左缘）。
    //
    // `title_widths_` 是「文字宽 + `kTitlePaddingX × 2`」——高亮块的宽度就按它画，
    // 所以 padding 是**对称的**；而 `draw_line` 是左对齐，直接传 `title` 会让文字
    // 贴左缘、右侧空出两份 padding，看上去就是“文字没在高亮块中央”（用户报的）。
    //
    // 不能靠给 `title` 缩进两侧来做：那样居中会变成“缩进后的左对齐”，
    // 遇到省略号截断时仍会偏。这里显式按实测宽算居中偏移。
    const TextPort& port = text_port_of(context);
    const std::string_view label = menus_[index].label;
    const float text_width = port.measure_width(label, metrics.font_base);
    const float centered_x = title.x + std::max(kTitlePaddingX, (title.width - text_width) * 0.5f);
    draw_line(context, canvas, label,
              math::Rect{centered_x, title.y, std::max(0.0f, title.width - (centered_x - title.x)),
                         title.height},
              metrics.font_base, open ? colors.primary : colors.text);
  }
}

auto MenuBar::on_event(const RenderContext& context, Event& event) -> bool {
  (void)context;
  switch (event.kind) {
    case EventKind::MouseMove: {
      const std::size_t index = [this](math::Point point) {
        for (std::size_t position = 0; position < menus_.size(); ++position) {
          if (title_rect(position).contains(point)) return position;
        }
        return kNoIndex;
      }(event.position);
      const int next = index == kNoIndex ? -1 : static_cast<int>(index);
      const bool changed = next != hover_index_;
      hover_index_ = next;
      if (changed) mark_dirty();
      // 已打开面板时，悬停到**另一个**标题就切过去（VSCode/浏览器菜单栏惯例）。
      // 没有这一步，用户从“文件”移到“编辑”时旧面板不换——只能点开新的（然后就叠了两张）。
      if (index != kNoIndex && open_index_ != kNoIndex && index != open_index_) {
        set_open_index(index);
        if (on_open_menu) on_open_menu(index);
      }
      return false;
    }
    case EventKind::HoverOut:
      // 悬浮链离开通知（UiRoot 按链分发，2026-11-02）：指针移出菜单栏/出窗/
      // 失活时清标题高亮。旧实现只靠 MouseMove 更新 hover_index_，但本组件
      // 只在自己被命中时才收到 move——指针移进编辑器后最后一条 hover 的高亮
      // 就永远留在那（gbcode 实测：菜单栏悬浮残留）。
      if (hover_index_ != -1) {
        hover_index_ = -1;
        mark_dirty();
      }
      return false;
    case EventKind::MouseDown: {
      // 只做“按下”视觉态与命中标记：**打开面板的动作留给 Click**。
      //
      // 曾经把 Click 与 MouseDown 合在一个 case 里（两边都调 on_open_menu）——
      // 一次物理点击会触发**两次**回调（down + click），于是“打开 → 又切回关闭”，
      // 菜单面板永远不出现（实测：控制通道 input.mouse click 与真实鼠标都不出面板）。
      // Button 的约定也是这一套：MouseDown 只标脏，Click 才 activate。
      for (std::size_t index = 0; index < menus_.size(); ++index) {
        if (!title_rect(index).contains(event.position)) continue;
        event.handled = true;
        return true;
      }
      return false;
    }
    case EventKind::Click: {
      for (std::size_t index = 0; index < menus_.size(); ++index) {
        if (!title_rect(index).contains(event.position)) continue;
        event.handled = true;
        // **点已打开的那个标题 = 关闭**（与浏览器/VSCode 菜单栏同一套 toggle 手感），
        // 其余情况都打开目标菜单。
        //
        // 为何要单独区分“同一个标题”：直接无条件 `set_open_index(index)` 会让
        // “再点一下关掉”永远做不到（点多少次都只是又打开）。
        if (open_index_ == index) {
          set_open_index(kNoIndex);
          if (on_menu_close) on_menu_close();
        } else {
          set_open_index(index);
          if (on_open_menu) on_open_menu(index);
        }
        return true;
      }
      // 点菜单栏空白：视为关闭请求（否则面板留在屏上没人摘）
      if (open_index_ != kNoIndex) {
        set_open_index(kNoIndex);
        event.handled = true;
        if (on_menu_close) on_menu_close();
        return true;
      }
      return false;
    }
    // 双击标题：**收下，不冒泡**。
    //
    // `DoubleClick` 是**我们认识的手势**，不该继续冒泡到标题栏（那里双击是
    // “最大化/还原”）——菜单栏长在标题栏的附属槽里，漏出去就会“双击菜单把窗口最大化”。
    // 菜单语义上不区分单击/双击（与系统菜单栏一致：双击菜单项＝点两下），
    // 所以这里不做事，只把事件收掉，避免它变成第二个手势。
    case EventKind::DoubleClick:
      event.handled = true;
      return true;
    case EventKind::KeyDown: {
      if (menus_.empty()) return false;
      if (event.key == "ArrowRight" || event.key == "ArrowLeft") {
        const std::ptrdiff_t step = event.key == "ArrowRight" ? 1 : -1;
        std::ptrdiff_t base = open_index_ == kNoIndex ? 0
                                                      : static_cast<std::ptrdiff_t>(open_index_);
        std::ptrdiff_t next = base + step;
        const auto size = static_cast<std::ptrdiff_t>(menus_.size());
        if (next < 0) next = size - 1;
        if (next >= size) next = 0;
        set_open_index(static_cast<std::size_t>(next));
        if (on_open_menu) on_open_menu(static_cast<std::size_t>(next));
        return true;
      }
      if (event.key == "Enter" || event.key == "ArrowDown") {
        const std::size_t index = open_index_ == kNoIndex ? 0 : open_index_;
        set_open_index(index);
        if (on_open_menu) on_open_menu(index);
        return true;
      }
      if (event.key == "Escape" || event.key == "Esc") {
        set_open_index(kNoIndex);
        return false;  // 不吞：调用方可能还要摘面板 overlay
      }
      return false;
    }
    default:
      return false;
  }
}

void MenuBar::activate() {
  set_focusable(true);
  if (open_index_ == kNoIndex && !menus_.empty()) {
    set_open_index(0);
    if (on_open_menu) on_open_menu(0);
  }
}

auto MenuBar::semantics_text() const -> std::string {
  std::string out;
  for (const auto& menu : menus_) {
    if (!out.empty()) out.append(" | ");
    out.append(menu.label);
  }
  return out;
}

auto MenuBar::semantics_flags() const -> SemanticsFlags {
  SemanticsFlags flags = Element::semantics_flags();
  flags.selected = open_index_ != kNoIndex;
  return flags;
}

// —— ContextMenu ——

ContextMenu::ContextMenu(math::Point anchor, std::vector<MenuItem> items)
    : anchor_(anchor), panel_(nullptr) {
  auto panel = std::make_unique<MenuPanel>(std::move(items));
  panel_ = panel.get();
  // 面板生命周期由本元素持有：ContextMenu 挂 FillViewport overlay（透明遮罩），
  // 面板是它的"内容"。不用 add_child（面板 bounds 由本类 arrange 直接指定，
  // 避免父容器 Flex 布局挪动面板位置）。
  owned_panel_ = std::move(panel);
  panel_->on_close = [this]() {
    if (on_close) on_close();
  };
  style_.background = math::Color{0, 0, 0, 0};  // 透明：不遮罩
}

auto ContextMenu::make(math::Point anchor, std::vector<MenuItem> items)
    -> std::unique_ptr<ContextMenu> {
  return std::make_unique<ContextMenu>(anchor, std::move(items));
}

void ContextMenu::apply_theme(const Theme& theme) {
  Element::apply_theme(theme);
  style_.background = math::Color{0, 0, 0, 0};
  if (panel_ != nullptr) panel_->apply_theme(theme);
}

void ContextMenu::measure(const RenderContext& context, const Constraints& constraints) {
  // 面板尺寸即内容尺寸；本体铺满视口（FillViewport 形态下约束即视口）。
  panel_->measure(context, constraints);
  const float width = constraints.max_width < kUnbounded ? constraints.max_width : 0.0f;
  const float height = constraints.max_height < kUnbounded ? constraints.max_height : 0.0f;
  measured_ = math::Size{width, height};
}

void ContextMenu::arrange(const RenderContext& context, math::Rect rect) {
  bounds_ = rect;
  // 面板定位：锚点右下展开 → 越界翻转（先水平后垂直）→ 仍越界夹入。
  //
  // ⚠ 本路径**不要**给面板给 `set_anchor_source()`：`MenuPanel::arrange`
  // 开头就用 `anchor_source_()` **整个覆盖** `bounds_`，会把这里算好的
  // 越界翻转与夹取全丢掉——实测现象是“面板跑到屏幕左上角”。
  // `anchor_source_` 是给 `MenuBar` 那条路径用的（它挂 Stack overlay，
  // 只拿到“左上对齐 + 自身尺寸”的矩形）。两条路径的定位责任不同。
  const math::Size size = panel_->measured_size();
  float x = anchor_.x;
  float y = anchor_.y;
  if (x + size.width > rect.right()) x = std::max(rect.x, anchor_.x - size.width);
  if (y + size.height > rect.bottom()) y = std::max(rect.y, anchor_.y - size.height);
  panel_->arrange(context, math::Rect{x, y, size.width, size.height});
  layout_dirty_ = false;
}

void ContextMenu::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (panel_ == nullptr) return;
  // 只画面板（透明遮罩：不铺 overlay 色，面板外完全透出下层内容）。
  panel_->paint(context, canvas);
}

// —— 条目面转发 ——
//
// 三个入口（`items`/`count` 属性 + `activate_item` 动作）全部转发给内部面板：
// 面板才是条目的真值源，这里做“第二个真理”必然分叉。
auto ContextMenu::get_property(std::string_view name) const -> std::optional<std::string> {
  if (panel_ != nullptr) {
    if (auto value = panel_->get_property(name); value.has_value()) return value;
  }
  return Element::get_property(name);
}

auto ContextMenu::property_names() const -> std::vector<std::string_view> {
  auto names = Element::property_names();
  names.push_back("items");
  names.push_back("count");
  return Element::with_universal(names);
}

auto ContextMenu::invoke_action(std::string_view action, std::string_view argument) -> bool {
  if (panel_ != nullptr && panel_->invoke_action(action, argument)) return true;
  return Element::invoke_action(action, argument);
}

auto ContextMenu::on_event(const RenderContext& context, Event& event) -> bool {
  switch (event.kind) {
    case EventKind::KeyDown:
      if (event.key == "Escape" || event.key == "Esc") {
        event.handled = true;
        if (on_close) on_close();
        return true;
      }
      // 面板内的键盘导航（↑↓/Enter）转给面板。
      return panel_->on_event(context, event);
    case EventKind::MouseMove:
      (void)panel_->on_event(context, event);
      return false;  // 面板外移动穿透（hover 下层内容照常）
    case EventKind::Wheel:
      // 面板上的滚轮转面板；面板外穿透（滚动下层内容）。
      return panel_->bounds().contains(event.position) && panel_->on_event(context, event);
    case EventKind::Click:
    case EventKind::MouseDown: {
      // dismiss barrier：面板内走条目；面板外触发关闭。两者都消费（见类注释）。
      if (panel_->bounds().contains(event.position)) {
        // **面板内：鼠标按下不激活**（同 `MenuPanel` 的约定）——
        // 否则按下就关菜单，右键菜单会“一点就消失”，而且漏出的 `MouseUp`/`Click`
        // 会落到下面那个元素上。
        if (event.kind == EventKind::MouseDown) {
          (void)panel_->on_event(context, event);   // 只做高亮
          return true;
        }
        return panel_->on_event(context, event);
      }
      // 面板外：点击屏障。`MouseDown` 时**不关**——要等真正的 `Click`，
      // 否则“右键按住拖一下再松开”会被当成关闭，而下一次点击又穿透到下层。
      if (event.kind == EventKind::MouseDown) return true;
      event.handled = true;
      if (on_close) on_close();
      return true;
    }
    // 双击/三击是我们认识的手势（不是“两次独立的单击”）：收下，不冒泡。
    // 首次按放的 `Click` 已经把条目激活并关了面板，这里只负责别把第二条
    // 点击族事件漏给下层。
    case EventKind::DoubleClick:
    case EventKind::TripleClick:
      event.handled = true;
      return true;
    default:
      return false;
  }
}

}  // namespace st::ui

// ── 组件登记（`st/ui/core/component_registry.hpp`）────────────────────────
//
// 一行一个组件，展开后包含**静态登记**（本 .o 进产物即在 main 前完成注册）
// 与**导入锚点**（`import_components<T>()` 取它的地址，把本 .o 拉进产物）。
// 所以：真的用到组件 → 自动注册；要按名字建 → 另调 import。
ST_UI_COMPONENT_IMPL(::st::ui::MenuPanel);
ST_UI_COMPONENT_IMPL(::st::ui::MenuBar);
ST_UI_COMPONENT_IMPL(::st::ui::ContextMenu);
