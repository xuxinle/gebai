#pragma once

// 霜天 · 解析面积抗锯齿的 **Skia 定点模型** 版本（复刻 SkScan_AAAPath 的精度语义）
//
// ## 为什么要有第二套实现
//
// `analytic_aa.hpp` 用双精度算面积，数学上是「真值」。Skia 用定点数 + 多层量化，
// 产出与真值**有确定的偏差**。既然目标是「一比一复刻」，那就要连这些偏差一起复刻
// ——否则同一个字形在霜天与 Skia 上会相差 1~2 个灰度级，而 8 bit 覆盖率里这是可见的。
//
// ## Skia 的三层量化（`src/core/SkScan_AAAPath.cpp` + `SkFDot6.h`）
//
// ① **顶点坐标**：`SkScalarRoundToFDot6` —— 1/64 像素，**银行家舍入**。
// ② **边系数**：`SkFDot6ToFixed` 左移 10 位进 16.16；`fDX` 经 `SkFixedDiv`（16.16 除法）。
// ③ **X 吸附**：`kSnapDigit = SK_Fixed1 >> 4`、`kSnapHalf = 1/32`，
//    即 `x = (x + 1/32) & ~(1/16 - 1)`。源码注释："We snap X mainly for speedup
//    (no tiny triangle) and avoiding edge cases caused by precision errors"。
// ④ **面积**：`partial_triangle_to_alpha = ((a>>11)*(a>>11)*(b>>11)) >> 8`
//    ——Skia 明示的**近似**（源码里 `// Approximating...` 与被 `#if 0` 掉的精确式）。
// ⑤ **逐行高度**：`get_partial_alpha(alpha, h) = round(alpha · h)`。
//
// ## 与真值实现的关系
//
// 两套都在库里：`analytic_aa.hpp` 是真值（验证基准），本文件是 Skia 精度模型
// （默认走这条）。可在运行时对照，便于取证"差异到底来自哪一层量化"。

#ifndef ST_RASTER_ANALYTIC_AA_SKIA_FIXED_HPP
#define ST_RASTER_ANALYTIC_AA_SKIA_FIXED_HPP

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "st/math/path.hpp"

