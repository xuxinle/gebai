// **编辑器绘制不得越过自己的 `bounds_`**。
//
// 守的真实缺陷（2026-12-18，用户两次指出"行号和背景色超出"）：
// 差异视图上下跳转后，行号槽与行背景色被画到**工具栏带子**上，
// 一条条横向色带压住 `+5 −24 ↑ ↓ 2/5`。
//
// ## 根因是判据基准用错，而不是"忘了裁剪"
//
// `paint_content` 里三层横带（差异行底色 / 当前行底纹 / 行间分隔线）都用
// `text_top` 当上界：
//
//     if (band_y + line_height < text_top || ...) continue;
//                            ^^^^^^^^ text_top = bounds_.y + kEditorInsetY
//
// 而 `band_y = text_top + row.y - scroll_.y`，**滚动后它可以小于 `bounds_.y`**。
// 判据只拦"小于 text_top"，于是 `bounds_.y ~ text_top` 这 6~8px 成了盲区，
// 色带从那里一路画上去。行号槽更彻底：`rect.y = text_top - scroll_.y`
// 但高度仍取 `bounds_.height`，而且**完全没有裁剪**。
//
// ## 为什么这条必须靠像素断言
//
// 形态错：`bounds`、`visible_lines`、`scroll_y`、行号文本全都正常
// （属性面是绿的），只有截图能看见越界。数据断言抓不到它。
//
// ## 判据
//
// 把编辑器画进一张比它大的画布，编辑器矩形**之外**必须与背景逐像素相同
// （容抗锯齿 ±1px 外扩）。

#include <string>

#include "st/math/color.hpp"
#include "st/raster/canvas.hpp"
#include "st/test/test.hpp"
#include "st/ui/components/editor/code_editor.hpp"
#include "st/ui/style/theme.hpp"

namespace {

using st::math::Color;
using st::raster::Canvas;

inline constexpr int kCanvasW = 420;
inline constexpr int kCanvasH = 320;

// 编辑器放在画布**中间**，四周留出可检测的余量
inline constexpr float kEditorX = 40.0F;
inline constexpr float kEditorY = 60.0F;
inline constexpr float kEditorW = 340.0F;
inline constexpr float kEditorH = 200.0F;

auto make_text(std::size_t count) -> std::string {
  std::string text;
  for (std::size_t i = 0; i < count; ++i) {
    text += "LINE_";
    text += std::to_string(i);
    text += "  some content here\n";
  }
  return text;
}

/// 造好、布局好、并**塞满差异标记**的编辑器。
///
/// 差异标记是关键：越界的那几层正是"差异行底色 / 当前行底纹 / 行间分隔线"，
/// 没有 marks 就复现不出原缺陷（正文文字本来就在裁剪内，不越界）。
void prepare(st::ui::CodeEditor& editor) {
  editor.set_text(make_text(400));

  // 每行都标成差异行 ⇒ 底纹铺满整个可视区，最容易撞出越界
  st::ui::LineMarkData mark;
  mark.kind = st::ui::LineMarkKind::Modified;
  for (std::size_t i = 1; i <= 400; ++i) {
    editor.set_line_mark(i, mark);
  }
  // 每 10 行一条分隔线 ⇒ 同时覆盖"行间分隔线"那条越界路径
  std::vector<st::ui::CodeEditor::LineSeparator> separators;
  for (std::size_t i = 10; i < 400; i += 10) {
    separators.push_back(st::ui::CodeEditor::LineSeparator{
        .before_line = i, .color = 0x66CC88FFU, .missing_lines = 1});
  }
  editor.set_line_separators(std::move(separators));

  const auto theme = st::ui::Theme::dark();
  const st::ui::RenderContext context{theme, nullptr, 0.0};
  editor.apply_theme(theme);
  editor.measure(context, st::ui::Constraints{kEditorW, kEditorH});
  editor.arrange(context, st::math::Rect{kEditorX, kEditorY, kEditorW, kEditorH});
}

/// 把编辑器画到画布上，返回画布。
auto render(float scroll_y) -> Canvas {
  Canvas canvas = Canvas::for_logical_size(kCanvasW, kCanvasH, 1.0F);
  const Color background = Color::rgb(0x10, 0x10, 0x14);
  canvas.clear(background);

  st::ui::CodeEditor editor;
  prepare(editor);
  editor.set_scroll_offset(st::math::Point{0.0F, scroll_y});

  const auto theme = st::ui::Theme::dark();
  const st::ui::RenderContext context{theme, nullptr, 0.0};
  editor.paint_impl(context, canvas);
  return canvas;
}

/// 统计"编辑器矩形之外"与背景不同的像素数（外扩 1px 容抗锯齿）。
auto pixels_outside_bounds(const Canvas& canvas, const Color& background) -> std::size_t {
  // ## 不 inflate
  //
  // 曾用 `.inflate(1.0F)` "容抗锯齿"——那是**量尺错误**：真实越界量只有 3px
  // （`text_top - scroll_.y` 落到 `bounds_.y` 之上的距离），1px 外扩虽没吃掉它，
  // 但把判据搞成了"到底几像素算越界"的模糊地带。编辑器是矩形即世界的组件，
  // 矩形外**一像素都不该有**，容差就是 0。
  const auto box = canvas.to_physical(
      st::math::Rect{kEditorX, kEditorY, kEditorW, kEditorH});
  std::size_t bad = 0;
  for (int y = 0; y < canvas.physical_height(); ++y) {
    for (int x = 0; x < canvas.physical_width(); ++x) {
      const bool inside = x >= box.x && x < box.right() && y >= box.y && y < box.bottom();
      if (inside) {
        continue;
      }
      if (canvas.pixel_at(x, y) != background) {
        ++bad;
      }
    }
  }
  return bad;
}

inline constexpr Color kBackground = Color::rgb(0x10, 0x10, 0x14);

}  // namespace

