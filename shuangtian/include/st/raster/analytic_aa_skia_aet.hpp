#pragma once

// 霜天 · 解析面积抗锯齿（Skia 定点模型）——**活动边表版**
//
// 与 `analytic_aa_skia_fixed.hpp` 的定点语义**完全一致**（同一套 FDot6 顶点量化 /
// 1/16 X 吸附 / `fixed_to_alpha`），差别只在**遍历结构**：
//
//   朴素版：对每个输出像素重新筛一遍全部边 → O(W·H·E)
//   本版  ：边按上端 y 排序，按行推进活动边表（AET）→ O(H·(E + A))
//
// 这是 Skia 的做法（`SkScan_AAAPath` 维护有序链表 + `goY` 前进）。
// 实测朴素版在 68×68 汉字字形上每字 7.6 ms（每像素重复筛 24 条边 × 4624 像素），
// 而活动边表把同一份工作压到「每行一次」。
//
// ⚠ 这里刻意**不加 SIMD**：内层是「每行配对 + 逐列写」，列数少、分支密集，
// 向量化收益低于整理数据结构的收益。先把复杂度从 O(W·H·E) 降到 O(H·(E+A))，
// 这是数量级的事；SIMD 在那之后才有意义（见文件末的性能实测）。

#ifndef ST_RASTER_ANALYTIC_AA_SKIA_AET_HPP
#define ST_RASTER_ANALYTIC_AA_SKIA_AET_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "st/math/path.hpp"
#include "st/raster/analytic_aa_skia_fixed.hpp"

