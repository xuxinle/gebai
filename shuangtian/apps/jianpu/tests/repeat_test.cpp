// 反复段（`|: … :|`）的**演奏语义**测试。
//
// ## 为什么要单独测“演奏顺序”
//
// 反复记号是谱面上最容易写错、也最难靠肉眼发现的一类：
//   · 展开少了 → 少奏一段，听起来“跳过了一句”，但谱面看着是完整的；
//   · 展开多了 → 多奏一段，听感是“重复了一遍不该重复的”；
//   · 带 `1.` / `2.` 结尾时，把 `1.` 当普通重复 → 收尾完全不搭。
//
// 三种都不会崩、不会报错，只有在**把音逐个听一遍**时才暴露。
// 而“演奏顺序”本身是个纯数据（小节下标序列），可以无音频地断言。
//
// 判据（按重要性）：
//   ① 无反复记号 = 原序（不能因为加了反复机制就把普通谱弄乱）；
//   ② 最简单的一段反复，序列正确；
//   ③ **总小节数**对得上（少一个或多一个都错）；
//   ④ 带 `1.` 结尾时，最后一遍跳过 `1.`；
//   ⑤ 反复段的音符在时间轴上**确实出现两次**（这是“真的重奏”）。
#include <algorithm>
#include <format>
#include <string>
#include <vector>

#include "../src/player.hpp"
#include "../src/score.hpp"
#include "st/test/test.hpp"

namespace {

/// 一个小节的反复记号（`-1` = 无）。
struct Marks {
  int repeat_from{-1};
  int repeat_to{-1};
  int first_ending_from{-1};
  int first_ending_end{-1};
};

/// 造一份最小谱：`measure_count` 个小节、每小节 3 个发声音。
///
/// 反复记号**直接拼进 JSON**，不用事后字符串插入。
/// （早先那版用 `find("{\"first_note\":")` 定位后插入字段，第二次插入时
/// 前一节的开头已经变成 `{"repeat_from":…,"first_note":`，于是查找错位、
/// 标记落到错误的小节上——测试红了，而红的是**测试自己**。
/// 造数据一律整体生成，不做文本补丁。）
[[nodiscard]] auto make_score(std::size_t measure_count,
                              const std::vector<Marks>& marks = {}) -> std::string {
  std::string json = R"({"title":"t","keynote":"1=C","timeSignature":[3,4],"bpm":120,"measures":[)";
  for (std::size_t i = 0; i < measure_count; ++i) {
    if (i > 0) json += ",";
    json += std::format(R"({{"first_note":{},"count":3,"beats":3.0,"system":0)", i * 3U);
    if (i < marks.size()) {
      if (marks[i].repeat_from >= 0) {
        json += std::format(R"(,"repeat_from":{})", marks[i].repeat_from);
      }
      if (marks[i].repeat_to >= 0) {
        json += std::format(R"(,"repeat_to":{})", marks[i].repeat_to);
      }
      if (marks[i].first_ending_end >= 0) {
        json += std::format(R"(,"first_ending_end":{})", marks[i].first_ending_end);
      }
      if (marks[i].first_ending_from >= 0) {
        json += std::format(R"(,"first_ending_from":{})", marks[i].first_ending_from);
      }
    }
    json += "}";
  }
  json += R"(],"notes":[)";
  for (std::size_t i = 0; i < measure_count * 3U; ++i) {
    if (i > 0) json += ",";
    json += R"({"d":1,"beams":0,"dot":false,"octave":0})";
  }
  json += "]}";
  return json;
}

}  // namespace

ST_TEST(jianpu_score_without_repeat_plays_in_measure_order) {
  // ① 没有记号时必须原序——这是“不破坏普通谱”的底线。
  const auto parsed = jianpu::Score::from_json(make_score(4));
  ST_REQUIRE(parsed.has_value());
  const auto order = parsed->performance_measure_order();
  ST_REQUIRE(order.size() == 4U);
  for (std::size_t i = 0; i < 4U; ++i) ST_CHECK(order[i] == i);
}

