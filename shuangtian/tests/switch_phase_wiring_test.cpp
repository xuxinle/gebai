/// `drive_phase` 的**接线**测试：确认开关动画真的走了框架的统一驱动。
///
/// ## 它要回答的具体问题
///
/// 2026-12-07 排查「不丝滑」时遇到一个反直觉现象：把 `drive_phase` 报的矩形
/// 从「轨道」改成「整个 bounds」（800×600），最终 `dirty_rect()` **仍是 42×26**
/// ——说明 `drive_phase` 上报的矩形根本没进脏区。这有两种可能：
///
/// ① `drive_phase` 没被调用（`knob_progress` 走了静态帧早退）；
/// ② 被调用了，但它的上报在帧尾被清掉 / 被别的路径覆盖。
///
/// 本测试把这两条分开：直接看**逐帧的 `knob` 状态**与**是否连续出局部帧**。
/// 若 ① 成立，第 1 帧起 `knob` 会变 `idle`（相位不被推进 → 不收敛也不会持续）；
/// 若 ② 成立，`knob` 会持续 `running` 但脏区不跟随。
#include "st/test/test.hpp"

#include <memory>
#include <string>

#include "st/core/log.hpp"
#include "st/raster/canvas.hpp"
#include "st/ui/components/toggle/switch.hpp"
#include "st/ui/core/ui_root.hpp"

namespace {

using namespace st::ui;
using st::raster::Canvas;

inline constexpr int kWidth = 800;
inline constexpr int kHeight = 600;

struct Fixture {
  UiRoot root;
  Switch* toggle{nullptr};
  double now{0.0};

  Fixture() {
    root.set_viewport({static_cast<float>(kWidth), static_cast<float>(kHeight)});
    auto owned = std::make_unique<Switch>("应用启动时自动拉起");
    toggle = owned.get();
    root.set_content(std::move(owned));
    now = 1.0;
    root.set_time(now);
    Canvas canvas(kWidth, kHeight);
    root.paint_frame(canvas);
    root.clear_dirty();
  }

  auto tick(double ms) -> bool {
    now += ms / 1000.0;
    root.set_time(now);
    Canvas canvas(kWidth, kHeight);
    const bool painted = root.paint_frame(canvas);
    // ⚠ **必须跟真实帧循环一样调 `clear_dirty()`**（实测 2026-12-08）：
    // `followup_`（“上一帧还有元素在动，下帧继续”）是在 `clear_dirty()` 里
    // 从 `animation_pending_` 滚过来的。不调它，相位驱动的动画从第二帧起
    // 就“不再续帧”——症状是 `knob` 永远停在 `running`（永不收敛），
    // 而真实应用里 `Application::render_frame` 每次都会调。
    root.clear_dirty();
    return painted;
  }
};

}  // namespace

/// 相位必须**跨多帧持续**（不是一帧就收敛）。
///
/// 200ms 动画、30ms 一帧 → 中途应一直是 `running`。
ST_TEST(switch_phase_persists_across_frames) {
  Fixture fixture;
  ST_REQUIRE(fixture.toggle != nullptr);

  fixture.toggle->toggle();

  int running_frames = 0;
  for (int frame = 0; frame < 5; ++frame) {
    (void)fixture.tick(30.0);
    const auto knob = fixture.toggle->get_property("knob");
    if (knob.has_value() && *knob == "running") ++running_frames;
  }
  // 前 5 帧（150ms）全部应在动画中。
  ST_CHECK(running_frames == 5);
}

/// 动画**最终必须收敛**（不能永远 running —— 那会烧 CPU）。
ST_TEST(switch_phase_converges_eventually) {
  Fixture fixture;
  ST_REQUIRE(fixture.toggle != nullptr);

  fixture.toggle->toggle();
  for (int frame = 0; frame < 12; ++frame) (void)fixture.tick(30.0);

  const auto knob = fixture.toggle->get_property("knob");
  ST_CHECK(knob.has_value() && *knob == "idle");
}
