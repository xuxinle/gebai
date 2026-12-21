#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/editor/code_editor.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <format>

#include "st/core/string.hpp"
#include "st/ui/text/line_layout.hpp"
#include "st/ui/text/text_port.hpp"

namespace st::ui {

namespace {

/// 从渲染上下文取文本端口（`RenderContext::text` 为空时退化为无字体实现）。
///
/// 为何不直接用 `context.text`：它可为空（纯几何测量场景），
/// 而空端口的 `measure_width` 仍有定义行为（返回 0）——直接解引用会崩。
auto text_port_of(const RenderContext& context) -> const TextPort& {
  return context.text != nullptr ? *context.text : NullTextPort::instance();
}

/// 光标宽度。
constexpr float kCaretWidth = 2.0F;

/// token 类型 → 调色板颜色。
/// 令牌类别 → 语法色板取色。
///
/// `bracket_level`：括号的嵌套深度（0 = 不是括号）。非 0 时**优先于**
/// `TokenKind` 取色——否则 `punctuation` 会把所有括号压成同一个颜色，
/// 多层次嵌套就完全看不出结构。
///
/// 深度由**词法器**在扫描时给出（`text::Token::bracket_level`）：它才知道
/// 字符串/注释里的同名符号不算，而绘制层拿不到这个信息。
/// 制表符展开结果：`text` 是展开后的串，`map` 把**原串字节偏移**映射到 `text` 偏移。
///
/// 为何要 `map`：token 的 `begin/end` 是**原始**行内偏移，而绘制/量宽用的是
/// 展开后的串。不过这张表，含 Tab 的行颜色会整体错位。
struct TabExpansion {
  std::string text{};
  std::vector<std::size_t> map{};
};

/// 把一行里的 `\t` 补到下一个制表位（与旧实现同一口径）。
auto expand_tabs_with_map(std::string_view row, std::size_t tab_width) -> TabExpansion {
  TabExpansion out;
  out.map.resize(row.size() + 1);
  out.text.reserve(row.size() + 8);
  const std::size_t width = std::max<std::size_t>(1, tab_width);
  std::size_t column = 0;   // 逻辑列（码点）
  for (std::size_t index = 0; index < row.size();) {
    out.map[index] = out.text.size();
    if (row[index] == '\t') {
      // 补到下一个制表位（列 0 的 Tab 展开为 width 个空格）
      const std::size_t filler = width - (column % width);
      out.text.append(filler, ' ');
      column += filler;
      ++index;
      continue;
    }
    // 非 ASCII：整码点一起走（避免把多字节字符截成单字节）
    const auto lead = static_cast<unsigned char>(row[index]);
    const std::size_t next = lead < 0x80U ? index + 1 : st::utf8_next(row, index);
    out.text.append(row.substr(index, next - index));
    out.map[next] = out.text.size();
    ++column;
    index = next;
  }
  out.map[row.size()] = out.text.size();
  return out;
}

auto token_color(const Theme& theme, text::TokenKind kind,
                 std::uint8_t bracket_level = 0) -> math::Color {
  if (bracket_level > 0) {
    return st::ui::bracket_level(theme.syntax(), bracket_level);
  }
  const auto& syntax = theme.syntax();
  switch (kind) {
    case text::TokenKind::Keyword:
      return syntax.keyword;
    case text::TokenKind::Type:
      return syntax.type;
    case text::TokenKind::String:
      return syntax.string;
    case text::TokenKind::Number:
      return syntax.number;
    case text::TokenKind::Comment:
      return syntax.comment;
    case text::TokenKind::Function:
      return syntax.function;
    case text::TokenKind::Operator:
      return syntax.operator_;
    case text::TokenKind::Punctuation:
      return syntax.punctuation;
    case text::TokenKind::Preprocessor:
      return syntax.preprocessor;
    case text::TokenKind::Builtin:
      return syntax.builtin;
    case text::TokenKind::Attribute:
      return syntax.attribute;
    case text::TokenKind::Key:
      return syntax.key;
    case text::TokenKind::Tag:
      return syntax.tag;
    case text::TokenKind::Plain:
    default:
      return syntax.plain;
  }
}

}  // namespace

auto EditorThemeSnapshot::of(const Theme& theme) noexcept -> EditorThemeSnapshot {
  EditorThemeSnapshot snapshot;
  snapshot.mode = theme.mode();
  snapshot.name = theme.name();
  snapshot.font_base = theme.metrics().font_base;
  const auto& colors = theme.colors();
  snapshot.text = colors.text;
  snapshot.surface_sunken = colors.surface_sunken;
  snapshot.surface_alt = colors.surface_alt;
  const auto& syntax = theme.syntax();
  snapshot.syntax_plain = syntax.plain;
  snapshot.syntax_keyword = syntax.keyword;
  snapshot.syntax_string = syntax.string;
  snapshot.syntax_comment = syntax.comment;
  snapshot.syntax_number = syntax.number;
  snapshot.syntax_current_line = syntax.current_line;
  snapshot.syntax_cursor = syntax.cursor;
  return snapshot;
}

struct CodeEditor::Impl {
  /// 编辑器文本变化时自动维护几何（订阅在构造时建立）。
  std::size_t subscription{0};

