// SIMD 快路径对齐测试：fill_row / blend_row / erase_row 的 SIMD 路径必须与
// 标量语义逐像素一致，且 backend() 自报与实际路径吻合。
//
// 为什么值得测：simd.cpp 是 CONVENTIONS §2 的受控例外（指针运算 + reinterpret_cast），
// AVX2 路径又是运行时分派——两条向量路径（sse2/avx2）与标量参考三路对齐，
// 才能保证「换一台机器、换一个档位，像素结果不变」。
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#include <format>

#include "st/math/color.hpp"
#include "st/raster/simd.hpp"
#include "st/test/test.hpp"

namespace {

/// 标量参考实现（与 simd.cpp 内部 blend_scalar 同语义，独立展开以便对照）。
[[nodiscard]] auto blend_reference(std::uint32_t dst, std::uint32_t src_premul,
                                   std::uint8_t alpha) noexcept -> std::uint32_t {
  const auto scale = [alpha](std::uint32_t value) noexcept -> std::uint32_t {
    return (value * alpha + 127U) / 255U;
  };
  const auto channel = [](std::uint32_t pixel, unsigned shift) noexcept -> std::uint32_t {
    return (pixel >> shift) & 0xFFU;
  };
  const std::uint32_t sa = scale(channel(src_premul, 0));
  if (sa == 0U) return dst;
  const std::uint32_t inverse = 255U - sa;
  const auto over = [inverse](std::uint32_t source, std::uint32_t destination) noexcept {
    return source + (destination * inverse + 127U) / 255U;
  };
  const std::uint32_t r = over(scale(channel(src_premul, 24)), channel(dst, 24));
  const std::uint32_t g = over(scale(channel(src_premul, 16)), channel(dst, 16));
  const std::uint32_t b = over(scale(channel(src_premul, 8)), channel(dst, 8));
  const std::uint32_t a = over(sa, channel(dst, 0));
  return (r << 24U) | (g << 16U) | (b << 8U) | a;
}

constexpr std::uint32_t kPremulSource = 0x20304040U;  // 合法预乘 RGBA（各通道 ≤ alpha=0x40）
constexpr std::uint32_t kFillValue = 0xAABBCCFFU;

/// 生成合法预乘 RGBA 行：**画布不变量要求每通道 ≤ alpha**。
/// 测试必须落在合法域内——越域输入会让 over 的中间值 > 255，
/// 标量与 SIMD 的溢出进位行为不同，此时比较无意义（曾因此误报）。
std::vector<std::uint32_t> make_row(std::size_t count, std::uint32_t seed_pixel) {
  std::vector<std::uint32_t> row(count);
  for (std::size_t index = 0; index < count; ++index) {
    const std::uint32_t raw = seed_pixel ^ (static_cast<std::uint32_t>(index) * 0x9E3779B9U);
    const std::uint32_t alpha = raw & 0xFFU;
    const auto clamp = [alpha](std::uint32_t value) -> std::uint32_t {
      return value < alpha ? value : alpha;
    };
    row[index] = (clamp((raw >> 24U) & 0xFFU) << 24U) | (clamp((raw >> 16U) & 0xFFU) << 16U) |
                 (clamp((raw >> 8U) & 0xFFU) << 8U) | alpha;
  }
  return row;
}

}  // namespace

ST_TEST(simd_backend_reports_actual_capability) {
  // backend() 必须返回已知档位之一；MSVC x64 上至少是 sse2；wasm+SIMD128 上是 wasm-simd128。
  const std::string_view name = st::raster::simd::backend();
  const bool known = name == "avx2" || name == "sse2" || name == "neon" || name == "scalar" ||
                     name == "wasm-simd128";
  ST_CHECK(known);
#if defined(_M_X64) || defined(__x86_64__)
  ST_CHECK(name == "avx2" || name == "sse2");
#endif
#if defined(__wasm_simd128__)
  ST_CHECK(name == "wasm-simd128");
#endif
}

ST_TEST(simd_fill_row_matches_reference) {
  // 覆盖 0/1/3/4/7/8/9/17 等 SIMD 边界长度：向量化主循环 + 尾部处理的每一条路径。
  for (const std::size_t count : {std::size_t{0}, std::size_t{1}, std::size_t{3},
                                  std::size_t{4}, std::size_t{7}, std::size_t{8},
                                  std::size_t{9}, std::size_t{17}, std::size_t{100}}) {
    std::vector<std::uint32_t> row(count, 0x12345678U);
    st::raster::simd::fill_row(row.data(), count, kFillValue);
    for (std::size_t index = 0; index < count; ++index) {
      ST_CHECK(row[index] == kFillValue);
    }
  }
}

