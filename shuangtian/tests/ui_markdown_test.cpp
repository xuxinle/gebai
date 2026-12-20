#include "st/test/test.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>
#include <optional>

#include "st/core/fs.hpp"
#include "st/core/string.hpp"
#include "st/core/print.hpp"
#include "st/math/color.hpp"
#include "st/math/geometry.hpp"
#include "st/raster/canvas.hpp"
#include "st/ui/components/editor/markdown_view.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/style/theme.hpp"
#include "st/ui/core/ui_root.hpp"
#include "tests/support/text_port_fixtures.hpp"

// 测试在匿名命名空间内，`st::test::X` 得写全；用具名别名让用例读起来干净。
using st::test::ProportionalTextPort;

namespace {


[[nodiscard]] auto stub_port() -> const ProportionalTextPort& {
  static const ProportionalTextPort port;
  return port;
}

/// 画布尺寸（逻辑像素 = 物理像素，DPI 1.0）。
constexpr int kCanvasWidth{600};
constexpr int kCanvasHeight{400};

/// 含标题 / 段落 / 行内码 / 列表 / 任务项 / 引用 / 代码块 / 表格 / 分隔线的样本文档。
constexpr std::string_view kSample = R"MD(# 霜天 Markdown 视图

段落文本，含 **加粗**、`code`、[链接](https://example.com) 与中文标点，以及换行折行的长句子用来触发折行。

- 无序项一
- 无序项二
  - 嵌套项

1. 有序一
2. 有序二

- [x] 已完成任务
- [ ] 未完成任务

> 引用段落

```python
def f(x):
    s = "hi"  # 注释
    return 42
```

| 名称 | 数量 |
| --- | --- |
| 苹果 | 3 |

---

尾段。
)MD";

/// 同一段代码，一种标注语言（python）、一种不标注：用于证明高亮确实生效。
constexpr std::string_view kHighlightDoc = R"MD(```python
def f(x):
    s = "hi"  # 注释
    return 42
```
)MD";
constexpr std::string_view kPlainDoc = R"MD(```
def f(x):
    s = "hi"  # 注释
    return 42
```
)MD";

[[nodiscard]] auto constraints_for(int width, int height) -> st::ui::Constraints {
  st::ui::Constraints constraints;
  constraints.max_width = static_cast<float>(width);
  constraints.max_height = static_cast<float>(height);
  constraints.available_width = constraints.max_width;
  constraints.available_height = constraints.max_height;
  return constraints;
}

/// 主题 → 排版 → 绘制。`background` 为不透明底时先铺底（导出 PPM 用），
/// 否则保持透明（像素断言针对绘制内容本身）。
[[nodiscard]] auto render(st::ui::MarkdownView& view, const st::ui::Theme& theme, int width,
                          int height) -> st::raster::Canvas {
  view.apply_theme(theme);
  const st::ui::RenderContext context{theme, &stub_port(), 0.0};
  view.measure(context, constraints_for(width, height));
  view.arrange(context,
               st::math::Rect{0.0f, 0.0f, view.measured_size().width, view.measured_size().height});
  st::raster::Canvas canvas(width, height);
  view.paint(context, canvas);
  return canvas;
}

[[nodiscard]] auto render_over_background(st::ui::MarkdownView& view, const st::ui::Theme& theme,
                                          int width, int height) -> st::raster::Canvas {
  view.apply_theme(theme);
  const st::ui::RenderContext context{theme, &stub_port(), 0.0};
  view.measure(context, constraints_for(width, height));
  view.arrange(context,
               st::math::Rect{0.0f, 0.0f, view.measured_size().width, view.measured_size().height});
  st::raster::Canvas canvas(width, height);
  canvas.clear(theme.colors().bg);
  view.paint(context, canvas);
  return canvas;
}

/// 颜色近似（容差内且基本不透明）。
[[nodiscard]] auto near_color(st::math::Color actual, st::math::Color expected,
                              int tolerance = 8) -> bool {
  if (actual.a < 200U) return false;
  const auto close = [tolerance](std::uint8_t left, std::uint8_t right) {
    return std::abs(static_cast<int>(left) - static_cast<int>(right)) <= tolerance;
  };
  return close(actual.r, expected.r) && close(actual.g, expected.g) &&
         close(actual.b, expected.b);
}

[[nodiscard]] auto count_color(const st::raster::Canvas& canvas, st::math::Color target,
                               int tolerance = 8) -> std::size_t {
  std::size_t count = 0;
  for (int y = 0; y < canvas.physical_height(); ++y) {
    for (int x = 0; x < canvas.physical_width(); ++x) {
      if (near_color(canvas.pixel_at(x, y), target, tolerance)) ++count;
    }
  }
  return count;
}

/// PPM（P6）导出：20 行内的最小实现，便于人工查看渲染结果。
auto write_ppm(std::string_view path, const st::raster::Canvas& canvas) -> bool {
  const std::vector<std::uint8_t> rgba = canvas.to_rgba8();
  const int width = canvas.physical_width();
  const int height = canvas.physical_height();
  if (width <= 0 || height <= 0 || rgba.size() < 4U * static_cast<std::size_t>(width) *
                                                   static_cast<std::size_t>(height)) {
    return false;
  }
  std::ofstream out(std::string(path), std::ios::binary);
  if (!out) return false;
  out << std::format("P6\n{} {}\n255\n", width, height);
  std::string row;
  row.reserve(static_cast<std::size_t>(width) * 3U);
  for (int y = 0; y < height; ++y) {
    row.clear();
    for (int x = 0; x < width; ++x) {
      const std::size_t index = (static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                                 static_cast<std::size_t>(x)) * 4U;
      row.push_back(static_cast<char>(rgba[index]));
      row.push_back(static_cast<char>(rgba[index + 1U]));
      row.push_back(static_cast<char>(rgba[index + 2U]));
    }
    out.write(row.data(), static_cast<std::streamsize>(row.size()));
  }
  return out.good();
}

[[nodiscard]] auto ppm_path(std::string_view name) -> std::string {
  return std::format("{}/{}", st::fs::temp_dir(), name);
}

[[nodiscard]] auto equals(std::string_view left, std::string_view right) -> bool {
  return left == right;
}

}  // namespace

// ① 一次性 set_markdown：块数 > 0，语义文本含关键内容
ST_TEST(md_view_set_markdown_blocks_and_semantics) {
  st::ui::MarkdownView view{std::string(kSample)};
  ST_CHECK(view.block_count() > 0U);
  ST_CHECK(view.role() == st::ui::Role::Markdown);
  ST_CHECK(equals(view.type(), "MarkdownView"));
  ST_CHECK_EQ(view.markdown(), std::string(kSample));

  const std::string text = view.semantics_text();
  ST_CHECK(text.find("霜天 Markdown 视图") != std::string::npos);   // 标题
  ST_CHECK(text.find("加粗") != std::string::npos);                 // 强调（去标记）
  ST_CHECK(text.find("code") != std::string::npos);                 // 行内码
  ST_CHECK(text.find("嵌套项") != std::string::npos);               // 嵌套列表
  ST_CHECK(text.find("已完成任务") != std::string::npos);           // 任务项
  ST_CHECK(text.find("引用段落") != std::string::npos);             // 引用
  ST_CHECK(text.find("def f(x):") != std::string::npos);            // 代码块
  ST_CHECK(text.find("苹果") != std::string::npos);                 // 表格单元格
  ST_CHECK(text.find("尾段") != std::string::npos);                 // 尾段
  ST_CHECK(text.find("**") == std::string::npos);                   // 标记已去除

  // 控制通道属性面
  ST_REQUIRE(view.get_property("block_count").has_value());
  ST_CHECK_EQ(*view.get_property("block_count"), std::format("{}", view.block_count()));
  ST_CHECK(view.set_property("selectable", "true"));
  ST_CHECK_EQ(*view.get_property("selectable"), std::string("true"));
  ST_CHECK(view.set_property("base_font_size", "15.5"));
  ST_CHECK(!view.set_property("mystery", "1"));
  ST_CHECK(view.get_property("plain_text").has_value() == false);
  ST_CHECK(!view.property_names().empty());
}

// ② 流式切片（1/3/7 字节）与一次性解析等价；块数单调不减
ST_TEST(md_view_stream_append_matches_oneshot) {
  st::ui::MarkdownView once{std::string(kSample)};
  const std::string expected_text = once.semantics_text();
  const std::size_t expected_blocks = once.block_count();
  ST_REQUIRE(expected_blocks > 0U);

  for (const std::size_t step : {std::size_t{1}, std::size_t{3}, std::size_t{7}}) {
    st::ui::MarkdownView streamed;
    std::size_t previous_blocks = 0;
    bool monotonic = true;
    std::string accumulated;
    for (std::size_t position = 0; position < kSample.size(); position += step) {
      const std::size_t count = std::min(step, kSample.size() - position);
      const std::string_view chunk = kSample.substr(position, count);
      streamed.append_chunk(chunk);
      accumulated.append(chunk);
      if (streamed.block_count() < previous_blocks) monotonic = false;
      previous_blocks = streamed.block_count();
    }
    ST_CHECK(monotonic);                                     // 块数单调不减 ⇒ 已渲染内容不跳变
    ST_CHECK_EQ(streamed.block_count(), expected_blocks);     // 最终块数与一次性一致
    ST_CHECK_EQ(streamed.markdown(), std::string(kSample));   // 原文逐字节一致
    ST_CHECK_EQ(accumulated, std::string(kSample));
    ST_CHECK_EQ(streamed.semantics_text(), expected_text);
    ST_CHECK(streamed.get_property("pending").has_value());
  }

  // 追加过程中的部分前缀也要能排版（未闭合围栏：最后一块是 code_block）
  st::ui::MarkdownView partial;
  partial.append_chunk("# 标题\n\n```cpp\nint x = 1;\n");
  ST_CHECK(partial.block_count() >= 2U);
  ST_CHECK(equals(*partial.get_property("pending"), "true"));
  ST_CHECK(partial.semantics_text().find("int x = 1;") != std::string::npos);
}

