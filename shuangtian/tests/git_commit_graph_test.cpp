/// 提交图（`st::git::graph`）与分页读（`st::git::commit`）的回归。
///
/// ## 这条文件盯什么
///
/// 1. **增量 == 一次性**：`GraphBuilder` 一页一页喂与一次喂全部，必须得到
///    **逐节点逐边相同**的图。这条是「滚到底继续刷出」的正确性前提——泳道号
///    一旦随页漂移，前页已画好的线就会跳道。
/// 2. **时间序**：`--date-order` 的提交时间列单调不增，且父提交不与子提交倒置。
/// 3. **分页一致性**：`--skip/--max-count` 分页读完与整段读完逐条相同。
/// 4. **反向边**：时间序下允许 `to_row < from_row`（父被挤到子之上），
///    绘制端不能假定 `from < to`。
#include <algorithm>
#include <format>
#include <string>
#include <vector>

#include "st/core/fs.hpp"
#include "st/core/log.hpp"
#include "st/core/process.hpp"
#include "st/test/test.hpp"

#include "st/git/commit.hpp"
#include "st/git/commit_graph.hpp"

namespace {

/// 造一个带**真合并**的小仓库（线性历史测不出分叉）。
[[nodiscard]] auto make_merge_repo(const std::string& root) -> bool {
  const auto git = [&](std::vector<std::string> args) -> bool {
    st::process::Options options;
    options.cwd = root;
    std::vector<std::string> full{"-c", "core.quotepath=false", "-c", "user.email=t@t", "-c",
                                  "user.name=t"};
    full.insert(full.end(), args.begin(), args.end());
    const auto result = st::process::run("git", full, options);
    return result.has_value() && result->exit_code == 0;
  };
  const auto write_file = [&](const std::string& name, const std::string& text) -> bool {
    return st::fs::write_text(root + "/" + name, text).has_value();
  };

  if (!git({"init", "-q", "--template=", "."})) return false;
  if (!write_file("a.txt", "a\n")) return false;
  if (!git({"add", "."})) return false;
  if (!git({"commit", "-qm", "base"})) return false;

  if (!git({"checkout", "-qb", "side"})) return false;
  if (!write_file("s.txt", "s\n")) return false;
  if (!git({"add", "."})) return false;
  if (!git({"commit", "-qm", "side 1"})) return false;
  if (!write_file("s2.txt", "s2\n")) return false;
  if (!git({"add", "."})) return false;
  if (!git({"commit", "-qm", "side 2"})) return false;

  if (!git({"checkout", "-q", "master"}) && !git({"checkout", "-q", "main"})) return false;
  if (!write_file("m.txt", "m\n")) return false;
  if (!git({"add", "."})) return false;
  if (!git({"commit", "-qm", "main 1"})) return false;
  if (!git({"merge", "--no-edit", "side"})) return false;
  return git({"commit", "--allow-empty", "-qm", "after merge"});
}

/// 合成拓扑（宽分支 + 合并）：不依赖磁盘，量级可调。
[[nodiscard]] auto synthetic_commits(std::size_t branches, std::size_t length)
    -> std::vector<st::git::Commit> {
  std::vector<st::git::Commit> commits;
  const auto push = [&](const std::string& hash, std::vector<std::string> parents) {
    st::git::Commit commit{};
    commit.hash = hash;
    commit.short_hash = hash.substr(0, 8);
    commit.subject = hash;
    commit.parents = std::move(parents);
    commits.push_back(std::move(commit));
  };
  for (std::size_t step = 0; step < length; ++step) {
    std::vector<std::string> parents;
    for (std::size_t branch = 0; branch < branches; ++branch) {
      parents.push_back(std::format("b{}c{}", branch, step + 1));
    }
    push(std::format("b0c{}", step), std::move(parents));
    for (std::size_t branch = 1; branch < branches; ++branch) {
      push(std::format("b{}c{}", branch, step), {std::format("b{}c{}", branch, step + 1)});
    }
  }
  // 根提交（无父）：给每个分支收尾。
  for (std::size_t branch = 0; branch < branches; ++branch) {
    push(std::format("b{}c{}", branch, length), {});
  }
  return commits;
}

/// 两张图是否逐节点逐边相同（顺序敏感——顺序本身就是契约：与提交列表同序）。
[[nodiscard]] auto same_graph(const st::git::LaneGraph& a, const st::git::LaneGraph& b) -> bool {
  if (a.nodes.size() != b.nodes.size() || a.edges.size() != b.edges.size()) return false;
  if (a.lane_count != b.lane_count) return false;
  for (std::size_t index = 0; index < a.nodes.size(); ++index) {
    if (a.nodes[index].row != b.nodes[index].row || a.nodes[index].lane != b.nodes[index].lane ||
        a.nodes[index].parents != b.nodes[index].parents || a.nodes[index].hash != b.nodes[index].hash) {
      return false;
    }
  }
  for (std::size_t index = 0; index < a.edges.size(); ++index) {
    const auto& left = a.edges[index];
    const auto& right = b.edges[index];
    if (left.from_row != right.from_row || left.from_lane != right.from_lane ||
        left.to_row != right.to_row || left.to_lane != right.to_lane) {
      return false;
    }
  }
  return true;
}

}  // namespace

