# 模块分层与已知违规

> 这份文档记录**当前分层状态**、**10 处已知违规**，以及每一处**为什么不改**。
> （2026-12-20 用 `py -3 tools/layer_check.py` 重测：原写 8 处，漏计了 `control.hpp` 新增的 1 行×3 处）
> 目的：避免下一个人（或下一个会话）把已经论证过的方案重新试一遍。

## 1. 分层规则

唯一硬约束：**下层不得依赖上层**。层号越小越底层。

| 层 | 模块 |
|---|---|
| 0 | `core` |
| 1 | `math` `codec` `xml` `net` `edit` `md` `lsp` `pkg` `git` `html` `search` `perf` |
| 2 | `text` |
| 3 | `raster` `ext` `geom` `python` |
| 4 | `control` |
| 5 | `ui` |
| 6 | `app` `shell` |
| 8 | `probe` `test`（工具性质，不受层序约束）|

> **2026-12-20 补登 6 个层**（`git` `perf` `python` `search` `html` `geom`）——它们一直在
> `src/` 里、`tools/layer_check.py` 的 `LAYER` 表也早已含它们，只有这张表没跟上。
> 实测依赖：`git`→core、`perf`→core、`python`→core、`search`→core、`html`→math、
> `geom`→core/math/raster/codec（**同层 3**：raster/codec 均属层 3，合法）。

**`st_core` 库 = 层 0–1 里不（传递地）触及 `ui`/`raster` 的模块**：core / codec / math / net /
xml / test / edit / lsp / pkg，共 9 个（详见 `AS_LIBRARY.md`）。

## 2. 当前 10 处违规

**2026-12-20 实测**（`py -3 tools/layer_check.py --count`）——可复现，不再是“相信文档”。
历史：17 → 10（json/async 归位 core）→ 8（Path 下沉 math，2026-10-26）→ **10**（此后
`control.hpp` 在 `37533f32` 2026-11-25 新增了 `window_control.hpp` 一行，基线跟到了 10 处而无人发现）。

| 违规 | 处数 | 文件 | 状态 |
|---|---:|---|---|
| `control(4) → ui(5)` | **6** | `src/control/server.cpp` ×3 + `include/st/control/control.hpp` ×3 | **不改**，见 §3.1 |
| `text(2) → raster(3)` | **3** | `src/text/text.cpp` ×2 + `include/st/text/text.hpp` ×1 | **不改**，见 §3.2 |
| `md(1) → text(2)` | **1** | `include/st/md/markdown_highlight.hpp` | **不改**，见 §3.3 |

## 3. 逐条论证

### 3.1 `control → ui`（6 处）：抽接口会削弱能力，不抽

**用了什么**（按次数）：`EventKind`(23) / `Element`(20) / `ThemeMode`(8) / `Selector`(5) /
`element_to_json`(4) / `Panel`(3) / `Event`(3) / `SemanticsNode`(2) / `SemanticsFlags`(2) /
`apply_properties`(2) / `ScriptHost`(2) / 其余各 1。

**看起来可行的方案**：抽一个 `IElement` 接口（只有 id / type / bounds / props / children），
让 `control` 依赖接口而非 `ui::Element`。

**为什么这个方案不成立**，三条可核验的理由：

1. **`Element` 不是数据，是带行为的基类**。实测 `element.hpp` 971 行、`class Element`
   有虚函数（`type()` / `role()` / `add_child()` / `insert_child()` / 析构），
   还持有 `parent_` / `children_` 的所有权（`std::unique_ptr`）。
   控制通道要做的操作——`invoke_element`（触发动作）、`apply_properties`（写属性）、
   `element_snapshot`（取快照）——**全都要调它的虚函数**。抽接口等于把 `Element` 的
   公开面整体复制一份，然后保证两份永远同步。这不是解耦，是**制造一个必然漂移的镜像**。

2. **控制通道的价值恰恰在于"能操作真实元素"**。它是给智能体用的：
   `find(Selector)` → `invoke(action)` → 读回结果。`Selector` 本身依赖
   `ui::selector.hpp` 的匹配语义（含 `#id` / `Type[attr]` / `:focused` / `^=` 等），
   而那套语义与 `Element` 的 `type()` / 属性表强耦合。抽掉之后，
   `control` 只能操作"某种抽象节点"，而智能体需要的是**这个应用里这个按钮**。

3. **`ScriptHost` / `dsl` 是 UI 侧的执行入口**。控制通道的 `script` 方法（`--st-enable-script`）
   直接调 UI 的脚本宿主。这不是依赖错误，是**功能本身跨层**。

