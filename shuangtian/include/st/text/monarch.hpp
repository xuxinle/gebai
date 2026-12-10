#pragma once

/// **Monarch 词法器**：把 Monaco/VSCode 的語法定义（JSON）编译成一台可复用的
/// 状态栈词法器，供 code_editor 做逐行自动机式高亮。
///
/// ## 为什么是这套算法
///
/// gbcode 原先用 tree-sitter 做结构高亮。它是**语法解析器**：能给出语义（`int` 是
/// `storage.type`、`std::string` 是命名空间+类型），但代价是每门语言一张几 MB 的
/// 状态转移表——21 种语言合计 26.5MB，占了当时 35MB exe 的 75%。
///
/// Monarch 是 VSCode 自己的编辑器着色模型：**正则 + 状态栈**。它不产出语义，但
/// 产出的是「VSCode 里你看到的那套颜色」——因为 VSCode 用的就是这份定义。
/// 体量上也不再需要任何二进制语法表：81 门语言的 JSON 合计约 320KB。
///
/// 实测（release，x86-64，GCC 16.2）：
///
/// | 实现 | cpp 每行耗时 |
/// |---|---|
/// | 朴素 Monarch（每条规则逐条试 `std::regex`） | 62 µs |
/// | + 首字节分桶 | 19 µs |
/// | + 字面量/简单模式手写匹配器 | **9.5 µs** |
/// | 框架内置 `st::text::highlight` 词法器（对照） | 2.7 µs |
/// | tree-sitter（`syntax_boost.cpp` 原注） | 6 µs |
///
/// 剩下的成本是 `std::regex` 的**固定下限**（libstdc++ 的 NFA 解释器单次调用约
/// 400 ns，与模式复杂度基本无关），不是这里的算法能再压的。
///
/// 真正的可用性来自**调用方按行缓存**（见 `st::ui::CodeEditor`：编辑只重扫改动行，
/// 且状态回到旧值即提前收尾），因此单行 9.5 µs 等价于「键入时亚毫秒」。
///
/// ## 与官方实现的取舍
///
/// 语义逐项对齐 Monaco 的 `monarchCompile.js` / `monarchLexer.js`（含 `@rematch`、
/// `cases`、`@brackets`、`goBack`、`nextEmbedded`、状态栈 `push/switchTo/pop/popall`）。
/// 已知偏离，都写在这里：
///
/// - **`token.transform` / 函数型动作**：Monarch 的 JS 定义允许写函数。本引擎是纯数据
///   驱动，函数一律拒绝（编译期记一条降级日志、该条规则降级为字面量）。
///   实测 81 份官方定义里**没有**用到函数动作。
/// - **单条规则的正则编译失败**只降级那一条（见 `Rule::style`），不像官方那样整门语言抛错。
///   现实动机：Monarch 源里有裸 `{`、`\u{...}` 这类 ECMAScript 与 libstdc++ 理解不一致的
///   写法（3475 条里 45 条，1.3%）；整门语言失效不可接受，个别字符少点颜色可以接受。
/// - **`nextEmbedded` 只在 10 门语言出现**（html/php/markdown/mdx/razor/twig/handlebars/
///   less/graphql/postiats），且都是「宿主语言里嵌 JS/CSS/Markdown」。这里实现为
///   递归调用子语言词法器，状态随行状态保存。
///
/// ## 线程模型
///
/// `MonarchLexer` **编译后只读**：`tokenize_line` 不修改自身任何字段，可被多线程同时调用。
/// 编译（`compile`）要写字段，**不可重入**；进程级缓存 `monarch_language(name)` 内部加锁。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "st/core/error.hpp"
#include "st/core/json_fwd.hpp"   // `st::Json` 只出现在签名里，不拉完整实现