ST_TEST(md_view_shrink_to_fit_narrows_to_content) {
  // `set_shrink_to_fit(true)`：控件宽从“容器给的上限”缩到“内容实际需要”。
  //
  // 现场：流式气泡里放一段“你好”，MarkdownView 占满整行（宽 416），
  // 两侧大片空白——因为它的 `desired_width` 优先取约束上界（那是对的：
  // 文档页需要稳定行宽），但气泡需要按内容收缩。
  const st::ui::Theme theme = st::ui::Theme::light();
  const st::ui::RenderContext context{theme, &stub_port(), 0.0};
  st::ui::Constraints constraints;
  constraints.max_width = 600.0f;
  constraints.available_width = 600.0f;
  constraints.max_height = st::ui::kUnbounded;
  constraints.available_height = 400.0f;

  // 短文本：开启收缩后必须明显窄于上限。
  {
    st::ui::MarkdownView view{std::string("你好")};
    view.measure(context, constraints);
    const float full = view.measured_size().width;
    view.set_shrink_to_fit(true);
    view.measure(context, constraints);
    const float shrunk = view.measured_size().width;
    ST_CHECK(full >= 600.0f - 0.5f);              // 未开收缩 = 占满上界
    ST_CHECK(shrunk < full - 1.0f);               // 开收缩 = 比满宽窄
    ST_CHECK(shrunk > 0.0f);
  }

  // 短文本 vs 长文本：收缩后的宽度应随内容变长而变宽（不是“一律缩到同一个值”）。
  {
    st::ui::MarkdownView short_view{std::string("你好")};
    short_view.set_shrink_to_fit(true);
    short_view.measure(context, constraints);
    st::ui::MarkdownView long_view{std::string("你好，这是一句明显更长的话，用来验证气泡宽度随内容变化")};
    long_view.set_shrink_to_fit(true);
    long_view.measure(context, constraints);
    ST_CHECK(long_view.measured_size().width > short_view.measured_size().width + 1.0f);
  }

  // 默认（未开收缩）行为不变：仍占满上界。
  {
    st::ui::MarkdownView view{std::string("你好")};
    ST_CHECK(!view.shrink_to_fit());
    view.measure(context, constraints);
    ST_CHECK(view.measured_size().width >= 600.0f - 0.5f);   // 默认仍铺满
  }
}

ST_TEST(md_shrink_to_fit_does_not_narrow_wrapped_text) {
  // 回归：**折行内容不得被缩窄**。
  //
  // 缺陷（2026-11-18，小白气泡实测）：`intrinsic_content_width()` 取“所有行的
  // 最大文字宽”，而长文本已被折成多行——那个最大值只是“最宽那行碎片”，
  // 远小于内容自然宽。拿它重排 ⇒ 气泡变窄 ⇒ 行数暴涨，
  // 而外层按**上一轮高度**定尺寸 ⇒ 末尾几行被裁掉（截图里第 3 点消失）。
  const st::ui::Theme theme = st::ui::Theme::light();
  const st::ui::RenderContext context{theme, &stub_port(), 0.0};
  st::ui::Constraints constraints;
  constraints.max_width = 420.0f;
  constraints.available_width = 420.0f;
  constraints.max_height = st::ui::kUnbounded;
  constraints.available_height = st::ui::kUnbounded;

  const std::string long_text =
      "这是一段足够长的说明文字，用来确认气泡不会因为把折行后的碎片宽度当成内容宽"
      "而被压成一根细长条，进而把末尾几行裁掉。"
      "\n\n第二段：再来一句同样长的话，确保行数超过收缩上限。";
  st::ui::MarkdownView view{long_text};
  view.set_shrink_to_fit(true);
  view.measure(context, constraints);
  const float wrapped_width = view.measured_size().width;

  // 判据：折行文本**保持满宽**（不被缩）。
  ST_CHECK(wrapped_width >= 420.0f - 1.0f);

  // 对照：真正短的一行必须能缩（否则这条就变成“永不缩”）。
  st::ui::MarkdownView short_view{std::string("你好")};
  short_view.set_shrink_to_fit(true);
  short_view.measure(context, constraints);
  ST_CHECK(short_view.measured_size().width < 420.0f - 1.0f);
}

ST_TEST(md_view_layout_width_follows_real_control_geometry) {
  // 回归：**排版宽 == 控件宽**（用户报“选中背景错位、没随窗口大小适应”）。
  //
  // 背景：`MarkdownView` 的排版宽以前只看 `constraints.max_width`。而 Row 容器
  // 给子节点的上界是 `kUnbounded`（Flex 的 shrink-to-fit 语义），真可用宽在
  // `available_width`——直接拿上界当尺寸就会落回兑底常量（640），
  // 于是排版按 608 排、`arrange` 又给了真实控件宽的矩框：文字折行与选中高亮
  // 的基准就分家了（高亮跑到文字外面）。
  //
  // 两个面都钉：① **直接调 `measure`**（Row 口径的约束：上界无界 + 可用宽有值）
  // —— 排版宽必须跟随可用宽；② 经 `UiRoot` 的整链——排版宽严格等于控件内容宽。
  const st::ui::Theme theme = st::ui::Theme::light();
  const st::ui::RenderContext context{theme, &stub_port(), 0.0};

  // ① 直接 measure：Row 口径（max_width 无界、available_width = 800）
  {
    st::ui::MarkdownView view{std::string(kSample)};
    view.style().padding = st::math::Insets{12.0f, 16.0f, 12.0f, 16.0f};
    const float padding = view.style().padding.horizontal();
    st::ui::Constraints constraints;
    constraints.max_width = st::ui::kUnbounded;
    constraints.available_width = 800.0f;
    constraints.max_height = st::ui::kUnbounded;
    constraints.available_height = 400.0f;
    view.measure(context, constraints);
    const auto layout_width = view.get_property("layout_width");
    ST_REQUIRE(layout_width.has_value());
    // 排版宽 = 可用宽 − 自身 padding（旧实现落回兑底常量 640 − padding）
    ST_CHECK_NEAR(std::stod(*layout_width), static_cast<double>(800.0f - padding), 0.5);
  }

  st::ui::UiRoot root;
  root.set_text_port(&stub_port());
  constexpr float kViewport = 640.0f;
  root.set_viewport(st::math::Size{kViewport, 400.0f});

  // ② 整链：MarkdownView 放在 **Row** 容器里（真实触发形态：分栏 + 同排兄弟）。
  auto row = std::make_unique<st::ui::Panel>();
  row->set_id("row");
  row->style().direction = st::ui::FlexDirection::Row;
  row->style().grow = true;

  auto view = std::make_unique<st::ui::MarkdownView>(std::string(kSample));
  view->set_id("md");
  view->style().grow = true;
  view->style().padding = st::math::Insets{12.0f, 16.0f, 12.0f, 16.0f};
  st::ui::MarkdownView* md = view.get();
  row->add_child(std::move(view));
  root.set_content(std::move(row));
  root.layout(true);

  const float control_width = md->bounds().width;
  const float content_width = control_width - md->style().padding.horizontal();
  const auto layout_width = md->get_property("layout_width");
  ST_REQUIRE(layout_width.has_value());
  ST_CHECK_NEAR(std::stod(*layout_width), static_cast<double>(content_width), 0.5);
  ST_CHECK(control_width > 300.0f);        // 真占了容器宽，而不是落回兑底常量

  // 变宽后跟着变（“随窗口大小适应”的直接断言）
  root.set_viewport(st::math::Size{kViewport + 200.0f, 400.0f});
  root.layout(true);
  const auto widened_layout = md->get_property("layout_width");
  ST_REQUIRE(widened_layout.has_value());
  const float widened_control = md->bounds().width - md->style().padding.horizontal();
  ST_CHECK_NEAR(std::stod(*widened_layout), static_cast<double>(widened_control), 0.5);
  ST_CHECK(std::stod(*widened_layout) > static_cast<double>(content_width) + 100.0);   // 真的变宽了

  root.set_content(nullptr);
}

