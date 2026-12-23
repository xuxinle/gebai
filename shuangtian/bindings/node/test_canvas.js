// Canvas 自定义绘制自测：Node 侧算数据 → 推指令 → C++ 绘制 → 截图核验。
const { App, AppOptions } = require('./shuangtian');

let passed = 0;
const failures = [];
function check(cond, what) {
  if (cond) { passed++; console.log('  [ok]   ' + what); }
  else { failures.push(what); console.log('  [FAIL] ' + what); }
}

/** 在 Node 里算正弦波，生成绘制指令（宿主算数据、C++ 绘制）。 */
function buildWave(samples) {
  const commands = [{ op: 'clear', color: '#0d1117' }];
  for (let i = 1; i < 4; i++) {
    const y = (200 * i) / 4;
    commands.push({ op: 'line', x1: 0, y1: y, x2: 400, y2: y, stroke: '#1f2937', width: 1 });
  }
  const points = [];
  for (let i = 0; i < samples; i++) {
    const x = (400 * i) / (samples - 1);
    const y = 100 - 60 * Math.sin((i / samples) * 4 * Math.PI);
    points.push([Number(x.toFixed(2)), Number(y.toFixed(2))]);
  }
  commands.push({ op: 'polyline', points, stroke: '#38bdf8', width: 2 });
  commands.push({ op: 'circle', cx: 400, cy: 100, r: 5, fill: '#f87171' });
  commands.push({ op: 'text', x: 8, y: 20, text: 'signal (node)', size: 14, color: '#e6edf3' });
  return commands;
}

(async () => {
  console.log('=== Node Canvas 绘制自测 ===');

  const app = new App('canvas-node', new AppOptions({ headless: true, width: 480, height: 320 }));
  // ⚠ 必须先 start 再 build：headless 下布局要到后端就绪后才跑，
  // 否则所有元素 bounds 是 0×0（画了也看不见）。
  app.start();

  app.setRoot(app.buildXml(`
<Column gap="8">
  <Text id="title">Canvas demo</Text>
  <Canvas id="wave" width="400" height="200" label="正弦波形" />
</Column>`));
  app.tickOnce();

  const wave = app.find('#wave');
  check(!!wave, 'Canvas 元素就位');

  console.log('\n[1] 提交绘制指令');
  const commands = buildWave(60);
  wave.setCommands(commands);
  const diagnostics = wave.canvasDiagnostics();
  check(diagnostics.length === 0, '无诊断: ' + JSON.stringify(diagnostics));

  console.log('\n[2] 读回指令');
  const readback = wave.commands;
  check(readback.some((c) => c.op === 'polyline'), '读回含 polyline（' + readback.length + ' 条）');

  console.log('\n[3] 绘制计数');
  app.tickOnce();
  check(wave.paintedCount === 7, '本帧画了 ' + wave.paintedCount + ' 条（期望 7）');

  console.log('\n[4] 截图核验');
  const shot = app.capture();
  check(!!shot, '截图: ' + shot);

  console.log('\n[5] 改指令 → 画面变化');
  const before = app.captureHash();
  wave.setCommands([{ op: 'clear', color: '#ffffff' }]);
  app.tickOnce();
  const after = app.captureHash();
  check(before !== after, `哈希变化（${before} → ${after}）`);

  console.log('\n[6] 一条笔误不让整张图空白');
  wave.setCommands([
    { op: 'clear', color: '#101010' },
    { op: 'nosuchop' },
    { op: 'line', x1: 0, y1: 0, x2: 50, y2: 50, stroke: '#fff' },
  ]);
  const diagnostics2 = wave.canvasDiagnostics();
  check(diagnostics2.some((d) => d.includes('nosuchop')), '诊断指出未知 op');
  app.tickOnce();
  check(wave.paintedCount === 2, '合法指令照画（' + wave.paintedCount + ' 条）');

  app.destroy();

  console.log(`\n=== ${passed} passed, ${failures.length} failed ===`);
  failures.forEach((f) => console.log('  FAILED: ' + f));
  process.exit(failures.length);
})();
