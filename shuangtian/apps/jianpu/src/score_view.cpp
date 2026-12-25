// 简谱视图的**排版核心**：时序行 × 自适应子行。
//
// ## 这个文件解决的一件事
//
// 谱面里"一行"不是固定高度——这一行有没有连音弧、有没有低八度点、
// 有没有第二段歌词，都会改变它的高度。任何**单一常量**的行高都必然错：
//   · 常量偏小 → 内容溢出，第二段歌词压住下一行数字（实测就是这个症状）；
//   · 常量偏大 → 无词的行（间奏那几行）被撑出大片空白。
//
// 所以模型是：**时序行 = 一串按需启用的子行，行高 = Σ(子行高度) + 间距**。
// 判据粒度是「该行」而不是全曲，于是"有词的行高、间奏行矮"是自然结果。
//
// ## 三层结构（改动时不要混）
//
//   ① Score       曲谱数据与时间轴（`score.hpp`）
//   ② ScoreView   几何排版（本文件）——算每个音的格位、每个子行的位置
//   ③ paint       绘制——**只读**②算出来的几何
//
// ②与③共用一份坐标是硬纪律：早先"布局算一遍、绘制再算一遍"的写法看着一样，
// 改一处（加个小节线间距）就分叉，症状是**高亮画在相邻音符上**、
// 或者歌词压到下一行——而属性面与树结构全都正常。

#include "score_view.hpp"

#include <algorithm>
#include <cmath>
#include <format>

#include "st/raster/canvas.hpp"
#include "st/raster/paint.hpp"
#include "st/ui/style/theme.hpp"
#include "st/ui/text/text_port.hpp"

