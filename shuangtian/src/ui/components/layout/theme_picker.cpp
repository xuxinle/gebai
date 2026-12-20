#include "st/ui/components/layout/theme_picker.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <utility>
#include <optional>

#include "st/core/string.hpp"
#include "st/raster/canvas.hpp"
#include "st/raster/paint.hpp"
#include "st/ui/style/builtin_themes.hpp"
#include "st/ui/graphics/icon.hpp"
#include "st/ui/text/text_port.hpp"

#include "../components_internal.hpp"

namespace st::ui {

using components_internal::paint_focus_ring;
using components_internal::paint_outline;
using components_internal::text_port_of;
using st::ui::shadow_md;   // 主题阴影令牌（theme.hpp）

namespace {

// —— 色卡墙几何（骨架色/间距/圆角取当前主题 token；卡内容色取各主题自己的 token）——
constexpr float k_card_width = 64.0f;      // 色卡宽（含名字区）
constexpr float k_swatch_height = 48.0f;   // 色块高（三段拼色）
constexpr float k_label_height = 24.0f;    // 名字区高（垂直居中，上下呼吸位）
constexpr float k_card_gap = 10.0f;        // 卡间缝
constexpr std::size_t k_columns = 5;       // 网格列数（10 套主题 = 2 行）
constexpr float k_dialog_padding = 20.0f;  // 卡片内边距
constexpr float k_title_height = 32.0f;    // 卡片标题行高（“选择主题”）
constexpr float k_card_height = k_swatch_height + k_label_height;
// —— 显示缩放区（卡片底部）：标题行 + 滑杆 + 3×3 档位 ——
//
// `k_scale_top_gap` 是**色卡墙与缩放区之间真实的呼吸位**，分隔线画在它正中间。
// 它必须计入卡片总高，也必须在 `scale_area()` 里被让出来——两处漏一处就是
// “分隔线穿过色卡名字”（用户报的“布局和主题色卡有重叠”）。
constexpr float k_scale_top_gap = 16.0f;       // 与上方色卡墙的间距（分隔线居中于其中）
constexpr float k_scale_title_height = 26.0f;  // “显示缩放”这行字的高
constexpr float k_scale_slider_height = 34.0f; // 滑杆自身高（含其内部留白）
constexpr float k_scale_row_gap = 6.0f;        // 档位行间隙
constexpr float k_scale_button_height = 28.0f; // `Button::Size::Small` 的实测高
constexpr float k_scale_button_width = 76.0f;  // 定宽：定宽才有“列”可言
constexpr std::size_t k_scale_rows = 3;        // 9 档 = 3×3

/// 吸附到 0.25 网格并夹在 [1,3]（滑杆只有 8 格行程，浮点累加会带 1e-7 的尾巴）。
[[nodiscard]] auto snap_scale(float raw) -> float {
  const float stepped = 1.0f + std::round((raw - 1.0f) / 0.25f) * 0.25f;
  return std::clamp(stepped, 1.0f, 3.0f);
}

/// 左对齐、垂直居中的单行文本（复用 Select 的画法）。
void paint_line(const RenderContext& context, raster::Surface& canvas, std::string_view text,
                math::Rect box, float size, math::Color color, bool center = true) {
  if (text.empty() || box.is_empty() || box.width <= 0.0f) return;
  const TextPort& port = text_port_of(context);
  const std::string clipped = port.ellipsize(text, size, box.width);
  if (clipped.empty()) return;
  const float line = port.line_height(size);
  const float x = center ? box.x + (box.width - port.measure_width(clipped, size)) * 0.5f : box.x;
  port.draw(canvas, clipped, math::Point{x, box.y + (box.height - line) * 0.5f}, size, color);
}

/// 单张主题色卡：大面积拼色样品（详见头文件说明；v3 评审 9.0/8.0 的形态）。
void paint_card(const RenderContext& context, raster::Surface& canvas, math::Rect rect,
                std::string_view name, bool selected, bool hovered) {
  const Palette& colors = context.theme.colors();
  const Metrics& metrics = context.theme.metrics();
  const float radius = metrics.radius_sm;

  canvas.fill_rect(rect, raster::Paint::solid(colors.surface_raised), radius);
  if (selected) {
    canvas.fill_rect(rect, raster::Paint::solid(colors.primary_soft), radius);
    paint_outline(canvas, rect, radius, colors.primary, metrics.border_width * 2.0f);
  } else if (hovered) {
    canvas.fill_rect(rect, raster::Paint::solid(colors.surface_hover), radius);
  }

  const auto preview = builtin_theme_preview_colors(name);
  const math::Color bg = preview ? preview->bg : colors.bg;
  const math::Color primary = preview ? preview->primary : colors.primary;
  std::optional<Theme> own_theme = builtin_theme(name);
  const math::Color raised =
      own_theme.has_value() ? own_theme->colors().surface_raised : colors.surface_raised;

  const float swatch_h = rect.height - k_label_height;
  const math::Rect top{rect.x, rect.y, rect.width, swatch_h * 0.66f};
  canvas.fill_rect(top, raster::Paint::solid(bg), radius);
  const math::Rect band{rect.x, top.bottom(), rect.width, 8.0f};
  canvas.fill_rect(band, raster::Paint::solid(primary));
  // 下段：primary 低透明洗色（暗卡的黑底 raised 与 bg 几乎同黑，拼色会退化成两段）
  const math::Color wash = raised.mix(primary, 0.18f);
  const math::Rect rest{rect.x, band.bottom(), rect.width, rect.y + swatch_h - band.bottom()};
  canvas.fill_rect(rest, raster::Paint::solid(wash));

  if (selected) {
    const math::Rect check{top.x + (top.width - 16.0f) * 0.5f,
                           top.y + (top.height - 16.0f) * 0.5f, 16.0f, 16.0f};
    Icon::draw(canvas, "check", check, primary);
  }

  const math::Rect label_box{rect.x, rect.y + swatch_h, rect.width, k_label_height};
  paint_line(context, canvas, builtin_theme_display_name(name), label_box, metrics.font_xs,
             selected ? colors.primary : colors.text_muted);
}

}  // namespace

// ————————————————— ThemePanel（模态色卡墙）————————————————

ThemePanel::ThemePanel(std::vector<std::string> theme_names, std::string current)
    : names_(std::move(theme_names)) {
  set_current(current);
  style_.direction = FlexDirection::Column;

  // —— 显示缩放区：真子元素 ——
  //
  // 布局不靠 `Element::layout_children`（那个走 Flex），而是由本类的 `arrange`
  // **手摆**（色卡墙是自绘的，没有对应的子容器）。所以给它们设绝对定位，
  // 让基类的流式布局跳过它们、只在 `paint_impl` 里按 bounds 绘制。
  auto slider = std::make_unique<Slider>(0.0f);
  slider->set_id("theme-scale-slider");
  slider->style().absolute = true;
  // 滑杆的 `label` 会被它自己画在轨道上方，而那行字与本面板的标题重复
  //（与标题栏 DPI 弹窗同一个坑）——所以不设 label，标题由本类自绘。
  slider->set_step(1.0f / 8.0f);   // [1,3] 映射到 [0,1]，所以 0.25 一档 = 1/8
  scale_slider_ = slider.get();
  add_child(std::move(slider));

  for (int index = 0; index < 9; ++index) {
    const float value = 1.0f + 0.25f * static_cast<float>(index);
    std::string text = std::format("{:.2f}", static_cast<double>(value));
    while (text.size() > 1 && text.back() == '0') text.pop_back();
    if (!text.empty() && text.back() == '.') text.pop_back();
    auto button = std::make_unique<Button>(text + "x", Button::Variant::Ghost,
                                          Button::Size::Small);
    button->set_id("theme-scale-" + text);
    button->style().absolute = true;
    // 格内文字居中（格子等宽时居中才整齐；靠左会让 `1x` 与 `1.25x` 的起点错开）。
    button->style().text_align = TextAlign::Center;
    const float target = value;
    button->on_click = [this, target]() {
      if (!scale_enabled_) return;
      // 点选是**一次完整的选择**（不是拖动中），当场落地。
      request_scale(target);
    };
    scale_buttons_.push_back(button.get());
    add_child(std::move(button));
  }

  // 滑杆拖动：**拖动中只预览，松手才落地**（2026-11-29 用户要求）。
  //
  // ## 为何不能边拖边生效
  //
  // DPI 会重排整个界面（逻辑视口变了、所有控件重新 measure/arrange）。
  // 而滑杆自己也在重排的范围内——于是拖动时：拇指移到新位置 → 界面重排 →
  // 轨道变短 → 拇指相对位置又变 → 再算出一个新值……用户看到的是“指针在跑”，
  // 根本拖不到想要的那一档。实测反馈就是“一边拖一边变导致混乱”。
  //
  // 所以分成两道：
  // - `on_change`（拖动中）→ 只改标题数字与档位高亮（轻量、不重排）；
  // - `on_commit`（松手）→ 才 `on_scale_change` 落地。
  const auto preview = [this](float value) {
    if (!scale_enabled_) return;
    const float snap = snap_scale(1.0f + value * 2.0f);
    scale_preview_ = snap;
    for (std::size_t index = 0; index < scale_buttons_.size(); ++index) {
      const float point = 1.0f + 0.25f * static_cast<float>(index);
      scale_buttons_[index]->set_variant(std::abs(point - snap) < 0.001f
                                             ? Button::Variant::Soft
                                             : Button::Variant::Ghost);
    }
    mark_dirty();   // 只重画标题行，不重排布局
  };
  scale_slider_->on_change = preview;
  scale_slider_->on_commit = [this](float value) {
    if (!scale_enabled_) return;
    request_scale(snap_scale(1.0f + value * 2.0f));
  };

  sync_scale_widgets();
}

void ThemePanel::request_scale(float scale) {
  const float snap = snap_scale(scale);
  scale_preview_ = snap;
  mark_dirty();
  // **值没变就不上报**：没跳档就上报等于白重建一次绘制面。
  if (std::abs(snap - scale_) < 0.001f) return;
  if (on_scale_change) on_scale_change(snap);
}

void ThemePanel::set_scale(float scale) {
  scale_ = std::clamp(scale, 1.0f, 3.0f);
  scale_preview_ = scale_;
  sync_scale_widgets();
  mark_dirty();
}

void ThemePanel::apply_scale(float scale) {
  const float clamped = std::clamp(scale, 1.0f, 3.0f);
  if (std::abs(clamped - scale_) < 0.001f &&
      std::abs(clamped - scale_preview_) < 0.001f) {
    return;
  }
  scale_ = clamped;
  scale_preview_ = clamped;
  sync_scale_widgets();
  mark_dirty();
}

void ThemePanel::set_scale_enabled(bool enabled) {
  scale_enabled_ = enabled;
  sync_scale_widgets();
  mark_dirty();
}

void ThemePanel::sync_scale_widgets() {
  if (scale_slider_ != nullptr) {
    scale_slider_->set_enabled(scale_enabled_);
    scale_slider_->set_value((scale_ - 1.0f) / 2.0f);   // [1,3] → [0,1]
  }
  for (std::size_t index = 0; index < scale_buttons_.size(); ++index) {
    const float point = 1.0f + 0.25f * static_cast<float>(index);
    const bool active = std::abs(point - scale_) < 0.001f;
    scale_buttons_[index]->set_enabled(scale_enabled_);
    scale_buttons_[index]->set_variant(active ? Button::Variant::Soft
                                              : Button::Variant::Ghost);
  }
}

auto ThemePanel::scale_section_height() -> float {
  // 缩放区**自身**的高度：标题行 + 滑杆 + 3 行档位 + 行间隙。
  //
  // 不含与色卡墙之间的呼吸位（那是 `k_scale_top_gap`，由 `center_card()`
  // 单独分配）——把它算进这里正是“缩放区压在色卡上”的根因。
  return k_scale_title_height + k_scale_slider_height +
         static_cast<float>(k_scale_rows) * k_scale_button_height +
         static_cast<float>(k_scale_rows - 1) * k_scale_row_gap;
}

auto ThemePanel::scale_area() const -> math::Rect {
  // 从**色卡墙下沿**往下算，而不是从卡片底部倒推：
  // 倒推会让“卡片高度”与“色卡墙高度”两套算法各算一遍，差一分就叠。
  const math::Rect card = center_card();
  const float top = card.y + k_dialog_padding + k_title_height + swatch_wall_height() +
                    k_scale_top_gap;
  return math::Rect{card.x + k_dialog_padding, top, card.width - k_dialog_padding * 2.0f,
                    scale_section_height()};
}

void ThemePanel::set_current(const std::string& name) {
  for (std::size_t i = 0; i < names_.size(); ++i) {
    if (names_[i] == name) {
      selected_ = i;
      mark_dirty();
      return;
    }
  }
}

auto ThemePanel::swatch_wall_height() const -> float {
  const std::size_t cols = columns();
  const std::size_t rows = names_.empty() ? 1 : (names_.size() + cols - 1) / cols;
  return static_cast<float>(rows) * k_card_height +
         static_cast<float>(rows - 1) * k_card_gap;
}

auto ThemePanel::columns() const -> std::size_t { return k_columns; }

auto ThemePanel::center_card() const -> math::Rect {
  // ## 位置：色卡墙位置**不受缩放区影响**（用户 2026-11-29：“弹窗的位置也不要动”）
  //
  // 色卡墙是这块弹窗的主体，它的位置就是用户熟悉的那个位置——加一个缩放区
  // 不能把它推走（那会让弹窗看起来“哎？怎么跑上去了”）。
  //
  // ## 关键：位置**不能依赖当前缩放**（2026-11-29 实测踩到）
  //
  // 一开始按当前 `bounds_`（= 当前逻辑视口）算居中，结果**换一档就跳**：
  // 页内缩放会改逻辑视口（900×600 物理，在 1.67x 下是 540×360，在 2.5x 下只有 360×240），
  // 而色卡墙本身就有 258px 高——于是在 2.5x 下根本装不下，
  // 居中算出来的 `y` 是负的、又被夹取/翻转拉回来，卡片就上下乱跳
  //（实测：首卡 y 从 239 跳到 439/539，跳幅正好是一个缩放后的视口差）。
  //
  // 所以改成：**用最宽裕的那个视口（= 最小档 1.0x）算位置**。
  // 那里装得下，而且它的 y 与当前缩放无关——换任何档位，弹窗都在同一处。
  // 代价：高缩放下卡片可能超出可视区（那时用户看到的是居中偏上的位置），
  // 但“位置不乱跳”比“每档都恰好居中”重要得多（后者根本做不到：装不下就是装不下）。
  //
  // ## 高度分配（“缩放区压在色卡上”的根因，2026-11-30 修）
  //
  // 卡片从上到下只有一种合法分法：
  //
  //   [上内边距][标题行][色卡墙][顶部呼吸位 k_scale_top_gap][缩放区][下内边距]
  //
  // 旧实现的 `scale_area()` 从**卡片底部倒推**一段 `scale_section_height()`，
  // 里面还包含一个本该在上面用的 `k_scale_top_gap`——于是那段“呼吸位”被分配到了
  // 缩放区的底部，而色卡墙与标题行之间 **一分不剩**：标题“显示缩放”正好压在
  // 最后一行色卡的名字上，分隔线穿进名字区（用户报的“布局和主题色卡有重叠”）。
  // 属性面一切正常（控件都有自己的 bounds），只有截图看得见。
  //
  // 现在：色卡墙的高度、缩放区的高度各自独立算，中间强制留 `k_scale_top_gap`。
  const std::size_t cols = columns();
  const float width =
      static_cast<float>(cols) * k_card_width + static_cast<float>(cols - 1) * k_card_gap +
      k_dialog_padding * 2.0f;
  // “加缩放区之前”的卡片高：色卡墙位置以它为基准居中（用户熟悉的位置）。
  const float wall_height = swatch_wall_height();
  const float swatch_height = wall_height + k_dialog_padding * 2.0f + k_title_height;
  const float extra = k_scale_top_gap + scale_section_height();
  const float height = swatch_height + extra;
  const float x = bounds_.x + (bounds_.width - width) * 0.5f;
  // 用**打开那一刻的逻辑视口**（`anchor_viewport_`）而不是当前 `bounds_`。
  // 它在 `set_scale` 时不会被改——所以缩放怎么变，这里算出来的 y 都是同一个。
  const float viewport_height = anchor_viewport_height_ > 0.0f ? anchor_viewport_height_
                                                               : bounds_.height;
  float y = bounds_.y + (viewport_height - swatch_height) * 0.5f;
  // 但**不能因此把卡片送出可见区**：高档位下逻辑视口会变小（页内缩放语义：
  // 物理尺寸不变、逻辑视口 = 物理 / scale），按 anchor 算的 y 会让卡片下半截
  //（滑杆与 9 个档位）落在屏幕外——用户在那里点不到自己刚选的档。
  // 所以再对**当前**视口做一次夹取；两件事不矛盾：
  //   · 装得下 → `y` 不变（位置不随档位跳动，旧约定仍成立）；
  //   · 装不下 → 上移/贴顶，优先保证整张卡在屏内。
  const float live_height = bounds_.height > 0.0f ? bounds_.height : viewport_height;
  const float bottom = bounds_.y + live_height;
  if (y + height > bottom) y = bottom - height;
  if (y < bounds_.y) y = bounds_.y;   // 极小窗口：至少从顶部开始看
  return math::Rect{x, y, width, height};
}

auto ThemePanel::card_rect(std::size_t index) const -> math::Rect {
  if (index >= names_.size()) return math::Rect{};
  const math::Rect card = center_card();
  const std::size_t cols = columns();
  const std::size_t row = index / cols;
  const std::size_t col = index % cols;
  return math::Rect{card.x + k_dialog_padding + static_cast<float>(col) * (k_card_width + k_card_gap),
                    card.y + k_dialog_padding + k_title_height +
                        static_cast<float>(row) * (k_card_height + k_card_gap),
                    k_card_width, k_card_height};
}

auto ThemePanel::get_property(std::string_view name) const -> std::optional<std::string> {
  // 只报几何/状态这类**只读事实**：可写项一个都不开（色卡与缩放都由回调驱动，
  // 经属性面改它们会绕过“松手才落地”的约定）。
  if (name == "panel") {
    const math::Rect card = center_card();
    return std::format("{:.1f},{:.1f},{:.1f},{:.1f}", static_cast<double>(card.x),
                       static_cast<double>(card.y), static_cast<double>(card.width),
                       static_cast<double>(card.height));
  }
  if (name == "card0") {
    // 首张色卡的 y：“加缩放区有没有把弹窗推走”的代理（色卡是自绘的，没有元素 id）。
    if (names_.empty()) return std::string{"none"};
    return std::format("{:.1f}", static_cast<double>(card_rect(0).y));
  }
  if (name == "swatch_bottom") {
    // 色卡墙下沿（含最后一行卡的名字区）：“与缩放区叠没叠”的**直接判据**。
    // 为何要开这个口：色卡是自绘的，没有元素 bounds 可查，重叠就只能靠看图；
    // 而看图不能进回归用例（人眼量不稳定）。将它与 `scale_top` 一比就是像素级断言。
    const math::Rect card = center_card();
    const float bottom = card.y + k_dialog_padding + k_title_height + swatch_wall_height();
    return std::format("{:.1f}", static_cast<double>(bottom));
  }
  if (name == "scale_top") {
    return std::format("{:.1f}", static_cast<double>(scale_area().y));
  }
  if (name == "scale") return std::format("{:.2f}", static_cast<double>(scale_));
  return Element::get_property(name);
}

auto ThemePanel::readonly_property_names() const -> std::vector<std::string_view> {
  // ⚠ 三张表都要在：基类只读项（动画/交互态/光标）+ 通用只读名 + 本组件自己的。
  //
  // 踩过的坑：`with_universal_readonly` **只**并入 `kUniversalReadonlyNames`，
  // **不包含**基类自己那几项；而 `Element::readonly_property_names()` **只**给基类那几项。
  // 两者各漏一半，直接 `push_back` 到其中一个上面就少一层
  //（实测：`get` 快照里 `panel`/`card0` 不出现——因为覆写把整张表替换掉了）。
  auto names = Element::readonly_property_names();
  names.push_back("panel");
  names.push_back("card0");
  names.push_back("swatch_bottom");
  names.push_back("scale_top");
  names.push_back("scale");
  return with_universal_readonly(std::move(names));
}

void ThemePanel::apply_theme(const Theme& theme) {
  const Palette& colors = theme.colors();
  const Metrics& metrics = theme.metrics();
  // 整体背景**必须透明**：FillViewport 形态下面板铺满视口，而真正的背板是
  // 居中卡片（paint_content 自己画）。若这里设不透明色，`paint_box` 会先把
  // 全视口填满——遮罩叠在这层不透明底上，原窗口内容就完全看不到了
  //（实测：遮罩 30% 黑却把整个画面刷成均匀灰，用户报“全部遮挡”）。
  style_.background = math::Color{0, 0, 0, 0};
  style_.radius = 0.0f;
  style_.shadow = Shadow{};
  style_.font_size = metrics.font_base;
  style_.color = colors.text;
  // 阴影/圆角属于居中卡片（paint_content 里用 shadow_md/radius_xl 画）。
  (void)colors;
}

void ThemePanel::measure(const RenderContext& context, const Constraints& constraints) {
  apply_theme(context.theme);
  // FillViewport 形态：占满分到的矩形（遮罩铺满、卡片自己居中）。
  float width = constraints.max_width;
  float height = constraints.max_height;
  if (width >= kUnbounded) {
    const math::Rect card = center_card();
    width = card.width + 80.0f;
  }
  if (height >= kUnbounded) {
    const math::Rect card = center_card();
    height = card.height + 80.0f;
  }
  measured_ = math::Size{width, height};
}

void ThemePanel::arrange(const RenderContext& context, math::Rect rect) {
  Element::arrange(context, rect);
  card_area_ = rect;
  // 锁定定位基准（只锁一次）：之后每次重排（包括缩放变化引起的）都用同一个视口高。
  if (anchor_viewport_height_ <= 0.0f && rect.height > 0.0f) {
    anchor_viewport_height_ = rect.height;
  }

  // —— 缩放区：手摆真子元素 ——
  //
  // 它们设了绝对定位，所以 `Element::arrange` 已经把 `bounds_` 设好但**没排位置**；
  // 这里按“色卡墙下方那块矩形”逐行摆开。
  const math::Rect area = scale_area();
  if (area.is_empty() || scale_slider_ == nullptr) return;
  // `scale_area()` 已经带左右内边距（x 已内缩），这里直接用它的宽度。
  const float inner_x = area.x;
  const float inner_w = area.width;
  scale_title_box_ = math::Rect{inner_x, area.y, inner_w, k_scale_title_height};

  float cursor = area.y + k_scale_title_height;
  scale_slider_->arrange(context, math::Rect{inner_x, cursor, inner_w, k_scale_slider_height});
  cursor += k_scale_slider_height + k_scale_row_gap;

  // 3×3 网格，**横向与纵向都左对齐**（用户 2026-11-29 对 DPI 面板的同一要求）。
  // 定宽 76 保证三列纵向对齐；不足 3 个的尾行也按同一列宽排。
  for (std::size_t index = 0; index < scale_buttons_.size(); ++index) {
    const std::size_t row = index / 3;
    const std::size_t col = index % 3;
    const math::Rect cell{inner_x + static_cast<float>(col) * (k_scale_button_width + 6.0f),
                          cursor + static_cast<float>(row) *
                                       (k_scale_button_height + k_scale_row_gap),
                          k_scale_button_width, k_scale_button_height};
    scale_buttons_[index]->arrange(context, cell);
  }
}

void ThemePanel::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty()) return;
  const Palette& colors = context.theme.colors();
  const Metrics& metrics = context.theme.metrics();

  // —— 1. 遮罩：铺满视口、半透明（底层内容隐约可见）。
  //
  //    强度按背景亮度自适应：全局 `colors.overlay` 是模态强度（亮 ~30%、
  //    暗 ~65% 黑），但**暗背景叠黑遮罩几乎不可见却已死黑**（实测：qinhan
  //    下卡外与卡内像素几乎同色，背景内容完全看不出）——“模态感”没了。
  //    所以：亮背景用原强度；暗背景只轻压（12% 黑）——层次靠卡片阴影/描边，
  //    背景内容保持可辨认（用户主诉“不要全部遮挡原窗口内容”）。
  //    不改全局 overlay：file_dialog/overlay.cpp 要的是强模态，语义不同。
  const float bg_luma =
      (colors.bg.r * 0.299f + colors.bg.g * 0.587f + colors.bg.b * 0.114f) / 255.0f;
  const float dim_alpha = math::clampf(bg_luma * 0.30f, 0.12f, 0.30f);
  canvas.fill_rect(bounds_, raster::Paint::solid(colors.overlay.with_alpha_f(dim_alpha)));

  // —— 2. 居中卡片：`paint_raised_surface` 全套（辉光+阴影+底色+毛玻璃+边缘光）。
  //    面板整体透明（见 apply_theme），只有这块是实底。
  const math::Rect card = center_card();
  components_internal::paint_raised_surface(context, canvas, card, metrics.radius_xl,
                                            shadow_md(context.theme));
  paint_outline(canvas, card, metrics.radius_xl, colors.border, metrics.border_width);

  // 标题行（“选择主题”，font_lg）
  const math::Rect title_box{card.x + k_dialog_padding, card.y + metrics.space_xs,
                             card.width - k_dialog_padding * 2.0f, k_title_height - metrics.space_xs};
  paint_line(context, canvas, "选择主题", title_box, metrics.font_lg, colors.text, /*center=*/false);

  // —— 3. 色卡网格 ——
  if (!names_.empty()) {
    for (std::size_t index = 0; index < names_.size(); ++index) {
      paint_card(context, canvas, card_rect(index), names_[index],
                 selected_.has_value() && *selected_ == index, hover_index_ == index);
    }
  }

  // —— 4. 显示缩放区 ——
  //
  // 标题 + 一条分隔线（把“挑配色”与“调大小”两种意图在视觉上分开）。
  // 控件（滑杆/按钮）是子元素，由 `Element::paint_impl` 在本函数**之后**绘制。
  if (!scale_title_box_.is_empty()) {
    const math::Rect divider{scale_title_box_.x, scale_title_box_.y - k_scale_top_gap * 0.5f,
                             scale_title_box_.width, 1.0f};
    canvas.fill_rect(divider, raster::Paint::solid(colors.border.with_alpha_f(0.6f)));
    const std::string label = std::format("显示缩放  {:.2f}x",
                                         static_cast<double>(scale_preview_));
    paint_line(context, canvas, label, scale_title_box_, metrics.font_sm,
               scale_enabled_ ? colors.text : colors.text_muted, /*center=*/false);
  }
}

