#pragma once

/// @file graph.hpp
/// @brief git 提交图的**泳道与边**：从真实拓扑算出来，且支持**增量喂页**。
///
/// ## 为什么不能解析 `git log --graph` 的字符画
///
/// 图区是**渲染产物，不是数据**：列宽、斜线位置、连接行数量都是 git 内部的
/// 排版决定，没有稳定契约。拿它当数据模型结构性不可靠：
///
/// * **斜线位置不可依赖**。实测：`|\` 的斜线落在**奇数列**，而“按道扫描”
///   只读偶数列，于是跨道边被整条丢掉（症状：合并提交下方一片空白）。
/// * **拓扑被编码成了像素**：要回答“这笔提交有几个父、连到哪一道”，得从
///   字符位置反推；而 git 本来就直说（`%P` / `rev-list --parents`）。
/// * **会多出整行**：为在字符网格里塞下斜边，git 插一整行连接行——列表为它
///   留位就是一个空行。
///
/// ## 泳道分配
///
/// 逐行（子先于父）走，每道记住“正在等哪个提交”：
///
/// 1. 本行提交落在**正等着它的那道**（多道等同一提交时取最左，其余清空——
///    它们汇到这里了）；没有道等它就取最小空闲道；
/// 2. 第一个父提交**继承本道**（同一条时间线）；
/// 3. 其余父（合并的另一侧）放进**最小空闲道**——这就是分叉；
/// 4. 边先以「挂起」形式存在（只知道起点），等目标行出现时才落成
///    `CommitEdge`（那时才知道它的行与道）。
///
/// ## 增量：为什么必须能一页一页喂
///
/// 列表要「滚到底继续刷出」，所以提交是一页一页到的。若每来一页就重算全部，
/// 后面的泳道号可能整体变化（前页已画好的线跳道），而且总成本是 O(页数²)。
/// 因此 `GraphBuilder` 保留**跨页状态**（每道在等谁、挂起边），`append` 只算
/// 新到的那一页；`append` 的累计结果与「一次喂全部」**逐节点逐边相同**
/// （`tests/git_commit_graph_test.cpp` 的 `git_graph_builder_incremental_matches_batch` 钉住）。
///
/// ## 反向边（时间序的代价）
///
/// 排序按提交时间倒序（见 `commit.hpp`），因此**偶尔**会出现「父提交排在子
/// 提交之上」的情形：父的时间比子早，但被别的分支里更新的提交挤到了后面，
/// 实测两个真实仓库 800 条窗口内各有 0.5%/0.9% 的边是「父在上、子在下」。
/// 那种边的 `to_row < from_row`（`GraphEdge` 不再假定 `from < to`），
/// 绘制端必须能画反向曲线，否则会出现「线头悬空」。

#include <cstddef>
#include <functional>
#include <optional>
#include <queue>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "st/git/commit.hpp"

