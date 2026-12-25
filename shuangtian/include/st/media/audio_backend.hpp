#pragma once

/// **音频播放后端的内部接口**（`st::media::AudioBackend`）。
///
/// 本头是 `st/media` 的**内部契约**，不是给应用用的 API（应用看 `audio_output.hpp`）。
/// 之所以要单独一个头：平台实现（`src/media/platform_audio_*.cpp`）需要看到同一个
/// 接口声明，而它们不该把 `AudioOutput` 的 pimpl 拖进来。
///
/// 接口面刻意只有六个动作——它描述的是"**把一段 PCM 送出去**"，不是混音器、
/// 不是音频引擎。所有音乐/效果/调度的复杂度留在 `st::media::synth`（纯计算、可测）。

#include <cstdint>
#include <memory>
#include <string>

#include "st/core/error.hpp"
#include "st/media/audio_output.hpp"

namespace st::media {

class AudioBackend {
 public:
  virtual ~AudioBackend() = default;

  /// 后端名（界面/日志用；空串表示"这个后端不可用"）。
  [[nodiscard]] virtual auto name() const -> std::string = 0;
  /// 提交并开始播放。返回前数据必须已被后端接管（调用方的缓冲可以释放）。
  [[nodiscard]] virtual auto submit(const PcmClip& clip) -> Status = 0;
  virtual void pause() = 0;
  [[nodiscard]] virtual auto resume() -> Status = 0;
  virtual void stop() = 0;
  /// 已播**帧数**（按提交时的采样率折算成秒）。
  ///
  /// 返回 0 = 这个后端报不出位置（上层改用墙钟推算）。**不要**为了"看起来有数"
  /// 返回一个猜值——那会让 `AudioOutput::position_seconds` 的系统性偏差藏在这里。
  [[nodiscard]] virtual auto played_frames() const -> std::int64_t = 0;
  /// 是否已**自然**播完（被 `stop()` 掉的不算）。
  [[nodiscard]] virtual auto finished() const -> bool = 0;
};

/// 创建本平台后端（无可用后端返回 `nullptr`——如实降级，不造假实现）。
[[nodiscard]] auto create_platform_backend() -> std::unique_ptr<AudioBackend>;

/// 供后端实现复用：把 16 位交织 PCM 转成 32 位浮点（部分后端的原生格式）。
///
/// 为什么留在公共处而不是各后端各写：`/ (1<<15)` 这类换算一旦写错，
/// 症状是"音量小了 6dB"，听感上只会被当成"这音乐怎么这么轻"。
[[nodiscard]] inline auto to_float_samples(const PcmClip& clip) -> std::vector<float> {
  std::vector<float> out;
  out.reserve(clip.samples.size());
  for (const auto sample : clip.samples) out.push_back(static_cast<float>(sample) / 32768.0f);
  return out;
}

}  // namespace st::media
