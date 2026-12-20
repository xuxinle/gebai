/// 文字绘制成本的**归因量尺**：138 次绘制 = 14ms 到底是整形、取位图、还是混合。
///
/// ## 背景（实测驱动）
///
/// `gbcode` 的绘制原语层分解（`ST_PAINT_PROFILE=1`，见 `docs/performance.md`）：
///
/// | 原语 | 调用 | 合计 | 每次 |
/// |---|---|---|---|
/// | `text` | 138 | 14.0 ms | **102 µs** |
///
/// 102 µs/次 对"画一行十几字的等宽代码"是不合理的（同仓的图标描边量级是 15 µs）。
/// 三种可能，必须分开量，否则改哪一处都是猜：
///
/// | 假设 | 判据 |
/// |---|---|
/// | ① 字形位图缓存没命中（每次都重新光栅化轮廓） | 首次 vs 稳态的倍数；`cache_entries()` 增长 |
/// | ② 混合作业本身贵（`blend_coverage_bitmap` 逐像素） | 命中态下的 µs 与覆盖像素数之比 |
/// | ③ 文本整形（逐码点 face 查找 + 字距） | `measure_width` 同串的成本 |
///
/// ## 用法
///
/// ```bash
/// pwsh -File tools/build_ui_probe.ps1 -Name text_draw_anatomy_probe -Run "12 1.25"
/// ```

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <string>
#include <vector>

#include "st/app/text_port_adapter.hpp"
#include "st/core/log.hpp"
#include "st/math/color.hpp"
#include "st/raster/canvas.hpp"
#include "st/text/text.hpp"
#include "st/ui/style/theme.hpp"

namespace {

using Clock = std::chrono::steady_clock;

auto elapsed_us(Clock::time_point start) -> double {
  return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

template <class Fn>
[[nodiscard]] auto best_us(int rounds, Fn&& fn) -> double {
  double best = 1e18;
  for (int round = 0; round < rounds; ++round) {
    const auto start = Clock::now();
    fn();
    best = std::min(best, elapsed_us(start));
  }
  return best;
}

/// gbcode 编辑区的真实行形态（等宽 12pt × 1.15 档 ≈ 13.8px）。
[[nodiscard]] auto code_lines() -> std::vector<std::string> {
  return {
      "  const float width_17 = port.measure_width(slice, 12.0F, FontRole::Monospace);",
      "  if (index_42 > kLimit) { return false; }  // 早退",
      "  canvas.fill_rect(rect, raster::Paint::solid(ink), 0.0F);",
      "  /// @note 文档只述当前能力与限制",
      "  std::string name{\"frame-\";",
      "  const math::Rect physical = math::Rect{rect.x * scale_, rect.y * scale_};",
      "  for (std::size_t index = 0; index < children_.size(); ++index) {",
      "  // 第 1234 行：把测量口径写清楚，否则指标会告诉你「改善了」",
  };
}

}  // namespace

auto main(int argc, char** argv) -> int {
  using st::math::Color;
  const float size = argc > 1 ? std::strtof(argv[1], nullptr) : 12.0F;
  const float scale = argc > 2 ? std::strtof(argv[2], nullptr) : 1.25F;

  auto fonts = st::text::FontStack::system_default();
  if (!fonts.has_value()) {
    st::log::out("SKIP: 无系统字体，量尺不成立\n");
    return 0;
  }
  st::text::TextRenderer renderer{*fonts, scale};
  const st::ui::Theme theme = st::ui::Theme::dark();
  const Color ink = theme.colors().text;
  const Color bg = theme.colors().bg;

  constexpr int kWidth = 984;
  constexpr int kHeight = 590;
  st::raster::Canvas canvas = st::raster::Canvas::for_logical_size(kWidth, kHeight, scale);
  canvas.clear(bg);

  const std::vector<std::string> lines = code_lines();
  // 一"屏" = 33 行（gbcode 实测 visible_lines），反复填满——与真实帧同构。
  constexpr int kRows = 33;
  const auto draw_screen = [&]() {
    for (int row = 0; row < kRows; ++row) {
      const std::string& text = lines[static_cast<std::size_t>(row) % lines.size()];
      (void)renderer.draw(canvas, text, st::math::Point{8.0F, 20.0F + static_cast<float>(row) * 17.85F},
                          size * 1.15F, ink, st::text::FontRole::Monospace);
    }
  };

  st::log::out("字号={}  DPI={}  行数/屏={}  画布={}×{}\n", static_cast<double>(size),
               static_cast<double>(scale), kRows, kWidth, kHeight);

  // ① 首次（冷缓存）：含字形光栅化 + 隐藏的整形开销。
  const auto first_start = Clock::now();
  draw_screen();
  const double first_us = elapsed_us(first_start);
  st::log::out("\n[冷/热对照]\n");
  st::log::out("  首次整屏（含字形光栅化）  {:9.1f} µs   缓存条目 {}\n", first_us,
               renderer.cache_entries());

  // ② 稳态（热缓存）：真实每帧成本。
  const double warm_us = best_us(20, [&] {
    canvas.clear(bg);
    draw_screen();
  });
  st::log::out("  稳态整屏（热缓存）      {:9.1f} µs   ({:.1f} µs/行)   缓存条目 {}\n", warm_us,
               warm_us / kRows, renderer.cache_entries());

  // ③ 只整形不绘制：把同一批串量一遍（`measure_width` 走同一套整形管线）。
  const double measure_us = best_us(20, [&] {
    for (int row = 0; row < kRows; ++row) {
      const std::string& text = lines[static_cast<std::size_t>(row) % lines.size()];
      (void)renderer.measure_width(text, size * 1.15F, st::text::FontRole::Monospace);
    }
  });
  st::log::out("  仅 measure_width 同批  {:9.1f} µs   ({:.1f} µs/行)\n", measure_us,
               measure_us / kRows);

  // ④ 纯混合成本（无整形、无位图生成）：同尺寸的合成覆盖率位图。
  std::vector<float> coverage(static_cast<std::size_t>(400U * 18U), 0.6F);
  const double blend_us = best_us(20, [&] {
    canvas.blend_coverage_bitmap(10, 10, coverage, 400, 18,
                                 st::raster::Paint::solid(ink), 1.0F,
                                 st::raster::BlendMode::SrcOver, 0,
                                 st::raster::CoverageFormat::Grayscale);
  });
  st::log::out("  纯混合 400×18 灰度     {:9.1f} µs   ({:.3f} ns/px)\n", blend_us,
               blend_us * 1000.0 / (400.0 * 18.0));

  st::log::out("\n[判据]\n");
  const double per_draw = warm_us / kRows;
  st::log::out("  每行 %.1f µs = 整形 %.1f µs + 其余（取位图/混合）%.1f µs\n", per_draw,
               measure_us / kRows, per_draw - measure_us / kRows);
  st::log::out("  取位图+混合若只值 {:.1f} µs（400×18 灰度），差额就是**未命中重光栅化**\n",
               blend_us);
  return 0;
}
