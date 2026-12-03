# AGENTS.md — 歌白智能体 (GEBAI Agent)

本文件是编码/维护本仓库时必须遵循的约定。**权威设计文档为 `DESIGN.md`**，任何设计层面的变更都必须在 `DESIGN.md` 中同步回写，二者保持一致。

## 项目是什么

GEBAI 的目标是**融合旧世界IT的所有技术，打造新世界智能的躯体**。它是一个极致动态扩展能力的智能体：单 TS 文件即可定义子 Agent 扩展能力。核心是稳定的「对话 → 工具调用 → 审批 → 执行」主循环，支持多用户安全隔离、多端部署（桌面 WebView / 浏览器 / 服务端）、以及通过修改自身代码实现的代码级自我优化。

设计目标、架构、模块接口、协议、安全模型、常量等全部以 `DESIGN.md` 为准。动手前先读 `DESIGN.md` 相关章节。

## 与用户/智能体协同开发的度量纪律（硬约束）

本仓库的开发闭环是「用户提观感 → 智能体量测 → 改 → 用户验收」。当验收信号是
**人的主客观感**（渲染、动画、配色、手感、性能体感）而不是测试红绿时，下列每条都是硬约束。
它们全部来自本仓库的**真实返工**（字体渲染优化，2026-10-04，数轮），不是通用建议。

1. **先量后改**：动手前先建一把**可复算的尺子**（脚本/探针落盘到 `shuangtian/tools/` 之类），
   把现象变成数字——不凭代码结构或直觉推断成因（实测：凭源码结构推出一条结论，
   把公式算出来才发现方向说反了）。
2. **尺子要拆成正交量**：一个聚合指标会把两类不同现象**互相掩盖**。
   （实测：“笔画粗细不均”至少包含几何宽度与墨色深浅两路，而旧尺子把它们混成一路，
   于是“有的笔画黑、有的笔画发灰”在它眼里根本不存在，优化数轮全落空。）
   先问“用户看到的到底是哪一路”，为每路建独立量。
3. **尺子口径必须与实际一致**：位图格式（灰度/亚像素）、坐标空间（物理像素/采样空间）、
   单位、主题（亮/暗）、DPI——不一致就是量了别的东东。
4. **参照取用户实际那条链路**：与外部实现比对时，基准要取用户真正看到的那个
   （真机、非无头、用户的实际主题与设置）。（实测：拿无头浏览器当基准，
   它不带桌面 GPU 合成、渲染比用户看到的更浅 ⇒ 方向反了，被用户当场驳回。）
5. **指标不等于结果**：「整体更锐」与「彼此更均匀」是两个问题，前者会盖住后者的恶化。
   质量类改动**除指标外必须看真实产物**（截图/成品），且要在用户实际配置下看；
   用户附上的图**先打开看**，不凭印象推断。
6. **一条假设一条实验，失败就回退**：多个改动捆在同一轮，失败时无法归因。
   回退要回到**能重建的提交**（revert/reset 到具体 hash），而不是“把改动手动改回去”。
7. **已排除项写下来**：每条被数据否掉的假设都记下（哪把尺子、什么数字），否则下轮重走。
8. **默认值是产品决策**：改默认值就是改了所有场景的默认观感，改动前用 `ask` 给出候选与
   实测差异，由用户定夺；定了之后把依据（数字）写进注释。

9. **先把反馈分解成量**：用户连提两次"更差"时，先问**这两报是一个量还是两个量**。
   实测（2026-10-07 行盒四报）：第二报（「背景偏下」）与第三报（「上部的背景没了」）
   不矛盾，而是同一个解的两个侧面——我用"改带的长短"去治"文字偏下"，
   保住了文字却破坏了带。**两个量只能用两个动作分别修**。
   判据：两个测度**几何上互不蕴含**（如"文字中心 vs 带中心" 与 "带高 vs 墨迹高"）
   ⇒ 是两回事，必须分开量、分开改。详见 `shuangtian/docs/perceptual_changes.md` §11。

10. **目标是「复刻某个成熟实现」时，第一条纪律是去读它的源码——不是先自造一套再调参逼近**。
    这一条是第 1 条（先量后改）的**前置分岔**：一旦确定要对齐的是 Skia / FreeType /
    某个开源引擎，那么“量”的对象就不是自己的观感，而是**参考实现的算法与精度模型**。
    实测代价（2026-12-03，字体栅格化）：先用自制采样光栅化器，再反复调
    「采样倍数 / 覆盖 S 曲线 / γ / 墨量补偿 / 网格拟合」去逼近 Skia，多轮后停在
    “看着挺接近”；而真实差距是结构性的——采样法像素级误差 0.031（≈3% 像素面积）、
    定义上就衔不下去，而 Skia 用**解析面积**（`SkScan_AAAPath`）根本没这一项。
    换成直接复刻后：精度变解析精确、栅格化快 **~85 倍**（19502μs → 230μs）、
    而**核心渲染代码还少了 26.6%**——自己探索的方案要靠一堆旋钮补精度，抄来的算法本身完备。

    四条硬要求：
    - **连精度模型一起抄**：定点位宽、舍入模式、吸附格、中间宽度都不是“实现细节”，
      而是输出结果的一部分（Skia 的 `FDot6` 顶点量化 / 1/16 X 吸附 / `fixed_to_alpha`
      若不复刻，就只能做到“看着差不多”）。
    - **先用有解析解的小例把数学钉死**（矩形 → 1.0、半切 → 0.5、面积守恒），
      这比反复截图快一个量级；再谈整体观感。
    - **先怀疑算法结构，再谈常数因子**：同一任务里差点去做 SIMD，一 profile 发现 96% 时间
      在「每像素重扫全部边」这个**复杂度**上——改活动边表收益 85 倍，SIMD 通常只给 2~4 倍。
    - **停手信号**：当你的方案里出现“补偿”类旋钮（墨量补偿 / 后处理校正 / 拟合补偿）时，
      它们往往是在补“前面某步做错了”的账——那一步的正确答案就在参考实现里。

    分流：这是**通用工程纪律**（放在本文件）；具体的算法对照表与实现踩坑在
    `shuangtian/docs/SKIA_TEXT_PORT.md`；观感类场景的完整循环在 `shuangtian/docs/perceptual_changes.md`。

