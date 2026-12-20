#include "st/ui/components/navigation/command_palette.hpp"

#include <algorithm>
#include <format>
#include <optional>

#include "st/core/string.hpp"
#include "st/raster/paint.hpp"
#include "st/ui/core/ui_root.hpp"

namespace st::ui {

CommandPalette::CommandPalette(std::vector<Command> commands)
    : commands_(std::move(commands)) {
  set_id("command-palette");
  // 遮罩：半透明黑（亮暗主题同形——浮层惯例，与 Dialog 遮罩同族）
  mask_color_ = math::Color{0, 0, 0, 110};

  // —— 卡片配色**跟随主题**（2026-10-18 修，用户报“Ctrl+P 面板配色不对”）——
  //
  // 旧实现把卡片写成**硬编码深蓝**（`rgb(26,34,48)`），而卡片里的 `Input` /
  // `ListItem` 用的是**主题色**（`surface` / `primary_soft`）。于是暗色主题下：
  //   卡片 = 硬编码深蓝  ·  输入框 = theme.surface（#15151A）
  //   选中项 = theme.primary_soft（#282B40）
  // 三个色号互不相关，看起来就是“亮底套暗底、选中项反而更暗”。
  // 更糟的是 `apply_theme` 只改了 `card_bg_` 字段、**没写回 style**
  //（card 指针没存），所以连“切主题”都不能纠正它。
  //
  // 现在统一：卡片用 `surface_raised`（抬升面 = 弹层底色的语义位），
  // 边框跟随 `border`；具体色值在 `apply_theme` 里按当前主题写入。

  auto card = std::make_unique<Panel>(FlexDirection::Column);
  card->set_id("palette-card");
  card->style().width = kCardWidth;
  card->style().radius = 10.0f;
  card->style().border_width = 1.0f;
  card->style().shadow = Shadow{};
  card->style().clip_children = true;
  card_ = card.get();   // `apply_theme` 要把主题色写回它的 style（见下）

  auto input_row = std::make_unique<Panel>(FlexDirection::Row);
  input_row->set_id("palette-input-row");
  input_row->style().padding = math::Insets{12.0f, 10.0f, 12.0f, 10.0f};
  input_row->style().gap = 8.0f;
  input_row->style().align_items = Align::Center;
  input_row->add_child(std::make_unique<IconView>("svg:search", 16.0f));
  auto input = std::make_unique<Input>();
  input->set_id("palette-input");
  input->set_placeholder("输入命令名过滤，Enter 执行，Esc 关闭");
  input_ = static_cast<Input*>(input_row->add_child(std::move(input)));
  card->add_child(std::move(input_row));

  auto list = std::make_unique<List>();
  list->set_id("palette-list");
  list->style().max_height = kListMaxHeight;
  list_ = static_cast<List*>(card->add_child(std::move(list)));
  add_child(std::move(card));

  input_->on_change = [this](std::string_view value) {
    set_query(std::string(value));
  };
  input_->on_submit = [this](std::string_view) { activate_highlighted(); };
  rebuild();
}

void CommandPalette::set_commands(std::vector<Command> commands) {
  commands_ = std::move(commands);
  rebuild();
}

void CommandPalette::set_query(std::string query) {
  if (query_ == query) return;
  query_ = std::move(query);
  // 程序性设过滤词时也要把输入框的文本同步过去——否则“面板里显示的词”与
  // “输入框里的词”不一致，用户再敲一个字就会被旧内容替换（实测踩到）。
  if (input_ != nullptr && input_->value() != query_) input_->set_text(query_);
  rebuild();
}

void CommandPalette::grab_focus() {
  // 键盘直达过滤框。不调这句的话：根上的全局快捷键（Ctrl+Shift+P / Ctrl+P）把面板
  // 显示出来，焦点却仍在底层编辑器上——**敲进去的字会跑进代码里**，面板看着开着
  // 却打不了字（实测踩到的“面板打不了字”）。
  //
  // 走 `UiRoot::set_focus`（唯一入口：发 FocusOut/FocusIn、维护 Tab 环），而不是
  // 直接 `input_->activate()`：后者的语义是“触发本元素默认动作”（对 Input 就是
  // on_submit 提交），拿它当“拿焦点”会当场触发一次提交。
  if (input_ == nullptr) return;
  // 类型化宿主契约（原先 `owner_as<UiRoot>()` 是 `void*` + `static_cast`：
  // 转到错误类型是静默 UB；现在走 `HostFocus`，写错即编译错误）。
  if (auto* host = this->host(); host != nullptr) {
    (void)host->set_keyboard_focus(input_);
    return;
  }
  // 未上树（单元测试/嵌入式）：至少让输入框自己可接收键盘
  input_->set_focused(true);
}

auto CommandPalette::active_id() const -> std::string {
  if (highlight_ == kNoSelection || highlight_ >= matched_.size()) return {};
  const std::size_t index = matched_[highlight_];
  return index < commands_.size() ? commands_[index].id : std::string{};
}

auto CommandPalette::move_highlight(int delta) -> std::size_t {
  if (matched_.empty()) return kNoSelection;
  std::size_t current = highlight_ == kNoSelection ? 0 : highlight_;
  if (delta > 0) {
    current = current + 1 >= matched_.size() ? 0 : current + 1;
  } else {
    current = current == 0 ? matched_.size() - 1 : current - 1;
  }
  select(current);
  return current;
}

auto CommandPalette::activate_highlighted() -> bool {
  if (highlight_ == kNoSelection || highlight_ >= matched_.size()) return false;
  return run_command(matched_[highlight_]);
}

auto CommandPalette::run_command(std::size_t command_index) -> bool {
  // **执行与通知只此一处**。曾经把 `handler()` 写在 Enter 路径、把 `on_command`
  // 写在列表项回调里——于是“鼠标点”与“回车”干的事不一样：点一下只发外部通知，
  // 示例侧把通知当成“已执行”又不动手 → **状态栏说执行了、文件其实没打开**。
  if (command_index >= commands_.size()) return false;
  const Command& command = commands_[command_index];
  const std::string id = command.id;
  if (command.handler) command.handler();
  if (on_command) on_command(id);
  return true;
}

void CommandPalette::rebuild() {
  // 过滤：title/detail 不区分大小写子串匹配（本地 to_lower——命令文案以 ASCII/中文为主）
  const auto contains = [](std::string_view haystack, std::string_view needle) {
    if (needle.empty()) return true;
    if (haystack.size() < needle.size()) return false;
    const auto lower = [](std::string_view text) {
      std::string out(text);
      for (char& ch : out) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
      }
      return out;
    };
    return lower(haystack).find(lower(needle)) != std::string::npos;
  };
  matched_.clear();
  for (std::size_t i = 0; i < commands_.size(); ++i) {
    if (contains(commands_[i].title, query_) || contains(commands_[i].detail, query_)) {
      matched_.push_back(i);
    }
  }
  // **命中数封顶**：超出的只计数、不进造型。
  //
  // 为何必须有（实测）：文件表在 2350 个文件的工作区里，空查询下 2350 条全部
  // 过 `sync_items` —— 每一条都是一个 `ListItem` 元素，一次按键过滤 220~490ms。
  // 用户侧的描述是“用一段时间后 Ctrl+P 卡到用不了”（文件夹越多越慢）。
  //
  // 上限 300 的依据：面板可视区一次只看得见十几条，而“再用键盘上下选”最多也就
  // 走几百条；再多的行对用户不可达，却要逐帧参与造型。
  // 注意：**过滤是在全量上做的**，所以“名字能搜到”不受影响——它只是不会把
  // 几千条命中全部建出来。`total_match_count()` 仍如实报告全量命中数。
  constexpr std::size_t kMaxRenderedMatches = 300;
  total_matches_ = matched_.size();
  if (matched_.size() > kMaxRenderedMatches) matched_.resize(kMaxRenderedMatches);
  std::vector<List::Entry> entries;
  entries.reserve(matched_.size());
  for (const std::size_t index : matched_) {
    List::Entry entry;
    entry.key = commands_[index].id;
    entry.label = commands_[index].detail.empty()
                      ? commands_[index].title
                      : commands_[index].title + "  ·  " + commands_[index].detail;
    // **点击条目必须能执行命令**。这里踩过一个真缺陷：执行链曾挂在元素层的
    // `ListItem::on_activate` 上（需要取出列表项的裸指针再去绑），既穿过组件私有
    // 子元素、又被 `List` 自己的“点击即选中本容器”语义盖住——结果是“点一下没反应”，
    // 只有 Enter 能用。现在把执行意图交给数据层的 `Entry::on_activate`：
    // `sync_items` 会在建项时把它接到项上，与 List 的选中链不再争同一个槽位。
    // 并且**与 Enter 走同一条 `run_command`**（handler + on_command 都在里面）——
    // 两条路径各自拼一份执行链，正是上一条教训的根源。
    entry.on_activate = [this, command_index = index]() { (void)run_command(command_index); };
    entries.push_back(std::move(entry));
  }
  // **空态要如实说**：一条匹配也没有时，空列表与“组件没渲染”看上去一模一样。
  // 加一条不可执行的占位行，把“搜了，但没结果”与“没搜”分开——
  // 这在符号面板上尤其重要：索引未就绪时结果就是空的，而用户会以为功能坏了。
  if (entries.empty() && !commands_.empty()) {
    List::Entry placeholder;
    placeholder.key = "__empty__";
    placeholder.label = "没有匹配项";
    entries.push_back(std::move(placeholder));
    empty_only_ = true;
  } else {
    empty_only_ = false;
  }
  list_->sync_items(entries);
  // 占位行**不可选中**：它不代表任何命令（`matched_` 为空）——
  // 高亮它会让 Enter 拿 `matched_[0]` 越界。
  highlight_ = (entries.empty() || empty_only_) ? kNoSelection : 0;
  if (highlight_ != kNoSelection) list_->select(highlight_, false);
  mark_layout_dirty();
}

