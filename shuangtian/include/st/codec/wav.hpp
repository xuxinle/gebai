#pragma once

/// **WAV（RIFF/PCM）编解码**（`st::codec::wav`）：把 PCM 采样封装成文件字节、或从文件字节还原。
///
/// ## 为什么把它放进框架
///
/// 音频合成（`st::media`）、离线出片（`st::ext::VideoEncoder`）与任何"给用户一个能播放的
/// 文件"的路径，最后一步都是**把浮点采样变成可播放字节**。这一段此前在应用层各写一遍
/// （裁云 `render.cpp` 手拼 RIFF 头、逐样本量化），代价是：
///
/// - 采样率/位深/声道的字节序与对齐规则被抄成三份，改一处漏两处；
/// - 量化取整方向（截断 vs 四舍五入）不一致，同一段采样两个应用听起来音量不同；
/// - 越界样本（合成时的过冲）没夹取时，`std::uint16_t` 回绕会变成**爆音**而不是削波。
///
/// 它是**纯计算**（不碰系统 API、不碰文件），所以住在 `codec` 层而不是 `platform_*`：
/// 编解码的字节布局是全平台一致的契约，写盘由调用方用 `st::fs` 完成。
///
/// ## 支持范围（刻意窄）
///
/// 只做 **PCM 整数 / 32 位浮点、非扩展格式** 的 WAV：
///
/// | 格式 | 说明 |
/// |---|---|
/// | `Int16` | 最常见（CD 口径、ffmpeg 默认、播放器都认） |
/// | `Int24` | 24 位打包在 3 字节里（导出母带时用） |
/// | `Float32` | IEEE 浮点（内部处理链最省事的形态） |
///
/// 读到其它格式（ADPCM/A-law/压缩）时**如实报 `Unsupported`**，而不是解出一堆噪声——
/// 后者会让"这个文件坏了"和"这个格式不支持"分不清。
///
/// ## 为什么内部一律是 `float` 平面
///
/// 采样在合成/混音/加包络的全过程中用 `float`（`[-1.0, 1.0]` 期望范围，允许越界，
/// 写盘时夹取）。用整型做内部表示会让每次增益都引入量化误差，而耳朵对
/// "小而连续的误差"比对"一次的削波"敏感得多。

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "st/core/error.hpp"

namespace st::codec::wav {

/// 采样格式（写盘时指定；读盘时由文件头决定）。
enum class SampleFormat : std::uint8_t {
  Int16,    ///< 16 位有符号整数（最通用）
  Int24,    ///< 24 位有符号整数（打包 3 字节，母带/无损导出）
  Float32,  ///< 32 位 IEEE 浮点（内部处理链直出）
};

/// 位深（比特）。
[[nodiscard]] constexpr auto bits_of(SampleFormat format) noexcept -> int {
  switch (format) {
    case SampleFormat::Int16: return 16;
    case SampleFormat::Int24: return 24;
    case SampleFormat::Float32: return 32;
  }
  return 16;
}

/// 采样缓冲：**平面（planar）**存储，`channels[i]` 是第 i 个声道的全部采样。
///
/// 为什么是平面而不是交织：合成阶段每个声道是**独立**算出来的（不同音符/不同声像），
/// 交织会逼调用方每写一个采样就算一次步长，而平面是"一个声道一段连续内存"——
/// 也给就地处理（加包络、混响）留了最好的局部性。交织只在**写盘那一刻**发生一次。
struct Buffer {
  std::vector<std::vector<float>> channels{};  ///< [声道][采样]
  std::int32_t sample_rate{44100};

  [[nodiscard]] auto channel_count() const noexcept -> std::size_t { return channels.size(); }
  /// 采样帧数（各声道应等长；不一致时取最短，避免越界）。
  [[nodiscard]] auto frame_count() const noexcept -> std::size_t;
  [[nodiscard]] auto empty() const noexcept -> bool { return frame_count() == 0U; }
  /// 时长（秒）。
  [[nodiscard]] auto duration_seconds() const noexcept -> double;

  /// 建一个所有声道都归零的缓冲。
  [[nodiscard]] static auto silence(std::int32_t sample_rate, std::size_t channel_count,
                                    std::size_t frame_count) -> Buffer;
  /// 单声道便捷构造：`channels` 只有一项。
  [[nodiscard]] static auto mono(std::int32_t sample_rate, std::size_t frame_count) -> Buffer;
};

/// 把缓冲编码成 WAV 文件字节（完整文件，含 RIFF 头）。
///
/// 量化规则（与所有主流实现一致）：
/// - 整数格式把 `[-1, 1]` 线性映射到整型量程的**正半区**（乘以 `2^(bits-1)`），
///   越界样本**夹取**（不是回绕——回绕会变成爆音）；
/// - 取整用四舍五入（`std::lround`），截断会引入半 LSB 的系统性直流偏移；
/// - 浮动格式原样写（不做归一化/夹取：母带处理要保持过冲信息）。
[[nodiscard]] auto encode(const Buffer& buffer, SampleFormat format = SampleFormat::Int16)
    -> Result<std::vector<std::uint8_t>>;

/// 从 WAV 文件字节解码（只认 PCM/Float，见文件头）。
///
/// 会跳过未知的附加块（`LIST`/`fact`/`bext`…）——真实文件里它们很常见，
/// 遇到就报错会让"别的工具生成的正常文件"读不进来。
[[nodiscard]] auto decode(std::span<const std::uint8_t> bytes) -> Result<Buffer>;

/// 写盘（`encode` + `st::fs` 落文件；父目录自动创建）。
[[nodiscard]] auto write_file(std::string_view path, const Buffer& buffer,
                              SampleFormat format = SampleFormat::Int16) -> Status;

/// 读盘（`st::fs` 读字节 + `decode`）。
[[nodiscard]] auto read_file(std::string_view path) -> Result<Buffer>;

/// 文件头的简短描述（诊断/界面显示用，如 `44100Hz 2ch 16bit 3.42s`）。
[[nodiscard]] auto describe(std::span<const std::uint8_t> bytes) -> std::string;

}  // namespace st::codec::wav
