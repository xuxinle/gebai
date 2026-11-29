/// 提交详情 LRU 缓存（`st::git::DetailCache`）：命中、淘汰顺序、容量、key 隔离。
///
/// ## 为何这些判据值得钉住
///
/// 缓存的三类错都**不会报错**，只会“变慢”或“给了错的内容”：
///
/// 1. **淘汰顺序错**（FIFO 冒充 LRU）——用户反复点同两条时每次 miss，界面一下一下地顿。
///    判据是“A→B→A→C”之后 A 必须还在（FIFO 会把 A 挤掉）。
/// 2. **key 不带仓库**——同一 hash 在另一个仓库里被误命中（SHA-1 碰撞虽极罕见，
///    但“换个工作区读到上一个仓库的提交正文”是无法自证的错误）。
/// 3. **容量不生效**——内存只涨不落。
///
/// 判据全部走**可数的统计**（`hits`/`misses`/`size`），不靠时间也不靠内存采样：
/// 缓存命中是“有没有起子进程”，而子进程次数就是可数的。
#include <format>
#include <string>
#include <thread>
#include <vector>

#include "st/core/fs.hpp"
#include "st/core/log.hpp"
#include "st/core/process.hpp"
#include "st/core/string.hpp"
#include "st/test/test.hpp"

#include "st/git/detail_cache.hpp"

namespace {

/// 造一个临时仓库（两次提交，内容不同）。
[[nodiscard]] auto make_repo(const std::string& root) -> bool {
  const auto git = [&](std::vector<std::string> args) -> bool {
    st::process::Options options;
    options.cwd = root;
    std::vector<std::string> full{"-c", "core.quotepath=false", "-c", "user.email=t@t", "-c",
                                  "user.name=t"};
    full.insert(full.end(), args.begin(), args.end());
    const auto result = st::process::run("git", full, options);
    return result.has_value() && result->exit_code == 0;
  };
  if (!git({"init", "-q", "--template=", "."})) return false;
  if (!st::fs::write_text(root + "/a.txt", "one\n").has_value()) return false;
  if (!git({"add", "."})) return false;
  if (!git({"commit", "-qm", "first: 正文一"})) return false;
  if (!st::fs::write_text(root + "/a.txt", "one\ntwo\n").has_value()) return false;
  if (!git({"add", "."})) return false;
  return git({"commit", "-qm", "second: 正文二"});
}

}  // namespace

/// 默认容量是 100（并如实报出）。
ST_TEST(detail_cache_default_capacity_is_one_hundred) {
  st::git::DetailCache cache;
  ST_CHECK_EQ(cache.capacity(), static_cast<std::size_t>(100));
  ST_CHECK_EQ(cache.size(), static_cast<std::size_t>(0));
  ST_CHECK_EQ(cache.hits(), static_cast<std::size_t>(0));
  ST_CHECK_EQ(cache.misses(), static_cast<std::size_t>(0));
  // 容量 0 归一成默认值（`set_capacity(0)` 不该把缓存变成不缓存）。
  cache.set_capacity(0);
  ST_CHECK_EQ(cache.capacity(), static_cast<std::size_t>(100));
}

/// **LRU 语义**：命中会把条目移到队尾，于是“反复点同几条”不会互相挤掉。
///
/// 序列（容量 2）：put A、put B → `peek A`（不改顺序，但 `put A` 会）：
/// 这里用 `put` 模拟“重新装载”，焦点是**淘汰发生在容量溢出时**。
ST_TEST(detail_cache_evicts_least_recently_used) {
  st::git::DetailCache cache(2);
  const auto detail = [](std::string message) {
    st::git::CommitDetail value;
    value.message = std::move(message);
    return value;
  };
  cache.put("repo", "A", detail("A"));
  cache.put("repo", "B", detail("B"));
  ST_CHECK_EQ(cache.size(), static_cast<std::size_t>(2));

  // 重新 put A：它成为最近使用，B 变成“最久未用”。
  cache.put("repo", "A", detail("A2"));
  cache.put("repo", "C", detail("C"));   // 溢出 → 淘汰 B
  ST_CHECK_EQ(cache.size(), static_cast<std::size_t>(2));
  ST_CHECK(cache.contains("repo", "A"));
  ST_CHECK(cache.contains("repo", "C"));
  ST_CHECK(!cache.contains("repo", "B"));
  // 覆盖生效（A 的正文是新的那份）。
  ST_CHECK_EQ(cache.peek("repo", "A").value().message, std::string("A2"));
}

