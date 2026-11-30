#include "st/ui/components/tabs.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <string>
#include <utility>
#include <vector>
#include <optional>

#include "st/core/string.hpp"
#include "st/core/log.hpp"
#include "st/raster/canvas.hpp"
#include "st/raster/paint.hpp"
#include "st/math/path.hpp"
#include "st/ui/icon.hpp"
#include "st/ui/text_port.hpp"

#include "components_internal.hpp"

namespace st::ui {

using components_internal::text_port_of;

namespace {

// —— 几何常量（颜色/间距/字号一律取自 `context.theme` 的 token）——
constexpr float k_min_tab_width = 36.0f;    // 标签项最小宽度（避免空标签塌陷）

/// 标签**文字左右内边距**的缺省值（逻辑 px）。
///
/// 内边距是**观感可调量**：`set_tab_padding` / 属性面 `tab_padding`。
/// `apply_theme` 每帧把“主题 token 或调用方显式值”落进 `tab_padding_`，
/// 所以这里的常量只在主题缺 token 时兜底。
///
/// 12（`space_md`）：旧值是 16，实测标签内两侧留白过多、一排标签占宽偏大；
/// 12 与控件内边距同档，“标签内边距 = 内容内边距”成一条可陈述的规则。
constexpr float k_default_tab_pad = 12.0f;
/// 活动胶囊/ hover 底块的**上下**余白（左右已由项间距 `tab_gap` 留出）。
///
/// 4 → 2：胶囊上下各让 4px 时只剩 26px 高（标签条 34），视觉上像一条**细横条**
/// 浮在中间；2 让胶囊更贴近整条高度，行内阅读更紧凑。
constexpr float k_capsule_v_inset = 2.0f;
/// 关闭钮命中区边长（大于视觉 × 本体，好点）。
constexpr float k_close_zone = 20.0f;
constexpr float k_close_glyph = 9.0f;       // × 视觉尺寸（8 在 1.5x DPI 下偏细）
constexpr float k_modified_dot = 6.0f;      // 修改点直径
constexpr float k_arrow_zone = 18.0f;       // 溢出箭头命中区宽
constexpr float k_arrow_glyph = 6.0f;       // 箭头视觉尺寸
constexpr float k_wheel_step = 48.0f;       // 滚轮一格的滚动步长（与编辑器行滚一致）
constexpr float k_add_zone = 24.0f;         // 「+」命中区宽（终端/编辑器标签栏惯例）
constexpr float k_trailing_zone = 30.0f;    // 尾部动作钮命中区宽
// 图标盒径**不用常量**：取主题 `Metrics::icon_size_sm`（20）——与活动栏的
// `Button(Size::Small)` 是**同一个 token**。
//
// **「+」与尾部动作钮共用同一盒径与渲染通道**（`Icon::draw`）。
// 旧实现两个差异：① 「+」是手画十字、尺寸 9px（而图标钮 20px）；
// ② 两者命中区不同（24 vs 30）。摆在一起就是“大大小小不统一”（用户实测报的）。
// 现在尺寸/笔画完全一致，命中区差异保留（「+」靠右侧，与标签区相邻，稍窄更自然）。

// 指示条动画状态机：`idle` 无动画；`pending` 已切换但尚未读到推进的时间轴。
constexpr double k_anim_idle = -1.0;
constexpr double k_anim_pending = -2.0;

// 缓出曲线已上提到 `st::ui::ease_out(theme, t)`（主题令牌驱动）。
// 此处的私有实现与 `toggle.cpp` 那份原本是同型的两份，已一并改用公共入口。

/// 画 ×（两条对角线，stroke_path 走线条；颜色由调用方给）。
void draw_cross(raster::Surface& canvas, math::Point center, float size, math::Color color) {
  const float half = size * 0.5f;
  math::Path cross;
  cross.move_to(math::Point{center.x - half, center.y - half});
  cross.line_to(math::Point{center.x + half, center.y + half});
  cross.move_to(math::Point{center.x + half, center.y - half});
  cross.line_to(math::Point{center.x - half, center.y + half});
  canvas.stroke_path(cross, raster::Paint::solid(color), 1.5f);
}

/// 画实心小三角（箭头；`degrees` 为指向）。
void draw_triangle(raster::Surface& canvas, math::Point tip, float size, float degrees,
                   math::Color color) {
  const double radians = static_cast<double>(degrees) * 3.14159265358979323846 / 180.0;
  const float dx = static_cast<float>(std::cos(radians));
  const float dy = static_cast<float>(std::sin(radians));
  const float px = -dy;
  const float py = dx;
  math::Path triangle;
  triangle.move_to(tip);
  triangle.line_to(math::Point{tip.x - dx * size + px * size * 0.5f,
                               tip.y - dy * size + py * size * 0.5f});
  triangle.line_to(math::Point{tip.x - dx * size - px * size * 0.5f,
                               tip.y - dy * size - py * size * 0.5f});
  triangle.close();
  canvas.fill_path(triangle, raster::Paint::solid(color));
}

}  // namespace

Tabs::Tabs() {
  set_focusable(true);
  style_.direction = FlexDirection::Row;
  // 标签页本体不悬浮（悬浮的是每个 tab 子项），背景透明
  set_hover_effect(HoverEffect{.enabled = false});
}

void Tabs::set_tabs(std::vector<std::string> labels) {
  labels_ = std::move(labels);
  keys_.assign(labels_.size(), std::string{});
  modified_.assign(labels_.size(), char{0});
  closable_.assign(labels_.size(), char{0});
  widths_.clear();
  total_width_ = 0.0f;
  hover_index_ = -1;
  scroll_offset_ = 0.0f;
  if (active_ >= labels_.size()) active_ = labels_.empty() ? 0 : labels_.size() - 1;
  // 整表替换同 `sync_tabs`：同步不动画，直接吸附（指示条随后由首帧布局定位）。
  indicator_start_ = k_anim_idle;
  mark_layout_dirty();
}

void Tabs::add_tab(std::string label) {
  labels_.push_back(std::move(label));
  keys_.emplace_back();
  modified_.push_back(char{0});
  closable_.push_back(char{0});
  widths_.clear();
  total_width_ = 0.0f;
  mark_layout_dirty();
}

void Tabs::clear_tabs() {
  labels_.clear();
  keys_.clear();
  modified_.clear();
  closable_.clear();
  widths_.clear();
  total_width_ = 0.0f;
  active_ = 0;
  hover_index_ = -1;
  scroll_offset_ = 0.0f;
  mark_layout_dirty();
}

void Tabs::sync_tabs(const std::vector<Tab>& tabs) {
  // 按 key（空则 label 值）对齐，**次序以新数据为准**（语义同 `List::sync_items`：
  // 同 key 仍是同一标签，但位置跟随新数据重排）。Tabs 的标签是纯数据自绘，
  // 「复用」的意义在活动态：**活动 key 保留则指向新位置，消失则夹取**（不派发回调，
  // 数据刷新不是用户选择）。
  const std::string active_before = std::string(active_key());
  std::vector<std::string> next_labels;
  std::vector<std::string> next_keys;
  std::vector<char> next_modified;
  std::vector<char> next_closable;
  next_labels.reserve(tabs.size());
  next_keys.reserve(tabs.size());
  next_modified.reserve(tabs.size());
  next_closable.reserve(tabs.size());
  for (const Tab& tab : tabs) {
    next_labels.push_back(tab.label);
    next_keys.push_back(tab.key);
    next_modified.push_back(tab.modified ? char{1} : char{0});
    next_closable.push_back(tab.closable ? char{1} : char{0});
  }
  labels_ = std::move(next_labels);
  keys_ = std::move(next_keys);
  modified_ = std::move(next_modified);
  closable_ = std::move(next_closable);
  std::size_t next_active = 0;
  if (!labels_.empty()) {
    // 初次同步（旧表为空）：首项；活动 key 保留：指向新位置；
    // 活动 key 消失：夹取旧索引（数据刷新不是用户选择，不派发回调）。
    next_active = labels_.empty() ? std::size_t{0}
                                  : std::min(active_, labels_.size() - 1);
    if (!active_before.empty()) {
      for (std::size_t index = 0; index < labels_.size(); ++index) {
        const std::string_view candidate = keys_[index].empty()
                                               ? std::string_view(labels_[index])
                                               : std::string_view(keys_[index]);
        if (candidate == active_before) {
          next_active = index;
          break;
        }
      }
    }
  }
  const std::size_t active_before_index = active_;
  active_ = next_active;
  widths_.clear();
  total_width_ = 0.0f;
  hover_index_ = -1;
  // **数据同步不能把指示条动画吸没，也不能把它重置在半程**——两种情形分开：
  // · 活动项**没变**（只是标题/集合变了）：吸附到当前位置（idle），
  //   上一轮切换动画（若在进行中）继续不受影响；
  // · 活动项**变了**（数据说活动 key 挪了位）：这是布局事实的变化，从当前位置
  //   滑过去（pending + 快照 from）。
  // 旧写法一律置 pending：上游周期性改标题（zsh 空闲时在 'zsh' ↔ 完整路径间
  // 振荡）每帧触发同步，动画永远被重置在半程（实测钉在 t≈0.7，看着"没对齐"）。
  if (next_active != active_before_index) {
    indicator_from_x_ = indicator_x_;
    indicator_from_width_ = indicator_width_;
    indicator_start_ = k_anim_pending;
  }
  // 活动未变时**不动动画状态**：进行中的切换动画（用户刚点完标签、
  // on_change 改了上游状态、本帧同步回来）继续播完——置 idle 会把它吸没，
  // 置 pending 会从半程重新起步（高频同步下永远走不完，即本次缺陷）。
  set_scroll_offset(scroll_offset_);
  mark_layout_dirty();
}

void Tabs::set_tab_meta(std::size_t index, bool modified, bool closable) {
  if (index >= labels_.size()) return;
  modified_[index] = modified ? char{1} : char{0};
  closable_[index] = closable ? char{1} : char{0};
  mark_dirty();
}

auto Tabs::tab_modified(std::size_t index) const -> bool {
  return index < modified_.size() && modified_[index] != char{0};
}

auto Tabs::tab_closable(std::size_t index) const -> bool {
  return index < closable_.size() && closable_[index] != char{0};
}

auto Tabs::active_key() const -> std::string_view {
  return tab_key(active_);
}

auto Tabs::tab_key(std::size_t index) const -> std::string_view {
  if (index >= labels_.size()) return std::string_view{};
  return keys_[index].empty() ? std::string_view(labels_[index]) : std::string_view(keys_[index]);
}

auto Tabs::index_of_key(std::string_view key) const -> std::optional<std::size_t> {
  for (std::size_t index = 0; index < labels_.size(); ++index) {
    const std::string_view candidate =
        keys_[index].empty() ? std::string_view(labels_[index]) : std::string_view(keys_[index]);
    if (candidate == key) return index;
  }
  return std::nullopt;
}

auto Tabs::tab_label(std::size_t index) const -> std::string_view {
  return index < labels_.size() ? std::string_view(labels_[index]) : std::string_view{};
}

auto Tabs::index_of_label(std::string_view label) const -> std::optional<std::size_t> {
  for (std::size_t index = 0; index < labels_.size(); ++index) {
    if (labels_[index] == label) return index;
  }
  return std::nullopt;
}

void Tabs::set_max_tab_width(float width) noexcept {
  // ≤ 0 = 不限制；上限也不必小于最小宽度（否则夹无可夹）。
  const float next = width > 0.0f ? std::max(width, k_min_tab_width) : 0.0f;
  if (next == max_tab_width_) return;
  max_tab_width_ = next;
  widths_.clear();   // 宽度缓存作废，布局期重建
  total_width_ = 0.0f;
  mark_layout_dirty();
  mark_dirty();
}

void Tabs::set_tab_padding(float padding) {
  const float next = std::max(0.0f, padding);
  tab_padding_explicit_ = true;
  if (next == tab_padding_) return;
  tab_padding_ = next;
  widths_.clear();
  total_width_ = 0.0f;
  mark_layout_dirty();
  mark_dirty();
  // 主题重算的**显式声明**：`apply_theme` 会读 `tab_padding_`（缺省时用它），
  // 而 `UiRoot` 只在「主题换过」或「本元素请求了重算」时才跑 `apply_theme`
  // （见 `src/ui/ui_root.cpp` 的 `apply_theme_tree`）。少了这一行，本 setter
  // 就是「设了参数、`get` 回读对、画面不动」——契约扫描
  // `theme_style_input_setters_declare_refresh` 抓到的正是它。
  request_theme_refresh();
}

void Tabs::set_tab_gap(float gap) {
  const float next = std::max(0.0f, gap);
  tab_gap_explicit_ = true;
  if (next == gap_) return;
  gap_ = next;
  widths_.clear();
  total_width_ = 0.0f;
  mark_layout_dirty();
  mark_dirty();
  request_theme_refresh();   // 理由同 `set_tab_padding`
}

void Tabs::set_tab_radius(float radius) {
  const float next = std::max(0.0f, radius);
  tab_radius_explicit_ = true;
  if (next == tab_radius_) return;
  tab_radius_ = next;
  mark_dirty();
  request_theme_refresh();   // 理由同 `set_tab_padding`
}

void Tabs::set_active(std::size_t index, bool notify) {
  if (labels_.empty()) return;
  const std::size_t clamped = std::min(index, labels_.size() - 1);
  if (clamped == active_) {
    // 同项重复激活：不重置指示条动画，但仍要保证它可见（溢出时可能正滚在别处）。
    scroll_to_visible(active_);
    return;
  }
  active_ = clamped;
  indicator_from_x_ = indicator_x_;
  indicator_from_width_ = indicator_width_;
  indicator_start_ = k_anim_pending;
  scroll_to_visible(active_);
  mark_dirty();
  if (notify && on_change) on_change(active_);
}

auto Tabs::active_label() const -> std::string_view { return tab_label(active_); }

auto Tabs::tab_rect(std::size_t index) const -> math::Rect {
  if (index >= widths_.size()) return math::Rect{};
  // 左缘 x 走**前缀和**（O(1)）：旧实现从 0 累加到 index，而 `paint_content` 对每个 index
  // 都调它 → 绘制 O(N²)（实测 1000 个标签 2.437 ms，比值 11.48 被规模门禁抓住）。
  const float offset = index < offsets_.size() ? offsets_[index] : 0.0F;
  return math::Rect{bounds_.x - scroll_offset_ + offset, bounds_.y, widths_[index],
                    bounds_.height};
}

auto Tabs::max_scroll() const noexcept -> float {
  // 可滚动的是**标签区**：尾部动作区（「+」/动作钮/自定义内容）固定不滚，
  // 占用的宽度不算进可视宽——否则最后几个标签被尾部钮盖住还以为能滚到。
  const float overflow = total_width_ - std::max(0.0f, bounds_.width - trailing_width());
  return overflow > 0.0f ? overflow : 0.0f;
}

void Tabs::set_scroll_offset(float offset) {
  const float clamped = std::clamp(offset, 0.0f, max_scroll());
  if (clamped == scroll_offset_) return;
  scroll_offset_ = clamped;
  mark_dirty();
}

auto Tabs::close_rect(std::size_t index) const -> math::Rect {
  if (!tab_closable(index) || index >= widths_.size()) return math::Rect{};
  const math::Rect tab = tab_rect(index);
  if (tab.is_empty()) return math::Rect{};
  // × 固定在标签右侧（留 padding 内缩），命中区稍大。
  const float y = tab.y + (tab.height - k_close_zone) * 0.5f;
  return math::Rect{tab.right() - k_close_zone - tab_padding_ * 0.5f, y,
                    k_close_zone, k_close_zone};
}

auto Tabs::arrow_left_rect() const -> math::Rect {
  if (max_scroll() <= 0.0f) return math::Rect{};
  return math::Rect{bounds_.x, bounds_.y, k_arrow_zone, bounds_.height};
}

auto Tabs::arrow_right_rect() const -> math::Rect {
  // 右缘被「+」/动作钮占据时，箭头退到它们内侧（尾部元素共用右缘，贴边的是常驻语义）。
  const float reserved = add_rect().is_empty() ? 0.0f : k_add_zone;
  if (max_scroll() <= 0.0f) return math::Rect{};
  return math::Rect{bounds_.right() - k_arrow_zone - reserved, bounds_.y, k_arrow_zone,
                    bounds_.height};
}

auto Tabs::overflow_arrow_rect(bool right) const -> math::Rect {
  return right ? arrow_right_rect() : arrow_left_rect();
}

auto Tabs::add_rect() const -> math::Rect {
  // 「+」贴右缘（箭头占位时在其内侧）——与溢出箭头共享尾部。
  if (!show_add_ || !on_add || bounds_.is_empty()) return math::Rect{};
  return math::Rect{bounds_.right() - k_add_zone, bounds_.y, k_add_zone, bounds_.height};
}

// —— 尾部动作区 ——
// 几何（从右往左）：[溢出箭头贴边] [「+」] [动作钮…] [自定义内容] [标签滚动区]。
// 动作钮排在「+」左侧——「+」与箭头是"结构性"尾部，动作钮是"内容性"尾部。

auto Tabs::trailing_width() const -> float {
  float width = add_rect().is_empty() ? 0.0f : k_add_zone;
  width += static_cast<float>(trailing_.size()) * k_trailing_zone;
  if (trailing_content_ != nullptr && !trailing_content_->bounds().is_empty()) {
    width += trailing_content_->bounds().width;
  }
  return width;
}

auto Tabs::trailing_rect(std::size_t slot) const -> math::Rect {
  if (slot >= trailing_.size() || bounds_.is_empty()) return math::Rect{};
  // 「+」左缘起，逐槽向左排（slot 大的在更左侧）。
  float right = bounds_.right();
  const math::Rect plus = add_rect();
  if (!plus.is_empty()) right = plus.x;
  right -= static_cast<float>(trailing_.size() - 1 - slot) * k_trailing_zone;
  return math::Rect{right - k_trailing_zone, bounds_.y + 2.0f, k_trailing_zone,
                    std::max(0.0f, bounds_.height - 4.0f)};
}

auto Tabs::add_trailing_button(std::string icon, std::string tooltip,
                               std::function<void()> on_click, bool enabled,
                               bool active) -> std::size_t {
  trailing_.push_back(TrailingButton{std::move(icon), std::move(tooltip), std::move(on_click),
                                     enabled, active, false});
  mark_layout_dirty();
  mark_dirty();
  return trailing_.size() - 1;
}

void Tabs::set_trailing_enabled(std::size_t slot, bool enabled) {
  if (slot >= trailing_.size() || trailing_[slot].enabled == enabled) return;
  trailing_[slot].enabled = enabled;
  mark_dirty();
}

void Tabs::remove_trailing(std::size_t slot) {
  if (slot >= trailing_.size()) return;
  trailing_.erase(trailing_.begin() + static_cast<std::ptrdiff_t>(slot));
  hover_trailing_ = -1;
  mark_layout_dirty();
  mark_dirty();
}

void Tabs::clear_trailing_buttons() {
  if (trailing_.empty()) return;
  trailing_.clear();
  hover_trailing_ = -1;
  mark_layout_dirty();
  mark_dirty();
}

void Tabs::begin_trailing_sync() {
  trailing_sync_open_ = true;
  trailing_sync_used_ = 0U;
}

auto Tabs::sync_trailing_button(std::string icon, std::string tooltip,
                                std::function<void()> on_click, bool enabled,
                                bool active) -> std::size_t {
  // 声明式每帧重建尾部区的**唯一正确入口**（begin…逐个 sync…finish）。
  //
  // 为什么需要它：`add_trailing_button` 是可变追加，声明式重组每帧跳同一个
  // configure 时会堆叠（实测：gbcode 的 md 预览钮「越点越多」、堆了十几个图标）。
  // 本对接口把「先清后加」的惯例内化进组件：begin 记录起点，第 N 次 sync 落在
  // 第 N 槽——槽存在则**复用**（只更新 icon/tooltip/callback/enabled，hover 态保留），
  // 不存在则追加；本轮 begin 之后未覆盖到的旧槽在 finish 时收掉。
  // 重复 begin（同一帧多次重组）等价重开一轮，安全。
  if (!trailing_sync_open_) {
    // 不在 begin/end 之间调 = 调用方当普通追加用（手搭路径，如 terminal）——
    // 照常工作，但值得留一条日志：声明式里这么用几乎必是又踩了堆叠坑。
    st::log::warn("[ui] Tabs::sync_trailing_button 在 begin_trailing_sync 之外调用——"
                  "若在声明式 configure 里，请改用 begin/sync 对（否则每帧追加会堆叠）");
  }
  const std::size_t slot = trailing_sync_used_++;
  if (slot < trailing_.size()) {
    TrailingButton& dst = trailing_[slot];
    // `active` 必须进变更检测：它是**开关状态**，不进的话“预览开了但图标不亮”
    //（置位不重绘，只在下一帧碰巧因别的理由重绘时才亮）。
    const bool changed = dst.icon != icon || dst.tooltip != tooltip ||
                         dst.enabled != enabled || dst.active != active;
    dst.icon = std::move(icon);
    dst.tooltip = std::move(tooltip);
    dst.on_click = std::move(on_click);
    dst.enabled = enabled;
    dst.active = active;
    if (changed) mark_dirty();
    return slot;
  }
  trailing_.push_back(TrailingButton{std::move(icon), std::move(tooltip), std::move(on_click),
                                     enabled, active, false});
  mark_layout_dirty();
  mark_dirty();
  return trailing_.size() - 1;
}

void Tabs::finish_trailing_sync() {
  // 收尾：本轮没被 sync 覆盖到的旧槽 = 调用方已不需要（目标态比旧态短）。
  if (!trailing_sync_open_) return;
  trailing_sync_open_ = false;
  if (trailing_sync_used_ < trailing_.size()) {
    trailing_.resize(trailing_sync_used_);
    hover_trailing_ = -1;
    mark_layout_dirty();
    mark_dirty();
  }
}

void Tabs::set_trailing_content(std::unique_ptr<Element> content) {
  if (trailing_content_ != nullptr) {
    // 摘除：从 children_ 里取回，离开作用域即析构。
    (void)remove_child(trailing_content_);
    trailing_content_ = nullptr;
  }
  if (content != nullptr) {
    trailing_content_ = add_child(std::move(content));
  }
  mark_layout_dirty();
  mark_dirty();
}

void Tabs::scroll_to_visible(std::size_t index) {
  if (index >= widths_.size() || widths_.size() != labels_.size()) return;
  const math::Rect tab = tab_rect(index);
  const float left_leak = bounds_.x - tab.x;                       // 左侧溢出量
  const float right_leak = tab.right() - bounds_.right();          // 右侧溢出量
  if (left_leak > 0.0f) {
    set_scroll_offset(scroll_offset_ - left_leak);
  } else if (right_leak > 0.0f) {
    set_scroll_offset(scroll_offset_ + right_leak);
  }
}

auto Tabs::tab_index_at(math::Point point) const -> std::optional<std::size_t> {
  if (point.y < bounds_.y || point.y >= bounds_.bottom()) return std::nullopt;
  for (std::size_t index = 0; index < widths_.size(); ++index) {
    const math::Rect tab = tab_rect(index);
    if (point.x >= tab.x && point.x < tab.right()) return index;
  }
  return std::nullopt;
}

void Tabs::rebuild_widths(const RenderContext& context) const {
  const TextPort& port = text_port_of(context);
  const float pad = tab_padding_;
  widths_.clear();
  widths_.reserve(labels_.size());
  float total = 0.0f;
  for (std::size_t index = 0; index < labels_.size(); ++index) {
    // 文本宽度**封顶**在 `max_tab_width_`：超长标题（shell OSC 带完整路径）
    // 省略号显示——绘制端 `ellipsize` 按 text_room 截断，这里先把标签自身
    // 宽度限住，否则一个长标签就把同栏其他标签挤出可视区。
    float text = port.measure_width(labels_[index], style_.font_size);
    if (max_tab_width_ > 0.0f) {
      text = std::min(text, max_tab_width_);
    }
    // 可关闭项与修改点占用的额外横向空间（× 与圆点都在标签内部右侧/文本旁）。
    float extra = 0.0f;
    if (index < closable_.size() && closable_[index] != char{0}) extra += k_close_zone;
    if (index < modified_.size() && modified_[index] != char{0}) extra += k_modified_dot + 4.0f;
    const float width = std::max(text, k_min_tab_width) + pad * 2.0f + extra;
    widths_.push_back(width);
    total += width;
  }
  // **前缀和**：`tab_rect` 据此 O(1) 拿到左缘 x（不再逐项累加 → 绘制从 O(N²) 回到 O(N)）。
  offsets_.assign(widths_.size(), 0.0F);
  {
    float running = 0.0F;
    for (std::size_t index = 0; index < widths_.size(); ++index) {
      offsets_[index] = running;
      running += widths_[index] + gap_;
    }
  }
  if (!labels_.empty() && gap_ > 0.0f) {
    total += gap_ * static_cast<float>(labels_.size() - 1);
  }
  total_width_ = total;
}

void Tabs::apply_theme(const Theme& theme) {
  const Palette& colors = theme.colors();
  const Metrics& metrics = theme.metrics();
  style_.font_size = metrics.font_base;
  // 字重 **Regular**：标签页文字是“导航标签”，不是标题。一排标签全加重会显得
  // 发黑、发脏（用户：“除了特别需要突出的 UI 元素都不要用黑体”）。
  // **激活态**靠胶囊底（`primary_soft`）+ 主色文字表达，不靠字重。
  style_.font_weight = FontWeight::Regular;
  style_.color = enabled_ ? colors.text : colors.text_faint;
  style_.radius = metrics.radius_sm;
  style_.background = math::Color{0, 0, 0, 0};  // 标签条透明，仅 hover/指示条着色
  style_.border_width = 0.0f;
  style_.border_color = math::Color{0, 0, 0, 0};
  style_.text_align = TextAlign::Center;
  style_.direction = FlexDirection::Row;
  style_.align_items = Align::Center;
  // 紧凑度三量：缺省跟主题 token（内边距 12 = `space_md`、项间距 4 = `space_xs`、
  // 胶囊圆角 6 = `radius_sm`）；调用方显式设过就不覆盖（与文本显式覆盖同一条惯例）。
  //
  // 为何胶囊圆角不再是 `radius_md`（10）：那是 26~34px 高胶囊的“半圆”值，
  // 圆角吃掉了标签两侧一大截视觉宽，与紧邻的方正控件不在一个语言里。
  // 6（`radius_sm`）与大号按钮的圆角同档，“标签 = 矮一档的圆角按钮”读起来才不散。
  if (!tab_padding_explicit_) tab_padding_ = metrics.space_md;
  if (!tab_gap_explicit_) gap_ = metrics.space_xs;
  if (!tab_radius_explicit_) tab_radius_ = metrics.radius_sm;
  // 未显式设过且主题也没给（`space_md` 为 0 的极端主题）时用兜底值。
  // ⚠ 只在**非显式**时兜底：否则 `set tab_padding=0`（真的想贴边）会被每帧抹回 12，
  // 症状是“`get` 读完是 12、设 0 也没报错、就是不变”。
  if (!tab_padding_explicit_ && tab_padding_ <= 0.0f) tab_padding_ = k_default_tab_pad;
  // 显式排版覆盖最后回放（与 Text/Button 同口径）：字号覆盖直接改写 style_，
  // 颜色覆盖存起来供 paint_content 的文本取色用（三态色在绘制时才解析）。
  apply_text_overrides();
}

void Tabs::measure(const RenderContext& context, const Constraints& constraints) {
  apply_theme(context.theme);
  rebuild_widths(context);
  float width = style_.has_explicit_width() ? style_.width : total_width_;
  float height = style_.has_explicit_height() ? style_.height : context.theme.metrics().control_height;
  width = std::clamp(width, style_.min_width, style_.max_width);
  height = std::clamp(height, style_.min_height, style_.max_height);
  if (constraints.max_width < kUnbounded) width = std::min(width, constraints.max_width);
  if (constraints.max_height < kUnbounded) height = std::min(height, constraints.max_height);
  measured_ = math::Size{width, height};
}

void Tabs::arrange(const RenderContext& context, math::Rect rect) {
  Element::arrange(context, rect);
  // 尾部自定义内容：排在动作钮左侧、高取内容行高（自然尺寸测量）。
  if (trailing_content_ != nullptr) {
    const float content_h = std::max(0.0f, rect.height - 8.0f);
    trailing_content_->measure(context, Constraints{});
    const float w = trailing_content_->measured_size().width;
    const float left = rect.right() - trailing_width();
    trailing_content_->arrange(context,
                               math::Rect{left, rect.y + 4.0f, w, content_h});
  }
  // 容器变窄/标签减少后旧偏移可能越界：夹回合法范围。
  const float clamped = std::clamp(scroll_offset_, 0.0f, max_scroll());
  if (clamped != scroll_offset_) scroll_offset_ = clamped;
}

auto Tabs::resolve_indicator(const RenderContext& context, math::Rect target) const -> math::Rect {
  const double now = context.time_seconds;
  const bool advancing = now > last_time_;
  const auto snapped = [&target, this]() -> math::Rect {
    indicator_x_ = target.x;
    indicator_width_ = target.width;
    return target;
  };

  if (indicator_start_ == k_anim_idle || !enabled_) {
    last_time_ = now;
    return snapped();
  }
  if (indicator_start_ == k_anim_pending) {
    last_time_ = now;
    if (!advancing) {  // 静态帧/离屏首帧：直接到位，避免画面停在半程
      indicator_start_ = k_anim_idle;
      return snapped();
    }
    indicator_start_ = now;
    indicator_from_x_ = indicator_x_;
    indicator_from_width_ = indicator_width_;
    return math::Rect{indicator_from_x_, target.y, indicator_from_width_, target.height};  // 起步帧停在旧位置
  }

  const double duration = static_cast<double>(context.theme.metrics().motion_normal) / 1000.0;
  const double elapsed = now - indicator_start_;
  last_time_ = now;
  if (duration <= 0.0 || elapsed >= duration || !advancing) {
    indicator_start_ = k_anim_idle;
    return snapped();
  }
  const float t = st::ui::ease_out(context.theme, static_cast<float>(elapsed / duration));
  indicator_x_ = indicator_from_x_ + (target.x - indicator_from_x_) * t;
  indicator_width_ = indicator_from_width_ + (target.width - indicator_from_width_) * t;
  return math::Rect{indicator_x_, target.y, indicator_width_, target.height};
}

void Tabs::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  // 空表仍要画「+」（新建入口不能随最后一个标签消失——终端/编辑器的常态
  // 就是“关到零再点 + 重开”）；标签本体为空则跳过主体循环。
  if (bounds_.is_empty()) return;
  // ## 宽度缓存的失效判定（2026-11-28 修正）
  //
  // 旧写法是 `if (widths_.size() != labels_.size()) rebuild_widths(context);` ——
  // 它只挡得住“标签**个数**变了”。而 `set_tab_padding` / `set_tab_gap` / `set_tab_max_tab_width`
  // 改的是**每项的宽与项间距**，个数一点没变：它们把 `widths_` 清空后，下一帧重建
  // 出来的元素个数与之前**完全相同**，于是这个判据恒假 —— 缓存永远不重建。
  //
  // 实测症状（`tabs_compactness_setters_reach_pixels`）：`set tab_padding=28` 改了 6294 个
  // 像素（`apply_theme` 真的跑了），而 `set tab_gap=18` **一个像素都没变**——
  // 因为 `offsets_`（前缀和）还是旧 gap 算的，而 `paint_content` 从不重算它。
  //
  // 判据改成“缓存已失效”而不是“尺寸对不上”：`widths_.clear()` 就是那三个 setter
  // 共同的失效动作（它们已经把 `widths_` 清空了，此处只需认这个事实）。
  if (widths_.size() != labels_.size()) rebuild_widths(context);

