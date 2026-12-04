/// 字形**预热**：`warm_text` 建好的位图，绘制时**必须命中**（否则预热是空转）。
///
/// 这条用例的由来（2026-12-04）：画廊各页全部常驻（`set_visible` 切换），但
/// **首次显示某页要 262~793 ms**，其中 `paint` 占 95%+、`layout` 只 1~2 ms——
/// 就是首次字形栅格化；同一页再次显示只要 25~52 ms。于是想「空闲时先预热」。
///
/// 但预热有一个**极易踩空的失败模式**，和「缓存装不下」那种不同：
/// 「预热跑完了、看起来也没报错，但绘制时全部未命中」——原因是**像素尺寸口径
/// 不一致**。`draw` 里算的是 `size * device_scale`，而历史上 `glyph_bitmap_of`
/// 走的是 `size * supersample`；两者只有在数值巧合时才落到同一个 `size_key` 档。
/// 那种情况下预热会安静地写进另一档缓存，**功能上完全看不出来**。
///
/// 所以这里不复刻内部公式，而是**从外部行为断言**：预热后用同一个
/// `device_scale` 绘制，`cache_entries()` 不得再增长。
///
/// 逆向验证（这条用例真的拦得住）：把 `warm_codepoint` 里的
/// `size * device_scale` 改回 `size * supersample()`，在 `device_scale=1.5` /
/// `supersample=1.0` 下必须变红。

#include "st/test/test.hpp"

#include <memory>
#include <string>
#include <vector>

#include "st/core/log.hpp"
#include "st/math/color.hpp"
#include "st/raster/canvas.hpp"
#include "st/text/text.hpp"

namespace {

using st::math::Color;
using st::math::Point;
using st::raster::Canvas;
using st::text::FontRole;
using st::text::FontStack;
using st::text::TextRenderer;

struct FontFixture {
  std::unique_ptr<FontStack> stack{};
  bool ok{false};
  FontFixture() {
    if (auto loaded = FontStack::system_default(); loaded.has_value()) {
      stack = std::make_unique<FontStack>(std::move(*loaded));
      ok = !stack->empty();
    }
  }
};

/// 与真实界面一致的组合：中文 + 拉丁混排（单选中文会让「返回 0 个新建」也可能
/// 因为字体栈缺字形而通过——那是假绿）。
constexpr std::string_view kText = "预热字形 table 缓存 width";

}  // namespace

ST_TEST(text_warm_glyphs_are_hit_by_draw) {
  FontFixture fixture;
  if (!fixture.ok) return;   // 无系统字体：本用例无意义（与同目录其它用例一致）

  TextRenderer renderer(*fixture.stack, 1.0f);
  constexpr float kSize = 14.0f;
  constexpr float kScale = 1.5f;   // 非 1.0：正是它与 supersample 不一致才会暴露口径错
  constexpr int kWidth = 640;
  constexpr int kHeight = 64;

  const std::size_t before = renderer.cache_entries();
  // 文字色也要与绘制一致：Skia 的覆盖率校正表按**文字色**挑桶（`luminance_bucket`），
  // 深字与浅字是两份不同的位图。用白字绘制就必须用白字预热。
  const std::size_t created =
      renderer.warm_text(kText, kSize, kScale, FontRole::Monospace, false, 0xFFFFFFU);
  const std::size_t after_warm = renderer.cache_entries();

  // ① 预热真的建了位图（否则后面的断言会「因为什么都没做而通过」）
  ST_CHECK(created > 0U);
  ST_CHECK(after_warm > before);

  // ② 用**同一个** device_scale 绘制，不得再新建任何位图
  //
  // ⚠ 这里必须显式 `set_device_scale(kScale)`：`Canvas` 默认 scale 是 **1.0**，
  // 而 `draw` 用 `canvas.device_scale()` 算像素尺寸。不设的话预热（1.5）与绘制（1.0）
  // 落在不同 `size_key` 档，断言会红——但那是**测试站错了位置**，不是预热失效。
  // 真实界面里两者天然一致（画布 scale = 窗口 DPI）；调用方要负责的只是
  // 「拿**绘制用那个画布**的 scale 去预热」。
  Canvas canvas{kWidth, kHeight};
  canvas.set_device_scale(kScale);
  canvas.clear(Color{0, 0, 0, 0});
  (void)renderer.draw(canvas, kText, Point{4.0f, 40.0f}, kSize, Color{0xFF, 0xFF, 0xFF, 0xFF},
                      FontRole::Monospace);
  const std::size_t after_draw = renderer.cache_entries();
  ST_CHECK_EQ(after_draw, after_warm);
}

