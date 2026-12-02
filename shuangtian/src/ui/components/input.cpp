#include "st/ui/components/input.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <utility>
#include <optional>

#include "st/core/log.hpp"
#include "st/core/string.hpp"
#include "st/math/color.hpp"
#include "st/raster/canvas.hpp"
#include "st/raster/paint.hpp"
#include "st/math/path.hpp"
#include "st/ui/icon.hpp"
#include "st/ui/wheel.hpp"

#include "components_internal.hpp"

namespace st::ui {

using components_internal::paint_focus_ring;
using components_internal::text_port_of;

namespace {

// —— 尺度常量（颜色一律取自主题 token，此处只有几何与动效常量）——
constexpr float k_cursor_width = 2.0f;
constexpr float k_cursor_radius = 1.0f;
constexpr float k_icon_slot_width = 18.0f;
/// 前置图标绘制尺寸（比槽位小一点，四周留白；与 `IconView` 的 18 保持同一光学尺度）
constexpr float k_icon_size = 16.0f;
constexpr float k_input_min_width = 160.0f;
/// 输入框内嵌下拉按钮的槽宽（逻辑 px）：桂格图标 + 两侧留白。
/// 未启用下拉时这个宽度**不占**（`inner_box` 不扣它）。
constexpr float k_dropdown_slot_width = 26.0f;
/// 下拉按钮里的桂格图标边长（比 `k_icon_size` 小一点：它在本就窄的槽里）
constexpr float k_dropdown_icon_size = 14.0f;
/// 密码态「显示/隐藏」按钮的槽宽（逻辑 px）。与下拉槽同一尺度：
/// 两者都是“输入框内右侧的小按钮”，槽宽不一致会让它们看着像两套体系。
constexpr float k_reveal_slot_width = 26.0f;
/// 切换按钮的图标边长（与 `k_dropdown_icon_size` 同级：同排的两个小图标）
constexpr float k_reveal_icon_size = 15.0f;
constexpr float k_textarea_default_lines = 4.0f;

[[nodiscard]] constexpr auto is_continuation(char value) noexcept -> bool {
  return (static_cast<std::uint8_t>(value) & 0xC0) == 0x80;
}

// `utf8_prev` / `utf8_next` 现由骨架层提供（`st/core/string.hpp`）：单一真相源，
// 并修掉旧副本在**文末光标**下的缺陷（旧版 `utf8_prev(text, size) == size`，
// 导致打字后（光标=文末）退格什么都不删）。见
// `tests/ui_input_test.cpp: ui_text_area_backspace_at_end_deletes_last_codepoint`。

/// 夹取到合法码点边界。
[[nodiscard]] auto snap_index(std::string_view utf8, std::size_t index) noexcept -> std::size_t {
  if (index >= utf8.size()) return utf8.size();
  std::size_t cursor = index;
  while (cursor > 0 && is_continuation(utf8[cursor])) --cursor;
  return cursor;
}

/// 把主题 token 同步到 `style_`（仅填充未显式设置的项），供 `paint_box` 与 `visual` 树使用。
///
/// ⚠ 判据是 `a == 0`（“未显式设过”）：所以它**只能承担首次填充**，不能当主题刷新用——
/// 一旦填过，`a != 0` 就永远是旧值（那是 2026-10-18 修的第二个缺陷，
/// 见 `Input::apply_theme` 的注释）。
void sync_control_style(Element& element, const RenderContext& context) {
  const Palette& colors = context.theme.colors();
  const Metrics& metrics = context.theme.metrics();
  Style& style = element.style();
  if (style.radius <= 0.0f) style.radius = metrics.radius_sm;
  // 底色用**凹槽**（`surface_sunken`）而不是面板色（`surface`）。
  //
  // 设计文档里写得很直白（`BACKLOG` 表面阶梯表）：
  //   「凹槽（输入框/代码块）→ 暗色再深一档、亮色再沉一档」。
  // 而旧实现取的是 `surface`，与**卡片底完全同色**——实测（暗色）两者都是
  // `(30,30,36)`，对比 1.000:1。后果：输入框只能靠 1px 描边“看得出是个控件”，
  // 而描边本身又极淡（`border` 23% 白），于是整个表单在视觉上“塌”进卡片里，
  // 没有可点击物的体积感。
  //
  // 用 `Sunken` 而不是 `Content`：`Content` 是给**阅读面**（编辑器/终端/预览）的，
  // 两个模式解析到不同 token；输入框是**控件**不是阅读面，语义上就是“凹进去的一块”。
  if (style.background.a == 0U) style.background = colors.surface_sunken;
  if (style.border_width <= 0.0f) style.border_width = metrics.border_width;
  if (style.border_color.a == 0U) style.border_color = colors.border;
}

void paint_border(raster::Surface& canvas, math::Rect rect, float radius, math::Color color,
                  float width) {
  if (width <= 0.0f || color.a == 0U) return;
  // 走「环形填充」而不是描边：描边把每一段扩展成独立四边形，几何量是环形的两倍
  // （见 `make_rounded_border_ring` 的注释与实测）。
  canvas.fill_path(math::make_rounded_border_ring(rect, radius, width),
                   raster::Paint::solid(color));
}

/// 光标闪烁相位（1s 周期，亮 55% / 灭 45%）。
/// 一行文本内按水平偏移定位字节列（`offset_x` 相对行首）。
[[nodiscard]] auto column_at_offset(const TextPort& port, std::string_view line_text, float size,
                                    float offset_x) -> std::size_t {
  float accumulated = 0.0f;
  std::size_t index = 0;
  while (index < line_text.size()) {
    const std::size_t next = utf8_next(line_text, index);
    const float width = port.measure_width(line_text.substr(index, next - index), size);
    if (offset_x < accumulated + width * 0.5f) return index;
    accumulated += width;
    index = next;
  }
  return line_text.size();
}

}  // namespace

// ————————————————— Input —————————————————

Input::Input() {
  set_focusable(true);
  // 输入框 = 可编辑文字 → I-beam 指针（原生应用的通用约定：
  // 看到插入点光标就知道“这里能打字/能选字”）。
  // 下拉箭头那块的例外见 `cursor_at`。
  set_cursor(MouseCursor::Text);
}

auto Input::cursor_at(math::Point point) const noexcept -> MouseCursor {
  if (!visible() || !enabled_) return MouseCursor::Arrow;
  if (!bounds_.contains(point)) return MouseCursor::Arrow;
  // 箭头区/眼睛区 = 按钮（“可点”），其余 = 文本（“可选/可输入”）。
  if (dropdown_enabled_ && !dropdown_rect_.is_empty() && dropdown_rect_.contains(point)) {
    return MouseCursor::Hand;
  }
  if (reveal_active() && !reveal_rect_.is_empty() && reveal_rect_.contains(point)) {
    return MouseCursor::Hand;
  }
  return MouseCursor::Text;
}

void Input::set_text(std::string text) {
  text_ = std::move(text);
  cursor_ = text_.size();
  mark_dirty();
}

void Input::update_text(std::string text) {
  if (text == text_) return;  // 内容没变：不标脏（否则每帧回写会持续重绘）
  const std::size_t keep = std::min(cursor_, text.size());
  text_ = std::move(text);
  // 偏移夹到新长度（超出则到末尾），**不重置到 0/末尾**——这是与 `set_text` 的差别。
  set_cursor_index(keep);
  mark_dirty();
}

void Input::set_placeholder(std::string text) {
  placeholder_ = std::move(text);
  mark_dirty();
}

void Input::set_password(bool value) noexcept {
  if (password_ == value) return;
  password_ = value;
  // **进入/离开密码态都把“明文显示”复位**：
  // 否则“刚才瞥过一眼密码框”这个动作会把状态带到下一个密码框上
  //（同一个 Input 复用时最为明显：新密码直接以明文出现）。
  password_visible_ = false;
  // 切换按钮的槽位有无会影响文字可用宽 → 必须重排，不只是重绘。
  mark_layout_dirty();
}

void Input::set_password_reveal(bool enabled) {
  if (password_reveal_ == enabled) return;
  password_reveal_ = enabled;
  if (!enabled) password_visible_ = false;   // 按钮没了就不该停在明文态
  // 槽位变化会改变可用文字宽（与 `set_dropdown` 同一理由）。
  mark_layout_dirty();
}

void Input::set_password_visible(bool visible) {
  // **不限于密码态**：状态本身总是成立（写什么读回就是什么），只是非密码态下
  // 它没有任何可见效果（本来就不遮）。这样属性面才守“声明即可写”的契约——
  // 否则通用护栏（`property_names` 里每个名字都能 `set` 成功）会当场亮红。
  if (password_visible_ == visible) return;
  password_visible_ = visible;
  // 明文与掩码的**字形宽度不同**（`•` vs 原文），自动宽度下会改变控件尺寸
  // → 重排而不只是重绘。
  mark_layout_dirty();
}

auto Input::reveal_slot_width(const RenderContext& context) const -> float {
  (void)context;
  return reveal_active() ? k_reveal_slot_width : 0.0f;
}

void Input::set_icon_prefix(std::string_view icon_name) {
  icon_prefix_ = std::string(icon_name);
  mark_dirty();
}

// ————————————————— 内嵌下拉 —————————————————

void Input::set_dropdown(bool enabled) {
  if (dropdown_enabled_ == enabled) return;
  dropdown_enabled_ = enabled;
  if (!enabled) close_dropdown_panel();
  // 槽位变化会改变可用文字宽 → 必须重排，不只是重绘。
  mark_layout_dirty();
}

void Input::set_dropdown_options(std::vector<SelectOption> options) {
  dropdown_options_ = std::move(options);
  // 已展开时选项变了：收起（旧面板里的下标会与新的对不上）。
  if (dropdown_open_) close_dropdown_panel();
  // **用户刚点过箭头、但当时选项还没到位** ⇒ 选项到了就自动展开。
  // 否则他会看到一个“点了没反应”的箭头（拉取是异步的，耗时几百 ms）。
  if (dropdown_pending_open_ && !dropdown_options_.empty()) {
    dropdown_pending_open_ = false;
    open_dropdown_panel();
  }
  mark_dirty();
}

void Input::set_dropdown_open(bool value) {
  if (value == dropdown_open_) return;
  if (value) {
    open_dropdown_panel();
  } else {
    close_dropdown_panel();
  }
  mark_dirty();
}

auto Input::dropdown_slot_width(const RenderContext& context) const -> float {
  (void)context;
  if (!dropdown_enabled_) return 0.0f;
  return k_dropdown_slot_width;
}

void Input::open_dropdown_panel() {
  if (dropdown_dismiss_pending_) flush_dropdown_dismiss();
  if (dropdown_panel_ != nullptr) return;
  if (dropdown_options_.empty() || !overlay_host) {
    // **选项还没准备好：先告诉调用方“用户想展开”**。
    //
    // 没这个回调时的症状（实测）：首次填配置时列表还没拉过，
    // 用户点箭头——`open_dropdown_panel` 因选项为空直接 return，
    // 于是“点了没反应”，看起来就是“没有下拉”。
    // 回调让调用方能在这个时机启动拉取，拉到后 `set_dropdown_options`
    // 看到 `dropdown_pending_open_` 就自动展开。
    if (on_dropdown_need_options) {
      dropdown_pending_open_ = true;   // 记下“用户想展开”，选项到位后自动开
      on_dropdown_need_options();
    }
    return;
  }
  dropdown_pending_open_ = false;
  auto panel = std::make_unique<SelectPanel>(dropdown_options_, std::nullopt);
  panel->set_panel_width(bounds_.width);
  panel->set_anchor(math::Point{bounds_.x, bounds_.bottom() + 4.0f});
  panel->on_pick = [this](std::size_t index) { pick_dropdown_item(index); };
  panel->on_dismiss = [this]() {
    dropdown_open_ = false;
    dropdown_dismiss_pending_ = true;
    // 面板自己要求收起（点外部/Esc）：同样走延后摘除，
    // 因为这里也在它的派发栈里。
    dropdown_pending_remove_ = dropdown_panel_;
    mark_dirty();
  };
  dropdown_panel_ = panel.get();
  dropdown_open_ = true;
  overlay_host(std::move(panel));
}

void Input::close_dropdown_panel() {
  dropdown_open_ = false;
  if (dropdown_panel_ == nullptr) return;
  // **不在事件回调里直接拆树**：面板可能正在派发自己的点击（`on_pick` 就是从
  // 它的派发栈里回来的），当场 `remove_overlay` 会让栈上还持着裸引用——
  // 与声明式重组里“派发期间移除子树”同一类悬垂。改为**延后到下一帧**
  // （`flush_dropdown_dismiss` 在 `arrange` 里调），那时派发已结束。
  dropdown_dismiss_pending_ = true;
  dropdown_pending_remove_ = dropdown_panel_;
  mark_dirty();
}

void Input::flush_dropdown_dismiss() const {
  if (!dropdown_dismiss_pending_) return;
  dropdown_dismiss_pending_ = false;
  SelectPanel* panel = dropdown_pending_remove_;
  dropdown_pending_remove_ = nullptr;
  if (panel == nullptr) return;
  // 这两个成员在 const 方法里要改：`dropdown_panel_` 声明成 mutable 不划算
  // （它本是普通状态），所以用 `const_cast` 改自己的可变成员。
  auto* self = const_cast<Input*>(this);
  if (self->dropdown_panel_ == panel) self->dropdown_panel_ = nullptr;
  panel->set_visible(false);
  if (overlay_remove) overlay_remove(panel);
}

void Input::pick_dropdown_item(std::size_t index) {
  if (index >= dropdown_options_.size()) return;
  const std::string value = dropdown_options_[index].value;
  // 选中即回填：这是本控件存在的意义（手填与选择共用一个字段）。
  set_text(value);
  close_dropdown_panel();
  if (on_change) on_change(text_);
  if (on_dropdown_pick) on_dropdown_pick(text_);
  mark_dirty();
}

void Input::set_seamless_background(bool seamless) {
  if (seamless_bg_ == seamless) return;
  seamless_bg_ = seamless;
  // 无缝模式立即把主题落的底色/描边清成透明（不等下一帧 `apply_theme`）：
  // `paint_box` 读的是 `style_`，留给它一份不透明底就等于“还画了一块底色”。
  // 同时复位 `theme_style_owned_`，让切回普通模式时主题能重新接管。
  theme_style_owned_ = false;
  if (seamless_bg_) {
    // 只清底色；描边留给 `apply_theme`/`sync_control_style` 按主题落。
    style_.background = math::Color{0, 0, 0, 0};
  }
  mark_dirty();
}

void Input::set_cursor_index(std::size_t index) {
  cursor_ = snap_index(text_, index);
  mark_dirty();
}

// —— 属性面：协议 `set` / 脚本 `$('#x').set()` 的唯一入口 ——
// 不实现它，`{"value": "x"}` 会被静默忽略（实测踩过：对输入框 set value 一直无效且不报错）。
auto Input::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "value" || name == "text") return text_;
  if (name == "placeholder") return placeholder_;
  if (name == "password") return password_ ? "true" : "false";
  if (name == "password_reveal") return password_reveal_ ? "true" : "false";
  if (name == "password_visible") return password_visible_ ? "true" : "false";
  if (name == "enabled") return enabled() ? "true" : "false";
  if (name == "visible") return visible() ? "true" : "false";
  if (name == "selection") {
    // 选中文本（只读快照）；无选区/密码框 → 空串。
    return selected_text();
  }
  if (name == "dropdown") return dropdown_enabled_ ? "true" : "false";
  if (name == "dropdown_open") return dropdown_open_ ? "true" : "false";
  if (name == "dropdown_options") {
    // `a|b|c`：与 `Select` 的 `options` 属性同一格式，自动化一视同仁。
    std::string joined;
    for (const auto& option : dropdown_options_) {
      if (!joined.empty()) joined.push_back('|');
      joined.append(option.value);
    }
    return joined;
  }
  return Element::get_property(name);
}

