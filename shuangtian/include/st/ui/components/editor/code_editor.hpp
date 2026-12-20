#pragma once

/// 代码编辑器组件：**可编辑 + 语法高亮 + 行号 + 选择/撤销**，面向"文件编辑器"场景。
///
/// ## 架构（2026-12-17 重写）
///
/// 本类现在是**门面**：它自己只负责「把各层接起来 + 分层绘制」，具体职责全部下沉：
///
/// | 层 | 职责 | 文件 |
/// |---|---|---|
/// | `TextView` | 文本是什么、怎么改、撤销栈 | `st/ui/text/text_view.hpp` |
/// | `LineStore` | 第 N 行是什么（行标记/诊断/行尾文字） | `st/ui/text/line_store.hpp` |
/// | `LayoutEngine` | 逻辑行 → 视觉行（软换行）、行盒几何 | `st/ui/text/layout_engine.hpp` |
/// | `CoordinateMapper` | 四种坐标互转 | `st/ui/text/coordinate_mapper.hpp` |
/// | `Gutter` | 左侧列（行号/改动条/诊断点） | `st/ui/text/gutter.hpp` |
///
/// 为什么这样分：重写前本类 5341 行、103 个成员变量、`paint_content` 单个函数
/// 1097 行，同一个事实被多处复制（"这一行是什么"有 5 份副本），任何一处漏更新
/// 就是一个缺陷。分层的目标是让**每一类事实只有一个持有者**。
///
/// ## 能力
///
/// - **语法高亮**：内置 30 种语言（C/C++/Rust/Go/Python/JS/TS/Java/C#/Kotlin/Swift/
///   Ruby/PHP/Lua/SQL/HTML/XML/CSS/SCSS/JSON/YAML/TOML/INI/Shell/Dockerfile/Makefile/
///   CMake/Markdown/Diff/Protobuf…），支持自定义语言与增量重扫；
/// - **编辑**：插入/删除、UTF-8 光标移动、Home/End、跨行选择、双击选词/三击选行、
///   全选、复制剪切粘贴、撤销重做、Tab 缩进、Ctrl+/ 注释、回车自动缩进、括号配对高亮；
/// - **查找替换**：全部命中高亮、环绕跳转、替换（走撤销栈）；
/// - **软换行**：`WrapMode::None`（默认，不折行）/ `Char` / `Word`（含中文按字断行）；
/// - **滚动**：垂直 + 水平，行号槽固定；
/// - **只读模式**：`set_read_only(true)` 即"带高亮的代码查看器"。
///
/// ## 坐标系
///
/// 全部为**逻辑像素**；文本索引为 **UTF-8 字节偏移**且落在码点边界。
/// 行/列换算一律走 `CoordinateMapper`，不要在组件里自己乘行高。

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "st/text/highlight.hpp"
#include "st/ui/core/blink.hpp"
#include "st/ui/core/child_pool.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/text/caret_model.hpp"
#include "st/ui/text/coordinate_mapper.hpp"
#include "st/ui/text/gutter.hpp"
#include "st/ui/text/indent_guide_model.hpp"
#include "st/ui/text/layout_engine.hpp"
#include "st/ui/text/line_store.hpp"
#include "st/ui/text/text_view.hpp"

namespace st::ui {

/// 编辑器内容的内边距（两个翻译单元共用，定义在本处避免各写一份）。
inline constexpr float kEditorInsetX = 8.0F;
inline constexpr float kEditorInsetY = 6.0F;

/// 主题内容快照（判"主题真的换了吗"，避免每帧重算调色板）。
struct EditorThemeSnapshot {
  ThemeMode mode{ThemeMode::Light};
  std::string name{};
  float font_base{-1.0F};
  math::Color text{};
  math::Color surface_sunken{};
  math::Color surface_alt{};
  math::Color syntax_plain{};
  math::Color syntax_keyword{};
  math::Color syntax_string{};
  math::Color syntax_comment{};
  math::Color syntax_number{};
  math::Color syntax_current_line{};
  math::Color syntax_cursor{};

  [[nodiscard]] static auto of(const Theme& theme) noexcept -> EditorThemeSnapshot;
  [[nodiscard]] auto operator==(const EditorThemeSnapshot& rhs) const noexcept -> bool = default;
};

/// 诊断标记（波浪线 + 行号槽坏标）。
struct EditorDiagnostic {
  std::size_t line{1};     ///< 1 起
  std::size_t begin{0};    ///< 行内字节偏移
  std::size_t end{0};
  std::uint8_t severity{1};   ///< 1 = error / 2 = warning / 3 = info
  std::string message{};
};

class CodeEditor : public Element {
 public:
  // ———————————————————————— 视图状态（切标签用）————————————————————————

  /// 撤销/重做的一步。存**编辑描述**而非整份文本副本
  /// （重写前每步存一份全文，10 万行文件敲一个字符就是 1 MB 一步）。
  struct EditStep {
    std::size_t offset{0};
    std::string removed{};
    std::string inserted{};
    std::size_t cursor_before{0};
    std::size_t cursor_after{0};
    [[nodiscard]] auto operator==(const EditStep& other) const -> bool = default;
  };

  /// 视图状态快照：切走再切回时保住"看到哪儿、能撤回什么"。
  struct ViewState {
    std::size_t cursor{0};
    std::size_t anchor{0};
    float scroll_x{0.0F};
    float scroll_y{0.0F};
    std::vector<EditStep> undo{};
    std::vector<EditStep> redo{};
    [[nodiscard]] auto operator==(const ViewState& other) const -> bool = default;
  };

  [[nodiscard]] auto capture_view_state() const -> ViewState;
  /// 恢复视图状态（**必须在 `set_text` 之后**）。
  void restore_view_state(ViewState state);

  CodeEditor();
  ~CodeEditor() override;
  CodeEditor(const CodeEditor&) = delete;
  auto operator=(const CodeEditor&) -> CodeEditor& = delete;

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "CodeEditor"; }
  [[nodiscard]] auto role() const noexcept -> Role override { return Role::Code; }

