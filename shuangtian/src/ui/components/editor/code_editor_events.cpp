
// ──────────────────────────────────────────────────────────────���──────
// 事件处理与编辑动作
//
// 这一段是编辑器的"手感"所在，与排版/绘制无关，因此单独成文件、单独演化。
// 语义全部对齐主流编辑器（VSCode / IDEA），并在少数几个地方显式记录取舍。
// ─────────────────────────────────────────────────────────────────────

#include "st/ui/components/editor/code_editor.hpp"

#include <algorithm>
#include <string>

#include "st/core/string.hpp"

namespace st::ui {

namespace {

/// 判定"词字符"（Ctrl+左右、双击选词共用一套口径）。
///
/// 只用 ASCII 字母数字与下划线——中文按"逐字"移动（每个汉字都是独立的词边界），
/// 这与主流编辑器对 CJK 的处理一致：把一整串中文当一个词会让 Ctrl+左右 失效。
auto is_word_char(char c) noexcept -> bool {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

/// 光标向左移动到一个"词边界"。
auto word_left(std::string_view text, std::size_t index) noexcept -> std::size_t {
  // 先跳过左侧的非词字符（空白/标点）
  while (index > 0 && !is_word_char(text[index - 1])) {
    index = utf8_prev(text, index);
  }
  // 再吃掉整个词
  while (index > 0 && is_word_char(text[index - 1])) {
    index = utf8_prev(text, index);
  }
  return index;
}

/// 光标向右移动到一个"词边界"。
auto word_right(std::string_view text, std::size_t index) noexcept -> std::size_t {
  // 先跳过右侧的非词字符
  while (index < text.size() && !is_word_char(text[index])) {
    index = utf8_next(text, index);
  }
  // 再吃掉整个词
  while (index < text.size() && is_word_char(text[index])) {
    index = utf8_next(text, index);
  }
  return index;
}

}  // namespace

// ————————————————————————————— 光标移动 —————————————————————————————

void CodeEditor::move_horizontal(int direction, bool extend) {
  const std::size_t current = carets_.primary().caret;
  const std::size_t next = direction < 0 ? utf8_prev(text_.text(), current)
                                        : utf8_next(text_.text(), current);
  carets_.set_primary_caret_offset(std::min(next, text_.size()));
  if (!extend) {
    carets_.set_primary_anchor(carets_.primary().caret);
  }
  scroll_cursor_into_view();
}

void CodeEditor::move_word(int direction, bool extend) {
  carets_.set_primary_caret_offset(direction < 0 ? word_left(text_.text(), carets_.primary().caret)
                          : word_right(text_.text(), carets_.primary().caret));
  if (!extend) {
    carets_.set_primary_anchor(carets_.primary().caret);
  }
  scroll_cursor_into_view();
}

void CodeEditor::move_vertical(int direction, bool extend) {
  // 按**视觉行**移动（软换行下按逻辑行跳会让光标跨过好几屏）
  const auto mapper = make_mapper();
  const auto visual = mapper.logical_to_visual(mapper.offset_to_logical(carets_.primary().caret));

  std::size_t target_row = visual.line;
  if (direction < 0) {
    if (target_row == 0) {
      return;
    }
    --target_row;
  } else {
    if (target_row + 1 >= layout_.visual_row_count()) {
      return;
    }
    ++target_row;
  }

  // 保持视觉列（主流编辑器的"记忆列"语义在软换行下就是保持视觉列）
  const auto target_logical = mapper.visual_to_logical(VisualPosition{target_row, visual.column});
  carets_.set_primary_caret_offset(mapper.logical_to_offset(target_logical));
  if (!extend) {
    carets_.set_primary_anchor(carets_.primary().caret);
  }
  scroll_cursor_into_view();
}

void CodeEditor::move_to_line_edge(bool to_end, bool extend) {
  const auto mapper = make_mapper();
  const auto logical = mapper.offset_to_logical(carets_.primary().caret);
  const auto content = text_.line_text(logical.line);

  if (to_end) {
    carets_.set_primary_caret_offset(text_.line_begin(logical.line) + content.size());
  } else {
    carets_.set_primary_caret_offset(text_.line_begin(logical.line));
  }
  if (!extend) {
    carets_.set_primary_anchor(carets_.primary().caret);
  }
  scroll_cursor_into_view();
}

void CodeEditor::smart_home(bool extend) {
  // 主流语义：第一次 Home 到**首个非空白字符**，已在那个位置时再到行首。
  const auto mapper = make_mapper();
  const auto logical = mapper.offset_to_logical(carets_.primary().caret);
  const auto content = text_.line_text(logical.line);
  const std::size_t line_begin = text_.line_begin(logical.line);

  std::size_t first_non_space = 0;
  while (first_non_space < content.size() &&
         (content[first_non_space] == ' ' || content[first_non_space] == '\t')) {
    ++first_non_space;
  }

  const std::size_t target = carets_.primary().caret == line_begin + first_non_space ? line_begin
                                                                    : line_begin + first_non_space;
  carets_.set_primary_caret_offset(target);
  if (!extend) {
    carets_.set_primary_anchor(carets_.primary().caret);
  }
  scroll_cursor_into_view();
}

// ————————————————————————————— 编辑动作 —————————————————————————————

void CodeEditor::delete_selection() {
  const auto [begin, end] = selection();
  if (begin == end) {
    return;
  }
  text_.erase(begin, end - begin);
  carets_.set_primary_caret_offset(begin);
  carets_.set_primary_anchor(begin);
  geometry_dirty_ = true;
}

void CodeEditor::erase_backward() {
  if (read_only_) {
    return;
  }
  const auto [begin, end] = selection();
  if (begin != end) {
    delete_selection();
    notify_change();
    return;
  }
  if (carets_.primary().caret == 0) {
    return;
  }
  // 按码点删除（不能切碎汉字）
  const std::size_t prev = utf8_prev(text_.text(), carets_.primary().caret);
  text_.erase(prev, carets_.primary().caret - prev);
  carets_.set_primary_caret_offset(prev);
  carets_.set_primary_anchor(prev);
  geometry_dirty_ = true;
  notify_change();
}

void CodeEditor::erase_forward() {
  if (read_only_) {
    return;
  }
  const auto [begin, end] = selection();
  if (begin != end) {
    delete_selection();
    notify_change();
    return;
  }
  if (carets_.primary().caret >= text_.size()) {
    return;
  }
  const std::size_t next = utf8_next(text_.text(), carets_.primary().caret);
  text_.erase(carets_.primary().caret, next - carets_.primary().caret);
  geometry_dirty_ = true;
  notify_change();
}

void CodeEditor::erase_word(bool backward) {
  if (read_only_) {
    return;
  }
  const auto [begin, end] = selection();
  if (begin != end) {
    delete_selection();
    notify_change();
    return;
  }
  if (backward) {
    const std::size_t target = word_left(text_.text(), carets_.primary().caret);
    if (target < carets_.primary().caret) {
      text_.erase(target, carets_.primary().caret - target);
      carets_.set_primary_caret_offset(target);
      carets_.set_primary_anchor(target);
      geometry_dirty_ = true;
      notify_change();
    }
    return;
  }
  const std::size_t target = word_right(text_.text(), carets_.primary().caret);
  if (target > carets_.primary().caret) {
    text_.erase(carets_.primary().caret, target - carets_.primary().caret);
    geometry_dirty_ = true;
    notify_change();
  }
}

void CodeEditor::insert_newline() {
  if (read_only_) {
    return;
  }
  // 回车自动缩进：继承当前行的前导空白；若行尾是 `{`/`(`/`[` 则再缩一级。
  const auto mapper = make_mapper();
  const auto logical = mapper.offset_to_logical(carets_.primary().caret);
  const auto content = text_.line_text(logical.line);

  std::size_t indent = 0;
  while (indent < content.size() && (content[indent] == ' ' || content[indent] == '\t')) {
    ++indent;
  }
  std::string insertion = "\n";
  insertion.append(content.substr(0, indent));

  // 花括号后自动再缩进一级（主流编辑器行为；`}` 只在行首才反缩进）
  std::size_t before_cursor = carets_.primary().caret - text_.line_begin(logical.line);
  if (before_cursor > 0 && before_cursor <= content.size()) {
    const char previous = content[before_cursor - 1];
    if (previous == '{' || previous == '(' || previous == '[') {
      insertion.append("  ");
    }
  }

  // "在 `}` 前回车"：新行缩进到 `}` 的上一级
  std::size_t after_cursor = before_cursor;
  if (after_cursor < content.size() && content[after_cursor] == '}') {
    insertion = "\n";
    if (indent >= 2) {
      insertion.append(content.substr(0, indent - 2));
    } else {
      insertion.append(content.substr(0, indent));
    }
  }

  insert_text(insertion);
}

auto CodeEditor::word_bounds(std::size_t index) const -> std::pair<std::size_t, std::size_t> {
  const auto& content = text_.text();
  if (content.empty()) {
    return {0, 0};
  }
  const std::size_t clamped = std::min(index, content.size());

  // 若点在词中间，取该词；否则取右侧的词（与双击选词语义一致）
  std::size_t begin = clamped;
  while (begin > 0 && is_word_char(content[begin - 1])) {
    begin = utf8_prev(content, begin);
  }
  std::size_t end = clamped;
  while (end < content.size() && is_word_char(content[end])) {
    end = utf8_next(content, end);
  }
  if (begin == end) {
    // 不在词上：取右侧连续的非空白
    end = clamped;
    while (end < content.size() && content[end] != ' ' && content[end] != '\t' &&
           content[end] != '\n') {
      end = utf8_next(content, end);
    }
    begin = clamped;
  }
  return {begin, end};
}

void CodeEditor::scroll_cursor_into_view() {
  ensure_geometry_for_layout();
  const auto mapper = make_mapper();
  const float y = mapper.logical_line_y(mapper.offset_to_logical(carets_.primary().caret).line);
  const float line_height = layout_.line_height();
  const float viewport_h = bounds_.height - kEditorInsetY * 2.0F;
  if (viewport_h <= 0.0F) {
    return;  // 还没布局
  }
  if (y < scroll_.y) {
    scroll_.y = y;
  } else if (y + line_height > scroll_.y + viewport_h) {
    scroll_.y = y + line_height - viewport_h;
  }
  // 水平方向：让光标所在列可见
  const auto point = mapper.offset_to_point(carets_.primary().caret);
  const float viewport_w = content_width();
  if (viewport_w > 0.0F) {
    if (point.x < scroll_.x) {
      scroll_.x = point.x;
    } else if (point.x + layout_.char_width() > scroll_.x + viewport_w) {
      scroll_.x = point.x + layout_.char_width() - viewport_w;
    }
  }
  clamp_scroll();
}

auto CodeEditor::visible_row_count() const -> std::size_t {
  ensure_geometry_for_layout();
  const float viewport_h = bounds_.height - kEditorInsetY * 2.0F;
  if (viewport_h <= 0.0F || layout_.line_height() <= 0.0F) {
    return 1;
  }
  return std::max<std::size_t>(1, static_cast<std::size_t>(viewport_h / layout_.line_height()));
}

auto CodeEditor::first_visible_logical_line() const -> std::size_t {
  ensure_geometry_for_layout();
  const std::size_t row = layout_.row_at_y(scroll_.y);
  return layout_.row(row).logical_line;
}

// ————————————————————————————— 键盘 —————————————————————————————

auto CodeEditor::handle_key(const RenderContext& context, const Event& event) -> bool {
  (void)context;
  const std::string& key = event.key;
  const bool extend = event.shift;

  // Alt+↑/↓：移行。**必须排在 Ctrl 分支之前**——这组键不带 ctrl，
  // 落到无修饰分支会被当成普通方向键（"文本没动、光标移了一行"，最难反推）。
  if (event.alt && !event.ctrl && (key == "ArrowUp" || key == "ArrowDown")) {
    if (read_only_) {
      return false;
    }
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
      if (read_only_) {
        return true;
      }
      if (!has_selection()) {
        return true;
      }
      copy_selection_to_clipboard();
      delete_selection();
      notify_change();
      return true;
    }
    if (key == "v" || key == "V") {
      if (read_only_) {
        return true;
      }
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
    if (key == "d" || key == "D") {
      (void)select_next_occurrence();
      return true;
    }
    if (key == "/") {
      (void)toggle_comment();
      return true;
    }
    if (key == "Home") {
      carets_.set_primary_caret_offset(0);
      carets_.set_primary_anchor(extend ? carets_.primary().anchor : carets_.primary().caret);
      scroll_cursor_into_view();
      return true;
    }
    if (key == "End") {
      carets_.set_primary_caret_offset(text_.size());
      carets_.set_primary_anchor(extend ? carets_.primary().anchor : carets_.primary().caret);
      scroll_cursor_into_view();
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
    // 未识别的 Ctrl 组合：**放行冒泡**（Ctrl+S 保存等全局快捷键要有落点）
    return false;
  }

  if (key == "Enter") {
    insert_newline();
  } else if (key == "Tab") {
    // 只读时 Tab 必须放行——否则焦点会被永久扣住（Tab/Shift+Tab 都没响应）
    if (read_only_) {
      return false;
    }
    if (event.shift) {
      // Shift+Tab = 反缩进。**无选区时也要能反缩进**（不能退化成"插入缩进"）
      if (has_selection()) {
        indent_selection(true);
      } else {
        const auto mapper = make_mapper();
        const auto logical = mapper.offset_to_logical(carets_.primary().caret);
        const std::size_t line_begin = text_.line_begin(logical.line);
        const std::size_t saved_column = carets_.primary().caret - line_begin;
        carets_.set_primary(CaretState{line_begin + text_.line_text(logical.line).size(), line_begin});
        indent_selection(true);
        carets_.set_primary_bare(std::min(line_begin + (saved_column > 1 ? saved_column - 2 : 0), text_.size()));
      }
    } else if (has_selection()) {
      indent_selection(false);
    } else {
      // 缩进单位：`insert_spaces` 为真时插空格（默认），否则插一个 `\t`。
      // 缩进宽度由宿主的 `set_indent_unit` 决定（默认 4 个空格）。
      insert_text(insert_spaces_ ? indent_unit_ : std::string{"\t"});
    }
  } else if (key == "Backspace") {
    (void)erase_backward_multi();
  } else if (key == "Delete") {
    erase_forward();
  } else if (key == "ArrowLeft") {
    move_horizontal(-1, extend);
  } else if (key == "ArrowRight") {
    move_horizontal(1, extend);
  } else if (key == "ArrowUp") {
    move_vertical(-1, extend);
  } else if (key == "ArrowDown") {
    move_vertical(1, extend);
  } else if (key == "Home") {
    smart_home(extend);
  } else if (key == "End") {
    move_to_line_edge(true, extend);
  } else if (key == "PageUp" || key == "PageDown" || key == "Pageup" || key == "Pagedown") {
    // 翻页 = 光标按可见行数移动（**先移光标再滚动**，顺序反了会互相拉回）
    const bool down = key == "PageDown" || key == "Pagedown";
    const std::size_t rows = visible_row_count() > 1 ? visible_row_count() - 1 : 1;
    const auto mapper = make_mapper();
    const auto visual = mapper.logical_to_visual(mapper.offset_to_logical(carets_.primary().caret));
    std::size_t target = down ? visual.line + rows : (visual.line > rows ? visual.line - rows : 0);
    target = std::min(target, layout_.visual_row_count() - 1);
    const auto target_logical = mapper.visual_to_logical(VisualPosition{target, visual.column});
    carets_.set_primary_caret_offset(mapper.logical_to_offset(target_logical));
    if (!extend) {
      carets_.set_primary_anchor(carets_.primary().caret);
    }
    scroll_cursor_into_view();
  } else if (key == "Escape") {
    // Esc：先收起多光标（只留主光标）；已经只有一个时清选区。
    // 这是主流编辑器的一致语义：Esc 是"退出当前模式/取消选择"的逐级退。
    if (carets_.has_multiple()) {
      carets_.remove_secondary();
    } else {
      clear_selection();
    }
  } else {
    return false;  // 未认识的裸键：放行冒泡
  }

  scroll_cursor_into_view();
  return true;
}

// ————————————————————————————— 鼠标与滚轮 —————————————————————————————

auto CodeEditor::index_at_point(math::Point point) const -> std::size_t {
  ensure_geometry_for_layout();
  const float body_left = content_left();
  const float content_top = bounds_.y + kEditorInsetY;

  // 点落在行号槽里 → 视为行首（行号槽点击会先被 Gutter 判掉，这里是兜底）
  const float local_x = point.x - body_left + scroll_.x;
  const float local_y = point.y - content_top + scroll_.y;

  const auto mapper = make_mapper();
  const std::size_t visual_row = mapper.y_to_visual_row(local_y);
  const std::size_t column = mapper.x_to_column(visual_row, std::max(0.0F, local_x));
  return mapper.logical_to_offset(mapper.visual_to_logical(VisualPosition{visual_row, column}));
}

auto CodeEditor::logical_line_at_y(float y) const -> std::size_t {
  ensure_geometry_for_layout();
  const float local_y = y - bounds_.y - kEditorInsetY + scroll_.y;
  const auto mapper = make_mapper();
  return layout_.row(mapper.y_to_visual_row(local_y)).logical_line;
}

auto CodeEditor::on_event(const RenderContext& context, Event& event) -> bool {
  switch (event.kind) {
    case EventKind::MouseDown: {
      ensure_geometry_for_layout();
      // 右键：上下文菜单（先于滚动条判定——右键在滚动条上也不该启动拖拽）
      if (event.button == 2) {
        if (on_context_menu) {
          on_context_menu(event.position);
        }
        return true;
      }
      // 点击行号槽：交给 Gutter 各列判（谁画的谁认）
      const float gutter_width = left_gutter_width();
      if (gutter_width > 0.0F && event.position.x < bounds_.x + gutter_width) {
        const std::size_t logical_line = logical_line_at_y(event.position.y);
        const std::size_t visual_row = make_mapper().logical_to_visual(
            LogicalPosition{logical_line, 0}).line;
        if (gutter_.hit_test(event.position.x - bounds_.x, visual_row)) {
          return true;
        }
        // 没被任何列消费 → 选中整行（行号槽点击的通行语义）
        carets_.set_primary(CaretState{carets_.primary().anchor + text_.line_text(logical_line).size(), text_.line_begin(logical_line)});
        selecting_ = true;
        return true;
      }
      // 右侧槽：与左槽同一套语义，只是 x 从右边缘算起。
      const float right_w = right_gutter_width();
      if (right_w > 0.0F && event.position.x >= bounds_.x + bounds_.width - right_w) {
        const std::size_t logical_line = logical_line_at_y(event.position.y);
        const std::size_t visual_row =
            make_mapper().logical_to_visual(LogicalPosition{logical_line, 0}).line;
        // `hit_test` 的 x 相对**该槽左缘**
        const float local_x = event.position.x - (bounds_.x + bounds_.width - right_w);
        if (right_gutter_.hit_test(local_x, visual_row)) {
          return true;
        }
        carets_.set_primary(CaretState{carets_.primary().anchor +
                                           text_.line_text(logical_line).size(),
                                       text_.line_begin(logical_line)});
        selecting_ = true;
        return true;
      }
      // **Alt+点击 = 加一个光标**（VSCode / IDEA 约定，用户明确指定）
      //
      // 关键是**不清除已有光标**：这是它与普通点击的唯一差别。
      // 已在同位置的光标不会被重复添加（`CaretModel::add` 会拒）。
      if (event.alt && !event.ctrl) {
        const std::size_t offset = index_at_point(event.position);
        (void)add_caret(offset, true);
        if (on_cursor_change) {
          on_cursor_change();
        }
        return true;
      }
      // **Ctrl+点击 = 跳转**（交给宿主做"跳到定义"），**不加光标**、不动光标。
      //
      // 为何吞掉这次点击而不是"先移光标再回调"：移光标会写一次选择，
      // 而跳转成功后宿主换文件、编辑器重装文本——那一次选择既无意义，
      // 又会在跳转失败（无定义）时白留下一个光标位移。
      if (event.ctrl && on_ctrl_click) {
        on_ctrl_click(index_at_point(event.position));
        return true;
      }
      // 滚动条优先：两条滚动条都**不能落到"移光标"分支**上——
      // 拖滚动条是"看另一个地方"，把光标一起挪走是错的。
      const auto v_track = v_scroll_bar_rect();
      if (v_track.width > 0.0F && v_track.contains(event.position)) {
        const auto thumb = v_scroll_thumb_rect();
        v_dragging_ = true;
        v_drag_offset_ = thumb.contains(event.position) ? event.position.y - thumb.y
                                                        : thumb.height * 0.5F;
        apply_v_scroll_drag(event.position.y);
        return true;
      }
      const auto h_track = h_scroll_bar_rect();
      if (h_track.height > 0.0F && h_track.contains(event.position)) {
        const auto thumb = h_scroll_thumb_rect();
        h_dragging_ = true;
        h_drag_offset_ = thumb.contains(event.position) ? event.position.x - thumb.x
                                                        : thumb.width * 0.5F;
        apply_h_scroll_drag(event.position.x);
        return true;
      }
      // 普通点击：**重置为单个光标**（主流语义：点一下就是"只这里一个光标"）
      carets_.reset(CaretState{index_at_point(event.position), index_at_point(event.position)});
      if (event.button == 0 || event.button == 1) {
        selecting_ = true;
      }
      scroll_cursor_into_view();
      // 点击移动了光标 → 必须重绘（同 `MouseMove` 的理由：改数据 ≠ 重绘）
      mark_dirty();
      record_damage_rect(bounds_);
      if (on_cursor_change) {
        on_cursor_change();
      }
      return true;
    }
    case EventKind::DoubleClick: {
      const std::size_t index = index_at_point(event.position);
      const auto [begin, end] = word_bounds(index);
      carets_.set_primary(CaretState{end, begin});
      mark_dirty();   // 选中了一个词 → 选区要立刻显出来
      record_damage_rect(bounds_);
      if (on_cursor_change) {
        on_cursor_change();
      }
      return true;
    }
    case EventKind::TripleClick: {
      const std::size_t logical_line = logical_line_at_y(event.position.y);
      carets_.set_primary(CaretState{carets_.primary().anchor + text_.line_text(logical_line).size(), text_.line_begin(logical_line)});
      mark_dirty();   // 选中整行 → 同上
      record_damage_rect(bounds_);
      if (on_cursor_change) {
        on_cursor_change();
      }
      return true;
    }
    case EventKind::MouseMove: {
      // 拖拽选择用 `selecting_` 而非 `event.button`——Win32 的 WM_MOUSEMOVE
      // 不携带按键状态（后端恒传 0），按 button 判定在真窗口永远不触发。
      if (selecting_) {
        // ## 拖动选择必须**每次移动都重绘**
        //
        // 这套事件处理只改数据（`carets_` / `scroll_`），不改数据就没人标脏；
        // 曾经这里只调 `set_primary_caret_offset` + `scroll_cursor_into_view`
        // ——两者都**不标脏**，于是选区要等到别的原因触发重绘才显现，
        // 表现就是"拖动时没反应，松开鼠标才一下全出来"。
        //
        // 位置有变才标脏：`index_at_point` 在鼠标停留同一点时会反复算出同一偏移，
        // 无条件标脏会让"按住不动"也每帧重绘（白白吃掉帧预算）。
        const std::size_t next = index_at_point(event.position);
        const bool caret_moved = next != carets_.primary().caret;
        carets_.set_primary_caret_offset(next);
        const float scroll_before_x = scroll_.x;
        const float scroll_before_y = scroll_.y;
        scroll_cursor_into_view();
        const bool scrolled = scroll_.x != scroll_before_x || scroll_.y != scroll_before_y;
        if (caret_moved || scrolled) {
          mark_dirty();
          // 与 `Wheel` 同一口径：选区/光标变化会改变**整个可视区**的像素
          // （旧选区要擦掉、新选区要画上、可能还滚了），按整块 bounds 上报。
          record_damage_rect(bounds_);
        }
        if (on_cursor_change) {
          on_cursor_change();
        }
        return true;
      }
      if (h_dragging_) {
        apply_h_scroll_drag(event.position.x);
        return true;
      }
      if (v_dragging_) {
        apply_v_scroll_drag(event.position.y);
        return true;
      }
      // 悬停行（行背景高亮用）
      const auto line = static_cast<int>(logical_line_at_y(event.position.y));
      if (line != hover_line_) {
        hover_line_ = line;
      }

      // 滚动条按需显形：指针进/出滚动条区域时只标脏、重建重绘。
      //
      // 为何要 `mark_dirty`：状态变了而不标脏，画面要等到下一次
      // 其它原因（打字/滚动）才更新——表现为“快速划过时有时显有时不显”。
      const bool v_hover = last_v_bar_rect_.contains(event.position);
      const bool h_hover = last_h_bar_rect_.contains(event.position);
      if (v_hover != v_bar_hovered_ || h_hover != h_bar_hovered_) {
        v_bar_hovered_ = v_hover;
        h_bar_hovered_ = h_hover;
        mark_dirty();
        record_damage_rect(bounds_);   // 滚动条在边缘，局部 damage 会漏一半
      }
      return false;   // 不消费：让祖先也收到（普通悬停语义）
    }
    case EventKind::MouseUp:
    case EventKind::Click:
      selecting_ = false;
      // **必须清滚条拖拽位**：不清的话释放后指针一动仍然 `apply_*_scroll_drag`，
      // 表现为“拖动释放了但滚动条还跟着指针跑”（实测用户报的第一个现象）。
      // 注意**不清 hover**：松开时指针还在滚动条上，那时应当继续显形。
      v_dragging_ = false;
      h_dragging_ = false;
      mark_dirty();   // 拖动→非拖动要换一档颜色
      return false;   // 不吞：Click 的激活语义照常走
    case EventKind::HoverOut:
    case EventKind::WindowLeave:
      // 指针离开元素/窗口：滚动条回到隐形。
      //
      // 两个事件都要接：`HoverOut` 是元素级（指针移到别的控件），
      // `WindowLeave` 是窗口级（指针滑出整个窗口，此时不会再有任何
      // `MouseMove` 到达，只靠 `HoverOut` 清不掉会留下“幽灵滚动条”）。
      if (v_bar_hovered_ || h_bar_hovered_) {
        v_bar_hovered_ = false;
        h_bar_hovered_ = false;
        mark_dirty();
        record_damage_rect(bounds_);
      }
      return false;
    case EventKind::Wheel: {
      const float step = context.theme.metrics().wheel_step > 0.0F
                             ? context.theme.metrics().wheel_step
                             : 48.0F;
      const float before_y = scroll_.y;
      const float before_x = scroll_.x;
      if (event.shift) {
        scroll_.x = std::max(0.0F, scroll_.x - event.wheel_delta * step);
      } else {
        scroll_.y = std::max(0.0F, scroll_.y - event.wheel_delta * step);
      }
      clamp_scroll();
      // **必须标脏 + 报 damage**：只 `mark_dirty` 时实测滚轮后画面完全不变
      // （`record_damage` 在 `paint_margin_hint < 0` 时会认为"不需整帧"）。
      // 滚动会改变**整个可视区**的像素，所以按整块 bounds 上报是正确口径。
      if (scroll_.x != before_x || scroll_.y != before_y) {
        mark_dirty();
        record_damage_rect(bounds_);
        reposition_gutter_buttons();
        // **必须通知宿主**：差异视图靠 `on_scroll` 做两侧同步。
        // 之前这里没调，于是滚轮滚一侧、另一侧完全不动（实测）。
        if (on_scroll) {
          on_scroll();
        }
      }
      return true;
    }
    case EventKind::TextInput:
      if (event.text.empty()) {
        return false;
      }
      if (!preedit_.empty()) {
        preedit_.clear();
      }
      // 自动配对：只在**单光标**时走（多光标下沿线各自配对会让整份文本乱掉，
      // 而且 IDEA 同样不在多光标时做自动配对）。
      if (auto_pairs_ && !carets_.has_multiple() && insert_with_pairs(event.text)) {
        return true;
      }
      // 多光标：每个光标处都插入（单光标时 `insert_text_multi` 转发给 `insert_text`）
      (void)insert_text_multi(event.text);
      return true;
    case EventKind::ImeComposition:
      // 预编辑串只是**显示态**：不进文本、不进撤销栈
      if (preedit_ == event.text) {
        return true;
      }
      preedit_ = event.text;
      preedit_cursor_ = event.preedit_cursor;
      return true;
    case EventKind::KeyDown: {
      // 未识别的键返回 false 冒泡（全局快捷键/焦点环由此获得落点）
      //
      // ⚠ `handle_key` 只改数据（`carets_` / `scroll_`），**不标脏**。
      // 所以"键盘移动光标要不要重绘"必须在这里统一回答——否则光标位置对了、
      // 画面不动（与拖拽选择是同一类缺陷：改数据 ≠ 重绘）。
      // 只处理成功时才标脏：未识别的键放行冒泡，不该引起重绘。
      const std::size_t caret_before = carets_.primary().caret;
      const float scroll_before_x = scroll_.x;
      const float scroll_before_y = scroll_.y;
      const bool handled = handle_key(context, event);
      if (handled && (carets_.primary().caret != caret_before || scroll_.x != scroll_before_x ||
                      scroll_.y != scroll_before_y)) {
        mark_dirty();
        record_damage_rect(bounds_);
      }
      return handled;
    }
    default:
      return false;
  }
}

}  // namespace st::ui
