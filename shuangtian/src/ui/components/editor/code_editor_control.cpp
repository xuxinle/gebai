
// ─────────────────────────────────────────────────────────────────────
// 控制通道：属性面 + 动作面
//
// 智能体通过这两个面读写编辑器（`set`/`get`/`invoke`）。它们的本质是
// **一份对外契约**：声明的名字就要能读能写，否则"认了但落不上"。
// ─────────────────────────────────────────────────────────────────────

#include "st/ui/components/editor/code_editor.hpp"

#include <format>
#include <optional>
#include <string>

namespace st::ui {

namespace {

/// 整数 → 字符串（行/列/滚动这类）。
auto to_string(std::size_t value) -> std::string { return std::to_string(value); }

/// 浮点 → 字符串（滚动偏移取整到像素）。
///
/// 名字不同（`to_string_px`）而**不重载**：若叫 `to_string(float)`，
/// `std::size_t` 会隐式转 `float` 命中它，`-Werror=conversion` 当场报错。
auto to_string_px(float value) -> std::string {
  // float → 整数必须显式转（正是本函数存在的原因：属性面给整数像素）
  return std::to_string(static_cast<long long>(value));   // lint-allow: L17 同上
}

/// 字符串 → 整数（解析失败返回 fallback）。
auto parse_size(std::string_view text, std::size_t fallback) -> std::size_t {
  try {
    return static_cast<std::size_t>(std::stoull(std::string{text}));
  } catch (...) {
    return fallback;
  }
}

}  // namespace

auto CodeEditor::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "text") {
    return text_.text();
  }
  if (name == "line_count") {
    return to_string(text_.line_count());
  }
  if (name == "language") {
    return language_;
  }
  if (name == "read_only") {
    return std::string{read_only_ ? "true" : "false"};
  }
  if (name == "cursor") {
    return to_string(carets_.primary().caret);
  }
  if (name == "cursor_line") {
    return to_string(cursor_line());
  }
  if (name == "cursor_column") {
    return to_string(cursor_column());
  }
  if (name == "selection_begin") {
    return to_string(carets_.primary().selection_begin());
  }
  if (name == "selection_end") {
    return to_string(carets_.primary().selection_end());
  }
  if (name == "selected_text") {
    return selected_text();
  }
  // `selection` 为 `"begin:end"` 形式（控制通道旧契约，`select_all` 后可回读）
  if (name == "selection") {
    return to_string(carets_.primary().selection_begin()) + ":" +
           to_string(carets_.primary().selection_end());
  }
  // 视口类属性（控制通道契约）：首可见行 / 可见行数 / 行总数
  if (name == "first_visible_line") {
    return to_string(layout_.row_at_y(scroll_.y));
  }
  if (name == "visible_lines") {
    const float viewport = bounds_.height - kEditorInsetY * 2.0F;
    const float lh = layout_.line_height();
    if (lh <= 0.0F) {
      return std::string{"0"};
    }
    return to_string(static_cast<std::size_t>(viewport / lh) + 1);
  }
  if (name == "lines") {
    return to_string(text_.line_count());
  }
  // `scroll` 为 `"x,y"` 复合形式
  if (name == "scroll") {
    return to_string_px(scroll_.x) + "," +
           to_string_px(scroll_.y);
  }
  if (name == "indent_guides") {
    return std::string{indent_guides_ ? "true" : "false"};
  }
  if (name == "auto_pairs") {
    return std::string{auto_pairs_ ? "true" : "false"};
  }
  if (name == "insert_spaces") {
    return std::string{insert_spaces_ ? "true" : "false"};
  }
  if (name == "show_line_numbers") {
    return std::string{show_line_numbers_ ? "true" : "false"};
  }
  if (name == "mirror_gutter") {
    return std::string{mirror_gutter_ ? "true" : "false"};
  }
  if (name == "scroll_beyond_last_line") {
    return std::string{scroll_beyond_last_line_ ? "true" : "false"};
  }
  if (name == "first_visible_line") {
    return std::to_string(first_visible_line());
  }
  if (name == "last_visible_line") {
    return std::to_string(last_visible_line());
  }
  if (name == "caret_offset_x") {
    return std::to_string(caret_offset_x());
  }
  if (name == "diagnostic_count") {
    return std::to_string(diagnostics_data_.size());
  }
  if (name == "severity_here") {
    // 光标所在行最严重的一级（0 = 无）
    const auto pos = text_.line_column(std::min(carets_.primary().caret, text_.size()));
    return std::to_string(severity_on_line(pos.first + 1));
  }
  if (name == "font_debug") {
    // 诊断用：字号链路的三环——主题快照基准 / style_ 里的值 / 同步记录值。
    // “字体发虚”类问题常常是这三者不一致（实际生效字号被某个旧值抢占），
    // 而单看一个 `font_size` 回读分不出是哪一环错了。
    return std::format("snapshot={:.2f}|style={:.2f}|synced={:.2f}|scale={:.2f}|final={:.2f}|override={:.2f}",
                       static_cast<double>(theme_snapshot_.font_base),
                       static_cast<double>(style_.font_size),
                       static_cast<double>(synced_style_font_),
                       static_cast<double>(font_scale_),
                       static_cast<double>(font_size()),
                       static_cast<double>(font_size_override_));
  }
  if (name == "cursor_geom") {
    // 诊断：`cursor_at` 依赖的两个"上一帧缓存"矩形（滚动条）与两侧槽宽。
    // 排查"所有位置都返回同一种光标"时，先看这几个数——若某个矩形覆盖整块，
    // 它就会吞掉后面的所有分支。
    return std::format("v_bar={},{},{},{} h_bar={},{},{},{} left_w={:.0f} right_w={:.0f}",
                       last_v_bar_rect_.x, last_v_bar_rect_.y, last_v_bar_rect_.width,
                       last_v_bar_rect_.height, last_h_bar_rect_.x, last_h_bar_rect_.y,
                       last_h_bar_rect_.width, last_h_bar_rect_.height,
                       static_cast<double>(left_gutter_width()),
                       static_cast<double>(right_gutter_width()));
  }
  if (name == "cursor_name") {
    // 诊断：`cursor_at` 在**给定点**返回什么光标（控制通道没有"读鼠标指针"的面，
    // 而"gutter 按钮上的指针对不对"必须可断言——否则只能靠人盯着看）。
    // 参数由 `set cursor_probe` 给（"x,y"，屏幕坐标），这里只报名字。
    switch (cursor_probe_result_) {
      case MouseCursor::Hand: return std::string{"hand"};
      case MouseCursor::Text: return std::string{"text"};
      case MouseCursor::Scroll: return std::string{"scroll"};
      case MouseCursor::ResizeH: return std::string{"resize_h"};
      case MouseCursor::ResizeV: return std::string{"resize_v"};
      case MouseCursor::Move: return std::string{"move"};
      case MouseCursor::Crosshair: return std::string{"crosshair"};
      case MouseCursor::NotAllowed: return std::string{"not_allowed"};
      default: return std::string{"arrow"};
    }
  }
  if (name == "scrollbar_state") {
    // 诊断用：`v:<idle|hover|drag>|h:<idle|hover|drag>|v_hover:0/1|...`
    //
    // 滚动条是**始终可见的三档颜色**（静默淡 / 悬浮中 / 拖动实），
    // 不是显/隐两态。这三档是否按预期工作靠肉眼看截图难判（无头下还得
    // 驱动悬停），所以把内部状态做成可回读的数。
    const auto label = [](bool hovered, bool dragging) -> const char* {
      if (dragging) return "drag";
      if (hovered) return "hover";
      return "idle";
    };
    std::string out;
    out.append("v:").append(label(v_bar_hovered_, v_dragging_));
    out.append("|h:").append(label(h_bar_hovered_, h_dragging_));
    out.append("|v_hover:").append(v_bar_hovered_ ? "1" : "0");
    out.append("|h_hover:").append(h_bar_hovered_ ? "1" : "0");
    out.append("|v_drag:").append(v_dragging_ ? "1" : "0");
    out.append("|h_drag:").append(h_dragging_ ? "1" : "0");
    return out;
  }
  if (name == "bracket_levels") {
    // 诊断用：首行每个括号 token 及其 `bracket_level`，串成 `ch:level|...`。
    //
    // 为何需要它：彩虹括号是否生效，靠肉眼看截图会误判——曾把 `punctuation`
    // 的单一紫色当成"彩虹已生效"。深度必须是**可回读的数据**。
    std::string out;
    if (!line_tokens_.empty() && text_.line_count() > 0) {
      const auto content = text_.line_text(0);
      for (const auto& token : line_tokens_.front()) {
        if (token.bracket_level == 0) {
          continue;
        }
        const auto end = std::min(token.end, content.size());
        if (token.begin >= end) {
          continue;
        }
        if (!out.empty()) {
          out.push_back('|');
        }
        out.append(content.substr(token.begin, end - token.begin));
        out.push_back(':');
        out.append(std::to_string(token.bracket_level));
      }
    }
    return out;
  }
  // 诊断用：滚条拖拽位。用于验证“释放后是否真的清了拖拽位”。
  if (name == "dragging") {
    if (v_dragging_) return std::string{"v"};
    if (h_dragging_) return std::string{"h"};
    return std::string{"none"};
  }
  // 诊断/验收用：缩进线的实测数据（块数 + 光标所在块）。
  if (name == "indent_guide_count") {
    return std::to_string(indent_model_.guides().size());
  }
  if (name == "caret_indent_guide") {
    const auto line = make_mapper().offset_to_logical(carets_.primary().caret).line;
    const auto* guide = indent_model_.deepest_guide_at(line);
    if (guide == nullptr) {
      return std::string{"none"};
    }
    return std::to_string(guide->start_line) + ":" + std::to_string(guide->end_line) + "@" +
           std::to_string(guide->indent_level);
  }
  // 诊断/验收用：实际会画的线（列@行），已应用“该列有字符就跳过”。
  if (name == "indent_guide_paint") {
    std::string out;
    for (const auto& guide : indent_model_.guides()) {
      out += std::format("@{}[{}..{}", guide.indent_level, guide.start_line + 1,
                         guide.end_line - 1);
      // 列出该块内**因列有字符而跳过**的行
      std::string skipped;
      for (std::size_t line = guide.start_line + 1; line < guide.end_line; ++line) {
        if (column_has_char_at(line, guide.indent_level)) {
          if (!skipped.empty()) skipped += ",";
          skipped += std::to_string(line);
        }
      }
      if (!skipped.empty()) out += " skip:" + skipped;
      out += "] ";
    }
    return out;
  }
  if (name == "caret_count") {
    return to_string(carets_.size());
  }
  if (name == "wrap_mode") {
    switch (layout_.wrap_mode()) {
      case WrapMode::Char:
        return std::string{"char"};
      case WrapMode::Word:
        return std::string{"word"};
      case WrapMode::None:
      default:
        return std::string{"none"};
    }
  }
  if (name == "find_match_count") {
    return to_string(find_matches_.size());
  }
  if (name == "scroll_x") {
    return to_string_px(scroll_.x);
  }
  if (name == "scroll_y") {
    return to_string_px(scroll_.y);
  }
  if (name == "font_size") {
    return to_string_px(font_size());
  }
  if (name == "indent_unit") {
    return indent_unit_;
  }
  return Element::get_property(name);
}

