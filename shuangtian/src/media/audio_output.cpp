#include "st/media/audio_output.hpp"

#include <algorithm>
#include <format>
#include <mutex>

#include "st/core/time.hpp"
#include "st/media/audio_backend.hpp"
#include "st/media/platform_audio_external.hpp"
#if defined(_WIN32)
#include "st/media/platform_audio_win32.hpp"
#endif
namespace st::media {

namespace {

/// 没有后端时的显式占位：**不是**静默空实现，`submit` 会给出能看懂的失败。
class NullBackend final : public AudioBackend {
 public:
  [[nodiscard]] auto name() const -> std::string override { return {}; }
  [[nodiscard]] auto submit(const PcmClip& clip) -> Status override {
    (void)clip;
    return st::unexpected(ErrorCode::Unsupported, "本机没有可用的音频输出后端");
  }
  void pause() override {}
  [[nodiscard]] auto resume() -> Status override {
    return st::unexpected(ErrorCode::Unsupported, "本机没有可用的音频输出后端");
  }
  void stop() override {}
  [[nodiscard]] auto played_frames() const -> std::int64_t override { return 0; }
  [[nodiscard]] auto finished() const -> bool override { return true; }
};

}  // namespace

struct AudioOutput::Impl {
  std::unique_ptr<AudioBackend> backend{std::make_unique<NullBackend>()};
  std::string error{};
  std::function<void()> on_finished{};
  float volume{1.0f};
  /// 墙钟兜底：后端报不出位置时按提交时刻推算（暂停要记账）。
  std::int64_t started_at_ms{0};
  std::int64_t paused_at_ms{0};
  double duration{0.0};
  bool ever_submitted{false};
  mutable std::mutex mutex{};

  [[nodiscard]] auto has_backend() const -> bool {
    return backend != nullptr && !backend->name().empty();
  }
};

auto AudioOutput::available() -> bool { return !backend_name().empty(); }

auto create_platform_backend() -> std::unique_ptr<AudioBackend> {
#if defined(_WIN32)
  if (auto backend = create_waveout_backend(); backend) return backend;
#endif
  return create_external_player_backend();
}

auto AudioOutput::backend_name() -> std::string {
  const auto backend = create_platform_backend();
  return backend ? backend->name() : std::string{};
}
AudioOutput::AudioOutput() : impl_(std::make_unique<Impl>()) {
  if (auto backend = create_platform_backend(); backend && !backend->name().empty()) {
    impl_->backend = std::move(backend);
  }
}

AudioOutput::~AudioOutput() = default;
AudioOutput::AudioOutput(AudioOutput&& other) noexcept = default;
auto AudioOutput::operator=(AudioOutput&& other) noexcept -> AudioOutput& = default;

auto AudioOutput::submit(const PcmClip& clip) -> Status {
  const std::scoped_lock lock(impl_->mutex);
  impl_->error.clear();
  if (!impl_->has_backend()) {
    impl_->error = "本机没有可用的音频输出后端";
    return st::unexpected(ErrorCode::Unsupported, impl_->error);
  }
  if (clip.empty()) {
    impl_->error = "提交的音频为空";
    return st::unexpected(ErrorCode::Invalid, impl_->error);
  }
  // 音量在提交前做缩放：不是所有后端都能在播放中改音量，
  // 而"设了音量但它不生效"是最让人困惑的一类静默失败。
  PcmClip scaled = clip;
  if (impl_->volume != 1.0f) {
    const float gain = impl_->volume;
    for (auto& sample : scaled.samples) {
      const float value = static_cast<float>(sample) * gain;
      sample = static_cast<std::int16_t>(std::clamp(value, -32768.0f, 32767.0f));
    }
  }
  const auto status = impl_->backend->submit(scaled);
  if (!status) {
    impl_->error = status.error().to_string();
    return status;
  }
  impl_->started_at_ms = st::time::now_ms();
  impl_->paused_at_ms = 0;
  impl_->duration = scaled.duration_seconds();
  impl_->ever_submitted = true;
  return {};
}

void AudioOutput::pause() {
  const std::scoped_lock lock(impl_->mutex);
  if (!impl_->has_backend()) return;
  impl_->backend->pause();
  impl_->paused_at_ms = st::time::now_ms();
}

auto AudioOutput::resume() -> Status {
  const std::scoped_lock lock(impl_->mutex);
  if (!impl_->has_backend()) {
    return st::unexpected(ErrorCode::Unsupported, "本机没有可用的音频输出后端");
  }
  const auto status = impl_->backend->resume();
  if (!status) impl_->error = status.error().to_string();
  return status;
}

void AudioOutput::stop() {
  const std::scoped_lock lock(impl_->mutex);
  if (!impl_->has_backend()) return;
  impl_->backend->stop();
  impl_->started_at_ms = 0;
  impl_->paused_at_ms = 0;
}

auto AudioOutput::state() const -> PlaybackState {
  const std::scoped_lock lock(impl_->mutex);
  if (!impl_->has_backend()) return PlaybackState::Idle;
  if (!impl_->ever_submitted) return PlaybackState::Idle;
  if (!impl_->error.empty()) return PlaybackState::Failed;
  if (impl_->paused_at_ms != 0) return PlaybackState::Paused;
  if (impl_->backend->finished()) return PlaybackState::Idle;
  return PlaybackState::Playing;
}

auto AudioOutput::position_seconds() const -> double {
  const std::scoped_lock lock(impl_->mutex);
  if (!impl_->has_backend() || !impl_->ever_submitted) return 0.0;
  // 位置优先信后端的帧计数（它与硬件时钟同步）；后端报 0 说明它做不到，
  // 那时用墙钟推算，并夹在时长内（不要给出超过时长的时间）。
  const std::int64_t frames = impl_->backend->played_frames();
  if (frames > 0) return static_cast<double>(frames) / 44100.0;
  const std::int64_t reference = impl_->paused_at_ms != 0 ? impl_->paused_at_ms : st::time::now_ms();
  const double elapsed = static_cast<double>(reference - impl_->started_at_ms) / 1000.0;
  return std::clamp(elapsed, 0.0, impl_->duration);
}

auto AudioOutput::duration_seconds() const -> double {
  const std::scoped_lock lock(impl_->mutex);
  return impl_->duration;
}

auto AudioOutput::last_error() const -> const std::string& { return impl_->error; }

void AudioOutput::set_on_finished(std::function<void()> callback) {
  const std::scoped_lock lock(impl_->mutex);
  impl_->on_finished = std::move(callback);
}

void AudioOutput::set_volume(float volume) {
  const std::scoped_lock lock(impl_->mutex);
  impl_->volume = std::clamp(volume, 0.0f, 1.0f);
}

auto AudioOutput::volume() const noexcept -> float { return impl_->volume; }

}  // namespace st::media