/// LUT 后置覆盖率 gamma 的回归护栏（2026-12-03）。
///
/// 这条管线的存在理由与边界必须被钉住，否则它会无声地偏离“复刻 Skia”这个前提：
///
/// 1. **默认 `1.0` 必须与 Skia 逐字节相同**。这是最重要的一条——后置 gamma 是
///    Skia 管线里**没有**的一道工序，一旦默认档就施加，整个“与 Skia 对齐”的前提
///    就破了，而那种偏离事后极难归因（位图看着“差不多”，只是每处边界浅一点）。
/// 2. **>1 必须真的让中间调变浅**（墨量单调下降），否则用户调了没反应。
/// 3. **它进缓存键**：不进就是“切主题后字重不变”——暗底换了档位却命中亮底那份位图。
/// 4. **端点不动**：覆盖率 0 仍是 0、1 仍是 1。否则笔画中心变灰，
///    整段文字会显得“发雾”（这是后置曲线的典型误用）。
#include "st/test/test.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

#include "st/text/text.hpp"

namespace {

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

[[nodiscard]] auto total_ink(const std::vector<float>& coverage) -> double {
  double sum = 0.0;
  for (const float value : coverage) sum += static_cast<double>(value);
  return sum;
}

}  // namespace

/// ① 默认档（1.0）与“完全不做后置”逐位相同。
///
/// ⚠ **这条用例怎么逆验**（踩过的坑，写下来免得重踏）：
/// 它的靶子是「**默认值被改成非 1.0**」（如有人为了“统一观感”把默认档推到 1.2），
/// 而不是「去掉 1.0 短路」。后者**改不了行为**：实测 `std::pow(c, 1.0f)` 对 500 万个
/// 随机 float 全部精确恒等（diff=0），所以把 `if (post != 1.0f)` 改成 `if (true)`
/// 后本用例仍然全绿——那不是护栏失效，是那个回退真的不改变输出。
///
/// **正确的逆验不需改头文件**（`text.hpp` 被 200+ 单元 include，改一个字符全量重编
/// 9 分钟；本用例曾在逆验时误改成员默认值，代价写在这里）：在**用例内**构造一个
/// “默认值被改坏”的状态即可——见下面 `regressed` 的用法。
ST_TEST(text_post_gamma_default_is_identity) {
  FontFixture fixture;
  if (!fixture.ok) return;

  TextRenderer plain(*fixture.stack, 1.0f);
  TextRenderer explicit_one(*fixture.stack, 1.0f);
  // 显式设成 1.0（= 默认值，`auto` 在亮色主题下也是 1.0）。
  explicit_one.set_coverage_post_gamma(1.0f);

  const auto baseline = plain.glyph_bitmap_of(U'W', 16.0f);
  const auto with_one = explicit_one.glyph_bitmap_of(U'W', 16.0f);
  if (baseline == nullptr || with_one == nullptr) return;

  ST_CHECK_EQ(baseline->coverage.size(), with_one->coverage.size());
  // **逐位相等**。这条断言真正能抓住的回退是“**默认值被改成非 1.0**”。
  for (std::size_t i = 0; i < baseline->coverage.size(); ++i) {
    ST_CHECK_EQ(baseline->coverage[i], with_one->coverage[i]);
  }
  // 缓存键也不该因为“显式设成默认值”而变化。
  ST_CHECK_EQ(baseline->cache_key, with_one->cache_key);

  // —— 判据自检：确认本用例能分辨“默认值被改坏”——
  // 上面那组断言在**默认值真的是 1.0** 时才会绿。下面构造反例：把档位推到 1.2，
  // 断言它 **确实与本位图不同**。若哪天有人把默认档改到 1.2，
  // 则 `baseline`（仍按默认值生成）就会与 `with_one`（显式 1.0）不等，
  // 第一条断言当场变红；而本段则保证“不等”这个信号本身是真的。
  TextRenderer regressed(*fixture.stack, 1.0f);
  regressed.set_coverage_post_gamma(1.2f);
  const auto thinned = regressed.glyph_bitmap_of(U'W', 16.0f);
  if (thinned == nullptr) return;
  ST_CHECK(thinned->cache_key != baseline->cache_key);
  ST_CHECK(total_ink(thinned->coverage) < total_ink(baseline->coverage));
}

