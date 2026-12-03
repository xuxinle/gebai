/// Skia 覆盖率校正表「按文字色挑桶」的回归护栏（2026-12-03 修）。
///
/// 本文件钉住三件事，每一条都对应一个**已经真实发生过的缺陷**：
///
/// 1. **桶由文字色决定，不由覆盖率决定**。Skia 的语义是
///    `preBlend(rec.getLuminanceColor())`（`SkScalerContext.cpp:173`）→
///    `r_index = SkColorGetR(color) >> lum_shift`（`SkMaskGamma.h:237`）。
///    曾经错误地用覆盖率去选桶（`tables[value >> 5]`）——表本身没错，
///    `skia_lut_golden_values` 一直是绿的，但**用错了表**：
///    边缘随浓淡跨 8 个语义互斥的桶，中间调被抽走、桶边界处 a' 跳 15~19/255。
/// 2. **同字形不同文字色必须是不同位图，且缓存键不同**。位图从此依赖文字色，
///    不进缓存键就是"深色文字的位图被浅色文字拿去用"。
/// 3. **灰度路径只查绿表**（A8 语义），不是三张表各查一次。

#include "st/test/test.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

#include "st/text/skia_glyph.hpp"
#include "st/text/text.hpp"

namespace {

using st::text::FontStack;
using st::text::TextRenderer;
using st::text::skia::MaskGamma;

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

/// 默认参数（gamma=0 即 sRGB、contrast=0.5）下的表组——与线上完全一致。
[[nodiscard]] auto default_tables() -> MaskGamma { return MaskGamma::build(0.5f, 0.0f); }

/// 覆盖率 → 该像素在屏幕上的实际灰度（黑字压白底，单通道）。
/// 只用于把“a' 的跳变”换算成肉眼可读的台阶。
[[nodiscard]] auto screen_gray(std::uint8_t a_prime) -> int {
  return static_cast<int>(std::lround(255.0 - static_cast<double>(a_prime)));
}

}  // namespace

/// ① 桶由**文字色**选：黑字与白字在同一条覆盖率上查到**不同**的表。
///
/// 判据取 a=128（中间调）：黑字桶 0 给 91、白字桶 7 给 188。
/// 这两个数是 Skia 公式的输出，`skia_lut_golden_values` 已钉住 91 来自桶 0，
/// 所以这里只要确认 `preblend()` 真的按颜色换了桶。
ST_TEST(skia_contrast_bucket_selected_by_text_color) {
  const auto mg = default_tables();

  const auto black = mg.preblend(0x000000U);   // 黑字 → 三通道桶 0
  const auto white = mg.preblend(0xFFFFFFU);   // 白字 → 三通道桶 7
  if (!black.applicable() || !white.applicable()) return;

  // 黑字走桶 0（与黄金值同源）
  ST_CHECK_EQ(static_cast<int>(black.r[128]), 91);
  ST_CHECK_EQ(static_cast<int>(black.g[128]), 91);
  // 白字走桶 7：亮字侧对比度衰减、补偿方向相反 ⇒ 明显更高
  ST_CHECK_EQ(static_cast<int>(white.g[128]), 188);

  // 桶 0 与桶 7 在整条曲线上都不是同一个函数：逐级平均差必须很大。
  double sum = 0.0;
  for (int i = 0; i < 256; ++i) {
    sum += std::abs(static_cast<int>(black.g[i]) - static_cast<int>(white.g[i]));
  }
  const double mean_diff = sum / 256.0;
  ST_CHECK(mean_diff > 40.0);
}