auto Input::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "value" || name == "text") {
    // 属性面写入（多来自控制通道/自动化）**通知** `on_change`：宿主把它当
    // "文本变了"的唯一钩子——静默改会出现"get 读回来是新文本、宿主状态里还是
    // 旧的"（实测：gbcode 提交框 `set text` 成功、提交时报"提交信息为空"）。
    // C++ API `set_text`（应用内部逻辑，如 clear 动作）仍不通知——
    // "程序化写入不冒充用户编辑"的旧语义保留（见 ui_input_invoke_clear 测试）。
    const std::string before = text_;
    set_text(std::string(value));
    if (text_ != before && on_change) on_change(text_);
    return true;
  }
  if (name == "placeholder") {
    set_placeholder(std::string(value));
    return true;
  }
  if (name == "password") {
    set_password(value == "true" || value == "1");
    return true;
  }
  if (name == "password_reveal") {
    set_password_reveal(value == "true" || value == "1");
    return true;
  }
  if (name == "password_visible") {
    set_password_visible(value == "true" || value == "1");
    return true;
  }
  if (name == "dropdown") {
    set_dropdown(value == "true" || value == "1");
    return true;
  }
  if (name == "dropdown_open") {
    set_dropdown_open(value == "true" || value == "1");
    return true;
  }
  if (name == "dropdown_options") {
    std::vector<SelectOption> options;
    std::size_t at = 0;
    while (at <= value.size()) {
      const std::size_t bar = value.find('|', at);
      const std::string_view part =
          bar == std::string_view::npos ? value.substr(at) : value.substr(at, bar - at);
      if (!part.empty()) {
        SelectOption option;
        option.value = std::string(part);
        option.label = std::string(part);
        options.push_back(std::move(option));
      }
      if (bar == std::string_view::npos) break;
      at = bar + 1;
    }
    set_dropdown_options(std::move(options));
    return true;
  }
  if (name == "enabled") {
    set_enabled(value == "true" || value == "1");
    return true;
  }
  if (name == "visible") {
    set_visible(value == "true" || value == "1");
    return true;
  }
  return Element::set_property(name, value);
}

auto Input::property_names() const -> std::vector<std::string_view> {
  // 只列**可读写**属性（契约见 `Element::property_names`）。
  return Element::with_universal(
      {"value", "placeholder", "password", "password_reveal", "password_visible", "enabled",
       "visible", "dropdown", "dropdown_open", "dropdown_options"});
}

auto Input::property_schema() const -> std::span<const PropertyDesc> {
  static constexpr PropertyDesc kDescs[] = {
      {.name = "value", .type = PropertyType::Text, .summary = "当前文本"},
      {.name = "placeholder", .type = PropertyType::Text, .summary = "空值时显示的占位提示"},
      {.name = "password", .type = PropertyType::Boolean, .summary = "是否按密码遮蔽"},
      {.name = "enabled", .type = PropertyType::Boolean, .summary = "是否接受输入"},
  };
  return kDescs;
}


auto Input::readonly_property_names() const -> std::vector<std::string_view> {
  // `selection` 只读（`get` 能读、`set` 不应生效）——与 TextArea / Terminal /
  // CodeEditor 同一组名字，自动化可用同一个判据。
  return Element::with_universal_readonly({"selection"});
}

// —— 动作面（与 `TextArea` 对齐）——
//
// 此前只存在于键盘路径（`Enter` → `on_submit`）与 `activate()`：自动化只能造一次真实
// 回车事件才能提交，`invoke submit` 返回 `unsupported`（DESIGN §8.1.1「API 存在但
// 动作面未实现」——`TextArea` 支持而单行 `Input` 没有，同族不对称）。
// 语义与 `Click` 路径的 `activate()`（Enter 同源）一致：提交是 **Input 自己的动作**，
// 不经由外部模拟键盘。
auto Input::invoke_action(std::string_view action, std::string_view argument) -> bool {
  if (action == "clear") {
    set_text({});
    return true;
  }
  if (action == "submit" || action == "activate") {
    activate();
    return true;
  }
  if (action == "select_all") {
    select_anchor_ = 0U;
    cursor_ = text_.size();
    mark_dirty();
    return true;
  }
  if (action == "clear_selection") {
    clear_selection();
    mark_dirty();
    return true;
  }
  if (action == "paste") {
    // 控制通道/脚本驱动的粘贴：与 `Ctrl+V` 走**同一条**路
    //（单行框降换行为空格）。无宿主/无内容时如实返回 false。
    if (host() == nullptr) return false;
    std::string pasted = host()->host_clipboard_text();
    if (pasted.empty()) return false;
    for (char& ch : pasted) {
      if (ch == '\n' || ch == '\r') ch = ' ';
    }
    insert_text(pasted);
    return true;
  }
  if (action == "copy") {
    // 有选区 → 拷选区；无选区 → 保持旧语义（拷全文，兼容既有调用方）。
    // 密码框与其他文本框同口径：掩码是**显示层**，剪贴板拿到的永远是明文
    //（与浏览器 `<input type=password>` 一致）。
    // 空文本/无宿主 → false（如实上报，不假装成功）。
    if (host() == nullptr) return false;
    const std::string text = has_selection() ? selected_text() : text_;
    if (text.empty()) return false;
    return host()->host_set_clipboard_text(text);
  }
  return Element::invoke_action(action, argument);
}

auto Input::inner_box(const RenderContext& context) const -> math::Rect {
  const Metrics& metrics = context.theme.metrics();
  const float leading =
      metrics.space_md + (icon_prefix_.empty() ? 0.0f : k_icon_slot_width + metrics.space_sm);
  // 右侧槽：下拉箭头与密码眼睛各占一格（两个都开时**并排**，各拿自己那格），
  // 扣在**文字可用宽**里（否则文字会盖到按钮上）。
  const float trailing = metrics.space_md + dropdown_slot_width(context) +
                         reveal_slot_width(context);
  const math::Insets insets{leading, metrics.space_xs, trailing, metrics.space_xs};
  return bounds_.inset(style_.padding).inset(insets);
}

auto Input::display_text() const -> std::string {
  // 掩码只在“密码态 + 未选择明文”时生效。
  if (!password_ || password_visible_) return text_;
  std::string masked;
  masked.reserve(text_.size());
  for (std::size_t index = 0; index < text_.size();) {
    const std::size_t next = utf8_next(text_, index);
    masked.append("•");
    index = next;
  }
  return masked;
}

auto Input::cursor_x(const RenderContext& context) const -> float {
  return index_to_x(context, cursor_);
}

auto Input::index_to_x(const RenderContext& context, std::size_t text_index) const -> float {
  const TextPort& port = text_port_of(context);
  const std::string shown = display_text();
  // 掩码串与原文码点数一致，按码点推进即可定位显示位置。
  std::size_t shown_index = 0;
  std::size_t walk = 0;
  while (walk < text_index && shown_index < shown.size() && walk < text_.size()) {
    shown_index = utf8_next(shown, shown_index);
    walk = utf8_next(text_, walk);
  }
  const float advance = port.measure_width(std::string_view(shown).substr(0, shown_index),
                                          style_.font_size);
  return inner_box(context).x + advance;
}

