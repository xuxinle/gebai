#pragma once

/// 线程池（`std::jthread` + 协作式停止）。用于构建并行化与运行时后台任务。
/// 约定（`CONVENTIONS.md` §3.5）：线程一律 `std::jthread`（自动 join + `stop_token`），
/// 互斥一律 RAII（`std::scoped_lock`/`lock_guard`），禁手动 lock/unlock 与 detach。

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <queue>
#include <stop_token>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "st/core/move_only_function.hpp"

namespace st {

class ThreadPool {
 public:
  /// `threads == 0` 时取硬件并发数（至少 1）。
  explicit ThreadPool(std::size_t threads = 0);
  ~ThreadPool();

  ThreadPool(const ThreadPool&) = delete;
  auto operator=(const ThreadPool&) -> ThreadPool& = delete;
  ThreadPool(ThreadPool&&) = delete;
  auto operator=(ThreadPool&&) -> ThreadPool& = delete;

  /// 提交任务，返回 future（`Result` 语义的任务由调用方自行承载错误）。
  ///
  /// 任务队列用的是 `st::MoveOnlyFunction<void()>`（只可移动）而**不是** `std::function`：
  /// 后者要求可拷贝，于是捕获了 `unique_ptr` 的任务只能绕着走（`shared_ptr` 包一层）；
  /// 线程池本就只把任务**移动**进队列再移动出来，并不需要拷贝能力。
  /// 注：`<move_only_function>` 没有独立头（在 `<functional>` 里，`pch.hpp` 已注释这一点）；
  /// 而 **libc++ 没有 `std::move_only_function`**（wasi-sdk 35 / llvm 23），
  /// 故统一走 `st::MoveOnlyFunction`（有则别名标准版、无则最小替身，见那个头）。
  template <class Fn>
  auto submit(Fn&& fn) -> std::future<std::invoke_result_t<Fn>> {
    using R = std::invoke_result_t<Fn>;
    auto task = std::make_shared<std::packaged_task<R()>>(std::forward<Fn>(fn));
    auto future = task->get_future();
#if defined(__wasi__)
    // WASI（非 threads 目标）：**不能建 std::thread**（`__libcpp_thread_create` 返回
    // EMSGSIZE → `std::system_error`）。降级为“当前线程立即执行”：语义上的并行退化为串行，
    // 但调用方（submit + future.get）能照常拿到结果。`thread_count()` 恒为 1。
    (*task)();
#else
    enqueue([task]() { (*task)(); });
#endif
    return future;
  }

  /// 并行执行 [0, count) 区间（按线程数分块）；返回各自结果（异常不允许逃逸：任务内需自行处理错误）。
  template <class Fn>
  void parallel_for(std::size_t count, Fn&& fn) {
    if (count == 0) return;
    const std::size_t workers = std::min(thread_count(), count);
    if (workers <= 1) {
      for (std::size_t i = 0; i < count; ++i) fn(i);
      return;
    }
    std::vector<std::future<void>> futures;
    futures.reserve(workers);
    const std::size_t chunk = (count + workers - 1) / workers;
    for (std::size_t w = 0; w < workers; ++w) {
      const std::size_t begin = w * chunk;
      const std::size_t end = std::min(begin + chunk, count);
      if (begin >= end) break;
      futures.push_back(submit([&fn, begin, end]() {
        for (std::size_t i = begin; i < end; ++i) fn(i);
      }));
    }
    for (auto& future : futures) future.get();
  }

  [[nodiscard]] auto thread_count() const noexcept -> std::size_t {
#if defined(__wasi__)
    return 1;   // WASI 非 threads 目标：单线程执行（见 submit）
#else
    return workers_.size();
#endif
  }
  /// 等待队列清空（不保证任务已完全结束，仅表示已分发完毕）。
  void wait_idle();

 private:
  /// 任务类型：只可移动（见 `submit` 的注释）。
  using Job = MoveOnlyFunction<void()>;
  void enqueue(Job job);
  void worker_loop(std::stop_token token);

  std::mutex mutex_{};
  std::condition_variable_any cv_{};
  std::condition_variable idle_cv_{};
  std::queue<Job> jobs_{};
#if !defined(__wasi__)
  // WASI 单线程降级下 `wait_idle`/`worker_loop` 不参与，`active_` 会被判 unused-private-field。
  std::size_t active_{0};
#endif
  std::vector<std::jthread> workers_{};
};

/// 硬件并发数（检测失败返回 4）。
[[nodiscard]] auto hardware_concurrency() noexcept -> std::size_t;

}  // namespace st