**结论**：这不是"分类错误"，是真实的能力需求。要让 `control` 独立，
得先给自绘 UI 造一套等价于 DOM 的稳定外部模型——那是一个**产品级项目**，
不是重构。**不做。**

### 3.2 `text → raster`（3 处）：抽象早就在了，剩下的是归属问题

**先纠正一个常见误解**：容易以为"文本为了通用性付出了虚调用代价"。**事实相反**：

- `TextRenderer::draw` 的签名是 `draw(raster::Surface& canvas, ...)` —— **接口**，不是 `Canvas`
- `Surface::blend_coverage_bitmap` **本来就是 `virtual`**（`surface.hpp:299`），
  软件 `Canvas` 与 GPU `GpuCanvas` 各一份实现

也就是说**那次虚调用一直在热路径上**，与本次重构无关。所谓"抽接口"不会新增任何间接层。

**剩下真正依赖的**：

| 符号 | 性质 | 频次 |
|---|---|---|
| `Paint` / `BlendMode` / `CoverageFormat` / `PaintOp` | 纯数据/枚举 | 每字形 |
| `Canvas scratch`（2 处）| 字形位图生成 | **冷路径**：有 LRU 缓存（`TextRenderer::Cache`），只在某字形首次出现时走 |

**结论**：2 处违规里，一处是纯数据、一处是冷路径有缓存。**都不是性能问题**。
若要消除，只需把 `Surface` / `Paint` 等定义挪到独立模块（如 `st/gfx`）——
**零性能变化，纯归属调整**。但这没有性能收益，按"性能优先"不做。**不做。**

### 3.3 `md → text`（1 处）：语法高亮要文本类型

`md/highlight.hpp` 需要 `text` 的文本类型做语法高亮。这不是能轻易换掉的东西，
除非把"文本度量"抽象出去（见 §3.2，同样只是归属问题）。**不做。**

## 4. 已经做过的归位（有实际收益）

| 改动 | 依据 | 效果 |
|---|---|---|
| `json` / `json_fwd` / `json.cpp`：`ext` → `core` | 414 行、**只依赖 core**、被 60 个文件引用（含底层 `lsp`）| `lsp`/`pkg` 得以进 `st_core`；违规 17→10 |
| `async`：`app` → `core` | 228 行、**零 st 依赖**（纯异步执行器）| 消除 `ui → app` 违规 |
| `Path` / `PathCommand` / `Polyline`：`raster` → `math` | 636 行、**只依赖 math/geometry + cmath**、**一个绘制符号都不引用** | `text` 对 raster 的依赖从 8 符号降到 6（全是真光栅化）；违规 10→8 |

**判断标准**（三条同时成立才做）：① 该文件**不引用**目标层的任何符号；
② 只依赖更底层；③ 现状属于**分类错误**而非真实需求。
`control → ui` 三条都不满足，`text → raster` 只有第 ③ 条勉强成立（剩下的是归属而非错误）。

## 5. 复现

```powershell
py -3 tools/layer_check.py          # 分层违规清单（判据：下层 include 上层）
py -3 tools/layer_check.py --count  # 只看汇总
```

**当前基线：10 处 / 5 个文件**（2026-12-20 实测，`tools/layer_check.py`）：

| 方向 | 处数 | 文件 |
|---|---|---|
| `control→ui` | 6 | `src/control/server.cpp` ×3（actions/dsl/selector）+ `include/st/control/control.hpp` ×3（script_host/ui_root/window_control） |
| `text→raster` | 3 | `src/text/text.cpp` ×2（analytic_aa_skia_aet/paint）+ `include/st/text/text.hpp` ×1（canvas） |
| `md→text` | 1 | `include/st/md/markdown_highlight.hpp`（`st/text/highlight.hpp`） |

⚠ 本文 §2 上表原写「8 处」（2026-10-26）。此后 `control.hpp` 在 `37533f32`（2026-11-25）
新增了 `window_control.hpp` —— 基线跟到了 10 处而没人发现，因为这 10 处**没有任何脚本数过**。
这就是 §5 要一份可跑脚本的原因（原先只写了一句「按需现写」）。

**口径（写死在 `tools/layer_check.py`，别各自定义）**：

- 层号取分层表；`src/<层>/` 取第 2 段，`include/st/<层>/` 取 `st` 之后那段（**必须先剥 `include/`**，
  否则 `include/st/ui/text/gutter.hpp` 的层会算成 `text` 而误报 4 处）；
- **先去注释但保留字符串**（include 路径就在引号里）——两样都去过一次，直接得到“0 处违规”的假结论；
- 只算「下层→上层」；反向（上层→下层）是正常的。