namespace jianpu {

namespace {

// ══ 字形比例（全部相对**字号 em**；对照真谱逐像素实测） ══
//
// 真谱口径：数字墨迹高 19px。本字体下墨迹高 ≈ 0.73 × 字号，
// 所以"真谱 X 倍墨迹高"换算成 em 时要乘 0.73。

/// 减时线：距基线的偏移、两道之间、粗细。
constexpr float kBeamOffsetRatio = 0.20f;
constexpr float kBeamSpacingRatio = 0.13f;
/// 八度点半径、点间距。
constexpr float kDotRadiusRatio = 0.052f;
constexpr float kDotOffsetRatio = 0.15f;
/// 附点相对数字右缘的偏移。
constexpr float kAugmentDotRatio = 0.16f;

/// 数字字符的**帽高**（字形墨迹高，非字号）：真谱 19 / 字号 26 ≈ 0.73。
/// 排版里的基线偏移全部由它推出，不用字号直接当字高（两者不是一回事）。
constexpr float kDigitCapEm = 0.73f;

/// 小节线占位（含两侧空白）。
constexpr float kBarSlotEm = 0.62f;
/// 每拍最小宽（换行阈值）。真谱每拍 42px / 墨迹 19px = 2.21 × 墨迹 = 1.61 em。
/// 小于它，相邻数字的减时线/八度点会碰在一起。
constexpr float kMinBeatWidthEm = 1.55f;

/// 线宽（按 em）。
///
/// 口径是「**视觉重量**与数字相当」，不是「与数字等宽」。
/// 逐像素量墨迹**面积**（那才是眼睛看到的粗细）：
///   参考图 延音线/数字"1" = 52/95 = 0.55；本实现曾 59/41 = 1.44（重 2.6 倍）。
/// 原因不是长度，而是本字体数字偏瘦——所以线要按"和字一样重"反推。
constexpr float kDashThicknessEm = 0.105f;
constexpr float kBeamThicknessEm = 0.125f;
constexpr float kBarThicknessEm = 0.075f;
constexpr float kSlurThicknessEm = 0.030f;

// ══ 子行高度与间距（em 或字号比例） ══
constexpr float kPitchRowEm = 1.10f;       ///< 音高行（数字字身 + 上下余量）
constexpr float kPitchBaselineEm = 0.86f;  ///< 数字基线在音高行内的位置
constexpr float kSlurRowEm = 0.34f;        ///< 上方连线行（弧的高度）
constexpr float kLowerRowEm = 0.34f;       ///< 下方分音行（低八度点 + 减时线）
constexpr float kLyricRowScale = 1.75f;    ///< 歌词行高 = lyric_font × 它
constexpr float kLyricBaselineScale = 0.92f;
constexpr float kSubRowGapEm = 0.075f;     ///< 子行之间的缝（很窄：它们是一组）
constexpr float kRowGapEm = 1.35f;         ///< 时序行之间的间距（明显大于子行缝）

[[nodiscard]] auto digit_text(const Note& note) -> std::string {
  switch (note.kind) {
    case Note::Kind::Number: return std::to_string(note.digit);
    case Note::Kind::Rest: return "0";
    case Note::Kind::Dash: return "-";
  }
  return "0";
}

}  // namespace

ScoreView::ScoreView() { set_focusable(false); }

void ScoreView::set_score(Score score) {
  score_ = std::move(score);
  current_ = static_cast<std::size_t>(-1);
  scroll_ = 0.0f;
  layout_dirty_ = true;
  mark_layout_dirty();
}

void ScoreView::set_current(std::size_t index) {
  if (current_ == index) return;
  current_ = index;
  mark_dirty();
}

void ScoreView::set_scroll(float offset) {
  const float clamped = std::clamp(offset, 0.0f, max_scroll());
  if (std::abs(clamped - scroll_) < 0.01f) return;
  scroll_ = clamped;
  mark_dirty();
}

void ScoreView::set_score_style(ScoreStyle style) {
  paint_style_ = style;
  layout_dirty_ = true;
  mark_layout_dirty();
}

void ScoreView::set_lyric_verses(int verses) {
  const int clamped = std::clamp(verses, 0, 2);
  if (lyric_verses_ == clamped) return;
  lyric_verses_ = clamped;
  layout_dirty_ = true;
  mark_layout_dirty();
}

void ScoreView::set_measures_per_line(int count) {
  if (measures_per_line_ == count) return;
  measures_per_line_ = count;
  layout_dirty_ = true;
  mark_layout_dirty();
}

void ScoreView::apply_theme(const st::ui::Theme& theme) {
  const auto& colors = theme.colors();
  // 谱面数字用**纯黑**，不用主题的 `text`。
  //
  // 为何：主题的 `text` 是深灰而不是纯黑（实测该主题下小字号最暗只到
  // RGB 58~68，一排小字看下去“发灰不够黑”）。主题里选深灰是有道理的
  // （大面积正文不该是纯黑），但**谱面数字是密集小字**——它没有足够的
  // 实心像素，再淡就糊成一片。所以在这里单独定个色，不改主题、不动渲染。
  color_text_ = st::math::Color{0, 0, 0};
  // 歌词：比数字稍淡一档（层次感），但不能淡到“看谱要凑近”。
  // 实测：主题的 `text_muted` 在这套白色底上偏浅（小字均值 RGB 100+）。
  // 取 10：比数字（0）淡一档，但在白底上仍然是“实心、不灰”。
  color_lyric_ = st::math::Color{10, 10, 10};
  color_muted_ = colors.text_faint;
  color_highlight_ = colors.primary_soft;
  color_highlight_text_ = colors.primary;
  // 小节线用中灰：它比数字淡一档（不抢主次），但不能淡到看不见。
  // 实测：主题的 `border_strong` 是 RGB 214、`text_muted` 是 RGB 150 左右，
  // 前者在白底上几乎隐形，后者恰好是“节奏标尺”该有的层级。
  color_bar_ = st::math::Color{154, 154, 154};
  style_.background = colors.surface;
}

void ScoreView::measure(const st::ui::RenderContext& context,
                        const st::ui::Constraints& constraints) {
  (void)context;
  const float width = style_.has_explicit_width()
                          ? style_.width
                          : (constraints.max_width < st::ui::kUnbounded ? constraints.max_width
                                                                        : 900.0f);

  // 高度按**实际内容**报告，不取“约束上限”也不写死。
  //
  // 两条老写法的实际代价（用户报“下方大片空白”）：
  //   · 取 `constraints.max_height`：`ScrollView` 给子元素传的是 `kUnbounded`，
  //     于是落到兜底分支，高度恒为某个常量——谱面只有几行时下方一片空白。
  //   · 写死常量：换窗口尺寸/字号就与内容对不上。
  //
  // 关键是：`ScrollView` 靠 `measured_size().height` 累出**可滚高度**，
  // 而“可滚高度 = 内容高”正是它判定滚动条与“滚到底”的依据。
  // 报成视口高就会：① 没有滚动条；② 滚不到底；③ 短谱下方一大片白。
  // 高度：作为**自己管滚动的视图**，它应当**占满可用高**（而不是缩到内容高）。
  //
  // 为何改为占满：早先它在 `ScrollView` 里，必需报“内容高”让外层算可滚高度；
  // 现在它直接是布局子项（不再套 `ScrollView`），报内容高会让它只占几行高，
  // 窗口放大后下方空着——而它自己内部的滚动需要的是**视口高度**。
  //
  // 两条约束都要满足：
  //   · 高 = 可用高（撑满） → 绘制时能算“哪些行可见”；
  //   · 内容超出时，靠 `max_scroll()`（= 内容高 - 视口高）内部滚。
  //
  // `constraints.max_height` 在本布局里是父给的可用高（`body` 是满高的行布局）；
  // 真拿到 `kUnbounded`（独立使用场景）才退化为内容高。
  // ⚠ **`measure` 绝不能改 `bounds_`**。
  //
  // `bounds_` 只由 `arrange` 设定，而它在三个地方被读：绘制、命中测试、
  // 滚动量计算。在 `measure` 里写它（即使“看上去只是个兜底值”）会让
  // 后续 `hit_test` 拿到的矩形与真实布局不一致。
  //
  // 实测代价：曾在这里写 `if (bounds_.height < 1) bounds_.height = max_height;`，
  // 于是 `bounds_.height` 被提前改成父约束值，而 `arrange` 传入的真实矩形与之不符；
  // 结果是**点击谱面完全没反应**（命中不到），而画面一切正常、井无报错。
  const float available_h = constraints.max_height < st::ui::kUnbounded
                                ? constraints.max_height
                                : content_height_for_width(width);
  const float height = style_.has_explicit_height() ? style_.height : available_h;
  measured_ = st::math::Size{width, height};
}

auto ScoreView::content_height_for_width(float width) -> float {
  // 排版依赖 `bounds_` 的宽高（宽定分行、高定字号缩放）。
  //
  // **必须完整恢复**：`bounds_` 是绘制/命中/滚动共用的坐标系。
  // 这里用 RAII 风格的“备份→填→算→还原”，而**不能**像早先那样只填不还
  // （那会让 `hit_test` 拿到的矩形与 `arrange` 设的不一致，表现为点击完全无反应）。
  const auto saved = bounds_;
  bounds_.width = width;
  if (bounds_.height < 1.0f) bounds_.height = saved.height;
  layout_if_needed();
  const float height = content_height_;
  bounds_ = saved;
  return height;
}

void ScoreView::arrange(const st::ui::RenderContext& context, st::math::Rect rect) {
  Element::arrange(context, rect);
  layout_if_needed();
  scroll_ = std::clamp(scroll_, 0.0f, max_scroll());
  scroll_x_ = std::clamp(scroll_x_, 0.0f, max_scroll_x());
}

auto ScoreView::max_scroll() const -> float {
  layout_if_needed();
  return std::max(0.0f, content_height_ - bounds_.height);
}

auto ScoreView::max_scroll_x() const -> float {
  layout_if_needed();
  return std::max(0.0f, layout_content_width_ - bounds_.width);
}

void ScoreView::set_scroll_x(float offset) {
  const float clamped = std::clamp(offset, 0.0f, max_scroll_x());
  if (std::abs(clamped - scroll_x_) < 0.01f) return;
  scroll_x_ = clamped;
  mark_dirty();
}

void ScoreView::set_animating(bool animating) noexcept {
  if (animating_ == animating) return;
  animating_ = animating;
  // 立即标脏：让本帧就去绘制一次，绘制期会重新声明续帧
  //（否则“设为 true”那一刻没有任何东西拉一帧，第一帧永远等不到）。
  mark_dirty();
}

auto ScoreView::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "scroll") return std::format("{:.1f}", static_cast<double>(scroll_));
  if (name == "scroll_x") return std::format("{:.1f}", static_cast<double>(scroll_x_));
  if (name == "content_height") return std::format("{:.1f}", static_cast<double>(content_height_));
  if (name == "max_scroll") return std::format("{:.1f}", static_cast<double>(max_scroll()));
  if (name == "line_count") return std::to_string(rows_.size());
  if (name == "note_count") return std::to_string(score_.note_count());
  if (name == "arrange_rect") {
    return std::format("{:.1f},{:.1f} {:.1f}x{:.1f}", static_cast<double>(bounds_.x),
                       static_cast<double>(bounds_.y), static_cast<double>(bounds_.width),
                       static_cast<double>(bounds_.height));
  }
  return std::nullopt;
}

auto ScoreView::property_names() const -> std::vector<std::string_view> {
  return {"scroll",       "scroll_x",   "content_height", "max_scroll",
          "line_count",   "note_count", "arrange_rect"};
}

void ScoreView::relayout() {
  layout_dirty_ = true;
  mark_layout_dirty();
}

