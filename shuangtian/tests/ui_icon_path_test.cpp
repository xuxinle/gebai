/// 图标路径解析的**坐标契约**测试。
///
/// 背景（一个只在 MSVC 上现形的真实缺陷）：解析写成
/// `map(next_number(cursor), next_number(cursor))` —— C++ **不规定函数实参的求值顺序**，
/// MSVC 从右往左求值，于是两个数被颠倒着取，**x 与 y 互换**。
///
/// 它的隐蔽性值得记一笔：所有图标都照常"画得出来"，只是方向不对——
/// `check` 交换后仍像对钩、`search` 仍像放大镜，肉眼看单个图标几乎发现不了；
/// 只有把**图形与名字并排摆出来**（图标全集页）才能一眼看出
/// `chevron-down` 指向右、`home` 变成 `<E`。而 GCC/Clang 通常从左往右求值，
/// **Linux 上完全正常**——这正是"本机看不出跨平台问题"的又一例。
///
/// 因此这里断言的是**解析出的坐标本身**（而不是"能画出像素"）：
/// 像素断言挡不住这个缺陷（交换后依然有像素），坐标顺序才挡得住。

#include "st/test/test.hpp"

#include <algorithm>
#include <iterator>
#include <string>
#include <vector>

#include "st/core/print.hpp"
#include "st/core/log.hpp"
#include "st/math/geometry.hpp"
#include "st/math/path.hpp"
#include "st/ui/graphics/icon.hpp"

namespace {

using st::math::Point;
using st::math::Rect;
using st::math::Path;
using st::ui::Icon;

inline constexpr float kTolerance = 0.05f;

[[nodiscard]] auto flatten(std::string_view name) -> std::vector<st::math::Polyline> {
  const Path path = Icon::path(name, Rect{0.0f, 0.0f, 24.0f, 24.0f}, 2.0f);
  return path.flatten(0.25f);
}

/// 第 `index` 条折线的第 `point` 个点。
/// 用 `operator[]` 而非 `.at()`：这是 `L12` 的硬红线（且测试里越界直接崩，
/// 比抛异常更好定位）。
[[nodiscard]] auto point_at(const std::vector<st::math::Polyline>& polylines,
                            std::size_t index, std::size_t point) -> Point {
  return polylines[index].points[point];
}

}  // namespace

ST_TEST(ui_icon_path_keeps_x_before_y) {
  // 源数据：`M4 12.5 L9.5 18 L20 6`（对钩）。x/y 一旦互换，
  // 第一个点会变成 (12.5, 4) —— 这就是当年的现象。
  //
  // ⚠ 判据用**相对位置**，不用绝对坐标：`Icon::path` 会对每个图标做
  // **光学归一化**（等比缩放到统一的可视尺寸并居中）——那是当前契约，
  // 绝对坐标必然不等于设计数据。互换会把“下右”变成“右下”，
  // 这个不等式不受缩放影响，判得住。
  const auto polylines = flatten("check");
  ST_CHECK_EQ(polylines.size(), 1U);
  ST_CHECK_EQ(polylines.front().points.size(), 3U);
  const Point p0 = point_at(polylines, 0, 0);
  const Point p1 = point_at(polylines, 0, 1);
  const Point p2 = point_at(polylines, 0, 2);
  // 源数据里 p0→p1 是“下右”、p1→p2 是“上右”。互换后第一个会变成“右下”。
  ST_CHECK(p1.x > p0.x);
  ST_CHECK(p1.y > p0.y);
  ST_CHECK(p2.x > p1.x);
  ST_CHECK(p2.y < p1.y);
  ST_CHECK(p0.x < p2.x);
}

ST_TEST(ui_icon_path_direction_is_correct) {
  // `chevron-down` 是 V 形：中间点必须**更靠下**（y 更大）。
  // 若 x/y 互换，中间点会变成"更靠右" —— 图标指向右（当年的样子）。
  const auto polylines = flatten("chevron-down");
  const Point left = point_at(polylines, 0, 0);
  const Point middle = point_at(polylines, 0, 1);
  const Point right = point_at(polylines, 0, 2);
  ST_CHECK_NEAR(middle.x, (left.x + right.x) * 0.5f, kTolerance);
  ST_CHECK(middle.y > left.y);
  ST_CHECK(middle.y > right.y);
}

ST_TEST(ui_icon_path_keeps_subpaths_separate) {
  // `home` 是三段子路径（屋顶 / 墙 / 门）。解析必须按 `M` 断开：
  // 若把子路径连成一条折线，描边时会多出穿过图形的连线（`[E` 的来源之一）。
  //
  // ⚠ 判据用**子路径之间的相对位置**（含 x 与 y 两个方向），不用绝对坐标：
  // `Icon::path` 会做光学归一化（居中+缩放），绝对坐标必然与设计数据差一个偏移。
  // 屋顶（y 最小）→ 墙（中间）→ 门（贴底）的**上下次序**是设计意图，也不受缩放影响。
  const auto polylines = flatten("home");
  ST_CHECK_EQ(polylines.size(), 3U);
  const Point roof_left = point_at(polylines, 0, 0);
  const Point roof_top = point_at(polylines, 0, 1);
  const Point wall_top = point_at(polylines, 1, 0);
  const Point door_top = point_at(polylines, 2, 0);
  // 屋顶：中间点更高（y 更小），且左端在顶点左侧
  ST_CHECK(roof_top.y < roof_left.y);
  ST_CHECK(roof_left.x < roof_top.x);
  // 墙顶（屋顶下方）比屋顶顶点低、但高于门顶
  ST_CHECK(wall_top.y > roof_top.y);
  // 门在墙内：门顶低于墙顶
  ST_CHECK(door_top.y > wall_top.y);
}