## 6. 未登记在分层表里的 6 个层（2026-12-20）

> **已补登（2026-12-20 同日晚些时候）**：§1 表已补上 `git` `perf` `python` `search` `html` `geom`。
> 下面保留当时的实测结论（依赖方向）作为依据；`geom` 那一行的「不改成独立头目录」
> 结论已被推翻——**已建 `include/st/geom/`（13 个头从 `st/raster`、`st/math` 迁入，
> 全仓 73 文件 include 同步）**，见 §8.1。

§1 的分层表曾只列 18 个模块，而 `src/` 下有 23 个、`include/st/` 下有 24 个。
缺的 6 个不是新层，是**没登表**：

| 层 | 实际依赖（实测） | 应处层 |
|---|---|---|
| `git` | core | 1 |
| `perf` | core | 1 |
| `python` | core | 1 |
| `search` | core | 1 |
| `html` | math | 2 |
| `geom` | core / math / raster / codec | 3 |

（`html` 实测只引 math，但按「下游需要它」归层 1 或 2 均可；`layer_check.py` 现取 **1**，
两者对违规判定无差：`html` 自己不引 `text`、也没被 `text` 引。）

## 7. 大文件：为什么不拆（2026-12-20 全量实测）

用 `tools/tu_split_audit.py` / `compile_eff.py` 口径（`-O1 -g1 -fsyntax-only`，
**计上源同目录的 `-I`**，否则 `#include "xxx_internal.hpp"` 这类相对 include 解析不到，
得到「only 300 ms」的假数 → 实现体占比虚造成 88%）：

| 文件 | 行数 | 只 include | 完整 | 实现体 | 占比 |
|---|---:|---:|---:|---:|---:|
| `src/pkg/build.cpp` | 6315 | 1906 | 3356 | 1450 | **43%** |
| `src/text/monarch.cpp` | 2040 | 1885 | 3244 | 1359 | **42%** |
| `src/raster/scene3d_script.cpp` | 2863 | 1928 | 2799 | 871 | 31% |
| `src/text/font.cpp` | 3226 | 1584 | 2279 | 695 | 30% |
| `src/geom/gltf.cpp` | 1908 | 1778 | 2465 | 687 | 28% |
| `src/pkg/lint.cpp` | 1264 | 1768 | 2402 | 634 | 26% |
| `src/geom/primitives.cpp` | 1792 | 1367 | 1827 | 460 | 25% |
| 其余 20 个（`app.cpp`/`element.cpp`/`ui_root.cpp`/`terminal.cpp`/`platform_win32.cpp`/`platform_d3d11.cpp` 等） | — | — | — | — | **4~23%** |

**结论**：**全部 27 个 L20 超阈值文件里，实现体占比最高只有 43%**——按 §11.8 判据
（<25% 不允许拆、>50% 才“可讨论”），**一个都不在“该拆”的区间**。
唯一两个能拿出来说的（`build.cpp` 43%、`monarch.cpp` 42%）拆 2 份也是净亏：
`2×1906 + 1450/2 = 4537 ms > 3356 ms`（+35%）。

`build.cpp` 已经在 2026-12-20 拆过一次（`capability.cpp`，340 行，include 面 28→19 头）——
那是唯一**赚钱**的拆法（新 TU 的 include 面真的收窄，改它一行 → st 5.1 s vs 14 s），
剩下的 6315 行是 `build()` 单体（1258 行）+ `compile_units/ensure_framework_library`
（574/528 行），它们是**同一个编译流程的连续阶段**，拆开就付两份 1906 ms 固定开销。

## 8. 平铺还是分目录（2026-12-20）

“平铺”自己不是问题——问题是**能不能靠它赚到东西**（编译时间 / 改动的局部性）。现状：

| 目录 | 顶层文件 | 子目录 | 组编 |
|---|---:|---|---|
| `tools/` | **579**（py 287 + cpp 285 + ps1/sh 7） | `stpm/` `dwab/` `parity/` `zhiwang_legacy/` 四个 | 242 个 `tools/*` 文件登记在 `st.pkg`（硬点名） |
| `tests/` | **470** | 无（`__pycache__` 不算） | `st.pkg` 用 `tests/*_test.cpp` 整目录 |
| `include/st/ui/components/` | **1**（`all.hpp`） | **14 族子目录**（3d/basic/data/editor/feedback/input/layout/list/navigation/overlay/panel/scroll/select/toggle） | `st.pkg` 用 13 条族 glob（`src/ui/components/<族>/*.cpp`） |
| `src/ui/` | 0 cpp（顶层已空） | `core/` `style/` `dsl/` `graphics/` `text/` + `components/<族>/` | `st.pkg` 6 条 glob（5 子包 + components 族） |
| `docs/` | 70 md | `agent-docs/`（117 文件）`images/` | — |