  /// 进程内剪贴板（无宿主时的降级轨）。
  std::string clipboard{};
};

auto CodeEditor::editor_clipboard() -> std::string& {
  // 进程级单例（**有意**）：同一进程内多个编辑器共享剪贴板，
  // 与重写前语义一致（Ctrl+C 在这里、Ctrl+V 在另一个编辑器里能拿到）。
  // lint-allow: L8 跨编辑器共享的进程生存期状态
  static std::string clipboard;
  return clipboard;
}

CodeEditor::CodeEditor()
    : impl_(std::make_unique<Impl>()),
      // 槽内动作按钮的复用池以**本编辑器**为父元素（池子自己 `add_child`）。
      // 放在初始化列表：`ChildPool` 没有默认构造（必须有父元素才能挂子元素）。
      gutter_buttons_(*this) {
  // 文本类组件**默认可聚焦**（`UiRoot` 的点击聚焦走 `hit_test → focusable() && set_focus`，
  // 不可聚焦时点击永远聚焦不了编辑器——实测过的 P2-C 死循环）。
  set_focusable(true);

  // 行号槽的列**在构造时就装好**。
  //
  // 为何不能只在 `apply_theme` 里装：`apply_theme` 在主题未变时**直接 return**
  // （那是为了不每帧重算几何），于是首次构造后若宿主没换主题，`Gutter` 一直是空的——
  // 行号根本不会出现（实测：整个行号栏不渲染）。
  install_gutter_columns();
  gutter_.install_change_bars(&lines_, &layout_);

  // 文本变化 → 几何失效 + 高亮失效
  impl_->subscription = text_.on_change([this](const TextView::Change& change) {
    geometry_dirty_ = true;
    lines_.apply_change(change);
    // 光标夹取（删除可能让光标越界）
    auto clamped = carets_.primary();
    clamped.caret = std::min(clamped.caret, text_.size());
    clamped.anchor = std::min(clamped.anchor, text_.size());
    carets_.set_primary(clamped);
    // **文本变了就必须重绘**：本订阅只标 `geometry_dirty_`（那是"几何要重算"），
    // 不等于"要重画"。少了这两行，打字/删除的画面更新要靠别的路径捎带触发——
    // 那就是"改了但看不出来"这一类缺陷的来源（与拖拽选择同源）。
    mark_dirty();
    record_damage_rect(bounds_);
  });
  text_.on_undo_redo([this](std::size_t cursor) {
    carets_.set_primary_bare(std::min(cursor, text_.size()));
    geometry_dirty_ = true;
  });
}

CodeEditor::~CodeEditor() = default;

// ————————————————————————————— 内容 —————————————————————————————

void CodeEditor::set_text(std::string text) {
  text_.set_text(std::move(text));
  carets_.reset(0);
  scroll_ = math::Point{};
  lines_.clear_all();
  line_tokens_.clear();
  geometry_dirty_ = true;
}

void CodeEditor::replace_text_keep_state(std::string text) {
  replace_text_impl(std::move(text), /*as_edit=*/false);
}

void CodeEditor::replace_text_as_edit(std::string text) {
  replace_text_impl(std::move(text), /*as_edit=*/true);
}

void CodeEditor::replace_text_impl(std::string text, bool as_edit) {
  if (text_.text() == text) {
    return;   // 文本没变：什么都不用做
  }

  // ① 把光标/选择记成**（逻辑行, 列）**
  //
  // 为何不用字节偏移：插入/删除行后同一偏移指向不同内容（往前面加一行，
  // 旧偏移就跑到半行中间）。“第几行的第几列”是唯一稳定的坐标。
  const auto locate = [this](std::size_t offset) {
    const std::size_t safe = std::min(offset, text_.size());
    return text_.line_column(safe);   // std::pair<行, 列>
  };
  const auto caret_pos = locate(carets_.primary().caret);
  const auto anchor_pos = locate(carets_.primary().anchor);
  const float keep_x = scroll_.x;
  const float keep_y = scroll_.y;

  // ② 换文本
  //
  // `as_edit` 走 `TextView::replace`（会压撤销栈）；否则走 `set_text`
  //（不压栈——宿主重排不是用户编辑，往栈里塞几十步会废掉撤销历史）。
  if (as_edit) {
    (void)text_.replace(0, text_.size(), text);
  } else {
    text_.set_text(std::move(text));
  }

  // ③ 按（行, 列）重定位光标；行/列超出新文本时夹到末尾
  const auto restore = [this](std::pair<std::size_t, std::size_t> pos) {
    const std::size_t line = std::min(pos.first, text_.line_count() - 1);
    const std::size_t begin = text_.line_begin(line);
    const auto content = text_.line_text(line);
    return begin + std::min(pos.second, content.size());
  };
  const std::size_t caret = restore(caret_pos);
  const std::size_t anchor = restore(anchor_pos);
  carets_.reset(CaretState{caret, anchor});

  // ④ 恢复滚动（不恢复就是“每敲一个字视口回顶”）
  scroll_ = math::Point{keep_x, keep_y};

  lines_.clear_all();
  line_tokens_.clear();   // 文本变了：高亮必须重算
  geometry_dirty_ = true;
  clamp_scroll();
}

auto CodeEditor::text() const -> const std::string& { return text_.text(); }

auto CodeEditor::line_count() const -> std::size_t { return text_.line_count(); }

auto CodeEditor::line_text(std::size_t line) const -> std::string_view {
  if (line == 0) {
    return {};
  }
  return text_.line_text(line - 1);
}

auto CodeEditor::line_offset(std::size_t line) const -> std::size_t {
  if (line == 0) {
    return 0;
  }
  // `TextView` 内部维护行起点索引，直接查（不是逐行累加）
  return text_.line_begin(line - 1);
}

// ————————————————————————————— 视图状态 —————————————————————————————

auto CodeEditor::capture_view_state() const -> ViewState {
  ViewState state;
  state.cursor = carets_.primary().caret;
  state.anchor = carets_.primary().anchor;
  state.scroll_x = scroll_.x;
  state.scroll_y = scroll_.y;
  return state;
}

void CodeEditor::restore_view_state(ViewState state) {
  carets_.set_primary(CaretState{std::min(state.cursor, text_.size()),
                                 std::min(state.anchor, text_.size())});
  scroll_ = math::Point{state.scroll_x, state.scroll_y};
  geometry_dirty_ = true;
}

// ————————————————————————————— 语言与高亮 —————————————————————————————

void CodeEditor::set_language(std::string name) {
  language_ = std::move(name);
  spec_ = text::global_languages().find(language_);
  line_tokens_.clear();
  geometry_dirty_ = true;
}

auto CodeEditor::language() const -> const std::string& { return language_; }

auto CodeEditor::available_languages() -> std::vector<std::string> {
  return text::supported_languages();
}

void CodeEditor::set_external_highlight(std::vector<std::vector<text::Token>> tokens) {
  external_tokens_ = std::move(tokens);
  external_highlight_ = true;
  line_tokens_ = external_tokens_;
  geometry_dirty_ = true;
}

void CodeEditor::set_external_highlight(std::vector<text::Token> tokens) {
  // 扁平列表（绝对偏移）→ 按行分组（行内相对偏移）
  std::vector<std::vector<text::Token>> grouped(text_.line_count());
  for (const auto& token : tokens) {
    const std::size_t line = text_.line_of_offset(token.begin);
    if (line >= grouped.size()) {
      continue;
    }
    const std::size_t line_begin = text_.line_begin(line);
    grouped[line].push_back(text::Token{token.kind, token.begin - line_begin,
                                        token.end - line_begin, token.bracket_level});
  }
  set_external_highlight(std::move(grouped));
}

void CodeEditor::set_indent_guides(bool value) noexcept {
  if (indent_guides_ == value) {
    return;
  }
  indent_guides_ = value;
  mark_dirty();   // 纯装饰开关：不需要重建模型，只要重画
}

void CodeEditor::set_show_line_numbers(bool value) {
  if (show_line_numbers_ == value) {
    return;
  }
  show_line_numbers_ = value;
  // `show_if` 是构造时捕获的闭包，换状态后必须重装才会重新求值
  install_gutter_columns();
  // 行号列宽变 0 → 文本区边界移位 → 几何需重建
  mark_layout_dirty();
  // `apply_theme` 会读 `show_line_numbers_` 决定行号列要不要装。
  // 不声明主题输入的话，改这个 setter 会“设了参数、回读对、画面不变”
  //（框架有专门的校验器守这条：`theme_style_input_setters_declare_refresh`）。
  request_theme_refresh();
}

void CodeEditor::set_mirror_gutter(bool value) {
  if (mirror_gutter_ == value) {
    return;
  }
  mirror_gutter_ = value;

  // ## 行号列**只有一列**：要么在左，要么在右
  //
  // 这一条曾经做错：把 `mirror_gutter` 当成“右侧也显示行号”，
  // 结果两侧各画一列一样的行号（用户一看就指出“只该有一个槽”）。
  // 正确语义与 IDEA 的 `EditorSettings.isRightMarginShown` 同类：
  // **行号槽的位置**，不是“多开一个槽”。
  //
  // 实现上靠两个槽的 `show_if` 互斥（见 `install_line_numbers` 的调用），
  // 这里负责把它们**重新装一遍**——`show_if` 是构造时捕获的闭包，
  // 换状态后必须重装才会被重新求值。
  install_gutter_columns();
  // 行号槽位置变了 → 动作列跟着搬家（否则箭头与行号会分居两侧）。
  set_gutter_action(gutter_glyph_, gutter_activated_);

  mark_layout_dirty();
  request_theme_refresh();
}

void CodeEditor::install_gutter_columns() {
  // 左槽：显示行号 **且没镜像到右边**
  gutter_.install_line_numbers(&text_, &lines_, &layout_,
                               [this] { return show_line_numbers_ && !mirror_gutter_; });
  // 右槽：显示行号 **且镜像到右边**（互斥 ⇒ 永远只有一列行号）
  right_gutter_.install_line_numbers(&text_, &lines_, &layout_,
                                     [this] { return show_line_numbers_ && mirror_gutter_; });

  // ## 右槽**反向排布**（列从右往左）
  //
  // 行号槽放到右边是为了贴中缝（差异视图的左栏）。槽的内容必须紧贴**右缘**，
  // 否则行号会离中缝一整个动作列的宽（"箭头没和行号在一起"的另一面：
  // 行号被推离中缝）。反向排布让"列序第一个"落在最右边。
  right_gutter_.set_reverse(true);
  gutter_.set_reverse(false);

  // 动作列的占位（槽宽要把它算进去，否则按钮会盖住行号）。
  // 放在这里而不是只在 `set_gutter_action` 里：`install_gutter_columns` 是
  // 槽列的唯一重建入口（主题切换/显隐变化都会走它），占位列必须一起重建。
  (void)gutter_.remove("gutter_action");
  (void)right_gutter_.remove("gutter_action");
  if (gutter_glyph_) {
    Gutter& target = mirror_gutter_ ? right_gutter_ : gutter_;
    target.install_spacer("gutter_action", [this] { return gutter_action_width(); });
  }
}

void CodeEditor::set_line_number_converter(
    std::function<std::size_t(std::size_t)> converter) {
  line_number_converter_ = std::move(converter);
  refresh_line_numbers();
  // 行号宽度按最大显示号算 → 换转换器可能改变列宽 → 几何重建
  mark_layout_dirty();
  mark_dirty();
}

void CodeEditor::refresh_line_numbers() {
  // 把转换结果写进**左槽数据源**（`lines_`）与**右槽数据源**（`right_lines_`）。
  //
  // 为何两边都写同一套值：IDEA 的左右两侧各自显示**自己的**行号
  //（`DiffUtil.installLineConvertor` 对每一侧都装转换器），所以同一个转换器
  // 的结果就是两边该显示的东西——不存在“左侧显示 A、右侧显示 B”。
  // ⚠ `LineStore` 的行号是 **1 基**（`set()` 明确把 0 当“没有这一行”静默丢弃）。
  // 用 0 基会让整块行号错位一行，且第 1 行的写入被丢弃
  //（实测症状：只有首尾行显示行号，中间全空）。
  //
  // 无转换器时**什么都不写**：默认状态必须完全等价于“没有这个功能”
  //（实测踩过：无条件重写 `lines_` 会把左侧行号一起弄没）。
  if (!line_number_converter_) {
    return;
  }
  const std::size_t count = text_.line_count();
  for (std::size_t line = 1; line <= count; ++line) {
    const std::size_t shown = line_number_converter_(line);
    const std::size_t display = shown == 0 ? kNoLineNumber : shown;

    // 保留原有标记（改动条/诊断），只改 `display_number`
    LineMarkData data;
    if (const auto* existing = lines_.mark_at(line); existing != nullptr) {   // lint-allow: L12 自有 API
      data = *existing;
    }
    data.display_number = display;
    lines_.set(line, std::move(data));
  }
}

auto CodeEditor::line_height() const -> float {
  // 不必先重建几何：`LayoutEngine::line_height()` 是**字号派生量，不是排版结果**
  //（`set_font_size` 时就重算过了），所以这里可以直接读。
  return layout_.line_height();
}

auto CodeEditor::scroll_y() const -> float { return scroll_.y; }

auto CodeEditor::line_number_at_row(std::size_t row) const -> std::size_t {
  if (row >= layout_.visual_row_count()) {
    return 0;
  }
  return layout_.row(row).logical_line + 1;   // 对外是 1 起
}

void CodeEditor::set_font_scale(float scale) {
  // 夹取到可读区间（0 会让整屏文字消失；过大则一行放不下几个字）。
  font_scale_ = std::clamp(scale > 0.0F ? scale : 1.0F, 0.5F, 4.0F);
  // 与绝对字号**互斥**：设了缩放就不再按覆写值走（旧实现的同一语义）。
  font_size_override_ = 0.0F;
  geometry_dirty_ = true;
  // `apply_theme` 会读 `font_scale_` 推导最终字号 → 必须重跑它
  request_theme_refresh();
  mark_layout_dirty();   // 行高/列宽/滚动极限全部依赖字号
}

void CodeEditor::clear_external_highlight() {
  if (!external_highlight_) {
    return;
  }
  external_highlight_ = false;
  external_tokens_.clear();
  line_tokens_.clear();
  geometry_dirty_ = true;
}

void CodeEditor::set_language_spec(std::shared_ptr<const text::LanguageSpec> spec) {
  spec_ = std::move(spec);
  language_ = spec_ != nullptr ? spec_->name : std::string{};
  line_tokens_.clear();
  geometry_dirty_ = true;
}

auto CodeEditor::highlighted_line_count() const -> std::size_t {
  std::size_t count = 0;
  for (const auto& tokens : line_tokens_) {
    if (!tokens.empty()) {
      ++count;
    }
  }
  return count;
}

// ————————————————————————————— 软换行 —————————————————————————————

void CodeEditor::set_wrap_mode(WrapMode mode) {
  layout_.set_wrap_mode(mode);
  geometry_dirty_ = true;
}

auto CodeEditor::wrap_mode() const noexcept -> WrapMode { return layout_.wrap_mode(); }

void CodeEditor::set_font_size(float size) {
  font_size_override_ = size;
  geometry_dirty_ = true;
  // `apply_theme` 会读 `font_size_override_` 来推导最终字号 → 必须重跑它
  request_theme_refresh();
  mark_layout_dirty();
}

void CodeEditor::set_indent_unit(std::string unit) {
  if (!unit.empty()) {
    indent_unit_ = std::move(unit);
  }
}

void CodeEditor::set_line_spacing(float spacing) {
  line_spacing_ = spacing > 0.0F ? spacing : kDefaultLineSpacing;
  // 行距是排版度量的一部分 → 行高变了，几何需重建
  layout_.set_line_spacing(line_spacing_);
  geometry_dirty_ = true;
}

auto CodeEditor::font_size() const noexcept -> float {
  if (font_size_override_ > 0.0F) {
    return font_size_override_;
  }
  // `font_size` 是 `Element` 的布局属性名，`apply_layout_property` 会抢先
  // 把 `set font_size=20` 写进 `style_.font_size`（不经本类的 `set_property`），
  // 所以 `style_` 是那条路的唯一读取口。
  //
  // 区分“用户写的”与“`apply_theme` 同步的”：后者的值必须能随主题变化被覆盖。
  // 手段：`apply_theme` 自己记录它写了多少（`synced_style_font_`），
  // 两者不相等就说明中间被外部改过 = 用户意图。
  if (style_.font_size > 0.0F && std::abs(style_.font_size - synced_style_font_) > 0.001F) {
    return style_.font_size;
  }
  const float base = theme_snapshot_.font_base > 0.0F ? theme_snapshot_.font_base : 14.0F;
  return base * font_scale_;
}

// ————————————————————————————— 光标与选择 —————————————————————————————

auto CodeEditor::cursor_index() const noexcept -> std::size_t { return carets_.primary().caret; }

void CodeEditor::set_cursor_index(std::size_t index) {
  carets_.set_primary_bare(std::min(index, text_.size()));
  geometry_dirty_ = true;
}

auto CodeEditor::selection() const -> std::pair<std::size_t, std::size_t> {
  return {std::min(carets_.primary().caret, carets_.primary().anchor), std::max(carets_.primary().caret, carets_.primary().anchor)};
}

auto CodeEditor::has_selection() const noexcept -> bool { return carets_.primary().caret != carets_.primary().anchor; }

auto CodeEditor::selected_text() const -> std::string {
  const auto [begin, end] = selection();
  if (begin == end) {
    return {};
  }
  return text_.text().substr(begin, end - begin);
}

void CodeEditor::select_all() {
  carets_.reset(CaretState{text_.size(), 0});
  geometry_dirty_ = true;
}

void CodeEditor::clear_selection() { carets_.set_primary_bare(carets_.primary().caret); }

void CodeEditor::set_selection(std::size_t begin, std::size_t end) {
  carets_.set_primary(CaretState{std::min(end, text_.size()), std::min(begin, text_.size())});
  geometry_dirty_ = true;
}

auto CodeEditor::cursor_line() const -> std::size_t {
  const auto mapper = make_mapper();
  return mapper.offset_to_logical(carets_.primary().caret).line + 1;
}

auto CodeEditor::cursor_column() const -> std::size_t {
  const auto mapper = make_mapper();
  return mapper.offset_to_logical(carets_.primary().caret).column + 1;
}

void CodeEditor::goto_line(std::size_t line) {
  if (line == 0) {
    return;
  }
  const std::size_t target = std::min(line - 1, text_.line_count() - 1);
  carets_.set_primary_bare(text_.line_begin(target));
  scroll_to_line(line);
}

auto CodeEditor::visible_line_range_now() const -> std::pair<std::size_t, std::size_t> {
  if (bounds_.height <= 0.0F) {
    return {1, 1};
  }
  ensure_geometry_for_layout();
  const float viewport_h = bounds_.height - kEditorInsetY * 2.0F;
  const std::size_t first_row = layout_.row_at_y(scroll_.y);
  const std::size_t last_row = std::min(layout_.row_at_y(scroll_.y + viewport_h),
                                        layout_.visual_row_count() - 1);
  // 转成**逻辑行**（1 起）：软换行下一屏可能只覆盖几个逻辑行
  const std::size_t first_line = layout_.row(first_row).logical_line + 1;
  const std::size_t last_line = layout_.row(last_row).logical_line + 1;
  return {first_line, last_line};
}

auto CodeEditor::caret_screen_rect() const -> math::Rect {
  if (bounds_.width <= 0.0F || bounds_.height <= 0.0F) {
    return {};   // 尚未布局
  }
  ensure_geometry_for_layout();
  const auto mapper = make_mapper();
  const auto point = mapper.offset_to_point(carets_.primary().caret);
  return math::Rect{content_left() + point.x - scroll_.x,
                    bounds_.y + kEditorInsetY + point.y - scroll_.y,
                    kCaretWidth, layout_.line_height()};
}

void CodeEditor::scroll_to_line(std::size_t line) {
  // **最小滚动**：只在目标行不可见时才动，且恰好贴到视口边。
  //
  // 这是"跟随光标"该有的行为（打字时光标在视口内就不该乱滚），
  // 但**不适合"跳转到某处"**——跳过去的行会贴在最底/最顶，读起来很难受。
  // 跳转请用 `scroll_to_line_centered`。
  if (line == 0) {
    return;
  }
  ensure_geometry_for_layout();
  const auto mapper = make_mapper();
  const float y = mapper.logical_line_y(std::min(line - 1, text_.line_count() - 1));
  const float viewport = bounds_.height - kEditorInsetY * 2.0F;
  // ⚠ 必须走 `set_scroll_offset` 而不是直接改 `scroll_.y`：后者只动数据，
  // 不重绘、不重摆 gutter 按钮（实测：`scroll_y` 回读已变，截图一帧没动）。
  // 门面里做了 `mark_dirty` + `record_damage_rect` + `reposition_gutter_buttons`。
  math::Point next = scroll_;
  if (y < scroll_.y) {
    next.y = y;
  } else if (y + layout_.line_height() > scroll_.y + viewport) {
    next.y = y + layout_.line_height() - viewport;
  }
  set_scroll_offset(next);
}

void CodeEditor::scroll_to_line_centered(std::size_t line) {
  // **居中滚动**：把目标行放到视口垂直中线（对齐 IDEA 的 `ScrollPosition.centerLine`）。
  //
  // 为何跳转要用它：`scroll_to_line` 的最小滚动会把目标压在视口底边——
  // 用户看到的是"差异首行在最下面一行"，上下文的另一半（后面的内容）全看不见。
  // 居中则上下各留一半上下文，是"跳到某处"最自然的读法。
  //
  // 边界由 `clamp_scroll` 兜住：靠近文件头/尾时无法真居中，会自然夹到 0 / max。
  if (line == 0) {
    return;
  }
  ensure_geometry_for_layout();
  const auto mapper = make_mapper();
  const float y = mapper.logical_line_y(std::min(line - 1, text_.line_count() - 1));
  const float viewport = bounds_.height - kEditorInsetY * 2.0F;
  // 同 `scroll_to_line`：必须走门面，否则画面不更新（见那里的注释）。
  math::Point next = scroll_;
  next.y = y - (viewport - layout_.line_height()) * 0.5F;
  set_scroll_offset(next);
}

// ————————————————————————————— 编辑 —————————————————————————————

void CodeEditor::insert_text(std::string_view inserted) {
  if (read_only_ || inserted.empty()) {
    return;
  }
  const auto [begin, end] = selection();
  if (begin != end) {
    text_.erase(begin, end - begin);
  }
  text_.insert(begin, inserted);
  carets_.set_primary_bare(begin + inserted.size());
  geometry_dirty_ = true;
  notify_change();
}

auto CodeEditor::insert_with_pairs(std::string_view inserted) -> bool {
  if (inserted.empty() || read_only_) {
    return false;
  }
  const char typed = inserted[0];

  // 配对表：这里只处理括号与引号（其他字符照原样插入）。
  const auto mate_of = [](char ch) -> char {
    switch (ch) {
      case '(': return ')';
      case '[': return ']';
      case '{': return '}';
      case '"': return '"';
      case '\'': return '\'';
      case '`': return '`';
      default: return '\0';
    }
  };
  const auto is_close = [](char ch) -> bool {
    return ch == ')' || ch == ']' || ch == '}';
  };
  const auto is_word = [](char ch) -> bool {
    return ch == '_' || (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') ||
           (ch >= 'A' && ch <= 'Z');
  };

  const auto [sel_begin, sel_end] = selection();
  const bool has_sel = sel_begin != sel_end;
  const std::size_t caret = carets_.primary().caret;
  const auto& source = text_.text();

  // ① **先判跳过闭符**（必须在前：闭符不在 `mate_of` 表里，放后面会被当成“不参与配对”）。
  //
  // 这是“敲 `(` 自动补了 `)` 后，再敲 `)` 不会变成 `())`”的关键一步。
  if (is_close(typed) && !has_sel && caret < source.size() && source[caret] == typed) {
    carets_.set_primary_bare(caret + 1);
    if (on_cursor_change) {
      on_cursor_change();
    }
    return true;
  }

  const char mate = mate_of(typed);
  if (mate == '\0') {
    return false;
  }

  // ② 包裹选区：`(` / `[` / `{` / 引号均适用（引号包裹是选词加引号的高频动作）
  if (has_sel) {
    std::string wrapped;
    wrapped.reserve(sel_end - sel_begin + 2);
    wrapped.push_back(typed);
    wrapped.append(source.substr(sel_begin, sel_end - sel_begin));
    wrapped.push_back(mate);
    text_.replace(sel_begin, sel_end - sel_begin, wrapped);
    carets_.set_primary_bare(sel_begin + 1 + (sel_end - sel_begin));
    geometry_dirty_ = true;
    notify_change();
    return true;
  }

  // ③ 引号：只在**不在词中**时配对（`it's` / `a"b` 这类文本不被破坏）
  if (typed == '"' || typed == '\'' || typed == '`') {
    const bool after_word = caret > 0 && is_word(source[caret - 1]);
    if (after_word) {
      return false;
    }
  }

  // ④ 括号：只在行尾 / 空白 / 闭符前补右半（`f(x)` 里手动敲 `)` 不该被改成 `f(x))`）
  //
  // ⚠ 行尾集合必须含 `\r`：Windows 上多数文件是 CRLF，一行真正结尾的下一个字符
  // 是 `\r`（不是 `\n`）——少了它，CRLF 文件里在行尾敲 `(` 不会配对，
  // 同一个文件改成 LF 就正常。这类“只在另一种行尾下才坏”的缺陷最难靠直觉发现。
  if (typed == '(' || typed == '[' || typed == '{') {
    const char next = caret < source.size() ? source[caret] : '\0';
    const bool tail_ok = next == '\0' || next == ' ' || next == '\t' || next == '\n' ||
                         next == '\r' || is_close(next);
    if (!tail_ok) {
      return false;
    }
  }

  // ⑤ 配对插入：左右两半都写进去，光标停在中间
  std::string pair;
  pair.push_back(typed);
  pair.push_back(mate);
  text_.insert(caret, pair);
  carets_.set_primary_bare(caret + 1);
  geometry_dirty_ = true;
  notify_change();
  return true;
}

void CodeEditor::replace_selection(std::string_view replacement) {
  if (read_only_) {
    return;
  }
  const auto [begin, end] = selection();
  if (begin == end) {
    insert_text(replacement);
    return;
  }
  text_.replace(begin, end - begin, replacement);
  carets_.set_primary_bare(begin + replacement.size());
  geometry_dirty_ = true;
  notify_change();
}

auto CodeEditor::undo() -> bool {
  if (read_only_ || !text_.undo()) {
    return false;
  }
  geometry_dirty_ = true;
  notify_change();
  return true;
}

auto CodeEditor::redo() -> bool {
  if (read_only_ || !text_.redo()) {
    return false;
  }
  geometry_dirty_ = true;
  notify_change();
  return true;
}

auto CodeEditor::can_undo() const noexcept -> bool { return text_.undo_depth() > 0; }
auto CodeEditor::can_redo() const noexcept -> bool { return text_.redo_depth() > 0; }

void CodeEditor::indent_selection(bool reverse) {
  if (read_only_) {
    return;
  }
  // 对选中的每一行加/减两个空格
  const auto mapper = make_mapper();
  const auto [begin, end] = selection();
  const std::size_t first_line = mapper.offset_to_logical(begin).line;
  const std::size_t last_line = mapper.offset_to_logical(end).line;

  if (!reverse) {
    // 从后往前插，避免前面的插入影响后面的偏移
    for (std::size_t line = last_line + 1; line > first_line; --line) {
      text_.insert(text_.line_begin(line - 1), "  ");
    }
  } else {
    for (std::size_t line = first_line + 1; line <= last_line + 1; ++line) {
      const auto content = text_.line_text(line - 1);
      std::size_t remove = 0;
      while (remove < content.size() && remove < 2 && content[remove] == ' ') {
        ++remove;
      }
      if (remove > 0) {
        text_.erase(text_.line_begin(line - 1), remove);
      }
    }
  }
  geometry_dirty_ = true;
  notify_change();
}

auto CodeEditor::toggle_comment() -> bool {
  if (read_only_ || spec_ == nullptr || spec_->line_comment.empty()) {
    return false;
  }
  const auto mapper = make_mapper();
  const auto [begin, end] = selection();
  const std::size_t first_line = mapper.offset_to_logical(begin).line;
  const std::size_t last_line = mapper.offset_to_logical(end).line;

  // 判断是否全部已注释
  bool all_commented = true;
  for (std::size_t line = first_line; line <= last_line; ++line) {
    const auto content = text_.line_text(line);
    const auto trimmed_begin = content.find_first_not_of(" \t");
    if (trimmed_begin == std::string_view::npos ||
        content.substr(trimmed_begin, spec_->line_comment.size()) != spec_->line_comment) {
      all_commented = false;
      break;
    }
  }

  const std::string marker = spec_->line_comment + " ";
  for (std::size_t line = last_line + 1; line > first_line; --line) {
    const auto index = line - 1;
    const auto content = text_.line_text(index);
    if (all_commented) {
      const auto pos = content.find(spec_->line_comment);
      if (pos != std::string_view::npos) {
        std::size_t length = spec_->line_comment.size();
        // 顺带吃掉标记后的一个空格
        if (pos + length < content.size() && content[pos + length] == ' ') {
          ++length;
        }
        text_.erase(text_.line_begin(index) + pos, length);
      }
    } else {
      const auto first_non_space = content.find_first_not_of(" \t");
      text_.insert(text_.line_begin(index) + (first_non_space == std::string_view::npos
                                                  ? 0
                                                  : first_non_space),
                   marker);
    }
  }
  geometry_dirty_ = true;
  notify_change();
  return true;
}

auto CodeEditor::select_next_occurrence() -> bool {
  // 单光标模型：选中的是**最后一处**；再次调用找下一处
  const auto needle = selected_text();
  if (needle.empty()) {
    return false;
  }
  const auto [begin, end] = selection();
  const auto& haystack = text_.text();
  const auto found = haystack.find(needle, end);
  if (found == std::string::npos) {
    return false;
  }
  carets_.set_primary(CaretState{found + needle.size(), found});
  geometry_dirty_ = true;
  return true;
}

auto CodeEditor::move_lines(int delta) -> bool {
  if (read_only_ || delta == 0 || text_.line_count() < 2) {
    return false;
  }
  const auto mapper = make_mapper();
  const auto [begin, end] = selection();
  const std::size_t first = mapper.offset_to_logical(begin).line;
  const std::size_t last = mapper.offset_to_logical(end).line;

  if (delta < 0 && first == 0) {
    return false;
  }
  if (delta > 0 && last + 1 >= text_.line_count()) {
    return false;
  }

  // **按行切片、旋转、再拼回去**（不再直接撑字节区间）。
  //
  // 为何不继续在字节区间上做（实测代价，2026-12-21）：旧实现在“多行块 + 块尾即文末”
  // 时会把多出来的换行留在文本末尾（`aaa\nbbb\nccc` 上移两行块 → `ccc\naaa\nbbb\n`），
  // 而屏幕上看不出来（多一行空行），下一次移行就基于错误的行结构继续推。
  // `line_text(i)` 对末尾空行返回空串，于是 `join(lines, "\n")` **与原文逐字节等价**
  //（含“末尾有无换行”这个区别），不需要另外记扇。
  std::vector<std::string> lines;
  lines.reserve(text_.line_count());
  for (std::size_t i = 0; i < text_.line_count(); ++i) {
    lines.emplace_back(text_.line_text(i));
  }
  // 光标/锚点要**跟着块一起走**（否则移一次就再也移不回去）：
  // 旧实现只重排文本不迁光标，“首行 Alt+↓”后光标仍停在偏移 0（新行的首列），
  // 于是 Alt+↑ 看到 “光标在首行”直接返回 false——两条互逆的键变成单向的。
  const std::size_t block_begin = text_.line_begin(first);
  const std::size_t caret_before = carets_.primary().caret;
  const std::size_t anchor_before = carets_.primary().anchor;
  // 块内位移（光标落在块首之前时为 0——例如光标在选区尾后的情况）。
  const std::size_t caret_in_block = caret_before >= block_begin ? caret_before - block_begin : 0;
  const std::size_t anchor_in_block = anchor_before >= block_begin ? anchor_before - block_begin : 0;

  std::size_t block_line_after = first;
  if (delta < 0) {
    // [first-1, last] → [first..last, first-1]
    std::rotate(lines.begin() + static_cast<std::ptrdiff_t>(first - 1),
                lines.begin() + static_cast<std::ptrdiff_t>(first),
                lines.begin() + static_cast<std::ptrdiff_t>(last + 1));
    block_line_after = first - 1;
  } else {
    // [first, last+1] → [last+1, first..last]
    std::rotate(lines.begin() + static_cast<std::ptrdiff_t>(first),
                lines.begin() + static_cast<std::ptrdiff_t>(last + 1),
                lines.begin() + static_cast<std::ptrdiff_t>(last + 2));
    block_line_after = first + 1;
  }

  std::string rebuilt;
  std::size_t line_start = 0;          // 块新首行在 rebuilt 里的起始偏移
  std::size_t block_start_after = 0;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (i > 0) {
      rebuilt.push_back('\n');
      ++line_start;
    }
    // ⚠ 必须在**换行之后**才取样：行首偏移包含它前面那个 `'\n'`，
    // 先取会少 1——实测症状是“移行后选区少一个字符”（`aaa\nbb` 而非 `aaa\nbbb`）。
    if (i == block_line_after) block_start_after = line_start;
    line_start += lines[i].size();
    rebuilt += lines[i];
  }
  if (block_line_after >= lines.size()) block_start_after = rebuilt.size();

  // 用 `replace` 而不是 `set_text`：后者会**清撤销栈**（那是“换了一份文档”的语义），
  // 而移行是一次普通编辑，`Ctrl+Z` 必须能回去。
  (void)text_.replace(0, text_.size(), rebuilt);
  const auto relocate = [&](std::size_t in_block) {
    return std::min(block_start_after + in_block, text_.size());
  };
  carets_.set_primary(CaretState{relocate(caret_in_block), relocate(anchor_in_block)});
  geometry_dirty_ = true;
  notify_change();
  return true;
}

// ————————————————————————————— 剪贴板 —————————————————————————————

void CodeEditor::copy_selection_to_clipboard() {
  const auto selected = selected_text();
  if (selected.empty()) {
    return;
  }
  // 双轨：先写进程内（无宿主时唯一可用），再写平台（失败静默降级）。
  editor_clipboard() = selected;
  if (host() != nullptr) {
    (void)host()->host_set_clipboard_text(selected);
  }
}

auto CodeEditor::paste_text_from_clipboard() const -> std::string {
  // 优先平台剪贴板（外部复制的内容应当能粘进来），空时回退进程内那轨。
  if (host() != nullptr) {
    const auto from_platform = host()->host_clipboard_text();
    if (!from_platform.empty()) {
      return from_platform;
    }
  }
  return editor_clipboard();
}

// ————————————————————————————— 只读 —————————————————————————————

void CodeEditor::set_read_only(bool value) { read_only_ = value; }
auto CodeEditor::read_only() const noexcept -> bool { return read_only_; }

// ————————————————————————————— 查找 —————————————————————————————
// 实现见 `code_editor_find.cpp`（一个类，多个翻译单元）。

// ————————————————————————————— 行标记 —————————————————————————————

void CodeEditor::set_line_mark(std::size_t line, LineMarkData mark) {
  lines_.set(line, std::move(mark));
  geometry_dirty_ = true;
}

void CodeEditor::clear_line_mark(std::size_t line) {
  lines_.clear(line);
  geometry_dirty_ = true;
}

void CodeEditor::clear_line_marks() {
  lines_.clear_all();
  geometry_dirty_ = true;
}

void CodeEditor::set_line_decorations(std::vector<LineDecoration> decorations) {
  // 旧语义：这批就是"全部标记" → 先清后设（否则上一轮的残留会逐轮累积）
  lines_.clear_all();
  for (const auto& decoration : decorations) {
    LineMarkData data;
    data.kind = decoration.mark;
    data.display_number = decoration.number == 0 ? kUseRealLineNumber : decoration.number;
    data.end_text = decoration.end_text;
    if (decoration.gutter_bar) {
      // 槽内竖条：颜色按 kind 推（与旧实现一致）
      data.gutter_bar_color =
          decoration.mark == LineMarkKind::Added     ? 0xFF4CAF50U
          : decoration.mark == LineMarkKind::Removed ? 0xFFF44336U
          : decoration.mark == LineMarkKind::Modified ? 0xFFFF9800U
                                                      : 0U;
    }
    lines_.set(decoration.line, std::move(data));
  }
  geometry_dirty_ = true;
}

void CodeEditor::set_line_separators(std::vector<LineSeparator> separators) {
  if (line_separators_ == separators) {
    return;
  }
  line_separators_ = std::move(separators);
  mark_dirty();
  record_damage_rect(bounds_);
}

void CodeEditor::set_line_marks(std::vector<std::pair<std::size_t, LineMarkData>> marks) {
  lines_.clear_all();
  for (auto& [line, mark] : marks) {
    lines_.set(line, std::move(mark));
  }
  geometry_dirty_ = true;
}

auto CodeEditor::cursor_at(math::Point point) const noexcept -> MouseCursor {
  // 照搬旧实现（`_legacy/code_editor.cpp.legacy:2184`）的分区口径：
  //
  //   ① **滚动条优先**——它的语义是"拖着看另一个地方"，与正文的"定位字符"
  //      是两件事。在滚动条上显示 I-beam 会让用户以为能在那里点出插入点。
  //      形态用 `Scroll`（不是 `Arrow`）：它是可拖的滚动区专用光标。
  //   ② 行号槽 → `Arrow`（点它选整行，不是落光标）。
  //   ③ 正文 → `Text`（I 型）。
  //
  // 几何来自**上一帧缓存**（`last_v_bar_rect_`/`last_h_bar_rect_`，绘制时写入）：
  // `cursor_at` 拿不到 `RenderContext`、量不了文本宽，而鼠标事件一定发生在某帧
  // 之后，一帧的滞后在这里不可感知。这也是旧实现的做法，不是权宜。
  if (!last_v_bar_rect_.is_empty() && last_v_bar_rect_.contains(point)) {
    return MouseCursor::Scroll;
  }
  if (!last_h_bar_rect_.is_empty() && last_h_bar_rect_.contains(point)) {
    return MouseCursor::Scroll;
  }
  // ③ 槽区一律 `Arrow`。
  //
  // 槽内可点的动作**不是自绘图形**，而是真实 `Button` 子元素（见
  // `sync_gutter_buttons`）——指针（`Hand`）、命中、悬浮态都由 Button 自己负责。
  // 所以这里不该再按列猜"哪一段可点"：那是第二套命中逻辑，
  // 迟早与按钮的实际区域错开（症状：箭头看得见、指针不变，或指针变了、点不动）。
  const float left_w = left_gutter_width();
  if (left_w > 0.0F && point.x < bounds_.x + left_w) {
    return MouseCursor::Arrow;
  }
  const float right_w = right_gutter_width();
  if (mirror_gutter_ && right_w > 0.0F && point.x >= bounds_.x + bounds_.width - right_w) {
    return MouseCursor::Arrow;
  }
  return MouseCursor::Text;
}


void CodeEditor::set_diagnostics(std::vector<EditorDiagnostic> diagnostics) {
  diagnostics_data_ = diagnostics;   // 查询面用（`lines_` 里的是绘制用）
  // 只替换诊断部分：保留行标记（kind / display_number / bar）
  const auto marked = lines_.lines();
  for (const auto line : marked) {
    // `LineStore::at` 只给 const 视图（它面向绘制）；这里要清诊断，
    // 加一个非 const 访问面只为一处调用不划算。
    if (auto* mutable_mark = const_cast<LineMarkData*>(lines_.mark_at(line));   // lint-allow: L12 LineStore::at 是自有 API（返指针不抛）
        mutable_mark != nullptr) {
      mutable_mark->diagnostics.clear();
    }
  }
  for (const auto& diagnostic : diagnostics) {
    LineMarkData mark;
    // lint-allow: L12 LineStore::at 是自有 API（返指针不抛）
    if (const auto* existing = lines_.mark_at(diagnostic.line); existing != nullptr) {   // lint-allow: L12 同上
      mark = *existing;
    }
    Diagnostic entry;
    entry.begin = diagnostic.begin;
    entry.end = diagnostic.end;
    entry.severity = diagnostic.severity;
    entry.message = diagnostic.message;
    mark.diagnostics.push_back(std::move(entry));
    lines_.set(diagnostic.line, std::move(mark));
  }
  geometry_dirty_ = true;
}

// ————————————————————————————— 诊断查询 —————————————————————————————

auto CodeEditor::severity_on_line(std::size_t line) const -> std::uint8_t {
  std::uint8_t worst = 0;   // 0 = 无；数值越小越严重
  bool found = false;
  for (const auto& diagnostic : diagnostics_data_) {
    if (diagnostic.line != line) {
      continue;
    }
    if (!found || diagnostic.severity < worst) {
      worst = diagnostic.severity;
      found = true;
    }
  }
  return found ? worst : 0;
}

auto CodeEditor::diagnostic_count_on_line(std::size_t line) const -> std::size_t {
  std::size_t count = 0;
  for (const auto& diagnostic : diagnostics_data_) {
    if (diagnostic.line == line) {
      ++count;
    }
  }
  return count;
}

auto CodeEditor::diagnostic_at(std::size_t offset) const -> const EditorDiagnostic* {
  if (diagnostics_data_.empty()) {
    return nullptr;
  }
  // 偏移 → （行, 列）；诊断的 begin/end 是**行内列**
  const std::size_t safe = std::min(offset, text_.size());
  const auto pos = text_.line_column(safe);
  const std::size_t line = pos.first + 1;   // 对外 1 起
  const std::size_t column = pos.second;

  const EditorDiagnostic* best = nullptr;
  for (const auto& diagnostic : diagnostics_data_) {
    if (diagnostic.line != line) {
      continue;
    }
    // `end == begin` 视为整行（无具体范围时的惯例）
    const bool whole_line = diagnostic.end <= diagnostic.begin;
    if (!whole_line && (column < diagnostic.begin || column >= diagnostic.end)) {
      continue;
    }
    if (best == nullptr || diagnostic.severity < best->severity) {
      best = &diagnostic;
    }
  }
  return best;
}

auto CodeEditor::diagnostic_at_point(math::Point point) const -> const EditorDiagnostic* {
  // 屏幕坐标 → 偏移（`index_at_point` 已扣除滚动与行号槽）
  return diagnostic_at(index_at_point(point));
}

auto CodeEditor::gutter_action_width() const -> float {
  // 动作列的宽度（按钮占的那一格）。
  //
  // 它现在是**编辑器自己的几何**，不再来自 `Gutter` 的列：动作已改成真实
  // `Button` 子元素，槽里没有 "line_action" 自绘列了。宽度取一个能容纳
  // 单字符图标且不挤压行号的值（与 `Gutter::kActionColumnWidth` 同量级）。
  static constexpr float kActionSlotWidth = 20.0F;
  return gutter_glyph_ ? kActionSlotWidth : 0.0F;
}

void CodeEditor::reposition_gutter_buttons() {
  // ## 滚动后让按钮**跟着下一帧的布局**重摆
  //
  // 为什么不在这里直接摆：`place_absolute` 内部要 `child.arrange(context, ...)`，
  // 而滚动路径**没有** `RenderContext`（滚轮事件里有，但 `set_scroll_offset`
  // 这类程序化滚动没有）。只写 `style().top` 也不够——元素树的矩形要经过
  // `arrange` 才会更新，滚动不会触发它（实测：按钮停在滚动前的 y，与差异块分离）。
  //
  // 所以这里做两件事：
  //   ① 重建按钮集合（新滚入视口的改动行必须**有**按钮——曾经只挪旧按钮，
  //      于是第 27 行的改动滚进来后没有箭头，用户看到"箭头与差异分离"）；
  //   ② **标脏布局**，让下一帧 `arrange` → `sync_gutter_buttons(&context)`
  //      用真实 context 把位置算准。
  //
  // 代价：滚动时多一次 `arrange`。实测可接受（按钮复用池不重建元素，
  // 只是重算矩形）。
  sync_gutter_buttons(nullptr);
  mark_layout_dirty();
}

void CodeEditor::sync_gutter_buttons(const RenderContext* context) {
  // ## 槽内动作 = **真实 `Button` 子元素**（不是自绘图形）
  //
  // 自绘的话"可点区域"与"鼠标指针"是两套各自维护的东西——指针要另写一份
  // 命中判定，两边一旦错开就是"箭头看得见、指针不变"或"指针变了、点不动"。
  // 换成真按钮后命中、指针（`Hand`）、悬浮/按下态全归 `Button` 自己负责。
  //
  // 复用交给框架的 `ChildPool`（按行号 key 取用，滚出视口的留给新行用）——
  // 不每帧重建：重建会丢焦点/悬浮/按下态，也会让元素 id 随位置漂移。
  if (!gutter_glyph_ || bounds_.width <= 0.0F) {
    return;
  }
  const float line_h = layout_.line_height();
  const float slot_w = gutter_action_width();
  if (line_h <= 0.0F || slot_w <= 0.0F) {
    gutter_buttons_.finish();
    return;
  }

  const float text_top = bounds_.y + kEditorInsetY;
  // ## 动作列的 x 由**槽自己**给出（`Gutter::area_x`）
  //
  // 不能按"槽的起点"猜：槽内各列的位置由列序决定，而列序在两侧不同
  //（右槽反向排布、左槽正向），行号列宽又随行数变化。
  // 按起点猜的后果（实测）：左栏 `→` 停在离中缝 29px 处（中间隔着一整个行号列）、
  // 右栏 `←` 却紧贴左缘，两侧箭头视觉上不齐。
  //
  // `area_x` 与绘制/命中同一口径，直接给出"动作列在本槽内的左边界"。
  const Gutter& action_slot = mirror_gutter_ ? right_gutter_ : gutter_;
  const float slot_origin = mirror_gutter_ ? (bounds_.x + bounds_.width - right_gutter_width())
                                           : bounds_.x;
  const float slot_x = slot_origin + action_slot.area_x("gutter_action");

  const std::size_t first_row = layout_.row_at_y(scroll_.y);
  const std::size_t visible = std::max<std::size_t>(1, visible_row_count()) + 1;
  const std::size_t last_row = std::min(first_row + visible, layout_.visual_row_count() - 1);

  gutter_buttons_.begin();
  for (std::size_t row = first_row; row <= last_row && row < layout_.visual_row_count(); ++row) {
    const auto visual = layout_.row(row);
    if (visual.wrap_index != 0) {
      continue;
    }
    const std::size_t line_1based = visual.logical_line + 1;
    const std::string symbol = gutter_glyph_(line_1based);
    if (symbol.empty()) {
      continue;
    }
    const float row_y = text_top + visual.y - scroll_.y;
    if (row_y + line_h < bounds_.y || row_y > bounds_.bottom()) {
      continue;
    }

    // key 用**行号**：同一行滚进滚出会复用同一个按钮（id 稳定）
    auto* button = gutter_buttons_.acquire(std::format("gutter-action-{}", line_1based), [&] {
      auto created = std::make_unique<Button>(symbol);
      created->set_variant(Button::Variant::Ghost);
      created->set_size(Button::Size::Small);
      created->set_id(std::format("gutter-action-{}", line_1based));
      return created;
    });
    if (button == nullptr) {
      continue;
    }
    // `acquire` 的返回类型是基类（池子不认识具体控件）；这里知道建的是 Button。
    auto* as_button = static_cast<Button*>(button);
    as_button->set_label(symbol);
    // 回调每轮重挂：按钮可能被复用给另一行，旧的行号捕获必须换掉
    as_button->on_click = [this, line = line_1based] {
      if (gutter_activated_) {
        (void)gutter_activated_(line);
      }
    };
    // ## 位置必须用**样式**表达（absolute + left/top/width/height）
    //
    // 手动 `arrange` 不够：`Element::arrange` 里会 `layout_children`，
    // 绝对定位子元素的位置由 `place_absolute` 按 **style** 算，
    // 手摆的矩形会被随后的布局覆盖（实测：按钮变成 `569.5x0.0`，
    // 宽=整个编辑器、高=0 ⇒ 看得见标签、点不中）。
    //
    // 基准是父元素的 **content box**（`bounds_` 扣掉 padding），而 CodeEditor
    // 有 `padding.top`（工具栏留白）——直接用 `row_y - bounds_.y` 会整体偏移
    // 一个 padding 的高度。所以用 content box 的原点换算。
    const auto box = content_box();
    button->style().absolute = true;
    button->style().left = slot_x - box.x;
    button->style().top = row_y - box.y;
    button->style().width = slot_w;
    button->style().height = line_h;
    // 新建的按钮还没经过 `layout_children`（它在本轮 arrange 之后才 add_child），
    // 所以**当场按样式摆一次**——否则它这一帧的 bounds 是 0，画不出来也点不中。
    if (context != nullptr) {
      place_absolute(*context, *button, box);
    }
    // 无 context（滚动路径）时只写 `style()`：`layout_children` 下一帧会按
    // 绝对定位消费它。**不要**在这里手算 bounds——那需要 `RenderContext`，
    // 而没有它就只能靠 `arrange` 之外的方式写，反而与布局打架。
  }
  gutter_buttons_.finish();
}

void CodeEditor::set_gutter_action(std::function<std::string(std::size_t)> glyph,
                                   std::function<bool(std::size_t)> activated) {
  gutter_glyph_ = std::move(glyph);
  gutter_activated_ = std::move(activated);

  // ## 动作是真实 `Button` 子元素，**不装自绘列**
  //
  // 前一版走 `Gutter::install_line_action`（自绘 + 自行判命中），于是"可点区域"
  // 与"鼠标指针"是两套各自维护的东西：指针得在 `cursor_at` 里另写一份命中判定，
  // 两边一旦错开就是"箭头看得见、指针不变"或"指针变了、点不动"。
  //
  // 换成真实按钮后命中、指针（`Hand`）、悬浮/按下态全归 `Button`。
  // 槽里不再需要 "line_action" 自绘列——它只会与按钮画重（两套图形叠在一起）。
  //
  // 槽几何要为按钮**留出位置**（装"只占宽、不画"的列）。
  // 走 `install_gutter_columns` 这个唯一入口，避免与它各装一份。
  install_gutter_columns();
  mark_layout_dirty();   // 槽宽变了 → 正文左边界/可宽都要重算

  // theme-input: none 行号槽动作只改回调与列宽，不参与 `apply_theme` 取色
  request_theme_refresh();
  mark_dirty();
}

// ————————————————————————————— 滚动 —————————————————————————————

auto CodeEditor::scroll_offset() const -> math::Point { return scroll_; }

void CodeEditor::set_scroll_offset(math::Point offset) {
  const float before_x = scroll_.x;
  const float before_y = scroll_.y;
  scroll_ = offset;
  clamp_scroll();
  if (scroll_.x != before_x || scroll_.y != before_y) {
    mark_dirty();
    record_damage_rect(bounds_);
    // 箭头是**子元素**，位置写在 style 上——不重排就不会跟着滚（实测："滚动时
    // 接受箭头按钮没有动"）。这里只改 top，代价可忽略。
    reposition_gutter_buttons();
  }
}

void CodeEditor::clamp_scroll() {
  ensure_geometry_for_layout();
  const float viewport_w = content_width();
  const float viewport_h = bounds_.height - kEditorInsetY * 2.0F;
  const float max_x = std::max(0.0F, layout_.content_width() - viewport_w);
  const float max_y = std::max(0.0F, layout_.content_height() - viewport_h);
  scroll_.x = std::clamp(scroll_.x, 0.0F, max_x);
  scroll_.y = std::clamp(scroll_.y, 0.0F, max_y);
}

// ————————————————————————————— Element —————————————————————————————

void CodeEditor::measure(const RenderContext& context, const Constraints& constraints) {
  (void)context;
  (void)constraints;
  // 编辑器按父给的尺寸填满（不主动撑大）
  measured_ = math::Size{constraints.max_width, constraints.max_height};
}

void CodeEditor::arrange(const RenderContext& context, math::Rect rect) {
  const math::Rect previous = bounds_;
  Element::arrange(context, rect);

  // 槽内动作按钮：**必须在 `Element::arrange` 之后**建。
  //
  // 两个原因，都是实测踩出来的：
  //   ① 按钮位置依赖 `bounds_`（新的矩形要等基类安排完才有）；
  //   ② `Element::arrange` 内部会 `layout_children`，绝对定位子元素按**样式**
  //      重新摆位——在那之前建好的按钮会被这一步按旧几何冲掉
  //      （症状：按钮 `569.5x0.0`，或干脆查不到）。
  sync_gutter_buttons(&context);

  // **只在真正变化时置脏**。
  //
  // 为何（实测：拖滚动条很卡）：`arrange` 在事件处理/重排里会被反复调到，
  // 而每次置 `geometry_dirty_` 就会触发一次 `layout_.rebuild` + 全文本扫描
  // （算内容宽度）。拖动滚动条时鼠标每移 1px 就付一次全文代价，必然发粘。
  if (previous.width != bounds_.width || previous.height != bounds_.height ||
      previous.x != bounds_.x || previous.y != bounds_.y) {
    geometry_dirty_ = true;
  }
}

void CodeEditor::apply_theme(const Theme& theme) {
  Element::apply_theme(theme);

  const auto snapshot = EditorThemeSnapshot::of(theme);
  // ⚠ 即使主题没变也要确保**列已装好**（构造时装过一次，但宿主可能在本对象
  // 构造前就换过主题、或者将来有 clear 路径）。这两行是幂等的。
  if (gutter_.area_count() == 0) {
    install_gutter_columns();
    gutter_.install_change_bars(&lines_, &layout_);
  }
  if (snapshot == theme_snapshot_) {
    return;  // 主题没变，不动几何
  }
  theme_snapshot_ = snapshot;

  // 字号变化 → 重算行高与字符宽。
  //
  // ⚠ **切主题时不能读 `style_.font_size`**：它可能还残留着上一个主题的基准值
  //（`Element::apply_theme` 会把主题字号写进去）。用它会“新主题的字号被旧值抢占”——
  // 实测：`--st-ui-font-scale 1.5` 后期望 22.5，实际停在 14。
  //
  // 所以这里自己算：绝对覆写 → 主题基准（含 `font_scale_`）。
  // `style_.font_size` 只在**用户显式 `set font_size`** 时才有意义，而那类写入
  // 不经过 `apply_theme`，由 `font_size()` 在绘制时读取（见那里的注释）。
  const float base = theme.metrics().font_base > 0.0F ? theme.metrics().font_base
                                                      : theme_snapshot_.font_base;
  const float size = font_size_override_ > 0.0F ? font_size_override_ : base * font_scale_;
  style_.font_size = size;   // 同步给基类度量
  synced_style_font_ = size;  // 记下来：等于它 = “这是主题同步的”，不是用户写的
  layout_.set_font_size(size);
  // 行号槽的各列：行号、改动条、诊断点（宽度回调自己会重算）
  install_gutter_columns();
  gutter_.install_change_bars(&lines_, &layout_);
  gutter_.install_diagnostics(&lines_, &layout_);
  // ## 不装 `install_line_action`（自绘动作列）
  //
  // 槽内的动作现在是**真实 `Button` 子元素**（`sync_gutter_buttons`），
  // 槽里只需要一个"占位"的列（`install_gutter_columns` 已装）。
  // 曾经这里在主题切换时又把自绘列装回去——症状是**多出一个箭头**
  //（红框里那个），与真实按钮并存（用户实测截图指出）。

  geometry_dirty_ = true;
}

void CodeEditor::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  prepare_geometry(context);

