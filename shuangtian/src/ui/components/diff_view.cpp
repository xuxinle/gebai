#include "st/ui/components/diff_view.hpp"

#include "st/ui/components/button.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "st/math/geometry.hpp"
#include "st/core/string.hpp"   // parse_u64（逐行暂存的动作参数解析）
#include "st/text/text.hpp"
#include "st/ui/element.hpp"
#include "st/ui/line_layout.hpp"
#include "st/ui/theme.hpp"

namespace st::ui {

namespace {

/// 分隔条高度（`@@ … @@` 那一行）。比代码行略高：它是一条带注释的带子，
/// 与行号/代码同高会显得「又多了一行代码」。
constexpr float kSeparatorHeight{22.0f};
/// 头部高度（路径 + 增删统计）。
constexpr float kHeaderHeight{26.0f};
/// 操作栏的右内边距与按钮间距/尺寸。
///
/// 按钮比摘要文字矮一些（`kHeaderHeight - 8`）：它属于“工具条”而不是“标题”，
/// 与内容拉开一档才不显得挤。
constexpr float kHeaderPadding{8.0f};
constexpr float kToolbarGap{6.0f};

/// 分隔条左右的视觉边距（圆角底的边距；命中区仍是整行宽）。
constexpr float kSeparatorInset{6.0f};
/// 与 `CodeEditor` 的 `kTopPadding` 同值：算分隔条 y 时要和编辑器内容原点对齐。
/// 两处若漂移，分隔条会与它标注的那一块**错开若干像素**（而它看着仍然"有条"）。
constexpr float kEditorTopPadding{4.0f};
/// 缩略条的上下内边距（轨道不贴到 body 边缘）。
constexpr float kOverviewInset{4.0f};
/// 缩略条里改动短横的高度。比行高细得多：它是“分布示意”，不是正文。
/// 取 2px：20 处改动在 600px 轨道里各占 3px 时就“连成一条虚线”，
/// 看着像滚动条而不是分布图（实测截图就是这个观感）。
constexpr float kOverviewMarkHeight{2.0f};
/// 中缝拖动条的命中宽度（比视觉线宽得多，否则抓不住）。
constexpr float kSplitHitWidth{10.0f};
/// 缩略条最小可拖高度：长文件里可见比很小，再小就抓不住了。
constexpr float kOverviewMinBox{12.0f};
/// 缩略条与右栏竖向滚动条之间的间隙（避让热区冲突）。
constexpr float kOverviewScrollbarGap{14.0f};

}  // namespace

DiffView::DiffView() = default;
DiffView::~DiffView() = default;

void DiffView::set_diff(const text::FileDiff& diff) {
  // **内容真的变了才处理**：声明式宿主每帧都调 `set_diff`，而无条件重建会把
  // 两栏的滚动位置与光标当场抹掉（用户在阅读，画面却自己跳回开头）。
  // 比较成本可忽（差异结构 + 行文本），而“以为没变”会让视图停在旧内容上。
  if (diff_ == diff) return;
  diff_ = diff;
  current_hunk_ = diff_.hunks.empty() ? kNoHunk : 0;
  // ⚠ **不在这里置“首次定位”**：`set_diff` 也会被“右栏编辑后自动重算”调到，
  // 而那时把视口拽回第一处等于：用户正在打第 200 行，画面每 180ms 跳回第 1 行。
  // “打开就跳第一处”由宿主在**真的打开**时显式调 `request_focus_first_hunk()`。
  rebuild();
  push_to_editors();
  mark_layout_dirty();
}

void DiffView::set_texts(std::string_view old_text, std::string_view new_text) {
  set_diff(text::make_file_diff(old_text, new_text));
}

void DiffView::set_full_texts(std::string old_full, std::string new_full, std::string path,
                              bool keep_numbers) {
  // 两侧全文（含路径）一致 ⇒ 无变化（声明式每帧都会调，不能无条件重建）。
  if (full_file_ && full_old_ == old_full && full_new_ == new_full && full_path_ == path &&
      keep_numbers_ == keep_numbers) {
    return;
  }
  full_file_ = true;
  keep_numbers_ = keep_numbers;
  full_old_ = std::move(old_full);
  full_new_ = std::move(new_full);
  full_path_ = std::move(path);
  // 差异结构从**这两段全文**现算：整文件模式下的“新旧”只能是它们自己，
  // 不能吃宿主的 `diff_`（那个可能来自另一对文本，例如暂存区↔工作区）。
  diff_ = text::make_file_diff(full_old_, full_new_);
  // 路径只用于摘要展示（`summary()` 优先读 `diff_` 的路径，这里补上）。
  diff_.old_path = full_path_;
  diff_.new_path = full_path_;
  current_hunk_ = diff_.hunks.empty() ? kNoHunk : 0;
  rebuild();
  push_to_editors();
  // **重算后重新落实“该停在哪一块”**：`push_to_editors` 会把新文本推给编辑器，
  // 而两栏文本变了就意味着滚动位置得重新算（`replace_text_keep_state` 保留的是
  // 旧文本的滚动——切文件时那个值属于另一个文件，必须丢掉）。
  //
  // 为何不能只靠 `arrange` 里的消费：`set_full_texts` 之后宿主会调
  // `request_focus_first_hunk()`，那时 `bounds_` 可能已是旧值 → 立即滚会算出 0。
  // 统一在这里把待办与当前块重新对齐（`arrange` 里只负责真正滚）。
  if (!diff_.hunks.empty()) pending_scroll_hunk_ = current_hunk_;
  mark_layout_dirty();
}

void DiffView::commit_side_edit(bool new_side, std::string_view logical) {
  // **编辑闭环的同帧入口**：把用户刚敲的文本写进快照并立即重算差异。
  //
  // 为何需要它（2026-11-06）：编辑回调（`on_text_edit`）交给宿主的是“当前逻辑文本”，
  // 宿主写进自己的成员后靠 `State` 触发**下一次重组**才 `set_full_texts`。那段窗口里
  // 快照比编辑器旧一步——界面于是会有一帧“差异没跟着变”。把重算收在这里，
  // “改了就重算”是**同一次调用内**完成的。
  //
  // ⚠ **不重推文本**：调用方（编辑器自己）刚改完，此时再 `push_to_editors()` 会
  // 把重建出的显示行（带对齐填充）写回去，光标会被夹到另一行（正是那条老缺陷的形态）。
  // 所以这里只做：快照 → 差异 → 重建 → 装饰/配置，**跳过文本推送**。
  if (!full_file_) return;   // 差异块模式没有“两端全文”可改（右栏也编辑不了）
  std::string updated(logical);
  if (new_side ? full_new_ == updated : full_old_ == updated) return;
  if (new_side) {
    full_new_ = std::move(updated);
  } else {
    full_old_ = std::move(updated);
  }
  diff_ = text::make_file_diff(full_old_, full_new_);
  diff_.old_path = full_path_;
  diff_.new_path = full_path_;
  if (diff_.hunks.empty()) {
    current_hunk_ = kNoHunk;
  } else if (current_hunk_ == kNoHunk || current_hunk_ >= diff_.hunks.size()) {
    current_hunk_ = 0;
  }
  rebuild();
  // 只刷新装饰与配置面（不推文本，见上面的警告）。
  if (left_ != nullptr) left_->set_line_decorations(old_side_.marks);
  if (right_ != nullptr) {
    right_->set_line_decorations(layout_ == DiffLayout::SideBySide
                                     ? new_side_.marks
                                     : std::vector<CodeEditor::LineDecoration>{});
  }
  apply_editor_config();
  mark_layout_dirty();
}

void DiffView::clear() {
  diff_ = text::FileDiff{};
  current_hunk_ = kNoHunk;
  rebuild();
  push_to_editors();
  mark_layout_dirty();
}

void DiffView::set_layout(DiffLayout layout) {
  if (layout_ == layout) return;
  layout_ = layout;
  rebuild();
  push_to_editors();
  // 内联模式下右栏隐藏 → 它不该可写（否则用键盘 Tab 能聚焦到一个看不见的编辑器）。
  if (right_ != nullptr) {
    right_->set_read_only(read_only_ || layout_ != DiffLayout::SideBySide);
  }
  mark_layout_dirty();
}

void DiffView::set_show_line_numbers(bool value) {
  if (show_line_numbers_ == value) return;
  show_line_numbers_ = value;
  apply_editor_config();
  mark_layout_dirty();
}

void DiffView::set_disabled_lines(std::vector<std::size_t> old_lines,
                                  std::vector<std::size_t> new_lines) {
  const auto normalize = [](std::vector<std::size_t>& lines) {
    std::ranges::sort(lines);
    lines.erase(std::unique(lines.begin(), lines.end()), lines.end());
  };
  normalize(old_lines);
  normalize(new_lines);
  if (old_lines == disabled_old_ && new_lines == disabled_new_) return;
  disabled_old_ = std::move(old_lines);
  disabled_new_ = std::move(new_lines);
  rebuild();
  push_to_editors();
  mark_layout_dirty();
}

void DiffView::set_read_only(bool value) {
  if (read_only_ == value) return;
  read_only_ = value;
  // 具体到每一栏的只读位由 `apply_editor_config` 统一算（左栏看 `allow_left_edit_`，
  // 右栏看并列/内联）——这里不另写一套，以免两处口径分叉。
  //
  // **不碰文本**：本函数是声明式宿主每帧都会调的“配置面”接口，
  // 而重建快照可能落后于用户刚打的字（见 `apply_editor_config` 的说明）。
  apply_editor_config();
}

void DiffView::set_font_size(float size) {
  font_size_ = size;
  const float applied = size > 0.0f ? size : -1.0f;
  if (left_ != nullptr) left_->set_font_size(applied);
  if (right_ != nullptr) right_->set_font_size(applied);
  mark_layout_dirty();
}

auto DiffView::line_count(bool new_side) const -> std::size_t {
  return new_side ? new_side_.lines : old_side_.lines;
}

auto DiffView::summary() const -> std::string {
  std::string path = diff_.new_path.empty() ? diff_.old_path : diff_.new_path;
  if (path.empty()) path = diff_.old_path;
  if (path.empty() && diff_.hunks.empty()) return "无差异";
  std::string out = path;
  if (diff_.binary) return out + "  （二进制文件，无逐行差异）";
  if (diff_.added) {
    out += "  （新增文件）";
  } else if (diff_.deleted) {
    out += "  （删除文件）";
  } else if (diff_.renamed) {
    out += std::format("  （重命名自 {}）", diff_.old_path);
  }
  out += std::format("  +{} −{}", diff_.additions, diff_.deletions);
  if (!diff_.message.empty()) out += "  · " + diff_.message;
  return out;
}

auto DiffView::is_disabled(const std::vector<std::size_t>& list, std::size_t number) -> bool {
  return number != 0 && std::ranges::binary_search(list, number);
}

void DiffView::rebuild() {
  old_side_ = Side{};
  new_side_ = Side{};
  separator_rows_.clear();
  if (layout_ == DiffLayout::Unified) {
    rebuild_unified();
  } else if (full_file_) {
    rebuild_side_by_side_full();
  } else {
    rebuild_side_by_side();
  }
}

void DiffView::rebuild_side_by_side_full() {
  // 整文件并列：**先按行切成两份表**，再逐行推进。
  //
  // 算法与差异块模式同构（块内仍用 `build_rows` 配对），差别只在“块与块之间”：
  // 差异块模式直接跳到下一块（中间的行不显示），而整文件模式要**把中间的行补上**——
  // 那正是“编辑器与对比一体”的意思：看到的是整份文件，改动只是其中的标记。
  const auto split_lines = [](const std::string& text) {
    std::vector<std::string_view> out;
    std::size_t begin = 0;
    const auto push_trimmed = [&](std::size_t from, std::size_t to) {
      // **去掉行尾 `\r`**：CRLF 文件里每一行都带它，而 `text::diff_hunks` 比的是
      // 去掉后的语义行——两边口径不一致时，块内的行显示干净、块间的上下文行带着
      // 不可见的 `\r`，自动对比就会把它们判成改动（实测：整篇一片红）。
      while (to > from && (text[to - 1] == '\r' || text[to - 1] == '\n')) --to;
      out.push_back(std::string_view(text).substr(from, to - from));
    };
    for (std::size_t index = 0; index < text.size(); ++index) {
      if (text[index] == '\n') {
        push_trimmed(begin, index);
        begin = index + 1;
      }
    }
    // 末尾没有换行的最后一段也是内容；而**空文本**不该多出一行空行。
    if (begin < text.size() || text.empty()) push_trimmed(begin, text.size());
    return out;
  };
  const std::vector<std::string_view> old_lines = split_lines(full_old_);
  const std::vector<std::string_view> new_lines = split_lines(full_new_);

  std::size_t old_cursor = 0;   // 下一个未消费的旧侧行（0 起）
  std::size_t new_cursor = 0;   // 下一个未消费的新侧行

  const auto append_context = [&](std::size_t old_upto, std::size_t new_upto) {
    // 块前纯上下文：两侧行号同步递进（差异算法保证这两段行数一致）。
    while (old_cursor < old_upto && new_cursor < new_upto) {
      begin_row(old_side_, old_cursor + 1, CodeEditor::LineMark::None, old_lines[old_cursor],
                /*gutter_bar=*/false, {}, /*real=*/true);
      begin_row(new_side_, new_cursor + 1, CodeEditor::LineMark::None, new_lines[new_cursor],
                /*gutter_bar=*/false, {}, /*real=*/true);
      ++old_cursor;
      ++new_cursor;
    }
  };

  for (std::size_t h = 0; h < diff_.hunks.size(); ++h) {
    const text::DiffHunk& hunk = diff_.hunks[h];
    // `old_start/new_start` 是 1 起；块内部的上下文行也算在块里，
    // 所以块**实际占用**的起点要按 `context` 回退——不过 `diff_hunks` 的
    // `old_start` 已经是“含上下文的第一行”（统一 diff 口径），直接用即可。
    const std::size_t old_begin = hunk.old_count == 0 ? hunk.old_start : hunk.old_start - 1;
    const std::size_t new_begin = hunk.new_count == 0 ? hunk.new_start : hunk.new_start - 1;
    append_context(std::min(old_begin, old_lines.size()), std::min(new_begin, new_lines.size()));

    // `hunk_rows` **总是**记（它是导航与 `current_hunk_line` 的依据，与画不画分隔条无关）。
    old_side_.hunk_rows.push_back(old_side_.lines + 1);
    new_side_.hunk_rows.push_back(new_side_.lines + 1);
    if (show_separators_) {
      separator_rows_.push_back(old_side_.lines + 1);
      const std::string header =
          std::format("@@ -{},{} +{},{} @@{}", hunk.old_start, hunk.old_count, hunk.new_start,
                      hunk.new_count, hunk.section.empty() ? std::string{} : " " + hunk.section);
      begin_row(old_side_, CodeEditor::kNoNumber, CodeEditor::LineMark::None, header,
                  /*gutter_bar=*/false, {}, /*real=*/false);
      begin_row(new_side_, CodeEditor::kNoNumber, CodeEditor::LineMark::None, {},
                  /*gutter_bar=*/false, {}, /*real=*/false);
    }

    const std::vector<text::DiffRow> rows = text::build_rows(hunk, h);
    for (const text::DiffRow& row : rows) {
      {
        const bool present = row.left >= 0;
        const text::DiffLine* line =
            present ? &hunk.lines[static_cast<std::size_t>(row.left)] : nullptr;
        const bool show = line != nullptr;
        CodeEditor::LineMark mark = CodeEditor::LineMark::Filler;
        if (show) {
          mark = line->kind == text::DiffLineKind::Removed ? CodeEditor::LineMark::Removed
                                                          : CodeEditor::LineMark::None;
        }
        begin_row(old_side_, show ? line->old_line : (keep_numbers_ ? old_cursor + 1 : 0), mark,
                  show ? line->text : std::string_view{}, false,
                  show ? line->inline_old : std::vector<std::pair<std::size_t, std::size_t>>{},
                  /*real=*/show);
        if (show) old_cursor = std::max(old_cursor, static_cast<std::size_t>(line->old_line));
      }
      {
        const bool present = row.right >= 0;
        const text::DiffLine* line =
            present ? &hunk.lines[static_cast<std::size_t>(row.right)] : nullptr;
        const bool show = line != nullptr;
        CodeEditor::LineMark mark = CodeEditor::LineMark::Filler;
        if (show) {
          mark = line->kind == text::DiffLineKind::Added ? CodeEditor::LineMark::Added
                                                        : CodeEditor::LineMark::None;
        }
        begin_row(new_side_, show ? line->new_line : (keep_numbers_ ? new_cursor + 1 : 0), mark,
                  show ? line->text : std::string_view{}, false,
                  show ? line->inline_new : std::vector<std::pair<std::size_t, std::size_t>>{},
                  /*real=*/show);
        if (show) new_cursor = std::max(new_cursor, static_cast<std::size_t>(line->new_line));
      }
    }
  }
  // 末尾剩余（最后一个块之后的行）。
  append_context(old_lines.size(), new_lines.size());
}

auto DiffView::split_lines_of(std::string_view text) -> std::vector<std::string_view> {
  // 切行的一个口径：去掉行尾 `\r`。
  //
  // CRLF 文件里每一行都带它，而 `diff_hunks` 比的是去掉后的语义行——
  // 两边口径不一致时，块内的行看着干净、块间的上下文行带着不可见的 `\r`，
  // 自动对比就会把它们判成改动（实测：整篇一片红）。
  std::vector<std::string_view> out;
  std::size_t begin = 0;
  const auto push = [&](std::size_t from, std::size_t to) {
    while (to > from && (text[to - 1] == '\r' || text[to - 1] == '\n')) --to;
    out.push_back(text.substr(from, to - from));
  };
  for (std::size_t index = 0; index < text.size(); ++index) {
    if (text[index] == '\n') {
      push(begin, index);
      begin = index + 1;
    }
  }
  // 末尾没有换行的最后一段也是内容；而**空文本**不该多出一行空行。
  if (begin < text.size() || text.empty()) push(begin, text.size());
  return out;
}

auto DiffView::logical_text(bool new_side) const -> std::string {
  const Side& side = new_side ? new_side_ : old_side_;
  // 从**当前编辑器里的文本**取行：它才是用户真的在编辑的那份（含新键入的行）。
  //
  // 为何不用 `side.text`：那是**上一次重建**的快照——用户刚打的字不在里面，
  // 自动对比会永远比到旧内容（实测：“改了但加法数不变”）。
  const CodeEditor* editor = new_side ? right_ : left_;
  const std::string& current = editor != nullptr ? editor->text() : side.text;

  // —— 没动过：快照与当前文本逐字节相同 ⇒ `real` 表直接逐行对应 ——
  //
  // 这是**唯一精确**的路径：填充行与真实行一一对上是重建时就知道的事实。
  if (current == side.text) {
    std::string out;
    std::size_t begin = 0;
    std::size_t row = 0;
    const auto append = [&](std::size_t from, std::size_t to) {
      if (row < side.real.size() && side.real[row] == 0) {
        ++row;
        return;
      }
      if (!out.empty()) out.push_back('\n');
      while (to > from && (current[to - 1] == '\r' || current[to - 1] == '\n')) --to;
      out.append(current, from, to - from);
      ++row;
    };
    for (std::size_t index = 0; index < current.size(); ++index) {
      if (current[index] == '\n') {
        append(begin, index);
        begin = index + 1;
      }
    }
    append(begin, current.size());
    return out;
  }

  // —— 动过了：按行级差异把当前行**映射回快照行** ——
  //
  // 为何不能继续按下标筛：`real` 表的行下标属于**快照**，而用户一按回车、
  // 或用控制通道整体重设文本，行数就变了——从那一行起全部错位：
  // 实测右栏只剩最后一行（前四行被当成填充行丢掉了），左栏则“四行全删”。
  //
  // 映射规则（与统一 diff 同构）：
  //  · 两侧保留的行（Context）→ 与快照一一对，沿用它的 `real` 位；
  //  · 只在新侧出现的行（Added）→ **用户新写的**，一律算真实内容；
  //  · 只在快照侧出现的行（Removed）→ 快照行没了，与当前行无关，跳过。
  const std::vector<std::string_view> snapshot = split_lines_of(side.text);
  const std::vector<std::string_view> lines = split_lines_of(current);
  const std::vector<text::DiffHunk> hunks = text::diff_hunks(side.text, current, 0);
  std::vector<char> keep(lines.size(), 1);   // 默认保留（未被任何块覆盖的行）
  std::size_t snapshot_at = 0;               // 下一个未消费的快照行（0 起）
  std::size_t line_at = 0;                   // 下一个未消费的当前行（0 起）
  const auto map_context = [&](std::size_t snapshot_upto, std::size_t line_upto) {
    while (snapshot_at < snapshot_upto && line_at < line_upto) {
      // 填充行随之被筛掉；真实行保留（默认就是 1，这里只负责与快照同步前进）。
      if (snapshot_at < side.real.size() && side.real[snapshot_at] == 0) keep[line_at] = 0;
      ++snapshot_at;
      ++line_at;
    }
  };
  for (const text::DiffHunk& hunk : hunks) {
    // `old_start/new_start` 是 1 起；0 行数的块（纯新增/纯删除）起点已在插入点，不再减 1。
    const std::size_t snapshot_begin =
        hunk.old_count == 0 ? hunk.old_start : hunk.old_start - 1;
    const std::size_t line_begin = hunk.new_count == 0 ? hunk.new_start : hunk.new_start - 1;
    map_context(std::min(snapshot_begin, snapshot.size()), std::min(line_begin, lines.size()));
    for (const text::DiffLine& line : hunk.lines) {
      if (line.kind == text::DiffLineKind::Removed) {
        if (snapshot_at < snapshot.size()) ++snapshot_at;
        continue;
      }
      // Context 行跟着快照走（快照耗完则无参照，保守地保留）；Added 行必然是真实内容。
      if (line.kind == text::DiffLineKind::Context && snapshot_at < side.real.size() &&
          side.real[snapshot_at] == 0) {
        keep[line_at] = 0;
      }
      if (snapshot_at < snapshot.size() && line.kind == text::DiffLineKind::Context) ++snapshot_at;
      if (line_at < lines.size()) ++line_at;
    }
  }
  std::string out;
  for (std::size_t index = 0; index < lines.size(); ++index) {
    if (keep[index] == 0) continue;
    if (!out.empty()) out.push_back('\n');
    out.append(lines[index]);
  }
  return out;
}

void DiffView::begin_row(Side& side, std::size_t number, CodeEditor::LineMark mark,
                           std::string_view text, bool gutter_bar,
  std::vector<std::pair<std::size_t, std::size_t>> inline_ranges, bool real) {
  CodeEditor::LineDecoration decoration;
  decoration.line = side.lines + 1;   // 装饰按**1 起**行号指定
  decoration.mark = mark;
  decoration.number = number;
  decoration.gutter_bar = gutter_bar;
  // 行内改动区间（“这个字改了”）：数据来自 `DiffLine::inline_old`/`inline_new`。
  decoration.inline_ranges = std::move(inline_ranges);
  side.marks.push_back(std::move(decoration));
  // 行分隔符**按“已写过几行”补**，不是看 `text` 是否为空：
  // 第一行就是空行（右栏的分隔行就是这种）时，看 `text.empty()` 会把这一行整个吃掉
  //——右栏从此比左栏少一行，整体上移一行（实测截图）。
  if (side.lines != 0) side.text += '\n';
  side.text += text;
  ++side.lines;
  // 行号表必须与显示行**逐一对应**（它是两栏对齐的权威数据，也是自动化的取样口）。
  // 把它放在这里而不是各调用点：三处调用点各推一次，早晚会漏（实测漏的正是分隔条那一行）。
  side.numbers.push_back(number);
  side.real.push_back(real ? 1 : 0);
}

void DiffView::rebuild_side_by_side() {
  for (std::size_t h = 0; h < diff_.hunks.size(); ++h) {
    const text::DiffHunk& hunk = diff_.hunks[h];
    const std::string header =
        std::format("@@ -{},{} +{},{} @@{}", hunk.old_start, hunk.old_count, hunk.new_start,
                    hunk.new_count, hunk.section.empty() ? std::string{} : " " + hunk.section);
    // 分隔条在两侧**都占一行**（两栏显示行必须一一对应；只占一侧会让后面全错位）。
    separator_rows_.push_back(old_side_.lines + 1);
    // 分隔条**不给行号**（`kNoNumber`）：它不属于任何一侧，不是代码行。
    // 旧写法给 0，而 0 的语义是“用本编辑器自己的行号”——截图里它就显示成了 1。
    begin_row(old_side_, CodeEditor::kNoNumber, CodeEditor::LineMark::None, header,
                  /*gutter_bar=*/false, {}, /*real=*/false);
    // 右栏只占一行高度、**不重复显示 `@@`**（两栏同行本已是同一块的分隔线：
    // 右栏再画一遍会让人以为“右侧也有一段这样的内容”）。
    begin_row(new_side_, CodeEditor::kNoNumber, CodeEditor::LineMark::None, {},
                  /*gutter_bar=*/false, {}, /*real=*/false);
    // `hunk_rows` 存「该块第一行」的 1 起行号（分隔条自己占它上面那一行）。
    old_side_.hunk_rows.push_back(old_side_.lines + 1);
    new_side_.hunk_rows.push_back(new_side_.lines + 1);

    // **成对交错**（`build_rows`）：一次「改动」里的删除行与新增行要占**同一批显示行**
    // （删 3 行、加 1 行 ⇒ 这一段 3 行高，右侧补两行填充）。
    //
    // 这一步做错是**最贵的一类错**：把每个 `DiffLine` 各生成一行（不做配对）会让
    // 两栏从第一处改动起整体错位，于是每个被修改的行都显示成“左侧删 A、右侧加别处的 B”
    // ——而界面上完全看不出是哪一步错了（实测第一次落地的截图就是这样）。
    const std::vector<text::DiffRow> rows = text::build_rows(hunk, h);
    for (const text::DiffRow& row : rows) {
      // —— 左栏（旧侧）——
      {
        const bool present = row.left >= 0;
        const text::DiffLine* line = present ? &hunk.lines[static_cast<std::size_t>(row.left)]
                                             : nullptr;
        // 「禁用」（撤销/压缩提交里的已应用改动）：该侧这一行**不出现**，
        // 而它照样占一行——否则两栏会从这一行起整体错位。
        const bool hidden = line != nullptr && is_disabled(disabled_old_, line->old_line);
        const bool show = line != nullptr && !hidden;
        CodeEditor::LineMark mark = CodeEditor::LineMark::Filler;
        if (show) {
          mark = line->kind == text::DiffLineKind::Removed ? CodeEditor::LineMark::Removed
                                                           : CodeEditor::LineMark::None;
        } else if (hidden) {
          mark = CodeEditor::LineMark::None;   // 藏起来的行：不留填充底（它是“被去掉的”）
        }
        begin_row(old_side_, show ? line->old_line : 0, mark,
                  show ? line->text : std::string_view{}, hidden,
                  show ? line->inline_old : std::vector<std::pair<std::size_t, std::size_t>>{},
                  /*real=*/show);
      }
      // —— 右栏（新侧）——
      {
        const bool present = row.right >= 0;
        const text::DiffLine* line = present ? &hunk.lines[static_cast<std::size_t>(row.right)]
                                             : nullptr;
        const bool hidden = line != nullptr && is_disabled(disabled_new_, line->new_line);
        const bool show = line != nullptr && !hidden;
        CodeEditor::LineMark mark = CodeEditor::LineMark::Filler;
        if (show) {
          mark = line->kind == text::DiffLineKind::Added ? CodeEditor::LineMark::Added
                                                         : CodeEditor::LineMark::None;
        } else if (hidden) {
          mark = CodeEditor::LineMark::None;
        }
        begin_row(new_side_, show ? line->new_line : 0, mark,
                  show ? line->text : std::string_view{}, hidden,
                  show ? line->inline_new : std::vector<std::pair<std::size_t, std::size_t>>{},
                  /*real=*/show);
      }
    }
  }
}

void DiffView::rebuild_unified() {
  for (std::size_t h = 0; h < diff_.hunks.size(); ++h) {
    const text::DiffHunk& hunk = diff_.hunks[h];
    const std::string header =
        std::format("@@ -{},{} +{},{} @@{}", hunk.old_start, hunk.old_count, hunk.new_start,
                    hunk.new_count, hunk.section.empty() ? std::string{} : " " + hunk.section);
    separator_rows_.push_back(old_side_.lines + 1);
    begin_row(old_side_, CodeEditor::kNoNumber, CodeEditor::LineMark::None, header,
                /*gutter_bar=*/false, {}, /*real=*/false);
    old_side_.hunk_rows.push_back(old_side_.lines + 1);
    for (const text::DiffLine& line : hunk.lines) {
      const bool hidden = line.kind == text::DiffLineKind::Removed
                              ? is_disabled(disabled_old_, line.old_line)
                              : is_disabled(disabled_new_, line.new_line);
      if (hidden) continue;
      // 内联：删除行与新增行都照原样出现（没有对齐用的占位行）。
      const bool is_added = line.kind == text::DiffLineKind::Added;
      const std::size_t number = is_added ? line.new_line : line.old_line;
      const CodeEditor::LineMark mark = is_added ? CodeEditor::LineMark::Added
                                                 : (line.kind == text::DiffLineKind::Removed
                                                        ? CodeEditor::LineMark::Removed
                                                        : CodeEditor::LineMark::None);
      begin_row(old_side_, number, mark, line.text, mark != CodeEditor::LineMark::None,
                is_added ? line.inline_new : line.inline_old, /*real=*/true);
    }
  }
}

void DiffView::apply_editor_config() {
  const bool side_by_side = layout_ == DiffLayout::SideBySide;
  // 左栏可写的判据只算一次（两处都用）：内联模式左栏是**唯一**那一栏，它必须可写。
  const bool left_writable = allow_left_edit_;
  if (left_ != nullptr) {
    left_->set_language("diff");
    left_->set_show_line_numbers(show_line_numbers_);
    // ③ 行号靠内：并列时两栏的行号都贴**中缝**（左栏贴右、右栏贴左），
    // 不并列时保持左缘（那是普通编辑器的习惯）。
    left_->set_gutter_side(numbers_inside_ && side_by_side ? CodeEditor::GutterSide::Right
                                                           : CodeEditor::GutterSide::Left);
    left_->set_read_only(read_only_ || !left_writable);
    if (font_size_ > 0.0f) left_->set_font_size(font_size_);
    // 滚动同步：两栏必须一起滚，且不能互相唤醒（见 `sync_scroll_from`）。
    // 接在这里而不是 `arrange`：后者是布局，重复接线在切布局时会把回调覆盖成同一个。
    left_->on_scroll = [this](float, float) { sync_scroll_from(*left_); };
    // 左栏也可写时（空白文本对比：两侧都是用户自己的内容）同样把“变了”交给宿主。
    // 传**逻辑文本**：对齐填充行不是内容，带出去会把整篇当成改动。
    //
    // 两件事同时做，顺序不能反：
    //   ① `commit_side_edit` 就地写快照 + 重算（同帧闭环，差异不再“慢一帧”）；
    //   ② 再通知宿主（宿主往往还要做别的事：标脏、同步 LSP…）。
    if (left_writable) {
      left_->on_change = [this](std::string_view /*text*/) {
        const std::string logical = logical_text(false);
        commit_side_edit(false, logical);
        if (on_left_text_edit) on_left_text_edit(logical);
      };
    } else {
      left_->on_change = nullptr;
    }
    // **接受差异（行内箭头）**：鼠标悬到差异行时，行号变成箭头，
    // 点一下 = 把**左侧这一块推到右侧**。
    //
    // 语义（用户口径，2026-12-08）：箭头画在**源侧**，指向**目标侧**。
    // 左栏的 `»` 就是“把左边这块往右推”，与它看起来的方向完全一致。
    if (accept_hunks_) {
      left_->set_gutter_action(
          [this](std::size_t line) -> std::string {
            if (!accept_hunks_ || !full_file_) return {};
            return hunk_at_line(line, /*new_side=*/false).has_value() ? "\u00BB" : std::string{};
          },
          [this](std::size_t line) -> bool {
            const auto index = hunk_at_line(line, /*new_side=*/false);
            if (!index.has_value()) return false;
            return accept_hunk_to_right(*index);
          });
    } else {
      left_->set_gutter_action(nullptr, nullptr);
    }
  }
  if (right_ != nullptr) {
    // 内联模式右栏不参与：给它空文本（它此时也 `set_visible(false)`）。
    right_->set_language("diff");
    right_->set_show_line_numbers(show_line_numbers_);
    // ③ 行号靠内：右栏的行号本来就在左侧，所以**恒是 Inner 效果**；
    // 关掉 `numbers_inside_` 时改回外缘（右栏贴右）。
    right_->set_gutter_side(numbers_inside_ ? CodeEditor::GutterSide::Left
                                            : CodeEditor::GutterSide::Right);
    // 可编辑的判据：**并列模式**且非只读。内联模式只有左栏在画，右栏不可见也不该可写。
    //
    // ⚠ 两侧都可写场景（空白文本对比）不能靠 `!allow_left_edit_` 反推：
    // 那个位只回答“左栏能不能写”，与右栏无关（当初就是在这里把右栏写死的）。
    right_->set_read_only(read_only_ || !side_by_side);
    if (font_size_ > 0.0f) right_->set_font_size(font_size_);
    right_->on_scroll = [this](float, float) { sync_scroll_from(*right_); };
    // **右栏可编辑**（只读关闭时）：它是「当前内容」那一侧。编辑后交给宿主重算差异
    //（宿主才知道“跟什么比”）。
    //
    // ⚠ 传的是**本组件自己算的逻辑文本**（剔掉了对齐填充行与 `@@` 分隔行），
    // 而不是 `right_->text()`：后者带着那些造出来的行，拿它去比会把整篇算成改动
    //（实测：自动对比一次之后 +39 −283，画面上一片红——那正是这个坑）。
    if (!read_only_ && side_by_side) {
      right_->on_change = [this](std::string_view /*text*/) {
        const std::string logical = logical_text(true);
        commit_side_edit(true, logical);
        if (on_text_edit) on_text_edit(logical);
      };
    } else {
      right_->on_change = nullptr;
    }
    // **接受差异（行内箭头，右栏）**：鼠标悬到差异行时行号变 `«`，
    // 点一下 = 把**右侧这一块推到左侧**。
    //
    // 与左栏对称：箭头画在源侧、指向目标侧。右栏的 `«` 就是“把右边这块往左推”。
    if (accept_hunks_ && side_by_side) {
      right_->set_gutter_action(
          [this](std::size_t line) -> std::string {
            if (!accept_hunks_ || !full_file_) return {};
            return hunk_at_line(line, /*new_side=*/true).has_value() ? "\u00AB" : std::string{};
          },
          [this](std::size_t line) -> bool {
            const auto index = hunk_at_line(line, /*new_side=*/true);
            if (!index.has_value()) return false;
            return accept_hunk(*index);
          });
    } else {
      right_->set_gutter_action(nullptr, nullptr);
    }
  }
}

void DiffView::push_to_editors() {
  const bool side_by_side = layout_ == DiffLayout::SideBySide;
  if (left_ != nullptr) {
    // **保留光标与滚动**：重算会把整栏文本重新合成（带对齐填充行），
    // 而用户正在改的地方必须待在眼皮底下。
    //
    // ⚠ 这里用 `replace_text_keep_state` 而不是 `set_text`：后者语义是“换了一份文档”
    // （光标归 0、滚动回顶、撤销栈清空）——逐键重算时就是“每敲一个字光标跳回行首”。
    //
    // ⚠ 必须把**两份 `real` 表**一起交上去：填充行的数量随重算变化，
    // 只看显示行号会把光标定位到别的行上（实测：跑到当前行倒数第二个字符之后）。
    left_->replace_text_keep_state(old_side_.text, pushed_real_left_, old_side_.real);
    pushed_real_left_ = old_side_.real;
    left_->set_line_decorations(old_side_.marks);
  }
  if (right_ != nullptr) {
    // 同左栏：保留光标与滚动（两份 `real` 表都交，见左栏那段说明）。
    // 内联模式下右栏被清空，它不可见也不可写，位置无所谓。
    right_->replace_text_keep_state(side_by_side ? new_side_.text : std::string{},
                                    pushed_real_right_,
                                    side_by_side ? new_side_.real : std::vector<char>{});
    pushed_real_right_ = side_by_side ? new_side_.real : std::vector<char>{};
    right_->set_line_decorations(side_by_side ? new_side_.marks
                                              : std::vector<CodeEditor::LineDecoration>{});
  }
  // 配置面（语言/行号/只读/字号/回调）每次推完都重算一次：
  // 文本变了可能改变“右栏是否参与”（切布局走的不是本函数）。
  apply_editor_config();
}
auto DiffView::hunk_first_line(std::size_t index, bool new_side) const -> std::size_t {
  const Side& side = new_side ? new_side_ : old_side_;
  if (index >= side.hunk_rows.size()) return 0;
  return side.hunk_rows[index];   // 该块第一行的 1 起行号
}

auto DiffView::step_hunk(int delta) -> std::size_t {
  const std::size_t count = diff_.hunks.size();
  if (count == 0) return kNoHunk;
  std::size_t next = 0;
  if (current_hunk_ == kNoHunk) {
    next = delta >= 0 ? 0 : count - 1;
  } else if (delta >= 0) {
    next = (current_hunk_ + 1) % count;
  } else {
    next = (current_hunk_ + count - 1) % count;
  }
  return goto_hunk(next) ? next : kNoHunk;
}

auto DiffView::goto_hunk(std::size_t index) -> bool {
  if (index >= diff_.hunks.size()) return false;
  current_hunk_ = index;
  // 导航要**先能算出非零偏移**。
  //
  // ⚠ `scroll_to_line` 内部会 `min(…, max_scroll_y())`，而 `max_scroll_y()` 依赖
  // **本组件当前排布**（`bounds_.height`）——构建期调本函数时它还是 0，
  // 于是 `scroll_y_` 被夹回 0：**静默不滚**（用户：“没有自动跳到第一处差异”）。
  // 行高就绪也不够：两个条件都要（行高决定「滚到哪里」，视口高决定「最多滚多少」）。
  if (!line_height_ready() || bounds_.height <= 0.0f) {
    pending_scroll_hunk_ = index;
    mark_dirty();
    return true;
  }
  const auto scroll_to = [this, index](CodeEditor& editor, bool new_side) {
    const std::size_t row = hunk_first_line(index, new_side);
    if (row != 0) editor.scroll_to_line(row);
  };
  if (left_ != nullptr) scroll_to(*left_, false);
  if (layout_ == DiffLayout::SideBySide && right_ != nullptr) scroll_to(*right_, true);
  if (on_hunk_change) on_hunk_change(index);
  mark_dirty();
  return true;
}

/// 行高是否真的量出来了（`scroll_to_line` 能不能算出非零偏移）。
///
/// 为何不能只看 `bounds().height > 0`：那是**本组件**的矩形，它非零不代表内部编辑器
/// 已经把行高算出来了（还没 `measure`/`arrange` 过时行高缓存是 0）。
auto DiffView::line_height_ready() const -> bool {
  if (left_ == nullptr) return false;
  const auto value = left_->get_property("line_height");
  if (!value.has_value()) return false;
  try {
    return std::stof(*value) > 0.0f;
  } catch (...) {
    return false;
  }
}

void DiffView::sync_scroll_from(CodeEditor& source) {
  if (syncing_) return;
  syncing_ = true;
  const float y = source.scroll_offset().y;
  if (layout_ == DiffLayout::SideBySide) {
    CodeEditor* other = (&source == left_) ? right_ : left_;
    if (other != nullptr) {
      // 只同步纵向：两栏内容等行，横向各看各的（长行不该互相绑架）。
      other->set_scroll_offset(other->scroll_offset().x, y);
    }
  }
  syncing_ = false;
  if (on_scroll) on_scroll(y);
}

void DiffView::apply_theme(const Theme& theme) {
  (void)theme;
  // 两侧编辑器是子元素，主题由 `UiRoot` 分别下发；本组件没有自己的颜色状态。
  mark_dirty();
}

void DiffView::measure(const RenderContext& context, const Constraints& constraints) {
  // 差异视图**不收缩**：它要吃掉给它的全部高度（内容可滚动，自然高度没有意义）。
  const float header = show_header_ ? kHeaderHeight : 0.0f;
  const float height = constraints.max_height < kUnbounded ? constraints.max_height : header;
  measured_ = math::Size{constraints.max_width, height};
  (void)context;
}

void DiffView::arrange(const RenderContext& context, math::Rect rect) {
  bounds_ = rect;
  const bool side_by_side = layout_ == DiffLayout::SideBySide;
  const float header_height = show_header_ ? kHeaderHeight : 0.0f;
  const float body_y = rect.y + header_height;
  const float body_height = std::max(0.0f, rect.height - header_height);
  // —— 左右两栏 = 框架 `SplitView` 的两个面板（小地图占最右侧一列） ——
  //
  // 用户口径（2026-12-08）：小地图放最右侧、编辑器外；**中间作为拖动调整宽度**。
  // 拖动**不自己维护**（那是 `SplitView` 的能力：它有 ratio/min_ratio/handle_size，
  // 且自带命中与光标）——组件库已有的东西不应该在业务层再写一遍。
  const float overview_w = show_overview_ ? std::min(overview_width_, rect.width * 0.12f) : 0.0f;
  const float content_w = std::max(0.0f, rect.width - overview_w);
  const float track_h = std::max(0.0f, body_height - kOverviewInset * 2.0f);
  overview_track_ = math::Rect{rect.x + content_w, body_y + kOverviewInset, overview_w, track_h};

  bool left_created = false;
  bool right_created = false;

  // 编辑器**作为 SplitView 的面板子元素**存在（面板就是 children）：
  // `SplitView` 负责两个面板的测量/布局/拖动，本组件不再自己算分栏矩形、
  // 也不再自己处理拖动——那是组件库已有的能力（用户口径：不要自己维护）。
  if (split_ == nullptr) {
    auto owned = std::make_unique<SplitView>(SplitView::Orientation::Horizontal);
    split_ = owned.get();
    split_->set_id("diff-split");
    split_->set_handle_size(6.0f);
    // **常态不画分隔线**（2026-12-08 用户：拖动后中间留了一条黑线）。
    // 两栏本来就靠行号栏分得清；静止时的竖线只是脏。
    // 悬停/拖拽仍会亮出反馈线（由 `SplitView` 自己的判据保证）。
    split_->set_idle_line_visible(false);
    // 初始比例只在**创建时**设一次：之后一律以 SplitView 自己的值为准
    //（它才是拖动的真相源，每帧回写会把用户的拖动抹掉）。
    split_->set_ratio(split_ratio_, /*notify=*/false);
    add_child(std::move(owned));
  }
  // 左栏：没有就现造并**直接接成第一面板**（一次性把所有权交代清楚）。
  if (left_ == nullptr) {
    auto owned = std::make_unique<CodeEditor>();
    left_ = owned.get();
    left_->set_id("diff-left");
    split_->set_first(std::move(owned));
    left_created = true;
  }
  // 右栏：并列模式下需要。
  if (side_by_side && split_->second() == nullptr) {
    auto owned = std::make_unique<CodeEditor>();
    right_ = owned.get();
    right_->set_id("diff-right");
    split_->set_second(std::move(owned));
    right_created = true;
  }
  // 切回内联：右面板**隐藏但保留**（切回来时滚动位置/文本都还在）。
  split_->set_second_hidden(!side_by_side);
  if (right_ != nullptr) right_->set_visible(side_by_side);

  const bool created = left_created || right_created;
  if (created) push_to_editors();

  // 分栏比与最小比例（`SplitView` 负责夹取与拖动）。
  //
  // ⚠ **不能用 `set_ratio(split_ratio_)` 每帧回写**（2026-12-08 实测踩到）：
  // 拖动时 `SplitView` 改的是它自己的 `ratio_`，而这里每帧把旧值推回去，
  // 于是“拖着拖着又弹回中间”——现象就是“分隔线拖不动”。
  // 只在“本组件主动设过”时推一次，其余时间以 SplitView 当前的值为准。
  split_->set_visible(true);
  // 最小比例：给到框架下限（几乎可以拖到贴边）。
  //
  // 早先写 0.2，效果是“拖到 80% 就停住”；用户报“不能连续变化”实际就是
  // 这个 clamp 上限（实测：左栏到 859px 就不再变，而 1074×0.8=859.2）——
  // 不是事件不连续，是可达范围太窄。
  // 0.02 足够宽（左右各留 2% ≈ 21px，还够把滑块拖回来）。
  split_->set_min_ratio(0.02f);
  Constraints split_constraints;
  split_constraints.max_width = content_w;
  split_constraints.max_height = body_height;
  split_constraints.available_width = content_w;
  split_constraints.available_height = body_height;
  split_->measure(context, split_constraints);
  split_->arrange(context, math::Rect{rect.x, body_y, content_w, body_height});
  split_->apply_theme(context.theme);
  // 拖动后把比例回读到本组件（下次重建/切模式保持用户调过的宽度）。
  split_ratio_ = split_->ratio();

  // —— 缩略条（最右侧、编辑器外的一列）——
  overview_box_valid_ = overview_w > 0.0f && track_h > 0.0f;
  // 可见区框：由滚动偏移与内容总高反算。**行数 × 行高 = 内容高**
  //（左栏是整份文件，行高已就绪后才能算；否则框不成立）。
  const std::size_t total_lines = left_ != nullptr ? left_->line_count() : 0U;

  // —— 分隔条位置：由**行高 × 行号**推出，与编辑器绘制同源 ——
  //
  // 不自己算行高（那是编辑器的事）：读它的 `line_height` 属性。两者若各算一遍，
  // 分隔条会与它标注的那一块错开（而它看着仍然"有条"）。
  const auto line_height_of = [](const CodeEditor& editor) -> float {
    const auto value = editor.get_property("line_height");
    if (!value.has_value()) return 0.0f;
    try {
      return std::stof(*value);
    } catch (...) {
      return 0.0f;
    }
  };
  const float line_height = line_height_of(*left_);

  // —— 缩略条的**可见区框**（需要行高，所以排到这里）——
  //
  // 三个量各自的意义：
  //  内容总高 = 总行数 × 行高（整份文件）；
  //  可见高   = 视口高；
  //  框高     = 轨道高 × 可见高 / 内容总高（下限 12px，否则长文件下框小到无法拖）；
  //  框顶     = 轨道高 × 滚动偏移 / 内容总高。
  //
  // ⚠ 本组件**不知道**视口高，它得从子件的 `line_height` + 自身 body 高反推：
  // 视口高就是 body_height（编辑器排满整个 body）。
  if (overview_box_valid_ && line_height > 0.0f) {
    const float content_h = static_cast<float>(total_lines) * line_height;
    const float viewport_h = std::max(1.0f, body_height);
    if (content_h <= viewport_h + 1.0f) {
      // 内容装得下：整条都是可见区，缩略条没有信息量——照样画（见 paint），
      // 但框就是整条（不画“部分”）——调用方靠 `overview_box_` 判断可见比。
      overview_box_ = overview_track_;
    } else {
      const float ratio = viewport_h / content_h;
      const float box_h = std::max(kOverviewMinBox, overview_track_.height * ratio);
      const float max_scroll = std::max(1.0f, content_h - viewport_h);
      const float scrolled = left_ != nullptr ? std::min(left_->scroll_offset().y, max_scroll) : 0.0f;
      const float travel = overview_track_.height - box_h;
      const float box_y = overview_track_.y + (max_scroll > 0.0f ? travel * scrolled / max_scroll : 0.0f);
      overview_box_ = math::Rect{overview_track_.x, box_y, overview_track_.width, box_h};
    }
  } else {
    overview_box_valid_ = false;
  }

  // —— 首次定位到第一个差异（待办，见 `set_auto_focus_first_hunk`）——
  //
  // 必须在这里（行高已经量出来之后）：`scroll_to_line` 乘的就是它。
  // 一次性：消费后清标记，否则用户手动滚开之后每次重排都会被拉回去。
  //
  // ⚠ 不能 `return` 早退：下面要按**新的** `scroll_y` 重算分隔条矩形，
  // 早退会让分隔条停在旧位置的矩形上（看着像“分隔条与内容错开一屏”）。
  if (pending_scroll_hunk_ != kNoHunk && line_height > 0.0f &&
      pending_scroll_hunk_ < diff_.hunks.size()) {
    const std::size_t target = pending_scroll_hunk_;
    pending_scroll_hunk_ = kNoHunk;
    current_hunk_ = target;
    if (left_ != nullptr) {
      const std::size_t row = hunk_first_line(target, false);
      if (row != 0) left_->scroll_to_line(row);
    }
    if (side_by_side && right_ != nullptr) {
      const std::size_t row = hunk_first_line(target, true);
      if (row != 0) right_->scroll_to_line(row);
    }
    if (on_hunk_change) on_hunk_change(target);
  }

  separator_rects_.clear();
  separator_rects_.reserve(separator_rows_.size());
  if (line_height > 0.0f) {
    const float scroll_y = left_->scroll_offset().y;
    for (const std::size_t row : separator_rows_) {
      const float y = body_y + kEditorTopPadding - scroll_y +
                      static_cast<float>(row - 1) * line_height;
      separator_rects_.push_back(math::Rect{
          rect.x + kSeparatorInset, y,
          std::max(0.0f, rect.width - kSeparatorInset * 2.0f), kSeparatorHeight});
    }
  }

  // —— 顶部操作栏的按钮（真实 `Button` 子元素，手摆位置）——
  //
  // 为何手摆：它们不能参与两栏平分（那是编辑器的事），也不在声明式树里。
  // 但**命中与绘制全部走组件自身**——这就是“用真按钮”与“手画矩形”的区别。
  rebuild_toolbar();
  if (show_header_) {
    const float btn_h = kHeaderHeight - 8.0f;
    const float btn_y = rect.y + 4.0f;
    // 按钮方形但**比栏高略宽**：符号（`↑ ↓ »`）是文字，贴着方块边缘会显得拘束。
    const float side = btn_h + 8.0f;
    const auto place_at = [&](Button* button, float left_x) {
      if (button == nullptr || !button->visible()) return;
      Constraints constraints;
      constraints.max_width = side;
      constraints.max_height = btn_h;
      constraints.available_width = side;
      constraints.available_height = btn_h;
      button->measure(context, constraints);
      button->arrange(context, math::Rect{left_x, btn_y, side, btn_h});
      button->apply_theme(context.theme);
    };
    // 布局（2026-12-08 用户口径）：
    //   · **交换**在整条的**水平中心**；
    //   · **上/下差异**靠右，且顺序为 **[↑ 上一个][↓ 下一个]**——
    //     阅读方向自左向右，两个按钮也按“后退→前进”排。
    float right_x = rect.x + rect.width - kHeaderPadding;
    // 从右往左摆：先“下一个”（最右），再“上一个”（它左边）。
    if (toolbar_.next != nullptr && toolbar_.next->visible()) {
      right_x -= side;
      place_at(toolbar_.next, right_x);
      right_x -= kToolbarGap;
    }
    if (toolbar_.prev != nullptr && toolbar_.prev->visible()) {
      right_x -= side;
      place_at(toolbar_.prev, right_x);
      right_x -= kToolbarGap;
    }
    // 交换：绝对居中（不依赖左右两侧已摆了多宽）。
    if (toolbar_.swap != nullptr && toolbar_.swap->visible()) {
      place_at(toolbar_.swap, rect.x + (rect.width - side) * 0.5f);
    }
    toolbar_right_edge_ = right_x;   // 摘要文字到这里为止
  } else {
    toolbar_right_edge_ = rect.x + rect.width - kHeaderPadding;
  }

  // —— 中缝接受按钮（IDEA 的 `»` / `«`）——
  //
  // 位置：**中线**（并列时是两栏交界，内联时是左缘），竖直对齐到该块首行。
  // 两个约束：
  // —— 中缝不再需要几何：接受改走**行内箭头**（`CodeEditor::set_gutter_action`）——
  //
  // 旧实现在这里算两个常驻按钮的矩形。它的问题不只是观感：
  // 中缝位置与行号的对应关系要在这里重算一遍，而重算就要跟着行高/滚动/像素吸附跑，
  // 一旦漂开就是“看上去在那一行、点下去接受的是另一块”。
  // 现在箭头的位置由 `CodeEditor` 自己在画行号时决定（同一口径）。
}

auto DiffView::separator_rect(std::size_t index) const -> math::Rect {
  return index < separator_rects_.size() ? separator_rects_[index] : math::Rect{};
}

void DiffView::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  const Palette& colors = context.theme.colors();
  const TextPort* port = context.text;
  if (show_header_) {
    canvas.fill_rect(math::Rect{bounds_.x, bounds_.y, bounds_.width, kHeaderHeight},
                     raster::Paint::solid(colors.surface_alt), 0.0f);
    // 摘要文字：只占**按钮左侧**剩下的那一块（`arrange` 已把边界算在 `toolbar_right_edge_`）。
    //
    // 按钮**不在这里画**：它们是 `Button` 子元素，由框架自己绘（含悬停/按下态）。
    if (toolbar_has(ToolbarItem::Summary) && port != nullptr) {
      const float size = context.theme.metrics().font_sm;
      const std::string label = summary();
      const float text_y = bounds_.y + layout_line(*port, label, size, kHeaderHeight).origin_y;
      const float room =
          std::max(0.0f, toolbar_right_edge_ - kToolbarGap - (bounds_.x + kHeaderPadding));
      const std::string fitted = port->ellipsize(label, size, room);
      port->draw(canvas, fitted, math::Point{bounds_.x + kHeaderPadding, text_y}, size,
                 diff_.binary ? colors.text_muted : colors.text, text::FontRole::Proportional);
    }
  }

