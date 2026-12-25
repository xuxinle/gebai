#pragma once

/// 颜色：sRGB 8 位直通 alpha（设计 token 与 API 层用）＋ 预乘转换（渲染缓冲用）＋ HSL 与对比度工具。
/// 约定：`Color` 是**直通 alpha**（straight alpha）；画布内部存**预乘**（premultiplied）以减少混合误差。

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>

#include "st/math/geometry.hpp"

namespace st::math {

struct Color {
  std::uint8_t r{0};
  std::uint8_t g{0};
  std::uint8_t b{0};
  std::uint8_t a{255};

  constexpr Color() noexcept = default;
  /// 三通道（不透明）——`Color{0, 0, 0}` 即纯黑。
  constexpr Color(std::uint8_t red, std::uint8_t green, std::uint8_t blue,
                  std::uint8_t alpha = 255) noexcept
      : r(red), g(green), b(blue), a(alpha) {}

  /// **整数字面量**构造：`Color{0xFF0000}` = 红、`Color{0x00FF00FF}` = 不透明绿。
  ///
  /// 为何提供它：写代码/写脚本时最自然的色值写法就是十六进制字面量，
  /// 而原来只能写 `Color{255, 0, 0}`——三个十进制数字既不好读也易错。
  ///
  /// 格式判据与 `from_hex` 一致（按**数值大小**猜）：
  ///   · `> 0xFFFFFF` → `0xRRGGBBAA`
  ///   · 否则 → `0xRRGGBB`（不透明）
  ///
  /// ⚠ 带前导零的 `RRGGBBAA` 会被当成 RGB（如 `0x0000008C` 想要黑 55%，
  /// 实际得到纯蓝）——要表达“高位为 0 且带 alpha”的色值请用 `from_rgba_hex`
  /// 或字符串写法 `"#0000008c"`。
  ///
  /// 不用 `explicit`：`Color c = 0xFF0000;` 是外围代码的常见写法，
  /// 而且**与三通道构造不构成重载冲突**（`uint32_t` 字面量不会隐式拆成三个 uint8_t）。
  /// 但 `int` 字面量（如 `0xFF0000` 未加 U 后缀）也会匹配它——这是想要的。
  constexpr Color(std::uint32_t value) noexcept  // NOLINT(google-explicit-constructor)
      : r(static_cast<std::uint8_t>((value > 0xFFFFFFU ? (value >> 24U) : (value >> 16U)) & 0xFFU)),
        g(static_cast<std::uint8_t>((value > 0xFFFFFFU ? (value >> 16U) : (value >> 8U)) & 0xFFU)),
        b(static_cast<std::uint8_t>((value > 0xFFFFFFU ? (value >> 8U) : value) & 0xFFU)),
        a(static_cast<std::uint8_t>(value > 0xFFFFFFU ? (value & 0xFFU) : 0xFFU)) {}

  /// **字符串**构造：`Color{"#ff0000"}` / `Color{"#ff000080"}`。
  ///
  /// 为何需要它：从配置/JSON/脚本里读出来的色值天然就是字符串；
  /// 没有这个构造每个调用点都得先 `parse` 再判空，写法冗长且容易忘判。
  ///
  /// 解析失败**不抛异常**（颜色不是会崩的东西）：退回**不透明黑**。
  /// 需要区分“解析失败”时用 `try_parse`。
  ///
  /// 支持：`#rgb` / `#rgba` / `#rrggbb` / `#rrggbbaa`（`#` 可省）。
  explicit Color(std::string_view css) noexcept : Color(try_parse(css).value_or(Color{})) {}

  /// 解析色值字符串；格式不对返回 `nullopt`。
  [[nodiscard]] static auto try_parse(std::string_view css) noexcept -> std::optional<Color>;

  friend constexpr auto operator==(Color lhs, Color rhs) noexcept -> bool {
    return lhs.r == rhs.r && lhs.g == rhs.g && lhs.b == rhs.b && lhs.a == rhs.a;
  }

  [[nodiscard]] static constexpr auto rgb(std::uint8_t red, std::uint8_t green, std::uint8_t blue)
      -> Color {
    return Color{red, green, blue, 255};
  }
  [[nodiscard]] static constexpr auto rgba(std::uint8_t red, std::uint8_t green, std::uint8_t blue,
                                           std::uint8_t alpha) -> Color {
    return Color{red, green, blue, alpha};
  }
  /// `0xRRGGBB` 或 `0xRRGGBBAA`（按**数值大小**猜格式）。
  ///
  /// ⚠️ 靠数值大小区分两种写法有个陷阱：**带前导零的 `RRGGBBAA` 会被当成 RGB**。
  /// 例如想写“黑色 55%”的 `0x0000008C`，它的值是 140 ≤ 0xFFFFFF，于是被当作
  /// `0x00008C`（纯蓝、不透明）——实测就是这条把深色主题的卡片阴影变成了蓝光。
  /// 只要 alpha 不是 0xFF、且高位字节有 0，就必须用 `from_rgba_hex`。
  [[nodiscard]] static constexpr auto from_hex(std::uint32_t value) noexcept -> Color {
    if (value > 0xFFFFFFU) {
      return Color{static_cast<std::uint8_t>((value >> 24U) & 0xFFU),
                   static_cast<std::uint8_t>((value >> 16U) & 0xFFU),
                   static_cast<std::uint8_t>((value >> 8U) & 0xFFU),
                   static_cast<std::uint8_t>(value & 0xFFU)};
    }
    return Color{static_cast<std::uint8_t>((value >> 16U) & 0xFFU),
                 static_cast<std::uint8_t>((value >> 8U) & 0xFFU),
                 static_cast<std::uint8_t>(value & 0xFFU), 255};
  }

