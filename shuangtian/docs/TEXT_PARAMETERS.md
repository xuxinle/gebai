# 文字渲染参数总表（启动时可设的全部旋钮）

> 用途：调文字观感时**先查这张表**，确认你要动的东西有启动入口、默认值是多少。
>
> **2026-12-02 大幅收缩**：旧的覆盖率 gamma / 网格拟合 / 墨量补偿 / 5-tap 滤波 /
> 字重曲线 / 字号分档 / 类 gamma 全部删除，渲染路径统一到 Skia 管线
> （详见 `SKIA_TEXT_PORT.md`）。**现在只有三个文字参数**，其余旋钮都已不存在。

优先级一律是 **命令行 > 环境变量 > 主题/内置默认**。命令行必须能压过环境变量：
本机残留的 `ST_TEXT_*` 会静默盖掉命令行，而那正是"我明明设了却没生效"最常见的来源。

## 一、当前存在的全部文字参数

| 参数 | 环境变量 | 取值 | 默认 |
|---|---|---|---|
| `--st-text-lcd` | `ST_TEXT_LCD` | `auto` / `on` / `off` | `on`（亚像素 LCD） |
| `--st-text-skia-contrast` | — | `auto` / `[0,3]` | 内置 `0.5` |
| `--st-text-color-emoji` | — | `auto` / `on` / `off` | `on` |

## 二、这三个参数各自管什么

### `--st-text-lcd`

亚像素（LCD）还是灰度。**这是唯一会改位图形态的开关**：

- `on`（默认）：每像素 4 个采样 → 12 项三组 FIR → 三通道各自查表。水平分辨率是
  1/4 像素相位，代价是彩边。
- `off`：单通道，`(r+g+b)/3` 后只查绿表。

**超过 48px 自动退回灰度**（`kMaxSizeForLcd`，对齐 Skia 的 `SK_MAX_SIZE_FOR_LCDTEXT`：
那个尺寸以上 LCD 不再改善观感，只多耗内存与时间）。位图的 `format` 字段会随之写成
`Grayscale`，所以混合端不会按 3 通道去读。

### `--st-text-skia-contrast`

Skia 的 `SK_GAMMA_CONTRAST` 系数，作用于 `MaskGamma` 的查表构造。默认 `0.5`
（= Skia 的 `SK_GAMMA_CONTRAST` 默认值）。

语义要点：`adjustedContrast = contrast · linDst`，所以**暗底（白字）受它影响比亮底小**——
这是 Skia 公式本身的性质，不是实现走样。

### `--st-text-color-emoji`

彩色 emoji（COLR）走彩色层还是单色。单色时跟主题前景色。

## 三、被删除的旋钮（不要再去找）

以下参数在 2026-12-02 随旧算法一起删除。**它们不只是"默认值变了"，而是代码路径整个不存在**：

| 已删参数 | 为何删除 |
|---|---|
| `--st-text-correct`（gamma/skia/skia-full） | 只剩 Skia 一条管线，没有"选哪种"这回事 |
| `--st-text-gamma` / `-digit-gamma` / `-letter-gamma` / `-han-gamma` | Skia 的对比度模型取代了逐类 gamma |
| `--st-text-contrast` | 与 Skia 的对比度重复，保留后者 |
| `--st-text-darken` / `-ink-compensation` / `-min-stem` | 墨量补偿属于旧管线 |
| `--st-text-fit` / `-fit-max-size` / `-fit-slant` | 网格拟合会与亚像素定位直接对冲 |
| `--st-text-lcd-taps` / `-lcd-filter` / `-subpixel-strength` | Skia 的 12 项 FIR 是固定算法，没有"关掉滤波"这一档 |
| `--st-text-weight-curve` | 字重曲线表整个模块删除 |
| `--st-text-gamma-small` / `-gamma-small-max` | 字号分档属于旧管线 |

## 四、调观感时该怎么做

现在只剩两条路：

1. **改对比度**：`--st-text-skia-contrast`（实时可调，不必重编）。
2. **改亚像素开关**：`--st-text-lcd`。

如果这两条都不够，说明要动的是**管线本身**（FIR 系数、LUT 构造、栅格化精度），
那属于改代码而不是改参数——先读 `SKIA_TEXT_PORT.md` 与
`shuangtian/docs/perceptual_changes.md`（观感类改动的八步循环），
不要试图再加一个"调参旋钮"绕过去。

## 五、改默认值之前

**默认值是产品决策**：给候选 + 实测差异，由用户选，选完把依据数字写进注释。
应用默认档要抽成可被测试引用的常量，实现与测试走同一个入口。