// ③ 渲染到 600×400 画布：内容包围盒非空、内容高度 > 视口（可滚动）
ST_TEST(md_view_empty_clip_branch_pops_clip) {
  // `MarkdownView::paint_content` 开头压了一层裁剪，随后有一条“空裁剪早退”分支。
  // 早退时若忘 `pop_clip`，`Canvas::pop_clip` 在栈底是 no-op、不会报错，
  // 留存的裁剪会静默约束后续全部绘制（症状是“某块界面凭空不见”，而属性面全正常）。
  //
  // 这条缺陷**不产生任何像素差异**（空裁剪本来就不画），只有栈深能抓住它；
  // 且必须**直接调 `paint_content`**：`Element::paint` 会先做视口剔除
  //（零高裁剪与任何矩形相交都为空）→ 整块跳过 → 根本到不了那条分支。
  const st::ui::Theme theme = st::ui::Theme::light();
  const st::ui::RenderContext context{theme, &stub_port(), 0.0};
  st::ui::MarkdownView view{std::string(kSample)};
  view.apply_theme(theme);
  view.measure(context, constraints_for(kCanvasWidth, kCanvasHeight));
  view.arrange(context,
               st::math::Rect{0.0f, 0.0f, view.measured_size().width, view.measured_size().height});

  st::raster::Canvas canvas(kCanvasWidth, kCanvasHeight);
  const std::size_t before = canvas.clip_depth();
  // 把裁剪区压成**零高**：直接让 `clip_rect().height == 0`，
  // 于是 `clip_bottom <= clip_top` 必成立（这就是滚动到视口外的等价条件）。
  canvas.push_clip_rect(st::math::Rect{0.0f, 0.0f, static_cast<float>(kCanvasWidth), 0.0f});
  const std::size_t inside = canvas.clip_depth();
  // **直接调 `paint_content`，不走 `paint`**：`Element::paint` 会先做视口剔除
  //（零高裁剪与任何矩形相交都为空）→ 整块跳过 → 根本到不了那条早退分支，
  // 测试就成了恒绿的空壳（本轮实测踩过：回退修复后仍 PASS）。
  view.paint_content(context, canvas);
  const std::size_t after = canvas.clip_depth();
  canvas.pop_clip();

  std::cout << std::format("  [md] clip_depth before={} inside={} after={}\n", before, inside, after)
            << std::flush;
  // 空裁剪确实生效（否则本用例根本没碰到那条分支）。
  ST_CHECK(inside > before);
  // 关键断言：绘制完必须回到**进入前**的深度。
  // 漏 pop 时 `paint_content` 内部那一层会留在栈上 ⇒ after = inside + 1。
  ST_CHECK_EQ(after, inside);
}

ST_TEST(md_view_render_pixels_and_content_bounds) {
  const st::ui::Theme theme = st::ui::Theme::light();
  st::ui::MarkdownView view{std::string(kSample)};
  const st::raster::Canvas canvas = render(view, theme, kCanvasWidth, kCanvasHeight);

  const st::math::IntRect bounds = canvas.content_bounds();
  std::cout << std::format(
                   "  [md] content_bounds=({},{},{}x{}) content_height={:.1f} viewport_height={}\n",
                   bounds.x, bounds.y, bounds.width, bounds.height, view.content_height(),
                   view.get_property("viewport_height").value_or("?"))
            << std::flush;
  ST_CHECK(!bounds.is_empty());
  ST_CHECK(bounds.width > 100);
  ST_CHECK(bounds.height > 100);
  ST_CHECK(view.content_height() > static_cast<float>(kCanvasHeight));
  ST_CHECK_EQ(view.scroll_offset(), 0.0f);

  // 导出 PPM（亮/暗各一张，铺主题底色便于查看）
  st::ui::MarkdownView light_view{std::string(kSample)};
  const st::raster::Canvas light = render_over_background(light_view, theme, kCanvasWidth, kCanvasHeight);
  const std::string light_path = ppm_path("st_md_view_light.ppm");
  ST_CHECK(write_ppm(light_path, light));

  st::ui::MarkdownView dark_view{std::string(kSample)};
  const st::raster::Canvas dark =
      render_over_background(dark_view, st::ui::Theme::dark(), kCanvasWidth, kCanvasHeight);
  const std::string dark_path = ppm_path("st_md_view_dark.ppm");
  ST_CHECK(write_ppm(dark_path, dark));
  std::cout << std::format("  [md] ppm: {} , {}\n", light_path, dark_path) << std::flush;
}

// ④ 滚轮滚动：偏移变化、可夹取、内容高度不变
ST_TEST(md_view_wheel_scrolls) {
  const st::ui::Theme theme = st::ui::Theme::light();
  st::ui::MarkdownView view{std::string(kSample)};
  (void)render(view, theme, kCanvasWidth, kCanvasHeight);
  const float content_height = view.content_height();
  ST_REQUIRE(content_height > static_cast<float>(kCanvasHeight));
  ST_CHECK_EQ(view.scroll_offset(), 0.0f);

  const st::ui::RenderContext context{theme, &stub_port(), 0.0};
  st::ui::Event wheel;
  wheel.kind = st::ui::EventKind::Wheel;
  wheel.position = st::math::Point{300.0f, 200.0f};
  wheel.wheel_delta = -120.0f;  // 向下滚
  ST_CHECK(view.on_event(context, wheel));
  ST_CHECK(wheel.handled);
  const float after_down = view.scroll_offset();
  ST_CHECK(after_down > 0.0f);
  ST_CHECK(after_down <= view.content_height());

  wheel.wheel_delta = 120.0f;  // 向上滚
  ST_CHECK(view.on_event(context, wheel));
  ST_CHECK_EQ(view.scroll_offset(), 0.0f);

  view.scroll_to(1.0e6f);  // 夹取到最大偏移
  ST_CHECK(view.scroll_offset() > 0.0f);
  ST_CHECK(view.scroll_offset() <= view.content_height());
  view.scroll_to(-50.0f);
  ST_CHECK_EQ(view.scroll_offset(), 0.0f);

  st::ui::Event key;
  key.kind = st::ui::EventKind::KeyDown;
  key.key = "PageDown";
  ST_CHECK(view.on_event(context, key));
  ST_CHECK(view.scroll_offset() > 0.0f);
  key.key = "Home";
  ST_CHECK(view.on_event(context, key));
  ST_CHECK_EQ(view.scroll_offset(), 0.0f);

  // 滚动只影响绘制偏移，不改变内容高度
  ST_CHECK_NEAR(view.content_height(), content_height, 0.001);
}

