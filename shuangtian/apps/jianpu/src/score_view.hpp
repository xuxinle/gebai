#pragma once

/// 简谱视图（`jianpu::ScoreView`）：把 `Score` 自绘成简谱，支持**当前音高亮**与自动滚动。
///
/// ## 为什么它必须是自绘组件，而不是拿现成控件拼
///
/// 简谱的每个字都不是"一个文本块"：数字上方/下方可能有一或两个八度点、下方可能有
/// 1~2 道减时线、右侧可能有附点、下面还有两行歌词，且这些装饰的位置**由字形尺寸决定**。
/// 用 `Text` + 若干绝对定位的小圆点去拼，会得到：
///
/// - 每个音符 5~8 个元素 × 300 个音符 = 两千多个元素（布局与命中测试都变慢）；
/// - 八度点与减时线的位置要逐音符手算像素（而字号是可变的）；
/// - **高亮**无法作为一个整体移动，而那是本应用的核心观感。
///
/// 一个 `paint_content` 里画完，以上三条同时消失。
///
/// ## 两条契约（踩过就知道）
///
/// 1. `paint_content` 拿到的画布是**视口绝对坐标**：几何必须从 `bounds_.x/y` 起算
///    （`CONVENTIONS.md` §3.11）。
/// 2. 文本 `draw` 的 `origin` 是**行左上角**而不是基线（基线偏移由字形内部处理）。
///    按基线传会让文字整体上移约 0.8em，而"看起来只是字偏高"极难归因。
///
/// ## 一套坐标：布局算、绘制只读
///
/// `layout_if_needed()` 把每个音符的**中心 x / 格宽 / 所在行**算进成员
/// （`note_centers_` / `note_slots_` / `placed_`），而 `paint_content`、`note_center()`、
/// `hit_test_note()`、`follow_cursor()` **全部只读它们**。
///
/// 这条纪律是本组件最重要的一条：早先的写法是布局算一遍、绘制里用 `x += slot` 再算一遍，
/// 两套算术看着一样，但只要改一处（加一个小节线间距、减一个 pad）就会分叉，
/// 症状是**高亮框画在相邻音符上**——而属性面与树结构全都正常。

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

#include "score.hpp"
#include "st/ui/core/element.hpp"

namespace jianpu {

/// 谱面外观参数（运行期可改）。
///
/// ## 为什么除字号外全部用**比例**而不是像素
///
/// 简谱的每一件附属符号（八度点、减时线、附点、连音弧）的位置都由**字形高**决定：
/// 八度点恰好在数字上方一个字身处、减时线紧贴数字下缘。写死像素的后果是
/// “字号调大一点，线就压在字上”——而那是**唯一**会随 DPI 或字号变化的部分。
///
/// 本结构里的比例均已对照真谱实测（口径：数字字符高 = 1em，真谱 19px）：
///
/// | 量 | 真谱实测 |
/// |---|---|
/// | 系统间距（行高） | 6.6 × 墨迹高 = 4.85 em(字号) |
/// | 歌词首行基线 − 数字基线 | 3.72 em |
/// | 两行歌词间距 | 1.74 em |
/// | 减时线粗细 | 0.21 em |
struct ScoreStyle {
  /// 数字字号（= 1em，其余比例均乘它）。
  ///
  /// ⚠ **这个值直接决定“一行装得下几小节”**，而格宽被压到放不下数字时，
  /// 相邻数字就会粘连（实测 22px 时八分音间隙只剩 3px，"5 2" 读成 "52"）。
  ///
  /// 定标依据：参考原谱 2356px 宽、数字墨迹高 19px →
  /// 换算到 1280px 逻辑宽，墨迹高 ≈ 10.3px、字号 ≈ **14px**。
  /// 所以默认取 16px 略大一点（可读性优先），而不是凭感觉取 22。
  float note_font{16.0f};
  /// 歌词字号。
  ///
  /// 定标依据（原谱逐像素实测）：歌词墨迹高 / 数字墨迹高 = **0.89**
  /// （原谱歌词 17px、数字 19px——两者几乎同高）。
  ///
  /// 旧值 10.5px 对应比例只有 0.65，歌词明显偏小。按 0.89 反推：16 × 0.89 ≈ 14。
  float lyric_font{14.0f};
  float meta_font{10.0f};   ///< 调号/拍号字号
  /// 行高（一个谱行占的高度，含歌词区）。真谱 = 7.0em。
  float line_height_em{4.85f};  // 真谱 6.6 × 墨迹高比 0.73
  float padding{24.0f};  ///< 页边距
  /// 谱行最大宽度（0 = 用控件宽度）。
  float max_line_width{0.0f};
  /// 标题字号（相对 `note_font` 的倍数）。真谱标题高 ≈ 2.4em。
  float title_scale{1.95f};
};

class ScoreView : public st::ui::Element {
 public:
  ScoreView();

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "ScoreView"; }
  [[nodiscard]] auto role() const noexcept -> st::ui::Role override { return st::ui::Role::Panel; }

