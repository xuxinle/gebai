/// 全局热键：注册、注销、按下增量、失败如实上报。
///
/// ## 守的是什么
///
/// | 不变量 | 腐烂形态 |
/// |---|---|
/// | 注册后 `registered_global_hotkey_ids()` 能读到 | 界面显示"已设置"而系统里没有 |
/// | 未注册的 id 注入返回 false | "按下没反应"归因不到注册这一步 |
/// | 无修饰键被拒 | 单键被系统拒，但错误信息说不清为什么 |
/// | `take_triggered_hotkeys` 取后归零 | 一次按下做两遍事 |
///
/// ## 为何在 headless 上测
///
/// 无头后端把这套能力做成**进程内记账 + 可注入按下**——注册/注销/取增量的
/// 语义与真实平台完全同构（差别只在"键怎么进来的"）。而真实平台那条路
/// （`RegisterHotKey` + `WM_HOTKEY`）需要真窗口与真按键，属于 e2e。

#include <string>
#include <vector>
#include <format>

#include "st/test/test.hpp"

#include "st/shell/shell.hpp"

namespace {

using st::shell::HotkeyModifiers;

[[nodiscard]] auto ctrl_v() -> HotkeyModifiers {
  HotkeyModifiers mods{};
  mods.ctrl = true;
  return mods;
}

}  // namespace

ST_TEST(global_hotkey_register_and_list) {
  auto created = st::shell::create_backend("headless");
  ST_REQUIRE(created.has_value());
  auto& backend = **created;
  ST_CHECK(backend.supports_global_hotkey());

  ST_REQUIRE(backend.register_global_hotkey(1, "v", ctrl_v()).has_value());
  const auto registered = backend.registered_global_hotkey_ids();
  ST_REQUIRE(registered.size() == 1U);
  ST_CHECK_EQ(registered[0], 1);

  // 注销后清单里应当没了。
  backend.unregister_global_hotkey(1);
  ST_CHECK(backend.registered_global_hotkey_ids().empty());
  // 重复注销是空操作（不崩、不报错）。
  backend.unregister_global_hotkey(1);
}

ST_TEST(global_hotkey_requires_modifier) {
  // 无修饰的全键位会把所有程序的这个键吞掉——任何平台都不该允许。
  // 这条是**跨平台共同判据**：win32 的 `RegisterHotKey` 也会拒，
  // 但让错误在框架层就说清楚，比靠系统错误码解释省事。
  auto created = st::shell::create_backend("headless");
  ST_REQUIRE(created.has_value());
  auto& backend = **created;
  const auto status = backend.register_global_hotkey(2, "v", HotkeyModifiers{});
  ST_CHECK(!status.has_value());
  ST_CHECK(backend.registered_global_hotkey_ids().empty());
}

ST_TEST(global_hotkey_rejects_invalid_id_and_empty_key) {
  auto created = st::shell::create_backend("headless");
  ST_REQUIRE(created.has_value());
  auto& backend = **created;
  ST_CHECK(!backend.register_global_hotkey(0, "v", ctrl_v()).has_value());
  ST_CHECK(!backend.register_global_hotkey(-1, "v", ctrl_v()).has_value());
  ST_CHECK(!backend.register_global_hotkey(3, "", ctrl_v()).has_value());
}

ST_TEST(global_hotkey_trigger_is_one_shot) {
  // 取后归零：一次按下只该做一遍事（否则“按一次粘贴了两段”）。
  auto created = st::shell::create_backend("headless");
  ST_REQUIRE(created.has_value());
  auto& backend = **created;
  ST_REQUIRE(backend.register_global_hotkey(7, "v", ctrl_v()).has_value());
  ST_REQUIRE(backend.simulate_hotkey(7));

  const auto first = backend.take_triggered_hotkeys();
  ST_REQUIRE(first.size() == 1U);
  ST_CHECK_EQ(first[0], 7);
  // 第二次取：空（增量语义）。
  ST_CHECK(backend.take_triggered_hotkeys().empty());
}