// ④b 经 UiRoot 的事件分发（集成路径）
ST_TEST(md_view_uiroot_dispatch_scrolls) {
  st::ui::UiRoot root;
  root.set_text_port(&stub_port());
  root.set_viewport(st::math::Size{static_cast<float>(kCanvasWidth),
                                   static_cast<float>(kCanvasHeight)});
  root.set_content(std::make_unique<st::ui::MarkdownView>(std::string(kSample)));
  root.layout(true);

  auto* view = dynamic_cast<st::ui::MarkdownView*>(root.content());
  ST_REQUIRE(view != nullptr);
  ST_CHECK(!view->semantics_text().empty());
  ST_REQUIRE(view->block_count() > 0U);

  const st::ui::SemanticsNode tree = root.semantics(4);
  ST_REQUIRE(!tree.children.empty());
  ST_CHECK(tree.children[0].role == st::ui::Role::Markdown);
  ST_CHECK(tree.children[0].text.find("霜天 Markdown 视图") != std::string::npos);

  st::raster::Canvas canvas(kCanvasWidth, kCanvasHeight);
  root.paint(canvas);
  ST_CHECK(!canvas.content_bounds().is_empty());

  st::ui::Event wheel;
  wheel.kind = st::ui::EventKind::Wheel;
  wheel.position = st::math::Point{300.0f, 200.0f};
  wheel.wheel_delta = -120.0f;
  ST_CHECK(root.dispatch(wheel));
  ST_CHECK(view->scroll_offset() > 0.0f);
}

// ⑤ 代码高亮：标注 python 时画布出现关键字/字符串/数字色；不标注语言则全是正文色
ST_TEST(md_view_code_highlight_colors) {
  const st::ui::Theme theme = st::ui::Theme::light();

  st::ui::MarkdownView highlighted{std::string(kHighlightDoc)};
  const st::raster::Canvas lit = render(highlighted, theme, kCanvasWidth, kCanvasHeight);
  const std::size_t keywords = count_color(lit, theme.colors().primary);
  const std::size_t strings = count_color(lit, theme.colors().success);
  const std::size_t numbers = count_color(lit, theme.colors().accent);
  std::cout << std::format("  [md] python 代码块像素：primary(关键字)={} success(字符串)={} accent(数字)={}\n",
                           keywords, strings, numbers)
            << std::flush;
  ST_CHECK(keywords > 0U);   // def / return → 关键字 = primary
  ST_CHECK(strings > 0U);    // "hi" → 字符串 = success
  ST_CHECK(numbers > 0U);    // 42 → 数字 = accent

  st::ui::MarkdownView plain{std::string(kPlainDoc)};
  const st::raster::Canvas flat = render(plain, theme, kCanvasWidth, kCanvasHeight);
  ST_CHECK(count_color(flat, theme.colors().primary) == 0U);
  ST_CHECK(count_color(flat, theme.colors().success) == 0U);
  ST_CHECK(count_color(flat, theme.colors().accent) == 0U);
  // 未标注语言仍以正文色绘制（代码内容没有被丢掉）
  ST_CHECK(count_color(flat, theme.colors().text) > 0U);

  // 暗色主题下高亮同样生效（配色随主题派生，不是硬编码色值）
  st::ui::MarkdownView dark_view{std::string(kHighlightDoc)};
  const st::raster::Canvas dark = render(dark_view, st::ui::Theme::dark(), kCanvasWidth, kCanvasHeight);
  ST_CHECK(count_color(dark, st::ui::Theme::dark().colors().primary) > 0U);
}

// ⑥ 空内容 / 超长单词 / 逐字节喂入：不崩、不越界
ST_TEST(md_view_empty_and_long_word_robust) {
  const st::ui::Theme theme = st::ui::Theme::light();
  st::ui::MarkdownView empty;
  ST_CHECK_EQ(empty.block_count(), 0U);
  ST_CHECK(empty.semantics_text().empty());
  const st::raster::Canvas empty_canvas = render(empty, theme, kCanvasWidth, kCanvasHeight);
  ST_CHECK(empty.content_height() > 0.0f);  // 占位行有高度
  ST_CHECK(!empty_canvas.content_bounds().is_empty());  // 占位文本（（空））被绘制

  std::string long_word(320U, 'w');
  std::string document;
  for (int index = 0; index < 6; ++index) document += long_word + "\n\n";   // 超长单词重复到超过一屏
  document += "没有任何空格的中文长句子用来验证折行不会越界\n\n";
  document += std::format("```\n{}\n```\n", std::string(200U, 'x'));
  st::ui::MarkdownView view{document};
  const st::raster::Canvas canvas = render(view, theme, kCanvasWidth, kCanvasHeight);
  ST_REQUIRE(view.block_count() > 0U);
  const st::math::IntRect bounds = canvas.content_bounds();
  ST_CHECK(!bounds.is_empty());
  ST_CHECK(bounds.x >= 0);
  ST_CHECK(bounds.right() <= kCanvasWidth);   // 超长内容被裁剪在元素内
  ST_CHECK(bounds.bottom() <= kCanvasHeight);
  ST_CHECK(view.content_height() > static_cast<float>(kCanvasHeight));

  // 逐字节喂入含多字节 UTF-8 的文档（切在字符中间也不崩）
  const std::string cjk = "# 中文标题\n\n汉字段落。\n\n```py\nprint('中文')\n```\n";
  st::ui::MarkdownView streamed;
  for (const char raw : cjk) {
    streamed.append_chunk(std::string_view(&raw, 1));
  }
  ST_CHECK_EQ(streamed.markdown(), cjk);
  ST_CHECK(streamed.semantics_text().find("汉字段落") != std::string::npos);
  (void)render(streamed, theme, kCanvasWidth, kCanvasHeight);

  // 空画布（0×0）与空内容：绘制直接返回，不越界
  st::ui::MarkdownView narrow{std::string(kSample)};
  narrow.apply_theme(theme);
  const st::ui::RenderContext context{theme, &stub_port(), 0.0};
  narrow.measure(context, constraints_for(1, 1));
  narrow.arrange(context, st::math::Rect{0.0f, 0.0f, 0.0f, 0.0f});
  st::raster::Canvas tiny(1, 1);
  narrow.paint(context, tiny);
  ST_CHECK(tiny.content_bounds().is_empty());

  // NullTextPort（无字体环境）：布局与绘制都不崩
  st::ui::MarkdownView headless{std::string(kSample)};
  headless.apply_theme(theme);
  const st::ui::RenderContext null_context{theme, nullptr, 0.0};
  headless.measure(null_context, constraints_for(kCanvasWidth, kCanvasHeight));
  headless.arrange(null_context, st::math::Rect{0.0f, 0.0f, kCanvasWidth, kCanvasHeight});
  st::raster::Canvas null_canvas(kCanvasWidth, kCanvasHeight);
  headless.paint(null_context, null_canvas);
  ST_CHECK(headless.content_height() > 0.0f);
  ST_CHECK(!null_canvas.content_bounds().is_empty());  // 文本不画，底色与分隔线照画
}

// ————————————————— 选择与复制（2026-10-13）—————————————————