  // ── 数据 ──

  void set_score(Score score);
  [[nodiscard]] auto score() const -> const Score& { return score_; }
  [[nodiscard]] auto score() -> Score& { return score_; }

  // ── 高亮与滚动 ──

  /// 当前播放位置（音符下标；`>= note_count()` = 无高亮）。
  void set_current(std::size_t index);
  [[nodiscard]] auto current() const noexcept -> std::size_t { return current_; }
  /// 当前音不在可视区时滚动让它可见（每帧调用一次即可）。
  void follow_cursor();
  void set_scroll(float offset);
  [[nodiscard]] auto scroll() const noexcept -> float { return scroll_; }
  [[nodiscard]] auto content_height() const -> float { return content_height_; }
  /// 给定可用宽度时，内容需要多高（**纯计算**，不改动滚动/命中状态）。
  ///
  /// 供 `measure` 用：`ScrollView` 给子元素传 `max_height = kUnbounded`，
  /// 所以子元素只能自己算内容高报上去。
  [[nodiscard]] auto content_height_for_width(float width) -> float;
  [[nodiscard]] auto max_scroll() const -> float;
  void scroll_to_note(std::size_t index);
  /// 第 `index` 个音符**数字中心**的视口坐标（越界返回 false）。
  [[nodiscard]] auto note_center(std::size_t index, st::math::Point& out) const -> bool;
  /// 视口点 → 音符下标（点不中返回 `note_count()`）。
  [[nodiscard]] auto hit_test_note(float x, float y) const -> std::size_t;
  void set_on_note_clicked(std::function<void(std::size_t)> callback) {
    on_note_clicked_ = std::move(callback);
  }

  // ── 子行模型（视图的骨架） ──

  /// 一个**子行种类**。
  ///
  /// ## 为什么要把行内结构显式建模（而不是一堆 em 偏移）
  ///
  /// 旧实现的病根：行高是一个常量 `line_height_em`，而行内要放的东西是**可变的**
  /// （这一行有没有连音弧？有没有低八度点？有没有第二段歌词？）。
  /// 内容多于常量，就溢出到行外——实测症状是**第二段歌词压住下一行的数字**。
  /// 调大常量只能治那一行，又把无词的行（间奏）撑出大片空白。
  ///
  /// 新模型：**行高 = Σ(实际启用的子行高度) + 子行间距**。
  /// 每一行自己决定一道子行要不要出现，于是“内容多高行就多高”。
  ///
  /// ## 为何用枚举 + 数据表，而不是每种子行一个类
  ///
  /// 子行只需要三样信息：**要不要出现（谓词）、多高（高度）、画什么（绘制）**。
  /// 用枚举 + 表能让“加一种记号”变成**加一行**——而不是在布局与绘制两处
  /// 各改一遍（那正是旧实现里歌词/弧/低音点三处逻辑各写一份的由来）。
  /// 表的顺序就是**自上而下的绘制顺序**，它也是一份最好的文档。
  enum class SubRowKind : std::uint8_t {
    Slur,    ///< 上方连线行：连音弧（跨音的圆滑线）
    Pitch,   ///< 音高行：数字 + 高八度点 + 附点（**永远启用**）
    Lower,   ///< 下方分音行：低八度点 + 减时线（它们的共同点是“画在数字下方”）
    Lyric0,  ///< 歌词行①（第一段词）
    Lyric1,  ///< 歌词行②（第二段词）
  };

