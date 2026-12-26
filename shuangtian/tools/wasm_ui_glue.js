/// 霜天 UI reactor 模块（`wasm_ui_abi.wasm`）的浏览器侧胶水（零依赖 ES module）。
///
/// 与 `wasm_canvas.js` 同一套路（fetch → instantiate → WASI no-op 桩 → 取 RGBA 喂 ImageData），
/// 多了**事件桥**：`pointerMove/Down/Up` 直接把坐标送进 `UiRoot::dispatch`。
///
/// 用法：
///   import { loadUITree } from './wasm_ui_glue.js';
///   const st = await loadUITree('./wasm_ui_abi.wasm');
///   st.init(520, 320);
///   const f = st.framePixels();              // { pixels: Uint8Array, width, height }
///   ctx.putImageData(new ImageData(new Uint8ClampedArray(f.pixels), f.width, f.height), 0, 0);
///   st.pointerMove(x, y); st.pointerDown(x, y); st.pointerUp(x, y);
///
/// ## 内存契约（同 wasm_canvas.js）
///
/// `WebAssembly.Memory` 一旦 grow，旧的 ArrayBuffer 就 detached。所以**每次调用后**
/// 都要重新取 `exports.memory.buffer`，不能跨调用缓存 view。下面的 `framePixels()`
/// 每次现取 + slice（拷贝出自己的一份）。
///
/// ## 为什么 WASI import 可以 no-op
///
/// 同 wasm_canvas.js：reactor 模块从 libc 带出少量 wasi 入口，渲染/事件路径不走它们；
/// `memory` 是模块自己导出的，不是 import。给一组恒返回 0 的桩即可 instantiate。

export async function loadUITree(url) {
  const response = await fetch(url);
  const bytes = await response.arrayBuffer();
  const module = await WebAssembly.compile(bytes);
  const noop = () => 0;
  // 按模块真实的 import 表生成桩：wasm_ui_abi 比 wasm_draw_abi 多一个 `fd_fdstat_get`
  // （libc 被 ui 层拉进来的），手写固定表漏一个就是
  // `LinkError: Import #4 "wasi_snapshot_preview1" "fd_fdstat_get" is not a function`（实测踩过）。
  const wasi = {};
  for (const entry of WebAssembly.Module.imports(module)) {
    if (entry.kind === 'function') wasi[entry.name] = noop;
  }
  const instance = await WebAssembly.instantiate(module, { wasi_snapshot_preview1: wasi });
  const exports = instance.exports;
  if (typeof exports._initialize === 'function') exports._initialize();

  // 模块内「当前帧」地址：init 与每个事件函数都把最新帧的 RGBA 地址返回给我们。
  let lastFramePtr = 0;

  function framePixels() {
    if (!lastFramePtr) return null;
    const width = exports.st_ui_width();
    const height = exports.st_ui_height();
    // 每次调用后重新取 view（见文件头「内存契约」），并 slice 出自己的一份
    const view = new Uint8Array(exports.memory.buffer, lastFramePtr, width * height * 4);
    return { pixels: view.slice(), width, height };
  }

  function init(width, height) {
    lastFramePtr = exports.st_ui_init(width, height);
    return lastFramePtr;
  }
  function pointerMove(x, y) {
    lastFramePtr = exports.st_ui_pointer_move(x, y);
    return lastFramePtr;
  }
  function pointerDown(x, y) {
    lastFramePtr = exports.st_ui_pointer_down(x, y);
    return lastFramePtr;
  }
  function pointerUp(x, y) {
    lastFramePtr = exports.st_ui_pointer_up(x, y);
    return lastFramePtr;
  }
  function encodePng(level = 6) {
    const ptr = exports.st_ui_encode_png(level);
    const len = exports.st_ui_png_len();
    if (!ptr || !len) return null;
    return new Uint8Array(exports.memory.buffer, ptr, len).slice();
  }
  /** 当前 hover 命中的元素 id（`st_ui_hovered` 导出的一组 ptr/len 函数）。 */
  function hovered() {
    const ptr = exports.st_ui_hovered_ptr();
    const len = exports.st_ui_hovered_len();
    if (!ptr || !len) return '';
    return new TextDecoder().decode(new Uint8Array(exports.memory.buffer, ptr, len));
  }

  return {
    exports,
    init,
    pointerMove,
    pointerDown,
    pointerUp,
    framePixels,
    encodePng,
    clicks: () => exports.st_ui_clicks(),
    hovered,
  };
}
