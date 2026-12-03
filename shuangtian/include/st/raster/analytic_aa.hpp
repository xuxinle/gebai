#pragma once

// 霜天 · 解析面积抗锯齿（复刻 Skia 的 SkScan_AAAPath 核心思想）
//
// Skia 的算法（`src/core/SkScan_AAAPath.cpp:33-89`）要点：
//
//   1. **扫描线不等间距**：只取三类 y——整数像素边界、线段端点、线段交点。
//      三角形状只要约 3 + H 条扫描线，而 16 级超采样要 4H 条。
//   2. **条带内是梯形**：相邻两条扫描线之间路径退化成梯形（矩形/三角形是特例）。
//   3. **算"被排除的面积"**：像素矩形与斜梯形的交集形状复杂，
//      但被排除的部分一定是简单三角形/梯形。
//
// 本实现与 Skia 的差别（如实记录）：
//   · Skia 用定点数（FDot6/SDOT）并维护活动边表；这里用双精度、逐带重建。
//     数学定义一致（像素与路径的交集面积 / 像素面积），常数因子更大。
//   · 只做标量，没有 AVX2 特化。
//
// **等价性要点**：无论超采样多少倍，收敛目标都是这里的解析值；
// 因此本实现可用来验证采样法，也是"与 Skia 栅格化器对齐"的那一层。

#ifndef ST_RASTER_ANALYTIC_AA_HPP
#define ST_RASTER_ANALYTIC_AA_HPP

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

#include "st/math/path.hpp"

namespace st::raster {

/// 一条有向边。方向决定环绕方向（非零规则）。
struct AnalyticEdge {
  double x0{0.0};
  double y0{0.0};
  double x1{0.0};
  double y1{0.0};
  int winding{1};  ///< +1 = 向下（y 增），-1 = 向上

