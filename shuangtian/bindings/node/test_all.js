// 霜天 Node 绑定 —— 全部自测入口。
//
// 只做编排：依次跑各组测试，汇总结果。各组文件内容不在这里，也不改动它们。
//
// 为什么不在一个文件里塞下全部断言：Node 的各组测试各自起 App、
// 各自定义 check，硬合会全局状态打架。编排式入口既省事又不碰断言。
const { spawnSync } = require('child_process');
const path = require('path');

const PARTS = [
  ['selftest', 'test.js'],
  ['events', 'test_events.js'],
  ['longtext', 'test_longtext.js'],
  ['callback', 'test_callback.js'],
  ['canvas', 'test_canvas.js'],
  ['control', 'test_stage3.js'],
  ['window', 'test_window.js'],
];

let failed = 0;
const summary = [];

for (const [name, file] of PARTS) {
  process.stdout.write(`\n── ${name} ${'─'.repeat(Math.max(0, 60 - name.length))}\n`);
  const result = spawnSync(process.execPath, [path.join(__dirname, file)], {
    stdio: 'inherit',
    cwd: __dirname,
  });
  const ok = result.status === 0;
  summary.push([name, ok]);
  if (!ok) failed += 1;
}

console.log('\n' + '='.repeat(68));
for (const [name, ok] of summary) {
  console.log(`  ${ok ? '[PASS]' : '[FAIL]'} ${name}`);
}
console.log('='.repeat(68));
console.log(failed === 0 ? '  ALL PASSED' : `  ${failed} part(s) FAILED`);
process.exit(failed);
