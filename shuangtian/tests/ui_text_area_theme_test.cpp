/// `TextArea` 底色/描边必须随主题重落。
///
/// ## 钉的是什么（2026-12-02 用户截图反馈）
///
/// 切到亮色主题后，整页都亮了，**只有多行文本框还是一块暗色**。
///
/// 根因：底色只在 `measure` 里由 `sync_control_style` 做一次“未设则填”，
/// 填完 `style.background.a != 0` 就再也不会改，而 `paint_box`（基类通用路径）
/// 正是用 `style_.background` 画整块背景的——它永久停在首次主题上。
///
/// `Input` 在 2026-10-18 修过完全一样的缺陷（`Input::apply_theme`），
/// `TextArea` 漏了。本文件两条用例分别钉住「属性面回读」与「像素」。
///
/// ## 为什么必须同时钉两层
///
/// - 属性面（`style().background`）：它供给 `visual` 树、属性快照与 `paint_box`；
/// - 像素：`paint_content` 里有一段“补状态色差异”的分支，理论上可能
///   绕过 `style_.background` 自己填色 —— 只看属性会漏掉那条路。

#include <cstdint>
#include <format>
#include <string>

#include "st/test/test.hpp"

#include "st/math/color.hpp"
#include "st/raster/canvas.hpp"
#include "st/ui/components/input/input_box.hpp"
#include "st/ui/components/input/text_area.hpp"
#include "st/ui/style/theme.hpp"

#include "tests/support/text_port_fixtures.hpp"

namespace {

using st::math::Color;

constexpr Color kCanvasBackground{0x10, 0x20, 0x30, 0xFF};
constexpr float kBoxWidth{400.0f};
constexpr float kBoxHeight{200.0f};

/// 一个已布局好的 `TextArea`，带真实文本端口（无端口时行布局全退化）。
struct Harness {
  st::test::FixedAdvanceTextPort port;
  st::ui::Theme theme{st::ui::Theme::dark()};
  st::ui::TextArea area;

  Harness() {
    area.set_text("第一行\n第二行\n第三行");
    area.style().width = kBoxWidth;
    area.style().height = kBoxHeight;
    relayout();
  }

  /// 当前主题的绘制上下文。
  ///
  /// 为何不存成成员：`RenderContext::theme` 是 `const Theme&`，
  /// 换主题时无法对它赋值（只能重建整个上下文），而重建只有这一处需要。
  [[nodiscard]] auto ctx() const -> st::ui::RenderContext {
    return st::ui::RenderContext{theme, &port, 0.0};
  }

  /// 换主题并**按真实流程**重落样式 + 重排。
  /// 真实链路是 `UiRoot::set_theme` → 逐元素 `apply_theme` → 下一帧 layout，
  /// 这里照样走一遍，不从测试里直接改 `style_`。
  void retheme(const st::ui::Theme& next) {
    theme = next;
    area.apply_theme(next);
    relayout();
  }

  void relayout() {
    const auto context = ctx();
    area.measure(context, st::ui::Constraints{.max_width = kBoxWidth,
                                              .max_height = kBoxHeight,
                                              .available_width = kBoxWidth,
                                              .available_height = kBoxHeight});
    area.arrange(context, st::math::Rect{0.0f, 0.0f, kBoxWidth, kBoxHeight});
  }

