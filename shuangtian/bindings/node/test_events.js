// 事件回调（UI → 宿主代码）自测。
const { App, AppOptions } = require('./shuangtian');

let passed = 0;
const failures = [];
function check(cond, what) {
  if (cond) { passed++; console.log('  [ok]   ' + what); }
  else { failures.push(what); console.log('  [FAIL] ' + what); }
}

(async () => {
  console.log('=== Node 事件回调自测 ===');

  const app = new App('ev-node', new AppOptions({ headless: true }));
  app.setRoot(app.buildXml(`
    <Column>
      <Button id="save" text="save" />
      <Button id="cancel" text="cancel" />
    </Column>`));
  app.start();
  app.tickOnce();
  app.pollEvents();

  console.log('\n[1] 合成事件能被宿主收到');
  app.find('#save').invoke('click');
  app.tickOnce();
  let events = app.pollEvents();
  check(events.length === 1, `收到 ${events.length} 条`);
  check(events[0].kind === 'click', `kind = ${events[0].kind}`);
  check(events[0].id === 'save', `id = ${events[0].id}`);

  console.log('\n[2] 分派器');
  const received = [];
  app.on('click', '#save', (e) => received.push(['save', e.kind]));
  app.on('click', '*', (e) => received.push(['any', e.id]));
  app.find('#save').invoke('click');
  app.tickOnce();
  const count = app.pump();
  check(count === 2, `分派 ${count} 个`);
  check(received.some(([s]) => s === 'save'), `精确匹配: ${JSON.stringify(received)}`);

  console.log('\n[3] 不命中不触发');
  received.length = 0;
  app.find('#cancel').invoke('click');
  app.tickOnce();
  app.pump();
  check(!received.some(([s]) => s === 'save'), `点 cancel 不触发 save: ${JSON.stringify(received)}`);

  console.log('\n[4] 队列上限');
  app.off('click');
  app.on('click', '*', () => {});
  for (let i = 0; i < 800; i++) app.find('#save').invoke('click');
  app.tickOnce();
  events = app.pollEvents();
  check(events.length === 512, `队列上限 512，实际 ${events.length}`);
  check(app.lastDropped > 0, `丢弃被报告: ${app.lastDropped}`);

  console.log('\n[5] runEvents（setInterval 不阻塞 libuv）');
  const app2 = new App('ev-node-2', new AppOptions({ headless: true }));
  app2.setRoot(app2.buildXml('<Column><Button id="b" text="B" /></Column>'));
  const hits = [];
  app2.on('click', '*', (e) => hits.push(e.id));
  app2.start();
  app2.tickOnce();
  app2.pollEvents();
  app2.find('#b').invoke('click');

  // 同时挂一个 setTimeout，验证 libuv 仍在转
  let timerFired = false;
  setTimeout(() => { timerFired = true; }, 30);
  const frames = await app2.runEvents(60, 10);
  check(frames >= 10, `跑了 ${frames} 帧`);
  check(hits.includes('b'), `主循环里分派到了: ${JSON.stringify(hits)}`);
  await new Promise((r) => setTimeout(r, 60));
  check(timerFired, 'setInterval 主循环期间 setTimeout 仍能触发（libuv 未被卡死）');
  app2.destroy();

  app.destroy();
  console.log(`\n=== ${passed} passed, ${failures.length} failed ===`);
  failures.forEach((f) => console.log('  FAILED: ' + f));
  process.exit(failures.length);
})();