auto ThemePanel::on_event(const RenderContext& context, Event& event) -> bool {
  (void)context;
  const auto hit_card = [this](math::Point point) -> std::size_t {
    for (std::size_t index = 0; index < names_.size(); ++index) {
      if (card_rect(index).contains(point)) return index;
    }
 return static_cast<std::size_t>(-1);
  };
  switch (event.kind) {
    case EventKind::MouseMove: {
      // 指针在缩放区控件上时不处理：滑杆需要 hover/拖拽反馈，
      // 而本面板的“卡外即关”语义不能抢掉它。
      if (scale_area().inflate(0.0f).contains(event.position)) return false;
      const std::size_t now = hit_card(event.position);
      if (now != hover_index_) {
        hover_index_ = now;
        mark_dirty();
      }
      return true;
    }
    case EventKind::HoverOut:
      if (hover_index_ != static_cast<std::size_t>(-1)) {
        hover_index_ = static_cast<std::size_t>(-1);
        mark_dirty();
      }
      return false;
    case EventKind::MouseDown:
      // ## 缩放区里的按下**不归本面板**（2026-11-29）
      //
      // 本面板是模态遮罩，旧实现把一切 MouseDown 都记为本面板的按放（为了在
      // Click 时结算“点遮罩关闭”）。但那会让滑杆/按钮**永远收不到按下**——
      // 它们虽然是子元素、也命中优先，但 `Element::on_event` 的默认实现不拦，
      // 事件会冒泡到本面板而在那之前就已经被“模态”吃掉。
      //
      // 所以缩放区内的按下直接返回 false（交回 UiRoot 派发给命中的子元素），
      // 也不记 `pressed_inside_`：那样后续 Click 不会走“关面板”分支。
      if (scale_area().contains(event.position)) return false;
      // 只记按压位置，不出动作（结算在 Click——事件序列末尾）。
      // **卡外按下也要记**（区别于“没有先导 MouseDown”）：点遮罩是“我收下的
      // 按放”，Click 结算时据此关闭；而 “没有本面板的 down” 是标题栏开模态
      // 那一下的 Click 尾巴——不许关。
      pressed_inside_ = true;
      pressed_on_card_ = hit_card(event.position);
      return true;   // 遮罩吃掉一切点击（模态）
    case EventKind::MouseUp:
      if (scale_area().contains(event.position)) return false;
      // 只吃掉事件，**不动 pressed_on_card_**：up 之后马上是 click（合成点击 /
      // 后端 LBUTTONUP 补发），对账必须在 click 做——up 就重置的话，click 里
      // `index == pressed_on_card_` 恒不成立，真实点击永远走遮罩关闭分支
      //（实测：点色卡模态关了、卡没选中）。
      return true;
    case EventKind::Click:
    case EventKind::DoubleClick:
    case EventKind::TripleClick: {
      // 缩放区内：交回子元素（按钮靠 `Click` 激活、滑杆靠拖动）。
      if (scale_area().contains(event.position)) return false;
      const std::size_t index = hit_card(event.position);
      // 同一张卡才选：按下与结算落在同一卡且不是卡外。
      const bool picked =
          pressed_inside_ && index != static_cast<std::size_t>(-1) &&
          index == pressed_on_card_ && pressed_on_card_ != static_cast<std::size_t>(-1);
      const bool had_press = pressed_inside_;
      pressed_inside_ = false;
      pressed_on_card_ = static_cast<std::size_t>(-1);
      if (picked) {
        // 先隐藏再回调（回调会立即摘本对象——UiRoot 延迟析构保栈安全）。
        set_visible(false);
        const auto pick = on_pick;
        if (pick) pick(names_[index]);
        return true;
      }
      // 点在卡外（含点遮罩）：关闭。只能在 Click 关——down/up 就摘的话，
      // 合成点击序列里后续事件会命中下层元素（穿透，实测踩到）。
      //
      // **只关“发生在本面板上的按放”**（`pressed_inside_`）：否则“标题栏开模态”
      // 那一下的 Click（挂载在 MouseUp 里、紧随的 Click 命中刚挂上的全视口面板）
      // 会把模态“刚打开立刻关掉”——实测用户看到的“主题框弹不出来”。
      if (had_press) {
        set_visible(false);
        const auto dismiss = on_dismiss;
        if (dismiss) dismiss();
      }
      return true;   // 模态：一切点击不落到下层
    }
    case EventKind::KeyDown:
      if (event.key == "Escape") {
        set_visible(false);
        const auto dismiss = on_dismiss;
        if (dismiss) dismiss();
        return true;
      }
      return false;
    default: return false;
  }
}

