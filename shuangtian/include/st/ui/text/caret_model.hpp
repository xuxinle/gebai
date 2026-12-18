#pragma once

/// **多光标模型（`CaretModel`）**——「一份文档里有哪些光标」的**唯一权威**。
///
/// ## 为什么要有这一层
///
/// 单光标时"光标在哪"就是两个整数（`cursor_` / `anchor_`）。多光标把这个事实
/// 变成**一组**元素，而一组元素立刻带来四个必须一次性想清楚的问题（每一个漏了
/// 都会表现为"某个光标发疯"）：
///
/// 1. **顺序**：编辑必须**从后往前**做，否则前面的插入会把后面光标的偏移顶掉；
/// 2. **合并**：两个光标选中重叠区间时不能各自保留（会重复插入/重复删除）；
/// 3. **主光标**：选区被合并时"谁是主"不能丢（回车后的缩进按它算、滚动跟着它）；
/// 4. **一处不许有多个光标**：同一偏移上的两个光标等于插入两次。
///
/// IntelliJ IDEA 把这四件事收在 `CaretModelImpl` 里
/// （`platform/platform-impl/src/com/intellij/openapi/editor/impl/CaretModelImpl.java`）：
///
/// | 机制 | IDEA 的做法 |
/// |---|---|
/// | 顺序 | `runForEachCaret(action, reverseOrder)`，批量编辑传 `reverseOrder=true` |
/// | 合并 | `mergeOverlappingCaretsAndSelections()`：按位置排序后合并**相邻重叠**的选区 |
/// | 主光标 | `primaryCaret` 字段；合并时若主光标被删，角色转给被保留的那个 |
/// | 排序 | `CARET_POSITION_COMPARATOR`——所有遍历与查询都走排序后的视图 |
///
/// 本层实现同样四条。**故意不做的**：IDEA 的"列选择模式（矩形选区）"与
/// "虚拟空间可越界光标"——前者是独立特性，后者依赖视觉行坐标越界，两者都不属于
/// 多光标本身的语义，接进来会把这套模型搅浑。

#include <cstddef>
#include <functional>
#include <string_view>
#include <vector>

namespace st::ui {

/// 一个光标：位置 + 选区锚点。
///
/// `caret` 是光标所在的**字节偏移**，`anchor` 是选区的另一端。
/// `anchor == caret` = 无选区（裸光标）。
struct CaretState {
  std::size_t caret{0};
  std::size_t anchor{0};

  /// 选区起点（`min(caret, anchor)`）。
  [[nodiscard]] auto selection_begin() const noexcept -> std::size_t {
    return caret < anchor ? caret : anchor;
  }
  /// 选区终点（`max(caret, anchor)`）。
  [[nodiscard]] auto selection_end() const noexcept -> std::size_t {
    return caret < anchor ? anchor : caret;
  }
  [[nodiscard]] auto has_selection() const noexcept -> bool { return caret != anchor; }
  /// 选区长度。
  [[nodiscard]] auto selection_length() const noexcept -> std::size_t {
    return selection_end() - selection_begin();
  }

  [[nodiscard]] auto operator==(const CaretState& other) const -> bool = default;
};

/// 一组光标。
///
/// **不变量**（每次变更后由 `normalize()` 维持，`verify()` 可断言）：
/// 1. 至少有一个光标（永远）；
/// 2. 按 `caret` 升序排列；
/// 3. 任意两个光标的选区**互不重叠**（可以相邻）；
/// 4. 任意两个光标的 `caret` 位置**互不相同**；
/// 5. `primary` 指向其中一个光标的副本（`index_of_primary()` 始终有效）。
class CaretModel {
 public:
  /// 最多允许的光标数（防"全选同类词"在大文件上炸掉）。
  ///
  /// IDEA 用 `EditorSettings.getMaxCaretCount()`，默认 1000。这里取同一个数量级：
  /// 再多的话"从后往前逐个插入"的单帧代价就会掉帧，而用户也很难感知到。
  static constexpr std::size_t kMaxCarets = 1000;

  CaretModel();
  explicit CaretModel(std::size_t single_offset);

  // ———————————————————————— 读 ————————————————————————

