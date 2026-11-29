#pragma once

/// @file commit.hpp
/// @brief 提交记录与**分页读**：把 `git log` 的取数从应用里搬进框架。
///
/// ## 为什么这属于框架而不是某个应用
///
/// 「读提交列表」这件事在任何要展示历史的程序里都是同一套：一次 `git log`、
/// `\x1f` 分隔的定长字段、短哈希定长 8 位、refs 拆成胶囊……这些细节每换一个
/// 应用就要重写一遍，而重写时最容易丢的恰恰是那些**踩出来的口径**：
///
/// * 短哈希**从完整 hash 截 8 位**，不信 `%h`（`%h` 会随仓库规模伸缩，
///   同一个列表里宽度忽长忽短，哈希列对不齐）；
/// * 字段分隔用 `\x1f`（提交信息里出现任何可打印字符都不怕）；
/// * 排序用 **`--date-order`**（见下）。
///
/// ## 排序：`--date-order`，不是 `--topo-order`
///
/// 用户要求「严格按时间顺序」。`--topo-order` 做不到——它只保证子先于父，
/// 同一时刻可以随意铺，实测在真实仓库上日期列出现**逆序**（`modeltrain-be`
/// 600 条里 40 处，最大差 124 天）。而 `--date-order` 的语义是
/// **「不把父提交排在它的子提交之前」+ 其余按提交时间倒序**：
///
/// * 实测两个真实仓库的全历史（7635 条 / 2054 条）：提交时间逆序 **0 处**、
///   父在子前 **0 处**——两个约束同时成立；
/// * 极端情况（时钟跳变、`rebase` 抹掉时间）下拓扑约束优先，仍可能出逆序：
///   那时**父必须排在子之后**，否则图会画出「儿子在父亲出生之前」。
///   `st::git::GraphBuilder` 因此支持**反向边**（见 `graph.hpp`）。
///
/// 显示的时间列因此取 **`%cd`（提交时间）**，与排序同源——用作者时间
/// （`%ad`）会出现「列上看着没排好」的观感（`rebase` 保留作者时间，两者
/// 可以差很多天：实测 800 条里 5% 不同）。
///
/// ## 分页
///
/// `skip`/`limit` 翻译成 `--skip=N --max-count=M`。**这条可以安全续读**：
/// 实测同一仓库按 200 条一页读完 2000 条，与一次性读 2000 条**逐条相同**
/// （`--date-order` 是确定性的遍历，`--skip` 不引入漂移）。
/// `read_commit_page` 内部多取 1 条来判断「还有没有下一页」，所以调用方
/// 不必自己猜总数。

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <tuple>
#include <vector>

namespace st::git {

/// 一条提交（列表展示所需的全部字段；正文/逐文件统计属于详情，见应用侧）。
struct Commit {
  std::string hash{};        ///< 完整 hash（操作用）
  std::string short_hash{};  ///< 定长 8 位（显示用；从 `hash` 截，不是 `%h`）
  std::string subject{};     ///< 首行
  std::string author{};      ///< `%an`
  std::string date{};        ///< **提交时间**，已格式化（`YYYY-MM-DD HH:MM`）
  /// 提交时间（epoch 秒）。用于排序断言与「严格时间序」的判据——
  /// 光有格式化字符串只能比字典序，而跨时区/格式变化时字典序不再等于时间序。
  std::int64_t timestamp{0};
  std::vector<std::string> refs{};     ///< 分支/标签（`%D` 拆开；不含 `HEAD ->` 前缀处理）
  std::vector<std::string> parents{};  ///< 父提交完整 hash（拓扑用）

