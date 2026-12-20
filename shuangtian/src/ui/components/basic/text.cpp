/// `Text` 的实现（从 `basic.cpp` 聚合文件拆出，2026-12-20）。

#include "st/ui/components/basic/text.hpp"

#include <algorithm>
#include <format>
#include <functional>
#include <optional>
#include <string>

#include "st/core/print.hpp"
#include "st/core/string.hpp"
#include "st/core/log.hpp"
#include "st/raster/paint.hpp"
#include "st/math/path.hpp"
#include "../components_internal.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/graphics/icon.hpp"
#include "st/ui/text/line_layout.hpp"
#include "st/ui/text/text_port.hpp"

namespace st::ui {

using components_internal::text_port_of;
using components_internal::paint_focus_ring;

namespace {

/// 选区哨兵（`Text` 用，见 `select_all` / `selected_text`）：
/// `kLineEnd` = “本行取到行尾”；`kLastLine` = “末行”（实际行数由排版缓存给）。
/// 为什么用哨兵而不是“当场算行数”：行数只能在有渲染上下文时（折行）才知道，
/// 而 `selected_text()` 是 const 无上下文接口。
constexpr std::size_t kLineEnd = std::numeric_limits<std::size_t>::max();
constexpr std::size_t kLastLine = std::numeric_limits<std::size_t>::max() / 2U;

}  // namespace

Text::Text(std::string content) : content_(std::move(content)) {}

void Text::set_content(std::string content) {
  if (content_ == content) return;
  // **宽度已定的单行文本，内容变化不需要重排**（2026-12-04）。
  //
  // 单行 `measure` 的结果是 `{min(width, max_width), line_height}`——
  // **高度恒为行高（只取决字号）**。所以只要宽度已经定下（`style().width` 非 `kAuto`），
  // 内容变长变短都不会改变本元素的尺寸 ⇒ 兄弟不会被挑动 ⇒ 不必冒泡重排。
  //
  // 而 `mark_layout_dirty()` 的基类实现会**一路冒泡到根**，而 `UiRoot::layout()`
  // 一旦跑就**必然整帧**（见 `Element::mark_layout_dirty` 的说明）。
  // 实测：gbcode 状态栏（固定宽 320）文案一变就整帧；修后 **0.3ms 局部帧**，
  // 损坏区就是 `(206,698,321,16)` 那一小条。
  //
  // 宽度不定（`kAuto`）或多行时**仍然冒泡**：前者宽度会变、后者折行会改变高度，
  // 两者都会挑动兄弟。回归：`damage_layout_change_falls_back_to_full_frame`
  // 用的正是“宽度不定 + 文本变长”，必须继续回落到整帧。
  const bool size_can_change = multiline_ || style_.width == kAuto;
  content_ = std::move(content);
  if (size_can_change) {
    mark_layout_dirty();
    return;
  }
  // 尺寸不会变：只让本元素重算排版缓存与重绘，不惊动父链。
  layout_cache_content_.clear();   // 强制下次 `measure` / 绘制重算折行缓存
  layout_dirty_ = true;
  mark_dirty();
}

void Text::set_multiline(bool multiline) {
  if (multiline_ == multiline) return;
  multiline_ = multiline;
  mark_layout_dirty();
}

void Text::set_max_lines(std::size_t lines) {
  max_lines_ = lines;
  mark_layout_dirty();
}

void Text::set_tone(Tone tone) {
  // 幂等写入：声明式重组每次都会重新 `set_tone` 一遍，值没变不该标脏
  //（否则每个静态文字都上报一块损坏区，见 `Button::set_label` 处的实测说明）。
  if (tone_ == tone) return;
  tone_ = tone;
  mark_dirty();
  // `apply_theme` 用 `tone_color(theme, tone_)` 算正文色（除非有 text_tone 覆盖）。
  request_theme_refresh();
}

void Text::set_font_size(float size) {
  font_size_override_ = size;
  mark_layout_dirty();
  // 字号是 `apply_theme` 的三段式判据之一（显式像素 > 语义档位 > 主题正文）。
  request_theme_refresh();
}

void Text::set_scale(Scale scale) {
  if (scale_ == scale) return;
  scale_ = scale;
  mark_layout_dirty();
  request_theme_refresh();   // 语义档位 → 字号由 `apply_theme` 查 `Metrics`
}

auto Text::font_size_for_scale(const Metrics& metrics, Scale scale) -> float {
  switch (scale) {
    case Scale::Override: return 0.0f;  // 调用方自己定（见 `apply_theme`）
    case Scale::Xs2: return metrics.font_2xs;
    case Scale::Xs: return metrics.font_xs;
    case Scale::Sm: return metrics.font_sm;
    case Scale::Base: return metrics.font_base;
    case Scale::Lg: return metrics.font_lg;
    case Scale::Xl: return metrics.font_xl;
  }
  return metrics.font_base;
}

void Text::set_weight(FontWeight weight) {
  weight_ = weight;
  mark_dirty();
  request_theme_refresh();
}

void Text::apply_theme(const Theme& theme) {
  style_.color = text_tone_override().has_value() ? tone_color(theme, *text_tone_override())
                                                  : tone_color(theme, tone_);
  // 优先级：显式像素 > 语义档位 > 主题正文。
  // 显式优先是为了不破坏 `set_font_size` 的旧契约（既有调用方一大片）。
  if (font_size_override_ > 0.0f) {
    style_.font_size = font_size_override_;
  } else if (scale_ != Scale::Override) {
    style_.font_size = font_size_for_scale(theme.metrics(), scale_);
  } else {
    style_.font_size = theme.metrics().font_base;
  }
  style_.font_weight = weight_;
  style_.background = math::Color{0, 0, 0, 0};
  // 显式排版覆盖（DSL `BoxProps::color/hex_color/size/weight`）**最后**回放——
  // 放末尾就不必逐个字段去问“这个是不是被显式设过”
  apply_text_overrides();
}

void Text::measure(const RenderContext& context, const Constraints& constraints) {
  const TextPort& port = text_port_of(context);
  const float size = style_.font_size;
  const float line_height = port.line_height(size);
  if (multiline_) {
    const float available = constraints.max_width < kUnbounded ? constraints.max_width : 480.0f;
    // **折行结果按 (内容, 宽度, 字号) 缓存**：三者不变就复用。
    //
    // 为何必要：`measure` 在每帧的 `layout()` 里都会跑，而全量 `wrap` 是 O(长度)；
    // 把整份日志交给多行 `Text` 时，单是这一步就吃满了帧预算
    // （实测见 hpp 里 `display_line_widths_` 的说明）。
    if (layout_cache_content_ != content_ || layout_cache_width_ != available ||
        layout_cache_font_size_ != size || layout_cache_port_ != context.text) {
      std::vector<std::string> lines =
          max_lines_ > 0
              ? port.wrap_limited(content_, size, available, max_lines_)
              : std::vector<std::string>{};
      if (max_lines_ == 0) {
        for (const auto& line : port.wrap(content_, size, available)) {
          lines.emplace_back(line);
        }
      }
      display_lines_ = std::move(lines);
      display_line_widths_.assign(display_lines_.size(), 0.0F);
      layout_cache_content_ = content_;
      layout_cache_width_ = available;
      layout_cache_font_size_ = size;
      layout_cache_port_ = context.text;
    }
    // 行宽逐行缓存：只在对应的行还没量过时量（字符串可能因折行缓存复用而保留）。
    if (display_line_widths_.size() != display_lines_.size()) {
      display_line_widths_.assign(display_lines_.size(), 0.0F);
    }
    float widest = 0.0f;
    for (std::size_t index = 0; index < display_lines_.size(); ++index) {
      if (display_line_widths_[index] <= 0.0F) {
        display_line_widths_[index] = port.measure_width(display_lines_[index], size);
      }
      widest = std::max(widest, display_line_widths_[index]);
    }
    measured_ = math::Size{std::min(widest, available),
                           line_height *
                               static_cast<float>(display_lines_.empty() ? 1 : display_lines_.size())};
    return;
  }
  const float width = port.measure_width(content_, size);
  display_lines_.assign(1U, content_);
  display_line_widths_.assign(1U, width);
  measured_ = math::Size{std::min(width, constraints.max_width), line_height};
}

void Text::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (content_.empty()) return;
  const TextPort& port = text_port_of(context);
  const float size = style_.font_size;
  if (!multiline_) {
    // 单行：选区高亮画在文本下（复用同一份 `offset_to_x`，不会与字形错位）。
    if (selectable_ && has_selection()) {
      const float x0 = offset_to_x(context, 0U, select_begin_offset_);
      const float x1 = offset_to_x(context, 0U, select_end_offset_);
      // 垂直范围走**框架原语** `layout_line` 的 `glyph_top/glyph_height`
      //（字形墨迹带——高亮/光标专用；不要用行带 `ink_top/ink_height`，
      // 那是行背景口径，行距大时会让高亮多出一截）。
      // 旧实现写 `descent − ascent`：两者都是**正数**，相减恒为负，
      // 被 `max(..., size*0.6)` 兜住 ⇒ 高亮高永远是个固定值、与字体无关。
      const LineGeometry geom =
          layout_line(port, kInkReferenceSample, size, bounds_.height, text::FontRole::Proportional);
      canvas.fill_rect(math::Rect{std::min(x0, x1), bounds_.y + geom.glyph_top,
                                  std::max(x1 - x0, 1.0f), geom.glyph_height},
                       raster::Paint::solid(context.theme.colors().selection));
    }
    paint_text(context, canvas, content_, bounds_);
    return;
  }
  const float available = bounds_.width;
  // **复用排版缓存**（`measure` 已经算过——同一帧里它先跑），不再每帧重折行。
  // 仅当缓存与当前 (内容, 宽度, 字号) 不符时才现场重算（如从未走过 layout 的直绘路径）。
  if (layout_cache_content_ != content_ || layout_cache_width_ != available ||
      layout_cache_font_size_ != size || layout_cache_port_ != context.text ||
      display_line_widths_.size() != display_lines_.size()) {
    std::vector<std::string> lines;
    if (max_lines_ > 0) {
      lines = port.wrap_limited(content_, size, available, max_lines_);
    } else {
      for (const auto& line : port.wrap(content_, size, available)) lines.emplace_back(line);
    }
    display_lines_ = std::move(lines);
    display_line_widths_.assign(display_lines_.size(), 0.0F);
    layout_cache_content_ = content_;
    layout_cache_width_ = available;
    layout_cache_font_size_ = size;
    layout_cache_port_ = context.text;
  }
  const std::vector<std::string>& lines = display_lines_;
  const float line_height = port.line_height(size);

