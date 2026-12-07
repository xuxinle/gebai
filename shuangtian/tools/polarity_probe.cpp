/// **亮暗极性对被感知笔画粗细的影响**——严格受控的单变量探针。
///
/// ## 为什么必须新建这个探针
///
/// 用真实应用截图（gallery 亮/暗）量“哪个更粗”**不成立**：两边的文本内容、
/// 字号、区域都不同，量出来的差异里混着内容差。先前两次尝试都栽在这上面：
/// 一次拿“背景差值”当墨量（暗底差值天然小，得出“暗色细 3 倍”的荒唐数），
/// 一次在同一区域内比覆盖率（该区域两边内容不同）。
///
/// 本探针只做一件事：**同一串文字、同一字号、同一字重，只翻转前景/背景极性**。
/// 于是任何差异都只能来自渲染管线或混合算术。
///
/// ## 输出
///
/// 两张 PNG（`polarity-light.png` / `polarity-dark.png`）与一份逐行的
/// **覆盖率积分**（沿扫描线求和，等价于“笔画总宽度 × 1px”），以及
/// `50% 覆盖率处的行内游程宽度`——后者才是“看着多粗”的直接几何量。
///
/// 用法：`tools/build_one_probe.sh polarity_probe && build/probe/polarity_probe <outdir>`

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "st/codec/png.hpp"
#include "st/core/log.hpp"
#include "st/math/color.hpp"
#include "st/raster/canvas.hpp"
#include "st/text/text.hpp"

namespace {

using st::math::Color;
using st::math::Point;
using st::raster::Canvas;
using st::text::FontRole;
using st::text::FontStack;
using st::text::TextRenderer;

constexpr int kWidth = 760;
constexpr int kHeight = 220;

/// 展平后的线性亮度（sRGB 传递函数反解）。
[[nodiscard]] auto linear_luma(std::uint8_t r, std::uint8_t g, std::uint8_t b) -> double {
  const auto ch = [](std::uint8_t v) {
    const double s = static_cast<double>(v) / 255.0;
    return s <= 0.04045 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
  };
  return 0.2126 * ch(r) + 0.7152 * ch(g) + 0.0722 * ch(b);
}

struct Polarity {
  const char* name;
  Color background;
  Color foreground;
};

/// 极性对：**同一组 WCAG 对比度**，只是明暗互换。
/// 前景/背景都取中性灰阶，避免色相参与。
constexpr Polarity kLight{ "light", Color{0xF4, 0xF5, 0xF9, 0xFF}, Color{0x14, 0x14, 0x18, 0xFF} };
constexpr Polarity kDark{ "dark", Color{0x0B, 0x0B, 0x0E, 0xFF}, Color{0xF2, 0xF2, 0xF5, 0xFF} };

/// 同一批字符串，含中文密集小字（最脆弱）与拉丁。
constexpr const char* kLines[] = {
    "阴影图空间压缩",
    "字体渲染很清楚",
    "The quick brown fox",
    "0123456789",
};

/// 从一个 RGBA8 位图里量某个文字带：
/// - `ink`：覆盖率沿扫描线求和（= 总笔画宽度，单位 px）
/// - `run50`：50% 覆盖率处的行内游程宽度中位数（= 几何笔画宽度）
struct Measure {
  double ink{0.0};
  double run50{0.0};
  int rows{0};
};

[[nodiscard]] auto measure(const std::vector<std::uint8_t>& rgba, int width, int y0, int y1,
                           double bg_luma, double fg_luma) -> Measure {
  const double span = std::fabs(fg_luma - bg_luma);
  if (span < 1e-6) return {};
  Measure m;
  std::vector<double> runs;
  for (int y = y0; y < y1; ++y) {
    bool any = false;
    int run = 0;
    for (int x = 0; x < width; ++x) {
      const std::size_t i = static_cast<std::size_t>((y * width + x) * 4);
      const double lum = linear_luma(rgba[i], rgba[i + 1], rgba[i + 2]);
      // 覆盖率：从背景朝前景方向归一。
      const double cov = std::clamp((lum - bg_luma) / (fg_luma - bg_luma), 0.0, 1.0);
      m.ink += cov;
      if (cov > 0.02) any = true;
      if (cov >= 0.5) {
        ++run;
      } else if (run > 0) {
        runs.push_back(run);
        run = 0;
      }
    }
    if (run > 0) runs.push_back(run);
    if (any) ++m.rows;
  }
  if (!runs.empty()) {
    std::sort(runs.begin(), runs.end());
    m.run50 = runs[runs.size() / 2];
  }
  return m;
}

}  // namespace

auto main(int argc, char** argv) -> int {
  const std::string out_dir = argc > 1 ? argv[1] : ".";
  const float scale = argc > 2 ? std::stof(argv[2]) : 1.0f;

  auto stack = FontStack::system_default();
  if (!stack) {
    st::log::out("未找到可用字体\n");
    return 1;
  }

  const int width = static_cast<int>(kWidth * scale);
  const int height = static_cast<int>(kHeight * scale);

  st::log::out("极性探针  画布 {}x{} 物理  scale={}\n", width, height, scale);
  st::log::out("{:<6} {:>10} {:>10} {:>8}\n", "极性", "覆盖率积分", "run50(px)", "行数");

  for (const Polarity& p : {kLight, kDark}) {
    Canvas canvas{width, height, scale};
    canvas.clear(p.background);
    TextRenderer renderer{*stack, scale};

    // 每行一个字号：22 / 16 / 14 / 12（12px 中文小字是最脆弱的一组）
    const float sizes[] = {22.0f, 16.0f, 14.0f, 12.0f};
    float top = 18.0f;
    std::vector<int> bands;
    for (std::size_t i = 0; i < std::size(kLines); ++i) {
      (void)renderer.draw(canvas, kLines[i], Point{10.0f, top}, sizes[i], p.foreground,
                          FontRole::Proportional, 0.0f, false);
      bands.push_back(static_cast<int>(top * scale));
      top += sizes[i] * 2.2f;
    }

    const auto rgba = canvas.to_rgba8();
    const std::string path = out_dir + "/polarity-" + p.name + ".png";
    st::codec::PngImage image{};
    image.width = static_cast<std::uint32_t>(width);
    image.height = static_cast<std::uint32_t>(height);
    image.rgba = rgba;
    (void)st::codec::png_write_file(path, image);

    const double bg = linear_luma(p.background.r, p.background.g, p.background.b);
    const double fg = linear_luma(p.foreground.r, p.foreground.g, p.foreground.b);
    const auto m = measure(rgba, width, 0, height, bg, fg);
    st::log::out("{:<6} {:>10.1f} {:>10.2f} {:>8d}   → {}\n", p.name, m.ink, m.run50, m.rows, path);
  }
  return 0;
}
