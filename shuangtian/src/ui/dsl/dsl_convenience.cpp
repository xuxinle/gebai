// 声明式 UI 的**便利构造函数**（`dsl::text` / `button` / `markdown` / `table` / …）。
//
// ## 为什么这些函数单独一个翻译单元
//
// 每个便利函数都要**具体组件类型**（`Button::set_label` / `MarkdownView::set_markdown` /
// `Table::set_columns` …）才能写专属状态，于是它对本 TU 产生该组件的**未定义引用**，
// 链接器必须把那个组件的 `.o` 拉进产物。
//
// 放在 `dsl.cpp`（声明式核心：Composer / reconcile / State 依赖追踪）里时，后果是
// **按需链接被一击穿透**：任何用了 `dsl` 的应用都会连带进 CodeEditor / Terminal /
// MarkdownView / DiffView / HtmlView / Table / Tree / FileDialog 八个组件——
// 实测 gedou 为此白背 **656 KB**（它一个都不用）。
//
// 拆开之后：`dsl.cpp` 只剩核心（不认识任何具体组件），本文件才认识组件。
// 谁真的调了 `dsl::table(...)`，谁才把 `table.o` 拉进来——这才是按需。
//
// ## 代价（必须知道）
//
// 用到便利函数的应用要多编一个 TU（约 18 KB 源码）。这是无条件的净收益：
// 不用组件的应用省下的是数百 KB，用得到的应用多花的是毫秒级编译时间。

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <optional>

#include "st/ui/dsl/dsl.hpp"

// ## 为何只 include 实际用到的组件头，而不是 `components/all.hpp`
//
// `all.hpp` 拉进 **88 个组件头**；而本文件对具体组件的依赖只有一类——
// 便利函数体的 `custom<T>`（需要 `T` 完整类型 + 它的身份声明）。
//
// 实测（2026-11-23，每种 2 轮取最优，当时还是 `dynamic_cast<X*>`）：
//   all.hpp     5,197 ms
//   17 个精头   3,620 ms（**−1,577 ms / −30.3%**）
//
// 这是全库 include 占比最高的单元（只 include、无实现就要 5,028 ms，占完整编译 95.8%），
// 所以减 include 在这里回报最大。
//
// ⚠ 增删便利函数时**必须同步这里**：用到新组件就补它的头。漏了会报
// “incomplete type / 未声明标识符”而不是静默错——`custom<T>` 需要完整类型。
// 自查：`st build --force` 编过即对。
#include "st/ui/components/feedback/badge.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/basic/card.hpp"
#include "st/ui/components/basic/divider.hpp"
#include "st/ui/components/input/date_picker.hpp"
#include "st/ui/components/input/date_time_field.hpp"
#include "st/ui/components/input/time_picker.hpp"
#include "st/ui/components/toggle/checkbox.hpp"
#include "st/ui/components/basic/heading.hpp"
#include "st/ui/components/basic/icon_view.hpp"
#include "st/ui/components/input/input_box.hpp"
#include "st/ui/components/list/list_view.hpp"
#include "st/ui/components/editor/markdown_view.hpp"
#include "st/ui/components/navigation/menu.hpp"
#include "st/ui/components/feedback/progress_bar.hpp"
#include "st/ui/components/select/select_box.hpp"
#include "st/ui/components/input/slider.hpp"
#include "st/ui/components/toggle/switch.hpp"
#include "st/ui/components/data/table.hpp"
#include "st/ui/components/navigation/tabs.hpp"
#include "st/ui/components/basic/text.hpp"
#include "st/ui/components/navigation/tree.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/graphics/svg.hpp"
// 下面两个头原本紧跟在 `all.hpp` 后面，去掉 `all.hpp` 时**不能一并去掉**：
// `Json` 的完整定义（`Json::object()`）与 `geometry` 的类型都被本文件直接使用，
// 之前是搭 `all.hpp` 的传递包含过来的。去掉 `all.hpp` 后它们变成硬依赖——
// 这正好也是“每个 cpp 自包含”该有的样子。
#include "st/core/json.hpp"
#include "st/math/geometry.hpp"

