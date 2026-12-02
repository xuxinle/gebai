# Skia 字体渲染算法复刻

本文件记录 `skia_glyph.hpp` 与 `CoverageCorrect::SkiaCorrect` 如何对应 Skia 的实现，
以及**为什么某些差异是设计决定、不是遗漏**。

源码参考：`skia@8643b1d`（用户本地 `C:\Users\Administrator\code\skia`）。

## 一、为什么需要一整条新管线

霜天原有的覆盖率映射是**单向**的：黑字白底一套 γ，白字黑底靠另设一个默认值。
Skia 的是**方向性**的：

```
dst = 1 − src          ← 猜背景（感知反色）
adjustedContrast = contrast · linDst   ← 浅字侧对比度自动衰减到 0
table[i] = (out − dst) / (src − dst)   ← 反解 blitter 在编码空间的混合
```

后者不是"另一种 γ 曲线"，而是一套完整语义：它假定 blitter 在线性错误的
（编码）空间混合，并预先反向补偿。要与之逐字节一致，就必须按同一语义重算，
不能靠调 γ 逼近——两者的中间调分布形状不同。

## 二、逐项对照

| 环节 | Skia | 本实现 | 位置 |
|---|---|---|---|
| 色彩空间 | sRGB / 幂 / 线性三式 | 同 | `to_luma` / `from_luma` |
| 对比度 | `α + (1−α)·c·α` | 同 | `apply_contrast` |
| 校正 LUT | 256 项，方向性 | 同，逐字节一致 | `build_correcting_lut` |
| 亮度分桶 | `SkTMaskGamma<3,3,3>`，8 桶 | 同 | `MaskGamma` |
| 参数编码 | gamma 2.6 定点 / contrast 8bit | 同 | `internal_*` / `external_*` |
| 通道滤波 | 12 项 × 3 组 FIR，4 采样/像素 | 同 | `kFirCoefficients` / `fir_pixel` |
| 取整 | `acc / 0x100` 向下取整 | 同（有黄金值用例钉住） | `fir_pixel` |
| 灰度路径 | `(r+g+b)/3` 后只查绿表 | 同 | `fir_pixel_to_a8` |
| 顺序 | 先滤波，后查表 | 同 | `rasterize_skia_*` |
| 默认值 | gamma=0（sRGB）、contrast=0.5 | 同 | `kDefaultGamma` / `kDefaultContrast` |

## 三、四类刻意的差异

这些**不是**移植遗漏。每一条都是因为「照搬会更糟」或「库里没有对应设施」。

### 1. 栅格化器（**已对齐**，2026-12-02）

Skia 用解析面积抗锯齿（`src/core/SkScan_AAAPath.cpp`）：轮廓与扫描线做布尔运算
得到**精确覆盖面积**。本实现已按同一思想移植，并且**复刻了它的定点精度模型**：

| 层 | Skia | 本实现 |
|---|---|---|
| 顶点量化 | `SkScalarRoundToFDot6`：1/64 px，**银行家舍入** | `round_to_fdot6` |
| 边系数 | `SkFDot6ToFixed`（16.16）+ `SkFixedDiv` 求斜率 | `fdot6_to_fixed` / `fixed_div` |
| X 吸附 | `kSnapDigit = SK_Fixed1 >> 4`（1/16 px），**仅满覆盖时** | `snap_x` + `full_row` 判据 |
| 面积 → alpha | `fixed_to_alpha` = round(255·f) | 同（黄金值钉住） |

文件：`include/st/raster/analytic_aa_skia_fixed.hpp`（朴素 O(W·H·E)）与
`analytic_aa_skia_aet.hpp`（活动边表 O(H·(E+A))，**生产用这条**）。
两版逐像素一致，有用例钉住。

**三个必须知道的实现点**（都是实测踩到并已加回归）：

1. **`fixed_to_alpha` 不能用 `>> 8`**。满列时 `65536 >> 8 == 256`，转 `uint8` 变 **0**
   ——整个满覆盖像素丢失。Skia 源码对它专门有注释：
   "when f = SK_Fixed1, right shifting 8 will get 256, but we need 255"。
2. **X 吸附只在满覆盖时施加**。Skia 的条件是 `fullAlpha == 0xFF && ...`
   （`SkScan_AAAPath.cpp:1518-1520`）。无条件施加会让细笔画系统性偏薄
   （实测 0.30px 笔画偏薄 16%）。
3. **排序必须稳定**。x 相同的边（折线共点处）顺序一变，非零环绕的配对就不同
   ——实测造成 0.043 的覆盖率偏差（逐像素）。次级键用 winding。

**面积 → alpha 的两个分支**：宽度同号（梯形）用两端均值；**宽度跨零必须按三角形**
（`w_pos² / (2·跨度)`），用均值会把三角形当梯形，典型误差正好 2 倍。

**精度与性能（实测，`bench3`）**：

| 场景 | 真值模型（双精度） | 定点模型（朴素） | 定点模型（AET） |
|---|---|---|---|
| 拉丁 12px | 797 μs | 24 μs | 20 μs |
| 拉丁 32px | 6486 μs | 83 μs | 70 μs |
| 汉字 22px | 8695 μs | 106 μs | 85 μs |
| **合计** | **19502 μs** | **275 μs** | **230 μs** |

即定点 AET 版比原来的真值实现快 **~85 倍**。两者都留在库里：
真值版是验证基准（`analytic_aa.hpp`），定点版是生产路径。

