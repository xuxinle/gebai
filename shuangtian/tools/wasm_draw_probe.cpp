/// 霜天 wasm 首个端到端探针：**在 WASI 里用软光栅器画一帧，把 PNG 写到 stdout**。
///
/// 目的（不是"演示"）：把「wasm 能编过」推进到「wasm 能真跑」——
///   - 真跑 `raster::Canvas`（软件光栅器 + 抗锯齿圆角矩形 + 渐变 + 混合）
///   - 真跑 `codec::png_encode`（deflate + CRC）
///   - 真写字节到 stdout（WASI `fd_write`）
/// 判据是 Node 端起 WASI 跑这个模块、收到的字节是真 PNG（解码出 320×200 且像素断言对）。
///
/// 跑法（Node 20+）：
///   node --experimental-wasi-unstable-preview1 tools/wasm_run.mjs \
///        build/dev-wasm/bin/wasm_draw_probe.wasm out.png
/// 或 `st run wasm_draw_probe --toolchain=wasm -- out.png`（见 st.pkg 目标）。
///
/// 这是「霜天支持 wasm」的第一阶段证据：**headless 渲染路径在 wasm 里成立**。
/// 浏览器呈现（canvas + 输入 shim）是下一阶段，不在本探针内。

#include <cstdint>
#include <cstdio>
#include <vector>

#include "st/codec/png.hpp"
#include "st/math/color.hpp"
#include "st/math/geometry.hpp"
#include "st/raster/canvas.hpp"
#include "st/raster/paint.hpp"

namespace {

/// 画一块 320×200 的卡片：圆角底色 + 渐变横幅 + 一个圆点。返回 RGBA8（非预乘）。
auto render_card() -> std::vector<std::uint8_t> {
  constexpr int kWidth = 320;
  constexpr int kHeight = 200;
  st::raster::Canvas canvas(kWidth, kHeight, 1.0f);

  // 底色：深色卡片
  canvas.clear(st::math::Color{24, 26, 31, 255});
  // 圆角卡片面
  canvas.fill_rect(st::math::Rect{16.0f, 16.0f, 288.0f, 168.0f},
                   st::raster::Paint::solid(st::math::Color{41, 46, 56, 255}), 14.0f);
  // 渐变横幅（验证渐变 LUT + 混合）
  auto accent = st::raster::Gradient::linear(
      st::math::Point{32.0f, 40.0f}, st::math::Point{288.0f, 40.0f},
      {{0.0f, st::math::Color{77, 153, 255, 255}},
       {1.0f, st::math::Color{217, 89, 191, 255}}});
  canvas.fill_rect(st::math::Rect{32.0f, 40.0f, 256.0f, 56.0f},
                   st::raster::Paint::with_gradient(accent), 10.0f);
  // 一个圆点（验证圆 + 覆盖率抗锯齿）
  canvas.fill_circle(st::math::Point{256.0f, 148.0f}, 22.0f,
                     st::raster::Paint::solid(st::math::Color{115, 217, 140, 255}));

  return canvas.to_rgba8();
}

}  // namespace

auto main() -> int {
  const std::vector<std::uint8_t> rgba = render_card();
  if (rgba.size() != 320U * 200U * 4U) {
    std::fprintf(stderr, "wasm_draw_probe: 像素缓冲长度不对 (%zu)\n", rgba.size());
    return 2;
  }
  st::codec::PngImage image{};
  image.width = 320;
  image.height = 200;
  image.rgba.assign(rgba.begin(), rgba.end());
  auto encoded = st::codec::png_encode(image, 6);
  if (!encoded) {
    std::fprintf(stderr, "wasm_draw_probe: PNG 编码失败\n");
    return 3;
  }
  // stdout 原始字节（WASI fd_write）；进度消息走 stderr 不混进 PNG。
  const std::size_t written = std::fwrite(encoded->data(), 1, encoded->size(), stdout);
  std::fflush(stdout);
  if (written != encoded->size()) {
    std::fprintf(stderr, "wasm_draw_probe: 写出不完整 (%zu/%zu)\n", written, encoded->size());
    return 4;
  }
  std::fprintf(stderr, "wasm_draw_probe: ok %zu bytes\n", encoded->size());
  return 0;
}
