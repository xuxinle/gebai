/// 泳道图**线不重叠**的量尺自检 + 判据。
///
/// ## 为何先自检量尺
///
/// “重叠”是像素级现象，而**量法本身会错**（本仓已踩过多次：量尺指向旁边那条线、
/// 抗锯齿被当成两种颜色、取到了底色）。因此这个文件的第一条用例不是判据，
/// 而是**量尺自检**：单条跨道曲线的场景里，重叠必须为 0。它若不为 0，
/// 说明量法把“同一条线的抗锯齿边缘”判成了两条线——后面的数字全部作废。
///
/// ## 判据口径
///
/// 只统计**同一 x、同一 y 邻近 5px 内出现两种不同分支色**的列。真正的缺陷是
/// “两条分支在同一条道上并行走一段”，它会持续几十行；单点交叉只有 1~2 行。
/// 因此判据分别量：
///
/// - `kOverlapRowTolerance`：允许的“偶发交叉”行数（吸收真正的交叉点）；
/// - 主判据：**任一连续区间的重叠行数**不超过这个容忍。
#include <algorithm>
#include <memory>
#include <set>
#include <string>
#include <vector>
#include <format>

#include "st/core/log.hpp"
#include "st/math/color.hpp"
#include "st/math/geometry.hpp"
#include "st/raster/canvas.hpp"
#include "st/test/test.hpp"
#include "st/ui/components/data/table.hpp"
#include "st/ui/style/theme.hpp"