  const float gutter_width = left_gutter_width();
  const float text_left = content_left();
  const float text_top = bounds_.y + kEditorInsetY;
  const float viewport_h = bounds_.height - kEditorInsetY * 2.0F;

  // ① 背景
  const auto& colors = context.theme.colors();
  canvas.fill_rect(bounds_, raster::Paint::solid(colors.code_bg), 0.0F);
  // 行号槽背景：**与文本区同色**（不用 `surface_sunken`）——
  // 深色槽会在正文与行号间拉出一道竖线，视觉上把行号“隔”出去；
  // 主流编辑器（IDEA / VSCode）的行号区与文本区同底，只靠行号字色区分。

  // ② 可见视觉行区间
  const std::size_t first_row = layout_.row_at_y(scroll_.y);
  const std::size_t last_row =
      std::min(layout_.row_at_y(scroll_.y + viewport_h), layout_.visual_row_count() - 1);

  // 行高与光标行：**底纹、槽、正文三处都要用**，统一在这里取一次。
  // （原来它们声明在正文循环块里，底纹提到循环外之后就成了未声明。）
  const float line_height = layout_.line_height();
  const auto mapper = make_mapper();
  const std::size_t caret_logical_line = mapper.offset_to_logical(carets_.primary().caret).line;

  // ③ 缩进参考线（在文本**下面**：文字压在线上面，与 IDEA/VSCode 一致）
  if (indent_guides_) {
    paint_indent_guides(context, canvas, first_row, last_row);
  }
  // ③b 配对括号引导线（光标在括号上时）

