#pragma once

/// gbcode 的**结构高亮增强**：把 tree-sitter 的语法树结果喂给编辑器的词法高亮。
///
/// ## 为什么需要这一层
///
/// 编辑器自带词法器（`st::text::highlight`）是状态机，它在三类构造上会判错：
///
/// - **原始字符串** `R"delim(...)delim"` —— 中间可以有引号、换行、任意字符；
/// - **带转义的字符串** `"a\"b"` —— 转义引号不是结束；
/// - **跨行块注释** `/* … */`。
///
/// 语法解析对这些有定论（它们是一个语法节点，边界由解析器给出）。
///
/// ## 降级（本文件最重要的一条约束）
///
/// tree-sitter 是**可选依赖**（`deps/` 不入库）。`available()` 为假时
/// 本模块的所有接口必须返回"我没意见"，**绝不返回空结果冒充结论**——
/// 那会让调用方以为"这里没有需要着色的东西"，从而漏掉本该上色的整段代码。
///
/// ## 性能：为什么必须节流（实测数据，不是猜的）
///
/// `lexical_spans` 是**全量解析**（每次新建解析器）。release 档实测：
///
/// | 行数 | 耗时 | 判定 |
/// |---|---|---|
/// | 1000 | 5 ms | 可用 |
/// | 2000 | 11 ms | 接近一帧（16ms） |
/// | 5000 | 29 ms | 键入必卡 |
/// | 20000 | 119 ms | 不可用于打字路径 |
/// | 40000 | 241 ms | 同上 |
///
/// 线性增长约 **6 µs/行**。因此：
///
/// - **不能**在每次 `on_change` 里直接解——每敲一个字一次全量解析；
/// - 正确做法是 `SyntaxRefresher` 的**延迟合并**（停手 `kIdleDelay` 后一次）；
/// - 超过 `kMaxLines` 直接不做（解析代价大于收益，词法器已够用）。
///
/// 后续若要接更大的文件，应该引入 tree-sitter 的**增量解析**
///（`ts_tree_edit` + 复用旧树）或**局部重解**（只解改动所在的顶层节点）——
/// 那需要本包暴露新的接口，不是调参数能解决的。

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "st/text/highlight.hpp"

namespace gbcode {

/// 一次文本变更（字节口径，供测试与调试检视）。
///
/// 字段含义与 `st::treesitter::Edit` 一致。这里重定义一份而不是直接用它：
/// `SyntaxRefresher` 要能在**依赖不在**时编译（`syntax_boost.hpp` 不 include
/// tree-sitter 的头，那是可选依赖）。
struct DerivedEdit {
  std::size_t start{0};
  std::size_t old_end{0};
  std::size_t new_end{0};
};

/// 由两份文本推导出一次编辑区间（公共前缀 + 公共后缀法）。
///
/// 公开它是因为它是**整条增量链路上唯一由我们自己写的部分**，
/// 必须能被单测钉住——推导错的表现是“着色整体错位、无任何报错”。
///
/// 多处远隔改动会退化成一个**大区间**（正确但保守：重解那一段，结果仍对）。
[[nodiscard]] auto derive_edit(std::string_view old_text, std::string_view new_text) -> DerivedEdit;

/// 结构高亮的可用性（`deps/` 里没有 tree-sitter 时为 false）。
[[nodiscard]] auto syntax_available() -> bool;

/// 把 gbcode 的语言名（`"cpp"`/`"c"`）映射到 tree-sitter 语言包；
/// 没有对应语言包时返回空串。
[[nodiscard]] auto syntax_language_for(std::string_view editor_language) -> std::string_view;

/// 取结构高亮片段，**直接是编辑器要的 `Token` 口径**（字节半开区间）。
///
/// 只返回有信心的那几类（注释/字符串/数字/字符）；关键字与标识符仍交给词法器——
/// 那部分词法器做得又快又对，走语法解析是浪费。
///
/// 返回空 vector = "本模块没有可用意见"，调用方应完整退回词法器。
///
/// ⚠ 这是**同步全量解析**（代价见文件头表格）。不要在键入路径上直接调，
/// 走 `SyntaxRefresher`。
[[nodiscard]] auto syntax_spans(std::string_view editor_language, std::string_view text)
    -> std::vector<st::text::Token>;

/// 结构刷新的节流器：把连续的编辑合并成**停手后的一次**解析。
///
/// ## 为什么需要它（实测依据见文件头）
///
/// 2000 行文件单次解析 11 ms——键入时每字一次就是 11ms/键，
/// 用户感知为"打字发粘"。合并后的代价是**停手时一次**，与敲字速度无关。
///
/// ## 用法（宿主一帧调一次 `poll`）
///
/// ```cpp
/// editor.on_change = [this](std::string_view text) {
///   refresher_.notify_edit(text);          // 只记"变了"，不解析
/// };
///
/// // 帧泵里
/// if (auto spans = refresher_.poll(); spans.has_value()) {
///   editor.set_external_highlight(std::move(*spans));   // 有结论才动
/// }
/// ```
class SyntaxRefresher {
 public:
  SyntaxRefresher();
  ~SyntaxRefresher();
  SyntaxRefresher(SyntaxRefresher&&) noexcept;
  auto operator=(SyntaxRefresher&&) noexcept -> SyntaxRefresher&;
  SyntaxRefresher(const SyntaxRefresher&) = delete;
  auto operator=(const SyntaxRefresher&) -> SyntaxRefresher& = delete;