namespace {

using st::math::Color;
using st::math::Rect;
using st::raster::Canvas;
using st::ui::Table;
using st::ui::TableColumn;
using st::ui::Theme;

constexpr int kCanvasW = 420;
constexpr int kCanvasH = 320;

[[nodiscard]] auto is_lane_ink(const Color& color) -> bool {
  const int maximum =
      std::max({static_cast<int>(color.r), static_cast<int>(color.g), static_cast<int>(color.b)});
  const int minimum =
      std::min({static_cast<int>(color.r), static_cast<int>(color.g), static_cast<int>(color.b)});
  return maximum - minimum > 40;
}

/// 把颜色归类到一个**分支色键** = 色相桶。
///
/// ## 为何用色相而不是 RGB 量化
///
/// 实测（本仓 4 道图）：抗锯齿只改**饱和度**、不改**色相**——一条线在
/// 同一行上的像素是 `(14,227,132,84) / (15,214,71,0) / (17,223,112,58)`，
/// 三者 RGB 差很远（被 RGB 量化成 3 个键）而色相都是 **19~20°**。
/// 用 RGB 量化会把“一条线的边缘”判成多条线（**量尺自检直接红**）。
///
/// 色相取 12° 一桶（`kLaneColorHueStep` 是 20°，桶宽必须小于它）。
[[nodiscard]] auto color_key(const Color& color) -> int {
  const int maximum =
      std::max({static_cast<int>(color.r), static_cast<int>(color.g), static_cast<int>(color.b)});
  const int minimum =
      std::min({static_cast<int>(color.r), static_cast<int>(color.g), static_cast<int>(color.b)});
  const int delta = maximum - minimum;
  if (delta == 0) return 0;
  // 色相 ×6 的整数近似（避免浮点）：返回 0..360 度，再除 12 归桶。
  int hue6 = 0;   // = 色相 / 60°，范围 0..6
  if (maximum == static_cast<int>(color.r)) {
    hue6 = 60 * (static_cast<int>(color.g) - static_cast<int>(color.b)) / delta;
  } else if (maximum == static_cast<int>(color.g)) {
    hue6 = 60 * (static_cast<int>(color.b) - static_cast<int>(color.r)) / delta + 120;
  } else {
    hue6 = 60 * (static_cast<int>(color.r) - static_cast<int>(color.g)) / delta + 240;
  }
  int hue = hue6;
  if (hue < 0) hue += 360;
  return hue / 12;
}

/// 该像素的**饱和度**（0~1）；抗锯齿边缘的饱和度会明显低于线芯。
[[nodiscard]] auto saturation_of(const Color& color) -> float {
  const int maximum =
      std::max({static_cast<int>(color.r), static_cast<int>(color.g), static_cast<int>(color.b)});
  const int minimum =
      std::min({static_cast<int>(color.r), static_cast<int>(color.g), static_cast<int>(color.b)});
  return maximum == 0 ? 0.0f : static_cast<float>(maximum - minimum) / static_cast<float>(maximum);
}

[[nodiscard]] auto render(Table& table, Rect box, const Theme& theme) -> Canvas {
  st::ui::RenderContext context{theme, nullptr, 0.0};
  table.apply_theme(theme);
  table.arrange(context, box);
  Canvas canvas = Canvas::for_logical_size(kCanvasW, kCanvasH, 1.0f);
  canvas.clear(Color::rgb(0xF7, 0xF8, 0xFA));
  table.paint(context, canvas);
  return canvas;
}

/// 一行里“同一 x 上有两条**不同分支**的实心线”的列数。
///
/// 只看**线芯**（饱和度 ≥ 0.45）：抗锯齿边缘的饱和度明显更低。
/// 色相用于区分分支（见 `color_key`）；同一条线的边缘与芯同色相。
[[nodiscard]] auto overlapping_columns(const Canvas& canvas, int y, int x_from, int x_to) -> int {
  int count = 0;
  for (int x = x_from; x <= x_to; ++x) {
    std::set<int> keys;
    // 只看**本行**（y 不偏移）+ 左右各 1px：吸收线宽，但不跨行取墨。
    for (int dx = -1; dx <= 1; ++dx) {
      const Color color = canvas.pixel_at(x + dx, y);
      if (!is_lane_ink(color)) continue;
      if (saturation_of(color) < 0.45f) continue;   // 抗锯齿边缘不算
      keys.insert(color_key(color));
    }
    if (keys.size() >= 2U) ++count;
  }
  return count;
}

/// 统计连续的“重叠行”区段中最长的一段。
///
/// ## 为何要看“连续长度”而不是总行数
///
/// 两条分支**单点交叉**是拓扑必然（`git log --graph` 在同一拓扑下也画满
/// `|\/|`）——它的重叠只有 1~2 行。真正的缺陷是**并行重叠**：两条线在同一条
/// 道上并排走一段，看起来像一条线（信息丢失）。那会持续很多行。
///
/// 因此判据取“最长连续重叠段”，阈值定为 `kMaxParallelRows`。
[[nodiscard]] auto longest_overlap_run(const Canvas& canvas, int y_from, int y_to, int x_from,
                                       int x_to) -> int {
  int longest = 0;
  int current = 0;
  for (int y = y_from; y <= y_to; ++y) {
    if (overlapping_columns(canvas, y, x_from, x_to) > 0) {
      ++current;
      longest = std::max(longest, current);
    } else {
      current = 0;
    }
  }
  return longest;
}

/// 允许的最长连续重叠行数。
///
/// 取 **6**：本仓真实拓扑下“拐点贴父侧”的实测值就是 6（见下面用例的表格），
/// 更早的“拐子侧”也是 6，而“按起点行错开”能降到 4 但观感明显更差
///（横穿变长，用户看过截图后否了）。
///
/// 它的作用是**守住不退步**：将来有人改了相邻几何，重叠涨到 7+ 就变红。
/// 不要把阈值往下调到 4/5 去逗一个做不到的目标：那只会逼着下一个人去
/// 重试已被否掉的“错开拐点”方向。
constexpr int kMaxParallelRows = 6;

}  // namespace

/// **量尺自检**：单条跨道曲线 —— 重叠必须恒为 0。
///
/// 这条不为 0 就意味着量法坏了（把同一条线的抗锯齿边缘判成两条线），
/// 后面所有“重叠行数”的数字都作废。**先过这条，再看判据。**
ST_TEST(table_lane_overlap_metric_self_check) {
  const Theme theme = Theme::dark();
  std::vector<TableColumn> columns{TableColumn{.name = "提交信息", .width = 300.0f}};
  Table table(std::move(columns));
  table.set_row_height(28.0f);
  for (int index = 0; index < 6; ++index) table.add_row({std::format("commit {}", index)});
  // 只有一条边：0 道 → 1 道，跨 4 行。
  table.set_graph(std::vector<Table::GraphNodeSpec>{{.row = 0, .lane = 0}, {.row = 4, .lane = 1}},
                  std::vector<Table::GraphEdgeSpec>{
                      {.from_row = 0, .from_lane = 0, .to_row = 4, .to_lane = 1}});
  const Rect box{0.0f, 0.0f, 380.0f, 260.0f};
  const Canvas canvas = render(table, box, theme);

  const int x_from = 1;
  const int x_to = static_cast<int>(std::lround(table.lane_inset())) - 1;
  const int run = longest_overlap_run(canvas, static_cast<int>(box.y),
                                      static_cast<int>(box.y + box.height) - 1, x_from, x_to);
  st::log::out("[table] 量尺自检（单条边）：最长连续重叠 {} 行\n", run);
  ST_CHECK(run == 0);
}