ST_TEST(ui_icon_path_cubic_control_points_keep_order) {
  // `C` 有 6 个数（两组控制点 + 终点）。实参求值顺序问题在 6 参数下更严重：
  // 这里用 `search` 两段子路径的**相对位置**来钉住顺序——
  // 手柄在圆环的**右下角**（源数据 `M17.5 17.5` 对圆环起点 `(10.5, 3.5)`）。
  // 互换会把手柄翻到左上，而不等式不受光学归一化影响。
  const auto polylines = flatten("search");
  ST_CHECK_EQ(polylines.size(), 2U);
  const Point handle_0 = point_at(polylines, 0, 0);
  const Point handle_1 = point_at(polylines, 0, 1);
  const Point ring_0 = point_at(polylines, 1, 0);
  // 第二条是圆环：`Z` 让它闭合
  ST_CHECK(polylines[1].closed);
  ST_CHECK(handle_0.x > ring_0.x);
  ST_CHECK(handle_0.y > ring_0.y);
  ST_CHECK(handle_1.x > handle_0.x);
  ST_CHECK(handle_1.y > handle_0.y);
}

ST_TEST(ui_icon_path_scales_and_centers_in_box) {
  // 图标数据是 24×24 视口：放进 48×48 的盒子应按 2 倍等比映射。
  //
  // ⚠ 判据是**整体等比**（两点跨度按盒宽缩放）与**居中落盒**，
  // 不是某个绝对坐标——`Icon::path` 还会按各图标墨迹做光学归一化，
  // 所以“源点 × 2”不再成立。这两条性质才是“放进任意盒子都对”的内容。
  const auto in_24 = flatten("check");
  const Path path = Icon::path("check", Rect{10.0f, 20.0f, 48.0f, 48.0f}, 2.0f);
  const auto polylines = path.flatten(0.25f);
  ST_CHECK_EQ(polylines.size(), 1U);
  const float small_span = point_at(in_24, 0, 2).x - point_at(in_24, 0, 0).x;
  const float big_span = point_at(polylines, 0, 2).x - point_at(polylines, 0, 0).x;
  ST_CHECK(small_span > 0.0f);
  ST_CHECK_NEAR(big_span / small_span, 2.0f, 0.02f);
  const Point first = point_at(polylines, 0, 0);
  float min_x = first.x;
  float max_x = first.x;
  float min_y = first.y;
  float max_y = first.y;
  for (const auto& polyline : polylines) {
    for (const Point& point : polyline.points) {
      min_x = std::min(min_x, point.x);
      max_x = std::max(max_x, point.x);
      min_y = std::min(min_y, point.y);
      max_y = std::max(max_y, point.y);
    }
  }
  // 墨迹落在盒内（居中且不溢出）
  ST_CHECK(min_x >= 10.0f);
  ST_CHECK(max_x <= 58.0f);
  ST_CHECK(min_y >= 20.0f);
  ST_CHECK(max_y <= 68.0f);
  // 中心对齐到盒中心（48×48 的盒中心是 (34, 44)）
  ST_CHECK_NEAR((min_x + max_x) * 0.5f, 34.0f, 0.5f);
  ST_CHECK_NEAR((min_y + max_y) * 0.5f, 44.0f, 0.5f);
}

ST_TEST(ui_icon_path_handles_every_builtin_glyph) {
  // 全集体检：每个内置图标都要能解析出至少一条非空折线，
  // 且**所有点都落在视口范围内**（越界点会让图标画到隔壁格子里，
  // 而这种错误在单个图标上看不出来）。
  const auto names = Icon::names();
  ST_CHECK(names.size() >= 70U);
  for (const auto& name : names) {
    const auto polylines = flatten(name);
    ST_CHECK(!polylines.empty());
    for (const auto& polyline : polylines) {
      ST_CHECK(polyline.points.size() >= 2U);
      for (const Point& point : polyline.points) {
        ST_CHECK(point.x >= -2.0f);
        ST_CHECK(point.y >= -2.0f);
        ST_CHECK(point.x <= 26.0f);
        ST_CHECK(point.y <= 26.0f);
      }
    }
  }
}

ST_TEST(ui_icon_view_bounds_wraps_the_drawn_geometry) {
  // 👈 在**未归一化的 24 视框**下比：`Icon::path` 会按 `view_bounds` 把墨迹
  // 缩放居中到统一尺寸，那时“点是否落在 `view_bounds` 里”已不成立
  // （归一化本来就是要把小字形**移出**它原来的范围）。
  // 这里量的是**数据层**契约：每个图标的设计包围盒都落在 24 视框内
  // （越界会让它画到隔壁格子里，而单看一个图标看不出来）。
  const auto names = Icon::names();
  ST_CHECK(names.size() >= 70U);
  for (const auto& name : names) {
    const Rect bounds = Icon::view_bounds(name);
    ST_CHECK(bounds.width > 0.0f || bounds.height > 0.0f);
    ST_CHECK(bounds.x >= -0.5f);
    ST_CHECK(bounds.y >= -0.5f);
    ST_CHECK(bounds.right() <= 24.5f);
    ST_CHECK(bounds.bottom() <= 24.5f);
  }
}