  /// 显式 `0xRRGGBBAA`（8 位十六进制）——**不靠数值大小猜格式**。
  ///
  /// 设计令牌一律用这个：字面量都写成 8 位、末两位是 alpha，语义只有一种读法。
  [[nodiscard]] static constexpr auto from_rgba_hex(std::uint32_t value) noexcept -> Color {
    return Color{static_cast<std::uint8_t>((value >> 24U) & 0xFFU),
                 static_cast<std::uint8_t>((value >> 16U) & 0xFFU),
                 static_cast<std::uint8_t>((value >> 8U) & 0xFFU),
                 static_cast<std::uint8_t>(value & 0xFFU)};
  }

  /// 角度归一到 [0,360)。
  ///
  /// **自实现而不用 `std::fmod`**：MSVC 的标准库实现里 `std::fmod` 不是常量求值可用的，
  /// 而本函数必须在编译期可求值（主题色表是 `inline constexpr` 数据表）——用了它，
  /// MSVC 会对**每一个**间接包含本头的翻译单元报 `C3615: constexpr 函数不能生成常量表达式`。
  /// 顺手修正了旧实现（`fmod(hue + 360, 360)` 对 h 小于 -360 的输入会给出负值）的边界。
  [[nodiscard]] static constexpr auto wrap_degrees(float degrees) noexcept -> float {
    const int turns = static_cast<int>(degrees / 360.0f);  // 向零取整
    const float wrapped = degrees - 360.0f * static_cast<float>(turns);
    return wrapped < 0.0f ? wrapped + 360.0f : wrapped;
  }

  /// HSL（h ∈ [0,360)，s/l ∈ [0,1]）→ sRGB8。
  [[nodiscard]] static constexpr auto from_hsl(float hue, float saturation, float lightness,
                                               std::uint8_t alpha = 255) noexcept -> Color {    const float h = wrap_degrees(hue) / 360.0f;
    const float s = clamp01(saturation);
    const float l = clamp01(lightness);
    const auto channel = [](float p, float q, float t) constexpr noexcept -> float {
      if (t < 0.0f) t += 1.0f;
      if (t > 1.0f) t -= 1.0f;
      if (t < 1.0f / 6.0f) return p + (q - p) * 6.0f * t;
      if (t < 1.0f / 2.0f) return q;
      if (t < 2.0f / 3.0f) return p + (q - p) * (2.0f / 3.0f - t) * 6.0f;
      return p;
    };
    const float q = l < 0.5f ? l * (1.0f + s) : l + s - l * s;
    const float p = 2.0f * l - q;
    const auto quantize = [](float value) constexpr noexcept -> std::uint8_t {
      const float scaled = clamp01(value) * 255.0f + 0.5f;
      return static_cast<std::uint8_t>(scaled);
    };
    return Color{quantize(channel(p, q, h + 1.0f / 3.0f)), quantize(channel(p, q, h)),
                 quantize(channel(p, q, h - 1.0f / 3.0f)), alpha};
  }

  [[nodiscard]] constexpr auto with_alpha(std::uint8_t alpha) const noexcept -> Color {
    return Color{r, g, b, alpha};
  }

  /// sRGB8 → HSL。`hue` 单位为度（[0,360)），`saturation`/`lightness` ∈ [0,1]。
  ///
  /// 为何需要它：按主题基色“换色相但保留明暗语气”的场合（如分支图的
  /// 泳道自动取色）必须能拆出色相再重组；只靠 `from_hsl` 单程无法从主题色
  /// 拿回自己的饱和度/亮度。
  [[nodiscard]] constexpr auto to_hsl() const noexcept
      -> std::tuple<float, float, float> {
    const float rf = static_cast<float>(r) / 255.0f;
    const float gf = static_cast<float>(g) / 255.0f;
    const float bf = static_cast<float>(b) / 255.0f;
    const float maximum = std::max({rf, gf, bf});
    const float minimum = std::min({rf, gf, bf});
    const float lightness = (maximum + minimum) * 0.5f;
    const float delta = maximum - minimum;
    if (delta <= 0.0f) return {0.0f, 0.0f, lightness};   // 灰阶：无彩色
    const float saturation =
        lightness > 0.5f ? delta / (2.0f - maximum - minimum) : delta / (maximum + minimum);
    float hue = 0.0f;
    if (maximum == rf) {
      hue = (gf - bf) / delta + (gf < bf ? 6.0f : 0.0f);
    } else if (maximum == gf) {
      hue = (bf - rf) / delta + 2.0f;
    } else {
      hue = (rf - gf) / delta + 4.0f;
    }
    return {hue * 60.0f, saturation, lightness};
  }