auto CodeEditor::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "text") {
    // **控制通道写入要触发 `on_change`**（与 `set_text` 的区别就在这里：
    // 那是程序化装载，这是外部写入，宿主需要知道内容变了）
    text_.set_text(std::string{value});
    carets_.reset(0);
    scroll_ = math::Point{};
    lines_.clear_all();
    line_tokens_.clear();
    geometry_dirty_ = true;
    refresh_find_after_edit();
    notify_change();
    return true;
  }
  if (name == "language") {
    set_language(std::string{value});
    return true;
  }
  if (name == "read_only") {
    set_read_only(value == "true" || value == "1");
    return true;
  }
  if (name == "show_line_numbers") {
    set_show_line_numbers(value == "true" || value == "1");
    return true;
  }
  if (name == "cursor_probe") {
    // 诊断入口：给一个屏幕坐标，记录 `cursor_at` 的结果供 `cursor_name` 回读。
    const auto comma = value.find(',');
    if (comma == std::string_view::npos) {
      return false;
    }
    const auto parse = [](std::string_view s) {
      try {
        return std::stof(std::string{s});
      } catch (...) {
        return 0.0F;
      }
    };
    cursor_probe_result_ = cursor_at(
        math::Point{parse(value.substr(0, comma)), parse(value.substr(comma + 1))});
    return true;
  }
  if (name == "mirror_gutter") {
    set_mirror_gutter(value == "true" || value == "1");
    return true;
  }
  if (name == "scroll_beyond_last_line") {
    set_scroll_beyond_last_line(value == "true" || value == "1");
    return true;
  }
  if (name == "indent_guides") {
    set_indent_guides(value == "true" || value == "1");
    return true;
  }
  if (name == "auto_pairs") {
    set_auto_pairs(value == "true" || value == "1");
    return true;
  }
  if (name == "insert_spaces") {
    set_insert_spaces(value == "true" || value == "1");
    return true;
  }
  if (name == "cursor") {
    set_cursor_index(parse_size(value, 0));
    return true;
  }
  if (name == "selection_begin" || name == "selection_end") {
    const auto parsed = parse_size(value, 0);
    if (name == "selection_begin") {
      const auto end = carets_.primary().selection_end();
      set_selection(parsed, end);
    } else {
      const auto begin = carets_.primary().selection_begin();
      set_selection(begin, parsed);
    }
    return true;
  }
  if (name == "selection") {
    // 格式与 getter 同口径：`begin:end`（与 `selection_begin`/`_end` 两个
    // 独立属性互补：一次写回读到的整对，避免两次写入之间的中间态）。
    const auto colon = value.find(':');
    if (colon == std::string_view::npos) {
      return false;   // 格式不对：拒绝（比默默当成 0 好）
    }
    set_selection(parse_size(value.substr(0, colon), 0),
                  parse_size(value.substr(colon + 1), 0));
    return true;
  }
  if (name == "wrap_mode") {
    if (value == "char") {
      set_wrap_mode(WrapMode::Char);
    } else if (value == "word") {
      set_wrap_mode(WrapMode::Word);
    } else {
      set_wrap_mode(WrapMode::None);
    }
    return true;
  }
  if (name == "scroll_x" || name == "scroll_y") {
    const auto parsed = static_cast<float>(parse_size(value, 0));
    const float before_x = scroll_.x;
    const float before_y = scroll_.y;
    if (name == "scroll_x") {
      scroll_.x = parsed;
    } else {
      scroll_.y = parsed;
    }
    clamp_scroll();
    if (scroll_.x != before_x || scroll_.y != before_y) {
      // 与滚轮路径同一口径：标脏 + 报 damage（只改 `scroll_` 的话画面不动），
      // 并**触发 `on_scroll`**——差异视图就是靠它做两侧同步的。
      // 之前这里直接改成员，于是程序化滚动既不重绘、也不通知宿主，
      // 表现为"设了 scroll 属性、画面和对面都不动"。
      mark_dirty();
      record_damage_rect(bounds_);
      if (on_scroll) {
        on_scroll();
      }
    }
    return true;
  }
  if (name == "font_size") {
    set_font_size(static_cast<float>(parse_size(value, 0)));
    return true;
  }
  if (name == "indent_unit") {
    set_indent_unit(std::string{value});
    return true;
  }
  return Element::set_property(name, value);
}

