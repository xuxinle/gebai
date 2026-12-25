// 音频合成回归：包络/静音窗口/软限幅/节拍器/确定性。
//
// 音频的"听起来对不对"没法自动判，但**结构性的东西**完全可以判：
// 某个音的窗口内有能量、休止符的窗口内没有能量、时长等于最后一个音的终点、
// 同一份输入两次渲染逐位相同（确定性——否则"试听与成品不一样"）。

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "st/media/synth.hpp"
#include "st/test/test.hpp"

namespace {

using st::media::synth::Envelope;
using st::media::synth::Note;
using st::media::synth::Options;
using st::media::synth::Tone;

/// 一个"就一个音"的配置（避免多个音互相影响断言）。
[[nodiscard]] auto single_note_options() -> Options {
  Options options{};
  options.sample_rate = 44100;
  options.tone = Tone::Sine;
  options.envelope = Envelope::wind();
  options.tail = 0.2;
  return options;
}

}  // namespace

ST_TEST(synth_empty_notes_yields_short_silence) {
  Options options = single_note_options();
  const auto buffer = st::media::synth::render({}, options);
  ST_CHECK(buffer.sample_rate == 44100);
  // 没有音符时只有尾巴长度的静音（不是零长度：下游对空 buffer 的处理
  // 与"有一段静音"不同，而"空曲谱"不该产出 0 帧文件）。
  ST_CHECK(buffer.frame_count() > 0U);
  ST_CHECK(st::media::synth::peak(buffer) < 1e-6f);
}

ST_TEST(synth_note_produces_energy_in_its_window) {
  Note note{};
  note.start = 0.5;
  note.duration = 0.4;
  note.midi = 69;  // A4
  note.velocity = 1.0f;
  const auto buffer = st::media::synth::render({note}, single_note_options());
  // 起点之前必须安静（否则"音符提前出声"这类错误就漏过了）。
  ST_CHECK(st::media::synth::rms(buffer, 0.0, 0.45) < 1e-4f);
  // 音中段必须有能量。
  ST_CHECK(st::media::synth::rms(buffer, 0.6, 0.8) > 0.01f);
  // 峰值不超过 1（软限幅之后）。
  ST_CHECK(st::media::synth::peak(buffer) <= 1.0f);
}

ST_TEST(synth_rest_note_is_silent_but_takes_time) {
  // 休止符（midi < 0）占时间但不发声——如果它被当成音高 0 播放，
  // 会听到一个极低的嗡鸣，而时间轴仍然"对"。
  Note rest{};
  rest.start = 0.0;
  rest.duration = 1.0;
  rest.midi = -1;
  Note tone{};
  tone.start = 1.0;
  tone.duration = 0.3;
  tone.midi = 72;
  const auto buffer = st::media::synth::render({rest, tone}, single_note_options());
  ST_CHECK(st::media::synth::rms(buffer, 0.1, 0.9) < 1e-4f);
  ST_CHECK(st::media::synth::rms(buffer, 1.1, 1.25) > 0.01f);
}

ST_TEST(synth_duration_covers_last_note_plus_tail) {
  Note note{};
  note.start = 2.0;
  note.duration = 0.5;
  note.midi = 60;
  Options options = single_note_options();
  options.tail = 0.3;
  const auto buffer = st::media::synth::render({note}, options);
  // 期望 = 起点 2.0 + 持续 0.5 + 释放 release + 尾巴 0.3。
  const double expected = 2.0 + 0.5 + static_cast<double>(options.envelope.release) + 0.3;
  const double actual = buffer.duration_seconds();
  ST_CHECK(std::abs(actual - expected) < 0.02);
}

ST_TEST(synth_is_deterministic) {
  // 确定性：同一份输入两次渲染必须**逐位相同**。
  // 没有这条，"同一份曲谱两次导出听起来不一样"会被归因成"播放设备"。
  std::vector<Note> notes;
  for (int i = 0; i < 8; ++i) {
    Note note{};
    note.start = 0.2 * static_cast<double>(i);
    note.duration = 0.18;
    note.midi = 60 + i;
    note.velocity = 0.8f;
    notes.push_back(note);
  }
  Options options = single_note_options();
  options.tone = Tone::Ocarina;  // 这个音色有噪声成分，最能暴露不确定性
  const auto first = st::media::synth::render(notes, options);
  const auto second = st::media::synth::render(notes, options);
  ST_REQUIRE(first.frame_count() == second.frame_count());
  bool identical = true;
  for (std::size_t i = 0; i < first.frame_count() && identical; ++i) {
    if (first.channels[0][i] != second.channels[0][i]) identical = false;
  }
  ST_CHECK(identical);
}