namespace st::git {

/// 一个节点：第 `row` 行在第 `lane` 道。
struct GraphNode {
  std::size_t row{0};    ///< 视觉行号（0 = 最上面；与喂进来的顺序一致）
  std::size_t lane{0};   ///< 泳道（0 起）
  std::size_t parents{0};///< 父提交个数（0 = 根，>1 = 合并）
  std::string hash{};    ///< 提交 hash（与 `Commit` 对齐用）
};

/// 一条边：从（`from_row`, `from_lane`）连到（`to_row`, `to_lane`）。
///
/// ⚠ **不保证 `from_row < to_row`**：时间序下约 1% 的边是反向的
/// （父排在子之上）。绘制端两类都要能画。
struct GraphEdge {
  std::size_t from_row{0};
  std::size_t from_lane{0};
  std::size_t to_row{0};
  std::size_t to_lane{0};
  /// **这条边是不是“分叉出去的侧支”**（2026-11-29）。
  ///
  /// ## 绘制端为什么需要它
  ///
  /// 跨道曲线只有两种语义，而它们的最优拐点位置**相反**：
  ///
  /// | 种类 | 产生处 | 好的拐点 | 理由 |
  /// |---|---|---|---|
  /// | **分叉**（`true`） | 合并提交的第 2+ 个父（`append` 的 ④ 循环） | **早拐**（贴子提交） | 侧支应当立即离开主干道，否则两条线在主干道上并行 |
  /// | **汇合**（`false`） | 某个父被多个子等待（① 循环） | **晚拐**（贴父提交） | 多支在同一行汇集才好读；早拐会在目标道上长距离并行 |
  ///
  /// 这两个信息在分配泳道时**天然就有**（一看就知道这条边是在“分出去”还是
  /// 在“并进来”），而绘制端只看坐标猜不出来：它只知道两端在哪，不知道这条边
  /// 是分叉还是汇合。
  ///
  /// ⚠ 曾试过用“起点道/目标道的拥挤度”去猜（得数条边有几个同源/同目标）
  /// ——**猜不准**：`(1,2)→(4,0)` 起点还有一条出边（看似分叉），实际是汇合边，
  /// 按“拥挤 ⇒ 早拐”处理会让它在目标道上走 3 行、与主干并行。
  bool branch{false};
  /// 方向：`true` = 子在上、父在下（主情形）；`false` = 反向（父在上）。
  [[nodiscard]] auto downward() const noexcept -> bool { return from_row < to_row; }
};

/// 一条**悬空边**：起点在图里、终点（父提交）还没加载到。
///
/// ## 为何需要它
///
/// `--date-order` 严格按提交时间排，于是**拓扑上的父子可能被拉开几百条**：
/// 实测本仓 `8d30ae69`（第 31 条）的第一个父 `09f6f832` 排在第 **427** 条。
/// 在那之前，这条边一直挂在 `pending_of_` 里等——而**图上什么都不画**。
///
/// 用户看到的就是“合并提交只有一条出边，另一条线丢了”。
///
/// 正确表达是：画一根**带箭头的短线**表示“这条分支还在下面”，
/// 并让它可点击（点了就把那一页加载出来）。
struct DanglingEdge {
  /// 起点行（子提交，在图里）。
  std::size_t from_row{0};
  std::size_t from_lane{0};
  /// 本道（端点尚未到达时线走哪一道）。
  std::size_t lane{0};
  /// 目标提交的完整 hash（点击时用它定位/加载）。
  std::string to_hash{};
  /// 是不是分叉边（与 `GraphEdge::branch` 同义，影响拐点方向）。
  bool branch{false};
};

/// 一张泳道图（与喂进来的提交序列**同序同长**的节点表 + 边表）。
struct LaneGraph {
  std::vector<GraphNode> nodes{};
  std::vector<GraphEdge> edges{};
  /// 用到的最大泳道号 + 1（绘制端据此算带宽）。
  std::size_t lane_count{0};

  [[nodiscard]] auto empty() const noexcept -> bool { return nodes.empty(); }
  [[nodiscard]] auto size() const noexcept -> std::size_t { return nodes.size(); }
  /// 第 `row` 行是不是合并点（父数 > 1）。
  [[nodiscard]] auto is_merge(std::size_t row) const noexcept -> bool {
    return row < nodes.size() && nodes[row].parents > 1U;
  }
  /// 清空（重新开始一张图）。
  void clear() noexcept;
};

/// 增量构造器：喂一页提交，得到**截至当前**的完整图。
///
/// 用法：
/// ```cpp
/// st::git::GraphBuilder builder;
/// builder.append(page1.commits);       // 第一页
/// auto graph = builder.graph();        // 或用 nodes()/edges() 只读引用
/// builder.append(page2.commits);       // 续读：只算新增，前页结果不变
/// ```
///
/// 为什么 `append` 吃 `span<const Commit>` 而不是只吃 `(hash, parents)`：
/// 节点要按 hash 与提交列表对齐（筛选后行号重排），只喂拓扑会让调用方
/// 自己维护一份平行列表——而那正是「200 个 40 位字符串拷贝」的来源。
class GraphBuilder {
 public:
  /// 追加一页提交（顺序必须与 `read_commit_page` 一致：`--date-order`）。
  /// 重复 hash 会被**跳过**（分页边界重合时不产生重复节点）。
  void append(std::span<const Commit> commits);