## 分层纪律：库/框架的问题不在调用方修（硬约束）

**判据**：准备在调用方写下"为让它看起来对"的补偿（`±数字`、时序 hack、裁剪绕过）之前，
先问——**这是不是框架/库该给、而当前没给的一个量或能力？**

实测（2026-10-07）：在组件层加过的每一处偏移（`+1`/`+2`/自算分摊）**没有一处留到最后**，
且每一处都被用户一眼看出。根因是缺少框架低级组件，13 个调用方各自实现同一件事，
修一处不动另一处。判据与分类表见 `shuangtian/CONVENTIONS.md` §9.3 与
`shuangtian/docs/BACKLOG.md` 的"第一步：先分类"。**框架缺陷回框架修**，不在应用里绕过。

**推论（两处实现不一致时）**：不一致只说明"至少一个错"，**不告诉你该往哪边改**。
先判定哪个量**本质上应当是什么**，再改**错的那一侧**。只断言"两侧相等"的回归
抓不住"两边一起错"。详见同一份文档 §9.4 / `perceptual_changes.md` §12。

**推论（输入分型）**：写"吞掉某类输入"的兜底分支前，先问**这一类输入下游有没有消费者**。
障碍物按整块矩形吃掉**点击**往往是对的，但同一块矩形不该连**移动**也吃掉——
宿主（菜单栏/工具栏）靠它做悬停反馈。实测（2026-10-07）：菜单下拉的屏障吞了
`MouseMove`，于是"移到别的标题就切换"彻底失效（用户报的两条都由它引起）。
详见 `shuangtian/CONVENTIONS.md` §9.5；"依赖布局产物的几何要惰性求值"见 §9.6。

## 设计同步铁律

- `DESIGN.md` 是唯一权威设计来源。
- 当你修改了代码所体现的行为、接口、协议、存储布局、常量、命名规则等，**必须同步更新 `DESIGN.md` 对应章节**。
- 新增能力 / 工具 / 子 Agent 时，需在 `DESIGN.md` 中补充（功能列表、子 Agent 定义、常量表等）。
- 改动设计文档时，保持章节结构与既有措辞风格一致（中文、表格、代码块）。

## 技术栈与仓库结构

Bun workspaces + Turborepo 的 Monorepo：

| 包 | 路径 | 职责 |
|----|------|------|
| `@gebai/server` | `packages/server/` | 服务端核心：Hono、Agent 引擎、会话管理、子 Agent 装载/子会话运行、REST/WS/Webhook；**代码分层**：核心引擎与全局工具（`AgentEngine`/`ToolRegistry`/`Sandbox`/`SessionStore`/`LLMProvider`/全局工具）在 `src/core/`，应用层（HTTP/WS/Webhook/鉴权/配置）在 `src/` 根 |
| `@gebai/agents` | `packages/agents/` | TS 子代理包，**双域分居**：`src/agents/`（纯子代理定义——扫描域，丢文件即注册，无需排除清单）+ `src/core/`（基建组件：`analyzer/`、`browser/`、`cv/`、`code-tools.ts`、`shared/`）。**零 import `@gebai/server`**（编译期强制）；契约类型一律来自 `@gebai/sdk`，node 工具值导入走 `@gebai/sdk/node` |
| `@gebai/sdk` | `packages/sdk/` | 客户端 SDK：WS/REST 连接管理、类型定义、API 契约。**双入口**：主入口 `.` 为浏览器安全集（types/task-types/agent-contract + GebaiClient，**零 node 内建**）；node 内建模块（agent-utils/artifacts/projects/walk/paths）走 `@gebai/sdk/node`——**主入口混入 node 内建会致 web 构建崩溃**（vite treeshake:false 解析 `__vite-browser-external` 具名导出失败） |
| `@gebai/web` | `packages/web/` | Web UI：Vite 构建，打包进二进制 |
| `@gebai/desktop` | `packages/desktop/` | 桌面端宿主：`dist/gebai.exe`（纯 Bun `--compile` 单文件，浏览器形态）+ `dist/gebai-desktop.exe`（霜天原生宿主 `shuangtian/apps/gebai_desktop/`：自绘窗口 + 整窗 WebView2，服务端二进制由 `scripts/pack-desktop.ts` 挂在 exe 尾部；`launcher:build` = `st build` + 打包） |