  // 分隔条：`@@ … @@` 那条带子；当前所在的差异块加一道主色竖条。
  //
  // ⚠ 竖条的开关是 `hunk_navigation_`（① 差异导航），而不是“有没有当前块”：
  // 宿主关掉导航时，`current_hunk_` 仍会因用户滚动而变（内部状态），
  // 那时再画强调就成了“关不掉的高亮”。
  for (std::size_t index = 0; index < separator_rects_.size(); ++index) {
    const math::Rect& bar = separator_rects_[index];
    if (bar.y + bar.height < bounds_.y || bar.y > bounds_.y + bounds_.height) continue;
    const bool active = hunk_navigation_ && index == current_hunk_ && current_hunk_ != kNoHunk;
    canvas.fill_rect(bar,
                     raster::Paint::solid(colors.surface_hover.with_alpha_f(active ? 0.9F : 0.5F)),
                     3.0f);
    if (active) {
      canvas.fill_rect(math::Rect{bar.x, bar.y, 3.0f, bar.height},
                       raster::Paint::solid(colors.primary), 1.5f);
    }
  }

  // —— 中缝分隔线 ——
  //
  // 作用（2026-12-08 用户反馈“无差异却看到 1 1”）：行号靠内时，左栏行号贴**右缘**、
  // 右栏贴**左缘**，两个数字隔着中线并列（`… 1 │ 1 …`）；没有分隔线就像“同一个号重复了”。
  //
  // ⚠ 位置必须取**真实栏边界**（`left_` 的右缘），不能算 `bounds_.width * 0.5`
  // （2026-12-08 用户截图：拖动分栏后线留在原处，成了“中间多一条黑线”）。
  // 分栏比例是可拖的，中线早就不在几何中心了。
  if (layout_ == DiffLayout::SideBySide && left_ != nullptr) {
    const math::Rect lb = left_->bounds();
    const float mid_x = lb.x + lb.width;
    const float header_h = show_header_ ? kHeaderHeight : 0.0f;
    const float line_y = bounds_.y + header_h;
    const float line_h = std::max(0.0f, bounds_.height - header_h);
    // **不画在行号数字上**：仅当两栏之间确有可见间隙时才需要它。
    // 行号内侧已经各占一列，挨得够近时线反而是噪点。
    if (right_ != nullptr && right_->bounds().x - mid_x > 1.5f) {
      canvas.fill_rect(math::Rect{mid_x + 0.25f, line_y, 1.0f, line_h},
                       raster::Paint::solid(colors.border.with_alpha_f(0.55F)), 0.0f);
    }
  }