  // ———————————————————————— 内容 ————————————————————————

  /// 设定全文。光标/选择夹取到合法位置，**清撤销栈**（语义是"换了一份文档"）。
  /// 不触发 `on_change`（程序化装载 ≠ 用户编辑）；要触发走属性面 `set_property("text")`。
  void set_text(std::string text);

  /// 整文替换但**保留光标/滚动/撤销**（“重排”专用，不会把光标打回行首）。
  ///
  /// ## 为何不能用 `set_text` 代替（本条是最贵的一个坑）
  ///
  /// `set_text` 的语义是**换了一份文档**：光标归 0、滚动回顶、清空撤销栈。
  /// 而很多场景要的只是“内容重算了一遍”（宿主重新格式化、差异接受后重排、
  /// 外部高亮更新后重调）——那些场景用 `set_text` 就是：
  ///   · 每敲一个字光标跳回行首；
  ///   · 撤销历史莫名消失；
  ///   · 视口回顶。
  ///
  /// 本方法的做法：把光标/选择按**（逻辑行, 列）**记下来，替换后按同一坐标
  /// 重新定位（行或列超出新文本时夹到末尾）。用逻辑行而不是视觉行——
  /// 折行重算后同一个视觉行号会指向别的内容。
  void replace_text_keep_state(std::string text);

  /// 同上，但作为**一次可撤销的编辑**（用户主动做的整体替换）。
  ///
  /// 与 `replace_text_keep_state` 的差别只有一条：本方法会往撤销栈压一条
  /// “替换前”的快照。用于“接受一块差异”这类用户操作——不压栈的话
  /// `undo` 会跳回上一个手打步骤，把接受和之前的输入一起撤掉。
  void replace_text_as_edit(std::string text);
  [[nodiscard]] auto text() const -> const std::string&;
  [[nodiscard]] auto line_count() const -> std::size_t;
  [[nodiscard]] auto line_text(std::size_t line) const -> std::string_view;   ///< 1 起
  /// 某行（1 起）在全文里的**起始字节偏移**。行号越界返回文本长度。
  ///
  /// 为何要单独给接口：宿主（差异视图）需要反复做"行号 → 偏移"的换算，
  /// 若让它们自己 `for` 累加行长度，在大文件上就是 O(n²)（实测遍历一次几百毫秒）。
  [[nodiscard]] auto line_offset(std::size_t line) const -> std::size_t;

  /// 内容变更回调（用户编辑/撤销/重做触发；`set_text` 不触发）。
  ///
  /// 参数是**全文**：宿主拿到即可直接重算（差异、语法、LSP）——
  /// 不必再回查 `text()`（那在大文件上是一次拷贝）。
  std::function<void(std::string_view)> on_change{};

  /// 制表符显示宽度（仅影响**渲染**，不改文本；默认 4）。
  void set_tab_width(std::size_t width);
  [[nodiscard]] auto tab_width() const noexcept -> std::size_t { return tab_width_; }

  /// 是否画缩进参考线（默认开）。
  void set_indent_guides(bool value) noexcept;

  /// 行号列的显示开关（IDEA 的 `EditorSettings.isLineNumbersShown`）。
  void set_show_line_numbers(bool value);
  [[nodiscard]] auto show_line_numbers() const noexcept -> bool { return show_line_numbers_; }

  /// **右侧行号槽**：`true` = 右侧也显示行号（对比视图每一半都能看到自己的行号）。
  ///
  /// 默认 `false`（右侧槽不装列，宽度 0，不影响几何）。
  /// 与 `set_show_line_numbers` 正交：可以只左侧、只右侧、或两侧都有。
  void set_mirror_gutter(bool value);
  [[nodiscard]] auto mirror_gutter() const noexcept -> bool { return mirror_gutter_; }

  /// **行号转换器**（对应 IDEA 的 `LineNumberConverter`，见
  /// `DiffLineNumberConverter.java`）：把“本侧第 N 行”显示成转换后的值。
  ///
  /// 契约与 IDEA 一致：
  /// * 入参是**本侧行号**（1 起）；
  /// * 返回 0 = **该行不显示行号**（IDEA 用 `null`，典型用途是差异视图的填充行）；
  /// * 未设置（默认）= 显示本侧真实行号。
  ///
  /// 为何是“转换器”而不是“给右槽一个行号来源”：IDEA 的两侧编辑器**各自**
  /// 显示自己的行号，只是各自装一个转换器把行号换成该视图该显示的值
  ///（`DiffUtil.installLineConvertor` 对每一侧都调一次）。
  /// 也就是说 —— **行号永远是“本侧”的**，左右槽用同一个转换器；
  /// 不该出现“左侧显示 A 文件行号、右侧显示 B 文件行号”这种镜像，
  /// 那样滚动后两边对不上。
  void set_line_number_converter(std::function<std::size_t(std::size_t)> converter);
  /// 当前是否有转换器（无 = 显示真实行号）。
  [[nodiscard]] auto has_line_number_converter() const noexcept -> bool {
    return static_cast<bool>(line_number_converter_);
  }

  /// 右侧槽的直接访问面（宿主往它装自定义列，如差异视图的接受/还原箭头）。
  ///
  /// 装完必须调 `set_mirror_gutter(true)` 或直接调 `set_show_line_numbers`
  /// 之外的方式让几何重算——最稳的是 `mark_layout_dirty()`。
  [[nodiscard]] auto right_gutter() -> Gutter& { return right_gutter_; }

  /// 第 `row` 个**视觉行**对应的行号（1 起；越界返回 0）。
  [[nodiscard]] auto line_number_at_row(std::size_t row) const -> std::size_t;
  [[nodiscard]] auto indent_guides() const noexcept -> bool { return indent_guides_; }

  /// 自动配对的开关（输入 `(` 自动补 `)`）。关闭后输入完全照原样落盘。
  void set_auto_pairs(bool value) noexcept { auto_pairs_ = value; }
  [[nodiscard]] auto auto_pairs() const noexcept -> bool { return auto_pairs_; }

