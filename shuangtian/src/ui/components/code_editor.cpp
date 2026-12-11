#include "st/ui/components/code_editor.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "st/core/string.hpp"
#include "st/core/fs.hpp"
#include <chrono>

#include "st/core/log.hpp"
#include "st/core/time.hpp"
#include "st/raster/paint.hpp"
#include "st/ui/line_layout.hpp"
#include "st/ui/text_port.hpp"
#include "st/ui/theme.hpp"

#include "components_internal.hpp"

namespace st::ui {

using components_internal::text_port_of;

namespace {

// —— 词法重扫的单帧时间预算（**值放 .cpp 不放头**，L22 口径）——
//
// 为何需要它（2026-12-04 实测）：固定 48 行/帧对 40000 行文件要 **833 帧**
//（~14 秒）才上完色，而 UI 线程在这些帧里一直在扫——等于把"一次卡顿"
// 换成了"持续卡顿"。改成时间预算后：
// · 1000 行文件：一两帧就完（全量词法实测 32ms）；
// · 40000 行文件（全量 1195ms）：约 0.3 秒内上齐，而**单帧最多占 8ms**。
//
// 这是框架设计原则的直接应用：**数据可以慢慢算，但每帧要给渲染留够时间**。
// 未上色的行按纯文本画（完全可读），颜色随后补上。
constexpr double kHighlightBudgetMs = 8.0;

[[nodiscard]] auto highlight_budget_ms() -> double {
  return CodeEditor::highlight_budget_override_ms_ > 0.0
             ? CodeEditor::highlight_budget_override_ms_
             : kHighlightBudgetMs;
}

// `utf8_prev` / `utf8_next` 现由骨架层提供（`st/core/string.hpp`）：与本文件原副本逐值等价，
// 收敛后与 `Input`/`TextArea` 共用同一份语义（旧 `Input` 副本在文末光标下有缺陷）。

[[nodiscard]] auto is_word_char(char raw) noexcept -> bool {
  return (raw >= 'a' && raw <= 'z') || (raw >= 'A' && raw <= 'Z') || (raw >= '0' && raw <= '9') ||
         raw == '_' || static_cast<unsigned char>(raw) >= 0x80U;
}

/// 自动配对：左/右半边对应表（`\0` = 不参与配对）。
/// 括号与三种引号共用一处，`insert_with_pairs` 与「空对一起删」两个调用点靠它保持一致。
[[nodiscard]] auto mate_of(char raw) noexcept -> char {
  switch (raw) {
    case '(': return ')';
    case '[': return ']';
    case '{': return '}';
    case '"': return '"';
    case '\'': return '\'';
    case '`': return '`';
    default: return '\0';
  }
}

[[nodiscard]] auto is_pair_open(char raw) noexcept -> bool { return mate_of(raw) != '\0'; }

[[nodiscard]] auto is_pair_close(char raw) noexcept -> bool {
  return raw == ')' || raw == ']' || raw == '}' || raw == '"' || raw == '\'' || raw == '`';
}

/// 编辑器内部剪贴板（**进程级单例**）。
///
/// 为什么不是系统剪贴板：无头模式没有系统剪贴板（服务器无 X/Wayland），而编辑器必须具备可用的
/// 复制/粘贴语义。进程内剪贴板在无头与有窗口下行为**完全一致**，也能被控制通道
/// 的 `invoke(copy/cut/paste)` 驱动（智能体可据此搬运文本）。
///
/// 为什么集中在这一个函数里：**多个编辑器实例（多个窗口/多个 `CodeEditor`）共享同一份剪贴板**
/// ——这是刻意的（同一应用内“复制到另一处粘贴”应当可用），但它意味着状态是进程级的。
/// 集中成单一访问点后，将来要改成“每窗口一份”只需改这里一处，而不必去追 20 多个调用点。
///
/// 注：仅保留“最近一次的复制文本”，本身不涉及跨线程并发（UI 操作都在主线程上）。
/// lint-allow: L8 进程级剪贴板是刻意的跨实例共享语义，访问点收敛在此函数
std::string& editor_clipboard() {
  static std::string clipboard;
  return clipboard;
}

// 剪贴板双轨的成员辅助（copy_selection_to_clipboard / paste_text_from_clipboard）
// 声明在 hpp（它们要用 selected_text()/host()，必须是成员）。

/// 行号栏左右内边距——**值定义在 `CodeEditor` 头文件**（内联几何要用它）。
/// 这里只保留内部名字的别名，避免两处各自写一个常量。
inline constexpr float kGutterPadding{CodeEditor::kGutterPadding};
/// 行尾注解与正文之间的间隔（见 `LineDecoration::end_text`）。
inline constexpr float kEndAnnotationGap{16.0f};
/// 行尾注解与视口右缘的保留（它不该贴死在边上）。
inline constexpr float kEndAnnotationRightPad{12.0f};
inline constexpr float kTopPadding{6.0f};
inline constexpr float kBottomPadding{6.0f};
inline constexpr float kCursorWidth{1.6f};
/// 滚动条粗——定义在 `CodeEditor` 头文件（内联几何要用它）。
inline constexpr float kScrollBarWidth{CodeEditor::kScrollBarWidth};
inline constexpr std::int64_t kCoalesceWindowMs{600};
inline constexpr std::size_t kMaxUndoDepth{256};

/// 诊断严重级别 → 颜色。
///
/// 取主题的 `danger` / `warning` / `primary` / `text_muted`：
/// 诊断色必须与主题同源（写死红黄蓝在浅色主题上会刺眼、在暗色上会发灰）。
[[nodiscard]] auto diagnostic_color(const Theme& theme, CodeEditor::DiagnosticSeverity severity,
                                    const Palette& colors) noexcept -> math::Color {
  switch (severity) {
    case CodeEditor::DiagnosticSeverity::Error: return theme.colors().danger;
    case CodeEditor::DiagnosticSeverity::Warning: return theme.colors().warning;
    case CodeEditor::DiagnosticSeverity::Information: return colors.primary;
    case CodeEditor::DiagnosticSeverity::Hint: return colors.text_muted;
  }
  return theme.colors().danger;
}

/// 令牌类别 → 语法色板取色。
///
/// `bracket_level`：括号的嵌套深度（`0` = 不是括号）。非 0 时**优先于**
/// `TokenKind` 取色——否则 `punctuation` 会把所有括号压成同一个颜色，
/// 多层次嵌套就完全看不出结构。
[[nodiscard]] auto token_color(const SyntaxPalette& palette, text::TokenKind kind,
                               std::uint8_t bracket_level = 0) noexcept -> math::Color {
  if (bracket_level > 0) return st::ui::bracket_level(palette, bracket_level);
  switch (kind) {
    case text::TokenKind::Plain: return palette.plain;
    case text::TokenKind::Keyword: return palette.keyword;
    case text::TokenKind::Type: return palette.type;
    case text::TokenKind::String: return palette.string;
    case text::TokenKind::Number: return palette.number;
    case text::TokenKind::Comment: return palette.comment;
    case text::TokenKind::Function: return palette.function;
    case text::TokenKind::Operator: return palette.operator_;
    case text::TokenKind::Punctuation: return palette.punctuation;
    case text::TokenKind::Preprocessor: return palette.preprocessor;
    case text::TokenKind::Builtin: return palette.builtin;
    case text::TokenKind::Attribute: return palette.attribute;
    case text::TokenKind::Key: return palette.key;
    case text::TokenKind::Tag: return palette.tag;
    case text::TokenKind::Inserted: return palette.inserted;
    case text::TokenKind::Deleted: return palette.deleted;
    // monarch 引擎带来的三类。不新增色板字段（主题的色位是一套要维护的契约），
    // 按 VSCode 的实际观感归并：正则字面量同字符串、变量名同内建、元信息同预处理器。
    case text::TokenKind::Regexp: return palette.string;
    case text::TokenKind::Variable: return palette.builtin;
    case text::TokenKind::Meta: return palette.preprocessor;
    // 语言自指关键字（`this`/`self`）：单开一档色位（VSCode 的 `variable.language.this`）。
    // 主题没给（alpha=0）时退回 `builtin`——旧主题文件不写这个键，不能因此变色。
    case text::TokenKind::Self:
      return palette.self.a > 0U ? palette.self : palette.builtin;
  }
  return palette.plain;
}

}  // namespace

// ————————————————————————————————————————————————————————————————————————————
// 构造与外观
// ————————————————————————————————————————————————————————————————————————————

CodeEditor::CodeEditor() {
  set_id("code-editor");
  // 编辑器正文 = 可编辑文字 → I-beam。这与 Input 同口径，
  // 但**行号栏（gutter）例外**：那里不可编辑、点了是选中整行，
  // 显示 I-beam 会误导（用户会以为能在行号上打字）。见 `cursor_at`。
  set_cursor(MouseCursor::Text);
  // 文本编辑类默认可聚焦（与 Input/TextArea 同口径）：“先有焦点才能键盘激活、
  // 键盘激活又要求先有焦点”是死循环——鼠标点击的聚焦路径只认 focusable()，
  // 默认 false 会让点击永远聚焦不了编辑器。
  set_focusable(true);
  style_.direction = FlexDirection::Column;
  style_.clip_children = true;
  style_.background = math::Color{0, 0, 0, 0};
}

CodeEditor::~CodeEditor() = default;

void CodeEditor::set_font_scale(float scale) {
  // 夹取到可读区间：0 会让整屏文字消失（且崩溃式难查），过大则一行放不下几个字。
  font_scale_ = std::clamp(scale, 0.5f, 4.0f);
  font_size_px_ = -1.0f;   // 档位与绝对字号互斥
  mark_layout_dirty();
}

void CodeEditor::set_font_size(float size) {
  font_size_px_ = size;
  mark_layout_dirty();
}

void CodeEditor::set_tab_width(int width) {
  tab_width_ = std::clamp(width, 1, 16);
  mark_layout_dirty();
}

void CodeEditor::set_indent_guides(bool value) {
  if (indent_guides_ == value) return;
  indent_guides_ = value;
  mark_dirty();
}

auto CodeEditor::available_languages() -> std::vector<std::string> {
  return text::global_languages().names();
}

void CodeEditor::set_line_decorations(std::vector<LineDecoration> marks) {
  line_marks_ = std::move(marks);
  rebuild_line_mark_index();
  mark_dirty();
}

void CodeEditor::rebuild_line_mark_index() {
  // 按行号建索引（绘制每帧都要查「这一行是什么装饰」，线性查找会在长文档上放大）。
  // 槽里存「装饰下标 + 1」（0 = 无）；同一行多条时**后者胜**（与整体替换的顺序语义一致）。
  const std::size_t rows = line_count() + 2;
  line_mark_index_.assign(rows, 0);
  for (std::size_t index = 0; index < line_marks_.size(); ++index) {
    const std::size_t line = line_marks_[index].line;
    if (line > 0 && line < rows) line_mark_index_[line] = index + 1;
  }
}

void CodeEditor::clear_line_decorations() {
  if (line_marks_.empty() && line_mark_index_.empty()) return;
  line_marks_.clear();
  line_mark_index_.clear();
  mark_dirty();
}

namespace {

/// 滚动位置是否变化（浮点比较按**像素千分之一**夹取：绘制是亚像素的，
/// 严格相等会让「完全相同的两次滚」也触发回调，破坏并列两栏的同步循环）。
[[nodiscard]] auto scroll_changed(float before, float after) noexcept -> bool {
  return std::abs(before - after) > 0.001f;
}

}  // namespace

auto CodeEditor::notify_scroll(float before_x, float before_y) -> void {
  if (!scroll_changed(before_x, scroll_x_) && !scroll_changed(before_y, scroll_y_)) return;
  if (on_scroll) on_scroll(scroll_x_, scroll_y_);
}

auto ThemeSnapshot::of(const Theme& theme) noexcept -> ThemeSnapshot {
  const Palette& colors = theme.colors();
  const SyntaxPalette& syntax = theme.syntax();
  ThemeSnapshot snapshot;
  snapshot.mode = theme.mode();
  snapshot.name = theme.name();
  snapshot.font_base = theme.metrics().font_base;
  snapshot.text = colors.text;
  snapshot.surface_sunken = colors.surface_sunken;
  snapshot.surface_raised = colors.surface_raised;
  snapshot.surface_alt = colors.surface_alt;
  snapshot.syntax_plain = syntax.plain;
  snapshot.syntax_keyword = syntax.keyword;
  snapshot.syntax_string = syntax.string;
  snapshot.syntax_comment = syntax.comment;
  snapshot.syntax_number = syntax.number;
  snapshot.syntax_current_line = syntax.current_line;
  snapshot.syntax_cursor = syntax.cursor;
  return snapshot;
}

void CodeEditor::apply_theme(const Theme& theme) {
  // **主题真的变了才标脏**：声明式宿主每次 `layout()` 都会重走一遍
  // `apply_theme_tree`，无条件 `mark_dirty()` 会让编辑器（占视口 45%+）每帧
  // 报一整块损坏区，与终端的同类标脏合并后恒超 55% 阈值 → 每帧整帧 + 整窗
  // 上屏（WARP 下实测 382% 单核）。
  //
  // ⚠ 判据必须是**内容**而不是指针：`UiRoot::set_theme` 是 `theme_ = std::move(theme)`
  //——同一地址、内容变了。用指针比较会让切主题彻底不生效（实测：字号与
  // 亮/暗切换对编辑器全部无效，因为 `theme_base_font_` 永远停在第一次的值）。
  const ThemeSnapshot snapshot = ThemeSnapshot::of(theme);
  if (applied_theme_.has_value() && *applied_theme_ == snapshot) return;
  applied_theme_ = snapshot;
  // 语法配色在绘制时按 `theme.syntax()` 取（无需缓存到样式），但**基准字号必须在这里落**：
  // 主题是字号缩放（`--st-ui-font-scale` → `Metrics::scale_fonts`）的唯一真值源，
  // 不读它就会与普通文字脱钩（edit 前：本组件硬写绝对像素，缩放全局生效惟它不动）。
  theme_base_font_ = theme.metrics().font_base;
  const float size = font_size();
  if (std::abs(style_.font_size - size) > 0.001f) {
    style_.font_size = size;
    mark_layout_dirty();   // 行高/列宽/滚动极限全部依赖字号
  }
  style_.background = math::Color{0, 0, 0, 0};
  mark_dirty();
}

void CodeEditor::prepare_incremental_after_replace(
    const std::vector<std::pair<std::size_t, std::size_t>>& old_lines,
    const std::vector<std::pair<std::size_t, std::size_t>>& new_lines) {
  // 行宽表从未量过：交给 `max_line_width` 的首次全量（没有可复用的东西）。
  if (line_widths_.empty()) {
    token_full_dirty_ = true;
    return;
  }
  // 行数不变：逐行比区间边界（同一份文本的行边界唯一，边界相等 ⇔ 行内容相等），
  // 第一个不等的行就是重扫/重量的起点——后面的行宽全部复用。
  if (old_lines.size() == new_lines.size() && line_widths_.size() == new_lines.size()) {
    std::size_t changed = new_lines.size();
    for (std::size_t row = 0; row < new_lines.size(); ++row) {
      if (old_lines[row] != new_lines[row]) {
        changed = row;
        break;
      }
    }
    if (changed >= new_lines.size()) {
      // 行边界全同 ⇒ 文本其实没变（调用方已早退）——保守全量，不冒险。
      token_full_dirty_ = true;
      return;
    }
    dirty_from_line_ = changed;
    token_full_dirty_ = false;
    return;
  }
  // 行数变了：用公共前后缀搬行宽表（只让中间段重量），与 `notify_change` 的
  // “插行/删行按位移平移”同一思路。
  std::size_t prefix = 0;
  while (prefix < old_lines.size() && prefix < new_lines.size() &&
         old_lines[prefix] == new_lines[prefix]) {
    ++prefix;
  }
  std::size_t suffix = 0;
  while (suffix < old_lines.size() - prefix && suffix < new_lines.size() - prefix &&
         old_lines[old_lines.size() - 1 - suffix] == new_lines[new_lines.size() - 1 - suffix]) {
    ++suffix;
  }
  std::vector<float> moved(new_lines.size(), -1.0f);
  for (std::size_t row = 0; row < prefix && row < line_widths_.size(); ++row) {
    moved[row] = line_widths_[row];
  }
  for (std::size_t row = 0; row < suffix; ++row) {
    const std::size_t from = old_lines.size() - suffix + row;
    const std::size_t to = new_lines.size() - suffix + row;
    if (from < line_widths_.size() && to < moved.size()) moved[to] = line_widths_[from];
  }
  line_widths_ = std::move(moved);
  widths_line_count_ = new_lines.size();
  line_widths_valid_from_ = 0;
  dirty_from_line_ = prefix;
  token_full_dirty_ = false;
}

void CodeEditor::report_line_damage(std::size_t line) const {
  // 从该行起盖住**若干行**（行号栏重号、后续行可能重排）。
  //
  // ⚠ 不要写成 `row_top + bounds_.height`（那等于整个编辑器）：
  // 一个 984×590 的编辑器占视口 63%，一报就超 `damage_too_large` 的 55% 阈值
  // ——每次敲键都退化成整帧。实际受影响的只是编辑行及其后几行。
  constexpr std::size_t kDamageLines = 6;
  report_line_range_damage(line, line + kDamageLines);
}

void CodeEditor::report_line_range_damage(std::size_t first, std::size_t last) const {
  if (line_height_cache_ <= 0.0f || bounds_.is_empty()) return;
  if (last <= first) return;
  const float height = line_height_cache_;
  // 行区间 → 屏幕 Y（与绘制同源：`bounds_.y + kTopPadding + line*height - scroll_y_`）。
  const float span_top = bounds_.y + kTopPadding + static_cast<float>(first) * height - scroll_y_;
  const float span_bottom = bounds_.y + kTopPadding + static_cast<float>(last) * height - scroll_y_;
  // 夹到元素矩形内（行区间可能远超视口，那是扫描范围不是脏区）。
  const float band_top = std::max(bounds_.y, span_top);
  const float bottom = std::min(bounds_.bottom(), span_bottom);
  if (bottom <= band_top) return;
  record_damage_rect(math::Rect{bounds_.x, band_top, bounds_.width, bottom - band_top});
}

auto CodeEditor::capture_view_state() const -> ViewState {
  ViewState state;
  state.cursor = cursor_;
  state.anchor = anchor_;
  state.scroll_x = scroll_x_;
  state.scroll_y = scroll_y_;
  // 撤销/重做栈**整个带走**：它们的条目本身就含被替换的文本，不存文本就撤不回来
  // （只存光标位置没有意义）。`Snapshot` 是纯值类型，拷贝安全。
  state.undo = undo_stack_;
  state.redo = redo_stack_;
  return state;
}

void CodeEditor::restore_view_state(ViewState state) {
  // **必须在 `set_text` 之后调用**：这里不碰文本，只恢复视图与历史。
  // 若文本不是同一份，光标/滚动会被下面的夹取规则搬到错误的位置
  // ——调用方负责顺序（见头文件 `ViewState` 的说明）。
  cursor_ = std::min(state.cursor, text_.size());
  anchor_ = std::min(state.anchor, text_.size());
  scroll_x_ = state.scroll_x;
  scroll_y_ = state.scroll_y;
  undo_stack_ = std::move(state.undo);
  redo_stack_ = std::move(state.redo);
  // 恢复后要让画面按新状态重画：滚动位置变了，且光标可能跳到视口外。
  mark_scroll_dirty();
  // 光标与滚动都要重新夹取——但 `clamp_scroll` 需要 context（行高/视口高），
  // 本函数在帧首泵里跑，那时行几何还没算。所以只**标记**需要夹取，
  // 由下一帧的绘制路径消费（那里 `rebuild_line_geometry` 已跑过）。
  scroll_needs_clamp_ = true;
}

void CodeEditor::mark_highlight_dirty() {
  spans_dirty_ = true;
  tokens_dirty_ = true;
  // **默认全量**：本函数的调用方无法告诉"改的是哪一行"（换语言/换文件/开关高亮…），
  // 这些都是"全部重算"的语义。**真正的单行编辑走 `notify_change()`**，
  // 那里会在调用本函数**之前**把 `token_full_dirty_` 置假并给出 `dirty_from_line_`。
  //
  // ⚠ 顺序很关键：旧写法先无条件 `token_full_dirty_ = true`，于是哪怕
  // `notify_change` 随后又置假，下面的行宽缓存已经按"全量"清了——
  // 每次键入都重扫全部行（40000 行 / 4MB 实测 → 单帧 1.4 秒）。
  //
  // ⚠ **这里曾有一个"读了旧值当判据"的缺陷（2026-12-04，用户报「切标签后
  // 语法高亮全没了」）**：
  //
  // ```cpp
  // const bool full = token_full_dirty_;    // ← 读的是**进来之前**的值
  // if (full) token_full_dirty_ = true;     // ← 之前是 false 就永远保持 false
  // ```
  //
  // `set_language()` / `set_text()` 进来时 `token_full_dirty_` 通常是 false
  //（上一轮已经扫完并清掉了）⇒ `full` 恒为假 ⇒ 既没置 `token_full_dirty_`、
  // 也只走"只标脏编辑行"的旁路 ⇒ 后续 `rebuild_tokens` 判成**增量**，
  // 只重扫 `dirty_from_byte_` 那一小段，**其余行的 token 保持上一轮的空值**
  // ⇒ 画面全 plain，而属性面 `language=cpp`、`progress` 全满（因为"已扫"计数
  // 是按行推进的，空 token 也计入进度）。
  //
  // 正确语义：**全量入口就是全量**。`notify_change()`（单点编辑）在**本函数返回
  // 之后**再置假来区分——它确实这么做（见那里的 `token_full_dirty_ = false`），
  // 所以这里无条件置真不会误伤编辑路径。
  const bool full = true;
  token_full_dirty_ = true;
  geometry_dirty_ = true;
  // 文本变了 ⇒ 行宽缓存要失效。
  //
  // **只标脏编辑行**（与 `notify_change` 同一口径）：单点编辑只改一行，
  // 整表重建是 O(总行数 × 行宽)——实测 40000 行下就是那 1.4 秒。
  // 全量入口（换文件/换语言）才真清空。
  if (full) {
    line_widths_.assign(line_widths_.size(), -1.0f);
    line_widths_valid_from_ = 0;
    widths_line_count_ = static_cast<std::size_t>(-1);
  } else if (dirty_from_line_ < line_widths_.size()) {
    line_widths_[dirty_from_line_] = -1.0f;
  }
  ++span_generation_;
  // **单点编辑/局部重排：按行上报损坏区**，不要 `mark_dirty()`（2026-12-03 实测驱动）。
  //
  // `mark_dirty()` 走基类：按整个 `bounds_` 上报。而一个 750×600 的编辑器占视口 80%+，
  // 一报就超过 `damage_too_large` 的 55% 阈值——每次敲键都退化成整帧重绘
  //（实测 gbcode 差异视图 46~50ms/帧）。
  //
  // 全量入口（换语言/换文件/改字号）仍要整块重绘：那些确实影响全部可见行。
  if (full) {
    mark_dirty();
  } else {
    report_line_damage(dirty_from_line_);
  }
}

// ————————————————————————————————————————————————————————————————————————————
// 内容与语言
// ————————————————————————————————————————————————————————————————————————————

void CodeEditor::set_text(std::string text) {
  if (text_ == text) return;
  text_ = std::move(text);
  cursor_ = 0;  // 载入文档后从头展示（与 TextArea 一致）
  anchor_ = 0;
  scroll_x_ = 0.0f;
  scroll_y_ = 0.0f;
  undo_stack_.clear();
  redo_stack_.clear();
  if (find_enabled_) {
    rebuild_find_matches();
    find_active_set_ = false;
    find_active_ = kNoFindMatch;
  }
  hover_line_ = -1;
  h_dragging_ = false;
  mark_highlight_dirty();
  // **不触发 `on_change`**（2026-10-12，来自 gbcode「打开文件没改却提示已修改」）。
  //
  // `set_text` 的调用方是宿主的**程序化装载**（打开/切换/重载文件），
  // 语义是「换了一份文档」而不是「用户编辑了」——而 `on_change` 在宿主侧
  // 几乎总是接标脏逻辑，冒充用户编辑会把刚打开的文件立刻标成未保存。
  // 这与 Input/TextArea 的既定决议一致：C++ API 静默，属性面写入才通知
  // （见 `set_property("text")` 与 DESIGN.md「程序化写入不冒充用户编辑」）。
  // 用户编辑走 `notify_change()`（insert/delete/undo/replace_all 都经它）。
}

void CodeEditor::replace_text_keep_state(std::string text) {
  replace_text_keep_state(std::move(text), {}, {});
}

void CodeEditor::replace_text_keep_state(std::string text, const std::vector<char>& old_real,
                                         const std::vector<char>& new_real,
                                         std::size_t caret_anchor) {
  if (text_ == text) return;

  // —— 切行（唯一口径：去掉行尾 `\r`；末尾无换行也算一行；空文本是一行空行）——
  const auto split = [](const std::string& source) {
    std::vector<std::pair<std::size_t, std::size_t>> out;   // [begin, end)
    std::size_t begin = 0;
    for (std::size_t at = 0; at < source.size(); ++at) {
      if (source[at] == '\n') {
        std::size_t end = at;
        if (end > begin && source[end - 1] == '\r') --end;
        out.emplace_back(begin, end);
        begin = at + 1;
      }
    }
    std::size_t end = source.size();
    if (end > begin && source[end - 1] == '\r') --end;
    if (begin < source.size() || source.empty()) out.emplace_back(begin, end);
    return out;
  };
  const auto old_lines = split(text_);
  const auto new_lines = split(text);

  // —— 把光标/选择换算成：**逻辑行序号**（前面有几个真实行）+ 列（在该行内的字节列）——
  //
  // 为何用逻辑行而不是显示行：对齐填充行是“造出来的”，它的数量随重算变化，
  // 同一个显示行号在重算后就指向别的内容（实测：光标从当前行跑到另一行的倒数第二个字符）。
  // 而“这是我看到的第几条真实内容”在两版里是一致的。
  const auto locate = [&old_real](const std::string& source,
                                 const std::vector<std::pair<std::size_t, std::size_t>>& lines,
                                 std::size_t index) {
    const std::size_t at = std::min(index, source.size());
    // 所在显示行：**最后一个行起点 ≤ `at` 的那一行**。
    //
    // 旧写法用“`at` 落在 [begin, end) 内”判行，而 `end` 是**不含换行的行尾**——
    // 光标恰在行尾（`at == end`，最常见：行末打字）时它落不进本行，
    // 误落到下一行，于是列号被当成 0（实测：光标卡在刚打的字前面）。
    std::size_t display_row = 0;
    for (std::size_t row = 0; row < lines.size(); ++row) {
      if (lines[row].first <= at) {
        display_row = row;
      } else {
        break;
      }
    }
    std::size_t logical_row = 0;      // 前面有几个真实行
    for (std::size_t row = 0; row < display_row && row < lines.size(); ++row) {
      const bool is_real = row >= old_real.size() ? true : old_real[row] != 0;
      if (is_real) ++logical_row;
    }
    const std::size_t begin = display_row < lines.size() ? lines[display_row].first : source.size();
    const std::size_t end = display_row < lines.size() ? lines[display_row].second : source.size();
    const std::size_t position = std::max(begin, std::min(at, end));
    return std::pair<std::size_t, std::size_t>{logical_row, position - begin};
  };
  const auto [cursor_logical, cursor_column] =
      locate(text_, old_lines, caret_anchor == kNoCaretAnchor ? cursor_ : caret_anchor);  const auto [anchor_logical, anchor_column] = locate(text_, old_lines, anchor_);

  const float keep_x = scroll_x_;
  const float keep_y = scroll_y_;
  text_ = std::move(text);

  // —— 逻辑行序号 → 新文本的字节偏移（跳过填充行；超出则夹到末尾）——
  const auto offset_of = [&new_real](
                             const std::string& source,
                             const std::vector<std::pair<std::size_t, std::size_t>>& lines,
                             std::size_t logical_row, std::size_t column) {
    std::size_t seen = 0;
    std::size_t fallback = source.size();   // 同列夹取用（末个真实行行尾）
    for (std::size_t row = 0; row < lines.size(); ++row) {
      const bool is_real = row >= new_real.size() ? true : new_real[row] != 0;
      if (!is_real) continue;
      if (seen == logical_row) {
        const std::size_t begin = lines[row].first;
        const std::size_t span = lines[row].second - lines[row].first;
        return begin + std::min(column, span);
      }
      ++seen;
      fallback = lines[row].second;
    }
    return fallback;
  };
  cursor_ = std::min(offset_of(text_, new_lines, cursor_logical, cursor_column), text_.size());
  anchor_ = std::min(offset_of(text_, new_lines, anchor_logical, anchor_column), text_.size());
  scroll_x_ = keep_x;
  scroll_y_ = keep_y;

  // **撤销栈保留**：这不是一次编辑（它是同一份内容的重新排版），
  // 清掉的话用户前面的撤销历史会在他打字时静默消失。
  if (find_enabled_) {
    rebuild_find_matches();
    find_active_set_ = false;
    find_active_ = kNoFindMatch;
  }
    hover_line_ = -1;
  h_dragging_ = false;
  // —— 按行差异，**不要无脑全量**（2026-12-03 实测驱动）——
  //
  // 旧写法直接 `mark_highlight_dirty()`，而那时 `token_full_dirty_` 为真 ⇒
  // 走全量分支：`line_widths_.assign(全部 -1)`（整表失效）+ `mark_dirty()`
  //（按整个 `bounds_` 上报）⇒ 一个 750×600 的编辑器占视口 80%+，一报就超
  // `damage_too_large` 的 55% 阈值——**每次按键都退化成整帧重绘**
  //（实测 gbcode 差异视图单字符输入 46~50ms/帧）。
  //
  // 而差异视图的重算只改**少数行**（改一个字符 ⇒ 一个 hunk）。这里因此先算
  // 「哪些行真变了」：行数不变时逐行比区间边界（同一份文本的行边界唯一），
  // 行数变了时用公共前后缀搬行宽表。两者都只让**中间段**重扫/重量。
  prepare_incremental_after_replace(old_lines, new_lines);
  mark_highlight_dirty();
  // 不触发 `on_change`：调用方就是“重新排版文本”的人，回告它会形成回路。
}

void CodeEditor::set_language(std::string language) {
  if (language_ == language && !custom_spec_) return;
  language_ = std::move(language);
  custom_spec_.reset();
  spec_resolved_ = false;
  spec_cache_.reset();
  mark_highlight_dirty();
}

void CodeEditor::set_external_highlight(std::vector<text::Token> tokens) {
  // 清空也算一次变更（“撤掉外部结果”），但省掉无意义的重复标脏。
  if (tokens.empty() && external_highlight_.empty()) return;
  external_highlight_ = std::move(tokens);
  mark_highlight_dirty();
}

void CodeEditor::apply_external_highlight_overlay() const {

  if (external_highlight_.empty() || line_tokens_.empty()) return;

  // ## 幂等性是硬要求
  //
  // 本函数在**每次重扫后**都会被调（`rebuild_tokens` 末尾），不是一次性的。
  // 若它在“已覆盖过的 token”上再覆盖一次，切出来的小段会被反复切碎：
  // 区间边界逐轮滑动，最终变成一堆碎片，而词法器原来的关键字 token
  // （`namespace`、`struct`）会被拆成不认识的小块 ⇒ **关键字整片变黑**。
  //
  // 实测就是这样：`st::app`/`CommonOptions` 颜色对了（它们是覆盖的目标），
  // 而同一行里的 `namespace`/`struct` 丢了颜色（它们是被切碎的副作用）。
  //
  // 所以算法改成：**从词法器的原始结果重新算一遍**（`line_tokens_` 里存的
  // 未经覆盖的那份），每次覆盖都是“原样 + 叠加”，与调几次无关。
  //
  // 代价：每行一次 vector 重建（只在重扫后的行，且不是键入路径）。
  for (const auto& overlay : external_highlight_) {
    if (overlay.begin >= overlay.end) continue;
    for (std::size_t line = 0; line < line_spans_.size(); ++line) {
      const std::size_t line_begin = line_spans_[line].first;
      const std::size_t line_end = line_spans_[line].second;
      if (overlay.end <= line_begin || overlay.begin >= line_end) continue;

      auto& tokens = line_tokens_[line];
      std::vector<text::Token> replaced;
      replaced.reserve(tokens.size() + 2);
      bool touched = false;
      for (const auto& token : tokens) {
        // token 的区间是**行内相对**（`highlight_lines` 收到的是行范围）。
        const std::size_t token_begin = line_begin + token.begin;
        const std::size_t token_end = line_begin + token.end;

        // 不重叠：原样保留。
        if (token_end <= overlay.begin || token_begin >= overlay.end) {
          replaced.push_back(token);
          continue;
        }

        // ### 已被本段覆盖过的 token 直接跳过
        //
        // 这就是幂等的关键：如果这个 token 的类别**已经是**外部类别，
        // 说明它是上一轮覆盖的产物，原样保留、不再切（否则会越切越碎）。
        if (token.kind == overlay.kind) {
          replaced.push_back(token);
          continue;
        }

        // 前导未被覆盖的部分（相对行首）。
        if (token_begin < overlay.begin) {
          const std::size_t keep = overlay.begin - line_begin;
          if (keep > token.begin && keep < token.end) {
            replaced.push_back(text::Token{token.kind, token.begin, keep, token.bracket_level});
          }
        }
        // 中间被覆盖的部分 → 外部类别。
        //
        // **括深度必须跟着外部 token 走**：嵌套括号的彩虹配色全靠它，
        // 而 Monarch 路径的深度就在 `overlay` 里。早期这里只传了 kind，
        // 于是左边的括号全部退回 `punctuation` 一个色（总是不生效的元凶）。
        touched = true;
        const std::size_t cover_begin = std::max(token_begin, overlay.begin) - line_begin;
        const std::size_t cover_end = std::min(token_end, overlay.end) - line_begin;
        if (cover_begin < cover_end) {
          replaced.push_back(
              text::Token{overlay.kind, cover_begin, cover_end, overlay.bracket_level});
        }
        // 尾部未被覆盖的部分。
        if (token_end > overlay.end) {
          const std::size_t keep = overlay.end - line_begin;
          if (keep > token.begin && keep < token.end) {
            replaced.push_back(text::Token{token.kind, keep, token.end, token.bracket_level});
          }
        }
      }
      if (touched) tokens = std::move(replaced);
    }
  }
}

void CodeEditor::set_language_spec(text::LanguageSpec spec) {
  if (spec.name.empty()) spec.name = "custom";
  language_ = spec.name;
  // 借注册表做规范化（去重/排序/大小写折叠），拿回规范化后的不可变副本
  text::LanguageRegistry scratch;
  (void)scratch.register_language(std::move(spec));
  custom_spec_ = scratch.find(language_);
  spec_resolved_ = true;
  spec_cache_ = custom_spec_;
  mark_highlight_dirty();
}

void CodeEditor::set_language_from_path(std::string_view path) {
  if (const auto language = text::language_from_path(path); language.has_value()) {
    set_language(*language);
  }
}

auto CodeEditor::current_spec() const -> std::shared_ptr<const text::LanguageSpec> {
  if (custom_spec_) return custom_spec_;
  if (!spec_resolved_) {
    spec_cache_ = language_.empty() ? std::shared_ptr<const text::LanguageSpec>{}
                                    : text::global_languages().find(language_);
    spec_resolved_ = true;
  }
  return spec_cache_;
}

// ————————————————————————————————————————————————————————————————————————————
// 行索引与高亮缓存
// ————————————————————————————————————————————————————————————————————————————

void CodeEditor::rebuild_spans() const {
  if (!spans_dirty_) return;
  line_spans_.clear();
  std::size_t begin = 0;
  while (true) {
    const std::size_t stop = text_.find('\n', begin);
    if (stop == std::string::npos) {
      line_spans_.emplace_back(begin, text_.size());
      break;
    }
    line_spans_.emplace_back(begin, stop);
    begin = stop + 1;
  }
  spans_dirty_ = false;
}

void CodeEditor::set_highlight_budget_ms_for_test(double value) {
  highlight_budget_override_ms_ = value;
}

/// 行数变化后把 `line_states_` 对齐到新行数（**平移而不是重扫**）。
///
/// `line_states_[i]` 是“第 i 行开头的词法状态”。插/删行只让**行号**整体位移，
/// 状态本身还成立——除了紧靠编辑点的那几行（它们的内容真的变了，由后续
/// 增量重扫覆盖）。所以这里只做长度对齐与位移，**不碰内容**。
///
/// 对齐后 `line_states_.size() == line_spans_.size() + 1`，“需要全量”的判据
/// 就不会误报——这是“敲回车 122ms”的真正治理点。
void CodeEditor::align_line_states() const {
  const std::size_t wanted = line_spans_.size() + 1;
  const std::size_t have = line_states_.size();
  if (have == wanted) return;
  // 编辑点（行号）：插入/删除都在这一行附近发生，它之后的行号整体位移。
  const std::size_t at = std::min(dirty_from_line_, std::min(have, wanted));
  std::vector<text::HighlightState> aligned(wanted);
  // 编辑点之前：原样搬（这些行的内容与行号都没变）。
  for (std::size_t line = 0; line < at && line < have; ++line) aligned[line] = line_states_[line];
  // 编辑点之后：按位移搬（插行为正、删行为负）。
  const std::ptrdiff_t shift = static_cast<std::ptrdiff_t>(wanted) - static_cast<std::ptrdiff_t>(have);
  for (std::size_t line = at; line < have; ++line) {
    const std::ptrdiff_t target = static_cast<std::ptrdiff_t>(line) + shift;
    if (target >= 0 && static_cast<std::size_t>(target) < wanted && line < wanted) {
      aligned[static_cast<std::size_t>(target)] = line_states_[line];
    }
  }
  line_states_ = std::move(aligned);
}

void CodeEditor::rebuild_tokens() const {

  rebuild_spans();
  if (!tokens_dirty_) return;

  const auto spec = highlight_enabled_ ? current_spec() : nullptr;
  // 续扫中（上次被时间预算截断）：本轮仍然属于同一轮批量重建。
  const bool resuming = highlight_resume_byte_ != kNoResume;

  // **时间预算按「帧」算，不按「调用次数」算**——但闸门**不能依赖绘制发生**。
  //
  // `rebuild_line_geometry` 在一次绘制里有 13 个调用点（`paint_content`、
  // `cursor_rect`、`hit_test`、`scroll_metrics`…），每个都会走到这里。而预算是
  // 在**单次调用**里算的 ⇒ "一帧"里连着跑十几轮、每轮各花一个预算
  // ⇒ 预算形同失效：实测 601 行在**一帧**内全扫完（续扫日志 32→96→184→280→368…）。
  //
  // ⚠ **踩过的坑（2026-12-04，造成「切标签后高亮全没了」的回归）**：
  // 第一版闸门是「每帧只扫一轮 + 旗标由 `paint_content` 复位」。它假设
  // "每帧都会被绘制"——**该假设不成立**：编辑器在某些帧根本不进 `paint_content`
  // （视口剔除、本帧无需重绘、`bounds_` 尚空）。那时旗标一旦置真就再也没人复位，
  // 之后**所有**批量重扫被无声 `return` 掉，`tokens_dirty_` 永远为真而 token 永远
  // 为空 ⇒ 画面上全是一片 plain 色，而属性面（`language=cpp`、`progress=13/13`）
  // 全部"正常"。复现：把 `language` 切去 `plain` 再切回 `cpp`，画面不再恢复。
  //
  // **不要以"帧"为闸门**——这是两轮返工换来的结论（2026-12-04）。
  //
  // 想解决的问题：`rebuild_line_geometry` 在一次绘制里有 13 个调用点
  // （`paint_content`/`cursor_rect`/`hit_test`/`scroll_metrics`…），每个都走到
  // `rebuild_tokens`，而时间预算按**单次调用**算 ⇒ 一帧里连跑十几轮、每轮各花
  // 一个预算 ⇒ 预算形同失效（实测 601 行在**一帧**内扫完）。
  //
  // 两条"以帧为闸门"的做法都失败了：
  //   ① 旗标由 `paint_content` 复位 ⇒ "每帧都会绘制"不成立（视口剔除/无需重绘
  //      的帧不进 `paint_content`），旗标一旦卡住，**所有**批量重扫被静默吞掉
  //      —— 用户看到的「切标签后高亮全没了」，而属性面 `language=cpp`、
  //      `progress=13/13` 全都"正常"。
  //   ② 用 `RenderContext::time_seconds` 识别帧 ⇒ 测试的 `draw(0.0)` 连画几百帧
  //      同一个值，"同一帧"永远成立，续扫被永久挡住（"500 帧后只扫了 96/601"）。
  //
  // **正确做法是不需要"帧"这个概念**：预算按**实际耗时**累计——同一批重扫里
  // 把已经花掉的时间带进下一次调用，累加到 `kHighlightBudgetMs` 就停。
  // 这样"一帧 13 轮"自然只花一个预算（每轮各自很快、累加很快触顶），
  // 而"时间不推进的调用方"也照样按耗时收敛。没有任何外部状态要复位。
  // `line_states_[i]` = “第 i 行**开头**的状态”，所以它比行数多一格（末尾出口状态）。
  //
  // ⚠ 判据必须是 `size != spans + 1`。原来写的是 `!= spans`——而它**永远为真**，
  // 于是每次键入都被判成“全量重建”，再叠加时间预算就成了每键 ~120ms
  //（实测 40000 行：`rebuild_tokens` 连续 6 次 × 8ms + 收尾帧）。
  //
  // **行数变化不等于缓存失效**（2026-12-04）：插/删行（敲回车）后状态表长度与行数
  // 不再匹配，但它仍然有效——只是行号从编辑点起整体位移了。与 `line_widths_` 同一
  // 思路：按位移**平移**即可（O(行数) 的 memmove，微秒级），不能因此整表重扫
  //（实测敲一次回车 122ms，全在那里）。
  if (!resuming && !token_full_dirty_ && line_states_.size() != line_spans_.size() + 1) {
    align_line_states();
  }
  const bool full_ok =
      token_full_dirty_ || resuming || line_states_.size() != line_spans_.size() + 1;
  if (full_ok) ++full_rebuilds_;
  tokens_dirty_ = false;
  token_full_dirty_ = false;
  if (!spec || text_.empty()) {
    // 高亮关闭/未知语言：token 全空，绘制按 plain 处理。
    line_tokens_.assign(line_spans_.size(), LineTokens{});
    line_states_.assign(line_spans_.size() + 1, text::HighlightState{});
    bracket_guide_pairs_.clear();
    language_state_ = {};
    highlight_resume_byte_ = kNoResume;
    highlight_scanned_lines_ = line_spans_.size();   // 无词法 = 全部"已处理"
    return;
  }

  // —— 增量重扫（大文件编辑的关键路径）——
  //
  // 背景：旧实现每次文本变化都 `highlight_with(text_)` **全量词法扫描**。
  // 实测（40000 行 / 4MB C++）：键入一个字→重扫全文 ≈ **2.1 秒/帧**
  // （同长度下 1000 行 ≈ 1.7ms，线性增长——注释里“若将来要支持数万行文件
  // 再引入按行状态增量”那句话就是这个临界点）。
  //
  // 做法：维护 `line_states_[i]` = “第 i 行**开头**的词法状态”。
  // 编辑只影响一行 → 从**变化的最小行**往下重扫，直到遇到“重扫后的出口状态
  // 与旧记录相等”（说明后续各行结果一字不差），或者扫够 `kMaxRescanLines` 行。
  auto& language_state = language_state_;
  std::size_t rescan_from = 0;
  if (full_ok) {
    // 全量/续扫：清空缓存（首轮）或从上次停下的行接着扫（续扫）。
    if (!resuming) {
      line_tokens_.assign(line_spans_.size(), LineTokens{});
      line_states_.assign(line_spans_.size() + 1, text::HighlightState{});
      // 括号对也一并清空：区间会随文本变，旧区间直接作废。
      bracket_guide_pairs_.clear();
      language_state = {};
      rescan_from = 0;
    } else {
      // 续扫：缓存与状态表已在位，入口状态取上次停下那行的。
      const std::size_t resume_at = highlight_resume_byte_;
      rescan_from = static_cast<std::size_t>(std::distance(
          line_spans_.begin(),
          std::upper_bound(line_spans_.begin(), line_spans_.end(), resume_at,
                           [](std::size_t at, const auto& span) { return at < span.first; })));
      if (rescan_from > 0) --rescan_from;
      if (rescan_from < line_states_.size()) language_state = line_states_[rescan_from];
    }
  } else {
    // 编辑点所在行：把 `notify_change` 记下的**字节偏移**换算成新行号（二分）。
    //
    // 也处理**上一帧没扫完**的情形：那时 `dirty_from_byte_` 指的是“下次该从哪行接”，
    // 同一个换算公式直接用。
    rescan_from = static_cast<std::size_t>(std::distance(
        line_spans_.begin(),
        std::upper_bound(line_spans_.begin(), line_spans_.end(), dirty_from_byte_,
                         [](std::size_t at, const auto& span) { return at < span.first; })));
    if (rescan_from > 0) --rescan_from;
    if (line_tokens_.size() != line_spans_.size()) {
      // 行数变了：按行号对齐的旧缓存可能错位（插/删行）。只保留**编辑点之前**的部分，
      // 之后全部重扫（`line_states_[rescan_from]` 是可信的入口状态）。
      line_tokens_.resize(line_spans_.size());
    }
    if (line_states_.size() != line_spans_.size() + 1) {
      // 行数变了：状态表尾部的对应关系失效。保留编辑点之前的部分（它们不受影响），
      // 并把入口状态锁定在 `rescan_from`（上面算出来的那个可信点）。
      line_states_.resize(line_spans_.size() + 1, text::HighlightState{});
    }
  }

  // 重扫窗口：从 `rescan_from` 开始，**出口状态回到旧值就提前停**。
  //
  // 为何“提前停”是正确性保证而不是近似：`line_states_[i]` 是“第 i 行**开头**的词法状态”，
  // 而词法扫描是**从左到右的确定过程**——同一入口状态 + 同一行内容 ⇒ 同一出口状态与
  // 同一 token。所以重扫到某一行得到“出口状态 == 旧记录里的 line_states_[该行+1]”时，
  // 从这里往后的每一行都与旧结果一字不差，可以直接收工。
  //
  // 上限 `kMaxRescanLines` 是安全网：未闭合块注释/多行串会让状态永远回不去
  // （例如在文件开头敲 `/` 开了一个拖到末尾的注释）——封顶保证单次代价可预期。
  const std::size_t total = line_spans_.size();
  if (rescan_from >= total) {
    highlight_scanned_lines_ = total;
    return;
  }
  const text::HighlightState entry =
      rescan_from < line_states_.size() ? line_states_[rescan_from] : text::HighlightState{};

  auto& exit_state_slot = language_state_;
  std::size_t cursor_line = rescan_from;
  text::HighlightState state = entry;
  std::size_t hard_limit = std::min(total, rescan_from + kMaxRescanLines);
  // **全量/大跨度重扫走时间预算，而不是固定行数**（2026-12-04）。
  //
  // 为何：固定 48 行/帧对 40000 行文件需要 **833 帧**（~14 秒）才上完色，
  // 而 UI 线程在那些帧里一直忙着扫——等于把一次卡顿改成了持续卡顿。
  // 改成“每帧最多花 `kHighlightBudgetMs`”：常用的 1000 行文件一两帧就完了，
  // 4 万行文件在 ~0.3 秒内上齐，而单帧最多占 8ms（不拖帧率）。
  //
  // 这是设计原则的直接应用：**数据可以慢慢算，但每帧要给渲染留够时间**。
  // **只有全量重建才走时间预算**：增量编辑（键入一个字符）的波及范围本来就只有几行，
  // 用 `kMaxRescanLines` 封顶更准——否则 `rescan_from` 小的时候 `(total - rescan_from) > 48`
  // 对普通键入也为真，于是每次按键都烧满 8ms 预算（实测 40000 行文件输入 122ms）。
  const bool bulk_rescan = full_ok;
  if (bulk_rescan) hard_limit = total;   // 上限交给时间预算
  // **预算跨调用累计**（2026-12-04，两轮返工后的结论）。
  //
  // `rebuild_line_geometry` 在一帧里有 13 个调用点，每个都走到这里。若每次都
  // 重新算 `deadline = now + 8ms`，那一帧就会花掉 13 × 8 = 104ms——预算形同虚设
  // （实测 601 行在**一帧**内扫完）。
  //
  // 现在把「本轮批量重扫已经花了多久」记在 `highlight_budget_spent_ms_` 里，
  // 它只在一轮批量重扫**真正收尾**时清零：
  //   · 一帧 13 轮 ⇒ 第 1 轮花掉 8ms，第 2..13 轮看到已超预算、立刻返回
  //     （各花几十微秒），合计仍是一个预算；
  //   · 续扫（下一帧/下一次调用）同理，直到扫完才清零；
  //   · **不需要任何"帧"概念**，也就没有"旗标卡住"那类回归——
  //     这正是前两版（`paint_content` 复位旗标 / `time_seconds` 比帧）失败的地方。
  const std::int64_t started_at = ::st::time::now_ns();
  const std::int64_t budget_ns =
      static_cast<std::int64_t>(highlight_budget_ms() * 1'000'000.0);
  const std::int64_t deadline =
      bulk_rescan ? started_at + static_cast<std::int64_t>(budget_ns - highlight_budget_spent_ns_)
                  : 0;
  while (cursor_line < hard_limit) {
    // 本块大小：一次扫一块（块内共享一次 `highlight_lines` 调用，减少拼接开销），
    // 但每块结束都检查“状态是否已回到旧记录”——回去就停。
    const std::size_t chunk_end = std::min(hard_limit, cursor_line + kRescanChunkLines);
    std::vector<text::LineRange> ranges;
    ranges.reserve(chunk_end - cursor_line);
    for (std::size_t line = cursor_line; line < chunk_end; ++line) {
      ranges.push_back(text::LineRange{line_spans_[line].first, line_spans_[line].second});
    }
    const text::HighlightScan scan = text::highlight_lines(text_, ranges, *spec, state);
    for (std::size_t index = 0; index < ranges.size(); ++index) {
      line_tokens_[cursor_line + index] = scan.lines[index];
    }
    // 括号对参考线：**必须按全文配对**，不能按分段。
    //
    // ## 为何不能收集 `scan.bracket_pairs`
    //
    // 重扫是**分段**的（每段 `kRescanChunkLines` = 8 行，见 `kRescanChunkLines`）。
    // 而一个块常常跨段：开括在第一段、闭括在第三段。`highlight_lines` 每段
    // 各调一次，开括没遇到闭括就不会产出配对——实测 30 行文件配对数 = 0，
    // 一根线也画不出来。
    //
    // 所以这里扫全文重建一次。代价：O(全文)，但它只随
    // “一轮重扫收尾”发生（不是逐帧、也不是逐键），且只做字符扫描
    // （不做正则）—— 40000 行实测 < 3ms。
    // 配对在循环外统一重建（见下），段内不追加。
    state = scan.exit_state;
    cursor_line = chunk_end;    // 提前停：增量模式下“状态回到旧值”就停；批量模式下再看时间预算。
    if (!bulk_rescan && cursor_line < line_states_.size() && line_states_[cursor_line] == state) {
      break;
    }
    if (cursor_line + 1 < line_states_.size()) line_states_[cursor_line] = state;
    if (bulk_rescan && ::st::time::now_ns() >= deadline) break;   // 本帧预算用完，下次接
  }
  // 把重扫区间的出口状态逐行补齐（提前停时尾部不再变，但它们已经正确）。
  exit_state_slot = state;
  dirty_from_line_ = 0;
  // 本轮花了多久，累加进批量预算（见 `deadline` 处的说明）。
  if (bulk_rescan) {
    highlight_budget_spent_ns_ += ::st::time::now_ns() - started_at;
  }
  // **未扫完就续帧**（2026-12-04）：全量/大跨度重扫被 `kMaxRescanLines` 截断时，
  // 后面的行**还没 token**（会以纯文本上色）。
  //
  // 为何必须显式续帧：旧实现直接 `return`，于是大文件打开后只有前 48 行有高亮，
  // 其余**永远不会再扫**（除非用户改到那里）——实测 40000 行文件全量词法需 1195ms，
  // 而一帧只扫 48 行。
  //
  // 这正是框架的设计原则：**数据可以分批算，画面先实时渲染可见的**——
  // 未上色的行按纯文本画（完全可读），后台/后续帧把 token 补上再重绘。
  // 进度语义：**批量重扫**时是"推进到第几行"；**增量重扫**时不代表缺口
  //（只从编辑点往后扫了一段，其余行仍是上一轮的旧 token，全都有效）。
  //
  // ⚠ 不能无条件写 `cursor_line`（2026-12-04 实测）：键入一个字符走增量路径，
  // `rescan_from` 是编辑行、`cursor_line` 停在 `rescan_from + 块大小`（≈8），
  // 于是进度从 201/201 掉成 **8/201** —— 看起来像"高亮只剩 8 行"，
  // 而实际全篇 token 都是有效的（`code_editor_single_key_types_...` 因此变红）。
  if (bulk_rescan) highlight_scanned_lines_ = cursor_line;
  // ## 外部结构高亮的覆盖
  //
  // 位置选在「本帧重扫告一段落」之后：它不参与词法状态机（不是状态机的产物），
  // 而是从外面**整批换进来**的补充结论。
  //
  // 语义：**同一字节区间**上以外部结果为准；区间之外仍是词法结果。
  // 为何不是「接管高亮」：词法器在关键字/标识符上又快又对，
  // 而语法解析在原始字符串/跨行块注释上有定论——各用所长。
  // ## 括号对参考线：按**全文**重建
  //
  // 为何不能在重扫循环里收集 `scan.bracket_pairs`：重扫是**分段**的（每段
  // `kRescanChunkLines` = 8 行）。而一个块常常跳段：开括在第一段、闭括在第三段，
  // `highlight_lines` 每段各调一次，开括遇不到闭括就不产出配对。
  // 实测 30 行文件（共 4 段）配对数 = **0**，所以一根线也画不出来。
  //
  // 代价：O(全文) 的字符扫描（不做正则）。它只在“本轮重扫告一段落”时跑，
  // 不是逐帧、也不是逐键——与 `apply_external_highlight_overlay` 同一时机。
  rebuild_bracket_guide_pairs();

  apply_external_highlight_overlay();
  if (cursor_line < total && bulk_rescan) {
    // 下次从 `cursor_line` 接着扫（`line_states_[cursor_line]` 已经是可信入口状态）。
    highlight_resume_byte_ = line_spans_[cursor_line].first;
    tokens_dirty_ = true;          // 让下一帧的 `rebuild_tokens` 继续
    token_full_dirty_ = false;     // 已不是“从零开始”的全量
    // **两道都要**：
    // ① `request_animation()` 保证“下一帧还会来”（绘制期登记的东西可能被帧尾清掉）；
    // ② 报**本帧真正重算过的那段行区**，让下一帧變成局部帧。
    //
    // ⚠ 只做 ① 的后果（2026-12-04 实测）：下一帧被拉起来了，但**没有任何元素上报
    // 损坏区** ⇒ `damage_list.empty()` ⇒ `use_full` 为真 ⇒ `damage_empty` 整帧
    // （实测 48.8ms，而它本来只需重画那几十行）。
    //
    // 从这里到 `cursor_line` 的行都是本帧刚上了新颜色的，它们的绘制结果变了。
    report_line_range_damage(rescan_from, cursor_line);
    request_animation();
  } else if (rescan_from < total && resuming) {
    // **只在“本轮批量重建刚好收尾”时请求收尾帧**。
    //
    // ⚠ 判据必须是 `resuming`，不能只看 `rescan_from < total`（2026-12-04 实测）：
    // 普通键入时 `rescan_from` 是编辑行号、`total` 是总行数，**永远小于**——
    // 于是每次按键都走这一支，每次都 `request_animation()`。
    // 后果：紧跟按键帧的**下一帧**变成“有续帧、无损坏区”
    // ⇒ `damage_list.empty()` ⇒ **48.9ms 整帧**（`full_reason=damage_empty`），
    // 而它本来一个像素都不用重画。
    //
    // `resuming` 才是“上一帧没扫完、本帧接上”的真值：只有那种情况下
    // 前面几帧还有“未上色 → 已上色”的变化需要一次收尾重绘。
    highlight_resume_byte_ = kNoResume;   // 收尾：下次从头重算
    highlight_budget_spent_ns_ = 0;       // 本轮批量重扫结束：预算还回去
    report_line_range_damage(rescan_from, cursor_line);
    request_animation();
  }
  // 扫满（没进上面任何续扫分支）也说明本轮结束。
  if (cursor_line >= total) highlight_budget_spent_ns_ = 0;
}

auto CodeEditor::line_count() const -> std::size_t {
  rebuild_spans();
  return line_spans_.empty() ? 1U : line_spans_.size();
}

auto CodeEditor::line_range(std::size_t line) const -> std::pair<std::size_t, std::size_t> {
  rebuild_spans();
  if (line_spans_.empty()) return {0, 0};
  return line_spans_[std::min(line, line_spans_.size() - 1)];
}

auto CodeEditor::line_start(std::size_t line) const -> std::size_t { return line_range(line).first; }

auto CodeEditor::line_end(std::size_t line) const -> std::size_t { return line_range(line).second; }

auto CodeEditor::line_of_index(std::size_t index) const -> std::size_t {
  rebuild_spans();
  if (line_spans_.empty()) return 0;
  const std::size_t clamped = std::min(index, text_.size());
  std::size_t low = 0;
  std::size_t high = line_spans_.size() - 1;
  while (low < high) {
    const std::size_t mid = low + (high - low + 1) / 2;
    if (line_spans_[mid].first <= clamped) {
      low = mid;
    } else {
      high = mid - 1;
    }
  }
  return low;
}

auto CodeEditor::column_of(std::size_t index) const -> std::size_t {
  const std::size_t line = line_of_index(index);
  const std::size_t start = line_start(line);
  if (index <= start) return 0;
  return st::utf8_length(text_.substr(start, std::min(index, text_.size()) - start));
}

auto CodeEditor::index_at_column(std::size_t line, std::size_t column) const -> std::size_t {
  const auto [begin, end] = line_range(line);
  const std::string_view row = std::string_view(text_).substr(begin, end - begin);
  if (column == 0) return begin;
  const std::size_t bytes = st::utf8_offset(row, column);
  return begin + std::min(bytes, row.size());
}

auto CodeEditor::cursor_line() const -> std::size_t { return line_of_index(cursor_); }

auto CodeEditor::cursor_column() const -> std::size_t { return column_of(cursor_); }

auto CodeEditor::word_bounds(std::size_t index) const -> std::pair<std::size_t, std::size_t> {
  const std::size_t size = text_.size();
  std::size_t begin = std::min(index, size);
  std::size_t end = begin;
  while (begin > 0) {
    const std::size_t previous = utf8_prev(text_, begin);
    if (!is_word_char(text_[previous])) break;
    begin = previous;
  }
  while (end < size) {
    if (!is_word_char(text_[end])) break;
    end = utf8_next(text_, end);
  }
  return {begin, end};
}

auto CodeEditor::line_indent(std::size_t line) const -> std::string {
  const auto [begin, end] = line_range(line);
  std::size_t index = begin;
  while (index < end && (text_[index] == ' ' || text_[index] == '\t')) ++index;
  return text_.substr(begin, index - begin);
}

void CodeEditor::rebuild_bracket_guide_pairs() const {
  bracket_guide_pairs_.clear();
  if (!indent_guides_) return;   // 关了就一点不付代价（纯观感装饰）
  rebuild_spans();
  if (text_.empty() || line_spans_.empty()) return;

  // ## 为何不用 `line_tokens_` 过滤括弧
  //
  // 编辑器按帧**增量**词法化（每帧 `kRescanChunkLines` = 8 行），绘制时后面的行
  // 往往还没 token（只记为 Plain）。实测 30 行文件：第 14 行之后的 token 全是
  // `Plain`，而 `}` 恰好在那里——拿 token 过滤就永远配不上对。
  //
  // 所以这里自己做一遍**轻量定界符扫描**（跳过行注释/块注释/字符串）。
  // 纯字符判断、不做正则：40000 行 < 3ms，且只在“本轮重扫告一段落”时跑。
  const std::uint32_t unit = static_cast<std::uint32_t>(indent_unit_columns());

  struct Open {
    std::size_t line;
    std::uint32_t column;   // 0 基视觉列
  };
  std::vector<Open> stack;

  const auto advance = [unit](std::uint32_t& column, char ch) {
    column += ch == '\t' ? unit - (column % unit) : 1U;
  };

  bool in_block_comment = false;
  for (std::size_t line = 0; line < line_spans_.size(); ++line) {
    const std::size_t line_end = line_spans_[line].second;
    std::uint32_t column = 0;
    for (std::size_t at = line_spans_[line].first; at < line_end; ++at) {
      const char ch = text_[at];
      const char next = at + 1 < line_end ? text_[at + 1] : '\0';
      if (in_block_comment) {
        if (ch == '*' && next == '/') {
          in_block_comment = false;
          ++at;
          column += 2;
        } else {
          advance(column, ch);
        }
        continue;
      }
      if (ch == '/' && next == '/') break;            // 行注释：本行到此为止
      if (ch == '/' && next == '*') {                 // 块注释入口
        in_block_comment = true;
        ++at;
        column += 2;
        continue;
      }
      if (ch == '"' || ch == '\'') {                 // 字符串：跳到配对引号
        const char quote = ch;
        ++column;
        ++at;
        while (at < line_end) {
          if (text_[at] == '\\' && at + 1 < line_end) {
            at += 2;
            column += 2;
            continue;
          }
          if (text_[at] == quote) {
            ++column;
            ++at;
            break;
          }
          advance(column, text_[at]);
          ++at;
        }
        --at;   // 外层 for 会再 ++at
        continue;
      }
      if (ch == '{') {
        stack.push_back(Open{line, column});
        ++column;
        continue;
      }
      if (ch == '}') {
        if (!stack.empty()) {
          const Open open = stack.back();
          stack.pop_back();
          if (line != open.line) {
            // 块内**内容行**的最小缩进（不含开/闭括行本身）——Monaco 的
            // `minVisibleColumnIndentation + 1` 就是这个。
            std::uint32_t min_indent = 0xFFFFU;
            for (std::size_t probe = open.line + 1; probe < line; ++probe) {
              const std::size_t from = line_spans_[probe].first;
              const std::size_t to = line_spans_[probe].second;
              if (to <= from) continue;
              std::uint32_t indent = 0;
              for (std::size_t p = from; p < to; ++p) {
                if (text_[p] == ' ') {
                  ++indent;
                } else if (text_[p] == '\t') {
                  indent += unit - (indent % unit);
                } else {
                  break;
                }
              }
              if (indent < min_indent) min_indent = indent;
            }
            if (min_indent != 0xFFFFU) {
              bracket_guide_pairs_.push_back(text::BracketPairRange{
                  open.line, line, open.column + 1, column + 1, min_indent + 1});
            }
          }
        }
        ++column;
        continue;
      }
      advance(column, ch);
    }
  }
}

auto CodeEditor::indent_unit() const -> std::string {
  if (!insert_spaces_) return "\t";
  return std::string(static_cast<std::size_t>(tab_width_), ' ');
}

auto CodeEditor::indent_unit_columns() const -> std::size_t {
  // 文件实际缩进宽度（与 `tab_width_` 无关）：取**最小正缩进**作一级。
  //
  // 为何取最小而不是众数：缩进参考线的目的是“把同一层级的兄弟行串起来”，
  // 而最小正缩进就是最内一层的步长；众数在混合缩进（顶层 4、块内 2）的文件上
  // 会把层级算错。与 VSCode 的 indent detection 同一口径。
  //
  // 缓存键是文本世代号（`span_generation_`）：每帧扫全文件是每帧一次全文遍历，
  // 在几万行的文件上直接变成逐帧开销。
  if (indent_unit_generation_ == span_generation_ && indent_unit_cache_ != 0) {
    return indent_unit_cache_;
  }
  rebuild_spans();
  std::size_t unit = 0;
  const std::size_t probe_limit = std::min<std::size_t>(line_spans_.size(), 400);
  for (std::size_t line = 0; line < probe_limit; ++line) {
    const auto [begin, end] = line_spans_[line];
    std::size_t visual = 0;
    std::size_t index = begin;
    for (; index < end; ++index) {
      const char raw = text_[index];
      if (raw == ' ') {
        ++visual;
      } else if (raw == '\t') {
        visual += static_cast<std::size_t>(std::max(1, tab_width_)) -
                  (visual % static_cast<std::size_t>(std::max(1, tab_width_)));
      } else {
        break;
      }
    }
    if (index >= end || visual == 0) continue;   // 空行 / 无缩进行
    if (unit == 0 || visual < unit) unit = visual;
    if (unit == 2) break;   // 2 已是最常见的下限，不可能再小得有意义
  }
  indent_unit_cache_ = unit == 0 ? static_cast<std::size_t>(std::max(1, tab_width_)) : unit;
  indent_unit_generation_ = span_generation_;
  return indent_unit_cache_;
}

// ————————————————————————————————————————————————————————————————————————————
// 光标与选择
// ————————————————————————————————————————————————————————————————————————————

void CodeEditor::clamp_cursor() {
  cursor_ = std::min(cursor_, text_.size());
  anchor_ = std::min(anchor_, text_.size());
  while (cursor_ > 0 && cursor_ < text_.size() &&
         (static_cast<unsigned char>(text_[cursor_]) & 0xC0U) == 0x80U) {
    --cursor_;
  }
  while (anchor_ > 0 && anchor_ < text_.size() &&
         (static_cast<unsigned char>(text_[anchor_]) & 0xC0U) == 0x80U) {
    --anchor_;
  }
}

void CodeEditor::set_cursor_index(std::size_t index) {
  cursor_ = std::min(index, text_.size());
  clamp_cursor();
  anchor_ = cursor_;
  mark_dirty();
  if (on_cursor_change) on_cursor_change();
}

auto CodeEditor::selection() const -> std::pair<std::size_t, std::size_t> {
  return cursor_ < anchor_ ? std::pair{cursor_, anchor_} : std::pair{anchor_, cursor_};
}

auto CodeEditor::selected_text() const -> std::string {
  const auto [begin, end] = selection();
  return text_.substr(begin, end - begin);
}

void CodeEditor::copy_selection_to_clipboard() {
  const std::string picked = selected_text();
  if (picked.empty()) return;
  editor_clipboard() = picked;
  if (host() != nullptr) (void)host()->host_set_clipboard_text(picked);
}

std::string CodeEditor::paste_text_from_clipboard() const {
  if (host() != nullptr) {
    const std::string from_platform = host()->host_clipboard_text();
    if (!from_platform.empty()) return from_platform;
  }
  return editor_clipboard();
}

void CodeEditor::select_all() {
  anchor_ = 0;
  cursor_ = text_.size();
  mark_dirty();
  if (on_cursor_change) on_cursor_change();
}

void CodeEditor::set_selection(std::size_t begin, std::size_t end) {
  anchor_ = std::min(begin, text_.size());
  cursor_ = std::min(end, text_.size());
  clamp_cursor();
  mark_dirty();
  if (on_cursor_change) on_cursor_change();
}

void CodeEditor::goto_line(std::size_t line) {
  const std::size_t clamped = std::min(line == 0 ? 0 : line - 1, line_count() - 1);
  cursor_ = std::min(line_start(clamped), text_.size());
  anchor_ = cursor_;
  mark_dirty();
  if (on_cursor_change) on_cursor_change();
}

// ————————————————————————————————————————————————————————————————————————————
// 编辑
// ————————————————————————————————————————————————————————————————————————————

void CodeEditor::push_undo(bool coalesce) {
  const std::int64_t now = st::time::now_ms();
  const bool merge = coalesce && !undo_stack_.empty() && now - last_edit_ms_ < kCoalesceWindowMs;
  if (!merge) {
    undo_stack_.push_back(Snapshot{text_, cursor_, anchor_});
    if (undo_stack_.size() > kMaxUndoDepth) undo_stack_.erase(undo_stack_.begin());
  }
  last_edit_ms_ = now;
  redo_stack_.clear();
}

void CodeEditor::notify_change() {
  if (find_enabled_) refresh_find_after_edit();
  // 文本变了 → 行数变了 → 行装饰的按行索引必须重建。
  //
  // 不重建的后果是**静默错行**：索引表还按旧行数算，插/删一行之后
  // 所有装饰都偏了一行（差异视图里就是「颜色标在错的行上」，而它看起来仍然"有颜色"）。
  if (!line_marks_.empty()) rebuild_line_mark_index();
  // —— 增量重扫的入口（大文件关键路径）——
  //
  // 光标位置在**旧文本**里的字节偏移：`rebuild_tokens` 会把它换算成新行号，
  // 并从那一行往下重扫（而不是全文）。编辑点就是光标处（插入/删除都在那里发生）。
  dirty_from_byte_ = std::min({cursor_, anchor_, text_.size()});
  // 行号用**当前（已合入编辑的）文本**算：`line_spans_` 还是旧的，所以走二分回退。
  dirty_from_line_ = dirty_from_byte_;   // 先当行号用，`rebuild_tokens` 会真算
  if (!line_spans_.empty()) {
    const auto iterator = std::upper_bound(
        line_spans_.begin(), line_spans_.end(), dirty_from_byte_,
        [](std::size_t at, const auto& span) { return at < span.first; });
    auto line = static_cast<std::size_t>(std::distance(line_spans_.begin(), iterator));
    dirty_from_line_ = line > 0 ? line - 1 : 0;
  }
  token_full_dirty_ = false;
  mark_highlight_dirty();
  // `mark_highlight_dirty` 的默认语义是“全量”（换语言/换文件的入口用它）；
  // 这一条是**单点编辑**，明确改成增量。
  token_full_dirty_ = false;
  // 行宽缓存：只把**编辑行**标脏（置 `-1` 表示“需重量”）。
  //
  // 为何不用“有效起点”那套：行数不变时后面各行的行号与内容都没变，
  // 它们不需要重算；而行数变了的情形由 `max_line_width` 自己按“行数变化”判。
  // 旧写法把这里设成起点、再让 `max_line_width` 从它一直量到文件尾——
  // 40000 行文件就是那 1.4 秒。
  if (!token_full_dirty_ && dirty_from_line_ < line_widths_.size()) {
    line_widths_[dirty_from_line_] = -1.0f;
  }
    clamp_cursor();
  // **按行上报损坏区**（而不是让基类 `mark_dirty` 报整个 `bounds_`）。
  //
  // 为何（2026-12-03 实测驱动）：一个 750×600 的编辑器占视口 80%+，整块上报
  // 必然超过 `damage_too_large` 的 55% 阈值——每次敲键都退化成整帧重绘
  //（实测 46.7ms/帧，`full_reason=damage_too_large`）。而实际变了的只是
  // 编辑行与它下面的几行（行号栏的重号也只在那里）。
  //
  // 几何缓存可能已随文本失效（`rebuild_line_geometry` 在绘制时才跑），
  // 所以这里用「行号 × 行高」自己算。
  if (line_height_cache_ > 0.0f) {
    const float height = line_height_cache_;
    const float first_visible = scroll_y_ / height;
    const float rows = bounds_.height / height + 2.0f;
    const float top = bounds_.y + std::max(0.0f, first_visible) * height - scroll_y_;
    (void)rows;
    // 从编辑行起、盖住一屏（编辑器自身在可视区内的那一块）。
    const float edit_top = std::max(bounds_.y, top + static_cast<float>(dirty_from_line_) * height);
    const float bottom = std::min(bounds_.bottom(), edit_top + height * 4.0f);
    if (bottom > edit_top) {
      record_damage_rect(math::Rect{bounds_.x, edit_top, bounds_.width, bottom - edit_top});
    }
  }
  if (on_change) on_change(text_);
  if (on_cursor_change) on_cursor_change();
}

void CodeEditor::delete_selection() {
  // 只读保护放在**这一层**：所有删除路径（Backspace/Delete/Ctrl+X/替换/
  // `replace_selection`）都经它下来，只靠各入口自己判会漏（实测：只读下
  // `select_all` + Delete 能把全文清空）。
  if (read_only_) return;
  const auto [begin, end] = selection();
  if (begin == end) return;
  text_.erase(begin, end - begin);
  cursor_ = begin;
  anchor_ = begin;
}

void CodeEditor::replace_selection(std::string_view replacement) {
  if (read_only_) return;
  push_undo(false);
  delete_selection();
  text_.insert(cursor_, replacement);
  cursor_ += replacement.size();
  anchor_ = cursor_;
  notify_change();
}

void CodeEditor::insert_text(std::string_view inserted) {
  if (read_only_ || inserted.empty()) return;
  // 自动配对：先给配对/包裹/跳闭符三条语义一个接管机会（未接管则照原样落盘）。
  if (auto_pairs_ && inserted.size() == 1 && insert_with_pairs(inserted)) return;
  push_undo(inserted.size() == 1);
  delete_selection();
  text_.insert(cursor_, inserted);
  cursor_ += inserted.size();
  anchor_ = cursor_;
  notify_change();
}

/// 自动配对（编辑体验的核心一条）。
///
/// 三条语义，与主流编辑器一致：
/// - **跳过闭符**：光标右边已是同一闭符（且无选择）→ 只前移一格，不插入（避免 `()）`）；
/// - **包裹**：有选择 + 输入左符/引号 → 用一对把选中文本包起来，选择保留在内部；
/// - **配对插入**：输入左符 → 补右符，光标留在中间；`"`/`'`/`` ` `` 只在「不在词中」时配对
///   （否则 `isn't` 这类文本会被越修改越乱——宁可少帮一手）。
///
/// 引号/闭符在 `read_only_` 下不生效（由 `insert_text` 入口拦下）。
///
/// 返回 true = 已接管（调用方不再原样插入）。
///
/// 注：不自动配对引号内的引号（那要靠词法状态，此处只用「前一个字符是不是词字符」这条便宜的启发式）。
auto CodeEditor::insert_with_pairs(std::string_view inserted) -> bool {
  if (inserted.empty() || read_only_) return false;
  const char typed = inserted[0];

  // ① **先判跳过闭符**——闭符本身不在 `mate_of` 表里，放到下面会被误当成
  // “不参与配对”直接返回。光标右侧就是同一个闭合符 → 只前移（仅限无选择）：
  // 这是“敲 `(` 自动补了 `)` 后，再敲 `)` 不会变成 `())`”的关键一步。
  if (is_pair_close(typed) && !has_selection() && cursor_ < text_.size() &&
      text_[cursor_] == typed) {
    cursor_ += 1;
    anchor_ = cursor_;
    mark_dirty();
    if (on_cursor_change) on_cursor_change();
    return true;
  }

  const char mate = mate_of(typed);
  if (mate == '\0') return false;

  // ② 包裹选择：`(`/`[`/`{`/引号 均适用（引号包裹是选词加引号的高频动作）
  if (has_selection()) {
    const auto [begin, end] = selection();
    const std::string picked = text_.substr(begin, end - begin);
    push_undo(false);
    std::string wrapped;
    wrapped.reserve(picked.size() + 2);
    wrapped.push_back(typed);
    wrapped.append(picked);
    wrapped.push_back(mate);
    text_.replace(begin, end - begin, wrapped);
    anchor_ = begin + 1;
    cursor_ = anchor_ + picked.size();
    notify_change();
    return true;
  }

  // ③ 引号：只在「不在词中」时配对（`it's` / `a"b` 这类文本不被破坏）
  if (typed == '"' || typed == '\'' || typed == '`') {
    const bool after_word = cursor_ > 0 && is_word_char(text_[cursor_ - 1]);
    if (after_word) return false;
  }

  // ④ 配对插入（括号：只在行尾/空白/闭符前补右半；`f(x)` 里手动敲 `)` 不该被改成 `f(x))`）
  if (typed == '(' || typed == '[' || typed == '{') {
    // ⚠ 行尾集合必须含 `\r`：Windows 上绝大多数文件是 CRLF，一行真正结尾的
    // 下一个字符是 `\r`（不是 `\n`）——旧集合只有 `\n`，于是**CRLF 文件里在
    // 行尾敲 `(` 不会配对**，而同一个文件改成 LF 就正常（实测：`x = 1(\r\n`）。
    // 这类“只在另一种行尾下才坏”的缺陷最难靠直觉发现，必须由回归钉住。
    const bool tail_ok = cursor_ >= text_.size() || text_[cursor_] == ' ' || text_[cursor_] == '\t' ||
                         text_[cursor_] == '\n' || text_[cursor_] == '\r' ||
                         is_pair_close(text_[cursor_]);
    if (!tail_ok) return false;
  }
  push_undo(true);
  text_.insert(cursor_, 1, typed);
  text_.insert(cursor_ + 1, 1, mate);
  cursor_ += 1;
  anchor_ = cursor_;
  notify_change();
  return true;
}

void CodeEditor::insert_newline() {
  if (read_only_) return;
  const std::size_t line = line_of_index(cursor_);
  const std::size_t start = line_start(line);
  const std::string indent = line_indent(line);
  const std::string_view before = std::string_view(text_).substr(start, cursor_ - start);
  const std::string_view trimmed = st::trim_end(before);
  const bool opens_block =
      !trimmed.empty() && (trimmed.back() == '{' || trimmed.back() == '(' ||
                           trimmed.back() == '[' || trimmed.back() == ':');
  const std::string unit = indent_unit();
  if (!opens_block) {
    replace_selection(std::string("\n").append(indent));
    return;
  }
  // `{|}` 处回车 → 展开为三行（`{` / 缩进行 / `}`），符合编辑器惯例
  const bool closes_next =
      cursor_ < text_.size() && (text_[cursor_] == '}' || text_[cursor_] == ')' || text_[cursor_] == ']');
  if (!closes_next) {
    replace_selection(std::string("\n").append(indent).append(unit));
    return;
  }
  std::string inserted = "\n";
  inserted.append(indent).append(unit).append("\n").append(indent);
  push_undo(false);
  delete_selection();
  text_.insert(cursor_, inserted);
  cursor_ += 1 + indent.size() + unit.size();
  anchor_ = cursor_;
  notify_change();
}

void CodeEditor::erase_backward() {
  if (read_only_) return;
  if (has_selection()) {
    push_undo(false);
    delete_selection();
    notify_change();
    return;
  }
  if (cursor_ == 0) return;
  // 空对一起删：光标夹在 `()` / `""` 中间时，一次退格把两边一起吃掉
  // （否则用户得按两下，且第二下看着像“什么都没删”）
  if (auto_pairs_ && cursor_ < text_.size() && is_pair_open(text_[cursor_ - 1]) &&
      mate_of(text_[cursor_ - 1]) == text_[cursor_]) {
    push_undo(false);
    text_.erase(cursor_ - 1, 2);
    cursor_ -= 1;
    anchor_ = cursor_;
    notify_change();
    return;
  }
  const std::size_t begin = utf8_prev(text_, cursor_);
  push_undo(true);
  text_.erase(begin, cursor_ - begin);
  cursor_ = begin;
  anchor_ = begin;
  notify_change();
}

/// 按词删除（Ctrl+Backspace / Ctrl+Delete）。
///
/// 语义与 `move_word` 对齐：向左删到上一词首之前（跳过的空白也一并删掉），
/// 向右删到下一词尾（含尾随空白）。行首/文首/文末自然停止。
void CodeEditor::erase_word(bool backward) {
  if (read_only_) return;
  if (has_selection()) {
    push_undo(false);
    delete_selection();
    notify_change();
    return;
  }
  if (backward) {
    if (cursor_ == 0) return;
    std::size_t begin = cursor_;
    while (begin > 0 && !is_word_char(text_[utf8_prev(text_, begin)])) begin = utf8_prev(text_, begin);
    while (begin > 0 && is_word_char(text_[utf8_prev(text_, begin)])) begin = utf8_prev(text_, begin);
    if (begin == cursor_) return;
    push_undo(false);
    text_.erase(begin, cursor_ - begin);
    cursor_ = begin;
    anchor_ = begin;
  } else {
    if (cursor_ >= text_.size()) return;
    std::size_t end = cursor_;
    // 已在词首：直接吃掉该词；否则先跨过空白再吃（与 `move_word` 向右同族）。
    if (!is_word_char(text_[end])) {
      std::size_t probe = end;
      while (probe < text_.size() && !is_word_char(text_[probe])) probe = utf8_next(text_, probe);
      // 后面已经没有词了（尾随空白）：把剩下的空白一并清掉，而不是“什么也不删”
      if (probe >= text_.size()) {
        push_undo(false);
        text_.erase(cursor_);
        notify_change();
        return;
      }
      end = probe;
    }
    while (end < text_.size() && is_word_char(text_[end])) end = utf8_next(text_, end);
    if (end == cursor_) return;
    push_undo(false);
          text_.erase(cursor_, end - cursor_);
  }
  notify_change();
}

/// 智能 Home（VSCode 同款两段式）：光标不在行首非空列 → 先跳到该列（对齐缩进后
/// 开始敲字的落点）；已在 → 跳列 0（真行首）。
/// 注：这是高频手感键——一次 Home 落在“代码开始处”而不被缩进空白卡住。
void CodeEditor::smart_home(bool extend) {
  const std::size_t line = line_of_index(cursor_);
  const auto [begin, end] = line_range(line);
  std::size_t head = begin;
  while (head < end && (text_[head] == ' ' || text_[head] == '\t')) ++head;
  const std::size_t target = cursor_ == head ? begin : head;
  cursor_ = target;
  if (!extend) anchor_ = cursor_;
}

void CodeEditor::erase_forward() {
  if (read_only_) return;
  if (has_selection()) {
    push_undo(false);
    delete_selection();
    notify_change();
    return;
  }
  if (cursor_ >= text_.size()) return;
  const std::size_t end = utf8_next(text_, cursor_);
  push_undo(true);
  text_.erase(cursor_, end - cursor_);
  notify_change();
}

auto CodeEditor::undo() -> bool {
  if (undo_stack_.empty()) return false;
  Snapshot snapshot = std::move(undo_stack_.back());
  undo_stack_.pop_back();
  redo_stack_.push_back(Snapshot{text_, cursor_, anchor_});
  text_ = std::move(snapshot.text);
  cursor_ = snapshot.cursor;
  anchor_ = snapshot.anchor;
  notify_change();
  return true;
}

auto CodeEditor::redo() -> bool {
  if (redo_stack_.empty()) return false;
  Snapshot snapshot = std::move(redo_stack_.back());
  redo_stack_.pop_back();
  undo_stack_.push_back(Snapshot{text_, cursor_, anchor_});
  text_ = std::move(snapshot.text);
  cursor_ = snapshot.cursor;
  anchor_ = snapshot.anchor;
  notify_change();
  return true;
}

void CodeEditor::transform_lines(std::size_t first_line, std::size_t last_line,
                                 const std::function<std::string(std::string_view)>& transform) {
  rebuild_spans();
  if (line_spans_.empty()) return;
  const std::size_t total = line_spans_.size();
  const std::size_t first = std::min(first_line, total - 1);
  const std::size_t last = std::min(last_line, total - 1);
  const std::size_t first_begin = line_spans_[first].first;
  const std::size_t last_end = line_spans_[last].second;

  std::string rebuilt;
  rebuilt.reserve(text_.size() + 64);
  rebuilt.append(text_, 0, first_begin);
  for (std::size_t line = first; line <= last; ++line) {
    const auto [begin, end] = line_spans_[line];
    rebuilt.append(transform(std::string_view(text_).substr(begin, end - begin)));
    if (line < last) rebuilt.push_back('\n');
  }
  rebuilt.append(text_, last_end, text_.size() - last_end);
  text_ = std::move(rebuilt);
  cursor_ = std::min(cursor_, text_.size());
  anchor_ = std::min(anchor_, text_.size());
  notify_change();
}

void CodeEditor::indent_selection(bool reverse) {
  if (read_only_) return;
  const auto [begin, end] = selection();
  const std::size_t first_line = line_of_index(begin);
  const std::size_t last_line = line_of_index(end);
  const std::string unit = indent_unit();
  push_undo(false);
  transform_lines(first_line, last_line, [&unit, reverse, this](std::string_view row) {
    if (reverse) {
      std::size_t remove = 0;
      while (remove < row.size() && remove < unit.size() && row[remove] == unit[remove]) ++remove;
      if (remove == 0 && !row.empty() && row.front() == '\t') remove = 1;
      return std::string(row.substr(remove));
    }
    std::string out;
    out.reserve(row.size() + unit.size());
    out.append(unit).append(row);
    (void)this;
    return out;
  });
}

auto CodeEditor::toggle_comment() -> bool {
  if (read_only_) return false;
  const auto spec = current_spec();
  if (!spec || spec->line_comment.empty()) return false;
  const std::string marker = spec->line_comment;
  const auto [begin, end] = selection();
  const std::size_t first_line = line_of_index(begin);
  const std::size_t last_line = line_of_index(end);

  rebuild_spans();
  bool all_commented = true;
  for (std::size_t line = first_line; line <= last_line && line < line_spans_.size(); ++line) {
    const auto [line_begin, line_end] = line_spans_[line];
    std::size_t index = line_begin;
    while (index < line_end && (text_[index] == ' ' || text_[index] == '\t')) ++index;
    if (text_.compare(index, marker.size(), marker) != 0) {
      all_commented = false;
      break;
    }
  }

  push_undo(false);
  transform_lines(first_line, last_line, [&marker, all_commented](std::string_view row) {
    std::size_t indent = 0;
    while (indent < row.size() && (row[indent] == ' ' || row[indent] == '\t')) ++indent;
    if (!all_commented) {
      if (row.empty()) return std::string{};
      std::string out;
      out.reserve(row.size() + marker.size() + 1);
      out.append(row.substr(0, indent)).append(marker).push_back(' ');
      out.append(row.substr(indent));
      return out;
    }
    std::size_t skip = indent + marker.size();
    while (skip < row.size() && row[skip] == ' ') ++skip;
    return std::string(row.substr(0, indent)) + std::string(row.substr(skip));
  });
  return true;
}

auto CodeEditor::select_next_occurrence() -> bool {
  rebuild_spans();
  if (text_.empty()) return false;

  // ① 无选中：先把光标处的词选中（这是 Ctrl+D 的第一次按下）。
  if (!has_selection()) {
    const auto [begin, end] = word_bounds(cursor_);
    if (begin == end) return false;  // 光标不在词上（空白/标点）——不冒充已处理
    // 光标回退一格时也能取到左边的词（与双击选词的观感一致）。
    const auto [left_begin, left_end] = word_bounds(cursor_ > 0 ? cursor_ - 1 : 0);
    if (left_begin < left_end && (begin == end || cursor_ == begin)) {
      anchor_ = left_begin;
      cursor_ = left_end;
    } else {
      anchor_ = begin;
      cursor_ = end;
    }
    mark_dirty();
    if (on_cursor_change) on_cursor_change();
    return true;
  }

  // ② 已有选中：从**选区末端**起向后找同一段文本，找到就挪过去；到文末则环绕。
  //
  // 字面比较（区分大小写）：Ctrl+D 的语义是“下一处**一模一样**的那段字”，
  // 大小写不同是另一处词，不该被吞进来。
  //
  // 比较起点用 `cursor_`（选区末端）而不是 `max(anchor,cursor)`：向后选时二者相同，
  // 向前选时也符合“继续往下找”的直觉（与主流编辑器一致）。
  const auto [sel_begin, sel_end] = selection();
  const std::string_view needle(text_.data() + sel_begin, sel_end - sel_begin);
  if (needle.empty()) return false;
  const std::size_t from = std::min(sel_end, text_.size());
  std::size_t hit = text_.find(needle, from);
  if (hit == std::string::npos) hit = text_.find(needle, 0);
  if (hit == std::string::npos) return false;
  // 环绕后可能又回到“就是当前这一处”（全文只此一处）：维持原选区返回 false，
  // 让调用方（状态栏/宿主）能如实报告“没有下一处”，而不是看着像执行成功。
  if (hit == sel_begin) return false;
  anchor_ = hit;
  cursor_ = hit + needle.size();
  mark_dirty();
  if (on_cursor_change) on_cursor_change();
  return true;
}

auto CodeEditor::move_lines(int delta) -> bool {
  if (read_only_ || delta == 0) return false;
  rebuild_spans();
  if (line_spans_.empty()) return false;
  const auto [sel_begin, sel_end] = selection();
  const std::size_t first = line_of_index(sel_begin);
  const std::size_t last = line_of_index(sel_end);
  const std::size_t total = line_spans_.size();
  // 越界不搬：到文档首还往上、到文档末还往下都如实返回 false
  // （静默“看似成功但没动”会让宿主的状态栏报出与实际相反的结论）。
  if (delta < 0 && first == 0) return false;
  if (delta > 0 && last + 1 >= total) return false;
  const std::size_t target = delta < 0 ? first - 1 : last + 1;

  // 搬的是**整行**（含行尾换行），这样中间那一段可以原样平移；
  // 两端的孤儿描述必须一起算清楚，否则会多/少一个空行（最容易错的一步）。
  const std::size_t block_begin = line_spans_[first].first;
  const std::size_t block_end = line_spans_[last].second;
  const std::size_t target_begin = line_spans_[target].first;
  const std::size_t target_end = line_spans_[target].second;

  std::string moved(text_, block_begin, block_end - block_begin);
  std::string neighbour(text_, target_begin, target_end - target_begin);
  // 光标/选区的新行号**在改动文本之前算定**：`rebuilt` 一赋回 `text_`，
  // 原来的行/列查询就落到新文本上了（最容易错的一步——会在改完后再"定位"到错的列）。
  const std::size_t cursor_line = line_of_index(cursor_);
  const std::size_t cursor_column = column_of(cursor_);
  const std::size_t anchor_line = line_of_index(anchor_);
  const std::size_t anchor_column = column_of(anchor_);

  std::string rebuilt;
  rebuilt.reserve(text_.size() + 1);
  if (delta < 0) {
    // [target][moved] 互换：把 moved 放到 target 前面
    rebuilt.append(text_, 0, target_begin);
    rebuilt.append(moved).push_back('\n');
    rebuilt.append(neighbour);
    rebuilt.append(text_, block_end, text_.size() - block_end);
  } else {
    rebuilt.append(text_, 0, block_begin);
    rebuilt.append(neighbour).push_back('\n');
    rebuilt.append(moved);
    rebuilt.append(text_, target_end, text_.size() - target_end);
  }
  push_undo(false);
  text_ = std::move(rebuilt);

  // 光标/选区跟着行走：**行号 ±1、列不变**（选中多行时整个块一起走）。
  const auto shift = [&](std::size_t line, std::size_t column) -> std::size_t {
    if (line < first || line > last) return index_at_column(std::min(line, line_count() - 1), column);
    return index_at_column(delta < 0 ? line - 1 : line + 1, column);
  };
  cursor_ = shift(cursor_line, cursor_column);
  anchor_ = shift(anchor_line, anchor_column);
  clamp_cursor();
  notify_change();
  return true;
}

// ————————————————————————————————————————————————————————————————————————————
// 几何
// ————————————————————————————————————————————————————————————————————————————

auto CodeEditor::line_height(const RenderContext& context) const -> float {
  // **行距倍数的唯一入口**：绘制、滚动、命中测试、内容高度全走这里，
  // 因此乘系数只在这一处——分散到各处必然会漏（实测同类缺陷：字号只接了一半路径）。
  return text_port_of(context).line_height(font_size()) * line_spacing_;
}

void CodeEditor::set_line_spacing(float spacing) {
  // 非法值忽略（与 `set_font_scale` 同姿态：静默接受 NaN/0 会让整个编辑器排版崩掉，
  // 而调用方从返回值看不到任何线索）。
  if (!std::isfinite(spacing) || spacing <= 0.0f) return;
  if (std::abs(line_spacing_ - spacing) < 0.001f) return;   // 相等早退（每帧调用不重建几何）
  line_spacing_ = spacing;
  mark_layout_dirty();   // 行高/滚动极限/内容高度全部依赖它
}

auto CodeEditor::gutter_width(const RenderContext& context) const -> float {
  if (!show_line_numbers_) return 0.0f;
  const TextPort& port = text_port_of(context);
  const std::size_t digits = std::to_string(std::max<std::size_t>(line_count(), 1)).size();
  float width = port.measure_width(std::string(digits, '0'), font_size(),
                                   text::FontRole::Monospace) + kGutterPadding * 2.0f;
  // **接受按钮单独占一列**（2026-12-08 用户口径）：不覆盖行号。
  //
  // 为何要单独留宽，而不是像早先那样“擦在行号上”：
  // 擦掉行号后用户就失去了定位参照（不知道这是第几行），
  // 而其字号与行号相同、位置也相同，看起来就像“行号变成了箭头”——
  // 在长文件里滚动时很难判断自己在哪。
  //
  // 这一列加在**靠正文的一侧**（行号外侧），命中与绘制同一几何。
  if (gutter_glyph_for_line_) width += gutter_action_width(context);
  return width;
}

auto CodeEditor::gutter_action_width(const RenderContext& context) const -> float {
  // 一列等宽字符的宽度（箭头是单个字符，留固定一列避免逐行抖动）。
  //
  // ⚠ 内边距取**小值**（2026-12-08 用户：列宽只需比按钮宽一点）：
  // 早先按 `kGutterPadding * 2`（= 24px）留，那些像素全是从正文宽度里扣的——
  // 而这一列实际只画一个箭头字符。左右各 2px 就够把字形与行号隔开。
  if (!gutter_glyph_for_line_) return 0.0f;
  const TextPort& port = text_port_of(context);
  constexpr float kActionSidePadding{2.0f};
  return port.measure_width("M", font_size(), text::FontRole::Monospace) +
         kActionSidePadding * 2.0f;
}

/// 指针形态**按位置细分**：正文给 I-beam，行号栏（gutter）给箭头。
///
/// 为何不能整个编辑器一律 Text：行号栏的作用是“选中整行/点断点”，
/// 它**不可编辑**。原生编辑器（VSCode/IDEA/Sublime）在这里都是箭头——
/// 显示 I-beam 会让人以为能在行号上打字。
///
/// ⚠ 用 `gutter_cache_` 而不是调 `gutter_width(context)`：`cursor_at` 的签名
/// 不带 `RenderContext`（指针查询发生在鼠标移动时，那时没有绘制上下文）。
/// 缓存由 `rebuild_line_geometry` 每帧写好，鼠标事件一定发生在某帧之后，
/// 所以读到的总上一帧的值——而 gutter 宽度只在行数位数变化时改变，
/// 这个滞后不可感知。
auto CodeEditor::cursor_at(math::Point point) const noexcept -> MouseCursor {
  // 滚动条优先：滚动条的语义是“拖着看另一个地方”，与正文的“定位字符”
  // 是两件事。旧实现里它落在 `bounds_` 内、被一律归为 `Text`——
  // 在滚动条上显示 I-beam，用户以为能在那里点出一个插入点（实测存在很久）。
  //
  // 几何来自**上一帧缓存**（`v_scroll_bar_rect`/`h_scroll_bar_rect` 会写）：
  // 与 gutter 同一条理由——`cursor_at` 拿不到 `RenderContext`（量不了文本宽），
  // 而鼠标事件一定发生在某帧之后，一帧的滞后在这里不可感知。
  if (!last_v_bar_rect_.is_empty() && last_v_bar_rect_.contains(point)) {
    return MouseCursor::Scroll;
  }
  if (!last_h_bar_rect_.is_empty() && last_h_bar_rect_.contains(point)) {
    return MouseCursor::Scroll;
  }
  if (show_line_numbers_ && in_gutter(point)) return MouseCursor::Arrow;
  return MouseCursor::Text;
}

void CodeEditor::rebuild_line_geometry_for_test() const {
  rebuild_tokens();
}

auto CodeEditor::token_line_count_for_test() const -> std::size_t {
  std::size_t count = 0;
  for (const auto& tokens : line_tokens_) {
    if (!tokens.empty()) ++count;
  }
  return count;
}

auto CodeEditor::rebuild_line_geometry(const RenderContext& context) const -> void {
  // 恢复视图状态后的**一次性**夹取：`restore_view_state` 在帧首泵里跑，
  // 那时行几何还没算（`max_scroll_y` 依赖行高与视口高），所以只能在这里做。
  // `mutable` 成员 + `const` 函数：夹取属于"计算正确显示状态"，不改语义状态。
  if (scroll_needs_clamp_) {
    scroll_needs_clamp_ = false;
    const_cast<CodeEditor*>(this)->clamp_scroll(context);
  }
  // **未扫完的高亮也必须进来**（2026-12-04）：
  //
  // 几何本身没变时这个函数是空操作（`geometry_dirty_` 短路），但
  // `rebuild_tokens` 可能还有“上次没扫完、本次接着扫”的活要干（时间预算截断）。
  // 旧写法的短路会把续扫永远阻断——实测大文件只在首帧扫了 2000 行就不动了。
  if (!geometry_dirty_ && !tokens_dirty_) return;
  rebuild_tokens();
  line_height_cache_ = text_port_of(context).line_height(font_size()) * line_spacing_;
  // **一行的几何从框架拿**（`ui::layout_text_line`）：墨迹落位、墨迹带范围
  // 全部由它给出，组件不再自己算偏移。
  //
  // 这里曾有一份组件自己的行盒推导（`line_block_offset` / `caret_top_cache_`）——
  // 那是**把框架该给的东西写在应用层**：同一件事在框架里被违反了三条路
  // （`Element::paint_text` 一条、按钮直接调 `centered_line_top` 一条、
  // 编辑器自己一条），结果修一处不动另一处。现统一到 `line_layout.hpp`。
  line_geometry_cache_ = ui::layout_text_line(text_port_of(context), font_size(), line_spacing_);
  gutter_cache_ = gutter_width(context);
  // ⚠ **不再在这里逐行量宽度**（2026-10-18，实测驱动）。
  //
  // 旧写法：把全部 `line_spans_` 走一遍、逐行 `measure_width`，求
  // `max_line_width_cache_`（只为横向滚动范围服务）。代价是
  // **O(总行数 × 行宽)**——而它在**每次文本变更**后都要重跑：
  // 打开 5465 行的 DESIGN.md 后每敲一个字符，单帧 paint 从 4.5ms 涨到 90ms
  //（实测：546 行 11.5ms / 1366 行 14.3ms / 5465 行 97.5ms，线性增长）。
  // 而这份值的用途只有横向滚动条与 max_scroll_x，根本不需要在“画这一帧”之前知道。
  // 所以改为**惰性**（`max_line_width(context)`），只在真要算横向范围时才走全表；
  // 它自身再带一层按文本版本号的缓存，编辑后第一次查询付一次、后续白拿。
  geometry_dirty_ = false;
}

auto CodeEditor::max_line_width(const RenderContext& context) const -> float {
  // 横向滚动范围专用（`content_width` / `max_scroll_x` 两个调用点）。
  //
  // ## 为何不能“一次编辑重量全部行”（2026-12-03 实测驱动）
  //
  // 滚动条绘制**每帧**都要这个值，而旧实现按世代号缓存：文本一变就整表重算。
  // 实测（40000 行 / 4MB C++）：单字符输入帧 **~1.5 秒**——全是这 40000 次
  // `measure_width`（而同一帧的真实绘制只有 2.7ms）。
  //
  // ## 现在：只维护“最宽行”
  //
  // 编辑只会改一行，而最大值的更新是**单调可判**的：
  //   · 新宽 > 当前最大 → 最大就是它（不必看其他行）；
  //   · 改的正是当前最宽行、且变短了 → **只有这一种情形需要全表重扫**；
  //   · 其余情形 → 最大不变，O(1)。
  // 一次性全量重建（换文件/换语言/行数大幅变化）走 `line_widths_valid_from_ == 0`。
  rebuild_line_geometry(context);
  const std::size_t total = line_spans_.size();
  if (line_widths_.size() != total) {
    line_widths_.resize(total, -1.0f);
    line_widths_valid_from_ = 0;
  }
  const TextPort& port = text_port_of(context);
  const auto width_of = [&](std::size_t line) -> float {
    const auto& [begin, end] = line_spans_[line];
    return port.measure_width(std::string_view(text_).substr(begin, end - begin), font_size(),
                              text::FontRole::Monospace);
  };
  // ⚠ **行数变了就不能只重量编辑点之后**：插/删行会让编辑点之后的**行号全部错位**，
  // 而 `line_widths_[i]` 存的是“第 i 行”的宽——这个对应关系已失效。
  // 所以判据是“行数与缓存表长一致”而不是“哪一行被改”（后者只对“行内改”成立）。
  const bool widths_aligned = line_widths_.size() == total && widths_line_count_ == total;
  // 何时只重量编辑行之后的：**行数没变**（纯行内编辑，行号不错位）。
  //
  // 注意 `widths_aligned` 为假时**并不需要全表重量**：只要缓存表长与当前行数一致
  // （`line_widths_.size() == total`），逐行“行号→宽”的对应关系仍然成立——
  // 唯一不确定的只是“哪些行被改过”，而那由 `line_widths_valid_from_` 给出。
  // 旧写法把 `widths_line_count_` 也纳入判据，于是**每次插入/删除行就整表重量**
  // （40001 行实测 1355ms，这是“输入一个字符 1.4 秒”的真正来源）。
  // —— 量哪些行 ——
  //
  // 三种情形（这张表决定了单帧代价是 O(1) 还是 O(行数)）：
  //   ① 未量过（`-1`）：量它。首次全量就是这条；
  //   ② **行数没变**（纯行内插入/删除字符）：只有编辑行可能变宽——
  //      所以 `dirty_from_line_` 之后的行**不必重量**（它们的行号与内容都没变）。
  //      这是大文件能亚毫秒的关键：旧写法从这里一直量到文件尾（40000 行 ≈ 1.4s）。
  //   ③ **行数变了**（插/删换行）：编辑点之后的行号整体偏移，
  //      宽表与行号的对应关系错位——必须从编辑行重量到表尾。
  //      这仍是 O(剩余行数)，但“敲回车”本来就是低频动作，且它之后的行数
  //      会与缓存表长对齐，后续编辑又回到情形②。
  const bool line_count_changed = widths_line_count_ != total;
  if (line_count_changed) {
    // 行数变了：编辑点之后的行号整体偏移。**但不必逐行重量**——
    // 插/删只影响“编辑点之后那一行起”的内容，而宽值本身是“每行内容的宽度”，
    // 与行号无关。真正需要重量的只是：
    //   · 编辑行（内容变了）；
    //   · 新插入的行（未量过）；
    // 其余行按**相对编辑点的位移**整段平移（O(行数) 的 memmove，微秒级）。
    //
    // 为何不去“换个思路直接重量”：整表量一遍在 40000 行下就是**1.3 秒**，
    // 而敲一次回车也会触发它（实测：Enter 帧 1374ms vs 普通输入 52ms）。
    const std::ptrdiff_t shift =
        static_cast<std::ptrdiff_t>(total) - static_cast<std::ptrdiff_t>(widths_line_count_);
    const std::size_t at = std::min(dirty_from_line_, line_widths_.size());
    std::vector<float> moved(total, -1.0f);
    // 编辑点之前：原样搬。
    for (std::size_t line = 0; line < at && line < line_widths_.size(); ++line) {
      moved[line] = line_widths_[line];
    }
    // 编辑点之后：按位移搬（`shift` 为正 = 插行，向后移；为负 = 删行，向前移）。
    for (std::size_t line = at + 1; line < line_widths_.size(); ++line) {
      const std::ptrdiff_t target = static_cast<std::ptrdiff_t>(line) + shift;
      if (target >= 0 && static_cast<std::size_t>(target) < total) {
        moved[static_cast<std::size_t>(target)] = line_widths_[line];
      }
    }
    line_widths_ = std::move(moved);
    // 编辑行与插入的新行都还没量：置 `-1`，由下面的补量循环处理。
    if (at < total) line_widths_[at] = -1.0f;
    if (shift > 0) {
      for (std::size_t line = at + 1; line <= at + static_cast<std::size_t>(shift) && line < total;
           ++line) {
        line_widths_[line] = -1.0f;
      }
    }
  }
  // 补量：把仍未量过的（`-1`）量一遍。正常编辑只有 1~2 行符合。
  for (std::size_t line = 0; line < total; ++line) {
    if (line_widths_[line] < 0.0f) line_widths_[line] = width_of(line);
  }
  (void)widths_aligned;
  line_widths_valid_from_ = total;
  widths_line_count_ = total;
  float widest = 0.0f;
  std::size_t widest_line = 0;
  for (std::size_t line = 0; line < total; ++line) {
    if (line_widths_[line] > widest) {
      widest = line_widths_[line];
      widest_line = line;
    }
  }
  widest_line_ = widest_line;
  max_line_width_cache_ = widest;
  max_width_generation_ = span_generation_;
  return max_line_width_cache_;
}

auto CodeEditor::text_origin(const RenderContext& context) const -> math::Point {
  rebuild_line_geometry(context);
  // ⚠ **必须含 `- scroll_x_`**：这是全部 x 坐标的量尺（`x_for_index` → 光标 /
  // 选区 / 查找高亮 / 缩进线 / 命中测试）。漏掉它的话正文会滚、而上述元素不滚
  //——用户报的“横向滚动光标偏移了”就是这个（文字滚了 384px，光标还停在原位）。
  return math::Point{bounds_.x + content_left_inset() + kGutterPadding - scroll_x_,
                     bounds_.y + kTopPadding - scroll_y_};
}

auto CodeEditor::content_left_inset() const noexcept -> float {
  // 行号栏在左 → 正文从“栏宽”之后开始；栏在右 → 正文从最左开始。
  //
  // 另加垂直滚动条：它跟行号栏去**相反的一侧**（见 `v_scroll_bar_rect`），
  // 所以栏在右时滚动条在左——正文必须再让出一条滚动条的宽，
  // 否则文字会被滑块盖住（静止时看不出，一拖动就显形）。
  const float bar_reserve = gutter_side_ == GutterSide::Right ? kScrollBarWidth + 2.0f : 0.0f;
  return (gutter_side_ == GutterSide::Left ? gutter_cache_ : 0.0f) + bar_reserve;
}

auto CodeEditor::content_right_inset() const noexcept -> float {
  // 行号栏在**右**时，正文右侧必须让出栏宽——否则行号会画在文字上面。
  //
  // ⚠ 这正是 2026-12-08 用户报的“行号与内容有重叠”的根因：
  // 并列差异里两栏的行号都贴中缝（左栏 `GutterSide::Right`），
  // 而正文此前只看 `content_left_inset()`（右栏时为 0）——
  // 于是正文从最左铺到最右，行号栏整列叠在文字上。
  return gutter_side_ == GutterSide::Right ? gutter_cache_ : 0.0f;
}

auto CodeEditor::gutter_left() const noexcept -> float {
  // 行号栏的左边界：栏在左就是 `bounds_.x`，栏在右则贴右缘。（两栏共用一套量尺，
  // 否则“看得见的行号”与“点中行号的命中区”会在右侧模式下错开一整栏宽。）
  return gutter_side_ == GutterSide::Left ? bounds_.x : bounds_.x + bounds_.width - gutter_cache_;
}

auto CodeEditor::gutter_columns(const RenderContext& context) const -> GutterColumns {
  // 行号在**外侧**、按钮列在**内侧**（靠正文）：
  //   GutterSide::Left  → [行号][按钮] 正文
  //   GutterSide::Right → 正文 [按钮][行号]
  // 两者共用同一套 x 计算，绘制与命中都读它，不会漂。
  GutterColumns columns;
  columns.action_w = gutter_action_width(context);
  const float inner_reserve = gutter_cache_ - columns.action_w;   // 行号实际可用的宽度
  if (gutter_side_ == GutterSide::Left) {
    columns.number_x = gutter_left();
    columns.action_x = gutter_left() + inner_reserve;
  } else {
    columns.action_x = gutter_left();
    columns.number_x = gutter_left() + columns.action_w;
  }
  return columns;
}

auto CodeEditor::line_number_at_row(std::size_t row) const -> std::size_t {
  // 三态与绘制完全一致（见 `paint_content` 里的“行号三态”注释）。
  // 装饰是**稀疏**的（只给需要隐藏/改号的行建档），所以先二分找它。
  if (row >= line_spans_.size()) return 0;
  std::size_t declared = 0;
  // `line_marks_` 按 `line` 升序（`set_line_decorations` 保证），二分即可。
  const auto it = std::lower_bound(
      line_marks_.begin(), line_marks_.end(), row + 1,
      [](const LineDecoration& decoration, std::size_t line) { return decoration.line < line; });
  if (it != line_marks_.end() && it->line == row + 1) declared = it->number;
  if (declared == kNoNumber) return 0;
  if (it != line_marks_.end() && it->line == row + 1 && it->mark == LineMark::Filler) return 0;
  return declared != 0 ? declared : row + 1;
}

auto CodeEditor::in_gutter(math::Point point) const noexcept -> bool {
  // 行号栏的命中区：按 `gutter_left()` 算，不假定它在左。
  // 两侧模式（并列差异的右栏把行号贴到左侧）时，旧写法「`x < bounds_.x + 栏宽`」
  // 会把**整段正文**当成行号区（光标变成箭头、点击变成选中整行）。
  if (!show_line_numbers_ || gutter_cache_ <= 0.0f) return false;
  return point.x >= gutter_left() && point.x < gutter_left() + gutter_cache_;
}

auto CodeEditor::content_height() const noexcept -> float {
  rebuild_spans();
  return static_cast<float>(line_spans_.size()) * line_height_cache_ + kTopPadding + kBottomPadding;
}

/// 垂直滚动上限的**唯一口径**（四处调用方共用，见头文件里的说明）。
///
/// 空白滚动开：上限 = 内容高 − 一个行盒。此时把 `scroll_y_` 推到上限，
/// 末行的行盒正好落在视口顶端（再往上留 `kTopPadding`，即末行的文字起点对齐视口顶）。
/// 关：上限 = 内容高 − 视口高（内容底边贴视口底，旧行为）。
///
/// ⚠ **内容装得下时上限恒为 0**（哪怕开了空白滚动）：
/// “把末行拖到顶部”只在**文件比视口长**时才有意义（否则整篇不到一屏，
/// 拖它只是把一小段文字在屏上乱推）；而这一条同时保住了另一个重要不变式——
/// “内容不溢出就不画滚动条”（否则每个两行小文件右侧都会多一条滑块）。
auto CodeEditor::max_scroll_y() const noexcept -> float {
  const float content = content_height();
  const float view = bounds_.height;
  if (content <= view) return 0.0f;
  if (scroll_beyond_) {
    const float line = line_height_cache_ > 0.0f ? line_height_cache_ : 1.0f;
    return std::max(0.0f, content - kTopPadding - line);
  }
  return std::max(0.0f, content - view);
}

void CodeEditor::set_scroll_beyond_last_line(bool value) {
  if (scroll_beyond_ == value) return;
  scroll_beyond_ = value;
  // 关上时要立即夹回去（否则视口会停在开时的合法位置、看起来“飘在空中”）。
  // 上限改用**本组件自己的** `max_scroll_y()`：不依赖 `RenderContext`（这里拿不到）。
  scroll_y_ = std::max(0.0f, std::min(scroll_y_, max_scroll_y()));
  mark_layout_dirty();
}

auto CodeEditor::content_width(const RenderContext& context) const -> float {
  return gutter_cache_ + max_line_width(context) + kGutterPadding * 2.0f;
}

auto CodeEditor::visible_line_range(const RenderContext& context) const
    -> std::pair<std::size_t, std::size_t> {
  const float height = line_height(context);
  rebuild_spans();
  const std::size_t total = line_spans_.size();
  if (height <= 0.0f || total == 0) return {0, total};
  const float top = scroll_y_ - kTopPadding;
  const float bottom = scroll_y_ + bounds_.height - kTopPadding;
  const auto first = static_cast<std::size_t>(std::max(0.0f, std::floor(top / height)));
  const auto last = static_cast<std::size_t>(std::max(0.0f, std::ceil(bottom / height)));
  return {std::min(first, total > 0 ? total - 1 : 0), std::min(last + 1, total)};
}

auto CodeEditor::expand_tabs(std::string_view row) const -> TabExpansion {
  TabExpansion expansion;
  expansion.map.resize(row.size() + 1);
  expansion.text.reserve(row.size() + 8);
  std::size_t column = 0;   // 逻辑列（码点）
  const std::size_t width = static_cast<std::size_t>(std::max(1, tab_width_));
  for (std::size_t index = 0; index < row.size();) {
    expansion.map[index] = expansion.text.size();
    const char raw = row[index];
    if (raw == '\t') {
      // 补到下一个制表位（至少一列：列 0 的 Tab 展开为 width 个空格）
      const std::size_t filler = width - (column % width);
      expansion.text.append(filler, ' ');
      column += filler;
      ++index;
      continue;
    }
    // 非 ASCII：整码点一起走（避免把一个多字节字符截成一个字节）
    const std::size_t next = (static_cast<unsigned char>(raw) < 0x80U) ? index + 1 : utf8_next(row, index);
    expansion.text.append(row.substr(index, next - index));
    expansion.map[next] = expansion.text.size();
    column += 1;
    index = next;
  }
  expansion.map[row.size()] = expansion.text.size();
  return expansion;
}

auto CodeEditor::v_scroll_bar_rect(const RenderContext& context) const -> math::Rect {
  if (bounds_.is_empty()) return {};
  // 内容未溢出时不画也不命中（否则空文档上下也会有一条可拖的条纹）。
  //
  // 判据用 `max_scroll_y()`（而不是“内容高 > 视口高”的裸式）：空白滚动开启后，
  // “能不能滚”由它统一回答（内容装得下时恒为 0）。写在这里而不是各处现算，
  // 保证“有滑块、滑块能拖到到底”与“能否滚动”是同一个事实。
  if (max_scroll_y() <= 0.0f || bounds_.height <= 0.0f) return {};
  const float reserve = max_scroll_x(context) > 0.5f ? kScrollBarWidth : 0.0f;
  // **垂直条放在没有行号栏的那一侧**（2026-12-08 用户口径）：
  //
  // 行号栏靠右时（并列差异的左栏），旧写法把滚动条放在 `bounds_.right()`，
  // 于是它正好压在行号列上——两者互相遮挡，行号看不清、滑块也不好拖。
  // 行号在哪边，滚动条就去另一边：这是编辑器的通例（行号与滚动条不抢同一条边）。
  const float bar_x = gutter_side_ == GutterSide::Right
                          ? bounds_.x
                          : bounds_.right() - kScrollBarWidth - 2.0f;
  return math::Rect{bar_x, bounds_.y, kScrollBarWidth,
                    std::max(1.0f, bounds_.height - reserve)};
}

auto CodeEditor::v_scroll_thumb_rect(const RenderContext& context) const -> math::Rect {
  const math::Rect track = v_scroll_bar_rect(context);
  if (track.width <= 0.0f) return {};
  const float total = content_height();
  if (total <= 0.0f) return {};
  const float thumb = std::max(24.0f, track.height * std::min(1.0f, track.height / total));
  const float travel = std::max(1.0f, track.height - thumb);
  // 滑块位置与拖动映射必须用**同一个上限**（`max_scroll_y`）：
  // 一个用“内容−视口”、另一个用“内容−行盒”时，滑块拖到底与实际到底差一屏。
  const float max_scroll = max_scroll_y();
  if (max_scroll <= 0.0f) return math::Rect{track.x, track.y, track.width, thumb};
  const float offset = std::clamp(scroll_y_ / max_scroll, 0.0f, 1.0f) * travel;
  return math::Rect{track.x, track.y + offset, track.width, thumb};
}

void CodeEditor::apply_v_scroll_drag(const RenderContext& context, float pointer_y) {
  const math::Rect track = v_scroll_bar_rect(context);
  if (track.width <= 0.0f) return;
  const float total = content_height();
  if (total <= 0.0f) return;
  const float thumb = std::max(24.0f, track.height * std::min(1.0f, track.height / total));
  const float travel = std::max(1.0f, track.height - thumb);
  const float local = std::clamp((pointer_y - track.y - v_drag_offset_) / travel, 0.0f, 1.0f);
  const float max_scroll = max_scroll_y();
  // **不碰光标**：滚动条的语义是“看另一个地方”，不是“把光标挪过去”。
  const float before_y = scroll_y_;
  scroll_y_ = local * max_scroll;
  mark_dirty();
  notify_scroll(scroll_x_, before_y);
}

auto CodeEditor::x_for_index(const RenderContext& context, std::size_t index) const -> float {
  rebuild_line_geometry(context);
  const std::size_t line = line_of_index(index);
  const std::size_t start = line_start(line);
  const std::size_t stop = std::min(index, text_.size());
  const std::string_view raw = std::string_view(text_).substr(start, stop - start);
  // **制表符按制表位展开后再量宽**：展开后与绘制同源（见 `expand_tabs`）。
  const TabExpansion expanded = expand_tabs(raw);
  const std::string_view prefix = expanded.text;
  // **字体角色必须与绘制一致**（Monospace）：漏传则落到接口默认的 Proportional，
  // 于是“量宽用比例字体、绘字用等宽字体”，光标/选择/查找高亮/缩进线全部对不上字，
  // 且偏移随列号线性累积（实测 45 列处偏 7.7px——用户报的“光标漂移”就是这个）。
  // 这条路径是全部 x 坐标的量尺：`paint_content` 的 pen 递推跟它同源，两者不能分家。
  return text_origin(context).x +
         text_port_of(context).measure_width(prefix, font_size(), text::FontRole::Monospace);
}

auto CodeEditor::index_at_point(const RenderContext& context, math::Point point) const -> std::size_t {
  rebuild_line_geometry(context);
  const float height = line_height(context);
  if (height <= 0.0f) return 0;
  const std::size_t line = line_of_index(0) + static_cast<std::size_t>(
                                                  std::max(0.0f, std::floor((point.y - bounds_.y - kTopPadding + scroll_y_) / height)));
  const auto [begin, end] = line_range(line);
  const TextPort& port = text_port_of(context);
  const float target = point.x - (bounds_.x + content_left_inset() + kGutterPadding - scroll_x_);
  if (target <= 0.0f) return begin;
  // **先展开制表符再逐字量宽**（与绘制/x_for_index 同一量尺）：
  // 直接把 `\t` 当字形去量会让命中在含 Tab 的行上整体错位。
  const TabExpansion expanded = expand_tabs(std::string_view(text_).substr(begin, end - begin));
  float width = 0.0f;
  std::size_t index = begin;
  while (index < end) {
    const std::size_t next = utf8_next(text_, index);
    const std::size_t from = expanded.map[index - begin];
    const std::size_t to = expanded.map[std::min(next, end) - begin];
    const float advance = port.measure_width(expanded.text.substr(from, to - from), font_size(),
                                             text::FontRole::Monospace);
    if (width + advance * 0.5f > target) return index;
    width += advance;
    index = next;
  }
  return end;
}

/// 鼠标位置落在第几行（不在文本区则 -1）。悬停底纹用（不进入内容缓存）。
auto CodeEditor::hover_line_at(const RenderContext& context, math::Point point) const -> int {
  rebuild_line_geometry(context);
  const float height = line_height_cache_;
  if (height <= 0.0f) return -1;
  if (point.y < bounds_.y + kTopPadding - scroll_y_) return -1;
  if (point.y > bounds_.bottom() - kBottomPadding) return -1;
  const auto line = static_cast<std::ptrdiff_t>(
      std::floor((point.y - bounds_.y - kTopPadding + scroll_y_) / height));
  if (line < 0) return -1;
  const auto total = static_cast<std::ptrdiff_t>(line_count());
  if (line >= total) return -1;
  return static_cast<int>(line);
}

/// 水平滚动条矩形（内容溢出时贴在文本区底部；否则为空）。
auto CodeEditor::h_scroll_bar_rect() const -> math::Rect {
  if (bounds_.is_empty()) return {};
  // 轨道横跨**正文区**（与文字/色块同一块区域）：
  // 起点 = 正文左界（含行号栏 / 左侧滚动条的让位），宽 = `content_band()`。
  const ContentBand band = content_band();
  if (band.width <= 0.0f) return {};
  return math::Rect{band.x, bounds_.bottom() - kScrollBarWidth - 2.0f, band.width,
                    kScrollBarWidth};
}

auto CodeEditor::max_scroll_x(const RenderContext& context) const -> float {
  const float widest = max_line_width(context);
  const float view_width = content_available_width() + kGutterPadding;
  return std::max(0.0f, widest + kGutterPadding - view_width + kGutterPadding +
                   kScrollBarWidth);
}

/// 水平条拖拽：指针 x 映到偏移（保留抓取点相对滑块左边的距离）。
/// 注：按「滑块行程比例」映射，而非把指针位置直接当偏移——否则滑块一到右端就自相矛盾。
void CodeEditor::apply_h_scroll_drag(const RenderContext& context, float pointer_x) {
  rebuild_line_geometry(context);
  const math::Rect track = h_scroll_bar_rect();
  const float max_x = max_scroll_x(context);
  if (track.width <= 0.0f || max_x <= 0.0f) return;
  const float view = std::max(1.0f, bounds_.width - gutter_cache_ - kGutterPadding);
  const float content = max_x + view;
  const float thumb_w = std::max(24.0f, track.width * std::min(1.0f, view / content));
  const float travel = std::max(1.0f, track.width - thumb_w);
  const float local = std::clamp((pointer_x - track.x - h_drag_offset_) / travel, 0.0f, 1.0f);
  scroll_x_ = local * max_x;
  mark_dirty();
}

auto CodeEditor::matching_bracket() const -> std::optional<std::pair<std::size_t, std::size_t>> {
  const auto bracket_at = [this](std::size_t index) -> char {
    if (index >= text_.size()) return '\0';
    const char raw = text_[index];
    return (raw == '(' || raw == ')' || raw == '[' || raw == ']' || raw == '{' || raw == '}') ? raw
                                                                                              : '\0';
  };
  const auto mate = [](char raw) -> char {
    switch (raw) {
      case '(': return ')';
      case ')': return '(';
      case '[': return ']';
      case ']': return '[';
      case '{': return '}';
      case '}': return '{';
      default: return '\0';
    }
  };
  // 配对搜索的**扫描上限**。
  //
  // 为何必须有上限（2026-12-03 实测驱动）：本函数在 `paint_content` 里每帧被调，
  // 而无上限时从光标处一直扫到文件尾——4MB / 40000 行的文件里，光标停在
  // 一个未配对的开括号上就要扫完整个文件。它是纯字节循环、**不产生任何绘制原语**，
  // 所以在原语剖析里完全看不到，而实际就是那次“输入一个字符 1.4 秒”的全部来源
  // （同一帧的真绘制只 2.7ms）。
  //
  // 取 20000 字节：跨文件夹的手写括号极少超过这个量级，而它把最坏单帧代价钉在
  // 亚毫秒（纯字节比较 ~20µs）。超出上限就不报配对——比“卡死”好。
  constexpr std::size_t kMaxBracketScan = 20000;
  // 光标左右两侧的括号都算（编辑器惯例）
  for (const std::size_t probe : {cursor_, cursor_ > 0 ? utf8_prev(text_, cursor_) : 0}) {
    const char raw = bracket_at(probe);
    if (raw == '\0') continue;
    const char closing = mate(raw);
    const bool forward = (raw == '(' || raw == '[' || raw == '{');
    const std::size_t limit = std::min(text_.size(), probe + kMaxBracketScan);
    std::int64_t depth = 0;
    if (forward) {
      for (std::size_t index = probe; index < limit; ++index) {
        const char current = text_[index];
        if (current == raw) {
          ++depth;
        } else if (current == closing) {
          --depth;
          if (depth == 0) return std::pair{probe, index};
        }
      }
    } else {
      std::size_t index = probe == 0 ? 0 : probe;
      const std::size_t lower = probe > kMaxBracketScan ? probe - kMaxBracketScan : 0;
      while (true) {
        const char current = text_[index];
        if (current == raw) {
          ++depth;
        } else if (current == closing) {
          --depth;
          if (depth == 0) return std::pair{probe, index};
        }
        if (index <= lower) break;
        index = utf8_prev(text_, index);
      }
    }
    return std::nullopt;
  }
  return std::nullopt;
}

void CodeEditor::ensure_cursor_visible(const RenderContext& context) {
  rebuild_line_geometry(context);
  const float height = line_height(context);
  const float cursor_y = static_cast<float>(line_of_index(cursor_)) * height;
  const float view_height = std::max(0.0f, bounds_.height - kTopPadding - kBottomPadding);
  if (cursor_y - kTopPadding < scroll_y_) {
    scroll_y_ = std::max(0.0f, cursor_y - kTopPadding);
  } else if (cursor_y + height > scroll_y_ + view_height) {
    scroll_y_ = cursor_y + height - view_height + kTopPadding;
  }
  // 水平方向：保证光标可见
  //
  // ⚠ `x_for_index` 已经含 `- scroll_x_`（走 `text_origin`），所以这里要把它
  // **加回去**得到“无滚动时的列位置”。旧写法直接减基准点，而 `x_for_index`
  // 那时不含滚动——两边改一处就会变成 `width - 2*scroll_x` 的错值，
  // 表现为“横向滚完后光标突然跑掉/消失”。
  const float gutter_right_now = show_line_numbers_ ? gutter_cache_ : 0.0f;
  const float caret_view_x = x_for_index(context, cursor_) - (bounds_.x + gutter_right_now + kGutterPadding);
  const float view_width = content_available_width();
  if (caret_view_x < 0.0f) {
    scroll_x_ = std::max(0.0f, scroll_x_ + caret_view_x - 8.0f);
  } else if (caret_view_x > view_width) {
    scroll_x_ = scroll_x_ + caret_view_x - view_width + 8.0f;
  }
  // 统一夹取：光标在文末时 `scroll_y_` 不得把视口推过内容底（否则最后几行全白）
  clamp_scroll(context);
}

void CodeEditor::set_scroll_offset(float x, float y) {
  scroll_x_ = std::max(0.0f, x);
  scroll_y_ = std::max(0.0f, y);
  mark_scroll_dirty();
}

/// 上下标量滚动夹取（垂直/水平共用一处）——`scroll_to_line`/滚轮/动作面全部经此。
///
/// 之前只有滚轮路径做了夹取，`scroll_to_line` 直接赋值 `line * line_height`：
/// 超过内容高度时画出**空白屏**（视口越过最后一行、什么都不显示）——
/// 这是控制通道 `scroll_to_line` 与示例“跳转到行”都踩得到的真缺陷。
void CodeEditor::clamp_scroll(const RenderContext& context) {
  const float max_y = max_scroll_y();
  scroll_y_ = std::clamp(scroll_y_, 0.0f, max_y);
  const float view_width = content_available_width() + kGutterPadding;
  const float max_x = std::max(0.0f, content_width(context) - gutter_cache_ - kGutterPadding * 2.0f -
                                         view_width + kScrollBarWidth);
  scroll_x_ = std::clamp(scroll_x_, 0.0f, max_x);
}

void CodeEditor::scroll_by(float dx, float dy) {
  const float before_x = scroll_x_;
  const float before_y = scroll_y_;
  scroll_x_ = std::max(0.0f, scroll_x_ + dx);
  scroll_y_ = std::max(0.0f, scroll_y_ + dy);
  mark_scroll_dirty();
  notify_scroll(before_x, before_y);
}

void CodeEditor::scroll_to_line(std::size_t line) {
  const std::size_t clamped = std::min(line == 0 ? 0 : line - 1, line_count() - 1);
  const float before_y = scroll_y_;
  // 夹到**同一口径**的上限：不夹时末几行会把视口推过内容底（旧缺陷，画白屏）。
  // 开了空白滚动后上限不再是“内容−视口”，因此不能再让 `clamp_scroll`（需 context）
  // 独自负责——`scroll_to_line` 自身就是完整的一步。
  scroll_y_ = std::min(static_cast<float>(clamped) * line_height_cache_, max_scroll_y());
  mark_scroll_dirty();
  notify_scroll(scroll_x_, before_y);
}

auto CodeEditor::first_visible_line(const RenderContext& context) const -> std::size_t {
  rebuild_line_geometry(context);
  const float height = line_height_cache_;
  if (height <= 0.0f) return 1;
  // 取 ceil：问的是“用户看到的第一行”，而不是“完全未被上边缘切到的第一行”。
  // `scroll_to_line(n)` 后本值应正好是 n（测试钉死这条口径）。
  const float top = std::max(0.0f, scroll_y_ - kTopPadding);
  const auto first = static_cast<std::size_t>(std::ceil(static_cast<double>(top / height)));
  // 空白滚动开启时，视口第一行可能比末行还靠后（末行已贴在顶部、下面全是空白）。
  // 此时“第一可见行”就是末行——夹到 `line_count()-1`，不能报出一个不存在的行号。
  return std::min(first, line_count() - 1) + 1;
}

auto CodeEditor::visible_line_count(const RenderContext& context) const -> std::size_t {
  rebuild_line_geometry(context);
  const float height = line_height_cache_;
  if (height <= 0.0f) return line_count();
  const auto count = static_cast<std::size_t>(std::max(1.0f, bounds_.height / height));
  return std::max<std::size_t>(1, count);
}

auto CodeEditor::caret_offset_x(const RenderContext& context) const -> float {
  return x_for_index(context, cursor_) - bounds_.x;
}

auto CodeEditor::caret_screen_rect() const noexcept -> math::Rect {
  if (bounds_.is_empty() || line_height_cache_ <= 0.0f) return math::Rect{};
  const std::size_t line = line_of_index(cursor_);
  const float row_top = bounds_.y + kTopPadding - scroll_y_ + static_cast<float>(line) * line_height_cache_;
  const std::size_t line_begin = line < line_spans_.size() ? line_spans_[line].first : 0;
  const std::size_t column = cursor_ >= line_begin ? cursor_ - line_begin : 0;
  // 列 → 像素：按**平均字宽**估（`max_line_width_cache_` 是整篇最长行的宽度，
  // 拿它算单列会偏差很大）。等宽字体下"一个字符约 0.6 个字号"是稳定近似——
  // 弹层定位差几像素无妨（它本来就贴在光标下方，不是精确锚定到字符）。
  const float char_width = std::max(4.0f, font_size() * 0.6f);
  // 本函数无 `RenderContext`（`noexcept`、供宿主在任意时点调），
  // 不能走 `text_origin(context)`，只能就地算——
  // 公式必须与 `text_origin` 一致（含 `- scroll_x_`），否则横向滚动后会偏。
  const float x = bounds_.x + content_left_inset() + kGutterPadding - scroll_x_ +
                  static_cast<float>(column) * char_width;
  return math::Rect{x, row_top, std::max(1.0f, char_width), line_height_cache_};
}

auto CodeEditor::last_visible_line(const RenderContext& context) const -> std::size_t {
  const std::size_t first = first_visible_line(context);
  const std::size_t count = visible_line_count(context);
  return std::min(first + count - 1, line_count());
}

// ————————————————————————————————————————————————————————————————————————————
// 布局与绘制
// ————————————————————————————————————————————————————————————————————————————

void CodeEditor::measure(const RenderContext& context, const Constraints& constraints) {
  const float height = text_port_of(context).line_height(font_size());
  const float rows = std::min(static_cast<float>(line_count()), 24.0f);
  const float natural_height = rows * height + kTopPadding + kBottomPadding;
  measured_ = math::Size{constraints.max_width, std::min(constraints.max_height, std::max(80.0f, natural_height))};
  (void)context;
}

void CodeEditor::arrange(const RenderContext& context, math::Rect rect) {
  bounds_ = rect;
  geometry_dirty_ = true;
  // 行高缓存可能在本次 arrange 之前已由绘制填过；若还没有，这儿补上
  // （仅当上下文有可用文本端口时——属性面的视口推算依赖它，见 get_property）。
  if (line_height_cache_ <= 0.0f && context.text != nullptr) {
    line_height_cache_ = context.text->line_height(font_size()) * line_spacing_;
  }
  (void)context;
}

// ————————————————————————————————————————————————————————————————————————————
// 诊断装饰（LSP 阶段 3）
// ————————————————————————————————————————————————————————————————————————————

void CodeEditor::set_diagnostics(std::vector<DiagnosticMark> marks) {
  // 排序（按起点）：绘制与命中都依赖有序——乱序输入不该让下面每条查询自己排。
  std::sort(marks.begin(), marks.end(),
            [](const DiagnosticMark& a, const DiagnosticMark& b) {
              if (a.begin != b.begin) return a.begin < b.begin;
              return a.end < b.end;
            });
  diagnostics_ = std::move(marks);
  hover_diagnostic_index_.reset();   // 内容换了：旧的悬浮指向可能已越界
  mark_layout_dirty();
  mark_dirty();
}

void CodeEditor::clear_diagnostics() {
  diagnostics_.clear();
  hover_diagnostic_index_.reset();
  mark_layout_dirty();
  mark_dirty();
}

auto CodeEditor::severity_on_line(std::size_t line) const -> std::optional<DiagnosticSeverity> {
  if (diagnostics_.empty() || line >= line_spans_.size()) return std::nullopt;
  const auto [line_begin, line_end] = line_spans_[line];
  std::optional<DiagnosticSeverity> worst{};
  for (const auto& mark : diagnostics_) {
    if (mark.begin >= line_end && line_end > line_begin) break;   // 已过本行（有序）
    // 与本行区间相交（空范围诊断按它所在行算）。
    const bool inside = mark.begin >= line_begin && mark.begin < line_end;
    const bool covers = mark.begin <= line_begin && mark.end >= line_end;
    if (!inside && !covers) continue;
    if (!worst.has_value() || static_cast<int>(mark.severity) < static_cast<int>(*worst)) {
      worst = mark.severity;
    }
  }
  return worst;
}

auto CodeEditor::diagnostic_at(std::size_t offset) const -> const DiagnosticMark* {
  // 取**最具体**的一条：诊断常嵌套（外层语法错、内层语义错），鼠标停在内层时
  // 用户想看到的是内层那条（与 VSCode 一致）。
  //
  // "更具体"的定义有坑：**空范围（整行）诊断不算具体**——它覆盖整行却没有明确的
  // 字符区间，若按"范围长度最小"排序，一个 0 长度的整行警告会**盖掉**同行的
  // 具体错误（实测：`missing` 上的错误被整行警告顶掉，因为 0 < 7）。
  // 规则：有区间的优先于空区间的；都有区间时取更短的。
  const DiagnosticMark* best = nullptr;
  const auto specificity = [](const DiagnosticMark& mark) -> std::size_t {
    if (mark.end == mark.begin) return std::numeric_limits<std::size_t>::max();   // 最不具体
    return mark.end - mark.begin;
  };
  for (const auto& mark : diagnostics_) {
    if (mark.begin > offset) break;   // 有序：后续都更靠后
    const bool hit = offset >= mark.begin && (offset < mark.end || mark.end == mark.begin);
    if (!hit) continue;
    // 注意：`specificity` 大 = 不具体，所以这里取小的。
    if (best == nullptr || specificity(mark) < specificity(*best)) best = &mark;
  }
  return best;
}

auto CodeEditor::diagnostic_at_point(const RenderContext& context, math::Point point) const
    -> const DiagnosticMark* {
  if (bounds_.is_empty() || !bounds_.contains(point)) return nullptr;
  return diagnostic_at(index_at_point(context, point));
}

void CodeEditor::set_hover_diagnostic(const DiagnosticMark* mark) {
  if (mark == nullptr) {
    if (hover_diagnostic_index_.has_value()) {
      hover_diagnostic_index_.reset();
      mark_dirty();
    }
    return;
  }
  for (std::size_t index = 0; index < diagnostics_.size(); ++index) {
    if (&diagnostics_[index] == mark) {
      if (!hover_diagnostic_index_.has_value() || *hover_diagnostic_index_ != index) {
        hover_diagnostic_index_ = index;
        mark_dirty();
      }
      return;
    }
  }
}

void CodeEditor::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty()) return;
  if (std::getenv("ST_SKIP_EDITOR_PAINT") != nullptr) return;   // 二分探针
  // **每帧先清掉行内动作的命中区**（2026-12-08 实测驱动）：
  // 它只在“真的画在了悬浮行上”时由下面的行循环重新写入。
  // 不先清的话，鼠标离开行号栏后 `hover_line_` 变 -1、不再画箭头，
  // 但上一帧的矩形还在——点击那块空白行号会**静默地接受一个差异**。
  gutter_action_rect_ = math::Rect{};
  const SyntaxPalette& syntax = context.theme.syntax();
  const Palette& colors = context.theme.colors();
  rebuild_line_geometry(context);
  const TextPort& port = text_port_of(context);
  const float height = line_height_cache_;
  if (height <= 0.0f) return;

  canvas.push_clip_rect(bounds_);
  // 正文绘制的**左边界**（行号栏右缘）：横向滚动时正文不能滑到行号下面。
  //
  // `origin_x` 含 `- scroll_x_`，滚到后面时文字会跑到行号栏区域。
  // 按需求：“编辑器滚动横向时不要滚动到行号下”。
  // 实际裁剪在 `draw_span` 里（只包正文，不包行号）——见那里的说明。
  // 正文裁剪区的**左边界**：
  //  ・行号栏在左 → 栏的右缘（正文不能画到行号下方）；
  //  ・行号栏在右 → 就是 `bounds_.x`（正文占整幅左侧，行号在右边不遮住正文）。
  //
  // ⚠ 不能一律用 `gutter_left() + gutter_cache_`（2026-12-08 实测）：
  // 行号栏在右时那个值等于 `bounds.x + width`，裁剪区宽度为 0
  //——**整栏正文全被裁掉**（画面只剩行号与装饰色块，属性面一切正常）。
  const float gutter_right = show_line_numbers_ ? bounds_.x + content_left_inset() : bounds_.x;
  // 正文裁剪区的**右界**：行号栏在右时必须扣掉那一栏，否则文字画在行号上面。
  // （用户 2026-12-08 截图报的“行号与内容有重叠”就是这个：
  //  并列差异的左栏走 `GutterSide::Right`，而裁剪区右界一直是 `bounds_.right()`。）
  const float content_clip_right = bounds_.right() - content_right_inset();
  // **与 `x_for_index` 同一量尺**：绘制与光标/选区/命中都读 `text_origin`，
  // 两边各写一份公式就会漂（历史上“光标偏了 7.7px”就是这么来的）。
  const math::Point text_start = text_origin(context);
  const float origin_x = text_start.x;
  const float origin_y = text_start.y;

  // 行号槽底：**与编辑区（内容区）同色**。
  //
  // 与 `Element::apply_surface` 的 `Surface::Content` 分支**同一判定**（都取
  // `code_bg`）——两处曾经各自推导过背景，结果亮色下行号栏成了一条深灰竖带
  // （实测 #DCDCE5 vs 编辑区纯白）。现两边共用同一个 token，不可能再漂。
  const auto content_bg = colors.code_bg;
  if (show_line_numbers_ && gutter_cache_ > 0.0f) {
    canvas.fill_rect(math::Rect{gutter_left(), bounds_.y, gutter_cache_, bounds_.height},
                     raster::Paint::solid(content_bg), 0.0f);
  }

  const auto [first_line, last_line] = visible_line_range(context);
  // 横向滚动的裁剪在**正文绘制处**（`draw_span`）做，不在这一层：
  // 行号 / 当前行底色 / gutter 竖条与正文在同一个 for 循环里交织，
  // 在这一层一刀切会把行号也裁掉（实测：行号整列消失）。
  // 记下本帧的可见行范围（1 起）供宿主在帧首取用（`visible_line_range_now()`）。
  last_visible_first_ = first_line + 1;
  last_visible_last_ = last_line + 1;
  // **一行的几何全部从框架拿**（`ui::LineGeometry`，见 `line_layout.hpp`）。
  //
  // 三个量都相对**行盒顶**，所以每行只需 `row_top + 它`：
  //   `origin_y`   → 文字绘制的落位（`TextPort::draw` 收的就是这个）
  //   `ink_top`    → 高亮带/光标/缩进参考线的顶
  //   `ink_height` → 上述元素的高度
  //
  // 本组件**不再自己算任何偏移**。这里曾有一组组件自己的推导，逐项被用户报出来的：
  // ① “行间距全在行下方”→ 行距增量只加在盒底；
  // ② “背景和光标还是偏下”→ 高亮带撑满行盒（22.77）而一行代码的墨迹只有 ~15px，
  //    文字上方必然空一截；
  // ③ 两者都是为了补框架缺位而在应用层打的补丁（违反“框架问题不在应用层修”）。
  // 现统一为：带**贴合墨迹**（`ink_top`/`ink_height`），文字按 `origin_y` 落位。
  const ui::LineGeometry line_geometry = line_geometry_cache_;  const float text_offset = line_geometry.origin_y;   // 向后兼容的名字（本函数内部）
  const float band_top = line_geometry.ink_top;
  const float band_height = line_geometry.ink_height;
  const std::size_t current = line_of_index(cursor_);
  // 行号栏宽**循环外算一次**：差异带/底色每行都要用，而它基于 `context`
  // （文本度量），不能读 `gutter_cache_`（那个值在本帧可能还没更新——见下方差异带处）。
  const float gutter_now_px = show_line_numbers_ ? gutter_width(context) : 0.0f;
  // 正文条带几何（悬停/当前行/差异带/选择/行内区间全用它）——
  // **一律用刚算出的 `gutter_now_px`**，不读 `gutter_cache_`（它可能滞后一帧）。
  const float band_left_now =
      gutter_side_ == GutterSide::Left ? bounds_.x + gutter_now_px : bounds_.x;
  const float band_width_now = std::max(0.0f, bounds_.width - gutter_now_px);
  const auto [sel_begin, sel_end] = selection();
  const auto brackets = focused_ ? matching_bracket() : std::nullopt;
  // —— 光标闪烁（协议见 `include/st/ui/blink.hpp`）——
  //
  // 闪烁状态在**帧首**（`on_time_advance`）已经推进过、损坏区也已上报到根；
  // 这里只读“本帧该不该画”。
  //
  // 为何不再在这里 `tick`：本节早先是唯一的推进点，而它跑在**绘制阶段**——
  // 而“本帧要重绘哪一块”在帧首（`collect_tree_damage`）就已经定下了。
  // 于是翻转帧的损坏区只能落到下一帧，当前帧落进「损坏区为空 → 整帧」兜底：
  // 实测 gbcode 静止时每 500ms 一帧 47ms 全量重绘。
  const bool caret_blinking = focused_ && !read_only_;
  bool caret_visible_now = true;
  if (caret_blinking) {
    // 兜底：若帧首那次推进被跳过（元素当时无唤醒点——如刚聚焦），这里补一次。
    // 两次读的是同一个 `context.time_seconds`，`BlinkCursor` 对同刻重复 tick 幂等。
    if (caret_blink_.last_visible() < 0 || wake_at() < 0.0) {
      const BlinkState blink = caret_blink_.tick(context.time_seconds, *this);
      caret_visible_now = blink.visible;
      if (blink.needs_damage()) {
        const float caret_x = x_for_index(context, cursor_);
        const float row_top = origin_y + static_cast<float>(current) * height;
        record_damage_rect(math::Rect{caret_x - 2.0f, row_top + band_top,
                                       kCursorWidth + 4.0f, band_height});
      }
    } else {
      caret_visible_now = caret_blink_.last_visible() == 1;
    }
  } else {
    caret_blink_.reset();
  }

  for (std::size_t line = first_line; line < last_line && line < line_spans_.size(); ++line) {
    const float row_top = origin_y + static_cast<float>(line) * height;
    const auto [begin, end] = line_spans_[line];
    const std::string_view row = std::string_view(text_).substr(begin, end - begin);
    // **本行所有 x 坐标的唯一量尺**：制表符先展开、所有偏移经 `expanded.map` 换算。
    // 选择/命中高亮/缩进参考线/token 递推各自量宽都会因 `\t` 而错位，
    // 统一到这一处后它们天然同源。
    const TabExpansion expanded = expand_tabs(row);
    const auto x_at = [&](std::size_t offset) -> float {
      const std::size_t at = std::min(offset, row.size());
      const std::size_t mapped = expanded.map[at];
      return origin_x + port.measure_width(std::string_view(expanded.text).substr(0, mapped),
                                           font_size(), text::FontRole::Monospace);
    };

    // 悬停行底纹（最淡的一层；当前行与选择压在它上面）
    if (static_cast<int>(line) == hover_line_ && line != current) {
      const ContentBand band{band_left_now, band_width_now};
      if (band.width > 0.0f) {
        canvas.fill_rect(math::Rect{band.x, row_top + band_top, band.width, band_height},
                         raster::Paint::solid(colors.surface_alt), 0.0f);
      }
    }

    // —— 行装饰（差异视图 / Git gutter）——
    //
    // 顺序刻意如此：装饰带在**悬停底纹之上**、当前行底色**之下**——
    // 三层同时存在时，“光标在哪一行”仍应是一眼可见的那一层（当前行带是主题
    // 专门为此选的强色），而增/删色只作底；反过来会被行带盖成一片，
    // 用户在差异视图里就分不清“我正在看哪一行”。
    const LineDecoration* decoration = nullptr;
    // ⚠ 索引差一：循环里的 `line` 是 **0 基**，而装饰按**人读的 1 起行号**指定
    //（与 `goto_line`/`diagnostic` 的属性面同一套坐标系）。
    const std::size_t line_number = line + 1;
    if (line_number < line_mark_index_.size() && line_mark_index_[line_number] != 0) {
      decoration = &line_marks_[line_mark_index_[line_number] - 1];
    }
    if (decoration != nullptr && decoration->mark != LineMark::None) {
      math::Color ink{};
      bool use_ink = true;
      switch (decoration->mark) {
        case LineMark::Added:
        case LineMark::Modified: ink = syntax.inserted; break;
        case LineMark::Removed: ink = syntax.deleted; break;
        case LineMark::Filler: {
          // 对齐填充行：用**远弱一档**的底（它是“这里没有内容”，不是“这里有改动”）——
          // 与真实行同强度会让人以为对方多了一段内容。
          ink = colors.surface_alt.with_alpha_f(0.45F);
          break;
        }
        case LineMark::None: use_ink = false; break;
      }
      if (use_ink) {
        // 带**撑满行盒**（`0 .. height`），与选择底色同一口径：
        // 差异带是一条连续的条带，用行带（`ink_top/ink_height`）会在行间留缝，看着像“条纹”。
        //
        // ⚠ 宽度**不含行号栏**（2026-12-08 用户截图）：并列差异的行号贴中缝，
        // 带子铺满全宽时会把行号列一起染色，看上去就是“高亮压到了行号下面”。
        //
        // 边界用 `gutter_left()`——行号栏**自己绘制时用的同一个量**。
        // 早期版本用 `content_left_inset()`，它依赖 `gutter_cache_`，
        // 而横向滚动后的某几帧该值会为 0，于是带子整条盖到行号栏（实测踩到）。
        // 边界**现场重算**，不读 `gutter_cache_`。
        //
        // ⚠ 这正是“高亮压到行号下面”没被彻底修掉的真因（2026-12-08，用户三次截图）：
        // `gutter_cache_` 由 `rebuild_line_geometry` 写，而本函数在 **首帧**
        // 与**横向滚动那一帧**里会以旧值（0）跑到这里——于是 row1 的带子从
        // `bounds_.x` 开始，正好盖住行号列；后续行才用上 66.5。
        // 现象就是“只有第一行被染色”，极容易误判成行内区间。
        const float band_x = gutter_side_ == GutterSide::Left ? bounds_.x + gutter_now_px
                                                              : bounds_.x;
        const float band_w = std::max(0.0f, bounds_.width - gutter_now_px);
        if (band_w > 0.0f) {
          canvas.fill_rect(math::Rect{band_x, row_top, band_w, height},
                           raster::Paint::solid(ink.with_alpha_f(0.16F)), 0.0f);
        }
        // ⚠ **不要给行号栏也铺一层差异底色**（2026-12-08 用户两次截图指出）：
        //
        // 早先这里跟着正文又画了一条 `gutter_left() .. gutter_cache_` 的染色，
        // 理由是“差异带要视觉上连续”。但行号是靠中缝时的定位参系，
        // 一染色就变成了“高亮块盖在行号下面”——行号本身也看不清了。
        // 用户口径：**行号区保持干净**，差异只体现在正文区与槽内竖条。
        if (show_line_numbers_ && gutter_cache_ > 0.0f && decoration->gutter_bar) {
          // 槽内竖条：贴 gutter 的**外侧**（远离正文那一侧）的 3px 实心条。
          //
          // 为何靠外：靠内会与“接受箭头列”挤在同一侧（那列就在内边），
          // 两者叠在一起时分不清“这行改了”与“这里可以接受”。
          // 行号在左时竖条贴最左，行号在右时贴最右——两栏各自贴自己那一侧的外缘。
          const float bar_x = gutter_side_ == GutterSide::Left ? gutter_left()
                                                                : gutter_left() + gutter_cache_ - 3.0f;
          canvas.fill_rect(math::Rect{bar_x, row_top, 3.0f, height},
                           raster::Paint::solid(ink), 0.0f);
        }
      }
    }


    // 当前行底色（只铺**正文区**）。
    //
    // ⚠ 不给行号槽铺底（2026-12-08 用户口径）：早先这里额外画了一条
    // `gutter_left() .. gutter_cache_` 的当前行底色（模仿 VSCode 的“我在哪一行”指示）。
    // 但行号栏同时又承载接受箭头与差异竖条，叠上底色后：
    //   ① 差异色带看不出边界（用户报的“高亮压到行号下面”就是这个叠加）；
    //   ② 行号数字对比度下降。
    // 现在行号区**恒定干净底**，当前行只靠正文区那条底色标识。
    if (line == current) {
      const ContentBand band{band_left_now, band_width_now};
      if (band.width > 0.0f) {
        canvas.fill_rect(math::Rect{band.x, row_top + band_top, band.width, band_height},
                         raster::Paint::solid(syntax.current_line), 0.0f);
      }
    }

    // 查找命中高亮（先于选择：选中态压在命中态上）
    if (find_enabled_ && !find_matches_.empty()) {
      // 只遍历**本行**的命中（见 `find_line_ranges_` 的说明：
      // 旧写法是每行扫全部命中，命中数 100 万时单帧 paint 涨 4.2 倍）。
      const auto [hit_first, hit_last] = find_range_of_line(line);
      for (std::size_t m = hit_first; m < hit_last; ++m) {
        const auto& [hit_begin, hit_end] = find_matches_[m];
        // 与该行有交集才画（跨行命中时这里仍会过滤，是安全网）。
        if (hit_end <= begin || hit_begin >= end) continue;
        const std::size_t from = std::max(hit_begin, begin);
        const std::size_t to = std::min(hit_end, end);
        const float x0 = x_at(from - begin);
        const float x1 = x_at(to - begin);
        // 查找命中：底色 + 当前命中补一圈**不透明描写**。
        //
        // 为何需要描写（用户口径：完整对齐 VSCode 2026 两套配色）：
        // 两档底色都是低不透明度的蓝（亮色 10% / 25%、暗色 15% / 17%），
        // 在代码底上只有 1.2~1.5:1——“当前是哪个命中”靠底色分不出来。
        // VSCode 的做法就是给当前命中补 `editor.findMatchBorder`。
        const bool active_hit = m == find_active_;
        const float hit_x0 = x0 - (active_hit ? 1.0f : 0.0f);
        const float hit_x1 = std::max(x1, x0 + 2.0f) + (active_hit ? 1.0f : 0.0f);
        const math::Rect hit_box{hit_x0, row_top, hit_x1 - hit_x0, height};
        canvas.fill_rect(hit_box,
                         raster::Paint::solid(active_hit ? syntax.find_active
                                                         : syntax.find_highlight),
                         2.0f);
        if (active_hit && syntax.find_active_border.a > 0U) {
          // 描写画在**底边上**（`fill_rect` 另一个重载画上/下两缘，见 `raster::`），
          // 而不画整圈：代码行高只有 ~19px，上下各 1px 已足够标识边界，
          // 左右竖边会压在字符墨迹上（VSCode 自己也没画左右边）。
          const math::Rect top_edge{hit_box.x, hit_box.y, hit_box.width, 1.0f};
          const math::Rect bottom_edge{hit_box.x, hit_box.bottom() - 1.0f, hit_box.width, 1.0f};
          canvas.fill_rect(top_edge, raster::Paint::solid(syntax.find_active_border), 0.0f);
          canvas.fill_rect(bottom_edge, raster::Paint::solid(syntax.find_active_border), 0.0f);
        }
      }
    }

    // **行内改动区间**（“这个字改了”）：画在字符**之下**、选择与查找之上。
    //
    // 为何在字符之下：底色要先铺好、再把字压上去（反过来会把字盖住）。
    // 为何在选择之下：选择是“用户当前选了什么”，优先级高于“这行哪里改了”——
    // 两层同时存在时用户要先看清自己的选区（与 VSCode 一致）。
    if (decoration != nullptr && !decoration->inline_ranges.empty()) {
      // 行内差异只存在于**改行**上：用该行的带色（增/删）而不是另开一个色，
      // 这样“行改”与“字改”是同一色的两层强度，观感是一个整体。
      math::Color ink{};
      if (decoration->mark == LineMark::Added || decoration->mark == LineMark::Modified) {
        ink = syntax.inserted;
      } else if (decoration->mark == LineMark::Removed) {
        ink = syntax.deleted;
      } else {
        ink = syntax.inserted;   // 无行级标记时（如宿主直接给行内区间）按“改动”色
      }
      // 行内区间色块：**必须夹到正文区内**。
      //
      // ⚠ 不夹会横向溢出到行号栏（2026-12-08 用户两次截图 + 滚动后才现形）：
      // `x_at()` 已经减了 `scroll_x_`，向右滚时色块整体左移，
      // 于是**行号靠左的那一栏**（并列差异的右栏）会被色块盖住。
      //
      // 夹取边界用 `gutter_left()` / `gutter_left()+gutter_cache_`——
      // 那是**行号栏自己绘制时用的同一个量**，不依赖 `content_*_inset()`
      //（后者依赖的 `gutter_cache_` 在横向滚动后的某几帧会滞后为 0，
      //  实测就是它导致色块整条盖到行号栏上）。
      const float range_x0 = band_left_now;
      const float range_x1 = band_left_now + band_width_now;
      for (const auto& [from, to] : decoration->inline_ranges) {
        if (to <= from || to > (end - begin)) continue;   // 越界区间直接跳过（不画半截）
        const float x0 = std::max(x_at(from), range_x0);
        const float x1 = std::min(x_at(to), range_x1);
        if (x1 <= x0) continue;   // 已完全滚出可视正文区
        // 行盒高（不是墨迹高）：让底色连成一条，不然多段区间看着是“几个小方块”。
        canvas.fill_rect(math::Rect{x0, row_top, std::max(x1 - x0, 1.0f), height},
                         raster::Paint::solid(ink.with_alpha_f(0.32F)), 0.0f);
      }
    }

    // 选择底色（该行与选择区间的交集）
    if (sel_begin != sel_end) {
      const std::size_t slice_begin = std::max(sel_begin, begin);
      const std::size_t slice_end = std::min(sel_end, end + (sel_end > end ? 1U : 0U));
      if (slice_end > slice_begin || (sel_begin <= begin && sel_end >= end + 1)) {
        const std::size_t from = std::max(slice_begin, begin);
        const std::size_t to = std::min(std::max(slice_end, from), end);
        const float x0 = x_at(from < begin ? 0 : from - begin);
        const float x1 = x_at(to < begin ? 0 : to - begin);
        const float width = std::max(x1 - x0, (to == from && to < end) ? 2.0f : 0.0f);
        // 与行内区间色块同理：横向滚动时也会溢出到行号栏，必须夹到正文区。
        const ContentBand sel_band{band_left_now, band_width_now};
        const float cx0 = std::max(x0, sel_band.x);
        const float cx1 = std::min(std::max(x1, x0 + width), sel_band.x + sel_band.width);
        if (cx1 > cx0) {
          canvas.fill_rect(math::Rect{cx0, row_top, cx1 - cx0, height},
                           raster::Paint::solid(syntax.selection), 0.0f);
        }
      }
    }

    // 括号配对底色
    if (brackets.has_value()) {
      for (const std::size_t position : {brackets->first, brackets->second}) {
        if (position < begin || position >= end) continue;
        const float x0 = x_at(position < begin ? 0 : position - begin);
        const std::size_t next = utf8_next(text_, position);
        const float x1 = x_at(next < begin ? 0 : std::min(next, end) - begin);
        canvas.fill_rect(math::Rect{x0 - 1.0f, row_top, x1 - x0 + 2.0f, height},
                         raster::Paint::solid(syntax.matching_bracket), 2.0f);
      }
    }

    // 缩进参考线：每级缩进一条竖线（视觉列对齐——Tab 按 `tab_width` 展开）。
    //
    // 颜色取 `border_strong`（而不是 `border`）：实测 `border` 在浅色主题下
    // 只带来 ~7% 的亮度变化（AA 后又只剩一半），13.5px 代码上基本看不见——
    // “缩进参考线”这类装饰“看不见就等于没有”。亮度差拉到 ~25% 既不抢正文，
    // 又能一眼看出缩进层次（与主流编辑器同量级）。
    //
    // 横向位置：画在**每级缩进段的左边界**上（列 `step * unit`，即“父级内容的
    // 对齐位置”）。
    //
    // 为何不是 `(step + 1) * unit`（旧写法）：那是**本级内容起点**，线会紧贴第一
    // 个字符的墨迹，看起来像下划线/删除线掠过文字；而参考线存在的意义是把**同一
    // 层级的兄弟行**串起来——那一条列就是它们共同的对齐基，即该级缩进的左缘
    // （缩进 1 级 → 列 0 = 顶层内容对齐位置；缩进 2 级 → 列 `unit` = 父级内容对齐位置）。
    //
    // 为何 `unit` 取 `indent_unit_columns()` 而不是 `tab_width_`：2 空格缩进的文件在
    // 4 宽的制表位下永远凑不满一级——整篇一条线也不画（“设了但看不见”）。
    // ## 缩进参考线：**块的开始与结束各一条**
    //
    // 原实现把“本行缩进几级”当成“嵌套几层”，于是两类噪声：
    //   · 续行对齐（`    center.x + radius * …` 是上一行参数的继续）被当成
    //     7 层嵌套，拉出 7 条线；
    //   · 深缩进的代码满屏竖线，结构反而被遮住。
    //
    // ## 缩进参考线：对齐 Monaco 的 **bracket pair guides**
    //
    // 参考源码（`monaco-editor/esm/vs/editor/browser/viewParts/indentGuides/
    // indentGuides.js` + `common/model/guidesTextModelPart.js`）：编辑器里
    // 其实是**两套独立机制**，之前把它们搞混了：
    //
    // ① `indentation`（indent guides）：`getLinesIndentGuides` 按
    //    `ceil(indent / indentSize)` 算出本行有几层，**每行都逐层画**。
    //    这就是最初那版，在嵌套深的代码上满屏竖线（用户否掉了）。
    // ② `bracketPairs`（bracket pair guides）：`getLinesBracketGuides` 按
    //    **括号配对**走——从 `openingBracketRange` 到 `closingBracketRange`，
    //    一个块一条线，跨行连接。
    //
    // 现在用的是 ②：区间由词法器扫出来（`HighlightScan::bracket_pairs`），
    // 本行只要落在区间内（含首尾行）就在那一列画线，于是线跨行连贯。
    //
    // 列的口径：**严格对齐 Monaco 的 `getLinesBracketGuides`**：
    //
    // ```js
    // const guideVisibleColumn =
    //     Math.min(startVisibleColumn, endVisibleColumn, pair.minVisibleColumnIndentation + 1);
    // ```
    //
    // 即：开括列、闭括列、块内最小缩进列——**三者取最小**。
    // 不是“深度 × 缩进单位”：那个假设“缩进严格按层递增”，而实际代码里
    // `namespace` 的内容常不缩进、参数续行又缩进很深，两者对不上就全错位。
    // 缩进参考线**空行也要画**，否则块内的空行会把线切断。
    //
    // 为何旧条件（`!row.empty()`）不对：它把空行直接跳过了，而块中间的空行
    // （参数分组、代码分段）很常见——那条竖线就会断成两截，看着像渲染残。
    // 参考线的语义是“这个块的范围”，空行仍在这个范围里。
    if (indent_guides_) {
      const float space_w = text_port_of(context).measure_width(" ", font_size(),
                                                               text::FontRole::Monospace);
      // 只画列不画行：同一行可能被多个嵌套块包住，逐块 fill_rect 会把
      // 同一条线重复画好几遍（半像素叠加会让它比其它线深一档）。
      //
      // 每列除了位置还要记**是否活动块**（光标所在的那个块）：活动块用
      // `indent_guide_active`（比常规档亮一档），与 VSCode 的
      // `editorIndentGuide.activeBackground1` 同一语义。
      //
      // 为何“活动块”取**最内层包含光标的那个块**：嵌套时外层块也会为这一行
      // 画线，两档同时点亮就分不出“我在哪一层”——VSCode 同样只高亮当前作用域。
      std::int64_t active_open{-1};
      for (const auto& pair : bracket_guide_pairs_) {
        if (static_cast<std::size_t>(current) > pair.open_line &&
            static_cast<std::size_t>(current) < pair.close_line) {
          active_open = std::max(active_open, static_cast<std::int64_t>(pair.open_line));
        }
      }
      std::vector<std::pair<std::uint32_t, bool>> columns;
      for (const auto& pair : bracket_guide_pairs_) {
        // **开括行与闭括行都不画**，但块内空行要画。
        //
        // 这两条是两次相反的反馈合起来的：
        //   · 画到开括行 → 线从 `class StageTimer {` 那行“伸出来”；
        //   · 画到闭括行 → 线又多出一格（`}` 行上看着像越界）；
        //   · 但块中间的空行若不画，线会断成两截（用户报的“空行缩进线断了”）。
        //
        // 所以范围是**严格两端排除**（`open < line < close`），而空行不再跳过——
        // 旧条件 `!row.empty()` 把块内空行整个滤掉了，那才是“断线”的根源。
        // 空行仍属于外层块的范围，外层块会为它画线。
        if (line <= pair.open_line || line >= pair.close_line) continue;
        // **块内容顶格就不画**（`min_indent_column == 1` 即块内最小缩进为 0）。
        //
        // 为何：顶格块的线必然落在列 0，而列 0 正是文字起始列——线会直接压在
        // 首字符上（用户实测截图：线穿过 `public:` 的 `p`）。
        // 更根本的是这种块**没有可标记的缩进空间**：`namespace foo {` 的成员
        // 全部顶格时，一本缩进线既无法插进留白，也帮不上读结构。
        if (pair.min_indent_column <= 1) continue;
        const std::uint32_t column =
            std::min({pair.open_column, pair.close_column, pair.min_indent_column});
        if (column == 0) continue;
        const bool active =
            active_open >= 0 && static_cast<std::int64_t>(pair.open_line) == active_open;
        columns.emplace_back(column - 1, active);   // 1 基 → 0 基
      }
      // 去重时**活动位取“或”**：同一列既被活动块、又被其它块占用时（嵌套对齐），
      // 取活动那一档——否则“当前块”会被外层块的淡线盖掉。
      // 做法：先按（列、活动优先）排，再按列做 unique——这样每组的第一条必定是活动那条。
      std::sort(columns.begin(), columns.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first < b.first;
        return a.second && !b.second;
      });
      columns.erase(std::unique(columns.begin(), columns.end(),
                                [](const auto& a, const auto& b) {
                                  return a.first == b.first;
                                }),
                    columns.end());
      for (const auto& [column, active] : columns) {
        // 1px 细线，并**对齐到像素整数边界**（`floor + 0.5` 不要）。
        //
        // 为何不是 1.5px：那个宽度会把线摊到两列上，看着比 1px 粗一档、也有点虚。
        // 1px 落在半像素上会被抗锯齿摊成两个浅列（实测 (244,244,244)/(186,186,186)），
        // 所以把它对齐到整数像素，让那一整列拿到接近实色的覆盖。
        const float x = std::floor(origin_x + static_cast<float>(column) * space_w);
        canvas.fill_rect(math::Rect{x, row_top, 1.0f, height},
                         raster::Paint::solid(active ? syntax.indent_guide_active
                                                     : syntax.indent_guide),
                         0.0f);
      }
    }

    // token 着色绘制：**统一走展开后的字形串**（`\t` 已变成空格）——
    // 直接 `draw(row)` 会把制表符交给字体自己处理，与上方量尺不同源。
    float pen = origin_x;
    const auto& tokens = line < line_tokens_.size() ? line_tokens_[line] : LineTokens{};
    // 探针（验证完即删）：绘制时读到的第 0/1 行 token

    const auto draw_span = [&](std::size_t from, std::size_t to, math::Color color) {
      const std::size_t mapped_from = expanded.map[std::min(from, row.size())];
      const std::size_t mapped_to = expanded.map[std::min(to, row.size())];
      if (mapped_to <= mapped_from) return;
      const std::string_view slice =
          std::string_view(expanded.text).substr(mapped_from, mapped_to - mapped_from);
      // **正文只画在行号栏右侧**：横向滚动时文字不能滑到行号下面。
      //
      // 为何在这层设子裁剪（而不是整个 `paint_content` 一层）：行号、当前行底色、
      // gutter 竖条与本循环里的装饰是**交织绘制**的（同一个 for），一刀切会把
      // 行号也裁掉（实测：裁剪放在外层后行号整列消失）。这里只包住正文，
      // 代价是每段一次 push/pop（每行 token 数级别，十几项）。
        const bool clip_text = gutter_right > bounds_.x || content_right_inset() > 0.0f;
  if (clip_text) {
    canvas.push_clip_rect(math::Rect{gutter_right, bounds_.y,
                                     std::max(0.0f, content_clip_right - gutter_right),
                                     bounds_.height});
  }
      // `PixelSnap::On`：等宽正文吸附到物理像素整数倍——同行字符相位恒定，
      // 每个字形只需一份位图（详见 `TextPort::DrawOptions` 的说明）。
      port.draw(canvas, slice, math::Point{pen, row_top + text_offset}, font_size(), color,
                text::FontRole::Monospace, 0.0f, false,
                TextDrawOptions{.pixel_snap = TextDrawOptions::PixelSnap::On});
      if (clip_text) canvas.pop_clip();
      pen += port.measure_width(slice, font_size(), text::FontRole::Monospace);
    };
    if (tokens.empty()) {
      draw_span(0, row.size(), syntax.plain);
    } else {
      // **相邻同色片段合并成一段**（2026-12-04 实测驱动）。
      //
      // 为何：`draw_span` 每段要两次文本操作——`port.draw`（布局+光栅化）与
      // `port.measure_width`（再量一次宽）。而一行的 token 经常是一堆**同色相邻**
      // 片段（标识符与运算符各自切分，但颜色相同），每段一次布局就是纯浪费。
      //
      // 实测（40000 行代码文件、33 可见行、开启高亮）：**107ms/帧**全在 token
      // 分段绘制上（关闭高亮后只剩 22ms）。
      //
      // 做法：先把本行铺成一个“色块序列”（[起点, 终点, 颜色]），相邻同色合并，
      // 再按色块绘制。序列很小（≤ token 数），代价可忽略。
      struct Segment {
        std::size_t begin{0};
        std::size_t end{0};
        math::Color color{};
      };
      std::vector<Segment> segments;
      segments.reserve(tokens.size() + 2);
      const auto push = [&](std::size_t seg_begin, std::size_t seg_end, math::Color color) {
        if (seg_end <= seg_begin) return;
        if (!segments.empty() && segments.back().color == color &&
            segments.back().end == seg_begin) {
          segments.back().end = seg_end;   // 同色紧邻 → 并入
          return;
        }
        segments.push_back(Segment{seg_begin, seg_end, color});
      };
      std::size_t consumed = 0;
      for (const auto& token : tokens) {
        // **强制单调**：token 列表可能重叠或乱序（块注释跨越整段、`slice_begin` 的
        // 夹取会造出覆盖整行的 token），而这里的 `pen` 是**逐段累加**的——
        // 一旦某段起点早于已消费位置，`pen` 就回退，后续所有文字整体左移，
        // 画出来就是「同一行内容叠两遍 + 后半段错位」（用户报的「高亮错位」）。
        //
        // 早先只看 `segment.back().end == seg_begin` 判合并，对**重叠**完全没有防护。
        const std::size_t token_begin = std::max(consumed, std::min(token.begin, row.size()));
        if (token_begin > consumed) push(consumed, token_begin, syntax.plain);
        const std::size_t token_end = std::min(token.end, row.size());
        if (token_end <= token_begin) continue;   // 完全落在已消费区间 → 跳过
        push(token_begin, token_end, token_color(syntax, token.kind, token.bracket_level));
        consumed = token_end;
      }
      if (consumed < row.size()) push(consumed, row.size(), syntax.plain);
      for (const Segment& segment : segments) {
        draw_span(segment.begin, segment.end, segment.color);
      }
    }

    // —— 行尾注解（`LineDecoration::end_text`：blame 作者/日期这类灰字）——
    //
    // 位置 = **本行文本之后**（跟行一起滚动，才不会让人看错行）。
    //
    // ⚠ 旧实现"装不下就整条不画"（要求 `ellipsize` 后长度不变），在**真实代码行**上
    // 等于**永远不画**：一行的代码宽度通常已接近视口右边，`作者 日期` 那十几个字
    // 根本没有空位——用户看到的就是"开了 blame 什么也没变"（实测：`read_blame`
    // 返回 27 行、界面一条都没有）。短行的样例文件里它能画出来，所以既有 e2e
    // （临时仓库里是 `int main() {` 这种短行）一直是绿的。
    //
    // 现在的取法：仍优先贴在文本之后；**若那里装不下完整注解，就把它右对齐到视口
    // 右边缘**——只要那一带没有被本行文字占用，就能完整显示在"这一行"的右侧空白区。
    // 两个位置都试过还装不下才不画（那种情况是真的没地方放，比如行文本本身已到边）。
    if (decoration != nullptr && !decoration->end_text.empty()) {
      const float font_sm = context.theme.metrics().font_sm;
      const float text_right = pen;
      const float hard_right = bounds_.right() - kEndAnnotationRightPad;
      const float width = port.measure_width(decoration->end_text, font_sm);
      float annotation_left = pen + kEndAnnotationGap;
      if (annotation_left + width > hard_right) {
        // 退一步：右对齐到视口右边缘（不与本行文字重叠才算可用）。
        annotation_left = hard_right - width;
      }
      const bool fits = annotation_left >= text_right + kEndAnnotationGap * 0.5f &&
                        annotation_left + width <= hard_right && annotation_left >= bounds_.x;
      if (fits) {
        port.draw(canvas, decoration->end_text, math::Point{annotation_left, row_top + text_offset},
                  font_sm, colors.text_faint, text::FontRole::Monospace, 0.0f, false,
                  TextDrawOptions{.pixel_snap = TextDrawOptions::PixelSnap::On});
      }
    }

    // 诊断波浪线：画在**字形之上**（先画就被字符盖住了）。
    //
    // 形态：沿基线的锯齿（VSCode 同款）。用 1px 竖线逐列拼而不是画一条曲线——
    // 框架的路径描边在小尺寸上会有半像素模糊，而锯齿需要"锋利的方波"观感。
    // 行内只有 1px 高，宽度换得的是"远看是一条彩色下划线、近看是波浪"的效果。
    if (!diagnostics_.empty()) {
      for (const auto& mark : diagnostics_) {
        if (mark.begin > end) break;                       // 有序：后续都更靠后
        if (mark.end < begin && mark.end != mark.begin) continue;
        // 与本行的交集（空范围诊断 = 整行）。
        std::size_t from = std::max(mark.begin, begin);
        std::size_t to = mark.end == mark.begin ? end : std::min(mark.end, end);
        if (to < from) to = from;
        // 端点在本行之外时夹到行首/行尾，避免波浪线越出行宽。
        if (mark.begin < begin) from = begin;
        const float x0 = from == begin ? origin_x : x_at(from - begin);
        float x1 = to == end ? origin_x + static_cast<float>(end - begin) * 0.0f : x_at(to - begin);
        if (to == end) {
          // 行末：按整行文本宽度算（`x_at` 需要行内下标，用展开串长度）。
          x1 = origin_x + port.measure_width(std::string_view(expanded.text), font_size(),
                                             text::FontRole::Monospace);
        }
        const float width = std::max(2.0f, x1 - x0);
        const math::Color ink = diagnostic_color(context.theme, mark.severity, colors);
        const float wave_y = row_top + height - 2.0f;
        // 锯齿：2px 周期的方波（4px 一个完整波长，与 VSCode 一致）。
        constexpr float kPeriod = 4.0f;
        std::size_t step = 0;
        for (float pen_x = x0; pen_x < x0 + width; pen_x += 2.0f, ++step) {
          const bool up = (step % 2) == 1;
          const float y = up ? wave_y - 1.0f : wave_y;
          const float segment = std::min(2.0f, x0 + width - pen_x);
          canvas.fill_rect(math::Rect{pen_x, y, segment, 1.0f}, raster::Paint::solid(ink), 0.0f);
        }
        (void)kPeriod;
      }
    }

    // 行号（`decoration->number` 非 0 时用它——并列差异的两栏是同一份文本的两次呈现，
    // 右栏要显示新侧行号、左栏显示旧侧行号；那两串号只有宿主知道）
    if (show_line_numbers_ && gutter_cache_ > 0.0f) {
      // 行号三态：`kNoNumber` = 不显示（分隔条/对齐填充行）、`0` = 用真实行号、
      // 其余 = 宿主指定的号（并列差异的两侧行号）。
      const std::size_t declared = decoration != nullptr ? decoration->number : 0;
      const bool hide_number =
          declared == kNoNumber || (decoration != nullptr && decoration->mark == LineMark::Filler);
      const std::size_t shown = declared != 0 && declared != kNoNumber ? declared : line + 1;
      const std::string number = hide_number ? std::string{} : std::to_string(shown);
      const float number_width = port.measure_width(number, font_size(), text::FontRole::Monospace);
      const math::Color number_color = line == current ? syntax.plain : syntax.line_number;
      // **行号与接受按钮各占一列，互不覆盖**（2026-12-08 用户口径）。
      //
      // 早先的做法是“悬停时把行号擦掉、原位画出箭头”。它有两个问题：
      //   ① 行号消失——长文件里滚动时失去了“这是第几行”的参照；
      //   ② 箭头与行号同字号、同位置，看着就像“行号变成了箭头”。
      // 现在按钮列固定占宽（由 `gutter_width` 预留），行号始终可见。
      const GutterColumns columns = gutter_columns(context);
      // 行号：贴**外侧**对齐（右栏贴左缘、左栏贴右缘）。
      if (!hide_number && !number.empty()) {
        const float number_right = columns.number_x + (gutter_cache_ - columns.action_w) -
                                   kGutterPadding;
        // 行号也是等宽格子：必须与正文同一套像素吸附，否则列对齐在
        // "行号宽度 + 正文起点"处累积 0.5px 级误差（长文件滚到后面会看出错位）。
        port.draw(canvas, number,
                  math::Point{number_right - number_width, row_top + text_offset}, font_size(),
                  number_color, text::FontRole::Monospace, 0.0f, false,
                  TextDrawOptions{.pixel_snap = TextDrawOptions::PixelSnap::On});
      }
      // 接受按钮：只在**悬停那一行**且该行可接受时画（在它自己那一列里居中）。
      if (gutter_glyph_for_line_ && columns.action_w > 0.0f) {
        // ⚠ `hover_line_` 是 **0 起**行号（与 `hover_line_at` 同一口径）。
        // 曾误当成 1 起去减 1，结果箭头永远停在上一行（实测踩到）。
        if (hover_line_ >= 0 && line == static_cast<std::size_t>(hover_line_) && !hide_number) {
          const std::string glyph = gutter_glyph_for_line_(shown);
          if (!glyph.empty()) {
            const float glyph_width =
                port.measure_width(glyph, font_size(), text::FontRole::Monospace);
            // 命中区 = 整列（含内边距），比字形本身大很多，好点。
            gutter_action_rect_ =
                math::Rect{columns.action_x, row_top, columns.action_w, height};
            port.draw(canvas, glyph,
                      math::Point{columns.action_x + (columns.action_w - glyph_width) * 0.5f,
                                  row_top + text_offset},
                      font_size(), colors.primary, text::FontRole::Monospace, 0.0f, false,
                      TextDrawOptions{.pixel_snap = TextDrawOptions::PixelSnap::On});
          }
        }
      }
      // 行号槽诊断标记：该行有诊断时在槽**最左侧**画一个圆点（VSCode 同款位置）。
      // 为什么不用波浪线替代：波浪线在长行上只覆盖出错的那一段，而"文件里哪几行有问题"
      // 需要一眼看全——槽标记是给"扫一眼"的，波浪线是给"看具体哪里"的。
      if (const auto severity = severity_on_line(line); severity.has_value()) {
        const math::Color ink = diagnostic_color(context.theme, *severity, colors);
        const float dot_y = row_top + height * 0.5f;
        canvas.fill_circle(math::Point{bounds_.x + 6.0f, dot_y}, 3.0f,
                           raster::Paint::solid(ink));
      }
    }
  }

  // 输入法预编辑串（尚未确定的那段）：画在**光标处**，带下划线，**不换行**
  //（换行会让本行后面的内容全部错位，而组合串是个瞬态）。
  //
  // 为何画在这里而不是插到 `text_` 里：预编辑随时可能被取消或整体替换，
  // 进了文本就要配合一整套“撤销—复原”（而用户按 Esc 应当**无痕迹**），
  // 且每敲一个拼音字母都会往撤销栈里压一帧。
  if (focused_ && !preedit_.empty()) {
    const std::size_t line = line_of_index(cursor_);
    if (line >= first_line && line < last_line) {
      const float row_top = origin_y + static_cast<float>(line) * height;
      const float x = x_for_index(context, cursor_);
      port.draw(canvas, preedit_, math::Point{x, row_top + text_offset}, font_size(),
                colors.primary, text::FontRole::Monospace, 0.0f, false,
                TextDrawOptions{.pixel_snap = TextDrawOptions::PixelSnap::On});
      const float width = port.measure_width(preedit_, font_size(), text::FontRole::Monospace);
      canvas.fill_rect(math::Rect{x, row_top + height - 2.0f, width, 1.0f},
                       raster::Paint::solid(colors.primary), 0.0f);
    }
  }

  // 光标（聚焦且可见时）
  if (caret_blinking && caret_visible_now) {
    const std::size_t line = line_of_index(cursor_);
    if (line >= first_line && line < last_line) {
      const float row_top = origin_y + static_cast<float>(line) * height;
      const float x = x_for_index(context, cursor_);
      // 光标**严格等于行带**（同顶同高）——它标记当前行，不该超出背景。
      // 原先写作 `band_top - 1` / `band_height + 2`（想让它“看起来到底”），
      // 那是**应用层乱调**：光标上下各伸出带外 1px，一眼就看出“超出背景”。
      //
      // ⚠ 横向滚动后光标 x 可能落到**行号栏区域内**（甚至负值）——
      // 它与正文用同一量尺（`x_for_index` → `text_origin` 含 `- scroll_x_`）。
      // 此时不该把光标画到行号栏上（行号栏的底色在它之后画，会把光标盖掉一半，
      // 看着像“光标不见了”）。判断：完全越过左缘就不画。
      const bool inside = x + kCursorWidth > gutter_right;
      if (inside) {
        canvas.fill_rect(math::Rect{x, row_top + band_top, kCursorWidth, band_height},
                         raster::Paint::solid(syntax.cursor), 0.0f);
      }
    }
  }

  // —— 诊断悬浮提示（在内容之上；不做独立 Element——它是纯提示，不参与布局）——
  //
  // 位置策略：贴着诊断所在行的**下方**（VSCode 同款）；下方空间不够就翻到上方。
  // 宽度按最长行排（上限视口 90%），高度按行数算。
  //
  // 这里原本还有**第二条来源**：LSP 符号悬停（`hover_info_`，鼠标停在符号上的
  // "这个符号是什么"卡片）。2026-10-19 按用户要求**整套删除**——那套卡片要
  // 防抖、要跟词边界、要管消散时机，体感始终不跟手（用户原话"太难用了"）。
  // 诊断提示是另一回事：它只在你指向波浪线时出现、内容就是那条错误，没有争议。
  const DiagnosticMark* hovered_diagnostic = hover_diagnostic();
  if (hovered_diagnostic != nullptr) {
    const Metrics& metrics = context.theme.metrics();
    const std::size_t line = line_of_index(hovered_diagnostic->begin);
    const float row_top = origin_y + static_cast<float>(line) * height;
    const float box_pad = 8.0f;
    const float line_h = port.line_height(metrics.font_sm);
    // 消息按 `\n` 拆行（server 常给多行），外加来源前缀行。
    std::vector<std::string> lines;
    std::string source;
    const std::string body = hovered_diagnostic->message;
    source = hovered_diagnostic->source;
    std::size_t at = 0;
    while (at <= body.size()) {
      const std::size_t next = body.find('\n', at);
      lines.push_back(
          body.substr(at, next == std::string::npos ? std::string::npos : next - at));
      if (next == std::string::npos) break;
      at = next + 1;
    }
    if (!source.empty()) lines.insert(lines.begin(), source);
    // ⚠ 量宽必须用**与绘制同一个 role**（下面 `port.draw` 传的是 `Monospace`）。
    //
    // 旧写法 `measure_width(text, font_sm)` 走默认 `Proportional`，而等宽字体比比例
    // 字体宽——背景框永远偏窄，文字溢出到框外（用户报的「内容溢出背景宽度」）。
    // DPI 只是把差异放大，不是原因。
    float box_width = 0.0f;
    for (const auto& text : lines) {
      box_width = std::max(
          box_width, port.measure_width(text, metrics.font_sm, text::FontRole::Monospace));
    }
    // 长行折行而不是横向截断：诊断消息里的路径/符号名横向截掉就看不懂了。
    // 上限不变（视口 90%），超宽的行按估算字符数硬折（等宽字体下估得准）。
    const float max_text_width = std::max(80.0f, bounds_.width * 0.9f) - box_pad * 2.0f;
    std::vector<std::string> wrapped;
    wrapped.reserve(lines.size());
    for (const auto& text : lines) {
      if (text.empty() ||
          port.measure_width(text, metrics.font_sm, text::FontRole::Monospace) <=
              max_text_width) {
        wrapped.push_back(text);
        continue;
      }
      // 硬折（按显示宽度累加）：用 `utf8_next` 取字符边界，不拆码点。
      std::string folded;
      float used = 0.0f;
      for (std::size_t at_char = 0; at_char < text.size();) {
        const std::size_t next_char = st::utf8_next(text, at_char);
        const std::string_view piece(text.data() + at_char, next_char - at_char);
        const float piece_width =
            port.measure_width(piece, metrics.font_sm, text::FontRole::Monospace);
        if (used + piece_width > max_text_width && !folded.empty()) {
          wrapped.push_back(folded);
          folded.clear();
          used = 0.0f;
        }
        folded.append(piece);
        used += piece_width;
        at_char = next_char;
      }
      if (!folded.empty()) wrapped.push_back(std::move(folded));
    }
    lines = std::move(wrapped);
    const float max_width = std::max(80.0f, bounds_.width * 0.9f);
    box_width = std::min(box_width + box_pad * 2.0f, max_width);
    const float box_height = static_cast<float>(lines.size()) * line_h + box_pad * 2.0f;
    float box_x = std::min(origin_x, bounds_.right() - box_width - 4.0f);
    box_x = std::max(box_x, bounds_.x + 4.0f);
    float box_y = row_top + height + 2.0f;
    if (box_y + box_height > bounds_.bottom() - 4.0f) {
      box_y = row_top - box_height - 2.0f;   // 下方不够：翻到上方
    }
    box_y = std::max(box_y, bounds_.y + 4.0f);
    // 左侧色条：按诊断严重级别取色。
    const math::Color ink =
        diagnostic_color(context.theme, hovered_diagnostic->severity, colors);
    canvas.fill_rect(math::Rect{box_x, box_y, box_width, box_height},
                     raster::Paint::solid(colors.surface_alt), metrics.radius_md);
    canvas.fill_rect(math::Rect{box_x, box_y, 3.0f, box_height}, raster::Paint::solid(ink),
                     metrics.radius_sm);
    float text_y = box_y + box_pad;
    for (const auto& text : lines) {
      port.draw(canvas, text, math::Point{box_x + box_pad, text_y}, metrics.font_sm,
                (!source.empty() && text == source) ? ink : colors.text,
                text::FontRole::Monospace, 0.0f, false,
                TextDrawOptions{.pixel_snap = TextDrawOptions::PixelSnap::On});
      text_y += line_h;
    }
  }

  // —— 滚动条（两条都画；滑块长度与位置由内容/视口比例推出）——
  //
  // ⚠ 这里的几何**必须直接读 `v_scroll_bar_rect` / `h_scroll_bar_rect`**。
  // 早先绘制自己写了一份 `bounds_.right() - kScrollBarWidth - 2.0f`，
  // 与 `v_scroll_bar_rect`（命中用）**各算一套**——
  // 于是把行号栏靠右时的滚动条改到左侧后，**看得见的那条还在右边**
  //（正好压在行号栏/中缝上，用户看到的就是“中间有滚动条”）。
  // 绘制与命中必须同一份几何（框架的既定铁律）。
  const math::Rect v_track = v_scroll_bar_rect(context);
  const math::Rect v_thumb = v_scroll_thumb_rect(context);
  if (v_track.width > 0.0f) {
    canvas.fill_rect(v_track, raster::Paint::solid(colors.surface_alt),
                     kScrollBarWidth * 0.5f);
    canvas.fill_rect(math::Rect{v_thumb.x + kScrollBarWidth * 0.5f - 1.5f, v_thumb.y, 3.0f,
                                v_thumb.height},
                     raster::Paint::solid(colors.border_strong), 1.5f);
  }

  const bool has_h = max_scroll_x(context) > 0.5f;
  // 缓存给 `cursor_at`（它拿不到 RenderContext；见那里的说明）。
  //
  // ⚠ 水平条只在**真溢出**时才算：`h_scroll_bar_rect()` 不看溢出与否
  //（它的职责是“要画在哪”，不是“要不要画”），无条件缓存会让编辑器底部 9px
  // 永远显示滚动光标。
  last_v_bar_rect_ = v_track;
  last_h_bar_rect_ = has_h ? h_scroll_bar_rect() : math::Rect{};
  if (has_h) {
    const math::Rect track = h_scroll_bar_rect();
    canvas.fill_rect(track, raster::Paint::solid(colors.surface_alt), kScrollBarWidth * 0.5f);
    const float max_x = max_scroll_x(context);
    const float view = std::max(1.0f, bounds_.width - gutter_cache_ - kGutterPadding);
    const float ratio = std::min(1.0f, view / (max_x + view));
    const float thumb = std::max(24.0f, track.width * ratio);
    const float travel = std::max(1.0f, track.width - thumb);
    const float offset = std::clamp(scroll_x_ / std::max(1.0f, max_x), 0.0f, 1.0f) * travel;
    canvas.fill_rect(math::Rect{track.x + offset, track.y + track.height * 0.25f, thumb,
                                track.height * 0.5f},
                     raster::Paint::solid(colors.border_strong), track.height * 0.25f);
  }

  canvas.pop_clip();
}

