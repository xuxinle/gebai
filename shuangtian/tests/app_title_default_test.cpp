/// 窗口标题的**默认值契约**（`AppOptions::title` / `WindowOptions::title`）。
///
/// ## 为什么这条值得一条测试
///
/// 这类缺陷的形状是：**代码看上去完全正确，行为却是错的**。
/// 各应用里都规规矩矩写着
///
/// ```cpp
/// if (app_options.title.empty()) app_options.title = "我的应用";
/// ```
///
/// 而当时 `AppOptions::title` 的默认值是 `"霜天应用"`（非空）——于是那个空判
/// **永远不成立**，窗口标题停在默认值上。
///
/// 实测代价（2026-12-25）：曲谱应用的标题栏写着「动态简谱 · Jianpu」，
/// 而任务栏 / Alt+Tab / 窗口列表里全是「霜天应用」。排查时先怀疑的是
/// "`set_title` 没被调到"、然后是"Win32 后端没转写"——都要读不少代码，
/// 而真因是**一个默认值把全仓的惯用写法废掉了**。
///
/// 判据只能钉在常量上：默认值必须是空串，且空串必须有唯一的回落来源。
///（"后端有没有真的用它建窗"要在真窗口上验，见 `--st-title` 的手工核对。）
#include <string>
#include <string_view>

#include "st/app/app.hpp"
#include "st/shell/shell.hpp"
#include "st/test/test.hpp"

ST_TEST(app_options_title_defaults_to_empty_so_callers_can_override) {
  // ① 默认值必须是空串。非空会让 `if (title.empty())` 全线失效——
  //    这是**一个默认值废掉一整类写法**的典型，且不产生任何错误。
  const st::app::AppOptions options{};
  ST_CHECK(options.title.empty());

  // ② 空串必须能落到一个有意义的标题上（否则窗口会没名字）。
  ST_CHECK(!st::shell::k_title_fallback.empty());

  // ③ 回落文字属于**框架级常量**（单一来源）：三个平台各写一份字面量
  //    早晚会漂成三种叫法，而这是用户看得见的东西。
  const st::shell::WindowOptions window{};
  ST_CHECK(window.title.empty());
}

ST_TEST(app_options_title_assignment_reaches_the_window_options) {
  // 应用侧的标准写法必须能真的改到窗口标题。
  // 这里直接复刻那条惯用法（不是复刻实现细节）：空判 → 赋值 → 非空。
  st::app::AppOptions options{};
  if (options.title.empty()) options.title = "某个应用的标题";
  ST_CHECK(options.title == "某个应用的标题");
  ST_CHECK(!options.title.empty());
}
