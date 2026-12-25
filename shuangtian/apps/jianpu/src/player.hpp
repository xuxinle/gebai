#pragma once

/// 播放引擎（`jianpu::Player`）：把 `Score` 变成"会走的时钟 + 会响的声音"。
///
/// ## 为什么时钟与音频**共用一套推导**
///
/// `Player` 只持有一个 `position_`（秒），当前音符、谱面高亮、节拍器、播放进度条
/// 全部由它派生。反之（各自维护一份时间）会立刻出现"高亮跳得比声音早一点点"——
/// 那是最刺眼的一类不同步，而且几乎无法归因（两个时钟都在走，谁都没错）。
///
/// ## 两条播放路径，一个真相
///
/// | 路径 | 声音来自 | 时钟来自 |
/// |---|---|---|
/// | 实时（`play()`） | 预渲染的整段 PCM 交给 `st::media::AudioOutput` | 墙钟（`st::time::now_ms`） |
/// | 离线（`render_audio()`） | 同一份合成结果写 WAV / 给视频编码用 | 不需要 |
///
/// **预渲染整段**而不是流式推送：曲谱长度通常 1~4 分钟、单声道浮点约 40MB，
/// 一次性渲完换来"拖进度条立即响应"与"试听与导出逐位一致"。流式只在超长音频
/// 才必要（那时也该换成分块调度，而不是在这里混进两套时间源）。
///
/// ## 参数（都只影响**下一次**渲染）
///
/// `bpm` / `tone` / `transpose` / `metronome` 改动会让已有 PCM 失效，
/// 所以 `play()` 会按需重新渲染。**不**在播放中实时改变音色——那需要
/// 一个真正的实时合成器，而曲谱播放不需要那个复杂度（改了再播即可）。
///
/// ## 时钟推进
///
/// `tick()` 必须由宿主每帧调用（`on_time_advance` 或主循环里）。它推进
/// `position_`、更新当前音符、并在到结尾时停下。**不要**在这里渲染音频或压样本——
/// 那是工作线程/一次性任务的事（`CONVENTIONS.md` §3.5 的线程契约）。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "score.hpp"
#include "st/codec/wav.hpp"
#include "st/media/audio_output.hpp"
#include "st/media/synth.hpp"

namespace jianpu {

/// 播放参数（界面上可调的那些）。
struct PlaybackOptions {
  /// 速度（BPM，四分音符）。
  double bpm{90.0};
  /// 音色。
  st::media::synth::Tone tone{st::media::synth::Tone::Ocarina};
  /// 移调（半音；-12~+12）。
  int transpose{0};
  /// 音量（0~1）。
  float volume{0.75f};
  /// 节拍器。
  bool metronome{false};
  /// 是否循环。
  bool loop{false};
  /// 每个音的力度（0~1）。
  float velocity{0.8f};
};

class Player {
 public:
  Player();

  /// 绑定曲谱（会重建时间轴并丢弃已渲染的 PCM）。
  void set_score(Score score);
  [[nodiscard]] auto score() const -> const Score& { return score_; }

  // ── 参数 ──

  void set_options(const PlaybackOptions& options);
  [[nodiscard]] auto options() const -> const PlaybackOptions& { return options_; }
  /// 改单个参数（触发 PCM 失效判断）。
  void set_bpm(double bpm);
  void set_tone(st::media::synth::Tone tone);
  void set_transpose(int semitones);
  void set_volume(float volume);
  void set_metronome(bool enabled);
  void set_loop(bool loop);

  // ── 传输控制 ──

  /// 从头播放（必要时先渲染 PCM）。
  [[nodiscard]] auto play() -> st::Status;
  /// 暂停（位置保留）。
  void pause();
  /// 继续。
  [[nodiscard]] auto resume() -> st::Status;
  /// 停止（位置归零）。
  void stop();
  /// 跳转（秒）。
  void seek(double seconds);
  /// 跳到第 `index` 个音符。
  void seek_to_note(std::size_t index);
  [[nodiscard]] auto playing() const noexcept -> bool { return playing_; }

