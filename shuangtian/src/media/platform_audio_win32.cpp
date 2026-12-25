#include "st/media/platform_audio_win32.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <format>
#include <mutex>
#include <string>
#include <vector>

#include "st/core/dynlib.hpp"

// 平台边界：本文件是 `CONVENTIONS.md` §10 第 1 条的**受控例外**——
// Windows 系统头只允许出现在 `platform_*` 文件里，而本文件就是那个单点。
// lint-allow: L6 系统 API 边界（winmm 的函数指针与结构体）
#if defined(_WIN32)
#include <windows.h>
#include <mmsystem.h>

namespace st::media {

namespace {

/// `waveOut` 的最小符号集（只有真正用到的那些，缺一个就用不了）。
///
/// 为什么不 `#pragma comment(lib, "winmm")` + 直接调：静态依赖会让**没有音频设备**
/// 的服务器在模块加载期就失败，而这里要的是"探测不到就降级"。`LoadLibrary`
/// 让"没有 winmm / 没有设备"都变成可处理的返回值。
struct WinmmApi {
  st::dynlib::Library library{};
  decltype(&::waveOutOpen) open{nullptr};
  decltype(&::waveOutPrepareHeader) prepare{nullptr};
  decltype(&::waveOutUnprepareHeader) unprepare{nullptr};
  decltype(&::waveOutWrite) write{nullptr};
  decltype(&::waveOutReset) reset{nullptr};
  decltype(&::waveOutClose) close{nullptr};
  decltype(&::waveOutPause) pause{nullptr};
  decltype(&::waveOutRestart) restart{nullptr};
  decltype(&::waveOutGetPosition) get_position{nullptr};
  decltype(&::waveOutGetNumDevs) device_count{nullptr};

  [[nodiscard]] auto valid() const -> bool {
    return library.valid() && open != nullptr && prepare != nullptr && unprepare != nullptr &&
           write != nullptr && reset != nullptr && close != nullptr && pause != nullptr &&
           restart != nullptr && get_position != nullptr && device_count != nullptr;
  }
};

/// 进程级单例（`LoadLibrary` 不卸载；见 `st::dynlib` 的说明）。
///
/// 用 `constinit` 而不是可变全局：`st::dynlib::Library` 的构造是平凡的，
/// 这里只在首次调用时填函数指针。
struct WinmmState {
  WinmmApi api{};
  bool loaded{false};
};

auto winmm() -> WinmmApi& {
  // 静态局部 + 首次构造：`CONVENTIONS.md` R11 允许这种"只初始化一次、之后只读"的形态
  // （mozart 意义上的函数级缓存），它不引入跨线程可变状态。
  static WinmmState state = [] {
    WinmmState created{};
    created.api.library = st::dynlib::open("winmm.dll");
    if (created.api.library.valid()) {
      created.api.open = reinterpret_cast<decltype(created.api.open)>(  // lint-allow: L6 系统符号
          created.api.library.symbol("waveOutOpen"));
      created.api.prepare = reinterpret_cast<decltype(created.api.prepare)>(  // lint-allow: L6
          created.api.library.symbol("waveOutPrepareHeader"));
      created.api.unprepare = reinterpret_cast<decltype(created.api.unprepare)>(  // lint-allow: L6
          created.api.library.symbol("waveOutUnprepareHeader"));
      created.api.write = reinterpret_cast<decltype(created.api.write)>(  // lint-allow: L6
          created.api.library.symbol("waveOutWrite"));
      created.api.reset = reinterpret_cast<decltype(created.api.reset)>(  // lint-allow: L6
          created.api.library.symbol("waveOutReset"));
      created.api.close = reinterpret_cast<decltype(created.api.close)>(  // lint-allow: L6
          created.api.library.symbol("waveOutClose"));
      created.api.pause = reinterpret_cast<decltype(created.api.pause)>(  // lint-allow: L6
          created.api.library.symbol("waveOutPause"));
      created.api.restart = reinterpret_cast<decltype(created.api.restart)>(  // lint-allow: L6
          created.api.library.symbol("waveOutRestart"));
      created.api.get_position = reinterpret_cast<decltype(created.api.get_position)>(  // lint-allow: L6
          created.api.library.symbol("waveOutGetPosition"));
      created.api.device_count = reinterpret_cast<decltype(created.api.device_count)>(  // lint-allow: L6
          created.api.library.symbol("waveOutGetNumDevs"));
    }
    created.loaded = created.api.valid();
    return created;
  }();
  return state.api;
}

/// `WAVEHDR` 必须在整个播放期存活：`waveOutWrite` 只登记指针，硬件回调里才读它。
struct Block {
  WAVEHDR header{};
  std::vector<std::int16_t> pcm{};
};

class WaveOutBackend final : public AudioBackend {
 public:
  WaveOutBackend() = default;
  ~WaveOutBackend() override { close_device(); }

  [[nodiscard]] auto name() const -> std::string override { return "winmm"; }

  [[nodiscard]] auto available() const -> bool {
    auto& api = winmm();
    if (!api.valid()) return false;
    return api.device_count() > 0U;
  }

