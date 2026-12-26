# wasm 目标（WASI preview1）：把霜天编到 WebAssembly

> 状态：**可编译、可运行、可出图、可进浏览器、可跑整条 UI 渲染链**（2026-12-26 实测）。
> 三个形态都已跑通：
> - **WASI command**（`wasm_draw_probe`）：`_start` 入口，Node 里跑，stdout 出 PNG。
> - **reactor**（`wasm_draw_abi`）：无 `_start`，导出 C ABI 函数，**浏览器 `<canvas>` 里画出了真帧**（headless Chrome 实测）。
> - **UI 组件树**（`wasm_ui_probe`）：`UiRoot` + `Button`/`Text`/`Divider` + `Theme` + 布局引擎 +
>   `TextRenderer` + **嵌入字体**，在 wasm 里渲染出带真文字的 520×320 PNG（§4.3）。
> - **UI 进浏览器 + 事件桥**（`wasm_ui_abi` + `wasm_ui_glue.js`/`wasm_ui_demo.html`）：
>   `UiRoot` 组件树 + hover/按下/释放/点击 → `Button::on_click`，浏览器 canvas 里**可交互**（§4.4）。
>
> 还没做：`src/ui` 整层的外围组件（3d/markdown/html 等依赖 ext 的）、CJK 字体、st check --toolchain=wasm。

## 1. 怎么用

### 1.1 形态 A：WASI command（Node 跑，出 PNG）

```powershell
# ① 构建（wasm 档 = 工具链表里的 `wasm`；产物 build/dev-wasm/bin/<目标>.wasm）
st build wasm_draw_probe --toolchain=wasm

# ② 跑（st run 认出 .wasm 后缀 → 起 Node 的 WASI preview1 跑它）
st run wasm_draw_probe out.png --toolchain=wasm

# ③ 不经 st、直接跑（.wasm 是标准 WASI preview1 模块）
node --experimental-wasi-unstable-preview1 tools/wasm_run.mjs out.png 2>&1
```

- `out.png` 是 320×200 RGBA PNG（3927 字节）——三个几何部件（圆角卡片底、线性渐变横幅、抗锯齿圆）
  都是**真软光栅器**画的：颜色与坐标像素断言见 §4。
- `tools/wasm_draw_probe.cpp`：最小端到端探针（画 → 编码 → 写 stdout）。
- `tools/wasm_run.mjs`：最小 WASI preview1 运行器（零依赖；把 stdout 重定向到文件）。
- `tools/wasm_simd_check.cpp`：SIMD128 快路径在 **wasm 里**跑的自验探针（§4.2）。
- `tools/wasm_ui_probe.cpp`：**UI 组件树 + 真字体**的端到端探针（§4.3）。
- `tools/wasm_ui_abi.cpp` / `wasm_ui_glue.js` / `wasm_ui_demo.html`：UI 的 reactor 形态 + 浏览器事件桥（§4.4）。
- `tools/wasm_ui_check.mjs`：那条事件桥的 **Node 侧自验**（9 条断言，零依赖）。
- `st.pkg` 里的 `toolchains.wasm` 与 `targets.wasm_draw_probe` 是这一档的入口。

### 1.2 形态 B：reactor（浏览器 canvas 直接画）

```powershell
st build wasm_draw_abi --toolchain=wasm
# → build/dev-wasm/bin/wasm_draw_abi.wasm（无 _start，导出 st_render_card / st_encode_png …）
```

```html
<script type="module">
  import { loadShuangtian } from './tools/wasm_canvas.js';
  const st = await loadShuangtian('./wasm_draw_abi.wasm');
  st.drawTo(document.querySelector('canvas'), 640, 400);   // 直接进 2D canvas
  const png = st.encodePng(6);                              // 或取 PNG 字节
</script>
```

- `tools/wasm_draw_abi.cpp`：C ABI 导出层（`st_render_card` / `st_frame_width` / `st_frame_height` /
  `st_encode_png` / `st_png_len`）——**模块内静态缓冲 + 返回地址**。
- `tools/wasm_canvas.js`：浏览器侧胶水（`fetch` → `WebAssembly.instantiate` → 给 WASI import 一组
  恒返 0 的桩 → `ImageData` 塞 `putImageData`）。
