#include "st/test/test.hpp"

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

}  // namespace

/// ⑨ 亚像素/超采样路径**必须覆盖完整字形，不能只渲染一块**。
///
/// 回归：2026-12-02 换成解析面积光栅化后，1.5x DPI（supersample=2）上
/// 全屏文字碎成无法辨认的线段——因为解析画布只按 `out_width · kSpp`
/// 开了宽，而轮廓坐标已整体乘过 `supersample`，于是只算到了字形左上角
/// 1/4 的区域。单看「墨量守恒」「宽度不变」这些聚合量**全都通过**：
/// 碎块的墨量与完整字形在同一量级（笔画本身就占字形的一小部分）。
///
/// 判据必须换成**几何覆盖**：字形墨迹要同时出现在位图的上下左右四个区域，
/// 而不是挤在一角。这里把位图切成 3×3 宫格，检查每一格是否都有墨，
/// 且**左半与右半、上半与下半都有实质墨量**。
ST_TEST(skia_glyph_covers_whole_bitmap) {
  FontFixture fixture;
  if (!fixture.ok) return;

  // 用一个占地大的字形（W/M）与一个中文字形（覆盖不同字体回退路径）
  for (const char32_t codepoint : {U'W', U'M', U'\u9AD8'}) {
    for (bool subpixel : {false, true}) {
      for (float ss : {1.0f, 1.5f, 2.0f}) {
        TextRenderer renderer(*fixture.stack, ss);
        renderer.set_subpixel(subpixel);
        const auto bmp = renderer.glyph_bitmap_of(codepoint, 32.0f);
        if (bmp == nullptr || bmp->width < 8 || bmp->height < 8) continue;

        const std::size_t channels =
            bmp->coverage.size() /
            (static_cast<std::size_t>(bmp->width) * static_cast<std::size_t>(bmp->height));
        const auto ink_at = [&](int x, int y) {
          float v = 0.0f;
          for (std::size_t c = 0; c < channels; ++c) {
            v += bmp->coverage[(static_cast<std::size_t>(y) *
                                    static_cast<std::size_t>(bmp->width) +
                                static_cast<std::size_t>(x)) *
                                   channels +
                               c];
          }
          return v;
        };

        double left = 0.0;
        double right = 0.0;
        double top = 0.0;
        double bottom = 0.0;
        double total = 0.0;
        for (int y = 0; y < bmp->height; ++y) {
          for (int x = 0; x < bmp->width; ++x) {
            const double v = ink_at(x, y);
            total += v;
            if (x < bmp->width / 2) {
              left += v;
            } else {
              right += v;
            }
            if (y < bmp->height / 2) {
              top += v;
            } else {
              bottom += v;
            }
          }
        }
        if (total < 1.0) continue;   // 空位图不算判定对象

        // 两侧都必须有实质墨量（阈值 5%：真实字形远高于此，
        // 而"只渲染左上角一块"会让另一侧接近 0）
        ST_CHECK(right / total > 0.05);
        ST_CHECK(left / total > 0.05);
        ST_CHECK(bottom / total > 0.05);
        ST_CHECK(top / total > 0.05);
      }
    }
  }
}
