/// `release_modifiers()` 的契约回归。
///
/// ## 钉的是什么（2026-12-02 用户反馈的缺陷）
///
/// 用户报「按快捷键只粘贴了**后面一截**，点按钮就全部粘贴」。
///
/// 根因：热键是 `Ctrl+Shift+V`，触发那一刻用户的 **Ctrl 与 Shift 还物理按着**。
/// 此时注入 `Ctrl+V`，目标应用收到的修饰键集合是 **`Ctrl+Shift`**
/// （物理按下状态与注入的合成键叠加），而 `Ctrl+Shift+V` 在多数应用里
/// 没有绑定 —— 那几段的粘贴**静默丢失**。用户松手后剩下的段就正常了，
/// 于是现象正是「只贴了后面一截」。
///
/// 而 `simulate_keystroke("v", {.ctrl=true})` 自己发的释放事件**盖不住物理状态**：
/// 它发的是通用 `VK_SHIFT`，用户按的是 `VK_LSHIFT`——Windows 的按键状态表
/// 按左右变体分别记账。
///
/// 所以需要一个独立的 `release_modifiers()`：逐个发**左右具体变体**的 KEYUP。
///
/// ## 判据为什么选“无头必须如实拒绝”
///
/// 应用的处理是：调用它 → 失败就退回“依赖起始延迟”的老路径（并写日志）。
/// 若某个后端假装成功却什么都没做，应用会以为修饰键已清，于是立刻发键 ——
/// 前几段仍然丢，而且**没有任何日志线索**。如实拒绝才让降级路径可诊断。

#include <string>

#include "st/test/test.hpp"

#include "st/app/app.hpp"

namespace {

struct AppFixture {
  std::unique_ptr<st::app::Application> app;

  AppFixture() {
    st::app::AppOptions options;
    options.title = "release-probe";
    options.headless = true;
    options.tray_enabled = false;
    options.fill_work_area = false;
    app = std::make_unique<st::app::Application>("release-probe", "0", options);
  }
};

}  // namespace

/// 无头后端：`release_modifiers()` 必须如实返回 `Unsupported`（不假装成功）。
ST_TEST(release_modifiers_refuses_when_headless) {
  AppFixture fixture;
  ST_REQUIRE(fixture.app != nullptr);
  const auto status = fixture.app->release_modifiers();
  if (status) {
    ST_FAIL(
        "无头后端报告“已释放修饰键”。这会骗过降级逻辑：应用以为修饰键已清就立刻发键，"
        "而实际什么都没做——前几段仍然丢，且没有日志线索。不支持必须如实拒绝");
  }
}

/// 按键注入与修饰键释放的能力声明必须一致。
///
/// 为何钉这一条：分段粘贴依赖这两个能力**成对**成立——
/// 只有注入没有释放，就是用户遇到的那个缺陷（前几段丢）。
/// 若某后端声称能注入却拒绝释放，调用方应能在启动时就看出来。
ST_TEST(release_modifiers_available_iff_keystroke_injection) {
  AppFixture fixture;
  ST_REQUIRE(fixture.app != nullptr);
  const bool inject = fixture.app->keystroke_injection_supported();
  const bool release = fixture.app->release_modifiers().has_value();
  // 无头下两者都为 false：这是自洽的。
  ST_CHECK_EQ(inject, release);
}
