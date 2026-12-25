// 声音连续性探针：从**渲染出来的 PCM**里量"每个长音实际响了多久"。
//
// 为什么不能只测 `sounding_seconds()`：那只证明"算出来的数是 3 拍"。
// 用户听到的是 PCM，中间还隔着合成器（包络/释放/叠加）。万一合成器按
// 自己的口径截断，数字对而声音照样断——本探针量的是**最终样本**。
//
// 判据：把 PCM 按 10ms 窗口算 RMS，统计连续"有声"段的长度；
// 对本曲前三个 `1 - -`（各 3 拍 = 2.5s @72BPM），有声段应在 2.4s 以上
//（留 40ms 气口）。若仍按旧逻辑（1 拍 ≈ 0.83s），有声段只有 ~0.8s。

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "player.hpp"
#include "score.hpp"

auto main(int argc, char** argv) -> int {
  const std::string path = argc > 1 ? argv[1] : "assets/score.json";
  const auto loaded = jianpu::Score::load(path);
  if (!loaded) {
    std::printf("载入失败\n");
    return 1;
  }
  jianpu::Player player;
  player.set_score(*loaded);
  const auto audio = player.render_audio();
  if (!audio) {
    std::printf("渲染失败: %s\n", audio.error().to_string().c_str());
    return 1;
  }
  const auto& buffer = *audio;
  const double rate = static_cast<double>(buffer.sample_rate);
  const std::size_t channels = buffer.channel_count();
  const std::size_t frames = buffer.frame_count();
  if (channels == 0U || frames == 0U) {
    std::printf("渲染结果为空\n");
    return 1;
  }
  std::printf("PCM：%d Hz / %zu ch / %zu 帧 / %.2f s\n", buffer.sample_rate, channels, frames,
              static_cast<double>(frames) / rate);

  // 10ms 窗口 RMS，阈值取全体 RMS 峰值的 8%（自适应：不同音色/音量都适用）。
  const std::size_t window = static_cast<std::size_t>(rate * 0.01);
  std::vector<double> rms;
  rms.reserve(frames / window + 1U);
  double peak = 0.0;
  for (std::size_t start = 0; start + window <= frames; start += window) {
    double sum = 0.0;
    for (std::size_t i = start; i < start + window; ++i) {
      const double v = static_cast<double>(buffer.channels[0][i]);
      sum += v * v;
    }
    const double value = std::sqrt(sum / static_cast<double>(window));
    rms.push_back(value);
    peak = std::max(peak, value);
  }
  const double threshold = peak * 0.08;
  std::printf("峰值 RMS=%.4f · 阈值=%.4f\n\n", peak, threshold);

  // ⚠ 不要用"连续有声段"当判据（本探针初版就错在这）：
  // 这首曲子音符之间只留 40ms 气口，10ms 窗口根本分辨不出，于是整首被量成
  // 一段 62 秒——它对"长音是否撑满"零分辨力，却看起来像通过。
  // 正确口径：**在指定时间窗内**数"有声窗口的占比"。窗 = 该音应当发声的整段。
  const auto coverage = [&](double from_s, double to_s) {
    const std::size_t first = static_cast<std::size_t>(from_s * rate) / window;
    const std::size_t last = std::min(rms.size(), static_cast<std::size_t>(to_s * rate) / window);
    if (last <= first) return 0.0;
    std::size_t loud = 0;
    for (std::size_t i = first; i < last; ++i) {
      if (rms[i] > threshold) ++loud;
    }
    return static_cast<double>(loud) / static_cast<double>(last - first);
  };
  // 找连续"有声"段（长度 ≥ 80ms 才算一段，滤掉 click/噪声）。
  std::vector<std::pair<std::size_t, std::size_t>> runs;
  std::size_t run_start = 0;
  bool in_run = false;
  for (std::size_t i = 0; i < rms.size(); ++i) {
    const bool loud = rms[i] > threshold;
    if (loud && !in_run) {
      run_start = i;
      in_run = true;
    } else if (!loud && in_run) {
      if (i - run_start >= 8U) runs.emplace_back(run_start, i);
      in_run = false;
    }
  }
  if (in_run && rms.size() - run_start >= 8U) runs.emplace_back(run_start, rms.size());

  std::printf("有声段（前 12 个，起点 / 时长）：\n");
  for (std::size_t i = 0; i < runs.size() && i < 12U; ++i) {
    const double start_s = static_cast<double>(runs[i].first * window) / rate;
    const double length_s = static_cast<double>((runs[i].second - runs[i].first) * window) / rate;
    std::printf("  %2zu) t=%7.3fs  长 %.3fs (%.2f 拍)\n", i + 1, start_s, length_s,
                length_s * 72.0 / 60.0);
  }

  // 结论：逐音测"该响的整段里有多少时间有声"。
  //
  // 前三个音在本曲都是 `1 - -`（3 拍 = 2.5s @72BPM）。修好之前，第 1 拍之后
  // 就静音，于是覆盖率 ≈ 0.33；修好之后整段有声（末尾 40ms 气口）≈ 0.97。
  // 这是**能区分两种实现**的判据，而"有没有连续 2.4s 有声"不能（连奏时会连成一片）。
  std::printf("\n逐音覆盖率（该音应发声的整段里有声的比例）：\n");
  const double beat = 60.0 / 72.0;
  bool ok = true;
  std::size_t checked = 0;
  for (std::size_t i = 0; i < loaded->note_count() && checked < 6U; ++i) {
    if (!loaded->notes()[i].sounding()) continue;
    const double from = loaded->start_seconds(i);
    const double full = loaded->sounding_seconds(i);
    if (full < 2.0 * beat) continue;  // 只看长音（≥2 拍）
    const double got = coverage(from, from + full);
    std::printf("  音符 %2zu：应从 %.3fs 响 %.2f 拍 → 覆盖率 %.2f %s\n", i, from, full / beat, got,
                got > 0.90 ? "OK" : "← 提前断开");
    if (got <= 0.90) ok = false;
    ++checked;
  }
  std::printf("\n%s\n", ok ? "通过：每个长音都撑满了自己的整段时长"
                            : "不通过：有长音提前断开（延音线未合并）");
  return ok ? 0 : 2;
}
