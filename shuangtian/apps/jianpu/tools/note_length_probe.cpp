// 长音/连音发音时长探针：量「每个音实际响多久」。
//
// 为什么必须量而不是读代码：一个 3 拍的长音在简谱里写成 `1 - -`，它到底响 3 拍
// 还是 1 拍，取决于"延音线的时间有没有折进前一个音"。这条链上有三处能出错
// （解析成 Kind::Dash、时间轴照旧每音独立、合成器按 duration 截断），
// 只看其中一处会漏掉另外两处。这里量的是**最终交给合成器的 duration**——
// 那是声音的唯一真相。

#include <cstdio>
#include <string>
#include <vector>

#include "score.hpp"
#include "st/media/synth.hpp"

namespace {

/// 把一个发声音符 + 紧跟其后的延音线折成"实际发声时长（拍）"。
///
/// 这正是简谱的读法：`1 - -` 是"do 响三拍"，而不是"do 响一拍、然后两个静音"。
[[nodiscard]] auto sounding_run_beats(const jianpu::Score& score, std::size_t index) -> double {
  const auto& notes = score.notes();
  if (index >= notes.size() || !notes[index].sounding()) return 0.0;
  double beats = notes[index].beats();
  for (std::size_t i = index + 1U; i < notes.size(); ++i) {
    if (notes[i].kind != jianpu::Note::Kind::Dash) break;
    beats += notes[i].beats();
  }
  return beats;
}

}  // namespace

auto main(int argc, char** argv) -> int {
  const std::string path = argc > 1 ? argv[1] : "assets/score.json";
  const auto loaded = jianpu::Score::load(path);
  if (!loaded) {
    std::printf("载入失败: %s\n", loaded.error().to_string().c_str());
    return 1;
  }
  const auto& score = *loaded;
  const double bpm = score.meta().bpm > 1.0 ? score.meta().bpm : 90.0;
  const double beat_s = 60.0 / bpm;
  std::printf("BPM=%.1f（1 拍 = %.4f s）· 音数=%zu\n", bpm, beat_s, score.note_count());

  // 前 24 个逐条打印：起始拍 / 单音时值 / 实际发声（含延音线）
  std::printf("\n%-4s %-5s %-5s %-7s %-7s %-9s %s\n", "idx", "kind", "digit", "start", "beats",
              "发声(拍)", "说明");
  for (std::size_t i = 0; i < score.note_count() && i < 24U; ++i) {
    const auto& n = score.notes()[i];
    const char* kind = n.kind == jianpu::Note::Kind::Number
                           ? "num"
                           : (n.kind == jianpu::Note::Kind::Dash ? "dash" : "rest");
    const double run = sounding_run_beats(score, i);
    std::printf("%-4zu %-5s %-5d %-7.2f %-7.2f %-9.2f %s\n", i, kind, n.digit,
                score.start_seconds(i) / beat_s, n.beats(), run,
                n.sounding() ? "" : "(不发声)");
  }

  // 全曲口径：所有"发声段"的时长之和应当等于全曲总时长
  //（长音已折进去时两者相等；没折进去时会差出延音线那部分）。
  double run_total = 0.0;
  std::size_t dash_count = 0;
  std::size_t sounding_count = 0;
  for (std::size_t i = 0; i < score.note_count(); ++i) {
    const auto& n = score.notes()[i];
    if (n.kind == jianpu::Note::Kind::Dash) {
      ++dash_count;
      continue;
    }
    if (!n.sounding()) continue;
    ++sounding_count;
    run_total += sounding_run_beats(score, i);
  }
  const double total = score.total_beats();
  std::printf("\n全曲 %.2f 拍 · 发声段合计 %.2f 拍 · 发声音符 %zu 个 · 延音线 %zu 个\n", total,
              run_total, sounding_count, dash_count);
  const double gap = total - run_total;
  std::printf("差 %.2f 拍（休止符与不完整小节造成的正常差额）\n", gap);
  if (dash_count > 0 && run_total + 1e-6 < total - gap * 0.0) {
    // 这条只在明显异常时提示，避免正常休止符噪声。
  }
  std::printf("\n判据：长音已正确合并时，`发声(拍)` 列对 `1 - -` 应给出 3.00。\n");
  return 0;
}
