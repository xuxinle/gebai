/// 霜天 wasm 模块的 Node WASI 运行器（最小、零依赖）。
///
/// 用法：node --experimental-wasi-unstable-preview1 tools/wasm_run.mjs <module.wasm> [out.bin]
///
/// 职责：起一个 WASI preview1 实例、把模块的 stdout 重定向到 out.bin（或继承终端），
/// 运行到退出。stderr 透传（模块自己的进度/错误消息）。
/// 这是「霜天 wasm」验证链路的最后一环（构建 -> 运行 -> 产物字节）。
import { WASI } from 'node:wasi';
import { readFile } from 'node:fs/promises';
import { createWriteStream } from 'node:fs';

const [, , modulePath, outPath] = process.argv;
if (!modulePath) {
  console.error('用法: node --experimental-wasi-unstable-preview1 tools/wasm_run.mjs <module.wasm> [out.bin]');
  process.exit(2);
}

let outStream;
let outFd = process.stdout.fd;
if (outPath) {
  outStream = createWriteStream(outPath);
  await new Promise((resolve, reject) => {
    outStream.on('open', () => resolve()).on('error', reject);
  });
  outFd = outStream.fd;
}

const wasi = new WASI({
  version: 'preview1',
  // 模块自己的 argv 与宿主传给它的一模一样（wasm 程序读 argv[1] 能看到 out.bin 之类）
  args: process.argv.slice(2),
  env: {},
  stdout: outFd,
  stderr: process.stderr.fd,
});
const bytes = await readFile(modulePath);
const wasm = await WebAssembly.compile(bytes);
const instance = await WebAssembly.instantiate(wasm, { wasi_snapshot_preview1: wasi.wasiImport });
try {
  wasi.start(instance);
} catch (error) {
  console.error('运行失败:', error?.message ?? error);
  process.exitCode = 1;
} finally {
  if (outStream) outStream.close();
}
