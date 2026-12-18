#pragma once

/// **文本模型（`TextView`）**——编辑器里「文本是什么 + 怎么被改」的**唯一权威**。
///
/// 为什么要有这一层（2026-12-17，用户要求「全部删掉重新写」）：
/// 重写前的 `CodeEditor` 把文本、行索引、几何、装饰、语法状态、编辑历史全部塞在
/// 一个 5341 行的类里（103 个成员变量、`paint_content` 单个函数 1097 行）。
/// 后果不是"代码难看"，而是**同一个事实被多处复制**：某一行是不是"真实内容"、
/// 行号该显示什么、光标在哪个位置——每一项都有 5 份互相漂移的副本。
///
/// 本层只回答两件事，别的都不碰：
/// * **文本是什么**（`text()` / `line_count()` / `line_span()`）；
/// * **它怎么被改**（`insert` / `erase` / `replace`，每条产生一次 `Change`）。
///
/// 刻意**不含**：几何、行高、装饰、语法高亮、光标、滚动、绘制。
/// 那些各自有独立的层（`LayoutEngine` / `LineStore` / `CoordinateMapper` / `Painters`），
/// 它们通过订阅 `on_change` 各自决定如何失效——而不是由本层通知谁去重算什么。
///
/// ## 行口径（全框架唯一一处定义）
///
/// `line_count() = '\n' 出现次数 + 1`。因此：
/// * `""` → 1 行（**空文本也有 1 个空行**，光标就停在那里）
/// * `"a"` → 1 行
/// * `"a\n"` → 2 行（第二行是空行）
/// * `"a\nb"` → 2 行
///
/// 这条口径曾是重写前多起缺陷的源头：差异视图按 `split_lines` 的切法得到 1 行，
/// 差异算法按另一套口径得到 0 行，两侧对不上就"凭空多出一行"或"末尾空行消失"。
/// 现在只有这一处定义，其余各层一律调用本类。

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace st::ui {

class TextView {
 public:
  /// 一行的字节区间 `[begin, end)`，**不含**行尾的 `'\n'`。
  ///
  /// 返回区间而非 `string_view` 是为了不把 `text_` 的生命周期泄漏给调用方：
  /// 调用方要内容时用 `line_text()`，要位置时用本结构。
  struct LineSpan {
    std::size_t begin{0};
    std::size_t end{0};
    [[nodiscard]] auto size() const noexcept -> std::size_t { return end - begin; }
  };

  /// 一次编辑的**最小描述**。
  ///
  /// 各层据此增量更新，不需要整表重建：
  /// * `LayoutEngine`：从 `offset` 所在视觉行起重算断点；
  /// * `LineStore`：按 `removed`/`inserted` 里的换行数平移行属性；
  /// * `CoordinateMapper`：无状态，无需响应。
  ///
  /// `removed` / `inserted` 都是**字节数**（不是行数）。行数变化可由
  /// `count_newlines` 从被替换的旧文本 / 新文本里数出来——但那需要旧文本，
  /// 而 `Change` 刻意不携带旧文本（否则每次编辑都复制一遍整段）。
  /// 需要行数变化的调用方在编辑**之前**数一次，或直接用 `removed_text`。
  struct Change {
    std::size_t offset{0};      ///< 变更起点（字节）
    std::size_t removed{0};     ///< 被删除的字节数
    std::size_t inserted{0};    ///< 新插入的字节数
    std::size_t old_line_count{0};  ///< 变更**前**的总行数（行属性平移要用）
    std::size_t new_line_count{0};  ///< 变更**后**的总行数
    /// 变更起点在**旧文本**里的行号（0 基）。
    ///
    /// 为什么由 `TextView` 提供而不是让订阅者自己算：订阅者拿到 `Change` 时
    /// 文本**已经被改过**，旧文本不复存在——此时再也算不出"变更发生在旧文本的哪一行"。
    /// 而这正是 `LineStore` 平移行属性唯一需要的分界点（之前的行不动、之后的行整体平移）。
    std::size_t old_line{0};
  };

  TextView();
  explicit TextView(std::string text);
  ~TextView();

  TextView(const TextView&);
  auto operator=(const TextView&) -> TextView&;
  TextView(TextView&&) noexcept;
  auto operator=(TextView&&) noexcept -> TextView&;

  // ————————————————————————— 读 —————————————————————————

  [[nodiscard]] auto text() const noexcept -> const std::string& { return text_; }
  [[nodiscard]] auto size() const noexcept -> std::size_t { return text_.size(); }
  /// 行数 = `'\n'` 个数 + 1（空文本算 1 行，见文件头「行口径」）。
  [[nodiscard]] auto line_count() const noexcept -> std::size_t { return line_spans_.size(); }
  /// 第 `line` 行（0 基）的字节区间。越界返回空区间（`begin == end == text_.size()`）。
  [[nodiscard]] auto line_span(std::size_t line) const -> LineSpan;
  /// 第 `line` 行（0 基）的内容（不含 `'\n'`）。越界返回空。
  [[nodiscard]] auto line_text(std::size_t line) const -> std::string_view;
  /// 第 `line` 行（0 基）在全文里的起始字节偏移。越界返回 `text_.size()`。
  [[nodiscard]] auto line_begin(std::size_t line) const noexcept -> std::size_t;

  /// 字节偏移 → `(行, 行内字节列)`。偏移会被夹到 `[0, size()]`。
  [[nodiscard]] auto line_column(std::size_t offset) const
      -> std::pair<std::size_t, std::size_t>;
  /// `(行, 行内字节列)` → 字节偏移。行/列都会被夹到合法范围。
  [[nodiscard]] auto offset_of(std::size_t line, std::size_t column) const -> std::size_t;
  /// 某偏移之前有多少个 `'\n'`（= 它所在的行号）。
  [[nodiscard]] auto line_of_offset(std::size_t offset) const noexcept -> std::size_t;

  // ————————————————————————— 写 —————————————————————————

  /// 整体替换。
  ///
  /// **清撤销栈**（语义是"换了一份文档"）——这是它区别于 `replace` 的关键。
  /// 调用方若要"换文本但保留编辑历史"，用 `replace(0, size(), new_text)`。
  void set_text(std::string text);

  /// 在 `offset` 处插入。偏移夹到 `[0, size()]`。返回实际插入的字节数。
  auto insert(std::size_t offset, std::string_view text) -> std::size_t;
  /// 从 `offset` 起删除 `length` 字节。返回实际删除的字节数。
  auto erase(std::size_t offset, std::size_t length) -> std::size_t;
  /// 用 `replacement` 替换 `[offset, offset + length)`。返回是否真的改动了文本。
  auto replace(std::size_t offset, std::size_t length, std::string_view replacement) -> bool;

  // ————————————————————————— 撤销 —————————————————————————

  /// 一条撤销记录：被替换掉的文本 + 它的位置。
  ///
  /// 存**编辑描述**而不是整份文本副本——一个 10 万行的文件敲一个字符，
  /// 若快照整份文本（重写前正是如此，见 `CodeEditor::Snapshot`），
  /// 撤销栈的每一条都是 1 MB。
  struct UndoRecord {
    std::size_t offset{0};
    std::string removed{};    ///< 被删掉的原文本
    std::string inserted{};   ///< 新插入的文本
    std::size_t cursor_before{0};
    std::size_t cursor_after{0};

    [[nodiscard]] auto operator==(const UndoRecord& other) const -> bool = default;
  };

  /// 把接下来的编辑合并成**一个**撤销步骤（连续打字/连续删除）。
  ///
  /// `merge_key` 为 0 表示不合并。同一个非零 key 且间隔在 `merge_window_ms` 内的
  /// 连续同类编辑会合并——避免"敲 20 个字符要按 20 次撤销"。
  void begin_merge_group(std::int64_t merge_key, std::int64_t now_ms);
  void end_merge_group();

  void set_undo_limit(std::size_t limit);   ///< 0 = 不限
  [[nodiscard]] auto undo_depth() const noexcept -> std::size_t { return undo_.size(); }
  [[nodiscard]] auto redo_depth() const noexcept -> std::size_t { return redo_.size(); }
  void clear_undo();

  /// 撤销/重做。返回是否真的动了文本。
  ///
  /// 撤销后 `cursor` 应落在被撤销编辑的**起点**（与主流编辑器一致）；
  /// 调用方通过 `on_undo_redo` 拿到这个位置。
  auto undo() -> bool;
  auto redo() -> bool;

  // ————————————————————————— 变更通知 —————————————————————————

  /// 订阅文本变化。**每次 `insert`/`erase`/`replace`/`set_text`/`undo`/`redo` 各触发一次**。
  ///
  /// 回调里**不要**再改文本（重入会让 `Change` 的含义失去意义）。
  /// 返回订阅 id，用于 `unsubscribe`。
  auto on_change(std::function<void(const Change&)> callback) -> std::size_t;
  void unsubscribe(std::size_t id);

  /// 撤销/重做后的光标目标位置回调（宿主据此恢复光标）。
  void on_undo_redo(std::function<void(std::size_t cursor)> callback);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;

  std::string text_{};
  std::vector<LineSpan> line_spans_{};
  std::vector<UndoRecord> undo_{};
  std::vector<UndoRecord> redo_{};
  std::size_t undo_limit_{2000};
  std::size_t next_subscription_{1};

  std::int64_t merge_key_{0};
  std::int64_t merge_last_ms_{0};
  bool merging_{false};

  void rebuild_line_index();
  /// 只更新 `[from_line, ∞)` 的行起点（插入/删除后尾部整体平移）。
  void patch_line_index(std::size_t from_line, std::ptrdiff_t line_delta,
                        std::ptrdiff_t byte_delta);
  void notify(const Change& change);
  void push_undo(std::size_t offset, std::string removed, std::string inserted,
                 std::size_t cursor_before, std::size_t cursor_after);
};

/// 数一段文本里的换行数（`line_count` 口径的辅助）。
[[nodiscard]] auto count_newlines(std::string_view text) noexcept -> std::size_t;

}  // namespace st::ui
