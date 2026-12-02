/// Skia 渲染管线的回归护栏（当前**唯一**渲染路径）。
///
/// 本文件钉住八件事，每一条都对应一个"能静默失效"的接线点：
///
/// 1. **亚像素模式产出三通道**：4 采样 FIR 的通道数必须是 3×像素数，
///    传错长度会让混合端按错误布局解读（症状是"字缺一块"）。
/// 2. **端点语义**：全 0 采样→0、全满采样→255。这两端不对说明 FIR 归一化
///    或查表索引错了。
/// 3. **校正表单调性**：覆盖率沿笔画边缘不减。表若把顺序搞反，
///    画面会出现"边缘比墨心还黑"这种肉眼可见的倒挂。
/// 4. **超采样 > 1 不压缩字形**：画布宽度算错会让字形被压到左半边
///    （1.5x DPI 曾实测踩到）。
/// 5~7. **黄金值**：直接钉住 Skia 公式在默认参数下算出的具体字节。
/// 8. **亚像素相位**：同一字形的不同相位必须是不同位图（且缓存键不同）。

#include "st/test/test.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <tuple>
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

}  // namespace

/// ① 亚像素模式必须产出 3 通道，且长度 = 像素数 × 3。
ST_TEST(skia_lcd_has_three_channels) {
  FontFixture fixture;
  if (!fixture.ok) return;

  TextRenderer renderer(*fixture.stack, 1.0f);
  renderer.set_subpixel(true);
  const auto bitmap = renderer.glyph_bitmap_of(U'A', 15.0f);
  if (bitmap == nullptr || bitmap->width == 0) return;

  ST_CHECK(bitmap->format == st::raster::CoverageFormat::Lcd);
  const std::size_t expected = static_cast<std::size_t>(bitmap->width) *
                               static_cast<std::size_t>(bitmap->height) * 3;
  ST_CHECK(bitmap->coverage.size() == expected);
}

/// ② 灰度端点：满覆盖必须是满值，空处必须是 0。
///
/// FIR 的系数和是 0x110（>0x100），全满采样经滤波会超过 255 然后被饱和——
/// 这一条钉住"饱和发生在除法之后"（写反会让满黑变成 255/272 ≈ 94%）。
ST_TEST(skia_gray_endpoints) {
  using st::text::skia::MaskGamma;
  const auto mg = MaskGamma::build(0.5f, 0.0f);

  constexpr int kPixels = 8;
  std::vector<std::uint8_t> full(static_cast<std::size_t>(kPixels) * 4, 255);
  std::vector<std::uint8_t> empty(static_cast<std::size_t>(kPixels) * 4, 0);

  const auto lut = [&mg](std::uint8_t v) {
    return mg.table_for(v)[static_cast<std::size_t>(v)];
  };

  ST_CHECK(st::text::skia::fir_pixel_to_a8(full.data(), kPixels * 4, 2, lut) == 255);
  ST_CHECK(st::text::skia::fir_pixel_to_a8(empty.data(), kPixels * 4, 2, lut) == 0);

  const auto rgb = st::text::skia::fir_pixel(full.data(), kPixels * 4, 2);
  ST_CHECK(rgb[0] == 255);
  ST_CHECK(rgb[1] == 255);
  ST_CHECK(rgb[2] == 255);
}

