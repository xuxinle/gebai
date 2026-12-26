// 光栅化正确性回归测试：把「曾在真实界面里出问题」的几何场景全部固化为断言。
//
// 覆盖的三类真实缺陷（均已修复，此处防止回归）：
// ① **填充必须隐式闭合子路径**：字体轮廓普遍不含显式 Close，缺闭合边时环绕数不归零、
//    填充一路向右溢出（CJK 带口部首字形糊成黑块）。
// ② **覆盖率是带符号量**：非零环绕规则下孔洞处相邻轮廓符号相反、累加为 0——
//    画布侧必须取绝对值作为不透明度，否则逆时针轮廓整片丢失（圆角/阴影/字形全失效）。
// ③ **多轮廓相对方向决定孔洞**：外轮廓与内轮廓方向相反时中间必须镂空。

#include "st/raster/canvas.hpp"
#include "st/raster/paint.hpp"
#include "st/math/path.hpp"
#include "st/test/test.hpp"
#include "st/text/text.hpp"

namespace {

/// 画布内非透明像素数。
[[nodiscard]] auto ink_count(const st::raster::Canvas& canvas) -> std::size_t {
  std::size_t count = 0;
  for (const auto pixel : canvas.pixels()) {
    if ((pixel & 0xFFU) != 0U) ++count;
  }
  return count;
}

[[nodiscard]] auto pixel_alpha(const st::raster::Canvas& canvas, int x, int y) -> unsigned {
  return canvas.pixel_at(x, y).a;
}

/// 同一圆角矩形用两种画法逐像素比对：
///   ·経 `fill_rect(radius)`（内部会拆成三带）
///   · `fill_path(add_rounded_rect)`（整块光栅化，改造前的行为）
/// 返回差异像素数与最大通道差。
struct EquivResult {
  int diff_pixels{0};
  int max_channel{0};
};

[[nodiscard]] auto round_rect_equivalence(st::math::Rect rect, float radius,
                                          st::math::Color color, float opacity) -> EquivResult {
  using st::raster::Canvas;
  const int w = 200, h = 160;

  Canvas via_path = Canvas::for_logical_size(w, h, 1.0f);
  via_path.clear(st::math::Color{250, 250, 252, 255});
  st::math::Path path;
  path.add_rounded_rect(rect, radius);
  via_path.fill_path(path, st::raster::Paint::solid(color), {.opacity = opacity});

  Canvas via_rect = Canvas::for_logical_size(w, h, 1.0f);
  via_rect.clear(st::math::Color{250, 250, 252, 255});
  via_rect.fill_rect(rect, st::raster::Paint::solid(color), radius, {.opacity = opacity});

  EquivResult result;
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      const auto a = via_path.pixel_at(x, y);
      const auto b = via_rect.pixel_at(x, y);
      int worst = 0;
      worst = std::max(worst, std::abs(static_cast<int>(a.r) - static_cast<int>(b.r)));
      worst = std::max(worst, std::abs(static_cast<int>(a.g) - static_cast<int>(b.g)));
      worst = std::max(worst, std::abs(static_cast<int>(a.b) - static_cast<int>(b.b)));
      worst = std::max(worst, std::abs(static_cast<int>(a.a) - static_cast<int>(b.a)));
      if (worst > 0) {
        ++result.diff_pixels;
        result.max_channel = std::max(result.max_channel, worst);
      }
    }
  }
  return result;
}

}  // namespace