ST_TEST(md_view_selection_and_copy) {
  // 用户报「markdown 渲染后的文本要能复制」：行级拖选 + 选中文本可读 +
  // copy 动作拷选中（无选择时拷全文）。这里断言**状态与动作**，
  // 像素高亮在下面一条（md_view_selection_highlight_pixels）。
  const st::ui::Theme theme = st::ui::Theme::light();
  st::ui::MarkdownView view{std::string(kSample)};
  (void)render(view, theme, kCanvasWidth, kCanvasHeight);

  // 默认 selectable=true（渲染视图开箱可复制）。
  ST_CHECK(view.get_property("selectable").value_or("false") == "true");
  // 无选择：selection 为空。
  ST_CHECK_EQ(view.selected_text(), std::string{});

  // Ctrl+A 全选：selection = 去标记纯文本（长度 ≈ 语义文本）。
  const st::ui::RenderContext context{theme, &stub_port(), 0.0};
  st::ui::Event key;
  key.kind = st::ui::EventKind::KeyDown;
  key.key = "a";
  key.ctrl = true;
  ST_CHECK(view.on_event(context, key));
  const std::string all = view.selected_text();
  ST_REQUIRE(!all.empty());
  ST_CHECK(all.find("霜天 Markdown 视图") != std::string::npos);
  // 控制通道属性面可读回（自动化的判据）。
  ST_CHECK(view.get_property("selection")
               .value_or("") .find("霜天") != std::string::npos);

  // 点击（起点==终点）= 清选择。
  st::ui::Event down;
  down.kind = st::ui::EventKind::MouseDown;
  down.button = 1;
  down.position = st::math::Point{40.0f, 30.0f};
  ST_CHECK(view.on_event(context, down));
  st::ui::Event up = down;
  up.kind = st::ui::EventKind::MouseUp;
  ST_CHECK(view.on_event(context, up));
  ST_CHECK_EQ(view.selected_text(), std::string{});

  // 拖选两行：MouseDown → MouseMove → MouseUp → selection 非空。
  // ⚠ 字符级语义（2026-10-14）：起点在 x=40（首行**中部**），
  // 所以选中的是「从首行第 40px 处到末行」而不是整行——**开头那几个字不在选区**。
  // 旧断言查“含霜天”是行级时代的产物（那时首行必被整行选中）。
  ST_CHECK(view.on_event(context, down));
  st::ui::Event move = down;
  move.kind = st::ui::EventKind::MouseMove;
  move.position = st::math::Point{40.0f, 90.0f};
  ST_CHECK(view.on_event(context, move));
  ST_CHECK(view.on_event(context, up));
  const std::string picked = view.selected_text();
  ST_CHECK(!picked.empty());
  // 选中区跨行 → 含换行；且两端都有真实边界（不是整篇全选）。
  ST_CHECK(picked.find('\n') != std::string::npos);
  // 首行被选中的尾部非空（首行是标题，x=40 已落在标题内部）。
  const std::size_t row_break = picked.find('\n');
  ST_CHECK(row_break != std::string::npos);
  ST_CHECK(row_break > 0U);
}

ST_TEST(md_view_selection_is_character_level) {
  // 用户报「文本选择还是不好用」：行级选择只能整行拷（一行内选不了半边、
  // 跨行也只能从行首起）。本用例钉**字符级**三件事：
  //   ① 行内部分选择（同一行内，从中间到中间）；
  //   ② 跨行选择的行间以 `\n` 相连；
  //   ③ 未选到的地方**不在**结果里（“多一个字/少一个字”都能被拓到）。
  //
  // 为何不用行号作判据：行级实现的“跨行”也能过前两条——
  // 第 ① 条（行内偏量）才是真正的分水岭。
  const st::ui::Theme theme = st::ui::Theme::light();
  st::ui::MarkdownView view{std::string(kSample)};
  (void)render(view, theme, kCanvasWidth, kCanvasHeight);
  const st::ui::RenderContext context{theme, &stub_port(), 0.0};

  // 全选先拿到整个文档，用它反推行位置（不硬编坐标，避免排版微调即碎）。
  st::ui::Event select_all;
  select_all.kind = st::ui::EventKind::KeyDown;
  select_all.key = "a";
  select_all.ctrl = true;
  ST_REQUIRE(view.on_event(context, select_all));
  const std::string whole = view.selected_text();
  ST_REQUIRE(!whole.empty());

  // ① 行内偏量：在某行的**中间**按下并拖到该行更后面，得到该行的一个中段。
  //    选择一段不含空格的连续文字（用第一行标题里的 “Markdown”）。
  const std::size_t mark = whole.find("Markdown");
  ST_REQUIRE(mark != std::string::npos);
  // 第一行在 y≈小值处；用几组 x 扫得该词的覆盖区（字宽由桩决定，不硬编）。
  // 做法：先在行内左端按下、往右拖，直到选中的文本“包含但不多于”该词。
  bool found = false;
  std::string partial;
  for (float x0 = 10.0f; x0 < 200.0f && !found; x0 += 4.0f) {
    for (float x1 = x0 + 4.0f; x1 < 400.0f; x1 += 4.0f) {
      st::ui::Event down;
      down.kind = st::ui::EventKind::MouseDown;
      down.button = 1;
      down.position = st::math::Point{x0, 12.0f};
      (void)view.on_event(context, down);
      st::ui::Event move = down;
      move.kind = st::ui::EventKind::MouseMove;
      move.position = st::math::Point{x1, 12.0f};
      (void)view.on_event(context, move);
      st::ui::Event up = down;
      up.kind = st::ui::EventKind::MouseUp;
      (void)view.on_event(context, up);
      const std::string got = view.selected_text();
      if (got == "Markdown") {
        found = true;
        partial = got;
        break;
      }
    }
  }
  ST_CHECK(found);                       // 能在一行内精确选中一个词
  ST_CHECK_EQ(partial, std::string("Markdown"));
  ST_CHECK(partial.size() < whole.size());

  // ② 跨行 + ③ 边界精确：从第一行中部拖到最后一行中部，结果应
  //   “以首行尾部开头、以末行头部结尾，中间用 \n 连”。
  st::ui::Event down2;
  down2.kind = st::ui::EventKind::MouseDown;
  down2.button = 1;
  down2.position = st::math::Point{120.0f, 12.0f};
  ST_REQUIRE(view.on_event(context, down2));
  st::ui::Event move2 = down2;
  move2.kind = st::ui::EventKind::MouseMove;
  move2.position = st::math::Point{120.0f, kCanvasHeight - 8.0f};   // 拖到底部
  (void)view.on_event(context, move2);
  st::ui::Event up2 = down2;
  up2.kind = st::ui::EventKind::MouseUp;
  ST_REQUIRE(view.on_event(context, up2));
  const std::string spanned = view.selected_text();
  ST_CHECK(spanned.find('\n') != std::string::npos);   // ② 行间换行
  ST_CHECK(spanned.size() < whole.size());             // ③ 不是全选（选到了真实边界）
}

ST_TEST(md_view_selection_highlight_pixels) {
  // 选中行必须**画出来**（像素断言）：同内容、同主题，仅有无选择之别。
  // 两张图必须不同，且差异像素落在行区域内部（不是别处误绘）。
  const st::ui::Theme theme = st::ui::Theme::light();
  st::ui::MarkdownView plain_view{std::string(kSample)};
  st::raster::Canvas plain = render(plain_view, theme, kCanvasWidth, kCanvasHeight);

  st::ui::MarkdownView picked_view{std::string(kSample)};
  (void)render(picked_view, theme, kCanvasWidth, kCanvasHeight);
  const st::ui::RenderContext context{theme, &stub_port(), 0.0};
  st::ui::Event key;
  key.kind = st::ui::EventKind::KeyDown;
  key.key = "a";
  key.ctrl = true;
  ST_REQUIRE(picked_view.on_event(context, key));
  st::raster::Canvas picked = render(picked_view, theme, kCanvasWidth, kCanvasHeight);

  std::size_t diff = 0;
  for (int y = 0; y < kCanvasHeight; ++y) {
    for (int x = 0; x < kCanvasWidth; ++x) {
      if (!(plain.pixel_at(x, y) == picked.pixel_at(x, y))) ++diff;
    }
  }
  ST_CHECK(diff > 500);   // 全选高亮是成片的色块，差异不可能是个位数
}

