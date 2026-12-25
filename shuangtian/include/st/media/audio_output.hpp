#pragma once

/// **音频播放**（`st::media::AudioOutput`）：把一段 PCM 送到声卡。
///
/// ## 为什么必须有（框架的硬缺口）
///
/// 霜天有完整的绘制、文本、三维、视频解码，但**一个能出声的通道都没有**：
/// 任何"要出声"的应用（曲谱播放、提示音、语音合成播放、游戏音效）只能自己
/// 写平台分支调 `waveOut` / `snd_pcm` / `CoreAudio`。那违反 `CONVENTIONS.md` §10
/// 第一条（系统头只能出现在 `platform_*` 里），实际后果是"想出声的应用都是单平台"。
///
/// 本接口只做**一件事**：给一段交织 PCM，播出去，能停、能问进度。
/// 它刻意**不做混音器**——混音是 `st::media::synth` 的事（纯计算），
/// 播放器只负责搬运。这样播放后端可以是一段几十行的平台代码，
/// 而音乐的复杂度全部留在可测试的纯计算层。
///
/// ## 后端形态（运行时探测，缺失如实降级）
///
/// | 平台 | 首选 | 回退 |
/// |---|---|---|
/// | Windows | `winmm`（`waveOut*`，经 `LoadLibrary` 可选加载） | 无（`available()==false`） |
/// | Linux | 外部命令 `aplay`/`paplay`/`ffplay`（子进程喂 stdin） | 无 |
/// | macOS | 外部命令 `afplay` | 无 |
///
/// **为什么 Linux 不用 ALSA/PulseAudio 直连**：目标机器常常有运行库而无 `-dev` 头
/// （`CONVENTIONS.md` §1 已经为 X11/Wayland 记过这条教训），且 ALSA 头在容器里
/// 经常不存在。外部播放器（`aplay -`）是"有就用、没有就如实报不支持"的形态，
/// 与 `st::ext::VideoDecoder` 对 ffmpeg 的取舍同一条理由。
///
/// Windows 走 `LoadLibrary("winmm.dll")` 而不静态链接：`waveOut` 在无音频设备的
/// 服务器上会让整个模块加载失败，而这里要的是"探测不到就降级"。
///
/// ## 线程契约
///
/// `submit` 是非阻塞的（一经送达就返回）；进度用 `position_seconds()` 查。
/// 所有方法都**不是**线程安全的：按 `CONVENTIONS.md` §3.5，调用方在 UI 线程持有它，
/// 后端自己的回调线程只写内部原子量。
///
/// ## 与 `CONVENTIONS.md` §11 的关系
///
/// 背景线程只写自己的缓冲区与原子量，绝不碰 UI 树；`on_finished` 回调
/// 也**在后端线程**触发——要更新界面请经 `app::Tasks::post_ui`。

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "st/core/error.hpp"

namespace st::media {

/// 交织 PCM 的一段（提交给播放器的最小单位）。
///
/// 采样格式固定为 **16 位有符号整数、交织**——那是所有平台后端的公共方言
/// （`waveOut` 的 `WAVE_FORMAT_PCM`、`aplay` 的 `S16_LE`、`afplay` 的默认），
/// 往上转一次比让每个后端各写一套转换便宜得多。
struct PcmClip {
  std::vector<std::int16_t> samples{};  ///< 交织采样：[帧0声道0, 帧0声道1, 帧1声道0, …]
  std::int32_t sample_rate{44100};
  std::int32_t channels{1};

  [[nodiscard]] auto frame_count() const noexcept -> std::size_t {
    if (channels <= 0) return 0U;
    return samples.size() / static_cast<std::size_t>(channels);
  }
  [[nodiscard]] auto duration_seconds() const noexcept -> double {
    if (sample_rate <= 0) return 0.0;
    return static_cast<double>(frame_count()) / static_cast<double>(sample_rate);
  }
  [[nodiscard]] auto empty() const noexcept -> bool { return samples.empty(); }
};

/// 播放器状态。
enum class PlaybackState : std::uint8_t {
  Idle,     ///< 没在播（从未提交，或已播完）
  Playing,  ///< 正在播
  Paused,   ///< 暂停（位置保留）
  Failed,   ///< 上一次操作失败（原因见 `last_error()`）
};

/// 音频输出（一个进程内建议只建一个：独占设备）。
class AudioOutput {
 public:
  /// 本机是否有可用后端（探测一次，结果缓存）。
  ///
  /// 为什么先问再建：界面要据此决定"播放按钮亮不亮"。
  /// 建了之后才发现不行，表现是"按钮能点、点了没声音"——那是最难查的一类。
  [[nodiscard]] static auto available() -> bool;
  /// 后端名（`winmm` / `aplay` / `paplay` / `ffplay` / `afplay`；无后端为空串）。
  [[nodiscard]] static auto backend_name() -> std::string;

  AudioOutput();
  ~AudioOutput();
  AudioOutput(const AudioOutput&) = delete;
  auto operator=(const AudioOutput&) -> AudioOutput& = delete;
  AudioOutput(AudioOutput&& other) noexcept;
  auto operator=(AudioOutput&& other) noexcept -> AudioOutput&;

  /// 提交一段音频并**从头开始播放**（会先停掉当前内容）。
  ///
  /// 数据在返回前被拷贝进播放器自己的缓冲（调用方可以立刻丢掉入参）。
  [[nodiscard]] auto submit(const PcmClip& clip) -> Status;

  /// 暂停（保留位置）。后端不支持暂停时退化为 `stop()` 并如实记在 `last_error()`。
  void pause();
  /// 从暂停处继续。
  [[nodiscard]] auto resume() -> Status;
  /// 停止（位置归零）。
  void stop();
  /// 当前是否在播。
  [[nodiscard]] auto state() const -> PlaybackState;
  /// 已播时长（秒）。暂停时**保持不变**。
  [[nodiscard]] auto position_seconds() const -> double;
  /// 提交内容的时长（秒）。
  [[nodiscard]] auto duration_seconds() const -> double;
  /// 最近一次失败的原因（空 = 没失败）。
  [[nodiscard]] auto last_error() const -> const std::string&;

  /// 播放自然结束时的回调（在**后端线程**触发，见文件头线程契约）。
  void set_on_finished(std::function<void()> callback);

  /// 音量（`0.0`~`1.0`；后端支持时生效，否则在提交前对采样做缩放）。
  void set_volume(float volume);
  [[nodiscard]] auto volume() const noexcept -> float;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_{};
};

}  // namespace st::media