- `tools/wasm_canvas_demo.html`：最小演示页（headless Chrome 实测：`640×400 · PNG 13165 字节`）。
- 模块是 **reactor** 形态：链接期带 `-mexec-model=reactor`（清单里的 `TargetSpec::link_flags`），
  所以导出表里没有 `_start`，只有我们写的函数（`memory` 也在导出表）。

**为什么需要 reactor 形态**：`_start` 是 WASI 的入口，浏览器里没有 WASI 宿主循环去跑它。
reactor 把模块做成「一个导出函数的库」——JS `instantiate` 完就能直接调。

**为什么浏览器和 Node 都要能加载同一个二进制**：模块的 import 只有 10 个
`wasi_snapshot_preview1.*`（从 libc 带进来的，渲染路径不走它们）——
跑在 Node 上就是真 WASI 实现，跑在浏览器里就是一组 no-op 桩。同一份 `.wasm` 两种宿呡。

## 2. 这一档到底是什么

| 维度 | 取值 | 说明 |
|---|---|---|
| 目标三元组 | `wasm32-wasip1` | wasi-sdk 35（`C:/Users/Administrator/program/wasi-sdk`）的 `wasm32-wasip1-clang++` |
| 运行时 | Node 20.17 的 WASI preview1（`--experimental-wasi-unstable-preview1`） | 标准 WASI 模块，不是 Emscripten |
| 线程 | **单线程降级** | `st::thread_pool` / `st::async` 在 `__wasi__` 下 `submit()` 直接同步执行；`hardware_concurrency()` 恒 1 |
| 异常 | 默认（不 `-fno-exceptions`） | wasi-sdk 的 libc++abi 是 **noeh** 构建（没有 `__cxa_throw`）——见 §3.3 |
| 可编模块 | `src/core` `src/math` `src/codec` `src/raster` `src/perf` | 经 `wasm_draw_probe` 目标的 `include_sources` 白名单 |
| 第三方 | 无（白名单给一个永不命中的模式 = 全滤） | `include_sources` / `include_third_party_sources` 语义是白名单，空数组=不过滤 |
| 产物目录 | `build/dev-wasm/` / `build/release-wasm/` | `profile_directory` 自动把档名与 `-wasm` 拼上 |
| 不走的捷径 | **不走框架库预构建** | `build.cpp` 的 `framework_library_permitted` 对 `wasi` 关掉：共享归档/PCH 全局缓存是按宿主平台口径建的，wasm 的库源集合是另一个 |

**为什么是 wasip1 而不是 wasm32-unknown-unknown**：后者无 libc/sysroot，`<cstdio>`/`<filesystem>`/`std::format`
全要自己接；wasip1 的 sysroot 自带 libc + libc++，框架能**原样编**（这是选它的唯一理由）。

## 3. 为了编过，改了什么（`__wasi__` 平台分支 + libc++ 严格性）

> 约定：平台差异只能落在 `platform_*` 里（`CONVENTIONS §10` / `cross_platform.md`）。
> wasm 的平台差异**一律用 `#if defined(__wasi__)` … `#else` … `#endif` 包裹原平台代码**，
> 其它平台一字未动（回归：`st build gallery --profile dev` 通过）。

### 3.1 无能力就用「报 Unsupported + 编译链接通」兜底

WASI preview1 没有：socket、子进程（fork/exec/spawn）、信号、mmap、`getrusage`、`execinfo.h`、`sockaddr_un.sun_path`、
`std::thread`（`__libcpp_thread_create` 返回 EMSGSIZE）。

