/// 提交图算法探针：把「自算的拓扑图」和「git --graph 的字符画」并排打出来对账。
///
/// 用法: git_graph_probe [repo] [limit]
///
/// 它是**开发期的对账工具**（不是测试）：同时打印两条证据，
/// 让人一眼看出自算的泳道/边是否与 git 自己画的图表达同一拓扑。
///
/// 数据源是框架的 `st::git`（2026-11-29 从 `apps/gbcode/git_graph.*` 归位过来）：
/// 查询走 `CommitQuery`（`--date-order`，按提交时间逆序），泳道走 `GraphBuilder`
/// 增量分配。**注意顺序口径与 `--graph` 的默认拓扑序不同**，所以下面的 ASCII
/// 复刻与 ① 的字符画**不会逐行对齐**——这是对账时的已知前提，不是缺陷。
#include <cstdio>
#include <cstdlib>
#include <format>
#include <string>
#include <vector>

#include "st/core/process.hpp"
#include "st/git/commit.hpp"
#include "st/git/commit_graph.hpp"

namespace {

auto git_text(const std::string& cwd, const std::vector<std::string>& args) -> std::string {
  st::process::Options options;
  options.cwd = cwd;
  std::vector<std::string> full_args{"-c", "core.quotepath=false"};
  full_args.insert(full_args.end(), args.begin(), args.end());
  const auto result = st::process::run("git", full_args, options);
  if (!result || result->exit_code != 0) return {};
  return result->stdout_text;
}

}  // namespace

int main(int argc, char** argv) {
  const std::string repo = argc > 1 ? argv[1] : ".";
  const std::size_t limit = argc > 2 ? static_cast<std::size_t>(std::atoll(argv[2])) : 20;

  // ① git 自己的字符画（人眼参照；顺序是 git 的默认拓扑序）
  std::printf("=== git --graph（字符画，仅作参照）===\n");
  std::printf("%s\n", git_text(repo, {"log", "--graph", "--oneline", std::format("-{}", limit),
                                      "--all"})
                           .c_str());

  // ② 自算拓扑：与 gbcode 同一条路径（`--date-order` + 增量图）
  st::git::CommitQuery query;
  query.limit = limit;
  const st::git::CommitPage page = st::git::read_commit_page(repo, query);
  if (page.commits.empty()) {
    std::printf("读不到提交（仓库为空，或不是 git 仓库）：%s\n", repo.c_str());
    return 1;
  }
  const st::git::LaneGraph graph = st::git::build_lane_graph(page.commits);

  const std::size_t lane_count = graph.lane_count;
  std::printf("=== 自算拓扑：%zu 个节点 / %zu 条边 / %zu 道（--date-order）===\n",
              graph.nodes.size(), graph.edges.size(), lane_count);

  std::printf("\n-- 节点（row / lane / hash）--\n");
  for (const st::git::GraphNode& node : graph.nodes) {
    std::printf("  row %2zu  lane %zu  %s\n", node.row, node.lane,
                page.commits[node.row].hash.substr(0, 8).c_str());
  }

  std::printf("\n-- 边（from(row,lane) -> to(row,lane)）--\n");
  for (const st::git::GraphEdge& edge : graph.edges) {
    const bool cross = edge.from_lane != edge.to_lane;
    // 反向边（父在子之上）在时间序下是**正常**的，标出来便于对账时理解形状。
    const bool upward = edge.to_row < edge.from_row;
    // `branch` = 分叉边（绘制端早拐）；否则汇合/主干（晚拐）。
    std::printf("  (%2zu,%zu) -> (%2zu,%zu)%s%s  %s\n", edge.from_row, edge.from_lane,
                edge.to_row, edge.to_lane, cross ? "   跨道" : "", upward ? "   上行" : "",
                edge.branch ? "分叉(早拐)" : "汇合/主干(晚拐)");
  }

  // ③ ASCII 复刻：每道一列，`*` = 节点。只为一眼看出道分布与合并点。
  std::printf("\n-- 自算结果的道分布（`*`=节点）--\n");
  const std::size_t lanes = lane_count == 0 ? 1 : lane_count;
  for (const st::git::GraphNode& node : graph.nodes) {
    std::string line(lanes * 2, ' ');
    line[node.lane * 2] = '*';
    std::size_t cross_out = 0;
    for (const st::git::GraphEdge& edge : graph.edges) {
      if (edge.from_row == node.row && edge.from_lane != edge.to_lane) ++cross_out;
    }
    if (cross_out > 0) line += std::format("  (跨道出边 {})", cross_out);
    std::printf("  %s\n", line.c_str());
  }
  return 0;
}
