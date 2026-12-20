// 绘制优化的**像素等价性**门禁（2026-10 性能轮）。
//
// ## 它守的是什么
//
// 本轮把两处绘制换成了更省的实现（见 `docs/PAINT_DIAGNOSIS.md`）：
//   ① 卡片边框：`stroke_path(圆角矩形)` → `fill_path(make_rounded_border_ring(...))`
//      —— 6.9 ms/帧 → ≈2.5 ms/帧；
//   ② 两层投影：两次 `draw_shadow` → `draw_shadow_layered`（预合成一张缓存贴图）
//      —— 14.0 ms/帧 → ≈6.9 ms/帧。
//
// 两者**都不逐像素相同**（抗锯齿逼近不同），因此不能靠"截图哈希相等"来守。
// 本文件把可接受的口径显式写下来，让"为了提速把边框画错"这类事故当场红灯：
//
// | 断言 | 口径 | 为什么是这个口径 |
// |---|---|---|
// | 覆盖范围 | 边框仍然完全落在 `rect` 之内、厚度等于 `width` | 走位的边框是最典型的退化 |
// | 斜带面积守恒 | 同宽不同角度的带，墨量相等 | 覆盖率必须按像素累加；逐段混合在斜边上有系统性欠墨（圆角看“比直边细”的根因）|
// | 环总墨量 | 实测 = 中心线周长 × 宽度 | 不依赖实现细节的几何事实，能同时抓住“弧变薄”与“厚度错” |
// | 边缘等价 | 与旧实现比，**多数像素完全一致**，其余只差抗锯齿 | 0.1% 级差异是逼近差异，不是错位 |
// | 阴影等价 | 与两次 `draw_shadow` 在**铺上不透明底色后**逐像素一致 | `src-over` 结合律保证：合并两层再贴 ≡ 依次贴两次 |
//
// 阴影那条是本轮最关键的**正确性论证**：贴图存的是"阴影自身的预乘 RGBA"
// （从全透明开始合成），不是"合成到背景上的结果"——后者会把底色烘进贴图，
// 元素底下一有渐变/别的元素就错。所以断言要**在非纯色底上**也成立。

#include <cmath>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <format>
#include <string>
#include <vector>

#include "st/core/print.hpp"
#include "st/core/log.hpp"
#include "st/math/color.hpp"
#include "st/raster/canvas.hpp"
#include "st/raster/paint.hpp"
#include "st/math/path.hpp"
#include "st/raster/surface.hpp"
#include "st/test/test.hpp"
#include "st/ui/components/basic/card.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/style/theme.hpp"

namespace {

using st::math::Color;
using st::raster::Canvas;
using st::raster::Paint;
using st::math::Path;

inline constexpr int kWidth = 320;
inline constexpr int kHeight = 240;

[[nodiscard]] auto make_canvas(float scale = 1.0f) -> Canvas {
  Canvas canvas = Canvas::for_logical_size(kWidth, kHeight, scale);
  canvas.clear(Color::rgb(0xF7, 0xF8, 0xFA));
  return canvas;
}

struct PixelDiff {
  std::size_t differing{0};
  std::size_t total{0};
  int max_delta{0};
  int worst_x{0};
  int worst_y{0};
  [[nodiscard]] auto ratio() const -> double {
    return total == 0 ? 0.0 : static_cast<double>(differing) / static_cast<double>(total);
  }
};

[[nodiscard]] auto diff(const Canvas& left, const Canvas& right) -> PixelDiff {
  PixelDiff result;
  for (int y = 0; y < left.physical_height(); ++y) {
    for (int x = 0; x < left.physical_width(); ++x) {
      const Color a = left.pixel_at(x, y);
      const Color b = right.pixel_at(x, y);
      const int delta = std::max({std::abs(static_cast<int>(a.r) - static_cast<int>(b.r)),
                                  std::abs(static_cast<int>(a.g) - static_cast<int>(b.g)),
                                  std::abs(static_cast<int>(a.b) - static_cast<int>(b.b)),
                                  std::abs(static_cast<int>(a.a) - static_cast<int>(b.a))});
      ++result.total;
      if (delta > 0) ++result.differing;
      if (delta > result.max_delta) {
        result.max_delta = delta;
        result.worst_x = x;
        result.worst_y = y;
      }
    }
  }
  return result;
}

/// 旧实现（描边）——**保留一份供对照**，不要因为"代码里没人用"就删：
/// 它是本文件所有边框断言的参考基准。
void draw_border_by_stroke(Canvas& canvas, st::math::Rect rect, float radius, Color color,
                           float width) {
  const float half = width * 0.5f;
  Path outline;
  outline.add_rounded_rect(rect.inset(st::math::Insets::all(half)),
                           radius > half ? radius - half : 0.0f);
  canvas.stroke_path(outline, Paint::solid(color), width);
}

void draw_border_by_ring(Canvas& canvas, st::math::Rect rect, float radius, Color color,
                         float width) {
  canvas.fill_path(st::math::make_rounded_border_ring(rect, radius, width),
                   Paint::solid(color));
}

/// 边框墨量（与背景的通道差之和）——用来断言"厚度没变"：
/// 环形与描边的抗锯齿分布不同，但**总墨量应当接近**（两者覆盖同一块几何区域）。
[[nodiscard]] auto border_ink(const Canvas& canvas, const Color& background) -> double {
  double total = 0.0;
  for (int y = 0; y < canvas.physical_height(); ++y) {
    for (int x = 0; x < canvas.physical_width(); ++x) {
      const Color pixel = canvas.pixel_at(x, y);
      total += std::abs(static_cast<double>(pixel.r) - static_cast<double>(background.r));
      total += std::abs(static_cast<double>(pixel.g) - static_cast<double>(background.g));
      total += std::abs(static_cast<double>(pixel.b) - static_cast<double>(background.b));
    }
  }
  return total;
}

}  // namespace

// ————————————————————————————————————————————————————————————————————————————
// ① 边框：环形填充 vs 描边
// ————————————————————————————————————————————————————————————————————————————

/// 覆盖范围：环形边框**不越界**，且确实画出了东西（两者的基本正确性）。
ST_TEST(border_ring_covers_same_area_as_stroke) {
  const Color background = Color::rgb(0xF7, 0xF8, 0xFA);
  const Color border = Color::rgb(0xD3, 0xDC, 0xE9);
  const st::math::Rect box{60.0f, 40.0f, 140.0f, 48.0f};
  constexpr float kRadius = 12.0f;
  constexpr float kBorderWidth = 1.0f;

  Canvas ring_canvas = make_canvas();
  draw_border_by_ring(ring_canvas, box, kRadius, border, kBorderWidth);
  Canvas stroke_canvas = make_canvas();
  draw_border_by_stroke(stroke_canvas, box, kRadius, border, kBorderWidth);

  const double ring_ink = border_ink(ring_canvas, background);
  const double stroke_ink = border_ink(stroke_canvas, background);
  st::log::out("[border-ink] 环形 {:.0f} · 描边 {:.0f} · 比值 {:.3f}\n", ring_ink, stroke_ink,
            ring_ink / stroke_ink);
  ST_CHECK(ring_ink > 0.0);
  ST_CHECK(stroke_ink > 0.0);
  // 两者覆盖同一块几何：墨量差异必须很小（不同抗锯齿逼近的固有差别）
  ST_CHECK(ring_ink > stroke_ink * 0.9);
  ST_CHECK(ring_ink < stroke_ink * 1.1);

  // 越界检查：环形边框绝不应该画到 `box` 之外（外扩一个像素容抗锯齿）
  const st::math::IntRect outside = ring_canvas.to_physical(box.inflate(1.0f)).intersect(
      st::math::IntRect{0, 0, kWidth, kHeight});
  bool outside_clean = true;
  for (int y = 0; y < ring_canvas.physical_height(); ++y) {
    for (int x = 0; x < ring_canvas.physical_width(); ++x) {
      const bool inside = x >= outside.x && x < outside.right() && y >= outside.y &&
                          y < outside.bottom();
      if (inside) continue;
      if (ring_canvas.pixel_at(x, y) != background) outside_clean = false;
    }
  }
  ST_CHECK(outside_clean);
}