auto Input::index_at_x(const RenderContext& context, float x) const -> std::size_t {
  const TextPort& port = text_port_of(context);
  const std::string shown = display_text();
  const std::string_view text_view{text_};
  float cursor_position = inner_box(context).x;
  std::size_t shown_index = 0;
  std::size_t text_index = 0;
  while (shown_index < shown.size() && text_index < text_view.size()) {
    const std::size_t shown_next = utf8_next(shown, shown_index);
    const std::size_t text_next = utf8_next(text_view, text_index);
    const float width = port.measure_width(shown.substr(shown_index, shown_next - shown_index),
                                           style_.font_size);
    if (x < cursor_position + width * 0.5f) return text_index;
    cursor_position += width;
    shown_index = shown_next;
    text_index = text_next;
  }
  return text_view.size();
}

void Input::apply_theme(const Theme& theme) {
  Element::apply_theme(theme);
  // **输入框的底色/描边必须随主题重落**（2026-10-18 修）。
  //
  // 缺陷形态（实测踩到）：`Input` 原本**没有** `apply_theme`，底色只在
  // `measure` 里由 `sync_control_style` 做一次“未设则填”。而那次填充之后
  // `style.background.a != 0`，后续每次 measure 都跳过——于是切主题时
  // `style().background` 永久停在首次主题上。
  //
  // 为何“画面看着对”却仍是缺陷：`paint_content` 直读 `colors.surface`，
  // 所以屏幕上的输入框会变；但 `style().background` 还供给 `visual` 树、
  // `paint_box` 与控制通道的属性快照——它停在旧主题就造成“屏幕一套、
  // 语义树另一套”。嵌在暗色命令面板里的输入框因此看着像一块没跟上的浅色区域。
  //
  // “显式设置优先”的保住方式：只在我方上一次写入的值**未被别人改过**时才覆盖。
  //
  // ⚠ 首轮特判不能省（实测踩到）：构造时 `applied_*` 是全透明，而 `style_` 可能
  // 已被 `measure` 的 “未设则填” 写成某个具体色。若只看“是否等于我方上次写的值”，
  // 首轮就会判为“被别人改过”→ 永远不更新 → 主题切换完全无效。
  // 用 `theme_style_owned_` 记“这份色是我们落的”这个事实。
  // 无缝背景**只管底色**：描边仍随主题走（它是“可输入”的视觉线索）。
  const math::Color next_bg = seamless_bg_ ? math::Color{0, 0, 0, 0} : theme.colors().surface_sunken;
  const math::Color next_border = theme.colors().border;
  const auto untouched = [](math::Color current, math::Color mine) {
    return current.r == mine.r && current.g == mine.g && current.b == mine.b &&
           current.a == mine.a;
  };
  if (!theme_style_owned_ || untouched(style_.background, applied_theme_bg_)) {
    style_.background = next_bg;
    applied_theme_bg_ = next_bg;
    theme_style_owned_ = true;
  }
  if (!theme_style_owned_ || untouched(style_.border_color, applied_theme_border_)) {
    style_.border_color = next_border;
    applied_theme_border_ = next_border;
  }
  // **凹槽内阴影已移除**（2026-11-04 修双绘）：这里曾无条件落 `shadow.inset`，
  // 而通用路径 `paint_box` 会真画它——旧 `paint_content` 再用一遍 `fill_rect`
  // 底色把内阴影盖回去（画了再盖，双倍开销）。实测每个 Input 多付
  // 4 条渐变带 + 1 次 rounded clip（两个输入框占全帧 ~0.4ms）。
  // 凹槽的“被压进去”由更深的底色（`surface_sunken`）+ 上缘 1px 边框表达，
  // 像素结果与旧观感一致（内阴影从未真正可见——一直被盖）。
  style_.shadow = Shadow{};   // 重置为无阴影（见 Style 默认值）
  // ⚠ **不要在这里 `mark_dirty()`**（实测踩到：加了它会让
  // `script_write_takes_partial_damage_path` 这类“局部重绘”用例直接变红）：
  // `apply_theme` 现在每帧都会被调（主题传播与重排解耦，见 `UiRoot::layout`），
  // 无条件标脏等于“每帧整帧重绘”，把增量重绘整体作废。
  // 真正需要重画的情况（主题真的变了）由 `UiRoot::set_theme` 的
  // `mark_dirty_all()` 负责——那才是“全局变化”的正确入口。
}

auto Input::caret_rect_now(const RenderContext& context) const -> math::Rect {
  const math::Rect box = inner_box(context);
  if (box.is_empty()) return math::Rect{};
  const TextPort& port = text_port_of(context);
  const float size = style_.font_size > 0.0f ? style_.font_size : context.theme.metrics().font_base;
  const float line = port.line_height(size);
  const float height = std::min(line, box.height);
  return math::Rect{cursor_x(context), box.y + (box.height - height) * 0.5f, k_cursor_width,
                    height};
}

void Input::arrange(const RenderContext& context, math::Rect rect) {
  Element::arrange(context, rect);
  const Metrics& metrics = context.theme.metrics();
  // **在这里就把插入点算好**（输入法候选窗要用）。
  //
  // 为何不能等 `paint_content`：`publish_ime_caret()` 在**聚焦时**与**几何变化后**
  // 都会被调，而那些时刻往往比首次绘制早——缓存为空就上报 `(0,0,0,0)`，
  // 输入法把候选窗摆到客户区左上角（实测截图：候选窗压在标题栏上）。
  // `arrange` 拿得到 `RenderContext`（能算真实文字宽）且 `bounds_` 已确定，
  // 是唯一同时具备两者的时机。
  last_caret_rect_ = caret_rect_now(context);
  // 右侧按钮命中区：贴**输入框右内边缘**，高撑满（与下拉同一算式：右侧
  // 图标的 12px 右边距与 `inner_box` 的 trailing 同源），宽 = 各自己的槽宽。
  // 两个都开时**并排**：眼睛在内、箭头更靠内（从右往左依次排）。
  const float edge = bounds_.right() - style_.padding.right - metrics.space_md;
  if (dropdown_enabled_) {
    dropdown_rect_ = math::Rect{edge - k_dropdown_slot_width - reveal_slot_width(context),
                                bounds_.y, k_dropdown_slot_width, bounds_.height};
  } else {
    dropdown_rect_ = math::Rect{};
  }
  if (reveal_active()) {
    reveal_rect_ = math::Rect{edge - k_reveal_slot_width, bounds_.y, k_reveal_slot_width,
                              bounds_.height};
  } else {
    reveal_rect_ = math::Rect{};
  }
  // 已展开的面板跟随控件移动（窗口缩放/重排后锚点不能停在旧坐标）。
  if (dropdown_panel_ != nullptr && dropdown_open_) {
    dropdown_panel_->set_anchor(
        math::Point{bounds_.x, bounds_.bottom() + context.theme.metrics().space_xs});
  }
  // 上一帧的“收起”到这里才真摘除（见 `close_dropdown_panel` 的说明）。
  flush_dropdown_dismiss();
}

void Input::measure(const RenderContext& context, const Constraints& constraints) {
  // 无缝模式下**不跑 `sync_control_style`**：它的判据是“透明 = 未设过”，
  // 于是会把无缝模式故意留空的底色重新填成凹陷色（实测：
  // `style.bg` 又变回 (233,234,240,255)，绕过一切都白设）。
  if (!seamless_bg_) sync_control_style(*this, context);
  const Metrics& metrics = context.theme.metrics();
  const TextPort& port = text_port_of(context);

  float width = style_.width;
  if (width == kAuto) {
    const std::string shown = display_text();
    const std::string_view sample = shown.empty() ? std::string_view(placeholder_)
                                                 : std::string_view(shown);
    const float leading =
        metrics.space_md + (icon_prefix_.empty() ? 0.0f : k_icon_slot_width + metrics.space_sm);
    width = port.measure_width(sample, style_.font_size) + leading + metrics.space_md +
            k_cursor_width + dropdown_slot_width(context) + reveal_slot_width(context) +
            style_.padding.horizontal();
    width = std::max(width, k_input_min_width);
  }
  float height = style_.has_explicit_height() ? style_.height : metrics.control_height;

  width = std::clamp(width, style_.min_width, style_.max_width);
  height = std::clamp(height, style_.min_height, style_.max_height);
  if (constraints.max_width < kUnbounded) width = std::min(width, constraints.max_width);
  if (constraints.max_height < kUnbounded) height = std::min(height, constraints.max_height);
  measured_ = math::Size{width, height};
}

