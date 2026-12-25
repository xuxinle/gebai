#include "player.hpp"

#include <algorithm>
#include <cmath>
#include <format>

#include "st/core/time.hpp"
#include "st/media/audio_output.hpp"

namespace jianpu {

namespace {

/// 参数指纹：把影响音色的所有字段揉成一个数。
///
/// 为什么不用"逐字段比较"：参数一多（8 个）就容易漏掉一个，而漏掉的表现是
/// "改了移调但声音没变"——那看起来像渲染坏了，实际是比较函数少写了一行。
[[nodiscard]] auto digest_of(const PlaybackOptions& options) -> std::uint64_t {
  std::uint64_t hash = 1469598103934665603ULL;  // FNV-1a 偏移基
  const auto mix = [&hash](std::uint64_t value) {
    hash ^= value;
    hash *= 1099511628211ULL;
  };
  mix(static_cast<std::uint64_t>(std::llround(options.bpm * 1000.0)));
  mix(static_cast<std::uint64_t>(options.tone));
  mix(static_cast<std::uint64_t>(static_cast<std::int64_t>(options.transpose) + 1024));
  mix(static_cast<std::uint64_t>(std::llround(options.volume * 1000.0f)));
  mix(options.metronome ? 1U : 0U);
  mix(static_cast<std::uint64_t>(std::llround(options.velocity * 1000.0f)));
  return hash;
}

}  // namespace

Player::Player() : output_(std::make_unique<st::media::AudioOutput>()) {}

void Player::set_score(Score score) {
  score_ = std::move(score);
  position_ = 0.0;
  playing_ = false;
  last_reported_ = static_cast<std::size_t>(-1);
  if (score_.meta().bpm > 1.0) options_.bpm = score_.meta().bpm;
  invalidate_audio();
}

void Player::set_options(const PlaybackOptions& options) {
  options_ = options;
  invalidate_audio();
}

void Player::set_bpm(double bpm) {
  options_.bpm = std::clamp(bpm, 20.0, 300.0);
  invalidate_audio();
}

void Player::set_tone(st::media::synth::Tone tone) {
  options_.tone = tone;
  invalidate_audio();
}

void Player::set_transpose(int semitones) {
  options_.transpose = std::clamp(semitones, -24, 24);
  invalidate_audio();
}

void Player::set_volume(float volume) {
  options_.volume = std::clamp(volume, 0.0f, 1.0f);
  // 音量不影响 PCM（它是播放端的增益），但会影响我们交给合成器的 envelope 之外
  // 的部分——为简单起见也让它走重渲（曲谱级别的重渲只要几十毫秒）。
  invalidate_audio();
}

void Player::set_metronome(bool enabled) {
  options_.metronome = enabled;
  invalidate_audio();
}

void Player::set_loop(bool loop) { options_.loop = loop; }

void Player::invalidate_audio() {
  audio_valid_ = false;
  rendered_ = {};
  audio_digest_ = 0;
  // 演奏映射也一并失效：它同样依赖 BPM（时间轴单位）与谱面。
  // 不一起失效就会出现“声音按新 BPM、高亮按旧 BPM”的分叉——
  // 而这两个量本来就该是同一件事。
  playback_valid_ = false;
}

auto Player::parameter_digest() const -> std::uint64_t { return digest_of(options_); }

auto Player::synth_options() const -> st::media::synth::Options {
  st::media::synth::Options options{};
  options.sample_rate = 44100;
  options.tone = options_.tone;
  options.stereo = true;
  options.max_seconds = 0.0;
  options.tail = 0.5;
  options.envelope = st::media::synth::Envelope::wind();
  // 只乘用户音量。**不要再乘一个固定系数**：`Envelope::wind()` 自己已经带 gain，
  // 两处相乘的结果是整曲峰值只剩 0.25（≈-12dBFS）——“音量拉到 75% 还是很轻”。
  options.envelope.gain = options.envelope.gain * options_.volume;
  if (options_.metronome) {
    options.metronome.enabled = true;
    options.metronome.interval = 60.0 / std::max(20.0, options_.bpm);
    options.metronome.accent_every = std::max(1, score_.meta().beats_per_measure);
    options.metronome.gain = 0.16f * options_.volume;
    options.metronome.from = 0.0;
  }
  return options;
}

auto Player::render_audio() -> st::Result<st::codec::wav::Buffer> {
  if (!audio_valid_) {
    if (score_.empty()) {
      return st::unexpected(st::ErrorCode::Invalid, "曲谱为空，没有可渲染的音符");
    }
    // 时间轴由**播放参数里的 BPM** 决定，而 Score 自带 BPM。渲染前把 Score 的
    // BPM 对齐到播放参数，否则"声音按 90、高亮按 72"两条时间轴会分叉。
    Score timed = score_;
    timed.meta().bpm = options_.bpm;

    std::vector<st::media::synth::Note> notes;
    // 反复段的**演奏顺序**：一节节走展开后的小节，时间直着累加。
    //
    // 为何不直接用 `timed.start_seconds(i)`：那个下标是按**谱面线性顺序**
    // 算的，而反复段要求同一串音符在时间轴上出现两次。用线性时间轴无法表达
    // “回到前面再奏一遍”——只能得到“跳过”或“算错时长”。
    //
    // 代价：这里的时间不代表“第 i 个音在谱面上的位置”，而是“实际听到的第几秒”。
    // 高亮跟随用另一条映射（`playback_notes()`），两件事分开——
    // 强行合并会让“谱面位置”与“声音时间”绑死，反复就无法支持。
    const auto order = score_.performance_measure_order();
    double cursor_beats = 0.0;
    const double seconds_per_beat = 60.0 / (options_.bpm > 1.0 ? options_.bpm : 90.0);
    for (const auto measure_index : order) {
      if (measure_index >= score_.measures().size()) continue;
      const auto& measure = score_.measures()[measure_index];
      for (std::size_t i = measure.first; i < measure.first + measure.count && i < score_.note_count();
           ++i) {        const auto& source = score_.notes()[i];
        // 每个音都要推进时间（休止符也占拍），但只有发声的才生成 note。
        const double beats = source.beats();
        if (source.sounding()) {
          st::media::synth::Note note{};
          note.start = cursor_beats * seconds_per_beat;
          // **发声时长必须含延音线**（`1 - -` 是响三拍，不是响一拍）。
          // 用 `sounding_seconds` 而不是本格的 `beats`：延音线是独立音符、
          // 不在本格时值里，把本格当发声时长会让长音在第一拍就断。
          // 这是原时长与 BPM 同步的——BPM 已在 `timed` 里对齐。
          const double full = timed.sounding_seconds(i);
          const double breath = std::min(0.04, full * 0.25);
          note.duration = std::max(0.01, full - breath);
          note.midi = score_.midi_at(i, options_.transpose);
          note.velocity = options_.velocity;
          notes.push_back(note);
        }
        cursor_beats += beats;
      }
    }
    if (notes.empty()) {
      return st::unexpected(st::ErrorCode::Invalid, "曲谱里没有可发声的音符");
    }
    rendered_ = st::media::synth::render(notes, synth_options());
    audio_valid_ = true;
    audio_digest_ = digest_of(options_);
  }
  return rendered_;
}

auto Player::play() -> st::Status {
  if (score_.empty()) {
    return st::unexpected(st::ErrorCode::Invalid, "曲谱为空");
  }
  const auto audio = render_audio();
  if (!audio) return st::forward_error(audio.error());

  // 送声卡。没后端时**仍然播放**（时钟照走），只是不出声——界面上会显示
  // "无音频设备"。这比拒绝播放好：用户至少能看着高亮学谱。
  if (output_ && output_->available()) {
    const auto clip = st::media::synth::to_pcm_clip(*audio);
    // 从中间开始播：裁掉已播部分（`AudioOutput` 没有 seek）。
    auto trimmed = clip;
    const auto skip = static_cast<std::size_t>(
        position_ * static_cast<double>(clip.sample_rate) * static_cast<double>(clip.channels));
    if (skip > 0U && skip < trimmed.samples.size()) {
      trimmed.samples.erase(trimmed.samples.begin(),
                            trimmed.samples.begin() + static_cast<std::ptrdiff_t>(skip));
    }
    if (const auto status = output_->submit(trimmed); !status) {
      last_error_ = status.error().to_string();
    } else {
      last_error_.clear();
    }
  } else {
    last_error_ = "本机没有可用的音频输出（仅高亮跟随）";
  }
  playing_ = true;
  play_started_ms_ = st::time::now_ms();
  play_started_at_ = position_;
  return {};
}

void Player::pause() {
  if (!playing_) return;
  // 先把位置推进到"现在"，否则恢复时会退回按下暂停那一刻。
  const double elapsed = static_cast<double>(st::time::now_ms() - play_started_ms_) / 1000.0;
  position_ = std::min(total_seconds(), play_started_at_ + elapsed);
  playing_ = false;
  if (output_) output_->stop();
}

auto Player::resume() -> st::Status {
  if (playing_) return {};
  playing_ = true;
  play_started_ms_ = st::time::now_ms();
  play_started_at_ = position_;
  const auto audio = render_audio();
  if (audio && output_ && output_->available()) {
    // 从当前位置继续：裁掉已播的部分（见 `play()` 的同一条说明）。
    auto clip = st::media::synth::to_pcm_clip(*audio);
    const auto skip = static_cast<std::size_t>(
        position_ * static_cast<double>(clip.sample_rate) * static_cast<double>(clip.channels));
    if (skip < clip.samples.size()) {
      clip.samples.erase(clip.samples.begin(),
                         clip.samples.begin() + static_cast<std::ptrdiff_t>(skip));
      if (const auto status = output_->submit(clip); !status) {
        last_error_ = status.error().to_string();
      }
    }
  }
  return {};
}

void Player::stop() {
  playing_ = false;
  position_ = 0.0;
  last_reported_ = static_cast<std::size_t>(-1);
  if (output_) output_->stop();
}

void Player::seek(double seconds) {
  position_ = std::clamp(seconds, 0.0, total_seconds());
  play_started_ms_ = st::time::now_ms();
  play_started_at_ = position_;
}

void Player::seek_to_note(std::size_t index) {
  if (index >= score_.note_count()) {
    seek(total_seconds());
    return;
  }
  // 在演奏序列里找这个音**第一次**出现的位置。
  //
  // 为何不直接用 `start_seconds(index)`：反复段里的音在时间轴上有两个起点，
  // 用户点谱面时想听的是“这一句”，回到它第一次出现才是符合直觉的。
  for (const auto& entry : playback_entries()) {
    if (entry.note_index >= index) {
      seek(entry.start_seconds);
      return;
    }
  }
  seek(total_seconds());
}

auto Player::total_seconds() const -> double {
  const auto& entries = playback_entries();
  if (entries.empty()) return 0.0;
  const auto& last = entries.back();
  return last.start_seconds + last.duration_seconds;
}

auto Player::playback_entries() const -> const std::vector<PlaybackEntry>& {
  // 谱面/BPM 变了才重建。用参数指数而不是每次都算：
  // 本函数每帧被调（高亮、进度），重算一遍是几百个音的循环。
  const auto digest = digest_of(options_);
  if (!playback_valid_ || digest != playback_digest_) {
    rebuild_playback();
    playback_digest_ = digest;
    playback_valid_ = true;
  }
  return playback_;
}

void Player::rebuild_playback() const {
  playback_.clear();
  if (score_.empty()) return;

  const auto order = score_.performance_measure_order();
  const double bpm = options_.bpm > 1.0 ? options_.bpm : 90.0;
  const double seconds_per_beat = 60.0 / bpm;

  Score timed = score_;
  timed.meta().bpm = bpm;

  double cursor_beats = 0.0;
  playback_.reserve(score_.note_count());
  for (const auto measure_index : order) {
    if (measure_index >= score_.measures().size()) continue;
    const auto& measure = score_.measures()[measure_index];
    for (std::size_t i = measure.first;
         i < measure.first + measure.count && i < score_.note_count(); ++i) {
      const auto& source = score_.notes()[i];
      if (source.sounding()) {
        PlaybackEntry entry;
        entry.note_index = i;
        entry.start_seconds = cursor_beats * seconds_per_beat;
        // 发声时长含延音线，与 `render_audio` 里一致——
        // 两处不一致会让高亮与声音错开（高亮早一拍跳走）。
        entry.duration_seconds = std::max(0.01, timed.sounding_seconds(i));
        playback_.push_back(entry);
      }
      cursor_beats += source.beats();
    }
  }
}

auto Player::current_note() const -> std::size_t {
  const auto& entries = playback_entries();
  if (entries.empty()) return score_.note_count();
  // 找最后一个起点早于当前位置的条目（条目按时间递增）。
  //
  // 为何不能再用 `index_at(position_)`：那个函数假定“音符下标 = 时间顺序”，
  // 而反复段让同一音符出现两次，下标就不再单调——会把播放位置映射到错音上。
  std::size_t best = score_.note_count();
  for (const auto& entry : entries) {
    if (entry.start_seconds > position_) break;
    best = entry.note_index;
  }
  return best;
}

auto Player::progress() const -> double {
  const double total = total_seconds();
  if (total <= 0.0) return 0.0;
  return std::clamp(position_ / total, 0.0, 1.0);
}

auto Player::tick() -> bool {
  if (playing_) {
    const double elapsed = static_cast<double>(st::time::now_ms() - play_started_ms_) / 1000.0;
    double next = play_started_at_ + elapsed;
    const double total = total_seconds();
    if (next >= total) {
      if (options_.loop) {
        // 循环：把起点挪到"多出来的那一段"，时间轴连续不跳。
        const double overshoot = next - total;
        position_ = total <= 0.0 ? 0.0 : std::fmod(overshoot, total);
        play_started_ms_ = st::time::now_ms();
        play_started_at_ = position_;
      } else {
        position_ = total;
        playing_ = false;
      }
    } else {
      position_ = next;
    }
  }
  const std::size_t now = current_note();
  if (now != last_reported_) {
    last_reported_ = now;
    return true;
  }
  return false;
}

auto Player::export_wav(const std::string& path) -> st::Status {
  const auto audio = render_audio();
  if (!audio) return st::forward_error(audio.error());
  return st::codec::wav::write_file(path, *audio, st::codec::wav::SampleFormat::Int16);
}

auto Player::audio_available() const -> bool { return st::media::AudioOutput::available(); }

auto Player::audio_backend() const -> std::string { return st::media::AudioOutput::backend_name(); }

void Player::shutdown() {
  playing_ = false;
  rendered_ = {};
  if (output_) {
    output_->stop();
    output_.reset();
  }
}

}  // namespace jianpu
