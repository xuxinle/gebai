/// 完整 Skia 管线（`CoverageCorrect::SkiaCorrect`）的回归护栏。
///
/// 本文件钉住四件事，每一条都对应一个"能静默失效"的接线点：
///
/// 1. **模式真的换了位图**：同一字形在两个模式下必须是两份不同的覆盖率。
///    这一条最容易被"改了参数看不出变化"掩盖（缓存键漏字段、分支没接上都表现为此）。
/// 2. **亚像素模式产出三通道**：4 采样 FIR 的通道数必须是 3×像素数，
///    传错长度会让混合端按错误布局解读（症状是"字缺一块"）。
/// 3. **灰度模式满足 Skia 的端点语义**：全 0 采样→0、全满采样→255。
///    这两端不对说明 FIR 归一化或查表索引错了。
/// 4. **单调性**：覆盖率沿笔画边缘不减。校正表若把顺序搞反，
///    画面会出现"边缘比墨心还黑"这种肉眼可见的倒挂。
///
/// 与 `text_coverage_gamma_test` 的分工：那边量「γ 映射对不对」，
/// 这边量「整条 Skia 管线接上了没有」。

#include "st/test/test.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

#include "st/text/skia_glyph.hpp"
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

/// 取某模式下的覆盖率。subpixel 为真时走 LCD 分支。
[[nodiscard]] auto coverage_of(const FontStack& stack, char32_t codepoint,
                               TextRenderer::CoverageCorrect mode, bool subpixel)
    -> std::vector<float> {
  TextRenderer renderer(stack, 1.0f);
  renderer.set_subpixel(subpixel);
  renderer.set_coverage_correct(mode);
  const auto bitmap = renderer.glyph_bitmap_of(codepoint, 15.0f);
  if (bitmap == nullptr) return {};
  return std::vector<float>(bitmap->coverage.begin(), bitmap->coverage.end());
}

[[nodiscard]] auto max_abs_diff(const std::vector<float>& a, const std::vector<float>& b)
    -> float {
  if (a.size() != b.size()) return 999.0f;
  float worst = 0.0f;
  for (std::size_t i = 0; i < a.size(); ++i) {
    worst = std::max(worst, std::abs(a[i] - b[i]));
  }
  return worst;
}

}  // namespace

/// ① 灰度：SkiaCorrect 与 Gamma 必须产出不同的位图。
///
/// 若两者逐位相同，说明 SkiaCorrect 分支根本没被走到（最可能是
/// `glyph_bitmap` 里的 `skia_mode` 判据没接上，或缓存键没区分模式取到了旧位图）。
ST_TEST(skia_full_gray_differs_from_gamma) {
  FontFixture fixture;
  if (!fixture.ok) return;  // 无系统字体时跳过（与既有文字用例同口径）

  bool anyDifference = false;
  for (char32_t cp : {U'A', U'g', U'8', static_cast<char32_t>(0x4E2D)}) {
    const auto gamma = coverage_of(*fixture.stack, cp, TextRenderer::CoverageCorrect::Gamma, false);
    const auto skiaFull =
        coverage_of(*fixture.stack, cp, TextRenderer::CoverageCorrect::SkiaCorrect, false);
    if (gamma.empty() || skiaFull.empty()) continue;
    if (max_abs_diff(gamma, skiaFull) > 0.01f) anyDifference = true;
  }
  ST_CHECK(anyDifference);
}

/// ② 亚像素：SkiaCorrect 必须产出 3 通道，且长度 = 像素数 × 3。
ST_TEST(skia_full_lcd_has_three_channels) {
  FontFixture fixture;
  if (!fixture.ok) return;

  TextRenderer renderer(*fixture.stack, 1.0f);
  renderer.set_subpixel(true);
  renderer.set_coverage_correct(TextRenderer::CoverageCorrect::SkiaCorrect);
  const auto bitmap = renderer.glyph_bitmap_of(U'A', 15.0f);
  if (bitmap == nullptr || bitmap->width == 0) return;

  ST_CHECK(bitmap->format == st::raster::CoverageFormat::Lcd);
  const std::size_t expected = static_cast<std::size_t>(bitmap->width) *
                               static_cast<std::size_t>(bitmap->height) * 3;
  ST_CHECK(bitmap->coverage.size() == expected);
}