void Input::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty()) return;
  const Palette& colors = context.theme.colors();
  const Metrics& metrics = context.theme.metrics();
  const float radius = style_.radius > 0.0f ? style_.radius : metrics.radius_sm;
  const bool usable = enabled();

  math::Color background = colors.surface_sunken;
  math::Color border = colors.border;
  if (!usable) {
    // 禁用态仍然要比正常态**浮起来一档**（不可交互 = 不是凹槽），顺便与正常态拉开。
    background = colors.surface_alt;
    border = colors.border;
  } else if (focused()) {
    border = colors.primary;
  } else if (hovered() || pressed()) {
    border = colors.border_strong;
  }
  // **底色/边框不再在这里画**（2026-11-04 修双绘）：通用路径 `Element::paint_box`
  // 已用 `style_` 画过同一块底色与同一道边框环（`apply_theme` 每帧把主题色落进
  // `style_.background/border_color`，含内阴影）。这里再画一遍是纯冗余。
  //
  // 状态色（聚焦 primary / 悬停 border_strong / 禁用 surface_alt）只在**与通用
  // 路径已画的色不同**时补画：底色不同（禁用）先铺底，再补一道边框环覆盖
  //（环是 path 填充，远轻于整块 fill_rect）。像素结果与双绘路径一致。
  //
  // 无缝背景（`set_seamless_background`）**只去掉底色**，边框照画：
  // 底色要跟父级一致（否则一行控件里就它凹下去），而边框是这个控件
  // “可输入”的唯一视觉线索——两者都没有的话，它在工具栏里与一片空白无异
  //（用户原话：“颜色相同了，边框线要留着”）。
  if (usable && focused()) {
    paint_focus_ring(context, canvas, bounds_, radius);
    if (border != style_.border_color) {
      paint_border(canvas, bounds_, radius, border, metrics.border_width);
    }
  } else if (border != style_.border_color || background != style_.background) {
    if (!seamless_bg_ && background != style_.background) {
      canvas.fill_rect(bounds_, raster::Paint::solid(background), radius);
    }
    paint_border(canvas, bounds_, radius, border, metrics.border_width);
  }

  const math::Rect box = inner_box(context);
  if (box.is_empty()) return;
  const TextPort& port = text_port_of(context);
  const float size = style_.font_size;
  const float line = port.line_height(size);
  const float text_y = box.y + (box.height - line) * 0.5f;
  const std::string shown = display_text();

  // 前置图标：`inner_box` 一直为它留了槽位，但**此前从未被绘制**——
  // 表现为“设了图标却看不见，文字还莫名右移一段”（空槽位仍然占宽）。
  if (!icon_prefix_.empty()) {
    const math::Rect slot{bounds_.x + style_.padding.left + metrics.space_md, bounds_.y,
                          k_icon_slot_width, bounds_.height};
    const math::Rect glyph{slot.x + (slot.width - k_icon_size) * 0.5f,
                           slot.y + (slot.height - k_icon_size) * 0.5f, k_icon_size, k_icon_size};
    const math::Color icon_color =
        usable ? (focused() ? colors.primary : colors.text_muted) : colors.text_faint;
    Icon::draw(canvas, icon_prefix_, glyph, icon_color, 0.0f);
  }

  // —— 内嵌下拉按钮（右侧桂格箭头）——
  //
  // 画在 clip **之前**：它在控件本体的一角，与文字区的裁剪矩形无关。
  // 展开时箭头翻转（指向上的桂格），让“点一下会打开/收起”的语义
  // 在静态截图里也能看出来。
  if (dropdown_enabled_ && !dropdown_rect_.is_empty()) {
    const math::Color arrow_color = usable ? colors.text_muted : colors.text_faint;
    const math::Rect glyph{
        dropdown_rect_.x + (dropdown_rect_.width - k_dropdown_icon_size) * 0.5f,
        dropdown_rect_.y + (dropdown_rect_.height - k_dropdown_icon_size) * 0.5f,
        k_dropdown_icon_size, k_dropdown_icon_size};
    Icon::draw(canvas, dropdown_open_ ? "chevron-up" : "chevron-down", glyph, arrow_color, 0.0f);
  }

  // —— 密码态「显示/隐藏」按钮（右侧眼睛）——
  //
  // 语义用图标表达：`eye` = “现在看不见，点我展开”，`eye-off` = “现在看得见，点我遮住”。
  // 明文态用主色：它是个**与安全相关的非默认状态**，靠颜色跟毗邻的灰图标区分，
  // 否则用户会以为“我刚才真的没点”。
  if (reveal_active() && !reveal_rect_.is_empty()) {
    const math::Color eye_color =
        !usable ? colors.text_faint
                : (password_visible_ ? colors.primary
                                     : (hovered() ? colors.text : colors.text_muted));
    const math::Rect glyph{reveal_rect_.x + (reveal_rect_.width - k_reveal_icon_size) * 0.5f,
                           reveal_rect_.y + (reveal_rect_.height - k_reveal_icon_size) * 0.5f,
                           k_reveal_icon_size, k_reveal_icon_size};
    Icon::draw(canvas, password_visible_ ? "eye-off" : "eye", glyph, eye_color, 0.0f);
  }

  canvas.push_clip_rect(box);
  // —— 选区高亮（2026-10-14）——
  // 画在文本**之下**，且用与光标同一套「字节索引 → x」映射（`index_to_x`）——
  // 两处各算一份必然错位（掩码串与原文的索引对齐已经在那边处理过了）。
  // 垂直方向与光标一致（行框内居中），保证“高亮包住字”而不是贴着行底。
  if (usable && has_selection()) {
    const auto [from, to] = ordered_selection();
    const float x0 = index_to_x(context, from);
    const float x1 = index_to_x(context, to);
    const float band_h = std::min(line, box.height);
    const math::Rect band{std::min(x0, x1), box.y + (box.height - band_h) * 0.5f, x1 - x0,
                          band_h};
    canvas.fill_rect(band, raster::Paint::solid(colors.selection), k_cursor_radius);
  }
    if (shown.empty()) {
    if (!placeholder_.empty()) {
      port.draw(canvas, port.ellipsize(placeholder_, size, box.width),
                math::Point{box.x, text_y}, size, colors.text_faint);
    }
  } else {
    // 显式文字色覆盖（DSL `BoxProps::color/hex_color`）盖过可用/禁用色
    //（Input 不覆写 apply_theme，基类已把覆盖回放进 style_；这里读回）。
    math::Color text_color = usable ? colors.text : colors.text_faint;
    if (const auto& override_color = text_color_override(); override_color.has_value()) {
      text_color = *override_color;
    }
    port.draw(canvas, port.ellipsize(shown, size, box.width), math::Point{box.x, text_y}, size,
              text_color);
  }
  if (usable && focused()) {
    // 闪烁协议见 `blink.hpp`：`tick` 内部已登记下一翻转点的唤醒（一秒只翻两次的
    // 东西若每帧续帧，静止的聚焦输入框就会把帧循环拉满）。
    const BlinkState blink = caret_blink_.tick(context.time_seconds, *this);
    // 只在相位真翻转的那帧上报损坏区（每帧报会与帧间损坏判据互相触发成续帧循环）。
    if (blink.needs_damage()) record_damage();
    if (blink.visible) {
    // 与 `arrange` 用**同一个**函数算插入点：两处各写一遍必然漂移。
    const math::Rect caret = caret_rect_now(context);
    // 缓存给 `caret_rect()`（输入法候选窗用它对齐插入点）。
    last_caret_rect_ = caret;
    // 预编辑串（输入法组合中）：画在光标处，带一条下划线标“尚未确定”。
    //
    // 不依赖闪烁相位：组合中的串必须**始终可见**（否则用户会在打字时看到
    // 自己刚敲的拼音忽隐忽现）。
    if (!preedit_.empty()) {
      port.draw(canvas, preedit_, math::Point{caret.x, box.y + (box.height - line) * 0.5f}, size,
                colors.primary);
    }
    if (blink.visible) {
      canvas.fill_rect(caret, raster::Paint::solid(colors.primary), k_cursor_radius);
    }
    }
  }
  canvas.pop_clip();
}

auto Input::handle_key(const Event& event) -> bool {
  const std::string& key = event.key;
  const bool ctrl = event.ctrl || event.meta;
  const bool shift = event.shift;
  // —— 剪贴板与全选（2026-10-14：从“整框复制”升级到**选区语义**）——
  if (ctrl && (key == "c" || key == "C")) {
    // 有选区 → 拷选区；无选区 → 保持旧语义（拷全文，兼容既有调用方）。
    return invoke_action("copy", {});
  }
  if (ctrl && (key == "x" || key == "X")) {
    // 剪切：与普通文本框完全一致（掩码只是显示层，不拦编辑）
    if (!has_selection()) return true;   // 无选区：无事发生（不删全框）
    if (host() != nullptr) {
      const std::string picked = selected_text();
      if (!picked.empty()) (void)host()->host_set_clipboard_text(picked);
    }
    (void)erase_selection();
    return true;
  }
        if (ctrl && (key == "v" || key == "V")) {
        // 粘贴：剪贴板是**平台**能力，从宿主读（无宿主/无内容 = 无事发生）。
        // 走 `replace_selection_with`：有选区就替换——那是所有文本插入的
        // 唯一入口（与 `TextInput` 同一条路）。
        if (host() != nullptr) {
          std::string pasted = host()->host_clipboard_text();
          if (!pasted.empty()) {
            // 单行框：换行符一律降为空格。直接插 `\n` 会得到一个“看不见但存在”
            // 的换行——单行框不折行、不显示它，而提交时它还在串里。
            for (char& ch : pasted) {
              if (ch == '\n' || ch == '\r') ch = ' ';
            }
            insert_text(pasted);
          }
        }
        return true;
      }
      if (ctrl && (key == "a" || key == "A")) {
    select_anchor_ = 0U;
    cursor_ = text_.size();
    mark_dirty();
    return true;
  }
  // —— 移动（Shift = 扩选）——
  // 扩选的核心：**不动锚点**，只移光标（`cursor_` 就是“焦点端”）。
  // 首次按 Shift+方向键时若还没有锚点，就把当前光标当作锚点（从当前位置开始扩）。
  const auto extend = [this, shift]() {
    if (shift && select_anchor_ == kNoSelection) select_anchor_ = cursor_;
    if (!shift) select_anchor_ = kNoSelection;   // 无 Shift 的移动 = 收起选区
  };
  if (key == "ArrowLeft") {
    if (has_selection() && !shift) {
      // 有选区且无 Shift → 光标跳到**选区左端**（浏览器行为），而不是左移一格。
      cursor_ = ordered_selection().first;
      select_anchor_ = kNoSelection;
    } else {
      extend();
      cursor_ = cursor_ > 0 ? utf8_prev(text_, cursor_) : 0;
    }
    mark_dirty();
    return true;
  }
  if (key == "ArrowRight") {
    if (has_selection() && !shift) {
      cursor_ = ordered_selection().second;
      select_anchor_ = kNoSelection;
    } else {
      extend();
      cursor_ = std::min(utf8_next(text_, cursor_), text_.size());
    }
    mark_dirty();
    return true;
  }
  if (key == "Home" || key == "End") {
    extend();
    cursor_ = key == "Home" ? 0U : text_.size();
    mark_dirty();
    return true;
  }
  // —— 删除（有选区时先删选区，这是通行行为）——
  if (key == "Backspace") {
    if (erase_selection()) return true;
    if (cursor_ > 0) {
      const std::size_t start = utf8_prev(text_, cursor_);
      text_.erase(start, cursor_ - start);
      cursor_ = start;
      notify_change();
    }
    return true;
  }
  if (key == "Delete") {
    if (erase_selection()) return true;
    if (cursor_ < text_.size()) {
      const std::size_t end = utf8_next(text_, cursor_);
      text_.erase(cursor_, end - cursor_);
      notify_change();
    }
    return true;
  }
  if (key == "Enter") {
    if (on_submit) on_submit(text_);
    return true;
  }
  return false;
}

auto Input::on_event(const RenderContext& context, Event& event) -> bool {
  if (!enabled()) return false;
  switch (event.kind) {
    case EventKind::MouseDown: {
      if (event.button != 1) return false;
      // 下拉按钮优先：命中它就不能走“定位光标”那条路
      //（否则点箭头会先把光标里斯到文末，看着像“点错了”）。
      if (dropdown_enabled_ && !dropdown_rect_.is_empty() &&
          dropdown_rect_.contains(event.position)) {
        // **不在这里判空表**：空表时要走 `open_dropdown_panel`，
        // 那里会调 `on_dropdown_need_options` 让调用方去拉选项。
        // 旧写法 `if (!options.empty())` 把空表情形整个吞掉了，
        // 于是首次填配置点箭头“完全没反应”（回调根本到不了）。
        set_dropdown_open(!dropdown_open_);
        return true;
      }
      // 密码眼睛：与下拉同一优先级（它是按钮，不能走“定位光标”那条路）。
      // 点击**不抢焦点**：切换后用户往往要接着打字，输入框不该失焦。
      if (reveal_active() && !reveal_rect_.is_empty() && reveal_rect_.contains(event.position)) {
        set_password_visible(!password_visible_);
        return true;
      }
      const std::size_t hit = index_at_x(context, event.position.x);
      // —— 连击判定（双击选词 / 三击整行）——
      // 时间取自 `RenderContext::time_seconds`（事件不带时间戳）。
      const std::int64_t now_ms = static_cast<std::int64_t>(context.time_seconds * 1000.0);
      const bool near = std::abs(event.position.x - last_click_x_) < 6.0f;
      const bool chained = last_click_ms_ >= 0 && (now_ms - last_click_ms_) < 500 && near;
      click_streak_ = chained ? std::min(click_streak_ + 1, 3) : 1;
      last_click_ms_ = now_ms;
      last_click_x_ = event.position.x;

      if (click_streak_ == 2) {
        // 双击：选中该位置的**词**（词界由公共算法给）。
        const auto [begin, end] = components_internal::word_range_at(text_, hit);
        select_anchor_ = begin;
        cursor_ = end;
        selecting_ = false;
        mark_dirty();
        return true;
      }
      if (click_streak_ == 3) {
        // 三击：整行（编辑框通行行为）。
        select_anchor_ = 0U;
        cursor_ = text_.size();
        selecting_ = false;
        mark_dirty();
        return true;
      }
      // 单击：Shift = 扩展已有选区（保留锚点），否则重新开始拖选。
      if (event.shift && select_anchor_ != kNoSelection) {
        cursor_ = hit;
        selecting_ = false;
      } else {
        cursor_ = hit;
        select_anchor_ = hit;   // 锚点 = 按下处（拖了才有非空选区）
        selecting_ = true;
      }
      mark_dirty();
      return true;
    }
    case EventKind::MouseMove: {
      if (!selecting_) return false;
      cursor_ = index_at_x(context, event.position.x);
      mark_dirty();
      return true;
    }
    case EventKind::MouseUp:
      selecting_ = false;
      // 零长度选区要清掉（与 `TextArea::on_event` 同一缺陷与修法，见那里的说明）：
      // `MouseDown` 无条件设锚点，点击不拖时 `anchor == cursor`，下一次插字就会
      // 多出一段选区（首字符被选中）。
      if (select_anchor_ == cursor_) select_anchor_ = kNoSelection;
      return true;
    case EventKind::Click: {
      // `Click` 与 `MouseDown` 可能同名事件重复送入：不重复做连击计数。
      return true;
    }
    case EventKind::KeyDown: return handle_key(event);
    case EventKind::TextInput:
      if (event.text.empty()) return false;
      preedit_.clear();   // 提交后预编辑串的使命结束
      insert_text(event.text);   // 走 `replace_selection_with`：有选区就替换
      return true;
    case EventKind::ImeComposition:
      // 预编辑串：只显示、不进 `text_`（理由见 `EventKind::ImeComposition`）。
      if (preedit_ == event.text) return true;
      preedit_ = event.text;
      mark_dirty();
      return true;
    default: return false;
  }
}

