/// `Switch` 动画期间的**增量重绘**回归测试。
///
/// ## 为什么需要它（`switch_animation_test.cpp` 抓不到的那一半）
///
/// 那个文件只断言「`toggle()` 之后 `animation_requested()` 为真」——它保证了
/// 动画**能跑起来**。但跑起来之后还有第二个问题：**每一帧都是整帧重绘**。
///
/// 2026-12-07 实测（preview 渲染端口转发页，点一下开关）：
/// `partial_frame=false`、`full_reason=damage_too_large`、`paint_ms≈21ms`、
/// `dirty_rect=1000×700`（整窗）——动画在跑，但每帧重画整页。
/// 用户的原话是「**还是不丝滑**」。
///
/// ## 一条必须写对的前提：测试要**推进时间轴**
///
/// `ScalarPhase`/`knob_progress` 里有“静态帧直跳到位”的早退（`time_seconds`
/// 没往前走 → 直接落到目标）。那是为离屏首帧与单帧测试准备的正确行为，
/// 但它会让“不推进时间轴的测试”永远看不到动画中态——写这条测试时就踩了一次
/// （断言全绿/全红都不是因为被测逻辑）。
///
/// 所以 `Tick` 必须真的推进 `set_time()`，每帧走一个「动画中」的时刻。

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

/// 造一个视口里的开关，并能按时间推进地推帧。
struct Fixture {
  UiRoot root;
  Switch* toggle{nullptr};
  double now{0.0};

  Fixture() {
    root.set_viewport({static_cast<float>(kWidth), static_cast<float>(kHeight)});
    auto owned = std::make_unique<Switch>("应用启动时自动拉起");
    toggle = owned.get();
    root.set_content(std::move(owned));
    // 第 0 帧：把 `paint_margin_hint` 落下来（损坏区外扩量依赖它）。
    now = 1.0;
    root.set_time(now);
    Canvas canvas(kWidth, kHeight);
    root.paint_frame(canvas);
    root.clear_dirty();
  }

  /// 推进 `ms` 毫秒并绘制一帧，返回是否走了**局部帧**。
  auto tick(double ms) -> bool {
    now += ms / 1000.0;
    root.set_time(now);
    Canvas canvas(kWidth, kHeight);
    const bool painted = root.paint_frame(canvas);
    // ⚠ **必须跟真实帧循环一样调 `clear_dirty()`**（实测 2026-12-08）：
    // `followup_`（“上一帧还有元素在动”）是在 `clear_dirty()` 里从
    // `animation_pending_` 滚过来的。不调它，相位驱动的动画从第二帧起就不续帧
    // ——“动画只跑一帧”、“永不收敛”都是这个。产品代码不会漏：
    // `Application::render_frame` 每次绘制后都会调。
    root.clear_dirty();
    return painted;
  }
};

}  // namespace

/// **主断言**：动画帧必须走局部重绘，且能连续出帧（不是只出一帧就停）。
///
/// 这条同时钉住 `toggle.cpp` 里那两件事：
/// ① 绘制期必须重立续帧（否则第二帧起就停）；
/// ② 只报轨道脏区（否则撞 `damage_too_large` 退化成整帧）。
ST_TEST(switch_animation_frames_paint_partially) {
  Fixture fixture;
  ST_REQUIRE(fixture.toggle != nullptr);

  fixture.toggle->toggle();

  // 动画时长默认 200ms：按 30ms 一帧推，前 5 帧都应在动画中。
  int partial_frames = 0;
  for (int frame = 0; frame < 5; ++frame) {
    if (fixture.tick(30.0)) {
      ++partial_frames;
    } else {
      st::log::err("[switch-anim] 第 {} 帧没走局部，reason='{}'\n", frame,
                   fixture.root.last_full_reason());
    }
  }
  // 五帧里至少四帧必须是局部（允许边界帧因计时抖动落到终点）。
  ST_CHECK(partial_frames >= 4);
}

/// 损坏区必须**只包住轨道**，不能胀到整个视口。
///
/// ## ⚠ 必须看第 2 帧及以后（这是本测试最容易写错的地方）
///
/// 帧 0 的脏区来自 `toggle()` 里那次 `request_animation(track)`——它已经是
/// 轨道了，所以**帧 0 恒通过**，对“`drive_phase` 报的是什么”毫无判别力。
/// `drive_phase` 在**绘制期**报的脏区要下一帧才生效。
///
/// 实测（2026-12-07，逆向验证时发现的）：把 `drive_phase` 的参数改成整个
/// `bounds`（800×600）后，只 tick 一帧的版本仍然全绿——直到打印逐帧脏区才看到
/// `帧0=42x26 / 帧1=800x600`。测试选错帧 = 测了另一件事。
ST_TEST(switch_animation_damage_stays_local) {
  Fixture fixture;
  ST_REQUIRE(fixture.toggle != nullptr);

  fixture.toggle->toggle();
  // 帧 0：消化 `toggle()` 自己报的那块（轨道），不作数。
  (void)fixture.tick(30.0);
  // 帧 1：这一帧的脏区才是 `drive_phase` 报的。
  (void)fixture.tick(30.0);

  const auto dirty = fixture.root.dirty_rect();

  // **绝对上界**：轨道宽固定（`k_track_width` 量级），报整个 bounds 时必然远超它。
  // 为何不用“相对 bounds 的比例”：`Switch` 在本用例里是 `content` 根、被撑满视口
  // （bounds=800×600），比例判据对“报整个 bounds”毫无判别力（踩过）。
  ST_CHECK(dirty.width > 0);
  ST_CHECK(dirty.width <= 64);
  ST_CHECK(dirty.height <= 40);
}

/// 动画结束后必须**安静下来**：不再要求续帧、`knob` 回到 `idle`。
///
/// 与上面两条互补：只测「动画期间是局部帧」会漏掉「永不收敛」这类退化
/// （每帧都局部重绘，但永远不停 —— CPU 烧着，界面看着正常）。
ST_TEST(switch_animation_goes_quiet_after_settle) {
  Fixture fixture;
  ST_REQUIRE(fixture.toggle != nullptr);

  fixture.toggle->toggle();
  // 推到远超动画时长的时刻。
  for (int frame = 0; frame < 12; ++frame) (void)fixture.tick(30.0);

  const auto knob = fixture.toggle->get_property("knob");
  ST_REQUIRE(knob.has_value());
  ST_CHECK(*knob == "idle");
  ST_CHECK(!fixture.toggle->animation_requested());
}