auto ScoreView::line_height() const -> float {
  // 兜底值：真正的行高由子行串联算出（见 `rows_`）。
  // 这个函数只剩两处会问：尚未排版时的初始估算，以及外部（视频导出）的快速估算。
  return paint_style_.note_font * (kPitchRowEm + kRowGapEm) +
         static_cast<float>(lyric_verses_) * paint_style_.lyric_font * kLyricRowScale;
}

void ScoreView::layout_if_needed() const {
  const float width = bounds_.width > 0.0f ? bounds_.width : 900.0f;
  const float view_h_now = bounds_.height;
  // **高度也要参与失效判定**：字号现在随视口高自适应（见 `layout_if_needed` 里的
  // `em` 计算），所以“只改了高度”也必需重排。
  //
  // 早先只看宽度：拉高窗口时 `width` 没变 → 直接早退 → 字号与行高全不变，
  // 内容也不重新分行，于是窗口多出来的高度全空在下方
  //（用户报“放大窗口后下方还是大片空白”）。
  if (!layout_dirty_ && std::abs(width - layout_width_) < 0.5f &&
      std::abs(view_h_now - layout_height_) < 0.5f) {
    return;
  }

  layout_dirty_ = false;
  layout_width_ = width;
  layout_height_ = view_h_now;
  placed_.clear();
  line_tops_.clear();
  note_centers_.clear();
  note_slots_.clear();
  note_line_.clear();
  lyric_span_.clear();
  lyric_center_.clear();
  rows_.clear();

  const auto& notes = score_.notes();
  if (notes.empty()) {
    content_height_ = 0.0f;
    layout_content_width_ = 0.0f;
    return;
  }

  const float pad = paint_style_.padding;
  // **谱面随视口等比缩放**（自适应窗口大小的关键）。
  //
  // 早先 `em` 是固定值（`note_font`），于是窗口放大后每行仍只装那么多小节，
  // 内容高度不变——窗口多出来的空间全空在下方（用户报“放大窗口后下方大片空白”）。
  //
  // 做法：按**基准字号**先估一遍“要多少行”，再用可用高度反推字号，
  // 让 `行数 × 行高` 刚好铺满。行数是整数，所以字号不会每帧抖动
  //（同一窗口尺寸下算出的 em 是确定的）。
  const float base_em = paint_style_.note_font;
  // 可用宽度与字号无关（只看视口与边距）——缩放算法需要它。
  const float usable_w_at_base =
      std::max(160.0f,
               (paint_style_.max_line_width > 0.0f ? paint_style_.max_line_width : width) - pad * 2.0f);
  const float em = [&] {
    // 视口高：`bounds_.height`（`arrange` 后总有值；`measure` 阶段为 0，
    // 那时退化为基准字号——可接受，因为 `arrange` 后还会再排一次）。
    const float view_h = bounds_.height > 1.0f ? bounds_.height : 0.0f;
    if (view_h <= 1.0f) return base_em;
    // 每个小节平均占多少个基准 em 宽度（本曲实测 ≈ 5.6em，见下方分行逻辑）。
    const float measure_w_em = 5.6f;
    const float per_line = std::max(1.0f, std::floor(usable_w_at_base / (measure_w_em * base_em)));
    const float est_rows = std::max(1.0f, std::ceil(static_cast<float>(score_.measures().size()) /
                                                   per_line));
    // 一行实际占几个 em（子行串联后的实测均值）。
    const float row_h_em = 4.3f;
    const float fit = view_h / (est_rows * row_h_em);
    // 只放大不缩小（缩小会让字变小，反而更难读）；上限 1.45 倍。
    return std::clamp(fit, base_em, base_em * 1.45f);
  }();

  const float usable_w = usable_w_at_base;
  const auto& measures = score_.measures();
  const float bar_slot = em * kBarSlotEm;

  // ══ 第一步：把音符切成**时序行**（按宽度贪心装填） ══
  //
  // 为何不照抄原谱的 systems：原谱是固定排版的纸面，每行填满它的纸宽；
  // 而视口宽度可变。照抄的结果是"每行右缘参差、宽的行溢出"。
  // 贪心装填让每行右缘都推到同一处——与原谱的观感一致。
  // 全局最窄时值：决定"每拍至少要多宽才不粘连"，进而决定一行能装几拍。
  double narrowest_beats = 1.0;
  for (const auto& note : notes) {
    const double beats = note.beats();
    if (beats > 0.01) narrowest_beats = std::min(narrowest_beats, beats);
  }
  const float digit_w_est = em * 0.73f;  // 本字体最宽数字
  // 数字之间要留的空隙。
  //
  // 实测（1280 逻辑宽、1.25 DPI、数字 16px）：单字墨迹宽 15~20px，
  // 而相邻两个数字粘连时墨块宽 22~24px。增墨（`embolden`）会再向两侧
  // 各散出 ~0.3 物理像素，所以空隙从 5 提高到 7——刚好抵消增墨宽度，
  // 又不会因为太宽而把一行挤成更多行。
  constexpr float kDigitGap = 7.0f;
  const float min_beat_w = (digit_w_est + kDigitGap) / static_cast<float>(narrowest_beats);

  struct FillRow {
    std::size_t first_note{0};
    std::size_t note_count{0};
    std::size_t measure_count{0};
    double beats{0.0};
  };
  std::vector<FillRow> fills;
  {
    FillRow current{};
    for (std::size_t m = 0; m < measures.size(); ++m) {
      const auto& measure = measures[m];
      double beats = 0.0;
      for (std::size_t n = measure.first; n < measure.first + measure.count && n < notes.size();
           ++n) {
        beats += notes[n].beats();
      }
      const bool force_break =
          measures_per_line_ > 0 &&
          static_cast<int>(current.measure_count) >= measures_per_line_;
      const bool overflows = [&] {
        if (current.measure_count == 0) return false;  // 至少装一个小节
        // 用**真实最小拍宽**判断，于是"装下的行"必然不粘连，
        // 而"装不下就换行"又保证了不会溢出视口。
        const float need = static_cast<float>(current.beats + beats) * min_beat_w +
                           static_cast<float>(current.measure_count + 1) * bar_slot;
        return need > usable_w;
      }();
      if (current.measure_count > 0 && (force_break || overflows)) {
        fills.push_back(current);
        current = FillRow{};
      }
      if (current.measure_count == 0) current.first_note = measure.first;
      current.note_count += measure.count;
      current.measure_count += 1;
      current.beats += beats;
    }
    if (current.measure_count > 0) fills.push_back(current);
  }
  if (fills.empty()) {
    fills.push_back(FillRow{0, notes.size(), measures.size(), score_.total_beats()});
  }

  // ══ 第二步：每拍宽度（各行统一，于是右缘对齐） ══
  double widest_beats = 0.0;
  int widest_measures = 1;
  for (const auto& row : fills) {
    widest_beats = std::max(widest_beats, row.beats);
    widest_measures = std::max(widest_measures, static_cast<int>(row.measure_count));
  }
  const float beat_space =
      std::max(0.0f, usable_w - static_cast<float>(widest_measures) * bar_slot);
  float cell = beat_space / static_cast<float>(std::max(1.0, widest_beats));
  cell = std::clamp(cell, std::min(min_beat_w, em * 3.5f), em * 3.5f);

  // 歌词不参与谱面宽度决策：宽度由小节/拍决定。为了放下歌词而撑宽整首谱，
  // 等于让用户横向滚动才能看全曲子（实测内容宽飙到 1729/1280）。
  layout_content_width_ = pad * 2.0f + static_cast<float>(widest_beats) * cell +
                          static_cast<float>(widest_measures) * bar_slot;

  // ══ 第三步：逐行落位（**子行自适应串联**） ══
  //
  // 每行先决定要哪些子行，再按子行高度自上而下堆出这一行的高度。
  // 判据粒度是「该行」：间奏那几行没有词就自然变矮。
  note_centers_.assign(notes.size(), st::math::Point{});
  note_slots_.assign(notes.size(), 0.0f);
  note_line_.assign(notes.size(), 0);
  lyric_span_.assign(notes.size(), 0.0f);
  lyric_center_.assign(notes.size(), 0.0f);

  const float pitch_h = em * kPitchRowEm;
  const float slur_h = em * kSlurRowEm;
  const float lower_h = em * kLowerRowEm;
  const float lyric_h = paint_style_.lyric_font * kLyricRowScale;
  const float sub_gap = em * kSubRowGapEm;
  const float row_gap = em * kRowGapEm;

  float y = pad + title_height();
  for (const auto& row : fills) {
    const int line_index = static_cast<int>(rows_.size());
    const std::size_t first = row.first_note;
    const std::size_t last = std::min(row.first_note + row.note_count, notes.size());

    // —— 该行启用了哪些子行 ——
    bool has_slur = false;
    bool has_lower = false;
    bool has_lyric[2] = {false, false};
    for (std::size_t k = first; k < last; ++k) {
      const Note& note = notes[k];
      if (note.beams > 0 || note.octave < 0) has_lower = true;
      for (int v = 0; v < 2 && v < lyric_verses_; ++v) {
        if (!note.lyric[v].empty()) has_lyric[v] = true;
      }
    }
    // 连音弧：两端都落在本行内才画（跨行的弧在换行处断开，与纸谱一致）。
    for (const auto& slur : score_.slurs()) {
      if (slur.empty() || slur.to >= notes.size()) continue;
      if (slur.from >= first && slur.to < last) {
        has_slur = true;
        break;
      }
    }

    // —— 自上而下堆子行 ——
    RowLayout layout;
    layout.top = y;
    layout.first_note = first;
    layout.last_note = last > first ? last - 1U : first;
    float cursor_y = y;
    const auto push_row = [&](SubRowKind kind, float height, float baseline_offset) {
      SubRowSlot slot;
      slot.kind = kind;
      slot.top = cursor_y;
      slot.height = height;
      slot.baseline = cursor_y + baseline_offset;
      layout.sub_rows.push_back(slot);
      cursor_y += height + sub_gap;
    };
    if (has_slur) push_row(SubRowKind::Slur, slur_h, slur_h);
    push_row(SubRowKind::Pitch, pitch_h, em * kPitchBaselineEm);
    if (has_lower) push_row(SubRowKind::Lower, lower_h, lower_h * 0.4f);
    for (int v = 0; v < 2 && v < lyric_verses_; ++v) {
      if (!has_lyric[v]) continue;
      push_row(v == 0 ? SubRowKind::Lyric0 : SubRowKind::Lyric1, lyric_h,
               lyric_h * kLyricBaselineScale);
    }
    if (!layout.sub_rows.empty()) {
      cursor_y -= sub_gap;  // 最后一道子行后面不该再留缝
      layout.bottom = cursor_y;
    } else {
      layout.bottom = y;
    }

    // —— 横向落位（x 只由拍数决定，与子行无关） ——
    float x = pad;
    std::size_t cursor = first;
    for (std::size_t m = 0; m < measures.size() && cursor < last; ++m) {
      const auto& measure = measures[m];
      if (measure.first < cursor) continue;
      const std::size_t stop = std::min(measure.first + measure.count, last);
      for (std::size_t k = measure.first; k < stop; ++k) {
        const float slot = static_cast<float>(notes[k].beats()) * cell;
        note_centers_[k] = st::math::Point{x + slot * 0.5f, y};
        note_slots_[k] = slot;
        note_line_[k] = line_index;
        PlacedNote placed;
        placed.index = k;
        placed.line = line_index;
        placed.box = st::math::Rect{x, y, slot, layout.bottom - layout.top};
        placed_.push_back(placed);
        x += slot;
      }
      cursor = stop;
      if (cursor < last) x += bar_slot;
    }

    line_tops_.push_back(y);
    y = layout.bottom + row_gap;
    rows_.push_back(std::move(layout));
  }

  // ══ 第四步：歌词水平位置——**逐行从左到右解重叠** ══
  //
  // 英文歌词是**按音节分格**的："But watch ing" 是三个独立音符各带一个词，
  // 而 "But" 占的八分音符格只有半拍宽，字却比格宽——每个词都以本音中心
  // 居中绘制必然叠在一起（实测成 "Butwatch"）。
  //
  // 与文本排版同理：**按顺序排，冲突就往后推**。
  //   期望左缘 = 本音中心 − 词宽/2；
  //   实际左缘 = max(期望左缘, 上一个词右缘 + 最小间隙)。
  // 于是窄格上的长词向右"伸"到没词的空格下面——这正是真谱的排法。
  {
    const auto has_lyric = [&notes](std::size_t index) {
      return !notes[index].lyric[0].empty() || !notes[index].lyric[1].empty();
    };
    std::size_t line_begin = 0;
    while (line_begin < notes.size()) {
      std::size_t line_end = line_begin;
      while (line_end < notes.size() && note_line_[line_end] == note_line_[line_begin]) {
        ++line_end;
      }
      float prev_right = -1.0e9f;
      for (std::size_t i = line_begin; i < line_end; ++i) {
        if (!has_lyric(i)) {
          lyric_center_[i] = note_centers_[i].x;
          continue;
        }
        float word_w = 0.0f;
        for (int verse = 0; verse < 2; ++verse) {
          if (notes[i].lyric[verse].empty()) continue;
          word_w = std::max(word_w, measure_text_width(notes[i].lyric[verse],
                                                       paint_style_.lyric_font));
        }
        const float min_gap = em * 0.16f;
        // **靠左对齐**：词的**左缘**对齐本音中心（而不是词居中在音上）。
        //
        // 为何改成左对齐（对照真谱 + 用户要求）：
        // 简谱的歌词是“看到数字就知道下一个字从哪开始”的读法，
        // 词头对齐音位才能让视线上下一对应；居中会让长短词各自左右漂，
        // 一排看下去词头参差（实测原谱里所有词头基本对齐在音位上）。
        float left = note_centers_[i].x;
        // ① 不与上一个词重叠（从左到右顺推）
        left = std::max(left, prev_right + min_gap);
        lyric_center_[i] = left + word_w * 0.5f;
        prev_right = left + word_w;
        lyric_span_[i] = std::max(word_w, note_slots_[i]);
      }
      line_begin = line_end;
    }
  }
  content_height_ = y + pad - row_gap;
}