// 核心判据：无论滚到哪里，编辑器都只在自身矩形内落像素。
//
// 覆盖 0（贴顶）、中间若干档、以及**贴底**——贴底那档最容易暴露
// "`text_top - scroll_.y + bounds_.height` 超出矩形下边"的问题。
ST_TEST(code_editor_never_paints_outside_its_bounds) {
  // ## 滚动量必须**不是行高的整数倍**
  //
  // 这是复现原缺陷的关键：缺陷是"首行只露出一半时，`band_y` 落到
  // `bounds_.y` 之上那 6~8px 盲区"。若滚动量恰好是整行，首行完整贴顶，
  // `band_y == text_top`，判据拦得住，缺陷不显形——测试就成了恒绿。
  //
  // 实测行高 ≈ 18.2px，所以取 9 / 27 / 45…（半行偏移）+ 各种零头。
  for (const float scroll : {0.0F, 9.0F, 27.0F, 45.0F, 100.0F, 1000.0F,
                             3003.0F, 5009.0F, 5118.0F, 7000.0F}) {
    const Canvas canvas = render(scroll);
    const std::size_t outside = pixels_outside_bounds(canvas, kBackground);
    // 一像素都不许有：编辑器是"自身矩形即全部世界"的组件
    ST_CHECK_EQ(outside, 0U);
  }
}

// 差异行底色必须真的画在矩形**内**（别修成"全裁掉了、什么都不画"）。
//
// 这条与上一条是一对：上一条防越界，这条防"裁过头"。
ST_TEST(code_editor_draws_diff_bands_inside_bounds) {
  const Canvas canvas = render(1000.0F);

  // 在编辑器矩形内取一片区域，统计与背景不同的像素——必须**有**内容
  const auto box = canvas.to_physical(
      st::math::Rect{kEditorX + 2.0F, kEditorY + 2.0F, kEditorW - 4.0F, kEditorH - 4.0F});
  std::size_t painted = 0;
  for (int y = box.y; y < box.bottom(); ++y) {
    for (int x = box.x; x < box.right(); ++x) {
      if (canvas.pixel_at(x, y) != kBackground) {
        ++painted;
      }
    }
  }
  ST_CHECK(painted > 0U);
}
