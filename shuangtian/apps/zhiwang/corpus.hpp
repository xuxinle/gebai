#pragma once

/// 织网 · **四层语料**（`char → word → phrase → sentence`）。
///
/// ## 为什么要有这一层，而不是把语料硬编码进 `tasks.hpp`
///
/// `tasks.hpp` 里的任务（时序异或 / 同号异号）是为"环到底在干什么"设计的**合成任务**：
/// 正则、可复现、判据干净。而"字 → 词 → 短语 → 句"是**真实语料**上的任务，
/// 它的价值在于**规模与噪声**（同一个字在不同句子里极性相反、长句稀释信号）——
/// 那是合成任务给不了的。两者定位不同，所以语料单独一层，不污染合成任务。
///
/// ## 四种粒度怎么落到一个标量图上
///
/// 织网的节点是**一个标量**，没有"多输入通道"这回事（多进多出靠边上的曲线与时间维）。
/// 于是四种粒度只能表达成**层**：一条句子在前向里依次经过
///
/// ```
/// 字层（一个字一个位置） → 词层（词表下标） → 短语层（成语下标） → 句层（读出极性）
/// ```
///
/// 每层在 `unroll` 的某一拍被喂入（见 `make_corpus_task` 的注释），层标签直接画在图上
/// （`ZhiwangView::draw_labels` 读 `Task::layer_titles`）——于是"字/词/短语/句"
/// 不是一句说明文字，而是**网络结构的四个横向车道**。
///
/// ## 数据来源（都可复现，见 `apps/zhiwang/corpus/README.md`）
///
/// | 粒度 | 来源 | 规模 |
/// |---|---|---|
/// | 字 | 语料自身的高频汉字 | 48 |
/// | 词 | `chinese-xinhua` 的 `ci.json` ∩ 语料 | 32 |
/// | 短语 | `chinese-xinhua` 的 `idiom.json` ∩ 语料 | 24 |
/// | 句 | `ChnSentiCorp_htl_all` 的酒店评论（平衡选取） | 160 |
///
/// 语料文件是**外部资源**（不进 exe）：它是"用户要反复改的东西"，与建木的场景脚本同类。
/// 找不到时退回 `tasks.hpp` 的合成任务，而不是启动失败——否则单文件分发就再也跑不起来。

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "st/core/fs.hpp"
#include "st/core/json.hpp"
#include "st/core/log.hpp"

#include "curved.hpp"
#include "tasks.hpp"

