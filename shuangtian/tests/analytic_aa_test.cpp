// 回归护栏：解析面积抗锯齿（analytic_aa.hpp）的数学正确性。
//
// 为什么这组用例必要：解析覆盖率是**采样法的收敛极限**，而采样法在
// 16x 超采样下逐像素误差已达 0.03（约 3% 像素面积）——也就是说，
// 「字形大致正常」这件事**完全不能证明**解析实现是对的。
// 必须用有解析解的几何直接核对数值。

#include "st/test/test.hpp"

#include <cmath>
#include <vector>

#include "st/math/path.hpp"
#include "st/raster/analytic_aa.hpp"

namespace {

using st::math::Polyline;
using st::raster::analytic_pixel_coverage;
using st::raster::build_analytic_edges;

/// 构造一个闭合矩形的折线。
auto rect_polyline(double x0, double y0, double x1, double y1) -> Polyline {
  Polyline p;
  p.points = {{static_cast<float>(x0), static_cast<float>(y0)},
              {static_cast<float>(x1), static_cast<float>(y0)},
              {static_cast<float>(x1), static_cast<float>(y1)},
              {static_cast<float>(x0), static_cast<float>(y1)}};
  p.closed = true;
  return p;
}

/// 构造一个闭合三角形的折线。
auto triangle_polyline(double x0, double y0, double x1, double y1, double x2, double y2)
    -> Polyline {
  Polyline p;
  p.points = {{static_cast<float>(x0), static_cast<float>(y0)},
              {static_cast<float>(x1), static_cast<float>(y1)},
              {static_cast<float>(x2), static_cast<float>(y2)}};
  p.closed = true;
  return p;
}

}  // namespace

/// ① 全覆盖与全空：像素整格在内部 → 1.0；在外部 → 0.0。
ST_TEST(analytic_full_and_empty_pixel) {
  const auto edges = build_analytic_edges({rect_polyline(-1, -1, 3, 3)});
  ST_CHECK(std::abs(analytic_pixel_coverage(edges, 0.0, 0.0) - 1.0) < 1e-9);
  ST_CHECK(std::abs(analytic_pixel_coverage(edges, 1.0, 1.0) - 1.0) < 1e-9);
  ST_CHECK(std::abs(analytic_pixel_coverage(edges, 9.0, 9.0) - 0.0) < 1e-9);
}

/// ② 半覆盖：矩形边界正好切在像素中间 → 恰好 0.5（两个方向）。
///
/// 这条钉住"面积与像素求交"的钳制：若漏了对像素列/行的裁剪，
/// 覆盖率会按整个整数格算，得到 1.0 而不是 0.5。
ST_TEST(analytic_half_pixel_coverage) {
  const auto vertical = build_analytic_edges({rect_polyline(-2, -2, 0.5, 2)});
  ST_CHECK(std::abs(analytic_pixel_coverage(vertical, 0.0, 0.0) - 0.5) < 1e-9);

  const auto horizontal = build_analytic_edges({rect_polyline(-2, -2, 2, 0.5)});
  ST_CHECK(std::abs(analytic_pixel_coverage(horizontal, 0.0, 0.0) - 0.5) < 1e-9);
}

/// ③ 四分之一：0.25 × 0.25 角 → 0.0625。
ST_TEST(analytic_quarter_pixel_coverage) {
  const auto edges = build_analytic_edges({rect_polyline(-2, -2, 0.25, 0.25)});
  ST_CHECK(std::abs(analytic_pixel_coverage(edges, 0.0, 0.0) - 0.0625) < 1e-9);
}

/// ④ 直角三角形：斜率跨像素时面积仍精确。
///
/// 这是"不等间距扫描线"的核心价值——固定 16x 采样在这里有 0.03 的误差，
/// 解析值必须给到 0.5 整。
ST_TEST(analytic_triangle_area_exact) {
  const auto edges = build_analytic_edges({triangle_polyline(0, 0, 1, 0, 0, 1)});
  ST_CHECK(std::abs(analytic_pixel_coverage(edges, 0.0, 0.0) - 0.5) < 1e-9);

  // (0,0)-(2,0)-(0,2) 的像素 (1,0)：三角 (1,0),(2,0),(1,1) 面积 0.5
  const auto edges2 = build_analytic_edges({triangle_polyline(0, 0, 2, 0, 0, 2)});
  ST_CHECK(std::abs(analytic_pixel_coverage(edges2, 1.0, 0.0) - 0.5) < 1e-9);
  ST_CHECK(std::abs(analytic_pixel_coverage(edges2, 0.0, 1.0) - 0.5) < 1e-9);
}

/// ⑤ 面积守恒：像素覆盖率总和 = 多边形面积（鞋带公式交叉验证）。
///
/// 这是最强的一条——它同时覆盖分带、环绕配对、像素求交三处，
/// 任何一处算错都会让总和偏离面积。
ST_TEST(analytic_area_conservation) {
  Polyline hex;
  hex.points = {{1.0f, 0.0f}, {3.0f, 0.0f}, {4.0f, 1.5f},
                {3.0f, 3.0f}, {1.0f, 3.0f}, {0.0f, 1.5f}};
  hex.closed = true;
  const auto edges = build_analytic_edges({hex});

  double total = 0.0;
  for (int y = 0; y < 4; ++y) {
    for (int x = 0; x < 5; ++x) {
      total += analytic_pixel_coverage(edges, static_cast<double>(x), static_cast<double>(y));
    }
  }

  double area = 0.0;
  const auto& pts = hex.points;
  for (std::size_t i = 0; i < pts.size(); ++i) {
    const auto& a = pts[i];
    const auto& b = pts[(i + 1) % pts.size()];
    area += static_cast<double>(a.x) * static_cast<double>(b.y) -
            static_cast<double>(b.x) * static_cast<double>(a.y);
  }
  area = std::abs(area) / 2.0;
  ST_CHECK(area > 1.0);   // 防"面积算出 0 所以恒等"的假绿
  ST_CHECK(std::abs(total - area) < 1e-6);
}

