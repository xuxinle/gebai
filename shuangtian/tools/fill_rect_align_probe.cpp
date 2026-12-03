/// `Canvas::fill_rect` 的**坐标对齐**代价：为什么"画一条 1px 波浪线"能吃掉 43ms。
///
/// ## 背景（实测驱动）
///
/// `st perf gbcode` 报 `#editor` 每帧自持 28ms，而 `CodeEditor` 的裸量尺
/// （`tools/editor_frame_anatomy_probe.cpp`）在同样规模下只有 3.2ms。
/// 成分消融锁定到**诊断波浪线**：24 条 × 200 字宽 = **+43.3ms/帧**。
///
/// 波浪线的实现（`src/ui/components/code_editor.cpp` 的锯齿循环）每 2px 一段调一次
/// `fill_rect(2×1)`，一条 1600px 宽的诊断就是 800 次调用，24 条 = 19200 次/帧。
///
/// ## 这个探针回答什么
///
/// `Canvas::fill_rect` 有一条只给"整坐标矩形"的快路径（内部变量 `simple`）：
/// `rect` 的 x/y/right/bottom 全为整数时走 `blend_span`，否则**回落完整路径光栅化**
/// （建 Path → flatten → 逐像素覆盖率）。而编辑器里画波浪的坐标是
/// `row_top + height - 2`（行高 17.85 / DPI 1.25 → 恒为小数），于是 19200 次调用
/// **全部**走慢路径。
///
/// 量三组，隔离"调用次数"与"对齐"两个变量：
///
/// | 组 | 形状 | 对齐 | 说明 |
/// |---|---|---|---|
/// | A | 2×1 小数坐标 | ✗ | 波浪线现状 |
/// | B | 2×1 整坐标 | ✓ | 只把坐标取整 |
/// | C | 1×H 整坐标（同面积） | ✓ | 少量大矩形，作"面积相同、调用少"的参照 |
///
/// ## 用法
///
/// ```bash
/// pwsh -File tools/build_ui_probe.ps1 -Name fill_rect_align_probe -Run "20000"
/// ```

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdlib>

#include "st/core/log.hpp"
#include "st/math/color.hpp"
#include "st/math/geometry.hpp"
#include "st/raster/canvas.hpp"

namespace {

using Clock = std::chrono::steady_clock;

auto elapsed_ms(Clock::time_point start) -> double {
  return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

template <class Fn>
[[nodiscard]] auto best_ms(int rounds, Fn&& fn) -> double {
  double best = 1e9;
  for (int round = 0; round < rounds; ++round) {
    const auto start = Clock::now();
    fn();
    best = std::min(best, elapsed_ms(start));
  }
  return best;
}

}  // namespace

auto main(int argc, char** argv) -> int {
  using st::math::Color;
  using st::math::Rect;
  const std::size_t calls = argc > 1 ? static_cast<std::size_t>(std::atoll(argv[1])) : 20000U;

  constexpr int kWidth = 1000;
  constexpr int kHeight = 600;
  st::raster::Canvas canvas = st::raster::Canvas::for_logical_size(kWidth, kHeight, 1.0f);
  const Color ink{0xFF, 0xE0, 0x50, 0x60};
  const Color bg{0xFF, 0x0D, 0x0D, 0x10};

  // 波浪线的真实坐标形态：起点含小数（行高 17.85 × 行号 + 非整 origin_x）
  constexpr float kFracX = 292.4F;
  constexpr float kFracY = 98.5F + 17.85F * 3.0F - 2.0F;

  st::log::out("调用次数={}  画布={}×{}\n", calls, kWidth, kHeight);

  const auto run = [&](bool fractional, float width, float height, const char* what) {
    const double ms = best_ms(8, [&] {
      canvas.clear(bg);
      for (std::size_t index = 0; index < calls; ++index) {
        // 锯齿：x 每段进 2px、y 在相邻两行间交替（与编辑器同形态）
        const float x = (fractional ? kFracX : 292.0F) + static_cast<float>(index % 400U) * 2.0F;
        const float y = (fractional ? kFracY : 98.0F) + static_cast<float>(index % 2U);
        canvas.fill_rect(Rect{x, y, width, height}, st::raster::Paint::solid(ink), 0.0F);
      }
    });
    st::log::out("  {:<34} {:8.3f} ms   ({:7.3f} µs/次)\n", what, ms,
                 ms * 1000.0 / static_cast<double>(calls));
    return ms;
  };

  st::log::out("\n[逐次调用的成本]\n");
  const double frac = run(true, 2.0F, 1.0F, "2×1 小数坐标（波浪线现状）");
  const double aligned = run(false, 2.0F, 1.0F, "2×1 整坐标");
  const double small_frac = run(true, 8.0F, 1.0F, "8×1 小数坐标");
  const double small_aligned = run(false, 8.0F, 1.0F, "8×1 整坐标");
  (void)small_frac;
  (void)small_aligned;

  st::log::out("\n[结论]\n");
  st::log::out("  对齐 vs 不对齐（2×1）：{:.2f}× —— 也就是「取整」本身能拿回的倍数\n",
               frac / std::max(aligned, 1e-6));
  st::log::out("  折算：一条 1600px 宽的诊断波浪 = 800 次 → {:.2f} ms（现状）\n",
               frac * 800.0 / static_cast<double>(calls));
  st::log::out("  24 条 → {:.2f} ms；对齐后 → {:.2f} ms\n",
               frac * 800.0 * 24.0 / static_cast<double>(calls),
               aligned * 800.0 * 24.0 / static_cast<double>(calls));
  return 0;
}