  // **逐行视口剔除**：只画落在裁剪区内的行。
  //
  // 为何必须（2026-10-14，实测）：旧实现对**全部行**做 `measure_width` + `draw`，
  // 完全不看视口——把整份日志交给一个多行 `Text`（`Terminal` 行模式正是如此）
  // 时，每帧成本直接等于内容长度：稳态帧 500 行 47 ms / 2000 行 705 ms /
  // 20000 行 3299 ms（`tools/ui_big_editors_bench.cpp`）。
  //
  // 几何与 `Element::paint`/`Tree` 同一口径（同一份 `clip_rect()` + `device_scale`
  // 折算）；竖直方向不需要保险外扩（行只画字形，不投阴影/发光）。
  const math::IntRect clip_physical = canvas.clip_rect();
  const float scale = canvas.device_scale();
  const float inv = scale > 0.0f ? 1.0f / scale : 1.0f;
  const float clip_top = static_cast<float>(clip_physical.y) * inv;
  const float clip_bottom = static_cast<float>(clip_physical.y + clip_physical.height) * inv;
  const float local_top = clip_top - bounds_.y;
  const float local_bottom = clip_bottom - bounds_.y;

  std::size_t first_row = 0;
  std::size_t last_row = lines.size();
  if (line_height > 0.0f && clip_bottom > clip_top) {
    if (local_bottom <= 0.0f || local_top >= static_cast<float>(lines.size()) * line_height) {
      return;  // 整块文本都在视口之外：一行也不画
    }
    first_row = static_cast<std::size_t>(std::floor(std::max(0.0F, local_top) / line_height));
    // 上界宽出一行：避免“裁剪区底边正落在行中”时漏画下半截。
    last_row = std::min(
        lines.size(),
        static_cast<std::size_t>(std::ceil(std::max(0.0F, local_bottom) / line_height)) + 1U);
  }

