# 霜天（Shuangtian）— 歌白内置的通用 C++ 应用框架

> 霜天曉角：清冽、开阔、万物自明。
>
> **C++23 · 自研实现为体（仅四个外部依赖：一必需三可选）· 全自绘 · 软硬件渲染兼容 · 支持无头模式 · TCP 控制通道**

霜天是歌白的**原生躯体**：不依赖系统控件、不依赖桌面环境，把"窗口 + 组件 + 绘制 + 字体 + 文本 + 输入 + 远控"这一整套从零做起，并对外提供一条 TCP 控制通道，让智能体可以像操作浏览器一样操作原生应用。

它的**主体是界面**（自绘窗口 / 组件 / 文本 / 输入），但**核心不是界面**：文件系统、错误模型、字符串、时间、JSON、PNG 编解码、TCP、XML、LSP 协议这些与界面无关的基础设施也在这里，并且**可以在完全没有任何界面的程序里单独使用**。`st_core` 库目标就装这部分（9 个模块 / 6,408 行头 / 425 处公开 API），详见 **[`docs/AS_LIBRARY.md`](docs/AS_LIBRARY.md)**。

外部依赖四个（一个必需、三个可选），全部内联在 `third_party/`（版本/来源/许可/SHA-256 全程台账，`sha256sum -c` 可校验，见 `third_party/SOURCES.md`）：