- **原生桌面框架 霜天**：仓库根 `shuangtian/`（与 `custom/`、`keqing/` 平级）——C++23、全自绘、支持无头模式，对外提供 TCP 控制通道（协议 `st-control/1`）。**外部依赖共三个且源码随仓库分发在 `third_party/`**（nlohmann/json、quickjs-ng、batterycenter/embed；来源/许可/校验和台账见 `third_party/SOURCES.md`）；其余（渲染/字体/文本/Markdown/组件库/包管理与构建驱动）全部自研。自研工具链 `st`（`bootstrap.sh` 自举）负责构建/测试/禁令扫描，不依赖 CMake/Make/ccache；**编译并发默认按内存预算推导**（读 cgroup 上限，可用 `-j N` / `--max-memory` 覆盖）。独立工程可通过清单一句 `"framework": {"path": …}` 引用框架（源/头/标志/嵌入/工具链自动并入，见 `shuangtian/docs/independent_project.md`）。由 `shuangtian` 子代理驱动（开发闭环见 `DESIGN.md`「`shuangtian`（霜天原生桌面框架与智能体操控）」）。**注意**：`shuangtian/build/` 是构建产物目录，不要提交；改动框架代码后按提示跑 `st test`、`st test --san` 与 `st lint`。
- **二次开发域**：仓库根 `custom/`（`custom/agents/` 子代理定义 + `custom/core/` 依赖组件 + `custom/web/` 前端脚本，与 `packages/` 平级）——放置即注册、同名覆盖内置；上游更新时整个目录拷到新仓库根即完成迁移。
- **随包分发的大体积资源**：两类落点，均**不依赖用户系统安装**——① `resources/` 资源子仓库（独立 git 仓库，`{GEBAI_HOME}/resources/`，见其 `README.md`）存模型与运行时依赖——主仓库带下载清单与脚本（`scripts/resources.manifest.json` + `scripts/download-resources.ts`，`bun run resources:download`：多源 modelscope/huggingface/镜像 + sha256 校验），按清单自动拉取即得同构目录，无需克隆子仓库；② 构建期内嵌产物（`*.embedded.generated.json`，gzip base64，已 gitignore）+ 运行时释放到 `{GEBAI_HOME}/vendor/<name>/`（d2js / playwright driver）与资源目录 `{GEBAI_HOME}/resources/vendor/cv/`（CV 运行时）。**内置 ripgrep**（`grep`/`glob` 的 rg 引擎）**只走后者**（内嵌产物）——来源收敛为「npm 包」与「系统」两条，`resources/` 刻意不存第二份二进制副本；解析链与双引擎对齐规则见 `DESIGN.md`「内置 ripgrep」，重新生成用 `bun run --cwd packages/server build:rg`（取 rg 顺序：`GEBAI_RG_PATH` → node_modules 的 `@vscode/ripgrep`（`optionalDependencies`，经 npm registry 分发平台子包，拉不到不阻断 `bun install`）→ 系统 `PATH`；不落盘资源、不联网下载）。
- 语言：TypeScript，运行时 Bun。
- Web 框架：Hono（服务端）、Vite（前端构建）。
- LLM 接入**不依赖第三方 AI SDK**，自行实现 OpenAI 兼容 `chat/completions`、OpenAI `responses` 与 Anthropic `messages` 三类接口的请求与 SSE 流解析，统一抽象为 `provider.chat()`。

## 常用命令