// ————————————————— ThemePicker（按钮 + 自模态）————————————————

ThemePicker::ThemePicker() {
  set_focusable(true);
  set_hover_effect(HoverEffect{.enabled = true, .background = true, .border = false,
                               .lift = false, .glow = false, .cursor = true});
  // 这里的 `light` 只是**没上树/未接主题时的兵底值**，不是“当前主题”。
  //
  // 真实值必须由宿主告诉它：标题栏里那份由 `TitleBar::apply_theme` 每帧同步
  // （那是主题变更唯一会到达本组件的路径）。独立使用（如置在一个页面里）时，
  // 宿主应自己调 `set_current()`。
  //
  // 为何不能在这里“猜”当前主题：构造时它还没上树（`context.theme` 拿不到），
  // 而把 `light` 当真值正是“应用暗色、选择器勾亮色”那个缺陷的起点——
  // 它静默得难查（属性面自洽，只与真实主题不符）。
  populate_builtins("light");
}

ThemePicker::~ThemePicker() { flush_dismiss(); }

void ThemePicker::populate_builtins(std::string_view current) {
  names_.clear();
  // 色卡墙用**常用性序**（`light`/`dark` 打头）：它是给人挑的网格，
  // 而字典序会把默认两档推到右半边（5 列 × 2 行，`light` 落在第 6 位）。
  // `options` 属性与控制通道的 `change` 动作都基于同一份 `names_`，
  // 所以“选择器里看到的顺序”与“程序逐个取到的顺序”自动一致。
  for (const auto name : builtin_theme_names_by_popularity()) names_.emplace_back(name);
  set_current(current);
}