/// 内圈子路径必须**自成一条闭合子路径**，且它的起点落在内圈的角上。
///
/// 缺陷形态（2026-10-06 实测）：内圈反向重发时把 `MoveTo` 当 `line_to` 又漏了起点，
/// 同时把原子的 `Close` 也重发了一遍——命令流成为 `…Z Z C(14,1)…`。后果不是「内圈偏一点」，
/// 而是**内圈从外圈起点起步**：四个圆角弧上有成段像素完全没墨，
/// 肉眼看到的就是「卡片的圆角是断的、发虚」。
ST_TEST(border_ring_inner_contour_is_closed) {
  const st::math::Rect box{0.0f, 0.0f, 100.0f, 60.0f};
  constexpr float kRadius = 14.0f;
  constexpr float kBorderWidth = 1.0f;
  const Path ring = st::math::make_rounded_border_ring(box, kRadius, kBorderWidth);

  const auto polylines = ring.flatten(0.25f);
  ST_CHECK(polylines.size() == 2);
  ST_CHECK(polylines[0].closed);
  ST_CHECK(polylines[1].closed);
  // 内圈展平后必须回到自己的起点（闭合），且**不**从外圈起点 (14,0) 出发。
  const auto& inner = polylines[1].points;
  ST_CHECK(inner.size() >= 3);
  const float dx = inner.front().x - inner.back().x;
  const float dy = inner.front().y - inner.back().y;
  ST_CHECK(std::sqrt(dx * dx + dy * dy) < 0.01f);
  // 内圈首点应贴近内圈几何：x 在 [0, kRadius]，y 在 [kBorderWidth, kRadius]。
  ST_CHECK(inner.front().x >= 0.0f && inner.front().x <= kRadius);
  ST_CHECK(inner.front().y >= kBorderWidth - 0.01f && inner.front().y <= kRadius);
}

/// 四个圆角弧上的墨量必须与描边等价——**直段对不一定能暴露内圈错位**，
/// 圆角才是判据。回退内圈重建后本条变红（四角墨量比降到 ~0.5）。
ST_TEST(border_ring_arcs_carry_same_ink_as_stroke) {
  const Color border = Color::rgb(0xD3, 0xDC, 0xE9);
  const Color background = Color::rgb(0xF7, 0xF8, 0xFA);
  const st::math::Rect box{60.0f, 40.0f, 140.0f, 48.0f};
  constexpr float kRadius = 12.0f;
  constexpr float kBorderWidth = 1.0f;

  Canvas ring_canvas = make_canvas();
  draw_border_by_ring(ring_canvas, box, kRadius, border, kBorderWidth);
  Canvas stroke_canvas = make_canvas();
  draw_border_by_stroke(stroke_canvas, box, kRadius, border, kBorderWidth);

  // 四角各取半径见方的一块（含弧线本体）。
  struct Quadrant {
    float x;
    float y;
    const char* name;
  };
  const std::vector<Quadrant> quadrants{
      {box.x, box.y, "TL"}, {box.right() - kRadius, box.y, "TR"},
      {box.x, box.bottom() - kRadius, "BL"}, {box.right() - kRadius, box.bottom() - kRadius, "BR"}};
  const auto region_ink = [&background](const Canvas& canvas, const Quadrant& quadrant) -> double {
    double total = 0.0;
    const int x0 = static_cast<int>(std::floor(quadrant.x)) - 1;
    const int y0 = static_cast<int>(std::floor(quadrant.y)) - 1;
    const int x1 = static_cast<int>(std::ceil(quadrant.x + kRadius)) + 1;
    const int y1 = static_cast<int>(std::ceil(quadrant.y + kRadius)) + 1;
    for (int y = std::max(y0, 0); y < std::min(y1, canvas.physical_height()); ++y) {
      for (int x = std::max(x0, 0); x < std::min(x1, canvas.physical_width()); ++x) {
        const Color pixel = canvas.pixel_at(x, y);
        total += std::abs(static_cast<double>(pixel.r) - static_cast<double>(background.r));
        total += std::abs(static_cast<double>(pixel.g) - static_cast<double>(background.g));
        total += std::abs(static_cast<double>(pixel.b) - static_cast<double>(background.b));
      }
    }
    return total;
  };

  for (const Quadrant& quadrant : quadrants) {
    const double ring_value = region_ink(ring_canvas, quadrant);
    const double stroke_value = region_ink(stroke_canvas, quadrant);
    ST_CHECK(stroke_value > 0.0);
    const double ratio = ring_value / stroke_value;
    st::log::out("[border-arc] {} 角：环形 {:.0f} vs 描边 {:.0f} 比 {:.3f}\n", quadrant.name,
              ring_value, stroke_value, ratio);
    ST_CHECK(ratio > 0.95 && ratio < 1.05);
  }
}

/// 斜向带的**面积必须守恒**：同一宽度、不同角度的带，墨量应当相等。
///
/// 缺陷形态（2026-10-06 实测）：扫描线覆盖率**逐 run 混合**时，斜边上同一像素被多段
/// 各碰一点，每段的 8 位量化零头都差一点，累加后形成系统性欠墨；
/// 而水平/垂直边每像素只被一段完整覆盖，恰好不差。实测（1 逻辑px 宽、60 逻辑px 长、scale=2）：
/// 0°/90° 比 1.0000，15° 0.8817、30° 0.8713、**45° 0.8568**、75° 0.9462。
/// 圆角边框的弧段就是斜向带 ⇒ 用户看到的“圆角比直边细”。
///
/// 判据用**斜向与水平两档的比较**（而非与解析面积比）：后者的容差会随实现细节漂，
/// 而“同一宽度在不同角度下墨量相等”是不依赖实现的几何事实。
ST_TEST(diagonal_band_ink_is_angle_independent) {
  const Color background = Color::rgb(0xF7, 0xF8, 0xFA);
  const Color ink = Color::rgb(0x10, 0x14, 0x1A);
  constexpr float kLength = 60.0f;
  constexpr float kBandWidth = 1.0f;
  const auto band_ink = [&](float angle_deg) -> double {
    const float radians = angle_deg * 3.14159265358979323846f / 180.0f;
    const float dx = std::cos(radians) * kLength;
    const float dy = std::sin(radians) * kLength;
    const float nx = -std::sin(radians) * kBandWidth * 0.5f;
    const float ny = std::cos(radians) * kBandWidth * 0.5f;
    const float x0 = 60.0f;
    const float y0 = 60.0f;
    Path band;
    band.move_to(st::math::Point{x0 + nx, y0 + ny});
    band.line_to(st::math::Point{x0 + dx + nx, y0 + dy + ny});
    band.line_to(st::math::Point{x0 + dx - nx, y0 + dy - ny});
    band.line_to(st::math::Point{x0 - nx, y0 - ny});
    band.close();
    Canvas canvas = make_canvas();
    canvas.fill_path(band, Paint::solid(ink));
    return border_ink(canvas, background);
  };
  const double horizontal = band_ink(0.0f);
  ST_CHECK(horizontal > 0.0);
  for (const float angle : {15.0f, 30.0f, 45.0f, 60.0f, 75.0f}) {
    const double value = band_ink(angle);
    const double ratio = value / horizontal;
    st::log::out("[band-ink] {:>4.0f}° 墨量 {:.1f}（水平 {:.1f}）比 {:.4f}\n",
              static_cast<double>(angle), value, horizontal, ratio);
    // 修复前 45° 只有 0.857；修复后六档全部在 1.0000±0.005。
    ST_CHECK(ratio > 0.99 && ratio < 1.01);
  }
}