// ————————————————————————————————————————————————————————————————————————————
// 事件
// ————————————————————————————————————————————————————————————————————————————

void CodeEditor::activate() { set_focusable(true); }

/// 帧首推进光标闪烁（`Element::on_time_advance` 的覆写）。
///
/// 为何要在帧首做：本帧要重绘哪一块由 `collect_tree_damage`（也在帧首）决定，
/// 而闪烁翻转只改光标那一小条。若把推进留在 `paint_content`（绘制阶段），
/// 翻转帧的损坏区就永远只能落到下一帧，当前帧看到“有唤醒、零损坏区”，
/// 落进「损坏区为空 → 整帧」兜底——实测 gbcode 静止时每 500ms 一帧 47ms 全量重绘。
///
/// 与 `paint_content` 里的推进幂等：两处读的是同一个 `context.time_seconds`。
void CodeEditor::on_time_advance(const RenderContext& context) {
  Element::on_time_advance(context);   // 关键帧/过渡（基类推进）
  if (!focused_ || read_only_) {
    // 不闪的时候也把状态复位（否则重新聚焦时 `last_visible() >= 0` 会让绘制不再推进）。
    caret_blink_.reset();
    return;
  }
  // **不可见（含被隐藏在另一页/滚出视口）不推进、不上报**。
  //
  // 为何（2026-12-03 实测驱动）：旧的推进路径只在 `paint_content` 里跟，
  // 而 `paint` 对不可见元素在 `visible_` 处就返回——于是 `paint_margin_hint`
  // 永远停在初值 −1，`record_damage` 只能退化成**整帧**重绘。
  // 画廊的隐藏页里正躺着一个聚焦的编辑器（组件页的 `demo-code-editor`），
  // 它每 500ms 把整页逼成一次全量重绘（实测 `full_culprit=demo-code-editor`、
  // `full_reason=damage_empty`、21ms/帧）。
  if (!effective_visible()) return;
  const BlinkState blink = caret_blink_.tick(context.time_seconds, *this);
  if (!blink.needs_damage()) return;
  // **只报光标那一小条**：整个 bounds 占视口 80%+，一报就超 55% 阈值退化成整帧。
  rebuild_line_geometry(context);
  const float height = line_height_cache_;
  if (height <= 0.0f) return;
  const std::size_t line = line_of_index(cursor_);
  const math::Point origin = text_origin(context);
  const ui::LineGeometry geometry = line_geometry_cache_;
  const float caret_x = x_for_index(context, cursor_);
  const float row_top = origin.y + static_cast<float>(line) * height;
  record_damage_rect(math::Rect{caret_x - 2.0f, row_top + geometry.ink_top,
                                 kCursorWidth + 4.0f, geometry.ink_height});
}