  // ———————————————————————— 语言与高亮 ————————————————————————

  void set_language(std::string name);
  [[nodiscard]] auto language() const -> const std::string&;
  /// 全部可识别的语言名（规范名 + 别名 + 扩展名，升序去重）。
  /// 语言选择器用；转发到 `text::supported_languages()`。
  [[nodiscard]] static auto available_languages() -> std::vector<std::string>;
  /// 直接绑定自定义语言规则（优先级高于 `set_language`）。
  void set_language_spec(std::shared_ptr<const text::LanguageSpec> spec);

  /// **外部高亮**：宿主（如 LSP）给定每行的 token，组件不再自己跑词法器。
  ///
  /// 两个重载：按行分组的表（推荐，与 `highlight_lines` 输出同口径）与
  /// **扁平 token 列表**（旧的 `highlight_with` 口径——自动按行拆开）。
  void set_external_highlight(std::vector<std::vector<text::Token>> tokens);
  void set_external_highlight(std::vector<text::Token> tokens);
  void clear_external_highlight();
  [[nodiscard]] auto has_external_highlight() const noexcept -> bool {
    return external_highlight_;
  }
  /// 已上色的行数（进度/自检用）。
  [[nodiscard]] auto highlighted_line_count() const -> std::size_t;

  // ———————————————————————— 软换行 ————————————————————————

  void set_wrap_mode(WrapMode mode);
  [[nodiscard]] auto wrap_mode() const noexcept -> WrapMode;

  /// 缩进单位（默认 4 个空格）。
  void set_indent_unit(std::string unit);
  [[nodiscard]] auto indent_unit() const -> const std::string& { return indent_unit_; }

  /// 默认行距倍数（1.05 —— 比 1.0 略松，代码块长时间阅读更舒服）。
  static constexpr float kDefaultLineSpacing = 1.05F;
  /// 行距倍数（1.0 = 紧凑）。影响行高，因此会触发重排。
  void set_line_spacing(float spacing);
  [[nodiscard]] auto line_spacing() const noexcept -> float { return line_spacing_; }

  /// 字号覆写（0 = 跟随主题）。  ///
  /// 为什么需要：差异视图要能单独把两栏字号设得小一点，而字号是排版度量的一部分，
  /// 不能只改主题（那是全局的）。
  void set_font_size(float size);
  /// 字号缩放倍数（相对主题基准字号；1.0 = 不缩放）。
  void set_font_scale(float scale);
  [[nodiscard]] auto font_scale() const noexcept -> float { return font_scale_; }
  /// 当前生效字号（覆写值；未覆写时为上一次主题的基准字号）。
  [[nodiscard]] auto font_size() const noexcept -> float;

  // ———————————————————————— 光标与选择 ————————————————————————

  // —— 主光标（单光标语义：多光标时指向"主"那个）——
  [[nodiscard]] auto cursor_index() const noexcept -> std::size_t;
  void set_cursor_index(std::size_t index);
  [[nodiscard]] auto selection() const -> std::pair<std::size_t, std::size_t>;
  [[nodiscard]] auto has_selection() const noexcept -> bool;
  [[nodiscard]] auto selected_text() const -> std::string;
  void select_all();
  void clear_selection();
  void set_selection(std::size_t begin, std::size_t end);

  [[nodiscard]] auto cursor_line() const -> std::size_t;      ///< 1 起
  [[nodiscard]] auto cursor_column() const -> std::size_t;    ///< 1 起（码点列）
  void goto_line(std::size_t line);

  // —— 多光标 ——

  /// 全部光标（升序副本）。
  [[nodiscard]] auto carets() const -> const CaretModel& { return carets_; }
  [[nodiscard]] auto caret_count() const noexcept -> std::size_t { return carets_.size(); }
  [[nodiscard]] auto has_multiple_carets() const noexcept -> bool { return carets_.has_multiple(); }

  /// 在给定偏移处**加一个光标**（存在则不加）。`make_primary` = 新的成为主光标。
  ///
  /// 交互约定（与 VSCode / IDEA 一致）：
  /// * `Alt+点击` → 在点击位置加一个光标（不清除已有的）；
  /// * `Ctrl+点击` → **跳转**（交给宿主，比如跳到定义），**不加光标**。
  auto add_caret(std::size_t offset, bool make_primary = true) -> bool;
  /// 移除第 `index` 个光标（只剩一个时拒绝）。
  auto remove_caret(std::size_t index) -> bool;
  /// 只保留主光标（Esc 的语义）。
  void remove_secondary_carets();
  /// 把全部光标设为给定集合（"全选同类词"的结果走这里）。
  void set_carets(std::vector<CaretState> states, std::size_t primary_index = 0);

  /// **选中全部同词**（Ctrl+Shift+L 语义）：以主光标的词/选区为样本，
  /// 把文档里所有相同文本都变成独立选区。返回新增的光标数。
  ///
  /// 命中数超过 `CaretModel::kMaxCarets` 时只取前那个上限个（防大文件炸掉）。
  auto select_all_occurrences() -> std::size_t;

  // ———————————————————————— 编辑 ————————————————————————

  void insert_text(std::string_view inserted);

  /// 自动配对插入（`auto_pairs` 开关控制）。
  ///
  /// 处理四种情形（与 IDEA / VSCode 一致）：
  /// * **跳过闭符**：光标右侧就是同一个闭符 → 只前移，不重复插入
  ///   （“敲了 `(` 自动补 `)`，再敲 `)` 不会变成 `())`”）
  /// * **包裹选区**：有选区时用配对包住它（`(` 包成 `(...)`）
  /// * **引号只在词外配对**（`it's` 不被破坏）
  /// * **括号只在行尾/空白/闭符前补右半**（`f(x)` 里手动敲 `)` 不该变成 `f(x))`）
  ///
  /// 返回 `true` = 已处理（调用方不要自己插入）。
  auto insert_with_pairs(std::string_view inserted) -> bool;