/// ③ 校正表单调不减（防"边缘比墨心黑"的倒挂）。
ST_TEST(skia_lut_is_monotonic) {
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

/// ④ 对比度分桶语义：白字（高亮度桶）不受 contrast 影响。
///
/// 这是 `adjustedContrast = contrast · linDst` 的直接后果。
ST_TEST(skia_contrast_taper_is_preserved) {
  using st::text::skia::MaskGamma;
  const auto withContrast = MaskGamma::build(0.5f, 0.0f);
  const auto withoutContrast = MaskGamma::build(0.0f, 0.0f);

  bool unchanged = true;
  for (std::size_t i = 0; i < 256; ++i) {
    if (withContrast.tables[7][i] != withoutContrast.tables[7][i]) unchanged = false;
  }
  ST_CHECK(unchanged);

  bool changed = false;
  for (std::size_t i = 0; i < 256; ++i) {
    if (withContrast.tables[0][i] != withoutContrast.tables[0][i]) changed = true;
  }
  ST_CHECK(changed);
}

/// ⑤ 超采样 > 1 时字形不得被压缩到左半边（回归：2026-12-02 实测缺陷）。
///
/// 缺陷现场：1.5x DPI 下 `set_supersample(1.5)` → 取整 2，字形被水平压缩，
/// 只能看到左半边。根因是采样聚合只读了前 `kSpp` 列，
/// 而画布横向实际有 `kSpp · supersample` 列。
///
/// ⚠ **两条分支必须分别测**，且要确认真的走到了预期分支：
///   · v1 用"墨迹质心" + 对称字形 `H` → 压缩后质心仍在正中，注入 bug 仍全绿；
///   · v2 改用"墨迹右边界" + 字形 `W`，却只跑灰度分支——而缺陷在 LCD 分支。
ST_TEST(skia_supersample_does_not_compress) {
  FontFixture fixture;
  if (!fixture.ok) return;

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

  for (bool subpixel : {false, true}) {
    const auto probe =
        [&](float ss) -> std::tuple<double, int, float, st::raster::CoverageFormat> {
      TextRenderer renderer(*fixture.stack, ss);
      renderer.set_subpixel(subpixel);
      const auto bmp = renderer.glyph_bitmap_of(U'W', 15.0f);
      if (bmp == nullptr) return {0.0, 0, 0.0f, st::raster::CoverageFormat::Grayscale};
      float ink = 0.0f;
      for (const float v : bmp->coverage) ink += v;
      return {ink_right_ratio(bmp->coverage, bmp->width, bmp->height), bmp->width, ink,
              bmp->format};
    };

    const auto [r1, w1, ink1, fmt1] = probe(1.0f);
    const auto [r2, w2, ink2, fmt2] = probe(2.0f);
    if (w1 <= 0 || w2 <= 0) continue;

    // 先确认真的走到了预期的那条分支
    if (subpixel) {
      ST_CHECK(fmt1 == st::raster::CoverageFormat::Lcd);
      ST_CHECK(fmt2 == st::raster::CoverageFormat::Lcd);
    } else {
      ST_CHECK(fmt1 == st::raster::CoverageFormat::Grayscale);
      ST_CHECK(fmt2 == st::raster::CoverageFormat::Grayscale);
    }

    ST_CHECK(w1 == w2);
    ST_CHECK(r1 > 0.85);
    ST_CHECK(r2 > 0.85);
    // **不再断言 `|r1 − r2| < 0.1`**（2026-12-02，换成解析面积光栅化后）：
    //
    // 那条断言原本隐含一个前提——「supersample 只影响采样精度，不改几何」。
    // 在采样法下这个前提成立（两档的差别只在抗锯齿的离散度）。而解析法下
    // 覆盖率是**精确值**、与 supersample 无关；supersample 只剩一个作用：
    // 决定位图留白对齐的粒度（`align_down/align_up`），于是两档的
    // `offset_x` 可以差一个物理像素——右边界比随之不同。
    //
    // 仍然钉住的东物才是缺陷本体：**字形宽度不变、墨迹不得被压到左半边**
    // （缺陷现场是 1.5x DPI 下只看到左半边，那时 r2 会降到 0.5 量级）。
    ST_CHECK(ink1 > 1.0f);
    ST_CHECK(std::abs(ink2 - ink1) < ink1 * 0.15f);
  }
}

/// ⑥ FIR 黄金值：钉住**取整方向**。
///
/// 结构性断言（通道数/单调性/端点）在把 `acc / 0x100` 改成四舍五入后
/// **全部仍然通过**——它们不碰带小数的商。所以必须直接钉住具体字节。
/// px=4 是阶跃边缘所在像素，两法相差 1：向下取整 [5,31,92]、四舍五入 [6,32,93]。
ST_TEST(skia_fir_golden_values) {
  constexpr int kPixels = 8;
  std::vector<std::uint8_t> buf(static_cast<std::size_t>(kPixels) * 4, 0);
  for (std::size_t i = 20; i < buf.size(); ++i) buf[i] = 255;

  const auto edge = st::text::skia::fir_pixel(buf.data(), kPixels * 4, 4);
  ST_CHECK(edge[0] == 5);
  ST_CHECK(edge[1] == 31);
  ST_CHECK(edge[2] == 92);

  std::vector<std::uint8_t> full(static_cast<std::size_t>(kPixels) * 4, 255);
  const auto sat = st::text::skia::fir_pixel(full.data(), kPixels * 4, 4);
  ST_CHECK(sat[0] == 255);
  ST_CHECK(sat[1] == 255);
  ST_CHECK(sat[2] == 255);
}

/// ⑦ LUT 黄金值：钉住 Skia 默认参数下的具体字节。
///
/// 默认 (gamma=0 即 sRGB, contrast=0.5)、黑字桶（lum=0）的表在关键输入上的值。
/// 改动任何一处（色彩空间、量化、取整）都会让它们变。
ST_TEST(skia_lut_golden_values) {
  using st::text::skia::MaskGamma;
  const auto mg = MaskGamma::build(0.5f, 0.0f);
  const auto& black = mg.tables[0];

  ST_CHECK(black[0] == 0);
  ST_CHECK(black[255] == 255);
  ST_CHECK(black[64] == 43);
  ST_CHECK(black[128] == 91);
  ST_CHECK(black[192] == 146);
}

/// ⑧ 亚像素相位必须真的改变位图，且进缓存键。
///
/// Skia 的 `SkPackedGlyphID` 把亚像素位置编进字形 ID，于是同一字形的 4 个相位
/// 是**不同位图**。这条钉两件事：内容不同、缓存键不同。
///
/// 用宽字形 `W`：用 `1` 这种窄字时位移落在一个笔画宽度内，
/// 覆盖率差异可能小于阈值而误判为"没生效"。
ST_TEST(skia_subpixel_phase_changes_bitmap) {
  FontFixture fixture;
  if (!fixture.ok) return;

  const auto probe = [&](int sx, int sy) {
    TextRenderer renderer(*fixture.stack, 1.0f);
    const auto bmp = renderer.glyph_bitmap_of_phase(U'W', 15.0f, sx, sy);
    if (bmp == nullptr) return std::pair<std::vector<float>, std::uint64_t>{{}, 0};
    return std::pair<std::vector<float>, std::uint64_t>{
        std::vector<float>(bmp->coverage.begin(), bmp->coverage.end()), bmp->cache_key};
  };

  const auto [c0, k0] = probe(0, 0);
  const auto [c2, k2] = probe(2, 0);
  if (c0.empty() || c2.empty()) return;

  ST_CHECK(k0 != k2);
  ST_CHECK(c0.size() == c2.size());
  float worst = 0.0f;
  for (std::size_t i = 0; i < std::min(c0.size(), c2.size()); ++i) {
    worst = std::max(worst, std::abs(c0[i] - c2[i]));
  }
  ST_CHECK(worst > 0.05f);
}