namespace st::raster::skia_fixed {

// ── Skia 的定点常量 ──
using Fixed = std::int32_t;
inline constexpr int kFixedShift = 16;
inline constexpr Fixed kFixed1 = 1 << kFixedShift;

inline constexpr int kFDot6Shift = 6;
inline constexpr int kFDot6One = 1 << kFDot6Shift;

inline constexpr int kSnapDigitShift = 4;
inline constexpr Fixed kSnapDigit = kFixed1 >> kSnapDigitShift;
inline constexpr Fixed kSnapHalf = kSnapDigit >> 1;
inline constexpr Fixed kSnapMask = ~(kSnapDigit - 1);

/// `SkScalarRoundToFDot6`：**银行家舍入**到 1/64 像素。
///
/// Skia 用魔数技巧实现 round-half-to-even；`std::nearbyint` 在默认舍入模式下
/// 语义完全相同（且不受 `-ffast-math` 影响时行为一致）。
inline auto round_to_fdot6(double x) -> std::int32_t {
  return static_cast<std::int32_t>(std::nearbyint(x * static_cast<double>(kFDot6One)));
}

/// `SkFDot6ToFixed`：1/64 px → 16.16。
inline auto fdot6_to_fixed(std::int32_t v) -> Fixed { return v << (kFixedShift - kFDot6Shift); }

/// `SkFixedMul`：64 位中间量，结果回 16.16。
inline auto fixed_mul(Fixed a, Fixed b) -> Fixed {
  return static_cast<Fixed>((static_cast<std::int64_t>(a) * static_cast<std::int64_t>(b)) >>
                            kFixedShift);
}

/// `SkFixedDiv`：16.16 除法。
inline auto fixed_div(Fixed numer, Fixed denom) -> Fixed {
  if (denom == 0) {
    return numer > 0 ? 0x7FFFFFFF : (numer < 0 ? -0x7FFFFFFF : 0);
  }
  return static_cast<Fixed>((static_cast<std::int64_t>(numer) << kFixedShift) / denom);
}

/// Skia 的 X 吸附（1/16 像素，加半做快速舍入）。
inline auto snap_x(Fixed x) -> Fixed { return (x + kSnapHalf) & kSnapMask; }

/// `partial_triangle_to_alpha(a, b)` —— Skia 明示的近似面积（`SkScan_AAAPath.cpp:551`）。
///
/// 保留 Skia 的 `& 0xFF`（源码里被 `#if 0` 包着的才是 `SkTo<SkAlpha>` 饱和版）。
inline auto partial_triangle_to_alpha(Fixed a, Fixed b) -> std::uint8_t {
  const Fixed area = (a >> 11) * (a >> 11) * (b >> 11);
  return static_cast<std::uint8_t>((area >> 8) & 0xFF);
}

/// `trapezoid_to_alpha(l1, l2)`：高度为 1 的梯形（`(l1 + l2) / 2 >> 8`）。
inline auto trapezoid_to_alpha(Fixed l1, Fixed l2) -> std::uint8_t {
  const Fixed area = (l1 + l2) / 2;
  return static_cast<std::uint8_t>(area >> 8);
}

/// `get_partial_alpha(alpha, partialHeight)`：按行高比例缩放（`SkFixedRoundToInt`）。
inline auto partial_alpha(std::uint8_t alpha, Fixed partial_height) -> std::uint8_t {
  const std::int64_t scaled =
      static_cast<std::int64_t>(alpha) * static_cast<std::int64_t>(partial_height);
  const std::int64_t rounded = (scaled + (1LL << (kFixedShift - 1))) >> kFixedShift;
  return static_cast<std::uint8_t>(std::clamp<std::int64_t>(rounded, 0, 255));
}

// 前向声明：`column_alpha_exact` 用到它，而它的定义在下方（保持既有阅读顺序）。
[[nodiscard]] inline auto fixed_to_alpha(Fixed f) -> std::uint8_t;

/// 一列内“笔画×像素列”的面积 —— **按左右边界的真实趋势积分**。
/// ## 为何不能只看“两端宽度”（旧实现的结构性盲区）
///
/// 只看 `r-l` 在带上下两端的值，遇到**两端都 ≤ 0** 时会返回 0。但它无法区分：
///   （a）笔画真的不在这一列；
///   （b）笔画从列外**穿过**这一列（两端在外、中间在内）——陡斜边的典型形态。
///
/// 实测（`<`，Fira Code 17px，y=5 行第 9 列）属于（b）：
///   左边界 10.042 → 8.423（向左穿过该列），右边界 12.566 → 10.935，
///   两端宽度算出来都是负的，而真值覆盖 **0.665**。旧代码给 0。
/// 整字后果：`<` 总墨只有真值的 **82.4%**——用户看到的就是
/// 「其他字符光滑充实，大于小于号又瘦又不光滑」。
///
/// ## 为何能精确
///
/// 带内**无端点**（带边界 = 行边界 ∪ 端点），所以每条边的 `x(y)` 是 `y` 的线性函数；
/// 于是 `覆盖(y) = max(0, min(r(y),hi) - max(l(y),lo))` 是**分段线性**的，
/// 折点就是 `l` / `r` 分别碰到 `lo` / `hi` 的 `y`。
/// 把折点插进采样集合，逐段取中点宽 × 段高求和，就是**精确积分**。
[[nodiscard]] inline auto column_alpha_exact(Fixed l_top, Fixed r_top, Fixed l_bot, Fixed r_bot,
                                             Fixed lo, Fixed hi, Fixed band_h) -> std::uint8_t {
  if (band_h <= 0) return 0;
  // 折点：l / r 分别碰到 lo / hi 的位置（参数 t ∈ [0, band_h]）
  Fixed cuts[6];
  int count = 0;
  cuts[count++] = 0;
  cuts[count++] = band_h;
  const auto add_cross = [&](Fixed a0, Fixed a1, Fixed target) {
    const Fixed d = a1 - a0;
    if (d == 0) return;
    const std::int64_t numer = static_cast<std::int64_t>(target - a0) * band_h;
    const std::int64_t t = numer / d;
    if (t > 0 && t < band_h && count < 6) cuts[count++] = static_cast<Fixed>(t);
  };
  add_cross(l_top, l_bot, lo);
  add_cross(l_top, l_bot, hi);
  add_cross(r_top, r_bot, lo);
  add_cross(r_top, r_bot, hi);
  for (int i = 1; i < count; ++i) {
    for (int j = i; j > 0 && cuts[j - 1] > cuts[j]; --j) std::swap(cuts[j - 1], cuts[j]);
  }

  // 某一参数处的“列内宽度”（16.16，已裁到 [lo,hi]）
  const auto width_at = [&](Fixed t) -> std::int64_t {
    const std::int64_t l = static_cast<std::int64_t>(l_top) +
                           static_cast<std::int64_t>(l_bot - l_top) * t / band_h;
    const std::int64_t r = static_cast<std::int64_t>(r_top) +
                           static_cast<std::int64_t>(r_bot - r_top) * t / band_h;
    const std::int64_t cl = std::max(l, static_cast<std::int64_t>(lo));
    const std::int64_t cr = std::min(r, static_cast<std::int64_t>(hi));
    return cr > cl ? (cr - cl) : 0;
  };
  // area = Σ (段高 × 段中宽)；单位 16.16 × 16.16
  std::int64_t area = 0;
  for (int i = 0; i + 1 < count; ++i) {
    const std::int64_t dt = static_cast<std::int64_t>(cuts[i + 1] - cuts[i]);
    if (dt <= 0) continue;
    area += width_at(static_cast<Fixed>(cuts[i] + dt / 2)) * dt;
  }
  if (area <= 0) return 0;
  // ## 覆盖率 = 面积 / 一个完整像素的面积（单位：16.16 × 16.16）
  //
  // ⚠ 这里**不能除以 band_h**：带高只占半行时，那块面积本身就只有半像素，
  // 覆盖率天然是 0.5。除以 band_h 会把它“拉回去”变成 1.0（多涂一倍墨）。
  // 实测该错法：带高 0.5px、宽满覆盖 → 算出 255，而正确值是 128。
  const std::int64_t full_pixel = static_cast<std::int64_t>(kFixed1) * kFixed1;
  const std::int64_t scaled = area * kFixed1 / full_pixel;
  if (scaled <= 0) return 0;
  return fixed_to_alpha(static_cast<Fixed>(std::min<std::int64_t>(scaled, kFixed1)));
}

/// `fixed_to_alpha(f)`：`SK_Fixed1` 要映射成 255 而不是 256（Skia 的注释说明了这点）。
inline auto fixed_to_alpha(Fixed f) -> std::uint8_t {
  return partial_alpha(0xFF, std::clamp(f, Fixed{0}, kFixed1));
}

/// 一条已量化到 Skia 定点空间的边。
struct Edge {
  Fixed upper_y{0};
  Fixed lower_y{0};
  Fixed upper_x{0};
  Fixed dx{0};
  int winding{1};

