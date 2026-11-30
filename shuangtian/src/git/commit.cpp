/// 提交记录与分页读取。口径见 `st/git/commit.hpp` 的头注释。

#include "st/git/commit.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "st/core/process.hpp"
#include "st/core/string.hpp"

namespace st::git {

namespace {

/// 跑一条 git 子命令（失败返回 nullopt；与框架其他 git 读面同口径）。
[[nodiscard]] auto git(const std::string& cwd, const std::vector<std::string>& args)
    -> std::optional<std::string> {
  st::process::Options options;
  options.cwd = cwd;
  std::vector<std::string> full_args{"-c", "core.quotepath=false"};
  full_args.insert(full_args.end(), args.begin(), args.end());
  const auto result = st::process::run("git", full_args, options);
  if (!result) return std::nullopt;
  if (result->exit_code != 0) return std::nullopt;
  return result->stdout_text;
}

/// 按行拆（去掉 `\r`；跳过空行）。
[[nodiscard]] auto split_lines(std::string_view text) -> std::vector<std::string_view> {
  std::vector<std::string_view> lines;
  std::size_t begin = 0;
  while (begin < text.size()) {
    const std::size_t eol = text.find('\n', begin);
    const std::size_t end = eol == std::string_view::npos ? text.size() : eol;
    std::string_view line(text.data() + begin, end - begin);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (!line.empty()) lines.push_back(line);
    if (eol == std::string_view::npos) break;
    begin = eol + 1;
  }
  return lines;
}

/// 把 `%D`（`HEAD -> main, origin/main, tag: v1`）拆成逐个胶囊。
[[nodiscard]] auto split_refs(std::string_view field) -> std::vector<std::string> {
  std::vector<std::string> refs;
  std::size_t cursor = 0;
  while (cursor <= field.size()) {
    const std::size_t comma = field.find(", ", cursor);
    const std::size_t stop = comma == std::string_view::npos ? field.size() : comma;
    std::string_view one = field.substr(cursor, stop - cursor);
    if (!one.empty() && one.front() == ' ') one.remove_prefix(1);
    if (!one.empty()) refs.emplace_back(one);
    if (comma == std::string_view::npos) break;
    cursor = comma + 2;
  }
  return refs;
}

/// 解析一页 `--pretty` 输出。
///
/// 格式（字段间 `\x1f`，行间 `\n`）：
/// `%H %h %s %an %cd %ct %D %P` → hash / short / subject / author / date /
/// timestamp / refs / parents。
[[nodiscard]] auto parse_page(std::string_view text) -> std::vector<Commit> {
  std::vector<Commit> commits;
  const auto lines = split_lines(text);
  commits.reserve(lines.size());
  for (const std::string_view line : lines) {
    std::array<std::string_view, 8> fields{};
    std::size_t count = 0;
    std::size_t at = 0;
    while (count < fields.size()) {
      const std::size_t sep = line.find('\x1f', at);
      fields[count] = line.substr(at, sep == std::string_view::npos ? std::string_view::npos
                                                                   : sep - at);
      ++count;
      if (sep == std::string_view::npos) break;
      at = sep + 1;
    }
    if (fields[0].empty()) continue;
    Commit commit{};
    commit.hash = std::string(fields[0]);
    // **短哈希定长 8 位**：不从 `%h` 取（`%h` 随仓库规模伸缩，同一列表里
    // 宽度忽长忽短，哈希列对不齐）。
    commit.short_hash = commit.hash.substr(0, 8);
    commit.subject = std::string(fields[2]);
    commit.author = std::string(fields[3]);
    commit.date = std::string(fields[4]);
    if (const auto parsed = st::parse_i64(std::string(fields[5])); parsed.has_value()) {
      commit.timestamp = *parsed;
    }
    commit.refs = split_refs(fields[6]);
    // 父提交：空格分隔的完整 hash。
    std::string_view parents = fields[7];
    while (!parents.empty()) {
      const std::size_t space = parents.find(' ');
      const std::string_view token =
          space == std::string_view::npos ? parents : parents.substr(0, space);
      if (!token.empty()) commit.parents.emplace_back(token);
      if (space == std::string_view::npos) break;
      parents.remove_prefix(space + 1);
    }
    commits.push_back(std::move(commit));
  }
  return commits;
}

/// `git log` 的固定格式串（分页与整段共用一份，改一处即两处）。
///
/// 时间字段用 **`%cd`（提交时间）** 而不是 `%ad`：排序是 `--date-order`（按提交
/// 时间），若列上显示作者时间就会“看着没排好”——`rebase`/`cherry-pick` 保留
/// 作者时间，两者可以差很多天（实测 800 条里 5% 不同）。
constexpr std::string_view kLogFormat =
    "--pretty=format:%H\x1f%h\x1f%s\x1f%an\x1f%cd\x1f%ct\x1f%D\x1f%P";

/// `--date=format:` 的口径（作用于上面的时间字段）。
constexpr std::string_view kDateFormat = "--date=format:%Y-%m-%d %H:%M";

/// 不传 `ref` 时的取数范围：**三个命名空间逐一列出**，不用 `--all`。
///
/// ## 为何不用 `--all`
///
/// `--all` = `refs/*` 全收，**包含 `refs/stash`**。而 stash 在 git 里不是“一条
/// 普通的引用记录”，它是个 **merge 提交**（父 = 当时 HEAD + 当时的 index），
/// 于是日志里会冒出**两行**根本不存在的提交：
///
/// ```text
/// WIP on master: d15b5b1f Merge branch 'master' of ...
/// index on master: d15b5b1f Merge branch 'master' of ...
/// ```
///
/// —— 用户看到的就是“一个 stash 怎么变成了两条提交”，而且它们和真实历史混在
/// 一起、泳道图里还占两条线。
///
/// `--branches --tags --remotes` 是“用户认得的全部历史”：本地分支、标签、
/// 远端跟踪分支都会覆盖，唯独不含 stash 与其它伪引用。
///
/// 为何收成一个函数：`read_commit_page` 与 `read_reachable_hashes` 必须用**同一
/// 个范围口径**——两处各写一遍，迟早一处改了另一处没改（那会让“分页取到 300 条”
/// 与“整段取到 301 条”这类不一致重现）。
void append_ref_scope(std::vector<std::string>& args, const std::string& ref) {
  if (!ref.empty()) {
    args.push_back(ref);
    return;
  }
  args.emplace_back("--branches");
  args.emplace_back("--tags");
  args.emplace_back("--remotes");
}

}  // namespace

auto read_commit_page(const std::string& cwd, const CommitQuery& query) -> CommitPage {
  CommitPage page;
  std::vector<std::string> args{"log", "--no-color", "--date-order"};
  const bool by_path = !query.pathspec.empty();
  if (by_path) args.push_back("--follow");
  if (query.skip > 0U) args.push_back(std::format("--skip={}", query.skip));
  // 多取 1 条判「还有没有下一页」：不这么做就只能猜（或再起一条 count 子进程）。
  // 只在**分页**时多取（`limit == 0` 表示一次读尽，没有"下一页"的概念）。
  if (query.limit > 0U) args.push_back(std::format("--max-count={}", query.limit + 1U));
  args.emplace_back(kLogFormat);
  args.emplace_back(kDateFormat);
  append_ref_scope(args, query.ref);
  if (by_path) {
    args.emplace_back("--");
    args.push_back(query.pathspec);
  }

  const auto out = git(cwd, args);
  if (!out.has_value()) return page;
  page.commits = parse_page(*out);
  if (query.limit > 0U && page.commits.size() > query.limit) {
    page.commits.resize(query.limit);
    page.has_more = true;
  }
  return page;
}

auto read_commits(const std::string& cwd, const CommitQuery& query) -> std::vector<Commit> {
  return read_commit_page(cwd, query).commits;
}

auto read_reachable_hashes(const std::string& cwd, const std::string& ref, std::size_t limit)
    -> std::vector<std::string> {
  std::vector<std::string> args{"rev-list", "--date-order"};
  if (limit > 0U) args.push_back(std::format("-{}", limit));
  append_ref_scope(args, ref);
  const auto out = git(cwd, args);
  if (!out.has_value()) return {};
  std::vector<std::string> hashes;
  for (const std::string_view line : split_lines(*out)) hashes.emplace_back(line);
  return hashes;
}

/// 读一笔提交（`with_patch` 决定要不要 patch 正文）。
///
/// 为何拆成一个实现 + 两个出入口：`read_commit_summary` 曾写成“先调
/// `read_commit_detail` 再把 patch 丢掉”——那样**patch 已经被读进内存了**
///（实测单条 348ms，而批量路径 60 条只要 1428ms，平均 24ms/条）。
/// 不要 patch 就该一开始不传 `-p`。
[[nodiscard]] auto read_commit_impl(const std::string& cwd, const std::string& hash, bool with_patch)
    -> CommitDetail {
  CommitDetail detail;
  detail.hash = hash;
  // 为何只跑一条（2026-11-22）
  //
  // 旧实现是三条：`show --format=%B -s`（提交信息）、`show --numstat --format=`
  // （统计）、`show`（patch）。实测三条各 46~55 ms，而**一条命令就能同时给出三者**：
  //
  // | 参数 | 给出什么 |
  // |---|---|
  // | `--format=%B%x00` | 提交信息（`%B` = 标题+正文），尾部 NUL 当终结符 |
  // | `--numstat` | 逐文件统计（`加\t删\t路径`；重命名是 `0\t0\told => new`）|
  // | `-p` | patch 正文（`detail.patch`）|
  //
  // ⚠ 顺序是**输出顺序**：`%B` 先到（顶上的 NUL 就是它的终点），然后一段空行，
  // 然后 numstat 区，最后 patch。三段的边界靠**第一个 NUL** 与**第一个 `diff --git`**
  // 切：不能按空行切——`--format=` 为空时 git 仍会在 numstat 与 patch 之间插一个
  // 空行，而 numstat 区自己不带前导空行（实测）。
  const auto out = git(cwd, with_patch
                               ? std::vector<std::string>{"show", "--no-color", "--numstat", "-p",
                                                          "--format=%B%x00", hash}
                               : std::vector<std::string>{"show", "--no-color", "--numstat",
                                                          "--format=%B%x00", hash});
  if (!out.has_value()) return detail;
  std::string_view rest = *out;

  // —— ① 提交信息：到第一个 NUL 为止 ——
  const std::size_t nul = rest.find('\0');
  if (nul != std::string_view::npos) {
    detail.message = std::string(rest.substr(0, nul));
    rest.remove_prefix(nul + 1);
  }
  // 去掉尾部的多余空行（`%B` 总以换行结尾，多留几行会让渲染出的布局多一块空白）。
  while (!detail.message.empty() &&
         (detail.message.back() == '\n' || detail.message.back() == '\r')) {
    detail.message.pop_back();
  }

  // —— ② patch 起点：第一个 `diff --git ` 行 ——
  //
  // 为何按行首找而不是 `find("diff --git")`：提交信息里的正文、numstat 里的
  // 路径都可能包含这串字（重命名到名为 `diff --git a` 的文件是真能出现的）。
  std::size_t patch_at = std::string_view::npos;
  {
    std::size_t cursor = 0;
    while (cursor < rest.size()) {
      const std::size_t eol = rest.find('\n', cursor);
      const std::size_t end = eol == std::string_view::npos ? rest.size() : eol;
      if (rest.substr(cursor, end - cursor).starts_with("diff --git ")) {
        patch_at = cursor;
        break;
      }
      if (eol == std::string_view::npos) break;
      cursor = eol + 1;
    }
  }
  const std::string_view stats_text =
      patch_at == std::string_view::npos ? rest : rest.substr(0, patch_at);
  if (patch_at != std::string_view::npos) detail.patch = std::string(rest.substr(patch_at));

  // —— ③ numstat：`3\t1\tsrc/a.cpp`（重命名带 `=>`，按原样显示）——
  for (const std::string_view line : split_lines(stats_text)) {
    const std::size_t tab1 = line.find('\t');
    const std::size_t tab2 = tab1 == std::string_view::npos ? std::string::npos
                                                           : line.find('\t', tab1 + 1);
    if (tab2 == std::string_view::npos) continue;
    const auto added = static_cast<std::size_t>(
        std::max<std::int64_t>(0, st::parse_i64(line.substr(0, tab1)).value_or(0)));
    const auto removed = static_cast<std::size_t>(
        std::max<std::int64_t>(0, st::parse_i64(line.substr(tab1 + 1, tab2 - tab1 - 1)).value_or(0)));
    detail.files.emplace_back(std::string(line.substr(tab2 + 1)), added, removed);
  }
  return detail;
}

auto read_commit_detail(const std::string& cwd, const std::string& hash) -> CommitDetail {
  return read_commit_impl(cwd, hash, /*with_patch=*/true);
}

auto read_commit_summary(const std::string& cwd, const std::string& hash) -> CommitDetail {
  return read_commit_impl(cwd, hash, /*with_patch=*/false);
}

auto read_commit_summaries(const std::string& cwd, std::span<const std::string> hashes)
    -> std::vector<CommitDetail> {
  std::vector<CommitDetail> details;
  if (hashes.empty()) return details;
  // **按传入的 hash 读**（`git show <h1> <h2> …`，一条子进程）。
  //
  // ⚠ 三个错法都实测过：
  // ① `log --numstat -n <N>`：从 HEAD 往回走 N 条，**完全忽略传入的 hash**
  //   （预热的是另一批，用户点第一条就 miss）；
  // ② `log --numstat --no-walk=unsorted`：**不输出 numstat**（stash 提交实测 0 行），
  //   详情栏写着“0 个文件 · （这笔提交没有改动文件）”；
  // ③ `--no-patch`：会把 `--numstat` 一起抑制（两者同属“补丁输出”）。
  // `git show` 多参数正好：只输出给的这些提交、保持顺序、且带 numstat
  //（实测 60 条约 1.0s，与逐条 `git show` 的 ~4s 差 4 倍）。
  //
  // 输出形态（`%x1e` 是记录分隔符——正文里不会出现它；`%B` 是完整提交信息）：
  //   \x1e<hash>\x1f<正文>\n\n<add>\t<del>\t<path>\n…
  // 用 `%x1e` 而不是靠空行分隔：正文本身可以有空行（那是常规写法）。
  std::vector<std::string> args{"show", "--no-color", "--numstat",
                                "--pretty=format:%x1e%H\x1f%B"};
  args.reserve(hashes.size() + 4U);
  for (const std::string& hash : hashes) {
    if (!hash.empty()) args.push_back(hash);
  }
  const auto out = git(cwd, args);
  if (!out.has_value()) return details;

  // 按记录切分（`\x1e` 开头），每段再按 `\x1f` 切成 hash / 正文 + numstat 区。
  const std::string& text = *out;
  std::size_t cursor = 0;
  while (cursor < text.size()) {
    const std::size_t record = text.find('\x1e', cursor);
    if (record == std::string::npos) break;
    const std::size_t next = text.find('\x1e', record + 1);
    const std::string_view body(text.data() + record + 1,
                            (next == std::string::npos ? text.size() : next) - record - 1);
    cursor = next == std::string::npos ? text.size() : next;

    const std::size_t field = body.find('\x1f');
    if (field == std::string_view::npos) continue;
    std::string_view hash = body.substr(0, field);
    std::string_view rest = body.substr(field + 1);
    if (!hash.empty() && hash.back() == '\n') hash.remove_suffix(1);

    // numstat 区：从第一条 `数字\t数字\t` 开始（之前都是正文）。
    // 为何按“行首是 tab 三段式”判：正文里也可能出现 `1\t`，但那不会**同时**
    // 是“行首 + 两个制表符 + 非空路径”。
    CommitDetail detail;
    detail.hash = std::string(hash);
    std::size_t stats_at = std::string_view::npos;
    {
      std::size_t line_begin = 0;
      while (line_begin < rest.size()) {
        const std::size_t eol = rest.find('\n', line_begin);
        const std::size_t line_end = eol == std::string_view::npos ? rest.size() : eol;
        const std::string_view line = rest.substr(line_begin, line_end - line_begin);
        const std::size_t tab1 = line.find('\t');
        const std::size_t tab2 = tab1 == std::string_view::npos ? std::string::npos
                                                               : line.find('\t', tab1 + 1);
        if (tab2 != std::string::npos && tab1 > 0U && tab2 > tab1 + 1U) {
          stats_at = line_begin;
          break;
        }
        if (eol == std::string_view::npos) break;
        line_begin = eol + 1;
      }
    }
    const std::string_view message =
        stats_at == std::string_view::npos ? rest : rest.substr(0, stats_at);
    detail.message = std::string(message);
    // 去掉尾部空行（`%B` 总以换行结尾，留着会让渲染多一块空白）。
    while (!detail.message.empty() &&
           (detail.message.back() == '\n' || detail.message.back() == '\r')) {
      detail.message.pop_back();
    }
    if (stats_at != std::string_view::npos) {
      for (const std::string_view line : split_lines(rest.substr(stats_at))) {
        const std::size_t tab1 = line.find('\t');
        const std::size_t tab2 = tab1 == std::string_view::npos ? std::string::npos
                                                               : line.find('\t', tab1 + 1);
        if (tab2 == std::string_view::npos) continue;
        const auto added = static_cast<std::size_t>(
            std::max<std::int64_t>(0, st::parse_i64(line.substr(0, tab1)).value_or(0)));
        const auto removed = static_cast<std::size_t>(std::max<std::int64_t>(
            0, st::parse_i64(line.substr(tab1 + 1, tab2 - tab1 - 1)).value_or(0)));
        detail.files.emplace_back(std::string(line.substr(tab2 + 1)), added, removed);
      }
    }
    details.push_back(std::move(detail));
  }
  return details;
}

}  // namespace st::git
