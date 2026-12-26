// SIMD 边界：本文件是 CONVENTIONS §2 禁令（指针运算/R6 reinterpret_cast）的受控例外——
// 仅对 `std::uint32_t*` 行缓冲做定长向量访存，所有访存由调用方保证行内边界。
#include "st/raster/simd.hpp"

#include <algorithm>
#include <array>
#include <cstring>

// x86-64 判定：MSVC 不定义 `__SSE2__`/`__x86_64__`（实测 cl 的预定义宏表）——
// 漏掉 `_M_X64` 会让整个 MSVC 构建**静默退化到 scalar**（基线上就这么发了好久，
// 由 backend() 能力自报测试抓出）。x64 平台基线即保证 SSE2。
#if defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
// `_mm_shuffle_epi8` 是 **SSSE3**，不在 `<emmintrin.h>`（SSE2）里。
// 之前靠 PCH 传递包含 `<immintrin.h>` 才编过——一旦不加载 PCH（或 MSVC 路径）
// 就会报 "_mm_shuffle_epi8 was not declared"。显式包含才是稳的。
#include <tmmintrin.h>
#define ST_SIMD_X86 1
#else
#define ST_SIMD_X86 0
#endif

// AVX2：运行时检测（__cpuid），编译期只在指令集可用时启用（MSVC /arch 不强制全局开）。
// 语义与 SSE2/标量路径逐像素一致（tests/raster_simd_test.cpp 三路对齐断言）。
#if ST_SIMD_X86 && (defined(__AVX2__) || defined(_MSC_VER))
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#define ST_SIMD_AVX2 1
#else
#define ST_SIMD_AVX2 0
#endif

// WASM SIMD128（固定宽度 128 位 = 4×u32 / 8×u16 / 16×u8）：指令集是 wasm 核心的一部分，
// 无需运行时检测（build 时 `-msimd128` 开则必然可用；未开时 `__wasm_simd128__` 未定义）。
//
// ⚠ 不用 `#if defined(__wasm__)` 做开关，而用 `__wasm_simd128__`：
// 不开 `-msimd128` 时 `wasm_simd128.h` 里的内建函数无法编译（builtin 不可用）。
// 与 x86 的 `ST_SIMD_X86`（编译期降级）同哲学：没打开就把这条路降到 scalar。
#if defined(__wasm_simd128__)
#include <wasm_simd128.h>
#define ST_SIMD_WASM 1
#else
#define ST_SIMD_WASM 0
#endif