void ThemePicker::set_scale_enabled(bool enabled) {
  scale_enabled_ = enabled;
  if (panel_ != nullptr) panel_->set_scale_enabled(scale_available());
}

void ThemePicker::set_scale(float scale) {
  scale_ = std::clamp(scale, 1.0f, 3.0f);
  if (panel_ != nullptr) panel_->set_scale(scale_);
}

/// 缩放区是否可用 = 应用没关掉它 **且** 宿主支持运行时改缩放。
///
/// 为何要把“宿主能力”算进来：无头后端（离屏）没有真绘制面可换，控件的
/// 失败路径就是“拖了半天没反应”——那比没有控件更让人困惑。旧实现靠**每个应用**
/// 自己判断 `!app.headless()` 再传下来，于是漏接的应用（多数）在无头下照样可拖。
auto ThemePicker::scale_available() const -> bool {
  if (!scale_enabled_) return false;
  return host() != nullptr && host()->host_scale_supported();
}

/// 当前缩放：宿主回读优先（它才是实际生效的那个值）。
auto ThemePicker::current_scale() const -> float {
  if (host() != nullptr && host()->host_scale_supported()) {
    return host()->host_device_scale();
  }
  return scale_;
}

void ThemePicker::apply_scale(float scale) {
  // 真切换走宿主契约（`Application::start()` 统一接线）：这样每个应用
  // 不用自己接一遍 DPI，只要把标题栏摆上去，缩放区就是活的。
  const float target = std::clamp(scale, 1.0f, 3.0f);
  if (host() != nullptr && host()->host_scale_supported()) {
    (void)host()->host_set_device_scale(target);
    // **回读实际值**：后端可能拒绝或修正请求，界面必须停在真实值上。
    scale_ = host()->host_device_scale();
  } else {
    scale_ = target;
  }
  if (panel_ != nullptr) panel_->apply_scale(scale_);
  mark_dirty();
  // 应用侧副作用（刷新状态栏 DPI 数字这类）。值已经落地，这里只是通知。
  const auto callback = on_scale_change;
  if (callback) callback(scale_);
}