ST_TEST(simd_blend_row_matches_scalar_reference) {
  // blend_row 与标量参考在多种 alpha（含 0/255 快速档）与边界长度下逐像素一致。
  for (const int alpha_int : {0, 1, 64, 128, 254, 255}) {
    const auto alpha = static_cast<std::uint8_t>(alpha_int);
    for (const std::size_t count : {std::size_t{1}, std::size_t{7}, std::size_t{8},
                                    std::size_t{9}, std::size_t{16}, std::size_t{33}}) {
      std::vector<std::uint32_t> actual = make_row(count, 0x55AA5501U);
      const std::vector<std::uint32_t> expected_base = actual;
      st::raster::simd::blend_row(actual.data(), count, kPremulSource, alpha);
      for (std::size_t index = 0; index < count; ++index) {
        const std::uint32_t expected = blend_reference(expected_base[index], kPremulSource, alpha);
        ST_CHECK_EQ(actual[index], expected);
      }
    }
  }
}

ST_TEST(simd_erase_row_matches_reference) {
  for (const std::size_t count : {std::size_t{1}, std::size_t{8}, std::size_t{20}}) {
    std::vector<std::uint32_t> row(count, 0xFFFFFFFFU);
    st::raster::simd::erase_row(row.data(), count, 0x40);
    for (std::size_t index = 0; index < count; ++index) {
      ST_CHECK(row[index] == 0x40U);
    }
    // alpha=0 必须完全不碰
    std::vector<std::uint32_t> untouched = make_row(count, 0x77777777U);
    st::raster::simd::erase_row(untouched.data(), count, 0);
    for (std::size_t index = 0; index < count; ++index) {
      ST_CHECK(untouched[index] == make_row(count, 0x77777777U)[index]);
    }
  }
}

/// 画布行 → 窗口系统行（`0xRRGGBBAA` → `0xFFRRGGBB`）的 SIMD/标量对齐。
///
/// 判据取的是**窗口后端实际依赖的那条语义**（X11 `XPutImage` / Wayland `wl_shm`
/// 都按这个布局解释内存）：高字节是不透明标记、低三字节取画布的 R/G/B，
/// 且**与画布 alpha 无关**（清屏 alpha=0 的像素也必须变成不透明）。
ST_TEST(simd_convert_rgba_to_xrgb_matches_reference) {
  // 覆盖：非 4/8 倍数长度（走标量尾巴）、全透明、半透明、全不透明、极值。
  const std::vector<std::uint32_t> source = {
      0x00000000U,  // 全透明清屏色
      0xFF3F7FAFU,  // 全不透明
      0x80112233U,  // 半透明（预乘）
      0xFFFFFFFFU, 0x01020304U, 0x7F7F7F7FU, 0xFE0000FFU,
      0x00FFFFFFU, 0x12345678U, 0xAABBCCDDU, 0x0F0F0F0FU,
  };
  for (const std::size_t count : {std::size_t{1}, std::size_t{3}, std::size_t{4}, std::size_t{7},
                                  std::size_t{8}, std::size_t{11}, std::size_t{16},
                                  std::size_t{23}, std::size_t{64}}) {
    std::vector<std::uint32_t> input(count);
    for (std::size_t index = 0; index < count; ++index) {
      input[index] = source[index % source.size()];
    }
    std::vector<std::uint32_t> out(count, 0xDEADBEEFU);
    st::raster::simd::convert_rgba_to_xrgb_row(out.data(), input.data(), count);
    for (std::size_t index = 0; index < count; ++index) {
      const std::uint32_t expected = ((input[index] >> 8U) & 0x00FFFFFFU) | 0xFF000000U;
      ST_CHECK_EQ(out[index], expected);
      // 不透明标记必须置位（清屏 alpha=0 的像素也不例外）
      ST_CHECK((out[index] >> 24U) == 0xFFU);
    }
  }
  // 原地转换（dst == src）必须与另存结果一致——后端可能直接重排进中转缓冲。
  {
    std::vector<std::uint32_t> in_place = make_row(37, 0x3366AAFFU);
    std::vector<std::uint32_t> copied = in_place;
    std::vector<std::uint32_t> out_place(in_place.size(), 0U);
    st::raster::simd::convert_rgba_to_xrgb_row(in_place.data(), in_place.data(), in_place.size());
    st::raster::simd::convert_rgba_to_xrgb_row(out_place.data(), copied.data(), copied.size());
    for (std::size_t index = 0; index < in_place.size(); ++index) {
      ST_CHECK_EQ(in_place[index], out_place[index]);
    }
  }
  // count=0 不得触碰指针（传 nullptr 是合法调用）。
  st::raster::simd::convert_rgba_to_xrgb_row(nullptr, nullptr, 0);
}