```bash
# 安装依赖（Bun workspaces）
bun install

# 开发（脚本调试模式，GEBAI_HOME 为项目根目录）
bun run dev          # 或 turbo run dev

# 构建（内含两项仓库自检：gitignore 误伤的源码、入库文件的 UTF-8 BOM；任一不过直接失败）
bun run build
bun run check:repo   # 单独跑：确认没有"存在于工作树但从未入库"的源文件
# 判定表与豁免在 scripts/check-repo-core.ts（主：源码扩展名 / 产物段名 / EXEMPT_PREFIXES）；
# 报错而该路径确实由生成器产出或资产清单托管时，**在那里加一条精确路径 + 理由**（写清谁生成/重建入口），
# 不要放宽 IGNORED_SEGMENTS（全局段名会盖住真实漏项）。判定核有单测（scripts/check-repo-core.test.ts）。
bun run check:bom    # 单独跑：入库文本文件不得带 UTF-8 BOM（判定核 scripts/check-bom-core.ts + 单测）
# PS1/BAT/CMD 是**必须带 BOM** 的例外（PowerShell 5.1 读无 BOM 脚本按 ANSI 代码页解，带中文的脚本会静默无输出）；
# 工具侧的写入口径已统一去 BOM（write/edit 都是），写入工具别再选「UTF-8 with BOM」。
# 写文件时：PowerShell 5.1 的 `Set-Content/Out-File -Encoding utf8` **必带 BOM**，用 pwsh 7 或不给编码参数。

# 测试（bun test，测试文件与被测代码同目录 *.test.ts）
bun run test                 # 经 turbo：**命中缓存时会回放日志而不真跑**（要确信就跑下面两条或加 --force）
bun run --cwd packages/server test   # 真跑：原生 --parallel 进程池（默认 12 并发，实测最优）+ 失败用例串行复验
                                     # GEBAI_TEST_PARALLEL=N 调并发，GEBAI_TEST_TIMEOUT=ms 调单用例超时（默认 20s）
bun run --cwd packages/sdk test
# 客卿 Python 侧：keqing/python/tests/*_test.py（纯标准库运行器，已由 bun test 包装；缺解释器自动跳过）
python3 keqing/python/tests/run_tests.py

# 覆盖率
bun run --cwd packages/server test:coverage

# 类型检查 / Lint
bun run typecheck        # 全量：各包 + custom/ 二开域 + 根 scripts/（turbo 只覆盖 packages，后两者由根脚本补检）
bun run typecheck:custom   # 只检二开域（custom/）
bun run typecheck:scripts  # 只检根 scripts/（仓库级构建/下载脚本）
bun run lint

# 变异台（开发期复核：故意改坏 status-core，看矩阵认不认得出来）
bun run mutate:status    # 约 30 秒，退出码 0 = 全部符合期望；跑成功自动刷新证据指纹 stamp.json
                         # 改了 files/status-core.ts 及其判据面就要跑——忘了跑的话 bun test 会红并提示这条命令
bun run mutate:status:why # 只读自查：指纹过期了没、该不该重跑（毫秒级；0=不必跑、1=要跑）

# 霜天（原生桌面框架，C++23；与 TS 侧测试相互独立）
(cd shuangtian && ./bootstrap.sh)                    # 自举工具链（首次/工具链改动后）
(cd shuangtian && ./build/bin/st build gbcode --profile dev) # 构建示例（增量：改一文件约 3s）
(cd shuangtian && ./build/bin/st test)               # 框架单元测试（219 项 / 3956 断言）
(cd shuangtian && ./build/bin/st test --san)         # ASan + UBSan 档（发现 UB 即视为 bug）
(cd shuangtian && ./build/dev/bin/gbcode --st-headless --st-enable-script --st-frames 3)  # 脚本层示例（默认关闭，需显式开关）
(cd shuangtian && ./build/bin/st lint)               # 禁用特性静态扫描（须 0 违规；豁免在 CONVENTIONS §8 登记）
(cd shuangtian && python3 tools/st_win_check.py)       # Windows 窗口后端验证（wine+Xvfb：真实鼠标/键盘/缩放 + 截图）
(cd shuangtian && python3 tools/st_project_check.py)  # 独立工程全链路验收（init→构建→运行→控制通道→缓存→交叉编译）
(cd shuangtian && ./build/bin/st doctor)             # 环境自检（编译器/交叉工具链/后端/字体）
(cd shuangtian && ./build/bin/st build gallery --toolchain=mingw)  # 交叉编译出 Windows 可执行（需 g++-mingw-w64-x86-64）
(cd shuangtian && python3 tools/st_visual_check.py)  # 无头视觉验证：两档 × 三示例全序列 + 截图 + sanitizer 报告检查
(cd shuangtian/vendor && sha256sum -c CHECKSUMS.sha256)  # 第三方源码未被就地修改（台账见 sources.json）

# 端到端验证（Playwright + Chromium，不进 bun test：需要一份在跑的服务端与真终端会话）
bun run e2e:term         # 文件工作台终端：尺寸/折行/配色/搜索/键位/标签/粘贴/关闭确认/刷新接管（31 项）
bun run e2e:term:tui     # 终端独占模式：vi / less / watch / htop（备用屏、SIGWINCH、鼠标上报）（23 项）
bun run e2e:term:edit    # 终端的行内编辑：光标移动与前删/后删、宽字符、折行、输入法整段提交（30 项）
bun run e2e:term:all     # 三者依次跑；失败现场截图落 /tmp/gebai-e2e（E2E_ARTIFACTS 可指定）
```

## 跨平台作业（Windows 宿主 / WSL 验证）

本仓库主要在 Windows 上开发、在 WSL 里跑跨平台验证，以下两条是踩过的坑：

- **向 WSL 传命令不要嵌套转义，落成 .sh 文件再执行**。经 `sh` 工具走 `cmd → wsl → bash` 时，多层引号会被逐层吞掉或改写（`\$HOME` 会变成字面量 `"$HOME"`，导致 PATH 错乱、`node`/`sed`/`tail` 报 command not found）。正确做法：把命令写成 `.sh` 文件，再用 `wsl -e bash <文件>` 执行；确需一行式时只用最朴素的形式，不要混用单双引号与转义。
  （相关：`.gitattributes` 把 `*.sh` 钉为 LF 检出——CRLF 的脚本在 WSL 里会因解释器行尾粘了 `\r` 而失败。）
- **跨 Windows/WSL 同步仓库代码一律走 git，不要 `cp` 拷工作区文件**。拷过去会带行尾、也会让你在**落后的 HEAD** 上验证（看起来“没改动/行为不符”，实际跑的是旧代码）。WSL 侧用 `git fetch origin && git reset --hard origin/master` 对齐后再验证。
  `core.autocrlf=true`：索引里是 LF、Windows 工作区是 CRLF，所以行尾差异本身不会进提交；出问题的是拷贝造成的工作区假差异与版本落后。

## 编码约定