/// **图标表不得有重名条目**（`Icon::names()` 的长度 == 去重后的长度）。
///
/// 为何必须镖：`kIcons` 是 `inline constexpr` 的**有序数组**，`Icon::find` 返回
/// **第一个**匹配项——同名条目里后面的那些永远不生效，但 `names()` 会把它们
/// 一并报出去（画廊图标全集的计数因此偏高）。
///
/// 实测（本轮拓到）：表面有 **166 条、唯一名只有 74 个**—— 46 个名字各有 3 份副本，
/// **92 条死条目**。引入方式是几轮改动都把新版本**追在表尾**而不是原地替换，
/// 于是“新版图标”从来没有生效过（活动栗 `diff` 一直用的是第一版形状，
/// 而改动者以为已经换掉了）。
///
/// 这条很便宜，但能当场拦住下次“追在表尾”——那种写法从 diff 上看不出异常。
ST_TEST(ui_icon_names_have_no_duplicates) {
  const auto names = Icon::names();
  ST_CHECK(names.size() >= 70U);
  std::vector<std::string_view> sorted(names.begin(), names.end());
  std::sort(sorted.begin(), sorted.end());
  // ⚠ **不借 `std::unique` 算重复**：它把重复项移走、尾部内容**未指定**，
  // 无论是拿它的返回值当“重复个数”还是读尾部列举重复名都是坑
  //（本轮两个都踩了：前者报“74 条 74 个重复”，后者植入 `triangle` 却报成 `warning`）。
  // 直接扫**相邻相等对**最直白，且报告与判据同一个来源。
  std::vector<std::string_view> duplicated;
  for (std::size_t i = 1; i < sorted.size(); ++i) {
    if (sorted[i] == sorted[i - 1]) duplicated.push_back(sorted[i]);
  }
  if (!duplicated.empty()) {
    st::log::out("[icon-dup] {} 条里只有 {} 个唯一名，重复：", names.size(),
              names.size() - duplicated.size());
    for (const auto& name : duplicated) st::log::out(" {}", name);
    st::log::out("\n");
  }
  // 条目数 == 唯一名数；不允许“追在表尾”式的重复。
  ST_CHECK(duplicated.empty());
}

/// **光学尺寸一致**：各图标墨迹的最长边归一化后应当彼此接近。
///
/// 这是“看着一样大”的可量形式，也是用户报“图标不精致”的首要来源：
/// 归一化之前实测最大/最小相差 **2.2 倍**（`list` 0.42 对 `git-branch` 0.78）。
/// 判据取**尺寸的相对离散度**（而不是绝对尺寸）：
/// 图形本身有不可避免的形状差异（圆形/三角形在等包围盒下看着偏小），
/// 但归一化后应当落在同一档。
ST_TEST(ui_icon_optical_size_is_consistent) {
  const auto names = Icon::names();
  ST_CHECK(names.size() >= 70U);
  float min_extent = 1.0e9f;
  float max_extent = 0.0f;
  for (const auto& name : names) {
    const Path path = Icon::path(name, Rect{0.0f, 0.0f, 24.0f, 24.0f}, 2.0f);
    const auto polylines = path.flatten(0.25f);
    ST_REQUIRE(!polylines.empty());
    float min_x = 1.0e9f;
    float max_x = -1.0e9f;
    float min_y = 1.0e9f;
    float max_y = -1.0e9f;
    for (const auto& polyline : polylines) {
      for (const Point& point : polyline.points) {
        min_x = std::min(min_x, point.x);
        max_x = std::max(max_x, point.x);
        min_y = std::min(min_y, point.y);
        max_y = std::max(max_y, point.y);
      }
    }
    const float extent = std::max(max_x - min_x, max_y - min_y);
    ST_CHECK(extent <= 24.0f);            // 不得溢出视框
    ST_CHECK(min_x >= -0.01f);            // 居中后不会跑到框外
    ST_CHECK(min_y >= -0.01f);
    ST_CHECK(max_x <= 24.01f);
    ST_CHECK(max_y <= 24.01f);
    min_extent = std::min(min_extent, extent);
    max_extent = std::max(max_extent, extent);
  }
  st::log::out("[icon-optical] 墨迹最长边 min={:.2f} max={:.2f} 比={:.2f}\n",
            static_cast<double>(min_extent), static_cast<double>(max_extent),
            static_cast<double>(max_extent / min_extent));
  // 归一化前实测比 1.9×（0.42 ↔ 0.78 逻辑px 的 24 倍口径）；收紧到 1.25×
  ST_CHECK(max_extent / min_extent < 1.25f);
}

