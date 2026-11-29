/// git 提交图：泳道分配与边（支持增量喂页）。
///
/// 结构与取舍见 `st/git/graph.hpp` 的头注释；排序与分页口径见 `st/git/commit.hpp`。

#include "st/git/graph.hpp"

#include <algorithm>
#include <functional>
#include <optional>
#include <queue>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace st::git {

void LaneGraph::clear() noexcept {
  nodes.clear();
  edges.clear();
  lane_count = 0;
}

auto GraphBuilder::acquire_lane() -> std::size_t {
  // 空闲道用**最小堆**：语义是“最小的空闲道”，而堆顶天然就是最小。
  // 线性扫 `lane_free_` 会在道数多时退化成 O(L)/次。
  if (free_lanes_.empty()) {
    lane_heads_.emplace_back(std::nullopt);
    lane_free_.push_back(false);
    return lane_heads_.size() - 1U;
  }
  const std::size_t lane = free_lanes_.top();
  free_lanes_.pop();
  lane_free_[lane] = false;
  return lane;
}

void GraphBuilder::wait_on(std::size_t lane, const std::string& hash) {
  lane_heads_[lane] = hash;
  lane_free_[lane] = false;
  lanes_waiting_hash_[hash].push_back(lane);
}

void GraphBuilder::release_lane(std::size_t lane) {
  if (lane >= lane_free_.size() || lane_free_[lane]) return;   // 已空闲：不重复入堆
  if (lane_heads_[lane].has_value()) {
    // 从等待表里摘掉本道（它不再等那个 hash 了）。
    if (const auto found = lanes_waiting_hash_.find(*lane_heads_[lane]);
        found != lanes_waiting_hash_.end()) {
      auto& lanes = found->second;
      const auto at = std::find(lanes.begin(), lanes.end(), lane);
      if (at != lanes.end()) lanes.erase(at);
      if (lanes.empty()) lanes_waiting_hash_.erase(found);
    }
  }
  lane_heads_[lane] = std::nullopt;
  lane_free_[lane] = true;
  free_lanes_.push(lane);
}

void GraphBuilder::recompute_lane_count() {
  // 只看**实际用到**的道（节点与边）：曾经分配过但没有节点/边的道不算，
  // 否则带宽会虚胖（绘图层按 `lane_count` 算列宽），而屏幕上根本看不到。
  std::size_t used = 0;
  for (const GraphNode& node : graph_.nodes) used = std::max(used, node.lane + 1U);
  for (const GraphEdge& edge : graph_.edges) {
    used = std::max({used, edge.from_lane + 1U, edge.to_lane + 1U});
  }
  graph_.lane_count = used;
}