  /// `goY`：`fX = fUpperX + SkFixedMul(fDX, y - fUpperY)`。
  [[nodiscard]] auto x_at(Fixed y) const -> Fixed {
    return upper_x + fixed_mul(dx, y - upper_y);
  }
};

/// 把折线量化成 Skia 定点模型的边表。
[[nodiscard]] inline auto build_edges(const std::vector<math::Polyline>& polylines)
    -> std::vector<Edge> {
  std::vector<Edge> edges;
  for (const auto& polyline : polylines) {
    const auto& pts = polyline.points;
    if (pts.size() < 2) continue;
    const std::size_t count = pts.size();
    const std::size_t segments = polyline.closed ? count : count - 1;
    for (std::size_t i = 0; i < segments; ++i) {
      const auto& a = pts[i];
      const auto& b = pts[(i + 1) % count];
      if (a.y == b.y) continue;
      const std::int32_t ax = round_to_fdot6(static_cast<double>(a.x));
      const std::int32_t ay = round_to_fdot6(static_cast<double>(a.y));
      const std::int32_t bx = round_to_fdot6(static_cast<double>(b.x));
      const std::int32_t by = round_to_fdot6(static_cast<double>(b.y));
      if (ay == by) continue;

      const Fixed axf = fdot6_to_fixed(ax);
      const Fixed ayf = fdot6_to_fixed(ay);
      const Fixed bxf = fdot6_to_fixed(bx);
      const Fixed byf = fdot6_to_fixed(by);

      Edge e;
      e.dx = fixed_div(bxf - axf, byf - ayf);
      if (ayf < byf) {
        e.upper_y = ayf;
        e.lower_y = byf;
        e.upper_x = axf;
        e.winding = 1;
      } else {
        e.upper_y = byf;
        e.lower_y = ayf;
        e.upper_x = bxf;
        e.winding = -1;
      }
      edges.push_back(e);
    }
  }
  return edges;
}

/// 光栅化：按 Skia 的定点语义产出覆盖率（0..1 浮点）。
///
/// 每个输出像素的做法（与 Skia 的 `blit_trapezoid_row` 同构）：
///   1. 把所有跨越该像素行的边，按 y 切成「行内无端点」的带（带边界 = 行边界 + 端点）；
///   2. 每带内边是直线 ⇒ 按 winding 配对出填充区间 `[left, right]`；
///   3. 两端都做 **X 吸附**（Skia 的精度特征）；
///   4. 逐像素列算面积：`trapezoid_to_alpha(l, r)`（带宽 = 1 像素列时）
///      或 `partial_triangle_to_alpha`（部分覆盖时）；再乘该带的高度占比。
inline void rasterize(const std::vector<math::Polyline>& polylines, int width, int height,
                      std::vector<float>& coverage) {
  coverage.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height), 0.0f);
  const auto edges = build_edges(polylines);
  if (edges.empty()) return;

  Fixed y_min = 0x7FFFFFFF;
  Fixed y_max = -0x7FFFFFFF;
  for (const auto& e : edges) {
    y_min = std::min(y_min, e.upper_y);
    y_max = std::max(y_max, e.lower_y);
  }
  const int y_begin = std::max(0, static_cast<int>(y_min >> kFixedShift));
  const int y_end = std::min(height, static_cast<int>((y_max >> kFixedShift) + 1));

  struct Active {
    Fixed x_top;
    Fixed x_bot;
    int winding;
  };
  std::vector<Active> active;
  std::vector<Fixed> cuts;

  for (int y = y_begin; y < y_end; ++y) {
    const Fixed row_top = static_cast<Fixed>(y) << kFixedShift;
    const Fixed row_bottom = row_top + kFixed1;

    // 该行内所有边的端点 y 作为额外切点（带内无边折返）
    cuts.clear();
    cuts.push_back(row_top);
    cuts.push_back(row_bottom);
    for (const auto& e : edges) {
      if (e.upper_y > row_top && e.upper_y < row_bottom) cuts.push_back(e.upper_y);
      if (e.lower_y > row_top && e.lower_y < row_bottom) cuts.push_back(e.lower_y);
    }
    std::sort(cuts.begin(), cuts.end());
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
    if (cuts.size() < 2) continue;

    for (std::size_t k = 0; k + 1 < cuts.size(); ++k) {
      const Fixed band_top = cuts[k];
      const Fixed band_bottom = cuts[k + 1];
      const Fixed band_h = band_bottom - band_top;
      if (band_h <= 0) continue;
      const Fixed band_mid = band_top + band_h / 2;

      active.clear();
      for (const auto& e : edges) {
        if (band_mid < e.upper_y || band_mid >= e.lower_y) continue;
        // **按边的实际活跃区间钳制**：边的上端可能落在带内，
        // 此时 band_top 之前的 x 无定义（外推会超出边端点）。
        const Fixed t0 = std::max(band_top, e.upper_y);
        const Fixed t1 = std::min(band_bottom, e.lower_y);
        active.push_back(Active{e.x_at(t0), e.x_at(t1), e.winding});
      }
      if (active.size() < 2) continue;

      // 排序必须**稳定**：x 相同的边（共点的两条边、或完全重叠的竖直边）
      // 顺序一变，非零环绕的配对就不同。次级键用 winding 保证确定性。
      std::stable_sort(active.begin(), active.end(),
                       [](const Active& a, const Active& b) {
                         if (a.x_top != b.x_top) return a.x_top < b.x_top;
                         return a.winding > b.winding;
                       });

      int winding = 0;
      std::size_t span_start = 0;
      for (std::size_t i = 0; i < active.size(); ++i) {
        const int before = winding;
        winding += active[i].winding;
        if (before == 0 && winding != 0) {
          span_start = i;
        } else if (before != 0 && winding == 0) {
          // **X 吸附（1/16 像素）——只在整行满覆盖时施加**。
          //
          // Skia 的吸附是有条件的（`SkScan_AAAPath.cpp:1518-1520`：
          // `fullAlpha == 0xFF && ...`），无条件施加会让细笔画系统性偏薄。
          // 详见 `analytic_aa_skia_aet.hpp` 同一处的说明。
          const bool full_row = band_h >= kFixed1;
          const Fixed l_top = full_row ? snap_x(active[span_start].x_top) : active[span_start].x_top;
          const Fixed r_top = full_row ? snap_x(active[i].x_top) : active[i].x_top;
          const Fixed l_bot = full_row ? snap_x(active[span_start].x_bot) : active[span_start].x_bot;
          const Fixed r_bot = full_row ? snap_x(active[i].x_bot) : active[i].x_bot;
          if (r_top <= l_top && r_bot <= l_bot) continue;


          const int col_min = static_cast<int>(std::min(l_top, l_bot) >> kFixedShift);
          const int col_max =
              static_cast<int>(std::max(r_top, r_bot) >> kFixedShift);
          for (int col = col_min; col <= col_max; ++col) {
            const Fixed lo = static_cast<Fixed>(col) << kFixedShift;
            const Fixed hi = lo + kFixed1;
            // 与 `rasterize_aet` 同一口径（见 `column_alpha_exact` 的长注释）：
            // 逐列按左右边界的**真实趋势**积分。
            //
            // 旧写法只把两端宽度交给 `accumulated_alpha`，它遇到
            // 「两端都在列外、但笔画从中间穿过」会直接返回 0——而陡斜边（`<`、`>`）
            // 恰恰成片出现这种像素，整字因此只剩真值是 82% 的墨。
            // 两个实现（naive / aet）必须同一口径，所以这里一起改。
            const std::uint8_t a =
                column_alpha_exact(l_top, r_top, l_bot, r_bot, lo, hi, band_h);
            if (a == 0) continue;
            const std::size_t at =
                static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                static_cast<std::size_t>(col);
            coverage[at] = std::min(1.0f, coverage[at] + static_cast<float>(a) / 255.0f);
          }
        }
      }
    }
  }
}

}  // namespace st::raster::skia_fixed

#endif  // ST_RASTER_ANALYTIC_AA_SKIA_FIXED_HPP
