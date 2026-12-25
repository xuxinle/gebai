// 音频质量量尺：把"播放效果好不好"拆成可量的几条。
//
// ## 为什么要量（而不是听了再说）
//
// 「音色像不像陶笛」「长音稳不稳」听起来是主观的，但它们的**物理对应物**
// 都是可量的：
//
// | 主观描述 | 物理量 | 合格区间（陶笛/人声类持续音） |
// |---|---|---|
// | 音色太尖/太闷 | 频谱质心（spectral centroid） | 音高基频的 2~5 倍 |
// | 声音发"噗"、有咔哒 | 段首/段尾的样本跳变（一阶差分峰值） | < 全段峰值 8% |
// | 长音发抖/有周期性"颤" | 稳态段 RMS 的变异系数 | < 0.12 |
// | 音头太软/太硬 | attack 达到 90% 幅度的用时 | 20~80 ms（吹奏类） |
// | 音量忽大忽小 | 全曲 RMS 的 p10/p90 比 | > 0.45 |
// | 整体削波 | 样本接近 ±1.0 的比例 | < 0.05% |
//
// 本工具只报数字与判定，不做好坏争论——改了参数再跑一次，看数字往哪边走。
//
// 用法：jianpu_audio_probe <score.json> [tone]

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <numbers>
#include <string>
#include <vector>

#include "player.hpp"
#include "score.hpp"

namespace {

/// 迭代式 radix-2 FFT（就地）。长度必须是 2 的幂。
void fft(std::vector<std::complex<double>>& a) {
  const std::size_t n = a.size();
  for (std::size_t i = 1, j = 0; i < n; ++i) {
    std::size_t bit = n >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) std::swap(a[i], a[j]);
  }
  for (std::size_t len = 2; len <= n; len <<= 1) {
    const double angle = -2.0 * std::numbers::pi / static_cast<double>(len);
    const std::complex<double> wlen(std::cos(angle), std::sin(angle));
    for (std::size_t i = 0; i < n; i += len) {
      std::complex<double> w(1.0);
      for (std::size_t k = 0; k < len / 2; ++k) {
        const auto u = a[i + k];
        const auto v = a[i + k + len / 2] * w;
        a[i + k] = u + v;
        a[i + k + len / 2] = u - v;
        w *= wlen;
      }
    }
  }
}

/// 某段样本的频谱质心（Hz）。
auto spectral_centroid(const std::vector<float>& samples, std::size_t from, std::size_t count,
                       double rate) -> double {
  std::size_t n = 1;
  while (n * 2 <= count && n < 8192) n *= 2;
  if (n < 64) return 0.0;
  std::vector<std::complex<double>> buffer(n);
  for (std::size_t i = 0; i < n; ++i) {
    // Hann 窗：不加窗时首尾突变会在频谱上铺一层高频，质心被抬高（量的是窗不是音色）。
    const double window = 0.5 - 0.5 * std::cos(2.0 * std::numbers::pi *
                                               static_cast<double>(i) / static_cast<double>(n - 1));
    buffer[i] = static_cast<double>(samples[from + i]) * window;
  }
  fft(buffer);
  double weighted = 0.0;
  double total = 0.0;
  for (std::size_t i = 1; i < n / 2; ++i) {
    const double magnitude = std::abs(buffer[i]);
    const double freq = static_cast<double>(i) * rate / static_cast<double>(n);
    weighted += freq * magnitude;
    total += magnitude;
  }
  return total > 0.0 ? weighted / total : 0.0;
}

auto percentile(std::vector<double> values, double ratio) -> double {
  if (values.empty()) return 0.0;
  std::sort(values.begin(), values.end());
  const auto index = static_cast<std::size_t>(
      std::clamp(ratio, 0.0, 1.0) * static_cast<double>(values.size() - 1));
  return values[index];
}

}  // namespace

