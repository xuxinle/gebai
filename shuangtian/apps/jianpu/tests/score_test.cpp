// 曲谱模型回归：时值/音高/时间轴/排版行。
//
// 这一层是**纯计算**，所以能钉死的东西比渲染多得多：
// 时值换算错一位会让整首走调，音高换算错一处会让个别音刺耳，
// 时间轴错会让高亮与声音对不上。这三类缺陷在截图上都看不出来。

#include <cmath>
#include <string>

#include "../src/score.hpp"
#include "st/core/error.hpp"
#include "st/core/fs.hpp"
#include "st/test/test.hpp"

namespace {

/// 从仓库内的曲谱数据读。
///
/// ⚠ 路径是**相对仓库根**的：本应用迁为框架内置工程后，`st test` 的工作目录是
/// 框架根（不是应用目录）。独立工程时期这里写的是 `assets/score.json`——
/// 迁移时这类"相对谁"的路径会静默失效（表现是用例读不到文件，而不是编译错）。
///
/// 返回 `Result` 而不是在这里断言：`ST_REQUIRE` 内部是 `return;`
/// （用例函数是 `void`），在值返回函数里用不了。
[[nodiscard]] auto load_score() -> st::Result<jianpu::Score> {
  return jianpu::Score::load("apps/jianpu/assets/score.json");
}

}  // namespace

ST_TEST(jianpu_note_beats_follow_the_jianpu_convention) {
  jianpu::Note quarter{};
  quarter.kind = jianpu::Note::Kind::Number;
  quarter.digit = 1;
  ST_CHECK(quarter.beats() == 1.0);

  jianpu::Note eighth = quarter;
  eighth.beams = 1;
  ST_CHECK(eighth.beats() == 0.5);

  jianpu::Note sixteenth = quarter;
  sixteenth.beams = 2;
  ST_CHECK(sixteenth.beats() == 0.25);

  // 附点增时一半：四分附点 = 1.5 拍。
  jianpu::Note dotted = quarter;
  dotted.dot = true;
  ST_CHECK(dotted.beats() == 1.5);
  // 八分附点 = 0.75。
  jianpu::Note dotted_eighth = eighth;
  dotted_eighth.dot = true;
  ST_CHECK(dotted_eighth.beats() == 0.75);

  // 延音线固定占一个四分音符，且不发声。
  jianpu::Note dash{};
  dash.kind = jianpu::Note::Kind::Dash;
  ST_CHECK(dash.beats() == 1.0);
  ST_CHECK(!dash.sounding());
  // 休止符同样不发声，但占时间。
  jianpu::Note rest{};
  rest.kind = jianpu::Note::Kind::Rest;
  rest.digit = 0;
  ST_CHECK(!rest.sounding());
  ST_CHECK(rest.beats() == 1.0);
}

ST_TEST(jianpu_embedded_score_loads_with_expected_shape) {
  const auto loaded = load_score();
  ST_REQUIRE(loaded.has_value());
  const auto& score = *loaded;
  // 这份曲谱是 3/4、106 小节、333 个音符（含延音线）。
  ST_CHECK(score.meta().beats_per_measure == 3);
  ST_CHECK(score.measures().size() == 106U);
  ST_CHECK(score.note_count() == 333U);
  ST_CHECK(score.meta().keynote.starts_with("1="));
}

ST_TEST(jianpu_key_signature_maps_to_midi_correctly) {
  // 构造一份最小的曲谱：C 大调 do（1，无八度点）应当是 MIDI 60（中央 C）。
  //
  // 这条断言值钱的地方在"唱名法"本身：`1`→0 半音、`3`→4、`4`→5、`7`→11。
  // 把 `4` 当成 5 个半音之后的**错表**在单独听一个音时几乎听不出来，
  // 但整首会走调——所以必须钉在表上，而不是靠听。
  constexpr std::string_view kJson = R"({
    "title": "probe", "keynote": "1=C", "timeSignature": [4, 4], "bpm": 60,
    "notes": [
      {"d": 1, "beams": 0, "dot": false, "octave": 0},
      {"d": 3, "beams": 0, "dot": false, "octave": 0},
      {"d": 4, "beams": 0, "dot": false, "octave": 0},
      {"d": 5, "beams": 0, "dot": false, "octave": 0},
      {"d": 7, "beams": 0, "dot": false, "octave": 0}
    ],
    "measures": [{"first_note": 0, "count": 5, "beats": 5}]
  })";
  const auto parsed = jianpu::Score::from_json(kJson);
  ST_REQUIRE(parsed.has_value());
  const auto& score = *parsed;
  ST_CHECK(score.midi_at(0) == 60);  // do
  ST_CHECK(score.midi_at(1) == 64);  // mi
  ST_CHECK(score.midi_at(2) == 65);  // fa
  ST_CHECK(score.midi_at(3) == 67);  // sol
  ST_CHECK(score.midi_at(4) == 71);  // si
  // 八度点：+1 高八度、-1 低八度。
  ST_CHECK(score.midi_at(0, 12) == 72);
}