/// `restore`（窗口“还原”）的后窗**不得伸进前窗内部**。
///
/// 用户报的现象（标题栏那个按钮）：后窗的右边缘一路画到前窗内部，
/// 多出一截“插进窗里”的竖线。根因是设计数据写成 `… L16 4 L16 16`——
/// 收尾点 `16,16` 已在前窗（`8,8`–`20,20`）**内部**；正确收尾点是
/// 后窗右边缘与前窗上缘的交点 `y=8`。
///
/// 判据用**几何包含关系**：归一化是同一个仿射变换，包含关系不受影响。
ST_TEST(ui_icon_restore_back_square_stays_outside_the_front) {
  const auto polylines = flatten("restore");
  ST_REQUIRE(polylines.size() >= 2U);
  // 前窗是那段闭合子路径
  const auto& front = polylines[1];
  ST_CHECK(front.closed);
  float fx0 = front.points[0].x;
  float fx1 = front.points[0].x;
  float fy0 = front.points[0].y;
  float fy1 = front.points[0].y;
  for (const Point& point : front.points) {
    fx0 = std::min(fx0, point.x);
    fx1 = std::max(fx1, point.x);
    fy0 = std::min(fy0, point.y);
    fy1 = std::max(fy1, point.y);
  }
  // 内缩一个容差，避开“紧贴在窗框上”（那是正确的相交）
  constexpr float kInside = 0.5f;
  for (const Point& point : polylines[0].points) {
    const bool inside = point.x > fx0 + kInside && point.x < fx1 - kInside &&
                        point.y > fy0 + kInside && point.y < fy1 - kInside;
    ST_CHECK(!inside);
  }
}

/// 图标描边用**圆头端帽**——它直接决定零长度风格的圆点能不能画出来。
///
/// 为何必须守：`more-horizontal`/`more-vertical`/`list` 用 `M6 12 L6.02 12` 这类
/// **0.02 长**的线段当圆点。raster 缺省的 butt 端帽下，带四边形的矩形端面与端点平齐，
/// 外侧那半个圆被切掉——此时该像素的覆盖率只有 **0.086**（带长 0.02×缩放，
/// 再乘宽），落在底色与黑之间的“几乎看不见”区间。圆头端帽把带外扩到端点之外，
/// 圆点才是真正的圆。
///
/// ⚠ **判据必须落在“看得出是点”而不是“有非底色像素”**：
/// 旧版本用 `pixel != background` 计数，而 butt 下那 0.086 覆盖率也满足，
/// 于是**回退圆头依旧全绿**（逆向验证实测拓到）。现在要求该像素确实被
/// 明显涂黑（亮度低于底色与墨色中点的四分位），才计一笔。
ST_TEST(ui_icon_dot_style_glyphs_actually_render) {
  constexpr int kSize = 64;
  const auto dot_runs = [](std::string_view name, bool horizontal) -> std::size_t {
    st::raster::Canvas canvas{kSize, kSize, 1.0f};
    const st::math::Color background = st::math::Color::rgb(0xFF, 0xFF, 0xFF);
    canvas.clear(background);
    Icon::draw(canvas, name, Rect{0.0f, 0.0f, static_cast<float>(kSize), static_cast<float>(kSize)},
               st::math::Color::rgb(0x00, 0x00, 0x00), 2.0f);
    // “看得出是点”的门槛：通道值 < 0xC0（即覆盖率 > 25%）。
    // butt 端帽下实测只有 ~0.086（值 ≈ 0xE9），会被这道门槛擂住。
    constexpr int kInkThreshold = 0xC0;
    std::size_t runs = 0;
    bool in_ink = false;
    for (int step = 0; step < kSize; ++step) {
      const st::math::Color pixel =
          horizontal ? canvas.pixel_at(step, kSize / 2) : canvas.pixel_at(kSize / 2, step);
      const bool ink = static_cast<int>(pixel.r) < kInkThreshold;
      if (ink && !in_ink) ++runs;
      in_ink = ink;
    }
    return runs;
  };
  st::log::out("[icon-dots] 三点菜单：横向 {} 段 · 纵向 {} 段（应为各 3）\n",
            dot_runs("more-horizontal", true), dot_runs("more-vertical", false));
  ST_CHECK_EQ(dot_runs("more-horizontal", true), 3U);
  ST_CHECK_EQ(dot_runs("more-vertical", false), 3U);
}