  /// Tab 是否插空格（`false` 插 `\t`）。
  void set_insert_spaces(bool value) noexcept { insert_spaces_ = value; }
  [[nodiscard]] auto insert_spaces() const noexcept -> bool { return insert_spaces_; }
  /// **多光标插入**：在每个光标处插入（有选区则替换）。单光标时等价于 `insert_text`。
  auto insert_text_multi(std::string_view inserted) -> bool;
  /// **多光标退格**：每个光标删前面一个码点（有选区删选区）。
  auto erase_backward_multi() -> bool;
  void replace_selection(std::string_view replacement);
  auto undo() -> bool;
  auto redo() -> bool;
  [[nodiscard]] auto can_undo() const noexcept -> bool;
  [[nodiscard]] auto can_redo() const noexcept -> bool;
  void indent_selection(bool reverse);
  auto toggle_comment() -> bool;
  auto select_next_occurrence() -> bool;
  auto move_lines(int delta) -> bool;

  // ———————————————————————— 剪贴板 ————————————————————————

  void copy_selection_to_clipboard();
  [[nodiscard]] auto paste_text_from_clipboard() const -> std::string;

  // ———————————————————————— 只读 ————————————————————————

  void set_read_only(bool value);
  [[nodiscard]] auto read_only() const noexcept -> bool;

  // ———————————————————————— 查找 ————————————————————————

  struct FindOptions {
    bool case_sensitive{false};
    bool whole_word{false};
  };

  auto set_find(std::string needle, FindOptions options) -> std::size_t;
  auto set_find(std::string needle) -> std::size_t;
  void clear_find();
  auto find_next(bool reverse = false) -> bool;
  auto replace_current(std::string_view replacement) -> bool;
  auto replace_all(std::string_view replacement) -> std::size_t;
  [[nodiscard]] auto find_match_count() const -> std::size_t;
  /// 当前查找词（空 = 未开启查找）。
  [[nodiscard]] auto find_needle() const -> const std::string& { return find_needle_; }
  /// 当前高亮的命中下标（`kNoFindMatch` = 无）。
  [[nodiscard]] auto find_active_index() const noexcept -> std::size_t { return find_active_; }
  /// 全部命中区间（升序、不重叠）。绘制与跳转共用同一份。
  [[nodiscard]] auto find_matches() const
      -> const std::vector<std::pair<std::size_t, std::size_t>>& {
    return find_matches_;
  }
  /// 无当前命中时的哨兵值。
  static constexpr std::size_t kNoFindMatch = static_cast<std::size_t>(-1);

  // ———————————————————————— 行标记 ————————————————————————

  /// 设置某行（1 起）的标记。`display_number` 见 `LineStore`。
  void set_line_mark(std::size_t line, LineMarkData mark);
  void clear_line_mark(std::size_t line);
  void clear_line_marks();

  /// 旧宿主的枚举名（`CodeEditor::LineMark::Added` 这类写法）——
  /// 与 `LineMarkKind` 同一套值，只为不让 26 个宿主的写法全改。
  using LineMark = LineMarkKind;

  /// 旧宿主的批量接口：`{line, LineDecoration}` 列表一次设完。
  ///
  /// `LineDecoration` 是扁平便利结构（`line` / `mark` / `end_text` / …），
  /// 本组件内部用它对应的 `LineMarkData`（多一层 `inline_ranges`/`diagnostics`）。
  /// 这里把它转成内部结构——宿主不必自己拼 `LineMarkData`。
  struct LineDecoration {
    std::size_t line{0};
    LineMarkKind mark{LineMarkKind::None};
    std::size_t number{0};
    bool gutter_bar{false};
    std::string end_text{};
  };
  void set_line_decorations(std::vector<LineDecoration> decorations);
  /// 内部完整版的批量接口（先清后设）。
  void set_line_marks(std::vector<std::pair<std::size_t, LineMarkData>> marks);

  /// 一条**行间分隔线**（差异视图里"对面在此缺内容"的标记）。
  struct LineSeparator {
    /// 画在第几行**之上**（0 基逻辑行；行数 = 文件末尾）。
    std::size_t before_line{0};
    /// 颜色（通常取差异色）。
    std::uint32_t color{0};
    /// 该处缺了几行（≥1）。用于把线画粗一点，让人看出缺失的规模。
    std::size_t missing_lines{1};

    [[nodiscard]] auto operator==(const LineSeparator& other) const -> bool = default;
  };

  /// 设定行间分隔线（整批替换）。
  ///
  /// 为什么是编辑器自己的能力而不是宿主的自绘：分隔线要**跟着内容滚**、
  /// 按**行高**定位、且只画在可视区内——这些几何只有编辑器自己知道
  ///（滚动量、软换行后的行 y、行号槽宽度）。宿主在外面算必然与内容错位。
  ///
  /// 与 `set_line_marks` 的分工：那个给**某一行**上色/加图标；
  /// 本方法画的是**行与行之间**的一条横线（不属于任何一行）。
  void set_line_separators(std::vector<LineSeparator> separators);
  /// 同义（旧名）。
  void clear_line_decorations() { clear_line_marks(); }

  /// 当前可见的逻辑行区间 `[first, last]`（1 起）；尚未布局时返回 `{1, 1}`。
  [[nodiscard]] auto visible_line_range_now() const -> std::pair<std::size_t, std::size_t>;

  /// 主光标在屏幕坐标里的矩形（自动补全弹层定位用）。
  ///
  /// 尚未布局时返回空矩形（`width == 0`）——调用方应先判空再定位。
  [[nodiscard]] auto caret_screen_rect() const -> math::Rect;

  /// 指针形态按位置细分（正文 `Text`，行号栏 / 滚动条 `Arrow` / `Hand`）。
  ///
  /// 为何必须覆写：基类默认返 `cursor()`，整个控件就一个形态——鼠标扫过行号栏、
  /// 滚动条、正文全是 I 型光标，用户看不出“这里能不能点”。
  [[nodiscard]] auto cursor_at(math::Point point) const noexcept -> MouseCursor override;
  /// 批量设置诊断（会同时填 `LineStore` 的 diagnostics 与行号槽坏标）。
  void set_diagnostics(std::vector<EditorDiagnostic> diagnostics);