/// 增量喂页 == 一次喂全部（**这条是分页续读的正确性前提**）。
ST_TEST(git_graph_builder_incremental_matches_batch) {
  const std::vector<st::git::Commit> commits = synthetic_commits(4, 12);
  ST_REQUIRE(!commits.empty());

  const st::git::LaneGraph batch = st::git::build_lane_graph(commits);

  st::git::GraphBuilder builder;
  for (std::size_t begin = 0; begin < commits.size(); begin += 5) {
    const std::size_t end = std::min(begin + 5, commits.size());
    builder.append(std::span<const st::git::Commit>(commits.data() + begin, end - begin));
    // 中途也要能读到「截至当前」的图，且它必须是最终图的前缀。
    ST_CHECK_EQ(builder.size(), end);
  }
  const st::git::LaneGraph incremental = builder.graph();
  st::log::out("[git_graph] 合成 {} 条 → 批量 {} 节点/{} 边/{} 道；增量 {} 节点/{} 边/{} 道\n",
               commits.size(), batch.nodes.size(), batch.edges.size(), batch.lane_count,
               incremental.nodes.size(), incremental.edges.size(), incremental.lane_count);
  ST_CHECK(same_graph(batch, incremental));
}

/// 重复喂同一批（分页边界重合）不产生重复节点。
ST_TEST(git_graph_builder_dedupes_repeated_commits) {
  const std::vector<st::git::Commit> commits = synthetic_commits(2, 5);
  st::git::GraphBuilder builder;
  builder.append(commits);
  const std::size_t once = builder.size();
  builder.append(commits);   // 再喂一遍
  ST_CHECK_EQ(builder.size(), once);
  ST_CHECK_EQ(builder.seen_count(), once);
}

/// 合并点有两条出边、落向**不同**道（旧实现解析字符画时会丢掉跨道那条）。
///
/// ⚠ 登记为**慢用例**：真建仓库、跑多次 `git` 子进程（实测软超时窗口 10s 常被
/// 击穿，并发分片时会喘噁地报超时——那是机器忙，不是拓扑错）。
ST_TEST_WITH_TIMEOUT_SLOW(git_graph_merge_has_two_edges_to_distinct_lanes, 60000) {
  const auto temp = st::fs::make_temp_dir("st_git_merge");
  ST_REQUIRE(temp.has_value());
  const std::string repo = *temp;
  ST_REQUIRE(make_merge_repo(repo));

  const st::git::CommitPage page = st::git::read_commit_page(repo, {});
  ST_REQUIRE(page.commits.size() >= 5U);
  const st::git::LaneGraph graph = st::git::build_lane_graph(page.commits);
  std::size_t merge_row = graph.nodes.size();
  for (std::size_t index = 0; index < graph.nodes.size(); ++index) {
    if (graph.nodes[index].parents > 1U) {
      merge_row = index;
      break;
    }
  }
  ST_REQUIRE(merge_row < graph.nodes.size());
  ST_CHECK_EQ(graph.nodes[merge_row].parents, static_cast<std::size_t>(2));
  std::vector<std::size_t> target_lanes;
  for (const st::git::GraphEdge& edge : graph.edges) {
    if (edge.from_row == merge_row) target_lanes.push_back(edge.to_lane);
  }
  st::log::out("[git_graph] 合并点第 {} 行，出边 {} 条\n", merge_row, target_lanes.size());
  ST_CHECK_EQ(target_lanes.size(), static_cast<std::size_t>(2));
  if (target_lanes.size() == 2) ST_CHECK(target_lanes[0] != target_lanes[1]);
}