void Input::insert_text(std::string_view inserted) {
  // **所有文本插入的唯一入口**（包括输入法）：有选区时**替换**，否则插入。
  // 为什么收敛到一个函数：旧实现直接 `text_.insert(cursor_, …)`，于是“有选区时
  // 打字应该覆盖选中”这个通行行为会在好几处（`TextInput`、粘贴、补全）各写一遍，
  // 漏一处就是一个难查的行为不一致。
  replace_selection_with(inserted);
}

void Input::replace_selection_with(std::string_view inserted) {
  if (has_selection()) {
    const auto [from, to] = ordered_selection();
    text_.erase(from, to - from);
    cursor_ = from;
    clear_selection();
  }
  text_.insert(cursor_, inserted);
  cursor_ += inserted.size();
  notify_change();
}

auto Input::ordered_selection() const -> std::pair<std::size_t, std::size_t> {
  if (select_anchor_ == kNoSelection) return {cursor_, cursor_};
  const std::size_t a = std::min(select_anchor_, cursor_);
  const std::size_t b = std::max(select_anchor_, cursor_);
  return {std::min(a, text_.size()), std::min(b, text_.size())};
}

auto Input::has_selection() const -> bool {
  // 密码态与普通文本同口径（掩码只改“画成什么”，不影响可选性）。
  const auto [from, to] = ordered_selection();
  return to > from;
}

auto Input::selection() const -> std::pair<std::size_t, std::size_t> {
  if (!has_selection()) return {cursor_, cursor_};
  return ordered_selection();
}

auto Input::selected_text() const -> std::string {
  // 与普通文本框同口径：**选中什么就返回什么**，即便当前是密码态。
  // 掩码只影响“画成什么”，不影响“选的是什么”。
  if (!has_selection()) return {};
  const auto [from, to] = ordered_selection();
  return text_.substr(from, to - from);
}

void Input::set_selection(std::size_t anchor, std::size_t focus) {
  // 两端都夹到**码点边界**与文本长度内（否则会切出半个 UTF-8 序列）。
  const auto clamp_index = [this](std::size_t index) -> std::size_t {
    const std::size_t bounded = std::min(index, text_.size());
    std::size_t pos = bounded;
    // 向后退到最近的码点边界（续字节 `10xxxxxx` 就继续退）。
    while (pos > 0U && (static_cast<unsigned char>(text_[pos]) & 0xC0U) == 0x80U) --pos;
    return pos;
  };
  select_anchor_ = clamp_index(anchor);
  cursor_ = clamp_index(focus);
  mark_dirty();
}

auto Input::erase_selection() -> bool {
  if (!has_selection()) return false;
  const auto [from, to] = ordered_selection();
  text_.erase(from, to - from);
  cursor_ = from;
  clear_selection();
  notify_change();
  return true;
}

void Input::notify_change() {
  mark_dirty();
  if (on_change) on_change(text_);
}

void Input::activate() {
  if (on_submit) on_submit(text_);
}

auto Input::semantics_text() const -> std::string { return placeholder_; }

auto Input::semantics_value() const -> std::string { return display_text(); }

auto Input::semantics_flags() const -> SemanticsFlags {
  SemanticsFlags flags = Element::semantics_flags();
  flags.editable = enabled();
  return flags;
}

// ————————————————— TextArea —————————————————

TextArea::TextArea() {
  set_focusable(true);
  set_cursor(MouseCursor::Text);
}

void TextArea::set_read_only(bool value) noexcept {
  if (read_only_ == value) return;
  read_only_ = value;
  // 只读时要确保焦点不在“正在编辑”的状态里：光标保留（可看/可选中），
  // 但不该再由键盘改动。此处只标脏——真正的拦截在 `on_event` 的编辑分支。
  mark_dirty();
}

void TextArea::set_seamless_background(bool seamless) noexcept {
  if (seamless_bg_ == seamless) return;
  seamless_bg_ = seamless;
  // 与 `Input::set_seamless_background` 同一口径：**只清底色**（`paint_box` 读的是
  // `style_.background`，留一份不透明底就等于“还画了一块底色”）；描边不动。
  if (seamless_bg_) style_.background = math::Color{0, 0, 0, 0};
  mark_dirty();
}

void TextArea::set_auto_grow(bool enabled) noexcept {
  if (auto_grow_ == enabled) return;
  auto_grow_ = enabled;
  mark_dirty();
}

void TextArea::set_lines_range(std::size_t min_lines, std::size_t max_lines) noexcept {
  const std::size_t next_min = min_lines == 0 ? 1 : min_lines;
  if (min_lines_ == next_min && max_lines_ == max_lines) return;
  min_lines_ = next_min;
  max_lines_ = max_lines;
  mark_dirty();
}

void TextArea::set_show_border(bool show) noexcept {
  if (show_border_ == show) return;
  show_border_ = show;
  // 立即落 `style_`（不等下一帧）：`paint_box` 读的就是它。
  // 关掉时把宽/色都清零；重新打开时主动清回“未设”状态（宽 0 + 色全透明），
  // 让 `sync_control_style` 的主题填充在下一帧重新接管——否则它看到
  // `border_width == 0` 也会填，但这一帧的可见结果仍是“没有边框”。
  if (!show_border_) {
    style_.border_width = 0.0f;
    style_.border_color = math::Color{0, 0, 0, 0};
  } else if (style_.border_width <= 0.0f) {
    // 下一帧 measure 会按主题填回；这里只是把状态回到“未设”。
    style_.border_color = math::Color{0, 0, 0, 0};
  }
  mark_dirty();
}

void TextArea::set_text(std::string text) {
  text_ = std::move(text);
  // 光标回到文首：加载文档/程序化替换文本后应当从头展示，
  // 否则 `sync_scroll` 会把视图拉到末尾（编辑中插入文本时另有路径保持光标可见）。
  cursor_ = 0;
  scroll_ = 0.0f;
  mark_dirty();
}

void TextArea::update_text(std::string text) {
  if (text == text_) return;  // 内容没变：不标脏
  const std::size_t keep = std::min(cursor_, text.size());
  text_ = std::move(text);
  // 保住光标偏移与滚动位置（**不**重置到 0）——这是与 `set_text` 的差别。
  set_cursor_index(keep);
  mark_dirty();
}

void TextArea::set_placeholder(std::string text) {
  placeholder_ = std::move(text);
  mark_dirty();
}

void TextArea::set_cursor_index(std::size_t index) {
  cursor_ = snap_index(text_, index);
  mark_dirty();
}

void TextArea::set_scroll_offset(float offset) {
  scroll_ = offset > 0.0f ? offset : 0.0f;
  mark_dirty();
}

auto TextArea::inner_box(const RenderContext& context) const -> math::Rect {  const Metrics& metrics = context.theme.metrics();
  const math::Insets insets{metrics.space_md, metrics.space_sm, metrics.space_md, metrics.space_sm};
  return bounds_.inset(style_.padding).inset(insets);
}

auto TextArea::line_height(const RenderContext& context) const -> float {
  return style_.font_size * context.theme.metrics().line_height_body;
}

auto TextArea::layout_lines(const RenderContext& context, float width) const -> std::vector<Line> {
  std::vector<Line> lines;
  const TextPort& port = text_port_of(context);
  const float size = style_.font_size;
  const float wrap_width = std::max(width, 1.0f);
  const std::string_view whole{text_};

  std::size_t paragraph_begin = 0;
  while (true) {
    const std::size_t newline = text_.find('\n', paragraph_begin);
    const std::size_t paragraph_end = newline == std::string::npos ? text_.size() : newline;
    const std::string_view paragraph = whole.substr(paragraph_begin, paragraph_end - paragraph_begin);
    std::size_t search = paragraph_begin;

    const std::vector<std::string_view> wrapped = port.wrap(paragraph, size, wrap_width);
    if (wrapped.empty()) {
      lines.push_back(Line{paragraph_begin, paragraph_end});
    } else {
      for (const std::string_view piece : wrapped) {
        std::size_t begin = search;
        if (!piece.empty()) {
          const std::size_t found = text_.find(piece, search);
          if (found != std::string::npos && found <= paragraph_end) begin = found;
        }
        std::size_t end = begin + piece.size();
        if (end > paragraph_end) end = paragraph_end;
        lines.push_back(Line{begin, end});
        search = end;
      }
    }

    if (newline == std::string::npos) break;
    paragraph_begin = newline + 1;
    if (paragraph_begin > text_.size()) break;
  }
  return lines;
}

auto TextArea::row_of(const std::vector<Line>& lines, std::size_t index) const -> std::size_t {
  std::size_t row = 0;
  for (std::size_t position = 0; position < lines.size(); ++position) {
    if (lines[position].begin <= index) row = position;
  }
  return row;
}

auto TextArea::index_at_point(const RenderContext& context, math::Point point) const
    -> std::size_t {
  const math::Rect box = inner_box(context);
  const TextPort& port = text_port_of(context);
  const std::vector<Line> lines = layout_lines(context, box.width);
  if (lines.empty()) return 0;
  const float line = line_height(context);
  const float relative = point.y - box.y + scroll_;
  const float raw_row = std::floor(relative / line);
  const float clamped_row = math::clampf(raw_row, 0.0f, static_cast<float>(lines.size() - 1));
  const auto row = static_cast<std::size_t>(clamped_row);
  const Line& target = lines[row];
  const std::string_view content = std::string_view(text_).substr(target.begin,
                                                                 target.end - target.begin);
  const std::size_t column = column_at_offset(port, content, style_.font_size, point.x - box.x);
  return target.begin + column;
}

