#include "score.hpp"

#include <algorithm>
#include <cmath>
#include <format>

#include "st/core/fs.hpp"
#include "st/core/json.hpp"

namespace jianpu {

namespace {

/// 唱名（1~7）→ 相对 do 的半音数。简谱的 `4` 是 fa（5 个半音），`7` 是 si（11 个）。
///
/// 这份表是**唱名法**的定义，不是可调参数：`1` 到 `2` 是全音、`3` 到 `4` 是半音，
/// 顺序错一位就整首走调，而那种错在单独听一个音时几乎听不出来。
constexpr int kSolfaSemitones[7] = {0, 2, 4, 5, 7, 9, 11};

/// 解析调号 `1=bB` / `1=C` / `1=F#`，返回 do 的音级（0~11）。
///
/// 为什么只认这一种写法：简谱的调号就是"1 等于什么音"，写全（`1=#C`）比写缩写更常见，
/// 而缩写（`bB` 里的 `b` 是降号）必须正确处理——把 `b` 当成音符名的一部分会得到
/// "调号无法识别"或更糟：静默回退成 C 大调（整首高/低一个半音，听起来"有点不对"）。
[[nodiscard]] auto parse_key_root(std::string_view keynote) -> int {
  const auto equals = keynote.find('=');
  std::string_view tail = equals == std::string_view::npos ? keynote : keynote.substr(equals + 1);
  while (!tail.empty() && tail.front() == ' ') tail.remove_prefix(1);
  while (!tail.empty() && tail.back() == ' ') tail.remove_suffix(1);
  if (tail.empty()) return 0;

  int accidental = 0;
  if (tail.front() == 'b' || tail.front() == 'B') {
    accidental = -1;
    tail.remove_prefix(1);
  } else if (tail.front() == '#') {
    accidental = 1;
    tail.remove_prefix(1);
  }
  if (tail.empty()) return 0;
  int base = 0;
  switch (tail.front()) {
    case 'C': base = 0; break;
    case 'D': base = 2; break;
    case 'E': base = 4; break;
    case 'F': base = 5; break;
    case 'G': base = 7; break;
    case 'A': base = 9; break;
    case 'B': base = 11; break;
    default: return 0;
  }
  return ((base + accidental) % 12 + 12) % 12;
}

[[nodiscard]] auto json_string(const st::Json& node, std::string_view key, std::string fallback)
    -> std::string {
  return node.value(key, std::move(fallback));
}

}  // namespace

auto Note::beats() const -> double {
  // 时值 = 1 / 2^减时线道数，附点再 ×1.5。延音线固定占一个四分音符。
  double value = 1.0 / static_cast<double>(1 << beams);
  if (dot) value *= 1.5;
  return value;
}

auto Score::from_json(std::string_view json) -> st::Result<Score> {
  const auto parsed = st::json_parse(json);
  if (!parsed) {
    return st::unexpected(st::ErrorCode::Parse, "曲谱 JSON 解析失败：" + parsed.error().message);
  }
  const st::Json& root = *parsed;
  if (!root.is_object()) {
    return st::unexpected(st::ErrorCode::Parse, "曲谱 JSON 顶层必须是对象");
  }

  Score score;
  score.meta_.title = json_string(root, "title", "未命名");
  score.meta_.subtitle = json_string(root, "subtitle", "");
  score.meta_.composer = json_string(root, "composer", "");
  score.meta_.arranger = json_string(root, "arranger", "");
  score.meta_.tag = json_string(root, "tag", "");
  score.meta_.source = json_string(root, "source", "");
  score.meta_.keynote = json_string(root, "keynote", "1=C");
  score.meta_.bpm = st::json_get_double(root, "bpm", 90.0);

  // 拍号：`[分子, 分母]`。缺省 4/4（但**不要**把 3/4 的曲子当 4/4——那会让每小节的
  // 拍数自证全红，反而是好事：它逼调用方显式给出）。
  if (const st::Json& signature = st::json_child(root, "timeSignature");
      signature.is_array() && signature.size() >= 2U) {
    score.meta_.beats_per_measure = static_cast<int>(signature[0].as_i64());
    score.meta_.beat_unit = static_cast<int>(signature[1].as_i64());
  }

  const st::Json& notes = st::json_child(root, "notes");
  if (!notes.is_array() || notes.empty()) {
    return st::unexpected(st::ErrorCode::Parse, "曲谱里没有音符（notes 缺失或为空）");
  }
  score.notes_.reserve(notes.size());
  for (const st::Json& node : notes.elements()) {
    Note note;
    const int digit = static_cast<int>(node.value("d", static_cast<std::int64_t>(-1)));
    if (digit < 0) {
      note.kind = Note::Kind::Dash;
    } else if (digit == 0) {
      note.kind = Note::Kind::Rest;
      note.digit = 0;
    } else {
      note.kind = Note::Kind::Number;
      note.digit = digit;
    }
    note.beams = static_cast<int>(node.value("beams", static_cast<std::int64_t>(0)));
    note.dot = node.value("dot", false);
    note.octave = static_cast<int>(node.value("octave", static_cast<std::int64_t>(0)));
    const st::Json& lyrics = st::json_child(node, "lyrics");
    if (lyrics.is_array() && lyrics.size() >= 2U) {
      note.lyric[0] = lyrics[0].as_string();
      note.lyric[1] = lyrics[1].as_string();
    }
    score.notes_.push_back(std::move(note));
  }

  const st::Json& measures = st::json_child(root, "measures");
  if (measures.is_array()) {
    score.measures_.reserve(measures.size());
    for (const st::Json& node : measures.elements()) {
      Measure measure;
      measure.first = static_cast<std::size_t>(node.value("first_note", static_cast<std::int64_t>(0)));
      measure.count = static_cast<std::size_t>(node.value("count", static_cast<std::int64_t>(0)));
      measure.beats = node.value("beats", 0.0);
      measure.system = static_cast<int>(node.value("system", static_cast<std::int64_t>(0)));
    // 反复记号（可选）：`repeat_from` = 本小节有 `|:`；`repeat_to` = 本小节有 `:|`。
    // 缺省 -1（没有记号）——大多数小节都没有，所以不能当必填字段。
    measure.repeat_from = static_cast<int>(node.value("repeat_from", static_cast<std::int64_t>(-1)));
    measure.repeat_to = static_cast<int>(node.value("repeat_to", static_cast<std::int64_t>(-1)));
    measure.first_ending_end =
        static_cast<int>(node.value("first_ending_end", static_cast<std::int64_t>(-1)));
    measure.first_ending_from =
        static_cast<int>(node.value("first_ending_from", static_cast<std::int64_t>(-1)));
    measure.ending_number =
        static_cast<int>(node.value("ending_number", static_cast<std::int64_t>(0)));
      if (measure.first + measure.count <= score.notes_.size()) {
        score.measures_.push_back(measure);
      }
    }
  }
  // 连音弧（可选字段）。缺失就是“这份谱没有连音线”，不当错误——
  // 它是谱面的**记号层**，没有它谱子照样能读、能播。
  if (const st::Json& slurs = st::json_child(root, "slurs"); slurs.is_array()) {
    for (const st::Json& node : slurs.elements()) {
      Slur slur;
      slur.from = static_cast<std::size_t>(node.value("from", static_cast<std::int64_t>(-1)));
      slur.to = static_cast<std::size_t>(node.value("to", static_cast<std::int64_t>(-1)));
      if (slur.to > slur.from && slur.to < score.notes_.size()) {
        score.slurs_.push_back(slur);
      }
    }
  }

  if (score.measures_.empty()) {
    // 没有小节信息时退化成"整首一节"——渲染仍然可用（只是没有小节线），
    // 而不是拒绝载入（那样用户手上什么都看不到）。
    score.measures_.push_back(Measure{0, score.notes_.size(), score.total_beats()});
  }

  score.start_beats_.reserve(score.notes_.size());
  double cursor = 0.0;
  for (const auto& note : score.notes_) {
    score.start_beats_.push_back(cursor);
    cursor += note.beats();
  }
  return score;
}

auto Score::load(const std::string& path) -> st::Result<Score> {
  const auto text = st::fs::read_text(path);
  if (!text) return st::forward_error(text.error());
  return from_json(*text);
}

auto Score::total_beats() const -> double {
  double total = 0.0;
  for (const auto& note : notes_) total += note.beats();
  return total;
}

auto Score::total_seconds() const -> double {
  const double bpm = meta_.bpm > 1.0 ? meta_.bpm : 90.0;
  return total_beats() * 60.0 / bpm;
}

auto Score::start_seconds(std::size_t index) const -> double {
  if (index >= start_beats_.size()) return total_seconds();
  const double bpm = meta_.bpm > 1.0 ? meta_.bpm : 90.0;
  return start_beats_[index] * 60.0 / bpm;
}

auto Score::duration_seconds(std::size_t index) const -> double {
  if (index >= notes_.size()) return 0.0;
  const double bpm = meta_.bpm > 1.0 ? meta_.bpm : 90.0;
  return notes_[index].beats() * 60.0 / bpm;
}

auto Score::sounding_seconds(std::size_t index) const -> double {
  if (index >= notes_.size() || !notes_[index].sounding()) return 0.0;
  // 自己的时值 + 紧跟其后的**全部**延音线。
  //
  // 为何是“紧跟”：简谱的延音线只能续上一个音，一旦出现别的音（或休止符）
  // 就断开了。遇到休止符要停：`1 - 0` 那个 `-` 属于 `1`（响两拍），`0` 再静一拍。
  double beats = notes_[index].beats();
  for (std::size_t i = index + 1U; i < notes_.size(); ++i) {
    if (notes_[i].kind != Note::Kind::Dash) break;
    beats += notes_[i].beats();
  }
  const double bpm = meta_.bpm > 1.0 ? meta_.bpm : 90.0;
  return beats * 60.0 / bpm;
}

auto Score::index_at(double seconds) const -> std::size_t {
  if (notes_.empty()) return 0U;
  const double bpm = meta_.bpm > 1.0 ? meta_.bpm : 90.0;
  const double beat = seconds * bpm / 60.0;
  if (beat <= 0.0) return 0U;
  // 二分：找最后一个 start_beat <= beat 的音符。
  auto it = std::upper_bound(start_beats_.begin(), start_beats_.end(), beat);
  if (it == start_beats_.begin()) return 0U;
  return static_cast<std::size_t>(std::distance(start_beats_.begin(), it) - 1);
}

auto Score::measure_at(double seconds) const -> std::size_t {
  const std::size_t index = index_at(seconds);
  for (std::size_t i = 0; i < measures_.size(); ++i) {
    if (index >= measures_[i].first && index < measures_[i].first + measures_[i].count) return i;
  }
  return measures_.empty() ? 0U : measures_.size() - 1;
}

auto Score::key_root() const -> int { return parse_key_root(meta_.keynote); }

auto Score::midi_at(std::size_t index, int transpose) const -> int {
  if (index >= notes_.size()) return -1;
  const Note& note = notes_[index];
  if (!note.sounding()) return -1;
  const int degree = std::clamp(note.digit, 1, 7) - 1;
  // do 落在中央 C 所在的八度（MIDI 60）；`octave` 每 +1 就高低八度。
  // 为什么以 C4(60) 为基准而不是 A4(69)：简谱的"1"是主音，把主音放在中央 C
  // 附近，谱面中间的音就落在人耳最舒服的区间；用 A4 会让大量音低到 48 以下
  // （陶笛/埙这类乐器的低音区会很闷）。
  const int base = 60 + note.octave * 12;
  return base + kSolfaSemitones[degree] + (key_root() - 0) + transpose;
}

auto Score::lines(int measures_per_line) const -> std::vector<Line> {
  std::vector<Line> result;
  if (measures_.empty()) return result;

  // 1) 显式覆盖：按每行 N 小节切（界面上让用户自定密度时用）。
  if (measures_per_line > 0) {
    double beat_cursor = 0.0;
    for (std::size_t i = 0; i < measures_.size(); i += static_cast<std::size_t>(measures_per_line)) {
      Line line;
      line.first_measure = i;
      line.measure_count =
          std::min(static_cast<std::size_t>(measures_per_line), measures_.size() - i);
      line.start_beat = beat_cursor;
      result.push_back(line);
      for (std::size_t m = i; m < i + line.measure_count; ++m) {
        for (std::size_t n = measures_[m].first; n < measures_[m].first + measures_[m].count; ++n) {
          if (n < notes_.size()) beat_cursor += notes_[n].beats();
        }
      }
    }
    return result;
  }

  // 2) 默认：按**原谱的行号**切。
  //
  // 为什么不按“每 N 小节”：原谱的分行是制谱者按乐句划的，机械切分会把乐句
  // 从中间劈开、歌词跟着错位（实测：一个英语单词被拆到两行，读起来是乱码）。
  std::size_t line_start = 0;
  int line_system = measures_.front().system;
  for (std::size_t i = 0; i < measures_.size(); ++i) {
    const bool last = i + 1U == measures_.size();
    const bool system_changes = !last && measures_[i + 1U].system != line_system;
    if (system_changes || last) {
      Line line;
      line.first_measure = line_start;
      line.measure_count = i + 1U - line_start;
      // 本行第一个音的起始拍（不是行首累计值——那时已经加完了）。
      line.start_beat = 0.0;
      for (std::size_t m = line_start; m < line_start + line.measure_count; ++m) {
        if (m < measures_.size() && measures_[m].first < start_beats_.size()) {
          line.start_beat = start_beats_[measures_[m].first];
          break;
        }
      }
      result.push_back(line);
      line_start = i + 1U;
      if (!last) line_system = measures_[i + 1U].system;
    }
  }
  return result;
}

auto Score::repeat_spans() const -> std::vector<RepeatSpan> {
  std::vector<RepeatSpan> spans;
  // 用栈配对：反复段可以嵌套。虽然简谱里嵌套罕见，但“不处理嵌套”会让
  // 数据里一旦出现嵌套就静默算错（而不是报错或算不全）。
  std::vector<std::size_t> open_stack;
  for (std::size_t i = 0; i < measures_.size(); ++i) {
    const auto& measure = measures_[i];
    if (measure.repeat_from >= 0) open_stack.push_back(i);
    if (measure.repeat_to >= 0) {
      std::size_t begin = static_cast<std::size_t>(measure.repeat_to);
      if (!open_stack.empty()) {
        begin = open_stack.back();
        open_stack.pop_back();
      }
      if (begin <= i) {
        RepeatSpan span;
        span.from_measure = begin;
        span.to_measure = i;
        span.times = 2;
        // `1.` 结尾：端点在段内任意小节上（起止可能标在不同小节）。
        //
        // 两个字段**分开取**：只按 `first_ending_end` 筛会把 `first_ending_from`
        // 落空（它们通常不在同一小节：`1.` 括号的首尾就是两个位置）。
        for (std::size_t k = begin; k <= i; ++k) {
          if (measures_[k].first_ending_end >= 0) {
            span.first_ending_end = measures_[k].first_ending_end;
          }
          if (measures_[k].first_ending_from >= 0) {
            span.first_ending_from = measures_[k].first_ending_from;
          }
        }
        // 保底：只给了末尾时，把起点当作“末尾前一节”（单小节 `1.` 结尾）。
        if (span.first_ending_end >= 0 && span.first_ending_from < 0) {
          span.first_ending_from = span.first_ending_end;
        }
        spans.push_back(span);
      }
    }
  }
  return spans;
}

auto Score::performance_measure_order() const -> std::vector<std::size_t> {
  std::vector<std::size_t> order;
  order.reserve(measures_.size());
  const auto spans = repeat_spans();

  // 用“当前下标 + 已奏次数”推进，而不是按 span 拼接区间。
  //
  // 为何拼接法不行：一段反复往往只覆盖部分小节，其间还夹着普通小节要各走一遍；
  // 拼接要把谱面切成若干段分别算，区间一重叠就出错。
  // 单指针推进只有一条路径，嵌套/不嵌套都不会算错。
  std::vector<int> played(measures_.size(), 0);
  const auto span_ending_at = [&spans](std::size_t index) -> const RepeatSpan* {
    for (const auto& span : spans) {
      if (span.to_measure == index) return &span;
    }
    return nullptr;
  };
  // 带 `1.` 结尾的段，**决策点在 `1.` 末尾**而不是段尾。
  //
  // 早先把判断只放在段尾（`to_measure`）上，带 `1.` 时就把 `1.` 也重奏了：
  // 流程变成 m1,m2,m3,m4 → m5(段尾) 回跳 → m1,m2,m3,m4 → m5，
  // 于是 `1.` 结尾被奏了两遍（测试当场变红：count_of(3) 期望 1 实得 2）。
  const auto span_first_ending_at = [&spans](std::size_t index) -> const RepeatSpan* {
    for (const auto& span : spans) {
      if (span.first_ending_end >= 0 &&
          static_cast<std::size_t>(span.first_ending_end) == index) {
        return &span;
      }
    }
    return nullptr;
  };

  std::size_t index = 0;
  std::size_t guard = 0;
  // 每段已完成的遍数（键入 = 段首小节）；与 `played` 分开算：
  //
  // `played[from]` 数的是“段首小节被奏了几次”，而回到段首后就又多算一次，
  // 于是“是否还有下一遍”这个判断永远为真——第一遍奏完回跳、第二遍**又**回跳，
  // 结果 `1.` 结尾被奏两遍（测试当场变红）。
  // 必须显式数“已完整走过几遍”，而不是从任何单点的小节计数反推。
  std::vector<int> passes_done(measures_.size(), 0);
  // 下一遍要跳过的区间（用于 `1.` 结尾：重奏时整段跳过）。
  // 用两个标量而不是区间列表：简谱里同时有效的跳过区间最多一个
  // （`1.`/`2.` 只有两段，且不会嵌套到需要多层跳过）。
  std::size_t skip_from{static_cast<std::size_t>(-1)};
  std::size_t skip_to{static_cast<std::size_t>(-1)};
  // 防死循环：正常展开的长度不会超过“小节数 × 最大遍数”，给个宽余上界。
  const std::size_t limit = measures_.size() * 8U + 64U;
  while (index < measures_.size() && guard++ < limit) {
    // 进入 `1.` 结尾区时整段跳过（只在“重奏那一遍”生效，见 `skip_from`）。
    if (skip_from != static_cast<std::size_t>(-1) && index == skip_from && skip_to > skip_from) {
      index = skip_to;
      skip_from = static_cast<std::size_t>(-1);
      skip_to = static_cast<std::size_t>(-1);
      if (index >= measures_.size()) break;
    }
    order.push_back(index);
    ++played[index];

    // 情形 A：刚到第一结尾（`1.`）的末尾——这一遍到了该决定去向的位置。
    if (const auto* span = span_first_ending_at(index); span != nullptr) {
      ++passes_done[span->from_measure];
      if (passes_done[span->from_measure] < span->times) {
        // 还有剩余遍数：回到段首，**但下一遍要跳过整个 `1.`**。
        //
        // 跳过量靠 `skip_until` 记：回到段首后一直往前走，走到 `1.` 开头时
        // 直接跳到 `1.` 末尾的下一个位置。
        // 不处理这件事就会把 `1.` 结尾重奏一遍（这正是测试红的那两条）。
        if (span->first_ending_from >= 0) {
          skip_from = static_cast<std::size_t>(span->first_ending_from);
          skip_to = static_cast<std::size_t>(span->first_ending_end) + 1U;
        }
        index = span->from_measure;
        continue;
      }
      // 最后一遍：跳过整个 `1.`，进入 `2.`（即 `1.` 末尾的下一小节）。
      const std::size_t next = static_cast<std::size_t>(span->first_ending_end) + 1U;
      if (next >= measures_.size()) break;
      index = next;
      continue;
    }

    // 情形 B：无 `1.` 结尾的普通反复（决策点在段尾）
    if (const auto* ending = span_ending_at(index);
        ending != nullptr && ending->first_ending_end < 0) {
      ++passes_done[ending->from_measure];
      if (passes_done[ending->from_measure] < ending->times) {
        index = ending->from_measure;  // 还有剩余遍数：回到段首
        continue;
      }
    }
    ++index;
  }
  // 防御：数据异常导致中途退出时补齐剩余小节（宁可多奏也不丢音）。
  while (index < measures_.size()) order.push_back(index++);
  return order;
}

auto Score::validate_issue_count() const -> std::size_t {
  std::size_t reported = 0;
  for (std::size_t i = 0; i < measures_.size(); ++i) {
    const auto& measure = measures_[i];
    if (measure.count == 0) continue;
    double beats = 0.0;
    for (std::size_t n = measure.first; n < measure.first + measure.count && n < notes_.size(); ++n) {
      beats += notes_[n].beats();
    }
    if (std::abs(beats - static_cast<double>(meta_.beats_per_measure)) > 0.01) {
      ++reported;
    }
  }
  return reported;
}

auto Score::validate() const -> std::string {
  if (notes_.empty()) return "曲谱为空";
  if (meta_.beats_per_measure <= 0) return "拍号分子非法";

  std::string problems;
  int reported = 0;
  for (std::size_t i = 0; i < measures_.size(); ++i) {
    const auto& measure = measures_[i];
    // 空小节 = 原谱的“整小节占位”（间奏/N 小节反复标注处的空格）。
    //
    // 它不是错，不能按“0 拍 ≠ 拍号分子”报。
    // 实测代价：本曲有 7 个这种小节，旧判据会把它们全部当错误报出来——
    // 于是状态栏出现“143 处拍数待校”这种吓人的数字，而实际上
    // 真正的数据问题只有 4 处。误报会把真问题淹掉。
    if (measure.count == 0) continue;

    double beats = 0.0;
    for (std::size_t n = measure.first; n < measure.first + measure.count && n < notes_.size(); ++n) {
      beats += notes_[n].beats();
    }
    if (std::abs(beats - static_cast<double>(meta_.beats_per_measure)) > 0.01) {
      ++reported;
      // 只详细列前几处：完整清单一长串既没人读，也会把状态栏撑满。
      if (reported <= 4) {
        if (!problems.empty()) problems.append("；");
        problems.append(std::format("第 {} 小节 {} 拍（应为 {}）", i + 1, beats,
                                    meta_.beats_per_measure));
      }
    }
  }
  if (reported > 4) problems.append(std::format("…等 {} 处", reported));
  return problems;
}

}  // namespace jianpu