  // 配对括号信息（绘制括号高亮也要用）：只算一次，避免每行重扫全文。
  const auto bracket_match =
      focused() ? indent_model_.match_bracket_at(text_, carets_.primary().caret,
                                                static_cast<std::uint32_t>(tab_width_))
                : std::nullopt;

  // ③a 之前：**先把整块内容绘制裁到编辑器矩形内**
  //
  // 为何裁剪必须从**这里**开始（而不是只在 ④ 正文那里裁）：
  // 底纹、差异行底色、行间分隔线都是"贯穿整行、铺满 `bounds_.width`"的横带，
  // 而它们的 y 由 `text_top + row.y - scroll_.y` 算出——`text_top` 是
  // `bounds_.y + kEditorInsetY`，滚动后这个表达式**会小于 `bounds_.y`**
  // （首行只露出一半时，甚至整整差出一行高）。
  //
  // 实测代价（2026-12-18，用户两次指出）：差异视图上下跳转后，行号槽与
  // 行背景色**画到了工具栏带子上**——一条条横向色带压住 `+5 −24 ↑ ↓ 2/5`。
  // 当时的守卫（`band_y + line_height < text_top`）挡不住：它只比较 `text_top`，
  // 而 `text_top > bounds_.y`，于是"画到 bounds_.y 之上、text_top 之下"这段
  // 畅通无阻。
  //
  // 裁到 `bounds_` 是**唯一不会漏**的口径：编辑器不该在自身矩形之外落任何像素。
  canvas.push_clip_rect(bounds_);