/// ⑥ 非零环绕：内孔必须被挖掉（模拟 'o' 字形的真内孔）。
///
/// 反向绕行的内多边形 ⇒ 孔中心环绕数回到 0 ⇒ 覆盖率必须是 0。
/// 若把环绕配对错写成"排序后相邻成对"，孔中心会被填成 1.0。
ST_TEST(analytic_even_odd_hole) {
  Polyline outer;
  outer.points = {{0.0f, 0.0f}, {6.0f, 0.0f}, {6.0f, 6.0f}, {0.0f, 6.0f}};
  outer.closed = true;
  Polyline inner;
  // 反向绕行（与外框相反）
  inner.points = {{2.0f, 2.0f}, {2.0f, 5.0f}, {5.0f, 5.0f}, {5.0f, 2.0f}};
  inner.closed = true;

  const auto edges = build_analytic_edges({outer, inner});
  // 孔中心：必须是 0
  ST_CHECK(std::abs(analytic_pixel_coverage(edges, 3.0, 3.0) - 0.0) < 1e-9);
  // 边框：必须是 1
  ST_CHECK(std::abs(analytic_pixel_coverage(edges, 0.0, 3.0) - 1.0) < 1e-9);
  ST_CHECK(std::abs(analytic_pixel_coverage(edges, 3.0, 0.0) - 1.0) < 1e-9);
}

/// ⑦ 单调性：斜边跨像素时覆盖率沿 x 递减（不许出现"越靠外越黑"的倒挂）。
ST_TEST(analytic_slope_is_monotone) {
  const auto edges = build_analytic_edges({triangle_polyline(0, 0, 4, 0, 0, 4)});
  double prev = 1e9;
  bool monotone = true;
  for (int x = 0; x < 4; ++x) {
    const double c = analytic_pixel_coverage(edges, static_cast<double>(x), 0.0);
    if (c > prev + 1e-9) monotone = false;
    prev = c;
  }
  ST_CHECK(monotone);

  // 首行面积 = ∫₀¹(4−y)dy = 3.5（逐像素求和应精确到这个值）
  double row_total = 0.0;
  for (int x = 0; x < 4; ++x) {
    row_total += analytic_pixel_coverage(edges, static_cast<double>(x), 0.0);
  }
  ST_CHECK(std::abs(row_total - 3.5) < 1e-6);
}

/// ⑨ 同向重叠：两个**同向**矩形的重叠区仍必须被填充。
///
/// 这条是真环绕与"相邻配对"的分水岭：同向重叠使环绕数达到 2，
/// 非零规则下仍算内部（填满）；而任何忽略 winding、只按排序成对的做法
/// 都会把重叠区当成孔。
///
/// ⚠ 这条是**逆向验证逼出来的**：最初的 ⑧ 用例（反向内孔）
/// 把实现改成"排序后相邻配对"后**仍然全绿**——因为反向绕行的孔
/// 在两种写法下都会被挖掉。必须用同向重叠才能区分。
ST_TEST(analytic_same_direction_overlap_stays_filled) {
  Polyline a;
  a.points = {{0.0f, 0.0f}, {4.0f, 0.0f}, {4.0f, 4.0f}, {0.0f, 4.0f}};
  a.closed = true;
  Polyline b;
  b.points = {{2.0f, 0.0f}, {6.0f, 0.0f}, {6.0f, 4.0f}, {2.0f, 4.0f}};
  b.closed = true;

  const auto edges = build_analytic_edges({a, b});
  // 重叠区（环绕数 = 2）必须是满覆盖
  ST_CHECK(std::abs(analytic_pixel_coverage(edges, 3.0, 1.0) - 1.0) < 1e-9);
  // 各自独占区也必须是满覆盖
  ST_CHECK(std::abs(analytic_pixel_coverage(edges, 0.0, 1.0) - 1.0) < 1e-9);
  ST_CHECK(std::abs(analytic_pixel_coverage(edges, 5.0, 1.0) - 1.0) < 1e-9);
  // 外部仍为空
  ST_CHECK(std::abs(analytic_pixel_coverage(edges, 9.0, 1.0) - 0.0) < 1e-9);
}

/// ⑧ 亚像素笔画：0.4px 宽的竖条必须给出 0.4，而不是被四舍五入成 0 或 1。
///
/// 这是小字号（10~12px）质量的直接判据：采样法在 16x 下只能给
/// 0.375 / 0.4375 这类离散值，解析法给精确的 0.4。
///
/// 容差取 1e-6 而不是 1e-9：输入坐标是 `float`（0.3f / 0.7f 无法用二进制精确表示），
/// 它们本身就只有约 7 位十进制精度——拿 1e-9 去卡是把浮点表示误差当缺陷。
ST_TEST(analytic_subpixel_stroke) {
  const auto edges = build_analytic_edges({rect_polyline(0.3, -1, 0.7, 5)});
  const double c = analytic_pixel_coverage(edges, 0.0, 2.0);
  ST_CHECK(std::abs(c - 0.4) < 1e-6);
}
