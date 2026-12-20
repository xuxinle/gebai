/// `ScalarPhase` 单元测试（纯逻辑，无 UI）。
///
/// ## 为什么要单独测这一层
///
/// 它是「统一动画驱动」的核心：组件只说“我要走到 X”，
/// 续帧/脏区/收敛由框架接管。这一层算错，所有用它的组件都错，
/// 而症状会各不相同（卡住 / 只出一帧 / 不停重绘）——很难从 UI 现象反推。
///
/// 这里钉住四件事：
/// 1. `to()` 从**当前显示值**补间（连点两次不会跳回去）；
/// 2. `sample()` 幂等（同一时刻调多次结果相同——两处都推进不会跑成两倍速）；
/// 3. `advance()` 到终点**收敛**（`animating` 转 false，帧循环才能停）；
/// 4. 时长为 0 时**直落**（主题关掉动画/测试静态帧）。
#include "st/test/test.hpp"

#include "st/ui/core/scalar_phase.hpp"

namespace {

using st::ui::PhaseEasing;
using st::ui::ScalarPhase;

/// 构造一个 200ms、线性曲线的相位（线性便于手算断言）。
auto make_phase() -> ScalarPhase {
  ScalarPhase phase;
  phase.set_duration_ms(200.0);
  phase.set_easing(PhaseEasing::Linear);
  return phase;
}

}  // namespace

/// 初值：0，未在动画。
ST_TEST(scalar_phase_starts_idle) {
  ScalarPhase phase;
  ST_CHECK(phase.value() == 0.0F);
  ST_CHECK(phase.target() == 0.0F);
  ST_CHECK(!phase.animating());
}

/// `to()` 起动画，中点是线性插值。
ST_TEST(scalar_phase_interpolates_linearly) {
  auto phase = make_phase();
  ST_CHECK(phase.to(1.0F, 0.0));

  // 100ms = 一半 → 0.5
  ST_CHECK(phase.sample(0.1) == 0.5F);
  // 50ms = 四分之一
  ST_CHECK(phase.sample(0.05) == 0.25F);
  // 起点仍是 from
  ST_CHECK(phase.sample(0.0) == 0.0F);
}

/// **幂等**：同一时刻反复 sample 结果不变（防止“两处都推进 → 两倍速”）。
ST_TEST(scalar_phase_sample_is_idempotent) {
  auto phase = make_phase();
  (void)phase.to(1.0F, 0.0);
  const float first = phase.advance(0.08);
  const float second = phase.advance(0.08);
  const float third = phase.advance(0.08);
  ST_CHECK(first == second);
  ST_CHECK(second == third);
}

/// 到终点**收敛**：`animating` 转 false（否则帧循环永不停止）。
ST_TEST(scalar_phase_settles_at_end) {
  auto phase = make_phase();
  (void)phase.to(1.0F, 0.0);

  // 200ms 到点
  ST_CHECK(phase.advance(0.2) == 1.0F);
  ST_CHECK(!phase.animating());
  ST_CHECK(phase.value() == 1.0F);

  // 再往后也不再是“在动”
  ST_CHECK(phase.advance(10.0) == 1.0F);
  ST_CHECK(!phase.animating());
}

/// `advance` 超出终点时**落在目标**（不越界）。
ST_TEST(scalar_phase_clamps_to_target) {
  auto phase = make_phase();
  (void)phase.to(1.0F, 0.0);
  ST_CHECK(phase.advance(5.0) == 1.0F);
}

/// 反向：从 1 走回 0。
ST_TEST(scalar_phase_walks_backwards) {
  auto phase = make_phase();
  phase.snap(1.0F);
  (void)phase.to(0.0F, 0.0);
  ST_CHECK(phase.sample(0.1) == 0.5F);
  ST_CHECK(phase.advance(0.2) == 0.0F);
  ST_CHECK(!phase.animating());
}

/// **连点两次**：第二次从当前显示值补间，而不是从上一次目标重来。
ST_TEST(scalar_phase_retarget_starts_from_current) {
  auto phase = make_phase();
  (void)phase.to(1.0F, 0.0);
  (void)phase.advance(0.1);   // 走到 0.5

  // 此时改主意走回 0：应从 0.5 往回走，而不是从 1.0
  ST_CHECK(phase.to(0.0F, 0.1));
  ST_CHECK(phase.sample(0.1) == 0.5F);        // 起点是当前值
  ST_CHECK(phase.advance(0.2) == 0.25F);      // 半程 → 0.25
}

/// 目标没变时 `to()` 返回 false（调用方据此不报脏区）。
ST_TEST(scalar_phase_noop_when_target_unchanged) {
  auto phase = make_phase();
  phase.snap(1.0F);
  ST_CHECK(!phase.to(1.0F, 0.0));
  ST_CHECK(!phase.animating());
}

/// **目标没变时 `to()` 不得重置起点**（否则每帧调一次就永远不动）。
///
/// 这条是真实缺陷的回归（2026-12-07 `SegmentedControl`）：
/// 调用方在每帧绘制里无条件调 `to()`，而 `to()` 每次都 `from_=current_`、
/// `start_seconds_=now` → `elapsed` 永远为 0 → 值永远停在起点。
/// 而 `animating()` 又是 true，从外面看就是“卡在旧位置”。
ST_TEST(scalar_phase_repeated_to_does_not_reset_start) {
  auto phase = make_phase();
  (void)phase.to(1.0F, 0.0);
  ST_CHECK(phase.advance(0.1) == 0.5F);   // 走到一半

  // 目标不变，再调一次（模拟“每帧无条件 to()”）——不得重置起点。
  ST_CHECK(!phase.to(1.0F, 0.1));
  const float mid = phase.advance(0.15);
  ST_CHECK(mid > 0.5F);                   // 继续往前走（0.75）
  ST_CHECK(mid < 1.0F);
}

/// 时长 0 时**直落**（主题关动画 / 测试静态帧）。
ST_TEST(scalar_phase_zero_duration_snaps) {
  ScalarPhase phase;
  phase.set_duration_ms(0.0);
  ST_CHECK(!phase.to(1.0F, 0.0));
  ST_CHECK(phase.value() == 1.0F);
  ST_CHECK(!phase.animating());
}

/// 输入钳到 [0,1]（调用方传了越界值也不该画出界）。
ST_TEST(scalar_phase_clamps_input) {
  auto phase = make_phase();
  (void)phase.to(5.0F, 0.0);
  ST_CHECK(phase.target() == 1.0F);
  (void)phase.to(-3.0F, 0.0);
  ST_CHECK(phase.target() == 0.0F);
}