  const Palette& colors = context.theme.colors();
  const Metrics& metrics = context.theme.metrics();
  const TextPort& port = text_port_of(context);
  const float radius = style_.radius > 0.0f ? style_.radius : metrics.radius_sm;
  // 标签项底块（活动胶囊 / hover）的圆角走独立可调量：它是**用户看到的那个圆角**，
  // 与组件本体的 `style_.radius`（透明背景，看不见）不是一回事。
  //
  // ⚠ 判“没设过”不能用 `> 0`：`tab_radius = 0`（直角）是**合法值**，
  // 当成未设会静默退回圆角（症状：`set tab_radius=0` 回读 0、画面没变化）。
  const float tab_radius = tab_radius_explicit_ ? tab_radius_ : metrics.radius_sm;
  const float line = port.line_height(style_.font_size);
  const bool clipped = max_scroll() > 0.0f;
  if (clipped) canvas.push_clip_rect(bounds_);
  // **标签级视口剔除**：`offsets_` 是前缀和（单调递增），所以首/末可见标签可以
  // **二分**定位（与 `Tree`/`Table`/`MarkdownView` 同一手法）。
  //
  // 为何必须（2026-10-14，实测）：旧实现对**全部**标签逐个 `ellipsize` + `measure_width`
  // + `draw`，不看视口。1000 个标签里视口只装得下 ~6 个，却为全部 1000 个付文本度量——
  // 这是规模门禁比值 8.12 的**主要**来源（前缀和修掉的那部分 O(N²) 只占一小半）。
  std::size_t first_tab = 0;
  std::size_t last_tab = labels_.size();
  if (clipped && !offsets_.empty()) {
    const float clip_left = bounds_.x - scroll_offset_;
    const float clip_right = clip_left + bounds_.width;
    // 二分首个「右缘 > clip_left」的标签。
    std::size_t low = 0;
    std::size_t high = offsets_.size();
    while (low < high) {
      const std::size_t mid = low + (high - low) / 2U;
      if (bounds_.x - scroll_offset_ + offsets_[mid] + widths_[mid] > clip_left) {
        high = mid;
      } else {
        low = mid + 1U;
      }
    }
    first_tab = low;
    last_tab = first_tab;
    while (last_tab < offsets_.size() &&
           bounds_.x - scroll_offset_ + offsets_[last_tab] <= clip_right) {
      ++last_tab;
    }
  }
  (void)line;

