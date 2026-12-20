/// `ImageView`：位图展示组件的加载、缩放策略、属性面与真实像素。
///
/// ## 守的是什么
///
/// | 不变量 | 腐烂形态 |
/// |---|---|
/// | 加载失败时**保留**旧图并报 `error` | 重选文件点错一次，已有画面消失 |
/// | `set_property("src")` 加载失败仍返回 true | `set` 回包说"没写进去"，而路径其实写了 |
/// | 四种 `fit` 的落点几何 | `contain` 被拉扁、`cover` 把主体裁掉 |
/// | 圆角裁切真的生效 | 图盖住卡片圆角，看着像"边框没画" |
/// | 属性面自洽（可写/只读各司其职） | 声明的名字写不进去 / 读不到 |
///
/// 像素断言用**纯色小图**：解码器自己的正确性不由本用例负责（`codec` 那边有覆盖），
/// 这里要验的是"图有没有按策略摆对位置、有没有被裁对"。

#include <cstdint>
#include <string>
#include <vector>

#include "st/test/test.hpp"

#include "st/codec/png.hpp"
#include "st/raster/canvas.hpp"
#include "st/ui/components/basic/image_view.hpp"
#include "st/ui/style/theme.hpp"
#include "st/ui/core/ui_root.hpp"

namespace {

using st::math::Color;
using st::math::Point;
using st::math::Rect;

/// 造一张纯色 RGBA 的 PNG 字节（`codec` 的错误由它自己的用例负责）。
[[nodiscard]] auto solid_png(std::uint32_t width, std::uint32_t height, Color color)
    -> std::vector<std::uint8_t> {
  st::codec::PngImage image{};
  image.width = width;
  image.height = height;
  image.rgba.resize(static_cast<std::size_t>(width) * height * 4U);
  for (std::size_t i = 0; i < image.rgba.size(); i += 4U) {
    image.rgba[i + 0U] = color.r;
    image.rgba[i + 1U] = color.g;
    image.rgba[i + 2U] = color.b;
    image.rgba[i + 3U] = color.a;
  }
  auto bytes = st::codec::png_encode(image, 1);
  if (!bytes.has_value()) return {};
  return *bytes;
}

/// 让元素拿到确定的几何（`bounds_` 由 `arrange` 写）。
void layout_at(st::ui::Element& element, Rect rect) {
  st::ui::RenderContext context{st::ui::Theme::dark(), nullptr, 0.0};
  element.measure(context, st::ui::Constraints{rect.width, rect.height, 0.0f, 0.0f});
  element.arrange(context, rect);
}

/// 把元素画进一张已知底色的画布（便于判"这里到底有没有图"）。
[[nodiscard]] auto render(const st::ui::Element& element, int width, int height, Color background)
    -> st::raster::Canvas {
  st::raster::Canvas canvas(width, height);
  canvas.clear(background);
  st::ui::RenderContext context{st::ui::Theme::dark(), nullptr, 0.0};
  element.paint(context, canvas);
  return canvas;
}

constexpr Color kPage{0x10, 0x20, 0x30, 0xFF};
constexpr Color kRed{0xFF, 0x00, 0x00, 0xFF};

[[nodiscard]] auto near(Color a, Color b, int tolerance = 6) -> bool {
  // 半透明边缘与双线性采样会有 ±几级的偏差，比较时给容差。
  return std::abs(static_cast<int>(a.r) - static_cast<int>(b.r)) <= tolerance &&
         std::abs(static_cast<int>(a.g) - static_cast<int>(b.g)) <= tolerance &&
         std::abs(static_cast<int>(a.b) - static_cast<int>(b.b)) <= tolerance;
}

}  // namespace

ST_TEST(image_view_loads_bytes_and_reports_source_size) {
  st::ui::ImageView view;
  const auto png = solid_png(40, 20, kRed);
  ST_REQUIRE(!png.empty());
  ST_CHECK(view.set_source_bytes(png));
  ST_CHECK(view.has_image());
  ST_CHECK_EQ(view.format(), std::string("png"));
  ST_CHECK(view.error().empty());
  const auto size = view.source_size();
  ST_CHECK_NEAR(size.width, 40.0f, 1e-3f);
  ST_CHECK_NEAR(size.height, 20.0f, 1e-3f);
  // `set_source_bytes` 不认路径：它没有文件来源。
  ST_CHECK(view.source_path().empty());
}