  // ———————————————————————— 诊断查询 ————————————————————————

  /// 某行上最严重的一级（0 = 无诊断；1/2/3 同 `EditorDiagnostic::severity`）。
  [[nodiscard]] auto severity_on_line(std::size_t line) const -> std::uint8_t;

  /// 指定偏移处的诊断（取范围内 severity 最严重的那条）。
  [[nodiscard]] auto diagnostic_at(std::size_t offset) const -> const EditorDiagnostic*;

  /// 指定屏幕坐标上的诊断（宿主鼠标悬停时用）。
  [[nodiscard]] auto diagnostic_at_point(math::Point point) const -> const EditorDiagnostic*;

  /// 某行上的诊断数量。
  [[nodiscard]] auto diagnostic_count_on_line(std::size_t line) const -> std::size_t;
  /// 行号栏行内动作：给定行返回符号（空串 = 不显示），点击回调。
  void set_gutter_action(std::function<std::string(std::size_t)> glyph,
                         std::function<bool(std::size_t)> activated);

  // ———————————————————————— 滚动 ————————————————————————

  [[nodiscard]] auto scroll_offset() const -> math::Point;
  void set_scroll_offset(math::Point offset);
  /// 相对滚动（`scroll_by` 的语义：正数向右/向下）。
  void scroll_by(float dx, float dy);
  /// 内容变化时的回调（宿主可能要同步其他视图，如差异面板）。
  std::function<void()> on_scroll{};

  /// 末行之后能不能继续滚（`true` = 末行可以滚到窗口顶部，便于屏幕底部留白写作）。
  void set_scroll_beyond_last_line(bool value);
  [[nodiscard]] auto scroll_beyond_last_line() const noexcept -> bool {
    return scroll_beyond_last_line_;
  }

  /// 可见行查询（供宿主做“当前能看到哪几行”的判断）。
  [[nodiscard]] auto first_visible_line() const -> std::size_t;   ///< 1 起

  /// 一行的**行盒高度**（逻辑像素）。
  ///
  /// 公开理由：宿主要在编辑器外面按"第 N 行在哪儿"摆装饰
  ///（差异视图的中缝接受按钮就落在这里）。宽度类接口早已公开
  ///（`content_width` 等），高度却只能靠 `bounds_` 猜——那是两个不同口径。
  [[nodiscard]] auto line_height() const -> float;

  /// 纵向滚动量（内容坐标）。
  ///
  /// 与 `first_visible_line()` 的分工：那个是**行号**，这个是**像素**
  /// （行高非整数时两者不能互相换算——`first_visible_line` 内部是夹取取整的）。
  [[nodiscard]] auto scroll_y() const -> float;
  [[nodiscard]] auto last_visible_line() const -> std::size_t;    ///< 1 起
  [[nodiscard]] auto visible_line_count() const -> std::size_t;
  /// 光标列的 X 坐标（相对文本区左缘；已扣除横向滚动）。
  [[nodiscard]] auto caret_offset_x() const -> float;
  /// 把某行（1 起）滚入视野——**最小滚动**：已可见就不动，否则恰好贴到视口边。
  ///
  /// 这是「跟随光标」的语义（打字时代码不该乱滚）。要「跳到某处」请用
  /// `scroll_to_line_centered`：最小滚动会把目标压在底边，看不到后文。
  void scroll_to_line(std::size_t line);

  /// 把某行（1 起）滚到视口**垂直中线**——跳转类操作该用的滚动方式。
  ///
  /// 靠近文件头/尾时无法真居中，会自然夹取（由 `clamp_scroll` 兜住）。
  void scroll_to_line_centered(std::size_t line);

  // ———————————————————————— Element ————————————————————————

  void measure(const RenderContext& context, const Constraints& constraints) override;
  void arrange(const RenderContext& context, math::Rect rect) override;
  void paint_content(const RenderContext& context, raster::Surface& canvas) const override;
  auto on_event(const RenderContext& context, Event& event) -> bool override;
  void apply_theme(const Theme& theme) override;

  // ———————————————————————— 控制通道（属性面 / 动作面）————————————————————————

  [[nodiscard]] auto get_property(std::string_view name) const
      -> std::optional<std::string> override;
  auto set_property(std::string_view name, std::string_view value) -> bool override;
  [[nodiscard]] auto property_names() const -> std::vector<std::string_view> override;
  /// 只读属性（诊断与内部状态回读）：列在这里而不是 `property_names()`。
  ///
  /// 为何必须分开：`property_names()` 的契约是**可写**属性，
  /// 与 `readonly_property_names()` 不能重叠（回归：
  /// `contract_property_name_lists_are_well_formed`）。诊断类属性只有 getter，
  /// 放进可写列表会让“声明可写、实际写不进去”成为隐患。
  [[nodiscard]] auto readonly_property_names() const -> std::vector<std::string_view> override;
  [[nodiscard]] auto invoke_action(std::string_view action, std::string_view argument)
      -> bool override;

  // ———————————————————————— 测试用 ————————————————————————

  /// 走一遍高亮重建（等价于绘制路径里那一步）。
  void rebuild_line_geometry_for_test() const;
  /// 有多少行的 token 非空（正交量：与"扫到第几行"不同）。
  [[nodiscard]] auto token_line_count_for_test() const -> std::size_t;
  /// 视觉行数（软换行后与 `line_count` 不同）。
  [[nodiscard]] auto visual_row_count_for_test() const -> std::size_t;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;