/// 圆角边框环的总墨量 = **周长 × 宽度**（不依赖任何实现细节的几何事实）。
///
/// 为何不能用“四角方框墨量 / 四角框面积”这类归一化：角区 r×r 方框里大半是空的，
/// 除出来的“每像素墨量”天生偏低（实测这个错误量法给出 0.9602，而逐像素真值是 1.00）。
/// 量法必须跟着几何走：沿路径积分才有可比性。
///
/// 两处独立成因（2026-10-06 各修一处）：
///   ① `Canvas::blend_coverage_runs` 逐 run 混合（8 位量化误差在斜边上累积）；
///   ② `detail::rasterize_mask` 逐段**取最大值**而非累加（GPU 路径遮罩）。
/// 两处未修时本条实测约 0.86（`tools/ring_raster_probe.cpp` 与端到端截图为证）。
ST_TEST(border_ring_total_ink_matches_perimeter_times_width) {
  const Color background = Color::rgb(0xF7, 0xF8, 0xFA);
  const Color border = Color::rgb(0x10, 0x14, 0x1A);
  const st::math::Rect box{40.0f, 30.0f, 100.0f, 60.0f};
  constexpr float kRadius = 14.0f;
  constexpr float kBorderWidth = 1.0f;
  Canvas canvas = make_canvas();
  canvas.fill_path(st::math::make_rounded_border_ring(box, kRadius, kBorderWidth),
                   Paint::solid(border));
  const double measured = border_ink(canvas, background);
  // 周长取**中心线**（半径 = r − 宽/2）：平行带的面积 = 宽 × 中心线周长。
  // 用外圈周长会系统性高估（外角弧更长）。实测：用外圈算出 0.988，改用中心线为 0.999。
  const double mid_radius = static_cast<double>(kRadius) - static_cast<double>(kBorderWidth) * 0.5;
  const double straight = 2.0 * (static_cast<double>(box.width) - 2.0 * static_cast<double>(kRadius)) +
                          2.0 * (static_cast<double>(box.height) - 2.0 * static_cast<double>(kRadius));
  const double arcs = 2.0 * 3.14159265358979323846 * mid_radius;
  const double full_ink = std::abs(static_cast<double>(border.r) - static_cast<double>(background.r)) +
                          std::abs(static_cast<double>(border.g) - static_cast<double>(background.g)) +
                          std::abs(static_cast<double>(border.b) - static_cast<double>(background.b));
  const double expected = (straight + arcs) * static_cast<double>(kBorderWidth) * full_ink;
  const double ratio = measured / expected;
  st::log::out("[ring-ink] 实测 {:.1f} · 周长×宽 {:.1f} · 比 {:.4f}（直线段 {:.1f} + 弧 {:.1f}）\n",
            measured, expected, ratio, straight, arcs);
  ST_CHECK(ratio > 0.99 && ratio < 1.01);
}

/// 遮罩光栅化（`detail::rasterize_mask`）的覆盖率必须按像素累加，不是逐段取最大值。
///
/// 为什么另开一条（而不是用 `border_ring_total_ink_…`）：那条量的是**填充路径**
/// （`Canvas::fill_path` → `detail::fill_path_aa` → `blend_coverage_runs`），
/// 它归 `blend_coverage_runs` 管，**不经过 `rasterize_mask`**。
/// 逆向验证当场报出这个错归因：把 `rasterize_mask` 改回取最大值时，
/// 那条依然是绿的——它根本量不到这个缺陷。真正走遮罩的入口是**路径裁剪**。
///
/// 为何量**细环**而不是实心块：实心块只有边缘一圈受影响，取最大值/累加的差
/// 只有 0.18%（实测：实心块 0.9982 vs 0.9997）——**太小，抓不住**。
/// 而“环”让每个像素都是边界像素（环宽 = 1 逻辑 px），缺陷信号被放到最大
/// （实测：取最大值 0.9178 vs 累加 1.0009）。这恰好也是用户看到的那个形状（圆角边框）。
///
/// 为何用**填满裁剪区看几何面积**而不是看“弧比直边细”：屏幕像素上混了两次
/// 抗锯齿（先遮罩、再混合），逐像素权重与几何厚度不是线性关系；
/// 而“裁剪区填满后剩下的墨迹 = 那部分几何”，是可直接与解析面积对齐的量。
ST_TEST(clip_mask_coverage_accumulates_instead_of_maxing) {
  const Color background = Color::rgb(0xF7, 0xF8, 0xFA);
  const Color ink = Color::rgb(0x10, 0x14, 0x1A);
  // 填充面积（逻辑 px²）= 对全屏填色，但被裁剪路径限住的部分。
  const auto clipped_area = [&](const st::math::Path& clip) -> double {
    Canvas canvas = make_canvas();
    canvas.clear(background);
    canvas.push_clip_path(clip);
    canvas.fill_rect(st::math::Rect{0.0f, 0.0f, static_cast<float>(kWidth),
                                    static_cast<float>(kHeight)},
                     Paint::solid(ink));
    canvas.pop_clip();
    double sum = 0.0;
    for (int y = 0; y < kHeight; ++y) {
      for (int x = 0; x < kWidth; ++x) {
        const Color pixel = canvas.pixel_at(x, y);
        sum += (static_cast<double>(background.r) - static_cast<double>(pixel.r)) /
               (static_cast<double>(background.r) - static_cast<double>(ink.r));
      }
    }
    return sum;
  };
  constexpr double kPi = 3.14159265358979323846;
  const st::math::Rect box{30.0f, 25.0f, 120.0f, 90.0f};
  constexpr float kRadius = 18.0f;
  constexpr float kWidthPx = 1.0f;

  // 量尺自检：直角满矩形应当精确等于长×宽。
  st::math::Path square_clip;
  square_clip.add_rect(box);
  const double square_area = clipped_area(square_clip);
  ST_CHECK_NEAR(square_area, 120.0 * 90.0, 120.0 * 90.0 * 0.005);

  // 圆角环 = 外圈正向 + 内圈反向（与卡片边框同一个工厂）。
  st::math::Path ring = st::math::make_rounded_border_ring(box, kRadius, kWidthPx);
  const double ring_area = clipped_area(ring);
  const double mid_radius = static_cast<double>(kRadius) - static_cast<double>(kWidthPx) * 0.5;
  const double analytic = (2.0 * (120.0 - 2.0 * static_cast<double>(kRadius)) +
                           2.0 * (90.0 - 2.0 * static_cast<double>(kRadius)) +
                           2.0 * kPi * mid_radius) *
                          static_cast<double>(kWidthPx);
  const double ratio = ring_area / analytic;
  st::log::out("[clip-mask] 直角自检 {:.1f}（应为 {:.1f}）· 环 {:.2f}（解析 {:.2f}）· 比 {:.4f}\n",
            square_area, 120.0 * 90.0, ring_area, analytic, ratio);
  // 取最大值（旧）实测 0.9178；累加实测 1.0009。
  ST_CHECK(ratio > 0.99 && ratio < 1.01);
}

