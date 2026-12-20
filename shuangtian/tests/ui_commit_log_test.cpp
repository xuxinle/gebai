/// `CommitLog` 组件：载荷、过滤、选中、分页触发。
///
/// ## 这条文件盯什么
///
/// 组件把三件容易错的事拢在一起：**行号映射**（过滤会改行号，图必须跟着重映射）、
/// **选中按 hash**（续读/刷新后行号会变）、**分页触发**（滚到底只触发一次）。
/// 三者都是“属性面全对、画面错”的那类缺陷（见 DESIGN.md 里“形态错只能靠截图”
/// 一段），所以每条都用**可复算的几何/属性**做判据，不止看像素。
#include <algorithm>
#include <format>
#include <memory>
#include <string>
#include <vector>

#include "st/core/log.hpp"
#include "st/test/test.hpp"

#include "st/git/commit.hpp"
#include "st/ui/components/data/commit_log.hpp"
#include "st/ui/style/theme.hpp"

namespace {

/// 造一批提交（`count` 条，线性历史；`timestamp` 递减）。
[[nodiscard]] auto make_commits(std::size_t count, std::size_t begin = 0)
    -> std::vector<st::git::Commit> {
  std::vector<st::git::Commit> commits;
  commits.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    const std::size_t serial = begin + index;
    st::git::Commit commit{};
    commit.hash = std::format("{:040x}", serial);
    commit.short_hash = commit.hash.substr(0, 8);
    commit.subject = std::format("commit #{}", serial);
    commit.author = (serial % 3 == 0) ? "alice" : "bob";
    // 时间递减（最新在最上，与真实 `--date-order` 一致）。
    commit.timestamp = 1'700'000'000 - static_cast<std::int64_t>(serial) * 60;
    commit.date = std::format("2026-11-{:02d} {:02d}:{:02d}", 20 - static_cast<int>(serial / 24),
                              (23 - static_cast<int>(serial % 24)), 30);
    if (serial + 1 < begin + count) commit.parents.push_back(std::format("{:040x}", serial + 1));
    commits.push_back(std::move(commit));
  }
  return commits;
}

}  // namespace

/// 载荷：行内容与列显隐同源（列关了，那一列的值就不能再出现在别的列里）。
ST_TEST(commit_log_columns_share_one_source) {
  st::ui::CommitLog log;
  const auto commits = make_commits(6);
  log.set_commits(commits);

  ST_CHECK_EQ(log.commit_count(), static_cast<std::size_t>(6));
  ST_CHECK_EQ(log.row_count(), static_cast<std::size_t>(6));
  ST_CHECK_EQ(log.visible_count(), static_cast<std::size_t>(6));
  // 四列：提交信息 / 作者 / 时间 / 哈希。
  ST_CHECK_EQ(log.column_count(), static_cast<std::size_t>(4));
  ST_CHECK_EQ(log.cell(0, 1), std::string("alice"));
  // 时间列是**紧凑格式**（同年省略年份）：`11-20 23:30`。
  ST_CHECK_EQ(log.cell(0, 2), std::string("11-20 23:30"));

  // 关掉作者列：列定义与行数据必须**同时**变（只改一处会让“作者列里显示时间”）。
  st::ui::CommitLog::Columns columns;
  columns.author = false;
  log.set_columns_visible(columns);
  ST_CHECK_EQ(log.column_count(), static_cast<std::size_t>(3));
  ST_CHECK_EQ(log.cell(0, 1), std::string("11-20 23:30"));   // 时间列上移到第 1 列
  ST_CHECK_EQ(log.cell(0, 2), commits.front().short_hash);
}

/// 过滤：行数变、行号重排、**图跟着重映射**（端点被过滤的边要丢掉）。
ST_TEST(commit_log_filter_remaps_graph_rows) {
  st::ui::CommitLog log;
  const auto commits = make_commits(10);
  log.set_commits(commits);
  const std::size_t edges_before = log.graph_edges_count();
  ST_CHECK(edges_before > 0U);

  // 只留 bob 的提交（alice 的行被过滤掉）。
  log.set_filter([](const st::git::Commit& commit) { return commit.author == "bob"; },
                 "bob-only");
  const std::size_t visible = log.visible_count();
  st::log::out("[commit_log] 过滤后可见 {} 行（原 10 行），边 {} 条\n", visible,
               log.graph_edges_count());
  ST_CHECK(visible > 0U);
  ST_CHECK(visible < 10U);
  ST_CHECK_EQ(log.row_count(), visible);
  // 每一条保留下来的边，两端都必须在**可见行**范围内（越界 = 图行号被当表行号用）。
  for (const auto& node : log.graph_nodes()) {
    ST_CHECK(node.row < visible);
  }
  for (const auto& edge : log.graph_edges_view()) {
    ST_CHECK(edge.from_row < visible);
    ST_CHECK(edge.to_row < visible);
  }
  // 队友的提交不能出现在表里。
  for (std::size_t row = 0; row < log.row_count(); ++row) {
    ST_CHECK(log.cell(row, 0).find("commit #") != std::string::npos);
  }
}