/// **命中 = 不起子进程**：同一条提交第二次读，统计上必须是 hits 涨、misses 不涨。
///
/// 这条是缓存的存在意义本身：`read_commit_detail` 起 `git show`，实测 46~99 ms；
/// 而用户“点开 A → 点回 B → 再点 A”的第三下必须零等待。
ST_TEST(detail_cache_second_read_is_a_hit) {
  const auto temp = st::fs::make_temp_dir("st_detail_cache");
  ST_REQUIRE(temp.has_value());
  const std::string repo = *temp;
  ST_REQUIRE(make_repo(repo));

  st::git::DetailCache cache;
  const st::git::CommitDetail first = cache.get_or_load(repo, "HEAD");
  ST_CHECK(!first.message.empty());
  ST_CHECK_EQ(cache.misses(), static_cast<std::size_t>(1));
  ST_CHECK_EQ(cache.hits(), static_cast<std::size_t>(0));

  // 第二次：命中（不再起子进程）。
  const st::git::CommitDetail second = cache.get_or_load(repo, "HEAD");
  ST_CHECK_EQ(cache.hits(), static_cast<std::size_t>(1));
  ST_CHECK_EQ(cache.misses(), static_cast<std::size_t>(1));
  ST_CHECK_EQ(second.message, first.message);
  ST_CHECK(!second.files.empty());
}

/// **key 带仓库**：同一个 hash 串在两个仓库里互不命中。
ST_TEST(detail_cache_key_includes_repository) {
  st::git::DetailCache cache;
  st::git::CommitDetail detail;
  detail.message = "from repo A";
  cache.put("repoA", "same-hash", detail);
  ST_CHECK(cache.contains("repoA", "same-hash"));
  ST_CHECK(!cache.contains("repoB", "same-hash"));
  // `clear` 之后彻底没有（切工作区走这条）。
  cache.clear();
  ST_CHECK(!cache.contains("repoA", "same-hash"));
  ST_CHECK_EQ(cache.size(), static_cast<std::size_t>(0));
  // 统计**不随 clear 归零**（那是 `reset_stats` 的事）。
  cache.reset_stats();
  ST_CHECK_EQ(cache.hits(), static_cast<std::size_t>(0));
}

/// 容量收缩会立即按 LRU 淘汰。
ST_TEST(detail_cache_shrink_evicts_immediately) {
  st::git::DetailCache cache(4);
  for (int index = 0; index < 4; ++index) {
    st::git::CommitDetail detail;
    detail.message = std::format("m{}", index);
    cache.put("repo", std::format("h{}", index), detail);
  }
  ST_CHECK_EQ(cache.size(), static_cast<std::size_t>(4));
  cache.set_capacity(2);
  ST_CHECK_EQ(cache.size(), static_cast<std::size_t>(2));
  // 留下的是**最近**两条（h2/h3）。
  ST_CHECK(!cache.contains("repo", "h0"));
  ST_CHECK(!cache.contains("repo", "h1"));
  ST_CHECK(cache.contains("repo", "h2"));
  ST_CHECK(cache.contains("repo", "h3"));
}

/// 并发读取不崩、不重复装载同一份内容（预取在工作线程、点击在主线程）。///
/// 判据取“结果正确 + 统计自洽”，不追求“只装载一次”（那需要持锁跑 git，
/// 与“不持锁读”的取舍相反；重复装载一份无副作用，只多一点耗时）。
ST_TEST(detail_cache_concurrent_reads_are_safe) {
  const auto temp = st::fs::make_temp_dir("st_detail_cache_mt");
  ST_REQUIRE(temp.has_value());
  const std::string repo = *temp;
  ST_REQUIRE(make_repo(repo));

  st::git::DetailCache cache(8);
  std::vector<std::string> messages(4);
  std::vector<std::thread> threads;
  threads.reserve(messages.size());
  for (std::size_t index = 0; index < messages.size(); ++index) {
    threads.emplace_back([&cache, &messages, &repo, index] {
      const st::git::CommitDetail detail = cache.get_or_load(repo, "HEAD");
      messages[index] = detail.message;
    });
  }
  for (auto& thread : threads) thread.join();
  for (const std::string& message : messages) {
    ST_CHECK(!message.empty());
    ST_CHECK_EQ(message, messages.front());
  }
  st::log::out("[detail_cache] 并发读：hits={} misses={} size={}\n", cache.hits(), cache.misses(),
               cache.size());
  ST_CHECK(cache.hits() + cache.misses() >= messages.size());
  ST_CHECK_EQ(cache.size(), static_cast<std::size_t>(1));
}

