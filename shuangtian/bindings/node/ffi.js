// 霜天 Node.js 绑定 —— 原生 FFI 声明（koffi）
//
// ## 为什么用 koffi 而不是 N-API
//
//   · koffi 是**预编译**的原生模块（npm install 即用，不需要 node-gyp / Python / MSVC）；
//     N-API 要求调用方有 C++ 工具链——那与本绑定的目标（"让 Node 用上霜天"）冲突。
//   · koffi 支持直接声明 C 函数签名，与本绑定"从 st_c.h 生成"的计划契合。
//
// ## 主循环的关键约束（实测过）
//
// Node 有 libuv 事件循环。如果像 Python 那样写 `while (!quit) tick()`，
// **整个进程会卡死**：所有 setTimeout / Promise / IO 回调都跑不了。
// 所以本绑定提供两种驱动方式：
//   · runBlocking()  —— 纯同步（CI / 无头批处理用，此时不需要 libuv）
//   · runWithTimer() —— 用 setInterval 驱动 tick，让 libuv 继续工作（真应用用这个）
//
// 这是 Python 版没有的问题（Python 的 while 循环本来就不阻塞别的线程），
// 所以**不能照抄 Python 的实现**——这正是"每门语言都要单独验证"的意义。

'use strict';

// 模块级 koffi 引用：出参包装（koffi.as）需要它，而 koffi 在 loadLibrary()
// 里是局部变量。直接 require('koffi') 会在没装时抛出与真实原因无关的错误。
let koffiModule = null;

const path = require('path');
const fs = require('fs');

/** 错误码（数值必须与 st_c.h 一致）。 */
const StError = {
  OK: 0,
  ARG: -1,
  STATE: -2,
  HANDLE: -3,
  DEAD_HANDLE: -4,
  OWNED: -5,
  NOT_FOUND: -6,
  BUFFER: -7,
  JSON: -8,
  INTERNAL: -9,
  UNSUPPORTED: -10,
  BUSY: -11,
};

class StException extends Error {
  constructor(code, message, name) {
    super(`${name}(${code}): ${message}`);
    this.name = 'StException';
    this.code = code;
    this.stName = name;
  }
}

function loadLibrary() {
  let koffi;
  try {
    koffi = require('koffi');
    koffiModule = koffi;
  } catch (e) {
    throw new Error(
      '缺少 koffi。安装：npm install koffi\n' +
      '（koffi 是预编译模块，不需要 node-gyp）'
    );
  }

  const candidates = [];
  for (const env of ['ST_C_LIBRARY', 'SHUANGTIAN_C_LIBRARY']) {
    if (process.env[env]) candidates.push(process.env[env]);
  }
  const names = { win32: 'st_c.dll', darwin: 'libst_c.dylib' };
  const dllName = names[process.platform] || 'libst_c.so';

  candidates.push(path.join(__dirname, dllName));

  // 仓库构建产物（开发期最常用）：bindings/node/ → 仓库根
  const repo = path.resolve(__dirname, '..', '..');
  for (const profile of ['dev', 'release', 'debug', 'quick']) {
    candidates.push(path.join(repo, 'build', profile, 'bin', dllName));
  }

  const tried = [];
  for (const candidate of candidates) {
    tried.push(candidate);
    if (fs.existsSync(candidate)) {
      // 同时把 koffi 模块本身也返回：`koffi.proto` 在**模块**上，
      // 不在 `LibraryHandle` 实例上（踩过这个坑：`lib.proto is not a function`）。
      return { lib: koffi.load(candidate), path: candidate, koffi };
    }
  }
  throw new Error(
    '找不到霜天 C ABI 库（st_c）。\n' +
    '构建：st build st_c --profile=dev\n' +
    '或用环境变量 ST_C_LIBRARY 指定。\n已尝试：\n  ' + tried.join('\n  ')
  );
}

const loaded = loadLibrary();
const lib = loaded.lib;
const koffi = loaded.koffi;
const libraryPath = loaded.path;

/** 把 C 侧函数声明成 JS 函数（koffi 的签名语法与 C 一致）。 */
function bind(name, signature) {
  return lib.func(signature);
}