/// 滚动专用的标脏：**只标编辑区自身**，不惊动父链也不报整块。
///
/// 为何不能直接用 `mark_dirty()`（2026-12-04 实测驱动）：
/// 基类实现按**整个 `bounds_`** 上报，而一个 984×590 的编辑器占视口 63%，
/// 一报就过 `damage_too_large` 的 55% 阈值 ⇒ 退化成整帧。
/// 实测（`CONVENTIONS.md`，1643 行 / 34% 汉字）：滚动一屏 **121~228ms 整帧**，
/// 而同一画面重绘只要 30ms——多出来的全是不必要的整屏重绘。
///
/// 滚动只改变**编辑器内部**的可见内容：兄弟元素一个像素都不会动，
/// 所以损坏区就是自身矩形。`record_damage_rect` 不冒泡，
/// 兄弟与父容器不会因此重排或重绘。
void CodeEditor::mark_scroll_dirty() {
  dirty_ = true;
  layout_dirty_ = false;   // 尺寸没变，不该触发重排
  record_damage_rect(bounds_);
}

void CodeEditor::mark_layout_dirty() {
  // **不向上冒泡**：本组件的几何只取决于自身 `bounds_` 与**解析后的字号**（行高/最大行宽
  // 都是惰性重算的），父容器不需要重新 measure/arrange 它。
  //
  // 为什么必须这么做：基类实现会把 `layout_dirty` 一路冒泡到根元素，而
  // `UiRoot::layout()` 的进入条件是 `dirty_ || tree_layout_dirty()`、尾部又无条件
  // `pending_full_ = true`——于是在编辑器里改一个字就会导致**整帧重绘**。
  // 实测代价（gbcode，1280×800）：整帧 paint **11.5 ms** vs 局部帧子毫秒；
  // 控制通道上表现为 `invoke` p50 **15.9 ms** 而读操作只有 4.1 ms——
  // 差值就是“写操作触发的那一帧”。增量重绘（损坏区）机制因此形同虚设。
  layout_dirty_ = true;
  dirty_ = true;
  mark_dirty();
}

