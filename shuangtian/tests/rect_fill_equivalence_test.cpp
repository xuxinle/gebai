// `Canvas::fill_rect` 的**解析覆盖率快路**与路径光栅器的逐像素等价性门禁。
//
// ## 守的是什么
//
// `fill_rect` 曾只有一条快路：`rect` 四边全为整数时按整行 `blend_span` 混合。
// 一旦坐标含小数（行高 17.85 × DPI 1.25 下的行顶、诊断波浪线、half-pixel 居中偏移），
// 它就回落给 `fill_path_aa`：建 `Path` → `flatten` → 边表排序 → 4× 子采样求交 →
// `merge_runs`。而一个矩形做完这套之后得到的仍只是「每行一条运行段」。
//
// 实测（`tools/fill_rect_align_probe.cpp`，2×1 同面积、同调用次数）：
// 整坐标 **0.056 µs** / 小数坐标 **3.013 µs**（**54×**）。
// 于是 `CodeEditor` 的诊断波浪线（每 2px 一次 `fill_rect`，24 条 × 800 次 = 19200 次/帧）
// 单这一项吃掉 **+43 ms/帧**（`tools/editor_frame_anatomy_probe.cpp`）。
//
// ## 为什么能"逐位相同"而不是"近似"
//
// 矩形经路径管线后的有效结果可解析推出：两条竖边 → 每行每子采样一个 `[x0,x1)`
// 运行段、权重 ±1/4，`merge_runs` 的按事件扫描把同权重的相邻段合成**一条**
// 权重为 `k/4` 的运行段（`k` = 该行 4 个采样点里落在 `[y0,y1)` 的个数）。
// 新实现直接算同一个 `k` 并交回同一个 `blend_coverage_runs`。
//
// 所以本用例的判据是**像素严格相等**（`max_delta == 0`），不是"容差内"。
// 任何一处偏差都说明两条路的语义分家了——那种偏差在斜边上会被抗锯齿掩盖，
// 在长条/半透明/裁剪边界上才显形，所以下面把这些维度都摆出来。

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <string>
#include <vector>

#include "st/core/log.hpp"
#include "st/core/print.hpp"
#include "st/math/color.hpp"
#include "st/math/path.hpp"
#include "st/raster/canvas.hpp"
#include "st/raster/paint.hpp"
#include "st/raster/surface.hpp"
#include "st/test/test.hpp"

namespace {

using st::math::Color;
using st::math::Rect;
using st::raster::Canvas;
using st::raster::Paint;

inline constexpr int kWidth = 200;
inline constexpr int kHeight = 140;

[[nodiscard]] auto make_canvas(float scale) -> Canvas {
  Canvas canvas = Canvas::for_logical_size(kWidth, kHeight, scale);
  canvas.clear(Color::rgb(0xF7, 0xF8, 0xFA));
  return canvas;
}

/// **强制走路径管线**：同一份几何用 `Path` + `fill_path` 画。
///
/// 为何不用「旧实现」四个字就完事：新代码路径下 `fill_rect` 已经不再回落，
/// 想拿到对照就只能显式构造路径。`fill_path` 收的是**逻辑坐标**（内部按 scale 缩放），
/// 与 `fill_rect` 的入参口径一致。
///
/// ⚠ **必须关掉几何贴图缓存**（否则量的不是路径光栅器）：
/// `fill_path` 先过 `fill_physical_path_with_cache`，而贴图把覆盖率按 8 位量化烘死，
/// 再乘 `opacity` 就是**两次量化**。实测（本文件 `opacity 0.6` 一档）：开缓存时
/// 与解析路径差 418 px（Δ≤1）——那不是两条路语义不同，是同一条路的另一次量化。
/// 本仓对此的既有约定就是“开与不开逐像素相同”（见 `set_geometry_cache_enabled` 的注释）。
void fill_via_path(Canvas& canvas, const Rect& rect, const Paint& paint,
                   const st::raster::DrawOptions& options) {
  st::math::Path path;
  path.add_rect(rect);
  const bool cache_was = canvas.geometry_cache_enabled();
  canvas.set_geometry_cache_enabled(false);
  canvas.fill_path(path, paint, options);
  canvas.set_geometry_cache_enabled(cache_was);
}

struct Diff {
  int differing{0};
  int max_delta{0};
  int pixels{0};
};

[[nodiscard]] auto diff_of(const Canvas& lhs, const Canvas& rhs) -> Diff {
  Diff result{};
  const auto left = lhs.pixels();
  const auto right = rhs.pixels();
  result.pixels = static_cast<int>(left.size());
  for (std::size_t index = 0; index < left.size() && index < right.size(); ++index) {
    const std::uint32_t a = left[index];
    const std::uint32_t b = right[index];
    if (a == b) continue;
    ++result.differing;
    for (unsigned shift = 0; shift < 32; shift += 8) {
      const int ca = static_cast<int>((a >> shift) & 0xFFU);
      const int cb = static_cast<int>((b >> shift) & 0xFFU);
      result.max_delta = std::max(result.max_delta, std::abs(ca - cb));
    }
  }
  return result;
}

struct Case {
  const char* name;
  Rect rect;
  Color ink;
  float opacity;
  float scale;
  bool antialias;
  bool clipped;
};

}  // namespace

