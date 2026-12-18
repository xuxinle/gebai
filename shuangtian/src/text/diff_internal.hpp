#pragma once

/// `st::text` 的**内部**共享件（`src/text/` 下多个实现文件共用，不进公开头）。
///
/// 建它的理由：`LcsOp`/`lcs_backtrack` 原先是 `diff.cpp` 匿名 namespace 里的私货，
/// 而 `merge.cpp`（三方合并）要的是**同一套**行级比较——各写一份必然分家，
/// 而分家的表现是「diff 说这行没改、merge 说改了」这类无法解释的矛盾。

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace st::text::detail {

/// 差异操作（LCS 回溯的产物）。
enum class LcsOp : std::uint8_t { Equal, Delete, Insert };

struct LcsOpItem {
  LcsOp op{LcsOp::Equal};
  std::size_t old_index{0};
  std::size_t new_index{0};
};

/// LCS 回溯：把两段序列变成「相等 / 删除 / 插入」的操作序列。
///
/// 贪心策略（相等则取、否则取 LCS 值大的那一侧）保证结果**稳定且确定**：
/// 同一对输入永远给同一份差异，不随容器实现或遍历顺序变化——
/// 这是「并列视图与导出的补丁必须一致」的前提，也是三方合并可信的前提。
[[nodiscard]] inline auto lcs_backtrack(const std::vector<std::string_view>& old_side,
                                        const std::vector<std::string_view>& new_side)
    -> std::vector<LcsOpItem> {
  const std::size_t n = old_side.size();
  const std::size_t m = new_side.size();
  std::vector<LcsOpItem> ops;
  ops.reserve(n + m);
  const std::size_t cols = m + 1;
  std::vector<std::uint32_t> dp((n + 1) * cols, 0);
  const auto cell = [&dp, cols](std::size_t i, std::size_t j) -> std::uint32_t& {
    return dp[i * cols + j];
  };
  for (std::size_t i = n; i-- > 0;) {
    for (std::size_t j = m; j-- > 0;) {
      if (old_side[i] == new_side[j]) {
        cell(i, j) = cell(i + 1, j + 1) + 1;
      } else {
        cell(i, j) = std::max(cell(i + 1, j), cell(i, j + 1));
      }
    }
  }
  std::size_t i = 0;
  std::size_t j = 0;
  while (i < n && j < m) {
    if (old_side[i] == new_side[j]) {
      ops.push_back(LcsOpItem{.op = LcsOp::Equal, .old_index = i, .new_index = j});
      ++i;
      ++j;
    } else if (cell(i + 1, j) >= cell(i, j + 1)) {
      ops.push_back(LcsOpItem{.op = LcsOp::Delete, .old_index = i, .new_index = j});
      ++i;
    } else {
      ops.push_back(LcsOpItem{.op = LcsOp::Insert, .old_index = i, .new_index = j});
      ++j;
    }
  }
  while (i < n) ops.push_back(LcsOpItem{.op = LcsOp::Delete, .old_index = i++, .new_index = j});
  while (j < m) ops.push_back(LcsOpItem{.op = LcsOp::Insert, .old_index = i, .new_index = j++});
  return ops;
}

/// 两侧**都唯一**的行配对，按"在另一侧出现的顺序"求最长递增子序列。
///
/// 返回：`(old_index, new_index)` 的匹配对，按 `old_index` 升序、`new_index` 也升序。
/// 空 = 没有可用的唯一锚点。
///
/// 照 IDEA `UniqueLCS.execute()`：
/// - 第一遍在 old 侧建表：某值出现第二次就标记为"非唯一"（`-1`）；
/// - 第二遍扫 new 侧：只在"old 侧唯一"的值上建配对；某值在 new 侧出现第二次
///   也标记为非唯一并撤销配对；
/// - 最后对配对求 LIS（按 old 序扫、按 new 位置做二分），保证**单调**（不交叉）。
[[nodiscard]] inline auto unique_anchors(const std::vector<std::string_view>& old_side,
                                         const std::vector<std::string_view>& new_side,
                                         std::size_t old_begin, std::size_t old_count,
                                         std::size_t new_begin, std::size_t new_count)
    -> std::vector<std::pair<std::size_t, std::size_t>> {
  // 值 → old 侧首次出现的位置；-1 = 在 old 侧出现多次（不唯一）
  std::unordered_map<std::string_view, std::ptrdiff_t> index_in_old;
  index_in_old.reserve(old_count * 2);
  for (std::size_t i = 0; i < old_count; ++i) {
    const std::string_view line = old_side[old_begin + i];
    const auto found = index_in_old.find(line);
    if (found == index_in_old.end()) {
      index_in_old.emplace(line, static_cast<std::ptrdiff_t>(i));
    } else {
      found->second = -1;   // 出现第二次：本区间内不唯一
    }
  }

  // old 位置 → new 位置（0 = 未配对，用 +1 存储避开 0 值歧义）
  std::vector<std::size_t> match(old_count, 0);
  for (std::size_t j = 0; j < new_count; ++j) {
    const std::string_view line = new_side[new_begin + j];
    const auto found = index_in_old.find(line);
    if (found == index_in_old.end() || found->second < 0) {
      continue;
    }
    const auto old_pos = static_cast<std::size_t>(found->second);
    if (match[old_pos] == 0) {
      match[old_pos] = j + 1;   // 首次配对
    } else {
      // 该值在 new 侧也出现多次 ⇒ 同样不唯一，撤销配对
      match[old_pos] = 0;
      found->second = -1;
    }
  }

  // 对配对求最长递增子序列（按 new 位置单调）
  // `sequence[len]` = 长度为 len+1 的递增序列的**最小末元素**（new 位置 +1）
  std::vector<std::size_t> sequence;
  std::vector<std::size_t> last_old;      // 每档对应的 old 位置
  constexpr std::size_t kNoPredecessor = static_cast<std::size_t>(-1);
  std::vector<std::size_t> predecessor(old_count, kNoPredecessor);
  sequence.reserve(old_count);
  last_old.reserve(old_count);
  for (std::size_t i = 0; i < old_count; ++i) {
    if (match[i] == 0) {
      continue;
    }
    // 二分：找第一个 >= match[i] 的档位
    // 显式 `std::size_t`：`iterator - iterator` 推导出的是有符号 `ptrdiff_t`，
    // 与 `sequence.size()`（无符号）比较会被 -Werror=sign-compare 拦下。
    const auto slot = static_cast<std::size_t>(
        std::lower_bound(sequence.begin(), sequence.end(), match[i]) - sequence.begin());
    if (slot == sequence.size()) {
      sequence.push_back(match[i]);
      last_old.push_back(i);
    } else {
      sequence[slot] = match[i];
      last_old[slot] = i;
    }
    predecessor[i] = slot == 0 ? kNoPredecessor : last_old[slot - 1];
  }
  if (sequence.empty()) {
    return {};
  }
  // 回溯出配对链
  std::vector<std::pair<std::size_t, std::size_t>> anchors;
  anchors.reserve(sequence.size());
  // `predecessor` 用 `SIZE_MAX` 表示"无前驱"；循环变量显式用 `std::size_t`，
  // 与哨兵同类型比较（混用 signed/unsigned 会被 -Werror=sign-compare 拦下）。
  std::size_t cursor = last_old.back();
  while (cursor != kNoPredecessor) {
    anchors.emplace_back(cursor, match[cursor] - 1);
    cursor = predecessor[cursor];
  }
  std::reverse(anchors.begin(), anchors.end());
  return anchors;
}


/// Patience 分治 LCS：把两个区间变成操作序列（与 `lcs_backtrack` 同输出格式）。
///
/// 照 IDEA `PatienceIntLCS.execute()` 的递归结构：
///   ① 前向/后向匹配（剪掉区间内的公共前后缀）；
///   ② 找唯一锚点，有锚点就**按锚点切段递归**（这是"不建矩阵"的关键）；
///   ③ 没锚点 ⇒ 区间小就 `lcs_backtrack`，还大就整段当替换（递归深度/规模双保险）。
///
/// `depth` 是递归保护：锚点切分理论上收敛很快，但极端输入（交错重复行）
/// 可能切不出有效进展——超过上限就退回整段替换，宁可粗也不无限递归。
[[nodiscard]] inline auto patience_backtrack(const std::vector<std::string_view>& old_side,
                                             const std::vector<std::string_view>& new_side,
                                             std::size_t old_begin, std::size_t old_count,
                                             std::size_t new_begin, std::size_t new_count,
                                             int depth = 0) -> std::vector<LcsOpItem> {
  std::vector<LcsOpItem> ops;
  constexpr int kMaxDepth = 64;

  // ① 前向匹配
  std::size_t prefix = 0;
  while (prefix < std::min(old_count, new_count) &&
         old_side[old_begin + prefix] == new_side[new_begin + prefix]) {
    ops.push_back(LcsOpItem{.op = LcsOp::Equal,
                            .old_index = old_begin + prefix,
                            .new_index = new_begin + prefix});
    ++prefix;
  }
  old_begin += prefix;
  new_begin += prefix;
  old_count -= prefix;
  new_count -= prefix;

  // ①b 后向匹配（先记下来，最后追加，因为操作序列要按顺序产出）
  std::size_t suffix = 0;
  while (suffix < std::min(old_count, new_count) &&
         old_side[old_begin + old_count - 1 - suffix] == new_side[new_begin + new_count - 1 - suffix]) {
    ++suffix;
  }
  old_count -= suffix;
  new_count -= suffix;

  // ② 一侧已空：剩下的全是增/删
  if (old_count == 0 || new_count == 0) {
    for (std::size_t i = 0; i < old_count; ++i) {
      ops.push_back(LcsOpItem{.op = LcsOp::Delete, .old_index = old_begin + i, .new_index = new_begin});
    }
    for (std::size_t j = 0; j < new_count; ++j) {
      ops.push_back(LcsOpItem{.op = LcsOp::Insert, .old_index = old_begin + old_count,
                              .new_index = new_begin + j});
    }
  } else if (const auto anchors = unique_anchors(old_side, new_side, old_begin, old_count,
                                                 new_begin, new_count);
             !anchors.empty() && depth < kMaxDepth) {
    // ③ 按锚点切段递归（锚点本身也产出 Equal）
    std::size_t prev_old = 0;
    std::size_t prev_new = 0;
    for (const auto& [anchor_old, anchor_new] : anchors) {
      if (anchor_old > prev_old || anchor_new > prev_new) {
        auto part = patience_backtrack(old_side, new_side, old_begin + prev_old,
                                       anchor_old - prev_old, new_begin + prev_new,
                                       anchor_new - prev_new, depth + 1);
        ops.insert(ops.end(), part.begin(), part.end());
      }
      ops.push_back(LcsOpItem{.op = LcsOp::Equal, .old_index = old_begin + anchor_old,
                              .new_index = new_begin + anchor_new});
      prev_old = anchor_old + 1;
      prev_new = anchor_new + 1;
    }
    if (prev_old < old_count || prev_new < new_count) {
      auto part = patience_backtrack(old_side, new_side, old_begin + prev_old,
                                     old_count - prev_old, new_begin + prev_new,
                                     new_count - prev_new, depth + 1);
      ops.insert(ops.end(), part.begin(), part.end());
    }
  } else if ((old_count + 1) * (new_count + 1) <= kMaxLcsCells) {
    // ④ 无锚点但规模可算：精确 LCS（拼出完整 vector<string_view> 视图）
    std::vector<std::string_view> old_part(old_side.begin() + static_cast<std::ptrdiff_t>(old_begin),
                                           old_side.begin() + static_cast<std::ptrdiff_t>(old_begin + old_count));
    std::vector<std::string_view> new_part(new_side.begin() + static_cast<std::ptrdiff_t>(new_begin),
                                           new_side.begin() + static_cast<std::ptrdiff_t>(new_begin + new_count));
    for (const auto& item : lcs_backtrack(old_part, new_part)) {
      ops.push_back(LcsOpItem{.op = item.op,
                              .old_index = item.old_index + old_begin,
                              .new_index = item.new_index + new_begin});
    }
  } else {
    // ⑤ 无锚点且规模太大：整段当替换（如实反映"这块没有可靠匹配"）
    for (std::size_t i = 0; i < old_count; ++i) {
      ops.push_back(LcsOpItem{.op = LcsOp::Delete, .old_index = old_begin + i, .new_index = new_begin});
    }
    for (std::size_t j = 0; j < new_count; ++j) {
      ops.push_back(LcsOpItem{.op = LcsOp::Insert, .old_index = old_begin + old_count,
                              .new_index = new_begin + j});
    }
  }

  // 追加后向匹配
  for (std::size_t k = 0; k < suffix; ++k) {
    ops.push_back(LcsOpItem{.op = LcsOp::Equal,
                            .old_index = old_begin + old_count + k,
                            .new_index = new_begin + new_count + k});
  }
  return ops;
}

/// 两段文本的行数乘积上限（超过就不再求 LCS）。
///
/// 与 `diff.cpp` 同口径：**不做静默截断**——退化成"整段替换/整文件冲突"是如实反映
/// "这两份差得太远"，而截断会显示出一个「看起来正常但少了几行」的假结果。
///
/// ⚠ 4M 格看似很大，但它是**行数乘积**：2000 行的文件（一个中等规模的 `.cpp`/`.hpp`）
/// 两边相乘就是 4.004M，**恰好越过上限**——于是“只改了 3 行”被报成“整篇重写”
/// （实测：gbcode 点开 page.hpp 差异，左栏全红、右栏全绿）。
///
/// 所以判定规模时**必须先剪掉公共前后缀**（见 `common_span`）：两个相近的文件
/// 剪完通常只剩几十行，那才是“真正需要 LCS 的那块”。
inline constexpr std::size_t kMaxLcsCells = 4'000'000;

/// 两段行序列的**公共前缀 / 后缀**长度。
///
/// 为何它是差异算法的第一道工序（而不只是优化）：
/// - **正确性**：不剪就按整份规模判上限，大文件一律退化为“整篇替换”
///   （上面 `kMaxLcsCells` 的注释记了实测代价）；
/// - **性能**：`lcs_backtrack` 的 DP 表是 (n+1)×(m+1) 个 `uint32`，
///   4M 格 ≈ 16MB 分配 + 逐格填充——剪完只剩真正的变更块，通常小两个数量级。
///
/// 剪枝不改变结果：公共前后缀里的行**必然**在 LCS 里（它们一一相等且顺序一致），
/// 所以剪掉它们与“整份求 LCS 再过滤”等价。
struct CommonSpan {
  std::size_t prefix{0};   ///< 开头多少行相同
  std::size_t suffix{0};   ///< 末尾多少行相同（与前缀不重叠）
};

[[nodiscard]] inline auto common_span(const std::vector<std::string_view>& old_side,
                                      const std::vector<std::string_view>& new_side)
    -> CommonSpan {
  const std::size_t limit = std::min(old_side.size(), new_side.size());
  CommonSpan span;
  while (span.prefix < limit && old_side[span.prefix] == new_side[span.prefix]) ++span.prefix;
  // 后缀：从尾巴往中间比，**不与前缀重叠**（否则“全相同”会被算两遍）。
  while (span.prefix + span.suffix < limit &&
         old_side[old_side.size() - 1 - span.suffix] == new_side[new_side.size() - 1 - span.suffix]) {
    ++span.suffix;
  }
  return span;
}

// ———————————————————————— Patience 分治 LCS ————————————————————————
//
// ## 为什么要 Patience（照 IDEA `PatienceIntLCS` + `UniqueLCS` 实现）
//
// 纯 DP 的 `lcs_backtrack` 是 O(n×m)：6900 行的文件两侧就要 2095 万格，
// 超过 `kMaxLcsCells` 后只能降级成"整块替换"——用户看到的是一整片红绿，
// 而实际只差几处（实测：两份 525KB 日志、中间差 4 处，显示 4567 红 + 4586 绿）。
//
// Patience 的思路完全不同，**不建全矩阵**：
//   ① 找两侧**都唯一**的行（在各自区间里只出现一次）；
//   ② 这些唯一行按"在另一侧出现的顺序"求**最长递增子序列**（LIS）⇒ 确定匹配；
//   ③ 用这些匹配当**锚点**，把问题切成若干小段，**递归**处理每一段；
//   ④ 每段缩小到阈值以内时用 `lcs_backtrack` 精确求，求不动就整段当替换。
//
// 复杂度：`UniqueLCS` 是 O(n+m)，LIS 是 O(k log k)（k = 唯一行数），
// 递归深度 = 锚点总数（通常几十到几百）。几乎是线性的。
//
// ## 为什么它对日志/代码特别准
//
// 唯一行天然是"有信息量的行"：日志里的时间戳、代码里的函数签名/常量定义。
// 重复行（空行、`}`、`import`）不参与锚定，正好避开它们造成的错位——
// 这也正是 IDEA 把 Patience 作为大文件默认路径的原因（`DiffConfig.USE_PATIENCE_ALG`）。

}  // namespace st::text::detail