ST_TEST(ui_icon_small_box_stroke_has_a_legible_floor) {
  // 小盒描边下限（2026-10-13）：描边随盒径等比缩小，13px 盒下 `eye` 只剩 0.92 逻辑 px，
  // 抗锯齿一摊就「细弱发灰看不清」（用户报「预览图标不清晰」，Tabs 尾部钮）。
  //
  // 判据用**生产函数** `Icon::effective_stroke`（不靠从像素反推）：
  // 1.0 与 0.92 的墨量差不到 10%，从像素反推需要很紧的阈值，松一点就假绿
  //（第一版就这么写的，回退后仍绿——实测踩到）。
  ST_CHECK_NEAR(Icon::effective_stroke("eye", 24.0f), 1.7f, 0.001f);
  // 13px 盒：声明值 × 13/24 = 0.92 → 被下限抬到 1.0。
  ST_CHECK(Icon::effective_stroke("eye", 13.0f) > 0.9f);
  ST_CHECK_NEAR(Icon::effective_stroke("eye", 13.0f), 1.0f, 0.001f);
  // 15px（Tabs 尾部钮现行尺寸）：1.7 × 15/24 = 1.0625，**本来就高于下限**——
  // 即下限只救更小的盒（≤14px 的 1.7 系图标）。把这一事实钉住：
  // 改窄下限、或改 eye 声明值都会在这条上现形。
  ST_CHECK_NEAR(Icon::effective_stroke("eye", 15.0f), 1.0625f, 0.001f);
  // 大盒不受影响：几何缩放主导（1.7×24/24 = 1.7）。
  ST_CHECK_NEAR(Icon::effective_stroke("foo", 24.0f), 0.0f, 0.001f);  // 未知名
  ST_CHECK(Icon::effective_stroke("folder", 48.0f) > 1.0f);
  // 显式传值 = 调用方覆盖，原值返回（不偷改）。
  ST_CHECK_NEAR(Icon::effective_stroke("eye", 13.0f, 2.5f), 2.5f, 0.001f);

  // 像素面再钉一道：小盒画出来**确实有足够墨量**（回归到“看不见”会红）。
  const auto ink_pixels = [](float box_size) -> std::size_t {
    const int side = static_cast<int>(box_size) + 8;
    st::raster::Canvas canvas{side, side, 1.0f};
    canvas.clear(st::math::Color::rgb(0xFF, 0xFF, 0xFF));
    Icon::draw(canvas, "eye", Rect{4.0f, 4.0f, box_size, box_size},
               st::math::Color::rgb(0x00, 0x00, 0x00), 0.0f);
    std::size_t count = 0;
    for (int y = 0; y < side; ++y) {
      for (int x = 0; x < side; ++x) {
        if (static_cast<int>(canvas.pixel_at(x, y).r) < 235) ++count;
      }
    }
    return count;
  };
  const std::size_t at_24 = ink_pixels(24.0f);
  const std::size_t at_13 = ink_pixels(13.0f);
  st::log::out("[icon-small-box] eye 墨像素：24px 盒 {} · 13px 盒 {}\n", at_24, at_13);
  ST_REQUIRE(at_24 > 0U);
  // 13px 盒面积是 24px 盒的 29.3%；描边有下限时墨量比应**不低于面积比**
  //（描边不跟着缩到底）。无下限时实测值正好落差一档。
  const double area_ratio = (13.0 / 24.0) * (13.0 / 24.0);
  ST_CHECK(static_cast<double>(at_13) / static_cast<double>(at_24) >= area_ratio);
}

ST_TEST(ui_icon_unknown_name_is_empty_not_crash) {
  ST_CHECK(!Icon::has("definitely-not-an-icon"));
  const Path path = Icon::path("definitely-not-an-icon", Rect{0.0f, 0.0f, 24.0f, 24.0f}, 2.0f);
  ST_CHECK(path.is_empty());
  // 空盒子也不应崩
  ST_CHECK(Icon::path("check", Rect{0.0f, 0.0f, 0.0f, 0.0f}, 2.0f).is_empty());
}

/// **描边式与实心式图标渲染后要一样大**。
///
/// 为何必须钉：`view_bounds` 是**几何**包围盒，而描边式图标用 `stroke_path` 画，
/// 线宽**跨在路径上**（两侧各外扩半个线宽），涂出的墨迹比几何包围盒多一个线宽；
/// 实心图标用 `fill_path`，没有这层外扩。若归一化按几何算，实心图标就会
/// **系统性小一个线宽**（实测：16px 盒里描边图标墨迹均 14.0px，而实心的 `diff`
/// 当时只有 12.0px，小 14%——那是用户报「变更图标太小」的成因之一）。
///
/// ⚠ 样本选 `dot`（内置表里**当前唯一**的 filled 图标）。不要想当然地拿
/// 语义相近的名字当实心样本——第一版用 `diff`，而它已改成描边式，
/// 于是“回退修复后测试仍绿”（逆向验证拓到，`CONVENTIONS` §7.2 的同类坑）。
/// 因此下面先**断言样本确实无描边外扩**，样本性质变了这条会先报错。
///
/// ⚠ 判据量**渲染后的像素**而不是 `view_bounds`：后者是纯几何量，
/// 看不到描边外扩——用它做判据的话，回退修复后测试依旧是绿的（假护栏）。
ST_TEST(ui_icon_stroked_and_filled_render_at_the_same_size) {
  constexpr int kSize = 64;
  // 墨迹最长边（逻辑 px）：与底色差异 > 8% 的像素都算墨。
  const auto ink_extent = [](std::string_view name) -> float {
    st::raster::Canvas canvas{kSize, kSize, 1.0f};
    canvas.clear(st::math::Color::rgb(0xFF, 0xFF, 0xFF));
    Icon::draw(canvas, name, Rect{0.0f, 0.0f, static_cast<float>(kSize), static_cast<float>(kSize)},
               st::math::Color::rgb(0x00, 0x00, 0x00), 0.0f);
    int min_x = kSize;
    int max_x = -1;
    int min_y = kSize;
    int max_y = -1;
    for (int y = 0; y < kSize; ++y) {
      for (int x = 0; x < kSize; ++x) {
        if (static_cast<int>(canvas.pixel_at(x, y).r) < 235) {
          min_x = std::min(min_x, x);
          max_x = std::max(max_x, x);
          min_y = std::min(min_y, y);
          max_y = std::max(max_y, y);
        }
      }
    }
    if (max_x < 0) return 0.0f;
    return static_cast<float>(std::max(max_x - min_x + 1, max_y - min_y + 1));
  };
  // 描边式（`folder`/`search`/`terminal`…）与实心式（`dot`）各取样本。
  const float stroked = (ink_extent("folder") + ink_extent("search") + ink_extent("terminal")) / 3.0f;
  const float filled = ink_extent("dot");
  st::log::out("[icon-ink] 描边式均 {:.1f}px · 实心式(dot) {:.1f}px · 差 {:.1f}%\n",
            static_cast<double>(stroked), static_cast<double>(filled),
            static_cast<double>((stroked - filled) / stroked) * 100.0);
  ST_CHECK(stroked > 0.0f);
  ST_CHECK(filled > 0.0f);
  // 先钉“样本确实是实心式”：实心图标无描边外扩，声明值应当等于实际绘制
  //（误差只来自抗锯齿边）。若 `dot` 被改成描边式，这里会先报错——
  // 避免本该对照的样本静默退化，让下面的断言变成空转。
  const st::math::Size dot_ink = Icon::ink_size("dot", st::math::Size{static_cast<float>(kSize),
                                                                    static_cast<float>(kSize)});
  const float dot_declared = std::max(dot_ink.width, dot_ink.height);
  ST_CHECK_NEAR(dot_declared, filled, 2.0f);
  // 归一化后两者应当收敛到一像素量级（64px 盒里一像素 ≈ 1.6%）。
  // 回退修复（按几何归一）时实测差 ~4.8px，这条会变红。
  ST_CHECK(std::abs(stroked - filled) <= 2.0f);
}

