# 文字渲染参数总表（启动时可设的全部旋钮）

> 用途：调文字观感时**先查这张表**，确认你要动的东西有启动入口、默认值是多少、
> 与哪些参数会互相抵消。改任何默认值之前先读最后两节。

优先级一律是 **命令行 > 环境变量 > 主题/内置默认**。命令行必须能压过环境变量：
本机残留的 `ST_TEXT_*` 会静默盖掉命令行，而那正是"我明明设了却没生效"最常见的来源。

## 一、像素形态（决定每个字形位图长什么样）

| 参数 | 环境变量 | 取值 | 默认 |
|---|---|---|---|
| `--st-text-lcd` | `ST_TEXT_LCD` | `auto`/`on`/`off` | `on`（亚像素 LCD） |
| `--st-text-lcd-filter` | `ST_TEXT_LCD_FILTER` | `auto`/`on`/`off` | `on` |
| `--st-text-lcd-taps` | `ST_TEXT_LCD_TAPS` | `auto` / 5 个逗号分隔数 | `8,77,86,77,8` |
| `--st-text-subpixel-strength` | `ST_TEXT_SUBPIXEL_STRENGTH` | `auto` / `[0,1]` | `0.50` |
| `--st-text-correct` | `ST_TEXT_SKIA_LUT`（`=1` 即 skia） | `auto`/`gamma`/`skia` | `gamma` |
| `--st-text-skia-contrast` | — | `auto` / `[0,3]` | 内置 |
| `--st-text-color-emoji` | — | `auto`/`on`/`off` | `on` |

## 二、字重与墨量（决定"实不实、黑不黑"）

| 参数 | 环境变量 | 取值 | 默认 |
|---|---|---|---|
| `--st-text-gamma` | `ST_TEXT_GAMMA` | `auto`/`off`/数值 | 亮 `1.10` / 暗 `0.60` |
| `--st-text-contrast` | `ST_TEXT_CONTRAST_STRENGTH` | `auto` / `[0,3]` | 亮 `1.0` / 暗 `0.60` |
| `--st-text-digit-gamma` | `ST_TEXT_DIGIT_GAMMA` | `auto` / 数值 | 亮 `1.60` / 暗 `0.58` |
| `--st-text-letter-gamma` | `ST_TEXT_LETTER_GAMMA` | `auto` / 数值 | 亮 `1.60` / 暗 `0.50` |
| `--st-text-han-gamma` | `ST_TEXT_HAN_GAMMA` | `auto` / 数值 | 亮 `1.60` / 暗 `0.85` |
| `--st-text-darken` | `ST_TEXT_DARKEN` | `auto`/`on`/`off` | `on`（仅 CFF 生效） |
| `--st-text-min-stem` | — | `auto` / `[0,1]` | 内置 |
| `--st-text-gamma-small` | `ST_TEXT_GAMMA_SMALL` | `auto` / 数值 | 空（不分档） |
| `--st-text-gamma-small-max` | — | 物理 px | `21` |

## 三、字形几何（拟合与补偿）

| 参数 | 环境变量 | 取值 | 默认 |
|---|---|---|---|
| `--st-text-fit` | `ST_TEXT_FIT` | `auto`/`off`/`light`/`normal` | `off` |
| `--st-text-fit-max-size` | `ST_TEXT_FIT_MAX_SIZE` | `auto` / 物理 px（0=不限） | 0 |
| `--st-text-fit-slant` | — | `auto` / 物理 px | 内置 |
| `--st-text-ink-compensation` | — | `auto`/`on`/`off` | 跟 `fit` 走 |

## 四、跨字号映射

| 参数 | 环境变量 | 取值 | 默认 |
|---|---|---|---|
| `--st-text-weight-curve` | `ST_TEXT_WEIGHT_CURVE` | `auto`/`off`/文件路径 | 按主题选内置表 |
| `--st-ui-font-scale` | `ST_UI_FONT_SCALE` | `auto` / 数值 | `1.0` |

## 五、诊断

`ST_TEXT_DEBUG=1` 会打印**渲染器实际生效值**（不是配置值）：
`theme_gamma / fit / class_gamma / lcd_taps / subpixel_strength / contrast / darken`。

**怀疑"参数没生效"时先看这一行**，不要去猜。历史上踩过：日志打印的是局部变量而非
渲染器实际值，导致"看日志以为修复没起作用"，跑去改错的地方。

## 六、三条互相抵消的关系（改动前必读）

1. **类 gamma 遮蔽全局 gamma**——渲染器优先级是「字形类 > 字重曲线 > 字号二档 > 全局」。
   类 gamma 默认有值，所以 `--st-text-gamma` 曾完全无效。现已修复：**显式给全局 gamma
   会把三档类 gamma 清 0**（落回全局）。
2. **γ 与 contrast 反向作用**——提 γ（减墨）会抵消对比度带来的实心增长。
   两者必须**成对调**，单看一个会得到相反结论。
3. **滤波核与 DPI 强相关**——1.5x 下窄核对 mid/solid 几乎无影响（笔画已占 4~6 物理像素），
   1x 下才是负优化（彩边 +51%、实心反而更少）。**量尺的 DPI 必须与用户实际使用的一致**。

## 七、产品优先级：低 DPI 优先

用户定调：**优先优化低 DPI，高 DPI 天生更好**（物理像素多，子像素分配差异被摊薄）。
所以文字观感改动必须**在 1x 下量、在 1x 下验收**。

低 DPI 的根因是“物理字号小时笔画占比低 → 字发虚”——这个诊断是对的。

但**已知的两种“修正”手段都试过、都失败**（2026-12-02）：

- **对比度 S 曲线**（`--st-text-contrast`）：指标上实心 1115→1451（+30%）、
  mid/solid 1.387→0.838，**但实际是灾难**——它在覆盖率空间把中间调往上推，
  而“推中间调”对“笔画边缘发虚”和“字怀（字内空白）被填”是**同一个动作**。
  笔画密集的小字（如“阴影图空间压缩”）聚成一团黑，用户判为“太糊、一大坨墨”。
- **`WeightCurve`**（`--st-text-weight-curve`）：按物理字号映射，本质是①的包装，同样问题。
  亮色曲线表已撤除。

⚠ **这两次翻车的共同点是度量失效**：当时的指标（实心像素、墨覆盖、Σ墨）
**都看不出字怀被填**——因为“实心变多”与“糊成一坨”在同一个数字上是同一个方向。
墨覆盖只从 19.6% 涨到 19.9%，我当时据此排除了“糊成一片”，那个推理是错的。

**如果要做下去，前提有两条**：
1. 先建**字怀保留率**的度量（密集字内部空白像素占比，或封闭区域数）；
2. S 曲线若用于亚像素路径，必须**保住三通道相对差**（不得放大彩边）。

而且必须在 **gbcode 真窗口**上验：gallery 的卡片副标题是稀疏短句，
恰好避开了最脆弱的情况（笔画密集的中文小字），所以之前的对比图“看起来还行”。

## 八、改默认值之前

1. **先量后改**，且量尺的 DPI/主题/字体与用户实际使用一致；
2. **一次只改一个变量**，成对参数（γ+contrast）要一并报出；
3. **默认值是产品决策**：给候选 + 实测差异，由用户定，别自己拍；
4. **聚合指标必须配形态检查**：指标改善而字变糟，在文字上已经发生过两次；
5. **验收用真实应用的真实文字**（gbcode 的中文代码注释），不要只用测试台截图。
