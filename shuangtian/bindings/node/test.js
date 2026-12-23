// 霜天 Node 绑定自测
'use strict';

const fs = require('fs');
const path = require('path');
const st = require('./shuangtian');
const { StError, StException } = st;

let passed = 0;
const failures = [];

function check(condition, what) {
  if (condition) { passed++; console.log(`  [ok]   ${what}`); }
  else { failures.push(what); console.log(`  [FAIL] ${what}`); }
}

function checkThrows(fn, expectedCode, what) {
  try { fn(); }
  catch (error) {
    if (error instanceof StException && error.code === expectedCode) {
      passed++;
      console.log(`  [ok]   ${what} (code=${error.code} ${error.stName})`);
    } else {
      failures.push(`${what}: wrong error ${error && error.code}`);
      console.log(`  [FAIL] ${what}: got ${error && error.code}, want ${expectedCode}`);
    }
    return;
  }
  failures.push(`${what}: no exception`);
  console.log(`  [FAIL] ${what}: no exception`);
}

async function main() {
  console.log('=== Node binding self-test ===');

  console.log('\n[0] library');
  check(typeof st.version() === 'string' && st.version().startsWith('st-c/'), `version = ${st.version()}`);
  check(st.abiVersion() === 10000, `abi = ${st.abiVersion()}`);
  check(fs.existsSync(st.libraryPath), `library loaded from ${path.basename(st.libraryPath)}`);

  console.log('\n[1] component introspection');
  const components = st.App.components();
  check(components.length >= 80, `${components.length} components`);
  check(components.includes('Text'), 'Text present');
  check(components.includes('Button'), 'Button present');
  const textProps = st.App.componentProperties('Text');
  check(textProps.includes('text'), `Text has 'text' (${textProps.length} props)`);
  const switchSchema = st.App.componentSchema('Switch');
  check(switchSchema.length >= 2, `Switch schema has ${switchSchema.length} entries`);
  check(Array.isArray(st.App.componentSchema('Panel')), 'Panel schema is array (may be empty)');

  console.log('\n[2] app lifecycle');
  const app = new st.App('node-test', { headless: true, width: 1024, height: 768, title: 'node-test' });
  app.start();
  check(app.headless === true, 'headless reported');
  check(app.controlPort > 0, `control port = ${app.controlPort}`);

  console.log('\n[3] XML build');
  const xml = `
    <Column gap="8">
      <Text id="title">Hello from Node</Text>
      <Button id="ok" variant="primary" text="OK" />
    </Column>`;
  const root = app.buildXml(xml);
  check(root && root.alive, 'root built');
  check(app.buildClean, `build report clean: ${JSON.stringify(app.lastBuildReport).slice(0, 100)}`);
  app.setRoot(root);
  check(!root.alive, 'root retired after setRoot');

  console.log('\n[4] find / read / write');
  const title = app.find('#title');
  check(title !== null, "find('#title')");
  check(title.text === 'Hello from Node', `text = ${JSON.stringify(title.text)}`);
  check(title.type === 'Text', `type = ${title.type}`);

  const result = title.set({ text: 'Changed from Node' });
  check(result.changed.includes('text'), `changed = ${JSON.stringify(result.changed)}`);
  check(result.rejected.length === 0, 'no rejected');
  check(title.text === 'Changed from Node', 'text actually changed');

  const typo = title.set({ textt: 'typo' });
  check(
    typo.rejected.some((r) => r.name === 'textt' && r.reason === 'unknown_name'),
    `typo lands in rejected: ${JSON.stringify(typo.rejected)}`
  );
  check(app.find('#nope') === null, 'missing element returns null');

  console.log('\n[5] invoke');
  check(title.invoke('click') === true, 'invoke(click) ok');

  console.log('\n[6] snapshot / properties');
  const snap = title.snapshot;
  check(snap.type === 'Text', 'snapshot has type');
  check('bounds' in snap, 'snapshot has bounds');
  check(title.propertyNames.length > 0, `propertyNames has ${title.propertyNames.length}`);

  console.log('\n[7] handle lifetime');
  const temp = app.create('Text', { text: 'temp' }, 'temp');
  check(temp.alive, 'created element alive');
  check(temp.id === 'temp', `id = ${temp.id}`);
  temp.release();
  check(!temp.alive, 'released element dead');
  checkThrows(() => temp.text, StError.HANDLE, 'using released element throws');

  const moved = app.create('Text');
  const holder = app.find('#title');
  holder.addChild(moved);
  check(!moved.alive, 'child handle retired after addChild');

  console.log('\n[8] main loop (tickOnce)');
  for (let i = 1; i <= 3; i++) {
    const frame = app.tickOnce();
    check(frame === i, `tick returned frame ${frame}`);
  }
  const metrics = app.metrics;
  check(typeof metrics === 'object' && Object.keys(metrics).length > 0,
    `metrics keys = ${Object.keys(metrics).slice(0, 4).join(',')}`);

  console.log('\n[9] runBlocking');
  const ran = app.runBlocking(2, 0);
  check(ran === 2, `runBlocking(2) ran ${ran} frames`);

  console.log('\n[10] capture');
  const shotPath = app.capture();
  check(typeof shotPath === 'string' && shotPath.length > 0, `capture path = ${shotPath}`);
  if (shotPath && fs.existsSync(shotPath)) {
    const size = fs.statSync(shotPath).size;
    check(size > 0, `screenshot exists (${size} bytes)`);
    fs.unlinkSync(shotPath);
  }
  const hash1 = app.captureHash();
  const hash2 = app.captureHash();
  check(hash1.length > 0, `captureHash = ${hash1}`);
  check(hash1 === hash2, 'same frame -> same hash');

  console.log('\n[11] theme');
  app.themeMode('dark');
  app.themeMode('light');
  check(true, 'themeMode light/dark accepted');

  console.log('\n[12] error taxonomy');
  checkThrows(() => st.App.componentProperties('NoSuch__'), StError.NOT_FOUND, 'unknown component -> NOT_FOUND');

  console.log('\n[13] destroy');
  app.requestQuit();
  check(app.shouldQuit === true, 'quit flag set');
  app.destroy();
  check(true, 'destroy ok');

  console.log('\n[14] runWithTimer (non-blocking, 真要的形态)');
  const app2 = new st.App('timer-test', { headless: true });
  const frames = await new Promise((resolve, reject) => {
    let count = 0;
    const started = Date.now();
    const promise = app2.runWithTimer(60);
    // 期间事件循环必须仍然可用 —— 用 setTimeout 证明它没被卡住
    setTimeout(() => { count++; }, 20);
    setTimeout(() => { count++; app2.requestQuit(); }, 60);
    promise.then((total) => {
      check(count === 2, `setTimeout fired ${count}/2 times during runWithTimer (libuv alive)`);
      check(total > 0, `runWithTimer ran ${total} frames in ${Date.now() - started}ms`);
      resolve(total);
    }).catch(reject);
  });
  app2.destroy();
  check(frames > 0, 'runWithTimer completed');

  console.log(`\n=== ${passed} passed, ${failures.length} failed ===`);
  failures.forEach((f) => console.log(`  FAILED: ${f}`));
  process.exit(failures.length);
}

main().catch((error) => {
  console.error('FATAL:', error);
  process.exit(1);
});