/// ② 判断“有没有按覆盖率选桶”——这是修复前那个缺陷的**指纹**。
///
/// 用错的写法（`tables[value >> 5][value]`）有一条可测特征：
/// **8 个桶边界处 a' 突跳**——实测 31→32 跳 2、63→64 跳 6、95→96 跳 15、
/// 127→128 跳 19、159→160 跳 15、191→192 跳 8。
/// 正确写法下同一位置最多只差 1（曲线本身平滑）。
///
/// ⚠ 为什么只盯**桶边界**而不看全表最大级差：sRGB 反解曲线在
/// 242→255 的尾部本来就陡（逐级 +5~+7），拿它当阈值会把正确实现判错。
/// 缺陷位置与曲线陡峭位置必须分开看——这是量尺设计的教训。
ST_TEST(skia_contrast_is_smooth_not_bucketed_by_coverage) {
  const auto mg = default_tables();
  const auto black = mg.preblend(0x000000U);
  if (!black.applicable()) return;

  // ① 桶边界处必须平滑：正确表最多差 1。
  //    用错桶时这里实测跳 6~19/255（整整一个视觉阶梯）。
  int worst_boundary_jump = 0;
  for (int bucket = 1; bucket < 8; ++bucket) {
    const int low = bucket * 32 - 1;   // 0x1F / 0x3F / …
    const int high = bucket * 32;      // 0x20 / 0x40 / …
    worst_boundary_jump =
        std::max(worst_boundary_jump,
                 std::abs(static_cast<int>(black.g[high]) - static_cast<int>(black.g[low])));
  }
  ST_CHECK(worst_boundary_jump <= 1);

  // ② 单调不减：校正后的覆盖率沿边缘不得反向（否则出现“边缘比墨心还亮”）
  for (int i = 1; i < 256; ++i) {
    ST_CHECK(static_cast<int>(black.g[i]) >= static_cast<int>(black.g[i - 1]));
  }
}

/// ③ 文字色必须进字形位图缓存键，且产出**不同**的位图。
///
/// 现象级的理由是主题：同一界面里深色正文与浅色选中文字共存，
/// 若位图不区分颜色，先画的那一份会被后者复用（字重忽轻忽重）。
///
/// ⚠ 两个颜色必须落在**不同亮度桶**（值 >> 5 不同）。曾经的版本用
/// `0x000000` vs `0xFFFFFF`——那是桶 0 vs 桶 7，判别力没问题；
/// 但若随手换成 `0x202020` vs `0x212121`（同桶），这条用例就变成死用例：
/// 同桶本来就会命中缓存，断言永远不会红。
ST_TEST(skia_glyph_bitmap_depends_on_text_color) {
  FontFixture fixture;
  if (!fixture.ok) return;

  TextRenderer renderer(*fixture.stack, 1.0f);
  const auto black = renderer.glyph_bitmap_of(U'W', 15.0f, st::text::FontRole::Proportional, 0,
                                              false, 0x000000U);
  const auto white = renderer.glyph_bitmap_of(U'W', 15.0f, st::text::FontRole::Proportional, 0,
                                              false, 0xFFFFFFU);
  if (black == nullptr || white == nullptr) return;

  // 网格必须一致（颜色只改覆盖率映射，不改几何）
  ST_CHECK_EQ(black->width, white->width);
  ST_CHECK_EQ(black->height, white->height);
  ST_CHECK_EQ(black->offset_x, white->offset_x);
  ST_CHECK_EQ(black->offset_y, white->offset_y);

  // 缓存键必须不同（否则同一份位图会被两种颜色共用）
  ST_CHECK(black->cache_key != white->cache_key);

  // 内容必须不同：白字的覆盖率整体更高（亮字侧的补偿曲线更“抬”）
  ST_CHECK_EQ(black->coverage.size(), white->coverage.size());
  double sum_black = 0.0;
  double sum_white = 0.0;
  float worst = 0.0f;
  for (std::size_t i = 0; i < black->coverage.size(); ++i) {
    sum_black += static_cast<double>(black->coverage[i]);
    sum_white += static_cast<double>(white->coverage[i]);
    worst = std::max(worst, std::abs(black->coverage[i] - white->coverage[i]));
  }
  ST_CHECK(worst > 0.05f);
  // 墨量方向：白字表在中间调给出更大 alpha ⇒ 总墨量更大（不是恰好相等）
  ST_CHECK(sum_white > sum_black * 1.05);
}

