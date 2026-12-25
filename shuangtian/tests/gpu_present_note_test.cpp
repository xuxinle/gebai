/// 「上屏自辩证据」的静态契约：`note()` 报的状态必须由**真的上过屏**驱动。
///
/// ## 为什么这条要读源码
///
/// 要测的行为是「`present()` 成功之后计数器 +1」，而它只能在**真实窗口 + 真实
/// swapchain** 上执行——无头环境里没有 `presenter`，整套路径根本进不去。
/// 于是这个缺陷在 CI 里永远抓不到，只能等人在真机上「屏幕黑但截图正常」时去查，
/// 而那时**唯一能自辩的证据**（`present_note`）恰恰是坏的：
///
/// 实测（2026-12-25）：`PlatformPresenter` 里声明了 `present_count_`，`note()`
/// 靠它区分「已上屏 / 待上屏」，但 `present()` 里**从未自增**它。后果是
/// 曲谱应用与 gallery 两个应用、GPU 路径**已正常上屏**，`renderer_note`
/// 却恒报“待上屏”——把排查引向 swapchain/驱动/DWM，绕了一大圈。
///
/// 这类「诊断字段自己坏了」的缺陷有一个共同特征：**它不产生任何错误**，
/// 只是让人得出错误结论。所以必须有一条能在 CI 里跑的判据把它钉住。
///
/// ## 判据口径（为什么不搜字符串断言实现细节）
///
/// 只要求两件**必要条件**：
/// ① `present_count_` 在 `note()` 之外**至少被自增过一次**；
/// ② 自增点出现在 `swapchain_->Present(` 之后（顺序错了等于「提交前就记账」，
///    失败也会被算成成功）。
/// 不绑具体写法（`++x` / `x += 1` / `x = x + 1` 都认），避免它退化成维护负担。
#include <string>

#include "st/core/fs.hpp"
#include "st/test/test.hpp"

namespace {

constexpr std::string_view kD3d11 = "src/raster/platform_d3d11.cpp";

}  // namespace

ST_TEST(d3d11_present_counter_is_advanced_after_present_succeeds) {
  const auto text = st::fs::read_text(kD3d11);
  ST_REQUIRE(text.has_value());
  const std::string& source = *text;

  // ① 计数器的自增必须存在。三种写法都认（不绑风格）。
  const bool has_increment = source.find("++present_count_") != std::string::npos ||
                             source.find("present_count_ += 1") != std::string::npos ||
                             source.find("present_count_ = present_count_ + 1") !=
                                 std::string::npos;
  // 注释里写清判据的意义：这句话就是失败时要看到的提示。
  // present_count_ 没有任何自增点 ⇒ note() 会永远报“待上屏”，
  // 而那是“屏幕黑但截图正常”时唯一能自辩的证据。
  ST_CHECK(has_increment);

  // ② 自增点必须在 `Present(` 调用之后：先记账会把失败也算成成功。
  const auto present_at = source.find("swapchain_->Present(");
  ST_REQUIRE(present_at != std::string::npos);
  const auto increment_at = source.find("++present_count_");
  if (increment_at != std::string::npos) {
    // 自增出现在 Present() 之前 ⇒ 失败也会被记成已上屏。
    ST_CHECK(increment_at > present_at);
  }
}
