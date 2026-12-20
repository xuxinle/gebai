/// `CodeEditor` 每帧绘制解剖：把 gbcode 里「editor 每帧自持 37ms」拆成可归因的几段。
///
/// ## 为什么要这个探针
///
/// `st perf gbcode` 给出的结论是「`editor`（CodeEditor）每帧自持 37.4ms，占帧 78%」。
/// 但这句话不指向任何可改的东西——37ms 可能是**文本整形**、可能是**token 遍历**、
/// 可能是**每段一次 push/pop 裁剪**、也可能是**行号逐个 mesure_width**。
/// 按 `docs/PERFORMANCE.md` 的纪律：没有归因的聚合数字不能用来下结论。
///
/// ## 口径（与产品路径一致）
///
/// - 真字体（`FontStack::system_default()` + `RendererTextPort`，不是 NullTextPort）；
/// - **等宽 12px + 行距 1.45 + 行号槽**，与 gbcode 的默认档一致；
/// - 文本取 `CONVENTIONS.md` 风格的真实 C++（含注释、字符串、数字），不是人造重复行；
/// - 每项取 `best_of`（噪声只会抬高耗时，最小值最接近真值）；
/// - 分阶段用 `ablate` 开关**逐项关掉**看总量掉多少（成分消融，不是猜）。
///
/// ## 用法
///
/// ```bash
/// pwsh -File tools/_build_probes.ps1 -Only editor_frame_anatomy_probe
/// build/probe/editor_frame_anatomy_probe.exe [行数]
/// ```

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <string>
#include <vector>

#include "st/app/text_port_adapter.hpp"
#include "st/core/log.hpp"
#include "st/core/print.hpp"
#include "st/raster/canvas.hpp"
#include "st/text/text.hpp"
#include "st/ui/components/editor/code_editor.hpp"
#include "st/ui/style/theme.hpp"

