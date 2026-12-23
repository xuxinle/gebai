// 阶段 3 六语言封装自测（Node 侧）。
const { App, AppOptions, MOD_CTRL } = require('./shuangtian');

let passed = 0;
const failures = [];
function check(cond, what) {
  if (cond) { passed++; console.log('  [ok]   ' + what); }
  else { failures.push(what); console.log('  [FAIL] ' + what); }
}

(async () => {
  console.log('=== 阶段 3 控制面自测（Node）===');

  const app = new App('stage3', new AppOptions({ headless: true }));
  app.start();
  app.setRoot(app.buildXml(
    '<Column gap="8">' +
    '<Text id="title">控制面</Text>' +
    '<Input id="field" />' +
    '<Button id="save" text="保存" />' +
    '<Canvas id="viz" width="120" height="60" label="可视化" />' +
    '</Column>'));
  app.tickOnce();

  // ── 1. 快捷键 ──
  console.log('\n[1] 快捷键');
  app.registerShortcut('s', MOD_CTRL, 'file.save');
  check(app.shortcuts.some((s) => s.key === 's'), '注册后出现在 shortcuts 里');

  app.pollEvents();                      // 清空启动期事件
  check(app.simulateShortcut('s', MOD_CTRL), '模拟 Ctrl+S 被处理');
  app.tickOnce();
  const events = app.pollEvents();
  check(events.some((e) => e.key === 'file.save'), '事件里带登记名');
  check(!app.simulateShortcut('x', MOD_CTRL), '未注册的 Ctrl+X 不命中');

  app.unregisterShortcut('s', MOD_CTRL);
  check(!app.shortcuts.some((s) => s.key === 's'), '注销后消失');

  // ── 2. DPI / 视口 ──
  console.log('\n[2] DPI / 视口');
  check(app.deviceScale > 0, 'deviceScale = ' + app.deviceScale);
  check(app.bufferScale > 0, 'bufferScale = ' + app.bufferScale);
  check(app.viewport.width > 0, 'viewport = ' + JSON.stringify(app.viewport));
  check(app.workArea.width > 0, 'workArea 可读');

  // ── 3. 焦点 ──
  console.log('\n[3] 焦点');
  const field = app.find('#field');
  const title = app.find('#title');
  check(field.isFocusable, 'Input 可聚焦');
  check(!title.isFocusable, 'Text 不可聚焦');
  check(field.focus(), 'Input 接受焦点');
  app.tickOnce();
  check(field.isFocused, 'Input 现在是聚焦态');
  check(app.focusedId === 'field', 'focusedId = ' + app.focusedId);
  check(!title.focus(), 'Text 拒绝焦点（返回 false）');

  // ── 4. 命中 / 几何 ──
  console.log('\n[4] 命中 / 几何');
  const bounds = field.bounds;
  check(bounds.width > 0, 'field.bounds = ' + JSON.stringify(bounds));
  const cx = Math.round(bounds.x + bounds.width / 2);
  const cy = Math.round(bounds.y + bounds.height / 2);
  check(app.hitTest(cx, cy) === 'field', '矩形中心命中自己');
  check(app.hitTest(99999, 99999) === '', '窗口外不命中');

  // ── 5. 光标 ──
  console.log('\n[5] 光标');
  check(field.cursorAt() === 'text', 'Input 上是文本光标');
  check(app.find('#save').cursorAt() === 'hand', 'Button 上是手形');

  // ── 6. 无障碍 ──
  console.log('\n[6] 无障碍');
  const viz = app.find('#viz');
  check(viz.semantics.role === 'image', 'Canvas role = ' + viz.semantics.role);
  check(viz.semantics.text === '可视化', 'Canvas 的 label 出现在语义里');
  viz.setSemanticsText('改过的描述');
  check(viz.semantics.text === '改过的描述', '新描述生效');
  const tree = app.semanticsTree;
  check('children' in tree, '语义树含 children');

  // ── 7. WebView 降级 ──
  console.log('\n[7] WebView（可选能力降级）');
  check(!app.webviewSupported, 'headless 下如实报告不支持');
  check(!!app.webviewUnsupportedReason, '给出人话原因：' + app.webviewUnsupportedReason);
  const state = app.webviewState;
  check(state.supported === false, 'state 里 supported=false');
  check('reason' in state, 'state 里带 reason');

  let threw = false;
  try { app.webviewNavigate('https://example.com'); } catch (error) {
    threw = /webview/i.test(String(error.message || error));
  }
  check(threw, '不支持时抛错且说明是 webview 能力不足');

  app.destroy();
  console.log(`\n=== ${passed} passed, ${failures.length} failed ===`);
  failures.forEach((f) => console.log('  FAILED: ' + f));
  process.exit(failures.length);
})();
