# 性能分析体系（面向**执行者**的使用手册）

> **这份文档的读者是模型/脚本/CI，不是人。** 所以它按「我想知道 X → 跑这条 → 读这几个字段」
> 组织，而不是按模块介绍。每个结论都要求带**统计量**与**口径**——裸数字在本体系里是缺陷。

## 0. 一句话

```bash
st perf gallery            # → 一条命令，拿到"该改哪里"的结论
```

它做四件事：增量构建 → 无头启动（带剖析）→ 采样 → 输出诊断。**不需要知道端口、协议、探针名字。**

---

## 1. 三条命令，覆盖三类问题

| 我想…… | 命令 | 返回 |
|---|---|---|
| 知道"它现在慢在哪" | `st perf <target>` | `findings[]`（每条=判据+证据+位置+建议） |
| 知道"这次改动有没有让它变慢" | `st perf <target> --baseline 旧.json` | 逐指标 `当前/基线−1` + 变慢项计数 |
| 只比两份已存报告（毫秒级） | `st perf --compare 旧.json,新.json` | 同上，不构建不运行 |

可选参数：

| 参数 | 默认 | 说明 |
|---|---|---|
| `--st-frames N` | 200 | 剖析采样帧数。**≥30 才有统计意义**（报告会自己说样本够不够） |
| `--st-bench N` | 同 frames | 让应用每帧强制全量重绘（框架开关 `AppOptions::bench_frames`）。**默认开启**——静止界面第二帧起不重绘，拿不到样本 |
| `--st-bench 0` | — | 显式关闭 → 量**真实交互**（含局部重绘），帧数会少很多 |
| `--profile NAME` | release | 构建/运行档。**用 dev/debug 的数字不能和 release 比** |
| `--out PATH` | `tmp/perf-<target>.json` | 报告落盘位置 |
| `--json` | 关 | 报告原样打到 stdout（自动化读取） |

---

## 2. 报告怎么读（字段语义）

报告是 JSON，`schema` 固定为 `st.perf.report/1`（**字段语义由它保证**）。

```
context   测量环境（后端/渲染器/尺寸/DPI/构建档/帧数）—— 没有它，数字不可比
caveats[] 口径自检：ok=false 就是"这份数据不能用来下结论"
findings[]结论：severity/kind/title/evidence/where/action
sections  证据层：metrics（可比较标量）/ phases / elements / hot_elements / frames
```

### 2.1 `caveats`：先看这里，再看结论

| kind | ok=false 的含义 | 怎么补救 |
|---|---|---|
| `profile` | 跑的是 debug 档（慢 2~4 倍），**不能与其他档比** | `--profile release` 重跑 |
| `samples` | 稳态样本 < 30，分位不可作为结论 | 加大 `--st-frames` |
| `cold_start` | （信息，恒 ok）首 N 帧已排除出分位，另计 | — |
| `clock` | 无 CPU 刻度，元素级读数含读表开销 | 相对排序仍有效，绝对值偏高 |
| `coverage` | 逐帧序列被截断（只留最后 N 帧） | 加大 `--st-frames` |
| `instrumentation` | 埋点异常（栈溢出/未配对 end），读数会偏小 | 查埋点 |

**规则：任何 `ok=false` 的条目，都要在结论里提一句。** 这是本体系存在的意义之一——
模型极易把 debug 档的数字当 release 用。

### 2.2 `findings`：按 `kind` 分流，不要读标题文案

| kind | 含义 | 该看哪里 |
|---|---|---|
| `frame_budget` | 帧内 p95 与 16.67ms 预算的关系 | `sections.metrics.frame_p95_ms` |
| `cold_start` | 首帧耗时（含字体首栅格化/缓存建表） | `--perf-startup` / `ST_PERF_STARTUP=1` |
| `pacing` | 墙钟 ≫ 帧内 = **被限帧**，不是慢 | 无需处理（用 `--bench` 才量上限） |
| `jitter` | p95/p50 大 → 有毛刺 | `where` 里列了最贵的几帧 |
| `idle_churn` | 大量空帧（无像素变化仍走帧路径） | 查谁在每帧请求重绘 |
| `dominant_paint` / `dominant_layout` / `dominant_present` | 某段占比 ≥60% | 对应分段与元素热点 |
| `element_class_hotspot` | 某**类**元素每帧自持耗时占比高 | `sections.elements` |
| `element_hotspot` | 某个**具体**元素最贵 | `where` = 元素 id |
| `startup_total` / `startup_dominant` | 冷启动总时长与其最贵一步 | `sections.steps` |

### 2.3 `sections.hot_elements` 的口径（**易读错，务必看这段**）

```jsonc
{"id": "input-search", "type": "Input", "mean_ms": 2.10, "total_ms": 2.10, "n": 41}
```

- `mean_ms` = **自持**耗时（不含子孙），**按该元素自己出现的帧数**平均；
- `total_ms` = 含子孙的耗时；
- **排序按 `mean_ms`**。

为什么必须分两个：只报含子孙的耗时，排序**永远落在根容器上**（它自己没有几行代码，
代价全是子元素之和）。实测踩过：首版报告把 `app-root` 报成"每帧 55.9ms"，
读者只能得出"整个界面慢"这个已知事实——**这条就是"看不出该改哪里"的成因**。

---

## 3. 埋点：怎么给新代码加剖析

```cpp
#include "st/perf/scope.hpp"

void paint_expensive_thing(...) {
  // 阶段计时（嵌套安全：parent.self 不含 child，不会凭空多出"未归因"时间）
  st::perf::Scope scope{"paint.shadow"};   // 作用域结束自动记账
  ...
}
```

- **名字用 `模块.动作` 形式**（`paint.shadow` / `layout.list`），报告按名字聚合；
- **调用点自动记录**（`std::source_location` 默认实参）：同一名字的几十处调用会自动
  分成几十个调用点桶，报告直接给出最贵的那一处 `file:line`；
- **关闭时零成本**：`Scope` 构造第一件事就是查 `enabled()`，关掉时不读时钟。

启动分解：

```cpp
st::perf::startup_mark("font.load");   // 关键里程碑，同名多次会合并
```

`ST_PERF_STARTUP=1` 时退出会打印「冷启动分解：总 200.8ms（最贵前 5 步）」。

**框架已内置的里程碑**（不需要自己加）：
`app.start` → `backend.create` → `window.create` → `before_first_frame` → `first_frame`。

---

## 4. 六类常见误读（每条都踩过）