  /// 一道子行在某个时序行里的**实际布局结果**。
  struct SubRowSlot {
    SubRowKind kind{SubRowKind::Pitch};
    /// 该子行的顶部 y（内容坐标）。
    float top{0.0f};
    /// 该子行的高度（0 = 本行未启用）。
    float height{0.0f};
    /// 数字基线 / 子行内基准线（按子行语义解释，供绘制用）。
    float baseline{0.0f};
  };

  /// 一个**时序行**的完整布局。
  struct RowLayout {
    /// 自上而下的子行（**只含启用的**，高度均为正）。
    std::vector<SubRowSlot> sub_rows{};
    /// 本行顶部 / 底部（内容坐标）。
    float top{0.0f};
    float bottom{0.0f};
    /// 本行第一个/最后一个音符下标（含）。
    std::size_t first_note{0};
    std::size_t last_note{0};
    /// 取某个子行的布局（未启用返回 nullptr）。
    [[nodiscard]] auto find(SubRowKind kind) const -> const SubRowSlot* {
      for (const auto& slot : sub_rows) {
        if (slot.kind == kind) return &slot;
      }
      return nullptr;
    }
  };
  /// 每个时序行的布局（诊断与绘制共用）。
  [[nodiscard]] auto row_layouts() const -> const std::vector<RowLayout>& {
    layout_if_needed();
    return rows_;
  }

  // ── 外观 ──

  void set_score_style(ScoreStyle style);
  [[nodiscard]] auto score_style() const -> const ScoreStyle& { return paint_style_; }
  /// 歌词段数：0 = 不显示，1 = 只第一段，2 = 两段都显示。
  void set_lyric_verses(int verses);
  [[nodiscard]] auto lyric_verses() const noexcept -> int { return lyric_verses_; }
  /// 每行小节数（0 = 按拍号自动：3/4 用 8、4/4 用 6）。
  void set_measures_per_line(int count);
  [[nodiscard]] auto measures_per_line() const noexcept -> int { return measures_per_line_; }
  /// 内容总宽（可能超过可视区：歌词需要宽度时谱面会变宽，横向可滚）。
  [[nodiscard]] auto content_width() const -> float {
    layout_if_needed();
    return layout_content_width_;
  }
  [[nodiscard]] auto max_scroll_x() const -> float;
  void set_scroll_x(float offset);
  [[nodiscard]] auto scroll_x() const noexcept -> float { return scroll_x_; }

  // ── Element 覆写 ──

  void apply_theme(const st::ui::Theme& theme) override;
  void measure(const st::ui::RenderContext& context, const st::ui::Constraints& constraints) override;
  void arrange(const st::ui::RenderContext& context, st::math::Rect rect) override;
  void paint_content(const st::ui::RenderContext& context, st::raster::Surface& canvas) const override;
  auto on_event(const st::ui::RenderContext& context, st::ui::Event& event) -> bool override;

  /// 布局结果（诊断/测试用）。
  struct PlacedNote {
    std::size_t index{0};
    st::math::Rect box{};  ///< 该音在内容坐标里的格位（y 为行顶）
    int line{0};
  };
  [[nodiscard]] auto placed_notes() const -> const std::vector<PlacedNote>& {
    layout_if_needed();
    return placed_;
  }
  /// 行数（诊断用）。
  [[nodiscard]] auto line_count() const -> std::size_t {
    layout_if_needed();
    return line_tops_.size();
  }

