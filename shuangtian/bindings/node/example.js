// 霜天示例（Node）—— 一个入口，两种模式。
//
//   node example.js              headless：离屏渲染 → 存 PNG
//   node example.js --window     真窗口
//
// 两种模式的实现分别在 example_demo.js / example_window.js，本文件只做转发。
const { spawnSync } = require('child_process');
const path = require('path');

const isWindow = process.argv.includes('--window');
const forwarded = process.argv.slice(2).filter((arg) => arg !== '--window');
const script = isWindow ? 'example_window.js' : 'example_demo.js';

const result = spawnSync(process.execPath, [path.join(__dirname, script), ...forwarded], {
  stdio: 'inherit',
  cwd: __dirname,
});
process.exit(result.status === null ? 1 : result.status);