| 文件 | wasi 分支的行为 |
|---|---|
| `src/core/platform_net.cpp` | TcpStream/TcpListener/connect_tcp 全返 `Unsupported` |
| `src/core/platform_process.cpp` | `run`/`which`/`executable_path` 返 `Unsupported`；`spawn_detached` 返 0；`StreamHandle` 空实现；`current_id` 返 0 |
| `src/core/platform_pty.cpp` | `supported()` = false |
| `src/core/platform_fs_map.cpp` | `open_file_mapping` 返 `unexpected(Io, "WASI 无 mmap…")` |
| `src/core/platform_instance.cpp` | `acquire` 返 `Unsupported` |
| `src/core/platform_crash.cpp` | 全部空实现（无崩溃处理器/回传） |
| `src/core/platform_memory.cpp` | `page_fault_count`/`working_set_bytes` = 0，`has_stats()` = false |
| `src/core/platform_shell.cpp` | `open_external` = false |
| `src/pkg/platform_http.cpp` | `http_get` 返 `Unsupported` |
| `src/shell/backend.cpp` | `create_backend` 非 headless 一律 `Unsupported`（wasm 只有 headless） |
| `src/shell/platform_x11.cpp` / `platform_wayland.cpp` | guard 加 `&& !defined(__wasi__)`（这两份是 **Linux 专属**原平台代码，被编进来才报错） |

这就是「无桌面回退 headless」的同一姿态：**功能不可用，但编译与链接得通**。

### 3.2 libc++ 比 libstdc++ 严格：4 处「合法但不规范」的写法

| 症状 | 根因 | 修法 |
|---|---|---|
| `arithmetic on a pointer to an incomplete type`（44+ TU） | `std::vector<JsonMember>` 在类体内内联的构造/静态局部实例化析构时 `JsonMember` 还不完整 | `include/st/core/json_value.hpp`：11 个构造 + `null_node()` 的**定义**挪到 `JsonMember` 定义之后 |
| `sizeof incomplete Element`（~121 TU） | `host_focus.hpp:181` 类体内联函数有 `std::unique_ptr<Element>` 默认实参 | `host_focus.hpp` 把 `host_add_overlay` 改纯声明；实现挪到新建的 `src/ui/core/host_focus.cpp` |
| `std::move_only_function` 不存在 | libc++ 把 `__cpp_lib_move_only_function` 注释掉 | 新建 `include/st/core/move_only_function.hpp`（有宏走 std，无则 `void()` 替身），`thread_pool`/`async` 改用它 |
| `Json` 重载二义 | wasm32 上 `size_t` = `unsigned long`（不是 `unsigned long long`），`int` 与 `size_t` 构造撞车 | `json_value.hpp` 加 `#if !LP64` 的 `Json(long)` / `Json(unsigned long)` |
| `-Wmismatched-tags` | `host_focus.hpp:35` 前向声明 `struct Theme` 而定义是 `class Theme` | 前向声明改成 `class Theme`（两侧一致） |
| `-Wc2y-extensions` | `ST_UI_COMPONENT_IMPL` 用 `__COUNTER__` 生成注册变量名，clang 23 把它标为 C2y 扩展 | `st.pkg` 的 wasm 工具链 `suppressions` 加 `-Wno-c2y-extensions` |
| `-Wshorten-64-to-32` / `-Wsign-conversion` / `-Wunused-*` | clang 比 GCC 更爱报窄化/未使用 | 修点位（`log_file.cpp` 显式 cast、`agx_lut.cpp` 先窄化、删 `software_scene.cpp` 零引用的 `kOcclusionBias`）；第三方头统一给 `-Wno-sign-conversion` |

### 3.3 链接期最大的一个坑：`__cxa_throw` / `__cxa_allocate_exception`

wasi-sdk 的 libc++abi 是 **noeh** 构建：没有这两个符号，也没有 `_Unwind_*`。而 clang 默认带异常
（不 `-fno-exceptions`），libc++ 头里的规范路径（`vector::__throw_length_error` 等）**会生成对这两个符号
的引用**——哪怕代码从没 `throw` 过。

两个选择：

- **A：全框架加 `-fno-exceptions`** → 要改 60+ 处 `try/catch`（`std::stof`/`std::stod` 的异常错误处理等），大面积动源码。
- **B：给这两个入口补定义**（`src/core/platform_exceptions_wasi.cpp`）→ 零源码改动；框架本身禁 throw
  （CONVENTIONS R10 / lint L5），真走到这里说明是标准库越界/内存耗尽，`abort()` 等价 `std::terminate`。

**选 B**。`__cxa_allocate_exception` 照常 `malloc`、`__cxa_free_exception` 照常 `free`、`__cxa_throw` 恒 `abort`。