// —— ③.5 DPI≠1 时大圆角矩形（超几何贴图上限 256×256）的底色不得丢 ——
//
// 缺陷现场（2026-12-25，下拉面板）：`fill_rect(radius>0)` 在面积超几何贴图上上限
// （256×256）后走「三带拆分」，而三带的裁剪调了逻辑口径的 `push_clip_rect`
// ——那时 `rect` 已乘过 `device_scale`（物理坐标），再乘一次 → 裁剪区整块落在画布外
// → 交集为空 → **底色整块丢**（描边与文字走 `fill_path` 不受影响）。
// 实测：DPI 1.5 下 750×136 的下拉面板只剩文字与边框，背景透明。
//
// 现有等价用例全是 scale=1.0，所以一直没拦到。这条钉住 DPI≠1 下的“填充物存在”。
ST_TEST(fill_large_round_rect_keeps_paint_at_non_unit_dpi) {
  using st::math::Color;
  using st::math::Rect;
  // 750×136 @1.5 = 1125×204 → 229500 物理像素（> 256×256=65536）→ 走三带拆分。
  const Rect box{40.0f, 30.0f, 750.0f, 136.0f};
  const float radius = 10.0f;
  for (const float scale : {1.0f, 1.25f, 1.5f, 2.0f}) {
    st::raster::Canvas canvas = st::raster::Canvas::for_logical_size(900, 300, scale);
    canvas.clear(Color::rgba(0, 0, 0, 0));
    canvas.fill_rect(box, st::raster::Paint::solid(Color::rgb(21, 21, 26)), radius);
    // 中心点必须填上（物理像素坐标 = 逻辑 × scale）。
    const int cx = static_cast<int>((box.x + box.width * 0.5f) * scale);
    const int cy = static_cast<int>((box.y + box.height * 0.5f) * scale);
    ST_CHECK(canvas.pixel_at(cx, cy).a == 255U);
    ST_CHECK(canvas.pixel_at(cx, cy).r == 21);
    // 中带上下沿之外（但仍在矩形内）也必须是实底（三带各自都要生效）。
    ST_CHECK(canvas.pixel_at(static_cast<int>(80 * scale), static_cast<int>(40 * scale)).a == 255U);
    ST_CHECK(canvas.pixel_at(static_cast<int>(80 * scale), static_cast<int>(150 * scale)).a == 255U);
    // 矩形外（远右）不得被填到（裁剪不能丢得过头）。
    ST_CHECK(canvas.pixel_at(static_cast<int>(880 * scale), cy).a == 0U);
  }
}

// —— ① 未闭合子路径按填充语义隐式闭合 ——
ST_TEST(fill_closes_open_subpath_implicitly) {
  // 一个"开口"的三角形（缺最后一条边）：填充必须补上闭合边，面积等于闭合三角形
  st::math::Path open_triangle;
  open_triangle.move_to({20.0f, 10.0f});
  open_triangle.line_to({60.0f, 10.0f});
  open_triangle.line_to({60.0f, 50.0f});
  // 故意不 close

  st::raster::Canvas canvas = st::raster::Canvas::for_logical_size(80, 60, 1.0f);
  canvas.clear(st::math::Color{0, 0, 0, 0});
  canvas.fill_path(open_triangle, st::raster::Paint::solid(st::math::Color::rgb(0, 0, 0)));

  // 直角三角形：两直角边各 40px → 800px²（±抗锯齿容差）
  const std::size_t ink = ink_count(canvas);
  ST_CHECK(ink > 700);
  ST_CHECK(ink < 900);
  // 开口方向（右侧）不得溢出到 x>60 或 y>50 之外
  ST_CHECK_EQ(pixel_alpha(canvas, 70, 30), 0U);
  ST_CHECK_EQ(pixel_alpha(canvas, 40, 55), 0U);
  // 三角形内部必须被填充
  ST_CHECK(pixel_alpha(canvas, 50, 20) > 200U);
}

ST_TEST(fill_nested_contours_leave_hole) {
  // 外方框（顺时针）+ 内方框（逆时针）→ 中间镂空（非零环绕规则）
  st::math::Path path;
  path.move_to({10.0f, 10.0f});
  path.line_to({70.0f, 10.0f});
  path.line_to({70.0f, 70.0f});
  path.line_to({10.0f, 70.0f});
  path.close();
  path.move_to({30.0f, 30.0f});
  path.line_to({30.0f, 50.0f});
  path.line_to({50.0f, 50.0f});
  path.line_to({50.0f, 30.0f});
  path.close();

  st::raster::Canvas canvas = st::raster::Canvas::for_logical_size(80, 80, 1.0f);
  canvas.clear(st::math::Color{0, 0, 0, 0});
  canvas.fill_path(path, st::raster::Paint::solid(st::math::Color::rgb(0, 0, 0)));

  ST_CHECK_EQ(pixel_alpha(canvas, 40, 40), 0U);  // 孔洞
  ST_CHECK(pixel_alpha(canvas, 20, 40) > 200U);  // 边框
  ST_CHECK(pixel_alpha(canvas, 40, 20) > 200U);
}

// —— ② 带符号覆盖率不能整片丢弃 ——
ST_TEST(fill_counter_clockwise_contour_is_visible) {
  // 只画一个**逆时针**方框（覆盖率为负）：取绝对值后仍须正常填充
  st::math::Path ccw;
  ccw.move_to({10.0f, 10.0f});
  ccw.line_to({10.0f, 50.0f});
  ccw.line_to({50.0f, 50.0f});
  ccw.line_to({50.0f, 10.0f});
  ccw.close();

  st::raster::Canvas canvas = st::raster::Canvas::for_logical_size(60, 60, 1.0f);
  canvas.clear(st::math::Color{0, 0, 0, 0});
  canvas.fill_path(ccw, st::raster::Paint::solid(st::math::Color::rgb(0, 0, 0)));
  ST_CHECK(pixel_alpha(canvas, 30, 30) > 200U);
  ST_CHECK(ink_count(canvas) > 1400);  // ≈ 40×40
}

