/// `TextArea` 全选高亮的**像素级**回归。
///
/// ## 钉的是什么（2026-12-02 实测的缺陷）
///
/// 全选（`Ctrl+A`）807 字的多行文本时，**只有最后一行**有蓝色高亮底，其余行看着像没选中。
///
/// 根因不在“有没有选区”（`selection` 是完整的 807 字），而在**每行高亮条的宽度算出 0**：
///
/// ```cpp
/// const math::Point tail = index_to_point(context, seg_to);   // ← 旧写法
/// const math::Rect band{head.x, head.y, std::max(tail.x - head.x, 1.0f), band_h};
/// ```
///
/// `seg_to` 在“选到行尾”时等于 `entry.end`，而 `entry.end` 也正是**下一行的 `begin`**；
/// `row_of()` 取“最后一个 `begin <= index` 的行”，于是它把行尾判到了下一行，
/// 返回的 `tail.x` 就是下一行行首的 x —— 与 `head.x` 相同，宽度为 0，
/// 经 `max(..., 1.0f)` 兜底后画成 1px。
///
/// 最后一行之所以“看起来对”，是因为它是最后一个段落，`seg_to < entry.end`，
/// `row_of` 仍落到本行，于是算出了真实宽度。
///
/// ## 为什么不靠属性面断言
///
/// 这类缺陷**属性全对、画面全错**（`selection` = 807 字，一行不少）。
/// 判据只能是像素：数一数“高亮色的行”有几行。

#include <cstdint>
#include <format>
#include <memory>
#include <string>
#include <vector>

#include "st/test/test.hpp"

#include "st/math/color.hpp"
#include "st/raster/canvas.hpp"
#include "st/ui/components/input/text_area.hpp"
#include "st/ui/dsl/dsl.hpp"
#include "st/ui/style/theme.hpp"

#include "tests/support/text_port_fixtures.hpp"