  float y = bounds_.y + static_cast<float>(first_row) * line_height;
  for (std::size_t row = first_row; row < last_row && row < lines.size(); ++row) {
    const auto& line = lines[row];
    // 行宽用缓存（`measure` 已量过）——不再每行现量。
    const float width = row < display_line_widths_.size() && display_line_widths_[row] > 0.0F
                            ? display_line_widths_[row]
                            : port.measure_width(line, size);
    float x = bounds_.x;
    if (style_.text_align == TextAlign::Center) {
      x = bounds_.x + (bounds_.width - width) * 0.5f;
    } else if (style_.text_align == TextAlign::End) {
      x = bounds_.right() - width;
    }
    // 选区高亮（本行内的选中区间），画在字形之下。
    if (selectable_ && has_selection() && row >= select_begin_line_ && row <= select_end_line_) {
      const std::size_t from = row == select_begin_line_ ? select_begin_offset_ : 0U;
      const std::size_t to = row == select_end_line_ ? select_end_offset_ : line.size();
      if (to > from) {
        const float head = x + port.measure_width(std::string_view(line).substr(0, std::min(from, line.size())), size);
        const float tail = x + port.measure_width(std::string_view(line).substr(0, std::min(to, line.size())), size);
        // 垂直同理走框架原语（行内 `y` 是本行行顶）。
        const LineGeometry geom = layout_line(port, kInkReferenceSample, size, line_height,
                                              text::FontRole::Proportional);
        canvas.fill_rect(math::Rect{head, y + geom.glyph_top, std::max(tail - head, 1.0f),
                                    geom.glyph_height},
                         raster::Paint::solid(context.theme.colors().selection));
      }
    }
    // **字重必须一起传**（与 `Element::paint_text` 同口径）：多行分支漏传会让
    // 段落/多行文本的粗体**静默退回 Regular**——实测踩到过。
    const float physical = size * canvas.device_scale();
    const bool real_bold = prefers_real_bold(style_.font_weight) && port.has_real_bold();
    const float embolden = real_bold ? 0.0f : embolden_radius(physical, style_.font_weight);
    port.draw(canvas, line, math::Point{x, y}, size, style_.color,
              text::FontRole::Proportional, embolden, real_bold);
    y += line_height;
  }
}