| # | 误读 | 真相 | 判据 |
|---|---|---|---|
| 1 | "墙钟 19ms，渲染好慢" | 帧内只有 3.9ms，**被帧预算限帧** | `findings` 里的 `pacing`；看 `wall_*` vs `frame_*` |
| 2 | "p95 19ms，超预算了" | 混进了 200ms 的**冷启动帧** | `caveats` 的 `cold_start`；`sections.metrics.steady_frames` |
| 3 | "dev 档 10ms，比 release 慢 3 倍" | 档位不同，**根本不可比** | `caveats` 的 `profile`；`--compare` 会直接拒绝比 |
| 4 | "`app-root` 每帧 56ms" | 那是**含子孙**的耗时，它自己几乎不花时间 | 看 `mean_ms`（自持）不是 `total_ms` |
| 5 | "3 个样本的中位数是 4.5ms" | 样本不足，分位没有意义 | `caveats` 的 `samples`；`n < 30` |
| 6 | "`--st-bench` 的数字就是真实体验" | 那是**最坏情况**（每帧全量重绘） | 真实交互用 `--st-bench 0` |
| 7 | "元素热点里 `editor` 38ms，可它自己只要 3ms" | 元素层只能告诉“哪个元素贵”，**不能告诉“贵在哪个原语”** | 开 `ST_PAINT_PROFILE=1`，读 `sections.primitives`（见 §2.4） |

---

## 2.4 `sections.primitives`：元素再往下一层（需要 `ST_PAINT_PROFILE=1`）

**元素热点只能告诉你“哪个元素贵”，不能告诉你“它贵在哪个原语”。** 实测代价
（gbcode）：`editor` 每帧自持 38ms，而在元素这一层看不出到底是文字、填充还是裁剪——
降一层就直接读到 `text 14ms / clip_mask 16.6ms / fill_rect 6.6ms`。在那之前只能
改源码、重编、重启再看，一轮 20~30 秒。

```bash
ST_PAINT_PROFILE=1 st perf gbcode --st-frames 60    # 报告里多出 sections.primitives
```

字段：`op` / `calls` / `ms` / `pixels` / `us_per_call` / `hot_sites[]`（`at`=文件:行）。

两个必读口径：

- **`ms` 是“最后一帧”**（与 gallery 的 `--st-bench` 诊断同源），而 `metrics`/`phases`
  是整个采样窗口的分位。**不要拿它们相减**算“未归因”——那不是同一帧。
- **`hot_sites` 才指向可改的那一行**。“fill_rect 6.6ms”不指向任何行动；
  “fill_rect 6.6ms，其中 733 次全在 `canvas.cpp:1336`” 才告诉你去改哪里。

---

## 5. 当前基线（2026-11-02 实测，dev 档 / headless / DPI 1.5 / 1178×736）
> **契约：实测（冻结）**。要更新就追加新一轮，**不要覆盖旧数字**。

```bash
st perf gallery --st-frames 80      # 复现
```

| 项 | 值 | 说明 |
|---|---|---|
| 稳态帧 p50 / p95 | **9.98 / 10.37 ms** | `--bench` 模式（每帧全量重绘，最坏情况） |
| 冷启动首帧 | **~202 ms** | 其中 `first_frame` 185.8ms（字体首栅格化 + 图元缓存建表） |
| 启动分解（ST_PERF_STARTUP=1） | 总 200.8ms | `first_frame` 185.8 / `before_first_frame` 11.8 / `window.create` 3.2 |
| 最贵元素（自持） | `input-search` **2.10ms** | `Input` 类两个实例各约 2ms |
| paint 段占比 | **97%** | layout 0.27ms / paint 9.84ms / present 0 |

**已知的真实性能结论**（由本体系首次量化出来）：
- 首帧 202ms 里 **185.8ms 在 `first_frame`**——即首次绘制时的字体光栅化与图元缓存建表。
  这是一次性成本，但它决定了"用户多久看到界面"。
- 稳态 paint 9.84ms 中，`Input` 类两个实例合计约 4.1ms（占 42%）。

### 5.1 追加一轮：gbcode 与两个绘制原语缺陷（2026-12-03）

口径：dev 档 / headless / **DPI 1.25** / 1280×720 / `--st-bench` 每帧全量重绘 /
`ST_PAINT_PROFILE=1` / 打开 `src/ui/core/element.cpp`（2494 行，带 24 条 LSP 诊断）。

| 项 | 修复前 | 修复后 |
|---|---|---|
| 帧 p50 | 35.30 ms | **23.37 ~ 25.31 ms** |
| `clip_mask` | 8 次 / **8.3 ms**（每次 1.04 ms） | 4 次 / **0.01 ms**（每次 2.1 µs） |
| 诊断波浪线（探针，24 条×200 字宽） | +43.32 ms | **+2.62 ms** |

两个真因（都是**框架层**，不是应用层）：

1. **小数坐标的 `fill_rect` 回落完整路径光栅化**。`Canvas::fill_rect` 的快路径只收
   “四边全为整数”，而界面里大量矩形坐标是小数（行高 17.85、DPI 1.25 下的行顶）。
   实测 **3.013 µs vs 0.056 µs（54×）**（`tools/fill_rect_align_probe.cpp`）。
   修法：轴对齐矩形走**解析覆盖率**（`detail::fill_rect_aa`），与路径管线**逐位等价**
   （`tests/rect_fill_equivalence_test.cpp`，14 组几何 Δ=0，含 DPI 1.25/1.5/2 与裁剪）。
2. **圆角裁剪遮罩每帧重建**。`push_clip_rounded_rect` 每次 `make_shared<Mask>` + 完整
   光栅化，而裁剪区的几何在帧间完全不变（同 `shadow_mask` 的处境）。修法：按
   **相对原点的几何键**缓存（`tests/... clip_mask_cache_does_not_change_pixels`）。

同时修了一个**测量口径缺陷**：`push_clip_rounded_rect` 与它调的 `push_clip_path`
各记一次 `OpScope`，于是报告把真实 8.3 ms 报成 **16.6 ms**（同一段代码算两遍）。
记账粒度保持在“真正做活的那个函数”。

**仍存的瓶颈（已量化，未做）**：`text` 占 paint 的 **60~80%**（138 次调用 / 17~20 ms，
即 102~142 µs/次）。拆开量（`tools/text_draw_anatomy_probe.cpp`）：整形几乎免费
（`measure_width` 0.1 µs/行），冷/热对比 42 ms → 2.1 ms（字形位图缓存**是命中的**），
所以钱花在**小字形的逐像素混合**上：有效像素 13 ns/px，而 SIMD 长行下界是 0.3 ns/px。
原因是小字笔画细、**满格覆盖（≥0.999）比例极低**，那条 `simd::blend_row` 快路径
基本用不上（`tools/glyph_coverage_distribution_probe.cpp` / `text_cost_breakdown_probe.cpp`
都在量这个）。下一步该做的是“短行混合的专用路径”（而不是再去改缓存或整形）。