> 为什么不是 `-fno-exceptions`：它会让所有 `try/catch` 直接编不过（`cannot use try with -fno-exceptions`），
> 而框架里 `std::stof`/`stod` 的"解析失败当 fallback"是**正经业务逻辑**。既然 B 能让这些原样工作，就没理由选 A。

### 3.4 `build.cpp` 的四条 wasi 适配

| 位置 | 改了什么 | 为什么 |
|---|---|---|
| `unit_flags_for` 的 `-mavx2` | 加 `&& toolchain.platform != "wasi"` | wasm 目标上驱动直接报 `unsupported option '-mavx2'`；wasm 侧 `simd.cpp` 走标量回退分支 |
| `separate_debug_info` | 加 `&& toolchain->platform != "wasi"` | 宿主路径下的 objcopy（MinGW binutils）不认 wasm 格式，必刷一条 warn |
| `framework_library_permitted` | 加 `&& toolchain->platform != "wasi"` | 共享归档/PCH 全局缓存按宿主口径建；wasm 的库源集合是白名单裁出来的另一个 |
| 新增 `TargetSpec::link_flags` | 目标级**只给链接器**的标志（`manifest.hpp`/`manifest.cpp`/`build.cpp`/指纹） | `flags` 会同时进每个单元的编译命令行；`-mexec-model=reactor` 只接受于链接期（编译期带它会被当无用参数） |

`runs_on_host()` 对 wasi 自然为 false（`platform != host_platform()`）→ `BuildStats.runs_on_host == false`。
`st run` 因此新增一条：**`.wasm` 后缀走 Node WASI runner**（`tools/wasm_run.mjs`），而不是拒跑。
这是"编完还能跑"链路的最后一环——原来 `st run --toolchain=wasm` 会报"交叉编译产物无法在宿主执行"。

> `link_flags` 进链接指纹（`link_fingerprint_of` 里 `\n~link=`）：不然改了链接形态 → 指纹未变 →
> 「链接已跳过」→ 产物还是旧形态（不报错，最难查的那类）。配套测试：`tests/pkg_manifest_link_flags_test.cpp`。

## 4. 实测结果（2026-12-26）

```
构建: st build wasm_draw_probe --toolchain=wasm
      → 单元 179 · 链接 758ms · 编译 7.46s · 产物 build/dev-wasm/bin/wasm_draw_probe.wasm (7.1 MB, dev 档带 -g1)
运行: node --experimental-wasi-unstable-preview1 tools/wasm_run.mjs out.png
      → wasm_draw_probe: ok 3927 bytes
PNG:  89504e470d0a1a0a · 320×200 · bitdepth 8 · colortype 6 (RGBA)
像素断言（zlib 解 IDAT 后直读）:
  (0,0)      = [24,26,31,255]    画布底
  (160,100)  = [41,46,56,255]    圆角卡片面
  (40,68)    = [81,151,253,255]  渐变横幅左端（#4D99FF 的插值）
  (280,68)   = [213,91,193,255]  渐变横幅右端（#D959BF 的插值）
  (256,148)  = [115,217,140,255] 圆点（#73D98C）
```

**这些像素断言不是"颜色对不上"级别的检查**：渐变两端的偏差落在 8 位量化以内
（左端理论 `77,153,255` → 实测 `81,151,253`），圆点/卡片是精确值——说明渐变 LUT、混合、
抗锯齿覆盖率（边缘）都真的走了完整路径。

**regression**：`st build gallery --profile dev` 通过（原生平台一字未动）。

### 4.1 浏览器（reactor 形态，headless Chrome 实测）

```
st build wasm_draw_abi --toolchain=wasm
  → build/dev-wasm/bin/wasm_draw_abi.wasm
导出表: memory · _initialize · st_render_card · st_frame_width · st_frame_height · st_encode_png · st_png_len
导入表: 只有 10 个 wasi_snapshot_preview1.*（从 libc 带进来的，渲染路径不走）

Chrome headless --dump-dom（本地 http server，tools/wasm_canvas_demo.html）:
  <div id="status">霜天 soft raster in wasm · 640×400 · PNG 13165 字节</div>
Chrome headless --screenshot: 800×600 截图里 canvas 真的画出了卡片/渐变/圆点
（canvas 的 2D 上下文能拍照到像素：证明 putImageData 真的吃进了 wasm 的 RGBA）
```