namespace st::raster::simd {
namespace {

#if ST_SIMD_X86
/// 每通道 (v * a + 127) / 255 的向量近似（v,a ≤ 255，不溢出 16 位）。
[[nodiscard]] inline auto scale_255(__m128i value, __m128i alpha) noexcept -> __m128i {
  // 精确除 255：(x * 0x8081) >> 23——对全部 16 位 x 零误差（穷举验证）。
  // 旧实现 (t + (t>>8)) >> 8 在 65536 种输入里有 128 个 off-by-one，与标量参考
  // 不一致；由 tests/raster_simd_test.cpp 的「SIMD 逐像素等于标量」断言抓出。
  const __m128i rounded = _mm_add_epi16(_mm_mullo_epi16(value, alpha), _mm_set1_epi16(127));
  return _mm_srli_epi16(_mm_mulhi_epu16(rounded, _mm_set1_epi16(static_cast<short>(0x8081))), 7);
}

[[nodiscard]] inline auto low_lanes(std::uint32_t premultiplied) noexcept -> __m128i {
  return _mm_and_si128(_mm_set1_epi32(static_cast<int>(premultiplied)), _mm_set1_epi16(0x00FF));
}

[[nodiscard]] inline auto high_lanes(std::uint32_t premultiplied) noexcept -> __m128i {
  return _mm_and_si128(_mm_srli_epi16(_mm_set1_epi32(static_cast<int>(premultiplied)), 8),
                       _mm_set1_epi16(0x00FF));
}
#endif

#if ST_SIMD_AVX2
/// AVX2 版 16 通道并行 (v * a + 127) / 255（v,a ≤ 255，16 位 lane 不溢出）。
/// 精确除 255 公式同 SSE2 版：mulhi(t, 0x8081) >> 7。
[[nodiscard]] inline auto scale_255_avx(__m256i value, __m256i alpha) noexcept -> __m256i {
  const __m256i rounded = _mm256_add_epi16(_mm256_mullo_epi16(value, alpha), _mm256_set1_epi16(127));
  return _mm256_srli_epi16(_mm256_mulhi_epu16(rounded, _mm256_set1_epi16(static_cast<short>(0x8081))), 7);
}

[[nodiscard]] inline auto low_lanes_avx(std::uint32_t premultiplied) noexcept -> __m256i {
  return _mm256_and_si256(_mm256_set1_epi32(static_cast<int>(premultiplied)),
                          _mm256_set1_epi16(0x00FF));
}

[[nodiscard]] inline auto high_lanes_avx(std::uint32_t premultiplied) noexcept -> __m256i {
  return _mm256_and_si256(_mm256_srli_epi16(_mm256_set1_epi32(static_cast<int>(premultiplied)), 8),
                          _mm256_set1_epi16(0x00FF));
}

/// CPU 是否支持 AVX2（首次调用缓存，进程生命周期内不变）。
[[nodiscard]] auto cpu_has_avx2() noexcept -> bool {
#if defined(_MSC_VER)
  static const bool supported = [] {
    std::array<int, 4> cpuinfo1{};
    std::array<int, 4> cpuinfo7{};
    __cpuid(cpuinfo1.data(), 1);
    const bool os_xsave = (cpuinfo1[2] & (1 << 27)) != 0;
    const bool avx = (cpuinfo1[2] & (1 << 28)) != 0;
    if (!os_xsave || !avx) return false;
    // OSXSAVE 后还要确认操作系统真的在上下文切换里保存 YMM（否则用 AVX 即崩）。
    std::uint64_t xcr0 = 0;
    xcr0 = static_cast<std::uint64_t>(_xgetbv(0));
    if ((xcr0 & 0x6) != 0x6) return false;
    __cpuidex(cpuinfo7.data(), 7, 0);
    return (cpuinfo7[1] & (1 << 5)) != 0;  // EBX.AVX2
  }();
  return supported;
#else
  // GCC/Clang：内建已含 OS YMM 状态检查（等价于上方的 CPUID+XGETBV 序列）。
  return __builtin_cpu_supports("avx2") != 0;
#endif
}
#endif

#if ST_SIMD_WASM
/// wasm SIMD128 版每通道 `(v * a + 127) / 255`（八路 16 位并行）。
///
/// ## 为何不能用 x86 的公式 `mulhi(t, 0x8081) >> 7`
///
/// wasm SIMD 没有 `mulhi_epu16`（`i16x8_mul` 只给低 16 位）。所以改用另一个
/// **穷举验证过**的精确等价式：`floor(t / 255) == (t + 1 + (t >> 8)) >> 8`
/// （对 t ∈ [0, 65152] 零误差——穷举范围就是 t = v·a + 127 的取值域，
/// 见 docs/wasm.md §4.2 的验证记录）。
///
/// ⚠ 不能写成 `(t + (t >> 8)) >> 8`：那个值在 65536 个输入里有 128 个 off-by-one
/// （本文件上方的 x86 注释记的正是那个坑，所以这里不能“看图写话”地顺手简化）。
[[nodiscard]] inline auto scale_255_wasm(v128_t value, v128_t alpha) noexcept -> v128_t {
  const v128_t rounded = wasm_i16x8_add(wasm_i16x8_mul(value, alpha), wasm_u16x8_splat(127));
  const v128_t plus_one =
      wasm_i16x8_add(wasm_i16x8_add(rounded, wasm_u16x8_splat(1)), wasm_u16x8_shr(rounded, 8));
  return wasm_u16x8_shr(plus_one, 8);
}

/// 把常量预乘色拆成低字节 / 高字节各一份的 16 位 lane（与 x86 的 low_lanes/high_lanes 同形）。
[[nodiscard]] inline auto low_lanes_wasm(std::uint32_t premultiplied) noexcept -> v128_t {
  return wasm_v128_and(wasm_i32x4_splat(static_cast<std::int32_t>(premultiplied)),
                       wasm_u16x8_splat(0x00FF));
}

[[nodiscard]] inline auto high_lanes_wasm(std::uint32_t premultiplied) noexcept -> v128_t {
  return wasm_v128_and(wasm_u16x8_shr(wasm_i32x4_splat(static_cast<std::int32_t>(premultiplied)), 8),
                       wasm_u16x8_splat(0x00FF));
}
#endif  // ST_SIMD_WASM

[[nodiscard]] constexpr auto channel(std::uint32_t pixel, unsigned shift) noexcept
    -> std::uint32_t {
  return (pixel >> shift) & 0xFFU;
}

[[nodiscard]] constexpr auto pack(std::uint32_t red, std::uint32_t green, std::uint32_t blue,
                                  std::uint32_t alpha) noexcept -> std::uint32_t {
  return (red << 24U) | (green << 16U) | (blue << 8U) | alpha;
}

[[nodiscard]] auto blend_scalar(std::uint32_t dst, std::uint32_t src, std::uint32_t alpha) noexcept
    -> std::uint32_t {
  const auto scale = [alpha](std::uint32_t value) noexcept -> std::uint32_t {
    return (value * alpha + 127U) / 255U;
  };
  const std::uint32_t sa = scale(channel(src, 0));
  if (sa == 0U) return dst;
  const std::uint32_t inverse = 255U - sa;
  const auto over = [inverse](std::uint32_t source, std::uint32_t destination) noexcept {
    return source + (destination * inverse + 127U) / 255U;
  };
  return pack(over(scale(channel(src, 24)), channel(dst, 24)),
              over(scale(channel(src, 16)), channel(dst, 16)),
              over(scale(channel(src, 8)), channel(dst, 8)), over(sa, channel(dst, 0)));
}

/// 逐像素预乘 `src-over` 的标量参考实现（`over_row` 的三路基准，语义即它的契约）。
///
/// **用无除法等价式**：`(x * n + 127) / 255` → `((x * n + 128) * 257) >> 16`。
///
/// 为何重要：本函数每像素本来要做 **4 次整数除法**，而 x86 整数除法是 20~40 周期/次。
/// 在长行上这笔成本被带宽掩盖，但**短行摊不开**：实测长 1~6 时是长 512 的
/// **11~20 倍 ns/px**（`tools/simd_short_row_probe.cpp`），而圆角控件每行只有几像素、
/// 卡片类小形状（96×32 r6）整体就在这一档——那是界面里最常见的形状。
///
/// 等价性：`(x*n+127)/255 == ((x*n+128)*257)>>16` 对 `x∈[0,255]、n∈[0,255]`
/// **穷举验证一致**（65536 组，`tools/mul255_equiv_probe.cpp`）。
///
/// 为何不是 `x*n/255` 后再补：那会把“向上取整”丢掉，半透明像素系统性偏暗。
[[nodiscard]] auto over_scalar(std::uint32_t dst, std::uint32_t src) noexcept -> std::uint32_t {
  const std::uint32_t source_alpha = src & 0xFFU;
  if (source_alpha == 0U) return dst;
  const std::uint32_t inverse = 255U - source_alpha;
  const auto over = [inverse](std::uint32_t source, std::uint32_t destination) noexcept {
    return source + (((destination * inverse + 128U) * 257U) >> 16U);
  };
  return pack(over(channel(src, 24), channel(dst, 24)),
              over(channel(src, 16), channel(dst, 16)),
              over(channel(src, 8), channel(dst, 8)),
              over(source_alpha, channel(dst, 0)));
}

/// 逐像素「按遮罩 alpha 调染预乘色再 over」的标量参考（`tint_over_row` 的三路基准）。
///
/// 量化口径与 SIMD 路径同式：`tinted_c = (c × a + 127) / 255`（精确除法，
/// 16 位不溢出：上界 255×255+127 = 65152 < 65536）；dst 侧同式。
/// 预乘色要求 `c ≤ a_color` 且遮罩 alpha 是独立因子——两者乘后仍满足 c ≤ 255。
[[nodiscard]] auto tint_over_scalar(std::uint32_t dst, std::uint32_t premul_color,
                                    std::uint32_t mask_alpha) noexcept -> std::uint32_t {
  if (mask_alpha == 0U) return dst;
  const auto scale = [mask_alpha](std::uint32_t value) noexcept {
    return (value * mask_alpha + 127U) / 255U;
  };
  const std::uint32_t r = scale(channel(premul_color, 24));
  const std::uint32_t g = scale(channel(premul_color, 16));
  const std::uint32_t b = scale(channel(premul_color, 8));
  const std::uint32_t a = scale(channel(premul_color, 0));   // tinted alpha，非 mask alpha
  const std::uint32_t src = (r << 24U) | (g << 16U) | (b << 8U) | a;
  return over_scalar(dst, src);
}

}  // namespace

auto backend() noexcept -> const char* {
#if ST_SIMD_AVX2
  if (cpu_has_avx2()) return "avx2";
#endif
#if ST_SIMD_X86
  return "sse2";
#elif ST_SIMD_WASM
  return "wasm-simd128";
#elif defined(__ARM_NEON)
  return "neon";
#else
  return "scalar";
#endif
}

void fill_row(std::uint32_t* dst, std::size_t count, std::uint32_t premultiplied) noexcept {
  if (count == 0) return;
#if ST_SIMD_AVX2
  if (cpu_has_avx2()) {
    const __m256i value = _mm256_set1_epi32(static_cast<int>(premultiplied));
    std::size_t index = 0;
    for (; index + 8 <= count; index += 8) {
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + index), value);
    }
    if (index < count) {
      const std::size_t remain = count - index;
      if (remain >= 4) {
        const __m128i tail = _mm_set1_epi32(static_cast<int>(premultiplied));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + index), tail);
        index += 4;
      }
      for (; index < count; ++index) dst[index] = premultiplied;
    }
    return;
  }