/// 给定**字节索引** → 屏幕坐标（选区高亮每行两端用它）。
///
/// 与 `index_at_point` **同源**（同一份 `layout_lines` + 同一行高 + 同一 `scroll_`）：
/// 两处口径不一致会出现“点得到、高亮不上”这类难查的偏差。
auto TextArea::index_to_point(const RenderContext& context, std::size_t index) const
    -> math::Point {
  const math::Rect box = inner_box(context);
  const TextPort& port = text_port_of(context);
  const std::vector<Line> lines = layout_lines(context, box.width);
  if (lines.empty()) return math::Point{box.x, box.y};
  const std::size_t row = row_of(lines, index);
  const Line& target = lines[row];
  const std::size_t offset = index <= target.begin ? 0U
                            : std::min(index, target.end) - target.begin;
  const std::string_view content =
      std::string_view(text_).substr(target.begin, target.end - target.begin);
  const float x = box.x + port.measure_width(content.substr(0, offset), style_.font_size);
  const float y = box.y + static_cast<float>(row) * line_height(context) - scroll_;
  return math::Point{x, y};
}

void TextArea::sync_scroll(const RenderContext& context) {
  const math::Rect box = inner_box(context);
  if (box.is_empty()) {
    scroll_ = 0.0f;
    return;
  }
  const float line = line_height(context);
  const std::vector<Line> lines = layout_lines(context, box.width);
  if (lines.empty()) {
    scroll_ = 0.0f;
    return;
  }
  const std::size_t row = row_of(lines, cursor_);
  const float content_height = static_cast<float>(lines.size()) * line;
  const float max_scroll = std::max(0.0f, content_height - box.height);
  const float top = static_cast<float>(row) * line;
  if (top < scroll_) scroll_ = top;
  if (top + line > scroll_ + box.height) scroll_ = top + line - box.height;
  scroll_ = math::clampf(scroll_, 0.0f, max_scroll);
}

void TextArea::move_vertical(const RenderContext& context, int direction) {
  const math::Rect box = inner_box(context);
  const TextPort& port = text_port_of(context);
  const std::vector<Line> lines = layout_lines(context, box.width);
  if (lines.empty()) return;
  const std::size_t row = row_of(lines, cursor_);
  const Line& current = lines[row];
  const std::string_view current_text = std::string_view(text_).substr(
      current.begin, current.end - current.begin);
  const float offset = port.measure_width(
      current_text.substr(0, cursor_ - current.begin), style_.font_size);

  std::size_t target = row;
  if (direction < 0 && row > 0) target = row - 1;
  if (direction > 0 && row + 1 < lines.size()) target = row + 1;
  const Line& line = lines[target];
  const std::string_view line_text = std::string_view(text_).substr(line.begin,
                                                                   line.end - line.begin);
  cursor_ = line.begin + column_at_offset(port, line_text, style_.font_size, offset);
  sync_scroll(context);
  mark_dirty();
}

void TextArea::move_to_line_edge(const RenderContext& context, bool to_end) {
  const math::Rect box = inner_box(context);
  const std::vector<Line> lines = layout_lines(context, box.width);
  if (lines.empty()) return;
  const Line& line = lines[row_of(lines, cursor_)];
  cursor_ = to_end ? line.end : line.begin;
  sync_scroll(context);
  mark_dirty();
}

void TextArea::arrange(const RenderContext& context, math::Rect rect) {
  Element::arrange(context, rect);
  sync_scroll(context);
  // **在这里就把插入点算好**（输入法候选窗要用）。
  //
  // 为何不能等 `paint_content`：`publish_ime_caret()` 在**聚焦时**与**几何变化后**
  // 都会被调，而那些时刻往往比首次绘制早——缓存为空就上报 `(0,0,0,0)`，
  // 输入法把候选窗摆到客户区左上角（实测：候选窗压在标题栏上，光标却在底部输入框）。
  const math::Rect box = inner_box(context);
  if (!box.is_empty()) {
    const TextPort& port = text_port_of(context);
    const float size =
        style_.font_size > 0.0f ? style_.font_size : context.theme.metrics().font_base;
    const float line = port.line_height(size);
    // 口径与 `paint_content` 里的插入点**逐字一致**（行内前缀宽 + 行偏移 - 滚动）。
    const std::string whole = text_;
    const std::vector<Line> lines = layout_lines(context, box.width);
    const std::size_t row = lines.empty() ? 0U : row_of(lines, cursor_);
    const Line& entry = lines[row];
    const float caret_x =
        box.x + port.measure_width(whole.substr(entry.begin, cursor_ - entry.begin), size);
    const float caret_y = box.y + static_cast<float>(row) * line - scroll_;
    last_caret_rect_ = math::Rect{caret_x, caret_y, k_cursor_width, line};
  }
}

void TextArea::apply_theme(const Theme& theme) {
  Element::apply_theme(theme);
  // **多行文本框的底色/描边必须随主题重落**（与 `Input::apply_theme` 同源，2026-12-02 补）。
  //
  // 缺陷形态（用户截图实测）：切到亮色主题后整页都亮了，**只有多行文本框仍是暗色**。
  // 根因是底色只在 `measure` 里由 `sync_control_style` 做一次“未设则填”，
  // 填完之后 `style.background.a != 0`，后续每次 measure 都跳过——
  // 而 `paint_box`（基类通用路径）正是用 `style_.background` 画整块背景的，
  // 于是它永久停在首次主题色上。
  //
  // 为何 `paint_content` 里那段“补状态色差异”盖不住它：那里只在
  // `background != style_.background` 时才自己 `fill_rect`；两个值都来自同一份旧主题，
  // 判定为“相同”于是什么都不画，直接由 `paint_box` 用旧色画完。
  //
  // “显式设置优先”的保住方式与 `Input` 一致：只在我方上次写入的值未被别人改过时才覆盖。
  const math::Color next_bg =
      seamless_bg_ ? math::Color{0, 0, 0, 0} : theme.colors().surface_sunken;
  const math::Color next_border = theme.colors().border;
  const auto untouched = [](math::Color current, math::Color mine) {
    return current.r == mine.r && current.g == mine.g && current.b == mine.b &&
           current.a == mine.a;
  };
  if (!theme_style_owned_ || untouched(style_.background, applied_theme_bg_)) {
    style_.background = next_bg;
    applied_theme_bg_ = next_bg;
    theme_style_owned_ = true;
  }
  if (!theme_style_owned_ || untouched(style_.border_color, applied_theme_border_)) {
    style_.border_color = next_border;
    applied_theme_border_ = next_border;
  }
  // 同 `Input`：**不要在这里 `mark_dirty()`**——`apply_theme` 每帧都会被调，
  // 无条件标脏等于把增量重绘整体作废；真正的全局变化由 `UiRoot::set_theme` 标脏。
}

void TextArea::measure(const RenderContext& context, const Constraints& constraints) {
  sync_control_style(*this, context);
  // `sync_control_style` 只做“未设则填”，填过就不再动它；两个开关都要**每帧**盖回去：
  // - 无缝背景：底色盖透明（否则 `paint_box` 会画一块凹槽底）；
  // - `set_show_border(false)`：描边宽度置 0（否则下一帧就被 `sync_control_style` 填回 1px，
  //   而它由基类 `paint_box` 画，光在 `paint_content` 里跳过是盖不住的）。
  if (seamless_bg_) style_.background = math::Color{0, 0, 0, 0};
  if (!show_border_) {
    style_.border_width = 0.0f;
    style_.border_color = math::Color{0, 0, 0, 0};
  }
  const Metrics& metrics = context.theme.metrics();
  const TextPort& port = text_port_of(context);

  float width = style_.width;
  if (width == kAuto) {
    const float placeholder_width = port.measure_width(placeholder_, style_.font_size);
    width = std::max(placeholder_width, k_input_min_width) + metrics.space_md * 2.0f +
            style_.padding.horizontal();
  }
  float height = style_.height;
  if (auto_grow_) {
    // 自动增高：先按可用宽度折行数出一行数，再把行数换算成高度。
    //
    // 为何必须在 measure 里做：折行结果依赖**可用宽度**（中文与英文单词的折行点都随
    // 宽度变化），而宽度只有到 measure 才能确定（上一轮 `style_.width` 也可能是 auto）。
    // 先拿一次宽度再算行数，避免用未定宽度去折行算出错的行数。
    const float lines_width = width - style_.padding.horizontal() - metrics.space_md * 2.0f;
    const std::size_t rows = layout_lines(context, std::max(lines_width, 1.0f)).size();
    line_count_ = rows;
    std::size_t used = std::max(rows, min_lines_);
    if (max_lines_ > 0) used = std::min(used, max_lines_);
    height = static_cast<float>(used) * line_height(context) + metrics.space_sm * 2.0f +
             style_.padding.vertical();
  } else if (height == kAuto) {
    height = k_textarea_default_lines * line_height(context) + metrics.space_sm * 2.0f +
             style_.padding.vertical();
  }

  width = std::clamp(width, style_.min_width, style_.max_width);
  height = std::clamp(height, style_.min_height, style_.max_height);
  if (constraints.max_width < kUnbounded) width = std::min(width, constraints.max_width);
  if (constraints.max_height < kUnbounded) height = std::min(height, constraints.max_height);
  measured_ = math::Size{width, height};
}

