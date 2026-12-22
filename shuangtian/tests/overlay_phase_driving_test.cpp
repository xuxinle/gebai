/// **浮层里的相位动画**必须与内容树里的同等待遇（续帧链不能被浮层截断）。
///
/// ## 这条守的是什么（2026-12-22 的真缺陷）
///
/// 现象（用户原话）：「弹窗的动画怎么会卡在中间，要鼠标再在上面悬浮下才恢复」
/// ——待办编辑弹窗里的「高/中/低」分段控件，点一下切换，滑块走到**一半就停住**；
/// 鼠标在弹窗上随便动一下，它才继续滑到终点。
///
/// 真因（框架，`src/ui/core/ui_root.cpp`）：`needs_frame()` 判断“要不要下一帧”时
/// 只查了 `content_` 的 `any_phase_running()`，**没有查 `overlays_`**。
/// 而弹窗/菜单/命令面板整个挂在 `overlays_` 上。于是浮层里的 `drive_phase`：
/// 绘制期置 `phase_running` → 帧首 `flush_pending_phase()` 才把续帧请求真正发出去
/// → 但「下一帧来不来」由 `needs_frame()` 决定，它看不见浮层 ⇒ **死锁**。
/// 主循环直接睡过去；之后任意一次鼠标移动产生 damage 把帧拉起来，动画才继续
/// ——正是“悬浮一下就恢复”。
///
/// `advance_time_driven_states()` 的入口判据有同一处盲区（只认 `content_`），
/// 两个判断点必须同一口径：漏一个，动画要么不续帧、要么续了也不推进。
///
/// ## 判据
///
/// 不看“画了几帧”这种间接量，直接看**滑块是否真的走到了目标位置**——
/// 卡在中间的动画与走完的动画在这个量上截然不同（回退修复即红）。
#include <cmath>
#include <memory>

#include "st/test/test.hpp"
#include "st/raster/canvas.hpp"
#include "st/ui/components/input/segmented_control.hpp"
#include "st/ui/core/ui_root.hpp"

namespace {

using namespace st::ui;
using st::raster::Canvas;

constexpr int kProbeWidth = 800;
constexpr int kProbeHeight = 600;

/// 浮层夹具：一段 `SegmentedControl` 挂在 `UiRoot` 的叠加层上（弹窗内同形）。
struct OverlayPhaseFixture {
  UiRoot root;
  SegmentedControl* seg{nullptr};
  double now{1.0};

  OverlayPhaseFixture() {
    root.set_viewport({static_cast<float>(kProbeWidth), static_cast<float>(kProbeHeight)});
    root.set_content(std::make_unique<Panel>(FlexDirection::Column));

    auto owned = std::make_unique<SegmentedControl>();
    seg = owned.get();
    seg->set_id("seg");
    seg->set_options({"高", "中", "低"});
    seg->set_index(0, false);
    root.add_overlay(std::move(owned), UiRoot::OverlayLayout::FillViewport);

    root.set_time(now);
    Canvas canvas(kProbeWidth, kProbeHeight);
    root.paint_frame(canvas);
    root.clear_dirty();
  }

  /// 模拟真实帧循环的一轮：**只在 `needs_frame()` 为真时才出帧**。
  /// 返回本轮是否真的画了（这正是“续帧链通不通”的直接判据）。
  auto idle_tick(double ms) -> bool {
    now += ms / 1000.0;
    root.set_time(now);
    if (!root.needs_frame()) return false;
    Canvas canvas(kProbeWidth, kProbeHeight);
    const bool painted = root.paint_frame(canvas);
    root.clear_dirty();
    return painted;
  }
};

}  // namespace

/// 浮层里的滑块动画：切段之后**没有任何鼠标/键盘事件**，也必须自己走完。
///
/// 200ms 动画、30ms 一轮：续帧链通 ⇒ 8 轮（240ms）里大部分轮都出帧、滑块落位；
/// 续帧链断（旧缺陷）⇒ 第 1 轮之后 `needs_frame()` 为假，滑块永远停在中间。
ST_TEST(overlay_phase_animation_keeps_requesting_frames) {
  OverlayPhaseFixture fixture;
  ST_REQUIRE(fixture.seg != nullptr);

  fixture.seg->set_index(1, true);   // 起动画

  int painted = 0;
  for (int frame = 0; frame < 8; ++frame) {
    if (fixture.idle_tick(30.0)) ++painted;
  }
  // ① 续帧链必须通（不能只有第 1 轮）。
  ST_CHECK(painted >= 4);
  // ② 滑块必须落到「第二段」，而不是停在两段之间。
  const auto slider = fixture.seg->slider_rect();
  const auto target = fixture.seg->indicator_rect();
  ST_CHECK(std::abs(slider.x - target.x) < 0.5F);
  ST_CHECK(std::abs(slider.width - target.width) < 0.5F);
}

/// 浮层与内容树**同口径**：同一种控件放在 `content_` 上、放在 `overlays_` 上，
/// 在完全相同的帧序列下必须走到同一个位置。
///
/// 为何要这条：只测浮层时，“两边都坏”也能通过（比如两处判据都写错成同一形状）。
/// 控制变量式的对照把“浮层被特殊对待”这件事本身钉住。
ST_TEST(overlay_phase_matches_content_phase) {
  const auto run = [](bool as_overlay) -> float {
    UiRoot root;
    root.set_viewport({static_cast<float>(kProbeWidth), static_cast<float>(kProbeHeight)});
    std::unique_ptr<SegmentedControl> owned = std::make_unique<SegmentedControl>();
    SegmentedControl* seg = owned.get();
    seg->set_id("seg");
    seg->set_options({"高", "中", "低"});
    seg->set_index(0, false);
    if (as_overlay) {
      root.set_content(std::make_unique<Panel>(FlexDirection::Column));
      root.add_overlay(std::move(owned), UiRoot::OverlayLayout::FillViewport);
    } else {
      root.set_content(std::move(owned));
    }
    double now = 1.0;
    root.set_time(now);
    Canvas canvas(kProbeWidth, kProbeHeight);
    root.paint_frame(canvas);
    root.clear_dirty();

    seg->set_index(1, true);
    for (int frame = 0; frame < 8; ++frame) {
      now += 0.030;
      root.set_time(now);
      if (root.needs_frame()) {
        root.paint_frame(canvas);
        root.clear_dirty();
      }
    }
    return seg->slider_rect().x;
  };

  const float in_content = run(false);
  const float in_overlay = run(true);
  ST_CHECK(std::abs(in_content - in_overlay) < 0.5F);
}