// ── 回调函数指针类型 ──
//
// koffi 需要先“声明”一个函数类型名，才能在签名里引用它。
// `koffi.proto` 返回一个类型对象，可直接当参数类型用。
//
// ⚠ 返回值是 `const char*`：koffi 会把 JS 返回的 string 转成临时 C 串，
// 并**保证它在本次调用期间有效**——这正好满足 C 侧“用完立即拷贝”的契约，
// 所以我们不需要手动 malloc/free（这是 koffi 相对其它 FFI 的一个实际便利）。
const st_callback_fn = koffi.proto(
  'const char* st_callback_fn(const char* name, const char* argsJson, void* user)',
);

const _c = {
  st_version: bind('st_version', 'const char* st_version()'),
  st_abi_version: bind('st_abi_version', 'int st_abi_version()'),
  // <st-abi:begin> 由 tools/gen_bindings.py --sync 生成，勿手改
  st_last_error: bind('st_last_error', 'const char* st_last_error()'),
  st_app_create: bind('st_app_create', 'void* st_app_create(const char* name, const char* version, const char* options_json)'),
  st_app_start: bind('st_app_start', 'int st_app_start(void* app)'),
  st_app_tick: bind('st_app_tick', 'int st_app_tick(void* app)'),
  st_app_destroy: bind('st_app_destroy', 'void st_app_destroy(void* app)'),
  st_build_xml: bind('st_build_xml', 'void* st_build_xml(void* app, const char* xml_utf8, char* report, int cap)'),
  st_element_create: bind('st_element_create', 'void* st_element_create(void* app, const char* type_name, const char* props_json)'),
  st_element_find: bind('st_element_find', 'void* st_element_find(void* app, const char* selector)'),
  st_set_root: bind('st_set_root', 'int st_set_root(void* app, void* root)'),
  st_element_add_child: bind('st_element_add_child', 'int st_element_add_child(void* parent, void* child)'),
  st_element_release: bind('st_element_release', 'int st_element_release(void* element)'),
  st_version: bind('st_version', 'const char* st_version()'),
  st_abi_version: bind('st_abi_version', 'int st_abi_version()'),
  st_clear_error: bind('st_clear_error', 'void st_clear_error()'),
  st_error_name: bind('st_error_name', 'const char* st_error_name(int code)'),
  st_app_should_quit: bind('st_app_should_quit', 'int st_app_should_quit(void* app)'),
  st_app_request_quit: bind('st_app_request_quit', 'void st_app_request_quit(void* app)'),
  st_app_frames: bind('st_app_frames', 'int st_app_frames(void* app)'),
  st_app_metrics: bind('st_app_metrics', 'int st_app_metrics(void* app, char* out, int cap)'),
  st_app_control_port: bind('st_app_control_port', 'int st_app_control_port(void* app)'),
  st_app_headless: bind('st_app_headless', 'int st_app_headless(void* app)'),
  st_build_xml_file: bind('st_build_xml_file', 'void* st_build_xml_file(void* app, const char* path_utf8, char* report, int cap)'),
  st_element_remove_child: bind('st_element_remove_child', 'int st_element_remove_child(void* parent, void* child)'),
  st_element_get: bind('st_element_get', 'int st_element_get(void* element, char* out, int cap)'),
  st_element_set: bind('st_element_set', 'int st_element_set(void* element, const char* props_json, char* changed, int cap_changed, char* rejected, int cap_rejected)'),
  st_element_invoke: bind('st_element_invoke', 'int st_element_invoke(void* element, const char* action, const char* argument)'),
  st_element_invoke_handled: bind('st_element_invoke_handled', 'int st_element_invoke_handled(void* element, const char* action, const char* argument)'),
  st_element_find_all: bind('st_element_find_all', 'int st_element_find_all(void* app, const char* selector, int cap)'),
  st_element_text: bind('st_element_text', 'int st_element_text(void* element, char* out, int cap)'),
  st_element_property_names: bind('st_element_property_names', 'int st_element_property_names(void* element, char* out, int cap)'),
  st_element_property_schema: bind('st_element_property_schema', 'int st_element_property_schema(void* element, char* out, int cap)'),
  st_element_is_alive: bind('st_element_is_alive', 'int st_element_is_alive(void* element)'),
  st_element_type: bind('st_element_type', 'int st_element_type(void* element, char* out, int cap)'),
  st_element_set_id: bind('st_element_set_id', 'int st_element_set_id(void* element, const char* id_utf8)'),
  st_element_get_id: bind('st_element_get_id', 'int st_element_get_id(void* element, char* out, int cap)'),
  st_component_list: bind('st_component_list', 'int st_component_list(char* out, int cap)'),
  st_component_properties: bind('st_component_properties', 'int st_component_properties(const char* type_name, char* out, int cap)'),
  st_component_schema: bind('st_component_schema', 'int st_component_schema(const char* type_name, char* out, int cap)'),
  st_events_poll: bind('st_events_poll', 'int st_events_poll(void* app, char* out, int cap)'),
  st_events_subscribe: bind('st_events_subscribe', 'int st_events_subscribe(void* app, const char* kinds_json)'),
  st_element_on: bind('st_element_on', 'int st_element_on(void* element, const char* event, const char* handler_id)'),
  st_element_off: bind('st_element_off', 'int st_element_off(void* element, const char* event)'),
  st_theme_get: bind('st_theme_get', 'int st_theme_get(void* app, char* out, int cap)'),
  st_theme_set: bind('st_theme_set', 'int st_theme_set(void* app, const char* patch_json)'),
  st_theme_mode: bind('st_theme_mode', 'int st_theme_mode(void* app, const char* mode)'),
  st_capture: bind('st_capture', 'int st_capture(void* app, const char* args_json, char* out_path, int cap)'),
  st_capture_region: bind('st_capture_region', 'int st_capture_region(void* app, int x, int y, int width, int height, char* out_path, int cap)'),
  st_capture_hash: bind('st_capture_hash', 'int st_capture_hash(void* app, const char* args_json, char* out, int cap)'),
  st_script_eval: bind('st_script_eval', 'int st_script_eval(void* app, const char* code, char* out, int cap)'),
  st_script_call: bind('st_script_call', 'int st_script_call(void* app, const char* function, const char* args_json, char* out, int cap)'),
  st_script_state: bind('st_script_state', 'int st_script_state(void* app, char* out, int cap)'),
  st_script_set_state: bind('st_script_set_state', 'int st_script_set_state(void* app, const char* patch_json)'),
  st_script_pump: bind('st_script_pump', 'int st_script_pump(void* app)'),
  st_app_set_callback: bind('st_app_set_callback', 'int st_app_set_callback(void* app, const char* name, st_callback_fn* fn, void* user)'),
  st_script_expose_supported: bind('st_script_expose_supported', 'int st_script_expose_supported()'),
  st_app_remove_callback: bind('st_app_remove_callback', 'int st_app_remove_callback(void* app, const char* name)'),
  st_app_callbacks_list: bind('st_app_callbacks_list', 'int st_app_callbacks_list(void* app, char* out, int cap)'),
  st_app_in_callback: bind('st_app_in_callback', 'int st_app_in_callback(void* app)'),
  st_canvas_set_commands: bind('st_canvas_set_commands', 'int st_canvas_set_commands(void* canvas, const char* commands_json)'),
  st_canvas_get_commands: bind('st_canvas_get_commands', 'int st_canvas_get_commands(void* canvas, char* out, int cap)'),
  st_canvas_invalidate: bind('st_canvas_invalidate', 'int st_canvas_invalidate(void* canvas)'),
  st_canvas_diagnostics: bind('st_canvas_diagnostics', 'int st_canvas_diagnostics(void* canvas, char* out, int cap)'),
  st_canvas_painted_count: bind('st_canvas_painted_count', 'int st_canvas_painted_count(void* canvas)'),
  st_shortcut_register: bind('st_shortcut_register', 'int st_shortcut_register(void* app, const char* key, int mods, const char* name)'),
  st_shortcut_unregister: bind('st_shortcut_unregister', 'int st_shortcut_unregister(void* app, const char* key, int mods)'),
  st_shortcut_list: bind('st_shortcut_list', 'int st_shortcut_list(void* app, char* out, int cap)'),
  st_shortcut_simulate: bind('st_shortcut_simulate', 'int st_shortcut_simulate(void* app, const char* key, int mods)'),
  st_app_device_scale_x100: bind('st_app_device_scale_x100', 'int st_app_device_scale_x100(void* app)'),
  st_app_set_device_scale_x100: bind('st_app_set_device_scale_x100', 'int st_app_set_device_scale_x100(void* app, int scale)'),
  st_app_buffer_scale_x100: bind('st_app_buffer_scale_x100', 'int st_app_buffer_scale_x100(void* app)'),
  st_app_viewport: bind('st_app_viewport', 'int st_app_viewport(void* app, char* out, int cap)'),
  st_app_work_area: bind('st_app_work_area', 'int st_app_work_area(void* app, char* out, int cap)'),
  st_element_focus: bind('st_element_focus', 'int st_element_focus(void* element)'),
  st_element_is_focused: bind('st_element_is_focused', 'int st_element_is_focused(void* element)'),
  st_element_is_focusable: bind('st_element_is_focusable', 'int st_element_is_focusable(void* element)'),
  st_app_focused_id: bind('st_app_focused_id', 'int st_app_focused_id(void* app, char* out, int cap)'),
  st_app_hit_test: bind('st_app_hit_test', 'int st_app_hit_test(void* app, int x, int y, char* out, int cap)'),
  st_element_bounds: bind('st_element_bounds', 'int st_element_bounds(void* element, char* out, int cap)'),
  st_element_cursor_at: bind('st_element_cursor_at', 'int st_element_cursor_at(void* element, int x, int y, char* out, int cap)'),
  st_element_semantics: bind('st_element_semantics', 'int st_element_semantics(void* element, char* out, int cap)'),
  st_element_set_semantics_text: bind('st_element_set_semantics_text', 'int st_element_set_semantics_text(void* element, const char* text)'),
  st_app_semantics_tree: bind('st_app_semantics_tree', 'int st_app_semantics_tree(void* app, char* out, int cap)'),
  st_webview_supported: bind('st_webview_supported', 'int st_webview_supported(void* app)'),
  st_webview_unsupported_reason: bind('st_webview_unsupported_reason', 'int st_webview_unsupported_reason(void* app, char* out, int cap)'),
  st_webview_create: bind('st_webview_create', 'int st_webview_create(void* app, const char* bounds_json)'),
  st_webview_destroy: bind('st_webview_destroy', 'int st_webview_destroy(void* app)'),
  st_webview_navigate: bind('st_webview_navigate', 'int st_webview_navigate(void* app, const char* url)'),
  st_webview_load_html: bind('st_webview_load_html', 'int st_webview_load_html(void* app, const char* html)'),
  st_webview_execute_script: bind('st_webview_execute_script', 'int st_webview_execute_script(void* app, const char* script)'),
  st_webview_post_message: bind('st_webview_post_message', 'int st_webview_post_message(void* app, const char* text)'),
  st_webview_reload: bind('st_webview_reload', 'int st_webview_reload(void* app)'),
  st_webview_stop: bind('st_webview_stop', 'int st_webview_stop(void* app)'),
  st_webview_go_back: bind('st_webview_go_back', 'int st_webview_go_back(void* app)'),
  st_webview_go_forward: bind('st_webview_go_forward', 'int st_webview_go_forward(void* app)'),
  st_webview_set_zoom: bind('st_webview_set_zoom', 'int st_webview_set_zoom(void* app, int zoom_x100)'),
  st_webview_state: bind('st_webview_state', 'int st_webview_state(void* app, char* out, int cap)'),
  st_window_create: bind('st_window_create', 'int st_window_create(void* app, const char* options_json, char* out, int cap)'),
  st_window_count: bind('st_window_count', 'int st_window_count(void* app)'),
  st_window_list: bind('st_window_list', 'int st_window_list(void* app, char* out, int cap)'),
  st_window_destroy: bind('st_window_destroy', 'int st_window_destroy(void* app, const char* window_id)'),
  st_window_set_root: bind('st_window_set_root', 'int st_window_set_root(void* app, const char* window_id, void* root)'),
  st_window_find: bind('st_window_find', 'int st_window_find(void* app, const char* window_id, const char* selector)'),
  st_window_find_ptr: bind('st_window_find_ptr', 'void* st_window_find_ptr(void* app, const char* window_id, const char* selector)'),
  st_window_build_xml: bind('st_window_build_xml', 'int st_window_build_xml(void* app, const char* window_id, const char* xml, char* report_out, int report_cap)'),
  st_window_show: bind('st_window_show', 'int st_window_show(void* app, const char* window_id)'),
  st_window_hide: bind('st_window_hide', 'int st_window_hide(void* app, const char* window_id)'),
  st_window_set_title: bind('st_window_set_title', 'int st_window_set_title(void* app, const char* window_id, const char* title)'),
  st_window_set_bounds: bind('st_window_set_bounds', 'int st_window_set_bounds(void* app, const char* window_id, int x, int y, int width, int height)'),
  st_window_state: bind('st_window_state', 'int st_window_state(void* app, const char* window_id, char* out, int cap)'),
  st_window_capture: bind('st_window_capture', 'int st_window_capture(void* app, const char* window_id, const char* args_json, char* out, int cap)'),
  st_window_close_requested: bind('st_window_close_requested', 'int st_window_close_requested(void* app, const char* window_id)'),
  st_window_focused: bind('st_window_focused', 'int st_window_focused(void* app, char* out, int cap)'),
// <st-abi:end>



};

