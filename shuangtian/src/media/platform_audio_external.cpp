#include "st/media/platform_audio_external.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "st/core/process.hpp"
#include "st/core/time.hpp"

namespace st::media {

namespace {

/// 一个候选播放器：可执行文件 + 把原始 PCM 从 stdin 喂进去的参数。
struct Candidate {
  std::string program{};
  std::vector<std::string> args{};
  /// 参数的占位替换：`{rate}` / `{channels}`。
  [[nodiscard]] auto with_format(std::int32_t rate, std::int32_t channels) const
      -> std::vector<std::string> {
    std::vector<std::string> out;
    out.reserve(args.size());
    for (const auto& arg : args) {
      std::string expanded = arg;
      for (const auto& [token, value] :
           {std::pair<std::string, std::string>{"{rate}", std::to_string(rate)},
            std::pair<std::string, std::string>{"{channels}", std::to_string(channels)}}) {
        if (const auto at = expanded.find(token); at != std::string::npos) {
          expanded.replace(at, token.size(), value);
        }
      }
      out.push_back(std::move(expanded));
    }
    return out;
  }
};

/// 探测顺序与理由见头文件。全部按"从 stdin 吃 S16_LE 原始 PCM"配置。
[[nodiscard]] auto candidates() -> std::vector<Candidate> {
  return {
      {"aplay", {"-q", "-f", "S16_LE", "-r", "{rate}", "-c", "{channels}", "-t", "raw", "-"}},
      {"paplay", {"--raw", "--format=s16le", "--rate={rate}", "--channels={channels}"}},
      {"ffplay", {"-nodisp", "-autoexit", "-loglevel", "quiet", "-f", "s16le", "-ar", "{rate}",
                  "-ac", "{channels}", "-i", "pipe:0"}},
      {"afplay", {"-f", "{rate}", "-c", "{channels}"}},
  };
}

class ExternalPlayerBackend final : public AudioBackend {
 public:
  ExternalPlayerBackend(std::string program, Candidate candidate)
      : program_(std::move(program)), candidate_(std::move(candidate)) {}

  ~ExternalPlayerBackend() override { stop(); }

  [[nodiscard]] auto name() const -> std::string override { return program_; }

  [[nodiscard]] auto submit(const PcmClip& clip) -> Status override {
    stop();
    const auto args = candidate_.with_format(clip.sample_rate, clip.channels);
    auto handle = std::make_unique<st::process::StreamHandle>();
    handle->open(program_, args, {}, false);
    if (!handle->valid()) {
      return st::unexpected(ErrorCode::Io,
                            std::format("无法启动 {} 播放音频", program_));
    }
    // 原始 PCM 能一次性写进管道：aplay/ffplay 会在读的同时播，管道写满就阻塞——
    // 所以写必须放到后台线程，否则 UI 线程会被一段 3 分钟的音乐卡住整个时长。
    const std::vector<std::int16_t> samples = clip.samples;
    const std::int32_t channels = std::max(1, clip.channels);
    {
      const std::scoped_lock lock(mutex_);
      handle_ = std::move(handle);
      total_frames_ = static_cast<std::int64_t>(samples.size() / static_cast<std::size_t>(channels));
      started_at_ms_ = st::time::now_ms();
      stop_requested_ = false;
      finished_ = false;
      paused_ = false;
    }
    // `std::jthread`：析构自动 join，取消走 stop_token（CONVENTIONS.md R12）。
    writer_ = std::jthread(
        [this, samples, channels](std::stop_token token) {
          const std::size_t total_bytes = samples.size() * sizeof(std::int16_t);
          const auto* bytes = reinterpret_cast<const char*>(samples.data());  // lint-allow: L6
          std::size_t written = 0;
          // 分块写：一次写整段会要求管道容量大于数据量，而真实管道只有 64KB。
          constexpr std::size_t kChunk = 16U * 1024U;
          while (written < total_bytes && !token.stop_requested()) {
            const std::size_t size = std::min(kChunk, total_bytes - written);
            std::optional<st::process::StreamHandle>* slot = nullptr;
            (void)slot;
            bool ok = false;
            {
              const std::scoped_lock lock(mutex_);
              if (handle_ == nullptr) break;
              ok = handle_->write(std::string_view(bytes + written, size));
            }
            if (!ok) break;
            written += size;
          }
          {
            const std::scoped_lock lock(mutex_);
            if (handle_ != nullptr) handle_->close_write();
          }
        });
    return {};
  }

  void pause() override {
    // 外部播放器没有统一的暂停协议：SIGSTOP 在 Windows 不存在、`aplay` 也没有控制口。
    // 如实记为"不支持暂停"，由上层退化成 stop（不要把 paused 置真而声音还在响）。
    const std::scoped_lock lock(mutex_);
    paused_ = false;
  }

  [[nodiscard]] auto resume() -> Status override {
    return st::unexpected(ErrorCode::Unsupported,
                          std::format("{} 后端不支持暂停/继续", program_));
  }

  void stop() override {
    {
      const std::scoped_lock lock(mutex_);
      stop_requested_ = true;
    }
    if (writer_.joinable()) writer_.request_stop();
    writer_ = std::jthread{};
    std::unique_ptr<st::process::StreamHandle> handle;
    {
      const std::scoped_lock lock(mutex_);
      handle = std::move(handle_);
    }
    if (handle != nullptr) {
      handle->close_write();
      handle->terminate();
      (void)handle->finish();
    }
  }

  [[nodiscard]] auto played_frames() const -> std::int64_t override {
    // 拿不到硬件位置（见头文件）：返回 0 让上层用墙钟推算，而不是编一个数。
    return 0;
  }

  [[nodiscard]] auto finished() const -> bool override {
    const std::scoped_lock lock(mutex_);
    if (handle_ == nullptr) return true;
    if (finished_) return true;
    // 子进程还活着 = 还在播（子进程退出意味着放完了）。
    return !handle_->still_running();
  }

 private:
  std::string program_{};
  Candidate candidate_{};
  mutable std::mutex mutex_{};
  std::unique_ptr<st::process::StreamHandle> handle_{};
  std::jthread writer_{};
  std::int64_t total_frames_{0};
  std::int64_t started_at_ms_{0};
  bool stop_requested_{true};
  bool finished_{false};
  bool paused_{false};
};

}  // namespace

auto create_external_player_backend() -> std::unique_ptr<AudioBackend> {
  for (auto& candidate : candidates()) {
    const auto found = st::process::which(candidate.program);
    if (!found.has_value()) continue;
    return std::make_unique<ExternalPlayerBackend>(*found, candidate);
  }
  return nullptr;
}

}  // namespace st::media
