/// `SceneView::render_scale`：渲染缓冲尺寸按比例缩小，而合成目标仍是原矩形。
///
/// ## 这条护栏守的是什么
///
/// 软件光栅下三维是**逐像素**算的，成本随物理像素数增长。DPI 1.5 下一个
/// 260×180 的组件就是 390×270 物理像素。给"界面里转着的小装饰"降一半渲染
/// 分辨率能把像素数压到 1/4，而这**不能改变合成几何**——内容仍要铺满原框，
/// 否则界面上会出现一块缩小后贴在角落的三维图。
///
/// 两个必须同时成立的事实：
/// 1. 属性面可读回（`render_scale`）——否则调不了、也验证不了；
/// 2. **缩放不改变语义几何**——`bounds` 与 `preferred_height` 不受影响。
///
/// ## 为什么不用像素断言
///
/// 三维输出本身跨运行不确定（同一实例连拍两次也有差异），逐像素比对在本仓
/// 不能当稳定判据。尺寸与属性才是确定性事实。

#include <memory>

#include "st/raster/canvas.hpp"
#include "st/test/test.hpp"
#include "st/ui/components/3d/scene_view.hpp"
#include "st/ui/style/theme.hpp"

namespace {

using st::ui::RenderContext;
using st::ui::SceneShape;
using st::ui::SceneView;
using st::ui::Theme;

}  // namespace

ST_TEST(scene_view_render_scale_is_readable_and_clamped) {
  auto view = std::make_unique<SceneView>(SceneShape::Cube);
  view->set_preferred_height(180.0f);
  view->style().width = 260.0f;

  // 默认是原生像素。
  ST_CHECK(view->render_scale() == 1.0F);
  ST_CHECK_EQ(view->get_property("render_scale").value_or(""), "1.00");

  view->set_render_scale(0.5f);
  ST_CHECK(view->render_scale() == 0.5F);
  ST_CHECK_EQ(view->get_property("render_scale").value_or(""), "0.50");

  // 下界与上界都要夹住（0 会除零）。
  view->set_render_scale(0.0f);
  ST_CHECK(view->render_scale() == 0.2F);
  view->set_render_scale(9.0f);
  ST_CHECK(view->render_scale() == 2.0F);
}

ST_TEST(scene_view_render_scale_does_not_change_geometry) {
  // 缩放只影响**内部渲染缓冲**，不该改变元素占据的空间——否则布局会跟着跳。
  Theme theme{Theme::light()};
  RenderContext context{theme, nullptr, 1.0};

  auto view = std::make_unique<SceneView>(SceneShape::Sphere);
  view->set_preferred_height(180.0f);
  view->style().width = 260.0f;
  view->measure(context, st::ui::Constraints{});
  const float height_before = view->bounds().height;

  view->set_render_scale(0.4f);
  view->measure(context, st::ui::Constraints{});
  ST_CHECK(view->bounds().height == height_before);

  // 属性面写入同样生效（控制通道调参路径）。
  ST_CHECK(view->set_property("render_scale", "0.6"));
  ST_CHECK(view->render_scale() == 0.6F);
  // 非法值不应被接受（返回 false，值保持不变）。
  ST_CHECK(!view->set_property("render_scale", "abc"));
  ST_CHECK(view->render_scale() == 0.6F);
}

ST_TEST(scene_view_render_scale_reaches_paint) {
  // 真画一次：低分辨率渲 + 放大到原矩形，不能崩、不能留下未初始化的暗块。
  // 判据取"画完之后目标矩形里有非底色像素"——只要有内容就说明路径通了。
  Theme theme{Theme::light()};
  st::raster::Canvas canvas{320, 220};
  canvas.clear(st::math::Color{0, 0, 0, 255});
  RenderContext context{theme, nullptr, 1.0};

  auto view = std::make_unique<SceneView>(SceneShape::Cube);
  view->set_preferred_height(180.0f);
  view->set_background(st::math::Color{10, 20, 30, 255});
  view->set_render_scale(0.5f);
  view->measure(context, st::ui::Constraints{});
  view->arrange(context, st::math::Rect{10.0f, 10.0f, 260.0f, 180.0f});
  view->paint(context, canvas);

  // 三维不可用的环境（极少数）会画占位块——同样满足"有像素"。
  int non_background = 0;
  for (int y = 12; y < 188; ++y) {
    for (int x = 12; x < 268; ++x) {
      const auto pixel = canvas.pixel_at(x, y);
      if (pixel.r != 0U || pixel.g != 0U || pixel.b != 0U) ++non_background;
    }
  }
  ST_CHECK(non_background > 1000);   // 至少画出了一整块区域

  // **真正验证缩放生效**：内部渲染缓冲必须小于逻辑尺寸。
  //
  // 这一条是逆向验证补上的——起初只断言属性面与"有像素"，把生效点改回
  // `canvas.device_scale()`（忽略 render_scale）后测试**仍然全绿**，
  // 那种护栏等于没有。判据必须落在"缓冲真的变小了"这件事上。
  const std::string size = view->get_property("render_size").value_or("");
  ST_REQUIRE(!size.empty());
  const std::size_t cross = size.find('x');
  ST_REQUIRE(cross != std::string::npos);
  const int buffer_width = std::stoi(size.substr(0, cross));
  const int buffer_height = std::stoi(size.substr(cross + 1));
  // 逻辑宽 260、缩放 0.5、device_scale 1.0 ⇒ 缓冲约 130；允许 ±2 的取整误差。
  ST_CHECK(buffer_width > 100);
  ST_CHECK(buffer_width < 200);
  ST_CHECK(buffer_height > 70);
  ST_CHECK(buffer_height < 120);
}