void ThemePicker::set_current(std::string_view name) {
  // **同值逃逸**：`TitleBar::apply_theme` 每帧都会传一次主题名（那是它唯一能
  // 收到主题变更的窗口），而 `mark_dirty` 会标整条祖先链——不逃逸就是每帧标脏。
  if (current_ == name) return;
  current_ = std::string(name);
  if (panel_ != nullptr) panel_->set_current(current_);
  mark_dirty();
}

auto ThemePicker::open() -> bool {
  if (dismiss_pending_) flush_dismiss();
  if (open_ || names_.empty()) return open_;
  // 自模态：经宿主契约挂 FillViewport 浮层。未上树/宿主未接 → 如实 false。
  if (host() == nullptr) return false;
  auto panel = std::make_unique<ThemePanel>(names_, current_);
  panel->set_id(std::string(id().empty() ? "theme-panel" : std::string(id()) + "-panel"));
  panel->on_pick = [this](std::string_view name) { handle_pick(name); };
  panel->on_dismiss = [this]() { close(); };
  // 显示缩放区：可用性/初始值都由**宿主契约**给（应用不用接）；
  // 用户改了就由本组件经 `apply_scale` 落地并回写。
  panel->set_scale_enabled(scale_available());
  panel->set_scale(current_scale());
  panel->on_scale_change = [this](float scale) { apply_scale(scale); };
  ThemePanel* raw = panel.get();
  if (!host()->host_add_overlay(std::move(panel), UiRoot::OverlayLayout::FillViewport)) {
    return false;
  }
  panel_ = raw;
  open_ = true;
  return true;
}

