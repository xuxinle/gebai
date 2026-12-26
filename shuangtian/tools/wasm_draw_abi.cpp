/// 霜天 wasm **浏览器可加载形态**（reactor 模块）的 C ABI 导出层。
///
/// ## 两种 wasm 形态（刻意并存，各管一段）
///
/// | 形态 | 链接期 | 入口 | 谁在用 |
/// |---|---|---|---|
/// | **WASI command** | (默认) | 导出 `_start` | `tools/wasm_draw_probe.cpp`：`node` 用 `wasi.start()` 跑，往 stdout 写 PNG |
/// | **reactor**（本文件） | `-mexec-model=reactor` | 无 `_start`，导出 C ABI 函数 | 浏览器 `<script>`：`WebAssembly.instantiate` 后直接 `exports.st_render_card(...)` |
///
/// 浏览器那边不能走 `_start`（WASI needs a host loop；浏览器里没有），
/// 所以（实测，2026-12-26）把模块做成 reactor：零 `_start`、导出就是我们写的那几个函数，
/// `memory` 也在导出表里 → JS 直接读 RGBA 像素喂 `ImageData`。
///
/// ## 接口（全部 C ABI，`extern "C"` + 显式 `export_name`）
///
/// ```
/// st_render_card(width, height, scale) -> ptr   // 画一帧；返回 RGBA8 直通 alpha 缓冲的模块内地址
/// st_frame_width()  -> int                       // 上一次渲染的宽（像素）
/// st_frame_height() -> int
/// st_encode_png(level) -> ptr                    // 把上一步的帧编成 PNG；返回模块内地址（随后 st_png_len() 取长度）
/// st_png_len() -> int
/// ```
///
/// ## 为何是「模块内静态缓冲 + 返回指针」而不是导出内存分配器
///
/// 这是最小 ABI：JS 侧只要 `new Uint8Array(memory.buffer, ptr, len)` 就能读（拷贝出
/// 自己的数组即可，之后模块内存再增长也不影响那份拷贝）。
/// 要不要 `st_alloc/st_free` 是另一条路——留着不做，别为“看起来通用”加没用的面。
///
/// ## 内存可见性约束（JS 侧必须遵守）
///
/// `WebAssembly.Memory` 增长（`memory.grow`）会让旧的 `ArrayBuffer` 失效 →
/// 所以 JS 每次调用后都要**重新取** `exports.memory.buffer`，不能跨调用缓存 view。
/// 本文件本身就是每次重新 make 缓冲（`std::vector` 局部 → 存活到下次调用；返回的指针
/// 只在下一次 `st_render_card` 之前有效——文档与 JS 胶水都按这个契约写）。

#include <cstdint>
#include <cstring>
#include <vector>

#include "st/codec/png.hpp"
#include "st/math/color.hpp"
#include "st/math/geometry.hpp"
#include "st/raster/canvas.hpp"
#include "st/raster/paint.hpp"

namespace {

/// 上一帧 / 上一份 PNG。**模块内静态**（reactor 模块没有 main，无处传状态）——
/// 与 WASI command 形态里的「局部 vector」不同：这里要跨导出函数调用持有。
/// 同线程单实例使用（wasm 单线程），不需要锁。
struct FrameState {
  int width{0};
  int height{0};
  std::vector<std::uint8_t> rgba{};
  std::vector<std::uint8_t> png{};
};

FrameState& state() {
  // L8 豁免理由：reactor wasm 模块没有 main/调用方上下文可传状态（C ABI 只有裸参数），
  // 导出函数之间要共享「上一帧」只能靠模块内静态。wasm 单线程，不构成竞争。
  static FrameState instance;  // lint-allow: L8 reactor 模块无上下文可传，导出函数间共享帧状态
  return instance;
}

}  // namespace

