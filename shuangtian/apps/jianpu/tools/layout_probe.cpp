// 谱面排版量尺：把静态谱面渲染成 PNG，并打印几何量（供与参考图逐项对照）。
//
// ## 为什么要有它（而不是靠看截图）
//
// 「布局像不像原谱」是一个**可量的**问题：格距/行距/字号比例/行右缘对齐/
// 每行小节数——这些都能从像素里读出来。靠肉眼比较两张图，只能得到
// “感觉密了/稀了”，改一版再感觉一次，永远收敛不到原谱那种排布。
//
// 本工具的输出有两半：
//   ① PNG（给人看、也可再进像素量尺）；
//   ② 几何数字（格距、行顶、每行几个小节、右缘 x）——与参考图同一口径。
//
// 参考图的实测口径（2356×1077 的位图，数字字符高 19px）：
//   · 每行**填满宽度**（右缘全部对齐在 2299px），每行 14~30 小节不等
//   · 系统间距 ≈ 133px = 7.0 × 数字高
//   · 歌词行基线在数字基线下方 ≈ 65px = 3.4 × 数字高
//   · 歌词**按音节居中于本音**（偏移 ±4px）
//
// 用法：jianpu_layout_probe <score.json> <out.png> [宽度] [高度]

#include <cstdio>
#include <string>

#include "score.hpp"
#include "score_view.hpp"
#include "st/app/text_port_adapter.hpp"
#include "st/codec/png.hpp"
#include "st/core/fs.hpp"
#include "st/raster/canvas.hpp"
#include "st/text/text.hpp"
#include "st/ui/core/ui_root.hpp"
#include "st/ui/style/builtin_themes.hpp"

auto main(int argc, char** argv) -> int {
  const std::string score_path = argc > 1 ? argv[1] : "apps/jianpu/assets/score.json";
  const std::string output = argc > 2 ? argv[2] : "layout.png";
  const int width = argc > 3 ? std::atoi(argv[3]) : 1280;
  const int height = argc > 4 ? std::atoi(argv[4]) : 720;

  const auto loaded = jianpu::Score::load(score_path);
  if (!loaded) {
    std::printf("载入失败: %s\n", loaded.error().to_string().c_str());
    return 1;
  }

  st::ui::UiRoot root;
  root.set_viewport(st::math::Size{static_cast<float>(width), static_cast<float>(height)});
  root.set_theme(st::ui::builtin_theme("light").value_or(st::ui::Theme{}));
  auto stack = st::text::FontStack::system_default();
  if (!stack) {
    std::printf("字体装载失败\n");
    return 2;
  }
  st::text::TextRenderer renderer(*stack, 1.0f);
  auto port = st::app::make_text_port(renderer);
  root.set_text_port(port.get());

  auto view = std::make_unique<jianpu::ScoreView>();
  view->set_score(*loaded);
  // 用 `ScoreStyle` 的**默认值**（不要硬编码字号——探针一旦与默认值脱节，
  // 它量到的就不是应用实际渲染的东西，那种“量尺与应用不一致”会让所有结论失真）。
  jianpu::ScoreStyle style{};
  view->set_score_style(style);
  view->set_lyric_verses(2);
  view->style().width = static_cast<float>(width);
  view->style().height = static_cast<float>(height);
  auto* view_ptr = view.get();
  root.set_content(std::move(view));

  root.mark_dirty_all();
  auto canvas = st::raster::Canvas::for_logical_size(width, height, 1.0f);
  canvas.clear(st::math::Color{255, 255, 255, 255});
  root.paint_frame(canvas);
  root.clear_dirty();

  // 存 PNG（`codec/png` 的 png_write_file；Canvas 自身没有 save_png）
  {
    st::codec::PngImage image{};
    image.width = static_cast<std::uint32_t>(canvas.physical_width());
    image.height = static_cast<std::uint32_t>(canvas.physical_height());
    const auto rgba = canvas.to_rgba8();
    image.rgba.assign(rgba.begin(), rgba.end());
    if (const auto written = st::codec::png_write_file(output, image); !written) {
      std::printf("写图失败: %s\n", written.error().to_string().c_str());
    } else {
      std::printf("已存：%s（%dx%d）\n", output.c_str(), width, height);
    }
  }

  // ── 几何量 ──
  const auto& placed = view_ptr->placed_notes();
  const auto lines = loaded->lines();
  std::printf("\n谱行数：%zu（原谱系统数）\n", lines.size());
  std::printf("音符数：%zu\n", placed.size());

  // 每行：音符数、x 起止、右缘
  if (!placed.empty()) {
    std::printf("\n%-4s %-6s %-8s %-8s %-8s\n", "行", "音符", "x起", "x止", "右缘");
    std::size_t i = 0;
    int line = 0;
    while (i < placed.size()) {
      const int cur_line = placed[i].line;
      float x0 = placed[i].box.x;
      float x1 = placed[i].box.x + placed[i].box.width;
      std::size_t n = 0;
      while (i < placed.size() && placed[i].line == cur_line) {
        x1 = placed[i].box.x + placed[i].box.width;
        ++n;
        ++i;
      }
      std::printf("%-4d %-6zu %-8.1f %-8.1f %-8.1f\n", ++line, n, static_cast<double>(x0),
                  static_cast<double>(x1), static_cast<double>(x1));
    }
  }

  // 诊断：前几个音的"数字中心 vs 歌词中心"
  {
    const auto& view_ref = *view_ptr;
    (void)view_ref;
    std::printf("\n前 8 个音的布局（内容坐标；数字中心 / 格宽）:\n");
    for (const auto& p : placed) {
      if (p.index >= 8U) break;
      std::printf("  音%-3zu x=%-7.1f 宽=%-6.1f 行%d\n", p.index,
                  static_cast<double>(p.box.x), static_cast<double>(p.box.width), p.line);
    }
  }
  std::printf("\n内容宽 %.1f / 视口宽 %d → %s\n", static_cast<double>(view_ptr->content_width()),
              width,
              view_ptr->content_width() > static_cast<float>(width) + 0.5f ? "溢出（需横向滚动）"
                                                                           : "内联");
  std::printf("内容高 %.1f\n", static_cast<double>(view_ptr->content_height()));
  return 0;
}