ST_TEST(md_view_selection_band_uses_ink_metrics) {
  // 回归（用户：“高亮还是没对上”）：高亮的垂直范围必须取**字形墨迹**，不是行盒。
  //
  // 用一个能报墨迹量的桩（`above = 0.3×size`，远小于行盒 ascend 0.8×size）。
  // 若实现回到“取行盒”（或忘传 `ink_metrics`），带高就会变成行盒的 above+below，
  // 与本用例期望的 0.3×size + 0.2×size = 0.5×size 差出很多——回退后必红。
  //
  // 夹具 `ProportionalTextPort` 是 `final`（不可继承）——所以这里用**代理**
  // 把它包一层，只覆写 `ink_metrics`，其余一律转发。
  struct InkPort : st::ui::TextPort {
    [[nodiscard]] auto measure(std::string_view utf8, float size) const
        -> st::math::Size override {
      return inner.measure(utf8, size);
    }
    [[nodiscard]] auto measure_width(std::string_view utf8, float size,
                                     st::text::FontRole role = st::text::FontRole::Proportional) const
        -> float override {
      return inner.measure_width(utf8, size, role);
    }
    [[nodiscard]] auto line_height(float size) const -> float override {
      return inner.line_height(size);
    }
    [[nodiscard]] auto ascent(float size) const -> float override { return inner.ascent(size); }
    [[nodiscard]] auto descent(float size) const -> float override { return inner.descent(size); }
    [[nodiscard]] auto ink_metrics(std::string_view utf8, float size,
                                   st::text::FontRole role = st::text::FontRole::Proportional) const
        -> std::optional<st::ui::TextPort::InkMetrics> override {
      (void)utf8;
      (void)role;
      return st::ui::TextPort::InkMetrics{size * 0.3f, size * 0.2f};
    }
    void draw(st::raster::Surface& canvas, std::string_view utf8, st::math::Point origin,
              float size, st::math::Color color,
              st::text::FontRole role = st::text::FontRole::Proportional, float embolden = 0.0f,
              bool bold = false,
            st::ui::TextDrawOptions = st::ui::TextDrawOptions{}) const override {
      inner.draw(canvas, utf8, origin, size, color, role, embolden, bold);
    }
    [[nodiscard]] auto ellipsize(std::string_view utf8, float size, float max_width) const
        -> std::string override {
      return inner.ellipsize(utf8, size, max_width);
    }
    [[nodiscard]] auto wrap(std::string_view utf8, float size, float max_width) const
        -> std::vector<std::string_view> override {
      return inner.wrap(utf8, size, max_width);
    }
    [[nodiscard]] auto wrap_limited(std::string_view utf8, float size, float max_width,
                                    std::size_t max_lines) const
        -> std::vector<std::string> override {
      return inner.wrap_limited(utf8, size, max_width, max_lines);
    }
    const st::test::ProportionalTextPort& inner;
    explicit InkPort(const st::test::ProportionalTextPort& source) : inner(source) {}
  };
  static const InkPort port{stub_port()};

  const st::ui::Theme theme = st::ui::Theme::light();
  st::ui::MarkdownView view{std::string(kSample)};
  view.apply_theme(theme);
  const st::ui::RenderContext context{theme, &port, 0.0};
  view.measure(context, constraints_for(kCanvasWidth, kCanvasHeight));
  view.arrange(context, st::math::Rect{0.0f, 0.0f, static_cast<float>(kCanvasWidth),
                                      static_cast<float>(kCanvasHeight)});

  // 只选一行内一段（跨行会把相邻行的带连成一片，量不出单行范围）。
  const float line_y = view.bounds().y + 70.0f;
  st::ui::Event down;
  down.kind = st::ui::EventKind::MouseDown;
  down.button = 1;
  down.position = st::math::Point{20.0f, line_y};
  (void)view.on_event(context, down);
  st::ui::Event move = down;
  move.kind = st::ui::EventKind::MouseMove;
  move.position = st::math::Point{200.0f, line_y + 1.0f};
  (void)view.on_event(context, move);
  st::ui::Event up = down;
  up.kind = st::ui::EventKind::MouseUp;
  (void)view.on_event(context, up);
  ST_REQUIRE(!view.selected_text().empty());

  st::raster::Canvas canvas{kCanvasWidth, kCanvasHeight};
  view.paint(context, canvas);

  // ⚠ 量法必须用**差分**：主题里 `selection=0xC6CBF7`（R=198,B=247），而
  // `code_bg=0xECECF2` 等浅色块也满足“B>R”——用颜色判据会把代块底算进去
  //（实测：带高恒为 35px、与字号无关，就是这个假象）。
  // 干净的做法：同一视图画两次（有/无选区），只在**有差异**的像素上量。
  st::ui::MarkdownView plain_view{std::string(kSample)};
  plain_view.apply_theme(theme);
  plain_view.measure(context, constraints_for(kCanvasWidth, kCanvasHeight));
  plain_view.arrange(context, st::math::Rect{0.0f, 0.0f, static_cast<float>(kCanvasWidth),
                                            static_cast<float>(kCanvasHeight)});
  st::raster::Canvas plain{kCanvasWidth, kCanvasHeight};
  plain_view.paint(context, plain);
  // 同一视图不再重排，只清选择重画（排版结果一致，差异只来自高亮）。
  std::vector<int> changed_rows;
  for (int y = 0; y < kCanvasHeight; ++y) {
    bool diff = false;
    for (int x = 0; x < kCanvasWidth; ++x) {
      if (!(canvas.pixel_at(x, y) == plain.pixel_at(x, y))) {
        diff = true;
        break;
      }
    }
    if (diff) changed_rows.push_back(y);
  }
  ST_REQUIRE(!changed_rows.empty());
  // 最长连续差异段 = 高亮带的纵向跨度。
  int best = 0;
  int band = 0;
  for (std::size_t i = 0; i < changed_rows.size(); ++i) {
    band = (i > 0 && changed_rows[i] == changed_rows[i - 1] + 1) ? band + 1 : 1;
    best = std::max(best, band);
  }
  ST_REQUIRE(best > 0);

  const float base = std::stof(*view.get_property("base_font_size"));
  const float ink_height = base * 0.5f;              // 桩：above 0.3 + below 0.2
  const float box_height = port.line_height(base);   // 行盒高（旧实现会用这个）
  // 高亮带 = 墨迹高 + 上下留白。
  //
  // **留白直接引用实现里的公共常量**（`markdown_view.hpp`）：
  // 旧写法在测试里再写一份 `constexpr float kSelectionPadY = 1.0f`，
  // 于是实现把它从 1.0 改成 3.5 时这条测试就红——不是回归，
  // 而是“同一件事在两处各写了一遍”。实现与测试走同一个入口。
  //
  // 为何不再“严格等于墨迹高”：紧贴墨迹的色块看起来像“文字被关在框里”
  //（直边字符尤其明显）。现在四周外扩一圈，这条断言跟着改口径。
  const float expected_band = ink_height + st::ui::kSelectionPadY * 2.0f;
  std::cout << std::format("  [md] 期望带高={:.2f}（墨迹 {:.2f} + 留白 {:.2f}） 实测带高={} 行盒高={:.2f}\n",
                           expected_band, ink_height, st::ui::kSelectionPadY, best, box_height)
            << std::flush;
  // ① 带高 ≈ 墨迹高 + 上下留白。
  //
  // 容差取 **4.5**（原 3.0）：带高的**整数**跨度取决于铅垂绘制路径，
  // 而那条路径随两个常量换：`kSelectionRadius`（圆角>0 走 `fill_path` 抗锯齿、
  // 圆角=0 走 `Canvas::fill_rect` 的 `round_out`）与 `kSelectionPadX`（横向归零后
  // 色块左右紧贴字形，`fill_path` 对窄矩形的覆盖口径会连带影响纵向跨度）。
  //
  // 实测三点（2026-11-28，同一用例、同一桩）：
  //   padX 6 / radius 4.5 → 17
  //   padX 0 / radius 4.5 → 11
  //   padX 0 / radius 0   → 11
  // 期望值 14.5 正好落在两种绘制口径的中间，所以容差要比单侧留白（3.5）大。
  // 真丢了留白会直接差 7（两侧），仍然会被这条抓住。
  ST_CHECK_NEAR(static_cast<float>(best), expected_band, 4.5f);
  // ② 前提成立：这个桩上行盒确实远高于墨迹（否则本条区分不出两者）。
  ST_CHECK(box_height > ink_height * 1.2f);
  // ③ 这才是“回退到行盒”会红的判据。
  // 用“明显小于行盒”（固定余量）而不是“小于行盒的 90%”：
  // 留白加大后带高会接近行盒，按比例判会误伤自己的合理改动。
  ST_CHECK(static_cast<float>(best) < box_height - 4.0f);
}