auto ScoreView::title_height() const -> float {
  if (score_.meta().title.empty()) return 0.0f;
  const float em = paint_style_.note_font;
  // 标题区只有**一行**（调号/拍号与标题同行）。
  //
  // 早先这里是“标题 + 调号行 + 拍号行”三行高度，因为当时确实堆了三行；
  // 改成同行后必须一起缩，否则会在标题下白白空出两行的位置
  //（而且第一行谱面会被推得很低）。
  const float title_size = em * paint_style_.title_scale;
  return title_size + em * 0.85f;
}

auto ScoreView::measure_text_width(const std::string& text, float size) const -> float {
  // 字符宽度启发式：ASCII 窄（0.55em）、CJK 宽（1em）。
  //
  // 为何不用文本端口：布局阶段（measure/arrange）上下文里没有端口，
  // 而本函数被排版逻辑（歌词占位）调用。绘制期会用真实宽度**重新居中**，
  // 所以这里只需要"不偏太多"的上界。
  float total = 0.0f;
  for (const char ch : text) {
    const bool wide = static_cast<unsigned char>(ch) >= 0x80U;
    total += size * (wide ? 1.0f : 0.55f);
  }
  return total;
}

auto ScoreView::note_center(std::size_t index, st::math::Point& out) const -> bool {
  layout_if_needed();
  if (index >= note_centers_.size() || placed_.empty()) return false;
  for (const auto& placed : placed_) {
    if (placed.index != index) continue;
    const SubRowSlot* pitch_row =
        rows_[static_cast<std::size_t>(placed.line)].find(SubRowKind::Pitch);
    if (pitch_row == nullptr) return false;
    // 数字中心：x 取布局值，y 取音高行里数字字身的垂直中心。
    out = st::math::Point{bounds_.x + note_centers_[index].x - scroll_x_,
                          bounds_.y + pitch_row->baseline - scroll_ -
                              paint_style_.note_font * kDigitCapEm * 0.5f};
    return true;
  }
  return false;
}