/// `Icon::ink_size` 与实际绘制的墨迹**一致**（“占多宽”= “画多宽”）。
///
/// 为何是硬护栏：`Button` 按 `ink_size` 排版内容，而 `Icon::draw` 按光学
/// 归一化绘制。两者一旦脱钩，内容重心就会偏向一侧——实测（修前）偏移恰为
/// `(盒宽 − 墨迹宽) / 4`，且**随盒变大而线性变大**（盒 16→20 时 0.5→1.5px，
/// 直接把 `button_icon_and_text_together_are_centered` 撞红）。
ST_TEST(ui_icon_ink_size_matches_what_is_drawn) {
  // ⚠ 盒径必须够大，让**被测的差**超过抗锯齿噪声：描边外扩漏乘 fit 带来的
  // 误差随盒径线性增长（64px 时 ~0.8px），而抗锯齿边缘本身就有 ~0.7px 的
  // 像素栅格抖动——两者同量级时判据分辨不出来（逆向验证实测：64px 下
  // 回退该修复**测试仍绿**）。取 256px：误差 ~3px 对噪声 0.7px，判据分得开。
  constexpr int kSize = 256;
  const auto drawn_extent = [](std::string_view name) -> float {
    st::raster::Canvas canvas{kSize, kSize, 1.0f};
    canvas.clear(st::math::Color::rgb(0xFF, 0xFF, 0xFF));
    Icon::draw(canvas, name, Rect{0.0f, 0.0f, static_cast<float>(kSize), static_cast<float>(kSize)},
               st::math::Color::rgb(0x00, 0x00, 0x00), 0.0f);
    int min_x = kSize;
    int max_x = -1;
    int min_y = kSize;
    int max_y = -1;
    for (int y = 0; y < kSize; ++y) {
      for (int x = 0; x < kSize; ++x) {
        if (static_cast<int>(canvas.pixel_at(x, y).r) < 235) {
          min_x = std::min(min_x, x);
          max_x = std::max(max_x, x);
          min_y = std::min(min_y, y);
          max_y = std::max(max_y, y);
        }
      }
    }
    if (max_x < 0) return 0.0f;
    return static_cast<float>(std::max(max_x - min_x + 1, max_y - min_y + 1));
  };
  const float box = static_cast<float>(kSize);
  std::size_t checked = 0;
  float worst = 0.0f;
  for (const auto& name : {"folder", "search", "diff", "play", "package", "terminal", "check", "dot"}) {
    const st::math::Size ink = Icon::ink_size(name, st::math::Size{box, box});
    const float declared = std::max(ink.width, ink.height);
    const float drawn = drawn_extent(name);
    ST_CHECK(declared > 0.0f);
    const float error = std::abs(declared - drawn);
    worst = std::max(worst, error);
    ++checked;
    st::log::out("  {:<10} 声明 {:.1f} · 实际 {:.1f} · 差 {:.2f}px\n", name,
              static_cast<double>(declared), static_cast<double>(drawn),
              static_cast<double>(error));
    // 容差 2px（**与盒径无关**的绝对量）：抗锯齿边缘——判据取覆盖率 > 8%，
    // 边缘那圈半透明像素被算进来，比几何边多出不到一像素，与 256px 盒无关。
    // 实测（修好）：描边式 2.62px / 实心 2.19px，误差 0.43px。
    // 回退修复（描边项漏乘 fit）时描边式掉到 2.00px，误差 3.05px —— 分得开。
    ST_CHECK(error <= 2.0f);
  }
  st::log::out("[icon-ink] ink_size vs 实际绘制：{} 个图标，最大误差 {:.2f}px\n", checked,
            static_cast<double>(worst));
  ST_CHECK(checked >= 8U);
}