/// **批量读摘要只读传入的那些提交**（不是“从 HEAD 往回取 N 条”）。
///
/// ## 这条用例的来历（实测缺陷）
///
/// 预加载的实现曾写成 `git log --numstat -n N`——那会从 **HEAD 往回走 N 条**，
/// 完全忽略调用方给的那批 hash。于是“已预热 60 条”的日志明明打印了，
/// 用户点列表第一条却 miss（实测 `detail=383ms hit=no`）。
/// 现在用 `--no-walk=unsorted`，并且**按 hash 校验**：只要返回里混进了非传入
/// 的提交，这条就红。
///
/// ⚠ 登记为**慢用例**：它真建仓库、跑十几个 `git` 子进程（实测 5.8s），
/// 而默认软超时是 10s——在并发分片时会偶发报“超时”（那是机器忙，不是被测逻辑错）。
ST_TEST_WITH_TIMEOUT_SLOW(detail_prefetch_reads_exactly_the_given_commits, 60000) {
  const auto temp = st::fs::make_temp_dir("st_prefetch_targets");
  ST_REQUIRE(temp.has_value());
  const std::string repo = *temp;
  ST_REQUIRE(make_repo(repo));

  // 造一个**非 HEAD 祖先**的提交（旁支）：它不在 HEAD 的线性历史里，
  // 所以“按 HEAD 往回取 N 条”的实现肯定读不到它。
  st::process::Options options;
  options.cwd = repo;
  const auto run = [&](std::vector<std::string> args) -> std::string {
    std::vector<std::string> full{"-c", "user.email=t@t", "-c", "user.name=t"};
    full.insert(full.end(), args.begin(), args.end());
    const auto result = st::process::run("git", full, options);
    // ⚠ `stdout_text` 通常带**末尾换行**；直接拿去做 `rev-parse HEAD` 的 hash
    // 会多一个 `\n`，传给 `git log` 就成了“未知修订”。
    return result.has_value() ? std::string(st::trim(result->stdout_text)) : std::string{};
  };
  run({"checkout", "-q", "-b", "side"});
  ST_REQUIRE(st::fs::write_text(repo + "/side.txt", "side\n").has_value());
  run({"add", "."});
  run({"commit", "-qm", "side: 旁支正文"});
  const std::string side_hash = run({"rev-parse", "HEAD"});
  ST_REQUIRE(!side_hash.empty());
  // 回到主线再前进一步（HEAD 就与 side 分叉了）。
  run({"checkout", "-q", "master"});
  if (run({"rev-parse", "--verify", "--quiet", "master"}).empty()) {
    run({"checkout", "-q", "main"});
  }
  ST_REQUIRE(st::fs::write_text(repo + "/main.txt", "main\n").has_value());
  run({"add", "."});
  run({"commit", "-qm", "main: 主线正文"});

  // **造一个合并提交**（两个 parent）。它才是真正能分辨实现对错的那一笔：
  // 实测 `git log --numstat --no-walk` 对合并提交**输出 0 行 numstat**，
  // 而 `git show` 会给出完整清单。没有这一笔的用例对两种实现都是绿的。
  run({"merge", "-q", "--no-ff", "--no-edit", "-m", "merge: 合并旁支", "side"});
  const std::string merge_hash = run({"rev-parse", "HEAD"});
  ST_REQUIRE(!merge_hash.empty());
  ST_REQUIRE(merge_hash.size() >= 40U);   // 完整 hash（不是短写法）

  // 只传旁支那一笔（它**不在**当前 HEAD 的祖先链上）。
  std::vector<std::string> wanted{side_hash};
  const std::vector<st::git::CommitDetail> details = st::git::read_commit_summaries(repo, wanted);
  ST_REQUIRE(details.size() == static_cast<std::size_t>(1));
  ST_CHECK_EQ(details.front().hash, side_hash);
  ST_CHECK(details.front().message.find("旁支正文") != std::string::npos);
  // **文件统计必须非空**：`log --no-walk` 不输出 numstat（踩过：详情栏写“0 个文件”、
  // “这笔提交没有改动文件”），而状态栏却说“已预热 60 条”。批量的正确手段是
  // `git show <h1> <h2> …`。
  ST_CHECK(!details.front().files.empty());
  ST_CHECK(details.front().patch.empty());          // 摘要不带 patch

  // ——**合并提交**：这条才是能分辨两种实现的那一半——
  //
  // `git log --numstat --no-walk` 对**合并提交**输出 0 行 numstat（实测），
  // 而 `git show` 给出完整清单。没有这一条时，把实现改回 `--no-walk` 仍是绿的
  //（实测逆向验证失败过一轮，就因为场景里没有合并提交）。
  std::vector<std::string> merge_wanted{merge_hash};
  const std::vector<st::git::CommitDetail> merged =
      st::git::read_commit_summaries(repo, merge_wanted);
  ST_REQUIRE(merged.size() == static_cast<std::size_t>(1));
  ST_CHECK_EQ(merged.front().hash, merge_hash);
  st::log::out("[commit] 合并提交的文件数={}\n", merged.front().files.size());
  ST_CHECK(!merged.front().files.empty());
}