  // —— 五层（见文件头架构表）——
  TextView text_{};
  LineStore lines_{};
  /// 排版引擎：是**派生缓存**（由文本 + 字体 + 视口宽算出来），
  /// 所以在 `paint_content`（const）里允许重建——它不改语义状态。
  mutable LayoutEngine layout_{};
  Gutter gutter_{};
  /// **右侧**行号槽（IDEA 的“双 gutter”/对比视图用）。
  ///
  /// 默认不装任何列（`total_width()` 为 0，不占位置）——所以加上它不会
  /// 改变普通编辑器的任何几何。只有显式往里装列（`install_line_numbers` 等）
  /// 或调 `set_mirror_gutter(true)` 时才显形。
  ///
  /// 为何是**两个槽**而不是一个槽两边加列：`Gutter` 的坐标体系是“起于左缘的一个条”，
  /// 列序、命中、绘制全按 x 递增算。硬塞右侧列就得给每个区加“反向布局”标志，
  /// 而那会把命中与绘制的单一口径拆成两套。两槽各自“从左到右”，语义干净。
  Gutter right_gutter_{};
  /// 右侧槽是否显示（装列 + 参与几何）。
  bool mirror_gutter_{false};
  /// 把 `line_number_converter_` 的结果写进左右两槽的行号数据源。
  void refresh_line_numbers();
  /// 按当前可见区**重建槽内动作按钮**（真实 `Button`，不是自绘）。
  ///
  /// 命中与指针都由按钮自己负责；这里只要把它们摆到"动作列 × 该行 Y"上。
  /// 每次绘制重建一屏（几十个），文件几万行也不会撑爆元素树。
  void sync_gutter_buttons(const RenderContext* context);   // nullptr = 滚动路径（无度量）
  /// 滚动后**只挪位置**（不需要 RenderContext，见实现里的说明）。
  void reposition_gutter_buttons();
  /// 动作列宽度（槽内那一格的宽；无动作时 0）。
  [[nodiscard]] auto gutter_action_width() const -> float;
  /// 按当前 `show_line_numbers_` / `mirror_gutter_` 重装两侧行号列。
  ///
  /// `Gutter::install_line_numbers` 的 `show_if` 是**构造时捕获的闭包**，
  /// 状态变了必须重装——否则闭包里读到的还是旧值，列不会跟着显隐
  ///（与 `Element::apply_theme` 里"主题没变就 return"同一类陷阱）。
  void install_gutter_columns();

  /// 行号转换器（IDEA `LineNumberConverter` 的对应物）：本侧行号 → 显示值，
  /// 返回 0 = 不显示。左右槽**共用**它（两边都是“本侧行号”）。
  std::function<std::size_t(std::size_t)> line_number_converter_{};
  // 右槽**共用** `lines_`：两侧显示的都是“本侧行号”，同一份数据即可。
  // （曾经给右槽单开一个 `LineStore` 想存“对侧行号”——那是错的：
  //  IDEA 的两侧编辑器各自显示自己的行号，靠 `LineNumberConverter` 映射，
  //  不是互相镜像。见 `set_line_number_converter` 的注释。）

  // —— 高亮 ——
  std::string language_{};
  std::shared_ptr<const text::LanguageSpec> spec_{};
  mutable std::vector<std::vector<text::Token>> line_tokens_{};
  /// 已扫过的**文本指纹**（判要不要重扫；见 `rebuild_tokens`）。
  mutable std::string token_text_stamp_{};
  /// 外部提供的高亮表（`set_external_highlight`）；非空时不再跑内置词法器。
  std::vector<std::vector<text::Token>> external_tokens_{};
  bool external_highlight_{false};

  // —— 光标与选择 ——
  /// **多光标模型**（单光标是它的退化情形：只含一个元素）。
  ///
  /// 为何不保留 `cursor_` / `anchor_` 两个裸字段：多光标下"光标在哪"变成一组事实，
  /// 而一组事实需要排序/去重/合并重叠/保主光标四条不变量——那些都在 `CaretModel` 里。
  /// 对外接口（`cursor_index` / `set_cursor_index` 等）仍按**主光标**语义，
  /// 于是单光标代码无需改动。
  CaretModel carets_{};
  /// 是否处于拖选状态（用状态位而非 `event.button`：Win32 的 WM_MOUSEMOVE
  /// 不携带按键状态，按 button 判定在真窗口永远不触发）。
  bool selecting_{false};
  /// 悬停行（-1 = 无）——行背景高亮用。
  int hover_line_{-1};
  /// 输入法预编辑串（只是显示态：不进文本、不进撤销栈）。
  std::string preedit_{};
  int preedit_cursor_{0};

 public:
  /// 光标位置变化回调（宿主可据此联动状态栏）。
  std::function<void()> on_cursor_change{};
  /// Ctrl+点击回调（"跳到定义"这类跳转）。
  std::function<void(std::size_t index)> on_ctrl_click{};
  /// 右键回调（上下文菜单）。
  std::function<void(math::Point position)> on_context_menu{};

 private:

  // —— 滚动 ——
  math::Point scroll_{};
  /// 末行之后是否能继续滚（IDEA 的 `isAdditionalPageAtBottom`）。
  /// 末行能否滚到视口顶部（下方留白）。
  ///
  /// **默认开启**：写代码时光标常停在文件末尾，若末行只能贴底，
  /// 屏幕下半截永远是空的而视野被"顶死"在上半部分——主流编辑器
  ///（VSCode / IDEA）默认都允许越过末行滚动。
  bool scroll_beyond_last_line_{true};
  /// 原始诊断（查询面用；`lines_` 里那份是绘制用的）。
  std::vector<EditorDiagnostic> diagnostics_data_{};

  /// 上一帧画出的滚动条矩形（`cursor_at` 用；它拿不到 `RenderContext`，
  /// 无法现算文本宽度，只能用最近一帧的结果。鼠标事件必然发生在某帧之后，
  /// 一帧的滞后不可感知——与旧实现同一做法）。
  mutable math::Rect last_v_bar_rect_{};
  mutable math::Rect last_h_bar_rect_{};

