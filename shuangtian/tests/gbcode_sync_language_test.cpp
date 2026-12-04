/// `SyntaxRefresher::sync_language` 的**幂等**契约。
///
/// ## 这条用例来自一次真实的事故
///
/// 帧泵每帧同步一次语言。第一版帧泵直接调 `notify_language`，
/// 于是每帧都把 `dirty_` 置上、把停手计时重置为"刚刚"——
/// **永远停在不到 150ms 的状态，一次也不会解析**。
///
/// 当时的现象极具误导性：探针显示 `poll()` 被调了 16000 多次
/// （逐帧都在跑，看起来"泵是好的"），而解析次数是 **0**。
/// 加上另一个 bug（`language_` 从未被同步，因为打开文件不走
/// `refresh_syntax_highlight`），合起来的表现是**结构高亮完全不生效**，
/// 但没有任何报错、没有崩溃、编辑器一切正常。
///
/// 所以这里钉两件事：
/// 1. `sync_language` 在语言相同时**不重置停手计时**；
/// 2. 语言**变化**时必须真的换掉（否则切了语言还拿旧结果）。

#include <chrono>
#include <string>
#include <thread>

#include "st/test/test.hpp"

#include "apps/gbcode/syntax_boost.hpp"

namespace {

template <typename Predicate>
auto wait_until(Predicate done, std::chrono::milliseconds limit) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + limit;
  while (std::chrono::steady_clock::now() < deadline) {
    if (done()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return done();
}

}  // namespace

ST_TEST(sync_language_is_idempotent_and_does_not_reset_idle_timer) {
  gbcode::SyntaxRefresher refresher;
  refresher.sync_language("cpp");
  refresher.notify_edit("int x = 1;\n");

  // **模拟帧泵**：每 10ms 同步一次语言（与真实帧率同量级）。
  //
  // 若 `sync_language` 不幂等（等价于每次都调 `notify_language`），
  // 停手计时会被这串调用无限推后 → 下面的等待必然超时。
  // 这正是事故的缩小版复现。
  bool produced = false;
  for (int tick = 0; tick < 40 && !produced; ++tick) {
    refresher.sync_language("cpp");          // 同一个语言，必须什么都不做
    if (auto spans = refresher.poll(); spans.has_value()) {
      produced = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  // 400ms 里包含多个 kIdleDelay(150ms)：节流器必须在这段时间内产出过一次。
  ST_CHECK(produced);
}

ST_TEST(sync_language_switches_when_language_really_changes) {
  gbcode::SyntaxRefresher refresher;
  refresher.sync_language("cpp");
  refresher.notify_edit("int x = 1;\n");
  ST_CHECK(refresher.pending());

  // 真的换语言：必须被受理（pending 保持为真，旧树作废）。
  refresher.sync_language("python");
  ST_CHECK(refresher.pending());

  // 换到没有语法包的语言后，仍要产出结论（空 vector = "该清掉了"）。
  const bool produced = wait_until(
      [&] { return refresher.poll().has_value(); }, std::chrono::milliseconds(1500));
  ST_CHECK(produced);
}

ST_TEST(sync_language_after_settle_does_not_retrigger_work) {
  gbcode::SyntaxRefresher refresher;
  refresher.sync_language("cpp");
  refresher.notify_edit("int x = 1;\n");

  // 先让它做完一次
  const bool produced = wait_until(
      [&] { return refresher.poll().has_value(); }, std::chrono::milliseconds(1500));
  ST_CHECK(produced);

  // 之后每帧同步同一个语言：**不该重新变脏**（否则会永远在解，白耗 CPU）。
  for (int tick = 0; tick < 20; ++tick) {
    refresher.sync_language("cpp");
    ST_CHECK(!refresher.pending());
  }
}
