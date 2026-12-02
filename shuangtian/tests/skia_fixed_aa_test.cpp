/// Skia 定点模型 + 活动边表的光栅化护栏。
///
/// 为什么需要这几条：定点模型的**全部价值**在于"与 Skia 的量化偏差一致"。
/// 一旦某层量化写错（舍入方式、吸附格、alpha 换算），画面只会差 1~2 个灰阶，
/// 肉眼与聚合指标都看不出来——必须用**具体数值**钉住。

#include "st/test/test.hpp"

#include <cmath>
#include <vector>

#include "st/math/path.hpp"
#include "st/raster/analytic_aa.hpp"
#include "st/raster/analytic_aa_skia_aet.hpp"
#include "st/raster/analytic_aa_skia_fixed.hpp"

namespace {

using st::math::Polyline;
namespace fx = st::raster::skia_fixed;

auto rect_polyline(double x0, double y0, double x1, double y1) -> Polyline {
  Polyline p;
  p.points = {{static_cast<float>(x0), static_cast<float>(y0)},
              {static_cast<float>(x1), static_cast<float>(y0)},
              {static_cast<float>(x1), static_cast<float>(y1)},
              {static_cast<float>(x0), static_cast<float>(y1)}};
  p.closed = true;
  return p;
}

}  // namespace

/// ① 顶点量化是 1/64 像素且用**银行家舍入**（Skia 的 `SkScalarRoundToFDot6`）。
///
/// 这条钉住舍入模式：改成四舍五入（half-up）会让 1/128 与 3/128 这两个
/// 恰好半整的值分别变成 1 和 2，与 Skia 差 1/64 像素。
ST_TEST(skia_fixed_rounds_to_1_64_banker) {
  ST_CHECK(fx::round_to_fdot6(1.0) == 64);
  ST_CHECK(fx::round_to_fdot6(0.5) == 32);
  // 1/128 px = 0.5 个 fdot6 单位 → 舍到偶数 0
  ST_CHECK(fx::round_to_fdot6(1.0 / 128.0) == 0);
  // 3/128 px = 1.5 个 fdot6 单位 → 舍到偶数 2
  ST_CHECK(fx::round_to_fdot6(3.0 / 128.0) == 2);
  // 5/128 px = 2.5 → 舍到偶数 2
  ST_CHECK(fx::round_to_fdot6(5.0 / 128.0) == 2);
}

/// ② X 吸附是 1/16 像素（`kSnapDigit = SK_Fixed1 >> 4`），加半做快速舍入。
ST_TEST(skia_fixed_snaps_x_to_1_16) {
  ST_CHECK(fx::kSnapDigit == (1 << 16) / 16);
  ST_CHECK(fx::kSnapHalf == fx::kSnapDigit / 2);
  // 0 附近吸附到 0
  ST_CHECK(fx::snap_x(0) == 0);
  // 恰好 1/16 处仍是自身
  ST_CHECK(fx::snap_x(fx::kSnapDigit) == fx::kSnapDigit);
  // 略小于 1/32 的偏移被吸回 0
  ST_CHECK(fx::snap_x(fx::kSnapHalf - 1) == 0);
}

/// ③ `fixed_to_alpha` 的端点语义：`SK_Fixed1` 必须给 **255 而不是 256**。
///
/// 这是 Skia 源码里专门注释过的坑："when f = SK_Fixed1, right shifting 8
/// will get 256, but we need 255"。用 `>>8` 会得到 256，转 uint8 变 **0**
/// ——满覆盖像素整个丢失（实测：全屏文字碎成不可辨的线段）。
ST_TEST(skia_fixed_alpha_endpoints) {
  ST_CHECK(fx::fixed_to_alpha(fx::kFixed1) == 255);
  ST_CHECK(fx::fixed_to_alpha(0) == 0);
  ST_CHECK(fx::fixed_to_alpha(fx::kFixed1 / 2) == 128);
}