  // —— 外观 ——
  bool read_only_{false};
  float font_size_override_{0.0F};
  /// `apply_theme` 写进 `style_.font_size` 的那个值（用于区分“主题同步的”与“用户写的”）。
  ///
  /// 为何需要：`apply_layout_property` 会先把 `set font_size=20` 写进
  /// `style_.font_size`（不经本类 `set_property`），而 `apply_theme` 也往同一
  /// 字段同步主题字号——没有这个快照就分不出两者。
  /// 实测代价：切主题 + `--st-ui-font-scale 1.5` 时字号停在旧值 14（期望 22.5）。
  mutable float synced_style_font_{0.0F};
  /// 字号缩放倍数（相对主题基准；`set_font_scale`）。
  float font_scale_{1.0F};
  /// 缩进单位（Tab 与回车自动缩进都用它）。默认 4 个空格——主流编辑器默认。
  std::string indent_unit_{"    "};
  /// 制表符渲染宽度（`set_tab_width`）。
  std::size_t tab_width_{4};
  /// 是否画缩进参考线。
  bool indent_guides_{true};
  /// 行号列是否显示（IDEA 的 `isLineNumbersShown`）。
  bool show_line_numbers_{true};
  /// 缩进线模型（文本/缩进参数变化时重建；见 `ensure_geometry_for_layout`）。
  mutable IndentGuideModel indent_model_;
  bool auto_pairs_{true};
  /// Tab 是否插空格（`false` 插 `\t`）。
  bool insert_spaces_{true};
  /// 行距倍数（见 `kDefaultLineSpacing`）。
  float line_spacing_{kDefaultLineSpacing};
  EditorThemeSnapshot theme_snapshot_{};
  mutable bool geometry_dirty_{true};

  // —— 行号栏动作列（差异视图的接受箭头等）——
  std::function<std::string(std::size_t)> gutter_glyph_{};
  /// `cursor_probe` 探针的最近结果（诊断用，见控制通道的 `cursor_name`）。
  MouseCursor cursor_probe_result_{MouseCursor::Arrow};
  /// 槽内动作按钮的复用池（框架 `ChildPool`：按行号 key 复用，不每帧重建）。
  ///
  /// 构造需要父元素（= 本编辑器），所以在构造函数初始化列表里初始化。
  ChildPool gutter_buttons_;
  /// 行间分隔线（差异视图的"对面缺内容"标记）。
  std::vector<LineSeparator> line_separators_{};
  std::function<bool(std::size_t)> gutter_activated_{};

  /// 用渲染上下文准备排版度量（字体/行高/视口宽），必要时重建断点与 token。
  void prepare_geometry(const RenderContext& context) const;
  /// 没有 `RenderContext` 时的几何准备（滚动夹取/`goto_line` 这类纯布局动作）。
  void ensure_geometry_for_layout() const;

  // —— 光标移动（事件处理用，见 code_editor_events.cpp）——
  void move_horizontal(int direction, bool extend);
  void move_vertical(int direction, bool extend);
  void move_word(int direction, bool extend);
  void move_to_line_edge(bool to_end, bool extend);
  void smart_home(bool extend);
  void scroll_cursor_into_view();

  // —— 编辑动作 ——
  void delete_selection();
  void erase_backward();
  void erase_forward();
  void erase_word(bool backward);
  void insert_newline();

  // —— 查询辅助 ——
  [[nodiscard]] auto word_bounds(std::size_t index) const
      -> std::pair<std::size_t, std::size_t>;
  [[nodiscard]] auto index_at_point(math::Point point) const -> std::size_t;
  [[nodiscard]] auto logical_line_at_y(float y) const -> std::size_t;
  [[nodiscard]] auto visible_row_count() const -> std::size_t;  [[nodiscard]] auto first_visible_logical_line() const -> std::size_t;
  [[nodiscard]] auto handle_key(const RenderContext& context, const Event& event) -> bool;
  /// 重建语法高亮 token（全量；增量重扫后续补）。
  void rebuild_tokens() const;
  /// 进程内剪贴板（双轨的本地那轨；无宿主时唯一可用）。
  [[nodiscard]] static auto editor_clipboard() -> std::string&;
  /// 现造一个坐标映射器（无状态；每次用的时候造，避免"映射表过期"这类缺陷）。
  [[nodiscard]] auto make_mapper() const -> CoordinateMapper;
  void notify_change();
  void clamp_scroll();

  // —— 槽几何：**全部左边界的唯一来源** ——
  //
  // 为何集中成三个函数：正文左边界、正文可宽、命中区共 9 处在各处现算
  // `bounds_.x + gutter_.total_width() + kEditorInsetX`。左右双槽后如果每处
  // 各自记得“还要加右槽宽”，漏一处就是错位（而且只在启用右槽时才现形）。
  [[nodiscard]] auto left_gutter_width() const -> float { return gutter_.total_width(); }
  [[nodiscard]] auto right_gutter_width() const -> float {
    return mirror_gutter_ ? right_gutter_.total_width() : 0.0F;
  }
  /// 竖直滚动条的粗细与外侧留白（逻辑像素）。
  ///
  /// 放在头文件而不是 `code_editor_scroll.cpp`：`content_width()` 要按它们
  /// **让出宽度**（否则文字排到滚动条底下）。几何常量与消费它的几何函数
  /// 放在同一处，才不会出现"两处各写一份、改一处漏一处"。
  static constexpr float kScrollBarThickness = 8.0F;
  static constexpr float kScrollBarMargin = 2.0F;

  /// 滚动条占用的宽度（不需要滚动条时为 0）。
  ///
  /// ## 为什么正文区必须扣掉它
  ///
  /// 滚动条是**浮在编辑器边缘的一条窄带**，它不属于正文。曾经的几何把正文区
  /// 算成"bounds 减两侧槽"，于是文字直接排到滚动条底下——实测：滚动条压住行尾字符
  /// （用户指出"滚动条宽度和内容重叠了"）。
  ///
  /// 判据与 `v_scroll_bar_rect` 同源：**内容高于视口**才出现滚动条。
  /// 两侧口径必须一致，否则会出现"留了宽度但没画条"（右侧空一窄条）。
  [[nodiscard]] auto scroll_bar_width() const -> float {
    // ⚠ **不要**在这里调 `viewport_size()`：它内部要 `content_width()`，
    // 而本函数又被 `content_width()` 调用 —— 会无限递归（实测栈溢出）。
    //
    // 竖直滚动条只取决于**高度**，所以直接算高度，绕开宽度那条链。
    if (bounds_.width <= 0.0F) {
      return 0.0F;
    }
    ensure_geometry_for_layout();
    const float content_height = layout_.content_height();
    const float viewport_height = bounds_.height - kEditorInsetY * 2.0F;
    return content_height > viewport_height ? kScrollBarThickness + kScrollBarMargin : 0.0F;
  }