  [[nodiscard]] auto top() const noexcept -> double { return std::min(y0, y1); }
  [[nodiscard]] auto bottom() const noexcept -> double { return std::max(y0, y1); }
  /// 在给定 y 处的 x（调用方保证 y ∈ [top, bottom)）。
  [[nodiscard]] auto x_at(double y) const noexcept -> double {
    const double dy = y1 - y0;
    if (dy == 0.0) return x0;
    return x0 + (x1 - x0) * (y - y0) / dy;
  }
};

/// 从折线集合构建边表（**跳过水平边**：它们不改变环绕数）。
[[nodiscard]] inline auto build_analytic_edges(const std::vector<math::Polyline>& polylines)
    -> std::vector<AnalyticEdge> {
  std::vector<AnalyticEdge> edges;
  for (const auto& polyline : polylines) {
    const auto& pts = polyline.points;
    if (pts.size() < 2) continue;
    const std::size_t count = pts.size();
    const std::size_t segments = polyline.closed ? count : count - 1;
    for (std::size_t i = 0; i < segments; ++i) {
      const auto& a = pts[i];
      const auto& b = pts[(i + 1) % count];
      if (a.y == b.y) continue;
      AnalyticEdge e;
      e.x0 = static_cast<double>(a.x);
      e.y0 = static_cast<double>(a.y);
      e.x1 = static_cast<double>(b.x);
      e.y1 = static_cast<double>(b.y);
      e.winding = (b.y > a.y) ? 1 : -1;
      edges.push_back(e);
    }
  }
  return edges;
}

/// 一条水平带 [y_a, y_b] 内，填充区间 [left, right] 与像素列 [px, px+1] 的交叠面积。
///
/// 带内无端点 ⇒ left/right 随 y 线性变化，clamp 到像素列后**分段线性**。
/// 折点 = 边界穿过列边界的 t 值；每段内宽度线性 ⇒ 梯形公式精确。
[[nodiscard]] inline auto strip_overlap_area(double left_a, double right_a, double left_b,
                                             double right_b, double y_a, double y_b, double px)
    -> double {
  const double h = y_b - y_a;
  if (h <= 0.0) return 0.0;
  const double lo = px;
  const double hi = px + 1.0;

  double cuts[6];
  int n = 2;
  cuts[0] = 0.0;
  cuts[1] = 1.0;
  const auto add_crossing = [&](double a, double b) {
    if (a == b) return;
    for (const double target : {lo, hi}) {
      const double t = (target - a) / (b - a);
      if (t > 1e-12 && t < 1.0 - 1e-12) {
        bool dup = false;
        for (int i = 0; i < n; ++i) {
          if (std::abs(cuts[i] - t) < 1e-12) {
            dup = true;
            break;
          }
        }
        if (!dup && n < 6) cuts[n++] = t;
      }
    }
  };
  add_crossing(left_a, left_b);
  add_crossing(right_a, right_b);
  std::sort(cuts, cuts + n);

  const auto width_at = [&](double t) {
    const double l = left_a + (left_b - left_a) * t;
    const double r = right_a + (right_b - right_a) * t;
    return std::max(0.0, std::min(r, hi) - std::max(l, lo));
  };

  double area = 0.0;
  for (int i = 0; i + 1 < n; ++i) {
    const double t0 = cuts[i];
    const double t1 = cuts[i + 1];
    area += 0.5 * (width_at(t0) + width_at(t1)) * (t1 - t0) * h;
  }
  return area;
}

/// 计算一个像素（[px, px+1] × [py, py+1]）的覆盖率（**非零环绕**规则）。
[[nodiscard]] inline auto analytic_pixel_coverage(const std::vector<AnalyticEdge>& edges,
                                                  double px, double py) -> double {
  const double top = py;
  const double bottom = py + 1.0;

  // 快速剔除：该像素行上没有任何边经过
  bool any = false;
  for (const auto& e : edges) {
    if (e.top() < bottom && e.bottom() > top) {
      any = true;
      break;
    }
  }
  if (!any) return 0.0;

  // —— 分带：切点 = 像素上下边界 + 落在其内的所有边端点 ——
  // 这正是 Skia 的"不等间距扫描线"：带内没有端点，边不折返。
  double cuts[64];
  int cut_count = 2;
  cuts[0] = top;
  cuts[1] = bottom;
  for (const auto& e : edges) {
    for (const double y : {e.y0, e.y1}) {
      if (y > top && y < bottom) {
        bool dup = false;
        for (int i = 0; i < cut_count; ++i) {
          if (std::abs(cuts[i] - y) < 1e-12) {
            dup = true;
            break;
          }
        }
        if (!dup && cut_count < 64) cuts[cut_count++] = y;
      }
    }
  }
  std::sort(cuts, cuts + cut_count);

  // 复用缓冲（每条带重建活动边表）
  struct Active {
    double x_a;
    double x_b;
    int winding;
  };
  std::vector<Active> active;
  active.reserve(edges.size());

  double covered = 0.0;
  for (int k = 0; k + 1 < cut_count; ++k) {
    const double y_a = cuts[k];
    const double y_b = cuts[k + 1];
    if (y_b - y_a <= 0.0) continue;
    const double y_mid = 0.5 * (y_a + y_b);

    active.clear();
    for (const auto& e : edges) {
      if (y_mid < e.top() || y_mid >= e.bottom()) continue;
      active.push_back(Active{e.x_at(y_a), e.x_at(y_b), e.winding});
    }
    if (active.size() < 2) continue;

    std::sort(active.begin(), active.end(),
              [](const Active& a, const Active& b) { return a.x_a < b.x_a; });

    // **非零环绕**：从左到右累加环绕数，winding≠0 的区间即被填充。
    int winding = 0;
    double span_left_a = 0.0;
    double span_left_b = 0.0;
    for (std::size_t i = 0; i < active.size(); ++i) {
      const int before = winding;
      winding += active[i].winding;
      // 进入非零（0 → 非0）：记下左边界
      if (before == 0 && winding != 0) {
        span_left_a = active[i].x_a;
        span_left_b = active[i].x_b;
      } else if (before != 0 && winding == 0) {
        // 回到零：右边界是这一条边，累加这一段面积
        covered += strip_overlap_area(span_left_a, active[i].x_a, span_left_b, active[i].x_b,
                                      y_a, y_b, px);
      }
    }
    // winding 不归零 = 路径未闭合；按"到最右边界"处理（与 Skia 的容错一致）
    if (winding != 0 && !active.empty()) {
      covered += strip_overlap_area(span_left_a, active.back().x_a, span_left_b,
                                    active.back().x_b, y_a, y_b, px);
    }
  }
  return std::clamp(covered, 0.0, 1.0);
}

/// 把折线集合解析光栅化成覆盖率位图。
///
/// 像素 (x,y) 对应路径坐标里 [x, x+1] × [y, y+1]（调用方负责平移到该坐标系）。
inline void analytic_rasterize(const std::vector<math::Polyline>& polylines, int width,
                               int height, std::vector<float>& coverage) {
  coverage.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height), 0.0f);
  const auto edges = build_analytic_edges(polylines);
  if (edges.empty()) return;

  double y_min = 1e18;
  double y_max = -1e18;
  double x_min = 1e18;
  double x_max = -1e18;
  for (const auto& e : edges) {
    y_min = std::min(y_min, e.top());
    y_max = std::max(y_max, e.bottom());
    x_min = std::min(x_min, std::min(e.x0, e.x1));
    x_max = std::max(x_max, std::max(e.x0, e.x1));
  }
  const int y_begin = std::max(0, static_cast<int>(std::floor(y_min)));
  const int y_end = std::min(height, static_cast<int>(std::ceil(y_max)) + 1);
  const int x_begin = std::max(0, static_cast<int>(std::floor(x_min)));
  const int x_end = std::min(width, static_cast<int>(std::ceil(x_max)) + 1);

  for (int y = y_begin; y < y_end; ++y) {
    for (int x = x_begin; x < x_end; ++x) {
      const double c =
          analytic_pixel_coverage(edges, static_cast<double>(x), static_cast<double>(y));
      if (c > 0.0) {
        coverage[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                 static_cast<std::size_t>(x)] = static_cast<float>(c);
      }
    }
  }
}

}  // namespace st::raster

#endif  // ST_RASTER_ANALYTIC_AA_HPP