### 5.2 追加一轮：增量重绘的三处断链（2026-12-03，画廊与 gbcode）

口径：dev 档 / headless / **DPI 1.5** / 1280×720 / **不带 `--st-bench`**（量真实交互与空闲）。

这轮全部是**增量重绘链路**的缺陷——像素结果不变，变的是“本该只重画一小块”的地方
退化成整帧。判据看 `metrics` 的 `full_reason` / `full_culprit`（本轮新加的可观测字段）。

| 场景 | 修复前 | 修复后 |
|---|---|---|
| gbcode 大文件单字符输入 | **1420 ms** | **50 ms** |
| gbcode 大文件 Enter（行数变化） | 1374 ms | 51 ms |
| gbcode 空闲帧 | 47 ms（每 500ms，全量） | **1.2 ms**（且 2 秒内只有 4 帧） |
| 画廊动效页（`pulse` 无限循环） | FULL 6~8 ms / 45 fps | **partial 1.6 ms** |
| 画廊数据页（`ProgressRing` 不确定态） | FULL 2.1 ms / 43 fps | **partial 0.7 ms** |
| 画廊其余页空闲 | 每 500ms 一帧全量 | **0 帧**（完全静止） |

四个真因（前两个在框架层，后两个是应用层的热点）：

1. **不可见元素上报损坏区 → 整帧**。`paint_margin_hint` 只在 `paint()` 里回填，而 `paint`
   对不可见元素在 `visible_` 处就返回 ⇒ 隐藏页里一个动画组件的 hint 永远是初值 −1，
   于是它一上报就要求整帧。画廊的隐藏页里躺着一个聚焦的代码编辑器（每 500ms 闪一次光标），
   把整页逼成 21ms/帧的全量重绘。修法：`record_damage` / `request_animation` 对
   **`effective_visible()` 为假**的元素直接返回（重新可见时 `set_visible` 会标脏重绘）。
   判据 **`full_culprit` 直接点名**了元凶（`demo-code-editor`）。
2. **连续动画的损坏区在帧尾被清掉 → 下一帧 `damage_empty`**。关键帧推进（`advance_animation`）
   写在 `Element::paint` 里，它上报的损坏区会在帧尾被 `take_root_damage` 清掉（那一帧
   已经画了它）——于是下一帧 `collect_tree_damage` 拿到空，落进“损坏区为空 → 整帧”兜底。
   一个 132×84 的 `pulse` 色块呼吸就能把整页逼成 45fps 全量重绘。修法：
   `Element::on_time_advance` 的**基类默认实现**推送关键帧/过渡，`UiRoot::advance_time_driven_states`
   的入口条件从「有唤醒点」扩到「有唤醒点 **或** 上一帧还在动画」（`followup_`）。
   放基类而非逐组件：每个带关键帧的元素都会遇到同一个问题（`Skeleton`/`Spinner`/
   `StatusDot`/`ProgressRing`/`SceneView`…）。
3. **外扩量不分元素，把损坏区四边各胀 60px**。`paint_margin` 原先无条件返回满配 `shadow_lg`
   的外扩（本机实测 **60.5px**）——而真正带大阴影的只有卡片。多元素动画时每块各胀
   121px，一合并就超过视口 55% 阈值。修法：按**元素自身 `style.shadow`** 算（无阴影
   元素只留 2px + 发光/上浮）。护栏是一对用例：`cull_keeps_element_whose_shadow_reaches_viewport`
   与 `cull_skips_shadowless_element_just_outside_viewport`（后者在旧实现下必红）。
4. **编辑器敲键走全文重算**（应用层，见 5.1 同源）：`notify_change` 里的全文哈希、4MB
   全文拷贝、按行重扫无上限、行宽表整表重量。修法：`text_version_` 取代全文哈希；
   去 4MB 拷贝；`highlight_lines` 按入口状态做**增量重扫**（`kMaxRescanLines=48`）；
   行宽表按“行数变化”做位移平移而不是整表重量。

**新增的可观测字段**（`metrics`）：`full_reason`（六条整帧路径：`no_partial_support` /
`damage_too_large` / `layout_changed` / `element_margin_unknown` / `explicit_full` /
`damage_empty`）与 `full_culprit`（第一个要求整帧的元素 id）。
六条路的修法完全不同，不记就等于丢掉了“为什么”——本轮两个根因都是它直接指出来的。

**仍存的整帧路径（已定位，未做）**：gbcode 的差异视图里每次输入仍有 112~240 次
小 damage 上报，合并后覆盖全屏 → `damage_too_large`（实测 46~50 ms/帧）。根源是
`DiffView::push_to_editors` 逐键用 `replace_text_keep_state` **重新合成整栏文本**
（含对齐填充行），于是每一行都被重建。要真正降下来得改成“只重算改动块（hunk）”，
那是 `DiffView` 的算法改动，与本轮的增量重绘链路无关。

### 5.3 追加一轮：声明式 setter 的幂等写入（2026-12-04）

口径同 5.2（dev / headless / DPI 1.5 / 1280×720 / 不带 `--st-bench`）。

上一轮把伤害上限从 1420ms 降到 50ms。本轮再往下拆时发现：那 50ms 里**与编辑内容
无关的静态元素**一直在上报损坏区——「同一份声明重复应用」居然有副作用。

| 项 | 修复前 | 修复后 |
|---|---|---|
| gbcode 单字符输入产生的 damage 上报次数 | **113 次** | **5 次** |
| 其中 Button / Icon / Text / TitleBar | 96 / 12 / 4 / 1 | 0 / 0 / 2 / 1 |
| 编辑器帧（新建实例后首次输入） | FULL 50 ms | **partial 0.9 ms** |

**根因**：声明式重组每次都会把同一批属性**重新写一遍**（`ReconcileStats` 实测
`created=0`——元素被复用，但 setter 照样被调），而 `Button::set_label` /
`IconView::set_icon` / `set_size` / `set_tone` 等 setter **无条件**调
`mark_dirty()` / `mark_layout_dirty()`，于是每个静态元素每帧各上报一块损坏区。
这些块散布在整屏（侧栏、面包屑、状态栏），**合后的包围盒必然是整屏**，正好越过
`damage_too_large` 的 55% 阈值。

**修法**：这些 setter 改成幂等（值没变直接 return）。这是声明式的基本要求——
同一份声明重复应用应当零副作用。

**为何必须用两个正交量判幂等**（踩过）：只断言“没产生损坏区”不够——
内容类 setter（`label`/`icon`/`size`）走 `mark_layout_dirty()`，它**刻意不上报
损坏区**（重排会挑动兄弟，窄脏区盖不住，故走整帧）。只用损坏区判会得到一条
**恒绿的测试**（逆向验证时真发生过：把幂等早退撤掉后那条护栏没变红）。
正确判据是 `dirty()` **与** damage 两面都为假（`tests/ui_setter_idempotence_test.cpp`）。