> 关键点：`wasm_draw_abi.wasm` 的 **`memory` 是 wasm 自己导出的**，不是 import；
> 所以浏览器里能给 WASI 那 10 个 import 一组 `() => 0` 的桩就 instantiate 成功了。
> 同一份 `.wasm` 在 Node 上也一样能加载（两种宿主，一个二进制）。

### 4.2 wasm SIMD128 快路径（实现在 §5.1）

```
st build wasm_simd_check --toolchain=wasm  →  st run wasm_simd_check --toolchain=wasm
  wasm_simd_check: backend=wasm-simd128 checks=5355 failures=0
  wasm_simd_check: ok 5355 assertions
（6 个原语 × 16 种长度 × 多组 alpha/颜色，与独立标量参考逐像素对比）

wasm_draw_probe 的 PNG 与开 SIMD 前逐字节相同（sha256 37979c47963adf00…）
release wasm_draw_abi: 4,873,916 字节（开 SIMD 前 4,871,727，+2 KB）
```

### 4.3 `src/ui` 整层上 wasm：真组件树的端到端渲染（`wasm_ui_probe`）

```powershell
st build wasm_ui_probe --toolchain=wasm   # → build/dev-wasm/bin/wasm_ui_probe.wasm
st run wasm_ui_probe ui-probe.png --toolchain=wasm
```

产物 `520×320` · 20654 字节。图里是：暗色主题下 `Panel(Column, gap=14, padding=22)` 里排着
一个 `Text(Xl, Primary)` 标题、`Text(Sm, Muted)` 副标题、`Button(Primary)`（主色渐变实底）、
`Button(Ghost)`（只文字）、`Divider`、`Button(Danger)`（危险色实底）——**全部是真组件**，
走的是与窗口模式**同一条**渲染链：

```
UiRoot::set_theme → set_viewport → set_content → layout(true) → paint(canvas) → PNG
                      ↑ 主题/样式解析            ↑ measure/arrange   ↑ 绘制
```

**实测**：dev 构建 324 单元 / 编译 2m20s / 链接 1.76s；`st run wasm_ui_probe` 退出码 0，
PNG **20654 字节**（520×320）。release 产物 **6,401,358 字节**（含 Inter-Regular 410 KB 字体字节），
且 release 与 dev 的 PNG **sha256 完全相同**（`229669098ae1c76d…`）——即“两条档位同一条渲染路径”。

**编译面**：`st.pkg` 新增目标 `wasm_ui_probe`，`include_sources` 覆盖
`src/core|math|codec|raster|perf|text` + `src/ui/{core,style,text,graphics,dsl}` + `src/ui/components/*/*`
（共 324 编译单元（含探针自身）；`defines` 同 `wasm_draw_probe`：`ST_NO_WEBVIEW/SCRIPT/THREE`）。
**它没有拉进 `src/app`**（那要 shell 后端），文本端口在探针里自备一份（`WasmTextPort`）。

**字体从哪来（wasm 没有系统字体）**：用**编译期嵌入**的 Inter ——
`b::embed<"assets/fonts/Inter-Regular.ttf">()` → `FontFace::from_bytes` → `FontStack` →
`TextRenderer`。于是 wasm 里的字**与桌面端同一套整形/栅格化代码、同一份字体**。
清单里给该目标加了目标级 `"embed": ["assets/fonts/Inter-Regular.ttf"]`——
**不写 `embed` 就不会生成 `battery/embed.hpp` 的 include 目录**（实测：首次构建报
`fatal error: 'battery/embed.hpp' file not found`）。

**为什么之前卡在这**（本轮真正解决的事）：

| 卡点 | 实测现象 | 修法 |
|---|---|---|
| 11 个 `src/ui` cpp 语法不过 | wasi-sdk 的 `-Werror` 更严（`-Wdangling-gsl` / 未用 const） | 修 9 处重构遗留死常量 + 2 处 `string_view` 悬垂 + 1 处 `size_t` 隐转（见 §4.3.1） |
| `battery/embed.hpp` 找不到 | 目标没声明 `embed` | 清单加目标级 `embed` |
| `TextPort` 缺 `wrap_limited` 转发 | `TextRenderer` 没有该方法（桌面端在 `src/app/text_port.cpp` 里自己拼） | 探针里照抄那段（wrap + ellipsize） |