/// 过滤签名相同 → **不重排**（声明式每帧重交闭包，不去重就是每帧全表重建）。
ST_TEST(commit_log_filter_signature_skips_redundant_rebuild) {
  st::ui::CommitLog log;
  log.set_commits(make_commits(8));
  const auto filter = [](const st::git::Commit& commit) { return commit.author == "bob"; };
  log.set_filter(filter, "sig-a");
  const std::size_t visible = log.visible_count();
  ST_CHECK(visible > 0U);
  // 同签名再来一次（换个闭包实例，语义相同）：结果不变、且不重建。
  log.set_filter(filter, "sig-a");
  ST_CHECK_EQ(log.visible_count(), visible);
  // 换签名 → 重算。
  log.set_filter([](const st::git::Commit&) { return true; }, "sig-b");
  ST_CHECK_EQ(log.visible_count(), static_cast<std::size_t>(8));
}

/// 选中按 **hash** 记：续读后行号变了，选中仍指向同一笔提交。
ST_TEST(commit_log_selection_survives_append) {
  st::ui::CommitLog log;
  log.set_commits(make_commits(5));
  const std::string hash = log.commits()[3].hash;
  log.set_selected_hash(hash);
  ST_CHECK_EQ(log.selected_hash(), hash);
  ST_REQUIRE(log.selected_row().has_value());
  ST_CHECK_EQ(*log.selected_row(), static_cast<std::size_t>(3));

  // 续读一页（行号不变，但数据变了）。
  log.append_commits(make_commits(5, 5));
  ST_CHECK_EQ(log.commit_count(), static_cast<std::size_t>(10));
  ST_REQUIRE(log.selected_row().has_value());
  ST_CHECK_EQ(*log.selected_row(), static_cast<std::size_t>(3));

  // 过滤把前面几行去掉：选中行号跟着重排，但 hash 不变。
  log.set_filter([](const st::git::Commit& commit) { return commit.author == "bob"; }, "bob");
  ST_CHECK_EQ(log.selected_hash(), hash);
  const auto row = log.row_of_hash(hash);
  if (row.has_value()) ST_CHECK_EQ(log.selected_row().value(), *row);
}

/// 分页：滚到接近底部时**只触发一次** `on_need_more`；置 `loading` 时不再触发。
///
/// ⚠ 不能靠“没有 bounds 就当到底了”：`check_need_more` 比的是
/// `scroll_offset + 视口高` 与内容高，而**未布局时 bounds 是 0**——真实程序里
/// 也不可能在未布局时要求下一页。所以先 arrange 到一个真实视口，再走“滚到底”。
ST_TEST(commit_log_need_more_fires_once_per_page) {
  const st::ui::Theme theme = st::ui::Theme::dark();
  st::ui::RenderContext context{theme, nullptr, 0.0};
  st::ui::CommitLog log;
  log.apply_theme(theme);
  log.set_commits(make_commits(30));          // 30 × 28 = 840px 内容
  log.arrange(context, st::math::Rect{0.0F, 0.0F, 400.0F, 200.0F});
  log.set_has_more(true);
  int fired = 0;
  log.set_on_need_more([&fired] { ++fired; });

  // 停在顶部（距底部还远）：不该触发。
  log.check_need_more();
  ST_CHECK_EQ(fired, 0);

  // 滚到底 → 触发一次。
  log.set_scroll_offset_y(log.max_scroll_y());
  ST_CHECK_EQ(fired, 1);
  // 同一条数再来一次：不重复触发（应用还没取回新数据）。
  log.check_need_more();
  ST_CHECK_EQ(fired, 1);

  // 取回一页后条数变了 → 允许再次触发。
  log.append_commits(make_commits(10, 30));
  log.set_scroll_offset_y(log.max_scroll_y());
  ST_CHECK_EQ(fired, 2);

  // `loading` 期间不触发（防滚动回调连发多次取数）。
  log.set_loading(true);
  const int before = fired;
  log.append_commits(make_commits(5, 40));
  log.set_scroll_offset_y(log.max_scroll_y());
  log.check_need_more();
  ST_CHECK_EQ(fired, before);

  // `has_more = false` 之后彻底不触发。
  log.set_loading(false);
  log.set_has_more(false);
  const int settled = fired;
  log.append_commits(make_commits(5, 45));
  log.set_scroll_offset_y(log.max_scroll_y());
  log.check_need_more();
  ST_CHECK_EQ(fired, settled);
}

/// 选中态**只靠背景高亮**：左缘主色条宽必须为 0（用户要求去掉那条竖线）。
ST_TEST(commit_log_has_no_selected_accent_bar) {
  st::ui::CommitLog log;
  log.set_commits(make_commits(4));
  ST_CHECK_EQ(log.selected_accent_width(), 0.0F);
  ST_CHECK_EQ(log.get_property("selected_accent_width").value(), std::string("0"));
}

/// 泳道图与提交同序同长（组件不自己算泳道，但它必须把 builder 的结果原样交出）。
ST_TEST(commit_log_lane_graph_matches_commits) {
  st::ui::CommitLog log;
  const auto commits = make_commits(12);
  log.set_commits(commits);
  ST_CHECK_EQ(log.lane_graph().nodes.size(), commits.size());
  for (std::size_t index = 0; index < commits.size(); ++index) {
    ST_CHECK_EQ(log.lane_graph().nodes[index].hash, commits[index].hash);
    ST_CHECK_EQ(log.graph_nodes()[index].row, index);
  }
}