ST_TEST(image_view_alpha_channel_survives_decode) {
  // 带 alpha 的图必须**真的**透出底色。这一条抓的是"解码输出预乘了"
  //（那样半透明像素会被画成偏暗的实色）。
  st::ui::ImageView view;
  const auto png = solid_png(16, 16, Color{0xFF, 0x00, 0x00, 0x00});   // 全透明红
  ST_REQUIRE(!png.empty());
  ST_REQUIRE(view.set_source_bytes(png));
  layout_at(view, Rect{0.0f, 0.0f, 16.0f, 16.0f});
  auto canvas = render(view, 16, 16, kPage);
  const Color pixel = canvas.pixel_at_point(Point{8.0f, 8.0f});
  ST_CHECK(near(pixel, kPage, 4));
}

ST_TEST(image_view_fit_contain_keeps_aspect_and_centers) {
  // 40x20 的图放进 100x100 的框：contain 应得 100x50，纵向居中 → y=25。
  st::ui::ImageView view;
  ST_REQUIRE(view.set_source_bytes(solid_png(40, 20, kRed)));
  view.set_fit(st::ui::ImageView::Fit::Contain);
  layout_at(view, Rect{0.0f, 0.0f, 100.0f, 100.0f});
  const Rect rect = view.image_rect();
  ST_CHECK_NEAR(rect.x, 0.0f, 0.01f);
  ST_CHECK_NEAR(rect.y, 25.0f, 0.01f);
  ST_CHECK_NEAR(rect.width, 100.0f, 0.01f);
  ST_CHECK_NEAR(rect.height, 50.0f, 0.01f);
}

ST_TEST(image_view_fit_cover_fills_and_overflows) {
  // 同样的图与原框：cover 应得 200x100，横向溢出 → x=-50（居中裁切）。
  st::ui::ImageView view;
  ST_REQUIRE(view.set_source_bytes(solid_png(40, 20, kRed)));
  view.set_fit(st::ui::ImageView::Fit::Cover);
  layout_at(view, Rect{0.0f, 0.0f, 100.0f, 100.0f});
  const Rect rect = view.image_rect();
  ST_CHECK_NEAR(rect.x, -50.0f, 0.01f);
  ST_CHECK_NEAR(rect.y, 0.0f, 0.01f);
  ST_CHECK_NEAR(rect.width, 200.0f, 0.01f);
  ST_CHECK_NEAR(rect.height, 100.0f, 0.01f);
  // 溢出部分被 `bounds_` 裁掉：左右边缘之外不画。
  auto canvas = render(view, 160, 100, kPage);
  ST_CHECK(near(canvas.pixel_at_point(Point{50.0f, 50.0f}), kRed));
  ST_CHECK(near(canvas.pixel_at_point(Point{155.0f, 50.0f}), kPage));   // 裁掉了
}

ST_TEST(image_view_fit_fill_stretches_and_none_keeps_original_size) {
  st::ui::ImageView view;
  ST_REQUIRE(view.set_source_bytes(solid_png(40, 20, kRed)));
  view.set_fit(st::ui::ImageView::Fit::Fill);
  layout_at(view, Rect{0.0f, 0.0f, 100.0f, 100.0f});
  ST_CHECK_NEAR(view.image_rect().width, 100.0f, 0.01f);
  ST_CHECK_NEAR(view.image_rect().height, 100.0f, 0.01f);

  view.set_fit(st::ui::ImageView::Fit::None);
  layout_at(view, Rect{0.0f, 0.0f, 100.0f, 100.0f});
  // 原始尺寸 40x20 居中：x=(100-40)/2=30、y=(100-20)/2=40。
  ST_CHECK_NEAR(view.image_rect().x, 30.0f, 0.01f);
  ST_CHECK_NEAR(view.image_rect().y, 40.0f, 0.01f);
  ST_CHECK_NEAR(view.image_rect().width, 40.0f, 0.01f);
  ST_CHECK_NEAR(view.image_rect().height, 20.0f, 0.01f);
}

ST_TEST(image_view_rounded_clip_hides_corners) {
  // 圆角 8 的 60x60 图：角上的像素必须是底色（没被图盖住）。
  st::ui::ImageView view;
  ST_REQUIRE(view.set_source_bytes(solid_png(60, 60, kRed)));
  view.style().radius = 8.0f;
  layout_at(view, Rect{0.0f, 0.0f, 60.0f, 60.0f});
  auto canvas = render(view, 60, 60, kPage);
  ST_CHECK(near(canvas.pixel_at_point(Point{30.0f, 30.0f}), kRed));   // 中心是图
  ST_CHECK(near(canvas.pixel_at_point(Point{1.0f, 1.0f}), kPage));    // 左上角被裁
  ST_CHECK(near(canvas.pixel_at_point(Point{58.0f, 58.0f}), kPage));  // 右下角被裁
}

