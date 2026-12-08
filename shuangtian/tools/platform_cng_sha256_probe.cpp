// 验证 Windows CNG（BCrypt）的 SHA-256 速度：框架自实现是 267MB/s，CNG 走 SHA-NI 应该快得多
//
// 平台探针：`windows.h` / `bcrypt.h` 与 Win32 类型（`DWORD` / `NTSTATUS`）在这里是
// 系统 ABI 的如实声明，文件按平台层约定命名（`platform_` 前缀，见 CONVENTIONS §10 第 1 条）。
#define NOMINMAX 1
#include <windows.h>
#include <bcrypt.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "st/core/fs.hpp"

#pragma comment(lib, "bcrypt.lib")

namespace {
using Clock = std::chrono::steady_clock;
double ms_since(Clock::time_point t0) {
  return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

/// 取 CNG 属性到 `DWORD`。
///
/// `BCryptGetProperty` 的签名要求 `PUCHAR`（字节缓冲），而这里语义上是「一个 DWORD」。
/// 用 `PUCHAR` 直接指 `DWORD` 属于类型双关——Win32 的惯例写法，但在本仓库是禁用的
/// 位级重解释（L6）。改成**先读进字节数组再按小端拼**：无别名问题、跨编译器一致，
/// 而且这正是系统真正写入的字节序。
auto query_dword(BCRYPT_ALG_HANDLE alg, LPCWSTR property) -> DWORD {
  std::uint8_t buffer[sizeof(DWORD)]{};
  DWORD written = 0;
  if (BCryptGetProperty(alg, property, buffer, sizeof(buffer), &written, 0) != 0) return 0;
  DWORD value = 0;
  for (std::size_t index = 0; index < sizeof(DWORD); ++index) {
    value |= static_cast<DWORD>(buffer[index]) << (index * 8U);
  }
  return value;
}
}  // namespace

int main(int argc, char** argv) {
  const std::string path = argc > 1 ? argv[1]
                                    : "D:/code/gebai-pro/packages/desktop/dist/gebai.exe";
  auto bytes = st::fs::read_bytes(path);
  if (!bytes) {
    std::printf("读失败\n");
    return 1;
  }
  std::printf("文件 %.1f MB\n\n", static_cast<double>(bytes->size()) / 1048576.0);

  BCRYPT_ALG_HANDLE alg = nullptr;
  NTSTATUS status = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
  if (status != 0) {
    std::printf("BCryptOpenAlgorithmProvider 失败: 0x%08X\n", static_cast<unsigned int>(status));
    return 1;
  }

  const DWORD obj_size = query_dword(alg, BCRYPT_OBJECT_LENGTH);
  const DWORD hash_size = query_dword(alg, BCRYPT_HASH_LENGTH);
  if (obj_size == 0 || hash_size == 0) {
    std::printf("取 CNG 属性失败\n");
    BCryptCloseAlgorithmProvider(alg, 0);
    return 1;
  }

  std::vector<UCHAR> obj(obj_size);
  std::vector<UCHAR> digest(hash_size);

  auto t0 = Clock::now();
  BCRYPT_HASH_HANDLE hash = nullptr;
  BCryptCreateHash(alg, &hash, obj.data(), obj_size, nullptr, 0, 0);
  BCryptHashData(hash, bytes->data(), static_cast<ULONG>(bytes->size()), 0);
  BCryptFinishHash(hash, digest.data(), hash_size, 0);
  BCryptDestroyHash(hash);
  const double cng_ms = ms_since(t0);

  std::printf("CNG SHA-256: %8.1f ms  => ", cng_ms);
  for (DWORD i = 0; i < hash_size && i < 8; ++i) std::printf("%02x", digest[i]);
  std::printf("…\n");
  std::printf("吞吐 %.0f MB/s\n", (static_cast<double>(bytes->size()) / 1048576.0) /
                                     (cng_ms / 1000.0));

  BCryptCloseAlgorithmProvider(alg, 0);
  return 0;
}
