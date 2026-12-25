// WAV 编解码回归：量化规则、格式往返、损坏输入如实报错。
//
// 为什么这些断言值得写：WAV 的字节布局一旦错，症状不是"崩溃"而是"能播但声音不对"
// （半音量/爆音/左右错位）。听感问题极难定位，而字节级的往返是可判的。

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "st/codec/wav.hpp"
#include "st/test/test.hpp"
namespace {

using st::codec::wav::Buffer;
using st::codec::wav::SampleFormat;

/// 正弦采样（用于往返比对；不用随机数，失败信息可复现）。
[[nodiscard]] auto make_sine(std::int32_t rate, std::size_t frames, double frequency) -> Buffer {
  Buffer buffer = Buffer::mono(rate, frames);
  for (std::size_t i = 0; i < frames; ++i) {
    const double t = static_cast<double>(i) / static_cast<double>(rate);
    buffer.channels[0][i] = static_cast<float>(std::sin(2.0 * 3.14159265358979323846 * frequency * t) * 0.5);
  }
  return buffer;
}

}  // namespace

ST_TEST(wav_int16_roundtrip_preserves_samples) {
  const auto source = make_sine(44100, 2000U, 440.0);
  const auto encoded = st::codec::wav::encode(source, SampleFormat::Int16);
  ST_REQUIRE(encoded.has_value());
  const auto decoded = st::codec::wav::decode(*encoded);
  ST_REQUIRE(decoded.has_value());
  ST_CHECK(decoded->sample_rate == 44100);
  ST_CHECK(decoded->channel_count() == 1U);
  ST_REQUIRE(decoded->frame_count() == source.frame_count());
  // 16 位量化的误差上限是 1 LSB（1/32768 ≈ 3.05e-5）；留一倍余量吸收四舍五入。
  float worst = 0.0f;
  for (std::size_t i = 0; i < source.frame_count(); ++i) {
    worst = std::max(worst, std::abs(decoded->channels[0][i] - source.channels[0][i]));
  }
  ST_CHECK(worst <= 1.0f / 16384.0f);
}

ST_TEST(wav_float32_transfers_overrun_without_clipping) {
  // 浮点格式**不做夹取**：母带处理要保持过冲信息。这是与整型格式刻意的差异。
  Buffer buffer = Buffer::mono(48000, 8U);
  buffer.channels[0] = {0.0f, 0.5f, -0.5f, 1.4f, -1.4f, 0.25f, -0.25f, 0.0f};
  const auto encoded = st::codec::wav::encode(buffer, SampleFormat::Float32);
  ST_REQUIRE(encoded.has_value());
  const auto decoded = st::codec::wav::decode(*encoded);
  ST_REQUIRE(decoded.has_value());
  ST_REQUIRE(decoded->frame_count() == 8U);
  // 位级往返：浮点格式不该有任何量化。
  ST_CHECK(decoded->channels[0][3] == 1.4f);
  ST_CHECK(decoded->channels[0][4] == -1.4f);
}

ST_TEST(wav_int16_clamps_instead_of_wrapping) {
  // 夹取 vs 回绕：越界样本回绕会变成**反相爆音**（+1.2 变成 -0.8），
  // 而夹取只是削波。判据取"符号不变且幅度被压到满值附近"。
  Buffer buffer = Buffer::mono(44100, 4U);
  buffer.channels[0] = {1.5f, -1.5f, 2.0f, -2.0f};
  const auto encoded = st::codec::wav::encode(buffer, SampleFormat::Int16);
  ST_REQUIRE(encoded.has_value());
  const auto decoded = st::codec::wav::decode(*encoded);
  ST_REQUIRE(decoded.has_value());
  ST_CHECK(decoded->channels[0][0] > 0.99f);
  ST_CHECK(decoded->channels[0][1] < -0.99f);
  ST_CHECK(decoded->channels[0][2] > 0.99f);
  ST_CHECK(decoded->channels[0][3] < -0.99f);
}

ST_TEST(wav_stereo_channels_stay_separate) {
  // 声道错位是最阴的一类缺陷：听感上"左右反了"，而字节级往返能钉死它。
  Buffer buffer = Buffer::silence(44100, 2U, 16U);
  for (std::size_t i = 0; i < 16U; ++i) {
    buffer.channels[0][i] = 0.75f;   // 右声道全正
    buffer.channels[1][i] = -0.75f;  // 左声道全负
  }
  const auto encoded = st::codec::wav::encode(buffer, SampleFormat::Int16);
  ST_REQUIRE(encoded.has_value());
  const auto decoded = st::codec::wav::decode(*encoded);
  ST_REQUIRE(decoded.has_value());
  ST_CHECK(decoded->channel_count() == 2U);
  ST_CHECK(decoded->channels[0][0] > 0.7f);
  ST_CHECK(decoded->channels[1][0] < -0.7f);
}

ST_TEST(wav_int24_roundtrip_uses_three_bytes) {
  const auto source = make_sine(96000, 500U, 1000.0);
  const auto encoded = st::codec::wav::encode(source, SampleFormat::Int24);
  ST_REQUIRE(encoded.has_value());
  // 24 位单声道 500 帧 = 1500 字节 + 44 字节头。
  ST_CHECK(encoded->size() == 44U + 1500U);
  const auto decoded = st::codec::wav::decode(*encoded);
  ST_REQUIRE(decoded.has_value());
  ST_REQUIRE(decoded->frame_count() == 500U);
  float worst = 0.0f;
  for (std::size_t i = 0; i < 500U; ++i) {
    worst = std::max(worst, std::abs(decoded->channels[0][i] - source.channels[0][i]));
  }
  ST_CHECK(worst <= 1.0f / 8388608.0f);
}

ST_TEST(wav_decode_rejects_non_riff_without_crashing) {
  // 输入不是 WAV 时必须**如实报错**，而不是解出一堆噪声
  // （噪声会让"文件坏了"和"格式不支持"分不清）。
  const std::vector<std::uint8_t> garbage(64U, 0x7FU);
  const auto decoded = st::codec::wav::decode(garbage);
  ST_CHECK(!decoded.has_value());
  const std::vector<std::uint8_t> tiny{0x52U, 0x49U, 0x46U, 0x46U};
  const auto short_input = st::codec::wav::decode(tiny);
  ST_CHECK(!short_input.has_value());
}

ST_TEST(wav_encode_rejects_invalid_buffer) {
  Buffer empty{};
  ST_CHECK(!st::codec::wav::encode(empty).has_value());
  Buffer bad_rate = Buffer::mono(0, 10U);
  ST_CHECK(!st::codec::wav::encode(bad_rate).has_value());
}

ST_TEST(wav_buffer_duration_matches_rate) {
  const auto buffer = Buffer::mono(44100, 44100U);
  ST_CHECK(std::abs(buffer.duration_seconds() - 1.0) < 1e-9);
  const auto silent = Buffer::mono(48000, 96000U);
  ST_CHECK(std::abs(silent.duration_seconds() - 2.0) < 1e-9);
}