#endif
#if ST_SIMD_X86
  const __m128i value = _mm_set1_epi32(static_cast<int>(premultiplied));
  std::size_t index = 0;
  for (; index + 4 <= count; index += 4) {
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + index), value);
  }
  for (; index < count; ++index) dst[index] = premultiplied;
#elif ST_SIMD_WASM
  const v128_t value = wasm_i32x4_splat(static_cast<std::int32_t>(premultiplied));
  std::size_t index = 0;
  for (; index + 4 <= count; index += 4) {
    wasm_v128_store(dst + index, value);
  }
  for (; index < count; ++index) dst[index] = premultiplied;
#else
  std::fill_n(dst, count, premultiplied);
#endif
}

void blend_row(std::uint32_t* dst, std::size_t count, std::uint32_t premultiplied,
               std::uint8_t alpha) noexcept {
  if (count == 0) return;
  if (alpha == 0) return;
  if (alpha == 255) {
    if ((premultiplied & 0xFFU) == 255U) {
      fill_row(dst, count, premultiplied);
      return;
    }
  }
  const std::uint32_t source_alpha = ((premultiplied & 0xFFU) * alpha + 127U) / 255U;
  if (source_alpha == 0U) return;
#if ST_SIMD_AVX2
  if (cpu_has_avx2()) {
    const __m256i alpha_vector = _mm256_set1_epi16(static_cast<short>(alpha));
    const __m256i inverse_vector = _mm256_set1_epi16(static_cast<short>(255U - source_alpha));
    const __m256i source_low = low_lanes_avx(premultiplied);
    const __m256i source_high = high_lanes_avx(premultiplied);
    const __m256i scaled_low = scale_255_avx(source_low, alpha_vector);
    const __m256i scaled_high = scale_255_avx(source_high, alpha_vector);
    std::size_t index = 0;
    for (; index + 8 <= count; index += 8) {
      const __m256i destination = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst + index));
      const __m256i destination_low = _mm256_and_si256(destination, _mm256_set1_epi16(0x00FF));
      const __m256i destination_high =
          _mm256_and_si256(_mm256_srli_epi16(destination, 8), _mm256_set1_epi16(0x00FF));
      const __m256i out_low =
          _mm256_add_epi16(scaled_low, scale_255_avx(destination_low, inverse_vector));
      const __m256i out_high =
          _mm256_add_epi16(scaled_high, scale_255_avx(destination_high, inverse_vector));
      const __m256i merged = _mm256_or_si256(
          out_low, _mm256_slli_epi16(_mm256_and_si256(out_high, _mm256_set1_epi16(0x00FF)), 8));
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + index), merged);
    }
    for (; index < count; ++index) dst[index] = blend_scalar(dst[index], premultiplied, alpha);
    return;
  }
