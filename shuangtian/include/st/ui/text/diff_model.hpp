#pragma once

/// **配对模型（`DiffModel`）**——「两侧的行怎么对应」的**唯一权威**。
///
/// ## 为什么要有这一层（2026-12-17 重写的核心）
///
/// 重写前的差异视图在**显示层推断配对**：`build_rows` 把 hunk 交错成左右栏、
/// 再用 `real[]` / `marks` / `numbers` 三份副本描述「这一格是填充还是内容」。
/// 结果是一轮实测里出现的八个缺陷互相掩护——每修好一个，另一个就冒出来。
///
/// IntelliJ IDEA 的做法不是这样（`platform/util/diff/src/com/intellij/diff/
/// comparison/iterables/FairDiffIterable.kt`）：
///
/// ```kotlin
/// /**
///  * If range [a, b) is equal to [a', b'), than element(a + i) is equal to
///  * element(a' + i) for all i.
///  * Therefore, .unchanged ranges are guaranteed to have getRangeDelta equal to 0.
///  */
/// interface FairDiffIterable : DiffIterable
/// ```
///
/// **配对是 diff 算法层的产物，`unchanged` 区间的 delta 恒为 0。**
/// 显示层只需照抄，不需要推断。本层就是这句话的实现：
///
/// * `changes()`   —— 改动块，每块是 `Range{start1,end1,start2,end2}`（半开区间）；
/// * `unchanged()` —— 未改动块，**每一块的两侧长度相等**（这条由 `verify()` 守门）；
/// * 两者互补且覆盖两侧全部行。
///
/// ## 与 `text::diff_hunks` 的关系
///
/// 本层**不重新实现 LCS**：它建立在 `text::FileDiff`（已有 LCS + 行内配对）之上，
/// 只做一件事——把「hunk 列表」规范化成「互补的 changes/unchanged 区间」。
/// 因此既有算法与测试全部继续有效，而显示层拿到了它真正需要的那个结构。
///
/// ## 行号口径（与 `TextView` 一致，1 起对外）
///
/// 本层内部区间是 **0 基半开**（`[start, end)`），与 `FairDiffIterable` 的
/// `Range` 语义一致；对外提供的 `display_number_*` 等辅助按 1 起返回。
/// 这样「区间运算」与「显示行号」各用各的坐标系，不会混。

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace st::ui {

/// 一侧选择的枚举（差异视图大量使用）。
enum class Side : std::uint8_t {
  Left = 0,
  Right = 1,
  Base = 2,   ///< 三方合并的公共祖先（两栏视图不用）
};

/// 一行的改动类别（渲染用）。
enum class LineChangeKind : std::uint8_t {
  Context = 0,  ///< 未改动
  Added,        ///< 本侧新增
  Removed,      ///< 对侧删除（本侧不存在，仅用于对侧查询）
  Modified,     ///< 本行参与了改动块（两侧都有但内容不同）
};

/// 一个区间对：左/右各一段**等长**的内容（`unchanged` 时）或一段改动块（`changes` 时）。
///
/// 半开区间 `[start, end)`，**0 基**。
struct DiffRange {
  std::size_t start1{0};
  std::size_t end1{0};
  std::size_t start2{0};
  std::size_t end2{0};

  [[nodiscard]] auto length1() const noexcept -> std::size_t { return end1 - start1; }
  [[nodiscard]] auto length2() const noexcept -> std::size_t { return end2 - start2; }
  /// 两侧长度差（`unchanged` 区间恒为 0）。
  [[nodiscard]] auto delta() const noexcept -> std::ptrdiff_t {
    return static_cast<std::ptrdiff_t>(length2()) - static_cast<std::ptrdiff_t>(length1());
  }
  [[nodiscard]] auto is_empty() const noexcept -> bool {
    return start1 == end1 && start2 == end2;
  }
  [[nodiscard]] auto operator==(const DiffRange& other) const -> bool = default;
};

/// 两侧文本的配对模型。
class DiffModel {
 public:
  DiffModel() = default;

  // ———————————————————————— 构造 ————————————————————————

  /// 从两段文本计算配对。
  ///
  /// 内部用 `text::diff_hunks`（LCS）求改动，再补出 `unchanged` 区间。
  /// **空文本按 1 个空行处理**（与 `TextView` 同口径）——这条一致性正是
  /// 重写前「空文本两侧行数对不上」的修复点。
  [[nodiscard]] static auto compute(std::string_view old_text, std::string_view new_text)
      -> DiffModel;

  /// 从已知的 hunk 列表构造（测试与"已有 FileDiff"的场景用）。
  /// `old_lines` / `new_lines` 是两侧行数（1 起口径的行数，即 `line_count()`）。
  [[nodiscard]] static auto from_hunks(const std::vector<DiffRange>& changes,
                                       std::size_t old_lines, std::size_t new_lines)
      -> DiffModel;

  // ———————————————————————— 读 ————————————————————————

  [[nodiscard]] auto changes() const noexcept -> const std::vector<DiffRange>& { return changes_; }
  [[nodiscard]] auto unchanged() const noexcept -> const std::vector<DiffRange>& {
    return unchanged_;
  }
  [[nodiscard]] auto old_line_count() const noexcept -> std::size_t { return old_lines_; }
  [[nodiscard]] auto new_line_count() const noexcept -> std::size_t { return new_lines_; }
  /// 两侧行数是否相同（不同则存在纯增/纯删块）。
  [[nodiscard]] auto same_line_count() const noexcept -> bool {
    return old_lines_ == new_lines_;
  }
  /// 有没有任何改动。
  [[nodiscard]] auto empty() const noexcept -> bool { return changes_.empty(); }

  // ———————————————————————— 对齐换算 ————————————————————————

  /// 一侧的某行（**0 基**）落在哪个对齐块里（用于滚动同步与行号映射）。
  ///
  /// 语义与 IDEA `BaseSyncScrollable.getRange()` 一致：
  /// 返回一个「相似块」的左右边界对，调用方再用 `transfer_line()` 做线性插值。
  /// 行号超界时返回末尾哨兵（`start1 == end1 == old_lines`）。
  [[nodiscard]] auto range_of(Side side, std::size_t line) const -> DiffRange;

  /// 把 `line` 从 `from` 侧换算到另一侧（滚动同步用）。
  ///
  /// 逐字照搬 IDEA `BaseSyncScrollable.transferLine()`：
  /// 块首/块尾精确对应；块后按偏移平移；块内线性映射并夹到块尾。
  [[nodiscard]] auto transfer_line(Side from, std::size_t line) const -> std::size_t;

  /// 某行（0 基）在差异视图里的标记（左栏看"删了"，右栏看"加了"）。
  [[nodiscard]] auto kind_of(Side side, std::size_t line) const -> LineChangeKind;

  /// 该行（0 基）在**对侧**对应的行号（1 起）；对侧不存在返回 0。
  ///
  /// 用于差异视图的行号显示：右栏某一行在左栏没有对应行时显示为空
  /// （正是 IDEA `DiffLineNumberConverter` 做的事）。
  [[nodiscard]] auto counterpart_line(Side side, std::size_t line) const -> std::size_t;

  // ———————————————————————— 自检 ————————————————————————

  /// 校验不变式，返回第一条违规描述；空串 = 通过。
  ///
  /// 检查项（都是"配对模型必须成立"的硬条件）：
  /// 1. `unchanged` 每块两侧**等长**（delta == 0）；
  /// 2. `changes` 与 `unchanged` 不重叠、并按行号严格升序；
  /// 3. 两者拼接后**完全覆盖**两侧全部行（无空洞）；
  /// 4. 每块 `start <= end`。
  [[nodiscard]] auto verify() const -> std::string;

 private:
  std::vector<DiffRange> changes_{};
  std::vector<DiffRange> unchanged_{};
  std::size_t old_lines_{1};
  std::size_t new_lines_{1};

  void rebuild_unchanged();
};

}  // namespace st::ui