**仍存的整帧路径**（与 5.2 同源，已量化未做）：输入/滚轮在大文件上仍是 50ms，
`full_reason=damage_too_large`。差异视图的 `DiffView` 在文本/滚动变化时重算整栏，
而光标移动还会连带状态栏文案重排（`Text::set_content` 走布局脏 → 整帧）。
要再降一档需要“只重算改动块 + 状态栏局部重绘”，那是 `DiffView` 与状态栏的
算法改动，不属于“去重复上报”这一类。

### 5.4 追加一轮：三维页 709ms 其实是**冷态一次性成本**（2026-12-04）

之前观察到画廊 `capabilities` 页单帧 **709ms**，看着像三维渲染的问题。
本轮把它量到了底，结论与直觉相反：

| 场景 | paint |
|---|---|
| 首次进入 `capabilities` | **709 ms** |
| 离开再回来（暖态） | **14 ms** |
| 暖态下强制重绘（`repaint`） | **0.7 ms** partial |

**量法教训（很重要）**：前面几次读到的“709ms”全都是**冷态首帧**，而中途几次
“隐藏某某元素 → 降到 75ms / 0.7ms”其实是**测量污染**——`set visible` 本身会触发一帧，
`metrics.paint_ms` 读到的是**上一帧**的值。严谨量法：每次改动后连发两次 `repaint`，
取第二次；或直接按“切页 → 等这一帧真正结束（`frames` 递增）”取。

**冷态成本的真构成**（给 `SceneView` 加临时分段计时量到）：两个 `SceneView`
各自 `draw=0.2ms + end_frame=3.9ms`，合计 **8.2ms**——不是 709ms。剩下的在
首次绘制全局：字形首栅格化、图元/阴影遮罩缓存建表、三维场景首次创建。

**顺带补上的能力**：`SceneView` 原先没有 `render_scale`（`ThreeView` 有），
现已补齐（`set_render_scale` + 属性面 `render_scale`，并新增只读的 `render_size`
用于断言“缓冲真的变小了”）。护栏：`tests/ui_scene_view_render_scale_test.cpp`。
三维控件在 180px 高的演示块上降到 0.5 对观感几乎无影响，但**它不是本轮
709ms 的解药**（那 8.2ms 里本来就只占小头）——现作为“软件光栅下三维的常规旋钮”保留。

### 5.5 大文件编辑：三处“为了一次按键把全部数据重算”（2026-12-04）

目标文件：40000 行 / 4.1MB C++（行均 101 字符）。只改一个小文件参数，
所以下面每个数字都只对应**一个**变量。

| 操作 | 修复前 | 修复后 | 关键改动 |
|---|---|---|---|
| 单字符输入 | **122 ms**（FULL） | **23~30 ms**（partial） | ① `full_ok` 判据恒真 ② 多矩形 damage ③ 去重重叠块 |
| 回车（插行） | **122 ms**（FULL） | **50~58 ms**（FULL） | ④ 行数变化按位移平移状态表 |
| 打开后可滚动 | 只有前 48 行有高亮 | **全文件上色**（19 帧） | ⑤ 渐进而非一次性词法 |
| 稳态空闲 | 52~75 ms/帧（每 500ms） | **1.4~7 ms**（partial） | ⑥ 扫完不再永久续帧 |

**五个独立缺陷**（每个都能单独复现，逐个逆向验证过）：

1. **`full_ok` 判据恒真**：`line_states_.size() != line_spans_.size()`——
   而状态表存“第 i 行**开头**的状态”，**本来就比行数多一格**。于是每次键入
   都被判成“全量重建”，叠加时间预算后就是每键 ~122ms。
2. **损坏区用包围盒面积**：5 条上报（側栏/状态栏/标题栏，合计 7% 面积）
   的包围盒是整屏，一算就过阈值。改成逐块累加面积 + 逐块裁剪绘制。
3. **重叠块重复计面积**：编辑器同时报了整块（997×603）与行区间（984×107，
   完全落在前者里），相加就是 157% 视口。改成先去重被包含的块。
4. **行数变化被当成缓存失效**：插/删行只让行号位移，状态本身仍成立；
   按位移**平移**状态表（与 `line_widths_` 同一思路），回车从 122ms → 50ms。
5. **渐进上色缺两环**：① 被 `kMaxRescanLines` 截断后**直接 return**，大文件
   第 49 行以后**永远不再扫**（没高亮）；② 续帧入口被 `geometry_dirty_` 短路挡住。
   修后按**时间预算**（8ms/帧，值放 `.cpp`）推进，40000 行 19 帧扫完。
   同时修掉“扫完后仍每帧 `request_animation`”导致的稳态空转（52~75ms → 1.4~7ms）。

**量法（这轮最值钱的部分）**：不要看到“几万行就慢”就去改代码结构。
按**分环耗时**一路往下量，每一步都推翻上一步的假设：

```
关闭高亮：122ms → 22ms         ⇒ 在 token 路径（对）
但逐段量 draw：883 次只 4~8ms  ⇒ 对不上 107ms（推翻上一步的细节归因）
于是量 rebuild_line_geometry：每次恰好 8.0ms（= 时间预算上限）⇒ 在反复续扫
再打出判据构成：states=40002 spans=40001 ⇒ `+1` 才是对的，判据写错了
```

分环量尺 `tools/editor_data_cost_probe.cpp` 同时给出了**哪个环节值得后台化**：
词法全量 40000 行 **1195ms**，而增量 48 行只要 **1.7ms**、行宽表 0.08ms。
⇒ 只有词法全量是大头，且它只依赖文本、没理由占 UI 线程。

**剩余（已入 BACKLOG P2）**：回车仍报整块损坏区（编辑器 997×603 占视口 65%，
单这一块就过阈值）。`mark_dirty` 的调用源未定位——已排除四条常见路径，
最可能是声明式重建（`text_version_` 变 → 宿主 `build()` 重跑）导致的整块标脏。

### 5.6 画廊切页：暖态已流畅，卡顿全在**冷态首进**（2026-12-04）

冷/暖两态必须分开报——上一轮“三维页 709ms”就是这个教训。

| 页面 | 冷态首进 | 暖态再进 |
|---|---|---|
| `nav-capabilities`（三维） | **720 ms** | 15.5 ms |
| `nav-audit`（自检台） | **263 ms** | 6.1~7.2 ms |
| `nav-control` | **178 ms** | 6.6 ms |
| `nav-declarative` | **166 ms** | 6.5 ms |
| `nav-native-host` | **145 ms** | 4.8 ms |
| `nav-about` | **107 ms** | 4.9 ms |
| `nav-webview` | **71 ms** | 5.0 ms |
| `nav-overview` / `nav-components` / `nav-properties` | 6~12 ms | 5.5~13.5 ms |
| `nav-motion` / `nav-data`（纯局部帧） | 0.3~0.5 ms | 0.3~1.0 ms |