// —— 选区（2026-10-14）——

auto Text::rendered_lines(const RenderContext& context) const -> std::vector<RenderedLine> {
  const TextPort& port = text_port_of(context);
  const float size = style_.font_size;
  const float line_height = port.line_height(size);
  std::vector<std::string> texts;
  if (!multiline_) {
    texts.push_back(content_);
  } else if (max_lines_ > 0) {
    texts = port.wrap_limited(content_, size, bounds_.width, max_lines_);
  } else {
    for (const auto& line : port.wrap(content_, size, bounds_.width)) {
      texts.emplace_back(line);
    }
  }
  std::vector<RenderedLine> out;
  out.reserve(texts.size());
  float y = bounds_.y;
  for (auto& text : texts) {
    RenderedLine entry;
    entry.width = port.measure_width(text, size);
    entry.x = bounds_.x;
    if (style_.text_align == TextAlign::Center) {
      entry.x = bounds_.x + (bounds_.width - entry.width) * 0.5f;
    } else if (style_.text_align == TextAlign::End) {
      entry.x = bounds_.right() - entry.width;
    }
    entry.y = y;
    entry.text = std::move(text);
    out.push_back(std::move(entry));
    y += line_height;
  }
  // 缓存显示行文本（`selected_text()` 用它——见该函数说明）。
  // `paint_content` 是 const，故用 `mutable` 成员。
  display_lines_.clear();
  display_lines_.reserve(out.size());
  for (const RenderedLine& entry : out) display_lines_.push_back(entry.text);
  return out;
}