auto ScoreView::hit_test_note(float x, float y) const -> std::size_t {
  layout_if_needed();
  // 坐标口径：`event.position` 是**逻辑像素**的全局坐标（与 `bounds_` 同一坐标系）。
  //
  // ⚠ 这里曾经出过两类问题，都不报错、只表现为“点了没反应”：
  //   ① 运算符优先级：`best_dy > placed_.empty() ? A : B` 实际是
  //      `(best_dy > placed_.empty()) ? A : B`，拿浮点比 bool 恒为真 → 全部未命中；
  //   ② `measure` 里改过 `bounds_` 却没恢复 → 命中矩形与真实布局不一致。
  // 两者都只能靠**真实点击**发现（属性面与树结构全都正常）。
  const float local_x = x - bounds_.x + scroll_x_;
  const float local_y = y - bounds_.y + scroll_;
  std::size_t best = score_.notes().size();
  float best_dy = 1.0e9f;
  // 纵向容差：取该行格高的一半（“点在格子内”而不是“必须正对数字”）。
  //
  // ⚠ 旧写法 `best_dy > placed_.empty() ? A : B` 是**运算符优先级陷阱**：
  // 它等价于 `(best_dy > placed_.empty()) ? A : B` —— 拿一个浮点数去和
  // bool 比较，结果恒为真，于是**所有点击都被判为“没命中”**（用户报“点了没反应”）。
  // 这类错误编译器不会报（比较 `float > bool` 完全合法），只能靠点击验证发现。
  const float tolerance = placed_.empty() ? 0.0f : placed_.front().box.height * 0.5f;
  for (const auto& placed : placed_) {
    if (local_x < placed.box.x || local_x > placed.box.x + placed.box.width) continue;
    const float dy = std::abs(local_y - (placed.box.y + placed.box.height * 0.5f));
    if (dy < best_dy) {
      best_dy = dy;
      best = placed.index;
    }
  }
  if (best_dy > tolerance) return score_.notes().size();
  return best;
}

auto ScoreView::line_of(std::size_t index) const -> int {
  layout_if_needed();
  for (const auto& placed : placed_) {
    if (placed.index == index) return placed.line;
  }
  return -1;
}

void ScoreView::follow_cursor() {
  layout_if_needed();
  if (current_ >= score_.notes().size() || placed_.empty()) return;
  const int line = line_of(current_);
  if (line < 0 || static_cast<std::size_t>(line) >= rows_.size()) return;
  const float top = rows_[static_cast<std::size_t>(line)].top;
  const float height = rows_[static_cast<std::size_t>(line)].bottom - top;
  const float margin = height * 0.4f;
  if (top < scroll_ + margin) {
    set_scroll(top - margin);
  } else if (top + height > scroll_ + bounds_.height - margin) {
    set_scroll(top + height - bounds_.height + margin);
  }
}

void ScoreView::scroll_to_note(std::size_t index) {
  layout_if_needed();
  const int line = line_of(index);
  if (line < 0 || static_cast<std::size_t>(line) >= rows_.size()) return;
  const float top = rows_[static_cast<std::size_t>(line)].top;
  const float height = rows_[static_cast<std::size_t>(line)].bottom - top;
  if (top >= scroll_ && top + height <= scroll_ + bounds_.height) return;
  set_scroll(top - bounds_.height * 0.35f);
}

auto ScoreView::on_event(const st::ui::RenderContext& context, st::ui::Event& event) -> bool {
  (void)context;
  // 左键 = `button == 1`（**后端口径**：1=左 / 2=右 / 3=中）。
  //
  // ⚠ 这个判据曾经写成 `button == 0`：那是图形 API（X11 Button1=0）的惯例，
  // 不是霜天后端的口径（`platform_win32.cpp` 的 `push_mouse(..., 1/2/3, ...)`）。
  // 后果：**点击谱面完全没反应**——事件到了、坐标也对，就是一个分支都没进。
  // 而同一个错误在框架自己的注释里已经记过一次（`input.mouse` 的 `button` 校验），
  // 因为写组件时没有参考那份约定。
  if (event.kind == st::ui::EventKind::MouseDown && event.button == 1) {
    const std::size_t hit = hit_test_note(event.position.x, event.position.y);
    if (on_note_clicked_) {
      on_note_clicked_(hit < score_.notes().size() ? hit : score_.notes().size());
    }
    event.handled = true;
    return true;
  }
  if (event.kind == st::ui::EventKind::Wheel) {
    // 纵向滚为主；按 Shift 时横向（与常见图片/表格视图一致）。
    if (event.shift) {
      set_scroll_x(scroll_x_ - event.wheel_delta * 48.0f);
    } else {
      set_scroll(scroll_ - event.wheel_delta * 48.0f);
    }
    event.handled = true;
    return true;
  }
  return false;
}