- **接口优先**：`LLMProvider`、`AgentEngine`、`ToolRegistry`、`SessionStore`、`EnvManager`、`AuthService`、`Sandbox`、`EventBus`、`ContextCompressor` 等核心概念通过接口定义，便于 mock。
- **依赖注入**：核心模块无副作用、依赖显式注入，可独立实例化测试；不隐式访问全局单例。
- **工具可测试**：全局工具与子 Agent 工具函数体为纯函数或可注入依赖的函数工厂，天然支持并发加载与测试。
- **不引入第三方 AI SDK**：LLM 请求与流解析自行实现。
- **不要添加无关注释**：除非必要，代码注释从简；遵循文件内既有风格。
- **环境变量示例同步**：任何新增/变更的环境变量都必须同步写入根目录 `.env.example`（含注释说明与示例值）；`.env` 不入版本库，示例文件与 `DESIGN.md`「环境变量配置」表、`core/agents/env-catalog.ts` 的面板白名单三处保持一致。
- **大文件改动用 `edit`，不走 `read` → 加工 → `write`**：`read` 读超长文件（或经 js/py 工具桥读）时返回的是一段**截断提示文本**（形如 `[输出超长，已截断，完整内容见文件: truncated/read_xxx.txt]`）而**不是文件内容**——把它 `write` 回去会把整个文件覆盖成一段提示语。脚本里 `read` 之后要回写同一文件时，先看返回的 `truncated` 字段：为真则改用 `edit` 定点改。

### 模块分层与自动扩展

- **服务端目录按领域分层**（详见 `DESIGN.md`「服务端目录结构」）：`routes/`（REST 按域）、`ws-handlers/`（WS 消息按域）、`boot/`（compose/serve/cli）、`core/{base,llm,engine,tools,support,session,schedule,exec,fs,git,browser,security,agents}`——core 根目录只放构建生成物，禁止往根平铺新源码文件。**注意**：`cv/`、`analyzer/`、`browser/` 桥接等基建已迁 `@gebai/agents`，server 侧 `core/browser/` 仅剩 `fetch-proxy`（新增基建前先确认归属包）。
- **依赖单向**：`base` ← `support`/`security` ← 各领域 ← `engine` ← 传输层 ← `boot`；`core/` 内部模块**禁止 import `core/tools` 聚合 barrel**（其目录扫描顶层 await 会因反向依赖成环产生未初始化绑定）——共用能力直引 `core/support/*`、`core/security/*` 叶子模块。
- **全局工具零注册**：新增全局工具 = 在 `packages/server/src/core/tools/` 新建导出 `export const globalTools: GlobalToolEntry[]` 的文件（契约见 `tools/shared.ts`），不改任何中央注册表——与子 Agent 同款「丢文件即注册」扩展模型。
- **REST 路由 / WS 处理器按域新增**：新路由域在 `routes/` 新建 `register{Domain}Routes`（经 `routes/context.ts` 的 RouteCtx）并在 `app.ts` 装配；新 WS 消息类型在 `ws-handlers/` 对应域文件加 handler（入口守卫在 `ws.ts` 统一）。
- **托管应用（`apps/` 与 `{GEBAI_HOME}/data/apps/`）不是“往仓库里堆文件”，而是一条有契约的机制**：新增一个应用只需丢目录（含 `index.html` + 可选 `app.json`/`server.js`）或丢一个 `apps/*.ts` 内联定义，**不改任何注册表**（与子 Agent/全局工具同模型）。应用后端跑在**宿主进程内**，所以默认只在本地模式且非安全模式下开启（`GEBAI_APPS_BACKEND=auto`）——给应用后端加“访问工具”这类需求时，先想清楚这是在打破多用户隔离（见 DESIGN「托管应用」）。

### 命名与命名空间

- **子 Agent 概念术语（消除模型误解的关键）**：`agent_load` = **装载**（模块语义，类比 import 子模块：工具并入当前工具集，无独立上下文）；`subsession_run` = **子会话运行**（会话语义：派生一个或多个子会话执行任务，一个入口覆盖「隔离新上下文（spawn）+ 预加载子 Agent」与「继承父会话上下文（fork）」两种形态，同步阻塞执行或 `async:true` 后台运行）。代码/注释/系统提示词/文档一律用「装载/子会话运行」，不用「加载/调用子Agent」。详见 `DESIGN.md`「装载 vs 子会话运行（概念模型）」。
- 子 Agent 名：`[a-z0-9_]+`（小写字母/数字/下划线）。
- 子 Agent 工具名：`[a-zA-Z0-9_]+`（不含 `.`/`-`/`:`）。
- 全局工具名：`[a-z][a-z0-9_]*`（小写开头，不含 `.`/`-`/`:`）。
- **工具输入参数名一律蛇形**：`[a-z][a-z0-9_]*`（`old_string`/`full_page` 风格，不用驼峰——驼峰/连字符键是弱模型回显 schema 的高频出错形态）；描述文本引用参数名同样用蛇形。输出 `data` 字段与跨端协议键（WS 载荷、playwright 桥）不在此列。引擎派发点（`core/base/tool-args.ts`）对模型生成的名/键做容错归一，工具自身仍以蛇形契约为准。
- 工具总名（`{agent}_{tool}`）长度 ≤ 40 字符。
- 命名空间采用**单下划线**，路由按「全局精确匹配 → 子 Agent 最长前缀匹配」两步解析；全局工具名不得以任何 `{agent}_` 开头，子 Agent 名不得互为前缀（**注册期校验**，违反即抛错；无构建期独立校验）。

### 存储与分片