  // ③a **当前行底纹**（在槽与正文**之前**统一铺，贯穿整行）
  //
  // ## 为何必须在槽之前、且铺满 `bounds_` 宽度
  //
  // IDEA 的当前行底色在行号栏上也铺（`EditorGutterComponentImpl` 的
  // `paintLineNumber` 先画当前行背景），视觉上整行是一条**贯穿**的横带。
  //
  // 曾经反着做过：以为"槽有自己的底色语义"就只铺正文区 → 用户一眼看出
  // 行号与代码之间**断带**，要求"高亮要包括槽"。
  //
  // 顺序也必须对：槽在正文之前/之后各画一次，底纹若放在正文循环里，
  // 左槽（先画）会盖住它、右槽（后画）又会把它盖住 —— 两边都不对。
  // 所以底纹提到这里，槽与正文都叠在它上面。
  // ## ③a-1 **差异行底色**（新增/删除/修改三档，IDEA 的 `DiffColors` 三个 mark）
  //
  // 与当前行底纹同一手法：贯穿整行（含行号槽），槽与正文叠在上面。
  //
  // 三层顺序（从下到上）：差异底色 → 当前行底纹 → 槽/正文。
  // 当前行压在差异色之上：光标所在的那一行必须**仍然一眼可辨**，
  // 否则在改动块里打字时会看不出光标在哪一行。
  const auto& syn = context.theme.syntax();
  for (std::size_t row = first_row; row <= last_row && row < layout_.visual_row_count(); ++row) {
    const auto row_info = layout_.row(row);
    const auto* mark = lines_.mark_at(row_info.logical_line + 1);   // `LineStore` 1 基
    if (mark == nullptr || mark->kind == LineMarkKind::None) {
      continue;
    }
    const math::Color* band = nullptr;
    switch (mark->kind) {
      case LineMarkKind::Added: band = &syn.diff_inserted_bg; break;
      case LineMarkKind::Removed: band = &syn.diff_deleted_bg; break;
      case LineMarkKind::Modified: band = &syn.diff_modified_bg; break;
      // `Context` = 未改动的上下文行（差异视图里也有这个类别）：不铺底色。
      case LineMarkKind::Context:
      case LineMarkKind::None: break;
    }
    if (band == nullptr || band->a == 0U) {
      continue;
    }
    const float band_y = text_top + row_info.y - scroll_.y;
    // 判据按 **`bounds_`**（而不是 `text_top`）：底纹是贯穿整行的横带，
    // 只要与编辑器矩形有交集就该画，出界部分由外层裁剪切掉。
    // 用 `text_top` 当上界是错的——它比 `bounds_.y` 低 `kEditorInsetY`，
    // 于是"bounds_.y 之上、text_top 之下"那一段会被放行（实测就是它
    // 把色带画到了工具栏上）。
    if (band_y + line_height <= bounds_.y || band_y >= bounds_.y + bounds_.height) {
      continue;
    }
    // 夹取到 `bounds_` 内再画：既是保险，也让填充面积最小
    const float top = std::max(band_y, bounds_.y);
    const float bottom = std::min(band_y + line_height, bounds_.y + bounds_.height);
    canvas.fill_rect(math::Rect{bounds_.x, top, bounds_.width, bottom - top},
                     raster::Paint::solid(*band), 0.0F);
  }

