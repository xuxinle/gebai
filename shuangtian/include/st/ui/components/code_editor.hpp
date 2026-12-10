#pragma once

/// 代码编辑器组件：**可编辑 + 语法高亮 + 行号 + 选择/撤销**，面向"文件编辑器"场景。
///
/// 能力
/// - **语法高亮**：内置 30 种主流语言（C/C++/Rust/Go/Python/JS/TS/Java/C#/Kotlin/Swift/Ruby/
///   PHP/Lua/SQL/HTML/XML/CSS/SCSS/JSON/YAML/TOML/INI/Shell/Dockerfile/Makefile/CMake/
///   Markdown/Diff/Protobuf…，按语言名/别名/扩展名识别）；
/// - **自定义语言**：`set_language_spec()` 直接绑定一份自定义规则，或向进程注册表
///   （`text::global_languages().register_language()`）注册后按名字使用——两条路径走同一台扫描器；
/// - **编辑**：插入/删除、UTF-8 光标移动（含 Ctrl+词移动）、Home/End、跨行选择（鼠标拖选 /
///   双击选词 / 三击选行 / Shift+方向键）、全选、复制剪切粘贴、撤销重做、Tab 缩进/
///   Shift+Tab 反缩进、Ctrl+/ 注释切换、回车自动缩进、括号配对高亮；
/// - **查找替换**：`set_find` 全部命中高亮、`find_next` 环绕跳转（选中+滚入视野）、
///   `replace_current`/`replace_all`（走撤销栈，Ctrl+Z 可回滚）；
/// - **只读模式**：`set_read_only(true)` 即"带高亮的代码查看器"（选择与复制仍可用）；
/// - **滚动**：垂直 + 水平（代码不折行），行号槽固定；
/// - **控制通道**：属性面（text/language/cursor/selection/read_only/…）与动作
///   （focus/select_all/undo/redo/goto_line/insert/copy/cut/paste/comment/
///   find/find_next/replace/replace_all）齐全，
///   智能体可据此读写编辑器内容。
///
/// 坐标系：全部为**逻辑像素**（与协议一致）；文本索引为 **UTF-8 字节偏移**且落在码点边界。

#include <cstddef>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "st/text/highlight.hpp"
#include "st/ui/blink.hpp"
#include "st/ui/element.hpp"
#include "st/ui/line_layout.hpp"

namespace st::ui {

/// 用来判断“主题真的换了吗”的内容快照（见 `CodeEditor::apply_theme`）。
///
/// 只收**本组件真正依赖**的那几项：主题名/模式、基准字号与行高相关度量、
/// 正文与背景色、及语法调色板里的几个主色。字段不是越多越好——多一个就要
/// 保证它真的影响渲染，否则就成了“名字叫快照、实际不完整”的假判据。
struct ThemeSnapshot {
  ThemeMode mode{ThemeMode::Light};
  /// 主题名（`light`/`dark`/自定义名）。比 `mode` 更细：`theme_name` 可以选到
  /// 同一模式下另一套基准调色板，只比 mode 会漏。
  std::string name{};
  float font_base{-1.0F};
  math::Color text{};
  math::Color surface_sunken{};
  math::Color surface_raised{};
  math::Color surface_alt{};
  math::Color syntax_plain{};
  math::Color syntax_keyword{};
  math::Color syntax_string{};
  math::Color syntax_comment{};
  math::Color syntax_number{};
  math::Color syntax_current_line{};
  math::Color syntax_cursor{};

  [[nodiscard]] static auto of(const Theme& theme) noexcept -> ThemeSnapshot;
  [[nodiscard]] auto operator==(const ThemeSnapshot& rhs) const noexcept -> bool = default;
};

class CodeEditor : public Element {
 public:

  /// 撤销栈的一条：被替换的文本 + 光标/锚点。**移到 public** 是因为 `ViewState`
  /// （切标签存状态）要带上完整撤销栈，而它必须在 public 接口里可见。
  struct Snapshot {
    std::string text{};
    std::size_t cursor{0};
    std::size_t anchor{0};
    auto operator==(const Snapshot& other) const -> bool = default;
  };

  struct ViewState {
    std::size_t cursor{0};
    std::size_t anchor{0};
    float scroll_x{0.0f};
    float scroll_y{0.0f};
    /// 撤销/重做栈。**带文本副本**：撤销栈的条目本身就含被替换的文本，
    /// 不存文本就无法真正撤回（只存光标位置没有意义）。
    std::vector<Snapshot> undo{};
    std::vector<Snapshot> redo{};

    /// 相等：宿主把它塞进 `OpenBuffer`（一个 `State<T>` 的元素），
    /// 而 `State::set` 靠整个容器的比较判变化——缺了它整条链路编译不过。
    auto operator==(const ViewState& other) const -> bool = default;
  };

  /// 取当前视图状态（切走前调）。
  [[nodiscard]] auto capture_view_state() const -> ViewState;
  /// 恢复视图状态（切回后调，**必须在 `set_text` 之后**）。
  ///
  /// 滚动会被夹到合法范围（`clamp_scroll` 需要 context，延迟到下一帧绘制时生效）——
  /// 所以恢复后立刻读 `scroll_offset()` 可能还是旧值，这是有意的：
  /// 那时行高还没算出来，强行算会得到错误的上界。
  void restore_view_state(ViewState state);
  CodeEditor();
  ~CodeEditor() override;
  CodeEditor(const CodeEditor&) = delete;
  auto operator=(const CodeEditor&) -> CodeEditor& = delete;

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "CodeEditor"; }
  [[nodiscard]] auto role() const noexcept -> Role override { return Role::Code; }

  /// **测试用**：临时改大文件上色的单帧时间预算（毫秒；传 0 恢复默认）。
  ///
  /// 为何需要这个接口：默认预算（8ms）下，测试环境 12000 行 < 7ms 就扫完了，
  /// “跨帧续扫”那条路径在测试里根本走不到——不把预算调小，回归测试就是恒绿。
  /// 只在测试里调；产品路径不碰。
  static void set_highlight_budget_ms_for_test(double value);

  /// 测试用预算覆盖值（`set_highlight_budget_ms_for_test` 写入）。
  ///
  /// 公开可读（写入仍只经 `set_highlight_budget_ms_for_test`）：读点在下方的
  /// 匿名命名空间函数里，不属于本类作用域。
  ///
  /// 用**类的静态成员**而不是文件级全局：它确实是进程级状态（静态函数只能这么写），
  /// 但把存放位置限定在自身类型里，就不属于 L8 要禁的那种「随手写的全局」。
  static inline double highlight_budget_override_ms_ = 0.0;

  /// **仅测试**：走一遍高亮重建（等价于绘制路径里那一步）。
  ///
  /// 生产代码不要调它——正常路径是 `paint_content` → `rebuild_line_geometry`。
  void rebuild_line_geometry_for_test() const;

  /// **仅测试**：有多少行的 token **非空**。
  ///
  /// 为什么需要它：`highlight_progress` 报的是"已扫到第几行"的推进量，
  /// **空 token 也计入**——于是"全篇 token 都没了"这种缺陷在那上面看不出来
  ///（实测：切语言回来后画面全 plain，而进度照样满）。这条提供的是
  /// "真的有多少行带上了语法类别"的正交量。
  [[nodiscard]] auto token_line_count_for_test() const -> std::size_t;

  // —— 内容与外观 ——

  /// 设定全文；光标与选择会夹取到合法位置，撤销栈清空。
  ///
  /// **不触发 `on_change`**：这是程序化装载（打开/切换文件），不是用户编辑
  /// （与 Input/TextArea 的同一决议，见 DESIGN.md）；需要“外部写入也算变化”的
  /// 场景走属性面 `set_property("text", ...)`（控制通道写入会通知）。
  void set_text(std::string text);
  /// 更新全文但**保留编辑状态**：光标/选择（按位置内容重新定位）、滚动位置、撤销栈。
  ///
  /// 用于“文本被重新合成、但用户没换文档”的场景——差异视图编辑后重算就是典型：
  /// 每一栏的文本带着对齐填充行/分隔行重新生成，而用户的光标必须待在原来的地方。
  ///
  /// 为何不能直接用 `set_text`：它语义是“**换了一份文档**”（光标归 0、滚动回顶、撤销栈清空），
  /// 逐键重算时那就是“每敲一个字光标就跳回行首”（实测过的缺陷）。
  ///
  /// 定位口径：用**行号 + 列号**在两个版本里各自换算（而不是字节偏移）——
  /// 填充行会让同一位置在两版文本里的字节偏移不同，行/列才稳定。
  /// 新位置若超出行数则夹到文本末尾。
  void replace_text_keep_state(std::string text);
  /// 同上，但按**逻辑行**挂锦（用在文本里混有“造出来的行”的场景：差异视图的
  /// 对齐填充行与 `@@` 分隔行）。
  ///
  /// 为何仅凭行号不够（实测）：重算后填充行数量会变，同一个显示行号就指向**不同内容**——
  /// 表现是“光标跑到别处的倒数第二个字符”（用户实测报告）。
  ///
  /// `old_real` / `new_real` 是两份文本各自的“这一显示行是不是真实内容”表
  /// （与 `DiffView::Side::real` 同口径，空 = 全部当真）。光标的**逻辑行序号**
  /// （前面有几个真实行）在两版里保持一致，列同上。
  ///
  /// `caret_anchor`：光标在**旧文本里的字节偏移**；`kNoCaretAnchor` = 用当前 `cursor_`。
  ///
  /// 为何需要它（实测）：`on_change` 是在 `cursor_ += n` **之后**触发的，
  /// 宿主拿着回调去重排文本时，当前的 `cursor_` 已经是“刚打完字之后”的位置——
  /// 拿它当锚点会把新字的长度再算一遍，表现为光标卡在刚打的字**前面**不动。
  /// 宿主（`DiffView`）在推文本前拍下当时的 `cursor_index()`，重排后交回来就是对的。
  static constexpr std::size_t kNoCaretAnchor = static_cast<std::size_t>(-1);
  void replace_text_keep_state(std::string text, const std::vector<char>& old_real,
                               const std::vector<char>& new_real,
                               std::size_t caret_anchor = kNoCaretAnchor);
  [[nodiscard]] auto text() const noexcept -> const std::string& { return text_; }
  /// 按语言名（规范名/别名/扩展名）设定高亮语言；空串 = 关闭高亮。
  void set_language(std::string language);
  [[nodiscard]] auto language() const noexcept -> const std::string& { return language_; }
  /// 直接绑定一份自定义语言规则（优先于 `language_`；传空规则 = 回到按名字查表）。
  void set_language_spec(text::LanguageSpec spec);
  /// 从文件路径推断语言（等价于 `set_language(*language_from_path(path))`）。
  void set_language_from_path(std::string_view path);
  /// 只读：仍可选中/复制，但拒绝一切修改（含粘贴与动作）。
  void set_read_only(bool value) {
    read_only_ = value;
    mark_dirty();
  }
  [[nodiscard]] auto read_only() const noexcept -> bool { return read_only_; }
  void set_show_line_numbers(bool value) {
    show_line_numbers_ = value;
    mark_layout_dirty();
  }
  [[nodiscard]] auto show_line_numbers() const noexcept -> bool { return show_line_numbers_; }

