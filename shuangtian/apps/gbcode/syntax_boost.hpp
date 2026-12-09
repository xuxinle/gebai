#pragma once

/// gbcode 的**结构高亮**：Monaco Monarch 词法器（`st::text::monarch`）的驱动层。
///
/// ## 这一层现在做什么（2026-12-09 从 tree-sitter 换成 Monarch）
///
/// 原来这里接 tree-sitter：解析出语法树，再把语义区间「覆盖」到编辑器自带的
/// 词法结果上。那套做法的正确性更好（能识别命名空间/类型/原始字符串），
/// 但代价是每门语言一张几 MB 的状态转移表——21 种语言合计 26.5MB，
/// 占了当时 35MB exe 的 75%。
///
/// 现在改成 VSCode 自己用的方案：**Monarch（正则 + 状态栈）**。
/// 82 份官方语法定义合计约 430KB 全部内嵌，换来的是：
///
/// - **exe 里不再有任何语法二进制表**（原来 8 种静态 + 13 个 `grammars/*.dll`）；
/// - **着色与 VSCode 一致**——因为用的就是它那份定义；
/// - 语言数量从 21 种（静态 8 + 插件 13，插件还要额外分发 dll）变成 **82 种全部内置**。
///
/// ## 代价（如实记录）
///
/// Monarch 是**词法级**：它不会告诉你 `int` 是 `storage.type`、`std::string`
/// 里谁是命名空间。这与 VSCode 的编辑器表现一致（VSCode 的类型着色来自语言服务
/// 的语义 token，不是 Monarch），所以对「代码编辑器」这个用途是**对等**的，
/// 但它确实比 tree-sitter 少了语义信息。
///
/// ## 性能：为什么仍然够用（实测，不是估的）
///
/// | 实现 | cpp 每行 |
/// |---|---|
/// | Monarch（本模块，release） | 9.5 µs |
/// | 框架内置词法器（对照） | 2.7 µs |
/// | tree-sitter（原实现，`DESIGN.md` 实测） | 约 6 µs |
///
/// 单看数字是变慢了，但实际键入路径的代价由**编辑器的按行缓存**决定：
/// `CodeEditor::rebuild_tokens` 只从改动行往下重扫到状态回到旧值，
/// 一次键入通常只重扫 1~3 行 ⇒ 亚毫秒。真正要付整篇代价的只有「打开文件」，
/// 而那本来就是分帧续算的（时间预算 + `highlight_progress`）。
///
/// ## 降级（本文件最重要的一条约束）
///
/// Monarch 定义缺失或编译失败时，所有接口必须返回「我没意见」，**绝不返回
/// 空结果冒充结论**——那会让调用方以为「这里没有需要着色的东西」，
/// 从而漏掉本该上色的整段代码（编辑器会退回内置词法器，一切照常）。

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "st/text/highlight.hpp"

namespace gbcode {

/// 一次文本变更（字节口径，供测试与调试检视）。
///
/// 这是**文本差分**的结果（不是词法状态），只用于让宿主知道「从哪一行往后要重扫」。
/// 保留它是因为 `tests/gbcode_derive_edit_test.cpp` 钉着这段推导——
/// 推导错的表现是「着色整体错位、无任何报错」，必须能被单测抓住。
struct DerivedEdit {
  std::size_t start{0};
  std::size_t old_end{0};
  std::size_t new_end{0};
};

/// 由两份文本推导出一次编辑区间（公共前缀 + 公共后缀法）。
///
/// 多处远隔改动会退化成一个**大区间**（正确但保守：重扫那一段，结果仍对）。
[[nodiscard]] auto derive_edit(std::string_view old_text, std::string_view new_text) -> DerivedEdit;

/// 结构高亮的可用性。
///
/// 恒为 true：Monarch 的定义是**内嵌**的，不像 tree-sitter 那样是可选依赖。
/// 保留这个函数是为了让 `page_build.cpp` 的调用点不用改形状，且给未来
/// 「用开关关掉结构高亮」留一个单一判据。
[[nodiscard]] auto syntax_available() -> bool;

/// 编辑器语言名（`"cpp"` / `"c"`）→ Monarch 语言 id；没有对应定义时返回空串。
///
/// 两套名字**只在少数几处不一致**，映射表就是这条边界的唯一事实源：
///
/// | 编辑器 / 扩展名 | Monarch id | 说明 |
/// |---|---|---|
/// | `c`、`cpp` | `cpp` | Monaco 的 C 与 C++ 共用一份定义 |
/// | `shell`/`sh`/`bash` | `shell` | |
/// | `toml` | `ini` | Monaco 里 TOML 没有独立定义，INI 那份覆盖了它的写法 |
/// | `scss`/`less` | 同名 | Monaco 有独立定义 |
///
/// 其余（`rust`/`json`/`go`/`java`/`yaml`/`markdown`/`html`/`css`…）同名直通。
[[nodiscard]] auto syntax_language_for(std::string_view editor_language) -> std::string_view;

/// **当前应该用哪门语言做结构高亮**（单一事实源）。
///
/// 真值源是**当前活动缓冲的语言**，而不是页面级 `language_`——后者只在
/// 手动切语言（`set_language()`）里写，**打开文件不碰它**，于是它记的是
/// 「上一次手动切的那门语言」。拿它解当前文件会让 432 行的 `README.md`
/// 按 C++ 解（tree-sitter 时代实测 16.5ms → 905ms，用户报「切进切出都很卡」；
/// Monarch 下代价小得多，但「按错的语法着色」依然是错的）。
///
/// 参数取「语言列表 + 活动索引」而不是 `std::vector<OpenBuffer>`：
/// 本模块不依赖页面数据结构（`page_data.hpp` 在另一个命名空间），
/// 只靠语言字符串就能表达完这条判据。
///
/// 回退到 `page_language` 的两种情形，都是「缓冲给不出答案」：
/// ① 没有任何缓冲（空工作区首帧）；② 缓冲的语言是空串（扩展名不认识）。
[[nodiscard]] auto pick_highlight_language(std::string_view page_language,
                                          const std::vector<std::string>& buffer_languages,
                                          std::size_t active) -> std::string;

/// 结构刷新的节流器：把连续的编辑合并成**停手后的一次**计算。
///
/// ## 为什么还需要节流（Monarch 已经比 tree-sitter 便宜）
///
/// 单行 9.5 µs 听起来很少，但那是**单行**。打开一个 2000 行的文件要 19ms，
/// 40000 行要 380ms——放到每次键入的路径上就是「打字发粘」。
/// 合并后的代价是**停手时一次**，与敲字速度无关。
///
/// ## 用法（宿主一帧调一次 `poll`）
///
/// ```cpp
/// editor.on_change = [this](std::string_view text) {
///   refresher_.notify_edit(text);          // 只记"变了"，不计算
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