auto CodeEditor::property_names() const -> std::vector<std::string_view> {
  // 只列**可写**属性（只读的在 `readonly_property_names()`）。
  // 两者不能重叠：同一名字既声明可写又声明只读是自相矛盾的契约
  //（回归：`tests/ui_component_contract_test.cpp` 的
  //  `contract_property_name_lists_are_well_formed`）。
  return {"text",          "line_count",   "lines",        "language",
          "read_only",     "cursor",       "cursor_line",  "cursor_column",
          "selection_begin", "selection_end", "selection",  "selected_text",
          "caret_count",   "wrap_mode",    "find_match_count",
          "scroll",        "scroll_x",     "scroll_y",
          "visible_lines", "font_size",    "indent_unit",  "indent_guides",
          "show_line_numbers", "mirror_gutter", "auto_pairs", "insert_spaces",
          "dragging",     "scroll_beyond_last_line",
          // 诊断探针（写一个坐标、读 `cursor_name`）：它不是业务属性，
          // 但控制通道的 set 只认 `property_names()`，所以要登记在这里。
          "cursor_probe"};
}

auto CodeEditor::readonly_property_names() const -> std::vector<std::string_view> {
  // 只读 = **纯查询**（诊断与内部状态回读）。写它们没有意义，但它们是观测入口
  //（缩进线是否生效、字体链路对不对、滚动条当前哪一档），所以留在属性面上。
  return {"first_visible_line", "last_visible_line", "caret_offset_x",
          "indent_guide_count", "caret_indent_guide", "indent_guide_paint",
          "diagnostic_count",   "severity_here",     "bracket_levels",
          "scrollbar_state",    "font_debug",        "cursor_name",
          "cursor_geom"};
}