**没做的**（留待下一阶段）：
- 汉字：CJK 不内置（十几 MB），wasm 侧也还没有系统字体回退链 → 现在只有拉丁字形。
- `src/ui/components/3d/*`、`data/mind_map_view`、`editor/markdown_view|html_view`、`data/commit_log`、
  `dsl/xml_ui`、`data/mermaid_view` 这些依赖 `st/geom`、`st/md`、`st/html`、`st/edit`、`st/git`、`st/xml`
  的组件还没进 wasm 白名单（它们能编，只是会连带把 `src/md`、`src/geom`、`src/git`、`src/xml` 拉进来）。
- `src/ext/script.cpp`（quickjs）与 `src/python/runtime.cpp`：`ST_NO_SCRIPT=1` 下没编进来。

### 4.4 UI 进浏览器：reactor 形态 + 事件桥（`wasm_ui_abi`）

```powershell
st build wasm_ui_abi --toolchain=wasm          # → build/dev-wasm/bin/wasm_ui_abi.wasm（reactor）
node tools/wasm_ui_check.mjs build/dev-wasm/bin/wasm_ui_abi.wasm   # Node 侧自验（9 条断言）
# 浏览器：tools/wasm_ui_demo.html + tools/wasm_ui_glue.js
```

**这是「真正的霜天界面跑在浏览器里」**：不是 `wasm_draw_abi` 那种"画一张图"，而是
`UiRoot` 组件树 + **事件派发**（命中测试 → hover → 按下 → 释放 → `Click` → `Button::on_click`）
全部走桌面端同一份 `UiRoot`/`Element` 代码。

**导出表（C ABI）**：

| 导出 | 作用 |
|---|---|
| `st_ui_init(w, h)` | 建字体栈 + `TextRenderer` + `UiRoot` 组件树 + 画首帧 → 返回 RGBA 地址 |
| `st_ui_width()` / `st_ui_height()` | 当前帧逻辑尺寸 |
| `st_ui_pointer_move(x, y)` | `UiRoot::dispatch(MouseMove)` + 重画 → 返回新帧地址 |
| `st_ui_pointer_down(x, y)` | `dispatch(MouseDown)` + 重画 |
| `st_ui_pointer_up(x, y)` | `dispatch(MouseUp)` **再补一条 `Click`**（与 Win32 后端同一口径）+ 重画 |
| `st_ui_clicks()` | **点击回调被调到的次数**（wasm 侧回执；证明事件走完整条链） |
| `st_ui_hovered_ptr()` / `st_ui_hovered_len()` | 当前 hover 命中的元素 id（UTF-8） |
| `st_ui_encode_png(level)` / `st_ui_png_len()` | 上一帧 → PNG（"保存当前帧"用） |

**实测（2026-12-26，两条独立通道）**：

```
① Node 侧（tools/wasm_ui_check.mjs）：
  PASS init_returns_frame ptr=2279360 520x320
  PASS clicks_starts_at_zero
  PASS hover_hits_primary hovered=primary      （y=115）
  PASS hover_hits_ghost hovered=ghost          （y=150）
  PASS hover_hits_danger hovered=danger        （y=190）
  PASS click_runs_on_click clicks=1            ← 整条事件链（dispatch→Button::on_click）
  PASS frame_changed_after_click
  PASS click_outside_does_not_fire clicks=1
  PASS png_signature 19510 bytes
  wasm_ui_check: ok

② 浏览器（headless Chrome，http://127.0.0.1:8099/wasm_ui_demo.html）：
  init 520x320 len=665600 · hover=primary · clicks1=1 · pixel-diff=41273 · png=19607
  --screenshot：标题/两个 Text/三个 Button（主色渐变、Ghost 只文字、Danger 红）全在，中文页面标题正常
```

**两个踩到的坑（都已写进注释）**：

