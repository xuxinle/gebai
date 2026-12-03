#pragma once

/// 颜色管线：线性 ↔ sRGB 与色调映射。
///
/// ## 为什么需要它（实测诊断）
///
/// `software_scene.cpp` 现在是这样存的：
/// ```cpp
/// const float gain = scale * lighting.exposure;
/// return Vec3{clamp01(color.x*gain), ...};   // ← 线性值
/// ...
/// canvas_.set_pixel(..., Color{uint8(lit.x*255), ...});   // ← 当成 sRGB 存
/// ```
///
/// 两处错，而且都是"看不出哪里错、只觉得不对"的那种：
///
/// 1. **线性值当 sRGB 存**：0.5 线性 ≈ 0.735 sRGB。整幅画面**系统性偏暗**，
///    暗部细节被压死。这不是调参能救的——它是一条错误的曲线。
/// 2. **先 clamp 再存**：`clamp01` 把 HDR 截断在 1.0。高光、日光、自发光
///    全部糊成一片纯白。做 PBR 之前不改这里，等于把错误放大。
///
/// ## 与 Blender 的对应
///
/// - sRGB 分段公式与 `gpu_shader_colorspace.bsl.hh` 的
///   `scene_linear_to_rec709_srgb` 同一组常数（0.04045 / 12.92 / 1.055 / 2.4）。
/// - 色调映射：**AgX 有实现**（`ToneMap::Agx`，Troy Sobotka 拟合版，与 Blender
///   早期实现同源）。它与 Blender 的完整 AgX（OpenColorIO LUT）差别在于：
///   只做基变换、不做色域映射、对比度固定。够用于“观感一致”，不追逐像素相同。
///   量化差异见 `tools/tone_map_measure`。
///
/// ## 三条纪律
///
/// 1. **两条腿（软件 / GPU）必须用同一套函数**——否则"降级"就变成"另一种长相"。
/// 2. **默认不改变现有画面**：`Exposure` 与 `ToneMap::None` 组合下，
///    输出与改动前逐像素相同（渐进采用，老场景不受影响）。
/// 3. 所有函数是**纯函数**（无状态、无静态缓存）：确定性是裁云逐帧复现的前提。

#pragma once

#include <cmath>
#include <cstdint>

#include "st/math/color.hpp"
#include "st/math/matrix.hpp"

namespace st::raster {

/// 色调映射算子。
///
/// 选择依据（都是解析式，可逐点断言）：
/// - `None`：不映射，只 clamp。**默认值**，保证老场景逐像素不变。
/// - `Reinhard`：`x/(1+x)`。最简，暗部压得住，高光会灰。
/// - `Aces`：Narkowicz 2015 的 ACES 近似（电影感，高光滚降柔和）。
/// - `Filmic`：Uncharted 2 的 Hable 曲线（对比更强，暗部更暗）。
enum class ToneMap : std::uint8_t {
  None = 0,
  Reinhard = 1,
  Aces = 2,
  Filmic = 3,
  /// AgX（Blender 4.x 默认 view transform）。
  ///
  /// 与上面三个的本质差别：它们是**逐色道**的 S 曲线，高饱和亮部会冲成纯色；
  /// AgX 先转到宽色度空间、在三维里压亮度，能保住高光色相与层次。
  Agx = 4,
  /// **ACESFilmic，与 three.js r160 逐式同构**（2026-11-06）。
  ///
  /// 与 `Aces`（Narkowicz 近似）的差别是可实测的：同一线性输入，两条曲线
  /// 的 8bit 输出系统性差 **6~14 级**（中调区最大）。
  ///
  /// | 线性 | Narkowicz(`Aces`) | 本算子 | 差 |
  /// |---|---|---|---|
  /// | 0.05 | 59 | 50 | +9 |
  /// | 0.159 | 132 | 118 | +14 |
  /// | 0.30 | 177 | 165 | +12 |
  /// | 1.00 | 232 | 226 | +6 |
  ///
  /// 所以“与浏览器像素级对标”必须用这个算子——用 `Aces` 永远差一档。
  AcesThree = 5,
};

/// sRGB 编码：[0,1] 线性 → [0,1] 非线性（用于存进 8bit 缓冲）。
///
/// 分段点 0.0031308 对应 0.04045 的解码侧；两段在分段点连续
/// （验证见 `tests/raster_color_pipeline_test.cpp`）。
[[nodiscard]] auto linear_to_srgb(float linear) noexcept -> float;

/// sRGB 解码：[0,1] 非线性 → [0,1] 线性（读入纹理/颜色时用）。
[[nodiscard]] auto srgb_to_linear(float srgb) noexcept -> float;

/// 三分量版本（逐通道，无矩阵——我们只处理 Rec.709 原色）。
[[nodiscard]] auto linear_to_srgb(math::Vec3 linear) noexcept -> math::Vec3;
[[nodiscard]] auto srgb_to_linear(math::Vec3 srgb) noexcept -> math::Vec3;

/// 8bit 量化：线性值 → sRGB 字节。**这是存盘前的最后一步**。
///
/// 负数按 0 处理、超过 1 按 1（sRGB 编码前必须先 clamp——编码函数定义域是 [0,1]）。
[[nodiscard]] auto linear_to_srgb8(float linear) noexcept -> std::uint8_t;

/// 色调映射：HDR 线性值 → [0,1] **线性值**（之后再做 sRGB 编码）。
///
/// 顺序不能反：先编码再映射等于在非线性空间做曲线，暗部会被压得不均匀。
///
/// ## 一个必须知道的例外：`ToneMap::Agx`
///
/// 它的返回值**已经是显示编码值**（幂 2.4），不能再过 `linear_to_srgb8`。
///
/// 为何这样设计：Blender 的 AgX 是 OCIO LUT（`AgX_Base_sRGB.cube`），
/// 那个 LUT 的产物**本身就是幂 2.4 编码的影像**（文件头注释逐字：
/// 「the end image formation will be from -10 to 6.5 encoded in power 2.4」）。
/// 要拿到它的值就必须走完这条链，拆不开。
///
/// 实现上不能在 `tone_map` 里把它“退编码”成线性——那会引入一次
/// `pow(x,2.4)` 再 `pow(x,1/2.4)` 的往返，量化损失不可逆。所以把
/// 「这个算子输出已编码」的事实告知调用方，由 `encode_pixel` 判断。
[[nodiscard]] auto tone_map(math::Vec3 hdr, ToneMap op) noexcept -> math::Vec3;

/// 该算子的输出是否**已经显示编码**（即不能再做 sRGB 编码）。
///
/// 只有 `Agx` 是 `true`（见 `tone_map` 的说明）；其余算子输出线性值。
[[nodiscard]] auto tone_map_outputs_encoded(ToneMap op) noexcept -> bool;

/// 单通道版本（供探针逐算子对照）。
[[nodiscard]] auto tone_map_channel(float x, ToneMap op) noexcept -> float;

/// 完整输出链：HDR 线性 → 曝光 → 色调映射 → sRGB 编码 → 8bit。
///
/// 抽成一个函数而不是让调用方拼三步：**顺序错了画面就错了**，
/// 而顺序错误很难从画面上定位（它看起来像"配色不对"）。
[[nodiscard]] auto encode_pixel(math::Vec3 hdr_linear, float exposure,
                                ToneMap op) noexcept -> math::Color;

}  // namespace st::raster