#endif
#if ST_SIMD_X86
  const __m128i alpha_vector = _mm_set1_epi16(static_cast<short>(alpha));
  const __m128i inverse_vector = _mm_set1_epi16(static_cast<short>(255U - source_alpha));
  const __m128i source_low = low_lanes(premultiplied);
  const __m128i source_high = high_lanes(premultiplied);
  const __m128i scaled_low = scale_255(source_low, alpha_vector);
  const __m128i scaled_high = scale_255(source_high, alpha_vector);
  std::size_t index = 0;
  for (; index + 4 <= count; index += 4) {
    const __m128i destination = _mm_loadu_si128(reinterpret_cast<const __m128i*>(dst + index));
    const __m128i destination_low = _mm_and_si128(destination, _mm_set1_epi16(0x00FF));
    const __m128i destination_high =
        _mm_and_si128(_mm_srli_epi16(destination, 8), _mm_set1_epi16(0x00FF));
    const __m128i out_low = _mm_add_epi16(scaled_low, scale_255(destination_low, inverse_vector));
    const __m128i out_high = _mm_add_epi16(scaled_high, scale_255(destination_high, inverse_vector));
    const __m128i merged =
        _mm_or_si128(out_low, _mm_slli_epi16(_mm_and_si128(out_high, _mm_set1_epi16(0x00FF)), 8));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + index), merged);
  }
  for (; index < count; ++index) dst[index] = blend_scalar(dst[index], premultiplied, alpha);
#elif ST_SIMD_WASM
  // 与 SSE2 分支逐句同构（128 位 4×u32 → 8 个 16 位 lane），只是内建函数叫法不同。
  const v128_t alpha_vector = wasm_u16x8_splat(static_cast<std::uint16_t>(alpha));
  const v128_t inverse_vector = wasm_u16x8_splat(static_cast<std::uint16_t>(255U - source_alpha));
  const v128_t source_low = low_lanes_wasm(premultiplied);
  const v128_t source_high = high_lanes_wasm(premultiplied);
  const v128_t scaled_low = scale_255_wasm(source_low, alpha_vector);
  const v128_t scaled_high = scale_255_wasm(source_high, alpha_vector);
  std::size_t index = 0;
  for (; index + 4 <= count; index += 4) {
    const v128_t destination = wasm_v128_load(dst + index);
    const v128_t destination_low = wasm_v128_and(destination, wasm_u16x8_splat(0x00FF));
    const v128_t destination_high =
        wasm_v128_and(wasm_u16x8_shr(destination, 8), wasm_u16x8_splat(0x00FF));
    const v128_t out_low =
        wasm_i16x8_add(scaled_low, scale_255_wasm(destination_low, inverse_vector));
    const v128_t out_high =
        wasm_i16x8_add(scaled_high, scale_255_wasm(destination_high, inverse_vector));
    const v128_t merged = wasm_v128_or(
        out_low, wasm_i16x8_shl(wasm_v128_and(out_high, wasm_u16x8_splat(0x00FF)), 8));
    wasm_v128_store(dst + index, merged);
  }
  for (; index < count; ++index) dst[index] = blend_scalar(dst[index], premultiplied, alpha);
#else
  for (std::size_t index = 0; index < count; ++index) {
    dst[index] = blend_scalar(dst[index], premultiplied, alpha);
  }
#endif
}

void erase_row(std::uint32_t* dst, std::size_t count, std::uint8_t alpha) noexcept {
  if (count == 0 || alpha == 0) return;
  const auto value = static_cast<std::uint32_t>(alpha);
  fill_row(dst, count, value);
}

