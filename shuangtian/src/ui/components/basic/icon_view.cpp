/// `IconView` 的实现（从 `basic.cpp` 聚合文件拆出，2026-12-20）。

#include "st/ui/components/basic/icon_view.hpp"

#include <algorithm>
#include <format>
#include <optional>
#include <string>

#include "st/raster/paint.hpp"
#include "st/math/path.hpp"
#include "../components_internal.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/graphics/icon.hpp"
#include "st/ui/text/text_port.hpp"

namespace st::ui {

using components_internal::text_port_of;
using components_internal::paint_focus_ring;

IconView::IconView(std::string name, float size) : icon_(std::move(name)), size_(size) {}

void IconView::set_icon(std::string name) {
  // 幂等写入：声明式重组每次都会重写图标名，值没变不该标脏
  //（每标一次就上报一块损坏区；几十个图标合并起来就超 55% 阈值 → 整帧，
  // 见 `Button::set_label` 处的实测说明）。
  if (icon_ == name) return;
  icon_ = std::move(name);
  mark_dirty();
}

void IconView::set_size(float size) {
  if (size_ == size) return;
  size_ = size;
  mark_layout_dirty();
}

void IconView::set_tone(Tone tone) {
  if (tone_ == tone) return;
  tone_ = tone;
  mark_dirty();
  request_theme_refresh();   // 图标色由 `apply_theme` 从 `tone_` 解析
}

void IconView::apply_theme(const Theme& theme) {
  style_.color = text_tone_override().has_value() ? tone_color(theme, *text_tone_override())
                                                  : tone_color(theme, tone_);
  apply_text_overrides();
}

void IconView::measure(const RenderContext& context, const Constraints& constraints) {
  (void)context;
  (void)constraints;
  measured_ = math::Size{size_, size_};
}

void IconView::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  (void)context;
  if (icon_.empty()) return;
  Icon::draw(canvas, icon_, bounds_, style_.color, 0.0f);
}

// —— Button ——

auto IconView::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "icon") return icon_;
  // 图标的 `size` 是**直径**（不是字号）——名字统一为 `diameter`，
  // 避免与 `font_size` 混淆（同一层里两个"大小"必须能区分开）。
  if (name == "diameter") return std::format("{}", size_);
  if (name == "tone") return std::string(components_internal::tone_name(tone_));
  return Element::get_property(name);
}

// 与 `get/set_property` 对称（见头文件里的说明）：不报名字 = 这条路命不中。

auto IconView::property_names() const -> std::vector<std::string_view> {
  // ⚠ **刻意不包 `with_universal`**（与其它组件不同）。
  //
  // 图标/头像的“大小”是**直径**而不是字号：`set_property` 不接 `font_size`/`weight`
  //（图标压根不画字），所以这两名也不该进可写表。包上通用名会把“直径 vs 字号”
  // 这条语义边界抹掉（既有护欄 `ui_icon_diameter_is_not_font_size` 就是钉它的）。
  //
  // 代价：图标确实读不到 `hovered`/`animation`——那是**已知取舍**而非遗漏；
  // 要查那些就取它的父元素，或看可视化树。
  return {"icon", "diameter", "tone"};
}

auto IconView::property_schema() const -> std::span<const PropertyDesc> {
  // 只有 icon 与 diameter：图标是矢量路径，**没有**字号/字重（它与 Text 的边界见
  // property_names() 的注释与 ui_icon_diameter_is_not_font_size）。
  //
  // 名字必须与 property_names()、set_property **逐字一致**（`icon` 而非 `name`、
  // `diameter` 而非 `size`）——第一版写成 name/size，守卫用例当场报了两个孤儿。
  static constexpr std::string_view kTones[] = {"default", "muted",   "faint",  "primary",
                                               "accent",  "success", "warning", "danger",
                                               "on_primary"};
  static constexpr PropertyDesc kDescs[] = {
      {.name = "icon", .type = PropertyType::Text, .summary = "图标名（内置图标表；写错不占位也不报错）"},
      {.name = "diameter",
       .type = PropertyType::Number,
       .min_value = 8.0f,
       .max_value = 256.0f,
       .step = 1.0f,
       .summary = "直径（px，不是字号）"},
      {.name = "tone",
       .type = PropertyType::Choice,
       .summary = "语义色调",
       .choices = kTones},
  };
  return kDescs;
}

auto IconView::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "icon") {
    set_icon(std::string(value));
    return true;
  }
  if (name == "tone") {
    const auto parsed = components_internal::tone_from_name(value);
    if (!parsed.has_value()) return false;
    set_tone(*parsed);
    return true;
  }
  if (name == "diameter") {
    if (const auto parsed = parse_f64(value); parsed.has_value()) {
      set_size(static_cast<float>(*parsed));
      return true;
    }
    return false;
  }
  // ⚠ **显式拒绝文字属性**（与 `property_names` 里不包 `with_universal` 配套）。
  //
  // 图标不画字：它的“大小”是直径（`diameter`）。不拦这一截的话，
  // 基类 `set_property` 会接 `font_size`/`weight`/`color`（它看的是**基类支不支持**，
  // 而不知图标不画字），于是“直径 vs 字号”这条语义边界又被抹掉。
  // 既有护欄：`ui_icon_diameter_is_not_font_size`。
  if (name == "font_size" || name == "text_size" || name == "weight" || name == "color") {
    return false;
  }
  return Element::set_property(name, value);
}

}  // namespace st::ui

ST_UI_COMPONENT_IMPL(::st::ui::IconView);