  /// 行号栏的**行内动作**（悬停时在行号位置显示一个可点符号）。
  ///
  /// 为何做成能力而不是“让宿主自己算”：行号栏的几何只有本组件知道（`gutter_left()`、
  /// 行高、滚动偏移、像素吸附），宿主在外面重算必然与真位置漂开；
  /// 而命中又必须与绘制同一口径（这正是“画了但点不中”的根源）。
  ///
  /// 语义：给定行号返回该行要不要显示动作、显示什么符号；返回空串 = 不显示。
  /// **只在鼠标悬浮到那一行时才会被问**（不然整篇都是箭头）。
  /// 点击时调 `on_gutter_action(line)`。
  /// 点击时调 `on_activate(line)`：**返回 true 表示真的做了事**（事件被消费）。
  /// 返回 false 时事件继续走“移光标”逻辑（行号区点击本来也该能选行）。
  void set_gutter_action(std::function<std::string(std::size_t line)> glyph_for_line,
                         std::function<bool(std::size_t line)> on_activate) {
    gutter_glyph_for_line_ = std::move(glyph_for_line);
    gutter_action_activated_ = std::move(on_activate);
    mark_dirty();
  }
  [[nodiscard]] auto has_gutter_action() const noexcept -> bool {
    return static_cast<bool>(gutter_glyph_for_line_);
  }

  /// 显示行（0 起）→ 该行在行号栏上显示的**真实行号**（`0` = 不显示）。
  ///
  /// 与绘制同一口径（三态：`kNoNumber` 不显示、`0` 用行下标 +1、其余用装饰里的号），
  /// 所以“点击反推的行号”与“看见的那个号”不会错开。
  [[nodiscard]] auto line_number_at_row(std::size_t row) const -> std::size_t;

  /// 行号栏在**哪一侧**（默认 Left = 贴左缘）。
  ///
  /// 为何需要它（而不是“看着都一样”）：并列对比时用户的视线在两栏的**中线**
  /// 两侧来回跳，行号贴外缘则每看一行都要把眼睛移到最左/最右再回来。
  /// IDEA 的并列差异就是把行号摆在靠中缝那侧（左栏贴右、右栏贴左），
  /// 这样“读内容—对行号”的视线移动是最短的。
  ///
  /// 默认 `Left`：普通编辑器（gbcode 等）的行号就在左边，不因为 "差异组件需要它"
  /// 而改变默认观感——由 `DiffView` 按自己的并列形态去设。
  enum class GutterSide : std::uint8_t { Left, Right };
  void set_gutter_side(GutterSide side) {
    if (gutter_side_ == side) return;
    gutter_side_ = side;
    mark_layout_dirty();
  }
  [[nodiscard]] auto gutter_side() const noexcept -> GutterSide { return gutter_side_; }
  void set_highlight_enabled(bool value) {
    highlight_enabled_ = value;
    mark_highlight_dirty();
  }
  [[nodiscard]] auto highlight_enabled() const noexcept -> bool { return highlight_enabled_; }

  /// 外部提供的**结构高亮**（语法解析器的结果）。
  ///
  /// ## 为什么需要这个入口
  ///
  /// 内置词法器是状态机，它在三类构造上会判错：原始字符串 `R"d(…)d"`、
  /// 带转义的 `"a\"b"`、跳行块注释 `/* … */`。语法解析对这些有定论。
  ///
  /// ## 语义（调用方必须知道）
  ///
  /// - 传入的片段**覆盖**词法器在**同一区间**上的结论（字节半开区间，`[begin, end)`）；
  /// - 区间**之外**仍用词法器——所以这不是“接管高亮”，而是“纠正若干段”；
  /// - 传空 vector 等于清除外部结果（**不**等于“什么都不着色”）；
  /// - 外部结果**不参与**增量缓存的失效判定：每次 `set_external_highlight` 会
  ///   标脏重排高亮，由调用方自己把握调用频率（建议文档变更后一次）。
  void set_external_highlight(std::vector<text::Token> tokens);
  [[nodiscard]] auto external_highlight() const noexcept -> const std::vector<text::Token>& {
    return external_highlight_;
  }  void set_tab_width(int width);
  [[nodiscard]] auto tab_width() const noexcept -> int { return tab_width_; }
  /// 插入空格而非制表符（默认 true）。
  void set_insert_spaces(bool value) noexcept { insert_spaces_ = value; }

  /// 缩进参考线（每级缩进一条竖线；默认 true）——
  /// 小字号下的层次感主要靠它，缩进宽度折叠成**视觉列**（Tab 按 `tab_width` 展开）后对齐。
  void set_indent_guides(bool value);
  [[nodiscard]] auto indent_guides() const noexcept -> bool { return indent_guides_; }
  /// 自动配对（输入 `(`/`[`/`{`/引号自动补右半、选中文本被包裹、
  /// 光标已在闭符前再输入同符则**跳过**、`(` 后回车展开三行；默认 true）。
  /// 关闭后输入完全照原样落盘（面向「不要替我改」的场景）。
  void set_auto_pairs(bool value) noexcept { auto_pairs_ = value; }
  [[nodiscard]] auto auto_pairs() const noexcept -> bool { return auto_pairs_; }
  [[nodiscard]] auto insert_spaces() const noexcept -> bool { return insert_spaces_; }
  /// 字号**档位倍数**：实际字号 = `theme.metrics().font_size`（基准） × 本值。
  ///
  /// 为什么不是绝对像素：绝对字号（曾经硬写 13.0）会**与主题脱钩**——
  /// 用户把 `--st-ui-font-scale` 调大后，普通文字跟着缩放、编辑器纹丝不动
  /// （实测：`--st-ui-font-scale 1.5` 时 UI 文字 15→22.5，而编辑器恒为 13.5）。
  /// 档位表达还能让「编辑器字体大小」设置面板直接列出 0.85/1.0/1.15…。
  ///
  /// **行距倍数**（相对字体度量给出的自然行高）。默认 `1.05`——代码行比正文稍需一点
  /// 行间气（注释/嵌套结构在密排下容易糊成一片），但**不宜过大**：行带之间会出现
  /// 明显缝隙，看着像“背景被切成了条”。`1.0` = 字体自然行高（最紧）。
  ///
  /// 实测（字号 15 / Monospace，自然行高 19.80）：
  ///
  /// | 倍数 | 行盒 | 相邻行带间的缝隙 |
  /// |---|---|---|
  /// | 1.00 | 19.80 | 0（仅笔画间隙） |
  /// | **1.05（默认）** | **20.79** | **≈1.0** |
  /// | 1.15（旧默认） | 22.77 | ≈3.0 |
  ///
  /// 传 <=0 或非有限值会被忽略（行距必须为正；`set_font_scale` 同姿态）。
  void set_line_spacing(float spacing);
  [[nodiscard]] auto line_spacing() const noexcept -> float { return line_spacing_; }

  /// 默认 `1.0` = **与正文同级**（`theme.metrics().font_base`）。
  /// 「比正文小一号」曾作为默认试过（0.85），实际观感偏小——代码区字号与界面文字
  /// 不一致时，眼睛要在两种字号间来回适应。要更小/更大就显式 `set_font_scale`。
  void set_font_scale(float scale);
  [[nodiscard]] auto font_scale() const noexcept -> float { return font_scale_; }

