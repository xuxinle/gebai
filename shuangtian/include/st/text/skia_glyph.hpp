#pragma once

// 霜天 · Skia 字形渲染算法复刻
//
// 对应 Skia（skia@8643b1d）：
//   src/core/SkMaskGamma.cpp     色彩空间 luminance / 校正 LUT 构建
//   src/core/SkMaskGamma.h       SkTMaskGamma<3,3,3> 的分桶与 preBlend
//   src/core/SkScalerContext.h   亮度 / γ / 对比度的 8bit 量化
//   src/core/SkScalerContext.cpp pack4xHToMask 的 12 项三组 FIR
//
// Skia 的覆盖率映射是**方向性**的：先猜背景（dst = 1 − src），再反解 blitter
// 在编码空间线性混合所引入的误差。这与"单向 γ（黑字白底一套曲线）"不同，
// 且按文字色分 8 个亮度桶各用一张表。要与之逐字节一致，必须按同一语义重算。
//
// 唯一不覆盖的部分是栅格化器本身：Skia 用解析面积抗锯齿（SkScan_AAAPath.cpp），
// 本层接受外部传入的采样，因此残差只来自栅格化，不来自映射。

#ifndef ST_TEXT_SKIA_GLYPH_HPP
#define ST_TEXT_SKIA_GLYPH_HPP

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace st::text::skia {

// ── 色彩空间 luminance（SkMaskGamma.cpp:17-70）──────────────────────

enum class LuminanceKind { Linear, Gamma, Srgb };

/// Fetch() 的分派：gamma 为 0 → sRGB，为 1 → 线性，否则幂函数。
[[nodiscard]] constexpr auto luminance_kind(float gamma) noexcept -> LuminanceKind {
  if (gamma == 0.0f) return LuminanceKind::Srgb;
  if (gamma == 1.0f) return LuminanceKind::Linear;
  return LuminanceKind::Gamma;
}

/// 编码值 → 线性光（toLuma）。
[[nodiscard]] inline auto to_luma(float gamma, float luminance) noexcept -> float {
  switch (luminance_kind(gamma)) {
    case LuminanceKind::Linear:
      return luminance;
    case LuminanceKind::Srgb:
      if (luminance <= 0.04045f) return luminance / 12.92f;
      return std::pow((luminance + 0.055f) / 1.055f, 2.4f);
    case LuminanceKind::Gamma:
      return std::pow(luminance, gamma);
  }
  return luminance;
}

/// 线性光 → 编码值（fromLuma）。
[[nodiscard]] inline auto from_luma(float gamma, float luma) noexcept -> float {
  switch (luminance_kind(gamma)) {
    case LuminanceKind::Linear:
      return luma;
    case LuminanceKind::Srgb:
      if (luma <= 0.0031308f) return luma * 12.92f;
      return 1.055f * std::pow(luma, 1.0f / 2.4f) - 0.055f;
    case LuminanceKind::Gamma:
      return std::pow(luma, 1.0f / gamma);
  }
  return luma;
}

// ── 对比度（SkMaskGamma.cpp:74-76）──────────────────────────────────

/// α' = α + (1−α)·c·α —— 只向上推，峰值在 α=0.5。
[[nodiscard]] inline auto apply_contrast(float srca, float contrast) noexcept -> float {
  return srca + ((1.0f - srca) * contrast * srca);
}

// ── 校正 LUT（SkMaskGamma.cpp:78-128）───────────────────────────────

/// 构建一张 256 项校正表，对应一个亮度桶。
///
/// 四项必须照抄的细节：
///   · dst = 1 − src（猜背景，使通道换桶时视觉不跳变）
///   · adjustedContrast = contrast · linDst（浅字侧对比度自动衰减至 0）
///   · |src − dst| < 1/256 走无补偿分支（避免文字接近背景时不稳定）
///   · 用 i/255 而非累加 1/255（累加会超过 1.0，使 table[255] 归零）
[[nodiscard]] inline auto build_correcting_lut(std::uint32_t src_i, float contrast,
                                               float dst_gamma)
    -> std::array<std::uint8_t, 256> {
  const float src_gamma = dst_gamma;
  const float src = static_cast<float>(src_i) / 255.0f;
  const float lin_src = to_luma(src_gamma, src);
  const float dst = 1.0f - src;
  const float lin_dst = to_luma(dst_gamma, dst);
  const float adjusted_contrast = contrast * lin_dst;

  std::array<std::uint8_t, 256> table{};
  const bool degenerate = std::abs(src - dst) < (1.0f / 256.0f);
  for (int i = 0; i < 256; ++i) {
    const float raw_srca = static_cast<float>(i) / 255.0f;
    const float srca = apply_contrast(raw_srca, adjusted_contrast);
    float result = srca;
    if (!degenerate) {
      const float dsta = 1.0f - srca;
      const float lin_out = lin_src * srca + dsta * lin_dst;
      const float out = from_luma(dst_gamma, lin_out);
      result = (out - dst) / (src - dst);  // 反解 blitter 的编码空间混合
    }
    table[static_cast<std::size_t>(i)] =
        static_cast<std::uint8_t>(std::lround(255.0f * result));
  }
  return table;
}

// ── SkTMaskGamma<3,3,3>（SkScalerContext.h:51）──────────────────────

/// 每通道 3 bit 亮度分桶。Skia 注：2 bit 在 Chromium UI 上偏绿。
inline constexpr int kLumBits = 3;
inline constexpr int kNumTables = 1 << kLumBits;
inline constexpr int kTableWidth = 256;

/// 3 bit → 8 bit（sk_t_scale255<3>：左移后按 3 位步长铺满）。
[[nodiscard]] inline auto scale255_3(std::uint8_t base) noexcept -> std::uint8_t {
  const std::uint32_t v = (static_cast<std::uint32_t>(base) << 5) |
                          (static_cast<std::uint32_t>(base) << 2) |
                          (static_cast<std::uint32_t>(base) >> 1);
  return static_cast<std::uint8_t>(v);
}

[[nodiscard]] inline auto canonical_channel(std::uint8_t c) noexcept -> std::uint8_t {
  return scale255_3(static_cast<std::uint8_t>(c >> (8 - kLumBits)));
}

/// 一个 (contrast, gamma) 组合对应的 8 张表，以及**按文字色挑表**的结果。
///
/// ⚠ 桶的索引是**文字色的通道值**，不是覆盖率。这在 Skia 里是硬语义：
/// `preBlend(rec.getLuminanceColor())`（`SkScalerContext.cpp:173`）→
/// `r_index = SkColorGetR(color) >> lum_shift`（`SkMaskGamma.h:237`）。
/// 校正的方向性正是靠它成立的：表里用 `dst = 1 − src` 猜背景，
/// 于是**浅色文字**（桶 7）查到的表给的是“亮字压暗底”的补偿曲线，
/// 与黑字的表在**同一条覆盖率上取值完全不同**。
///
/// ��过的错（2026-12-03 修）：曾经在这里按覆盖率 `channel_value` 取桶
/// （`tables[value >> 5]`），那等于“边缘越实、猜的背景越暗”，
/// 结果是同一个字形随覆盖率跨越 8 个桶去查 8 张语义互斥的表——
/// 表现是边缘**中间调被抽走**（过渡带压成很暗/很亮两档：发糊又发胖）、
/// 桶边界处 a' 跳 15~19/255（频闪）。详见 `docs/SKIA_TEXT_PORT.md`。
struct MaskGamma {
  std::array<std::array<std::uint8_t, kTableWidth>, kNumTables> tables{};
  bool linear{true};

  [[nodiscard]] auto is_linear() const noexcept -> bool { return linear; }

  /// 按**通道值**取表（`SkTMaskPreBlend` 的索引方式）。
  ///
  /// 调用方传的必须是**文字色**的通道值：`preblend()` 就是那个正规入口，
  /// 直接拿覆盖率来调是把语义用反了（见上面的反例）。
  [[nodiscard]] auto table_for(std::uint8_t channel_value) const noexcept
      -> const std::array<std::uint8_t, kTableWidth>& {
    return tables[static_cast<std::size_t>(channel_value >> (8 - kLumBits))];
  }

  /// 三通道各一张表（`SkTMaskGamma<3,3,3>` 的 PreBlend 撕裂片）。
  ///
  /// `linear` 时三个指针为空，表示“不施加校正”——与 Skia 的
  /// `SkTMaskPreBlend::isApplicable()` 同义（对比度 0 且 gamma 1 的捷径）。
  ///
  /// **为什么按通道分开**：`SkTMaskGamma<R,G,B>` 的桶是按通道独立的，
  /// 彩色文字（如淡蓝注释）三个通道落在不同桶里，共用一个桶就等于
  /// 把色相往灰度上拉——这是 Skia 特意做成 3,3,3 而不是 3,3,1 的原因。
  struct PreBlend {
    const std::uint8_t* r{nullptr};
    const std::uint8_t* g{nullptr};
    const std::uint8_t* b{nullptr};

    [[nodiscard]] auto applicable() const noexcept -> bool { return g != nullptr; }

    /// 三个通道都落在同一桶时（黑/白/灰文字，即绝大多数情况）的等价表。
    [[nodiscard]] auto gray() const noexcept -> const std::uint8_t* { return g; }
  };

  /// 按**文字色**挑表（`SkTMaskGamma::preBlend`）。
  ///
  /// 逐字节对应 Skia：`r_index = (SkColorGetR(color) >> lum_shift) * kTableWidth`
  /// （`SkMaskGamma.h:236-239`，`lum_shift = 8 - kMaxLumBits`）。
  ///
  /// ⚠ `rgb` 是 **0xRRGGBB（不含 alpha）**，不是 Skia 的 `SkColor`（0xAARRGGBB）。
  /// 这个口径必须只有一种：曾把缺省值写成 `0x000000FF`（把 alpha 当成了 B），
  /// 于是“黑色”被解读成三通道 (0,0,255) —— 灰度路径（只查绿表）与
  /// 亚像素路径（逐通道）就查到了**不同的表**，同一字形的两份墨量差 17%。
  [[nodiscard]] auto preblend(std::uint32_t rgb) const noexcept -> PreBlend {
    if (is_linear()) return PreBlend{};
    constexpr unsigned kShift = 8U - static_cast<unsigned>(kLumBits);
    const auto bucket = [](std::uint32_t channel) noexcept -> std::size_t {
      return static_cast<std::size_t>(channel >> kShift) % kNumTables;
    };
    return PreBlend{tables[bucket((rgb >> 16U) & 0xFFU)].data(),
                    tables[bucket((rgb >> 8U) & 0xFFU)].data(),
                    tables[bucket(rgb & 0xFFU)].data()};
  }

  /// contrast 为 0 且 gamma 为 1 时不建表（CachedMaskGamma 的 linear 捷径）。
  [[nodiscard]] static auto build(float contrast, float gamma) -> MaskGamma {
    MaskGamma out;
    if (contrast == 0.0f && gamma == 1.0f) return out;
    out.linear = false;
    for (int i = 0; i < kNumTables; ++i) {
      out.tables[static_cast<std::size_t>(i)] =
          build_correcting_lut(scale255_3(static_cast<std::uint8_t>(i)), contrast, gamma);
    }
    return out;
  }
};

// ── 12 项三组 FIR（SkScalerContext.cpp:373-447）──────────────────────

inline constexpr int kSamplesPerPixel = 4;
inline constexpr int kLcdPerPixel = 3;
inline constexpr int kFirTaps = kSamplesPerPixel * kLcdPerPixel;

/// ## 两套系数：Skia 原版 与 “窄核”
///
/// 原版（`kFirCoefficients`）由高斯核算出（5 采样 = 3σ，对应 contrast 0x110），
/// 见 Skia 的 `tools/generate_fir_coeff.py`。每组之和为 **0x110 > 0x100**，
/// 这是**有意**的：超过 1 的部分模拟墨水扩散。
///
/// 它的问题（实测对比 VSCode / DirectWrite）：σ≈1.67 采样（0.42 像素），
/// **横向扩散明显偏大**。同一段文字下 gbcode 的墨迹总量比 VSCode 多 7%，
/// 而实心像素占比反而低 2.4 个百分点——多出来的全是中间调灰边，
/// 观感就是“通体发光、没有一段干净的白”。
///
/// 窄核则：
///   · σ 收紧到 ~0.9 采样（0.23 像素），横向扩散减半；
///   · 三通道中心间距从 1.2 采样缩到 0.9，色边也跟着变窄；
///   · 每组之和**归一到 0x100**（不做墨水扩散），总墨量不再多 6.25%。
///
/// 两者都保留：原版是“逐位对齐 Skia”的基准（回归要靠它），
/// 窄核是实际使用的观感取向。由 `fir_pixel` 的 `narrow` 参数选。
inline constexpr std::array<std::array<std::uint32_t, kFirTaps>, kLcdPerPixel>
    kFirCoefficients = {{
        {0x03, 0x0b, 0x1c, 0x33, 0x40, 0x39, 0x24, 0x10, 0x05, 0x01, 0x00, 0x00},
        {0x00, 0x02, 0x08, 0x16, 0x2b, 0x3d, 0x3d, 0x2b, 0x16, 0x08, 0x02, 0x00},
        {0x00, 0x00, 0x01, 0x05, 0x10, 0x24, 0x39, 0x40, 0x33, 0x1c, 0x0b, 0x03},
    }};

/// **窄核**系数（σ≈0.90 采样、中心间距 0.90、每组和恰好 0x100）。
///
/// 生成方式：以高斯 `exp(-(i-c)²/2σ²)` 采样 12 项，归一到 256 后四舍五入，
/// 舍入误差补在中心项（保证每组和精确等于 0x100，不多也不少）。
///
/// 与 `kFirCoefficients` 的三处差别：
///   · **σ 0.90 vs 1.67**——横向扩散减半，灰边不再“通体发光”；
///   · **中心间距 0.90 vs 1.20**——红蓝色边跟着变窄；
///   · **总和 0x100 vs 0x110**——不再额外加 6.25% 墨量。
inline constexpr std::array<std::array<std::uint32_t, kFirTaps>, kLcdPerPixel>
    kFirCoefficientsNarrow = {{
        {0x00, 0x00, 0x00, 0x08, 0x39, 0x72, 0x41, 0x0b, 0x01, 0x00, 0x00, 0x00},
        {0x00, 0x00, 0x00, 0x01, 0x0b, 0x41, 0x72, 0x39, 0x08, 0x00, 0x00, 0x00},
        {0x00, 0x00, 0x00, 0x00, 0x01, 0x0e, 0x49, 0x6f, 0x32, 0x07, 0x00, 0x00},
    }};

/// 一个输出像素的三个通道 FIR 值（**恒为 R→G→B 顺序**，尚未查表）。
///
/// `src` 为横轴 4 采样的覆盖率缓冲（长度 sample_width），像素 px 的窗口起于 4·px。
/// 每通道用各自的系数，取自己的输出并丢弃其余 3/4——这就是三组 FIR 的含义。
/// BGR 排列属于绘制层的字节布局，不在此处交换（否则两处都改会抵消）。
///
/// `narrow`：用哪套系数。
///   · `false` → `kFirCoefficients`（原版 Skia，逐位可对照）；
///   · `true`  → `kFirCoefficientsNarrow`（σ 减半、不做墨水扩散）。
///
/// ## 为何是“换核”而不是“混合”
///
/// 早先这里有个 `sharpness` 参数，做法是把 FIR 结果与“本像素 4 采样均值”
/// 线性混合。实测**作用不大**：它只是把已扩散的灰边往回收一点，
/// 而卷积形状本身没变——中心峰值依旧不够高，格子边界依旧有拖尾。
///
/// 直接换一套更窄的系数才是治本的：σ 从 1.67 收到 0.90，中心项权重从
/// 0x3d(61) 提到 0x72(114)，一个 1 像素宽的笔画能真正打满，而不是被摊成
/// 两个 60%。同时总和归一到 0x100，去掉原版那 6.25% 的“墨水扩散”。
[[nodiscard]] inline auto fir_pixel(const std::uint8_t* src, int sample_width, int px,
                                    bool narrow = false) noexcept
    -> std::array<std::uint8_t, kLcdPerPixel> {
  const auto& coeffs = narrow ? kFirCoefficientsNarrow : kFirCoefficients;
  const int sample_x = px * kSamplesPerPixel;
  std::array<int, kLcdPerPixel> acc{0, 0, 0};
  const int begin = sample_x - kSamplesPerPixel;
  const int first = begin < 0 ? 0 : begin;
  const int last = sample_x + 2 * kSamplesPerPixel < sample_width
                       ? sample_x + 2 * kSamplesPerPixel
                       : sample_width;
  for (int i = first; i < last; ++i) {
    const int coeff_index = i - begin;
    if (coeff_index < 0 || coeff_index >= kFirTaps) continue;
    const int value = src[i];
    for (int c = 0; c < kLcdPerPixel; ++c) {
      acc[static_cast<std::size_t>(c)] +=
          static_cast<int>(coeffs[static_cast<std::size_t>(c)]
                                 [static_cast<std::size_t>(coeff_index)]) *
          value;
    }
  }
  std::array<std::uint8_t, kLcdPerPixel> out{};
  for (int c = 0; c < kLcdPerPixel; ++c) {
    const int v = acc[static_cast<std::size_t>(c)] / 0x100;   // 整数除法，向下取整
    out[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(v < 255 ? v : 255);
  }
  return out;
}

/// 灰度（A8）路径：三通道 FIR 后取平均，再只查**绿**表。
///
/// 这是最易复刻错的一处——A8 用的不是三张表各查一次，而是先平均、只查绿表。
/// 照抄该语义才能保证 kGenA8FromLCD（大字号/几何未知时的降级）与 Skia 一致
/// （`SkScalerContext.cpp:430-435`：`a = (r+g+b)/3; a = maskPreBlend.fG[a];`）。
template <typename GreenLut>
[[nodiscard]] inline auto fir_pixel_to_a8(const std::uint8_t* src, int sample_width, int px,
                                          GreenLut&& green_lut, bool narrow = false) noexcept
    -> std::uint8_t {
  const auto rgb = fir_pixel(src, sample_width, px, narrow);
  const auto mean = static_cast<std::uint8_t>((rgb[0] + rgb[1] + rgb[2]) / 3);
  return green_lut(mean);
}

// ── 参数量化（SkScalerContext.h:88-101）─────────────────────────────

/// gamma：2.6 定点（×64 截断）。对比度：8 bit（×255 四舍五入）。
[[nodiscard]] inline auto internal_gamma(float g) noexcept -> std::uint8_t {
  return static_cast<std::uint8_t>(g * (1 << 6));
}
[[nodiscard]] inline auto internal_contrast(float c) noexcept -> std::uint8_t {
  return static_cast<std::uint8_t>((c * ((1 << 8) - 1)) + 0.5f);
}
/// 建表必须用**量化后**还原的值，否则与 Skia 差一档。
[[nodiscard]] inline auto external_gamma(std::uint8_t g) noexcept -> float {
  return static_cast<float>(g) / static_cast<float>(1 << 6);
}
[[nodiscard]] inline auto external_contrast(std::uint8_t c) noexcept -> float {
  return static_cast<float>(c) / static_cast<float>((1 << 8) - 1);
}

// ── Skia 默认值 ─────────────────────────────────────────────────────

/// SK_GAMMA_EXPONENT（SkTypes.h:85）：0.0 表示 sRGB。
inline constexpr float kDefaultGamma = 0.0f;
/// SK_GAMMA_CONTRAST（SkTypes.h:93）：0.5。
/// 取值低了小字发灰（但"正确地发灰"），高了彩边更重且削弱部分覆盖的平滑作用。
inline constexpr float kDefaultContrast = 0.5f;

}  // namespace st::text::skia

#endif  // ST_TEXT_SKIA_GLYPH_HPP
