#include "st/ui/components/editor/diff_view.hpp"

#include <algorithm>
#include <utility>
#include <optional>
#include <format>

#include "st/text/highlight.hpp"
#include "st/ui/components/panel/panel.hpp"
#include "st/ui/text/line_layout.hpp"
#include "st/ui/text/text_port.hpp"

namespace st::ui {

namespace {

/// 两栏之间的分隔缝宽。
/// 两栏之间的分隔带宽度。
///
/// 不是 1px：缺失块的提示画在这条带上（IDEA 的 `DividerPolygon` 是梯形/横带），
/// 1px 宽只够画一条竖线——而竖线读不出"这块在对面缺了几行"。
/// 12px 与 IDEA 的分隔带同量级，楔形与横带都画得开。
constexpr float kDividerWidth = 12.0F;

/// 某逻辑行（0 基）在文本里的起始字节偏移。
///
/// 走 edito 的 `line_offset`（内部是 `TextView` 的行起点索引，O(1)）——
/// 不要在这里自己累加行长度：那是 O(n²)（实测大文件遍历一次几百毫秒）。
auto offset_of_line(const CodeEditor& editor, std::size_t line) -> std::size_t {
  return editor.line_offset(line + 1);   // `line_offset` 是 1 起
}

/// 取 `[start, end)` 行对应的字节内容（供盖到对侧用）。
///
/// 空区间（`end <= start`）返回空串——那是“纯插入/纯删除”的 0 行侧，
/// 插入内容该带什么换行由调用方按插入位置决定（见 `accept_change` 的 `at_eof` 分支）。
auto take_block(const CodeEditor& editor, std::size_t start, std::size_t end) -> std::string {
  if (end <= start) {
    return {};
  }
  const std::size_t span_begin = offset_of_line(editor, start);
  const std::size_t span_end = offset_of_line(editor, end);
  return std::string{std::string_view{editor.text()}.substr(span_begin, span_end - span_begin)};
}

}  // namespace

struct DiffView::Impl {};

DiffView::DiffView() : toolbar_buttons_(*this), impl_(std::make_unique<Impl>()) {
  auto left_owner = std::make_unique<CodeEditor>();
  auto right_owner = std::make_unique<CodeEditor>();
  left_owner->set_id("diff-left");
  right_owner->set_id("diff-right");

  // ## 用 `SplitView` 承载两栏（IDEA 的 `DiffSplitter`）
  //
  // 它是**可拖动的**分隔容器：用户能拖中缝调整两栏比例（IDEA 里也一样）。
  // 之前用 `Row + grow` 硬平分，中缝只是一条画出来的线，拖不动。
  //
  // 结构：`DiffView` → [toolbar(padding 留白) + SplitView] → 两个 Panel → 各一个编辑器。
  // 面板这层是 `SplitView` 的要求（它要"两个面板"），`Panel` 是零成本的透明容器。
  style().direction = FlexDirection::Column;
  // 顶部留出工具栏带子（`layout_children` 按 padding 后的 content box 排子元素）。
  style().padding.top = toolbar_height();

  auto split_owner = std::make_unique<SplitView>();
  split_owner->set_id("diff-split");
  split_owner->set_orientation(SplitView::Orientation::Horizontal);   // 左右分栏
  split_owner->set_ratio(0.5F);         // 默认平分（IDEA 并排视图的默认）
  split_owner->set_min_ratio(0.15F);    // 别让一栏被拖到不可用
  // 中缝用**细线**而不是宽色带：IDEA 的分隔条视觉上就是一条细缝。
  // `handle_size` 不动（保留较宽的命中区，方便拖）。
  split_owner->set_gap(kDividerWidth);
  split_owner->style().grow = true;

  // ## 面板与编辑器都要**撑满各自那一栏**
  //
  // `SplitView` 给面板的交叉轴（这里是高度）上界是**有界**的（它知道自己的高度），
  // 但面板本身是 `Column` 且没声明填满 ⇒ 子元素拿到的是 `kUnbounded`，
  // 编辑器高度就变成 1e9（实测：`CodeEditor ... 569.5x1000000000.0`，
  // 画面上看着正常，但滚动/命中都按 1e9 算，滚动条永不出现）。
  // 所以面板与编辑器都设 `grow` + `align_self = Stretch`。
  // `align_self` 缺省就是 `Stretch`（交叉轴撑满），不必显式设置。
  left_owner->style().grow = true;
  right_owner->style().grow = true;

  auto left_panel = std::make_unique<Panel>();
  left_panel->set_id("diff-left-panel");
  left_panel->style().grow = true;
  left_ = static_cast<CodeEditor*>(left_panel->add_child(std::move(left_owner)));

  auto right_panel = std::make_unique<Panel>();
  right_panel->set_id("diff-right-panel");
  right_panel->style().grow = true;
  right_ = static_cast<CodeEditor*>(right_panel->add_child(std::move(right_owner)));

  split_owner->set_first(std::move(left_panel));
  split_owner->set_second(std::move(right_panel));

  // **真正挂进元素树**（`add_child` 转移所有权）。
  //
  // 不能只持有 `unique_ptr` 并对外"报"它们是子元素：基类的
  // `children()` 返回的是 `children_` 容器，画树/命中/事件/布局全走它。
  // 不进容器的子元素等于不存在（实测症状：区域内只有分隔缝，两栏全空，
  // `find CodeEditor` 返回 0 个）。
  split_ = static_cast<SplitView*>(add_child(std::move(split_owner)));

  // ## 滚动同步接线（IDEA `BaseSyncScrollable` 的对应实现）
  //
  // 判据是**滚动位置**（首个可见行），不是光标行——光标停在哪与用户
  // 滚到哪是两件事：拖动滚动条时光标完全不动，按光标同步等于不同步。
  //
  // `syncing_` 防重入：A 滚 → 设 B 的滚动 → 触发 B 的 `on_scroll` → 又设 A…
  // 不拦会无限往返（实测这类回调环是靠一个标志位解决的，不是靠比较浮点相等）。
  left_->on_scroll = [this] {
    if (syncing_) {
      return;
    }
    sync_scroll(Side::Left);
  };
  right_->on_scroll = [this] {
    if (syncing_) {
      return;
    }
    sync_scroll(Side::Right);
  };

  // ## 一侧被编辑 → **只通知该侧**，并重算差异
  //
  // ⚠ 这里曾经两侧都调同一个 `on_text_edit(left/right_->text())`：
  // 宿主（devtools 的对比页）把它当作"右栏内容变了"写回 `right_`，
  // 于是**编辑左栅会把左栏内容塞进右栏**——用户看到的是"两边互相干扰"。
  // 语义上 `on_text_edit` 是"任一栏变了（带该栏全文）"，但宿主无法区分是哪一栏，
  // 所以两侧分别提供 `on_left_text_edit` / `on_right_text_edit` 才是可用的契约。
  //
  // 而 `on_text_edit` 现在**两侧编辑都会触发**（带该侧全文）：它只是“有事发生”的
  // 聚合信号，**不能用来分辨方向**。之前它一度在这里完全没被调用，而头文件却公开
  // 声明了它——那个“声明了但不调”的缺口让 gbcode 的右侧文本永远不更新（摘要 `+0 −3`）。
  //
  // 另外：**编辑后立刻重算差异**（`set_texts` 只重算模型 + 标记，不动文本，
  // 见它的"内容相同则不写"分支），但不回灌宿主给的内容——避免"宿主写回 →
  // 下一帧又灌 → 光标跳、输入被覆盖"的循环。
  left_->on_change = [this](std::string_view /*text*/) {
    const std::string_view content = left_->text();
    if (on_left_text_edit) {
      on_left_text_edit(content);
    }
    if (on_text_edit) {
      on_text_edit(content);
    }
    refresh_diff_from_editors();
    if (on_change) {
      on_change();
    }
  };
  right_->on_change = [this](std::string_view /*text*/) {
    const std::string_view content = right_->text();
    if (on_right_text_edit) {
      on_right_text_edit(content);
    }
    if (on_text_edit) {
      on_text_edit(content);
    }
    refresh_diff_from_editors();
    if (on_change) {
      on_change();
    }
  };
}

DiffView::~DiffView() = default;

// ————————————————————————————— 内容 —————————————————————————————

void DiffView::refresh_diff_from_editors() {
  // ## 编辑后就地重算（**不回灌文本**）
  //
  // 与 `set_texts` 的关键差别：那个方法接收**外部给的两份全文**并写进编辑器，
  // 而这里两侧的文本**已经是对的**（用户刚打的），只需要重算模型与标记。
  //
  // 回灌的后果（实测）：宿主收到 `on_*_text_edit` 后把全文写回自己的状态，
  // 下一帧再 `set_full_texts` → `replace_text_keep_state` 改写正在编辑的那一侧
  // → **光标跳回行首、刚输入的字符被旧内容覆盖**（"边打边打架"）。
  //
  // 所以本函数只做三件事：重算 `model_`、重刷行标记、重刷缺失行分隔线与 gutter 箭头。
  model_ = DiffModel::compute(left_->text(), right_->text());
  if (current_ != kNoHunk && current_ >= model_.changes().size()) {
    current_ = model_.changes().empty() ? kNoHunk : model_.changes().size() - 1;
  }
  rebuild_marks();
  if (on_change) {
    // 由调用方（两个 on_change lambda）统一触发，这里不重复
  }
}

void DiffView::set_texts(std::string old_text, std::string new_text) {
  model_ = DiffModel::compute(old_text, new_text);
  current_ = 0;

  // ## 用 `replace_text_keep_state` 而不是 `set_text`
  //
  // `set_text` 的语义是"换了一份文档"：**清撤销栈**、光标归零、滚动归零。
  // 宿主（devtools 的对比页）在"接受一块"之后会把新全文写回状态、下一帧再
  // `set_full_texts` 灌回来——若这里用 `set_text`，**撤销栈每次都被清空**，
  // 于是用户按 Ctrl+Z 什么也不会发生（实测：接受后无法撤回）。
  //
  // `replace_text_keep_state` 保撤销栈、按行列重定位光标、保滚动
  //（它的注释里写着"需要『保位置』的重排走这个"）。**内容相同则不写**，
  // 否则每帧都会压一条撤销记录，Ctrl+Z 会变成"一帧一帧往回退"。
  if (left_->text() != old_text) {
    left_->replace_text_keep_state(std::move(old_text));
  }
  if (right_->text() != new_text) {
    right_->replace_text_keep_state(std::move(new_text));
  }

  rebuild_marks();

  // 行号映射：两侧都显示**自己的真实行号**（差异视图不把对侧行号借过来）。
  //
  // 为何不显示对侧行号（IDEA 的 `DiffLineNumberConverter` 会）：
  // 那需要把"本行 → 对侧行"的映射同时写进 `display_number`，而两栏一旦行数不等，
  // 用户在左栏看到的是一串跳号（1,2,5,6…）——对"对照阅读"是干扰而不是帮助。
  // 真需要时可以后续加一个 `show_counterpart_numbers(true)` 开关。
}

void DiffView::set_side_text(Side side, std::string text) {
  if (side == Side::Left) {
    left_->set_text(std::move(text));
  } else {
    right_->set_text(std::move(text));
  }
  model_ = DiffModel::compute(left_->text(), right_->text());
  rebuild_marks();
}

auto DiffView::old_text() const -> const std::string& { return left_->text(); }
auto DiffView::new_text() const -> const std::string& { return right_->text(); }

auto DiffView::logical_text(bool right_side) const -> std::string {
  // 新架构里"逻辑文本"就是编辑器文本（没有填充行）
  return right_side ? right_->text() : left_->text();
}
auto DiffView::model() const -> const DiffModel& { return model_; }

// ————————————————————————————— 外观 —————————————————————————————

void DiffView::set_language(std::string name) {
  left_->set_language(name);
  right_->set_language(name);
}

void DiffView::set_read_only(bool value) {
  left_->set_read_only(value);
  right_->set_read_only(value);
}

void DiffView::set_font_size(float size) {
  font_size_ = size;
  left_->set_font_size(size);
  right_->set_font_size(size);
}

// ————————————————————————————— 导航与操作 —————————————————————————————

auto DiffView::change_count() const -> std::size_t { return model_.changes().size(); }

auto DiffView::current_change() const -> std::size_t {
  return model_.changes().empty() ? kNoHunk : current_;
}

auto DiffView::current_hunk() const -> std::size_t { return current_change(); }

void DiffView::set_full_texts(std::string old_text, std::string new_text, std::string path,
                              bool keep_numbers) {
  // `keep_numbers` 无效：新实现没有"行号副本"，行号永远按各自真实行号算
  (void)keep_numbers;
  path_ = std::move(path);
  set_texts(std::move(old_text), std::move(new_text));
  // 通知宿主"灌过了"：`set_full_texts` 每次都会重算并重置滚动，
  // 所以宿主不能每帧无条件调；而只用版本号又不行（切页签重建实例后
  // 版本号相等但新实例从没被灌过 → 两栏空白）。
  full_texts_enabled_ = true;
  // 语言按路径推断（扩展名）——让两侧都拿上语法高亮
  if (!path_.empty()) {
    if (const auto inferred = text::language_from_path(path_); inferred.has_value()) {
      set_language(*inferred);
    }
  }
}

auto DiffView::goto_next_change() -> bool {
  if (model_.changes().empty()) {
    return false;
  }
  if (current_ + 1 >= model_.changes().size()) {
    return false;
  }
  return goto_hunk(current_ + 1);
}

auto DiffView::goto_previous_change() -> bool {
  if (model_.changes().empty() || current_ == 0) {
    return false;
  }
  return goto_hunk(current_ - 1);
}

auto DiffView::goto_hunk(std::size_t index) -> bool {
  if (index >= model_.changes().size()) {
    return false;
  }
  const bool changed = current_ != index;
  current_ = index;
  // 两侧同时跳（对齐由 DiffModel 保证：改动块的两侧行号都已知）。
  //
  // ⚠ 必须用**居中**滚动，不能用 `goto_line`（它内部是 `scroll_to_line` 的最小滚动）：
  // 最小滚动会把差异首行压在视口**最底一行**，用户只看到它上方的内容，
  // 该改动块自己的正文与下文全在视野外——"跳过去了但看不出跳到了哪"。
  // 居中后上下各留一半上下文，才是 IDEA `ScrollPosition.centerLine` 的观感。
  const auto& change = model_.changes()[index];
  // 光标仍落在块首行（宿主/属性面读 `cursor_line` 要能看到它）
  left_->goto_line(change.start1 + 1);
  right_->goto_line(change.start2 + 1);
  // 再居中：`goto_line` 已把光标移到位，这里只调滚动位置
  left_->scroll_to_line_centered(change.start1 + 1);
  right_->scroll_to_line_centered(change.start2 + 1);
  if (changed && on_hunk_change) {
    on_hunk_change(current_);
  }
  return true;
}

void DiffView::set_layout(DiffLayout layout) { layout_ = layout; }

auto DiffView::accept_change(std::size_t index) -> bool {
  if (index >= model_.changes().size()) {
    return false;
  }
  const auto& change = model_.changes()[index];

  // 把左栏该行区间的**整行内容**盖到右栏对应行区间上。
  //
  // 两个关键点（旧实现两个都错了）：
  // ① 行区间是半开的，`[start,end)` 要取到 `line_begin(end)`——**含末尾换行**；
  // ② `start == end` 是**纯插入/纯删除**，此时要按“一块整行”拼：内容自带末尾换行，
  //    或在文末插行时把换行放到插入点**前面**（否则会与上一行粘成一行）。
  std::size_t right_begin = offset_of_line(*right_, change.start2);
  std::size_t right_end = offset_of_line(*right_, change.end2);
  std::string incoming = take_block(*left_, change.start1, change.end1);
  if (change.start1 == change.end1) {
    // 左栏是 0 行（纯删除块）⇒ 要做的就是删掉右栏这几行。
    // “删整行”要把换行一起删（否则留一个空行）——同 `revert_change` 里那段说明。
    incoming.clear();
    if (right_end >= right_->text().size() && right_begin > 0 &&
        right_->text()[right_begin - 1] == '\n') {
      --right_begin;
    }
  } else if (right_begin == right_end) {
    // 右栏是 0 行（纯新增行）：插入内容必须自己带换行。
    //
    // 插在**文末**时换行要加在**前面**：右栏 "1" 插第 2 行 → "1\\n" + "2"；
    // 若加成 "1" + "2\\n" 就得到 "12\\n"（= 用户看到的“追加到上一行后面”）。
    const bool at_eof = right_begin == right_->text().size();
    if (!incoming.empty() && incoming.back() != '\n') {
      if (at_eof && right_begin > 0 && right_->text().back() != '\n') {
        incoming.insert(incoming.begin(), '\n');
      } else {
        incoming.push_back('\n');
      }
    }
  }

  right_->set_selection(right_begin, right_end);
  right_->replace_selection(incoming);

  // 重算（内容变了，改动块也要更新）
  model_ = DiffModel::compute(left_->text(), right_->text());
  rebuild_marks();
  if (on_change) {
    on_change();
  }
  return true;
}

void DiffView::set_toolbar_items(ToolbarItem items) {
  toolbar_items_ = items;
  sync_toolbar_padding();
}

void DiffView::set_show_header(bool value) {
  show_header_ = value;
  sync_toolbar_padding();
}

void DiffView::sync_toolbar_padding() {
  const float wanted = toolbar_height();
  if (std::abs(style().padding.top - wanted) < 0.01F) {
    return;
  }
  style().padding.top = wanted;
  mark_layout_dirty();
  mark_dirty();
}

void DiffView::set_line_numbers_inside(bool value) {
  if (line_numbers_inside_ == value) {
    return;
  }
  line_numbers_inside_ = value;
  // ## 行号靠中缝 = 两栏**各自朝中间**
  //
  //   | 左栏 | 行号在右（贴中缝）| `mirror_gutter = true`  |
  //   | 右栏 | 行号在左（贴中缝）| `mirror_gutter = false` |
  //
  // ⚠ 曾经两栏都设 `true`，于是**都靠右**——右栏的行号跑到了最右边、
  // 离中缝最远，完全不是"靠中缝"的样子（用户一眼指出：不是两边都靠右，
  // 是都靠中间）。`mirror_gutter` 是"槽放哪一侧"，不是"要不要靠中缝"。
  left_->set_mirror_gutter(value);    // 左栏：到右侧
  right_->set_mirror_gutter(false);   // 右栏：保持左侧（贴中缝）

  // 行号槽换了侧 → 重新装 gutter 箭头（它们必须跟行号在同一个槽里）。
  // `set_mirror_gutter` 内部已经搬过一次；但它在 `accept_hunks_` 之前调用时
  // `gutter_glyph_` 还是空的，所以这里再装一次确保箭头落在正确槽位。
  install_gutter_arrows();
}

auto DiffView::swap_sides() -> bool {
  // ## 有宿主回调时**只通知、不自己改**
  //
  // 这是宿主-组件分工的分界线（devtools 实测踩过）：
  // 如果这里先交换、再调 `on_swap_sides(left, right)`，宿主往往会把收到的
  // 文本写回自己的状态，下一帧 `set_full_texts` 又把**交换后**的内容灌回来
  // ——看起来"点了交换但没反应"（实测：左栏文本一字未变）。
  //
  // 正确分工：**文本来源在宿主**，组件只报告"用户要求交换了"，
  // 由宿主改状态、下一帧重新灌。宿主没接回调时（独立使用场景）
  // 才由组件自己换，这样两边都说得通。
  if (on_swap_sides) {
    on_swap_sides(right_->text(), left_->text());   // 参数是"交换后的左、右"
    return true;
  }

  // 无宿主：自己交换（走编辑器 API，行索引/高亮跟着重建）
  std::string l = left_->text();
  std::string r = right_->text();
  set_texts(std::move(r), std::move(l));
  if (on_change) {
    on_change();
  }
  return true;
}

auto DiffView::accept_hunk_to(Side target) -> bool {
  if (current_ == kNoHunk || current_ >= model_.changes().size()) {
    return false;
  }
  const std::size_t index = current_;
  // 把**对侧**该区间的内容覆盖到 `target` 侧。
  // `accept_change` 实现的是"左侧 → 右侧"，所以 target=Left 时要反向。
  const bool ok = target == Side::Right ? accept_change(index) : revert_change(index);
  if (!ok) {
    return false;
  }
  if (on_accept_hunk) {
    const std::string_view text = target == Side::Left ? std::string_view{left_->text()}
                                                       : std::string_view{right_->text()};
    on_accept_hunk(index, target == Side::Left, text);
  }
  return true;
}

auto DiffView::revert_change(std::size_t index) -> bool {
  if (index >= model_.changes().size()) {
    return false;
  }
  const auto& change = model_.changes()[index];
  // 与 `accept_change` 同一条区间语义（反方向）：见那里的逐条说明。
  std::size_t left_begin = offset_of_line(*left_, change.start1);
  std::size_t left_end = offset_of_line(*left_, change.end1);
  std::string incoming = take_block(*right_, change.start2, change.end2);
  if (change.start2 == change.end2) {
    // 右栏是 0 行（纯删除块）⇒ 要做的就是删掉左栏这几行。
    //
    // ⚠ “删整行”不是“删行内容”：`[left_begin, left_end)` 里包含了最后一行末尾的
    // 换行符，删完会留下一个**空行**（实测：左 "1\\n2" 删第 2 行 → "1\\n"）。
    // 真编辑器删行删的是「己行 + 自己那个换行」或「前一个换行 + 己行」。
    // 这里取前者；已在文本末尾时（后面没有换行可吃）改吃前一个换行。
    incoming.clear();
    if (left_end >= left_->text().size() && left_begin > 0 &&
        left_->text()[left_begin - 1] == '\n') {
      --left_begin;   // 文末行：把上一行末尾的换行一起删掉
    }
  } else if (left_begin == left_end) {
    const bool at_eof = left_begin == left_->text().size();
    if (!incoming.empty() && incoming.back() != '\n') {
      if (at_eof && left_begin > 0 && left_->text().back() != '\n') {
        incoming.insert(incoming.begin(), '\n');
      } else {
        incoming.push_back('\n');
      }
    }
  }

  left_->set_selection(left_begin, left_end);
  left_->replace_selection(incoming);

  model_ = DiffModel::compute(left_->text(), right_->text());
  rebuild_marks();
  if (on_change) {
    on_change();
  }
  return true;
}

auto DiffView::additions() const -> std::size_t {
  std::size_t total = 0;
  for (const auto& change : model_.changes()) {
    total += change.length2();
  }
  return total;
}

auto DiffView::deletions() const -> std::size_t {
  std::size_t total = 0;
  for (const auto& change : model_.changes()) {
    total += change.length1();
  }
  return total;
}

// ————————————————————————————— 行标记 —————————————————————————————

void DiffView::rebuild_marks() {
  apply_marks_to_editor(Side::Left, *left_);
  apply_marks_to_editor(Side::Right, *right_);
  apply_separators_to_editor(Side::Left, *left_);
  apply_separators_to_editor(Side::Right, *right_);
  install_gutter_arrows();
}

void DiffView::apply_separators_to_editor(Side side, CodeEditor& editor) {
  // ## 缺失块的提示 = 该侧的一行位置上的**横线**
  //
  // 只在"本侧缺内容"的位置画：纯新增块在左栏缺、纯删除块在右栏缺。
  // 修改块两侧都有内容，不画（两边已有整行底色，不需要额外提示）。
  //
  // 颜色取对面那块的性质：对面是新增（绿）⇒ 我这边缺了新内容，用绿；
  // 对面是删除（灰）⇒ 我这边缺的是旧内容，用灰。
  std::vector<CodeEditor::LineSeparator> separators;
  const auto& syn = theme_snapshot_.syntax();
  for (const auto& change : model_.changes()) {
    const bool has_left = change.length1() > 0;
    const bool has_right = change.length2() > 0;
    if (has_left && has_right) {
      continue;
    }
    const bool missing_here = side == Side::Left ? !has_left : !has_right;
    if (!missing_here) {
      continue;
    }
    // 本侧缺失的位置：取本侧该块的起点（0 基）
    const std::size_t at = side == Side::Left ? change.start1 : change.start2;
    const std::size_t missing = side == Side::Left ? change.length2() : change.length1();
    // 对面有新增 ⇒ 绿；对面是删除 ⇒ 灰
    const math::Color color = side == Side::Left ? syn.diff_inserted_bg : syn.diff_deleted_bg;
    const std::uint32_t packed =
        (static_cast<std::uint32_t>(color.r) << 24U) | (static_cast<std::uint32_t>(color.g) << 16U) |
        (static_cast<std::uint32_t>(color.b) << 8U) | static_cast<std::uint32_t>(color.a);
    separators.push_back(CodeEditor::LineSeparator{at, packed, std::max<std::size_t>(1, missing)});
  }
  editor.set_line_separators(std::move(separators));
}

void DiffView::install_gutter_arrows() {
  // ## Gutter 上的"接受对侧"箭头（IDEA `SimpleDiffViewerHighlighters`）
  //
  // IDEA 的规则（逐条对齐）：
  //   · **两个方向各一个**：把左侧搬到右侧、把右侧搬到左侧
  //    （`addOperation(LEFT, BASE)` / `addOperation(RIGHT, BASE)`）；
  //   · 箭头画在**被修改的那一侧**的 gutter 上
  //     （`createIconRenderer(modifiedSide, ...)`）；
  //   · 方向由 `Side.fromLeft(sourceSide == LEFT || modifiedSide == RIGHT)` 定
  //     —— 也就是箭头**指向接收内容的那一边**。
  //
  // 本实现用字符画箭头（与工具栏的 `→`/`←` 同一套记号，不引入图标资源）：
  //   · 左栏 gutter 显示 `→`：把这块搬到右边；
  //   · 右栏 gutter 显示 `←`：把这块搬到左边。
  if (!accept_hunks_) {
    left_->set_gutter_action({}, {});
    right_->set_gutter_action({}, {});
    return;
  }

  // 给定侧与行号（1 基），找它属于哪个改动块；返回 `kNoHunk` = 不在块首行
  const auto block_at = [this](Side side, std::size_t line) -> std::size_t {
    if (line == 0) {
      return kNoHunk;
    }
    const std::size_t zero = line - 1;   // 0 基
    for (std::size_t i = 0; i < model_.changes().size(); ++i) {
      const auto& change = model_.changes()[i];
      const std::size_t start = side == Side::Left ? change.start1 : change.start2;
      const std::size_t end = side == Side::Left ? change.end1 : change.end2;
      // **只在块首行**画箭头（每行都画会变成一排箭头，看不出"这是一块"）
      if (start < end && zero == start) {
        return i;
      }
    }
    return kNoHunk;
  };

  // 左栏：箭头指向右（把左侧内容搬到右侧）
  left_->set_gutter_action(
      [this, block_at](std::size_t line) -> std::string {
        const std::size_t block = block_at(Side::Left, line);
        if (block == kNoHunk) {
          return {};
        }
        // 纯删除块（右栏没有对应内容）也能搬：那是"把删除也应用到右边"
        return "\u2192";
      },
      [this, block_at](std::size_t line) -> bool {
        const std::size_t block = block_at(Side::Left, line);
        if (block == kNoHunk) {
          return false;
        }
        current_ = block;
        return accept_hunk_to(Side::Right);
      });

  // 右栏：箭头指向左（把右侧内容搬到左侧）
  right_->set_gutter_action(
      [this, block_at](std::size_t line) -> std::string {
        const std::size_t block = block_at(Side::Right, line);
        if (block == kNoHunk) {
          return {};
        }
        return "\u2190";
      },
      [this, block_at](std::size_t line) -> bool {
        const std::size_t block = block_at(Side::Right, line);
        if (block == kNoHunk) {
          return false;
        }
        current_ = block;
        return accept_hunk_to(Side::Left);
      });
}

void DiffView::apply_marks_to_editor(Side side, CodeEditor& editor) {
  editor.clear_line_marks();

  for (const auto& change : model_.changes()) {
    const bool has_left = change.length1() > 0;
    const bool has_right = change.length2() > 0;

    if (side == Side::Left) {
      if (!has_left) {
        continue;
      }
      const auto kind = has_right ? LineMarkKind::Modified : LineMarkKind::Removed;
      for (std::size_t line = change.start1; line < change.end1; ++line) {
        LineMarkData mark;
        mark.kind = kind;
        // 行号：左栏显示**左栏自己的真实行号**（不打乱）
        mark.display_number = kUseRealLineNumber;
        editor.set_line_mark(line + 1, mark);
      }
    } else {
      if (!has_right) {
        continue;
      }
      const auto kind = has_left ? LineMarkKind::Modified : LineMarkKind::Added;
      for (std::size_t line = change.start2; line < change.end2; ++line) {
        LineMarkData mark;
        mark.kind = kind;
        mark.display_number = kUseRealLineNumber;
        editor.set_line_mark(line + 1, mark);
      }
    }
  }
}

// ————————————————————————————— 滚动同步 —————————————————————————————

void DiffView::sync_scroll(Side master) {
  // ## 照 IDEA `SyncScrollSupportBase.ScrollHelper.syncVerticalScroll` 实现
  //
  // 判据是**像素**而不是行号：两侧各自把"当前块"的顶/底换算成像素偏移，
  // 再按主侧在块内的**进度**插值出从侧的偏移。这是"缺失块自动占位"的机制——
  // 一个块在左侧 2 行、右侧 1 行时，两侧的块高不同，按进度缩放后滚动就对齐了。
  //
  // 行号对齐（`transfer_line` + `scroll_to_line`）做不到这一点：它只能把
  // "第 N 行"对到"第 M 行"，块内的小数进度全被丢掉，滚动时两侧内容会
  // 一格一格地互相追赶（用户看到的就是"没有对齐"）。
  //
  //   progress = (主侧当前滚动 - 主侧块顶) / (主侧块底 - 主侧块顶)
  //   从侧滚动 = 从侧块顶 + (从侧块底 - 从侧块顶) * progress
  //
  // 块顶/底相等（零高块，纯增/纯删在某一侧）时退化为直接对齐块顶，
  // 与 IDEA 的 `myAnchor.masterStartOffset == myAnchor.masterEndOffset` 分支一致。
  CodeEditor& from = master == Side::Left ? *left_ : *right_;
  CodeEditor& to = master == Side::Left ? *right_ : *left_;

  const float line_h = from.line_height();
  if (line_h <= 0.0F) {
    return;
  }

  // 当前视口顶端对应的**行号**（0 基），用于找它落在哪个块里
  const float scroll_y = from.scroll_offset().y;
  const std::size_t top_line =
      scroll_y <= 0.0F ? 0 : static_cast<std::size_t>(scroll_y / line_h);

  // 该行所属的"相似块"（IDEA `getRange`）：`range_of` 给左右各一段
  const auto range = model_.range_of(master, top_line);
  const std::size_t master_start = master == Side::Left ? range.start1 : range.start2;
  const std::size_t master_end = master == Side::Left ? range.end1 : range.end2;
  const std::size_t slave_start = master == Side::Left ? range.start2 : range.start1;
  const std::size_t slave_end = master == Side::Left ? range.end2 : range.end1;

  // 块顶/底的像素偏移（行号 × 行高；两侧行高一致——同一字号同一主题）
  const float master_top = static_cast<float>(master_start) * line_h;
  const float master_bottom = static_cast<float>(master_end) * line_h;
  const float slave_top = static_cast<float>(slave_start) * line_h;
  const float slave_bottom = static_cast<float>(slave_end) * line_h;

  float target = 0.0F;
  if (master_bottom <= master_top) {
    // 零高块（本侧这一块没有行）：直接对齐块顶
    target = slave_top;
  } else {
    // 主侧视口顶端**相对块顶**的进度，夹到 [0,1]（视口可能在块外）
    const float progress = std::clamp((scroll_y - master_top) / (master_bottom - master_top),
                                      0.0F, 1.0F);
    target = slave_top + (slave_bottom - slave_top) * progress;
  }

  // 防重入：设置对方的滚动会触发它的 `on_scroll`，不拦就无限往返。
  syncing_ = true;
  to.set_scroll_offset(math::Point{to.scroll_offset().x, target});
  syncing_ = false;
}

// ————————————————————————————— 中缝连线 —————————————————————————————

void DiffView::paint_divider_links(const RenderContext& context, raster::Surface& canvas) const {
  // **中缝不画任何东西**（分隔带只作拖拽手柄与视觉间隔）。
  //
  // 缺失块的提示画在**编辑器内部**：那一行位置画一条横线（见
  // `sync_missing_separators`）。曾经在分隔带上画楔形/竖线——
  // 那个形状（尤其尖端三角形）看起来像"两个小箭头"，既不表达"缺几行"，
  // 也与 IDEA 的位置不符（IDEA 的分隔线在文本区里、跨越整行）。
  (void)context;
  (void)canvas;
}

// ————————————————————————————— Element —————————————————————————————

void DiffView::measure(const RenderContext& context, const Constraints& constraints) {
  (void)context;
  measured_ = math::Size{constraints.max_width, constraints.max_height};
}

void DiffView::arrange(const RenderContext& context, math::Rect rect) {
  // ## 不要再手动 arrange 子元素
  //
  // `Element::arrange` **自带 `layout_children`**（按 `style_` 排子元素）。
  // 曾经在这里又手动 `left_->arrange(...)` / `right_->arrange(...)` 一次，
  // 于是同一子元素被排两遍：第二遍用的是按样式算出的小矩形覆盖，
  // 与第一遍的自定义矩形不一致 —— 布局状态错乱，切到对比页直接崩溃。
  //
  // 两栏各占一半由**样式**表达（构造时设置的方向/生长），不在这里手工算。
  Element::arrange(context, rect);

  // 工具栏按钮：在基类 arrange 之后建/摆（位置依赖新的 bounds_，
  // 且 `Element::arrange` 内的 `layout_children` 会按样式重排绝对定位子元素）。
  sync_toolbar_buttons(context);
}

void DiffView::paint_impl(const RenderContext& context, raster::Surface& canvas) const {
  // 基类负责：自身（`paint_content` = 工具栏）+ 递归子节点（两个编辑器）
  Element::paint_impl(context, canvas);
  // 子节点之后再画中缝连线——否则会被编辑器整块盖住。
  paint_divider_links(context, canvas);
}

void DiffView::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  // 分隔缝由 `SplitView` 自己画（`set_gap(1)` + 主题色）——这里不再手画，
  // 否则会与可拖动的分隔条重叠成两条。