  /// 显式指定**绝对**字号（逻辑像素）；负值恢复“跟随主题”。
  ///
  /// 两个入口都有存在的理由：控件协议/宿主想要“就这个像素值”时用 `set_font_size`，
  /// 而想要“跟着主题走”时用 `set_font_scale`（或负值复位）。
  void set_font_size(float size);
  /// **实际字号**（逻辑像素）——= 显式值（若设过）否则 `主题 base × 档位`。
  /// 这是“字号”一词的自然含义（“这行字多大”），绘制/度量/测试都读它。
  [[nodiscard]] auto font_size() const noexcept -> float {
    return font_size_px_ > 0.0f ? font_size_px_ : theme_base_font_ * font_scale_;
  }
  /// 显式绝对字号（<=0 = 未设，跟主题）。
  ///
  /// 与 `font_size()` 分开是因为“输入”与“结果”是两件事：`font_size()` 跟着主题变，
  /// 而本值只在调用方真的写过 `set_font_size` 时才非负。
  [[nodiscard]] auto font_size_override() const noexcept -> float { return font_size_px_; }

  // —— 诊断装饰（LSP 阶段 3）——
  //
  // 编辑器只做"**显示**诊断"这件事，不关心它从哪来（LSP、lint、拼写检查都行）。
  // 因此输入是**基于本编辑器文本的字节范围**（不是 LSP 的 line/character）——
  // 换算责任在调用方，组件不该知道 LSP 的存在。
  //
  // ⚠ 范围按**字节偏移**给：组件内部的位置体系就是字节（与 `selection()` 同口径）。
  enum class DiagnosticSeverity : std::uint8_t { Error, Warning, Information, Hint };

  struct DiagnosticMark {
    std::size_t begin{0};   ///< 字节偏移（含）
    std::size_t end{0};     ///< 字节偏移（不含；等于 begin 时按整行画）
    DiagnosticSeverity severity{DiagnosticSeverity::Error};
    std::string message{};  ///< 悬浮提示文本（多行自动逐行显示）
    std::string source{};   ///< 来源（如 "clang"）——显示在消息前
  };

  /// 设诊断标记（**整体替换**：每次 LSP 推送是一份完整快照，合并策略由调用方决定）。
  void set_diagnostics(std::vector<DiagnosticMark> marks);
  [[nodiscard]] auto diagnostics() const noexcept -> const std::vector<DiagnosticMark>& {
    return diagnostics_;
  }
  /// 清空诊断（关闭文件 / server 撤回时）。
  void clear_diagnostics();
  /// 第 `line`（0 基）行上的最高严重级别（行号槽标记用；无诊断返回 nullopt）。
  [[nodiscard]] auto severity_on_line(std::size_t line) const
      -> std::optional<DiagnosticSeverity>;
  /// 指定字节偏移处的诊断（取**范围最小**的那条——嵌套时最具体的优先）。
  [[nodiscard]] auto diagnostic_at(std::size_t offset) const -> const DiagnosticMark*;
  /// 屏幕坐标处的诊断（鼠标悬停用）。需要 `RenderContext`（要量文本宽）。
  [[nodiscard]] auto diagnostic_at_point(const RenderContext& context, math::Point point) const
      -> const DiagnosticMark*;
  /// 当前悬浮提示的诊断（宿主在鼠标停留时设；nullptr = 不显示提示）。
  void set_hover_diagnostic(const DiagnosticMark* mark);

  // ⚠ **LSP 符号悬停卡片已删除**（2026-10-19，用户要求）。
  //
  // 原有 `set_hover_info` / `clear_hover_info` / `hover_info()` /
  // `hover_info_line()` / `on_hover_word` 一整套（宿主把 LSP hover 文本交给组件，
  // 组件画在光标行下方）已移除：那套卡片要防抖 + 跟词边界 + 管消散时机，
  // 体感始终不跟手（用户原话"太难用了"），与其继续调参数不如去掉。
  // 诊断提示（`set_hover_diagnostic` / `hover_diagnostic`，鼠标指向波浪线）
  // 与它无关，**保留**。
  [[nodiscard]] auto hover_diagnostic() const noexcept -> const DiagnosticMark* {
    return hover_diagnostic_index_.has_value() ? &diagnostics_[*hover_diagnostic_index_] : nullptr;
  }

  // —— 光标与选择 ——

  [[nodiscard]] auto cursor_index() const noexcept -> std::size_t { return cursor_; }
  void set_cursor_index(std::size_t index);
  /// 选择区间 `[begin, end)`（无选择时 `begin == end == cursor`）。
  [[nodiscard]] auto selection() const -> std::pair<std::size_t, std::size_t>;
  [[nodiscard]] auto has_selection() const noexcept -> bool { return anchor_ != cursor_; }
  [[nodiscard]] auto selected_text() const -> std::string;
  void select_all();
  void clear_selection() { anchor_ = cursor_; }
  /// 选中给定区间（自动按码点边界夹取）。
  void set_selection(std::size_t begin, std::size_t end);

  // —— 剪贴板双轨（2026-10-12）：进程内 + 平台 ——

  /// 复制选中文本到**两份**剪贴板：进程内 `editor_clipboard`（保留——跨实例共享
  /// 语义有存量依赖，且无宿主时它是唯一可用的一轨）+ 平台剪贴板
  ///（`host_set_clipboard_text`，win32 真剪贴板 / headless 进程内模拟）。
  ///
  /// 平台写失败**静默降级**：无宿主（离屏测试）或后端不支持时，进程内那轨
  /// 仍然成立——“同一应用内复制粘贴”永远可用；只是文本出不了本进程
  ///（与 Terminal 粘贴的降级姿态一致：锦上添花不拖主流程）。
  /// 空选区是空操作（与旧路径一致）。
  void copy_selection_to_clipboard();

  /// 粘贴取文本：优先**平台**剪贴板（用户在别的应用里复制的文本应能粘进来——
  /// 只读 `editor_clipboard` 会把外部内容挡在门外）；空时回退进程内那轨
  ///（无宿主/平台剪贴板没内容时，本应用内复制的仍可用）。
  [[nodiscard]] std::string paste_text_from_clipboard() const;
  [[nodiscard]] auto cursor_line() const -> std::size_t;
  [[nodiscard]] auto cursor_column() const -> std::size_t;
  [[nodiscard]] auto line_count() const -> std::size_t;
  /// 跳到第 `line` 行（从 1 起）并把该行滚入视野。
  void goto_line(std::size_t line);

  // —— 编辑 ——

  /// 在光标处插入文本（有选择时先替换）。
  void insert_text(std::string_view inserted);
  /// 用给定文本替换当前选择（无选择时等价于插入）。
  void replace_selection(std::string_view replacement);
  auto undo() -> bool;
  auto redo() -> bool;
  [[nodiscard]] auto can_undo() const noexcept -> bool { return !undo_stack_.empty(); }
  [[nodiscard]] auto can_redo() const noexcept -> bool { return !redo_stack_.empty(); }
  /// 选中行的缩进（Tab）、反缩进（Shift+Tab）。
  void indent_selection(bool reverse);
  /// 注释/取消注释选中行（用语言的第一个行注释标记；无行注释的语言返回 false）。
  auto toggle_comment() -> bool;

  /// **选中下一处同词**（Ctrl+D 语义）：
  ///
  /// - 当前无选中：取光标所在的词（`word_bounds`）选中它，光标落在词尾；
  /// - 已有选中：从**选区末端**起向后找同一段文本（**字面比较**，大小写敏感），
  ///   找到就把选区挪到那一处；已到文末则**环绕**到第一处。
  ///
  /// 单光标模型：选区只保留最后一处（多光标另议）。返回是否找到；
  /// 找不到（词为空 / 文档里只此一处且已在它上面）时返回 false 且**不改动**选区。
  auto select_next_occurrence() -> bool;

  /// 上/下移当前行（或选中行块）：`delta < 0` 向上、`delta > 0` 向下。
  ///
  /// 语义与主流编辑器一致：移行带上自己的缩进一起搬，光标/选区跟着行走；
  /// 已在文档首/末则不越界，返回 false。空文档、只读态同样返回 false。
  auto move_lines(int delta) -> bool;

  // —— 查找与替换（VSCode 同族语义；默认大小写不敏感）——

  /// 查找选项。
  ///
  /// 为何要有 `whole_word` 而不是让调用方把词改写成 `\b词\b`：本编辑器**不做正则**，
  /// 那种改写会**静默给出错结果**（`\b` 被当字面量 → 一处也匹配不到，而调用方
  /// 以为“全词查找生效了”）。词边界必须在命中那一刻判，并与“什么算词字符”同源。
  struct FindOptions {
    bool case_sensitive{false};
    bool whole_word{false};
  };

  /// 设置查找词：重建命中表并绘制高亮（不移动光标）。返回命中数。
  ///
  /// 三个重载而非一个默认参数：默认实参写 `FindOptions{}` 要求嵌套类型的默认成员
  /// 初始化器在类完整体之前可用（GCC 明确拒绝），拆成重载在语义上等价、且更直白。
  auto set_find(std::string needle, FindOptions options) -> std::size_t;
  auto set_find(std::string needle) -> std::size_t {
    return set_find(std::move(needle), FindOptions{});
  }
  /// 便利重载：只给大小写开关。
  auto set_find(std::string needle, bool case_sensitive) -> std::size_t {
    return set_find(std::move(needle), FindOptions{.case_sensitive = case_sensitive});
  }
  /// 当前查找选项。
  [[nodiscard]] auto find_options() const noexcept -> FindOptions {
    return FindOptions{.case_sensitive = find_case_, .whole_word = find_word_};
  }
  /// 清除查找态（高亮/命中表/当前命中）。
  void clear_find();
  [[nodiscard]] auto find_needle() const -> const std::string& { return find_needle_; }
  [[nodiscard]] auto find_match_count() const noexcept -> std::size_t { return find_matches_.size(); }
  /// 当前命中序号（无命中为 `kNoFindMatch`）。
  [[nodiscard]] auto find_active_index() const noexcept -> std::size_t { return find_active_; }
  /// 跳到下一/上一命中（环绕；选中该命中并滚入视野）。返回命中序号，无命中返回 npos。
  auto find_next(bool backward = false) -> std::size_t;
  /// 替换**当前命中**（无当前命中时先 `find_next`）；替换后跳下一命中。返回是否发生替换。
  auto replace_current(std::string_view replacement) -> bool;
  /// 替换全部命中。返回替换处数。
  auto replace_all(std::string_view replacement) -> std::size_t;