// ── 辅助 ──

function lastError() {
  try { return _c.st_last_error() || ''; } catch (e) { return ''; }
}

function errorName(code) {
  try { return _c.st_error_name(code) || ''; } catch (e) { return ''; }
}

function check(code, context) {
  if (code < 0) {
    const message = lastError();
    throw new StException(code, context ? `${context}: ${message}` : message, errorName(code));
  }
  return code;
}

/**
 * 两段式缓冲读取（st_c.h 的契约：返回所需长度）。
 *
 * 为什么用一个够大的固定缓冲而不是先探长度：
 * 每次多一次 C 调用（实测 277ns 量级，对 UI 频率完全无所谓），
 * 而少一层"长度算错"的可能。属性/快照都是小 JSON。
 */
const READ_CAPACITY = 1 << 17;   // 128 KB（仅作两段式第一段的探测上限，不再当最终缓冲）

function makeBuffer(capacity) {
  return Buffer.alloc(capacity);
}

function decodeBuffer(buffer) {
  const end = buffer.indexOf(0);
  return (end >= 0 ? buffer.subarray(0, end) : buffer).toString('utf8');
}

/**
 * 两段式读字符串：先问长度，再按需分配。
 *
 * 为什么不直接用固定 128 KB 缓冲（2026-12-23 实测踩到）：
 * ABI 的 `write_out` 在 cap 不足时写 `out[0]='\0'` 并把**真实所需长度**返回，
 * 而这里的判断是 `code < 0` 才算错 —— 于是超长字符串会**静默读回空串**：
 *
 *     200 KB 文本 -> readback=''，无异常，调用方完全不知道数据没了
 *
 * 「猜一个大缓冲」不是替代方案：猜 128 KB 漏 200 KB，猜 8 MB 每次白分配 8 MB，
 * 且猜错永远是静默的。两段式的代价只是一次额外 FFI 调用（纳秒级）。
 *
 * 若要直接指定容量（调用方已知上限），传第二个参数即可——但仍会校验
 * 长度是否装得下，装不下时抛错而不是静默截断。
 */