  // —— 中缝不再画常驻按钮（改用**行内箭头**）——
  //
  // 旧做法是在中线常驻 `»` / `«`：几十个差异块时整屏都是箭头，既吵又找不到重点，
  // 而且它不告诉你“这一块属于哪一行”。现在改成 IDEA 的形态：
  // 鼠标悬到哪一行，**行号位置**就变成箭头（见 `CodeEditor::set_gutter_action`）。
  // 中缝保留给当前块的强调竖条（上面那段）。

  // —— 最右侧缩略条（编辑器之外的一列，IDEA 同款）——
  //
  // 三层信息叠在一条窄竖条上：
  //   底：轨道（极淡，让“整体范围”可见）；
  //   中：每个差异一段彩色短横（位置 = 比例映射，颜色区分增/删）；
  //   顶：可见区框（极淡底 + 四边描边，可拖）。
  //
  // 为何要画差异短横而不只是“位置框”：
  // 几千行的文件里，用户真正想知道的是“改动集中在哪一段”——
  // 这是**分布**信息，不是**位置**信息。两者正交，缺一个就不成立。
  if (show_overview_ && overview_box_valid_) {
    canvas.fill_rect(overview_track_, raster::Paint::solid(colors.surface_alt.with_alpha_f(0.55F)),
                     2.0f);
    const std::size_t total = left_ != nullptr ? left_->line_count() : 0U;
    if (total > 0U && !diff_.hunks.empty()) {
      const float span = static_cast<float>(total);
      // 标记**铺满轨道宽**（2026-12-08 用户：地图里看不出差异在哪）。
      //
      // 早先两侧各缩进 3px（想让它“像标注不像分段滚动条”），但轨道本身才
      // 12px 宽——缩完只剩 6px，再叠上半透明的可见区框就看不清了。
      // 小地图的首要职责是“让你看见改动分布”，先保证可读。
      const float inner_w = overview_track_.width;
      const float inner_x = overview_track_.x;
      for (const text::DiffHunk& hunk : diff_.hunks) {
        // 块的纵向范围：用它的**新侧起止行**（并列视图的对齐行号）。
        // 起止相同时（单行改动）给一个最小高度，否则它会被压成 0 像素而看不见。
        const float begin = static_cast<float>(hunk.new_start == 0U ? 1U : hunk.new_start);
        const float end = begin + static_cast<float>(std::max<std::size_t>(hunk.new_count, 1U));
        const float y0 = overview_track_.y +
                         overview_track_.height * std::min(1.0f, (begin - 1.0f) / span);
        const float y1 = overview_track_.y + overview_track_.height * std::min(1.0f, end / span);
        // 单行改动也要**看得见**：最小 3px（2px 在高分屏上会被抹掉）。
        const float mark_h = std::max(3.0f, y1 - y0);
        // 颜色语义：新增=绿、删除=红、两边都有=蓝（主色）。
        //
        // ⚠ 必须用**不透明**色（之前的 0.85 透明度叠在轨道底色上会发灰）：
        // 小地图只有十几像素宽，颜色的辨识度完全靠满强度。
        bool has_add = false;
        bool has_del = false;
        for (const text::DiffLine& line : hunk.lines) {
          if (line.kind == text::DiffLineKind::Added) has_add = true;
          if (line.kind == text::DiffLineKind::Removed) has_del = true;
        }
        const math::Color mark_color =
            (has_add && has_del) ? colors.primary : (has_add ? colors.success : colors.danger);
        canvas.fill_rect(math::Rect{inner_x, y0, inner_w, mark_h}, raster::Paint::solid(mark_color),
                         1.0f);
      }
    }
    // 可见区框（“我现在看到哪一段”）：**中性灰**，不跟差异标记抢颜色。
    //
    // 早先用 `colors.primary`（蓝）与差异标记同色系，于是小地图上出现
    // “灰 / 蓝灰 / 亮蓝”三种都是蓝色深浅，读不出各自的意思（用户实测问过）。
    // 现在分工清楚：
    //   灰（轨道底）= 整份文件的范围；
    //   中性灰（框） = 当前视口；
    //   绿/红/蓝（标记）= 改动（绿=增、红=删、蓝=增+删）。
    canvas.fill_rect(overview_box_,
                     raster::Paint::solid(colors.text_muted.with_alpha_f(0.35f)), 0.0f);
  }
}