  // ── 演奏映射（反复段） ──

  /// 一个“实际发出的音”：它在谱面上的下标 + 它在时间轴上的起点。
  ///
  /// 为何需要这个映射：反复段让**同一个谱面音符**在时间轴上出现两次，
  /// 所以“第几秒”与“第几个音”不再是单射关系。
  /// 高亮跟随与跳转必须查这张表，而不能用线性的 `start_seconds()`。
  struct PlaybackEntry {
    std::size_t note_index{0};
    double start_seconds{0.0};
    double duration_seconds{0.0};
  };

  /// 当前演奏序列（已按反复段展开）；空 = 尚未构建。
  [[nodiscard]] auto playback_entries() const -> const std::vector<PlaybackEntry>&;

  // ── 状态 ──

  /// 位置（秒）。播放中由 `tick()` 推进。
  [[nodiscard]] auto position() const noexcept -> double { return position_; }
  /// 当前音符下标（`>= note_count()` = 已过结尾）。
  [[nodiscard]] auto current_note() const -> std::size_t;
  [[nodiscard]] auto total_seconds() const -> double;
  /// 进度（0~1）。
  [[nodiscard]] auto progress() const -> double;

  /// 每帧调用：推进时钟、处理循环与结尾。返回**当前音符是否变了**（宿主据此
  /// 决定要不要滚动谱面——每帧都滚会让用户往上翻时次次被拉回去）。
  auto tick() -> bool;

  // ── 音频 ──

  /// 渲染整段音频（按当前参数）。结果缓存在内部，参数变了会重渲。
  [[nodiscard]] auto render_audio() -> st::Result<st::codec::wav::Buffer>;
  /// 已渲染的 PCM 是否仍然有效（参数没变）。
  [[nodiscard]] auto audio_ready() const -> bool { return audio_valid_; }
  /// 把音频写盘（WAV）。
  [[nodiscard]] auto export_wav(const std::string& path) -> st::Status;
  /// 本机是否有音频输出（无则 `play()` 仍然走时钟，只是不出声——如实告知）。
  [[nodiscard]] auto audio_available() const -> bool;
  /// 音频后端名（空 = 没有）。
  [[nodiscard]] auto audio_backend() const -> std::string;
  /// 最近一次音频错误。
  [[nodiscard]] auto last_error() const -> const std::string& { return last_error_; }

  /// 当前参数的指纹（参数一变就变；用于判断 PCM 是否失效）。
  [[nodiscard]] auto parameter_digest() const -> std::uint64_t;
  /// 停止并释放音频设备（退出前调用）。
  void shutdown();

 private:
  void invalidate_audio();
  /// 重新算反复展开后的演奏序列（改过谱面/BPM 就失效）。
  void rebuild_playback() const;
  /// 把当前参数灌进合成选项。
  [[nodiscard]] auto synth_options() const -> st::media::synth::Options;

  Score score_{};
  /// 展开后的演奏序列（`mutable`：高亮查询与总时长计算都得用它，
  /// 而它们在 `const` 方法里被调用——缓存比反复重算便宜得多）。
  mutable std::vector<PlaybackEntry> playback_{};
  mutable bool playback_valid_{false};
  mutable std::uint64_t playback_digest_{0};
  PlaybackOptions options_{};
  double position_{0.0};
  bool playing_{false};
  bool audio_valid_{true};
  st::codec::wav::Buffer rendered_{};
  std::string last_error_{};
  /// 播放起点（墙钟毫秒）与当时的 position_——两者一起算出"现在应该到哪"。
  std::int64_t play_started_ms_{0};
  double play_started_at_{0.0};
  /// 上一帧的当前音符（用于 `tick()` 的返回值）。
  std::size_t last_reported_{static_cast<std::size_t>(-1)};
  std::uint64_t audio_digest_{0};
  /// 音频输出（惰性创建；没有后端时仍可用，只是不出声）。
  std::unique_ptr<st::media::AudioOutput> output_{};
};

}  // namespace jianpu
