/// preview（预览）的应用图标（窗口 / 任务栏 / Windows exe）。
///
/// ## 图形语汇
///
/// 一句话：**一对尖括号夹着一个色块**——`<▤>`。它同时说了两件事：
/// 尖括号是 XML（本程序读的东西），中间的色块是被渲染出来的画面。
///
/// 小尺寸（≤24px）只留尖括号与一块实心方：任务栏/角标上只剩十几个像素，
/// 细节全部糊成灰——"少画"才是清晰。
///
/// ## 两条与"图标糊"直接相关的纪律（与相期同一结论，实测过的）
///
/// 1. **按目标尺寸直接绘制，不"画大再缩"**。缩图会面积平均，
///    细笔画在 16px 上直接消失。调用方要 16 就画 16。
/// 2. **不追求 256px**。图标生成在启动路径上是**同步开销**，
///    计算量随边长平方增长；而桌面实际最大显示 48px。

#include <cmath>
#include <cstdint>
#include <vector>

#include "st/codec/png.hpp"

namespace preview_icon {

/// 生成 `size × size` 的 PNG 字节流（失败返回空）。
[[nodiscard]] auto make(std::uint32_t size) -> std::vector<std::uint8_t> {
  st::codec::PngImage image;
  image.width = size;
  image.height = size;
  image.rgba.assign(static_cast<std::size_t>(size) * size * 4U, 0U);

  const auto to_byte = [](double v) -> std::uint8_t {
    const double clamped = v < 0.0 ? 0.0 : (v > 255.0 ? 255.0 : v);
    return static_cast<std::uint8_t>(clamped + 0.5);
  };

  // ── 配色：与霜天暗色主题同一族（靛蓝底 + 青色强调） ──
  constexpr double kBgTopR = 0x24 / 255.0, kBgTopG = 0x26 / 255.0, kBgTopB = 0x30 / 255.0;
  constexpr double kBgBotR = 0x14 / 255.0, kBgBotG = 0x15 / 255.0, kBgBotB = 0x1B / 255.0;
  constexpr double kRimR = 0x4A / 255.0, kRimG = 0x4E / 255.0, kRimB = 0x5C / 255.0;
  constexpr double kMarkR = 0x5B / 255.0, kMarkG = 0x8C / 255.0, kMarkB = 0xFF / 255.0;
  // 中间的"画面"块：偏冷的亮色（与蓝括号同色系但更亮）。
  // 为何不用暖橙：实测暖色竖条读作"电池/柱状图"，而图标要传达的是"块内容"。
  constexpr double kPaneColorR = 0xE6 / 255.0, kPaneColorG = 0xEE / 255.0, kPaneColorB = 0xFF / 255.0;

  // 圆角方形（半径 0.22 边长）：任务栏方形网格里占位比圆形满。
  const auto sd_round_rect = [](double u, double v, double r) {
    const double qx = std::abs(u - 0.5) - (0.5 - r);
    const double qy = std::abs(v - 0.5) - (0.5 - r);
    const double ax = qx > 0.0 ? qx : 0.0, ay = qy > 0.0 ? qy : 0.0;
    const double outside = std::sqrt(ax * ax + ay * ay);
    const double inside = qx > qy ? qx : qy;
    return outside + (inside < 0.0 ? inside : 0.0) - r;
  };

  /// 一条斜线段的"点是否在带内"判定（给尖括号的两个笔画用）。
  ///
  /// `half` 是半宽（归一化坐标）。用点到线段距离比用矩形旋转稳：
  /// 小尺寸下旋转矩形会在端点溢出半个像素，看起来像"括号断了"。
  const auto on_segment = [](double px, double py, double x1, double y1, double x2, double y2,
                             double half) {
    const double dx = x2 - x1, dy = y2 - y1;
    const double len_sq = dx * dx + dy * dy;
    if (len_sq <= 0.0) return false;
    double t = ((px - x1) * dx + (py - y1) * dy) / len_sq;
    t = t < 0.0 ? 0.0 : (t > 1.0 ? 1.0 : t);
    const double cx = x1 + t * dx, cy = y1 + t * dy;
    const double ex = px - cx, ey = py - cy;
    return ex * ex + ey * ey <= half * half;
  };

  // ── 小尺寸（≤24px）：只留"<▤>" 的骨架 ──
  //
  // 16px 上 0.5px 的细节都留不住，所以这里**加粗笔画、放弃所有描边**：
  // 笔画半宽 0.055（≈1.8px @16）已是最细的可辨宽度。
  const bool tiny = size <= 24U;
  if (tiny) {
    constexpr double kHalf = 0.055;
    constexpr double kYTop = 0.215, kYBot = 0.785;
    // 左右尖括号的折点 x
    // `<` 与 `>`：折点必须比两端**更靠外**（左括号的折点在左、右括号的在右），
    // 写反就会得到 `><` —— 实测画反过一次，一眼看是“括号朝里戳”。
    constexpr double kLeftX = 0.300, kLeftApex = 0.150;
    constexpr double kRightX = 0.700, kRightApex = 0.850;
    // 中间色块：圆角卡片（与 256px 同形状，只缩尺寸）
    constexpr double kPaneL = 0.385, kPaneR = 0.615;
    constexpr double kPaneT = 0.255, kPaneB = 0.745;
    constexpr double kPaneRadius = 0.13;
    /// 卡片的有符号距离（与大尺寸分支同一几何，只是参数不同）。
    const auto sd_pane = [](double u, double v) {
      const double half_w = (kPaneR - kPaneL) * 0.5, half_h = (kPaneB - kPaneT) * 0.5;
      const double cx = (kPaneL + kPaneR) * 0.5, cy = (kPaneT + kPaneB) * 0.5;
      const double r = kPaneRadius * (half_w < half_h ? half_w : half_h);
      const double qx = std::abs(u - cx) - (half_w - r);
      const double qy = std::abs(v - cy) - (half_h - r);
      const double ax = qx > 0.0 ? qx : 0.0, ay = qy > 0.0 ? qy : 0.0;
      const double outside = std::sqrt(ax * ax + ay * ay);
      const double inside = qx > qy ? qx : qy;
      return outside + (inside < 0.0 ? inside : 0.0) - r;
    };
    constexpr int kSub = 4;
    for (std::uint32_t y = 0; y < size; ++y) {
      for (std::uint32_t x = 0; x < size; ++x) {
        int cover = 0;
        for (int sy = 0; sy < kSub; ++sy) {
          for (int sx = 0; sx < kSub; ++sx) {
            const double uu = (static_cast<double>(x) + (sx + 0.5) / kSub) / size;
            const double vv = (static_cast<double>(y) + (sy + 0.5) / kSub) / size;
            if (sd_round_rect(uu, vv, 0.24) <= 0.0) ++cover;
          }
        }
        if (cover == 0) continue;
        const double ratio = static_cast<double>(cover) / (kSub * kSub);
        const double u = (static_cast<double>(x) + 0.5) / size;
        const double v = (static_cast<double>(y) + 0.5) / size;
        // 底：径向渐变（中心亮、边缘暗），让图标有体积感
        const double dc = std::sqrt((u - 0.5) * (u - 0.5) + (v - 0.5) * (v - 0.5)) / 0.7071;
        const double rad = dc < 1.0 ? dc : 1.0;
        double r = kBgTopR + (kBgBotR - kBgTopR) * rad * rad;
        double g = kBgTopG + (kBgBotG - kBgTopG) * rad * rad;
        double b = kBgTopB + (kBgBotB - kBgTopB) * rad * rad;
        // 中间的“卡片”（圆角）
        if (sd_pane(u, v) <= 0.0) {
          r = kPaneColorR; g = kPaneColorG; b = kPaneColorB;
        }
        // 左右尖括号
        const bool left_stroke = on_segment(u, v, kLeftX, kYTop, kLeftApex, 0.5, kHalf) ||
                                 on_segment(u, v, kLeftApex, 0.5, kLeftX, kYBot, kHalf);
        const bool right_stroke = on_segment(u, v, kRightX, kYTop, kRightApex, 0.5, kHalf) ||
                                  on_segment(u, v, kRightApex, 0.5, kRightX, kYBot, kHalf);
        if (left_stroke || right_stroke) {
          r = kMarkR; g = kMarkG; b = kMarkB;
        }
        const std::size_t i = (static_cast<std::size_t>(y) * size + x) * 4U;
        image.rgba[i + 0U] = to_byte(r * 255.0);
        image.rgba[i + 1U] = to_byte(g * 255.0);
        image.rgba[i + 2U] = to_byte(b * 255.0);
        image.rgba[i + 3U] = to_byte(255.0 * ratio);
      }
    }
    auto encoded = st::codec::png_encode(image);
    if (!encoded) return {};
    return *encoded;
  }

  // ── 大尺寸（≥25px）：完整形态 ──
  //
  // 多出来的细节：中间色块变成"画布"（带内边距与一条标题条），
  // 尖括号带圆角端点与轻微内发光。
  constexpr double kHalf = 0.042;
  constexpr double kYTop = 0.205, kYBot = 0.795;
  // 同上：折点朝外才是 `<>`
  constexpr double kLeftX = 0.300, kLeftApex = 0.145;
  constexpr double kRightX = 0.700, kRightApex = 0.855;
  constexpr double kPaneL = 0.355, kPaneR = 0.645;
  constexpr double kPaneT = 0.285, kPaneB = 0.715;
  // 卡片自身的圆角半径（占卡片短边的比例，0.18 读起来像一张卡而不是方砖）
  constexpr double kPaneRadius = 0.13;
  /// 卡片的有符号距离：把“[L,R]×[T,B] + 圆角”写成可复用的判定。
  const auto sd_pane = [](double u, double v) {
    const double half_w = (kPaneR - kPaneL) * 0.5, half_h = (kPaneB - kPaneT) * 0.5;
    const double cx = (kPaneL + kPaneR) * 0.5, cy = (kPaneT + kPaneB) * 0.5;
    const double r = kPaneRadius * (half_w < half_h ? half_w : half_h);
    const double qx = std::abs(u - cx) - (half_w - r);
    const double qy = std::abs(v - cy) - (half_h - r);
    const double ax = qx > 0.0 ? qx : 0.0, ay = qy > 0.0 ? qy : 0.0;
    const double outside = std::sqrt(ax * ax + ay * ay);
    const double inside = qx > qy ? qx : qy;
    return outside + (inside < 0.0 ? inside : 0.0) - r;
  };
  const int sub = size <= 32U ? 10 : 6;
  const double inv_sub = 1.0 / sub;
  for (std::uint32_t y = 0; y < size; ++y) {
    for (std::uint32_t x = 0; x < size; ++x) {
      int cover = 0;
      double mark_cover = 0.0;
      double pane_cover = 0.0;
      for (int sy = 0; sy < sub; ++sy) {
        for (int sx = 0; sx < sub; ++sx) {
          const double uu = (static_cast<double>(x) + (sx + 0.5) * inv_sub) / size;
          const double vv = (static_cast<double>(y) + (sy + 0.5) * inv_sub) / size;
          if (sd_round_rect(uu, vv, 0.24) > 0.0) continue;
          ++cover;
          // 中间的“卡片”：圆角矩形（与背景同一套 sd 函数，只换中心与半径）
          if (sd_pane(uu, vv) <= 0.0) pane_cover += 1.0;
          if (on_segment(uu, vv, kLeftX, kYTop, kLeftApex, 0.5, kHalf) ||
              on_segment(uu, vv, kLeftApex, 0.5, kLeftX, kYBot, kHalf) ||
              on_segment(uu, vv, kRightX, kYTop, kRightApex, 0.5, kHalf) ||
              on_segment(uu, vv, kRightApex, 0.5, kRightX, kYBot, kHalf)) {
            mark_cover += 1.0;
          }
        }
      }
      if (cover == 0) continue;
      const double ratio = static_cast<double>(cover) / (sub * sub);
      const double u = (static_cast<double>(x) + 0.5) / size;
      const double v = (static_cast<double>(y) + 0.5) / size;
      // 底：径向渐变 + 内描边
      const double dc = std::sqrt((u - 0.5) * (u - 0.5) + (v - 0.5) * (v - 0.5)) / 0.7071;
      const double rad = dc < 1.0 ? dc : 1.0;
      double r = kBgTopR + (kBgBotR - kBgTopR) * rad * rad;
      double g = kBgTopG + (kBgBotG - kBgTopG) * rad * rad;
      double b = kBgTopB + (kBgBotB - kBgTopB) * rad * rad;
      const double sd = sd_round_rect(u, v, 0.24);
      if (sd > -0.028) {
        const double k = ((sd + 0.028) / 0.028 < 1.0 ? (sd + 0.028) / 0.028 : 1.0) * 0.55;
        r += (kRimR - r) * k; g += (kRimG - g) * k; b += (kRimB - b) * k;
      }
      // 中间的“画面”：一块**圆角方块**，不画内部细节。
      //
      // 为什么不做成“小窗口（标题条+内容行）”：实测 256px 下那三条横纹读作
      // “电池/条纹柱子”，而 16px 下全糊——细节没有提供识别度，只带来误读。
      // 图标在这个尺度上只需要“两个尖括号 + 中间一块内容”这个结构。
      if (pane_cover > 0.0) {
        const double pane_a = pane_cover / (sub * sub);
        r += (kPaneColorR - r) * pane_a;
        g += (kPaneColorG - g) * pane_a;
        b += (kPaneColorB - b) * pane_a;
      }
      // 尖括号（覆盖在画布之上）
      if (mark_cover > 0.0) {
        const double mark_a = mark_cover / (sub * sub);
        r += (kMarkR - r) * mark_a; g += (kMarkG - g) * mark_a; b += (kMarkB - b) * mark_a;
      }
      const std::size_t i = (static_cast<std::size_t>(y) * size + x) * 4U;
      image.rgba[i + 0U] = to_byte(r * 255.0);
      image.rgba[i + 1U] = to_byte(g * 255.0);
      image.rgba[i + 2U] = to_byte(b * 255.0);
      image.rgba[i + 3U] = to_byte(255.0 * ratio);
    }
  }
  auto encoded = st::codec::png_encode(image);
  if (!encoded) return {};
  return *encoded;
}

}  // namespace preview_icon