ST_TEST(text_warm_glyphs_scale_must_match_draw) {
  // 反面的钉子：**用错 device_scale 预热时，绘制必然仍有新建**。
  //
  // 如果没有这条，「预热命中」那条断言可能因为 `size_key` 量化得太粗而永远成立
  // ——那时预热对任何 scale 都"有效"，也就意味着它其实没有真正区分口径，
  // 而真实界面在别的 DPI 上仍会全部未命中。
  FontFixture fixture;
  if (!fixture.ok) return;

  TextRenderer renderer(*fixture.stack, 1.0f);
  constexpr float kSize = 14.0f;
  constexpr float kDrawScale = 1.5f;   // draw 用的（下面绘制处显式写 1.5f 会与它脱节）
  constexpr float kWrongScale = 1.0f;   // 预热用的，与 draw 不同
  constexpr int kWidth = 640;
  constexpr int kHeight = 64;

  (void)renderer.warm_text(kText, kSize, kWrongScale, FontRole::Monospace);
  const std::size_t after_warm = renderer.cache_entries();

  Canvas canvas{kWidth, kHeight};
  canvas.clear(Color{0, 0, 0, 0});
  // 注意：`draw` 的 `device_scale` 来自 `canvas.device_scale()`，而 `Canvas` 默认 1.0。
  // 所以这里必须让画布的 scale 等于 `kDrawScale`，否则测的是另一件事。
  canvas.set_device_scale(kDrawScale);
  (void)renderer.draw(canvas, kText, Point{4.0f, 40.0f}, kSize, Color{0xFF, 0xFF, 0xFF, 0xFF},
                      FontRole::Monospace);

  // 1.0 × 14 = 14.0 与 1.5 × 14 = 21.0，`size_key` 量化档位不同 ⇒ 必须新建。
  ST_CHECK(renderer.cache_entries() > after_warm);
}

ST_TEST(text_warm_codepoint_is_idempotent) {
  // 重复预热必须**幂等**（第二次返回 0 个新建）——否则"按预算切片反复调用"
  // 的调度器会永远认为还有活干，把主线程占满。
  FontFixture fixture;
  if (!fixture.ok) return;

  TextRenderer renderer(*fixture.stack, 1.0f);
  const std::size_t first =
      renderer.warm_codepoint(U'预', 14.0f, 1.5f, FontRole::Monospace, false, 0xFFFFFFU);
  const std::size_t second =
      renderer.warm_codepoint(U'预', 14.0f, 1.5f, FontRole::Monospace, false, 0xFFFFFFU);
  ST_CHECK(first > 0U);
  ST_CHECK_EQ(second, 0U);
}

ST_TEST(text_warm_glyphs_do_not_change_rendering) {
  // 预热**不得改变画面**：预热过与没预热过的渲染结果必须逐像素一致。
  //
  // 这条防的是「预热写进了错误的缓存条目」——那时绘制会命中一份内容不对的位图，
  // 症状是「字变了样」而不是「慢」。与 `text_glyph_integrity_test.cpp` 同一诉求，
  // 但那条验的是"有缓存 vs 无缓存"，这条验的是"预热过的缓存 vs 干净的缓存"。
  FontFixture fixture;
  if (!fixture.ok) return;

  constexpr float kSize = 14.0f;
  constexpr float kScale = 1.5f;
  constexpr int kWidth = 640;
  constexpr int kHeight = 64;

  const auto render_once = [&](bool warm) {
    TextRenderer renderer(*fixture.stack, 1.0f);
    if (warm) (void)renderer.warm_text(kText, kSize, kScale, FontRole::Monospace, false, 0xFFFFFFU);
    Canvas canvas{kWidth, kHeight};
    canvas.set_device_scale(kScale);
    canvas.clear(Color{0, 0, 0, 0});
    (void)renderer.draw(canvas, kText, Point{4.0f, 40.0f}, kSize,
                        Color{0xFF, 0xFF, 0xFF, 0xFF}, FontRole::Monospace);
    return std::vector<std::uint32_t>(canvas.pixels().begin(), canvas.pixels().end());
  };

  const auto cold = render_once(false);
  const auto warm = render_once(true);
  ST_CHECK_EQ(cold.size(), warm.size());

  std::size_t differing = 0;
  for (std::size_t index = 0; index < cold.size(); ++index) {
    if (cold[index] != warm[index]) ++differing;
  }
  ST_CHECK_EQ(differing, std::size_t{0});
}