auto CodeEditor::on_event(const RenderContext& context, Event& event) -> bool {
  if (!enabled()) return false;
  switch (event.kind) {
    // **鼠标离开控件**：清掉悬停行（否则行底纹与行内箭头会永久留在那里）。
    //
    // 为何必须显式处理：`hover_line_` 只在 `MouseMove` 里更新，而鼠标离开后
    // 不会再有属于本控件的 move 事件——不在这里清，它就停在最后一次的值上。
    case EventKind::HoverOut: {
      if (hover_line_ >= 0) {
        const auto line_band = [&](int index) -> math::Rect {
          if (index < 0) return {};
          if (line_height_cache_ <= 0.0f) return {};
          const float top = bounds_.y + kTopPadding +
                            static_cast<float>(index) * line_height_cache_ - scroll_y_;
          return math::Rect{bounds_.x, top, bounds_.width, line_height_cache_};
        };
        record_damage_rect(line_band(hover_line_));
        hover_line_ = -1;
        gutter_action_rect_ = math::Rect{};
        mark_dirty();
      }
      return false;   // 不消费：让祖先也收到（与普通悬停语义一致）
    }
    case EventKind::MouseDown: {
      rebuild_line_geometry(context);
      // 诊断计数（通过属性 `gutter_hit_count` 读，不依赖日志落盘）。
      ++gutter_hit_probe_;
      // **行号栏的行内动作**（接受差异箭头）先于“移光标”。
      //
      // 命中判据**不读 `gutter_action_rect_`**（2026-12-08 实测踩到）：
      // 那个矩形是“上一帧画箭头时写的”，而点击可能发生在没画箭头的帧上
      //（鼠标刚移过来、或重绘被合并）——那时它是空的，于是“看得见箭头、点不动”。
      // 改成**按当前列几何现算**：只要落在按钮列内就交给调用方判可不可以接受。
      if (gutter_action_activated_ && show_line_numbers_ && gutter_cache_ > 0.0f) {
        const GutterColumns columns = gutter_columns(context);
        gutter_probe_action_x_ = columns.action_x;
        gutter_probe_action_w_ = columns.action_w;
        if (columns.action_w > 0.0f && event.position.x >= columns.action_x &&
            event.position.x < columns.action_x + columns.action_w) {
          const float local = event.position.y - (bounds_.y + kTopPadding) + scroll_y_;
          if (line_height_cache_ > 0.0f && local >= 0.0f) {
            const auto row = static_cast<std::size_t>(local / line_height_cache_);
            // 显示行 → 真实行号（`0` = 分隔/填充行，那些行没有行号也就没有箭头）。
            const std::size_t number = line_number_at_row(row);
            if (number != 0) {
              // 交给调用方判：它返回“真的做了事”才消费事件；
              // 否则落到下面的“移光标”逻辑（行号区点击本来就该能选行）。
              if (gutter_action_activated_(number)) return true;
            }
          }
        }
      }
      // **右键不改光标**：它属于“上下文菜单”这条独立语义（主流编辑器同款）。
      // 先于滚动条判定——右键在滚动条上也不应触发拖拽滑块。
      if (event.button == 2) {
        if (on_context_menu) on_context_menu(event.position);
        return true;
      }
          // 滚动条优先：两条滚动条都**不能落到“移光标”分支**上——
      // 拖滚动条是“看另一个地方”，把光标一起挪走是错的（实测：拖垂直条后光标从第 1 行跳到第 30 行）。
      const math::Rect v_track = v_scroll_bar_rect(context);
      if (v_track.width > 0.0f && v_track.contains(event.position)) {
        const math::Rect thumb = v_scroll_thumb_rect(context);
        v_dragging_ = true;
        // 点在滑块上：保留相对抓取点（不跳变）；点在轨道上：直接跳到该位置
        v_drag_offset_ = thumb.contains(event.position)
                             ? event.position.y - thumb.y
                             : thumb.height * 0.5f;
        apply_v_scroll_drag(context, event.position.y);
        return true;
      }
      if (h_scroll_bar_rect().contains(event.position) && max_scroll_x(context) > 0.0f) {
        h_dragging_ = true;
        apply_h_scroll_drag(context, event.position.x);
        return true;
      }
      // **`Ctrl+点击`**：交给宿主做“跳到定义”这类跳转，**本组件不动光标/不开拖选**。
      //
      // 为何吞掉这次点击（返回 true）而不是“先移光标再回调”：移光标会写一次选择，
      // 而跳转成功后宿主换文件、编辑器重装文本——那一次选择既无意义，
      // 又会在“跳转失败”（无定义）时白留下一个光标位移。
      if (event.ctrl && on_ctrl_click && (event.button == 0 || event.button == 1)) {
        on_ctrl_click(index_at_point(context, event.position));
        return true;
      }
      cursor_ = index_at_point(context, event.position);
      anchor_ = cursor_;
      if (event.button == 0 || event.button == 1) selecting_ = true;  // 左键开拖
      mark_dirty();
      if (on_cursor_change) on_cursor_change();
      return true;
    }
    case EventKind::DoubleClick: {
      const std::size_t index = index_at_point(context, event.position);
      const auto [begin, end] = word_bounds(index);
      anchor_ = begin;
      cursor_ = end;
      mark_dirty();
      return true;
    }
    case EventKind::TripleClick: {
      const std::size_t line = line_of_index(index_at_point(context, event.position));
      const auto [begin, end] = line_range(line);
      anchor_ = begin;
      cursor_ = std::min(end + 1, text_.size());
      mark_dirty();
      return true;
    }
    case EventKind::MouseMove: {
      // 拖拽选择：用 selecting_ 状态而非 `event.button`——Win32 的 `WM_MOUSEMOVE`
      // 不携带按键状态（后端恒传 0），按 button 判定在真窗口永远不触发（实测踩过）。
      if (selecting_) {
        cursor_ = index_at_point(context, event.position);
        mark_dirty();
        if (on_cursor_change) on_cursor_change();
        return true;
      }
      if (h_dragging_) {
        apply_h_scroll_drag(context, event.position.x);
        return true;
      }
      if (v_dragging_) {
        apply_v_scroll_drag(context, event.position.y);
        return true;
      }
      // 悬停行底纹（阅读长文件时定位当前行；VSCode 同族反馈）。
      //
      // **只报行级 damage 而不是 `mark_dirty()` 整编辑器**（2026-10-29 修
      // “鼠标扫过文本区 CPU 拉满”）：底纹实际只改新旧两行各一条 ~20px 细条
      //（绘制处 `fill_rect(bounds_.x, row_top+band_top, bounds_.width, band_height)`），
      // 而 `mark_dirty` 报的是整个编辑器 bounds（占视口 80%+ → 超 55% 阈值
      // 退化整帧+整窗上屏，WARP 下每帧 ~7ms CPU 拷贝，实测 382% 单核）。
      // 这里按同样的几何只报两条行条；dirty 标志不置——底纹绘制不依赖
      // 其它状态重算，行几何已在本函数开头 `hover_line_at → rebuild_line_geometry`
      // 里重建。
      const int line = hover_line_at(context, event.position);
      if (line != hover_line_) {
        const auto line_band = [&](int index) -> math::Rect {
          if (index < 0) return {};
          const float height = line_height_cache_;
          if (height <= 0.0f) return {};
          const float top = bounds_.y + kTopPadding +
                            static_cast<float>(index) * height - scroll_y_;
          // 与绘制处同源：行高的一部分作为底纹（视觉对齐当前行底色），
          // 不确定具体占比时取整行——宽取编辑器全宽（底纹就是全宽的）。
          return math::Rect{bounds_.x, top, bounds_.width, height};
        };
        record_damage_rect(line_band(hover_line_));  // 旧行：底纹消失
        record_damage_rect(line_band(line));         // 新行：底纹出现
        hover_line_ = line;
      }
      // （这里原来还有"悬停词变化 → `on_hover_word`"回调，供宿主发起 LSP hover。
      //  LSP 符号悬停卡片已整套删除，取词与防抖一并下掉——鼠标移动不再产生
      //  任何"词区间"计算，少一条每像素都要走的分支。）
      return false;
    }
    case EventKind::MouseUp:
      selecting_ = false;
      h_dragging_ = false;
      v_dragging_ = false;
      return false;  // 不吞：Click 的激活语义照常走
    case EventKind::Click:
      selecting_ = false;
      h_dragging_ = false;
      v_dragging_ = false;
      return false;  // 不吞：Click 的激活语义照常走
    case EventKind::Wheel: {
      // Shift+滚轮 = 水平滚动（主流编辑器惯例；也是长行唯一不靠拖拽的入口）。
      // 步长取主题 `Metrics::wheel_step`（全局滚动手感一致，MarkdownView/ScrollView
      // 等同源；无主题时兑底 48）。
      const float wheel_step = context.theme.metrics().wheel_step > 0.0f
                                  ? context.theme.metrics().wheel_step
                                  : 48.0f;
      const float before_x = scroll_x_;
      const float before_y = scroll_y_;
      if (event.shift) {
        scroll_x_ = std::max(0.0f, scroll_x_ - event.wheel_delta * wheel_step);
      } else {
        scroll_y_ = std::max(0.0f, scroll_y_ - event.wheel_delta * wheel_step);
      }
      clamp_scroll(context);
      mark_dirty();
      notify_scroll(before_x, before_y);
      return true;
    }
    case EventKind::TextInput:
      if (event.text.empty()) return false;
      // 提交时预编辑串已被“结果串”取代，清掉临时显示（否则会与真正插入的文本重叠一段）。
      if (!preedit_.empty()) {
        preedit_.clear();
        mark_dirty();
      }
      insert_text(event.text);
      return true;
    case EventKind::ImeComposition:
      // 预编辑串只是**显示态**：不进 `text_`、不进撤销栈（见 `EventKind::ImeComposition`）。
      // 空串 = 组合结束（取消/提交），此时只需重绘一次把它擦掉。
      if (preedit_ == event.text) return true;
      preedit_ = event.text;
      preedit_cursor_ = event.preedit_cursor;
      mark_dirty();
      return true;
    case EventKind::KeyDown:
      // 未识别的键返回 false 冒泡（全局快捷键/焦点环由此获得落点）；
      // 认识的键（含未产生变更的合法处理，如 read_only 下 Ctrl+C）返回 true。
      return handle_key(context, event);
    default:
      return false;
  }
}