  for (std::size_t index = first_tab; index < last_tab && index < labels_.size(); ++index) {
    const math::Rect tab = tab_rect(index);
    const bool is_active = index == active_;
    const bool is_hovered = static_cast<int>(index) == hover_index_;

        // **活动标签的胶囊底块**（选中态的主要表达）。
    //
    // 历史沿革：
    //   · 最早：底部 2px `primary` 指示条（用户 2026-10-21 要求去掉下划线）；
    //   · 中间：用 `surface`（比标签条底亮一档）——但现在标签条已与编辑器**同色**
    //     （`Surface::Content`），`surface` 与它几乎无差别，选中态等于看不见；
    //   · 现在：`primary_soft` 浅色底 + `primary` 主色文字（与菜单栏展开项同一套语言）。
    //
    // 圆角与上下余白都是**可调观感量**（`tab_radius` / `k_capsule_v_inset`）：
    // 旧值（`radius_md` 10 + 上下各 4）在 34 高的标签条上让胶囊只有 26 高、
    // 且两端半圆占到宽度的近一成，整个标签条看着“散而矮”。
    if (is_active && enabled_) {
      const math::Rect backdrop = tab.inset(
          math::Insets{0.0f, k_capsule_v_inset, 0.0f, k_capsule_v_inset});
      if (!backdrop.is_empty()) {
        canvas.fill_rect(backdrop, raster::Paint::solid(colors.primary_soft), tab_radius);
      }
    }

    if (is_hovered && !is_active && enabled_) {
      // hover 背景：比胶囊更淡（`surface_alt`），同一个圆角块（否则 hover 与选中
      // 两侧圆角不一致，鼠标划过时能看出“形状在变”）。
      const math::Rect backdrop = tab.inset(
          math::Insets{0.0f, k_capsule_v_inset, 0.0f, k_capsule_v_inset});
      if (!backdrop.is_empty()) {
        canvas.fill_rect(backdrop, raster::Paint::solid(colors.surface_alt), tab_radius);
      }
    }

    const std::string_view label = labels_[index];
    // 文本区起点：让出修改点（文本左侧）与 ×（右侧）。
    const bool show_dot = tab_modified(index);
    float text_left = tab.x;
    float text_right = tab.right();
    if (show_dot) text_left += k_modified_dot + 4.0f;
    if (tab_closable(index)) text_right -= k_close_zone;
    const float text_room = std::max(0.0f, text_right - text_left);
    if (!label.empty() && text_room > 0.0f) {
      const std::string shown = port.ellipsize(label, style_.font_size, text_room);
      const float text_width = port.measure_width(shown, style_.font_size);
      const float draw_x = text_left + (text_room - std::min(text_width, text_room)) * 0.5f;
      const float draw_y = tab.y + (tab.height - line) * 0.5f;
      math::Color color = colors.text_muted;
      if (!enabled_) {
        color = colors.text_faint;
      } else if (is_active) {
        // 活动标签用**主色**（配合 `primary_soft` 底块）：选中项的文字也参与表达，
        // 否则浅色底块在深色主题里几乎看不出。
        color = colors.primary;
      }
      // 显式文字色覆盖（DSL `BoxProps::color/hex_color`）盖过三态色：调用方
      // 设了就是"我不管激活态，这行字就是这个色"的显式意图（与 Badge 同口径）。
      if (const auto& override_color = text_color_override(); override_color.has_value()) {
        color = *override_color;
      }
      if (!shown.empty()) {
        port.draw(canvas, shown, math::Point{draw_x, draw_y}, style_.font_size, color);
      }
    }

    // 修改点：文本左侧小圆点（直径 6，text_muted）。
    if (show_dot) {
      const math::Point dot_center{tab.x + 2.0f + k_modified_dot * 0.5f,
                                   tab.center().y};
      canvas.fill_circle(dot_center, k_modified_dot * 0.5f,
                         raster::Paint::solid(colors.text_muted));
    }
    // ×：closable 且 hover（或活动项常显，编辑器习惯：活动标签的关闭键最常用）。
    if (tab_closable(index)) {
      const bool visible = is_hovered || is_active;
      if (visible && enabled_) {
        const math::Rect zone = close_rect(index);
        if (!zone.is_empty()) {
          draw_cross(canvas, zone.center(), k_close_glyph, colors.text_muted);
        }
      }
    }
  }