  /// 播放中由宿主设为 true：视图在绘制期声明“我还在动”，
  /// 让框架在下一帧继续驱动（高亮跟随就是个逐帧动画）。
  ///
  /// ⚠ **必须在用户动作那一刻（如点播放）就设上**，不能等到
  /// `on_time_advance` 里再设：那个回调本身只在“已经有续帧/唤醒点”时才会被调，
  /// 等它来驱动首次播放就是死锁（自锁），实测症状是点播放后 `metrics.frames`
  /// 一直停在 2——一帧都不会被驱动。
  void set_animating(bool animating) noexcept;
  [[nodiscard]] auto animating() const noexcept -> bool { return animating_; }

    /// 强制重排（改过 score/style 之后；`arrange` 也会自动重排）。
  void relayout();

  // ── 控制通道属性面（诊断用） ──
  //
  // 为何一个自绘视图也要有属性面：它的滚动/命中几何只能从界面行为推，
  // 而“点击无反应”这类缺陷需要**直接读到**内部值才能区分
  // “事件没到”与“算错了”。这几个值部是只读诊断项。
  [[nodiscard]] auto get_property(std::string_view name) const
      -> std::optional<std::string> override;
  [[nodiscard]] auto property_names() const -> std::vector<std::string_view> override;

private:
  void layout_if_needed() const;
  [[nodiscard]] auto line_height() const -> float;
  [[nodiscard]] auto title_height() const -> float;
  [[nodiscard]] auto line_of(std::size_t index) const -> int;
  /// 文本宽度估算（排期用；真正的绘制宽度由文本端口量）。
  ///
  /// 为何能估算：布局发生在 `measure/arrange` 阶段，那时**拿不到文本端口**
  /// （端口是绘制期上下文里的）。用同一套字符宽度启发式（英文 0.55em、
  /// 汉字 1em）先算一个上界，绘制期再用真实宽度居中——两者差异很小，
  /// 而“排不了版”是无法接受的（实测：直接调��口会在无头导出时得 0 宽）。
  [[nodiscard]] auto measure_text_width(const std::string& text, float size) const -> float;

  Score score_{};
  ScoreStyle paint_style_{};
  int lyric_verses_{2};
  int measures_per_line_{0};
  mutable bool animating_{false};
  std::size_t current_{static_cast<std::size_t>(-1)};
  float scroll_{0.0f};
  std::function<void(std::size_t)> on_note_clicked_{};

  // 排版缓存（mutable：`paint_content` 是 const，而排版惰性且幂等）。
  mutable bool layout_dirty_{true};
  mutable float layout_width_{0.0f};
  /// 上次排版的视口高（字号随视口高自适应，所以高度变化也要重排）。
  mutable float layout_height_{0.0f};
  // 内容总高也是排版结果（惰性算），绘制期也可能首次触发排版。
  mutable float content_height_{0.0f};
  mutable std::vector<PlacedNote> placed_{};
  mutable std::vector<float> line_tops_{};
  /// 每个音符的数字中心 x（内容坐标）与该音格宽。
  mutable std::vector<st::math::Point> note_centers_{};
  mutable std::vector<float> note_slots_{};
  /// 内容总宽（歌词需要宽度时谱面会变宽，横向可滚）。
  mutable float layout_content_width_{0.0f};
  float scroll_x_{0.0f};
  /// 每个音符所在的行（下标 = 音符下标）。
  mutable std::vector<int> note_line_{};
  /// 每个音符的歌词可用跨度（到下一个带词的音为止；见 `layout_if_needed`）。
  mutable std::vector<float> lyric_span_{};
  /// 每个音符的歌词**中心 x**（内容坐标；布局期已解完重叠）。
  ///
  /// 为何要单独存：歌词不能在绘制期自己居中——布局期为了解重叠已经把它移过，
  /// 两套算术必然分叉（症状是词叠在一起、或跑到别的音下面）。
  mutable std::vector<float> lyric_center_{};
  /// 每个时序行的子行布局（自适应串联的结果）。
  mutable std::vector<RowLayout> rows_{};

  // 颜色（`apply_theme` 落地）
  st::math::Color color_text_{};
  st::math::Color color_lyric_{};
  st::math::Color color_muted_{};
  st::math::Color color_highlight_{};
  st::math::Color color_highlight_text_{};
  st::math::Color color_bar_{};
};

}  // namespace jianpu
