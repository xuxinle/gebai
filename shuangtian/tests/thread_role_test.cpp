// 线程角色与主线程阻塞告警（`st/core/thread_role.hpp`）。
//
// 这组用例钉住两件事：
// ① **非帧内 / 非 UI 线程的阻塞不告警**——否则每个 CLI 工具/单测里的 `process::run`
//    都会刷日志，规则两天后就会被人整体关掉；
// ② **帧内且 UI 线程上确实会告警**——否则那个机制是空转（“恒绿的测试”）；
// ③ 阈值与累计统计（`blocking_stats`）的口径。
#include <chrono>
#include <thread>

#include "st/core/thread_role.hpp"
#include "st/core/time.hpp"
#include "st/core/wait.hpp"
#include "st/test/test.hpp"

namespace {

/// 复位计数的 RAII：每条用例前后各自干净（`blocking_stats` 是进程级）。
struct ResetGuard {
  ResetGuard() { st::thread_role::reset_blocking_stats(); }
  ~ResetGuard() { st::thread_role::reset_blocking_stats(); }
};

}  // namespace

ST_TEST(thread_role_frame_scope_round_trips) {
  ST_CHECK(!st::thread_role::in_frame());
  {
    st::thread_role::FrameScope scope;
    ST_CHECK(st::thread_role::in_frame());
  }
  ST_CHECK(!st::thread_role::in_frame());   // 离开作用域复位
}

ST_TEST(thread_role_report_blocking_only_in_frame_on_ui_thread) {
  ResetGuard guard;
  // 没标 UI 线程（本用例所在线程）：即使“在帧内”也不报。
  {
    st::thread_role::FrameScope scope;
    st::thread_role::report_blocking("probe", "x", 100.0);
  }
  ST_CHECK_EQ(st::thread_role::blocking_stats().count, 0U);

  // 标为 UI 线程、但不在帧内：不报（`pace_loop` 那种合法睡眠就是这条）。
  st::thread_role::mark_ui_thread();
  st::thread_role::report_blocking("probe", "x", 100.0);
  ST_CHECK_EQ(st::thread_role::blocking_stats().count, 0U);

  // 标为 UI 线程 + 帧内、但低于阈值：不报。
  {
    st::thread_role::FrameScope scope;
    st::thread_role::report_blocking("probe", "x", st::thread_role::kBlockingWarnMs * 0.5);
  }
  ST_CHECK_EQ(st::thread_role::blocking_stats().count, 0U);

  // 三者齐备（UI 线程 + 帧内 + 超阈值）：报，且累计 max 正确。
  {
    st::thread_role::FrameScope scope;
    st::thread_role::report_blocking("probe", "x", st::thread_role::kBlockingWarnMs + 1.0);
  }
  ST_CHECK_EQ(st::thread_role::blocking_stats().count, 1U);
  ST_CHECK(st::thread_role::blocking_stats().max_ms >= st::thread_role::kBlockingWarnMs);
}

ST_TEST(thread_role_other_thread_is_not_ui_thread) {
  // 后台线程不该继承“UI 线程”身份——这是「预热搬到后台就不告警」的前提。
  st::thread_role::mark_ui_thread();
  bool child_is_ui = true;
  bool child_in_frame = true;
  std::thread worker([&child_is_ui, &child_in_frame] {
    child_is_ui = st::thread_role::is_ui_thread();
    child_in_frame = st::thread_role::in_frame();
  });
  worker.join();
  ST_CHECK(!child_is_ui);
  ST_CHECK(!child_in_frame);
}

ST_TEST(thread_role_sleep_in_frame_warns_through_platform_sleep) {
  // 端到端：走真正的原语 `platform::sleep_ms`（它内部调 report_blocking）。
  ResetGuard guard;
  st::thread_role::mark_ui_thread();
  {
    st::thread_role::FrameScope scope;
    st::platform::sleep_ms(st::thread_role::kBlockingWarnMs + 4.0);
  }
  ST_CHECK_EQ(st::thread_role::blocking_stats().count, 1U);
  ST_CHECK(st::thread_role::blocking_stats().max_ms >= st::thread_role::kBlockingWarnMs);
}