  // ## ③a-1b **行间分隔线**（差异视图里"对面在此缺内容"）
  //
  // 位置在文本区**内部**、贯穿整行宽度（含行号槽）——与 IDEA 一致：
  // 缺失块处画一条横线横跨该行位置，而不是在分隔带上画竖线/楔形。
  // 那个形态（曾经的做法）看起来像"两个小箭头"，且表达不出"缺几行"。
  //
  // 为什么由编辑器画而不是宿主自绘：线的 y 是
  //   `text_top + row.y - scroll_.y`
  // 这三个量只有编辑器自己知道（软换行后 `row.y` 不是行号 × 行高）。
  for (const auto& separator : line_separators_) {
    // 找该逻辑行的**首个可视行**（软换行时一行会占多行，线画在第一行之上）。
    // 线性扫可视行而不是维护映射表：可视区最多几十行，且这个循环只在绘制时跑一次。
    float y = text_top + static_cast<float>(layout_.visual_row_count()) * line_height - scroll_.y;
    for (std::size_t row = 0; row < layout_.visual_row_count(); ++row) {
      const auto visual = layout_.row(row);
      if (visual.logical_line == separator.before_line && visual.wrap_index == 0) {
        y = text_top + visual.y - scroll_.y;
        break;
      }
    }
    // 判据用 `bounds_.y`（**不是** `text_top`）：分隔线是横贯整行的带子，
    // 任何落在 `bounds_` 之外的那一段都必须跳过。原先的容忍度（±1px）
    // 足以让半像素对齐的线漏进工具栏带子。
    if (y < bounds_.y || y > bounds_.y + bounds_.height) {
      continue;
    }
    // 厚度表达"缺几行"：单行 1.5px，多行每多一行厚半点（上限 4px），
    // 让人一眼区分"缺 1 行"与"缺 5 行"。
    const float thickness =
        std::min(4.0F, 1.5F + static_cast<float>(separator.missing_lines - 1) * 0.5F);
    const math::Color color{static_cast<std::uint8_t>((separator.color >> 24U) & 0xFFU),
                            static_cast<std::uint8_t>((separator.color >> 16U) & 0xFFU),
                            static_cast<std::uint8_t>((separator.color >> 8U) & 0xFFU),
                            static_cast<std::uint8_t>(separator.color & 0xFFU)};
    canvas.fill_rect(math::Rect{bounds_.x, y - thickness * 0.5F, bounds_.width, thickness},
                     raster::Paint::solid(color), 0.0F);
  }

  // ## ③a-2 当前行底纹（压在差异底色之上）
  for (std::size_t row = first_row; row <= last_row && row < layout_.visual_row_count(); ++row) {
    const auto row_info = layout_.row(row);
    if (row_info.logical_line != caret_logical_line) {
      continue;
    }
    const float band_y = text_top + row_info.y - scroll_.y;
    // 与差异底色同一口径（见上方注释）：判据按 `bounds_`、并夹取到其中。
    if (band_y + line_height <= bounds_.y || band_y >= bounds_.y + bounds_.height) {
      continue;
    }
    const float top = std::max(band_y, bounds_.y);
    const float bottom = std::min(band_y + line_height, bounds_.y + bounds_.height);
    canvas.fill_rect(math::Rect{bounds_.x, top, bounds_.width, bottom - top},
                     raster::Paint::solid(context.theme.syntax().current_line), 0.0F);
  }

  // ③ 行号槽（交给 Gutter：各列自己画）
  //
  // ⚠ `rect.y` 传的是**内容原点**（`text_top - scroll_.y`），不是 `bounds_.y`。
  //
  // 为何（实测四个现象的全部根因）：各列内部按 `rect.y + visual.y` 算 Y，
  // 而 `visual.y` 是**内容坐标**（未减滚动）。若传 `bounds_.y`，则：
  //   · 滚动后行号与正文错位（行号不跟随滚动）→ “行号和实际行没对齐”
  //   · 滚出视口后行号“丢失”（被画到可视区外）→ “滚动后行号丢失”
  // 正文侧是 `text_top + visual.y - scroll_.y`，两侧必须同一口径。
  // ## 槽绘制同样要裁到 `bounds_`
  //
  // `rect.y` 传的是 `text_top - scroll_.y`（内容原点，滚动后**可以小于 `bounds_.y`**），
  // 而高度只取 `bounds_.height`——两者叠加后，槽的下边界会落到
  // `text_top - scroll_.y + bounds_.height`，**超出编辑器矩形**。
  // 不裁的直接后果：滚动靠上时行号被画进工具栏带子（用户实测指出：
  // "行号和背景色超出"）。
  {
    const math::Rect gutter_clip{bounds_.x, bounds_.y, gutter_width,
                                 std::max(0.0F, bounds_.height - kEditorInsetY)};
    canvas.push_clip_rect(gutter_clip);
    gutter_.paint(context, canvas,
                  math::Rect{bounds_.x, text_top - scroll_.y, gutter_width, bounds_.height},
                  first_row, last_row);
    canvas.pop_clip();
  }

  // ④ 文本（逐视觉行）
  //
  // ## 必须先裁剪到**正文区**（不含行号槽）
  //
  // 横向滚动时，行内容会向左移出正文区边界。不裁剪就会**画到行号槽上**
  // （实测用户反馈：“横向滚动能滚到 gutter 区”）：第 1 列的字符会覆盖行号，
  // 滚得越远越脏。正文区 = `[text_left - kEditorInsetX + gutter_width, 右边界]`。
  //
  // 同时裁掉上下：滚动后首/末行可能只露出一半，不裁就会溢出到标题/边框上。
  // 这层在 ③a 的 `bounds_` 裁剪**之内**，进一步把正文收窄到"不含两侧槽"。
  // 嵌套 `push_clip_rect` 与已有裁剪取交集，所以两层不冲突。
  const math::Rect content_clip{content_rect().x, bounds_.y + kEditorInsetY,
                                content_rect().width,
                                std::max(0.0F, bounds_.height - kEditorInsetY)};
  canvas.push_clip_rect(content_clip);

  const TextPort& port = text_port_of(context);
  // **字号只有一个入口 `font_size()`**。
  //
  // 为何（用户报“编辑器字体渲染和以前不一致”的直接原因）：这里曾经自己拼一份
  // `font_size_override_ ?: theme.metrics().font_base`，与 `prepare_geometry`
  // 的 `base * font_scale_` **不是同一个值**。于是：
  //   · 行高/列宽/滚动极限按带缩放的尺寸算；
  //   · 而每行文字按**未缩放**的字号画。
  // 两者不一致时，字变小了但行距还是旧的——屏上就是“字距就稀、形态变了”。
  const float draw_font_size = font_size();

  // **行几何只算一次**（同字号/同行高下是常量）。
  //
  // 为何要提到循环外（实测卡顿的主因之一）：`layout_line` 内部要调三次
  // `shaped_ascent` / `ink_metrics`，而它们**每次都要重新 shape 参考样本**。
  // 原先它在**每个视觉行**里都调一次，2000 行文件的单帧就多出 2000 次字体测量。
  const auto line_geometry =
      layout_line(port, kInkReferenceSample, draw_font_size, line_height,
                  text::FontRole::Monospace);

