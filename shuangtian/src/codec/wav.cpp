#include "st/codec/wav.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <format>
#include <string>
#include <string_view>

#include "st/core/fs.hpp"

namespace st::codec::wav {

namespace {

/// RIFF 编码的小端写入（WAV 全部多字节字段都是小端，与宿主字节序无关）。
void put_u16(std::vector<std::uint8_t>& out, std::uint16_t value) {
  out.push_back(static_cast<std::uint8_t>(value & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
}

void put_u32(std::vector<std::uint8_t>& out, std::uint32_t value) {
  out.push_back(static_cast<std::uint8_t>(value & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((value >> 24U) & 0xFFU));
}

void append_ascii(std::vector<std::uint8_t>& out, std::string_view text) {
  for (const char ch : text) out.push_back(static_cast<std::uint8_t>(ch));
}

[[nodiscard]] auto read_u16(std::span<const std::uint8_t> data, std::size_t at) -> std::uint16_t {
  if (at + 2U > data.size()) return 0U;
  return static_cast<std::uint16_t>(static_cast<std::uint16_t>(data[at]) |
                                    (static_cast<std::uint16_t>(data[at + 1U]) << 8U));
}

[[nodiscard]] auto read_u32(std::span<const std::uint8_t> data, std::size_t at) -> std::uint32_t {
  if (at + 4U > data.size()) return 0U;
  return static_cast<std::uint32_t>(data[at]) |
         (static_cast<std::uint32_t>(data[at + 1U]) << 8U) |
         (static_cast<std::uint32_t>(data[at + 2U]) << 16U) |
         (static_cast<std::uint32_t>(data[at + 3U]) << 24U);
}

[[nodiscard]] auto tag_at(std::span<const std::uint8_t> data, std::size_t at) -> std::string {
  if (at + 4U > data.size()) return {};
  return std::string(reinterpret_cast<const char*>(data.data() + at), 4U);  // lint-allow: L6 字节视作标识符
}

/// 一个采样 → 整型值（夹取后四舍五入）。
[[nodiscard]] auto to_int(float sample, float scale) -> std::int32_t {
  const float clamped = std::clamp(sample, -1.0f, 1.0f);
  const float scaled = clamped * scale;
  // 正半区映射：满值 1.0 对应 (scale-1)，所以先乘再夹一次，避免 +1.0 溢出到负半区。
  const double rounded = std::lround(static_cast<double>(scaled));
  const double limit = static_cast<double>(scale) - 1.0;
  return static_cast<std::int32_t>(std::clamp(rounded, -limit - 1.0, limit));
}

}  // namespace

auto Buffer::frame_count() const noexcept -> std::size_t {
  if (channels.empty()) return 0U;
  std::size_t shortest = channels.front().size();
  for (const auto& channel : channels) shortest = std::min(shortest, channel.size());
  return shortest;
}

auto Buffer::duration_seconds() const noexcept -> double {
  if (sample_rate <= 0) return 0.0;
  return static_cast<double>(frame_count()) / static_cast<double>(sample_rate);
}

auto Buffer::silence(std::int32_t sample_rate, std::size_t channel_count, std::size_t frame_count)
    -> Buffer {
  Buffer buffer;
  buffer.sample_rate = sample_rate;
  buffer.channels.assign(channel_count, std::vector<float>(frame_count, 0.0f));
  return buffer;
}

auto Buffer::mono(std::int32_t sample_rate, std::size_t frame_count) -> Buffer {
  return silence(sample_rate, 1U, frame_count);
}

auto encode(const Buffer& buffer, SampleFormat format) -> Result<std::vector<std::uint8_t>> {
  const std::size_t channel_count = buffer.channel_count();
  const std::size_t frames = buffer.frame_count();
  if (channel_count == 0U) {
    return st::unexpected(ErrorCode::Invalid, "WAV 编码：没有声道");
  }
  if (buffer.sample_rate <= 0) {
    return st::unexpected(ErrorCode::Invalid, "WAV 编码：采样率必须为正");
  }
  const int bits = bits_of(format);
  const std::size_t bytes_per_sample = static_cast<std::size_t>(bits / 8);
  const std::size_t block_align = bytes_per_sample * channel_count;
  const std::size_t data_bytes = block_align * frames;
  if (data_bytes > 0xFFFFFFFFULL - 64ULL) {
    return st::unexpected(ErrorCode::Overflow,
                          std::format("WAV 编码：数据量 {} 字节超出 RIFF 上限", data_bytes));
  }

  std::vector<std::uint8_t> out;
  out.reserve(44U + data_bytes);
  append_ascii(out, "RIFF");
  put_u32(out, static_cast<std::uint32_t>(36U + data_bytes));
  append_ascii(out, "WAVE");
  append_ascii(out, "fmt ");
  put_u32(out, 16U);
  // 格式码：1 = PCM 整数，3 = IEEE 浮点（WAVE_FORMAT_IEEE_FLOAT）。
  put_u16(out, format == SampleFormat::Float32 ? 3U : 1U);
  put_u16(out, static_cast<std::uint16_t>(channel_count));
  put_u32(out, static_cast<std::uint32_t>(buffer.sample_rate));
  put_u32(out, static_cast<std::uint32_t>(block_align *
                                          static_cast<std::size_t>(buffer.sample_rate)));
  put_u16(out, static_cast<std::uint16_t>(block_align));
  put_u16(out, static_cast<std::uint16_t>(bits));
  append_ascii(out, "data");
  put_u32(out, static_cast<std::uint32_t>(data_bytes));

  // 交织写入。整型走夹取 + 四舍五入（见头文件"量化规则"）。
  const float scale = static_cast<float>(1ULL << static_cast<unsigned>(bits - 1));
  for (std::size_t frame = 0; frame < frames; ++frame) {
    for (std::size_t channel = 0; channel < channel_count; ++channel) {
      const float sample = buffer.channels[channel][frame];
      switch (format) {
        case SampleFormat::Int16: {
          const auto value = static_cast<std::uint16_t>(to_int(sample, scale));
          put_u16(out, value);
          break;
        }
        case SampleFormat::Int24: {
          const std::int32_t value = to_int(sample, scale);
          const auto unsigned_value = static_cast<std::uint32_t>(value);
          out.push_back(static_cast<std::uint8_t>(unsigned_value & 0xFFU));
          out.push_back(static_cast<std::uint8_t>((unsigned_value >> 8U) & 0xFFU));
          out.push_back(static_cast<std::uint8_t>((unsigned_value >> 16U) & 0xFFU));
          break;
        }
        case SampleFormat::Float32: {
          // 浮动格式原样写（不夹取：母带处理要保持过冲）。
          const auto bits_value = std::bit_cast<std::uint32_t>(sample);
          put_u32(out, bits_value);
          break;
        }
      }
    }
  }
  return out;
}

auto decode(std::span<const std::uint8_t> bytes) -> Result<Buffer> {
  if (bytes.size() < 44U) {
    return st::unexpected(ErrorCode::Parse, "WAV 解码：文件太小（不足 44 字节头）");
  }
  if (tag_at(bytes, 0) != "RIFF" || tag_at(bytes, 8) != "WAVE") {
    return st::unexpected(ErrorCode::Parse, "WAV 解码：不是 RIFF/WAVE 文件");
  }

  std::uint16_t format_code = 0;
  std::uint16_t channel_count = 0;
  std::uint16_t block_align = 0;
  std::uint16_t bits = 0;
  std::int32_t sample_rate = 0;
  bool have_fmt = false;
  std::size_t data_offset = 0;
  std::size_t data_size = 0;

  // 逐块遍历：真实文件里 fmt 之后常有 LIST/fact/bext，跳过它们而不是报错。
  std::size_t cursor = 12U;
  while (cursor + 8U <= bytes.size()) {
    const std::string id = tag_at(bytes, cursor);
    const std::uint32_t size = read_u32(bytes, cursor + 4U);
    const std::size_t body = cursor + 8U;
    if (id == "fmt ") {
      if (body + 16U > bytes.size()) break;
      format_code = read_u16(bytes, body);
      channel_count = read_u16(bytes, body + 2U);
      sample_rate = static_cast<std::int32_t>(read_u32(bytes, body + 4U));
      block_align = read_u16(bytes, body + 12U);
      bits = read_u16(bytes, body + 14U);
      // WAVE_FORMAT_EXTENSIBLE(0xFFFE) 的格式码在 cbSize 之后的 SubFormat 前两字节，
      // 但其有效值与 1/3 相同；这里只需区分"整数/浮点"，见下。
      if (format_code == 0xFFFEU && size >= 40U && body + 26U <= bytes.size()) {
        format_code = read_u16(bytes, body + 24U);
      }
      have_fmt = true;
    } else if (id == "data") {
      data_offset = body;
      data_size = std::min<std::size_t>(size, bytes.size() - body);
    }
    // 块本身按偶数字节对齐（RIFF 规范），奇数长度要补一个填充字节。
    const std::size_t advance = 8U + size + (size % 2U);
    if (advance == 0U) break;
    cursor += advance;
  }

  if (!have_fmt || channel_count == 0U || data_offset == 0U) {
    return st::unexpected(ErrorCode::Parse, "WAV 解码：缺少 fmt/data 块");
  }
  if (sample_rate <= 0) {
    return st::unexpected(ErrorCode::Parse, "WAV 解码：采样率非法");
  }
  const std::size_t bytes_per_sample = static_cast<std::size_t>(bits / 8U);
  if (bytes_per_sample == 0U) {
    return st::unexpected(ErrorCode::Parse, std::format("WAV 解码：非法位深 {}", bits));
  }
  const std::size_t frame_bytes = bytes_per_sample * channel_count;
  if (block_align != 0U && block_align != frame_bytes) {
    return st::unexpected(ErrorCode::Parse,
                          std::format("WAV 解码：块对齐 {} 与声道×位深 {} 不符", block_align,
                                      frame_bytes));
  }
  const bool is_float = format_code == 3U;
  const bool is_int = format_code == 1U;
  if (!is_float && !is_int) {
    return st::unexpected(ErrorCode::Unsupported,
                          std::format("WAV 解码：不支持格式码 {}（只认 PCM/Float）", format_code));
  }
  if (is_int && bits != 16U && bits != 24U && bits != 32U) {
    return st::unexpected(ErrorCode::Unsupported,
                          std::format("WAV 解码：不支持 {} 位整数 PCM", bits));
  }
  if (is_float && bits != 32U) {
    return st::unexpected(ErrorCode::Unsupported,
                          std::format("WAV 解码：不支持 {} 位浮点", bits));
  }

  const std::size_t frames = data_size / frame_bytes;
  Buffer buffer = Buffer::silence(sample_rate, channel_count, frames);
  for (std::size_t frame = 0; frame < frames; ++frame) {
    for (std::size_t channel = 0; channel < channel_count; ++channel) {
      const std::size_t at = data_offset + frame * frame_bytes + channel * bytes_per_sample;
      float value = 0.0f;
      if (is_float) {
        value = std::bit_cast<float>(read_u32(bytes, at));
      } else if (bits == 16U) {
        const auto raw = static_cast<std::int16_t>(read_u16(bytes, at));
        value = static_cast<float>(raw) / 32768.0f;
      } else if (bits == 24U) {
        const std::uint32_t raw = static_cast<std::uint32_t>(read_u16(bytes, at)) |
                                  (static_cast<std::uint32_t>(bytes[at + 2U]) << 16U);
        // 24 位符号扩展：最高位是符号位。
        std::int32_t sign_extended = static_cast<std::int32_t>(raw);
        if ((raw & 0x800000U) != 0U) sign_extended = static_cast<std::int32_t>(raw | 0xFF000000U);
        value = static_cast<float>(sign_extended) / 8388608.0f;
      } else {
        value = static_cast<float>(static_cast<std::int32_t>(read_u32(bytes, at))) / 2147483648.0f;
      }
      buffer.channels[channel][frame] = value;
    }
  }
  return buffer;
}

auto write_file(std::string_view path, const Buffer& buffer, SampleFormat format) -> Status {
  const auto encoded = encode(buffer, format);
  if (!encoded) return st::forward_error(encoded.error());
  const auto parent = st::fs::ensure_parent(path);
  if (!parent) return parent;
  return st::fs::write_bytes(path, *encoded);
}

auto read_file(std::string_view path) -> Result<Buffer> {
  const auto bytes = st::fs::read_bytes(path);
  if (!bytes) return st::forward_error(bytes.error());
  return decode(std::span<const std::uint8_t>(bytes->data(), bytes->size()));
}

auto describe(std::span<const std::uint8_t> bytes) -> std::string {
  const auto decoded = decode(bytes);
  if (!decoded) return decoded.error().to_string();
  const auto& buffer = *decoded;
  return std::format("{}Hz {}ch {:.2f}s", buffer.sample_rate, buffer.channel_count(),
                     buffer.duration_seconds());
}

}  // namespace st::codec::wav
