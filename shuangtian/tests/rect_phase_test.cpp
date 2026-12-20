/// `RectPhase` 单元测试（纯逻辑，无 UI）。
///
/// ## 为什么它不能由四个 `ScalarPhase` 代替
///
/// 四个 `ScalarPhase` 各持一份 `start_seconds_`：先后调 `to()` 会让它们
/// **起步时刻不同**——视觉上是“左边先动、右边跟牛”。指示条/滑块是**一个整体**
/// 从旧位置滑到新位置，四个边必须共用同一个时钟与同一条曲线。
///
/// 下面第 4 条（`rect_phase_four_edges_move_together`）专门钉这个：
/// 中点时四个边必须**同比例**推进。
#include "st/test/test.hpp"

#include <cmath>

#include "st/ui/core/scalar_phase.hpp"

namespace {

using st::math::Rect;
using st::ui::PhaseEasing;
using st::ui::RectPhase;

auto make_phase() -> RectPhase {
  RectPhase phase;
  phase.set_duration_ms(200.0);
  phase.set_easing(PhaseEasing::Linear);   // 线性便于手算断言
  return phase;
}

auto near(float a, float b) -> bool { return std::abs(a - b) < 0.001F; }

}  // namespace

/// 初值即快照值，未在动画。
ST_TEST(rect_phase_starts_snapped) {
  RectPhase phase(Rect{10.0F, 20.0F, 100.0F, 30.0F});
  ST_CHECK(near(phase.value().x, 10.0F));
  ST_CHECK(near(phase.value().width, 100.0F));
  ST_CHECK(!phase.animating());
}

/// 中点线性插值（四个边各自插值）。
ST_TEST(rect_phase_interpolates_linearly) {
  auto phase = make_phase();
  phase.snap(Rect{0.0F, 0.0F, 100.0F, 20.0F});
  ST_CHECK(phase.to(Rect{200.0F, 0.0F, 40.0F, 20.0F}, 0.0));

  const Rect half = phase.sample(0.1);   // 200ms 的一半
  ST_CHECK(near(half.x, 100.0F));
  ST_CHECK(near(half.width, 70.0F));      // 100 → 40 的中点
  ST_CHECK(near(half.y, 0.0F));           // 没变的边保持
  ST_CHECK(near(half.height, 20.0F));
}

/// **四个边必须同比例推进**——这正是「不能用四个独立 ScalarPhase」的原因。
///
/// 若四个相位各持时钟，先后 `to()` 会让它们停在不同的进度上。
ST_TEST(rect_phase_four_edges_move_together) {
  auto phase = make_phase();
  phase.snap(Rect{0.0F, 0.0F, 10.0F, 10.0F});
  (void)phase.to(Rect{100.0F, 100.0F, 110.0F, 110.0F}, 0.0);

  // 取若干时刻，四个边的归一化进度必须相等。
  for (double t : {0.02, 0.05, 0.1, 0.15}) {
    const Rect r = phase.sample(t);
    const float p_x = r.x / 100.0F;
    const float p_y = r.y / 100.0F;
    const float p_w = (r.width - 10.0F) / 100.0F;
    const float p_h = (r.height - 10.0F) / 100.0F;
    ST_CHECK(near(p_x, p_y));
    ST_CHECK(near(p_x, p_w));
    ST_CHECK(near(p_x, p_h));
  }
}

/// 到终点收敛（`animating` 转 false，帧循环才能停）。
ST_TEST(rect_phase_settles) {
  auto phase = make_phase();
  phase.snap(Rect{0.0F, 0.0F, 10.0F, 10.0F});
  (void)phase.to(Rect{100.0F, 0.0F, 10.0F, 10.0F}, 0.0);

  const Rect done = phase.advance(0.2);
  ST_CHECK(near(done.x, 100.0F));
  ST_CHECK(!phase.animating());
}

/// 目标不变时 `to()` 返回 false（调用方据此不报脏区）。
ST_TEST(rect_phase_noop_when_unchanged) {
  auto phase = make_phase();
  phase.snap(Rect{5.0F, 5.0F, 50.0F, 20.0F});
  ST_CHECK(!phase.to(Rect{5.0F, 5.0F, 50.0F, 20.0F}, 0.0));
  ST_CHECK(!phase.animating());
}

/// 连点/连续切换：从**当前显示值**补间（不是从上次目标重来）。
///
/// 页签快速连切时，指示条不该先跳回旧目标再走。
ST_TEST(rect_phase_retarget_from_current) {
  auto phase = make_phase();
  phase.snap(Rect{0.0F, 0.0F, 10.0F, 10.0F});
  (void)phase.to(Rect{100.0F, 0.0F, 10.0F, 10.0F}, 0.0);
  (void)phase.advance(0.1);   // 走到 x=50

  ST_CHECK(phase.to(Rect{200.0F, 0.0F, 10.0F, 10.0F}, 0.1));
  ST_CHECK(near(phase.sample(0.1).x, 50.0F));   // 起点是当前值
  ST_CHECK(near(phase.sample(0.2).x, 125.0F));  // 50→200 的半程
}

/// 时长为 0 直落（主题关动画 / 静态帧）。
ST_TEST(rect_phase_zero_duration_snaps) {
  RectPhase phase;
  phase.set_duration_ms(0.0);
  phase.snap(Rect{0.0F, 0.0F, 10.0F, 10.0F});
  ST_CHECK(!phase.to(Rect{50.0F, 50.0F, 10.0F, 10.0F}, 0.0));
  ST_CHECK(near(phase.value().x, 50.0F));
  ST_CHECK(!phase.animating());
}