void over_row(std::uint32_t* dst, const std::uint32_t* src, std::size_t count) noexcept {
  if (count == 0) return;
  // **短行直接走标量，不碰 SIMD 常量**。
  //
  // 为何：下面每条向量路径开头都要构造 3 个广播常量（`_mm256_set1_*`），
  // 而 `count < 8`（AVX2）/ `< 4`（SSE2）时**一个向量迭代都不执行**——
  // 纯白花。实测代价（`tools/simd_short_row_probe.cpp`，ns/px）：
  //   长 1~6 → **3.79~5.98**（是长 512 的 **9~14 倍**）；长 8 → 0.89；长 ≥16 → 0.46。
  //
  // 为何短行很常见：贴图合成（`blit_geometry_sprite`）**逐行**调本函数，
  // 而圆角控件的上下圆角带每行只有几个像素；卡片/按钮类小形状（
  // 96×32 r6）整体就落在这一档——实测每像素成本是小面板的 13 倍。
  //
  // 阈值取 8：AVX2 宽度。`count < 8` 时向量主循环本来就一次都不跑，
  // 只剩下“构造常量 + 进入标量尾巴”这两笔开销，直接跳过它们。
  if (count < 8) {
    for (std::size_t index = 0; index < count; ++index) {
      dst[index] = over_scalar(dst[index], src[index]);
    }
    return;
  }
#if ST_SIMD_AVX2
  if (cpu_has_avx2()) {
    const __m256i low_mask = _mm256_set1_epi16(0x00FF);
    const __m256i alpha_mask = _mm256_set1_epi32(0x000000FF);
    const __m256i full = _mm256_set1_epi32(255);
    std::size_t index = 0;
    for (; index + 8 <= count; index += 8) {
      const __m256i source = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + index));
      const __m256i destination = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst + index));
      // 每像素的 `255 - a` 复制到两个 16 位 lane（低字节/高字节各一组通道）。
      const __m256i inverse32 = _mm256_sub_epi32(
          full, _mm256_and_si256(source, alpha_mask));
      const __m256i inverse = _mm256_and_si256(
          _mm256_or_si256(inverse32, _mm256_slli_epi32(inverse32, 16)), low_mask);
      const __m256i source_low = _mm256_and_si256(source, low_mask);
      const __m256i source_high = _mm256_and_si256(_mm256_srli_epi16(source, 8), low_mask);
      const __m256i destination_low = _mm256_and_si256(destination, low_mask);
      const __m256i destination_high =
          _mm256_and_si256(_mm256_srli_epi16(destination, 8), low_mask);
      const __m256i out_low =
          _mm256_add_epi16(source_low, scale_255_avx(destination_low, inverse));
      const __m256i out_high =
          _mm256_add_epi16(source_high, scale_255_avx(destination_high, inverse));
      const __m256i merged = _mm256_or_si256(
          out_low, _mm256_slli_epi16(_mm256_and_si256(out_high, low_mask), 8));
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + index), merged);
    }
    for (; index < count; ++index) dst[index] = over_scalar(dst[index], src[index]);
    return;
  }
#endif
#if ST_SIMD_X86
  const __m128i low_mask = _mm_set1_epi16(0x00FF);
  const __m128i alpha_mask = _mm_set1_epi32(0x000000FF);
  const __m128i full = _mm_set1_epi32(255);
  std::size_t index = 0;
  for (; index + 4 <= count; index += 4) {
    const __m128i source = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + index));
    const __m128i destination = _mm_loadu_si128(reinterpret_cast<const __m128i*>(dst + index));
    const __m128i inverse32 = _mm_sub_epi32(full, _mm_and_si128(source, alpha_mask));
    const __m128i inverse =
        _mm_and_si128(_mm_or_si128(inverse32, _mm_slli_epi32(inverse32, 16)), low_mask);
    const __m128i source_low = _mm_and_si128(source, low_mask);
    const __m128i source_high = _mm_and_si128(_mm_srli_epi16(source, 8), low_mask);
    const __m128i destination_low = _mm_and_si128(destination, low_mask);
    const __m128i destination_high = _mm_and_si128(_mm_srli_epi16(destination, 8), low_mask);
    const __m128i out_low = _mm_add_epi16(source_low, scale_255(destination_low, inverse));
    const __m128i out_high = _mm_add_epi16(source_high, scale_255(destination_high, inverse));
    const __m128i merged =
        _mm_or_si128(out_low, _mm_slli_epi16(_mm_and_si128(out_high, low_mask), 8));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + index), merged);
  }
  for (; index < count; ++index) dst[index] = over_scalar(dst[index], src[index]);
#elif ST_SIMD_WASM
  const v128_t low_mask = wasm_u16x8_splat(0x00FF);
  const v128_t alpha_mask = wasm_i32x4_splat(0x000000FF);
  const v128_t full = wasm_i32x4_splat(255);
  std::size_t index = 0;
  for (; index + 4 <= count; index += 4) {
    const v128_t source = wasm_v128_load(src + index);
    const v128_t destination = wasm_v128_load(dst + index);
    const v128_t inverse32 = wasm_i32x4_sub(full, wasm_v128_and(source, alpha_mask));
    const v128_t inverse =
        wasm_v128_and(wasm_v128_or(inverse32, wasm_i32x4_shl(inverse32, 16)), low_mask);
    const v128_t source_low = wasm_v128_and(source, low_mask);
    const v128_t source_high = wasm_v128_and(wasm_u16x8_shr(source, 8), low_mask);
    const v128_t destination_low = wasm_v128_and(destination, low_mask);
    const v128_t destination_high = wasm_v128_and(wasm_u16x8_shr(destination, 8), low_mask);
    const v128_t out_low = wasm_i16x8_add(source_low, scale_255_wasm(destination_low, inverse));
    const v128_t out_high = wasm_i16x8_add(source_high, scale_255_wasm(destination_high, inverse));
    const v128_t merged =
        wasm_v128_or(out_low, wasm_i16x8_shl(wasm_v128_and(out_high, low_mask), 8));
    wasm_v128_store(dst + index, merged);
  }
  for (; index < count; ++index) dst[index] = over_scalar(dst[index], src[index]);
#else
  for (std::size_t index = 0; index < count; ++index) dst[index] = over_scalar(dst[index], src[index]);
#endif
}