namespace st::text {

/// Monarch 的类型名在进程内的**驻留 id**。
///
/// ## 为什么不让每个 token 带字符串
///
/// 一行代码通常产出 10~40 个 token（空白也算）。若每个都 `std::string`（SSO 下
/// 32 字节起步）加一次拷贝，光是内存流量就压过词法本身。实测 400 行文件在
/// 「每 token 一个 string」形态下多花约 40% 时间，且这些串**绝大多数是重复的**
/// （同一门语言的类型集合是固定的几十到几百个）。
///
/// 因此：类型名在编译期驻留一次（`MonarchLexer::type_name`），token 只带 `uint16_t`。
/// `kNoType`（0）表示「无类型」——即官方实现里 `type === ''` 的情形，绘制时按默认前景色。
using TokenTypeId = std::uint16_t;

/// 无类型（默认前景色）。
inline constexpr TokenTypeId kNoType = 0;

/// 一个着色片段：**行内相对**的 UTF-8 字节偏移半开区间 `[begin, end)` + 类型 id。
struct MonarchToken {
  std::size_t begin{0};
  std::size_t end{0};
  TokenTypeId type{kNoType};
  /// **括号嵌套深度**（0 = 不是括号，1 = 最外层）。
  ///
  /// 只对 `delimiter.bracket` 类 token 有意义，而嵌套括号的彩虹配色就靠它：
  /// 光凭 `TokenKind` 只能知道“这是个标点”，分不出 `f(g(h(x)))` 里哪对括
  /// 对应哪对——而那正是这个字段存在的全部理由。
  ///
  /// 深度由引擎在逐字符扫描时维护（存在 `MonarchState` 里跨行传递），
  /// 而不是由渲染侧事后配对：后者需要逆序回溯，且遇到不配对的括就无从定层。
  std::uint8_t bracket_level{0};
};

/// 行间传递的词法状态。
///
/// ## 为什么是结构体而不是一个 `uint64`
///
/// 状态有两部分：**状态栈**（Monarch 的 push/pop 语义）与**嵌入语言上下文**
/// （`nextEmbedded`：html 里嵌 JS、markdown 里嵌代码块…）。后者自身又是一个
/// 完整状态（子语言也维护自己的栈），装不进同一个整数。
///
/// 两者都是**纯值**：相等当且仅当栈与嵌入上下文都相同。`CodeEditor` 靠这条性质
/// 做「状态回到旧值就提前收尾」的判定，因此相等必须是精确的（不能用哈希）。
struct MonarchState {
  /// 状态栈的打包表示：低 3 位是深度，其上每 8 位一级状态 id（最多 7 级）。
  /// 值 0 = 初始状态。
  std::uint64_t stack{0};
  /// 嵌入语言在全局语言表里的 id（`0` = 不在嵌入中）。
  std::uint32_t embedded_language{0};
  /// 嵌入语言自己的状态（同样是 `MonarchState` 的打包形式，递归一层）。
  std::uint64_t embedded_state{0};
  /// **当前括号嵌套深度**（跨行保持）。
  ///
  /// 括号深度与词法状态是**两回事**：它只取决于文本里实际的括号字符，
  /// 与当前在哪个 tokenizer 状态无关（注释/字符串里的括不算——那些由调用方
  /// 按 token 类型过滤）。放在这里是为了跨行延续：
  /// 一个函数体可能跨几十行，每行都从 0 开始数的话，括号颜色会逐行乱跳。
  std::uint16_t bracket_depth{0};

  auto operator==(const MonarchState& other) const -> bool = default;
};

/// `tokenize_line` 的输出。
struct MonarchLineTokens {
  std::vector<MonarchToken> tokens{};
  /// 该行**末尾**的状态（下一行拿它当入口）。
  MonarchState end_state{};
};

/// 编译选项（缺省即可；主要给测试与探针用）。
struct MonarchOptions {
  /// 类型名表容量上限（超出则新类型一律映射到 `kNoType` 并记一次降级）。
  ///
  /// 实测 81 门语言合计 267 个不同类型名，单门语言最多约 120 个，256 足够。
  std::uint16_t type_capacity{512};
  /// 是否记录编译期告警（规则降级原因）。默认开：`st::log::out` 里能查到
  /// 「哪门语言的哪条规则为什么降级」——这是排查着色不对的**第一手证据**。
  bool log_diagnostics{true};
};

/// 一条编译期诊断。
struct MonarchDiagnostic {
  std::string language{};
  std::string rule{};
  std::string reason{};
};

/// 编译后的 Monarch 词法器（只读、可共享）。
///
/// 用法：
///
/// ```cpp
/// const auto lexer = st::text::monarch_language("cpp");   // 进程级缓存
/// if (!lexer) { /* 这门语言没有定义：退回内置词法器 */ }
/// std::text::MonarchState state{};                        // 文件开头 = 初始状态
/// for (each line) {
///   auto out = lexer->tokenize_line(line, state, /*has_eol=*/true);
///   state = out.end_state;
///   // out.tokens 是行内相对偏移
/// }
/// ```
class MonarchLexer {
 public:
  MonarchLexer();
  ~MonarchLexer();
  MonarchLexer(const MonarchLexer&) = delete;
  auto operator=(const MonarchLexer&) -> MonarchLexer& = delete;
  MonarchLexer(MonarchLexer&&) noexcept;
  auto operator=(MonarchLexer&&) noexcept -> MonarchLexer&;

  /// 语言 id（`"cpp"` / `"markdown"` …）。
  [[nodiscard]] auto language_id() const -> std::string_view;

