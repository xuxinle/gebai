# 增量编译速度 — 基线（2026-12-19）

> 目的：把「改一行 → 看到结果」的墙钟固化成**可复测的尺子**，避免下次再「换口径得相反结论」。
> 量尺：`tools/incr_bench.py`（四个固定场景，从 verbose 输出解析 PCH 构建次数 / 框架重编数 / 目标重编数 / 是否触发 st 自重建）。
> 机器：28 逻辑核 / 32 GB / g++ 16.2.0 (MinGW) / Windows 11。所有数字为本机实测。

## 0. 怎么跑

```bash
py -3 tools/incr_bench.py                    # 四个场景全跑（会临时改文件后原样还原）
py -3 tools/incr_bench.py --cases noop,self --json tmp/incr_base.json
```

| 场景 | 做什么 |
|---|---|
| `noop` | 无改动 `st build gallery --profile dev --verbose` |
| `fw_cpp` | 改 1 个框架 .cpp（`src/geom/primitives.cpp` 追加一行注释） |
| `header` | 改 1 个广传染头（`include/st/ui/core/element.hpp` 追加注释） |
| `self` | 无改动 `st build st --profile dev --verbose` |

## 1. 基线（HEAD 55558afc，工作区干净）

| 场景 | 墙钟 | **PCH 建了** | 框架库重编 | 目标重编 | 自重建 |
|---|---|---|---|---|---|
| `noop` | **8.08 s** | **2 次** | — | 0 | 否 |
| `self` | **7.95 s** | **2 次** | — | 0 | 否 |
| `fw_cpp` | **16.05 s** | **2 次** | 1 | 0 | 否 |
| `header`(element.hpp) | 待测（走自重建触发面） | | | | |
| 改 `include/st/core/error.hpp` | **155 s** | | 4/492 | 8 | **是（1m47s 自重建）** |

## 1.1 第 1 步后的实测（2026-12-19 15:0x）

改动：`build()` / `build_test_binary()` 的「框架贡献合并 + optional_include_dirs 注入 + PCH 口径」收成一份
（`merge_framework_contribution` / `with_optional_include_dirs` / `framework_include_dirs_for`），
并把 per-target `optional_include_dirs` 从 `build()` 的 `effective.include_dirs` 里拿出去（它本该只给它那个目标）。

| 场景 | 改前 | 改后 | 说明 |
|---|---|---|---|
| `noop` | 8.08 s / PCH 2 次 | **3.24 s / PCH 0 次** | 同一份 `.gch` 不再被互判无效 |
| `fw_cpp` | 16.05 s / PCH 2 次 | **6.76 s / PCH 0 次** | 只重编那 1 个单元 + 链接 |
| `self`（稳态） | 7.95 s / PCH 2 次 | **3.53 s / PCH 0 次** | 首次跑含一次框架缓存重建（37 s），属一次性 |
| 切换目标 gallery→st 连续四次 | — | 0.70 / 1.38 / 3.35 s | 无“切换即重编百单元” |
| `st build gbcode`（切到另一目标） | — | 25.6 s（框架库重编 4 = cap-flavor 首次） | 属一次性的 capability flavor 切换 |
| `st test pkg_` | — | 33 passed / 0 failed | |
| `st lint` | 违反 0 | 违反 0 | |
| `st test`（全量） | 12 例红（基线） | 11 例红 + 1 例新红=docs_map | docs_map 红是因为新文档未登记地图，已补登 → 现在 11 例红（与基线一致） |

逆向验证：把 `build()` 里“不把 optional_include_dirs 注进 `effective`”那一段改回去，
ST_PCH_DEBUG 立刻回到两份 stamp 互切。


## 2. 基线里量到的三条真缺陷

### 2.1 同一个 `.gch` 一轮构建里被建两次（身份漂移）

`ST_PCH_DEBUG=1` 实测（`ST_PCH_DEBUG=1 st build gallery --profile dev`）：

```
[pch-debug] 重建  记录 stamp=13b14fae85070e27  当前 stamp=b7b477e049e70a42
  包含目录: include, third_party, sqlite, micropython, webview2, deps/st-treesitter,
            deps/tree-sitter/lib/include, deps/tree-sitter/lib/src, deps/tree-sitter-cpp/src   (9 项)
[pch-debug] 重建  记录 stamp=b7b477e049e70a42  当前 stamp=13b14fae85070e27
  包含目录: include, third_party, sqlite, micropython, webview2                               (5 项)
```

两份 material 的**唯一差异**是 `deps/` 那 4 个 `-I`（`include_dirs` 里的其余标志逐项相等）。

