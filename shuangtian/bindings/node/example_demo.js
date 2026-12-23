// 霜天六语言示例（Node 版）。与 Python 版跑同一份界面、同一张图。
const fs = require('fs');
const path = require('path');
const { App, AppOptions, MOD_CTRL } = require('./shuangtian');

const UI_XML = `
<Column gap="10" padding="16">
  <Text id="title" size="20" weight="bold">霜天 · Node 示例</Text>
  <Text id="hint" size="12" color="#8b949e">点按钮看事件；Ctrl+S 触发快捷键</Text>
  <Row gap="8">
    <Button id="btn-a" text="加一次点击" />
    <Button id="btn-b" text="换个颜色" />
  </Row>
  <Canvas id="chart" width="360" height="180" label="正弦波形图" />
  <Text id="status" size="12" color="#58a6ff">等待操作…</Text>
</Column>`;

/** 造波形图：数据在 Node 里算，绘制在 C++ 发生。 */
function chartCommands(phase) {
  const commands = [{ op: 'clear', color: '#0d1117' }];
  for (let i = 1; i < 4; i++) {
    const y = (180 * i) / 4;
    commands.push({ op: 'line', x1: 0, y1: y, x2: 360, y2: y, stroke: '#21262d', width: 1 });
  }
  for (let i = 1; i < 6; i++) {
    const x = (360 * i) / 6;
    commands.push({ op: 'line', x1: x, y1: 0, x2: x, y2: 180, stroke: '#21262d', width: 1 });
  }
  const points = [];
  for (let i = 0; i < 64; i++) {
    const x = (360 * i) / 63;
    const y = 90 - 55 * Math.sin((i / 64) * 4 * Math.PI + phase);
    points.push([Number(x.toFixed(2)), Number(y.toFixed(2))]);
  }
  commands.push({ op: 'polyline', points, stroke: '#38bdf8', width: 2 });
  commands.push({ op: 'line', x1: 0, y1: 90, x2: 360, y2: 90, stroke: '#30363d', width: 1 });
  commands.push({ op: 'circle', cx: 360, cy: 90, r: 5, fill: '#f87171' });
  return commands;
}

async function main() {
  console.log('=== 霜天 Node 示例 ===');

  const app = new App('demo-node', new AppOptions({ headless: true, width: 440, height: 420 }));
  app.start();

  // ① 建界面
  app.setRoot(app.buildXml(UI_XML));
  app.tickOnce();
  console.log(`① 界面已建：windowCount=${app.windowCount}, viewport=${JSON.stringify(app.viewport)}`);

  // ② 画图
  const chart = app.find('#chart');
  chart.setCommands(chartCommands(0));
  app.tickOnce();
  console.log(`② Canvas 已画：${chart.paintedCount} 条指令，诊断=${JSON.stringify(chart.canvasDiagnostics())}`);

  // ③ 事件 + 交互
  let clicks = 0;
  app.on('click', '#btn-a', () => {
    clicks += 1;
    app.find('#status').set({ text: `按钮 A 被点了 ${clicks} 次` });
    app.tickOnce();
  });
  const btnA = app.find('#btn-a');
  let handledClick = false;
  for (let i = 0; i < 2; i++) {
    handledClick = btnA.invoke('click');
    app.tickOnce();
    app.pump();          // 取事件并分派给 on() 注册的处理器
  }
  console.log(`③ 事件：点击处理了 ${clicks} 次（invoke 返回 ${handledClick}），状态文本 = ${JSON.stringify(app.find('#status').text)}`);

  // ④ 快捷键
  app.registerShortcut('s', MOD_CTRL, 'demo.save');
  app.pollEvents();
  const handledShortcut = app.simulateShortcut('s', MOD_CTRL);
  app.tickOnce();
  let names = app.pollEvents().filter((e) => e.kind === 'shortcut').map((e) => e.key);
  if (names.length === 0) {
    app.tickOnce();
    names = app.pollEvents().filter((e) => e.kind === 'shortcut').map((e) => e.key);
  }
  console.log(`④ 快捷键：Ctrl+S handled=${handledShortcut}, 事件里的登记名=${JSON.stringify(names)}`);

  // ⑤ 焦点 / 命中 / 无障碍
  const focused = btnA.focus();
  app.tickOnce();
  const bounds = btnA.bounds;
  const hit = app.hitTest(
    Math.round(bounds.x + bounds.width / 2),
    Math.round(bounds.y + bounds.height / 2),
  );
  console.log(`⑤ 焦点=${focused}/${app.focusedId}, 命中=${JSON.stringify(hit)}, `
    + `光标=${JSON.stringify(btnA.cursorAt())}, 画布无障碍=${JSON.stringify(chart.semantics.role)}`);

  // ⑥ 多窗口
  const palette = app.createWindow('palette', '调色板', 240, 160);
  app.setWindowRoot(palette, app.buildXml(
    '<Column padding="12"><Text id="p-title">子窗口</Text>'
    + '<Canvas id="p-viz" width="180" height="80" /></Column>'));
  app.tickOnce();
  const subViz = app.windowFind(palette, '#p-viz');
  subViz.setCommands([
    { op: 'clear', color: '#161b22' },
    { op: 'circle', cx: 90, cy: 40, r: 30, fill: '#238636' },
    { op: 'text', x: 8, y: 20, text: '子窗口', size: 12, color: '#e6edf3' },
  ]);
  app.tickOnce();
  console.log(`⑥ 多窗口：ids=${JSON.stringify(app.windowIds)}, 子窗画布画了 ${subViz.paintedCount} 条`);

  // ⑦ 换相位，验证指令真的驱动画面
  const hashBefore = app.captureHash();
  chart.setCommands(chartCommands(Math.PI / 2));
  app.tickOnce();
  const hashAfter = app.captureHash();
  console.log(`⑦ 改指令后画面变化：${hashBefore} → ${hashAfter} `
    + `(${hashBefore !== hashAfter ? '变了' : '没变！'})`);

  // ⑧ 截图落盘
  const shot = app.capture();
  const target = process.argv[2] || 'demo-node.png';
  fs.copyFileSync(shot, target);
  try { fs.unlinkSync(shot); } catch (e) { /* 忽略 */ }
  console.log(`⑧ 截图：${path.resolve(target)}`);

  app.destroy();
  console.log('\n=== Node 示例完成 ===');
}

// 供 example_window.js 复用波形绘制（避免同一算法写两遍）。
//
// 关键：上面的主流程只在**直接运行**时执行，被 require 时只导出函数。
// 不加这个判断的话，example_window.js 一 require 就会把整个 headless
// 示例也跑一遍（起 App、建界面、截图、销毁），两边行为互相污染。
module.exports = { chartCommands };

if (require.main === module) {
  main();
}