  // —— 选中指示条已移除（2026-10-21，用户要求“下划线去掉”）——
  //
  // 旧实现：活动标签底部一条 2px `primary` 的横线。
  // 去掉后选中态**完全由胶囊块表达**（见上面 `is_active` 那段）：
  // 同色底块 + 主色文字，已足够辨认，再加一条亮线就是重复表达。
  //
  // 保留的动画：胶囊块本身不做过渡（用户要的是“好看”而不是“能动”）；
  // `indicator_start_` 与 `resolve_indicator()` 仍保留在组件里（属性面/兼容），
  // 但**不再驱动绘制**。
  if (clipped) canvas.pop_clip();

  // 尾部「+」（画在裁剪区外，常驻可见；与溢出箭头同一层）。
  if (const math::Rect zone = add_rect(); !zone.is_empty()) {
    const Palette& colors2 = context.theme.colors();
    if (hover_add_ && enabled_) {
      const math::Rect backdrop = zone.inset(
          math::Insets{2.0f, metrics.space_xs, 2.0f, metrics.space_xs});
      if (!backdrop.is_empty()) {
        canvas.fill_rect(backdrop, raster::Paint::solid(colors2.surface_alt), radius);
      }
    }
    // 「+」字形：**与尾部动作钮同一渲染通道**（`Icon::draw` + 同一盒径/线宽口径）。
    //
    // 旧实现是手画的十字（`k_add_glyph = 9`、固定 1.5px 线），而尾部钮走
    // `Icon::draw`（`icon_size_sm = 20`、按 24 基准缩放）——两者摆在一起时
    // “+” 小而胖、“×”/垃圾桶大而细，看起来不配套（用户报“大大小小不统一”）。
    // 统一走 `Icon::draw` 后，尺寸/笔画与其它图标动作钮完全一致。
    const float glyph = metrics.icon_size_sm;
    const math::Rect glyph_box{zone.center().x - glyph * 0.5f, zone.center().y - glyph * 0.5f,
                               glyph, glyph};
    (void)Icon::draw(canvas, "plus", glyph_box, colors2.text_muted, 0.0f);
  }