根因链（`src/pkg/build.cpp`）：

1. `build()` 第 4603-4610 行把**所有 target 的 `optional_include_dirs`** append 进 `effective.include_dirs`；
2. 第 4939 行（仓库内自建）`framework_manifest = effective` → 框架库作用域拿到的清单已带那 4 个目录；
   `build_framework_archive` 里 `scoped.framework_include_dirs = absolute_include_dirs(framework_manifest)` → 9 项；
3. 应用侧 `build_options.framework_include_dirs = absolute_include_dirs(manifest)`（原始清单）→ 5 项；
4. `ensure_pch` 的 stamp 含 `pch_includes` → 两侧互判无效 → 每轮构建**各建一次 PCH**（每次 ~4 s）。

附带代价：`pch_token` 进单元编译指纹 → 一轮切换里框架库「重编 193 单元」（实测 2026-12-19 22:25 那次 st 自重建）。

### 2.2 「框架贡献合并」被复制了两份（其中一份还重复了五遍）

`src/pkg/build.cpp` 第 4701-4721 行（`build()`）与 6329-6345 段（`build_test_binary()`）各自
写了一遍 `append(include_dirs/flags/c_flags/defines/system_libs) + toolchains 非覆盖并入`；
且第 4705-4714 行把同一段五句 append **抄了两遍**。三处（另含 `build_target` 里的
optional include 注入）口径是复制的 —— 2.1 的漂移正是复制出来的一份与另一份漂了。

### 2.3 改任意头都触发 st 自重建（1m47s）

`tools/stpm/main.cpp` 的 `self_source_candidates()` 把 `include/` 下所有头文件都计入
「工具出生快照」，所以改 `include/st/core/error.hpp` 一类只读框架头也触发
「检测到构建工具源码有更新 → 自动重建」，实测 **155 s**（其中自重建 1m47s）。

## 3. 验收判据（后续每一步对照）

| 判据 | 基线 | 目标 |
|---|---|---|
| `noop` 墙钟 | 8.08 s | ≤ 2.5 s |
| `noop` PCH 构建次数 | 2 | **0**（无改动不建） |
| `fw_cpp` 墙钟 | 16.05 s | ≤ 9 s |
| `fw_cpp` PCH 构建次数 | 2 | **0** |
| 切目标（gallery→st）框架重编数 | 193（实测 22:25 自重建那轮） | 0~个位数 |
| 改只读框架头是否触发自重建 | 是（155 s） | 否 |
| 改 `tools/stpm` / `src/pkg` 是否触发自重建 | 是 | **是**（逆向验证必须成立） |
| `st test` | 既有 12 例红（改动前即红） | 不新增红 |
| `st lint` | 既有基线 | 不新增 |

## 4. 全部四步做完后的终态数字（2026-12-19 23:5x）

| 场景 | 基线 | 终态 | 变化 |
|---|---|---|---|
| `noop` 墙钟 | 8.08 s | **0.44~0.58 s** | **×15** |
| `noop` PCH 构建次数 | 2 | **0** | ✓ |
| `fw_cpp` 墙钟 | 16.05 s | **8.89 s** | ×1.8 |
| `fw_cpp` PCH 构建次数 | 2 | **0** | ✓ |
| 改 `include/st/core/error.hpp` | 155 s（含自重建 1m47s） | 不再触发自重建（仍是真依赖 → 重编那些单元，属应得） | — |
| 改 `include/st/ui/core/element.hpp` | 66.1 s（重编 102） | 66.1 s（同上；只做依赖修正，不改重编面） | — |
| 改 `src/pkg/build.cpp` 一行 → st | 69 s（自重建 1m04s） | **14.0 s**（自重建 12.7s） | ×4.9 |
| 改 `src/pkg/capability.cpp` 一行 → st | （新文件） | **5.1 s** | — |
| 单 TU `build.cpp` 体重（-fsyntax-only） | 3.3 s | 3.26 s（拆出 340 行；`capability.cpp` 1.52 s） | — |
| 单 TU `element.hpp` 体重 | 1384 ms | **1142 ms** | −17%（前向声明 `Surface`、`TextPort`） |
| `st test` 全量失败数 | 12（基线） | **11**（`use_pch_true_...` 从超时转绿） | −1 |
| `st lint` | 违反 0 | 违反 0 | ✓ |

### 4.1 四步各自做了什么

**第 1 步 — 口径归一 + 修 PCH 身份漂移**