auto CodeEditor::handle_key(const RenderContext& context, const Event& event) -> bool {
  const std::string& key = event.key;
  const bool extend = event.shift;

  // Alt+↑ / Alt+↓：上/下移当前行（或选中行块）。**必须排在 Ctrl 分支之前**：
  // 这组键带 `alt` 而不带 `ctrl`，落到下面的无修饰分支会被当成普通方向键——
  // “文本一字未动、光标移了一行”看起来像“移行没生效”，最难从现象反推原因。
  if (event.alt && !event.ctrl && (key == "ArrowUp" || key == "ArrowDown")) {
    if (read_only_) return false;
    (void)move_lines(key == "ArrowUp" ? -1 : 1);
    return true;
  }

  if (event.ctrl || event.meta) {
    if (key == "a" || key == "A") {
      select_all();
      return true;
    }
    if (key == "c" || key == "C") {
      copy_selection_to_clipboard();
      return true;
    }
    if (key == "x" || key == "X") {
      if (read_only_) return true;
      const std::string picked = selected_text();
      if (picked.empty()) return true;
      copy_selection_to_clipboard();
      push_undo(false);
      delete_selection();
      notify_change();
      return true;
    }
    if (key == "v" || key == "V") {
      if (read_only_) return true;
      insert_text(paste_text_from_clipboard());
      return true;
    }
    if (key == "z" || key == "Z") {
      (event.shift ? redo() : undo());
      return true;
    }
    if (key == "y" || key == "Y") {
      redo();
      return true;
    }
    // Ctrl+D：选中下一处同词（帮助卡列着它，而实现里此前一个字都没有）。
    // 不在这里写 Alt+↑/↓——它们不带 ctrl，已在上面的 Alt 分支拦下。
    if (key == "d" || key == "D") {
      (void)select_next_occurrence();
      return true;
    }
    if (key == "/") {
      toggle_comment();
      return true;
    }
    if (key == "s" || key == "S") {
      if (on_submit) on_submit(text_);
      return true;
    }
    if (key == "Enter") {
      if (on_submit) on_submit(text_);
      return true;
    }
    if (key == "Home") {
      cursor_ = 0;
      anchor_ = extend ? anchor_ : cursor_;
      ensure_cursor_visible(context);
      mark_dirty();
      return true;
    }
    if (key == "End") {
      cursor_ = text_.size();
      anchor_ = extend ? anchor_ : cursor_;
      ensure_cursor_visible(context);
      mark_dirty();
      return true;
    }
    if (key == "Backspace") {
      erase_word(true);
      return true;
    }
    if (key == "Delete") {
      erase_word(false);
      return true;
    }
    if (key == "ArrowLeft") {
      move_word(-1, extend);
      return true;
    }
    if (key == "ArrowRight") {
      move_word(1, extend);
      return true;
    }
    // 未识别的 Ctrl/Alt/Meta 组合（Ctrl+S 保存、Ctrl+W 关标签等全局语义）：放行冒泡
    return false;
  }

  if (key == "Enter") {
    insert_newline();
  } else if (key == "Tab") {
    // 只读：Tab 无编辑语义 → **放行冒泡**，由 UiRoot 交回焦点环。
    // 若仍报“已消费”，焦点会被永久扣在只读视图上（Tab/Shift+Tab 都无响应）——
    // 只读视图恰恰是焦点环里走得进的元素。
    if (read_only_) return false;
    // **Shift+Tab = 反缩进**（编辑器通行手感；缺了它用户会以为“键坏了”）。
    //
    // 无选区时也要能反缩进：把选区指向“本行行首到本行行首”仍会走
    // `indent_selection(reverse)`，它对“起始行 == 结束行”成立（按行取缩进）。
    // 旧实现只看 `has_selection()`，于是 Shift+Tab 在没有选区时落到
    // `insert_text(indent_unit())`——**按 Shift+Tab 反而增加缩进**（实测确定）。
    if (event.shift) {
      if (has_selection()) {
        indent_selection(true);
      } else {
        // 无选区：把整行交给反缩进（选区取行首..行尾，不改变用户选择）。
        const std::size_t line = line_of_index(cursor_);
        const auto [line_begin, line_end] = line_range(line);
        anchor_ = line_begin;
        cursor_ = line_end;
        indent_selection(true);
        // 光标回到原来的列（不把用户扔到行尾）
        cursor_ = std::min(line_begin, text_.size());
        anchor_ = cursor_;
        mark_dirty();
        if (on_cursor_change) on_cursor_change();
      }
    } else if (has_selection()) {
      indent_selection(false);
    } else {
      insert_text(indent_unit());
    }
  } else if (key == "Backspace") {
    erase_backward();
  } else if (key == "Delete") {
    erase_forward();
  } else if (key == "ArrowLeft") {
    move_horizontal(-1, extend);
  } else if (key == "ArrowRight") {
    move_horizontal(1, extend);
  } else if (key == "ArrowUp") {
    move_vertical(context, -1, extend);
  } else if (key == "ArrowDown") {
    move_vertical(context, 1, extend);
  } else if (key == "Home") {
    smart_home(extend);
  } else if (key == "End") {
    move_to_edge(true, extend);
  } else if (key == "PageUp" || key == "PageDown" || key == "Pageup" || key == "Pagedown") {
    // 翻页 = 滚一屏 **且把光标带进视口**（主流编辑器语义）。
    //
    // 原先只改 `scroll_y_`：它不移动光标，而其后 `ensure_cursor_visible()` 又按
    // “光标恒在视口内”把滚动偏移拉回光标那一行——**光标在第 1 行时翻页永远原地不动**
    // （实测：scroll 手工设到 400，一按 PageDown 就被拉回 0）。光标先按可见行数移动，
    // 滚动随之跟上，两者不再打架。
    const bool down = key == "PageDown" || key == "Pagedown";
    const std::size_t rows = std::max<std::size_t>(1, visible_line_count(context) - 1);
    const std::size_t line = line_of_index(cursor_);
    const std::size_t total = line_count();
    const std::size_t target = down ? std::min(line + rows, total == 0 ? 0 : total - 1)
                                    : (line > rows ? line - rows : 0);
    cursor_ = index_at_column(target, column_of(cursor_));
    if (!extend) anchor_ = cursor_;
    ensure_cursor_visible(context);
    // 滚到“新光标恰好处于原先的相对位置”：向下把目标行顶到视口末，向上顶到视口首。
    scroll_y_ = static_cast<float>(target) * line_height_cache_ - kTopPadding;
    clamp_scroll(context);
    mark_dirty();
    if (on_cursor_change) on_cursor_change();
    return true;
  } else if (key == "Escape") {
    clear_selection();
    mark_dirty();
  } else {
    return false;  // 未认识的裸键：放行冒泡（全局快捷键/焦点环）
  }
  // —— 尾部收尾（所有分支共用）——
  //
  // ⚠ **不能在这里 `mark_dirty()`**（2026-12-04 定位到：40000 行文件敲回车
  // 56ms、`full_reason=damage_too_large`）。
  //
  // 基类 `mark_dirty()` 按**整个 `bounds_`** 上报，而一个大编辑器（984×590）
  // 占视口 63%，一报就过 55% 阈值 ⇒ 整帧——把上面各分支
  // （`insert_newline` / `erase_backward` 走 `notify_change` → `report_line_damage`，
  // 实测只报编辑行 107px）的增量上报**全部覆盖掉**。
  //
  // 但也不能直接删：`move_horizontal` / `move_vertical` / `smart_home` /
  // `move_to_edge` 这几个**自己不标脏**（纯光标移动），靠这里触发重绘。
  // 所以改成**按光标行**上报（与编辑行同一度量），既能覆盖光标移动，
  // 又不会退化成整块。
  ensure_cursor_visible(context);
  report_line_damage(line_of_index(cursor_));
  if (on_cursor_change) on_cursor_change();
  return true;
}