ST_TEST(simd_rotate_bgra_row_matches_reference_across_lengths) {
  // `rotate_bgra_row`（win32 DIB 上屏重排）在全部长度/对齐上与标量参考一致。
  // 与 convert_rgba_to_xrgb 同一性质：shuffle 表一错就是通道串色（肉眼可见的花屏），
  // 三路（avx2/sse2/标量）由同一语义钉住；尾部路径（count%8≠0）也要覆盖。
  const auto reference = [](std::uint32_t pixel) noexcept -> std::uint32_t {
    return (pixel >> 8U) | (pixel << 24U);
  };
  constexpr std::size_t kLengths[] = {1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 23, 24, 31, 32, 33, 64};
  std::uint32_t state = 0x9E3779B9U;
  for (const std::size_t count : kLengths) {
    std::vector<std::uint32_t> src(count);
    for (std::size_t index = 0; index < count; ++index) {
      // 伪随机但全覆盖：每个字节位置都可能取到任意值（xorshift 后拼四个字节）。
      state ^= state << 13; state ^= state >> 17; state ^= state << 5;
      src[index] = state;
    }
    std::vector<std::uint32_t> out(count, 0xDEADBEEFU);
    st::raster::simd::rotate_bgra_row(out.data(), src.data(), count);
    for (std::size_t index = 0; index < count; ++index) {
      ST_CHECK_EQ(out[index], reference(src[index]));
    }
  }
  // 原地转换与另存一致。
  {
    std::vector<std::uint32_t> in_place = {0x11223344U, 0x55667788U, 0x99AABBCCU, 0xDDEEFF00U,
                                           0x01020304U, 0x05060708U, 0x090A0B0CU, 0x0D0E0F10U,
                                           0x11121314U};
    std::vector<std::uint32_t> copied = in_place;
    std::vector<std::uint32_t> out_place(in_place.size(), 0U);
    st::raster::simd::rotate_bgra_row(in_place.data(), in_place.data(), in_place.size());
    st::raster::simd::rotate_bgra_row(out_place.data(), copied.data(), copied.size());
    for (std::size_t index = 0; index < in_place.size(); ++index) {
      ST_CHECK_EQ(in_place[index], out_place[index]);
    }
  }
  // count=0 合法。
  st::raster::simd::rotate_bgra_row(nullptr, nullptr, 0);
}

ST_TEST(simd_tint_over_row_matches_reference_across_lengths) {
  // `tint_over_row`（几何 sprite 颜色无关化的调染路径）在全部长度/颜色/alpha 上
  // 与标量参考一致。量化口径必须与烘焙路径相同（否则几何 sprite 的像素对齐测试
  //（round_rect_diff 等）会抓住 1 LSB 级漂移）。
  const auto reference = [](std::uint32_t dst, std::uint32_t premul_color,
                            std::uint32_t mask_alpha) noexcept -> std::uint32_t {
    if (mask_alpha == 0U) return dst;
    const auto scale = [mask_alpha](std::uint32_t value) noexcept {
      return (value * mask_alpha + 127U) / 255U;
    };
    const std::uint32_t r = scale((premul_color >> 24U) & 0xFFU);
    const std::uint32_t g = scale((premul_color >> 16U) & 0xFFU);
    const std::uint32_t b = scale((premul_color >> 8U) & 0xFFU);
    const std::uint32_t sa = scale(premul_color & 0xFFU);   // tinted alpha
    // over（预乘两侧）：c + d×(255-sa)/255，精确除法口径。
    const std::uint32_t inv = 255U - sa;
    const auto over_ch = [inv](std::uint32_t s, std::uint32_t d) noexcept {
      return s + (d * inv + 127U) / 255U;
    };
    return (over_ch(r, (dst >> 24U) & 0xFFU) << 24U) |
           (over_ch(g, (dst >> 16U) & 0xFFU) << 16U) |
           (over_ch(b, (dst >> 8U) & 0xFFU) << 8U) |
           over_ch(sa, dst & 0xFFU);
  };
  constexpr std::size_t kLengths[] = {1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 33, 64};
  // 交叉遍历：dst 底色 × tint 色 × 遮罩 alpha（覆盖半透明叠加与饱和边界）。
  constexpr std::uint32_t kDsts[] = {0x00000000U, 0xFF000000U, 0x80808080U, 0x12345678U,
                                     0xFEDCBA98U, 0xFFFFFFFFU};
  constexpr std::uint32_t kColors[] = {0x00000000U, 0x00FF00FFU, 0xFFFFFFFFU, 0x80402080U,
                                       0x10203040U, 0x3F7F3F7FU};   // 预乘色：每通道 ≤ alpha（契约）
  constexpr std::uint32_t kAlphas[] = {0U, 1U, 64U, 128U, 200U, 254U, 255U};
  std::uint32_t state = 0x2545F491U;
  for (const std::size_t count : kLengths) {
    // 每个长度用伪随机遮罩序列（覆盖各种 alpha 组合在同一行内交替）。
    std::vector<std::uint32_t> mask(count);
    std::vector<std::uint32_t> dst(count);
    for (std::size_t i = 0; i < count; ++i) {
      state ^= state << 13; state ^= state >> 17; state ^= state << 5;
      const auto a = kAlphas[state % 7U];
      mask[i] = (a << 24U) | (a << 16U) | (a << 8U) | a;   // 白色预乘遮罩形态
      state ^= state << 13; state ^= state >> 17; state ^= state << 5;
      dst[i] = kDsts[state % 6U];
    }
    for (const std::uint32_t color : kColors) {
      std::vector<std::uint32_t> actual = dst;
      st::raster::simd::tint_over_row(actual.data(), mask.data(), count, color);
      for (std::size_t i = 0; i < count; ++i) {
        ST_CHECK_EQ(actual[i], reference(dst[i], color, mask[i] & 0xFFU));
      }
    }
  }
  // count=0 合法。
  st::raster::simd::tint_over_row(nullptr, nullptr, 0, 0xFF000000U);
}