  static constexpr std::size_t kNoFindMatch = static_cast<std::size_t>(-1);

  // —— 行装饰（差异视图 / Git gutter 的框架量）——
  //
  // 为什么在编辑器里而不是宿主另起浮层：行带与行号槽标记**只能按行画**，
  // 而「第 7 行画在哪」取决于行高、滚偏移、gutter 宽——只有编辑器知道
  //（与 `caret_screen_rect` 同一条理由：宿主自己拼必然与绘制分叉）。
  //
  // 两个刻意的设计：
  // 1. **按行号（1 起）指定**，而不是按字节偏移——差异视图拿着的是行号，
  //    而按偏移写会让宿主自己去算「第 N 行的首字节」，算法与编辑器内部又不一致；
  // 2. **行号可以覆盖**（`number`）：并列差异的两栏是**同一段文本的两次呈现**
  //   （`set_text` 只能给一份），右栏要显示新侧行号、左栏显示旧侧行号，
  //    就靠这个字段。这也是「一栏一次编辑、两栏同源」能成立的前提。
  enum class LineMark : std::uint8_t {
    None,     ///< 无装饰（不画带、不画标记）
    Added,    ///< 新增行（绿：`syntax.inserted`）
    Removed,  ///< 删除行（红：`syntax.deleted`）
    Modified, ///< 修改行（同绿，靠行号槽的竖条区分）
    Filler,   ///< 对齐填充行（对方那一侧多出来的行；**不占行号**）
  };

  /// 一条行装饰。`line` 是**本编辑器文本的 1 起行号**；`Filler` 的 `line` 是**插入点**
  /// （填在这两行之间：`line = k` 表示在第 `k` 行之前；`k = line_count() + 1` 表示末尾）。
  struct LineDecoration {
    std::size_t line{0};
    LineMark mark{LineMark::None};

  /// 行号槽里显示的号；`0` = 用本行真实行号，`kNoNumber` = **不显示行号**。
    ///
    /// 三态而不是两态，是因为“拿不到另一侧的行号”与“这一行不属于任何一侧”
    /// 是两件事：差异视图的分隔条（`@@ … @@`）属于后者。旧写法只有 `0` 一种缺省，
    /// 分隔条那一行会显式地报出**本编辑器自己的行号**（实测截图：差异视图第一行
    /// 行号错写成 1，而它根本不是任何一侧的代码行）。
    std::size_t number{0};
    /// 画在行号右侧的**槽内竖条**（差异视图的「这一侧有改动」条）。
    bool gutter_bar{false};
    /// 行尾附加文本（宿主编排的**灰字注解**：blame 的作者/日期、内联提示等）。
    ///
    /// 为何做成框架能力而不是宿主另起浮层：行尾注解要**贴着那一行**、且不能盖住
    /// 右侧的代码——两个位置都取决于「这行的文本多宽」，只有编辑器知道
    ///（与 `caret_screen_rect` / 行带同一条理由：宿主自己拼必然与绘制分叉）。
    ///
    /// 与文本表无关：它不参与光标/选区/换行计算，只在本行文本之后画一段灰字。
    /// 宽度不够时不画（而不是截断成半句话）——“`张三 2024-…`”截一半比不画更难看。
    std::string end_text{};

    /// **行内高亮区间**（字节偏移 `[begin, end)`；与 `st::text::DiffLine::inline_old`
    /// 同一套口径）。行内差异的“这个字改了”就靠它画。
    ///
    /// ⚠ 字节偏移而不是字符列：霜天的 `DiagnosticMark` 与 `selection()` 都是字节口径，
    /// 混用两套坐标系是这类功能最容易错的地方（错一个字节，高亮就从字中间开始）。
    std::vector<std::pair<std::size_t, std::size_t>> inline_ranges{};
  };

  /// 「不显示行号」的哨兵值（见 `LineDecoration::number`）。
  static constexpr std::size_t kNoNumber = static_cast<std::size_t>(-1);

  /// 设行装饰（**整体替换**：与 `set_diagnostics` 同口径，合并策略归调用方）。
  void set_line_decorations(std::vector<LineDecoration> marks);
  void clear_line_decorations();
  [[nodiscard]] auto line_decorations() const noexcept -> const std::vector<LineDecoration>& {
    return line_marks_;
  }

  /// **上一帧绘制的可见行范围**（1 起，闭区间）——不需 `context`。
  ///
  /// 为何要它：宿主想在**帧首**做“只取看得见那些行的数据”（blame 就是典型）时
  /// 拿不到 `RenderContext`（那是绘制期的东西），而 `visible_line_range(context)`
  /// 要它。缓存上一帧的值就够：一帧的滞后在“滚动时补注解”这个场景里不可见。
  ///
  /// 从未绘制过时返回 `{1, 0}`（空区间；调用方可据此跳过）。
  [[nodiscard]] auto visible_line_range_now() const noexcept
      -> std::pair<std::size_t, std::size_t> {
    return {last_visible_first_, last_visible_last_};
  }

  /// 滚动位置变化的回调（滚轮 / 拖滚动条 / 键盘滚动 / `scroll_to_line` 都会触发）。
  /// 并列差异视图用它做**两侧同步**——同步归宿主（哪两栏要一起滚是宿主的语义）。
  std::function<void(float, float)> on_scroll{};

  /// 默认行距倍数（见 `set_line_spacing`）。**必须声明在 `line_spacing_` 之前**：
  /// 成员初始化器要用它，而成员默认值是按声明顺序求值的。
  static constexpr float kDefaultLineSpacing = 1.05F;

  // —— 滚动 ——

  void set_scroll_offset(float x, float y);
  [[nodiscard]] auto scroll_offset() const noexcept -> math::Point { return {scroll_x_, scroll_y_}; }
  /// 滚动增量（越界夹取到内容边界；正 dy 向下）。
  void scroll_by(float dx, float dy);

  /// **空白滚动**（VSCode 的 `scrollBeyondLastLine`）：允许把最后一行直接滚到视口**最上方**。
  ///
  /// 关闭时内容底边贴视口底边（旧行为：末行之后只剩 `kBottomPadding`），
  /// 于是再长的文件也没法把末行拖到顶部被“上方的空白”包住——
  /// 而读代码时把当前段落往上挪是常规动作。默认**开**。
  void set_scroll_beyond_last_line(bool value);
  [[nodiscard]] auto scroll_beyond_last_line() const noexcept -> bool { return scroll_beyond_; }

  /// 垂直方向**最大滚动偏移**——唯一口径。
  ///
  /// 为何必须只有一个函数：滑块尺寸（`v_scroll_thumb_rect`）、拖动映射
  /// （`apply_v_scroll_drag`）、夹取（`clamp_scroll`）、跳行（`scroll_to_line`）
  /// 四处都要这个数。曾经是四处各写一遍 `content_height() - bounds_.height`，
  /// 加一个“额外空白”时必然有漏（漏的那处会与滚动位置自相矛盾：滑块到底了还能滚、
  /// 或者还能往下拖却已经不动）。
  [[nodiscard]] auto max_scroll_y() const noexcept -> float;
  /// 把第 `line` 行（从 1 起）滚到视野**顶部**（越界夹取，不会滚过内容末尾）。
  void scroll_to_line(std::size_t line);
  /// 首行可见行号（**从 1 起**；空文档为 1）——控制通道据此断言「视口停在哪一行」。
  [[nodiscard]] auto first_visible_line(const RenderContext& context) const -> std::size_t;
  /// 当前视口能完整展示的行数（至少 1）——断言视口容量用。
  [[nodiscard]] auto visible_line_count(const RenderContext& context) const -> std::size_t;
  /// 末行可见行号（**从 1 起**）——与 `first_visible_line` 配对断言「内容末尾在视口内」。
  [[nodiscard]] auto last_visible_line(const RenderContext& context) const -> std::size_t;
  /// 光标 x（相对控件左缘的逻辑像素；即“屏幕上那根竖线在哪”）。
  ///
  /// 与绘制同源（同一条量宽路径）；存在的理由是可断言：
  /// 「光标画在 x」与「按 x 反查落点」必须回环到同一个字符索引。
  [[nodiscard]] auto caret_offset_x(const RenderContext& context) const -> float;

  /// **光标屏幕矩形**（用于"贴着光标弹东西"：补全弹层、悬浮提示、右键菜单定位）。
  ///
  /// 为什么放在组件里：只有它知道 gutter 宽、滚动偏移、行高与文本宽度口径——
  /// 让宿主自己拼这些（`bounds_.x + gutter + …`）必然与绘制分叉
  ///（历史教训：`caret_top` 那次就是量尺不同源，光标比字低 1px）。
  ///
  /// 用**缓存几何**（`arrange`/`paint` 已填）：不需要 `RenderContext`，
  /// 因此能在事件回调里直接调（那里拿不到 context）。缓存未填时返回空矩形
  ///（调用方按"没有光标位置"处理，不要拿它去定位）。
  /// 当前预编辑串（输入法组合中、**尚未确定**的那段）。空 = 无组合。
  ///
  /// 它不参与 `text()`、不参与光标/选择计算、不进撤销栈——只是画在光标处的一段临时串。
  [[nodiscard]] auto preedit() const noexcept -> const std::string& { return preedit_; }

