#include "st/core/dynlib.hpp"

#include <utility>

namespace st::dynlib {

Library::Library(Library&& other) noexcept
    : handle_(std::exchange(other.handle_, nullptr)), error_(std::move(other.error_)) {}

auto Library::operator=(Library&& other) noexcept -> Library& {
  if (this != &other) {
    handle_ = std::exchange(other.handle_, nullptr);
    error_ = std::move(other.error_);
  }
  return *this;
}

auto file_name(std::string_view name) -> std::string {
  // 已含扩展名就原样返回：调用方给的常是完整文件名（`grammars/java.dll`）。
  const auto dot = name.rfind('.');
  const auto slash = name.find_last_of("/\\");
  if (dot != std::string_view::npos && (slash == std::string_view::npos || dot > slash)) {
    return std::string(name);
  }
#if defined(_WIN32)
  return std::string(name) + ".dll";
#elif defined(__APPLE__)
  return std::string(name) + ".dylib";
#else
  return std::string(name) + ".so";
#endif
}

}  // namespace st::dynlib