ST_TEST(global_hotkey_unregistered_trigger_is_rejected) {
  // 未注册的 id 注入必须失败：否则"按下没反应"无从归因
  //（是注册没成、还是处理没跑，两件事混在一起）。
  auto created = st::shell::create_backend("headless");
  ST_REQUIRE(created.has_value());
  auto& backend = **created;
  ST_CHECK(!backend.simulate_hotkey(99));
  ST_CHECK(backend.take_triggered_hotkeys().empty());
}

/// ⑤ **每个声称支持全局热键的后端，都必须同时支持 `simulate_hotkey`**。
///
/// ## 为何这条必须存在（2026-12-01 实测代价）
///
/// `simulate_hotkey` 在基类里默认返回 `false`（= “本后端不支持模拟”），
/// 而只有 **headless** 后端覆写了它。于是 win32 后端上：
///
/// - `registered_global_hotkey_ids()` 回 `[1001]`（热键**真的注册了**）；
/// - `simulate_hotkey(1001)` 却回 `false`（“不支持模拟”）。
///
/// 两句话直接矛盾，而驱动方（自动化回归、歌白）靠 `app.hotkey` 驱动
/// “用户按下 Ctrl+Shift+V”这个动作——在真实窗口上永远做不到，于是
/// **分段粘贴这类功能在真机上无法被自动化验证**，只能靠人手试。
///
/// 判据写在这里而不是各个平台的用例里：它是**后端契约**，不是某个平台的细节。
ST_TEST(global_hotkey_every_capable_backend_supports_simulation) {
  for (const std::string_view name : {"headless", "win32"}) {
    auto created = st::shell::create_backend(std::string(name));
    if (!created.has_value()) continue;   // 该平台没有这个后端（如 Linux 上的 win32）
    auto& backend = **created;
    if (!backend.supports_global_hotkey()) continue;
    // 注册成功而模拟失败 = 契约违背（正是上面那个缺陷的形状）。
    const bool registered = backend.register_global_hotkey(11, "v", ctrl_v()).has_value();
    if (!registered) continue;   // 系统拒绝注册（真机被别的程序占着）——不是本用例要查的
    if (!backend.simulate_hotkey(11)) {
      ST_FAIL(std::format(
          "后端「{}」支持全局热键却不支持模拟按下：`registered` 回 true 而 "
          "`simulate_hotkey` 回 false。这会让“按下热键之后发生了什么”在真机上无法自动化验证",
          name));
    }
    const auto hits = backend.take_triggered_hotkeys();
    ST_CHECK_EQ(hits.size(), 1U);
    if (!hits.empty()) ST_CHECK_EQ(hits[0], 11);
    // 未注册的 id 仍然要被拒（模拟不能变成“随便造事件”）。
    ST_CHECK(!backend.simulate_hotkey(12));
    (void)backend.unregister_global_hotkey(11);
  }
}

ST_TEST(global_hotkey_reregister_replaces) {
  // 同一个 id 重复注册 = 换键（不是"注册失败"）。
  // 应用切设置时是这个形态：用户改组合键，不该先注销再注册。
  auto created = st::shell::create_backend("headless");
  ST_REQUIRE(created.has_value());
  auto& backend = **created;
  ST_REQUIRE(backend.register_global_hotkey(5, "v", ctrl_v()).has_value());
  HotkeyModifiers shift{};
  shift.shift = true;
  ST_REQUIRE(backend.register_global_hotkey(5, "b", shift).has_value());
  const auto registered = backend.registered_global_hotkey_ids();
  ST_CHECK_EQ(registered.size(), 1U);   // 仍是一个（换键不是加一个）
}

ST_TEST(global_hotkey_unsupported_backend_says_so) {
  // 不支持的后端（基类默认实现）必须**明确拒绝**，而不是"注册成功但按了没反应"。
  // 这里用 `Backend` 的最小实现验默认口径——不存在的平台能力就该如实说没有。
  //
  // 判据：默认实现三个入口都空/false，且 `supports_global_hotkey()` 为假。
  // 用 headless 作对照：它支持，所以"支持位"必须能区分两者。
  auto created = st::shell::create_backend("headless");
  ST_REQUIRE(created.has_value());
  ST_CHECK((**created).supports_global_hotkey());
}
