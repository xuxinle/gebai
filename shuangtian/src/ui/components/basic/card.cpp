/// `Card` 的实现（从 `basic.cpp` 聚合文件拆出，2026-12-20）。

#include "st/ui/components/basic/card.hpp"

#include <algorithm>
#include <optional>
#include <string>

#include "st/raster/paint.hpp"
#include "st/math/path.hpp"
#include "../components_internal.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/text/text_port.hpp"

namespace st::ui {

using components_internal::text_port_of;
using components_internal::paint_focus_ring;

Card::Card(float padding) : padding_(padding) {
  style_.padding = math::Insets::all(padding);
  // 卡片默认**不**带悬浮反馈：它多数是容器而非控件。需要交互时（可点卡片）
  // 调 `set_hover_effect` 打开——发光比背景提亮更适合卡片（不改变卡片自身的语气）。
  set_hover_effect(HoverEffect{.enabled = false});
}

void Card::set_padding(float padding) {
  padding_ = padding;
  style_.padding = math::Insets::all(padding);
  mark_layout_dirty();
}

void Card::set_radius(float radius) {
  radius_override_ = radius;
  mark_dirty();
  request_theme_refresh();   // `apply_theme` 读 `radius_override_` 覆盖主题圆角
}

void Card::set_shadow_level(std::uint8_t level) {
  shadow_level_ = level;
  mark_dirty();
  // 阴影与顶部高光都由 `apply_theme` 按 `shadow_level_` 重算（`0` 档清空 shadow）。
  request_theme_refresh();
}

void Card::set_elevated(bool elevated) {
  elevated_ = elevated;
  mark_dirty();
  request_theme_refresh();
}

void Card::apply_theme(const Theme& theme) {
  style_.background = theme.colors().surface;
  style_.border_color = theme.colors().border;
  style_.border_width = theme.metrics().border_width;
  style_.radius = radius_override_ > 0.0f ? radius_override_ : theme.metrics().radius_lg;
  style_.padding = math::Insets::all(padding_);
  // 阴影档位：0=无、1=sm、≥2=md；`elevated_` 为真时一律 lg
  style_.shadow = shadow_level_ == 0 ? Shadow{}
                  : elevated_ ? shadow_lg(theme)
                  : shadow_level_ >= 2 ? shadow_md(theme)
                                       : shadow_sm(theme);
  // 卡片边框在浅色主题下**淡到几乎看不见**（它只用来在深色主题/高对比场景收边）：
  // 有阴影的卡片再配一道同等明显的描边，会变成“双层轮廓”，显得脏。
  //
  // ⚠ **必须是 `scale_alpha`（乘）而不是 `with_alpha_f`（覆盖）**。
  // `border` 族令牌自带半透明 alpha（亚克力口径：它是一道“叠在任意底色上强度一致”的白光/黑光），
  // 深色下 23% 白、浅色下 11% 黑。要“在令牌基础上再调淡/调浓”只能**乘**：
  //   · 用 `with_alpha_f(1.0)` 会把 alpha **覆盖成 255** → 暗色卡片得一道**不透明的纯白 1px 实边**
  //     （实测四边中左/下正打在像素格上，合成后亮度 255/255：屏幕上是刺眼白框）；
  //   · 用 `with_alpha_f(0.55)` 是覆盖成 55% 黑 → 浅色卡片边框合成到 `surface` 后为 `#717172`，
  //     与 `surface` 对比 4.2:1，正是注释里要避免的“脏边”。
  // 两者都不是“乘”，因为**源色本身带 alpha 时两个字面量恰好都长得像倍率**，这是最容易被误读的地方。
  style_.border_color = theme.colors().border.scale_alpha(
      theme.mode() == ThemeMode::Dark ? 1.0f : 0.55f);
  // 亚克力的「玻璃边缘」：抬升的卡片顶部一道极弱亮线。
  // 只给**真抬升**的卡片（有阴影的那些）——平铺的内容块加边缘光会变成"到处在发光"。
  // 浅色档本令牌是透明的（见 `Theme::light()` 的说明），所以这里无需分模式判断。
  //
  // 显式高光（`glass` 字符串的 `highlight:` / `BoxProps::top_highlight`）
  // 由 `Element::apply_declared_paint` 在本函数**之后**回放 —— 所以这里只管默认值，
  // 不需要（也不应该）在这里判断“有没有声明”。
  style_.top_highlight = (elevated_ || shadow_level_ > 0) ? theme.colors().highlight
                                                         : math::Color{0, 0, 0, 0};
}

// —— Divider ——

}  // namespace st::ui

ST_UI_COMPONENT_IMPL(::st::ui::Card);