void TextArea::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty()) return;
  const Palette& colors = context.theme.colors();
  const Metrics& metrics = context.theme.metrics();
  const float radius = style_.radius > 0.0f ? style_.radius : metrics.radius_sm;
  const bool usable = enabled();

  // 无缝背景：**只去底色**（与 `Input::set_seamless_background` 同一语义）。
  // 描边与焦点环由独立的 `set_show_border` 控制，两个开关正交。
  if (show_border_) {
    math::Color background = colors.surface_sunken;
    math::Color border = colors.border;
    if (!usable) {
      background = colors.surface_alt;
    } else if (focused()) {
      border = colors.primary;
    } else if (hovered() || pressed()) {
      border = colors.border_strong;
    }
    // 同 Input：底色/边框由通用 `paint_box` 画，这里只补状态色差异
    //（与 Input::paint_content 的说明同一逻辑，2026-11-04 修双绘）。
    if (usable && focused()) {
      paint_focus_ring(context, canvas, bounds_, radius);
      if (border != style_.border_color) {
        paint_border(canvas, bounds_, radius, border, metrics.border_width);
      }
    } else if (border != style_.border_color || background != style_.background) {
      if (background != style_.background) {
        canvas.fill_rect(bounds_, raster::Paint::solid(background), radius);
      }
      paint_border(canvas, bounds_, radius, border, metrics.border_width);
    }
  }

  const math::Rect box = inner_box(context);
  if (box.is_empty()) return;
  const TextPort& port = text_port_of(context);
  const float size = style_.font_size;
  const float line = line_height(context);
  const std::vector<Line> lines = layout_lines(context, box.width);
  const std::string_view whole{text_};

  canvas.push_clip_rect(box);
  // —— 选区高亮（2026-10-14）——
  // **逐行分段**：每行取该行内的选中区间，换算成像素跳度（不是整行矩形——
  // 跨行选区若整行高亮，会让人以为多选了）。水平/垂直都用与光标同一套
  // `index_to_point`，避免“高亮与文字错开”。
  if (usable && has_selection()) {
    const auto [from, to] = ordered_selection();
    const float band_h = std::min(line, box.height);
    for (std::size_t row = 0; row < lines.size(); ++row) {
      const Line& entry = lines[row];
      // 该行与选区交集（行尾位置也算端点，故用 `<=` 比较左端）。
      const std::size_t seg_from = std::max(from, entry.begin);
      const std::size_t seg_to = std::min(to, entry.end);
      if (seg_to < seg_from) continue;
      if (seg_to == seg_from && from != to) {
        // 空行/行尾的零宽区段：给一个窄标记，让“选到了换行”可见。
        const math::Point at = index_to_point(context, seg_from);
        if (at.y + band_h < box.y || at.y > box.bottom()) continue;
        canvas.fill_rect(math::Rect{at.x, at.y, std::max(k_cursor_width, 2.0f), band_h},
                         raster::Paint::solid(colors.selection));
        continue;
      }
      if (seg_to == seg_from) continue;
      const math::Point head = index_to_point(context, seg_from);
      // ## 右端**必须在本行内结束**（2026-12-02 修的实测缺陷）
      //
      // 旧写法直接 `index_to_point(seg_to)`。而 `seg_to` 在“选到行尾”时等于
      // `entry.end`，而 `entry.end` 也正是**下一行的 `begin`**——
      // `row_of()` 取“最后一个 begin ≤ index 的行”，于是它把行尾判到了**下一行**，
      // 返回的 `tail` 是下一行行首的坐标：`tail.x == head.x`，宽度算出 0。
      //
      // 经 `max(..., 1.0f)` 兜底后画出来是 1px —— 肉眼看到的就是
      // **“全选了但只有最后一行有高亮”**（最后一行是最后的段落，其后没有下一行，
      // 所以只有它算出了真实宽度）。
      //
      // 修法：右端用“本行行尾”的坐标 = `head.x + 本行选中片段的像素宽`。
      // 这样跨行选区的每一行都从自己的起点量到自己终点的长度。
      const std::string_view selected_piece =
          whole.substr(seg_from, seg_to - seg_from);
      const float tail_x = head.x + port.measure_width(selected_piece, size);
      const math::Point tail{tail_x, head.y};
      if (head.y + band_h < box.y || head.y > box.bottom()) continue;
      const math::Rect band{head.x, head.y, std::max(tail.x - head.x, 1.0f), band_h};
      canvas.fill_rect(band, raster::Paint::solid(colors.selection));
    }
  }
  if (text_.empty() && !placeholder_.empty()) {
    port.draw(canvas, port.ellipsize(placeholder_, size, box.width),
              math::Point{box.x, box.y}, size, colors.text_faint);
  } else {
    const float first = std::max(0.0f, std::floor(scroll_ / line));
    const auto first_row = static_cast<std::size_t>(first);
    // 显式文字色覆盖（DSL `BoxProps::color/hex_color`）：与 Input 同口径
    //（TextArea 不覆写 apply_theme，基类已回放进 style_，这里读回）。
    math::Color text_color = usable ? colors.text : colors.text_faint;
    if (const auto& override_color = text_color_override(); override_color.has_value()) {
      text_color = *override_color;
    }
    for (std::size_t row = first_row; row < lines.size(); ++row) {
      const float y = box.y + static_cast<float>(row) * line - scroll_;
      if (y > box.bottom()) break;
      const Line& entry = lines[row];
      if (entry.end <= entry.begin) continue;
      const std::string_view content = whole.substr(entry.begin, entry.end - entry.begin);
      port.draw(canvas, content, math::Point{box.x, y}, size, text_color);
    }
  }

  if (usable && focused()) {
    // 闪烁协议见 `blink.hpp`（与 `Input` 光标同一套）。
    const BlinkState blink = caret_blink_.tick(context.time_seconds, *this);
    if (blink.needs_damage()) record_damage();
    const bool visible_now = blink.visible;
    const std::size_t row = row_of(lines, cursor_);
    const Line& entry = lines[row];
    const float caret_x = box.x + port.measure_width(
        whole.substr(entry.begin, cursor_ - entry.begin), size);
    const float caret_y = box.y + static_cast<float>(row) * line - scroll_;
    // 缓存给 `caret_rect()`（输入法候选窗）。
    last_caret_rect_ = math::Rect{caret_x, caret_y, k_cursor_width, line};
    // 预编辑串：与光标同一行（组合串不折行——它是瞬态，折行会让后续行错位）。
    if (!preedit_.empty()) {
      port.draw(canvas, preedit_, math::Point{caret_x, caret_y}, size, colors.primary);
    }
    if (visible_now) {
      canvas.fill_rect(math::Rect{caret_x, caret_y, k_cursor_width, line},
                       raster::Paint::solid(colors.primary), k_cursor_radius);
    }
  }
  canvas.pop_clip();

  // 内容超高时的滚动条提示（4px 圆角，纯视觉）。
  const float content_height = static_cast<float>(lines.size()) * line;
  if (content_height > box.height + 0.5f) {
    const float track_height = box.height;
    const float thumb_height = std::max(20.0f, track_height * (track_height / content_height));
    const float max_scroll = content_height - box.height;
    const float ratio = max_scroll > 0.0f ? math::clamp01(scroll_ / max_scroll) : 0.0f;
    const float thumb_y = box.y + ratio * (track_height - thumb_height);
    const float x = bounds_.right() - metrics.space_xs - 4.0f;
    canvas.fill_rect(math::Rect{x, thumb_y, 4.0f, thumb_height},
                     raster::Paint::solid(colors.border_strong), 2.0f);
  }
}

void TextArea::insert_text(std::string_view inserted) {
  // **所有文本插入的唯一入口**：只读模式忽略，有选区则**替换**。
  if (read_only_) return;
  replace_selection_with(inserted);
}

void TextArea::replace_selection_with(std::string_view inserted) {
  if (read_only_) return;
  if (has_selection()) {
    const auto [from, to] = ordered_selection();
    text_.erase(from, to - from);
    cursor_ = from;
    clear_selection();
  }
  text_.insert(cursor_, inserted);
  cursor_ += inserted.size();
  notify_change();
}

auto TextArea::ordered_selection() const -> std::pair<std::size_t, std::size_t> {
  if (select_anchor_ == kNoSelection) return {cursor_, cursor_};
  const std::size_t a = std::min(select_anchor_, cursor_);
  const std::size_t b = std::max(select_anchor_, cursor_);
  return {std::min(a, text_.size()), std::min(b, text_.size())};
}

auto TextArea::has_selection() const -> bool {
  const auto [from, to] = ordered_selection();
  return to > from;
}

auto TextArea::selection() const -> std::pair<std::size_t, std::size_t> {
  if (!has_selection()) return {cursor_, cursor_};
  return ordered_selection();
}

auto TextArea::selected_text() const -> std::string {
  if (!has_selection()) return {};
  const auto [from, to] = ordered_selection();
  return text_.substr(from, to - from);
}

void TextArea::set_selection(std::size_t anchor, std::size_t focus) {
  select_anchor_ = snap_index(text_, anchor);
  cursor_ = snap_index(text_, focus);
  mark_dirty();
}

auto TextArea::erase_selection() -> bool {
  if (!has_selection()) return false;
  const auto [from, to] = ordered_selection();
  text_.erase(from, to - from);
  cursor_ = from;
  clear_selection();
  notify_change();
  return true;
}

void TextArea::erase_backward() {
  // 有选区时 Backspace 删选区（通行行为），而不是再向前删一个字符。
  if (erase_selection()) return;
  if (cursor_ == 0) return;
  const std::size_t start = utf8_prev(text_, cursor_);
  text_.erase(start, cursor_ - start);
  cursor_ = start;
  notify_change();
}

void TextArea::erase_forward() {
  if (erase_selection()) return;
  if (cursor_ >= text_.size()) return;
  const std::size_t end = utf8_next(text_, cursor_);
  text_.erase(cursor_, end - cursor_);
  notify_change();
}

void TextArea::notify_change() {
  mark_dirty();
  if (on_change) on_change(text_);
}

/// `cursor_` 是字节偏移；IME 要的是**字符数**（中文一字符 3 字节）。
///
/// 为何不能直接给字节数：`dwCharPos` 的语义是“光标在第几个字符”，
/// 给字节数会算到错位的字符上（搜狗会据此判断位置不可信、
/// 从而只保留行基准 `pt.y` 而丢弃 `pt.x`）。
///
/// 边界：`cursor_` 可能落在多字节序列中间（理论上不该），此时按“落在该
/// 字符内”计入它——宁可多算一个，也不要给出越界偏移。
auto TextArea::caret_char_offset() const -> std::size_t {
  std::size_t count = 0;
  for (std::size_t index = 0; index < text_.size();) {
    const auto byte = static_cast<unsigned char>(text_[index]);
    std::size_t width = 1;
    if ((byte & 0x80U) == 0U) {
      width = 1;
    } else if ((byte & 0xE0U) == 0xC0U) {
      width = 2;
    } else if ((byte & 0xF0U) == 0xE0U) {
      width = 3;
    } else if ((byte & 0xF8U) == 0xF0U) {
      width = 4;
    }
    if (index >= cursor_) break;
    ++count;
    index += width;
  }
  return count;
}