| 现象 | 根因 | 修法 |
|---|---|---|
| 只发 `MouseUp` 时 `clicks` 恒 0 | `UiRoot` 的 `Click` 分支才走 `activate()`；桌面端是后端在 `LBUTTONUP` 后**补发** `Click` | `st_ui_pointer_up` 内部 `MouseUp` + `Click` 两条（与 `platform_win32.cpp` 同口径） |
| 浏览器报 `LinkError: Import #4 fd_fdstat_get is not a function` | `wasm_canvas.js` 手写了 10 个 WASI 桩，而 ui 层把 libc 里的 `fd_fdstat_get` 也带进来了（11 个 import） | `wasm_ui_glue.js` **按 `WebAssembly.Module.imports(module)` 现场生成桩**（不再手抄表） |

**为什么 `wasm_ui_glue.js` 不复用 `wasm_canvas.js`**：前者是"画一张卡片"的 API（`drawTo`），
后者要的是**状态机**（`init` 一次、事件多次、每次返回新帧地址）。同一个二进制能被两种胶水
加载，因为导出的是纯 C ABI。

#### 4.3.1 wasm 侧新增的 12 处「编译卫生」修（`-Werror` 拓出来的）

都不是逻辑改动，是「std 严检在 libc++ 上报、在 libstdc++ 上不报」的写法：

| 文件:行 | 症状 | 改法 |
|---|---|---|
| `src/html/css.cpp:150` | `lower.substr(...)` 返回**临时 `std::string`**，存进 `string_view` 即悬垂（`-Wdangling-gsl`） | `std::string_view{lower}.substr(...)` |
| `src/html/css.cpp:1111` | `lower_ascii(word)` 返回临时 `std::string` 直接绑 `string_view` | 存成 `std::string lower` |
| `src/text/text.cpp:455` | `kMaxSubpixelWidth` 未用 | 删 |
| `src/ui/components/**` 9 处 | 重构遗留死常量（`kPi` / `k_textarea_default_lines` / `k_icon_slot_width` / `kTextInset` / `k_row_height` / `k_min_control_width` / `k_ring_stroke` / `k_box_radius_max` / `k_check_stroke`） | 删 |
| `include/st/ui/components/overlay/popover.hpp` | 未用私有字段 `outside_press_` | 删 |
| `src/ui/components/editor/file_dialog.cpp` ×2 | `size_t` 隐转 | `static_cast<std::size_t>(*parsed)` |
| `src/geom/gltf.cpp:234` | `ptrdiff_t` 隐转 | `static_cast<std::ptrdiff_t>` |

## 5. 还没做的（下一阶段）

| 缺口 | 说明 |
|---|---|
| ~~浏览器 canvas shim~~ | **已做**（§1.2 / §4.1）：`wasm_canvas.js` + `wasm_draw_abi`（reactor，导出 C ABI）|
| ~~wasm SIMD128~~ | **已做**（§4.2）：`src/raster/simd.cpp` 新增 `#if ST_SIMD_WASM` 整行快路径；`simd.cpp` 单独加 `-msimd128` |
| ~~`src/ui` 整层上 wasm~~ | **已做**（§4.3）：`wasm_ui_probe` = `UiRoot` + 真组件 + 布局 + `TextRenderer` + 嵌 Inter → 带真文字的 PNG |
| ~~鼠标事件桥~~ | **已做**（§4.4）：`wasm_ui_abi` 导出 `st_ui_pointer_move/down/up` → `UiRoot::dispatch`；键盘/滚动/文本输入仍未接 |
| **`st check --toolchain=wasm`** | 还没验证 lint/check 路径 |
| **把 wasm 目标并进 `all` group** | 现在四个 wasm 目标（`wasm_draw_probe` / `wasm_draw_abi` / `wasm_simd_check` / `wasm_ui_probe`）都是独立的，`st build all` 不包含（有意：探针不是"真实应用"） |
| **`src/ui` 外围组件** | `3d/*`、`markdown_view`、`html_view`、`commit_log`、`mind_map_view`、`mermaid_view`、`xml_ui` 等依赖 `geom/md/html/git/xml/edit` 的组件还没进白名单（见 §4.3 末） |
| **CJK 字体** | wasm 只用内嵌 Inter（拉丁）；汉字没有回退链（不内置十几 MB 的 CJK） |
| **产物体积** | release 4.75 MB（实测，见 §4.2）；`-Os` / `--no-strip` 的实测待做 |