/// ④ 满覆盖矩形必须得到 1.0（回归：`>>8` 写法会让它变成 0）。
ST_TEST(skia_fixed_full_rect_is_opaque) {
  std::vector<float> cov;
  fx::rasterize_aet({rect_polyline(-2, -2, 6, 6)}, 4, 4, cov);
  ST_CHECK(cov.size() == 16);
  bool all_full = true;
  for (const float v : cov) {
    if (std::abs(v - 1.0f) > 0.01f) all_full = false;
  }
  ST_CHECK(all_full);
}

/// ⑤ 半像素竖切 ≈ 0.5（1/16 吸附允许小偏差）。
ST_TEST(skia_fixed_half_pixel) {
  std::vector<float> cov;
  fx::rasterize_aet({rect_polyline(-2, -2, 0.5, 6)}, 4, 4, cov);
  ST_CHECK(std::abs(cov[0] - 0.5f) < 0.05f);
}

/// ⑥ AET 版与朴素定点版**逐像素一致**。
///
/// 两条路径必须等价，否则"用哪条"就成了隐藏变量。
/// 回归：曾因排序不稳定（x 相同时顺序不定）在折线共点处差 0.043。
ST_TEST(skia_fixed_aet_matches_naive) {
  std::vector<Polyline> polys;
  // 竖笔 × 8
  for (int i = 0; i < 8; ++i) {
    const double x = 5.0 + i * 5.0;
    Polyline p;
    p.points = {{static_cast<float>(x - 1.2), 3.0f},
                {static_cast<float>(x + 1.2), 3.0f},
                {static_cast<float>(x + 1.2), 61.0f},
                {static_cast<float>(x - 1.2), 61.0f}};
    p.closed = true;
    polys.push_back(p);
  }
  // 折线（每行会产生多个切点，且首尾共点——正是排序不稳定暴露的地方）
  for (int i = 0; i < 3; ++i) {
    const double y0 = 6.0 + i * 9.0;
    Polyline p;
    for (int k = 0; k <= 10; ++k) {
      const double t = k / 10.0;
      p.points.push_back(
          {static_cast<float>(4.0 + t * 58.0),
           static_cast<float>(y0 + 0.8 * std::sin(t * 3.14159265358979))});
    }
    for (int k = 10; k >= 0; --k) {
      const double t = k / 10.0;
      p.points.push_back(
          {static_cast<float>(4.0 + t * 58.0),
           static_cast<float>(y0 + 0.8 * std::sin(t * 3.14159265358979) + 1.4)});
    }
    p.closed = true;
    polys.push_back(p);
  }

  std::vector<float> naive;
  std::vector<float> aet;
  fx::rasterize(polys, 68, 68, naive);
  fx::rasterize_aet(polys, 68, 68, aet);
  ST_CHECK(naive.size() == aet.size());
  ST_CHECK(naive.size() == 68u * 68u);

  float worst = 0.0f;
  for (std::size_t i = 0; i < naive.size() && i < aet.size(); ++i) {
    worst = std::max(worst, std::abs(naive[i] - aet[i]));
  }  ST_CHECK(worst == 0.0f);
}

/// ⑦ 定点模型的面积守恒：总量必须接近真值（1/16 吸附的代价允许 5%）。
///
/// 这条防的是"某层量化把墨系统性吃掉/多算"——单看逐像素可能都差得不大，
/// 但总量会露馅（实测曾因满列 alpha 变 0 丢掉 24%）。
ST_TEST(skia_fixed_area_conservation) {
  Polyline hex;
  hex.points = {{1.0f, 0.0f}, {3.0f, 0.0f}, {4.0f, 1.5f},
                {3.0f, 3.0f}, {1.0f, 3.0f}, {0.0f, 1.5f}};
  hex.closed = true;

  std::vector<float> truth;
  std::vector<float> fixed;
  st::raster::analytic_rasterize({hex}, 5, 4, truth);
  fx::rasterize_aet({hex}, 5, 4, fixed);

  double t = 0.0;
  double s = 0.0;
  for (const float v : truth) t += static_cast<double>(v);
  for (const float v : fixed) s += static_cast<double>(v);
  ST_CHECK(t > 1.0);   // 防"面积算出 0 所以恒等"的假绿
  ST_CHECK(t > 0.0 && std::abs(s / t - 1.0) < 0.05);
}
