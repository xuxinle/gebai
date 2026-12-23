// 霜天常驻窗口示例（Node）。
//
// 用法：
//   node example_window.js              弹窗，关掉或 Ctrl+C 退出
//   node example_window.js --frames 60  只跑 60 帧（自动化用）
//
// ## Node 特有的约束
//
// **不能用 while 循环跑主循环**：那会把 libuv 完全卡死（setTimeout / fetch /
// 文件 IO 全部不响应，整个进程看起来"死了"）。所以这里用 setInterval 驱动：
// 每帧的 tick + pump 在一次定时回调里完成，回调之间让出事件循环。
const { App, AppOptions, MOD_CTRL } = require('./shuangtian');

const UI_XML = `
<Column gap="10" padding="16">
  <Text id="title" size="20" weight="bold">霜天 · 常驻窗口（Node）</Text>
  <Text id="hint" size="12" color="#8b949e">点按钮、按 Ctrl+S、关窗口都能看到反应</Text>
  <Row gap="8">
    <Button id="btn-add" text="点我 +1" />
    <Button id="btn-wave" text="切换波形" />
  </Row>
  <Canvas id="chart" width="360" height="180" label="波形图" />
  <Text id="status" size="12" color="#58a6ff">等待操作…</Text>
</Column>`;

// 波形绘制复用 example_demo.chartCommands，本文件不写波形代码。
// 早先这里有一份 19 行 buildWave，与 demo 的是同一算法两次手写（只差画布尺寸）。
const { chartCommands } = require('./example_demo');


const maxFramesIndex = process.argv.indexOf('--frames');
const maxFrames = maxFramesIndex > 0 ? Number(process.argv[maxFramesIndex + 1]) : 0;

// fillWorkArea=false：默认 true 会把窗口铺满工作区，"我要 520×560"就没意义了
// decorations=true：默认是无边框（框架自绘窗框），想用系统标题栏就显式要
// renderer='software'：**必须**显式给，否则后台升 GPU 后截图会是空白
const options = new AppOptions({
  width: 520,
  height: 560,
  title: '霜天 · 常驻窗口（Node）',
  fillWorkArea: false,
  decorations: true,
  renderer: 'software',
});

const app = new App('resident-node', options);
app.start();
const metrics = app.metrics;          // getter，不是方法
console.log(`后端 = ${metrics.backend}  headless = ${metrics.headless}`);
if (metrics.headless) {
  console.log('!! 落到 headless：没有可用显示，窗口不会出现');
}
console.log(`视口 = ${JSON.stringify(app.viewport)}`);

app.setRoot(app.buildXml(UI_XML));
app.tickOnce();

const state = { clicks: 0, phase: 0 };
const chart = app.find('#chart');
const status = app.find('#status');

function repaint() {
  chart.setCommands(chartCommands(state.phase));
}
repaint();
app.tickOnce();

app.on('click', '#btn-add', () => {
  state.clicks += 1;
  status.set({ text: `被点了 ${state.clicks} 次` });
  console.log(`  点击 #${state.clicks}`);
});

app.on('click', '#btn-wave', () => {
  state.phase += Math.PI / 2;
  repaint();
  status.set({ text: `波形相位 ${state.phase.toFixed(2)}` });
  console.log(`  切换波形 → 相位 ${state.phase.toFixed(2)}`);
});

app.registerShortcut('s', MOD_CTRL, 'demo.save');
app.on('shortcut', '*', (event) => {
  if (event.kind === 'shortcut' && event.key === 'demo.save') {
    status.set({ text: 'Ctrl+S 被按下' });
    console.log('  Ctrl+S 命中');
  }
});

console.log('\n窗口已弹出，关掉它（或 Ctrl+C）退出。\n');

let frame = 0;
const started = Date.now();

// 用 setInterval 而不是 while：让 libuv 继续工作
const timer = setInterval(() => {
  try {
    app.tickOnce();
    app.pump();
  } catch (error) {
    console.error('主循环出错：', error);
    clearInterval(timer);
    app.destroy();
    process.exit(1);
  }

  frame += 1;
  if (maxFrames > 0 && frame >= maxFrames) {
    clearInterval(timer);
    finish();
  }
}, 1000 / 60);

function finish() {
  const elapsed = (Date.now() - started) / 1000;
  console.log(`\n共 ${frame} 帧 / ${elapsed.toFixed(1)} 秒 ≈ ${(frame / elapsed).toFixed(0)} fps`);
  console.log(`点击 ${state.clicks} 次，最后状态文本 = ${JSON.stringify(status.text)}`);
  app.destroy();
  console.log('窗口已关闭');
}

process.on('SIGINT', () => {
  clearInterval(timer);
  finish();
  process.exit(0);
});
