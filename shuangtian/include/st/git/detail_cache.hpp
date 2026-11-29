#pragma once

/// @file detail_cache.hpp
/// @brief 提交详情的 **LRU 缓存**：点来点去不重复起 `git show`。
///
/// ## 为什么详情值得单独缓存
///
/// 列表读的是一行几十字节的元信息，而**详情**是重量级的：一条 `git show` 同时给出
/// 提交正文、逐文件增减统计与整段 patch（一个提交的 patch 可以几 MB），实测单次
/// 46~99 ms。而用户看历史的动作模式恰恰是**反复点同几条**：点开 A 看改动、
/// 点回 B 对比、再点 A 核对——每次点击都重跑一条子进程，界面就会一下一下地顿。
///
/// ## 为什么按 hash 缓存是**天生安全**的
///
/// git 对象按内容寻址：**同一个 hash 的内容永不改变**。`amend` / `rebase` /
/// `commit --fixup` 都会产生**新的 hash**，于是不会读到“被改过的旧提交”。
/// 唯一会变的是 ref（分支指向谁）——而详情只认 hash，不认 ref，所以不受影响。
/// 这条性质是本缓存不需要任何失效策略的根据（也是“缓存 key 用 hash 而不是
/// 行号/ref”的理由：行号会随续读与过滤漂移，ref 会移动）。
///
/// ## LRU 而不是 FIFO
///
/// 点击是**局部性很强**的访问模式（在上面那串“A→B→A”里，A 必须活下来）。
/// FIFO 在容量满时会把最老的 A 先淘汰，于是“来回点两条”变成**每次都 miss**；
/// LRU 把命中的条目移到队尾，A 就一直活着。实测 100 条容量下，一个
/// 200 条历史的来回点击几乎全命中。
///
/// ## 线程安全（预加载要用）
///
/// 典型用法是**后台预取 + 主线程读取**：刷新日志后在工作线程把“最近 N 条”的详情
/// 填进缓存（见 gbcode 的 `prefetch_recent_details`），用户点的第一条就已经命中。
/// 所以全部公开方法都持内部互斥量。
///
/// ⚠ 由此 `get_or_load` **返回值**而不是引用：引用在锁释放后可能被别的线程淘汰
/// 掉（`unordered_map` 的节点地址稳定，但被 erase 的节点会悬空）。拷贝一条
/// `CommitDetail`（正文 + 统计）是几十微秒量级，与省掉的 46~99 ms 子进程相比
/// 不是一个量级的问题。
///
/// ## 缓存什么由调用方决定
///
/// `put` 存什么，`get_or_load` 就返回什么。gbcode 只缓存**正文 + 逐文件统计**
/// （把 `patch` 清空后放入）——它的“看具体改动”走的是 `git diff` 两端比较，
/// 不用这里那条整段 patch 文本，而 patch 是详情里最占内存的部分。

#include <cstddef>
#include <list>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

#include "st/git/commit.hpp"

namespace st::git {

/// 提交详情的 LRU 缓存（**默认容量 100**）。
///
/// 用法：
/// ```cpp
/// st::git::DetailCache cache;                    // 默认 100 条
/// const auto detail = cache.get_or_load(cwd, hash);   // 命中零子进程
/// cache.put(cwd, hash, detail);                  // 预取回来的直接放进去
/// ```
class DetailCache {
 public:
  /// 默认容量：100 条。
  ///
  /// 为何是 100：一条详情含正文与逐文件统计（几十 KB 量级），100 条在几 MB；
  /// 而用户“来回对比的几条”通常不超过十几条——100 给了足够余量又不吃内存。
  static constexpr std::size_t kDefaultCapacity = 100;

  explicit DetailCache(std::size_t capacity = kDefaultCapacity);
  DetailCache(const DetailCache&) = delete;
  auto operator=(const DetailCache&) -> DetailCache& = delete;

  /// 取详情：命中直接返回（**不发子进程**）；未命中则读 git 并放进缓存。
  ///
  /// 未命中时**不持锁跑 git**：一条 `git show` 要几十毫秒，持锁会让并发的
  /// 预取/点击全部排队（而那正是“后台预取把界面卡住”的成因）。
  [[nodiscard]] auto get_or_load(const std::string& cwd, const std::string& hash)
      -> CommitDetail;

  /// 只查不读（命中时返回拷贝，未命中返回 `nullopt`；不改变 LRU 顺序与统计）。
  [[nodiscard]] auto peek(const std::string& cwd, const std::string& hash) const
      -> std::optional<CommitDetail>;

  /// 直接放入一条（已有则覆盖并移到队尾）。
  void put(const std::string& cwd, const std::string& hash, CommitDetail detail);

  /// 是否已有（不改变 LRU 顺序）。
  [[nodiscard]] auto contains(const std::string& cwd, const std::string& hash) const -> bool;

  /// 清空（切工作区时调）。**不清统计**（`reset_stats` 单独清）。
  void clear();

  /// 容量（改小会立即按 LRU 淘汰到新容量）。
  void set_capacity(std::size_t capacity);
  [[nodiscard]] auto capacity() const -> std::size_t;
  [[nodiscard]] auto size() const -> std::size_t;

  /// 命中/未命中计数（诊断与用例断言用）。
  [[nodiscard]] auto hits() const -> std::size_t;
  [[nodiscard]] auto misses() const -> std::size_t;
  void reset_stats() noexcept;

 private:
  /// 缓存 key：`cwd + '\0' + hash`（`\0` 不可能出现在路径里——POSIX 与 Windows
  /// 路径都不允许空字节，所以拼接无歧义；用 `:` 或 `|` 会有歧义）。
  [[nodiscard]] static auto make_key(const std::string& cwd, const std::string& hash)
      -> std::string;
  /// 把 `key` 移到队尾（= 最近使用）。调用方须已持锁。
  void touch_locked(const std::string& key);
  /// 按容量淘汰队首（最久未用）。调用方须已持锁。
  void evict_locked();

  mutable std::mutex mutex_{};
  std::size_t capacity_{kDefaultCapacity};
  /// LRU 顺序：**队首最旧、队尾最新**（`list::splice` 是 O(1)）。
  std::list<std::string> order_{};
  std::unordered_map<std::string, std::pair<CommitDetail, std::list<std::string>::iterator>>
      entries_{};
  std::size_t hits_{0};
  std::size_t misses_{0};
};

}  // namespace st::git
