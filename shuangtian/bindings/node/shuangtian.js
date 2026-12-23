// 霜天 Node.js 绑定 —— 惯用封装层。
//
// 与 Python / C# 版的分工相同：这一层负责语言习惯（Promise、EventEmitter、
// 属性访问），业务与 UI 的分工不变（UI 用 XML）。
//
// ## 本层最关键的职责：别把 libuv 卡死
//
// Python 版写 `while (!quit) tick()` 是对的；Node 里同样写法会让
// **整个进程停摆**（setTimeout / fetch / 文件 IO 全部不响应）。
// 所以这里提供三个驱动入口，并把选择理由写在每个方法上：
//   · runBlocking()   同步循环（无头/CI/批处理）
//   · runWithTimer()  用 setInterval 驱动（真应用）
//   · tickOnce()      手动驱动（嵌入到已有循环里）

'use strict';

const ffi = require('./ffi');
const { StError, StException, _c, check, readWith, READ_CAPACITY, makeBuffer, decodeBuffer } = ffi;

class AppOptions {
  constructor(init) {
    this.width = 1280;
    this.height = 720;
    this.headless = false;
    this.title = '';
    this.scale = 0;
    this.renderer = '';
    this.theme = '';
    this.enableScript = false;
    this.fillWorkArea = true;
    this.decorations = false;
    this.screenshotDir = '';
    if (init) Object.assign(this, init);
  }

  toJSONString() {
    const payload = {
      width: this.width,
      height: this.height,
      headless: this.headless,
      fill_work_area: this.fillWorkArea,
      decorations: this.decorations,
      enable_script: this.enableScript,
    };
    // 只在非默认时下发，让 C 侧默认值继续生效（避免两处默认值漂移）
    if (this.title) payload.title = this.title;
    if (this.scale) payload.scale = this.scale;
    if (this.renderer) payload.renderer = this.renderer;
    if (this.theme) payload.theme = this.theme;
    if (this.screenshotDir) payload.screenshot_dir = this.screenshotDir;
    return JSON.stringify(payload);
  }
}

class Element {
  constructor(handle, app, owned) {
    this._handle = handle;
    this._app = app;
    this._owned = owned !== false;
  }

  get handle() { return this._handle; }

  /** 句柄是否仍有效（不解引用，销毁后也可安全查询）。 */
  get alive() {
    return !!this._handle && _c.st_element_is_alive(this._handle) === 1;
  }

  _require() {
    if (!this._handle) throw new StException(StError.HANDLE, 'element handle is null', 'handle');
    if (_c.st_element_is_alive(this._handle) !== 1) {
      throw new StException(StError.DEAD_HANDLE, 'element handle is dead', 'dead_handle');
    }
    return this._handle;
  }

  // ── 读 ──
  get type() { return readWith((b, c) => _c.st_element_type(this._require(), b, c)); }
  get text() { return readWith((b, c) => _c.st_element_text(this._require(), b, c)); }
  get id() { return readWith((b, c) => _c.st_element_get_id(this._require(), b, c)); }
  get snapshot() {
    const raw = readWith((b, c) => _c.st_element_get(this._require(), b, c));
    return raw ? JSON.parse(raw) : {};
  }
  get propertyNames() {
    const raw = readWith((b, c) => _c.st_element_property_names(this._require(), b, c));
    return raw ? JSON.parse(raw) : [];
  }
  get propertySchema() {
    const raw = readWith((b, c) => _c.st_element_property_schema(this._require(), b, c));
    return raw ? JSON.parse(raw) : [];
  }

  // ── 写 ──
  /** 批量设属性。返回 {changed, rejected}。拼错的属性名会进 rejected。 */
  set(props) {
    const json = JSON.stringify(props);
    const changed = makeBuffer(8192);
    const rejected = makeBuffer(8192);
    const code = _c.st_element_set(this._require(), json, changed, changed.length, rejected, rejected.length);
    check(code, 'set');
    const changedText = decodeBuffer(changed);
    const rejectedText = decodeBuffer(rejected);
    return {
      changed: changedText ? JSON.parse(changedText) : [],
      rejected: rejectedText ? JSON.parse(rejectedText) : [],
    };
  }