void GraphBuilder::append(std::span<const Commit> commits) {
  if (commits.empty()) return;
  graph_.nodes.reserve(graph_.nodes.size() + commits.size());
  graph_.edges.reserve(graph_.edges.size() + commits.size() + commits.size() / 4U);

  for (const Commit& commit : commits) {
    // 分页边界重合（或调用方重复喂）时跳过：重复节点会让行号与提交列表错位。
    if (seen_.contains(commit.hash)) continue;

    const std::size_t row = graph_.nodes.size();
    seen_.emplace(commit.hash, row);

    // ① 本行落在哪道：优先“正等着它的那道”（取最左）。
    //
    // ⚠ 必须**先把等待表里那一项整个取出来**再处理其余道：`release_lane` /
    // 内联清空都会回头改 `lanes_waiting_hash_[hash]` 这一项（甚至删掉它），
    // 边遍历 `hit->second` 边改它就是迭代器失效。
    std::size_t lane = 0;
    bool found = false;
    std::vector<std::size_t> waiters;
    if (const auto hit = lanes_waiting_hash_.find(commit.hash);
        hit != lanes_waiting_hash_.end()) {
      waiters = std::move(hit->second);
      lanes_waiting_hash_.erase(hit);
    }
    if (!waiters.empty()) {
      lane = *std::min_element(waiters.begin(), waiters.end());
      // 其余等本提交的道清空（它们汇到本行了）。
      for (const std::size_t other : waiters) {
        if (other == lane) continue;
        lane_heads_[other] = std::nullopt;
        lane_free_[other] = true;
        free_lanes_.push(other);
      }
      lane_free_[lane] = false;
      found = true;
    }
    if (!found) lane = acquire_lane();

    graph_.nodes.push_back(GraphNode{.row = row, .lane = lane,
                                    .parents = commit.parents.size(), .hash = commit.hash});

    // ② 落边：两种来源
    //
    // ① 之前挂着“等着本提交”的边（子在上、父在下——主情形）。
    if (const auto waiting = pending_of_.find(commit.hash); waiting != pending_of_.end()) {
      for (const PendingEdge& edge : waiting->second) {
        graph_.edges.push_back(GraphEdge{.from_row = edge.from_row, .from_lane = edge.from_lane,
                                        .to_row = row, .to_lane = lane});
      }
      pending_of_.erase(waiting);
    }
    // ② **父提交已经在上面**（时间序下的反向边）：它的行已经过了，挂起就永远不会落地。
    //
    // 这是时间序带来的真实情形（实测两个真实仓库 800 条窗口内各有 0.5%/0.9%）：
    // `--date-order` 保证“父不在子之前”，但不保证“父一定在子之后的所有行”——
    // 别的分支的更新提交可以把父推到更上面。不在这里直接落边，那些边会被
    // 当作“被页边界截断”默默丢掉（症状：图上少了几条分支线，而数据完全正确）。
    for (const std::string& parent : commit.parents) {
      const auto seen = seen_.find(parent);
      if (seen == seen_.end()) continue;
      const std::size_t parent_row = seen->second;
      const std::size_t parent_lane = graph_.nodes[parent_row].lane;
      graph_.edges.push_back(GraphEdge{.from_row = row, .from_lane = lane,
                                      .to_row = parent_row, .to_lane = parent_lane});
    }

    // ③ 第一个父提交：**继承本道**（同一条时间线）。
    //
    // 父已经在上面（反向边，已在 ② 落过边）时**不再登记挂起**：那条边永远不会
    // 落地（父的行已经过去），而 `wait_on` 还会把本道挂到一个永不到来的 hash 上
    //——那会让泳道“卡在一个不会再变的等待上”，后续分叉挤到不相关的道。
    const bool first_parent_ahead =
        !commit.parents.empty() && seen_.contains(commit.parents.front());
    if (!commit.parents.empty() && !first_parent_ahead) {
      wait_on(lane, commit.parents.front());
      pending_of_[commit.parents.front()].push_back(PendingEdge{.from_row = row,
                                                                .from_lane = lane});
    } else if (commit.parents.empty()) {
      release_lane(lane);   // 根提交：道到此为止
    }

    // ④ 其余父提交（合并的另一侧）放进最小空闲道（同样跳过“已在上面的父”）。
    for (std::size_t index = 1; index < commit.parents.size(); ++index) {
      if (seen_.contains(commit.parents[index])) continue;
      const std::size_t side = acquire_lane();
      wait_on(side, commit.parents[index]);
      pending_of_[commit.parents[index]].push_back(PendingEdge{.from_row = row,
                                                              .from_lane = lane});
    }
  }
  recompute_lane_count();
}

auto GraphBuilder::drop_dangling() -> std::size_t {
  std::size_t dropped = 0;
  for (const auto& [hash, edges] : pending_of_) dropped += edges.size();
  pending_of_.clear();
  return dropped;
}

void GraphBuilder::reset() noexcept {
  graph_.clear();
  lane_heads_.clear();
  lane_free_.clear();
  free_lanes_ = {};
  pending_of_.clear();
  lanes_waiting_hash_.clear();
  seen_.clear();
}

auto build_lane_graph(std::span<const Commit> commits) -> LaneGraph {
  GraphBuilder builder;
  builder.append(commits);
  (void)builder.drop_dangling();
  return builder.graph();
}

}  // namespace st::git