ST_TEST(image_view_failed_load_keeps_previous_image_and_reports_error) {
  st::ui::ImageView view;
  ST_REQUIRE(view.set_source_bytes(solid_png(8, 8, kRed)));
  const float width_before = view.source_size().width;

  // 坏字节：解码失败 → 报错、**保留**旧图。
  const std::vector<std::uint8_t> garbage{0x00, 0x01, 0x02, 0x03, 0x04};
  ST_CHECK(!view.set_source_bytes(garbage));
  ST_CHECK(!view.error().empty());
  ST_CHECK(view.has_image());
  ST_CHECK_NEAR(view.source_size().width, width_before, 1e-3f);

  // 成功后错误必须清掉（否则界面永远显示上一次的失败原因）。
  ST_REQUIRE(view.set_source_bytes(solid_png(4, 4, kRed)));
  ST_CHECK(view.error().empty());
}

ST_TEST(image_view_property_surface_is_consistent) {
  st::ui::ImageView view;
  ST_REQUIRE(view.set_source_bytes(solid_png(12, 34, kRed)));

  // 只读面读得到。
  ST_CHECK_EQ(*view.get_property("loaded"), std::string("true"));
  ST_CHECK_EQ(*view.get_property("format"), std::string("png"));
  ST_CHECK_EQ(*view.get_property("image_width"), std::string("12"));
  ST_CHECK_EQ(*view.get_property("image_height"), std::string("34"));

  // 可写面真能写。
  ST_CHECK(view.set_property("fit", "cover"));
  ST_CHECK(view.fit() == st::ui::ImageView::Fit::Cover);
  ST_CHECK(!view.set_property("fit", "瞎写"));   // 非法值不假装成功
  ST_CHECK(view.set_property("placeholder", "拖一张图进来"));
  ST_CHECK_EQ(*view.get_property("placeholder"), std::string("拖一张图进来"));

  // `src` 写空 = 清空（且不算失败）。
  ST_CHECK(view.set_property("src", ""));
  ST_CHECK(!view.has_image());
  ST_CHECK(view.error().empty());

  // 两张表不重叠（既有契约：可写 ∩ 只读 = ∅）。
  const auto writable = view.property_names();
  const auto readonly = view.readonly_property_names();
  for (const auto& each : writable) {
    ST_CHECK(std::find(readonly.begin(), readonly.end(), each) == readonly.end());
  }
  // 名字表必须完整（既有契约：声明即可见）。
  ST_CHECK(std::find(writable.begin(), writable.end(), "fit") != writable.end());
  ST_CHECK(std::find(readonly.begin(), readonly.end(), "error") != readonly.end());
}

ST_TEST(image_view_src_property_returns_true_even_when_decode_fails) {
  // 语义边界：`src` 是"把路径设成这个值"，设进去就成功；解码失败经 `error` 暴露。
  // 若这里返回 false，控制通道的 `set` 回包会说"没写进去"——而路径其实写了。
  st::ui::ImageView view;
  ST_CHECK(view.set_property("src", "不存在的文件.png"));
  ST_CHECK(!view.error().empty());
  ST_CHECK_EQ(*view.get_property("src"), std::string("不存在的文件.png"));
  ST_CHECK_EQ(*view.get_property("loaded"), std::string("false"));
}

ST_TEST(image_view_clear_action_and_placeholders) {
  st::ui::ImageView view;
  view.set_placeholder("（拖图进来）");
  layout_at(view, Rect{0.0f, 0.0f, 120.0f, 60.0f});
  // 无图时语义文本是占位文案（不是空串——空串会让"这一块是什么"无从断言）。
  ST_CHECK_EQ(view.semantics_text(), std::string("（拖图进来）"));
  ST_CHECK(view.invoke_action("clear", {}));
  ST_CHECK(!view.has_image());
  // 无图时画出来的是底色（不该有残留像素）。
  auto canvas = render(view, 120, 60, kPage);
  ST_CHECK(near(canvas.pixel_at_point(Point{2.0f, 2.0f}), kPage));
}