  /// 当前图（只读；与累计喂进来的提交同序同长）。
  [[nodiscard]] auto graph() const noexcept -> const LaneGraph& { return graph_; }
  [[nodiscard]] auto nodes() const noexcept -> const std::vector<GraphNode>& {
    return graph_.nodes;
  }
  [[nodiscard]] auto edges() const noexcept -> const std::vector<GraphEdge>& {
    return graph_.edges;
  }
  /// 已经喂进来的提交数（= `graph().nodes.size()`）。
  [[nodiscard]] auto size() const noexcept -> std::size_t { return graph_.nodes.size(); }

  /// **还没落地的边**（父提交尚未加载）：绘制端据此画「悬空线头」。
  ///
  /// 为何不让调用方自己去 `pending_of_` 里翻：那里的键是**目标 hash**，
  /// 而绘制端要的是“从哪一行、哪一道出发”——两边配合需要一次转换。
  /// 这个函数把它做好（按 `from_row` 升序，绘制端可直接从顶往下画）。
  [[nodiscard]] auto dangling() const -> std::vector<DanglingEdge>;
  /// 收尾的边（父提交还没到——被页边界截断）。返回**被丢弃**的条数。
  ///
  /// 调用方在「已经读到历史尽头」时调它：不丢的话这些挂起边会永远留在
  /// 构造器里（既不画也占内存），而图本身并没有错——它们本来就是
  /// 「另一端不在本次数据里」的边。
  auto drop_dangling() -> std::size_t;
  /// 重置为空图。
  void reset() noexcept;

  /// 清掉「已见 hash」记忆（重新开始一个范围时用；`reset` 已包含）。
  [[nodiscard]] auto seen_count() const noexcept -> std::size_t { return seen_.size(); }

 private:
  /// 一条挂起的边：等 `to_hash` 那一行出现时才落成 `GraphEdge`。
  ///
  /// `lane` 是本道的**名义道号**（分叉时为侧支新分配的道）；
  /// `from_lane` 是起点（子提交）所在的道。两者在落边时分别成为
  /// `to_lane` 与 `from_lane`——而悬空时没有 `to_lane`，就画到 `lane` 上。
  struct PendingEdge {
    std::size_t from_row{0};
    std::size_t from_lane{0};
    std::size_t lane{0};
    /// 这条挂起边是不是**分叉**（合并提交的第 2+ 个父）。
    ///
    /// ⚠ 不能“落边时统一当汇合”：分叉的边也是先挂起、等父到了才落地的，
    /// 光看“它是从 `pending_of_` 里出来的”分不出两者——实测代价：第一版就是
    /// 这样，结果七条边全被标成汇合，绘制端一律晚拐，分叉处的侧支就贴着
    /// 主干走了一大段（用户圈出来的第 2 处）。
    bool branch{false};
  };  /// 释放一条道（`lane_heads[lane]` 置空、从等待表摘掉、入空闲堆）。
  void release_lane(std::size_t lane);
  /// 让 `lane` 等 `hash`（登记到等待表）。
  void wait_on(std::size_t lane, const std::string& hash);
  /// 取最小空闲道（必要时新开一道）。
  auto acquire_lane() -> std::size_t;
  /// 重算 `lane_count`（只看节点与边）。
  void recompute_lane_count();

  LaneGraph graph_{};
  /// 每一道在等哪个提交（`nullopt` = 空闲）。**跨页保留**。
  std::vector<std::optional<std::string>> lane_heads_{};
  /// 与 `lane_heads_` 平行的“空闲”标记（防双重释放）。
  std::vector<bool> lane_free_{};
  /// `hash → 挂起边列表`。
  std::unordered_map<std::string, std::vector<PendingEdge>> pending_of_{};
  /// `hash → 正在等它的道`（分叉后可能多道等同一点）。
  std::unordered_map<std::string, std::vector<std::size_t>> lanes_waiting_hash_{};
  /// 已喂进来的 hash（去重；分页边界重合时防重复节点）。
  std::unordered_map<std::string, std::size_t> seen_{};
  /// 空闲道（**最小堆**）。跨页保留：上一页释放的道这一页优先复用，
  /// 于是续读时泳道不会整体右移。
  std::priority_queue<std::size_t, std::vector<std::size_t>, std::greater<>> free_lanes_{};
};

/// 一次性构造（等价于「新建 builder + append 全部」）。测试与不需要增量的
/// 调用方用它，省掉一个临时对象。
[[nodiscard]] auto build_lane_graph(std::span<const Commit> commits) -> LaneGraph;

}  // namespace st::git