auto DiffView::on_event(const RenderContext& context, Event& event) -> bool {
  (void)context;
  // —— 缩略条拖拽（优先于分隔条点击：它在最右侧，意图更明确）——
  //
  // 两种手势：
  //   按在**框内** → 拖动（记住按点与框顶的差，拖起来不跳）；
  //   按在**轨道其他位置** → 跳转（把框中心接到按点）——这是滚动条的惯例。
  if (overview_box_valid_ && (event.kind == EventKind::MouseDown ||
                              event.kind == EventKind::MouseMove ||
                              event.kind == EventKind::MouseUp)) {
    const bool inside_track = overview_track_.contains(event.position);
    const bool inside_box = overview_box_.contains(event.position);
    if (event.kind == EventKind::MouseDown && inside_track) {
      overview_dragging_ = true;
      overview_grab_dy_ = inside_box ? event.position.y - overview_box_.y : overview_box_.height * 0.5F;
      if (!inside_box) {
        // 点轨道空白：直接把视口搬过去（不用先点击再拖，那是两步）。
        scroll_from_overview(event.position.y);
      }
      return true;
    }
    if (event.kind == EventKind::MouseMove && overview_dragging_) {
      scroll_from_overview(event.position.y);
      return true;
    }
    if (event.kind == EventKind::MouseUp && overview_dragging_) {
      overview_dragging_ = false;
      return true;
    }
  }
  // 点击**中缝接受按钮** → 把这块从对侧应用到本侧。
  //
  // 点击分隔条 → 跳到该差异块（「点一下就去那里」是差异视图的基本手势）。
  if (event.kind == EventKind::Click) {
    for (std::size_t index = 0; index < separator_rects_.size(); ++index) {
      if (separator_rects_[index].contains(event.position)) {
        (void)goto_hunk(index);
        return true;
      }
    }
  }
  return false;
}