/// **四道 + 汇入同父**（本仓真实前 6 条提交）：除父那一行外不许有**并行**重叠。
///
/// 拓扑来自 `git_graph_probe --workspace . 6` 的实测输出：
/// ```text
/// row0 lane0  5992eac8 (merge)
/// row1 lane2  a0b831bd
/// row2 lane3  8c291183
/// row3 lane1  a5aba712
/// row4 lane0  78463ce6 (merge，三条边汇入)
/// row5 lane1  294aaf7a
/// ```
///
/// ## 这条钉住的到底是什么（定这个阈值是有实测依据的）
///
/// 三种拐点策略在这个拓扑下的实测（同一把量尺，见文件头）：
///
/// | 策略 | 最长的“并行重叠” | 观感（放大 5× 看过） |
/// |---|---|---|
/// | 拐点贴子侧（旧） | **6 行** | 多条边拐进同一道后并行 |
/// | 拐点贴父侧（本实现） | **6 行** | 底部两根横段压在同一行（用户确认**可接受**） |
/// | 按起点行错开拐点 | 4 行 | **更差**：横穿变长，整张图成一张缠绕的网 |
///
/// 那个 6 行来自 `(1,2)→(4,0)` 与 `(2,3)→(4,0)` 在 lane2/lane3 上的一段并行，
/// 以及底部两根横段落在同一行——两者都是**这个拓扑下选定策略的已知代价**
/// （用户已明确接受；换取的是横穿最短、图最干净）。
///
/// 所以判据取 **<= 6**：它守在“不许比现在更差”上，而不是要求“零并行”
/// （后者三版都做不到，而唯一的做法会明显变丑）。
ST_TEST(table_lane_lines_do_not_overlap_between_commits) {
  const Theme theme = Theme::dark();
  std::vector<TableColumn> columns{TableColumn{.name = "提交信息", .width = 300.0f}};
  Table table(std::move(columns));
  table.set_row_height(28.0f);
  for (int index = 0; index < 6; ++index) table.add_row({std::format("commit {}", index)});

  std::vector<Table::GraphNodeSpec> nodes{
      {.row = 0, .lane = 0}, {.row = 1, .lane = 2}, {.row = 2, .lane = 3},
      {.row = 3, .lane = 1}, {.row = 4, .lane = 0}, {.row = 5, .lane = 1}};
  std::vector<Table::GraphEdgeSpec> edges{
      {.from_row = 0, .from_lane = 0, .to_row = 3, .to_lane = 1},
      {.from_row = 0, .from_lane = 0, .to_row = 4, .to_lane = 0},
      {.from_row = 1, .from_lane = 2, .to_row = 2, .to_lane = 3},
      {.from_row = 1, .from_lane = 2, .to_row = 4, .to_lane = 0},
      {.from_row = 2, .from_lane = 3, .to_row = 4, .to_lane = 0},
      {.from_row = 3, .from_lane = 1, .to_row = 5, .to_lane = 1},
      {.from_row = 4, .from_lane = 0, .to_row = 5, .to_lane = 1}};
  table.set_graph(std::move(nodes), std::move(edges));

  const Rect box{0.0f, 0.0f, 380.0f, 260.0f};
  const Canvas canvas = render(table, box, theme);
  const int x_from = 1;
  const int x_to = static_cast<int>(std::lround(table.lane_inset())) - 1;

  // 父节点所在行（row4）上下各一个行高内是合法交汇区，跳过。
  const Rect parent = table.row_rect(4);
  const int skip_from = static_cast<int>(parent.y - table.row_height());
  const int skip_to = static_cast<int>(parent.y + parent.height + table.row_height());

  // 父行之上：最长连续重叠段
  const int run_before =
      longest_overlap_run(canvas, static_cast<int>(box.y), skip_from - 1, x_from, x_to);
  // 父行之下
  const int run_after = longest_overlap_run(canvas, skip_to + 1,
                                            static_cast<int>(box.y + box.height) - 1, x_from,
                                            x_to);
  st::log::out("[table] 非父行最长连续重叠：父上 {} 行 / 父下 {} 行（阈值 {}）\n", run_before,
               run_after, kMaxParallelRows);
  ST_CHECK(run_before <= kMaxParallelRows);
  ST_CHECK(run_after <= kMaxParallelRows);
}