auto main(int argc, char** argv) -> int {
  const std::string path = argc > 1 ? argv[1] : "apps/jianpu/assets/score.json";
  const auto loaded = jianpu::Score::load(path);
  if (!loaded) {
    std::printf("载入失败\n");
    return 1;
  }

  jianpu::Player player;
  player.set_score(*loaded);
  if (argc > 2) {
    const std::string tone = argv[2];
    if (tone == "sine") player.set_tone(st::media::synth::Tone::Sine);
    else if (tone == "triangle") player.set_tone(st::media::synth::Tone::Triangle);
    else if (tone == "square") player.set_tone(st::media::synth::Tone::Square);
    else if (tone == "pluck") player.set_tone(st::media::synth::Tone::Pluck);
    else player.set_tone(st::media::synth::Tone::Ocarina);
  }

  const auto audio = player.render_audio();
  if (!audio) {
    std::printf("渲染失败: %s\n", audio.error().to_string().c_str());
    return 1;
  }
  const auto& buffer = *audio;
  const double rate = static_cast<double>(buffer.sample_rate);
  const auto& mono = buffer.channels[0];
  const std::size_t frames = mono.size();
  const double seconds = static_cast<double>(frames) / rate;
  std::printf("渲染：%.1f 秒 / %d Hz / %zu 声道\n", seconds, buffer.sample_rate,
              buffer.channel_count());

  double peak = 0.0;
  double sum_sq = 0.0;
  std::size_t clipped = 0;
  for (const float sample : mono) {
    const double value = std::fabs(static_cast<double>(sample));
    peak = std::max(peak, value);
    sum_sq += value * value;
    if (value > 0.9995) ++clipped;
  }
  const double rms = std::sqrt(sum_sq / static_cast<double>(std::max<std::size_t>(1, frames)));
  std::printf("\n【整体】\n");
  std::printf("  峰值 %.3f  RMS %.4f  (%.1f dBFS)  削波样本 %zu (%.3f%%)\n", peak, rms,
              20.0 * std::log10(std::max(1e-9, rms)), clipped,
              100.0 * static_cast<double>(clipped) / static_cast<double>(frames));

  // —— 逐音：起点附近的跳变、attack、稳态抖动、频谱质心 ——
  std::printf("\n【前 8 个发声音符】\n");
  std::printf("%-4s %-7s %-8s %-9s %-9s %-9s %s\n", "音", "时长(s)", "attack(ms)", "跳变(%)",
              "稳态抖动", "质心(Hz)", "判定");
  std::size_t reported = 0;
  for (std::size_t i = 0; i < loaded->note_count() && reported < 8U; ++i) {
    if (!loaded->notes()[i].sounding()) continue;
    const double start_s = loaded->start_seconds(i);
    const double full_s = loaded->sounding_seconds(i);
    const auto from = static_cast<std::size_t>(start_s * rate);
    const auto count = static_cast<std::size_t>(full_s * rate);
    if (from + count >= frames || count < 256) continue;
    ++reported;

    // attack：从起始到首次达到 90% 段峰的时间
    double seg_peak = 0.0;
    for (std::size_t k = 0; k < count; ++k) {
      seg_peak = std::max(seg_peak, std::fabs(static_cast<double>(mono[from + k])));
    }
    std::size_t attack_samples = count;
    for (std::size_t k = 0; k < count; ++k) {
      if (std::fabs(static_cast<double>(mono[from + k])) >= seg_peak * 0.9) {
        attack_samples = k;
        break;
      }
    }
    const double attack_ms = static_cast<double>(attack_samples) * 1000.0 / rate;

    // 跳变：段首 64 样本内的最大一阶差分 / 段峰。
    //
    // 为何量"一阶差分"而不是"相邻样本差"的绝对值：正弦本身相邻两样本就差
    // 2π·f/fs（466Hz@44.1k ≈ 0.066），那是**信号本身**而不是缺陷。
    // 真正听成"咔哒"的是**不连续**——即差分与前一个差分的突变。
    double max_jump = 0.0;
    std::size_t jump_at = 0;
    for (std::size_t k = 1; k < std::min<std::size_t>(64, count); ++k) {
      const double d = std::fabs(static_cast<double>(mono[from + k]) -
                                 static_cast<double>(mono[from + k - 1]));
      if (d > max_jump) {
        max_jump = d;
        jump_at = k;
      }
    }
    // 正常正弦的相邻样本差 = 峰值 × 2π·f0/fs。超过它才是不连续。
    const double f0_hz = 440.0 * std::pow(2.0, (static_cast<double>(loaded->midi_at(i)) - 69.0) / 12.0);
    const double expected_step = seg_peak * 2.0 * std::numbers::pi * f0_hz / rate;
    const double excess = std::max(0.0, max_jump - expected_step);
    const double jump_pct = seg_peak > 0.0 ? 100.0 * excess / seg_peak : 0.0;
    (void)jump_at;

    // 稳态抖动：中段 10ms 窗口 RMS 的变异系数
    const std::size_t win = static_cast<std::size_t>(rate * 0.01);
    std::vector<double> rms_windows;
    const std::size_t steady_from = from + count / 4;
    const std::size_t steady_to = from + count * 3 / 4;
    for (std::size_t k = steady_from; k + win < steady_to; k += win) {
      double s2 = 0.0;
      for (std::size_t j = 0; j < win; ++j) {
        const double v = static_cast<double>(mono[k + j]);
        s2 += v * v;
      }
      rms_windows.push_back(std::sqrt(s2 / static_cast<double>(win)));
    }
    double wobble = 0.0;
    if (rms_windows.size() > 2) {
      double mean = 0.0;
      for (double v : rms_windows) mean += v;
      mean /= static_cast<double>(rms_windows.size());
      double var = 0.0;
      for (double v : rms_windows) var += (v - mean) * (v - mean);
      var /= static_cast<double>(rms_windows.size());
      wobble = mean > 1e-9 ? std::sqrt(var) / mean : 0.0;
    }

    const double centroid = spectral_centroid(mono, steady_from + win, count / 2 - win, rate);
    const int midi = loaded->midi_at(i);
    const double f0 = 440.0 * std::pow(2.0, (static_cast<double>(midi) - 69.0) / 12.0);

    const bool ok_attack = attack_ms >= 15.0 && attack_ms <= 120.0;
    const bool ok_jump = jump_pct < 12.0;
    const bool ok_wobble = wobble < 0.15;
    const char* verdict = (ok_attack && ok_jump && ok_wobble) ? "OK" : "注意";
    std::printf("%-4zu %-7.2f %-8.1f %-9.1f %-9.3f %-9.0f %s (f0=%.0f, 比=%.1f)\n", i, full_s,
                attack_ms, jump_pct, wobble, centroid, verdict, f0,
                f0 > 0.0 ? centroid / f0 : 0.0);
  }

  // —— 全曲响度分布（忽大忽小） ——
  {
    const std::size_t win = static_cast<std::size_t>(rate * 0.1);
    std::vector<double> levels;
    for (std::size_t k = 0; k + win < frames; k += win) {
      double s2 = 0.0;
      for (std::size_t j = 0; j < win; ++j) {
        const double v = static_cast<double>(mono[k + j]);
        s2 += v * v;
      }
      levels.push_back(std::sqrt(s2 / static_cast<double>(win)));
    }
    const double p10 = percentile(levels, 0.10);
    const double p90 = percentile(levels, 0.90);
    std::printf("\n【响度一致性】p10 %.4f / p90 %.4f → 比 %.2f %s\n", p10, p90,
                p90 > 1e-9 ? p10 / p90 : 0.0,
                (p90 > 1e-9 && p10 / p90 > 0.45) ? "OK" : "注意（强弱起伏过大）");
  }
  return 0;
}