对照旧采样法记录（已不适用，保留作历史）：16x 超采样单像素最坏误差 0.031
（约 3.1% 像素面积），亚像素笔画只能给 0.375 / 0.4375 这类离散值。
解析法在定义上就没有这一项。

### 2. 2-bit 亚像素定位（**已做**，2026-12-02）

Skia 的 `SkPackedGlyphID` 带 `kSubPixelPosLen = 2`，横纵各 4 档（0.25px 粒度），
**同一字形的 4 个相位是分别缓存的位图**。本实现按同一语义：
`glyph_bitmap` 新增 `subpixel_x`/`subpixel_y`（0~3，进缓存键），
相位以**轮廓平移**实现，绘制端按笔位小数部分量化、落点仍取整。

不做的影响面（实测）：拉丁文平均 0.22~0.29px、最大 0.5px 的位置误差；
整数字号的全角中文字进位恰好整数，**误差为 0**；非整数 DPI 下的中文 0.21~0.24px。
实测 **95% 的字形落在非整数相位**（平均 0.22~0.34px 误差），收益确定，故已补上。

三个实现上必须避开的坑（都是实测踩到的）：

1. **位图网格不能随相位变**。网格取自**未平移**轮廓，平移只作用于栅格化。
   否则 `floor(bounds)` 在相位 ≥ 3/4 时进位、位图宽高变 1 像素，
   `dpi_text_rasterizes_at_physical_resolution` 的“逻辑包围盒跨 DPI 一致”
   会直接变红（差 8 像素）。
2. **有相位时必须关闭网格拟合**。拟合的职责是“把边缘吸到网格”，
   相位恰恰是“把边缘放到非网格位置”——两者直接对冲。不互斥的话相位平移
   会被拟合吸回去，位图逐字节相同（看起来像“相位没生效”，实则被抵消）。
   与 Skia 的取向也一致：它没有网格拟合这一层。
3. **Skia 分支要单独施加相位**。它用 `build_path(kSpp)` 重建轮廓、不走
   `local_unfitted`，漏传就是相位对 skia-full 完全无效——而灰度分支却生效，
   症状极难定位。相位在采样空间要乘 `kSpp · supersample`。

### 3. >48px 关闭亚像素（**已做**）/ 几何未知降级（**未做**）

按 Skia 的 `SK_MAX_SIZE_FOR_LCDTEXT = 48`（`SkScalerContext.cpp:1156-1176`）
在**物理字号**上设闸（`kMaxSizeForLcd`）。Skia 注释："Beyond this size, LCD doesn't
appreciably improve quality, but it always cost more RAM and draws slower"。

未做：pixelGeometry 未知时的 `kGenA8FromLCD` 降级——霜天没有等价的像素几何概念，
而该降级的目的是应对未知子像素排列，在单一自绘后端下不适用。

### 4. 子像素强度收缩与墨量补偿（**不应用**）

Skia 没有这两个步骤。本管线也不施加——但只在 `SkiaCorrect` 模式下不施加，
`Gamma` / `Skia` 两个旧模式行为完全不变。

## 四、怎么用

```
--st-text-correct gamma       默认，霜天既有观感（不受本次改动影响）
--st-text-correct skia        旧的 Skia 映射曲线（不分桶、不走 FIR）
--st-text-correct skia-full   完整 Skia 管线（本文件描述的那条）
```

对比度用 `--st-text-skia-contrast`（默认 0.5，即 Skia 的 `SK_GAMMA_CONTRAST`）。

## 五、验证

三层，缺一不可：

1. **算法层**：`tests/text_skia_full_test.cpp` 的 LUT 与 FIR **黄金值**用例——
   直接钉住 Skia 公式在默认参数下算出的具体字节。改动任何一处取整、色彩空间、
   量化，这些数字就会变。
2. **接线层**：同文件的 `skia_full_gray_differs_from_gamma`（模式切换真的换了位图）
   与 `skia_full_cache_key_distinguishes_modes`（缓存键区分模式）。
   这两条防的是"改了看不出变化"这个最隐蔽的失效模式。
3. **采样几何层**：`skia_full_supersample_does_not_compress`——超采样 > 1 时字形不得
   被压缩到左半边。**灰度与亚像素两条分支各跑一遍**（它们是两段独立代码）。

### 逆向验证逆出来的三条教训

每一条都对应一次"测试看起来是护栏、实际什么都拦不住"：

| 版本 | 判据 | 为何无效 |
|---|---|---|
| v1 | 墨迹质心 + 字形 `H` | 对称字形被压缩后质心仍在正中 |
| v2 | 墨迹右边界 + 字形 `W` | 只跑灰度分支，而缺陷在 LCD 分支 |
| v3 | 双分支 + 墨量守恒 | —— |

`acc / 0x100` 的取整方向也同理：改成四舍五入后，通道数、单调性、端点三类断言
**全部仍然通过**（它们不碰带小数的商），是黄金值用例才钉住的。

## 六、已知的未覆盖点

- 上述三类刻意差异。
- `SK_USE_LCD_TEXT_3X_FILTER` 编译分支（FreeType 5-tap 路径）未复刻——
  默认构建不走它。
- 彩色字形（COLR/CPAL）、SVG、嵌入位图字体的特殊路径未对照。
- `kGenA8FromLCD` 的触发条件未接入（见差異 3），但 A8 的**生成算法**已按 Skia 实现。