  [[nodiscard]] constexpr auto with_alpha_f(float alpha) const noexcept -> Color {
    const float scaled = clamp01(alpha) * 255.0f + 0.5f;
    return Color{r, g, b, static_cast<std::uint8_t>(scaled)};
  }
  [[nodiscard]] constexpr auto scale_alpha(float factor) const noexcept -> Color {
    const float scaled = clamp01(static_cast<float>(a) / 255.0f * factor) * 255.0f + 0.5f;
    return Color{r, g, b, static_cast<std::uint8_t>(scaled)};
  }
  [[nodiscard]] constexpr auto to_hex() const noexcept -> std::uint32_t {
    return (static_cast<std::uint32_t>(r) << 24U) | (static_cast<std::uint32_t>(g) << 16U) |
           (static_cast<std::uint32_t>(b) << 8U) | static_cast<std::uint32_t>(a);
  }
  [[nodiscard]] auto to_css() const -> std::string;  /// 与白色/黑色按**比例**调亮调暗（交互态 hover/active 用）。
  ///
  /// ⚠ 比例语义有个隐含缺陷：色值越接近满值，同样比例的实际变化越小;
  /// 到 `255` 时调亮恒为 0。需要“肯定看得见的一点点亮”时用 `offset_lightness`。
  [[nodiscard]] auto lighten(float amount) const noexcept -> Color;
  [[nodiscard]] auto darken(float amount) const noexcept -> Color;
  /// 按**绝对量**（−1..+1 的归一化亮度增量）调亮/调暗（负数为暗）。
  ///
  /// 为何需要它：面内微渐变要的是“跨过至少 1 个 8 位量化台阶的坡”，
  /// 而比例式调亮在两端都会失效——亮色卡片 `#fffaf6` 再调亮 0.4% 在 R 通道封顶，
  /// 暗色面板 `rgb(24,30,42)` 调亮 0.4% 只有 0.1/255，舍入后为 0。
  /// 实测后果：用比例式做的渐变，侧栏空白 50 行的行均值跨度依然是 **0.00**（等于没画）。
  [[nodiscard]] auto offset_lightness(float delta) const noexcept -> Color;
  [[nodiscard]] auto mix(const Color& other, float t) const noexcept -> Color;
};

/// 线性插值（含 alpha）。
[[nodiscard]] auto lerp(const Color& from, const Color& to, float t) noexcept -> Color;

/// 预乘（渲染缓冲像素布局：R',G',B',A）。
[[nodiscard]] constexpr auto premultiply(const Color& color) noexcept -> std::uint32_t {
  const std::uint32_t alpha = color.a;
  const std::uint32_t red = (static_cast<std::uint32_t>(color.r) * alpha + 127U) / 255U;
  const std::uint32_t green = (static_cast<std::uint32_t>(color.g) * alpha + 127U) / 255U;
  const std::uint32_t blue = (static_cast<std::uint32_t>(color.b) * alpha + 127U) / 255U;
  return (red << 24U) | (green << 16U) | (blue << 8U) | alpha;
}

/// 预乘像素 → 直通颜色。
[[nodiscard]] constexpr auto unpremultiply(std::uint32_t pixel) noexcept -> Color {
  const std::uint32_t alpha = pixel & 0xFFU;
  if (alpha == 0U) return Color{0, 0, 0, 0};
  const auto unscale = [alpha](std::uint32_t channel) constexpr noexcept -> std::uint8_t {
    const std::uint32_t value = (channel * 255U + alpha / 2U) / alpha;
    return static_cast<std::uint8_t>(value > 255U ? 255U : value);
  };
  return Color{unscale((pixel >> 24U) & 0xFFU), unscale((pixel >> 16U) & 0xFFU),
               unscale((pixel >> 8U) & 0xFFU), static_cast<std::uint8_t>(alpha)};
}

/// 相对亮度（WCAG 2.1，用于对比度校验）。
[[nodiscard]] auto relative_luminance(const Color& color) noexcept -> float;

/// 对比度比（1.0 ~ 21.0）；WCAG AA 正文要求 ≥ 4.5。
[[nodiscard]] auto contrast_ratio(const Color& foreground, const Color& background) noexcept -> float;

/// 在前景/背景对比度不足时把前景调向黑或白，直到达到目标（设计系统自检用）。
[[nodiscard]] auto ensure_contrast(const Color& foreground, const Color& background,
                                   float target = 4.5f) noexcept -> Color;

}  // namespace st::math
