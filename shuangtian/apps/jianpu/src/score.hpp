#pragma once

/// 曲谱模型（`jianpu::Score`）：音符序列 → 可分页排版的**谱行** → 可播放的时间轴。
///
/// ## 三层各管什么
///
/// | 层 | 职责 | 谁用 |
/// |---|---|---|
/// | `Score` | 从 JSON 读出音符/小节/歌词（**数据**） | 载入 |
/// | `Layout` | 把音符切成谱行、算每个音符在行内的格位（**几何**） | 渲染器 |
/// | `Timeline` | 把音符变成绝对时间（秒）（**时间**） | 播放引擎、音频合成 |
///
/// 为什么要把几何与时间分开：**它们是两套坐标**。同一个音符在谱面上的 x 与它在
/// 播放时的秒数没有线性关系（减时线多一道就窄一半，但时值差一倍；附点更不是）。
/// 把它们混在一个结构里，早晚会出现"高亮画在别的音符上"——那正是本应用最核心的
/// 观感，也是最容易错的地方。
///
/// ## 简谱的时值表达（本模型的口径）
///
/// | 记号 | 含义 | 相对象征时值 |
/// |---|---|---|
/// | 数字（无下划线） | 四分音符 | 1.0 |
/// | 一道下划线 | 八分 | 0.5 |
/// | 两道下划线 | 十六分 | 0.25 |
/// | 右侧附点 | 增时一半 | ×1.5 |
/// | `-`（延音线） | 延长一个四分音符 | 1.0 |
///
/// **延音线是独立的"音符"**：它占时间、不发音，也不画数字。把它单独建模（而不是
/// 折进前一个音的 duration）是因为简谱里它**看得见**——渲染器要画那条横线，
/// 播放时要让它不发声但推进时间。
///
/// ## 音高
///
/// 简谱 `1`~`7` = 唱名 do~si。调号 `1=bB` 表示 `1` 对应 **降 B**，
/// 加上八度点（上方=高八度、下方=低八度）得到绝对音高（MIDI 编号）。
/// 本模型只认"调号 + 唱名 + 八度"，不认固定音名——那是记谱法的差异，不该混进来。

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "st/core/error.hpp"

namespace jianpu {

/// 一个音符（或延音线/休止）。
struct Note {
  enum class Kind : std::uint8_t {
    Number,  ///< 有数字：1~7
    Dash,    ///< 延音线 `-`
    Rest,    ///< 休止符 `0`
  };

  Kind kind{Kind::Number};
  /// 数字（`kind == Number` 时有效，1~7）。
  int digit{0};
  /// 减时线道数（0 = 四分音符；1 = 八分；2 = 十六分）。
  int beams{0};
  /// 附点（增时一半）。
  bool dot{false};
  /// 八度：+1 上方一点、-1 下方一点、0 不加点。
  int octave{0};
  /// 歌词（两段：第一段/第二段；空串 = 这一段没有词）。
  std::string lyric[2];

