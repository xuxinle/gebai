/// 霜天 wasm 的**浏览器侧 canvas 胶水**（零依赖 ES module）。
///
/// 用法（<script type="module">）：
///   import { loadShuangtian } from './wasm_canvas.js';
///   const st = await loadShuangtian('./wasm_draw_abi.wasm');
///   st.drawTo(document.querySelector('canvas'), 640, 400);
///
/// 它做的事就三件：
///   ① fetch + `WebAssembly.instantiate`（reactor 形态：没有 `_start`，调 `_initialize`）
///   ② 给 WASI 的 10 个 import 一个 no-op 桩（reactor 模块的 `memory` 不需要真文件系统）
///   ③ 把模块返回的 RGBA 指针包成 `ImageData` 塞进 2D canvas
///
/// ## 为什么 WASI import 可以 no-op
///
/// `wasm_draw_abi.wasm` 是 wasi-sdk 编的 reactor 模块：链接器仍会从 libc 带出
/// 少量 WASI 入口（environ_get / clock_time_get / fd_write …），那是「被链接进来」
/// 而不是「我们必须调它」。它引用的 `memory` 是 **wasm 自己导出的**，不是 import。
/// 所以给一组恒返回 0 的桩就行——渲染路径根本没走到它们。
///
/// ## 内存契约（踩了会得到“图花掉”或 RangeError）
///
/// `WebAssembly.Memory` 一旦 `grow`（这里单帧不会，但下一次渲染可能），旧的 `ArrayBuffer`
/// 会 detached。所以每次调用 `st_render_card` 之后**必须重新取** `exports.memory.buffer`，
/// 不能跨调用缓存 view。下面 `drawTo` 每次现取。

export async function loadShuangtian(url) {
  const response = await fetch(url);
  const bytes = await response.arrayBuffer();
  const module = await WebAssembly.compile(bytes);
  const noop = () => 0;
  const wasi = {
    environ_get: noop,
    environ_sizes_get: noop,
    clock_time_get: noop,
    fd_close: noop,
    fd_prestat_get: noop,
    fd_prestat_dir_name: noop,
    fd_seek: noop,
    fd_write: noop,
    poll_oneoff: noop,
    proc_exit: noop,
  };
  const instance = await WebAssembly.instantiate(module, { wasi_snapshot_preview1: wasi });
  const exports = instance.exports;
  if (typeof exports._initialize === 'function') exports._initialize();

  /**
   * 画到 2D canvas（逻辑尺寸 w×h；按 canvas 当前 DPR 渲到物理像素）。
   * 返回 { width, height }（物理像素）。
   */
  function drawTo(canvas, w = 640, h = 400) {
    const dpr = Math.max(1, Math.min(3, globalThis.devicePixelRatio || 1));
    const pw = Math.round(w * dpr);
    const ph = Math.round(h * dpr);
    canvas.width = pw;
    canvas.height = ph;
    const ptr = exports.st_render_card(pw, ph, dpr);
    const fw = exports.st_frame_width();
    const fh = exports.st_frame_height();
    // 现取 memory.buffer：每次调用后重新取（见文件头「内存契约」）
    const pixels = new Uint8Array(exports.memory.buffer, ptr, fw * fh * 4);
    const ctx = canvas.getContext('2d');
    // Canvas 的 ImageData 是**直通 alpha**，与 canvas.to_rgba8() 的输出同口径，
    // 所以不需要预乘转换——这就是把 `st_frame_*` / `st_render_card` 的约定定成
    // straight alpha 的原因（省一次来回换算，也不会在 alpha<255 时丢色）。
    const image = new ImageData(new Uint8ClampedArray(pixels), fw, fh);
    ctx.putImageData(image, 0, 0);
    return { width: fw, height: fh };
  }

  /** 取上一帧的 PNG 字节（Uint8Array；用来下载/送别处）。没有帧则返回 null。 */
  function encodePng(level = 6) {
    const ptr = exports.st_encode_png(level);
    const len = exports.st_png_len();
    if (!ptr || !len) return null;
    return new Uint8Array(exports.memory.buffer, ptr, len).slice();
  }

  return { exports, drawTo, encodePng };
}