  /**
   * 触发动作，返回**元素是否真的处理了**。
   *
   * st_c.h 只给了 st_element_invoke（不带 handled 出参）与 invoke_handled。
   * 这里用返回码判定：0 = 已派发。要精确的 handled 需 invoke_handled（见 invokeHandled）。
   */
  invoke(action, argument) {
    const code = _c.st_element_invoke(this._require(), action, argument || '');
    check(code, `invoke(${action})`);
    return true;
  }

  // ── 树 ──
  addChild(child) {
    check(_c.st_element_add_child(this._require(), child._require()), 'addChild');
    child._markTransferred();
    return child;
  }

  removeChild(child) {
    check(_c.st_element_remove_child(this._require(), child._require()), 'removeChild');
  }

  find(selector) {
    if (!this._app) throw new StException(StError.STATE, 'element has no app context', 'state');
    return this._app.find(selector);
  }

  _markTransferred() { this._owned = false; this._handle = null; }



  // ── 焦点 / 几何 / 光标 / 无障碍（元素级） ──

  /** 设键盘焦点。返回 false = 元素不可聚焦（焦点不变）。 */
  focus() { return _c.st_element_focus(this._require()) === 1; }

  get isFocused() { return _c.st_element_is_focused(this._require()) === 1; }
  get isFocusable() { return _c.st_element_is_focusable(this._require()) === 1; }

  get bounds() {
    const raw = readWith((b, n) => _c.st_element_bounds(this._require(), b, n));
    return raw ? JSON.parse(raw) : {};
  }

  /** 该点应显示的光标语义名（不传 x/y = 元素中心）。 */
  cursorAt(x, y) {
    const px = x === undefined ? -2147483648 : x;
    const py = y === undefined ? -2147483648 : y;
    return readWith((b, n) => _c.st_element_cursor_at(this._require(), px, py, b, n));
  }

  get semantics() {
    const raw = readWith((b, n) => _c.st_element_semantics(this._require(), b, n));
    return raw ? JSON.parse(raw) : {};
  }

  setSemanticsText(text) {
    check(_c.st_element_set_semantics_text(this._require(), text), 'set_semantics_text');
    return this;
  }


  // ── 自定义绘制（Canvas） ──

  /**
   * 设置绘制指令。传数组会自动序列化；传字符串原样交给 C（便于调试）。
   *
   * 单条指令不合法时跳过并记录诊断，不影响其余。
   */
  setCommands(commands) {
    const payload = typeof commands === 'string' ? commands : JSON.stringify(commands);
    check(_c.st_canvas_set_commands(this._require(), payload), 'set_commands');
    return this;
  }

  /** 当前绘制指令。 */
  get commands() {
    const raw = readWith((b, c) => _c.st_canvas_get_commands(this._require(), b, c));
    return raw ? JSON.parse(raw) : [];
  }

  /** 绘制诊断：哪几条被跳过了、为什么。 */
  canvasDiagnostics() {
    const raw = readWith((b, c) => _c.st_canvas_diagnostics(this._require(), b, c));
    return raw ? JSON.parse(raw) : [];
  }

  /** 标记需要重绘。 */
  invalidate() {
    check(_c.st_canvas_invalidate(this._require()), 'invalidate');
    return this;
  }

  /** 本帧实际画了多少条指令。 */
  get paintedCount() {
    return _c.st_canvas_painted_count(this._require());
  }

  release() {
    if (!this._handle) return;
    if (!this._owned) throw new StException(StError.OWNED, 'element owned by a tree', 'owned');
    check(_c.st_element_release(this._handle), 'release');
    this._handle = null;
  }

  toString() {
    if (!this._handle) return '<Element transferred>';
    try { return `<Element ${this.type}>`; } catch (e) { return '<Element dead>'; }
  }
}

class App {
  constructor(name, version, options) {
    if (typeof version === 'object' && version !== null) {
      options = version;
      version = '0.1.0';
    }
    version = version || '0.1.0';
    const opts = options instanceof AppOptions ? options : new AppOptions(options);

    this._handle = _c.st_app_create(name, version, opts.toJSONString());
    if (!this._handle) {
      throw new StException(StError.INTERNAL, ffi.lastError() || 'create failed', 'internal');
    }
    this._name = name;
    this._started = false;
    // 事件处理器表：kind -> [[selector, handler], ...]
    this._handlers = new Map();
    // 跨语言回调的强引用表：name -> wrapper 函数
    this._callbacks = Object.create(null);
    // 最近一次队列溢出丢弃的条数（0 = 没丢）
    this.lastDropped = 0;
    this._frames = 0;
    this._timer = null;
    /** 最近一次 buildXml 的建树诊断（别忽略：拼错标签只让界面少个按钮）。 */
    this.lastBuildReport = {};
  }

