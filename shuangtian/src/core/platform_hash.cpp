/// Windows CNG（BCrypt）的 SHA-256 单点封装——`st::hash` 的**平台加速**实现。
///
/// ## 为何在这个文件里（而不是 `hash.cpp`）
///
/// `hash.cpp` 是平台无关层：它只认识 `std::span<std::uint8_t>`。而 CNG 需要
/// `<windows.h>` / `<bcrypt.h>` 与 `DWORD` / `BCRYPT_*` 这些系统类型——按
/// `CONVENTIONS.md` §10 第 1 条，系统头与平台 API **只能**出现在 `platform_*` 里。
///
/// ## 为何要它
///
/// 框架自带的 `Sha256` 是可移植实现，实测 267 MB/s；CNG 走 SHA-NI 到 **1777 MB/s**
/// （6.6 倍）。指纹路径对付的是 259MB 的可执行体，差这 6 倍就是 1s 与 150ms 的区别。
///
/// ## 失败语义
///
/// 这是**指纹判定**，不是安全边界：任何一步失败（算法不可用、对象长度取不到）都
/// 返回空 `optional`，由调用方回退框架实现——只影响速度，不影响正确性。
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#if defined(_WIN32)
// `windows.h` 默认把 `min`/`max` 定义成宏：一旦带上，`std::min`/`std::max` 的调用点
// 会以「C2589 非法标记」报错，与真正原因相隔很远。
#define NOMINMAX 1
#include <windows.h>
#include <bcrypt.h>
#endif

#include "st/core/hash.hpp"

namespace st::hash {
namespace {

#if defined(_WIN32)
/// 取一个 `DWORD` 属性。
///
/// `BCryptGetProperty` 的签名要 `PUCHAR`（字节缓冲），而语义上是「一个 DWORD」。
/// 惯例写法 `reinterpret_cast<PUCHAR>(&dword)` 在本仓库禁用（L6）：类型双关在
/// 别名规则与不同编译器下都不是良定义。改成**先读字节再按小端拼**——
/// 这正是系统真正写入的字节序（Win32 均为小端），且零双关。
auto query_dword(BCRYPT_ALG_HANDLE algorithm, LPCWSTR property) -> DWORD {
  std::uint8_t raw[sizeof(DWORD)]{};
  DWORD written = 0;
  if (BCryptGetProperty(algorithm, property, raw, sizeof(raw), &written, 0) != 0) return 0;
  DWORD value = 0;
  for (std::size_t index = 0; index < sizeof(DWORD); ++index) {
    value |= static_cast<DWORD>(raw[index]) << (index * 8U);
  }
  return value;
}
#endif

}  // namespace

auto platform_sha256_head8(std::span<const std::uint8_t> data) noexcept
    -> std::optional<std::array<std::uint8_t, 8>> {
#if defined(_WIN32)
  // 开算法 → 建哈希 → 喂数据 → 取摘要。
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) {
    return std::nullopt;
  }
  // 查询必须在成功开句柄之后、建哈希之前（对象长度因实现而异）。
  const DWORD object_size = query_dword(algorithm, BCRYPT_OBJECT_LENGTH);
  const DWORD hash_size = query_dword(algorithm, BCRYPT_HASH_LENGTH);
  std::optional<std::array<std::uint8_t, 8>> head{};
  if (object_size != 0 && hash_size >= 8) {
    std::vector<std::uint8_t> object(object_size);
    std::vector<std::uint8_t> digest(hash_size);
    BCRYPT_HASH_HANDLE handle = nullptr;
    if (BCryptCreateHash(algorithm, &handle, object.data(), object_size, nullptr, 0, 0) == 0) {
      // 长度超过 ULONG 的缓冲区（>4GB）不现实；截断上限如实取整即可。
      const ULONG length = static_cast<ULONG>(data.size());
      // `BCryptHashData` 的入参是 `PUCHAR`（可写指针），而它并不修改数据——
      // 这是 Win32 API 的历史签名（没有 `const` 版本），不是我们要写的意图。
      // 用可写副本喂进去，避免对调用方的只读数据做去 const。
      std::vector<std::uint8_t> copy(data.begin(), data.end());
      const bool fed = BCryptHashData(handle, copy.data(), length, 0) == 0;
      const bool finished = fed && BCryptFinishHash(handle, digest.data(), hash_size, 0) == 0;
      BCryptDestroyHash(handle);
      if (finished) {
        std::array<std::uint8_t, 8> bytes{};
        for (std::size_t index = 0; index < 8; ++index) bytes[index] = digest[index];
        head = bytes;
      }
    }
  }
  BCryptCloseAlgorithmProvider(algorithm, 0);
  return head;
#else
  // 非 Windows：没有平台加速，由调用方回退框架的可移植实现。
  (void)data;
  return std::nullopt;
#endif
}

}  // namespace st::hash