ST_TEST(jianpu_simple_repeat_expands_to_full_sequence) {
  // ②③ 第 1..2 小节为反复段（`|:` 在 m1，`:|` 在 m2），全曲 4 小节。
  // 期望：m0, [m1, m2] ×2, m3 = 0,1,2,1,2,3（共 6 项）。
  std::vector<Marks> marks(4);
  marks[1].repeat_from = 1;
  marks[2].repeat_to = 1;
  const auto parsed = jianpu::Score::from_json(make_score(4, marks));
  ST_REQUIRE(parsed.has_value());
  const auto order = parsed->performance_measure_order();
  ST_REQUIRE(order.size() == 6U);
  ST_CHECK(order[0] == 0U);
  ST_CHECK(order[1] == 1U);
  ST_CHECK(order[2] == 2U);
  ST_CHECK(order[3] == 1U);  // 回到段首
  ST_CHECK(order[4] == 2U);
  ST_CHECK(order[5] == 3U);  // 继续往后
}

ST_TEST(jianpu_repeat_span_is_reported_for_drawing) {
  // 谱面绘制需要知道“哪几小节是反复段”，所以 `repeat_spans()` 必须给出区间。
  std::vector<Marks> marks(5);
  marks[1].repeat_from = 1;
  marks[3].repeat_to = 1;
  const auto parsed = jianpu::Score::from_json(make_score(5, marks));
  ST_REQUIRE(parsed.has_value());
  const auto spans = parsed->repeat_spans();
  ST_REQUIRE(spans.size() == 1U);
  ST_CHECK(spans[0].from_measure == 1U);
  ST_CHECK(spans[0].to_measure == 3U);
  ST_CHECK(spans[0].times == 2);
}

ST_TEST(jianpu_first_ending_is_skipped_on_last_pass) {
  // ④ 带 `1.` 结尾：段 m1..m5，`1.` 结尾是 m3..m4，`2.` 结尾是 m5。
  //
  // 正确演奏：m0, m1, m2, m3, m4, [回跳] m1, m2, m5
  //   即第一遍奏 1.，第二遍跳过 1. 直接进 2.。
  // 错误（把 1. 当普通重复）：第二遍又奏 m3,m4，收尾不搭。
  std::vector<Marks> marks(6);
  marks[1].repeat_from = 1;
  marks[3].first_ending_from = 3;
  marks[4].first_ending_end = 4;
  marks[5].repeat_to = 1;
  const auto parsed = jianpu::Score::from_json(make_score(6, marks));
  ST_REQUIRE(parsed.has_value());
  const auto order = parsed->performance_measure_order();
  // 第二遍必须跳过 m3、m4
  const auto count_of = [&order](std::size_t m) {
    return static_cast<int>(std::count(order.begin(), order.end(), m));
  };
  ST_CHECK(count_of(0) == 1);
  ST_CHECK(count_of(1) == 2);  // 段首两遍
  ST_CHECK(count_of(2) == 2);
  ST_CHECK(count_of(3) == 1);  // `1.` 只奏一遍
  ST_CHECK(count_of(4) == 1);
  ST_CHECK(count_of(5) == 1);  // `2.` 只奏一遍
}

ST_TEST(jianpu_repeat_does_not_change_total_note_duration) {
  // ⑤ 真“重奏”的判据：演奏序列里的音符数 = 谱面音符数 × 遍数。
  //
  // 这条与“展开顺序对”互补：顺序对但少了音（例如段尾音被跳过），
  // 前一条查不出来，这条能查出来。
  std::vector<Marks> marks(4);
  marks[1].repeat_from = 1;
  marks[2].repeat_to = 1;
  const auto parsed = jianpu::Score::from_json(make_score(4, marks));
  ST_REQUIRE(parsed.has_value());

  jianpu::Player player;
  player.set_score(*parsed);
  // 反复段 2 小节各奏 2 遍 → 总发声音符 = (4 + 2) 小节 × 3 音 = 18
  const auto& entries = player.playback_entries();
  ST_CHECK(entries.size() == 18U);
  // 时间轴必须单调递增（反复回跳**不能**让时间倒流）
  for (std::size_t i = 1; i < entries.size(); ++i) {
    ST_CHECK(entries[i].start_seconds >= entries[i - 1].start_seconds);
  }
  // 同一个音符下标在序列里出现两次（这就是“重奏”）
  const auto repeats = std::count_if(
      entries.begin(), entries.end(),
      [](const jianpu::Player::PlaybackEntry& entry) { return entry.note_index == 3U; });
  ST_CHECK(repeats == 2);
}