  [[nodiscard]] auto caret_screen_rect() const noexcept -> math::Rect;
  /// 指针形态**按位置细分**：正文 I-beam、行号栏（gutter）箭头、滚动条“可拖拽滚动”。
  ///
  /// 为何放在公开区：它是本组件对“指针在能干什么”的公开契约（与
  /// `MouseCursor::Scroll` / `Text` / `Arrow` 三者一一对应），自动化与单测
  /// 靠它断言“滚动条上不是 I-beam”（那是看得见但不能截图断言的那类缺陷）。
  [[nodiscard]] auto cursor_at(math::Point point) const noexcept -> MouseCursor override;
  /// 输入法插入点（`Element` 契约；与 `caret_screen_rect` 同一份几何）。
  [[nodiscard]] auto caret_rect() const -> math::Rect override { return caret_screen_rect(); }

  // —— 滚动条几何（与绘制/命中同一份；暴露出来是为了可断言）——

  /// 垂直滚动条轨道矩形（内容未溢出时为空）。
  [[nodiscard]] auto v_scroll_bar_rect(const RenderContext& context) const -> math::Rect;
  /// 垂直滚动条滑块当前矩形（空 = 无滚动条）。
  [[nodiscard]] auto v_scroll_thumb_rect(const RenderContext& context) const -> math::Rect;
  /// 水平滚动条轨道矩形（内容未溢出时为空）。
  [[nodiscard]] auto h_scroll_bar_rect() const -> math::Rect;

  // —— 回调 ——

  /// 内容变化（传最新全文）。**仅用户编辑触发**（键入/粘贴/删除/撤销/替换）——
  /// C++ API `set_text` 程序化装载不触发（不冒充用户编辑）；属性面写入
  /// （`set_property("text")`，多来自控制通道/自动化）触发。宿主把它接标脏逻辑
  /// 时，两类语义天然分流。
  std::function<void(std::string_view)> on_change{};       ///< 内容变化（传最新全文）
  std::function<void()> on_cursor_change{};                ///< 光标/选择变化
  std::function<void(std::string_view)> on_submit{};       ///< Ctrl+Enter 提交
  /// 右键按下（参数为事件坐标，逻辑像素）。
  ///
  /// 为何必须有（2026-10-06，来自 gbcode 右键菜单实战）：`on_event` 对
  /// **任何按钮**的 `MouseDown` 都走同一个“把光标搬到点的位置”的分支并返回 `true`，
  /// 于是宿主既拿不到右键（被组件吃掉）、也无法阻止“右键改了光标位置”。
  /// 结果是一个**能做到却不能做对**的局面：宿主只有两条路——接管整个命中路径，
  /// 或者放弃组件自带的鼠标行为。这个回调把“右键点了这里”作为一件事告诉宿主，
  /// 同时**不动光标**（右键不改选择，与主流编辑器一致）。
  std::function<void(math::Point)> on_context_menu{};
  /// **`Ctrl+点击`**（参数为命中的**字符索引**，UTF-8 字节偏移）：宿主通常据此实现“跳到定义”。
  ///
  /// 为什么由组件先接住而不是让宿主自己判：点击的**语义分岔点在组件内部**——
  /// `Ctrl+点击`既不是“移光标”也不是“开拖选”（照旧走那条分支会把光标搬到新位置，
  /// 于是“跳过去”之后本地还改了一次选择，用户看着像连按了两下）。
  /// 组件知道自己的命中几何（`index_at_point`）与修饰键状态（`Event::ctrl`），
  /// 在这里分岔是**同一把尺子**；宿主只需回答“跳到哪里去”。
  ///
  /// 为什么传索引而不是坐标：`index_at_point` 需要 `RenderContext`（要量文本宽），
  /// 而回调发生在事件分发里——那里拿不到 context。传坐标只会逼宿主自己再造一套
  /// 命中换算（历史教训：宿主与组件各量一套字宽，光标就偏了）。
  ///
  /// 未装回调时 `Ctrl+点击`回落为普通点击（组件单独使用时行为不变）。
  std::function<void(std::size_t)> on_ctrl_click{};

  // —— Element 覆写 ——

  void apply_theme(const Theme& theme) override;
  void measure(const RenderContext& context, const Constraints& constraints) override;
  void arrange(const RenderContext& context, math::Rect rect) override;
  void paint_content(const RenderContext& context, raster::Surface& canvas) const override;
  auto on_event(const RenderContext& context, Event& event) -> bool override;
  void activate() override;
  [[nodiscard]] auto semantics_text() const -> std::string override;
  [[nodiscard]] auto semantics_value() const -> std::string override;
  [[nodiscard]] auto semantics_flags() const -> SemanticsFlags override;
  [[nodiscard]] auto get_property(std::string_view name) const -> std::optional<std::string> override;
  auto set_property(std::string_view name, std::string_view value) -> bool override;
  [[nodiscard]] auto property_names() const -> std::vector<std::string_view> override;
  /// 属性**描述**（数据驱动面板用；范围/步进必须与 `set_property` 同源）。
  [[nodiscard]] auto property_schema() const -> std::span<const PropertyDesc> override;
  auto invoke_action(std::string_view action, std::string_view argument) -> bool override;

  // —— 静态信息（UI 语言选择器/控制通道枚举用）——

  /// 当前已注册的语言名（含内置与运行时注册的自定义语言，升序）。
  [[nodiscard]] static auto available_languages() -> std::vector<std::string>;

  // —— 内容尺寸（宿主需要；也是性能回归的观测口）——

  /// 内容总宽（gutter + 最宽行 + 内边距）。
  ///
  /// ⚠ 调用它会**量所有行**（“最宽”这件事只能全量才知道），但结果按文本世代缓存：
  /// 文本没变时白拿。绝大多数帧不需要它——绘制路径**不再**隐式调它
  ///（2026-10-18：放进几何重建后 5465 行文件单帧 paint 从 4.5ms 涨到 90ms）。
  [[nodiscard]] auto content_width(const RenderContext& context) const -> float;
  /// 正文起点的左侧内缩（行号栏在左时为栏宽，在右时为 0）。
  [[nodiscard]] auto content_left_inset() const noexcept -> float;
  /// 正文右侧要留出的宽度（行号栏在右时为栏宽，否则 0）。
  [[nodiscard]] auto content_right_inset() const noexcept -> float;
  /// 行号栏左右内边距（绘制、宽度、命中同一套）。
  static constexpr float kGutterPadding{12.0f};
  /// 滚动条粗（垂直/水平共用）；内联的正文几何要用它。
  static constexpr float kScrollBarWidth{9.0f};
  /// 正文**最右可到位置**（绝对 x）——行号栏在右时必须落在栏内，否则重叠。
  [[nodiscard]] auto content_right_limit() const noexcept -> float {
    return bounds_.x + bounds_.width - content_right_inset() - kGutterPadding;
  }
  /// 行号栏当前宽度（`show_line_numbers_` 关闭时为 0）。
  [[nodiscard]] auto gutter_width_now() const noexcept -> float { return gutter_cache_; }
  /// 正文可用宽度（行号栏已扣除，再减两侧 padding）。
  [[nodiscard]] auto content_available_width() const noexcept -> float {
    return std::max(0.0f, bounds_.width - gutter_cache_ - kGutterPadding * 2.0f);
  }
  /// 行级底色的条带几何（绝对 x / 宽）——
  /// **所有铺满一行的底色都必须走它**（悬停、当前行、选择、差异色带）。
  ///
  /// 为何要统一：行号贴中缝时，任何一条按 `bounds_.x .. bounds_.width`
  /// 画的全宽底色都会把**行号列一起染色**——用户看到的就是
  /// “差异高亮到了行号下面”（2026-12-08 实测，文字裁剪已修但仍会出现在这一层）。
  struct ContentBand {
    float x{0.0f};
    float width{0.0f};
  };
  [[nodiscard]] auto content_band() const noexcept -> ContentBand {
    const float left = content_left_inset();
    const float right = content_right_inset();
    return ContentBand{bounds_.x + left, std::max(0.0f, bounds_.width - left - right)};
  }
  /// 行号栏的左边界（随 `gutter_side_` 变）。
  [[nodiscard]] auto gutter_left() const noexcept -> float;
  /// 行号栏里**接受按钮那一列**的宽度（无行内动作时为 0）。
  [[nodiscard]] auto gutter_action_width(const RenderContext& context) const -> float;
  /// 解析：行号文字与按钮列各自的 x 起点（两者共用同一套几何，不各写一份）。
  ///
  /// `inner` = 靠正文那侧。行号总在**外侧**（远离正文），按钮列在内侧，
  /// 所以 `gutter_side_ == Left` 时：`[行号][按钮][正文]`；
  /// `gutter_side_ == Right` 时：`[正文][按钮][行号]`。
  struct GutterColumns {
    float number_x{0.0f};   ///< 行号文字的左边界
    float action_x{0.0f};   ///< 按钮列的左边界
    float action_w{0.0f};   ///< 按钮列宽（0 = 无按钮列）
  };
  [[nodiscard]] auto gutter_columns(const RenderContext& context) const -> GutterColumns;
  /// 点是否落在行号栏里（跟随 `gutter_side_`，不假定栏在左）。
  [[nodiscard]] auto in_gutter(math::Point point) const noexcept -> bool;
  /// 按**全文**重建括号对参考线区间（缩进参考线的数据源）。
  ///
  /// 为何不是从分段扫描结果收集：重扫按 `kRescanChunkLines` 分段，
  /// 跨段的块（开括在前段、闭括在后段）永远配不上对。详见调用点的说明。
  void rebuild_bracket_guide_pairs() const;