auto Text::offset_to_x(const RenderContext& context, std::size_t line,
                       std::size_t offset) const -> float {
  const TextPort& port = text_port_of(context);
  const float size = style_.font_size;
  const std::vector<RenderedLine> lines = rendered_lines(context);
  if (lines.empty()) return bounds_.x;
  const std::size_t row = std::min(line, lines.size() - 1U);
  const RenderedLine& entry = lines[row];
  const std::size_t bounded = std::min(offset, entry.text.size());
  return entry.x + port.measure_width(std::string_view(entry.text).substr(0, bounded), size);
}

auto Text::caret_at(const RenderContext& context, math::Point point) const
    -> std::pair<std::size_t, std::size_t> {
  const TextPort& port = text_port_of(context);
  const float size = style_.font_size;
  const std::vector<RenderedLine> lines = rendered_lines(context);
  if (lines.empty()) return {0U, 0U};
  const float line_height = port.line_height(size);
  // 行：按 y 算（line_height > 0 时）。
  std::size_t row = 0;
  if (line_height > 0.0f) {
    const float raw = std::floor((point.y - bounds_.y) / line_height);
    row = std::min(static_cast<std::size_t>(std::max(raw, 0.0f)), lines.size() - 1U);
  }
  const RenderedLine& entry = lines[row];
  // 行内：逐码点累加，取最接近的字符边界（与 `MarkdownView` 同一策略）。
  float pen = entry.x;
  const std::size_t count = st::utf8_length(entry.text);
  std::size_t best = 0U;
  for (std::size_t i = 0; i <= count; ++i) {
    if (i == count) { best = count; break; }
    const std::string_view one = st::utf8_slice(entry.text, i, 1);
    const float advance = port.measure_width(one, size);
    if (point.x < pen + advance * 0.5f) { best = i; break; }
    pen += advance;
  }
  return {row, st::utf8_offset(entry.text, best)};
}

auto Text::selected_text() const -> std::string {
  if (!selectable_ || select_begin_line_ == std::string::npos) return {};
  // 用**上次排版缓存**的显示行（`measure`/`paint_content` 时写入）：
  // `selected_text()` 是 const 无上下文接口，无上下文就无从折行。
  // 这也保证了“选中的字符”与“屏幕上看到的字”是同一份（若现场重折行，
  // 窗口尺寸一变就会选出别处的字）。
  if (display_lines_.empty()) return {};
  const std::size_t last = display_lines_.size() - 1U;
  const std::size_t from_line = std::min(select_begin_line_, last);
  const std::size_t to_line = std::min(select_end_line_, last);
  std::string out;
  for (std::size_t row = from_line; row <= to_line; ++row) {
    if (row > from_line) out += '\n';
    const std::string& text = display_lines_[row];
    const std::size_t from = row == from_line ? std::min(select_begin_offset_, text.size()) : 0U;
    // ⚠ 末端的偏移**只在末行生效**；其余行取整行。
    // 别写成 `min(select_end_offset_, text.size())`——`select_all()` 把末偏移
    // 置 0（表示“到行尾”），那样会选中空串（实测：全选拷出来是空的）。
    const std::size_t to =
        row == to_line ? (select_end_offset_ == kLineEnd ? text.size()
                                                         : std::min(select_end_offset_, text.size()))
                       : text.size();
    if (to > from) out += text.substr(from, to - from);
  }
  return out;
}

auto Text::has_selection() const -> bool {
  if (!selectable_ || select_begin_line_ == std::string::npos) return false;
  return select_end_line_ > select_begin_line_ || select_end_offset_ > select_begin_offset_;
}

void Text::clear_selection() noexcept {
  select_begin_line_ = std::string::npos;
  select_begin_offset_ = 0U;
  select_end_line_ = 0U;
  select_end_offset_ = 0U;
  selecting_ = false;
}