**结论**：暖态**中位 6.2ms**（已流畅），单次卡顿全在**首次进入**。
`nav-audit` 反复进入三次都是 6.1~7.2ms（不是逐次累积的泄漏）⇒ 那是
**首栅格化/首构建的一次性成本**，不是每帧开销。

**量测提示**：

- 自检台自身只铺 **41 个 Text 元素**（切后 `nodes=103`），而 `paint_text` 每条要做
  `ellipsize` + `measure_width` + `draw` 三次文本端口调用——冷态下每次都可能触发字形解析。
  “41 个元素花 263ms”听着离谱，拆开看每条 6.4ms，就合理了。
- `--st-frames N` **不打印**绘制分解（它只在 `--bench` 路径下打），
  而 `--bench` 是“每帧全量重绘”的最坏情况，不能用来量切页。

**方向（未做）**：按“数据可后台、画面先渲染可见的”，应在启动后**空闲时预热**
各页的首帧（或至少预热首屏可见的字形），把这笔一次性成本从“用户切过去那一刻”
挠到启动后。未做的原因：预热属于应用层策略（逐页 `set_visible(true)→paint→false`），
而当前量到的主要成本是**全局字形首栅格化**（与页面无关），预热收益需先量后定。

---

### 5.7 全面优化一轮：gallery 完整帧的 3 个框架级热点（2026-12-20）

口径：dev 档（也做了 release 对照） / headless / DPI 1.5 / 1280×720 /
`--st-frames 120`（`st perf` 默认 `--st-bench` 每帧全量重绘）/ `ST_PAINT_PROFILE=1`。

| 指标 | 优化前（dev） | 优化后（dev） | 变化 |
|---|---|---|---|
| frame p50 | 10.536 ms | **8.60~8.72 ms**（4 次：9.11 / 8.72 / 8.64 / 8.60） | **−17~18%** |
| frame p95 | 11.437 ms | **9.25~9.37 ms** | **−18%** |
| frame max | 19.484 ms | 11.4~12.4 ms | −36~42% |
| layout 均值 | 1.733 ms | **1.15 ms** | −34% |
| paint 均值 | 9.122 ms | **7.55~7.67 ms** | −16% |
| round_rect（24 次） | 1.84 ms | **0.86 ms** | −53% |
| text（51 次） | 1.20 ms | **1.04 ms** | −13% |

（稳定后三次 8.72/8.64/8.60；第一次 9.11 时有后台编译抢 CPU。
单项原语存在噪声：`clear` 0.42~0.67、`shadow` 0.49~0.76，不要拿它们做 A/B 判据。）

`release` 档对照（同一量法）：frame p50 **10.057 → 9.296 ms（−7.6%）**、
p95 **11.202 → 10.368 ms（−7.4%）**。

`wall_p50` 从 11.1 → 15.0 ms——**不是变慢，是限帧**（`findings` 的 `pacing` 条：
帧内 9.1ms 小于 16.67ms 预算 → `pace_loop` 睡到预算边界）。看 `frame_*` 不看 `wall_*`。

三处根因（逐项实测、逐项回退验证）：

1. **`UiRoot::layout()` 把整棵内容树 arrange 了两遍**（`src/ui/core/ui_root.cpp`）。
   一条 `layout_subtree(*content_, ...)` 在几何签名段之前（第 267 行）与签名段之内
   （第 320 行）**各出现一次**——后者是“引入 geometry_signature 时忘了删旧调用”的重复。
   后果不只是白跑一遗整棵树：**`before` 签名已经是 arrange 后的几何**，于是
   `before == after` 恒成立 → `pending_full_` / `layout_forced_full_` 永不置位，
   几何变了却漏报整帧（“重排后的脏区”）。修：删掉前一次，只留签名段里那一次。
   → layout 1.73 → **1.15 ms**（每帧白省的重复 arrange）。

2. **大圆角矩形的“三带拆分”在引入 sprite 缓存时被删掉，而它们永远进不了缓存**
   （`src/raster/canvas.cpp` 的 `fill_rect`）。
   缓存限 `kGeometrySpriteMaxPixels = 65536`；大卡片在 DPI 1.5 下是 1500×330 ≈ 49.5 万 px
   —— **永远被拒**（`metrics.sprite_rejected` 每帧 33 次），于是每帧重新整路径光栅化。
   实测（一次性解剖量尺，已删；1920×1080 / DPI 1.5，200 轮取最小）：

   | 形状 | 关闭缓存 | 直角基准 | 圆角/直角 |
   |---|---:|---:|---:|
   | 大卡片 1500×330 | 0.279 ms | 0.071 ms | 3.9× |
   | 大卡片 1500×240 | 0.251 ms | 0.052 ms | 4.8× |
   | 输入框 1500×48 | 0.123 ms | 0.011 ms | 11.1× |

   修：把三带拆分恢复到**缓存不适用**的回落路径上（条件：`paint.is_solid()` +
   无遮罩裁剪 + SrcOver；这三条保证与整块路径**逐像素等价**）。
   → round_rect 1.84 → **0.86 ms**。
   先试过“提高面积上限到 512² / 1024²”：**反而变慢**（round_rect 1.68 → 1.91，
   frame_max +30.7%）——大贴图把 sprite 缓存挤掉且建图本身比画一次贵。回退了。

3. **文字覆盖率位图：每行重复做一次裁剪/遮罩/查表查询**（`src/raster/canvas.cpp` 的
   `blend_coverage_bitmap`）。字形位图很小（13px 小字 ≈ 13×13，14 行）、
   而旧写法**每行**都进一次 `blend_coverage_row*`：重新读 `current_clip()`、
   重新 `has_mask_clip()`（遍历裁剪栈）、重新做裁剪交集、重新 `alpha_table(premul)`。
   这些量在**整张位图**上是常量。修：位图级一次预检（灰度 + LCD 两条路都加），
   算术逐字照搬（量化口径一点不改 → 逐位相同）。
   → text 1.20 → **1.04 ms**。
   已排除（未采用）：把 `blend_coverage_row_subpixel` 改成查表（会引入两步量化，
   实测 opacity=0.9/0.75/0.5 下 19~25% 组合差 1 LSB）。

**回归护栏**（`tests/raster_alpha_table_test.cpp`，均做过逆向验证）：
- `bitmap_coverage_fastpath_matches_row_by_row`：灰度路径，位图级 vs 逐行走同一张位图，零容差。
  逆向：把 `begin = x` 改成 `x+1` → 用例变红（5 档全部报差异）。