/// **裁剪遮罩缓存不改像素**（2026-12-03）。
///
/// ## 它守的两条
///
/// `push_clip_rounded_rect` 现在按**几何键**复用遮罩（`clip_masks_`），而键里
/// **减掉了遮罩原点**——否则缓存只在“同一绝对位置”命中（与 `path_geometry_key`
/// 同一个错误）。于是这里必须钉住两件事：
///
/// 1. **平移后仍命中且像素一致**：同一尺寸的圆角裁剪，画在 (30,25) 与 (150,80)
///    必须得到形状相同的遮罩；若键没减原点，它不会错（只是白不命中）；
///    但若减错（多减/漏减），就会把**别人的形状**贴到这里——那才是真正的风险。
/// 2. **不同几何不得串用**：半径只差 1px 就必颅是两张遮罩。
///    串用的症状是“某个容器的圆角变成另一个的弧度”，远看完全正常。
///
/// 判据是**逐像素相等**（同一份代码跑两遍，一次冷缓存、一次热缓存）：
/// 缓存的定义就是“不改变输出”，任何偏差都是缺陷。
ST_TEST(clip_mask_cache_does_not_change_pixels) {
  const Color background = Color::rgb(0xF7, 0xF8, 0xFA);
  const Color ink = Color::rgb(0x10, 0x14, 0x1A);
  const auto render = [&](Canvas& canvas, const st::math::Rect& box, float radius) {
    canvas.clear(background);
    canvas.push_clip_rounded_rect(box, radius);
    // 填一大块（远超裁剪区）：看得见的部分 = 裁剪形状。
    canvas.fill_rect(st::math::Rect{0.0F, 0.0F, static_cast<float>(kWidth),
                                    static_cast<float>(kHeight)},
                     Paint::solid(ink));
    canvas.pop_clip();
  };
  const auto diff_of = [](const Canvas& lhs, const Canvas& rhs) -> int {
    int differing = 0;
    const auto left = lhs.pixels();
    const auto right = rhs.pixels();
    for (std::size_t index = 0; index < left.size() && index < right.size(); ++index) {
      if (left[index] != right[index]) ++differing;
    }
    return differing;
  };

  // ① 冷 vs 热：同一形状画两遍（第二遍必定命中缓存）。
  {
    Canvas canvas = make_canvas(1.0F);
    const st::math::Rect box{30.0F, 25.0F, 120.0F, 90.0F};
    render(canvas, box, 18.0F);
    const std::vector<std::uint32_t> cold(canvas.pixels().begin(), canvas.pixels().end());
    render(canvas, box, 18.0F);
    int differing = 0;
    const auto warm = canvas.pixels();
    for (std::size_t index = 0; index < cold.size() && index < warm.size(); ++index) {
      if (cold[index] != warm[index]) ++differing;
    }
    st::log::out("[clip-cache] 同形状冷/热：超差 {} px\n", differing);
    ST_CHECK(differing == 0);
  }

  // ② 平移：同一尺寸挪到另一位置，与“从未缓存过” 的参照逐像素相等。
  {
    const st::math::Rect first{30.0F, 25.0F, 120.0F, 90.0F};
    const st::math::Rect second{150.0F, 80.0F, 120.0F, 90.0F};
    Canvas cached = make_canvas(1.0F);
    render(cached, first, 18.0F);   // 先填缓存
    render(cached, second, 18.0F);  // 本应命中（键已减原点）
    Canvas fresh = make_canvas(1.0F);
    // 参照：换一张新画布，只画第二个——它的遮罩必须是同一张。
    render(fresh, second, 18.0F);
    const int differing = diff_of(cached, fresh);
    st::log::out("[clip-cache] 平移后 vs 新画布：超差 {} px\n", differing);
    ST_CHECK(differing == 0);
  }

  // ③ 不同半径不得串用：r=18 的缓存不得被 r=17 命中。
  {
    const st::math::Rect box{30.0F, 25.0F, 120.0F, 90.0F};
    Canvas mixed = make_canvas(1.0F);
    render(mixed, box, 18.0F);   // 先把 r=18 存进缓存
    render(mixed, box, 11.0F);   // 换半径：必须重新建遮罩
    Canvas fresh = make_canvas(1.0F);
    render(fresh, box, 11.0F);
    const int differing = diff_of(mixed, fresh);
    st::log::out("[clip-cache] 半径 18→11 不得串用：超差 {} px\n", differing);
    ST_CHECK(differing == 0);
  }
}

/// 边缘等价：与描边比，**绝大多数像素完全一致**，其余差异只来自抗锯齿逼近。
ST_TEST(border_ring_edge_matches_stroke_within_tolerance) {
  const Color border = Color::rgb(0xD3, 0xDC, 0xE9);
  struct Case {
    float width_px;
    float radius;
    float border_width;
    float dpi;
  };
  const std::vector<Case> cases{{140.0f, 12.0f, 1.0f, 1.0f}, {140.0f, 12.0f, 2.0f, 1.0f},
                                {140.0f, 12.0f, 1.0f, 2.0f}, {200.0f, 6.0f, 1.5f, 1.0f}};
  for (const Case& item : cases) {
    const st::math::Rect box{60.0f, 40.0f, item.width_px, 80.0f};
    Canvas ring_canvas = make_canvas(item.dpi);
    draw_border_by_ring(ring_canvas, box, item.radius, border, item.border_width);
    Canvas stroke_canvas = make_canvas(item.dpi);
    draw_border_by_stroke(stroke_canvas, box, item.radius, border, item.border_width);
    const PixelDiff result = diff(ring_canvas, stroke_canvas);
    st::log::out("[border-diff] w={:.0f} r={:.0f} bw={:.1f} dpi={:.1f}：超差 {:.3f}%（Δ≤{}）\n",
              static_cast<double>(item.width_px), static_cast<double>(item.radius),
              static_cast<double>(item.border_width), static_cast<double>(item.dpi),
              result.ratio() * 100.0, result.max_delta);
    // 超差像素是**边框边缘**上的抗锯齿分布差异，量级 <1%
    ST_CHECK(result.ratio() < 0.01);
    ST_CHECK(result.max_delta <= 64);
  }
}