void DiffView::set_show_overview(bool value) {
  if (show_overview_ == value) return;
  show_overview_ = value;
  mark_layout_dirty();
}

void DiffView::set_toolbar_items(ToolbarItem items) {
  if (toolbar_items_ == items) return;
  toolbar_items_ = items;
  // 按钮是子元素，数量与可见性会变 → 重排。
  mark_layout_dirty();
}

void DiffView::rebuild_toolbar() {
  // 需要哪些按钮：由位掩码 + 组件当前能力共同决定。
  //
  // “能力”指：没有差异块就没有导航；非整文件模式不能交换。
  // 把这些判在这里（而不是画的时候），才能保证“看得见的按钮都能点”。
  //
  // **没有“接受”按钮**：接受的入口是行内箭头（悬停在差异行时行号变箭头）。
  // 顶部那个按钮缺乏“当前块”语义（当前块是滚动出来的而非选中的），容易误点。
  const bool want_prev = show_header_ && toolbar_has(ToolbarItem::Navigation) &&
                         hunk_navigation_ && !diff_.hunks.empty();
  const bool want_swap = show_header_ && toolbar_has(ToolbarItem::Swap) && swappable_ && full_file_;

  const auto ensure = [this](Button*& slot, bool needed, std::string glyph) -> void {
    if (needed && slot == nullptr) {
      // **符号常显、文字靠悬停提示**：工具栏里把标签都写出来会占掉一大段宽度，
      // 而纯图标又没人认得——所以按钮面只用符号，文字走 `set_hint`。
      //
      // 为何用 `label` 放符号而不是 `set_icon`（实测 2026-12-08 用户反馈）：
      // `icon.cpp` 里是 1.5~2px 描边的**线条**图标（chevron 那类），
      // 在 18px 的小方块里显得细而简陋；而 `↑ ↓ ⇄` 这类实心符号
      // 在小尺寸下墨量更足、更清楚——这就是“看着不简陋”的差别。
      auto owned = std::make_unique<Button>(std::move(glyph), Button::Variant::Ghost,
                                            Button::Size::Small);
      slot = owned.get();
      add_child(std::move(owned));
    }
  };
  // 符号取自 Unicode 箭头/符号区（等宽字体都有，不靠 icon 表）。
  ensure(toolbar_.prev, want_prev, "\u2191");    // ↑
  ensure(toolbar_.next, want_prev, "\u2193");    // ↓
  ensure(toolbar_.swap, want_swap, "\u21C4");    // ⇄

  // 可见性随需求变（保留子元素但隐藏，避免频繁 add/remove 引起 id 漂移）。
  const auto show = [](Button* button, bool needed) {
    if (button != nullptr) button->set_visible(needed);
  };
  show(toolbar_.prev, want_prev);
  show(toolbar_.next, want_prev);
  show(toolbar_.swap, want_swap);

  // 回调与悬停提示：`hint` 是框架级的共享气泡（只建一个，逐帧摆位），
  // 不用每个按钮自己造 Tooltip。
  if (toolbar_.prev != nullptr) {
    toolbar_.prev->set_id("diff-prev");
    toolbar_.prev->set_hint("上一处差异");
    toolbar_.prev->on_click = [this] { (void)previous_hunk(); };
  }
  if (toolbar_.next != nullptr) {
    toolbar_.next->set_id("diff-next");
    toolbar_.next->set_hint("下一处差异");
    toolbar_.next->on_click = [this] { (void)next_hunk(); };
  }
  if (toolbar_.swap != nullptr) {
    toolbar_.swap->set_id("diff-swap");
    toolbar_.swap->set_hint("交换两侧");
    toolbar_.swap->on_click = [this] { (void)swap_sides(); };
  }
}