void ScoreView::paint_content(const st::ui::RenderContext& context,
                              st::raster::Surface& canvas) const {
  layout_if_needed();
  // 播放/导出中在**绘制期**声明两件事：
  //
  // ① `request_animation()` —— “我还在动”（帧末汇总成 `followup_`）；
  // ② `request_wake_at(t+1/60)` —— “到那个时刻再给我一帧”（定时唤醒点）。
  //
  // 为何两者都要（实测代价）：只靠①时，一旦某一帧走了空帧路径（损坏区为空），
  // `paint_content` 就不会被调 → 没人重新声明 → `followup_` 变假 → **续帧链断**。
  // 实证：播放/导出跑到 125 帧后界面就冻住，而后台线程仍在正常干活。
  if (animating_) {
    request_animation();
    request_wake_at(context.time_seconds + 1.0 / 60.0);
  }
  const auto* text = context.text;
  if (text == nullptr) return;

  const auto& notes = score_.notes();
  const auto& measures = score_.measures();
  const float pad = paint_style_.padding;
  const float em = paint_style_.note_font;

  canvas.push_clip_rect(bounds_);

  // ══ 标题区：**一行**——左侧调号/拍号，中间居中大标题 ══
  //
  // 为何改成一行（用户报“节奏型区不要独占行，和标题一行”）：
  // 调号 `1=bB` 与拍号 `3/4` 本来只是**两个小标号**，
  // 却占了标题下方的整块高度，把谱面整体往下推。
  // 它们本来就该是“标题的伴随信息”，与标题同行、靠左堆放即可。
  //
  // 几何要点：标题仍然**居中于整个视口**（不是居中于剩余空间），
  // 这样它在不同宽度下位置稳定；左标的宽度只影响预留高度，不影响标题位置。
  if (!score_.meta().title.empty()) {
    const float title_y = bounds_.y + pad - scroll_;
    const float title_size = em * paint_style_.title_scale;
    const float title_w = text->measure_width(score_.meta().title, title_size);
    const float center_x = bounds_.x + bounds_.width * 0.5f;

    const float meta_x = bounds_.x + pad - scroll_x_;
    const float meta_size = paint_style_.meta_font * 1.15f;
    // 小标号在标题行内**垂直居中**：标题是大字，标号是小字，
    // 对齐基线会显得标号“掉到下面”；按行中心对齐才对。
    const float row_center_y = title_y + title_size * kDigitCapEm * 0.5f;
    const float meta_y = row_center_y - meta_size * kDigitCapEm * 0.5f;

    text->draw(canvas, score_.meta().keynote, st::math::Point{meta_x, meta_y}, meta_size,
               color_text_);
    const float beat_x = meta_x + text->measure_width(score_.meta().keynote, meta_size) + em * 0.5f;
    text->draw(canvas,
               std::format("{}/{}", score_.meta().beats_per_measure, score_.meta().beat_unit),
               st::math::Point{beat_x, meta_y}, meta_size, color_text_);
    if (!score_.meta().subtitle.empty()) {
      const float beat_w = text->measure_width(
          std::format("{}/{}", score_.meta().beats_per_measure, score_.meta().beat_unit),
          meta_size);
      text->draw(canvas, score_.meta().subtitle,
                 st::math::Point{beat_x + beat_w + em * 0.7f, meta_y}, paint_style_.meta_font,
                 color_muted_);
    }

    text->draw(canvas, score_.meta().title,
               st::math::Point{center_x - title_w * 0.5f, title_y}, title_size, color_text_);
  }

  // ══ 高亮底色（盖住整个时序行，播放时能看出“唱到这一块”） ══
  if (current_ < notes.size() && !placed_.empty()) {
    for (const auto& placed : placed_) {
      if (placed.index != current_) continue;
      const float row_top = bounds_.y + placed.box.y - scroll_;
      canvas.fill_rect(st::math::Rect{bounds_.x + placed.box.x - scroll_x_ - em * 0.16f,
                                      row_top - em * 0.10f, placed.box.width + em * 0.32f,
                                      placed.box.height + em * 0.10f},
                       st::raster::Paint::solid(color_highlight_), em * 0.22f);
      break;
    }
  }

  // ══ 逐行绘制（按子行布局定位） ══
  //
  // 关键：这里**不再自己算 digit_top**，而是问 `rows_[i]` 要「音高行在哪」。
  // 布局与绘制共用一份子行几何——两者的算术分叉正是旧实现“歌词压到下一行”的根源。
  for (std::size_t line_index = 0; line_index < rows_.size(); ++line_index) {
    const RowLayout& row = rows_[line_index];
    const float row_top = bounds_.y + row.top - scroll_;
    if (row_top + (row.bottom - row.top) < bounds_.y || row_top > bounds_.bottom()) continue;

    const SubRowSlot* pitch_row = row.find(SubRowKind::Pitch);
    if (pitch_row == nullptr) continue;
    const float baseline = bounds_.y + pitch_row->baseline - scroll_;
    const float digit_top = baseline - em * kDigitCapEm;
    const SubRowSlot* slur_row = row.find(SubRowKind::Slur);
    const SubRowSlot* lower_row = row.find(SubRowKind::Lower);

    // —— 连音弧（画在上方连线行里） ——
    //
    // 弧的几何完全由该子行决定（它有多高就画多高），所以这一行的高度
    // 自然把弧包住了——不需要再把"弧要留多少空间"散成别处的 em 常量。
    if (slur_row != nullptr) {
      const float band_top = bounds_.y + slur_row->top - scroll_;
      const float band_h = slur_row->height;
      for (const auto& slur : score_.slurs()) {
        if (slur.empty() || slur.to >= notes.size()) continue;
        if (note_line_[slur.from] != static_cast<int>(line_index)) continue;
        if (note_line_[slur.to] != static_cast<int>(line_index)) continue;
        const float x0 = bounds_.x + note_centers_[slur.from].x - scroll_x_;
        const float x1 = bounds_.x + note_centers_[slur.to].x - scroll_x_;
        const float span = x1 - x0;
        if (span <= 1.0f) continue;
        const float stroke = std::max(1.0f, em * kSlurThicknessEm);
        const float arc_h = band_h * 0.62f;
        const float base_y = band_top + band_h - stroke;
        const int steps = std::clamp(static_cast<int>(span / (em * 0.09f)), 8, 44);
        for (int k = 0; k < steps; ++k) {
          const float t = static_cast<float>(k) / static_cast<float>(steps);
          const float lift = 4.0f * arc_h * t * (1.0f - t);
          canvas.fill_rect(st::math::Rect{x0 + span * t, base_y - lift,
                                          std::max(1.0f, span / static_cast<float>(steps) + 0.8f),
                                          stroke},
                           st::raster::Paint::solid(color_text_));
        }
      }
    }

    // —— 逐个音符 ——
    for (const auto& placed : placed_) {
      if (placed.line != static_cast<int>(line_index)) continue;
      const std::size_t n = placed.index;
      const Note& note = notes[n];
      const float center_x = bounds_.x + note_centers_[n].x - scroll_x_;
      const bool playing = (n == current_);
          const st::math::Color ink = playing ? color_highlight_text_ : color_text_;
    const auto paint = st::raster::Paint::solid(ink);
    const float text_w = text->measure_width(digit_text(note), em);
    const float dot_r = std::max(1.2f, em * kDotRadiusRatio);
    // 简谱数字的**墨量补偿**。
    //
    // 为何要补：16px 的数字在低 DPI 下抗锯齿会把笔画摊成灰。
    // 实测（1280 逻辑宽、1.25 DPI）：谱面数字最暗只到 RGB 58~68、无一个纯黑像素；
    // 而同色的标题小字能到 RGB 11。差在**字号**——小字没有足够的实心像素。
    //
    // 用框架的 `embolden`（与 `Element::paint_text` 同一路径）：它把字形轮廓
    // 沿水平方向外扩一点点，**只增墨、不改骨架**，所以不会把数字的间距撑乱。
    // 字体墨量：**不用合成增墨（embolden）**。
    //
    // 合成增墨的机理是“同一轮廓沿水平平移重复填充”——只增墨、不改骨架，
    // 而它会把相邻数字的空隙吃掉（实测墨块从 15~20px 涨到 24px，两个数字粘成一个）。
    // 本应用是**密集排版**（一行三十多个音、间隔十几像素），恰好是最禁不起增墨的场景。
    // 要更黑的字就换**真粗体面**（`bold=true`，见下方 draw 调用）——
    // 那是另一套轮廓，字形会重新设计，不会把间距挤没。

    if (note.kind == Note::Kind::Dash) {
      // 延音线：长度口径是「**视觉重量与数字相当**」，不是「与数字等宽」。
      // 用"4"当基准：本字体下"1"过于瘦窄（6px），拿它算会让线看起来更粗。
      // 线宽与数字同一墨量口径（`ink_embolden` 为 0，即回到基准线宽）。
      const float digit_w = text->measure_width("4", em);
      const float half = digit_w * 0.42f;
      const float dash_h = std::max(1.2f, em * kDashThicknessEm);
      canvas.fill_rect(
          st::math::Rect{center_x - half, baseline - em * 0.30f, half * 2.0f, dash_h}, paint);
    } else {
      const std::string label = digit_text(note);
      // 文本 draw 的 origin 是**行左上角**（不是基线）。
      // 不用 `bold`、不用 `embolden`：本应用是密集排版，两都会改变字形/字宽，
      // 而粘连会让谱子读错。墨色靠**颜色**调（见 `apply_theme`）。
      text->draw(canvas, label, st::math::Point{center_x - text_w * 0.5f, digit_top}, em, ink);

        // 高八度点：数字上方（画在音高行内，不额外占子行）
        if (note.octave > 0) {
          for (int i = 0; i < note.octave; ++i) {
            const float cy = digit_top - em * (0.20f + kDotOffsetRatio * static_cast<float>(i));
            canvas.fill_circle(st::math::Point{center_x, cy}, dot_r, paint);
          }
        }
        // 附点：数字右下方（贴右缘、略低于中线）
        if (note.dot) {
          canvas.fill_circle(
              st::math::Point{center_x + text_w * 0.5f + em * kAugmentDotRatio,
                              baseline - em * 0.20f},
              dot_r, paint);
        }
      }

      // —— 减时线与低八度点：画在**下方分音行**里 ——
      //
      // 这两样共同点就是"在数字下方"；放进同一道子行后，这一行的高度
      // 由布局决定（本行有它们才存在），所以永远不会溢出到下一行。
      const float lower_top =
          lower_row != nullptr ? bounds_.y + lower_row->top - scroll_ : baseline + em * 0.1f;
      const float beam_h = std::max(1.3f, em * kBeamThicknessEm);
      for (int beam = 0; beam < note.beams; ++beam) {
        const float dy = lower_top + static_cast<float>(beam) * (beam_h + em * 0.10f);
        const float half = std::max(text_w * 0.5f + em * 0.06f, em * 0.30f);
        canvas.fill_rect(st::math::Rect{center_x - half, dy, half * 2.0f, beam_h}, paint);
      }
      if (note.octave < 0 && lower_row != nullptr) {
        const float dots_top =
            lower_top + static_cast<float>(note.beams) * (beam_h + em * 0.10f);
        for (int i = 0; i < -note.octave; ++i) {
          const float cy = dots_top + em * (0.14f + 0.16f * static_cast<float>(i));
          canvas.fill_circle(st::math::Point{center_x, cy}, dot_r, paint);
        }
      }

      // —— 歌词：画在各自的**歌词子行**里 ——
      //
      // 水平位置用布局算好的中心（那里已解完重叠）；绘制期不要再自己居中，
      // 两套算术必然分叉。
      const float lyric_cx = bounds_.x + lyric_center_[n] - scroll_x_;
      for (int verse = 0; verse < lyric_verses_; ++verse) {
        const std::string& lyric = note.lyric[verse];
        if (lyric.empty()) continue;
        const SubRowSlot* lyric_row =
            row.find(verse == 0 ? SubRowKind::Lyric0 : SubRowKind::Lyric1);
        if (lyric_row == nullptr) continue;
        const float lyric_baseline = bounds_.y + lyric_row->baseline - scroll_;
        float size = paint_style_.lyric_font;
        const float width = text->measure_width(lyric, size);
                  text->draw(canvas, lyric,
                     st::math::Point{lyric_cx - width * 0.5f, lyric_baseline - size * kDigitCapEm},
                     size, playing ? color_highlight_text_ : color_lyric_);
      }
    }

    // —— 小节线（画在本行实际的小节边界） ——
    const float bar_top = digit_top - em * 0.16f;
    const float bar_h = em * kDigitCapEm + em * 0.44f;
    for (const auto& placed : placed_) {
      if (placed.line != static_cast<int>(line_index)) continue;
      const std::size_t n = placed.index;
      const Measure* ended_measure = nullptr;
      for (const auto& measure : measures) {
        if (n + 1U == measure.first + measure.count) {
          ended_measure = &measure;
          break;
        }
      }
      if (ended_measure == nullptr) continue;

      const float x =
          bounds_.x + placed.box.x + placed.box.width + kBarSlotEm * em * 0.5f - scroll_x_;
      const float thickness = std::max(1.0f, em * kBarThicknessEm);

      // 反复段记号的判据：看**这个小节之前**的音属于哪个小节。
      //
      // `:|` 画在小节末尾（就是本小节线位），而 `|:` 画在小节**开头**（
      // 即上一个音的位置）。两者位置不同，所以得分两处画。
      const bool has_repeat_end = ended_measure->repeat_to >= 0;
      const bool has_repeat_begin = ended_measure->repeat_from >= 0;
      if (has_repeat_end) {
        // 终止记号 = 细线 + 粗线 + 两小点（朝内）
        canvas.fill_rect(st::math::Rect{x - thickness * 2.6f, bar_top, thickness, bar_h},
                         st::raster::Paint::solid(color_bar_));
        canvas.fill_rect(st::math::Rect{x, bar_top, thickness * 2.0f, bar_h},
                         st::raster::Paint::solid(color_bar_));
        const float dot_r = std::max(1.0f, em * 0.055f);
        canvas.fill_circle(st::math::Point{x - thickness * 1.6f, bar_top + bar_h * 0.32f}, dot_r,
                           st::raster::Paint::solid(color_bar_));
        canvas.fill_circle(st::math::Point{x - thickness * 1.6f, bar_top + bar_h * 0.68f}, dot_r,
                           st::raster::Paint::solid(color_bar_));
      } else {
        canvas.fill_rect(st::math::Rect{x, bar_top, thickness, bar_h},
                         st::raster::Paint::solid(color_bar_));
      }

      // `|:` 画在本小节**开头**（= 该音格的左缘再往左一点）。
      //
      // 坐标不能直接用 `placed.box.x`——那是**格位左缘**，而数字是居中的，
      // 所以格左缘与数字之间还有一段空隙，双线画在那里会**贴住甚至盖住数字**
      // （实测：`|:` 的两根线压在了 “3” 上）。
      // 正确位置是“小节线应该所在的槽位”（与 `|` 同一个 x 几何），即左缘再减半槽。
      // `|:` 画在该小节**首音的左侧**（不是末音——末音的小节线是 `|:` 的另一端）。
      //
      // 为何要绕到“首音”：本循环遍历的是每个小节的**末音**（小节线画在末音右侧）。
      // 而反复起记号在**小节开头**，位置相差一整小节——直接拿 `placed.box.x`
      // 会画到末音那里（实测：双线叠在数字上）。
      if (has_repeat_begin) {
        // 找该小节的首音格位（`ended_measure->first`）。
        float begin_x = bounds_.x + placed.box.x - kBarSlotEm * em * 0.5f - scroll_x_;
        for (const auto& other : placed_) {
          if (other.index == ended_measure->first) {
            begin_x = bounds_.x + other.box.x - kBarSlotEm * em * 0.5f - scroll_x_;
            break;
          }
        }
        canvas.fill_rect(st::math::Rect{begin_x - thickness * 2.0f, bar_top, thickness * 2.0f, bar_h},
                         st::raster::Paint::solid(color_bar_));
        canvas.fill_rect(st::math::Rect{begin_x + thickness * 0.8f, bar_top, thickness, bar_h},
                         st::raster::Paint::solid(color_bar_));
        const float dot_r = std::max(1.0f, em * 0.055f);
        canvas.fill_circle(st::math::Point{begin_x + thickness * 2.6f, bar_top + bar_h * 0.32f}, dot_r,
                           st::raster::Paint::solid(color_bar_));
        canvas.fill_circle(st::math::Point{begin_x + thickness * 2.6f, bar_top + bar_h * 0.68f}, dot_r,
                           st::raster::Paint::solid(color_bar_));
      }
    }
    // —— 结尾括号（`1.` / `2.`） ——
    //
    // 画在数字行**上方**的一道横线 + 左端短竖线，左端标数字。
    //
    // 为何要画：反复段的「第一遍结尾」与「第二遍结尾」是**不同的音乐**，
    // 不标出来读者会以为这一段该连起来奏。
    // 早先只支持演奏而不画记号的代价：听感对了但谱面看不懂。
    for (const auto& measure : measures) {
      if (measure.ending_number <= 0) continue;
      // 该小节的音符是否在本行
      bool in_this_line = false;
      for (const auto& placed : placed_) {
        if (placed.line != static_cast<int>(line_index)) continue;
        if (placed.index >= measure.first && placed.index < measure.first + measure.count) {
          in_this_line = true;
          break;
        }
      }
      if (!in_this_line) continue;

      // 找首音与末音的格位
      float left_x = 0.0f;
      float right_x = 0.0f;
      bool got_left = false;
      bool got_right = false;
      for (const auto& placed : placed_) {
        if (placed.line != static_cast<int>(line_index)) continue;
        if (placed.index == measure.first) {
          left_x = bounds_.x + placed.box.x - kBarSlotEm * em * 0.5f - scroll_x_;
          got_left = true;
        }
        if (placed.index + 1U == measure.first + measure.count) {
          right_x =
              bounds_.x + placed.box.x + placed.box.width + kBarSlotEm * em * 0.5f - scroll_x_;
          got_right = true;
        }
      }
      if (!got_left || !got_right) continue;

      const float bracket_y = digit_top - em * 0.42f;
      const float bracket_h = em * 0.20f;
      const float bracket_t = std::max(1.0f, em * kBarThicknessEm);
      // 横线
      canvas.fill_rect(st::math::Rect{left_x, bracket_y, right_x - left_x, bracket_t},
                       st::raster::Paint::solid(color_bar_));
      // 左端短竖
      canvas.fill_rect(st::math::Rect{left_x, bracket_y, bracket_t, bracket_h},
                       st::raster::Paint::solid(color_bar_));

      // 括号上标数字（`1.` / `2.`）。
      //
      // 没有它的话括号只是一个空白方框：“两个框”本身说明不了哪个是第一遍、
      // 哪个是第二遍，而这两个结尾是**不同的音乐**。
      if (measure.ending_number > 0) {
        const auto label = std::format("{}", measure.ending_number);
        const float size = paint_style_.lyric_font * 0.92f;
        text->draw(canvas, label, st::math::Point{left_x + bracket_t * 1.6f, bracket_y - size},
                   size, color_bar_);
      }
    }
  }
  canvas.pop_clip();
}

}  // namespace jianpu