void CommandPalette::select(std::size_t index) {
  highlight_ = index;
  list_->select(index, false);
  mark_dirty();
}

void CommandPalette::apply_theme(const Theme& theme) {
  Element::apply_theme(theme);
  mask_color_ = math::Color{0, 0, 0, 110};
  // **必须写回 style**（2026-10-18 修）：旧实现只改 `card_bg_` 字段，
  // 而绘制读的是 `card->style().background`——于是切主题时卡片颜色纹丝不动，
  // 字段与画面分家。这类“改了缓存却没落到真值上”的缺陷在截图上看不出来
  //（除非像现在这样切一次主题对比）。
  const Palette& colors = theme.colors();
  card_bg_ = colors.surface_raised;
  card_border_ = colors.border;
  if (card_ != nullptr) {
    card_->style().background = card_bg_;
    card_->style().border_color = card_border_;
    // 不在此 `mark_dirty()`：`apply_theme` 现每帧都跑（主题传播与重排解耦），
    // 标脏会把增量重绘作废。主题真的变时由 `UiRoot::set_theme`
    // → `mark_dirty_all()` 统一标脏。
  }
}

void CommandPalette::measure(const RenderContext& context, const Constraints& constraints) {
  Element::measure(context, constraints);
  // FillViewport：占满可用空间（遮罩铺满视口）
  const float width = constraints.max_width != kUnbounded ? constraints.max_width : 1280.0f;
  const float height = constraints.max_height != kUnbounded ? constraints.max_height : 800.0f;
  measured_ = math::Size{width, height};
}