// —— IDEA 式交互的四项开关 ——

void DiffView::set_hunk_navigation(bool value) {
  if (hunk_navigation_ == value) return;
  hunk_navigation_ = value;
  mark_dirty();   // 只影响强调竖条与属性面，不改几何
}

void DiffView::set_swappable(bool value) {
  if (swappable_ == value) return;
  swappable_ = value;
  mark_dirty();
}

void DiffView::set_line_numbers_inside(bool value) {
  if (numbers_inside_ == value) return;
  numbers_inside_ = value;
  // 行号栏贴内后**两侧编辑器的行号位置变了**，而 `CodeEditor` 自己不知道
  // “我是不是并列对比的一半”——由本组件每帧重新推配置（`apply_editor_config`）。
  apply_editor_config();
  mark_layout_dirty();
}

void DiffView::set_accept_hunks(bool value) {
  if (accept_hunks_ == value) return;
  accept_hunks_ = value;
  // 按钮是绘出来的，也要更新命中区（它们随 arrange 一起算）。
  mark_layout_dirty();
}

void DiffView::set_overview_width(float value) {
  // 夹到合理范围：太窄看不见（且命中区抓不住），太宽就是在抢内容区。
  const float clamped = std::clamp(value, 4.0f, 40.0f);
  if (overview_width_ == clamped) return;
  overview_width_ = clamped;
  mark_layout_dirty();
}

// —— IDEA 式交互：接受一块差异 ——

namespace {
/// 把一段文本切成行（去掉行尾 `\r`；末尾无换行也算一行；空文本是一行空行）。
///
/// 与 `DiffView::split_lines_of` 同一口径：两边不一致会在 CRLF 文件上
/// 把未改动的行当成改动。
[[nodiscard]] auto split_into_lines(std::string_view text) -> std::vector<std::string> {
  std::vector<std::string> out;
  std::size_t begin = 0;
  const auto push = [&](std::size_t from, std::size_t to) {
    while (to > from && (text[to - 1] == '\r' || text[to - 1] == '\n')) --to;
    out.emplace_back(text.substr(from, to - from));
  };
  for (std::size_t index = 0; index < text.size(); ++index) {
    if (text[index] == '\n') {
      push(begin, index);
      begin = index + 1;
    }
  }
  if (begin < text.size() || text.empty()) push(begin, text.size());
  return out;
}

[[nodiscard]] auto join_lines(const std::vector<std::string>& lines) -> std::string {
  std::string out;
  for (std::size_t index = 0; index < lines.size(); ++index) {
    if (index > 0) out.push_back('\n');
    out += lines[index];
  }
  return out;
}
}  // namespace