void CodeEditor::move_horizontal(int direction, bool extend) {
  cursor_ = direction < 0 ? utf8_prev(text_, cursor_) : utf8_next(text_, cursor_);
  cursor_ = std::min(cursor_, text_.size());
  if (!extend) anchor_ = cursor_;
}

void CodeEditor::move_vertical(const RenderContext& context, int direction, bool extend) {
  (void)context;
  const std::size_t line = line_of_index(cursor_);
  const std::size_t column = column_of(cursor_);
  const std::size_t total = line_count();
  const std::size_t target = direction < 0 ? (line == 0 ? 0 : line - 1)
                                           : std::min(line + 1, total == 0 ? 0 : total - 1);
  cursor_ = index_at_column(target, column);
  if (!extend) anchor_ = cursor_;
}

void CodeEditor::move_word(int direction, bool extend) {
  // 词移动语义（与主流编辑器一致）：向左停在**词首**、向右停在**词尾之后**，
  // 中间的空白/标点被跳过——不能把光标停在空白处（否则"回退到词首"会落空一格）。
  if (direction < 0) {
    while (cursor_ > 0 && !is_word_char(text_[utf8_prev(text_, cursor_)])) {
      cursor_ = utf8_prev(text_, cursor_);
    }
    while (cursor_ > 0 && is_word_char(text_[utf8_prev(text_, cursor_)])) {
      cursor_ = utf8_prev(text_, cursor_);
    }
  } else {
    while (cursor_ < text_.size() && !is_word_char(text_[cursor_])) {
      cursor_ = utf8_next(text_, cursor_);
    }
    while (cursor_ < text_.size() && is_word_char(text_[cursor_])) {
      cursor_ = utf8_next(text_, cursor_);
    }
  }
  if (!extend) anchor_ = cursor_;
}