// —— ③ 真实字体：CJK 多轮廓字形（口部首）不得糊成实心块 ——
ST_TEST(font_cjk_glyph_renders_with_counters) {
  auto stack = st::text::FontStack::system_default();
  if (!stack) return;  // 无系统字体（精简环境）时跳过
  st::text::TextRenderer renderer(*stack);

  const auto render_alpha = [&renderer](std::string_view text, int width, int height) {
    st::raster::Canvas canvas = st::raster::Canvas::for_logical_size(width, height, 1.0f);
    canvas.clear(st::math::Color{0, 0, 0, 0});
    (void)renderer.draw(canvas, text, {8.0f, 8.0f}, 64.0f, st::math::Color::rgb(0, 0, 0));
    return canvas;
  };

  // 「口」：应当有镂空（内部像素为 0）——曾因缺闭合边渲染为实心块
  const auto mouth = render_alpha("口", 96, 96);
  const int cx = mouth.physical_width() / 2;
  const int cy = mouth.physical_height() / 2;
  ST_CHECK(pixel_alpha(mouth, cx, cy) < 40U);           // 内部镂空
  ST_CHECK(ink_count(mouth) > 100U);                    // 但确实画了笔画
  const auto solid_fraction = [&mouth]() {
    std::size_t dark = 0;
    for (const auto pixel : mouth.pixels()) {
      if ((pixel & 0xFFU) > 128U) ++dark;
    }
    return static_cast<double>(dark) / static_cast<double>(mouth.pixels().size());
  }();
  ST_CHECK(solid_fraction < 0.45);  // 不是"整块填满"

  // 「叫」（口 + 丩）：右侧部件也必须落墨——按"墨迹包围盒的右半部分"判定，
  // 这样与字号/边距无关（只要求右侧部件确实参与绘制，而不是整个字糊在左边）。
  const auto both = render_alpha("叫", 128, 96);
  int min_x = both.physical_width();
  int max_x = 0;
  for (int y = 0; y < both.physical_height(); ++y) {
    for (int x = 0; x < both.physical_width(); ++x) {
      if (pixel_alpha(both, x, y) > 40U) {
        min_x = std::min(min_x, x);
        max_x = std::max(max_x, x);
      }
    }
  }
  ST_CHECK(max_x > min_x);
  const int middle = min_x + (max_x - min_x) / 2;
  std::size_t right_ink = 0;
  for (int y = 0; y < both.physical_height(); ++y) {
    for (int x = middle; x <= max_x; ++x) {
      if (pixel_alpha(both, x, y) > 40U) ++right_ink;
    }
  }
  ST_CHECK(right_ink > 120);  // 右侧部件确实被绘制
  // 字形整体宽度应显著大于单个「口」（口约 1em 的 0.55 宽）
  ST_CHECK(static_cast<float>(max_x - min_x) > 30.0f);
}

ST_TEST(font_multi_contour_glyphs_keep_holes_across_scripts) {
  auto stack = st::text::FontStack::system_default();
  if (!stack) return;
  st::text::TextRenderer renderer(*stack);

  const auto dark_ratio = [&renderer](std::string_view text) {
    st::raster::Canvas canvas = st::raster::Canvas::for_logical_size(120, 120, 1.0f);
    canvas.clear(st::math::Color{0, 0, 0, 0});
    (void)renderer.draw(canvas, text, {8.0f, 8.0f}, 72.0f, st::math::Color::rgb(0, 0, 0));
    std::size_t dark = 0;
    for (const auto pixel : canvas.pixels()) {
      if ((pixel & 0xFFU) > 128U) ++dark;
    }
    return static_cast<double>(dark) / static_cast<double>(canvas.pixels().size());
  };

  // 典型"带孔"字形：Latin 的 O、B 与 CJK 的回、国——墨迹占比都不该接近满块
  for (const std::string_view text : {std::string_view{"O"}, std::string_view{"B"},
                                      std::string_view{"回"}, std::string_view{"国"}}) {
    const double ratio = dark_ratio(text);
    ST_CHECK(ratio > 0.02);   // 确实画了
    ST_CHECK(ratio < 0.45);   // 但没糊成实心
  }
}