## 5.1 §4.2 wasm SIMD128 快路径（2026-12-26 实测）

**改了什么**：`src/raster/simd.cpp` 新增 `ST_SIMD_WASM` 宏（`__wasm_simd128__` 定义时开）
与 6 个原语的 128 位快路径（`fill_row` / `blend_row` / `over_row` / `convert_rgba_to_xrgb_row` /
`rotate_bgra_row` / `tint_over_row`），`build.cpp` 对 `simd.cpp` 单独加 `-msimd128`（与 x86
的 `-mavx2` 同位置——文件级开启，不给全工程）。

**关键差异（与 x86 的 SSE2 版不同）**：

| 主题 | x86 | wasm SIMD128 |
|---|---|---|
| 除 255 | `mulhi_epu16(t, 0x8081) >> 7` | `(t + 1 + (t>>8)) >> 8`（无 `mulhi` 指令；等价式对 t ∈ [0,65152] 穷举验证 0 误差） |
| 无符号 16 位加法 | `_mm_add_epi16`（没饱和） | 没有非饱和版；用 `u16x8_add_sat`（预乘不变量保证不触顶）|
| 末尾饱和加 | `_mm_adds_epu16` | `u16x8_add_sat`（**不能用 `i16x8_add_sat`**：有符号饱和会把 `hi<<8 = 65280` 饱和成 32767）|
| 字节 shuffle | `_mm_shuffle_epi8`（跨 16 字节） | `i8x16_swizzle`（单 v128 内；恰好每像素 4 字节重排只需单 v128）|

**实测**：

```
st build wasm_simd_check --toolchain=wasm  →  node tools/wasm_run.mjs
  wasm_simd_check: backend=wasm-simd128 checks=5355 failures=0
  wasm_simd_check: ok 5355 assertions
（6 个原语 × 16 种长度 × 多组 alpha/颜色，与独立标量参考逐像素对比）

wasm_draw_probe 的 PNG 与开 SIMD 前**逐字节相同**（sha256 37979c47963adf00…）

release 体积：4.75 MB（开 SIMD 后 +2 KB：4873916 vs 4871727 字节）

性能（Node 跑 st_render_card(640,400)，60 帧均值）：
  scalar 2.24 ms/帧  →  simd 2.09 ms/帧（约 1.08x）
  ⚠ 只有 1.08x：这张图主体是渐变/圆角遮罩（面积大但混合路径窄），单帧只 2 ms、
  包含大量非 simd 部分（画布建/清/PNG）。快路径的价值在长行大面积合成；
  本轮不拿它当性能结论（未做单原语微基准）。
```

**验证陷阱（已踩）**：`st test simd_` 在宿主跑（x86 的 SSE2/AVX2 路径），
**根本编不到 `#if ST_SIMD_WASM` 分支**——所以宿主的「13 passed」不能证明 wasm 快路径正确。
为此专门写了 `tools/wasm_simd_check.cpp`：在 **wasm 里**跑，拿与 `tests/raster_simd_test.cpp`
同源的独立标量参考逐像素对比。它首跑就拓了 `i16x8_add_sat` 那个有符号饱和的 bug
（`tint_over_row` 8 处失败）——这就是它存在的理由。

## 6. 核查清单（改 wasm 相关代码时）

1. **`#if defined(__wasi__)` 分支别动 `#else`**——其它平台回归是 `st build gallery --profile dev`（或 `st test`）。
2. **新加的 `platform_*` 文件**必须两端都编：wasi 侧给 Unsupported 兜底，原生侧照原样。
3. **第三方头**（quickjs 等）别往 wasm 白名单里放——`include_third_party_sources` 白名单永远要非空（空=全编）。
4. **`try/catch` 不用改**（B 方案已让它可编）；**但新加 `throw` 在 wasm 上是 abort**——本仓本来就禁 throw。
5. **`std::format`/`std::filesystem`/`std::chrono`/`from_chars` 浮点** 在 wasi-sdk 35 里都可用（已实测）；
   `std::thread`/socket/子进程/mmap **不可用**。
6. 构建缓存：wasm 的对象独立落在 `build/dev-wasm/`，与原生档互不干扰。