  // 尾部动作钮（「+」左侧逐个排；自绘图标 + hover 提亮，禁用置灰）。
  for (std::size_t slot = 0; slot < trailing_.size(); ++slot) {
    const math::Rect zone = trailing_rect(slot);
    if (zone.is_empty()) continue;
    const TrailingButton& button = trailing_[slot];
    // 激活态（开关型钮，如 md 预览）：胶囊底 `primary_soft`——与活动标签底、
    // `Button::Variant::Soft` 同一套 token，三处一个视觉语言。
    if (button.enabled && (button.active || button.hovered)) {
      const math::Rect backdrop = zone.inset(
          math::Insets{1.0f, metrics.space_xs, 1.0f, metrics.space_xs});
      if (!backdrop.is_empty()) {
        canvas.fill_rect(backdrop,
                         raster::Paint::solid(button.active ? colors.primary_soft
                                                            : colors.surface_alt),
                         radius);
      }
    }
    const math::Color tint = !button.enabled ? colors.text_faint
                              : button.active  ? colors.primary
                              : button.hovered ? colors.text
                                               : colors.text_muted;
    // 图标盒径取主题令牌（与 `Button` 的 `Size::Small` **同一档**）：尾部钮
    // 与活动栏按钮是同一类「图标动作钮」，图标占盒比例必须一致，否则一个看着
    // 克制、一个顶着边缘。旧实现硬编码 15.0f（占盒 0.58）比活动栏（20/40=0.50）
    // 更满，与旁边的 tab 文字挤在一起——用户报「图标太丑」。
    const float glyph = metrics.icon_size_sm;
    const math::Rect glyph_box{zone.center().x - glyph * 0.5f, zone.center().y - glyph * 0.5f,
                               glyph, glyph};
    // 线宽传 0：`Icon::draw` 按「stroke/24 × 盒径」随盒缩放（与 `IconView`/
    // `Button`/标题栏**同口径**）。旧实现漏传（吃默认 2.0f 固定像素）——
    // 15px 盒里 2.0px 是声明值 1.7 的 1.18 倍，笔画糊成一团，这是「丑」的真根因。
    (void)Icon::draw(canvas, button.icon, glyph_box, tint, 0.0f);
  }