- 所有数据存于 `GEBAI_HOME`（脚本调试=项目根目录，二进制=`~/.gebai/`）。
- 按文件数量增长的目录（`sessions/`、`feedback/`）做多层分片，禁止单目录堆积过多文件：hex ID（会话/反馈）分片段**直接取 ID 自身前缀**（前 2 位/第 3-4 位——肉眼可从 ID 推目录）；非 hex 键按哈希分片。分片仅影响存储布局，上层感知逻辑路径。（`tmp/truncated/` 在会话目录内，随会话分片，无需额外分片。）

### 安全

- **绝不提交密钥**：`.env`、API Key、令牌、密码不得进入版本库（已 gitignore）。不要复制或打印 `.env` 中的明文密钥。
- 多用户模式下按「用户 → 会话」两级隔离；所有会话操作校验归属。
- 路径沙箱：服务端部署模式限制文件工具访问范围，拒绝 `../`、绝对路径、符号链接（路径穿越）。
- 日志脱敏：日志走**标准输出/错误**（无文件 sink、无轮转），不记录密码/令牌/密钥明文，敏感字段以 `***` 替代（env 回显经 `maskEnv`），会话内容默认不落日志。**新增日志用 `log.*`**（`@gebai/sdk/node`，受 `GEBAI_LOG_LEVEL` 过滤）；宿主/工具据以解析的协议性输出（如 `[gebai] listening on http://…`）保持 `console.*` 不经级别过滤。
- 环境变量作用域：`{AGENT_NAME_UPPER}_*` 前缀为命名约定与前端目录白名单口径；运行时硬边界是脚本子进程/`js` ctx 的敏感变量剔除（按完整结尾单词匹配 `_KEY`/`_TOKEN`/`_SECRET`/`_HASH` 等形态），多用户沙箱模式下生效。

## 测试策略

### 硬约束：改了 `status-core` 判据面，必须跑变异台（不靠人记）

`packages/web/src/files/status-core.ts`（文件工作台状态格判据）与其判据矩阵、变异体清单、变异台执行器
构成一个**判据面**：改动其中任何一份，上一次的「21/21 杀」就不再代表当前源码，必须重跑变异台。

```bash
bun run mutate:status   # 约 30 秒，退出码 0 = 全部符合期望；跑成功自动刷新证据指纹
bun run mutate:status:why  # 自助定位：指纹过期了没、该不该重跑（只读，毫秒级；0=不必跑、1=要跑）
```

**判据面 = 四份根 + 它们递归引用到的本仓源码（依赖闭包），改了其中任何一份就要重跑**（按内容判、不按文件名判——改一句注释也算）：

| 文件 | 在判据里充当什么 |
|------|----------------|
| `packages/web/src/files/status-core.ts` | **被审对象**（33 条变异体全部施加在它身上，含其 9 个导出函数与全部文案） |
| `packages/web/src/files/status-matrix.test.ts` | **判官**（杀/活的唯一判据来源，34 用例 / 511 断言） |
| `tools/mutation/status-core/mutants.ts` | **变异体清单**（33 条历史缺陷清单，新增一条而没跑最易忘） |
| `tools/mutation/status-core/bench.ts` | **执行器**（基线/杀活的判定逻辑、行尾归一） |
| `tools/mutation/status-core/closure.ts` | **依赖闭包**（闭包算法本体，链路 `bench.ts` → `stamp.ts` → `closure.ts`）——当前**唯一**一份闭包成员 |

面外的文件（`stamp.ts` / 闸门自身 / 两份面外测试 / `test-preload.ts` / 文档）改了**不会**红，且不该进面（详见 `DESIGN.md` 同节）。**依赖闭包自足**由闸门自动核：面内文件新增对面外源码的依赖会当场红，逼你决定「进面并跑台」还是「豁免并写理由」。真仓闭包**非空且零漏**也由闸门专盯（`20d245fe` 之前它恒为空集——空集 = 机制在、但一次都没拦过）。

**这条不靠你记得**：变异台跑成功会把「指纹面 + 实测结果」写进入库的
`tools/mutation/status-core/stamp.json`，而 `packages/web/src/files/status-mutation-gate.test.ts` 在
**每次常规测试**里用当前源码对账这份指纹——改了判据面而没重跑，`bun test` 当场红，失败信息
直接给出补跑命令（并逐份列出「记录值 → 现在值」，不用猜）。所以正常流程是：**改完 → 跑 `bun test`（或 `bun run --cwd packages/web test src/files/`）
→ 若红则按提示跑 `bun run mutate:status` → 再跑测试**。拿不准要不要重跑时用 `bun run mutate:status:why`（毫秒级）。

变异台**本身**不进 CI 门禁（串行 30 秒，且 CI 满载的抖动会把测试抖动失败记成「变异被杀」——在
`code` 类上就是一次**假通过**），进的是对这个证据做一次哈希核对的无抖动门。判据（含那张判据面表）、
五类变异体、已知盲区（含那条**不是缺陷、别去修、也别叫它「等价变异」**的「残余 1」）见
`DESIGN.md`「测试策略 → 变异验证 → 判据面 / 防忘闸门」。