- `lcd_bitmap_coverage_fastpath_matches_row_by_row`：LCD 亚像素同口径（gallery 默认走 LCD）。
- `tests/raster_geometry_sprite_tint_test.cpp` 的 `geometry_sprite_hollow_ring_matches_fresh_raster`：
  中空圆角边框环走贴图缓存（每行非零游程）vs 关闭缓存直接光栅化——留 2 像素/1 LSB
  （贴图预乘量化的固有代价），判据 `mismatched ≤ 4 && worst ≤ 1`。
  逆向：只贴每行第一个游程（丢右边那条边）→ 差异像素上百、`worst` 远超 1 → 变红。

**已排除项（不要重试）**：
- 圆角边框环的四边带快路径：实测收益只有 1.5×（大卡片 0.174 → 0.113 ms），而**非整坐标下
  16 像素不等价**（`fill_rect` 的边缘抗锯齿与路径不同口径）；收益不值代价。
- `fill_physical_path_with_cache` 里先量面积再算几何键：提前量面积要多走一遍命令流，
  实测 fill_path 1.65 → 1.71（小形状本来就命中缓存、白付了预判）。回退。

**组件层发现**：gallery 的热点元素（Card 0.339ms、Button 0.084ms）里几乎全部时间是
共享的 `Element::paint_box`（边框环 + shadow + 边框）；组件自身 `paint_content` 很少。
所以组件层的改动收不到钱——**这一轮的收益全在共享原语上**。

### 5.8 「切标签页很卡」：切页冷态的两大成本（2026-12-20）

口径：dev / headless / DPI 1.5 / 1280×720。切页 = `show_page`：`set_visible` 十二页
（只有当前页可见）+ `mark_dirty_all` → 整帧 paint。热态（该页已显示过）**6~18 ms**；
**冷态（首次显示）239~746 ms**。冷切那一帧的 paint 拆开（`ST_PAINT_PROFILE=1`）：

| 原语 | 调用 | ms |
|---|---:|---:|
| text | 60~73 | **118~160** |
| shadow | 2 | **87~153** |
| fill_path / round_rect / stroke / clear | — | 共 ~3 |

两条根因（都有量尺量化）：

**① 阴影贴图首次构建（`layered_shadow`）**：大卡片 996×792 × DPI 1.5 = 1494×1188 物理像素，
两层（blur 22 与 6）各先 rasterize_mask 再 `blur_mask`（3 遍 × 2 方向盒式模糊）。
实测（一次性量尺，已删；1920×1080 / scale 1.5）：

| | 改前 | 改后 |
|---|---:|---:|
| 大卡片 996×792 首次 | **168.3 ms** | **89.9 ms** |
| 小卡片 996×85 首次 | 20.6 ms | 12.1 ms |
| 命中缓存 | 0.36 ms | 0.36 ms |

（命中后两轮 0.36 ms，所以它只花钱在第一帧；但用户第一次切到该页就是那一刻。）
优化：`box_blur_pass` 三处改写（均逐位相同）：内层 `sum / divisor` → `(sum * magic) >> 32`
（magic = ceil(2^32/d)，已穷举 r=1..400 × 全范围 sum 验证 0 偏差）、
去掉内层 `std::clamp`、行方向用行首指针。→ **−47%**。
回归：`tests/paint_optimization_test.cpp` 的 `blur_mask_matches_reference_sliding_window`
（5 档含边界与超短边，逐字节 = 0；逆向：把出窗/入窗写反 → 5 档全红）。

**② 字形首次栅格化（~118~160 ms）**：预热本身没错，但**只预热到了元素 text 属性**
（`GlyphWarmup` 收集 `get_property("text")`）——表格行、stat 值、计数等都是**绘制时现场拼的**，
拿不到。本轮的修正：预热时把元素的 **真实字重与文字色** 一并读出来（见
`apps/gallery/main.cpp` 的 `GlyphWarmup::collect`）——此前写死了 `0x000000U` 与 `bold=false`，
而暗色主题的正文是 `#FFFFFF`（缓存键里的 `luminance_bucket` / `sharpness_bucket` 都不匹配）
和 SemiBold 字体面。修后 audit 页首切未命中从 724 → **493**（未命中仍来自运行时拼的文本）。

**未做的方向**：页面自报「我会画哪些文本」的接口（BACKLOG 的 P2 已记：改 8 个页面文件，
且新增内容忘了报会悄悄退化）；`scene-cube` 三维首帧 524 ms（`SceneView`，另一个量级的课题）。

### 5.9 「每次点击都稳定多等一帧」：tick 的源顺序（2026-12-20）

**现象**（用户原话：「是稳定的慢」）：点 Tabs 标签页（或任意点击）每次都卡一下。
**量化**（gallery / headless GPU / 2355×1281 → 物理 3533×1922；长连接，排除建连开销）：

| 口径 | 点击→画面更新 | 该帧本身 |
|---|---:|---:|
| 修前（事件派发在 render 之后） | **15~31 ms** | 2.6~3.6 ms |
| 修后（事件与命令先于 render） | **4.5~5.1 ms** | 3.1~3.6 ms |

**根因**：`Application::tick()` 的顺序是 `render_frame() → server->poll() → poll_event() → pace_loop()`。
输入事件/控制通道命令在**本拍渲染完之后**才被处理 → 置 `repaint = true` → `pace_loop`
看到“有活干”就**睡满一帧预算（16.7ms）** → 下一拍才真正画。
所以多出的 ~16ms 是**每一拍都白睡一次**，与具体组件无关。

**修**：`src/app/app.cpp` 把 `poll_event()`（含合并器 flush）与 `server->poll()` 都挪到
`render_frame()` **之前**——同一份文件里 `tasks.pump()` 的注释早已写明这个原则
（“放 render 之后则永远慢一帧”），只是事件与控制通道当时没一并搬过来。
WebView 事件仍留在渲染之后（成批消费、不要求同帧落屏）。

**逆向验证**：把顺序改回去 → 点击→帧回到 4~16ms 不稳（且首击 15.8ms）；
恢复 → 稳定 4.5~5.1ms。相关回归：`app_*` 20 / `ui_tabs_*` 14 / `frame_budget_*` 4 /
`input_*` 106 / `hover_*` 42 / `focus_*` 28 全绿。

### 5.10 图标热路径：`Icon::path` 每帧重解析 3 遍（2026-12-20）

**量**（`tools/icon_probe.cpp`，已删）：全表 115 图标一轮：
`Icon::path` **3.65 ms**、`Icon::view_bounds` **1.19 ms**、`Icon::has` 0.006 ms。
根因：`Icon::path` 内部调 `view_bounds()` → `optical_fit()` → `view_bounds()`，
每层都调 `svg::parse_path(整段 d)`（圆弧转贝塞尔很贵）——**一个图标每帧 3 次全文解析**。