/// 小数坐标的边框必须**先对齐到整像素**再画环，否则 1px 边会被抗锯齿
/// 摊到两行上各一半，看上去就是「边缘发虚」。
///
/// 判据选**峰值强度**而不是面积：摊开与铺满的总墨量接近，面积判据分不出来；
/// 而肉眼看到的是「那一条线黑不黑」。
///
/// ⚠ 必须走**真实的 `Element::paint_box`**。本用例第一版是自己造两个矩形
/// 直接调 `make_rounded_border_ring`，结果**回退实现后仍然全绿**——因为它量的
/// 是“手写的对齐 vs 手写的不对齐”，根本没经过被测代码，是个纯摆设。
ST_TEST(border_edge_lands_on_whole_pixels_after_snapping) {
  st::ui::Theme theme = st::ui::Theme::dark();
  const st::math::Color border = theme.colors().border;
  const st::math::Color background = theme.colors().bg;

  // 一个语体卡片，**刻意放在小数 y 上**（实测 gallery 里 `y = 243.992` 这类几何很常见）。
  const st::math::Rect box{20.0f, 40.453125f, 120.0f, 60.0f};

  st::ui::Card card{};
  card.set_radius(8.0f);
  card.apply_theme(theme);
  card.arrange(st::ui::RenderContext{theme, nullptr, 0.0}, box);

  Canvas canvas = make_canvas();
  canvas.clear(background);
  card.paint(st::ui::RenderContext{theme, nullptr, 0.0}, canvas);

  // 沿卡片上缘纵向取样（取中段避开圆角），看**最强的那一行**有多接近边框色。
  const int col = static_cast<int>(box.x) + 40;
  const int top_row = static_cast<int>(box.y);  // 40（floor）
  int peak = 0;
  for (int y = top_row - 2; y <= top_row + 3; ++y) {
    const st::math::Color c = canvas.pixel_at(col, y);
    const int diff = std::abs(static_cast<int>(c.r) - static_cast<int>(background.r)) +
                     std::abs(static_cast<int>(c.g) - static_cast<int>(background.g)) +
                     std::abs(static_cast<int>(c.b) - static_cast<int>(background.b));
    // 只统计“靠背景那一侧”的方向，避免卡片内部底色干扰
    peak = std::max(peak, diff);
  }
  // 满分口径：`border` 令牌**先合成到背景**再算色差。
  //
  // ⚠ 这里必须合成（曾经漏了，代价：本用例变成了“只有边框画错才通过”）：
  // `border` 是**半透明**的（暗色 `rgba(255,255,255,59)`，alpha=59），
  // 它在屏幕上呈现的颜色是它与底色的合成值，不是字面的 255。
  // 拿未合成的 RGB 当满分时，`full` = 711，而任何“正确”的半透明边框
  // 实测只有 164 —— 于是判据 `peak >= full*0.8` 永不可达；
  // 它历史上能绿，恰恰因为 `Card::apply_theme` 当时把 alpha 覆盖成了 255
  // （把半透明边变成了不透明白框，`full` 才对得上）。那是缺陷在养着测试。
  const auto composite_over_background = [&background](const st::math::Color& c) {
    const double a = static_cast<double>(c.a) / 255.0;
    const auto mix = [a](std::uint8_t top, std::uint8_t bottom) {
      return static_cast<int>(std::lround(static_cast<double>(top) * a +
                                          static_cast<double>(bottom) * (1.0 - a)));
    };
    return std::array<int, 3>{mix(c.r, background.r), mix(c.g, background.g),
                              mix(c.b, background.b)};
  };
  const auto shown = composite_over_background(border);
  const auto base = std::array<int, 3>{background.r, background.g, background.b};
  const int full = std::abs(shown[0] - base[0]) + std::abs(shown[1] - base[1]) +
                   std::abs(shown[2] - base[2]);
  st::log::out("[border-snap] 上缘峰值 {}（满分 {}，令牌 alpha={}）\n", peak, full,
            static_cast<int>(border.a));

  // 对齐后那条边必须**铺满一整像素行**：峰值接近满值。
  // 不对齐时它被摊到两行、每行约一半——这就是用户看到的“边缘不够平滑”。
  ST_CHECK(peak >= full * 8 / 10);
}

/// 退化边界：非正厚度、超大厚度、放不下内圈的窄矩形都不能崩、不能画错。
ST_TEST(border_ring_handles_degenerate_geometry) {
  const Color border = Color::rgb(0xD3, 0xDC, 0xE9);
  const Color background = Color::rgb(0xF7, 0xF8, 0xFA);
  // 非正厚度 = 实心圆角矩形
  {
    Canvas canvas = make_canvas();
    draw_border_by_ring(canvas, st::math::Rect{60.0f, 40.0f, 100.0f, 60.0f}, 10.0f, border, 0.0f);
    ST_CHECK(canvas.pixel_at(110, 70) == border);   // 中心被填满
  }
  // 厚度大于半宽 → 退化实心，不产生空洞、不越界
  {
    Canvas canvas = make_canvas();
    draw_border_by_ring(canvas, st::math::Rect{60.0f, 40.0f, 20.0f, 20.0f}, 8.0f, border, 40.0f);
    ST_CHECK(canvas.pixel_at(70, 50) == border);
  }
  // 半径为 0（直角环）
  {
    Canvas canvas = make_canvas();
    draw_border_by_ring(canvas, st::math::Rect{60.0f, 40.0f, 100.0f, 60.0f}, 0.0f, border, 2.0f);
    ST_CHECK(canvas.pixel_at(110, 70) == background);   // 直角环中心是空的
  }
}

/// 圆角环的**内圈是真的反向**：中心是空的，四角也是空的（不是"退化成一个圆"）。
ST_TEST(border_ring_is_hollow) {
  const Color border = Color::rgb(0xD3, 0xDC, 0xE9);
  Canvas canvas = make_canvas();
  const st::math::Rect box{60.0f, 40.0f, 140.0f, 80.0f};
  draw_border_by_ring(canvas, box, 12.0f, border, 2.0f);
  // 几何中心
  ST_CHECK(canvas.pixel_at(static_cast<int>(box.x + box.width * 0.5f),
                           static_cast<int>(box.y + box.height * 0.5f)) != border);
  // 上边中间（应当有边框）
  ST_CHECK(canvas.pixel_at(static_cast<int>(box.x + box.width * 0.5f),
                           static_cast<int>(box.y) + 1) == border);
}

// ————————————————————————————————————————————————————————————————————————————
// ② 两层投影：预合成贴图 vs 两次 draw_shadow
// ————————————————————————————————————————————————————————————————————————————

/// **核心等价性**：合并贴图与两次 `draw_shadow` 的差**只有 8 位取整噪声**。
///
/// 这条是 `src-over` 结合律的可执行形式：贴图从**全透明**开始合成（存的是阴影
/// 自身的预乘色），所以贴到任何底色上都与"两次依次贴"等价。
///
/// ## 为什么口径是 Δ≤1 而不是"逐像素相等"
///
/// 预乘 8 位缓冲上，`(a over b) over c` 与 `a over (b over c)` **数学上相等**，
/// 但每次合成都做一次 `x/255` 取整；合并方案多了一次中间取整，于是尾差 1/255。
/// 实测：超差像素 100% 满足 Δ≤1，且**没有一处是结构性的**（不是错位、不是漏画）。
/// 把这条口径写下来比笼统说"近似"重要——Δ>1 就说明不是取整、而是真错了。
ST_TEST(layered_shadow_matches_two_draws) {
  const st::ui::Theme theme = st::ui::Theme::light();
  const st::ui::Shadow shadow = st::ui::shadow_md(theme);
  const st::math::Rect box{100.0f, 80.0f, 120.0f, 48.0f};
  constexpr float kRadius = 10.0f;
  const Color background = Color::rgb(0xF7, 0xF8, 0xFA);
  const Color surface = Color::rgb(0xFF, 0xFF, 0xFF);

  Canvas layered = make_canvas();
  layered.draw_shadow_layered(box, kRadius, shadow.color, shadow.blur,
                              st::math::Point{shadow.offset_x, shadow.offset_y}, shadow.color2,
                              shadow.blur2,
                              st::math::Point{shadow.offset2_x, shadow.offset2_y});
  Canvas twice = make_canvas();
  twice.draw_shadow(box, kRadius, shadow.blur2, shadow.color2,
                    st::math::Point{shadow.offset2_x, shadow.offset2_y});
  twice.draw_shadow(box, kRadius, shadow.blur, shadow.color,
                    st::math::Point{shadow.offset_x, shadow.offset_y});

  // 未铺底色时差异来自"多一次取整"——必须全部落在 Δ≤1。
  // ⚠ 若这里出现 Δ 明显大于 1 的差异，说明贴图烘进了底色（那才是最危险的错法）。
  const PixelDiff raw = diff(layered, twice);
  st::log::out("[shadow-diff] 未铺底色：超差 {:.3f}%（Δ≤{}）\n", raw.ratio() * 100.0,
            raw.max_delta);
  ST_CHECK(raw.max_delta <= 1);

  // 铺上不透明底色后（用户看到的画面）：同样只允许取整噪声。
  layered.fill_rect(box, Paint::solid(surface), kRadius);
  twice.fill_rect(box, Paint::solid(surface), kRadius);
  const PixelDiff covered = diff(layered, twice);
  st::log::out("[shadow-diff] 铺底色后：超差 {} px（Δ≤{}）\n", covered.differing, covered.max_delta);
  ST_CHECK(covered.max_delta <= 1);
  (void)background;
}