  // 工具栏的**带子底**（按钮本身是子元素，由元素树绘制）。
  // `paint_content` 在子节点之前被调用，所以底色不会被盖住。
  //
  // **不画分隔线**：带子与下方内容靠 `surface_alt` / `background` 的色差区分即可。
  // 曾经在底边画过一条 `colors.border`（1px）——它与编辑器顶部的起始分隔线
  // 叠成两条横线，看上去像多了一道边框。
  const float height = toolbar_height();
  if (height > 0.0F) {
    const auto& colors = context.theme.colors();
    canvas.fill_rect(math::Rect{bounds_.x, bounds_.y, bounds_.width, height},
                     raster::Paint::solid(colors.surface_alt), 0.0F);
  }

  // 两个编辑器是子元素，由元素树负责绘制（`Element::paint_impl` 会递归）
  (void)canvas;
}

// ————————————————————————————— 工具栏 —————————————————————————————

auto DiffView::toolbar_height() const -> float {
  // 头部与工具栏是同一行：摘要 + 导航 + 交换 + 接受。
  // 关掉 `show_header_` 且没有任何工具栏项时不需要这条带子（省 28px）。
  if (!show_header_ && toolbar_items_ == ToolbarItem::None) {
    return 0.0F;
  }
  return kToolbarHeight;
}