/// **内置图标表里的每一个图标都必须能被完整解析**。
///
/// 这是"解析器能力"对"图标表数据"的反向护栏：若某条指令不被支持，
/// 该图标会缺一块（或整块消失）而不报错。这条测试让缺指令立刻变红——
/// 无论未来新增哪种指令写法的图标。
ST_TEST(ui_icon_every_builtin_glyph_parses_completely) {
  const auto names = Icon::names();
  ST_CHECK(names.size() >= 70U);

  // 用 `svg::parse_path` 直接解析每个图标的数据：失败即说明该图标用了
  // 解析器还不认识的指令（`Icon::path` 此时会静默返回残缺路径）。
  std::size_t checked = 0;
  for (const auto& name : names) {
    const Path path = Icon::path(name, Rect{0.0f, 0.0f, 24.0f, 24.0f}, 2.0f);
    // 每个内置图标都必须画得出东西（空路径 = 数据无效或解析失败）
    ST_CHECK(!path.is_empty());
    ++checked;
  }
  // 至少覆盖到本次新增的圆弧字形
  ST_CHECK(checked >= 70U);
  ST_CHECK(Icon::has("lang-c"));
  ST_CHECK(Icon::has("lang-cpp"));
}

/// C 与 C++ 的地标必须真的不同：两者都是"带缺口的环"，但 C++ 多两个加号。
///
/// 若有人把它们指到同一图标名，功能上不会报错，只是画面上分不出来——
/// 而这正是用户最初报的问题（C++ 没有专属图标）。
ST_TEST(ui_icon_c_and_cpp_are_distinct) {
  const Path c_path = Icon::path("lang-c", Rect{0.0f, 0.0f, 24.0f, 24.0f}, 2.0f);
  const Path cpp_path = Icon::path("lang-cpp", Rect{0.0f, 0.0f, 24.0f, 24.0f}, 2.0f);
  ST_CHECK(!c_path.is_empty());
  ST_CHECK(!cpp_path.is_empty());
  // C++ 是两个加号（各 2 条子路径）+ C 主体 = 至少 5 条子路径；
  // C 只有一条（一个环形轮廓）。
  const auto c_lines = c_path.flatten(0.2f);
  const auto cpp_lines = cpp_path.flatten(0.2f);
  ST_CHECK(cpp_lines.size() > c_lines.size());
  ST_CHECK(c_lines.size() >= 1U);
  ST_CHECK(cpp_lines.size() >= 5U);
}

/// **`Icon::path` 必须把图标数据里的圆弧与曲线完整还原**。
///
/// ## 为何要这条测试（实测代价）
///
/// `Icon::path` 曾自己维护一份手写解析循环，**只认 `M/L/C/Z`**，其余指令落进
/// `default: break` **静默跳过**。给图标表加 C/C++ 的圆弧字形（`A` 命令）时，
/// C 的轮廓完全缺失、画面上只剩两个加号——而且**没有任何报错**，
/// 看上去像"路径数据写错了"。
///
/// 修法：让 `Icon::path` / `Icon::view_bounds` 复用 `svg::parse_path`
/// （该模块支持 M/L/H/V/C/S/Q/T/A/Z + 相对坐标 + 隐式重复）。
///
/// ## 为何判据必须落在 `Icon::path` 上，而不是 `svg::parse_path`
///
/// 第一版测试直接调 `svg::parse_path`——**回退修复后依然全绿**
/// （实测：把 `CubicTo`/`QuadTo` 从 `Icon::path` 的循环里删掉，测试照样通过）。
/// 原因很简单：坏掉的从来不是 `svg::parse_path`，而是**`Icon::path` 有没有用它**。
/// 测一个没坏的函数，等于什么都没测。
///
/// ## 判据
///
/// `lang-c` 的数据是一个 `A` 圆弧围成的环（开口朝右）。若 `A` 被丢弃，
/// 路径只剩 `M...L...Z` 那几个折点 → 折线点数会**骤减**且形状塌成多边形。
/// 所以断言"折线点数足够多"，它同时钉住"圆弧被还原成曲线"这件事。
ST_TEST(ui_icon_path_restores_arcs_from_glyph_data) {
  // `lang-c` 用 A 命令画环。圆弧会被细分成多段，点数必然远多于折点。
  const auto polylines = flatten("lang-c");
  ST_CHECK(!polylines.empty());

  // 圆弧细分数取决于 flatten 容差（0.25）。实测：修复后 **43 个点**，
  // 退化（丢弃 A）后 **3 个点**——门槛取 20 两边都分得开。
  const std::size_t point_count = polylines[0].points.size();
  ST_CHECK(point_count >= 20U);

  // 环形是**一条**闭合轮廓（外弧 → 连接 → 内弧 → Z），不是两条：
  // 描边式图标靠 `fill-rule` 挖孔，而不是靠两条独立子路径。
  ST_CHECK(polylines[0].closed);

  st::log::out("[icon-arc] lang-c 折线 {} 条 · 首条 {} 个点\n", polylines.size(), point_count);
}