/// ③ 灰度端点：满覆盖处必须是满值，空处必须是 0。
///
/// FIR 的系数和是 0x110（>0x100），全满采样经滤波会超过 255 然后被饱和——
/// 这一条正是钉住"饱和发生在除法之后"这个顺序（写反会让满黑变成 255/272 ≈ 94%）。
ST_TEST(skia_full_gray_endpoints) {
  using st::text::skia::MaskGamma;
  const auto mg = MaskGamma::build(0.5f, 0.0f);

  // 构造全满 / 全空的采样行，走 FIR + 查表
  constexpr int kPixels = 8;
  std::vector<std::uint8_t> full(static_cast<std::size_t>(kPixels) * 4, 255);
  std::vector<std::uint8_t> empty(static_cast<std::size_t>(kPixels) * 4, 0);

  const auto lut = [&mg](std::uint8_t v) {
    return mg.table_for(v)[static_cast<std::size_t>(v)];
  };

  const auto fullA8 = st::text::skia::fir_pixel_to_a8(full.data(), kPixels * 4, 2, lut);
  const auto emptyA8 = st::text::skia::fir_pixel_to_a8(empty.data(), kPixels * 4, 2, lut);
  ST_CHECK(fullA8 == 255);   // 满墨心必须是满黑（端点不动）
  ST_CHECK(emptyA8 == 0);    // 空白必须是 0

  // 三通道也各自满
  const auto rgb = st::text::skia::fir_pixel(full.data(), kPixels * 4, 2);
  ST_CHECK(rgb[0] == 255);
  ST_CHECK(rgb[1] == 255);
  ST_CHECK(rgb[2] == 255);
}

/// ④ 校正表单调不减。
///
/// 单调性是"边缘比墨心黑"这类倒挂的唯一护栏；Skia 的公式（先线性混合、
/// 再反解）在数学上保证单调，但实现里任何一处取整方向写错都会破坏它。
ST_TEST(skia_full_lut_is_monotonic) {
  using st::text::skia::MaskGamma;
  for (float contrast : {0.0f, 0.5f, 1.0f}) {
    const auto mg = MaskGamma::build(contrast, 0.0f);
    for (int bucket = 0; bucket < st::text::skia::kNumTables; ++bucket) {
      const auto& table = mg.tables[static_cast<std::size_t>(bucket)];
      bool monotonic = true;
      for (std::size_t i = 1; i < table.size(); ++i) {
        if (table[i] < table[i - 1]) monotonic = false;
      }
      ST_CHECK(monotonic);
    }
  }
}

/// ⑤ 对比度分桶语义：白字（高亮度桶）不受 contrast 影响。
///
/// 这是 Skia `adjustedContrast = contrast · linDst` 的直接后果，
/// 也是"为什么深色主题下 Skia 的 contrast 完全无效"的答案。
ST_TEST(skia_full_contrast_taper_is_preserved) {
  using st::text::skia::MaskGamma;
  const auto withContrast = MaskGamma::build(0.5f, 0.0f);
  const auto withoutContrast = MaskGamma::build(0.0f, 0.0f);

  // 最高桶（桶 7，代表白色文字）：contrast 不应改变它
  bool unchanged = true;
  for (std::size_t i = 0; i < 256; ++i) {
    if (withContrast.tables[7][i] != withoutContrast.tables[7][i]) unchanged = false;
  }
  ST_CHECK(unchanged);

  // 最低桶（黑色文字）：contrast 必须显著改变它
  bool changed = false;
  for (std::size_t i = 0; i < 256; ++i) {
    if (withContrast.tables[0][i] != withoutContrast.tables[0][i]) changed = true;
  }
  ST_CHECK(changed);
}

/// ⑥ 缓存分桶：同一字形在两种模式下必须是两份位图（不同的 cache_key）。
///
/// 这一条防的是"缓存键漏了模式字段"这个最隐蔽的接线错误：
/// 症状是切换模式后画面不变，直到缓存淘汰才"突然生效"。
ST_TEST(skia_full_cache_key_distinguishes_modes) {
  FontFixture fixture;
  if (!fixture.ok) return;

  TextRenderer renderer(*fixture.stack, 1.0f);
  renderer.set_coverage_correct(TextRenderer::CoverageCorrect::Gamma);
  const auto gamma = renderer.glyph_bitmap_of(U'A', 15.0f);
  renderer.set_coverage_correct(TextRenderer::CoverageCorrect::SkiaCorrect);
  const auto skiaFull = renderer.glyph_bitmap_of(U'A', 15.0f);
  if (gamma == nullptr || skiaFull == nullptr) return;

  ST_CHECK(gamma->cache_key != skiaFull->cache_key);
}