  /// 把元素画进已知底色的画布，返回画布。
  [[nodiscard]] auto render() const -> st::raster::Canvas {
    st::raster::Canvas canvas(static_cast<int>(kBoxWidth), static_cast<int>(kBoxHeight));
    canvas.clear(kCanvasBackground);
    const auto context = ctx();
    area.paint(context, canvas);
    return canvas;
  }
};

/// 画布中心附近的平均亮度（0~765）：用来看“这块底是亮的还是暗的”，
/// 不比具体色值，主题换了判据仍成立。
[[nodiscard]] auto center_luma(const st::raster::Canvas& canvas) -> int {
  const auto pixels = canvas.pixels();
  const int width = canvas.width();
  const int height = canvas.height();
  // 取框内中段一块（避开圆角与边框）：宽 40%~60%、高 40%~60%。
  const int x0 = width * 4 / 10;
  const int x1 = width * 6 / 10;
  const int y0 = height * 4 / 10;
  const int y1 = height * 6 / 10;
  std::int64_t sum = 0;
  std::int64_t count = 0;
  for (int y = y0; y < y1; ++y) {
    for (int x = x0; x < x1; ++x) {
      const std::size_t index = static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                                static_cast<std::size_t>(x);
      if (index >= pixels.size()) continue;
      const std::uint32_t raw = pixels[index];
      sum += static_cast<std::int64_t>((raw >> 16U) & 0xFFU) +
             static_cast<std::int64_t>((raw >> 8U) & 0xFFU) +
             static_cast<std::int64_t>(raw & 0xFFU);
      ++count;
    }
  }
  return count == 0 ? 0 : static_cast<int>(sum / count);
}

}  // namespace

/// 属性面：切主题后 `style().background` 必须跟着变。
ST_TEST(textarea_style_background_follows_theme_switch) {
  Harness harness;
  const Color dark_bg = harness.area.style().background;
  ST_REQUIRE(dark_bg.a > 0);

  harness.retheme(st::ui::Theme::light());
  const Color light_bg = harness.area.style().background;

  if (dark_bg.r == light_bg.r && dark_bg.g == light_bg.g && dark_bg.b == light_bg.b) {
    ST_FAIL(std::format(
        "切到亮色主题后 TextArea 的 style().background 没变（仍是 #{:02x}{:02x}{:02x}）。"
        "这是「底色只在 measure 里未设则填一次、之后永久停在首次主题」的旧缺陷形态",
        dark_bg.r, dark_bg.g, dark_bg.b));
  }
}

/// 像素：切主题后框内**明显变亮**（独立于属性面的第二把尺子）。
ST_TEST(textarea_pixels_brighten_after_theme_switch) {
  Harness harness;
  const int dark_luma = center_luma(harness.render());

  harness.retheme(st::ui::Theme::light());
  const int light_luma = center_luma(harness.render());

  // 亮色主题的 `surface_sunken` 远亮于暗色主题的那个；留足余量避免误判。
  if (light_luma <= dark_luma) {
    ST_FAIL(std::format(
        "切到亮色主题后框内亮度没有上升（暗={} → 亮={}，判据：亮必须 > 暗）。"
        "像素与属性面必须同向，只修属性面不修 paint_box 路径时这里会红",
        dark_luma, light_luma));
  }
}

/// 逆向对照：**显式设置过的底色不能被主题覆盖**（否则调用方的定制会失效）。
///
/// 顺序必须按真实链路：`UiRoot` 挂载时**先** `apply_theme`（主题接管、记下
/// `applied_theme_bg_`），**随后**才轮到调用方的构造回调设色。
/// 不按这个顺序摆（先设色、再首次套主题）时，框架无从区分“这个色是调用方设的”
/// 与“这个色是 `sync_control_style` 首轮填的”，那不属于本用例的判据。
ST_TEST(textarea_explicit_background_survives_theme_switch) {
  Harness harness;
  // ① 首轮主题接管（真实链路里发生在挂载时）
  harness.retheme(st::ui::Theme::dark());

  // ② 调用方显式设色（真实链路里发生在构造回调里）
  constexpr Color kCustom{0xAB, 0xCD, 0xEF, 0xFF};
  harness.area.style().background = kCustom;
  harness.relayout();

  // ③ 再切主题：调用方的色必须保住
  harness.retheme(st::ui::Theme::light());
  const Color after = harness.area.style().background;
  if (after.r != kCustom.r || after.g != kCustom.g || after.b != kCustom.b) {
    ST_FAIL(std::format(
        "调用方显式设的底色被主题覆盖了（期望 #{:02x}{:02x}{:02x}，实际 #{:02x}{:02x}{:02x}）——"
        "「显式设置优先」必须保住",
        kCustom.r, kCustom.g, kCustom.b, after.r, after.g, after.b));
  }
}
