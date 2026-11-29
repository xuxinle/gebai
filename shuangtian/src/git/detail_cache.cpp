/// 提交详情的 LRU 缓存。设计取舍见 `st/git/detail_cache.hpp` 的头注释。

#include "st/git/detail_cache.hpp"

#include <format>
#include <list>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace st::git {

DetailCache::DetailCache(std::size_t capacity)
    : capacity_(capacity == 0U ? kDefaultCapacity : capacity) {}

auto DetailCache::make_key(const std::string& cwd, const std::string& hash) -> std::string {
  // `\0` 既不在 POSIX 路径里也不在 Windows 路径里，所以这个拼接无歧义。
  std::string key;
  key.reserve(cwd.size() + 1U + hash.size());
  key.append(cwd);
  key.push_back('\0');
  key.append(hash);
  return key;
}

auto DetailCache::get_or_load(const std::string& cwd, const std::string& hash) -> CommitDetail {
  const std::string key = make_key(cwd, hash);
  {
    const std::lock_guard<std::mutex> guard(mutex_);
    if (const auto found = entries_.find(key); found != entries_.end()) {
      ++hits_;
      touch_locked(key);
      return found->second.first;   // 拷贝：锁释放后条目可能被别的线程淘汰
    }
    ++misses_;
  }
  // ⚠ **不持锁**读 git：一条 `git show` 几十毫秒，持锁会让并发的预取/点击全排队。
  CommitDetail detail = read_commit_detail(cwd, hash);
  {
    const std::lock_guard<std::mutex> guard(mutex_);
    // 期间可能已被别的线程填进来：那就不用再插（保留先到的，避免覆盖成同一份）。
    if (const auto found = entries_.find(key); found != entries_.end()) {
      touch_locked(key);
      return found->second.first;
    }
    entries_.emplace(key, std::make_pair(detail, order_.insert(order_.end(), key)));
    evict_locked();
    return detail;   // 返回本地这份（比再查一次表更省，且语义相同）
  }
}

auto DetailCache::peek(const std::string& cwd, const std::string& hash) const
    -> std::optional<CommitDetail> {
  const std::string key = make_key(cwd, hash);
  const std::lock_guard<std::mutex> guard(mutex_);
  if (const auto found = entries_.find(key); found != entries_.end()) {
    return found->second.first;
  }
  return std::nullopt;
}

void DetailCache::put(const std::string& cwd, const std::string& hash, CommitDetail detail) {
  const std::string key = make_key(cwd, hash);
  const std::lock_guard<std::mutex> guard(mutex_);
  if (const auto found = entries_.find(key); found != entries_.end()) {
    found->second.first = std::move(detail);
    touch_locked(key);
    return;
  }
  entries_.emplace(key, std::make_pair(std::move(detail), order_.insert(order_.end(), key)));
  evict_locked();
}

auto DetailCache::contains(const std::string& cwd, const std::string& hash) const -> bool {
  const std::string key = make_key(cwd, hash);
  const std::lock_guard<std::mutex> guard(mutex_);
  return entries_.contains(key);
}

void DetailCache::clear() {
  const std::lock_guard<std::mutex> guard(mutex_);
  order_.clear();
  entries_.clear();
}

void DetailCache::set_capacity(std::size_t capacity) {
  const std::lock_guard<std::mutex> guard(mutex_);
  capacity_ = capacity == 0U ? kDefaultCapacity : capacity;
  evict_locked();
}

auto DetailCache::capacity() const -> std::size_t {
  const std::lock_guard<std::mutex> guard(mutex_);
  return capacity_;
}

auto DetailCache::size() const -> std::size_t {
  const std::lock_guard<std::mutex> guard(mutex_);
  return entries_.size();
}

auto DetailCache::hits() const -> std::size_t {
  const std::lock_guard<std::mutex> guard(mutex_);
  return hits_;
}

auto DetailCache::misses() const -> std::size_t {
  const std::lock_guard<std::mutex> guard(mutex_);
  return misses_;
}

void DetailCache::reset_stats() noexcept {
  // `noexcept` 却在里面加锁：`lock_guard` 的构造可能抛 `system_error`——
  // 但那意味着互斥量本身坏了（进程已不可用），所以这里沿用“终止”语义。
  const std::lock_guard<std::mutex> guard(mutex_);
  hits_ = 0;
  misses_ = 0;
}

void DetailCache::touch_locked(const std::string& key) {
  const auto found = entries_.find(key);
  if (found == entries_.end()) return;
  // `splice` 是 O(1)（只改链表指针），且不失效其它迭代器。
  order_.splice(order_.end(), order_, found->second.second);
}

void DetailCache::evict_locked() {
  while (entries_.size() > capacity_ && !order_.empty()) {
    const std::string oldest = order_.front();
    entries_.erase(oldest);
    order_.pop_front();
  }
}

}  // namespace st::git