- 新增 `merge_framework_contribution()` / `with_optional_include_dirs()` / `framework_include_dirs_for()`：
  `build()` / `build_test_binary()` 两处各自写的「框架贡献合并 + optional include 注入 + PCH 口径」收成一份；
  同时删掉 `build()` 里**被抄了两遍**的五句 append。
- 把 per-target `optional_include_dirs` 从 `build()` 的 `effective.include_dirs` 里拿出去（它本该只给它那个目标，
  不应该是工程级 `-I`）—— 这一条正是 PCH 身份漂移的根：仓库内自建时 `framework_manifest = effective`，
  把 `deps/` 那 4 个 `-I` 带进了「框架库作用域」的 PCH 创建口径，与应用侧 5 个算出的 stamp 互切。

**第 2 步 — 收敛 st 自重建触发面**

- `tools/stpm/main.cpp` 的 `self_source_candidates()`：从「把 `include/` 整棵目录 `walk` 进去」
  改为「`st` 目标源集的 `#include "…"` 传递闭包」（用 `st::pkg::lex::lex_line` 的双视图：`code` 判
  这行真是 `#include`，`uncommented` 取路径 —— 不净化的话 `main_template` 裸串里的 `#include` 会把整条 UI 链拖进来）。
  实测出生快照 **612 → 133 条**（`include/st/ui/core/element.hpp` 等 170 多个无关头不再触发自重建）。
- 顺手修了两处真实的依赖错误：
  · `tools/stpm/perf_command.cpp` 只要一个常量 `kAgentOnlyNotice` 却 include `st/control/control.hpp`
    （拖着整条 UI 链 48 个文件）→ 把常量抽到小头 `include/st/control/agent_only_notice.hpp`；
  · `st_target->sources` 里的精确文件（`src/ui/core/window_control.cpp`）原先用 `add_tree(父目录)` 把 `src/ui/`
    整个目录的 32 个源都收进候选 → 改用 `expand_glob`。

**第 3 步 — 头部变异面（只做两件有实测收益的）**

- `element.hpp` 的 `#include "st/ui/text/text_port.hpp"` 与 `#include "st/raster/surface.hpp"`：
  本头只用 `TextPort*`（注释里早已写明“前向声明就够”）与 `raster::Surface&`（只出现在签名里）
  → 改成前向声明；单 TU 体重 **1384 → 1142 ms（−17%）**。
- 三个 TU（`scene_view.cpp` / `scroll.cpp` / `slow_content.cpp`）调用 `canvas.fill_rect(...)`、原先靠
  `element.hpp` 间接拿到 `Surface` 完整定义 → 各自补 `#include "st/raster/surface.hpp"`。
- **不做**的（有测量依据）：
  · 把 `Event`/`EventKind`/`MouseCursor` 等纯数据类型拆到 `element_types.hpp`：模拟后只减 23/493 个传递包含者（4.7%），不值；
  · 拆 `element.hpp` 的数据区：`element.hpp` 有 106 个 `class X : public Element` 派生类、186 个直接包含者，
    拆数据类型改不了「改一行就重编 102 个单元」；
  · 拆 `.cpp` 改行数：CONVENTIONS §11.6 的纪律（固定开销大、实现体小 ⇒ 拆了必亏）。

**第 4 步 — `build.cpp` 按职责拆 TU**

- 拆出 `src/pkg/capability.cpp` + `src/pkg/capability_internal.hpp`：
  「目标能力探测 + 按需裁剪」（`target_uses_*` / `target_matches_source` / `auto_prune_units`，340 行）。
  这组只依赖清单/fs/包图/词法器，不碰编译器与工具链 —— include 面从 28 头 → 19 头。
- 实测：改 `capability.cpp` 一行 → `st build st` **5.1 s**（原改任何一处 `build.cpp` 都是 14 s）。

### 4.2 门禁

- `tools/incr_bench.py`：四个固定场景的量尺（noop / fw_cpp / header / self）。
- `tools/check_incr_gate.py`：断言 `noop` 的 `pch_built == 0` 且墙钟 ≤ 5 s（堵两个静默退化）。

### 4.3 逆向验证（做过的）

- 第 1 步：把「不把 optional_include_dirs 注进 `effective`」那一段改回去，`ST_PCH_DEBUG=1` 立即回到两份 stamp 互切。
- 第 2 步：改 `include/st/pkg/cpp_lex.hpp`（在闭包内）**仍触发**自重建（63 s）；改 `include/st/ui/core/element.hpp`（不在闭包内）**不再触发**（66 s，只是那 102 个单元该重编）。