**修**：`src/ui/graphics/icon.cpp` 加进程级 `parsed_icon()` 缓存（按 glyph 下标，惰性一次性）：
存预解析的命令 + `view_bounds` + `optical_fit`。
结果：`Icon::path` 3.65 → **0.056 ms**（−65×），`view_bounds` 1.19 → **0.006 ms**。
gallery `components` 页：`IconCell` 0.068 → 0.028 ms、`SvgIconCell` 0.32 → 0.13 ms。

### 5.11 GPU `draw_canvas` 每次新建纹理且从不释放（2026-12-20）

`GpuCanvas::bitmap_texture`（`draw_canvas` 的源）原本**每次调用都 `CreateTexture2D` + 视图、
而且从不 `Release`**（泄漏）。SvgIconCell 走 `draw_canvas_at(缓存位图)`，18 格 × 3 档 = 每帧 54 次。
**修**：加内容哈希（宽高 + FNV-1a，192 条 LRU）的 `image_cache_`；命中时零上传零建对象。
结果：`SvgIconCell` 0.13 → **0.031 ms**，同帧 image 原语 2.7 → ~0。

### 5.12 启动后的字形预热在主线程跑了 40 秒（“一开始悬浮都很慢”，2026-12-20）

**现象**（用户原话）：「一开始鼠标在标签页上悬浮反应都很慢」、「全部点过一遍才快起来」
→ 「可能是阻塞了主线程」。**量化**（gallery / headless GPU / 2355×1281）：

| | 预热期间（前 20 s） | 预热完 |
|---|---:|---:|
| 每次点击的延迟 | **17~36 ms** | 5.5~7.9 ms |
| 该帧本身 | 5~6 ms | 5~6 ms |
| `glyph_raster_ms` | **500~900 ms/秒** | 0 |
| `frames` | 停在 4 | 正常 |

**根因**：`apps/gallery/main.cpp` 的 `GlyphWarmup` 在**主线程**每帧切片预热，
但总量很大：495 段文本 ≈ 上万个码点 × 16 相位 = **59551 张位图**（预热实测 24 s，
每秒 500~1000ms）。切片只能压短单次抢占（`warm_codepoint` 一个汉字 ×16 相位要
**1.9~6.2 ms**，实测 `warm_slice_probe`），总量不变→主线程被连续抢 40 s。

**修**：把预热交给 `app.tasks().run_async`（后台线程）。框架对 `warm_*` 的线程契约
（`include/st/text/text.hpp`）：缓存全走 `cache_->mutex`，与绘制并发安全。
→ 预热期间点击 **17~36 → 5.6~6.4 ms**（不再被抢）。

**随之补的并发修正**（后台预热 + 主线程切 DPI/主题）：`glyph_bitmap` 原本在**锁外**
逐个读 `supersample_` / `coverage_contrast_` / … 这些普通 float，而 `set_*` 也写它们
——后台线程读、主线程写就是数据竞争（且键与内容可能取自不同配置，拼出一张错的位图）。
现在 `glyph_bitmap` 在锁内**一次抄下 8 个配置字段**（`ConfigSnap`，`src/text/text.cpp:1483`），
`set_supersample` / `set_subpixel` / `set_coverage_*` / `set_stem_darkening` /
`set_subpixel_sharpness` 全部改成**锁内写**。

**预热是有效的**（对照实测，首切字形未命中）：

| 页 | 不预热 | 预热完（后台） |
|---|---:|---:|
| components | 667 | 444 |
| properties | 498 | 244 |
| audit | 857 | **0** |
| control | 448 | 302 |
| about | 537 | 218 |

**剩下的（未做）**：预热总量 **59551 > 缓存上限 32768 条目**——后半段的预热
会把自己前半段的位图淘汰掉（预热完成的时侯 `cache_entries` 满在上限）。
方向：按页/按屏预热，或提高条目上限。

**另一条未做**（未量化）：后台预热写入时仍会把前台刚用到的字形挤掉（预热期重复点
同一页，每帧仍有 **16~51** 个未命中、帧 7~8ms）。方向上要给“前台刚用过”的位图
保护（如双 LRU 或先预留前台份额）。

### 5.13 “主线程不得阻塞”从约定变成**机制**（2026-12-20）

字形预热那一条的教训是：**光写文档没人执行**。同一个毛病在本仓反复出现：
gallery 预热占主线程 40+ 秒、gbcode 帧首泵里同步 `git status`（513ms/次）与
`git log`（3300ms）。所以把它做成两道闸：

**① 运行期告警（`st/core/thread_role.hpp`）**

- `Application` 构造时 `mark_ui_thread()`；`tick()` 入口括上 `FrameScope`（`in_frame()`）。
- 阻塞原语（`process::run` / `platform::sleep_ms` / `fs::read_text` / `fs::list_dir`）
  结束时调 `report_blocking(what, target, ms)`：**只有“UI 线程 + 帧内 + ≥ 12ms”**
  才打一条 `[blocking]` WARN（带目标名，如 `process::run git 513ms`）+ 累计计数。
  热路径上只是两次 `thread_local` 读 + 一次比较。
- 可观测：`metrics.blocking_count` / `blocking_max_ms`。

**② 静态检查（`st lint` L23）**

- 只看 `apps/` 与 `src/ui/` 的 `.cpp`；只看帧路径函数名（`pump*` / `ensure_*` /
  `refresh_*` / `tick` / `paint*` / `layout*` / `show_*` / `update_*` / `build_*`）；
  只看阻塞原语（`sleep_for`、`process::run`、`fs::read_text/list_dir/walk`、
  `st::git::read_*`、`read_log_page` / `read_blame` / `read_snapshot` /
  `read_file_history` / `read_commit_summaries` / `read_content_at`）。
- **后台 lambda 体不算**（`run_async`/`submit` 回调本来就在工作线程上）——否则会把
  `refresh_git` 里正确的 `tasks->run_async([...]{ read_snapshot(...) })` 误报。
- 首次跑就拓出 5 处真缺陷，全部在 gbcode 帧首泵：
  `ensure_git_log_page`（`read_log_page` 350ms/页）、`ensure_file_history`、
  `ensure_blame`、`ensure_diff`（`read_content_at` 起 `git show`）。已改成
  `run_async` + `post_ui`；反推验证：把接入的告警拆了，`thread_role` 用例变红。

---

## 6. 与既有探针/文档的关系