  /// 停手多久后解析。150ms 是常见键入间隔量级：
  /// 低于它就等于"每个字都解"，高于它用户会觉得高亮跟不上手。
  static constexpr std::chrono::milliseconds kIdleDelay{150};

  /// 超过这个行数的文件**不再放弃高亮**，但首次解析要谨慎。
  ///
  /// 2000 行是**全量**解析的上限（release 实测 11ms）。超过它之后靠
  /// **增量解析**接管：实测 16500 行单字插入 2ms，且与文件大小基本无关
  ///（见 `parse_incremental` 的文档）。所以这个常量现在只约束"首次全量"。
  static constexpr std::size_t kMaxLines{2000};

  /// 记下"内容变了"。**只记标志与文本**，不做任何解析工作。
  ///
  /// 编辑区间由本类**自己 diff 推导**（见 `poll` 的注释）——
  /// 不为一个可由文本对算出的量去改编辑器接口。
  void notify_edit(std::string_view text);

  /// 语言变了（切文件/切语言）：取消待处理的重解，并**立即**标记需要刷新。
  void notify_language(std::string_view language);

  /// 帧泵专用：语言与当前不同时才更新（幂等）。
  ///
  /// 与 `notify_language` 的差别只有一条：**相同则什么都不做**。
  /// 为何需要它：帧泵每帧都调，若用 `notify_language` 就会每帧把
  /// `dirty_` 置上 + 重置停手计时——于是**永远停在不到 150ms 的状态，
  /// 一次也不会解析**。
  void sync_language(std::string_view language);

  /// 帧泵调用。返回 `nullopt` = 本次没有结论（别动编辑器的外部高亮）；
  /// 返回 `vector` = 有新结论（可能是空 vector，表示"该清掉了"）。
  ///
  /// 只在"有编辑待处理 且 已停手超过 `kIdleDelay`"时产出结论。
  [[nodiscard]] auto poll() -> std::optional<std::vector<st::text::Token>>;

  /// 是否有待处理的编辑（调试/测试用）。
  [[nodiscard]] auto pending() const noexcept -> bool { return dirty_; }

 private:
  /// 实现细节（持有上一棵树；定义在 `.cpp`）。
  ///
  /// 为何用 pimpl：`Tree` 的类型只在 `syntax_boost.cpp` 里可见
  ///（它来自 `deps/st-treesitter` 的公共头）——而这个头文件被大量 gbcode
  /// 源文件包含，不能把可选依赖的类型摆进来。
  struct State;
  std::unique_ptr<State> state_{};

  std::string text_{};
  /// 上一次**已解析过**的文本：用来算增量编辑区间。
  std::string parsed_text_{};
  std::string language_{};
  bool dirty_{false};
  std::chrono::steady_clock::time_point last_edit_{};
};

}  // namespace gbcode