  /// 最宽行的宽度（惰性 + 按世代缓存，`content_width` 的底层）。
  [[nodiscard]] auto max_line_width(const RenderContext& context) const -> float;
  /// **诊断入口**（测试用）：逐行的块参考线列（字节列，升序，空 = 不画）。
  ///
  /// 为何要暴露：缩进参考线是“看不见就等于没有”的装饰，实际算出的列若错了，
  /// 画面上只会表现为“线很少”或“位置怪”，拿不到可断言的量化证据。
  [[nodiscard]] auto debug_bracket_guide_pairs() const
      -> const std::vector<text::BracketPairRange>& {
    return bracket_guide_pairs_;
  }

 private:
  /// 一行的 token 切片（偏移相对行起点）。
  using LineTokens = std::vector<text::Token>;

  /// 编辑快照（撤销/重做）。
  // `Snapshot` 已移到 public 区（`ViewState` 要引用它）。

  [[nodiscard]] auto current_spec() const -> std::shared_ptr<const text::LanguageSpec>;
  /// 上下标量滚动夹取（垂直/水平共用一处；`scroll_to_line`/滚轮/动作面全部经此）。
  void clamp_scroll(const RenderContext& context);
  /// 智能 Home：光标不在行首非空列时先跳该列，已在则跳列 0（VSCode 同款两段式）。
  void smart_home(bool extend);
  /// 按词删除：`backward` = Ctrl+Backspace（删到上一词首），否则 Ctrl+Delete（删到下一词尾）。
  void erase_word(bool backward);
  /// 自动配对落笔：返回 true 表示本次输入已被配对逻辑接管（调用方不再原样插入）。
  auto insert_with_pairs(std::string_view inserted) -> bool;
  void mark_highlight_dirty();
  /// 按**行**上报损坏区（单点编辑/局部重排用，代替整块 `mark_dirty()`）。
  ///
  /// 为何不直接用 `mark_dirty()`：它按整个 `bounds_` 上报，而一个 750×600 的编辑器
  /// 占视口 80%+，一报就超过 `damage_too_large` 的 55% 阈值——每次敲键退化成整帧。
  /// 这里从 `line` 起盖住一屏（行高与内边距都是现成的缓存值，不用等几何重算）。
  /// 上报某一行区间的损坏区（行号为 0 起末开区间）。
  void report_line_range_damage(std::size_t first, std::size_t last) const;
  void report_line_damage(std::size_t line) const;
  /// `replace_text_keep_state` 的收尾：根据新旧行边界算出“真正变了哪一段”，
  /// 供后续增量重扫与行宽复用（避免整表失效）。
  void prepare_incremental_after_replace(
      const std::vector<std::pair<std::size_t, std::size_t>>& old_lines,
      const std::vector<std::pair<std::size_t, std::size_t>>& new_lines);
  /// 重建**纯文本行索引**（一趟扫描，便宜）。
  void rebuild_spans() const;
  /// 重建**高亮 token 缓存**（依赖文本与语言规则，较贵；只在绘制/需要时做）。
  void rebuild_tokens() const;
  /// 行数变化后把 `line_states_` **平移**对齐到新行数（而不是重扫全表）。
  void align_line_states() const;
  /// 滚动位置变化时往外报（并列视图同步用）；无变化不调。
  void notify_scroll(float before_x, float before_y);
  /// 重建行装饰的按行索引（`set_line_decorations` 与**文本变化**后都要调，见 `notify_change`）。
  void rebuild_line_mark_index();
  /// 逐行变换 `[first_line, last_line]` 行区间并写回文本（缩进/注释等批量操作共用）。
  void transform_lines(std::size_t first_line, std::size_t last_line,
                       const std::function<std::string(std::string_view)>& transform);
  auto rebuild_line_geometry(const RenderContext& context) const -> void;
  [[nodiscard]] auto gutter_width(const RenderContext& context) const -> float;
  [[nodiscard]] auto line_height(const RenderContext& context) const -> float;
  [[nodiscard]] auto text_origin(const RenderContext& context) const -> math::Point;
  [[nodiscard]] auto content_height() const noexcept -> float;
  [[nodiscard]] auto visible_line_range(const RenderContext& context) const
      -> std::pair<std::size_t, std::size_t>;
  [[nodiscard]] auto index_at_point(const RenderContext& context, math::Point point) const
      -> std::size_t;
  [[nodiscard]] auto x_for_index(const RenderContext& context, std::size_t index) const -> float;
  /// 制表符展开结果：`text` 是 `\t` 按制表位补空格的形态，`map[i]` 是
  /// 「原始行内偏移 i → 展开后偏移」的映射（长度 = 原始长度 + 1）。
  struct TabExpansion {
    std::string text{};
    std::vector<std::size_t> map{};
  };
  /// 把一行按 `tab_width_` 展开（逻辑列以**码点**计，`\t` 补到下一个制表位）。
  ///
  /// 为什么必须展开而不是把 `\t` 当普通字形去量/去画：量宽与绘制是两条独立路径，
  /// 字体对 `\t` 的处理（宽度 0 / 小方块 / 按制表位）与「一个字符宽」都不一致，
  /// 于是**光标、选择、缩进参考线、鼠标命中与真实字位全部错位**，而且随列号累积。
  /// 展开成空格后两条路径天然同源（都是普通字形度量）。
  [[nodiscard]] auto expand_tabs(std::string_view row) const -> TabExpansion;
  /// 垂直滚动条拖拽：`pointer_y` → 新滚动偏移。
  void apply_v_scroll_drag(const RenderContext& context, float pointer_y);
  [[nodiscard]] auto line_of_index(std::size_t index) const -> std::size_t;
  [[nodiscard]] auto line_start(std::size_t line) const -> std::size_t;
  [[nodiscard]] auto line_end(std::size_t line) const -> std::size_t;
  [[nodiscard]] auto line_range(std::size_t line) const -> std::pair<std::size_t, std::size_t>;
  [[nodiscard]] auto column_of(std::size_t index) const -> std::size_t;
  [[nodiscard]] auto index_at_column(std::size_t line, std::size_t column) const -> std::size_t;
  [[nodiscard]] auto word_bounds(std::size_t index) const -> std::pair<std::size_t, std::size_t>;
  [[nodiscard]] auto matching_bracket() const -> std::optional<std::pair<std::size_t, std::size_t>>;
  /// 鼠标位置落在第几行（不在文本区则 -1）。
  [[nodiscard]] auto hover_line_at(const RenderContext& context, math::Point point) const -> int;

  /// 可达最大水平偏移。
  [[nodiscard]] auto max_scroll_x(const RenderContext& context) const -> float;
  void apply_h_scroll_drag(const RenderContext& context, float pointer_x);
  [[nodiscard]] auto line_indent(std::size_t line) const -> std::string;

  void push_undo(bool coalesce);
  void notify_change();
  void notify_cursor();
  void ensure_cursor_visible(const RenderContext& context);
  /// 处理按键：返回是否为本编辑器认识的键（false = 未识别，UiRoot 侧继续冒泡/下沉，
  /// 全局快捷键由此获得落点）。
  [[nodiscard]] auto handle_key(const RenderContext& context, const Event& event) -> bool;
  /// 覆写基类：**只标自己**，不把 layout 脏标记冒泡到根。
  /// 本组件的几何只由自身 `bounds_` + 字号决定，父容器无需重新 measure/arrange。
  /// 冒泡的代价实测极大：根一变脏 → `UiRoot::layout()` → `pending_full_ = true`
  /// → 每次编辑都整帧重绘（1280×800 下 11.5 ms），增量重绘完全失效。
  void mark_layout_dirty() override;
  /// 滚动专用的标脏：只报编辑区自身，不惊动父链（见实现处说明）。
  void mark_scroll_dirty();
  /// 覆写基类：帧首推进光标闪烁并上报损坏区（见基类 `on_time_advance` 的说明）。
  void on_time_advance(const RenderContext& context) override;
  void insert_newline();
  void erase_backward();
  void erase_forward();
  void delete_selection();
  void move_horizontal(int direction, bool extend);
  void move_vertical(const RenderContext& context, int direction, bool extend);
  void move_word(int direction, bool extend);
  void move_to_edge(bool to_end, bool extend);
  void move_document_edge(bool to_end, bool extend);
  void clamp_cursor();
  [[nodiscard]] auto indent_unit() const -> std::string;
  /// 一级缩进占多少个**视觉列**（缩进参考线与缩进折叠的唯一量尺）。
  ///
  /// 不直接用 `tab_width_`：缩进参考线要跟着**文件实际用的缩进宽度**走，
  /// 而 `tab_width_` 是“按 Tab 展开到哪”的渲染口径（默认 4）。两者混用会让
  /// 2 空格缩进的文件一条参考线也不画（不满一级）。
  [[nodiscard]] auto indent_unit_columns() const -> std::size_t;
  /// 逐行的**块参考线列**（字节/视觉列，升序，空 = 本行不画）。
  [[nodiscard]] auto indent_columns(const std::string& line) const -> std::size_t;

