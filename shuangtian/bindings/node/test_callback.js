// 跨语言回调自测：JS 当场调宿主 Node 函数并拿到返回值。
const { App, AppOptions } = require('./shuangtian');

let passed = 0;
const failures = [];
function check(cond, what) {
  if (cond) { passed++; console.log('  [ok]   ' + what); }
  else { failures.push(what); console.log('  [FAIL] ' + what); }
}
function abbrev(text) {
  if (text === null || text === undefined) return String(text);
  const s = typeof text === 'string' ? text : JSON.stringify(text);
  return s.length <= 80 ? s : s.slice(0, 80) + '...';
}

(async () => {
  console.log('=== Node 跨语言回调自测 ===');

  console.log('\n[0] 能力声明');
  check(App.exposeSupported(), 'exposeSupported() 为真');

  const app = new App('cbtest', new AppOptions({ headless: true, enableScript: true }));

  console.log('\n[1] 注册回调');
  let counter = 0;
  app.callback('test.echo', (args) => ({ echo: JSON.parse(args) }));
  app.callback('test.count', () => { counter++; return { n: counter }; });
  check(app.callbacks().length === 2, 'callbacks() = ' + app.callbacks().join(','));

  app.setRoot(app.buildXml('<Column><Text id="label">initial</Text></Column>'));
  app.start();
  app.tickOnce();
  app.pollEvents();

  console.log('\n[2] JS 调宿主并拿到返回值');
  const echo = app.scriptEval("JSON.stringify(app.test.echo('hi', 42))");
  check(typeof echo === 'string' && echo.includes('hi'), 'eval 返回: ' + abbrev(echo));

  console.log('\n[3] 未注册的名字在 JS 侧不可见');
  check(app.scriptEval('typeof app.test.nosuch') === 'undefined',
    '未注册名字是 undefined（不存在全量轮询）');

  console.log('\n[4] 多次调用');
  counter = 0;
  for (let i = 0; i < 3; i++) app.scriptEval('app.test.count()');
  check(counter === 3, '回调被调 ' + counter + ' 次');

  console.log('\n[5] 返回 null');
  app.callback('test.null', () => null);
  check(app.scriptEval('app.test.null() === null') === true, 'null 返回被正确识别');

  console.log('\n[6] Node 异常 -> JS catch');
  app.callback('test.boom', () => { throw new Error('intentional'); });
  const caught = app.scriptEval("try { app.test.boom(); 'no-error' } catch (e) { 'caught' }");
  check(caught === 'caught', 'JS 侧 catch 到了: ' + abbrev(caught));

  console.log('\n[7] 回调里改界面（重入）');
  let sawInCallback = false;
  app.callback('test.mutate', () => {
    sawInCallback = app.inCallback();
    app.find('#label').set({ text: 'changed by node' });
    return { ok: true };
  });
  app.scriptEval('app.test.mutate()');
  app.tickOnce();
  check(sawInCallback, '回调内 inCallback() 为真');
  check(app.find('#label').text === 'changed by node', '界面被回调改动');
  check(!app.inCallback(), '回调外 inCallback() 为假');

  console.log('\n[8] 注销');
  app.removeCallback('test.echo');
  const after = app.scriptEval("try { app.test.echo('x'); 'no-error' } catch (e) { 'caught' }");
  check(after === 'caught', '注销后调用报错');

  console.log('\n[9] 大量调用稳定性');
  counter = 0;
  for (let i = 0; i < 300; i++) app.scriptEval('app.test.count()');
  app.tickOnce();
  check(counter === 300, '300 次回调全部执行（实际 ' + counter + '）');

  app.destroy();

  console.log(`\n=== ${passed} passed, ${failures.length} failed ===`);
  failures.forEach((f) => console.log('  FAILED: ' + f));
  process.exit(failures.length);
})();