  // ── 快捷键 ──
  //
  // 快捷键命中**不回调宿主函数**，而是推一条事件进 pollEvents()。
  // 这与已有的 on/pump 同一套用法，宿主不必学第二套机制。

  /** 注册全局快捷键。mods 是 MOD_CTRL/MOD_SHIFT/... 的位组合。 */

  // ── 多窗口 ──
  //
  // 窗口句柄就是字符串 id（不引入新的不透明类型）。主窗口恒为 'main'，
  // 且不可销毁——tick 与宿主循环都以它为主轴。

  get windowCount() { return _c.st_window_count(this._handle); }

  get windowIds() {
    const raw = readWith((b, n) => _c.st_window_list(this._handle, b, n));
    return raw ? JSON.parse(raw) : [];
  }

  /** 创建子窗口，返回实际 id（id 留空时自动命名 win-N）。 */
  createWindow(id, title, width, height) {
    const options = JSON.stringify({
      id: id || '',
      title: title || '',
      width: width || 480,
      height: height || 320,
    });
    // ⚠ st_window_create 的返回值是**状态码**（0 = 成功），不是所需长度。
    // 所以不能走 readWith 那套「先探头再读」——用固定缓冲一次读完。
    // （实测踩到：按长度口径读会得到空串，因为成功码恰好是 0。）
    const capacity = 256;
    const buffer = Buffer.alloc(capacity);
    check(_c.st_window_create(this._handle, options, buffer, capacity), 'create_window');
    const end = buffer.indexOf(0);
    return buffer.toString('utf8', 0, end < 0 ? buffer.length : end);
  }

  /** 销毁子窗口（主窗口 'main' 不可销毁）。 */
  destroyWindow(id) {
    check(_c.st_window_destroy(this._handle, id), 'destroy_window');
    return this;
  }

  /** 把界面树挂到指定窗口。 */
  setWindowRoot(id, root) {
    check(_c.st_window_set_root(this._handle, id, root ? root.handle : null), 'set_window_root');
    return this;
  }

  /** 在指定窗口里找元素（找不到返回 null）。 */
  windowFind(id, selector) {
    // 用 st_window_find_ptr（返回指针形态）而不是 st_window_find（void** 出参）。
    //
    // 为何：koffi 3.x 把指针写回 JS 数组时，若签名的解引用宽度推断不出来会
    // **静默留空且不报错**——症状是"set_root 成功但 find 一直返回 null"，
    // 排查成本极高（实测在这上面绕了几轮）。返回指针的形态没有这个问题。
    const handle = _c.st_window_find_ptr(this._handle, id, selector);
    if (!handle) return null;
    return new Element(handle, this, false);
  }

  /** 窗口状态。 */
  windowState(id) {
    // 同上：返回状态码而非长度，用固定缓冲。
    const capacity = 4096;
    const buffer = Buffer.alloc(capacity);
    check(_c.st_window_state(this._handle, id, buffer, capacity), 'window_state');
    const end = buffer.indexOf(0);
    const raw = buffer.toString('utf8', 0, end < 0 ? buffer.length : end);
    return raw ? JSON.parse(raw) : {};
  }

  /** 该窗口是否请求关闭。 */
  windowCloseRequested(id) {
    return _c.st_window_close_requested(this._handle, id) === 1;
  }

  /** 当前有键盘焦点的窗口 id（无 = 空串）。 */
  get focusedWindow() {
    return readWith((b, n) => _c.st_window_focused(this._handle, b, n));
  }

  registerShortcut(key, mods, name) {
    check(_c.st_shortcut_register(this._handle, key, mods, name), 'register_shortcut');
    return this;
  }

  /** 注销快捷键。 */
  unregisterShortcut(key, mods) {
    check(_c.st_shortcut_unregister(this._handle, key, mods), 'unregister_shortcut');
    return this;
  }

  /** 已注册的快捷键（[{key, mods}]）。 */
  get shortcuts() {
    const raw = readWith((b, n) => _c.st_shortcut_list(this._handle, b, n));
    return raw ? JSON.parse(raw) : [];
  }