  [[nodiscard]] auto submit(const PcmClip& clip) -> Status override {
    auto& api = winmm();
    if (!api.valid()) {
      return st::unexpected(ErrorCode::Unsupported, "winmm 不可用");
    }
    close_device();
    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = static_cast<WORD>(clip.channels);
    format.nSamplesPerSec = static_cast<DWORD>(clip.sample_rate);
    format.wBitsPerSample = 16;
    format.nBlockAlign = static_cast<WORD>(format.nChannels * 2);
    format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
    format.cbSize = 0;

    HWAVEOUT handle{nullptr};
    const auto opened = api.open(&handle, WAVE_MAPPER, &format, 0, 0, CALLBACK_NULL);
    if (opened != MMSYSERR_NOERROR || handle == nullptr) {
      return st::unexpected(ErrorCode::Unsupported,
                            std::format("waveOutOpen 失败（{}）", opened));
    }
    {
      const std::scoped_lock lock(mutex_);
      device_ = handle;
      sample_rate_ = clip.sample_rate;
      block_ = std::make_unique<Block>();
      block_->pcm = clip.samples;
      block_->header.lpData = reinterpret_cast<LPSTR>(block_->pcm.data());  // lint-allow: L6
      block_->header.dwBufferLength =
          static_cast<DWORD>(block_->pcm.size() * sizeof(std::int16_t));
    }
    block_->header.dwUser = reinterpret_cast<DWORD_PTR>(this);  // lint-allow: L6 回调用不到，填 0 也行
    if (api.prepare(device_, &block_->header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
      close_device();
      return st::unexpected(ErrorCode::Io, "waveOutPrepareHeader 失败");
    }
    if (api.write(device_, &block_->header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
      close_device();
      return st::unexpected(ErrorCode::Io, "waveOutWrite 失败");
    }
    {
      const std::scoped_lock lock(mutex_);
      total_frames_ = static_cast<std::int64_t>(block_->pcm.size() / static_cast<std::size_t>(std::max(1, clip.channels)));
      stopped_ = false;
      finished_ = false;
      paused_ = false;
    }
    return {};
  }

  void pause() override {
    auto& api = winmm();
    const std::scoped_lock lock(mutex_);
    if (device_ == nullptr || !api.valid()) return;
    api.pause(device_);
    paused_ = true;
  }

  [[nodiscard]] auto resume() -> Status override {
    auto& api = winmm();
    const std::scoped_lock lock(mutex_);
    if (device_ == nullptr || !api.valid()) {
      return st::unexpected(ErrorCode::Invalid, "没有正在播放的音频");
    }
    api.restart(device_);
    paused_ = false;
    return {};
  }

  void stop() override {
    auto& api = winmm();
    {
      const std::scoped_lock lock(mutex_);
      if (device_ == nullptr || !api.valid()) return;
      api.reset(device_);
      stopped_ = true;
    }
    close_device();
  }

  [[nodiscard]] auto played_frames() const -> std::int64_t override {
    auto& api = winmm();
    const std::scoped_lock lock(mutex_);
    if (device_ == nullptr || !api.valid() || sample_rate_ <= 0) return 0;
    MMTIME time{};
    time.wType = TIME_SAMPLES;
    if (api.get_position(device_, &time, sizeof(MMTIME)) != MMSYSERR_NOERROR ||
        time.wType != TIME_SAMPLES) {
      return 0;
    }
    return static_cast<std::int64_t>(time.u.sample);
  }

  [[nodiscard]] auto finished() const -> bool override {
    const std::scoped_lock lock(mutex_);
    if (device_ == nullptr) return true;
    if (stopped_) return true;
    // WHDR_DONE 由驱动置位：那一位就是"这段缓冲播完了"的权威判据。
    return (block_ != nullptr) && ((block_->header.dwFlags & WHDR_DONE) != 0U);
  }

 private:
  void close_device() {
    auto& api = winmm();
    std::unique_ptr<Block> block;
    HWAVEOUT handle{nullptr};
    {
      const std::scoped_lock lock(mutex_);
      block = std::move(block_);
      handle = device_;
      device_ = nullptr;
    }
    if (handle == nullptr) return;
    if (!api.valid()) return;
    if (block != nullptr) {
      api.unprepare(handle, &block->header, sizeof(WAVEHDR));
    }
    api.close(handle);
  }

  mutable std::mutex mutex_{};
  HWAVEOUT device_{nullptr};
  std::unique_ptr<Block> block_{};
  std::int32_t sample_rate_{44100};
  std::int64_t total_frames_{0};
  bool stopped_{true};
  bool finished_{false};
  bool paused_{false};
};

}  // namespace

auto create_waveout_backend() -> std::unique_ptr<AudioBackend> {
  auto backend = std::make_unique<WaveOutBackend>();
  if (!backend->available()) return nullptr;
  return backend;
}

}  // namespace st::media

#else

namespace st::media {

auto create_waveout_backend() -> std::unique_ptr<AudioBackend> { return nullptr; }

}  // namespace st::media

#endif