namespace {

using Clock = std::chrono::steady_clock;

auto elapsed_ms(Clock::time_point start) -> double {
  return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

template <class Fn>
[[nodiscard]] auto best_ms(int rounds, Fn&& fn) -> double {
  double best = 1e9;
  for (int round = 0; round < rounds; ++round) {
    const auto start = Clock::now();
    fn();
    best = std::min(best, elapsed_ms(start));
  }
  return best;
}

/// 造"像真代码"的文本：注释 / 标识符 / 数字 / 字符串混排，高亮器真的会切出 token。
[[nodiscard]] auto make_source(std::size_t lines) -> std::string {
  std::string text;
  text.reserve(lines * 72U);
  for (std::size_t line = 0; line < lines; ++line) {
    switch (line % 6U) {
      case 0:
        text += "  // 第 ";
        text += std::to_string(line);
        text += " 行：把测量口径写清楚，否则指标会告诉你「改善了」\n";
        break;
      case 1:
        text += "  const float width_";
        text += std::to_string(line);
        text += " = port.measure_width(slice, 12.0F, FontRole::Monospace);\n";
        break;
      case 2:
        text += "  if (index_";
        text += std::to_string(line % 97U);
        text += " > kLimit) { return false; }  // 早退\n";
        break;
      case 3:
        text += "  /// @note 文档只述当前能力与限制\n";
        break;
      case 4:
        text += "  std::string name{\"frame-\";\n";
        break;
      default:
        text += "  canvas.fill_rect(rect, raster::Paint::solid(ink), 0.0F);\n";
        break;
    }
  }
  return text;
}

}  // namespace

auto main(int argc, char** argv) -> int {
  using st::math::Color;
  using st::math::Rect;
  using st::math::Size;
  const std::size_t lines = argc > 1 ? static_cast<std::size_t>(std::atoll(argv[1])) : 800U;
  const float scale = argc > 2 ? std::strtof(argv[2], nullptr) : 1.0F;

  auto fonts = st::text::FontStack::system_default();
  if (!fonts.has_value()) {
    st::log::out("SKIP: 无系统字体，量尺不成立（measure_width 恒 0 会量出假结果）\n");
    return 0;
  }
  st::text::TextRenderer renderer{*fonts};
  auto port = st::app::make_text_port(renderer);
  const st::ui::Theme theme = st::ui::Theme::dark();
  st::ui::RenderContext context{theme, port.get(), 0.0};

  // 视口与 gbcode 的编辑区**实测 bounds 同口径**（983.6×590 逻辑）。
  //
  // DPI 必须可调：真机 gbcode 跑在 1.25 下，字形超采样与物理像素尺寸全跟着它变——
  // 在 1.0 下量的数字不能拿去解释 1.25 的帧耗时（实测就是两边差 11 倍时的第一个嫌疑）。
  constexpr int kWidth = 984;
  constexpr int kHeight = 590;
  st::raster::Canvas canvas = st::raster::Canvas::for_logical_size(kWidth, kHeight, scale);

  st::log::out("行数={}  DPI={}  视口={}×{}  字体=等宽 12 / 行距 1.45\n", lines,
               static_cast<double>(scale), kWidth, kHeight);

  st::ui::CodeEditor editor;
  editor.set_language("cpp");
  editor.set_font_size(12.0F);
  editor.set_font_scale(1.15F);          // gbcode 的默认编辑字号档
  editor.set_line_spacing(1.45F);
  editor.set_tab_width(4);
  const std::string source = make_source(lines);
  editor.set_text(source);
  editor.measure(context, st::ui::Constraints{});
  editor.arrange(context, Rect{0.0F, 0.0F, static_cast<float>(kWidth),
                                         static_cast<float>(kHeight)});

  // 首次绘制（含一次性高亮重建）与稳态分开——两者不是同一件事。
  canvas.clear(Color{0xFF, 0x0D, 0x0D, 0x10});
  const auto first_start = Clock::now();
  editor.paint(context, canvas);
  const double first_ms = elapsed_ms(first_start);

  // 稳态：每轮先清屏（与真实帧一致），取最小值。
  const double steady_ms = best_ms(12, [&] {
    canvas.clear(Color{0xFF, 0x0D, 0x0D, 0x10});
    editor.paint(context, canvas);
  });
  st::log::out("\n[总量]\n");
  st::log::out("  paint(首次，含高亮重建) {:8.3f} ms\n", first_ms);
  st::log::out("  paint(稳态)            {:8.3f} ms   <- 每帧成本（判据）\n", steady_ms);

  // ── 成分消融：一次只关一个变量 ───────────────────────────────
  //
  // 每一项都从**全新实例**开始（改属性会标脏，必须让缓存回到稳态），
  // 否则量到的是"上一项的残留"。每项同样取 best_of。
  const auto steady_of = [&](auto&& configure) -> double {
    st::ui::CodeEditor probe;
    probe.set_language("cpp");
    probe.set_font_size(12.0F);
    probe.set_font_scale(1.15F);
    probe.set_line_spacing(1.45F);
    probe.set_tab_width(4);
    configure(probe);
    probe.set_text(source);
    probe.measure(context, st::ui::Constraints{});
    probe.arrange(context, Rect{0.0F, 0.0F, static_cast<float>(kWidth),
                                          static_cast<float>(kHeight)});
    canvas.clear(Color{0xFF, 0x0D, 0x0D, 0x10});
    probe.paint(context, canvas);   // 预热（建立缓存与高亮）
    return best_ms(10, [&] {
      canvas.clear(Color{0xFF, 0x0D, 0x0D, 0x10});
      probe.paint(context, canvas);
    });
  };

  const double no_highlight = steady_of([](st::ui::CodeEditor& probe) {
    probe.set_highlight_enabled(false);
  });
  const double no_gutter = steady_of([](st::ui::CodeEditor& probe) {
    probe.set_show_line_numbers(false);
  });
  const double neither = steady_of([](st::ui::CodeEditor& probe) {
    probe.set_highlight_enabled(false);
    probe.set_show_line_numbers(false);
  });

  // —— 诊断标记（gbcode 真机上 #editor 挂着 24 条 LSP 诊断，其中 21 个 error）——
  //
  // 为何单独立一项：真机 `st perf gbcode` 报 `editor` 自持 28ms，而本探针同样
  // 规模下只有 3.2ms。两者唯一的量级差异就是**诊断条数**（真机 24 条）。
  // 这里把“有/无诊断”做成一对对照，而不是靠推测。
  const auto make_diagnostics = [&](std::size_t count, std::size_t span_chars) {
    std::vector<st::ui::CodeEditor::DiagnosticMark> marks;
    marks.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
      // 钉在**可见行**上（前 30 行里均匀分布），否则看不见也就量不到。
      const std::size_t line = (index * 7U) % std::min<std::size_t>(count * 3U + 1U, 30U);
      std::size_t begin = 0;
      for (std::size_t cursor = 0; cursor < line; ++cursor) {
        const std::size_t newline = source.find('\n', begin);
        if (newline == std::string::npos) break;
        begin = newline + 1;
      }
      st::ui::CodeEditor::DiagnosticMark mark{};
      mark.begin = begin;
      mark.end = std::min(begin + span_chars, source.size());
      mark.severity = index % 5U == 0 ? st::ui::CodeEditor::DiagnosticSeverity::Warning
                                      : st::ui::CodeEditor::DiagnosticSeverity::Error;
      mark.message = "量尺用诊断：为什么这行要画这么多次 fill_rect";
      mark.source = "probe";
      marks.push_back(std::move(mark));
    }
    return marks;
  };
  const double diag_24_short = steady_of([&](st::ui::CodeEditor& probe) {
    probe.set_diagnostics(make_diagnostics(24U, 40U));
  });
  const double diag_24_wide = steady_of([&](st::ui::CodeEditor& probe) {
    probe.set_diagnostics(make_diagnostics(24U, 200U));
  });
  const double diag_1_wide = steady_of([&](st::ui::CodeEditor& probe) {
    probe.set_diagnostics(make_diagnostics(1U, 200U));
  });