**2026-12-20 已整改**：`src/ui` 顶层 40 模块拆进 5 子包；components 按 14 族分目录
（90 个头 × 族，1 组件 1 头 1 cpp）；9 个聚合 cpp 拆成 28 个单组件 cpp；
8 个聚合头删除（只用组件头）。下表是当时（未改）的记录，保留以对照：

**为什么当时不动**（三条已量过的理由，任一条成立就够）——

> ⚠ **2026-12-20 已按用户要求「按最佳实现整改、不用考虑成本」推翻前两项对
> `ui/` 与 `ui/components/` 的适用**（见上方「已整改」）。下面三条仍然成立的部分：
> `tools/` 579 个文件与 `tests/` 470 个文件保持平铺不动（它们的族是按前缀自然聚的，
> 没有第二个维度可切，且 235 条 `st.pkg` + 239 个自定位脚本的代价仍在）。

1. **没有编译收益**。`st.pkg` 按 glob 收源（`src/<层>/*.cpp`、`src/ui/components/*.cpp`），
   子目录只是壳——拆目录不会减少任何一个 TU 的 include 面，也不会让任何文件变快。
   按 §11.1：**行数/布局是症状，不是成本**。
2. **引流代价太高**。仓库里 `#include "st/…"` 共 **6091 处 / 1403 个文件**；
   把 `include/st/ui/*.hpp` 归类要改其中 `st/ui` 那 **2004 处**。
   而 `st.pkg` 里显式点名 `tools/<文件>` 就有 **235 条**（改名就断），
   293 个 tools 脚本里 **239 个** 带 `__file__` 自定位或硬编码 `tools/` 路径（移目录就断）。
   换句话说：「归个类」要去改 6000+ 处 include + 235 条清单 + 239 个脚本，**而无一项实测收益**。
3. **已经分过的地方都是因为“有职责边界”**，不是为了整齐：`src/ui/components/`（76 cpp）、
   `src/ui/text/`（8）、`apps/<应用>/`、`tools/stpm/`——每一处都对应一条可以一句话说清的职责线。
   `tools/` 里 579 个文件是 228 个族的探针/脚本（最大族 `text` 53 个），**族是按前缀自然聚的**，
   没有第二个维度可以把它们分开（按用途分要一个文件多个头衔，反而不如现在能 grep）。

**如果将来真要做**，唯一有道理的切法是 `tools/` 按**阶段**分成三个子目录：
`maintenance/`（探针与量尺）/ `e2e/`（`*_e2e.py`）/ `misc/`——但这同样得同步
235 条 `st.pkg` 项 + 239 个自定位脚本，而它不省一丝编译时间。**登记、不做，等有实测收益再说。**

### 8.1 平铺里唯一真正的「归类错位」（2026-12-20 **已改**）

`src/geom/` 13 个 cpp 没有对应的头目录（头在 `st/raster/` 与 `st/math/`）——曾被登记为
「改它要改 69 个文件 132 处 include，而包图**已经算对**，不做」。
**2026-12-20 按「按最佳实现整改」推翻该结论、已执行**：

- 新建 `include/st/geom/`（13 个头：api_manifest collision gltf mesh_ops pick primitives
  quaternion scene_animation scene_describe scene_graph scene_schema scene_serialize skin）——
  **同名对**：`src/geom/<x>.cpp` ↔ `include/st/geom/<x>.hpp`，13 对一一对应；
- 从 `st/raster` 迁入 11 个（api_manifest gltf mesh_ops pick primitives scene_animation
  scene_describe scene_graph scene_schema scene_serialize skin），从 `st/math` 迁入 2 个
  （collision quaternion）；
- 全仓 include 同步（**73 文件**，含 docs/tests/tools/apps）；
- 副作用（有意，且是改正）：`pkg_graph` 的 `package_of_unit` 不再靠「自 include 猜」，
  直接同目录命中 `st/geom`；tests/pkg_graph_test 的两个旧反例（用 gltf/scene_animation）
  换成现存真实反例（`st/ui/text/text_port.hpp` 与 `text` 双候选）。

> 历史注：§8 开头那段「归个类要改 6000+ include → 不做」的口径 **不适用于这一类**：
> geom 的头只是错位（文件本来就在，只是住在别人的目录里），改的是 13 个头名前面的
> 包名，且包图/尺寸都不变。现在改完了。