  std::string text_{};
  std::string language_{};
  std::shared_ptr<const text::LanguageSpec> custom_spec_{};
  std::size_t cursor_{0};
  std::size_t anchor_{0};
  float scroll_x_{0.0f};
  float scroll_y_{0.0f};
  /// 输入法预编辑串（显示态，见 `preedit()`）。
  std::string preedit_{};
  /// 预编辑串内的光标（**码点**偏移）。
  int preedit_cursor_{0};
  /// 空白滚动开关（见 `set_scroll_beyond_last_line`；默认开）。
  ///
  /// 开启时垂直滚动的上限从 `content - viewport` 变成 `content - line_height`——
  /// 此时末行恰好能贴在视口顶端（而不是夹到“底边对齐”）。
  bool scroll_beyond_{true};
  float font_scale_{1.0f};
  /// 行距倍数（见 `set_line_spacing`）。
  float line_spacing_{kDefaultLineSpacing};
  /// **本行盒的几何**（文字落位 / 墨迹带范围）——从框架的 `ui::layout_text_line` 取，
  /// 组件不再自己算偏移（见 `line_layout.hpp`）。`mutable`：与旁边的几何缓存一样，
  /// 在 `const` 的 `rebuild_line_geometry` 里惰性填充。
  mutable ui::LineGeometry line_geometry_cache_{};
  /// 显式绝对字号（<=0 = 未设，按 `font_scale_` 跟主题）。
  float font_size_px_{-1.0f};
  /// 主题的基准字号（`apply_theme` 记下）。实际字号由它 **惰性算出**：
  ///
  /// 不能把结果缓存成快照——`apply_theme` 只在 `UiRoot::layout()` 里跑，
  /// 而改 `font_scale` 只标了元素脏（本组件故意不让布局脏冒泡到根）→
  /// 快照会停在旧值上（实测：档位 1.15→1.0 后 `font_size` 仍报 17.25）。
  float theme_base_font_{15.0f};
  /// 上次套用的主题**内容快照**（用于“真的变了才标脏”，见 `apply_theme`）。
  ///
  /// ⚠ 不能存指针做身份比较：`UiRoot::set_theme` 是 `theme_ = std::move(theme)`
  /// ——**同一地址、内容变了**。指针相等在这里恒成立，于是切主题后
  /// `theme_base_font_` 永远停在第一次套用的值上（实测：`--st-ui-font-scale`
  /// 与亮/暗切换对编辑器全部无效）。
  std::optional<ThemeSnapshot> applied_theme_{};
  int tab_width_{4};
  /// 缩进参考线用的“一级缩进列数”缓存（键：`span_generation_`；见 `indent_unit_columns`）。
  mutable std::size_t indent_unit_cache_{0};
  mutable std::size_t indent_unit_generation_{static_cast<std::size_t>(-1)};
  bool insert_spaces_{true};
  bool read_only_{false};
  bool show_line_numbers_{true};
  /// 行号栏在哪一侧（见 `set_gutter_side`）。默认左。
  GutterSide gutter_side_{GutterSide::Left};
  bool highlight_enabled_{true};
  bool indent_guides_{true};
  bool auto_pairs_{true};
  /// 拖选进行中（Mouse(左)Down 置位、MouseUp 清除；Move 期间扩选）。
  ///
  /// 不用 `event.button` 判定：Win32 的 `WM_MOUSEMOVE` 不携带按键状态（后端恒传 0），
  /// 按它判定拖选在真窗口永远不触发（实测发现；协议驱动的 move 默认 button=1 才"能用"）。
  bool selecting_{false};

