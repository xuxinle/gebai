/// wasm SIMD128 快路径的**在 wasm 里跑**的自验探针（WASI command）。
///
/// ## 为什么需要它
///
/// `st test simd_` 在宿主跑（x86 的 SSE2/AVX2 路径）；而 `src/raster/simd.cpp` 的
/// **wasm SIMD128 分支**只有真在 wasm 里编译+运行才能验到。宿主的测试二进制
/// 根本编不到那段 `#if ST_SIMD_WASM`，所以「宿主 13 passed」**证明不了** wasm 慢路径正确。
///
/// 本探针在 wasm 里（`-msimd128` 开、`__wasm_simd128__` 定义）对 simd.hpp 的每个
/// 整行原语做「**与独立标量参考逐像素一致**」的断言，失败就非 0 退出。
/// 参考实现是照 `tests/raster_simd_test.cpp` 的 reference 抄的独立一份（不共用代码，
/// 否则「同错同对」测不出东西）。
///
/// 跑法：
///   st build wasm_simd_check --toolchain=wasm
///   st run   wasm_simd_check --toolchain=wasm
/// 期望 stdout 末行 `wasm_simd_check: ok <N> assertions`。

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "st/raster/simd.hpp"

namespace {

// lint-allow: L8 探针的进程级计数器（单入口 main，无上下文可传；wasm 单线程）
int g_failures = 0;
std::int64_t g_checks = 0;

void check(bool condition, const char* what) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

// —— 独立标量参考（照 tests/raster_simd_test.cpp 抄；不要与 simd.cpp 共用实现）——

std::uint32_t ref_scale(std::uint32_t x, std::uint32_t n) { return (x * n + 127U) / 255U; }

std::uint32_t ref_blend(std::uint32_t dst, std::uint32_t src, std::uint32_t alpha) {
  const auto ch = [](std::uint32_t p, unsigned shift) { return (p >> shift) & 0xFFU; };
  const std::uint32_t sa = ref_scale(ch(src, 0), alpha);
  if (sa == 0U) return dst;
  const std::uint32_t inv = 255U - sa;
  const auto over = [inv](std::uint32_t s, std::uint32_t d) { return s + (d * inv + 127U) / 255U; };
  return (over(ref_scale(ch(src, 24), alpha), ch(dst, 24)) << 24U) |
         (over(ref_scale(ch(src, 16), alpha), ch(dst, 16)) << 16U) |
         (over(ref_scale(ch(src, 8), alpha), ch(dst, 8)) << 8U) |
         over(sa, ch(dst, 0));
}

std::uint32_t ref_over(std::uint32_t dst, std::uint32_t src) {
  const auto ch = [](std::uint32_t p, unsigned shift) { return (p >> shift) & 0xFFU; };
  const std::uint32_t sa = ch(src, 0);
  if (sa == 0U) return dst;
  const std::uint32_t inv = 255U - sa;
  const auto over = [inv](std::uint32_t s, std::uint32_t d) { return s + (d * inv + 127U) / 255U; };
  return (over(ch(src, 24), ch(dst, 24)) << 24U) | (over(ch(src, 16), ch(dst, 16)) << 16U) |
         (over(ch(src, 8), ch(dst, 8)) << 8U) | over(sa, ch(dst, 0));
}

std::uint32_t ref_tint_over(std::uint32_t dst, std::uint32_t premul_color,
                            std::uint32_t mask_alpha) {
  if (mask_alpha == 0U) return dst;
  const auto ch = [](std::uint32_t p, unsigned shift) { return (p >> shift) & 0xFFU; };
  const auto scale = [mask_alpha](std::uint32_t v) { return (v * mask_alpha + 127U) / 255U; };
  const std::uint32_t r = scale(ch(premul_color, 24));
  const std::uint32_t g = scale(ch(premul_color, 16));
  const std::uint32_t b = scale(ch(premul_color, 8));
  const std::uint32_t sa = scale(ch(premul_color, 0));
  const std::uint32_t inv = 255U - sa;
  const auto over = [inv](std::uint32_t s, std::uint32_t d) { return s + (d * inv + 127U) / 255U; };
  return (over(r, ch(dst, 24)) << 24U) | (over(g, ch(dst, 16)) << 16U) |
         (over(b, ch(dst, 8)) << 8U) | over(sa, ch(dst, 0));
}

/// 合法预乘像素行（每通道 ≤ alpha，与 raster_simd_test 同一构造法）。
std::vector<std::uint32_t> make_row(std::size_t count, std::uint32_t seed) {
  std::vector<std::uint32_t> row(count);
  for (std::size_t i = 0; i < count; ++i) {
    const std::uint32_t raw = seed ^ (static_cast<std::uint32_t>(i) * 0x9E3779B9U);
    const std::uint32_t alpha = raw & 0xFFU;
    const auto clamp = [alpha](std::uint32_t v) { return v < alpha ? v : alpha; };
    row[i] = (clamp((raw >> 24) & 0xFFU) << 24U) | (clamp((raw >> 16) & 0xFFU) << 16U) |
             (clamp((raw >> 8) & 0xFFU) << 8U) | alpha;
  }
  return row;
}

}  // namespace