- 统一 `bun test`，测试文件与被测代码同目录（`*.test.ts`）。
- **turbo 的 `test`/`build` 是带缓存的：命中时回放日志、不真跑**。要确信“真跑过”就用 `bun run --cwd <pkg> test` 或 `turbo run test --force`。跨包依赖目录（`keqing/`、`custom/`、其他包的 `src/`）已声明进 turbo `inputs`——改它们会让相关包的构建与测试**失效重跑**（否则会拿到陈旧产物与陈旧的 PASS）。
- **客卿 Python 侧测试**：`keqing/python/tests/*_test.py`（纯标准库运行器 `run_tests.py`；pytest 风格命名但不依赖 pytest，缺依赖的用例用 `skip()` 显式跳过）。已由 `bun test` 包装（`packages/server/src/core/agents/keqing-python.test.ts`），缺 Python 解释器时跳过而非失败（`GEBAI_TEST_PYTHON` 可指定解释器）。
- **环境封闭**：测试进程不读仓库 `.env`（`packages/server/bunfig.toml` 的 `[test] preload` 清 `GEBAI_`/`CODE_` 变量 + `loadConfig` 的 `loadDotEnv` 在 test 期跳过）；**该 preload 只在包目录下生效**——从仓库根直接跑 `bun test packages/server/...` 不会加载它（工具/脚本跑测试请用 `--cwd packages/server`，否则仓库根 `.env` 会污染断言）。断言不得依赖开发者本地配置或宿主环境变量。
- **跨平台**：涉及平台分支的用例显式注入平台参数（如 `platform: "win32"`），不随宿主平台漂移。
- **DOM 桩不跨文件泄漏**（`packages/web`）：该包测试依赖基线 DOM（`packages/web/bunfig.toml` 的 `[test] preload` → `packages/web/scripts/test-preload.ts`），因为不少页面模块在 **import 期就绑定真实 DOM**。测试文件**不得整体替换** `document`/`window`（会把基线盖掉，而 Bun 同进程跑完全部测试文件，后加载的文件看到的是上一个文件留下的桩），只补自己需要的字段（`doc.documentElement ??= …`）；被用例刻意当作**缺省**验证回退路径的全局（如 `IntersectionObserver`）不装进基线。
- **并行安全**：新增测试不得在仓库目录内写文件/改 mtime（用 `mkdtempSync`）、不得依赖固定端口/固定临时路径。测试以**原生 `--parallel` 进程池**运行（多文件同时跑，默认 12 并发），因此：
  - **不得用墙钟/固定 sleep 做判据**。并行满载时调度延迟可达数百 ms～数秒，「先 sleep(N) 再断言」与「`Date.now()` 差值小于 X」会随机失败（实际踩过：`engine.test.ts` 的同批并行用例拿 `<230ms` 判并行、取消用例拿 `<600ms` 判取消生效）。判**并发/时序**要用确定性信号：并发峰值计数（两个工具同时 active）、事件/状态收敛（`waitFor(() => 条件)` ）、落盘内容里的标记。
  - **等待用条件轮询，不用固定时长**；超时上限要留足（满载下正常路径也能拖到数秒），条件满足即返回，不拖慢正常路径。
  - **不要用「计数恰好等于 N」做等待条件**（`waitFor(() => list.length === 2)`）：计数跳过目标值时会永远等不到；用「至少 N」并在之后断言具体内容。
  - **`run()` 类入口可能是异步推进的**：入队后立即 `await` 完成态前，先确认它已离开可入队态（仍处 `queued` 时再次发起会被幂等短路，目标轮次永远不会来）。
  - 真实 spawn 类用例给足用例超时（默认 20s，`GEBAI_TEST_TIMEOUT` 可覆盖）。
  - 失败用例会被**自动串行复验**区分「并行抖动」与「真失败」：抖动不阻塞提交但会告警并附复现命令；反复抖动的用例应当按上面的规则修掉，而不是依赖复验。
- **真起服务进程的用例必须自收尾且环境隔离**（实机冒烟类）：外部拉起器创建的子进程**不受测试进程 job object 约束**，测试退出不会自动回收——用例必须 `try/finally` 杀进程树（`state.json` 记的 PID + 端口属主 + `taskkill /T /F`）并删临时目录；`GEBAI_HOME` 指向用例临时目录、显式关闭后台副作用（`GEBAI_IDLE_TODO_ENABLED`/`GEBAI_TASKS_ENABLED`/`GEBAI_FEISHU_BOT_ENABLED`/`GEBAI_GC_DISABLED`）——残留实例没有任何会话，会持续抢跑真实实例的闲时待办与定时任务。
- 分层：单元测试（核心模块必须，零外部依赖）→ 集成测试（mock LLM Provider 跑 AgentEngine 主循环）→ 契约测试（WS/REST/SSE 消息格式、SDK 一致性）→ E2E（mock LLM + 内存存储跑主路径）。
- 覆盖率门槛（**目标值**，无 `coverageThreshold` 配置与 CI 强制，靠约定）：核心引擎（`AgentEngine`/`ToolRegistry`/`EnvManager`/`Sandbox`/命名空间解析）行覆盖率 ≥ 90%；工具函数 ≥ 80%；整体 ≥ 70%。
- 可伪造性：`LLMProvider`、时间、文件系统均有测试替身（fake），测试不依赖真实网络/时钟/磁盘。
- 自我优化（`self_optimize`）修改代码后，测试是唯一准入凭证；测试失败自动回滚。
- **验证界面/几何要读被测对象自报的值**，不要信旁路探针：探针与被测应用可能是
  **两个不同版本的二进制**（改动落在头文件 inline 函数上时尤甚——实测探针报 `4.13`、
  应用报 `-0.03`，因为增量构建按 mtime 判定、复用了缓存的 `.o`）。
  **屏幕上看到的是应用的值**，所以断言"应用现在是什么状态"必须读组件的属性面；
  探针只用于建立/校验口径。详见 `shuangtian/CONVENTIONS.md` §7.5。
