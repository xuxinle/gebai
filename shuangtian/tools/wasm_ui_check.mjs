/// `wasm_ui_abi.wasm` 的 **Node 侧自验**（零依赖；不需要浏览器、不需要 WASI 宿主）。
///
/// 验的是**事件桥**：hover 命中 → 按下 → 释放 → `UiRoot::dispatch(Click)` → `Button::on_click`
/// → 帧像素变化。这条链在 Node 里就全能跑（reactor 模块导出的是纯 C ABI 函数）。
///
/// 用法：node tools/wasm_ui_check.mjs build/dev-wasm/bin/wasm_ui_abi.wasm
///
/// ## 为什么不能只信浏览器截图
///
/// 截图能证"画出来了"，证不了"点击回调真的跑了"（一个从不响应的界面截图一模一样）。
/// `st_ui_clicks()` 是 wasm 侧的回执——它从 0 变 1 才算整条链通。

import { readFileSync } from 'node:fs';

const path = process.argv[2] || 'build/dev-wasm/bin/wasm_ui_abi.wasm';
const bytes = readFileSync(path);
const module = await WebAssembly.compile(bytes);

// 按模块真实的 import 表生成桩（手写固定表会漏，实测踩过 fd_fdstat_get）
const noop = () => 0;
const wasi = {};
for (const entry of WebAssembly.Module.imports(module)) {
  if (entry.kind === 'function') wasi[entry.name] = noop;
}
const instance = await WebAssembly.instantiate(module, { wasi_snapshot_preview1: wasi });
const e = instance.exports;
if (typeof e._initialize === 'function') e._initialize();

const failures = [];
const check = (name, condition, detail = '') => {
  if (condition) {
    console.log(`  PASS ${name} ${detail}`);
  } else {
    failures.push(name);
    console.log(`  FAIL ${name} ${detail}`);
  }
};

const W = 520;
const H = 320;
const ptr = e.st_ui_init(W, H);
check('init_returns_frame', ptr !== 0 && e.st_ui_width() === W && e.st_ui_height() === H,
      `ptr=${ptr} ${e.st_ui_width()}x${e.st_ui_height()}`);

function frame() {
  return new Uint8Array(e.memory.buffer, ptr, W * H * 4);
}
function hashOf(buffer) {
  let hash = 2166136261;
  for (let i = 0; i < buffer.length; i += 7) {
    hash ^= buffer[i];
    hash = Math.imul(hash, 16777619) >>> 0;
  }
  return hash;
}
function hoveredId() {
  const len = e.st_ui_hovered_len();
  if (!len) return '';
  return Buffer.from(e.memory.buffer, e.st_ui_hovered_ptr(), len).toString();
}

const baseHash = hashOf(frame());
check('clicks_starts_at_zero', e.st_ui_clicks() === 0);

// 三个按钮的 y（520x320 下：padding 22 + 标题 ~30 + gap 14 → primary ≈ 115，ghost ≈ 150，danger ≈ 190）
e.st_ui_pointer_move(200, 115);
check('hover_hits_primary', hoveredId() === 'primary', `hovered=${hoveredId()}`);
e.st_ui_pointer_move(200, 150);
check('hover_hits_ghost', hoveredId() === 'ghost', `hovered=${hoveredId()}`);
e.st_ui_pointer_move(200, 190);
check('hover_hits_danger', hoveredId() === 'danger', `hovered=${hoveredId()}`);

// 点击 primary：pointerUp 内部按 Win32 口径补发 Click → Button::on_click
e.st_ui_pointer_move(200, 115);
e.st_ui_pointer_down(200, 115);
e.st_ui_pointer_up(200, 115);
check('click_runs_on_click', e.st_ui_clicks() === 1, `clicks=${e.st_ui_clicks()}`);
check('frame_changed_after_click', hashOf(frame()) !== baseHash);

// 点击按钮外：不应触发
e.st_ui_pointer_move(200, 290);
e.st_ui_pointer_down(200, 290);
e.st_ui_pointer_up(200, 290);
check('click_outside_does_not_fire', e.st_ui_clicks() === 1, `clicks=${e.st_ui_clicks()}`);

// PNG 编码（浏览器胶水的「保存当前帧」走这条）
const pngPtr = e.st_ui_encode_png(6);
const pngLen = e.st_ui_png_len();
const png = new Uint8Array(e.memory.buffer, pngPtr, pngLen);
check('png_signature', png[0] === 0x89 && png[1] === 0x50 && png[2] === 0x4e && png[3] === 0x47,
      `${pngLen} bytes`);

console.log(failures.length === 0 ? `\nwasm_ui_check: ok ${path}` : `\nfailed: ${failures.join(', ')}`);
process.exit(failures.length === 0 ? 0 : 1);
