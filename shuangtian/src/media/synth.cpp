#include "st/media/synth.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <string>

#include "st/media/audio_output.hpp"

namespace st::media::synth {

namespace {

constexpr double kTwoPi = 2.0 * std::numbers::pi;

/// 确定性噪声（不用 `rand`：合成结果必须可复现，否则"同一份曲谱两次导出不一样"）。
///
/// xorshift32：状态小、无分支、跨平台一致。
class Noise {
 public:
  explicit Noise(std::uint32_t seed) : state_(seed == 0U ? 0x9E3779B9U : seed) {}

  auto next() -> float {
    state_ ^= state_ << 13U;
    state_ ^= state_ >> 17U;
    state_ ^= state_ << 5U;
    // 映射到 [-1, 1)
    return static_cast<float>(state_) / 2147483648.0f - 1.0f;
  }

 private:
  std::uint32_t state_{1U};
};

/// ADSR 包络在 `t`（秒，从音符起点算）处的增益。
///
/// 音符本体只占 `[0, duration)`，之后是 release 尾巴——所以包络总长
/// 是 `duration + release`，超过就返回 0（不再贡献采样）。
[[nodiscard]] auto envelope_at(const Envelope& env, double t, double duration) -> float {
  if (t < 0.0) return 0.0f;
  const double release_start = std::max(duration, 0.0);
  if (t >= release_start + static_cast<double>(env.release)) return 0.0f;

  const double attack = std::max(0.0, static_cast<double>(env.attack));
  const double decay = std::max(0.0, static_cast<double>(env.decay));
  const double sustain = std::clamp(static_cast<double>(env.sustain), 0.0, 1.0);

  float level = 0.0f;
  if (t < attack && attack > 0.0) {
    level = static_cast<float>(t / attack);
  } else if (t < attack + decay && decay > 0.0) {
    const double local = (t - attack) / decay;
    level = static_cast<float>(1.0 - (1.0 - sustain) * local);
  } else {
    level = static_cast<float>(sustain);
  }

  if (t >= release_start) {
    // 从 release 起点处的电平线性降到 0（注意起点电平可能是 sustain，也可能中途）。
    const float at_release = [&] {
      if (release_start < attack && attack > 0.0) return static_cast<float>(release_start / attack);
      if (release_start < attack + decay && decay > 0.0) {
        return static_cast<float>(1.0 - (1.0 - sustain) * ((release_start - attack) / decay));
      }
      return static_cast<float>(sustain);
    }();
    const double release = std::max(1.0e-6, static_cast<double>(env.release));
    const double local = std::clamp((t - release_start) / release, 0.0, 1.0);
    level = static_cast<float>(static_cast<double>(at_release) * (1.0 - local));
  }
  return std::max(0.0f, level);
}

/// 一个音色在相位 `phase`（弧度）与"音内已播时长"`t` 处的裸波形（未加包络）。
///
/// 为什么把 `t` 也传进来：`Pluck`/`Ocarina` 的形态随音内时间变化
/// （前者衰减、后者起音带一点气息噪声），只有频率一个参数表达不了。
[[nodiscard]] auto waveform(Tone tone, double phase, double t, Noise& noise) -> float {
  switch (tone) {
    case Tone::Sine: {
      return static_cast<float>(std::sin(phase));
    }
    case Tone::Triangle: {
      // 三角波：2/π · asin(sin x)（解析式，避免自己拼分段）。
      return static_cast<float>((2.0 / std::numbers::pi) * std::asin(std::sin(phase)));
    }
    case Tone::Square: {
      // 限带方波：只叠前 5 个奇次谐波。纯方波在 44.1kHz 下高音会明显混叠，
      // 而"方波 + 混叠"听起来是脏的毛刺，不是"明亮"。
      double sum = 0.0;
      for (int harmonic = 1; harmonic <= 9; harmonic += 2) {
        sum += std::sin(phase * static_cast<double>(harmonic)) / static_cast<double>(harmonic);
      }
      return static_cast<float>(sum * (4.0 / std::numbers::pi) * 0.5);
    }
    case Tone::Ocarina: {
      // 陶笛：陶土闭管乐器的**管体共振**让它同时有奇次与偶次谐波
      //（不像开管/铜管那样只有奇次），而吹口的边缘音又带一点气声。
      //
      // 谐波配方（实测依据）：只用基频 + 1.2 倍基频的微弱二次/三次，
      // 得到的频谱质心只有基频的 1.3 倍——听上去是“纯音/电子琴”，不是陶笛。
      // 真实陶笛的质心在基频的 2~4 倍：需要 4~6 次谐波参与，且
      // 幅度缓慢下降（不是 1/n 那么陡）。
      //
      // 各项幅度的取舍：2 次最强（管口共鸣）、3/4 次次之、5/6 次做“吹气亮度”，
      // 总幅度归一后再乘 0.62，避免叠加后峰直逼近 1.0。
      // 谐波配方目标：频谱质心 ≈ 2.6~3.2 倍基频（陶笛/竖笛这类哨口管乐器）。
      //
      // 这与“听起来亮不亮”直接对应：质心 1.6 倍 = 近乎正弦（电子琴味），
      // 5 倍以上 = 太亮像双簧管/唢呐。实测每次改动都跑
      // `jianpu_audio_probe` 看这两个数，不靠主观描述。
      // ⚠ 关键：**基频不能一枝独大**。哨口管乐器（陶笛/竖笛/尺八）的
      // 二次谐波往往与基频相当甚至更强——这是它们区别于"正弦波加一点色彩"
      // 的根本。只把谐波调到 0.5 左右时，质心比封顶在 2.1（数学上，
      // 基频权重 1 时质心不可能超过 ~2.5）。
      const double base = 0.78 * std::sin(phase);
      const double h2 = 0.95 * std::sin(phase * 2.0);
      const double h3 = 0.55 * std::sin(phase * 3.0);
      const double h4 = 0.26 * std::sin(phase * 4.0);
      const double h5 = 0.11 * std::sin(phase * 5.0);
      const double h6 = 0.05 * std::sin(phase * 6.0);
      // 气息噪声：起音 60ms 内的吹气感（陶笛的“气声”是它辨识度的一部分）。
      double breath = 0.0;
      if (t < 0.06) {
        breath = 0.08 * static_cast<double>(noise.next()) * (1.0 - t / 0.06);
      }
      // 不再加"持续气息"白噪声。
      //
      // 实测代价（`jianpu_audio_probe`）：仅 0.008 幅度的全频带白噪声，
      // 就把频谱质心从理论 1.6 倍基频拉到 5.2 倍——而白噪声的能量均匀铺到
      // 22 kHz，它的"贡献"在质心这个量上是**压倒性**的（谐波只有几个峰）。
      // 听感上它表现为持续的"嘶"，而不是"陶笛的气声"。
      // 真乐器的气声是**集中在吹口共振频带**的窄带噪声，不是全频白噪；
      // 要做就得带通滤波，那是另一件事（现阶段不加比加错好）。
      return static_cast<float>((base + h2 + h3 + h4 + h5 + h6) * 0.58 + breath);
    }
    case Tone::Pluck: {
      // 拨弦：锯齿 + 随音内时间指数衰减的亮度（高频先失）。
      const double saw = 2.0 * (phase / kTwoPi - std::floor(phase / kTwoPi + 0.5));
      const double decay = std::exp(-t * 3.2);
      return static_cast<float>(saw * decay);
    }
  }
  return 0.0f;
}

}  // namespace

auto tone_from_string(std::string_view name) -> Tone {
  if (name == "sine") return Tone::Sine;
  if (name == "triangle") return Tone::Triangle;
  if (name == "square") return Tone::Square;
  if (name == "pluck") return Tone::Pluck;
  return Tone::Ocarina;
}

auto to_string(Tone tone) -> std::string_view {
  switch (tone) {
    case Tone::Sine: return "sine";
    case Tone::Triangle: return "triangle";
    case Tone::Square: return "square";
    case Tone::Ocarina: return "ocarina";
    case Tone::Pluck: return "pluck";
  }
  return "ocarina";
}

auto Envelope::wind() -> Envelope {
  // 吹奏类包络。四个数的取拾依据（测试值来自 `jianpu_audio_probe`）：
  //
  // · `attack` 25ms → **45ms**：陶笛是“吹起来”的，气柱建立要时间。
  //   25ms 听上去像电子琴的硬起音（实测 attack 23ms，判定虽在区间内，但偏硬）。
  // · `decay` 60ms → **90ms**：管体共振建立得比纯电子振荡器慢。
  // · `sustain` 0.72：吹奏的持续音量本来就接近满幅（留 28% 余量给自然衰减），保留。
  // · `release` 90ms → **170ms**：陶笛收气后余振明显，且**长音的尾巴**是它最像
  //   真乐器的部分；90ms 在长音上会听成“断得很干脆”。
  // · `gain` 0.32 → **0.55**：旧值让整曲峰值只有 0.25（≈-12dBFS）——
  //   “音量开到 75% 还是很轻”。乘完谐波归一后进软限幅，不会再削波。
  Envelope env{};
  env.attack = 0.045f;
  env.decay = 0.09f;
  env.sustain = 0.72f;
  env.release = 0.17f;
  env.gain = 0.72f;
  return env;
}

auto Envelope::pluck() -> Envelope {
  Envelope env{};
  env.attack = 0.002f;
  env.decay = 0.35f;
  env.sustain = 0.28f;
  env.release = 0.12f;
  env.gain = 0.30f;
  return env;
}

auto Envelope::click() -> Envelope {
  Envelope env{};
  env.attack = 0.001f;
  env.decay = 0.02f;
  env.sustain = 0.0f;
  env.release = 0.03f;
  env.gain = 0.22f;
  return env;
}

auto render(const std::vector<Note>& notes, const Options& options) -> codec::wav::Buffer {
  const std::int32_t rate = std::max(8000, options.sample_rate);
  const std::size_t channels = options.stereo ? 2U : 1U;

  // 总时长：最后一个音的"起点 + 持续 + 释放"，再留尾巴。
  double end_seconds = 0.0;
  for (const auto& note : notes) {
    end_seconds = std::max(end_seconds,
                           note.start + std::max(note.duration, 0.0) +
                               static_cast<double>(options.envelope.release));
  }
  if (options.metronome.enabled) {
    // 节拍器的默认终点：有 `max_seconds` 就用它（那是“我要多长”的显式意图），
    // 否则跟随音符终点。
    //
    // 为何不总是跟随音符：尾部那段空拍（曲末长音/间奏）会忽然没有节拍器，
    // 听感上像是“拍子掉了”；而 `max_seconds` 恰恰是那种场景下唯一明确的时长。
    const double until = options.metronome.until > 0.0
                             ? options.metronome.until
                             : (options.max_seconds > 0.0 ? options.max_seconds : end_seconds);
    end_seconds = std::max(end_seconds, until);
  }
  end_seconds += std::max(0.0, options.tail);
  if (options.max_seconds > 0.0) end_seconds = std::min(end_seconds, options.max_seconds);

  const auto frames = static_cast<std::size_t>(std::max(0.0, end_seconds) * static_cast<double>(rate));
  codec::wav::Buffer buffer = codec::wav::Buffer::silence(rate, channels, frames);
  if (frames == 0U) return buffer;

  // 单声道先混好，再复制到各声道（单声道/立体声的差异只有最后一步）。
  std::vector<double> mix(frames, 0.0);
  Noise noise(0x1234567U);

  for (const auto& note : notes) {
    if (note.midi < 0 || note.duration <= 0.0) continue;
    const double frequency = 440.0 * std::pow(2.0, (static_cast<double>(note.midi) - 69.0) / 12.0);
    const auto first_frame = static_cast<std::size_t>(std::max(0.0, note.start) * rate);
    const double tonal = std::max(note.duration, 0.0) + static_cast<double>(options.envelope.release);
    const auto length = static_cast<std::size_t>(tonal * rate);
    const float velocity = std::clamp(note.velocity, 0.0f, 1.0f);
    double phase = 0.0;
    const double phase_step = kTwoPi * frequency / static_cast<double>(rate);
    for (std::size_t i = 0; i < length; ++i) {
      const auto frame = first_frame + i;
      if (frame >= frames) break;
      const double t = static_cast<double>(i) / static_cast<double>(rate);
      const float env = envelope_at(options.envelope, t, note.duration);
      if (env <= 0.0f) continue;
      const float raw = waveform(options.tone, phase, t, noise);
      mix[frame] += static_cast<double>(raw * env * velocity * options.envelope.gain);
      phase += phase_step;
      if (phase > kTwoPi) phase -= kTwoPi;
    }
  }

  if (options.metronome.enabled && options.metronome.interval > 0.0) {
    const double until =
        options.metronome.until > 0.0 ? options.metronome.until : end_seconds;
    const auto envelope = Envelope::click();
    for (int beat = 0;; ++beat) {
      const double at = options.metronome.from + static_cast<double>(beat) * options.metronome.interval;
      if (at >= until) break;
      const bool accent = options.metronome.accent_every > 0 &&
                          beat % options.metronome.accent_every == 0;
      const double frequency = accent ? 1568.0 : 1046.5;
      const auto first_frame = static_cast<std::size_t>(at * rate);
      const auto length = static_cast<std::size_t>((envelope.attack + envelope.decay +
                                                   envelope.release) *
                                                  static_cast<float>(rate));
      double phase = 0.0;
      const double step = kTwoPi * frequency / static_cast<double>(rate);
      for (std::size_t i = 0; i < length; ++i) {
        const auto frame = first_frame + i;
        if (frame >= frames) break;
        const double t = static_cast<double>(i) / static_cast<double>(rate);
        const float env = envelope_at(envelope, t, envelope.attack + envelope.decay);
        mix[frame] += static_cast<double>(static_cast<float>(std::sin(phase)) * env *
                                                options.metronome.gain);
        phase += step;
      }
    }
  }

  // 软限幅：复音叠加/节拍器叠加会超过 1.0。用 tanh 形态而不是硬夹取——
  // 硬夹取在过零点附近产生的高次谐波听起来是"破音"。
  for (std::size_t frame = 0; frame < frames; ++frame) {
    const double value = mix[frame];
    const double shaped = std::tanh(value * 1.15) / std::tanh(1.15);
    const auto sample = static_cast<float>(std::clamp(shaped, -1.0, 1.0));
    for (std::size_t channel = 0; channel < channels; ++channel) {
      buffer.channels[channel][frame] = sample;
    }
  }
  return buffer;
}

auto render_note(int midi, double seconds, const Options& options) -> codec::wav::Buffer {
  Note note{};
  note.start = 0.0;
  note.duration = std::max(0.01, seconds);
  note.midi = midi;
  note.velocity = 1.0f;
  Options local = options;
  local.tail = 0.1;
  local.metronome.enabled = false;
  return render({note}, local);
}

auto to_pcm_clip(const codec::wav::Buffer& buffer) -> PcmClip {
  PcmClip clip{};
  clip.sample_rate = buffer.sample_rate;
  clip.channels = static_cast<std::int32_t>(std::max<std::size_t>(1U, buffer.channel_count()));
  const std::size_t frames = buffer.frame_count();
  clip.samples.resize(frames * static_cast<std::size_t>(clip.channels));
  for (std::size_t frame = 0; frame < frames; ++frame) {
    for (std::int32_t channel = 0; channel < clip.channels; ++channel) {
      const float sample = buffer.channels[static_cast<std::size_t>(channel)][frame];
      const float clamped = std::clamp(sample, -1.0f, 1.0f);
      clip.samples[frame * static_cast<std::size_t>(clip.channels) +
                   static_cast<std::size_t>(channel)] =
          static_cast<std::int16_t>(std::lround(static_cast<double>(clamped) * 32767.0));
    }
  }
  return clip;
}

auto peak(const codec::wav::Buffer& buffer) -> float {
  float highest = 0.0f;
  for (const auto& channel : buffer.channels) {
    for (const float sample : channel) highest = std::max(highest, std::abs(sample));
  }
  return highest;
}

auto rms(const codec::wav::Buffer& buffer, double from_seconds, double to_seconds) -> float {
  if (buffer.sample_rate <= 0 || buffer.channel_count() == 0U) return 0.0f;
  const auto frames = buffer.frame_count();
  const auto first = static_cast<std::size_t>(
      std::clamp(from_seconds, 0.0, static_cast<double>(frames) / buffer.sample_rate) *
      buffer.sample_rate);
  const auto last = static_cast<std::size_t>(
      std::clamp(to_seconds, 0.0, static_cast<double>(frames) / buffer.sample_rate) *
      buffer.sample_rate);
  if (last <= first) return 0.0f;
  double sum = 0.0;
  for (std::size_t frame = first; frame < last; ++frame) {
    for (const auto& channel : buffer.channels) {
      const double value = static_cast<double>(channel[frame]);
      sum += value * value;
    }
  }
  const auto count = static_cast<double>((last - first) * buffer.channel_count());
  return static_cast<float>(std::sqrt(sum / std::max(1.0, count)));
}

}  // namespace st::media::synth