  for (std::size_t row = first_row; row <= last_row && row < layout_.visual_row_count(); ++row) {
    const auto visual = layout_.row(row);
    const float row_y = text_top + visual.y - scroll_.y;
    if (row_y + line_height < text_top || row_y > bounds_.y + bounds_.height) {
      continue;
    }
    const auto span = mapper.visual_row_span(row);
    const auto raw_content = text_.text().substr(span.first, span.second - span.first);
    if (raw_content.empty()) {
      continue;
    }

    // ## 制表符必须先展开成空格再画
    //
    // 为何不能交给字体处理 `\t`（旧实现 `_legacy/code_editor.cpp.legacy:2511`
    // 的 `expand_tabs` 也是这么做的）：字体对制表符的推进**不可控**，
    // 而本编辑器的列宽（`char_width`）、缩进线、光标 X 全部按
    // “一个字符一列”算——两者一旦不一致，含 Tab 的行从 Tab 起往后
    // 全部字都不对齐列（表现为“字距不对、看着发虚”）。
    //
    // 展开口径与旧实现一致：补到下一个制表位（列 0 的 Tab 展开为 `tab_width` 个空格）。
    // `map` 把**原始行内字节偏移**映射到展开后偏移——token 的 `begin/end`
    // 是原始偏移，取片段时必须过这张表，否则含 Tab 的行颜色会错位。
    const auto tab = expand_tabs_with_map(raw_content, tab_width_);
    const std::string_view content = tab.text;

    const auto& geometry = line_geometry;
    const float base_x = text_left - scroll_.x;

    // 选区底纹（在文本之前画，否则会盖住字）
    // 软换行下选区要**分段**：只在当前视觉行的字节区间内着色。
    // **多光标时逐个画**（每段选区都要在每行里判一次，否则只有一个光标有高亮）。
    for (const auto& caret_state : carets_.all()) {
      if (!caret_state.has_selection()) {
        continue;
      }
      const std::size_t sel_begin = caret_state.selection_begin();
      const std::size_t sel_end = caret_state.selection_end();
      if (sel_end <= span.first || sel_begin >= span.second) {
        continue;
      }
      const std::size_t local_begin = std::max(sel_begin, span.first);
      const std::size_t local_end = std::min(sel_end, span.second);
      // ⚠ 量宽必须用**展开后的串**，否则含 Tab 的行选区与字错位
      const std::size_t mb = tab.map[std::min(local_begin - span.first, tab.map.size() - 1)];
      const std::size_t me = tab.map[std::min(local_end - span.first, tab.map.size() - 1)];
      const float sel_x =
          base_x + port.measure_width(content.substr(0, mb), draw_font_size, text::FontRole::Monospace);

      // ① **行盒高**（不是字形高）：底色必须连成一条。
      //
      // 用字形高（`glyph_top`/`glyph_height`）时，上下行底色之间会露出缝隙，
      // 多行选择看起来就是“一行一个小方块”（实测用户反馈：“行之间不连续”）。
      // IDEA 与本仓旧实现都用行盒（`row_top` + `height`）。
      //
      // ② **选区含行尾换行时染到行尾**：否则全选后每行末字到右边界之间是空白。
      //
      // 旧实现靠 `sel_end > end ? 1 : 0` 把那个换行算进本行；新版按
      // `covers_break` 直接把右边界推到行内容末尾。
      const bool covers_break = sel_end > std::min(span.second, text_.size());
      const std::size_t tint_end = covers_break ? content.size() : me;
      const float sel_x2 =
          base_x + port.measure_width(content.substr(0, tint_end), draw_font_size,
                                      text::FontRole::Monospace);
      canvas.fill_rect(
          math::Rect{sel_x, row_y, std::max(sel_x2 - sel_x, 2.0F), line_height},
          raster::Paint::solid(context.theme.syntax().selection), 0.0F);
    }

    // 查找命中高亮（当前命中用更强的一档）
    if (!find_matches_.empty()) {
      const auto [first_match, last_match] = find_range_of_line(visual.logical_line);
      for (std::size_t i = first_match; i < last_match; ++i) {
        const auto [match_begin, match_end] = find_matches_[i];
        if (match_end <= span.first || match_begin >= span.second) {
          continue;
        }
        const std::size_t local_begin = std::max(match_begin, span.first);
        const std::size_t local_end = std::min(match_end, span.second);
        // 同选区：量宽用展开后的串（否则含 Tab 的行命中高亮错位）
        const std::size_t mb = tab.map[std::min(local_begin - span.first, tab.map.size() - 1)];
        const std::size_t me = tab.map[std::min(local_end - span.first, tab.map.size() - 1)];
        const float x = base_x + port.measure_width(content.substr(0, mb), draw_font_size,
                                                   text::FontRole::Monospace);
        const float w = port.measure_width(content.substr(mb, me - mb), draw_font_size,
                                           text::FontRole::Monospace);
        const auto color = i == find_active_ ? context.theme.syntax().current_line
                                             : context.theme.colors().surface_alt;
        // **行盒高**（与选区同理：字形高会让高亮不连续）
        canvas.fill_rect(
            math::Rect{x, row_y, w, line_height},
            raster::Paint::solid(color), 0.0F);
      }
    }

    // token 着色
    float pen_x = base_x;
    const auto& tokens = visual.logical_line < line_tokens_.size()
                             ? line_tokens_[visual.logical_line]
                             : std::vector<text::Token>{};
    const std::size_t line_begin = text_.line_begin(visual.logical_line);

    // 等宽文本的绘制选项：**落点吸附到物理像素整数倍**。
    //
    // 为何必传（实测：重写后用户报“字体渲染和以前不一致”）：`TextDrawOptions`
    // 缺省是 `PixelSnap::Off`，此时每个字的落点带亚像素小数，笔画边缘落在
    // 半像素上——扫过来就是**发虚**。旧实现全部正文/行号绘制都显式传了 `On`，
    // 重写时漏掉就落到了 `Off`，于是同一字体同一字号看起来“不一样了”。
    //
    // 它同时是等宽场景的性能项（见 `TextDrawOptions` 注释：实测 1377 → 498 ms）。
    // ## 正文用 `PixelSnap::On`（**与旧实现逐参数一致**）
    //
    // 旧实现（`_legacy/code_editor.cpp.legacy:3632`）：
    //   `port.draw(canvas, slice, pt, font_size(), color, FontRole::Monospace,
    //              0.0f, false, TextDrawOptions{.pixel_snap = PixelSnap::On})`
    // 本处五个参数与之完全相同——这是"还原原有渲染效果"的判据，
    // 不要因为别的指标（图形深度/中位灰度）去改它。
    //
    // 走过的弯路（记下来免得再犯）：曾据"中位灰度比 UI 文字高 21 档"把这里改成
    // `Off`，理由是"吸附摊薄覆盖率"。改完中文反而**偏粗**（用户一眼看出）。
    // 复测两个档位：墨量 282373 vs 280022、深墨率 0.425 vs 0.425——**没有差别**，
    // 说明当初那个 21 档差异是**两次截图内容/位置不同**造成的，不是吸附的功劳。
    // 结论：观感差异必须用**同一文本、同一位置**的对照来量，否则会得出空中楼阁。
    constexpr TextDrawOptions kMonoDrawOptions{
        .pixel_snap = TextDrawOptions::PixelSnap::On};

    // ## **按 token 分段绘制，每段只画一次**（照旧实现）
    //
    // 旧实现（`_legacy/code_editor.cpp.legacy:3607` 的 `draw_span`）是逐段画，
    // 每段用自己的颜色画**一次**。这里必须一样——原因不是性能，是**颜色混合**：
    //
    // 重写时曾改成"先按 plain 整行画一遍，再把每个 token 叠上去"。叠加是
    // **同一位置画两遍不同颜色**，覆盖率的抗锯齿边缘会互相混合，笔画变厚变糊。
    // 实测用户一眼看出："**注释很糊**，不注释很好"——正是这条：
    // 注释块很长（整行都是 token），整行黑底 + 注释色叠加，两层混在一起；
    // 而短关键字（`int`/`if`）只有几个字，影响小所以不明显。
    //
    // 分段推进的原有顾虑（"token 序列不完整就整行错位"）用**补空档**解决：
    // 记住上一段结尾，token 之间的空隙（空格/普通文本）用 plain 补画。
    // 这样不依赖 token 序列完整，也不会错位。
    const auto draw_run = [&](std::size_t abs_from, std::size_t abs_to, math::Color color) {
      if (abs_to <= abs_from) {
        return;
      }
      // 段起点**用同一把量尺从本视觉行起点算**（不是累加，避免漂移累积）
      const std::size_t local_from = abs_from - span.first;
      const std::size_t local_to = abs_to - span.first;
      const std::size_t mapped_from = tab.map[std::min(local_from, tab.map.size() - 1)];
      const std::size_t mapped_to = tab.map[std::min(local_to, tab.map.size() - 1)];
      if (mapped_to <= mapped_from) {
        return;
      }
      const auto piece = content.substr(mapped_from, mapped_to - mapped_from);
      if (piece.empty()) {
        return;
      }
      const float run_x = pen_x + port.measure_width(content.substr(0, mapped_from),
                                                     draw_font_size,
                                                     text::FontRole::Monospace);
      port.draw(canvas, piece, math::Point{run_x, row_y + geometry.origin_y}, draw_font_size,
                color, text::FontRole::Monospace, 0.0F, false, kMonoDrawOptions);
    };

    if (tokens.empty()) {
      draw_run(span.first, span.second, context.theme.syntax().plain);
    } else {
      // 按偏移升序遍历，把没被 token 覆盖到的区间用 plain 补上
      std::size_t cursor = span.first;
      for (const auto& token : tokens) {
        const std::size_t abs_begin = line_begin + token.begin;
        const std::size_t abs_end = line_begin + token.end;
        if (abs_end <= span.first || abs_begin >= span.second) {
          continue;
        }
        const std::size_t clip_begin = std::max(abs_begin, span.first);
        const std::size_t clip_end = std::min(abs_end, span.second);
        if (clip_end <= clip_begin) {
          continue;
        }
        if (clip_begin > cursor) {
          draw_run(cursor, clip_begin, context.theme.syntax().plain);
        }
        draw_run(clip_begin, clip_end,
                 token_color(context.theme, token.kind, token.bracket_level));
        cursor = std::max(cursor, clip_end);
      }
      if (cursor < span.second) {
        draw_run(cursor, span.second, context.theme.syntax().plain);
      }
    }

    // ⑤ 配对括号高亮（IDEA 的 `HighlightBraceUsages`）：
    // 光标在括号上时，把**它自己与配对的那个**都重画一遍亮色。
    //
    // 为何重画而不是改 token 颜色：token 颜色由词法器给出，改它会与
    // “括号深度彩虹色”打架；叠加一遍是最小侵入的做法（脱字符宽度一致，
    // 选项必须与上面完全相同，否则会重影）。
    if (bracket_match) {
      const auto highlight = [&](std::size_t offset, std::size_t line) {
        if (line != visual.logical_line) {
          return;
        }
        if (offset < span.first || offset >= span.second) {
          return;
        }
        const std::size_t local = offset - span.first;
        const std::size_t mb = tab.map[std::min(local, tab.map.size() - 1)];
        if (mb >= content.size()) {
          return;
        }
        const auto brace = content.substr(mb, 1);
        const float brace_x = base_x + port.measure_width(content.substr(0, mb), draw_font_size,
                                                         text::FontRole::Monospace);
        port.draw(canvas, brace, math::Point{brace_x, row_y + geometry.origin_y},
                  draw_font_size, context.theme.syntax().matching_bracket,
                  text::FontRole::Monospace, 0.0F, false, kMonoDrawOptions);
      };
      highlight(bracket_match->open_offset, bracket_match->open_line);
      highlight(bracket_match->close_offset, bracket_match->close_line);
    }
  }

  // ⑤ 光标（**全部**；主光标用更亮的一档）
  if (focused()) {
    const auto& primary = context.theme.syntax().cursor;
    for (const auto& caret_state : carets_.all()) {
      const auto caret = mapper.offset_to_point(caret_state.caret);
      const float caret_x = text_left + caret.x - scroll_.x;
      const float caret_y = text_top + caret.y - scroll_.y;
      if (caret_x < text_left - kCaretWidth ||
          caret_x > content_rect().x + content_rect().width ||
          caret_y + line_height < text_top || caret_y > bounds_.y + bounds_.height) {
        continue;
      }
      // 多光标时用略窄的宽度区分"这是一组里的一员"
      const bool is_primary = caret_state.caret == carets_.primary().caret &&
                              caret_state.anchor == carets_.primary().anchor;
      const float width = carets_.has_multiple() && !is_primary ? kCaretWidth * 0.6F : kCaretWidth;
      canvas.fill_rect(math::Rect{caret_x, caret_y, width, line_height},
                       raster::Paint::solid(primary), 0.0F);
    }
  }

  // 正文区裁剪到此为止（光标、选区、括号高亮都已画完；
  // 下面的右槽与滚动条要画在正文之外，不能被裁掉）。
  canvas.pop_clip();

  // ④b **右侧行号槽**（对比视图的每一半都要能看自己的行号）
  //
  // 与左槽同一口径：`rect.y` 传**内容原点**（`text_top - scroll_.y`），
  // 否则滚动后右槽行号与正文错位（左槽踩过同样的坑，见上方注释）。
  if (mirror_gutter_) {
    const float right_w = right_gutter_width();
    if (right_w > 0.0F) {
      // 与左槽同一口径：裁到 `bounds_`（右侧槽同样会因 `text_top - scroll_.y` 越界）
      const math::Rect right_clip{bounds_.x + bounds_.width - right_w - kEditorInsetX, bounds_.y,
                                  right_w + kEditorInsetX,
                                  std::max(0.0F, bounds_.height - kEditorInsetY)};
      canvas.push_clip_rect(right_clip);
      right_gutter_.paint(context, canvas,
                          math::Rect{bounds_.x + bounds_.width - right_w,
                                     text_top - scroll_.y, right_w, bounds_.height},
                          first_row, last_row);
      canvas.pop_clip();
    }
  }

  // ⑥ 滚动条（最上层，不被文本遮住）
  paint_scroll_bars(context, canvas);

  // 弹出 ③a 起头的 `bounds_` 裁剪（与那里的 `push_clip_rect` 配对）。
  // 右槽与滚动条都在它之内绘制——它们本来也在 `bounds_` 里，
  // 这一层存在的意义是**挡住**底纹/分隔线/正文的越界像素。
  canvas.pop_clip();
}