  /// 正文区左缘（屏幕坐标）。
  [[nodiscard]] auto content_left() const -> float {
    return bounds_.x + left_gutter_width() + kEditorInsetX;
  }
  /// 正文区矩形（裁剪/命中/换行共用的**唯一几何来源**）。
  ///
  /// ## 滚动条只让**它所在的那一侧**
  ///
  /// 滚动条贴外侧：行号在右（`mirror_gutter_`）⇒ 条在**左**；否则在**右**。
  /// 正文区就在同一侧让出宽度 —— 让错侧等于没让（文字仍压在条上）。
  ///
  /// ⚠ `content_width` 必须由本函数派生，不能各自算一份：
  /// 曾经 `content_width` 减了 `bar` 而 `content_rect` 的 x 没跟着偏，
  /// 于是"宽度留了、位置没让"，行尾字符仍与滚动条重叠（用户两次指出）。
  [[nodiscard]] auto content_rect() const -> math::Rect {
    const float bar = scroll_bar_width();
    const float x = bounds_.x + left_gutter_width() + (mirror_gutter_ ? bar : 0.0F);
    return math::Rect{x, bounds_.y,
                      std::max(0.0F,
                               bounds_.width - left_gutter_width() - right_gutter_width() - bar),
                      bounds_.height};
  }
  /// 正文区宽度（不含两侧槽、内缩与滚动条）——**派生自 `content_rect`**。
  [[nodiscard]] auto content_width() const -> float {
    return std::max(0.0F, content_rect().width - kEditorInsetX * 2.0F);
  }

  // —— 查找（见 code_editor_find.cpp）——
  std::string find_needle_{};
  bool find_case_{false};
  bool find_word_{false};
  bool find_enabled_{false};
  std::size_t find_active_{kNoFindMatch};
  std::vector<std::pair<std::size_t, std::size_t>> find_matches_{};
  /// 行 → 该行范围内 `find_matches_` 的下标区间 `[first, second)`。
  /// 与 `find_matches_` **同批重建**（分家就会把高亮画到别的行上）。
  std::vector<std::pair<std::size_t, std::size_t>> find_line_ranges_{};

  void rebuild_find_matches();
  [[nodiscard]] auto find_range_of_line(std::size_t line) const
      -> std::pair<std::size_t, std::size_t>;
  void refresh_find_after_edit();

  // —— 滚动条（见 code_editor_scroll.cpp）——
  /// 拖拽状态（左键在滑块/轨道上按下后跟 move）。
  bool v_dragging_{false};
  bool h_dragging_{false};
  /// 指针是否悬停在某条滚动条上（`paint_scroll_bars` 据此决定要不要显形）。
  ///
  /// 为何需要：IDEA / VSCode / macOS 的滚动条都是**按需出现**的——平铺就画
  /// 一块灰色轨道会让编辑器显脏，且正文右侧无意义地被一道色带挖去一截。
  /// 只有指针进入（或正在拖）时才显形。
  bool v_bar_hovered_{false};
  bool h_bar_hovered_{false};
  float v_drag_offset_{0.0F};
  float h_drag_offset_{0.0F};

  [[nodiscard]] auto content_size() const -> math::Size;
  [[nodiscard]] auto viewport_size() const -> math::Size;
  [[nodiscard]] auto max_scroll() const -> math::Point;
  [[nodiscard]] auto v_scroll_bar_rect() const -> math::Rect;
  [[nodiscard]] auto h_scroll_bar_rect() const -> math::Rect;
  [[nodiscard]] auto v_scroll_thumb_rect() const -> math::Rect;
  [[nodiscard]] auto h_scroll_thumb_rect() const -> math::Rect;
  void paint_scroll_bars(const RenderContext& context, raster::Surface& canvas) const;

  /// 缩进参考线（照搬 IDEA：数据层给出「块」，这里把块画成竖线）。
  ///
  /// 为何单独一个方法：缩进线是**纯装饰**，它自己不持有任何状态，
  /// 只读 `indent_model_` 与主题色。独立出来后 `paint_content` 保持线性可读，
  /// 也方便把「线该画多高/多宽/什么颜色」三件事聚在一处讨论。
  void paint_indent_guides(const RenderContext& context, raster::Surface& canvas,
                           std::size_t first_row, std::size_t last_row) const;

  /// 配对括号引导线（IDEA 的 `HighlightBraceUsages` + 引导线）。
  ///
  /// 光标紧邻括号时：把那一对括号本身染色 + 在两者之间画一条竖线。
  /// 仅在光标在括号上时才画（与 IDEA 一致：平时不打扰）。

  /// 重建缩进线模型（文本/缩进参数变了才需要）。
  void rebuild_indent_model() const;

  /// `replace_text_keep_state` / `replace_text_as_edit` 的共同实现。
  void replace_text_impl(std::string text, bool as_edit);

  /// 第 `line` 行的第 `column` 视觉列上**是否有字符**。
  ///
  /// 用于跳过“线会穿过字”的位置（块内某行在该列正好有字，如对齐的宏、
  /// 续行运算符）。按 tab 制表位算列，与绘制同一口径。
  [[nodiscard]] auto column_has_char_at(std::size_t line, std::uint32_t column) const -> bool;
  void apply_v_scroll_drag(float pointer_y);
  void apply_h_scroll_drag(float pointer_x);
};

}  // namespace st::ui

// ── 自注册声明 ──────────────────────────────────────────────────────
#include "st/ui/core/component_registry.hpp"
ST_UI_COMPONENT(::st::ui::CodeEditor, "CodeEditor")