namespace st::ui::dsl {

// 便利函数体从 `dsl.cpp` 原样搬来（见该文件的同名函数历史）。
// `apply_box` 由 `dsl.cpp` 提供**外部链接**定义（在 `dsl.hpp` 里声明，可直接调用）。
//
// ## 一律经 `custom<T>`，**禁止** `create_element("名字")`（2026-12-21 实测缺陷）
//
// 每个便利函数都「按名字」造组件，而**字符串名字本身对组件 `.o` 不产生任何引用**。
// 也就是说光写 `create_element("Divider")` 并不能保证 `Divider` 的 `.o` 进产物——
// 那个 `.o` 里的静态登记（`ST_UI_COMPONENT_IMPL`）没执行，注册表里就没有它，
// 于是 `make_element` 返回空 → 启动即 abort：
//
// ```
// [dsl] 内部错误：create_element("Divider") 返回空——make_element 未覆盖该类型
// ```
//
// 为何以前没炸：这些组件原先住在聚合 `basic.cpp` / `input.cpp` 里，而应用几乎总会
// 直接用到同文件的别个组件（Text/Button），一个 `.o` 被拉入就把同族兄弟一起带进来。
// 2026-12-20 拆成 **1 组件 1 实现**（`9f8c2cec`）后这层“搭便车”消失，gbcode 只调了
// `dsl::divider` / `dsl::card`、从未直接引用这两个类型 ⇒ 两个 `.o` 双双缺席 ⇒
// 启动崩溃（其他应用只是碰巧还引用着同族兄弟，暂时没露）。
//
// 所以本文件的规矩是：**便利函数 = `custom<T>` + 类型**。
// `custom<T>` 在 `dsl.hpp` 里已经做了该做的声明动作（`import_if_builtin<T>()`），
// 编译期类型信息因此变成一条真实的链接依赖——「用哪个便利函数就导入哪个组件」，
// 与按需链接互不冲突（不调就不导入，产物该省的照省）。
// 副作用：本文件因此不再需要 `dynamic_cast`（`custom` 已返回 `T&`），组件头的实际
// 用途变成“提供完整类型 + 组件自己的身份声明”。
//
// ⚠ 新增便利函数时照此写；`create_element` 只留给 `Panel` / `Spacer` 这类登记在
// **必链单元**（`src/ui/core/element.cpp`）里的基类级容器。

auto text(Composer& c, std::function<std::string()> content, const BoxProps& props) -> Element& {
  return custom<Text>(c, [&content](Text& element) {
    // 注：闭包被丢弃——v1 每次重组整个 build 重跑，content 在 build 期间求值即可。
    // （惰性求值 + 依赖收集的细粒度路径在 M2 后续接入；语义见 docs/declarative.md §4.1）
    element.set_content(content ? content() : std::string());
  }, props);
}

auto button(Composer& c, std::string label, std::function<void()> on_click,
            const BoxProps& props) -> Element& {
  Button& element = custom<Button>(c, [&label](Button& button_element) {
    button_element.set_label(std::move(label));
  }, props);
  if (on_click) c.connect(element, "click", std::move(on_click));
  return element;
}

auto checkbox(Composer& c, std::string label, bool checked,
              std::function<void(bool)> on_change, const BoxProps& props) -> Element& {
  return custom<Checkbox>(c, [&](Checkbox& box) {
    box.set_label(std::move(label));
    box.set_checked(checked);
    if (on_change) box.on_change = std::move(on_change);
  }, props);
}

auto switch_(Composer& c, bool checked, std::function<void(bool)> on_change,
             const BoxProps& props) -> Element& {
  return custom<Switch>(c, [&](Switch& sw) {
    sw.set_checked(checked);
    if (on_change) sw.on_change = std::move(on_change);
  }, props);
}

auto slider(Composer& c, float value, std::function<void(float)> on_change,
            const BoxProps& props) -> Element& {
  return custom<Slider>(c, [&](Slider& slider_element) {
    slider_element.set_value(value);
    if (on_change) slider_element.on_change = std::move(on_change);
  }, props);
}

auto input(Composer& c, std::string value, std::function<void(std::string)> on_input,
           const BoxProps& props, bool password, bool password_reveal) -> Element& {
  return custom<Input>(c, [&value, &on_input, password, password_reveal](Input& input_element) {
    // 幂等写入：内容相同就不写——`Input::set_text` 会把光标推到末尾，
    // 而声明式下 build 随时可能重跑（任一状态变更）；无条件写会让
    // 「打字中光标乱跳」（输入框回归到上一次 set 时的末尾）——实测踩到过。
    if (input_element.value() != value) input_element.set_text(value);
    // 密码态也幂等写（`set_password` 自身有相等早退，这里写直白些与 set_text 对齐）
    if (input_element.password() != password) input_element.set_password(password);
    // 切换钮开关同理幂等写（它自带相等早退）。注意顺序：`set_password` 会把
    // “明文显示”复位，所以这一行必须在它之后。
    if (input_element.password_reveal() != password_reveal) {
      input_element.set_password_reveal(password_reveal);
    }
    if (on_input) {
      input_element.on_change = [on_input](std::string_view v) { on_input(std::string(v)); };
    }
  }, props);
}

auto progress(Composer& c, float value, const BoxProps& props) -> Element& {
  return custom<ProgressBar>(c, [value](ProgressBar& bar) { bar.set_value(value); }, props);
}

auto badge(Composer& c, std::string text_value, const BoxProps& props) -> Element& {
  return custom<Badge>(c, [&text_value](Badge& badge_element) {
    badge_element.set_text(std::move(text_value));
  }, props);
}

auto heading(Composer& c, std::string content, std::uint32_t level, const BoxProps& props)
    -> Element& {
  return custom<Heading>(c, [&content, level](Heading& head) {
    head.set_level(level);
    head.set_content(std::move(content));
  }, props);
}

auto divider(Composer& c, bool vertical) -> Element& {
  if (!vertical) return custom<Divider>(c);
  Divider& element = custom<Divider>(c);
  element.style().width = 1.0f;  // 竖线近似：v1 水平线为主
  return element;
}

// —— 日期/时间选择器 ——
//
// 三个入口都返回 `Element&` 以便链式设属性（`.set_id` / 样式），但**值的读写走
// 属性面**（`set{"value": "2026-11-27"}`）而不是静态转型：声明式层不该携带
// 组件的 C++ 类型信息——那会让“换个控件”变成改类型声明。
// 需要强类型时，调用方自己 `custom<DatePicker>(c, config, props)`。

auto date_picker(Composer& c, std::string value, const BoxProps& props) -> Element& {
  // 初值经属性面写（与外部设值同一条路径：解析失败会如实拒绝而不是静默兜底）。
  return custom<DatePicker>(c, [&value](DatePicker& picker) {
    if (!value.empty()) (void)picker.set_property("value", value);
  }, props);
}

auto time_picker(Composer& c, std::string value, const BoxProps& props) -> Element& {
  return custom<TimePicker>(c, [&value](TimePicker& picker) {
    if (!value.empty()) (void)picker.set_property("value", value);
  }, props);
}

auto date_time_field(Composer& c, std::string value, const BoxProps& props) -> Element& {
  return custom<DateTimeField>(c, [&value](DateTimeField& field) {
    // 空串 = 无值（空态是一等状态，不是哨兵：见 `date_time_field.hpp`）。
    if (!value.empty()) (void)field.set_property("value", value);
  }, props);
}

auto card(Composer& c, const BoxProps& props, std::function<void()> children) -> Element& {
  return custom_container<Card>(c, [&children] { if (children) children(); }, {}, props);
}

auto spacer(Composer& c, float size) -> Element& {
  Element* element = c.create_element("Spacer", st::Json::object());
  if (element == nullptr) {
    fail_missing_element_factory("Spacer");
  }
  // `size <= 0` = **弹性空隙**（不是“0 宽固定块”）：
  // `spacer()` 是右对齐的惯用写法，而固定宽度为 0 的块在布局里等同于“不存在”
  // ——调用方要的是「把其余内容推开」，写成固定 0 宽只会静默失效
  // （实测：标题栏的 — □ × 因此挤在标题文字后面）。
  if (size > 0.0f) {
    element->style().width = size;
    element->style().height = size;
  } else {
    element->style().grow = true;
  }
  return *element;
}

auto icon(Composer& c, std::string name, float size, const BoxProps& props) -> Element& {
  return custom<IconView>(c, [&name, size](IconView& view) {
    view.set_icon(std::move(name));
    view.set_size(size);
  }, props);
}

auto markdown(Composer& c, std::function<std::string()> source, const BoxProps& props)
    -> Element& {
  // `source` 是惰性闭包（与 `text` 同口径）：重组时重新求值，闭包内读 State 即自动订阅。
  // `set_markdown` 自带相等早退，所以这里不必像 `input` 那样手写幂等判定。
  //
  // 排版三件套的下放（`dsl.hpp` 的 markdown 声明注释早已承诺，此前从未接上）
  //（见 `MarkdownView::apply_theme` 里的同一段说明）：
  //   `size`  → 正文字号（`set_base_font_size`，盖过主题的 font_base；
  //             其余字号与纵向度量全部由它派生，见 `MarkdownView::derive_metrics`）；
  //   `color`/`hex_color` → 文字色显式覆盖（每帧回放，盖过主题的 text 色）。
  // 不接的话，DSL 侧写了 `.size = 16` 首帧看似生效、下一帧被 apply_theme 盖回
  //（文档承诺与实现脱节的静默失效）。
  return custom<MarkdownView>(c, [&source, &props](MarkdownView& view) {
    view.set_markdown(source ? source() : std::string());
    if (props.size >= 0.0f) view.set_base_font_size(props.size);
    if (!props.hex_color.empty()) {
      if (const auto parsed = svg::parse_color(props.hex_color); parsed.has_value()) {
        view.set_text_color(*parsed);
      }
    } else if (props.color.has_value()) {
      view.set_text_tone(*props.color);
    }
  }, props);
}

auto overlay(Composer& c, std::string_view key, const BoxProps& props,
             std::function<void()> children) -> Element& {
  // 槽位（同 key 复用宿主）；`key` 即身份，本次不声明 → sweep 移除
  Element* host = c.overlay_slot(key);
  apply_box(*host, props);
  BuildScope scope(c, host);
  if (children) children();
  return *host;
}

auto menu_bar(Composer& c, const std::vector<MenuData>& menus,
              std::function<void(const std::string&, const std::string&)> on_action,
              std::function<void(std::size_t)> on_open_menu, const BoxProps& props) -> MenuBar* {
  // 造不出来时返回 `nullptr` 是本函数的既有约定（调用方据此降级），
  // 所以不能走 `custom<MenuBar>`（它在类型未注册时 abort）；用 `import_if_builtin`
  // 补上链接依赖，再按名字造。
  ::st::ui::import_if_builtin<MenuBar>();
  Element* element = c.create_element("MenuBar", st::Json::object(), props.key);
  if (element == nullptr) return nullptr;
  apply_box(*element, props);
  auto* bar = dynamic_cast<MenuBar*>(element);
  if (bar == nullptr) return nullptr;
  std::vector<Menu> list;
  list.reserve(menus.size());
  for (const auto& menu : menus) {
    Menu entry{};
    entry.id = menu.id;
    entry.label = menu.label;
    for (const auto& item : menu.items) {
      MenuItem item_entry{};
      item_entry.id = item.id;
      item_entry.label = item.label;
      item_entry.separator = item.separator;
      entry.items.push_back(std::move(item_entry));
    }
    list.push_back(std::move(entry));
  }
  bar->set_menus(list);
  if (on_action) {
    bar->on_action = [on_action](const std::string& menu, const std::string& item) {
      on_action(menu, item);
    };
  }
  if (on_open_menu) bar->on_open_menu = on_open_menu;
  // 下拉面板的关闭请求（Esc / 点面板外 / 激活条目）必须回落给调用方——
  // 面板的 `on_close` 已在 `MenuBar::make_panel` 里发，但**谁来摘这个 overlay**
  // 只有调用方知道。不接它的话：“Esc 关了”的只是 `MenuBar::open_index_`，
  // 面板本身永远留在屏上（实测：菜单打开后关不掉）。
  //
  // 这里接的是**同一个 `on_open_menu` 回调的逆语义**：`kNoIndex` 表示“不打开任何菜单”，
  // 即声明层面不认领那个 overlay，下一帧框架 sweep 自动摘除。
  bar->on_menu_close = [bar, on_open_menu]() {
    bar->set_open_index(MenuBar::kNoIndex);
    if (on_open_menu) on_open_menu(MenuBar::kNoIndex);
  };
  return bar;
}

auto context_menu(Composer& c, math::Point anchor, std::vector<MenuItem> items,
                  const BoxProps& props) -> ContextMenu& {
  // 条目要写进面板（`panel()` 是构造后才有的），而构造块需要 `anchor` 与条目——
  // 两者都在 `custom` 的配置回调里一次做完，与工厂 `ContextMenu::make` 同一套语义。
  return custom<ContextMenu>(c, [&](ContextMenu& menu) {
    menu.anchor_ = anchor;
    if (menu.panel() != nullptr) menu.panel()->set_items(std::move(items));
  }, props);
}


auto list(Composer& c, const std::vector<ListItemData>& items,
          std::function<void(std::size_t)> on_click, const BoxProps& props) -> Element& {
  return custom<List>(c, [&items, &on_click](List& list_element) {
    std::vector<List::Entry> entries;
    entries.reserve(items.size());
    for (const auto& item : items) {
      List::Entry entry{};
      entry.key = item.key;
      entry.label = item.label;
      // ⚠ 副行必须一并搬（否则 DSL 侧给了值也画不出来——`Entry` 曾经没这个字段，
      // 那是「数据模型有、转接不搬」的典型缺陷）。
      entry.subtitle = item.subtitle;
      entry.icon = item.icon;
      entries.push_back(std::move(entry));
    }
    list_element.sync_items(entries);
    if (on_click) {
      // List 的统一回调口是 on_select（点击/键盘/协议 invoke 都汇聚到 select→on_select；
      // Entry::on_activate 是「项级回调」，会覆盖 bind_item 的选中链路，不用它）
      list_element.set_on_select([on_click](std::size_t index) { on_click(index); });
    }
  }, props);
}

auto select(Composer& c, const std::vector<SelectOptionData>& options,
            std::optional<std::size_t> selected,
            std::function<void(std::size_t)> on_change, const BoxProps& props) -> Element& {
  return custom<Select>(c, [&](Select& widget) {
    std::vector<SelectOption> list;
    list.reserve(options.size());
    for (const auto& option : options) {
      list.push_back(SelectOption{option.value, option.label});
    }
    widget.set_options(std::move(list));
    widget.set_selected_index(selected);
    if (on_change) {
      // `Select::on_change` 传的是**选中项的 value 文本**（组件不知道调用方的索引语义）。
      // 声明式入口要的是「第几项」——按 value 反查（options 是本次声明的快照）。
      widget.on_change = [on_change, options](std::string_view value) {
        for (std::size_t index = 0; index < options.size(); ++index) {
          if (options[index].value == value) {
            on_change(index);
            return;
          }
        }
      };
    }
  }, props);
}

auto table(Composer& c, const std::vector<TableColumnData>& columns,
           const std::vector<std::vector<std::string>>& rows,
           std::function<void(std::size_t)> on_row_click, const BoxProps& props) -> Element& {
  return custom<Table>(c, [&](Table& widget) {
    std::vector<TableColumn> list;
    list.reserve(columns.size());
    for (const auto& column : columns) {
      TableColumn entry{};
      entry.name = column.label;   // 组件字段叫 `name`（表头文本），声明式条目叫 `label`
      entry.width = column.width;
      list.push_back(std::move(entry));
    }
    widget.set_columns(std::move(list));
    widget.clear_rows();
    for (const auto& row : rows) widget.add_row(row);
    if (on_row_click) widget.set_on_row_click(std::move(on_row_click));
  }, props);
}

auto tree(Composer& c, const std::vector<TreeNodeData>& nodes,
          std::function<void(const std::string&, bool)> on_toggle,
          std::function<void(const std::string&)> on_select, const BoxProps& props) -> Element& {
  return custom<Tree>(c, [&](Tree& widget) {
    std::vector<TreeNode> list;
    list.reserve(nodes.size());
    for (const auto& node : nodes) {
      TreeNode entry{};
      entry.key = node.key;
      entry.label = node.label;
      entry.expanded = node.expanded;
      entry.is_dir = node.is_dir;
      entry.depth = node.depth;
      entry.icon = node.icon;
      list.push_back(std::move(entry));
    }
    widget.sync_nodes(list);   // 按 key 对齐（同 `Tree::sync_nodes` 语义）
    if (on_toggle) {
      widget.on_toggle = [on_toggle](std::string_view key, bool expanded) {
        on_toggle(std::string(key), expanded);
      };
    }
    if (on_select) {
      widget.on_select = [on_select](std::string_view key) { on_select(std::string(key)); };
    }
  }, props);
}

auto tabs(Composer& c, const std::vector<TabData>& items, std::size_t active,
         std::function<void(std::size_t)> on_change,
         std::function<void(const std::string&)> on_close, const BoxProps& props) -> Element& {
  return custom<Tabs>(c, [&](Tabs& tabs_element) {
    std::vector<Tabs::Tab> list;
    list.reserve(items.size());
    for (const auto& item : items) {
      list.push_back(Tabs::Tab{item.key, item.label, item.modified, item.closable});
    }
    tabs_element.sync_tabs(list);   // 按 key 复用（id/活动态保持）
    tabs_element.set_active(active);
    if (on_change) {
      tabs_element.on_change = [on_change](std::size_t index) { on_change(index); };
    }
    if (on_close) {
      tabs_element.on_close = [&tabs_element, on_close](std::size_t index) {
        // 回调给「key」而不是索引：索引会随标签增删漂移，key 才是业务身份。
        // ⚠ 用 `tab_key` 而非 `tab_label`：「标签名 ≠ key」时两者分叉
        //（如 `untitled-1.txt` vs `untitled-1`）——旧写法拿 label 回去，
        // 调用方按 key 对账对不上，关闭静默落空。
        if (index < tabs_element.tab_count()) {
          on_close(std::string(tabs_element.tab_key(index)));
        }
      };
    }
  }, props);
}

}  // namespace st::ui::dsl