/// **贴图不许烘底色**（比 Δ≤1 更强的一条）：把同一份阴影贴在**两种颜色截然不同**
/// 的底上，与"两次 `draw_shadow`"在同一底上的结果都必须只差取整噪声。
///
/// 若贴图是从"合成到某个背景上的结果"里抽出来的，深底那一次就会明显偏离
/// （阴影被烘成了"浅底 + 阴影"的固定色）。这条正是为那个错法设的。
///
/// ## 阈值为什么是 2 而不是 1
///
/// 累积误差正比于 **α·(1-α)·底色跨度**：浅底上的阴影 α 很小、底色跨度也小；
/// 而饱和蓝（0x3B82F6）在 R 通道上有 200 级跨度，两次 8 位取整就能到 2/255。
/// 实测 Δ≤2 且**没有任何一处结构差异**；Δ≥3 就说明不是取整了。
/// 先把它量出来再定阈值，比"看着差不多就放过"可靠。
ST_TEST(layered_shadow_is_background_independent) {
  const st::ui::Theme theme = st::ui::Theme::light();
  const st::ui::Shadow shadow = st::ui::shadow_md(theme);
  const st::math::Rect box{100.0f, 80.0f, 120.0f, 48.0f};
  constexpr float kRadius = 10.0f;

  const auto render = [&](Color background, bool merged) {
    Canvas canvas = Canvas::for_logical_size(kWidth, kHeight, 1.0f);
    canvas.clear(background);
    if (merged) {
      canvas.draw_shadow_layered(box, kRadius, shadow.color, shadow.blur,
                                 st::math::Point{shadow.offset_x, shadow.offset_y}, shadow.color2,
                                 shadow.blur2,
                                 st::math::Point{shadow.offset2_x, shadow.offset2_y});
    } else {
      canvas.draw_shadow(box, kRadius, shadow.blur2, shadow.color2,
                         st::math::Point{shadow.offset2_x, shadow.offset2_y});
      canvas.draw_shadow(box, kRadius, shadow.blur, shadow.color,
                         st::math::Point{shadow.offset_x, shadow.offset_y});
    }
    return canvas;
  };

  for (const Color background : {Color::rgb(0xF7, 0xF8, 0xFA), Color::rgb(0x10, 0x14, 0x1B),
                                 Color::rgb(0x3B, 0x82, 0xF6)}) {
    const PixelDiff result = diff(render(background, true), render(background, false));
    st::log::out("[shadow-bg] 底色 #{:02X}{:02X}{:02X}：超差 {} px（Δ≤{}）\n", background.r,
              background.g, background.b, result.differing, result.max_delta);
    ST_CHECK(result.max_delta <= 2);
  }
}

/// 退化为单层：只有关键层时，行为与一次 `draw_shadow` 一致。
ST_TEST(layered_shadow_single_layer_matches_draw) {
  const st::ui::Theme theme = st::ui::Theme::light();
  const st::ui::Shadow shadow = st::ui::shadow_sm(theme);
  const st::math::Rect box{100.0f, 80.0f, 120.0f, 48.0f};
  Canvas single = make_canvas();
  single.draw_shadow_layered(box, 10.0f, shadow.color, shadow.blur,
                             st::math::Point{shadow.offset_x, shadow.offset_y}, Color{0, 0, 0, 0},
                             0.0f, {});
  Canvas reference = make_canvas();
  reference.draw_shadow(box, 10.0f, shadow.blur, shadow.color,
                        st::math::Point{shadow.offset_x, shadow.offset_y});
  const PixelDiff result = diff(single, reference);
  st::log::out("[shadow-single] 单层退化：超差 {} px（Δ≤{}）\n", result.differing, result.max_delta);
  ST_CHECK(result.differing == 0);
}

/// **`covered_region` 的等价性与判别力**。
///
/// `DrawOptions::covered_region` 让后端跳过「随后会被不透明底完全盖住」的阴影像素。
/// 正确性是两个方向的，缺一条就是假护栏（`CONVENTIONS.md` §7.2）：
///
/// 1. **不透明底 + 跳过 → 逐像素相等**（硬保证）。由 `over(B, over(D, U)) == B`
///    （不透明源的 `over` 即完全替换）保证，所以应该是 **Δ=0** 而不是“差不多”。
/// 2. **半透明底 + 跳过 → 必须出现可见差异**。否则说明后端根本没跳（或跳错了），
///    那么 ①里的“相等”就是恒真的——这条反向判据是 ① 成立的前提。
///
/// 两种几何都测：宽卡片（分段划算）与窄卡片（分段不划算，走整行贴）。
ST_TEST(shadow_covered_region_is_exact_and_effective) {
  const st::ui::Theme theme = st::ui::Theme::light();
  const st::ui::Shadow shadow = st::ui::shadow_md(theme);
  constexpr float kRadius = 8.0f;

  // 三个宽度覆盖两种分段档：很窄（左右段都短 → 不该分段）、中等、很宽（该分段）。
  for (const float width : {48.0f, 140.0f, 600.0f}) {
    const st::math::Rect box{120.0f, 100.0f, width, 48.0f};
    const auto render = [&](bool covered, Color background) {
      Canvas canvas = Canvas::for_logical_size(kWidth, kHeight, 1.0f);
      canvas.clear(Color::rgb(0xF0, 0xF0, 0xF4));
      st::raster::DrawOptions options{};
      if (covered) {
        options.covered_region = box;
        options.covered_radius = kRadius;
      }
      canvas.draw_shadow_layered(box, kRadius, shadow.color, shadow.blur,
                                 st::math::Point{shadow.offset_x, shadow.offset_y}, shadow.color2,
                                 shadow.blur2,
                                 st::math::Point{shadow.offset2_x, shadow.offset2_y}, options);
      // 调用方契约的一部分：随后**真的**铺不透明底（背景取 `background`）。
      canvas.fill_rect(box, st::raster::Paint::solid(background), kRadius);
      return canvas;
    };

    // ① 不透明底：跳过与不跳过必须逐像素相等。
    const Color opaque_face = Color::rgb(0xFF, 0xFF, 0xFF);
    const PixelDiff same = diff(render(true, opaque_face), render(false, opaque_face));
    st::log::out("[covered] 宽 {:5.0f}px 不透明底：超差 {} px（要求 0）\n",
              static_cast<double>(width), same.differing);
    ST_CHECK_EQ(same.differing, 0U);

    // ② 半透明底（alpha<255）：底色盖不严，跳过必须能看出来——否则 ① 是恒真的。
    const Color translucent_face{0xFF, 0xFF, 0xFF, 128};
    const PixelDiff visible = diff(render(true, translucent_face), render(false, translucent_face));
    st::log::out("[covered] 宽 {:5.0f}px 半透明底：超差 {} px（要求 > 0）\n",
              static_cast<double>(width), visible.differing);
    ST_CHECK(visible.differing > 0U);
  }
}

/// DPI：`draw_shadow_layered` 与 `draw_shadow` 同样按 `device_scale` 缩放几何。
ST_TEST(layered_shadow_respects_device_scale) {
  const st::ui::Theme theme = st::ui::Theme::light();
  const st::ui::Shadow shadow = st::ui::shadow_md(theme);
  const st::math::Rect box{40.0f, 30.0f, 100.0f, 40.0f};
  Canvas layered = make_canvas(2.0f);
  layered.draw_shadow_layered(box, 8.0f, shadow.color, shadow.blur,
                              st::math::Point{shadow.offset_x, shadow.offset_y}, shadow.color2,
                              shadow.blur2, st::math::Point{shadow.offset2_x, shadow.offset2_y});
  Canvas twice = make_canvas(2.0f);
  twice.draw_shadow(box, 8.0f, shadow.blur2, shadow.color2,
                    st::math::Point{shadow.offset2_x, shadow.offset2_y});
  twice.draw_shadow(box, 8.0f, shadow.blur, shadow.color,
                    st::math::Point{shadow.offset_x, shadow.offset_y});
  layered.fill_rect(box, Paint::solid(Color::rgb(0xFF, 0xFF, 0xFF)), 8.0f);
  twice.fill_rect(box, Paint::solid(Color::rgb(0xFF, 0xFF, 0xFF)), 8.0f);
  const PixelDiff result = diff(layered, twice);
  st::log::out("[shadow-dpi] scale=2 铺底色后：超差 {} px（Δ≤{}）\n", result.differing,
            result.max_delta);
  ST_CHECK(result.max_delta <= 1);   // 同样只允许 8 位取整噪声（见 matches_two_draws）
}