auto DiffView::content_top() const -> float { return bounds_.y + toolbar_height(); }

void DiffView::sync_toolbar_buttons(const RenderContext& context) {
  // ## 工具栏 = **真实 `Button` 子元素**（不是自绘图形）
  //
  // 与 gutter 箭头同一个理由：自绘的话"可点区域 / 鼠标指针 / 悬浮按下态"
  // 都要自己再实现一遍，与按钮的实际几何迟早错开。工具栏是功能入口，
  // 尤其不能"看得见、指不上"。
  //
  // 布局按 IDEA 的左右两组：
  //   左：`[+N −M]` `[↑]` `[↓]` `[1 / 2]`   ← 看（摘要 + 导航）
  //   右：`[⇄]` `[←]` `[→]`                 ← 改（交换 + 接受，有副作用）
  const float height = toolbar_height();
  if (height <= 0.0F || bounds_.width <= 0.0F) {
    return;
  }
  const float y = bounds_.y + (height - kToolbarButtonSize) * 0.5F;

  // 取用/更新一个按钮，并**当场摆好**。返回它的宽（0 = 本次不显示）。
  const auto place = [&](const std::string& key, const std::string& label, float width,
                         const std::function<void()>& on_click, float x) -> float {
    auto* element = toolbar_buttons_.acquire(key, [&] {
      auto created = std::make_unique<Button>(label);
      created->set_variant(Button::Variant::Ghost);
      created->set_size(Button::Size::Small);
      created->set_id(key);
      return created;
    });
    if (element == nullptr) {
      return 0.0F;
    }
    auto* button = static_cast<Button*>(element);
    button->set_label(label);
    button->on_click = on_click;
    // 宽度：定宽按钮用参数；自适应按钮（摘要/位置标签）按**文字宽**取，
    // 不用 `measured_size()`（那要等一次 measure，本帧还没有）。
    float w = width;
    if (w <= 0.0F) {
      const TextPort& port = context.text != nullptr ? *context.text : NullTextPort::instance();
      const float font_size = font_size_ > 0.0F ? font_size_ : context.theme.metrics().font_base;
      w = port.measure_width(label, font_size, text::FontRole::Monospace) + kToolbarGap * 2.0F;
    }
    button->style().absolute = true;
    // ⚠ 工具栏按钮在 **padding 之外**（padding.top 是留给这条带子的，
    // 而按钮就画在带子上）。`place_absolute` 的基准是 content box，
    // 而 `y - box.y` 会是负数（-24），`place_absolute` 把负值当"未设置"，
    // 于是按钮落到 content box 原点 → 压在第一行代码上（实测）。
    // 所以这里**临时以 bounds_ 为基准**：给按钮一个专门的定位基准矩形。
    const math::Rect toolbar_box{bounds_.x, bounds_.y, bounds_.width, toolbar_height()};
    button->style().left = x - toolbar_box.x;
    button->style().top = y - toolbar_box.y;
    button->style().width = w;
    button->style().height = kToolbarButtonSize;
    place_absolute(context, *button, toolbar_box);
    return w;
  };

  // —— 左组 ——
  float cursor = bounds_.x + kToolbarPad;
  if (has(toolbar_items_, ToolbarItem::Summary)) {
    const std::string summary = std::format("+{} \u2212{}", additions(), deletions());
    cursor += place("diff-toolbar-summary", summary, 0.0F, [] {}, cursor) + kToolbarGap;
    // 摘要只读：禁用态（视觉上淡一档，且不参与交互）
    if (auto* button = dynamic_cast<Button*>(toolbar_buttons_.find("diff-toolbar-summary"))) {
      button->set_enabled(false);
    }
  }
  if (hunk_navigation_ && has(toolbar_items_, ToolbarItem::Navigation)) {
    const std::size_t total = change_count();
    const std::size_t current = current_ == kNoHunk ? 0 : current_ + 1;

    cursor += place("diff-toolbar-prev", "\u2191", kToolbarButtonSize,
                    [this] { (void)goto_previous_change(); }, cursor) +
              kToolbarGap;
    if (auto* button = dynamic_cast<Button*>(toolbar_buttons_.find("diff-toolbar-prev"))) {
      button->set_enabled(current_ > 0);
    }

    cursor += place("diff-toolbar-next", "\u2193", kToolbarButtonSize,
                    [this] { (void)goto_next_change(); }, cursor) +
              kToolbarGap;
    if (auto* button = dynamic_cast<Button*>(toolbar_buttons_.find("diff-toolbar-next"))) {
      button->set_enabled(total > 0 && (current_ == kNoHunk || current_ + 1 < total));
    }

    const std::string label =
        total == 0 ? std::string{"\u65e0\u5dee\u5f02"} : std::format("{} / {}", current, total);
    cursor += place("diff-toolbar-position", label, 0.0F, [] {}, cursor) + kToolbarGap;
  }

  // —— 右组（从右边界往左）——
  float right = bounds_.right() - kToolbarPad;
  if (accept_hunks_ && has(toolbar_items_, ToolbarItem::Accept)) {
    bool can_left = false;
    bool can_right = false;
    if (current_ != kNoHunk && current_ < change_count()) {
      const auto& change = model_.changes()[current_];
      can_left = change.length2() > 0;    // 右边有内容 → 可搬到左
      can_right = change.length1() > 0;   // 左边有内容 → 可搬到右
    }
    right -= kToolbarButtonSize;
    (void)place("diff-toolbar-accept-right", "\u2192", kToolbarButtonSize,
                [this] { (void)accept_hunk_to(Side::Right); }, right);
    if (auto* button =
            dynamic_cast<Button*>(toolbar_buttons_.find("diff-toolbar-accept-right"))) {
      button->set_enabled(can_right);
    }
    right -= kToolbarGap;

    right -= kToolbarButtonSize;
    (void)place("diff-toolbar-accept-left", "\u2190", kToolbarButtonSize,
                [this] { (void)accept_hunk_to(Side::Left); }, right);
    if (auto* button = dynamic_cast<Button*>(toolbar_buttons_.find("diff-toolbar-accept-left"))) {
      button->set_enabled(can_left);
    }
    right -= kToolbarGap;
  }
  if (swappable_ && has(toolbar_items_, ToolbarItem::Swap)) {
    right -= kToolbarButtonSize;
    (void)place("diff-toolbar-swap", "\u21c4", kToolbarButtonSize,
                [this] { (void)swap_sides(); }, right);
    right -= kToolbarGap;
  }

  // 没用上的（本轮不显示的项）隐藏
  toolbar_buttons_.finish();
}