  [[nodiscard]] auto size() const noexcept -> std::size_t { return carets_.size(); }
  [[nodiscard]] auto has_multiple() const noexcept -> bool { return carets_.size() > 1; }
  /// 全部光标（**按 `caret` 升序**）。
  [[nodiscard]] auto all() const noexcept -> const std::vector<CaretState>& { return carets_; }
  /// 第 `index` 个光标（升序）。越界返回 `CaretState{}`。
  [[nodiscard]] auto caret_at(std::size_t index) const -> CaretState;
  /// 主光标。
  [[nodiscard]] auto primary() const -> CaretState;
  /// 主光标在 `all()` 里的下标。
  [[nodiscard]] auto primary_index() const noexcept -> std::size_t { return primary_; }
  /// 只改主光标的**光标位置**（`anchor` 不动）。
  ///
  /// 为何不提供可写的 `primary()` 引用：光标一次变动可能是"位置与锚点同时改"，
  /// 而中途的分步写入会让集合瞬时处在不合法状态（主光标跑到别的光标之后）。
  /// 统一走 `set_primary`，内部会重排与归一化。
  void set_primary_caret_offset(std::size_t offset) {
    auto current = primary();
    current.caret = offset;
    set_primary(current);
  }
  void set_primary_anchor(std::size_t offset) {
    auto current = primary();
    current.anchor = offset;
    set_primary(current);
  }
  void set_primary_bare(std::size_t offset) { set_primary(CaretState{offset, offset}); }

  // ———————————————————————— 写 ————————————————————————

  /// 加一个光标。返回是否真的加进去了（已存在同位置 / 已达上限 → false）。
  ///
  /// `make_primary` = 新的成为主光标（IDEA 的 `addCaret(pos, makePrimary)`）。
  auto add(CaretState caret, bool make_primary = true) -> bool;
  /// 移除一个光标。只剩一个时拒绝（至少保留一个）。
  auto remove(std::size_t index) -> bool;
  /// 移除除主光标外的全部。
  void remove_secondary();
  /// 重置为单个光标。
  void reset(std::size_t offset);
  void reset(CaretState caret);

  /// 直接设定主光标的 `caret` / `anchor`（单光标语义的入口）。
  void set_primary(CaretState caret);

  /// 替换全部光标（如"全选同类词"的结果、切标签后恢复）。
  /// 空列表视为"重置到偏移 0"（至少一个的不变量）。
  void set_all(std::vector<CaretState> carets, std::size_t primary_index = 0);

  /// 归一化：排序、去重、合并相邻重叠的选区、修正主光标下标。
  /// **每次批量变更后自动调用**（`add` / `set_all` / `remove` 内部已调）。
  void normalize();

  /// 文本变更后**平移全部光标**（见 `apply_change` 的语义）。
  ///
  /// 典型场景：某个光标处插入文本后，它后面的其他光标要跟着挪。
  /// 多重编辑走的是 `edit_offsets()`（从后往前一次算完），这里用于
  /// "单点编辑但存在多光标"的情形（如鼠标点击后打字）。
  void apply_change(std::size_t offset, std::size_t removed, std::size_t inserted,
                    std::size_t text_size);

  /// 计算一次"对所有光标执行替换"所需的编辑序列（**从后往前**）。
  ///
  /// 返回 `{offset, length, replacement}` 列表，已按 offset **降序**排列——
  /// 调用方直接顺序执行即可，无需自己排序（排序错了就会把偏移顶掉）。
  ///
  /// `insert` 是插到每个光标处的内容；有选区的光标先用 `insert` 替换其选区。
  struct Edit {
    std::size_t offset{0};
    std::size_t length{0};
    std::size_t caret_after{0};   ///< 编辑后该光标应落在的偏移（**编辑前坐标系下算不出**，
                                  ///<  调用方按 `delta` 自行推导；此字段供断言参考）
  };
  [[nodiscard]] auto edit_offsets(std::string_view text, std::string_view insert) const
      -> std::vector<Edit>;

  /// 编辑后的光标位置（全部重算）。
  ///
  /// 语义：每个光标在自己位置插入 `insert` 后，落在 `offset + insert.size()`。
  /// 用 `edit_offsets` 的降序序列逐个执行后，本函数给出新的光标集合。
  [[nodiscard]] auto offsets_after_insert(std::string_view text, std::string_view insert) const
      -> std::vector<CaretState>;

  // ———————————————————————— 自检 ————————————————————————

  /// 校验不变量，返回第一条违规；空串 = 通过。
  [[nodiscard]] auto verify(std::size_t text_size) const -> std::string;

 private:
  std::vector<CaretState> carets_{};
  std::size_t primary_{0};

  void fix_primary_after_sort();
};

}  // namespace st::ui