ST_TEST(md_view_link_hit_and_click_callback) {
  // 链接是一等交互（2026-10-13）：命中测试与绘制**同源**（共用 `rows_` 与
  // `Span::link`）；点击回调把 URL 交给宿主（打开浏览器是宿主的事）。
  const st::ui::Theme theme = st::ui::Theme::light();
  constexpr std::string_view kDoc = "看 [霜天文档](https://example.com/docs) 了解。\n";
  st::ui::MarkdownView view{std::string(kDoc)};
  (void)render(view, theme, kCanvasWidth, kCanvasHeight);
  const st::ui::RenderContext context{theme, &stub_port(), 0.0};

  // 链接文字在首行，x 向右扫直到命中（不硬编码像素，避开字体差异）。
  // ⚠ 坐标语义（2026-10-14 统一）：`link_at` 收的是**内容坐标**
  //（原点在 `content_box()`，含 padding），控件坐标 → 内容坐标的变换由
  // `content_point_of` 统一提供。测试这里直接走**控件坐标的事件路径**
  //（`on_event`），那才是真实用户路径、也才会暴露基准不一致。
  //
  // y 也扫不硬编：首行在内容原点的 padding 之下，具体多少由主题/字号定。
  std::string clicked;
  view.on_link_click = [&clicked](std::string_view url) { clicked = std::string(url); };
  st::ui::Event probe;
  probe.kind = st::ui::EventKind::MouseDown;
  probe.button = 1;
  float link_x = -1.0f;
  float link_y = -1.0f;
  for (float y = view.bounds().y; y < view.bounds().y + 60.0f && link_x < 0.0f; y += 2.0f) {
    for (float x = 0.0f; x < 400.0f; x += 2.0f) {
      clicked.clear();
      probe.position = st::math::Point{view.bounds().x + x, y};
      if (view.on_event(context, probe) && !clicked.empty()) {
        link_x = x;
        link_y = y;
        break;
      }
    }
  }
  ST_CHECK(link_x >= 0.0f);
  ST_CHECK_EQ(clicked, std::string("https://example.com/docs"));

  // 同行里**非链接区域**不应误报（命中测试要真的看 x 区间）。
  bool false_positive = false;
  for (float x = 380.0f; x < 600.0f; x += 4.0f) {
    clicked.clear();
    probe.position = st::math::Point{view.bounds().x + x, link_y};
    if (view.on_event(context, probe) && !clicked.empty()) false_positive = true;
  }
  ST_CHECK(!false_positive);
}

/// `open_links`：声明式/脚本宿主（XML / JS）拿不到 `on_link_click`，
/// 所以需要一个属性开关让“点链接就打开”。
///
/// 本用例钉的是**两个不变式**（回退任一条都会红）：
/// ① 开关打开 + 无回调 → 点击不抛异常且 `handled` 为真（说明走了打开分支）；
/// ② 回调在场时**回调优先**（开关开也不重复打开）。
///
/// ⚠ 不断言“浏览器真的被叫起来”：那需要桌面环境，且 `open_external` 的
/// 副作用不可观察/不可撤销（会在 CI 里弹出真窗口）。这里只验证**分支选择**。
ST_TEST(md_view_open_links_switch) {
  const st::ui::Theme theme = st::ui::Theme::light();
  constexpr std::string_view kDoc = "看 [霜天文档](https://example.com/docs) 了解。\n";
  st::ui::MarkdownView view{std::string(kDoc)};
  ST_CHECK(!view.open_links());   // 默认关（保持“只上报、不动作”）
  view.set_open_links(true);
  ST_CHECK(view.open_links());
  (void)render(view, theme, kCanvasWidth, kCanvasHeight);
  const st::ui::RenderContext context{theme, &stub_port(), 0.0};

  // ⚠ 找链接位置**必须用回调当判据**，不能用 `handled`：
  // `selectable_` 默认开，点任何字都会走“开拖选”分支并置 `handled=true`——
  // 拿 handled 当“命中链接”会扫到第一个普通字（实测踩到：
  // 回调用空回调，得到的坐标落在“看”字上，断言自然红）。
  std::string located;
  view.on_link_click = [&located](std::string_view url) { located = std::string(url); };
  st::ui::Event probe;
  probe.kind = st::ui::EventKind::MouseDown;
  probe.button = 1;
  float link_x = -1.0f;
  float link_y = -1.0f;
  for (float y = view.bounds().y; y < view.bounds().y + 60.0f && link_x < 0.0f; y += 2.0f) {
    for (float x = 0.0f; x < 400.0f; x += 2.0f) {
      located.clear();
      probe.position = st::math::Point{view.bounds().x + x, y};
      if (view.on_event(context, probe) && !located.empty()) {
        link_x = x;
        link_y = y;
        break;
      }
    }
  }
  ST_CHECK(link_x >= 0.0f);
  ST_CHECK_EQ(located, std::string("https://example.com/docs"));

  // ① 开关打开、**无回调** → 应该走打开分支，且打开的是**这个** URL。
  //
  // 注入记录器而非真开浏览器：`open_external` 的副作用（弹窗）无法断言、
  // 在 CI 里也撤不回来。这一行是**本用例唯一的有效判据**——
  // 只断言 `handled` 的话，“把打开那行拿掉”也不会红（实测过）。
  view.on_link_click = nullptr;
  std::vector<std::string> opened;
  view.link_opener = [&opened](std::string_view url) { opened.emplace_back(url); };
  st::ui::Event no_cb;
  no_cb.kind = st::ui::EventKind::MouseDown;
  no_cb.button = 1;
  no_cb.position = st::math::Point{view.bounds().x + link_x, link_y};
  ST_CHECK(view.on_event(context, no_cb));
  ST_CHECK(no_cb.handled);
  ST_CHECK_EQ(opened.size(), std::size_t{1});
  // ⚠ 不用 `opened.at(0)`（CONVENTIONS L12：`at()` 越界会 terminate）；
  // 上面已经断言 size==1，这里用 `front()`。
  ST_CHECK_EQ(opened.front(), std::string("https://example.com/docs"));

  // ② 非 http(s) 的 scheme 一律不打开（只在 `link_at` 里能拿到，拿不到时也能保证安全）。
  {
    st::ui::MarkdownView local{"看 [本地](file:///C:/Windows/System32/calc.exe) 了解。\n"};
    std::vector<std::string> local_opened;
    local.set_open_links(true);
    local.link_opener = [&local_opened](std::string_view url) { local_opened.emplace_back(url); };
    (void)render(local, theme, kCanvasWidth, kCanvasHeight);
    st::ui::Event click;
    click.kind = st::ui::EventKind::MouseDown;
    click.button = 1;
    // 扫到链接位置：用 `link_at` 直接探，避开字体差异。
    const st::math::Point found = [&] {
      for (float y = local.bounds().y; y < local.bounds().y + 60.0f; y += 2.0f) {
        for (float x = 0.0f; x < 400.0f; x += 2.0f) {
          click.position = st::math::Point{local.bounds().x + x, y};
          if (local.on_event(context, click)) return st::math::Point{x, y};
        }
      }
      return st::math::Point{-1.0f, -1.0f};
    }();
    ST_CHECK(found.x >= 0.0f);
    // file:// 不该被当成可打开链接——绝不能启动任意程序。
    ST_CHECK(local_opened.empty());
  }

  // ② 回调在场 → 回调优先（开关开着也不影响它拿到 URL）。
  std::string clicked;
  view.on_link_click = [&clicked](std::string_view url) { clicked = std::string(url); };
  st::ui::Event again;
  again.kind = st::ui::EventKind::MouseDown;
  again.button = 1;
  again.position = st::math::Point{view.bounds().x + link_x, link_y};
  ST_CHECK(view.on_event(context, again));
  ST_CHECK_EQ(clicked, std::string("https://example.com/docs"));

  // 属性面可读写（XML / JS / 控制通道走这条路径）。
  ST_CHECK(view.set_property("open_links", "false"));
  ST_CHECK(!view.open_links());
  ST_CHECK(view.set_property("open_links", "true"));
  ST_CHECK(view.open_links());
  const auto names = view.property_names();
  ST_CHECK(std::find(names.begin(), names.end(), "open_links") != names.end());
}