  /// 时值（以四分音符为 1.0）。
  [[nodiscard]] auto beats() const -> double;
  /// 是否发声（延音线与休止都不发声）。
  [[nodiscard]] auto sounding() const -> bool {
    return kind == Kind::Number && digit != 0;
  }
};

/// 小节（音符下标区间）。
struct Measure {
  std::size_t first{0};
  std::size_t count{0};
  /// 拍数（自证用：载入时校验等于拍号分子）。
  double beats{0.0};
  /// 原谱的**排版行号**（systems 分组）。
  ///
  /// 为什么要保留它：原谱的分行是制谱者按乐句划的（一行一段落），
  /// 机械地"每 N 小节切一行"会把乐句从中间劈开，而且歌词会跟着错位。
  /// 只有数据来源没给行号时，才回退到按拍号自动切。
  int system{0};
  /// 反复段起点（`|:`）；`-1` = 本小节没有起记号。
  ///
  /// 为何挂在**小节**而不是单独一张表：反复段天然是“从第 i 小节末回到第 j 小节”
  /// 这么一句话，记号就长在小节边上。单独建表会让“记号位置”与“小节序号”
  /// 必须在两处同步（插入/删除小节时极易错位）。
  int repeat_from{-1};
  /// 反复段终点（`:|`）；`-1` = 本小节没有终记号。
  int repeat_to{-1};
  /// 第一结尾（`1.`）的**最后一小节**；`-1` = 本小节不是第一结尾末尾。
  ///
  /// 为何记“末尾”而不是“开头”：演奏决策点是“走到 `1.` 末尾了，
  /// 该回跳还是该跳过去”，回答这个问题用的是末尾。
  /// 开头可以由上一个 `first_ending_end` 推出，不需要存两份。
  int first_ending_end{-1};
  /// 第一结尾（`1.`）的**第一小节**；与 `first_ending_end` 配对使用。
  ///
  /// 为何两个都得存：光有末尾会在重奏那一遍**又把 `1.` 奏一遍**——
  /// 只有知道“从哪开始跳”，最后一遍才能整段跳过去。
  int first_ending_from{-1};
  /// 结尾括号的序号（`1.` → 1，`2.` → 2）；`0` = 本小节不在任何结尾里。
  ///
  /// 为何直接存序号而不靠位置反推：反推需要知道“整个反复段在哪”，
  /// 而画括号时手上只有单个小节——去猜会写出“比大小猜第几个”这种绕路代码，
  /// 而且反复段一多就猜错。序号是**数据的事实**，存下来就用。
  int ending_number{0};
};

/// 反复段（`|: … :|`）的**演奏语义**。
///
/// 为何演奏与排版分开：谱面上的反复记号只是两个符号，
/// 而“实际听到什么顺序”是另一件事（可能嵌套、可能配合反复次数）。
/// 把展开结果**算出来**而不是在播放器里边走边判：
/// 时间轴一旦能预先展开，就能算总时长、能画进度、能导出视频——
/// 边播边判则这三件事全部做不成。
struct RepeatSpan {
  /// 反复段的第一小节下标（含）。
  std::size_t from_measure{0};
  /// 反复段的最后一小节下标（含）。
  std::size_t to_measure{0};
  /// 总演奏次数（含第一遍）：2 = 奏两遍。
  int times{2};
  /// 第一结尾的结束小节（`1.` 括号末）；`-1` = 没有第一结尾。
  ///
  /// 为何必须单独建模：带 `1.` / `2.` 的反复不是“原样重奏一遍”。
  /// `1.` 只在最后一遍**跳过**，其余遍奏完 `1.` 回到 `from_measure`。
  /// 把它当普通重复会把结尾多奏一遍（旋律听起来“多唱了一句”）。
  int first_ending_end{-1};
  /// 第一结尾的起始小节（`1.` 括号首）。
  int first_ending_from{-1};
};

/// 反复段的结构记号（排版与演奏共用的一份）。
///
/// 为何不直接写在 `Measure` 上：`1.` / `2.` 括号是**区间**而不是单点，
/// 挂在单个小节上表达不了“从哪到哪”。
struct RepeatMark {
  /// `1.` 括号的起止小节（含）；`-1` = 无。`end` 为 `-1` 表示“到此段末”。
  std::size_t first_ending_from{static_cast<std::size_t>(-1)};
};

/// 元信息。
struct Meta {
  std::string title;
  std::string subtitle;
  std::string composer;
  std::string arranger;
  std::string tag;
  std::string source;
  /// 调号（如 `1=bB`）。
  std::string keynote{"1=C"};
  /// 拍号（分子/分母）。
  int beats_per_measure{4};
  int beat_unit{4};
  /// 建议速度（BPM，四分音符）。
  double bpm{90.0};
};

/// 整份曲谱（数据 + 排版 + 时间轴）。
class Score {
 public:
  /// 从 JSON 文本载入（格式见 `tools/extract_score.py` 的输出）。
  [[nodiscard]] static auto from_json(std::string_view json) -> st::Result<Score>;
  /// 从文件载入。
  [[nodiscard]] static auto load(const std::string& path) -> st::Result<Score>;

  [[nodiscard]] auto meta() const -> const Meta& { return meta_; }
  auto meta() -> Meta& { return meta_; }
  [[nodiscard]] auto notes() const -> const std::vector<Note>& { return notes_; }
  [[nodiscard]] auto measures() const -> const std::vector<Measure>& { return measures_; }
  [[nodiscard]] auto empty() const -> bool { return notes_.empty(); }
  [[nodiscard]] auto note_count() const -> std::size_t { return notes_.size(); }

  // ── 反复段（`|: … :|`） ──

  /// 由小节的 `repeat_from` / `repeat_to` 记号推出反复段。
  ///
  /// 匹配规则：从左到右扫描，遇到 `repeat_from` 记下起点，遇到 `repeat_to` 就配对。
  /// 段落不交叉（嵌套反复在简谱里罕见，遇到了也能降级为外向内依次奏——不会崩溃，
  /// 只是不展开成两遍×两遍）。
  [[nodiscard]] auto repeat_spans() const -> std::vector<RepeatSpan>;

  /// 演奏顺序（小节下标的展开序列）。
  ///
  /// 例：小节 0..9，第 4 小节的 `:|` 回到第 3 小节的 `|:`、反复两遍 →
  /// `0,1,2,3,4,3,4,5,6,7,8,9`。
  ///
  /// 没有反复记号时返回 `0,1,2,…` 原序（等价于“一遍”）。
  /// 播放与导出都吃这个序列，所以**听到的顺序就是谱面记号规定的顺序**。
  [[nodiscard]] auto performance_measure_order() const -> std::vector<std::size_t>;

  /// 全曲时长（拍）。
  [[nodiscard]] auto total_beats() const -> double;
  /// 全曲时长（秒，按 `bpm`）。
  [[nodiscard]] auto total_seconds() const -> double;

