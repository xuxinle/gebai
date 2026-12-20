#include "st/core/thread_role.hpp"

#include <atomic>
#include <format>

#include "st/core/log.hpp"

namespace st::thread_role {

namespace {

// lint-allow: L8 线程角色是**进程级基础设施**：是否主线程/是否帧内是进程内单一事实，
// 阻塞计数也必须跨线程汇总（后台线程也能调 report_blocking），按设计不注入 Context。
// 与 log.cpp / memory_budget.cpp 的进程级设施同一类别。

/// 当前线程是否被标记为 UI 主线程。
thread_local bool g_is_ui_thread = false;
/// 当前线程是否处在 `Application::tick()` 之内。
thread_local bool g_in_frame = false;
/// 进程内是否有人标记过（`std::atomic<bool>`，后台线程也可读）。
std::atomic<bool> g_ui_thread_known{false};

/// 告警累计（跨线程写：UI 线程只写自己那一路，但为了不引入竞态用 atomic）。
std::atomic<std::uint64_t> g_blocking_count{0};
/// 最大阻塞耗时（毫秒 × 1000 取整当 uint64 位模式存取——避免 atomic<double> 的
/// 无障碍性担忧；本机 MSVC/GCC/Clang 都支持 atomic<double>，但整数更省心）。
std::atomic<std::uint64_t> g_blocking_max_micros{0};

}  // namespace

void mark_ui_thread() noexcept {
  g_is_ui_thread = true;
  g_ui_thread_known.store(true, std::memory_order_release);
}

auto is_ui_thread() noexcept -> bool { return g_is_ui_thread; }

auto ui_thread_known() noexcept -> bool { return g_ui_thread_known.load(std::memory_order_acquire); }

void set_in_frame(bool value) noexcept { g_in_frame = value; }

auto in_frame() noexcept -> bool { return g_in_frame; }

void report_blocking(const char* what, const char* target, double elapsed_ms) noexcept {
  if (!g_is_ui_thread || !g_in_frame) return;
  if (elapsed_ms < kBlockingWarnMs) return;
  const std::uint64_t count = g_blocking_count.fetch_add(1, std::memory_order_relaxed) + 1;
  const auto micros = static_cast<std::uint64_t>(elapsed_ms * 1000.0);
  std::uint64_t seen = g_blocking_max_micros.load(std::memory_order_relaxed);
  while (micros > seen &&
         !g_blocking_max_micros.compare_exchange_weak(seen, micros, std::memory_order_relaxed)) {
  }
  // 前 8 次逐条打（现场取证要看到是哪一次），之后每 64 次打一条汇总——
  // 否则一个每帧都阻塞的写法会把日志刷爆（实测：日志系统每秒能写几万行）。
  if (count <= 8 || (count % 64) == 0) {
    ST_LOG_WARN("[blocking] UI 线程在帧内同步阻塞 {}ms：{} {}（累计第 {} 次）",
                elapsed_ms, what, target != nullptr ? target : "", count);
  }
}

auto blocking_stats() noexcept -> BlockingStats {
  return BlockingStats{
      .count = g_blocking_count.load(std::memory_order_relaxed),
      .max_ms = static_cast<double>(g_blocking_max_micros.load(std::memory_order_relaxed)) /
                1000.0,
  };
}

void reset_blocking_stats() noexcept {
  g_blocking_count.store(0, std::memory_order_relaxed);
  g_blocking_max_micros.store(0, std::memory_order_relaxed);
}

}  // namespace st::thread_role