ST_TEST(simd_over_row_matches_reference_across_lengths) {
  // `over_row` 在**全部长度**上与标量参考逐像素一致，特别是短行。
  //
  // 为何要锁住：`over_row` 里有一条 `count < 8 → 纯标量` 的提前返回，
  // 它跳过了向量路径开头的 3 个广播常量构造。这条优化本身不改语义，
  // 但它把短行引到了一条**独立代码路径**。
  //
  // 参考用 `blend_reference`（它内部是**经典除法** `(x*n+127)/255`），
  // 而 `over_scalar` 已改为无除法等价式 `((x*n+128)*257)>>16`——
  // 于是本用例同时充当「去除法等价性」的护栏。
  //
  // ⚠ **通道值必须覆盖到会分歧的那些对**：`(x*n+127)/255` 与
  // `(x*n)/255`（少了取整偏置）在 x∈[0,255]×n∈[0,255] 里**有 31770 组不同**
  // （近一半），但只取几个“好看的”颜色（如 0x102030）一个都碰不到——
  // 实测曾用固定色跑 726 条断言全绿，而把偏置删掉也全绿（假护栏）。
  // 所以这里让通道值与 alpha **交叉遍历**几个关键值。
  constexpr std::uint32_t kChannels[] = {0U, 1U, 2U, 63U, 127U, 128U, 129U, 200U, 254U, 255U};
  constexpr std::size_t kLengths[] = {1, 2, 3, 4, 6, 7, 8, 9, 15, 16, 17, 33};

  for (const std::size_t count : kLengths) {
    for (const std::uint32_t down : kChannels) {          // 目标像素通道值
      for (const std::uint32_t channel : kChannels) {     // 源通道值
        for (const std::uint32_t src_alpha : {0U, 1U, 64U, 128U, 200U, 254U, 255U}) {
          // 预乘源：R/G/B 已乘 alpha（与 `over_row` 的契约一致）。
          const std::uint32_t premul = static_cast<std::uint32_t>(
              static_cast<double>(channel) * static_cast<double>(src_alpha) / 255.0 + 0.5);
          const std::uint32_t source =
              (premul << 24U) | (premul << 16U) | (premul << 8U) | src_alpha;
          const std::uint32_t dest = (down << 24U) | (down << 16U) | (down << 8U) | down;

          std::vector<std::uint32_t> src_row(count, source);
          std::vector<std::uint32_t> actual(count, dest);
          st::raster::simd::over_row(actual.data(), src_row.data(), count);

          // 参考的 `alpha` 参数取 255（不再额外缩放），只用源像素自身的 alpha。
          const std::uint32_t expected = blend_reference(dest, source, 255U);
          for (std::size_t index = 0; index < count; ++index) {
            ST_CHECK_EQ(actual[index], expected);
          }
        }
      }
    }
  }
}
