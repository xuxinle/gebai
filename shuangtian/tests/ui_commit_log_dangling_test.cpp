/// `CommitLog` 的**悬空边转发**：回调必须真的传到 `Table`（绘图层）。
///
/// ## 这条守的是一个“画出来但点不动”的缺陷
///
/// `CommitLog::set_on_dangling_activate` 要把回调同时留给自己和 `Table`：
///
/// ```cpp
/// on_dangling_activate_ = std::move(callback);      // 第一行搬走了
/// Table::set_on_dangling_activate(std::move(callback));   // 这里拿到空函数
/// ```
///
/// 症状：箭头照画（`Table` 的绘制用的是 `graph_dangling_`，与回调无关），
/// 但**怎么点都没反应**，而且不报错、日志也没有。
///
/// 判据不能只看“箭头画出来了”（那条已有 `table_dangling_*` 守），
/// 必须**经过 `CommitLog` 这一层**验证回调真的能被触发——因为缺陷就在这一层。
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

/// 造一批按时间递减的线性提交。
[[nodiscard]] auto make_line(std::size_t count) -> std::vector<st::git::Commit> {
  std::vector<st::git::Commit> commits;
  commits.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    st::git::Commit commit{};
    commit.hash = std::format("{:040x}", index + 1U);
    commit.short_hash = commit.hash.substr(0, 8);
    commit.subject = std::format("commit {}", index);
    commit.timestamp = static_cast<std::int64_t>(2000000000 - index * 60);
    // 线性主干的父是下一条（形成一条真实链）。
    if (index + 1U < count) {
      commit.parents = {std::format("{:040x}", index + 2U)};
    }
    commits.push_back(std::move(commit));
  }
  return commits;
}

/// 造一个**带真悬空边**的场景：
///
/// - 0 行是一个合并提交，第一个父指向一个**不在本批数据里**的 hash；
/// - 其余各行是线性链（保证后续行有父可挂）。
///
/// 为何要造到这么具体：悬空边只在“父不在已加载数据里”时产生，而单纯一条
/// 线性历史（每条都有下一行做父）**一条悬空边也没有**——实测第一版用例就是
/// 这样被静默跳过的（打印“跳过”但 PASS，等于什么都没测）。
[[nodiscard]] auto make_with_dangling(std::size_t count) -> std::vector<st::git::Commit> {
  std::vector<st::git::Commit> commits = make_line(count);
  // 第 0 行改成合并提交：第一个父在“几百条之后”（不在本批里）。
  commits[0].parents = {std::string("ffffffffffffffffffffffffffffffffffffffff"),
                        commits[1].hash};
  return commits;
}

}  // namespace

/// **回调确实转到了绘图层**：点箭头位置时，`CommitLog` 注册的回调被调用。
///
/// 做法：注册回调 → 让组件排布 → 向**箭头所在坐标**投一个 Click 事件 →
/// 断言回调收到了目标 hash。若那一行 `std::move` 写错，这里收不到任何东西。
ST_TEST(commit_log_dangling_activate_reaches_table) {
  const st::ui::Theme theme = st::ui::Theme::dark();
  st::ui::CommitLog log;
  log.set_commits(make_with_dangling(60));

  std::string clicked;
  log.set_on_dangling_activate([&clicked](const std::string& hash) { clicked = hash; });

  st::ui::RenderContext context{theme, nullptr, 0.0};
  log.apply_theme(theme);
  log.arrange(context, st::math::Rect{0.0f, 0.0f, 500.0f, 400.0f});

  // 这个场景里第 0 行是合并提交，其第一个父不在本批——必有悬空边。
  // 若意外没有，那是**场景造错**（不是“无需测试”），必须硬失败。
  st::log::out("[commit_log] 悬空边 {} 条\n", log.dangling_count());
  ST_REQUIRE(log.dangling_count() > 0U);

  // ⚠ **用组件自己的几何**（`dangling_rect`），不在这里重算公式。
  //
  // 第一版写的是 `row_box.x + lane_inset() + 24*lane`——而 `lane_inset`
  // 是整条带的**宽度**、不是起始偏移，于是那串坐标整体右移，恰好又落在
  // 一个“看起来能命中”的位置（因为循环把 6 个道都试了一遍），
  // 测试绿了而用户点不到。同源才不会重蹈。
  const st::math::Rect hit = log.dangling_rect(log.dangling_edges().front());
  ST_REQUIRE(hit.width > 0.0f);
  st::ui::Event event{};
  event.kind = st::ui::EventKind::Click;
  event.position = st::math::Point{hit.x + hit.width * 0.5f, hit.y + hit.height * 0.5f};
  const bool handled = log.on_event(context, event) && !clicked.empty();
  st::log::out("[commit_log] 点({:.1f},{:.1f}) 命中={} 收到 hash=\"{}\"\n",
               static_cast<double>(event.position.x), static_cast<double>(event.position.y), handled,
               clicked);
  ST_CHECK(handled);
  ST_CHECK(!clicked.empty());
}