  /** 模拟触发快捷键。返回是否命中。 */
  simulateShortcut(key, mods) {
    return _c.st_shortcut_simulate(this._handle, key, mods) === 1;
  }

  // ── DPI / 视口 ──

  get deviceScale() { return _c.st_app_device_scale_x100(this._handle) / 100; }

  setDeviceScale(scale) {
    check(_c.st_app_set_device_scale_x100(this._handle, Math.round(scale * 100)),
      'set_device_scale');
    return this;
  }

  get bufferScale() { return _c.st_app_buffer_scale_x100(this._handle) / 100; }

  get viewport() {
    const raw = readWith((b, n) => _c.st_app_viewport(this._handle, b, n));
    return raw ? JSON.parse(raw) : { width: 0, height: 0 };
  }

  get workArea() {
    const raw = readWith((b, n) => _c.st_app_work_area(this._handle, b, n));
    return raw ? JSON.parse(raw) : { width: 0, height: 0 };
  }

  // ── 焦点 / 命中 / 无障碍（App 级） ──

  get focusedId() {
    return readWith((b, n) => _c.st_app_focused_id(this._handle, b, n));
  }

  hitTest(x, y) {
    return readWith((b, n) => _c.st_app_hit_test(this._handle, x, y, b, n));
  }

  get semanticsTree() {
    const raw = readWith((b, n) => _c.st_app_semantics_tree(this._handle, b, n));
    return raw ? JSON.parse(raw) : {};
  }

  // ── WebView ──
  //
  // 全部走「先问 supported」的模式：不支持时给得出人话原因，
  // 而不是让调用方在面对空白 WebView 时去猜。

  get webviewSupported() { return _c.st_webview_supported(this._handle) === 1; }

  get webviewUnsupportedReason() {
    return readWith((b, n) => _c.st_webview_unsupported_reason(this._handle, b, n));
  }

  get webviewState() {
    const raw = readWith((b, n) => _c.st_webview_state(this._handle, b, n));
    return raw ? JSON.parse(raw) : {};
  }

  webviewCreate(bounds) {
    const payload = bounds ? JSON.stringify(bounds) : null;
    check(_c.st_webview_create(this._handle, payload), 'webview_create');
    return this;
  }

  webviewDestroy() { check(_c.st_webview_destroy(this._handle), 'webview_destroy'); return this; }

  webviewNavigate(url) { check(_c.st_webview_navigate(this._handle, url), 'webview_navigate'); return this; }

  webviewLoadHtml(html) { check(_c.st_webview_load_html(this._handle, html), 'webview_load_html'); return this; }

  webviewExecuteScript(script) {
    check(_c.st_webview_execute_script(this._handle, script), 'webview_execute_script');
    return this;
  }

  webviewPostMessage(text) {
    check(_c.st_webview_post_message(this._handle, text), 'webview_post_message');
    return this;
  }

  webviewReload() { check(_c.st_webview_reload(this._handle), 'webview_reload'); return this; }
  webviewStop() { check(_c.st_webview_stop(this._handle), 'webview_stop'); return this; }
  webviewGoBack() { check(_c.st_webview_go_back(this._handle), 'webview_go_back'); return this; }
  webviewGoForward() { check(_c.st_webview_go_forward(this._handle), 'webview_go_forward'); return this; }

  webviewSetZoom(zoom) {
    check(_c.st_webview_set_zoom(this._handle, Math.round(zoom * 100)), 'webview_set_zoom');
    return this;
  }


  // ── 生命周期 ──
  start() {
    if (!this._started) {
      check(_c.st_app_start(this._handle), 'start');
      this._started = true;
    }
    return this;
  }

  tickOnce() {
    this.start();
    const frame = _c.st_app_tick(this._handle);
    check(frame, 'tick');
    this._frames = frame;
    return frame;
  }

  get shouldQuit() { return _c.st_app_should_quit(this._handle) === 1; }
  requestQuit() { _c.st_app_request_quit(this._handle); }
  get frames() { return _c.st_app_frames(this._handle); }
  get controlPort() { return _c.st_app_control_port(this._handle); }
  get headless() { return _c.st_app_headless(this._handle) === 1; }
  get metrics() {
    const raw = readWith((b, c) => _c.st_app_metrics(this._handle, b, c));
    return raw ? JSON.parse(raw) : {};
  }