/// 缓存边界：多种几何/颜色交替绘制，缓存上限（48）淘汰后仍然正确。
ST_TEST(layered_shadow_cache_eviction_stays_correct) {
  const st::ui::Theme theme = st::ui::Theme::light();
  const st::ui::Shadow shadow = st::ui::shadow_md(theme);
  // 60 种不同宽度 → 超出 48 的缓存上限，强制淘汰
  for (int index = 0; index < 60; ++index) {
    const st::math::Rect box{20.0f, 20.0f, 60.0f + static_cast<float>(index), 40.0f};
    Canvas layered = make_canvas();
    layered.draw_shadow_layered(box, 8.0f, shadow.color, shadow.blur,
                                st::math::Point{shadow.offset_x, shadow.offset_y}, shadow.color2,
                                shadow.blur2,
                                st::math::Point{shadow.offset2_x, shadow.offset2_y});
    Canvas twice = make_canvas();
    twice.draw_shadow(box, 8.0f, shadow.blur2, shadow.color2,
                      st::math::Point{shadow.offset2_x, shadow.offset2_y});
    twice.draw_shadow(box, 8.0f, shadow.blur, shadow.color,
                      st::math::Point{shadow.offset_x, shadow.offset_y});
    layered.fill_rect(box, Paint::solid(Color::rgb(0xFF, 0xFF, 0xFF)), 8.0f);
    twice.fill_rect(box, Paint::solid(Color::rgb(0xFF, 0xFF, 0xFF)), 8.0f);
    const PixelDiff result = diff(layered, twice);
    // 淘汰前后都必须只差取整噪声——**淘汰若写错（如返回悬垂指针）会直接崩或大面积超差**。
    if (result.max_delta > 1) {
      st::log::out("[shadow-cache] 第 {} 种宽度超差：{} px（Δ≤{}）\n", index, result.differing,
                result.max_delta);
    }
    ST_CHECK(result.max_delta <= 1);
  }
}

// ————————————————————————————————————————————————————————————————————————————
// ③ 性能护栏（归一化，抗机器差异）——守住"别把省下来的又花回去"
// ————————————————————————————————————————————————————————————————————————————

/// 环形填充必须**不慢于**描边（这台机器上实测 1.4~3.3×，这里只守住"不倒退"）。
///
/// ⚠ **必须关掉几何 sprite 缓存来量**。这两条路径画的是同一个圆角矩形轮廓，
/// 而缓存一旦命中就只贴一张预烘坝的图——两者的后价都被抹成同一个数，比较结果变成
/// 调度噪声。本用例要量的是“两种**光栅化方式**本身的成本”，所以两侧都必须走原管线。
/// （同一纪律见 `CONVENTIONS.md` §7.2：“桩把差异抹平了”。）
///
/// ⚠ **单次测量太短会被噪声吞掉**。原来每轮只量一次绘制（~0.03 ms），400 轮共 12 ms——
/// 分片里与其它用例共享进程/CPU 时，偶发一次抢占就能把某侧抬高到翻转结论（实测：
/// 分片 5/16 连跑三次，两次绿一次红；单跑四次全绿）。按本仓既有纪律（“负载必须高于
/// 计时噪声”，见 `raster_bench_test.cpp` 头注释）：**每轮的计时窗口里放多张**、
/// 并把 400 轮取**最小值**（噪声只会抬高耗时）。
ST_TEST(border_ring_is_not_slower_than_stroke) {
  const Color border = Color::rgb(0xD3, 0xDC, 0xE9);
  const st::math::Rect box{60.0f, 40.0f, 140.0f, 48.0f};
  constexpr int kRuns = 400;
  // 每轮画 8 张（横向错开）：单轮窗口 ≈ 0.25 ms，噪声占比从 ~30% 降到 ~5%。
  constexpr int kPerRun = 8;

  const auto measure = [&](bool ring) {
    Canvas canvas = make_canvas();
    canvas.set_geometry_cache_enabled(false);
    double best = 1e9;
    for (int index = 0; index < kRuns; ++index) {
      canvas.clear(Color::rgb(0xF7, 0xF8, 0xFA));
      const auto start = std::chrono::steady_clock::now();
      for (int repeat = 0; repeat < kPerRun; ++repeat) {
        const st::math::Rect shifted = box.offset(static_cast<float>(repeat) * 150.0f, 0.0f);
        if (ring) {
          draw_border_by_ring(canvas, shifted, 12.0f, border, 1.0f);
        } else {
          draw_border_by_stroke(canvas, shifted, 12.0f, border, 1.0f);
        }
      }
      best = std::min(best, std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - start)
                                .count());
    }
    return best / static_cast<double>(kPerRun);
  };
  const double ring_ms = measure(true);
  const double stroke_ms = measure(false);
  st::log::out("[border-cost] 环形 {:.4f} ms · 描边 {:.4f} ms · 提速 {:.2f}×（每轮 {} 张，{} 轮取最小）\n",
            ring_ms, stroke_ms, stroke_ms / std::max(ring_ms, 1e-9), kPerRun, kRuns);
  // 余量给足（本机实测 1.4~3.3×）：只要求“环形严格更快”是稳妥的回归方向。
  ST_CHECK(ring_ms < stroke_ms);
}

/// 两层投影合一必须**不慢于**两次 `draw_shadow`（实测 ~2×）。
ST_TEST(layered_shadow_is_not_slower_than_two_draws) {
  const st::ui::Theme theme = st::ui::Theme::light();
  const st::ui::Shadow shadow = st::ui::shadow_md(theme);
  const st::math::Rect box{100.0f, 80.0f, 140.0f, 48.0f};
  constexpr int kRuns = 200;

  const auto measure = [&](bool merged) {
    Canvas canvas = make_canvas();
    double best = 1e9;
    for (int index = 0; index < kRuns; ++index) {
      canvas.clear(Color::rgb(0xF7, 0xF8, 0xFA));
      const auto start = std::chrono::steady_clock::now();
      if (merged) {
        canvas.draw_shadow_layered(box, 12.0f, shadow.color, shadow.blur,
                                   st::math::Point{shadow.offset_x, shadow.offset_y},
                                   shadow.color2, shadow.blur2,
                                   st::math::Point{shadow.offset2_x, shadow.offset2_y});
      } else {
        canvas.draw_shadow(box, 12.0f, shadow.blur2, shadow.color2,
                           st::math::Point{shadow.offset2_x, shadow.offset2_y});
        canvas.draw_shadow(box, 12.0f, shadow.blur, shadow.color,
                           st::math::Point{shadow.offset_x, shadow.offset_y});
      }
      best = std::min(best, std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - start)
                                .count());
    }
    return best;
  };
  const double merged_ms = measure(true);
  const double twice_ms = measure(false);
  st::log::out("[shadow-cost] 合并 {:.4f} ms · 两次 {:.4f} ms · 提速 {:.2f}×\n", merged_ms, twice_ms,
            twice_ms / std::max(merged_ms, 1e-9));
  ST_CHECK(merged_ms < twice_ms);
}

