#pragma once

/// **行属性表（`LineStore`）**——「第 N 行是什么」的**唯一权威**。
///
/// 为什么要有这一层（2026-12-17，重写的核心动机）：
/// 重写前，一个差异视图的「对齐填充行」要同时被 **5 份数据**描述——
/// `Side::text`（文本里塞了空行）、`Side::numbers`（显示号）、`Side::real`
/// （是不是真实内容）、`Side::marks`（行标记）、以及塞进编辑器里的
/// `CodeEditor::line_marks_`。任何一处漏更新、错位、或单独被改写，
/// 就是一轮实测缺陷：
///
/// | 缺陷 | 直接原因 |
/// |---|---|
/// | 接受变更后撤销，缺行变空行 | 撤销只恢复 `text`，不恢复"哪几行是填充行" |
/// | 撤销后填充身份全丢 | 稀疏装饰表量化不出行数 |
/// | 点填充行打不进字 | 光标位置与可编辑性不共享同一个"行" |
/// | 回车后第二行输不进 | 行数口径在两侧不一致 |
///
/// 本层把这些收敛成**一张表**：逻辑行 → 属性。并且：
/// * **只有一份**，不再向编辑器复制第二份；
/// * **平移只有一个入口**（`apply_change`），由 `TextView::on_change` 自动调用；
/// * **不变量由 `assert_invariants()` 守门**（测试可断言，生产可 vet）。
///
/// ## 与「填充行」的关系
///
/// 重写后**不存在填充行**（见 `docs/EDITOR_REDESIGN.md` §1.4）：
/// 差异视图的对齐靠 `SyncScroll`（边界对 + 线性插值）与行号映射，
/// 编辑器文本只装真实内容。于是本层不再需要 `Filler` 这个 kind——
/// 那正是重写前多起缺陷的共同源头。
///
/// 行属性的用途剩下三类，都是**真实行**上的标注：
/// * 差异视图的改动标记（`Added` / `Removed` / `Modified`）+ 对侧行号；
/// * 诊断（波浪线 / 行尾坏标）；
/// * 行尾灰字（blame / 提示）。

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "st/ui/text/text_view.hpp"

namespace st::ui {

/// 行号显示的特殊值。
inline constexpr std::size_t kNoLineNumber = static_cast<std::size_t>(-1);
/// 「用本行真实行号（1 基）」的哨兵——`display_number` 的默认值。
inline constexpr std::size_t kUseRealLineNumber = 0;

/// 一行的类目（决定行底纹与左侧色条）。
enum class LineMarkKind : std::uint8_t {
  None = 0,
  Added,      ///< 新增行（差异视图右栏）
  Removed,    ///< 删除行（差异视图左栏）
  Modified,   ///< 修改行
  Context,    ///< 差异上下文（不变行）
};

/// 一行内的字符区间标记（行内改动、查找命中、语法错误等）。
struct InlineRange {
  std::size_t begin{0};   ///< 相对**行首**的字节偏移
  std::size_t end{0};
  std::uint32_t color{0}; ///< 0 = 用行 kind 的默认色
  [[nodiscard]] auto operator==(const InlineRange& other) const -> bool = default;
};

/// 诊断条目（波浪线）。
struct Diagnostic {
  std::size_t begin{0};          ///< 相对行首的字节偏移
  std::size_t end{0};
  std::uint8_t severity{1};      ///< 1 = error / 2 = warning / 3 = info
  std::string message{};
  [[nodiscard]] auto operator==(const Diagnostic& other) const -> bool = default;
};

/// 一行的全部属性。**默认构造 = 没有任何标注**（最常见的行，不占内存）。
struct LineMarkData {
  LineMarkKind kind{LineMarkKind::None};
  /// 显示的左栏行号：`kUseRealLineNumber` = 用真实行号；`kNoLineNumber` = 不显示；
  /// 其余为具体数值（差异视图里显示"对侧那一行的行号"）。
  std::size_t display_number{kUseRealLineNumber};
  /// 左侧色条（git 风格的改动条）。`0` = 不画。
  std::uint32_t gutter_bar_color{0};
  /// 行尾灰字（blame / 提示）。
  std::string end_text{};
  /// 行内标记区间（升序、互不重叠）。
  std::vector<InlineRange> inline_ranges{};
  /// 诊断（同一行可多条）。
  std::vector<Diagnostic> diagnostics{};

  /// 是否与"全默认"等价——是则本行**不必存**（稀疏表的关键）。
  [[nodiscard]] auto is_empty() const noexcept -> bool;
  [[nodiscard]] auto operator==(const LineMarkData& other) const -> bool = default;
};

/// 行属性表。
///
/// 存储是**稀疏**的：只有被 `set()` 过的行才占一个 `unordered_map` 条目，
/// 默认行不入表。10 万行文件里差异视图只标几百行——稀疏表因此是必要的
/// （全量表在重写前正是"撤销后填充身份全丢"的隐患来源：它的容量与行数解耦，
/// 一旦行数变化就再也对不上）。
class LineStore {
 public:
  LineStore() = default;

  // ———————————————————————— 读 ————————————————————————

  /// 取某行（1 基）的属性。没有标注返回 `nullptr`（**不要返回默认值的指针**——
  /// 那会让调用方无法区分"未设置"与"设为默认"）。
  [[nodiscard]] auto mark_at(std::size_t line) const -> const LineMarkData*;
  /// 某行（1 基）的显示行号（已按 `kUseRealLineNumber` 解析）。行号 `line` 本身不合法时返回 0。
  [[nodiscard]] auto display_number(std::size_t line) const -> std::size_t;
  /// 是否有任何标注。
  [[nodiscard]] auto empty() const noexcept -> bool { return marks_.empty(); }
  /// 被标注的行数。
  [[nodiscard]] auto size() const noexcept -> std::size_t { return marks_.size(); }

  // ———————————————————————— 写 ————————————————————————

  /// 设置某行（1 基）属性。`data.is_empty()` 时等价于 `clear(line)`。
  void set(std::size_t line, LineMarkData data);
  /// 清除某行标注。
  void clear(std::size_t line);
  void clear_all();

  // ———————————————————————— 平移（唯一入口） ————————————————————————

  /// 按一次文本变更平移全部行属性。
  ///
  /// **`TextView::on_change` 会自动调用它**——宿主要做的只是"设置内容"，
  /// 不需要在每次文本变化后重推整张表（重写前 `DiffView::push_to_editors`
  /// 每次重推的做法正是多起失同步的温床）。
  ///
  /// 语义：
  /// * 变更区间内被覆盖的行标注：**丢弃**（那些内容已经不存在了）；
  /// * 变更区间之后的行：整体平移 `(new_line_count - old_line_count)`；
  /// * 变更所在行的**前半段标注保留**（`[0, 列)` 里的区间不涉及被改的字符）。
  void apply_change(const TextView::Change& change);

  /// 不变量检查（测试用）：所有 key 都满足 `1 <= line <= line_count`。
  ///
  /// 返回第一条违规描述；空串 = 通过。
  [[nodiscard]] auto find_invariant_violation(std::size_t line_count) const -> std::string;

  /// 遍历所有被标注的行（升序副本；调用方少量使用，别在大循环里调）。
  [[nodiscard]] auto lines() const -> std::vector<std::size_t>;

 private:
  /// key = 行号（1 基）。
  std::unordered_map<std::size_t, LineMarkData> marks_{};
};

}  // namespace st::ui