/// 主判据：与路径管线**逐像素相同**。
///
/// 覆盖面按「哪一维最容易掩盖偏差」挑：
/// - 小数起点 / 小数尺寸 / 两端都小数（覆盖率分子分别取 1/4、2/4、3/4）；
/// - 高度不足一行（只碰 1~2 行，端点权重量化最敏感）；
/// - 半透明（覆盖率与 alpha 相乘后再量化，误差放大）；
/// - 关闭抗锯齿（走另一条 `tolerance`，且覆盖率应退化为 0/1）；
/// - DPI 1.25/1.5/2（逻辑→物理换算产生非整物理坐标）；
/// - 带裁剪（端点像素的分摊由 `blend_coverage_runs` 按 `clip_rect()` 夹）。
ST_TEST(rect_fill_matches_path_rasterizer) {
  const std::array<Case, 14> cases{{
      {"整坐标", Rect{20.0F, 20.0F, 80.0F, 40.0F}, Color::rgb(0x20, 0x30, 0x40), 1.0F, 1.0F, true, false},
      {"x 小数", Rect{20.4F, 20.0F, 80.0F, 40.0F}, Color::rgb(0x20, 0x30, 0x40), 1.0F, 1.0F, true, false},
      {"y 小数", Rect{20.0F, 20.35F, 80.0F, 40.0F}, Color::rgb(0x20, 0x30, 0x40), 1.0F, 1.0F, true, false},
      {"两端都小数", Rect{20.35F, 20.6F, 80.7F, 40.2F}, Color::rgb(0x20, 0x30, 0x40), 1.0F, 1.0F, true, false},
      {"细条 2x1", Rect{20.35F, 20.6F, 2.0F, 1.0F}, Color::rgb(0xE0, 0x50, 0x60), 1.0F, 1.0F, true, false},
      {"细条 2x1 半透明", Rect{20.35F, 20.6F, 2.0F, 1.0F}, Color{0xE0, 0x50, 0x60, 0x60}, 1.0F, 1.0F, true, false},
      {"高不足一行", Rect{20.0F, 20.6F, 60.0F, 0.4F}, Color::rgb(0x10, 0x80, 0x30), 1.0F, 1.0F, true, false},
      {"半透明大块", Rect{15.25F, 12.75F, 120.0F, 90.0F}, Color{0x30, 0x60, 0x90, 0x80}, 1.0F, 1.0F, true, false},
      {"opacity 0.6", Rect{15.25F, 12.75F, 120.0F, 90.0F}, Color::rgb(0x30, 0x60, 0x90), 0.6F, 1.0F, true, false},
      {"关抗锯齿", Rect{20.4F, 20.35F, 80.0F, 40.0F}, Color::rgb(0x20, 0x30, 0x40), 1.0F, 1.0F, false, false},
      {"DPI 1.25", Rect{20.4F, 20.35F, 80.0F, 40.0F}, Color::rgb(0x20, 0x30, 0x40), 1.0F, 1.25F, true, false},
      {"DPI 1.5", Rect{20.4F, 20.35F, 80.0F, 40.0F}, Color::rgb(0x20, 0x30, 0x40), 1.0F, 1.5F, true, false},
      {"DPI 2", Rect{20.4F, 20.35F, 80.0F, 40.0F}, Color::rgb(0x20, 0x30, 0x40), 1.0F, 2.0F, true, false},
      {"带裁剪", Rect{5.3F, 5.7F, 180.0F, 130.0F}, Color::rgb(0x20, 0x30, 0x40), 1.0F, 1.0F, true, true},
  }};

  for (const auto& item : cases) {
    Canvas fast = make_canvas(item.scale);
    Canvas slow = make_canvas(item.scale);
    st::raster::DrawOptions options{};
    options.opacity = item.opacity;
    options.antialias = item.antialias;
    // 裁剪：一块与矩形**部分**相交的区域，端点分摊才会被 `clip_rect()` 夹到。
    if (item.clipped) {
      fast.push_clip_rect(Rect{30.0F, 30.0F, 100.0F, 70.0F});
      slow.push_clip_rect(Rect{30.0F, 30.0F, 100.0F, 70.0F});
    }
    const Paint paint = Paint::solid(item.ink);
    fast.fill_rect(item.rect, paint, 0.0F, options);
    fill_via_path(slow, item.rect, paint, options);
    const Diff result = diff_of(fast, slow);
    st::log::out("[rect-fill] {:<16} 超差 {} px / {}（Δ≤{}）\n", item.name, result.differing,
                 result.pixels, result.max_delta);
    // 先报具体是哪个 case（ST_CHECK 的文案只有表达式）——差值进日志，值进断言。
    ST_CHECK(result.max_delta == 0);
  }
}