auto TextArea::on_event(const RenderContext& context, Event& event) -> bool {
  if (!enabled()) return false;
  switch (event.kind) {
    case EventKind::MouseDown: {
      if (event.button != 1) return false;
      const std::size_t hit = index_at_point(context, event.position);
      // 连击判定（双击选词 / 三击选当前行），时间取自 `RenderContext`。
      const std::int64_t now_ms = static_cast<std::int64_t>(context.time_seconds * 1000.0);
      const bool near = std::abs(event.position.x - last_click_x_) < 6.0f;
      const bool chained = last_click_ms_ >= 0 && (now_ms - last_click_ms_) < 500 && near;
      click_streak_ = chained ? std::min(click_streak_ + 1, 3) : 1;
      last_click_ms_ = now_ms;
      last_click_x_ = event.position.x;

      if (click_streak_ == 2) {
        // 双击选词（词界由公共算法给；`\n` 不是词字符，所以不会越行）。
        const auto [begin, end] = components_internal::word_range_at(text_, hit);
        select_anchor_ = begin;
        cursor_ = end;
        selecting_ = false;
        sync_scroll(context);
        mark_dirty();
        return true;
      }
      if (click_streak_ == 3) {
        // 三击选**当前行**（多行编辑框的通行行为：选一段而不是整篇）。
        const std::vector<Line> lines = layout_lines(context, inner_box(context).width);
        const std::size_t row = row_of(lines, hit);
        if (row < lines.size()) {
          select_anchor_ = lines[row].begin;
          cursor_ = lines[row].end;
        }
        selecting_ = false;
        sync_scroll(context);
        mark_dirty();
        return true;
      }
      // Shift+点击：扩展已有选区；否则重新开始拖选。
      if (event.shift && select_anchor_ != kNoSelection) {
        cursor_ = hit;
        selecting_ = false;
      } else {
        cursor_ = hit;
        select_anchor_ = hit;
        selecting_ = true;
      }
      sync_scroll(context);
      mark_dirty();
      return true;
    }
    case EventKind::MouseMove: {
      if (!selecting_) return false;
      cursor_ = index_at_point(context, event.position);
      mark_dirty();
      return true;
    }
    case EventKind::MouseUp:
      selecting_ = false;
      // **零长度选区要清掉**（2026-11-17 修，实测缺陷）：
      // `MouseDown` 会无条件设 `select_anchor_ = hit`（为拖动选做准备），而这里原先
      // 只清 `selecting_`——于是“点一下（没拖）”会在控件里留下一个
      // `anchor == cursor` 的零长选区。它本身不被 `has_selection()` 看见，
      // 但**下一次插字就现形**：`cursor_` 前移而 anchor 停在原位，凭空多出一段选区
      //——表现正是“输入第一个字符后它被选中，再输一个就把它覆盖掉”。
      if (select_anchor_ == cursor_) select_anchor_ = kNoSelection;
      return true;
    case EventKind::Click:
      return true;   // 与 MouseDown 不重复连击计数
    case EventKind::Wheel: {
      // **自身滚不动时把滚轮让给外层容器**（`st/ui/wheel.hpp` 的约定：
      // 嵌套滚动必须如此，否则贴在大列表里的小文本框会绰住整页滚动）。
      // 旧写法无条件 `scroll_ -= wheel_delta; return true;`：
      // 内容只有几行时 `scroll_` 被夹回 0，视觉上滚不动，事件却已被吞掉——
      // 实测（dev-tools 分段粘贴页）：页面可滚 146px，滚轮落在样本框上时滚轮全无效。
      const math::Rect wheel_box = inner_box(context);
      float wheel_max = 0.0f;
      if (!wheel_box.is_empty()) {
        const float wheel_line = line_height(context);
        const float content_height =
            static_cast<float>(layout_lines(context, wheel_box.width).size()) * wheel_line;
        wheel_max = std::max(0.0f, content_height - wheel_box.height);
      }
      const float target = wheel_target(scroll_, event, wheel_max, context.theme);
      if (target < 0.0f) return false;   // 没内容可滚：冒泡给外层
      scroll_ = target;
      mark_dirty();
      return true;
    }
    case EventKind::TextInput:
      if (event.text.empty()) return false;
      // 只读：**不进字**（但落到底部的 KeyDown 导航分支仍放行——
      // 只读展示仍要能按方向键/Home/End 看内容，这正是它区别于 disabled 的地方）
      if (read_only_) return true;
      preedit_.clear();
      insert_text(event.text);
      return true;
    case EventKind::ImeComposition:
      if (read_only_) return true;
      if (preedit_ == event.text) return true;
      preedit_ = event.text;
      mark_dirty();
      return true;
    case EventKind::KeyDown: {
      const std::string& key = event.key;
      const bool ctrl = event.ctrl || event.meta;
      const bool shift = event.shift;
      // Ctrl+C：有选区 → 拷选区；无选区 → 拷全文（只读展示也能复制）。
      if (ctrl && (key == "c" || key == "C")) {
        return invoke_action("copy", {});
      }
      // Ctrl+V：粘贴（多行框**保留换行**——与单行框的降级处理相反）。
      if (ctrl && (key == "v" || key == "V")) {
        if (read_only_) return true;
        if (host() != nullptr) {
          const std::string pasted = host()->host_clipboard_text();
          if (!pasted.empty()) {
            // 统一行尾：剪贴板里 Windows 的 `\r\n` 与裸 `\r` 都归成 `\n`，
            // 否则会多出看不见的 `\r`（`layout_lines` 只认 `\n`）。
            std::string normalized;
            normalized.reserve(pasted.size());
            for (std::size_t i = 0; i < pasted.size(); ++i) {
              if (pasted[i] == '\r') {
                if (i + 1 < pasted.size() && pasted[i + 1] == '\n') continue;
                normalized.push_back('\n');
              } else {
                normalized.push_back(pasted[i]);
              }
            }
            insert_text(normalized);
          }
        }
        return true;
      }
      // Ctrl+X / Ctrl+A：与 `Input` 同一组语义（只读下不剪切）。
      if (ctrl && (key == "x" || key == "X")) {
        if (read_only_ || !has_selection()) return true;
        if (host() != nullptr) {
          const std::string picked = selected_text();
          if (!picked.empty()) (void)host()->host_set_clipboard_text(picked);
        }
        (void)erase_selection();
        return true;
      }
      if (ctrl && (key == "a" || key == "A")) {
        select_anchor_ = 0U;
        cursor_ = text_.size();
        sync_scroll(context);
        mark_dirty();
        return true;
      }
      // 编辑类按键在只读下**消费但不落字**（消费=不让它冒泡出去触发页面级快捷键；
      // 不落字=真的没改内容）。导航类按键（方向/Home/End/PageUp/PageDown）则照常。
      if (read_only_) {
        if (key == "Enter" || key == "Backspace" || key == "Delete") return true;
      }
      // Shift = 扩选（不动锚点，只移光标）；无 Shift 的移动收起选区。
      const auto extend = [this, shift]() {
        if (shift && select_anchor_ == kNoSelection) select_anchor_ = cursor_;
        if (!shift) select_anchor_ = kNoSelection;
      };
      if (key == "Enter") {
        // 装了 `on_submit` ⇒ 回车提交、`Shift+Enter` 换行（聊天/搜索框的通行约定）；
        // 没装 ⇒ 纯多行编辑器，回车就是换行。
        //
        // 为何把判断放在这里而不是交给宿主：宿主只能收到 `TextInput`，而回车
        // 在 `TextArea` 内部就被转成 `\n` 落进文本了 —— 宿主根本看不到“用户按了回车”，
        // 更无法自己把它降级成发送。
        if (on_submit) {
          if (shift) {
            insert_text("\n");
          } else {
            on_submit(text_);
          }
          return true;
        }
        insert_text("\n");
        return true;
      }
      if (key == "Backspace") {
        erase_backward();
        return true;
      }
      if (key == "Delete") {
        erase_forward();
        return true;
      }
      if (key == "ArrowLeft") {
        if (has_selection() && !shift) {
          cursor_ = ordered_selection().first;
          select_anchor_ = kNoSelection;
        } else {
          extend();
          cursor_ = cursor_ > 0 ? utf8_prev(text_, cursor_) : 0;
        }
        sync_scroll(context);
        mark_dirty();
        return true;
      }
      if (key == "ArrowRight") {
        if (has_selection() && !shift) {
          cursor_ = ordered_selection().second;
          select_anchor_ = kNoSelection;
        } else {
          extend();
          cursor_ = std::min(utf8_next(text_, cursor_), text_.size());
        }
        sync_scroll(context);
        mark_dirty();
        return true;
      }
      if (key == "ArrowUp") {
        extend();
        move_vertical(context, -1);
        return true;
      }
      if (key == "ArrowDown") {
        extend();
        move_vertical(context, 1);
        return true;
      }
      if (key == "Home") {
        extend();
        move_to_line_edge(context, false);
        return true;
      }
      if (key == "End") {
        extend();
        move_to_line_edge(context, true);
        return true;
      }
      if (key == "PageUp") {
        scroll_ -= inner_box(context).height;
        sync_scroll(context);
        mark_dirty();
        return true;
      }
      if (key == "PageDown") {
        scroll_ += inner_box(context).height;
        sync_scroll(context);
        mark_dirty();
        return true;
      }
      return false;
    }
    default: return false;
  }
}

void TextArea::activate() {
  // 与 `Input::activate` 对齐：装了 `on_submit` 就提交，否则兼容旧语义（走 `on_change`）。
  //
  // 为何保留旧分支：已有调用点（声明式重建、部分测试）把 `activate` 当作“内容已改”
  // 的通知用；突然改成什么都没做会让它们静默失效。
  if (on_submit) {
    on_submit(text_);
    return;
  }
  if (on_change) on_change(text_);
}

auto TextArea::semantics_text() const -> std::string { return placeholder_; }
auto TextArea::semantics_value() const -> std::string { return text_; }

auto TextArea::semantics_flags() const -> SemanticsFlags {
  SemanticsFlags flags = Element::semantics_flags();
  // 只读仍是“可编辑控件”（只是不接受修改），仍可聚焦/选中/滚动——
  // 这与 disabled 在无障碍语义上是两件事（屏幕阅读器据此决定“可以读”还是“不可用”）。
  flags.editable = enabled() && !read_only_;
  flags.scrollable = true;
  return flags;
}

auto TextArea::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "value" || name == "text") return text_;
  if (name == "placeholder") return placeholder_;
  if (name == "cursor_index") return std::format("{}", cursor_);
  if (name == "scroll") return std::format("{:.1f}", static_cast<double>(scroll_));
  if (name == "read_only") return read_only_ ? "true" : "false";
  if (name == "selection") return selected_text();
  return Element::get_property(name);
}

auto TextArea::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "value" || name == "text") {
    // 属性面写入**通知** `on_change`（与 Input/CodeEditor 同一决议）：宿主把
    // `on_change` 当"文本变了"的唯一钩子，静默改会出现
    // "`get` 读回新文本、宿主状态还是旧的"。C++ API `set_text` 仍静默
    //（程序化写入不冒充用户编辑——2026-10-12 补齐，当年修 Input 时漏了本组件）。
    const std::string before = text_;
    set_text(std::string(value));
    if (text_ != before && on_change) on_change(text_);
    return true;
  }
  if (name == "placeholder") {
    set_placeholder(std::string(value));
    return true;
  }
  if (name == "cursor_index") {
    const auto parsed = st::parse_u64(value);
    if (!parsed.has_value()) return false;
    set_cursor_index(static_cast<std::size_t>(*parsed));
    return true;
  }
  if (name == "scroll") {
    const auto parsed = st::parse_f64(value);
    if (!parsed.has_value()) return false;
    set_scroll_offset(static_cast<float>(*parsed));
    return true;
  }
  if (name == "read_only") {
    set_read_only(value == "true" || value == "1");
    return true;
  }
  return Element::set_property(name, value);
}

auto TextArea::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"value", "text", "placeholder", "cursor_index", "scroll", "read_only"});
}

auto TextArea::readonly_property_names() const -> std::vector<std::string_view> {
  return Element::with_universal_readonly({"selection"});
}

auto TextArea::invoke_action(std::string_view action, std::string_view argument) -> bool {
  if (action == "clear") {
    set_text({});
    return true;
  }
  if (action == "submit" || action == "activate") {
    activate();
    return true;
  }
  // —— 文本选择（2026-10-14）与 `Input` 同一组动作名 ——
  if (action == "paste") {
    // 与 `Ctrl+V` 同一条路（多行：保留换行，只归一化行尾）。
    if (read_only_ || host() == nullptr) return false;
    const std::string raw = host()->host_clipboard_text();
    if (raw.empty()) return false;
    std::string normalized;
    normalized.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
      if (raw[i] == '\r') {
        if (i + 1 < raw.size() && raw[i + 1] == '\n') continue;
        normalized.push_back('\n');
      } else {
        normalized.push_back(raw[i]);
      }
    }
    insert_text(normalized);
    return true;
  }
  if (action == "select_all") {
    select_anchor_ = 0U;
    cursor_ = text_.size();
    mark_dirty();
    return true;
  }
  if (action == "clear_selection") {
    clear_selection();
    mark_dirty();
    return true;
  }
  if (action == "copy") {
    // 有选区 → 拷选区；无选区 → 拷全文（兼容既有调用方）。
    // 只读不拦：只读展示恰恰是复制的商频场景。
    if (host() == nullptr) return false;
    const std::string text = has_selection() ? selected_text() : text_;
    if (text.empty()) return false;
    return host()->host_set_clipboard_text(text);
  }
  return Element::invoke_action(action, argument);
}

}  // namespace st::ui

// ── 组件登记（`st/ui/component_registry.hpp`）────────────────────────
//
// 一行一个组件，展开后包含**静态登记**（本 .o 进产物即在 main 前完成注册）
// 与**导入锚点**（`import_components<T>()` 取它的地址，把本 .o 拉进产物）。
// 所以：真的用到组件 → 自动注册；要按名字建 → 另调 import。
ST_UI_COMPONENT_IMPL(::st::ui::Input);
ST_UI_COMPONENT_IMPL(::st::ui::TextArea);

