/// 字形**落点与亚像素相位的一致性**回归（2026-12-03 修）。
///
/// 这条钉的是“字距看起来不齐”的直接原因：
///
/// 笔位是浮点（`origin.x + run.x`），而字形位图落在整数像素网格上。
/// Skia 的做法是 `SkPackedGlyphID` 的三步（`SkGlyphRunPainter.cpp:129-150`）：
///
///   ① 笔位**加半个相位格**（`kSubpixelRound = 1/8`）；
///   ② **floor** 得整数落点；
///   ③ 相位 = 加法后坐标的小数部分 × 4（截断）。
///
/// ①②③ 必须**同源**，于是“整数落点 + 相位偏移”的合计位置与真实笔位相差
/// 不超过 1/8 物理像素。
///
/// 曾经错过的地方：落点用 `lround(笔位)`、相位仍取 `lround(frac·4)`。
/// 小数部分落在 `[0.5, 0.95)` 的字形落点进位到 N+1、相位却是 0，
/// 于是**每个字向右偏 0.5~0.05px**（平均 +0.33px）。字宽没变，
/// 但逐个字在像素网格上来回跳（跳幅 1.2px，比不加相位时的 0.95px 还差）。
///
/// 判据：让笔位扫过一整格，把每次的“整数落点 + 相位”加起来，
/// 峰峰值必须 ≤ 1/2 像素（同源实现的实际上界是 1/4）。
/// 不自洽的旧写法在这个尺子上是 1.2px。

#include "st/test/test.hpp"

#include <algorithm>
#include <cmath>
#include <memory>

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

/// 复刻 `TextRenderer::draw` 里的量化：直接调**生产代码里的同一个函数**。
///
/// ⚠ 这里曾写过一版“在测试文件里自己照样实现一遍”的版本——那是无效护栏：
/// 把生产代码改错时用例依然全绿（实测踩到，就是这条用例的逆向验证阵亡的）。
/// 判据必须取自**真被执行的那段代码**，否则量的是自己。
[[nodiscard]] auto quantize_like_draw(float pen) -> std::pair<int, int> {
  const auto placement = st::text::place_glyph(pen, pen);
  return {placement.x, placement.subpixel_x};
}

}  // namespace

/// ① 落点 + 相位必须与真实笔位同源：整格扫描下的位移峰峰值 ≤ 1/2 px。
///
/// 这条用例的判别力在**峰峰值**（抖动幅度），不在均值：
/// 旧写法（lround + lround 相位）的均值偏 +0.33px、峰峰 1.2px；
/// 完全没有相位的实现峰峰 0.95px。只有同源实现能压到 1/4。
ST_TEST(text_placement_and_phase_are_consistent) {
  constexpr int kSteps = 40;                 // 一格内 40 个采样（0.025px 粒度）
  double worst_peak_to_peak = 0.0;
  double worst_offset = 0.0;

  for (const float device_scale : {1.0f, 1.25f, 1.5f, 2.0f}) {
    // 笔位取任意小数起点（模拟“前几个字的 advance 累加”）
    const float base = 3.7f;
    double lowest = 1e9;
    double highest = -1e9;
    for (int i = 0; i < kSteps; ++i) {
      const float pen = (base + static_cast<float>(i) / static_cast<float>(kSteps)) * device_scale;
      const auto [place, phase] = quantize_like_draw(pen);
      // “整数落点 + 相位” = 这个字形真实被画到的位置
      const double effective = static_cast<double>(place) + static_cast<double>(phase) / 4.0;
      lowest = std::min(lowest, effective - static_cast<double>(pen));
      highest = std::max(highest, effective - static_cast<double>(pen));
    }
    const double peak_to_peak = highest - lowest;
    const double offset = (highest + lowest) / 2.0;
    worst_peak_to_peak = std::max(worst_peak_to_peak, peak_to_peak);
    worst_offset = std::max(worst_offset, std::abs(offset));
  }

  // 同源实现的位移落在 ±1/8 内 ⇒ 峰峰 ≤ 1/4。
  // 阈值取 1/2 留出余量：只要不超过半像素，字距就不会“看起来不齐”。
  ST_CHECK(worst_peak_to_peak <= 0.5);
  // 均值偏移必须接近 0（系统性偏移会让整行字整体挪位）
  ST_CHECK(worst_offset <= 0.2);
}

/// ② 相位覆盖必须真的用上 4 个档位（不是恒为 0 的死代码）。
///
/// 反向验证：把 `quantize` 里“加 1/8”去掉、并保留 `lround`，
/// 相位分布会塌缩到 2 档（只有 0 与 2）——这正是旧写法的特征。
ST_TEST(text_phase_uses_all_four_buckets) {
  int histogram[4] = {0, 0, 0, 0};
  for (int i = 0; i < 64; ++i) {
    const float pen = 5.0f + static_cast<float>(i) / 64.0f;
    const auto [place, phase] = quantize_like_draw(pen);
    (void)place;
    histogram[phase] += 1;
  }
  // 每一档都必须出现（均匀扫描下每档约 16 次）
  for (int bucket = 0; bucket < 4; ++bucket) {
    ST_CHECK(histogram[bucket] > 4);
  }
}

/// ③ 位图必须真的随相位变化（相位不是只进了缓存键而没进光栅化）。
///
/// 与 `skia_subpixel_phase_changes_bitmap` 互补：那条看的是缓存键与内容，
/// 这条把相位换成“像素级墨迹质心”，确认**几何**真的平移了 1/4 像素量级。
ST_TEST(text_phase_shifts_bitmap_geometry) {
  FontFixture fixture;
  if (!fixture.ok) return;

  TextRenderer renderer(*fixture.stack, 1.0f);
  const auto centroid_of = [&](int phase) -> double {
    const auto bmp = renderer.glyph_bitmap_of_phase(U'I', 24.0f, phase, 0);
    if (bmp == nullptr) return -1.0;
    double total = 0.0;
    double weighted = 0.0;
    for (int y = 0; y < bmp->height; ++y) {
      for (int x = 0; x < bmp->width; ++x) {
        const float v = bmp->coverage[static_cast<std::size_t>(y) *
                                         static_cast<std::size_t>(bmp->width) +
                                     static_cast<std::size_t>(x)];
        total += static_cast<double>(v);
        weighted += static_cast<double>(v) * static_cast<double>(x);
      }
    }
    return total > 0.0 ? weighted / total : -1.0;
  };

  const double c0 = centroid_of(0);
  const double c1 = centroid_of(1);
  const double c2 = centroid_of(2);
  if (c0 < 0.0 || c1 < 0.0 || c2 < 0.0) return;

  // 相位每加 1/4，墨迹质心必须右移（方向与相位同号，量级 ~0.25px）
  ST_CHECK(c1 > c0);
  ST_CHECK(c2 > c1);
  ST_CHECK(c1 - c0 > 0.1);
  ST_CHECK(c1 - c0 < 0.5);
}
