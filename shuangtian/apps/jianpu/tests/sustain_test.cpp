// 长音 / 连音的发音时长契约。
//
// ## 这一层为什么必须单测
//
// 简谱的长音写成 `1 - -`：延音线在**数据层是独立音符**（渲染器要画那条横线），
// 但它不发音。于是"这个音占几拍"与"这个音该响多久"是两个数，而**看谱面看不出来
// 它算错了**——谱子画得好好的，只是声音在第 1 拍就断了。
//
// 实测代价（2026-12-25）：曲谱应用导出/播放时，每个长音都在第 1 拍后静音，
// 而高亮继续往后走两拍。全曲 119 个延音线（≈99 秒）受影响。
// 这条缺陷不会被任何"画面断言"抓到，只能用「时长」这个量钉住。
#include <cmath>
#include <string>

#include "../src/score.hpp"
#include "st/test/test.hpp"

namespace {

/// 一拍多少秒（用于把秒折回拍，断言可读）。
constexpr double kBeatSeconds = 0.5;  // 120 BPM

/// 构造一份最小曲谱：`1 - -`（一个音 + 两条延音线）。
[[nodiscard]] auto run_of(std::string_view notes_json, std::string_view measures_json)
    -> st::Result<jianpu::Score> {
  std::string json = R"({"title":"probe","keynote":"1=C","timeSignature":[4,4],"bpm":120,)"
                     R"("notes":)";
  json.append(notes_json);
  json.append(R"(,"measures":)");
  json.append(measures_json);
  json.append("}");
  return jianpu::Score::from_json(json);
}

}  // namespace

ST_TEST(jianpu_long_note_sounds_through_its_sustain_dashes) {
  // `1 - -` 必须是**响三拍**，不是"响一拍静两拍"。
  const auto parsed = run_of(
      R"([{"d":1},{"d":-1},{"d":-1}])",
      R"([{"first_note":0,"count":3,"beats":3}])");
  ST_REQUIRE(parsed.has_value());
  const auto& score = *parsed;

  ST_CHECK(score.note_count() == 3U);
  // 自己那一格仍是一拍（高亮的"当前音"口径不能变，否则延音线不该被高亮）。
  ST_CHECK(std::abs(score.duration_seconds(0) - kBeatSeconds) < 1e-9);
  // 但发声要三拍。
  ST_CHECK(std::abs(score.sounding_seconds(0) - 3.0 * kBeatSeconds) < 1e-9);
  // 延音线自己不发声。
  ST_CHECK(score.sounding_seconds(1) == 0.0);
  ST_CHECK(score.sounding_seconds(2) == 0.0);
  // 起始位置不变：延音线仍占它们各自的时间格。
  ST_CHECK(std::abs(score.start_seconds(1) - 1.0 * kBeatSeconds) < 1e-9);
  ST_CHECK(std::abs(score.start_seconds(2) - 2.0 * kBeatSeconds) < 1e-9);
}

ST_TEST(jianpu_sustain_run_stops_at_a_rest) {
  // `1 - 0`：那个 `-` 属于 `1`（响两拍），`0` 是独立的静音拍。
  // 若实现写成"无限往后吞"，这个音会吞掉休止符——听感上是一句该停的地方没停。
  const auto parsed = run_of(
      R"([{"d":1},{"d":-1},{"d":0}])",
      R"([{"first_note":0,"count":3,"beats":3}])");
  ST_REQUIRE(parsed.has_value());
  const auto& score = *parsed;
  ST_CHECK(std::abs(score.sounding_seconds(0) - 2.0 * kBeatSeconds) < 1e-9);
  ST_CHECK(score.sounding_seconds(2) == 0.0);
}

ST_TEST(jianpu_sustain_run_stops_at_the_next_pitch) {
  // `1 - 3`：`-` 属于 `1`；`3` 是新音，不能被前一个音吞掉。
  const auto parsed = run_of(
      R"([{"d":1},{"d":-1},{"d":3}])",
      R"([{"first_note":0,"count":2,"beats":2},{"first_note":2,"count":1,"beats":1}])");
  ST_REQUIRE(parsed.has_value());
  const auto& score = *parsed;
  ST_CHECK(std::abs(score.sounding_seconds(0) - 2.0 * kBeatSeconds) < 1e-9);
  ST_CHECK(std::abs(score.sounding_seconds(2) - 1.0 * kBeatSeconds) < 1e-9);
}

ST_TEST(jianpu_sustain_run_stops_at_end_of_score) {
  // 曲尾就是延音线时不能越界（`sounding_seconds` 会走到 notes 末尾）。
  const auto parsed = run_of(
      R"([{"d":1},{"d":-1}])",
      R"([{"first_note":0,"count":2,"beats":2}])");
  ST_REQUIRE(parsed.has_value());
  ST_CHECK(std::abs(parsed->sounding_seconds(0) - 2.0 * kBeatSeconds) < 1e-9);
  // 越界索引要安全返回 0（而不是 UB）。
  ST_CHECK(parsed->sounding_seconds(99) == 0.0);
}

ST_TEST(jianpu_beamed_note_keeps_its_own_length) {
  // 八分音符（一道减时线）不能被"长音合并"改长：它后面没有延音线。
  const auto parsed = run_of(
      R"([{"d":3,"beams":1},{"d":2}])",
      R"([{"first_note":0,"count":2,"beats":1.5}])");
  ST_REQUIRE(parsed.has_value());
  ST_CHECK(std::abs(parsed->sounding_seconds(0) - 0.5 * kBeatSeconds) < 1e-9);
  ST_CHECK(std::abs(parsed->sounding_seconds(1) - 1.0 * kBeatSeconds) < 1e-9);
}

ST_TEST(jianpu_embedded_score_long_notes_cover_their_dashes) {
  // 真实曲谱：全曲"发声段合计"必须把延音线那部分算进去。
  //
  // 口径：总时长 - 发声段合计 = 休止符与不完整小节占的时间。
  // 修好之前这个差额 ≈ 119 拍（全部延音线）；修好之后只剩休止符。
  // 这里断言差额**远小于**延音线总拍数，即"那些拍已经被折进发声段"。
  const auto loaded = jianpu::Score::load("apps/jianpu/assets/score.json");
  ST_REQUIRE(loaded.has_value());
  const auto& score = *loaded;

  double sounding = 0.0;
  double dash_beats = 0.0;
  for (std::size_t i = 0; i < score.note_count(); ++i) {
    const auto& note = score.notes()[i];
    if (note.kind == jianpu::Note::Kind::Dash) {
      dash_beats += note.beats();
      continue;
    }
    sounding += score.sounding_seconds(i) * (score.meta().bpm / 60.0);
  }
  const double total = score.total_beats();
  ST_CHECK(dash_beats > 100.0);  // 这份谱确实有大量延音线（否则本用例没意义）
  // 发声段合计 = 总拍数 - 休止符拍数；延音线拍数已包含在发声段里。
  ST_CHECK(sounding > total - dash_beats - 1.0);
  ST_CHECK(sounding <= total + 1e-6);
}