| 想知道 | 用什么 |
|---|---|
| **一次拿到结论** | `st perf <target>` |
| **逐绘制原语分解 + 最贵调用点** | `ST_PAINT_PROFILE=1` + `st perf <target>`，读 `sections.primitives`（§2.4） |
| 与历史基线对比 | `st perf --compare 旧.json,新.json` |
| 三维/视频渲染性能 | `docs/perf-benchmark.md`（裁云出片与 Blender 对比） |
| 绘制原语的深度诊断 | `docs/PAINT_DIAGNOSIS.md` |
| 内存与产物大小 | `docs/BASELINE_METRICS_20261014.md` |
| 构建/测试耗时 | `docs/BUILD_TEST_PERF.md` |

**一次性的 `tools/*_probe.cpp` 仍然保留**，但它们的存在理由是"验某个具体假设"，
不是"日常看一眼性能"。日常入口是 `st perf`。

---

## 7. 编译时间：头文件里的一个参数值值 **24 秒**

口径：Windows / dev 档 / 28 路并行 / 带 PCH / 目标 `gallery`。

| 改动位置 | 重编单元 | 总耗时 |
|---|---|---|
| 基线（无改动） | 0 | **8.28 s** |
| `theme.hpp` 改**一行注释** | 8 | **32.00 s** |
| `element.hpp` 改**一行注释** | 8 | **32.09 s** |
| `table.hpp` 改一个参数值 | 8 | **32.16 s** |
| `table.cpp` 改**同一个参数值** | **0** | **8.22 s** |

最后一行的对比就是结论：**同一个参数，放在 .cpp 里改是零成本**。
而那里放着的往往只是“车道多宽”“柱圆角多少”这种调一次就不再动的观感参数。

### 7.1 固化为规则：`L22`（头文件只放协议）

`st lint` 的 L22 报两类（提示级）：

1. **头里的浮点参数常量**（`inline static constexpr float kLanePitch = 24.0F`）；
2. **头文件缺 include guard**（重复包含会重复解析整份头）。

首轮扫出 42 条，零误报。处理完之后：参数常量全下沉或豁免（`public:` 协议面、
`mutable` 成员的类内默认值来源）；**include guard 补齐 109 个头**。

刻意**不报**的（否则规则会被整体关掉）：`public:` 段常量（协议面）、整型常量
（容量上限/哨兵多为跨模块契约）、`kPi` 类数学常量、模板/`consteval`/`inline` 函数、
`third_party/` 与构建产物目录（第三方源码内部会 include 自己，加 guard 反而编不过
——实测一次把 `quickjs.c` 加坏过）。

### 7.2 头文件体量的现状（下一步的空间）

`include/**` 共 282 个文件 / 53.6k 行，其中 **940 个函数体写在头里**：

| 文件 | 行数 | 头里的函数体 |
|---|---|---|
| `st/ui/core/element.hpp` | 2006 | **97** |
| `st/ui/dsl/dsl.hpp` | 1498 | **43** |
| `st/shell/shell.hpp` | 1091 | 32 |
| `st/ui/core/ui_root.hpp` | 1010 | 36 |

被引用次数最多的是：`theme.hpp`（218）、`canvas.hpp`（204）、`element.hpp`（190）、
`ui_root.hpp`（110）。

### 7.2.1 下沉之后发现的事实：**重编面才是主因，体量几乎不是**

把 `element.hpp` 的 9 个函数体（共 200 行）沉到 `element.cpp` 后，头从 2005 行降到 **1834 行**，
而改它一行的重编代价是：**32.09s → 31.95s**（编译段 19.51s → 19.37s）——**几乎没有变**。

原因很硬：`element.hpp` 有 **194 个直接包含者**，其中 **86 个是
`class X : public Element`**。改它一行，这批 TU 就得全部重编；
头里多/少几行只影响它们“各自解析多少”，不影响“有多少个要重编”。

对照：改一个 `.cpp`（只属 1 个 TU）= **0 重编 / 8.4s**。

所以判据应该这么写：

> **改一行的代价 ≈ f(这个头被多少个 TU 传递包含)，与头文件大小几乎无关。**

### 7.2.2 由此得出的做法分层

| 头的类型 | 特征 | 有效手段 |
|---|---|---|
| **叶子组件头**（`table.hpp`/`motion.hpp`）| 包含者少、改的多是参数值 | **参数值下沉**：32.16s → 8.22s |
| **根基类头**（`element.hpp`）| 194 个包含者，86 个是继承 | 下沉函数体只省解析量（<1%）；要真降必须**减少包含面**，而继承关系决定了做不到 |
| **全局共享头**（`theme.hpp`）| 218 个包含者，但只有 56 行函数体 | 无空间：成本在数据成员与构造，不在函数体 |

**真正还有空间的一条路**（已评估未做）：把 `Element` 拆成两个头——
`element_core.hpp`（组件继承所需的最小面：虚函数表 + 属性面 + 生命周期）+
`element.hpp`（完整能力：主题应用、动画推进、损坏区记账）。当前 1834 行里
**协议与实现混在一起**，所以 86 个组件头只能吃下全部实现。拆开后它们可能只需前者。
风险：改公共接口、影响 194 个包含点，需要单独一轮。

### 7.4 试过但**收益为零**的几件事（避免下个人重走）

| 尝试 | 结果 |
|---|---|
| 把 `property_schema.hpp` 改成前向声明 | **不可行**：`PropertyType`/`PropertyDesc` 被 **88 个文件**用着，只是一个通过 `element.hpp` 间接带入才没被发现。改前向声明后 88 处同时报错。反过来说：这也是一次有价值的“依赖审计”。 |
| 删掉 `element.hpp` 里未使用的 `webview_port.hpp` | 单 TU 编译 **2.21s → 2.20~2.22s**（噪声范围内）。**已做但收益为零**——它的解析成本已被其他头覆盖（标准库占主导）。保留的理由是“依赖声明要正确”（`ui_root.hpp` 现在自己 include），不是为了提速。 |
| 在 `include/**` 里找“include 了但零引用”的头 | 扫完全部 282 个头：**0 处**（除已修的那一个）。本仓的 include 管理已经很干净。 |
| 把项目头加进 PCH | 反效果：单 TU 3.5s → 5.0s。 |

**方法学教训**：判断“某个 include 要不要删”不能只看**展开体积**
（`webview_port.hpp` 单独展开 1.46MB，看着很大），也不能只看**头文件行数**——
要看**真实 TU 的编译耗时**（`g++ -fsyntax-only <tu>` 跑两次取稳定值）。
标准库一旦被引入，再多一个项目头的边际成本可能在噪声里。

### 7.3 附带发现：PCH 的设计是对的

`st/pch.hpp` 刻意**只放标准库**（不放项目头）。这个决定已被实测支持：
把项目头塞进 PCH 后，单个 TU 从 ~3.5s 涨到 ~5.0s（不需要它的 TU 白白解析）。
不要因为“想再快一点”而把项目头加进去。