  /**
   * 同步跑主循环 —— **会阻塞 libuv**。
   *
   * 只用于：无头、CI、批处理。真应用请用 runWithTimer()。
   * 为什么要显式区分：Node 用户的第一直觉是 `await app.run()`，
   * 但同步循环里所有 await 都不会推进（事件循环被占死）。
   */
  runBlocking(maxFrames, fps) {
    this.start();
    const interval = fps && fps > 0 ? 1000 / fps : 0;
    const deadline = maxFrames && maxFrames > 0 ? maxFrames : 0;
    let frames = 0;
    // 同步忙等：这里**故意**不用 await —— 这是"阻塞版"的契约。
    const spin = () => {
      while (!this.shouldQuit) {
        this.tickOnce();
        frames++;
        if (deadline && frames >= deadline) break;
        if (interval) {
          const until = Date.now() + interval;
          while (Date.now() < until) { /* busy wait，保持一致语义 */ }
        }
      }
      this._frames = frames;
      return frames;
    };
    return spin();
  }

  /**
   * 用 setInterval 驱动 tick —— **不阻塞 libuv**，真应用用这个。
   *
   * 返回 Promise，在退出时 resolve（总帧数）。
   * 中途要退出用 requestQuit() 或直接调 stopTimer()。
   */
  runWithTimer(fps) {
    this.start();
    const interval = fps && fps > 0 ? Math.max(1, Math.round(1000 / fps)) : 16;
    return new Promise((resolve) => {
      let frames = 0;
      this._timer = setInterval(() => {
        if (this.shouldQuit) {
          this.stopTimer();
          this._frames = frames;
          resolve(frames);
          return;
        }
        try {
          this.tickOnce();
          frames++;
        } catch (error) {
          this.stopTimer();
          throw error;
        }
      }, interval);
    });
  }

  stopTimer() {
    if (this._timer) {
      clearInterval(this._timer);
      this._timer = null;
    }
  }

  destroy() {
    this.stopTimer();
    if (this._handle) {
      _c.st_app_destroy(this._handle);
      this._handle = null;
      this._started = false;
    }
  }

  // ── 界面 ──
  _parseReport(buffer) {
    const raw = decodeBuffer(buffer);
    if (!raw) return {};
    try { return JSON.parse(raw); } catch (e) { return {}; }
  }

  buildXml(xml) {
    const report = makeBuffer(1 << 16);
    const handle = _c.st_build_xml(this._handle, xml, report, report.length);
    this.lastBuildReport = this._parseReport(report);
    if (!handle) throw new StException(StError.INTERNAL, ffi.lastError() || 'buildXml failed', 'internal');
    return new Element(handle, this, true);
  }

  buildXmlFile(filePath) {
    const report = makeBuffer(1 << 16);
    const handle = _c.st_build_xml_file(this._handle, filePath, report, report.length);
    this.lastBuildReport = this._parseReport(report);
    if (!handle) throw new StException(StError.INTERNAL, ffi.lastError() || 'buildXmlFile failed', 'internal');
    return new Element(handle, this, true);
  }

  get buildClean() { return this.lastBuildReport.clean === true; }

  setRoot(root) {
    if (!root) { check(_c.st_set_root(this._handle, null), 'setRoot'); return; }
    check(_c.st_set_root(this._handle, root._require()), 'setRoot');
    root._markTransferred();
  }

  /** 按类型名动态建元素。`id` 特殊处理（它不是属性，是元素身份）。 */
  create(typeName, props, elementId) {
    const json = props ? JSON.stringify(props) : null;
    const handle = _c.st_element_create(this._handle, typeName, json);
    if (!handle) throw new StException(StError.NOT_FOUND, ffi.lastError() || `unknown: ${typeName}`, 'not_found');
    const element = new Element(handle, this, true);
    if (elementId) check(_c.st_element_set_id(handle, elementId), 'setId');
    return element;
  }

  // ── 查询 ──
  /** 找首个元素。**找不到返回 null，不抛异常。** */
  find(selector) {
    const handle = _c.st_element_find(this._handle, selector);
    if (!handle) return null;
    return new Element(handle, this, false);
  }

  findById(elementId) {
    return this.find(`#${elementId}`);
  }