  // 溢出箭头（画在裁剪区外，常驻可见）。
  if (clipped) {
    const float mid_y = bounds_.center().y;
    if (scroll_offset_ > 0.0f) {
      const math::Rect zone = arrow_left_rect();
      canvas.fill_rect(zone, raster::Paint::solid(colors.surface), 4.0f);
      draw_triangle(canvas, math::Point{zone.x + 5.0f, mid_y}, k_arrow_glyph, 180.0f,
                    colors.text_muted);
    }
    if (scroll_offset_ < max_scroll()) {
      const math::Rect zone = arrow_right_rect();
      canvas.fill_rect(zone, raster::Paint::solid(colors.surface), 4.0f);
      draw_triangle(canvas, math::Point{zone.right() - 5.0f, mid_y}, k_arrow_glyph, 0.0f,
                    colors.text_muted);
    }
  }

  // 聚焦不再画环：标签条的选中态由「指示条 + 文本色」表达，整圈描在外缘
  // 观感像多了一层容器边框（用户要求标签头不显示边框）。键盘导航仍可用。
}

auto Tabs::on_event(const RenderContext& context, Event& event) -> bool {
  (void)context;
  switch (event.kind) {
    case EventKind::MouseMove: {
      const auto hit = tab_index_at(event.position);
      const int index = hit.has_value() ? static_cast<int>(*hit) : -1;
      const bool over_add = add_rect().contains(event.position);
      int over_trailing = -1;
      for (std::size_t slot = 0; slot < trailing_.size(); ++slot) {
        if (trailing_[slot].enabled && trailing_rect(slot).contains(event.position)) {
          over_trailing = static_cast<int>(slot);
          break;
        }
      }
      bool dirty = index != hover_index_ || over_add != hover_add_;
      if (over_trailing != hover_trailing_) {
        dirty = true;
        for (auto& button : trailing_) button.hovered = false;
        if (over_trailing >= 0) trailing_[static_cast<std::size_t>(over_trailing)].hovered = true;
      }
      if (dirty) {
        hover_index_ = index;
        hover_add_ = over_add;
        hover_trailing_ = over_trailing;
        mark_dirty();
      }
      return false;
    }
    case EventKind::HoverOut:
      if (hover_index_ != -1 || hover_add_ || hover_trailing_ != -1) {
        hover_index_ = -1;
        hover_add_ = false;
        hover_trailing_ = -1;
        for (auto& button : trailing_) button.hovered = false;
        mark_dirty();
      }
      return false;
    case EventKind::HoverIn:
      mark_dirty();
      return false;
    case EventKind::Wheel: {
      if (max_scroll() <= 0.0f) return false;
      // 滚轮向上（delta>0）= 向左看（内容后退），与垂直滚动习惯同构。
      set_scroll_offset(scroll_offset_ - event.wheel_delta * k_wheel_step);
      return true;
    }
    case EventKind::MouseDown:
      // **右键**：只报“右键了哪一项”，**不改选中**（与 `Tree::on_context_menu`
      // 同一形态与同一理由：右键不应当把用户的上下文从当前项上搮走）。
      if (event.button == 2) {
        if (!on_context_menu) return false;
        const auto index = tab_index_at(event.position);
        if (index.has_value()) on_context_menu(*index);
        event.handled = true;
        return true;
      }
      [[fallthrough]];
    case EventKind::MouseUp:
    case EventKind::Click:
    case EventKind::DoubleClick:
    case EventKind::TripleClick: {
      // 非右键的 `MouseDown` 落到这里继续走原有的命中/选中逻辑（上分支只拦右键）。
      if (!enabled_) return false;
      // 尾部动作钮、「+」与溢出箭头优先于标签（都在右缘固定区，不随滚动动）。
      if (event.kind == EventKind::Click) {
        for (std::size_t slot = 0; slot < trailing_.size(); ++slot) {
          const math::Rect zone = trailing_rect(slot);
          if (trailing_[slot].enabled && !zone.is_empty() && zone.contains(event.position)) {
            if (trailing_[slot].on_click) trailing_[slot].on_click();
            return true;
          }
        }
        if (add_rect().contains(event.position)) {
          if (on_add) on_add();
          return true;
        }
      }
      if (max_scroll() > 0.0f) {
        if (arrow_left_rect().contains(event.position)) {
          set_scroll_offset(scroll_offset_ - k_arrow_zone * 2.0f);
          return true;
        }
        if (arrow_right_rect().contains(event.position)) {
          set_scroll_offset(scroll_offset_ + k_arrow_zone * 2.0f);
          return true;
        }
      }
      // × 命中优先于标签切换（只在 Click 触发一次：MouseDown/Up 只吞不派，
      // 否则一次点击 MouseUp+Click 各进一次分支，回调翻倍）。
      for (std::size_t index = 0; index < labels_.size(); ++index) {
        const math::Rect zone = close_rect(index);
        if (!zone.is_empty() && zone.contains(event.position)) {
          if (event.kind == EventKind::Click && on_close) on_close(index);
          return true;  // 按下/悬停都吞掉，不触发切换
        }
      }
      const auto hit = tab_index_at(event.position);
      if (!hit.has_value()) return true;  // 落在标签条空白处：吞掉，不冒泡
      set_active(*hit, true);
      return true;
    }
    case EventKind::KeyDown: {
      if (!enabled_ || labels_.empty()) return false;
      const std::string& key = event.key;
      if (key == "ArrowRight" || key == "ArrowDown") {
        set_active((active_ + 1) % labels_.size(), true);
        return true;
      }
      if (key == "ArrowLeft" || key == "ArrowUp") {
        set_active((active_ + labels_.size() - 1) % labels_.size(), true);
        return true;
      }
      if (key == "Home") {
        set_active(0, true);
        return true;
      }
      if (key == "End") {
        set_active(labels_.size() - 1, true);
        return true;
      }
      if (key == "Enter" || key == " " || key == "Space") {
        activate();
        return true;
      }
      return false;
    }
    default: return false;
  }
}

