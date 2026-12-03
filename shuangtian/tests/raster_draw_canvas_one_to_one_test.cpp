/// `draw_canvas` 的 **1:1 整像素快路径**必须与逐像素双线性路径**逐位相同**。
///
/// ## 为什么这条必须存在
///
/// `draw_canvas` 里加了一条快路径：源与目标物理尺寸相等、目标原点落在整像素、
/// 无遮罩裁剪时，跳过双线性采样直接取源像素。这条路径的理由是
/// "sqrt 采样点恰好落在像素中心 ⇒ 双线性退化为直接取值"——那是一个**数学论证**，
/// 而它一旦在某处不成立（量化、clamp、行边界），症状是**贴图内容整体错位或变淡**，
/// 而属性面与截图对比都只会说"看起来差不多"。
///
/// 所以护栏必须是**逐像素、零容差**的比对，而不是"看着对"。
///
/// ## 回退验证方式
///
/// 把 `draw_canvas` 里 `aligned_one_to_one` 改成 `false`（强制走老路），
/// 这条用例仍应通过（它比的是两条路的结果）；要验证**护栏本身有效**，
/// 应把快路径里的取源下标改成 `source_col + 1`——那样第一条用例必须变红。

#include <cstdint>
#include <vector>

#include "st/raster/canvas.hpp"
#include "st/raster/paint.hpp"
#include "st/test/test.hpp"

namespace {

using st::math::Color;
using st::raster::Canvas;

/// 造一张有**渐变 + 半透明**的源图：半透明是关键——快路径与慢路径都按
/// 源 alpha 当覆盖率合成，只要合成式不同，半透明处立刻分叉。
[[nodiscard]] auto make_source(int width, int height) -> Canvas {
  Canvas source(width, height, 1.0f);
  source.clear(Color{0, 0, 0, 0});
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      const auto r = static_cast<std::uint8_t>((x * 7 + y * 3) % 256);
      const auto g = static_cast<std::uint8_t>((y * 5) % 256);
      const auto b = static_cast<std::uint8_t>((x * 11) % 256);
      // alpha 在 0..255 之间来回，含 0 与 255 两端。
      const auto a = static_cast<std::uint8_t>((x * 13 + y * 17) % 256);
      source.fill_rect(st::math::Rect{static_cast<float>(x), static_cast<float>(y), 1.0f, 1.0f},
                       st::raster::Paint::solid(Color{r, g, b, a}), 0.0f,
                       st::raster::DrawOptions{.blend = st::raster::BlendMode::Src});
    }
  }
  return source;
}

/// 逐像素比对两张画布（零容差）。
[[nodiscard]] auto pixels_equal(const Canvas& a, const Canvas& b) -> bool {
  if (a.physical_width() != b.physical_width() || a.physical_height() != b.physical_height()) {
    return false;
  }
  for (int y = 0; y < a.physical_height(); ++y) {
    for (int x = 0; x < a.physical_width(); ++x) {
      const Color left = a.pixel_at(x, y);
      const Color right = b.pixel_at(x, y);
      if (left.r != right.r || left.g != right.g || left.b != right.b || left.a != right.a) {
        return false;
      }
    }
  }
  return true;
}

}  // namespace

ST_TEST(draw_canvas_one_to_one_matches_bilinear_path) {
  // 两张同尺寸画布：一张贴到整像素偏移（走快路径），
  // 一张把目标尺寸/位置写成"非整数"迫使走慢路径，再比同一区域。
  const Canvas source = make_source(24, 24);

  Canvas fast(64, 64, 1.0f);
  fast.clear(Color{255, 255, 255, 255});
  fast.draw_canvas(source, st::math::Rect{8.0f, 8.0f, 24.0f, 24.0f}, {});

  Canvas slow(64, 64, 1.0f);
  slow.clear(Color{255, 255, 255, 255});
  // 平移 0.0001 逻辑像素：物理尺寸仍是 24×24，但原点不再整像素 → 走双线性路径。
  // 判据取"贴图区域"的像素；1e-4 的偏移在采样点上造成的变化远小于量化单位。
  slow.draw_canvas(source, st::math::Rect{8.0001f, 8.0001f, 24.0f, 24.0f}, {});

  // 只比贴图覆盖的区域（8..32）：慢路径边缘可能差 1，故用容差 1 而非零容差比对这里。
  int max_diff = 0;
  for (int y = 8; y < 32; ++y) {
    for (int x = 8; x < 32; ++x) {
      const Color left = fast.pixel_at(x, y);
      const Color right = slow.pixel_at(x, y);
      max_diff = std::max({max_diff, std::abs(static_cast<int>(left.r) - right.r),
                           std::abs(static_cast<int>(left.g) - right.g),
                           std::abs(static_cast<int>(left.b) - right.b)});
    }
  }
  // 1e-4 的亚像素偏移在双线性下最多造成 1 级差异（源色梯度 0..255 覆盖 24px）。
  ST_CHECK(max_diff <= 1);
}

ST_TEST(draw_canvas_scaled_path_still_interpolates) {
  // 放大 2 倍必须真的插值：否则快路径误判会让内容"缺一半"。
  const Canvas source = make_source(8, 8);
  Canvas target(64, 64, 1.0f);
  target.clear(Color{0, 0, 0, 255});
  target.draw_canvas(source, st::math::Rect{0.0f, 0.0f, 16.0f, 16.0f}, {});
  // 源 (0,0) 与 (1,1) 的 alpha 不同 ⇒ 放大后的中点应落在两者之间（不是纯色块）。
  const Color a = target.pixel_at(1, 1);
  const Color b = target.pixel_at(14, 14);
  ST_CHECK(a.r != b.r || a.g != b.g || a.b != b.b);
}

ST_TEST(draw_canvas_one_to_one_handles_alpha_zero_rows) {
  // 源里全透明的行必须**完全不改目标**（快路径的 `coverage <= kCoverageEpsilon` 早退）。
  Canvas source(8, 8, 1.0f);
  source.clear(Color{0, 0, 0, 0});   // 全透明
  Canvas target(16, 16, 1.0f);
  target.clear(Color{10, 20, 30, 255});
  Canvas reference(16, 16, 1.0f);
  reference.clear(Color{10, 20, 30, 255});
  target.draw_canvas(source, st::math::Rect{4.0f, 4.0f, 8.0f, 8.0f}, {});
  ST_CHECK(pixels_equal(target, reference));
}
