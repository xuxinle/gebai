/// `Switch` 滑块动画的**续帧**回归测试。
///
/// ## 这条测试为什么必须存在
///
/// 用户报「开关点完卡在中间」（2026-12-07）。实测原因有**两层**，缺一层都复现：
///
/// 1. `Switch` 自己维护 `toggle_time_` 那套动画，不走基类的关键帧通道——
///    于是基类 `on_time_advance()` 里的 `advance_animation()` 对它恒为假，
///    默认实现**什么也不做**。它当时既没重写 `on_time_advance()`，
///    `toggle()` / `set_checked()` 里也没 `request_animation()`。
/// 2. 即使重写了 `on_time_advance()` 也不够：`UiRoot::advance_time_driven_states()`
///    在「无唤醒点且上一帧没动画」时**直接 return**，
///    形成「要续帧得先被调、要被调得先有动画在跑」的死锁。
///
/// 所以真正要断言的是**起点**：`toggle()` 之后必须已经置上 `animation_requested()`
/// （那是打破死锁的唯一入口）。只断言「进度最终到位」是**假绿**——
/// 进度在静态帧里会「直跳到位」（`knob_progress` 的 `!advancing` 早退），
/// 于是不管有没有续帧它最后都显示 100%。
///
/// 反例（本条测试要拦的写法）：把 `request_animation()` 从 `toggle()` 里删掉。
/// 那时第一次 `layout` 会把 `toggle_time_` 落成 `k_anim_pending`（因为 `advancing` 为假
/// → 直跳到位 → `k_anim_idle`），而 `animation_requested()` 恒为 false。

#include "st/test/test.hpp"

#include <memory>
#include <string>
#include <optional>

#include "st/raster/canvas.hpp"
#include "st/ui/components/toggle/switch.hpp"
#include "st/ui/core/ui_root.hpp"

namespace {

using namespace st::ui;

struct Fixture {
  UiRoot root;
  Switch* toggle{nullptr};

  explicit Fixture(std::string label) {
    root.set_viewport({600.0f, 200.0f});
    auto owned = std::make_unique<Switch>(std::move(label));
    toggle = owned.get();
    root.set_content(std::move(owned));
    root.layout();
  }
};

}  // namespace

/// **主断言**：`toggle()` 之后必须已经申请了续帧（打破帧循环的死锁）。
ST_TEST(switch_toggle_requests_animation) {
  Fixture fixture("应用启动时自动拉起");
  ST_REQUIRE(fixture.toggle != nullptr);

  // 前置：静止时不该有动画请求（否则下面那条断言证明不了任何事）。
  ST_CHECK(!fixture.toggle->animation_requested());

  fixture.toggle->toggle();

  // 权威判据：`UiRoot` 采集时就看这一项决定下一帧是否继续。
  ST_CHECK(fixture.toggle->animation_requested());
}

/// `set_checked()` 是同一个动画的另一条入口，同样必须申请续帧。
///
/// 为何要单独测：`set_checked` 与 `toggle` 是两条独立路径（属性面板/控制通道走前者，
/// 鼠标点击走后者）。只修一处时另一处照旧卡住——实测就是这么漏的。
ST_TEST(switch_set_checked_requests_animation) {
  Fixture fixture("断开后自动重试");
  ST_REQUIRE(fixture.toggle != nullptr);
  ST_CHECK(!fixture.toggle->animation_requested());

  fixture.toggle->set_checked(true);

  ST_CHECK(fixture.toggle->animation_requested());
}

/// 值没变时是**真正的空操作**：不能因此把帧循环拉起来。
///
/// 理由：`set_property("checked", ...)` 在属性面板里会被反复下发（下拉刷新、批量同步），
/// 若每次都给一次动画请求，静止界面就会被逼成持续重绘。
ST_TEST(switch_set_same_value_does_not_request_animation) {
  Fixture fixture("随应用启动");
  ST_REQUIRE(fixture.toggle != nullptr);

  fixture.toggle->set_checked(false);   // 初值就是 false → 早退
  ST_CHECK(!fixture.toggle->animation_requested());
}

/// 动画**走完之后**必须收敛（`knob` 回到 `idle`），否则帧循环永不停止。
ST_TEST(switch_animation_settles_to_idle) {
  Fixture fixture("应用启动时自动拉起");
  ST_REQUIRE(fixture.toggle != nullptr);

  fixture.toggle->toggle();
  ST_CHECK(fixture.toggle->get_property("knob") != std::nullopt);

  // 静态帧（时间不推进）下 `knob_progress` 直跳到位，`knob` 应回到 idle。
  // 用一次真实绘制推进它（`paint` 才是 `knob_progress` 的消费点）。
  auto canvas = st::raster::Canvas::for_logical_size(600, 200, 1.0f);
  fixture.root.layout();
  fixture.root.paint(canvas);
  const auto knob = fixture.toggle->get_property("knob");
  ST_CHECK(knob.has_value() && *knob == "idle");
}