void Tabs::activate() {
  if (!enabled_ || labels_.empty()) return;
  if (on_change) on_change(active_);
}

auto Tabs::semantics_text() const -> std::string { return std::string(active_label()); }

auto Tabs::semantics_value() const -> std::string { return std::format("{}", active_); }

auto Tabs::semantics_flags() const -> SemanticsFlags {
  SemanticsFlags flags = Element::semantics_flags();
  flags.selected = active_ < labels_.size();
  return flags;
}

auto Tabs::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "active") return std::format("{}", active_);
  if (name == "label" || name == "text") return std::string(active_label());
  if (name == "scroll") return std::format("{}", scroll_offset_);
  if (name == "show_add") return show_add_ ? std::string("true") : std::string("false");
  if (name == "max_tab_width") return std::format("{:.0f}", max_tab_width_);
  if (name == "tab_padding") return std::format("{:.0f}", tab_padding_);
  if (name == "tab_gap") return std::format("{:.0f}", gap_);
  if (name == "tab_radius") return std::format("{:.0f}", tab_radius_);
  // 尾部钮的**可观测面**：`图标:激活:可用`，逗号分隔。
  //
  // 为何要暴露：“预览钮在激活时高亮”是**像素级**产物（高亮色截图上不好断言），
  // 而开关状态本身是数据——把它读出来，e2e 就能断言“点了预览之后这个槽真的 active 了”，
  // 剩下“active 就画成 primary_soft”由组件单测阀住。
  if (name == "trailing") {
    std::string joined;
    for (const auto& button : trailing_) {
      if (!joined.empty()) joined.push_back(',');
      joined += button.icon;
      joined += button.active ? ":1:" : ":0:";
      joined += button.enabled ? "1" : "0";
    }
    return joined;
  }
  if (name == "options") {
    std::string joined;
    for (const auto& label : labels_) {
      if (!joined.empty()) joined.push_back('|');
      joined.append(label);
    }
    return joined;
  }
  return Element::get_property(name);
}