auto DiffView::on_event(const RenderContext& context, Event& event) -> bool {
  (void)context;
  // 中缝的"接受对侧"标记：它在**内容区**里（不在工具栏带子上），先判它。
  if (event.kind == EventKind::Click && accept_mark_rect_.width > 0.0F &&
      accept_mark_rect_.contains(event.position)) {
    (void)accept_hunk_to(Side::Left);
    return true;
  }

  // 工具栏的点击**不在这里处理**：那些按钮是真实 `Button` 子元素，
  // 命中与回调由它们自己负责（`on_click`）。这里只保留中缝的接受标记
  //（它不是控件，是画在分隔条上的一段几何，所以仍由本组件判命中）。
  return false;
}

auto DiffView::get_property(std::string_view name) const -> std::optional<std::string> {
  // ## 差异状态的可观测面
  //
  // 没有它，验收只能靠"点一下看画面变没变"——而"点了没反应"分不清是
  // 按钮没命中、没有当前块、还是应用方向错。这几个值正好覆盖那三种可能。
  if (name == "change_count") {
    return std::to_string(change_count());
  }
  if (name == "current_change") {
    return current_ == kNoHunk ? std::string{"-1"} : std::to_string(current_);
  }
  if (name == "additions") {
    return std::to_string(additions());
  }
  if (name == "deletions") {
    return std::to_string(deletions());
  }
  if (name == "accept_hunks") {
    return std::string{accept_hunks_ ? "true" : "false"};
  }
  if (name == "toolbar_height") {
    return std::to_string(static_cast<int>(toolbar_height()));
  }
  if (name == "content_top") {
    return std::to_string(static_cast<int>(content_top()));
  }
  if (name == "changes_dump") {
    // 诊断：把 `model_` 的块明细与行数摊开。摘要算错时分不清是
    // "模型算错"还是"摘要累加错"——这个属性直接给出模型侧的事实。
    std::string out = std::format("old={} new={} changes={}", model_.old_line_count(),
                                  model_.new_line_count(), model_.changes().size());
    for (const auto& change : model_.changes()) {
      out += std::format(" | L[{},{}]x{} R[{},{}]x{}", change.start1, change.end1,
                         change.length1(), change.start2, change.end2, change.length2());
    }
    return out;
  }
  if (name == "can_undo_left") {
    return std::string{left_->can_undo() ? "true" : "false"};
  }
  if (name == "can_redo_left") {
    return std::string{left_->can_redo() ? "true" : "false"};
  }
  return Element::get_property(name);
}