  /// 停手多久后计算。150ms 是常见键入间隔量级：
  /// 低于它就等于"每个字都算"，高于它用户会觉得高亮跟不上手。
  static constexpr std::chrono::milliseconds kIdleDelay{150};

  /// 超过这个行数的文件在**首次**打开时推迟一帧再算。
  ///
  /// 2000 行 ≈ 19ms（Monarch，cpp）。这不是硬上限——大文件照样会被着色，
  /// 只是第一次不阻塞当前帧（见 `compute()` 的 `needs_baseline`）。
  static constexpr std::size_t kMaxLines{2000};

  /// 记下"内容变了"。**只记标志与文本**，不做任何计算。
  void notify_edit(std::string_view text);

  /// 语言变了（切文件/切语言）：丢弃旧状态，并**立即**标记需要刷新。
  void notify_language(std::string_view language);

  /// 帧泵专用：语言与当前不同时才更新（幂等）。
  ///
  /// 与 `notify_language` 的差别只有一条：**相同则什么都不做**。
  /// 为何需要它：帧泵每帧都调，若用 `notify_language` 就会每帧把
  /// `dirty_` 置上 + 重置停手计时——于是**永远停在不到 150ms 的状态，
  /// 一次也不会计算**。
  void sync_language(std::string_view language);

  /// 帧泵调用。返回 `nullopt` = 本次没有结论（别动编辑器的外部高亮）；
  /// 返回 `vector` = 有新结论（可能是空 vector，表示"该清掉了"）。
  [[nodiscard]] auto poll() -> std::optional<std::vector<st::text::Token>>;

  /// **立即**计算并返回结论（绕过 `kIdleDelay` 节流）。
  ///
  /// ## 为何需要它
  ///
  /// 节流的目的是"把连续键入合并成停手后的一次计算"——那是**编辑**场景。
  /// 而**换文档**（打开文件 / 切标签 / 格式化 / 撤销）不是连续输入，
  /// 不存在"等用户停手"的理由。
  ///
  /// 走节流会怎样（实测用户报的"切标签时颜色抖一下、一行横向抖"）：
  /// 1. `set_text` 标脏 → 本帧按**词法**结果画出；
  /// 2. 150ms 后 `poll` 才产出 Monarch 结果 → 下一帧重画。
  ///
  /// 两次绘制之间颜色突变，而文字宽度随颜色所在的字重/字体而变，
  /// 看上去就是"一行横向抖一下"。
  ///
  /// ## 为何要传 `language`（不能只传文本）
  ///
  /// `compute()` 的第一道门是 `if (language_.empty()) return {}`——而 `language_`
  /// **只由 `notify_language`/`sync_language` 更新**，帧泵要到下一帧才调
  /// `sync_language`。于是"换文档后立即 `resolve_now`"会拿到**空结论**：
  /// 着色从未产生，`int` 退回词法器的 `Type` 色，而不是 `keyword.int`。
  ///
  /// 所以本接口把"文本 + 语言"当一个整体收下：换文档时它两是一起变的，
  /// 分开交给两个接口反而给了"文本新、语言旧/空"的窗口。
  [[nodiscard]] auto resolve_now(std::string_view text, std::string_view language)
      -> std::vector<st::text::Token>;

  /// `poll` 与 `resolve_now` 的计算主体（不判时机，只算）。
  [[nodiscard]] auto compute() -> std::vector<st::text::Token>;

  /// 是否有待处理的编辑（调试/测试用）。
  [[nodiscard]] auto pending() const noexcept -> bool { return dirty_; }

 private:
  /// 实现细节（持有词法器与逐行状态；定义在 `.cpp`）。
  struct State;
  std::unique_ptr<State> state_{};

  std::string text_{};
  /// 上一次**已计算过**的文本（用来判断是否需要重算）。
  std::string parsed_text_{};
  std::string language_{};
  bool dirty_{false};
  std::chrono::steady_clock::time_point last_edit_{};
};

}  // namespace gbcode