void convert_rgba_to_xrgb_row(std::uint32_t* dst, const std::uint32_t* src,
                              std::size_t count) noexcept {  if (count == 0) return;
#if ST_SIMD_AVX2
  if (cpu_has_avx2()) {
    const __m256i alpha_bits = _mm256_set1_epi32(static_cast<int>(0xFF000000U));
    std::size_t index = 0;
    for (; index + 8 <= count; index += 8) {
      const __m256i value = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + index));
      // `srli_epi32(…, 8)` 得 `0x00RRGGBB`，再置高字节为 `0xFF`（不透明标记，
      // 与标量实现及旧版后端逐字节一致）。
      const __m256i shifted = _mm256_srli_epi32(value, 8);
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + index),
                          _mm256_or_si256(shifted, alpha_bits));
    }
    for (; index < count; ++index) dst[index] = ((src[index] >> 8U) & 0x00FFFFFFU) | 0xFF000000U;
    return;
  }
#endif
#if ST_SIMD_X86
  const __m128i alpha_bits = _mm_set1_epi32(static_cast<int>(0xFF000000U));
  std::size_t index = 0;
  for (; index + 4 <= count; index += 4) {
    const __m128i value = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + index));
    const __m128i shifted = _mm_srli_epi32(value, 8);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + index), _mm_or_si128(shifted, alpha_bits));
  }
  for (; index < count; ++index) dst[index] = ((src[index] >> 8U) & 0x00FFFFFFU) | 0xFF000000U;
#elif ST_SIMD_WASM
  const v128_t alpha_bits = wasm_i32x4_splat(static_cast<std::int32_t>(0xFF000000U));
  std::size_t index = 0;
  for (; index + 4 <= count; index += 4) {
    const v128_t value = wasm_v128_load(src + index);
    const v128_t shifted = wasm_u32x4_shr(value, 8);
    wasm_v128_store(dst + index, wasm_v128_or(shifted, alpha_bits));
  }
  for (; index < count; ++index) dst[index] = ((src[index] >> 8U) & 0x00FFFFFFU) | 0xFF000000U;
#else
  for (std::size_t index = 0; index < count; ++index) {
    dst[index] = ((src[index] >> 8U) & 0x00FFFFFFU) | 0xFF000000U;
  }
#endif
}

void rotate_bgra_row(std::uint32_t* dst, const std::uint32_t* src, std::size_t count) noexcept {  if (count == 0) return;
#if ST_SIMD_AVX2
  if (cpu_has_avx2()) {
    // 字节循环右移一位 = 每像素 (R,G,B,A)→(A,R,G,B)：单条 shuffle 即可（每个 32 位
    // lane 内按 1,2,3,0 取源字节——小端下 uint32 0xRRGGBBAA 的内存字节序是
    // AA,BB,GG,RR，目标 0xAARRGGBB 是 BB,GG,RR,AA，即 out[i]=in[(i+1)%4]）。
    // ×2 展开减少循环开销（与现有路径同风格）。
    const __m256i shuffle = _mm256_setr_epi8(1, 2, 3, 0, 5, 6, 7, 4, 9, 10, 11, 8, 13, 14, 15,
                                             12, 1, 2, 3, 0, 5, 6, 7, 4, 9, 10, 11, 8, 13,
                                             14, 15, 12);
    std::size_t index = 0;
    for (; index + 16 <= count; index += 16) {
      const __m256i a = _mm256_shuffle_epi8(
          _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + index)), shuffle);
      const __m256i b = _mm256_shuffle_epi8(
          _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + index + 8)), shuffle);
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + index), a);
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + index + 8), b);
    }
    for (; index + 8 <= count; index += 8) {
      const __m256i a = _mm256_shuffle_epi8(
          _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + index)), shuffle);
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + index), a);
    }
    for (; index < count; ++index) dst[index] = (src[index] >> 8U) | (src[index] << 24U);
    return;
  }
#endif
#if ST_SIMD_X86
  const __m128i shuffle = _mm_setr_epi8(1, 2, 3, 0, 5, 6, 7, 4, 9, 10, 11, 8, 13, 14, 15, 12);
  std::size_t index = 0;
  for (; index + 8 <= count; index += 8) {
    const __m128i a =
        _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(src + index)), shuffle);
    const __m128i b = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(src + index + 4)),
                                       shuffle);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + index), a);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + index + 4), b);
  }
  for (; index + 4 <= count; index += 4) {
    const __m128i a =
        _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(src + index)), shuffle);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + index), a);
  }
  for (; index < count; ++index) dst[index] = (src[index] >> 8U) | (src[index] << 24U);
#elif ST_SIMD_WASM
  // wasm 的 `i8x16_swizzle` 只在一个 v128 内取字节（没有跨两个 v128 的 shuffle）——
  // 但每个 32 位 pixel 的字节重排只需在自身内部移动，所以单个 swizzle 就够：
  // （与 x86 的 `_mm_shuffle_epi8` 同一个字节掩码语义）
  const v128_t shuffle = wasm_i8x16_const(1, 2, 3, 0, 5, 6, 7, 4, 9, 10, 11, 8, 13, 14, 15, 12);
  std::size_t index = 0;
  for (; index + 4 <= count; index += 4) {
    const v128_t a = wasm_i8x16_swizzle(wasm_v128_load(src + index), shuffle);
    wasm_v128_store(dst + index, a);
  }
  for (; index < count; ++index) dst[index] = (src[index] >> 8U) | (src[index] << 24U);
#else
  for (std::size_t index = 0; index < count; ++index) {
    dst[index] = (src[index] >> 8U) | (src[index] << 24U);
  }
#endif
}