ST_TEST(md_view_code_block_hit) {
  // 代码块命中（用于宿主挂复制按钮）：返回该块的首行下标，非代码区域返回 -1。
  const st::ui::Theme theme = st::ui::Theme::light();
  constexpr std::string_view kDoc = R"MD(普通段落。

```cpp
int main() { return 0; }
int other() { return 1; }
```

后续段落。
)MD";
  st::ui::MarkdownView view{std::string(kDoc)};
  (void)render(view, theme, kCanvasWidth, kCanvasHeight);

  // 扫描整列 y 找代码块命中：至少命中一次，且命中的是**同一个首行下标**
  //（同一块内的不同行走同一条归并结果）。
  std::set<int> hits;
  for (float y = view.bounds().y; y < view.bounds().y + view.content_height(); y += 3.0f) {
    const int first = view.code_block_at(st::math::Point{20.0f, y});
    if (first >= 0) hits.insert(first);
  }
  ST_CHECK(!hits.empty());
  ST_CHECK_EQ(hits.size(), std::size_t{1});   // 同一个块 → 同一个首行
}

ST_TEST(md_view_table_cells_wrap_instead_of_ellipsize) {
  // 表格硬伤的回归（2026-10-13）：旧实现把列**等比缩放**再 ellipsize，
  // 于是长表格每格都以 `...` 结尾（用户：“截断是灾难级的”）。
  //
  // 新口径分三层，各自都是缺陷的指纹：
  // ① 列宽按“内容权重 + 最长不可断单元保底”分配；
  // ② 单元格内**折行**（内容不丢）；
  // ③ 断行**不在词内**（`batterycenter/embed` 不被硬断）。
  //
  // 反向验证：把 `port.wrap` 换回单行 `ellipsize`，本用例的完整性断言变红。
  const st::ui::Theme theme = st::ui::Theme::light();
  // 造一张**宽窄差异极大**的表（正是本仓 README 的形态）：
  // 左列短关键词（含一个长包名）、右列长描述。
  constexpr std::string_view kDoc =
      "| 依赖 | 用途 | 性质 |\n"
      "|---|---|---|\n"
      "| batterycenter/embed 1.2.19 | 编译期资源嵌入（生成期由 stpm 原生实现，不引入 CMake） | 可选 |\n"
      "| Windows | 自绘一切，不依赖系统控件；DPI 变化时自动重建字形缓存与布局 | 必需 |\n";
  st::ui::MarkdownView view{std::string(kDoc)};
  (void)render(view, theme, kCanvasWidth, kCanvasHeight);

  // 从渲染后的排版里取出表格单元格文字（语义通道不含 cell 细节，
  // 用 `selection` 全选来拿渲染的纯文本——它按行拼接）。
  // ⚠ 单元格折行后，同一格的多行在 `selected_text()` 里以**空格**相连；
  // 而字可能恰好断在 token 中间——所以先把空白全部去掉再查，
  // 这样既能验“内容没被砍”，也不依赖折行位置。
  ST_CHECK(view.invoke_action("select_all", {}));
  const std::string rendered = view.selected_text();
  std::string squashed;
  for (const char raw : rendered) {
    if (raw != ' ' && raw != '\n' && raw != '\t') squashed += raw;
  }
  for (const std::string token : {"batterycenter/embed1.2.19",
                                  "编译期资源嵌入（生成期由stpm原生实现，不引入CMake）",
                                  "DPI变化时自动重建字形缓存与布局"}) {
    ST_CHECK(squashed.find(token) != std::string::npos);
  }
  // 不应出现省略号（表格单元格的省略是旧缺陷的指纹）。
  ST_CHECK(rendered.find("...") == std::string::npos);
}

ST_TEST(md_view_table_keeps_long_words_intact) {
  // **词内不断**的回归（2026-10-13）：旧实现把“前一个字符是 CJK”的任意位置
  // 都当成可断点，且列宽保底用过小的常数——实测 `batterycenter/embed` 被
  // 硬断成 `em|bed`、`nlohmann/jso|n`（截图取证）。
  //
  // 判据用**渲染后的表格行**：把 `selection` 里同一格的多行拼回去后，
  // 包名必须完整。这一条与“列宽保底用最长不可断单元”是同一个事实。
  const st::ui::Theme theme = st::ui::Theme::light();
  constexpr std::string_view kDoc =
      "| 依赖 | 说明 |\n"
      "|---|---|\n"
      "| batterycenter/embed 1.2.19 | 短说明 |\n"
      "| nlohmann/json 3.12.0 | 短说明 |\n";
  st::ui::MarkdownView view{std::string(kDoc)};
  (void)render(view, theme, kCanvasWidth, kCanvasHeight);
  ST_CHECK(view.invoke_action("select_all", {}));
  const std::string rendered = view.selected_text();
  std::string squashed;
  for (const char raw : rendered) {
    if (raw != ' ' && raw != '\n' && raw != '\t') squashed += raw;
  }
  // 包名完整（不被断在词中 / 不被截断）。
  ST_CHECK(squashed.find("batterycenter/embed") != std::string::npos);
  ST_CHECK(squashed.find("nlohmann/json") != std::string::npos);
}

ST_TEST(md_view_table_wrap_keeps_all_cells_content) {
  // 单元格折行的**完整性**回归：旧实现把列等比缩放再 `ellipsize`，
  // 于是长表格每格都以 `...` 结尾（用户：“截断是灾难级的”）。
  // 现在内容一字不丢（折行承担溢出）。
  //
  // 反向验证：把 `port.wrap` 换回单行 `ellipsize`，本用例变红（已验）。
  const st::ui::Theme theme = st::ui::Theme::light();
  // 造一张**宽窄差异极大**的表（正是本仓 README 的形态）：长描述列 + 短关键词列。
  constexpr std::string_view kDoc =
      "| 依赖 | 用途 |\n"
      "|---|---|\n"
      "| batterycenter/embed 1.2.19 | 编译期资源嵌入（生成期由 stpm 原生实现，不引入 CMake） |\n";
  st::ui::MarkdownView view{std::string(kDoc)};
  (void)render(view, theme, kCanvasWidth, kCanvasHeight);
    ST_CHECK(view.invoke_action("select_all", {}));
  const std::string rendered = view.selected_text();
  std::string squashed;
  for (const char raw : rendered) {
    if (raw != ' ' && raw != '\n' && raw != '\t') squashed += raw;
  }
  ST_CHECK(squashed.find("batterycenter/embed1.2.19") != std::string::npos);
}

ST_TEST(md_view_copy_action_prefers_selection) {
  // copy 动作：无选择 → 拷**原文**（源码）；有选择 → 拷**选中纯文本**。
  // 用 HostFocus 的剪贴板桩接住写入值（“谁把什么传给了剪贴板”）。
  struct ClipboardHost : st::ui::HostFocus {
    auto set_keyboard_focus(st::ui::Element*) -> bool override { return false; }
    auto host_clipboard_text() -> std::string override { return {}; }
    auto host_set_clipboard_text(std::string_view text) -> bool override {
      if (written.empty()) written = std::string(text);
      return true;
    }
    std::string written{};
  };

  const st::ui::Theme theme = st::ui::Theme::light();
  st::ui::MarkdownView view{std::string(kSample)};
  ClipboardHost host;
  view.set_host(&host);
  (void)render(view, theme, kCanvasWidth, kCanvasHeight);

  // ① 无选择：拷原文（含 Markdown 标记，如 `# `）。
  ST_CHECK(view.invoke_action("copy", {}));
  ST_REQUIRE(!host.written.empty());
  ST_CHECK(host.written == view.markdown());
  ST_CHECK(host.written.find("#") != std::string::npos);

  // ② 有选择：拷选中纯文本（无 Markdown 标记的正文行）。
  host.written.clear();
  ST_CHECK(view.invoke_action("select_all", {}));
  ST_CHECK(view.invoke_action("copy", {}));
  ST_REQUIRE(!host.written.empty());
  ST_CHECK(host.written == view.selected_text());
  ST_CHECK(host.written.find("霜天 Markdown 视图") != std::string::npos);
}