void CommandPalette::arrange(const RenderContext& context, math::Rect rect) {
  Element::arrange(context, rect);
  // 卡片顶部居中（VSCode 形态）
  if (child_count() == 0) return;
  Element* card = children().front().get();
  card->measure(context, Constraints{});
  const math::Size card_size = card->measured_size();
  const float x = rect.x + (rect.width - card_size.width) * 0.5f;
  const float y = rect.y + kTopOffset;
  card_rect_ = math::Rect{x, y, card_size.width, std::min(card_size.height, kListMaxHeight + 96.0f)};
  card->arrange(context, card_rect_);
  bounds_ = rect;
}

void CommandPalette::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  (void)context;
  // 遮罩铺满（卡片区域稍亮由卡片自身背景承担）
  canvas.fill_rect(bounds_, raster::Paint::solid(mask_color_));
}

auto CommandPalette::on_event(const RenderContext& context, Event& event) -> bool {
  if (event.kind == EventKind::KeyDown) {
    if (event.key == "Escape") {
      if (on_close) on_close();
      return true;
    }
    if (event.key == "ArrowDown") {
      move_highlight(1);
      return true;
    }
    if (event.key == "ArrowUp") {
      move_highlight(-1);
      return true;
    }
    if (event.key == "Enter") {
      activate_highlighted();
      return true;
    }
  }
  // 遮罩点击（卡片外）→ 关闭；卡片内交给子元素
  if (event.kind == EventKind::MouseDown && !card_rect_.contains(event.position)) {
    if (on_close) on_close();
    return true;
  }
  return Element::on_event(context, event);
}