/// **阴影的“按同 α 游程分组”必须与逐像素混合逐像素相同**。
///
/// `draw_shadow` 的 SrcOver 快路径现在把行内**连续同遮罩值**的像素当作一段：
/// 长段（≥ 8）走 `simd::blend_row`，短段逐像素。这条优化很容易写错游程边界
/// （少一像素 / 多一像素 / 漏掉最后一段），而错误**只在半透明边缘可见**——
/// 边界像素少画一次就是“阴影少一点”，肉眼几乎看不出。
///
/// 参照实现：把同一遮罩用**纯逐像素**方式再合一遍。两者必须 Δ=0。
///
/// ⚠ 为何不复用 `layered_shadow_*` 那几条：它们验的是 `draw_shadow_layered`
/// （走 `covered_region` 的另一条分支），而本优化在 `draw_shadow` 的普通路径上。
/// 实测：把游程起点错写成 `run_end = x`（长度归零、一声不响地不画）时，
/// 那 6 条用例**全部仍然绿**——它们根本盖不到这段代码。
ST_TEST(shadow_run_grouping_matches_per_pixel_blend) {
  // 风参数取真实界面里的量级（模糊半径决定梯度的平缓度，而这直接影响
  // “同 α 游程能有多长”——游程太短的话分组优势也就不存在，但**等价性不受影响**）。
  struct Case {
    const char* name;
    st::math::Rect rect;
    float radius;
    float blur;
    st::math::Color color;
    float opacity;
  };
  const Case cases[] = {
      {"小卡 blur16", st::math::Rect{40.0f, 40.0f, 120.0f, 64.0f}, 8.0f, 16.0f,
       st::math::Color{0, 0, 0, 90}, 1.0f},
      {"中卡 blur24", st::math::Rect{40.0f, 40.0f, 200.0f, 120.0f}, 12.0f, 24.0f,
       st::math::Color{0, 0, 0, 90}, 1.0f},
      {"半透明 opacity 0.35", st::math::Rect{40.0f, 40.0f, 200.0f, 120.0f}, 12.0f, 24.0f,
       st::math::Color{0, 0, 0, 90}, 0.35f},
      {"彩色阴影", st::math::Rect{40.0f, 40.0f, 200.0f, 120.0f}, 12.0f, 20.0f,
       st::math::Color{0x20, 0x60, 0xC0, 120}, 1.0f},
      {"直角 blur8", st::math::Rect{40.0f, 40.0f, 160.0f, 90.0f}, 0.0f, 8.0f,
       st::math::Color{0, 0, 0, 90}, 1.0f},
  };

  for (const Case& item : cases) {
    Canvas grouped = make_canvas();
    grouped.set_shadow_run_grouping_enabled(true);
    grouped.draw_shadow(item.rect, item.radius, item.blur, item.color,
                        st::math::Point{0.0f, 4.0f}, {.opacity = item.opacity});

    // 参照：**同一进程、同一块画布、同一份代码**，只关掉分组开关。
    Canvas reference = make_canvas();
    reference.set_shadow_run_grouping_enabled(false);
    reference.draw_shadow(item.rect, item.radius, item.blur, item.color,
                          st::math::Point{0.0f, 4.0f}, {.opacity = item.opacity});

    const PixelDiff result = diff(grouped, reference);
    st::log::out("[shadow-runs] {}：超差 {} px（Δ≤{}）\n", item.name, result.differing,
              result.max_delta);
    ST_CHECK(result.differing == 0);
  }
}

// ————————————————————————————————————————————————————————————————
// `blur_mask`（三遍盒式模糊）的逐字节等价性
//
// 为何必须有：`box_blur_pass` 为了提速做了三处改写（除法→乘法倒数、去掉
// `std::clamp`、行指针），每一处都可能偏一个方向的 1 级或错位一条线。
// 阴影遮罩的偏差**不会报错、不会崩**，只是“看起来有点不对”（边缘发脏/偏亮），
// 所以必须把「改写后」与「直白的滑动窗口参照实现」逐字节比。
//
// 参照实现就写在用例里（不调生产函数）：用最直白的 clamp + 整除重写一遍
// 同样的 3 遍水平/垂直盒式模糊，输入取带边界特征（边缘全亮、中间空心）的遮罩。
// 边界夹取的口径（超界重复取边缘像素）必须完全一致。
namespace {

/// 参照：直白的滑动窗口盒式模糊（与 `blur_mask` 同口径）。
void reference_box_blur(std::vector<std::uint8_t>& values, int width, int height, int radius,
                        bool horizontal) {
  const int outer = horizontal ? height : width;
  const int inner = horizontal ? width : height;
  std::vector<std::uint32_t> line(static_cast<std::size_t>(inner));
  for (int index = 0; index < outer; ++index) {
    for (int position = 0; position < inner; ++position) {
      const int x = horizontal ? position : index;
      const int y = horizontal ? index : position;
      line[static_cast<std::size_t>(position)] =
          values[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                 static_cast<std::size_t>(x)];
    }
    std::uint32_t sum = 0;
    for (int offset = -radius; offset <= radius; ++offset) {
      sum += line[static_cast<std::size_t>(std::clamp(offset, 0, inner - 1))];
    }
    const auto divisor = static_cast<std::uint32_t>(2 * radius + 1);
    for (int position = 0; position < inner; ++position) {
      const int x = horizontal ? position : index;
      const int y = horizontal ? index : position;
      values[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
             static_cast<std::size_t>(x)] = static_cast<std::uint8_t>(sum / divisor);
      sum -= line[static_cast<std::size_t>(std::clamp(position - radius, 0, inner - 1))];
      sum += line[static_cast<std::size_t>(std::clamp(position + radius + 1, 0, inner - 1))];
    }
  }
}

}  // namespace

ST_TEST(blur_mask_matches_reference_sliding_window) {
  struct Case {
    const char* name;
    int width;
    int height;
    float blur;
  };
  const Case cases[] = {
      {"小卡 blur6", 80, 60, 6.0f},      {"中卡 blur22", 160, 120, 22.0f},
      {"窄条 blur33", 40, 120, 33.0f},   {"极小半径", 30, 30, 1.0f},
      {"大半径（超短边）", 24, 20, 40.0f},
  };
  for (const Case& item : cases) {
    st::raster::Mask mask(item.width, item.height);
    // 边缘全亮 + 中间空心的环状图案：边界夹取与每条带的斜率都会体现出来。
    for (int y = 0; y < item.height; ++y) {
      for (int x = 0; x < item.width; ++x) {
        const bool edge = x < 4 || y < 4 || x >= item.width - 4 || y >= item.height - 4;
        mask.set(x, y, edge ? static_cast<std::uint8_t>(200 + (x * 7 + y * 13) % 56)
                            : static_cast<std::uint8_t>((x + y) % 3 == 0 ? 90 : 0));
      }
    }
    std::vector<std::uint8_t> reference(mask.values().begin(), mask.values().end());
    st::raster::blur_mask(mask, item.blur);

    const int box = static_cast<int>(std::lround(item.blur * 0.5f));
    if (box > 0) {
      for (int pass = 0; pass < 3; ++pass) {
        reference_box_blur(reference, item.width, item.height, box, true);
        reference_box_blur(reference, item.width, item.height, box, false);
      }
    }
    std::size_t differing = 0;
    int worst = 0;
    const auto actual = mask.values();
    for (std::size_t i = 0; i < reference.size(); ++i) {
      if (actual[i] == reference[i]) continue;
      ++differing;
      worst = std::max(worst, std::abs(static_cast<int>(actual[i]) - static_cast<int>(reference[i])));
    }
    st::log::out("[blur-mask] {}：{} 像素不同（最大差 {}）\n", item.name, differing, worst);
    ST_CHECK_EQ(differing, std::size_t{0});
  }
}