void CodeEditor::move_to_edge(bool to_end, bool extend) {
  const std::size_t line = line_of_index(cursor_);
  cursor_ = to_end ? line_end(line) : line_start(line);
  if (!extend) anchor_ = cursor_;
}

void CodeEditor::move_document_edge(bool to_end, bool extend) {
  cursor_ = to_end ? text_.size() : 0;
  if (!extend) anchor_ = cursor_;
}

// ————————————————————————————————————————————————————————————————————————————
// 属性面 / 语义 / 动作
// ————————————————————————————————————————————————————————————————————————————

auto CodeEditor::semantics_text() const -> std::string { return language_; }

auto CodeEditor::semantics_value() const -> std::string {
  // 语义值给"当前行内容"：整篇代码塞进语义树既无意义也会撑爆控制通道响应
  const std::size_t line = line_of_index(cursor_);
  const auto [begin, end] = line_range(line);
  return text_.substr(begin, end - begin);
}

auto CodeEditor::semantics_flags() const -> SemanticsFlags {
  // 起手式必须是基类结果：`SemanticsFlags flags{}` 会**丢掉** visible/enabled/focused/
  // hovered/pressed —— 焦点经 UiRoot::set_focus 设置时，语义树与 `:focused` 选择器
  // 恒报 false（只直接调 set_focused 的单元测试看不出来）。
  SemanticsFlags flags = Element::semantics_flags();
  flags.editable = !read_only_;
  flags.scrollable = true;
  flags.selected = has_selection();
  return flags;
}