auto Tabs::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "show_add") {
    set_show_add_button(value == "true" || value == "1");
    mark_dirty();
    return true;
  }
  if (name == "max_tab_width") {
    if (const auto parsed = parse_f64(value); parsed.has_value()) {
      set_max_tab_width(static_cast<float>(*parsed));
      return true;
    }
    return false;
  }
  if (name == "tab_padding" || name == "tab_gap" || name == "tab_radius") {
    const auto parsed = parse_f64(value);
    if (!parsed.has_value()) return false;
    if (name == "tab_padding") {
      set_tab_padding(static_cast<float>(*parsed));
    } else if (name == "tab_gap") {
      set_tab_gap(static_cast<float>(*parsed));
    } else {
      set_tab_radius(static_cast<float>(*parsed));
    }
    return true;
  }
  if (name == "active") {
    if (const auto index = parse_u64(value); index.has_value()) {
      // **通知**（不是静默改）：属性面写入多来自控制通道/自动化，宿主的
      // `on_change` 是它感知切换的唯一钩子——静默改会出现"active 读回来变了、
      // 宿主驱动的视图却不动"（实测：gbcode 的底部「终端|Git」标签 `set` 成功、
      // git-view 就是不出现，因为页面重组由 on_change 驱动）。
      set_active(static_cast<std::size_t>(*index), true);
      return true;
    }
    if (const auto index = index_of_label(value); index.has_value()) {
      set_active(*index, true);
      return true;
    }
    return false;
  }
  if (name == "label" || name == "text") {
    const auto index = index_of_label(value);
    if (!index.has_value()) return false;
    set_active(*index, false);
    return true;
  }
  if (name == "scroll") {
    if (const auto offset = parse_f64(value); offset.has_value()) {
      set_scroll_offset(static_cast<float>(*offset));
      return true;
    }
    return false;
  }
  if (name == "options") {
    std::vector<std::string> labels;
    for (const auto part : split(value, '|')) {
      labels.emplace_back(part);
    }
    set_tabs(std::move(labels));
    return true;
  }
  return Element::set_property(name, value);
}

auto Tabs::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"active", "label", "options", "scroll", "show_add",
                                  "max_tab_width", "tab_padding", "tab_gap", "tab_radius",
                                  "trailing"});
}

auto Tabs::property_schema() const -> std::span<const PropertyDesc> {
  static constexpr PropertyDesc kDescs[] = {
      {.name = "active",
       .type = PropertyType::Integer,
       .min_value = -1.0f,
       .max_value = 256.0f,
       .step = 1.0f,
       .summary = "活动页签下标（-1 = 无；写入会触发 on_change）"},
      {.name = "show_add", .type = PropertyType::Boolean, .summary = "是否显示“+”按钮"},
      {.name = "max_tab_width",
       .type = PropertyType::Number,
       .min_value = 40.0f,
       .max_value = 600.0f,
       .step = 4.0f,
       .summary = "单个页签的最大宽度（超出则省略）"},
      {.name = "tab_padding",
       .type = PropertyType::Number,
       .min_value = 0.0f,
       .max_value = 32.0f,
       .step = 1.0f,
       .summary = "页签文字左右内边距（缺省 12，跟主题 space_md）"},
      {.name = "tab_gap",
       .type = PropertyType::Number,
       .min_value = 0.0f,
       .max_value = 24.0f,
       .step = 1.0f,
       .summary = "页签之间的间距（缺省 4，跟主题 space_xs）"},
      {.name = "tab_radius",
       .type = PropertyType::Number,
       .min_value = 0.0f,
       .max_value = 20.0f,
       .step = 1.0f,
       .summary = "活动页签胶囊底的圆角（缺省 6，跟主题 radius_sm）"},
  };
  return kDescs;
}


auto Tabs::invoke_action(std::string_view action, std::string_view argument) -> bool {
  if (action == "add") {
    // 「+」的键盘/自动化入口（不新造标签——只把意图交回调用方）。
    // 与命中区同规则：按钮隐藏/未装回调时不受理（动作面与可见性一致）。
    if (show_add_ && on_add) {
      on_add();
      return true;
    }
    return false;
  }
  if (action == "close") {
    // 点 × 的自动化入口（参数 = 序号，缺省活动项；与 `on_close` 同一条链）。
    std::size_t index = active_;
    if (const auto parsed = parse_u64(argument); parsed.has_value()) {
      index = static_cast<std::size_t>(*parsed);
    }
    if (!tab_closable(index)) return false;
    if (on_close) {
      on_close(index);
      return true;
    }
    return false;
  }
  if (labels_.empty()) return false;
  if (action == "next") {
    set_active((active_ + 1) % labels_.size(), true);
    return true;
  }
  if (action == "previous" || action == "prev") {
    set_active((active_ + labels_.size() - 1) % labels_.size(), true);
    return true;
  }
  if (action == "first") {
    set_active(0, true);
    return true;
  }
  if (action == "last") {
    set_active(labels_.size() - 1, true);
    return true;
  }
  if (action == "select") {
    if (const auto index = parse_u64(argument); index.has_value()) {
      set_active(static_cast<std::size_t>(*index), true);
      return true;
    }
    if (const auto index = index_of_label(argument); index.has_value()) {
      set_active(*index, true);
      return true;
    }
    return false;
  }
  return Element::invoke_action(action, argument);
}

}  // namespace st::ui

// ── 组件登记（`st/ui/component_registry.hpp`）────────────────────────
//
// 一行一个组件，展开后包含**静态登记**（本 .o 进产物即在 main 前完成注册）
// 与**导入锚点**（`import_components<T>()` 取它的地址，把本 .o 拉进产物）。
// 所以：真的用到组件 → 自动注册；要按名字建 → 另调 import。
ST_UI_COMPONENT_IMPL(::st::ui::Tabs);