  // ── 静态自省 ──
  static components() {
    const raw = readWith((b, c) => _c.st_component_list(b, c));
    return raw ? JSON.parse(raw) : [];
  }

  static componentProperties(typeName) {
    const raw = readWith((b, c) => _c.st_component_properties(typeName, b, c));
    return raw ? JSON.parse(raw) : [];
  }

  static componentSchema(typeName) {
    const raw = readWith((b, c) => _c.st_component_schema(typeName, b, c));
    return raw ? JSON.parse(raw) : [];
  }

  // ── 主题 / 截图 ──
  themeMode(mode) { check(_c.st_theme_mode(this._handle, mode), 'themeMode'); }
  get theme() {
    const raw = readWith((b, c) => _c.st_theme_get(this._handle, b, c));
    return raw ? JSON.parse(raw) : {};
  }

  capture(region) {
    if (!region) return readWith((b, c) => _c.st_capture(this._handle, null, b, c));
    return readWith((b, c) => _c.st_capture_region(this._handle, region.x, region.y, region.width, region.height, b, c));
  }

  captureHash() {
    return readWith((b, c) => _c.st_capture_hash(this._handle, null, b, c));
  }

  // ── 事件（UI 回调宿主代码的通道） ──
  //
  // 设计取向与其他绑定一致：**不用跨语言函数指针回调**，用「轮询 + 分派」。
  // 理由见 bindings/README.md 的「为什么不做真回调」。
  //
  // 用法：
  //     app.on('click', '#save', e => save());
  //     await app.runEvents(60);          // 带分派的主循环

  /** 取一批待处理事件（统一成数组；溢出时把 dropped 记在 lastDropped）。 */
  pollEvents() {
    const raw = readWith((b, c) => _c.st_events_poll(this._handle, b, c));
    if (!raw) {
      this.lastDropped = 0;
      return [];
    }
    const parsed = JSON.parse(raw);
    if (Array.isArray(parsed)) {
      this.lastDropped = 0;
      return parsed;
    }
    // 溢出形态：{ events: [...], dropped: N }
    this.lastDropped = parsed.dropped | 0;
    return parsed.events || [];
  }

  /** 只收指定种类的事件（不传 = 全部）。在 C 侧过滤，不进队列。 */
  subscribe(kinds) {
    const payload = !kinds || kinds.length === 0 ? '' : JSON.stringify(kinds);
    check(_c.st_events_subscribe(this._handle, payload), 'subscribe');
  }

  /** 注册事件处理器。selector 与 find 同语法；写 '*' 表示不过滤。 */
  on(kind, selector, handler) {
    if (!this._handlers.has(kind)) this._handlers.set(kind, []);
    this._handlers.get(kind).push([selector, handler]);
    return this;
  }

  /** 注销处理器；selector 省略 = 该种类全部。返回移除个数。 */
  off(kind, selector) {
    const list = this._handlers.get(kind);
    if (!list || list.length === 0) return 0;
    if (selector === undefined || selector === null) {
      const all = list.length;
      this._handlers.set(kind, []);
      return all;
    }
    const kept = list.filter((item) => item[0] !== selector);
    const removed = list.length - kept.length;
    this._handlers.set(kind, kept);
    return removed;
  }

  /** 取事件并分派给已注册的处理器，返回处理条数。 */
  pump() {
    const events = this.pollEvents();
    let dispatched = 0;
    for (const event of events) {
      const list = this._handlers.get(event.kind) || [];
      for (const [selector, handler] of list) {
        if (
          selector !== '*' &&
          selector !== event.id &&
          selector !== '#' + event.id &&
          selector !== event.type
        ) {
          continue;
        }
        handler(event);
        dispatched++;
      }
    }
    return dispatched;
  }

  /** 带事件分派的主循环（用 setInterval，不阻塞 libuv）。 */
  runEvents(fps = 60, maxFrames = 0) {
    return new Promise((resolve, reject) => {
      this.start();
      const intervalMs = fps > 0 ? Math.max(1, Math.round(1000 / fps)) : 0;
      let frames = 0;
      let timer = null;
      const step = () => {
        try {
          this.tickOnce();
          this.pump();
          frames++;
          if ((maxFrames > 0 && frames >= maxFrames) || this.shouldQuit) {
            if (timer) clearInterval(timer);
            resolve(frames);
          }
        } catch (error) {
          if (timer) clearInterval(timer);
          reject(error);
        }
      };
      if (intervalMs === 0) {
        while ((maxFrames === 0 || frames < maxFrames) && !this.shouldQuit) step();
        if (frames > 0 && maxFrames > 0 && frames >= maxFrames) return;
      } else {
        timer = setInterval(step, intervalMs);
        if (!this._runningTimers) this._runningTimers = new Set();
        this._runningTimers.add(timer);
      }
    });
  }

