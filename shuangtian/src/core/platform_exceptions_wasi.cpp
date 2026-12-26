// 平台边界：WASI（WebAssembly）无异常运行时——给 `-fexceptions`（clang 默认）下
// 标准库头里**会产生引用**的 C++ ABI 异常入口补上定义。
//
// ## 为什么需要它（2026-01 实测）
//
// wasi-sdk 的 libc++abi 是 **noeh** 构建（`lib/wasm32-wasip1/noeh/libc++abi.a`）：
// 没有 `__cxa_allocate_exception` / `__cxa_throw`，也没有 `_Unwind_*` 那一套
// （WASI preview1 没有信号/栈展开，wasm-exceptions 在 Node 20 里还加载不了）。
// 而用 clang 编译 C++（不带 `-fno-exceptions`）时，libc++ 头里的规范路径
// （`vector::__throw_length_error` 等）**会生成对这两个符号的引用**——哪怕代码
// 从没 `throw` 过、从没走到那条路径。链接于是失败：
//
//   wasm-ld: error: ... undefined symbol: __cxa_allocate_exception
//   wasm-ld: error: ... undefined symbol: __cxa_throw
//
// 两个办法：① 全框架编译加 `-fno-exceptions`（那要改 60+ 处 `try/catch`）；
// ② 给这两个入口提供**等价 `std::terminate` 语义**的定义。框架本身禁 `throw`
// （CONVENTIONS R10，lint L5）——真的走到这里说明是标准库越界/内存耗尽，
// 与 `std::terminate` 本来就该发生的行为一致。选 ②：零源码改动、零功能差异。
//
// ## 语义
//
// `__cxa_allocate_exception` 只是分配异常对象（内存），照常 `malloc`；
// `__cxa_free_exception` 释放它；`__cxa_throw` 恒 abort（Linux 上用 abort 表达 terminate）。
// 编译只在 `__wasi__` 下生效：其它平台有自己的 libstdc++/libc++abi 真实现。

#include <cstddef>
#include <cstdlib>

#if defined(__wasi__) && defined(__cpp_exceptions)

extern "C" {

/// 分配异常对象（真实现返回用内存，由 `__cxa_throw` 负责销毁）。
/// L1 豁免：这是 C++ ABI 的 C 接口（`extern "C"`），签名与语义均由 ABI 规定，
/// 不能用 RAII 包装（调用方是编译器生成的代码）。
void* __cxa_allocate_exception(std::size_t size) noexcept {
  return std::malloc(size);  // lint-allow: L1 C++ ABI 边界（编译器生成的调用方）
}

/// 释放异常对象（与 `__cxa_allocate_exception` 对称）。
void __cxa_free_exception(void* thrown_object) noexcept {
  std::free(thrown_object);  // lint-allow: L1 C++ ABI 边界（与上调配对）
}

/// 抛出异常。真实现走栈展开；这里直接终止（WASI 无 EH 运行时，等价 std::terminate）。
[[noreturn]] void __cxa_throw(void* /*thrown_object*/, void* /*tinfo*/,
                               void (* /*dest*/)(void*)) {
  std::abort();
}

}  // extern "C"

#endif  // defined(__wasi__) && defined(__cpp_exceptions)