void tint_over_row(std::uint32_t* dst, const std::uint32_t* mask, std::size_t count,
                   std::uint32_t premul_color) noexcept {
  if (count == 0) return;
  // 遮罩像素：白色预乘（r=g=b=a），只有低字节 a 有信息。
  // tinted = (color_c × a / 255) 各通道 + a——与烘焙路径的量化
  //（(x*255+127)/255 精确除法，见 scale_255）同一口径。
#if ST_SIMD_AVX2
  if (cpu_has_avx2()) {
    const __m256i color_v = _mm256_set1_epi32(static_cast<int>(premul_color));
    std::size_t index = 0;
    for (; index + 8 <= count; index += 8) {
      const __m256i m = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(mask + index));
      // 取每像素低字节 alpha 广播成 16 位 lane：a = m & 0x00FF（各通道同值）。
      const __m256i alpha = _mm256_and_si256(m, _mm256_set1_epi16(0x00FF));
      // color 16 位 lane 拆解：低半（r,b 低字节）与高半（g,a）。
      const __m256i color_lo = _mm256_and_si256(color_v, _mm256_set1_epi16(0x00FF));
      const __m256i color_hi = _mm256_and_si256(_mm256_srli_epi16(color_v, 8),
                                                _mm256_set1_epi16(0x00FF));
      // tinted_c = (color_c × a + 127) / 255（精确除法，与 scale_255 同式）
      const __m256i lo_round = _mm256_add_epi16(_mm256_mullo_epi16(color_lo, alpha),
                                                _mm256_set1_epi16(127));
      const __m256i hi_round = _mm256_add_epi16(_mm256_mullo_epi16(color_hi, alpha),
                                                _mm256_set1_epi16(127));
      const __m256i lo = _mm256_srli_epi16(
          _mm256_mulhi_epu16(lo_round, _mm256_set1_epi16(static_cast<short>(0x8081))), 7);
      const __m256i hi = _mm256_srli_epi16(
          _mm256_mulhi_epu16(hi_round, _mm256_set1_epi16(static_cast<short>(0x8081))), 7);
      const __m256i tinted = _mm256_or_si256(lo, _mm256_slli_epi16(hi, 8));
      // src-over 到 dst（预乘两侧）：dst = tinted + dst×(255-src_a)/255。
      // ⚠ **src_a 是 tinted 的 alpha（不是遮罩的）**：tinted.a = color.a × mask.a / 255
      //（调染色不透明时才等于 mask.a）。半透明调染色下用错会把目标混得过重。
      // tinted 的 alpha 就在偶 lane 的低字节（lo 那份），这里单独按同式算一份广播到
      // 全 lane：color 的 alpha 是整行常量，只需与 mask alpha 逐 lane 相乘。
      const __m256i alpha_round = _mm256_add_epi16(
          _mm256_mullo_epi16(_mm256_set1_epi16(static_cast<short>(premul_color & 0xFFU)), alpha),
          _mm256_set1_epi16(127));
      const __m256i src_alpha = _mm256_srli_epi16(
          _mm256_mulhi_epu16(alpha_round, _mm256_set1_epi16(static_cast<short>(0x8081))), 7);
      const __m256i dst_v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst + index));
      const __m256i inv = _mm256_sub_epi16(_mm256_set1_epi16(255), src_alpha);
      const __m256i d_lo = _mm256_and_si256(dst_v, _mm256_set1_epi16(0x00FF));
      const __m256i d_hi = _mm256_and_si256(_mm256_srli_epi16(dst_v, 8),
                                            _mm256_set1_epi16(0x00FF));
      const __m256i dlo_round = _mm256_add_epi16(_mm256_mullo_epi16(d_lo, inv),
                                                 _mm256_set1_epi16(127));
      const __m256i dhi_round = _mm256_add_epi16(_mm256_mullo_epi16(d_hi, inv),
                                                 _mm256_set1_epi16(127));
      const __m256i d_lo_scaled = _mm256_srli_epi16(
          _mm256_mulhi_epu16(dlo_round, _mm256_set1_epi16(static_cast<short>(0x8081))), 7);
      const __m256i d_hi_scaled = _mm256_srli_epi16(
          _mm256_mulhi_epu16(dhi_round, _mm256_set1_epi16(static_cast<short>(0x8081))), 7);
      const __m256i result = _mm256_adds_epu16(
          tinted, _mm256_or_si256(d_lo_scaled, _mm256_slli_epi16(d_hi_scaled, 8)));
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + index), result);
    }
    for (; index < count; ++index) {
      const auto a = static_cast<std::uint32_t>(mask[index] & 0xFFU);
      if (a == 0U) continue;
      dst[index] = tint_over_scalar(dst[index], premul_color, a);
    }
    return;
  }
