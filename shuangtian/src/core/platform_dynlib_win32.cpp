// 动态库加载 —— Windows 实现（`LoadLibraryW` / `GetProcAddress`）。
//
// 为什么单独一个平台文件：`CONVENTIONS.md` §10 要求系统头与平台 API
// **只出现在 `platform_*` 里**。`dynlib.cpp` 保持平台无关（只有 `.so`/`.dll` 名字推导
// 与移动语义），两套加载实现在这里与 `platform_dynlib_posix.cpp` 里。
//
// 整个文件被 `#if defined(_WIN32)` 包住：框架的 `src/**` 会把两个平台文件都编，
// 而 `<windows.h>` 在非 Windows 上不存在。包住后非本平台的翻译单元是空的（零符号）。
#include "st/core/dynlib.hpp"

#if defined(_WIN32)

#include <windows.h>

#include <format>
#include <string>

namespace st::dynlib {
namespace {

/// UTF-8 → UTF-16。`LoadLibraryA` 按 **ANSI** 解释路径，中文/日文目录必坏，
/// 所以一律走宽字符 API。
[[nodiscard]] auto to_wide(std::string_view utf8) -> std::wstring {
  if (utf8.empty()) return {};
  const int needed = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(),
                                           static_cast<int>(utf8.size()), nullptr, 0);
  if (needed <= 0) return {};
  std::wstring out(static_cast<std::size_t>(needed), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
  return out;
}

}  // namespace

auto Library::symbol(const char* name) const -> void* {
  if (handle_ == nullptr || name == nullptr) return nullptr;
  // `FARPROC` → `void*` 走 `reinterpret_cast` 中转：MSVC 下直接转函数指针会触发
  // `-Wcast-function-type` 风格告警（与 `platform_d3d11.cpp` 同一处理）。
  const FARPROC raw = ::GetProcAddress(static_cast<HMODULE>(handle_), name);
  if (raw == nullptr) {
    error_ = std::string("库中没有符号：") + name;
    return nullptr;
  }
  return reinterpret_cast<void*>(raw);
}

auto open(const std::string& path) -> Library {
  Library library;
  const std::wstring wide = to_wide(path);
  HMODULE module = ::LoadLibraryW(wide.c_str());
  if (module == nullptr) {
    library.error_ = std::format("LoadLibrary 失败（错误码 {}）：{}", ::GetLastError(), path);
    return library;
  }
  library.handle_ = module;
  return library;
}

}  // namespace st::dynlib

#endif  // defined(_WIN32)