function readWith(call, capacity) {
  // ① 只问长度（koffi 侧传 null + 0）
  const needed = call(null, 0);
  if (needed < 0) check(needed, 'read');
  if (needed === 0) return '';

  if (capacity && capacity > needed) {
    // 调用方给了足够大的容量：一次调用搞定
    const exact = makeBuffer(capacity);
    const written = call(exact, exact.length);
    if (written < 0) check(written, 'read');
    return decodeBuffer(exact);
  }

  // ② 开一个必然装得下的缓冲（needed + 1 给 NUL）
  const buffer = makeBuffer(needed + 1);
  const written = call(buffer, buffer.length);
  if (written < 0) check(written, 'read');
  return decodeBuffer(buffer);
}

function abiVersion() { return _c.st_abi_version(); }

function checkAbi() {
  const actual = abiVersion();
  if (Math.floor(actual / 10000) !== 1) {
    throw new StException(
      StError.UNSUPPORTED,
      `ABI 主版本不匹配：Node 绑定要 10000，库是 ${actual}`,
      'abi_mismatch'
    );
  }
}

checkAbi();

/// 出参包装（koffi 要求明确写出指针的解引用宽度，否则报 ambiguous value）。
///
/// 为何需要这个薄封装：`koffi` 在 ffi.js 里是 `loadLibrary()` 的局部变量，
/// 而调用方（shuangtian.js 的 windowFind）也需要用它——直接 `require('koffi')`
/// 会在没装 koffi 时抛出与真实原因无关的错误。
function as(values, type) {
  if (koffiModule === null) throw new StError(StError.INTERNAL, 'koffi 未加载', 'internal');
  return koffiModule.as(values, type);
}

module.exports = {
  as,
  StError,
  StException,
  _c,
  _lib: lib,
  st_callback_fn,
  libraryPath,
  abiVersion,
  checkAbi,
  check,
  lastError,
  errorName,
  readWith,
  makeBuffer,
  decodeBuffer,
  READ_CAPACITY,
};
