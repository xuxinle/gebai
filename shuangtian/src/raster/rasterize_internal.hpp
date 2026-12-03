#pragma once

/// 内部接口（不对外）：扫描线覆盖率光栅化。实现见 `src/raster/rasterizer.cpp`。

#include "st/raster/canvas.hpp"
#include "st/raster/paint.hpp"
#include "st/math/path.hpp"

namespace st::raster::detail {

/// 抗锯齿轮廓填充（扫描线 + 逐子样本覆盖率），直接混合到画布。
void fill_path_aa(Canvas& canvas, const Path& path, const Paint& paint, const DrawOptions& options);

/// **轴对齐矩形**的抗锯齿填充（解析覆盖率，不走路径管线）。
///
/// ## 为何需要单独一条路（实测驱动）
///
/// `Canvas::fill_rect` 原本只有一条快路：`rect` 的 x/y/right/bottom **全为整数**时
/// 直接按整行 `blend_span`。一旦坐标含小数（行高 17.85、DPI 1.25 下的行顶/波浪线
/// 恒为小数），它回落给 `fill_path_aa`：建 `Path` → `flatten` → 边表排序 →
/// 4× 子采样求交 → `merge_runs`。而一个矩形做完这一整套之后，得到的仍只是
/// **每行一条运行段**——那些步骤在用 O(边数 × 子采样) 的通用算法算一个解析可得的量。
///
/// 实测（`tools/fill_rect_align_probe.cpp`，2×1 同面积、同样调用次数）：
///
/// | 坐标 | 每次 |
/// |---|---|
/// | 整坐标（走快路） | **0.056 µs** |
/// | 小数坐标（回落路径） | **3.013 µs**（**54×**） |
///
/// 于是一个看起来毫无成本的动作变得昂贵：`CodeEditor` 的诊断波浪线每 2px 调一次
/// `fill_rect(2×1)`，1600px 宽的一条 = 800 次、24 条 = 19200 次/帧
/// → 实测 **+43 ms/帧**（`tools/editor_frame_anatomy_probe.cpp`，这是 gbcode
/// 「editor 每帧自持 28ms」的唯一主因）。
///
/// ## 逐位等价性（不是“近似”）
///
/// 矩形经 `fill_path_aa` 之后的有效结果是确定的：两条竖边 → 每行每子采样一个
/// `[x0, x1)` 运行段、权重 ±1/4，`merge_runs` 把它们按事件扫描合成
/// **一条** 权重为 `k/4` 的运行段（`k` = 该行 4 个采样点里落在 `[y0, y1)` 的个数）。
/// 本函数直接算出同一个 `k` 并交回同一个 `blend_coverage_runs`，所以**输出逐位相同**
/// （由 `tests/rect_fill_equivalence_test.cpp` 对像素逐一比对，并做过回退验证）。
///
/// 入参 `physical` 是**物理像素**矩形（与 `rasterize_path_runs` 同一口径）。
void fill_rect_aa(Canvas& canvas, math::Rect physical, const Paint& paint,
                  const DrawOptions& options);

/// 把路径覆盖率写入遮罩（路径坐标减去 `origin` 得到遮罩局部坐标）。用于裁剪与阴影。
void rasterize_mask(Mask& mask, const Path& path, float origin_x = 0.0f, float origin_y = 0.0f);

/// 线段扩展为闭合四边形（描边用）。
[[nodiscard]] auto stroke_to_path(const Path& path, float width, float flatten_tolerance,
                                 const StrokeStyle& style = {}) -> Path;

}  // namespace st::raster::detail