  /// 只比身份与展示字段（`files`/正文这类重量级字段不在本结构里）。
  auto operator==(const Commit& other) const noexcept -> bool {
    return hash == other.hash && short_hash == other.short_hash && subject == other.subject &&
           author == other.author && date == other.date && timestamp == other.timestamp &&
           refs == other.refs && parents == other.parents;
  }
};

/// 一页提交的分页游标。
struct CommitQuery {
  /// 起点引用（空 = `--all`；分支名/`HEAD`/tag 都可以）。
  std::string ref{};
  /// 跳过多少条（已加载数）。**续读用**：下一页的 `skip` = 已加载条数。
  std::size_t skip{0};
  /// 本页最多取多少条；`0` = 不限（一次读完）。
  std::size_t limit{0};
  /// 只看某个路径的历史（非空 ⇒ 加 `--follow -- <path>`，跨重命名跟踪）。
  ///
  /// 为何放进这个结构而不另写一个函数：`read_file_history` 与「读日志」的
  /// 解析口径必须**完全一致**（字段拆分、短哈希定长 8 位、refs 拆胶囊），
  /// 而两份实现迟早漂移——共用一个取数入口就不存在这件事。
  std::string pathspec{};
};

/// 一页提交 + 「后面还有没有」。
struct CommitPage {
  std::vector<Commit> commits{};
  /// 是否还有更多（由内部多取 1 条判定，不是猜的）。
  bool has_more{false};
  /// 本条查询读到的条数（= `commits.size()`；冗余但便于日志）。
  [[nodiscard]] auto size() const noexcept -> std::size_t { return commits.size(); }
};

/// 读一页提交（同步阻塞，调用方负责别在 UI 线程调）。
///
/// 失败（不是 git 仓库 / git 不在 PATH）返回空页且 `has_more = false`——
/// 与「历史到头了」在观感上是同一件事（列表空），所以不另立错误码；
/// 需要区分时调用方自己先探一次仓库（`git rev-parse`）。
[[nodiscard]] auto read_commit_page(const std::string& cwd, const CommitQuery& query)
    -> CommitPage;

/// 读一段提交（`limit = 0` 时读到尽头）。便捷入口，内部分页语义同
/// `read_commit_page`，只是丢掉 `has_more`。
[[nodiscard]] auto read_commits(const std::string& cwd, const CommitQuery& query)
    -> std::vector<Commit>;

/// 某个引用可达的提交 hash 集合（`rev-list`）——分支筛选/祖先判定用。
///
/// `limit = 0` 表示不限。**按 `--date-order`** 取，与列表同序，方便外面直接
/// 做集合比对而不必再排。
[[nodiscard]] auto read_reachable_hashes(const std::string& cwd, const std::string& ref,
                                        std::size_t limit = 0) -> std::vector<std::string>;

/// 一笔提交的详情（正文 + 逐文件统计 + patch）。
///
/// 为何与 `Commit` 分开：详情是**重量级**数据（一个提交的 patch 可以几 MB），
/// 而列表只要几十字节。把两者塞进一个结构，`State<vector<Commit>>` 的相等比较
/// 就会退化成逐条统计表对账（而它每帧被比一次）。
struct CommitDetail {
  /// 完整 hash（**回填缓存时要靠它对应**：`git log` 的输出顺序不保证等于
  /// 命令行传入的顺序——“有值只是对错了对象”是最难查的一类错）。
  std::string hash{};
  /// 完整提交信息（`%B`，含正文）。
  std::string message{};
  /// 逐文件增/删行数（`--numstat`；重命名的路径原样保留 `old => new`）。
  std::vector<std::tuple<std::string, std::size_t, std::size_t>> files{};
  /// 统一格式 patch 正文（可能是空串：空提交/二进制帧）。
  std::string patch{};
};

/// 读一笔提交的详情（**一条**子进程给出正文 + 统计 + patch）。
[[nodiscard]] auto read_commit_detail(const std::string& cwd, const std::string& hash)
    -> CommitDetail;

/// 同上，但**丢掉 patch**（只留正文 + 逐文件统计）。
///
/// 为何分开：patch 是详情输出里最占内存的部分（一个提交可以几 MB），而界面要的是
/// “这笔提交说了什么 + 改了哪些文件”——“看具体改动”走两端比较（`read_compare` /
/// `read_worktree_diff`），不用这条 patch。缓存里存的就是这一份。
[[nodiscard]] auto read_commit_summary(const std::string& cwd, const std::string& hash)
    -> CommitDetail;

/// **批量**读多笔提交的摘要（正文 + 逐文件统计），**一条**子进程。
///
/// ## 为何需要批量入口
///
/// 预加载“最近 N 条”时逐条调 `read_commit_summary` 就是 N 条 `git show`：
/// 实测 60 条要 **~4 秒**（单条 46~99 ms 的 N 倍）。而一条 `git log --numstat`
/// 就能给出全部正文与统计（实测 60 条 **~0.9 秒**）。
///
/// ## 只读**传入的**那些提交
///
/// 用 `git show <h1> <h2> …`（不是 `log -n N` / `--no-walk`）：前者会从 HEAD
/// 往回取 N 条（忽略传入 hash），后者不输出 numstat。实测踩过：
/// 预热日志写“已预热 60 条”而用户点第一条就 miss；后来又变成详情栏写
/// “0 个文件 · （这笔提交没有改动文件）”。
///
/// ⚠ 每条的 `hash` 字段**总是填好**的，调用方按 hash 回填（不依赖输出顺序）。
[[nodiscard]] auto read_commit_summaries(const std::string& cwd,
                                        std::span<const std::string> hashes)
    -> std::vector<CommitDetail>;

}  // namespace st::git