ST_TEST(jianpu_flat_key_is_parsed_not_ignored) {
  // `1=bB` 的 `b` 是**降号**，不是音名的一部分。把 `bB` 当成 "B" 会让整首
  // 高一个半音，而这种错只有对着钢琴才听得出（所以在数据层钉死）。
  constexpr std::string_view kBflat = R"({
    "title": "probe", "keynote": "1=bB", "timeSignature": [4, 4], "bpm": 60,
    "notes": [{"d": 1, "beams": 0, "dot": false, "octave": 0}],
    "measures": [{"first_note": 0, "count": 1, "beats": 1}]
  })";
  const auto parsed = jianpu::Score::from_json(kBflat);
  ST_REQUIRE(parsed.has_value());
  // 降 B = 音级 10 → 60 + 10 = 70。
  ST_CHECK(parsed->key_root() == 10);
  ST_CHECK(parsed->midi_at(0) == 70);

  constexpr std::string_view kC = R"({
    "title": "probe", "keynote": "1=C", "timeSignature": [4, 4], "bpm": 60,
    "notes": [{"d": 1, "beams": 0, "dot": false, "octave": 0}],
    "measures": [{"first_note": 0, "count": 1, "beats": 1}]
  })";
  ST_CHECK(jianpu::Score::from_json(kC)->key_root() == 0);
}

ST_TEST(jianpu_timeline_is_monotonic_and_matches_bpm) {
  const auto loaded = load_score();
  ST_REQUIRE(loaded.has_value());
  const auto& score = *loaded;
  const double total = score.total_seconds();
  ST_CHECK(total > 100.0);  // 这首约 4 分钟
  // 起点 0、"最后一个音起点"严格小于总时长。
  ST_CHECK(score.start_seconds(0) == 0.0);
  ST_CHECK(score.start_seconds(score.note_count() - 1) < total);
  // 时间轴单调不减。
  bool monotonic = true;
  for (std::size_t i = 1; i < score.note_count(); ++i) {
    if (score.start_seconds(i) + 1e-9 < score.start_seconds(i - 1)) monotonic = false;
  }
  ST_CHECK(monotonic);
  // 反查：给每个音的起点，必须落回它自己（允许落在音内任意处）。
  std::size_t mismatches = 0;
  for (std::size_t i = 0; i < score.note_count(); ++i) {
    const double at = score.start_seconds(i) + 1e-6;
    if (score.index_at(at) != i) ++mismatches;
  }
  ST_CHECK(mismatches == 0U);
}

ST_TEST(jianpu_lines_follow_the_original_score_layout) {
  // 原谱是 11 个系统（排版行）。按行号切分必须得到 11 行，
  // 而不是"每 8 小节一行"那种机械切分（那会把乐句从中间劈开）。
  const auto loaded = load_score();
  ST_REQUIRE(loaded.has_value());
  const auto& score = *loaded;
  const auto lines = score.lines();
  ST_CHECK(lines.size() == 11U);
  // 每行的小节数之和 = 总小节数（不丢不重）。
  std::size_t counted = 0;
  for (const auto& line : lines) counted += line.measure_count;
  ST_CHECK(counted == score.measures().size());
  // 显式指定每行小节数时，按它切。
  const auto forced = score.lines(5);
  ST_CHECK(forced.size() == (score.measures().size() + 4U) / 5U);
  ST_CHECK(forced.front().measure_count == 5U);
}

ST_TEST(jianpu_validate_reports_known_irregular_measures) {
  // 这份曲谱有三处间奏/反复造成的空小节（原谱本身如此）。
  // `validate` 必须**如实报出来**，而不是静默当作正常——
  // 用户看到提示才能判断"是谱子本来如此"还是"我解析错了"。
  const auto loaded = load_score();
  ST_REQUIRE(loaded.has_value());
  const auto& score = *loaded;
  const auto problems = score.validate();
  ST_CHECK(!problems.empty());
  ST_CHECK(problems.find("小节") != std::string::npos);
}

ST_TEST(jianpu_empty_score_is_rejected_not_silently_empty) {
  // 空曲谱必须给错误，而不是产出"一个能载入但什么都没有"的对象。
  constexpr std::string_view kEmpty = R"({"title": "x", "notes": []})";
  const auto parsed = jianpu::Score::from_json(kEmpty);
  ST_CHECK(!parsed.has_value());
  constexpr std::string_view kGarbage = "not json at all";
  ST_CHECK(!jianpu::Score::from_json(kGarbage).has_value());
}