  /// 类型 id → 类型名（`"keyword.directive.include.cpp"`，**已带 tokenPostfix**）。
  ///
  /// 返回空串表示 id 无效（`kNoType` 也为空串）。
  [[nodiscard]] auto type_name(TokenTypeId id) const -> std::string_view;

  /// 全部类型名（按 id 升序，`[0]` 是空串）。绘制侧靠它建「类型 → 颜色」表。
  [[nodiscard]] auto type_names() const -> const std::vector<std::string>&;

  /// 该语言声明的嵌入语言名（`nextEmbedded` 用到的，去重后）。
  [[nodiscard]] auto embedded_languages() const -> const std::vector<std::string>&;

  /// 某类型名对应的 id（不存在返回 `kNoType`）。
  ///
  /// 专供**映射层**用：`st::ui` 要把 267 个 Monarch 类型收敛到 19 个
  /// `TokenKind`，走名字匹配（`starts_with("keyword")`）比遍历更高效。
  [[nodiscard]] auto find_type(std::string_view name) const -> TokenTypeId;

  /// 对**单行**做词法。
  ///
  /// `entry_state` 取自上一行的 `end_state`（文件首行传 `{}`）。
  /// `has_eol` 表示该行末尾在真实文本里是有换行的（影响 `includeLF` 语言与
  /// `@eos` 条件动作）。
  [[nodiscard]] auto tokenize_line(std::string_view line, const MonarchState& entry_state,
                                   bool has_eol) const -> MonarchLineTokens;

  /// 编译期诊断（规则降级原因）。
  [[nodiscard]] auto diagnostics() const -> const std::vector<MonarchDiagnostic>&;

  /// 编译耗时（毫秒）。冷启动可见性用——首次打开某语言文件时会付这笔钱。
  [[nodiscard]] auto compile_milliseconds() const noexcept -> double;

  /// 内部实现（定义在 .cpp）。
  struct Impl;

 private:
  friend auto monarch_compile(std::string_view language_id, const st::Json& definition,
                              const MonarchOptions& options)
      -> Result<std::shared_ptr<const MonarchLexer>>;
  /// 装配实现（只给 `monarch_compile` 用；类外无法拿到 `impl_`）。
  void attach_impl(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_{};
};

/// 从 JSON 定义编译。
///
/// `definition` 是 Monarch 的语法对象本身（**不是** `{ "language": ... }` 外壳）。
/// `language_id` 会作为 `tokenPostfix` 的默认后缀。
[[nodiscard]] auto monarch_compile(std::string_view language_id, const st::Json& definition,
                                   const MonarchOptions& options = {})
    -> Result<std::shared_ptr<const MonarchLexer>>;

/// 取进程级缓存的某门语言词法器（首次调用编译，之后共享）。
///
/// 数据来自内嵌的 Monarch 定义表（`third_party/monarch/*.json`，见 `monarch_data`）。
/// 返回 `nullptr` = 这门语言没有定义（**正常情形**，不是错误——调用方退回内置词法器）。
[[nodiscard]] auto monarch_language(std::string_view language_id)
    -> std::shared_ptr<const MonarchLexer>;

/// 内嵌定义表里有哪些语言 id（升序）。启动自检与「语言选择器」用。
[[nodiscard]] auto monarch_languages() -> std::vector<std::string>;

/// 语言 id → 嵌入语言序号（`0` = 不存在）。`MonarchState::embedded_language` 存这个序号。
///
/// 为何不用语言 id 字符串：一行状态要在数千行之间比较相等（增量重扫的提前收尾判据），
/// 字符串比较在那里不可接受。
[[nodiscard]] auto monarch_language_index(std::string_view language_id) -> std::uint32_t;

/// 嵌入语言序号 → 词法器（`0` 或未知序号返回 `nullptr`）。
[[nodiscard]] auto monarch_language_by_index(std::uint32_t index)
    -> std::shared_ptr<const MonarchLexer>;

// ————————————————————————————————————————————————————————————————————————————
// 类型名 → 通用 TokenKind 的收敛
// ————————————————————————————————————————————————————————————————————————————

/// 把 Monarch 的点分类型名（`"keyword.directive.include.cpp"`）收敛到框架的
/// `TokenKind`，返回其底层整数值（避免本头依赖 `highlight.hpp`；调用方可直接
/// `static_cast<st::text::TokenKind>(...)`）。**纯函数、可单测**。
///
/// 判据是 Monarch 类型名的**首段**（大小写敏感，与 VSCode 的 token 匹配一致）。
/// 实测 81 份官方定义共 267 个类型名、41 个首段。
[[nodiscard]] auto monarch_token_kind(std::string_view type_name) -> std::uint8_t;

}  // namespace st::text