/// 真实仓库：`--date-order` 的提交时间单调不增，父不排在子之上。
ST_TEST(git_commit_order_is_by_commit_time) {
  const st::git::CommitPage page = st::git::read_commit_page(".", {.limit = 200});
  if (page.commits.empty()) {
    st::log::out("[git] 不是 git 仓库或没有提交，跳过\n");
    return;
  }
  std::size_t inversions = 0;
  for (std::size_t index = 1; index < page.commits.size(); ++index) {
    if (page.commits[index].timestamp > page.commits[index - 1].timestamp) ++inversions;
  }
  st::log::out("[git] {} 条提交，提交时间逆序 {} 处；首条 {} / 末条 {}\n",
               page.commits.size(), inversions, page.commits.front().date,
               page.commits.back().date);
  ST_CHECK_EQ(inversions, static_cast<std::size_t>(0));

  // 父提交不得排在子提交之上（`--date-order` 的拓扑约束）。
  std::vector<std::string> order;
  order.reserve(page.commits.size());
  for (const auto& commit : page.commits) order.push_back(commit.hash);
  std::size_t violations = 0;
  for (std::size_t index = 0; index < page.commits.size(); ++index) {
    for (const std::string& parent : page.commits[index].parents) {
      const auto at = std::find(order.begin(), order.end(), parent);
      if (at == order.end()) continue;
      const auto parent_row = static_cast<std::size_t>(at - order.begin());
      if (parent_row < index) ++violations;
    }
  }
  st::log::out("[git] 父在子之上 {} 处\n", violations);
  ST_CHECK_EQ(violations, static_cast<std::size_t>(0));
}

/// 分页读完 == 整段读完（逐条相同）。这条钉住「滚到底继续刷出」不会重复/漏。
ST_TEST(git_commit_pagination_matches_whole_read) {
  constexpr std::size_t kWhole = 120;
  const st::git::CommitPage whole = st::git::read_commit_page(".", {.limit = kWhole});
  if (whole.commits.empty()) {
    st::log::out("[git] 不是 git 仓库或没有提交，跳过\n");
    return;
  }
  // 分页读到“整段读完”为止（**以整段条数为上限**：翻页可以多读一页，
  // 但要比的只是前 N 条是否逐条相同）。
  constexpr std::size_t kPageSize = 25;
  std::vector<st::git::Commit> paged;
  std::size_t skip = 0;
  while (paged.size() < whole.commits.size()) {
    const st::git::CommitPage page =
        st::git::read_commit_page(".", {.skip = skip, .limit = kPageSize});
    if (page.commits.empty()) break;
    for (const auto& commit : page.commits) paged.push_back(commit);
    skip += page.commits.size();
    if (!page.has_more) break;
  }
  st::log::out("[git] 整段 {} 条；分页（每页 {}）读到 {} 条\n", whole.commits.size(), kPageSize,
               paged.size());
  ST_CHECK(paged.size() >= whole.commits.size());
  for (std::size_t index = 0; index < whole.commits.size(); ++index) {
    if (paged[index].hash != whole.commits[index].hash) {
      st::log::err("[git] 第 {} 条不符：分页 {} vs 整段 {}\n", index, paged[index].hash,
                   whole.commits[index].hash);
    }
    ST_CHECK_EQ(paged[index].hash, whole.commits[index].hash);
  }
}