void Text::select_all() {
  if (!selectable_) return;
  // 全选 = 首行首字 .. 末行末字。
  // 行数需渲染上下文，故末行用一个**哨兵**，由 `selected_text()`/绘制按实际
  // 行数夹取；末偏移用 `kLineEnd`（= “取整行”）。
  select_begin_line_ = 0U;
  select_begin_offset_ = 0U;
  select_end_line_ = kLastLine;
  select_end_offset_ = kLineEnd;
  mark_dirty();
}

void Text::set_selectable(bool selectable) {
  if (selectable == selectable_) return;
  selectable_ = selectable;
  if (!selectable_) clear_selection();
  // 可选中 ⇒ **可聚焦**：`Ctrl+A`/`Ctrl+C` 是键盘事件，而键盘事件先走焦点链；
  // 不可聚焦的元素永远收不到（实测：只设开关不加焦点时 Ctrl+A 完全无反应，
  // 看起来就像“这个功能没做”）。与基类 `set_text_selectable` 同一约定。
  if (selectable) set_focusable(true);
  mark_dirty();
}

// —— Heading ——

auto Text::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "text" || name == "content") return content_;
  if (name == "multiline") return multiline_ ? "true" : "false";
  // 字号：与 `set_property` 对称（不报出去就改不了——`apply_properties` 的判据
  // 是“名字在元素自己声明的清单里”）。
  // ## 读的是"生效值"，但要考虑尚未经过 `apply_theme` 的显式设置
  //
  // `set_font_size` 写 `font_size_override_`，而 `style_.font_size` 只在
  // `apply_theme()` 里从它同步。于是"刚设完就读"会读到旧值——实测：
  // `set_property("font_size","18")` 返回 true，但 `get_property` 仍是 14。
  //
  // 这是一类真实的"改了没生效"缺陷（属性面往返断裂）。所以读的时候
  // 优先用 override（它是作者显式设定的那个值）。
  if (name == "font_size") {
    const float effective = font_size_override_ > 0.0f ? font_size_override_ : style_.font_size;
    return std::format("{}", effective);
  }
  if (name == "selectable") return selectable_ ? "true" : "false";
  if (name == "selection") return selected_text();
  if (name == "tone") return std::string(components_internal::tone_name(tone_));
  return Element::get_property(name);
}

auto Text::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "text" || name == "content") {
    set_content(std::string(value));
    return true;
  }
  if (name == "tone") {
    // 语义色（跟主题走）：XML/JS 里 `tone="primary"` 与硬编码 `text_color="#25.."`
    // 的区别在切主题时就显现——后者会在暗色主题上错层。
    const auto parsed = components_internal::tone_from_name(value);
    if (!parsed.has_value()) return false;
    set_tone(*parsed);
    return true;
  }
  if (name == "multiline") {
    set_multiline(value == "true" || value == "1");
    return true;
  }
  if (name == "font_size") {
    // 字号：接受 `18` / `18px`（属性面是文本，单位由调用方决定）。
    // 旧名 `size` 仍接受（兼容期），但新写法是 `font_size`。
    const std::string text(value);
    char* end = nullptr;
    const double parsed = std::strtod(text.c_str(), &end);
    if (end == text.c_str()) return false;
    set_font_size(static_cast<float>(parsed));
    return true;
  }
  if (name == "selectable") {
    set_selectable(value == "true" || value == "1");
    return true;
  }
  return Element::set_property(name, value);
}

auto Text::property_names() const -> std::vector<std::string_view> {
  // `size` 是字号（与 `Button` 的尺寸档位**同名不同义**——各自解释，见 `xml_ui.cpp`
  // 里 `normalize_property` 的说明）。
  // `selectable` 可读写（自动化/声明式都靠它开启选区）。
  return Element::with_universal({"text", "content", "multiline", "font_size", "selectable", "tone"});
}