void ThemePicker::close() {
  if (!open_) return;
  open_ = false;
  dismiss_pending_ = false;   // 下面立即摘，不再需要延迟簿记
  if (panel_ != nullptr) {
    panel_->set_visible(false);
    // **立即从 overlay 摘除**（不能等绘制期 flush）：本组件在标题栏里是 invisible
    // 逻辑部件，`paint_content` 不会被调——延迟摘除永远不触发，遮罩就成了
    // 「挂着但 invisible」的壳：`intercepts_input()` 跟着变 false，下层内容
    // 全部可点——用户看到的就是“模态弹窗点击穿透到下方按钮”。
    // `host_remove_overlay` 在事件栈内也安全（UiRoot 延迟析构，见其注释）。
    if (host() != nullptr) {
      host()->host_remove_overlay(panel_);
      panel_ = nullptr;
    } else {
      dismiss_pending_ = true;   // 无宿主（未上树）：留簿记给 flush 兕底
    }
  }
  mark_dirty();
}

void ThemePicker::flush_dismiss() const {
  if (!dismiss_pending_) return;
  dismiss_pending_ = false;
  if (panel_ != nullptr && host() != nullptr) {
    host()->host_remove_overlay(panel_);
    panel_ = nullptr;
  }
}

void ThemePicker::handle_pick(std::string_view name) {
  current_ = std::string(name);
  open_ = false;
  mark_dirty();
  // 选定即收（同 close 的口径：立即摘，不依赖绘制期 flush——见 close 注释）。
  if (panel_ != nullptr) {
    panel_->set_visible(false);
    if (host() != nullptr) {
      host()->host_remove_overlay(panel_);
      panel_ = nullptr;
    }
  }
  // 真切换走宿主契约（UiRoot→Application::set_theme_name：合成/覆盖叠加/换调色一致）。
  // **on_change 是“选中通知”**（宿主自接，做持久化等副作用）——与切换是两件事：
  // 有宿主时两者都触发，无宿主时回落 on_change（宿主自负责切换）。
  if (host() != nullptr) (void)host()->host_apply_theme(name);
  const auto callback = on_change;
  if (callback) callback(name);
}

