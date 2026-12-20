/// `Switch` 的**命中区只限轨道**：点标签文字不该切换开关。
///
/// ## 缺陷（2026-12-07 用户报）
///
/// `Switch` 的 `bounds_` 包含右侧标签（"应用启动时自动拉起" 这类可宽达 200px），
/// 而它没有覆写 `hit_test`，于是**整块矩形都可点**：
///
/// - 看起来只是说明文字的空白，点上去等于“无意中改了一个设置”；
/// - 行内多个开关相邻时更糟——点到隔壁的标签，切的是自己那个。
///
/// ## 判据
///
/// 轨道在 bounds 左上、尺寸固定 40×22（`k_track_width` / `k_track_height`）。
/// 取三个点：轨道中心（应命中）、轨道右侧的标签区（不应命中）、bounds 之外
/// （不应命中）。三个点都过才算修好——只判标签区会让“整个 hit_test 恒 false”
/// 这种坏实现也变绿。

#include "st/test/test.hpp"

#include <memory>
#include <string>

#include "st/math/geometry.hpp"
#include "st/ui/components/toggle/switch.hpp"
#include "st/ui/core/ui_root.hpp"

namespace {

using namespace st::ui;
using st::math::Point;

/// 造一个带长标签的开关并布局（尺寸由 measure 决定）。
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

/// 轨道中心可点。
ST_TEST(switch_hit_test_accepts_track_center) {
  Fixture fixture("应用启动时自动拉起");
  const auto& bounds = fixture.toggle->bounds();
  ST_REQUIRE(bounds.width > 40.0f);   // 前置：这个标签确实比轨道宽（否则本文件无意义）

  // 轨道在 bounds 左上，尺寸 40×22；取其中心。
  const Point center{bounds.x + 20.0f, bounds.y + bounds.height * 0.5f};
  ST_CHECK(fixture.toggle->hit_test(center));
}

/// 轨道右侧的标签区**不可点**（本文件的主断言）。
ST_TEST(switch_hit_test_rejects_label_area) {
  Fixture fixture("应用启动时自动拉起");
  const auto& bounds = fixture.toggle->bounds();
  ST_REQUIRE(bounds.width > 40.0f);

  // 标签区：横向过了轨道（x 从 60% 处取），纵向在行内。
  const Point in_label{bounds.x + bounds.width * 0.6f, bounds.y + bounds.height * 0.5f};
  ST_CHECK(!fixture.toggle->hit_test(in_label));

  // 贴着轨道右缘再往右 10px：仍在 bounds 内、但已在标签区。
  const Point just_right{bounds.x + 50.0f, bounds.y + bounds.height * 0.5f};
  ST_CHECK(!fixture.toggle->hit_test(just_right));
}

/// bounds 之外不可点（防“hit_test 恒 true”这种坏实现蒙过上面两条）。
ST_TEST(switch_hit_test_rejects_outside_bounds) {
  Fixture fixture("应用启动时自动拉起");
  const auto& bounds = fixture.toggle->bounds();

  const Point left_of{bounds.x - 5.0f, bounds.y + bounds.height * 0.5f};
  const Point above{bounds.x + 20.0f, bounds.y - 5.0f};
  const Point below{bounds.x + 20.0f, bounds.y + bounds.height + 5.0f};
  ST_CHECK(!fixture.toggle->hit_test(left_of));
  ST_CHECK(!fixture.toggle->hit_test(above));
  ST_CHECK(!fixture.toggle->hit_test(below));
}