- **合成输入不一定触发交互状态**：hover / 焦点 / 拖拽这类**状态相关**的交互，
  要**确认真实输入并先读自报状态**（`hovered`/`focused`/`open_index`…）再量结果。
  实测（2026-10-07）：控制通道 `input.mouse` 移动后 `hovered` 仍为 false（悬浮没触发），
  我却据此在静止画面上"确认了根因"。把**前提断言**当成测量的一部分。
  详见 `shuangtian/CONVENTIONS.md` §7.6。

## 如何新增子 Agent

> 参照实现：TS 侧 `packages/agents/src/agents/shuangtian/`（定义 + 工具集 + 控制通道客户端 + 提示词 + 测试齐备的最小样板）。

1. 在 `packages/agents/src/agents/` 下新增定义：**单文件** `{name}.ts`、**目录** `{name}/{name}.ts`（`{name}/index.ts` 为回退入口；系统提示词可拆 `{name}.md` 由 ts 导入并修饰），或 **纯提示词** `{name}/{name}.md`（零 TS）。
   **TS 定义形态必须导出 `export const def: SubAgentDef`**（纯提示词 `.md` 形态无需此项）——加载器只读 `mod.def`，未导出即报「未导出 def（须 export const def: SubAgentDef）」加载失败。字段：`name`/`description`/`systemPrompt`/`tools`（省略即纯提示词子 Agent）/`requiresApproval`/`preload`/`dependencies`（依赖名单：装载/预加载/`subsession_run` 自动连带装载，工具与提示词按依赖方命名空间复用，不在本 def 重复声明）/`envVars`（可配置环境变量声明，`{AGENT_NAME_UPPER}_` 前缀，自动汇总进前端面板白名单）/`projectRoot`（默认项目根兜底）/`writeGuard`（写范围守卫）；契约定义见 `packages/sdk/src/agent-contract.ts`，模板见 `DESIGN.md`「子Agent文件格式」（顶层可先导出同名常量再组装，如 `export const preload = false` + `export const def = { ... }`）。
2. **纯提示词简化定义**：仅需系统提示词的简单/组合式子Agent 可直接放 `{name}/{name}.md`（零 TS，可选 frontmatter `description`/`dependencies`/`preload`/`env_vars`）；`tools` 省略时自动注入编排工具（`agent_list`/`agent_load`/`subsession_run` + `bg_task`），组合式子Agent 在提示词中说明编排策略即可。
3. 命名符合规则；工具名无需关注前缀，总 Agent 自动加 `{agent}_` 命名空间。
4. 构建时自动扫描收集（零注册）；可按需选择性打包（构建期环境变量 `GEBAI_BUILD_SUBAGENTS` 包含 / `GEBAI_BUILD_EXCLUDE_SUBAGENTS` 排除（两者互斥）/ `GEBAI_BUILD_PRELOAD`，无 CLI 参数；镜像构建由裁剪档案统一驱动，见 `docker/README.md`「裁剪」）。
5. 同步在 `DESIGN.md` 中补充该子 Agent 的说明与总览表。

## 如何新增全局工具

1. 在 `packages/server/src/core/tools/` 下新建文件（或并入既有域文件），导出 `export const globalTools: GlobalToolEntry[] = [{ name, tool, project? }]`——`project` 声明 `projectAware` 包装（`true` 默认 / `"workdir"` 附工作目录参数）。
2. 工具名符合全局工具命名规则（`[a-z][a-z0-9_]*`）；重名在聚合时抛错。
3. dev 形态重启进程即生效；二进制形态由 `packages/server/scripts/build-tools.ts` 构建时自动收进 bundle 注册表。
4. 命名空间专属工具（不进全局表）落 `@gebai/agents` 的 `src/core/shared/`（或域内文件，如 `code-tools.ts`），由子 Agent def 以 `{agent}_{tool}` 引用——server 侧原 `core/tools/extras.ts` 已整体迁出，**不要再往那里放**。
5. 同步在 `DESIGN.md`「总Agent全局工具」补条目。

## 提交 / 验证

- 提交前先看 `git status` / `git diff`，只暂存预期文件，不提交密钥。
- 完成后运行 `bun run test`、`bun run typecheck`、`bun run lint` 确认通过。
- **动了文件工作台状态格判据面就要跑变异台**（`bun run mutate:status`）——判据面 = `files/status-core.ts` + `files/status-matrix.test.ts` + `tools/mutation/status-core/{mutants,bench}.ts` **四份根，加上它们递归引用到的本仓源码（依赖闭包；改了被 `import` 的模块同样要重跑——当前真仓是 `tools/mutation/status-core/closure.ts`）**（**按内容判**：改一句注释也算）。跑成功会自动刷新 `stamp.json`；忘了跑的话常规测试会红并告诉你这条命令（闸门清单见上「测试策略 → 硬约束」）。
- 设计变更记得回写 `DESIGN.md`。