extern "C" {

/// 画一帧卡片，返回 RGBA8（直通 alpha）缓冲的模块内地址。
///
/// 参数是**逻辑尺寸** + DPI：物理缓冲 = round(逻辑 × scale)（与 `Canvas::for_logical_size`
/// 同一口径）。这样 JS 侧只需把 canvas 的逻辑尺寸与 `devicePixelRatio` 直接传进来，
/// 不必自己算物理像素再反推逻辑（反推会在奇数尺寸上差 1 像素）。
__attribute__((export_name("st_render_card"))) std::uint32_t st_render_card(int logical_width,
                                                                           int logical_height,
                                                                           float scale) {
  const int w = logical_width > 0 ? logical_width : 320;
  const int h = logical_height > 0 ? logical_height : 200;
  const float s = scale > 0.0f ? scale : 1.0f;
  st::raster::Canvas canvas = st::raster::Canvas::for_logical_size(w, h, s);

  const float lw = static_cast<float>(w);
  const float lh = static_cast<float>(h);
  canvas.clear(st::math::Color{24, 26, 31, 255});
  // 圆角卡片面（按逻辑尺寸撑满，留 8% 边距）
  const float pad = 0.06f * lw;
  canvas.fill_rect(st::math::Rect{pad, pad, lw - 2.0f * pad, lh - 2.0f * pad},
                   st::raster::Paint::solid(st::math::Color{41, 46, 56, 255}), 0.07f * lh);
  // 渐变横幅
  const float banner_x = 2.0f * pad;
  const float banner_w = lw - 4.0f * pad;
  const float banner_y = 2.4f * pad;
  const float banner_h = 0.28f * lh;
  auto accent = st::raster::Gradient::linear(
      st::math::Point{banner_x, banner_y}, st::math::Point{banner_x + banner_w, banner_y},
      {{0.0f, st::math::Color{77, 153, 255, 255}}, {1.0f, st::math::Color{217, 89, 191, 255}}});
  canvas.fill_rect(st::math::Rect{banner_x, banner_y, banner_w, banner_h},
                   st::raster::Paint::with_gradient(accent), 0.05f * lh);
  // 圆点
  canvas.fill_circle(st::math::Point{lw - 0.2f * lw, lh - 0.26f * lh}, 0.11f * lh,
                     st::raster::Paint::solid(st::math::Color{115, 217, 140, 255}));

  FrameState& st = state();
  st.width = canvas.physical_width();
  st.height = canvas.physical_height();
  st.rgba = canvas.to_rgba8();
  st.png.clear();
  // C ABI 契约：导出函数只能返回整数/指针的数值形态（JS 侧只能收 i32）；
  // 把模块内地址转成 u32 是 C ABI 边界的受控破例（与平台层同一姿态）。
  return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(st.rgba.data()));  // lint-allow: L6 wasm C ABI 导出返回模块内地址（只能给 i32）
}

__attribute__((export_name("st_frame_width"))) int st_frame_width() { return state().width; }
__attribute__((export_name("st_frame_height"))) int st_frame_height() { return state().height; }

/// 把上一帧编成 PNG（`level` 是 deflate 档位 0~9；<=0 用 6），返回地址。
__attribute__((export_name("st_encode_png"))) std::uint32_t st_encode_png(int level) {
  FrameState& st = state();
  if (st.rgba.empty() || st.width <= 0 || st.height <= 0) return 0;
  st::codec::PngImage image{};
  image.width = st.width;
  image.height = st.height;
  image.rgba = st.rgba;
  const int use_level = level > 0 && level <= 9 ? level : 6;
  auto encoded = st::codec::png_encode(image, use_level);
  if (!encoded) {
    st.png.clear();
    return 0;
  }
  st.png = std::move(*encoded);
  return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(st.png.data()));  // lint-allow: L6 wasm C ABI 导出返回模块内地址（只能给 i32）
}

__attribute__((export_name("st_png_len"))) std::uint32_t st_png_len() {
  return static_cast<std::uint32_t>(state().png.size());
}

}  // extern "C"