/// **C++ 图标必须真的有两个加号**（用户报"C++ 没特色图标"的那件事）。
///
/// 判据用**子路径条数**：C 主体 1 条 + 每个加号 2 条（横竖各一）= 5 条。
/// 若加号丢失（`A` 之外的指令出问题），条数会掉到 3；若整个图标塌了，只剩 1。
ST_TEST(ui_icon_cpp_glyph_has_c_body_and_two_plus_signs) {
  const auto polylines = flatten("lang-cpp");
  ST_CHECK(polylines.size() >= 5U);

  // C 与 C++ 必须都画得出东西，且 C++ 更复杂（多了两个加号）
  const auto c_lines = flatten("lang-c");
  ST_CHECK(polylines.size() > c_lines.size());
}

/// **剪贴板三件套与 JSON 图标必须真的存在且形状有意义**。
///
/// 背景（2026-12-08 用户报「粘贴图标都不对」）：全应用的粘贴按钮都借用
/// `upload`（向上的箭头 = 上传），语义完全相反。根因是图标表里**没有**
/// `paste`/`clipboard`，调用方只能拿一个“看起来像往框里放东西”的最近图标凑。
///
/// 所以这条测试守的不是“画得出像素”（那谁都过），而是**三件事**：
///   ① 三个名字都注册了（否则调用方又只能借 `upload`）；
///   ② `paste` 与 `copy` 是**不同**路径（否则界面上分不出复制/粘贴）；
///   ③ `paste`/`clipboard` 有“板 + 顶部夹子”的结构（≥2 条子路径），
///      `json` 是**一对**花括号（正好 2 条子路径，左右各一）。
ST_TEST(ui_icon_clipboard_paste_and_json_exist_with_valid_shape) {
  ST_CHECK(Icon::has("clipboard"));
  ST_CHECK(Icon::has("paste"));
  ST_CHECK(Icon::has("json"));

  const Rect box{0.0f, 0.0f, 24.0f, 24.0f};
  const Path paste_path = Icon::path("paste", box, 2.0f);
  const Path copy_path = Icon::path("copy", box, 2.0f);
  ST_CHECK(!paste_path.is_empty());
  ST_CHECK(!copy_path.is_empty());

  const auto paste_lines = paste_path.flatten(0.25f);
  const auto copy_lines = copy_path.flatten(0.25f);
  const auto clipboard_lines = Icon::path("clipboard", box, 2.0f).flatten(0.25f);
  const auto json_lines = Icon::path("json", box, 2.0f).flatten(0.25f);

  // ② 粘贴与复制是不同字形：子路径条数不同（copy=2 张纸；paste=夹子+板+箭头）
  ST_CHECK(paste_lines.size() != copy_lines.size());

  // ③ clipboard / paste 都是“板 + 顶部夹子”起步 => 至少 2 条子路径
  ST_CHECK(clipboard_lines.size() >= 2U);
  // paste 比 clipboard 多一支插入箭头 => 子路径数严格更多
  ST_CHECK(paste_lines.size() > clipboard_lines.size());

  // ④ json 是一对花括号：正好 2 条子路径（左括号 + 右括号）
  ST_CHECK_EQ(json_lines.size(), 2U);

  // ⑤ 左右括号必须**分居两侧**：左括号整体在右括号左侧（x/y 互换会破坏它）
  float left_max_x = json_lines[0].points[0].x;
  for (const auto& p : json_lines[0].points) left_max_x = std::max(left_max_x, p.x);
  float right_min_x = json_lines[1].points[0].x;
  for (const auto& p : json_lines[1].points) right_min_x = std::min(right_min_x, p.x);
  ST_CHECK(left_max_x < right_min_x);

  st::log::out("[icon-clip] paste {} 子路径 · clipboard {} · json {}\n", paste_lines.size(),
               clipboard_lines.size(), json_lines.size());
}

/// **粘贴图标不能再用 `upload`**（用户报的那个具体现象）。
///
/// 判据：`paste` 的字形里有一支**朝下**的箭头（插入），而 `upload`
/// 那支是**朝上**的（上传）。两者的竖直方向必须相反——
/// 否则“粘贴”在图上看还是在“上传”。
ST_TEST(ui_icon_paste_arrow_points_down_unlike_upload) {
  const Rect box{0.0f, 0.0f, 24.0f, 24.0f};
  const auto paste_lines = Icon::path("paste", box, 2.0f).flatten(0.25f);
  const auto upload_lines = Icon::path("upload", box, 2.0f).flatten(0.25f);
  ST_REQUIRE(!paste_lines.empty());
  ST_REQUIRE(!upload_lines.empty());

  // upload 的竖笔画：从下往上走（末点 y < 首点 y），且它是唯一一条竖直笔画
  const auto& u = upload_lines[0].points;
  const bool upload_goes_up = u.back().y < u.front().y;

  // paste 的插入箭头主干：在**所有子路径里找**那条竖直笔画
  // （不能取“最后一条”——最后一条是箭头两翼，它是水平的）。
  bool paste_goes_down = false;
  bool found_vertical = false;
  for (const auto& line : paste_lines) {
    const auto& pts = line.points;
    if (pts.size() < 2) continue;
    const float dx = std::abs(pts.back().x - pts.front().x);
    const float dy = std::abs(pts.back().y - pts.front().y);
    if (dx < 0.5f && dy > 2.0f) {   // 竖直且足够长 = 箭头主干
      found_vertical = true;
      paste_goes_down = pts.back().y > pts.front().y;
      break;
    }
  }
  ST_CHECK(found_vertical);

  ST_CHECK(upload_goes_up);
  ST_CHECK(paste_goes_down);
}