void ThemePicker::apply_theme(const Theme& theme) {
  Element::apply_theme(theme);
  if (panel_ != nullptr) panel_->apply_theme(theme);
}

void ThemePicker::measure(const RenderContext& context, const Constraints& constraints) {
  (void)context;
  const float side = 24.0f;
  float width = style_.width > 0.0f ? style_.width : side;
  float height = style_.height > 0.0f ? style_.height : side;
  if (constraints.max_width < kUnbounded) width = std::min(width, constraints.max_width);
  if (constraints.max_height < kUnbounded) height = std::min(height, constraints.max_height);
  measured_ = math::Size{width, height};
}

void ThemePicker::arrange(const RenderContext& context, math::Rect rect) {
  Element::arrange(context, rect);
}

void ThemePicker::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  flush_dismiss();
  if (bounds_.is_empty()) return;
  const Palette& colors = context.theme.colors();
  const Metrics& metrics = context.theme.metrics();
  const float radius = style_.radius > 0.0f ? style_.radius : metrics.radius_sm;

  canvas.fill_rect(bounds_, raster::Paint::solid(open_ || focused_ ? colors.surface_alt
                                                                   : colors.surface),
                   radius);
  const float icon_size = 16.0f;
  const math::Rect icon_box{bounds_.x + (bounds_.width - icon_size) * 0.5f,
                            bounds_.y + (bounds_.height - icon_size) * 0.5f, icon_size,
                            icon_size};
  Icon::draw(canvas, "brush", icon_box, open_ ? colors.primary : colors.text_muted);
  if (focused_) paint_focus_ring(context, canvas, bounds_, radius);
}