void CodeEditor::paint_indent_guides(const RenderContext& context, raster::Surface& canvas,
                                     std::size_t first_row, std::size_t last_row) const {
  const float text_left = content_left();
  const float text_top = bounds_.y + kEditorInsetY;
  const float char_width = layout_.char_width();
  const float line_height = layout_.line_height();
  if (char_width <= 0.0F || line_height <= 0.0F) {
    return;
  }

  const auto& syntax = context.theme.syntax();
  const auto mapper = make_mapper();

  // 当前作用域：光标所在行的**最内层**块（IDEA 的 `SELECTED_INDENT_GUIDE`）。
  const IndentGuide* caret_guide = nullptr;
  if (focused()) {
    const auto caret_line = mapper.offset_to_logical(carets_.primary().caret).line;
    caret_guide = indent_model_.deepest_guide_at(caret_line);
  }

  const std::size_t first_line = layout_.row(first_row).logical_line;
  const std::size_t last_line = layout_.row(last_row).logical_line;
  const std::size_t line_count = text_.line_count();

  // ## 按「列」归并，而不是逐块画
  //
  // 两个理由（都是用户实测反馈）：
  //   ① **同列不能重复画**：多个块可能落在同一列（`namespace` 与 `class`
  //      都缩进 0），逐块 fill_rect 会把同一列画好几遍——半透明色叠加后
  //      那条线明显比别处粗/深。
  //   ② **该列有字符的行不画**：块内某行在这一列正好有字符时（对齐的宏、
  //      续行的运算符等），线会穿过字，看着像渲染错误。
  //
  // 所以先按列聚合出「该列需要画的行集合」，再对每列的连续行段画一条线。
  struct ColumnRun {
    std::uint32_t level{0};
    std::size_t line{0};
    bool active{false};
  };
  std::vector<ColumnRun> runs;

  for (const auto& guide : indent_model_.guides()) {
    if (guide.end_line < first_line || guide.start_line > last_line) {
      continue;
    }
    // 线的列 = 开口行的缩进（= 段开头）。
    const std::uint32_t level = guide.indent_level;
    if (static_cast<float>(level) * char_width - scroll_.x + text_left < bounds_.x) {
      continue;
    }
    const bool is_caret = caret_guide != nullptr &&
                          caret_guide->start_line == guide.start_line &&
                          caret_guide->indent_level == guide.indent_level;
    // 行范围：严格排除开括行与闭括行
    const std::size_t from = std::max(guide.start_line + 1, first_line);
    const std::size_t to = std::min(guide.end_line, last_line + 1);
    for (std::size_t line = from; line < to && line < line_count; ++line) {
      // **该列有字符 → 不画**（线会穿过字）
      if (column_has_char_at(line, level)) {
        continue;
      }
      runs.push_back(ColumnRun{level, line, is_caret});
    }
  }

  // 按（列, 行）排序，再把同一列的连续行合并成一段
  std::sort(runs.begin(), runs.end(), [](const ColumnRun& lhs, const ColumnRun& rhs) {
    if (lhs.level != rhs.level) {
      return lhs.level < rhs.level;
    }
    return lhs.line < rhs.line;
  });

  const auto paint_run = [&](std::uint32_t level, std::size_t from_line, std::size_t to_line,
                             bool active) {
    const float column_x =
        text_left + static_cast<float>(level) * char_width - scroll_.x;
    // 缩进线也夹到正文区（右槽开启时不能画进右槽）
    const auto body = content_rect();
    if (column_x < body.x || column_x > body.x + body.width) {
      return;
    }
    const float y_begin =
        text_top + static_cast<float>(from_line) * line_height - scroll_.y;
    const float y_end = text_top + static_cast<float>(to_line) * line_height - scroll_.y;
    const float top = std::max(y_begin, text_top);
    const float bottom = std::min(y_end, bounds_.y + bounds_.height);
    if (bottom <= top) {
      return;
    }
    const auto color = active ? syntax.indent_guide_active : syntax.indent_guide;
    if (color.a == 0) {
      return;
    }
    // 1px 竖线，对齐到整数像素（落在半像素上会被抗锯齿摊成两个浅列）
    canvas.fill_rect(math::Rect{std::floor(column_x), top, 1.0F, bottom - top},
                     raster::Paint::solid(color), 0.0F);
  };

  std::size_t index = 0;
  while (index < runs.size()) {
    const std::uint32_t level = runs[index].level;
    std::size_t run_begin = runs[index].line;
    std::size_t run_end = runs[index].line + 1;
    bool active = runs[index].active;
    std::size_t next = index + 1;
    while (next < runs.size() && runs[next].level == level) {
      // 连续行（或同行的重复条目）则并入同一段
      if (runs[next].line <= run_end) {
        run_end = std::max(run_end, runs[next].line + 1);
        active = active || runs[next].active;
      } else {
        break;
      }
      ++next;
    }
    paint_run(level, run_begin, run_end, active);
    index = next;
  }
}

// 事件处理与编辑动作在 `code_editor_events.cpp`（同属本类，但不含绘制逻辑）。
// ————————————————————————————— 内部 —————————————————————————————

void CodeEditor::prepare_geometry(const RenderContext& context) const {
  const TextPort& port = text_port_of(context);
  const float viewport_w = content_width();

  // 字体度量总是重新取（主题/DPI 变了必须重算；它很便宜）
  layout_.set_text_port(&port);
  // **字号只有一个入口 `font_size()`**（含 `style_` 覆写 / `font_scale_` 倍数）。
  // 这里自己拼一份 `font_size_override_ ? … : base * font_scale_` 会漏掉
  // `style_.font_size`，造成“`set font_size=20` 回读对、画面不变”（实测踩到）。
  layout_.set_font_size(font_size());
  layout_.set_line_spacing(line_spacing_);
  layout_.set_viewport_width(viewport_w);

  if (geometry_dirty_) {
    // 几何重建**只有一处实现**（`ensure_geometry_for_layout`）——
    // 两处各写一份就是"宽度一边算一边不算"那类缺陷的根源。
    ensure_geometry_for_layout();
  }
}

void CodeEditor::ensure_geometry_for_layout() const {
  // 纯布局路径（滚动/跳行/拖滚动条）：没有 `RenderContext`。
  //
  // ⚠ **必须与 `prepare_geometry` 做同样的两件事**：
  //   1. 重建断点（`layout_.rebuild`）
  //   2. **算内容宽度**（`set_content_width`）
  //
  // 为何（实测两个现象的共同根因）：早先这里只做了第 1 件，于是拖滚动条 / 滚轮
  // 时 `content_width()` 仍是旧值（或 0），`max_scroll().x` 恒为 0——表现为
  // “滚轮无法滚动 / 左右拉不动”。而宽度计算又依赖字符宽，字符宽只在
  // `prepare_geometry` 量过——所以这里不重算也要能用上一次的值（它在真实绘制时已就绪）。
  if (!geometry_dirty_) {
    return;
  }

  layout_.rebuild(text_);

  // 内容宽度（仅在**不折行**时才有意义；折行后内容不超视口）。
  //
  // 这里遍历全部行，所以要**只在必要时算**——它已经包在 `geometry_dirty_`
  // 里（即文本/尺寸变了），而拖动滚动条、翻页、光标移动都不会走到这里。
  if (layout_.wrap_mode() == WrapMode::None && layout_.char_width() > 0.0F) {
    std::size_t max_columns = 0;
    for (std::size_t line = 0; line < text_.line_count(); ++line) {
      const auto content = text_.line_text(line);
      std::size_t columns = 0;
      std::size_t index = 0;
      while (index < content.size()) {
        const std::size_t next = utf8_next(content, index);
        if (content[index] == '\t') {
          const std::size_t tab = tab_width_ > 0 ? tab_width_ : 4;
          columns += tab - (columns % tab);
        } else {
          columns += (next - index) >= 3 ? 2 : 1;
        }
        index = next;
      }
      max_columns = std::max(max_columns, columns);
    }
    layout_.set_content_width(static_cast<float>(max_columns) * layout_.char_width());
  }

  rebuild_tokens();
  // 缩进线模型：纯语义（只依赖文本 + tab 宽度），**与视口无关**，
  // 所以跟着几何一起重建就行（不会因滚动/拖拽而重算）。
  rebuild_indent_model();
  geometry_dirty_ = false;
}

void CodeEditor::rebuild_indent_model() const {
  if (!indent_guides_) {
    indent_model_.clear();
    return;
  }
  indent_model_.rebuild(text_, static_cast<std::uint32_t>(tab_width_));
}

auto CodeEditor::column_has_char_at(std::size_t line, std::uint32_t column) const -> bool {
  if (line >= text_.line_count()) {
    return false;
  }
  const std::uint32_t tab = static_cast<std::uint32_t>(std::max<std::size_t>(1, tab_width_));
  const auto content = text_.line_text(line);
  std::uint32_t visual = 0;
  std::size_t index = 0;
  // 逐字符扫描：**先把当前字符占的列算出来再比**。
  //
  // ⚠ 不能把 `if (visual >= column) return true;` 放在循环开头（实测踩过）：
  // `visual` 从 0 起，于是 `column == 0` 时**第一次判断就返回 true**，
  // 根本没看字符——结果是“所有行在列 0 都有字符”，列 0 的缩进线全部消失。
  while (index < content.size()) {
    const char ch = content[index];
    if (ch == '\t') {
      const std::uint32_t next_stop = (visual / tab + 1) * tab;
      // tab 跨越 `[visual, next_stop)`；目标列落在里面 → 是空白，不算有字符
      if (column >= visual && column < next_stop) {
        return false;
      }
      visual = next_stop;
      ++index;
      continue;
    }
    // 一个字节宽 1 列（多字节 UTF-8 的首字节也算 1 列起点，足够用于“这里有没有字”的判据）
    const std::uint32_t next_column = visual + 1;
    if (column >= visual && column < next_column) {
      // 目标列就是这一格：空白不算，其余算有字符
      return ch != ' ';
    }
    visual = next_column;
    ++index;
  }
  return false;   // 该行不够长，该列为空
}


void CodeEditor::rebuild_tokens() const {
  // 外部高亮（LSP 语义着色）优先：宿主给的 token 比自己跑词法器准。
  if (external_highlight_) {
    line_tokens_ = external_tokens_;
    return;
  }

  // **文本没变就不重扫**。
  //
  // 为何这条最重要（实测卡顿主因）：`rebuild_tokens` 原来挂在 `geometry_dirty_`
  // 上，而光标移动、行高重算、主题不变的重排都会置脏 → 每次全量重扫整个文件。
  // 2000 行文件里每敲一个字就付一次全文词法扫描，输入必然发粘。
  //
  // 现在用"已扫过的文本"做指纹：文本没变就直接复用上次结果。
  if (!line_tokens_.empty() && token_text_stamp_ == text_.text()) {
    return;
  }
  token_text_stamp_ = text_.text();

  line_tokens_.clear();
  if (spec_ == nullptr) {
    return;
  }
  const auto tokens = text::highlight_with(text_.text(), *spec_);
  line_tokens_.resize(text_.line_count());
  for (const auto& token : tokens) {
    const std::size_t line = text_.line_of_offset(token.begin);
    const std::size_t line_begin = text_.line_begin(line);
    if (line >= line_tokens_.size()) {
      continue;
    }
    line_tokens_[line].push_back(
        text::Token{token.kind, token.begin - line_begin, token.end - line_begin,
                    token.bracket_level});
  }
}

auto CodeEditor::make_mapper() const -> CoordinateMapper { return {&text_, &layout_}; }

void CodeEditor::set_tab_width(std::size_t width) {
  tab_width_ = width > 0 ? width : 4;
  geometry_dirty_ = true;
}

void CodeEditor::notify_change() {
  if (on_change) {
    on_change(text_.text());
  }
}

void CodeEditor::rebuild_line_geometry_for_test() const {
  // 测试入口：没有 RenderContext 时用当前主题的度量重建（字体退化由 LayoutEngine 处理）
  layout_.rebuild(text_);
  rebuild_tokens();
  geometry_dirty_ = false;
}

auto CodeEditor::token_line_count_for_test() const -> std::size_t {
  std::size_t count = 0;
  for (const auto& tokens : line_tokens_) {
    if (!tokens.empty()) {
      ++count;
    }
  }
  return count;
}

auto CodeEditor::visual_row_count_for_test() const -> std::size_t {
  return layout_.visual_row_count();
}

}  // namespace st::ui

// ── 组件自注册实现 ──────────────────────────────────────────────────
// 与**导入锚点**（`import_components<T>()` 取它的地址，把本 .o 拉进产物）。
// 所以：真的用到组件 → 自动注册；要按名字建 → 另调 import。
// ⚠ 必须写在**全局命名空间**（宏里会写 `namespace st::ui::detail`）。
ST_UI_COMPONENT_IMPL(::st::ui::CodeEditor);