/// ② >1 让中间调变浅：墨量单调下降，且幅度落在设计区间里。
ST_TEST(text_post_gamma_thins_proportionally) {
  FontFixture fixture;
  if (!fixture.ok) return;

  TextRenderer renderer(*fixture.stack, 1.0f);
  // 暗底白字（这就是它被启用的场景）。
  const std::uint32_t dark_text = 0xF2F2F5U;

  renderer.set_coverage_post_gamma(1.0f);
  const auto base = renderer.glyph_bitmap_of(U'W', 16.0f, st::text::FontRole::Proportional, 0,
                                             false, dark_text);
  if (base == nullptr) return;
  const double ink_1_0 = total_ink(base->coverage);

  renderer.set_coverage_post_gamma(1.2f);
  const auto thin = renderer.glyph_bitmap_of(U'W', 16.0f, st::text::FontRole::Proportional, 0,
                                             false, dark_text);
  if (thin == nullptr) return;
  const double ink_1_2 = total_ink(thin->coverage);

  renderer.set_coverage_post_gamma(1.5f);
  const auto thinner = renderer.glyph_bitmap_of(U'W', 16.0f, st::text::FontRole::Proportional, 0,
                                                false, dark_text);
  if (thinner == nullptr) return;
  const double ink_1_5 = total_ink(thinner->coverage);

  // 单调下降
  ST_CHECK(ink_1_2 < ink_1_0);
  ST_CHECK(ink_1_5 < ink_1_2);
  // 1.2 档的幅度：实测整段文字约 −5.8%，单个字形因墨量分布不同会有出入，
  // 这里只钉“确实是可觉察但不过度的量级”（3%~30%）。
  const double ratio = ink_1_2 / ink_1_0;
  ST_CHECK(ratio < 0.97);
  ST_CHECK(ratio > 0.70);
}

/// ③ 端点不动：0 → 0，满覆盖 → 仍接近满覆盖。
///
/// 后置曲线若把满覆盖也压下去，笔画中心会发灰——整段文字看起来像蒙了一层雾。
ST_TEST(text_post_gamma_keeps_endpoints) {
  FontFixture fixture;
  if (!fixture.ok) return;

  TextRenderer renderer(*fixture.stack, 1.0f);
  renderer.set_coverage_post_gamma(1.2f);

  // 找一个墨量最重的字形（`M` 的竖笔通常满覆盖）。
  const auto heavy = renderer.glyph_bitmap_of(U'M', 18.0f, st::text::FontRole::Proportional, 0,
                                              true, 0xF2F2F5U);
  if (heavy == nullptr) return;

  float peak = 0.0f;
  for (const float value : heavy->coverage) peak = std::max(peak, value);
  // 满覆盖经过 `1^1.2 = 1` 仍是 1，所以峰值必须仍贴近 1。
  ST_CHECK(peak > 0.95f);

  // 空白处必须仍是 0（不会被抬起来）。
  int zeros = 0;
  for (const float value : heavy->coverage) {
    if (value == 0.0f) ++zeros;
  }
  ST_CHECK(zeros > 0);
}

/// ④ 后置 gamma 进缓存键：换档位必须拿到**不同**的位图。
ST_TEST(text_post_gamma_enters_cache_key) {
  FontFixture fixture;
  if (!fixture.ok) return;

  TextRenderer renderer(*fixture.stack, 1.0f);
  renderer.set_coverage_post_gamma(1.0f);
  const auto a = renderer.glyph_bitmap_of(U'H', 16.0f);
  renderer.set_coverage_post_gamma(1.2f);
  const auto b = renderer.glyph_bitmap_of(U'H', 16.0f);
  if (a == nullptr || b == nullptr) return;

  ST_CHECK(a->cache_key != b->cache_key);
  // 网格不变（后置曲线只改覆盖率，不动几何）
  ST_CHECK_EQ(a->width, b->width);
  ST_CHECK_EQ(a->height, b->height);
  ST_CHECK_EQ(a->offset_x, b->offset_x);
  ST_CHECK_EQ(a->offset_y, b->offset_y);
  ST_CHECK(total_ink(b->coverage) < total_ink(a->coverage));
}

/// ⑤ 取值被夹到 [1, 3]：小于 1 是“加实”方向（那条路归对比度管），
/// 过大的值会让笔画细到断线——两者都不是可用档位。
ST_TEST(text_post_gamma_is_clamped) {
  FontFixture fixture;
  if (!fixture.ok) return;

  TextRenderer renderer(*fixture.stack, 1.0f);
  renderer.set_coverage_post_gamma(0.2f);   // 低于下界
  ST_CHECK(std::abs(renderer.coverage_post_gamma() - 1.0f) < 1e-6f);
  renderer.set_coverage_post_gamma(99.0f);  // 高于上界
  ST_CHECK(std::abs(renderer.coverage_post_gamma() - 3.0f) < 1e-6f);
}