namespace zhiwang {

/// 一条句子：原文 + 极性目标（+0.85 正 / −0.85 负）。
struct CorpusSentence {
  std::string text{};
  float target{0.85f};
};

/// 四层语料。
struct Corpus {
  std::string title{};
  std::string source{};
  std::vector<std::string> chars{};     ///< 字表（单字，UTF-8 多字节）
  std::vector<std::string> words{};     ///< 词表（双字）
  std::vector<std::string> phrases{};   ///< 短语表（四字成语）
  std::vector<CorpusSentence> sentences{};
};

namespace corpus_detail {

/// UTF-8 按码点切分（`std::string` 按字节切会把汉字切碎）。
[[nodiscard]] inline auto utf8_chars(std::string_view text) -> std::vector<std::string> {
  std::vector<std::string> out;
  std::size_t index = 0;
  while (index < text.size()) {
    const auto lead = static_cast<unsigned char>(text[index]);
    std::size_t length = 1;
    if ((lead & 0xF0U) == 0xF0U) {
      length = 4;
    } else if ((lead & 0xE0U) == 0xE0U) {
      length = 3;
    } else if ((lead & 0xC0U) == 0xC0U) {
      length = 2;
    }
    if (index + length > text.size()) length = 1;
    out.emplace_back(text.substr(index, length));
    index += length;
  }
  return out;
}

/// 是否为汉字（只看首码点落在 CJK 统一区）。
[[nodiscard]] inline auto is_han(std::string_view piece) -> bool {
  if (piece.size() < 3) return false;
  const auto b0 = static_cast<unsigned char>(piece[0]);
  const auto b1 = static_cast<unsigned char>(piece[1]);
  if ((b0 & 0xF0U) != 0xE0U) return false;
  const int codepoint = ((b0 & 0x0FU) << 12) | ((b1 & 0x3FU) << 6) |
                        (static_cast<unsigned char>(piece[2]) & 0x3FU);
  return codepoint >= 0x4E00 && codepoint <= 0x9FFF;
}

[[nodiscard]] inline auto read_string_array(const st::Json& root, std::string_view key)
    -> std::vector<std::string> {
  std::vector<std::string> out;
  const st::Json& node = st::json_child(root, key);
  if (!node.is_array()) return out;
  for (const st::Json& item : node) {
    std::string value = st::json_as_string(item);
    if (!value.empty()) out.push_back(std::move(value));
  }
  return out;
}

}  // namespace corpus_detail

/// 从 JSON 文本解析四层语料。失败返回空 `Corpus`（`sentences` 为空即视为无效）。
[[nodiscard]] inline auto parse_corpus(std::string_view text) -> Corpus {
  Corpus corpus{};
  const auto parsed = st::json_parse(text);
  if (!parsed.has_value()) return corpus;
  const st::Json& root = *parsed;
  corpus.title = st::json_get_string(root, "title");
  corpus.source = st::json_get_string(root, "source");
  corpus.chars = corpus_detail::read_string_array(root, "chars");
  corpus.words = corpus_detail::read_string_array(root, "words");
  corpus.phrases = corpus_detail::read_string_array(root, "phrases");

  const st::Json& rows = st::json_child(root, "sentences");
  if (rows.is_array()) {
    for (const st::Json& row : rows) {
      CorpusSentence sentence{};
      sentence.text = st::json_get_string(row, "text");
      sentence.target = static_cast<float>(st::json_get_double(row, "target", 0.85));
      if (sentence.text.empty()) continue;
      corpus.sentences.push_back(std::move(sentence));
    }
  }
  return corpus;
}

/// 在**几个候选目录**里找语料文件。
///
/// 候选顺序与建木的场景目录同一套约定（见 `apps/jianmu/main.cpp` 的注释）：
/// 源码树里是 `apps/zhiwang/corpus/`，单文件分发时是 exe 同目录的 `corpus/`。
[[nodiscard]] inline auto load_corpus() -> Corpus {
  for (const char* candidate : {"apps/zhiwang/corpus/zhiwang-4level.json", "corpus/zhiwang-4level.json"}) {
    if (!st::fs::exists(candidate)) continue;
    const auto text = st::fs::read_text(candidate);
    if (!text.has_value()) continue;
    Corpus corpus = parse_corpus(*text);
    if (corpus.sentences.empty()) continue;
    st::log::out("织网：语料 {}（字 {} / 词 {} / 短语 {} / 句 {}）\n", candidate,
                 static_cast<int>(corpus.chars.size()), static_cast<int>(corpus.words.size()),
                 static_cast<int>(corpus.phrases.size()),
                 static_cast<int>(corpus.sentences.size()));
    return corpus;
  }
  return Corpus{};
}

/// 把一条 UTF-8 字符串编码成某个词表里的下标（找不到返回 −1）。
[[nodiscard]] inline auto index_in(const std::vector<std::string>& table, std::string_view piece)
    -> int {
  for (std::size_t index = 0; index < table.size(); ++index) {
    if (table[index] == piece) return static_cast<int>(index);
  }
  return -1;
}

/// 一个符号（字/词/短语）的编码位数。
///
/// ## 为何必须多通道二进制，而不是“归一化下标到一个通道”
///
/// 这是本轮实验里最贵的一个量：第一版把 48 个字归一化到 `[-1, 1]` 的单通道上，
/// 相邻两个字只差 `2/47 = 0.043`，而一条 9 个控制点的曲线在 `[-1,1]` 上的
/// 控制点间距是 `2/8 = 0.25`——**6 个字共用同一段线性函数**，它们对网络的
/// 贡献被强制相同。
///
/// 实测后果：演化搜索 1000 步，loss 从 2.596 降到 0.685、准确率卡在 **53.1%**
/// （随机水平）。那不是“算法不行”，是**输入层根本没把字区分开**——
/// 要区分 48 个值需要至少 48 个有效控制点，而曲线控制点上限是 21。
///
/// 二进制位通道就绕开了这个死结：每个通道只承载两极值，曲线在 ±0.8
/// 处各给一个控制点就够区分，**9 个控制点绰绰有余**；6 位可编码 64 个符号。
inline constexpr int kSymbolBits = 6;

/// 一拍的输入：通道 0 = 层水位，通道 1..6 = 符号下标的二进制位。
///
/// 为何层水位与位分开两个通道群：三张表大小不同（48/32/9），但**位模式可能撞车**
/// （字表第 5 个与词表第 5 个位完全相同）。字节码本身不区分语义，
/// 全靠层水位这一个通道告诉网络“这一拍是哪一级粒度”。
[[nodiscard]] inline auto encode_symbol(int index, float level) -> std::vector<float> {
  std::vector<float> row(static_cast<std::size_t>(kSymbolBits) + 1, -0.8f);
  row[0] = level;
  for (int bit = 0; bit < kSymbolBits; ++bit) {
    const bool set = index >= 0 && ((index >> bit) & 1) != 0;
    row[static_cast<std::size_t>(bit) + 1] = set ? 0.8f : -0.8f;
  }
  return row;
}

/// 把词表下标映射到 `[-1, 1]`（节点的输入是标量，只能靠量级与符号承载信息）。
[[nodiscard]] inline auto encode_index(int index, int table_size) -> float {
  if (index < 0 || table_size <= 1) return 0.0f;
  return 2.0f * static_cast<float>(index) / static_cast<float>(table_size - 1) - 1.0f;
}

/// 四层任务：**一条句子的前向 = 字 → 词 → 短语 → 句 的粒度上升**。
///
/// ## 每一步喂什么（这是"四层"的全部实现）
///
/// 一条句子的前向序列按**粒度块**铺开：
///
/// | 拍的区间 | 层 | 编码 | 层水位 |
/// |---|---|---|---|
/// | 前 1/3 | 字层 | 句中第 i 个汉字在字表的下标（6 位二进制） | +0.9 |
/// | 中 1/3 | 词层 | 句中第 i 个词在词表的下标 | +0.3 |
/// | 后 1/3 | 短语层 | 句中命中的成语下标（未命中给全 0） | −0.3 |
///
/// 读出步喂全 0（“此刻没有新输入，把已累积的状态读出来”）。目标 = 句子极性。
///
/// ## 为何三个粒度共用一套位通道仍然能分开
///
/// 位通道只编码"符号是表里第几个"，**不编码"这是哪张表"**——三张表的第 5 项
/// 位模式完全相同。区分粒度靠的是第一通道的**层水位**（三档固定值）。
/// 于是网络必须在某条边上做出「水位低 ⇒ 这是短语层，请走另一条路」这种判断，
/// 而判断正是弯曲曲线干的事（不在层里，在边上）。
[[nodiscard]] inline auto make_corpus_task(const Corpus& corpus, int max_steps = 32,
                                          std::string_view levels = "cwp") -> Task {
  Task task{};
  task.name = "corpus-4level";
  task.title = corpus.title.empty() ? "字 → 词 → 短语 → 句" : corpus.title;
  task.description =
      "真实语料上的四层任务：句子按 字 → 词 → 短语 三级粒度依次喂入，读出步输出极性。"
      "层标签就是粒度名";
  task.needs_recurrence = true;   // 跨粒度的累积必须靠环（同一个状态被反复更新）
  task.input_count = kSymbolBits + 1;   // [0] = 层水位，[1..6] = 符号下标位
  task.output_count = 1;

  // 用哪几级粒度（`c` 字 / `w` 词 / `p` 短语）——**对照实验的旋钮**。
  //
  // 为何必须有：四层结构的核心风险是**后一级的前向把前一级留给环的状态冲掉**
  //（全连接 + 同步更新，每拍所有节点都收本拍的输入）。只有能单独开一级，
  // 才能分清“这一级学不到”与“四级放在一起互相覆盖”。
  const bool use_char = levels.find('c') != std::string_view::npos;
  const bool use_word = levels.find('w') != std::string_view::npos;
  const bool use_phrase = levels.find('p') != std::string_view::npos;
  const int level_count = std::max(1, static_cast<int>(use_char) + static_cast<int>(use_word) +
                                          static_cast<int>(use_phrase));
  // 每级分到的拍数：总拍数留一拍给读出步。
  const int budget = std::max(max_steps - 1, 3);
  const int per_level = std::max(budget / level_count, 1);

  int widest = 0;
  for (const CorpusSentence& sentence : corpus.sentences) {
    const std::vector<std::string> pieces = corpus_detail::utf8_chars(sentence.text);
    // —— 字块 ——
    std::vector<int> char_feed;
    for (const std::string& piece : pieces) {
      if (!corpus_detail::is_han(piece)) continue;
      char_feed.push_back(index_in(corpus.chars, piece));
    }
    // —— 词块 ——（双字滑窗，命中词表才算）
    std::vector<int> word_feed;
    for (std::size_t position = 0; position + 2 <= pieces.size(); ++position) {
      const int index = index_in(corpus.words, pieces[position] + pieces[position + 1]);
      if (index >= 0) word_feed.push_back(index);
    }
    // —— 短语块 ——（四字滑窗，命中成语表才算）
    std::vector<int> phrase_feed;
    for (std::size_t position = 0; position + 4 <= pieces.size(); ++position) {
      std::string phrase;
      for (int offset = 0; offset < 4; ++offset) phrase += pieces[position + static_cast<std::size_t>(offset)];
      const int index = index_in(corpus.phrases, phrase);
      if (index >= 0) phrase_feed.push_back(index);
    }
    // 三级都至少给一拍：没有命中也给一个 −1（“这一级本句没有词/短语”），
    // 否则该层在网络里完全缺席，四层就退化成两层（而"短语层学没学到东西"
    // 正需要那一拍才看得出）。
    if (char_feed.empty()) char_feed.push_back(-1);
    if (word_feed.empty()) word_feed.push_back(-1);
    if (phrase_feed.empty()) phrase_feed.push_back(-1);
    // 三层各自按预算抽稀（长句保留首尾：情绪词常在句尾，"但是/不过"常在中间）
    const auto thin = [per_level](const std::vector<int>& source) {
      if (static_cast<int>(source.size()) <= per_level) return source;
      std::vector<int> out;
      const int count = static_cast<int>(source.size());
      for (int slot = 0; slot < per_level; ++slot) {
        // 用 `std::int64_t` 而不是 `long`：后者在 Windows 上是 32 位（仓规禁止用它当中转）。
        const auto spaced = static_cast<std::int64_t>(slot) * (count - 1) /
                            std::max(per_level - 1, 1);
        const int index = static_cast<int>(spaced);
        out.push_back(source[static_cast<std::size_t>(std::clamp(index, 0, count - 1))]);
      }
      return out;
    };

    Sequence sequence{};
    // 三层各自的**层水位**（区分粒度就靠这一个通道：位通道只编码"第几项"）。
    const auto push = [&sequence](const std::vector<int>& feed, float level) {
      for (const int index : feed) sequence.steps.push_back(encode_symbol(index, level));
    };
    if (use_char) push(thin(char_feed), 0.9f);
    if (use_word) push(thin(word_feed), 0.3f);
    if (use_phrase) push(thin(phrase_feed), -0.3f);
    sequence.steps.push_back(encode_symbol(-1, -0.9f));   // 读出步（全 −0.8，无新输入）
    sequence.targets = {sentence.target};
    widest = std::max(widest, static_cast<int>(sequence.steps.size()));
    task.sequences.push_back(std::move(sequence));
  }

  task.sequence_steps = widest;
  // 层标签跟着**开了哪几级**走：层标签是“这一级叫什么”，不是固定四个。
  // （对照实验时若仍画四个名字，图会在说谎。）
  task.layer_titles = {};
  if (use_char) task.layer_titles.push_back("字");
  if (use_word) task.layer_titles.push_back("词");
  if (use_phrase) task.layer_titles.push_back("短语");
  task.layer_titles.push_back("句");   // 输出层总是“句”
  return task;
}

}  // namespace zhiwang