  // ── 时间轴（播放与音频合成共用） ──

  /// 第 `index` 个音符的起始秒数（它自己那一格的起点）。
  [[nodiscard]] auto start_seconds(std::size_t index) const -> double;
  /// 第 `index` 个音符的时值（秒）——**只算它自己那一格**。
  ///
  /// ⚠ 要“这个音该响多久”请用 `sounding_seconds()`：简谱里一个音可以带
  /// 若干延音线（`1 - -` = 响三拍），那些延音线是**独立音符**，不在本函数里。
  [[nodiscard]] auto duration_seconds(std::size_t index) const -> double;

  /// 第 `index` 个音符**实际该响多久**（秒）：把自己的时值 + 紧跟其后的
  /// 全部延音线折成一段。
  ///
  /// ## 为何必须有这个函数（而不是让调用方自己循环）
  ///
  /// 简谱的长音写成 `1 - -`：延音线在数据层是**独立音符**（渲染器要画那条横线），
  /// 但它不发音。于是“这个音响多久”与“它占几拍”是**两个数**：
  /// 前者要往后吞掉所有紧邻的延音线，后者只有它自己那一格。
  /// 把这两件事混在一起，必然把长音演成“响一拍然后静两拍”——
  /// 实测（2026-12-25，本曲 119 个延音线 ≈ 99 秒被提前掉断）。
  ///
  /// 不发声的音符（休止符/延音线自己）返回 0——调用方不必先判 `sounding()`。
  [[nodiscard]] auto sounding_seconds(std::size_t index) const -> double;
  /// 给定时刻落在哪个音符上（返回下标；找不到 = `notes().size()`）。
  ///
  /// 用二分查找：播放每帧都要问一次，线性扫在 300 个音符时也还好，
  /// 但"每个音符一行歌词"的谱子会很轻易到几千——那时就成了帧时间的一部分。
  [[nodiscard]] auto index_at(double seconds) const -> std::size_t;
  /// 给定时刻所在的小节下标。
  [[nodiscard]] auto measure_at(double seconds) const -> std::size_t;

  // ── 音高 ──

  /// 第 `index` 个音符的 MIDI 编号（不发声返回 -1）。
  ///
  /// `transpose` 是半音移调（界面上的"移调"控件）。
  [[nodiscard]] auto midi_at(std::size_t index, int transpose = 0) const -> int;
  /// 调号里 `1`（do）对应的音级（0=C, 1=C#, …, 10=Bb, 11=B）。
  [[nodiscard]] auto key_root() const -> int;

  // ── 排版（谱行） ──

  /// 一行谱最多容纳的小节数（受窗口宽度影响时由 `layout` 重算）。
  struct Line {
    std::size_t first_measure{0};
    std::size_t measure_count{0};
    /// 起始拍（相对全曲）——高亮滚动要用它把"这一行"映射回时间。
    double start_beat{0.0};
  };
  /// 按**原谱排版行**切行（数据里没有行号时回退到"每 N 小节一行"）。
  ///
  /// `measures_per_line` > 0 时**强制**按它切（界面上"每行小节数"的覆盖）。
  [[nodiscard]] auto lines(int measures_per_line = 0) const -> std::vector<Line>;

  /// 校验（拍数自证）：返回空串表示通过，否则是给人看的说明。
  ///
  /// 为什么要有它：谱面数据来自第三方页面，**拍数对不上是常态**。把它沉默地
  /// 按"看起来对"渲染出来，用户会在唱到那一句时才发现问题，而那时已经很难归因。
  [[nodiscard]] auto validate() const -> std::string;
  /// 拍数待校的**处数**（与 `validate()` 同口径，不含提示文字）。
  ///
  /// 界面要显示"N 处拍数待校"——以前误把 `validate()` 的**字符串长度**当数量，
  /// 状态栏于是出现「35 处」这种数字（实际只有 1 处）。数量与文案分开两个口。
  [[nodiscard]] auto validate_issue_count() const -> std::size_t;

  // ── 连音弧（圆滑线） ──

  /// 一条圆滑线：跨 `[from, to]` 这几个音（两端含）。
  struct Slur {
    std::size_t from{0};
    std::size_t to{0};
    /// 该弧是否跨行（跨行的弧不画——谱面换行处断开，与纸谱一致）。
    [[nodiscard]] auto empty() const noexcept -> bool { return to <= from; }
  };
  [[nodiscard]] auto slurs() const -> const std::vector<Slur>& { return slurs_; }

 private:
  Meta meta_{};
  std::vector<Note> notes_{};
  std::vector<Measure> measures_{};
  /// 连音弧：音符下标区间（数据里可选；缺失时就是没有弧）。
  std::vector<Slur> slurs_{};
  /// 每个音符的起始拍（预计算：时间轴查询是每帧的）。
  std::vector<double> start_beats_{};
};

}  // namespace jianpu