/// **反向判据**：两条路真的不同时才说明上面的相等不是恒真。
///
/// 若把其中一个变量改成路径管线不会有的行为（这里用「宽高互换的矩形」），
/// 两路必须出现差异——否则说明比对函数本身失效了（比较了同一块内存之类）。
ST_TEST(rect_fill_equivalence_check_is_not_vacuous) {
  Canvas lhs = make_canvas(1.0F);
  Canvas rhs = make_canvas(1.0F);
  lhs.fill_rect(Rect{20.4F, 20.35F, 80.0F, 40.0F}, Paint::solid(Color::rgb(0x20, 0x30, 0x40)));
  rhs.fill_rect(Rect{20.4F, 20.35F, 40.0F, 80.0F}, Paint::solid(Color::rgb(0x20, 0x30, 0x40)));
  const Diff result = diff_of(lhs, rhs);
  st::log::out("[rect-fill] 反向判据：超差 {} px（Δ≤{}）\n", result.differing, result.max_delta);
  ST_CHECK(result.differing > 0);
}

/// 快路真的被用上了：小数坐标矩形的耗时应与整坐标同量级，而不是 50 倍。
///
/// 为何用**比值**而不是绝对毫秒：绝对耗时由机器决定（本仓纪律：机器性能不进正确性门禁）。
/// 比值 54× → 目标 < 8×（两条快路仍有「是否走 `blend_span`」的差别，
/// 不该指望 1×；但它必须是同量级，不能再是两代管线的差）。
ST_TEST(rect_fill_fractional_is_not_fifty_times_slower) {
  constexpr int kRounds = 3000;
  const Color ink = Color::rgb(0xE0, 0x50, 0x60);
  Canvas canvas = make_canvas(1.0F);

  const auto measure = [&](const Rect& rect) -> double {
    const auto start = std::chrono::steady_clock::now();
    for (int round = 0; round < kRounds; ++round) {
      canvas.fill_rect(rect, Paint::solid(ink));
    }
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
        .count();
  };
  // 两种都取最小值（噪声只会抬高耗时）：重复 3 轮。
  double aligned = 1e9;
  double fractional = 1e9;
  for (int round = 0; round < 3; ++round) {
    aligned = std::min(aligned, measure(Rect{20.0F, 20.0F, 2.0F, 1.0F}));
    fractional = std::min(fractional, measure(Rect{20.4F, 20.6F, 2.0F, 1.0F}));
  }
  const double ratio = fractional / std::max(aligned, 1e-6);
  st::log::out("[rect-fill] 整坐标 {:.3f} ms / 小数 {:.3f} ms → {:.2f}×\n", aligned, fractional,
               ratio);
  ST_CHECK(ratio < 8.0);
}