auto CodeEditor::invoke_action(std::string_view action, std::string_view argument) -> bool {
  if (action == "focus") {
    // 聚焦由 UiRoot 负责（`set_focused` 是唯一入口），这里只报"已收到"
    return true;
  }
  if (action == "select_all") {
    select_all();
    return true;
  }
  // 动作面等价于 `set text=<参数>`（控制通道旧契约：`invoke("code","set_text","abc")`）
  if (action == "set_text") {
    set_text(std::string{argument});
    return true;
  }
  if (action == "clear_selection") {
    clear_selection();
    return true;
  }
  if (action == "copy") {
    copy_selection_to_clipboard();
    return true;
  }
  if (action == "cut") {
    if (read_only_) {
      return true;
    }
    copy_selection_to_clipboard();
    if (has_selection()) {
      delete_selection();
      notify_change();
    }
    return true;
  }
  if (action == "paste") {
    insert_text(paste_text_from_clipboard());
    return true;
  }
  if (action == "undo") {
    return undo();
  }
  if (action == "redo") {
    return redo();
  }
  if (action == "line_number_map") {
    // 诊断/验收用：按 `step` 生成稀疏行号（模拟统一差异视图的合并行号）。
    // 参数格式 `start:step`；空参数 = 清除转换器。
    if (argument.empty()) {
      set_line_number_converter({});
      return true;
    }
    const auto colon = argument.find(':');
    if (colon == std::string_view::npos) {
      return false;
    }
    const std::size_t start = parse_size(argument.substr(0, colon), 1);
    const std::size_t step = parse_size(argument.substr(colon + 1), 1);
    if (step == 0) {
      return false;
    }
    // 本侧第 N 行 → start + (N-1)*step
    set_line_number_converter([start, step](std::size_t line) -> std::size_t {
      return start + (line - 1) * step;
    });
    return true;
  }
  if (action == "goto_line") {
    goto_line(parse_size(argument, 1));
    return true;
  }
  if (action == "insert") {
    insert_text(argument);
    return true;
  }
  if (action == "comment") {
    return toggle_comment();
  }
  if (action == "find") {
    (void)set_find(std::string{argument});
    return true;
  }
  if (action == "find_next") {
    return find_next(false);
  }
  if (action == "find_previous") {
    return find_next(true);
  }
  if (action == "replace") {
    return replace_current(argument);
  }
  if (action == "replace_all") {
    (void)replace_all(argument);
    return true;
  }
  if (action == "add_caret") {
    return add_caret(parse_size(argument, carets_.primary().caret));
  }
  if (action == "remove_secondary_carets") {
    remove_secondary_carets();
    return true;
  }
  if (action == "select_all_occurrences") {
    (void)select_all_occurrences();
    return true;
  }
  return Element::invoke_action(action, argument);
}

}  // namespace st::ui