namespace {

using st::math::Color;

/// 画布底色（与主题无关的哨兵色：用来把“元素没画到的地方”与“画了的地方”分开）。
constexpr Color kCanvasBackground{0x10, 0x20, 0x30, 0xFF};

/// 一段多行文本（每行都够长，保证每行都会折行）。
[[nodiscard]] auto long_multiline() -> std::string {
  std::string text;
  for (int index = 0; index < 12; ++index) {
    text += std::format("第 {} 段：这是一段用于验证全选高亮的示例中文文本，mixed with words;", index + 1);
  }
  return text;
}

/// 统计“因选区而多出来的连续底色带”占了多少行。
///
/// ## 为何要“与无选区对比”
///
/// 第一版判据是“与画布底色差异大 = 高亮”，它把 TextArea 自己的**输入框底色**
/// 也数进来了——整片 160 行全报。高亮与框底色的具体值随主题变，判据不能写死，
/// 所以改成：同一份内容、同一个框画两次（有选区 / 无选区），逐像素比差额。
///
/// ## 为何不要求“整行宽”
///
/// 选区高亮只铺到**该行选中文字的末尾**（半行是最常见的情形：184/496 宽）。
/// 早期写成“超过 60% 行宽才算”时，正常的多行高亮被全判为 0 行——
/// 判据必须按“有连续一段足够长的色带”来认。
[[nodiscard]] auto highlight_only_rows(const st::raster::Canvas& with_selection,
                                       const st::raster::Canvas& without_selection) -> std::size_t {
  const auto a = with_selection.pixels();
  const auto b = without_selection.pixels();
  const int width = with_selection.width();
  const int height = with_selection.height();
  std::size_t rows = 0;
  for (int y = 0; y < height; ++y) {
    std::size_t run = 0;       // 当前连续差异段长度
    std::size_t longest = 0;   // 本行最长的一段
    for (int x = 0; x < width; ++x) {
      const std::size_t index = static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                                static_cast<std::size_t>(x);
      const bool differs =
          index < a.size() && index < b.size() && a[index] != b[index];
      run = differs ? run + 1 : 0;
      if (run > longest) longest = run;
    }
    // 连续 40px 以上的色带才算“这一行被选区底色铺过”：
    // 文字笔画只能造成断续的短差异段，而高亮是连续整段。
    if (longest >= 40) ++rows;
  }
  return rows;
}

/// 把一段文本画成一张“已布局好的 TextArea”画布（选区由调用方预设）。
[[nodiscard]] auto render_area(const std::string& text, bool select_all, int width, int height)
    -> st::raster::Canvas {
  auto area = std::make_unique<st::ui::TextArea>();
  area->set_text(text);
  if (select_all) area->set_selection(0, area->value().size());
  // 必须**聚焦**：`paint_content` 的选区高亮分支是 `if (usable && has_selection())`，
  // 而 `usable` 含“可见且未禁用”——这里靠 `UiRoot` 的焦点语义不好造，
  // 直接给 `set_focus` 公开入口不可用，所以用元素自身的可选状态。
  area->set_focused(true);
  area->style().width = static_cast<float>(width);
  area->style().height = static_cast<float>(height);
  // ## 必须有真实文本端口
  //
  // `RenderContext.text == nullptr` 时组件退化成 `NullTextPort`，所有宽度测量返回 0：
  // 行布局只算出 1 行、高亮宽度全是 0——这条测试就什么都测不到
  // （实测：没端口时 `diff_pixels` 只有 3）。
  st::test::FixedAdvanceTextPort port;
  const st::ui::RenderContext context{st::ui::Theme::dark(), &port, 0.0};
  area->measure(context, st::ui::Constraints{.max_width = static_cast<float>(width),
                                             .max_height = static_cast<float>(height),
                                             .available_width = static_cast<float>(width),
                                             .available_height = static_cast<float>(height)});
  area->arrange(context, st::math::Rect{0.0f, 0.0f, static_cast<float>(width),
                                        static_cast<float>(height)});
  // ## 全选后要把视图**滚回顶部**再取图
  //
  // 设选区会像打字一样把光标带到选区末端，于是 `scroll_` 停到文末——
  // 那时视口里只剩最后几行，测“每行都高亮”当然测不到（实测：只画出 row=17）。
  // 这里 `scroll_to(0)` 回到文首，视口内就是从第 0 行开始的连续多行。
  area->set_scroll_offset(0.0f);
  st::raster::Canvas canvas(width, height);
  canvas.clear(kCanvasBackground);
  area->paint(context, canvas);
  return canvas;
}

}  // namespace

/// 全选多行文本：**每一行可见行都该有高亮**，不能只有最后一行。
ST_TEST(textarea_select_all_highlights_every_visible_line) {
  const std::string text = long_multiline();
  const auto with_selection = render_area(text, /*select_all=*/true, 520, 160);
  const auto without_selection = render_area(text, /*select_all=*/false, 520, 160);
  const std::size_t rows = highlight_only_rows(with_selection, without_selection);
  if (rows < 4) {
    ST_FAIL(std::format(
        "全选后只有 {} 行因选区而变（应 >= 4 行可见行全部高亮）。"
        "这是「每行高亮宽度被算成 0」的旧缺陷形态——见本文件头",
        rows));
  }
}

/// 反向对照：**无选区时与有选区时除文字外无别的差异**——即上面那条不会因
/// “整块底板被错画”而假绿。
ST_TEST(textarea_selection_highlight_is_line_scoped_not_full_block) {
  const std::string text = long_multiline();
  const auto with_selection = render_area(text, /*select_all=*/true, 520, 160);
  const auto without_selection = render_area(text, /*select_all=*/false, 520, 160);
  const std::size_t rows = highlight_only_rows(with_selection, without_selection);
  // 高亮只该覆盖**有文字的行**，而框比内容高时底部会留空；全块铺满说明画错了。
  const std::size_t total_rows = 160;
  if (rows >= total_rows) {
    ST_FAIL(std::format("选区高亮铺满了整块 {} 行（应该只盖有文字的行）", total_rows));
  }
}