void CommandPalette::activate() {
  Element::activate();
  // 打开即聚焦过滤输入（键盘直达）
  if (input_ != nullptr) input_->activate();
}

auto CommandPalette::semantics_text() const -> std::string {
  return "命令面板";
}

auto CommandPalette::semantics_value() const -> std::string {
  return std::format("q={} match={}/{}", query_, matched_.size(), commands_.size());
}

auto CommandPalette::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "query") return query_;
  if (name == "command_count") return std::to_string(commands_.size());
  // ⚠ 报**全量**命中数（不是 `matched_.size()`）。`matched_` 已被封顶到
  // 造型上限 300，直接读它会让属性面把“只造了 300 条”说成“只搜到 300 项”
  // ——而自动化与状态条都在读它，必须说真话。
  if (name == "match_count") return std::to_string(total_matches_);
  if (name == "active") {
    return highlight_ == kNoSelection ? std::string("-1") : std::to_string(highlight_);
  }
  return Element::get_property(name);
}

auto CommandPalette::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "query") {
    set_query(std::string(value));
    if (input_ != nullptr) input_->set_text(std::string(value));
    return true;
  }
  if (name == "commands") return false;  // 数据经 API 注入，不走字符串通道
  return Element::set_property(name, value);
}

auto CommandPalette::property_names() const -> std::vector<std::string_view> {
  auto names = Element::property_names();
  names.push_back("query");
  names.push_back("command_count");
  names.push_back("match_count");
  names.push_back("active");
  return Element::with_universal(names);
}

auto CommandPalette::invoke_action(std::string_view action, std::string_view argument) -> bool {
  if (action == "activate" || action == "submit") return activate_highlighted();
  // 关闭：`on_close` 是声明式 overlay 的“不认领”信号（下一帧框架 sweep 摘除）。
  // 没有它的话，`invoke(close)` 只能得到 `handled=false`——面板既关不掉，
  // 又因为遮罩仍在而挡住后面所有点击（实测：E2E 里“关了面板再点菜单”永远失败）。
  if (action == "close") {
    set_visible(false);
    if (on_close) on_close();
    return true;
  }
  if (action == "select") {
    // argument：序号或命令 id
    if (argument.empty()) return false;
    if (std::all_of(argument.begin(), argument.end(),
                    [](char ch) { return ch >= '0' && ch <= '9'; })) {
      const auto index = static_cast<std::size_t>(std::stoull(std::string(argument)));
      if (index >= matched_.size()) return false;
      select(index);
      return true;
    }
    for (std::size_t i = 0; i < matched_.size(); ++i) {
      if (commands_[matched_[i]].id == argument) {
        select(i);
        return true;
      }
    }
    return false;
  }
  return Element::invoke_action(action, argument);
}

}  // namespace st::ui

// ── 组件登记（`st/ui/core/component_registry.hpp`）────────────────────────
//
// 一行一个组件，展开后包含**静态登记**（本 .o 进产物即在 main 前完成注册）
// 与**导入锚点**（`import_components<T>()` 取它的地址，把本 .o 拉进产物）。
// 所以：真的用到组件 → 自动注册；要按名字建 → 另调 import。
ST_UI_COMPONENT_IMPL(::st::ui::CommandPalette);