auto ThemePicker::on_event(const RenderContext& context, Event& event) -> bool {
  (void)context;
  if (!enabled_) return false;
  switch (event.kind) {
    case EventKind::HoverIn:
    case EventKind::HoverOut:
      mark_dirty();
      return false;
    case EventKind::MouseDown:
    case EventKind::MouseUp:
    case EventKind::Click:
    case EventKind::DoubleClick:
    case EventKind::TripleClick:
      if (open_) close();
      else (void)open();
      return true;
    case EventKind::KeyDown: {
      const std::string& key = event.key;
      if (key == "Enter" || key == " " || key == "Space") {
        if (open_) close();
        else (void)open();
        return true;
      }
      if (key == "Escape" && open_) {
        close();
        return true;
      }
      return false;
    }
    default: return false;
  }
}
void ThemePicker::activate() {
  if (open_) close();
  else (void)open();
}

auto ThemePicker::semantics_text() const -> std::string { return "主题"; }

auto ThemePicker::semantics_value() const -> std::string {
  return std::string(builtin_theme_display_name(current_));
}

auto ThemePicker::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "value") return current_;
  if (name == "label" || name == "text") {
    return std::string(builtin_theme_display_name(current_));
  }
  if (name == "options") {
    std::string joined;
    for (const auto& theme_name : names_) {
      if (!joined.empty()) joined.push_back('|');
      joined.append(theme_name);
    }
    return joined;
  }
  if (name == "open") return std::string(open_ ? "true" : "false");
  return Element::get_property(name);
}

auto ThemePicker::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "value" || name == "label" || name == "text") {
    set_current(value);
    return true;
  }
  if (name == "open") {
    const auto parsed = st::parse_bool(value);
    if (!parsed.has_value()) return false;
    if (*parsed) return open();
    close();
    return true;
  }
  return Element::set_property(name, value);
}

auto ThemePicker::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"value", "label", "text", "options", "open"});
}

auto ThemePicker::invoke_action(std::string_view action, std::string_view argument)
    -> bool {
  if (action == "change") {
    for (const auto& theme_name : names_) {
      if (theme_name == argument) {
        handle_pick(argument);
        return true;
      }
    }
    return false;
  }
  if (action == "open") return open();
  if (action == "close") {
    close();
    return true;
  }
  if (action == "toggle") {
    if (open_) close();
    else return open();
    return true;
  }
  return Element::invoke_action(action, argument);
}

}  // namespace st::ui

// ── 组件登记（`st/ui/core/component_registry.hpp`）────────────────────────
//
// 一行一个组件，展开后包含**静态登记**（本 .o 进产物即在 main 前完成注册）
// 与**导入锚点**（`import_components<T>()` 取它的地址，把本 .o 拉进产物）。
// 所以：真的用到组件 → 自动注册；要按名字建 → 另调 import。
ST_UI_COMPONENT_IMPL(::st::ui::ThemePicker);