/// 接受一块差异的**共用实现**。
///
/// `to_left` = true：把右侧内容应用到左栏；false：反过来。
/// 两个方向只差“拿谁的行、替谁的行”，组装逻辑同一套——所以只写一遍。
auto DiffView::hunk_at_line(std::size_t line, bool new_side) const
    -> std::optional<std::size_t> {
  if (line == 0) return std::nullopt;
  for (std::size_t index = 0; index < diff_.hunks.size(); ++index) {
    const text::DiffHunk& hunk = diff_.hunks[index];
    // 先看：“本侧”有没有本块的改动行。
    bool side_has_change = false;
    for (const text::DiffLine& item : hunk.lines) {
      if (item.kind != text::DiffLineKind::Added && item.kind != text::DiffLineKind::Removed) {
        continue;
      }
      if ((new_side ? item.new_line : item.old_line) != 0) {
        side_has_change = true;
        break;
      }
    }
    if (side_has_change) {
      // 常规：本侧有改动行 → 落在改动行上才返回。
      for (const text::DiffLine& item : hunk.lines) {
        if (item.kind != text::DiffLineKind::Added && item.kind != text::DiffLineKind::Removed) {
          continue;
        }
        if ((new_side ? item.new_line : item.old_line) == line) return index;
      }
      continue;
    }
    // 本侧无改动行（纯新增/纯删除的对侧）：箭头挂**插入锚点**那行。
    //
    // 锚点算法必须与 `accept_impl` 里完全一致：本块内**本侧上下文行**中，
    // 位于第一个源侧改动行之前的最大行号（`0` = 插到最前，此时第一行可点）。
    std::size_t anchor = 0;
    bool seen_source_change = false;
    for (const text::DiffLine& item : hunk.lines) {
      const bool changed = item.kind == text::DiffLineKind::Added ||
                           item.kind == text::DiffLineKind::Removed;
      const std::size_t side_number = new_side ? item.new_line : item.old_line;
      const std::size_t other_number = new_side ? item.old_line : item.new_line;
      if (changed) {
        if (other_number != 0) seen_source_change = true;
        continue;
      }
      if (!seen_source_change && side_number != 0) anchor = side_number;
    }
    if (anchor == 0 ? line == 1 : line == anchor) return index;
  }
  return std::nullopt;
}

auto DiffView::accept_impl(std::size_t hunk_index, bool to_left) -> bool {
  if (!accept_hunks_ || !full_file_ || hunk_index >= diff_.hunks.size()) return false;
  const text::DiffHunk& hunk = diff_.hunks[hunk_index];

  // 目标侧（被写入的那一侧）与源侧。
  const std::string& target_text = to_left ? full_old_ : full_new_;
  std::vector<std::string> target_lines = split_into_lines(target_text);

  // 目标侧被**替换**的行区间（0 起，半开）。
  //
  // ⚠ 只算**真正改动的行**（Added/Removed），不算上下文行（2026-12-08 实测踩到）。
  // 早先拿“本块所有目标侧行号”的最小/最大算区间，于是 `span` 把上下文行也包了进去，
  // 而 `replacement` 只含源侧内容——长度不匹配 → 接受后行数被改错，
  // 画面会出现“无差异却行号重复”（实际上两侧长度已经不一样了）。
  std::size_t target_first = 0;
  std::size_t target_last = 0;
  bool has_change = false;
  for (const text::DiffLine& line : hunk.lines) {
    if (line.kind != text::DiffLineKind::Added && line.kind != text::DiffLineKind::Removed) {
      continue;   // 上下文行：不动它
    }
    const std::size_t number = to_left ? line.old_line : line.new_line;
    if (number == 0) continue;   // 这一行在目标侧不存在（纯新增/纯删除的对侧）
    if (target_first == 0 || number < target_first) target_first = number;
    if (number > target_last) target_last = number;
    has_change = true;
  }

  // 源侧要搬过来的行——**与目标侧完全同一口径：只取真正改动的行**。
  //
  // ⚠ 这一条是两侧行数不错位的关键（2026-12-08 实测踩到）：
  // 早先源侧取“该侧所有行号”（含 Context），而目标侧只取改动行，于是：
  //   目标侧 span = 1（只换那 1 行改动），源侧 replacement = 2（改动行 + 上下文）
  //   ⇒ 接受后**多出一行**（用户截图：右栏 `YYY/111` 变成 `YYY/111/111`）。
  std::vector<std::pair<std::size_t, std::string_view>> source_rows;
  source_rows.reserve(hunk.lines.size());
  for (const text::DiffLine& line : hunk.lines) {
    if (line.kind != text::DiffLineKind::Added && line.kind != text::DiffLineKind::Removed) {
      continue;   // 上下文行：两侧相同，不搬
    }
    const std::size_t number = to_left ? line.new_line : line.old_line;
    if (number == 0) continue;   // 源侧没有这一行
    source_rows.emplace_back(number, line.text);
  }
  // 按源侧行号排序（`build_rows` 出来的顺序左/右交错，不保证单侧递增）。
  std::sort(source_rows.begin(), source_rows.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });

  std::vector<std::string> replacement;
  replacement.reserve(source_rows.size());
  for (const auto& [number, text] : source_rows) replacement.emplace_back(text);

  // ⚠ 这里**不能**把“源侧没东西”当成“无事可做”（2026-12-08 实测踩到）：
  // 纯新增块（右多出 X）从**左栏**点 “»” 是“左应用到右”，
  // 此时源侧自然无内容，正确语义是**把右栏多的那段删掉**——
  // 早先 `replacement.empty() → return false` 让这个方向彻底失效
  //（看得见箭头、点下去没反应，并且事件落到“移光标”上）。
  // 只有在“两侧都没东西”时才是真的无事可做。
  if (!has_change && replacement.empty()) return false;

  // ## 两种情形，一套算法
  //
  // ① **替换**：目标侧有改动行 → 替掉 `[target_first, target_last]` 那一段。
  // ② **插入**：目标侧**没有**改动行 → 这是“纯新增/纯删除”的对侧,
  //    本侧需要在某个位置**插入**这些行（用户口径："一侧有一侧没有，
  //    纯新增的内容不能插入" → 必须能）。
  //
  // 插入点怎么定（关键，曾靠猜踩过坑）：用本块内**目标侧上下文行**的末行号。
  // 实测数据（`probe_hunk_fields`）：
  //   · 纯新增头部 `old_start=0`，上下文在 1..N → 插到 0（最前）
  //   · 纯新增中间，插点前一个上下文 `old_line=k` → 插到 k（即 k 之后）
  //   · 纯新增尾部，上下文末行 `old_line=N` → 插到 N（末尾）
  // 三种情形统一为：**目标侧上下文行中 < 第一个改动行位置的最大行号**。
  // 因为 `k` 是 1 起的行号，它恰好也就是“k 之后的 0 起下标”，无需±1。
  std::size_t begin = 0;
  std::size_t span = 0;
  if (has_change) {
    begin = target_first - 1;
    span = target_last - target_first + 1;
  } else {
    // 找插入锚：本块内第一个**源侧**改动行之前的最后一个上下文行。
    std::size_t anchor = 0;   // 0 = 插在最前
    bool seen_source_change = false;
    for (const text::DiffLine& line : hunk.lines) {
      const std::size_t source_number = to_left ? line.new_line : line.old_line;
      const std::size_t target_number = to_left ? line.old_line : line.new_line;
      if (line.kind == text::DiffLineKind::Added || line.kind == text::DiffLineKind::Removed) {
        if (source_number != 0) seen_source_change = true;
        continue;
      }
      // 上下文行：只有在还没碰到“源侧改动行”时才推进锚点
      // （之后的上下文行属于块尾，不该再往后挪插入点）。
      if (!seen_source_change && target_number != 0) anchor = target_number;
    }
    begin = std::min(anchor, target_lines.size());
    span = 0;
  }

  // 组装：目标侧前缀 + 源侧那块内容 + 目标侧后缀。
  std::vector<std::string> merged;
  merged.reserve(target_lines.size() + replacement.size());
  const std::size_t safe_begin = std::min(begin, target_lines.size());
  const std::size_t safe_end = std::min(begin + span, target_lines.size());
  for (std::size_t index = 0; index < safe_begin; ++index) merged.push_back(target_lines[index]);
  for (auto& line : replacement) merged.push_back(std::move(line));
  for (std::size_t index = safe_end; index < target_lines.size(); ++index) {
    merged.push_back(target_lines[index]);
  }

  finish_accept(to_left, hunk_index, join_lines(merged));
  return true;
}

auto DiffView::accept_hunk(std::size_t hunk_index) -> bool {
  return accept_impl(hunk_index, /*to_left=*/true);
}

auto DiffView::accept_hunk_to_right(std::size_t hunk_index) -> bool {
  return accept_impl(hunk_index, /*to_left=*/false);
}

void DiffView::finish_accept(bool applied_to_left, std::size_t hunk_index,
                            std::string_view full_text) {
  // 装了回调 → **以宿主为准**（它可能要把结果写盘/暂存，再调 `set_full_texts`）；
  // 没装 → 就地改快照并重算，形成“纯预览也能用”的自闭环。
  if (on_accept_hunk) {
    on_accept_hunk(hunk_index, applied_to_left, full_text);
    return;
  }
  // ⚠ **不能先改 `full_old_`/`full_new_` 再调 `set_full_texts`**（2026-12-08 实测踩到）：
  // 那个函数开头有“两侧全文与已存的相同就摆回”的守卫（声明式宿主每帧都调，
  // 必须摆回），而这里先自己改完再传进去——传的参数与已存的**必然相等**，
  // 于是整个重建被摆回：`diff_` 不重算、编辑器不重推，
  // 而 `accept_impl` 已经 `return true`——症状是“接受报成功、画面一字不变”。
  //
  // 正确做法：只调 `set_full_texts`，让它自己把新全文写进去（它就是唯一写入口）。
  if (applied_to_left) {
    set_full_texts(std::string(full_text), full_new_, full_path_, keep_numbers_);
  } else {
    set_full_texts(full_old_, std::string(full_text), full_path_, keep_numbers_);
  }
}

auto DiffView::swap_sides() -> bool {
  // 差异块模式不交换：那里的“新旧”是宿主给的一对只读快照，
  // 组件无权改写它们的语义（否则宿主下一次 set_diff 会把交换默默撤销）。
  if (!swappable_ || !full_file_) return false;
  // ⚠ **不能先 swap 再 `set_full_texts(full_old_, full_new_)`**（2026-12-08 实测踩到）：
  // 那两行已经把两侧换完，再传进去就是“与已存值相同”——
  // `set_full_texts` 开头的幂等守卫会摆回，于是 `swap_count_` 变了、**画面一字不动**。
  // 正确做法：拿交换后的两份当**新入参**传给它，让它成为唯一写入口。
  const std::string next_old = full_new_;
  const std::string next_new = full_old_;
  ++swap_count_;
  set_full_texts(next_old, next_new, full_path_, keep_numbers_);
  // 宿主要知道“交换发生了”（它可能要把新方向写回磁盘/暂存区）。
  if (on_swap_sides) on_swap_sides(std::string_view(full_old_), std::string_view(full_new_));
  return true;
}