ST_TEST(synth_polyphony_is_soft_limited_not_clipped) {
  // 8 个音同时起（和弦 + 力度拉满）：叠加会远超 1.0。
  // 判据是"峰值被压到 1 以内"（软限幅生效）且"仍有能量"（不是被压成 0）。
  std::vector<Note> notes;
  for (int i = 0; i < 8; ++i) {
    Note note{};
    note.start = 0.0;
    note.duration = 0.5;
    note.midi = 60 + i * 3;
    note.velocity = 1.0f;
    notes.push_back(note);
  }
  const auto buffer = st::media::synth::render(notes, single_note_options());
  ST_CHECK(st::media::synth::peak(buffer) <= 1.0f);
  ST_CHECK(st::media::synth::rms(buffer, 0.1, 0.4) > 0.05f);
}

ST_TEST(synth_metronome_marks_beats) {
  Note note{};
  note.start = 0.0;
  note.duration = 0.1;
  note.midi = 69;
  Options options = single_note_options();
  options.tone = Tone::Sine;
  options.metronome.enabled = true;
  options.metronome.interval = 0.5;
  options.metronome.accent_every = 3;
  options.metronome.gain = 0.25f;
  options.max_seconds = 2.0;
  const auto buffer = st::media::synth::render({note}, options);
  // 第 0/0.5/1.0/1.5 秒处有节拍器：这些窗口内必须有能量。
  ST_CHECK(st::media::synth::rms(buffer, 0.50, 0.54) > 0.005f);
  ST_CHECK(st::media::synth::rms(buffer, 1.00, 1.04) > 0.005f);
  // 拍与拍之间应当安静（0.7 秒附近没有音符、也没有节拍器）。
  ST_CHECK(st::media::synth::rms(buffer, 0.65, 0.75) < 0.01f);
}

ST_TEST(synth_stereo_duplicates_channels) {
  Note note{};
  note.start = 0.0;
  note.duration = 0.3;
  note.midi = 72;
  Options options = single_note_options();
  options.stereo = true;
  const auto buffer = st::media::synth::render({note}, options);
  ST_REQUIRE(buffer.channel_count() == 2U);
  bool identical = true;
  for (std::size_t i = 0; i < buffer.frame_count() && identical; ++i) {
    if (buffer.channels[0][i] != buffer.channels[1][i]) identical = false;
  }
  ST_CHECK(identical);
}

ST_TEST(synth_to_pcm_clip_interleaves_and_clamps) {
  Note note{};
  note.start = 0.0;
  note.duration = 0.2;
  note.midi = 76;
  Options options = single_note_options();
  options.stereo = true;
  const auto buffer = st::media::synth::render({note}, options);
  const auto clip = st::media::synth::to_pcm_clip(buffer);
  ST_CHECK(clip.channels == 2);
  ST_CHECK(clip.sample_rate == 44100);
  ST_CHECK(clip.samples.size() == buffer.frame_count() * 2U);
  // 交织对齐：同一帧的左右两声道必须相等（立体声在合成层是双声道相同），
  // 而“交错了但错位”会让它两边差开一格——那时能量仍在，耳朵却听不出。
  bool aligned = true;
  for (std::size_t frame = 0; frame < clip.frame_count() && aligned; ++frame) {
    if (clip.samples[frame * 2U] != clip.samples[frame * 2U + 1U]) aligned = false;
  }
  ST_CHECK(aligned);
  // 转换后必须仍有能量（“全部归零”也是一种能通过范围检查的缺陷）。
  std::int32_t loudest = 0;
  for (const auto sample : clip.samples) loudest = std::max(loudest, std::abs(static_cast<std::int32_t>(sample)));
  ST_CHECK(loudest > 1000);
}

ST_TEST(synth_tone_names_round_trip) {
  for (const auto tone : {Tone::Sine, Tone::Triangle, Tone::Square, Tone::Ocarina, Tone::Pluck}) {
    const auto name = st::media::synth::to_string(tone);
    ST_CHECK(st::media::synth::tone_from_string(name) == tone);
  }
  // 未知名字回退到默认音色（不崩、不返回非法值）。
  ST_CHECK(st::media::synth::tone_from_string("nonsense") == Tone::Ocarina);
}