/// ⑨ 超采样 > 1 时字形不得被压缩到左半边（回归：2026-12-02 实测缺陷）。
///
/// 缺陷现场：1.5x DPI 下 `set_supersample(1.5)` → 取整 2，画出未字形被水平压缩，
/// 只能看到左半边、内容错乱。根因是采样聚合时只读了前 `kSpp` 列，
/// 而画布横向实际有 `kSpp · supersample` 列，于是只采到了字形左半部。
///
/// ⚠ **两条分支必须分别测**。这条用例是逆向验证逆出来的：
///   · v1 用“墨迹质心” + 对称字形 `H` → 压缩后质心仍在正中，注入 bug 仍全绿；
///   · v2 改用“墨迹右边界比” + 字形 `W`，却只跑了灰度分支——
///     而注入的 bug 在 `rasterize_skia_lcd` 里，灰度路径根本不经过它。
/// 教训：**度量要在真正执行的那条分支上取**，不能拿一条分支的结果推断另一条。
ST_TEST(skia_full_supersample_does_not_compress) {
  FontFixture fixture;
  if (!fixture.ok) return;

  /// 墨迹最右非零列占宽度的比例。压缩到左半边时降到 ~0.5，正常接近 1。
  const auto ink_right_ratio = [](const std::vector<float>& cov, int width, int height)
      -> double {
    if (width <= 0 || height <= 0) return 0.0;
    const std::size_t channels =
        cov.size() / (static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
    int rightmost = -1;
    for (int y = 0; y < height; ++y) {
      for (int x = 0; x < width; ++x) {
        float v = 0.0f;
        for (std::size_t c = 0; c < channels; ++c) {
          v += cov[(static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                    static_cast<std::size_t>(x)) * channels + c];
        }
        if (v > 0.02f && x > rightmost) rightmost = x;
      }
    }
    if (rightmost < 0) return 0.0;
    return static_cast<double>(rightmost + 1) / static_cast<double>(width);
  };

  // 灰度与亚像素**各跑一遍**：两者的采样聚合是两段独立代码，
  // 只测一条会让另一条的同型缺陷完全漏网（这正是本条用例前两版的失误）。
  for (bool subpixel : {false, true}) {
    const auto probe = [&](float ss) -> std::tuple<double, int, float, st::raster::CoverageFormat> {
      TextRenderer renderer(*fixture.stack, ss);
      renderer.set_subpixel(subpixel);
      renderer.set_coverage_correct(TextRenderer::CoverageCorrect::SkiaCorrect);
      const auto bmp = renderer.glyph_bitmap_of(U'W', 15.0f);
      if (bmp == nullptr) return {0.0, 0, 0.0f, st::raster::CoverageFormat::Grayscale};
      // 总墨量：被压缩到左半边时墨量会显著下降（内容丢失）
      float ink = 0.0f;
      for (const float v : bmp->coverage) ink += v;
      return {ink_right_ratio(bmp->coverage, bmp->width, bmp->height), bmp->width, ink,
              bmp->format};
    };

    const auto [r1, w1, ink1, fmt1] = probe(1.0f);
    const auto [r2, w2, ink2, fmt2] = probe(2.0f);
    if (w1 <= 0 || w2 <= 0) continue;

    // 先确认真的走到了预期的那条分支（否则后面的断言测的是别的东西）
    if (subpixel) {
      ST_CHECK(fmt1 == st::raster::CoverageFormat::Lcd);
      ST_CHECK(fmt2 == st::raster::CoverageFormat::Lcd);
    } else {
      ST_CHECK(fmt1 == st::raster::CoverageFormat::Grayscale);
      ST_CHECK(fmt2 == st::raster::CoverageFormat::Grayscale);
    }

    // 超采样只改精度，不改位图尺寸
    ST_CHECK(w1 == w2);
    // 正常：墨迹触及位图右侧；被压缩到左半边时降到 0.5 附近
    ST_CHECK(r1 > 0.85);
    ST_CHECK(r2 > 0.85);
    ST_CHECK(std::abs(r1 - r2) < 0.1);
    // **总墨量守恒**：超采样变密不应丢墨。压缩到左半边时 ss=2 的墨会少一大截
    // （只采到了字形左半）。这一条不依赖字形几何，对任何“内容被截断”都敏感。
    ST_CHECK(ink1 > 1.0f);
    ST_CHECK(std::abs(ink2 - ink1) < ink1 * 0.15f);
  }
}

/// ⑩ FIR 黄金值：钉住**取整方向**。///
/// 这一条是逆向验证逼出来的：上面那些"结构性"断言（通道数、单调性、端点）
/// 在把 `acc / 0x100`（向下取整）改成四舍五入后**全部仍然通过**——
/// 因为端点与饱和段恰好不受影响。所以必须直接钉住一个"商带小数"的具体字节。
///
/// px=4 是阶跃边缘所在像素，其商带小数，两法相差 1：
///   向下取整（Skia 语义）→ [5,31,92]
///   四舍五入             → [6,32,93]
/// 期望值由 Skia 的 `pack4xHToMask`（SkScalerContext.cpp:399-443）算出。
ST_TEST(skia_full_fir_golden_values) {
  constexpr int kPixels = 8;
  std::vector<std::uint8_t> buf(static_cast<std::size_t>(kPixels) * 4, 0);
  for (std::size_t i = 20; i < buf.size(); ++i) buf[i] = 255;

  const auto edge = st::text::skia::fir_pixel(buf.data(), kPixels * 4, 4);
  ST_CHECK(edge[0] == 5);    // 向下取整；四舍五入会给 6
  ST_CHECK(edge[1] == 31);
  ST_CHECK(edge[2] == 92);

  // 全 255 缓冲的中段必须饱和到 255（系数和为 0x110 > 0x100）
  std::vector<std::uint8_t> full(static_cast<std::size_t>(kPixels) * 4, 255);
  const auto sat = st::text::skia::fir_pixel(full.data(), kPixels * 4, 4);
  ST_CHECK(sat[0] == 255);
  ST_CHECK(sat[1] == 255);
  ST_CHECK(sat[2] == 255);
}

/// ⑧ LUT 黄金值：钉住 Skia 默认参数下的具体字节。
///
/// 默认 (gamma=0 即 sRGB, contrast=0.5)、黑字桶（lum=0）的表在几个关键输入上的值。
/// 这些数字是 Skia 公式的直接产物，改动任何一处（色彩空间、量化、取整）都会让它们变。
ST_TEST(skia_full_lut_golden_values) {
  using st::text::skia::MaskGamma;
  const auto mg = MaskGamma::build(0.5f, 0.0f);
  const auto& black = mg.tables[0];

  ST_CHECK(black[0] == 0);      // 全透明仍全透明
  ST_CHECK(black[255] == 255);  // 满覆盖仍满黑
  // 中间调的具体值（Skia 默认参数下，由 SkTMaskGamma_build_correcting_lut 算出）
  ST_CHECK(black[64] == 43);
  ST_CHECK(black[128] == 91);
  ST_CHECK(black[192] == 146);
}

/// ⑪ 亚像素相位必须真的改变位图，且进缓存键。
///
/// Skia 的 `SkPackedGlyphID` 把亚像素位置编进字形 ID，于是同一字形的 4 个相位
/// 是**不同位图**。这条用例钉两件事：
///   1. 不同相位产出不同覆盖率（否则相位没接进轮廓平移）；
///   2. 不同相位的 cache_key 不同（否则会取到上一个相位的位图，
///      症状是“某些字突然变糊/变锐”，且只在缓存淘汰时自愈）。
ST_TEST(skia_full_subpixel_phase_changes_bitmap) {
  FontFixture fixture;
  if (!fixture.ok) return;

  const auto probe = [&](int sx, int sy) {
    TextRenderer renderer(*fixture.stack, 1.0f);
    renderer.set_coverage_correct(TextRenderer::CoverageCorrect::SkiaCorrect);
    // 用宽字形 `W`：平移 1/2 像素后覆盖率变化明显。用 `1` 这种窄字时，
    // 位移落在一个笔画宽度内，覆盖率差异可能小于阈值而误判为“没生效”。
    const auto bmp = renderer.glyph_bitmap_of_phase(U'W', 15.0f, sx, sy);
    if (bmp == nullptr) return std::pair<std::vector<float>, std::uint64_t>{{}, 0};
    return std::pair<std::vector<float>, std::uint64_t>{
        std::vector<float>(bmp->coverage.begin(), bmp->coverage.end()), bmp->cache_key};
  };

  const auto [c0, k0] = probe(0, 0);
  const auto [c2, k2] = probe(2, 0);
  if (c0.empty() || c2.empty()) return;

  // 相位不同 ⇒ 缓存键必须不同（否则会取到上一个相位的位图）
  ST_CHECK(k0 != k2);
  // 相位不同 ⇒ 位图内容必须不同（横向平移 1/2 像素）
  ST_CHECK(c0.size() == c2.size());
  float worst = 0.0f;
  for (std::size_t i = 0; i < std::min(c0.size(), c2.size()); ++i) {
    worst = std::max(worst, std::abs(c0[i] - c2[i]));
  }
  ST_CHECK(worst > 0.05f);
}