auto CodeEditor::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "text") return text_;
  if (name == "language") return language_;
  // 诊断计数（自动化/状态栏用）：总条数 + 错误条数——两者分开是因为
  // "有没有错"与"有多少提示"是两个问题（错误数决定能不能提交，提示数只影响观感）。
  if (name == "diagnostics") return std::to_string(diagnostics_.size());
  if (name == "diagnostic_errors") {
    std::size_t errors = 0;
    for (const auto& mark : diagnostics_) {
      if (mark.severity == DiagnosticSeverity::Error) ++errors;
    }
    return std::to_string(errors);
  }
  if (name == "hover_diagnostic") {
    const DiagnosticMark* hovered = hover_diagnostic();
    return hovered != nullptr ? hovered->message : std::string{};
  }
  if (name == "cursor") return std::to_string(cursor_);
  if (name == "line") return std::to_string(cursor_line() + 1);
  if (name == "column") return std::to_string(cursor_column() + 1);
  if (name == "lines") return std::to_string(line_count());
  if (name == "selection") {
    const auto [begin, end] = selection();
    return std::to_string(begin) + ":" + std::to_string(end);
  }
  if (name == "selected_text") return selected_text();
  // 行尾注解的**可观测面**（只读）：`行号:文本` 逗号分隔。
  //
  // 为何要暴露：注解是像素级产物，"有没有真进装饰表"在控制通道上否则只能靠截图
  // 指纹（对内容变化不敏感，且需要 Pillow）。这个属性让 e2e 能断言
  // 「哪一行有注解、文字是什么」——blame 只标光标行这条语义尤其需要它。
  if (name == "end_annotations") {
    std::string out;
    for (const auto& mark : line_marks_) {
      if (mark.end_text.empty()) continue;
      if (!out.empty()) out += ",";
      out += std::to_string(mark.line) + ":" + mark.end_text;
    }
    return out;
  }
  if (name == "read_only") return read_only_ ? "true" : "false";
  if (name == "highlight") return highlight_enabled_ ? "true" : "false";
  if (name == "show_line_numbers") return show_line_numbers_ ? "true" : "false";
  if (name == "tab_width") return std::to_string(tab_width_);
  if (name == "indent_guides") return indent_guides_ ? "true" : "false";
  if (name == "auto_pairs") return auto_pairs_ ? "true" : "false";
  if (name == "scroll_beyond_last_line") return scroll_beyond_ ? "true" : "false";
  if (name == "scroll") {
    return std::format("{:.1f},{:.1f}", static_cast<double>(scroll_x_),
                       static_cast<double>(scroll_y_));
  }
  if (name == "first_visible_line" || name == "visible_lines") {
    // **不做视口推理**：这两个量需要文本度量（行高/字体），而属性面没有
    // `RenderContext`。曾经想过“把 arrange 收到的上下文指针缓存起来”，
    // 那是错的——`UiRoot::render_context()` **按值返回**，缓存它的指针会悬垂
    // （实测：控制通道 `get` 当场 SIGSEGV，崩在字体度量里）。
    //
    // 现口径：从 `bounds_` 与行高缓存（绘制过一次就有值）推导，拿不到就如实退化为
    // “第一行 / 总行数”。调用方若需要精确视口，用带上下文的重载
    // `first_visible_line(context)` / `visible_line_count(context)`。
    const float height = line_height_cache_;
    if (height <= 0.0f || bounds_.height <= 0.0f) {
      return name == "first_visible_line" ? std::string("1") : std::to_string(line_count());
    }
    const auto visible =
        std::max<std::size_t>(1, static_cast<std::size_t>(bounds_.height / height));
    if (name == "visible_lines") return std::to_string(visible);
    const float top = std::max(0.0f, scroll_y_ - kTopPadding);
    const auto first =
        std::min(static_cast<std::size_t>(std::ceil(static_cast<double>(top / height))),
                 line_count() - 1);
    return std::to_string(first + 1);
  }
  if (name == "font_size") return std::format("{}", font_size());
  // 字体档位（倍数）：读回的是**输入値**而非解析后的像素——两个属性各自有存在的理由
  //（`font_size` 回答“多大”，`font_scale` 回答“相对正文多少倍”）。
  if (name == "font_scale") return std::format("{}", font_scale_);
  // 行盒几何（自动化核“文字/光标在行里坐得对不对”用）：直接从**框架的** LineGeometry 报出，
  // 与绘制同一份数据——量尺不必自己再算一遍。
  if (name == "line_height") return std::format("{:.2f}", line_height_cache_);
  // 行内动作的诊断面（e2e 用）：点击是否到达本组件、按钮列算在哪里。
  if (name == "gutter_hit_count") return std::to_string(gutter_hit_probe_);
  if (name == "gutter_action_x") return std::format("{:.1f}", gutter_probe_action_x_);
  if (name == "gutter_action_w") return std::format("{:.1f}", gutter_probe_action_w_);
  if (name == "hover_line") return std::to_string(hover_line_);
  // 行号栏 / 正文区的几何（e2e 与观感校对用：不必重编就能核对重叠）。
  if (name == "gutter_width") return std::format("{:.1f}", gutter_cache_);
  if (name == "content_left") return std::format("{:.1f}", bounds_.x + content_left_inset());
  if (name == "content_right") return std::format("{:.1f}", content_right_limit());
  if (name == "content_band_width") return std::format("{:.1f}", content_band().width);
  if (name == "text_offset") return std::format("{:.2f}", line_geometry_cache_.origin_y);
  if (name == "caret_top") return std::format("{:.2f}", line_geometry_cache_.ink_top);
  // 光标闪烁相位（0=隐 1=显 -1=没在闪）。
  //
  // 为何要把它抬到属性面：光标是**每秒只翻两次**的像素变化，截图/像素哈希
  // 很容易恰好跨过翻转点而“看不到动”（实测：连拍 10 张全一样）。而“它在不在闪”
  // 是行为契约，不该只能靠肉眼盯屏确认。
  if (name == "caret_blink") return std::to_string(caret_blink_.last_visible());
  // 高亮覆盖面（已扫行数 / 总行数）：
  //
  // 为何上属性面：大文件上色走**渐进**（每帧一个时间预算），于是“扫完了没有”
  // 是一个真实的外部可观测状态——测试靠 `needs_frame()` 断言它**不可靠**
  //（实测：回退掉续扫机制后，`needs_frame` 仍可能因别的动画为真，测试恒绿）。
  // 有了这个值，回归测试可以直接钉住“扫完 / 没扫完”。
  // 全量高亮重建的**累计次数**：诊断/测试用。
  //
  // 为何需要它：`highlight_progress`（已扫行数）**区分不出**“增量重扫几行”
  // 与“清空重扫全表”——小文本一帧就能扫完，两者进度都到 100%。
  // 而 `full_ok` 判据写错（恒真）会让每次键入都清空重扫，正是实测踩到的缺陷。
  // 回归测试用这个计数的**增量**判定（正常键入应为 0）。
  if (name == "highlight_full_rebuilds") return std::to_string(full_rebuilds_);
  // **高亮重建进度**（诊断）：`已扫到行/总行数`。
  //
  // 为何要暴露：全量重扫走时间预算（`kHighlightBudgetMs`，默认 8ms/帧），
  // 所以「打开/切标签后要多久上齐色」= 总行数 / 每帧能扫的行数。没有这个数，
  // 只能看到「帧一直在跑」却不知道是"还在扫"还是"扫完又反复标脏"。
  if (name == "highlight_progress") {
    // **已扫到的行号 / 总行数**。
    //
    // ⚠ 这个属性踩过两个坑，都记在这里免得后人再试：
    //
    // ① 第一版返回 `line_spans_.size()`（容器尺寸）——恒等于总行数，于是"进度"
    //    永远满，`code_editor_large_text_highlights_incrementally` 恒红（那条用例
    //    正是靠它断言语预算截断生效）。
    // ② 第二版改成"从头部数**连续非空 token 的行**"——对 C++ 对，但对 Markdown
    //    **错**：空行/纯文本行本来就不产生 token，于是打开 `.md` 时进度显示
    //    `1/1643`（第 2 行是空行就停了），看起来像"只有首行有高亮"。
    //
    // 现在直接用扫描器自己记的进度（`highlight_scanned_lines_`），与 token 内容无关。
    return std::format("{}/{}", highlight_scanned_lines_, line_spans_.size());
  }

  if (name == "highlight_progress") {
    const std::size_t total = line_spans_.empty() ? 0U : line_spans_.size();
    std::size_t done = 0;
    // 已扫 = 从头部起连续有 token 的行数（`line_states_` 跟着 token 一起推进）。
    while (done < total && done < line_tokens_.size() && !line_tokens_[done].empty()) ++done;
    return std::format("{}/{}", done, total);
  }
  if (name == "ink_height") return std::format("{:.2f}", line_geometry_cache_.ink_height);
  if (name == "baseline") return std::format("{:.2f}", line_geometry_cache_.baseline);
  if (name == "find_needle") return find_needle_;
  if (name == "find_word") return find_word_ ? "true" : "false";
  if (name == "find_case") return find_case_ ? "true" : "false";
  if (name == "find_matches") return std::to_string(find_matches_.size());
  if (name == "find_active") {
    return find_active_ == kNoFindMatch ? std::string("-1") : std::to_string(find_active_);
  }
  return Element::get_property(name);
}

auto CodeEditor::set_property(std::string_view name, std::string_view value) -> bool {
  const auto parse_size = [](std::string_view text) -> std::optional<std::size_t> {
    try {
      return static_cast<std::size_t>(std::stoull(std::string(text)));
    } catch (...) {
      return std::nullopt;
    }
  };
  const auto truthy = [](std::string_view text) {
    return text == "true" || text == "1" || text == "yes";
  };
  if (name == "font_scale") {
    try {
      set_font_scale(std::stof(std::string(value)));
      return true;
    } catch (...) {
      return false;
    }
  }
  if (name == "font_size") {
    // 负值/零 = 恢复“跟随主题”（与 `set_font_size` 的语义一致）。
    try {
      const float size = std::stof(std::string(value));
      font_size_px_ = size > 0.0f ? size : -1.0f;
      mark_layout_dirty();
      return true;
    } catch (...) {
      return false;
    }
  }
  if (name == "text") {
    // 属性面写入（多来自控制通道/自动化）**通知** `on_change`，与 Input 同一决议：
    // 宿主把 `on_change` 当“文本变了”的唯一钩子，静默改会出现
    // “`get` 读回来是新文本、宿主状态里还是旧的”。C++ API `set_text` 仍静默
    // （程序化装载不冒充用户编辑，见其实现处的注释）。
    const std::string before = text_;
    set_text(std::string(value));
    if (text_ != before && on_change) on_change(text_);
    return true;
  }
  if (name == "language") {
    set_language(std::string(value));
    return true;
  }
  if (name == "cursor") {
    if (const auto index = parse_size(value); index.has_value()) {
      set_cursor_index(*index);
      return true;
    }
    return false;
  }
  if (name == "selection") {
    const std::size_t separator = value.find(':');
    if (separator == std::string_view::npos) return false;
    const auto begin = parse_size(value.substr(0, separator));
    const auto end = parse_size(value.substr(separator + 1));
    if (!begin.has_value() || !end.has_value()) return false;
    set_selection(*begin, *end);
    return true;
  }
  if (name == "read_only") {
    set_read_only(truthy(value));
    return true;
  }
  // 两个查找选项改完都要**重建命中表**：不重建就会出现“勾了全词、命中数还是旧的”，
  // 而高亮画的是旧命中——选项与界面静默分岔。
  if (name == "find_word") {
    find_word_ = truthy(value);
    find_active_set_ = false;
    find_active_ = kNoFindMatch;
    rebuild_find_matches();
    mark_dirty();
    return true;
  }
  if (name == "find_case") {
    find_case_ = truthy(value);
    find_active_set_ = false;
    find_active_ = kNoFindMatch;
    rebuild_find_matches();
    mark_dirty();
    return true;
  }
  if (name == "highlight") {
    set_highlight_enabled(truthy(value));
    return true;
  }
  if (name == "show_line_numbers") {
    set_show_line_numbers(truthy(value));
    return true;
  }
  if (name == "tab_width") {
    if (const auto width = parse_size(value); width.has_value()) {
      set_tab_width(static_cast<int>(*width));
      return true;
    }
    return false;
  }
  if (name == "indent_guides") {
    set_indent_guides(truthy(value));
    return true;
  }
  if (name == "auto_pairs") {
    set_auto_pairs(truthy(value));
    return true;
  }
  if (name == "scroll") {
    const std::size_t comma = value.find(',');
    const float before_x = scroll_x_;
    const float before_y = scroll_y_;
    try {
      if (comma == std::string_view::npos) {
        set_scroll_offset(0.0f, static_cast<float>(std::stod(std::string(value))));
      } else {
        set_scroll_offset(static_cast<float>(std::stod(std::string(value.substr(0, comma)))),
                          static_cast<float>(std::stod(std::string(value.substr(comma + 1)))));
      }
      // 属性面写入也是一次滚动（并列视图的同步会互写属性）——
      // 不通知会让「拖左栅滚、右栅不动」。
      notify_scroll(before_x, before_y);
      return true;
    } catch (...) {
      return false;
    }
  }
  if (name == "scroll_beyond_last_line") {
    set_scroll_beyond_last_line(truthy(value));
    return true;
  }
  if (name == "goto_line" || name == "line") {
    if (const auto line = parse_size(value); line.has_value()) {
      goto_line(*line);
      return true;
    }
    return false;
  }
  return Element::set_property(name, value);
}

auto CodeEditor::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"text",   "language",  "cursor",   "line",       "column",     "lines",
          "selection", "selected_text", "read_only", "highlight", "show_line_numbers",
          "tab_width", "indent_guides", "auto_pairs", "scroll_beyond_last_line", "font_size",
          "font_scale", "scroll",
          "first_visible_line", "visible_lines", "goto_line", "find_needle", "find_matches",
              "find_active", "find_case",  "find_word", "line_height", "text_offset", "caret_top",
    "ink_height", "baseline", "caret_blink", "highlight_progress",
    "highlight_full_rebuilds", "diagnostics",
    "diagnostic_errors", "hover_diagnostic", "end_annotations",
    // 行内动作的诊断面（e2e 用）
    "gutter_hit_count", "gutter_action_x", "gutter_action_w", "hover_line",
    // 行号栏 / 正文区几何
    "gutter_width", "content_left", "content_right", "content_band_width"});
}

auto CodeEditor::property_schema() const -> std::span<const PropertyDesc> {
  static constexpr PropertyDesc kDescs[] = {
      {.name = "text", .type = PropertyType::Multiline, .summary = "编辑内容"},
      {.name = "language", .type = PropertyType::Text, .summary = "语法高亮语言（cpp/js/…）"},
      {.name = "read_only", .type = PropertyType::Boolean, .summary = "只读（仍可选中/滚动）"},
      {.name = "show_line_numbers", .type = PropertyType::Boolean, .summary = "是否显示行号槽"},
      {.name = "tab_width",
       .type = PropertyType::Integer,
       .min_value = 1.0f,
       .max_value = 16.0f,
       .step = 1.0f,
       .summary = "Tab 展开宽度（空格数）"},
      {.name = "indent_guides", .type = PropertyType::Boolean, .summary = "是否画缩进对齐线"},
      {.name = "auto_pairs", .type = PropertyType::Boolean, .summary = "自动配对括号/引号"},
      {.name = "font_scale",
       .type = PropertyType::Number,
       .min_value = 0.5f,
       .max_value = 3.0f,
       .step = 0.05f,
       .summary = "字号缩放（相对主题基准）"},
      {.name = "scroll",
       .type = PropertyType::Number,
       .min_value = 0.0f,
       .max_value = 1000000.0f,
       .step = 1.0f,
       .summary = "纵向滚动偏移（px）"},
  };
  return kDescs;
}


// —— 查找与替换 ——

auto CodeEditor::set_find(std::string needle, FindOptions options) -> std::size_t {
  find_needle_ = std::move(needle);
  find_case_ = options.case_sensitive;
  find_word_ = options.whole_word;
  find_enabled_ = !find_needle_.empty();
  find_active_set_ = false;
  find_active_ = kNoFindMatch;
  rebuild_find_matches();
  mark_dirty();
  return find_matches_.size();
}

void CodeEditor::clear_find() {
  find_needle_.clear();
  find_matches_.clear();
  find_enabled_ = false;
  find_active_set_ = false;
  find_active_ = kNoFindMatch;
  mark_dirty();
}

void CodeEditor::rebuild_find_matches() {
  find_matches_.clear();
  find_line_ranges_.clear();
  if (find_needle_.empty()) return;
  // 大小写不敏感：ASCII 折叠后逐位置比较（图标/编辑器场景的务实口径；
  // Unicode case-fold 超出子集范围，CJK 不受影响）
  const auto fold = [](std::string& text) {
    for (char& ch : text) {
      if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
  };
  std::string haystack = text_;
  std::string needle = find_needle_;
  if (!find_case_) {
    fold(haystack);
    fold(needle);
  }
  std::size_t at = 0;
  while (at + needle.size() <= haystack.size()) {
    const std::size_t hit = haystack.find(needle, at);
    if (hit == std::string::npos) break;
    at = hit + needle.size();  // 不重叠
    // 全词：两侧都不得是词字符（与 `word_bounds` 同一套 `is_word_char` 判据——
    // 两处各写一份的话，“双击选中什么”与“全词匹配什么”会静默错位）。
    if (find_word_) {
      const bool left_ok = hit == 0 || !is_word_char(haystack[hit - 1]);
      const bool right_ok = at >= haystack.size() || !is_word_char(haystack[at]);
      if (!left_ok || !right_ok) continue;
    }
    find_matches_.emplace_back(hit, at);
  }
  // —— 按行分桶（2026-10-18，实测驱动）——
  //
  // 为何需要（实测踩到）：绘制时曾是“每一可见行 × 全部命中”两层循环——
  // 命中数 100 万时编辑帧 paint 从 17.4ms 涨到 **74.2ms**（4.2×），
  // 而绝大多数命中都落在屏幕之外，纯属白扫。
  // 现在建一张“行 → [首, 末) 命中下标”的表，绘制时只遍历本行那几条。
  // 建表是 O(命中数) 的一趟（本来就要扫一遍找命中），不新增量级。
  if (find_matches_.empty()) return;
  rebuild_spans();
  find_line_ranges_.assign(line_spans_.size(), {0, 0});
  std::size_t line = 0;
  for (std::size_t index = 0; index < find_matches_.size(); ++index) {
    const std::size_t hit = find_matches_[index].first;
    // 前进到包含 `hit` 的行（命中天然升序，所以行号单调不减）。
    while (line + 1 < line_spans_.size() && hit >= line_spans_[line].second + 1) ++line;
    auto& range = find_line_ranges_[line];
    if (range.second == 0) range.first = index;   // 本行第一条
    range.second = index + 1;                     // 半开区间的末
  }
}

/// 本行范围内的查找命中下标区间 `[first, last)`（无命中则两者相等）。
[[nodiscard]] auto CodeEditor::find_range_of_line(std::size_t line) const
    -> std::pair<std::size_t, std::size_t> {
  if (line >= find_line_ranges_.size()) return {0, 0};
  const auto& range = find_line_ranges_[line];
  if (range.second == 0) return {range.first, range.first};
  return range;
}

void CodeEditor::select_find_match(std::size_t index) {
  if (index >= find_matches_.size()) return;
  const auto [begin, end] = find_matches_[index];
  cursor_ = end;
  anchor_ = begin;
  find_active_ = index;
  find_active_set_ = true;
  clamp_cursor();
  mark_dirty();
}

auto CodeEditor::find_next(bool backward) -> std::size_t {
  if (find_matches_.empty() || !find_enabled_) return static_cast<std::size_t>(-1);
  if (!find_active_set_) {
    // 从光标位置就近起步（VSCode 同族：从光标向下找第一个）
    std::size_t best = 0;
    for (std::size_t i = 0; i < find_matches_.size(); ++i) {
      if (find_matches_[i].first >= cursor_) {
        best = i;
        break;
      }
      best = i;  // 一直到最后都没 >= cursor → 环绕到最后命中（backward 语义起点）
    }
    if (!backward) {
      // 光标之后第一个；若全在光标前 → 环绕到 0
      best = 0;
      bool found = false;
      for (std::size_t i = 0; i < find_matches_.size(); ++i) {
        if (find_matches_[i].first >= cursor_) {
          best = i;
          found = true;
          break;
        }
      }
      if (!found) best = 0;
    }
    select_find_match(best);
    return best;
  }
  std::size_t next = find_active_;
  if (backward) {
    next = next == 0 ? find_matches_.size() - 1 : next - 1;
  } else {
    next = next + 1 >= find_matches_.size() ? 0 : next + 1;
  }
  select_find_match(next);
  return next;
}

auto CodeEditor::replace_current(std::string_view replacement) -> bool {
  if (read_only_ || !find_active_set_ || find_active_ >= find_matches_.size()) {
    return false;
  }
  const auto [begin, end] = find_matches_[find_active_];
  push_undo(false);
  text_.replace(text_.begin() + static_cast<std::ptrdiff_t>(begin),
                text_.begin() + static_cast<std::ptrdiff_t>(end), replacement);
  cursor_ = begin + replacement.size();
  anchor_ = cursor_;
  // 重算命中，然后跳到「被替换处的下一个命中」（VSCode 语义：替换 → 前进）。
  // 注意不能先 notify_change（它也会刷新命中表）——统一走这里的语义。
  rebuild_find_matches();
  find_active_set_ = !find_matches_.empty();
  if (find_active_set_) {
    std::size_t next = kNoFindMatch;
    for (std::size_t i = 0; i < find_matches_.size(); ++i) {
      if (find_matches_[i].first >= cursor_) {
        next = i;
        break;
      }
    }
    if (next == kNoFindMatch) next = 0;  // 环绕
    select_find_match(next);
  } else {
    find_active_ = kNoFindMatch;
  }
  clamp_cursor();
  mark_layout_dirty();
  mark_highlight_dirty();
  mark_dirty();
  notify_change();
  return true;
}

auto CodeEditor::replace_all(std::string_view replacement) -> std::size_t {
  if (read_only_ || find_matches_.empty()) return 0;
  push_undo(false);
  std::string out;
  out.reserve(text_.size());
  std::size_t at = 0;
  for (const auto& [begin, end] : find_matches_) {
    out.append(text_, at, begin - at);
    out.append(replacement);
    at = end;
  }
  out.append(text_, at, text_.size() - at);
  const std::size_t count = find_matches_.size();
  text_ = std::move(out);
  cursor_ = std::min(cursor_, text_.size());
  anchor_ = cursor_;
  refresh_find_after_edit();
  notify_change();
  return count;
}

void CodeEditor::refresh_find_after_edit() {
  if (!find_enabled_) return;
  rebuild_find_matches();
  find_active_ = find_matches_.empty() ? kNoFindMatch : 0;
  find_active_set_ = !find_matches_.empty();
  clamp_cursor();
  mark_layout_dirty();
  mark_highlight_dirty();
  mark_dirty();
}

auto CodeEditor::invoke_action(std::string_view action, std::string_view argument) -> bool {
  if (action == "focus" || action == "activate") return true;  // 焦点由 UiRoot 统一设置
  if (action == "select_all") {
    select_all();
    return true;
  }
  if (action == "undo") return undo();
  if (action == "redo") return redo();
  if (action == "clear_selection") {
    clear_selection();
    mark_dirty();
    return true;
  }
  if (action == "insert") {
    insert_text(argument);
    return true;
  }
  if (action == "copy") {
    copy_selection_to_clipboard();
    return true;
  }
  if (action == "cut") {
    const std::string picked = selected_text();
    if (picked.empty() || read_only_) return false;
    copy_selection_to_clipboard();
    push_undo(false);
    delete_selection();
    notify_change();
    return true;
  }
  if (action == "paste") {
    if (read_only_) return true;
    insert_text(paste_text_from_clipboard());
    return true;
  }
  if (action == "comment") return toggle_comment();
  // 控制通道 / 宿主可驱动的三项编辑动作（与键盘走**同一入口**，
  // 避免“快捷键能用、动作面不能用”这种两条腿不一样长的局面）。
  if (action == "select_next_occurrence") return select_next_occurrence();
  if (action == "move_line_up") return move_lines(-1);
  if (action == "move_line_down") return move_lines(1);
  if (action == "move_lines") {
    try {
      return move_lines(std::stoi(std::string(argument)));
    } catch (...) {
      return false;
    }
  }
  if (action == "indent") {
    indent_selection(false);
    return true;
  }
  if (action == "dedent") {
    indent_selection(true);
    return true;
  }
  if (action == "goto_line") {
    try {
      const auto line = static_cast<std::size_t>(std::stoull(std::string(argument)));
      goto_line(line);
      return true;
    } catch (...) {
      return false;
    }
  }
  if (action == "scroll_to_line") {
    try {
      scroll_to_line(static_cast<std::size_t>(std::stoull(std::string(argument))));
      return true;
    } catch (...) {
      return false;
    }
  }
  if (action == "scroll_by") {
    // 参数是 `dy`（正 = 向下），与 `scroll_by(dx, dy)` 的纵向分量同向。
    try {
      scroll_by(0.0f, static_cast<float>(std::stod(std::string(argument))));
      return true;
    } catch (...) {
      return false;
    }
  }
  if (action == "reveal_line") {
    // 跳转并**保证可见**（goto_line 不滚屏）——示例“搜索命中 → 跳到该行”的落点。
    try {
      const auto line = static_cast<std::size_t>(std::stoull(std::string(argument)));
      goto_line(line);
      scroll_to_line(line);
      return true;
    } catch (...) {
      return false;
    }
  }
  if (action == "set_text") {
    set_text(std::string(argument));
    return true;
  }
  if (action == "find") {
    // argument: "needle" / "needle|case" / "needle|case|word"（case/word：0/1）
    const std::size_t bar = argument.find('|');
    if (bar == std::string_view::npos) {
      set_find(std::string(argument), FindOptions{});
      return true;
    }
    const std::string_view needle = argument.substr(0, bar);
    const std::string_view rest = argument.substr(bar + 1);
    const std::size_t bar2 = rest.find('|');
    const FindOptions options{.case_sensitive = rest.substr(0, bar2) == "1",
                              .whole_word = bar2 != std::string_view::npos &&
                                            rest.substr(bar2 + 1) == "1"};
    set_find(std::string(needle), options);
    return true;
  }
  if (action == "clear_find") {
    clear_find();
    return true;
  }
  if (action == "find_next") return find_next(false) != static_cast<std::size_t>(-1);
  if (action == "find_prev") return find_next(true) != static_cast<std::size_t>(-1);
  if (action == "replace") return replace_current(argument);
  if (action == "replace_all") return replace_all(argument) > 0;
  return false;
}

}  // namespace st::ui

// ── 组件登记（`st/ui/component_registry.hpp`）────────────────────────
//
// 一行一个组件，展开后包含**静态登记**（本 .o 进产物即在 main 前完成注册）
// 与**导入锚点**（`import_components<T>()` 取它的地址，把本 .o 拉进产物）。
// 所以：真的用到组件 → 自动注册；要按名字建 → 另调 import。
ST_UI_COMPONENT_IMPL(::st::ui::CodeEditor);
