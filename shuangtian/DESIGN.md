# 霜天（Shuangtian）— 歌白内置的通用 C++ 应用框架 · 设计

> 霜天：取自「霜天曉角」——清冽、开阔、万物自明。定位是**歌白的原生躯体**：跨平台、全自绘、软硬件渲染兼容、可在无桌面环境完整运行（无头），并对外暴露一条 **TCP 控制通道**，让智能体可以像操作浏览器一样操作原生应用（组件、视觉元素、键盘鼠标、截图）。
>
> **主体是界面，但底座不止于界面**：`st_core` 库目标装载与 UI 无关的基础设施（core / codec / math / net / xml / test / edit / lsp / pkg 九个模块），可给无界面程序单独链。哪些能独立、怎么引入、有什么代价，见 `docs/AS_LIBRARY.md`。
>
> 编写约定见 `CONVENTIONS.md`（**全现代 C++23，禁用易错特性，三重强制**）。

## 目录

| 章 | 内容 |
|---|---|
| [1](#1-目标与非目标) | 目标与非目标 |
| [2](#2-总体架构) | 总体架构 |
| [3](#3-目录结构) | 目录结构 |
| [4](#4-关键接口) | 关键接口（core / raster / text / md / ui / shell / gpu / control / pkg，含 DPI 契约、填充语义、令牌契约、声明式 UI、后端选择） |
| [5](#5-设计系统token) | 设计系统（token） |
| [6](#6-控制协议规范st-control1) | 控制协议规范 `st-control/1`（含扩展层、脚本宿主） |
| [7](#7-包管理stpm) | 包管理（stpm） |
| [8](#8-工程实践无头开发闭环与实现现状) | **工程实践**：无头闭环 · 示例检验 · 50 条实战缺陷 · 渲染两条腿（GPU/软件） · 验证体系 |
| [9](#9-与歌白主库的集成) | 与歌白主库的集成 |
| [10](#10-里程碑) | 里程碑与实现现状 |
| [11](#11-性能目标v01-基线) | 性能（目标与实测） |

> 想看「有哪些坑、别重蹈」直接跳 **§8.2**（50 条真实缺陷，每条都带根因与修复）；
> 想看「怎么上手 / 建独立工程」看 `README.md` 与 `docs/`（见 `docs/README.md` 的文档地图）。
> 想看「SQLite 是怎么被内置进来的」看 `docs/sqlite_integration.md`（开关、边界与取舍）。

## 1. 目标与非目标

**目标**
1. **跨平台**：Windows / Linux / macOS 单一代码库；平台差异集中在 `shell/platform_*` 与 `core/platform_*`。
2. **全自绘**：不依赖任何系统控件（无 GTK/Qt/Win32 控件），所有像素由霜天自己的光栅器产生——外观在任何平台完全一致。
3. **软硬件渲染兼容**：软件光栅器是**唯一真相源**（保证无 GPU、无桌面也 100% 可用），硬件后端（Vulkan/GL）在可用时作为**合成加速**接入；后端缺失自动降级，行为与像素结果一致。
4. **无头模式**：`--st-headless` 下不创建窗口、不依赖任何显示服务，离屏渲染 → 可截图、可控制、可测试。Linux 服务器无桌面即可开发与验证 UI。
5. **TCP 控制通道**：组件获取与控制（tree/find/get/set/invoke）、视觉元素获取（visual/capture）、键鼠事件触发（input.\*）、条件等待与事件订阅。
6. **美观**：内置一套现代设计系统（设计 token + 组件库 + 自绘矢量图标），默认主题可直接用于产品。
7. **原生 Markdown 渲染**：面向大模型应用（流式增量渲染、GFM、自研代码高亮）。
8. **自研包管理器**：框架本体零第三方依赖；后续引入的第三方源码也由 `stpm` 自己管理（获取/求解/锁定/校验/固化/构建）。

**非目标（本期）**
- 不做浏览器引擎（不解析 HTML/CSS；UI 用 C++ API 声明，样式用 token 系统）。
- 不做富文本编辑（本期是只读 Markdown 渲染 + 输入框）。
- 不做无障碍 API 桥接（自绘应用天然无法被系统 AT 读取；短期以 TCP 语义树替代，`tree`/`find` 即无障碍语义来源）。
- 不做移动端。

## 2. 总体架构

```
                         ┌──────────────────────────── 应用（apps/*）────────────────────────────┐
                         │  gallery（组件画廊）        mdview（大模型 Markdown 应用）                │
                         └───────────────────────────────────┬───────────────────────────────────────┘
                                                             │  st::app::App（窗口/主题/事件循环/页面栈）
┌────────────────────────────── ui 层 ───────────────────────┴───────────────────────────────────────┐
│  Element 树（组件）· FlexLayout（自研布局）· Style/Token/Theme · Component 库 · 矢量图标 · 命中测试   │
└───────────┬───────────────────────────────────────────────────────────────────────────┬──────────────┘
            │ 立即模式直绘：paint(RenderContext, Surface&) —— 原语 fill/圆角矩形/          │ 事件
            │ 渐变/文本/阴影/图像（Surface 为软件 Canvas 与 GpuCanvas 共同抽象）        │
┌───────────▼──────────────────────── raster 层 ────────────────────────────┐   ┌───────▼──────────┐
│ Canvas（像素缓冲）· 路径填充 + 抗锯齿 · 渐变/阴影/裁剪/合成 · 仿射 · SIMD   │   │ shell 层          │
└───────────┬───────────────────────────────┬──────────────────────────────┘   │ 事件循环/窗口后端 │
            │                               │                                  │ headless / x11 /  │
┌───────────▼──────────┐        ┌───────────▼──────────┐                       │ wayland / win32   │
│ text 字体引擎         │        │ codec（PNG/tar/zip/  │                       └───────┬──────────┘
│ TTF/OTF/OTC/CJK      │        │  deflate/inflate）    │                              │
└──────────────────────┘        └──────────────────────┘                       ┌──────▼───────────┐
                                                                                │ gpu 合成后端      │
   md 层（Markdown：解析 / MdStream 流式增量 / 代码高亮）                          │ vulkan/gl（可选）  │
                                                                                └──────────────────┘
┌──────────────────────────── core 层 ───────────────────────────────────────────────────────────────┐
│ JSON · 字符串 · Result/Error · 日志 · 时间 · SHA-256/CRC32 · 文件与路径 · 事件循环与线程 · RAII 封装 │
└────────────────────────────────────────────────────────────────────────────────────────────────────┘
                                   ▲
                    ┌──────────────┴───────────────┐
                    │ control 层：TCP 控制通道       │ ← 歌白 shuangtian 子代理（TS 客户端）
                    │ 协议 + 服务端 + 事件订阅       │
                    └──────────────────────────────┘
                    ┌──────────────────────────────┐
                    │ pkg 层：stpm 引擎（工具链）     │ ← st CLI（init/build/run/add/fetch/vendor/…）
                    └──────────────────────────────┘
```

**分层依赖单向**：`core ← codec/math ← raster ← text ← md ← ui ← app`；`shell` 依赖 `core`+`raster`+`ui`（窗口后端把输入事件以 `ui::Event` 喂给 app）；`gpu`（实现物理上在 raster 层，接口 `include/st/raster/gpu.hpp`）依赖 `raster`；`control` 依赖 `ui`+`ext`，与 `app` 通过**纯虚 `Host` 接口解耦**（依赖倒置：app 实现 Host 并拥有 Server，控制层不反向 include app）；`pkg` 只依赖 `core`+`codec`（清单/求解/归档）。

## 3. 目录结构

```
shuangtian/
├── CONVENTIONS.md        # 编码契约（禁令 + 强制）
├── DESIGN.md             # 本文件（权威设计）
├── README.md             # 使用与协同开发工作流
├── st.pkg                # 框架自身包清单（供 stpm 构建）
├── bootstrap.sh          # 引导编译 stpm 自身（唯一非 st 构建入口）
├── include/st/<层>/*.hpp # 公共头（自包含）
├── src/<层>/*.cpp        # 实现（与头同名优先）
│   └── **/platform_*.cpp # 平台/系统 API 单点封装（禁令受控例外）
├── tests/<层>_<模块>_test.cpp
 ├── apps/{gallery,gbcode,louyue,caiyun,xiangqi,jianmu,jianpu,…}/  # 应用：组件面 / 编辑器面 / 光栅面 / 动效面 / 纯 XML+JS 面 / 三维面 / 曲谱面（见根 README「应用」节）
├── third_party/<name>/   # 外部依赖源码（直接内联、随仓库分发）：quickjs-ng、
│                         # batterycenter/embed、sqlite（amalgamation 源码内置）、three、webview2；
│                         # 来源/许可/校验和见 SOURCES.md 与 CHECKSUMS.sha256
└── docs/                 # 控制协议规范、设计 token 表等
```

> `ext/` 层：外部基础设施的适配（JSON 薄封装、脚本引擎、嵌入式数据库）。它与 `core/raster/ui` 的分工是
> “不值得自己写、但必须控住边界” vs “自己写到底”——详 §6.6。

### 3.1 `lsp/` 层（语言服务集成，2026-10-09）

```
include/st/lsp/*.hpp    src/lsp/*.cpp
├── protocol.hpp/cpp    # 分帧（Content-Length）+ JSON-RPC 编解码 + 位置换算（UTF-16 码元）
├── client.hpp/cpp      # 会话：进程生命周期、能力协商、文档同步（增量）、异步泵
├── completion.hpp/cpp  # 补全：响应解析（textEdit 优先/snippet 展开）、词范围
└── navigation.hpp/cpp  # 导航：位置（三种形态）/悬停（四种形态）/符号（层级与扁平）
```

**分层理由**：四块的变化率完全不同——分帧格式从 3.0 起未变、会话语义跟协议版本、
补全/导航的业务字段各自演化。合在一起以后没人敢改；分开后**后三块都能脱离进程与 UI 单测**
（喂 JSON、断言结果），这是本层测试策略的基础。

**依赖方向**：`lsp/` 只依赖 `core`（进程/字符串）与 `ext`（JSON），**不依赖 `ui`**——
“诊断怎么画”是 UI 的事（`CodeEditor` 的诊断装饰接的是**字节范围**，不是 LSP 位置）。
这是刻意的：组件不该知道 LSP 存在。

**线程模型**（与 `Terminal` 同一套契约，不另立范式）：

```
 主线程                     读线程（jthread）         写线程（jthread）
 ─────────                 ─────────────────         ────────────────
 request()/notify() ──► 发送队列 ──►                --► write(管道)
 pump()  ◄── 接收队列 ◄── FrameReader 解析
```

- **只有主线程跑 `pump()`**（搬消息、改状态、触发回调）——读线程绝不回调用户代码
  （否则要么加锁到死，要么在错误线程改 UI，两者都出事）；
- 写也在工作线程：`write()` 阻塞，pipe 满时会把主线程卡住
  （编辑器每敲一键发一次 `didChange`，一次卡顿肉眼可见）。

**宿主接线的三条实用契约**（gbcode 已按此实现，都是实测教训）：

1. **`pump()` 的返回值不是“有没有事要做”**——它只表示“诊断更新了”。写成
   `if (!client.pump()) return;` 会让补全/导航响应永远不被处理。
2. **声明式浮层的 `State<bool>` 开关**：用普通 `bool` 改了不触发重组，
   overlay 永远不出现（症状：请求发出、server 也回了、回调也跑了，就是不显示）。
3. **浮层必须显式 `set_visible(true)`**：组件构造时隐藏，而 overlay 只负责挂载——
   不设可见时画面正常但**键盘派发被跳过**（`dispatch_key_into` 跳过 `!visible()` 的子元素）。

**真机验证的四语言**（环境有才跑，没有跳过）：clangd / pyright-langserver / gopls /
rust-analyzer 均能完成握手并推出诊断（见 `tests/lsp_language_smoke_test.cpp`）。
这不是仪式：**两个只有真连才会暴露的坑**就出在这里——服务端请求不回复会让 clangd
阻塞（诊断能收但补全永远没响应），rust-analyzer 的参数名少个 `ing` 会直接拒绝启动。

**2026-10-10 完善：导航族补齐 + 性能**（实测驱动，见 `tests/gbcode_lsp_bridge_test.cpp`）：

- **导航族**：`declaration`（Alt+F12）/ `typeDefinition` / `implementation`（Ctrl+F12）
  补进 `LanguageService`（族名随请求记录，`on_locations` 响应统一解析）。
  多处结果不再只跳第一处：`NavResult` 列表进**导航结果侧栏视图**（活动栏第 6 项，
  与搜索视图同形态：按文件分组、行预览、点击跳转）；`Alt+Left` 返回跳转起点
  （历史栈有界 64，去重压栈）。
- **性能**（三处热点，均在帧路径上）：
  1. `offset_to_position` 从全文线性扫描改为**行起始偏移缓存 + 二分定位**
     （文本变更时失效重建；热路径：光标移动 → hover/补全/跳转的换算）；
  2. 诊断推送加**指纹去重**（FNV-1a 折叠位置/级别/消息，内容不变不重存不通知——
     server 每 didChange 后都推一整批，无关行打字时全是白拷贝）；
  3. `LspClient::pump` 每帧的 5 个回调 `std::function` 拷贝：空转帧（绝大多数）
     在锁内判定后直接返回跳过（见 §3.1.2 第 3 条）。

### 3.1.1 gbcode 资源管理器：多级目录展开与扫描缓存（2026-10-10 修复）

「只能展开两级」的根因：`workspace_nodes()` 插入子节点时只重写一层 key
（`dir:src/util`），第三层目录拼出的 key 与 `dir_expanded_` 永不匹配。修复：

- **递归铺开 + 同源派生**：目录行 key 与相对路径同一规则（`dir:src/util/deep`），
  任意层级的展开/收起都只与相对路径打交道；收起时把子孙展开状态一并遗忘
  （否则重新展开父目录时孙目录跳出来）。
- **扫描缓存**（`dir_cache_`）：本函数每帧被调，旧实现每帧对每个可见目录打
  `list_dir` 系统调用。缓存按相对路径存一层条目，在刷新/收起/换工作区/写盘时失效。
  隐藏目录（点开头）不入树。

### 3.1.2 LSP 客户端协议诚信与健壮性（2026-10-10 框架轮）

三项修复/优化（均在真机 clangd 上验证）：

1. **`didSave` 契约补齐**：能力声明里 `synchronization.didSave = true`，但全库
   从未发过 `textDocument/didSave`——正是类注释自己警告的"声明了却不实现"。
   补 `LspClient::did_save(uri, text?)`，gbcode 保存后经 `LanguageService::
   document_saved` 接上（外部工具改盘后诊断不再陈旧）。
2. **`request()` 二次 move 回归**：method 先 move 进 `pending_requests` 又 move
   给编码器，发出的请求 method 是空串——server 静默丢弃，症状是"请求发出但
   永远无响应"。修法：记录表拿拷贝，编码器拿 move。新增
   `lsp_client_request_encodes_real_method_name`（假 server 只回带真实 method
   的请求）防重犯。
3. **请求滞留清理 + pump 空转早退**：`pending_requests` 记录发出时刻，超时
  （15s，可配）未答的以协议错误回调作废——server 崩溃时不泄漏、旧响应迟到
   不顶掉新状态。`pump()` 在无消息且非握手态时锁内判定后直接返回，跳过每帧
   5 个回调 `std::function` 拷贝（空转帧是绝大多数）。

### 3.1.3 `List::sync_items` 的复用索引（2026-10-10）

旧实现每条 entry 在候选池里线性找同 key 元素——n 项列表一次同步 O(n²)
字符串比较；声明式重组每帧都调它，几百项的搜索结果在帧剖里排得进前几名。
改为 `unordered_map<key_view, 池下标>` 哈希索引，复用查找降为均摊 O(1)
（key 重复时后一个拿不到索引走新建，与旧实现"先命中先拿"语义一致）。

「只能展开两级」的根因：`workspace_nodes()` 插入子节点时只重写一层 key
（`dir:src/util`），第三层目录拼出的 key 与 `dir_expanded_` 永不匹配。修复：

- **递归铺开 + 同源派生**：目录行 key 与相对路径同一规则（`dir:src/util/deep`），
  任意层级的展开/收起都只与相对路径打交道；收起时把子孙展开状态一并遗忘
  （否则重新展开父目录时孙目录跳出来）。
- **扫描缓存**（`dir_cache_`）：本函数每帧被调，旧实现每帧对每个可见目录打
  `list_dir` 系统调用。缓存按相对路径存一层条目，在刷新/收起/换工作区/写盘时失效。
  隐藏目录（点开头）不入树。

### 3.1.4 `search/` 层（文件枚举与内容搜索，2026-11-10）

```
include/st/search/simd_scan.hpp   src/search/simd_scan.cpp   # SIMD 字节扫描（AVX2/SSE2/NEON/scalar）
include/st/search/search.hpp      src/search/search.cpp      # 枚举 / 路径过滤 / 内容搜索
```

**职责**：“大仓里找东西”的共用底座。它不依赖 `ui`（库层），所以 gbcode 的 Ctrl+P、
工作区搜索、以及将来任何需要“扫一堆文件”的地方都接这一份，而不是各写一套递归 `list_dir`。

**三条主能力**：

| 能力 | 入口 | 关键设计 |
|---|---|---|
| 文件枚举 | `enumerate(root, opts)` | 多线程 BFS（`ThreadPool`）；二进制筛三档（`kNone`/`kByExtension`默认零 IO/`kByContent`）；gitignore 子集 + 默认忽略产物目录 |
| 路径模糊匹配 | `filter_paths(entries, query)` | 子序列匹配 + 评分排序（给 Ctrl+P 用，微秒级） |
| 内容搜索 | `search_paths` / `search_file` / `search_buffer` | mmap + SIMD + 线程池；稳定顺序；`may_contain` 先做快速否定；命中按行给出 |

**实测**（shuangtian 仓、2051 文件，`tools/search_bench.cpp`）：
枚举 339 ms（ripgrep 146 ms = 2.3×，差额在 Windows 逐条 stat 的固有成本）；
**内容搜索 155 ms，比 rg 374 ms 快（0.41×）**；路径过滤 0.046 ms。

**两个接口纪律**（都有实测代价）：

1. **字节视图转换只在 `simd::as_bytes`/`as_text` 里发生**。按 §10 的纪律，
   `reinterpret_cast` 属位级重解释，只能在单点封装（`simd_*.cpp` 是 L6 白名单）；
   业务侧只见 `string_view`。
2. **一份清单服务多个消费方时取“并集”，各自再按需筛**。`enumerate` 的默认
   `kByExtension` 适合内容搜索，但 Ctrl+P 必须能列出二进制文件与大文件——gbcode 因此显式
   传 `kNone` + 取消大小上限（内容搜索自己会用 mmap 判二进制，零额外成本）。

`tests/search_simd_test.cpp` 钉住“SIMD 与标量逐字节一致”（三路对齐），
`tests/search_test.cpp` 覆盖枚举/过滤/查找/整词/正则子集/并行稳定序。

### 3.2 gbcode 的版本管理（2026-10-09，参照歌白文件工作台设计）

双面板分工（对齐 `docs/file-workbench-design.md` §4.7 的 IDEA 风格）：

- **左侧「变更」工具窗**（`git_service.hpp` + `build_scm_view`）：改了什么/要提交什么
  ——编码时最频繁看的。分组按 porcelain 的 **XY 矩阵**（X=暂存区相对 HEAD，
  Y=工作区相对暂存区）；**既暂存又改的文件在两组各出现一次**（只按 X 或只按 Y
  分组都会丢另一半信息）。写操作（add/commit/checkout）全部走**终端作业通道**
  ——同步阻塞会把界面卡住（`run_task` 时代实测过），终端通道输出实时回流、可中止。
- **底部 Git 工具窗**（`build_git_view`，与终端同槽双标签）：分支 | 日志 | 提交
  详情——回顾历史时才看的，与"变更"节奏不同。

三个实测抓到的缺陷（都已修，写在这里防重犯）：

1. **切 Git 标签 → SIGSEGV**：条件声明会让 `Terminal` 被摘除销毁，`terminal_ptr`
   悬垂（栈停在 `AnsiScreen::feed`）。修：双声明 + `visible` 隐藏——
   **注释里写"保留实例"、实现却写成条件声明**，崩的是实现。
2. **渲染期起子进程**：重组栈上 fork + 管道等待，任何重入都踩坏声明式树。
   修：git 读全部挪到帧首泵（`ensure_git_log`），渲染期只消费数据。
3. **数据进了普通 vector、界面不动**：帧首泵读完没有任何东西标脏——面板永远
   停在首帧空态。修：借 State（`status_.set`）触发重组。

配套的框架修复：**Tabs/Input 的属性面写入现在会通知**（`on_change`）——
属性面写入多来自控制通道/自动化，宿主的 `on_change` 是它感知变化的唯一钩子；
静默改的症状是"`get` 读回来是新的、宿主驱动的视图不动"。C++ API
（`set_text`/`set_active`）保留"程序化写入不冒充用户编辑"的旧语义。

#### 3.2.1 读面的性能与并发（2026-11-22，参照 VS Code/IDEA 的 SCM 分频与合批）

设计借蜀自两家编辑器，但**落到具体的进程数与线程数上**：

| 参照 | 它的做法 | 本仓的对应做法 |
|---|---|---|
| VS Code `git status` 单命令 + 去抖 | 一次 `status -z` 拿全量，事件驱动而非轮询 | 已如此（`--no-optional-locks` + `-z`），但**刷新频率不变**——这里不改成 watch，因为 git 的 index 不是文件事件能可靠覆盖的 |
| IDEA `Changelist`（快照内分组） | 变更按属主分组存在快照里，列表读分组是 O(1) | `RepoSnapshot::group_index`：解析时一次算好四组下标，界面读 `indices_in` 零拷贝 |
| IDEA/VSCode 的“先列表后详情” | 列表只拿身份字段，正文按需拉 | 已如此（`LogEntry.message`/`files` 只在 `read_commit_detail` 填） |
| 编辑器的“单次命令族” | 一个 API 可能发多条子命令，但**同族一条命令给全** | 见下表的合并 |

**子进程数（实测本仓 2051 文件、200 条日志）**：

| 读面 | 旧 | 新 | 机理 |
|---|---|---|---|
| 日志 + 拓扑图 | 2（`log` + `rev-list --parents`，同一段历史两遍） | **1** | `%P` 就是父列表，`build_commit_graph` 吃已解析的 `(hash, parents)` |
| 分支 / 标签 / 引用 | 3（`branch --all` + 两条 `for-each-ref`） | **1** | 一条 `for-each-ref refs/{heads,remotes,tags}` 带全部字段 |
| 远程 | 1 + 2×N（`remote` + 每个远程两条 `get-url`） | **1** | `config -z --get-regexp '^remote\..*\.(url\|pushurl)$'` |
| 上游 | 1（`rev-parse @{upstream}`） | **0** | 分支条目里的 `%(upstream:short)` 已经是它 |
| 多步操作态 | 0（探 `.git` 文件） | **0** | 不变，但改成先问 `.git` 在哪（见下） |
| 审计 | 1（`rev-parse --git-dir`） + 读文件 | **0** | 与操作态共用一条 `rev-parse --show-toplevel --absolute-git-dir` |
| 提交详情 | 3（`--format=%B` / `--numstat` / patch） | **1** | `show --numstat -p --format=%B%x00` 一次给齐，按 NUL + 行首 `diff --git` 分段 |
| **整批（`read_log_snapshot`）** | **12 条串行** | **5 条、3 路并发** | 日志族 / 引用族 / 操作态+审计三路互不依赖 |

**实测（同机同仓，`tools/git_service_bench.cpp`，best-of-7）**：

- `read_log_snapshot`：**819 ms → 199 ms**（4.1×，其中“条数减少”占 408 ms、“并发”占剩下的）
- 日志+拓扑（旧 210 ms 两条 / 新 115 ms 一条）
- `read_commit_detail`：**337 ms → 162 ms**（2.1×）
- 泳道分配（纯算法，`tools/git_graph_ab_probe.cpp`）：40 道 **18.4 → 8.1 ms**；
  200 道 **342 → 39.8 ms**（8.6×，且两者输出逐条一致）

**并发边界（写在这里防误用）**：

· 数据层用 `std::async` + **显式 `std::launch::async`**（默认策略允许 `deferred`，会退化成串行）。
  不用应用层的 `st::app::Tasks`：`git_service` 既要能被后台线程调、也要能被无 Application
  上下文的测试直调。
· 并发宽度**只取“真正无依赖的路数”**（现在 3），不是“有多少条命令就开多少线程”：
  每条命令已经是一个子进程，再拆没有粒度；而多开线程只会放大 git 自己的 `index.lock`
  竞争（`--no-optional-locks` 只挡了 `status` 的写）。
· **单读入口不能跑全族**（这一条是实测回归）：`read_branches` 一度也改成跑
  `read_ref_snapshot`，结果 50 → 152 ms。修法是 `RefPart` 位图——两条路共用
  同一份解析代码，各自只付自己需要的成本。

**两个顺手修掉的正确性问题**（都是“探错位置”类，与性能同源）：

1. **工作区是仓库子目录时探不到多步操作态**。旧 `read_operation_state` 探
   `<cwd>/.git/MERGE_HEAD`，而 `.git` 只在仓库根下。实测场景：工作区
   `gebai/shuangtian`、仓库根 `gebai`——用户在子目录里 merge 撞冲突，界面**不给**
   「继续 / 跳过 / 中止」入口。现在先 `rev-parse --show-toplevel --absolute-git-dir`
   问清两个位置（一条命令两个答案），`.git` 位置才是探针根。
   判据：`tests/git_service_test.cpp` 的 `git_service_operation_state_from_subdirectory`。
2. **`status` 不带 `-z` 时路径会被引号 + 转义**——旧实现靠 `find(" -> ")` 拆重命名、
   再剥首尾引号，遇到“路径本身含 ` -> `”会拆错。`-z` 把重命名变成**两条 NUL 记录**
   （新名 + 原名），解析不再需要 unquote。判据：`git_service_status_z_parses_rename_pairs`。

**等价性守则（每一条同义改写都配一条对着独立真值的用例）**：

| 改写 | 用例 | 真值取法 |
|---|---|---|
| 日志与拓扑共用一条命令 | `git_graph_merged_log_matches_rev_list` | 对着 `read_log` + `read_commit_graph` 两条逐字段比 |
| 引用五路合一条 | `git_service_ref_snapshot_matches_individual_reads` | 对着 `read_branches`/`read_tags`/… 单读版比 |
| 详情三合一 | `git_service_commit_detail_single_command_segments` | 三段的边界（NUL / 行首 `diff --git`）与内容各自断言 |
| `-z` 重命名 | `git_service_status_z_parses_rename_pairs` | 真仓库造含空格的重命名，原路径来自下一条记录 |
| 预分组下标 | `git_service_group_index_matches_predicates` | 对着四个谓词现场过滤的旧口径比 |
| blame `--porcelain` | `git_service_blame_porcelain_reuses_commit_meta` | 同 commit 多行**逐行**都要有作者/日期 |
| 审计读尾部 | `git_service_audit_tail_reads_last_lines` | 105 KB 文件上要给出准确的最旧 20 条、且无半条 |
| 泳道分配 O(N+E) | `git_graph_wide_topology_stays_linear` + `tools/git_graph_ab_probe.cpp` | 合成 40 道宽图：限 100 ms；A/B 探针另验新旧结果逐条一致 |

**界面侧的同源优化（与数据层对称）**：

· `changes_in(group)` 返回**拷贝**、`indices_in(group)` 返回**下标视图**；界面逐行遍历
  一律用后者（侧栏每帧四个组 = 旧实现 8 次全量拷贝、2000 变更时近百万字节/帧）。
· `filtered_log()` 改成 `filtered_log_indices()`：过滤产出的是 `size_t`，不产 `LogEntry` 拷贝
  （表格一帧要调它两次：建行 + e2e 断言面）。
· 日志表的“图行号 → 表行号”映射：同序时用**平面数组直填**，只有真的对不上
  （`ref` 变了/图被裁）才退回 `unordered_map`；旧写法每帧建一次 `std::map<std::string, size_t>`。

## 4. 关键接口

### 4.1 core
```cpp
namespace st {
template <class T> using Result = std::expected<T, Error>;
enum class ErrorCode { Invalid, NotFound, Io, Parse, Unsupported, Timeout, Internal, Busy, Cancelled };
struct Error { ErrorCode code; std::string message; };
}  // namespace st
```
- `st::json::Value`：自研 JSON（顺序保序对象、UTF-8、解析/序列化、`std::format` 集成）。用于**协议、清单、lock、事件**——一切结构化数据。
- `st::Log`：级别 + 分类 + 结构化字段，默认输出 stderr。
- **诊断落盘（日志 + 崩溃报告）**：无头应用的 stderr 随进程一起消失，事后只剩“退出码非 0”——
  所以日志与崩溃现场都要能落到文件里，交给 AI/开发者即可，**不需复述问题、不需复现**。
  - **按构建模式决定默认**（`st::default_log_to_file`，判据是编译期的 `NDEBUG`）：
    **非 release 默认落盘**（开发期出事时日志已经在那里了，用户不必知道有这个开关）；
    **release 默认不落盘**（常驻进程无休止写文件；发布版靠崩溃报告，而它不依赖落盘）。
    日志文件默认落在**可执行文件旁的 `logs/<名>.log`**（不写 cwd：应用可能被从任意工作目录启动）。
  - **`st.pkg` 的 `log` 开关**（工程级 + 目标级）：`"log": false` 时构建侧加
    `ST_LOG_DISABLED`，**编译期**把日志（连同参数字符串）一起裁掉——实测 gbcode −71 KB。
    它与上面的“默认落盘”是**两件事**：release 里日志仍编着（`--st-log-file` 随时可用），只是不默认写。
  - `st::log::open_file`：文件 sink（级别过滤、按大小滚动 `app.log`→`app.1.log`、退出 flush）。
    与 sink 是**旁路关系**：stderr 照常写，文件同时写。写盘失败只 warn 一次并降级，不让日志系统自己成为故障源。
  - `st::log::tail`：**进程内环形缓冲**（默认 512 行）。它属于日志系统本身而**不依赖是否开落盘**——
    否则崩溃报告的“死之前发生了什么”那一栏会恒为空（而那恰恰是最需要日志的场景）。
  - `st::set_crash_report_path` + `crash_report_file_name`：崩溃报告文件（**启动时预先打开**，
    因为信号处理器只能调异步信号安全的函数，`fopen` 不在其中）。内容 = 信号/异常码 + 调用栈 +
    崩溃前日志尾部 + State 写入追踪；正常退出时自动删除（否则事后会误以为“曾经崩过”）。
  - 接入：`ST_MAIN` → `startup_configure_diagnostics`（命令行 `--st-log-file/--st-log-level/--st-crash-dir`
    与环境变量 `ST_LOG_FILE/ST_LOG_LEVEL/ST_CRASH_DIR`）；`parse_common_options` 认得这三个开关。
- `st::fs`：`read_file`/`write_file`/`list_dir`/`temp_dir`/`path_join` 等（`std::filesystem` 之上的薄封装）。
  **`read_text` 读到 EOF，不用 `seekg/tellg` 定长读**：`/proc`、`/sys`、cgroup 的虚拟文件报出的
  size 是 0（内容却非空），按大小读会静默得到空串——而"读系统状态"恰好是这些文件的唯一用途
  （实测：cgroup 内存上限探测永远拿到 0，使"按内存推导编译并发"失效）。
- `st::EventLoop`：定时器 + 投递任务 + `std::jthread` worker；`st::Signal`（简易信号槽，`std::function` + RAII 连接）。
- `st::hash`：SHA-256 / FNV-1a / CRC32 / Adler32。
- **`st::thread_role`（线程角色与主线程阻塞告警，2026-12-20）**：
  - `mark_ui_thread()`（`Application` 构造时调）・`is_ui_thread()`・`in_frame()` /
    `FrameScope`（`Application::tick()` 入口括上，离开自动复位）——全是 `thread_local`。
  - `report_blocking(what, target, ms)`：**只有同时 UI 线程 + 帧内 + 耗时 ≥ `kBlockingWarnMs`（12ms）**
    才打一条 `[blocking]` WARN（带具体目标名）+ 累计计数。热路径上只是两次
    thread_local 读 + 一次比较。
  - 已接入的阻塞原语：`process::run`、`platform::sleep_ms`、`fs::read_text`、`fs::list_dir`。
  - 可观测：控制通道 `metrics` 报 `blocking_count` / `blocking_max_ms`（累计）。
  - **为何需要**：帧内耗时（`frame_ms`）只能告诉你“这一帧慢”，说不清是排版重还是源码在等子进程。
    实测：gallery 字形预热在主线程跑 40+ 秒（点击 17~36ms 而帧本身只 5~6ms）；
    gbcode 帧首泵同步 `git status` **513ms/次**。光有文档不够——机制把它变成日志一条确定的事实，
    静态侧由 `st lint` L23 拦。

### 4.2 raster
```cpp
namespace st::raster {
class Canvas {                      // 像素缓冲（RGBA8888 预乘 alpha）
 public:
  Canvas(int w, int h);
  int width() const noexcept; int height() const noexcept;
  Color pixel(int x, int y) const;                     // 受检
  void clear(Color c);
  void fill_path(const Path& p, const Paint& paint, const DrawOptions& = {});
  void fill_rect(Rect r, Paint paint, float radius = 0.0f);
  void stroke_path(const Path& p, Paint paint, float width, ...);
  void fill_gradient(Rect r, const Gradient&, float radius = 0.0f);
  void draw_image(const Image&, Rect dst, float opacity = 1.0f);
  void push_clip(Rect | Path); void pop_clip();
  void draw_shadow(...);                                // 盒式/高斯近似
  void blend_from(const Canvas& src, BlendMode, float opacity);
  std::span<const std::uint8_t> pixels() const;
};
}
```
- `Path`：`move_to/line_to/quad_to/cubic_to/close` + 扁平化（`flatten(tolerance)`）。
- `Paint`：纯色 / 线性渐变 / 径向渐变 / 扫掠渐变。
- 抗锯齿：扫描线 + 覆盖率（每像素面积采样，非 MSAA），保证 1px 边框在任意 DPI 下平滑。
覆盖率以**运行段**（`CoverageRun{x0,x1,weight}`）逐行交付，不是逐像素浮点数组（见 §4.2.3）。
- **覆盖率位图有两种通道布局**（`CoverageFormat`）：`Grayscale`（每像素 1 个覆盖率，
  路径遮罩/无头口径）与 `Lcd`（每像素 R/G/B 三个覆盖率，亚像素文字）。
  `Surface::blend_coverage_bitmap` 按它选混合公式——**灰度是单 α、亚像素是逐通道 α**
  （见 §4.3.1），把布局留成调用方的口头约定，后端就只能猜，猜错的表现是「字变糊」或「字变形」。
- `Image`：RGBA 位图 + 缩放（双线性）+ 九宫格绘制。
- SIMD：`simd_*.cpp` 提供 fill/composite/blend 的 SSE2/AVX2/NEON 快路径，标量路径为语义基准（两者须逐像素一致，单测断言）。

### 4.2.1 DPI 与像素密度（一等公民）

**坐标系约定（全框架唯一口径）**：
| 概念 | 单位 | 谁在用 |
|---|---|---|
| **逻辑像素**（logical px） | UI/布局/命中的唯一单位 | `Element` 全部几何、`UiRoot` 视口、控制协议**全部坐标** |
| **物理像素**（physical px） | 真实帧缓冲 | `Canvas` 缓冲、PNG 截图、字形栅格化 |
| `device_scale`（DPR） | 物理 / 逻辑 | `Canvas::device_scale()`、`shell::Backend`、协议 `screen.scale` |

**规则**
1. **`raster::Canvas` 的所有公开绘制 API 收逻辑坐标**（`fill_rect`/`fill_path`/`stroke_path`/`draw_shadow`/`push_clip_*`/`draw_canvas`…），内部按 `device_scale` 换算到物理像素后再光栅化 —— 组件与业务代码**永远不需要手写 `* dpr`**，也就不会漏乘或重乘。
2. `device_scale == 1.0` 时走零开销路径（不做任何换算），行为与无 DPI 完全一致。
3. **几何按物理分辨率光栅化**：路径在扁平化前先 `Path::scaled(scale)`，覆盖率在物理像素空间计算——2x 屏上得到的是**真实两倍采样**，而不是把 1x 位图插值放大（后者会糊）。描边宽度同比例放大，故 1px 发丝线在 2x 屏上占 2 物理像素，视觉等宽且更锐利。
4. **字形按物理尺寸栅格化**：`text::TextRenderer::draw` 取 `canvas.device_scale()`，以 `size × dpr` 生成字形覆盖率位图（可选 `supersample` 超采样后下采样），缓存键含物理尺寸 —— 排版在逻辑单位下稳定（换 DPI 不重排版），像素密度随 DPI 提升。
   桌面模式下再按 §4.3.1 走**亚像素（LCD）**：水平 3 倍子像素采样，缓存键另含渲染模式位。
5. **非整数 DPI 支持**：缓冲尺寸 `round(logical × scale)`（如 1.5x 下 101 逻辑宽 → 152 物理宽），逻辑尺寸由物理尺寸反算，不做累积取整。
6. **运行时切换**：`app.set_scale`（控制通道）/`Application::set_device_scale` 重建帧缓冲 + 清空字形缓存 + 全量标脏；无需重启。
7. **像素访问语义**：`pixel_at/set_pixel/pixels()/content_bounds()` 是**物理**口径（缓冲/编码视角）；逻辑口径用 `pixel_at_point()/content_bounds_logical()`。
8. **截图**：`capture` 输出的是物理分辨率 PNG（`scale=2` 的 1280×800 视口导出 2560×1600），协议回包带 `region` 与 `screen.scale` 便于反查。
9. **两通道同一默认密度**：未显式指定 `scale` 时，窗口后端取**窗口实际 DPI**（多显示器下即所在屏），
   无头后端取**系统显示缩放**（`shell::system_display_scale()`，Windows 查主显示器 DPI/96；其它平台 1.0）——
   内置通道的截图与桌面窗口默认同一像素密度，“截图里看着对不对”与“实机跑起来”不会因 DPI 分家。
   `--st-scale` / `ST_SCALE` 显式指定时两侧都完全接管（回归与复现）。

**验证**：`tests/raster_dpi_test.cpp` 覆盖逻辑/物理换算、整数与非整数 DPI、对齐边缘无灰边、发丝线物理宽度、字形墨水面积随 DPR² 增长、逻辑布局与 DPI 无关、运行时切换。

**运行期切换必须同步字形超采样**：字形位图的密度由 `TextRenderer` 的 `supersample`
（构造时取解析出的 DPI）决定，而它**不只是缓冲尺寸**——`Application::set_device_scale`
因此必须一并 `set_supersample(scale)`（后者同时清字形缓存，不会混用旧密度的位图）。
漏了这一步时，“启动即 2.0”与“启动 1.0 再切到 2.0”最终 `device_scale` 相同
但**渲染结果不同**：后者每像素只有一个采样点，大号字号的斜向/弧形边缘出现可见阶梯。
回归：`tests/text_glyph_integrity_test.cpp` 的 `app_runtime_dpi_switch_matches_startup_dpi`
走真实 `Application` 链路，要求两条到达路径**逐像素相同**。

### 4.2.1a 两条 DPI 路径（**语义相反**，2026-11-29 明确）

同一句“我收到新 scale 了”在两个场景里要的**结果相反**，所以是两个接口而不是一个
（并列声明在 `shell::Backend` 上，`shell.hpp` 里有对照表）：

| 入口 | 触发方 | 物理客户区 | UI 逻辑视口 | 观感 |
|---|---|---|---|---|
| `set_device_scale` | **应用自己**（DPI 按钮 / 设置面板） | **不变** | `物理 / 新scale` | 元素变大、**视野变小**（IDEA/VSCode 的 Ctrl+滚轮）|
| `apply_system_scale` | **桌面环境**（改系统缩放 / 拖到另一屏） | `逻辑 × 新scale` | **不变** | 一切都变大，布局不动 |

- **为何不能合成一个**：用户按 DPI 按钮时把窗口撑到屏幕外是错的；系统改了缩放却让
  窗口不变小是错的。Win32 后端早就是这个结构（`set_device_scale` 只重建缓冲，
  `WM_DPICHANGED` 里才 `SetWindowPos`），但那个区分只存在于注释里，于是 Linux 两端
  各自按自己的理解写了一遍——**三端语义曾各不相同**（X11/Wayland 把 `set_device_scale`
  写成了系统缩放，“页面缩放”这条在 Linux 上根本不存在）。
- **应用内档位是绝对倍率：不与系统缩放叠加**（用户 2026-11-29 口径）。应用调过
  `set_device_scale` 后，后端的 `apply_system_scale` **只记录不应用**——按钮写 2x，
  那就是 2x，而不是 `2 × 系统 1.25 = 2.5`。与 Win32 的 `explicit_scale` 同一条规则。
- **Wayland 的三个尺寸**（推导在 `platform_wayland.cpp::sync_buffers_to_client`）：
  `物理面积 A = 逻辑视口 U × device_scale`；协议铁等式 `缓冲 = surface-local × K`
  （K 只能整数）；所以 `K = max(1, round(max(系统缩放, d)))`、`缓冲 = L × K`
  （**不含页内缩放**）、`画布倍率 = K / zoom`、`set_window_geometry` 用 **surface-local**。
  历史实现错成 `缓冲 = (L × zoom) × K`，后果是物理面积随档位变 + 绘制写出缓冲边界（窗口秒退）。
- **验证**：`tools/linux_backend_parity_check.py`（两条路径的方向 + 不叠加，逐后端）、
  `tools/linux_dpi_popup_check.py`（主题弹窗内的缩放区 + 0.25 档点选 + **松手才生效**）；
  两套都做过**逆向验证**（把实现改回旧版必须变红）。
  实测报告：`docs/LINUX_BACKEND_PARITY_20261129.md`。

### 4.2.1b DPI 控件住在主题弹窗里（2026-11-29）

主题与缩放是同一件事的两半——“这套配色看起来多大”。旧形态是标题栏两个独立入口
（刷子弹色卡墙、文字弹 DPI 面板），用完一个要关掉再开另一个，两个浮层还会叠在一起。
现状：`ThemePanel` 上半是色卡墙（自绘拼色缩略图），下半是“显示缩放”区
（真控件：`Slider` + 9 个 `Button`，1.0～3.0、0.25 一档）。

**两条硬约束**（都是用户在真机上提出的，都不是“看起来更好”那类主观项）：

1. **松手才生效**。DPI 会重排整个界面，而滑杆自己也在重排范围内——`on_change` 里落地
   会让拇指追着布局跑（拖到一半布局变了、轨道变短、拇指相对位置又变），用户根本对不准
   目标。所以 `Slider` 分两道回调：`on_change` 只做**轻量预览**（数字/高亮），
   `on_commit`（松手）才真正落地。
2. **位置不因缩放而跳**。`ThemePanel` 的定位基准在**首次 `arrange` 时锁定**
   （`anchor_viewport_height_`），不跟随当前逻辑视口。因为页内缩放会改逻辑视口
   （物理 900×600 在 1.67x 下是 540×360，2.5x 下只剩 360×240），而色卡墙本身 258px 高——
   用实时视口算居中，每换一档就跳一次（实测首卡 y 从 239 跳到 439/539）。

**落地点是宿主契约（2026-11-30）**：缩放区选定后经
`HostFocus::host_set_device_scale` 落地——接线只在 `Application::start()` 一处，
应用把标题栏摆上去就有 DPI 控制。此前的形态是「组件抛 `on_scale_change`、应用写实现」，
而全仓只有 `gallery` 写了一份，其余应用（`gbcode`/`xiangqi`/`louyue`/`gebai_desktop`）
里同一个弹窗“有控件、拖了没反应”（用户报“大部分应用没有生效”）。
三个方法都默认降级（`supported=false` / `1.0` / `false`），因此离屏渲染与单测桩宿主
一行不用改；宿主不支持时控件置灰（而不是让用户白拖）。

**高度分配是这条组件的硬约束（2026-11-30 修）**：卡片只有一种合法分法——
`[上内边距][标题][色卡墙][呼吸位 k_scale_top_gap][缩放区][下内边距]`。
旧实现的 `scale_area()` 从**卡片底部倒推**一段高度，而那段高度里又含一个本应在上方的
`k_scale_top_gap`，于是色卡墙与缩放区之间**一分不剩**：标题“显示缩放”压在最后一行
色卡的名字上、分隔线穿进名字区。所以 `scale_section_height()`（缩放区自身高）与
`k_scale_top_gap`（呼吸位）**分别分配**，`scale_area()` 从色卡墙下沿往下算。

属性面：`ThemePanel` 开五个**只读**属性供验证工具观测自绘几何—— `panel`（卡片矩形）、
`card0`（首卡 y，弹窗位置代理）、`swatch_bottom`（色卡墙下沿）、`scale_top`（缩放区上沿）、
`scale`。色卡是自绘的、没有元素 id，不开这些口，“弹窗位置不动”与“两块不叠”
两条判据就没有观测点。

**验证**：`tests/ui_theme_picker_scale_test.cpp`（几何不重叠 + 宿主契约落地 +
回读实际值 + 不支持时置灰；两条主断言都做过逆向验证）；
真窗口档位精度与松手语义：`tools/linux_dpi_popup_check.py`。

> ⚠ 两个踩过的坑：① 快照里字段名是 **`props`**（不是 `properties`），写错就是永远读到空；
> ② 覆写 `readonly_property_names` 时，基类表（动画/交互态）与通用表
> （`kUniversalReadonlyNames`）**各漏一半**，必须两份合并——`with_universal_readonly`
> 只并入后者。

### 4.2.2 填充语义（血泪条款）

填充**必须隐式闭合每条子路径**（与 PostScript/SVG/TrueType 一致）。字体轮廓的 charstring 通常
**不含显式 `Close` 且首尾点不重合**，若只按"相邻点连边"构造扫描线边表，缺失的闭合边会让环绕数
永不归零 —— 填充一路向右溢出，字形糊成黑块（CJK 带「口」部首的字形最先暴露）。
`rasterize_polylines` 因此对每条折线补上 `last → first` 的闭合边（首尾重合时跳过）。

配套两条同样重要的语义：
- **覆盖率是带符号量**（非零环绕：顺 +、逆 −，孔洞处累加为 0）。画布侧以 **绝对值** 作为不透明度，
  否则逆时针轮廓整片丢失（圆角矩形、阴影、字形全部中招）。
- **孔洞靠轮廓方向相反实现**：外轮廓与内轮廓方向相反时中间镂空；同向则填实（符合规范）。

> **历史遗迹已清理（2026 重构）**：上述「取绝对值」语义刚落地前，`blend_coverage_row` 一度只吃
> **正绕向**覆盖率，于是 `feedback` / `overlay` / `table` / `file_dialog` 等组件各自抄了一份
> `oriented(path)`（按扁平化折线反转重建）。画布侧统一为 `std::abs(coverage)` 后，该归一层已退化为
> **恒等变换**，却仍在每次填充里白跑一遍路径扁平化 + 反转重建。这些逐字副本已随
> `src/ui/components/components_internal.hpp` 的收敛一并删除。

回归测试：`tests/raster_fill_test.cpp`（开口三角形补闭合边、嵌套轮廓留孔、逆时针轮廓可见、
CJK 多轮廓字形不糊块、Latin/CJK 带孔字形墨迹占比上限）。

### 4.2.3 覆盖率运行段（性能与正确性同源）

早期实现是“每行一块 `float coverage[宽]`，四个子采样各自把区间内**每个像素**加一遍”。
一个 460×150 的圆角卡片因此要做 ~55 万次浮点累加，而其中绝大多数是在重算“这里就是满覆盖”。
现在改成：

1. **逐行收集运行段**（每个子采样把交叉点成对转成带符号区间，权重 1/4）；
2. **扫描线合并**（事件 + 累加权重，O(n log n)）把重叠段并成互不重叠的段——正负相加即孔洞，
   与逐像素累加的语义**逐位等价**；
3. **按段混合**：满覆盖整段走 SIMD 行混合，只对端点像素按小数比例单独混合。

带来的不只是速度：**旧实现在描边（每个线段四边形 + 顶点圆，方向不一致）上会错误抵消**，
图标会出现“缺了半截弧线”的缺口；运行段合并后图形完整。实测同一帧：

| 绘制项 | 优化前 | 优化后（单层阴影） | 优化后（两层阴影 + 令牌打磨） |
|---|---|---|---|
| 一帧全量重绘（画廊 1280×800） | 63.2 ms | 8.5 ms | **12.0 ms** |
| 圆角卡片填充（460×150 ×27） | 10.12 ms | 0.60 ms | 0.61 ms |
| 描边 ×44（图标/边框） | 7.33 ms | 3.47 ms | 3.53 ms |
| 卡片投影 ×16（两层） | 10.05 ms（×8 单层） | 2.99 ms（×8 单层） | 6.43 ms（16 次调用） |
| 文本 ×62 | 1.05 ms | 0.98 ms | 1.06 ms |
| 清屏（1M 像素，作为机器基准） | 0.19 ms | 0.16 ms | 0.22 ms |

> 最后一列是**有意付出的代价**：多一层环境光让每张卡片多一次合成（一帧 +3.5 ms），
> 换来的是“卡片真的浮起来”而不是“白底 + 一道灰边”（见 §4.2.5）。
> 12 ms 仍然是全量重绘 1280×800 的成本；实际应用只重绘脏区。
> 这个代价试过用 SIMD 挣回来，**失败了**：变 alpha 的向量化合成比逐像素查表慢 1.76 倍
> （同会话交替测量 7.5 vs 13.1 ms）——“α 只有 256 种取值 + 表在 L1”这个先验比向量宽度值钱。

关键手法（按收益排序）：① 覆盖率用运行段而非逐像素数组；② 阴影遮罩按几何参数缓存
（形状+模糊与画布内容无关，同尺寸卡片每帧重算纯属浪费）；③ 逐像素查表代替算术
（遮罩→α→预乘色的 256 项表）；④ `/255` 换乘法-移位（x86 整数除法是几十个周期，而逐像素最多 4 处）；
⑤ 预乘颜色提到循环外；⑥ 描边只对**真的需要补角**的顶点补圆（平滑折线的相邻段夹角只有几度）。

护栏：`tests/raster_bench_test.cpp`（四类典型负载的 ms/项上界，并打印相对于“清屏”的倍数）；
回归：`tests/raster_fill_test.cpp` / `raster_dpi_test.cpp` / `ui_toggle_test.cpp`（单像素级焦点环比对）。

**焦点环的几何契约（一道环）**：环**盖住控件自己的描边**，而不是从描边外再起一道。
控件 border 占 `[R-bw, R]`（环填充向内），而环若从 `R` 往外画，两者就是两条
**相邻但不同色**的带子——读起来是“边框外面又套了一圈框”。`paint_focus_ring` 因此
从 `R-bw` 起画、环宽取 `max(focus_width, border_width)`：有描边的控件看到一道加粗的环，
无描边的控件看到一道完整的外环，两种形态都只有**一道**的宽度。
（此前按钮是第三种写法——环在内部缩进 2px，不透明底上看着像“按钮里又有个小框”；
现已统一到共用助手。回归：`tests/ui_button_center_test.cpp` 的
`button_focus_ring_covers_its_own_border` 用**连通段宽度**判定。）

**窗口控制按钮（标题栏右端）的悬停/按下契约**：

| 项 | 契约 | 为什么 |
|---|---|---|
| 悬停块形状 | 横向贴满按钮、**纵向各缩 4**（块高 32） | 与栏同高会与栏的上下分界线贴死，看着像“栏被切了一刀”；32 正是系统标题栏的按钮高度 |
| 普通按钮悬停底 | **不透明铺**一档中性色（按底色亮度选反差最大、方向正确的那一档） | 旧写法是 `surface_pressed.with_alpha_f(0.10)` 罩层，而栏底 `surface_alt` 本就不透明——**alpha 罩层不产生任何差异**（实测只差 1/255，对比度 **1.0055**，等于悬停完全没有反馈） |
| 关闭按钮悬停 | **实心 `danger` 底 + `on_primary` 字形** | 全窗唯一不可逆动作。旧写法的半透明红实测只到 1.0564（“一抹淡红”）；实心后 **2.1066**，且不依赖底色亮度（深色主题同样成立） |
| 标题栏自身的按下态 | **关闭**（`set_hover_effect({.enabled=false})`） | `pressed_` 会在鼠标按在栏上**任何位置**时置位，而栏底是整体底色——实测按住拖动时整条栏从 `#EDEDF2` 变 `#DADADF`，像窗框闪了一下 |

> 普通按钮的悬停对比度**结构上不可能很高**：栏底 `surface_alt`（#EDEDF2）已在灰阶浅端，
> 中性色叠上去最多只有 **1.067**（主题自己对“看得见”的门槛是 1.35）；
> 系统自己也靠**大块面积**而不是高对比度传达 hover。真正能过门槛的是**色相变化**——
> 这就是为什么关闭按钮要做实心红。
>
> 回归：`tests/ui_title_bar_test.cpp` 的 `title_bar_control_button_states_are_visible`、
> `title_bar_control_hover_block_is_inset_vertically`、
> `title_bar_press_does_not_darken_the_whole_bar`（三条均做过逆向验证）。

### 4.2.4 视觉令牌的可验证契约（对比度 / 层次 / 阴影分层）

颜色是唯一无法靠代码审查发现的领域：`#94A3B8` 与 `#64748B` 在 diff 里看不出差别，
而前者在白底上只有 2.6:1——11px 的导航标题与版本号直接“看不清”。因此把“好看”拆成
可断言的量（`tests/ui_theme_test.cpp` + `tests/math_color_test.cpp`）：

| 断言 | 口径 | 目的 |
|---|---|---|
| 正文三级文字在 bg/surface/surface_alt 上的对比度 | 正文 4.5:1、辅助小字 4.0:1 | 改调色板越线立刻红灯 |
| 语义色（primary/danger/success）在卡片面上 | ≥ 4.5:1（橙色按大字级 3:1） | “带色文字/图标”可读 |
| `on_primary` 在 `primary` 实底上、`primary` 在 `primary_soft` 上 | ≥ 4.5:1 | 按钮两种变体的文字可读 |
| 控件描边在 `surface` 上 | ≥ 1.35:1（浅色）/ 1.35:1（深色） | 输入框“看得出是个控件” |
| 文字三级的**单调性与间距** | 相邻两级对比度比 ≥ 1.08 | 层次不是名义上的（改色容易把三级挤成一坨） |
| 阴影三档**两层俱在**且单调递增 | 环境层 blur > 关键层、单层不透明度 ≤ 16% | 只有关键层 = 灰边，只有环境层 = 一坨雾 |
| 焦点环合成到各底色后 | ≥ 1.35:1 | 键盘可达性的唯一线索看得见 |
| 尺度令牌成阶梯 | 间距/圆角/字号/控件高度单调 | 否则布局出现“差 1px”的脏边 |
| **终端 16 色 ANSI 各自对终端底色** | ≥ 4.5:1（灰阶轴两档豁免） | 终端色板是**协议固定语义**，不能只验“界面色” |
| **卡片边框保留令牌透明度** | 边框 alpha **必须 < 255**、且 ≤ `border` 令牌自身的 alpha；亮色比暗色更淡；合成后 1.08~3.0:1 | 拦住“半透明令牌被悄悄变成实色”（实测曾把暗色边框渲染成纯白、13.09:1） |
| **每套内置主题的 `surface_raised` 比 `surface` 亮** | 整数通道和单调 | 弹层靠“抬升面更亮”浮起来；移植的歌白主题里 `ink` 本来是反的 |

#### 内置主题库（移植自歌白）

`include/st/ui/style/builtin_themes.hpp` + `src/ui/style/themes/*.json`（编译期嵌入）。
8 套主题随二进制分发，`--st-theme <名字>` 即可切换；`light`/`dark` 也能走同一入口。

> **默认两档（`light`/`dark`）本身就是亚克力质感**：色相取歌白
> `themes/acrylic.css`，明度按霜天的最小可辨拉开（见 §8）。
> 因此不再单独提供 `acrylic` 主题——那会与默认两档形成两套几乎重叠的深色主题（实测 32 个
> 颜色 token 里只有 10 个相同），用户在 `dark` 与 `acrylic` 之间无法判断该选哪个。

| 主题 | 基准 | 观感 |
|---|---|---|
| `nebula` | dark | 青绿主色 + 紫色辅色，**主按钮渐变** + 弹层辉光，最大圆角与最强玻璃 |
| `cny` | dark | 丝绒红底 + 中国红 + 鎏金 |
| `cyberpunk` | dark | 近黑紫底 + 霓虹粉×青双主色，小圆角 |
| `ink` | light | 宣纸暖白 + 墨黑 + 朱砂（唯一固定亮色） |
| `matrix` | dark | 纯黑 + 荧光绿单色，圆角归零 |
| `qinhan` | dark | 玄漆 + 朱砂 + 鎏金 + 石青 |
| `synthwave` | dark | 紫底 + 粉×青，80 年代霓虹 |
| `tokyo-night` | dark | 深蓝紫 + 紫蓝，程序员配色 |

**三处刻意偏离歌白原始值**（数据本身不够用，每处都有理由）：

1. **`surface_raised` 重算**：歌白的 `--bg-elev-2` 语义是“第二层面板”，
   不一定比 `--bg-elev` 亮（`ink` 就是反的：`#faf7ef` → `#f1ece0`）。
   霜天的抬升面必须更亮（弹层压过背后内容），所以按明暗向白混合重算（8%~45%）。
   比例要克制：暗色底上向白太多会把卡面拉成中灰，在深紫/深蓝底上**显得发脏**。
2. **`colors.shadow` 取中性深色，不取主题的影色**：歌白的 `--shadow-md` 在
   `cyberpunk`/`synthwave` 里带霓虹色，那是多层 `box-shadow` 里充当“发光”的一层；
   而霜天的 `colors.shadow` 是**投影基色**，被每张卡片直接消费——拿霓虹色当投影
   的结果是“每张卡片都在发光”，整个界面很吵（实测）。
   映射到 `shadow_strength` 才是“强不强”这个可调维度。
3. **毛玻璃 tint**：歌白只有 `saturate()`，霜天没有饱和度概念，用不透明度近似，
   并按明暗取 0.88 / 0.82（弹层能否浮起的关键，见 §8 的主题取值说明）。

主题的**稀疏覆盖**格式（`theme_io.hpp`）使这些偏离可以逐项表达，
也让用户可以“选一套主题再用 `--st-theme-file` 微调”。

**两个名字枚举口径，各管一件事**（`builtin_themes.hpp`）：

| 入口 | 次序 | 用在 |
|---|---|---|
| `builtin_theme_names()` | 字母序 | `--list-themes` 等程序化枚举（要稳定、可断言） |
| `builtin_theme_names_by_popularity()` | 常用性 | 主题选择器的色卡墙（要“默认项第一眼看到”） |

色卡墙是 5 列 × 2 行，按 `names_` 先后填格，所以字母序会把 `light`/`dark` 挤到
第 5、第 6 位（`cny`/`cyberpunk`/`ink`/`matrix` 占满第一行左半边）——
而绝大多数人只在这两档之间切。常用性序：

`light` → `dark` → `ink` → `tokyo-night` → `nebula` → `qinhan` → `cny` → `cyberpunk`
→ `matrix` → `synthwave`（默认两档 → 中性/通用 → 强风格化）。

两个口径**共用一份集合**：优先级表只表达次序，集合仍由 `builtin_theme_names()` 唯一决定，
未登记的名字按字母序接在末尾（新增主题不会从选择器里消失）。这条保底规则的可测形式是
`sort_theme_names_by_popularity(names)`——它接受任意名字表，所以测试能传一个
“表里没有的名字”进来真验一遍（直接在真实主题集上验是无效的：表恰好覆盖全部 10 个名字，
尾部那段循环什么也不加）。

#### 当前主题的**唯一真相**与它怎么传到选择器

主题选择器要在一个色卡墙上打勾，而它**不能自己猜**当前是哪套——构造时它还没上树，
拿不到 `context.theme`。所以走一条单向数据流：

| 环节 | 负责什么 |
|---|---|
| `Application::compose_theme_with` | 在**合成的最终产物**上写 `Theme::set_name()`（内置名 > 模式名） |
| `UiRoot::apply_theme_tree` | 把 `Theme` 逐元素派发（它是主题变更到达组件的**唯一**路径） |
| `TitleBar::apply_theme` | 把 `theme.name()` 转给内嵌的 `ThemePicker::set_current()` |
| `ThemePicker::set_current` | **同值早退**，然后才 `mark_dirty`（它每帧被调一次） |

三条容易写错的地方：

1. **名字要在“合成产物”上写**，不能靠 `Theme::light()/dark()` 自带的那一份：
   `builtin_theme()` 返回它们，而真正生效的是 `compose_theme_with()` 里**又叠了
   主题文件与运行期覆盖**的那个对象——那张的 `name_` 以前没人写，恒为 `light`。
   受害面不止选择器：控制通道 `theme` 的 `name` 与 `CodeEditor` 的主题快照都读它。
2. **同步挂在 `apply_theme`**，不要在 `Application` 里逐个找“哪些组件依赖主题名”——
   后者漏一个就静默不一致，而且新组件默认就会被漏。
3. **“每帧同步”必须同值逃逸**：`apply_theme` 是每帧跑的，不早退就是每帧沿祖先链
   `mark_dirty`（功能正常、CPU 烧着，属最难发现的一类退化）。

#### 渐变背景与辉光（主题特色的载体）

纯色调色板无法表达“极光/霓虹/品牌渐变”这类特色。为此补充两个令牌：

| 能力 | 入口 | 用在哪里 |
|---|---|---|
| **渐变背景** | `Style::background_gradient` + `gradient_opacity` | 主按钮（`primary`→`accent` 的 135° 斜向） |
| **辉光** | `Palette::shadow_glow` + `Metrics::shadow_glow_strength` | 弹层（`paint_raised_surface`，在阴影之外） |

三个必须知道的约束：

1. **渐变几何是 0~1 归一化**（相对元素框），由 `paint_box` 映射到实际 `box`。
   因为 `apply_theme` 跑在**布局之前**（那时 `bounds_` 为空），存绝对坐标会随窗口缩放错位。
   而光栅器要的是绝对坐标（`canvas.cpp` 按 `(p - from) / (to - from)` 算 `t`）——映射那一步是这个差异的桥。
1.5 **渐变槽是间接持有**（`std::shared_ptr<const raster::Gradient>`，2026-11-23）：
   `Gradient` 内含 `std::array<Color, 256> lut_` = 1024 字节查表，内联持有会让
   **每个** UI 元素白背 1080 字节（实测 `sizeof(Style)` 的 83%、`sizeof(Element)` 的 67%），
   而全仓设过渐变的元素只有主按钮/页面底那几处。改成指针后
   `sizeof(Style)` 1304 → 240、`sizeof(Element)` 1632 → 560。
   与 `raster::Paint::gradient_` 同一口径（两个同类型字段持有方式不同是纯粹的一致性债务）；
   `const` 让“渐变是不可变值”成为编译期保证，`shared_ptr`（而非 `unique_ptr`）是因为
   `Style` 必须可拷贝（`RenderExtras::animated_style`、`style() = style` 都拷贝它）。
   写侧统一走两个入口，**语义不同不可互换**：
   `set_gradient_background(fill, fallback)` = 把渐变底整体立起来（含回退色、重置 `gradient_opacity = 1`）；
   `set_background_gradient(gradient)` = 只换渐变本体（不碰回退色与 `gradient_opacity`）。
2. **悬停/按下的明度偏移必须同时作用于渐变**：否则主按钮悬浮时“没反应”
   （渐变分支不看 `background`，而提亮/压暗改的正是 `background`）。
3. **`gradient_opacity == 0` 等于“没设渐变”**：必须退回纯色底，
   否则会出现“整块底不见了”（实测：一个该露纯色底的场景露出了页面背景）。

辉光只在主题提供了 `shadow_glow` 且强度 > 0 时绘制——绝大多数主题零开销。

#### 半透明令牌的两种“调淡”写法：`scale_alpha` 与 `with_alpha_f`
`math::Color` 提供两个易混的接口，**源色自带 alpha 时二者完全不同**：

| 接口 | 语义 | `border`（暗色 `rgba(255,255,255,59)`）上调用 |
|---|---|---|
| `scale_alpha(f)` | **乘**：`a = a * f` | `0.5` → alpha 30（保持“半透明”） |
| `with_alpha_f(f)` | **覆盖**：`a = f * 255` | `0.5` → alpha 128（变成“实色”） |

`border` / `border_strong` / `border_subtle` 三个令牌**自带半透明 alpha**
（亚克力口径：它们是一道“叠在任意底色上强度一致”的白光/黑光）。因此在它们上调淡
**只能用 `scale_alpha`**；用 `with_alpha_f(1.0)` 会把 alpha 覆盖成 255 ⇒ 不透明实边。

实测代价（2026-10-27）：`Card::apply_theme` 写的是
`border.with_alpha_f(Dark ? 1.0 : 0.55)`，看上去是两个倍率，实际是“暗色=全不透明、亮色=55% 黑”。
结果暗色卡片得到**纯白 255 的 1px 边框**（对卡底 **13.09:1**，一屏 8 张卡片就是 8 圈刺眼白线），
亮色得到 `#717172` 的脏边（4.2:1）——而注释里写的是“浅色下淡到几乎看不见”。
修复后：暗色 1.89:1 / 亮色 1.54:1，**四边极差从 6.77 降到 0.39**。

#### `TerminalPalette`：为什么终端色板独立于 `Palette`

终端要的是「一块屏幕」的观感——底色/前景/光标自成一套，且 **16 个 ANSI 标准色必须成组上下标**。
ANSI 色是**协议固定语义**（`31` 永远是红、`93` 永远是亮黄，程序按它们选色），
但它的**明度必须跟终端底色走**：一套写死的调色板不可能同时适配亮底与暗底。

实测代价（用户报「亮色主题高亮看不清」）：旧实现写死一套**深底**调色板（xterm 默认值），
放到亮色终端底 `#DDDDE4` 上：

| 颜色 | 浅底对比度 | |
|---|---|---|
| 亮黄 `#E5E510` | **1.00** | 与底色毫无差别（`git diff` 的加粗高亮靠它） |
| 亮白 `#E5E5E5` | **1.07** | 同上 |
| 亮绿 `#23D18B` | **1.47** | 同上 |
| 青 `#11A8CD` | 2.07 | 偏弱 |

16 色里 **12 色低于 3:1**。因此亮/暗各自成表，**每色对它当属的主题底色 ≥4.5:1**
（`tests/ui_terminal_palette_test.cpp`；对比度用 `st::math::contrast_ratio` ——
**与主题自检同一份实现**，不让“代码造的色”与“测试量的色”各自漂移）。

终端底色也**不借用** `surface_sunken`：后者是通用凹槽语义（输入框/代码底共用），
亮色下发灰、暗色下奇黑；终端自己给（亮 `#FFFFFF` / 暗 `#0C0C0C`）。

#### `Surface::Sunken` 的落地范围：输入类控件

`Input` / `TextArea` 的底色是 `surface_sunken`（凹槽），而**不是** `surface`（面板）。
这两档在暗色下实测是 `(13,13,16)` vs `(30,30,36)`；若输入框错用面板色，它与卡片底
**完全同色（对比 1.000:1）**，只能靠 1px 描边“看得出是个控件”，而描边本身又极淡
（`border` 23% 白）——整个表单在视觉上“塌”进卡片里，没有可点击物的体积感。
修复后输入框↔卡片底在暗/亮下分别是 **1.170 / 1.307**。

区分的依据是**语义**而不是深浅：`Sunken` = 凹进去的控件（输入/代码块，两模式各自取更沉的方向），
`Content` = 阅读面（编辑器/终端/预览，两模式取**不同**的 token，理由见 `Surface` 枚举注释）。
禁用态的输入框用 `surface_alt`——“不可交互”不是凹槽，反而要浮起来一档。

另备一条外围约束：色板可以换，**色相语义不能漂**（红仍是红），
否则 `git diff` 的加删色会变得反直觉（同一测试文件里断言）。

### 4.2.5 阴影：为什么要两层，以及一个颜色字面量的陷阱

单层高斯投影在浅底上会被读成一条“灰边”——真实光照是近处紧、远处散的**叠加**。
`Shadow` 因此提供第二层（`color2/blur2/offset2_y`），`shadow_sm/md/lg` 给出
“关键层 + 环境层”的参数（浅底上总不透明度 ≤ 20%）；`Element::paint_box` 先画环境层再画关键层
（顺序反了会被大层盖住）。遮罩按几何参数缓存，多一层只多一次查表合成（0.37 → 0.55 ms/张）。

同一节记一个**颜色字面量陷阱**（实测让深色主题卡片发光）：
`Color::from_hex` 靠“数值 > 0xFFFFFF”区分 `0xRRGGBB` 与 `0xRRGGBBAA`，
于是 `0x0000008C`（想写“黑 55%”）被读成 `0x00008C` = **纯蓝、不透明**。
对策是在 API 上消除歧义：新增 `Color::from_rgba_hex`（恒读 8 位），
设计令牌统一走它；并用测试把两种函数的差异钉在案（`color_from_hex_ambiguity_is_documented_behavior`）。

#### 内阴影（`Shadow::inset`）：为何不用 `draw_shadow`

凹槽（输入框/代码块）需要“被压进去”的**光影方向**，而换底色（`Surface::Sunken`）
只能表达“这块比周围深”，表达不了方向。`Shadow::inset` 补上这一层。

**实现不用 `draw_shadow`**，因为它画的遮罩是「**矩形内满强度**、矩形外只有 blur 宽的衰减带」
（实测剖面见 `tools/draw_shadow_profile_probe.cpp`：矩形内恒定 3.1，边缘 4~6px 内降到 0）。
把矩形放进框内 ⇒ 整块都吃满阴影，得到的是“换了个更深的底色”；把矩形外扩也不行——
衰减带只有 blur 宽，而框宽几百像素，中心永远落在矩形内。

正确形状与 CSS `inset box-shadow` 同构：**四条线性渐变带**，每条从框边的
`shadow.color` 渐变到框内 `blur × 2` 处的透明，四条用 `push_clip_rounded_rect` 收齐四角。
`offset_x/offset_y` 不移动几何，而是**偏置四条带的过渡长度**（正偏移那侧变窄 = 受光）。

实测（框 200×100、暗色）：上内缘 13.2 → **10.1**，框内深处 13.2 → **13.2**（不变），
框外不变。三条一起断言才是判据——只说“上内缘变暗”的话，把整块涂暗的实现也能通过。

浓度是**令牌**而不是常量：`Metrics::sunken_shadow / sunken_shadow_blur`，
暗色比亮色强（亮色 15% 黑、暗色 26% 黑）——暗底上同样的 alpha 读不出方向。

#### 缓动曲线是令牌（`motion_ease_out_power`）

`motion_fast/normal/slow` 原先只管**时长**，曲线则分别写在 `toggle.cpp` 与
`tabs.cpp` 各自的私有 `ease_out` 里（都是 `1-(1-t)³`）。两个后果：

- **换不掉**：想要"更沉一点"得改所有组件。而时长与曲线是**两个独立旋钮**——
  同样 180ms，线性是"机械跳过去"、缓出是"滑过去"、缓出再慢是"拖泥带水"。
- **会漂**：两份实现只要有一处被调成 `²` 或 `⁴`，两个控件的节奏就不一致。

现在曲线收进 `Metrics::motion_ease_out_power`，组件统一走 `st::ui::ease_out(theme, t)`。
幂次的手感：

| power | 手感 |
|---|---|
| 2 | 收得早，尾部拖沓（小控件会显得"糯"） |
| **3（默认）** | 起步快、收尾干净——120~180ms 短动效的标准手感 |
| 4~5 | 冲得更猛、尾部更长（适合位移大的变换，如抽屉/弹层） |

同一个 `t=0.25` 处三档的进度：**0.2500 / 0.5781 / 0.7627**。

两条实现细节都有代价支撑：`ease_out` 把输入**夹到 [0,1]**（动画首尾会给出 `−1e-7`
这类值，而 `pow(负数, 非整数次)` 是 NaN，NaN 混进布局会变成"元素凭空消失"）；
`power <= 0` **退化成线性**而不是返回 0（后者会让动画卡在起点不动）。

### 4.2.6 主题何时重跑：只三处，不再每帧

**2026-11-23 起重构：`apply_theme` 不再每帧对每个元素跑。** 旧实现在 `UiRoot::layout()`
里**无条件整树**调 `refresh_theme`，而 `paint()` 第一行就是 `layout()` ⇒ 每帧×每元素重算。

由此链出一条**补偿的正反馈**（本次切断的就是这个）：

```
每帧重算 → 组件 apply_theme 把 style_ 重置成主题值 → 调用方的显式声明被吃掉
         → 只好在 RenderExtras 里存存档回放 → 存档又被重算改写 → 再存原始值
```

实测代价：2026-11-19 一天之内 `RenderExtras` 涨了 8 个 `_override`/`_declared` 字段；
其中 `top_highlight_base_alpha` 是“补偿的二次方”（存档被自己改写 ⇒ 再存一份原始强度）。

**现在的语义（三选一即重算一个元素）**：

| 触发条件 | 机制 |
|---|---|
| 主题内容变了（换肤 / `theme.set` / 字号缩放） | `UiRoot::set_theme` 递增 `theme_version_`；元素 `applied_theme_version_ != theme_version_` |
| 元素首次上树 / 从别的树搬来 | `applied_theme_version_ == 0`（摘除时由 `reset_applied_theme_version()` 清回 0） |
| 元素自己的**样式输入**变了 | setter 调 `request_theme_refresh()`；`UiRoot` 遍历时消费 |

不用 `Theme::operator==` 判“内容变了”：`Theme` 有 30+ 颜色 + 30+ 尺度 + 字符串 + 可选渐变，
逐字段比一遍比直接重算还慢，且**漏一个字段 = 换肤静默不生效**——那正是本次要消灭的缺陷。

**第三条是本次最容易被漏掉的**：全仓有 31 处 setter 只改成员（`shadow_level_`/`size_`/`tone_`）
再标脏，靠下一帧的 `apply_theme` 把成员翻译成 `style_`。取消每帧重算后这条隐式通道断了，
不补 `request_theme_refresh()` 就会“设了参数、`get` 回读对、画面不变”——
**比原问题更难查**。所以它不靠“改代码时记得”，而由
`tests/ui_theme_input_setter_contract_test.cpp`（源码扫描）机械拦住。

**组件侧纪律不变，但理由变了**：`measure`/`paint_content` 仍必须用 `context.theme` 现取色
（`Tabs`/`Button`/`Input` 均如此）——那是**每帧都跑**的路径，不能依赖 `apply_theme` 的产物。
依赖 `apply_theme` 一次性写入的字段（如 `Card` 的 `style_.shadow`）现在只在上述三处更新。

### 4.2.7 换行布局（`Style::wrap`）与“宽度何时确定”

行容器设 `wrap` 后按可用宽换行：

- **尺寸**：宽度取最宽的一行、高度取各行高之和 + 行间隙（而不是“全部子节点累加”与“最高一行”）；
- **排布**：先分行（每行能装下多少），再逐行放；**行高由行内最高的子元素决定**，
  行内 `Align::Center/End` 相对**行高**对齐（不是相对容器高）。
- **无宽度上界时退化为单行**：没有上界就永远装得下，强行分行会把内容排成每行一个。

这里有一个值得记住的**时序陷阱**：换行结果取决于可用宽，而可用宽在 `measure` 阶段未必已知——
父容器若是行方向，它给子节点的是**无宽度约束**（Flex 的 shrink-to-fit 语义）。
于是 `wrap` 容器会把“宽度未定”误判成“宽度无限”，算出单行高度。
因此 `ScrollView::arrange` 在宽度确定后用**实际内容宽重测一次**内容。
两个现象（只显示一行 / 只显示两行）根因不同，先后踩了两次（缺陷表 42、43）。

**声明式入口**：`dsl::BoxProps::wrap`（`row(c, {.wrap = true}, …)`）。
给了 `wrap` 就**不要写死高度**——折行后的第二行会溢出到容器的兄弟元素上
（实测：gbcode git 左栏 4 个标签在 226px 里折成两行，写死 `height=34` 时第二行叠在分支列表上）。
高度交给内容自适应。

#### `Divider` 的量法：铺满“有上界”的那个方向

`Constraints` 的两个字段在两种父容器下的组合不同（这正是“分不清就量出 1e9”的根源）：

| 父容器 | `max_width` | `max_height` |
|---|---|---|
| 列（主轴纵、交叉轴横） | 内容宽（**有限**） | `kUnbounded` |
| 行（主轴横、交叉轴纵） | `kUnbounded` | 内容高（**有限**） |

因此规则只有一条：**有上界的方向铺满，另一个方向固定线厚**。

- 列里的水平线 → 横向铺满（分隔两块上下内容），高 = `kLineThickness`；
- 行里的竖线（`Divider(true)`）→ 纵向铺满，宽 = `kLineThickness`；
- **行里的水平线** → 横向无上界 ⇒ 退到线厚；纵向有内容高，`align_items: Stretch`
  会把它拉到整行高 ⇒ **视觉上就是一道竖向分隔**（这是“行里想要一个分隔符”的正确结果，
  对应 CSS 的 `border-left`）。

不能让量法直接取 `constraints.max_width`（旧实现）：行给子元素的交叉轴上界是
`kUnbounded`（**1e9**），一条水平线进工具行就量出 1e9，父行把整行撑爆——线后面每个
兄弟的 `x` 变成 1e9、2e9……（每过一个分隔线翻一倍），而线的 `bounds` “看着就是这个数”。
也不能用 `fill_width`：它在上界无界时会退到 `available_*`，那正是行主轴空间的全部。
语义是“**无上界就不参与主轴竞争**”。回归：`divider_in_row_*` / `vertical_divider_in_row_*`。

### 4.2.8 绘制剖析（默认关闭，不挂即零开销）

`raster::PaintProfiler` 按原语分类（清屏/矩形/圆角/路径/描边/阴影/位图/裁剪遮罩/文本）统计
调用次数、覆盖像素与累计耗时，由 `ST_PAINT_PROFILE=1` 挂到帧缓冲画布上，
经 `Application::paint_profile()` 取用（画廊 `--bench` 直接打印分解）。

存在的理由：**“一帧 30ms”本身不指向任何行动**——是阴影、文字还是渐变，只能靠分解看。
本次优化的每一步都先由它定位再动手（第一批数据直接推翻了我的直觉：以为卡在文字，实际 70% 在阴影与圆角）。

### 4.2.8.1 增量重绘（损坏区机制）

每帧不再无条件清屏 + 全树重绘：元素级变更（`mark_dirty`/动画续帧）把自己的
`bounds + 绘制外扩（paint_margin）`上报到所在树的根；`UiRoot::paint_frame` 帧首
收集后：

- **软件画布**（可直接寻址）：清损坏区 → 推裁剪 → **绘制整树**——`Element::paint`
  的按裁剪域剔除（与视口剔除同一机制）把越界分支 O(1) 跳过，留下的恰好是
  “与损坏区相交的全部元素”，z 序天然正确（单测：局部帧与全量帧**逐像素一致**）；
- **保守回落**：画布不支持局部（GPU，整帧仅 ~1ms）/ 布局重排（会挪动任意兄弟）/
  损坏区为空或超视口 55% → 整帧（语义与旧路径完全一致）。

**移除子树也必须上报损坏区**（不是“保守回落”能盖住的情形）。`mark_layout_dirty`
刻意**不报** damage——它的理由（重排会挑动兄弟，窄脏区盖不住）对“位置变了”成立，
但对“**这里曾经有东西、现在没了**”不成立：那种情况下**没有任何存活元素**会为腾空
的区域负责，旧像素原封不动留在后备缓冲里。现象是**属性面与 `tree` 全对，只有像素错**
（切页签后内容区显示上一页），很容易被误当成重组器没移除旧元素。

因此 `Element::remove_child` / `clear_children` 在摘除前先登记
`record_damage_rect(子树原 bounds)`（必须在摘除**之前**：摘下后子树可能被
`retire_subtree` 当场释放）。**判据不能是“铺一层不透明底色”或“切页时 `mark_dirty_all`”**
——那只是把缺陷推给“必须有东西盖着”，换个透明底的页就重现；
正确判据是 `tests/ui_damage_test.cpp` 的“局部帧与全量帧逐像素一致”。

实测（gallery 2×DPI 软件）：悬停过渡帧 paint **38 ms → 1.86 ms**。可观测：
`metrics.partial_frame` 与 `metrics.dirty_rect`；控制通道路径（`set`/`invoke`/输入）
已从“每次都整帧”收敛到损坏区驱动（元素未标脏时仍回落整帧兜底）。

### 4.2.9 渲染后端：GPU 首选、软件兜底

两条实现、**一个接口**。UI/文本/组件层只认 `raster::Surface`，不知道这一帧是谁画的：

| 实现 | 定位 | 状态 |
|---|---|---|
| `raster::Canvas` | 软件光栅器。**语义真相源**：无 GPU、无显示服务、非支持平台 100% 可用；回归测试以它为准 | 完整 |
| `raster::gpu::GpuCanvas` | D3D11（硬件 → WARP 回退）。默认首选 | 设备层 + 离屏渲染 + 回读已落地；绘制原语在后续里程碑 |

**接口粒度的取舍**（2026-10 结构优化轮）：`Surface` 的纯虚里，绘制/裁剪/像素回读
**都保留在同一个接口**上——按消费侧证据，纯绘制调用 91 处、像素回读 7 处、裁剪 31 处，
像素与裁剪本来就被几乎所有路径用到，拆成多个接口只会增加间接层且要求实现者满足全部组合。

唯一被收紧的是 `blend_coverage_bitmap`：它原先既是纯虚、又要 GPU 侧为它维护一套
`MaskCacheEntry` 纹理缓存（**由 CPU 数据结构定义的机制**），与本节「接口只放两边都能做的
原语」自相矛盾。现改为：新增两个**逐行**原语（两侧天然都做得到），
`blend_coverage_bitmap` 变成**非纯虚默认实现**（按行驱动那两个原语），
后端**可以**覆写走更快的整块路径，但不再被要求实现 CPU 的内部机制。

四条设计约束（都是有代价的选择，写下来免得以后被无意破坏）：

1. **接口只放“两边都能做”的原语**。`Surface` 上有 `fill_rect`/`fill_path`/`stroke_path`/`draw_shadow`/
   `blend_coverage_bitmap`/裁剪/像素读回；而“按覆盖率运行段混合一行”这类
   **软件内部机制留在 `Canvas` 上**——把它放到接口上会逼 GPU 实现去模拟 CPU 的数据结构。
2. **文字走接口原语**（`blend_coverage_bitmap`），不直调软件的按行混合 API。
   字形渲染产出的就是覆盖率位图，而这是 CPU 与 GPU 都能做的语义（软件逐行混合、
   GPU 上传成 A8 纹理贴四边形）。若让文字依赖软件内部 API，GPU 路径就没法画字——
   而文字是界面里最常见的原语。
3. **运行时探测，不产生链接期依赖**：GPU 库由平台层 `LoadLibrary` 动态加载
   （`d3d11.dll` / `d3dcompiler_47.dll`），与窗口后端同一口径。没显卡/没驱动的机器
   照常构建与运行（自动落软件），而不是链接期就挂。
4. **无显示服务也能用 GPU**：设备与窗口无关。硬件不行还有 **WARP**（微软的 GPU 指令集
   软件实现）——这不只是兼容手段，更是**唯一能在有显卡的机器上验证“无 GPU 路径”的办法**：
   设 `ST_GPU_FORCE_WARP=1` 重启进程，整条 GPU 代码路径就以“无显卡机器”的形态跑一遍
   （实测适配器会变成 `Microsoft Basic Render Driver`，特性级别 11_1）。

色彩约定是两边最容易错的地方，因此写成测试：画布内部是**预乘** `0xRRGGBBAA`，
而 D3D11 纹理内存序是 R,G,B,A。搞错就是“红蓝互换”或“半透明看起来偏深”，
而截图上只表现为“颜色不对”。`gpu_clear_matches_software_canvas_exactly` 用逐字节断言钉住它。

### 4.2.9.2 组件动画（CSS 式）：引擎 / 落点 / 几何变换三层分开

接口与预设见 `include/st/ui/graphics/animation.hpp`（文件头带**能力对照表**，逐项写清
支持到什么程度）。这里只记**为什么是这样分层的**。

#### 三层与它们各自的职责

| 层 | 在哪 | 职责 | 为什么不能合 |
|---|---|---|---|
| 引擎（纯函数） | `anim::sample_animation` / `lerp_props` / `sample(Easing,…)` | “给定结果时长，算出这一刻的属性值” | 它是动画里**唯一能被单测穷举**的部分（端点/单调/循环方向/fill）；与元素状态混在一起就只能靠“跑几帧看截图”验 |
| 运行态 | `Element::advance_animation` + `RenderExtras` | 起点时间、要不要续帧、什么时候算播完 | 需要 `RenderContext::time_seconds`，而它只在 `paint()` 里拿得到（与 `advance_hover` 同址）；**不需要新的 tick 钩子** |
| 落点 | `paint_style()` + `paint_animated()` | 把值落到像素上 | 分成两条不同的代码路径（样式 vs 绘制），合并意味着两处都要改 |

#### 行④三条关键取舍

1. **动画值不写回 `style_`**。`paint_style()` 无动画时直接返回 `style_`（零开销），
   有动画时返回一份快照。写回去会让主题切换、控制通道读回、`apply_appearance`
   全看到被污染的假值，而且“结束复位”漏一处就永久错位。
2. **几何变换不靠改 `bounds_`**。所有组件按**绝对窗口坐标**自绘（`element.hpp` 的硬约定），
   改 bounds 相当于让每个组件重新学会“局部坐标”，而命中/语义树/布局三处都要跟着改。
   所以位移走 `raster::TranslatedSurface`（**包一层委托**，两条腿零改动）、
   缩放走离屏合成（`Canvas::for_logical_size` + `draw_canvas`）。
   代价：缩放帧要一次离屏往返（实测 140×80 区域约 0.3ms）；位移零像素代价。
3. **`opacity` 作用于整个子树**（CSS 同义）。做法是**合成时统一乘**，而不是把值乘到
   子元素样式里（后者会让子元素的主题派生色全部错位）。

#### 两条实际修掉的缺陷

- **`Canvas::draw_canvas` 把 `opacity` 乘了两次**（先 `scale_premul` 又当 coverage）——
  实测不透明黑在 `opacity: 0.5` 下贴白底得到 **191** 而不是 127（`0.25` 的效果），
  而 GPU 腿只乘一次（`base_params(…, options.opacity)`）：**两条腿本来就不一致**。
  现在同一个算式（实测 `191 → 127`）。这是 `scene3d_feature_matrix_test` 那套
  “两边逐特性验”没能拦住的一类（它是图像合成路径，不在三维特性矩阵里）。
- **`RenderContext` 新增字段必须追加在末尾**。它是**聚合体**（大量调用点写
  `RenderContext{theme, port, time, &count}`），插在中间会静默改变字段对应关系——
  实测把 `bool reduced_motion` 插在 `painted_elements` 前面，`nullptr` 被解作 `bool`，
  报 `converting to bool from nullptr_t`（且只在三处测试文件里露出来）。

#### 不做的部分（如实说明）

- **逐关键帧的 `timing-function`**：段间统一。接它需要“段→曲线”映射与 `from` 缺省推导，
  需求未出现前不预加。
- **旋转**：`Surface` 没有仿射原语，旋转只能靠离屏+逐像素重采样（贵且会让文字发糊）。
  `spinner` 这类用“画弧段相位”本来就更对（无重采样）。
- **布局属性动画**（`width`/`padding`）：每帧触发重排 → 整帧重绘，而位移/缩放已在
  绘制期解决，没有为它付这个代价的理由。

### 4.2.9.1 两个「等价但更省」的绘制原语（2026-10 性能轮）

这一轮的起点是**把量做对**，而不是先改代码。数据与全部探针见
`docs/PAINT_DIAGNOSIS.md`；这里只记两条落地的机制与它们的正确性依据。

#### 4.2.10.1 两层投影合一（`Surface::draw_shadow_layered`）

**原状**：卡片/弹层的投影是「关键光 + 环境光」两层，调用方调两次 `draw_shadow`。
两层遮罩各有缓存，但**合成是两次全区域逐像素**——96 张卡片实测 14.0 ms/帧，
占整帧 paint 的 58%。

**改法**：把两层预合成成**一张**缓存贴图（`Canvas::layered_shadow`），往画布上贴
只是一次 `over_premul`：

- 贴图存的是**阴影自身的预乘 RGBA**（从全透明开始合成），不是「合成到背景上的结果」。
  依据是 **src-over 满足结合律**：`(a over b) over c ≡ a over (b over c)`，
  所以「先合并两层再贴」与「依次贴两次」在**任意底色上**都等价。
  若存成"含背景"的贴图，元素底下一有渐变/别的元素就错——测试专门用**非纯色底**
  与**饱和色底**守着这条（`tests/paint_optimization_test.cpp`）。
- 两层遮罩的非零区域高度重叠：并集只有各自之和的 **57%**，重叠处只合成一次。
- 合成核从「读遮罩 + 查 256 项表 + `over_premul`」（4.82 ns/px）退化为纯 `over_premul`
  （2.17 ns/px），并且**不再按颜色重复建表**。

**实测**：96 张卡片 14.0 → **6.9 ms/帧**（调用数同时从 192 减到 96）。
端到端 7.15 ms 里有 5.56 ms 是纯内存流量（1.5 M 像素的读写），已接近下界——
还能再抠的是"跳过随后会被卡片自身不透明底色盖住的像素"（约占遮罩非零像素的一半），
它需要调用方提供"将被覆盖的区域"这一不变量，留给后续轮次。

**为什么是接口上的一个原语、而不是让后端各自判断**：视觉定义是
「环境层在下、关键层在上」（反过来紧层会被大而淡的层盖住，叠加后比单层更浑）。
调用方（UI 层）不该知道哪层先画，那是后端细节；而**语义必须两端一致**，
所以顺序写进接口文档，默认实现按该顺序退化为两次 `draw_shadow`（GPU 后端不实现也对）。

#### 4.2.10.2 圆角边框：环形填充替代描边（`raster::make_rounded_border_ring`）

**原状**：圆角边框走 `stroke_path` —— 它把路径的**每一段**扩展成独立四边形、
再在每个端点/尖角补圆（`detail::stroke_to_path`）。一个圆角矩形因此被展开成
~192 条命令、**~152 条边**。

**改法**：`make_rounded_border_ring` 直接构造「外圈圆角矩形 + 反向内圈」两条子路径，
非零环绕规则挖出孔洞 → 厚度精确等于线宽。**76 条边、几何量不到一半**，
而且没有顶点补圆。

**⚠ 不能用 `Path::reverse()` 造内圈**：它反向遍历命令流时把每一段都写成独立 `MoveTo`，
曲线控制点直接丢掉——内圈会被打散、根本不成形（探针因此量出 11.6% 的**假**超差）。
本工厂按「外圈正向、内圈反向」显式构造，并把三次贝塞尔的
`CubicTo(c1, c2, p)` 写成 `CubicTo(p2, p1, p_prev)`——控制点保持完整，
不做扁平化（因此不引入折线逼近误差）。

**实测**：96 条边框 6.9 → **3.9 ms/帧**（单次 0.051 → 0.018 ms）。

**等价性口径**：两者**不逐像素相同**（描边的四边形逼近 vs 环形的曲线内圈，
抗锯齿分布不同），所以验收靠 `tests/paint_optimization_test.cpp` 的
**容差断言**：超差像素 < 1%、最大通道差 ≤ 64、且总墨量差 < 10%。
差异集中在曲线段，量级 0.1% 像素——是"两种逼近"，不是错位。

#### 4.2.10.3 这一轮留下的教训（写给下一轮）

1. **门禁的口径本身可能是错的**。帧门禁测了几个月，但**从没挂文本端口**——
   场景里 96 个 `Text` 元素一个字形都没画（`NullTextPort::measure_width()` 恒 0），
   于是"瓶颈是不是在文字"这条方向永远测不出来（实测文字只占 3%）。
   **先确认在量什么，再量**。
2. **"有缓存"不等于"瓶颈在缓存外面"**。阴影一向有遮罩缓存，第一反应会是去优化模糊；
   实测把「首次（建遮罩+模糊）」与「后续（仅合成）」分开量之后，结论反了——
   稳态 92% 的时间花在**合成**上。
3. **"填充比描边快"要量到几何层**。真正的差别不是 API 语义，而是
   描边把 1 条路径变成了 152 条边 + 顶点补圆。

#### 4.2.10.4 影像质感层（`st/raster/texture.hpp`）

**能力**：景深（降采样近似）、粒子场、背景颗粒、径向光晕、体积光、横向光扫、
运镜（缩放/旋转/平移/震动 + 销点 + 曲线 + 时间窗口）、矢量相机、图元旋转。
供任何应用复用（视频分镜、海报、启动页）——不隶属于某个应用。

**三条设计约束**：① 确定性（粒子/颗粒用哈希而非随机引擎，同一时刻两次渲染逐像素相同）；
② 每项强度 0 = 完全不画（零开销）；③ 不假设存在整画布高斯模糊原语
（故景深用降采样、径向光晕用多层同心圆）。

**两条实测边界（调用方必须知道）**：

- **氛围必须画在最终内容之上**。画在 `clear()` 之后的“背景层”会被任何整幅填充
  的图层（海报的 `background` 块、视频的场景底板）**整片盖掉**，表现为
  “强度写了、接口全成功、产物与关闭时逐像素相同”——零错误可查。
- **暗角方向要用绝对亮度判，不能用与对照组的差值判**。深底上的四角本就接近黑，
  暗角在那里的绝对变化很小（饱和），差值天然比中心小——据此会误判“画反了”。

**边界**：只画氛围（光/尘/雾/虚化/镜头运动），不画主体；屏幕空间效果
（粒子/光晕）不经过坐标变换入口，矢量相机不会带着它们缩放。


### 4.2.10 语法高亮与代码编辑器（`st/text/highlight` + `ui::CodeEditor`）

**高亮引擎（`text` 层）**——规则驱动、运行时可注册，零第三方依赖、零正则库：

| 维度 | 说明 |
|---|---|
| 规则即数据 | 一门语言 = 一个 `LanguageSpec`（关键字/类型/内建/定义关键字表 + 注释与字符串定界 + 若干特征开关如 `key_value_keys`/`tag_begin`/`markdown_like`/`diff_like`/`css_like`/`case_insensitive`）。**新增语言不需要写代码**，用户注册的规则与内置规则走同一台扫描器 |
| 内置主流语言 | 30 种规范语言（C/C++/Rust/Go/Python/JS/TS/Java/C#/Kotlin/Swift/Ruby/PHP/Lua/SQL/HTML/XML/CSS/SCSS/JSON/YAML/TOML/INI/Shell/Dockerfile/Makefile/CMake/Markdown/Diff/Protobuf），按**规范名 / 别名 / 文件扩展名 / 常见无扩展名文件名**（`Makefile`/`Dockerfile`/`CMakeLists.txt`）四种方式解析 |
| 注册表 | `LanguageRegistry`：`register_language(spec, replace)`（`replace=true` 可覆盖内置）、`unregister`、`find`（返回 `shared_ptr`，**取到手后即使被注销也依然有效**）。进程级实例 + 可自建实例（测试隔离 / 按工程定制语言集） |
| 扫描语义 | 单趟线性扫描，输出**升序、互不重叠**的 token 区间；跨行状态（块注释/三引号串/多行串）天然正确；未闭合构造吃到文末（编辑器"正在输入"的常态）；非法 UTF-8 只按普通字节处理，不截断区间 |
| 词法类别（16） | plain/keyword/type/string/number/comment/function/operator/punctuation/preprocessor/builtin/attribute/key/tag/inserted/deleted（后四类服务标记语言、配置格式与 Diff） |
| 预处理行 | `preprocessor=true` 时行首 `#` 进预处理分支。**`preprocessor_directives` 为空 = 整行一类**（Shebang / `<?php` / Shell 注释确实就是一整行）；**非空**（C/C++：`include`/`define`/`ifdef`…）= **拆行**：`#`+指令名归 `Preprocessor`，行内其余部分继续走常规规则。必须拆的理由：VSCode 里 `#include "x.h"` 是**三种颜色**（指令 `keyword.control.directive`、头文件 `string`、`#` `punctuation`），整行一个色就是错的 |
| 性能 | 实测 1000 行 C++ ≈ 1.7 ms、8000 行 ≈ 13 ms（纯词法，单趟） |

**代码编辑器组件（`ui::CodeEditor`）**——面向"文件编辑器"场景，不折行 + 垂直/水平滚动 + 固定行号槽：

> **垂直几何全部来自框架**（`st::ui::layout_line`，见 §4.5.0）：本组件只算自己特有的
> （语法着色、行号槽、选区、括号配对、缩进参考线），不再自己推“字行坐哪”。

- **编辑**：插入/删除、UTF-8 光标移动（Ctrl 按词）、Home/End（Ctrl 到文首/文末）、
  跨行选择（鼠标拖选 / 双击选词 / 三击选行 / Shift+方向键）、全选、复制剪切粘贴、
  撤销重做（按键合并 600ms 窗口，深度上限 256）、Tab 缩进/Shift+Tab 反缩进、
  **Ctrl+/ 注释切换**（用该语言的行注释标记，无标记的语言返回 false）、
  **回车自动缩进**（`{`/`(`/`[`/`:` 后自动 +1 级；`{|}` 处回车展开为三行）、括号配对高亮
- **自动配对**（`set_auto_pairs`，默认开）：输入 `(`/`[`/`{` 补右半并把光标留在中间、
  选中文本被一对包裹、光标已在闭符前再输入同符则**跳过**（`()` 不会变成 `())`）、
  空对处一次退格把两边一起吃掉；引号只在“不在词中”时配对（`isn't` 不被越修改越乱）
- **键位手感**：**智能 Home**（两段式：先跳行首非空列、再跳列 0）、**Ctrl+Backspace/Delete**
  按词删除（词首处 Ctrl+Delete 吃掉整词；只剩空白时清掉空白，不留“按了没反应”）、
  **Shift+滚轮**水平滚动
- **Ctrl+D 选中下一处同词**（`select_next_occurrence()`）：无选中时取光标所在的词选中；
  已有选中则从**选区末端**向后找同一段文本（**字面比较**、大小写敏感），找到就把选区挪过去，
  到文末**环绕**；只保留最后一处（**单光标模型**，多光标另议）。找不到（词为空 / 全文只此一处）
  返回 false 且**不改动**选区——调用方据此如实报“没有下一处”，而不是看着像执行成功。
- **Alt+↑ / Alt+↓ 上/下移当前行**（`move_lines(delta)`）：整行（含缩进、行尾换行）搬家，
  光标/选区按**行号 ±1、列不变**跟随；文档首/末不越界（返回 false）；走同一个撤销栈。
  判定必须排在 `handle_key` 的 Ctrl 分支**之前**：这组键不带 ctrl，落到无修饰分支会被
  当成普通方向键——“文本一字未动、光标移了一行”最难从现象反推原因。
- **查找选项**（`FindOptions{case_sensitive, whole_word}`）：全词在**命中那一刻**按
  `is_word_char` 判边界，与“双击选中什么”同源。**不要**让调用方把词改写成 `\b词\b`
  来假装全词——本编辑器不做正则，`\b` 会被当字面量，一处也匹配不到且**什么错都不报**。
- **视觉**：**缩进参考线**（每级一条竖线，画在该级**缩进段的左边界**，即“父级内容的
  对齐位置”：缩进 N 级的行在线 `0, unit, …, (N-1)×unit` 处；`unit` 取
  `indent_unit_columns()` = 文件实际的最小正缩进，而不是 `tab_width`；可关）、
  悬停行底纹、行号槽内的当前行高亮、竖向 + 横向**两条可拖拽滚动条**（悬停加宽）
- **视口可驱动**：属性 `first_visible_line`/`last_visible_line`/`visible_lines`/`scroll`、
  动作 `scroll_to_line`/`reveal_line`——智能体可断言“视口停在哪一行”
- **字号跟随主题**：实际字号 = `主题 font_base × font_scale`（档位，默认 **1.0 = 与正文同级**），
  也可用 `font_size` 指定**绝对像素**（负值复位）。
- **行距倍数**（`set_line_spacing`，默认 **1.15**）：行高 = 字体自然行高
  （`ascender − descender + line_gap`）× 本倍数。代码行比正文更需要透气——注释、字符串、
  嵌套结构在密排下容易糊成一片，适度加宽对**扫读**帮助很大（主流编辑器默认行距多在
  1.1~1.5）。**取值只乘在 `line_height()` 这一处**：它是绘制/滚动/命中测试/内容高度的
  公共入口，分散到各路径必然漏（同类缺陷实测踩过：字号只接了一半路径）。
  非法值（0/负/NaN/∞）忽略——静默接受会让整屏文字叠成一行。

  **高亮带（当前行/悬停/选择）贴合墨迹，不撑满行盒**（`band_top` / `band_height`）。
  这一条是用户两次反馈的终点：行距 1.15 下行盒高 22.77，而一行代码的墨迹只有
  ~15px——底色撑满行盒，文字上方必然空一大截，看着就是「背景偏下」。

  **“把参考墨迹带在行盒里居中”治不了它**（走过一遍）：参考带被**括号**（细高笔画）
  撑高，居中它的**包围盒**不等于居中**视觉重量**。实测质心：拉丁行落在行盒 28% 处、
  中文行 46% 处，相差 4.2px——一个位移不可能同时让两侧居中。贴墨迹后
  “带 = 文字”，这个问题就不存在了；光标与带同源（各多伸 1px）。

  量尺与回归：`tools/line_box_probe.cpp`（量行盒几何）+ `tools/ink_sampling_probe.cpp`
  （参考样本口径）+ `tools/row_ink_probe.py`（**屏上像素**，四个子命令
  bands/center/parts/scan） + `tools/line_box_balance.py` / `line_box_compare.py`（判据）；
  行盒几何的回归统一在 `tests/line_layout_test.cpp` 四条（见 §4.5.0），
  另 `tests/text_baseline_test.cpp` 一条盯“基线不随内容漂移”。

  **基线不得随文字内容变化**（`TextRenderer::shaped_ascent`）：取主字体的
  `hhea.ascender`，而不是“这段文字里用到的最大的 ascender”。原先扫内容取 max，
  中文行的基线比拉丁行低 **4.7px**（实测中文字体 ascender 15.87 vs 拉丁 11.14）——
  同一篇文档里中文注释行系统性偏低、几乎贴行盒底。字体回退（fallback）的通行语义
  是“**字形**从别的字体取，**基线不动**”，行高/命中/内容高度本来也都用主字体量尺，
  只有基线扫内容，是三者里唯一会漂的那个。

  为何是“跟随”而不是一个常量：主题是字号缩放的**唯一真值源**
  （`--st-ui-font-scale` → `Metrics::scale_fonts`）。曾经硬写绝对像素，后果是用户
  调大 UI 缩放后普通文字跟着放大、**编辑器纹丝不动**（实测 1.5 倍时 UI 15→22.5、
  编辑器恒 13.5）。与 `Text`（`font_size_override > 0 ? 覆盖 : theme.font_base`）同构。

  实现上**惰性计算**而不缓存快照：`apply_theme` 只在 `UiRoot::layout()` 里跑，
  而本组件故意让布局脏不冒泡到根（否则每次编辑拖出整帧重绘）——缓存会停在旧值上。
  两个入口各司其职：`font_scale` 跟主题缩放（设置面板列档用），
  `font_size_override` 是“我就要这个像素”。

> **x 坐标的唯一量尺**：`x_for_index()` 是光标/选择/查找高亮/缩进线/鼠标命中的共同量尺，
> 它必须与**绘制同源**（同 `FontRole`、同一种量宽口径）。这一条踩过真缺陷：漏传
> `FontRole::Monospace` 后落到接口默认的 Proportional，于是“量宽用比例字体、绘字用等宽字体”，
> x 误差随列号线性累积（实测 45 列处偏 7.7px）——用户侧看到的就是“**光标漂移**”。
> 回归断言在 `tests/ui_code_editor_test.cpp`：逐列推进的增量必须等于该字符的等宽步进，
> 且“光标 x → 命中回环”必须回到同一列（DPI 换挡后逐字段不变）。
> 量尺：`tools/caret_ink_probe.cpp`（把两类分家直接量出来）。
- **只读模式**：`set_read_only(true)` 即"带高亮的代码查看器"（选择与复制仍可用）——
  示例 `gbcode` 左侧可写、右侧只读，同一组件两种形态
- **语言**：`set_language(name)`（名字/别名/扩展名）、`set_language_from_path(path)`、
  `set_language_spec(spec)`（直接绑定自定义规则）
- **控制通道**：属性面 `text/language/cursor/line/column/lines/selection/selected_text/read_only/highlight/show_line_numbers/tab_width/indent_guides/auto_pairs/font_size/scroll/first_visible_line/last_visible_line/visible_lines/goto_line`；
  查找面 `find_needle/find_matches/find_active/find_case/find_word`（后两个改完**立即重建命中表**：
  否则“勾了全词、命中数还是旧的”，而高亮画的是旧命中——选项与界面静默分岔）；
  动作 `focus/select_all/undo/redo/clear_selection/insert/copy/cut/paste/comment/indent/dedent/goto_line/scroll_to_line/reveal_line/set_text/`
  `select_next_occurrence/move_line_up/move_line_down/move_lines`（与键盘走**同一入口**，
  避免“快捷键能用、动作面不能用”两条腿不一样长）
- **`on_change` 的两类语义**（2026-10-12 对齐，与 Input/TextArea 同一决议；此前
  `set_text` 也发通知，gbcode 打开文件一个字未动就被标“● 未保存”——程序化装载
  冒充了用户编辑）：
  - **用户编辑**（键入/粘贴/删除/撤销/替换，一律经 `notify_change()`）→ 通知；
  - **C++ API `set_text`**（宿主程序化装载：打开/切换/重载标签）→ **静默**；
  - **属性面 `set_property("text")`**（多来自控制通道/自动化）→ 通知（宿主把
    `on_change` 当“文本变了”的唯一钩子，静默改会出现“`get` 读回新文本、宿主状态
    还是旧的”）。
  回归：`tests/ui_code_editor_test.cpp` 两条（set_text 静默 / 属性面通知）+
  `tools/gbcode_e2e.py` 打开与切换标签不标脏断言。

> **协议动作白名单已移除**。它曾把**组件自定义动作**整体挡在门外：`CodeEditor` 的
> `undo`/`redo`/`set_text`/`goto_line`… 都实现了 `invoke_action`，却因不在协议名单里
> 被报成“未知动作”——能力存在却不可达（对自动化是反向假阴性），而名单还要跟着每个
> 新组件手改、天然滞后。新口径：动作直接交给元素，`handled` 就是权威答复——
> 拼错的动作名仍是 `handled=false`（不假装成功），真正的组件动作终于可达。
- **语义值**：`semantics_value()` 给**当前行内容**（整篇代码塞进语义树既无意义也会撑爆控制通道响应）
- **右键**：`on_context_menu(Point)` —— 组件不自己弹菜单（那是宿主的责任），但**必须把
  “右键点了这里”告诉宿主**：`on_event` 对任何按钮的 `MouseDown` 都返回 `true`，
  宿主既接不到右键、也阻止不了“右键改了光标”（实测：右键本该弹菜单，结果反而挪了光标）。
  当前语义：右键触发本回调并**不改光标**（与主流编辑器一致）。
- **右键（组件族通用形态）**：`Tree::on_context_menu(行/项)`、`Tabs::on_context_menu(下标)`
  遵循同一条契约：**只上报“右键了哪一项”，不动选中/光标**。
  两个实现细节必须一致：
  ① **从 `MouseDown`(button==2) 上报，不等 `Click`**——右键是否产生 `Click` 取决于后端，
    而“按下”在所有后端上都是确定的；
  ② 回调**不带坐标**（坐标由宿主从元素 bounds 推导，如 gbcode 取标签条左下角）。
  ⚠ 反例：在回调里顺手切标签/移光标看似“体贴”，实际是**右键看菜单的功夫内容已换页**
  （长文件重载、滚动位置丢失）。判据：`tests/ui_tabs_context_menu_test.cpp`（加一行
  `set_active` 即红）。

**剪贴板：双轨制（进程内 + 平台，2026-10-12 统一）**。

此前只有进程内 `editor_clipboard`（静态单例）：无头模式可用，但有真剪贴板时文本也出不了本进程；
且与其他组件（终端经 backend）互不相通。统一后的架构：

| 轨 | 入口 | 实现 | 失败语义 |
|---|---|---|---|
| **平台轨**（主） | `HostFocus::host_set_clipboard_text`（写）/ `host_clipboard_text`（读） | `UiRoot`（读写 provider）→ `Application` → backend（win32 真剪贴板 / headless 进程内模拟，**读写闭环**） | 写失败如实返回 false；读失败降级空串 |
| **进程内轨**（保底） | `editor_clipboard`（静态单例，保留） | 进程级，跨 CodeEditor 实例共享 | 永不失败（无宿主/离屏测试时是唯一可用一轨） |

CodeEditor 的 copy/cut **双写**（平台写失败静默降级，进程内永远成立）；paste **优先平台轨**（外部内容进得来），空则回退进程内。

组件 copy 动作面（全部走 `invoke <id> copy`，写失败如实返回 false）：
- `Text`/`Heading` = 全文（标签无选区概念）
- `Input`/`TextArea` = 全文（无选区概念）；只读不拦（只读展示正是复制高频场景）；Ctrl+C 键盘路径同步接通
- `MarkdownView` = 原文源码（用户要的正是可编辑的那份）
- `Terminal` = 整屏纯文本（选区建设中）——兑现了空转多年的 copy 动作面
- `CodeEditor` = 选区

回归：`tests/ui_clipboard_test.cpp` 七条（假 provider 断言写入内容/失败透传/密码框同口径/双写优先级）
+ `shell_backend_test` headless 读写闭环一条 + gbcode e2e [5b]（编辑器/Text 复制 → 粘贴读回）。

**脚本侧的剪贴板（2026-11-11）**：`ScriptBridge` 构造时（传入 `UiRoot` 时）内置
`app.clipboard.get()` / `app.clipboard.set(text)`，与上表**同一份平台轨**
（经 `UiRoot` 的 provider）——不是另开一条路径。

为何归框架而不各应用自己 `expose`：剪贴板是**平台能力**（与 `platform.open_url` 同类），
而应用拿不到 `UiRoot` 的 provider（那由 `Application` 装配）。每应用各写一份的结果是
一模一样的三行桥代码，而且很容易写成“进程内副本”（与 Ctrl+C 两条轨，于是
“Ctrl+C 能拷、按钮拷不了”）。
失败语义：provider 未装配时 `set` 抛 JS 异常而不是静默成功——
静默成功会让用户以为拷到了，黏出来却是上一次的内容。
回归：`tests/script_bridge_test.cpp` 的 `script_bridge_clipboard_round_trip`
（断言内容真落到 provider + 失败转异常）。

**渲染缓存分两层**：行索引（`line_spans_`，随文本变，一趟扫描）与高亮 token（`line_tokens_`，
还要看语言规则）。分开后"取行号/算列"这类高频操作不会触发高亮重算——否则批量编辑会退化成 O(n²)。

### 4.2.11 结构化差异与并列差异视图（`st/text/diff` + `ui::CodeEditor` 行装饰；进行中 2026-10-10）

> **本轮范围**：差异的**数据层**与**渲染量**（行装饰）。并列容器组件（`ui::DiffView`）
> 与 gbcode 的「比较视图」在此之上接出；下文「尚未落地」一节如实列出。

#### 4.2.11.1 为什么先做数据层（对标歌白文件工作台）

gbcode 先前的差异是「把 `git diff` 的 patch 文本塞进一个只读编辑器」——
只能**看**：没有行号映射、没有两栏对齐、没有「下一个差异」、不能按块操作。
而这些（以及后续的逐块暂存、三方合并、Git gutter）**共用同一份结构**：
一份与渲染无关的「差异文档」。歌白工作台的教训也在这里：它的服务端把
`WORKTREE`/`INDEX`/任意 rev 收敛到**一张端点语义表**（`diffArgs`），
否则「取清单」与「取内容」两条路的端点约定不一致会**静默返回另一批文件**。

因此本层刻意**不认识 git**：输入是两段文本或一段 unified patch，输出是行级结构。
「哪两端」「是不是三点 merge-base」「根提交要不要当空树」归调用方（git 服务）。

#### 4.2.11.2 三层坐标系（混一次就全错）

| 层 | 坐标系 | 谁在用 |
|---|---|---|
| `DiffLine` | 两侧各自的**行号（1 起）**，`0` = 那一侧不存在 | 渲染、跳转、逐块操作 |
| `DiffRow` | 两栏视图的**行**（0 起数组下标），两侧各指回一个 `DiffLine` | 并列视图排版 |
| patch 头 | `@@ -a,b +c,d @@` 的行号 | `parse_unified` 输入 / `to_unified` 输出 |

`-1` 表示**填充**（对齐空行）：「删 3 行、加 1 行」必须占 3 行，否则两栏会越错越远——
这是并列视图唯一必须靠数据层给出的量（`build_rows`）。

#### 4.2.11.3 数据层覆盖的语义（每条都有回归用例）

| 语义 | 为什么必须做对 |
|---|---|
| **末尾换行**（`\ No newline at end of file`） | 两侧行内容相同时它**是**一个真实改动（不同的 blob），只比行内容的实现会报「没有差异」 |
| **LCS 而非逐行比** | 「中间插一行」不能变成「后面全改了」 |
| **hunk 分组**（相隔 > 2×context 才断开） | 与 git 同口径；否则同一份改动在并列视图里会与 patch 导出不一致 |
| **空侧起始行号**（`-0,0 +1,N` 与 `-1,N +0,0`） | git 的惯例（空侧取左邻行）；写错会让 `git apply` 拒绝 |
| **`---`/`+++` 只在 hunk 之外才是头部** | hunk 里的一行内容完全可能是 `-- 注释`（在 patch 文本里就是 `--- 注释`），按前缀无条件判头部会**吃掉正文** |
| **hunk 头行数 ≠ 实际行数 → 告警** | patch 是外部输入；静默忽略会显示出一个「看着正常但少几行」的差异 |
| **二进制 / 重命名 / 新增 / 删除** | `binary` 不等于「没有差异」；重命名的旧路径必须在结构里留下 |
| **规模上限**（`kMaxLcsCells`） | 超限退化为「整文件替换」而**不截断**：截断会显示假差异 |
| **CRLF** | 行尾 `\r` 不算内容（Windows 工作区与 LF 仓库不该报「整篇都改了」） |

API：`diff_hunks`（两段文本 → 块）、`make_file_diff`、`build_rows`（并列排版）、
`parse_unified` / `to_unified`（与 patch 往返）、`count_changes`。
回归：`tests/text_diff_test.cpp`（22 用例，含往返一致性与两种坐标的换算）。

#### 4.2.11.4 渲染量：`CodeEditor` 行装饰

差异带、行号槽竖条、对齐填充、**行号覆盖**四件事都在编辑器里（
宿主自己拼必然与绘制分叉——与 `caret_screen_rect` 同一条理由）：

```cpp
enum class LineMark { None, Added, Removed, Modified, Filler };
struct LineDecoration { std::size_t line; LineMark mark; std::size_t number; bool gutter_bar; };
void set_line_decorations(std::vector<LineDecoration> marks);   // 整体替换（同 set_diagnostics）
std::function<void(float, float)> on_scroll;                   // 并列两栏同步归宿主
```

三条刻意的设计：

1. **按行号（1 起）指定**，不按字节偏移——差异视图拿的是行号，而按偏移写会让宿主
   自己算「第 N 行首字节」，与编辑器内部算法又不一致；
2. **行号可覆盖**（`number`）：并列两栏是**同一份文本的两次呈现**（`set_text` 只能给一份），
   右栏显示新侧行号、左栏显示旧侧行号全靠它——这是「一栏可编辑、两栏同源」的前提；
3. **文本一变就重建按行索引**（`notify_change` 里）：不重建的表现是「颜色标在错的行上」，
   而它看起来仍然“有颜色”，只有断言拦得住（`code_editor_decorations_follow_text_edits`）。

层次顺序：悬停底纹 → **装饰带** → 当前行底色 → 查找/选择/括号 → 文字与行号。
理由是三层同时存在时「光标在哪一行」仍必须一眼可见（差异带只作底）。
`Filler` 用**远弱一档**的底（它是「这里没有内容」，不是「这里有改动」）。

#### 4.2.11.5 并列差异视图（`ui::DiffView`，2026-10-10 落地）

差异的**数据**与**行渲染**就位后，把两栏拼起来的那一层收进组件：

```cpp
class DiffView : public Element {
  void set_diff(const text::FileDiff&);          // 整体替换
  void set_layout(DiffLayout);                   // SideBySide（默认）/ Unified
  void set_disabled_lines(vector<size_t> old, vector<size_t> neu);   // 「已应用」的改动不出现
  auto next_hunk() -> size_t; auto previous_hunk() -> size_t;  auto goto_hunk(size_t) -> bool;
};
```

关键约定（每一条都对应一次实测踩坑）：

| 约定 | 为何 |
|---|---|
| 两栏是**同一序列的两种取舍**（删除行在右栏是空占位、新增行在左栏是空占位） | 于是“第 i 个显示行”天然一一对应，行号靠 `LineDecoration::number` 覆盖；**一栏可编辑、两栏同源**就是靠它成立的 |
| 改动块必须**成对交错**（`text::build_rows`） | 把每个 `DiffLine` 各生成一行会让两栏从第一处改动起**整体错位**，而错位的界面“看着仍然很正常”（实测：删 `two`/加 `TWO` 显示成了相邻两行） |
| 分隔条**不给行号**（`kNoNumber` 三态） | 旧写法用 `0`（= 用本编辑器自己的行号），分隔条那一行会显式地报出 **1**（截图实测），而它不属于任何一侧 |
| 行分隔符**按“已写过几行”补**，不看 `text` 是否为空 | 右栏第一行就是空的分隔行，看 `text.empty()` 会把这一行整个吃掉（右栏少一行→整体上移一行） |
| 尾随换行**不写** | `content_height` 按行盒高算，末尾多一个 `\n` 会在最后一行下面多出一个空行 |
| 模式切换只翻 `set_visible`；文本重建，滚动位置另存 | 子元素与其状态保留（切回并列时滚动位置还在）；`set_text` 会把光标/滚动归零，所以只在**内容真的变了**时重建 |
| 滚动同步归宿主（`on_scroll` + 一个挂起标记） | 两栏互相唤醒会变成死循环；同步只走纵向（长行不该互相绑架） |
| 编辑→重算**同帧闭环**（`commit_side_edit`） | 只交给宿主靠下一次重组落地，界面会出现一帧“差异没跟着变”。闭环里**不重推文本**（否则光标被夹走） |

**规则：重构/新增组件时不要把 `kNoNumber` 与 `0` 混用**——`0` 是“用真实行号”，
“不显示”得用哨兵；两态写法会让“没有行号”静默退化成“行号错成了 1”。

#### 4.2.11.6 gbcode 侧的接入（已完成）

| 入口 | 行为 |
|---|---|
| 左侧「变更」行 | 点开**并列差异**（HEAD↔暂存、或暂存↔工作区：按该文件是否只有暂存侧改动推） |
| 底部 Git → 选中提交 | 列出该提交改动的文件，点文件开“父提交 ↔ 本提交”的并列差异（**根提交归一到空树**） |
| ~~活动栏「比较」~~ | **已下线**（2026-10-14，1014 提交：用户要求删除比较侧栏）。任意两端比较的数据能力（`read_compare`/`read_diff_text`）保留在 `git_service`，无 UI 入口；恢复时接回 `ensure_compare` 即可 |
| F7 / Shift+F7 | 下一个 / 上一个差异块（差异视图在场时生效） |
| 命令面板「比较两段文本」 | **空白文本对比**：与文件差异**同一个一体视图**（两侧都是可编辑的 `DiffView` 栏），没有单独的输入区、没有“比对”按钮（编辑即对比）。见下条 |

**空白文本对比的形态（2026-11-05 统一）**：早期是“上面两块输入框 + 下面只读差异”，
与文件差异长得不一样（而用户对“对比”只有一个心智模型）。现在两侧共用 `DiffView`：
`set_both_sides_editable(true)`（左右都可写） + `set_full_texts(左, 右, {}, keep_numbers=true)`。

三个必须一起成立的技术点（缺一个就会出现“看着能用、数值全错”）：

1. **编辑后要有重绘信号**。两侧文本是普通成员（不能用 `State<>`，否则声明式每帧回写会
   抹掉正在打的字）；但普通成员变了声明式看不见——所以用 `compare_revision_`（`State`）
   当**信号**：编辑回调递增它，重组时把新文本交给 `set_full_texts`。
   实测踩过：回调只记时间戳，没有任何 `State` 变化 ⇒ 没有下一帧 ⇒ 防抖判据永远没人检查，
   两边都输了字、差异块仍是 0。
2. **`logical_text` 不能用重建时的行下标筛当前文本**。`real` 表（标记哪些显示行是填充行）
   属于**快照**；用户一按回车或程序整体重设文本，行数一变就从那行起全错位
   （实测：右栏只剩最后一行，摘要变成 `+1 −4`）。改动后：快照与当前文本相同则按下标筛；
   不同则走**行级差异**把当前行映射回快照行（Context 沿用快照的 `real` 位，Added 一律算真实内容，
   Removed 与当前行无关）。
3. **`real` 与行号解耦**。空白对比要两侧都显示真实行号（`keep_numbers`），
   但填充行**仍然不是内容**——所以 `begin_row` 多了一个显式 `real` 参数，
   而不是用“行号非零”推断（旧写法一给填充行编号，它们就会被当成文件内容）。

数据侧（`apps/gbcode/git_service.hpp` / `.cpp`）新增端点语义表 `diff_args`（**返回 `nullopt` 表示不支持**，
而不是编一个命令）、`read_compare`（`--name-status` 与 `--numstat` **分成两条**命令再按下标合并）、
`read_diff_text`、`read_content_at`（缺文件 = `missing` 而非错误）、`is_root_commit`。

#### 4.2.11.5.1 「配置面」与「内容面」必须分开（2026-11-06）

`DiffView` 的公开接口分两类，**绝不能合流**：

| 面 | 接口 | 能做什么 |
|---|---|---|
| 配置面 | `set_read_only` / `set_both_sides_editable` / `set_show_line_numbers` / `set_font_size` / `set_layout` | 只改语言、行号、只读位、字号、滚动与变更回调（`apply_editor_config`）——**不碰文本** |
| 内容面 | `set_diff` / `set_texts` / `set_full_texts` / `clear` | 重建快照 + 推文本（`push_to_editors`） |

**为何是硬约束**：声明式宿主**每帧**都会调配置面（`build()` 里按当前状态设一遍），
而内容快照是**上一轮差异计算**的结果。用户刚敲进去的那个字走在
`on_change → 宿主重算 → 下一个重组才 set_full_texts` 这条链上，中间这段时间里
快照比编辑器旧一步。配置面若顺手推文本，就会把旧快照写回去 ——
现象是“**在行尾每输一个字，光标就退回一格**”：编辑器 `abc1`+光标 4 →
快照 `abc` 覆盖后光标被夹到 3，下一个字自然插在了 `abc` 后面（`abc21`）。

同理 `arrange()` 也**只在刚造出编辑器时**推文本（`left_created || right_created`）——
`arrange` 每帧都跑，无条件推等于每帧回滚一次编辑。

回归门禁：`diff_view_config_calls_do_not_roll_back_editor_text`、
`diff_view_rebuild_keeps_cursor_at_end_of_line`；逆向验证（把 `set_both_sides_editable`
改回无条件 `push_to_editors()`）两条必红。

**编辑→重算的同帧闭环**（`commit_side_edit`，2026-11-06）：编辑回调里先把逻辑文本
**当场**写进 `full_old_`/`full_new_` 并重算差异，再通知宿主。旧路径靠宿主写成员 +
`State` 触发下一次重组才 `set_full_texts`，那段窗口里界面会有一帧“差异没跟着变”。
闭环里**只重建 + 刷装饰/配置，不推文本**——调用方就是刚改完的编辑器，再推会把光标夹走。
门禁：`diff_view_edit_commits_snapshot_in_the_same_call`（不调任何宿主入口、不 layout，
编辑后 `hunks` 必须已经是 1；逆向回退后实测 `0 != 1`）。


三条 git 口径陷阱（都是实测拓出来的，已写进代码注释）：
① `-U<n>` 隐含 `-p`，与 `--numstat` 同用会在计数后面再吐一整篇 patch；
② `--name-status` 与 `--numstat` 同一条命令时**只输出前者**（numstat 整段消失）；
③ 三点对比是一个参数 `A...B`（再跟一个 `B` 会被当成路径过滤器，git 报 ambiguous）。

#### 4.2.11.7 尚未落地

| 项 | 状态 |
|---|---|
| 逐块/逐行暂存（从 hunk 构造补丁 → `git apply --cached`） | **已完成**（2026-10-11 C 轮；2026-10-18 修了“只删不加”与按钮恒灰两个实测缺陷，见 `docs/BACKLOG.md`） |
| 三方合并视图（base/ours/theirs） | **已完成**（`st::text::merge_three_way` + `st::ui::MergeView` + `read_conflict_sides`） |
| 行内字符级差异 | **已完成**（`diff_inline` / `LineDecoration::inline_ranges`） |

### 4.2.12 Git 写操作与安全网（2026-10-11）

上面那几节解决的是「看得见」；这一节是「改得动，而且改不坏」。

**分层**：`git_service`只**构造命令**（不执行），应用层负责执行与安全网。

| 层 | 责任 | 为何这样分 |
|---|---|---|
| `gbcode::write_args(WriteIntent)` | 25 类写操作的**参数数组**（含 stage/unstage/commit/amend/checkout/branch/merge/rebase/cherry-pick/revert/reset×3/tag×2/stash×4/fetch/pull/push/强推/多步控制） | 写操作在 gbcode 里一律交**终端作业通道**执行（输出实时回流、可中止、用户看得见 git 在干什么）；把“翻译”与“执行”分开，命令与界面所见是同一份事实。**必填参数缺失返回 `nullopt`**——构造一条“看着对但删错东西”的命令比直接拒绝危险得多（例：`reset --hard` 的 ref 为空 = 丢全部工作区）。 |
| `danger_of` / `needs_backup` | 危险度三档：`None`（不弹）/ `Confirm`（弹）/ `Backup`（弹 + **先建备份分支**） | 弹多了人会盲点“确定”，那才是真危险。所以只对 Confirm/Backup 弹。 |
| `run_write`（应用层唯一入口） | 每个写操作的**必经之路**：构造 → （需要就建备份）→ 执行 → 记审计 | 把所有安全网收在一个函数里，新加操作不可能“忘了备份/忘了审计”。 |
| `shell_quote` / `to_shell_line` | 单引号包裹 + `'`→`'\''` | 参数里有空格/中文/引号。**不拼字符串**是默认；拼行只在“必须交给 shell 的终端”那一步显式做。 |

**安全网的五条硬约束**：

1. **不可逆操作先建备份分支**（`backup/<日期>-<短hash>`，重名加序号）：`reset --hard` /
   丢弃改动 / 变基 三者走这条。名字要能被人**读懂并手动回滚**，所以用日期+hash 而不是时间戳。
   界面同时在确认框里写明“将执行：…（执行前会自动建备份分支）”。
2. **强推一律带 lease**（`--force-with-lease`，**不提供** `--force`）：无 lease 的强推会直接
   盖掉别人的提交；lease 版在远端已前进时**拒推**——这才是安全网。
3. **拉取默认 `--ff-only`**：不制造意外 merge（IDEA 的 Update Project 同样优先快进）。
4. **危险操作前弹确认，且确认框显示具体命令**；`Dialog` 的动作按钮必须有**稳定 id**
   （`<dialog>-action-<i>` / `-action-primary`）——否则“危险操作先确认”就是唯一无法
   被自动化验证的路径（实测：浮层出现得了、控制通道点不到，e2e 卡在那里）。
5. **写操作全部记审计**（`.git/st-audit.jsonl`，JSONL）：时间/动作/命令/结果。
   落在 `.git` 里是因为它是**仓库级事实**（跟着仓库走、默认不进版本库）。
   ⚠ 写之前必须 `git rev-parse --absolute-git-dir` 问真实 git 目录：直接写
   `<cwd>/.git/…` 会因 `append_text` 自动建父目录而**凭空造出 `.git/`**，
   之后 git 会把该目录当成一个仓库（实测）。

**多步操作**（merge/rebase/cherry-pick/revert/bisect）的判定落 **`.git` 下的状态文件**
（`MERGE_HEAD`/`rebase-merge`/`CHERRY_PICK_HEAD`/…）而不解析 git 的输出文案：
文案会随版本变，而状态文件的**存在性**是硬契约。处于多步中时，界面顶部给
「继续 / 跳过 / 中止」——不给的话，冲突（merge/rebase 的常态）只能去命令行擦屁股。

**命令排队**：写命令交终端执行，而 `terminal_ptr` 只在**终端面板被声明过**之后才有值。
从未打开过终端时直接调用会因空指针而**静默什么都不做**（实测：点“中止”毫无反应、
状态栏也不说，看着像按钮坏了）。现在改为「入队 + 确保终端可见 → 下一帧在泵里投递」。

#### 4.2.13 gbcode 的 Git 界面（五视图 + 提交面板，2026-10-11）

| 位置 | 内容 |
|---|---|
| 左侧「变更」 | 工具条（刷新 / 全部暂存 / 全部取消暂存 / 折叠全部 / 展开全部 / 放弃全部；「与…比较」已随比较视图下线 2026-10-14）；四分组（冲突/已暂存/未暂存/未跟踪）各自可折叠 + **整组动作**；每行状态字母 + 路径 + 三个行内动作（暂存/取消/放弃）；底部**提交面板**（消息行 / 修正 / 最近消息 / 提交 / 提交并推送 / 更多选项（作者覆盖）/ 暂存全部 / 已暂存计数） |
| 底部 Git 工具窗 | **三栏**：左栏引用（分支/标签/暂存/远程 四个分组切换，**默认分支**）/ 中栏日志（**标题与筛选同一行** + 泳道）/ 右栏提交内容（元信息 + 文件清单，**整栏可垂直滚动**，点开并列差异）；顶部多步操作横幅 |
| ——为何是三栏 | 三者是一条**动线**：「选一个引用（在看哪个分支）→ 看它的提交 → 看某笔改了什么」，每步的结果都是下一步的输入。互斥标签会把这条动线拆成三次“切回去再切过来”，而把“改了什么”压在日志下面又会被迫滚动 |
| 左栏·分支 | 切换（远程分支自动建本地跟踪）/ 新建（浮层）/ 删除（`-d`，未合并会被拒） |
| 中栏·日志 | 标题 + 过滤（提交信息/作者/hash）+「仅当前分支」+ 刷新（**全部在同一行**，标题行不再单占一行，刷新钮仅此一个）；行 = 泳道标记 + 短 hash + 主题 + refs 胶囊（**左对齐**——列表是拿来扫的）；泳道带占宽由 `Table::lane_inset` 让出（否则圆点会压在首字上） |
| 右栏·提交内容 | 短 hash + 文件数 + 增删统计 + 作者/时间（提交信息为**多行折行**的 `Text`，高度由内容围开）；文件清单点开父提交↔本提交的并列差异；未选中时给空态提示 |
| 左栏·标签 | 列表（轻/重标签区分 + 指向的提交 + 消息）/ 新建（可注解）/ 删除 |
| 左栏·暂存 | `stash@{n}` + 分支 + 消息 / 新建 / 弹出 / 应用 / 删除 |
| 左栏·远程 | 取回 / 拉取 / 推送（无上游自动 `-u`）/ 强制推送（带 lease，先确认）；上游标签；远程清单；**最近操作**（审计尾部 20 条） |

⚠ **子视图必须包一层带 key 的容器**：五个分支直接声明进同一个父容器时，
切标签会**按位置回收**子元素——新分支里没显式设置的属性（icon/width）会沿用
旧分支的值（实测：远程页的「推送」带着日志页刷新钮的 `icon=refresh`、宽度 26px，
文本被挤没）。带 key = 告诉框架“这是另一个子树”。

⚠ **三栏用嵌套 `SplitView` 实现**（组件只有两面板）：外层「左栏 | 右半」，
右半再分「中栏 | 右栏」。两层都要带 key——不同层的子声明不能按位置回收。

⚠ **列表行要 `Button::Align::Start`**：列表行用的就是 Button（`Ghost` + `grow`），
默认居中会把行文字推到栏中间，几十行叠在一起左缘参差不齐（实测截图：三行日志
看着像三个独立按钮）。`Align` 默认 `Center`，既有界面零变化。

⚠ **`Input` 要在行里 grow**：直接放在列里 `grow = true` 会把剩余**高度**吃满
（实测：提交信息框被拉成三行高的大框，而下面那行的计数被挤成“已…”）。

### 4.2.14 侧栏视图「常驻 + 隐藏保活」（2026-10-11）

**问题**：各视图写在同一个 `switch` 里，切走时那棵子树被**销毁**——滚动位置、输入框内容、
树的展开态全丢，切回来是“刚打开的样子”。实际丢过的东西：在资源管理器里翻到某个目录、
在搜索框里打了一半的关键词、在变更列表里滚到某一行。

**做法**（两条一起用）：

1. **首次访问后才声明，之后常驻**（“看过的都要能恢复，没看过的本来无状态可恢复”）。
   全部常驻会让**启动首帧**一次性构建五棵子树（首帧最贵：文本光栅化/图标解析都落在这帧）。
   已访问集合用 `State` 存（`sidebar_visited_`），因为“新访问一个视图”必须触发重组；
   各入口（活动栏、面包屑、状态栏、快捷键、比较按钮）统一走 `mark_sidebar_visited(index)`
   ——散在各处写会漏，而“只有某条路径会丢”最难被发现。
2. **非当前的用 `set_visible(false)` 隐藏**（不是 `height = 0`）：框架在
   绘制（`Element::paint` 开头 `!visible_` 直接返回）、命中（`element.cpp:264`）、
   布局三处都统一跳过不可见元素——隐藏视图不占位、不抢输入、也**不参与绘制**。
   这与底部终端面板“只藏不拆”是同一招。

**连带修掉的隐患**：视图常驻后，以前“只在切过去那一帧跑”的代码变成**每帧跑**。
`build_scm_view` 里那行渲染期直调 `refresh_git()` 就是典型（它在重组栈上 fork +
管道等待，会踩坏声明式树——这个崩点在 Git 日志那侧实测过）。改为渲染期只置
`git_probe_wanted_`、帧首泵消费。

**性能逆向验证**（`tools/gbcode_sidebar_keepalive_bench.py`，只 stash 应用侧改动跑两组）：

| 视图 | 旧写法（只声明当前视图）p50 | 新写法（保活）p50 |
|---|---|---|
| 资源管理器 | 10.50 ms | 10.64 ms |
| 变更 | 7.69 ms | 6.01 ms |
| 运行 | 6.33 ms | 6.24 ms |
| 布局阶段（全部视图） | 0.15~1.07 ms | 0.20~1.07 ms |

结论：**同量级（差异在噪声内）**——侧栏这层是纯声明开销（不碰 IO），真正的耗时在
`paint`（文本光栅化）。同时记一条：**p95 不适合做门禁**（它包含“首次访问某视图那一帧”
的构建成本与无头调度噪声，两版都会尖到 20~30ms），稳态 `p50` 才是有效判据。

回归：`tools/gbcode_sidebar_keepalive_e2e.py`——未访问不声明 / 访问后五个视图全部
常驻 / 只有当前可见 / 隐藏的资源管理器**没有被销毁** / 切回来同一实例 /
**搜索框内容保活** / **滚动偏移保活** / 稳态 p50 < 16ms。

### 4.2.15 终端面板「收起再展开，内容原样」（2026-10-11）

**问题**：终端面板收起再展开，屏上的内容会被“清理”。

**两个不同层面的原因**（都要修）：

**① 应用层：隐藏分支的结构与显示分支不一致。**
底部单槽里，终端在显示时是**直接子元素**，隐藏时却被包在一个另起 key 的 `Panel` 里
——结构一变，框架对账时就会**销毁重建**子树（`Terminal` 一重建，会话与 `terminal_ptr`
全丢，实测栈在 `AnsiScreen::feed` 的悬垂指针）。
现在两个面板（终端 / Git）**都直接声明在同一层**，非当前的用 `Panel::set_visible(false)`
隐藏，且各自包一层带 key 的容器（同级分支声明子元素会按位置回收）。

**② 框架层：`Terminal::arrange` 把退化尺寸真的报给了 PTY。**
面板收起时可用高度归零，旧的 `rows = std::max(4, …)` 把它**夹到 4 行**并真上报
——PTY 被 resize 成 4×20，屏幕缓冲随即被截。两处修正：

- **退化尺寸不上报**（算出来 `rows < 2` 或 `cols < 8` 就跳过）——判据用“算出来的行列”
  而不是 `visible()`：宿主可能只是把面板压得很矮（分栏比例、动画中间帧），
  那同样不该报一个假尺寸给程序。
- **上报前防抖**（同一新尺寸连续 3 帧才算数）：“收起再展开”那一瞬间会出现过渡尺寸
  （展开那一帧先按旧的/零高度量一次），只比一次就上报则 PTY 真被 resize
  （实测：一次收起/展开，屏上从 14 行变 11 行、两屏不一致）。

**`AnsiScreen::resize` 的语义也钉住了**：重排**保留左上角**，变矮丢掉下方的行、
变窄截掉右侧，**不把被截的行搬进回看**——回看只装“真正滚动出去”的行（`scroll_up`
的产物）。因为收起时根本不该动尺寸，把“被遮住的”当历史就会变成“内容真的少了”。

回归：`tools/gbcode_terminal_keepalive_e2e.py`——屏上内容在收起/展开后**逐字相同**、
同一会话、同一标题、终端 ↔ Git 切换后内容仍在；
`tests/text_ansi_screen_test.cpp` 新增 `ansi_screen_resize_keeps_top_left_content`。

### 4.2.16 终端尺寸跟随修正（2026-10-11）

**问题**：终端滚动“用不了”。

**根因（上一轮我引入的回退）**：为了不让“收起/展开”把 PTY 缩错，我把尺寸上报做成了
“**连续 3 次 `arrange`** 算出同一尺寸才算数”。但 `arrange` **只在布局脏时才跑**
——静态界面里可能只跑一次，于是尺寸**永远报不出去**：PTY/屏幕停在 `open_shell` 的
默认 24 行，而滚动条视口按真实高度算（面板 327px → 可见 11 行）。二者不一致，
滚动/回看的行数与所见对不上。

**修正：按帧确认。** 尺寸候选仍在 `arrange` 里算（它知道真实可用高度），但确认放在
**每帧都跑**的 `paint_content` 里：第一帧只记为“看过的候选”，第二帧还是同一个才真上报。
两个目标同时满足：

- 过渡尺寸（展开那一帧先按零/旧高度量一次）在下一帧就被换掉，永远拿不到确认；
- 反复不算的静止布局也能上报（因为确认不再依赖 `arrange` 被调几次）。

实测（`tools/gbcode_terminal_scroll_e2e.py`）：面板从 327px 压到 177px，屏幕行数
从 11 → 7；拉回 347px → 15 行。修正前它恒为 11。

**回归与教训**：新增 `tools/gbcode_terminal_scroll_e2e.py`（10 项）：滚轮回看 /
滚动条几何 / 拖条到底 / 回到底部 / **收起展开后仍可滚** / **面板变矮屏幕行数跟着变** /
压矮后仍能滚。

⚠ 定稿一条探针教训：判断面板是否可见要看 `#bottom-split` 的 `second_hidden`，
**不能假设“点活动栏 = 打开”**——面板默认就是开着的，点一下是**收起**。早期探针
在这里栽过：点击把面板收起，滚轮落在编辑器上（`hit` 报 `#editor`），得出“滚动坏了”
的假象。这类“探针自己制造的现象”与真实缺陷同样贵——停一步先看状态，比多试三次便宜。

### 4.2.17 焦点环只在键盘导航时出现（2026-10-11）

**问题**：活动栏按钮（以及任何可聚焦控件）**点一下就带一圈边框**，而且会一直留着。

**根因**：`UiRoot` 的 `MouseDown` 分支会给可聚焦元素焦点（这是对的：点按钮后
键盘操作就该作用于它），而 `Button::paint_content` 只看 `focused_` 就画焦点环。
二者叠起来就是“点一下留一圈框”。

**做法（与 CSS `:focus-visible` 同一套启发式）**：

- “上一次输入是键盘还是鼠标”是**全局**状态，组件无从知道——所以判据放在宿主契约
  `HostFocus::focus_ring_visible()`（实现在 `UiRoot`）：**鼠标按下置假、键盘事件
  （KeyDown/TextInput）置真**；组件画环前问它（`focus_ring_wanted(element)`）。
  不改变**焦点本身**（键盘派发仍归焦点元素）——只影响“要不要画出来”。
- **默认真**：程序化聚焦（代码 `set_focus`、初始聚焦、离屏/测试渲染）按“最近一次
  输入是键盘（或还没输过）”算。默认假会让所有“程序化聚焦后断言环在”的既有回归
  （滑块/开关/下拉/标签…）全部变红，也会改变离屏渲染的观感。

**验据（像素，不看内部字段）**：`tools/gbcode_focus_ring_e2e.py`——同一按钮区域
与“从未点过”的基准逐像素对比：

| 场景 | 区域平均差 | 结论 |
|---|---|---|
| 点击后（切走再切回同一视图） | **0.000** | 不留环 |
| 键盘 Tab 后（活动栏区域） | **0.345** | 环仍在（键盘路径没被修死） |
| 键盘出现环后再点鼠标 | **0.000** | 环消失 |

⚠ 两个坑写进了 e2e 注释：进**截图对照前必须把指针移开**（点完鼠标还停在按钮上，
hover 高亮会让区域差 1.37，而阈值是 1.0——那是悬停态不是环）；**不要点“当前视图
那个按钮”**来验证（那一下是收起侧栏，会改活动栏右缘 7px 列像素）。

**连带修掉的真缺陷**：`MouseDown` 分支原来的 `pressed_ = target;`（无条件赋值）——
命中不到时会把**上一次的拖拽归属**清掉，后续 `MouseMove` 就丢了拖拽（实测：滑块拖拽
用例里值停在 0.5 不动）。另外那个分支里也不能漏 `target->set_pressed(true)`——
组件的“按住拖动中”靠它判（子元素的 `pressed_` 与 UiRoot 的 `pressed_` 是两个东西）。

### 4.2.17a 标签条与分割线聚焦不画环（2026-10-13）

**问题**：`Tabs` 与 `SplitView` 聚焦时画整圈焦点环——但这两个组件的选中/交互
状态另有视觉表达（标签：指示条 + 文本色；分割线：hover 手柄 + 拖拽高亮），
环叠上去读起来是「多了一层容器边框」（用户报：标签头不要显示边框、分割线
聚焦也不要）。

**与 §4.2.17 的关系**：那一条解决的是「**什么时候**画」（键盘导航才画，鼠标
点击不画）；本条是「**这两类组件根本不画**」——即使键盘 Tab 聚焦也不画。
键盘导航本身不受影响（←/→ 切标签、方向键拖比例仍可用），只是无视觉环；
标签条的焦点位置由指示条间接表达。

**回归**：`tests/ui_tabs_test.cpp` 的 `ui_tabs_focus_and_visual_tree` 改为反向
断言（聚焦帧的标签条外缘 3px 环带内焦点环合成色像素 == 0）；逆向验证过：
临时恢复画环后实测 1604 像素命中、测试变红。

### 4.2.17b Tabs 尾部钮在声明式里要「先清后加」（2026-10-13）

**问题**：gbcode 的 Markdown 预览切换钮装在 `Tabs` 尾部区，用户报「md 渲染按钮
越点越多」——切十几次预览后标签栏右侧堆了十几个眼睛/× 图标。

**根因**：`add_trailing_button` 是**可变追加**（push 进 `trailing_`），而声明式重组
**每帧都会跳到同一个 configure**，且 `Tabs` 元素按 key 复用（尾部槽是它身上的
状态、不随重组重置）——每帧追加一个，与 `set_text` 每帧重写会把用户打字抹掉
是同一类「声明式 vs 可变状态」的冲突，只是方向相反（那边丢状态、这边堆状态）。

**修法（应用侧惯例）**：每帧把尾部区**重建到目标态**——`clear_trailing_buttons()`
后按当前状态 `add_trailing_button`（清空幂等，与 `sync_tabs` 同一套「按目标态
对齐」契约）。条件性隐藏（非 md 文件）也在同处理：残留时清空。

**验据（像素）**：README.md 上循环切预览 12 次后，标签栏右缘仅一个按钮槽位有
内容、其左侧均为纯背景（capture_hash 逐格比对）；切到 .cpp 再切回，按钮隐藏/
恢复且仍只有一个。

### 4.2.17c Markdown 预览三修复：滚轮口径 / 切回空白 / 单按钮（2026-10-13）

**① 滚轮一格格太慢**：`MarkdownView::on_event` 的 Wheel 分支直接减
`wheel_delta`（一格 = 1px），而 CodeEditor/completion 等组件都是 `wheel_delta * 48`。
统一为 `- event.wheel_delta * kWheelStep`（48px/格，与全仓同口径）。

**② 预览切回源码空白**：gbcode 的预览与编辑器是**互斥声明**（同位置
不同类型元素）。dsl 的位置对齐在类型不符时会**新建**元素并销毁旧实例，
于是「预览→源码」得到的是一个**全新空编辑器**；而 `build()` 末尾的装载
逻辑按 `key == loaded_key_` 早退（key 没变），永远不会给它灌文本。
修法：`toggle_md_preview()` 关预览时 `loaded_key_.clear()`——「已装载」的
语义必须与「**当前树上那个**编辑器实例」绑定，而不是与缓冲 key 绑定；
实例被重建过就要重灌。（与 `open_path` 里编辑器未装上时清 loaded_key_
是同一条原则：灌入判据看的是「哪个实例装了什么」，不是「逻辑上装过」。）
验证：开/关循环 6 轮（12 次切换），每轮编辑器文本完整（17233 字符）。

**③ 单一预览按钮**：旧实现按开关状态换图标（eye ↔ close），两个语义挤在
一个槽位上看着像两个功能。改为图标恒为 eye，激活态只用 tooltip 区分
（「预览 Markdown」/「关闭 Markdown 预览」），点击同一个按钮开/关。

### 4.2.17d 三项框架能力补齐（2026-10-13，源自 gbcode 实战）

本轮 gbcode 集成暴露的三个问题已系统性前移到框架层：

**① `Tabs` 尾部钮的目标态同步接口**：`begin_trailing_sync()` /
`sync_trailing_button()` / `finish_trailing_sync()`——把「先清后加」的声明式
惯例内化进组件（同槽复用、hover 态保留、目标变短时 finish 收尾）。
`add_trailing_button` 仅限手搭代码一次性初始化；在声明式 configure 里用
sync 对（§4.2.17b 的「越点越多」由此根治，而不是靠调用方自觉）。
回归：`ui_tabs_trailing_sync_rebuilds_to_target`（逆向验证过：回退 finish
截断后变红，52 != 0）。

**② 滚轮步长进主题令牌**：`Metrics::wheel_step`（默认 48px/格）。
MarkdownView/ScrollView/CodeEditor/补全弹层/文件对话框全部改从主题取
（离屏兑底各自常量）——新组件不再可能写出「一格 1px」的漏乘版本
（§4.2.17c-①的病根），主题一处调全仓生效。按行滚语义特殊的 merge_view
（2 行/格）与 terminal（3 行/格）保持自有口径。

**②b 链接「产物被占用」诊断补 MinGW 文案**（2026-10-13）：本仓 Windows+
MinGW 宿主上，无头实例忘停就重编是常态路径，而 ld.lld 的占用文案
（`failed to write output …: permission denied`）不在旧检测清单（只有
MSVC 的 LNK1168/1104 与 POSIX 的 Text file busy）——裸报一句「链接失败」。
判定抽成导出的纯函数 `st::pkg::artifact_locked`，回归
`pkg_build_lock_test`（三套文案各命中 + 近似文案不误报 + MinGW 双关键词
缺一不判）；逆向验证过：去掉 MinGW 分支后两用例变红。

**②c `st test <filter>` 不重编的记载已核实修正**：现行 `run_tests` 无条件
`compile_units`+`link`（mtime 增量）——实测改源后带 filter 也会重编重链
（exe mtime > src mtime）。PITFALLS 场景 1 那条已更新为「历史记录 + 复核
方法」；本会话逆向验证时遇到的「恢复后仍红」实为 mtime 陷阱（恢复脚本
在 touch 之前落盘），与 filter 无关。

**③ dsl 同位类型切换诊断**：`ReconcileStats::type_switches` 新字段 +
结构化日志——位置对齐遇类型不符会销毁旧元素（换页合法，但元素级状态
静默丢失，§4.2.17c-②的病根）。现在每次切换都记「#id: OldType -> NewType」，
从"猜哪个状态丢了"变成"一眼看到哪次切换丢了哪棵子树"。

**②d Markdown 渲染三补齐（2026-10-13）**：

- **渲染文本可复制**：`MarkdownView` 行级拖选（MouseDown/Move/Up，选中行画半透明选区）
  + Ctrl+C 拷选中文本（无选择时拷全文原文）+ Ctrl+A 全选；`selection` 属性可读
  （自动化判据）、`select_all` 动作可 invoke；`selectable` 默认 true。字符级精确选择
  留给源码模式（那就是 `CodeEditor`）——排版行没有「位置→字节」的逆映射，
  行级已覆盖「把这段拷走」的主用例。回归：`md_view_selection_and_copy` /
  `md_view_selection_highlight_pixels`（像素：同内容仅有无选择之别，差异 >500 px）/
  `md_view_copy_action_prefers_selection`。
- **小盒图标描边下限**：`Icon::effective_stroke(name, box_size, stroke_width)` 成为
  **单一事实源**（`draw` 与测试共用）：声明值 × 盒径/24、且 ≥1.0 逻辑 px。13px 盒下
  `eye` 只剩 0.92px，抗锯齿一摊就「细弱发灰」；凡小盒图标受用。回归：
  `ui_icon_small_box_stroke_has_a_legible_floor`（直断言生产函数 + 像素墨量比
  ≥ 面积比），逆向验证过。
- **粗体走真粗体面**：`draw_text_weighted` 从「亚像素偏移二次绘制」改为
  `prefers_real_bold` + `embolden_radius` 标准路径（与 `Element::paint_text` 同口径）。
  旧法只加墨不改形，中英混排下「胖而糊」；现优选真粗体面（锐 36~37%、字面宽
  对齐浏览器参照），探不到时回退合成加粗。

### 4.2.17i 文本选中：统一原语与公共层（2026-10-14）

**需求**：框架里**每个**文字渲染组件都要能选中与复制。

**为何要单独一层**：渲染文字的组件有二十多个，而 §4.2.17g 那轮是**五个组件各写一套**
（`CodeEditor`/`MarkdownView`/`Terminal`/`Input`/`Text`）——每接一个就把同一批坑重踩一遍。
实测代价：`MarkdownView` 那套把“高亮带的垂直范围”**连错两轮**，而正确几何就在
`line_layout.hpp` 里。

#### 两个几何量（极易混用，本节最重要的一对）

`LineGeometry` 现在回答**两个不同的问题**：

| 字段 | 回答 | 口径 | 谁用 |
|---|---|---|---|
| `ink_top` / `ink_height` | “行背景要多大才**装得下**这一行” | **整个行盒**（含行距） | 行背景 / 缩进参考线 / 差异带（要连成一片） |
| `glyph_top` / `glyph_height` | “**选中高亮 / 光标**要贴住文字、不多出空白” | 字形墨迹 | 选区高亮、光标条 |

两者**必须都在**：行距 1.6 倍时墨迹带比行带矮近一整行——拿行带画选中就是
“高亮跑到字上方”（用户两次反馈），拿墨迹带画行背景就是“行间留缝”（2026-10-07 第三报）。

#### 公共层与行为层

| 层 | 位置 | 内容 | 为何分开 |
|---|---|---|---|
| 纯函数层 `st::ui::{Caret, word_range_at, nearest_codepoint, slice_line, normalize_selection}` | `include/st/ui/text/text_selection.hpp` | 端点比较 / 词界 / 最近码点 / 切片 | 与界面无关，可在无端口环境下钉死边界（UTF-8、反向拖选、空区间）；**放公共头**（原先在 `components_internal.hpp` 里，应用/子 Agent 拿不到，只能各抄一份） |
| 行为层 `st::ui::TextSelectionModel` | 同上 | 拖选状态机 / 双击选词 / `Ctrl+A` / `Esc` / **高亮带几何** | 与组件形态无关；只有“坐标 ↔ 端点”因组件而异（三个回调） |

**坐标系**：端点是 `{row, offset}`（`offset` = **行内字节偏移**），三种形态都能映射进来：
`Input`/`TextArea` 的全串偏移换算一次即可；`Terminal` 的列乘 `cell_width` 即得 x。

**接入方式**：组件持一个 `TextSelectionModel` 成员，填 `TextSelectionHost` 的回调
（`line_count`/`line_text`/`hit_test`/`span_x`/`line_box`/`line_font`/`port`），
然后把 `on_event` 的鼠标/键盘转发给它、把 `bands()` 的返回值交给 `fill_rect`。
**高亮几何由本类算**（走 `layout_line`），组件**不要**再自己推偏移。

**默认关**（与 §4.2.17g 同口径）：静态标签遍布界面，默认抢拖选手势会截断用户
想划选一大片的意图；可选中的展示型文本显式 `set_enabled(true)`。

回归：`tests/ui_text_selection_model_test.cpp`（行为层 6 用例）+
`tests/ui_text_selection_test.cpp`（纯函数层）+ `tests/line_layout_test.cpp` 的
`line_layout_glyph_band_hugs_ink_not_line_box`。均已逆向验证（回退后变红）。

**未完成**：`Table`/`List`/`Tree`/`DiffView`/`MergeView`/`TimelineView` 等只读文本的逐个接入
（机制已就绪，按需接），见 `docs/BACKLOG.md`。

#### 4.2.17i-1 Markdown 各格式字号单一真值源（2026-11-22）

**缺陷**（用户：“markdown 各种格式的文本渲染字体大小差距过大”）：字号曾是**两套口径**——
正文与标题随 `base` 缩放，而行内码/代码块/表格/语言标签取**主题绝对档**
（`font_sm=14`/`font_xs=12`/字面量 `11`）。后果不是“稍大稍小”，而是**层级关系随字号反转**
（`md_type_scale_probe` 实测，同一份文档）：

| 正文基准 | 行内码/代码 | 表格 | 语言标签 |
|---|---|---|---|
| 10px（工具卡） | **1.40×（比正文还大）** | 1.20× | 1.10× |
| 15px（界面正文） | 0.93× | 0.80× | 0.73× |
| 26px（阅读模式） | 0.54×（**只有一半**） | 0.46× | 0.42× |

同源的两个：① **行内码取全局常量**，标题里的 `code` 掉回正文字号（26px 正文下 H1 内码/H1 = 0.40，
标题里嵌了一行小字）；② **纵向度量（行高/内边距/项目符号尺寸）不随字号**，大字号下会出现
“字比行盒高”的挤压。

**修法**：`MarkdownView::derive_metrics(base)` 成为**唯一入口**——构造、`set_base_font_size`、
`apply_theme`、后台排版 worker 四处都走它；行内码按**所在块字号**派生（`size × 0.95`），
有序序号取**本行字号**，纵向度量按 `base / kMetricsAnchor`（锤点 14px）缩放。
系数：H1..H6 = 1.35/1.25/1.15/1.08/1.00/1.00，行内码·代码·表格 **0.95**、语言标签 **0.80**
（用户选定“保守”档；0.95 而非更小有实测依据：同号下等宽字体的拉丁墨迹高度只有比例字体的
**0.846**，CJK 两侧 1.000）。锤点保护：`base == 14` 时派生值与旧观感一致
（13.3/13.3/13.3/11.2）。

**观测面**：属性 `type_scale` 一次性输出整套实际生效字号（控制通道/自动化可直接断言，
不必量像素）。量尺 `tools/md_type_scale_probe.cpp`（比值漂移 ≤ 0.06、逐格式随基准严格增大、
字不高于行盒）+ 出图工具 `tools/md_type_scale_render.cpp`（同一样张在 11/13/15/20px 下并排）。

回归：`tests/ui_markdown_type_scale_test.cpp`（5 用例）。**逆向验证**：回退成主题绝对档 + 行内码
取全局常量后 4 条红（比值漂移/不随基准/标题内码/锤点值），恢复后全绿。

#### 4.2.17i-2 行尾省略号：排版宽度与绘制宽度不同口径（2026-11-22）

**缺陷**（用户：“怎么缩略了”，截图上正文行尾凭空多一个 `…`，而内容本来还有）。

`draw_spans` 里早就写着一条注释“量宽与绘制**必须同一角色**”，但**排版期**违反了它三处，
三处叠加成同一个可见症状——**行尾被 `ellipsize` 截断**：

| 漏算的东西 | 位置 | 量级（实测 13.3px） |
|---|---|---|
| 行内码按**比例**字体量、却按**等宽**字体画 | `push_spans` 的 `measure_width` 未传 role | `inline_code` 11 字符差 **+8.12px** |
| 行内码芯片的左右内边距（绘制时向外撑 2×pad） | 同处，`line_width` 只累加文字宽 | 每片段 +**7.6px** |
| 芯片内边距没算进折行判断 | 同处 | 同量 |

示意：行宽 425.84px 按排版的账“装得下 437px 可用宽”，而真实绘制宽 440px →
溢出 **15.23px** → `ellipsize` 收尾加省略号。

**修法**：把“片段宽度”的定义收在一处——`push_spans` 里的 `append_piece` 与折行判断
**同用 `span.font_role()` 量**，并在**新开一个片段**时额外计入 `metrics_.inline_code_pad * 2`
（与绘制 `x += width + pad*2` 同口径）；超宽单词的逐码点硬拆也同角色。
同源的另三处一并改对：`flush` 前缀宽（字符级选择坐标系）、`intrinsic_content_width`
（收缩后的气泡宽度）、代码行“是否超宽”判定——它们都靠 `measure_width` 估算几何，
偏小就会在另一条路径上表现成“选中偏左/气泡裁行/长代码不铺满”。

**量尺（两个坑都踩了）**：`tools/md_wrap_overflow_probe.cpp`
- 行盒（`row_at_probe`）是**内容坐标**、`draw` 的 origin 是**绝对坐标**——混算凭空差一个
  padding。第一版把“+2.35px 余量”读成了“−17.65px 溢出”，差点据此再改错一轮；
  现在把 padding 归零并断言“量到的绘制条数 ≥ 5”（防“一条都没量到”冒充全合格）。
- 哨兵用**极大值**而不是 `−1e9`：后者会把“没测”报成“巨大溢出”。

回归：`tests/ui_markdown_inline_code_wrap_test.cpp`（3 用例，桩保留“等宽 = 比例×1.12”的真实差，
否则两者在桩上互相抵消、测试恒绿）。**逆向验证**：回退三处后
`md_inline_code_never_truncates_line_tail` 立刻红（4 档字号里 3 档出现截断），恢复后全绿。


### 4.2.17h 排版宽必须等于控件宽（“选中背景错位/不随窗口适应”）（2026-10-14）

**现象**（用户：“Markdown 选中背景错位、没随窗口大小适应”）：预览态里选中一段文字，
高亮矩形跑在文字外面；把侧栏拖宽/收起，文字也不按新宽度重排。

**量化**（无头控制通道读属性 + 截图差分）：`#md-preview` 的 `bounds.width=982.4`，
而 `layout_width`（上次排版用的内容宽）只有 **733.89**；侧栏拖到 0.5 时
`bounds=614 / layout=446.68`。三分之二的高亮行直接跑到文字右缘之外。

**根因（两层，都是“宽度口径不一致”）**：

1. `Element::measure` 在 **Row 容器**里给子节点的 `max_width` 是 `kUnbounded`
   （Flex 的 shrink-to-fit 语义），真可用宽在 `available_width`——而后者**不扣同排
   固定宽兄弟**（gbcode：活动栏 44px）。`SplitView::measure` 直接取 `max_width`：
   分栏以为自己在无界空间里，退化成“两侧自然尺寸之和”（965.36），据此给子面板
   分的宽就偏小；而 `arrange` 用的是真实 rect（982.4）。
2. `MarkdownView::measure` 同样只看 `max_width`，而在无界时回落兜底常量 640；
   当它直接挂在 Column 下（侧栏收起的情形）时，整个宽度链都是无界，
   排版宽就死在 608。

**修法**（照框架已有的 `fill_width` / `ScrollView::arrange` 惯例）：

- 容器/内容型组件取宽一律走 `fill_width`（`max_width` → `available_width` → 兜底），
  不手写 `has_explicit_width() ? width : max_width`；
- **`arrange` 时用已确定的真实矩形给子面板重测/重排一次**（`SplitView::measure_with`
  抽成 measure/arrange 共用的一份几何，`MarkdownView::set_layout_width` 同理）——
  `arrange` 只给 rect、不重 measure，所以依赖宽度的排版必须在那里“补一课”。

两条约定合起来的不变式：**排版宽 == 控件宽 − padding**（每帧成立，与父容器是
Row 还是 Column 无关）。

⚠ **重测不能加“几何变了才做”的早退**：measure 阶段的粗口径宽每帧都会把子组件
按错宽重排一次；只在 rect 变化时补救 ⇒ 第二帧起不再修正，最终停在错值。
（实测：加了早退后 `layout_width` 仍为按 1280 算的 985.6，而控件宽是 982.4。）
重测本身便宜——内容型组件在宽归一到同一值时跳过重排。

回归：`ui_split_view_children_get_bounded_width_inside_row`（分栏嵌在带固定宽兄弟的
Row 里，断言给子面板的约束 == 真实分栏几何）、
`md_view_layout_width_follows_real_control_geometry`（① 直接 measure 断言
“无界上界 + 可用宽 800” ⇒ 排版宽 800−padding；② 整链断言排版宽 == 控件内容宽，
且窗口变宽后跟着变）。均逆向验证：**完整回退**后变红
（只回退 measure 一层不够——“arrange 重排”那层会把测试养绿，这是本节的实测教训）。

### 4.2.17g 文本选择：统一模型与全部文本组件落地（2026-10-14）

**统一模型**（`CodeEditor` / `MarkdownView` / `Terminal` / `Input` / `TextArea` /
`Text`+`Heading` **已全部落地**）：

选择状态 = **两个端点**（有序后即文档区间）。三个必需能力：
1. **扁平化 / 建坐标系**：选择只能建在**单一坐标系**上。三种坐标按组件形态选：
   - **字节偏移**（`Input` / `TextArea`）：`text_` 本身就是字符串，偏移
     天然跨行唯一——多行也不需要“行号+列”。
   - **`{行, 行内偏移}`**（`MarkdownView` / `Text`）：可见行是**离散字符串**
     （折行/截断产生），没有“全串偏移 ↔ 显示位置”的线性映射。
     行内另备一份**扁平文本 + 每码点前缀宽**（`Row::flat` / `flat_prefix`）。
   - **`{绝对行号, 列}`**（`Terminal`）：等宽网格，列就是天然坐标系
     （CJK 占 2 列，靠 `st::text::cell_width`）。回看缓冲与当前屏统一到一个
     行序号空间：`[0, sb_total)` 是回看、`[sb_total, +rows)` 是屏幕。
2. **命中**：控件坐标 → 端点（落在字符边界间取最近端）。
3. **回写**：端点 → x；逐行算选中文字的**实际像素跨度**，不是整行矩形；
   复制时分行切片，行间补 `\n`。

**两处必须一致的基准**（实测踩到）：

- 命中侧的鼠标 x 相对**控件左缘**，而行内 `text_x` 是**内容坐标**
  （绘制时还要加 `padding.left`）——两处不一致会让高亮比选区多（或少）一个
  `padding.left`（表现为左端多出一段行首空白）。
- **高亮的垂直范围取字形墨迹区（`ascent..descent`），不取行高**：行高含
  `line_gap` 与字体留白，用它会让高亮上下各多出一截（实测：`Terminal` 与
  `Text` 两次都被 vision 复核报“高亮比文字高/偏下”，像素量化后才定位）。

**交互契约**（各组件一致）：拖选 / 双击选词（词界用同一套 `word_range_at`）/ 
`Ctrl+A` 全选 / `Ctrl+C` 复制选中（无选区时保持旧语义：整框或整屏）/ `Esc` 清选。
`Terminal` 因 `Ctrl+C`/`Ctrl+A` 已被 shell 占用，用 `Ctrl+Shift+C` / `Ctrl+Shift+A`
（与 Windows Terminal 同款键位）。

**权限与语义边界**：

- `Input` 密码态：**与普通文本框只差字符形状**——拖选/双击选词/三击/`Ctrl+A/C/X`
  /复制/粘贴全部照常，`selected_text()` 与剪贴板拿到的是明文（与浏览器
  `<input type=password>` 一致）；区别只在**画成 `•`**。要临时看明文就点框内右侧的
  眼睛钮（`password_visible` 属性；`password_reveal` 默认开，明文态图标转主色）。
- `TextArea` 只读模式：**仍可选中与复制**（只读 = 不能改，不是不能选；
  这正是它区别于 disabled 的地方）。
- `Text` / `Heading` 默认**不可选**（`set_selectable(true)` 才开）：静态标签
  遍布界面，默认抢拖选手势会截断用户想划选一大片的意图。
- `List` / `Table` / `Tree` / `Menu` / `Tabs` **不做**文本选区：它们的语义是
  “选中一项”而非“选中文字”。

**只读属性与可写属性分离**（`Element::readonly_property_names`）：
`property_names()` 的契约是「可读写」，但 `selection` 天然只读。混在一起会让
「声明的名字必须可写」这条通用护栏必然失败；不入表又会让 `get` 读不到
（快照只遍历 `property_names()`）。两份表把这两个需求拆开：快照遍历**两张**，
`set` 只认可写表。

### 4.2.17f SplitView 给子面板的 measure 约束必须与 arrange 几何一致（2026-10-13）

**现象**：gbcode 的 Markdown 预览在**面板拉伸/拖分割条时不重排**——
控件宽从 957.8 变到 736.8（arrange 给了正确 rect），而内容高恒为 10602.30、
排版宽恒为 **608**（= `kDefaultViewWidth` 640 − padding 32）。

**根因**：`SplitView::measure` 只有一条 `loose`（全 unbounded）分支——**有界时也拿它
去 measure 子面板**。内容型组件（MarkdownView / CodeEditor / Text）拿不到可用宽时，
各自落回自己的兑底常量，排版宽因此永远是那个常量。
而 `arrange` 阶段又给了正确 rect——**arrange 只给 rect、不重 measure**，所以错就永远错。

**修法**：measure 分两条路径——
1. **两轴有界**（常规）：按 ratio 给子面板**有限**约束（主轴按比例分、交叉轴拿满），
   与 `layout_children` 同一份几何；
2. **至少一轴无界**：先用 unbounded 探自然尺寸定自身尺寸，**再用有限约束重测一遍**
  （少了这步，无界那一轴上的子组件就永远停在探测期的兑底尺寸）。

同时 `MarkdownView` 新增只读属性 `layout_width`（上次排版用的内容宽）——
「控件宽变了/排版结果没变」必须能分开看（混在一起时排查会绕远：
实测靠它才定位到 608 这个常量本）。

回归：`ui_split_view_measures_children_with_bounded_width`（探针元素记下 measure
收到的**约束值**，而不是看结果尺寸——只看尺寸会漏，因为探针的自然尺寸看上去永远合理）、
`ui_split_view_child_constraints_follow_ratio`（约束随几何变）。均逆向验证：
回退后探针读到 `kUnbounded`（差值 999999762），测试变红。

### 4.2.17e 图标口径 + Markdown 渲染重设计（2026-10-13）

**① Tabs 尾部钮图标对齐活动栏口径**（用户：“图标太丑，参考活动栏”）：

根因是**描边宽度没接上随盒缩放**——`Icon::draw` 的 `stroke_width` 默认 2.0f
（固定像素），而 `IconView`/`Button`/标题栏都传 `0.0f`（按 `stroke/24 × 盒径`
随盒缩放）。尾部钮漏传，15px 盒里 2.0px 是声明值 1.7 的 **1.18 倍**，笔画糊成一团。

修法：图标盒径改取主题 `Metrics::icon_size_sm`（与 `Button(Size::Small)`
同一 token）、线宽传 `0.0f`、命中区 26→30px 给图标两侧留边距。

**② 表格列宽与折行重构**（用户：“表格截断是灾难级的”）：

- 旧实现把列宽**等比缩放**再 `ellipsize`，长短列一起被压 → 每格以 `...` 结尾；
- 新口径三层：**列宽按权重分配**（保底取“最长不可断单元”，不是常数 48）、
  **单元格内折行**（`Cell::lines` 多行，行高取本行最高格）、
  **断行不在词内**（CJK 可逐字断，拉丁词完整）；
- 顺带修 `TextRenderer::wrap` 两处：断行后 `pen` 重算与循环累加**同口径**
  （旧实现混用整串测量与逐字累加，临界处偏一两个字符）、
  **避头尾**（`is_no_line_start`，不让 `）`/`，` 落行首）。

**③ 行内交互补齐**：链接命中/点击回调/悬停（`link_at`）+ 代码块命中
（`code_block_at`）——两者都与 `paint` 共用 `rows_`（绘制与命中不会胖滑）；
表格单元格 `span_x` 记 x 区间供命中。`selectable` 默认 true。

**链接可点：声明式宿主的通路（2026-11-11）**。`on_link_click` 是 C++ 回调，
而**XML / JS 建出来的视图拿不到它**（XML 只能写属性，JS 无法把函数挂进 `std::function`）。
于是同一个需求在声明式应用里只能二选一：绕开 `MarkdownView` 自己排版，
或者让用户看到链接却点不动。补两个对称的开关：

- `set_open_links(bool)` + 属性面 `open_links`（默认 **false**，保持“只上报、不动作”）：
  打开后点击直接交给 `st::platform::open_external`，**只放行 http/https**
  （其它 scheme 是任意程序启动面，不该由“点了文档里一个链接”触发）；
- `link_opener`（`std::function`，默认指向 `open_external`）：
  这是**可测试性接缝**——`open_external` 的副作用（启动外部程序）无法断言、
  在 CI 里会弹真窗口且撤不回来。没有它，测试只能断言“点击被消费（`handled`）”，
  而把打开那行拿掉也不会变红——实测就是这样一条**恒绿的假护栏**
  （第一版逆向验证全绿）。注入记录器后可直接断言“打开的正是这个 URL、且只一次”。

优先级：`on_link_click` 在场时**回调优先**（它做了决定就不再被动打开一次）。
回归：`md_view_open_links_switch`（已逆向验证：拿掉 `link_opener` 调用即变红）。

**④ 新增框架能力 `st::platform::open_external`**：用系统默认程序打开
URL（Linux `xdg-open` / Windows `ShellExecuteW` / macOS `open`，均经 fork+exec
不经 shell）。没有它，每个应用都会自己写 `system("start ...")`——
在 Windows 上闪黑框、且 URL 里的 `&`/引号会被 shell 解释。

回归：`md_view_table_wrap_keeps_all_cells_content`、
`md_view_table_keeps_long_words_intact`、`md_view_link_hit_and_click_callback`、
`md_view_code_block_hit`（均已逆向验证：回退修复即变红）。

### 4.2.17j 标签条紧凑度：三项可调观感量（2026-11-28）

**需求**：gbcode 的编辑器标签与终端标签“圆角大、看着不紧凑”。

**位置判断**：两个标签条都直接用框架 `Tabs`（编辑器走 `dsl::tabs`，终端在
`Terminal::ensure_children` 里内建），**没有任何应用侧参数** —— 所以改的是框架缺省值，
而不是在 gbcode 里绕。

**三个正交量**（之前只有第一个是常量，另两个藏在绘制/布局代码里）：

| 量 | 旧值 | 新值 | 缺省来源 |
|---|---|---|---|
| 标签项左右内边距 `tab_padding` | 16 | **12** | `metrics.space_md` |
| 标签项间距 `tab_gap` | 4 | 4（不变，但改成可调） | `metrics.space_xs` |
| 活动胶囊圆角 `tab_radius` | `metrics.radius_md`（10） | **`metrics.radius_sm`（6）** | `metrics.radius_sm` |
| 胶囊上下余白 | `space_xs`（4，胶囊只有 26 高） | 2（胶囊 30 高） | 常量 `k_capsule_v_inset` |
| 关闭区边长 | 22 | 20 | 常量 `k_close_zone` |

三个量都新增了 `set_tab_padding` / `set_tab_gap` / `set_tab_radius` 与同名属性面项
（`property_names` + `property_schema`），所以调一档不必改代码重编
（`set tab_radius=4` 立即生效）。显式设过之后 `apply_theme` 不再用主题 token 覆盖
（与文本显式覆盖同一条惯例）—— 否则每帧 `measure` 调 `apply_theme` 就会把参数抹掉。

**为何圆角必须独立于 `style_.radius`**：后者量的是“组件本体”的圆角，而标签条背景
透明、那个圆角**画不出来**；用户看到的圆角是每个标签项底块自己的。旧实现直接借
`radius_md`，在 26~34px 高的胶囊上已经是“圆润胶囊”，与相邻方正控件不在一个语言里。

**实测（无头 1.5x DPI，`capture` 截的应用内部画布，DPI 与主题跟真实窗口同源）**：

| 量 | 改前 | 改后 |
|---|---|---|
| 活动胶囊高（编辑区 / 终端） | 26.0 / 26.0 | **30.0 / 30.0** |
| 活动胶囊宽（编辑区 `f201890.txt` + ×） | 128.7 | **118.7** |
| 活动胶囊宽（终端 `pwsh` + ×） | 90.0 | **80.0** |
| 文字左缘距胶囊左缘（编辑区 / 终端） | 15.3 / 16.7 | **11.3 / 12.7** |
| 左侧四角缺色面积（编辑区 / 终端，像素·行，越大圆角越大） | 92 / 106 | **32 / 71** |
| 5 个编辑器标签的总占宽（标签条左缘 → 活动胶囊右缘） | 618 | **568**（−8%，每项 ≈ −10） |

后两项是**同一量法下的前后对比**（不同图不同口径不可比）：例如“胶囊右缘到标签条左缘”
在两张图上都是同一个几何点，差值 50 logical 正好 = 5 项 × 10（每项内边距少 8 + 关闭区少 2）。

量尺：`qa/measure_tabs.py`（从 capture PNG 反算胶囊矩形/内边距/圆角）。

⚠ **圆角的绝对半径在这套图上量不准**（实测代价）：胶囊是抗锯齿的，而纯色判定会系统内缩
轮廓且随底色变。三种量法给出 6.0 / 6.7 / 11.3 三个数字（且轮廓拟合的残差还能很小）。
所以这里只报**可比方向上的量**（四角缺色面积，面积 ∝ r²）与**布局量**（胶囊宽高、内边距）
——它们对同一个量法才可比。要断言具体半径就用单测（`set_tab_radius(0)` 与 `(10)` 的
底色面积差），那是无抗锯齿歧义的。

**回归**：`tests/ui_tabs_test.cpp` 的 `ui_tabs_compactness_controls_change_geometry`
（三条正交断言：内边距 → 单项宽 +2Δ、间距 → 项间距 +Δ、圆角 → 胶囊左侧内边距带的
底色面积减少）。**逆向验证**：三个量各自回退（内边距写回常量 16 / `set_tab_gap` 空实现 /
圆角写回 `radius_md`），对应断言各自变红（-16、-6、`rounded < square` 失败），恢复后全绿。

#### 4.2.17j-1 面板圆角会裁掉贴边的标签条（2026-11-28）

**现象**（用户：“gbcode 的面板圆角挤占了标签页空间”）：编辑区/终端卡片是圆角 14 的
卡片，标签条贴到卡片顶边，于是**活动胶囊的两端被卡片弧线切掉一块**（左上角看起来
“斜切”），右上角尾部动作钮（清屏/收起/「+」）也被切。

**不是“挤压布局”**：`get` 回来 `#editor-tabs` 的 `bounds` 宽 902、x=272，与卡片完全一致——
标签条没被缩小，**是被卡片的 `clip_children` 裁掉了绘制**。这是“属性全对、只有看图才
看得出”的那一类（§6.4 第二栏）。

**量化**（1.5x DPI，把卡片圆角临时设 0 做对照，同位置比像素）：

| 位置 | 被裁范围 | 量 |
|---|---|---|
| 胶囊左端 | 45 行里前 18 行受影响 | 最大 4 物理px（2.7 逻辑），向里收缩成斜面 |
| 右上尾部钮 | 18×18 物理px | 103 个差异像素（图标被切角） |

**为何会让位而不是收小圆角**：卡片圆角 14 是 IDEA 新 UI 的视觉身份，收小它（→ 8）会
让三个面板一起变方。而弧线的**横向侵占只发生在上/下各 r 行内**，标签条 34 高贴顶时
只占两端各 14px 里的前 18 行——让 4px 就够（实测：让 4 后同位置“圆角 14 vs 圆角 0”
的**胶囊左缘轮廓逐行一致**，即不再被裁）。

**改法（两层）**：
- 编辑区：`#tabbar` 加 `.padding_x = kCardCornerInset`（4）。选 `padding_x` 而不给
  `Tabs` 加内边距，是因为尾部动作钮也要一起避开。
- 终端：`Terminal` 把标签栏铺满自身宽度，故新增 `set_tabs_inset_x`（+ 属性面
  `tabs_inset`），只作用于**标签栏**（输出区不让：打字区边线本就该贴边）。

**代价**：标签可用宽 −8px（902 → 894）。

**回归**：`ui_terminal_panel_test.cpp` 的 `terminal_tabs_inset_keeps_tabs_off_card_corners`
（几何 + 属性面 + 极端值夹取）与 `terminal_output_area_is_not_inset`（反向护栏：输出区
不得跟着让）。**逆向验证**：把 `inset_x` 写回 0，第一条立刻红（差 −4），恢复后全绿。

> ⚠ 定坑位判据的教训：第一次量“圆角 14 vs 0 的像素差异”时得到 103 个差异像素，差点
> 据此断言“没修好”——那 103 个像素全在**卡片自己的角落**（圆角 vs 直角的背景本就不同），
> 跟标签一点关系也没有。正确判据是**只比对会被裁的那个东西**（胶囊左缘轮廓、图标墨迹），
> 不是“整个区域的像素差”。

### 4.2.18 悬停提示（平台级 Hint）（2026-10-11）

**问题**：图标按钮没有文字线索——活动栏七个图标、侧栏动作钮、状态栏计数格，
悬停半天什么也不说（`scm_icon_button`/状态栏的 `tip` 参数以前甚至被 `(void)tip` 丢掉）。

**做法**：把提示做成**一等平台能力**，而不是“每个按钮自己 new 个 Tooltip”。

- `Element::set_hint(text)`（子串空 = 不提示）——调用方只写一句。
- `UiRoot` 持有**一个共享气泡**：悬停的对象每次至多一个，而界面里有几百个图标按钮；
  每个元素自建一个 `Tooltip` 子元素就是几百个隐藏元素参与测量/遍历/对账。
  所有权在 `overlays_`（气泡是“浮在最上”的东西，挂进内容树会被父容器裁剪/滚动切掉），
  `UiRoot` 只留裸指针观察（与 `focused_`/`hovered_` 同一套 `prune` 契约）。
- **归属按父链向上找**第一个 `hint()` 非空的：悬停“行里的图标”与“行本身”得到同一个
  提示（与 Web 的 `title` 冒泡语义一致），否则调用方得在每一层都写一遍。
- **延时**默认 450ms（`set_hint_delay_ms`）：立刻弹会在“鼠标扫过一排按钮”时闪出一串气泡。
- 任何输入（移动/点击/按键）先收起提示；主循环静止时会因“计时中”继续要帧
  （`collect_animation_requests` 里那一行——不报的话提示永远等不到点）。

**落了哪些**：活动栏 7 个按钮（带键位：`资源管理器（Ctrl+Shift+E）`…）、
侧栏动作钮（`tip` 不再丢弃）、终端/Git 面板按钮、状态栏四个格子（说明“点一下会发生什么”）。

### ⚠ 这一轮踩中的两个计时陷阱（都已被回归钉住）

提示“什么时候弹”只有一个状态量（已悬停多久），而“多久”是从**帧**上量的——
这里连着两个错，现象一样（一悬停就弹）：

1. **`set_hint_target` 里读到的是旧时间**。它跑在**事件分发**期，而 `time_seconds_`
   是上一帧帧首写入的；拿它当基准，下一帧的 delta 就是“从上一个帧首到现在”。
   实测：鼠标在空白处停一会儿再移上按钮，**第一帧 delta = 816ms**，450ms 的延时
   被整帧跳过。修法：第一次 `update_hint` **只立基准、不计时**。
2. **`hide_hint()` 提前返回把基准重置吞了**。为“本来就没显示”优化掉的早期返回在
   `hint_target_` 赋值**之前**跑，于是基准没被重置——即使基准时机对了也会被漏掉。

**回归**：`tools/gbcode_hint_e2e.py`——初始无气泡 / 延时内不出现 / 超延时出现且
文本正确 / 移开消失 / 点击消失 / 相邻按钮文本不同；`metrics` 新增
`hint_update_calls`/`hint_last_delta_ms`/`hint_elapsed_ms` 作为计时诊断面
（“延时有没有生效”只能看这三个数：气泡何时出现是间接观测量）。

### 4.2.19 `st::xml`：通用 XML 树解析（2026-10-11）

**为何要它**：界面描述的入口（“标签 → 组件、属性 → 样式、子节点递归”）需要一个
把文本变成**不歧义的树**的层。仓里已有的是 `src/ui/graphics/svg.cpp` 里那份光标式解析器，
两者**形态不同**、各有理由（svg 需要标签原文做 `symbol` 片段与样式上下文递推），
但**尖括号扫描的知识是同一份**——而这份知识有真实重复代价：本模块第一版就在
“引号里的 `>` 不是标签结束”上踩了一次，而 svg 那份早就处理过。

**接口**（`include/st/xml/xml.hpp`）：`Node`（名字/保序属性/子元素/文本/行号）+ 四个便利
取值（`attr`/`attr_number`/`attr_or`/`attr_bool`）+ `children_named`/`child`；
`parse(text)` / `parse_file(path)` / `escape()`。

**三条设计取向**（都是“踩过才知道该这样”）：

| 取向 | 理由 |
|---|---|
| **容错而非严格** | 这是**资源装载**路径，不是协议校验路径：漏个 `</Row>` 不该让应用起不来。未闭合标签自动收口、认不出的构造跳过 |
| **但容错必须留诊断** | “静默收口”会让“少写一个 `</Row>`”永远看不到——树的形状看着正常、只是内容跑到另一层。所以自动收口时**仍然写 `Error`**（含行号） |
| **产出自持字符串** | 解析期用 `string_view` 零拷贝，产出时拷进 `Document`——调用方不必担心源文本生命周期（`load_file` 读完就能释放） |

**`Node` 的属性保序**（`vector<pair>` 而非 `map`）：属性顺序是作者意图的一部分
（对照原文调试、序列化回去稳定），而 `map` 会按字典序重排。

**回归**：`tests/xml_test.cpp`（15 例）——其中 4 例是**第一版就写错、被测试当场抓出**的：

1. `find_tag_end` 没跳过引号内的 `>`（`<A label="a > b"/>` 被截断）；
2. 多顶层元素的合并判据写反（拿 `root.name.empty()` 当“还没包起来”的标记，
   而第一个顶层元素的 name 就非空 ⇒ `<A/><B/>` 出 `root=A, children=B`）；
3. 结束标签自动收口时**没有任何诊断**（静默丢结构）；
4. 深嵌套护栏（→256 层）与空输入/纯空白输入。

### 4.2.20 XML → 界面树（`st::ui::build_from_xml`）（2026-10-11）

**为何要它**：在这之前写界面只有两条路——C++ 声明式（`dsl::row/column/custom<T>`）或
JS 声明式（`declarative.js`）。前者要求会 C++，后者只能经 JS 那套包装（44 个组件里
覆盖 15 个）。有了这一层，“界面长什么样”可以**完全写在 XML 里**。

**与既有两条路的关系**（这是它存在的理由，不是重复）：

- 建的是**同一种元素树**（落点一致），之后照样吃 `apply_properties` / 选择器 /
  控制通道 / 脚本——于是三条路可以混用（XML 树里插一棵声明的子树，反之亦然）。
- 属性**走 `ui::apply_properties`**（协议 `set` 的同一份实现），不另立第二套属性名。

**未识别项如实报告**：认不出的标签、认不出的属性都进 `XmlBuildReport`（含行号）。
语法上的小毛病（少个 `</Row>`）容错，**语义上的错**（`<Buton>`、`colorr="red"`）必须说出来——
否则界面只是“少了一个按钮”，而没人知道为什么。

**两类拒因必须分开**：`X.foo`（名字不认识）与 `X.foo 的值没被接受`（名字认得、值不合法）
的修复动作完全不同（查文档换真名 vs 查枚举表改值），所以 `RejectReason` 把它们
分成 `unknown_name` / `invalid_value` 两类。

**三个特殊点（都不是“普通属性”）**：

| 属性 | 处理位置 | 为何不能当普通属性 |
|---|---|---|
| `animate` / `animate_delay` | `apply_one` 里直调 `Element` | 起播带副作用（重置起点/标脏/请求续帧），做成属性会“每帧重设 = 每帧重播” |
| `elevation` / `variant` / `radius_mode` / `control_size` / `density` | `apply_properties` → `Appearance` | 是**档位**不是数值：要过 token 解析（抬升=表面+阴影+高光三联动） |
| `surface` | `Element::apply_declared_overrides` | 必须在组件自己的 `apply_theme` **之后**回放，否则被变体色盖掉 |

### 4.2.20.1 主题派发两层：`refresh_theme` / `apply_theme`（2026-11-10）

**缺陷与根因**：`<Button surface="alt"/>` 报“应用成功”、`surface()` 读回也对，
但 `style().background` 仍是变体色——**静默失效，报告干净**。

根因是结构性的：72 个组件覆写 `apply_theme`，其中**只有 7 个转调基类**。
而基类里那三层统一处理（`apply_surface` / `apply_appearance` 回放 / `apply_text_overrides`）
就在 `apply_theme` 里——于是它们在其余 **65 个组件上全是死代码**。

**不采用的修法**：让 72 个组件都记得转调基类。那是靠**约定**保护的不变式，
新人加组件时必漏（那 65 个就是历史证据）。

**采用的修法**：把调度点拆成两步，第二步只在一处：

```cpp
void refresh_theme(const Theme& theme) {      // 非虚：唯一调度入口
  apply_theme(theme);                         // 虚：组件写自己的变体色/尺寸
  apply_declared_overrides(theme);            // 非虚：统一回放显式声明
}
```

顺序就是语义，且必须固定：

1. **组件自己的 `apply_theme`**——写变体色/默认尺寸（Button 的主色、Card 的描边…）
2. **`surface`**——显式要求的底，盖组件默认
3. **`appearance` 规则回放**——CSS 级声明，再盖一层
   （`elevation` / `variant` / `radius_mode` 这类**档位**也走这条）
4. **显式 `fill` / `border_color`**——比档位更直接，**必须最后落**
5. **文本覆盖最后**——任何路径写进去的颜色都不该盖过用户直接设的

于是优先级变成**结构保证**：**显式声明 > 组件默认**。

### 4.2.20.2 为何 `fill` 必须排在 `appearance` **之后**（2026-11-19）

**缺陷**：`BoxProps.fill` 与 `elevation` 同时给时，`fill` 读回被替掉。
实测：`fill = 纯白(255,255,255,255)` + `elevation = Flat` 读回 **`254,254,255`**
（主题 `Base` = `#FEFEFF`）；去掉 `elevation` 则读回 `255,255,255`。

**根因**：`elevation` / `variant` 是**档位**，走 `apply_appearance`，而它会用
`tokens.elevation_surface(level)` 重置 `background`（`Flat` → `Base`）。
若 `apply_declared_paint` 排在它之前，声明的纯白就被档位色盖掉。

**为何难查**：两者 alpha 都是 255，只断言 `background.a` 完全看不出问题；
而且中间还隔着玻璃参数（`backdrop_*`）与主题刷新，现象表现为
“玻璃气泡灰灰的、不通透”——与背板滤镜的缺陷**同症状、不同因**。

**修法**：交换顺序，`apply_declared_paint` 排到 `appearance` 回放之后。
语义上也更正确：`fill` 是比档位更**直接**的要求（与 `surface` 口径一致：
“两者都给时它优先”）。

**回归**：`tests/ui_glass_card_invariants_test.cpp` 的
`glass_card_fill_survives_theme_refresh`（逆向验证：把顺序改回去即变红）。

### 4.2.21 玻璃与背板渐变的主题令牌（2026-11-19）

半透明/玻璃元素的观感建立在“背后有层次”上，而那层**颜色必须与主题同时成立**：

| 令牌 | 位置 | 亮色 | 暗色 |
|---|---|---|---|
| `backdrop_gradient` | `Theme` | 暖米→冷蓝（亮度 214~252） | 暖黑→冷蓝（12~26） |
| `glass_fill` | `Metrics` | 纯白 α=255 | 白但 **α≈18%** |
| `glass_tint` | `Metrics` | 0.22 | **0.42** |

两个声明式开关（`Style::use_theme_backdrop` / `Style::theme_glass`）让元素在**下发主题那一步**
取当前主题的值——`build()` 在换肤时不会重跑，在那里写颜色拿不到新主题。

**为何 `glass_fill`/`glass_tint` 必须分档（实测）**：暗色沿用亮色档时，
气泡内亮度 **73.7** vs 背景 **23.0**（亮 50）——看上去是一块“发辉的灰纸”。
换档后降到 **40.0 vs 23.0**（亮 17），而亮色档不受影响（保持 +3.3）。

**优先级**：`theme_glass` 只填**缺省值**，显式 `fill` 仍然盖过它。判据直接查存档
（`PaintDeclarations::fill.has_value()`）——**不需要**再用 `fill_override_from_declaration`
区分“谁写的”：2026-11-23 起 `apply_theme_glass` **不再写入存档**（只写 `style_`），
存档恒等于“调用方声明了什么”，单一事实源。

同一轮因此删掉的两个字段（都是“每帧重算 + 回写存档”的产物）：

| 字段 | 它原来防什么 | 为何不再需要 |
|---|---|---|
| `fill_override_from_declaration` | 玻璃档与显式 `fill` 共用 `fill_override`，第二帧分不清谁写的 | 玻璃不再写存档 |
| `top_highlight_base_alpha` | 高光合成会回写存档（`a` 已乘 `strength`），下帧再乘就逐帧衰减到 0 | 不再回写 ⇒ 强度恒为原始值 |

**顺序也变了**：`apply_theme_glass` 从“声明回放之前”移到**之后**——它必须让步于显式声明。

**存档被声明重写后必须申请主题刷新**（2026-11-28）：

`set_top_highlight_override` / `set_backdrop_tint_declared` 这类“写声明存档”的入口，
写完后**必须调 `request_theme_refresh()`**。

没有这一步时，声明式界面会出现一个只在**特定路径**才现形的缺陷：

1. 样式串里只给强度（`highlight 0.85`）——`apply_declaration` 往 `Style::top_highlight`
   写**白色占位** `{255,255,255,a}`，真色由 `apply_theme_glass` 拿主题 `glass_highlight` 合成；
2. 声明式每帧回放样式串，于是占位色被**每帧重写一次**；
3. 而 `apply_theme_tree` 只在「主题版本变了 / 本元素申请了刷新」时调 `refresh_theme`。
   元素按 key 复用后版本已同步 —— 合成就**再也不会跑**，白色占位直接上屏。

实测现象（用户报「气泡样式不一致」）：同一份 `kBubbleStyle` 的两个气泡，一个顶边是
主题蓝 `rgb(160,192,254)`、另一个是白 `rgb(253,251,248)`；且**页面一变动就自己恢复**
（那次变动申请了刷新）。元素级缓存让缺陷只在“同 key 复用且本帧未申请刷新”的路径上
出现，所以看起来像“有时有蓝边框、有时没有”。

回归：`tests/ui_glass_highlight_theme_synthesis_test.cpp`（三条，均已逆向验证）。
中间那条必须**先让主题落稳、再单独回放样式串**——每帧 `set_theme` 会让版本号递增、
条件①恒真、缺陷永远测不到（实测过：那样写恒绿）。

**玻璃配置的字符串形式**：`glass="blur:8,tint:0.22,refraction:20"`（XML / 控制通道 /
`BoxProps::glass` 三处共用 `apply_glass_shorthand` 一个解析器）。为何不逐字段：
漏写一个就静默半开（只给 blur 忘了 tint → “模糊但实心”），而一条声明天然原子。

`apply_theme` 仍自己做一遍统一层（单测/不上树的元素直接调它时行为不变）；
两处都是幂等赋值，重复跑无副作用。`UiRoot::layout` 调 `refresh_theme`（不是
`apply_theme`）——这一行就是全部缺陷的分界。**何时调**见 §4.2.6（只三处）。

**回归**：`tests/xml_ui_test.cpp` 的 `surface_lands_on_components_that_own_their_background`
必须**走 `UiRoot::layout()` 真实链路**。直接调 `refresh_theme` 会绕过调度点，
于是“调度点调错函数”测不出来（实测：把调度退回 `apply_theme` 后直调版测试仍全绿）。

### 4.2.20.1.1 通用属性面：三张表必须都能下落（2026-11-10）

同一类结构性缺陷的第二个面（上一个面是主题派发）：
**覆写时不转调基类，于是基类的能力在一个个组件上静默消失**。

实测（75 个组件逐个建树）：

| 方法 | 覆写数 | 转调基类 | 后果 |
|---|---|---|---|
| `apply_theme` | 72 | 7 | `surface` / `appearance` / 文本覆盖在 65 个上是死代码 |
| `get_property` | 58 | 13 | 动画五项 / `hovered` / `color` 在 45 个上读不到 |
| `property_names` | 66 | **0** | 通用名在全部 66 个上不入表 |

合计缺失 **462 项**。现象是 `get animation` 返回空，而元素明明在播动画——
很容易误判成“动画没起播”。

**修法不是让 93 处都记得转调**（那是靠自觉保护的不变式，新增组件必漏）：

- 调度点收口：`refresh_theme`（非虚）包住 `apply_theme`（虚）——见上一节；
- 名字表给**辅助函数**：`with_universal(...)` / `with_universal_readonly(...)`；
- `get/set_property` 的尾巴改成转调基类（脚本批量做，逐处核对）。

**两张名字表不得重叠**（既有契约 `contract_property_name_lists_are_well_formed`），
所以辅助函数分两个：可写组与只读组各并各的。

#### 哪些通用名能并给所有组件

不是“基类支持就能并”。两条既有契约把范围卡得很死：

1. “表里声明的名字，`set` 必须生效（填任意字符串）”
   —— `ui_actions_set_changes_all_declared_string_properties`
2. “表里声明的名字，`get` 必须读得到”
   —— `scene_view_reports_property_surface`

于是：

| 名 | 处置 | 理由 |
|---|---|---|
| 动画五项 / `transition` / `hovered` / `hover_progress` / `hover_effect` | 只读表 | 写它无意义 |
| `color` / `font_size` / `weight` | **不下发**，但仍可写 | 值必须合法（颜色要解析、字号 >0、字重是枚举）——拿 `"测试值"` 填必败 |
| `color_override` / `tone_override` | 只读表 | 未设时返 `nullopt`（“没设过”是信息，不该伪造成空串） |

所以 `kUniversalPropertyNames` 当前是**空的**：没有哪个通用名能同时满足两条。
空表不会颁假契约，比收错名静默失效好。

#### 第三个面：“能读但不能写、也看不见”

上面那张表把 `color` / `font_size` / `weight` 定为“**不下发但可写**”——而这句话在
实现上曾经不成立，因为**三处各持一份名单**：

| 面 | 修前 | 后果 |
|---|---|---|
| `get_property` | 回退基类 → 能读 | ——（所以看着“好像支持”） |
| `apply_properties` 名字识别 | 只看 `property_names()` | `set color` **不生效**（`known=false`，根本不调 `set_property`） |
| `element_snapshot` | 只遍历两张名字表 | 快照里**没有** `color` 这个键 |

实测（探针）：`set color=#ff0000` 返回失败、读回还是旧值、快照里连键都没有。
调用方（尤其自动化）靠快照判断“改成了什么”，缺一个名就是一次静默失明。

收口：`Element::is_base_writable_property` 是**唯一名单**，三处共用：

1. `Element::set_property` 的 `base_accepts`
2. `apply_properties` 的 `known` 判定
3. `element_snapshot` 补一轮（名字表里已有时跳过，不重复）

护栏：`base_writable_properties_are_readable_writable_and_snapshotted`
（三个面逐个断言 + 负面断言“非法值仍要拒绝”）。逆向验证两面各能变红：
名字识别去掉 → `changed.size() > 0` 红；快照那轮去掉 → `color != nullptr` 红。

#### 一个显式例外：`IconView`

图标的“大小”是**直径**（`diameter`）不是字号。它刻意不包 `with_universal`，
`set_property` 里也显式拒 `font_size`/`weight`/`color`——否则“直径 vs 字号”
这条语义边界会被抹掉（护栏：`ui_icon_diameter_is_not_font_size`）。
代价是图标读不到 `hovered`/`animation`；那是**已知取舍**，不是遗漏。

### 4.2.20.2 样式词表只能有一份：`Variant` 分叉事故（2026-11-10）

**症状**：相期右上角「全部忽略」按钮（`variant="ghost"`）**多出一块蓝紫渐变底**，
与旁边的「去授权」主按钮同色。截图逐像素比对：两者的渐变端点落在同一段色。

**探针看到的却是另一回事**：

```
bg_alpha=0        // style.background 全透明——ghost 语义，正确
gradient=yes      // style.background_gradient 上有主色渐变——残影
get(variant)=primary   // 读回来是 primary，而 XML 写的是 ghost
建树报告 clean=true    // 全绿
```

四层缺陷叠加，每一层单独都“看起来正常”：

1. **两套同名枚举**：`ui::Variant`（`styling.hpp`，CSS 式 8 档）与
   `Button::Variant`（`button.hpp`，5 档）互不转换。`ui::Variant` 甚至**没有任何组件消费**。
2. **两套写入口**：`apply_appearance` 写 `style.background`，`Button::apply_theme`
   写自己的 `variant_` 成员 + 渐变。两层各写一半，谁也不清另一半。
3. **清场写在错的分支里**：`background_gradient.reset()` 原先只在 `case Variant::Primary`
   内部。于是 Primary→其他档位**永不清渐变**（gbcode 侧栏开关 `set_variant(on?Soft:Ghost)`、
   初值 Primary，全是这个形态）。
4. **两处值表不同步**：`apply_appearance_field` 的值表漏 `soft`（`variant="soft"` 静默失效）；
   `get_property("variant")` 只读成员 `variant_`，对着 XML 说谎。

**没有任何单测能拦住它**：每个组件只测自己那套词表，两条通道各自内部自洽。
缺陷只在**两份词表叠在同一个元素上**时才显形。而 `paint_box` 的规则是
**渐变优先于纯色**，于是“透明底 + 残留渐变”在屏幕上就是一块实色。

**定调（回答“统一还是加前缀”）**：**统一为 CSS 式，不加前缀**。
理由：两份词表的并集只差 1 档（`Soft`），`Secondary` 与 `Neutral` 语义全同——
加前缀等于把“两份真源”制度化，以后每加一个档位都要写两遍。

**四层根治**（逐层对应上面四条）：

| 层 | 动作 | 落点 |
|---|---|---|
| 词表层 | 删 `Button::Variant`，改 `using Variant = st::ui::Variant`；`ui::Variant` 补 `Soft` | `button.hpp` / `styling.hpp` |
| 入口层 | 新增 `Style::set_solid_background()` / `set_gradient_background()`：**底色与渐变原子绑定**，写谁就清对方 | `style.hpp` |
| 清场层 | `apply_appearance` 的 variant/elevation 分支全走新入口（清场不再挂在某个 case 里）；`apply_surface` 四档同理 | `styling.cpp` / `element.hpp` |
| 读回层 | `get_property("variant")` **声明优先**；`apply_appearance_field` 改为遍历 `variant_name()` 反查（消除漏项） | `basic.cpp` / `actions.cpp` |

**关键不变式**：`paint_box` 里“渐变优先于纯色”这条规则**没有错**（它表达的是
“铺了渐变就用渐变”），错的是“能同时存在且互不知情”。所以修法不是改绘制规则，
而是**让两个字段不可能同时为真**——`set_solid_background` / `set_gradient_background`
是仅有的写入口。

#### 统一过程中暴露的一处真回归（已修，记录在此以免重蹈）

把按钮取色改成“统一走 `Tokens::variant_colors`”后，**主按钮丢了双色渐变**
（实测：像素从 `(73,91,223)→(15,131,157)` 变成整块 `(74,90,224)`）。

原因：词表当时只描述**纯色**（`background/border/text/hover/pressed`），
而“主色→强调色”的渐变原本写在 `Button::apply_theme` 里。一旦改成从词表取色，
那句话就没人说了。更阴的是 `apply_appearance`（`refresh_theme` 第二步）
在声明回放时又调一次 `set_solid_background`，把组件侧任何残留渐变也清掉。

**修法（不是“把渐变写回按钮”）**：把渐变提进词表——`VariantColors::background_gradient`。
理由：它是**品牌语义**（`--user-grad` 的落点），与“主色用哪个蓝”同层，
必须在所有用主色的地方一致。留在组件里等于把一条样式规则抄进某个控件，
改词表的人看不到它，也不会有测试拦住“改完两边不同”——**那正是本次事故的同一种病**。

两条教训：

1. **“统一词表”必须连带统一该词表描述的完整外观**。只统一颜色、不统一渐变，
   等于把一份外观拆成两半，两半各自会漂。
2. **护栏的判据要沿被测对象的几何轴取**。第一版渐变断言在水平中线上取两点，
   而渐变是 `(0,0)→(1,1)` 对角的——两点恰好同一条等值线，于是“有渐变”被报成纯色。
   这种失效最贵：它让人去改本来没问题的代码。改成取**左上/右下两角**才成立。

**护栏（三道，全部做过逆向验证）**：

1. `tests/ui_variant_pixel_test.cpp`——**像素级**逐变体断言。
   Ghost 判据是“与父容器底色逐位相同”（“没有底”的唯一可验证事实），
   Primary 判据是“左右两端不同色”（真的有渐变）。任何只查 `style.background`
   的测试都不可能发现本缺陷——读回完全正确。
2. `st lint` **L19**：组件头文件里不得出现 `enum class Variant/Elevation/RadiusMode/
   ControlSize/Density`。注入违规 → 报错；恢复 → 不报。
3. `XmlBuildReport::ineffective_attributes`：属性**被接受但回读不一致**时报出来，
   且**计入 `clean()`**——“收下了没生效”比“拼错名字”危险（后者会报 unknown_attributes）。

**教训（写进 CONVENTIONS）**：同一个语义只能有一份词表。不是“两份保持同步”，
而是“只能有一份”——同步是靠人记的，词表歧义是结构性的。

### 4.2.21 脚本桥（`st::ui::ScriptBridge`）：JS 调 C++（2026-10-11）

**补的是哪一块**：在此之前脚本只能读快照/写属性/绑事件（`script_api.js`）与声明式建树
（`__d_*`），**不能调应用自己的 C++ 函数**——而“JS 写界面逻辑、真实能力留在 C++”
正是这套架构的分工。没有这一层，纯 JS 应用只能是个演示。

三件事：`expose("fs.read", fn)`（点号→`app.fs.read` 命名空间）、`load(path)`（带路径的
失败原因）、`call(fn, args)`（反向：C++ → JS）。同时提供 `ui.set/invoke/query/exists/build/
append/clear` 六个便利函数（**薄包装** `apply_properties`/`invoke_element`，不另立语义）。

### 4.2.22 这一轮抓出的缺陷（都是“静默失败”类，全部有回归钉住）

| # | 现象 | 根因 |
|---|---|---|
| 1 | `__bridgeBuild is not a function` | `expose` 的 `valid_name` 拒下划线开头（框架自己的原语被自己的校验拒了）——而 `expose` 只返回 bool，失败无痕 |
| 2 | 同上（修①后仍不函数） | 注册路径**总**把真名换成 `__bridge_N`（那是给命名空间名用的）——不带点号的全局名被改了名 |
| 3 | `ui.build('Row')` 报“没有这个组件类型” | JS 建树不认 XML 的别名（`Row`/`Column`/`Icon`/`Progress`）——“XML 能写、JS 不能建” |
| 4 | 传入的 `id` 被覆盖成 `auto-Panel` | **`id` 不在属性面里**（元数据），`apply_properties` 静默忽略它 |
| 5 | 勾选框点了没反应 | JS 绑的事件名 `change` **不存在**（框架只有 `click`）——`on` 只存“选择器+事件名”，静默永不触发。**现在注册时直接报错** |
| 6 | 勾选框点了又弹回原状 | 重建式渲染下**同一元素同一事件被绑两次**（`toggle` 调两次）——句柄 `.on()` 内置去重 |
| 7 | `row.append(...)` 报 `not a function` | `handle.append` 返回 `$(新id)`，而快照是**上一帧**的树、新元素还没进去，拿到“空句柄”。改为直接用桥返回的元素信息造句柄 |
| 8 | 底部那条跑到窗口中间 | `WindowFrame::content()` 没 `grow`——内容槽只占“内容高”，而调用方看自己的子树是满的，极难定位 |
| 9 | `ui.append` 报“父或子元素不存在” | `remove_child`/`add_child` 是移动语义；`append` 前子元素必须先有宿主（已按此实现） |

### 4.2.23 清账轮新增的框架能力（2026-10-11）

| 能力 | 位置 | 一句话 |
|---|---|---|
| **行尾注解** | `CodeEditor::LineDecoration::end_text` | 行尾附加文本（blame 的作者/日期、内联提示）。**装不下就不画**——截断的半句比不画更让人困惑 |
| **行内区间底色** | `LineDecoration::inline_ranges` | 字节偏移区间的行内高亮，画在**字符之下、选择之上**；色取该行带色（让“行改”与“字改”是同一色的两层强度） |
| **行内字符级差异** | `st::text::diff_inline` / `refine_inline_diffs` | 按**码位**切（字节级 LCS 会把汉字切成 2+1，高亮错位）；相邻改动归并成区间（逐字符一段会出现缝） |
| **撤销栈** | `st::edit::UndoStack` | 命令对象 + 游标 + 合并窗口；三条语义各自对应一个静默错（见 `BACKLOG.md` 已完成段） |
| **二维视口** | `st::ui::Viewport` | 缩放/平移/棋盘格底。坐标换算 `view = (content - pan) * zoom` 是**唯一对外契约** |
| **取色器** | `st::ui::ColorPicker` | HSV 面板 + 十六进制 + 吸管；灰阶时**保住色相**，解析失败**如实拒绝** |
| **三方合并** | `st::text::merge_three_way` / `merge_apply` | 五态区段；`BothSame`（两侧同改）**不是冲突** |
| **时间轴模型** | `st::ui::timeline::Model` | 多轨道 + 换算 + 命中优先级（播放头 → 修剪边缘 → 片体）+ 像素阈值吸附 |
| **品牌区** | `TitleBar::set_brand` | 独立一格（不再复用 `leading` 槽）；宽度用**保守估宽**（不依赖量尺） |

### 4.2.24 C 轮新增的能力（2026-10-11）

| 能力 | 位置 | 一句话 |
|---|---|---|
| **三方合并** | `st::text::merge_three_way` / `merge_apply` | 五态区段（`BothSame` 不算冲突）、逐块取舍。与 git 无关（配置/翻译稿合并同形） |
| **合并视图** | `st::ui::MergeView` | 三栏 + 每段"取我方/取他方" + 未决定冲突计数与 F7 跳转 |
| **时间轴视图** | `st::ui::TimelineView` | 标尺/轨道/片段/播放头；拖体=移动（只改 `start`）、拖边缘=修剪（左缘同步 `source_in`）；头部栏可关（`set_show_track_headers`），片段可按内容着色（`Clip::tint`） |
| **帧内输入合并** | `st::ui::InputCoalescer` | 一帧内的多次指针移动并成一次派发；**保留首尾**（只给最新会丢整段路）；拖拽期间不合并 |
| **视频解码** | `st::ext::VideoDecoder` | `ffmpeg` 子进程抽帧与元信息；探测不到如实 `Unsupported`。定位是素材查看，不是播放 |
| **用例异常边界** | `test_runner.cpp` | 用例里未捕获的异常记 FAIL 并继续，不再 `terminate` 整个测试进程 |

### 4.2.25 TimelineView 播放头静默写入口（2026-10-16，caiyun 拆解步骤 2）

**缺口**：播放头此前有两个写口——交互路径（拖拽/点标尺，组件自发回调）与控制协议
`set_property("playhead")`（timeline_view.cpp，写 Model + mark_dirty + **发**
on_playhead_changed）。但「时间真值源在宿主手里」的集成形态（播放循环每帧推进、
检查器滑杆、步进）需要一个**不发回调**的写口：若走 set_property，会形成
「写→on_playhead_changed→宿主 refresh/再写」的推拉回环（caiyun 换件方案 S2，
docs/caiyun_timelineview_refactor_plan.md §③/G21——任何「数据在别处」的时间轴应用
都会撞上，非 caiyun 特有）。

**接口**：`set_playhead_external(timeline::Millis)`——写 Model + `mark_dirty()`，
零回调；只标脏不标 layout_dirty（播放头移动不需要重排）。「谁该用哪个」的判据写进
头文件注释：交互→组件自发；控制协议→set_property（对外通知口径）；宿主主循环
推进→本入口。Model 层零改动（`Model::set_playhead` 裸写入口本就存在，timeline.hpp）。

**回归**：`timeline_view_set_playhead_external_updates_silently`（三断言：写后
Model/属性面双读回新值；回调计数器全程为 0；dirty 标记置上 + 新位置像素佐证。
末尾 set_property 对照组证明计数器判据真能抓到「回调被触发了」，静默写也不干扰
后续交互路径的正常回调）与 `timeline_view_set_playhead_external_marks_dirty_not_layout`
（重绘分寸：dirty 但非 layout_dirty）。逆向验证三变体均必红后恢复回绿：
改回触发回调→计数器断言红；去掉 mark_dirty→dirty 断言红（像素佐证仍绿——
测试 Fixture 直调 paint 绕过帧调度，恰好证明 dirty 标记才是正确主判据）；
不写 Model→值断言红。

### 4.2.26 TimelineView 头部栏开关与片段着色（2026-10-16，caiyun 拆解步骤 5）

两件通用视图自由度（方案 S4/G11 + S5/G7，
docs/caiyun_timelineview_refactor_plan.md §④步骤 5）：不是所有时间轴都要 88px
轨道名前缀栏，也不是所有领域都接受单一主题色片段——但它们都是**展示层开关**，
不含任何领域语义（“按内容配色”的具体色值由宿主填，组件只提供接口）。

**头部栏可关**：`set_show_track_headers(bool)`（默认 true，存量行为不变）。几何面
**全部**经 `lane_rect()/ruler_rect()`（头部栏宽度是那儿的局部变量，不散落在
命中/绘制/滚动各处）——开关只改一个偏移量；命中坐标随 lane 左缘整体平移，
「点同一个 x 命中同一个时刻」的换算关系在开关前后保持。属性面同步：
`track_headers`（严格 true/false 口径，与 `snap`/`trim_handles` 同一套）。开关用
`mark_layout_dirty`（lane 宽度变了，Model 的 `viewport_width` 要重新同步）。

**片段着色（数据接口，非绘制效果）**：`timeline::Clip::tint`
（`std::optional<math::Color>`，默认 `nullopt`）——宿主按内容填色（生成器色/
级别色/轨道类型色）；`nullopt` 走主题令牌 `primary_soft`，**不填它就是旧形态**
（零破坏：几何/命中/吸附/导出全不看它，model 测试钉住“默认零变化”）。绘制侧
的层次结构保持：选中=主题选中色（组件状态语义，不被宿主配色夺走）；
hover=基色提亮一档（`lighten(0.10)`，提亮系数是组件的、基色是宿主的，两者叠加
不互相劫持；提亮跟随基色现算而非预存主题色——tint 后每个片段基色可能不同，
悬停色随之从 apply_theme 的成员变量改为 paint 内现算）。

**回归**：`timeline_clip_tint_is_optional_data_only`（model 层：默认 nullopt、
set/mutable/reset 往返、不改换算/命中/吸附/时长）与
`timeline_view_track_headers_toggle_collapses_prefix_column`（关后 lane 左缘=组件
左缘：播放头同时刻右移整幅头宽、原头部栏区域像素变为片段本体色、原头部栏区域
的 x 在关态命中 400ms/开态不消费、属性面严格口径）与
`timeline_view_clip_tint_paints_and_default_stays_theme`（两片段不同 tint 块内
像素可区分、默认 nullopt 仍主题色、几何不变、hover 提亮与选中色在 tint 上叠加）。
逆向验证两变体均必红后恢复回绿：lane_rect 开关退化→头部栏用例的像素断言红；
paint 忽略 tint→着色用例的「可区分」断言红——测试对两条特性都有独立判别力。

### 4.2.27 TimelineView 编辑委托通道（2026-10-16，caiyun 拆解步骤 4）

**缺口**：内置组件的编辑一直是「直写自持 Model，改完才回调」——真值源在宿主
手里（工程文件/Project）的集成形态下，宿主既无法否决也无法同步外部真值源
（方案 S1/G15/G16：任何「数据在别处」的时间轴应用都会撞，非 caiyun 特有）。

**接口**：嵌套抽象 `TimelineView::EditDelegate`（三纯虚回调）+
`set_edit_delegate(EditDelegate*)`（`nullptr` = 卸下回直写；不持有所有权）：
- `move(track, clip, new_start) -> bool`：目标是拖拽想达成的**绝对新起点**（非
  增量——增量口径会把快照知识泄漏给宿主）；返回 false = 宿主拒绝该编辑。
- `trim(track, clip, Edge, time) -> bool`：`Edge` 是嵌套窄枚举（Left/Right，与
  命中面 ClipPart 分开——「trim 收到 Body」在类型上就不可能）；`time` 口径为
  Left=新起点、Right=新**结束时刻**（start+duration）。返回 false = 拒绝。
- `snap(candidate, exclude) -> Millis`：吸附随编辑权一并移交（吸附点在真值源里）
  ——不吸附就原样返回；返回什么组件用什么（吸附的最终解释权在宿主，无法拒绝）。
  `exclude` 是被拖片段拖拽前的起点（排除自片段语义换成时间口径）。

**帧序语义**（改顺序 = 改语义，用例钉死）：挂 delegate 时 Drag 三分支
（Body/Left/Right）走「①算目标（含 delegate->snap）→ ②乐观写投影（拖拽跟手的
绘制来源）→ ③交宿主裁决；true=投影保持目标（或宿主回调里 set_tracks 重建的新
投影——宿主的值永远最后落笔）；false=把投影恢复到**本帧裁决前**存档（净效果
= 自持 Model 不动）」。恢复带 **id 守卫**：宿主回调里重建投影后同下标可能是另一
个片段，把旧存档写到它头上正是「下标当身份用」的坑（PITFALLS 场景 5 同族）；
id 不符时不动投影（宿主的重建结果就是它要的投影）。命中与绘制仍读自持 Model
（投影）。不挂 delegate 时全部路径字节不变（gallery 卡与全部存量用例零改动
——本步硬约束）。

**与 S3 的交互契约**（写给步骤 3 合并时）：挂 delegate 时宿主每帧重建投影是常态
预期（重入说明已写进 set_edit_delegate 注释），S3 的「陈旧快照即复位 drag_」
判据在委托形态下**不适用**（合并时须豁免）——否则宿主重建会把正在进行的拖拽
中断掉。

**回归**：六例用例组（ui_timeline_view_test.cpp 尾部，自带 RecordingDelegate
记账桩）钉住全语义：① move 接受→投影=目标+回调发+像素佐证；② move 拒绝→三字
段回到裁决前+回调不发；③④ trim 同型两例（出点接受/入点拒绝——入点拒绝连
source_in 一起回滚）；⑤投影重建：宿主回调内 set_tracks 后宿主值存活、且下一
次拖拽快照取自重建后投影（重建不断拖拽）；⑥吸附通道口径（candidate/exclude
可验证）+不挂 delegate 时零调用保底。逆向验证：临时把裁决结果改成无视否决
（等价回退直写语义）→ 两个否决用例精确变红、其余四例绿 → 恢复后全绿。

### 4.2.26 TimelineView 投影刷新防线（2026-10-16，caiyun 拆解步骤 3）

**缺口**：拖拽中的 `drag_` 快照（track/clip 下标 + 起点几何）指向**开始拖时**的投影。
宿主在拖拽中途整体重建数据（`set_tracks` / 改 `tracks()`）时，快照指向旧投影——
后续 MouseMove 会拿旧下标去改**新投影里同下标的另一个片段**（陈旧下标改错对象，
组件自身无法发现；caiyun 换件方案 S3，
docs/caiyun_timelineview_refactor_plan.md §④步骤 3——任何「数据在别处」的时间轴
应用都会撞上，非 caiyun 特有）。

**两道防线**（给不同读者）：
① `notify_model_replaced()`——宿主整体重建数据后的显式薄入口（契约）：复位
`drag_`、`dragging_playhead_` 与悬停标记，拖拽「松手」而不是「粘住指针」；
② MouseMove 快照自校验（保险）：拖拽分支入口比对快照与当前 Model——判据是
「快照 ≠ 上一帧应有落点」（正常拖拽中每帧 move 后组件写下的值必与快照一致，
被宿主改过才会不一致），不符即复位并吃掉本次事件。宿主忘调①也不会改错对象。
两道防线的事件语义不同且被测试钉住：①在事件流之外复位（后续 move 不消费、
回悬停分支）；②在事件处理中复位（该次 move 被消费，防宿主层误处理半死拖拽）。
Model 层零改动。

**回归**：`timeline_view_model_replaced_mid_drag_releases_drag`（移动中途重建：
新片段原封不动 + 后续 move 不消费）、`timeline_view_model_replaced_mid_trim_releases_drag`
（修剪同型：start/duration/source_in 三字段都不被陈旧快照改写）、
`timeline_view_stale_snapshot_without_notify_still_releases`（不调薄入口的兜底路径）。
逆向验证三变体均必红后恢复回绿：两道防线全关→3 例全红；只关兜底→恰好红兜底
用例；只关入口→恰好红两个入口用例（消费语义差异同时被钉住）——测试对每道
防线都有独立判别力，不是恒绿护栏。

### 4.2.28 改文件即生效（`st::ui::HotReload`，2026-10-25）

**缺口**：`docs/xml-ui.md` 那条通路（XML 写界面 + JS 写逻辑）本来就把两份文件放在
**运行期读**，但改完仍要重开进程：XML 只在启动时建一次树、JS 只在启动时 `bridge.load`
一次。于是"调一个间距"的一轮是：改文件 → 切终端 → 起进程 → 看窗口。而这套框架的
定位是"智能体开发、人验收"——这条回路每慢一轮，返工代价就高一次。

同名缺口在**构建侧**：`st run` 无条件先 `build`，编辑一个 `gap` 要等一次链接
（实测 dev 档 6~8 s），而且产物被在跑的实例占用时直接报"结束实例再重编"。

**两层各负其责**：

| 层 | 做什么 | 判据 |
|---|---|---|
| `st run` | 壳层源码没改就**跳过构建**，直接用现有产物并**明说**"未重编" | 目标第一条 `sources`（壳层 .cpp）的 mtime 全部早于产物 |
| `HotReload` | 改 XML/JS 保存即生效：换树 / 重装逻辑，进程不重启 | 文件**内容哈希**（FNV-1a）而非 mtime |

**换根的落点**：新树挂在"旧 XML 根当前的父元素"下（首次挂 `UiRoot::content()`）。
因此应用必须**先 `set_content` 壳层、再让 HotReload 装载树**——反过来（树先挂、壳层后包）
每轮重载都要重新包一次窗框，那是重复而不是重建。

**三条硬约束**：

1. **原子**：XML 语法错/认不出标签 → 界面保持旧版；JS 语法错 → 全部页先
   `check_syntax` 再动手，任一失败旧逻辑继续跑。判据是"写文件的人正在看窗口"：
   一次手滑变成白屏比一次报错难查得多。认不出的**属性**只告警（丢一个属性值，元素还在），
   与"丢整棵子树"的标签错**处置不同**。
2. **内容指纹判变**：`CONVENTIONS.md` §7.4 已记过 mtime 判不掉改动的账
   （`git checkout`/`copy2` 恢复后 mtime 更旧）；这条通路里判错的症状是
   "保存了却看不到变化"——唯一会让人放弃它的症状。
3. **清场而不是叠装**：JS 在同一引擎里重装，旧闭包仍被 `handlers`/`timers`
   两张 append-only 表强引用。不清的后果都是实测级：一次点击跑两遍处理器（`toggle`
   两次 = 看起来"点了没反应"）、定时器被装出第二份。清的是 `script_api.js` 的两张表 +
   `boundKeys` + `state`；**不清 `app.*`**（那层是桥挂的宿主函数，清掉就 `not a function`）。

**不做**：不热重载 C++（那是编译器/构建系统的事）、不保存界面运行期状态
（不是状态迁移，是重新建；要保留的属于脚本层，由脚本自己写出）。

**回归**：`tests/ui_hot_reload_test.cpp`（换树指针变化 / 坏 XML 不清界面 / 坏 JS 不清绑定 /
内容相同不重载 / status 诊断面，5 例 53 断言）、`tools/hot_reload_e2e.py`
（真进程：改文件 → 控制通道问界面变没变，四条通路各 1~3 条断言）。
实跑：xiangqi 已改吃这条通路，e2e（`hot_reload_e2e.py` / `xiangqi_e2e.py`）全绿。
推进 `HotReload` 的那一行（主循环里的 `hot.poll()`）属于调用方责任——漏掉不会报错，
只表现为「改了文件没反应」。文档：`docs/hot-reload.md`。

#### 4.2.14 three.js 作为三维的**表达层**（2026-11-05）

**问题不是能力，是语料。** 三维渲染器本来就能画（透视/深度/光照/PBR/阴影/透明都在），
但**由模型来写场景**时两道入口都低效：

| 入口 | 对人的体验 | 对模型的体验 |
|---|---|---|
| 声明式 JSON（`SceneSpec.objects`） | 好（字段齐、可校验） | 差：字段语义靠文档，模型语料里几乎没有这种写法 |
| 过程式 `Scene3D` 调用 | 好（灵活） | 差：调用顺序错了会静默失效 |
| **three.js 源码** | 好（模型/人都熟） | **好：语料极丰富，几乎一次就对** |

所以新增的不是“第四个渲染器”，而是**第三条表达路径**：模型写 three.js，
几何/材质/相机/灯光被抽出来交给**本框架已有的两条腿**渲染。

| 项 | 做法 |
|---|---|
| three.js 跑在哪 | 本框架已内嵌的 QuickJS（`third_party/quickjs`）——**不引浏览器** |
| three.js 的哪一半用 | 只用**数据侧**：`Scene`/`Object3D`/`BufferGeometry`/`Material`/`Camera`/`Light` |
| 哪一半不用 | `WebGLRenderer`（光栅化是本框架的事）、`TextureLoader`/`GLTFLoader`/`document` |
| 几何怎么拿 | `JS_GetTypedArrayBuffer` + `JS_GetArrayBuffer` **直读内存**（不走 Json 转换） |
| 语义怎么对齐 | 一张显式翻译表（灯方向取反 / `side`→剔除 / 色彩空间不再解码…）见 `docs/three3d.md` §3.3 |

**实测**：加载 55ms / 常驻 4.5MiB / 每帧推进 54µs；模型高频 API 面（Extrude/Lathe/Tube/
Shape+holes/InstancedMesh/AnimationMixer）20/20 可用；端到端（three.js 场景 → 本框架渲染 → PNG）
像素判据全绿。

##### 一个关键的工程决策：闭环不能靠“看图”

三维的失败**几乎从不报错**（相机钻进物体、物体出框、光方向反、颜色重复解码——
解析器与渲染器全部“成功”），而**从截图判断这些恰恰是模型的弱项**。
所以闭环做成"读数字"：`scene_report` 把画面量成事实（覆盖率/逐物体像素/亮度分布）
+ 诊断（结论码 + **可执行的修正建议**），`three_check` 工具把它暴露成命令行（退出码可当 CI 门禁）。

于是迭代是纯文本往返：`写脚本 → three_check → 按建议改 → 再跑`。

##### 踩到并修掉的真缺陷（都是“不报错”的那类）

| 缺陷 | 症状 | 根因 |
|---|---|---|
| 先跑 three 后打桩 | `exports is not defined` | three.cjs 是 CJS，**顶层就在读写** `exports`/`module` |
| 全局作用域求值 | 第二次同一脚本报 `redeclaration of 'scene'` | `const scene` 落到了全局；改为包 IIFE + 自动 return 末表达式 |
| three 分支漏 `end_frame` | `draw_calls` 在涨、位置全对、**像素 0** | `draw_mesh` 只提交到内部缓冲，合成在 `end_frame` |
| 把 `pixels()` 当 RGBA 解 | 四个颜色判据全假阴性（`rgb(x,y,255)`） | `Surface::pixels()` 是 **0xAARRGGBB**；验证一律走 `to_rgba8()` |

##### 交互式视口（`ThreeView`）又抓到一批——“画了但看不见”

做机械表场景（129 个物体 / 51.8 万顶点）时浮出的一批，共同点：**全都不报错**，
而且相互遮蔽（修好一个另一个才暴露出来）。

| 缺陷 | 症状 | 根因 |
|---|---|---|
| 远平面没跟着距离扩 | 视口里只有背景色 | `far_z` 默认 100，而 `frame_scene()` 对 40mm 直径的表算出距离 122 → **整个场景在远裁剪面之外** |
| 合成目标矩形与相机视口不一致 | 同上（更难查） | `end_frame` 的 destination 与 `set_camera` 算 aspect 用的尺寸必须同口径 |
| ~~`lookAt()` 在 QuickJS 里角度减半~~ | — | **这条是错的，已撑销**：把 `camera.target`（一个点）当成了方向读，`target.z = eye.z + dir.z = 10−0.71 = 9.29`，而我把 9.29 当成了“方向 z 偏小”。哨兵实测三环全对（`tools/lookat_diag_probe.cpp`） |
| `LatheGeometry` 轴向 | 表壳“平躺”、机芯竖插 | Lathe 绕 **Y** 轴，而场景以 Z 为厚度方向；需 `rotation.x = ±PI/2`（已实测两者都把 Y 映射到 Z） |
| Lathe profile 从圆心起笔 | 一整块实心盘挡住全部内容 | `profile[0] = [0, z]` 会扫出实心底；应从**内半径**起笔做成壳 |
| 切换场景不重新取景 | 新场景缩成一小块 | 比较 `source_name_` 时它已被覆盖为新值（先存 `previous_source`） |
| `set_material` 被 A/B 删掉未恢复 | 全白，所有零件长得一样 | 不调时后端用默认材质（无金属度/粗糙度区分）——**A/B 实验必须成对回滚** |

###### 为什么这批特别难查（一条方法论）

单独看每一环都正常：物体数 129、网格 51.8 万顶点、世界矩阵逐帧在变
（`r00` 0.968→0.903）、`draw_calls` 129、`paint_frames` 在增长、后端 `gpu`。
而 `three_check`（新建画布、无裁剪、scale=1、用场景自带相机）渲染同一份场景
**完全正常**——所以它证明不了视口路径是对的。

转折点是**把相机参数当判据打印出来**（新增 `camera_state` 只读属性）：
`eye.z = 118.75` 而 `far_z = 100`，一眼就完了.

> **口径**：排查“画了但看不见”时，先打印**相机与目标矩形**，再看别的。
> 其他一切（网格/矩阵/材质/光照）都正常而画面空白的场合，答案几乎总在这两样上。
>
> 配套的工具面：`three_composite_probe`（同一场景×缩放×矩形口径的对照）、
> `lookat_diag_probe`（`lookAt` 三个环节的正确性）、`lathe_axis_probe`（Lathe 轴向实测）、
> `three_anim_probe`（`userData` 动画字段是否抽出来）。
>
> **反面教训也写在这里**：我当时拿 `three_camera_probe` 的输出断定“`lookAt` 角度减半”，
> 而探针本身没错，是我把打印出来的**点**当成**方向**读了。
> 一个自己算错的期望值 + 一个看似懂的探针输出 = 一条写在文档里的假缺陷。
> 后来用 `lookat_diag_probe`（把中间量分别读出来）才消掉。
>
> **口径**：怀疑库的数值时，先把三个环节的中间量**分别**读出来；
> 只看最终结果很容易把“我算错了”误认为“库坏了”。

##### 一个值得记下的口径发现

本框架的环境反射**自带底面光**（`env_strength` 未配时按 `ambient + 0.55` 给基准，
目的让金属“哪里都在映环境”）。实测：**完全不打光**的中灰球平均亮度仍有 **40.2/255**，
正常打光是 **45.6**。所以不能用绝对亮度阈值判“没打光”——那条诊断代码保留但阈值写得很低，
注释里记了这个实测值，防止后来者照着直觉改成“看起来合理”的数。

**回归**：当时新建 4 个测试文件、共 36 条用例 / 327 条断言（抽取 11 + 语义翻译 8 + 接入 6 + 报告 11），
其中像素级判据覆盖“覆盖率/冷暖分布/换相机变化/逐物体可见性/空画面/相机内部/纯色块/完全重叠”。
**接口**：`include/st/raster/three_runtime.hpp`、`include/st/raster/scene_report.hpp`。
**文档**：`docs/three3d.md`。**工具**：`tools/three_check.cpp`（`st build three_check`）。

#### 4.2.17 与浏览器**像素级对标**（2026-11-06）

**需求**：“霜天渲染 three.js 要和浏览器渲染像素级对标”。这件事先被变成一个
**可量的量**，再逐项归因，最后把结论钉成断言。完整实测见 `docs/render_parity.md`。

**真值通道**（没有它就没有“像素级”）：无头 Chrome（`--disable-gpu` → SwiftShader
CPU 光栅，确定性）+ 页面内 `THREE.WebGLRenderer.render()` + `gl.readPixels()` 读原始
RGBA（**不经过**窗口合成/色彩管理/DPI 缩放）→ POST 回本地服务 → 写 PNG。
实测 three r160 / WebGL 2.0 / 同进程两次取像素逐字节相同。

**改造前的实测差**（同一场景、同相机、同算子）：

| 判据 | 数值 |
|---|---|
| 受控平面（0.5 灰 + 单平行光 n·l=1） | 霜天 **176** vs 浏览器 **76** |
| quad 场景主体逐像素平均差 | **60.08**/255（p50 45 / p90 126） |
| 差 > 16 的像素占比 | **88.3%** |

**归因**（逐项消融量出来的，不是推的）：

| # | 项 | three.js | 改造前 | 影响 |
|---|---|---|---|---|
| ① | 漫反射归一化 | `albedo/π × irradiance` | `albedo × diffuse` | **+100/255**（主因） |
| ② | 常量环境保底 | 无 `AmbientLight` 即 0 | `ambient = 0.35` 恒在 | 背光面 0 → **84** |
| ③ | 边缘光 rim | 无此概念 | `rim = 0.25` 加算 | 轮廓 +25% |
| ④ | 环境反射 | 纯色 background **不产生 IBL** | 从背景**推导**（`env_ground = sky×2.6`、强制 `env_strength = 0.45`） | 金属凭空多一层反射 |
| ⑤ | ACES 曲线 | 完整 ACESFilmic（矩阵 + `/0.6`） | Narkowicz 近似 | 逐点 **6~14 级** |
| ⑥⑦⑧ | G / F / `roughness` 下限 | `V_GGX_SmithCorrelated` / `exp2` 拟合 / `max(r,0.0525)` | Schlick-GGX / `(1-v·h)^5` / `1e-3` | 高光形状与掠射角 |
| ⑨ | 采样 | `antialias:false` → 1 样本 | 软件腿 3× 超采样 + box 降采样 | 边缘像素不可能逐字节相同 |

**关键判断**：扫遍 `tone_map × ambient × diffuse × env_strength`（100 组），
最好只到平均差 **5.39**、仍有 **9.3%** 像素差 >8 —— 所以这不是“调参问题”，是**模型问题**。

**做法**：新增 `st::raster::three_parity`（逐式对照 `third_party/three/three.cjs` 的
ShaderChunk）+ `ToneMap::AcesThree`（three 的完整 ACESFilmic）+ `Lighting::Model{Legacy, Three}`。
对齐模式**必须显式声明**（`globalThis.renderer = { compat: 'three' }`），默认仍是 Legacy
——因为关掉 ①②③④ 会让存量画面“真的变黑”（物理正确但会变样）。

**改造后的实测**：

| 场景 | 主体平均差 | p50 | p90 | 差>8 |
|---|---|---|---|---|
| 受控平面 | **0**（逐字节相等 76 = 76） | 0 | 0 | 0% |
| quad（1100×800，10 材质） | **0.49** | **0** | **0** | 1.6% |

主体内部 p50 = p90 = 0（**逐字节相同**）；剩下的全部集中在轮廓软边（采样方式不同）。

**途中抓到的三个真缺陷**：

| 缺陷 | 症状 | 根因 |
|---|---|---|
| **D3D11 腿忽略 `tone_map`** | 剧本写 `none` 与 `agx` 输出逐像素相同 | 着色器里硬编码 ACES，且**先 `saturate` 再映射**（HDR 高光被截平） |
| **清屏与实体用两个算子** | 背景系统性偏亮十几级（占画面 77%） | `begin_frame` 用默认 ACES 清屏，`set_lighting` 之后才换算子 |
| **`clear_color` 契约理解错** | 背景 164 vs 期望 63 | 参数是“0~255 表示的**线性值**”，传了已编码的值 → 编码两次 |

**已知残余**（写进文档而不是掩盖）：轮廓边缘（采样）、`geometryRoughness`（屏幕空间
导数取 0）、`envMap`/PMREM（无管线）、阴影（PCF vs 平面投影）、背景 8bit 中转的 ±1 级量化。

**回归**：`tests/raster_three_parity_test.cpp` 把**浏览器实测值**钉成断言
（76 / 106 / 141）。
**接口**：`include/st/raster/pbr.hpp`（见 §4.2.18）。**工具**：`tools/align_render.cpp`
（`st build align_render`，可切算子与光照参数，用于消融）。

#### 4.2.18 着色内核统一 + bpy 适配（2026-11-06）

**需求**：“在保证 threejs 像素级对齐的前提下适配 bpy；中间适配层很难统一可以
另起炉灶，最底层的渲染要统一且全面，该补就补；保持代码清洁。”

**做了什么**：把为对标而建的 `three_parity` 提升为**唯一内核**并改名 `pbr`，
删掉旧模型，然后把 bpy 接上来。完整数据见 `docs/render_parity.md` §十一。

| 项 | 结果 |
|---|---|
| `three_parity` → `pbr` | 三条输入路径（three 脚本 / bpy 脚本 / JSON 剧本）共用一个 `pbr_shade` |
| 删 Legacy | `shade_terms_at` / `shade_surface` / `ggx_*` / `Lighting::Model` / GPU 分支 / `rim` 字段——约 500 行 |
| 补三种灯光类型 | `PbrLight` 统一平行/点/聚，新增灯光类型**不改 BRDF** |
| 补多盏灯 | `ShadeInput::extra_lights`；bpy 场景常有 key/fill/rim 三盏 |
| 补 IBL | 方向探针 + split-sum 解析近似；`make_ibl_probes` 归一化只做一次 |
| 改名 | `env_*` → `ibl_*`（JSON 新名优先、旧名兼容）；9 个资产已迁移 |
| 裁云 `light_rim` | 重接成一盏背后补光（摄影里的 rim light），不静默失效 |
| bpy 重标 | `kSunEnergyToIrradiance = 1.0`（按量纲，不拟合观感） |

**关键数字**（`bpy_watch.py` 对比真 Blender 参照图）：

| | 主体均值 | 整图 | 暗部 |
|---|---|---|---|
| 真 Blender | 78.1 | 75.7 | 6.7% |
| 本框架（ACES） | **80.1** | 82.6 | 2.3% |
| 旧式（单灯 + 0.769π） | 55.2 | 60.3 | 98.9% |

**途中抓到的真缺陷**：① GPU 腿光颜色没地方放（误用 `g_light.rgb`，输出
`rgb(0,0,76)`）；② 软件腿自己合成天/地探针而 GPU 腿没有（两腿差一整层环境光）；
③ bpy 的 `world` 只喂了 IBL 没喂背景色（背景占画面 80%，差 11 级）。

**一条刻意不做的事**：`ToneMap::Agx` 偏亮（低值区 +36~73 级）是**既存缺陷**，
已登记 `BACKLOG.md` P1。**没有**用 bpy 的能量系数去补偿它——否则 AgX 修好后
这边又会偏暗，两个错误互相抵消，比单个错误更难查。

**测试判据的改动原则**：多个用例原本钉绝对亮度（如 `c.g > 150`）。换内核与
补多灯后这些阈值集体误报，而它们想验的是**定性事实**（谁挡住谁、阴影有没生效）。
现在改成相对判据（比地面亮、比另一个通道亮），对着色模型的亮度体系**免疫**。

**接口**：`include/st/raster/pbr.hpp`、`src/raster/scene3d.cpp`（IBL 归一化）。
**工具**：`tools/tone_map_probe.cpp`（色调映射取点）、`tools/align_bench_probe.cpp`。

### 4.3 text
```cpp
namespace st::text {
class FontFace {                                  // 单个字体文件/face
  static Result<FontFace> load(std::string_view path, int face_index = 0);
  GlyphId glyph_index(char32_t cp) const;
  Result<Glyph> glyph(GlyphId) const;              // 轮廓 + 度量（缓存）
  Metrics metrics() const;  // units_per_em, ascender, descender, line_gap
};
class FontStack {                                  // 回退链（拉丁 → CJK → 符号）
  FontStack(std::vector<FontFace> faces);
  const Glyph* glyph_for(char32_t cp) const;       // 首个命中
  ShapedText shape(std::string_view utf8, float size, ...) const;
};
class TextRenderer {                               // 字形 → 位图缓存（LRU）
  TextRenderer(const FontStack&, int dpi_scale);
  TextMetrics measure(std::string_view text, float size) const;
  void draw(Canvas&, TextLayout, Point, Color) const;
};
}
```
- 支持 **TTF（glyf/loca/cmap/hmtx/kern/GPOS 子集）** 与 **OTF/OTC（CFF、CID-keyed、Type2 charstring、FDArray/FDSelect）**，即 Linux 服务器上的 `NotoSansCJK-Regular.ttc` 可直接用。
- 缓存：字形轮廓、字形位图、整形结果（按 文本+字号+role+**bold**+字体栈 键）。
 字形与整形缓存均为**真 LRU + 内存预算**（字形 24 MiB、整形 16 MiB，超预算从
 尾部增量淘汰）——旧实现超 512 条目全清，CJK 大文档滚动时会有周期性重栅格化尖峰
 （由 2026-09-30 审视定位并修复）。

 **整形缓存的键必须含 `bold`**：`bold` 决定的是用哪张字体面（`find_face(..., bold)`），
 而 `ShapedText::runs` 里存的正是 `(face 指针, glyph id)` 对。不进键时，布局阶段
 先跑的 `measure_width()`（无 `bold` 参数）会把**常规面**的整形结果写成缓存条目，
 绘制阶段再用 `bold=true` 取就命中同一条——「真粗体字体面」整条路径从未生效，
 且 `(face, glyph)` 跨面混搭时取到的是另一张表的位图（字被换成别的）。
 回归：`tests/text_glyph_integrity_test.cpp` 的 `text_shape_cache_distinguishes_bold`。
 **已知遗留**：`TextPort::measure_width` 的接口面没有 `bold`（见 `docs/BACKLOG.md` P1）——
 布局按常规面量宽、绘制按粗体面画，两面字宽不等时粗体文本的居中/换行有偏差
 （实测同一串 15px 中英混排差 **3.65px**）。

- 回退链默认由 **平台层**给出（`st/core/font_platform.hpp`）：路径与「首选哪一族」
  都是平台知识，按平台集中一处（Windows / Linux / macOS 各一张表），
  环境变量 `ST_FONT_LATIN` / `ST_FONT_CJK` / `ST_FONT_MONO`（及 `*_BOLD`）
  仍是最高的逐档覆盖（设了它们就不插内置字体）。

  ### 内置字体（全平台统一字形）

  两条链的首位都是**编译期嵌入**的字体（`assets/fonts/`，`b::embed<>` 进 `.rdata`）：

  | 角色 | 内置字体 | 为何 |
  |---|---|---|
  | 正文拉丁 | **Inter Regular / Bold** | 标签/按钮/菜单/数字是界面里占比最大的字；各平台默认拉丁（雅黑/SF/DejaVu）的字宽与 x 高差别很大，同一套界面会长得不一样 |
  | 等宽（代码） | **Fira Code Regular** | 同字号下字面比 Consolas **明显更开**（15px：advance 9.0 / x 高 8 / 自然行高 19，而 Consolas 是 8.0 / 7 / 16）——“看着小”的真因是字形偏紧，不是字号 |

  **汉字不内置**：一个 CJK 字族动辄十几 MB，且会与系统已装的那份重复。
  汉字链形：**系统 Noto Sans（首选）→ 平台主力字体（雅黑/苹方，回退）→ 通用回退层**。
  Noto 排前的理由：它是**跨平台同一设计**的中文字族（同一份界面三个平台汉字一样），
  且字形比例与 Inter 最接近，混排时两者像同一套字。

  于是正文档是**分层**的（拉丁 = 内置 Inter，汉字 = 系统 CJK）：`find_face` 按**码点**
  逐字查找，分层不需要任何额外排版逻辑。必须成立的替代约束是
  **汉字标点与汉字同族**（「。」走拉丁面会全宽/半宽错位）。

  **按需裁剪**：两套字体各由一个能力宏控制（`ST_NO_EMBEDDED_MONO` /
  `ST_NO_EMBEDDED_UI_FONT`），由构建器从**目标自己的源**反向推导（与 `ST_NO_THREE`
  同一套路，见 `build.cpp` 的 `target_uses_mono_font` / `target_uses_text_ui`）。
  实测（dev 档）：`gbcode` 8.74 MB（两者都含）/ `xiangqi` 8.17 MB（无 Fira Code）/
  `crash_probe` 2.57 MB（两者都无）。

  > 退化方向是**安全**的：宏定义后 `embedded_*_bytes()` 恒为空，等宽链只剩系统字体、
  > 正文档从系统拉丁开始——代码仍可读、仍对齐，只是不再跨平台统一。

  **可变字体（`fvar`/`avar`/`gvar`）必须支持，否则 CJK 会渲染成最细字重**。

  系统里的 CJK 字体普遍是**可变字体**（Windows 的 `NotoSansSC-VF.ttf` 就是），而它的
  `glyf` 里存的是**默认实例**的轮廓。很多字族把默认 `wght` 定在最细那一档——
  实测 `NotoSansSC-VF.ttf` 的 `min = def = 100`（Thin），笔画只有 **0.033 em**，
  而界面要的 Regular 是 **0.075 em** 量级。真因不是“字体选错了”而是“没读变形表”。

  引擎的支持范围（`parse_variations` / `apply_variations`）：

  | 表 | 用途 | 状态 |
  |---|---|---|
  | `fvar` | 轴定义（tag/min/def/max）与子族枚举 | 全解 |
  | `avar` | 归一化坐标的非线性映射 | 全解 |
  | `gvar` | 字形轮廓的变形增量 + IUP 插补 | 全解 |
  | `HVAR` / `VVAR` / `MVAR` | 字宽 / 竖直度量 / 字体级度量随轴变化 | **未做**（CJK 是等宽，字宽不随 `wght` 变） |

  当前固定取 **`wght = 400`（Regular，`kDefaultWeight`）**，其余轴一律默认。
  效果：`NotoSansSC-VF.ttf` 的「一」笔画 0.033 → **0.082 em**，与微软雅黑的 0.086 em 同级。

  五个**解码细节极容易写错**（都实测踩过，后果全是“静默不生效”而不是崩溃）：

 1. **`tupleVariationCount` 的 `0x8000` 位是 `SHARED_POINT_NUMBERS`**，不是“内嵌 peak”。
 内嵌 peak 在**每个元组头的 `tupleIndex`** 的 `0x8000` 位。
 2. **packed delta 的控制字节不是“高两位枚举”**：`bit7 = 全零`、`bit6 = 16 位`、
 都不置位 = `int8`，`bits0-5 = runLength-1`。把 `0xC0 >> 6` 当枚举会让 `0x02`
 被读成“全零 run”——实测后果是所有汉字增量归零、字形毫无变化。
 3. **点号数据是“count + 若干 run”，每个 run 有自己的 control 字节**
 （`0x80` = 16 位、`0x7F` = 元素数-1）。把点号当成“逐字节都是增量”、漏掉 control，
 会跳到错误偏移，使**稀疏点号表**的字形（实测 449/3776）解出近乎全零的增量、
 退回 Thin——表现是**同一个界面里有的字粗、有的字细**
 （常用字正常率：修复前 **57%** → 修复后 **100%**）。
 4. **点号的 count 可占 1 或 2 字节**：首字节非 0 且高位=0 → 1 字节；
 高位=1 → 用两字节大端、**抹掉高位**才是 count。
 5. run 必须**完整消费字节**（包括零值 run 不占数据字节的情形）。

  链形（正文档）：**内置 Inter → Noto Sans → 平台首选 → 通用拉丁 → 通用 CJK → emoji → 符号**。
  | 平台 | 汉字首选 | 汉字回退（主力） | emoji |
  |---|---|---|---|
  | Windows | `NotoSansSC-VF.ttf` / `NotoSansCJK-Regular.ttc`（装了才有） | 微软雅黑（`msyh.ttc`） | `seguiemj.ttf` |
  | Linux | `NotoSansCJK-Regular.ttc` / `NotoSansCJKsc-Regular.otf` | 各发行版主力 | `NotoColorEmoji.ttf` → `NotoEmoji-Regular.ttf` |
  | macOS | `/System/Library/Fonts/NotoSansCJK-Regular.ttc`（装了才有） | 苹方（`PingFang.ttc`） | `Apple Color Emoji.ttc` |

  首选档必须在拉丁回退层**之前**：`find_face` 返回首个覆盖该码点的面，
  排在后面就会被 Segoe UI 接管英文。
  粗体链与常规链**逐位同序**（`find_face(..., bold)` 按下标配同族粗体面），
  否则拉丁粗体会接管中文字（它没有汉字轮廓 → 整串豆腐块）。
  等宽链里没有汉字，`find_face(role=Monospace)` 按“等宽库 → 正文档”回退补足，
  代码注释里的中文仍可读。

  **emoji 档必须在符号回退档之前**：`seguisym.ttf`（Segoe UI Symbol）同样覆盖
  emoji 码点，但它给的是**符号化的单色轮廓**——📁 渲染成实心方块、✅ 退化成 ✓、
  🇨🇳 退化成 “CN” 两个字母、🎉 形似乱码。那不是“字体缺失”（有字形、能画出来），
  所以肉眼极易读成“渲染坏了”而不是“选错字体”。
  换成 emoji 字体后字形正确，且**彩色字形已支持**（见本节末尾「彩色 emoji（COLR/CPAL 分层）」）。
  逐位同序的约束在这里有个**隐蔽来源**：某档在一侧杏如（黑体无粗体版）时，
  它后面每一档都会整体前移一位，表现为“只在粗体里错”的选字。
  回归：`tests/text_font_default_test.cpp` 的
  `font_default_emoji_prefer_emoji_face_over_symbol_face`。

  ### 彩色 emoji（`COLR`/`CPAL` 分层）

  **模型**：彩色字形在字体里不是“一张彩色图片”，而是**分层绘制**——一个基础字形
  对应若干层，每层是字体里的**另一个字形**（轮廓）+ 一个调色板颜色。所以它不需要
  新的渲染原语：每层按普通字形的覆盖率位图走同一条 `blend_coverage_bitmap`，
  只是每层换一个纯色画笔。软件与 GPU 两条腿因此**自动一致**。

  | 组件 | 职责 |
  |---|---|
  | `FontFace::color_layers(id)` | `COLR` v0 基础字形记录 + `CPAL` 第 0 号调色板 → 层序列 |
  | `TextRenderer::color_layers_of()` | 逐层取**覆盖率位图**（与普通字形同一套缓存） |
  | `TextRenderer::draw()` | 逐层提交；有彩色层时**不再画基础字形轮廓** |

  **`paletteIndex == 0xFFFF`** 表示“用文字前景色”（单色图标字体的约定）：
  这些层跟文字色走，固定成黑/白会在浅暗两套主题里各错一半。

  **范围**：只解 `COLR` **v0 记录**。v1 的画笔图（`PaintGlyph`/`PaintTransform`/
  渐变画笔/合成模式）是另一套向量绘图模型，未实现；v1 字体通常**同时保留 v0
  兼容记录**（实测 `seguiemj.ttf`：`COLR` version=1、3487 个 v0 基础字形、18833 条
  v0 层记录），所以主流字体仍出彩色。CBDT/CBLC/sbix 位图 emoji（Linux 的
  `NotoColorEmoji.ttf`）与自由形式的 SVG 层（`COLR` v1 的 `PaintGlyph` 于 SVG 表）
  仍在 `docs/BACKLOG.md` 里。

  **emoji 序列**（`👍🏽` 肤色 / `1️⃣` 键帽）靠 `GSUB` 的 **`ccmp`** 特性变成
  单个字形，本引擎已实现（只解 `ccmp`，不解 `liga`——连字是可选排版风格，
  代码里就不该连字）。

  **Type 7（Extension Substitution）必须拆包**：巨型字体会把真实 lookup 全包进
  `Type 7`（`uint16 format, uint16 extensionLookupType, uint32 extensionOffset`）。
  实测 `seguiemj.ttf` 的 `ccmp` 引用的 **17 个 lookup 全是 Type 7**，真实类型藏在
  子表里（4 合字 / 1 单字 / 6 链式上下文）。不拆这层就**一条规则也解不出来**，
  而症状完全不像“解析失败”：彩色分层与普通排版全正常，只有 emoji 序列被排成
  两个图形、两倍宽。`ZWJ` 家族序列（`👨‍👩‍👧`）还需要 `GSUB` Type 6 上下文替换，
  未实现；当前结果是**三个独立人脸并排**，与 Windows 自身的渲染一致。

  **变体选择符**（`U+FE0F`）在排版上**不占宽**：`seguiemj.ttf` 给它的 advance
  是 1 em（与 emoji 同宽，因为规范上该由合字吃掉它），不拦的话 `❤️` 被排成
  两倍宽、中间一大段空白。

  **开关**：`TextRenderer::set_color_emoji` / `ST_TEXT_COLOR_EMOJI=0`。
  彩色与单色是两种产品取向（单色跟主题色协调、彩色信息更丰富），
  得能一次切换对比而不是改代码重编。

  回归：`tests/text_color_emoji_test.cpp`（七条，分三组：字体层解析 / `ccmp` 合字 /
  排版与接线）；量尺探针 `tools/color_emoji_probe.cpp`（出 PNG + 报
  `chroma_ratio`，单色轮廓恒为 0）。

**主题（`ThemeMode`）是真值源，不在页面里存影子状态**

主题的唯一真值源是 `UiRoot::theme()`（由 `Application` 持有）。页面要切主题，
必须经 `Application::set_theme_mode`——它附带处理两件容易漏的事：把
`--st-ui-font-scale` 调好的字号缩放一起带过去（直接 `Theme::by_mode` 会把字号
静默还原），以及让文本 gamma 跟着主题走。

页面自存一个 `bool dark_` 会与真值源**静默分岔**：按钮文案、状态栏都跟着影子走，
而画面一点没变——「按了切主题、界面不动」那个故障就是这么来的，而且只看按钮
文案的断言会**恒为真**（详情与回归断言见 `docs/BACKLOG.md`）。

### 4.3.1 文字抗锯齿：灰度 vs 亚像素（LCD）

**起因**：屏幕上 125% DPI、13.5px 正文「看着就是糊的」，而 Chrome/VSCode 的字看着锐。
把两台机器的文字边缘逐像素取样后，差异很清楚：

```
Chrome 边缘：  背景(24,24,29) → 蓝(24,24,133) → 亮(172,205,211)   ← 1 像素陡变 + RGB 彩边
霜天 边缘：    背景(38,53,82) → (43,57,86) → (110,121,146) → 亮   ← 缓坡、纯灰
```

前者是 **ClearType 类亚像素渲染**（把显示器像素的 R/G/B 三层分别当采样点用，
水平有效分辨率 ×3），后者是灰度抗锯齿。人眼的参照系是前者，于是后者显糊。

**实现（`TextRenderer::set_subpixel`）**
1. 字形轮廓按 **x × 3** 光栅化到 `3·supersample 列 × supersample 行` 的 scratch
   （每个物理像素横跨三个子像素），逐子像素聚合成覆盖率 → 每像素 R/G/B 三个值
   （`CoverageFormat::Lcd`，等价于 FreeType 的 `FT_RENDER_MODE_LCD`）。
2. **位图网格与灰度模式逐像素重合**：LCD 的包围盒由灰度口径 **×3 推导**，
   于是 `width/height/offset_x/offset_y` 两种模式完全相同——开/关只改边缘合成方式，
   **不挪字**（`tests/text_subpixel_test.cpp` 钉住这一点）。
3. 可选 5-tap 低通滤波（FreeType `FT_LCD_FILTER_DEFAULT` 权重 `{8,77,86,77,8}/256`，
 在**子像素轴**上滤波、边界夹取），压彩边。默认开；`ST_TEXT_LCD_FILTER=0` 关闭。
4. 缓存键含**渲染模式位**（灰度与亚像素的排布不同：1 项/像素 vs 3 项/像素，
   混用等于按错误长度解读）。

**合成公式（软件与 GPU 必须同式）**：`out_c = S_c·α_c + D_c·(1 - a_s·α_c)`
（`S` 预乘源色、`a_s` 源 alpha、`α_c` 该通道覆盖率）。关键是**目标衰减也逐通道**：
黑字压白底时 `S_c = 0`，彩边全在 `D_c·(1-α_c)` 那一项上，用标量 α 就等于什么都没做。
- 软件（`Canvas::blend_coverage_row_subpixel`）：逐像素按三通道 α 混合；
  非 `SrcOver` 模式（Multiply/Overlay…）没有逐通道语义，**如实退化**为三通道均值。
- GPU（D3D11）：硬件混合的 α 是标量，做不到逐通道衰减，因此**分两遍**——
  ① `SrcBlend=ZERO / DestBlend=INV_SRC_COLOR`（逐通道衰减目标，α 通道不动），
  ② `SrcBlend=ONE / DestBlend=ONE`（加性加回 `S_c·α_c`）。覆盖率上传成 `R8G8B8A8` 纹理
  一次采样拿三通道；`blend_coverage_bitmap` 的纹理缓存另一并带上“是否三通道”标志。
  能力上报多一条 `gpu::Capabilities::lcd_text`（**不支持的后端必须如实报 false**，
  上层据此退回灰度，而不是悄悄画成灰度却声称支持）。

**开关与口径**

| 场景 | 形态 | 理由 |
|---|---|---|
| 所有场景（默认） | **LCD 亚像素 + 网格拟合 normal** | **内置通道（无头）与桌面窗口同源**：截图所见与实际运行一致是开发闭环的验收前提 |
| 可断言基准 | `--st-text-lcd=off --st-text-fit=off`（灰度 + 无拟合） | 像素对像素回归对比（跨版本基线）用显式关闭取得 |
| 显式指定 | `--st-text-lcd auto\|on\|off`、`ST_TEXT_LCD=1\|0`；`--st-text-fit auto\|off\|light\|normal`、`ST_TEXT_FIT` | 对照实验与降级路径 |

运行期可查：启动日志一行「文字渲染：…」、控制协议 `metrics.text_renderer`（`lcd`/`grayscale`）
与 `metrics.text_fit`。

**诚实的实测结论（本机 Linux + 软件光栅器，110 个字形的统计）**

| 指标 | 灰度 | LCD（滤波） | LCD（不滤波） |
|---|---|---|---|
| 墨量（三通道和 ÷ 3） | 基准 | **+1.4%**（逐字形最坏 +6.8%） | 同左 |
| 子像素亮度 profile 平均差 | — | 0.016 | 0.02 |
| 亮度最大斜率（相对灰度） | 1.00 | 0.87~1.00 | **1.11** |
| 边缘 10→90% 过渡宽度 | 基准 | 1.00×（不变） | 1.00× |
| 彩边能量 | 0 | 基准 | +9%（滤波把它压掉 8.3%） |

也就是说：**亚像素换来的是「1/3 像素的边缘定位精度 + 彩边」，不是「过渡带变窄」**
——逐样本统计（中间调占比、过渡带长度、亮度 profile）与灰度基本一致（±2% 以内），
那 +1.4% 的墨量差来自水平光栅化分辨率不同（曲线扁平化容差在 3 倍细网格上更精细）。
**13.5px 小字「发糊」的主因另有其人：笔画未对齐像素网格（无 hinting / 网格拟合）**
——这条有**可量化的证据**（`tools/stem_phase_probe.cpp`；13.5 逻辑 px @1.25 DPI
= 物理 16.88px；统计 184 条竖笔画的左右边缘）：

| 判据 | 现状 | 边缘吸附到整数网格（估计上限） |
|---|---|---|
| 竖笔画边缘**落在整数网格**（过渡带 0 个像素） | **0.0%** | 100% |
| 每个边缘留 1 个过渡像素（缓坡） | **91.8%** | 0% |
| 左边缘落在最糊相位（`|frac-0.5| < 0.3`） | **55.4%** | — |

即**当前没有一条竖笔画的边缘落在整数网格上**，一半以上正好落在像素正中间；
一个 1.2~1.7px 宽的笔画因此必然摊成两端各一个过渡像素的缓坡。这与抗锯齿模式**无关**
（灰度/亚像素都过不了这一关）——它由 **§4.3.2 网格拟合**解决，与本条互不替代。

### 4.3.1.0 描边语义：线帽/连接为**显式参数**，缺省 butt/miter（= SVG 规范）

**背景**（2026-10-06，与真窗口浏览器逐例对照 SVG 矢量图元）：17 例里 16 例墨量比落在 ±10%，
唯一的 `path-arc` 偏轻 10.4%；且用户直接指出「圆弧和折线不连续」。定位到两个真缺陷：

1. **绕向抵消**：`stroke_to_path` 生成的带四边形是**顺时针**，而 `Path::add_circle`
   生成的圆是**逆时针**——两者并进同一条填充路径后，**重叠区在非零环绕下互相抵消**。
   判别性指纹：强制在所有顶点补圆后，墨量反而**从 0.936 降到 0.640**（圆补得越多、墨越少）。
   它同时**掩盖**了缺陷 2：端帽的圆被抵消掉，所以"一直画着圆头"没被看见。
2. **线帽/连接语义缺失**：`stroke-linecap` / `stroke-linejoin` 在文档里写着"支持"，但
   **解析器里一处都没有**；`stroke_to_path` 一律补圆头圆角。SVG/CSS 的缺省是
   **butt + miter**——修好绕向后，圆头立刻显形（单段直线胖 3.6%）。
   唯一的"补角判据"是固定角度阈值 `cos(25°)`，而曲线展平后相邻弦夹角只有几度，
   **一路不补**，每个顶点外侧留 `half × tan(θ/2)` 的楔形缺口。

**改动（设计层面）**：
- `raster::LineCap{Butt, Round, Square}` / `raster::LineJoin{Miter, Round, Bevel}` +
  `raster::StrokeStyle`；`Surface::stroke_path` 增 `style` 参数（缺省 butt/miter）。
- `svg::Style` 增 `line_cap` / `line_join`，`stroke-linecap` / `stroke-linejoin`
  按规范**可继承**（`<g>` 上声明要传子元素），解析只在 `apply_line_style` 一处。
- 补角判据从"固定角度"改为**缺口深度** `half × tan(θ/2) > 0.05px`——
  同样 5° 夹角，1px 线的缺口 0.04px（不可见）、8px 线的 0.35px（可见），
  角度阈值无法表达这个差异。

**实测（192px、真窗口浏览器为基准）**：
| 图元 | 改前 | 改后 |
|---|---|---|
| 单段直线（butt 帽） | 0.9965（圆头被抵消） | **1.0000** |
| 半圆弧 | 0.936 | **0.981** |
| 直角折线（miter） | 0.909 | **0.996** |
| SVG 图元 17 例 | 16/17 | **17/17** |

### 4.3.2.0 默认档：**不启用拟合**（2026-10-06，以真窗口浏览器为基准逐轴标定）

**结论**：默认改成**拟合关 + 按类 γ（数字 0.84 / 字母 0.84 / 汉字 0.88）**。
依据是**三个正交轴**与真窗口浏览器的逐轴对照（`tools/text_ab_*_page.html` 系列，
汉字专项 25 字/档、全量 62 字符 × 4 字号）：

| 轴（判据） | 拟合 light | **拟合关（现行默认）** | 浏览器 |
|---|---|---|---|
| 覆盖墨量比（越接近 1.000 越好） | 0.998~1.013 | **0.976~1.010（γ 重标后）** | 1.000 |
| 覆盖离散（越低越均匀） | 0.281~0.304 | **0.256~0.289** | 0.263~0.290 |
| 边缘柔度（部分覆盖/实心，越低越锐） | 2.81~4.86 | 3.27~6.66 | 3.22~8.74 |

⇒ **浏览器在三个轴上都站在"拟合关"一侧**（10px 一档例外：浏览器在该档特别糊，
不追——追它会把 11~13px 推过头）。

**为什么以前的结论相反**：4.3.2 的拟合是在**单指标**（"边缘落在整数网格的比例"，
即上表的"边缘柔度"，中文 90.9% → 21.8%）下验收的，**没有参照**——
"比之前锐"被当成了"够锐"，而真窗口浏览器的实际锐度就在**拟合关**那一档
（边缘柔度 3.22~8.74，与拟合关的 3.27~6.66 同量级，拟合开的 2.81~4.86 反而**过锐**）。
这套量尺口径的教训见 `docs/perceptual_changes.md`。

**机制保留**：拟合仍可通过 `--st-text-fit=light|normal` / `ST_TEXT_FIT` 开启，
拟合仍可用 `--st-text-fit=light|normal` 开启（对照用）；逐字形类的覆盖率 gamma 有
`--st-text-digit-gamma` / `--st-text-letter-gamma` / `--st-text-han-gamma` 三个独立入口，
拟合的适用字号上限有 `--st-text-fit-max-size`。**不做"打包档位名"**（A/B/C 这类）：
它们是我做对照实验时的内部代号，对使用者无意义，且把可独立调的旋钮捆成一个——
想只改其中一个就不得不整体换档。实测依据见 `docs/BACKLOG.md` P1。
相关取舍的完整数据与"未闭合项"见 `docs/BACKLOG.md` P1。

### 4.3.2 字形网格拟合（grid fitting / hinting）

**先量后做**（`tools/hinting_gain_probe.cpp`，判据 = 竖笔画边缘落在整数网格的比例，

| 路径 | 拉丁（TrueType，DejaVu） | 中文（CFF，Noto CJK） |
|---|---|---|
| 现状（无 hinting） | 3.2% | 5.2% |
| `FT_LOAD_TARGET_LIGHT` / `NORMAL`（读字体自带指令） | 3.2% | 4.3% |
| **auto-hinter（normal）** | **49.0%** | **20.6%** |
| `TARGET_MONO`（强制整数网格） | 97.0% | 4.3% |

**三条决定性结论**（改变了实现方向，省下几千行无用功）：
1. **读字体自带 hinting 指令 ≈ 什么都没做**（拉丁 3.2%→3.2%）；
2. **中文界面字体是 CFF**（只有 stem hint，没有 TT 那套指令），`TARGET_MONO` 对它无效
   ——**给中文实现 TrueType 指令解释器（`fpgm`/`prep`/`glyf`）是白工**；
3. 唯一有效的是 **auto-hinter 式的几何网格拟合**：不看字体指令，从轮廓几何自推笔画位置。

**实现**（`include/st/text/grid_fit.hpp` + `src/text/grid_fit.cpp`）：
1. **抽笔画**：轮廓里近垂直/近水平的**直线边**两两配对成窄条（宽度 ≤ `max_stem_width`，
   span 重叠），按 span 重叠归组；
2. **宽度量化 + 单边锚定**：先把笔画宽度量化到**整数物理像素**（下限 1），再把
   **位移更小的一侧**锚到物理像素网格，另一侧由量化宽度推出。
   两侧各自独立吸附会让 1.5px 的笔画在 1px/2px 之间**随相位跳**（同类笔画粗细不齐、
   墨量随相位波动，实测拉丁 @16px 墨量 +8.7%）——量化宽度才是"宽度一致性"的来源；
3. **曲线控制点按参数权重跟随两端**（二次 1:3 / 三次 1:4 的 Bernstein 系数）：
   只挪端点会让曲线走样，那比不拟合更糟；
4. **护栏**：单边位移 > `max_shift`（0.5px）拒绝该边；整字**平移量**（`drift`，
   各轴位移的**有符号均值**）> `max_drift` 时整体放弃；一点都没动就如实报 `applied=false`。

> **平移量 vs 形变量（2026-10-02 修正）**：护栏原用"逐点 |位移| 均值"，那个量
> **随笔画密度单调上升**，于是国/回/目/霜 这类最需要锐化的 CJK 必然顶到阈值而**整体被拒**
> （实测 ss=2：口 0.27 / 国 0.27 / 回 0.32 / 目 0.33 / 霜 0.26，全部超 0.25）。
> 护栏的初衷是"不许把字挪出去"——那就该量**整体平移**：两侧对吸时正负相消、字形原地不动，
> 真平移才会顶到阈值。局部形变由 `max_shift` 单独护住。
> 修正后这些字形的 `drift` 只剩 0.002~0.10（远低于 0.25），全部正常生效。

**坐标系：`grid` 必须传超采样倍率（2026-10-02 修正，本机 1.5× DPI 上暴露）**

`TextRenderer` 在**超采样空间**里调用拟合（`supersample = round(device_scale)`，
本机 1.5× DPI → 2）。原实现在该空间里吸**整数**，于是吸附目标是"半个物理像素"：

| supersample | 找到竖笔画 | 边缘落在**物理像素**网格 |
|---|---|---|
| 1（旧测试口径） | 35 | 1.9% → 57.7% |
| **2（本机 1.5× DPI 实际）** | **7**（阈值未换算，实际只剩一半宽） | 2.1% → **4.9%**（几乎无效） |
| 2 + `grid=supersample` | 35 | 2.1% → **41.2%** |

症状是**拟合反而制造糊边**：实测「霜」@20.25px 的 0.5 覆盖率像素由 **25 → 96 个**
（全字都是 50% 灰边），笔画宽度随相位在 1px/2px 间跳。
两个修正（都在 `grid_fit` 内，见 `GridFitOptions::grid`）：

1. **吸附格点**锚在**物理像素边界**上（`grid` 的整数倍），而非采样单位；
2. **阈值全部按物理像素定义**再乘 `grid` 换算（`max_stem_width`/`max_shift`/`max_drift`）
   ——否则 2 倍采样下实际只放行 1.3px 宽的"笔画"，中文笔画大半被漏掉。

另外拟合改在**输出位图局部坐标**里做（先平移 `-min_x/-min_y`）：位图原点是
`floor(bounds)-1`，与轮廓坐标的整数格点差一个任意小数，直接在轮廓坐标里吸整数会错位。

量尺：`tools/grid_fit_sampling_diag.cpp`（逐 supersample 档打印笔画数/生效数/物理网格命中率）、
`tools/fit_apply_diag.cpp`（逐字形 `applied`/`drift`）、`tools/text_quality_probe.cpp`
（覆盖率矩阵 + 横截面 + 档位直方图）。

**实测收益**（`tools/stem_phase_probe.cpp`，同一把尺子量拟合前后；13.5px @1.25 DPI）：

| 判据 | 现状 | 拟合后（Normal） |
|---|---|---|
| 中文：每边一个过渡像素（最糊） | **90.9%** | **21.8%** |
| 中文：锐笔画（0 个过渡像素） | 0% | **54.7%** |
| 拉丁：每边一个过渡像素 | 87.3% | 44.0% |
| 边缘落在整数网格（拉丁 / 中文） | 1.3% / 7.5% | **41~51% / 57.8%** |
| 中间调像素占比（13.5px 中文） | 71.1% | **49.5%** |
| 墨量变化（聚合） | — | **−0.3%~+2.5%**（字号越大越接近恒等） |

中文的收益（20.6% → 57.8%）是 **FreeType auto-hinter 基准的 2.8 倍**；
拉丁（50.9%）与基准（49.0%）持平。**字宽与位图网格逐字段不变**（拟合只动轮廓点、
不动 `hmtx`，且包围盒在拟合**之前**算好）——这条有测试钉死
（`tests/text_grid_fit_test.cpp::grid_fit_bitmap_grid_matches_unfitted`）。

**踩过的四个真回归**（都由测试/截图抓回，记在这里防复发）：
1. **亚像素路径不能用 `Path::scaled(3)` 做水平放大**——它会把 x 与 y **一起**乘 3，
   字形被纵向拉成 3 倍高、只有上半部分落在画布里，表现为「文字像被切成两半」。
   必须用 `build_path(horizontal=3)` 重新构一次（只乘 x），再把拟合位移的 x 分量 ×3 叠上去。
2. **包围盒必须在拟合之前算**：否则拟合把墨迹推到新的整数位置后 `floor`/`ceil` 差 1px，
   位图尺寸随开关跳变 ——「开一下同一个字就挪了半像素」。
3. **吸附格点必须是物理像素，不是采样单位**（详见上方表格）：`grid` 参数就是为此存在。
4. **护栏量的是平移，不是形变**（详见上方引用块）：逐点 |位移| 均值会把 CJK 整体拒掉。

**开关**：`--st-text-fit auto|off|light|normal`（三个示例 + 通用命令行）、`ST_TEXT_FIT`；
默认 **`normal`（所有场景，与亚像素同一口径：内置通道与桌面同源；需要不改字形边沿的
可断言基准时显式传 `off`）**。启动日志与协议 `metrics.text_fit` 可查。

### 4.3.3 字形位图的采样格锢定（与拟合同量级的锐度项）

**起因**：2026-10-04 用户再次反馈「字体渲染还是不够清晰」。先按浏览器 1:1 对照取证
（`tools/text_sharpness_probe.cpp` 全组合量尺 + `text_ab_probe.cpp`/`text_ab_report.py`
与 Edge 逐像素 A/B），把「糊」拆成可分别修的两项，本条的发现是其中**与拟合无关**的那一项。

**缺陷**：`TextRenderer::glyph_bitmap` 的位图原点原来是
`min_x = floor(bounds.x) - padding`——它落在**采样单位**上，而 `supersample > 1` 时
（本机 1.5× DPI → `supersample = 2`）多半**不是** `supersample` 的整数倍。后果两条：

1. 输出像素 x 平均的采样列是 `[x·ss, (x+1)·ss)`；原点错半个物理像素时这个窗口
   **横跨两个物理像素**，等于把墨迹向水平方向糊开；
2. `offset_x = min_x / supersample` 是 C++ 的整数**截断**（向零），
   负的奇数原点会与 `floor` 差 1，位图落点再错一像素。

症状：同一字形的锐度随字号**奇偶交替**（实测「三」在 21.5px 的中间调占比 **1.788**、
22.0px 只有 **0.037**；相位抖动 0.348），且**与抗锯齿模式、网格拟合全都无关**。

**修法**：原点向上/下对齐到 `supersample` 的整数倍（负数按 `floor` 语义，不用整数截断），
并把该值作为 `GlyphBitmap::origin_x/origin_y` **报出来**。

> **为什么必须报出内部值**：最初写的回归测试断言的是「渲染外观随笔位整数平移而平移」——
> 把修复**临时回退**后它**依然全绿**（位图原点在不在采样格上时，平移一整格的渲染结果
> 恰好都自洽）。这正是 `CONVENTIONS.md §7.1` 警告的恒绿测试。
> 加上 `origin_x/origin_y` 后断言才有抓手：`origin % supersample == 0`
> （回退后当场变红，已实测）。

**实测收益**（当时的 A/B 脚本口径，1.5× DPI；该脚本已被 §4.3.7.20 的设施取代）：

| 判据（13.5px 正文） | 修复前 | 修复后 |
|---|---|---|
| 与 Edge 的 `mean|Δ|` | 0.345 | **0.295**（−14.5%） |
| 实心像素均值（霜天 / 浏览器） | 0.761 / 0.772 | **0.809 / 0.819** |

**色调映射这一路已量过，结论是不做**：ClearType / Skia 在 Windows LCD 上还会对覆盖率做
一次 `a^gamma` + 对比度拉伸的预混合。把该模型施加到霜天现有覆盖率上做参数寻优
（`tools/text_preblend_fit.py`，5×7 组网格），**最优只比 identity 好 0.7~1.8%**——
提升全在几何（其中心拟合最优的 ⌀ 参数就是 `gamma=1, contrast=0`）。
因此该方向在当前几何质量下**不值得做**，数字留在量尺里，避免下次又去追。

> **相位档回滚记（2026-10-16）**：曾在此记录「笔位相位档」实现（灰度 4 档/亚像素
> 3 档、平移在 grid_fit 后、phase 进缓存键；墨心 σ 0.3987→0.0974px）并默认开启，
> 但真窗口观感实测**变差**（小字字形随档位微抖）——量化档位的形状变化被
> 人眼捕获，墨心指标的改善未兑换成观感收益。已整体回滚；实现细节与实测数据
> 存档于 `.evolve/backup-v22-full-workspace.patch`，重做前先读 BACKLOG 对应条目的
> 回滚记。

### 4.3.4 字重（`FontWeight`）——从「只是个属性」到「落到像素」

**缺陷**：`Element::paint_text`（`src/ui/core/element.cpp`）**完全不读** `style_.font_weight`。
后果：界面里所有 `SemiBold`/`Bold`/`Medium`（`Heading`、卡片标题、按钮、统计卡大数字、
标签栏）与 `Regular` **逐像素相同**——标题不显眼、层次全靠字号与颜色撑（实测确认）。

**修法**：合成加粗（fake bold），与 Skia `SkFont::setEmbolden` / FreeType
`FT_GlyphSlot_Embolden` 同一取向。三处关键口径：

1. **在位图内做，不在贴图时叠绘**：同一份轮廓沿水平正方向按**采样格**平移后重复填充，
   再一起栅格化。放贴图层会让**灰度模式静默失效**（位移被栅格化取整吃成 0），
   因为两种模式的采样格宽度不同（亚像素 = 1/(3·ss) 物理像素，灰度 = 1/ss）。
2. **换算链**：`embolden_radius(物理字号, 档位)`（`ui` 层，纯比例） →
   `TextRenderer::embolden_steps(半径)`（按当前模式与超采样倍率换成采样格步数，
   上限 `kMaxEmboldenSteps = 16`）。分开的原因是**采样格只存在于渲染器内部**，
   端口只能转递物理口径的语义量。
3. **步数必须进缓存键**：否则 `Regular` 与加粗会命中同一份位图
   （症状是「字重一会儿生效一会儿不生效」，且取决于谁先被取）。

**幅度校核**（`tools/text_weight_probe.cpp`，20.25px 中英混排）：

| 档位 | 半径 | 墨量增幅 | 峰值覆盖率 |
|---|---|---|---|
| Medium | `px/48` | +17% | 不变 |
| SemiBold | `px/28` | +30% | 不变 |
| Bold | `px/18` | +42% | 不变 |

**峰值覆盖率不变**是这里的硬判据：它把「变粗」与「变糊」分开
（把笔画摊平也会让墨量上升，但峰值会下降）。作为参照，Chrome 在同一字体上切
**真 Bold 字体面**的墨量增幅是 +55%~+79%——那背后是另一套轮廓，
合成加粗不该去追那个数，否则 CJK 小字的笔画会粘在一起。

**代价**（`tools/text_weight_cost.cpp`，一屏约 2000 字形）：稳态**约 +2%**。
首次栅格化会贵（位图内多填 2~16 次），但字形位图是缓存的，一帧后就摊平了。
> 量这个数必须**用同一个渲染器连量多帧**：反复新建画布会把字形缓存抖掉，
> 量出 +264% 的假数（实测踩到过）。

**测试**：`tests/text_pixel_lattice_test.cpp`（位图原点锢定 + 加粗不变式，含回退验证）与
`tests/ui_text_weight_test.cpp`（走 `Element::paint` 真实路径——缺陷在 UI 层，
只测 `TextRenderer` 的用例在缺陷存在时依然全绿，已实测确认）。

### 4.3.5 网格拟合的**护栏预算**（小字号“发虚”的真因）

**起因**：2026-10-04 用户反馈「编辑器字体效果很好，UI 字体还差点意思」。
这句观感里信息量最大的是**对比**：同帧里等宽（代码，13.5px）与比例（UI，12~14px）
走的是同一条 `TextRenderer`，唯一差别是**字号与字体面**——所以先把“几何”与“渲染”分开。

**排查过程**（每一步都有量尺，避免凭观感归因；也踩了两个口径坑）：

| 假设 | 量尺 | 结论 |
|---|---|---|
| 等宽字体面对比字体面更锐 | `tools/fit_shift_probe.cpp` 等宽/比例竖线扫描 | 两者峰值都到 1.000；字号才是变量 |
| 拟合在 UI 字号上是负收益 | `tools/text_fit_by_size.cpp` | 反了：12px 中文中间调占比 **2.54 → 0.73**，拟合是大正收益 |
| 浏览器做了色调映射而我们没有 | `tools/text_preblend_fit.py` 参数寻优 | 否，identity 就是最优（已在 §4.3.3 结论过） |
| **护栏拦掉了量化本身需要的位移** | `tools/fit_shift_probe.cpp` | **是**——见下 |

> **两个口径坑**（都记在量尺的注释里）：
> ① 拿“相对背景的暗化量”当覆盖率，会把 `Tone::Muted`（#56647C，亮度本就 103）
> 误判成「笔画没到满黑」；正确口径是 `(bg−lum)/(bg−fg)`，且**前景要逐区域取**。
> ② HTML 对照页的字体族会静默回退（`Segoe UI` 缺字时落到 `Microsoft YaHei`），
> 于是「拉丁用错字面」被当成「渲染差」——对照页必须显式写 `.latin{font-family:'Segoe UI'}`。

**缺陷**：`grid_fit` 的宽度量化与位移护栏**不自洽**。

- 量化把宽度取到整数像素（`round(width_px)`），同时把**移动更小的一侧**锚到网格；
- 但代码对两侧**各自独立**判定 `|delta| <= max_shift`（默认 0.5），
- 而量化必然让两侧位移不等：近边 ≤ 0.5，**远边还要额外叠上宽度的取整量**，
  最坏可到 1.0。

于是常见情况是：近边（0.1px）通过并被应用，远边（0.6~1.0px）被拒——
笔画被**平移了却没被改宽**：既没拿到网格对齐，又把字形整体推歪一点。
净效果是更糊，而且**只在细笔画上显形**（字号的相对量化量小）。

**修法**（两条，都是「让量化成对落地」）：

1. **两侧要么一起动、要么都不动**（取消逐边独立判定）；
2. **预算按需放宽**：量化时 `budget = max_shift + grid/2`（半个像素是 `round` 的
   最大偏差，即几何必需量）；未量化时不加。
   另新增 `GridFitOptions::quantize_width` 开关（默认 on），由 `TextRenderer`
   按**物理尺寸**分档：超过 `kQuantizeBelowPx = 21`（UI 正文最大 14 逻辑 px × 1.5 DPI）
   就关掉——大字号自己就有满黑像素，量化只剩墨量代价。

**实测**（`tools/fit_shift_probe.cpp`，ss=2，同一把尺子）：

| 判据 | 修复前 | 修复后 |
|---|---|---|
| CJK 13.5px：0.45~0.55 **半覆盖**像素 | 310 | **171**（−45%） |
| CJK 13.5px：中间调占比 | 1.04 | **0.549** |
| 拉丁 12px：半覆盖像素 | 243 | **114**（−52%） |
| 22px 中文：墨量变化 | — | **+0.37%**（量化关闭后回到恒等；不关则 +3.5%） |

**端到端**（`tools/text_role_compare.py` 量真实 gbcode 截图，逐区域归一）：
侧栏 12px 半覆盖像素 **−9%**、实心像素 **+10%**、墨量 **+1.7%**；
菜单 14px 墨量 +3.4%（笔画真正占满像素，而不是被摊成灰）。

**测试**：`tests/text_fit_guard_test.cpp`（护栏自洽 + 大字号墨量恒等 + 位图网格稳定，
三条都做了**回退验证**：把 `budget` 改回 `max_shift` 后第一条当场变红）。

> 一处测试自身的修正：`grid_fit_guard_refuses_excessive_shift` 原本用默认参数验证
> 「`max_shift=0.1` 时拒绝拟合」。护栏放宽后该反例不再成立——这是**有意**的语义变化，
> 所以把它改成在 `quantize_width = false` 下测（那里两条边各自吸网格，位移就是 0.5）。

### 4.3.6 覆盖率 gamma 预校正：**一次被用户驳回的过度优化**（设施保留、默认关闭）

本节以**事故记录**的形态存在，因为它的第一版结论是错的，而错法很有代表性
（“用带口径假设的量当基准 + 参照选错”），比结论本身更值得留档。

**第一版（2026-10-04 早）——已推翻**：

用户反馈「字体还是不够清晰」。§4.3.1~§4.3.5 已把“糊”拆成**几何**与**抗锯齿形态**并各自修完，
数值上霜天已“比浏览器更锐”，观感仍有差。于是与**无头 Edge** 逐像素比
（当时的 `text_ab` 探针 + 无头 Edge `--st-headless --screenshot`；两者都已被 §4.3.7.20 取代——**无头浏览器正是它被推翻的原因之一**），并把覆盖率换算到**线性光口径**。
四条行带给出“同向偏重”（墨量 +3.9%~+24.9%、实心像素 +2.7%~+23.1%），据此**提亮**字形：

```
α' = 1 − (1−α)^(1/γ)     γ = 2.2 即完整线性空间合成（sRGB 编码指数的倒数）
```

**第二版（同日，用户实测驳回）**：用户报「**优化后代码编辑器反而不如优化前**」。
换**朴素像素口径**（直接比亮度，不做任何覆盖率反解）复查，结论**反转**：

| 量（代码编辑器整屏） | γ=1（原状） | γ=2.2（我改的） |
|---|---|---|
| 亮度 <50% 的墨像素占比 | **10.8%** | 8.8%（**少 19%**） |
| 亮度 50~90% 过渡带占比 | **13.1%** | 13.8%（**更宽**） |
| 平均亮度（越低越实） | **0.847** | 0.861 |

浏览器原图（同一对照页、朴素口径）平均亮度 0.376、<50% 占 65.2%——**比霜天更黑更实**。
即：**真实参照是比霜天更黑的，而我把霜天推向了更浅的一侧**。

**第一版错在哪（两条，都会再来）**：

1. **拿带口径假设的量当基准**。覆盖率那个投影隐含“屏幕是线性的”，与“sRGB 空间混合”
   这个前提**自相矛盾**——用一个自相矛盾的量去“发现”别的量偏了，得到的只是它自己的假设。
   朴素亮度口径没有假设，给出相反且更接近眼睛的答案。**两个口径冲突时先信假设少的那个**。
2. **参照选错了**。无头 `msedge --st-headless --screenshot` 不带桌面浏览器的 GPU 合成与
   字体渲染链路，同一台机器同一 DPI 下它渲染出的字**比用户实际看到的浏览器字更浅**。

**当前状态**：`kDefaultCoverageGamma = 1.0`（**不做校正**，即回到用户认可的旧观感，
像素统计与修复前逐位一致）。设施全部保留——映射、`--st-text-gamma`/`ST_TEXT_GAMMA` 开关、
缓存键、`metrics.text_gamma`、5 条回归用例（含 **默认值必须为 1.0** 的护栏，
谁再往提亮方向改默认值就当场变红）。

**方向已探明（下一步该往哪走）**：参照比我们黑 ⇒ 正确方向是**加墨 + 拉陡过渡带**，
即 `γ < 1` 一侧（ClearType/Skia 的 `SkMaskGamma` 干的正是这件事：`a^gamma` 后再做对比度拉伸）。
实测（`tools/text_raw_lum_compare.py`，代码编辑器整屏）：

| γ | 平均亮度 | 实心占比 | 过渡带 |
|---|---|---|---|
| 1.0 | 0.847 | 10.8% | 13.1% |
| **0.7** | **0.841** | **11.8%** | **12.4%** |

——**实心像素 +9% 且过渡带同时收窄**（这正是“更实”而不是“更糊”，与第一版的提亮方向相反）。
但改默认值前必须先拿到**可信参照**：真机非无头的浏览器截图，或系统渲染器（ClearType）输出；
并且验收必须用**朴素像素口径 + 过渡带宽度双判据**，不得再用覆盖率反解单口径下结论。

**顺带修好的两处**（与方向对错无关，仍然是对的）：

- `fringe_energy` 改为**按像素归一**：非线性映射对三通道同倍放大，整幅求和会被放大倍数盖过。
- 四个「墨量守恒」类几何用例显式用 **γ = 1** 量（它们量几何，而 Σα 只在恒等映射下等于墨量）。

**量尺**（`tools/`）：`text_raw_lum_compare.py`（**朴素像素口径**，做任何结论前的第一把尺子）、
`text_linear_report.py`、`text_linear_sim.py`、`text_premix_fit.py`、`text_gamma_scan.py`、
`text_ab_probe.cpp`（支持 `--st-text-gamma` 对照）。

### 4.3.7 「中文字体线条粗细不均匀」的定位（进行中，**尚未修完**）

**用户反馈**（2026-10-04，已确认 γ=0.6 的墨量方向后）：「整体可以，就是中文字体线条粗细不均匀」。

**现象的证据**（`tools/stroke_uniformity_probe.cpp`，新量尺）：

同一字里设计等宽的两条笔画，若**边缘相位**不同，渲染结果完全不同——

```
相位落在像素中心：[1.00]         → 1 个满黑像素，看着“粗且实”
相位落在像素边界：[0.37, 0.63]   → 2 个灰像素，看着“细且虚”
```

**两者墨量完全相同**（weight = 1.00），所以只量墨量的尺子看不见它。可量的是
`trans`（过渡像素数）、`peak`（峰值覆盖率）、以及**墨量直方图的整数堆积**。
实测（17 个中文界面字形，逻辑 13.5px / 1.5 DPI → 物理 20.25px）：

| 状态 | crisp（无过渡像素） | 墨量离最近整数偏差 | 直方图 |
|---|---|---|---|
| 拟合关 | **0.0%** | **0.340** | 糊成一片：1.4×289、1.5×268 |
| 拟合 normal（**当前默认**） | 43.8% | 0.160 | 主峰在整数，但仍有 1.5×113、1.6×85 |

即：拟合已经消掉了一半的不均匀（0.340 → 0.160），**但还剩一半**——用户看到的就是这部分。

**漏斗定位**（`tools/fit_recall_probe.cpp`，两个中文串共 2874..4024 条边）：

```
全部边 2874 → 直线边 4024(*) → 够长 953 → 够直 953 → 配对失败 484 → 找到并生效 305（被拒 0）
```

两个大损失点：
1. **「够长」砍掉过半**（条件 `along < grid`，即 1 物理像素）：出现在**短笔画/转折处**的
   直线边不构成长笔画，被排除后它所在的整条笔画就没人去吸附；
2. **配对失败 51%**：进了候选的边里近一半找不到对边（宽度超 `max_stem_width`、
   跨度不重叠、或与对边**共点**——而共点那条恰是**直角转折**的常见形态）。

`max_edge_slant` 已被参数化（原来是写死的 0.25px）并暴露为 `TextRenderer::set_fit_slant`，
但扫描显示它**不是瓶颈**（0.25→1000 只把找到数从 294 拉到 305）——这条弯路记在这里，
避免下次又去调它。

**下一步的方向**（按漏斗损失排序）：
- 放宽「够长」并允许**用曲边的弦**参与配对（不参配对、但参与宽度估算），提高召回；
- 重新审视“共点即角”的排除：直角转折处两条边**确实共点**，而那正是横竖笔画的交汇，
  排除它等于放弃了一大类笔画；
- 端效果验收口径：`crisp` 上升、`w_off` 下降、直方图的**非整数堆积减少**，
  三者同时满足才算数（只看其中一个会被“把字吸歪”骗过去）。

**量尺**：`tools/stroke_uniformity_probe.cpp`（笔画均匀度，主判据）、
`tools/fit_recall_probe.cpp`（抽取漏斗）、`tools/fit_reject_probe.cpp`（逐字形拒载），
诊断字段在 `GlyphBitmap::fit_stems` / `fit_applied` / `fit_funnel` / `fit_rejected_stems`。

#### 4.3.7.1 真根因：**笔画抽取覆盖率只有 ~19% ⇒ 拟合只能“吸一半”**

把量尺拆成**几何跨度 / 墨色峰值**两个正交量、并按「位置跟踪」聚成长笔画后
（`tools/stroke_two_axis_probe.cpp`），拿到决定性的对照：

| 汉字（物理 20.25px） | ink_sd | peak_sd | span_sd |
|---|---|---|---|
| fit=off | **0.322** | **0.148** | **0.445** |
| fit=light | 0.736 | 0.323 | 1.052 |
| fit=normal（默认） | 0.658 | 0.323 | 1.054 |

即**拟合使字内离散变成 2.2 倍**（拉丁是 1.2 倍——两种文字都存在，只是程度不同）。
直接形态是**双峰**：`tools/grid_fit_coverage_scan.cpp` 实测 fit=normal 下
**24.6% 的长笔画内部“实心与发灰共存”**（同一根竖画上有的行满黑、有的行摊成灰边）。

根因：抽取的**覆盖率只有 ~19%**——每字形约 **43 条候选边只成 8 对笔画**
（漏斗 `tools/fit_recall_probe.cpp`），而**没配上对的边不吸附**，留在分数相位。
于是同一字里“一部分笔画被吸成满黑、另一部分原样”，那比“都不吸”更刺眼：
都不吸时全体自洽（均匀但偏糊），吸一半时黑白相间。

**为何之前的指标看不到它**（比结论更重要）：旧尺子的 `weight = Σ覆盖率 ÷ 像素跨度`
是**平均覆盖率**，把渐变横截面 `[0.3,0.7]`（看着细）与实心 `[1.0]`（看着粗）都算成“一条笔画”，
于是“有的笔画黑、有的发灰”在这把尺子里**根本不存在**；且它只扫灰度位图（实际渲染走 LCD 亚像素），
报的是 `crisp`（**有多少条**笔画落网格）——拟合确实把它推高，
**“整体更锐”与“彼此更均匀”是两个问题**，前者盖住了后者的恶化。

#### 4.3.7.2 已实测排除的路线（防止重走）

- **提高超采样**：ss 1→4，字内离散纹丝不动（0.322/0.658 不变）——不是采样密度问题；
- **加大召回**：`max_edge_slant` 0.25→1000 只把找到数从 294 拉到 305；曲线边参与配对
  仅 `w_off` 0.160→0.152（且单独开无效、需配合其它开关）；
- **补全未处理笔画**：未配对边吸附（告警：`crisp` 43.8%→59.9% 但字内离散反升）、
  两端各自吸附（略降）、曲线扁平化容差 0.25→0.015（端指标变 <0.1%）；
- **覆盖率门槛**（护栏③）：想区分“整字吸”与“吸一半”，但覆盖率只有 19% ⇒
  **任何 ≥0.5 的门槛都会放弃全部中文字形**（应用率 100% → 0%）。
  即目前只能二选一：全部拟合（更锐、24.6% 笔画带双峰）或全部不拟合（更均匀、过渡带
  从 23.5% 涨到 45.7%）。**旋钮保留、默认 0（禁用）**，等召回改善后才有区分力。

#### 4.3.7.3 结构修复尝试：按字形统一笔宽（**已实现，实测收益微**）

方向：宽度量化原来是**每条笔画各自 `round(width_px)`**，于是同类的 1.4 与 1.6 会各自变成
1 与 2——同字里同类笔画宽窄不一。改法是**按字形把宽度聚类、每类统一取一个整数**
（`quantized_width_for`，容差 `kWidthClassTolerancePx = 0.35` 物理像素），
使同字同类笔画的左右边界落在同一对网格线上。

**实测结果（必须如实记录）：收益很小**。汉字 @物理 20.25px：

| 配置 | ink_sd | span_sd | 双峰 |
|---|---|---|---|
| 逐条 round（旧） | 0.658 | 1.054 | 50% |
| 按字形聚类（容差 0.35） | 0.658 | 1.054 | 50% |
| 按字形聚类（容差 100，**诊断用**：所有笔画压成同一宽度） | 0.671 | **0.854** | — |

即路径确实在跑（容差 100 时 span_sd 明显下降），但 0.35 时几乎无变化——
原因不是“改动没生效”，而是**能参与量化的笔画太少**：

| 字形 | 全部边 | 直线边 | 够长 | 够直（候选） | 配对成功 | 被拒 |
|---|---|---|---|---|---|---|
| 汉字 @20.25px | 2874 | 4024 | 953 | 953 | **305（{~19%}）** | 3 |

即每字形平均只有 **约 2 条笔画**被量化（305 ÷ 150 字形）。
**把 2 条笔画的宽度统一起来，对整字观感几乎没有影响**——这解释了收益为何微弱，
也意味着：**任何笔画级的一致性修复，在召回提高之前都不会有实质效果**。

#### 4.3.7.5 用户实测线索：「运行」比其它菜单项清晰得多 ⇒ 锁定**字间不一致**

用户观察（截图）：「同样是中文，为什么『运行』非常清晰？」。逐字量得：

| 菜单项 | 平均暗度 | 暗像素占比 |
|---|---|---|
| 文件 | 0.511 | 52.9% |
| 编辑 | 0.531 | 58.1% |
| 选择 / 查看 | ~0.58 | ~62% |
| **运行** | **0.683** | **73.6%** |
| 帮助 | 0.634 | 68.4% |

**同一字号、同一字重、同一背景，墨量差 34%** ——即「运行」才是对的状态，其余字都是没渲染好的。

**在真实菜单栏上的 A/B**（`--st-text-fit` 开/关，同一构建）：

| | 文件 | 编辑 | 选择 | 查看 | 运行 | 帮助 | 极差 |
|---|---|---|---|---|---|---|---|
| fit=normal | 0.511 | 0.531 | 0.577 | 0.580 | **0.684** | 0.627 | **34%** |
| fit=off | 0.538 | 0.618 | 0.598 | 0.579 | **0.635** | 0.605 | **18%** |

**拟合把字间墨量极差放大一倍（18% → 34%）**，且方向是“让暗的更暗、浅的更浅”。

**逐字形墨量对比**（`tools/glyph_weight_probe.cpp`，新增量尺：逐字报拟合/漏斗/墨量/暗占比）——
根因是**每一个字形都被拟合减轻，而减轻幅度从 −2% 到 −26% 极不一致**：

| 字形 | fit=off 墨量 | fit=normal | 变化 |
|---|---|---|---|
| 看 | 559.6 | 433.0 | **−22.6%** |
| 帮 | 480.8 | 357.5 | **−25.7%** |
| 件 | 382.8 | 315.2 | −17.7% |
| 运 | 438.6 | 376.6 | −14.2% |
| 选 | 488.7 | 478.9 | **−2.0%** |

即拟合在字间**不一致地减墨**（两端各动 0.25px ⇒ 1.5px 的笔画就是 ±33% 墨量）。
这解释了用户看到的“有的字清晰、有的字发灰”，也解释了为何所有**字内**量尺都发现不了它
（字内一致、字间乱）；更解释了为何“更锐”的拟合在观感上反而更不均。

**宽度量化已被排除**：把 `kQuantizeBelowPx` 改为 0（全字号关量化）后，
菜单栏极差 34% → 35%（不变）；仅位置吸附就足以造成这个差距。

#### 4.3.7.6 全面优化视角：把目标量化为**二维**（字间一致 vs 锐度）

用户要求「全面优化、不要顾此失彼」——而此前的指标都是**一维均值**（更锐/更糊），
它们会把“平均值没变但每个字都变了”当成无变化。新增 `tools/weight_spread_probe.cpp`：
**对每个字形分别量 fit=off 与 fit=<目标> 两次**，报「同一个字的变化率」的分布：

| 档位 | 逐字变化率 min~max | 均值 | **ratio_spread** | 过渡带（锐度） |
|---|---|---|---|---|
| off（基准） | 1.000~1.000 | 1.000 | 0% | 0.439 |
| light | 0.799~1.057 | 0.959 | **25.8%** | 0.414 |
| normal | 0.734~1.104 | 0.871 | **37.0%** | **0.363** |

读法：normal 买到 **17% 的锐度**（过渡带 0.439→0.363），代价是**逐字墨量从 −27% 到 +10%**
且平均**变轻 13%**。这是目前全部取舍的完整量化。

> ⚠ **不能拿“不同字的墨量极差”当字间一致性判据**（本探针第一版就这么写）：
> 各字墨量设计上就差很远（一 vs 藏），实测 fit=off 时极差已有 **72.9%**——
> 那是字形设计的差异，不是渲染缺陷。正确口径是**同一个字在拟合前后的变化率**。

#### 4.3.7.7 已排除的旋钮（全部实测无效，附原因）

| 旋钮 | 结果 | 原因 |
|---|---|---|
| 提高超采样 ss 1→4 | 指标纹丝不动 | 不是采样密度问题 |
| 加大召回（`max_edge_slant` 0.25→1000） | 找到数 294→305 | 召回瓶颈不在斜率 |
| 曲线边参与配对 | `w_off` 0.160→0.152 | 单独开无效 |
| 未配对边吸附 | `crisp` +16pp 但字内离散反升 | 引入双峰 |
| 两端各自吸附 / 扁平化容差 | 无变化 / <0.1% | — |
| 覆盖率门槛 | 应用率 100%→0% | 覆盖率只有 19%，一区分就全放弃 |
| 按字形统一定笔宽 | 收益轻微 | 每字形只有约 2 条笔画被量化 |
| **关闭宽度量化**（`kQuantizeBelowPx=0`） | 极差 34%→35% | **量化不是字间差异的来源** |
| **降低 `max_shift`**（0.5→0.05） | 逐位不变 | 量化分支的预算是 `max_shift + grid/2`，**`grid/2` 把差异淹没了** |

> 注：以上两项与缓存有关的一次坑——给 `max_shift` 加环境变量开关后扫描得到逐位相同结果，
> 排查才发现 **`max_shift` 没进缓存键**（改了参数却取到旧位图）。已修：
> `fit_shift_bucket` 进键（`text.cpp` 的键字段表）。**凡影响位图内容的参数都必须进键。**

#### 4.3.7.8 解法：**拟合墨量补偿** + 默认档位改 `light`（已落地）

**思路**：锐度由**几何**（边缘吸附）拿，一致性由**墨色映射**拿回来——补偿只改墨色深浅、
不动几何，所以不会牺牲锐度。实现：栅格化后比一次「不拟合」基准墨量，
差值用**幂次** `α^k` 归一化回 1.0（保端点，0→0 / 1→1，不会把背景提黑）；
**只提亮不压暗**（拟合主要让字变轻；反向压暗会把本来对的字弄坏）。
为此把栅格化抽成 `rasterize_grayscale()`（两模式各做一次加粗的口径只留一处）。

**关键坑（实测）**：子像素路径的覆盖率有 3 个通道，逐通道求和 ≈ 3 × 几何覆盖率，
而灰度基准是 1 通道——**口径不对齐**会得到恒为 ~3 的 ratio（实测 2.47~3.03），
补偿幂次随之算成荒唐值。修正：主路径墨量除以通道数再比。

**应用层验收**（gbcode 真实菜单栏逐项墨量极差，同一构建）：

| 配置 | 文件 | 编辑 | 选择 | 查看 | 运行 | 帮助 | **极差** |
|---|---|---|---|---|---|---|---|
| fit=off | 0.538 | 0.618 | 0.598 | 0.579 | 0.635 | 0.605 | **18%** |
| fit=normal | 0.504 | 0.559 | 0.609 | 0.588 | 0.707 | 0.627 | **40%** |
| **默认（light + 补偿）** | 0.524 | 0.561 | 0.560 | 0.561 | 0.619 | 0.588 | **18%** |

即：**均匀度追平「不拟合」，同时保留锐化**——这正是「全面优化、不要顾此失彼」的解。
`normal` 的吸附幅度过大，其字间扰乱已无法用补偿救回（补偿后反而 40%），
故默认档位由 `normal` 改为 **`light`**（`app.cpp::resolve_text_fit`，附上表为据）。

> ⚠ **库内平均指标会骗人**：库探针上 light+补偿 的字间离散 12.2%、过渡带 0.435
> （看似最优），但类探针（`weight_spread_probe`）按「逐字变化率」统计，
> 与**应用层按菜单项**量的口径不同。同向、量级不同——**以应用层口径作为定档依据**。

**开关**：`TextRenderer::set_ink_compensation(bool)`（默认关，`app.cpp` 打开；
进缓存键——它改变位图内容）。测试：`text_ink_compensation_evens_out_glyph_weight`
（钉住「补偿把逐字墨量极差收窄 ≥20%」且「只提亮不压暗」）；
`text_coverage_gamma_changes_rendered_weight` 显式关掉补偿，因为它度量的 gamma 方向
会被补偿的重分布掩掉。

#### 4.3.7.10 DPI 缩放：**按缩放后的物理尺寸直接栅格化**（不是先渲染再放大）

结论由读码 + 实测双向确认。

**读码**（`text.cpp::draw` 与 `text.hpp` 的 DPI 策略）：
- 排版（`measure` / `shape` / `wrap`）一律在**逻辑单位**下做，与 DPI 无关 ⇒ 布局稳定；
- 绘制时 `pixel_size = size × device_scale`，**先乘缩放再取字形位图**，即
  `glyph_bitmap(face, glyph, 逻辑字号 × device_scale, …)` —— 栅格化的输入本身就是物理尺寸；
- 位图按 `(face, glyph, 物理尺寸, 超采样)` 缓存，命中为常数时间。

**实测**（`tools/dpi_raster_probe.cpp`，逻辑字号 20 / 32 两档，缩放 1.0 / 1.5 / 2.0 / 3.0）：

| 缩放 | 字形宽 | 宽÷缩放(=逻辑宽) | 过渡像素/墨像素 |
|---|---|---|---|
| 1.0 | 103 | **103.0** | 0.674 |
| 1.5 | 154 | **102.7** | 0.513 |
| 2.0 | 206 | **103.0** | 0.419 |
| 3.0 | 308 | **102.7** | 0.344 |

（逻辑字号 32 的六倍量级同样：165 / 164.7 / 164.0 / 164.3，过渡比 0.504 → 0.224。）

两个判据都指向“**按物理尺寸直接栅格化**”：

1. **字形物理宽 ÷ 缩放 = 常数**（= 逻辑排版宽）⇒ 布局在逻辑单位、栅格化在物理单位；
2. **「过渡像素 / 墨像素」随缩放递减（≈ 1/s）** ⇒ 边缘过渡**恒定约一个物理像素宽**，
   即覆盖率是在**物理像素空间算出来的**。

若“先按逻辑尺寸渲染、再整体放大”，第 2 行会**保持不变**（边缘与字身同步被放大），
且放大会引入插值 ⇒ 大缩放下边缘反而更糊。实测比值 0.674 → 0.344（≈ 1/2 于 2x）
与该退化形态正相反。

#### 4.3.7.11 用户反馈「中文粗体有点糊 / 英文不够均匀和锐利」⇒ 根因：用了**合成加粗**而非真粗体面

**先分三类量**（`tools/ui_text_probe.cpp`，界面字号的常规/粗体/英中分开，逻辑字号 20.25 / 缩放 1.5）：

| 样本 | 过渡带占比 | 过渡/墨像素 | **字间离散** |
|---|---|---|---|
| 中文常规 | 0.259 | 0.560 | **5.9%** |
| 中文粗体（合成） | 0.246 | 0.433 | 9.8% |
| 英文常规 | 0.192 | 0.517 | **19.7%** |
| 英文粗体（合成） | 0.204 | 0.440 | 14.1% |

**英文字间离散是中文字体的 3.3 倍**（19.7% vs 5.9%）⇒ “英文不够均匀”被量化坐实。
逐字明细（`glyph_weight_probe`，`SettingsRenderer`）给出机制：**同一串里
「拟合=是/否」逐字翻覆**——`e`（出现 4 次）**全部未拟合**，而 `t/i/n/g/R/d/r` 拟合了。
原因：**圆形字母（e/S/s/o/c）没有竖直笔画**，抽不出可配对的直线边，于是永远不被吸附；
字字之间一实一虚，就是“英文不够均匀”。

**粗体的问题另有根因**：框架**没有独立字重的字体面**，粗体是**合成加粗**
（同一轮廓沿水平方向平移后重复填充，见 `text.hpp` 的 `embolden` 说明）。
放大真实截图（画廊标题「霜天·组件画廊」）可确认：字形被**糊开**、字腔（“画”“廊”的内部）
几近填堵，边缘发毛。

**决定性实验**：把字体栈指向系统里**真实的粗体面**（`C:/Windows/Fonts/msyhbd.ttc`
微软雅黑 Bold、`segoeuib.ttf` Segoe UI Bold）、并把合成加粗关掉，同样口径重测：

| 指标 | 合成加粗 | **真粗体面** | 改善 |
|---|---|---|---|
| 中文过渡带占比 | 0.246 | **0.155** | **锐 37%** |
| 中文过渡/墨像素 | 0.433 | **0.369** | — |
| **英文字间离散** | 14.1% | **0.0%** | **彻底消除** |
| 英文过渡带占比 | 0.204 | **0.131** | **锐 36%** |
| 英文过渡/墨像素 | 0.440 | **0.362** | — |

即：**“中文粗体糊”与“英文不够均匀锐利”同源**——都源于用合成加粗去扮演一个
**系统里本来就有**的字体面。真粗体的笔画与相位是**设计出来的**，拟合对它的改变一致
（英文字间离散直接归零），边缘也不需要靠 smear 去撑。

**后续修正（2026-10-07）：SemiBold 也应走真粗体面。**
上面这张表当时只修了 `Bold`，`SemiBold` 仍走合成加粗。以真窗口浏览器为参照复测才发现
两件事（26px，物理 39px，同一字体）：

| 字重 | 400 | 500 | 600 | 700 | 800 |
|---|---|---|---|---|---|
| 字面宽 | 155 | 155 | **168** | **168** | 168 |
| Σ墨 | 1169 | 1169 | 1879 | 1879 | 1879 |

① 浏览器的 600/700/800 **逐像素相同**（它把这三档都吸到 Bold 面），与 400/500 明显不同；
② 合成加粗只加墨、**不改字面宽**（霜天 247 vs 参照 258），所以字看着“胖而糊”
（过渡带 0.250 比参照 0.228 宽，实心率 0.688 比参照 0.731 低）。
修：`prefers_real_bold` 纳入 `SemiBold`（`Medium` 仍走合成加粗，系统里没有对应字重面）。

| 口径（26px「GPU (D3D11)」） | 字面宽 | Σ墨 | 实心/墨 | 过渡/墨 |
|---|---|---|---|---|
| 浏览器 600（参照） | **258** | 3222 | 0.731 | 0.228 |
| 霜天 SemiBold·合成（修前） | 247 | 2800 | 0.688 | 0.250 |
| 霜天 SemiBold·真粗体面（修后） | **258** | 3282 | 0.696 | 0.254 |

> **方法教训**：上一轮拿参照时只比了“墨量/实心率/过渡带”三个**聚合量**，
> 它们确实朝参照靠了，但**漏了“字面宽”这个正交量**——而那正是用户一眼看出不对的量。
> 拿浏览器做参照时，把字面宽/字间距也量一遍，否则“聚合量对上了”会掩盖“字不对”。

**已排除的假设**（避免重走）：`tools/ui_text_probe.cpp` 还量了「水平游程 / 竖直游程」
与「实心游程左右端覆盖率差」——两者在合成加粗与常规体上**几乎相同**
（右−左 ≈ −0.005~−0.012，无系统性差异），说明**不是**“单向右扩导致边缘不对称”；
真正的问题是整体被 smear 加宽后**边缘总量**上升（过渡/墨像素 0.433 vs 真粗体 0.369）。

#### 4.3.7.12 用户反馈「不够光滑锐利」（代码编辑器）⇒ 根因：**亚像素低通滤波**，而等宽路径从未被量过

用户看**代码编辑器**截图报「不够光滑锐利」。关键区分：代码走的是**等宽**角色
（`FontRole::Monospace` → `Cascadia Mono` @逻辑 13.5px = 物理 20.25px），
而此前所有调优都在**比例字体**上做的——**等宽这条路从未被量过**，这正是又一处“顾此失彼”。

**先量等宽**（`tools/ui_text_probe.cpp --mono`）：过渡带占比 **0.224**（比例字体 0.192，
**糊 17%**）、过渡/墨像素 **0.545**（比例 0.517）。等宽字形更窄、笔画更细，
对边缘摊开更敏感。

**决定性实验：关掉亚像素低通滤波**（`ST_TEXT_LCD_FILTER=0`）：

| 指标（等宽代码串） | 滤波开（默认） | 滤波关 |
|---|---|---|
| 过渡带占比 | 0.224 | **0.160**（锐 29%） |
| 过渡/墨像素 | 0.545 | **0.326**（−40%） |
| 左右端覆盖率 | 0.910 / 0.906 | **0.969 / 0.970**（边缘硬得多） |
| **彩边强度**（R/B 通道差最大值） | **0.776** | **1.458**（+88%） |
| 墨量 | 246.8 | 246.6（**不变**——变锐而非变重） |

即：滤波是**锐度 ↔ 彩边**的直接取舍，而且**只关掉是“顾此失彼”**（彩边翻倍）。

**找中间点**（新增 `ST_TEXT_LCD_TAPS`，权重可覆盖）：

| 滤波权重 | 过渡带 | 彩边 |
|---|---|---|
| `{8,77,86,77,8}`（FreeType 默认） | 0.224 | **0.776** |
| `{4,40,168,40,4}`（半强度） | 0.212 | 1.106 |
| **`{2,20,212,20,2}`（1/4 强度）** | **0.154** | 1.282 |
| `{0,0,256,0,0}`（关闭） | 0.160 | 1.458 |

**1/4 强度比“全关”更锐（0.154 vs 0.160）且彩边更少（1.282 vs 1.458）** ⇒ 它是
Pareto 改进点；而“全关”并不是最锐的那个（滤波同时也在整形子像素分布，
权重全压在中心会把边缘的**相邻子像素**留成台阶）。

**尚未定档**：等宽/比例**是否该用不同强度**（代码细笔画对彩边更敏感、也更需要锐度）
需要真实观感确认——量尺给的是取舍曲线，档位选择是产品决策。
旋钮已就位（`ST_TEXT_LCD_TAPS` / `ST_TEXT_LCD_FILTER`，均**进缓存键**）。

> 顺带修一处真缺陷：**滤波强度此前没进字形位图缓存键**——它是位图内容的一部分
> （改了权重不改键 = “改了参数看不出变化”，与 gamma/墨量补偿同一类疏漏）。

#### 4.3.7.13 真缺陷：**超采样用的是 `options_.scale`，它在自动模式下是 0** ⇒ 真窗口字体被降级渲染

用户报「不够光滑锐利」后我调了滤波强度，用户回「感觉没差别」——因为**我调的旋钮是次要因素**。

**真缺陷**（`app.cpp`）：渲染器在 `create_window` **之前/之中**按 `options_.scale` 构造，
而那个值在“自动”模式（`scale == 0`）下**到这一步仍是 0**（DPI 解析只处理显式值与 `ST_SCALE`，
其余交给后端）。超采样是 `max(1, lround(scale))` ⇒ **真窗口 1.5x 下超采样塌成 1**：
每轴只有 2 级覆盖率，边缘出现可见阶梯——这正是「不够光滑」。

同时它解释了「感觉没差别」：**测试与截图都显式传 `--st-scale 1.5`** ⇒ 超采样 2 ⇒
**我量的比用户实际看到的更光滑**（量与用不是同一条链路，又一次）。

实测（等宽代码串）：

| 超采样 | 过渡/墨像素 | 左右端覆盖率 |
|---|---|---|
| 1（真窗口现状，scale=0） | **0.673** | 0.880 / 0.901 |
| 2（显式 `--st-scale 1.5`） | **0.545** | 0.910 / 0.906 |

**修法**：渲染器改读 `backend->device_scale()`（`create_window` 之后后端已解析出真实 DPI；
显式指定时它同样返回该值，不改变既有语义）。

**验证**：修后「无 `--st-scale`」（自动模式）与「`--st-scale 1.5`」的整屏截图**逐像素完全一致**
（此前差异是超采样 1 vs 2）。

> 教训（与「参照取用户实际那条链路」同源，但更隐蔽）：**“用户跑的是真窗口”与
> “我跑的是 headless + 显式 scale”是两条链路**——前者 `scale=0`（超采样 1），
> 后者 `scale=1.5`（超采样 2）。凡涉及**由运行环境推导的参数**，
> 验证必须覆盖“环境自动推导”这条分支，不能只测显式传参那条。

#### 4.3.7.14 界面字号阶梯整体 +1，并提供 `--st-ui-font-scale`（不重编即可调档）

用户要求「默认字体再大一号」，选择「整条阶梯统一放大 + 做成可调档」。

**基准值调整**（`include/st/ui/style/theme.hpp` 的 `Metrics`）：

| 档位 | 原 | 新 |
|---|---|---|
| `font_xs` | 12 | **13** |
| `font_sm` | 13 | **14** |
| `font_base` | 14 | **15** |
| `font_lg` | 16 | **17** |

`font_xl`/`font_2xl`/`font_3xl`（20/26/34）不动——它们已经足够大，一起放大只会让标题压住正文。

**为什么是"整条阶梯"**：字号之间是**相对关系**（正文 vs 次要 vs 标题）。只动 `font_base`
会让 `font_sm` 与它变成同一个数、层次拉平。`Metrics::scale_fonts(factor)` 因此同乘全部档位，
**间距与控件高度不动**——它们有自己的视觉基准，跟着放大只会让界面变松散。

**可调档**（`--st-ui-font-scale` / `ST_UI_FONT_SCALE`，限定 `[0.5, 3]`）：

```sh
build/release/bin/gbcode.exe --st-ui-font-scale 1.1
ST_UI_FONT_SCALE=1.2 build/release/bin/gbcode.exe
```

解析在 `resolve_ui_font_scale`（`app.cpp`），与 `--st-text-gamma` 同姿态：连续量没有白名单，
只查"能否整串解析成一个数"，拼错就报错（静默回落会让"我明明设了 1.2"变成谜案）。

**⚠ 应用层必须自己透传**：`apps/gallery` 与 `apps/gbcode` **各有自己的参数解析**
（`st::app::parse_cli` 到不了它们）。实测踩到——框架侧接好了 `--st-ui-font-scale`，
但两个应用都没接，于是**参数被静默忽略**（gallery 全屏只有 329 像素变化、gbcode 是 0）。
两个应用都已补上透传；`ST_UI_FONT_SCALE` 环境变量路径不受影响（所以它是排查此类
"参数没接上"的好对照）。

> 教训：**新增框架级开关时，应用必须一起接**——否则"加了开关但看不到效果"会
> 被误判成功能本身有问题（本轮第一次验证就差点这样收尾）。

#### 4.3.7.15 与浏览器**逐像素对照**（28 行 × 多字符集/字号/颜色/字重）——发现一个真缺陷

用户要求「用浏览器和霜天渲染同样的内容对比，各种字符、大小都比」。据此建了一套可复跑的
对照设施（三者同源于一个生成器，避免两侧漂移）：

| 文件 | 作用 |
|---|---|
| `tools/gen_text_ab.py` | **单一真源**：行表只写在这里，生成两侧的 HTML / C++ 行表 / JSON 元数据 |
| `tools/text_ab_chars_page.html` · `text_ab_sizes_page.html` | 浏览器对照页（生成物，勿手改） |
| `tools/text_ab_{chars,sizes}_probe.cpp` | 霜天侧：与应用程序**同一档**渲染（LCD + 低通 + light 拟合 + 墨量补偿 + 加墨） |
| `tools/text_ab_diff.py` | 逐带量化对比 |
| `tools/glyph_coverage_check.py` | 查某码点在哪些系统字体里有 glyph |

> **本小节设施已于 2026-10-06 换代**（口径、字体同源、切带方式与量具全部重做，
> 见 §4.3.7.20 与 `docs/TEXT_AB_REPORT.md`）。这里保留的是当时那代的形态与踩坑记录，
> 仍有效的是下面「量尺自身的三个坑」。

约定（当时那代）：700×1024 逻辑 px、`deviceScaleFactor 1.5`、行距 36（> 最大字号 20×1.5）。

**量尺自身的三个坑**（都实际踩过，写下来避免重走）：

1. **对照页 `body` 高度为 0 → 截图全白**：子元素全 `position:absolute` 不撑开父容器，
   而 `overflow:hidden` 按父容器**实际盒子**裁剪。DOM 完好、截图空白，排查绕了一圈。
2. **不能按"逻辑 top 换算"切行带**：霜天的 `draw(origin)` 把 origin 当**文本框顶**、
   浏览器 `top:` 放**行盒顶边**，基线差随字号变化、不是常数。按逻辑 top 切带会让带子
   偏到相邻行（症状：某行"字高 5px / 峰值 0.00"，那是量尺错了不是渲染错了）。
3. **不能按墨迹剖面自动切带配对**：两侧的空白间距不同（实测 29/30 带 vs 28 行），
   按序配对必然错位。最终改为**读浏览器 DOM 实测的元素框**当行带边界。

**测出的差异（合计墨量比 1.081，平均显著差异 23.4%）**：

| 项 | 结论 |
|---|---|
| **符号 ✓✗ 整块空白** | **真缺陷**，见下 |
| 常规字重笔画偏粗 | 墨量比 1.03~1.21（多数 1.05~1.13）；小字号更明显（11~13px 是 1.19~1.33） |
| 字高 | 霜天 18 vs 浏览器 22（物理 px）——**浏览器行盒含 line-height，不可直接比**；字面高度需另量 |
| 颜色 token | 4 个 token 目视一致，墨量比 1.03~1.11 |
| 等宽（Cascadia Mono） | 同字体下霜天偏粗 1.12~1.18 |
| Bold | 墨量比 1.03 ——**改用真粗体面后与浏览器基本一致**（此前用合成加粗时明显不同） |
| SemiBold | 墨量比 0.71 ——**预期差异**：霜天无 SemiBold 字体面，走合成加粗 |

**真缺陷：符号回退缺失**。`✓`(U+2713) 与 `✗`(U+2717) 在**拉丁与 CJK 字体里都没有**，
Windows 上只有 `seguisym.ttf`（Segoe UI Symbol）覆盖——而它不在字体栈里。
症状是**该字符整块空白**（界面写 "✓ 已通过" 只见「已通过」），浏览器因为有完整的
系统字体回退所以能显示。修法：`font_candidates()` 末尾补一组**符号回退**
（`seguisym.ttf` / DejaVuSans / Apple Symbols），**单独放最后**——它是符号字体、
字面风格与正文不同，只应在别的字体都没有时才接管。修复后该行显著差异从 32.5% → **14.7%**。

#### 4.3.7.16 「字号 → gamma 映射」——**测不出可信映射**，以及三个量尺陷阱

用户问「字号和 gamma 能给个细化的映射吗」。按**受控测量**（同一串字、只变字号、
一页一行、比整幅总墨量）得到的逐字号理想 γ **不单调**：

| 逻辑px | 10 | 11 | 12 | 13 | **14** | **15** | 16 | 18 | 20 | 24 | 28 | 32 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 理想 γ | 1.03 | 1.02 | 1.4 | 1.4 | **2.2** | **0.87** | 1.5 | 0.99 | 1.5 | 1.04 | 1.02 | 0.97 |

**相邻 1px 字号之间理想 γ 差 2.5 倍**（14px 要 2.2、15px 要 0.87）。逐字号跳变来自
网格拟合/宽度量化在不同字号上的吸附方式不同——**拿它拟合曲线就是过拟合噪声**。
可用的只有**两端的事实**：小字号系统性地需要比正文更小的 γ，但**具体档位落点不可测**。

**全局量（唯一可信的）**：整幅总墨量比（γ=0.6 时 1.088）在 **γ=0.90 时 = 1.000**。

**三个量尺陷阱**（都实际踩过、都导致过错误结论，务必先读）：

1. **按逻辑 top 切行带**——两侧基线算法不同，带子偏到相邻行（症状：某行"字高 5px/峰值 0"）。
2. **按各自墨迹包围盒裁剪**——两侧字形盒高不同（霜天 ≈ 浏览器 82%），各自裁剪会
   **截掉较高那侧的墨**，较低那侧被低估、比值系统性偏高（实测把所有行抬到 1.03~1.33，
   据此得出的"小字偏重"是**量尺偏差**）。
3. **按某一侧的元素框切带 + 取 `min` 高度**——另一侧文字位置不同，有 14% 的墨落在带外
   （实测：整幅比 1.088，逐行带之和只有 0.936）。

**结论**：只有**整幅总墨量**不依赖裁剪与对齐（要求一页一行）。`text_ab_diff.py` 的逐行比
只能作**相对比较**（同一 γ 下各行相对轻重），**不能作绝对判据**。

**未落地**：`set_fitted_gamma` 接口已实现并有测试（分档机制可用），但**默认值维持单档 0.6**
——理由：① 分档落点测不准；② DESIGN 明文要求默认值必须用**真机（非无头）参照**量过，
而本轮基准是 headless Chromium；③ γ=0.90 的"整幅匹配"与 0.6 的"真机匹配"结论冲突，
冲突未解前不改默认。

#### 4.3.7.17 **真窗口**基准复核：不需要「字号 → gamma 映射」，单一 γ≈1.10 即可

§4.3.7.16 的结论（"小字号要更亮、需要分档"）建立在 **headless Chromium** 上。按
`kDefaultCoverageGamma` 的明文要求（默认值必须用**真机、非无头**参照量过）复核，
发现该结论是**无头浏览器伪影**。

**方法**（`tools/gen_realwin_page.py` + `tools/realwin_ink.py`）：
真窗口 Edge/Chrome、`--force-device-scale-factor=1.5`（与系统 150% 缩放一致）、
一框一行（框 640×96、红描边）、从截图**行投影**自动找文字带、比整幅总墨量。
真窗口截图的三个坑都记在脚本注释里（工具栏要裁、列范围要取"连续白区"而非全图比例、
一屏放不下要分批）。

**结果（真窗口，各字号在 4~7 个 γ 下的墨量比 → 插值求根）**：

| 逻辑px | 10 | 11 | 16 | 20 | 24 | 32 |
|---|---|---|---|---|---|---|
| 物理px | 15 | 16.5 | 24 | 30 | 36 | 48 |
| **理想 γ** | 1.050 | 1.083 | 1.197 | 1.217 | 1.117 | 0.984 |

小字号端（≤24 物理px）中位 1.083，正文端（≥30）中位 1.117，**两端差 −0.034**。
即**理想 γ 与字号无关**（各值 1.05~1.22 的散布是噪声，不是趋势）。

**三条被推翻的旧结论**（都来自无头基准，不要再据此推论）：

1. "小字号相对正文偏重、需要分档" —— 真窗口下不存在字号依赖，`set_fitted_gamma` **不需要启用**。
2. "γ=0.90 是整幅匹配点" —— 真窗口下整幅匹配点是 **≈1.10**。
3. "逐字号理想 γ 在 14/15px 间跳 2.5 倍" —— 无头专属伪影，真窗口下单调平滑。

**为什么两者差这么多**：headless Chromium 不做 ClearType 调校、默认灰度抗锯齿，
其笔画覆盖率分布与真窗口不同；参照物一变，推出的"理想 γ"跟着变。这正是
`kDefaultCoverageGamma` 要求"真机参照"的原因。

**结论**：`0.6` 与真窗口的偏差约 1.8 倍（墨量比 1.22→1.0 需 γ≈1.10），
**建议默认改为 1.10**，且**不加字号分档**——`set_fitted_gamma` 保留为可调接口备用。

#### 4.3.7.18 覆盖率 gamma **必须随主题走**（浅底 1.10 / 深底 0.60）

§4.3.7.17 把默认值定在 1.10 是**只在浅底上标定**的。用户要求"深色主题也扫一遍"，
扫完发现两个主题需要**相反方向**的值，单一默认值必然错一个。

**为什么不能共用**：预校正的作用是 `α' = 1 − (1−α)^(1/γ)`——γ<1 把中间调推向**满墨**、
γ>1 推向**空**。这个方向是按**黑字白底**推导的；白字黑底时"看起来够不够实"由**反方向**
的对比决定，所以浅底标出的 γ 不能沿用。

**真窗口实测**（`tools/gen_realwin_page.py --dark` + `tools/realwin_ink.py --dark`；
底 `#0A0F1A` 字 `#E8EEF9`，均为主题 token 原值）：

| 逻辑px | 10 | 11 | 12 | 14 | 16 |
|---|---|---|---|---|---|
| **深底理想 γ** | 0.58 | 0.57 | 0.65 | 0.77 | <0.55 |
| 浅底理想 γ（§4.3.7.17） | 1.05 | 1.08 | 1.4 | 1.6 | 1.20 |

**相差近 2 倍**。旧默认 0.6 之所以"在亮色下被用户判为偏重、在深色下却接近正确"，
根因就在这里——它恰好是深底的值。

**排除的混淆项**：怀疑过"Chromium 在深底关 LCD 亚像素改用灰度"是差异来源，
用 `size_line_probe --gray` 复测——灰度下比值仍在 0.81~0.94（差 15~20%），
**不构成主因**；主因确实是覆盖率映射方向。

**落地**：
  · `TextRenderer::kDefaultCoverageGammaOnDark = 0.60f`（浅底仍是 `kDefaultCoverageGamma = 1.10f`）
  · `app.cpp::default_gamma_for(ThemeMode)` 按主题给回落值；
    `resolve_text_gamma(mode, fallback)` 新增 `fallback` 参数（命令行 > 环境变量 > 主题默认）
  · `Application::set_theme_mode` **同步切 gamma**——只在用户未显式配置时覆盖
    （显式值是他自己要的，不该被主题悄悄改掉）
  · 新增用例 `text_coverage_gamma_has_distinct_dark_default` 守住"两值同时存在、深值 < 浅值"

**测深底的两个额外坑**（都踩过）：
1. 深底页上与浏览器工具栏**都是深色**，靠"接近底色"找内容起点会把工具栏并进来
   （实测多出一条 142px 假带）→ 改靠**框边框色**（深底页用青色 `#00E5FF`）定位。
2. 深底量尺的覆盖率必须换成 `[深底, 浅字]` 连线；直接沿用浅底的前景/背景会算出负值。

#### 4.3.7.19 gamma 标定**一条命令可复跑**（换 DPI / 字体 / 后端后必须重标）

`kDefaultCoverageGamma`（浅底 1.10）与 `kDefaultCoverageGammaOnDark`（深底 0.60）都是真窗口
标定值。换 DPI、换字体、换渲染后端之后这两个值**需要重标**——重标流程有七步
（生成对照页 → 编译探针 → 渲染霜天侧 → 起真窗口浏览器 → 摆窗口 → 截图 → 逐字号插值求根），
散着做必然漏步或口径漂移。入口：

```sh
python tools/calibrate_text_gamma.py prepare --st-theme light   # 或 dark
#   → 生成对照页、编译探针、渲染霜天侧 5γ×5 字号，并打印**浏览器启动命令**
#   → 照打印的命令起真窗口浏览器、指向对照页、摆好窗口、截图
python tools/calibrate_text_gamma.py measure --st-theme light --ref <截图.png>
#   → 出行表：逐字号在 5 档 γ 下的墨量比与**理想 γ**（插值求根）
```

**分工是刻意的**：自动的部分是"确定性的重活"（生成/渲染/量尺/插值），
**起浏览器与截图留给人**——因为"把真窗口摆到前台且不被遮挡"依赖当前桌面状态，
而这正是真窗口基准的意义所在（实测：`Start-Process` 起的浏览器会被已有全屏窗口盖住，
自动化点自绘 UI 的菜单也不可靠，`desktop_locate` 置信度 0.71 的那次点击没打开菜单）。

**量尺已统一为一条路径**（`tools/realwin_ink.py`，浅/深共用；`--dark` 切主题 token）：
对照页边框**一律青色 `#00E5FF`**（两主题都靠边框色定位内容起点），
底色/字色由 `--dark` 取 `src/ui/style/theme.cpp` 的 token 原值。

**自校验**：本入口在落地后立刻复跑了一遍两主题，复现出标定值——
深底理想 γ 0.604~0.802（中位 0.611，与常量 0.60 一致）、
浅底 1.079~1.115（与常量 1.10 一致）。**若复跑值与常量差 > 5%，说明参照链路变了，需要重标。**

#### 4.3.7.20 与浏览器**全字符集/全字号**逐带对照：差距是"墨的深浅"，不是几何

**为什么重建对照设施**（2026-10-06，用户要求"以浏览器为标准，对比全部字母数字和各种中文字形，各种字号"）：
旧的 28 行对照页**两侧字体不同源**——页里写 `'Segoe UI','Microsoft YaHei'`，在 Linux 上两个名字
都不存在，浏览器经 fontconfig 回退到 `Liberation Serif` + `Noto Sans CJK **JP**`，
而霜天走自己的候选链（`DejaVuSans` + CJK **SC**）。那套数字（墨量比 0.80、显著差 40%）
**大部分是字体差别**，拿它调渲染器就是又一次"参照选错"。

**新设施的硬约束**（工具见 `docs/TEXT_AB_REPORT.md` §六）：
- **单一真源** `tools/gen_text_ab.py` 生成两侧的 HTML、C++ 行表、JSON 元数据——三份表必然漂移，
  而漂移出来的错位会被读成"渲染差异"；
- **两侧显式同族名**，并由 CDP 导出浏览器**实际**字体归属，与霜天字体链比对后**不一致就报错**；
- **真窗口**（Xvfb + headed Chromium）——headless 不走桌面字体渲染链路；
- **两侧各自按行投影切带、按序配对**：两侧基线口径不同源（浏览器行盒顶边 +
  `ascent` ≈0.88 em；霜天文本框顶 + `ascender` ≈1.16 em，@15px/1.5 实测差 **7.8 物理像素**），
  按同一 y 带裁切会截掉霜天字形下部、切进下一行——把汉字墨量比读成 0.41~0.65，**方向相反**。

**结果**（逻辑 15px、DPI 1.5、字符集 28 行 + 字号阶梯 10~48px，逐带比对）：

| 量 | 值 |
|---|---|
| 字形盒 高/宽 比（中位） | **1.000 / 1.000**（没有画扁/画宽） |
| 轮廓几何（面积/周长/包围盒，vs FreeType） | **1.0000**（`tools/glyph_outline_compare.cpp`） |
| 栅格化+覆盖率（hinting 与加墨都关时 vs FreeType） | **0.98~1.00** |
| 总墨量 | 0.93（字符集）/ 0.96（字号阶梯） |
| **实心像素** | **0.87~0.90**（一致偏少） |
| 过渡像素 | ~1.00 |

⇒ **几何与覆盖率算法都是对的，差的只是"墨到不到满"。**

**根因（逐字形 2×2 拆解，`tools/freetype_ink_decompose.cpp`）**：FreeType 在这一档上有两个
霜天没有的机制，差距全部来自它们：

| 机制 | 贡献 | 霜天现状 |
|---|---|---|
| **CFF hint 执行**（`hstem/vstem` 把笔画边缘吸网格、保证最小宽度） | ×1.06~1.08 | 解释器原来**读 charstring 但不执行 hint 操作符** |
| **stem darkening**（CFF 引擎默认开的加墨，随 ppem 衰减） | ×1.06~1.09 | 无 |
| 两者叠加 | **×1.12~1.19** | —— |

拉丁（DejaVu 真型）**不受影响**：真型字体本就靠指令保证笔画宽度，FreeType 也**只对 CFF 默认开加墨**
——这与"宏观对照里拉丁比汉字好"完全一致。

**已落地**（两项）：
1. **CFF hint 执行**（`include/st/text/font.hpp` 的 `StemHint` / `FontFace::stem_hints`）：
   解释器记录 `vstem/hstem/vstemhm/hstemhm`（含 hintmask 的隐式提示），按字形缓存；
   拟合里**hints 优先、几何反推补缺**，hints 不参与宽度量化；亚像素分支横轴 3 倍，
   提示按同一空间换算后重跑（`options.grid` 承担倍率，调用方只传物理像素）。
   诊断字段 `GlyphBitmap::fit_hint_seen/bound/stems`。
2. **笔画加墨**（`GridFitOptions::stem_darkening` + `TextRenderer::set_stem_darkening`）：
   按 FreeType 的 `darkening-parameters` 四点折线（≤0.5px→0.4px、1px→0.275px、
   1.667px→0.275px、≥2.333px→0），把**每条笔画**的两侧各向外挪半个加墨量。
   **只对 CFF 字体生效**（真型本来就偏重 1.09，不分档会"补了 CFF、过深了 TTF"）；
   按笔宽查表 ⇒ 天然只在细笔画（小字号）生效；几何外扩 ⇒ 与 gamma 正交、可叠加。

**实测（按字类分组，这轮最重要的口径改进——此前只看总平均，被三类的相反趋势互相抵消）**：

| 档位 | 汉字 墨量/实心/过渡 | 等宽 | 拉丁 |
|---|---|---|---|
| `fit=light`（基线） | 0.928 / 0.970 / 0.874 | 0.959 / 1.127 / 0.810 | 0.942 / 1.092 / 0.786 |
| **+加墨（CFF only）** | 0.940 / 0.977 / **0.960** | 不变 | 不变 |

加墨把汉字过渡像素比 0.874 → **0.960**（笔画更满），且**自动只作用于 CFF**。

**最终数字**（应用默认档：拟合 light + 墨量补偿 + 加墨；分族页单独成行、
分类由生成器写进 JSON 的 `class` 字段）：

| 字类 | 墨量比 | 实心比 | 过渡比 |
|---|---|---|---|
| 汉字 | 0.956 | **0.946** | 0.998 |
| 拉丁 | 0.951 | **0.953** | 0.937 |
| 等宽 | 0.948 | **0.964** | 0.970 |

⚠ **本节早先写过一版"拉丁 1.10 / 等宽 1.16 偏重"的结论，那是量尺错**：
分类按**行的标签文本**做，而标签里常混两种字（「常规 霜天组件画廊 Regular」），
于是一批以拉丁/等宽为主的行被算进了汉字类，得出**方向相反**的结论。
现在分类是**数据**（生成器按实际渲染文本给出 `class`），不再靠猜字符串。
⇒ 三类字彼此没有系统差异，都落在 0.95±0.02；剩下的唯一一致缺口是**过渡像素比偏高约 5%**。

**hints 的"采用"默认关闭**（`ST_TEXT_USE_FONT_HINTS=1` 开启）：解析与缓存总是做，
但把它喂进拟合的收益很小（实心比 1.033→1.013）且会**破坏位图 padding 不变式**
——`grid_fit_combines_with_subpixel_without_distortion` 报出"墨迹贴到位图上下边"与
墨量变化 >6%：位图网格是**拟合之前**按未拟合轮廓定的（按设计不能随拟合变），
而 hints 的额外位移把轮廓推出了那个预计算包围盒。语义错配是根因：
hints 的正确用法是**先把提示吸附到网格、再让轮廓跟随**（需"提示 → 轮廓边"的归属
并在提示后重算包围盒），而当前是在"预计算网格 + 位移预算"的框架里复用几何法路径。

**按字形类分档（2026-10-06，用户要求「已经对好了的不要动，细化分档」）**：
引入 `TextRenderer::GlyphClass`（`Default` / `Digit` / `Letter` / `Han`）与 `set_class_gamma`——
**数字 γ=0.92、字母 γ=0.98、汉字 γ=0.93**（`ST_TEXT_DIGIT_GAMMA` / `ST_TEXT_LETTER_GAMMA` /
`ST_TEXT_HAN_GAMMA` 可覆盖），**`Default`（标点/符号）不设档**。
汉字档的实测：不覆盖时 10~20px 稳定偏轻 5~7%（0.929/0.933/0.944/0.940/0.949/0.938），
γ=0.93 后为 **0.992/0.995/1.002/0.997/0.997/0.974**；且复杂字比简单字更轻（复杂 0.90~0.93）。字母档的实测：
基准 0.975/0.950/0.943/0.952（大写，10~13px）→ γ=0.98 后 1.004/0.977/0.969/0.975；
小写 0.989/0.974/0.941/0.943 → 1.021/1.001/0.974/0.972。
**不改全局 γ、不动字母与汉字**，只给数字类收紧一档。档位由扫描定：γ=0.92 时数字类
四个字号落到 **0.957 / 0.969 / 0.974 / 0.973**，而字母**逐位不变**（0.94~0.96，维持原状）；
γ=0.85 在 13px 会过冲（1.017）。`TextRun` 携带类、**绘制路径照它取位图**（该接线漏过一次，
回归用例第③段专门钉它，逆向验证可复现变红）。可用 `ST_TEXT_DIGIT_GAMMA` 覆盖。

**用户反馈追加（2026-10-06）：「最小字号里 H/1/B 的竖线比浏览器粗，a/n/l 比浏览器细」**
——定位到**宽度量化在放大设计差异**：11px 下字体给大写竖笔 ≈1.7px、小写 ≈1.5px（相差 10%），
而 `round()` 把大写推到 2、小写推到 1（相差 **56%**）；真窗口浏览器同口径比值是 1.10。
修法是给量化加一道适用闸（`kMaxQuantizeErrorPx = 0.2` 物理像素，取整误差超限就不量化），
修复后霜天 11px 的比值 = **1.09**（与浏览器 1.10 一致）。
量尺：`tools/stroke_width_stats.py` + 一行一字的 `tools/text_ab_glyphs_page.html`。
细节与三条量尺陷阱见 `docs/BACKLOG.md`。

> **方法与纪律**：本小节（以及整个 §4.3.7 字体渲染线）的协同开发方法已沉淀为
> **`docs/perceptual_changes.md`**，硬约束写进 `CONVENTIONS.md §9.2`。
> 两类最容易翻车的地方：① **至少两个正交量同向**才算"更好"（本线曾因只看单指标
> 连做三次改进、指标全涨而用户每次都说更差）；② **报告数字必须注明统计量**
> （中位数口径与总墨量口径会给出相反方向）。

**未闭合**：三类字一致的**过渡像素比偏高约 5%**（边缘略软），杠杆是亚像素滤波强度，
而它同时决定彩边强度——按字族分档是候选，但**属产品决策**。
详见 `docs/BACKLOG.md` P1 与 `docs/TEXT_AB_REPORT.md`。

#### 4.3.7.9 仍未做（下一步方向）

1. **换掉「近轴直线边两两配对」**，按**轮廓拓扑**识别笔画——提高召回后，
   “笔画级一致性”（当前每字形只 ~2 条被量化）才有意义；
2. 补偿目前是**逐字**归一；进一步可做**逐笔画局部**补偿（未验证，需先有笔画识别）。



真解是**又锐又一致**，而所有“吸附类”旋钮都已证明无效或顾此失彼。剩下两条路：

1. **在覆盖率/墨色层面补偿**，不动几何：对每个字形量出“拟合造成的墨量变化”（已知分布
   −27%~+10%），把它归一化回接近 1.0——锐度由几何拿到、一致性由映射拿回。
   代价：逐字形需要一次额外度量（可随位图缓存一起算，无额外开销）。
2. **换掉“近轴直线边两两配对”**，改按**轮廓拓扑**识别笔画——提高召回到足以让
   “笔画级一致性”有意义（当前每字形只 2 条，任何笔画级修复都没效果）。

**量尺**：`tools/weight_spread_probe.cpp`（**字间一致性主判据**，二维）、
`tools/glyph_weight_probe.cpp`（逐字明细）、`tools/stroke_two_axis_probe.cpp`（字内 + 双峰）、
`tools/grid_fit_coverage_scan.cpp`（覆盖率取舍曲线）、`tools/fit_recall_probe.cpp`（漏斗）。

真解应该是**又锐又均匀**，而那要求覆盖**大部分笔画**。当前硬约束：

1. **召回只有 ~19%**：直线边 4024 条里只有 953 条“够长够直”进入配对，配对又只成 305 对；
   而曲线边（2874 条中相当一部分是笔画侧边）**不参与配对**（`use_curve_edges` 默认关）。
2. **但打开曲线边同样无效**（实测：单开 `w_off` 0.160→0.152）——说明缺口不只在“要不要用曲线”，
   而在**配对条件本身**（宽度超 `max_stem_width` / 跨度不重叠 / 共点）。

真正的入口应当是**按轮廓拓扑直接识别笔画**（而不是“近轴直线边两两配对”）：
把字形的轮廓按子路径与转折点切成笔画，再用**笔画**（而非边）做宽度一致性与网格对齐。
这才会同时提高召回并保证字内一致。

**量尺**：`tools/stroke_two_axis_probe.cpp`（两个正交量 + 双峰度，主判据）、
`tools/grid_fit_coverage_scan.cpp`（覆盖率门槛的取舍曲线）、
`tools/fit_recall_probe.cpp`（漏斗）、`tools/fit_reject_probe.cpp`（逐字形拒载）。
诊断字段在 `GlyphBitmap::fit_stems` / `fit_applied` / `fit_funnel` / `fit_rejected_stems`。

#### 4.3.7.20 全局订阅必须能注销（进程级列表 × 临时订阅者 = 悬垂回调）

`st::log` 的监听器列表是**进程级**的，而订阅者常是**临时对象**（`Application` 在测试里
逐个构造销毁、工具里一个进程可建多个）。原先 `log::add_listener` **没有注销入口**，
`Application` 于是留下悬垂回调：对象死了、监听器还在，之后**任何线程**打一条日志就踩
已释放的 `this`。

实测（2026-10-07）：`st_tests --shard 1/4` **稳定** SIGSEGV（0xC0000005），栈为
`st::log::write → Application 的 lambda → impl_->log_lines.push_back`，触发者是
`st::pkg::build` 的编译 worker（`compile_units` 那条“并行编译 N 路”的 info）。
这解释了“崩的是哪片会漂”：**哪一片先构造过 `Application`，哪一片就带着悬垂监听器**。

契约：`add_listener` 返回**订阅 id**（`[[nodiscard]]`——强迫调用方接住它），
`remove_listener(id)` 注销（重复注销是无害空操作）；`write` 遍历前对订阅表**做快照**，
因为回调里自行退订是很常见的用法（边遍历边 `erase` 就是 UB）。
订阅者类型**必须在析构里注销**。回归：`tests/core_log_test.cpp` 三条。

### 4.4 md
```cpp
namespace st::md {
struct Block { BlockKind kind; std::vector<Inline> inlines; std::vector<Block> children; ... };
std::vector<Block> parse(std::string_view markdown);
class MdStream {                       // 流式增量（LLM 边生成边渲染）
 public:
  std::vector<Block> feed(std::string_view chunk);   // 返回当前完整块序列（最后一块可为未闭合）
  std::vector<Block> snapshot() const;
  void reset();
};
std::vector<HighlightSpan> highlight(std::string_view code, std::string_view lang);
}
```
- CommonMark 子集 + GFM：表格、任务列表、删除线、自动链接、围栏代码块（带语言）、嵌套列表、引用、分隔线。
- 高亮：零依赖词法着色（c/cpp/ts/js/python/json/bash/rust/go/yaml，关键词 + 字符串 + 数字 + 注释 + 函数名）。

### 4.4.1 app：通用命令行与启动契约

`st/app/app.hpp` 提供 `Application`，`st/app/cli.hpp` 提供**所有应用共用的命令行解析**
（`--st-headless` / `--st-backend` / `--st-width/--st-height` / `--st-scale` / `--st-title` / `--st-theme` /
`--st-control-port` / `--st-control-file` / `--st-enable-script` / `--st-frames` / `--st-ms`）。

#### 4.4.1.1 注册式统一入口：应用只声明自己的参数

通用开关由框架定义，但**每个应用还有自己的参数**（gbcode 的 `--workspace`、裁云的
`--pack A B`……）。所以入口是**注册式**的：应用交一张“特有参数表”，框架一次遍历
同时处理两类参数。

```cpp
// ① 声明特有参数（通用开关**不要**重复声明）
[[nodiscard]] auto myapp_options() -> std::vector<st::app::AppOption> {
  return {
      takes_value("--workspace", "工作区目录"),
      takes_value("--language", "初始语言", {"cpp", "ts", "py"}),  // 白名单：拼错就报错
      takes_values("--diff-snap", 2, "视觉比对：<A> <B>"),           // 一对值
      flag("--ai-control", "启动即进入 AI 控制态"),                  // 布尔开关
  };
}

// ② 解析：通用参数进 `common`，特有参数进 `values`
auto parse_options(int argc, char** argv)
    -> st::Result<std::pair<MyOptions, st::app::AppOptions>> {
  st::app::CommonOptions common;
  st::app::AppOptionValues values;
  auto parsed = st::app::parse_options(argc, argv, myapp_options(), common, values);
  if (!parsed) return st::forward_error(parsed.error());
  if (common.show_help) {
    st::log::out("{}", st::app::options_usage("myapp", myapp_options()));
    std::exit(0);
  }
  MyOptions options;
  options.workspace = values.get("--workspace", ".");
  options.language = values.get("--language", "cpp");
  return std::make_pair(std::move(options), std::move(common.app));
}
```

## 为何必须是一个入口，而不是“每个应用各写一份”

本仓有 **7 个应用**，迁移前每个都自带一份 `argv` 循环。代价是实测过的三类缺陷：

| 缺陷 | 具体表现（都是真踩到的） |
|---|---|
| **漏接开关 = 静默忽略** | gbcode 曾自带解析器不认新加的开关，表现是“三档渲染出来的图几乎一样”（实测 B vs C 只差 20 像素），差点被当成“三档观感接近”的结论 |
| **口径分家** | 同一个 `--st-control-port`：gbcode 越界报错，裁云 `clamp` 夹取，相期 `stoi` 直接截断成 uint16——三处三个说法 |
| **成对缺陷难对齐** | 同一句话（“非法值必须与未知参数同一条路径”）被复制到每个应用，改进只能逐个追 |

## 三条口径（框架强制，应用不能改）

1. **未知参数报错并点名**，永不静默忽略——静默忽略正是上表第一行的温床。
2. **非法值 = 未知参数同一条路径**（可读报错 + 稳定退出码）。裸调 `std::stod/stoi`
   抛 `std::invalid_argument` → `terminate`（实测退出码 `0xC0000409`，屏幕上一行
   `what(): stod`），而同一命令行的 `--bogus-flag` 却是“报错 + exit 2”——一快一崩。
3. **越界不静默截断**：`--st-control-port 99999` 曾被截成 `34463`，应用监听在用户完全
   没要求的端口上；外部驱动方按控制文件去连，得到的是“连上了、但连的是意料之外的
   一个端口”——比直接报错危险得多。

## `value_count` 为什么是计数而不是布尔

有的参数天然是一对（`--snapshot <帧目录> <输出目录>` / `--diff-snap <A> <B>`）。
拆成两个开关会**改变命令行语法**（脚本与文档早已在用双值形式），让应用自己解析又
会把“切令牌”的知识拆成两份——正是本节要消灭的东西。所以框架按声明吃掉恰好 N 个值。

## 迁移时必须一并做的两件事

1. **主循环要真遵守 `--st-frames` / `--st-ms`**。这两个是通用开关，统一入口之后它们对本应用
   “也存在了”。自驱主循环（`start()` + `tick()`）不会替你数帧，不自己判就是
   “传了但不停”——症状是**无头跑不停**（不是报错），CI 里直接挂到超时。
   `louyue` / `xiangqi` / `caiyun` 迁移时都补了这段判据。
2. **诊断开关的时序不能破**。`--st-log-file/--st-log-level/--st-crash-dir` 由
   `startup_configure_diagnostics` 在**更早处**扫描（才能盖住启动早期日志）；
   统一入口只负责“认识它、别当未知参数报错”。

放进框架而不是让每个应用自己写，是因为**控制通道是"应用可被驱动"的入口，而它的端口与控制文件
是命令行给的**：应用漏解析这两个参数，外部工具就只能去猜端口、等不到控制通道就绪
（生成的工程模板踩过这个坑，`--st-control-port 0 --st-control-file X` 被静默忽略）。

启动契约（推荐写法）：

```cpp
st::app::Application app("myapp", "0.1.0", common.app);
build_page(app.root());                 // ① 先建界面
app.on_ready([&] { load_scripts(app); });// ② 再登记"启动后"初始化（脚本宿主在 start() 里才创建）
return *app.run();                       // ③ 无参 run()：用已设的根组件
```

- `run()` 与 `run(content)` 的区别是**实质性的**：后者会先 `set_content(...)`，
  因此 `run(nullptr)` 会把先前设好的界面**清掉**（踩过：建完界面再 `run(nullptr)`，界面是空的）。
- `AppOptions::headless` **真的参与后端选择**（`headless=true` 等价于指定 headless 后端）；
  它原先只在"后端为空时报告用"，是个静默无效的开关。
- 后端自动选择失败时**回退 headless 而不是报错**：探测到 `libX11` 但没有可用显示服务的机器上，
  能无头跑起来（控制通道完成开发与验证）远比"启动失败"有用。

#### 4.4.1.2 常驻形态：单实例 / 托盘 / 关窗最小化

这三件事各自只有一个开关，但它们是**一件事的三个面**——拆开做会得到一个怪东西：

| 开关 | 单独打开时的形态 | 为什么不够 |
|---|---|---|
| `single_instance` | 再点图标只把已有窗口叫出来 | 窗口关掉就退出了，"叫出来"的对象已经不在 |
| `tray_enabled` | 关窗后进程留着，托盘有个图标 | 用户再点**桌面图标**会开出第二个窗口，两者抢同一份数据文件 |
| `tray_minimize_on_close` | 点 × 只隐藏窗口 | 没有单实例时，"再启动"给的是第二个进程 + 第二个托盘图标 |

所以推荐组合是**三个一起开**（`AppOptions::single_instance` + `tray_enabled` +
`tray_minimize_on_close`），这也是 dev-tools 的形态。

##### 单实例怎么判唯一：内核对象，不探测窗口

"第二个实例"有两种实现路子，只有一种是确定的：

| 路子 | 做法 | 问题 |
|---|---|---|
| **探测窗口**（不采用） | 枚举顶层窗口，按标题/类名匹配 | 标题会被改（用户重命名、i18n），类名可能撞；匹配错了会去激活**别人的**窗口 |
| **内核对象**（采用） | Win32 命名互斥锁 / POSIX 抽象命名套接字 | 同名即同一份，没有猜测空间 |

`platform::SingleInstance`（`include/st/platform/instance.hpp`）封的就是后者，
两个平台写在同一份 `src/core/platform_instance.cpp` 里、用条件编译分支
（与本仓 `platform_pty.cpp` / `platform_time.cpp` 同构：拆成多个
`platform_*_xxx.cpp` 就要为每个平台加源文件排除规则，而那类规则漏一条就是"重复符号"）。

- **Windows**：`CreateMutexW(name)` + `GetLastError() == ERROR_ALREADY_EXISTS` 判唯一；
  激活信号走 `CreateEventW`（auto-reset）+ 一个 detach 的等待线程。
- **POSIX**：抽象命名空间 UNIX 域套接字（`sun_path[0] == '\0'`），`bind` 成功即唯一；
  进程一死名字自动消失，不落磁盘、不需要清理陈旧文件。macOS 无抽象命名空间，退回
  `/tmp/st-instance-<key>.sock` 并在 bind 前 `unlink`。

**激活信号为什么用"计数 + 主循环取走"而不是回调**：`SetForegroundWindow` /
`ShowWindow` 有**线程亲和性**（窗口属于建它的线程），从后台等待线程直接调用会**静默失效**。
所以后台只 `fetch_add(1)`，`Application::tick()` 每帧 `take_activate_requests()`（取后归零）
再调 `window_restore()`。

**等待线程的生命周期（一条被实测撞出来的硬约束）**：线程**由实例持有、不 detach**，
停止靠一个专用 stop 事件（POSIX 是管道）+ `poll` 多路等待。三条都不可省：

1. **不能靠"关闭句柄"叫醒它**：Win32 上关闭一个正在被 `WaitForSingleObject(INFINITE)`
   等待的句柄是**未定义行为**。实测把线程改成持有后，`distinct_keys_do_not_collide`
   从 0.5ms 变成**永不返回**（软超时 10s 才报 FAIL，看起来像"偶发慢"）。
2. **不能 detach**：detach 之后线程存活期与任何东西无关，而它读的句柄会随实例析构关闭。
   lint L9 禁的就是它。
3. **移动赋值要先收尾自己的**：`std::thread` 的移动赋值对"目标仍 joinable"是
   `std::terminate`（不可捕获）。

**拿不到锁不阻断启动**：`acquire` 返回非 `Busy` 的错误（无权限 / 平台不支持）时只记告警、
继续以多实例启动。单实例是**体验优化**，不是正确性依赖——让它在容器/受限环境里
把应用彻底变成不可启动，代价远大于收益。

**`run()` 把 `Busy` 当成功**：`Application::run()` 在 `start()` 返回 `Busy` 且开了
`single_instance` 时返回 `0`。用户双击图标的意图是"把那个窗口叫出来"，而框架已经投递了
激活信号——回错误码会让启动器/脚本把"双击第二次"记成失败。

**自检形态不参与**：`--st-headless` / `--st-frames` 时不抢锁（否则"跑个回归把用户窗口叫到前台"）。

##### 托盘

- `tray_enabled` 建图标，`take_tray_clicks()` 取点击次数（取后归零），单击/双击 =
  "把我叫回来"；右键弹系统菜单（打开主界面 / 退出）——常驻应用的退出入口。
- **自定义主循环要自己接**：`run_loop` 里框架会处理托盘点击，而自驱主循环
  （`start()` + `tick()`）不会——不接就是"点了托盘图标没反应"。
- **`tray_minimize_on_close` 依赖托盘真建起来**：`window.tray_minimize_on_close =
  options.tray_enabled && options.tray_minimize_on_close`——托盘没起来时关窗仍走退出，
  避免"窗口没了、进程还在、无路可退"的孤儿。

##### 实测验收（dev-tools，真机双进程）

| 步骤 | 观测 |
|---|---|
| 起第一个实例 | 后端 win32、窗口标题「开发工具」 |
| 起第二个实例 | **退出码 0**、日志「已有实例在运行，已请求它激活窗口」、**没有第二个窗口** |
| 第一个实例 | 日志「单实例：已激活已有窗口」，`IsWindowVisible` 从 true 变 true（本来就在前台） |
| 对窗口发 `WM_CLOSE` | 进程**仍存活**，`IsWindowVisible`: `True` → **`False`**（隐藏而非退出） |
| 再起一个实例 | 退出码 0，`IsWindowVisible` 回到 **`True`**（窗口被叫回来了） |

### 4.4.2 AI 开发诊断基建（2026-10-09，六件套）

「AI 写代码 → 跑 → 看结果 → 改」这个闭环里，**每次失败的信息量决定迭代速度**。
这一节记的是把"失败可见性"当一等需求做的六件事——每件都有本会话实测的代价。

#### ① 崩溃输出调用栈（`platform_crash.cpp` + 链接 `-rdynamic`）

改前只有一行 `[st-crash] 信号 SIGSEGV(11)`，实测一次悬垂指针排查靠手工包 gdb
跑三轮才拿到栈。现在直接给调用链（反修饰函数名 + 参数类型 + 模块）：

```
[st-crash] 信号 SIGSEGV(11)
  调用栈（最近的在前）:
    #1  probe_depth_three(int volatile*)  (crash_probe)   ← 崩溃点
    #2  probe_depth_two(int volatile*)
    #4  run_app(int, char**)
```

**两处地基**：链接加 `-rdynamic`（否则 `dladdr` 只有裸地址；代价 +3.7% 产物）、
`abi::__cxa_demangle` 反修饰（`_Z7run_appiPPc` → `run_app(int, char**)`）。
符号化两条路径：`dladdr`（动态符号表）优先，拿不到时退 `backtrace_symbols`
（读 `.symtab`，能捞**匿名命名空间/static 函数**——实测这些不进 dynsym）。

验证入口：`tools/crash_probe`（真崩一次）+ e2e 第 29 节（`-rdynamic` 一丢就红）。

#### ② 构建期写 State 不再递归重组（`dsl.cpp`）

在 build/声明函数里写 State → `notify_state_written` 判 `tls_composer == this`
→ 立即 `mark_state_dirty` → **在 reconcile 栈上递归重组**。症状五花八门：
树被拆到一半又重跑、状态丢失、乃至悬垂指针 SIGSEGV（实测在 `custom<Tabs>`
的构建 lambda 里 set 状态 → 切标签崩溃，排查三轮）。

现在：构建窗口内（`Impl::building`）写入**进延迟队列**，帧末统一标脏
（语义等价——声明式本就承诺"下一帧可见"），并记进
`ReconcileStats::build_time_state_writes` + 打一条诊断（同一处只报一次）。

⚠ **诊断自己不能成为崩溃源**：第一版用 `current_parent()->type()` 描述写入点，
直接崩在诊断代码里（mount 时父栈是即将被替换的节点）。现在只用"声明深度 +
State 地址 + 重组序号"。这次崩溃正是①的栈一眼定位的——①在②里当场还本。

#### ③ State 写入追踪（`ST_TRACE_STATE=1`）

专治"数据进了、界面不动"（本会话三次：标脏缺失 / Tabs 属性面不通知 /
Input 属性面不通知）。共同点：**写入发生了但没人知道要重画**；第一问永远是
"写入有没有发生、从哪来"。开启后崩溃输出附带最近 64 次写入（环形缓冲）。

⚠ **依赖方向 core ← ui**：`platform_crash.cpp` 属 core，追踪属 ui，
而 `st` 构建器只链 core——直接调用会让它链接失败（实测）。走
`set_crash_extra_provider` 函数指针，ui 层启动时 `install_crash_hook()` 注册。

#### ④ lint L15：无定界符 raw string 提前终结

`R"(...)"` 内容里出现 `)"` 会提前终结，报错（"missing terminating \" character"）
离真因可能隔几十行——实测踩过**两次**。判据**刻意收窄**到"同一行内 `)` 之后
还出现双引号"（能确定性判定的真缺陷）：第一版"凡 `R"(` 就提示"报了 102 条，
把真问题淹没。

#### ⑤ 测试失败：复现提示 + 失败汇总

每条 `FAIL` 后给 `复现 st test <用例名>`（AI 迭代的核心动作就是"跑失败的那条"，
用例名长易敲错）；结尾集中列失败清单（分片并行时失败散布在各片输出里）。

#### ⑤.1 测试分片：TU 原子性 + 实测耗时权（2026-11-22）

分片调度有**两条硬约束**，它们来自两个方向相反的教训：

**约束一：同 TU 用例必须同片（原子性）**。依据是 `docs/BACKLOG.md`「git_service 家族
分片并行随机误伤」：同 TU 用例共享静态/全局状态与同类外部资源（临时目录、git 子进程），
按注册序均分会把一族打散到全部 16 片——并行窗口里每片都同时做同类子进程操作，
竞争是随机的（失败名单每轮不同）。集中到单片后同族串行（与单进程同语义）。

**约束二：权重必须是耗时，而不是条数**。依据是实测：旧算法用“用例条数”作负载，
16 片最重 **16.9 s** / 最轻 **0.7 s**，而理想值 6.8 s——其余 15 个核在等最重那一片。
根因是条数与耗时基本不相关（`git_service_test.cpp` 24 条占 20 s，`ui_*` 几十条不到 0.1 s）。
新口径用**上一轮实测耗时**做权重（`build/<档位>/bin/test-times.txt`，由 `st test` 采集、
各片各写自己那份、父进程串行合并），落到 6.0~11.6 s。

两份权重都是**确定性**的——16 个分片进程各自算出同一份分配（同清单、同算法、同输入），
所以无需父进程下发映射。取不到耗时表/格式坏/有负值时**整体**退回按条数（不半信半疑地混用：
混用时权重失去可比性，而分片调度本来就没有逐轮回归可依赖）。

剩下那片 11.6 s 是 `git_service` **单个 TU 本身**的耗时：不拆 TU 就下不了限，
而拆分正是约束一的**反面做法**。两条约束的张力就在这里显式记下，不要单方面“优化”掉其中一条。

实现：`src/test/test_runner.cpp` 的 `assign_shards_by_tu`（装箱）与 `run_all`（写侧车）；
合并与下发在 `src/pkg/build.cpp` 的 `run_shards`。回归：`tests/skip_visibility_test.cpp`
的 `slow_set_contains_integration_case`；一致性证据见 `docs/BUILD_TEST_PERF.md` §7.3。

#### ⑤.2 测试二进制也有链接跳过（与 `st build` 共用一份指纹）

`build_test_binary()` 曾经**没有**链接跳过（直接调 `link()`，从不读写 `.link` 戳），
于是「0 单元重编」的 `st test <过滤词>` 仍要付 2.9 s 链接 + 1.5 s 分离——
而它真正想跑的用例只占 0.6 s。修法是把指纹抽成 `link_fingerprint_of()` 两侧共用：
两块各算一份必然在边界条件上给出不同答案，而那种偏差只会以“改了却没生效”的形态
被人发现。指纹必须含 `strip_debug`（`--no-strip` 的产物是另一份字节）与 `--define`
（编译宏不在档位标志里，是另一条实测缺陷）。

#### ⑥ 失败必须显式可见（`bootstrap.sh` + `st build`）

- **bootstrap**：`xargs -P` 吞掉编译失败（只在命令找不到时返回非零），
  `set -e` 形同虚设——源码编不过照样"完成"、链接**残留旧 .o**、
  留下**看起来成功其实是旧版**的二进制。实测代价：改完 lint 规则跑 bootstrap
  报完成、新规则根本没进去，接着排查好几轮。修：编译前清 `.o`、
  编译后**显式检查产物存在性**、失败时点名文件 + **删旧产物** + `exit 1`。
- **st build**：改前只报**第一个**失败单元（多单元并发时一次错误常连带污染
  若干文件，"以为就一个有问题"→ 改完再跑一轮）。现在三段：首错截断 40 行 +
  「本轮共 N 个单元编译失败」逐个列出 + `复现：st build <target> --profile <p>`
  （用 `options.target` 而非 `manifest.name`——本仓工程叫 `shuangtian`、目标叫 `st`，
  写错会给出不存在的目标）。

#### 一条贯穿的原则

这六件的共同点：**把"失败/状态的可见性"当成功能来做，而不是事后补救**。
崩溃只有信号名、编译失败静默、诊断自己崩——它们是同一类问题的不同表现：
信息本该在发生处产生，却在传递中丢失，于是排查者只能猜或重跑。

### 4.4.3 Mermaid 图解析与布局（`st/md/mermaid.hpp`，2026-11-24）

把一段 Mermaid 文本变成**可画的几何**：流程图（分层框图 + 正交连线）、时序图（生命线 + 消息行）、
饼图（扇形角度 + 图例）。分两层，职责不混：

| 层 | 文件 | 工作 | 能否单测 |
|---|---|---|---|
| 解析 + 布局 | `include/st/md/mermaid.hpp` + `src/md/mermaid.cpp` | 文本 → `Document`（节点/边/参与者/扇形）→ 几何（框、折线、行、角度） | ✅ 纯函数 |
| 绘制 + 交互 | `include/st/ui/components/data/mermaid_view.hpp` | 几何 → 像素；属性面/动作面/滚轮与拖拽 | 截图 + 像素断言 |

四条设计取向（每条都是“换一种做法会立刻变难”）：

1. **零外部依赖**：不内嵌浏览器、不跑 JS。框架的定位是原生自绘，而流程图/时序图/饼图
   正是纯几何；交给浏览器意味着无头环境画不出来、截图回归不稳、配色与控件各走一套。
2. **宽容而不静默**：解析器不抛异常、不接受不了的语句**进 `diagnostics`**（组件属性面
   `error` 读首条）。能画的照画，缺的部分有文字线索——与 `st::md::parse` 对残缺语法的
   口径一致（大模型流式输出本来就是残缺语法）。
3. **分层布局用四方向坐标映射，不用四份代码**：先在“层空间”（`l` = 层增长、`c` = 层内）
   算一次，再按 `TD/BT/LR/RL` 映射到屏幕。回边用 DFS 三色剔掉（`rank = 最长路径`），
   回边不参与分层但仍画出来——有环图上分层布局本就无解。
4. **度量由调用方注入**：`MeasureText` 是参数而不是内部依赖（`ui` 层对 `text` 层的依赖倒置
   同理）。返回“排出来多宽”，于是节点尺寸随字体与字号自适应，而纯计算层仍可被定宽桩单测。

视图侧两个量必须分开：`fit`（默认开，**只缩不放**——小图放大到撑满会把 1px 线画成 3px 粗）
与 `zoom`（用户在 fit 之上再乘的倍率）。合成一个数就必然二选一：窗口变化要自动跟随，
而用户手动放大的意图不能因为窗口变化被清掉。

**交互三个手势**：左键拖拽平移、滚轮（不需 Ctrl）以指针为锚缩放、双击复位。
“以指针为锚”不是锦上添花：只改 `zoom` 而不反解 `pan` 时，缩放轴是**视口中心**，
指针下的东西会跑走——看局部细节时这是最刺眼的手感错误。所以要先把锚点换成内容坐标，
改完倍率再反解 `pan` 让同一个内容点回到锚点下（`zoom_at`）。滚轮不再要求 Ctrl 的理由：
图的阅读动作就是“看细节/看全局”，藏在修饰键后面等于没实现。

不支持的图类型（class/state/er/gantt/journey）与语法其余部分（`subgraph`、`loop/alt`、`&` 并列、
样式指令）**不猜**：解析器把它们记进 `diagnostics` 并如实上报。这是本层的产品边界，不是缺陷。

回归：`tests/ui_mermaid_test.cpp`（解析 / 布局不变量 / 组件属性面与交互，23 例 173 断言）。

### 4.4.4 思维导图（`st/md/mindmap.hpp` + `MindMapView`，2026-11-24）

思维导图与其他数据视图不同：它是**用户自己写的东西**，所以要同时提供**查看 / 编辑 / 保存**。
三层分工与 Mermaid 同构：

| 层 | 文件 | 工作 | 能否单测 |
|---|---|---|---|
| 树模型 + 编辑 + 序列化 + 布局 | `include/st/md/mindmap.hpp` + `src/md/mindmap.cpp` | 树 → 编辑操作 → `.mm` ↔ `Document` → 几何（节点框/贝塞尔控制点） | ✅ 纯函数 |
| 绘制 + 交互 | `include/st/ui/components/data/mind_map_view.hpp` | 几何 → 像素；命中/拖拽/键盘/内嵌改名/属性面 | 截图 + 属性断言 |

四条设计取向（每条都对应一类替换方案会踩到的缺陷）：

1. **树用扁平数组 + 下标，不用 `unique_ptr` 链**。三个理由：① 编辑要能“整树快照”进撤销栈，
   `vector<Node>` 一份拷贝就是一份快照（指针树要么写深拷贝、要么共享所有权，后者会让“撤销后又被别处改掉”成为可能）；
   ② 同进程内按下标随机访问便宜且不会被 id 重名坑到；③ 布局要在遍历里按下标回填几何，
   指针树要额外维护“指针 → 下标”表，一旦不同步就是静默错位。
   代价是**删除要自己搬移下标**（`remove_subtree` 重映射 parent/children），
   但这件事只有一处实现，因此可测——实测回退重映射后“结构不变量”用例立刻变红。

2. **保存用 FreeMind `.mm`，不用自定义 JSON**。思维导图的价值有一半在**交换**：
   用户写完要给同事看、要导入 XMind、要进版本库。`.mm` 是被多个工具读的开源原生格式，
   而自定义 JSON 只有霜天能读。实测（209 节点）：`.mm` 15,689 字节 / gzip 1,619，
   紧凑 JSON 10,810 / gzip 1,517，OPML 11,634 / gzip 723。**体积差 45%、gzip 后差 7%**，
   而互操作差距是“别人能不能打开”。
   三条硬约束：① 读进来时**不认识的属性必须原样留住**（`Node::extra_attributes`）——
   那是别人的数据（`STYLE`/`ICON`/`CREATED`），丢掉等于替用户删；
   ② 备注是 `richcontent TYPE="NOTE"` 子元素而不是属性，折行要写成多个 `<p>`
   （单段落里的 `\n` 会被 HTML 空白折叠吃掉）；`TYPE="NODE"` 是另一种语义，不当备注吃掉；
   ③ 二次往返必须**逐字节一致**，否则存取一轮就在版本库里制造满屏 diff。

3. **内嵌改名用真的 `Input` 子元素**，不自建光标状态机。单行内嵌编辑要覆盖：光标闪烁、
   选区与拖选、双击选词/三击选行、`Home`/`End`/方向键、`Ctrl+A/C/X/V`、输入法预编辑与
   候选窗定位（经 `caret_rect()` 上报）、退格连删。这些在 `Input` 里各自已有结论
   （每条都对应一次实测修正）；自建“迷你编辑器”的代价是把那些结论再踩一遍且只有一半功能。

   > 输入法插入点是**两个量**：`caret_rect()`（几何，客户区逻辑坐标）与
   > `caret_char_offset()`（插入点的**字符**偏移，不是字节）。后者是
   > `IMECHARPOSITION::dwCharPos` 的来源，经 `UiRoot::publish_ime_caret` →
   > `Backend::set_ime_caret(rect, offset)` 到达后端。空矩形=无插入点（不上报）；
   > 两个量都参与“变没变”判定（矩形不变而字符序号变的情况真实存在）。
   > 为何字符数不能直接用字节数：中文一字符 3 字节，给字节数会算到错位字符。

4. **撤销用整树快照，不用补丁命令**。树在百节点量级，快照成本可忽略；补丁式要为
   加/删/移/改名/折叠各写一对正反操作，任何一对写错都是“撤销后树坏了”——那类缺陷
   只能在很后面才被发现。快照命令的 `is_empty()` 比**序列化结果**而不是比结构：
   “改了又改回去”在结构上是两个不同文档，但用户看到的一模一样。

**统一编辑入口**：鼠标、键盘、动作面全部经 `apply_edit`（改前拍快照 → 跑改动 → 改后拍快照
→ 入栈），所以撤销栈不可能出现“鼠标能撤、键盘撤不了”这类不对称。

**着色按一级分支，不按深度**：按深度着色会让同一层所有节点同色（实测截图里
“框架内核”与“应用生态”都是绿色），读者完全看不出“哪些叶子属于哪一支”——
而颜色存在的唯一理由就是标分支归属。有用例钉住（三个分支两两不同色）。

布局：tidy-tree 变体。列 x 按**每层最大节点宽**对齐（不按各自父宽），
纵向按“每棵子树的带高、父在自己的带里居中”。两种方向：`Right`（逻辑图）
与 `Both`（根居中、一级子节点左右交替，左右是两套列宽）。
布局**确定性**是硬要求（无随机、兄弟顺序即声明顺序），否则截图回归会飘。

回归：`tests/ui_mindmap_test.cpp`（`.mm` 往返/未知属性/深嵌套/编辑不变量/布局关系/键鼠/像素，
30 例 719 断言）。逆向验证已跑四项：成环检查、`richcontent TYPE="NODE"` 保留、
删除时的下标重映射、分支着色——每一处回退都让对应用例变红。

### 4.5 ui

#### 4.5.0 行排版分层（`LineLayout`）——「一行文字坐哪儿」的唯一实现

文本重直定位曾**在本仓被违反三条不同的路**：

| 路径 | 语义 | 谁在用 |
|---|---|---|
| `Element::paint_text` | 墨迹在盒子里居中 | 大多数简单组件 |
| `centered_line_top`（组件直接调） | 同上 | 按钮类 |
| `CodeEditor` 自己那套 | 行盒顶 + 局部偏移 | 编辑器 |

13 个组件各自调 `TextPort::draw` 并各自算垂直定位（`basic` / `input` / `list` / `table` /
`tabs` / `select` / `slider` / `toggle` / `overlay` / `title_bar` / `markdown_view` /
`element` / `code_editor`）。后果是**修一处不动另一处**：本仓 2026-10-07 的两轮返工
（「行间距全在行下方」→「背景和光标还是偏下」）就是在第三条路上反复打补丁，
而又造出六个散落的 helper（`line_block_offset` / `line_leading_split` /
`line_ink_top` / `line_ink_metrics` / `line_ink_height` / `centered_line_top`）。

**分层**（`include/st/ui/text/line_layout.hpp`）：

```cpp
struct LineGeometry {   // 全部相对盒子/行带的顶（与绝对位置无关 → 多行控件可缓存复用）
  float origin_y;       // 交给 TextPort::draw
  float ink_top;        // 高亮带 / 光标 / 下划线 / 缩进参考线的顶
  float ink_height;     // 上述元素的高
  float baseline;       // 多段/多列对齐的共同参照
};
layout_line(port, sample, size, box_height)             -> LineGeometry
layout_text_line(port, size, line_spacing, sample)      -> LineGeometry   // 多行控件用
```

三条铁律：

1. **居中口径是墨迹，不是行盒**：行盒含字体预留的头尾空间（实测 DejaVu Sans
   `hhea.ascender = 0.928em`，大写字母墨迹只有 `0.729em`），按行盒居中会把文字
   系统性推下约 2.5px（用户报的「按钮文本没有居中」）。
2. **中心公式不得多减一个 `below`**：`InkMetrics` 的语义是「基线上方 `above`、
   下方 `below`」，墨迹中心在基线**下方** `(below − above)/2`。写成 `(above + below)/2`
   会把文字压下 `below`（汉字实测 +2.00px）。**旧桩把这个 `below` 恒报 0，
   两个公式恰好相等**——桩把差异抹平了（`CONVENTIONS` §7.2 的假绿）。
3. **报不出墨迹时必须给兜底几何**：空端口/无字体环境下 `ink_height` 给 0 会让
   光标条直接消失（实测把 `ui_focus_semantics_test` 的像素断言打红）。
   这是本层要守的不变量：**调用方拿到的几何永远可用**。

**行带 = 整个行盒**（`ink_top = 0`、`ink_height = box_height`），**不是**“本行墨迹的范围”。
这是用户两报的唯一合理解（三次试错后按实测定下）：

| 现象 | 真因 | 修法 |
|---|---|---|
| 「背景和光标偏下」 | **文字没在盒里居中**（多减一个 `below`） | 修 `origin_y` |
| 「上部的背景没了」 | 带被缩成墨迹带（少了 7.7px） | 带**回到行盒** |

两报**不矛盾**：该修的是**文字居中**，不是带的长短。带若只包住墨迹，
**行距就变成带与带之间的空白缝隙**——“背景被切短了”。

**样本必须固定**（`kInkReferenceSample = "Ag(|)"`）：`shaped_ascent` / `ink_metrics`
都随**内容字符集**变化，逐行传本行文本会让纯中文行与纯拉丁行的基线错开数 px。

**与 `TextPort` 的分工**：`TextPort` 只管字体度量与画字形（它那个“收行盒顶、
内部 `baseline = origin.y + shaped_ascent`”的契约不变）；「放哪儿」属于本层。
组件里**不得**再写 `+1 / −2` 那类手调偏移——那是本层缺位时的补丁。

量尺与回归：`tools/line_box_probe.cpp`（行盒几何）+ `tools/ink_sampling_probe.cpp`
（参考样本口径）+ `tools/row_ink_probe.py`（**屏上像素**：带/墨迹/光标三者关系，
四个子命令 bands/center/parts/scan，会自动避让光标的半透明边缘）
+ `tools/line_box_balance.py` / `line_box_compare.py`（判据）；
`tests/line_layout_test.cpp` 六条 + `tests/text_baseline_test.cpp` 两条（回退即变红）。

> **脚本驱动的组件控制**见 §6.7（`ui::ScriptHost`）：JS 读写组件、事件桥、定时器，
> 与协议/C++ 共用同一套读写语义；跨语言边界采用「快照批量 + 变更集提交」。

```cpp
namespace st::ui {
class Element {                                  // 组件基类
 public:
  virtual ~Element() = default;
  ElementId id() const;                          // 稳定 id（未显式指定则按路径生成）
  virtual std::string_view type() const = 0;     // 组件类型名（tree 输出）
  virtual Size measure(const Constraints&) = 0;
  virtual void arrange(Rect final_rect) = 0;
  virtual void paint(const RenderContext&, raster::Surface&) const = 0;  // 立即模式直绘（Surface 为软件/GPU 共同抽象；保留模式 DisplayList 为 v0.3+ 演进项，见 docs/BACKLOG.md）
  virtual bool on_event(const Event&);           // 命中后的事件处理
  virtual void collect_semantics(SemanticsNode&) const;   // 语义树（tree/find/无障碍）
  ...
};
class UiRoot {                                   // 树根：布局 → 绘制 → 事件分发 → 脏区
 public:
  void set_child(std::unique_ptr<Element>);
  void layout(Size viewport);
  void paint(raster::Canvas&);
  bool dispatch(const input::Event&);            // 命中测试 + 捕获/冒泡
  Element* find(ElementId); std::vector<Element*> query(const Selector&);
  Theme& theme();                                 // 主题切换触发全树重绘
};
}
```
组件库（`include/st/ui/components/*.hpp`）——**已实现 76 个**：`Text` `Icon` `Button` `Input` `TextArea` `Checkbox` `Radio` `Switch` `Slider` `Select` `Tabs` `Table` `List` `ScrollView` `ScrollBar` `SplitView` `TitleBar` `WindowFrame` `ProgressBar` `Spinner` `Badge` `Avatar` `Chip` `Card` `Panel` `Divider` `Dialog` `Toast` `Tooltip` `CodeEditor` `MarkdownView` `Tree` `MenuBar` `MenuPanel` `ContextMenu` `FileDialog` `Breadcrumb` `Pagination` `Steps` `SegmentedControl` `HtmlView` `KeyValueRow` `Heading` `ColorPicker` `CommandPalette` `CompletionPopup` `DiffView` `MergeView` `ThemePicker` `TimelineView` `Terminal` `Viewport` `ListItem` `SelectPanel` `SlowContent` `Spacer` `EmptyState` `Banner` `Skeleton` `StatusDot` `AvatarGroup` `NumberInput` `SearchBox` `FormRow` `RadioGroup` `TagInput` `DividerLabel` `Accordion` `Toolbar` `StatusBar` `Sparkline` `ProgressRing` `Rating` `Kbd` `Link` `Connector`。

（2026-11-08 组件补全：五个包共 22 个组件 + `HtmlView`（含 `st/html` 解析/样式两层），
交付台账见 `docs/COMPONENT_PACKS_20261108.md`。2026-11-10 新增 `Connector`：任意两点/元素的连线，
支持直线/正交折线/三次贝塞尔三种路由 + 箭头/虚线/中点标注，命中为**沿线窄带**而非矩形。）
**规划中 2 个**（勿在文档外引用，待实现后移入上行）：`IconButton` `Dropdown`。
- 布局：自研 flex 子集（`direction`/`gap`/`padding`/`margin`/`grow`/`shrink`/`align`/`justify`/`wrap`/百分比/固定尺寸/自适应内容）。
- 样式：`Style` 结构体 + `Theme`（token 表）；状态 `:hover`/`:active`/`:focus`/`:disabled`/`:selected` 由组件按 token 插值。
- 图标：自绘矢量路径集（`IconName` + 路径数据），零位图资源、任意缩放清晰。

**v0.1.5 补全的组件能力**（画廊全场景覆盖反推）：
- **`SplitView`（可拖拽分栏）**：两个面板 + 中间手柄，拖拽改比例（`ratio` 夹取到
  `[min_ratio, 1-min_ratio]`）；悬停/拖拽三档视觉（发丝线 → `border_strong` → `primary`）；
  键盘 ←/→（左右分栏）或 ↑/↓（上下分栏）步进、Home/End 到两端、双击/单击分割线归位；
  属性面 `ratio/default_ratio/min_ratio/step/orientation`，动作面 `step_forward/step_backward/reset/set`；
  **单面板优雅退化**（占满全空间）；面板住在 `children_`（id/绘制/命中/语义树全部在树上）。
  由来：示例级自绘 `SplitHandle`（DESIGN §8.1.1 反推的框架缺口）——「该从示例级自绘升为框架组件」。
  **归位目标是 `default_ratio`**（2026-10-14）：默认 0.5（历史行为不变），应用可声明自己的
  自然比例——面板尺寸本就是应用决策，统一归到一半与「恢复默认布局」的语义不符。
  只记目标、**不动当前比例**（与 `set_ratio` 同一条声明式教训：configure 每帧跑，写死会
  把用户拖到的位置抹回默认）。gbcode 侧栏 = 1/5、底部面板 = 编辑器占 2/3（终端 1/3 高）。
- **`Table` 的两项几何契约**（2026-11-06）：
   · **泳道带真的占宽**（`lane_inset()`）：开了泳道的表，列与表头整体右移该宽度，
 自适应列均分的是泳道带之外的宽度。不加会让圆点/竖线压在首列文字上；
 ⚠ **2026-11-22 语义修正**：`set_lane_column_width` 从“整条带宽（每道分摊）”
 改为“带宽**下限**”——道间距固定 24px，带宽 = `max(预算, 24×道数+16)`。
 旧语义下 4 道只剩 8.5px/道（gbcode 传 34），圆点几乎贴在一起。
 ⚠ 带宽**不按内容需求叠取**（2026-11-29 试过三版均自相矛盾，已回退）：
 它猜不出调用方预算，而“定长列 + 自适应列下限 + 7 道”在 545px 窄栏里
 总和 648 > 545——物理上放不下，不是夹一下能好的。未解场景（道多 + 窄栏时
 主列被挤成省略号）记在 `docs/BACKLOG.md` P2（候选：限制道数 / 日志栏最小宽）。
  · **窄容器按优先级压缩固定列**（`TableColumn::min_width` / `shrink`）：
    固定列原先只拉伸不压缩，窄栏里会把主列挤成省略号。现在按 `shrink` 从小到大
    依次让位，每列不低过 `min_width`；没声明 `min_width` 的列**不参与压缩**（默认零影响）。
  只读属性 `column_widths` / `lane_inset` 供自动化断言“到底谁让了位”（截图只能看到“被截了”）。
- **`Table` 的行首连线图（LaneGraph）契约**（2026-11-16，对标 GitKraken）：
  · **绘制模型是「节点-边」，不是「按行画线」**。这点是结构性的，不是风格：
    `git log --graph` 只给一张**字符网格**（`|` `*` `/` `\`），它没有“边”的概念——
    `|` 只表示“这一行这一道有线经过”。按行把它画成竖线，线就只在“行”的粒度上成立，
    必然出两类毛病：① 可视区首/末行的线**悬空**；② 圆点与线各自独立画出，观感是
    “点线拼接”。正解：先扫出**节点**（`*` 所在的（行，道）），再只在「同一道上相邻
    两个节点」之间连线——线永远从节点到节点，天然不存在悬空线头。
    用户的判据原话：**圆点是节点，任何线都要在节点之间，不要有单独的线头**。
  · **两遍绘制：先边，后节点**。节点永远盖在边上（它是“线在这里相交”的那颗点，
    压在上面才不会被线割开）；不存在“上下半段各画一半”那种拼接口径。
  · **跨道连线（`/` `\`）画成三次贝塞尔曲线，不是直线**。分支图里“换道”表达的是
    「同一条时间线从 A 道走到 B 道」，直线斜边会被读成“两支独立的线相交”。两个控制点
    **从端点垂直引出**（手柄取跳距 45%），于是曲线在端点处与竖线切向连续（看不到折角）；
    端点取**相邻行的行中线**（那里正是相邻行节点/竖线的位置）。
  · **依道图必须单独压 body 裁剪**：表头绘制为了不被 body 裁掉半边 `pop_clip` 过，
    而依道段在它之后。不重压就会画进表头（实测：滚到中间时顶部那根线直接穿进表头）。
  · **数据源是拓扑，不是 `git log --graph` 的字符画**。
    归位到框架（2026-11-29）：`st::git::CommitQuery` + `st::git::LaneGraph`（`include/st/git/`）。
    查询用 `git log --date-order`（提交时间逆序，实测 2054 条零违例），泳道用
    `GraphBuilder` 增量分配：一笔提交占用“正等着它的那道”，第一个父继承同道，
    其余父（合并的另一侧）进最小空闲道。于是“边”是**显式的 (fromLane, toLane)**，
    且**跨页保留泳道**（分页续读时后一页的图能接上前一页的结束状态）。
    `Table::set_graph(nodes, edges)` 只接坐标，**不接字符**。
    ⚠ 为何不能用字符画：它是**渲染产物**，没稳定契约。实测：`|\` 的斜线落在**奇数格**，
    而“按道扫描”只读偶数格——跳道边整条丢失，表现为 **Merge 提交下方一片空白**。
    另外它把拓扑编成了像素：要回答“这笔提交有几个父、连到哪道”得从字符位置反推。
  · **不假定 `from_row < to_row`**（2026-11-29）：按提交时间排序后约 **0.5%~0.9%** 的边是
    「父在子之上」（`--topo-order` 下同一数据实测 40/600）。画布几何按**方向对称**实现：
    把路径当成「从 `from_y` 朝 `to_y` 走」，弯曲段永远在起点侧——反向边于是是同一条
    曲线的镜像，而不是“倒过来画”产生的手柄错位。
    ⚠ 两处曾经假定方向：纵向剔除 `from_y >= clip_bottom || to_y <= clip_top`
    （上行边整条丢掉）、`bend_end = from_y + stub + bend`（负方向上曲线跑到反侧）。
    判据：`tests/ui_table_scroll_lane_test.cpp` + `st::git` 的图用例。
  · **`Table` 的连线图只有一个通道**（2026-11-16 清理）。
    字符网格接口（收 `git log --graph` 的 ASCII 图区）与“每行一个列号”的简化接口
    均已**删除**，只留 `set_graph(nodes, edges)` + `clear_graph()`。
    判据：`rg 'set_lane_links|set_row_lanes'` 在源码里应为零命中
    （只剩描述历史的注释）。
  · **列表行数 = 提交数：不保留“纯连线行”**。
    `git log --graph` 为在字符网格里塞下斜边会**插一整行**（`|\`）；旧实现在列表里
    为它留一格，画面上就是**合并处一个空行**。改成拓扑边之后，跨道边是
    “两个节点之间的曲线”，**本就跨行**，不需要中间行占位。
    实测：本仓 40 笔提交 → `--graph` 输出 **51 行**（多出 11 行），拓扑图精确 40 行。
    对应地，`set_row_scales` 的所有行高为 1.0。
    判据：`tests/git_commit_graph_test.cpp`（节点数 == `rev-list` 行数；边不引用越界行）。
  · **交叉校验而不是逐字符比对**：`tests/git_commit_graph_test.cpp` 用 git 自己的图做
    **独立证据**，验证三件事：父数一致、合并点确有两条指向不同道的出边、自算道数不超
    git 图区宽度上界。不要求“两边排版完全一致”——git 会为视觉需要插额外连接行，
    逐字符相等等于把不可靠的东西又变成判据。
  · **表头可关**（`Table::set_show_header`，默认**开**）。
    存在的理由：有些表格的列含义自明（提交日志的“信息/作者/日期/哈希”），
    而表头吃掉 36px 的黄金视野，又是唯一不随滚动移动的色带。
    ⚠ 实现上**所有几何必须走 `header_height()`**（它关掉时返 0），不能直接用
    `kHeaderHeight`——不则“表头看不见了行区却没上移”，留下一道 36px 空白。
    另一个易错点：`header_rect()` 关掉时要返**空矩形**而不是“高 0 的矩形”，
    后者在多数判据里仍算“存在”（自动化判“列头在不在”会失效）。
    判据：`tests/ui_table_header_visibility_test.cpp`（回退 `header_height()` 即红，差 36）。
  · **泳道色按道号自动生成**（`Table::lane_color(idx, palette)`）——**只错色相**（2026-11-22 改）。
    色相 20° 步进，**饱和度 100% 与明度 42% 全统一**（参照 VS Code Git Graph 实测：
    四道 H203/H320/H122/H36，而 S 均 100%、L 均 42%）。第 0 道固定用主题 `primary`
    （“当前分支”的语义色）。
    ⚠ 旧实现是「色相 20° × 明度 8 档 × 饱和 4 档」三维轮转（576 道不重复），已废弃：
    它让第 2 道起就偏暗/偏灰，看上去像“某些分支被置灰了”（用户反馈原话“不够鲜亮”）。
    实测 16 道最小色距 **71**（旧三维轮转 62）——**只错色相在西个维度上都更优**。
    代价：色相 20° 步进时 **18 道回到同色**（360/20=18）——经用户确认的取舍：
    真实仓库极少超过 16 道并行分支（本仓实测最多 4 道）。
    该函数公开为静态函数：它是**纯函数、可复算的判断依据**，测试直接断言“任意两道色距够远”
    **且各道饱和度/明度相同**（后者是“不许回退到三维轮转”的护栏），
    不依赖截图像素采样（那量到的常是抗锯齿边沿色，会把真实色距会得小）。
  · **泳道图的绘制几何：固定道间距 + 自适应弯段曲线**（2026-11-22，对标 VS Code Git Graph）。
    几何量都抽成 `Table` 的公开常量（`graph_metrics()` 统一出口，测试与实现走同一入口）：

    | 量 | 值 | 参照实测 |
    |---|---|---|
    | 道间距 `kLanePitch` | **24px 固定**（不随道数缩）| 24px |
    | 线宽 `kLaneLineWidthMin/Max` | 2.0~2.8px | 竖线 2px |
    | 节点半径 `kLaneDotRadiusMin/Max` | 4.4~5.4px（直径 8.8~10.8）| **直径 10~11**（含抗锯齿）|
    | 弯段长度 `kLaneCurveBendRows` | **min(跨度, 0.92 × 行高)** | 见下 |
    | 两端竖直段 `kLaneCurveStubRows` | 0.06 × 行高 | 约 2px |
    | 弯段手柄 `kLaneCurveHandleRatio` | 0.70（对称）| 拟合 0.7（rms 0.026）|

    ⚠ **道间距曾经是“分摊式”的（真实缺陷）**：旧口径把 `lane_column_width` 当整条带宽，
    每道分 `width/(2×道数)`——4 道时道间距只剩 **8.5px**（gbcode 传 34），
    而参照是 24px。现在改为：道间距**固定**，带宽 = `max(预算, 道间距×道数 + 两侧留白)`，
    即预算只当**下限**（默认 28 只够一道，当上限用会默默把多道压成一团）。

    ⚠ **曲线形态：弯段长度 = min(纵向跨度, ≈0.9 行高)，两种错法都实测过**：
    · 手柄按跳距成比例（整条边一条贝塞尔）⇒ 跨 5 行时拉成贯穿全程的缓斜线
     （实测跨度 180px 时 0.5 行处只走 **6%**，而参照是 ≥46%）；
    · 弯段固定得很短（0.55 行高）⇒ 相邻行换道时弯段放不下（0.5 处已走 **0.85**，参照 0.50）。
    正确规律：相邻行换道时弯段**铺满整条边**（就是一条贯穿曲线），跨多行时
    弯段只占开头约 0.9 行高、余下全是竖直（“就近弯完，不拖成斜线”）。

    ⚠ **量尺三坑（都实际踩过，每一步都得出过错误结论）**：
    ① 不做色相隔离 ⇒ 重心被邻道竖线拉偏；
    ② **节点直径量错**（量成 7px，实际 10~11）⇒ 把节点内部的直线当成“竖直段”，
     得出“两端各 22% 竖直”的错结论；
    ③ 只看重心不看**墨迹跨度** ⇒ 已并入目标道竖线的行也被当成“已完成横移”，
     把弯段长度量成整条边的跨度。
    所以 `tests/ui_table_lane_geometry_test.cpp` 里有一条**量尺基准用例**
    （`table_lane_dot_size_is_measured_from_pixels`）：从像素量节点直径并钉在 10~11px，
    任何后续量曲线的测试都以它为尺。

    判据：`tests/ui_table_lane_geometry_test.cpp`（道间距不随道数缩、曲线四采样点、
    跨 5 行边也在 1 行内弯完、节点是圆不是方、节点尺寸基准）
    + `tests/ui_table_lane_stub_test.cpp`（拓扑不变 + 颜色只错色相）。
    **逆向验证**：把弯段改成按跳距成比例 → 跨 5 行用例两条断言变红；
    把节点半径回退成 2.7 → 尺寸断言变红。
  · **`Color::to_hsl()` 是 `from_hsl` 的逆**（2026-11-16 新增）。
    存在的理由：按主题基色“换色相、保留明暗语气”时必须先把色拆成 HSL 再重组，
    而单程 `from_hsl` 无法从主题色拿回自己的饱和度/亮度。
    契约：① 往返一致（`from_hsl(*to_hsl(c)) ≈ c`，8bit 量化容差 1）；
    ② **灰阶分支 `delta == 0` 必须返回 `saturation = 0` 而不是 NaN**
    （NaN 会让重组后变黑，而“某条线不见了”不会报错）；③ `hue ∈ [0,360)`，单位为度。
    判据：`tests/math_color_hsl_test.cpp`（教科书锚点 + 灰阶无 NaN + 双向往返）。
- **`svg`（SVG 图标子集渲染，2026-10-03）**：图标数据源从私有路径表升级为 **SVG**（业界图标库
  的通用语）：path `d` 全指令（含 A 圆弧→贝塞尔、S/T 平滑反射、相对坐标、隐式重复、科学计数法）、
  基本形状、`viewBox`→目标矩形变换（preserveAspectRatio meet/slice）、`<g>` 样式级联 +
  `transform`、`<symbol>`/`<use>` sprite + defs 形状引用（防环）、`fill-rule=evenodd`（孔环拆分
  到非零绕向——不用 `Path::reverse`，它语义是断开非反转）。**颜色语义对齐图标库惯例**：无 fill
  = 缺省黑（Codicons）；`fill="none" stroke="currentColor"` = 描边 + 环境色着色（Lucide/Feather）；
  显式色不被 override 覆盖（多色图标不破坏）。`svg::IconSet` sprite 装载 + `IconSetPainter`
  按 (id,物理尺寸,颜色) LRU 缓存位图（同尺寸零重栅、尺寸变了重新矢量光栅——任意缩放清晰的
  根源）；`Icon::draw` 统一入口「内置表优先、SVG 补位」，`svg:` 前缀强制 SVG 源。实测踩过：
  sprite 根的 presentation 属性在 symbol 包外壳时丢失 → 整集塌成黑色实心剪影（视觉断言抓出）。
  画廊「SVG 图标集」卡 17 图标 ×三档尺寸逐个可核对；gbcode 活动栏/状态栏/标题栏已切 SVG 源。
- `Toast::set_auto_dismiss_ms`：自动消失（帧时间轴驱动，`expired()` 可查、`on_dismiss` 回调、属性面
  `auto_dismiss_ms`/`expired` 可读写）；到期那帧**连阴影都不落盘**（推演前置在 `paint()`）。默认 `0`=常驻。
- `Table::set_selected_row/selected_row`：选中行（`primary_soft` 底 + 主色左缘条 + 主色文字，压过斑马纹/hover）；
  属性面 `selected_row`（`-1` 清除、越界拒绝）；语义值 `8x5 sel=2` 可断言；`clear_rows` 一并清选中。
- `TextArea` 属性面补齐（`value/text/placeholder/cursor_index/scroll_offset` + 动作 `clear/submit`）——
  此前未实现，`set value` 被静默忽略（与 `Input` 踩过的坑同类）。
- 叠加层 z 序修正：`paint`/`paint_frame` 中 overlay 改在内容**之后**绘制（浮层在景上）；
  `UiRoot::find/query` 同步覆盖叠加层（对话框/轻提示/下拉面板此前从选择器里消失）。
- `UiRoot::find` 同 id 多实例时**可见优先**（2026-10-13，gbcode「常驻+隐藏」侧栏亲历）：
  先取可见实例，全不可见才盲取第一个——否则按 id 的 `get`/点击命中哪份取决于声明
  顺序，自动化会点到 0x0 隐藏残留且表现为「点了没反应」。

**vsedit 反馈驱动的编辑器形态能力**（类编辑器应用反推）：
- **事件派发契约**：`on_event` 返回 `true` = 消费（冒泡停止）、`false` = 放行（继续冒泡到
  父级；到达根后进入全局语义）。组件只对**认识的键**返回 true——未识别组合键必须放行
  （否则全局快捷键没有落点），**只读/无操作的分支同样必须放行**（返回 true 却什么都不做
  等于把键吃掉：只读编辑器曾因此把 Tab 吞下，焦点被永久扣住、Tab/Shift+Tab 均无响应）。
  「键自含」如编辑器的 Tab 缩进，也由这同一个返回值表达（可编辑 → true → 焦点不动）；
  不另立平行的声明式接口（那会与真值漂移，且无调用方）。
- **文本来源契约（`KeyDown` vs `TextInput`）**：**可打印文本只由 `TextInput` 提供**，
  `KeyDown` 只表达「按了哪个键」——组件不得从 `KeyDown::key` 里取单字符当文本。
  理由不是风格，而是**平台事实**：Win32 上一次物理按键产生 `WM_KEYDOWN` **与** `WM_CHAR`
  两个消息（后端消息泵调 `TranslateMessage`），分别转成 `KeyDown(key="a")` 与
  `TextInput(text="a")`——两条都属于同一次按键，任何「两边都当文本」的实现都会把字符
  写两遍。`Enter`/`Tab`/`Backspace`/方向键/`Ctrl+字母` 不产生 `TextInput`，仍只由 `KeyDown`
  翻译；修饰 + 方向/Home/End 在 `KeyDown` 侧按 xterm 参数编码
  （`CSI 1;<1+Shift+2*Alt+4*Ctrl><A|B|C|D|H|F>`；判定必须**先于**裸键分支，否则被裸键字符串比较整片吃掉）。
  `Terminal::key_bytes` 是这条契约的**纯函数入口**（可逐条断言；见 `tests/ui_terminal_input_test.cpp`）。
- **全局快捷键**：`UiRoot::register_shortcut(key, {ctrl,shift,alt,meta}, handler)`；
  KeyDown 派发顺序固定为**快捷键表 → 浮层 → 焦点元素 → Tab 焦点环**（后注册优先；
  派发前不可见子树整体不接键——隐藏面板里的组件不该继续吃键盘，2026-10-09；
  handler 返回 false 放弃消费继续下沉）。**枚举面**（2026-10-16，BACKLOG 3982）：
  `UiRoot::shortcuts()` 返回注册表的只读**值快照**（`ShortcutInfo{name, mods}`，
  name=登记名（小写归一，即派发比对键）、顺序=注册序）——帮助卡/文档生成/对账
  从它取材，不暴露 handler、不交出内部引用（枚举面只读，写入仍只有
  register/unregister 两个口）。应用侧示范：gbcode 的快捷键卡从它生成，
  「表与代码同源」——注册、卡片、对账测试三面共用单源表
  （`apps/gbcode/shortcut_help.hpp`；对账见 `tests/gbcode_shortcut_card_test.cpp`）。
- **命中拦截**：`Element::intercepts_input()`（默认 true）——不可见/不拦截的浮层不再
  截住下层内容（`Dialog` 覆写为 `visible()`）。
- **行为注入**：`Element::set_event_handler(fn)`（组件实现之后、冒泡之前调用；免子类化
  的小交互，如拖拽把手改宽度）。
- **叠加层排布形态**：`add_overlay(el, OverlayLayout::Stack|FillViewport)`——
  FillViewport 时 overlay 分到全视口矩形自行定位卡片（模态遮罩/命令面板标准形态；
  `Dialog` 免 `set_viewport_rect`，`Toast` 底部居中且不遮内容；Stack 保持历史堆叠行为）。
- **Tabs 编辑器化**：`Tab{key,label,modified,closable}` + `sync_tabs`（key 复用、活动态跟
  key 走）+ `on_close`（点 × 触发，不删标签）+ 溢出滚动（箭头/滚轮/夹取，
  `scroll_offset()` 可读写，active 项自动滚回可见）。
- **终端面板化（2026-10-09）**——`Terminal` 从"单屏组件"升级为"面板级组件"，配套四件框架能力：
  - **标签栏活了**：会话表 → `Tabs` 的 `sync_tabs`（稳定 key = 会话序号；标题变化只更新
    label 不重建活动态），`arrange` 里同步；`on_close_last_session` 语义不变。配套
    `cycle_session(forward)`（Ctrl+PageDown/PageUp/Ctrl+Tab 的键盘导航归组件）。
    **默认标签标题 = shell 短名**（`bash`/`pwsh`——真实身份比序号有用；shell 的
    `OSC 0/2` 标题到达后覆盖它，也可显式传 title）。
  - **面板头并入标签栏（同日二轮）**：独立面板头那 32px 删掉，动作全部住进标签栏
    尾部（Windows Terminal / VSCode 同款形态）。内置三钮：清屏（常驻）、中止
    （busy 时；PTY 模式下 busy = shell 活着，是常态——中止调
    `PtySession::interrupt_foreground()` 中断当前命令、保留 shell）、
    收起（宿主装了 `on_request_collapse` 才出现——面板收起是布局决策，归宿主）。
    动作面 `collapse` 与内置钮同链路；`add_header_action` 供宿主自挂钮。
  - **中止的投递手段按平台分（2026-11-13）**——`PtySession::interrupt_foreground()`：
    POSIX 写 `0x03`（行规程向后台进程组发 `SIGINT`，标准行为）；Windows **不能**写 `0x03`
    （ConPTY 不把它变成 `CTRL_C_EVENT`：实测命令照常跑、shell 不回提示符；
    `AttachConsole` + `GenerateConsoleCtrlEvent` 也无效——ConPTY 没有可 attach 的真实控制台），
    改为**终止 shell 的直接子进程**（命令死、shell 活、回提示符并能继续执行，三项实测均成立）。
    ⚠ 由此而来的语义边界：**shell 内建/cmdlet**（`Start-Sleep`、`cd`……）不起子进程，
    对它们“中止”不适用——Windows 上真要打断 cmdlet 本身只能关会话。
    描述见 `docs/PITFALLS.md` 场景 29（含“新字节 ≠ 被打断”那个量尺错误）。
  - **回看滚动条**：复用 `ScrollBar` 子件（拖拽/点击轨道/hover 加宽全是既有组件的事），
    组件只做「回看偏移 ↔ 滚动偏移」换算（同一状态两个视图）；备用屏（vim/htop）里隐藏。
    翻离底部时右下角「回到底部」浮钮（点击归零偏移，与滚轮路径同一状态）。
    ⚠ 回看偏移变化要标 `layout_dirty`（只 mark_dirty 重绘不重排，滚动条 thumb 会停在
    旧位置——e2e 实测抓到）。
  - **`content_child_count` 覆写**：内部件（tabs/view/scrollbar）不归声明式管（与
    `ScrollView` 的滚动条同一条不变式，防末尾裁剪误删后裸指针悬垂）。
- **`Tabs` 尾部动作区（2026-10-09）**：右缘固定一排宿主动作钮（不随标签滚动）——
  内置「+」新建（`on_add` + `show_add_button`，空表也画，关到零能重开；溢出箭头与
  「+」共用右缘时箭头贴边）+ 轻量图标钮 `add_trailing_button(icon, tooltip, on_click,
  enabled)`（自绘图标 + hover 提亮 + 禁用置灰；后挂的贴「+」侧）+ 重活入口
  `set_trailing_content`（自定义元素，arrange 自动布局在动作钮左侧）。
  几何从右往左：`[箭头贴边][+][动作钮…][自定义内容][标签滚动区]`；`max_scroll`
  让出尾部宽（否则末几个标签被钮盖住还以为能滚到）。动作面 `add`/`close`；
  `tab_key(index)` 公开 key 取值——`dsl::tabs` 的 `on_close` 改传 key（旧写法传
  `tab_label`，「标签名 ≠ key」时（如 `untitled-1.txt` vs `untitled-1`）调用方按 key
  对账对不上，关闭静默落空——e2e 实测抓到的存量缺陷）。
- **`SplitView` 面板显隐（2026-10-09）**：`set_first_hidden`/`set_second_hidden` ——
  隐藏侧退出布局与交互（另一侧单面板退化占满、手柄消失），**子元素留在树上**
  （状态保留，重新显示原样回来）。与"从条件分支里抽掉一侧"的区别：抽掉会销毁子元素
  （声明式末尾裁剪）。属性面 `first_hidden`/`second_hidden` 可读写，动作面
  `toggle_first`/`toggle_second`（无参 = 切换）。
- **剪贴板窄接口（2026-10-09）**：`Element::HostFocus` 加虚函数 `host_clipboard_text()`
  （缺省空串）——剪贴板是**平台**能力，组件不该知道 backend。`UiRoot` 装 provider
  （`Application` 在 start 时接 backend 的既有实现），`Terminal` 的 `Ctrl+Shift+V`
  经它取文本送字节（LF/CRLF 归一为 CR；无宿主时静默降级）。字号档位
  `Ctrl+=`/`Ctrl+-`/`Ctrl+0` 同批接入（`set_font_scale` 夹取 [0.5, 3.0]）。
- **文本编辑类默认可聚焦**：`Input`/`TextArea`/`CodeEditor` 构造即 `set_focusable(true)`——
  点击聚焦只认 `focusable()`，而键盘激活（`activate()`）又要求先有焦点，默认 `false` 是
  死循环（点击永远聚焦不了编辑器）；宿主不再需要 `set_focusable(true)` 的集成 workaround。
- **焦点语义严格化**：`UiRoot::set_focus` 按 `focusable()` 裁决并返回 `bool`（不可聚焦即拒绝），
  消除「焦点在它、Tab 环跳过它」的状态分裂；`input.text`/`app.focus` 遇到不可聚焦目标
  直接报错（不再默默把文本送给旧焦点元素）。
- **Tree**：扁平可见行数组 + `sync_nodes`（key 复用、选中态跟 key）+ `on_toggle(key,
  expanded)` 懒加载（目录展开时才 list_dir）+ ↑↓/Enter/←→ 键盘导航。
  **行高可配**（`set_row_height` / 属性面 `row_height`，默认 26）：密度是**宿主场景
  的属性**——资源管理器要密（资源管理器/导航栏那种贴近桌面文件管理器的量级，
  gbcode 用 24），设置面板里的可点清单可以松（触屏/大屏），两边不该互相绑死。
  （旧值是写死的 40，用户反馈“资源管理器的条目间距太大”。）
- **MenuBar / ContextMenu**：声明式 `Menu{id,label,items[]}`；`make_panel(i)` 锚定标题
  正下方（Stack overlay 不锚定，面板自己落到 anchor）；ContextMenu 挂 FillViewport、
  dismiss barrier（面板外点击关闭并消费，MouseMove 照常穿透）、越界翻转/夹入视口。
  `MenuPanel::set_items(items)` 支持**构造后换条目**——声明式路径要求无参构造，
  没有它就只能整块重建（面板内的高亮/尺寸缓存全丢）。
  **菜单栏标题是 toggle**：**再点已打开的那个标题 = 关闭**（与浏览器/VSCode 菜单栏同一套
  手感）。这要求“打开”与“关闭”是两条真路径（`on_open_menu` / `on_menu_close`），
  无条件 `set_open_index(index)` 会让“再点一下关掉”永远做不到。
  `DoubleClick` 是**菜单栏认识的手势**：必须**收下**（`handled`），否则它会冒泡到标题栏
  变成“双击标题区 = 最大化/还原”（菜单栏长在标题栏的附属槽里）。
- **`Button` 的宽度契约**：显式 `style.width` 优先，否则按内容宽并**夹到
  `constraints.max_width`**；文本超长先 `ellipsize` 再量宽。
  旧实现里 `measure` 是 `(void)constraints` —— 窄容器里的长标签按钮会**横向溢出**
  到相邻面板之上（实测：侧栏 Git 变更项的路径叠在代码编辑器上）。
- **`Spacer` 的非负尺寸**：`arrange` 把副轴尺寸夹到 `≥ 0`（容器比占位块矮时，
  旧实现会给出负高度矩形——协议/测试读到的“这块多大”不该是负数）。
- **`ScrollView::set_follow_end(bool)` / `at_end()`**：跟随底部是**持续意图**，
  在 `arrange` 里量完新几何后执行。调用方自己 `scroll_to(1e9)` 不行——
  `max_scroll()` 取的是上一次布局的 `content_height_`，会被旧上限夹住（详见 BACKLOG）。
- **`Element::set_event_handler` 由分发层统一调用**：组件覆写 `on_event` 不再让它失效
  （旧行为：任何覆写了 `on_event` 的组件上装的 handler 永远不被调用）。
- **`Text` 显示多行内容必须 `set_multiline(true)`**：缺省是单行省略，
  用它显示日志/滚回时不报错、内容也不丢——只是全被折在一行里。
- **FileDialog**：**三种模式**（`Open` / `Save` / `Directory`）+ 目录导航 + 自绘文件列表 +
  自绘文件名输入行 + `on_confirm(path)`/`on_cancel`；fs 失败呈现错误行不崩溃。
  - `Mode::Directory`（选择目录，2026-10-07 加）：确认返回**当前目录本身**
    （不是「目录/文件名」拼接）；文件名行**隐藏**且不收文本输入；
    **点文件条目不确认**（只高亮）——否则浏览时误点会把“该文件所在目录”当结果交出去。
    按钮文案为「选择此文件夹」。它让应用能做“打开文件夹／换工作区”，
    而原先只有 Open/Save，工作区只能靠启动参数定死、运行期换不了。
  - `set_mode()` / `mode()`：声明式路径用（组件由 `create_element` 无参构造，
    模式得构造后设）。切到 `Directory` 会**清空文件名**——那个名字属于上一个模式。
  - 属性面 `mode` 回报 `"open"` / `"save"` / `"directory"`。
  - **跨平台选择器增强（2026-10-09）**——从"能选"到"好用"：
    - **面包屑路径**：当前目录按分隔符拆段、**每段可点跳转**（替代只能逐级 `..`）；
      末段（当前位置）主色、其余弱色。根段显示 `/`（POSIX）/ `C:`（Win）。
      几何经 `crumb_rect(i)` 暴露（测试与自动化定位用）。
    - **位置侧栏**：主目录（`fs::home_dir`，跨平台）+ Windows 盘符（枚举不到就不显示）
      + 宿主自定义项（`set_places`，不存在的路径自动跳过）。激活判定是
      "**当前目录等于或位于其下**"（只比相等会让用户进了子目录就丢掉导航上下文）。
    - **后缀过滤**（`set_name_filters`）：白名单（`.cpp|.md` 口径，自动补点/转小写）；
      **目录永不过滤**（导航必需）。可见集合经 `visible_` 下标映射，`entry(i)`/
      `entry_count()`/命中/键盘导航全走同一口径。
    - **隐藏文件切换**（`set_show_hidden`，`.` 开头；默认关）+ **新建文件夹**
      （`create_folder`，重名自动 `-1`/`-2` 后缀、建完就进入）——两者在面包屑行右端
      有常驻钮（图标用内置 `eye`/`eye-off`/`folder`）；`Ctrl+Shift+N` / `Ctrl+H`。
    - **列表滚动条 + 选中行自动滚入可视区**；`Home`/`End` 跳首/末；
      列表高**对齐到整行**（不留半行硬切）。
    - 属性面补 `show_hidden` / `filters` / `places`；动作面补 `new_folder` /
      `toggle_hidden` / `goto_crumb` / `goto_place`，并把 `select`（**单击**：选中+回填、
      **不确认**）与 `activate`（**双击**：目录进入/文件确认）分开——
      旧版 `select` 走的是双击语义，自动化想“点一下那一行”却当场把文件打开了
      （**打开真实项目实测踩到**）。
    - **两个框架级缺陷（同轮修）**：
      ① `FileDialog` 在 `arrange` 里建按钮子件，而 `UiRoot::layout` 的主题下发
      （`apply_theme_tree`）**在这之前已跑完**——按钮 `style_` 停在默认值，
      主按钮无主色底、次按钮无描边，两个都成了"裸文字"（用户看不出该点哪个）。
      修法：组件存下上次主题，新建子件后立即补一次下发；`apply_theme` 也转发给已有子件。
      ② `UiRoot` 对 `FillViewport` 浮层只 `arrange` 宿主到整个视口、**不重跑 measure**，
      而 `OverlayHost`（Panel）按子元素的 `measured_size` 分 flex 空间——子元素
      测量值停在旧帧（实测 `FileDialog` 1280×420）：**遮罩只盖上半屏、卡片贴顶**。
      修法：`OverlayHost::arrange` 先用真实矩形重测子元素再走 `Panel::arrange`
      （`grow`/`Stretch` 的 flex 语义原样保留——查找条那类自然尺寸浮层仍是自然高）。
- **工具链（stpm）**：**g++ 优先（主版本 ≥ 13），clang++ 次之**——两族是**同一条口径**
  （GCC 风格标志 + `-MMD` 依赖 + `-l` 链接 + libstdc++），因此构建系统只有一套命令，
  没有"标志翻译层"。唯一需要清单显式声明的是 `target_triple`（`clang++` 的默认目标跟着
  它自己的构建方式走，Windows 上官方包是 MSVC 目标——给成 `x86_64-w64-windows-gnu`
  才走 libstdc++ 那条口径）。PCH 消费端是同一拼法（`-I` 指向 `.gch` 所在目录 + `-include`）。
- **控制通道**：`capture` 落盘白名单默认含**控制文件所在目录**（智能体会话目录直落
  截图，免二次搬运）。

### 4.5.0 属性描述契约（`st/ui/core/property_schema.hpp`）：一份元数据驱动三件事

`Element::property_names()` 只回答「**名字**是什么」。它足以支撑控制通道的
`get`/`set`，但回答不了生成界面的三个问题：**类型**（数字还是布尔）、
**范围**（写 500 与写 5 是否等价）、**怎么显示**（该用滑块还是开关）。

于是参数被写了两遍：一次在组件的 `get/set_property` 里，一次在某个面板的
`build()` 里。加参数要改两处，漏一处就是「能设但界面上没有」或
「界面上有但设了不生效」——两者都只表现为「这个控件好像没什么用」。

**契约**：组件可选覆写 `property_schema()` 返回一张 `PropertyDesc` 表
（名/类型/范围/步进/说明/候选项/只读/折叠）。同一张表同时供给：

| 用途 | 入口 |
|---|---|
| 程序读写 | 组件的 `get_property` / `set_property`（描述与实现**同源**）|
| 面板生成 | `property_schema_to_json()` 导出后由任意前端消费 |
| 外部自省 | 控制通道导出（智能体不读源码就能知道有哪些参数、范围多少）|

**三条约束**：

1. **不改进 `Element` 的虚函数面**——默认返回空表，存量组件零改动、零开销
   （渐进采用）。
2. **夹取只能有一份**：`clamp_property_value()` 是唯一入口，组件实现与面板都调它；
   `min_value`/`max_value`/`step` 必须真的用于夹取，不是写在描述里另夹一套。
3. **描述必须自洽且可校验**：`validate_property_schema()` 拦下重名、
   反向区间、`step` 大于整个区间、`choice` 无候选项、非 `choice` 给了候选项。
   这些错误**不会崩、不会报错**，只会生成一个“拖到底也不动”的控件。

> 模型的出处：成熟三维/影视工具（Blender RNA、Houdini parameter template、
> Nuke knob）都是“一份元数据同时驱动读写、面板生成、脚本自省”——
> 本契约把这层自省能力作为框架的**公共设施**提供，而不是让每个应用自建一套。

#### 4.5.0.1 从表生成面板（`st/ui/dsl/property_panel.hpp`）

`PropertyDesc` 只描述数据；`build_property_panel()` 把它变成控件。
**这是契约真正落地的那一步**：不做它，“一份元数据三用”就只是口号。

```cpp
// 裁云检查器：不再手写每个 slider，遍历表即可
st::ui::PropertyPanelHooks hooks{};
hooks.id_prefix = "inspector-layer";
hooks.read  = [..](std::string_view name) { return caiyun::get_layer_property(*layer, name); };
hooks.write = [..](std::string_view name, std::string_view value) {
  return caiyun::set_layer_property(*layer, name, value);
};
(void)st::ui::build_property_panel(c, caiyun::layer_property_schema(), hooks);
```

**量程映射抽成两个纯函数**（`property_to_unit` / `property_from_unit`）：
`Slider` 的值域是固定的 `[0,1]`（公共组件契约，不因一个面板而改），
而属性区间是真实量程（`-360..360`）。换算错一个方向，面板就变成
“拖到底把值写到 0”而控件看起来完全正常——所以它必须可被测试直接验证，
而不是埋在某段 UI 回调里。

**四类控件由 `PropertyType` 决定**（不由调用方逐个指定，否则“描述说 Number、
面板给输入框”这类不一致又会回来）：Number/Integer → 滑杆（带量程映射）、
Boolean → 开关、Choice → 下拉（候选来自描述）、Text/Color → 单行输入。

**`readonly` 默认生成禁用控件**（而不是不生成）：看见了但点不动，
比看不见更容易理解——用户不会以为功能缺失。`advanced` 默认折叠。

### 4.5.1 交互元素与元素身份（每条都由实际缺陷换来）
| 约定 | 为什么 |
|---|---|
| **动作一律放在 `virtual void activate()`** | 它是所有激活路径的唯一汇聚点：鼠标点击（`on_event`）、协议 `invoke(click)`（`invoke_action`）、脚本 `ui_invoke`。写在 `on_event` 里 → 真实点击有效、`invoke(click)` 静默无效（列表项踩过），而自动化只能走 `invoke` |
| 容器要提供**成对的**增删接口 | 只能追加不能清空 → 过滤/按新数据刷新无法实现（`List::clear_items` 由此而来） |
| 自动生成的 id 必须**稳定、唯一、无控制字符** | 选择器、协议消费方、脚本层都拿它当键。生成时用**拥有型**容器拼装（`vector<string>` 而非 `vector<string_view>`——后者会指向临时字符串，拼出垃圾字节与 NUL） |
| 刷新数据用 `sync_items` 而非 `clear_items` + 逐个 `add_item` | 前者按 `key` 复用子元素，**id 与选中态都保持**；后者索引推倒重来，外部按 id 引用会错位、选中态静默丢失 |
| `UiRoot` 的 `focused_`/`hovered_`/`pressed_` 必须**用前校验** | 它们是裸指针，而子树会被重建/替换。每次使用前做"仍不在树上"的检查——**只比较指针、不解引用**（指向已销毁元素时解引用即 UB）。校验点：`dispatch()`、`update_hover()`、`set_focus()`、`focused()` |
| **“指针还在树上”不能代替“结构没变”** | 地址会被复用：`clear_children` + 逐项重建时新元素常落在刚释放的地址上，`hovered_` 于是看起来指向一个活元素，`update_hover` 的 `hovered_ == target` 早退让新实例永远收不到 HoverIn。结构变化由挂入/摘下点主动上报（`Element::notify_structure_changed` → `HostFocus::host_structure_changed`），不靠事后猜（见 §5.0.2） |
| 组件不得声明与 `Element` 保护成员**同名**的成员 | 遮蔽（shadowing）**编译零警告**，且症状静默：焦点写基类、读遮蔽副本时功能失效而测试全绿（`CodeEditor` 自带 `bool focused_{false}` → 光标永不绘制、括号高亮失效；而直接调 `set_focused` 的组件级单测读写落在同一侧，全体通过）。有独立语义就**改名**（`KeyValueRow` 的显示标签 `key_` → `label_`：基类 `key_` 是稳定逻辑身份、参与自动 id，不是显示文案）。守规则：lint `L13` |
| `semantics_flags()` 覆写必须以 `Element::semantics_flags()` 起手 | 用 `SemanticsFlags flags{}` 重建会丢掉 visible/enabled/focused/hovered/pressed → 焦点经 `UiRoot::set_focus` 设置时，语义树与 `:focused` 选择器恒报 false（控制通道看到的元素状态与真实不符，`tree`/`:focused` 全不可信）。守规则：lint `L13` |
| 焦点只能经 `UiRoot::set_focus`，且它按 `focusable()` **严格裁决** | `focusable()` 是「能否持有焦点」的契约，Tab 焦点环按它筛选；无条件赋值 →「root 焦点指向它、键盘派发给它、Tab 环跳过它」的状态分裂。不可聚焦即拒绝并返回 `false`，调用方如实上报（`input.text`/`app.focus` 目标不可聚焦直接报错——此前会静默不聚焦、**把文本送给旧焦点元素**，写错元素比报错危险） |
| 文本编辑类构造即 `set_focusable(true)` | 点击聚焦路径只认 `focusable()`（`hit_test → focusable() && set_focus`），而 `activate()`（Enter/Space）又要求先有焦点——默认 `false` 是个死循环：**点击永远聚焦不了编辑器**（`Input`/`TextArea` 早已如此，`CodeEditor` 补上） |
| 自绘组件的 `paint_content` 画布是**视口绝对坐标** | 必须以 `bounds_.x/y` 为原点偏移；按局部坐标画会整块位移（实测：自绘树上移 70px 压住标题、标签画进顶栏）。基线接口（`paint_box`/`paint_text`/子节点）已按 `bounds_` 落位，只有自己的几何需手动偏移（长期选项：绘制前自动 translate+clip 改为局部坐标，需全组件迁移，单独立项） |
| **裁剪器件（`Style::clip_children`）的命中也要裁** | 子元素超出容器矩形的那一部分**既不可见也不可点**（同一份裁剪不能只对像素成立、对输入不成立）。反例实测：终端滚回文本滚动后 bounds 为 `y=-119 / 高 851`，横跨整窗，而命中侧不裁 → **点标题栏/菜单栏命中的是它**（感受：“顶部那条点不动了、菜单打不开”）。实现：`UiRoot::hit_test_subtree` 每层先问 `clip_children`；`ScrollView` 在构造里声明它（与它 `paint` 里压的裁剪同源）。回归：`tests/ui_scroll_clip_hit_test.cpp`（把命中裁剪或该声明任一去掉即变红） |
| **一次物理手势只能算一次**：动作统一在 `Click` 上做，`MouseDown`/`MouseUp` **只做视觉**（悬停/按下态），且**同一手势的 `Click` 只许一个** | 同一件事被算两次，症状就是“点一下、行为走两遍”。`MenuPanel` 曾把 `Click` 与 `MouseDown` 合在一个 `case` 里：**按下那一刻就激活并关掉面板**，而鼠标还没松开——真正的 `Click`（与随后的 `MouseUp`）落到**下层元素**上，用户感受是“点菜单秒退、还透着点到了下方”。正确分工：`MouseDown` 只更新高亮/按下态，`Click` 才 `activate()`。同类账还有后端侧（见 §4.6 Win32「双击的 `Click` 不许多发」）：一次双击产生几个 `Click` 由**后端**负责算准，不能让每个组件各自用标志位去猜——那样每新一个组件就再踩一次。回归：`tests/ui_menu_test.cpp` 的 `menu_panel_item_activates_once_per_physical_click`（回退即 `activated 3 != 1`） |

#### 4.5.1.1 元素身份：`id` 与 `key` 的分工

| | 显式 `set_id` | `set_key`（推荐） |
|---|---|---|
| 表达 | 这个元素**叫什么名字** | 这个元素在**兄弟之间是谁** |
| 层级 | 完整 id，自己拼路径 | 只给身份，路径/去重/选择器安全由框架管 |
| 重排后 | 只要没改动就稳定 | 稳定（与位置无关） |

自动 id 的片段规则：有 `key` → `Type@<sanitized-key>`（如 `tasks/ListItem@task-42`）；
无 `key` → `Type[index]`。`key` 会被转义成选择器安全字符（非 `[A-Za-z0-9_-]` → `-`），
因为 id 的本职就是**被外部引用**（`#tasks/ListItem@task-42`），而被选择器切词用的
`#`/`.`/`:`/`[`/空白 出现在 id 里就再也定位不到。

`key` 是**业务身份**（任务 id、行主键、配置项名），不是显示文案：文案变了 id 不变，
这正是"按 id 引用"能跨刷新存活的前提。兄弟间 `key` 重复会在插入时告警（否则自动 id 撞车，
按 id 查找可能命中另一个元素）。

```cpp
list.sync_items({{.key = task.id, .label = task.title}});   // 同 key 的项沿用同一元素与同一 id
```

### 4.5.2 声明式 UI（`st::ui::dsl` + `ui::DeclarativeHost`）——状态驱动的编排层

> 完整设计：`docs/declarative.md`（双宿主路线图）；本节钉住已落地部分的形态与铁律。

对标 Jetpack Compose（remember/mutableStateOf/重组）与鸿蒙 ArkTS（@Component/@State/build）。
一句话：**描述界面随状态变化的最终形态，框架把状态变化翻译成对真值树的最小修改**。
**C++ 与 JS 双宿主均已落地**——同一语义规范，同一组一致性 fixture 钉住。

```cpp
// C++ 宿主（st::ui::dsl）——struct 风格 ≈ ArkTS @Component
struct CounterPage : dsl::Component {
  dsl::State<int> count{0};                     // ≈ @State count = 0
  void build(dsl::Composer& c) override {       // ≈ build()
    column(c, {.gap = 12.0f, .padding = 24.0f}, [&] {
      text(c, [&] { return std::format("点击了 {} 次", count.value()); }, {.key = "count"});
      button(c, "+1", [this] { count.set(count.value() + 1); }, {.key = "inc"});
    });
  }
};
// dsl::mount(app.root(), std::make_shared<CounterPage>())；主循环帧首 host->tick()
```

```js
// JS 宿主（ui::DeclarativeHost + declarative.js）——两种风格，同一 VNode
compose('CounterJs', () => {
  const count = useState(0);                    // ≈ remember { mutableStateOf(0) }
  return column({gap: 12, padding: 24}, [
    text(() => '点击了 ' + count.value + ' 次'),  // 闭包 = 状态读取点
    button('+1', () => { count.value = count.value + 1; }),
  ]);
});

// ArkTS 风格（大写组件 + 链式修饰，≈ ArkUI `.width().onClick()`）
compose('TodoPage', () => Column([
  Text('待办清单'),
  Row([Input(draft.value).onInput(setDraft), Button('添加').onClick(add)]).gap(8),
  ForEach(items, (it) => it.id, (it) => Text(it.text)),   // key 对齐复用
]).gap(10).padding(20));
```

**C++ 宿主机制**：
- **依赖收集**：`State::value()` 读时登记当前 Composer（thread-local）；`set` 写时仅失效
  **订阅过它**的 Composer。事件回调在重组之外 → 全局活跃 Composer 注册表通知。
- **状态系统高层原语**：`memo<T>(c, fn, deps)`（依赖指纹未变则复用上次结果；命中缓存
  **也仍然登记依赖**——否则依赖下次变化无人订阅、界面静默停在旧值）、
  `effect(c, fn, deps)`（依赖变化时执行、可返回清理；在**重组末尾**跑，
  见 `docs/declarative.md` §4.0.1）、`ref<T>(c, init)`（跨重组稳定、**不响应式**：
  改它不触发重组）、`persisted<T>(c, key, init)`（**按名字**取槽：会话级持久，
  条件剪掉再声明能拿回旧值）。`Deps{{&a, &b}}` 的指纹是 `(指针, 写版本)`。
- **`BoxProps` 的排版三件套**：`color`（语义 `Tone`，跟着主题走）/ `hex_color`（字面色值，
  对标设计稿；两者同给时字面优先）/ `size` / `weight`——**唯一一组会盖过主题 token** 的字段
  （缺省不干预主题）。落地是「记成显式覆盖」（`Element::set_text_*` + `apply_text_overrides`），
  因为颜色/字号/字重平时由 `apply_theme` **每帧**从主题重算——不记就是
  “设了颜色首帧对、下一帧被主题盖回去”。`apply_text_overrides` 放在覆写末尾统一回放：
  要盖过主题的是**任何会画文字的元素**，逐个组件重抄判定必漏。
  > 视觉树 `visual` 协议同步上报 `text_color`/`font_size`/`font_weight`：文本颜色
  > **语义树里没有、像素里难断言**——不给读数口，“标红生效了吗”就只能靠截图逐像素猜。
- **组件包装的边界补齐（安全/语义相关）**：`dsl::input(..., password)`——`Input::set_password`
  一直存在但声明式主路径没暴露，键/令牌级能力不该只对“愿意写逃生船”的调用方开放；
  `TextArea::set_read_only`——**只读 ≠ 禁用**：`set_enabled(false)` 会让它变灰且不可交互，
  而 JSON 格式化输出这类只读展示恰恰需要能滚动看；只读下编辑禁入但光标/滚动/焦点照常。
- **`dsl::markdown(c, source_fn, props)`**：把 `MarkdownView` 的配置收敛到一处
  （三页 LLM 结果各自写 `custom<MarkdownView>` + 一串配置是 ~15 行/页的样板）。
  `source` 是惰性闭包（与 `text` 同口径）：重组时重新求值，流式回答因此逐帧更新。
- **`FileDialog::set_pending_path(path)` / `select_entry(i)`**（属性面 `pending_path`、
  动作 `select`）：给 headless/自动化一条程序化选路入口——组件选路全靠鼠标点列表 +
  在文件名行打字，无头下智能体根本“选不了文件”。语义：目录→进入；文件→进入其所在目录 +
  回填文件名 + 选中列表项；**不存在→返回 false 且不改任何状态**（不静默去别处）。
  `Mode::Directory` 下指向目录 → 进入并可确认（选目录模式的原生选路）；指向文件
  → 如实 false（该模式下文件名不参与语义，回填等于埋伪路径）。
- **`FileDialog::set_pending_paths(paths)`**（属性面 `pending_paths`，`|` 分隔；
  前置 `multi_select=true` 且 `Mode::Open`）：多选的程序化选路——清单全部存在、
  全为文件、同一目录 → 进入该目录 + 集合就位（读回 `selected_paths`，`|` 连接），
  确认经 `on_confirm_multiple` 整份交付（顺序保留）；任一不满足 → false 且零状态改动
  （不静默截断）。配套：`multi_select` 属性开关（非 Open 模式如实拒绝）、
  Ctrl+Click 进/出集合（用户侧链路写同一份状态）、换目录/换模式自动清集合。
  **两条确认通道的分工是「集合是否非空」而不是「开关是否开着」**：集合非空才走
  `on_confirm_multiple`，集合空一律回落到 `on_confirm` 的单路径语义——所以多选常开的
  宿主仍能“点一个文件 / 在文件名行敲名字 + 确认”打开（旧实现按开关分流，导致该类宿主
  的打开链路静默失效）。单文件意图（单击文件行 / `pending_path` / 双击）会清空集合，
  保证「点哪个就开哪个」。

- **单根语义**：build 的首个顶层声明直接落在 `UiRoot::content()` 槽位（不预建容器层）。
- **位置对齐复用 + key 复用**：每个父元素一个子游标，重跑 build 时按位置+类型对齐——同位同型只
  更新（经 `ui::apply_properties`），异型替换，声明变少裁残。条件分支因此天然工作。
  **keyed 项（`for_each` / `.key` 显式传入）的复用依据是 key 而不是位置**：命中 key 就把该元素
  挪到当前游标位（`elements_moved` 计数可观测），未命中才新建——同一 key 的项在增删/重排后
  仍是同一个元素（id `Type@key` 稳定、事件/元素级状态不丢）。
- **`for_each` 的 key 复用契约**：`for_each(c, items, key_fn, item_fn)` 先交**整份 key 集合**给
  重组器（`begin_keyed_region`），再逐项声明（`begin_keyed_item`）——新项顶到游标位时，
  那个位置上的兄弟可能只是「还没轮到」（它的 key 在本区段里，待会儿会被复用），
  **分不清这一点就会把它当残留销毁**（实测：头插一项后其余项全部重建、id 漂移）。
  契约：`item_fn` 为每个 item 恰好声明一个顶层元素；`key_fn` 的返回值一帧内不要重复。
  需要 item 级细粒度失效时改用 `sub_component`（`for_each` 不为每项建独立作用域）。
  - **`item_fn` 可收 `(const T&, std::size_t index)`**：数据按签名分派，两种写法都编译得过。
    索引是列表项回调（勾选/删除/上下移）唯一能确定“就是这一条”的凭据——
    没有它时只能拿业务 key 回原文查，而 key 用**显示文案**时（两条“写周报”）回查永远
    命中第一条：界面上表现为「点第二条的勾选框，第一条被勾上」。
  - **key 必须唯一；重复的 key 会被旁路**（该 item 退回按位置对齐），重名清单记进
    `ReconcileStats::key_collisions`。不旁路的话第二项会把第一项的**元素偷走**
    （挪到自己的游标位），两项落到同一个元素上——列表直接少一行，而文案与行数在画面上
    “看起来都对”（少的那行正是被偷的）。旁路而不报错：重复 key 是常见业务数据，
    不该让界面直接不渲染。
  - **对齐复杂度是 O(N)**：key 查找从**当前游标**起扫（不是从位置 0）——
    游标之前的位置已经对齐完了，要复用的元素不可能待在游标之前。
    从 0 扫是 O(N²)：实测 5000 项改一条数据 **43.6 ms → 1.36 ms**
    （对照：同一列表去掉 key 只要 0.67 ms）。
    `ReconcileStats::alignment_probes` 把这个复杂度变成**确定性可断言的计数**
    （时间会随机器负载抖动，不足以当回归判据）。
- **护栏**：build 抛异常 → 冻结该作用域（保留上一帧 UI）+ `stats.error` 上报；
  **作用域嵌套深度** 超 `Guardrails::max_depth`（默认 64）→ **拒绝声明** + 写 `stats.error`
  （递归 build 在此被截住，不是靠栈撞上限——见 `tests/ui_dsl_test.cpp` 的谬误注入用例）；
  **单帧预算**（默认 4ms）按作用域计：超了就停手，剩下的**留在树上顺延下一帧**
  （各自仍带脏标记，`dirty()` 为真 → 下一帧补跑，不是丢弃）+ `budget_exceeded` 标记。
- **全局快捷键**：`Composer::register_shortcut(key, mods, handler)` 转调 `UiRoot`
  （先于焦点链派发，文本组件吞键也拦得住）——声明式组件不必碰 root。
- **多作用域细粒度重组（作用域树）**：`sub_component(c, child, key)` 给子组件**独立作用域**
  ——子组件订阅的状态变化**只重跑它自己**，父不重跑（实测：改子状态 → `scopes_rerun=1`
  且父组件 `build()` 未被调用）。**可任意嵌套**（页 → 面板 → 叶），每层独立失效；
  父跑后子树标脏（对齐）而条件分支去掉的作用域被剪枝。机制：依赖登记到当前 scope
  （根 → `subscribed_states`，子 → 自己的 `deps`）；重跑时恢复宿主位置并**重置子树游标**
  （否则旧元素残留），遍历自顶向下但**根不脏也继续下钻**（子可独立脏）。
- **异步资源 `resource<T>(c, fetcher, input)`**：≈ JS 侧 `useResource` —— 输入变化
  才重发（指纹比对）、**取消牌**（`AsyncCancel`，可收第二个参数的 fetcher 能在耗时点提前退出）、
  代次计数（旧结果丢弃）、fetcher 在**线程池**（固定 N 个线程，1~8 按核数）跑、
  结果经 `pump_async()` 回主线程写状态（跨线程写 State 会与遍历中的树竞争，硬约束）；
  `DeclarativeHost::tick()` 内部先 `pump_async`，异步结果同帧可见。
  撤销语义：输入变化翻旧代的牌；Composer 析构翻全部的牌并丢弃未开始任务（不死等）。
- **构造期属性组件包装**：`dsl::select` / `dsl::table` / `dsl::tree` —— 选项/列/节点
  数据驱动（内部走 `set_options` / `set_columns+add_row` / `sync_nodes` 等构造期接口）。
- **协议在线建删元素**：控制通道 `ui.create`（工厂 + props + parent/index/key）与
  `ui.remove` ——建出的元素是**真值树的一员**（`get/set/invoke` 照常可用），
  与声明式层共用同一个 `dsl::make_element` 注册表（避免两处类型名单分裂）。

**C++ 宿主的关键原语：`custom<T>` 逃生舱**

49 个内置组件各有**构造参数与一等接口**（`Tabs::sync_tabs`、`CodeEditor::on_change`、
`MenuBar::on_action`…）——为每个都写专用包装是无穷尽的追尾（新组件就要新包装），
而属性面只覆盖可序列化值。`custom<T>` 给出**一个**通用入口：

```cpp
auto& ed = custom<CodeEditor>(c, [](CodeEditor& e) {   // 声明式创建
  e.set_property("language", "cpp");                    // 属性面（协议可见）
  e.on_change = [&] { ... };                            // 一等接口（属性面表达不了的）
});
```

这是「声明式描述结构与生命周期 + 必要处下探强类型」的诚实分工：不做属性面穷举，
也不阻断真组件能力。类型名经 `type_name<T>` 特化表给出（源文件里一行一个，
不用 `T{}.type()`——组件构造函数参数各异，`T{}` 不成立）；工厂已覆盖全部内置类型。

**示例级组件怎么接进来：`dsl::register_element_type<T>`**（2026-10-09）

上面那张特化表只覆盖**框架自己**的组件——而 `custom<T>` 的全部实现建立在“能从名字
造出元素”上，于是**示例级的自绘组件**（镂月的 `CanvasView`、裁云的时间轴）无法用
`custom<T>`：它们不该为了能被声明式创建而挤进框架的组件清单（那会让公开组件面被
具体示例的需求撑大，单测 `dsl_registry_*` 也守着那张表的唯一性）。

新增的入口是**对称两半**：`register_element_type<T>("名字")` 登记工厂 + 类型名；
`element_type_name<T>()`（`custom<T>` 改调它）查名。两者走 **token 表**
（`element_type_token<T>` = inline 函数内 static 的地址）而**不是** `typeid`：
动态库边界下 type_info 可能不唯一，那会让“注册了却查不到”以最难查的形式出现；
地址折叠不受此影响。内置类型也在启动期登进同一张表——于是只有**一条**查表路径。

落地时连踩三个坑（均已在代码注释里留档）：① 给主模板写定义 → 与内置特化冲突
（`duplicate symbol type_name<Button>`）；② 改成“运行时先查外部表、没有则回退
`type_name<T>()`” → 两支都会被 ODR-use，而外部类型只有声明 → **链接期**未定义符号；
③ 最终解：把选择从“运行时”提到“登记时”，`type_name<T>` 因此只在 `dsl.cpp` 内部使用。

契约：`type` 不得与内置名重名（重名时**注册即返回 false**，不静默）；在**启动期**
注册（建界面之前）；不提供注销（声明式元素跨帧存活，中途抽走工厂会留悬垂指针）。

**浮层生命周期（`overlay` / `menu_panel_overlay`）**

浮层挂在 root 而不是声明树当前位置，「这一帧还要不要」推不出来。解法是**按 key 认领**：
重组开头把所有声明式 overlay 标为未认领，build 里重新声明的 key 被认领（复用同一元素，
帧间状态保持），**末尾仍未认领的被移除**——「关掉」的表达就是「不声明」：

```cpp
if (palette_open_.value()) {          // 条件声明
  overlay(c, "palette", {...}, [&] { /* 面板内容 */ });
}
// 下一帧 palette_open_=false → 不声明 → 框架 sweep 回收（无需手写移除）
```

菜单栏同理：`menu_bar(...)` 声明 + `on_open_menu` 写状态，面板由 `menu_panel_overlay`
按状态声明（面板内容首次认领时构造，同 key 复用）。

右键菜单同一形态：`context_menu(c, anchor, items)` 从注册表造出 `ContextMenu`
（锚点与条目是构造后写入的一等接口，与 `ContextMenu::make` 同一套两段式），
调用方在返回引用上接 `on_close`——Esc / 点面板外 / 激活条目都经它发摘除信号，
 回调里写状态、下一帧不声明即 sweep（与 overlay 生命周期同一套表达）。
 补齐：`dsl_context_menu_reconcile_follows_state` 钉「状态驱动重组」面——写
 anchor 状态 → 同 key 复用（`derived_id` 不变）、锚点跟随、条目经每帧重设仍在
（`set_items` 内容没变就早退）。
 回归：`tests/ui_dsl_test.cpp` 的
 `dsl_context_menu_creates_from_registry_and_writes_anchor_items` 与
 `dsl_context_menu_reconcile_follows_state`。

**浮层宿主的命中语义（`OverlayHost`）**

浮层内容挂在铺满视口的宿主上，而宿主若按 `bounds` 命中就会**吃掉整屏输入**
（下层元素全点不动）。因此宿主按浮层性质选两种形态：

- **穿透**（缺省）：`hit_test` 只认子元素——**非模态浮层**（查找条）用，
  面板开着时用户仍要能点编辑器、能选中文字。
- **屏障**：`hit_test` 认整个视口，面板外的点击触发关闭回调且**不传给下层**——
  **瞬态浮层**（下拉菜单）用：点外就相当于“我要它消失”，且不应顺手把背后那个按钮点了。

`overlay_slot` 归 `OverlayHost`（`dsl.cpp`）；`menu_panel_overlay` 切屏障并接关闭回调。

**屏障只拦“点”，不拦“移动”**（2026-10-07 实测修正）

同一块矩形吃掉点击是对的，但**不该连指针移动也吃掉**——宿主（菜单栏、工具栏）
靠移动做悬停反馈。原先屏障把 `MouseMove` 也吞了（注释写的理由是“避免 hover 闪烁”），
后果是**面板开着时菜单栏收不到 hover**：`menubar.hovered` 恒为 `false`，
“移到另一个标题就切换菜单”形同不存在。

修法是**命中分型**：`Element::hit_test`（点）与 `Element::hit_test_pointer_move`（移动）
两个入口，`UiRoot` 对 `MouseMove` 走后者；屏障只覆写前者为整块命中，
后者返回 `hit_test_children`。判据是“写吞输入的兜底分支前，先问这类输入下游有没有消费者”。

**菜单栏只有一个下拉面板**（key 固定为 `menu-panel`）

`menu_panel_overlay` 曾按 `menu-panel-<menu_id>` 给每个菜单一个 overlay 槽，
于是“切换菜单”被建模成“卸旧 overlay + 装新 overlay”，而 overlay 是**声明式重建**——
旧 key 不再声明 ⇒ 下一帧 sweep 摘掉，中间有一帧什么都没有。
现改为固定 key、同槽复用：切换只**更新绑定**（条目 + 回调 + 锚点，收在
`MenuBar::bind_panel` 里同进同出——漏任何一样都是一个缺陷）。

**锚点必须惰性求值**（`MenuPanel::set_anchor_source`）

声明式重建发生在**测量之前**，那时 `MenuBar::title_widths_` 还是空的，
直接取 `title_rect(index)` 得到 `x=栏左, width=0` ⇒ **面板永远停在最左边**。
因此锚点存的是“求值回调”，在 `arrange`（本轮布局已完成后）才求值。

**浮层键盘派发（`UiRoot::dispatch_key_into`）**

模态分支对 overlay 不能只调一次宿主的 `on_event`：宿主自己不认键（它只是坐标系），
真正认 Esc/↑↓ 的 `MenuPanel`/`CommandPalette` 在**子树里**。因此按深度优先下钻，
找到第一个能处理的节点为止——“Esc 关面板”“面板内方向键导航”都靠这一步。

下钻顺序为 **容器自身 → 焦点所在的子元素链 → 其余子元素（后声明者优先）**：

- **容器自身优先**：方向键/Enter/Esc 在浮层里是容器级语义（面板 ↑↓ 移高亮），
  而焦点子元素（过滤输入框）会先把方向键当“光标移动”吞掉；
- **焦点链排在其余子元素之前**（而不是“逆序问所有子元素”）：否则“谁最后声明谁抢键”——
  浮层形如 `[文本][输入框][跳转][×]` 时，尾部的 `Button` 会把本该属于输入框的 Enter
  吃掉（`Button` 对 Enter 是 `activate()`）。实测症状：在“转到行”输入框里按回车，
  结果是浮层被关闭、`on_submit` 根本没跑；查找条（尾部也有「×」）同理。

回归：`tests/ui_overlay_key_test.cpp` 两条（回退焦点链即变红）。

**元素宿主契约（`Element::adopt_host`）**

`host_`（`HostFocus`，供“要宿主给我焦点”的组件用）不能只在 `UiRoot::set_content/add_overlay`
递归写一次：声明式每帧新建元素是直接 `add_child`，那些新元素的 `host_` 会永远是空——
`CommandPalette::grab_focus()` 只能走兜底路径（面板打开了、键盘焦点还在编辑器里）。
继承点因此收敛到 `Element::add_child/insert_child`，新元素随挂入自动继承父元素的宿主。

**声明式只占一处树位，但可以占多处**

`mount_into(host_element, component)` 把声明式树挂到**既有元素的子位**。
于是“同一个页面”可以同时描述两处不相邻的树位：gbcode 的菜单栏长在
**外壳（`WindowFrame` 自持的 `TitleBar`）**的 `leading` 槽里，而编辑器主体在内容槽——
标题栏与菜单栏合并成一行就是这么做的（见 `docs/BACKLOG.md`）。

代价是**多棵树各自需要被推进**。这件事不靠调用方记得：`DeclarativeHost` 构造时
**自登记**到 `UiRoot`（`register_declarative_host`，存回调而不是指针——`ui_root`
不反向依赖 `dsl`），主循环只调一次 `root.tick_declarative_hosts()` 就把全体推起来，
并返回“本轮真重组了几棵”供帧节拍判断。漏推第二棵的旧症状是
“点击命中、状态也变了、但面板不出现”（看上去像组件坏了）。

登记回调内**先 `pump_async()` 再判脏**（顺序不能反）：异步结果到达时状态还没写
（作用域不脏），先判脏的话异步结果永远落不了地（gallery 实测：“任务永远停在计算中”）。
这个顺序现在由框架内建，调用方不必再写一遍。

**单根契约**：根层只允许**一个**顶层声明。第二个顶层元素会 `set_content()` 顶掉并
**析构**第一个——任何保存了第一个元素指针的地方（组件字段/测试/`custom<T>` 返回值）
当场悬垂，症状是下一次访问跳到地址 0 的段错误，而现场只有调用方那一行。
因此“本帧是否已落过根元素”被显式检查：已落过再落 = 契约错误，写
`ReconcileStats::error` 与 stderr 诊断，不再静默替换。（“替换根”本身仍是合法能力：
换页时根元素类型变了就要重建——两者靠上述标志区分。）

实测：一个 2063 行的命令式 IDE 界面（`apps/gbcode`）用声明式重写后，**连同它原本的
声明式分身（当时叫 `gbcode-dsl`，695 行，已在整合中删除）一起合并成 1605 行**（−40%）
——差的不是控件数而是**同步代码**：声明式里所有「改完要点哪里」的手工同步都不存在了
（写状态 → 框架 diff）。

**声明式可以是局部**：`dsl::mount()` 是单根语义（替掉 `UiRoot::content()`），
而 `dsl::mount_into(host, component)` 把声明式树挂到**既有元素的子位**——
宿主界面（如 gallery）里的一页用声明式描述、其余部分仍手搭。两者边界清楚：
`build()` 只管自己那块，锚点之外的树与它无关。

**JS 宿主机制**：
- VDOM/重组器纯 JS（`src/ui/dsl/declarative.js`，编译期嵌入，与 `script_api.js` 同机制）；
- 树操作走**窄桥**（`__d_create/__d_set_root/__d_mount/__d_unmount/__d_move/__d_slot_root/__d_clear_slot`）；
  **桥名纪律**：宿主桥与本运行时入口（`__d_reconcile/__d_stats/__d_dispose*/__d_run_effects`）
  处于同一全局命名空间——本文件的同名赋值会**盖掉宿主桥**，调用点随即指向本层（最容易的表现
  是递归）。实测踩过：整棵卸载曾取名 `__d_unmount`，于是 `unmountVNode` 里那行
  `__d_unmount(node.el)` 变成对「整棵卸载」的递归调用（条件分支收不回、换页叠树）。
  新增本层全局名前先确认宿主桥里没有它；
- 属性在重组末尾经 `__d_apply_batch` **一次跨界批量落地**（走 `ui::apply_properties`）；
  重绘粒度与脚本/协议路径一致——批量落地后**不整帧标脏**（逐元素路径自带精确标脏，
  结构变更由重排的几何签名兑底决定是否整帧；回归 `declarative_reconcile_takes_partial_damage_path`）；
- **事件绑定按元素身份持有**（`eventHolders[id] = {node, kinds, bindings}`，宿主处理器只把事件
  转给「当前这一帧」的 VNode）：绑定只在**该元素首次出现回调时**登记、卸载时反注册——
  复用帧**零事件成本**，而「回调是最新一帧的」由指针更新保证。为何不能按「回调变了就重绑」
  实现：回调闭包每帧重建（`() => { n.value++ }` 是 build 里的新函数对象），那等价于
  **每帧把全树事件注销重绑**（实测：三帧的绑定 id 是 b1..b3 → b4..b6 → b7..b9）；
  观察者在元素处理后收到事件 → 勾选/开关类回调读回 `checked` 即终态；
- **片段摊平**：`forEach()` 返回子节点列表，**数组与 `__fragment` 都摊平**到父级
  （`column({}, [text('头'), forEach(...)])` 是 compose 风格最常见的写法；只认 `__fragment`
  的话这个数组会被当成一个 VNode（type 是 undefined），创建环节报一行错就整段消失——
  **静默失效**：界面少一块而不崩）；
- **场景卸载**：`compose()` 再挂载一页时**先卸上一层**（旧元素树 + hook 槽 + 事件登记），
  避免「新页叠在旧页下面」「hook 槽从旧页第 N+1 个往后取」；`DeclarativeHost::unmount_declarative()`
  供调用方主动整棵卸载（析构只释放桥与引擎，**不会回 JS 跑 effect 清理**）；
- 帧驱动：`DeclarativeHost::tick()` → 泵 Promise 微任务 → JS `__d_reconcile()`（dirty 才重跑）；
- **两种声明风格**：compose（小写函数 + props）与 ArkTS（大写组件 + 链式修饰，
  `Text('hi').padding(8).onClick(fn)`）产出同一 VNode，可混用——**不做块级 `struct` 语法**
  （`struct X { @State n; build(){} }` 在本运行时不是合法表达式，要支持就得写真解析器；
  正则级切块在嵌套/字符串里会误判并静默产出垃圾代码。链式修饰用合法 JS 表达同一心智模型）；
- **ForEach / key 对齐**：有 `key` 的节点按 key 匹配复用（身份/事件绑定保持，
  语义同 `List::sync_items`）——插入/删除/重排后"那一项"还是同一元素；顺序变化经
  `__d_move` 修正；无 key 退回位置对齐；
- **异步**：`useResource(fetcher, input)` 返回 `{status: pending|ok|error, value?, error?}` 的
  State（代次计数：输入变化丢旧结果）；靠引擎的 `pump_jobs()` 驱动 Promise 微任务，
  `tick()` 内泵两轮（防"请求→重组→再请求"拖成无限帧）。
- **状态系统高层原语**：`useMemo(fn, deps)`（依赖按值 JSON 比较；不可序列化的依赖
  一律视为变了——保守重算）、`useEffect(fn, deps)`（返回清理函数；在重组末尾跑，
  并带 ≤4 轮**收敛循环**——否则调一次 tick 只能推半拍）、`useRef(init)`（返回
  `{current}`，改它不触发重组）、`usePersisted(key, init)`（写穿透宿主状态仓——
  协议 `script.state` 可读回）；四者与 `useResource` **共用同一个调用点游标**。

**共用约定（不变式 2/4 的落点）**：
- **布局属性回归属性面**：`gap/padding/margin/width/height/grow/radius/direction` 进
  `ui::apply_properties`（与协议 `set`/脚本 `set` 同一份实现）——声明式不另立旁路；
- **id/key 集成**：VNode 的 key → `Element::set_key`，自动 id 规则照旧——声明式产出的树在
  `tree/find/get/set/invoke` 层面与手搭的不可区分；
- **双宿主一致性 fixture**：`tests/ui_declarative_parity_test.cpp` 同场景两侧各建一遍，
  结构签名（type + 语义文本递归）**必须逐字节相等**（含状态推进与条件裁剪后的形态）；
- **元素工厂 `dsl::make_element`**：类型名 → 构造（27 个内置类型），JS 窄桥就复用它。

示例：**`apps/gbcode`（整个 IDE 就是声明式：五层布局 + 多标签编辑 + 真实文件工作区
+ 查找替换 + 菜单栏下拉 + 命令面板 + 全局快捷键 + 终端 + 主题；端到端 `tools/gbcode_e2e.py` 九项）
+ `apps/gallery` 的「**声明式**」页（`dsl::mount_into` 子树挂载：状态驱动表单 + key 对齐列表
+ 异步 `resource` + 条件内容）**——两者共同覆盖「整页声明式」与「页内一块声明式」两种形态。

> 曾经的四个声明式小示例（`counter` / `counter-js` / `todo-js` / `gbcode-dsl`）已在示例整合中
> 删除：语义已被 `tests/ui_dsl_test.cpp`（C++ 十六用例）+ `tests/ui_declarative_host_test.cpp`
> （JS 十一用例）+ `tests/ui_declarative_parity_test.cpp`（双宿主一致性）完整钉住，
> 界面演示由上面两个示例承载——示例不再重复单测已覆盖的验证。

测试：`tests/ui_dsl_test.cpp`（C++ **二十九**用例：含 overlay 生命周期 / 异步 resource 与取消 /
嵌套作用域树 / 构造期属性组件 / 多作用域细粒度 / 子树挂载 / 载体内部件不被裁剪 /
**memo·effect·ref·persisted 四个原语**（含「memo 命中缓存仍保持订阅」的反向验收）/ `for_each` key 复用 /
递归 build 深度拦截与预算顺延的谬误注入 / context_menu 状态驱动重组），
`tests/ui_declarative_host_test.cpp`（JS **二十**用例，含 `useMemo`/`useEffect`/`useRef`/
`usePersisted`、「五个 hook 混用不串槽」、片段摊平、事件绑定跨帧不重绑与卸载反注册、
换页不叠树与卸载跑 effect 清理）、
`tests/ui_declarative_parity_test.cpp`（双宿主一致性**四**用例：静态结构 / 状态推进 /
列表与条件裁剪 / key 身份跨插入保持）、
`tests/control_protocol_test.cpp`（协议 `ui.create`/`ui.remove` 用例）。

#### 4.5.2.0 日期与时间选择器（`calendar` / `CalendarPanel` / `DatePicker` / `TimePicker` / `DateTimeField`）

五个单元分三层，**每层只做一件事**——这样每一层都能在没有 UI 的情况下单独测：

| 层 | 单元 | 职责 | 不含 |
|---|---|---|---|
| 纯算法 | `st/ui/graphics/calendar.hpp` | 日期算术（`add_months` / `clamp_day` / `weekday_of` / `fill_month_grid`）、文本编解码 | 任何绘制、任何 `Element` |
| 面板 | `CalendarPanel` / `TimePickerPanel` | 一个月网格 / 两列候选；`on_change` 回传选中的值 | 不知道"输入框长什么样"、不读系统时钟 |
| 控件 | `DatePicker` / `TimePicker` / `DateTimeField` | 输入框 + 弹层入口 + 文本↔值双向同步 + 属性面 | 不知道宿主怎么用 |

##### 六条硬约束（每条都对着一个真踩到的失败方式）

1. **分钟级，不要秒**。时间选择器是"提醒/到期"用的，秒只会让候选列变长 60 倍。
   文本解析接受 `HH:MM:SS` 但**丢弃秒**（用户粘贴带秒的时间不该报错）。

2. **手输任意分钟必须被接受**，`set_minute_step(5)` 只约束**候选列**，不做值吸附。
   写成"提交时吸附到步进"会让"我要 14:07 提醒"变成不可能——而通知类场景恰恰常要具体到分。

3. **非法输入如实拒绝并保留原值**（`invalid` 属性面置 true），不静默兜底。
   静默兜底是这类控件最糟的失败方式：用户以为设上了，实际是另一个日期，中间没有任何提示。
   `2026-02-30`、`2026-13-01`、`24:00`、`09:60` 全部走这条。

4. **`min`/`max` 对手输同样生效**（不能"输入绕过范围"）。边界包含。

5. **`DateTimeField` 的空态是一等状态**：`std::optional<DateTimeValue>`，
   不是 1970/00:00 这类哨兵。空态下两个子控件的文本**真的是空串**，
   灰字提示走 `Input::set_placeholder`（`年-月-日` / `时:分`，与有值格式**同宽**，
   避免点进去时文字宽度突变），属性面 `value` 为空串、`has_value` 为 false。

   **提示必须走占位符、不能进 `set_text`**：写进文本后它就是「内容」——
   能全选、能复制、能被 `value()` 读出来，于是“没有值”与“值是这几个字”在数据面
   无法区分。回归：`date_time_field_empty_hint_is_placeholder_not_text`。

6. **组件不读系统时钟**，"今天"由宿主 `set_today` 注入。理由：读了就不可测
   （"今天"每天变、断言无法固定），且无头/CI 的时区差异会把高亮落到别处。

##### 「空态点开日历停在 1970」——一个默认值引发的两个独立缺陷

`Date{}` 的零值是 `1970-01-01`，而它是**合法日期**。这带来两个互相独立的问题：

- **`DatePicker::open()` 拿 `value_` 定初始视野** → 空态下用户看到 56 年前的 1 月，
  要逐月翻到今天。修法：`has_explicit_value_` 位（零值不能当哨兵，
  否则"选了 1970-01-01"与"没选"永久混为一谈），空态时按 `today_` 定视野。
- **应用没注入 `set_today`** → 即使组件修好了也无从知道今天是几号。dev-tools 补了
  `today_date()`（本地时区，与它的 `parse_datetime` 同口径）。

**为何"今天≠已选中"能自动成立**：`CalendarPanel` 只有 `value` 属于当前视野月份才画高亮，
而空态下 `value` 仍是零值、视野在 today 的月份，两者不同月 → 不画选中。不需要额外机制。

##### 一处被删掉的冗余（它让回归测试失去判别力）

修这个缺陷时同时留了两条路径：`initial` 按 today 选 + 再补一句 `show_month(today)`。
结果**逐条回退都不变红**——回退任一条，另一条把它补上。删掉冗余的 `show_month` 后
回退立刻变红。判据：**能用一条路径表达的就不要两条**；两道并存时必须各配一条
"只它生效"的用例，否则等于没有护栏。

##### 回归

`tests/calendar_test.cpp`（9 条：日期算术、月份网格、编解码往返）、
`tests/calendar_panel_test.cpp`（9 条：网格、翻月、范围、命中几何）、
`tests/date_time_picker_test.cpp`（13 条：文本↔值双向、非法拒绝、范围、步进与手输的关系、
空态语义、子件驱动父值、属性面两种形态、**空态开在今天**、`has_explicit_value`）。

前两组是纯逻辑/几何，不需要宿主；第三组里"开在今天"那两条**必须走真实 `open()`**
（挂 `UiRoot`、从叠加层里取 `CalendarPanel`）——先前写成"只验 `CalendarPanel` 自身机制"
的三条，回退修复后依然全绿，那类假绿测试比没有更糟。

#### 4.5.2.1 慢内容异步排版（`ui::SlowContent`，2026-10-19 性能轮）

> 病因：打开 447KB 的 `shuangtian/DESIGN.md` 预览，整窗交互变卡（用户报告）。
> 量化：`rebuild_rows` 同步重排实测 ~160ms（主线程），期间菜单/标签/滚动全部冻结。

**三层修复**（每层独立可验证）：

① **排版提速**（`markdown_view.cpp`）：`flat_prefix` 改懒算（首次选择/命中才逐码点量宽，
重排省 27%）；`tokenize` 零拷贝（`string_view` 区间代替逐词 `std::string`）；表格
`word_floor` 只在真的要压缩列时才算；折行词宽复用（`append_piece` 不再重量）。
实测：DESIGN.md 热态重排 97→51ms，首帧 paint 60→16ms，滚动帧 10.7→7ms。

② **框架层 `ui::SlowContent`**（`slow_content.hpp/.cpp`）：通用慢内容壳，不只服务
Markdown。排版投 `Tasks::run_async` 后台线程，期间画骨架占位（估算高度不阻塞布局），
结果经 `future` 交回、帧循环里非阻塞探测采纳；**世代号**丢弃过期结果（输入再变时）。
降级三档：小文档（<32KB）同步 / `Tasks` 缺席同步 / 流式追加退同步。
实测：同步 156.8ms 的排版移出后，主线程最差单帧 **0.40ms**；gbcode 打开 DESIGN.md
预览的命令往返 **1.3ms**，排版完成 3509 行、滚动正常。

③ **冻结与源同步**（两个实测踩坑）：
- `freeze_offscreen(true)`：壳持有排版权期间，组件的 `measure`/`arrange` 不再触发
  同步重排——否则一次宽度扰动（measure 兑底宽 640 ≠ arrange 真宽）就把后台成果冲掉
  或白付几十毫秒；
- `adopt_layout` 同时把源同步进 `stream_`/`blocks_`：不同步的话，后续任何一次
  组件自身重排都会用**空源**把行模型冲成「空文档 1 行」（表面看是采纳失败，
  实则是采纳后被打扫——打印 `this` 指针与 `rows` 才定位到）。

**线程安全依据**：`TextRenderer::measure_width`/`shape_cached` 缓存带锁；
`FontData` 解析结果不可变，可变缓存（outlines/hints）各自带 mutex；kern 表 load 期构建。
并发压测 `tools/font_thread_safety_probe.cpp`：3 线程 measure + 主线程 draw，零畸变。

验证：`tests/ui_slow_content_test.cpp`（四用例：同步等价 / 异步不阻塞且逐项相等 /
世代丢弃 / 懒 flat_prefix）；`tools/md_async_bench.cpp`（量化量尺）；
`tools/gbcode_md_async_e2e.py`（端到端五断言）；
gallery 对账：`SlowContent` 为包装组件入豁免清单（`kGalleryExempt`）。

##### 第二轮：用户报「还是会卡」后的实测复查（同日）

第一轮只把**排版**搬走，复查发现主线程前仍有三处使它白费的口子
（下面每条都有量化证据，不再靠“应该快了”下结论）：

① **采纳后解冻导致主线程又排一次全文**（最大的一笔，**548ms**）。
`adopt_layout` 里曾置 `offscreen_frozen_ = false`（“已拿到结果，之后可自己排”），
而下一帧 `measure` 用**兑底宽 640** 量、与快照宽（956）不等 ⇒ `set_layout_width`
走进同步 `rebuild_rows`。修法：**冻结持续到壳不管排版为止**，宽度变化改走
`pending_width_` 记账、由壳 `arrange` 比对后重投。

② **后台排版会刷爆主线程的文本宽度 LRU**。
后台 worker 与主线程共用同一个 `TextRenderer`（32k 条宽度缓存）：排 447KB 要写
十万级条目，把主线程正在用的全挤掉，主线程下一帧每段文字都要重新整形。
实测（`tools/lock_contention_probe.cpp`）：主线程同工作量慢 **2.2~2.9×**。
修法：新增 `st::app::OffscreenTextPort`（**自己的 TextRenderer + 共享只读字体栈**），
并与 `Application::font_stack()` 配套；隔离有效性由 `tools/port_isolation_probe.cpp`
盯住（灌 2 万条后主端口热态复测 1.58×，PASS）。

③ **交付链路缺一个唤醒**（不改的话“排版完了但永远不显”）。
`pending_` 是**后台线程**置 false 的，而“请求下一帧”写在 `paint_content` 的
pending 分支里——于是最后一帧画完就再没帧，`pump_delivery` 等不到时机。
修法：后台完成时经 `Tasks::post_ui` 向主线程“欠一帧”（无 `Tasks` 时退而标脏+请求动画）。
同类掩坑：`adopt_layout` 里曾同步 `stream_.feed` 全文（又一次完整解析，主线程 40~50ms），
改为**懒解析**（`ensure_semantic_blocks`，只存源；真读 `markdown()`/选中/复制时才算）。

**同轮另修的正确性缺陷**（都不是性能）：
- `refresh_params` 判据从「真值 vs 内存副本」改为「真值 vs **在途输入**」：
  否则首帧拍的字号（14）在主题 apply 后变 15，每次排版结果都会被“变了”打新，
  形成「排完→丢弃→重投」死循环（`layout_pending` 永远 false、`row_count` 永远 0）；
- `rebuild_rows` 的 `width` 不能再记进 `layout_width_`：二者口径不同（一个“待排”一个
  “已排”），混用会让坐标系分裂（rows 按 956 排、`layout_width_` 说 608）。

**实测（gbcode + DESIGN.md，改动前后）**：

| 场景 | 改前 | 改后 |
|---|---|---|
| 切预览那帧（同步分档对照） | 213.7ms 帧 / **193ms layout** | — |
| 切预览那帧（异步） | 548~557ms 帧 / **548ms layout** | 66ms 帧 / 58.8ms layout（一次性） |
| 预览滚动 20 次 | — | 中位 7.6ms、最差 12.9ms（**稳 60fps**） |
| 编辑器打字 20 次 | — | 最差 17.0ms（layout 0.0） |
| 排版期主线程最差单帧（量尺） | 156.8ms | **0.39ms** |

**诚实记录：首帧那 58ms 仍未根治**。已逐个排除（都是实测，非推测）：
`SlowContent` 自身 measure 0.0ms、`MarkdownView::measure` 不慢、终端/Git 面板不在
测量时（隐藏）、`apply_theme` 0.0ms、`TextRenderer`/`OffscreenTextPort` 构造 0.0ms、
树只 298 节点无重建。**同帧再测只要 0.2ms**（差 226×），即它是首次遍历的
**冷内存/缺页或后台抢 CPU** 效应，而非任何一处算法。日常交互（滚动/打字）已达标，
此项留在 backlog（`docs/BACKLOG.md`）继续跟。

#### 4.5.2.2 gbcode 本轮可用性修（2026-10-19，五条用户反馈）

> 五条反馈逐条落地。每条都先定位真根因再改——其中三条的真根因与用户描述的现象
> **不在同一层**（见各条的「以为是/实际是」）。

**① 符号悬停提示：弹出慢 / 内容溢出背景 / 移开不消失**

- *以为是 DPI 导致溢出，实际是测量与绘制用了不同的字体角色*：
  背景框宽度按 `measure_width(text, font_sm)`（默认 **Proportional**）算，
  而文字用 `port.draw(..., FontRole::Monospace)` 画——**等宽比比例宽**，
  于是框永远偏窄、文字溢出。DPI 只是把差值放大。修：两侧统一 `Monospace`，
  并对超宽行**折行**（按 `utf8_next` 取字符边界，不拆码点）。
- *弹出慢*：防抖 400ms → **250ms**（250ms 仍能滤掉"扫过一行"，体感是"停下就出"）。
- *移开不消失*：`on_hover_word` 回调里**词一变就立刻清掉旧卡片**。旧实现只更新时间戳，
  旧卡片的文字要等新响应回来（或移到空白处）才消失——中间那段时间卡片挂在
  **上一个**符号下面。
- *顺带修的真 bug*：`on_hover_response` 的判据是
  `id != hover_request_ && !hover_dropped_`——`hover_dropped_` 每次发请求都置真，
  于是整个判据**退化成永远放行**；而防抖路径根本没把 id 写进 `hover_request_`
  （直接 `(void)` 丢返回值），两条路径的 id 口径从未对齐。现在统一：
  谁发请求谁存 id，响应只认最后一个。

**② 大纲视图：行间隔太大 / 类型要用图标 / 导航结果不该混在里面**

- *行高*：`List` 的 `.height` 应用在**容器**上，而行的尺寸由 `ListItem::style_.height`
  决定——`.height = 22` 是“设了没生效”（实测行高恒 40）。修：`List` 新增
  `apply_row_height_override()`，把容器的显式高度**下放为单行高**
  （语义定死：List 的 height = 行高，不是容器总高；总高由行数累积）。

  **2026-11-16 补完下半截**（当时只做了一半）：“总高由行数累积”这句只是注释，
  `List` 没有覆写 `measure`——基类 `Element::measure` 把同一个 `height` 当**容器总高**，
  于是 164 个符号只排 1 行（`visible_rows=1`、滚动宿主 `content_height=22`、滚动条不出现）。
  修：`List::measure` 按可见行数累加（与 `Tree` 同口径），并给回归
  `tests/ui_list_row_height_test.cpp`（已做**逆向验证**：回退后 440 → 22，差 −418）。
  同时修了两处同根：`ScrollView::content_extent` 不能拿 `child.style().height`
  当内容高（有些组件的显式 height 不是自己的总高）；`sync_items` 的**新建分支**
  漏搬 `icon`（首次数据到达时图标全丢，要等下一次 sync 才补上）。
- *图标*：`src/ui/graphics/icon.cpp` 新增 14 个 `sym-*` 图标（class/struct/interface/function/
  method/constructor/variable/field/constant/enum/module/namespace/array/boolean），
  `ListItem` 新增 `icon()`/`set_icon()`（图标槽固定 20px，含图标与不含图标的行
  文本起点一致），DSL `ListItemData`/`List::Entry` 同步带上 `icon`。
  大纲用 `SymbolKind → 图标` 映射表（`symbol_kind_icon`）。
- *导航结果移出大纲*：新增独立侧栏视图 `SidebarView::Nav`（活动栏第 5 项）。
  大纲回答"这个文件由什么组成"（稳定结构），导航结果回答"刚才那次查找命中了哪里"
  （一次性）——混在一起会让人不敢在大纲里滚动。`nav_results_open_` 随之删除
  （视图可见性已经表达了它）。
- *顺带挖出的两个真 bug（不修则大纲永远是空的）*：
  1. **异步响应不改 `State` 就不重画**：`symbols_` 是普通成员，LSP 响应到了没人重组，
     日志里有 16 个符号、界面却写"没有符号大纲"。改 `State<vector<DocumentSymbol>>`
     （为此给 `Position`/`Range`/`DocumentSymbol` 补了 `operator==`，`State` 用它判变化）。
  2. **没 didOpen 就请求符号 → clangd 回空数组**：首帧 `sync_language_document` 里
     `ensure_started` 刚拉起 server（`started == false`），`sync_document` 直接
     `return`，文档从未打开；等握手完成再请求 `documentSymbol`，协议上只对已同步文档
     有效，clangd 如实回空。修：`refresh_document_symbols` 改成**挂起 + 每帧补试**
     （`pump_outline_fetch`），并在发请求前补一次 `sync_document`（按 path 去重，no-op 安全）。
     对照探针 `tools/lsp_symbols_probe.cpp`：先 didOpen 再请求 → 16 个符号；
     不 didOpen → 0 个。

**③ 删掉活动栏「语言与扩展」「运行」两项**

理由：前者枚举的是**内置**语言服务清单（用户既不能装也不能配——它回答"我们支持什么"，
不是"你要做什么"）；后者只是把 `st build/test/lint` 做成按钮（同批动作在「运行」菜单
与命令面板都有）。两者都是"有占位、没可操作性"的常驻视图。
索引魔数同时收敛成 `SidebarView` 枚举（删视图时大纲索引从 5 变 3，
散落的 `5` 全部改成 `view_index(SidebarView::Outline)`，并用 `static_assert` 把
活动栏按钮顺序与枚举钉在一起）。

**④ 查看菜单支持页面缩放（直接用 DPI 缩放）**

- 「查看」菜单加三项：放大（`Ctrl+=`）/ 缩小（`Ctrl+-`）/ 重置（`Ctrl+0`），
  命令面板与快捷键表（`shortcut_help.hpp`，单源）同步。
- 实现就是 `Application::set_device_scale`——**不另造缩放因子**：霜天全自绘，
  `device_scale` 同时决定缓冲尺寸、文本超采样与逻辑像素的物理大小，它本身就是"页面缩放"；
  另造一个 `ui_zoom` 会得到两条并行缩放链（一条改缓冲、一条改字号），迟早分叉。
- 档位化（0.75/0.9/1.0/1.25/1.5/2.0）而非连续缩放：非整数档在 DPI 下让字形
  亚像素相位每档都不同，观感在"糊/锐"之间来回跳。

**验证**：`st test` 全绿（404 passed；唯一 FAIL 是既有的 `platform_backends`
环境敏感用例）。四项行为实测：活动栏 5 项视图（run/extensions 已消失）、
缩放 1.0→1.25→1.0→1.0、大纲 16 行全部 22px 且大纲内无 `nav-results`、
`sidebar-nav` 可独立打开。

#### 4.5.2.3 gbcode 可用性再修（2026-10-19 第二轮，两条反馈）

**① 资源管理器悬浮不再改变整块背景**

病因：`Tree` 构造时开了 `HoverEffect.background = true`（`Element` 基类的
"悬浮提亮整块"），而 Tree **本来就有行级高亮**（`paint_content` 按 `hover_index_`
画单行底色）。两层叠加的观感是"鼠标一进树、整棵树底色变了"，行高亮反而被淹没。
修：`background = false`，只留 `cursor`（指针形状）——树级管"这区域可点"，
行级才管"指着哪一行"。护栏 `tree_hover_does_not_tint_whole_background`
断言这两个特效位。

**② 状态栏 blame：开关无效 + 内容冗余**

三个独立缺陷叠在一起，逐层拆开才定位到：

- *开关看起来无效（一）*：`blame_on_` 是**普通成员**，点击后不触发重组，
  状态栏按钮的激活态根本不更新。改 `State<bool>`。
- *开关看起来无效（二，真正的病根）*：注释里写着"装不下就不画"——
  代码要求 `ellipsize` 后长度不变才画，而真实代码行的文字通常已接近视口右边，
  `作者 日期` 十几个字根本没位置 ⇒ **一条注解都不画**。这解释了为什么
  既有 e2e（`tools/gbcode_blame_e2e.py`）一直是绿的：它的临时仓库里是
  `int main() {` 这种短行，能装下。
  修：贴行尾装不下时**右对齐到视口右边缘**（不与本行文字重叠即可），
  两个位置都放不下才不画（那才是"真没地方"）。
  护栏 `code_editor_end_text_paints_right_of_long_code_line` 的参数是**算出来的**：
  取视口 696 这一档，使旧实现（贴行尾 688.4 > hardR 684）必然失败、
  新实现（右对齐 570.2 起）必然成功——它测的是那条支路，不是"能画"。
- *状态栏内容冗余*：`图标 + "blame"/"blame 开"` 文字（宽 86px）→ **纯图标激活按钮**
  （28px，`Variant::Soft` 是激活态，与活动栏选中同一套语言）。

**③ 只标注光标所在行**（用户追加要求）

旧形态是整屏每一行都挂"作者 日期"，正文右侧全是灰字，读代码时视线被反复拽走；
而 blame 真正要回答的是"**这行**是谁写的"。

- `apply_blame_decorations` 只贴光标行（`cursor_line() + 1`，注意 0 基/1 基差一）；
- `on_cursor_moved` → `refresh_blame_for_cursor` 跟着光标换装饰（**只换装饰不取数**，
  所以方向键连按不会 fork `git blame`）；
- 数据仍按**视口 ∪ 光标行**一次取（`ensure_blame`）——一行一取会在每次方向键都
  fork 一次；光标缺数据时清 `blame_fetched_` 让帧首补，**不在按键路径里起子进程**。
- 为此给 `CodeEditor` 加了只读属性 `end_annotations`（`行号:文本` 逗号分隔）：
  注解是像素级产物，没有这个属性时"哪一行有注解"只能靠截图指纹（对内容不敏感）。
  实测：`goto 9/20/3` → 注解分别只有 `9:` / `20:` / `3:` 一条。

#### 4.5.2.4 删除 LSP 符号悬停卡片（2026-10-19 第三轮）

> 用户：「直接删掉悬浮提示吧，太难用了」。**只删编辑区符号卡片**，
> 控件提示气泡（`set_hint`，活动栏/状态栏那些）与诊断提示**都没动**。

上一轮（§4.5.2.2）刚修过它的三个缺陷（测量/绘制 role 不一致导致框偏窄、
防抖 400→250ms、词变即清），仍然难用——所以这次不是再调参数，是把整套去掉。
判断依据不是"修不好"，而是**这个交互形态本身对需要它的场景（读代码）太聒噪**：
卡片跟着鼠标走、每次移词都换内容、挡住正文，而真正高频的诉求"这行是谁写的"
已经由行尾 blame 注解（§4.5.2.3）承担。

**删除范围（三层 + 入口）**：

| 层 | 删除内容 |
|---|---|
| 组件 `CodeEditor` | `set_hover_info`/`clear_hover_info`/`hover_info()`/`hover_info_line()`、`on_hover_word` 回调、`hover_info_`/`hover_info_line_`/`hover_word_begin_`/`hover_word_end_` 成员、`hover_info` 属性、鼠标移动里的"取词→报区间"分支 |
| 应用 `gbcode` | `pump_hover_word`（防抖）、`request_hover_at_cursor`、`on_hover_response`、`hover_request()` 公开面、`hover_request_`/`hover_word_*` 成员、命令面板 `nav.hover` 条目（它**从来没有分发实现**，是个死条目） |
| LSP 桥 | `LanguageService::request_hover`、`on_hover` 回调、`textDocument/hover` 响应分发 |

**保留**：
- `st::lsp::parse_hover` / `HoverInfo`（框架层通用 LSP 能力，有独立单测，
  别的宿主仍可用）；
- **诊断提示**（`set_hover_diagnostic`，鼠标指向波浪线出错误说明）——它与符号卡片
  共用过同一段绘制，删除后那段收敛成只服务诊断，少一层分支；
- 控件提示气泡 `set_hint`（另一套，与本次无关）。

**顺带收益**：鼠标移动少了一条每像素都要走的分支（取词 `word_bounds` +
区间比较），`CodeEditor::on_event` 的 MouseMove 路径更短。

验证：编译通过；`st test` 404 passed / 0 failed（唯一 FAIL 是既有的
`platform_backends` 环境敏感用例）；实测鼠标在代码上停留 2s **无卡片弹出**
（截图核验），编辑器属性面已不含 `hover_info`，诊断标记仍为 23 条。

### 4.6 shell
```cpp
namespace st::shell {
struct WindowOptions { int width, height; float scale; std::string title; bool headless;
                      bool resizable; bool decorations; };   // decorations 默认 false = 自绘窗框
class Backend {                                   // 纯抽象
 public:
  virtual ~Backend() = default;
  virtual std::string_view name() const = 0;      // "headless"/"x11"/"wayland"/"win32"
  virtual Result<void> create_window(const WindowOptions&) = 0;
  virtual void present(const raster::Canvas&) = 0;      // 提交一帧
  virtual std::optional<input::Event> poll() = 0;       // 输入事件（无则空）
  virtual void set_title(std::string_view) = 0;
  virtual Result<void> set_clipboard_text(std::string_view);
  virtual Result<std::string> clipboard_text();
  // —— 自绘窗框所需的窗口控制（平台中立；不支持时如实报 Unsupported）——
  virtual bool supports_window_control() const;   // 无头 false
  virtual Result<void> minimize();                // 最小化
  virtual Result<void> toggle_maximize();         // 最大化/还原（切换）
  virtual Result<void> request_close();           // 走与点窗口关闭同一条收尾路径
  virtual Result<void> begin_move();              // 开始拖动（系统移动模态循环）
  virtual Result<void> begin_resize(WindowEdge);  // 开始缩放（边缘方向）
  virtual bool maximized() const;                 // 窗框据此切换按钮形态
};
Result<std::unique_ptr<Backend>> create_backend(std::string_view name);   // 自动选择：非 headless 时逐个尝试
};
```
- `headless`：**默认在无 DISPLAY/WAYLAND_DISPLAY 时自动选择**；离屏 Framebuffer，输入事件由控制通道注入。
- 平台后端：运行时探测（`dlopen`/`LoadLibrary`），不产生链接期依赖；缺失或未实现时如实报 `Unsupported`。

#### 4.6.0 桌面壳类窗口的形态能力（`fill_monitor` / `stay_at_bottom` / 系统任务栏）

替代**原生桌面**的窗口（`apps/st_desktop`）与普通应用窗口的窗口语义不同。三项能力都只能是
后端职责（要碰 `rcMonitor` / `HWND_BOTTOM` / `Shell_TrayWnd`），因此是 `WindowOptions` 字段 +
`Backend` 虚函数，**不是**应用层自己调平台 API（§10 第 1 条）。

```cpp
// WindowOptions / AppOptions 字段
bool fill_monitor{false};       // 按 rcMonitor（含任务栏条带）建窗，与 fill_work_area 互斥
bool stay_at_bottom{false};     // 钉在窗口层最底部

// Backend 虚函数（默认 Unsupported，无头后端如实拒绝）
virtual Status fit_window_to_monitor();                    // 铺满所在那块显示器，零边距
virtual Status set_stay_at_bottom(bool enabled);
virtual Status set_system_taskbar_visible(bool show);      // Shell_TrayWnd
```

四条**必须记下的口径**（各自都对应一个会静默错的写法）：

| 口径 | 为什么 |
|---|---|
| `fill_monitor` 与 `fill_work_area` **互斥** | 后者是「工作区 × 92%」——对桌面壳正好是反的：那圈边距会露出一圈原生桌面，任务栏条带也不归它 |
| 铺满显示器的窗口**不居中** | 它的矩形就是显示器矩形；居中在副屏（原点不在 0,0）上是一次无意义的 `SetWindowPos`，会把窗口从副屏拽回主屏 |
| 置底是**持续维持的不变量**，不是一次调用 | 点一下、被抢前台、最小化后恢复——任意一件事都会把它顶上来。实现在窗口过程的 `WM_WINDOWPOSCHANGING` 里**每次改 Z 序时改写 `hwndInsertAfter = HWND_BOTTOM`**；且**只碰 Z 序位，不改 `x/y/cx/cy`**（那些是布局真源，改写后 `WM_SIZE` 会收到幻觉尺寸） |
| 系统任务栏是**进程外的全局状态** | 后端在 `WM_DESTROY` 兜底还原一次（只覆盖正常销毁）；崩溃/强杀拦不住，所以应用必须用 RAII 在每条退出路径还原 |

**强杀/崩溃的守卫进程**（实测没有它就会丢任务栏）：隐藏任务栏时同时拉起**同 exe 的
`--taskbar-guard <父pid>` 子进程**。它不建窗、不读配置，只轮询父进程是否还在（500ms），
父进程一死（**包括 `TerminateProcess`**）就把 `Shell_TrayWnd` 显回来再退出。

实测（`tools/desktop_taskbar_kill_probe.py`，3 轮）：

| 阶段 | 任务栏可见 |
|---|---|
| 启动前 | true |
| 桌面壳运行中 | **false**（已隐藏） |
| `proc.kill()`（模拟任务管理器结束任务）后 1.2s | **true**（守卫还原） |

没有守卫时的同一实验：强杀后仍为 **false**——用户的桌面永久没有任务栏，
而且不知道该怎么同复。这是必须做守卫而不是“写进文档提醒用户”的理由。

切换（`Application::set_desktop_shell_mode`）的顺序是硬约束：

- **进入**：隐藏任务栏 → 置底 → 铺满（失败则回滚前两步，不留半成品形态）；
- **退出**：取消置底 → 还原任务栏 → 按工作区铺回 → 居中。

实测（`tools/desktop_shell_probe.py`，2560×1440 / win32 真窗口）：窗口矩形 (0,0,2560,1440)
= 整块显示器；底缘 1440 > 工作区底缘 1392 ⇒ **盖住了 48px 任务栏条带**；Z 序位 319（最前=0）；
`IsWindowVisible(Shell_TrayWnd) = false`；退出后任务栏复原为可见。

#### 4.6.0.1 背板毛玻璃的“透亮度”是两个正交量（选型口径）

`Style::backdrop_blur` / `backdrop_tint` 的参数看着像可以随便调，实际有一条硬约束：
**“透”与“亮”是两个独立量，只动一个就会得出相反结论**。

| 量 | 定义 | 只看它会被怎么骗 |
|---|---|---|
| **亮度差** = 玻璃 − 紧邻背景 | “亮不亮” | 把底色改浅就能任意抬高，而板子仍是一块死色 |
| **纹理透过率** = 玻璃内标准差 / 背景标准差 | “透不透” | 只看它会以为调 tint 有用；真因是 blur 把细纹抹平了 |

实测（`tools/desktop_glass_probe.py`，st_desktop 的 Dock / 石纹壁纸）：

| 档位 | 亮度差 | 纹理透过 | 玻璃内极差 |
|---|---|---|---|
| blur 22 + 深底 `0x141A2C@0xB4` | **−13.3**（压暗） | 39% | 17.8 |
| blur 22 + 浅底 tint .34 | +12.9 | 42% | 22.3 |
| **blur 6 + 浅底 tint .30（采用）** | **+11.4** | **54%** | 31.5 |
| blur 4 + tint .18 | +4.8 | 62% | 36.8 |

#### 4.6.0.2 桌面 Dock 的几何：三条关系必须**同时**成立

桌面壳的底栏（Dock）不是“一条好看的浮条”，它必须在几何上与系统任务栏重合，
否则用户会看见缝或遮蔽。三条关系（实测 2560×1440，`tools/desktop_dock_geometry_probe.py`）：

| 关系 | 实测值 | 不成立时 |
|---|---|---|
| Dock 顶缘 == `rcWork.bottom`（= 最大化窗口底边） | 1392 == 1392 | 高 → 上方永久少一截；矮 → **遮蔽**窗口底边 |
| Dock 底缘 == `rcMonitor.bottom` | 1440 == 1440 | 屏幕底与 Dock 间露一条壁纸缝 |
| Dock 高度 == 系统任务栏厚度 | 48 == 48 | 与第一条等价 |

四条实现约束：

- **高度问后端要**，不写死：`rcMonitor.bottom − rcWork.bottom`。它随 DPI（125% → 60）、
  系统版本、「小任务栏按钮」设置而变。
- **隐藏任务栏不会改 `rcWork`**（实测：隐藏前后都是 1392）——所以“桌面壳遮蔽系统任务栏”
  与“与它等高”可以同时成立，不必二选一。
- **几何要在 `start()` 之后算**：`start()` 之前 `viewport()` 报的是 `--st-width/--st-height`
  初值（实测 720），真实尺寸直到 `start()` 末尾才同步（实测 754）。算早了就会
  拿到一个“数字碰巧对、来源却错”的值。
- **直角贴底**：`Style::radius` 是四角统一的，没有“只圆上方”的字段。给非零值会在
  屏幕底部露两个三角形缺角；而系统任务栏本身就是直角矩形。


两条结论：

- **`backdrop_blur` 是“透不透”的主旋钮**：壁纸的细颗粒（石纹裂痕只有 2~3px）被大于它
  几倍的半径一磨就是一块均匀色。低到 4px 时纹理透过达 62%，但玻璃观感开始退化
  （像半透明而不是毛玻璃）。
- **`backdrop_tint` 只影响“亮不亮”**：深色底会让玻璃**压暗**背景，那时模糊与折射都在，
  只是被那层底盖住了——用户看到的是“一块发闷的板”，而不是“玻璃”。

#### 4.6.1 原生子窗口宿主（`NativeHost`，可选能力）

把**外部程序的窗口**嵌进界面一块矩形（典型用途：内嵌真网页）。框架**不渲染**它，只负责
“给正确的屏幕矩形 + 裁在范围内 + 销毁时还原”；像素由平台合成器直接上屏。

```cpp
// shell 层：五个**默认降级**的虚函数（既有后端零改动）
virtual void* native_window();                                   // 顶层句柄，默认 nullptr
virtual bool supports_child_view() const;                       // 默认 false
virtual Status adopt_child_view(void* child, math::Rect bounds); // 默认 Unsupported
virtual void sync_child_view(void* child, math::Rect bounds, math::Rect clip);  // 默认空操作
virtual void dismiss_child_view(void* child);                    // 默认空操作
virtual ChildViewProbe child_view_probe() const;                 // 默认 attached=false

// ui 层：组件经 HostFocus 申请（与剪贴板同一手法，均为默认降级）
virtual bool host_supports_child_view() const;                   // 默认 false
virtual bool host_adopt_child_view(void*, math::Rect);           // 默认 false
virtual void host_sync_child_view(void*, math::Rect, math::Rect); // 默认空
virtual void host_dismiss_child_view(void*);                     // 默认空
virtual ChildViewProbe host_child_view_probe() const;            // 默认 attached=false
```

**降级是默认路径**（“不可用不影响基础功能”的结构保证）：五个能力方法全部有默认实现，
所以无头后端、未实现平台、旧桩宿主、离屏渲染都不需要改一行，`NativeHost` 自动退化为
占位块；界面排版/主题/事件/其余组件完全不受影响。

| 关键设计点 | 做法与理由 |
|---|---|
| 宿主窗口（不是直接 reparent 到主窗口） | `WS_CHILD \| WS_CLIPCHILDREN` 的中间层：嵌入物要施加**负 y 偏移**才能把它自绘标题栏顶出去，而负偏移会把它的像素画到目标矩形**之外**——`WS_CLIPCHILDREN` 是白送的裁剪（免去 `SetWindowRgn`，圆角/边框/相邻控件天然安全） |
| 标题栏偏移只能读**几何** | 读真内容子窗口（`Chrome_RenderWidgetHostHWND` 这类）的矩形。**像素判据四种写法均不可靠**（实测）：`PrintWindow` 自抓得 38（真值 37）、整行同色判据得 0（父窗背景也满足）、主导色跳变得白字线、两点标定斜率算出 1.25（真值 1） |
| 探针/组件必须 DPI-aware | 不声明时 Win32 虚拟化坐标（`physical / 1.25`），取整误差随位置漂移：同一标题栏在不同位置量出 **38/44/49/58/66** 五个值。声明 `PER_MONITOR_AWARE_V2` 后五个位置恒为 **38** |
| `dismiss` 必须真的 reparent 回桌面 | 只销毁宿主不行：`WS_CHILD` 的父销殁时子窗口随之被销毁，**外部进程的主窗口就没了**。必须 `SetParent(child, nullptr)` + 恢复原样式 |
| **`dismiss` 必须还原几何**（不只是样式） | 嵌入期为把外部窗口的自绘标题栏退到宿主之外，它的矩形被改过：上移一个标题栏高度、高度再补上同样多。只恢复样式不恢复矩形，它就带着那个上移量留在原处——变成顶层窗口后上移量直接变成**屏幕坐标**，于是标题栏正好落在屏幕上方之外：窗口看得见、拖不动。实测（Chrome 1.25x）：解除后矩形 `(0, -107)-(1955, 525)`，标题栏在 `y ∈ [-107, 0)` 完全在屏外，真鼠标拖拽位移 **0**。做法：`adopt` 时先记下嵌入前的屏幕矩形（`SetParent` 之后就取不回来了），`dismiss` 时还原；还原时用 `SWP_FRAMECHANGED`（刚恢复的 `WS_CAPTION`/`WS_THICKFRAME` 只有过了 `WM_NCCALCSIZE` 才真变成非客户区）。位置可达性以**标题栏**为准（顶边中点落在某块工作区内），不可达则夹回相交面积最大的那块工作区、只平移不改尺寸——决策在 `src/shell/child_view_geometry.hpp`（纯几何、可单测） |
| 一个后端只维护一个嵌入位 | 换句柄需先 dismiss 旧的（否则旧窗口永久挂在宿主下）；同句柄重复 attach 是幂等的 |
| 矩形未变就不下发 `sync` | `SetWindowPos` 会触发外部窗口重绘，每帧无谓地摆一次会让嵌入内容**持续闪** |
| **标题栏偏移不能“嵌完立刻量”** | 外部窗口 reparent/resize 后的内部重排是**异步的**：刚 `SetParent` 就去量内容子窗口，拿到的是重排前的旧值。实测：量到 107、重排后真值是 0——内容被顶出去 107px、底部溢出近百像素，而所有属性面读数看起来都“正常”。做法：首帧按“无标题栏”落位，之后由 `NativeHost` 的**短收敛**（`refine_frames_`，上限 20 帧，就位即停）逐帧重测重摆 |
| 真内容窗口不能只按“面积最大”选 | 同一外部进程下两个子窗口面积几乎一样：`Intermediate D3D Window`（从**窗口顶端**起，含标题栏那块）与 `Chrome_RenderWidgetHostHWND`（从**标题栏下方**起，真渲染视口）。取面积最大的会拿到 D3D 层，于是“量出来的偏移”永远是窗口顶端而不是内容顶端。判据：只在“top 严格大于客户区顶边”的候选里取面积最大；一个都没有（无标题栏的应用）才退回面积最大 |
| **自检读数**（`ChildViewProbe`） | `capture` 拍不到嵌入内容（见下），所以“它冻了/白了/外部进程崩了”只能靠 `attached` / `content_*` / `host_*` 发现；没有这组数，所有像素回归会**静默全绿**。这组数同时经属性面暴露（`attached` / `shown` / `title_bar_height` / `content_x,y,width,height` / `host_width,height`，均为只读），`get <id>` 与控制通道同一口径 |
| **嵌入物必须遵守可见性与裁剪**（`clip` 参数） | 平台子窗口由合成器直接上屏，**既不看 `visible()` 也不走 `paint` 的 clip 栈**。实测两条：切到别的页面后嵌入的网页仍盖在新页面上；把嵌入区滚出视口它也不消失。做法：`Element::visible_rect()` 算出“自身矩形 ∩ 所有 `clip_children` 祖先”（任一祖先不可见即空），`sync_child_view` 带它下发；后端把宿主裁到 `bounds ∩ clip`、无交集时 `SW_HIDE`。此外隐藏子树的 `arrange`/`paint` 全跳过，所以新增 `on_visibility_changed` 广播（`set_visible` 递归整棵子树）让组件能主动收尾 |

**能力表必须写清的一条（硬约束）**：嵌入内容的像素**不进 `framebuffer()`**，`capture` 只读软件光栅器
（`src/app/app.cpp` 的 `capture_pixels`）。所以 `capture` 在那块矩形上拍到的是**本框架自己画的占位底色**，
与真实内容无关。推论：**任何以 `capture` / `visual_diff` 为判据的回归都看不见嵌入内容**。
本能力**不改变** `capture`（不引入平台截图退路），因此 `DESIGN.md` §1「软件光栅器是唯一真相源」不被破坏。

**平台落地**：Win32 已实现（`SetParent` + 样式切换 + 宿主窗口 + 几何偏移 + 还原）；
`headless` 如实 `Unsupported`；X11/Wayland 目前也走默认 `Unsupported`（`XReparentWindow`/XEmbed 未实现）。

#### 4.6.2 可编程嵌入浏览器（`ui::WebView` + `st::shell::webview`，可选能力）

`4.6.1` 的 `NativeHost` 只能**看着**网页（导航/脚本/消息都在别人的进程里）。要做“用网页做
界面的一部分”，需要的是一块**自己拥有页面对象**的区域——这就是本能力。

```
   ui::WebView                 组件：几何机械复用 NativeHost（bounds ∩ clip）、属性面、动作面
        │ ui::WebViewPort      窄接口（ui 侧，不能包含 shell——依赖方向）
        ▼
   app::WebViewPortAdapter     折接层（唯一把 shell 结构搬成 ui 结构的地方）
        │
        ▼
   shell::webview::WebViewHost 平台中立接口（无 HWND / 无 COM）
        │
        ▼
   platform_win32_webview.cpp  WebView2：LoadLibrary / COM / 宿主子窗口 / 虚拟 origin
```

**两种内容源，并列为一等能力**（只做 URL 等于只有半个浏览器——“整前端打进 exe”
才是本框架最常用的形态）：

| 内容源 | 入口 | 能做什么 | 不能做什么 |
|---|---|---|---|
| URL | `webview_navigate(url)` | 真站点、内网系统、跨域资源 | 依赖网络 |
| 单文件 HTML | `webview_load_html(html)` | 一段自包含 HTML | **相对路径子资源 / 同源 fetch / ES module 全部不可用**（没有 origin） |
| **内嵌资源包** | `webview_load_embedded(entry, assets)` | 相对路径、同源 `fetch`、ES module、CSS 全部可用 | 需把资源注册进表 |

内嵌包的关镀是**虚拟 origin**：页面地址是一个虚构的 `https://app.st.invalid/`（`.invalid` 是
RFC 2606 保留域，保证不与真实站点撞名），其下**所有**请求都被 `AddWebResourceRequestedFilter`
拦下、从内存里的「路径 → 字节」表取；未注册的路径回 **404 而不回落到真网络**（回落会让
“忘了注册”变成“偶发外部请求”，既不可预期也可能泄漏）。于是页面是一个真正的 Web 原点，
而字节全在 exe 里——离线可用、无外部文件依赖。

**共用的可编程控制面**：`navigate` / `reload` / `stop` / `go_back` / `go_forward` /
`execute_script`（同步回读）/ `add_init_script`（**文档创建时**执行的脚本）/ `post_message`（宿主 → 页面）/ `set_zoom` /
`set_script_enabled`；事件：`NavigationStarting` / `NavigationCompleted` / `TitleChanged` /
`WebMessageReceived`（页面 → 宿主）/ `ProcessFailed` / `RasterizationScaleChanged`。
对上三条通路：C++ 直接调、控制通道 `invoke`/`get`、JS 脚本层。

| 关键设计点 | 做法与理由 |
|---|---|
| **不走“起浏览器进程 + SetParent”**（4.6.1 那条） | 那条只能看：导航/执行脚本/收消息在外部进程外拿不到。本能力要的是**拥有**页面对象 |
| controller 挂在**自己的容器子窗口**上 | 直接继承 4.6.1 的整套几何机械（宿主窗口 = `bounds ∩ clip`）：裁剪/切页/滚出视口/隐藏全部复用，不另造一套可见性逻辑 |
| 三种内容源共用一套控制面 | 导航历史、执行脚本、双向消息、缩放对三者一视同仁；差别只在“有没有 origin” |
| Loader **运行时加载** + 编译期嵌入 | 上游静态 Loader 库是 MSVC 产物，MinGW 链不上（`__security_cookie` / `IID_*` 重定义）。恰好也符合 §10 第 1 条：不产生链接期依赖。嵌入的 DLL 首次使用时落盘到临时目录再加载，产物仍是单 exe |
| DPI 必须**在事件里重下发** | `put_RasterizationScale` 在导航后被平台改回 1.0（实测 1.25 → 1.000）：高 DPI 下网页缩成一半，而属性读数全“正常”。做法：`RasterizationScaleChanged` 里重下发 + 每次导航完成后再补一次 |
| 异步结果走**页面回推** | `ExecuteScript` 不解析 Promise（`async` 返回 `{}`），再发一次同步读取也拿不到（时序无保证，实测拿到 `"pending"`）。所以异步流程由页面 `postMessage` 回推——这条路顺带就是“页面 → 宿主”那条能力 |
| **页面启动前就要在的标记**走 `add_init_script` | 前端常在模块体里读宿主标记（`const isDesktop = !!window.__X__`）。`ExecuteScript` 要到导航完成后才能跑，那时模块早已求值（读到的永远是 `undefined`，而返回值断言看起来“成功”）。正确通路是 `AddScriptToExecuteOnDocumentCreated`（本层封装为 `webview_add_init_script`），必须在首次导航**之前**注册 |
| **COM 套间必须自己调入** | `CreateCoreWebView2EnvironmentWithOptions` 要求当前线程已调入套间，否则回 `0x800401F0`（`CO_E_NOTINITIALIZED`），而外层只看到“建环境失败”。症状阴：`supported=true`、窗口正常，**只有页面永远不出现**（gallery 因进程里已有其它路径调过而没暴露）。做法：`ensure_com_apartment()`——`COINIT_APARTMENTTHREADED`，`RPC_E_CHANGED_MODE` 不算失败 |
| 两层接口（`ui::WebViewPort` 与 `shell::webview::WebViewHost`） | 依赖方向是 `ui ← shell`：ui 不能包含 shell。两侧各留一份镜像结构（与 `ChildViewProbe` 同一先例），折接只在 `app` 层一处发生 |
| **子窗口几何必须边缘取整（cover_span）** | 分数 DPI（1.5×）下对尺寸 `static_cast` 截断必丢小数（1247×1.5=1870.5→1870），而客户区是按边缘取整算的（1922）→ 子窗口底边差 1 物理像素，露出背景色缝（实测：歌白桌面端底部一条白线，浅色主题下不可见、深色页面上刺眼）。决策在 `src/shell/child_view_geometry.hpp` 的 `cover_span`（左/上 floor、右/下 ceil，浮点容差 ±0.001），宿主子窗口与页面 `put_Bounds` 同一口径；与 `to_client_rect`（`sync_child_view`）同一决策。可单测钉住（`tests/shell_child_view_geometry_test.cpp` 第六组，回退成截断断言必红） |
| 能力可用性要问两次（指针 ≠ 支持） | 端口指针非空不等于能力可用（未装 Runtime / 非 Windows 时指针在、`supported()==false`）。建设页面/导航前必须问 `webview_supported()`，否则会“看着在做事、实际什么都不会发生” |

**同上硬约束**：嵌入内容的像素**不进 `framebuffer()`**，`capture` 拍不到。判据只能走属性面
（`attached` / `shown` / `ready` / `loading` / `url` / `title` / `source` / `can_back` /
`zoom` / `rasterization_scale` / `assets`）与事件流。

**平台落地**：Windows（WebView2）已实现；`headless` 与其他平台如实 `Unsupported`
（组件退化为占位块，每个动作如实返回失败）。

**实现状态（2026-10-15 更新）**：`headless`、**`win32`、`x11`、`wayland` 四个后端都已落地**。
X11 与 Wayland 两个新后端与 Win32 同契约、同姿态（**运行时 `dlopen`**、不产生链接期依赖、
不支持时如实报 `Unsupported`），细节见本节末「Linux 双后端」小节。

**窗口装饰契约（已落地）**：窗框与标题栏**一律由 UI 层自绘，任何平台都不使用系统标题栏**
（强制约束见 `CONVENTIONS.md` §10 第 7 条）。平台后端的职责因此收窄为三件：贴客户区像素、
把输入翻译成 `ui::Event`、提供窗口控制（最小化/最大化/关闭/拖拽/边缘缩放）。

落地的接口归属（"一份契约、各处只做自己的事"）：

| 层 | 承担什么 | 为什么在这一层 |
|---|---|---|
| `ui::WindowEdge` + `resize_edge_at` | 边缘/角落**判定**（纯函数） | 判定只能有一份（两端都要用），而 `ui` 不能依赖 `shell`（成环）——故住 ui，shell 转发 |
| `ui::TitleBar`（组件库） | 窗框**标题那一条**：图标/标题/三控制按钮/附属槽（菜单·主题等宿主控件）/拖动/双击/边缘 | 它是界面，与设计令牌/DPI/截图同源；平台层不该碰像素 |
| `ui::WindowFrame`（组件库） | **组件化的窗口**：标题栏（置顶）+ 内容槽 + **八向缩放边缘条** | 窗口无系统边框后，"可拖动/可缩放"必须由界面提供；做成容器才能一次写好、所有应用一致 |
| `ui::WindowControl`（端口） | 组件看到窗口动作的**抽象** | `ui` 不认识 `shell::Backend`（依赖倒置，与 `TextPort` 同一手法） |
| `shell::Backend` | 平台能力（去装饰建窗、`WM_*` 接管、窗口动作） | 平台差异只能住 `platform_*`（§10 第 1 条） |
| `st::app::Application` | 把两者接起来（转发 + `Status` → `bool`） | 它同时认识后端与 UI 树，且**应用代码零平台分支** |

Win32 侧的做法要点（**"外观自绘、行为仍用系统"**——不重造一遍拖拽手势）：

| 点 | 做法 | 不这么做会怎样（实测/已知） |
|---|---|---|
| 建窗风格 | `WS_POPUP \| WS_THICKFRAME \| WS_MINIMIZEBOX \| WS_MAXIMIZEBOX`（去 `WS_CAPTION`/`WS_SYSMENU`） | 留着 `WS_CAPTION` 就是**两条标题栏并存** |
| `WS_THICKFRAME` | **保留** | 一起去掉 → Aero Snap（拖边吸附）与边缘缩放同时消失，且不报错 |
| `WM_NCCALCSIZE` | 返回 0（客户区 = 整窗） | 不接管则客户区比窗口小一圈 → 窗框边缘被裁 + DXGI 拉伸整屏发糊 |
| `WM_NCHITTEST` | 用 `resize_edge_at` 判八向边缘→`HT*`；最大化后不再给边 | 少了它：边缘既不是拖动也不是缩放（"自绘换来功能倒退"） |
| 最大化尺寸 | `WM_SYSCOMMAND`/`WM_SIZE` 里按 `MonitorFromWindow().rcWork` 校正 | 无边框下系统算不对：**盖住任务栏**、底部多一条（经典副作用） |
| 最小尺寸 | `WM_GETMINMAXINFO` 给 `240×120`（逻辑） | 能拖到比窗框按钮还窄，且**再也拖不回来** |
| 拖动/缩放起点 | `WM_NCLBUTTONDOWN` + `HT*`（先 `ReleaseCapture`）；**但标题栏延到指针移出 4px 阈值才发起** | 自己算窗口位置 = 重实现吸附/双屏/任务栏避让。而按下即发起会让系统**同步**进入拖动模态循环，把双击的第二次按下吃掉（实测：真实双击标题栏产不出 `DoubleClick`，成功率约 50%） |
| 标题栏附属槽 | `TitleBar::add_leading/add_trailing`（单行横排由标题栏自己算） | 否则示例只能另建一条与窗框**并列**的顶部栏：两份高度、两个拖拽区 |
| 附属槽的地盘 | 槽内控件**不参与**拖动/双击：`hits_caption()` = `drag_rect()` 减去 `leading`/`trailing` 各槽的矩形 | 只排除尾部槽（旧写法）时，挂进 `leading` 的菜单栏**双击会把窗口最大化**（菜单自己消费了按下与单击，唯独双击冒泡到标题栏） |
| 「铺满父级」的测量 | `fill_width/fill_height`（取 `available_*` 而非 `max_*`） | 行布局里 `max_width` 是 1e9：直接拿它当尺寸会量出天文宽度，把整行撞爆 |

#### 新窗口一律居中（`Backend::center_window`）

尺寸收敛（`fit_window_to_work_area`）与位置居中（`center_window`）是**两件事**，
后者的调用时机在启动路径上排在被者之前或之后都不影响正确性，但它们必须**分开**：

| 方法 | 管什么 | 何时调 |
|---|---|---|
| `fit_window_to_work_area()` | 尺寸（按工作区 92% 铺开） | 仅 `fill_work_area = true` |
| `center_window()` | 位置（窗口所在那块屏的工作区中心） | **无条件**（两条尺寸路径都完成后） |

为何不能合在一起（旧实现就是合在一起的）：`fill_work_area = false` 的常驻面板/轻提示
（相期那类 460×620 卡片）**跳过**尺寸收敛，于是也就跳过了那里顺手写的居中——
实测它建在 `(0,0)`，即屏幕左上角。而 X11/Wayland 根本不进 `fit_window_to_work_area`
（它们没有实现），于是这两个平台**所有**应用开局都在左上角：

| 平台 | 旧行为 | 现在 |
|---|---|---|
| Win32 + `fill_work_area=true` | 居中（在 `fit_window_to_work_area` 里顺手做的） | 居中 |
| Win32 + `fill_work_area=false` | **(0,0)** 屏幕左上角 | 居中 |
| X11 / Wayland | **(0,0)**（无实现） | 居中（Wayland：位置归合成器，如实报 `Unsupported`） |
| headless | 无位置概念 | 如实报 `Unsupported` |

居中数学只一份：`shell::centered_origin(window, work_area)` **纯函数**（与
`resolve_present_area` 同一手法）。为何不能各后端各写一遍：

1. **副屏**：基准必须是窗口**所在那块屏**的工作区。Win32 旧写法用
   `SPI_GETWORKAREA`（**只给主屏**），窗口在副屏时会被搬到主屏上——
   而“搬到另一块屏”在单屏开发机上**永远复现不出来**。现在统一用
   `MonitorFromWindow(...).rcWork`。
2. **摆不下要夹取**：启动早期“先按请求尺寸建窗、再夹到工作区”是正常顺序，
   中间那一瞬间窗口可能比屏幕大——那时应贴齐工作区左上角，
   而不是得到一个负坐标把标题栏推到屏外。
3. **物理像素**：窗口系统只认物理坐标，而工作区与尺寸在两种单位里都有——
   换算分散到各后端就必然分家。

X11 还额外在建窗时（`XCreateWindow` 的 x/y）就给定目标位置，而不是先 `(0,0)`
再移：某些 WM 会先按建成时的位置做一次布局（贴边吸附/任务栏避让），
之后我们再移会让用户看到窗口**跳一下**。

`center_window()` 不动尺寸（`SWP_NOSIZE` / 只发 `XMoveWindow`）：尺寸由尺寸链负责，
两者搅在一起就回到“改尺寸顺带挪位置”那个老问题。

落地状态（**如实**）：**Win32 已落地**——去装饰建窗 + `WM_NCCALCSIZE`/`WM_NCHITTEST` 接管 +
窗口控制接口齐备（真窗口验证：客户区 == 窗口矩形、最大化 == 工作区、三动作生效）；
两个应用都已换壳为 `ui::WindowFrame`（gallery：标题栏内含品牌名 + 当前页名 + 主题/DPI/截图三控件；
gbcode：标题栏内含文件名与脏点），旧的装饰性图标与自建顶部栏退役。

### 4.6.1 Linux 双后端（2026-10-15）

X11 与 Wayland 各自落地为**真后端**（不再是桩）。两者与 Win32 逐条对照：

| 能力 | Win32 | X11 | Wayland |
|---|---|---|---|
| 去装饰建窗 | `WS_POPUP`（去 `WS_CAPTION`） | `_MOTIF_WM_HINTS` decorations=0 | `zxdg_toplevel_decoration_v1.set_mode(client_side)` |
| 客户区 == 整窗 | `WM_NCCALCSIZE` 返回 0 | 天然成立（WM 不画框） | 天然成立（客户端绘制） |
| 帧缓冲上屏 | `BitBlt`（DIB） | **`XShmPutImage`**（MIT-SHM 共享段；不可用时回退 `XPutImage`） | `wl_shm` 共享内存 + `wl_buffer` |
| 局部上屏（只送本帧改动区） | **不支持**（GPU 路径接受但忽略；见 §4.6 后端表） | **已接**（`set_present_region` → 只重排+只送该矩形） | 不适用（双缓冲必须整帧） |
| 尺寸真源 | 客户区（随时可问） | `XGetWindowAttributes`（随时可问） | **只有 configure 事件** |
| 拖动 / 缩放 | `WM_NCLBUTTONDOWN` 模态循环 | `_NET_WM_MOVERESIZE` | `xdg_toplevel.move`/`resize(seat, serial, edge)` |
| 最小化 | `ShowWindow(SW_MINIMIZE)` | `WM_CHANGE_STATE` = IconicState | `xdg_toplevel.set_minimized` |
| 最大化切换 | `ShowWindow(SW_MAXIMIZE)` | `_NET_WM_STATE_MAXIMIZED_*` | `set_maximized`/`unset_maximized`（无 toggle） |
| 关闭 | `PostMessage(WM_CLOSE)` | `WM_DELETE_WINDOW` | 无对应请求 → 置 `close_requested`（同一条收尾路径） |
| 双击识别 | 系统（`CS_DBLCLKS`） | 自算（400ms / 4px） | 自算（同阈值） |
| DPI 来源 | `GetDpiForWindow` | `Xft.dpi`（X resource） | `wl_output.scale` / `preferred_buffer_scale` |
| 键盘翻译 | `WM_KEYDOWN` + `WM_CHAR` | `XkbKeycodeToKeysym` + `XLookupString` | `wl_keyboard.keymap` + **libxkbcommon** |
| 剪贴板 | 系统剪贴板 | CLIPBOARD 选择（进程内闭环） | 未实现（需 `wl_data_device` 全套） |
| 窗口图标 | `WM_SETICON` | 未实现（`_NET_WM_ICON`） | 未实现（xdg-shell 无 set_icon） |

**为什么两个 Linux 后端都手写 ABI + `dlopen`（而不是 `#include <X11/Xlib.h>` / scanner 生成）**：

- 框架硬约束是「系统能力一律运行时 `dlopen` 可选加载」（`CONVENTIONS.md` §10 第 1 条）。
- 实测本机（Ubuntu + GNOME）**正是这条约束的最佳论据**：`libX11.so.6` 与
  `libwayland-client.so.0` 都在，而 `/usr/include/X11/Xlib.h`、`<wayland-client.h>`、
  `wayland-scanner`、`/usr/share/wayland-protocols` **一个都没有**（没装 `-dev` 包、无 sudo）。
- 若改成编译期依赖：① 这类机器**根本编不出霜天**（连无头模式都跑不了）；
  ② 版本不符时是链接期失败，而不是"如实报 `Unsupported` 并回退 headless"。
- 手写 ABI 的代价是运行期崩溃而非编译期报错，因此每条假设都**有据可查**：
  Win32 侧靠 SDK 头文件（随编译器走）；X11 侧按 `Xlib.h`/`X11.h`/`keysymdef.h` 抄常量、
  按 `ImUtil.c` 核对 `XImage` 内存所有权；Wayland 侧按 `wayland-util.h` 抄结构、
  按 `scanner.c`/`connection.c` 核对签名编码与**事件回调的确切签名**
  （参考副本留档 `third_party/wayland/refs/`，不参与构建）。

**Wayland 的协议绑定是自研生成的**（`tools/wayland_bindgen.py` → `wayland_protocol.hpp`）：
输入是官方协议 XML（`third_party/wayland/*.xml`，含 SHA-256 台账），输出消息签名串、
`wl_interface` 描述与 opcode 表；配合 `wl_proxy_marshal_array_flags` 这套**泛型调用**即可
完成协议交互，因此不需要 scanner、也不需要链接 libwayland-client。

**这一轮实测抓到的四类缺陷**（都记在代码注释里，因为它们会重演）：

| 现象 | 真因 | 教训 |
|---|---|---|
| X11 属性读出来是垃圾 / 读不到 | `XGetWindowProperty` **漏抄第 7 个参数 `req_type`**（整条参数链错位一位） | 手写 ABI 的签名要逐字段与官方头对照；错位不会报错，只会"读不到" |
| Wayland 起窗失败：`null value passed for arg 1` | `xl_surface.get_xdg_surface` 签名是 **`"no"`**（new_id 在前），而我在末尾追加 `new_id` | `new_id` 的位置由签名决定；libwayland 会明确报错（这次是它救了我） |
| 像素比对报"75% 不同" | 帧缓冲是**整窗宽**、服务器取样区只有 160 宽，用同一线性游标遍历而**行距不同** | 跨行距的比对必须按 `(x,y)` 各算下标；"数字吓人"往往是工具错了 |
| 验证"帧没涨 → 送帧坏了" | 静止界面**不该**重绘（省电的正确行为） | 判据要先问"这现象是否本就该发生"，再问"是不是坏了" |

**验证**（真窗口，可重复执行）：

- `tools/x11_win_check.py --spawn-xwayland`（15 项）：窗口已映射 / **去装饰生效**（无
  `_NET_FRAME_EXTENTS`）/ 客户区 == 画布物理尺寸 / `_NET_WM_NAME`（UTF-8）/ `WM_PROTOCOLS`
  含 `WM_DELETE_WINDOW` / `_NET_WM_PID` == 进程 pid / `metrics.backend == x11` /
  **帧缓冲与服务器侧像素逐像素一致**（19200 像素样本）/ `invoke maximize|minimize` 受理 /
  `invoke close` 正常收尾。脚本可 `--spawn-xwayland` 自起**无窗口管理器**的私有 X 显示
  （坐标确定、不受桌面 reparenting 干扰）。
- `tools/wayland_win_check.py`（10 项）：后端身份 / 非无头回退 / `device_scale=2.0` 取自
  `wl_output.scale`（GNOME 2× 缩放协商生效）/ 帧缓冲 4096×2496 / 触发重绘后帧推进 /
  组件树可读 / 截图落盘尺寸 == 帧缓冲尺寸 / `invoke close` 正常收尾。
- `tests/shell_backend_test.cpp` 六条契约用例：后端**如实失败**（无显示服务时不得给假对象）、
  后端名与请求一致（不得静默换）、无头后端**永不**声称支持窗口控制，以及
  `resolve_present_area` 的三条（空区即整屏 / 向外取整与夹取 / 无头接受并忽略区域）。

### 4.6.2 X11 上屏路径：MIT-SHM、双缓冲与局部上屏（2026-10-16 / 2026-10-17）

**问题**：X11 后端每帧把整块画布重排（`0xRRGGBBAA` → `0xFFRRGGBB`）后经 `XPutImage`
推给服务端——而 `XPutImage` 是**走 socket 逐字节拷**的。实测（本机 GNOME/X11，
gallery 全组件页，`--bench` 连续强制全量重绘）：

| 场景 | 总帧 p50 | 绘制 | **送显** |
|---|---|---|---|
| headless 1920×1080 | 17.7 ms | 17.5 | 0.00（离屏） |
| x11 1280×720 | 14.3 ms | 11.2 | **2.9** |
| x11 1920×1080 | 24.8 ms | 17.9 | **6.7**（27% 的帧） |

**三条改进**（分别针对传输介质、阻塞、传输范围）：

1. **MIT-SHM**（`tools/x11_present_probe.cpp` 独立探针量出）：共享段让服务端直接读，
   1080p 端到端 18.2 → 2.4 ms/帧。
2. **双缓冲**：共享段的"传输"是**服务端直接读我们的段**，所以覆写前它必须读完
   （否则读到半新半旧的画面 = 撕裂）。单段的办法是每帧 `XSync`（1080p 实测 2.4 → 5.4
   ms/帧，那是这条路径的真实代价）。改成**两块段交替** + `XShmCompletionEvent`
   （`send_event=1` 让服务端读完后回执）判哪块可写：常见情况只 `flush` 不等，
   只有轮转回一块仍在途的段时才 `XSync`。
3. **局部上屏**：只重排 + 只送本帧损坏区。1080p 下 400×300 区域的重排从 0.96 →
   0.05 ms、端到端 0.85 ms/帧。应用侧通过 `Backend::set_present_region` 告知区域
   （只有应用知道本帧 `paint_frame` 走了全量还是局部）。

**端到端实测（干净口径）**：`tools/x11_present_bench.py`，同机同参、A/B 交替两轮取中位、
测量前各跑 60 帧热身并丢弃。负载：测量前 loadavg `0.66 4.08 6.66` / 后 `0.93 3.77 6.46`，
八个采样点 1 min load ∈ [0.66, 0.93]，前后两次进程扫描零编译器/构建进程。

| 场景 | 总帧 p50 | 送显 p50 / p95（单段 + 每帧 XSync） | 送显 p50 / p95（双段 + 完成事件） | 降幅 |
|---|---|---|---|---|
| x11 1280×720 | 15.00 → **11.61** ms | 3.83 / 6.16 ms | **0.38 / 0.42 ms** | 10.1× |
| x11 1920×1080 | 25.00 → **18.50** ms | 7.14 / 9.28 ms | **0.86 / 0.90 ms** | 8.3× |

热身的必要性：不热身时首次跑 总帧 p95 会到 55 ms（字体/页缓存首次触碰的冷代价），
计入稳态会让两组数字都失真。另：同一组数字在负载 7~12 的窗口里量会明显偏高
（早期一组绝对值已因负载作废），所以负载记录与“期间无构建”自检是量尺的一部分，不是附注。

**上限风险（如实记）**：两块都在途时双缓冲退化为“每两帧排空一次”。什么时候会两块
都在途？**送显进度比帧生成快**时（满速压测：帧间隔≈ 0）——那时双缓冲只值 ~1.2×，
不会错但收益极小。`gallery --bench` 每帧全量重绘（11~18 ms/帧），属于真帧间隔工况。

**双缓冲的取舍与判据**（`include/st/shell/present_slots.hpp` 的 `PresentSlotRing`，纯逻辑有单测）：

| 判定 | 做法 | 错法的症状 |
|---|---|---|
| 选哪块 | 轮转的下一个；它在途则退而选任一空闲块 | 总写同一块 ⇒ 静默退化成单缓冲（不崩、只是每帧都在等） |
| 能覆写吗 | 只在收到它的完成事件之后（按事件里的 `shmseg` 认领，不按下标猜） | 无视在途标记 ⇒ **撕裂**（最贵的错） |
| 何时放弃 | 累计**从未**收到完成事件 ⇒ 降为单段 + 每帧排空 | 一次抖动就永久降级 ⇒ 双缓冲名存实亡；或永不降级 ⇒ 无保护覆写 |

`XSync` 回来后**必然**可以放开在途标记（它证明服务端处理完了全部请求，含读完段）——
这条与"是否收到完成事件"无关，所以降级判据用"累计是否见过"而不是"这次是否见到"。

**两块槽不需要各自持有完整帧**（这条曾做错过，代价是多写一整块画布）：
`XShmPutImage` 的语义是服务端在**处理该请求时**把段内容拷进自己的可绘制区，完成事件正是
"数据已被读走"的回执（`shmstr.h`：*after the image data has been read from the shared
memory segment*），此后服务端不再读该段；而屏幕上看到的是"历次送出去的区域叠加"。
所以槽里区域之外的旧像素**永远不会被送到服务端**，每帧只写本帧损坏区即可。
（Wayland 相反：`wl_buffer` 被合成器**持续持有**，每块缓冲都必须是完整帧——
那是 `platform_wayland.cpp` 的 `commit_frame` 注释记录的另一个事实。）

**协议侧为何分后端不同**（同一个 `set_present_region` 契约，两个后端解释不同）：

| 后端 | 局部上屏 | 理由 |
|---|---|---|
| X11 | **支持** | 双缓冲在本后端是"连续 `PutImage` 到同一可绘制区"，服务端每帧都把段内容拷走，没有"另一块缓冲停在旧内容"的问题 |
| Wayland | **不支持**（接受但忽略） | `wl_surface` 是**双缓冲**（交替 attach），每块都必须是完整帧——只重排当前 `target` 的损坏区会让另一块停在旧内容（交替提交时闪烁） |
| Win32 · GPU（DXGI） | **不支持**（接受但忽略） | swapchain 是 `DXGI_SWAP_EFFECT_DISCARD`，`Present` 之后后备缓冲内容**未定义**——局部拷贝会让未拷贝的区域变黑块（实测 NVIDIA L20-6Q）。要启用需先换保留型 swapchain（`FLIP_SEQUENTIAL`）并重做拷贝路径（FLIP 的后备缓冲只读） |
| Win32 · 软件（GDI） | 不适用 | `BitBlt` 整窗搬运，后端自己不做局部优化 |
| headless | 接受但忽略 | 写入离屏缓冲，无传输范围可言 |

> **同一份契约，不同后端能给的能力不同**：`set_present_region` 的文档明确写了
> “后端**可以忽略它**、不得当命令”。上面两行“不支持”正是在行使这个许可——
> 忽略只会慢，误用会**画错**（黑区/闪烁），所以宁可忽略。

**像素重排下沉到 `st::raster::simd::convert_rgba_to_xrgb_row`**：两个后端共用同一语义
（AVX2 / SSE2 / 标量三路，逐像素一致由 `tests/raster_simd_test.cpp` 钉住）——
“同一件事两份实现必然漂移”在这条路径上会表现为“两个后端的画面不一样”。

**手写 ABI 的两处实测钉点**（写错不崩，只是静默失效）：

| 项 | 值 | 抄错的表现 |
|---|---|---|
| `XShmCompletionEvent.shmseg` | 偏移 **48**（8 字节对齐，不紧接 44 的 `minor_code`） | 认不出自己那一块 ⇒ 永远"无槽可用" ⇒ 每帧排空（看起来能用，只是没变快） |
| `XShmSegmentInfo*` 给 `XShmCreateImage` | 必须是**槽内那个对象**（它存进 `XImage::obdata`，之后每次 `XShmPutImage` 跟着指针读段 ID） | 拷一份结构体后指向已销毁的局部对象 ⇒ 读到垃圾段 ID ⇒ 服务端 `BadShmSeg`，上屏**全部失败** |

**如实的能力边界**：`libXext` 缺 / 服务端未启用 MIT-SHM（如远程 X 转发）时，
`try_enable_shm` 如实记原因（`metrics.present_note` 可查）并完成回退到 `XPutImage`；
第二块段建不出来时降为单块 + 每帧排空（如实记原因）；服务端不回报完成事件时同样降级并
记原因；共享段中途建立失败时把段完整拆掉（不泄漏）。

**验证**：`tools/present_reverse_verify.py`（九条回退→变红→恢复，含双缓冲状态机五条）、
`tools/x11_double_buffer_check.py`（真窗口：`2/2 块` 生效 + 完成事件在回报 + 局部上屏生效 +
**交替局部上屏后再整屏重绘，服务器像素仍与帧缓冲一致**）、
`tests/shell_present_slots_test.cpp`（选槽/在途/降级判据的纯逻辑）、
`metrics.present_note` 报上屏路径、块数、完成事件数与上一帧实际送显面积
（“局部到底生效了没有”只能靠它回答）。

验证（三道，见 §8.5）：`tests/ui_title_bar_test.cpp`（判定纯函数 + 几何/命中/动作面/无宿主降级 +
窗框容器：内容槽/边缘条/附属槽 + **附属槽不触发窗口动作**两条：
`title_bar_accessory_slots_do_not_trigger_window_actions`、
`title_bar_trailing_slot_does_not_trigger_window_actions`，均做过逆向验证）；
`tools/title_bar_probe.py`（无头：类型/属性面/**动作如实拒绝**）；
`tools/gbcode_e2e.py` 第 23 组（无头真进程：双击菜单栏**不得**改窗口状态，单击仍能开面板）；
`tools/title_bar_win_check.py`（真窗口：去装饰建窗、**客户区 == 窗口矩形**、最大化 == 工作区、
三动作生效、`--decorations` 对照分支）；`tools/gallery_frame_shot.py`（示例换壳后取证：
标题栏/品牌/三控件/内容槽的几何与截图）。

Win32 后端的实现要点（**全部来自实际运行，不是读代码能看出来的**）：

| 点 | 教训 |
|---|---|
| 像素搬运要**重排通道** | 画布内部是 `0xRRGGBBAA`（预乘），GDI 的 32bpp DIB 是内存序 B,G,R,A——不重排就红蓝互换（表现为“截图色调不对”）。**怎么重排很坑**：这个变换其实是「每像素字节循环右移一位」`(p>>8)|(p<<24)`（不是 16 位交换，更不是四个字节任意重排）；旧实现拆 4 个通道再拼，3533×1921 要 **6.07 ms**，换成 64 位成对 + ×8 展开后 **2.97 ms（快 51%）**，逐字节等价由探针验证。也试过两条“干脆不重排”的路，都不可行——见 §4.6.4 |
| 事件序列要**发全** | 按钮激活在 `UiRoot::dispatch` 的 `Click` 分支；只发 Down/Up 会让按钮"有焦点、有按压效果，**点了没反应**"。对齐协议 `input.mouse{kind:"click"}` 的 Down→Up→**Click** |
| 双击的 `Click` **不许多发** | 一次物理双击的真实消息序列是 `LBUTTONDOWN, LBUTTONUP, **LBUTTONDBLCLK**, LBUTTONUP`——系统用 `DBLCLK` **代替**了第二次的 `DOWN`（不是额外多一条），所以 `DBLCLK` **只发 `DoubleClick`（`click_count=2`）、不再补发 `Click`**：第二次的 `Click` 由随后的第二个 `UP` 正常给出。旧实现在 `DBLCLK` 那一处**额外**补了一个，一次双击于是产生 **3 个 Click**（第一个 `UP` 一个 + `DBLCLK` 一个 + 第二个 `UP` 一个）。对 `Button` 无妨（重复激活只是多跑一次），但对 **toggle 语义**的控件是致命的：菜单栏“点一下开、再点一下关”，连点两下＝开了又关——用户看到的就是“点菜单秒退”。这类“一次手势几次计数”的账必须记在**后端**，不能让每个组件各自用标志位去猜（那样每新一个组件就再踩一次） |
| **DPI 感知必须声明** | 不声明 `SetProcessDpiAwarenessContext` 的话，系统会把我们的位图**再拉伸一次**（模糊 + 逻辑坐标与实际位图错位） |
| 缩放以**窗口实际 DPI** 为准 | 多显示器下 DPI 可能不同（`WM_DPICHANGED` 后重算） |
| 窗口尺寸归**应用**管 | `WM_SIZE` 只重建帧缓冲；应用在 `tick()` 里比对 `logical_size()` 同步视口——否则拖大窗口只看到左上角旧区域 |
| 关窗走**收尾路径** | `WM_CLOSE` 置 `close_requested()`，由应用主循环退出（进程内还有控制通道/脚本宿主要正常停止，不能直接 `exit`） |
| 拖动缩放**逐帧真重绘** | 拖动走的是系统模态循环，它**阻塞应用主循环**——不在窗口过程里同步重画，屏幕就只能停在旧帧。见 §4.6.1 |
| **去装饰窗口不会自动有外阴影** | DWM 只给“框架窗口”投影；把框架去掉，阴影也一并没了。这不是少一点装饰：窗口边缘与桌面糊成一片（用户原话“和其他窗口不区分、没有层次”）。修法 `DwmExtendFrameIntoClientArea(1px)` + 关掉随之而来的圆角/系统描边，详见 §4.6.3 |
| **量窗口尺寸前，量具进程自己要先 DPI 感知** | 否则 `GetWindowRect`/`GetClientRect` 返回的是**虚拟化**过的坐标（按系统缩放折算再取整）。实测 1.5x 下同一窗口被报成“窗口 2355×1281 / 客户区 2355×1280”，看着像客户区少了 1px 的真缺陷，实际是 3533×1921 物理像素换算的截断——差点去修一个不存在的问题 |

#### 4.6.1 拖动缩放的帧路径：为什么不能“拉伸贴满、松手再重建”

**用户现象**：“拖动边框缩放时内置高度或宽度被拉伸扭曲，只在拖动释放才重新渲染。”

**旧设计**（提交 `2f8f73d`，为治“拖动卡顿”）的取舍是：

| 时机 | 旧行为 |
|---|---|
| `WM_ENTERSIZEMOVE` 起 | `in_size_loop_ = true` |
| 拖动中 | `WM_SIZE` 只记尺寸；`framebuffer()` 里 `size_dirty_ && !in_size_loop_` **整段跳过重建** |
| 呈现 | 把**旧尺寸那一帧**交给 DXGI，由它非等比拉伸铺满新客户区 |
| `WM_EXITSIZEMOVE` | 按最终客户区重建一次，恢复 1:1 |

**实测（真鼠标拖边，`tools/live_resize_probe.py`，1920×1200 @1.5x，GPU）**：

| 量 | 旧 | 新 |
|---|---|---|
| 拖动 30 步里 `metrics.frames` 增量 | **0~2** | **30~32** |
| 「拖动中的画面」vs「同尺寸的正确渲染」`mean\|Δ\|` | 19.3（**21.8% 像素明显不同**，内容被横向拉了 ~1.16×） | **0.0（逐像素相同）** |
| 一次尺寸变化的重建开销（`last_frame − layout − paint − present`） | **~28.9 ms** | **1.3~2.4 ms** |
| 稳态整帧（拖动中每步要付的钱） | — | 1.3~3.6 ms（GPU）/ 12~32 ms（软件） |

**量法要点**（都是踩过的坑）：

- 抓“拖动中”的图必须**先把鼠标停住**再抓（`grab_stable`）——拖动是异步的，
  “先读矩形再抓屏”中间窗口还在长，比出来的是**尺寸不匹配**而不是渲染差异（实测靠这个
  脏数据得出过 `mean|Δ|=22.1` 的假阳性）。
- 比对必须**控制“尺寸相同”这一个变量**：拖动中那张的尺寸是 S_mid，而松手后窗口停在
  S_final——正确参照是“把窗口改成 S_mid、等它重绘完再抓”（程序化改尺寸，不用鼠标）。
- 抓的是**屏幕像素**（`GetDC(NULL)`），不是应用自己的截图接口：用户看的就是屏幕。
  脚本必须先声明 DPI 感知，否则拿到的矩形是虚拟化坐标、抓图直接错位。

**新设计的三笔成本拆解**（顺序即依赖）：

1. **渲染器选型只做一次**（`resolved_renderer_`）。旧实现在 `allocate_buffers` 里直接调
   `create_surface_for(…, renderer_)`，`renderer_ == "auto"` ⇒ **每次尺寸变化都重跑
   “建两块探测画布 + 各跑 3 轮负载”**。同一进程同一设备下“谁更快”不会变，
   重复测只是白花时间（还堵在拖动路径上）。选型理由（`auto 实测（…）`）同样只由首次决定，
   否则 `metrics.renderer_note` 会退化成一句无法复现的选择说明。
2. **画布走 `Surface::resize`**（原地换缓冲）：保留设备/上下文/字形遮罩/渐变 ramp/路径遮罩
   缓存与 swapchain 对象，只重建目标纹理/回读缓冲/裁剪栈；软件侧只重开像素缓冲、
   **保留阴影遮罩缓存**（那些遮罩只取决于几何参数，与画布尺寸无关）。
3. **交换链走 `ResizeBuffers`**（不重建 swapchain，不会闪一下）；DIB **惰性重建**
   （GPU 路径根本不碰它，而它是一块画布大小的内存：1900×1200 ≈ 9 MiB）。

**两个必须的护栏**（都是实测踩出来的）：

- **重入保护**：重绘里会 `framebuffer()`/`present()`，而它们又会 `pump_messages()` 并可能
  再次进入 `WM_SIZE`——没有标志就是无限递归（表现为拖动时直接栈溢出崩掉）。
- **重绘期间禁止 `pump_messages`**（`suppress_pump_`）：`PeekMessage(PM_REMOVE)` 取的是
  **本线程整个消息队列**，会把系统缩放手势赖以跟踪鼠标的 `WM_MOUSEMOVE` 一并抽走。
  症状极其隐蔽：帧渲染了 31 次（说明重绘钩子在跑），但**窗口尺寸一动不动**（手势被饿死）。
  重绘只需“重建 + 画 + 送显”，系统会把 `WM_SIZE`/`WM_PAINT` 直接派发进来。

**视口对齐**：`render_frame()` 入口就把 `UiRoot` 视口同步到 `backend->logical_size()`。
拖动期间主循环不转，`tick()` 里那条同步**没机会执行**——布局会按旧视口排、画进新尺寸的画布
（表现为“右边/下边一片空”）；放在 `render_frame` 入口还保证了“重建与重绘在同一帧内
使用一致的尺寸”，不会出现“画在旧画布、present 新画布”的错位。

**兜底**：`Presenter::present` 在画布与后备缓冲尺寸不一致时**如实报错**（回退 GDI blit），
不再让 DXGI 默默拉伸——那种情况下“拉伸一帧”比“黑一帧”更难排查（用户看到的是整个界面变形，
而不是一块空白）。

**回归防线**（`tools/resize_regression_check.py`）：空闲 3 秒帧数增量为 0（改造不能让
常态运行变得爱重绘）、最大化后画布 == 窗口且布局跟着长、程序化 `SetWindowPos` 后
画布尺寸正确、关窗走收尾路径。

验证（平台后端**必须实际跑窗口**才算验证）：`python3 tools/st_win_check.py` —— wine + Xvfb 下启动
真实 exe，断言后端/视口，**真实鼠标点击**、**真实键盘输入**、窗口缩放跟随、优雅退出，并留截图。

#### 4.6.3 窗口外阴影：去装饰拿走了什么，怎么补回来（2026-11-01）

**用户现象**：「霜天桌面窗口没有绘制外边框阴影，导致和其他窗口不区分，没有层次。」

**真因**：DWM（桌面窗口管理器）只给**框架窗口**投影。`CONVENTIONS.md` §10 第 7 条 要求窗框
一律自绘，于是建窗用的是 `WS_POPUP` + `WM_NCCALCSIZE` 返回 0（客户区 = 整窗）——
系统眼里这就成了一个“没有框架的弹窗”，**阴影连同框架一起没丢了**。
它不报错、不影响任何已有断言，只表现为“窗口和桌面糊成一片”。

**实测（可控背景下逐像素，`tools/window_shadow_scheme_probe.cpp`）**：窗口外 1..14px
的“变暗量”（基线 − 实测，正数 = 被阴影压暗）。

| 候选方案 | 窗外阴影峰值 | 客户区 | 副作用 |
|---|---|---|---|
| A 现状（`WS_POPUP`+`WS_THICKFRAME`） | **0.0** | 340×240 不变 | — |
| B `DwmExtendFrameIntoClientArea(1px)` | **19.8**，1px→14px 平滑衰减到 5.6 | 340×240 不变 | 四角被裁为圆角、窗内多 1px 系统描边 |
| C B + `DWMWA_WINDOW_CORNER_PREFERENCE=1` | 19.8 | 不变 | 仍有系统描边（Δ33） |
| **D B + 关圆角 + `DWMWA_BORDER_COLOR=NONE`** | **19.8** | **不变** | **无**（角点/边缘 Δ ≤ 4.9 ≈ 背景噪声） |
| E `DWMWA_BORDER_COLOR` 单独（只描边） | 0.0 | 不变 | 无（但不解决层次） |
| F `CS_DROPSHADOW` 窗口类 | 14.2（但只顶 4px） | 不变 | 硬边、不带动态变化 |

采纳 **D**。`DWMWA_WINDOW_CORNER_PREFERENCE`(33) / `DWMWA_BORDER_COLOR`(34) 是 Win11 属性，
mingw 头里没有，按 SDK 数值写死；三个调用任一失败都**不致命**（远程会话/无合成环境
本就无阴影），只记日志——但必须记，否则“这台机器为何没阴影”又要重新猜。

**不可缩放窗口的陷阱**：`options.resizable = false` 的窗口本来不带 `WS_THICKFRAME`，
实测即使三个属性全设，**阴影仍是 0.0**（`tools/window_shadow_style_probe.cpp`：
仅 `WS_POPUP` 0.0 / `+WS_BORDER` 0.0 / `+WS_DLGFRAME` 0.0 / `+WS_CAPTION` 18.7 但客户区
被吃掉 46px / `+WS_THICKFRAME` 19.8 且客户区不变）。所以不可缩放的窗口也得带
`WS_THICKFRAME`，再用 `WM_GETMINMAXINFO` 把 `min == max` 锁死固定尺寸（实测：锁死后
边缘命中仍为 `HTCLIENT`、强行 `SetWindowPos` 尺寸不变、阴影 14.2 照旧）。

**验证（三道，均对真实窗口）**：

| 层 | 判据 |
|---|---|
| `tools/window_shadow_live_probe.cpp` | 把真窗口挪到纯色背板上，量窗外 1..14px 的变暗剖面 + 上屏校验 + 窗内 1..2px 无系统描边。实测：阴影 14.2/12.7，单调衰减，描边 Δ3.3 |
| `tools/title_bar_win_check.py`（新增一步） | 真窗口用例里直接断言“窗外有阴影”（CTYPES 调 GDI 取像素）；同时修了量具自身的 DPI 感知（否则坐标被虚拟化） |
| A/B 逆向验证 | 把 `window_shadow` 关掉重跑：阴影读数 **0.0**；打开：**14.2** —— 证明读数确实来自这一处改动，不是背景纹理 |

**同时修掉的一处量具缺陷**：`tools/title_bar_win_check.py` 原先未声明 DPI 感知，
在 1.5x 下把 3533×1921 的窗口报成 2355×1281 / 客户区 2355×1280，**看着像客户区少了 1px**
的真缺陷（上面“客户区 == 窗口矩形”那条断言因此永久变红）。声明 DPI 感知后读数回到
3533/3533、差 0——量具不先对齐 DPI 口径，得到的“缺陷”可能是自己造的。

#### 4.6.5 窗框纯自绘：外围阴影与圆角（2026-11-05，**取代 §4.6.3 的 DWM 方案**）

**用户现象**：「霜天桌面窗口有未激活的灰色边框」；同时要求「不要 thickframe，改为纯自绘，
包括外围阴影和窗口圆角，最大化时不要绘制这些，注意性能」。

**真因**（`tools/window_frame_nc_probe.cpp` 逐变体，Win11 26200）：
`DefWindowProc(WM_NCACTIVATE)` 会按 `WS_THICKFRAME` 画「未激活边框」，而自绘窗框用
`WM_NCCALCSIZE` 返回 0 把客户区扩成整窗——于是那圈边框**正好画在客户区里**，盖掉外圈
约 10px 的应用像素。它与 DWM 属性（圆角/描边/`NCRENDERING_POLICY`）、`WS_EX_LAYERED`、
是否 TOPMOST **全无关**；只有「不归零 `WM_NCCALCSIZE`」时才不出现，但那条路会吃掉一圈客户区。

| 变体（失焦时窗内的带） | 实测 |
|---|---|
| 默认（`WM_NCACTIVATE` 交给 `DefWindowProc`） | **10px** |
| **`DefWindowProc(WM_NCACTIVATE, lParam = -1)` 后返回 TRUE** | **0px** ← 采纳 |
| `WM_NCPAINT` 里 `return 0` | 10px（拦不住，它根本不走 NC 绘制） |
| `DWMWA_NCRENDERING_POLICY=DISABLED` | 10px（拦不住） |
| `WM_NCCALCSIZE` 不归零 | 0px，但客户区 380×280 / 窗口 400×300（放弃自绘窗框） |

**修法**：`lParam = -1` 的含义就是「只更新激活状态、**不重画**非客户区」。两件事都要，
不能省：直接 `return TRUE` 而不调默认实现会让激活状态位不更新；直接 `return FALSE` 会让
系统认为框架状态没改完。成本：**零**（不再让系统画那 10px）。

**外围阴影与圆角改为纯自绘**（用户明确要求「不要 thickframe」）。

| 项 | 做法 | 理由 |
|---|---|---|
| 几何/位图生成 | `st/shell/window_chrome.hpp` 的纯函数（`ring_layout` / `build_ring_pixels` / `corner_radius_physical`） | 平台层只搬像素；几何是可测的设计参数，三平台将来共用 |
| 外围阴影 | **独立的分层窗口**（`WS_EX_LAYERED\|TRANSPARENT\|NOACTIVATE\|TOOLWINDOW`）画一圈**预乘 BGRA** 环形位图，位置永远贴主窗后面 | 主窗的呈现通道（`BitBlt`/swapchain）一行不用改；逐帧零成本 |
| 圆角 | 主窗 `SetWindowRgn(CreateRoundRectRgn)` | 系统只做裁剪，不画任何东西 |
| 最大化/还原 | 影子层 `SW_HIDE` + `SetWindowRgn(nullptr)` | 用户明确要求；且最大化时阴影落在屏幕外、圆角会露桌面色 |
| 几何缓存 | `chrome_signature_`（宽/高/半径/margin）相同就**不重建** | 拖动时每帧都会调 `update_window_chrome`，但只有尺寸真变才重新生成位图 |

**性能（当时用 `tools/window_chrome_cost_probe.cpp` 量，可复算；该探针与 `window_chrome.*` 已随窗口边框重写一并移除）**：

| 规模 | 旧（全图逐像素 + 27 MiB assign） | **现（只写环、缓冲复用）** |
|---|---|---|
| 1280×800 @1.0x | 3.4 ms | **0.65 ms** |
| 1600×1000 @1.0x | 11.4 ms | **0.81 ms** |
| 2560×1400 @1.5x | — | **1.8 ms** |
| 3533×1921 @1.5x（4K） | **20.6 ms** | **2.5 ms** |

三个关键优化（缺一个就回到 20 ms 量级）：
① **SDF 可分离**——`qx` 只依赖 x、`qy` 只依赖 y，先各算一遍一维数组，逐像素只剩 3 次浮点；
② **整段跳过**——某行竖直方向已在窗口内时，只有左右两侧（`margin + radius + 1` 列）
   可能是阴影，中间整段 `continue`（4K 下这一条就值 8 倍）；
③ **缓冲复用**——DIB 像素地址只在尺寸变化时重建，重建时只让 `build_ring_pixels` 往已有
   像素里写环（不再每次 `assign` 27 MiB + `memcpy`）。

逐帧开销（几何不变）：**0.00000 ms**（只算一次布局 + 一次整数签名比较）。

**`thickframe` 仍然保留**，但只为交互、不再为阴影：实测去掉它后 `WM_NCHITTEST` 回的
`HT*` 码**仍能让系统拖动/缩放**，但 **Aero Snap（拖到屏幕边缘铺满半屏）失效**
（窗口停在 -200 位置、宽度不变）。所以保留 `WS_THICKFRAME`，
外观一侧完全由自绘负责（系统那圈 NC 绘制已被 `WM_NCACTIVATE` 挡掉）。

**验证三道**：

| 层 | 判据 | 实测 |
|---|---|---|
| `tests/shell_window_chrome_test.cpp`（7 用例，已随 `window_chrome.*` 移除） | 窗口内部不画、窗外单调衰减、最大化整张空、圆角随 DPI 缩放并夹取、阴影可关、SDF 符号 | 全绿（含**逆向验证**：3 处回退全变红） |
| `tools/window_chrome_measure.py`（真窗口） | 四边 16px 与画布一致；角上有像素被让出；窗外阴影剖面单调；最大化后 `GetWindowRgn` 无区域且影子层隐藏 | 四边 **0 处**不一致；圆角让出 **59** 像素；阴影 **190→244** 单调；最大化 `GetWindowRgn=0` |
| `tools/window_unfocused_frame_check.py` | **失焦态**下窗缘仍是应用像素（用户报的就是失焦） | 四边 16px 各 **0 处**不一致 |

#### 4.6.4 上屏前的通道重排：为什么换不了、只能写快（2026-11-01）

**背景**：软件腿上屏前要把画布 `0xRRGGBBAA` 重排成 DIB 的 `0xAARRGGBB`。
3533×1921（6.8 Mpx / 27 MB）上这笔开销与 `memcpy` 对比就能看出浪费：

| 写法 | median | 每像素 |
|---|---|---|
| 逐通道拆掩码再拼（旧） | 6.07 ms | 0.89 ns/px |
| 纯 `memcpy`（理论下限） | 1.71 ms | 0.25 ns/px |

**先试两条“干脆不重排”的路，都堵死**：

1. **让 GDI 自己按掩码解读**（`CreateDIBSection` 用 `BI_BITFIELDS`）。
   通道**是对的**（不对称色 `0x12345600` 读回 `RGB(18,52,86)`，逐项校验通过），
   但它的 `BitBlt` 从 **0.245 ms 涨到 14.4 ms**（58 倍）——GDI 在 blit 内部
   逐像素重打包，省下的全还回去还倒赔。再省一次也没用：这是把“CPU 重排”换成
   “GDI 重排”，代价更大。
2. **改画布内部格式为 BGRA**：会动到绘制/合成/后端三层的字节序假设（`canvas.hpp`、
   软件光检、D3D11 纹理上传、截图导出都比对过 `0xRRGGBBAA`），风险远大于 3 ms。

**所以只能把这一趋写快。关键是要先把变换认对**：

```
(R,G,B,A) → (A,R,G,B)   即 (p >> 8) | (p << 24)     // 字节循环右移一位
```

⚠ 这里曾连错两次，两次都是“从观察反推变换”而没有手算验证：
- 第一版以为是「16 位高低互换」`(p<<16)|(p>>16)` → 实际得 `0x33441122`，期望 `0x44112233`；
- 第二版掩码也没对。最终用一个**逐字节穷举的校验脚本**（写已知色、读回比对）才钉住。
教训：位运算变换必须有**逐字节等价断言**才能落地（下面四种写法都跑了）。

**四种写法的实测**（`tools/channel_swap_probe.cpp`，均逐字节一致）：

| 写法 | median | 每像素 |
|---|---|---|
| A 现状：逐通道拆拼 | 6.07 ms | 0.89 ns/px |
| B 64 位装 2 像素成对 | 4.25 ms | 0.63 ns/px |
| **C 64 位 + ×8 展开（已采用）** | **2.97 ms** | **0.44 ns/px** |
| D 逐字节下标重排 | 6.86 ms | 1.01 ns/px |

C 距离 `memcpy` 下限（1.71）只差 1.26 ms，主要差在“读+算+写”比“读+写”多一趋。
D 反而**更慢**：逐字节下标阻止了编译器合成 SIMD shuffle。

**端到端证实**（`tools/blit_cost_compare.cpp`，复刻真实 `blit()` 两段 + 真 `BitBlt`）：

| 路径 | 每帧 |
|---|---|
| 旧写法 + BitBlt | 6.56 ms |
| **新写法 + BitBlt** | **3.48 ms（省 3.08 ms，47%）** |

**回归护栏**（这道改动唯一的可见风险是“通道顺序搞错 → 颜色异常”）：
拿改动前后的窗口截图做**逐像素比对**，窗口内容区 **587,776 像素差异 0**。
（外围像素有 ±1~10 的差异，那是阴影渐变带，不是内容。）
验证脚本：`tools/channel_swap_probe.cpp`（4 种写法等价）+ `tools/blit_cost_compare.cpp`（端到端）+ 截图逐像素比对。

### 4.7 gpu
```cpp
namespace st::gpu {
struct Capabilities { std::string api; std::string device; bool available; };
Result<Capabilities> probe();                       // dlopen 探测（vulkan → gl → 无）
class Compositor {                                  // UI 图层 → GPU 合成
 public:
  static Result<std::unique_ptr<Compositor>> create();
  virtual void submit(const raster::Canvas&, ...) = 0;
};
}
```
本期定位：**可选合成加速**。软件路径永远是语义基准；`metrics.backend` 如实上报 `software` / `vulkan` / `gl`。

### 4.8 control（TCP 控制通道）
见 §6 协议规范。服务端在 `App` 启动时按 `--st-control-port`（0 = 自动分配并写入 `--st-control-file`）监听；只监听回环地址（`127.0.0.1`）由默认策略保证安全（`--control-bind` 可改，需显式）。

#### 4.8.1 响应延迟：控制通道不能被帧节拍量化

**问题**（实测）：写操作的 p50 是 **15.8 ms**，而读操作只有 **4.1 ms**——差值恰好
是“帧节拍 − 距上次命令的间隔”：间隔 0ms → 15.7ms、2ms → 13.8ms、8ms → 8.5ms、
16ms → 3.8ms、100ms → 2.4ms。即 **连续操作**（改状态→看图→再改，正是 AI 驱动开发的常见形态）
几乎每次都白等一拍，每次 ~12ms。

**根因**：主循环 `tick()` 的次序是 `render_frame() → server->poll() → pace_loop()`，
而 `pace_loop` 在“有活干”时会睡到帧预算余量（~16ms）、空闲时睡 4ms——两种都是
**盲睡**：命令在睡眠期间到达，只能等睡醒后才被处理。服务端 handler 本身只有 30–100 µs。

**修法**：把**控制通道的句柄交给内核等**（`platform::wait_any_readable`，一次
`poll`/`WSAPoll` 覆盖监听套接字 + 所有已连接客户端），超时上限保留原时长。

| case | 修复前 | 修复后 |
|---|---|---|
| `ping` | 4.10 ms | **0.06 ms** |
| `get` | 4.14 ms | **0.11 ms** |
| `find` | 4.15 ms | **0.16 ms** |
| `set` / `invoke` | 15.8 ms | **3.8–5.2 ms**（剩下的是真正绘制那一帧） |

两个容易踩空的点，都写在代码注释里：
- **必须等客户端套接字，不能只等监听套接字**——新请求走的是**已接受的那个连接**（改了只等 listener 的版本，延迟纹丝不动）。
- **挂起 `wait` 的连接要挡后续请求**（它们不构成“新条件”），但门必须**只盖住等待期**：
  忘了在等待结束（满足/超时）时清标志，这条连接以后每次调用都被拒——实测：等完之后连 `get` 都失败。

#### 4.8.2 为 AI 调用方优化的原语

| 原语 | 解决的问题 |
|---|---|
| `input.mouse{id}` | 按 **id** 点击/移动（服务端算 `bounds` 中心）。无此路径时调用方要先 `find` 拿 bounds 再自己算中心，而 `find` 连**不可见**元素也返回（本会话实测因此点空两次）。找不到 / 未布局 / 不可见 → **明确拒绝**，不默默点到别处 |
| `find` 结果带 `visible`/`enabled` | 同上——拿到一条记录就想去点/改之前，先能看出它在不在屏上 |
| `invoke` 回带 `state` | 动作之后几乎总要看“变成什么了”。只回 `handled` 就得再发一次 `get`，每个动作多一次往返 |
| `wait{for:"property", selector, property, value}` | 真实开发里绝大多数等待是“某元素的某属性变成期望值”。旧的 `text` 条件要把**整棵语义树**拼一遍且只能匹配文本子串——属性是数字/布尔/复合值时根本表达不了。新条件只查命中元素，代价与元素数无关 |
| 列表类**通用视口契约** | `rows`/`items`/`lines`（总数）+ `first_visible*`（首可见）+ `visible_rows`/`visible_items`/`visible_lines`（视口容量）+ `scroll`。四个量回答同一类问题：**用户现在看得到哪一块**——这是 AI 驱动界面时最常做的判断（“跳过去了吗”“列表多长”“还要不要再滚”），而之前这些组件**完全没有属性面**，只能靠截图猜 |

> **口径**：不可断言的效果 = 不可复用。列表类组件补齐属性面，不是为了好看，
> 而是把“看起来对”变成“量出来对”。

### 4.9 pkg（stpm）
见 §7。

### 4.9b media（音频：编解码 / 合成 / 播放）

音频此前是框架的**硬缺口**：任何"要出声"的应用（曲谱播放、提示音、语音合成播放、
游戏音效）只能自己写平台分支，直接违反 §10 第 1 条（系统头只能出现在 `platform_*`），
实际后果是"想出声的应用都是单平台"。这三层按职责切开：

| 层 | 头文件 | 职责 | 是否碰设备 |
|---|---|---|---|
| 编解码 | `st/codec/wav.hpp` | PCM ⇄ WAV 字节（Int16/Int24/Float32，平面缓冲） | 否（纯计算） |
| 合成 | `st/media/synth.hpp` | 音符 → PCM（音色 / ADSR 包络 / 节拍器 / 软限幅） | 否（纯计算，可单测） |
| 播放 | `st/media/audio_output.hpp` | 把一段 PCM 送到声卡（`winmm` / `aplay` / `afplay`） | 是 |

#### 4.9b.1 为什么合成与播放必须分开

音乐的全部复杂度（音色、包络、混响、调度）都在合成层，而播放器只做"搬运"。
这样换来三件事：音频可以**离线**生成（导出视频音轨、预渲染、波形图）；可以**单测**
（给一段音符断言峰值/时长/静音窗口，见 `tests/media_synth_test.cpp`）；
**试听与导出走同一条合成路径**（否则"试听和成品不一样"是必然的）。

#### 4.9b.2 播放后端：运行时探测，缺失如实降级

| 平台 | 首选 | 回退 |
|---|---|---|
| Windows | `winmm` 的 `waveOut*`（经 `LoadLibrary` **可选加载**） | 无（`available()==false`） |
| Linux | 外部命令 `aplay` / `paplay` / `ffplay`（子进程喂 stdin） | 无 |
| macOS | 外部命令 `afplay` | 无 |

**Linux 不用 ALSA/PulseAudio 直连**的理由与 `platform_tls_openssl` / X11 同源：目标机
常常有运行库而无 `-dev` 头（容器里的最小安装就是），编译期依赖会让"连无头都编不出来"。
取舍与 `st::ext::VideoDecoder` 对 ffmpeg 的选择一致：**能出声**远比低延迟重要，
低延迟需求将来可以补一个真正的 ALSA 后端（接口面已隔离）。

Windows 走 `LoadLibrary("winmm.dll")` 而不静态链接：没有音频设备的服务器上，
静态依赖会在**模块加载期**就失败，而这里要的是"探测不到就降级"。

#### 4.9b.3 量化规则（三条会听出差别的约定）

- `[-1,1]` 映射到整型量程的**正半区**，越界**夹取**（回绕会变成反相爆音）；
- 取整用四舍五入（截断引入半 LSB 的系统性直流偏移）；
- 浮动格式**原样写**（不夹取：母带处理要保持过冲信息）。

### 4.9c ext：视频编码（`st/ext/video_encoder.hpp`）

与 `VideoDecoder` 走相反方向，取舍也相反：

| | `VideoDecoder` | `VideoEncoder` |
|---|---|---|
| 用途 | 素材查看与预处理（抽帧、读元信息） | 出片（帧序列 → mp4） |
| 形态 | 每帧一次进程（换取"任何一帧失败不影响下一帧"） | **一条常驻管道**（换取吞吐） |

绕开 PNG 中转直送原始 RGBA 到 ffmpeg stdin：省掉 zlib 压缩（1080p 约 40~60ms/帧）、
写盘、以及 ffmpeg 再读回来解码。实测（裁云 450 帧）总时长差 3~4 倍。

三条实测得来的硬约束（都写在实现里）：

1. **`merge_stderr` 必须开，且要有后台线程抽干 stderr**——ffmpeg 的日志量不小，
   stderr 管道写满后 ffmpeg 会阻塞在写日志上，连带不再消费 stdin，
   调用方的 `write_frame` 就**永久阻塞**（实测导出到 849 帧整条链卡死）。
2. **`finish()` 必须先 `close_write()` 再 `finish()`**，否则 ffmpeg 一直等输入。
3. **宽高必须为偶数**：h264 的 4:2:0 色度子采样要求；为奇数时 ffmpeg 会自己裁掉
   一行/列，输出尺寸与调用方以为的不一致（字幕/叠加层会错位）——所以在这里直接拒绝。

### 4.10 net（TCP / HTTP / WS / TLS）

网络层是一组**零第三方依赖的自研实现**，分层清晰、客户端与服务端对称：

| 层次 | 头文件 | 客户端 | 服务端 |
|---|---|---|---|
| TCP | `st/core/net.hpp` | `connect_tcp` | `TcpListener::bind` / `accept` / `accept_for` |
| TLS | `st/net/tls.hpp` | `TlsStream::connect` | ——（只做出站，见下） |
| HTTP | `st/net/http.hpp` / `http_server.hpp` | `HttpClient` | `HttpServer` + `HttpRequestParser` |
| WebSocket | `st/net/ws.hpp` / `ws_server.hpp` | `WsSession(client=true)` | `accept_handshake` → `ServerSession` |

#### 4.10.1 平台 TLS 是「运行时可选」，不是编译期依赖

- **Windows**：Schannel（系统自带，零依赖）
- **POSIX**：运行时 `dlopen` OpenSSL——不链接、找不到时 `connect` 明确报错并给替代方案

这条口径来自 CONVENTIONS §1「系统能力一律运行时 dlopen」：目标机常常有运行库而无 `-dev` 头文件，
编译期依赖会让「连无头都编不出来」。

#### 4.10.2 服务端为什么是「一连接一请求一响应」（2026-11-28 落地）

补服务端时有意**只做最小面**：`HttpServer` 不做线程池、路由表、中间件、keep-alive 连接池、HTTP/2。

理由：这三样东西方向都是「框架」，而库应当只提供**可组合的积木**：

| 想要 | 本层的给法 | 而不是 |
|---|---|---|
| 并发 | 调用方起线程，每线程一个 listener/连接 | 内建线程池（锁策略、背压、关停顺序全得替用户决定）|
| 路由 | handler 里按 `request.path` 自己分 | 路由表 DSL（表达力永远不够，还得学）|
| 长连接 | 不做（响应固定 `Connection: close`）| 连接池 + 超时淘汰 + 分片状态机（HTTP/1.1 复用是一整章坑）|

**`accept_for` 是服务端循环的唯一必需品**：原 `accept()` 在内部 would-block 时死等 500 ms 一轮，
没有连接时把线程按在那里、连「该退出了」都看不见。有了带超时的接受，循环可以写成
`while (!stop) if (auto s = listener.accept_for(200)) serve(*s);` ——每 200 ms 回手一次。

#### 4.10.3 请求解析器与响应解析器「同构」

`HttpRequestParser` / `HttpResponseParser` 是同一套状态机的两个方向，差别只有两处：

- 首行：`METHOD path HTTP/1.x` vs `HTTP/1.x status reason`；
- **体定界**：响应对「无 Content-Length 且非 chunked」是**读到连接关闭**；
  请求方向则**必须是「无体」**——否则服务端会把连接挂到对端超时（RFC 7230 §3.3.3）。

后者是同类实现最常翻的一条，用例 `net_http_request_parser_rejects_garbage` 钉住。

复用带来的好处不止于省代码：WS 服务端握手就是一段 HTTP Upgrade 请求，`accept_handshake`
直接吃 `HttpRequestParser`，白得一份经过测试的解析器。

#### 4.10.4 WS 握手后「多读到的字节」绝不能丢

客户端可能把 **Upgrade 与首帧一起**发来（HTTP 与 WS 共用一条 TCP 连接，内核不保证按
调用方的 write 边界交付）。握手读走整段时，`\r\n\r\n` 之后剩下的字节是**帧流的第一段**——
丢掉它解码器就从帧中间开始，长度字段/掩码全错位，从此再也解不出任何消息。

实测症状极具欺骗性（`apps/xiangqi` 踩过）：连接显示正常、可读计数在涨、处理条数永远是 0。

落地：`TcpStreamAdapter::preload()` 把剩余字节预置给会话，`accept_handshake` 负责传。

#### 4.10.5 流适配器：错误模型不能向下对齐

`WsSession::Stream` 的读面用 `int`（-1 = 读不到/出错），而 `TcpStream::read_some` 返回
`Result<size_t>`（错误可携带原因）。

选择是**在适配器里做转换**而不是改协议层的签名：把「可携带原因的错误」压成 -1 是**倒退**
（丢了归因能力），而协议层不该被传输层错误模型牵连。适配器也就是 `TcpStreamAdapter`，
客户端与服务端共用（原先是 `apps/xiangqi/main.cpp` 的私有类，现已收编进框架）。

配套一个必须分开的量：`read_some` 返 -1 有**两种**语义——「这次没数据」（慢客户端、非阻塞空读）
与「已经断了」。适配器用 `eof()` 显式区分，主循环才能决定「继续等」还是「收尾关连接」。

#### 4.10.6 TLS 客户端：一次「从没验证过」的补测与六个真缺陷（2026-11-28）

**触发点**：用户问「https 客户端验证过吗」。当时的诚实回答是**没有**——
`tests/net_*_test.cpp` 全部走本机明文回环（这是对的：CONVENTIONS §7 不许用例依赖外网），
而它**证明不了 TLS 那条腿**。于是写了 `tools/tls_https_probe.cpp`（要外网，故不入 `tests/`）。

第一次跑：**`platform_available()` 返回 true，但所有握手全部失败**。逐层追下去，
挖出六个独立缺陷——每一个都能单独让 HTTPS 不可用，而且**都不会被本机回环测试暴露**。

| # | 缺陷 | 症状 | 根因 |
|---|---|---|---|
| 1 | 握手循环开局先读 | 挂死 92 s / “握手期间连接断开” | `need_read` 初值 `true`，第一回合就去 `read_some`，而 **ClientHello 还没发** |
| 2 | `pfContextAttr` 传 `nullptr` | 函数一进去就 `0xC0000005` | MSDN 说可选，**Schannel 实现无条件写回** |
| 3 | `SECBUFFER_EXTRA.pvBuffer` 当非空用 | 随机崩（堆栈指向库内部） | 库可能给**空指针**而 `cbBuffer` 非零；`base + n` 是空指针算术（UB） |
| 4 | `SEC_I_CONTINUE_NEEDED` 后不清/不读 | 服务端 RST（winsock 10054） | `keep >= input.size()` 时既没清空也没读新数据 → 下一轮**重发同一份**握手字节 |
| 5 | `ISC_REQ_ALLOCATE_MEMORY` + 自备缓冲 | 崩溃/泄漏二选一 | 该标志要求用 `FreeContextBuffer` 释放库分配的内存；改用调用方缓冲就不该带它 |
| 6 | 明文/密文队列混用 | 小响应（≤1000 B）全绿、16 KB 就解密失败 | 响应方向可解出**多条**记录（明文要排队）而短尾又是**密文**（要拼接）；两者塞同一个 `vector` |

**为什么这六条能同时存在**：`platform_available()` 只看「凭据能不能建」——它能建成功的
情况下，握手代码写得再错也报“可用”。而本机回环用例压根不碰 TLS，于是**没有一条用例
能失败**。这是一个典型的「测试覆盖≠能力覆盖」：测了协议解析、测了帧编解码、测了 WS 会话，
却没测**把这三样接在真 TLS 上的那一刻**。

**修复后的验证口径**（可复跑）：

```
st build tls_probe --profile dev
./build/dev/bin/tls_probe.exe      # 13 项：裸握手/协议版本/证书/HTTP over TLS/https GET/
                                    #       大响应 16 KB/WSS 回环
```

实测：连跑 10 次 0 失败（含 16000 字节二进制响应，逼出多记录与半记录两条路径）。

**顺带纠正一处“假正确”**：`negotiated_protocol()` 原来只看 `SP_PROT_TLS1_3_SERVER`，
而 **MinGW 的 `schannel.h` 没有这个宏**——于是 TLS 1.3 连接报成笼统的 `"TLS"`。
现在按 `dwProtocol` 位掩码先判高版本，且补上 1.3 的位值。

**教训（写进代码注释与本节，不依赖记忆）**：

- 第三方安全 API 的「可选参数」不能信 MSDN 的字面——传空指针前先想「它会不会无条件写回」。
- 与 SSPI/Schannel 交互时，**缓冲区与长度都必须是调用方的**，并且**边界自检**
  （库回写超长就是越界读）。
- 「随机崩、崩点漂移、堆栈指不进自己代码」几乎总是指向**空指针算术**或**自赋值迭代器**，
  而不是某个业务逻辑写错；本次两条都命中了。
- 本机回环能测协议，测不了**传输层正确性**；凡“我声称支持 TLS”的能力，就得有一条
  真连外网的探针，哪怕它不能进 `tests/`。


## 5. 设计系统（token）

**品牌意象**：**亚克力黑白**（与歌白同名主题同源）——近中性而略偏冷的层叠表面，
层次靠**表面阶梯 + 描边 + 内高光 + 柔和阴影**表达，而不是靠高饱和品牌色。
亮色为「白色亚克力」（近白面板叠在冷灰底上），暗色为「黑色亚克力」（近黑面板逐级抬升）。

> **霜天现在也有“毛玻璃”了**（`Surface::blur_region`，软件 + GPU 双后端）：
> 它模糊的是弹层**背后已绘的像素**，与 CSS `backdrop-filter: blur()` 同口径。
> 当前消费方是弹层（菜单/对话框/命令面板/气泡），参数是
> `Metrics::overlay_blur_radius` + `overlay_blur_tint`（两者都可经主题 JSON 覆盖）。
>
> **2026-11-15 起还有元素级背板毛玻璃**：`Style::backdrop_blur` / `backdrop_tint`，
> 任意元素可声明（工具栏/Dock/玻璃卡片），`Element::paint_box` 在底色之前接线。
> GPU 腿实测全窗 0.69ms（`gpu_blur_cost_test`，比软件腿快约 107 倍）——常驻
> 面板开玻璃在 GPU 路径上成立；软件腿（无头/CI）由 `supports_blur()` 判定
> 自动降级实色底。回归：`ui_backdrop_blur_test.cpp`。
>
> **同日再有「液态玻璃」折射**：`Style::backdrop_refraction`（边缘位移量，
> 逻辑像素）+ `backdrop_dispersion`（色散，无量纲）——`Surface::refract_region`
> 在毛玻璃之上叠「圆角 SDF 法线位移采样 + R/B 通道错位」，玻璃边缘把外侧
> 背景吸入并弯折（透镜畸变 + 彩虹色缘）。GPU 腿专属（D3D11 单 pass，与
> blur 同量级）；拷贝阶段**外扩**（模糊半径+位移+边缘带），采样经 `g_uv`
> 映射进外扩纹理，否则外侧背景永远来不了。能力位 `supports_refraction()`
> 缺省 false，软件腿退普通毛玻璃。回归：`gpu_refraction_test.cpp`。
>
> **离屏目标复用（2026-11-27 起）把“纹理尺寸 == 区域尺寸”这条隐含前提暴露了**：
> `acquire_color_targets` 为消除泄漏改成跨调用复用、只增不减，于是玻璃区域比
> 纹理小时，`blur_region` / `refract_region` 里所有采样与贴回的 uv 都**必须按
> 子矩形**（`g_uv`）算——按整张纹理解释会把内容拉伸、采到未写区域（实测：
> 气泡上一块死色竖带、菜单切换后整块发灰）。
>
> 而且**光换基准不够**：模糊核会把采样点推出子矩形（`base + step * i`），
> 而子矩形外是**本次没被拷贝覆盖的清屏色**（`ClearRenderTargetView` 的黑）——
> 不夹住就会把清屏色平均进边缘一圈（实测：大菜单→小菜单后，小菜单**右边与
> 下边各约 15px 内沿发暗**，面板内 248→234 而面板外仍 255；把清屏改红则该处
> 真出现偏红，坐实是核越界采样）。折射的法线位移同理。**采样必须夹在
> `[g_uv.xy, g_uv.xy+g_uv.zw]` 内**（同尺寸目标时它退化为采样器的边缘 clamp）。
>
> 同仓另有两条走离屏的绘制（阴影遮罩 / 路径遮罩）**没有**这个缺陷，因为它们的
> 资源是**按内容尺寸独占**（缓存键含全部几何参数；路径遮罩还是 `IMMUTABLE`）。
> 不变式：**离屏资源“共享”只允许在“消费方全程按子矩形约束”的前提下；否则独占**。
>
> 回归：`gpu_blur_target_reuse_test.cpp` 三条（基准映射 / 折射基准 / **内沿不吸外侧**）
> 与 `gpu_offscreen_reuse_isolation_test.cpp` 两条（阴影 / 路径遮罩的隔离性），
> 均经逆向验证。
> 实测验证：st_desktop Dock（refraction=14/dispersion=0.4）在高频条纹
> 背景下，上缘边缘带出现「红吸入→衰减→汇入底色」的 14px 过渡（R 从 79
> 渐减到 21），圆角区径向吸入同样成立。
>
> 但那**不改变本节的原则**：歌白 `themes/acrylic.css` 的面板与页底预合成后只差 **1.03**，
> 它的层差靠模糊与阴影补足；而霜天的面板并非全部走毛玻璃（列表/表单/卡片仍是实色）。
> 所以**层差仍必须自己给足**（相邻 ≥1.08）——毛玻璃只负责弹层那一层，
> 不能拿它当“整界面靠模糊拉开层次”的理由。
> 本主题的取值原则：**色相与冷暖基调取歌白，明度按霜天的最小可辨拉开**。

| 类别 | token | 亮色 | 暗色 |
|---|---|---|---|
| 背景 | `bg` | `#F4F5F9` | `#0B0B0E` |
| 面板 | `surface` | `#FEFEFF` | `#15151A` |
| 面板次 | `surface_alt` | `#F7F7FA` | `#1F1F28` |
| 凹槽 | `surface_sunken` | `#E9EAF0` | `#07070A` |
| 抬升面（弹层） | `surface_raised` | `#FFFFFF` | `#25252E` |
| 边框 | `border` | `rgba(0,0,0,26/255)` | `rgba(255,255,255,31/255)` |
| 边框强 | `border_strong` | `rgba(0,0,0,48/255)` | `rgba(255,255,255,32/255)` |
| 分隔线（弱） | `border_subtle` | `rgba(0,0,0,15/255)` | `rgba(255,255,255,18/255)` |
| 文本 | `text` | `#0A0A0D` | `#FFFFFF` |
| 次要文本 | `text_muted` | `#3A3A44` | `#D2D2DB` |
| 弱文本 | `text_faint` | `#55555F` | `#A2A2AD` |
| 主色 | `primary` | `#4A5AE0` | `#8B9AFF` |
| 主色 hover | `primary_hover` | `#3E4DD0` | `#A0ADFF` |
| 主色弱底 | `primary_soft` | `#EDEEFB` | `#23263A` |
| 强调 | `accent` | `#0E849C` | `#6FD8E8` |
| 成功 | `success` | `#1F9D5F` | `#55D396` |
| 警告 | `warning` | `#B07F1E` | `#E6BD6D` |
| 危险 | `danger` | `#D63A40` | `#FF7A7A` |
| 焦点环 | `focus_ring` | `#4A5AE066` | `#8B9AFF66` |
| **顶部内高光** | `highlight` | 透明（浅底用 `border` 收边） | `#2E2E38` |

> **色值口径**（三处与歌白不同，都是因为霜天的约束更严）：
> - 亮色 `primary` 取 `#4A5AE0` 而不是歌白的 `#5566EE`：后者对白面 4.61、
>   "主色底上白字" 4.65，两个方向都贴着 4.5 没有余量。
> - 亮色 `danger` 取 `#D63A40` 而不是 `#E5484D`：歌白把 danger 当**填充色**，
>   而霜天还要拿它当**正文色**（需 ≥4.5，歌白的值只有 3.885）。
> - 亮色 `text_faint` 取 `#55555F`（而不是歌白的 `#7A7A88`，后者对凹槽只有 4.20）。
>
> **文字三级为何要拉得比 WCAG 底线高得多**（2026-12-16）：
> 用户反馈「亮色字体不够亮、暗色字体不够暗，尤其亮色有些灰灰的」。
> 这里的"亮/暗"指**字的明度方向**（浅底深字 / 深底浅字），两个方向的诉求相同：
> **字要离底色更远**。不能靠渲染层解决——实测 15px 副标题（token `#4E4E5A`）的
> **字芯像素**是 `(80,81,94)`、11px 侧栏（token `#696976`）是 `(111,108,120)`：
> 小字经抗锯齿后按覆盖率掺了底色进来，**永远到不了 token 值**。
> 所以观感上"够不够黑/够不够亮"等价于"token 离底有多远"，只能把 token 推向两端。
> 三级对四个底色的**最差**对比度：亮色 16.47 / 9.36 / 6.14、暗色 16.34 / 10.88 / 6.47
> （旧值 15.30 / 6.83 / 4.50 与 14.63 / 7.95 / 4.19）。
> 相邻层级比仍保持 ≥1.08（本次实测亮 1.76/1.53、暗 1.50/1.68），层次不被推平。
>
> **`border_strong` 暗色的 alpha（32）是被约束卡出来的**，不是随手取的：
> `ui_theme_test` 要求描边族在四个底色上强度**离散度 ≤0.15**，而暗色四底色的
> 明度跨度（凹槽比面板暗 1.11、外壳比面板亮 1.11）决定了同一道白光的离散度
> 随 alpha 单调上升：alpha 34 → 0.1504（超）、33 → 0.1451、32 → 0.1397（取此）。
> 离散度要按**逐通道取整后**的值算，浮点直算会少算约 0.004。
> 描边一律写成**半透明**（亚克力口径 §1），上表的 rgba 是其原始令牌值，
> 实际强度取决于所叠的底色。

**三条改 token 时必须守的约定**（对应 `tests/ui_theme_test.cpp` 的断言）：

1. **表面阶梯要逐级可辨**：`bg`→`surface`、`surface`→`surface_alt` 相邻对比 ≥ 1.08；
   凹槽在两个模式下都**比背景更暗**（语义是「凹进去」，不随亮暗反转）。
2. **`surface_raised` 永远不比 `surface` 暗**：深色下阴影几乎不可见，弹层只能靠底色抬升。
3. **`highlight` 只在深色档有效**：浅底已近纯白，叠白光不可见（歌白浅色档用的是
   一条**暗色发丝线**，而那正是 `border` 的职责，不重复一层）。

| 类别 | token | 值 |
|---|---|---|
| 间距 | `space.xs/sm/md/lg/xl/2xl` | 4 / 8 / 12 / 16 / 24 / 32 |
| 圆角 | `radius.sm/md/lg/xl/pill` | 6 / 10 / 14 / 20 / 999 |
| 字号 | `font.xs/sm/base/lg/xl/2xl/3xl` | 13 / 14 / 15 / 17 / 20 / 26 / 34 |
| 行高 | 倍数 | 1.45（正文）/ 1.25（标题）/ 1.6（Markdown 段落） |
| 字重 | `regular/medium/semibold/bold` | 400 / 500 / 600 / 700 |
| 阴影 | `shadow.sm/md/lg` | 关键层 3/6/10 模糊 + 环境层 10/22/40，基色 `#0A0A12` α 0x26 |
| 阴影响度 | `shadow_strength` / `shadow_spread` | 1.0 / 1.0（自定义主题可调；非正值忽略） |
| 动效 | `motion.fast/normal/slow` | 120 / 180 / 260 ms |
| 缓动 | `ease.standard/entrance/exit` | `cubic-bezier(0.2,0,0,1)` / `(0,0,0.2,1)` / `(0.4,0,1,1)` |

排版原则：4px 栅格；文本对比度 ≥ 4.5:1（正文）/ 4.0:1（辅助小字）/ 3:1（大字与图形）；
1px 发丝边框统一 `border`；聚焦态一律焦点环；动效只用于状态过渡（不做装饰性抖动）。

### 5.0.1 交互态的底色变化（一份状态、一个机制）

悬浮与按下改变底色的地方**只有一处**：`Element::paint_box`。规则：

- 底色**不透明**时按亮度同向调整（深底提亮 / 浅底压暗），幅度取
  `surface_hover` 相对 `surface` 的实际明度偏移（**不是 alpha**——亚克力调色板里
  这两个 token 已是实色，用 alpha 会得到荒谬的 0.45 幅度）；
- 底色**透明**时（Ghost）平铺一层 `surface_hover`；
- **按下比悬停再深一档**（系数 1.6），否则两者像素完全相同、看不出"按下去了"；
- **色相必须保住**：主按钮悬停后仍看得出是蓝的（只差一档明度）。

**组件不要自己按 `hovered_`/`pressed_` 算悬浮色**。`apply_theme` 只在
`UiRoot::layout` 里跑（见 §4.2.6），而悬停/按下**只标重绘、不触发布局**——
组件里那份分支算出的色会永远停在旧状态（实测：真实应用里按下态与悬停态像素完全一样）。
两处同时做还会**叠乘**（组件一层 + 通用层），`Variant::Soft` 因此被洗成中性灰。
`Button::apply_theme` 因此只管各变体的**常态语气**。

**上浮（`HoverEffect::lift`）按钮不开**。`paint_box` 在 `lift` 时把整块（含内容）
上移 `metrics.hover_lift`（默认 1.5px）——用户报「按钮悬浮时不要上移」
（实测：整块包围盒恰好位移 **−1.500px**，即该令牌值）。
按钮的悬浮反馈由 `background` + `border` 承担（两者都有可见变化，有对偶用例钉住）；
`lift` 留给卡片这类“浮起来”的容器（那是它们该有的手感）。

**图标名画不出来时不得预留空间**。`icon_` 非空 ≠ 画得出来：名字不在内置表
（也不是已装载的 SVG id）时 `Icon::draw` 静默不画，而旧实现仍按
`icon_size + gap` 预留空位——文字被推到一侧。实测：画廊 `btn-refresh` 写成
`activity`（内置图标里没这个名字，正确的是 `refresh`），文字**右偏 11.9px**。
判据统一用 `Icon::has`（与 `Icon::draw` 内部同一查找），`measure` 与 `paint_content` 共用。
**预留的宽度按 `Icon::ink_size()`（实际墨迹宽）而不是盒径**——盒里有透明留白
（见 §5.0.4 ③）。

### 5.0.2 指针态的生命周期（窗口级，2026-11-02 补齐）

悬浮/光标除了"随鼠标移动而变"，还有一组**指针不动也必须变**的时刻。
统一由 `UiRoot` 记账：`last_pointer_`（最近一次 MouseMove 的位置）+
`has_pointer_`（该坐标是否仍可信）+ `pointer_state_dirty_`（命中链变了、
下一帧帧首重算）。

| 时刻 | 事件 | 行为 | 后端来源 |
|---|---|---|---|
| 指针滑出窗口 | `WindowLeave` | 清 hover（元素照收 HoverOut）、光标回 Arrow、**丢弃合并中的移动**、`has_pointer_` 置假 | Win32 `WM_MOUSELEAVE`（`TrackMouseEvent`）；X11 `LeaveNotify`；Wayland `pointer_leave` |
| 窗口失活（Alt+Tab/点别的程序/最小化） | `WindowLeave`（同上） | 同上——否则切回来时高亮残影 | Win32 `WM_ACTIVATE`(WA_INACTIVE) |
| 窗口重新激活（无点击） | 合成 MouseMove（`GetCursorPos` 换算） | 走正常解析链：悬浮/光标立刻跟上真实位置——治"切前台但没点击过指针无变化" | Win32 `WM_ACTIVATE`(WA_ACTIVE/WA_CLICKACTIVE) |
| 拖拽结束（MouseUp） | 帧内 `revalidate_pointer_state()` | 按松手位置重算 hover/光标（拖拽期间两路径被锁定） | UiRoot 内部 |
| 浮层增删/内容替换 | `pointer_state_dirty_` → 下一帧帧首重算 | 指针没动但命中链变了：悬浮/光标落到新命中上 | UiRoot 内部 |
| **任意子树结构变化**（挂入/摘下子元素） | `Element::notify_structure_changed` → `UiRoot::host_structure_changed` | 摘下时作废 `hovered_` 与 `hover_chain_`，随后置 `pointer_state_dirty_` | `add_child`/`insert_child`/`remove_child`/`clear_children` 沿父链上报 |

要点：
- **`WindowLeave` 是窗口级事件，不派发给元素**（与元素级 `HoverIn/HoverOut` 分层：
  后者由 UiRoot 在命中切换时发，元素不知道也不需要知道"指针出窗"与"移出我"的区别）；
- **拖拽中的 move 也记 `last_pointer_`**（但不动 hover/光标——那是拖拽锁定语义）；
  否则松手重算用的是拖拽前的旧位置（实测：拖到另一按钮上松手，悬浮留在起点）；
- 重算统一走 `revalidate_pointer_state()`：先 `layout()`（几何可能刚变）再命中——
  叠加层刚 add 时布局还没跑，直接命中算的是旧几何；
- 标题栏按钮级悬浮（`hovered_button`/`hovered_caption`）在最小化/关闭动作后一并复位
  （窗口即将不可见，恢复回来时不该带旧高亮）；两者暴露为只读属性供自动化断言。

**结构变化必须由挂入/摘下点主动上报，不能靠“事后看指针还在不在树上”**。
`Element` 没有 root 反指，但它知道自己挂在哪个容器下——`add_child`/`insert_child`/
`remove_child`/`clear_children` 沿 `parent_` 走到第一个 `host_` 转调
`HostFocus::host_structure_changed(bool removed)`（默认空实现，离屏/测试桩不必理会）。

为什么这件事不能推迟到下一次用指针态时再“发现”：

- **地址复用让“还在树上”失效**。`clear_children` + 逐项重建（列表刷新的标准写法）里
  新元素常拿到刚释放的地址，`has` 判据于是判定“指针仍在树上”；
- 而 `update_hover` 开头有 `if (hovered_ == target) return;` 早退 —— 两个条件一合，
  新实例永远收不到 HoverIn。实测症状：卡片列表刷新后，“悬停才显示”的控件一直不出来，
  直到鼠标动一下（屏上看着悬浮还在，实际是另一个对象的地址）。

所以 `removed == true` 时把上一次命中的答案（`hovered_` 与整条 `hover_chain_`）**作废**，
下一帧重算从新树上重建。`removed == false`（只是多挂了东西）只置脏、不作废：
往列表里追加一张卡不该让指针下现存的悬浮抖一下（否则流式输出每次都闪）。

回归：`tests/ui_pointer_rebuild_test.cpp`（去掉上报即变红）。

#### 5.0.2.2 按放的归属：「点下去的是谁」在 MouseDown 那一刻就定了（2026-11-08）

真实缺陷（用户报）：「gallery 点最大化，DPI 从 1.5x 变成 2x」。三件事叠在一起：

1. **后端在 `LBUTTONUP` 之后无条件补发一个 `Click`**（`platform_win32.cpp`：
   Down → Up → Click，与协议 `input.mouse{kind:"click"}` 同一序列）；
2. **有些按放会在 down 与 click 之间改变几何**——点最大化会当场改窗口尺寸
   （视口 2355 → 2560 逻辑），标题栏右端的按钮整体右移（实测 `#dpi-toggle`
   从 x=1988.6 到 x=2193.3）；
3. 旧实现里 `Click` 分支**重新 `hit_test(event.position)`**——同一个屏幕点在新布局
   里落到了**另一个控件**上，把它 `activate()` 了。实测落点逻辑 (2286.3, 17.0)：
   窗口化布局下那里谁都够不着，窗口一放大就正好掉进「DPI 1.5x」按钮的 bounds
   `[2193.3, 2293.8]`。于是「点最大化」顺手把 DPI 切到 2.0
   （窗口宽度不同就差几十像素，所以这个缺陷时有时无）。

**契约（`UiRoot`）**：一次按放是一个**手势**，归属在 `MouseDown` 那一刻确定——
与 `pressed_` 的拖拽归属同一条口径。`MouseUp` / `Click` 是它的收尾，**不是新的一次命中**。

| 输入 | 目标元素 | 理由 |
|---|---|---|
| `MouseDown` | `hit_test(pos)` → 记入 `pressed_` 与 `mouse_down_target_` | 归属起点 |
| `MouseUp` | `pressed_`（不处理才回落命中元素） | 拖拽释放不能因指针移出而丢 |
| `Click` / `DoubleClick` / `TripleClick` | **`mouse_down_target_`**（消费后清空） | 收尾，不重新命中 |
| `Click`（**无先导 down/up**） | `hit_test(pos)` | 控制通道/单测常态：本来就没有归属 |
| 拖动过的松手补发的 `Click` | `hit_test(pos)`，且**不走兜底 `activate()`** | 拖 SplitView 手柄松手不该归位 |

三条护栏（都有用例钉住）：

- **不能“Click 一律不激活”**：无先导按放的 `Click` 是协议语义（`input.mouse{kind:"click"}`），
  丢了就是「点了没反应」；
- **`MouseDown` 命中不到任何元素时要清 `mouse_down_target_`**（但那支仍不动 `pressed_`——
  见 §5.0.2 的滑块拖拽教训）；否则上一次遗留的归属会被本次 `Click` 拿去激活一个
  本次根本没按到的控件；
- **悬垂安全**：`prune_stale_pointers()` / 内容树整体替换都一并清 `mouse_down_target_`——
  声明式重组会销毁重建元素，而按下与补发的 `Click` 之间正好可能嵌着一次重组。

**验证**：`tests/ui_click_after_relayout_test.cpp`（4 用例：主用例 + 普通点击不受影响
+ 无先导 Click 仍按命中 + 拖动释放仍不算点击）；真窗口端到端（真实鼠标连点 3 轮
最大化/还原，`device_scale` 全程 1.5、日志里零次「DPI 缩放已切换」）。

#### 5.0.1.1 点击族的事件账：后端记，组件消费

上面那条契约解决的是“这条事件归谁”；这一段解决的是“**一次手势该来几条**”。
两者缺一不可：归属对了但条数错了，用户看到的是「点一下被触发两三次」。

**后端契约**（`src/shell/click_gesture.hpp` 的 `ClickStreak`，三个后端共用一份）：

> 一次物理按放 = **一条 `MouseDown`** + **一条 `MouseUp`** + **恰好一条**点击族事件
> （`Click` / `DoubleClick` / `TripleClick`，按连击数升级）。

四条要点：

1. **`WM_LBUTTONDBLCLK` 是一次按下**，不是“额外一条消息”——系统用它**代替**了第二次的
   `LBUTTONDOWN`。所以它必须送 `MouseDown`（否则第二次按下的归属/按住态/焦点转移全跳过），
   并把自己的连击数报成 2。
2. **系统判定优先于本地启发式**：Win32 的双击阈值是用户可在系统设置里调的
   （`GetDoubleClickTime()`，默认 500ms），X11/Wayland 没有这个能力，用桌面通行值 400ms。
3. **`EventKind` 只到三击**：第四击起一律 `TripleClick`（更多击数对组件没有语义）。
4. **组件侧**：凡“按一下就激活一次”的控件必须用 `ui::is_click_family(kind)` 同等处理三种；
   需要区分击数的（代码区双击选词/三击选行、标题栏双击最大化、文件列表双击进入）
   仍按 `EventKind` 各自分支。

实测（2026-11-08，真窗口 + `SendInput` + 应用自己的激活计数，修前 → 修后）：
单击 1→1、双击 **3→2**、两次独立单击 2→2、三连点 **2→3**、三次独立单击 3→3。
回归：`tests/shell_click_gesture_test.cpp`（10 条）+ `tools/click_gesture_probe.py`（真鼠标）。

#### 5.0.2.1 悬浮链（hover chain）：离开通知的真值源

上表的四类时刻都要做同一件事——**告诉元素「指针不在你身上了」**。这件事有
一个结构性的坑：**通知面与重绘账不是同一件事**。
2026-10-29 的性能优化把「跟踪」收紧到只跟**有视觉反馈**的元素（`hover_effect`
或回调），但旧实现把**离开通知**也绑在这份跟踪上（只给 `hovered_` 发 HoverOut）。
后果：

- 一批组件是**自持位置悬浮**——MenuBar 标题、TitleBar 按钮、Table 行、
  MenuPanel 项、CompletionPopup 行。它们命中时整条链上没有任何被跟踪元素，
  **永远收不到 HoverOut**；
- 更隐蔽的是**跳区移动**：`MenuBar::on_event` 只有自己被命中时才收到 MouseMove，
  指针从菜单标题移进编辑器时它看不到那条 move ——`hover_index_` 就冻结在那里
  （gbcode 实测：菜单栏悬浮残留）；
- 有的组件写了 HoverOut 清理（Tabs/tree/theme_picker）却因不在派发路径上成了
  **死代码**。

**修法：悬浮链模型**（DOM 的 mouseenter/mouseleave 同款）。`UiRoot::hover_chain_`
记录「指针所在位置的元素链」——命中元素沿 `parent` 到根；每次 hover 目标变化
（含出窗/revalidate/MouseUp）都对**离开链**的元素逐一发 HoverOut、**进入链**的发
HoverIn。三个约束：

1. **直达不冒泡**：每个链上元素恰好收一份（`dispatch_to` 会沿 parent 回溯，用它
   就会重复通知——实测 `CountingPanel` 出窗收到两次 HoverOut）；事件观察者
   （脚本桥/状态栏/埋点）挂在同一条出口上，可见性与既有路径一致；
2. **通知面与重绘账解耦**：链分发负责「告诉谁」，`hovered_` 继续只跟视觉反馈
   元素（性能门控原样保留）；链上 `mark_dirty` **也只给有视觉反馈的**——否则
   根容器入链就是每帧整帧（2026-10-29 实测的坑）；
3. **链与 `hovered_` 各自正交**：`hover_chain_` 在 `hovered_ == target` 的早退
   **之前**更新（两个非跟踪元素之间切换时 `hovered_` 根本不变，但链变了）。

新组件只需在自己的 `on_event` 里处理 `HoverOut`（清自持的 `hover_index_` /
`hovered_row_` 等），出窗/失活/跨区/浮层接管**自动正确**——不必各自去猜
什么时刻该清。悬浮态的读回面（`hovered_button`/`hovered_caption`/
`hovered_row`/`MenuBar::hover_index()`）供自动化断言「高亮真的清了」。

⚠ **键盘态不是鼠标态**：`MenuPanel::highlighted_` 与 `CompletionPopup::selected_`
是键盘导航与鼠标悬停共用的"当前项"——它们的 HoverOut **有意不清**（键盘选中的
项在鼠标掠过后必须仍高亮，否则 Enter 不知道会激活哪项）。悬浮链只管鼠标侧。

### 5.0.3 单行文本的垂直居中（一份口径）

把一行字放进一个盒子时，**对齐的是墨迹，不是行盒**。全仓唯一公式：
`st::ui::centered_line_top`（`include/st/ui/text/text_port.hpp`）。

两条必须守的约定（各对应一个实测缺陷）：

1. **不能用行盒居中**。`line_height` 是字体的行盒（含大把头尾预留）：
   实测 DejaVu Sans 的 `hhea.ascender = 0.928em`，而大写字母的墨迹只有
   `cap = 0.729em`（小写 `x-height` 更低，`0.547em`）。按行盒居中会把文字
   **系统性推下约 2.4px**（实测 5 个按钮平均偏差 +2.35px）。
   依据必须是 `TextPort::ink_metrics`（字形包围盒顶/底）。
2. **基线位不能用 `ascent(size)`**。`TextPort::draw` 排版时取的是**跨 run 的最大
ascender**（汉字回退到 CJK 面时明显大于主面），而 `ascent(size)` 只反映主面。
拿它代儙会有系统性残差——实测第一版“改了跟没改差不多”
（偏差反而从 +2.50 变 +3.50）。正确来源是 `shaped_ascent(utf8, size)`。
3. **墨迹中心在基线的哪一侧要算对**。`InkMetrics` 的语义是「基线上方 `above`、
下方 `below`」，墨迹跨 `[基线-above, 基线+below]`，**中心在基线下方 `(below-above)/2`**。
写成 `(above+below)/2` 就把中心放到了基线**上方**，差一个 `below`，文字被系统性**压下 `below`**。
实测（真字体、`tools/button_center_probe.cpp`、字号 14）：汉字 `below=1.91` → 偏 **+2.00px**；
拉丁 `below=0.18` → +0.50px；纯拉丁界面几乎看不出来，**汉字/混排才明显**。

> **为何旧桩没能挡住第 3 条**：旧桩的 `ink_metrics` 把 `below` 恒报 **0**，
> 而 `below == 0` 时两种写法**恰好相等**——桩把差异抹平了
> （`CONVENTIONS` §7.2 的同类坑）。现桩给 `below` 一个真实量级
> （`0.136em`，即 DejaVu 汉字回退面的实测值），逆向验证才能把它揪出来。

端口报不出墨迹时（无字体环境）自动退回行盒居中。新增绘制文本的地方
（组件/装饰层）请直接调 `centered_line_top`，**不要各自算一份**——
那样改一处漏一处的表现是“某些组件的字偏一两像素”，单看都正常、并排才看得出。

### 5.0.4 内置图标的观感契约（圆头描边 + 光学归一化）

图标是一套**成套**的图形，因此判据不是“每个图标单独对不对”，而是
“放同一排里看着是否一致”。`src/ui/graphics/icon.cpp` 两处实现据此而定：

**① 描边一律圆头 + 圆角连接**（`Icon::draw` 显式传 `StrokeStyle`）。

raster 层的缺省是 `butt/miter`（与 SVG/CSS 默认一致），但图标不用它：
- 缺省下**零长度风格的圆点画不出来**——`more-horizontal`/`more-vertical`/`list` 用
  `M6 12 L6.02 12` 这类 0.02 长的线段当圆点，butt 把带外那半个圆切掉，
  残留覆盖率仅 **0.086**（几乎不可见；接触印相实测那两格墨迹为空）。
  `LineCap::Round` 把带外扩到端点之外，圆点才真的存在。
- 圆角连接让折线转角不再出尖角（观感更亲和）。

**② 光学归一化**（`Icon::path`）：每个图标按**自己的墨迹范围**等比缩放并居中到
统一的可视尺寸（`kOpticalTargetPx = 17`，上下夹取 `[0.7, 1.9]`）。

为何不在设计数据里直接画成同一个尺寸：真实图形不可能用同一个 24×24 盒——
方形/三角形/圆形按包围盒等高对齐时“几何居中”但**光感大小不同**。
实测这套表归一化前最大/最小相差 **2.2 倍**（`list` 0.42 对 `git-branch` 0.78），
同一排里有的像发丝、有的像实心。归一化后尺寸 CV **0.125 → 0.055**、
最大/最小 **2.2× → 1.04×**。

三条必须同时守住的点（都是实测踩到的）：
- **描边不跟着缩放**：`Icon::draw` 传的是绝对线宽，一缩放会让小字形笔画变粗，
  破坏笔画粗细的一致性（那是与尺寸**正交**的另一个量）；
- **两个方向都要允许**：只放大不缩小的话大字形停在原地，实测仍差 1.35 倍（只修一半）；
- **零高度字形不能漏**：`minus`/`more-horizontal` 的 `view_bounds.height` 恰为 0，
  用“两边都 > 0”做守卫会让它们跳过归一化（实测）。

**归一化按实际墨迹，不按几何包围盒**（`optical_fit`）。描边式图标用
`stroke_path` 画，线宽**跨在路径上**（两侧各外扩半个线宽），所以实际墨迹 =
几何 × fit + 描边；实心图标（`fill_path`）没有这层外扩。若按几何归一到同一个
“目标尺寸”，**实心图标会系统性小一个线宽**（实测 16px 盒里描边图标墨迹均
14.0px、实心图标 12.0px，小 14%）。因此 `fit = (target − 描边) / 几何`。
线宽取图标自带的**设计量**（`glyph->stroke`）而不是调用方传的像素宽：前者与盒径
无关，归一化结果不随盒大小/覆写而变。

**③ 布局占位用实际墨迹尺寸**（`Icon::ink_size`）。`path` 会把墨迹等比缩放并
**居中**到 `box`，于是盒两侧有透明留白（描边式图标约 30%）。宿主若按盒尺寸排版，
那些留白也占位置——实测（`Button` 图标+文字）内容重心偏移恰为
`(盒宽 − 墨迹宽) / 4`，且**随盒变大而线性变大**（盒 16→20 时 0.5→1.5px）。
`ink_size` 与 `optical_fit` 共用同一算式，保证“占多宽”= “画多宽”。

这套契约的代价是：`Icon::path` 的输出坐标不再是设计数据的等比映射，
所以相关测试断言的是**相对关系**（方向、次序、包含、跨度比），不是绝对坐标。

**④ 图标盒径是独立尺度令牌**（`Metrics::icon_size_sm / icon_size / icon_size_lg`，
20/22/26）。`Button` 按 `Size` 档取用，**不从字号推**：图标是图形，其大小由控件的
视觉重量决定，而纯图标按钮的盒子（如活动栏 44×36）比字号阶梯宽得多——从字号推
（旧实现 `font_size + 2`）会把图标锁在字号上、缩在盒子中间一小块（实测墨迹仅占
按钮宽 40%、高 20%）。与 `control_height*` 一样**不随 `scale_fonts` 缩放**。

`Icon::draw` 的 `stroke_width` 传 0 = **随盒缩放**（用 `stroke/24 × 盒径`）；
传正数则是画布像素绝对线宽。`Button` 与 `IconView`/`TitleBar` 都走缩放式——
固定 2px 会让大盒里笔画偏细、小盒里偏粗，撞坏上面那条「笔画粗细一致」。

### 5.0.5 卡片描边的像素对齐

卡片边框是**向内**的环形填充，所以只要外缘落在整像素上，1px 的边就恰好盖满
一整行（列）像素。`Element::paint_box` 因此把矩形 **`round` 到整像素后再画边**。

不对齐时外缘被抗锯齿摊在两行、各约 50%——肉眼看到的就是“边缘不够平滑”。
实测：小数坐标的卡片上缘 `#131317 + #2a2a2f` 两行各半（峰值 84/126），
对齐后是一行满值 `#313136`（峰值 126/126）。

**只对齐边框这一道**，不对齐背景/阴影/文本：它们的观感取决于面积与连续位置，
硬吸到格上会让卡片高度跳变、圆角起阶梯（弧线无法同时对齐两边）。

> 回归判据见 `tests/paint_optimization_test.cpp` 的
> `border_edge_lands_on_whole_pixels_after_snapping`——它走**真实的 `Element::paint_box`**。
> 该用例第一版是自己造两个矩形直接调 ring 函数，结果**回退实现后仍然全绿**
> （它量的是“手写的对齐 vs 手写的不对齐”，根本没经过被测代码）。

### 5.1 主题自定义（`st/ui/style/theme_io.hpp`）

`Theme` 是运行期对象，不能直接当配置格式（字段改名会破坏所有既有主题文件，
也无法表达「只改两项、其余继承基准」）。自定义主题因此是**稀疏覆盖**：

```json
{
  "name": "coral-dusk",
  "base": "dark",
  "colors": { "primary": "#FF7A59", "border": "rgba(255,255,255,0.14)" },
  "metrics": { "radius_md": 12, "shadow_strength": 1.6 },
  "font_family": "Noto Sans CJK SC"
}
```

**三层来源，后者覆盖前者**（统一由 `Application::compose_theme_with` 合成）：

| 层 | 来源 | 典型用途 |
|---|---|---|
| 基准 | `base` 选定的内置主题（`light`/`dark`） | 决定 `mode()`（影响文本 gamma、卡片描边强度） |
| 文件 | `--st-theme-file PATH` / `ST_THEME_FILE` | 产品皮肤、用户偏好的持久配置 |
| 运行期 | 控制通道 `theme` 的 `set`（**累加**） | 智能体/设置面板边调边看 |

关键约定（每条都对应一个实测缺陷）：

- **`base` 在装载时被消费掉，不参与覆盖合成**。留在 JSON 里会让&#27599;次叠覆盖都报
  「与当前模式不符」——实测现象是「切一次亮暗，整份自定义配色全没了」。
- **未知 token 一律报错并列出键名**。静默忽略会变成「我改了但没生效」，
  是这类配置里最难查的一种。
- **`set` 累加而不替换**：控制通道分多次发 `colors` / `metrics` 时，
  后一笔不能把前一笔抹掉。
- **装载/切模式失败不改变任何状态**（先在拷贝上跑一遍完整合成再落地）。
- 颜色语法取 `#RGB` / `#RRGGBB` / `#RRGGBBAA` / `rgb()` / `rgba()`；
  `rgba()` 是为了让从 CSS（歌白主题文件）搬来的值能直接粘。
  小数 alpha（`0.5`）与整数 alpha（`128`）**靠有没有小数点区分**。

验证设施：`tests/ui_theme_io_test.cpp`（令牌名表往返、颜色语法、失败安全、
稀疏覆盖累加）+ `tools/theme_reverse_verify.py`（逐条回退改动、断言必须变红）
+ `tools/theme_file_e2e.py`（真进程验两条装载路径）。

## 6. 控制协议规范（`st-control/1`）

**传输**：TCP。帧 = `uint32` 大端长度 + UTF-8 JSON 体（单帧默认上限 64 MiB，截图可调）。
**连接**：`hello` 握手 → 请求/响应（`id` 回显）→ 服务端可随时推送事件帧。

### 6.0 「只许霜天子Agent 连接」固定提示句

控制通道的调用方应是**霜天子子Agent 及其工具**（`shuangtian_run` / `shuangtian_tree` /
`shuangtian_capture` / `shuangtian_call` …）。手拼 TCP 客户端（自搞长度前缀、漏 `hello`、
漏 token）会把协议细节重新踩一遍，而报错原文看上去像“选择器不对/方法不存在”，
于是模型会继续在错的方向上绕。

因此协议里带一句**固定文本**（不是凭据，token 才是；它的作用是**给模型看的提示**）：

```
仅霜天子Agent 可连接本控制通道：请勿手工拼装 TCP 协议，改用霜天子工具
（shuangtian_run / shuangtian_tree / shuangtian_capture / shuangtian_call …）
```

唯一字面量：`st::control::kAgentOnlyNotice`（`include/st/control/control.hpp`）。
交付点（一字不差、原样带回）：

| 位置 | 字段 | 说明 |
|---|---|---|
| 未握手就调方法（非 hello/ping） | `error.message` 尾部 | 拒绝文案 = `必须先 hello（携带 token）——<固定句>` |
| `hello` 的 token 校验失败 | `error.message` 尾部 | 拒绝文案 = `token 校验失败：…——<固定句>` |
| `hello` 成功回执 | `result.notice` | 客户端可对着它自检 |
| 控制文件（`--st-control-file`） | `notice` | 还没建连就能读到 |

### 6.0.1 `hello.params.agent`：连接身份的可观测性

所有霜天子侧客户端（歌白子Agent 的 TS 客户端、`tools/st_client_lib.py`、`tools/st*.py`
与各 e2e、`st perf`）都在 `hello.params.agent` 里原样送上面那句。

- **不阻断**：缺失也允许握手（自研脚本/旧客户端仍可用）；**鉴权只看 token**。
- **不静默**：`hello` 回执的 `result.agent` 原样回显（空串 = 手拼的客户端），
  服务端调用日志里标为 `agent=霜天子Agent` / `agent=<未声明>`。

为什么这么做：控制通道里所有“为什么我的请求失败”类问题，第一步都是“这条连接是
谁”。把身份做成协议字段，就不必再从“token 对不上/帧乱码”这类事后症状去反推。

一致性由两端测试守住：`tests/control_protocol_test.cpp` 的
`agent_only_notice_is_delivered_at_every_gate`（四个交付点逐个断言）、
`packages/agents/.../shuangtian_client.test.ts`（合成 hello 与显式 hello 都带 `agent`）。

### 6.1 消息形态
```json
// 请求
{"id": 7, "method": "find", "params": {"selector": "Button[text~=保存]", "limit": 10}}
// 响应
{"id": 7, "ok": true, "result": {...}}
{"id": 7, "ok": false, "error": {"code": "not_found", "message": "no element matches"}}
// 事件（无 id）
{"event": "ui.changed", "seq": 42, "data": {"version": 9, "changed": ["#btn-save"]}}
```
错误码：`bad_request` `not_found` `ambiguous` `unsupported` `timeout` `busy` `internal`。

### 6.1.1 坐标与 DPI 语义（协议级约定）

- **协议内一切坐标都是逻辑像素**（`input.mouse` 的 `x/y`、`capture.region`、`find` 返回的 `bounds`、`visual` 树、`tree` 节点 bounds）——与用户所见一致，与 DPI 无关。
- `hello` 的 `screen` 同时给出 `width/height`（逻辑）、`scale`（DPR）、`physical_width/physical_height`（物理），并显式标注 `coordinate_space: "logical"`。
- 需要物理像素时：`physical = logical × screen.scale`；`capture` 按物理分辨率出图。
- `metrics` 回包同样带 `device_scale` 与物理尺寸，便于断言"确实在高 DPI 下渲染"。
- 运行时改密度：`{"method":"app","params":{"action":"set_scale","scale":2.0}}` → 重建帧缓冲、字形缓存失效重栅格化、全量重绘（布局不变）。

### 6.2 方法表

> 实现注记（2026-10）：服务端 `Server::Impl::handle()` 原先是一个 **840 行**的
> `if (method == "...")` 链，现为 **29 行的纯分派** + 22 个方法处理函数
> （`handle_hello` / `handle_capture` / `handle_visual_diff` / …），签名统一为
> `(client, id, params, deferred)`。**能力清单**（`hello` 的 `capabilities`）与分派链
> 的一致性由端到端用例 `capabilities_list_matches_implemented_methods` 守住——
> 它遍历声明的每个能力真的发一次请求，断言错误不是「未知方法」（已按 §7.1 验证过
> 该用例真能抓住漂移：临时注入一个不存在的方法 → 当场红灯）。

| 方法 | 参数 | 结果 | 说明 |
|---|---|---|---|
| `hello` | `{protocol, client, subscribe?}` | `{protocol, app:{name,version}, pid, backend, headless, screen:{w,h,scale}, theme, capabilities}` | 握手；版本不符即拒 |
| `ping` | — | `{ts}` | 存活 |
| `tree` | `{depth?}` | `{tree:{id,type,role,bounds,state,text,children:[...]}, version}` | **嵌套**语义树快照（`depth` 可限深；`version` 用于判断是否需要重新拉取） |
| `find` | `{selector, limit?, visible_only?}` | `{selector, count, total, matches:[{id,type,role,bounds,text,path}]}` | 选择器查询。**`count` = 本次返回条数（受 `limit` 限制）；`total` = 命中总数（不受 `limit` 影响）**——两个数分开才能判断“是不是被截断了”，只看 `count` 会把“命中 20+”读成“命中 20” |
| `get` | `{id, props?}` | `{id, type, props:{...}}` | 读取属性（缺省返回全部） |
| `set` | `{id, props}` | `{changed:[...], rejected?:[{name, reason}]}` | 设置属性/文本/值（触发重绘与 `ui.changed`）。**`rejected` 与 `changed` 对偶**（非空才带，老客户端零感知）：被拒属性逐项报 `name` + 拒因分类 `reason`——`unknown_name`（名字不属于该元素，拼错属性名的典型形态）/ `invalid_value`（名字认得但值不合法：枚举拼错、非法颜色串等）/ `unfocusable`（名字值均合法但能力未开，如对不可聚焦元素设 `focused=true`）。调用方不必 diff `changed` 就能发现「拼错静默跳过」（BACKLOG 4022 方向①） |
| `ui.create` | `{type, props?, parent?, index?, key?, id?}` | `{id, type}` | **在线建元素**（与声明式共用工厂注册表；缺省 parent 挂 root 内容，指定则挂为子元素） |
| `ui.remove` | `{id}` | `{removed, id}` | **在线删元素**（根元素时清空内容） |
| `invoke` | `{id, action, args?}` | `{ok, handled, state?, error?}` | 动作：`click` `dblclick` `focus` `blur` `toggle` `select` `scroll_to` `submit` `open` `close`；**`handled` 是权威答复**（元素存在即 `ok=true`，但动作未被元素处理时 `handled=false` 且带顶层 `error` 说明——调用方必须读它，否则会把「没发生」当「发生了」） |
| `input.mouse` | `{kind, x, y, button?, buttons?, modifiers?, delta?, to?}` | `{handled, hit}` | kind: `move` `down` `up` `click` `dblclick` `triple` `scroll` `drag`。**`button` 是后端口径原始值，只接受 1=左 / 2=右 / 3=中**（缺省 1）：携带按钮的消息（`down`/`up`/`click`/`dblclick`/`triple`/`drag`）传 `0` 或越界值 → **明确拒绝**（`invalid`，错误文案给出正确值）。**不做 0→1 映射**：那会让“0 = 左键”（图形 API 惯例）这个错误观念继续扩散。`move`/`wheel`/`leave` 不携带按钮，不校验 |
| `input.key` | `{kind, key?, code?, text?, modifiers?, repeat?}` | `{handled, focused}` | kind: `press` `down` `up` `text` |
| `input.text` | `{text, id?}` | `{handled, inserted}` | 便捷输入（聚焦或指定输入框追加文本） |
| `capture` | `{id?, region?, scale?, format?, encode?}` | `{path?, base64?, bytes?, format, region, pixel_size:{width,height,device_scale}}` | 截图（元素区域或全屏；`encode=file` 直接落盘） |
| `capture.hash` | `{id?, region?}` | `{hash, algorithm, width, height, bytes}` | 区域像素的 FNV-1a 64 哈希（RGBA 字节；「画面变了没有」的快速判定） |
| `visual` | `{id?, depth?, include_paint?}` | `{layers:[{id,type,bounds,z,visible,opacity,fill,radius,text,hit_region}], hits:[...]}` | **视觉元素树**：绘制层与实际命中区（区别于语义树） |
| `visual.diff` | `{path, write_baseline?, threshold?, tolerance?, id?, region?}` | `{changed, diff_pixels, total_pixels, diff_ratio, mean_diff, max_diff, diff_bounds?, baseline_hash, current_hash}` 或写基线时 `{written, path, width, height, hash}` | **视觉回归断言**：与基线 PNG 逐像素比对（尺寸必须一致，不做缩放对齐）；`threshold` 不计入差异像素、`tolerance` 允许的差异占比 |
| `wait` | `{for, selector?, text?, timeout_ms?, stable_ms?}` | `{satisfied, elapsed_ms, detail}` | `for`: `element` `gone` `text` `text_gone` `stable` `frames` |
| `metrics` | — | `{backend, headless, renderer, text_renderer, uptime_ms, frames, fps, frame_ms:{p50,p95}, dirty_ratio, nodes, allocations}` | 运行时指标 |
| `events` | `{enable, kinds?}` | `{enabled, kinds}` | 订阅：`ui.changed` `frame` `input` `log` `theme`。`ui.changed` 事件 data = `{version, changed?:[id…]}`——变更元素 id 清单（去重、单帧上限 64；只报状态/内容变更，不含悬浮过渡/光标闪烁这类逐帧噪声） |
| `theme` | `{mode?, set?, tokens?}` | `{mode, name, tokens?}` | 读/切主题（`light`/`dark`/`toggle`）；`set` 运行时稀疏覆盖 token；`tokens:true` 回传完整快照（默认省略） |
| `app` | `{action, args?}` | 按动作而异 | 动作：`quit`/`close`（退出）、`reload`/`repaint`（重绘）、`set_scale`/`scale`（需 `scale` 参数，改 DPI）、`log`（需 `limit` 参数）、`focus`（需 `id` 参数，聚焦元素） |
| `script` | `{code?, function?, args?, filename?}` | `{result, ops?, memory?}` | **默认禁用**（需 `--st-enable-script`）。`code` 直接执行；或 `function`+`args` 调用已定义函数；受内存/栈/时长/转换深度四重配额 |
| `shutdown` | `{graceful?}` | `{ok}` | 关闭服务（应用退出） |

#### 区域参数（`capture` / `capture.hash` / `visual.diff` 共用）

优先级：`id`（元素边框，逻辑坐标）> `region` > 全屏。

```jsonc
{"region": {"x": 266, "y": 291, "width": 92, "height": 34}}   // ✅
{"x": 266, "y": 291, "width": 92, "height": 34}                 // ❌ invalid
```

两条必守的约定（各对应一个实测缺陷，都是"静默失效"型）：

1. **扁平参数报错，不静默当全屏**。曾经只认 `region` 对象，而扁平字段被忽略
   ⇒ 调用方拿到 `ok:true` 却是一张**全屏图**。`region` 宽/高 ≤ 0 同样报错
   （`IntRect{}` 在全屏分支里兼做哨兵，静默当全屏会让"忘传宽高"看起来像成功）。
2. **`pixel_size` 是导出后的实际尺寸，不是拿 `region` 算的**。`region` 会被画布
   夹取（超出视口/起点为负都是合法输入）——实测请求 200×200 落在右下角时，
   **文件实际 80×50 而响应写 200×200**。

   > 为何把尺寸塞进返回值：它必须**不可能**报错。曾经的接口是
   > `capture_to_file → Result<std::string>`（只回路径），调用方除了拿 `region`
   > 自己算别无办法；改成回 `SavedShot{path,width,height}` / `PngView{png,width,height}`
   > 后，尺寸只有一个来源（导出结果），错报在结构上就不成立了。

   响应里的 `region` 仍是**请求值**（调用方靠两者之差识别"被夹取了"）。

### 6.3 选择器语法
```
selector   := compound ( '>' compound )*
compound   := simple* ( '[' attr op value ']' )*
simple     := '#' id | '.' type | type | ':' state
attr       := text | value | role | id | type | name | placeholder | checked | enabled …
op         := '=' (精确) | '~=' (包含) | '^=' (前缀) | '$=' (后缀) | '!=' (不等)
state      := visible | hidden | focused | enabled | disabled | checked | selected | hover
```
示例：`Button`、`#save-btn`、`Panel > Button[text~=保存]`、`Input:focus`、`ListItem:selected`。
匹配子串时对 UTF-8 安全；`find` 返回按树的先序顺序。

**含 `.`/`:` 的 id（警示）**：选择器按 CSS 语义把 `.` 当类型分隔符、`:` 当状态分隔符，
而业务 id 常含这些字符（git 面板的 `git-file-<path>`、任务项的 `task-42` 等）。
`#git-file-alpha.txt` 会被拆成 `Id: git-file-alpha + Type: txt`。
`find` 对此有容错：**形如 `#xxx` 的纯 id 选择器先按整串试精确匹配**，命中即用，
不命中再退回 CSS 解析；两者都不中时报错文案会提示改用属性写法（`[id=git-file-alpha.txt]`，
语义上与整串精确匹配等价）。`ui.query`/脚本 `$()` 走 `Selector::parse`，无此容错——
在脚本里查含特殊字符的 id 请直接用属性写法。
回归：`tests/control_protocol_test.cpp` 的 `find_hash_selector_matches_id_containing_dots`。

### 6.4 语义树 vs 视觉树
- `tree`/`find` 走 **语义树**（组件声明自己要暴露什么；`role` 面向无障碍与自动化，与 DOM/a11y 概念对齐）。
- `visual` 走 **绘制层树**（实际画了什么、z 序、命中区），用于「看起来对不对」的验证与像素级调试。
- 同一元素 id 在两侧一致，可交叉引用——`find` 定位 → `visual` 看渲染 → `capture` 看像素。

### 6.5 安全
- 默认只绑 `127.0.0.1`；`--control-bind` 显式才会监听其他地址。
- **默认无任意代码执行入口**：`script` 方法默认不存在，需宿主应用以 `--st-enable-script`
  （`AppOptions::enable_script`）显式开启；开启后仍受四重配额（内存/栈/时长/转换深度）约束，
  且脚本只能看到**显式注册**的宿主函数（本框架只注册界面操作与日志，无文件/网络/进程）。
  开启与未开启时 `hello` 的 `capabilities` 如实反映差异。
- 控制通道的每次调用在应用侧日志留痕（`log` 级别 `info`，含 method 与耗时）。

### 6.6 扩展层（`ext`）：JSON 与脚本

`ext` 是**外部基础设施的适配层**，与自研的 `core/raster/text/ui` 分层明确：这里放的是
“不值得自己写、但必须控住边界”的能力。两个模块，两种姿态：

**`st/core/json.hpp`（必需）——自研实现**，不是第三方薄封装。

实现分三层：`json_value.hpp`（值类型/保序对象/零抛出访问）、`json_parse.hpp`（解析与序列化
声明）、`json.cpp` + `json_parse.cpp`（实现）。**外部依赖为零**——旧版依赖的
nlohmann/json（25,526 行单头）已删除（`third_party/nlohmann/` 不再存在）。

**为什么不用第三方**：不是“不好用”，而是**接口语义与本框架的错误契约冲突**，
且冲突方式是“编译不报错、运行期炸”（四条都有实测事故）：

| 旧库行为 | 实测后果 |
|---|---|
| `at()` 键缺失抛 `out_of_range` | 框架无通用异常边界 → `std::terminate`（鼠标事件修饰键缺席把整个应用干掉） |
| const `operator[]` 键缺失是 **UB** | 取可选字段时崩溃/读随机内存（控制通道回包构造失败） |
| 花括号造数组 | `Json x{Json::object()}` → `[{}]`，之后按对象用即抛 `type_error.305` |
| `get<T>()` 类型不符抛 `type_error` | 用例里未捕获异常带走整个测试进程 |

四条**可测承诺**（`tests/ext_json_test.cpp` 逐条钉住）：

1. **零抛出**：除内存耗尽外没有成员会抛。缺键/越界/类型不符一律退化为空值——
   `const operator[]` 缺键返回共享 null 节点（**不是 UB**），`as_i64()` 对字符串返回 0。
2. **无歧义构造**：`Json{}` = null、`Json::object()` = `{}`、`Json::array()` = `[]`、
   `Json::object({{"k", v}})` / `Json::array({1,2})` = 当场造容器。**没有**接受花括号的
   隐式构造——`Json x{...}` 是**编译错误**（宁可编译期报错，也不要运行期得到 `[{}]`）。
3. **保序**：对象按插入顺序存储（`std::vector<JsonMember>`），因为清单/lock 是给人读、
   被 git diff 的产物；`find` 是线性扫描（实测对象普遍 ≤ 20 键，缓存友好的顺序内存上与
   哈希表差异在纳秒级）。
4. **数字保真**：整数/无符号/浮点分型存储。`2^53+1`、雪花 ID、`uint64` 最大值逐位往返；
   `1.0` 不写成 `1`、`-0.0` 保持负零。

| 面 | 接口 | 语义 |
|---|---|---|
| 解析 | `json_parse` / `json_parse_file` | `Result` + **行/列/字节 + 附近内容**定位；嵌套深度在递归内计数（上限 128），超限返回 `Parse` 而不是爆栈 |
| 序列化 | `json_dump` / `json_dump_to` / `json_write_file` / 成员 `node.dump(indent)` | 绝不抛：非法 UTF-8 输出为 U+FFFD，`NaN`/`Infinity` 写 `null` |
| 读取 | `json_get_*` / `json_find`（返回 `const Json*`，缺键 nullptr）/ `json_child` / `json_path` / 成员 `value(k, fallback)` | **永不抛**：类型不符或键缺失退化为默认值/null 节点 |
| 遍历 | `items()`（`for (const auto& [k, v] : node.items())`）与直接迭代上的 `it.key()` / `it.value()` | 对象给键值对、数组给元素 |
| 构造 | `Json::object()` / `Json::object({{...}})` / `Json::array({...})` / `obj["k"]=v` / `push_back` | 花括号构造不存在（编译错误） |

**收益（实测）**：包含 `st/core/json.hpp` 的单 TU 预处理 **33,825 行**（旧版经 nlohmann 为
**138,435 行**，降 76%）；自研实现共 **2,136 行**（`json_value.hpp` 589 +
`json_parse.hpp` 53 + `json_value.cpp` 446 + `json_parse.cpp` 713 + `json.cpp` 185 +
`json.hpp` 107 + `json_fwd.hpp` 43），替代 25,526 行第三方单头。并且不再有
第三方异常边界、UTF-8 静默损坏、初始化列表这三类雷。

### 6.6.1 性能：四处优化都是“量出来”的，不是猜的

对照物是仓库里那份原版 nlohmann 3.12.0（`ordered_json`，SHA-256 与 `CHECKSUMS.sha256`
登记值逐字节一致），`-O2`，71 KB 文档（40 场景 × 12 图层）。

| 用例 | 自研 | nlohmann | 倍率 |
|---|---:|---:|---|
| parse（71 KB） | 1.16 ms | 2.68 ms | **2.32× 快** |
| parse tiny（小文件 ×5万） | 37.0 ms | 86.3 ms | **2.33× 快** |
| dump(compact) | 332 μs | 362 μs | **1.09× 快** |
| dump(pretty) | 432 μs | 430 μs | 持平 |
| items() 遍历 ×500 | 2.62 μs | 7.81 μs | **2.98× 快** |
| build（40×12 写入） | 690 μs | 1.16 ms | **1.68× 快** |
| number set+get ×10万 | 3.57 ms | 5.36 ms | **1.50× 快** |
| find 命中 / get_string | 5.1 / 9.1 ns | 4.8 / 7.0 ns | 慢 6% / 30% |

四处优化的因果链（每一步都先量、再改、再量）：

1. **数字解析改 `std::from_chars`**（最大一笔）。Windows + mingw64 的 `strtod` 走 msvcrt
   实现，实测 **483 ns/值**；`from_chars`（libstdc++ 的 Ryu 实现）**34 ns/值**——**14×**。
   `strtoll` → `from_chars` 同样 54 → 14 ns（3.7×）。_副产品_：`from_chars` 不读 locale，
   而 `strtod` 会把 `1,5` 按德语 locale 解成 1.5——JSON 只认点号，这是**正确性**也是收益。
   还省掉了“先拷一份 NUL 结尾的 std::string”那次分配。
2. **`sizeof(Json)` 112 → 96 字节**。原先把 integer/unsigned/double 存成**三个并行字段**
   （24 B），但任一时刻只有一个有效——改成 union（由 `kind_` 区分），省 16 B。
   2000 元素数组的载荷因此从 218 KB 降到 187 KB，数组/对象的遍历缓存表现随之改善。
   代价是 union 必须显式 `{0}` 初始化：否则 `Json(false)` 这类只设 kind_/boolean_ 的构造
   路径上 GCC 会报 `-Wmaybe-uninitialized`（实测在 `script_host.cpp` 等三个单元上就是建败）。
3. **`parse_object` 去 O(n²) 查重**。原先每插一个键就扫全部已有键——64 键对象每键成本
   是 4 键的 1.7 倍。改成“先全部追加，结束后一次去重”（无重复键时一遍扫描即结束）。
4. **`dump` 预留容量**。旧版写死 `reserve(1024)`，对 67 KB 产物要扩容 7 次。改成按节点数
   估（每节点 16 B，封顶 8 MB），一次性拿到容量。

**两条试错教训**（都已回退，记在这里免得下次再走）：

- **“按剩余文本长度 / 16 预估容器容量”是错的**。在嵌套结构上它会对每层都按整个剩余文本
  估算，预留量爆炸：实测 parse 从 2.33 ms **退化到 8.33 ms**（3.6× 变慢）。容器容量只能
  靠“最终大小”推，而在流式解析里那个数正是当时不知道的。
- **`find` 必须留在头文件**。放 `.cpp` 里时 8.2 ns/次（比 nlohmann 慢 3.4×）；挪进头文件
  后 5.1 ns。收益不在“省一次函数调用”，而在**字面量键让编译器特化比较**——
  框架里绝大多数调用都是 `find("id")` 这种。

**`st/ext/script.hpp`（可选）**——嵌入式 JS（QuickJS）。定位是“界面逻辑的表达层”：
主题计算、批量属性变换、联动规则这些“用代码写比用配置写短”的场景。

- **能力边界是设计出来的**：上游的 `quickjs-libc.c`（`std`/`os` 模块：文件/进程/socket）
  **已从 `third_party/` 剔除**，脚本里不存在 "require('os')" 这种东西；
- **四重配额在运行时层强制**（不是入口处检查参数）：内存上限、栈上限、
  中断回调按截止时间打断（死循环不会挂死调用方）、JSON↔JS 转换深度（挡循环引用）；
- **宿主函数只来自显式注册**，且失败对脚本是**可捕获异常**（脚本能区分“成功且返回空”与“失败了”）；
- 数值语义：能被 `double` 精确表示的整数保持整数（`{"line":3}` 不会变 `3.0`）；
  `NaN`/`Infinity` 与函数值**明确报错**而不是静默变 `null`；超出 `int64` 的 `BigInt` 退回字符串保真
  （不能用 `JS_ToBigInt64` 判溢出——它超范围时照样返回“成功”并给出截断值）。

接入界面：`gbcode --st-enable-script`（默认关闭）。脚本 API 与性能模型见下节。

### 6.7 脚本控制组件（`ui::ScriptHost`）

### 目标

1. **组件控制逻辑用 JS 简化**——本可以不用 C++ 写的交互逻辑（联动、校验、状态回显、定时刷新）改用 JS；
2. **AI 通过 JS 读取与控制 UI**——`script` 从“一次性执行”升级为“可注册事件处理器的常驻逻辑层”。

### 性能模型：跨语言边界是唯一成本

| 反模式 | 本设计 |
|---|---|
| 每次读属性跨一次边界 | **快照批量**：首个查询时把整棵元素树（含属性面）一次送进 JS，之后 JS 内自由读写（100 次选择器查询 = 1 次跨界） |
| 每次改属性立即回写 | **变更集提交**：JS 侧 `set/click/focus` 记入队列，阶段末一次取回并应用（20 个属性 = 1 次提交；有单测锁住这条） |
| 所有事件都桥接 | 只桥接**被显式监听**的（选择器 × 事件类型）；鼠标移动类高频事件按帧合并 |

一次脚本入口的跨界次数是**常数级**（取变更集 1 次 + 事件派发 1 次），与“改了多少属性”无关。

**重绘粒度与协议路径一致**：变更集应用后**不整帧标脏**——逐元素路径已自带精确标脏
（`apply_properties` 对每个真改到的属性 `element.mark_dirty()` + damage 上报，
`apply_layout_property` 尾部 `mark_layout_dirty()`，`invoke_element` 的 focus/blur 走
`root.set_focus` 自带标脏）。JS 写入一个元素 → 下一帧走**局部损坏区**重绘
（回归：`script_write_takes_partial_damage_path`）。曾长期在提交链末尾调
`mark_dirty_all`（把每次 JS 写入都摊回整帧重绘），已收敛（2026-10-15）。

### 三条路径一套语义

读取走 `ui::element_snapshot`、写入走 `ui::apply_properties`、动作走 `ui::invoke_element`——
与 C++ 应用代码、协议 `get`/`set`/`invoke` **完全同一份实现**（提到 `st/ui/core/actions.hpp`）。
这不是洁癖：实践里因“三份实现”踩过两次（脚本看不到属性面、`set` 白名单不一致）。

### JS API（`src/ui/dsl/script_api.js`，编译期嵌入）

```js
$('#save').text                         // 读属性（支持 #id / Type / Type[prop=v] / [prop^=v]…）
$$('Button')                            // 列表；count('Button') 只数数
tree()                                  // 整棵快照（调试用）
$('#status').set({ text: '已保存 ✓' })     // 排队变更（阶段末统一提交）
$('#save').click() / .focus() / .invoke(action, arg)
on('#save', 'click', e => log('clicked'))   // 事件绑定（返回绑定 id，可 off）
every(1000, () => ...) / after(500, () => ...)   // 定时器（主循环推进，不起线程）
state.count = (state.count ?? 0) + 1     // 脚本侧状态（跨执行保留，AI 可读回）
```

选择器未命中时：读属性得 `undefined`、写操作被**忽略但记日志**——
脚本不必到处判空，而拼错选择器（最常见的错误）也不会静默无效。

### 事件顺序（易错点）

观察者通知放在**元素自身处理之后**（`UiRoot::dispatch_to` 与 `ui::invoke_element` 同序）。
若放在之前，脚本写入会被随后的 C++ 处理器覆盖，表现为“用 JS 改了界面却没生效”（实测踩过）。

### 控制通道

`script` 方法一个入口覆盖四种用途（AI 用同一入口完成“写逻辑 → 触发 → 验证”）：

| 参数 | 语义 |
|---|---|
| `code` | 执行脚本片段（返回最后一条表达式的值） |
| `function` + `args` | 调用脚本中已定义的函数 |
| `selector` + `event` + `on` | 注册事件处理器（返回绑定 id），**常驻** |
| `off` / `bindings` | 注销 / 列出绑定 |
| `state` | 读回脚本侧状态（检查脚本内部逻辑走到哪一步） |

### 嵌入的 JS 资源

`src/ui/dsl/script_api.js`（运行时前置）是**编译期嵌入的真实文件**
（battery::embed，见 §7.8）：编辑器里能高亮、无需 C++ 原始字符串转义，改完重新构建即生效。

> 2026-10-18：示例侧那份 `assets/logic.js` 已删除。它是“证明脚本能跑”的演示脚本
>（每 2 秒刷心跳、改写状态栏），而 gbcode 转入正式使用后，用户没要求的心跳
> 会持续污染状态栏。**能力本身保留**（`--st-enable-script` + 控制通道 `script` 方法），
> 只是不再有内置脚本自动运行。

## 7. 包管理（stpm）

### 7.1 定位
自研包管理器：不依赖系统包管理器、不用 CMake/Make、不下载二进制（源码级内联优先，保证可审计与可离线）。
框架本体的外部依赖**直接内联在 `third_party/`**（quickjs-ng、batterycenter/embed、sqlite、three.js、webview2），其余**全部自研**——包括 JSON（`st/core/json.hpp`，见 §6.6）；
第三方**源码**直接内联在 `third_party/`（来源/许可/校验和见 `third_party/SOURCES.md`）；
stpm 另提供依赖获取能力（版本求解 + SHA-256 校验 + 缓存 + vendor 固化 + 直驱编译）。

### 7.2 清单 `st.pkg`（JSON）
```json
{
  "name": "shuangtian",
  "version": "0.1.0",
  "kind": "static_library",
  "cxx_standard": 23,
  "modules": ["core", "math", "codec", "raster", "text", "md", "ui", "shell", "gpu", "control", "app"],
  "include_dirs": ["include", "third_party", "third_party/sqlite"],
  "sources": ["src/**/*.cpp"],
  "third_party_sources": ["third_party/quickjs/*.c", "third_party/sqlite/*.c"],
  "c_flags": ["-std=gnu11", "-include", "st_sqlite3_config.h"],
  "tests": ["tests/*_test.cpp"],
  "flags": ["-fno-strict-aliasing"],
  "defines": ["ST_VERSION=\"0.1.0\""],
  "targets": {
    "st": { "kind": "executable", "sources": ["tools/stpm/*.cpp"] },
    "gallery": { "kind": "executable", "sources": ["apps/gallery/*.cpp"] },
    "gbcode": { "kind": "executable", "sources": ["apps/gbcode/*.cpp"] }
  },
  "dependencies": {
    "modules": [],
    "source": [],
    "system": ["dl", "pthread"]
  }
}
```

字段 **`cxx_standard`** 是语言标准的**单一真源**（年号值，缺省 `23`）：

- 构建驱动据它生成 `-std=c++XX`（框架单元用**框架清单**的值、工程单元用**本工程清单**的值）；
  PCH 的创建与消费共用同一份，否则编译器会静默忽略 PCH；
- 自举脚本（`bootstrap.ps1` / `bootstrap.sh`）与探针脚本（`tools/*`）同源读它，
  避免“st build 用新标准、自举出的 st 用旧标准”两边都能编过；
- 绕过构建驱动的路径（手编 / IDE 编译数据库 / 探针）由 `include/st/core/cxx.hpp` 的
  `#error` 守卫拦住——标准被调低时立刻停，而不是以“标准库内部错”的形式报错；
- 域外值（`<20` 或 `>26`）在清单解析期就报错，**不静默回落**：
  静默回落会让“写了 23、实际用 20 编”一路隐形到产物里。

两个字段专门服务第三方源码：

- **`third_party_sources`**：第三方翻译单元清单。这些单元**不套本工程的告警集（`-w`）、不进 PCH、
  不做 sanitizer 插桩**。SQLite 的 amalgamation（`third_party/sqlite/*.c`）走的就是这条通道——
  它正是“大块头 C 源码不值得自己写、但必须控住边界”的标准形态；
- **`c_flags`**：C 源专用标志。SQLite 的编译期开关就挂在这里（`-include st_sqlite3_config.h`），
  而不是插进上游 9 MB 的源码里——「我们动了上游什么」因此始终是一份可读的 diff。理由：我们负责自家代码的质量，不负责上游的；
  不插桩还避免了“65k 行的 `quickjs.c` 在 `-O1`+ASan 下单文件就要 GB 级内存，并行构建被 OOM 杀掉”。
  混编不影响对我们的检测能力——ASan 的分配器是全局的。
- **`c_flags`**：C 源专用标志（默认 `-std=gnu11`）。**C 标志与 C++ 标志彻底分开**：
  `flags` 里的 `-Wnon-virtual-dtor`/`-Woverloaded-virtual` 是 C++ 专属，喂给 C 会直接报错。
  两者都得不到 `-std` 串味，`-x c` 保证同一个编译器二进制即可编 C，无需第二套工具链。
- **`targets.<名>.include_third_party_sources`**（目标级第三方源白名单）：非空时本目标只编这些
  glob 命中的第三方源，工程级 `third_party_sources` 里其余一概不进；缺省/空 → 维持工程级全量
  （既有目标零改动）。为什么需要：`third_party_sources` 是工程级的，一家进清单所有目标都编它；
  按需链接（归档 + gc-sections）的目标只是白编几个单元，而**自举脚本（bootstrap.ps1/sh）
  直铺 .o 链接**——没人引用的第三方成员被强制全链，它们引用的移植层符号又在被
  `include_sources` 正确滤掉的框架源里，于是链接期报 `undefined reference`、且报错指向
  源码（方向被带偏）。实测（2026-11-09）：micropython 进清单后自举立即可复现
  （`gc_collect`/`mp_hal_stdout_tx_strn_cooked`/`nlr_jump_fail`）；语义与 `include_sources`
  同哲学：漏写 → 链接报错（可发现），不静默变胖。自举脚本读同一字段，两边过滤结果必须一致。
- `source` 依赖项：`{ "name": "...", "version": "^1.2", "source": {"kind":"path|http|git-tarball","url":"..."}, "sha256": "...", "build": {...} }`
- `system` 仅声明链接/加载项（`dl`/`pthread`/`m`），**不是第三方源码依赖**。

### 7.3 求解与锁定
- 语义版本（`^`/`~`/`=`/区间）+ **回溯求解器**：传递依赖、版本冲突、可选特性开关；无解时报冲突链。
- `st.lock`：`{name, version, source, sha256, deps[], build_fingerprint}`——构建可复现的依据。`--locked` 模式只按 lock 构建。

### 7.4 获取、校验、缓存、固化
- 源：`path`（本地目录）/ `http`（自研 HTTP 客户端）/ `git-tarball`（本地归档）；HTTPS 经**运行时 dlopen 系统 TLS**（缺失则明确报错并给替代）。
- 解包：自研 `tar`(ustar/pax) + `gzip`(inflate) + `zip`（复用 codec）。
- 缓存：`{ST_HOME:-~/.shuangtian}/cache/<sha256>/`；命中即跳过下载；**SHA-256 不匹配一律拒用**。
- 工作区：项目 `.st/work/`（依赖解包与中间产物）；`st vendor` 把依赖源码树固化进 `vendor/<name>/` + `vendor.lock`（**随仓库分发、离线可构建**）。
- 构建集成：依赖以 **声明式** `st.build` 规则（源文件/包含目录/宏/产出）纳入构建图——**不执行任意脚本**。
- 隔离：每个依赖独立 include 根与独立中间目录；多版本共存按目录隔离。
- **依赖直接内联（`third_party/`）**：四个外部依赖的源码**随仓库分发**，不是"需要下载的依赖"。
  `third_party/SOURCES.md` 记录来源 URL / 版本 / 许可 / **逐文件 SHA-256** / 剔除与修改清单——
  `cd third_party && sha256sum -c CHECKSUMS.sha256` 一命令回答“依赖了什么、哪些上游代码被动了”。
  许可合规（MIT 保留版权、Apache-2.0 保留 LICENSE 与修改声明、SQLite 附公有领域声明）在同一文档中说明。

### 7.5 构建图与直驱编译器
- `st build [target]`：解析清单 → 拓扑排序（依赖先编）→ 生成编译命令 → **直接调用 `g++`/`clang++`**（`-MMD -MF` 依赖文件 + 增量判新旧）。
- 产物：`build/<profile>/<target>/…`；`profile` ∈ `dev` / `quick` / `debug` / `release` / `san`。
- 并行：按 `nproc` 并行编译单元（自研 job 池，`std::jthread`）。
- **按语言分派标志**：`.c` 走 `c_flags`+`-x c`（C 语言标准与 C++ 标志集互不串味），其余走 C++ 标志集；
  C 源不吃 PCH；第三方单元额外 `-w` 且剥掉 sanitizer 插桩（见 §7.2 两个字段的说明）。

### 7.5.1 编译效率（工程化硬指标）

霜天零第三方依赖，但**标准库头部解析**占单文件编译耗时的一半以上（`<format>`/`<filesystem>`/`<thread>` 尤重）。
构建驱动因此做了六件事，全部由 `st build` 自动完成，无需额外工具（不用 ccache / 不用 distcc）：

| 机制 | 做法 | 效果 |
|---|---|---|
| **预编译头（PCH）** | 框架头 `include/st/pch.hpp` 汇总高频标准库与核心头 → 一次编译为 `build/<profile>/pch/` 下的 PCH，其后每个 TU 复用（按 `-I` 命中同名 `.gch`） | 消除重复标准库头部解析；重 TU 实测 `build.cpp` 28.7 s → 14.0 s |
| **轻量调试信息** | 迭代档（`dev`/`quick`）用 `-g1`（仅行号表）而非 `-g`（局部变量/类型/内联展开） | 重 TU 编译 **-25%~-33%**、对象体积 **-73%**（`build.cpp` 9.1 MB → 2.4 MB），链接随之变快；全量调试信息留给 `debug`/`san` 档 |
| **并行编译** | 自研 `ThreadPool` 按「内存预算 + CPU 配额」推导并发（`--jobs N` 可覆盖） | 见下方「并发由内存与 CPU 两个上界共同决定」 |
| **头依赖增量** | 每个 TU 产出 `-MMD -MF <obj>.d`；重建判定把「源文件 + **全部被包含头文件**」的**内容哈希**写进同目录的 `<obj>.meta`，下次逐条重算比对——改一个头只重编真正受影响的单元 | 判据只有内容：`touch` / `git checkout` / 编辑器原子保存不会白编，等长改写也绕不过去 |
| **分档构建** | `dev`（-O1 -g1，日常迭代）/ `quick`（-O0 -g1，最速迭代）/ `debug`（-O0 -g，全量调试信息）/ `release`（-O2 -DNDEBUG）/ `san`（ASan+UBSan，完整 `-g`） | 开发档编译时间约减半 |
| **产物原子写** | 编译先写 `<obj>.tmp` / `<dep>.tmp`，进程成功退出后才 `fs::rename` 到位 | 中断（OOM 杀编译器、磁盘满）不会在产物位置留下**半截 `.o`** |

产物原子写的理由：半截 `.o` 比源文件新，增量判新会把它当最新的，于是**下一次**构建报出
一堆莫名其妙的链接错误（`undefined symbol`），而真实原因（上一次编译被杀）早就过去了。
实测被这个现象骗过两次，才改成"要么完整、要么不存在"。

`st build` 结束会打印耗时构成（编译 / 链接 / 总时长 / 并行度 / 是否使用 PCH），便于回归对比。
其中"编译"含库单元与**目标单元**（应用自身源码）两轮，"链接"只计真正的链接子进程耗时——
两者不会互相污染（目标单元的编译时间不会潜进"链接"里）。
`--no-pch` 可关闭预编译头用于排查（例如 PCH 与某编译选项冲突时）。

**并发由内存与 CPU 两个上界共同决定**（实测数据驱动）：编译是内存密集型的，本框架单翻译单元实测峰值
`-O1 -g1` 60–490 MB、`san` 档（ASan/UBSan 插桩）630–700 MB；`nproc` 为 28 的机器满并发就是
10–20 GB 瞬时占用。三个反直觉的事实：

1. **峰值与源文件大小不成正比**——`build.cpp`（92 KB）峰值 522 MB，而 `quickjs.c`（2.1 MB / 6.5 万行）
   只有 176 MB（C++ 单元的头部展开常比"行数多"更贵），因此 `is_large_unit` 的 512 KB 体积阈值
   只对 `quickjs.c` 生效，不能拿它当"贵单元"的判据（参见下方超大单元闸门）。
2. **容量与核数无关**——容器限 8 GiB 而宿主机 114 GiB 时 `free` 看起来毫无压力，
   只有读 cgroup 才知道真实上限。
3. **CPU 配额也独立于核数**——`hardware_concurrency()` 报宿主机核数，容器真正能用的是
   `cpu.max`。按宿主机核数开并发落在小配额容器上纯亏损：每个 `cc1plus` 都被 CFS 限流，
   时间花在上下文切换上。实测本框架（4 核配额容器）全量：
   **默认（按硬件 10 路）109 s → 4 路 96.7 s**（越少越快），采用 CPU 配额后稳定在 4 路。

机制（`pkg/memory.hpp` + `compile_units` 调度处）：

| 环节 | 做法 |
|---|---|
| 预算探测 | cgroup v2 `memory.max` → v1 `memory.limit_in_bytes` → `/proc/meminfo`；`ST_MEMORY_MB` 可覆盖 |
| CPU 配额探测 | cgroup v2 `cpu.max`（`"quota period"` / `max`）→ v1 `cpu.cfs_quota_us`/`cpu.cfs_period_us`；`ST_CPU_LIMIT` 可覆盖；配额非整数核**向上取整** |
| 推导并发 | `jobs = min( clamp((预算 × 7/8) / 单单元估算, 1, min(硬件核数, CPU 配额)), … )`——内存不够会 OOM，CPU 不够只是变慢，两个上界都尊重 |
| 单元估算 | `san` 768 MB；`debug`/`quick` 384 MB；`dev`/`release` 512 MB（取实测**上限**而非均值——估偏只是慢，估偏乐观就是 OOM） |
| 超大单元闸门 | 源文件 ≥ 512 KB 的单元走独立闸门（默认**同时 2 个**）——它们是**内存轻量型**大块头（`dsl.cpp` 10 s / 638 MB、`build.cpp` 11 s / 553 MB），串行化只制造长尾；确需独占（如 `quickjs.c`）用 `--jobs-large 1` 钉住 |
| 显式接管 | `--jobs N` / `--jobs-large N` / `--max-memory MiB`（CI 可固定行为；显式 `--jobs` 不被配额压低） |
| 可观测 | `st doctor` 报告内存/CPU 上限与各档推导出的并发（含理由）；每次构建打印一行决策 |

> `st doctor` 曾报"内存上限不可知"——顺着查出一个真缺陷：`fs::read_text` 原先按 `seekg/tellg`
> 得到的大小定长读，而 `/proc`、`/sys`、cgroup 的虚拟文件 **size 报 0（内容却非空）**，于是读到空串，
> 内存探测永远失败。已改为读到 EOF（见 §4.1）。

**实测（本仓库当前规模：83 个翻译单元，4 核配额容器）**：
| 场景 | 时间 |
|---|---|
| 冷全量（dev，禁共享缓存、81 单元全重编） | ≈ 75 s（编译 67 s + 链接 0.1 s） |
| 冷全量（quick，`-O0 -g1`） | ≈ 53 s |
| 改 1 个 .cpp 后增量 | ≈ 2.9 s（仅重编该单元 + 重链） |
| 改 1 个公共头后增量（`element.hpp`：32 单元受影响） | ≈ 38 s |
| 无改动 | ≈ 0.6 s（跳编译与链接） |

> 这三个数字与模块结构强相关：单文件编译最重的是模板展开密集的单元
> （`build.cpp` 14 s、`dsl.cpp` 8.7 s、`server.cpp` 9.2 s），而 `element.hpp` 被 32/81 个单元包含——
> 改它的成本主要是"重编多少个单元"，不是"单个单元多快"。
> 因此迭代时优先改 `.cpp`（只重编 1 个单元）；必须动公共头时，用 **`quick` 档**（`-O0 -g1`）
> 把单单元成本再压一档。

### 7.5.2 按需链接与按需编译（没用到的不进产物）

**机制：库级单元打归档，目标级单元直传**（`build.cpp` 的 `archive_library_units`）。

#### 为何非如此不可：`--gc-sections` 对命令行 `.o` 无效

GNU ld（PE/COFF 后端）对**直接写在命令行上的 `.o`** 不做段级死代码裁剪——
`--gc-sections` 只对**归档成员**生效。决定性对照实验（同一对对象）：

| 链接方式 | 没人引用的 `sqlite3.c.o` |
|---|---|
| 直接铺 `.o`（旧路径） | **962 KB 全部进产物** |
| 打成 `.a` 后链接 | **0 段保留**（整个成员不参与） |

所以先前的 `-ffunction-sections -fdata-sections + --gc-sections` 只裁掉了系统库
（`libmingwex` 等）的段，**框架与第三方单元一个也没裁**——它们全是命令行 `.o`。

#### 做法

1. **库级单元**（框架源 + 第三方 C 源 + 工程库源）先 `ar rcs` 成
   `build/<档位>/obj/_library_units.a`，链接命令只给这一个归档；
2. **目标级单元**（应用源、含入口 `main`）直传——入口符号不在“已引入的未定义符号”里，
   进归档会被当成未引用而丢弃（实测就是 `undefined reference to main`）；
3. 归档**必须排在目标 `.o` 之后**：单趟链接器先看到未定义符号，扫到归档才知道拉哪些成员。

归档打包分批（`rcs` 建档 + `r` 追加，每批 ≤24 KB 命令行）：`CreateProcessW` 上限
32767 字符，全量测试构建（244+ 单元 × 绝对路径）会超——那时的报错是
「文件名或扩展名太长」，**完全指向不到命令行长度**（链接侧超长用响应文件解决，
但 GNU `ar` 不认 `@file`，所以按追加语义分批）。

#### 实测（gbcode，dev 档）

| 指标 | 改造前 | 改造后 |
|---|---|---|
| 产物 | 10.08 MB | **6.23 MB**（-38%） |
| sqlite3 符号 | 315 | **0** |
| QuickJS 符号 | 371 | **0**（配 `ST_NO_SCRIPT`） |
| 编译单元 | 188 | **181**（第三方按需排除） |
| 全量编译 | 72.8 s | **65.3 s** |

gallery（用 3D）仍保留 3D 符号 54 个、体积从 ≈9.5 MB → **6.56 MB**；
`st_tests` 27 MB → **18.28 MB**（用例仍全部注册，见下）。

#### 两个必须记住的坑

1. **测试用例的自注册不能被归档吞掉**。`ST_TEST` 宏靠**静态初始化器**注册，
   归档成员“未被引用则不加载”——注册器不跑，症状是 `0 passed, 0 failed`（不报错）。
   所以 `src/test/`（runner）与清单 `tests` 段的用例全部**直传**。
2. **`unique_ptr<完整类型>` 成员会拉回整条链**。`Application::Impl` 持有
   `unique_ptr<ui::ScriptHost>`——即使创建点被 `#ifndef` 掉，Impl 的构造/析构
   仍会实例化 `delete`，引用 `ScriptHost::~` → 整条 QuickJS 链（318 KB）被拉回。
   `ST_NO_SCRIPT` 下该成员降为裸指针（不拥有、无析构引用）。

#### 拆链开关（编译期能力裁剪）

按需链接只能挡“没人引用的代码”；**运行期按名派发**的引用（组件工厂、能力开关）
仍会拉入整条链。两个开关按清单 `defines` 控制（**目标级**，不污染同工程其他目标）：

| 宏 | 作用 | 实测收益 |
|---|---|---|
| `ST_NO_SCRIPT` | `app.cpp`（不创建脚本宿主）+ `server.cpp`（`script` 方法直接报“未编入”）+ Impl 成员降裸指针 | QuickJS 786 KB + ScriptHost 319 KB |
| 目标级 `exclude_sources` 对 `third_party/*` 生效 | 不用数据库/脚本的应用不**编译**这些单元 | 单元 188→181，编译 -7.5 s |

`exclude_sources` 扩展口径：**黑名单同时作用于第三方源**（白名单**不**——第三方是
原子依赖，按文件白名单切会切碎）；排除第三方时必须连带排除引用它的框架源
（如 `src/ext/script.cpp` 引 `JS_*`），否则链接报 undefined——清单作者自己保证。

##### `ST_NO_WEBVIEW`：**自动推导**的能力裁剪（2026-11-21）

| 宏 | 作用 | 实测收益 |
|---|---|---|
| `ST_NO_WEBVIEW` | `app.cpp`（不调 `create_win32_webview`）+ Impl 的 `webview` 成员降裸指针 + `webview_unsupported_reason()` 报“未编入” | WebView2 宿主 + 内嵌 `Loader.dll` **191 KB/应用** |

**与 `ST_NO_SCRIPT` 的关键区别：它不写在清单里，由构建器自动推导。**
`ST_NO_SCRIPT` 的教训是：手工开关只能靠人填，于 9 个目标里只有 gbcode 填了，
其余照旧背 QuickJS。而“用不用某个组件”**构建器自己能看出来**——
`target_uses_webview()` 扫**目标自己的源**（`targets.<名>.sources` 展开），
按**词边界**找 `WebView`（所以 `WebViewPortAdapter` 不命中）：

| 目标 | 命中 | 产物里还有 Loader 吗 |
|---|---|---|
| `gallery`（`new WebView` 演示页） | 是 | 是（8.37 MB 不变） |
| `gebai_desktop`（整窗 WebView） | 是 | 是 |
| `xiangqi` / `cefu` / `gbcode` 等 | 否 | **否**（xiangqi 7.96 → **7.69 MB**）|

三条必须知道的事实：

1. **宏必须进“框架单元”的命令行**，不是 `effective.defines`。被裁的是框架自己的
   `app.cpp` 里的调用；而 `effective.defines` 只作用于非框架单元。放错地方的症状是
   “构建成功、体积一动不动”（本次实测撞了一次）。所以它走 `make_framework_flags`
   的 `capability_defines` 形参。
2. **代价：框架对象不再全工程共享缓存**。带不同能力宏的目标用不同命令编同一批
   框架源，缓存键不同（宏已进 `cache_key_for`，**不会串味**）。这是能力裁剪固有的取舍：
   要么每个应用背 191 KB，要么少命中一部分缓存。
3. **判据必须保守**。误判“要用”：多 191 KB；误判“不用”：真正用浏览器的应用拿到
   “未编入”，**功能没了**。所以：只扫目标源、词边界匹配、任何读不到/解析失败都
   **当作要用**；测试二进制**一律不裁**（它要验全部组件）。
   回归：`tests/pkg_capability_pruning_test.cpp`（含逆向验证：去掉右边界匹配后
   3 个用例必红）。

> **剩余残留（已评估，暂不处理）**：`platform_d3d11.cpp` 因提供 D3D11 **画布**（GUI 必备）
> 被链入，它的 `GpuScene3d` 实现（≈64 KB）随同一 `.o` 成员进产物。要彻底分离需拆文件
> （`platform_d3d11.cpp` → 画布 / 三维两块），收益 0.8%、风险是动平台层——已记入 `docs/BACKLOG.md` P2。

##### 按名创建的三条入口：**只有它们该背整套组件**（2026-11-21）

“按名字造组件”（XML 标签 / 脚本 `ui.create` / 协议 `create`）与“C++ 里直 `new`”
是两条不同的链接需求：

- 直 `new`：那个组件 `.o` 因被引用而进产物，静态登记自动完成——**天然按需**；
- 按名：编译期不知道会造哪个，**必须有人对导入锚点产生真实引用**，否则
  `create_element("Tree")` 得到“认不出的标签”。后者必然意味着整套组件在产物里。

问题在于：**后者是可选能力**，而当时它是无条件付的。三处拆分把它拆对了：

| 拆点 | 从哪到哪 | 谁付代价 |
|---|---|---|
| 便利函数 | `dsl.cpp` → `dsl_convenience.cpp` | 只付给**真调了** `dsl::table(...)` 的应用 |
| 样式表校验器 | `stylesheet.cpp` → `stylesheet_validate.cpp` | 只付给**测试/工具**（应用不调 `validate_stylesheet`） |
| 全量导入 | `dsl.cpp` → `dsl_component_imports.cpp` | 只付给**XML / 脚本 / 协议**三条按名入口 |

前两条是普通的“把死代码搬出去”；第三条有个**关键约束**必须记住：

**全量导入只能被“按名创建”的入口强引用，不能被 `dsl::make_element` 直接引用。**
`make_element` 是那三条入口的**共用工具**，而 `dsl.o` 是每个 UI 应用都链接的核心——
在它里面引用导入 = 闸门永远关不上。

三种写法里只有第三种成立（前两种都实测失败）：

| 写法 | 结果 |
|---|---|
| `dsl.cpp` 直接调 | 强引用，任何链接 `dsl.o` 的应用都背整套组件（实测无收益） |
| 静态初始化器自注册 + `dsl.cpp` 查注册表 | 没人引用时那个 `.o` 不进链接，注册器不运行 → XML 应用拿到“认不出的标签” |
| **三条入口各自强引用**（现方案） | 不用按名创建的应用不链接它；XML / 脚本 / 协议应用照常工作 |

实测收益（9 个应用合计 79.26 → **77.03 MB**；`gedou` 单应用 11.52 → **9.37 MB**）：

| 应用 | 变化 | 说明 |
|---|---|---|
| `gedou` | 11.52 → **9.37 MB**（−2.15） | 一个重型组件都不用（8 个归零） |
| `xiangqi` | 7.69 → **7.65 MB** | XML 应用，重型组件**全保留**（省不了是该省的） |

**判据有两面，必须用两种手段**（缺一面都会奖励错误实现）：

| 面 | 手段 | 在哪 |
|---|---|---|
| 体积：不引用就不进产物 | `nm -C <exe>.debug` 查不到重型组件符号 | **产物级** `tools/check_component_pruning.py` |
| 功能：要引用就真能造 | `make_element(名)` 非空 | 单测 `tests/ui_component_import_gate_test.cpp` |
| **应用能起来**（便利函数用到的组件真被链进来） | 进程不死 + `hello` 握手 + 组件树节点数 | **应用级** `tools/apps_startup_smoke.py` |

体积那一面**不能写成单测**：`st_tests` 直传所有用例源、必然链接全部组件，
单测进程里“重型组件永远在”。实测：把导入实现回退掉，单测依然全绿。
产物级脚本做过逆向验证（回退 `import_all_components()` → `xiangqi` 掉到 5.85 MB
且脚本报 `RESULT=FAIL`），所以它真的在测量这件事。

**已知局限（记录在案，不假装有覆盖）**：四条按名入口（`xml_ui` / `script_bridge` /
`control/server` / `make_element`）各自都调导入，所以回退**单条**时判据仍是绿的
（另三条兑着）。这是有意的分层兜底而非漏洞，但意味着“单点回退”抓不到——
要抓它就得把这四条收敛成一条，而那会把“哪些应用要付代价”变成耦合决策。

> 更正：上面说的“四条”已收敛为**三条**（`xml_ui` / `script_bridge`），
> `dsl::make_element` 与 `control/server` 不再引用导入——前者是每个应用都链的核心、
> 后者是每个应用都链的控制通道，在那两处引用等于闸门永远关不上（实测 `gedou` 11.52 MB）。
> 现行口径：控制通道的 `create` **只能造出该应用本来就有的组件**（这是对的口径），
> 而不是“框架里有什么”。

##### `custom<T>` 必须自己声明“我要 T”（按需链接下的必需动作）

`dsl::custom<T>` 是**编译期**就知道类型的入口，而它曾经漏了一个关键动作：

```cpp
// 错：模板里“用了 T”（`dynamic_cast<T*>`）**不会**让 T 的 .cpp 进产物
Element* e = c.create_element(element_type_name<T>(), ...);   // → 运行时得空，abort
```

原因：`element_type_name<T>()` 查的是**运行期 token 表**，而那张表由组件的 `.cpp`
在静态初始化期填。按需链接下那个 `.cpp` 没人引用就不进产物 → 表里查不到 → 空名字。

修法是在 `custom<T>` 里补一条强依赖，但**不能无条件** `import_components<T>()`：
外部注册类型（`dsl::register_element_type<T>`）没有 `component_importer<T>::run` 定义，
无条件导入会链接期报未定义（实测：`caiyun::DirectorBridge`）。所以分成两档：

| 类型 | 判定 | 动作 |
|---|---|---|
| 内置组件 | `component_meta<T>` 有全特化（`ST_UI_COMPONENT`） | `import_one<T>()` |
| 外部注册类型 | 无 `component_meta<T>` | 不导（它自己的 `.cpp` 本就会因 `register_element_type` 被引用）|

判据：`st::ui::is_builtin_component<T>` + `import_if_builtin<T>()`
（`component_registry.hpp`）。

**这是本轮唯一一个由优化引出的真回归**（caiyun 启动 abort，
`custom<T> 未注册的组件类型`）——记在这里是因为它不会在任何“体积/启动”判据里
自发地暴露，只能靠**把每个应用真的起一次**。

##### 便利函数也不得「按名字」造组件（2026-12-21，同一条陷阱的第二张脸）

`custom<T>` 那条修的是**模板里用了 T**；同一个陷阱还有一个变体藏在
`dsl_convenience.cpp` 的便利函数里——它们原本一律写
`c.create_element("Divider", …)`：

```cpp
// 错：字符串名字对组件的 .o 不产生任何链接引用
Element* e = c.create_element("Divider", Json::object());   // → 运行时得空，abort
```

于是「**字符串名字不是依赖**」这一条同时适用于两条路径：

| 入口 | 是否天然对组件 `.o` 产生引用 | 结论 |
|---|---|---|
| `dsl::custom<T>` / `import_components<T>()` | 是（类型 → 导入锚点地址） | 按需链接成立 |
| `create_element("名字")` | **否**（运行期查表，链接期一无所知） | 只对“本来就必链”的类型安全 |

为何以前没暴露：这些组件旧时住在聚合 `.cpp`（`basic.cpp` / `input.cpp`），而应用几乎
总会直接用到同文件的兄弟（`Text` / `Button`），一个成员被拉入就把同族一起带进来。
2026-12-20 的 **1 组件 1 实现**（`9f8c2cec`）把这层“搭便车”拆掉之后，
`gbcode` 只调了 `dsl::divider` / `dsl::card`、**从未直接引用**这两个类型 ⇒
两个 `.o` 双双缺席 ⇒ 启动即 abort：

```
[dsl] 内部错误：create_element("Divider") 返回空——make_element 未覆盖该类型
```

现行口径（`src/ui/dsl/dsl_convenience.cpp` 文件头有完整说明）：**便利函数一律经
`custom<T>`**，类型信息因此变成真实链接依赖（`custom<T>` 内部已调
`import_if_builtin<T>()`），语义正好是“用哪个便利函数就导入哪个组件”，与按需不冲突。
唯二例外是 `Panel`（`row` / `column`）与 `Spacer`——它们的登记在
`src/ui/core/element.cpp`，那是**每个 UI 应用都必链**的单元。

**判据的缺口（记录在案）**：这一面同样不能用单测抓（`st_tests` 直传全部组件源，
必然恒绿）。它要么靠产物级 `nm` 查符号，要么靠**把每个应用真的起一次**——
后者现由 `tools/apps_startup_smoke.py` 机械化（每个应用 headless 起一次、
读控制通道 `hello` + 节点数 > 0，再优雅退出）。

#### 同一条陷阱的第三个面（2026-12-21）：回调声明了但不调

与上面两个（`custom<T>` / 便利函数的字符串名）同源——都是“**看起来结构对了、
链接/运行期却什么都没发生**”。`DiffView` 的 `on_text_edit` 在头文件里公开声明、
注释也早已交代它的角色，而 `.cpp` 里**一个调用点都没有**（注释还写着
“由组件自己调”）。后果：宿主把右侧文本依赖在它上面时，右栏文本永远不更新，
而界面不报错——只是摘要写 `+0 −3`（左侧 3 行全算删除）。

三个面的共同教训：**“声明存在”不等于“路径存在”**。判据只能是把行为跑一遍
（这次是 e2e 的 `[28b] 空白文本对比`），静读代码只会看到两份都“看起来对”的代码。

现行口径：`on_text_edit` 两侧编辑都触发（带该侧全文），但它**不告诉方向**；
要区分方向就用 `on_left_text_edit` / `on_right_text_edit`。
另：宿主**不要**在编辑回调里 bump 自己的重建版本号——那样下一帧
`set_full_texts` 会回灌并改写正在编辑的那一栏（开发期实测：“边打边打架”）；
差异本身由 `DiffView::refresh_diff_from_editors()` 就地重算。

### 7.5.3 合成目标（`kind = "group"`）：`st build all`

#### 要解决的事

仓里有 150+ 个目标，其中 ~140 个是一次性探针（`tools/*_probe.cpp`）。“把应用全编一遍”
应当是**8 个真实应用**（带 GUI/图标/嵌入的那批），而不是把探针也带上——那会把 30 秒
变成十几分钟，而探针本身由各自的实验驱动。

#### 做法：显式列成员，不自动枚举

```json
"all": { "kind": "group",
         "libraries": ["gallery", "gbcode", "louyue", "caiyun", "jianmu", "xiangqi", "cefu", "gedou"] }
```

- `kind: "group"` 的目标**不编译任何单元**，只是把 `libraries` 里列的成员**依次**构建。
- 复用 `libraries` 字段：它本来描述“本目标依赖哪些其它目标”，group 只是把“链接它们”
  换成“构建它们”（语义写在 `manifest.hpp` 的 `TargetSpec::libraries` 上）。
- **不按 “所有 executable” 自动枚举**：那等于把探针也带上；而“该构建什么”应当是
  清单里的**事实**，不是从 kind 推出来的猜测。

#### 三个刻意选的边界

| 边界 | 为什么 |
|---|---|
| 成员名写错 → **报错**，不静默跳过 | `all` 的全部意义是“一个不漏”；静默跳过会开心返回 0 而少编一个应用 |
| 成员**建不出来**（代码/环境）→ **跳过它、继续建其余**，最后汇总并非 0 退出 | 一个应用因缺料建不出来，不应把其余本可编译的应用一起挡下；但也不能静默地少编一个（见下方 7.5.4） |
| 不允许嵌套 group | 嵌套要额外写环检测与展开顺序，而需求只是“一批应用” |
| 成员**串行**构建，不并行 | 每个成员内部已按 `--jobs` 并行；两个成员同时跑会共享 `build/<档位>/obj/` 与 PCH——实测相撞报 `io: rename ... .o.tmp: No such file or directory` |

### 7.x 目标 kind：`executable` / `library` / `shared` / `group`

四种 kind 的产物与链接方式：

| kind | 产物 | 链接方式 | 用途 |
|---|---|---|---|
| `executable` | `.exe` / 无后缀 | 编译器驱动链接 | 应用与工具 |
| `library` | `.a` | `ar rcs` 归档 | 静态库，链接时并入 |
| **`shared`** | **`.dll` / `.so` / `.dylib`** | **编译器链接 + `-shared`** | **运行时按需加载的插件/可选能力** |
| `group` | 无（不产出） | 不链接 | 把一批目标串起来依次构建 |

#### `shared` 的三个实现要点

1. **后缀看目标平台**（`toolchain.platform`），不看宿主：交叉编 Windows DLL 时
   宿主要拼的仍是 `.dll`。
2. **`-fPIC` 必须在每个翻译单元上生效**（`build()` 里注入 `extra_flags`）。
   只在链接期给是“再给一次”的保险——一个非 PIC 对象混进去，加载时就报
   `relocation R_X86_64_32 ... can not be used when making a shared object`。
   走 `extra_flags` 而不是改 `unit_flags_for`：它已入编译缓存键（改值会正确重编），
   而 `CompileUnit` 不必新增 kind 字段（那会扩散到所有构造点）。
3. **`-fPIC` 与 `-shared` 都必须在 `full_args` 快照之前追加**（见 `link()`
   那段“静默丢弃”的注释）。

#### `shared` 的历史用户：gbcode 的 tree-sitter 语法插件（**已于 2026-12-09 移除**）

tree-sitter 的语法表是**纯只读数据**，体积与语法复杂度成正比：C# 5.2MB /
Swift 4.1MB / Kotlin 4.0MB / Ruby 2.1MB。21 种全链进 exe 时占 **26.5MB
（一个 35.4MB exe 的 75%）**。

当时的处置是分两层：**高频 8 种静态链接**（C/C++/Rust/TS/JS/Python/Markdown/JSON，
零延迟），**其余 13 种打成 `grammars/<语言键>.dll`**，首次真用到才 `dlopen`。
实测 exe 从 **35.44MB → 17.57MB（−50%）**，而 13 种语言的语法表已确认
**不在 exe 里**（按字节指纹核对）。

**这套链路后来整套下线**，原因不是它做得不对，而是**引擎换掉了**：
改成 Monaco/VSCode 的 Monarch 算法后，语法定义变成纯文本 JSON
（82 门语言合计 430KB，直接内嵌），既不需要共享库、也不需要 `dlopen` 降级链。
完整记录见后面的「`st::text::monarch`：gbcode 的语法高亮引擎」。

> `TargetSpec::plugins` 与 `st::dynlib` **保留在框架里**：它们是通用的
> 「大体积只读数据按需加载」能力，与 tree-sitter 无关；只是 gbcode 不再用。

#### 插件随应用一起构建（`TargetSpec::plugins`）

```json
"gbcode": {
  "kind": "executable",
  "plugins": ["c_sharp", "swift", "kotlin", "ruby", "bash", "php",
              "java", "go", "yaml", "css", "lua", "toml", "html"]
}
```

构建可执行目标时，会先把这些 `kind = "shared"` 的目标建出来，再把产物拷到
**产物旁的 `grammars/`**。分发只要整目录拷走。

三项设计约束（都踩过）：

1. **另开字段，不复用 `libraries`**：后者是“链接依赖”（`-L… -l…`），
   且 `link()` 对它的判据是 `dep->kind != "library"` 就报错——
   共享库不是链进产物的，而是运行时加载的。
2. **目标名 = 语言键 = 产物文件名**：三者一致就少一处会静默失配的映射。
   加载器找不到文件时**只退词法器、不报错**，所以任何隐式命名规则
   都是“换个名字就静默失效”的温床。
3. **链接跳过时也必须装插件**：用户清掉 `grammars/` 后再构建时，exe 本身没变
   （链接指纹未变 → 跳过），但那批 `.dll` 确实需要重新拷。
   这条踩过——先删目录再 `st build`，得到“构建成功” 而 `grammars/` 仍不存在。

加载层有两个新增的框架接口：

- **`st::dynlib`**（`include/st/core/dynlib.hpp`）：跨平台的 `open` + `symbol`。
  故意**不做引用计数、不做卸载**——这些场景的生命周期都是进程级，
  而主动 `dlclose` 在有缓存指针指向库内数据时是崩溃来源。
- 平台实现在 `src/core/platform_dynlib_{win32,posix}.cpp`（遵守 §10：
  系统 API 只出现在 `platform_*` 里），整个文件用 `#if defined(_WIN32)` 包住
  ——框架的 `src/**` 会把两个都编。

#### 顺带修掉的一个真 bug（入口丢失）

写 group 的回归测试（最小工程：库级源为空 + 目标级源一个文件）时暴露了按需链接的缺陷：

```cpp
// 错：库级为空、目标级非空时，整个 if 被跳过 → direct_units 只剩空的 units
std::vector<CompileUnit> direct_units = units;
if (!units.empty() && target_units != nullptr) { ... direct_units = *target_units; }
```

于是**目标 `.o` 一个都没传给链接器**，报 `undefined symbol: WinMain`（入口丢了）。
可怕的是它的形状：本仓自己的 `st`（库级与目标级都非空）完全正常，**只有最小工程与小工具
目标会挂**——“大工程好、小工程坏”是最难查的一类。正解是把两部分**合并**进直传集：

```cpp
std::vector<CompileUnit> direct_units = units;
if (target_units != nullptr) direct_units.insert(direct_units.end(), ...);
```

钉住它的用例：`tests/pkg_library_test.cpp` 的 `group_*` 五个（解析/成员写错/嵌套/逐个成员
产物与运行/失败成员跳过）。

### 7.5.4 合成目标里的失败成员：跳过并继续（2026-10-29）

#### 要解决的事

`st build all` 的用途是“把全部真实应用编一遍”。其中一个应用因**环境缺料**建不出来时
（实测现场：格斗的 34 张立绘是本地 AI 生图产出、因体积不入库，别的机器上没有），
旧行为是**首个失败即整体中止**——于是 7 个本是好的应用一个都没编，而使用者只看到
格斗那条报错，很容易误判“整个工程坏了”。

#### 做法：两种失败必须分开

| 失败类型 | 行为 | 为什么 |
|---|---|---|
| **清单配置错**（成员名不存在 / 成员是嵌套 group） | **硬失败**，当场中止 | 那是清单写错。`all` 的意义是“一个应用不漏”，静默跳过就是掩盖 |
| **代码/环境建不出来**（编译错、缺料） | **记录 + 继续**，建完其余后汇总并非 0 退出 | 一个坏了不该拖住其余；但少编一个就是“没成功”，不能静默变绿 |

- 失败清单经 `BuildStats::skipped_members`（`{成员名, 原因}`）交给上层——**不**用
  `unexpected` 返回，否则 CLI 拿不到“哪几个已建成”，而那正是这次改动的全部价值。
- CLI（`tools/stpm/main.cpp`）逐个点名失败成员并给退出码 1。
- 产物汇总行写成 `8 / 9 个目标（成功: …；失败: …）` 而不是只报“1 个目标”。

实测（本机）：插入一个故意编译失败的成员后，`st build all` 输出
`8 / 9 个目标（成功: gallery gbcode louyue caiyun jianmu xiangqi cefu gedou；失败: __skip_probe）`，
退出码 1，其余 8 个产物均正常生成。

### 7.5.5 可选嵌入（`optional_embed`）：缺资源不让构建失败

#### 要解决的事

有一类资源本质上是**可选**的：由本地工具（AI 生图管线）产出、体积大，因体积**不入库**
（`.gitignore` 有全局 `*.png`）。它在产线机器上存在、在克隆机器上**必然**不存在。

旧行为对“声明了却没命中”一律报错（`NotFound`），理由是“路径写错的典型形态”——
那个理由对必顶资源完全正确（静默通过会让运行期 `b::embed<…>()` 撞 `static_assert`，
报错位置在生成样板代码里、几乎无法定位到清单哪一行）。
但它把“没素材”和“清单写错”混为一谈：格斗在缺立绘的机器上**连编译都过不了**，
而它本可降级成矢量画风跑起来。

#### 做法：清单里分两个字段

```json
"embed":          ["apps/gedou/assets/gedou-icon.png", "apps/gedou/assets/gedou-logo.svg"],
"optional_embed": ["apps/gedou/assets/actions/donut-idle.png", "…34 项…"]
```

- **必顶**（`embed`）：未命中 → 硬失败（路径写错的唯一警报）。
- **可选**（`optional_embed`）：未命中的**字面路径** → 生成**零字节占位**，
  于是 `b::embed<"…">()` 照常**编译通过**；运行期解码失败 → 调用方已有的降级路径生效
  （`CharacterPortrait::load` 返回 `valid()==false` → 游戏退回矢量绘制）。
  构建日志**点名**缺了哪些文件（`warn 嵌入资源 [gedou]: 34 项缺失 → 已生成零字节占位`）。
- **为何逐文件列出而不写 `actions/*.png`**：占位的查找键必须是**声明的字面路径**
  （`b::embed<"apps/x/a.png">()` 按它查表）；通配符在缺失时无法预知具体文件名，
  只能记日志跳过。所以需要降级的资源**逐文件写**。
- **为何另起字段而不是给 `embed` 加语法前缀**：路径本身就是查找键字面量，塞标记会把键弄脏。

#### 踩坑：零字节 → 空字面量必须合法

首版 `byte_array_literal({})` 返回空串，填进模板变成 `std::string_view(, 0)`——
**34 个生成单元全部编译失败**，报 `expected primary-expression before '(' token`，
位置在生成代码里，看上去像模板坏了而不是“资源缺失”。
修法：空序列返回 `""`（长度 0 的合法字面量）。
**教训**：单测当时只验到“`generate_embeds` 返回成功 + 查找键在头里”，
没验**生成物能编译**——现在 `pkg_embed_optional_test` 加了一条与模板形状绑定的断言
（`std::string_view(` 之后必须紧跟引号）。

#### 实测

| 场景 | 结果 |
|---|---|
| 立绘全在（本机） | `st build all` → 8/8 目标成功 |
| **立绘全移走**（模拟克隆机器） | `st build gedou` → **成功**，日志 `warn 34 项缺失 → 零字节占位`；`gedou.exe` 启动后打印 `动作立绘缺失，退回矢量绘制`，窗口正常显示 |
| 必顶资源缺失 | 仍硬失败（`pkg_embed_optional_test` 的 `embed_required_missing_fails`） |

钉住它的用例：`tests/pkg_embed_optional_test.cpp` 五个（必顶存在/必顶缺失/可选缺失占位/
可选部分存在/可选通配缺失跳过）。

### 7.6.0 `st::text::monarch`：gbcode 的语法高亮引擎（2026-12-09）

#### 为什么换

gbcode 原用 **tree-sitter** 做结构高亮。它能给语义（`int` 是 `storage.type`、
`std::string` 里谁是命名空间），但代价是每门语言一张几 MB 状态转移表：
21 种语言合计 26.5MB，当时 35MB exe 的 75%；即使后来改成「8 静态 + 13 插件」，
分发仍要多带一个 `grammars/` 目录。

现在改成 **Monaco/VSCode 自己的算法：Monarch（正则 + 状态栈）**。
它的根本优势是**数据与算法分离**：官方 81 门语言的语法就是纯 JSON，
合计 430KB，能直接内嵌进 exe——**exe 里不再有任何语法二进制表**。

| 维度 | tree-sitter（旧） | Monarch（新） |
|---|---|---|
| 内置语言数 | 21（其中 13 门要分发 dll） | **82，全部内置** |
| 语法数据体积 | 26.5MB（或 8.3MB + dll） | **430KB** |
| release exe | 10.06MB | **10.75MB**（+0.69MB） |
| 单行词法（cpp） | 约 6 µs | **9.5 µs** |
| 语义粒度 | 语法树（类型/命名空间） | 词法级（VSCode 编辑器同款） |
| 可选依赖 | 是（`deps/` 不入库，缺了退回词法器） | **否**（数据内嵌） |

体积**反而变大 0.69MB** 是预期的：原来那 8 门静态语法表是**压缩过的二进制**，
而 430KB 的 JSON 是明文，再加上每种语言几十个状态的正则对象。
换到的是「13 个 dll 不再存在」与「语言从 21 门变成 82 门」。

#### 性能：先量，再决定算法形态

Monarch 的匹配模型是「**从当前状态的第一条规则逐条试，取第一条命中**」。
草率实现的代价是灾难性的（libstdc++ 的 `std::regex` 是 NFA 解释器，
单次调用有约 400ns 的**固定**开销，与模式复杂度几乎无关）：

| 实现形态 | cpp 每行 | 说明 |
|---|---|---|
| 朴素逐条试 | 62 µs | 每 token 平均试 160 条规则 |
| + 首字节分桶 | 19 µs | 只试当前字节可能命中的那几条 |
| + 字面量/简单模式手写匹配 | **9.5 µs** | 占 59% 的规则不再走 `std::regex` |
| （对照）框架内置词法器 | 2.7 µs | 纯手写状态机 |
| （对照）tree-sitter | 约 6 µs | 增量解析 |

三项优化的具体做法：

1. **首字节分桶**——编译期为每条规则算「首字符集合」（`FirstSet`），
   再为每个状态建 256 个候选表。关键词：否定字符类 `[^...]` 也能算出**精确**集合
   （取补）——这是收益最大的一类；`(?:\s*)(<)` 这种首原子可 0 次的情形
   还要并入第二原子，否则 ` #  include <io.h>` 里的 `<` 会漏色。
2. **字面量快路径**——实测 3475 条规则里 1270 条（37%）是纯字面量，
   一次 `memcmp` 就该结束，不该动正则引擎。
3. **简单模式手写器**——无分组/无交替/无前瞻的子集（773 条，22%）用
   线状扫描匹配（`SimplePattern`），超出子集就回退 `std::regex`。

#### 单条规则降级（与官方不同的一个刻意选择）

Monarch 源里有裸 `{`/`}`（如 `{#`）、`\u{...}`、超 BMP 的
`[\uE0100-\uE01EF]` 这类 ECMAScript 与 libstdc++ 理解不一致的写法，
实测 **3475 条里 45 条（1.3%）** 编译不过。

官方实现遇到就**整门语言抛错**——那对编辑器不可接受（一个字符的规则
把整门 Python 的着色干掉）。所以这里**只降级那一条**（退成「首字符不吻合就不吃」），
并把原因记进 `MonarchLexer::diagnostics()`。

> 除一次踩坑：降级规则最初的实现是「不吻合也吃掉 1 字节以保证前进」，
> 结果 cpp 的 `annotation` 状态里那条降级规则（能匹配任意文本）
> 排在 `[a-zA-Z0-9_]+` **之前**，把每个字符都吃掉了——`int` 被拆成一堆
> `annotation` token（一行 34 字节产出 20000 个 token）。
> 前进性应由调用方的「没命中就吐单字符」分支保证，而不是降级规则带病前进。

#### 踩过的两个真 bug（都只能靠量尺/对拍找到）

1. **`SimplePattern::match` 失败返回 `npos` 而不是 0**——调用方只检查
   `take == 0`，于是 `npos` 被当成匹配长度，`at += npos` 溢出，
   症状是 **token 区间倒挂**（`[33,32)`）加乒乓刷满 token 上限。
   修法：`match_rule` 里把 `npos` 归一成 0。
2. **`@rematch` 的回拨要判「状态真的换了」**——否则同一位置无限重试。

两个都靠 `tools/gbcode_syntax_shots.py` 与临时 trace 探针定位：
**一色截图 = 高亮没生效**，这是这类改造最需要防的假成功。

3. **CRLF 的行尾 `\r` 会让所有以 `$` 结尾的规则失配**（用户实测报障）。

   调用方按 `\n` 切行，CRLF 文件于是每行都带着尾部 `\r`；而 libstdc++ 的 `$`
   要求字符串**真末尾**，`\r` 挡在那里 → `\/\/.*$` 这类注释规则整条失配，
   退而命中 `@symbols` 吃掉开头几个 `/`，剩下每个字节吐一个 plain token。
   画面是「**注释没颜色 + 中文串成一片白**」，而词法状态完全正常、
   单行单独拿字符串测也是对的——所以这个 bug 只在「按 `\n` 切行的 CRLF 文件」
   里出现，极易误判成「引擎不支持中文」。

   修在**引擎入口**（`tokenize_line` 开头剥掉行尾的 `\r`/`\n`），不是要求
   每个调用方自己切干净——Monaco 官方也没这问题，因为它拿到的是 editor model
   的行内容，本来就不含行尾符。对齐它的语义才是对的位置。
   钉住它的用例：`monarch_crlf_line_endings_do_not_break_dollar_rules`。

   **但剥掉 `\r` 只是防御，不是真修法**。真正的根在 `st::fs::read_text`：
   它剥 BOM 却不归一换行，于是 `\r` 原样进了文本缓冲，而编辑器按**字节偏移**
   定位光标与选区——每行多一个字节，光标移不到行尾、跨行选中选中的是 `\r`、
   列号整体偏一位，行尾还会被当普通字符画出一个方块。

   现在的口径：**读取时适配 CRLF / LF / CR 三种换行，内部与保存统一用 `\n`**。
   读侧（`read_text`）归一，写侧（`write_text`）再兜一层（内容可能不是从
   `read_text` 来的：粘贴的 CRLF、外部生成片段、日志拼接）。
   钉住它的用例：`fs_read_text_normalizes_all_line_endings_to_lf` /
   `fs_write_text_never_emits_carriage_return`。

   ⚠ **不要在引擎里给剥掉的 `\r` 补占位 token**。那样确实让渲染不再画出方块，
   但同时也把「文本没归一」这个真问题盖住了——光标/选区的错位依旧存在。
   引擎侧的防护应当是**无副作用**的。

#### 嵌套括号的彩虹配色

多级嵌套的括如果全用 `punctuation` 一个色，`f(g(h(x)))` 在视觉上是一团平线，
看不出哪对括对应哪对。分层上色是唯一能把**结构**读出来的手段。

实现分三层，每层只做一件小事：

1. **引擎给深度**（`Token::bracket_level`，1 = 最外层）。
   存在 `HighlightState::bracket_depth` 里跨行延续——函数体可能跨几十行，
   每行从头数的话颜色会逐行乱跳。

   为何不按 token 类型事后重建：内建词法器把连续标点打成**一个** `Punctuation`
   token（`is_punct_char` 的 `run_of`），单个括号的边界在里面已经丢了。
   所以深度是**对 token 序列的独立一遍标注**（`highlight_lines` 尾部），
   让内建与 Monarch 两条路径口径一致。

2. **主题给色**（`SyntaxPalette::bracket1..6` + `st::ui::bracket_level()`）。
   6 档是因为**深度差 1 必须异色**；3 档时相邻两层会撞色，看起来像没生效。

3. **渲染取色**（`token_color` 遇 `bracket_level > 0` 优先于 `TokenKind`）。

两个必须知道的坑：

- **`<>` 不参与嵌套**。C++ 模板实参与尖括号在词法上无法区分，算进去会让
  `#include <map>` 变成第 1 层、`std::map<a, b>` 逐层变色——而模板参数并不是
  “嵌套”（VSCode 默认括号配色同样不处理 `<>`）。引擎侧用
  `is_open_bracket` / `is_close_bracket` 两个函数统一排除。

- **外部覆盖要传递深度**。gbcode 走 `apply_external_highlight_overlay`：
  用 Monarch 的 token 覆盖内建词法器结果，且为了幂等会**重新切碎** token
  （分前导/中段/尾部三段重建）。那三处 `text::Token{...}` 构造必须带上
  `bracket_level`，否则左边的括号全部退回 `punctuation`——这是“改了不生效”
  在本次改造里出现过的**唯一**原因（排查绕了很久：引擎对、主题对、渲染对，
  错在中间那个搬运环节）。

钉住它的用例：`monarch_bracket_depth_increments_per_nesting_level`。

#### 缩进参考线（bracket pair guides）

**先分清两套机制**——这是返工四次的根源，它们不是一件事：

| | 依据 | 画法 |
|---|---|---|
| `indentation` | 本行缩进 `ceil(indent / indentSize)` | **每行逐层画** |
| `bracketPairs` | 括号配对 | **一个块一条线，跨行连贯** |

前者在嵌套深的代码上满屏竖线，而且续行对齐（参数折行）会被当成深层嵌套。
本仓用的是后者。

**列的位置**（`getLinesBracketGuides` 原文）：

```js
const guideVisibleColumn =
    Math.min(startVisibleColumn, endVisibleColumn, pair.minVisibleColumnIndentation + 1);
```

即开括列、闭括列、块内最小缩进列——三者取最小。**不是**“深度 × 缩进单位”：
后者假设缩进严格按层递增，而实际代码里 `namespace` 的成员常顶格、参数续行又缩进很深，
算出的列整体错位（实测：线全画在文字上）。

四条观感约束（都是用户逐张截图提的，全部有用例钉住）：

1. **只在块内部画**（`open_line < line < close_line`）——首尾行不画，
   否则线“伸出来”，看起来像指着 `{` 或 `}`。
2. **块内容顶格就不画**（`min_indent_column <= 1`）——顶格块的线必然落在列 0，
   直接压住首字符，而且这种块也没缩进留白可站。
3. **左让一列**（`column - 1`，1 基→0 基）——正好落在缩进留白里；
   再左移一列就会飘到上一个字符的空白中。
4. **1px + 对齐整数像素**（`std::floor`）——1.5px 会摊到两列显得虚而粗；
   1px 若落在半像素上会被抗锯齿摊成两个浅列（实测 244/186/141），对齐后才拿到实色。

**配对必须在编辑器侧对全文扫**，不能复用 `HighlightScan`：编辑器按帧**增量**
词法化（每帧 `kRescanChunkLines` = 8 行），绘制时后面的行往往还没 token；
而一个块常常跨段（开括在第一段、闭括在第三段），分段收集永远配不上对
（实测 30 行文件配对数 = 0，一根线也画不出来）。
所以 `rebuild_bracket_guide_pairs()` 自己跑一遍轻量定界符扫描（跳过行/块注释与字符串），
只在“本轮重扫告一段落”时跑，40000 行 < 3ms。

颜色单开一个主题色位 `indent_guide`：`border_strong` 是给控件边界用的（不透明度 ~19%），
叠在代码底上几乎看不见——而参考线“看不见就等于没有”，但它又必须比正文淡。
两个强度区间不重叠，必须独立一档。

**两档强度**（`syntax.indent_guide` / `syntax.indent_guide_active`，对齐 VSCode 的
`editorIndentGuide.background1` / `activeBackground1`）：

- 常规块用 `indent_guide`；
- **活动块**（光标所在的**最内层**括号对）用 `indent_guide_active`，比常规档明显深一档。
  为何只点亮最内层：嵌套时外层块也会为同一行画线，两档同时点亮就分不出“我在哪一层”
  （与 VSCode 只高亮当前作用域同口径）。
- 同一列被活动块与其它块共占时**取活动那档**（去重时按“列 + 活动优先”排序后 unique）。

值得记下的取舍：VSCode 亮色档的 `background1` 是 `#F7F7F740`，合成到白底上只有 **1.02:1**
（等于看不见）——VSCode 那边靠更深的编辑器底 + 高 DPI 细线弥补。霜天是 1px 整数对齐实线，
照搬就变成“设了等于没设”，所以亮色沿用原先的 `#0000005A`（合成后 1.55:1），暗色照搬
`#8384854D`（对 `#121314` 1.51:1）。活动档同理取“可见”的下限。

同理，**查找两档的底色**（`find_highlight` / `find_active`）在 2026 主题里是 10% / 25% 的蓝，
在代码底上只有 1.2~~1.5:1——“当前是哪个命中”靠底色分不出来。所以当前命中额外画一道
**不透明描写** `syntax.find_active_border`（VSCode 的 `editor.findMatchBorder`），
画在命中盒的上下两缘（左右竖边会压在字符墨迹上）。

钉住它的用例：`code_editor_bracket_guides_paint_inside_blocks_only` /
`code_editor_bracket_guides_are_visible_and_clear_of_glyphs` /
`code_editor_indent_guide_active_is_stronger_than_plain` /
`code_editor_find_active_draws_border_the_others_do_not`。

#### 对齐 VSCode 配色的**唯一正确做法**（2026-12-11，两次返工的代价）

“把编辑器颜色做成 VSCode 那个主题”听起来是照抄 JSON 就行，实际连错两轮，
两轮的根因不同，而**都能靠一条做法避免**：

1. **只读主题 JSON 是不够的——必须按 include 链逐层合并**。
   `2026-light.json` 只覆盖了一部分，`number`/`operator`/`builtin` 全在更底层的
   `light_vs.json` 里。合并规则：`colors` 按键覆盖，`tokenColors` 按文件顺序**累加**
   （后出现的规则优先）。
2. **必须按 TextMate 的匹配语义求值，不能把“某个 scope 的色”当成“某个 token 的色”**。
   规则里的 scope 是**前缀**匹配（`keyword` 命中
   `keyword.control.directive.include.cpp`），同 scope 命中多条时取 **specificity 最高**
   的那条（段数优先、同类取更长）。实际的错法是：看到 `2026-light.json` 里
   `keyword → #CF222E`，就把它当成 C++ 关键字的色——而 C++ 的 `#include` 打的是
   `keyword.control.directive.include.cpp`，在完整链里命中 `keyword.control → #0550AE`。
   症状：`#include` / `namespace` / `class` / `public:` 全部是红的。
3. **权威源用 VSCode 安装目录里那份，不要用别处拷来的副本**。实测：拷来的
   `2026-light.json` 里 `keyword` 那条是 `#CF222E`，安装目录里的同名文件是
   `keyword, keyword.control → #0550AE`——两个文件渲染出来完全不是一回事。
   Windows 路径（带版本哈希子目录）：
   `<VSCode>/<hash>/resources/app/extensions/theme-defaults/themes/`。

**这三件事已经写成了一个脚本**：`tools/vscode_theme_truth.py`。它自动找安装目录、
展开 include 链、按 TextMate 语义求值，输出“token → scope → 生效色 → 命中的规则”
四列表（带来源文件，可回溯）。`--c-check` 直接读 `src/ui/style/theme.cpp` 的赋值逐项比对，
不一致就打印差值与退出码 1——可当 CI 护栏。

**两边无法一一对应的地方要显式记下来**（比硬凑更值钱）。后来已补齐的两处（2026-12-11）：

- **`this` → `TokenKind::Self`**（新类别 + `SyntaxPalette::self` 色位）：
  VSCode 给它 `variable.language.this`（暗色 `#79C0FF`，比常量 `#569CD6` 亮一档）。
  原先归 `Builtin`，暗色下与 `true`/`nullptr` 同色，永远对齐不了。
  现在：内置词法器用 `LanguageSpec::self_keywords` 分表，Monarch 侧在 `cpp.json` 的
  标识符 `cases` 里加了字面量分支 `this → variable.language.this`，
  `monarch_token_kind` 把 `variable.language.*` 首段前缀判为 `Self`。
  主题未给该色位（alpha=0）时**退回 `builtin`**——旧主题文件不写这个键，不能因此变色。
- **函数名**：Monarch 的 `cpp.json` 把**所有**非关键字标识符都打成 `identifier`，
  而 `monarch_token_kind("identifier")` → `Plain`，调用方又把 `Plain` **整条丢弃**——
  于是 `mark(` / `StageTimer(` 在编辑器里是**正文色**，VSCode 里是紫色 `#8250DF`。
  修法在 `apps/gbcode/syntax_boost.cpp`：拿到行文本后补一条**词法级**判定——
  `identifier` 后随 `(` 即 `Function`（与内建词法器 `Spec::function_call` 同一条规则，
  不靠语义猜测）。为何不放进 `monarch_token_kind`：那个函数是**纯映射**，
  拿不到匹配文本与行上下文；把它改成收行文本会污染所有调用方的契约。

> 宏名（`#define` 的名字，VSCode 是 `entity.name.function.preprocessor`）**仍未单开色位**：
> 引擎拆行后它落在 `Plain`。要完全一致需再开一个 `TokenKind`——
> 为一条 `#define` 扩契约不划算，**有意保留**。

钉住它的用例：`syntax_palette_matches_vscode_2026_light` /
`syntax_palette_matches_vscode_2026_dark`（逐项对表，含“命中哪条规则”一列）、
`syntax_preprocessor_directive_shares_keyword_color`（**正是那次 include 全红的直接判据**）、
`syntax_plain_follows_variable_other_not_foreground`（正文色不等于 `colors.foreground`）。

> 这条方法论不只管配色：任何“把另一个实现的取值搬过来”的活，都要先确认
> **那个实现在运行时的求值规则**，而不是读它的配置文件就完事。

#### 接入层（`apps/gbcode/syntax_boost.*`）

对外接口与 tree-sitter 时代**完全一致**（`SyntaxRefresher` / `resolve_now` /
`notify_edit` / `pick_highlight_language`），所以 `page_build.cpp` /
`page_actions.cpp` 的 9 个调用点**零改动**。内部只做三件事：

1. 语言名映射（编辑器口径 `c`/`hpp`/`sh`/`md` → Monaco id `cpp`/`shell`/`markdown`）；
2. 逐行驱动 `tokenize_line`，把行内相对 token 加上行首偏移变成全篇绝对区间；
3. 把 Monarch 的 267 个点分类型名收敛到 19 个 `TokenKind`（`monarch_token_kind`）。

`TokenKind` 为此新增三项：`Regexp`（正则字面量）、`Variable`（`$foo`/`{{ x }}`）、
`Meta`（预处理指令体、`<?php` 标签）。三项都不新增主题色位，而是按 VSCode 的
实际观感归并到既有色（正则→字符串色、变量→内建色、元信息→预处理器色）——
主题的色位是一套要维护的契约，能不加就不加。

#### 钉住它的东西

- `tests/text_monarch_test.cpp`：17 个用例，覆盖官方期望对照（cpp/python/rust/
  json/javascript 的 token 类型逐项比对）、引擎不变量（行内 token 无空洞、
  状态可复现、块注释跨行）、类型映射（含 `TokenKind` 枚举顺序与整数常量的一致性）。
- `tools/gbcode_syntax_shots.py`：无头截图四种语言并统计颜色种数，给人工过目。
- `tests/gbcode_syntax_refresher_test.cpp` 等原有节流用例**不变也应通过**
  （接口没变）。

### 7.6 CLI
| 命令 | 作用 |
|---|---|
| `st init <name>` | 生成工程骨架 |
| `st build [target] [--profile dev\|quick\|debug\|release\|san] [--locked] [-j N] [--jobs-large N] [--max-memory MiB]` | 构建。目标省略 = 只编库级源；**`st build all` = 构建全部真实应用**（清单里的 `kind: "group"` 合成目标，不含 ~140 个一次性探针，见 §7.5.3） |
| `st run <target> [args…]` | 构建并运行。**壳层源码未改时跳过构建**（XML/JS 是运行期读的，改它们不用编；判据：目标第一条 `sources` 比产物新不新，`--force` 强制重建）——改文件即生效见 §4.2.28 |
| `st test [filter] [--san] [--slow] [--test-jobs N]` | 构建并运行单测（含 sanitizer 档）；`--list` 只列用例不跑；`--format junit [--junit-out 路径]` 写逐用例 XML 报告（CI 消费）；**`--slow` 额外跑慢/环境敏感用例**（默认跳过，见 §8.5）；**`--test-jobs N` 把用例分给 N 个测试进程并行跑**（默认 = 硬件并发/2、上限 16；JUnit 报告由父进程合并） |
| `st lint [--explain <rule>]` | 禁令静态扫描（`CONVENTIONS.md` §8） |
| `st check [--toolchain <名>]` | **只检查不产出**（`-fsyntax-only`）：不写 `.o`/`.d`、不读 PCH、不用共享对象缓存、不链接。与 `build` 走**同一段**单元枚举与标志组装（`options.check_only`），所以"检查过了"就是"编得过"。主要用途是**跨编译器门禁**（`--toolchain=clang`），见 `docs/BUILD_CHECK.md` |
| `st add <spec>` / `st remove <name>` | 依赖增删（改清单 + 重求解 + 写 lock；**规划中**，CLI 尚未接线） |
| `st fetch` / `st sync` | 获取依赖 / 同步 lock（**规划中**；当前 HTTP 仅明文 + 解包未实现，实际可用源为 path） |
| `st tree` / `st audit` / `st outdated` | 依赖树 / 校验和与许可证字段复核 / 版本检查（**规划中**，CLI 尚未接线，见 `docs/BACKLOG.md`） |
| `st clean [--all]` | 删除 `build/` 各档产物（`--all` 连共享对象缓存一起清） |
| `st doctor` | 环境自检（编译器、字体、显示后端、GPU、TLS、缓存；报告内存上限、CPU 配额与推导出的并发） |

### 7.6.1 MicroPython 接入：`nlr_push` 必须 `naked`（2026-11-05）

**现象**：`three_view_dispatches_py_to_bpy_and_js_to_three` 单跑即死（`0xC0000005`），
单进程全量 `st_tests.exe` 跑到它就中止；而**分片模式反而能过**（其他分片不碰 mp）。
日志里一句有用的信息也没有。

**根因**（`third_party/micropython/py/nlrx64.c`）：

```c
unsigned int nlr_push(nlr_buf_t *nlr) {
    __asm volatile (
        "movq   (%rsp), %rax   \n"   // ← 取**返回地址**：只有 naked 函数才成立
        "movq   %rax, 16(%rcx) \n"   //   存进 nlr->regs[0]
        ...
        "jmp    nlr_push_tail  \n");
```

上游用 `#if !MICROPY_NLR_OS_WINDOWS` 包住 `USE_NAKED` 的定义，于是**Windows/MinGW
下既不 `naked` 也不 `omit-frame-pointer`**，GCC 默认插入 `push %rbp; mov %rsp,%rbp`：
`(%rsp)` 变成「刚存进去的 rbp」，被当成返回地址写进 `nlr->regs[0]`。
`nlr_jump` 把那个值写回栈再 `ret`，执行流就跳进了数据区。

**为何症状极度误导**：`st_mp_init()` 内部 `register_extra_modules()` 第一件事
就是 `nlr_push`（装载 bpy 兼容层），所以**一启用 MicroPython 就崩**；
崩溃地址落在 `0x15fcd0` 这类远低于 `.text` 基址（`0x140001000`）的地方，
从报错里看不出跟“帧指针”有关。

**修法**：去掉 `#if !MICROPY_NLR_OS_WINDOWS`，让 Windows 也走 `naked`
（仅对不支持 `naked` 的老 GCC 退回 `omit-frame-pointer`）。

**判据（可复算）**：

```sh
objdump -d build/debug/obj/*micropython_py_nlrx64.c.o | grep -A2 '<nlr_push>:'
# 正确：0: 48 8b 04 24   mov (%rsp),%rax
# 错误：0: 55            push %rbp      ← 就是这个
```

回归用例：`tests/mp_nlr_push_test.cpp`（3 条，其中一条**故意抛 Python 异常**
以强制走 `nlr_jump`——不抛异常就永远测不到被写坏的 `regs[0]`）。
逆向验证：`tools/nlr_push_reverse_verify.py`（回退→机器码变 `push %rbp` 且用例变红→恢复全绿）。

**两条附带的工程教训**：

1. **`third_party_sources` 的改动不触发重链**（见 BACKLOG P1）：对象重编了、
   `.meta` 变了，产物却可能仍是旧的。本缺陷的定位里，“到底跑的是哪份代码”
   一度成为主要障碍。**改第三方源后必须删产物再重建**。
2. **“跑一段脚本不崩”不是充分判据**：`nlr_push` 写坏的是 `regs[0]`，
   只要不发生 `nlr_jump`（没有 Python 异常）就永远用不到它——脚本正常跑完，
   测试恒绿，缺陷原样留着。所以判据必须**覆盖异常路径**，或者直接断言
   **机器码形态**。

### 7.7 引导（bootstrap）
`st` 自身是 C++ 程序：`bootstrap.sh` 用最朴素的编译器调用把 `tools/stpm/*.cpp` + 所需 `src/core/*` + `src/ext/*` 编成 `build/bin/st`（唯一非 st 构建入口）；此后一切（含 `st` 自身重建）由 `st build` 完成。

### 7.8 编译期资源嵌入（battery::embed）

上游 [`batterycenter/embed`](https://github.com/batterycenter/embed)（Apache-2.0，v1.2.19）
把资源文件在编译期变成字节数组，接口是 `b::embed<"path">()`——**路径写错在编译期就报错**，
开发期还能热重载（磁盘文件变了就回调）。

它与我们的构建哲学有一处正面冲突：上游是**一个 CMake 文件**，而本框架用 stpm **取代** CMake。
解法是按职责切开：

| 部分 | 处置 |
|---|---|
| 运行时（`embed_impl.cpp`，热重载） | **原样内联**（`third_party/battery/`），编译进目标 |
| 头模板 / 单文件模板 | 内联为模板（占位符语义与上游逐字一致） |
| 生成逻辑（上游的 CMake） | **由 `st build` 原生实现**（`src/pkg/embed.cpp`） |

于是拿到与上游**相同的 API** 且零 CMake 依赖：

```cpp
#include "battery/embed.hpp"                 // stpm 生成到 build/<profile>/embed/.../include/
b::embed<"apps/gallery/assets/about.txt">().str()   // 编译期路径检查 + 嵌好的字节
```

语义与上游逐项对齐（标识符规则 `tolower(target_path)`、查找键 = 使用者书写的相对路径、
编译期 `static_assert`、`B_PRODUCTION_MODE` 关闭热重载并去掉绝对路径）。清单声明：

- **目标级** `targets.<名>.embed`：应用自己的资源（标识符前缀 = 目标名）；
- **工程级** `embed`：框架自身要用的资源（如脚本运行时前置，前缀 = 工程名）。

两个实现要点（都有实际教训）：

- **字节数组用八进制转义**（`\NNN`，固定三位）：C++ 的 `\x` 会**贪婪**吃掉后续十六进制字符，
  八进制从语法上不可能歧义；
- **运行时实现只编译一次**（库有嵌入时归库，否则归目标）：两边都带会让同一个可执行文件
  出现两份进程级全局表（实测链接期 duplicate symbol），热重载表也会分裂。

### 7.9 交叉编译（Linux 上产出 Windows/macOS 程序）

**为什么要有**：框架的目标平台是三平台，而开发机通常只有 Linux。
"Windows 分支是否正确"这件事在 Linux 上**永远测不出来**——
本轮实测就抓到了一批只存在于 Windows 分支的问题：

| 类型 | 实例 |
|---|---|
| 平台 API 不存在 | `::getpid()`（控制通道 `hello`）→ 交叉编译直接报 `has not been declared` |
| 从未被编译的代码攒了质量问题 | Windows 分支里的 `nodiscard` 忽略返回值、`-Wunused-but-set-variable`（`-Werror` 下直接失败） |
| 宿主宏误判目标 | `default_system_libs()` 用 `#if defined(_WIN32)` 判的是**宿主**（Linux 恒为假），给 Windows 目标链上了 `-lpthread -ldl -lm` |

**怎么用**：工具链在 `st.pkg` 的 `toolchains` 段声明，`--toolchain=<名>` 启用。

```jsonc
"toolchains": {
  "mingw": {
    "compiler": "x86_64-w64-mingw32-g++",
    "c_compiler": "x86_64-w64-mingw32-gcc",
    "platform": "windows",
    "system_libs": ["ws2_32", "winpthread"],     // 接管（不再追加 linux 的 pthread/dl/m）
    "defines": ["_WIN32_WINNT=0x0601", "WINVER=0x0601"],
    "executable_suffix": ".exe",                  // 产物带后缀，Windows 才认它是程序
    "extra_flags": ["-static-libgcc", "-static-libstdc++"]
  }
}
```

```bash
st build gallery --toolchain=mingw        # → build/dev-mingw/bin/gallery.exe（PE32+）
st build st --toolchain=mingw             # 工具链自身也交叉编一遍（覆盖只被 stpm 用到的平台层）
st run gallery --toolchain=mingw          # 宿主==目标才执行；否则拒绝并提示在目标平台运行
st doctor                                 # 探测清单声明的工具链是否真的装了
```

mingw 交叉编译在**发布前手工执行**（`st build gallery --toolchain=mingw` 与
`st build st --toolchain=mingw`）——这是 Windows 分支唯一的验证手段。

> 曾有一个三平台 CI 工作流（`.github/workflows/shuangtian-ci.yml`）负责跑这套命令，
> 但它**自建立起从未实际启用**，不产生任何门禁作用；已于 2026-10 删除（理由与教训见 `docs/BACKLOG.md`）。
> 也就是说：**交叉编译与三平台验证目前没有自动防线**，属于提交前的手工纪律。

**关键设计点**：

| 点 | 理由 |
|---|---|
| 目录隔离 `build/<档位>-<工具链>/` | PCH 是按"编译器 + 目标"生成的；对象/嵌入生成物混用会得到难解的编译错误 |
| 系统库**整体接管**（工具链声明了就不追加本机默认） | 一份清单服务多平台，"本机需要哪些库"对目标可能是错的甚至不存在 |
| 交叉编译不套 `-fuse-ld=lld/mold` | 宿主装的链接器不一定支持目标格式 |
| `st test`/`st run --toolchain` 按**目标平台是否等于宿主**决定能否执行 | 目标≠宿主：拒绝并提示"请在目标平台运行"（比 `Exec format error` 可读）；**目标==宿主放行**——Windows 宿主上的 mingw 档产出本机可执行的 PE，`st test --toolchain=mingw` 应照常跑（此前按"交叉即不可执行"一刀切，误拒了 Windows→Windows 场景） |
| C 源沿用同一编译器 + `-x c` | 不引入第二套工具链（mingw 的 `g++ -x c` 即可编 QuickJS） |

> 顺带：交叉编译是**平台分支的强制验证手段**。`CONVENTIONS §10` 因此规定
> "改了平台分支就要交叉编译一次"——这是唯一能发现 Windows 分支问题的途径。

### 7.10 独立工程引用框架（源码级依赖）

**纳入方式**：清单里写 `"framework": { "path": "…" }`，构建时把框架的**库部分**并入本工程的构建图。
不做"预编译库 + 安装步骤"：安装位置、ABI/编译器版本、交叉编译两套产物都是持续的麻烦；
源码级引用**无需安装、始终同版本、离线可构建、交叉编译天然生效**。

| 并入 | 不并入 |
|---|---|
| 框架源（排除 `src/pkg/*`）、包含目录、严格标志与宏 | 框架的 `targets`（那是框架自己的示例/工具） |
| 第三方 C 源（QuickJS：按第三方放宽告警、不插桩） | 框架的 `tests`（引用方不跑框架单测） |
| 编译期嵌入（`script_api.js`）、系统库 | `src/pkg/*`（工具链实现，应用用不到） |
| 交叉编译工具链（引用方同名可覆盖） | —— |

**嵌入的按单元分发**（关键约束）：框架与工程各自生成 `battery/embed.hpp`，
且**只下发给各自的编译单元**。若两者的包含目录同时出现在一个编译单元的命令行上，
先命中的赢、另一方的资源会 `static_assert` 失败（"No such file"）。
因此框架目录里有框架的嵌入头，工程目录里有工程的，互不可见——跨边界引用对方资源不受支持。

**工具链继承**：目标平台要哪些系统库（`ws2_32`/`gdi32`/`user32`）、要什么宏（`_WIN32_WINNT`）
是"框架与平台如何配合"的知识，不该要求引用方知道。工程想覆盖就自己声明同名工具链。

### 7.11 共享对象缓存

**动机**：源码级依赖的代价是"每个工程首次要编框架源"。缓存把这份代价摊掉。

| 项 | 取值 |
|---|---|
| 位置 | `{ST_HOME:-~/.shuangtian}/cache/objects/<键>/unit.{o,d}`（`ST_HOME` 缺省 `~/.shuangtian`） |
| 键 | 编译命令（编译器 + 全部标志/宏/包含目录 + 源路径 + 语言 + 第三方/框架标记），**排除 `-o`/`-MF`** |
| 有效性 | 复用增量构建那一套：缓存对象带 `.d` 依赖清单，**没有任何依赖比它新**才算命中 |
| 关闭 | `ST_NO_CACHE=1`（测量干净耗时用） |

**为什么框架单元用"框架自己的标志集"编译**：缓存键里绝不能有工程相关的东西。
若框架单元照抄工程的 `-I<工程目录>`/`-D<工程宏>`，键会随工程变化 → 缓存永不命中
（实测：第二个工程 30 s 全量重编）。因此框架单元：

- 只带框架自己的包含目录（`include` / `third_party`）与框架的宏；
- **不吃工程的 PCH**（PCH 路径里带着工程目录）；
- 语义上也更对：框架源不该被引用方的同名头影响。

**但档位标志必须带上**（`-O2/-O1/-DNDEBUG/-g` 与 `-ffunction-sections -fdata-sections`）：
它们是“所有单元一致”的口径，与工程私有宏无关。漏传会三层同时失效且**全部静默**——
框架代码退回 `-O0`、`--gc-sections` 失去粒度（未引用代码整段进产物）、框架单元不再命中 PCH。
实测代价：`xiangqi` release **6.30 → 10.09 MB（+60%）**。
因此 `make_framework_flags` 的第 4 个形参（`profile_flags_list`）两处调用点都必须传档位标志；
收到空列表时它会记 `ST_LOG_ERROR`（回归：`tests/pkg_framework_profile_flags_test.cpp`）。

实测：新工程冷构建 ≈ 30 s，第二个工程 ≈ 4 s（59/60 单元命中）。

### 7.12 框架库预构建（fwlib）：一次编译、全部应用复用

**动机**：上节的共享对象缓存只能摊掉“同一个工程重编”，**摊不掉“新工程首次”**。
二十个应用就是二十次 388 个框架单元的全量重编。

实测（2026-12-02，dev-tools）：全量 dev 构建 **252.9 s**，其中框架占绝大部分；
`build/dev/obj` **941.9 MB**（6 个 `_library_units_*.a` 各占 128~151 MB，
它们 99% 的字节是同一批框架对象的重复拷贝）。框架仓自身更到 **2486 MB / 5084 文件**。

**根因（两处，都是“键里带了工程身份”）**：

1. **PCH 身份含应用私有项**。PCH 的 stamp 包含“创建标志 + 包含目录”，
   而应用侧算出来的那套带 `-I<应用目录>` 与应用自己的 `-W*`——
   于是 A 工程建成、B 工程判无效重建、A 又判无效……
   实测：同一个 `cache/pch/<键>` 里的 108 MB `.gch` 被反复塌写。
2. **框架标志集取了引用方清单**。`make_framework_flags` 收的是 `manifest`
   而不是框架清单 —— 框架单元丢框架自己的告警集与宏，且随应用漂移。

**机制**：框架源编成**两份归档**，放框架目录下（不可写时回退全局缓存）：

| 归档 | 内容 | 为何这样分 |
|---|---|---|
| `base.a` | 全部框架源 + 框架第三方源 + 框架嵌入，**不带任何 `ST_NO_*`** | 与能力宏无关，所有应用共享同一份 |
| `cap-<flavor>.a` | `st.pkg` 声明的 `capability_sources` | 它们内含 `#ifdef ST_NO_*`，必须按宏组合各一套 |

基库**必须排除**能力敏感源：否则两份归档各有一个 `app.o`，链接期谁先被拉取
就会把另一份的整组符号挡在外面（`undefined` 或 `multiple definition`）。

`capability_sources` 由框架清单**显式声明**（当前 4 个）：`src/app/app.cpp`、
`src/control/server.cpp`、`src/raster/three_runtime.cpp`、`src/text/text.cpp`。
漏登记的代价是反方向的（宏在该文件上静默失效），所以构建器会扫一遍框架源、
发现未声明的 `#ifdef ST_NO_*` 用法就告警（`verify_capability_sources`）。

**链接顺序**：`[目标 .o] [应用归档] [cap.a base.a]`，后两个用
`-Wl,--start-group … -Wl,--end-group` 包住。为何必须：两份归档**必然互相引用**
（cap 的 `app.o` 调基库组件，基库组件又回 cap 取带宏开关的工厂），而单趟归档扫描是
单向的。darwin 的 ld64 不认 `--start-group`，用**重复列一遍**达到同样效果。

**新鲜度**：归档旁 `.stamp` = 框架标志集指纹 + 成员清单。单元级增量（改了哪个源/哪个头）
仍由 `needs_rebuild` 的 `.flags`/`.meta` 负责——这里不引入第二套判定逻辑。

**PCH 的第二步修正**：PCH 的内容（`include/st/pch.hpp`）**只含标准库与
`st/core/cxx.hpp`**，与“哪个工程在编”无关。所以创建口径固定为
`pch_creating_flags(framework_flags->flags)`——框架库与应用侧走**同一个表达式**，
stamp 必然相等，一份 `.gch` 被全部复用。
> ⚠ 目录键里也绝不能加 `framework_scope` 这类“替谁编”的信息：
> 一旦加了就变成两个目录、两份 `.gch`、两个 `pch_token` ⇒ **框架单元下一轮全部重编**
>（实测 394 单元里重编 237 个，比不用 PCH 还差）。

**退路**（任一成立就退回源码级编译，与旧版一致）：
`--no-framework-lib` / `ST_NO_FRAMEWORK_LIB=1`；框架目录里读不到 `st.pkg`；
框架库构建失败（编译器/磁盘/权限）——“编得慢”可以接受，“编不出来”不行。

| 指标 | 改造前 | 改造后 |
|---|---|---|
| dev-tools 冷构建（dev） | 252.9 s | **11 s** |
| dev-tools 增量（无改动） | 3.7 s | **1.5 s** |
| dev-tools 编译单元 | 414（388 框架） | **20（0 框架）** |
| dev-tools `build/dev/obj` | 941.9 MB | **14.3 MB** |
| 框架仓 `build/dev/obj` | 2486 MB / 5084 文件 | **10 MB / 57 文件** |
| 框架仓单个应用（gallery） | 392 单元 | **14 单元** |

**回归**：`tests/pkg_capability_sources_test.cpp`（清单字段：解析/缺省/往返/展开）；
`st doctor` 会报各档框架库的归档数与体积；构建日志每轮一行
`框架库 复用/更新：N 单元（重编 M）`。

## 8. 工程实践：无头开发闭环与实现现状

> 本节记的是「怎么把它做出来的」：无头闭环（8）、示例检验（8.1）、
> 真实缺陷清单（8.2）、两条渲染路线的落地（8.3/8.4）、验证体系（8.5）。
> 接口与契约在 §4–§7，这里只放**实践与现状**。

```
① st build                          # 编译框架与应用
② st run gallery --st-headless --st-control-port 0 --st-control-file .st/ctl.json
                                    # 无窗口启动；端口自动分配并写入文件
③ 歌白 shuangtian 子代理（或任意 TCP 客户端）：
   tree / find / get / visual       # 看清结构
   capture --encode file           # 截图落盘 → 直接看图核验美观
   set / invoke / input.*           # 改状态、点击、输入
   wait / metrics                   # 等就绪、看性能
④ 改代码 → st build → 重启 → 复验（闭环）
```
关键点：**无头后端 + 软件光栅器**保证像素结果与有窗口时一致；`capture` 落盘的 PNG 即是最终外观。

### 8.1 应用（用真实应用检验框架）

框架自带**四个功能完整**的应用（`apps/`），分别对应四个职责面：

| 应用 | 定位 | 检验点 |
|---|---|---|
| `gallery` | **组件集 / 设计系统巡检**：导航、统计卡、按钮矩阵、图标墙、表单、列表、进度条、主题与 DPI 切换、截图 | 组件库完整度、设计令牌一致性、DPI 正确性、控制通道可达性 |
| `gbcode` | **VSCode 式代码编辑器**：标题栏/菜单栏/**常驻**活动栏+可收起侧栏（资源管理器·搜索·源代码管理·运行·扩展）/多标签编辑区（修改点、可关闭）/底部面板（**真终端**：多会话标签栏——标签默认 shell 名、`OSC` 标题实时覆盖、尾部动作钮（清屏/中止/收起）+ 回看滚动条 + 隐藏保留会话的面板显隐）/状态栏；命令面板（Ctrl+Shift+P）、**打开文件夹换工作区**（Ctrl+Shift+O）、全局快捷键、8 种内置语言 + 自定义语言 `stlog` | **易用性**（一个 IDE 形态界面 ≈ 数百行声明式组装，全部用内置组件，零自绘）、**组件库覆盖度**（MenuBar/Tabs/Tree/List/Overlay/快捷键在同一真实形态下的协同）、**控制通道全链路**（多编辑器实例的属性面与动作） |
| **`louyue` 镂月** | **图像编辑器 + 海报生成器（含素材块）**：左工具栏（移动=平移模式/画笔/橡皮/油漆桶/吸管/选区/裁切）+ 中央**自绘画布**（内置 Viewport 外壳：棋盘格底、缩放档位 25%~800%（`snap_zoom` 吸附收口）、中键/移动工具拖拽平移）+ 右侧**海报面板**（控制权开关/应用/导出/日志）、图层列表与内置 ColorPicker + 状态栏；控制面 `#poster`（`LouyuePoster`）给出 `apply_poster`/`export_png`/**`edit_lock`** 与 `poster`/`blocks`/`edit_locked` 属性 | **像素 / 光栅创作面 + 作品生成面**：PNG 编解码**往返**首次跑在真实用户路径（此前只有单测）、**九种混合模式**首次在真实界面里被人眼与像素断言同时检验、撤销栈（命令式，非整图快照）；**作品级真值**（`PosterScript` → 图层投影）双尺寸渲染 + **素材块**（`AssetLibrary`：cover/contain/圆角/叠色）；**双层编辑权约束**（与裁云同构：`Document::can_edit()` + UI 置灰 + 人可自己拨开关） |
| **`caiyun` 裁云** | **AI 驱动的视频生成器**（2026-10-17 从“剪辑器”升级为“AI 控制生成 + 人工微调”，2026-10-17 补 **AI 控制态**）：真值源是**导演脚本**（JSON 分镜：场景模板/文案/配色/节奏/配乐/旁白），`Project::apply_script` 投影成时间轴片段（一场景一片段）；上预览监视器 + 时间码 + 传输控制；左**AI 导演面板**（脚本路径/应用/渲染/进度/日志）、右属性检查器；下**内置 TimelineView 薄适配器**；控制面 `#director` 给出 `apply_script`/`render`/**`edit_lock`** 动作与 `render_stage`/`render_progress`/**`edit_locked`** 属性 | **时间 / 动效应用面 + AI 生成面**：唯一由应用时间轴驱动**持续动画**的示例；**确定性帧哈希**；**成片管线**（导演脚本 → 16 路并行帧序列 → 配乐 + 旁白 ducking → ffmpeg 封装）；**素材背景**（cover + 压暗 + Ken Burns）；**双层的编辑权约束**示范（数据层 `can_edit()` 全入口门禁 + UI 层 `set_enabled` 置灰）——「AI 在改时人只能看」不能只靠 UI |

两个新应用都由 `dsl::custom<T>` 逃生舱**持自绘元素**（壳声明式 + 高频自绘面不
进重组树，与 `gbcode` 持 `CodeEditor` 同构）——注：caiyun 的时间轴已于 2026-10-16
换为内置 `st::ui::TimelineView` 的薄适配器（不再是自绘元素，但仍在 `custom<T>`
逃生舱里持它），并且都对外暴露**命令式动作面**
（`stroke`/`export`/`split`/`ripple_delete`…）——于是控制通道可以“命令式地做一个
真实操作 → 用截图或导出的像素做断言”，这是无头闭环里杀伤力最大的靶场形态。

`gbcode` 的**活动栏与侧栏是两个独立的东西**（2026-10-07 分开）：活动栏是“能去哪儿”的入口，
**常驻**（切视图的唯一途径）；侧栏是“当前视图的内容”，受 `Ctrl+B` / 点当前项控制开合。
曾把两者绑在一个 `sidebar_visible_` 上，关掉侧栏连入口一起消失——再想换视图只能靠快捷键。
活动栏选中态只取决于“当前是哪个视图”（与侧栏展开与否无关），收起时该项**仍高亮**，
用户才知道收起来的是哪一栏。

**「打开文件夹…」= 换工作区**（`Ctrl+Shift+O` / 文件菜单 / 命令面板）：走 `FileDialog::Mode::Directory`，
确认后语义与 VSCode 一致——**已打开的标签保留**（换的是资源树的根，不是关项目）、
展开状态重置、标题栏与状态栏跟着换名字。目标必须是存在的目录（不满足时写状态栏，不弹窗打断）。

**会话持久化：最近打开 + 关窗恢复**（2026-10-12，`session_store.hpp`）：
- 落盘位置 `{ST_HOME:-~/.shuangtian}/gbcode/session.json`（`st::Json`，键序稳定可 diff；
  e2e 用 `ST_HOME` 重定向，不碰真实用户数据）；
- **最近打开**：`open_path` / `switch_workspace`（含 `--workspace` 启动）埋点 MRU（去重上限 10）；
  入口三处——文件菜单尾部「最近打开」小节（各自前 5，不用子菜单：`MenuPanel` 的 children
  只画箭头无交互）、命令面板头部（完整 10 条）、以及下次启动的会话恢复；
- **关窗恢复**：`shutdown()` 里保存（工作区 / 资源树展开的目录 / 真实文件标签 / 活动项 / 光标——
  脏文件只存路径不存内容，内容以磁盘为准）；无 `--workspace` 且无 `--open` 启动时恢复
  （命令行意图优先，VSCode 同语义）；缺失文件/目录跳过，光标用 pending 跳转机制落地；
- **新窗口默认是诚实的空态**：工作区**缺省为空**（不再拿当前工作目录充数——双击启动时 cwd 常是
  可执行文件目录，几百 MB 的构建产物会被当工作区扫一遍）；没会话就不打开任何文件或目录。
- **展开目录也存**（`expanded_dirs`，相对工作区根的路径）：展开状态是用户整理好的导航位置，
  重开后一层层点回去是白丢的工作；存相对路径使工作区被移动/改名后仍能对上。恢复在
  `switch_workspace`（它会重置展开）之后回填，只收磁盘上仍在的目录。
- **「是否恢复」与「能否写回」是两件事**：普通启动两者都做；`--workspace` 只写回不恢复；
  **只给 `--open`**（一次性查看）两者都不做——否则看完关窗就把用户的工程会话覆盖成
  “无工作区 + 一个临时文件”。判据：`session_writable_ = 有 --workspace || 无 --open`。
- 回归：`tests/gbcode_session_store_test.cpp`（往返含 `expanded_dirs`、失败安全、MRU 语义）
  + `tools/gbcode_e2e_session.py` 四轮（空态 / 开文件+展开目录后退 / 重启断言全恢复 /
  `--open` 一次性查看不覆盖会话）；三条修复都做过回退变红的逆向验证。

`gbcode` 的重写史本身是框架演进的一个注脚（详见 §8.1.1）：早期版本靠**自绘定制组件**（Markdown 编辑器 `mdeditor` 的 SourceView/OutlinePanel/SplitHandle/StatsBar）验证扩展点闭环；重写后同样的 IDE 形态**全部由内置组件组装**——证明组件库覆盖度已从"能扩展出来"进化到"开箱即有"。

### 8.1.1 演进反推：从两个示例看组件库的下一步

把示例更替当成一次**对框架的测量**：同一形态（桌面 IDE）在两个时代用两种写法实现，差值就是框架这两年的实际演进；而新写法里仍然要"绕一绕"的地方，就是下一步该长的能力。反推结论（按证据强度排序）：

**① 已经闭环的：扩展点 → 内置化**
- mdeditor 时代（已删除）：四个自绘组件（SourceView/OutlinePanel/SplitHandle/StatsBar）只用 `Element` 四扩展点写成——证明"框架没给的也能长出来"；
- VSCode 重写：同样的编辑器形态零自绘——Tabs（key 同步/修改点/可关闭/溢出滚动）、Tree、MenuBar+MenuPanel、List、Overlay、register_shortcut 全部内置；
- 演进方向被验证：**组件先在示例里自绘验证形态，形态稳定后内置化**。这条路径本身就是框架的扩展策略。

**①.1 镂月裁云的新一轮反推（2026-10-09）**

两个新示例同样给出了“仍然要绕一绕”的地方。按已处置/待做分开：

- **已当场修**（均配了回归测试与逆向验证）：`Canvas::draw_canvas` 忽略
  `DrawOptions::blend`（九种混合模式里八种静默退化成普通叠加——**界面上完全看不出**，
  只有导出后逐像素比对才能发现，见 §5.0.5）；`custom<T>` 只认内置组件表，
  示例级自绘组件无法接入（新增 `dsl::register_element_type<T>`，见 §5.2）；
- **待做（进 BACKLOG）**：取色器组件（`ColorPicker`）、画笔输入原语（指针捕获/高频
  事件合并）、撤销栈原语（`UndoStack`）、视口容器（缩放/平移/棋盘格底）、
  **Timeline 组件**（多轨道/标尺/播放头/修剪手柄/吸附——最大件）、时间码格式化
  工具（本次已在 `apps/caiyun/project.cpp` 落地 `format_timecode`，内置化时移入框架）。
  另：`Element` 的 `hit_test`（返回 `bool`）这个**名字**会拦住自绘组件自己的命中
  判定（时间轴只好叫 `grab_at`）——名字冲突本身不是缺陷，但值得在文档里提醒。

**② 被编辑器形态逼出来的能力（ui_root.hpp 注释自证）**
- `register_shortcut`（快捷键表先于焦点链）：注释明写"编辑器形态的 Ctrl+S/Ctrl+W/Ctrl+Tab 需要先于一切组件的落点"——没有这个，文本组件吞键后全局快捷键永远不可靠；
- `Tabs::sync_tabs`（按 key 对齐、保留修改点与活动态）：多标签编辑是它存在的直接理由；
- `OverlayLayout::FillViewport`：注释明写"每个应用重复造轮子的历史缺口"——命令面板/模态遮罩的标准形态。

**③ 重写中暴露、仍需演进的缺口**
- ~~**SplitView 内置化**~~（2026-10-02 已落地：框架组件 `SplitView` + gbcode 迁移，
  见 §4.5 `v0.1.5 补全的组件能力`；迁移中发现并修复一个框架交互缺口——
  `MouseUp` 此前只投递给**释放点的命中元素**，拖出手柄后释放会"卡在拖拽态"，
  现与 `MouseMove` 同契约：`pressed_` 元素优先收 MouseUp）；
- ~~**单行 Input 的动作面**~~（2026-10-02 已落地：`invoke submit/activate/clear`
  与 TextArea 对齐；此前只有键盘 Enter 路径能提交，自动化 `invoke submit` 返回
  unsupported——测试 `ui_input_invoke_*` 3 用例 + `tools/input_action_e2e.py` 端到端）；
 - ~~**桌面窗框/标题栏**~~（**已落地**：窗框一律自绘——`ui::TitleBar` + `ui::WindowControl` 端口 +
   `shell::Backend` 窗口控制接口；`CONVENTIONS.md` §10 第 7 条，实现要点与验证见 §4.6）；
 - ~~**拖动缩放时的畸变**~~（**已落地**：旧设计为治卡顿而“拖动中拉伸贴满、松手才重建”，
   用户实测“宽度/高度被拉伸扭曲”——不逐帧真重绘就必然如此。三笔成本拆解、
   两个护栏（重入 / 禁止抽消息）与逐像素回归口径见 **§4.6.1**）；

- **命令面板通用组件**：本次在示例里手写了 CommandPalette（FillViewport + 过滤列表 + 键盘导航）——与 MenuPanel/SelectPanel 同族，值得内置为 `CommandPalette`；
- **虚拟化长列表**：终端/输出面板用 ScrollView + Text 累积全文，日志长了会退化——需要虚拟化 List（按可见行复用元素）；
- **编辑器分组**：VSCode 的编辑器组（左右分屏各持独立标签组）当前无法用 Panel 组合自然表达，需要容器级支持。

**④ 文档口径**：本节描述的是"从代码反推的方向"，不是承诺——各项进入 BACKLOG.md 后按实际需要排期。

### 8.2 实战缺陷与修复（无头协同开发暴露的真实问题）

用智能体在无头服务器上"开发—运行—观察—操作"自己写的框架，第一轮就把几类只有真跑才暴露的问题逼了出来。
记录在此，作为同类问题的检查清单：

| # | 现象 | 根因 | 修复 |
|---|---|---|---|
| 1 | CJK 部分字形（带「口」部首）渲染成黑块 | 填充未隐式闭合子路径 → 环绕数不归零、填充右溢 | `rasterize_polylines` 补 `last→first` 闭合边（§4.2.2） |
| 2 | 圆角矩形、阴影、字形**全部**失效（只剩直角实心） | 覆盖率为带符号量，画布侧直接当透明度用了 → 逆时针轮廓被丢弃 | `blend_coverage_row` 取绝对值 |
| 3 | 大量汉字轮廓失败「CFF 子程序索引越界」 | Type2 `callsubr` 操作数是"编号 − bias"、**可为负**，实现却把负值判为越界 | 先加 bias 再判边界；FD 子程序 bias 按该 FD 计数取 |
| 4 | 界面偶发闪退（`TextRenderer::draw` 段错误/ASan heap-use-after-free） | 字形缓存"先插入后淘汰"，`clear()` 把刚插入的位图一起销毁并返回悬垂指针 | 缓存值改 `shared_ptr`，淘汰移到插入之前 |
| 5 | `st build` 报成功但没有任何产物 | `process::run` 二次 `waitpid` 失败（ECHILD）后把 `status` 留在 0 → **失败退出码被当成 0**，掩盖编译/链接失败 | 只在未回收时 wait；`waited < 0` 直接报错 |
| 6 | 空闲客户端被服务端误判断开（`wait` 挂起连接丢失、主循环每次空转 5s） | 非阻塞 socket 上直接 `read_some`，EAGAIN 走"等待可读"分支超时后被当成 EOF | 读前先 `wait_readable(0)`，无数据即返回，不算断开 |
| 7 | 编辑器打开文档后视图停在文末 | `TextArea::set_text` 把光标置于末尾，`sync_scroll` 随之滚到底 | 光标回文首（编辑中插入文本另有保持可见的路径） |
| 8 | `invoke focus` 后 `input.text` 无处可送 | 焦点只改元素自身标志，未经 `UiRoot` 路由 | `invoke` 的 `focus`/`blur` 走 `UiRoot::set_focus` |
| 9 | PCH 建了却从不生效（编译照旧慢） | PCH 与消费端标志不一致（消费端多 `-Wno-error`）→ GCC 判 PCH 无效 | 生成 `prefix.hpp` 代理头统一入口，两端标志完全一致 |
| 10 | 预编译头让编译**更慢**（3.5s → 5.0s/单元） | PCH 里塞了项目头，不需要它们的 TU 白白解析 | PCH 只放标准库（§7.5.1） |
| 11 | **运行时切 DPI 完全不生效**（内容缩在左上 1/4） | `Canvas` 的移动构造/移动赋值没搬运 `scale_`/`inverse_scale_`：`*canvas = Canvas::for_logical_size(w,h,2)` 之后新画布尺寸是 2x 而换算仍按 1x | 移动语义一并搬运缩放；加回归 `dpi_move_preserves_device_scale` |
| 12 | HiDPI 下 `capture` 只截到左上 1/4，且 region 与坐标对不上 | 截图默认区域用 `int_bounds()`（逻辑尺寸）取像素；`region` 是逻辑坐标却直接当物理像素用 | 默认区域改整个**物理**缓冲；`region` 逻辑→物理换算；回包新增 `pixel_size` 标注实际像素尺寸 |
| 13 | 2x 屏上 `Card` 内的子项**整片消失** | `push_clip_rounded_rect` 未做逻辑→物理换算：圆角路径按逻辑坐标光栅化，却与物理口径的 mask/clip 混用，裁剪区只覆盖左上 1/4 | 入参逻辑坐标统一换算后再构造路径；头文件写明 `push_clip_path` 按物理像素解释 |
| 14 | 根页面里的 `grow` 失效（整页缩在上半截） | `UiRoot::layout` 按内容**自然高度**排布根节点，根层的 `grow` 没有可分配空间 | 根内容按「至少铺满视口」排布（内容更高时保持自然高度） |
| 15 | 自定义语言的"定义关键字"（`fn`/`def`）着色静默失效 | 扫描器只在**关键字表**里查，未查 `definition_keywords` | 命中定义关键字同样按关键字着色（它同时是"其后标识符是函数名"的判定依据） |
| 16 | Ctrl+←/→ 按词移动会停在空白处（"回退到词首"落空一格） | 词移动实现只做单步跳过，未先跳过空白再找词边界 | 向左停在词首、向右停在词尾之后（与主流编辑器一致） |
| 17 | 控制通道 `input.mouse` 直接**终止进程**（nlohmann `at()` 抛异常，无异常边界 → terminate） | JSON 迁移时按“首参是字符串字面量”启发式改写 `at()`，`params.at(name)`（变量键）被漏掉；而修饰键本就是可选的 | 改用 `json_child`；新增 lint 规则 **L12** 机械拦住同类写法（见 §8） |
| 18 | 脚本里 `ui_get('editor').props` 为空 | `ui_get` 只返回元素基本信息，属性面只在控制通道 `get` 里拼装——同一元素两条路径两个样 | 抽出 `element_snapshot`，`get` 与 `ui_get` 共用 |
| 19 | 内存受限时的错误消息是空洞的 `null` | 内存耗尽时 QuickJS 连异常对象都建不出来（构造它也要分配内存） | 识别该情况，直接给出“通常是内存超限：上限 N MiB”与实测值 |
| 20 | 函数返回值静默变成 `{}` / 超大 `BigInt` 被静默截断 | 转换顺序上函数被当作“无键对象”；`JS_ToBigInt64` 超范围时仍返回成功并给出截断值 | 函数提前识别并报错；BigInt 改按十进制文本 + `from_chars` 精确判定，超范围退回字符串 |
| 21 | 名字骗人：`max_ops` 声称“指令数”，实际是中断回调次数（且默认量级下永远等不到） | QuickJS 在 VM 周期里回调中断钩子，频度实测约 2 千次/秒，与“CPU 指令数”不是一回事 | 改名 `max_interrupts` 并在文档中写明它是粗粒度兜底（时长控制的主力是 `timeout`） |
| 22 | 脚本绑定的事件**永远收不到 UI 事件** | 事件观察者要调用方手动 `set_event_observer` 接上；忘了不报错，只是静默失效（写测试时当场踩到） | 改为 `ScriptHost` 构造时**自接**、析构时摘除（消除易漏的人为接线） |
| 23 | 用 `invoke(click)` 触发按钮时，脚本**收不到**该点击 | `invoke` 直接调元素的 `invoke_action`，不经过事件分发管线；而真实鼠标点击会走 | 点击类动作合成事件并通知观察者（三条路径对监听者表现一致） |
| 24 | 脚本改了界面却“没生效” | 观察者通知在 C++ 处理**之前**，脚本写入随即被处理器覆盖 | 通知**后置**：脚本看到处理后的状态，其写入是最终态（`dispatch_to` 与 `invoke_element` 同序） |
| 25 | 脚本前置里 `host` 为 `undefined` | 前置按 `globalThis.__st_host` 取桥，而宿主注册的是**全局函数**（`__snapshot` 等） | 前置改为直接引用宿主全局函数（一处列出“宿主提供了什么”） |
| 26 | 对输入框 `set {value:...}` **静默无效** | `Input` 从未实现属性面（`get/set_property`），而 `apply_properties` 的文档却把 `value` 列为支持项——协议 `set` 一直受影响 | 补齐 `Input` 属性面（value/placeholder/password/enabled/visible）；教训：声称支持的名字必须有对应实现与测试 |
| 27 | 拼错选择器（如 `$('brand')` 少了 `#`）**静默丢弃** 整个写入 | 未命中句柄的写操作被无声忽略 | 未命中仍不抛异常（脚本保持简短），但**记日志**给出提示（含正确的 `#id` 写法） |
| 28 | 库级与目标级都编译 `embed_impl.cpp` → 链接期重复符号 | 运行时含进程级全局表；两边各带一份 | 运行时只编一次：库有嵌入时归库，否则归目标（§7.8） |
| 29 | 生成的头文件按作用域互相污染（ODR） | 每个作用域的声明/返回链不同，却共享同一个 `EmbeddedFile` 类 | 按范围隔离包含目录；目标自己的源也需这条 `-I`（曾漏加，表现为找不到 `battery/embed.hpp`） |
| 30 | **改了头文件不重编 → 运行期 access violation**（给 `Canvas` 加一个成员就崩） | 依赖清单静默降级：编译器只在特定文件名后缀下输出结构化依赖（用了别的后缀，拿到的是本地化文本，解不成 → 退化回“只跟踪源文件”）；且共享对象缓存把这份不完整的 `.d` 当作有效性依据，把错误钉住 | JSON 遍历补上“数组元素是字符串”一层（v1.2 格式）并加专项测试；缓存键加入依赖格式版本 `<deps:N>`；清缓存 + 清 `build/` 重建 |
| 31 | 往下滚**滚不动**（页面下半截永远看不到），但事件 `handled=true` 不报错 | `ScrollView` 把 `wheel_delta` 加反了：系统口径是“上为正”，而偏移随内容向下增大；取错符号后偏移一直被夹在 0 | `scroll_by(-event.wheel_delta * step_)`；新增 `tests/ui_scroll_test.cpp`（方向/夹取/键盘/通知） |
| 32 | 图标“缺了半截弧线”、描边形状残缺 | 描边路径由“每段四边形 + 顶点圆”拼成，两者绕向不一致，旧覆盖率逐像素累加时**错误抵消** | 覆盖率改运行段合并（§4.2.3），重叠区按符号相加后取绝对值 |
| 33 | 焦点环一侧明显偏深（单像素级发现） | 运行段混合时尾部端点像素在“已含在整段内”的情况下又被单独混合一次 → 同一像素叠了两次 | 尾端像素只在区间右边界超出时才单独处理 |
| 34 | HiDPI 下 `gallery.ilk/.pdb` 缺失（崩溃时连栈都符号不出来） | `/DEBUG` 是**链接器**选项，放在 `/link` 之前被 `cl` 当编译选项丢弃（只报 D9002） | `/DEBUG` 移到 `/link` 之后 |
| 35 | `st test` / `st build --toolchain=…` 在 Windows 上**无声 abort**（无输出、无日志） | `std::filesystem::path` 的两个编码方向都会抛：PATH 里一条非 UTF-8 目录名（UTF-8→宽）、某个文件名代码页表达不了（宽→窄，`generic_string()`）；而调用点都是纯查询，抛出去就是 terminate | `to_path`/`to_utf8` 改为不抛（分别回退到“逐字节放宽”与“字节保留”）；列目录改用 `generic_u8string()`；回归 `tests/core_fs_test.cpp` |
| 36 | 中文路径在 Windows 上变成 GBK 字节流 | `entry.name` 用 `generic_string()`（本地代码页）而非 `generic_u8string()` | 统一走 `to_utf8()`（§10 第 2 条） |
| 37 | **深色主题的卡片一圈蓝光**（越靠近卡片蓝色通道越高） | `Color::from_hex` 靠“数值 > 0xFFFFFF”区分 `0xRRGGBB` 与 `0xRRGGBBAA`；`0x0000008C`（想写“黑 55%”）落在 6 位区间 → 被读成 `0x00008C` = 纯蓝、不透明 | 新增 `Color::from_rgba_hex`（恒读 8 位）并让设计令牌统一走它；`tests/math_color_test.cpp` 把两者差异钉住 |
| 38 | 输入框没图标，文字还莫名右移一段 | `set_icon_prefix` 存在、`inner_box` 也一直留槽位，但 `paint_content` **从未把它画出来** | 按槽位绘制图标（聚焦时主色）；`tests/ui_input_test.cpp` 数槽位像素 |
| 39 | 11px 的导航标题/版本号“看不清” | `text_faint = #94A3B8` 在白底上只有 **2.6:1**（同层 `text_muted` 是 4.8:1）——层次号称三级，实际一级半 | 重排文字三级（faint 提至 4.1:1、muted 至 6.3:1）；把对比度写成测试（§4.2.4） |
| 40 | 卡片“浮不起来”，看着像白底 + 一道灰边 | 单层高斯投影无法同时表达“近紧远散”，且在浅底上会被读成灰边 | `Shadow` 增第二层；`shadow_sm/md/lg` 改“关键层 + 环境层”；卡片默认升到 md、描边降为半透明（§4.2.5） |
| 41 | **所有图标都“转了个方向”**：`chevron-down` 指向右、`home` 变成 `<E`、`folder` 歪成破四边形 | `Icon::path` 写成 `map(next_number(cursor), next_number(cursor))`——C++ **不规定函数实参的求值顺序**，那个编译器从右往左求值，于是 x/y 被交换。而另一个从左往右，**Linux 上完全正常** | 拆成独立语句（`read_point()`）；`tests/ui_icon_path_test.cpp` 断言**解析出的坐标本身**（像素断言挡不住：交换后依然有像素） |
| 42 | 72 个图标只显示 13 个，第二行起被卡片裁掉 | `Style::wrap` 字段一直存在，但 `measure` / `layout_children` **都没实现它**：行容器仍按“全部子节点累加”算尺寸，高度只等于最高的一行 | 补两处换行实现（分行 + 逐行排布，行高取行内最高）；`tests/ui_layout_test.cpp` 钉住语义（含“无宽度上界时退化为单行”） |
| 43 | 图标表能换行了，但仍只显示两行 | 滚动容器被放进 Row 容器时，Row 给 grow 子节点的是**无宽度约束**（Flex 的 shrink-to-fit 语义），`kUnbounded` 一路传到 `wrap` 容器 → 误判成单行 | `ScrollView::arrange` 用**已确定的内容宽重测一次**内容（宽度定下来后才测） |
| 44 | `Slider::set_label` 设了却看不见，轨道位置也差一截 | 与第 26/38 条同一族：API 存在，但 `paint_content` 从未把 `label_` 画出来 | 补绘制（标题在左、百分比在右），并在 `measure`/`track_rect` 里为标题让出一条高度（无标题时几何不变） |
| 45 | 占位文字“改不了”：`set` 返回成功的 `changed: []` 但值不变 | `apply_properties` 自己维护一份可写属性白名单，与各组件声明的 `property_names()` **分裂**——读得到、改不了，而且不报错 | 属性名以**元素自己的声明**为准（白名单只作并集兜底）；`tests/ui_actions_test.cpp` 用“凡声明的都必须可写”当护栏 |
| 46 | 侧栏 5 个导航项里 4 个是死的（点了只换高亮） | 应用只建了 1 页，其余 4 页从未存在 | 拆出 `pages.cpp`：5 页用 `set_visible` 切换（隐藏页零布局零绘制、组件状态不丢）；切页同时复位滚动、清焦点 |
| 47 | 界面里“一半组件没人看过” | 画廊只有 1 页，组件写好了但没有展示面——**缺陷 41~45 全部是靠“把它们摆出来”才发现的** | 5 页画廊 + 72 图标全集（图形与名字并排才能看出方向错） |
| 48 | **`st test` 在某编译器构建下启动即段错误**（`--list` 也崩；另一编译器下从未出现） | 测试注册表的互斥锁是**命名空间作用域的 `std::mutex`**，而 `ST_TEST` 生成的 `Registrar` 是其它 TU 的静态对象，在各自静态初始化阶段就调 `Registry::add` → 锁它：跨 TU 静态初始化顺序**未定义**（g++ 按链接顺序踩中未构造的临界区，MSVC 侥幸顺序正确） | 锁改为**函数内静态**（C++ 保证首次使用时构造，与调用方初始化顺序无关）；适配 g++ 构建时发现 |
| 49 | **PCH 创建是静默空转**（日志"已生成"、消费端一律报找不到 PCH） | 编译器对".hpp 作为主文件"不报错而是**静默跳过**（只给"没有执行操作"级别的提示），而退出码仍是 0——只看退出码就把"没生成"报成"已生成" | 这是**通用**教训：判据必须落在事实（产物存在）上而不是代理信号（退出码）——现代码创建入口用 `.cpp` 包装 + 产物存在性核对（§7.4 同口径） |
| 50 | 无头截图与窗口实际运行**是两种字、两种密度**（开发闭环的视觉判断失效） | 两侧**默认口径不同源**：文本（无头灰度+无拟合 vs 窗口 LCD+拟合）与 DPI（无头 1x vs 窗口系统值）都按“有没有窗口”分叉 | 默认统一（文本两侧同源；无头未显式指定时取系统显示缩放）；新增 `tools/st_consistency_check.py` 把两条不改量钉成可重测的检查 |

### 8.2.1 这批缺陷说明了什么

**方法论**：这五十条里没有一条能从"读代码"看出，全部来自「无头运行 + 控制通道观察 + 截图核验 + ASan 复跑」的闭环。
其中第 37~40 条（颜色误读、图标未接线、对比度不足、阴影只有一层）说明一件事：
**“美观”不是一个可以靠审美讨论解决的问题，而是一组可以被断言的性质**——
只有把像素剖出来、把对比度算出来，才能把“看着不舒服”变成“哪一行写错了”。

第 41~46 条则说明另一件事：**把东西“摆在一起看”本身就是一种测试**。
图标“转了个方向”在单个图标上根本看不出来（对钩交换后仍像对钩、放大镜仍是放大镜），
而把 72 个图标的**图形与名字并排**摆出来，异常一眼就能看出；
同理，“有 API 却不生效”的三个缺陷（43~45）也都是把界面用真鼠标真键盘点一遍才暴露的——
它们都不会报错，只会静默给人一个错误的结果。

第 30 条是个分水岭：这里错的是**构建系统**，而它的失败方式是“什么也不报，只是不重编”，
后果是 ABI 不匹配的随机制崩溃。所以它现在的防线是三道：源码解析的专项测试、
缓存键里的格式版本号、以及在文档里把这条路径标为“不得静默失败”。
第 31 条则是另一类陷阱：**事件被处理了（`handled=true`）、只是什么也没发生**——
“静默无效”比报错难发现一个数量级，只有当有人真的去滚一下才能发现。
两类问题共同的教训是：**“看起来能用”不足以当作验收，必须看真实像素与真实行为。**

第 17 条尤其值得记下：它是**引入成熟第三方库时新增的风险面**——“上游抛异常”与本框架
“不设通用异常边界、错误经 Result 返回”的契约正面冲突。对策不是“小心点”，而是
① 用一层薄封装把抛异常接口收敛掉，② 加一条 lint 规则把漏网写法机械拦住。
这也是霜天把"可被智能体驱动"作为一等需求的原因——**能被自动观察和操作的界面，才有资格被自动开发**。

第 48~50 条来自“换一个编译器”与“两个通道对账”这两件看似与功能无关的事，但它们指向同一条原则：
**换编译器是对“未定义行为/未声明假设”的最廉价审计**（48 是静态初始化顺序、49 是把退出码当代理信号），
而**“两个通道默认同源”是把开发闭环本身当作被测对象**（50）——前者只有真的换一个编译器才能暴露，
后者只有把截图与实机放在一起量才能证实。

### 8.3 GPU 渲染（D3D11：已全部落地）

| 里程碑 | 内容 | 状态 |
|---|---|---|
| M1 | `Surface` 抽象缝 + 软件实现（零行为变化） | 已落地：测试数与截图**逐像素**比对均证明零变化 |
| M2 | D3D11 设备层（硬件→WARP）、离屏 RT、回读、探测上报 | 已落地：硬件 `RTX 4080 SUPER` 与 WARP 双路径 |
| M3a | 着色器管线：圆角 SDF、渐变、遮罩文字、位图、矩形/圆角裁剪 | 已落地：文字/渐变与软件 **Δ0** |
| M3b | 投影（遮罩 RT + 可分离盒式模糊 ×3 + 缓存） | 已落地：与软件 **Δ≤1** |
| M4 | 任意路径填充/描边/路径裁剪（CPU 覆盖率 → GPU 合成 + 缓存） | 已落地（**混合路径**，见下） |
| M5 | win32 换 DXGI swapchain 呈现 | **已落地**：送显 6.55ms → 0.03ms |
| M6 | `--st-renderer=auto\|gpu\|software` + 基准对比 | **已落地**：`auto` 实测选优（**缩尺**负载：软件 6.31ms vs GPU 2.93ms → 选 GPU） |
| M8 | **启动不让用户看到中间态（无黑框/白底）** | **已落地**：建窗不显 → 首帧画完才 `show_when_ready`（见下）；启动到可见 680ms→440ms |
| M7 | 亚像素文字合成（`CoverageMaskLcd`：`R8G8B8A8` 覆盖率纹理 + **两遍混合**） | 已落地：与软件**同式**（`out_c = S_c·α_c + D_c·(1-a_s·α_c)`）。本机为 Linux（无 D3D11）→ 只能交叉编译 + 由 `tests/gpu_parity_test.cpp::gpu_subpixel_text_matches_software` 在 Windows 侧真跑；为此把「管线建不起来」变成**显式失败**：`capabilities()`/`create_canvas()` 会挡住着色器编译失败，避免「画不出来却看起来很快」 |

### 8.3.1 启动帧序：窗口不能“建完就显”

真窗口模式下曾出现**启动时右下/底部一大块黑框**（约 0.6 秒后自行消失）。
起因是 `create_window` 的时序：

```
CreateWindowExW → ShowWindow（窗口已可见，但还没画布、没画任何东西）
  → resize_window_to_scale（1280×800 → 1920×1200，新区域无内容）
  → sync_buffers_to_client（含渲染器实测基准，本机 ~590ms）
  → start() 返回，主循环才画第一帧
```

即：用户看到的“白区 1280×800 + 黑框”恰好对应“旧尺寸已画内容 + 新尺寸未画区域”。

两条修正：

1. **建窗不显，首帧画完才显**：`create_window` 只 `CreateWindowExW`（不 `ShowWindow`）——
   窗口必须建出来才能知道它落在哪个显示器、那个显示器 DPI 多少；
   而**显示**交给 `Backend::show_when_ready()`，由 `Application::start()` 在首帧
   `render_frame()` 之后调用。`ShowWindow(SW_SHOWNOACTIVATE)` + 同步再呈一次 +
   `UpdateWindow`，保证露面即完整（实测黑占 0.00%）。无头后端为空实现。
2. **`auto` 选型改用缩尺负载**：选型只需“谁更快”这个**序关系**，不需绝对帧耗时。
   原先按真实尺寸（1920×1200）各跑 3 轮，软件光栅 86ms/轮 → 仅这一步 261ms，
   而它全在窗口可见之前。光栅耗时对面积近似线性，长边夹到 320 不改变相对次序，
   代价降到几毫秒（实测 6.31ms vs 2.93ms，结论仍是 GPU）。

> 注意区分两件事：**测速用的画布**（缩尺，用完丢弃）与**交付的画布**（真实尺寸）。
> 早先把两者混用，`auto` 分支把缩尺画布当成产品交付——尺寸会不对。

### 8.3.2 路径为什么是“CPU 光栅化 + GPU 合成”
任意路径要与软件光栅器**一致**只有两条路：

1. **GPU 三角化 + 解析 AA**：要把曲线三角化与边缘 AA 权重在 GPU 侧重写一份。
   而软件侧已实现这套且被大量回归测试钉住——重写的结果是**两套不可能一致的抗锯齿**，
   而一致性正是本项目的验收口径。
2. **复用同一套覆盖率光栅化做遮罩，交给 GPU 合成**（已选）。

选 2 的代价与收益都很清楚：正确性同源（同一个 `rasterize_mask`），且
**静态路径可整块缓存**——图标/自绘形状在帧间不变，缓存后每帧只剩一次纹理贴图，
而软件侧每帧都要重新光栅化。**因此路径上的 GPU 收益来自缓存与合成，不来自光栅化本身**；
这里不假装它是全 GPU 光栅化。

### 8.3.3 GPU / 软件的验收口径（容差，不是 bit-exact）

两者不可能逐像素相同（SDF 解析覆盖率 vs 扫描线覆盖率）。要求 bit-exact 等于设一个
不可能达成的目标，而那样的测试最终只会被人删掉。因此断言三件事：
几何同位、颜色量级一致、覆盖区域接近；并且**区分两类差异**：

- `differing_ratio`（差 >12）：主要来自边缘抗锯齿权重不同；
- `structural_ratio`（差 >64）：**内容不同**（形状错了/位置错了/通道写反了）。

实测（硬件路径）：

| 场景 | 结构性差异 | 最大通道差 |
|---|---|---|
| 文字（中英数混排） | **0.000%** | **Δ0** |
| 渐变（256px 线性） | **0.000%** | **Δ0** |
| 投影（3 组半径/模糊） | **0.000%** | **Δ≤1** |
| 实心圆角卡片 | 0.000% | Δ≤6（仅边缘环） |
| 真实控件组合界面 | **0.000%** | Δ≤30（仅边缘环） |

### 8.3.3.1 顶点四边形必须向外扩 1 像素（边界行丢墨的根因）

顶点着色器用 `SV_VertexID` 生成一个四边形（`Draw(4,0)` 三角带），几何完全由片元里的
SDF 决定。**那个四边形不能刚好贴住矩形边界**：光栅化按**像素中心**判定图元内外，
而矩形边界一般不在像素中心上——例如某控件底边在 y=124.3，像素行 124 的中心是 124.5，
落在四边形外，**这一整行不产生片元**，SDF 再准也来不及（它本应给出 ~70% 覆盖率）。
软件光栅器对像素做面积积分，不会丢这一行。

实测（`gpu_matches_software_for_layout_of_real_widgets`，400×300 真实控件界面）：
结构性差异 **0.307%（超 0.1% 阈值）**，且用 `tools/gpu_structural_probe.cpp`
按行统计后完全集中在**元素边界那一行**（y=124 共 350 像素、y=75 共 18 像素，
分别落在 `Input` 与 `Switch` 的底边）。向外扩 1 像素后：**0.307% → 0.000%**，
最大 Δ 95 → 30（纯边缘抗锯齿级）。

对 `local`/`pixel` 无副作用：二者都是 `uv` 的仿射函数，扩张只加余量，
**同一片元处取值不变**（渐变的位置参数与位图采样因此不受影响）。

### 8.3.4 两个“假绿”教训（都写进了测试注释）

① 第一版对比用例传了 `nullptr` 文本端口 → 两侧都没画字 → “完美 0 差异”，
   而“文字在 GPU 上能画”因此毫无依据；② `ink_ratio` 的底色常量字节序写错
   （画布是 `0xRRGGBBAA`）→ 指标恒为 1.0、看着永远“通过”。
   现在用例会先断言字体真的加载、且底色对比真的有意义。

③ `compare()` 里 `structural_ratio` 的自增曾经漏写 → 该指标恒为 0，
   下方所有 `< 0.001` 断言都是**空转的假绿**；补上后它们才真的在钉位置/颜色/形状
   （也正是补上之后，上面那条边界丢行才暴露出来）。

### 8.4 三维渲染：软件保底 + 系统高阶（原 OpenGL 方案已移除）

需求来源（**已修订**）：最初是"引入 opengl 源码，实现复杂图形和三维渲染能力"；
现在按**"框架层面统一接口、系统层面用系统最佳方案"**重做，见下。

### 8.4.1 决策：为什么移除 OpenGL

曾有过三个选项，实测与代码事实把答案逼得很清楚：

| 选项 | 结论 |
|---|---|
| 统一到 OpenGL | **两头不占**：Windows 上不如 D3D11（同一个厂商驱动，DXGI flip 呈现 0.03ms），别的平台又不存在（GL 实现是 Windows 专用、macOS 上 GL 已废弃）。要在 GLSL 重写 1651 行已验过的 D3D11 语义与它的等价性口径 |
| 保留 OpenGL 作为第三条腿 | GL 的"复杂图形"（模板缓冲 `fill_path`）**没有调用者**——2D 的路径填充早由软件光栅器做好（§4.2.3，且是 GPU 的等价性基准）。留着的代价是**两套不保证一致的复杂图形实现** |
| **软件保底 + 系统高阶**（已选） | 三维走平台中立接口：**软件实现保证跨平台可用**（已实现），系统高阶实现按**测量触发**（见 §8.4.2） |

因此删除了：`include/st/raster/gl.hpp`、`src/raster/platform_gl.cpp`、
`tests/gl_test.cpp`、`third_party/opengl/gl.h`（33 万字节的 glad 单头）。

**删之前先补了它占着的东西**（这是关键，否则就是净损失）：

| 原 GL 侧能力 | 现覆盖位置 |
|---|---|
| 深度/光照/相机投影 | `tests/raster_software_scene_test.cpp`（软件 3D） |
| 网格与 OBJ 加载 | `tests/raster_mesh_test.cpp`（平台中立） |
| **路径填充的非零环绕 / 带洞 / 自交** | `tests/raster_path_winding_test.cpp`（**原先只在 GL 侧被测**；软件侧是保证腿却缺覆盖，已补） |
| 描边只画轮廓 | 同上 |

### 8.4.2 平台现状与两条腿

入口是平台中立的 `raster::Scene3D`（`include/st/raster/scene3d.hpp`），
`ui::SceneView` 用它、不感知是哪条腿。

| 腿 | 实现 | 现状 |
|---|---|---|
| 软件 | `src/raster/software_scene.cpp`：自带 z-buffer、逐像素光照、近面裁剪、透视校正插值 | ✅ **已实现，所有平台可用**（`Scene3D::available()` 恒 true）——非 Windows 上三维不会消失 |
| 系统高阶 | `platform_d3d11.cpp` 的 `GpuScene3d`（D3D11，Windows） | ✅ **已实现**（2026-10-22）：深度缓冲 + 三维 HLSL + 零拷贝纹理合成 |

### 8.4.2.0 触发记录：为什么 2026-10-22 才做

上一版这里写的是“接口位已留、实现待做，**不是遗漏，是等数据**”。那个判断当时是对的：
三维只用于界面里一块 960×200 的卡片，软件腿单帧个位数毫秒，写 GPU 实现属投机。

**前提变了，结论就重算**：裁云要把三维当**画面主体**（半屏到整屏、1080p 逐帧导出）。
实测（`tools/scene3d_two_legs_probe.cpp`，1100 面球，1080p）：

| 环节 | 软件腿 | GPU 腿 |
|---|---|---|
| 只光栅（含 `flush` 等 GPU 跑完）| 62.67 ms | **0.06 ms** |
| 完整帧（含合成回软件画布）| 78.25 ms | 100.01 ms |

于是两件事同时成立：显卡把光栅快了 **1000 倍**，但**不消除回读反而是负优化**。
所以这次做的不是“加一条 GPU 腿”，而是**一条腿 + 一条零拷贝合成路径**：
`Surface::composite_native_texture` 让目标画布直接采样三维纹理（不出显存）。
`tools/scene3d_composite_probe.cpp` 实测（720p）：回读路 37.65 ms → 零拷贝路 **0.07 ms**（538×）。

### 8.4.2.0.1 选腿规则：不搞负优化（比“有显卡就用”要紧）

`Scene3D::create` **优先** GPU，但不预设它更快，而是量一次再定（阈值 1.25：GPU 略快
但不明显时不折腾，它有一条隐藏的回读成本）——与二维 `backend_util.cpp` 同一套立场。

更关键的是**应用层要知道目标能不能接住纹理**。实测裁云 1080p × 390 帧：

| 配置 | 每帧渲染耗时 |
|---|---|
| GPU 三维腿 + 软件画布目标（要回读）| **2234 ms** |
| 软件三维腿 + 软件画布目标 | **178 ms** |

差 12.6 倍。根因两层：① 软件画布接不住纹理 → 每帧回读（每图层一次）；
② 回读要同步等 GPU，导出是 16 路并行 → 线程全在上下文锁上排队。
所以裁云按目标能力选腿（`model3d.cpp` 的 `SceneSlot::acquire`）：
**目标接不住纹理时主动落软件腿**。这不是降级，是避坑。

> **给后续改动的提醒**：只要渲染管线仍以 `Canvas&`（软件画布）为目标，三维就必然回读，
> GPU 腿在这条路上就是负优化。要真拿到显卡收益，得把渲染输出改成 `Surface&`
> 且**不在每帧取像素**（PNG/度量那一步才取）。那是渲染管线改造，不是改个参数。

### 8.4.2.0.3 为什么“导出走 GPU 画布”这轮**没做**（已实测否决，别重做）

上面的“改成 `Surface&`”看起来直接就能拿收益，但实测表明**当前结构下不划算**：

导出每帧**本来就要取像素**——写 PNG（`write_frame_png`）与画质度量
（`frame_stats.push`）都只能吃像素。也就是说：

| 回读点 | 能不能省 |
|---|---|
| 内层：三维纹理 → 画布 | 换成 GPU 画布时**能省**（零拷贝）|
| 外层：画布 → PNG / 度量 | **省不掉**（编码器只要像素）|

而 1080p 单帧 178 ms 的实际构成（`CAIYUN_PROFILE=1` 实测，102 帧均值）：

| 段 | 均值 |
|---|---|
| `bg`（背景：底色 + 素材 + 光晕/粒子/景深）| **112.1 ms** |
| `content`（三维图层 + 文字 + 包装）| **74.4 ms** |

三维只是 `content` 里的一部分。所以“把画布换成 GPU”能省的只是内层那一次，
而代价是 `depth_of_field`/`apply_camera`/PNG 编码/画质度量全部改签名，
且两条腿（软件/GPU）逐像素对齐要重做一轮。**收益小、改动面广、风险高——不做**。

**真要做时的正确顺序**（跳过第 1 步等于把回读点从中间挪到末尾，一分不省）：
1. `frame_stats` 与 PNG 编码改成接受 `Surface`（它们才是必须回读的环节）；
2. `render_frame` / `render_scene` 改 `Surface&`；
3. 最后才轮到“目标是 GPU 画布时走零拷贝”。

另外若真做，先看 `bg` 那 112 ms——它比三维大得多，那里可能藏着更划算的优化。

### 8.4.2.0.2 线程安全（踩过，必有）

D3D11 的**立即上下文不是线程安全的**（设备是）。GPU 三维场景被多路并行导出共享同一
上下文，实测崩溃 `0xC0000005`。修法：`GpuScene3d` 在 `begin_frame` → `end_frame`
之间持一把**进程级互斥锁**（保护的是上下文本身，所以不能按场景分锁）。

为何不用每线程延迟上下文（`CreateDeferredContext`）：那要把“录制 → `ExecuteCommandList`
→ 同步回读”整条流程重写；而三维单帧只要 0.07ms，**锁的代价远小于重写的代价**。
等出现“三维占满帧预算”的场景再升级。

选腿权归 `Scene3D::create`（唯一决策点）；`ST_SCENE3D_BACKEND=gpu|software`
是进程级逃生门（与 `ST_GPU_FORCE_WARP` 同一套惯例）。

**两条腿必须可对照**：软件与 GPU 消费同一份 `Lighting` 参数与同一套公式
（`shade_terms` ↔ HLSL 的 `ps_scene3d` 逐字对应）；
`tests/raster_scene3d_two_legs_test.cpp` 比两条腿的同场景输出（容差 6/255），
任何一处运算符写错都会被它拦住。

**关于系统高阶腿的触发条件**（避免"以后补"变成永远不补，也避免现在写用不上的代码）：

2D 的 GPU 腿有明确收益（实测软件 47.5ms vs GPU 0.77ms），所以当时就该做。
但 3D 的现状不同：界面里的三维是**一块卡片**（gallery 实测 960×200），
软件腿在这个尺寸下的成本是个位数毫秒级，而两种成本都与视图面积成正比、
都不随场景复杂度爆炸（软件侧按三角形包围盒裁剪）。

所以这条腿的**触发条件是测量**，不是感觉：

- 出现**真实**的三维场景使软件腿单帧 > 8ms（约 2D 整帧的一半），或
- 视图面积显著增大（例如全屏 3D），或
- 网格规模达到 5 万三角形以上且需要 60fps

在此之前写 D3D11 的 3D 实现属于**投机**：它会引入深度缓冲、独立的 3D 着色器、
顶点/索引缓冲上传、以及一次回读合成（`end_frame` 的契约是"交给一张图"，
GPU 结果要落到 `Surface` 仍要经过回读）——**成本确定，收益未证实**。
接口（`Scene3D`）已经把位置留好：加实现不需要改调用方。

两条腿必须**可对照**：`software_scene.cpp` 的光照公式与 GPU 侧保持一致，
否则"软件保底"就只是"另一种长相"。

### 8.4.2.1 历史记录：原 OpenGL 三维方案（已移除）

> 本节保留的是**已移除方案**的设计记录（为什么当时可行、为什么被删），
> 供以后评估 Vulkan/Metal 3D 腿时参考。现行方案见上方 §8.4.2「平台现状与两条腿」。

原方案用 WGL 离屏 FBO 实现无头 3D：WGL 上下文需要窗口句柄（HDC），但那个窗口
**从不显示**（`WS_POPUP`、不 `ShowWindow`），渲染全在 FBO 上——无头环境同样能渲染 3D，
与 D3D11 后端同一口径。入口点全部**动态解析**（不链接 `opengl32.lib`）。

移除原因（实测，非偏好）：在自己的主场（Windows）输给 D3D11，在其他平台又不存在
（macOS 上 GL 已废弃）——它既不是"保证腿"也不是"加分腿"。评估记录见 §8.4.1 末尾。

网格（立方体/球/长方体）**每面不同色 + 纬度渐变**：单色立方体转过 90° 看不出来，
于是"模型矩阵对不对"这类问题会被漏掉。光照（Lambert + 边缘光）是"看起来像 3D"的最小代价。

### 8.4.3 几何层：图元库 / 建模运算 / glTF 交换（2026-10-30）

三维此前只有**五个**内置工厂（sphere/box/plane/cylinder/torus）加一个 OBJ 加载器。
"想造一个胶囊/齿轮/棱柱"只能先手写 OBJ 文件——那条路的代价在 `tools/make_obj_meshes.py`
里写着：**用 Python 重造一遍同样的数学**，且颜色/UV 与框架侧再对一次。

所以新增独立的**几何层** `src/geom/`（不碰任何图形 API，纯数据与纯数学）：

| 文件 | 职责 | 关键契约 |
|---|---|---|
| `primitives.cpp` | **22 个参数化图元** | 水密、绕序与法线同向、单位法线、UV 0..1、确定性 |
| `mesh_ops.cpp` | 变换 / 合并 / 焊接 / 法线 / 归一 / 落地 / OBJ 写出 | 逆转置法线、镜像翻绕序、焊接按"位置+法线" |
| `gltf.cpp` | **glTF 2.0** `.gltf` + `.glb` 读写 | 与 Blender/引擎互通；错误带 JSON 路径 |

**格式选型的硬理由**：glTF 是 Khronos 标准，Blender / Unity / Unreal / Godot / three.js /
Windows 3D 查看器全线原生支持，是**唯一同时满足"通用"与"模型最眼熟"**的三维格式；
OBJ 作为纯文本备选保留（人可读、diff 友好）。详见 `docs/geometry.md`。

#### 这一层最重要的一条设计（写下来省后面一次返工）

**绕序不靠生成器手推**。第一版 22 个生成器里有 6 个绕序错（tube 内壁全反、
gear 侧壁 32 个反、torus_knot/helix 整体内外翻转、wedge 少两个面、capsule 10 个
零面积三角形、dodecahedron 面表 33 条边界边）。它们的共同点：代码"看起来对"
（顶点/法线/面都在），只有**几何法线与顶点法线反向**——而这件事只能靠算。

现在的做法：`Builder::face()` 收"位置 + 应有的法线 + UV"，算一次叉积，
反向就自动倒序。于是"绕序与法线同向"从"每个生成器各自保证的不变式"
变成**结构上不可能违反**；后续每加一个图元都自动正确。

同理两处：`wedge` 改成"顶点表 + 逐面自动定向"；`dodecahedron` 改用**对偶构造**
（二十面体的 20 个面心 = 十二面体的 20 个顶点，12 个顶点周围的面按极角排成五边形），
不再手拼面表——手拼的那版 36 个三角形里 33 条是边界边（面之间根本对不上）。

#### 组合模型的空间体系（同一轮补齐）

图元库解决"造形状"，但"把零件组合成一个模型"需要另一件事：**节点树**。
原先场景脚本只有一层扁平对象列表——没有父子、没有局部坐标系、没有枢轴，
于是"让机械臂整体绕肩关节抬起"只能手工算角度或临时拼空组。

新增 `src/geom/scene_graph.cpp` + `include/st/geom/scene_graph.hpp`：

| 概念 | 语义 | 与 Blender 对应 |
|---|---|---|
| `SceneNode` | 节点（有/无几何同型，都能挂子） | Object（Empty / Mesh） |
| `TransformTRS` | 平移 / 欧拉角（X→Y→Z）/ 缩放 | `location` / `rotation_euler` / `scale` |
| `pivot` | 旋转与缩放绕它进行 | `origin` |
| `pivot_at` | 预设：`origin`/`center`/`bottom`/`top` | 无（但 `bottom` ≈ "Origin to Geometry" 的底面变体） |
| `resolve()` | 展平成世界矩阵（父先子后） | 依赖图求值 |

**枢轴为什么值得单独做**：`local = T · T(pivot) · R · S · T(-pivot)` 一个式子，
就能表达"门绕合页转""机器人绕脚底转"。没有它只能靠"父节点套空组 + 手算偏移"，
而偏移量一改零件尺寸就失效。`pivot_at: "bottom"` 甚至不必知道尺寸——按几何包围盒算。

**扁平与嵌套两种写法等价**（逐位比世界矩阵），因为实际的编辑顺序往往是
"先写零件、再想起给它加父节点"，要求先声明父会让人反复挪段落。

**校验都在解析阶段**：重名（按名字寻址会歧义）、环、父不存在、深度超限——
全部带路径。这些都是输入错误，不该等到渲染到一半才发现。

#### 动画：把骨架接上时间轴（同一轮第三块）

空间体系让模型能"摆",动画让模型能"动"。三块拼起来才够得上"能做游戏引擎"。

| 文件 | 职责 | 关键取舍 |
|---|---|---|
| `src/geom/quaternion.cpp` | 四元数（slerp / 欧拉互转） | 旋转**必须**用四元数插值（欧拉角绕远路 + 万向锁） |
| `src/geom/scene_animation.cpp` | 轨道 / 关键帧 / 缓动 / 采样 / 稠密化 | 采样是**纯函数**（同样输入同样输出 = 逐帧可复现） |

**一个必须写下来的细节**：`slerp` 里 `q` 与 `-q` 是同一旋转，点积为负必须翻转，
否则走 360°-θ 的长弧。症状极具欺骗性——**短动画看着正常**，某些关键帧对之间
突然"反着猛转一圈"。测试用 350°→10° 的中点（必须在 0° 附近，不是 180°）钉住它。

**glTF 往返的一处真实损失**（如实声明，不假装完整）：
glTF 只有 LINEAR / STEP / CUBICSPLINE，而本框架的 `ease-*` 是任意曲线。
直接写 LINEAR 会让缓动消失（霜天里对、Blender 里不对）。解法是导出前
`densify(clip, 1/30)` 重采样成稠密线性帧——曲线保形，代价是关键帧变多。
反方向（glTF → 本框架）的损失是四元数转欧拉角的万向锁近似。

**踩到的一个静默错位**：`world_matrix_of` 算枢轴预设时从 spec **重新**构造节点，
把动画刚采好的 `local` 覆盖回场景初始值。症状是"只有设了 `pivot_at` 的节点纹丝不动，
其它节点正常动"，而采样日志里角度明明在变。修法是把采样的 `local` 带进
`ResolvedNode::local`——世界矩阵只能由"已采样的节点"推出，不能回退到 spec。

#### 蒙皮：让关节连续（同一轮第四块）

刚性父子在关节处**必然开裂**——机械臂那样是合理的（关节本来就有缝），
角色则不行（肩部皮肤要连续变形）。所以补 `src/geom/skin.cpp`：

```text
顶点 = Σ wᵢ · (骨骼ᵢ的世界矩阵 · 逆绑定矩阵ᵢ) · 顶点
```

**最关键的一条自检**：绑定姿态下"世界矩阵 = 绑定矩阵"，两者相消 → 蒙皮矩阵 = I
→ **形变恒等**。这条不成立，任何动画都会立刻错位，所以它是第一优先的用例。

**数据布局的取舍**：`Mesh::kVertexFloats = 9` 是"生成器 ↔ 三处后端"的契约。
往顶点里加 8 个分量要同时改生成器、全部后端、glTF 读写、OBJ 导出，
而其中绝大多数路径根本不涉及蒙皮。所以与 UV 一致存成**平行边表**
（`Mesh::skins`，每顶点 8 float）——零破坏、零开销、"有没有蒙皮"查一次就知。

**如实声明 LBS 的局限**：线性混合蒙皮在关节大幅扭转时有"糖纸效应"
（体积塌陷）。DQS 能解决但成本翻倍且 glTF 不表达它，所以这里与所有引擎的实际行为
保持一致，并写进文档。

**glTF 互操作里踩到的一处**：`skins.joints` 是**节点索引**，而骨架关节常常是
"纯骨骼"节点（没有几何），不在 `objects` 里。只按 `objects` 建节点表就找不到它们，
整副骨架被静默跳过——文件仍然合法，只是读回来没有蒙皮。修法是写出时**补出缺失的
关节节点**（用逆绑定矩阵的逆作绑定姿态）。

#### 碰撞拾取与材质贴图（同一轮第五、六块）

**碰撞与拾取**（`math/collision.hpp` + `raster/pick.hpp`）：

| 阶段 | 判据 | 为什么分两级 |
|---|---|---|
| 宽相 | 射线 × 世界 AABB（slab 法） | 5000 三角形的模型逐三角形求交要算 5000 次，测 AABB 只要 6 次比较 |
| 窄相 | 射线 × 三角形（Möller–Trumbore） | 差 2~3 个数量级，不是优化而是能不能用 |

三个数值陷阱全踩过、也全写进注释：**平行射线的 0/0**（NaN 让 `t < best` 恒假 →
"永远打不中"，看起来像没实现）、**退化三角形**（噪声 `t` → 掠射角随机命中）、
**世界 AABB 只变换两个角**（旋转后小一半 → "明明在盒里却拾取不到"）。

**材质贴图**：`texture` 字段 + UV 变换（scale/offset）+ repeat/clamp。
采样契约是"纹理 × 顶点色"（与 Blender 同语义）。UV 变换是**场景状态**而不是
烘焙进网格——换平铺密度不该重建几何。

**这轮最有价值的一个发现**：`asset_basis` 字段**一直在被读、却从没被解析**。
`resolve_shape_path` 用它，但解析器里没读，于是它恒为空——`obj:`/`gltf:`/`texture`
的相对路径全部退回"按工作目录找"。现有用例能过，是因为它们从 C++ 直接给
`spec.asset_basis` 赋值，走 JSON 的路径从未被覆盖。教训：字段"被用到"不等于
"被解析到"，两头都要有用例。

#### 生态素材与过程化几何（同一轮第七、八块）

**目标**：让 Blender / three.js 生态的**素材**与**过程化几何**真正可用。

##### 素材：从 3/6 到 5/5

实测发现真正的障碍不是"读不了文件"（那份 glTF 早就读得动），
而是**读进来信息全丢**：`GltfScene` 根本没有 `images`/`textures` 字段，
所以所有生态素材渲染出来都是纯色，而解析完全成功。

| 补齐 | 关键点 |
|---|---|
| `images` 三种来源 | 外部文件 / `data:` URI / `bufferView`（`.glb` 内嵌） |
| **自研 JPEG 解码** | 基线 + 渐进式 + 灰度/YCbCr + 全部常见采样比 |
| 按魔数识别格式 | 素材包里 `.png` 实际是 JPEG 的情况真实存在 |
| `KHR_texture_transform` | 与脚本层 `texture_scale/offset` 同一语义 |

**自研 JPEG 的理由**与 PNG 一致：零外部依赖是硬约束（可离线构建、不引入 CVE 面）。
基线解码约 600 行，是可控的量；libjpeg-turbo 会带来 3 万行 + 构建系统改动。

##### 扩展三档：把静默失败变成明确报错

这是本轮**最有价值的一件事**。Draco 压缩的模型在不装解码器时，旧行为是
**静默读出空几何**——文件合法、解析成功、画面空白。那是最糟的失败形态。

现在分三档（支持 / 忽略 / 阻断），阻断时**报错并给解决动作**：

```
这份 glTF 依赖本框架不支持的必需扩展：KHR_draco_mesh_compression。
其中 KHR_draco_mesh_compression 是几何压缩：请在 Blender 导出时关闭"压缩"…
```

**明确不做 Draco / KTX2 解码器**：那是独立库级工程（数千行 + 持续跟进格式演进），
而它解决的问题（减小体积）在出图场景不紧迫。检测到就报错 + 指路，比手写一份再维护它负责。

##### 过程化：结论与直觉相反

上一轮我说"脚本只能翻译不能执行"，但过程化是个例外——
**过程化脚本的信息量几乎全在公式里，而不在 API 里**。
`Math.sin`、循环、数组 QuickJS 原生就有，不需要模拟 `THREE.*`。

实测生成的扭转带（2184 顶点）全部由脚本公式决定。

**通道优化与它的极限**：

| 通道 | 实测 |
|---|---|
| JSON（`vector<Json>`） | 3.5 µs/顶点 |
| 二进制（`Float32Array`） | 1.4 µs/顶点 |

但**拆解**之后才看清真相：纯 JS 计算占 1.018 µs，通道只占 0.356 µs（26%）。
规模放大 10 倍后占比降到 26%——**通道已经不是瓶颈**。
不做这个拆解，会把"2.4x"误判成"通道没优化好"，而该优化的是 JS 循环本身。

#### 真实素材实测（第九块：用别人的素材验自己）

自造素材的根本局限：**我按自己的理解构造，也按自己的理解验证**，
于是双方一致的错误永远不会被发现。所以这一轮取 Khronos glTF 官方样例的
9 份真实素材再验一遍（Box / BoxTextured / DamagedHelmet / Avocado / Corset /
WaterBottle / AntiqueCamera / RiggedSimple / Box-Draco）。

**结果：8/8 渲染成功，1/1 正确拒绝。**

##### 真素材抓到的两个缺陷（自造素材碰不到）

**① 近裁剪面固定 0.1 → 小模型渲染出 0 像素**

Avocado / Corset 半径 **0.031**（3cm 道具），相机距离约 0.08，
**整个模型落在近裁剪面内**，渲染结果 0 个像素且**没有任何报错**——
画面只是一片背景色。

实测素材尺度跨度 **115 倍**（0.0314 ↔ 3.604）。这是生态素材的普遍问题：
不同来源的模型单位差几个数量级（珠宝 mm、道具 cm、建筑 km），
**任何固定的 near/far 都会在某一端失效**。

**② 相机距离凭常数**

`radius * 3.4` 对半径 1.0 合适，对 0.5 就把模型顶出画框。
根因是"占画面比例"由 `2*atan(radius/distance)` 决定而 fov 固定——
正解是由 fov 反解：`distance = radius / (fill_ratio * tan(fov/2))`。

##### 素材不入仓 + 跳过要可见

素材几十 MB 且是第三方版权，所以用 `tools/fetch_assets.ps1` 按需取。
测试在文件缺失时用 **`ST_SKIP`** 而不是静默 `return`——
后者会让"没测"和"测过"在报告里看起来一样。

#### 大模型可用性（第十块：把反馈回路补齐）

##### 起点：能力够用，但反馈回路是断的

前十块打通的是**能力**（图元/组合/动画/蒙皮/glTF/拾取/贴图/过程化/生态素材）。
但用"模拟大模型最常犯的错"的方式一测，起点是 **5 类错误被静默接受**：

```
raduis / translaet / camra / "radius":"0.5" / segments:-5  → 全部 (接受)，用默认值
```

**为什么这比崩溃更糟**：模型看到"解析成功"以为改好了，画面没变 → 随机试错 →
每次都被静默接受 → 长循环。**报错反而能让它一次改对。**

所以这一块补的全是**反馈**，不是功能。

##### ① 报错 + 候选，但绝不自动修

```
objects[0].raduis：未知字段（objects[] 这一层不认识 "raduis"）；你是不是想写 radius？
```

`scene_schema.hpp` 的字段白名单是**唯一真源**，解析后逐层比对，差集用编辑距离给候选
（给 2~3 个：`radius` 与 `rings` 只差两字符，单给一个有时指错方向）。

**刻意不自动替换**：自动修会让调用方失去校正机会，一旦猜错就变成新的静默错误。
"报错 + 候选"已经能让模型一次改对。实测静默错误 **5 → 0**。

##### ② 清单从字段表生成，不手写

`st_api` 输出机读能力清单（9 层 / 92 字段 / 22 图元 / 8 条常见错误）。
**从字段表生成**而不是手写：手写两份必然漂移，而"清单说支持、代码其实不读"
是最难查的一类问题。测试里逐项比对清单与字段表，加字段忘了更新会立刻红。

##### ③ 往返一致性的口径（这条容易想错）

是**语义等价**，不是逐字符相等：只写非默认值（写全量会让输出膨胀、改动反而不醒目），
但"必须显式"的项一定写。

两个只有往返测试能抓到的真 bug：

| bug | 症状 | 根因 |
|---|---|---|
| `Json{42}` → `[42]` | 序列化出 `"eye":[[2.2],[1.6],[2.8]]`，再解析报"eye 与 target 重合" | nlohmann 的初始化列表重载把标量包成数组 |
| `specified` 掩码变脏 | `torus` 往返后走另一条尺寸分支 | 无条件补写 `radius` |

两者都"能编译、输出不报错、语义全错"——**写出去再读回来是唯一能发现它们的方法**。

##### ④ 自检回答"我写对了吗"

`st_api --check` 输出事实 + 诊断（分开：前者是数据，后者是意见），
9 类诊断每条带**可执行建议**，包括实测踩过的 `near_plane_too_far`
（3cm 道具 + near=0.1 → 渲染 0 像素）。

#### 尺寸语义统一（第十一块：破坏性重构）

##### 为什么必须破坏

前十块补的是"缺什么"，这一块补的是**"设计错了"**。

旧设计有两套尺寸字段并存（历史 `width/height/depth` + 通用 `radius/depth`），
每个形状再各有一套映射。实测出六个陷阱：

| 陷阱 | 实测 |
|---|---|
| `radius` 有时半长、有时全长 | `plane radius=1` → 宽 2.00；`plane width=1` → 宽 1.00 |
| `height` 对 cylinder 完全无效 | `height=4` 与 `depth=4` 结果相同 |
| `height` 对 cube 是 Z 向 | 不是竖直 Y |
| `height` 对 box **完全无效** | `width=2 height=1 depth=3` → `2.00×3.00×3.00` |
| `radius` 对 cube 是"半边 X" | 不是半径 |
| `radius` 对 torus 是**中心线**半径 | `radius=1` → 外径 2.70 |

**这类错误不会被任何检查抓住**：字段名对、类型对、范围对，
只是语义不是调用方以为的那个。上一轮修的"未知字段检查"管不了它。

##### 新设计：`size`，一律全长

```jsonc
{"shape":"cube","size":[2,1,3]}      // X/Y/Z
{"shape":"cylinder","size":[2,4]}    // 直径 + 高
{"shape":"uv_sphere","size":2}       // 直径
```

**没有半长**。这消灭了"半长还是全长"这个必须靠记忆才能答对的问题。

配套 `st_api --shape <名字>` 直接回答"这个形状怎么写"——
不再需要模型去读 2.7 万字的 geometry.md 或赌一把。

##### 旧字段：兼容但告警

126 处存量写法（测试/工具/示例）不必一次全改，但：

- 解析时告警"旧写法（语义随形状变化）——改用 size"
- `st_api --check` 自检里有 `legacy_size_field` 诊断
- 清单里标 `**旧写法**` 前缀

**告警而不报错**：报错会让 126 处一次性失效（不必要的破坏），
而只兼容不提醒则歧义永远活着。告警是唯一同时满足两边的做法。

##### 验证方式：量包围盒，不靠断言字段

`tests/geom_size_test.cpp` 逐个形状**实际生成几何并量包围盒**，
与期望精确比对。因为"换算错了"的表现不是崩溃，而是
"画面里有个方块，但尺寸不对"——只有量才知道。

其中"旧字段等价"那组是**迁移的正确性保证**：旧写法与对应新写法的几何
必须完全相同，否则迁移会静默改掉所有既有片子的画面。

#### 接入面（零修改获得新能力）

| 调用面 | 改动 |
|---|---|
| `scene3d_script` 的 `objects[].shape` | 白名单扩到 22 个规范名 + 历史别名（`sphere`/`box` 行为逐像素不变） |
| `scene3d_script` 新增 `objects[].gltf` | 引用外部 `.glb`/`.gltf`（读节点变换与 PBR 材质） |
| `scene3d_script` 新增 `children`/`parent`/`pivot`/`pivot_at`/`visible`/`group` | 组合模型：父子层级、局部坐标、枢轴、可见性继承 |
| 裁云 `model3d` 的 `model_shape` | 未知名字不再静默落盒子，而是 WARN + 给可用清单 |
| `scene_xml`（新增模块） | 场景脚本的 **XML 形态**（与 xml-ui 同构：标签=图元、嵌套=层级、
属性名与 JSON 逐字同名）；同一份字段契约的第二前端，报错带行号；
`st_api --check/--normalize/--example --format xml` 自动分派（见 `docs/geometry.md` §4.12.6） |

**验收**：`tests/geom_*.cpp` 三类共 19 条用例 + `tools/primitives_gallery_probe.cpp`
（22 格总览 PNG + 22 个 `.glb`，实测 22/22 通过、导出文件被自家读取器逐顶点验证）。

### 8.4.4 复杂图形：模板缓冲而非三角化

要在 GPU 上正确填充**带洞与自交**的路径，有两条路：

| 路线 | 问题 |
|---|---|
| 耳切/单调三角化 | 只对简单多边形有效；洞与自交要额外处理，而自交正是复杂图形的常见形态 |
| **模板缓冲 + 环绕累加**（已选） | 轮廓只需扇形展开；`INCR_WRAP`/`DECR_WRAP` 恰好就是**非零环绕**的定义 |

选模板法的决定性理由：它与软件光栅器**同语义**（非零环绕）——两者对同一条自交路径的结果一致，
才谈得上互相替代。`stroke_path` 也复用软件侧的 `stroke_to_path` 转轮廓，**"描边"的几何定义两边共用**。

### 8.4.5 两个只表现为"卡住/崩溃"的坑

1. **逐像素写 GPU 画布 = 每像素一次全屏回读**（历史：时为 `GlScene::composite`，现为 D3D11 合成器同理）。
   GPU 画布的 `set_pixel` 每次写入都触发一次全屏回读（2560×1600 = 16 MB）→ 192k 像素 = 192k 次回读
   → **主线程再也回不来**。
   症状迷惑：帧数**不增长**（卡在 `++frames` 之前），但控制通道照常应答（它在自己线程上）。
   修法是先在软件暂存画布上做一次转换、再**一次 blit**。
   回归用例必须**拿 GPU 画布当目标**——软件画布的 `set_pixel` 是 O(1)，用软件画布测永远暴露不了。

2. **`UiRoot::time_seconds_` 从未被赋值**（恒为 0）→ 所有基于时间的动画在真实应用里都走
   "静态帧直接落位"分支，即**动画完全不播**。单元测试自己构造 `RenderContext` 给了时间，所以一直没暴露。
   现在由 `Application::render_frame` 用**启动以来的单调时间**推进。

**教训**：帧耗时基准**看不见忙循环**（每帧都很快，只是停不下来）——必须直接测空闲 CPU。
另见 §8.3.3 的两个"假绿"测试。

### 8.5 验证体系（一个可被智能体开发的框架，自己也要可被验证）

| 层次 | 手段 | 命令 | 现状 |
|---|---|---|---|
| 单元测试 | 自研测试框架（`ST_TEST`/`ST_CHECK*`；`--list` 列用例、`--format junit` 出 CI 报告、per-case
  超时护栏——集成级用例可用 `ST_TEST_WITH_TIMEOUT` 自带更宽的上限；**`ST_TEST_SLOW` 标记“量机器性能/需真编译”**——这类用例默认跳过，`--slow` 或显式指名才跑；**`ST_SKIP` 运行中跳过**（环境前置不满足时用例自报：结果行 SKIP、汇总行报「N skipped」、退出码仍 0，不算通过也不算失败）；**`ST_REQUIRE` 仅限 void 函数体**（非 void 里编译失败是刻意护栏），值返回 helper 用 `ST_REQUIRE_OR(expr, fallback)`（失败时记失败 + 回 fallback，不冒充弃跑用例） | `st test` | **1440 用例**（源码 `ST_TEST*` 声明数，即 `check_docs.py` 的核对口径；含 louyue 视口回流档位钉 7 例；相位档五用例随 2026-10-16 回滚移除）/ **26788 断言**（单进程全跑自报；skip 可见化与 REQUIRE_OR 两轮各 +2 用例、louyue 视口档位钉 +7，待实跑刷新；dev 档实测，另 16 个慢用例默认跳过）。另有 `--list` 报数的口径差异（含分片元信息），以源码声明数为准 |
| 跨编译器检查 | **`st check --toolchain=<名>`**：同一个工程用另一个编译器做**语义分析**，不产出、不链接。与 `build` 共用单元枚举/标志组装/按族收敛（`options.check_only`），所以两者**不可能分叉**。实测全量 77 单元 clang 15.0 s / gcc 21.3 s（gcc 全量构建 36 s），**可查出 GCC 不报的自家缺陷**（未使用私有字段 / 未使用 lambda 捕获 / 隐式变号 / 死代码），**查不出链接期问题**（ODR 违反、符号缺失、ABI 不匹配） | `st check --toolchain=clang` | 已接入（本轮实测拓出一处：`build.cpp` 里 `dep_warning` 是移除 MSVC 时留下的死变量） |
| 并行测试的资源推导 | **`--test-jobs N` 分片**：同一份 `st_tests` 被拉起 N 次（每次 `--shard i/N`），片内顺序不变、片间不共享内存；每片写各自的 JUnit，父进程合并成一份（用例名排序，逐字节可复现）。**片数按机器实际资源推导**（`plan_test_shards`，与编译并发同一套探测）：内核测试进程 CPU/墙钟 ≈ 0.98（占满一个核）而峰值工作集仅 112 MB，所以上界依次是**核数（含 cgroup CPU 配额）→ 内存预算 → 策略上限**，三者取小；**不做“核数 / 2”**——那个除数是给内存敏感的编译并发用的，对测试进程没有依据 | `st test --test-jobs 16` | **纯执行 22.9 s → 3.8 s（6.0×）**；机时代价 2.13×。与串行逐用例比对 `missing=0 extra=0 failDiff=0 dupes=0`（见 `docs/BUILD_TEST_PERF.md`）；**分片与全跑的口径统一有回归钉住**（`tests/shard_parity_test.cpp`：哨兵 + 自启动核对选择/执行/失败三口径，逆向验证变红确认护栏有效） |
| 独立工程集成 | **真建一个引用 framework 的最小工程**、真构建真跑（`tests/pkg_integration_test.cpp`）
 | `st test pkg_integration` | 全绿（`ST_INTEGRATION_BUILD=0` 可关；关掉或框架根缺失时 `ST_SKIP` 明确跳过并计入汇总「N skipped」，而非假绿） |
| sanitizer | ASan + UBSan 全量复跑（UB 即 bug，不是"测试问题"） | `st test --san` | 零报告（需带 sanitizer 运行库的编译器；MinGW 发行版不带时构建前明确报错） |
| 内置通道一致性 | `tools/st_consistency_check.py`：窗口帧缓冲 vs 客户区实际像素（逐像素） + 无头 vs 窗口同参数（scale/文本形态/拟合/截图接近度） | `python tools/st_consistency_check.py`（Windows 真机） | 5 项全过（呈现 0.000%、同源项全等） |
| sanitizer | ASan + UBSan 全量复跑（UB 即 bug，不是"测试问题"） | `st test --san` | 零报告 |
| 禁令扫描 | **16 条**禁用特性规则（L1–L16；L8/L13/L16 为作用域/路径感知的专用检查，L16 守 core→ui 层方向）+ 文件布局 + 禁用 include；豁免两条通道：**行内** `// lint-allow:` 与**清单** `lint.exempt` | `st lint` | 0 违规（行内豁免 71 处 + 清单 6 处） |
| 无头视觉 | `tools/st_visual_check.py`：dev/san × gallery/gbcode 全序列（查询/操作/输入/主题/DPI 2x）+ 截图 + sanitizer 日志检查 | `python3 tools/st_visual_check.py` | 0 失败步 |
| 字体对照 | `tools/ft_compare.cpp`：用 FreeType 对照自研 CFF 解释器的轮廓数/包围盒（**仅测试用，不进框架构建**） | 手工编译运行 | 一致 |
| 文字抗锯齿对照 | `tools/lcd_compare.cpp`：同一段文字按 灰度/亚像素(滤波)/亚像素(原始) 各渲一张 PNG，并打印某个扫描行的边缘剖面（**仅验证用，不进框架构建**） | 手工编译运行（命令见文件头） | 见 §4.3.1 的实测表 |
| 小字锐度量尺 | `tools/stem_phase_probe.cpp`（竖笔画边缘相位与过渡带，支持 `--fit=normal` 对比拟合前后）、`tools/hinting_gain_probe.cpp`（用 FreeType 量各 hinting 档的网格对齐率）、`tools/grid_fit_report.cpp`（中间调占比 + 墨量变化） | 手工编译运行 | 见 §4.3.2 |
| 控制通道联调 | `tools/st_probe.py`（顺序序列）、`tools/st_shot_region.py`（区域高清截图）、`tools/st_gdb_probe.py`（崩溃复现 + 回溯）、`tools/st_project_check.py`（独立工程闭环：init→写码→构建→驱动→交叉编译）、`tools/st_win_check.py`（win32 窗口路径：wine+Xvfb 下真实键鼠/缩放/退出断言） | 手工运行 | — |
| 窗框（自绘标题栏） | `tools/title_bar_probe.py`（无头：类型/属性面/动作如实拒绝）+ `tools/title_bar_win_check.py`（真窗口：去装饰建窗、**客户区 == 窗口矩形**、最大化 == 工作区、三动作生效、`--decorations` 对照）+ `tools/gallery_frame_shot.py`（示例换壳取证） | 手工运行 | 全通过（两分支） |
| 编辑器形态冒烟 | `tools/st_editor_smoke.py`：点击即聚焦（焦点链路）+ `input.text` 送达焦点元素 + 退格复原 + `FillViewport` 浮层铺满视口 + Esc 关闭 | `python3 tools/st_editor_smoke.py all` | 全通过（9 项断言） |

**为什么把"验证脚本"当交付物**：无头框架的正确性证据只能来自"跑起来看"。这几个脚本把
"启动 → 操作 → 截图 → 断言 → 收尾"固化成可重复命令，任何人（或任何智能体）改完代码都能一键复现同一套证据链。

## 9. 与歌白主库的集成

- 框架源码：仓库根 `shuangtian/`（与 `keqing/` 平级）；随包分发时由构建脚本物化到 `{GEBAI_HOME}/vendor/shuangtian/`（源码形态，含 `bootstrap.sh`，用户机器上 `st build` 即可，无需联网）。
- 子代理：`packages/agents/src/agents/shuangtian/`（TS 定义 + TCP 客户端工具集），工具命名空间 `shuangtian_*`；只读类免审，`set`/`invoke`/`input.*` 需审批。
- 二者协同：子代理是**操作面**，框架是**被操作面**；「协同开发」= 智能体用子代理在无头模式下驱动框架应用的开发与验证闭环。

### 9.1 多路并行导出死锁 —— **已修**（2026-11-01）

> 从发现到修好跨越三轮，前两次修复**都失败并引入了新死锁**。
> 最终定位靠的是"让程序自己报告卡在哪"，而不是继续读代码猜。
> 这段留下完整过程：错误的思路比正确的结论更值得记。

**现象**：裁云 `--st-headless --render` 多路并行导出（`CAIYUN_WORKERS >= 4`）时，
概率性进程挂死（约 1/8）。走管道模式（直接喂 ffmpeg stdin）时尤其容易触发。

**判定为死锁而非"慢"**：卡住时 10 秒内进程 CPU 只增长 0.1s（纯等）。

**根因：`backend_mutex()` 与 `g_context_mutex()` 的 ABBA 环。**

`Scene3D::create` 曾把整个函数罩在 `backend_mutex()` 下（本身是为修"并发建
D3D 资源"加的），而它内部调 `probe_leg_ms` 做选腿实测——探测会
`begin_frame`/`end_frame`，需要 `g_context_mutex()`：

- 线程 A：持 `backend_mutex` → 探测 → 等 `g_context_mutex`
- 线程 B：渲染中持 `g_context_mutex` → 之后要 `backend_mutex`

两边各拿一把、谁都不放。

**修法**：`create` 不再使用 `backend_mutex()`。

"并发建 D3D 资源"的串行化本来就有保障：`create_gpu_scene3d` 内部要
`g_context_mutex()`（所有 D3D 调用都要），那把锁已经足够。`backend_mutex`
是重复保护，而且引入了一个它自己解决不了的环。

**实测**：4 路并行 12/12、8 路并行 10/10、清理后复验 6/6，全部完成。

#### 定位方法（这次才走对路）

前两次失败都在猜"哪条路径漏了推进闸门"。第三次换成**让程序自证**：
给每个 worker 加一个原子阶段标记（idle / render / readback / gate_wait /
pipe_write / enqueue / done），主线程起 watchdog，整批帧 15 秒无进展就把
所有 worker 的阶段打进日志。

第一次跑就抓到关键事实：

```
[WATCHDOG] 死锁诊断：15 秒无进展。各 worker 阶段 = [0=stage1] [1=stage1] [2=stage1] [3=stage1]
```

全在 `stage1`（渲染中），与管道、闸门、编码队列**都无关**。方向立刻从
"帧序同步"转到"渲染内部的锁"。然后三组对照收敛到那一把锁：

| 实验 | 结果 |
|---|---|
| 持锁 + 探测在锁内（原状） | 8 次里 1~2 次死锁 |
| 持锁 + 探测移出锁 | 仍有死锁（还有别的持锁路径要 GPU） |
| **完全不持这把锁** | **8/8 全过，0 卡死** |

watchdog **留在代码里**：环境没有 procdump/windbg/cdb，这是最接近线程栈的手段。

#### 两条失败的路（别重走）

1. `pipe_cv.wait` 被唤醒后退出时推进 `write_turn` —— 抽出 lambda 统一处理。
   失败原因：其中一处调用点本身就在 `unique_lock` 作用域里，`std::mutex`
   不可重入 → **每次自死锁**。
2. 拆成 `release_own_turn` / `release_own_turn_locked` 两个版本。
   失败原因：仍有卡死，说明真正原因不在这些退出路径上（确实不在）。

**一个曾踩过的相关坑**（也已修，记录以便区分）：`write_turn` 闸门在"丢帧"
路径上不推进会导致 100% 挂死（GPU 画布 4 路并行丢设备时必现）。那是另一个问题。

#### 并行性能（修复后实测）

同一条素材演示片（1920×1080 / 624 帧 / 8 镜头）：

| 模式 | 耗时 | 加速 |
|---|---|---|
| `CAIYUN_WORKERS=1`（串行） | 363 s | 1.0× |
| `CAIYUN_WORKERS=8`（并行） | **46.5 s** | **7.8×** |

画面逐帧核对一致，无串镜。


## 10. 里程碑

> 状态以**代码与实测为准**，不以计划为准：写着"待做"却已完成的条目会误导读者
> （本表此前就把动画系统、win32 后端列为未来项，而它们都已完成）。

| 版本 | 内容 | 状态 |
|---|---|---|
| **v0.1** | core / codec / raster（含 **DPI 缩放**）/ text / md / ui（组件库）/ shell(headless) / control(TCP) / stpm / gallery + gbcode / 子代理 / 文档 | ✅ 已完成 |
| **v0.1+（本期追加）** | ① **g++ 优先、clang++ 次之的同口径编译器层**（自举 / 依赖追踪；显式 `target_triple`）② **GPU 渲染全链路**（D3D11 设备层 → 着色器原语 → 路径 → **DXGI swapchain 呈现**，见 §8.3）③ **三维与网格**（平台中立的 `Scene3D` + **软件实现**：z-buffer / 逐像素光照 / 近面裁剪；`Mesh` 生成与 OBJ 加载；原 OpenGL 方案经评估后移除，见 §8.4）④ **动画与过渡**（悬浮特效、时间轴推进、续帧协议）⑤ 性能优化（整帧重绘 63.2→≈12 ms）⑥ **视口剔除**（屏幕外不再绘制）⑦ **内置通道与桌面一致性**（文本默认与 DPI 默认两侧同源，见 §4.3/§4.2.1）| ✅ 已完成 |
| **v0.1.5（画廊全场景）** | ① 画廊补齐 Dialog/Toast/Tooltip/TextArea/禁用态/表格选中行/实时统计卡（28 组件全部有可视化场景）② `Toast` 自动消失（帧时间轴）③ `Table` 选中行（视觉+语义+属性）④ `TextArea` 属性面补齐 ⑤ **叠加层 z 序修正**（浮层在景上）+ `find/query` 覆盖叠加层 ⑥ `SceneView` 逐帧调试输出移除 | ✅ 已完成 |
| **v0.1.6（2026-10-11 「待做」清账轮）** | ① **纯 XML + JS 应用通路**（`st::xml` 解析 / `build_from_xml` / `ScriptBridge` / `apps/xmlapp`，见 §4.2.19–22）② **编辑器行尾注解**（`LineDecoration::end_text`：blame 的作者与日期）③ **行内字符级差异**（`diff_inline` 按**码位**而非字节；编辑器行内区间底色）④ **`st::edit::UndoStack`** 撤销栈原语 ⑤ **`st::ui::Viewport`** 二维缩放/平移 + 棋盘格透明底 ⑥ **`st::ui::ColorPicker`** HSV 面板 + 十六进制 + 吸管 ⑦ **`st::text` 三方合并**（五态区段，含“两侧同改不算冲突”）⑧ **`st::ui::timeline::Model`** 时间轴数据模型 ⑨ **部分暂存**（`build_partial_patch` + `WriteOp::StagePatch`）⑩ **`TitleBar` 品牌区**（不再复用 `leading` 槽）⑪ **墙钟帧间隔**指标（`wall_p50_ms`）⑫ gbcode：`--open` / 单文件历史弹窗 / blame 开关 ⑬ **构建期根治**：测试链接命令行超限（响应文件退路，**解锁新增测试文件**）+ `dbghelp`/`nanosrv` 库口径统一（`independent_project` 长期失败转 PASS） | ✅ 已完成 |
| **v0.1.7（2026-10-11 C 轮）** | ① **三方合并**：`st::text::merge_three_way`（五态区段，`BothSame` 不算冲突）+ `st::ui::MergeView`（三栏 + 逐块取舍 + 冲突跳转）+ `read_conflict_sides`（`git show :1:/:2:/:3:`）② **`st::ui::TimelineView`**（标尺/轨道/片段/播放头 + 拖拽移动与修剪）③ **逐行暂存界面**（差异视图勾选列 + 工具条 + `StagePatch`/`UnstagePatch`）④ **高频指针移动的帧内合并**（`st::ui::InputCoalescer`；louyue 做到「一笔一条历史」）⑤ **`st::ext::VideoDecoder`**（经 `ffmpeg` 子进程抽帧与读元信息，探测不到如实不支持）⑥ **测试框架的用例异常边界**（未捕获异常记 FAIL 而不再带走整进程）⑦ **`ScriptBridge::expose` 命名空间契约修正**（统一挂 `app.` 之下） | ✅ 已完成 |
| **v0.1.8（2026-10-18 gbcode 可用性实测轮）** | ① **终端忙闲语义**（`busy()` = “命令在跑”而非“shell 活着”；新增 `running`/`running_name`/`idle_ms`/`command_issued`）② **终端标签短名**（`shell_label` + OSC 标题 `tab_label` 归一）③ **UTF-8 BOM 剥离**（`fs::read_text` 公共入口）④ **二进制文件只读保护**（`looks_binary` + `OpenBuffer::binary` + 保存双拒）⑤ **Shift+Tab 无选区反缩进** ⑥ **CRLF 行尾自动配对** ⑦ **`Tree` 行读面/写面**（`labels`/`keys`/`rows_detail`/`activate_key`）⑧ **逐行暂存修正**：选择单位抬成“改动区段”、勾选列两栏都画、补属性面与动作面、`set_diff` 相等早退 ⑨ **状态栏编码格可点** ⑩ 新增 `tools/gbcode_usability_e2e.py`（真实使用路径≈60 条断言）⑪ **大文档卡顿根治**：文本宽度缓存改真 LRU（原“超 4096 条全清”）、`max_line_width` 惰性化、`width_cache_stats()` 可观测性（5 千行编辑帧 90ms → 12.7ms）⑫ **Markdown 预览大片空白**：组背景改为遍历前统一预画（原来逐行重画把文字盖掉）+ `MarkdownView` 补 `first_visible`/`last_visible`/`draw_stats`/`painted_groups` ⑬ **命令面板配色**：`apply_theme` 把主题色**写回 style**（原来只改字段）、`Input` 补 `apply_theme`（原来只在 measure 里做一次性“未设则填”）⑭ `Tree::measure` 连最宽值一起缓存（稳态 O(1)）⑮ 查找命中改按行分桶（100 万命中编辑帧 74.2ms → 28.6ms）| ✅ 已完成 |
| v0.2 | 文本选择与复制、更多组件（日期选择、图表）、X11 / Wayland 窗口后端 | 部分完成：**X11 / Wayland 已落地**（真后端，见 §4.6.1；2026-10-15）；文本选择与复制已实现（`ui_text_selection_*` 测试族）；日期选择、图表待做 |
| **v0.2.1（2026-11-24 Linux 真机适配轮）** | ① **X11 能力补齐**：窗口图标（`_NET_WM_ICON` 4 档 ARGB）、**跨进程剪贴板（ICCCM 双向真通）**、指针形态（`XC_*` 字体光标 11 种）、工作区（`_NET_WORKAREA`）、铺开 92%、铺满显示器、`set_size`、置底（`_NET_WM_STATE_BELOW`）、`restore`（`_NET_ACTIVE_WINDOW`）② **Wayland 剪贴板读取**（`wl_data_device`/`data_source`/`data_offer` 全链路 + MIME 协商）③ **四个真缺陷**：`XSetSelectionOwner`/`XConvertSelection` **参数顺序反了**（`selection` 在 `owner` 前）、`XErrorEvent` **字段偏移错位**（报出非法错误码 192 掩盖了真因）、**首帧不上屏**（`show_when_ready` 用了卡尺寸画布 + 之后无重绘）、**双缓冲槽复用丢底图**（局部上屏时槽里是两帧前内容）④ **GNOME 自动最大化时序**：映射后 10 ms 内 resize 到接近工作区会被最大化（实测 0/1 ms → 1854×1048；10 ms 起 → 1706×964）⑤ **三个真机验证工具**（桌面截图取证 / 窗口语义服务器侧取证 / 跨进程剪贴板双向）+ 三处逆向验证 ⑥ 控制通道补 `clipboard` 方法与 `app` 的窗口控制动作。详见 `docs/LINUX_DESKTOP_ADAPTATION_20261124.md` | ✅ 已完成 |
| v0.3 | Vulkan 合成后端、**图层缓存与局部重绘**、多窗口 | 部分完成：**局部重绘已落地**（损坏区机制，见 §4.2.8.1，实测 paint 38ms→1.86ms）；Vulkan 合成后端、多窗口待做 |
| v0.4 | 原生源码依赖生态（`st-packages` 索引）、`st publish` | 待做 |

## 11. 性能目标（v0.1 基线）

> **目标**是设计时的意图，**实测**是本机的真实数字。没有实测的项如实留空——
> 填一个“看起来达标”的猜测值比空着更糟。
>
> 📌 **2026-10-19 渲染性能专项（软件路径 14.9 → 5.15 ms / 1600×1000）**：
> 几何 sprite 缓存（矢量图案重复绘制只光栅化一次）+ `simd::over_row` + 阴影跳过被
> 不透明底覆盖区。逐项取证、回退验证与像素等价护栅见 **`docs/PERF_2026-10-19.md`**。
>
> 📌 **2026-10-14 内存/产物评估与本轮整改**：本节新增了「内存」「产物大小」两组**实测**
> 数字，并把原先笼统的「内存 < 20 MiB」改成**分档口径**（理由见下）。
> 本轮落地：无头缺省软件渲染器、链接后分离调试信息、字体按需驻留（内存映射）、
> 字体缓存去线程局部、缓存预算单点（`ST_MEM_BUDGET`）。逐项取证见 `docs/BACKLOG.md`。

| 项 | 目标 | 实测 |
|---|---|---|
| **稳态整帧重绘（软件，每帧全量）** | < 12 ms（CPU 软件路径，1600×1000） | **5.15 ms**（1280×800 **3.23** / 1080p **5.93** / 1440p **8.29**；优化前 14.89 ms） |
| 同一场景 GPU 路径（D3D11） | — | **1.87 ms**（软件路径到它的 2.8 倍以内） |
| 帧门禁场景（96 卡片 + 真实文本） | < 16.7 ms（60 FPS 预算） | **14.4 ms**（2026-10 性能轮；优化前 24.85 ms。场景与分解见 `docs/PAINT_DIAGNOSIS.md`） |
| `Tree` 大行数绘制（1000 行 / 400px 视口） | < 5 ms | **0.24 ms**（2026-10-14；逐行剔除前 5.36 ms，2000 行 10.74 / 5000 行 41.25 完美线性——视口只显示十几行却为全部行付账。量尺 `tools/ui_tree_rows_bench.cpp`） |
| `Tree` 大行数 measure（5000 行） | — | **0.004 ms**（2026-10-14；行宽缓存前 11.853 ms，4000 行 0.134 ms → 4200 行 **9.885 ms** 断崖。根因：文本层宽度缓存 4096 条满了**整表清空**，顺序扫描命中率≈0。量尺同上） |
| `List` 大项数 measure（5000 项） | — | **0.081 ms**（2026-10-14；项宽缓存前 25.927 ms，2000 项 0.192 ms → 2100 项 **10.923 ms** 断崖——2048 项 × 2 次 measure_width（label+subtitle）= 4096 正好撞上限。量尺 `tools/ui_list_items_bench.cpp`） |
| `Table` 大行数绘制（5000 行 × 4 列） | — | **0.502 ms**（2026-10-14；行/列视口剔除前 **113.274 ms**——旧代码的提前退出 `row.y >= bounds_.bottom()` 在 ScrollView 下永不触发（bounds 是内容全高）。量尺 `tools/ui_table_rows_bench.cpp`） |
| `CodeEditor` 大文件稳态帧（20000 行） | — | **3.83 ms**（2026-10-14；500→20000 行**恒定**——`visible_line_range()` 剔行做对了。首次绘制含一次性高亮：20000 行 106 ms。量尺 `tools/ui_big_editors_bench.cpp`） |
| `Terminal`（行模式）大日志稳态帧（20000 行） | — | **0.438 ms**（2026-10-14；多行 `Text` 排版缓存 + 逐行剔除前 **3298 ms**——每帧重折行全部内容 + 逐行量宽 + 逐行画，全不看视口。量尺同上） |
| `MarkdownView` 大文档稳态帧（4000 段） | — | **0.36 ms**（2026-10-14；改前 **13.463 ms**——组首行被剔除规则豁免，屏幕外每个组的 `paint_group` 都建 `Path` + `stroke_path`；改为组矩形相交 + 二分定位可见行。量尺 `tools/ui_rich_views_bench.cpp`） |
| `Tabs` 大标签数绘制（1000 标签） | — | **0.143 ms**（2026-10-14；改前 **2.437 ms**——两处：`tab_rect` 逐项累加× 每个 index 都调 = **O(N²)**，以及全量标签逐个 `ellipsize`+`measure_width` 不看视口。前缀和 + 标签级二分。被规模门禁抓到） |
| `MergeView` 大行数稳态帧（1000 行×2 侧） | — | **3.25 ms**（2026-10-14；200→4000 段**恒定**——逐段边界检查 + 列级剔除做对了。量尺 `tools/ui_rich_views_bench.cpp`） |
| `SelectPanel` 大选项数绘制（100/1000 项） | — | **0.44 / 1.01 ms**（2026-10-14；无剔除，**靠光栅层裁剪兑底**——画布=屏幕（800×600）时项在屏外的部分根本不会被画。注：若画布开成面板高会量出 3.7/461 ms，那是**假数字**，见 `docs/BACKLOG.md`） |
| `List` 大项数绘制（1000 项） | — | **0.25 ms**（2026-10-14；项是真子元素，走 `Element::paint` 的元素级剔除。量尺 `tools/ui_list_items_bench.cpp`） |

> **上述表格中的大内容项都有回归门禁**：`tests/ui_viewport_scale_gate_test.cpp`（十条，
> 口径为**尺度不变性** `t(N×)/t(1×)`——不依赖机器速度也不依赖编译档位，所以在默认 dev 档
> 就硬断言；判据 5.0，实测比值 0.96~2.27）。量尺（`tools/ui_*_bench.cpp`）只用于**取值**，
> 不做断言。
| 卡片两层投影（96 张/帧） | — | **6.9 ms**（优化前 14.0 ms：两层合一成一张缓存贴图，见 §4.2.10） |
| 圆角边框（96 条/帧） | — | **3.9 ms**（优化前 6.9 ms：环形填充替代描边，见 §4.2.10） |
| GPU 总帧（同上场景） | — | **1.53 ms**（优化前 24.66 ms） |
| GPU 送显 | — | **0.03 ms**（DXGI swapchain 前 6.55 ms，即 17×） |
| 渲染器选择 | 按实测选优 | `auto` 实测：软件 47.5 ms vs GPU 0.77 ms（1280×800 基准场景） |
| 构建：自举 / 增量 / 无改动 | — | 自举 ≈50 s；增量（改 1 单元）秒级；**无改动 dev 档 ≈1.6 s**（链接指纹命中直接跳过；此前每次重链 3.3 s） |
| 首帧（无头，1280×800） | < 40 ms | **≈2.8 ms（GPU）/ ≈13.3 ms（软件）**（2026-09-30 复测） |
| 脏区增量重绘 | < 3 ms | **≈1.9 ms**（2026-09-30 落地：悬停过渡帧 @2×DPI 软件，paint 38 ms → 1.86 ms；像素级等价测试见 `tests/ui_damage_test.cpp`） |
| 渐变填充（1200×36，debug bench） | — | **0.122 ms/块**（优化前 6.67 ms；纵向整行同色 + SIMD 整行混合，54×） |
| 控制命令延迟（无头空闲，ping） | — | **≈4.5 ms**（优化前 31.2 ms：示例 16 ms 硬编码睡眠 + Windows 15.6 ms 定时器粒度；见 `st/core/wait.hpp`） |
| 空闲 CPU（无头，30 s） | — | **≈0.6%（单核）** |
| 事件 → 画面更新延迟 | < 16 ms | *未测*（增量重绘后：本地命令到帧 ≈4.5 ms 命令延迟 + 帧内开销） |
| 字体：CJK 字形光栅化（首次） | < 2 ms/字 | **≈6.6 µs/字**（208 个生僻字首栅格化实测；缓存命中路径见 §4.2.8 剖析） |
| `tree`（1000 节点） | < 5 ms | **0.24 ms/帧**（400px 视口，可见约 15 行）；改动前 5.36 ms（**未达目标**）——量尺 `tools/ui_tree_rows_bench.cpp`，逐行视口剔除后与总行数无关（2000 行 0.24 / 5000 行 0.25）。**measure 侧**（刷新重排）：5000 行 **0.004 ms**（行宽缓存前 11.85 ms，4000→4200 行处有 **9.9 ms 断崖**——根因是文本层宽度缓存 4096 条满了整表清空） |

### 11.1 内存与产物（2026-10-14 实测）

**为何要分档**：原先只写「内存（空应用）< 20 MiB」，而实测最小应用
（`st init` 生成 + 3 个元素）在 Windows 上是 **176 MB**——差 8 倍。
逐项分解后能看清：**「20 MiB」在现代 Windows 进程上本来就不可能**
（MinGW CRT 基线 6.4 MB + 框架自设缓存数十 MiB + GPU 驱动进程内常驻 53 MB），
而那不是缺陷。真正的缺陷是两处**可以拿掉的**大项，本轮已修：
字体整文件驻留（~86 MB）与无头仍建 D3D11 设备（+53 MB/+55 线程）。

因此把目标改成**可达成、可验收**的两档口径（同一台机器、headless 软件路径是回归基准）：

| 项 | 目标 | 实测 |
|---|---|---|
| **内存：无头软件路径（空应用）** | < 120 MiB | ✅ Windows 实测（2026-10-15，gallery）：RSS **35.2 MiB** / 私有 20.5 MiB / 18 线程（dev 30.5）——整改前 Windows 176 MB / Linux 137.6 MiB | 
| 内存：窗口 GPU 路径（空应用） | < 250 MiB | ✅ Windows 实测（无头 auto，D3D11）：RSS 48.9 MiB / 私有 87.6 MiB / 73 线程（驱动栈差异：线程 73 vs 报告 55，同量级） |
| 其中：字体整文件驻留 | **< 5 MiB** | 本轮改为**内存映射**（文件页共享副本，压力下可回收）；实测取证见 `docs/BACKLOG.md` |
| 内存：缓存总预算 | 字形 24 + 整形 16 + SVG 16 MiB | `ST_MEM_BUDGET=low` 可声明式压到 1/4（CI / 低配） |
| **产物：release 最小应用** | — | **6.37 MB**（含 quickjs + sqlite 静态库，其中二者仅 0.87 MB） |
| 产物：dev/release 档 `st` 与示例 | — | 链接后**分离调试信息**：st 实测 **70.1 MB → 4.59 MB**（`.debug` 单独 66 MB，可交给 gdb/addr2line）；`--no-strip` 保留单文件调试 |
| 帧耗时：release（`-O2`，1280×800 全量重绘） | < 12 ms | **p50 1.35 ms / p95 2.09 ms**（2026-10-14 复测；dev 档 12 ms，见上表首行） |
| 启动 → 首帧日志（无头，1280×800） | — | **214 ms**（其中字体链全量读盘是大头；本轮改为按需读头部 + 映射后应降） |
| 空闲 CPU（无头，10~30 s） | — | **0.01%~0.6%（单核）**；10 s 采样零内存增长（无泄漏） |

#### 内存去向（Windows 实测 176 MB 的分解，本轮逐项处理）

| 构成 | 估算 | 本轮处置 |
|---|---|---|
| 进程基线（MinGW CRT + libstdc++ 静态） | ~6.4 MB | —（不可压缩） |
| **字体文件整读驻留**（15 个 face） | **~86 MB（49%）** | ✅ 改为内存映射（§11.1 上表）；`font_face_count` 改只读 512 字节头 |
| 帧缓冲（1536×960@DPI1.2） | ~5.9 MB | —（必需） |
| Tasks 池 8 线程栈 | ~8 MB | —（`hardware_concurrency` 夹取上限 8） |
| 字形 24 MiB + 整形 16 MiB + SVG 16 MiB | 56 MiB（预留上限） | ✅ 收敛到 `st::memory` 单点；`low` 档 ×0.25 |
| GPU 驱动进程内常驻（**仅 `auto`/`gpu` 路径**） | **+53 MB / +55 线程 / +4.6 GB 虚拟** | ✅ 无头缺省 `software`（不再探测 GPU） |
| 其余（exe 映像、解析表、分配器 arena、quickjs/sqlite 静态结构） | ~30–40 MB | —（差值法）|

**结构性结论（保持）**：内存问题不在「应用规模」而在「框架基座」——
最小应用（3 个元素）与 gallery（20+ 页全组件）实测几乎同值（183 vs 184 MB）。