// —— ④ 圆角矩形拆分绘制必须与整块光栅化**逐像素等价** ——
//
// `fill_rect(radius > 0)` 内部把矩形拆成「上带 + 中直角带 + 下带」三块绘制，
// 中间带因此能走整行 `blend_span`（实测单次快 1.7~3.0 倍：
// 1600x1000 0.562→0.333ms、800x600 0.199→0.100ms、400x300 0.079→0.027ms）。
//
// 拆分靠裁剪矩形切带，因此**分界必须对齐到整像素**——`push_clip_rect` 会对裁剪
// 矩形向外取整，分界落在非整数上时相邻带会重叠一个像素行、半透明颜色变深。
// 实测未对齐时：非整坐标 4 像素差（最大通道差 35）、非整尺寸 2 像素差（24）。
//
// 本用例零容差锁住这条边界。
ST_TEST(fill_round_rect_split_matches_path_rasterization) {
  using st::math::Color;
  using st::math::Rect;

  const Color ink = Color::rgb(60, 90, 160);
  const Color translucent{200, 60, 60, 128};

  struct Case {
    const char* name;
    Rect rect;
    float radius;
    Color color;
    float opacity;
  };
  const Case cases[] = {
    {"对齐整数坐标", Rect{20.0f, 20.0f, 120.0f, 80.0f}, 8.0f, ink, 1.0f},
    {"非整坐标", Rect{20.4f, 20.7f, 120.0f, 80.0f}, 8.0f, ink, 1.0f},
    {"非整尺寸", Rect{20.0f, 20.0f, 120.5f, 80.5f}, 8.0f, ink, 1.0f},
    {"半透明色", Rect{20.0f, 20.0f, 120.0f, 80.0f}, 8.0f, translucent, 1.0f},
    {"opacity 0.5", Rect{20.0f, 20.0f, 120.0f, 80.0f}, 8.0f, ink, 0.5f},
    {"大圆角", Rect{20.0f, 20.0f, 120.0f, 80.0f}, 24.0f, ink, 1.0f},
    {"胶囊半径", Rect{20.0f, 20.0f, 120.0f, 40.0f}, 20.0f, ink, 1.0f},
    {"极扁", Rect{20.0f, 20.0f, 150.0f, 12.0f}, 4.0f, ink, 1.0f},
  };

  for (const auto& c : cases) {
    const EquivResult r = round_rect_equivalence(c.rect, c.radius, c.color, c.opacity);
    // 零容差：拆分与整块必须是同一批像素。
    ST_CHECK(r.diff_pixels == 0);
    ST_CHECK(r.max_channel == 0);
  }
}

ST_TEST(fill_rect_clamps_radius_to_half_short_side) {
  // 圆角超过短边一半时必须夹到一半（CSS `border-radius` 语义）：于是“半径 >= 半边长”
  // 全部等价于胶囊。
  //
  // 为何专门一条：`radius_pill` / `RadiusMode::Pill` 是 **999 哨兵值**，而这个字段
  // 会被直接传到绘制层。不夹取就会把圆角矩形画成巨大椭圆——实测现场：胶囊输入框
  // 随内容长高后，整个内容区被一块白色椭圆吞掉（属性全对、只有画面错）。
  using st::math::Color;
  using st::math::Rect;

  const Color ink = Color::rgb(60, 90, 160);
  // 短边 40 → 夹到 20。给 20 / 999 / 1e6 应当得到**完全相同**的像素。
  const Rect box{10.0f, 10.0f, 200.0f, 40.0f};
  const EquivResult at_limit = round_rect_equivalence(box, 20.0f, ink, 1.0f);
  ST_CHECK(at_limit.diff_pixels == 0);

  // 用“与胶囊半径的像素等价”来判：把 999 当半径画，结果应与 20 一致。
  for (const float huge : {999.0f, 100000.0f}) {
    st::raster::Canvas huge_canvas = st::raster::Canvas::for_logical_size(256, 64, 1.0f);
    huge_canvas.clear(Color::rgba(0, 0, 0, 0));
    huge_canvas.fill_rect(box, st::raster::Paint::solid(ink), huge);

    st::raster::Canvas capped_canvas = st::raster::Canvas::for_logical_size(256, 64, 1.0f);
    capped_canvas.clear(Color::rgba(0, 0, 0, 0));
    capped_canvas.fill_rect(box, st::raster::Paint::solid(ink), 20.0f);

    const auto huge_pixels = huge_canvas.pixels();
    const auto capped_pixels = capped_canvas.pixels();
    ST_CHECK(huge_pixels.size() == capped_pixels.size());
    std::size_t diff = 0;
    for (std::size_t i = 0; i < huge_pixels.size() && i < capped_pixels.size(); ++i) {
      if (huge_pixels[i] != capped_pixels[i]) ++diff;
    }
    ST_CHECK(diff == 0);
  }
}
