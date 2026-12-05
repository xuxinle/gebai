// 动态库加载 —— POSIX 实现（`dlopen` / `dlsym`）。
//
// 为什么单独一个平台文件：`CONVENTIONS.md` §10 要求系统头与平台 API
// **只出现在 `platform_*` 里**。Windows 那套在 `platform_dynlib_win32.cpp`。
//
// 整个文件被 `#if !defined(_WIN32)` 包住：框架的 `src/**` 会把两个平台文件都编，
// 而 `dlfcn.h` 在 Windows 上不存在。包住后非本平台的翻译单元是空的（零符号），
// 与 `platform_memory.cpp` 同一手法。
#include "st/core/dynlib.hpp"

#if !defined(_WIN32)

#include <dlfcn.h>

#include <format>
#include <string>

namespace st::dynlib {

auto Library::symbol(const char* name) const -> void* {
  if (handle_ == nullptr || name == nullptr) return nullptr;
  ::dlerror();  // 清掉上一次的错误，否则下面会读到旧消息
  void* raw = ::dlsym(handle_, name);
  if (raw == nullptr) {
    const char* message = ::dlerror();
    error_ = std::format("库中没有符号：{}{}", name,
                         message != nullptr ? std::string("（") + message + "）" : std::string{});
    return nullptr;
  }
  return raw;
}

auto open(const std::string& path) -> Library {
  Library library;
  // `RTLD_NOW` 而不是 `RTLD_LAZY`：插件缺少依赖符号时**立刻**失败，
  // 而不是等到第一次调用才崩——错误信息离原因近得多。
  // `RTLD_LOCAL`：库里的符号不污染全局符号表（多个插件可能导出同名符号）。
  void* handle = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (handle == nullptr) {
    const char* message = ::dlerror();
    library.error_ = std::format("dlopen 失败：{}{}", path,
                                 message != nullptr ? std::string("（") + message + "）"
                                                    : std::string{});
    return library;
  }
  library.handle_ = handle;
  return library;
}

}  // namespace st::dynlib

#endif  // !defined(_WIN32)