| 依赖 | 用途 | 性质 |
|---|---|---|
| [nlohmann/json](https://github.com/nlohmann/json) 3.12.0 | JSON 解析/序列化（清单、锁文件、控制通道协议） | 必需（单头） |
| [quickjs-ng](https://github.com/quickjs-ng/quickjs) 0.17.0 | 应用内脚本层：**用 JS 写组件控制逻辑**，AI 经控制通道 `script` 读写界面（可选能力，**默认关闭**） | 可选 |
| [batterycenter/embed](https://github.com/batterycenter/embed) 1.2.19 | 编译期资源嵌入（`b::embed<"x.png">()`）；**生成期由 stpm 原生实现**，不引入 CMake | 可选 |
| [SQLite](https://sqlite.org/) 3.50.2 | 嵌入式数据库（`st::ext::Database`）——**amalgamation 源码内置**（上游官方推荐的用法），跨三平台同版本、零安装 | 可选（源码内置） |

渲染、字体（TTF/OTF/CID 解析与整形）、文本布局、Markdown、组件库、包管理器与构建驱动**全部自研**——
引入的只是四块"不值得自己写"的基础设施。详见 `CONVENTIONS.md` §3.8 与 `third_party/SOURCES.md`。

## 它解决什么问题

| 场景 | 霜天给的答案 |
|---|---|
| **Linux 服务器没有桌面，怎么开发原生界面？** | `--st-headless` 离屏渲染（GPU 走 D3D11/WARP，不可用则软件光栅器），像素结果与有窗口时逐像素一致；截图经控制通道取回 |
| **智能体怎么"看见"并"操作"原生界面？** | TCP 控制通道（`st-control/1`）：组件树/选择器查询、属性读写、动作触发、鼠标键盘注入、视觉树、条件等待、运行指标 |
| **一块代码要在 Windows/Linux/macOS 外观一致** | 全自绘：没有系统控件，所有像素由自己的光栅器产生；平台差异只集中在窗口后端（运行时 `dlopen` 探测，缺失自动回退 headless） |
| **没有 GPU / 驱动不全** | 软件光栅器（扫描线覆盖率抗锯齿 + SIMD 快路径）完整可用、且是**语义真相源**；GPU（D3D11）是首选路径，不可用时自动回退，不阻断任何功能 |
| **HiDPI 屏上字发虚、发丝线糊** | 逻辑像素 / 物理像素分离：`Canvas` 绘制 API 收逻辑坐标，内部按 `device_scale` 在**物理分辨率**上光栅化（字形亦按物理尺寸重栅格化）；运行时 `app.set_scale` 即时切换 |
| **想让界面逻辑少写 C++** | 内置脚本层（QuickJS，默认关闭）：`$('#status').set({text:'…'})`、`on('#save','click',…)`、`every(1000,…)`——读写与协议 `get`/`set`/`invoke` **同一份实现**；跨语言边界用「快照批量 + 变更集提交」，跨界次数与改了多少属性无关 |
| **要真的弹出窗口** | Windows 上开箱即用（直接双击 exe）：Win32 窗口后端已实现——DPI 感知、鼠标/键盘/滚轮、剪贴板、**窗口缩放逐帧真重绘**（拖动中一直 1:1 锐利，不是“先拉伸、松手才重建”；实测拖动中画面与同尺寸正确渲染**逐像素相同**，见 `DESIGN.md` §4.6.1）；**窗框一律自绘**（`ui::WindowFrame`：标题栏 + 内容槽 + 八向缩放边缘，不用系统标题栏——三平台因此长得一模一样，见 `CONVENTIONS.md` §10 第 7 条）；**Linux 侧 `x11` 与 `wayland` 双后端已落地**（2026-10-15）：`--st-backend=x11` / `--st-backend=wayland` 起真窗口，窗口控制（最小化/最大化/关闭/拖动/八向缩放）齐备、鼠标键盘滚轮悬停可用、DPI 跟随系统（X11 读 `Xft.dpi`、Wayland 取 `wl_output.scale`——实测 GNOME 2× 下 `device_scale=2.0`）；两后端**都零编译期依赖**（运行时 `dlopen`，没装 `-dev` 包的机器照样能编、能跑、能无头） |
| **要在别处写一个霜天应用** | 独立工程：清单写 `"framework": {"path": "…"}` 即可（源/头/标志/嵌入/交叉编译工具链自动并入，无需安装、无需 CMake）；`st init` 生成工程骨架，首个工程冷构建 ≈30s、**第二个 ≈4s**（共享对象缓存）。详见 `docs/independent_project.md` |
| **要在 Linux 上产出 Windows 程序** | 交叉编译：清单声明工具链，`st build gallery --toolchain=mingw` → `build/dev-mingw/bin/gallery.exe`（实测 PE32+，仅依赖 Windows 自带 DLL） |
| **要保证代码在三个平台都对** | `CONVENTIONS` §10 跨平台强制约束（平台差异只能进 `platform_*`；路径统一 UTF-8 经 `st::fs`；`argv` 经 `ST_MAIN` 正规化；系统库按目标平台解析） |
| **要把资源文件编进程序** | 编译期嵌入：清单里写 `"embed": ["assets/*"]`，代码里 `b::embed<"assets/logo.png">()`——路径写错**编译期**就报错，开发期文件变了还能热重载 |
| **要写代码编辑器（高亮/行号/编辑）** | 内置 30 种主流语言的语法高亮（规则驱动、**可自定义语言**：注册一份规则即可，与内置语言同一台扫描器）；`ui::CodeEditor` 提供编辑/选择/撤销/缩进/注释切换/只读查看器与完整控制通道属性面 |
| **要写大模型应用（流式 Markdown）** | `st::md`（解析 + 流式增量 + 零依赖代码高亮）+ `ui::MarkdownView` 组件：`append_chunk` 边生成边渲染，前缀稳定不跳变 |
| **要把数据存下来（本地库/索引/缓存）** | `st::ext::Database`：**SQLite 源码内置**（amalgamation 随仓库分发，3.50.2，跨三平台同版本、零安装、无 ABI 版本问题），封装成 `Result` 风格的 C++23 面（预处理语句、事务与嵌套（SAVEPOINT）、五种值类型与 BLOB）；编译期开关集中在 `third_party/sqlite/st_sqlite3_config.h`（上游文件一字未改）。见 `docs/sqlite_integration.md` |
| **不想引入第三方依赖（含包管理）** | 本体零依赖；`stpm`（`st` CLI）自管构建与**第三方源码依赖**（语义版本回溯求解 + SHA-256 校验 + 缓存 + vendor 固化 + 直接驱动编译器，不经 CMake/Make） |
| **编译太慢** | 预编译头 + **轻量调试信息**（迭代档 `-g1`：重单元 -25%~-33%、对象 -73%）+ 头依赖增量（GCC `-MMD` / MSVC `/sourceDependencies`）+ 并行编译（**并发按内存与 CPU 配额两个上界推导**）+ 共享对象缓存：全量数十秒、改一文件秒级、无改动亚秒级 |
| **软件渲染会不会很慢？** | 覆盖率以**运行段**逐行交付（非逐像素数组）+ 逐项 SIMD + 阴影遮罩缓存：画廊全量重绘 1280×800 **≈12 ms**（原 63.2 ms）。性能手法的收益与代价（含一次失败的 SIMD 尝试）全部记在 `DESIGN.md` §4.2.3；`ST_PAINT_PROFILE=1` 可看逐原语分解（§4.2.8）。**2026-10 性能轮**又把两处最重的绘制换成「等价但更省」的实现（两层投影合一成缓存贴图、圆角边框改环形填充）：帧门禁场景 **24.9 → 14.7 ms**（40 → 68 FPS），见 `DESIGN.md` §4.2.9.1 与 `docs/PAINT_DIAGNOSIS.md` |
| **界面好不好看、会不会越改越糊？** | 设计令牌带**可断言契约**：正文/辅助小字/语义色/按钮面/焦点环的对比度下限、文字三级的单调层次、阴影三档的两层结构与单调性、尺度阶梯——全部写成测试（`tests/ui_theme_test.cpp`）。改调色板越线立刻红灯，而不是等有人肉眼发现（§4.2.4） |
| **组件齐不齐、能不能一眼核验？** | 组件画廊（`apps/gallery`）分 **5 页**：概览 / 组件（选择控件·滑块·标签页·下拉·徽标·**窗框**·**81 个图标全集**·文字样式）/ 数据（表格·列表·键值）/ 控制通道（可被远程驱动的靶区）/ 关于（真实 Markdown 渲染）。图标全集把**图形与名字并排**——“图标转了个方向”这类错误在单个图标上看不出来，并排才看得出来 |

## 目录与分层

```
shuangtian/
├── CONVENTIONS.md   # 编码契约：全现代 C++23 + 禁用易错特性（编译器强制 + st lint 扫描）
├── DESIGN.md        # 权威设计（分层、接口、协议、DPI、包管理、里程碑）
├── README.md        # 本文件
├── st.pkg           # 工程清单（由 stpm 读取；目标：gallery / gbcode / louyue / caiyun / st 自身）
├── bootstrap.sh     # 自举（Linux/macOS）：用编译器直接编出 st（唯一非 st 构建入口，8 路并行）
├── bootstrap.ps1    # 自举（Windows）：同上，g++（MinGW-w64）优先、MSVC 回退（vswhere + vcvars64）
├── include/st/{core,math,codec,raster,text,md,ui,shell,gpu,control,app,pkg,ext}/
├── third_party/        # 第三方源码内联（nlohmann/json + quickjs-ng + battery/embed + sqlite，见 third_party/SOURCES.md 与 CHECKSUMS.sha256）
├── src/<层>/…       # 实现（与头同名；platform_*.cpp 为系统 API 单点封装）
├── apps/gallery/    # 示例一：组件集 / 设计系统巡检（含「声明式」页）
├── apps/gbcode/ # 示例二：代码编辑器（声明式组装；**已转正式使用**：无演示壳，工作区来自磁盘）
├── apps/louyue/ # 示例三：图像编辑器（自绘画布 + 图层/混合模式/撤销栈）
├── apps/caiyun/ # 示例四：AI 视频导演（导演脚本 → 1080p 成片：程序化场景 + 配乐 + 旁白 + ffmpeg 封装）
├── tests/               # 自研测试框架（ST_TEST/ST_CHECK…），st test 运行
└── tools/               # stpm 源码 + 联调脚本（Python）
```

依赖方向单向：`core ← math/codec ← raster ← text ← md ← ui ← app`；`shell` 提供窗口后端，`control` 提供远控，`pkg` 提供工具链。

## 快速开始（Linux 服务器，无桌面）

```bash
cd shuangtian

# ① 自举工具链（唯一一次手动编译；之后一切走 st）
./bootstrap.sh

# ② 构建示例（首次全量；增量通常秒级）
./build/bin/st build gallery --profile dev

# ③ 无头启动（自动分配控制端口并写控制文件）
./build/dev/bin/gallery --st-headless --st-control-port 0 --st-control-file /tmp/st-ctl.json &

# ④ 用控制通道看与操作（tools/st_probe.py 是最小示例客户端）
python3 tools/st_probe.py            # 或以控制文件为参数
python3 tools/st_visual_check.py     # 完整视觉验证：dev + san 两档、DPI/主题切换、截图落盘

# ⑤ 测试与禁令扫描
./build/bin/st test                  # 全部单元测试
./build/bin/st test --san            # ASan + UBSan 档
./build/bin/st lint                  # 禁用特性静态扫描（CONVENTIONS §8）

# ⑥ 示例 e2e（控制通道驱动、带断言；清单与跑法见 docs/APPS_E2E.md）
python3 tools/gbcode_e2e.py          # gbcode 主全量走查（29 组）
python3 tools/st_visual_check.py     # gallery + gbcode 视觉与稳定性双档
```

### 有桌面会话时：起真窗口（2026-10-15 起可用）

```bash
# X11（含 XWayland；有 DISPLAY 即可）
./build/dev/bin/gallery --st-backend=x11 --st-control-port 0 --st-control-file /tmp/st-ctl.json

# Wayland（GNOME/KDE 原生会话；有 WAYLAND_DISPLAY 即可）
./build/dev/bin/gallery --st-backend=wayland --st-control-port 0 --st-control-file /tmp/st-ctl.json
```

两个后端都**零编译期依赖**（运行时 `dlopen` libX11 / libwayland-client）——
服务器上没装 `libx11-dev`/`libwayland-dev` 也能编、能跑；探测不到就如实报
`Unsupported` 并（自动选择时）回退 headless，而不是链接期失败。

参数两种写法等价（`--st-backend=x11` 与 `--st-backend x11`；GNU 长选项惯例，2026-11-29 起都接）。
要一个**严格按 `--st-width/--st-height` 的窗口**（不铺满工作区）：加 `--st-fill-work-area off`。

真窗口验证（可自起一个无 WM 的私有 X 显示，坐标确定、不干扰桌面）：

```bash
python3 tools/x11_win_check.py --spawn-xwayland   # 去装饰/客户区==画布/像素逐像素一致/窗口控制
python3 tools/wayland_win_check.py                # 后端身份/缩放/送帧推进/截图落盘
```

在歌白智能体里，这一切由 **`shuangtian` 子代理**封装为工具：`shuangtian_run`（构建/测试/lint/启动/停止）、`shuangtian_tree/find/get/set/invoke`、`shuangtian_click/type/key`、`shuangtian_capture`（截图直接可见）、`shuangtian_visual/wait/metrics/call`。

## 快速开始（Windows）

```powershell
cd shuangtian

# ① 自举工具链（g++ 优先、MSVC 回退；本机实测 ~27s）
pwsh -NoProfile -File .\bootstrap.ps1

# ② 构建示例（首次全量 ~31s；之后增量秒级、无改动毫秒级）
.\build\bin\st.exe build gallery --profile dev

# ③ 无头启动 + 用控制通道看与操作
.\build\dev\bin\gallery.exe --st-headless --st-control-port 0 --st-control-file $env:TEMP\st-ctl.json

# ④ 测试与禁令扫描
.\build\bin\st.exe test
.\build\bin\st.exe lint

# ⑤ 外挂性能基准（可选：强制全量重绘 N 帧，打印阶段耗时）
$env:ST_PAINT_PROFILE=1; .\build\dev\bin\gallery.exe --st-headless --bench 60
```

Windows 上的工具链口径（详见 `CONVENTIONS.md` §10.1）：**默认 g++（MinGW-w64）**——同一套 GCC
口径横跨三平台，跟进最新 C++ 标准不受 VS 版本牵制；g++ 缺席或主版本 < 13 时自动回退 MSVC
（无 MSVC 才到这一步）；GCC 风格标志由 `stpm` 统一翻译（MSVC 无等价物的会列出丢弃清单）；
Windows 目标的 GCC 链接默认静态 libgcc/libstdc++（产物双击即跑，不依赖 PATH 上的 dll）。

## 三维渲染：两条腿走路

架构原则（**软件保底、系统高阶锦上添花**）：

| 腿 | 角色 | 平台 | 现状 |
|---|---|---|---|
| **软件光栅器**（自带，含 z-buffer 与逐像素光照） | **保证跨平台可用** · 确定性 · 零依赖 | 所有平台（含无头/CI） | ✅ 已实现 |
| **系统高阶 API** | 锦上添花：有就用、更快 | Windows：D3D11 | ⏳ 2D 已用；**3D 的实现按测量触发**（`DESIGN.md` §8.4.2 给了阈值） |

入口是**平台中立**的 `raster::Scene3D`（`include/st/raster/scene3d.hpp`），
调用方（`ui::SceneView`）不感知用的是哪条腿。

**为什么不统一到某一个图形 API**：统一到 OpenGL 曾是个选项，但它两头都不占——
在自己的主场（Windows）输给 D3D11，在别的平台又不存在（GL 实现是 Windows 专用，
macOS 上 GL 已废弃）。它既不是"保证腿"也不是"加分腿"，因此**已移除**。
三维的保证腿是**软件实现**：非 Windows 上三维不会消失，只是慢一些。

资源去处口径不变：**代码进仓库，二进制与大源码库走资源管理**
（`third_party/` 的 quickjs / nlohmann 内置；模型权重走主仓库 `../../resources/`）。

## 控制通道速览（`st-control/1`）

帧 = `uint32` 大端长度 + UTF-8 JSON；请求 `{id, method, params}`，响应 `{id, ok, result|error}`，事件 `{event, seq, data}`。

```bash
# 组件树 / 选择器查询 / 读属性
{"method":"tree","params":{"depth":3}}
{"method":"find","params":{"selector":"Button[text~=保存]"}}
{"method":"get","params":{"id":"tool-bold"}}

# 操作（id 兼容 `#id` 写法；焦点经 UiRoot 路由，输入类事件按焦点派发）
{"method":"invoke","params":{"id":"#tool-bold","action":"click"}}
{"method":"set","params":{"id":"editor","props":{"text":"新内容"}}}
{"method":"input.mouse","params":{"kind":"click","x":420,"y":720}}
{"method":"input.text","params":{"text":"霜天","id":"editor"}}
{"method":"input.key","params":{"key":"Tab","ctrl":true}}

# 观察
{"method":"capture","params":{"encode":"file","path":"/tmp/a.png"}}   # 物理像素 PNG
{"method":"visual","params":{}}                                       # 绘制层+命中区
{"method":"wait","params":{"for":"text","text":"完成","timeout_ms":3000}}
{"method":"metrics","params":{}}                                      # 后端/无头/DPI/帧耗时
```

**坐标语义**：协议内一切坐标都是**逻辑像素**（与截图所见一致）；物理像素 = 逻辑 × `metrics.device_scale`。

## 编译效率（实测）

规模：**83 个翻译单元**（库 81 + 应用目标 2），4 核配额容器（宿主 10 核）。

| 场景 | 命令 | 耗时 |
|---|---|---|
| 全量（dev，PCH + 按配额 4 路并行 + lld） | `st build gallery --profile dev` | **≈ 75 s**（编译 67 s + 链接 0.1 s） |
| 全量（quick，`-O0 -g1`，最快迭代） | `st build gallery --profile quick` | **≈ 53 s** |
| 冷全量（禁共享缓存：清 `build/` + `ST_NO_CACHE=1`） | `st build gallery --profile dev` | **≈ 75 s**（八十一单元全部重编） |
| 改 1 个 `.cpp` | 同上 | **≈ 2.9 s**（只重编该单元 + 重链） |
| 改 1 个公共头（`element.hpp`，32 单元受影响） | 同上 | **≈ 38 s** |
| 无改动 | 同上 | **≈ 0.6 s**（跳编译与链接） |

五项机制（详见 `DESIGN.md` §7.5.1）：预编译头（**仅标准库**——把项目头也塞进去反而更慢，实测 3.5s→5.0s）、
**轻量调试信息**（迭代档 `-g1` 而非 `-g`，重单元编译 -25%~-33%、对象 -73%）、`-MMD` 头依赖增量、
并行编译（**并发按内存与 CPU 配额两个上界推导**——4 核配额容器里按硬件 10 路跑反而慢 12%）、lld 链接。

## 应用

**九个应用、九个职责面**（`apps/` 下每个都是可直接双击运行的桌面程序；其余能力由单元测试钉住，不另起应用重复验证）。
下表是其中**七个自己就是靶场**的（另两个 `cefu` 册府 / `jianmu` 建木由歌白子Agent 驱动，见各自目录）：

| 应用 | 职责面 | 主表面 | 检验什么 |
|---|---|---|---|
| `gallery` | 组件 / 设计系统（能力面） | 内置组件全集 | 组件库完整度、令牌一致性、DPI |
| `gbcode` | 文本 / 编辑器（应用面，全声明式；**正式可用**） | `CodeEditor` | 声明式组装复杂应用、组件协同；真实文件/ LSP/ Git/ 终端全链路 |
| **`louyue` 镂月** | **像素 / 光栅创作面** | **自绘画布**（自定义 `paint_content`） | 光栅管线实战：`BlendMode`/`Surface` 合成、逐像素操作、PNG 编解码**往返**、撤销栈 |
| **`caiyun` 裁云** | **时间 / 动效应用面 + AI 生成面** | **导演脚本 + 成片管线**（脚本 → 场景片段 → 1080p 帧序列 → mp4） | 帧预算与续帧协议、播放/擦洗、拖拽修剪这类连续交互；跨线程长任务 + 进度回 UI；内置时间轴「外部真值源 + 委托编辑」应用示范位 |
| **`xiangqi` 相期** | **纯 XML + JS 通路**（零 C++ 界面代码） | `ui/main.xml` + `ui/app.js` | XML 界面描述 + `ScriptBridge` JS 驱动：动态界面不写一行 C++ 也能成应用；**改 XML/JS 保存即生效**（不重编不重启，`docs/xml-ui.md`、`docs/hot-reload.md`、`DESIGN.md` §4.2.20–22 / §4.2.28） |
| **`gedou` 格斗** | **实时游戏面** | **自绘骨架舞台**（`paint_content`）+ 60Hz 逻辑帧 | 连续动画与实时输入：固定步长逻辑帧与渲染帧解耦、"按住/边沿"两种键语义、判定盒与骨架同源、AI 与玩家走同一输入面、同种子可复现（`apps/gedou/README.md`）；**同一个应用还带一条强化学习链路**（C++ 环境 + torch PPO + 权重回流游戏，`apps/gedou/RL.md`） |
| **`zhiwang` 织网** | **数据可视化 / 算法演进面** | **自绘三维投影画布**（`paint_content` + 自算投影）+ 弯曲标量图引擎（无张量、允许有环） | **不用张量**的神经网络：节点=标量、多进多出靠边上的弯曲曲线；选中一条边就直接画出它的 `f(x)`。学习**不走梯度**（参数向量摊平 + 进化/退火/随机搜索），结构生长因而可得搜索；训练与绘制**分时推进**，暂停态逐像素可复现（`apps/zhiwang/README.md`） |

命名出处：镂月成歌扇，裁云作舞衣。—— 唐·李义府《堂堂词》。两个应用都走
`dsl::custom<T>` 逃生舱持自绘元素（与 gbcode 持 `CodeEditor` 同构）——壳是声明式的，
只有高频自绘面不进重组树。自绘组件经 `dsl::register_element_type<T>()` 登记
（**应用级类型不进框架的公开组件面**，详见 `DESIGN.md` §5.2）。

### 作为桌面应用交付：图标 + 不弹控制台

每个应用都是可直接双击运行的桌面程序，不是“从命令行启动的演示”。
图标有**三类**，跑在三条独立链路上（不互通）：

| 图标 | 谁设 | 看到的地方 |
|---|---|---|
| `st.pkg` 的 `"icon": "*.ico"` | 构建期进 PE 资源 | 资源管理器 / 快捷方式 |
| `AppOptions::window_icon_png` | 运行期后端 | **任务栏 / Alt-Tab** |
| `svg_registry` + `TitleBar::set_icon` | 运行期自绘 | **标题栏左上角** |

外加 `"system": "gui"`（PE Subsystem=2，双击不弹黑框）。

> 前两类最容易混：只配 `.ico` 不设 `window_icon_png`，**文件图标好看、任务栏却是空白**——
> 任务栏用的是窗口的 `WM_SETICON`，不是 PE 资源。

源图全由代码生成（`tools/make_icons.py` 出 PNG、`make_brand_svgs.py` 出 SVG），
同一记号两份格式：PNG 给系统 API、SVG 给自绘标题栏（高 DPI 下矢量才清晰）。
应用侧接入见 `apps/app_icon.hpp`（四行）。

验证读**产物/像素**：`py -3 tools/gui_subsystem_check.py [--reverse]`（子系统 + 文件图标）、
`py -3 tools/window_icon_check.py`（窗口/任务栏图标）、
`./build/dev/bin/svg_sheet out.png 64 apps/*/assets/*-logo.svg`（SVG 渲染成图看）。

> 工具链 `st`、探针与 `gedou_rl` **故意保持 console**——它们要在终端里跑、输出要能管道。
> GUI 应用带参数从 cmd 启动时输出不会丢：入口的 `startup_configure_console()`
> 会把 stdout 接回父控制台（`st/core/entry.hpp`）。

### `gallery` — 组件集 / 设计系统巡检（能力面）
导航栏、统计卡、按钮矩阵（5 变体 × 3 尺寸）、图标墙、表单、列表、进度条、DPI 切换、截图按钮；覆盖组件库与设计令牌的一致性检查（DPI 2x 截图）。

主题切换**不在页内**：窗框标题栏右侧的画笔图标就是主题入口（`ThemePicker`，弹出内置主题色卡墙，十套主题一次选完），与控制按钮同排。

**六页**：概览 / 组件 / 数据 / **声明式** / 控制通道 / 关于。其中「声明式」页演示
`st::ui::dsl` 的四种典型形态（**页壳手搭 + 内容区声明式子树**，`dsl::mount_into`）：
① 状态驱动表单（改输入 → 另一处文本自己变）；② key 对齐列表（增删不悳动已有项身份）；
③ 异步 `resource`（工作线程算，结果回主线程写状态）；④ 条件内容（关掉即从树中裁剪，不是 hidden）；
⑤ **状态系统高层原语**（`memo` 依赖未变不重算 / `effect` 依赖变化跑一次 / `ref` 跨重组稳定且不触发重组）。

### `gbcode` — 代码编辑器（应用面；**整个界面由声明式描述**）

按 VSCode 的信息架构组装：标题栏（含**脏点**）/ 菜单栏 / 活动栏 + 侧栏（资源管理器·搜索·变更·大纲·导航）/ 标签页编辑区（修改点、可关闭、**右键菜单**）/ 面包屑 / 底部面板（终端·Git·**问题**）/ 状态栏（分支、错误警告计数、光标位置、缩进、编码、语言）。

这份界面是一份 `Component::build()` 描述出来的（对标 Compose / ArkTS）：改状态 → 下一帧重组 →
真值树按 diff 更新，「改完要点哪里」的手工同步全部消失（对比同功能的命令式写法：同目录
曾经的 `gbcode-dsl` 分身已在示例整合中并入本文档——两份合计 2758 行 → 1605 行）。

**内容都是真的，不是占位数据**：

| 能力 | 真实行为 |
|---|---|
| 真实文件工作区 | `--workspace <dir>` 下资源树 `fs::list_dir` 扫描（目录增量展开）、点文件 `fs::read_text` 打开、Ctrl+S `fs::write_text` 真实写盘（脏标记/标题栏/状态栏全联动） |
| **Ctrl+P 快速打开** | 把面板表换成**文件表**（递归扫描工作区，限量 300），打字即过滤（title/detail/id 三路，大小写不敏感），Enter 或点击即打开 |
| 搜索面板 | **递归搜工作区**（跳隐藏目录 / 二进制 / >1MiB 文件），命中给「文件:行 + 片段」，点一下**跳到该行并选中命中** |
| **变更面板（左栏）** | 真 `git status` 按 **XY 矩阵分组**：冲突 → 已暂存 → 未暂存 → 未跟踪（既暂存又改的文件在两组各出现一次，IDEA 同款）；组头可折叠（记忆跨刷新）；行内动作暂存/取消暂存/放弃更改（危险操作先确认）；点行开**只读 diff 标签**；底部常驻提交框（Ctrl+Enter 提交，走终端通道可中止） |
| **Git 工具窗（底部停靠槽的 Git 页）** | 左侧分支栏（本地/远程、当前 ●、点击检出）；右侧日志泳道（短 hash + subject + refs 胶囊）；点提交出**详情摘要**（文件数 + 增删统计）与 diff 只读标签（`@hash`）；状态栏点分支直达 |
| **问题面板（底部停靠槽的第三页）** | **LSP 诊断优先**（真语义）：`clangd`/`pyright`/`gopls`/`rust-analyzer` 按扩展名自动接（懒启动、未安装则如实不启用）；诊断进编辑器（波浪线 + 行号槽圆点 + 悬停提示）；无 server 的语言回退到**内置轻量检查**（行尾空白 / Tab 缩进 / TODO·FIXME / 超长行）。面板把**两者合并**成清单（文件:行 + 消息 + 来源），点行**跨文件跳转**（必要时先开那个标签）；状态栏计数仍可逐个跳（F8 / 点计数） |
| **右键菜单（编辑器 / 资源管理器 / 标签栏）** | 编辑器：撤销/重做、剪切/复制/粘贴、注释、**转到定义 / 查找引用 / 格式化 / 重命名（LSP）**、文件历史、查找、命令面板；资源管理器：新建/重命名/删除/**复制路径（真写剪贴板）**；标签栏：关闭 / **关闭其他** / **关闭右侧** / 关闭全部 / 复制文件路径 / 在资源管理器中定位。**动作按条目 id 派发**（分隔线占数组下标，按序号会错位到别的条目） |
| **面包屑** | 标签条下方：当前文件相对工作区路径按 `/` 拆段，段可点（切回资源管理器）；与 VSCode / IDEA 同位置 |
| **语言服务（LSP）** | `initialize`/能力协商/增量文档同步（`didChange` 带 range）；**补全**（Ctrl+Space 或触发字符，↑↓ 选择 + Enter 接受 + 详情面板）；**导航**（F12 跳定义 / Shift+F12 找引用 / Ctrl+K 悬停 / 文档大纲 / 工作区符号）；协议与语义分层在 `st/lsp/`，UI 只接"字节范围"不知道 LSP 存在 |
| 终端 | `help` / `langs` / `ls`（真实列目录）/ `find <词>`（真的搜并切到搜索面板）/ `goto <行>` / `stats` / `save` / `theme` / `open <文件>` / `clear` |
| 查找替换 | Ctrl+F / Ctrl+H 浮条：输入即查、计数 n/m、↑↓ 环绕、替换/全部替换、Esc 可关 |
| 编辑器 | 自动配对、智能 Home、Ctrl+Backspace/Delete 按词删除、缩进参考线、悬停行、可拖拽双滚动条、Ctrl+/ 注释、Ctrl+Tab 切标签（细节见 `DESIGN.md` §4.2.10） |

菜单栏、全局快捷键（Ctrl+S/W/Tab/B/P/Shift+P）、8 种内置语言样例 + 运行时注册的自定义语言 `stlog`；全部用内置组件组装，零自绘定制控件。

### `louyue` — 图像编辑器（**像素 / 光栅创作面**）

Photoshop 精简骨架：左工具栏（移动/画笔/橡皮/油漆桶/吸管/选区/裁切）+ 中央**自绘画布**
（棋盘格底、缩放档位 25%~800%、笔刷光标圈）+ 右侧图层列表与 HSV 颜色面板 + 状态栏。

**内容都是真的**：内嵌样例 PNG 经 **`png_decode` 真解码**（编译期嵌入），导出走
**`png_write_file` 真写盘**——PNG 编解码往返第一次跑在真实用户路径上（此前只有单测）；
多层 + **九种混合模式**（与 `raster::BlendMode` 一一对应）首次在真实界面里被人眼与
像素断言同时检验；撤销栈按“受影响矩形的前后像素”记录（**不做整图快照**——那在多层
大画布下内存平方级爆炸）。

**控制通道动作面**（`invoke`）：`stroke x1,y1,x2,y2` / `export <path>` / `undo` / `redo` /
`add_layer` / `remove_layer <i>` / `set_blend <i> <mode>` / `set_opacity` / `set_visible` /
`set_pixel x y #rrggbb` / `reset_layers` / `clear_history` / `zoom_in` / `zoom_out`。
其中 `set_pixel` 给自动化一个“不靠笔画”也能造出**确定性像素**的口子（笔画受笔刷半径
与插值影响，单点写入是精确的）。

验收：`tools/louyue_e2e.py`——内嵌 PNG 往返四象限色值逐点一致、笔画落点、
**撤销/重做 64000 像素逐字节一致**、九种混合模式逐点比对 W3C 公式（容差 2/255）。

### `louyue` 的**海报作品面**：AI 主导 + 人可随时接手

除了像素编辑，镂月的目标是**做出海报**（默认作品就是**歌白宣传海报**）。所以它也有
一份**作品真值**，与裁云的导演脚本同构：

- `PosterScript`（`poster.hpp`）——设计尺寸 + 一个块列表（`background` / `title` /
  `subtitle` / `rule` / `badge` / `body`），`render_poster` 把它**渲染成图层**；
- **一份脚本两种尺寸**：块的位置用百分比 + 基线像素，所以同一份脚本能出横版
  1920×1080 与方版 1080×1080（导出时按目标尺寸**重排版**，不是拉伸像素）；
- 控制面 `#poster`（`LouyuePoster`，0×0）：`apply_poster` / `load_poster` /
  `save_poster` / `export_png` / `edit_lock` + 属性面 `poster`、`blocks`、`edit_locked`、
  `export_path`。

**AI 接管时人只能看，但人自己能抢回控制权**（与裁云同一套双层门禁）：

| 层 | 手段 | 拦住什么 |
|---|---|---|
| 数据层 | `Document::can_edit()`，`invoke_action` 入口统一判（写动作黑名单、只看动作白名单） | 控制通道 `invoke` |
| UI 层 | 画布工具/图层按钮/滑杆置灰 + 「自动接管」开关 + 状态横幅 | 用户真实鼠标 |

> **画布按视口尺寸渲染**：海报是 1920×1080，而视口只有几百像素高——直接放进去
> 100% 缩放下只能看见一角（看起来就像“只有底色、没文字”）。所以启动后按视口
> 可用区渲染一次（保持宽高比）。**不用 `Viewport::fit_to_view`**：它读的子元素
> `content_size()` 在换文档后仍是旧值，调用无效果（实测 zoom 纹丝不动）——
> 这条坑记在 `PITFALLS.md`。

**素材块**：`{"kind":"image","image":"bg-mesh","width":640,"height":360,"radius":18,"contain":false}`。
面板里有素材列表（点一下即插入），**插入位置在文字块之前**（块数组自底向上；若 push 到最后
会盖住标题——实测踩到过）。

导出：`invoke export_png <path>`（不带尺寸 = **作品设计尺寸** 1920×1080）或
`invoke export_png <path> 1080x1080`（按该尺寸重渲染）。

验收：`tools/louyue_poster_e2e.py`——控制面存在、人可拨开关、脚本即真值、
坏脚本被拒且作品不变、导出尺寸正确、7 个写动作在接管态全被拒而查看仍可用、
画布不大于视口。

## 本地图像生成（imagegen）：素材的来源

两个示例共用一条素材链路：**模型出图 → 落素材目录 → 脚本按名字引用**。

- **模型**：**SDXL-Turbo**（默认，1024² 原生、细节与构图明显更好，fp16 约 6.5GB）与
  sd-turbo（轻量退路，2.5GB）。两者都是**蒸馏模型：1~4 步、`guidance_scale=0`**——
  按普通 SD 的 30 步/7.5 跑只会得到噪点。落点在仓库根的资源子仓库里（独立 git 仓库，不进主库）。
  实测：SDXL 1024×576 3 步 **0.6~0.7 秒**（模型已加载）；`imagegen.py` 会按目录自动选型。
- **推理栈**：torch 2.5.1+cu121 + diffusers 0.35.2 + transformers 4.49.0（版本是**耦合**的：
  diffusers ≥0.36 要 torch≥2.6 的 `torch.accelerator`，transformers 5.x 缺 `MT5Tokenizer`）。
- **出图脚本**：`tools/imagegen.py`（单张）、`tools/gen_gebai_assets.py`（批量）。
  实测 512² 2 步 **1.2 秒**；768×512 2 步 **0.29 秒**（模型已加载）。
- **工具面**（歌白 `imagegen` 子代理内）：`imagegen` / `imagegen_check` / `imagegen_assets`。

> **三条硬约束**（都是实测）：
> ① **别让模型画文字**——它会画出扭曲字母；文字一律由渲染器画（可读、可控）。
> ② **提示词里写 `no text`**，否则背景图里常会出现伪文字，压暗后仍能看到。
> ③ **素材要"柔"**：底板得能在压暗后让白字读得清。星云/电路这类高频题材细节密到叠字糊成一片
> （试过，弃用）——只用渐变、雾光、单色纹理，并在提示词里追加"低对比/大留白/柔和过渡"。
>
> SDXL 另有两个尺寸硬约束：**宽高须为 64 的倍数、短边 ≥ 512**（训练分辨率 1024²），
> 给 500×500 会抛错或出扭曲构图。

下载链路上还有两个坑：PyTorch 官方源单连接只有 0.2 MB/s 而国内镜像**没有** pytorch CUDA
wheel（清华/阿里/北外/中科大实测全 404），所以自带 `tools/pfetch.py`（并行分段 + 断点续传，
实测 17 MB/s）；以及 Windows PATH 里的 `python` 常是 **WindowsApps 商店 stub**，
直接调用会静默不执行——工具侧必须显式解析真实解释器。

### `caiyun` — **AI 驱动的视频生成器**（**时间 / 动效应用面**）

**定位：AI 控制生成高质量视频 + 人工微调**。真值源是一份**导演脚本**（JSON 分镜：
场景模板 / 文案 / 配色 / 节奏 / 配乐 / 旁白），`Project::apply_script` 把它投影成
时间轴片段（**一个场景 = 一个片段**）；人工在时间轴上修剪/移动/分割/波纹删除/
不透明度/速度，改的是**同一份片段**——所以 AI 与人的入口不会分叉。

```
{ "name": …, "fps": 30, "size": [1920,1080], "transition": 0.32,
  "audio": { "style":"uplift", "bpm":112, "gain":0.6,
             "voice": [{"path":"vo/s1.wav","start":0.35,"gain":0.95}] },
  "scenes": [{"kind":"title","duration":2.2,"title":"歌白", …}] }
```

- **五个场景模板**（`motion.cpp`，1920×1080 设计坐标 → 任意输出分辨率）：
  `title`（大标题加字距 + 强调细线 + 错峰说明）、`terminal`（代码卡逐字敲出 +
  光标闪烁）、`triptych`（三联卡错峰升入）、`metrics`（大数字滚动 + 分隔线）、
  `outro`（标志 + slogan）；全片带**交叉转场**与黑场包边。
- **渲染管线**（`render.hpp`）：1080p PNG 帧序列 + 内置合成配乐 + 旁白混音
  （人声段自动把配乐压到 35%）+ `ffmpeg` 封装 mp4；**主循环外的工作线程**跑、
  进度可查、可中止；**16 路并行**渲染（10 秒 1080p ≈ 5~9 s）。
- **控制面** `#director`（`CaiyunDirector`，0×0 不占布局）：`invoke apply_script /
  load_script / save_script / render / render_stop`，属性面给出 `script` /
  `render_stage` / `render_progress` / `render_output` / `render_error` / `scene_count` …
  ——智能体据此**断言**“出片了没有”，而不是靠截图猜。

> **诚实边界**：① 素材仍是**程序化场景**（渲染器是本地光栅合成，不是生成式
> 视频模型；本机没有可离线使用的视频生成模型，不假装有）；② **TTS 不在框架里**
> —— 旁白由 AI 侧合成 WAV 后写进脚本（`audio.voice`），裁云负责混音与封装；
> ③ 探测不到 `ffmpeg` 时如实回报“未找到 ffmpeg”，仍产出 PNG 序列 + WAV（不静默失败）。

**为何它能检验别处检不了的东西**：它是**唯一由应用时间轴驱动持续动画的示例**。
监视器暴露 `frame_hash`（FNV-1a 64，哈希监视器画布本身）——于是“预览真的跟着
播放头走”与“预览是静帧”可以被**可靠区分**（截图上两者都是“一帧画面”）：
同一时刻两次必须相同、不同时刻必须不同、回跳必须可复现。

### AI 控制态：AI 剪的时候人只能看

`invoke director edit_lock`（或启动参数 `--ai-control`）把工程切到 **AI 控制态**：
AI 正在生成/调整片子时，人**只能查看与播放**，不能改任何东西。

**人自己就能切**：AI 面板上有「自动接管」开关（`#control-switch`）——不需要等 AI 发
`edit_lock`，也不必重启应用。人拨过去 / 拨回来，都是同一条 `set_control()`。

判据分两层，缺一不可——**这就是它值得写下来的原因**：

| 层 | 手段 | 拦住什么 | 验收 |
|---|---|---|---|
| **数据层** | 所有编辑入口开头 `if (!can_edit()) return …` | `控制通道 invoke`（它**按其本性绕过 enabled**） | `caiyun_director_e2e.py` 第 6 步：7 个编辑动作逐个断言被拒 |
| **UI 层** | 控件 `set_enabled(false)` + 常驻状态横幅 | 用户真实鼠标点击 | `control_switch_realwindow.py`：真实窗口 + 真 `mouse_event` |

为什么**不止**做 UI 置灰：编辑入口有六七处（拖拽/分割/波纹删除/不透明度/速度/
文案/换脚本），逐个禁用必漏一处，而漏的那处就是真实缺口（实测：`set_opacity`
早年直接写 `clip->opacity`，锁定态下仍返回成功）。所以**门禁长在 `Project`**，
UI 只负责把控件置灰并告诉用户为什么。

**查看不受影响**：`seek`/播放/步进/选中片段在锁定态全部照常——否则就变成“死界面”，
而用户看片的需求比改片更基本。画面上的横幅直说当前状态：
「AI 接管中 · 仅可查看（播放/拖动时间轴仍可用）」。

交接时（`edit_lock` 开启）工程会**以脚本为准重建片段**：AI 改的是脚本，而片段还
带着历史人工编辑；不重建就会出现“脚本早换了、时间轴还是手动剪过的样子”。

**自定义版式（不写 C++）**：内置的五种版式（title/terminal/triptych/metrics/outro）只是"快速出片"的捷径。
任意版式用 `kind: "custom"` + `layers` 数组描述——矩形/椭圆/线/文字/图片/路径/光晕/粒子，
用 `x/y/w/h` 定位（**设计像素**如 `640`，或**画面比例**如 `"50%"`），`enter` 控制入场动画
（0=无 / 1=淡入 / 2=上浮 / 3=缩放）。字段见 `layer.hpp`。

```json
{"kind":"custom","duration":3.0,"layers":[
  {"kind":"image","src":"media/bg.png","x":120,"y":240,"w":760,"h":600,"radius":24,"enter":3},
  {"kind":"text","text":"第一行\n第二行","x":960,"y":300,"w":840,"h":400,"size":72,"align":1,"enter":2}
]}
```

**品牌识标**：`brand_wordmark` / `brand_latin` / `footer_note`（顶层）。
**默认空 = 不画**——这是通用工具，不预设任何产品名。

**场景可以有素材**：`image`（背景图，cover 铺满）/ `image_card`（卡片插图，contain）/
`image_dim`（压暗 0~1，有文字时 0.45~0.6，否则白字读不出来）/ `image_ken_burns`（缓慢推拉 0~0.25，
静止背景在视频里像幻灯片）。素材路径支持绝对路径 / 相对脚本目录（`media/x.png`）/ 素材库名字。
**缺图时画「素材缺失」占位框而不是静默跳过**——静默会让"图没进来"看起来像"设计就是没图"。

**影像特效**（发布会/预告片质感，全部默认关闭且零开销）：`dof`（景深虚化 0~1）、
`particles`（浮尘粒子数）、`glow` + `glow_cx/cy/radius`（舞台光晕）、
`god_ray`（体积光柱）、`light_sweep`（光扫）、`cam_zoom_from/to` / `cam_rotate` /
`cam_pan_x/y` / `cam_shake`（运镜）。参考 `assets/sample-cinematic.json`。

> 三条实测约束：① 光晕**只能逐像素算**（多层同心圆会留下一圈圈可见的环）；
> ② 运镜**不作用于包装层**（否则识标被放大、拉远时露黑边）；
> ③ 推镜不超过 1.08 倍（版式安全边距 5%，再推就会裁到内容）。

`--script <路径>` 启动即装载脚本；`--ai-control` 启动即进入 AI 控制态（人只能查看）；
`--render <out.mp4>` 启动即渲染（`--render-frames N` 试渲前 N 帧、`--render-size WxH`
改分辨率）；`--export-dir <dir>` 逐帧出 320×180 PNG + manifest（无 ffmpeg 时的兜底）；
`--bench <秒>` 真开播放压测，报**两个口径**（墙钟含帧预算睡眠；真实帧耗时 p50/p95）。
实测 1680×1170 @1.5、两层合成：p50 ≈ 9~10ms。

> **真窗口**：不带 `--st-headless` 就是真窗口（Windows 上是 win32 后端）。无头与真窗口
> **同源**——文本形态、DPI、绘制完全一致，所以控制通道的 `capture` 所见即屏幕所见。

验收：
- `tools/caiyun_e2e.py`——确定性哈希三条断言、分割/修剪/移动/**波纹删除**、300 帧导出与
  manifest、传输控制；
- `tools/caiyun_director_e2e.py`——**AI 导演闭环**：脚本即真值（场景数/时长/fps/分辨率
  与时间轴片段数同步）、坏脚本被拒且工程不变、`invoke render` → 轮询 → 断言成片
  （分辨率/时长/音频流/旁白 RMS 高于空白段）、人工编辑仍作用在同一份数据上、
  **AI 控制态下 7 个编辑动作全被拒而查看仍可用**；
- `tools/caiyun_lock_realwindow.py`——真窗口下的 UI 层：置灰控件对**真实鼠标**失效、
  播放按钮仍可用；
- `tools/control_switch_realwindow.py`——真窗口下的人机切换（裁云/镂月共用）：真实鼠标
  拨开关 → 接管/交还、锁定态编辑被拒而查看可用。

默认工程（不传 `--script` 时的内置片）是**中性的五场景示例**
（1080p / 30fps / 五段 / 自带配乐与四段旁白），启动即可预览、一键出成片。

**旁白 WAV 不入仓**（`apps/caiyun/assets/vo/*.wav` 已被 `.gitignore` 忽略）：那是
TTS 生成的外部产物，仓库里留的是脚本 + 台词 + 生成说明（见该目录的 `README.md`）。
缺席时渲染**不失败**，成片照常产出配乐+画面，日志明写「配音：0/4 轨已混入」并逐条
点名读不到的路径——「成片正常、就是没人声」必须能被看见。

## 与歌白协同（智能体开发闭环）

```
shuangtian_run(action=build) → action=start（无头，返回端口/PID）
   → shuangtian_find/tree（定位）→ shuangtian_capture（看图核验）
   → shuangtian_set/invoke/type/click（操作）→ shuangtian_wait（等条件）
   → 改代码 → action=build（秒级增量）→ 复验 → action=stop（收尾）
```

子代理定义在 `packages/agents/src/agents/shuangtian/`（TS 定义 + 工具集 + 提示词），工具只读类免审批，`set`/`invoke`/`click`/`type`/`key`/`run` 需审批。

## 平台与现状

| 能力 | 状态 |
|---|---|
| 无头后端（headless）+ 软件光栅器 | ✅ 完整（本仓库全部示例与验证都在无头下完成） |
| 窗口后端 | ✅ **win32 / x11 / wayland 三个都已落地**（真窗口 + 鼠标键盘滚轮 + DPI + **首帧画完才显窗**，无启动黑框/白底）。win32 另有剪贴板与 DXGI swapchain 呈现；x11 有剪贴板（进程内）、去装饰走 `_MOTIF_WM_HINTS`；wayland 用 `wl_shm` 共享内存送帧、去装饰走 `xdg-decoration` 的 `client_side`。三者都**运行时探测**（不产生链接期依赖），缺失即回退 headless。⏳ 如实未做（不假装成功）：x11 窗口图标、x11/wayland 跨进程剪贴板、wayland 窗口图标与分数缩放 |
| **窗框（自绘标题栏 + 窗框容器）** | ✅ **三平台已落地**（Win32 / X11 / Wayland）。**Win32**：去系统标题栏建窗（`WS_POPUP\|WS_THICKFRAME`）+ `WM_NCCALCSIZE` 客户区覆盖整窗 + `WM_NCHITTEST` 接管八向缩放与拖动（**保留 Aero Snap**）+ 最大化按工作区校正（不盖任务栏）+ `WM_GETMINMAXINFO` 最小尺寸护栏；组件 `ui::WindowFrame`（标题栏 + 内容槽 + **八向缩放边缘**）与 `ui::TitleBar`（标题/图标/三按钮/附属槽/双击最大化）+ `ui::WindowControl` 端口 + `Backend` 窗口控制接口；**两个示例已换壳**（gallery 标题栏含品牌名/当前页名/主题·DPI·截图；gbcode 含文件名与脏点，旧的装饰图标与自建顶栏退役）。真窗口验证：客户区 == 窗口矩形、最大化 == 工作区、三动作生效（`tools/title_bar_win_check.py`）。**X11**：`_MOTIF_WM_HINTS` 去装饰（实测 GNOME/Mutter 尊重它——`_NET_FRAME_EXTENTS` 消失）、`_NET_WM_MOVERESIZE` 拖动与八向缩放、`_NET_WM_STATE` 最大化、`WM_DELETE_WINDOW` 关闭（`tools/x11_win_check.py`，15 项）。**Wayland**：`xdg-decoration` 声明 `client_side`（xdg-shell 自身没有"不要服务端装饰"的表示）、`xdg_toplevel.move/resize(seat, serial)`、configure 握手（`tools/wayland_win_check.py`，10 项） |
| 硬件合成 | ✅ **D3D11 全链路**（设备层→着色器原语→路径→DXGI 呈现，`--st-renderer=auto\|gpu\|software`）；三维为软件腿保底（系统高阶腿按测量触发，见 `DESIGN.md` §8.4）；⏳ Vulkan / Metal 待做 |
| DPI（含非整数 1.5x、运行时切换） | ✅ |
| 字体（TTF/OTF/OTC-CFF/CID、CJK 回退、SC face 优选） | ✅ |
| Markdown（解析 / 流式 / 高亮 / 渲染组件） | ✅ |
| TCP 控制通道（tree/find/get/set/invoke/input.*/capture/visual/wait/metrics/events/theme/app） | ✅ |
| 自研包管理器 `stpm`（求解/lock/获取/校验/vendor/构建/lint） | ✅ 构建与 lint 完整；第三方源码获取限制见 `DESIGN.md` §7.4 |
| **Windows 宿主 + g++（MinGW-w64）默认编译器** | ✅ g++ 优先（版本护栏 ≥ 13）、MSVC 可回退（`vswhere`+`vcvars64` 自动定位、标志翻译、`/sourceDependencies` 依赖追踪、`bootstrap.ps1`）；Windows 目标默认静态 libgcc/libstdc++（产物不要求 mingw dll）；实测 g++ 自举 27s / 全量构建 ~31s / 测试全绿 |
| **GPU 渲染（D3D11：硬件 → WARP）** | ✅ **M1–M6 全部落地**：设备层 / 着色器原语（文字与渐变与软件 **Δ0**）/ 投影（**Δ≤1**）/ 路径填充描边 / **DXGI swapchain 呈现** / `auto` 按实测选优。实测总帧 24.66→**1.53 ms**、送显 6.55→**0.03 ms**（详见 `DESIGN.md` §8.3） |
| 动画与过渡 | ✅ 悬浮事件与特效（背景/描边/上浮/发光，`HoverEffect` 声明式）、帧驱动过渡（`UiRoot` 时间轴 + 续帧协议）、3D 旋转 |
| **声明式 UI（`st::ui::dsl` + `ui::DeclarativeHost`）** | ✅ **双宿主**：C++ struct 组件 + `State<T>` + `build()`，与 JS `compose()`/`useState`（复用 ScriptHost）——≈ Jetpack Compose / 鸿蒙 ArkTS；**状态系统高层原语 `memo`/`effect`/`ref`/`persisted`（JS 侧同名的 `useMemo`/`useEffect`/`useRef`/`usePersisted`）**、ArkTS 链式修饰、**`resource`/`useResource` 异步**（线程池 + 取消牌 + 代次丢弃）、**按 key 对齐复用**（`for_each`/`ForEach`：增删重排后同一 key 仍是同一个元素，id `Type@key` 稳定）、**嵌套作用域树**（每层独立失效）、`custom<T>` 逃生舱、`overlay` 生命周期、`menu_bar`、`select`/`table`/`tree` 数据驱动、全局快捷键、条件裁剪、**异常冻结 + 递归 build 深度拦截 + 单帧预算顺延**、**子树挂载 `mount_into`**（宿主界面里的一页用声明式）、**场景卸载**（`compose` 换页不叠树 + `unmount_declarative()` 发 effect 清理）；JS 事件绑定按元素身份持有（复用帧零重绑成本）；双宿主一致性 fixture 四组；示例见上方两个（gbcode 整页 + gallery 声明式页）；协议 `ui.create`/`ui.remove` 在线建删 |

## 相关文档

**完整地图见 `docs/README.md`**（哪份文档答什么问题）。最常用的三份：

- `DESIGN.md` — 权威设计（架构、接口、协议规范、DPI 契约、设计令牌、包管理）。
  两张表最值得先看：**§8.2 的 50 条实战缺陷**（每条带根因与修复）、**§11 性能目标与实测**
- `CONVENTIONS.md` — 编码契约（禁用特性清单 + 编译强制集 + `st lint` 规则）
- `docs/cross_platform.md` — 跨平台强制约束（写 C++ 前必读）；`docs/independent_project.md` — 用本框架建独立工程