auto main() -> int {
  constexpr std::size_t kLengths[] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 33, 64, 100};
  constexpr std::uint32_t kFill = 0xAABBCCFFU;
  constexpr std::uint32_t kSource = 0x20304040U;  // 合法预乘

  // ① fill_row：全像素等于常值
  for (const std::size_t n : kLengths) {
    std::vector<std::uint32_t> row(n, 0x12345678U);
    st::raster::simd::fill_row(row.data(), n, kFill);
    for (std::size_t i = 0; i < n; ++i) check(row[i] == kFill, "fill_row");
  }

  // ② blend_row：(source × alpha) over dst，逐像素对参考
  for (const std::uint32_t alpha : {0U, 1U, 64U, 128U, 254U, 255U}) {
    for (const std::size_t n : kLengths) {
      std::vector<std::uint32_t> actual = make_row(n, 0x55AA5501U);
      const std::vector<std::uint32_t> base = actual;
      st::raster::simd::blend_row(actual.data(), n, kSource, static_cast<std::uint8_t>(alpha));
      for (std::size_t i = 0; i < n; ++i) {
        check(actual[i] == ref_blend(base[i], kSource, alpha), "blend_row");
      }
    }
  }

  // ③ over_row：每像素各自源色 over dst（两侧预乘）
  for (const std::size_t n : kLengths) {
    std::vector<std::uint32_t> dst = make_row(n, 0xC0FFEE01U);
    const std::vector<std::uint32_t> src = make_row(n, 0x13579B02U);
    const std::vector<std::uint32_t> base = dst;
    st::raster::simd::over_row(dst.data(), src.data(), n);
    for (std::size_t i = 0; i < n; ++i) check(dst[i] == ref_over(base[i], src[i]), "over_row");
  }

  // ④ erase_row：常量 alpha 置为预乘值（语义 = fill_row(dst, n, alpha)）
  for (const std::uint32_t alpha : {1U, 64U, 255U}) {
    for (const std::size_t n : kLengths) {
      std::vector<std::uint32_t> row(n, 0xFFFFFFFFU);
      st::raster::simd::erase_row(row.data(), n, static_cast<std::uint8_t>(alpha));
      for (std::size_t i = 0; i < n; ++i) check(row[i] == alpha, "erase_row");
    }
  }

  // ⑤ convert_rgba_to_xrgb_row：((p >> 8) & 0xFFFFFF) | 0xFF000000
  for (const std::size_t n : kLengths) {
    std::vector<std::uint32_t> src = make_row(n, 0x0BADC0DEU);
    std::vector<std::uint32_t> dst(n, 0U);
    const std::vector<std::uint32_t> base = src;
    st::raster::simd::convert_rgba_to_xrgb_row(dst.data(), src.data(), n);
    for (std::size_t i = 0; i < n; ++i) {
      check(dst[i] == (((base[i] >> 8U) & 0x00FFFFFFU) | 0xFF000000U), "convert_rgba_to_xrgb");
    }
  }

  // ⑥ rotate_bgra_row：(p >> 8) | (p << 24)
  for (const std::size_t n : kLengths) {
    std::vector<std::uint32_t> src = make_row(n, 0x76543210U);
    std::vector<std::uint32_t> dst(n, 0U);
    const std::vector<std::uint32_t> base = src;
    st::raster::simd::rotate_bgra_row(dst.data(), src.data(), n);
    for (std::size_t i = 0; i < n; ++i) {
      check(dst[i] == ((base[i] >> 8U) | (base[i] << 24U)), "rotate_bgra_row");
    }
  }

  // ⑦ tint_over_row：遮罩 alpha 调染 premul_color 后 over dst
  for (const std::uint32_t color : {0x00FF00FFU, 0xFFFFFFFFU, 0x80402080U, 0x10203040U}) {
    for (const std::size_t n : kLengths) {
      std::vector<std::uint32_t> dst = make_row(n, 0xFACEB00CU);
      // 遮罩像素的**契约**是「白色预乘」（r=g=b=a，只有低字节有信息）——见 simd.hpp 的
      // tint_over_row 注释与 tests/raster_simd_test.cpp 的造法。普通彩色 mask 不是契约输入。
      std::vector<std::uint32_t> mask(n);
      for (std::size_t i = 0; i < n; ++i) {
        const std::uint32_t a = (0x2545F491U + static_cast<std::uint32_t>(i) * 37U) & 0xFFU;
        mask[i] = (a << 24U) | (a << 16U) | (a << 8U) | a;
      }
      const std::vector<std::uint32_t> base = dst;
      st::raster::simd::tint_over_row(dst.data(), mask.data(), n, color);
      for (std::size_t i = 0; i < n; ++i) {
        const std::uint32_t want = ref_tint_over(base[i], color, mask[i] & 0xFFU);
        if (dst[i] != want && g_failures < 5) {
          std::fprintf(stderr, "tint mismatch n=%zu i=%zu color=%08X dst=%08X mask=%08X got=%08X want=%08X\n",
                       n, i, color, base[i], mask[i] & 0xFFU, dst[i], want);
        }
        check(dst[i] == want, "tint_over_row");
      }
    }
  }

  std::printf("wasm_simd_check: backend=%s checks=%lld failures=%d\n",
              st::raster::simd::backend(), static_cast<long long>(g_checks),  // lint-allow: L17 printf 的 %lld 需要 long long
              g_failures);
  if (g_failures != 0) {
    std::printf("wasm_simd_check: FAILED\n");
    return 1;
  }
  std::printf("wasm_simd_check: ok %lld assertions\n",
              static_cast<long long>(g_checks));  // lint-allow: L17 printf 的 %lld 需要 long long
  return 0;
}