auto Text::property_schema() const -> std::span<const PropertyDesc> {
  static constexpr std::string_view kTones[] = {"default", "muted",   "faint",  "primary",
                                               "accent",  "success", "warning", "danger",
                                               "on_primary"};
  static constexpr PropertyDesc kDescs[] = {
      {.name = "text", .type = PropertyType::Multiline, .summary = "文本内容（与 content 同义）"},
      {.name = "font_size",
       .type = PropertyType::Number,
       .min_value = 6.0f,
       .max_value = 96.0f,
       .step = 1.0f,
       .summary = "字号（px）"},
      {.name = "tone",
       .type = PropertyType::Choice,
       .summary = "语义色（跟主题走；切主题不串色）",
       .choices = kTones},
      {.name = "multiline", .type = PropertyType::Boolean, .summary = "是否按多行排版"},
      {.name = "selectable", .type = PropertyType::Boolean, .summary = "是否允许选中文本"},
  };
  return kDescs;
}

auto Text::readonly_property_names() const -> std::vector<std::string_view> {
  // `selection` 只读（`get` 能读、`set` 不生效），与其他文本组件同一组名字。
  return Element::with_universal_readonly({"selection"});
}

auto Text::invoke_action(std::string_view action, std::string_view argument) -> bool {
  if (action == "copy") {
    // 有选区 → 拷选区；无选区 → 拷整个 content（兼容旧语义）。
    // 空内容/无宿主不算复制成功（与 CodeEditor 空选区跳过同姿态）。
    if (host() == nullptr) return false;
    const std::string text = has_selection() ? selected_text() : content_;
    if (text.empty()) return false;
    return host()->host_set_clipboard_text(text);
  }
  if (action == "select_all") {
    if (!selectable_) return false;
    select_all();
    return true;
  }
  if (action == "clear_selection") {
    clear_selection();
    mark_dirty();
    return true;
  }
  return Element::invoke_action(action, argument);
}

auto Text::on_event(const RenderContext& context, Event& event) -> bool {
  // 默认（`selectable_ == false`）**不拦截任何事件**：静态标签遍布界面，
  // 抢拖选手势会变成干扰（见 `set_selectable` 的说明）。
  if (!selectable_ || !enabled()) return false;
  switch (event.kind) {
    case EventKind::MouseDown: {
      if (event.button != 1 || !bounds_.contains(event.position)) return false;
      // 点击即拿焦点：不拿的话键盘事件（`Ctrl+A`/`Ctrl+C`）永远到不了这里——
      // 而“鼠标点了一下文字、按 Ctrl+C 却什么都没发生”会被当成功能没做。
      if (auto* h = host(); h != nullptr) (void)h->set_keyboard_focus(this);
      const auto [row, offset] = caret_at(context, event.position);
      selecting_ = true;
      select_begin_line_ = row;
      select_begin_offset_ = offset;
      select_end_line_ = row;
      select_end_offset_ = offset;
      mark_dirty();
      event.handled = true;
      return true;
    }
    case EventKind::MouseMove: {
      if (!selecting_) return false;
      const auto [row, offset] = caret_at(context, event.position);
      // 归一化：保证 begin <= end（拖选方向任意）。
      const bool forward = row > select_begin_line_ ||
                           (row == select_begin_line_ && offset >= select_begin_offset_);
      select_end_line_ = row;
      select_end_offset_ = offset;
      if (!forward) {
        std::swap(select_begin_line_, select_end_line_);
        std::swap(select_begin_offset_, select_end_offset_);
      }
      mark_dirty();
      event.handled = true;
      return true;
    }
    case EventKind::MouseUp:
      selecting_ = false;
      return true;
    case EventKind::KeyDown: {
      const bool ctrl = event.ctrl || event.meta;
      if (ctrl && (event.key == "a" || event.key == "A")) {
        select_all();
        event.handled = true;
        return true;
      }
      if (ctrl && (event.key == "c" || event.key == "C")) {
        return invoke_action("copy", {});
      }
      if (event.key == "Escape" && has_selection()) {
        clear_selection();
        mark_dirty();
        event.handled = true;
        return true;
      }
      return false;
    }
    default: return false;
  }
}

}  // namespace st::ui

ST_UI_COMPONENT_IMPL(::st::ui::Text);
