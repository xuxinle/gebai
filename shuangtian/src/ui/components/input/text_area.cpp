/// `TextArea` 的实现（从 `input.cpp` 聚合文件拆出，2026-12-20）。

#include "st/ui/components/input/text_area.hpp"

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
#include "st/ui/graphics/icon.hpp"
#include "st/ui/core/wheel.hpp"
#include "../components_internal.hpp"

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
      // **自身滚不动时把滚轮让给外层容器**（`st/ui/core/wheel.hpp` 的约定：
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

ST_UI_COMPONENT_IMPL(::st::ui::TextArea);