  // 渲染缓存（`mutable`：`paint_content` 为 const，但需要惰性重建）。
  //
  // **分两层**：行索引（`line_spans_`）只随文本变、一趟扫描即可；高亮 token 还要看语言规则，
  // 贵一个数量级。分开后"取行号/算列"这类高频操作不会触发高亮重算（否则批量编辑退化为 O(n²)）。
  mutable bool spans_dirty_{true};
  mutable bool tokens_dirty_{true};
  /// “续扫起点”的字节偏移：被单帧时间预算截断后记在这里，下一帧接着扫。
  ///
  /// `kNoResume` = 不在续扫中（常态）。用它而不是 `dirty_from_byte_` 判
  /// “是否续扫”：后者的 0 值同时是“从开头扫”的合法偏移，两者会混淆。
  ///
  /// **不能把它当成普通编辑的起点**：普通键入只应扫几行（`kMaxRescanLines`），
  /// 而续扫属于“一轮全量重建”，该走时间预算。实测把两者混在一起时，
  /// 40000 行文件单次键入变成 **122ms**（每次按键都烧满 8ms 预算）。
  static constexpr std::size_t kNoResume = static_cast<std::size_t>(-1);
  mutable std::size_t highlight_resume_byte_{kNoResume};
  /// 全量高亮重建的累计次数（诊断/测试用；见属性面 `highlight_full_rebuilds`）。
  mutable std::size_t full_rebuilds_{0};
/// “token 缓存已不可增量修正，必须全量重建”（换语言/换文件/开关高亮/行数变了且无法对齐全触发）。
///
/// 与 `tokens_dirty_` 的区别：后者只说“需要重算”，本字段说“**不能增量**”。
/// 分开的理由：大文件里每一次键入都只脏一行，增量重扫 40 行 vs 全量 40000 行
/// 差三个数量级（实测 2.1s/帧 → 亚毫秒）。
mutable bool token_full_dirty_{true};
/// 本次编辑发生在**旧文本**的哪个字节偏移（`notify_change` 记，`rebuild_tokens` 换算成行号）。
mutable std::size_t dirty_from_byte_{0};
/// 本次编辑从**哪一行**开始可能受影响（增量重扫的起点）。
mutable std::size_t dirty_from_line_{0};
mutable bool geometry_dirty_{true};
  /// 文本世代号（每次 `mark_highlight_dirty` 递增）。
  ///
  /// 用途：给**惰性重算的派生量**做缓存键（目前是 `max_line_width`）。
  /// 用世代号而不是“内容 hash”——文本变更处已标脏，再算一遍 hash 等于
  /// 又把全文件扫一次（那正是要避开的成本）。
  mutable std::size_t span_generation_{0};
  mutable std::vector<std::pair<std::size_t, std::size_t>> line_spans_{};
  mutable std::vector<LineTokens> line_tokens_{};
  /// **已扫到第几行**（`rebuild_tokens` 每轮写；`highlight_progress` 读）。
  ///
  /// 只用于可观测性：判"预算截断后有没有续扫推进"必须有一个与 token 内容无关的
  /// 量——不能去数"连续非空 token 的行"（Markdown 的空行/纯文本行本来就没 token）。
  mutable std::size_t highlight_scanned_lines_{0};
  /// **本轮批量重扫已经花掉的预算（纳秒）**。
  ///
  /// 为什么需要它：`rebuild_line_geometry` 在一次绘制里有 13 个调用点，每个都
  /// 走到 `rebuild_tokens`。而时间预算原本按**单次调用**算（每次都重新
  /// `now + 8ms`）⇒ 一帧连跑十几轮、每轮各花一个预算 ⇒ 预算形同失效
  /// （实测 601 行在**一帧**内全扫完）。
  ///
  /// 改成跨调用累计后，"一帧 13 轮"合计只花一个预算；扫完清零、下次重新开始。
  /// **刻意不引入"帧"概念**：前两版分别用「`paint_content` 复位旗标」与
  /// 「比较 `time_seconds` 是否换帧」当闸门，各自撞上
  /// ①"每帧都会绘制"不成立（视口剔除的帧不进 `paint_content` ⇒ 旗标卡死、
  ///   所有批量重扫被静默吞掉，画面全 plain 而属性面全"正常"）；
  /// ②测试的 `draw(0.0)` 连画几百帧同一个时间值（⇒ 永远"同一帧"、续扫死锁）。
  mutable std::int64_t highlight_budget_spent_ns_{0};
/// `line_states_[i]` = **第 i 行开头**的词法状态（跨行结构入口：块注释/多行串）。
///
/// 尺寸 = 行数 + 1（末项是文件尾的状态）。增量重扫靠它判“从哪行重扫”与
/// “扫到哪就可以停”（重扫后的出口状态与旧记录相等 ⇒ 后续行一字不差）。
mutable std::vector<text::HighlightState> line_states_{};
/// **括号对参考线区间**（绝对行号；来自 `HighlightScan::bracket_pairs`）。
///
/// 口径对齐 Monaco 的 `bracketPairGuides`（`getLinesBracketGuides`）：
/// 一个跨行块一条线，从开括行连到闭括行，列 = `(depth - 1) * indentUnit`。
///
/// 不是“每层一条”：那是 Monaco 的 indentation guides
/// （`getLinesIndentGuides`，按 `ceil(indent / indentSize)` 逐层画），
/// 在嵌套深的代码上满屏竖线。两套机制是独立的，不能混。
mutable std::vector<text::BracketPairRange> bracket_guide_pairs_{};
/// 全文末行的词法状态（换文件/换语言时作 baseline）。
mutable text::HighlightState language_state_{};
/// 外部结构高亮结果（语法解析器给的）。
///
/// 语义：覆盖词法器在**同一字节区间**上的结论；不参与增量状态机
/// （它不是状态机的产物，而是从外面整批换进来的）。
std::vector<text::Token> external_highlight_{};

/// 把 `external_highlight_` 套到 `line_tokens_` 上（按字节区间覆盖）。
///
/// 为何单开一个函数：它要在**每次重扫收尾**后跑，而重扫有多条提前返回的路径；
/// 写成局部代码块容易漏掉某条。
void apply_external_highlight_overlay() const;
/// 单次增量重扫的行数上限。
///
/// 为何要有上限：未闭合块注释/多行串会让“状态回到已知值”永远不发生
/// （例如在文件开头敲 `/` 开了一个永不闭合的注释），那时重扫会一直跑到文件尾——
/// 等于退回全量。封顶后至少保证单次代价可预期；超出部分留给下一次编辑继续。
/// 48 行 ≈ 一屏多一点（实测单行词法 ≈ 6µs，48 行 ≈ 0.3ms）。
  static constexpr std::size_t kMaxRescanLines = 48U;
/// 增量重扫的**分块大小**：每扫完一块就检查“状态是否已回到旧记录”，回去就停。
/// 取 8：常见编辑的波及范围就是本行 + 下一行，块太大就白扫。
static constexpr std::size_t kRescanChunkLines = 8U;
  mutable float line_height_cache_{0.0f};
  mutable float gutter_cache_{0.0f};
  mutable float max_line_width_cache_{0.0f};
/// 逐行度量宽缓存（`-1` = 未量）。尺寸与 `line_spans_` 对齐。
///
/// 为何逐行存：最宽行只为横向滚动范围服务，而**滚动条每帧都要它**。
/// 整表重量的代价是 O(总行数 × 行宽)——实测 40000 行下每次键入 ~1.4s
/// （就是因为世代号一变就把整表重算一遍）。逐行缓存后单点编辑只重量那一行。
mutable std::vector<float> line_widths_{};
/// `line_widths_` 中从这一行起无效（之前的最多到编辑点，不受影响）。
mutable std::size_t line_widths_valid_from_{0};
/// 当前最宽行的行号（`max_line_width` 维护）。
///
/// 为何要记它：编辑后判“最大宽度要不要重算”靠它——
/// 改的**不是**最宽行且不改得比它宽 ⇒ 最大值不变，O(1)；
/// 否则才需重扫（大概率只是更新一下这一行的值）。
mutable std::size_t widest_line_{0};
/// `line_widths_` 缓存对应的**行数**（`max_line_width` 写入）。
///
/// 为何需要它（而不只看 `size()`）：插入/删除一行后“行数恰好一样”也可能发生
/// （同时插一行又删一行），那时 `size()` 对不上是唯一可靠判据。
mutable std::size_t widths_line_count_{static_cast<std::size_t>(-1)};
  /// `max_line_width_cache_` 对应的世代号（与 `span_generation_` 比较）。
  mutable std::size_t max_width_generation_{static_cast<std::size_t>(-1)};
  /// 上一帧绘制的可见行范围（1 起闭区间；`{1,0}` = 还没画过）。
  ///
  /// 为何缓存而不是每次现算：宿主在**帧首**要它（`visible_line_range_now()`），
  /// 而现算需要 `RenderContext`（绘制期才有）。一帧滞后在这里不可见。
  mutable std::size_t last_visible_first_{1};
  mutable std::size_t last_visible_last_{0};
  /// 光标闪烁状态机（协议见 `include/st/ui/blink.hpp`）。
  ///
  /// 只在**相位真翻转**的那一帧上报损坏区，否则每帧上报会与「帧间损坏判据」
  /// 互相拉成每帧续帧循环。`mutable`：`paint_content` 是 const。
  mutable BlinkCursor caret_blink_{};
  /// 行装饰（整体替换语义，见 `set_line_decorations`）。
  std::vector<LineDecoration> line_marks_{};
  /// 按行号索引的装饰表（绘制热路径用；`set_*` 时重建）。
  /// 每个槽存「该行的装饰下标 +1」（0 = 无），避免绘制里线性查找。
  mutable std::vector<std::size_t> line_mark_index_{};
  /// 诊断标记（按 begin 排序；绘制与命中都靠这一点做二分/提前退出）。
  std::vector<DiagnosticMark> diagnostics_{};
  /// 当前悬浮提示指向的诊断下标（用下标而非指针：`set_diagnostics` 后指针会悬垂）。
  std::optional<std::size_t> hover_diagnostic_index_{};
  /// 悬停行（鼠标所在行；-1 = 无）——行底纹用，不参与内容缓存。
  int hover_line_{-1};
  /// 行号栏行内动作（见 `set_gutter_action`）：给定行号返回符号，空串 = 不显示。
  std::function<std::string(std::size_t line)> gutter_glyph_for_line_{};
  std::function<bool(std::size_t line)> gutter_action_activated_{};
  /// 当前悬浮行上显示的箭头命中区（绘制时算，点击时用；同一口径）。
  mutable math::Rect gutter_action_rect_{};
  /// 诊断：`MouseDown` 进入次数与最后一次算出的按钮列位置（e2e 用）。
  mutable std::size_t gutter_hit_probe_{0};
  mutable float gutter_probe_action_x_{0.0f};
  mutable float gutter_probe_action_w_{0.0f};
  /// 水平滚动条拖拽中（左键在滑块/轨道上按下后跟 move）。
  bool h_dragging_{false};
  /// 垂直滚动条拖拽中（同上，垂直方向）。
  bool v_dragging_{false};
  /// 上一帧绘制时两条滚动条的轨道矩形（`cursor_at` 用；它拿不到 `RenderContext`）。
  ///
  /// 为何缓存而不是现算：滚动条可见性依赖 `max_scroll_x(context)`（要量最宽行）
  /// **视图状态快照**：切标签时保存/恢复"用户在这个文件里看到哪儿、能撤回什么"。
  ///
  /// 为什么需要它（2026-12-04 实测）：多标签切换走 `set_text(buffer.text)`，
  /// 而 `set_text` 的语义是「换了一份文档」——它按设计清 `cursor_`、`scroll_x/y_`、
  /// `undo_stack_`、`redo_stack_`。于是用户在第 800 行改了几处、撤销栈里有 10 步，
  /// 切去另一个文件再切回来：**回到第 1 行、撤销历史全没、改动撤不回来**。
  ///
  /// 这不是性能问题（实测字形缓存跨文档共享、重灌后滚回仍是 0 字栅格化），
  /// 纯粹是**状态没地方存**。
  ///
  /// 刻意**不含全文**：文本在宿主 buffer 里，重复存一份只会让两份数据互相漂移。
  /// 恢复时必须保证「文本已经是这份」，否则光标/滚动会被夹到错误的行上
  /// ——调用方负责先 `set_text` 再 `restore_view_state`。


  /// 与 `max_scroll_y()`（要行高），两者都要 context。而指针查询发生在鼠标移动时，
  /// 那时没有 context。缓存的滞后期只有一帧，而滚动条的出现/消失不由鼠标驱动。
  mutable math::Rect last_v_bar_rect_{};
  mutable math::Rect last_h_bar_rect_{};
  float v_drag_offset_{0.0f};
  float h_drag_offset_{0.0f};
  mutable std::shared_ptr<const text::LanguageSpec> spec_cache_{};
  mutable bool spec_resolved_{false};

  /// 恢复视图状态后需要一次滚动夹取（帧首泵里没有 context，只能延后到绘制路径）。
  /// 不清它会让「切回标签后滚动停在越界位置」——那在文档变短时是真会发生。
  mutable bool scroll_needs_clamp_{false};
  std::vector<Snapshot> undo_stack_{};
  std::vector<Snapshot> redo_stack_{};
  std::int64_t last_edit_ms_{0};

  // —— 查找态（命中表为字符区间，绘制与跳转共用；文本变化即失效重建）——
  std::string find_needle_{};
  bool find_case_{false};
  bool find_word_{false};                       ///< 全词匹配（见 `FindOptions`）
  bool find_active_set_{false};                 ///< find_active_ 是否有效（空命中表也有"无选中"态）
   std::vector<std::pair<std::size_t, std::size_t>> find_matches_{};  ///< 升序 [begin,end)
 /// **行 → 该行范围内 `find_matches_` 的下标区间** `[first, second)`。
 ///
 /// 为何要它（实测）：绘制时曾是“每一可见行 × 全部命中”两层循环——
 /// 命中数 100 万时编辑帧 paint 从 17.4ms 涨到 **74.2ms**（4.2×）。
 /// 而屏幕外的命中完全不用看。有了这张表，每行只遍历自己那几条。
 /// 与 `find_matches_` **同批重建**（`rebuild_find_matches`），两者一旦分家，
 /// 高亮就会画到别的行上（而画面上不易察觉）。
 std::vector<std::pair<std::size_t, std::size_t>> find_line_ranges_{};
 std::size_t find_active_{kNoFindMatch};
 bool find_enabled_{false};                    ///< set_find 后为 true（clear_find 置 false）

 void rebuild_find_matches();
 /// 本行的命中下标区间 `[first, last)`（见 `find_line_ranges_`）。
 [[nodiscard]] auto find_range_of_line(std::size_t line) const
     -> std::pair<std::size_t, std::size_t>;
  void select_find_match(std::size_t index);
  /// 文本被编辑后保持查找态：重建命中表、当前命中夹取。
  void refresh_find_after_edit();
};

}  // namespace st::ui

// ── 自注册声明（`st/ui/component_registry.hpp`）───────────────────────
// 只声明导入函数；真正的登记在实现文件里（静态初始化在静态库中不可靠，
// 见 component_registry.hpp 文件头的实测记录）。
//
// ⚠ include 本头 + 调用 `st::ui::import_components<类名>()` 才真正可用；
//   `st/ui/components/all.hpp` 一次做完全部导入。
#include "st/ui/component_registry.hpp"

ST_UI_COMPONENT(::st::ui::CodeEditor, "CodeEditor")
