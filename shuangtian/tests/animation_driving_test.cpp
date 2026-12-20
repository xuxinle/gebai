/// 「统一动画驱动」的跨组件验证。
///
/// ## 背景
///
/// 框架新增了 `ScalarPhase` / `RectPhase`（`st/ui/core/scalar_phase.hpp`），把
/// 「一个值/矩形按时间缓动到目标」从每个组件手里收回到框架。迁移的组件：
/// `Switch`、`Tabs`、`SegmentedControl`、`Accordion`。
///
/// `Switch` 有完整的四条回归测试（`switch_animation_*`、`switch_phase_wiring`），
/// 本文件只补另外三个。
///
/// ## 两条硬约束（写这类测试必踩）
///
/// **① 必须有真实 `TextPort`**：这三个组件的几何都从标签文字宽度算起
/// （`rebuild_widths`）。没字体时宽度恒为 0 → 段矩形全空 → 测试会以为
/// “动画没跑”。最初用裸 `UiRoot`，用例全在前置断言处挂掉。
///
/// **② 必须推进时间轴**：动画按**绝对时间**算进度，`time_seconds` 不动就不动。
/// 只反复 `paint()` 无效（旧实现是每帧累加，所以那种写法曾能“跑起来”——
/// 而它正是“帧率决定动画速度”那个缺陷的根源）。
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "st/core/log.hpp"
#include "st/raster/canvas.hpp"
#include "st/test/test.hpp"
#include "st/text/font.hpp"
#include "st/text/text.hpp"
#include "st/ui/components/navigation/accordion.hpp"
#include "st/ui/components/input/segmented_control.hpp"
#include "st/ui/components/navigation/accordion.hpp"
#include "st/ui/components/input/segmented_control.hpp"
#include "st/ui/components/navigation/tabs.hpp"
#include "st/ui/core/ui_root.hpp"

#include "support/text_port_fixtures.hpp"

namespace {

using namespace st::ui;
using st::raster::Canvas;
using st::test::RendererTextPort;

inline constexpr int kWidth = 800;
inline constexpr int kHeight = 600;

/// 一个能按时间推进的根（带真实字体端口）。
struct Harness {
  std::optional<st::text::FontStack> stack{};
  std::unique_ptr<RendererTextPort> port{};
  UiRoot root{};
  double now{1.0};

  Harness() {
    const auto loaded = st::text::FontStack::system_default();
    if (loaded.has_value()) {
      stack.emplace(std::move(*loaded));
      port = std::make_unique<RendererTextPort>(*stack);
      root.set_text_port(port.get());
    }
    root.set_viewport({static_cast<float>(kWidth), static_cast<float>(kHeight)});
  }

  ~Harness() {
    root.clear_overlays();
    root.set_content(nullptr);
  }
  Harness(const Harness&) = delete;
  auto operator=(const Harness&) -> Harness& = delete;

  template <typename T>
  auto mount(std::unique_ptr<T> element) -> T* {
    T* raw = element.get();
    root.set_content(std::move(element));
    // 两帧：第一帧建布局与尺寸缓存（`rects_` 此时才有值），第二帧让位置定下来。
    for (int i = 0; i < 2; ++i) {
      now += 0.016;
      root.set_time(now);
      Canvas canvas(kWidth, kHeight);
      root.paint_frame(canvas);
    }
    root.clear_dirty();
    return raw;
  }

  /// 推进 `ms` 并画一帧，返回该帧是否走了局部重绘。
  auto tick(double ms) -> bool {
    now += ms / 1000.0;
    root.set_time(now);
    Canvas canvas(kWidth, kHeight);
    return root.paint_frame(canvas);
  }
};

}  // namespace

/// `Tabs`：指示条**已不驱动绘制**（2026-10-21 用户要求去掉下划线）。
///
/// 这条**不断言动画**，而是钉住那个事实——否则后来人会以为迁移改变了什么可见效果。
/// `tabs.cpp` 里 `resolve_indicator()` 与 `indicator_phase_` 仍在（属性面/兼容），
/// 但注释写得很明确：**不再参与绘制**。
/// 真正可观测的选中态是**胶囊块**，而它按设计不做过渡。
ST_TEST(tabs_active_switch_is_stable_after_migration) {
  Harness harness;
  auto tabs = std::make_unique<Tabs>();
  tabs->set_tabs({"一", "二", "三", "四"});
  Tabs* raw = harness.mount(std::move(tabs));
  ST_REQUIRE(raw != nullptr);

  raw->set_active(2);
  for (int frame = 0; frame < 5; ++frame) (void)harness.tick(25.0);
  ST_CHECK(raw->active_index() == 2);
}

/// `SegmentedControl`：滑块切换后必须**跨多帧**过渡，不是一步到位。
///
/// 这个组件与 `Tabs` 不同：它的滑块**真的在画**（`slider_rect()` 参与绘制），
/// 所以动画可观测。
ST_TEST(segmented_slider_animates_across_frames) {
  Harness harness;
  auto seg = std::make_unique<SegmentedControl>();
  seg->set_options({"日", "周", "月", "年"});
  SegmentedControl* raw = harness.mount(std::move(seg));
  ST_REQUIRE(raw != nullptr);

  const auto before = raw->slider_rect();
  if (before.is_empty()) {
    st::log::err("[seg] 滑块为空：bounds={}x{} index={} target={}x{}\n", raw->bounds().width,
                 raw->bounds().height, raw->index(), raw->indicator_rect().width,
                 raw->indicator_rect().height);
  }
  ST_REQUIRE(!before.is_empty());

  raw->set_index(2);
  std::vector<float> xs;
  for (int frame = 0; frame < 10; ++frame) {
    (void)harness.tick(25.0);   // 25ms × 10 = 250ms，覆盖 200ms 动画
    xs.push_back(raw->slider_rect().x);
  }
  const float start_x = xs.front();
  const float end_x = xs.back();

  bool saw_intermediate = false;
  for (float x : xs) {
    if (std::abs(x - start_x) > 0.5f && std::abs(x - end_x) > 0.5f) {
      saw_intermediate = true;
      break;
    }
  }
  if (!saw_intermediate) {
    st::log::err("[seg] x 序列: ");
    for (float x : xs) st::log::err("{} ", x);
    st::log::err("\n");
  }
  ST_CHECK(saw_intermediate);
  ST_CHECK(std::abs(end_x - start_x) > 1.0f);
}