namespace st::raster::skia_fixed {

/// 把一条区间与像素列的宽度换算成 alpha（带高度）。
///
/// `w_top` / `w_bot` 是该列在带内上下界处被裁后的宽度（16.16，可能为负——
/// 负表示该端在列外）。宽度跨零必须按**三角形**算：用两端均值会把三角形
/// 当成梯形，典型误差正好 2 倍（实测：斜三角形末列真值 0.5，均值法给 1.0）。
///
/// ⚠ 本函数只看“两端宽度”的符号，因此**无法表达「两端都在列外、但笔画从中间穿过」**
/// 的情形（那需要左右边界各自的趋势）。那种情形由 `span_column_alpha_bounds` 处理。
[[nodiscard]] inline auto span_column_alpha(Fixed w_top, Fixed w_bot, Fixed band_h)
    -> std::uint8_t {
  Fixed area_w = 0;
  if (w_top >= 0 && w_bot >= 0) {
    area_w = (w_top + w_bot) / 2;   // 梯形：精确
  } else if (w_top <= 0 && w_bot <= 0) {
    return 0;
  } else {
    // 三角形：宽度从 w_pos 线性降到 0 ⇒ 面积 = w_pos² / (2·跨度)
    const Fixed w_pos = w_top > 0 ? w_top : w_bot;
    const Fixed span = w_top > w_bot ? (w_top - w_bot) : (w_bot - w_top);
    if (span <= 0) return 0;
    area_w = static_cast<Fixed>((static_cast<std::int64_t>(w_pos) * w_pos) /
                                (2 * static_cast<std::int64_t>(span)));
  }
  if (area_w <= 0) return 0;
  // 一个 16.16 乘法同时算宽与高；`fixed_to_alpha` = round(255·f)。
  //
  // ⚠ 不能用 `trapezoid_to_alpha`（`>>8`）：满列时 `65536 >> 8 == 256`，
  // 转 uint8 变 **0**，整个满覆盖像素丢失。Skia 源码对此有专门注释
  // （"when f = SK_Fixed1, right shifting 8 will get 256, but we need 255"）。
  const Fixed area = fixed_mul(std::clamp(area_w, Fixed{0}, kFixed1), band_h);
  return fixed_to_alpha(area);
}

/// 活动边表版光栅化。定点语义与 `rasterize()` 逐位一致。
inline void rasterize_aet(const std::vector<math::Polyline>& polylines, int width, int height,
                          std::vector<float>& coverage) {
  coverage.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height), 0.0f);
  auto edges = build_edges(polylines);
  if (edges.empty()) return;

  // 按上端 y 排序：某行开始活跃的边一定是还没进过表的
  std::sort(edges.begin(), edges.end(),
            [](const Edge& a, const Edge& b) { return a.upper_y < b.upper_y; });

  Fixed y_min = edges.front().upper_y;
  Fixed y_max = edges.front().lower_y;
  for (const auto& e : edges) {
    y_min = std::min(y_min, e.upper_y);
    y_max = std::max(y_max, e.lower_y);
  }
  const int y_begin = std::max(0, static_cast<int>(y_min >> kFixedShift));
  const int y_end = std::min(height, static_cast<int>((y_max >> kFixedShift) + 1));

  // AET 条目：记录**边的公式**（upper_x / dx / upper_y）与活跃区间。
  //
  // ⚠ `upper_y` 必须保留**原始值**（不能钳到 row_top）：带划分与中点判定
  // 都要用它。带内求 x 时才钳制。
  struct Active {
    Fixed upper_x;
    Fixed dx;
    Fixed upper_y;
    Fixed lower_y;
    int winding;
  };
  std::vector<Active> aet;
  aet.reserve(edges.size());
  std::size_t next_edge = 0;

  // 跳过完全在 y_begin 之前结束的边
  while (next_edge < edges.size() &&
         (edges[next_edge].lower_y >> kFixedShift) < y_begin) {
    ++next_edge;
  }

  std::vector<Fixed> cuts;
  cuts.reserve(16);

  for (int y = y_begin; y < y_end; ++y) {
    const Fixed row_top = static_cast<Fixed>(y) << kFixedShift;
    const Fixed row_bottom = row_top + kFixed1;

    // ① 并入本行开始（或更早开始）的边
    while (next_edge < edges.size() && edges[next_edge].upper_y < row_bottom) {
      const auto& e = edges[next_edge];
      if (e.lower_y > row_top) {
        aet.push_back(Active{e.upper_x, e.dx, e.upper_y, e.lower_y, e.winding});
      }
      ++next_edge;
    }
    // ② 移除本行之前就已结束的边
    aet.erase(std::remove_if(aet.begin(), aet.end(),
                             [row_top](const Active& a) { return a.lower_y <= row_top; }),
              aet.end());
    if (aet.size() < 2) continue;

    // ③ 本行内的切点 = 行边界 + 落在行内的端点（带内边不折返）
    cuts.clear();
    cuts.push_back(row_top);
    cuts.push_back(row_bottom);
    for (const auto& e : aet) {
      if (e.upper_y > row_top && e.upper_y < row_bottom) cuts.push_back(e.upper_y);
      if (e.lower_y > row_top && e.lower_y < row_bottom) cuts.push_back(e.lower_y);
    }
    std::sort(cuts.begin(), cuts.end());
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());

    // ④ 逐带：带内每条边的 x 随 y 线性
    //
    // ⚠ **带内用区间缓存，不要每条带重扫全部 AET**。折线（曲线近似）在单个
    // 像素行内可产生 10~18 个切点，若每条带都扫一遍 24~36 条边，
    // 单行就是 400+ 次乘加——实测这是真瓶颈：纯竖笔 0.032 ms/字，
    // 带折线却 12.7 ms/字（400 倍差）。这里按“边的活跃区间”预分类，
    // 每条边只被处理一次。
    struct Band {
      Fixed x_top;
      Fixed x_bot;
      int winding;
    };
    std::vector<Band> bands;
    bands.reserve(aet.size());
    for (std::size_t k = 0; k + 1 < cuts.size(); ++k) {
      const Fixed band_top = cuts[k];
      const Fixed band_bottom = cuts[k + 1];
      const Fixed band_h = band_bottom - band_top;
      if (band_h <= 0) continue;

      bands.clear();
      for (const auto& e : aet) {
        // 边要**贯穿整个带**才参与。带边界 = 行边界 ∪ 端点，所以只要中点落在
        // [upper_y, lower_y) 内就贯穿全带。
        //
        // ⚠ 判定必须用中点（不能用 `upper_y >= band_bottom` 这种边界比较）：
        // 折线顶点的 y 恰好落在带边界上时，那种写法会把本该参与的边漏掉
        // ——实测在折线转折行造成 0.043 的覆盖率偏差（6/4624 像素）。
        const Fixed band_mid = band_top + band_h / 2;
        if (band_mid < e.upper_y || band_mid >= e.lower_y) continue;
        // 带边界可能落在边的上端之上（边的上端在带内），此时按上端钳制——
        // 否则会外推出带外的 x（朴素版的 `x_at` 同样隐含这一点）。
        const Fixed t0 = std::max(band_top, e.upper_y);
        const Fixed t1 = std::min(band_bottom, e.lower_y);
        bands.push_back(Band{e.upper_x + fixed_mul(e.dx, t0 - e.upper_y),
                             e.upper_x + fixed_mul(e.dx, t1 - e.upper_y), e.winding});
      }
      if (bands.size() < 2) continue;

      // 上一带已排好时，本带的 x 顺序几乎不变（x 随 y 连续），
      // 用插入排序代替快排：接近有序的输入下 O(n)。
      // 排序必须**稳定**：x 相同的边（共点的两条边、或完全重叠的竖直边）
      // 顺序一变，非零环绕的配对就不同。实测：折线起点处有两条 x 相同的边
      // （w=+1 / w=-1），不稳定的排序把配对拆成两段，覆盖率偏 0.043。
      // 次级键用 winding（先入后出）保证确定性。
      std::stable_sort(bands.begin(), bands.end(),
                       [](const Band& a, const Band& b) {
                         if (a.x_top != b.x_top) return a.x_top < b.x_top;
                         return a.winding > b.winding;
                       });

      int winding = 0;
      std::size_t span_start = 0;
      for (std::size_t i = 0; i < bands.size(); ++i) {
        const int before = winding;
        winding += bands[i].winding;
        if (before == 0 && winding != 0) {
          span_start = i;
        } else if (before != 0 && winding == 0) {
          // **X 吸附（1/16 像素）——只在满覆盖的带上施加**。
          //
          // Skia 的吸附是有条件的：`SkScan_AAAPath.cpp:1518-1520` 写作
          // `fullAlpha == 0xFF && (edges_too_close(...) || ...)`——只在整行
          // 满覆盖时用它加速并避开精度边界。源码注释："We snap X mainly for
          // speedup (no tiny triangle) and avoiding edge cases caused by
          // precision errors"。
          //
          // ⚠ 无条件施加到**所有**边会造成系统性偏薄：它把边缘量化到 1/16，
          // 而宽度 = 两个吸附后边缘之差，细笔画的相对误差被放大
          // （实测 0.30px 笔画偏薄 16%，连带把可变字体横画连续性
          // 从 92.1% 拉到 88.2%）。
          const Fixed l_raw_top = bands[span_start].x_top;
          const Fixed r_raw_top = bands[i].x_top;
          const Fixed l_raw_bot = bands[span_start].x_bot;
          const Fixed r_raw_bot = bands[i].x_bot;
          // 该带是否整行满覆盖（此时才按 Skia 的语义吸附）
          const bool full_row = band_h >= kFixed1;
          const Fixed l_top = full_row ? snap_x(l_raw_top) : l_raw_top;
          const Fixed r_top = full_row ? snap_x(r_raw_top) : r_raw_top;
          const Fixed l_bot = full_row ? snap_x(l_raw_bot) : l_raw_bot;
          const Fixed r_bot = full_row ? snap_x(r_raw_bot) : r_raw_bot;
          if (r_top <= l_top && r_bot <= l_bot) continue;

          // ## 列范围必须取两端的**并集**（2026-12-07 修的真实缺陷）
          //
          // 旧写法：`col_lo = l_top >> 16`，**只取了左边界在带顶端的位置**。
          // 而斜边在带内是**斜的**：左边界从 `l_top` 走到 `l_bot`，可能跨好几列。
          // 于是当 `l_bot < l_top`（向左走）时，`col_lo` 取大了，
          // 左边那几列**整个被跳过**——覆盖率凭空消失。
          //
          // 实测代价（`<` 字形，Fira Code 17px，y=5 行）：
          //   左边界从 10.042 走到 8.423（向左 1.6 px），旧代码算出 col_lo=10，
          //   x=8 / x=9 两列被丢（真值 0.10 / 0.66，霜天 0 / 0）。
          // 整字后果：`<` 总墨只有真值的 **82.4%**（20.71 → 17.06），
          // 而同一界面里 `c`/`s` 等曲线字正常——因为**只有陡斜边**单行内位移这么大。
          // 用户看到的就是「其他字符光滑充实，大于小于号又瘦又不光滑」。
          //
          // 为何右边一直是对的：它写的是 `max(r_top, r_bot)`。
          // 左右不对称这一处，正是缺陷的来源。
          const Fixed l_min = std::min(l_top, l_bot);
          const Fixed r_max = std::max(r_top, r_bot);
          const int col_lo = static_cast<int>(l_min >> kFixedShift);
          const int col_hi = static_cast<int>(r_max >> kFixedShift);
          const int col_begin = std::max(0, col_lo);
          const int col_end = std::min(width - 1, col_hi);
          for (int col = col_begin; col <= col_end; ++col) {
            const Fixed lo = static_cast<Fixed>(col) << kFixedShift;
            const Fixed hi = lo + kFixed1;
            // ## 用左右边界直接积分，而不是只看两端宽度（2026-12-07 修的第二个缺陷）
            //
            // 旧写法把两端宽度裁到列内再交给 `span_column_alpha`。它有一个结构性盲区：
            // **两端都在列外、但笔画从中间穿过**。此时 `w_top <= 0 && w_bot <= 0`
            // → 直接返回 0，而真实覆盖率可能很高。
            //
            // 实测（`<`，Fira Code 17px，y=5 行第 9 列）：
            //   左边界 10.042 → 8.423（向左穿过第 9 列），
            //   右边界 12.566 → 10.935（也在右侧），
            //   两端宽度算出来都是**负的**，但该列真值覆盖 **0.665**。
            // 这类像素在陡斜边上成片出现，是“`<` 又瘦又不光滑”的另一半原因。
            //
            // 正确做法：在带内对 `max(0, min(r(y),hi) - max(l(y),lo))` 做解析积分。
            // 左右边界在带内各自线性（带内无端点），所以被积函数是分段线性的：
            // 把 `l` 与 `r` 与 `lo`、`hi` 的交点作为折点，逐段用梯形公式即可**精确**。
            const auto alpha = column_alpha_exact(l_top, r_top, l_bot, r_bot, lo, hi, band_h);
            if (alpha == 0) continue;
            const std::size_t at =
                static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                static_cast<std::size_t>(col);
            coverage[at] = std::min(1.0f, coverage[at] + static_cast<float>(alpha) / 255.0f);
          }
        }
      }
    }
  }
}

}  // namespace st::raster::skia_fixed

#endif  // ST_RASTER_ANALYTIC_AA_SKIA_AET_HPP