#endif
#if ST_SIMD_X86
  const __m128i color_v = _mm_set1_epi32(static_cast<int>(premul_color));
  std::size_t index = 0;
  for (; index + 4 <= count; index += 4) {
    const __m128i m = _mm_loadu_si128(reinterpret_cast<const __m128i*>(mask + index));
    const __m128i alpha = _mm_and_si128(m, _mm_set1_epi16(0x00FF));
    const __m128i color_lo = _mm_and_si128(color_v, _mm_set1_epi16(0x00FF));
    const __m128i color_hi =
        _mm_and_si128(_mm_srli_epi16(color_v, 8), _mm_set1_epi16(0x00FF));
    const __m128i lo_round =
        _mm_add_epi16(_mm_mullo_epi16(color_lo, alpha), _mm_set1_epi16(127));
    const __m128i hi_round =
        _mm_add_epi16(_mm_mullo_epi16(color_hi, alpha), _mm_set1_epi16(127));
    const __m128i lo = _mm_srli_epi16(
        _mm_mulhi_epu16(lo_round, _mm_set1_epi16(static_cast<short>(0x8081))), 7);
    const __m128i hi = _mm_srli_epi16(
        _mm_mulhi_epu16(hi_round, _mm_set1_epi16(static_cast<short>(0x8081))), 7);
    const __m128i tinted = _mm_or_si128(lo, _mm_slli_epi16(hi, 8));
    // src_a = tinted 的 alpha（color.a × mask.a / 255，非遮罩 alpha；见 AVX2 分支说明）。
    const __m128i alpha_round =
        _mm_add_epi16(_mm_mullo_epi16(_mm_set1_epi16(static_cast<short>(premul_color & 0xFFU)),
                                      alpha), _mm_set1_epi16(127));
    const __m128i src_alpha = _mm_srli_epi16(
        _mm_mulhi_epu16(alpha_round, _mm_set1_epi16(static_cast<short>(0x8081))), 7);
    const __m128i dst_v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(dst + index));
    const __m128i inv = _mm_sub_epi16(_mm_set1_epi16(255), src_alpha);
    const __m128i d_lo = _mm_and_si128(dst_v, _mm_set1_epi16(0x00FF));
    const __m128i d_hi = _mm_and_si128(_mm_srli_epi16(dst_v, 8), _mm_set1_epi16(0x00FF));
    const __m128i dlo_round =
        _mm_add_epi16(_mm_mullo_epi16(d_lo, inv), _mm_set1_epi16(127));
    const __m128i dhi_round =
        _mm_add_epi16(_mm_mullo_epi16(d_hi, inv), _mm_set1_epi16(127));
    const __m128i d_lo_scaled = _mm_srli_epi16(
        _mm_mulhi_epu16(dlo_round, _mm_set1_epi16(static_cast<short>(0x8081))), 7);
    const __m128i d_hi_scaled = _mm_srli_epi16(
        _mm_mulhi_epu16(dhi_round, _mm_set1_epi16(static_cast<short>(0x8081))), 7);
    const __m128i result = _mm_adds_epu16(
        tinted, _mm_or_si128(d_lo_scaled, _mm_slli_epi16(d_hi_scaled, 8)));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + index), result);
  }
  for (; index < count; ++index) {
    const auto a = static_cast<std::uint32_t>(mask[index] & 0xFFU);
    if (a == 0U) continue;
    dst[index] = tint_over_scalar(dst[index], premul_color, a);
  }
#elif ST_SIMD_WASM
  // ⚠ 必须用 **无符号** 饱和加 `u16x8_add_sat`（与 SSE2 的 `_mm_adds_epu16` 同语义）。
  // `i16x8_add_sat` 是有符号饱和：高字节 lane 的值 `hi << 8` = 65280 在 int16 里是负数，
  // 会被全饱和到 32767（0x7FFF）——实测就是 tint_over_row 断言在 wasm 上大红的原因。
  // 另外 wasm 没有非饱和的 `u16x8_add`（只有 add_sat），而“结果 ≤ 255”的预乘不变量
  // 保证饱和根本不触发。
  const v128_t low_mask = wasm_u16x8_splat(0x00FF);
  const v128_t color_v = wasm_i32x4_splat(static_cast<std::int32_t>(premul_color));
  std::size_t index = 0;
  for (; index + 4 <= count; index += 4) {
    const v128_t m = wasm_v128_load(mask + index);
    const v128_t alpha = wasm_v128_and(m, low_mask);
    const v128_t color_lo = wasm_v128_and(color_v, low_mask);
    const v128_t color_hi = wasm_v128_and(wasm_u16x8_shr(color_v, 8), low_mask);
    const v128_t lo = scale_255_wasm(color_lo, alpha);
    const v128_t hi = scale_255_wasm(color_hi, alpha);
    const v128_t tinted = wasm_v128_or(lo, wasm_i16x8_shl(hi, 8));
    // src_a = tinted 的 alpha（color.a × mask.a / 255；见 SSE2 分支说明）
    const v128_t src_alpha =
        scale_255_wasm(wasm_u16x8_splat(static_cast<std::uint16_t>(premul_color & 0xFFU)), alpha);
    const v128_t dst_v = wasm_v128_load(dst + index);
    const v128_t inv = wasm_i16x8_sub(wasm_u16x8_splat(255), src_alpha);
    const v128_t d_lo = wasm_v128_and(dst_v, low_mask);
    const v128_t d_hi = wasm_v128_and(wasm_u16x8_shr(dst_v, 8), low_mask);
    const v128_t d_lo_scaled = scale_255_wasm(d_lo, inv);
    const v128_t d_hi_scaled = scale_255_wasm(d_hi, inv);
    const v128_t result = wasm_u16x8_add_sat(
        tinted, wasm_v128_or(d_lo_scaled, wasm_i16x8_shl(d_hi_scaled, 8)));
    wasm_v128_store(dst + index, result);
  }
  for (; index < count; ++index) {
    const auto a = static_cast<std::uint32_t>(mask[index] & 0xFFU);
    if (a == 0U) continue;
    dst[index] = tint_over_scalar(dst[index], premul_color, a);
  }
#else
  for (std::size_t index = 0; index < count; ++index) {
    const auto a = static_cast<std::uint32_t>(mask[index] & 0xFFU);
    if (a == 0U) continue;
    dst[index] = tint_over_scalar(dst[index], premul_color, a);
  }
#endif
}

}  // namespace st::raster::simd