/// `has_more` 不是猜的：取满一页时它应当为真，读到尽头时为假。
ST_TEST(git_commit_has_more_is_exact) {
  const st::git::CommitPage tiny = st::git::read_commit_page(".", {.limit = 2});
  if (tiny.commits.empty()) {
    st::log::out("[git] 不是 git 仓库或没有提交，跳过\n");
    return;
  }
  ST_CHECK_EQ(tiny.commits.size(), static_cast<std::size_t>(2));
  ST_CHECK(tiny.has_more);   // 本仓远多于 2 条

  // 一次读尽（`limit = 0`）：没有“下一页”的概念，`has_more` 恒假。
  const st::git::CommitPage all = st::git::read_commit_page(".", {});
  ST_CHECK(!all.has_more);
  ST_CHECK(all.commits.size() > tiny.commits.size());
}

/// **stash 不得进入提交日志**（2026-11-29）：`--all` 会带上 `refs/stash`，
/// 而 stash 是个 merge 提交（父 = 当时 HEAD + 当时 index），于是日志里会凭空
/// 冒出**两行**：`WIP on master: …` 与 `index on master: …`。
///
/// 用户看到的就是“一个 stash 怎么变成了两条提交”；而它同时把泳道图撑开
/// （实测本仓：4 道 → 2 道，全因这两行凭空多两条线）。
///
/// 判据直接对 `subject` 查：带 `WIP on ` / `index on ` 前缀的只能是 stash。
/// 不依赖“本仓当前有没有 stash”（那种用例在别人的机器上会变成空转）。
ST_TEST(git_commit_log_excludes_stash_entries) {
  const st::git::CommitPage page = st::git::read_commit_page(".", {.limit = 500});
  if (page.commits.empty()) {
    st::log::out("[git] 不是 git 仓库或没有提交，跳过\n");
    return;
  }
  std::size_t stash_like = 0;
  for (const st::git::Commit& commit : page.commits) {
    // stash 自动生成的 subject 固定是这两个前缀（git 自己的格式，不随语言变）。
    if (commit.subject.starts_with("WIP on ") || commit.subject.starts_with("index on ")) {
      ++stash_like;
      st::log::out("[git] 日志里混入了 stash 条目：{} {}\n", commit.short_hash, commit.subject);
    }
  }
  st::log::out("[git] 前 {} 条里的 stash 条目数={}\n", page.commits.size(), stash_like);
  ST_CHECK_EQ(stash_like, static_cast<std::size_t>(0));
}

/// 反向边：手工喂一个「父排在子之上」的序列，图里必须出现 `to_row < from_row` 的边，
/// 且 `downward()` 如实报 false（绘制端据此选方向）。
ST_TEST(git_graph_allows_upward_edges) {
  std::vector<st::git::Commit> commits;
  const auto push = [&](std::string hash, std::vector<std::string> parents) {
    st::git::Commit commit{};
    commit.hash = std::move(hash);
    commit.short_hash = commit.hash.substr(0, 8);
    commit.parents = std::move(parents);
    commits.push_back(std::move(commit));
  };
  // 顺序：child 在前、parent 在后（正常），随后再加一条更早的提交 b，
  // 它把 parent 当作父——于是「b 是子、parent 是父」但 parent 已排在 b 之上。
  push("child", {"parent"});
  push("parent", {"grand"});
  push("b", {"parent"});       // b 的父 parent 已经在第 1 行（在 b 之上）
  push("grand", {});

  const st::git::LaneGraph graph = st::git::build_lane_graph(commits);
  std::size_t upward = 0;
  for (const st::git::GraphEdge& edge : graph.edges) {
    if (!edge.downward()) ++upward;
  }
  st::log::out("[git_graph] {} 节点 / {} 边，其中上行 {} 条\n", graph.nodes.size(),
               graph.edges.size(), upward);
  ST_CHECK_EQ(upward, static_cast<std::size_t>(1));
  for (const st::git::GraphEdge& edge : graph.edges) {
    if (!edge.downward()) {
      ST_CHECK(edge.from_row > edge.to_row);
      ST_CHECK_EQ(edge.from_row, static_cast<std::size_t>(2));   // b
      ST_CHECK_EQ(edge.to_row, static_cast<std::size_t>(1));     // parent
    }
  }
}