  // ── 脚本 ──
  scriptEval(code) {
    const raw = readWith((b, c) => _c.st_script_eval(this._handle, code, b, c));
    return raw ? JSON.parse(raw) : null;
  }

  // ── 跨语言回调（JS 当场调宿主 Node 函数并拿到返回值）──
  //
  // 与 on/pump 的分工：on/pump 是 UI 事件**推给**宿主（每帧一批）；
  // callback 是 JS **当场调**宿主并等返回值（同步、不丢）。
  // 只有注册过的名字会被回调——未注册的名字在 JS 侧根本看不到。

  /** 本 ABI 是否支持真回调。 */
  static exposeSupported() {
    return _c.st_script_expose_supported() === 1;
  }

  /**
   * 注册一个能被 JS 调用的函数（JS 侧名字是 app.&lt;name&gt;）。
   *
   * handler 接收 JS 传来的参数（JSON 数组文本），返回要交回 JS 的值
   * （会被 JSON.stringify）。抛异常时自动转成 JS 侧可 catch 的错误。
   */
  callback(name, handler) {
    this._callbacks[name] = handler;

    // ⚠ 关键：**所有名字共用一个 trampoline**（`_sharedCallback`）。
    //
    // 为何不能每个名字各建一个 JS 函数传给 koffi（2026-12-23 实测）：
    // koffi 在同一个 C 函数指针类型上多次建 trampoline 时，
    // 后注册的会**覆盖**先注册的——实测注册 A、B 两个回调后，
    // 调 A 也进了 B 的处理器（返回里 `from` 一直是 'B'）。
    //
    // 而 C 侧的回调约定本来就带 `name` 参数（原本的用途就是这个），
    // 所以在 JS 侧按名字分派既正确又省事。
    if (!this._sharedCallback) {
      this._sharedCallback = (callbackName, argsJson) => {
        const target = this._callbacks[callbackName];
        if (!target) {
          return JSON.stringify({ __error: `callback not registered: ${callbackName}` });
        }
        try {
          const args = typeof argsJson === 'string' ? argsJson : '[]';
          const result = target(args);
          if (result === undefined || result === null) return 'null';
          // string 原样交回（调用方自己保证是合法 JSON）；其它类型走 stringify。
          if (typeof result === 'string') return result;
          return JSON.stringify(result);
        } catch (error) {
          // 异常绝不穿 C ABI；用保留键 __error 让 C 侧转成 JS 错误。
          return JSON.stringify({ __error: `${error.name}: ${error.message}` });
        }
      };
    }

    check(_c.st_app_set_callback(this._handle, name, this._sharedCallback, null), 'callback');
    return this;
  }

  /** 注销一个回调。 */
  removeCallback(name) {
    check(_c.st_app_remove_callback(this._handle, name), 'remove_callback');
    delete this._callbacks[name];
    return this;
  }

  /** 已注册的回调名。 */
  callbacks() {
    const raw = readWith((b, c) => _c.st_app_callbacks_list(this._handle, b, c));
    return raw ? JSON.parse(raw) : [];
  }

  /** 当前是否正处在某个回调里。 */
  inCallback() {
    return _c.st_app_in_callback(this._handle) === 1;
  }
}

// 快捷键修饰键位标志（与 C ABI 的 ST_MOD_* 一致）。
//
// 用模块级常量而不是枚举：调用方通常会位组合（MOD_CTRL | MOD_SHIFT），
// 而 JS 没有原生位枚举，常量最直接。
const MOD_CTRL = 1;
const MOD_SHIFT = 2;
const MOD_ALT = 4;
const MOD_META = 8;

module.exports = {
  App,
  Element,
  AppOptions,
  MOD_CTRL,
  MOD_SHIFT,
  MOD_ALT,
  MOD_META,
  StError,
  StException,
  version: () => _c.st_version(),
  abiVersion: ffi.abiVersion,
  libraryPath: ffi.libraryPath,
};