void DiffView::scroll_from_overview(float pointer_y) {
  if (left_ == nullptr || !overview_box_valid_) return;
  const float line_height = [&] {
    const auto value = left_->get_property("line_height");
    if (!value.has_value()) return 0.0f;
    try {
      return std::stof(*value);
    } catch (...) {
      return 0.0f;
    }
  }();
  if (line_height <= 0.0f) return;
  const float content_h = static_cast<float>(left_->line_count()) * line_height;
  const float travel = overview_track_.height - overview_box_.height;
  if (travel <= 0.0f) return;
  // 框顶 = 指针 − 抓取偏移 → 换成比例 → 乘可滚范围。
  const float box_top = std::clamp(pointer_y - overview_grab_dy_, overview_track_.y,
                                   overview_track_.y + travel);
  const float ratio = (box_top - overview_track_.y) / travel;
  const float viewport_h = std::max(1.0f, bounds_.height - (show_header_ ? kHeaderHeight : 0.0f));
  const float max_scroll = std::max(0.0f, content_h - viewport_h);
  left_->set_scroll_offset(left_->scroll_offset().x, ratio * max_scroll);
  // 两栏滚动同步走**既有链路**（`sync_scroll_from` 是子件的滚动回调入口，
  // 这里直接调它会跳过 `syncing_` 保护——所以要复用它的语义：先同步另一栏，
  // 再发 `on_scroll`）。
  sync_scroll_from(*left_);
}

auto DiffView::semantics_text() const -> std::string { return summary(); }

auto DiffView::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "hunks") return std::to_string(diff_.hunks.size());
  // 缩略条诊断面（e2e 用）：几何与绘制条件是否真的成立。
  if (name == "overview_track_x") return std::format("{:.1f}", overview_track_.x);
  if (name == "overview_track_w") return std::format("{:.1f}", overview_track_.width);
  if (name == "overview_track_h") return std::format("{:.1f}", overview_track_.height);
  if (name == "overview_valid") return overview_box_valid_ ? "true" : "false";
  if (name == "overview_total") {
    return std::to_string(left_ != nullptr ? left_->line_count() : 0U);
  }
  if (name == "current_hunk") {
    return current_hunk_ == kNoHunk ? std::string("-1") : std::to_string(current_hunk_);
  }
  if (name == "additions") return std::to_string(diff_.additions);
  if (name == "deletions") return std::to_string(diff_.deletions);
  if (name == "layout") return layout_ == DiffLayout::SideBySide ? "side_by_side" : "unified";
  // 编辑开关的**可观测面**：e2e 靠它断言“打开对比视图时右栏可改”。
  if (name == "editable") return read_only_ ? "false" : "true";
  if (name == "binary") return diff_.binary ? "true" : "false";
  // IDEA 式交互的四项开关（宿主与 e2e 都要能读到当前的生效值）。
  if (name == "hunk_navigation") return hunk_navigation_ ? "true" : "false";
  if (name == "swappable") return swappable_ ? "true" : "false";
  if (name == "line_numbers_inside") return numbers_inside_ ? "true" : "false";
  if (name == "accept_hunks") return accept_hunks_ ? "true" : "false";
  if (name == "swap_count") return std::to_string(swap_count_);
  if (name == "toolbar_items") {
    return std::to_string(static_cast<std::uint8_t>(toolbar_items_));
  }
  if (name == "summary") return summary();
  if (name == "old_lines") return std::to_string(old_side_.lines);
  if (name == "new_lines") return std::to_string(new_side_.lines);
  if (name == "left_text") return left_ != nullptr ? left_->text() : std::string{};
  if (name == "right_text") return right_ != nullptr ? right_->text() : std::string{};
  // **逻辑文本**（剔掉对齐填充行与 `@@` 分隔行后的真实内容）——
  // 自动对比的输入就是这个，所以它必须是可观测的：
  // “自动对比把整篇都算成改了”这种缺陷，不把输入暴露出来就只能靠猜。
  if (name == "logical_left") return logical_text(false);
  if (name == "logical_right") return logical_text(true);
  if (name == "scroll") {
    const float y = left_ != nullptr ? left_->scroll_offset().y : 0.0f;
    return std::format("{:.1f}", static_cast<double>(y));
  }
  if (name == "disabled_old_lines") return join_numbers(disabled_old_);
  if (name == "disabled_new_lines") return join_numbers(disabled_new_);
  if (name == "current_hunk_line") {
    return current_hunk_ == kNoHunk ? std::string("0")
                                    : std::to_string(hunk_first_line(current_hunk_, false));
  }
  // 行号映射（自动化核「两栏行号对不对」用）：第 `row`（1 起）个**显示行**在该侧的真实行号。
  if (name == "number_old" || name == "number_new") {
    return std::nullopt;   // 需要参数，见 `number_at`（属性面只给整表）
  }
  if (name == "numbers_old") return join_numbers(old_side_.numbers);
  if (name == "numbers_new") return join_numbers(new_side_.numbers);
  return Element::get_property(name);
}

auto DiffView::join_numbers(const std::vector<std::size_t>& values) -> std::string {
  std::string out;
  out.reserve(values.size() * 3);
  for (const std::size_t value : values) {
    if (!out.empty()) out += ',';
    out += std::to_string(value);
  }
  return out;
}

auto DiffView::parse_numbers(std::string_view text) -> std::optional<std::vector<std::size_t>> {
  std::vector<std::size_t> parsed;
  std::size_t begin = 0;
  while (begin < text.size()) {
    const std::size_t comma = text.find(',', begin);
    const std::string_view piece =
        comma == std::string_view::npos ? text.substr(begin) : text.substr(begin, comma - begin);
    if (!piece.empty()) {
      try {
        parsed.push_back(static_cast<std::size_t>(std::stoull(std::string(piece))));
      } catch (...) {
        return std::nullopt;
      }
    }
    if (comma == std::string_view::npos) break;
    begin = comma + 1;
  }
  return parsed;
}

auto DiffView::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "layout") {
    if (value == "side_by_side" || value == "sidebyside") {
      set_layout(DiffLayout::SideBySide);
      return true;
    }
    if (value == "unified") {
      set_layout(DiffLayout::Unified);
      return true;
    }
    return false;
  }
  if (name == "show_line_numbers") {
    set_show_line_numbers(value == "true" || value == "1");
    return true;
  }
  if (name == "read_only") {
    set_read_only(value == "true" || value == "1");
    return true;
  }
  if (name == "font_size") {
    try {
      set_font_size(std::stof(std::string(value)));
      return true;
    } catch (...) {
      return false;
    }
  }
  if (name == "disabled_old_lines" || name == "disabled_new_lines") {
    const auto parsed = parse_numbers(value);
    if (!parsed.has_value()) return false;
    if (name == "disabled_old_lines") {
      set_disabled_lines(*parsed, disabled_new_);
    } else {
      set_disabled_lines(disabled_old_, *parsed);
    }
    return true;
  }
  if (name == "toolbar_items") {
    // 支持两和写法：
    //   数字（位掩码，如 "15" = 全开、"0" = 全关）
    //   名字串（"summary|navigation"，便于声明式写）
    if (!value.empty() && value.find_first_not_of("0123456789") == std::string_view::npos) {
      try {
        set_toolbar_items(static_cast<ToolbarItem>(
            static_cast<std::uint8_t>(std::stoul(std::string(value)) & 0x0FU)));
        return true;
      } catch (...) {
        return false;
      }
    }
    std::uint8_t mask = 0;
    for (const std::string_view part : st::split(value, '|')) {
      const std::string_view token = st::trim(part);
      if (token == "summary") mask |= static_cast<std::uint8_t>(ToolbarItem::Summary);
      else if (token == "navigation" || token == "nav") {
        mask |= static_cast<std::uint8_t>(ToolbarItem::Navigation);
      } else if (token == "swap") mask |= static_cast<std::uint8_t>(ToolbarItem::Swap);
      else if (token == "accept") mask |= static_cast<std::uint8_t>(ToolbarItem::Accept);
      else if (token == "all") mask = static_cast<std::uint8_t>(ToolbarItem::All);
      else if (token == "none") mask = 0;
    }
    set_toolbar_items(static_cast<ToolbarItem>(mask));
    return true;
  }
  if (name == "hunk_navigation") {
    set_hunk_navigation(value == "true" || value == "1");
    return true;
  }
  if (name == "swappable") {
    set_swappable(value == "true" || value == "1");
    return true;
  }
  if (name == "line_numbers_inside") {
    set_line_numbers_inside(value == "true" || value == "1");
    return true;
  }
  if (name == "accept_hunks") {
    set_accept_hunks(value == "true" || value == "1");
    return true;
  }
  if (name == "current_hunk") {
    try {
      return goto_hunk(static_cast<std::size_t>(std::stoull(std::string(value))));
    } catch (...) {
      return false;
    }
  }
  if (name == "scroll") {
    if (left_ == nullptr) return false;
    try {
      const float y = static_cast<float>(std::stod(std::string(value)));
      left_->set_scroll_offset(left_->scroll_offset().x, y);
      sync_scroll_from(*left_);
      return true;
    } catch (...) {
      return false;
    }
  }
  return Element::set_property(name, value);
}

auto DiffView::property_names() const -> std::vector<std::string_view> {
  return Element::with_universal({"hunks",      "current_hunk",       "additions",  "deletions", "layout",
          "editable",   "binary",             "summary",    "old_lines", "new_lines",
          "logical_left", "logical_right",
          "numbers_old",
          "numbers_new", "left_text",         "right_text", "scroll",    "disabled_old_lines",
          "disabled_new_lines", "current_hunk_line",
          // IDEA 式交互的四项（均可配，默认全开）
          "hunk_navigation", "swappable", "line_numbers_inside", "accept_hunks",
          // 交换次数（宿主与 e2e 断言“交换真的发生了”）
          "swap_count",
              // 操作栏细则（哪些按钮；默认全开）
    "toolbar_items",
    // 缩略条诊断面（e2e / 观感校对）
    "overview_track_x", "overview_track_w", "overview_track_h", "overview_valid",
    "overview_total"});
}

auto DiffView::invoke_action(std::string_view action, std::string_view argument) -> bool {
  if (action == "next_hunk") return next_hunk() != kNoHunk;
  if (action == "previous_hunk") return previous_hunk() != kNoHunk;
  if (action == "goto_hunk") {
    try {
      return goto_hunk(static_cast<std::size_t>(std::stoull(std::string(argument))));
    } catch (...) {
      return false;
    }
  }
  if (action == "set_layout") return set_property("layout", argument);
  if (action == "swap_sides") return swap_sides();
  if (action == "accept_hunk") {
    try {
      return accept_hunk(static_cast<std::size_t>(std::stoull(std::string(argument))));
    } catch (...) {
      return false;
    }
  }
  if (action == "accept_current_hunk") {
    if (current_hunk_ == kNoHunk) return false;
    return accept_hunk(current_hunk_);
  }
  if (action == "clear") {
    clear();
    return true;
  }
  return false;
}

}  // namespace st::ui

// ── 组件登记（`st/ui/component_registry.hpp`）────────────────────────
//
// 一行一个组件，展开后包含**静态登记**（本 .o 进产物即在 main 前完成注册）
// 与**导入锚点**（`import_components<T>()` 取它的地址，把本 .o 拉进产物）。
// 所以：真的用到组件 → 自动注册；要按名字建 → 另调 import。
ST_UI_COMPONENT_IMPL(::st::ui::DiffView);