/// ④ 灰度（A8）路径只查**绿**表：三通道表不同时，结果必须等于绿表那条。
///
/// 构造一个三通道桶不同的颜色（R 落桶 0、G 落桶 2、B 落桶 7），
/// 再看灰度位图的映射是否只吃 G 的桶。这条防的是“灰度路径顺手改成
/// 三张表各查一次再平均”——那个写法在灰字（三桶相同）下**完全看不出差别**，
/// 只有彩色文字才暴露，属于典型的“测了看不出变化”缺陷。
ST_TEST(skia_gray_path_uses_green_table_only) {
  const auto mg = default_tables();
  const auto preblend = mg.preblend(0x0033FFU);  // R=0(桶0) G=0x33(桶1) B=0xFF(桶7)
  if (!preblend.applicable()) return;

  // 三个桶确实不同——否则本用例没有判别力（如实跳过）
  const bool distinct = (preblend.r[128] != preblend.g[128]) ||
                        (preblend.g[128] != preblend.b[128]);
  if (!distinct) return;

  // 灰度路径应当只取 G：`fir_pixel_to_a8` 的平均值再由绿表映射。
  // 直接验证 MaskGamma::PreBlend::gray() 指向绿表。
  ST_CHECK(preblend.gray() == preblend.g);
  ST_CHECK(preblend.gray() != preblend.r);
}

/// ⑤ 缓存复用：同色取两次必须**同一份**位图（指针相等），不同色必须不同。
///
/// 这条钉的是“缓存键加对了字段”，反向验证：把 luminance_bucket 从键里去掉后，
/// 第一段仍然通过（同色同键），第二段变红（异色被当成同键）。
ST_TEST(skia_glyph_cache_key_separates_text_colors) {
  FontFixture fixture;
  if (!fixture.ok) return;

  TextRenderer renderer(*fixture.stack, 1.0f);
  const auto first = renderer.glyph_bitmap_of(U'H', 16.0f, st::text::FontRole::Proportional, 0,
                                              false, 0x202020U);
  const auto again = renderer.glyph_bitmap_of(U'H', 16.0f, st::text::FontRole::Proportional, 0,
                                              false, 0x202020U);
  const auto lighter = renderer.glyph_bitmap_of(U'H', 16.0f, st::text::FontRole::Proportional, 0,
                                                false, 0xD0D0D0U);
  if (first == nullptr || again == nullptr || lighter == nullptr) return;

  ST_CHECK(first == again);        // 同色同相位 → 缓存命中（同一对象）
  ST_CHECK(first != lighter);      // 异色 → 必须是另一份
  ST_CHECK(first->cache_key != lighter->cache_key);

  // 粒度：桶是 Skia 的缓存粒度，桶内两个颜色应当**共用**位图。
  // `0x20` 与 `0x21` 都落桶 1（`>> 5`），所以拿到的必须是同一份。
  const auto same_bucket = renderer.glyph_bitmap_of(U'H', 16.0f, st::text::FontRole::Proportional,
                                                    0, false, 0x212121U);
  if (same_bucket != nullptr) ST_CHECK(first == same_bucket);
}

/// ⑥ 屏幕灰度台阶：把“中间调被抽走”说成肉眼能对得上的数字。
///
/// 修复前（按覆盖率选桶）黑字白底的渲染灰度在 128→160 处**从 111 跳到 66**，
/// 即覆盖率只多了 12%，像素亮度却掉了 45 —— 这就是“边缘发糊又发胖”的来源。
/// 修复后该段是平缓的（每 32 级覆盖率变化不超过 ~30）。
ST_TEST(skia_edge_ramp_has_no_visual_step) {
  const auto mg = default_tables();
  const auto black = mg.preblend(0x000000U);
  if (!black.applicable()) return;

  const int g128 = screen_gray(black.g[128]);
  const int g160 = screen_gray(black.g[160]);
  const int g192 = screen_gray(black.g[192]);

  // 单调：覆盖率越大越黑
  ST_CHECK(g160 < g128);
  ST_CHECK(g192 < g160);
  // 平缓：相邻档的变化不得出现“半个屏幕亮度”的台阶
  ST_CHECK(std::abs(g160 - g128) < 45);
  ST_CHECK(std::abs(g192 - g160) < 45);
}