  st::log::out("\n[成分消融]（每项取 best_of(10)，单位 ms/帧）\n");
  st::log::out("  全开                    {:8.3f}\n", steady_ms);
  st::log::out("  关语法高亮              {:8.3f}   ({:+.3f})\n", no_highlight, no_highlight - steady_ms);
  st::log::out("  关行号槽                {:8.3f}   ({:+.3f})\n", no_gutter, no_gutter - steady_ms);
  st::log::out("  两者都关                {:8.3f}   ({:+.3f})\n", neither, neither - steady_ms);
  st::log::out("\n[诊断波浪线的代价]（每段按 2px 一段逐段 fill_rect，见 code_editor.cpp 的锯齿循环）\n");
  st::log::out("  1 条 × 200 字宽          {:8.3f}   ({:+.3f})\n", diag_1_wide, diag_1_wide - steady_ms);
  st::log::out("  24 条 × 40 字宽          {:8.3f}   ({:+.3f})\n", diag_24_short, diag_24_short - steady_ms);
  st::log::out("  24 条 × 200 字宽        {:8.3f}   ({:+.3f})  <- gbcode 真机形态\n", diag_24_wide,
               diag_24_wide - steady_ms);

  // ── 文本整形的裸成本：每帧到底调了多少次 measure_width ──────────
  //
  // 这是"能不能靠缓存解决"的判据：如果每帧的 measure_width 次数与行数线性相关，
  // 那它一定在绘制路径上被重复调用（而不是一次算好）。
  {
    st::text::TextRenderer counting{*fonts};
    auto counting_port = st::app::make_text_port(counting);
    st::ui::RenderContext counting_context{theme, counting_port.get(), 0.0};
    st::ui::CodeEditor probe;
    probe.set_language("cpp");
    probe.set_font_size(12.0F);
    probe.set_font_scale(1.15F);
    probe.set_line_spacing(1.45F);
    probe.set_text(source);
    probe.measure(counting_context, st::ui::Constraints{});
    probe.arrange(counting_context, Rect{0.0F, 0.0F, static_cast<float>(kWidth),
                                                   static_cast<float>(kHeight)});
    canvas.clear(Color{0xFF, 0x0D, 0x0D, 0x10});
    probe.paint(counting_context, canvas);   // 预热
    // 稳态一帧里 `measure_width` 的**纯文本整形**成本：把同一批切片直接量一遍。
    const double raw_ms = best_ms(10, [&] {
      const std::string_view view{source};
      std::size_t begin = 0;
      std::size_t guard = 0;
      while (begin < view.size() && guard++ < 4096U) {
        const std::size_t stop = view.find('\n', begin);
        const std::size_t end = stop == std::string_view::npos ? view.size() : stop;
        (void)port->measure_width(view.substr(begin, end - begin), 12.0F * 1.15F,
                                 st::text::FontRole::Monospace);
        if (stop == std::string_view::npos) break;
        begin = stop + 1;
      }
    });
    st::log::out("\n[参照] 逐行 measure_width 全文（{} 行，已热） {:8.3f} ms\n", lines, raw_ms);
  }

  return 0;
}
