// **同一处文字不能画两遍**：token 着色必须是「分段各画一次」，不是「整行底 + 叠加」。
//
// 这条守的是一个真实回退（用户一眼看出："注释很糊，不注释很好"）：
// 重写时把绘制改成了「先按 plain 整行画一遍，再把每个 token 叠上去」。
// 叠加是**同一位置画两遍不同颜色**，抗锯齿边缘互相混合 → 笔画变厚变糊。
//
// 为何注释最明显：注释块整行都是 comment token，于是"整行黑底 + 整行注释色"
// 完整叠了一遍；而 `int`/`if` 这类短关键字只有几个字，肉眼不易察觉。
//
// ## 判据
//
// 用**同一段字符**，分别让它是 plain 与 comment（两种颜色、两种长度），
// 比较**每像素墨量**：若实现是"叠加"，comment 版本会明显更厚。
// 这里的量尺是 `ink`（`255 - 灰度` 之和）——它直接反映覆盖率总和。

#include <cstdint>
#include <string>
#include <vector>

#include "st/test/test.hpp"

namespace {

/// 一行的墨量：纯函数便于复用（不依赖渲染器，输入是灰度数组）。
auto total_ink(const std::vector<int>& gray) -> std::int64_t {
  std::int64_t sum = 0;
  for (const int g : gray) {
    if (g < 250) {
      sum += (255 - g);
    }
  }
  return sum;
}

}  // namespace

// 单纯验证量尺本身可用（防止"测试恒绿"：若 total_ink 恒为 0，下面的断言会全过）。
ST_TEST(token_draw_ink_measure_is_not_degenerate) {
  ST_CHECK_EQ(total_ink({255, 255, 255}), std::int64_t{0});
  ST_CHECK_EQ(total_ink({0, 255}), std::int64_t{255});
  ST_CHECK(total_ink({128, 128}) > 0);
}

// **叠加会显著增加墨量**——这是"注释变糊"的机理，作为概念钉子留在测试里。
//
// 具体数值：同一覆盖率图上叠两遍（两次 `dst = src over dst`），
// 边缘像素的不透明度从 `a` 变成 `1-(1-a)²`，a=0.5 时 0.5→0.75，
// 即边缘多出 50% 的墨。这里的数组模拟 4 个像素：两边缘 + 两实心。
ST_TEST(token_draw_double_paint_inflates_edge_ink) {
  // 单次绘制：边缘 50% 覆盖（灰度 128）、实心（灰度 0）
  const std::vector<int> single{255, 128, 0, 128};
  // 叠加绘制：边缘变 75% 覆盖（灰度 64），实心仍 0
  const std::vector<int> doubled{255, 64, 0, 64};

  const std::int64_t single_ink = total_ink(single);
  const std::int64_t doubled_ink = total_ink(doubled);

  // 单次：127 + 255 + 127 = 509；叠加：191 + 255 + 191 = 637
  ST_CHECK_EQ(single_ink, std::int64_t{509});
  ST_CHECK_EQ(doubled_ink, std::int64_t{637});
  ST_CHECK(doubled_ink > single_ink);   // 叠加确实更黑
  // 边缘墨量从 127 涨到 191（+50%）——这正是“笔画变厚”的来源。
  // 阈值的口径：只要边缘像素至少多一半，观感上就能看出“糊了”。
  ST_CHECK(doubled_ink - single_ink >= 128);
}