auto DiffView::property_names() const -> std::vector<std::string_view> {
  // 全部只读：差异视图的状态由内容/交互决定，宿主不能直接改写内部下标
  //（那不是一条安全的契约——改了 `current_` 而 `model_` 不匹配就会越界）。
  return {};
}

auto DiffView::readonly_property_names() const -> std::vector<std::string_view> {
  return {"change_count", "current_change",   "additions",    "deletions",
          "accept_hunks", "toolbar_height",   "content_top",  "can_undo_left",
          "can_redo_left", "changes_dump"};
}

void DiffView::apply_theme(const Theme& theme) {
  Element::apply_theme(theme);
  // 记住主题：`rebuild_marks`/`apply_separators_to_editor` 在**没有 RenderContext**
  // 的时机被调用（内容变化时），拿不到 context 取色，只能靠这份快照。
  theme_snapshot_ = theme;
  left_->apply_theme(theme);
  right_->apply_theme(theme);
  // 主题变了，分隔线的颜色也要跟着变
  apply_separators_to_editor(Side::Left, *left_);
  apply_separators_to_editor(Side::Right, *right_);
}

// ————————————————————————————— 子元素 —————————————————————————————

auto DiffView::editor(Side side) -> CodeEditor* {
  return side == Side::Left ? left_ : right_;
}

}  // namespace st::ui

ST_UI_COMPONENT_IMPL(::st::ui::DiffView);
