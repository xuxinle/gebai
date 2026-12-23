// 长文本往返自测：校验 st_element_text 在大数据下不截断、不返回垃圾。
//
// 为什么专门有这一个测试：2026-12-23 实测发现 st_element_text 有悬垂引用缺陷，
// 返回的「所需长度」是对的但内容是乱码。当时 292 项多语言回归全部漏检。
// 本测试逐字节 + CRC 校验，让这类缺陷不可能再溜过去。
//
// Node 版额外验证：原先 readWith 用固定 128 KB 缓冲，超长会**静默读回空串**。
const { App, AppOptions } = require('./shuangtian');
const zlib = require('zlib');

let passed = 0;
const failures = [];

function check(cond, what) {
  if (cond) { passed++; console.log('  [ok]   ' + what); }
  else { failures.push(what); console.log('  [FAIL] ' + what); }
}

function payload(size) {
  // 每个位置字符不同：任何偏移或损坏都会让 CRC 不符。
  const alphabet = '0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz';
  const parts = [];
  for (let i = 0; i < size; i++) parts.push(alphabet[i % alphabet.length]);
  return parts.join('');
}

function crc(text) {
  return zlib.crc32 ? zlib.crc32(Buffer.from(text, 'utf8')) : require('zlib').crc32(Buffer.from(text));
}

(async () => {
  console.log('=== 长文本往返自测（逐字节 + CRC 校验）===');

  const app = new App('longtext', new AppOptions({ headless: true }));
  app.setRoot(app.buildXml('<Column><Text id="big"></Text></Column>'));
  app.start();
  app.tickOnce();
  app.pollEvents();
  const big = app.find('#big');
  check(!!big, '元素就位');

  console.log('\n[1] 短文本基线');
  big.set({ text: 'hello' });
  check(big.text === 'hello', `短文本往返: ${JSON.stringify(big.text)}`);

  console.log('\n[2] 三档数据量（逐字节 + CRC）');
  for (const size of [1024, 128 * 1024, 256 * 1024]) {
    const expected = payload(size);
    big.set({ text: expected });
    const actual = big.text;
    const sameLen = actual.length === size;
    const sameCrc = crc(actual) === crc(expected);
    let firstDiff = -1;
    if (!(sameLen && sameCrc)) {
      const limit = Math.min(actual.length, size);
      for (let i = 0; i < limit; i++) {
        if (actual[i] !== expected[i]) { firstDiff = i; break; }
      }
    }
    check(
      sameLen && sameCrc,
      `${String(size).padStart(7)} 字节：长度 ${actual.length}/${size}` +
        (sameLen && sameCrc ? '' : ` 首个差异位置=${firstDiff}`),
    );
  }

  console.log('\n[5] 相邻元素不受影响');
  const app2 = new App('longtext2', new AppOptions({ headless: true }));
  app2.setRoot(app2.buildXml(
    '<Column><Text id="a">A</Text><Text id="b">B</Text><Text id="big2"></Text></Column>'));
  app2.start();
  app2.tickOnce();
  app2.pollEvents();
  app2.find('#big2').set({ text: payload(300 * 1024) });
  check(app2.find('#a').text === 'A', '前一个元素未被污染');
  check(app2.find('#b').text === 'B', '中间元素未被污染');
  app2.destroy();

  app.destroy();

  console.log(`\n=== ${passed} passed, ${failures.length} failed ===`);
  failures.forEach((f) => console.log('  FAILED: ' + f));
  process.exit(failures.length);
})();
