// 多窗口自测（Node 侧）。
const { App, AppOptions } = require('./shuangtian');

let passed = 0;
const failures = [];
function check(cond, what) {
  if (cond) { passed++; console.log('  [ok]   ' + what); }
  else { failures.push(what); console.log('  [FAIL] ' + what); }
}

(async () => {
  console.log('=== 多窗口自测（Node）===');

  const app = new App('multiwindow', new AppOptions({ headless: true }));
  app.start();
  app.setRoot(app.buildXml('<Column><Text id="main-label">主窗口</Text></Column>'));
  app.tickOnce();

  console.log('\n[1] 初始状态');
  check(app.windowCount === 1, '只有主窗口（count == 1）');
  check(JSON.stringify(app.windowIds) === '["main"]', 'ids = ' + JSON.stringify(app.windowIds));
  check(app.windowState('main').id === 'main', 'main 的 state 可读');

  console.log('\n[2] 创建子窗口');
  const palette = app.createWindow('palette', '调色板', 320, 240);
  check(palette === 'palette', '创建成功，id = ' + palette);
  check(app.windowCount === 2, '窗口数变成 2');
  const autoId = app.createWindow('', '自动命名', 200, 150);
  check(autoId.startsWith('win-'), '自动命名 = ' + autoId);
  check(app.windowCount === 3, '窗口数变成 3');

  console.log('\n[3] id 校验');
  let threw = false;
  try { app.createWindow('palette', '重复', 100, 100); } catch (e) { threw = true; }
  check(threw, '重复 id 被拒绝');
  threw = false;
  try { app.createWindow('main', '占用保留名', 100, 100); } catch (e) { threw = true; }
  check(threw, '保留名 main 被拒绝');

  console.log('\n[4] 独立的界面树');
  app.setWindowRoot('palette',
    app.buildXml('<Column><Text id="palette-label">色板</Text></Column>'));
  app.tickOnce();
  check(app.windowFind('palette', '#palette-label') !== null,
    '在 palette 里找得到 palette-label');
  check(app.windowFind('main', '#palette-label') === null,
    '在主窗口里找不到 palette 的元素（树是独立的）');
  check(app.windowFind('main', '#main-label') !== null, '主窗口自己的元素仍在');

  console.log('\n[5] 单次 tick 驱动全部窗口');
  app.setWindowRoot('palette',
    app.buildXml('<Column><Canvas id="sub-viz" width="100" height="50" /></Column>'));
  app.tickOnce();
  const subViz = app.windowFind('palette', '#sub-viz');
  check(subViz !== null, '子窗口里的 Canvas 就位');
  subViz.setCommands([
    { op: 'clear', color: '#000' },
    { op: 'line', x1: 0, y1: 0, x2: 50, y2: 50, stroke: '#fff' },
  ]);
  app.tickOnce();
  check(subViz.paintedCount === 2,
    '子窗口的 Canvas 在同一 tick 里被绘制（painted = ' + subViz.paintedCount + '）');

  console.log('\n[6] 主窗口保护');
  threw = false;
  try { app.destroyWindow('main'); } catch (e) { threw = true; }
  check(threw, '销毁 main 被拒绝');
  check(app.windowCount === 3, '拒绝后窗口数不变');

  console.log('\n[7] 销毁子窗口');
  app.destroyWindow('palette');
  check(app.windowCount === 2, '窗口数回到 2');
  check(!app.windowIds.includes('palette'), 'ids 里不再有 palette');
  check(app.createWindow('palette', '复用', 200, 200) === 'palette', '销毁后同名 id 可复用');

  console.log('\n[8] 找不到窗口的处理');
  check(app.windowFind('nosuchwindow', '#x') === null, 'find 返回 null');
  check(app.windowState('nosuchwindow').id === 'nosuchwindow',
    'state 仍返回结构化信息（便于排障）');
  check(app.windowState('nosuchwindow').visible === false, '未知窗口 visible = false');

  console.log('\n[9] 关闭请求 / 焦点窗口');
  check(!app.windowCloseRequested('main'), '主窗口未请求关闭');
  check(!app.windowCloseRequested('nosuchwindow'), '未知窗口不算请求关闭');
  check(app.focusedWindow === 'main', '焦点窗口 = ' + app.focusedWindow);

  app.destroy();
  console.log(`\n=== ${passed} passed, ${failures.length} failed ===`);
  failures.forEach((f) => console.log('  FAILED: ' + f));
  process.exit(failures.length);
})();
