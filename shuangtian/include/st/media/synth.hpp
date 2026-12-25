#pragma once

/// **音频合成**（`st::media::synth`）：把音符序列渲染成 PCM。纯计算，不碰设备。
///
/// ## 为什么它是**独立于播放**的一层
///
/// 播放器（`st::media::AudioOutput`）只做"把一段 PCM 送到声卡"，而**音乐**的复杂度
/// 全在这里：音色、包络、混响、节拍器、调度。把它做成纯函数意味着：
///
/// - 音频可以**离线**生成（导出视频的音轨、预渲染、做波形图），不需要设备；
/// - 可以**单测**：给一段音符，断言峰值/时长/静音段的位置（像素级断言在音频上不适用，
///   但"这一小节的时间窗口内的 RMS 必须大于零"是完全可判的）；
/// - 播放与导出**共用同一条合成路径**——否则"试听与成品不一样"是必然的。
///
/// ## 音色（`Tone`）
///
/// | 音色 | 波形 | 用途 |
/// |---|---|---|
/// | `Sine` | 纯正弦 | 准、干净；作弊提示音/节拍器 |
/// | `Triangle` | 三角 | 稍亮、无高次谐波，比正弦"厚"一点 |
/// | `Square` | 方波（限带） | 明亮，有电子味 |
/// | `Ocarina` | 正弦 + 二次/三次谐波 + 轻微呼吸噪声 | 模拟陶笛/埙这类闭管陶土乐器 |
/// | `Pluck` | 衰减的锯齿（Karplus-Strong 的简化） | 拨弦/古筝/吉他 |
///
/// ## 包络（`Envelope`）
///
/// 所有音色都过一条 **ADSR** 包络。为什么必须：不加包络的正弦每个音都有
/// 开关瞬态（`click`）——那是听起来"廉价/有杂音"的第一原因，而不是波形不够好。
///
/// 默认值按**吹奏类乐器**调（起音 25ms、释放 90ms）：太快会听到咔哒，
/// 太慢会觉得"每个音都黏在一起"。
///
/// ## 频率与音高
///
/// `midi` 编号（69 = A4 = 440Hz）→ 频率用 `440 × 2^((m-69)/12)`。
/// 简谱的 `1`~`7` 与八度点由调用方（曲谱层）翻译成 MIDI 编号——
/// 这一层刻意不认识简谱，它只认识音高。
///
/// ## 与 `st::codec::wav` 的分工
///
/// 本层输出 `codec::wav::Buffer`（浮点平面），写盘/播放前由调用方转成
/// `PcmClip`（16 位交织）或直接 `wav::encode`。两层都不碰文件系统。

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "st/codec/wav.hpp"
#include "st/media/audio_output.hpp"

namespace st::media::synth {

/// 波形/音色。
enum class Tone : std::uint8_t {
  Sine,      ///< 纯正弦
  Triangle,  ///< 三角波
  Square,    ///< 方波（限带，避免过强混叠）
  Ocarina,   ///< 陶笛/埙（正弦 + 谐波 + 呼吸噪声）
  Pluck,     ///< 拨弦（衰减锯齿）
};

[[nodiscard]] auto tone_from_string(std::string_view name) -> Tone;
[[nodiscard]] auto to_string(Tone tone) -> std::string_view;

/// ADSR 包络（时间单位秒；`sustain` 是电平 0~1）。
struct Envelope {
  float attack{0.025f};
  float decay{0.06f};
  float sustain{0.72f};
  float release{0.09f};
  /// 增益（线性，1.0 = 不缩放）。
  float gain{0.32f};

  /// 吹奏类（陶笛/长笛）：缓起、长释放。
  [[nodiscard]] static auto wind() -> Envelope;
  /// 打击/拨弦：极短起音、长衰减。
  [[nodiscard]] static auto pluck() -> Envelope;
  /// 节拍器：短促、干净。
  [[nodiscard]] static auto click() -> Envelope;
};

/// 一个音（时间与音高）。
struct Note {
  /// 起始时间（秒，从 0 起）。
  double start{0.0};
  /// 持续（秒；不含释放尾巴——释放由包络自己延长）。
  double duration{0.0};
  /// MIDI 音高（69 = A4）。`< 0` 表示休止（不发声，但占时间）。
  int midi{-1};
  /// 力度（0~1；乘法作用于包络增益）。
  float velocity{0.8f};
};

/// 合成配置。
struct Options {
  std::int32_t sample_rate{44100};
  Tone tone{Tone::Ocarina};
  Envelope envelope{Envelope::wind()};
  /// 立体声：为真时输出 2 声道（左右相同——真正的声像留给将来）；
  /// 为假时单声道。视频封装通常要 44100/2ch，所以导出时用 `true`。
  bool stereo{false};
  /// 整体时长上限（秒；0 = 按最后一件音符算）。
  double max_seconds{0.0};
  /// 节拍器：`interval` 秒响一下，重拍（每 `accent_every` 下）频率更高。
  struct Metronome {
    bool enabled{false};
    double interval{0.5};
    int accent_every{3};
    float gain{0.22f};
    /// 从哪个时刻开始响（秒）——曲谱的前奏不该有节拍器时可以推后。
    double from{0.0};
    /// 到哪个时刻停（秒；0 = 到结尾）。
    double until{0.0};
  } metronome{};
  /// 尾部留白（秒）：让最后一个音的释放不被截断。
  double tail{0.45};
};

/// 渲染一段音符序列。
///
/// 叠加而不是覆盖：同一起点的多个音会相加（和弦）。相加后做**软限幅**
/// （`tanh` 形态）而不是硬夹取——硬夹取在复音处的失真听起来是"破音"，
/// 而软限幅只是压缩一点动态。
[[nodiscard]] auto render(const std::vector<Note>& notes, const Options& options)
    -> codec::wav::Buffer;

/// 单个音的采样（调试/试听音色用）。
[[nodiscard]] auto render_note(int midi, double seconds, const Options& options)
    -> codec::wav::Buffer;

/// 转成播放器要的 16 位交织形态（夹取 + 四舍五入）。
[[nodiscard]] auto to_pcm_clip(const codec::wav::Buffer& buffer) -> PcmClip;

/// 峰值电平（0~1；诊断/防爆音用）。
[[nodiscard]] auto peak(const codec::wav::Buffer& buffer) -> float;

/// 一段窗口内的 RMS（能量；判定"这里有没有声音"用）。
[[nodiscard]] auto rms(const codec::wav::Buffer& buffer, double from_seconds,
                       double to_seconds) -> float;

}  // namespace st::media::synth
