#include "st/core/thread_pool.hpp"
#include <thread>
#include <stop_token>
#include <mutex>

namespace st {

auto hardware_concurrency() noexcept -> std::size_t {
  const unsigned detected = std::thread::hardware_concurrency();
  return detected == 0U ? 4U : static_cast<std::size_t>(detected);
}

#if defined(__wasi__)
// WASI 非 threads 目标：`std::thread` 的构造函数会失败（`__libcpp_thread_create`
// 返回 EMSGSIZE），所以不能起任何工作线程。`submit()` 已在头里改成“当前线程直接执行”，
// 这里只需把构造/析构/入队做成无害的空实现（协议面保留，语义单线程）。

ThreadPool::ThreadPool(std::size_t threads) { (void)threads; }

ThreadPool::~ThreadPool() = default;

void ThreadPool::enqueue(MoveOnlyFunction<void()> job) { (void)job; }

void ThreadPool::worker_loop(std::stop_token token) { (void)token; }

void ThreadPool::wait_idle() {}

#else   // !defined(__wasi__)

ThreadPool::ThreadPool(std::size_t threads) {
  if (threads == 0) threads = hardware_concurrency();
  workers_.reserve(threads);
  for (std::size_t index = 0; index < threads; ++index) {
    workers_.emplace_back([this](std::stop_token token) { worker_loop(token); });
  }
}

ThreadPool::~ThreadPool() {
  for (auto& worker : workers_) worker.request_stop();
  cv_.notify_all();
}

void ThreadPool::enqueue(MoveOnlyFunction<void()> job) {
  {
    const std::scoped_lock lock(mutex_);
    jobs_.push(std::move(job));
  }
  cv_.notify_one();
}

void ThreadPool::worker_loop(std::stop_token token) {
  while (true) {
    MoveOnlyFunction<void()> job;
    {
      std::unique_lock lock(mutex_);
      cv_.wait(lock, token, [this] { return !jobs_.empty(); });
      if (jobs_.empty()) return;  // 已请求停止且无待处理任务
      job = std::move(jobs_.front());
      jobs_.pop();
      ++active_;
    }
    job();
    {
      const std::scoped_lock lock(mutex_);
      --active_;
      if (jobs_.empty() && active_ == 0) idle_cv_.notify_all();
    }
  }
}

void ThreadPool::wait_idle() {
  std::unique_lock lock(mutex_);
  idle_cv_.wait(lock, [this] { return jobs_.empty() && active_ == 0; });
}

#endif  // defined(__wasi__)

}  // namespace st
