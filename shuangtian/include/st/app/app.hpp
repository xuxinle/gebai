#pragma once

/// 应用运行时：装配 后端 + 字体 + UI 树 + 控制通道 + 帧循环。
/// 无头模式与窗口模式共用同一条渲染路径（软件光栅器 → 帧缓冲 → 后端 present）。

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "st/app/splash.hpp"
#include "st/core/async.hpp"
#include "st/control/control.hpp"
#include "st/ext/script.hpp"
#include "st/core/error.hpp"
#include "st/perf/frame.hpp"
#include "st/perf/report.hpp"
#include "st/platform/instance.hpp"
#include "st/shell/shell.hpp"
#include "st/text/text.hpp"   // font_stack() 的返回类型（只读字体栈）
#include "st/ui/core/ui_root.hpp"
#include "st/ui/core/window_control.hpp"

namespace st::app {

/// 解析文字抗锯齿形态（命令行 `--st-text-lcd` 取值；`auto` 时再看 `ST_TEXT_LCD`）。
///
/// **默认 `true`（亚像素）**——以**用户机器上 VS Code 的实测**为准（2026-10-21）。
///
/// 为什么不是灰度：曾经因为“黑字上的彩边太多”把默认改成灰度，但那**方向错了**。
/// 同口径实测（同文本、14px、暗底、中性像素）：
///
/// | 来源 | 实心% | 过渡% | 平均覆盖 | 彩边(到连线垂距) |
/// |---|---|---|---|---|
/// | **VS Code 实拍** | 40.5 | 59.5 | 0.687 | **33.5** |
/// | DWrite ClearType（natural） | 38.6 | 61.4 | 0.664 | 56.7 |
/// | DWrite 灰度 | 34.6 | 65.4 | 0.741 | **0.5** |
///
/// 实心与覆盖率只在**亚像素侧**对齐，且 VS Code 的彩边 33.5 远高于灰度的 0.5
/// —— **VS Code 用的是 ClearType 亚像素**（它是 Electron/Chromium，跟随系统 ClearType 设置）。
/// 另有直接判据：同一条笔画内相邻像素的 R-B 摆幅中位 **130**（灰度不可能）。
///
/// 所以“彩边多”的真因不是“不该用亚像素”，而是**霜天的亚像素实现比 Chromium 更极端**
/// （通道极差 P99 208 vs 173）。要修的是实现，不是关掉这个模式。
[[nodiscard]] auto resolve_text_lcd(std::string_view mode) -> bool;

/// 解析界面字号缩放（命令行 `--st-ui-font-scale` 取值；`auto` 时再看 `ST_UI_FONT_SCALE`）。
///
/// 取值：`auto`（→ `ST_UI_FONT_SCALE` → 1.0）/ 数值字面量（限定在 `[0.5, 3]`——
/// 超出范围会让界面无法使用，属于拼写错误而非意图）。
[[nodiscard]] auto resolve_ui_font_scale(std::string_view mode) -> float;

struct AppOptions {
  int width{1280};   ///< 逻辑宽（UI 坐标）
  int height{720};   ///< 逻辑高
  /// 启动时是否把窗口**铺开到工作区**（默认 true）。
  ///
  /// `true`：按工作区 92% 打开——适合主窗口类应用（IDEA/VSCode 的形态）。
  /// 实测原因：屏幕 3840×2160 + DPI 1.5 ⇒ 工作区 2560×1392 逻辑，而应用期望
  /// 1440×900，旧实现停在 1440×900（**占屏 56%×65%**），用户描述为“右边下方全是桌面、
  /// 页面混乱不可用”。所以默认铺开。
  ///
  /// `false`：**严格用 `width/height` 建窗**，只夹上限（超屏时才缩，且绝不放大）。
  /// 常驻面板/轻提示这类“就该是小窗口”的应用必须置 false：否则 460×620 的提醒卡
  /// 会被撑成整屏（实测：相期在 2355×1280 的全屏尺寸下启动，用户看到的是
  /// “窗口没有圆角”——实际上窗口有两个屏那么大，圆角在屏外）。
  bool fill_work_area{true};
  /// **铺满整块显示器**（含系统任务栏条带）：桌面壳/全屏展示类窗口用。
  ///
  /// 为真时启动直接按 `rcMonitor` 建窗，**跳过** `fill_work_area` 的 92% 收敛——
  /// 两者语义相反（一个要留边距和任务栏，一个要把整个屏当画布）。
  /// 术语与降级契约见 `shell::WindowOptions::fill_monitor`。
  bool fill_monitor{false};
  /// **钉在窗口层最底部**（任何普通窗口都浮在它上面）。
  ///
  /// 由后端**持续维持**（不是一次调用），见 `shell::WindowOptions::stay_at_bottom`：
  /// “在最底层”是一个每帧都要守住的不变量，应用层自己轮询做不到。
  bool stay_at_bottom{false};
  /// **显示/隐藏系统任务栏**（Windows 上是 `Shell_TrayWnd`）。
  ///
  /// 默认 `true`（不动它）。桌面壳要替代原生桌面时置 false 并让窗口铺满显示器：
  /// 只“盖上去”不“让位”的话，任务栏仍占 `rcWork`、仍会从底边弹出来。
  ///
  /// 还原由应用负责（进程外的全局状态）：后端在窗口销毁时会兜底还原一次，
  /// 但那只覆盖“正常退出”这条路径。
  bool system_taskbar_visible{true};
  /// 显示器工作区的逻辑尺寸覆盖（0 = 问后端）。
  ///
  /// 为何需要它：高 DPI + 小屏上“可用逻辑空间不够”是个**只在特定硬件组合下**
  /// 出现的问题（13寸 1080p + 200% 缩放 ⇒ 960×540 逻辑）。没有这个覆盖值，
  /// 无头模式永远模拟不出那个场景，回归测试只能靠猜。显式给出后，
  /// `fit_window_to_work_area()` 就按它夹尺寸——于是“小屏高 DPI”可复现、可断言。
  math::Size work_area_override{0.0f, 0.0f};
  float scale{0.0f}; ///< DPI 缩放：0 = 自动（ST_SCALE 环境变量 → 后端默认：win32 查窗口 DPI，
                    ///< headless 查系统显示缩放（Windows）/1.0（其它）；显式值不被覆盖）
  /// 窗口标题（窗**系统**标题：任务栏 / Alt+Tab / 窗口列表里看到的那个）。
  ///
  /// ⚠ **默认值是空串，不是 `"霜天应用"`**（2026-12-25 改）——
  /// 旧默认值非空，导致各应用惯用的 `if (app.title.empty()) app.title = "我的应用";`
  /// **永远不生效**。实测代价：曲谱应用的标题栏写着「动态简谱 · Jianpu」，
  /// 而任务栏/Alt+Tab 里全是「霜天应用」——同一个窗口两个名字，
  /// 而代码看上去一点没错（每个应用里都规规矩矩写了空判）。
  ///
  /// 空串的语义是“没有应用自己的标题”，由后端在**建窗时**回落成中性的
  /// `kWindowTitleFallback`（而不是反过来：默认值非空、应用无法用空判覆盖）。
  std::string title{};
  bool headless{false};
  std::string backend{};              ///< 空=自动（无显示则 headless）
  /// 渲染器：`auto`（**按实测帧耗时选更快的那条**）/ `gpu` / `software`。
  ///
  /// 渲染器：**空串 = 未指定**（无头后端解析为 `software`；窗口后端解析为 `auto`）/ `auto` / `gpu` / `software`。
  ///
  /// 为何缺省是**空串而不是 `auto`**（2026-10-14 修）：两者在字符串上**不可区分**，
  /// 于是无头后端无法兑现“显式 `auto` 照旧探测”这个承诺——实测后果是
  /// `--st-renderer auto` 的无头 GPU 基准**静默跑在软件路径上**（1.44 ms → 11.49 ms），
  /// 被当成 8.8 倍性能回归。改成空串后三态可区分：
  /// 空 = 各后端自己的缺省；`auto` = 真的探测；`gpu`/`software` = 按名。
  ///
  /// 为什么不硬编码 GPU 优先：渲染器优劣与机器强相关（GPU 弱、驱动差、或呈现路径
  /// 仍需 CPU 拷贝时，软件反而更快）。`auto` 的职责是**测出来**，而不是猜。
  std::string renderer{};
  /// **窗口先用软件画布秒开，后台备好 GPU 后再升级**（默认 `true`）。
  ///
  /// ## 为何需要（实测，2026-10-27）
  ///
  /// GPU 初始化（建 D3D11 设备 ~330 ms + 着色器管线 ~55 ms）发生在
  /// **窗口可见之前**的同步路径上：
  ///
  /// | 渲染器 | 窗口出现 |
  /// |---|---|
  /// | `software` | **147~163 ms** |
  /// | `gpu` | **498~549 ms** |
  ///
  /// 也就是说 350 ms 的“双击后没反应”是无谓的——软件画布的**稳态帧只要
  /// 1.59 ms**（paint 0.55 / present 1.03），完全能先支撑界面运行。
  ///
  /// ## 它做什么
  ///
  /// 建窗时**先分配软件画布并立即返回**，另一个后台线程只做“建设备 + 预热管线”；
  /// 设备就绪后，主线程在帧边界把画布换成 GPU 并建 swapchain（`CreateSwapChain`
  /// 需要消息泵，所以这一步必须留在主线程）。上层（UI/排版/绘制代码）无感。
  ///
  /// ## 什么情况下**不生效**（保持可复现）
  ///
  /// - `renderer` 被显式指定为 `gpu` / `software`；
  /// - 无头后端（没有窗口，也不存在“秒开”之说）。
  ///
  /// 于是 `--st-renderer gpu` 仍是“一开始就用 GPU”的严格语义，
  /// 测试/基准拿到的仍然是一条确定的路径。
  bool defer_gpu{true};
  /// **启动卡**（首帧画完前那张「磨砂 + 品牌 + 脉冲」的画面，见 `st/app/splash.hpp`）。
  ///
  /// 默认开：它填的是实测 **~395ms 的纯底色停顿**（`docs/STARTUP_UX_STUDY_20261108.md`）。
  /// 关掉只用于两类场合：① 截图/基准要**确定性首帧**（启动卡会多出几帧，
  /// 帧序号与耗时分布都会变）；② 嵌进别人进程的宿主（观感该由宿主决定）。
  ///
  /// 无头后端与 `decorations=true`（系统窗框）自动不生效。
  bool splash{true};
  /// 启动卡的调参（不填就用 `SplashStyle` 的默认档）。
  ///
  /// 为何放在 `AppOptions` 而不是只给环境变量：观感参数属于产品决策，
  /// 要能被**应用自己**声明（裁云的片头风格与 gbcode 的编辑器风格不该一样）。
  SplashStyle splash_style{};
  /// 启动卡的**背景磨砂**（Win32: DWM Acrylic）。**默认关**（2026-11-08 改）。
  ///
  /// ## 为何默认关（用户要求“只看到悬浮的动画”）
  ///
  /// Acrylic 是**整窗材质**：开了它，窗口本身就会显形成一块方块——
  /// 即使画布 alpha=0。实测（`tools/backdrop_level_probe.cpp`）：
  ///
  /// | 档位 | 窗口角 | 与桌面一致 |
  /// |---|---|---|
  /// | 开 | `#1E1E20` | 否（方块可见） |
  /// | 关 | `#15151A` | **是**（只有卡悬浮） |
  ///
  /// 启动卡现在走**纯分层窗口**（`Backend::set_layered_present`）：卡外真透明。
  /// 代价是卡内透出的是**清晰背景**而非模糊——这是用户确认过的取舍。
  ///
  /// 想回到“磨砂玻璃”观感时把它置 true（但那样窗口会以方块形式显形）。
  bool splash_backdrop_blur{false};
  /// 启动期的**小窗口**（用户要求：首帧没出来前不要露出整个窗口，只露出那张卡）。
  ///
  /// ## 为何必须改窗口尺寸，而不是把卡画在透明窗口里
  ///
  /// 磨砂（Acrylic）是**整窗**材质：即使画布 alpha=0，磨砂层也会把整个窗口显形。
  /// 所以“只显示卡”唯一干净的做法是让**启动期的窗口本身就是卡的尺寸**；
  /// 首帧画完后先把窗口拉回真实尺寸、再显示，两件事同一帧完成（用户看不到中间态）。
  ///
  /// 意外的好处：画布从 6.8MP 降到 ~0.15MP，启动卡的绘制与上屏降到 1/45 量级
  ///（实测上屏 19ms → <1ms）。
  bool splash_card_window{true};
  /// 启动期小窗在卡外留的边距（逻辑像素）。
  ///
  /// 纯分层档（卡外真透明）下光晕不画，所以这个边距只是“别把卡切掉”的保险量。
  /// 早先它是 26 + `glow_radius * 0.55`（约 63），因为那时要给 68px 的光晕腾地方；
  /// 现在光晕不画了，过大的边距反而让窗口尺寸无谓地大于卡。
  float splash_window_margin{10.0f};
  /// 是否让窗口系统画标题栏/边框（默认 `false` = 自绘，见 `CONVENTIONS.md` §10 第 7 条）。
  bool decorations{false};
  /// 是否可缩放（拖边改尺寸）。
  bool resizable{true};
  /// 是否给窗口挂系统外阴影（DWM 阴影），让窗口与背景分出层次（默认 `true`）。
  ///
  /// 自绘窗框拿掉了系统边框，也就丢掉了系统给框架窗口画的那圈阴影——后果是
  /// 窗口边缘与桌面融为一体（用户报的“和其他窗口不区分、没有层次”）。
  /// 关掉它只为远程会话/无合成环境，或做 A/B 对比（详见 `WindowOptions::window_shadow`）。
  bool window_shadow{true};
  /// 文字抗锯齿形态：`auto` / `on`（亚像素）/ `off`（灰度）。
  ///
  /// 默认**亚像素（LCD）**，且**内置通道（无头）与桌面窗口同一默认**——
  /// 截图里的文字与实际运行看到的是同一种合成方式，开发闭环的视觉判断才成立。
  /// 需要可逐像素断言的灰度基准（跨版本回归对比等）时显式传 `--st-text-lcd=off`。
  std::string text_lcd{"auto"};
  /// **Skia 管线的对比度系数**（`--st-text-skia-contrast`）：`auto` / `[0,1]` 数值。
  /// 对应 Skia 的 `SK_GAMMA_CONTRAST`（默认 0.5）。
  ///
  /// ⚠ 它**几乎只作用于亮底**（暗底 `linDst` 衰减到零，连 `contrast = −100`
  /// 也不改一个字节）。`auto` = `0.5`，即 Skia 的 `SK_GAMMA_CONTRAST`——
  /// **亮暗不分档**。详见 `src/app/app.cpp` 的 `kLightContrast`。
  std::string text_skia_contrast{"auto"};
  /// **LUT 之后的覆盖率 gamma**（`--st-text-post-gamma`）：`auto` / 数值（`[1,3]`）。
  ///
  /// 对覆盖率做 `c^g`：`1.0` = 完全等价于 Skia（默认、零开销），`>1` 使中间调变浅。
  /// `auto` = `1.0`——**亮暗不分档**，即 Skia 等价。
  ///
  /// 它是 **Skia 没有的一道工序**，所以默认必须是 1.0；保留它只为当手动逃生舱
  /// （暗底上对比度旋钮被 `linDst≈0.004` 归零，真要轻微打薄只剩这一条路）。
  std::string text_post_gamma{"auto"};
  /// **彩色 emoji（COLR 分层）**（`--st-text-color-emoji`）：`auto`（= 开）/ `on` / `off`。
  std::string text_color_emoji{"auto"};
  /// **界面字号缩放**：`auto` / 数值字面量（见 `resolve_ui_font_scale`）。
  ///
  /// 作用在整条字号阶梯上（xs/sm/base/lg/xl/2xl/3xl 同乘），间距与控件高度不动——
  /// 理由见 `Metrics::scale_fonts`。默认 1.0（不改基准），可用命令行或 `ST_UI_FONT_SCALE`
  /// 在不重编的前提下调档。
  std::string ui_font_scale{"auto"};
  std::string control_bind{"127.0.0.1"};
  std::uint16_t control_port{0};      ///< 0=自动分配
  std::string control_file{};         ///< 写入 {port,pid,...} 供客户端发现
  /// 开放控制通道的 `script` 方法与脚本宿主能力（**默认关闭**）。
  ///
  /// 脚本 = 在应用进程内执行代码；控制通道的设计前提本是"没有任意代码执行入口"，
  /// 开启它是一次显式姿态变更，故必须由宿主应用主动决定，不随监听端口联动。
  bool enable_script{false};
  /// 脚本配额（仅 `enable_script` 时生效）：内存/栈/单次执行时限/转换深度。
  ext::ScriptLimits script_limits{};
  std::string screenshot_dir{};       ///< 控制通道 `encode=file` 的落盘目录（空=会话临时目录）
  std::string font_latin{};           ///< 显式指定拉丁字体文件（空=自动探测）
  std::string font_cjk{};             ///< 显式指定 CJK 字体文件（空=自动探测）
    ui::ThemeMode theme{ui::ThemeMode::Light};
  /// **内置主题名**（`st/ui/style/builtin_themes.hpp` 里的那些；空 = 不用）。
  ///
  /// 与 `theme` 的分工：`theme` 只决定**明暗基准**（影响文本 gamma、卡片描边强度
  /// 这类派生量），而 `theme_name` 指定一套完整的调色板。两者同时给时：
  /// `theme_name` 生效，`theme` 被它自己的 `base` 覆盖。
  ///
  /// 为何不用 `theme_file` 传内置主题：内置主题必须**开箱即用**
  /// （用户不该为了用默认观感而先下载一份 JSON）。
  std::string theme_name{};
  /// **自定义主题文件**（JSON，稀疏覆盖，见 `st/ui/style/theme_io.hpp`）。
  ///
  /// 命令行 `--st-theme-file PATH` > 环境变量 `ST_THEME_FILE`。空 = 用内置主题。
  /// 加载失败（文件不在 / 语法错 / 未知 token）**不阻止启动**，也不静默——
  /// 退回内置主题并写一条告警日志：主题是外观配置，不是运行前提
  ///（与“配置写错不该让进程崩”的失败安全姿态一致）。
  ///
  /// 优先级：`theme_name` 的调色板 → 本文件覆盖 → 运行期 `theme.set`。
  /// 这样“选一套主题再用文件微调”是自然写法。
  /// **窗口/任务栏图标**（PNG 字节，通常是编译期嵌入的资源）。
  ///
  /// 为何交给应用而不是框架自己找文件：图标是产品资产（各应用各不相同），
  /// 而应用已经是单文件交付——它用 `b::embed<>` 把 PNG 嵌进来，这里只收字节。
  /// 空 = 不设（保持系统默认图标）。后端不支持时只记告警，不阻止启动。
  std::vector<std::uint8_t> window_icon_png{};
  /// **应用标识**（Linux 桌面用它认应用：`.desktop` 文件名与 hicolor 图标名）。
  ///
  /// ## 为何需要它（2026-11-29：“Linux 也要支持运行时图标与文件管理器图标”）
  ///
  /// Wayland 没有“设置窗口图标”协议。Linux 的唯一标准路径是：
  ///
  /// ```
  /// 窗口声明 app_id -> 合成器找同名 .desktop -> 从其 Icon= 取图标
  /// ```
  ///
  /// 所以 `app_id` 直接决定三件事：dock/任务栏图标、概览里的应用名、
  /// 以及**窗口能不能被归到正确的应用**（而不是“一个孤立的未知窗口”）。
  ///
  /// 命名按 freedesktop 规范：**反向域名，且与 `.desktop` 同名**。
  /// 空 = 用后端的默认值（现为 `shuangtian`，多个应用会挤到同一身份）。
  std::string app_id{};
  /// 是否在启动时安装/刷新 `~/.local/share` 下的 `.desktop` 与 hicolor 图标。
  ///
  /// ## 默认**开**（2026-11-29 改为开；旧值关）
  ///
  /// 旧默认为关、还要手传 `--st-install-desktop-entry`，理由是“写用户目录需要知情”。
  /// 但实际后果是：**默认跑起来的应用根本没图标**——dock 里是占位方块、
  /// 应用列表里没有它、文件管理器里是齿轮。用户报的“不像 win32 那样有全套图标”
  /// 根因就在这里：能力写了，却默认不启用。
  ///
  /// 而“知情”这件事在 Linux 桌面上本就是**默认期待**：每个装了应用的用户都预期
  /// 它出现在应用列表里（安装器（.deb/RPM/Flatpak）**全都会**装一份 `.desktop`）。
  /// 霜天应用是单文件交付，没有安装器这个环节，所以只能在首次运行时自己补。
  ///
  /// 退出机制留了：`--st-no-desktop-entry`（不想被写用户目录时显式关掉）。
  /// 仅 Linux 有意义（其他平台不需要，后端默认 `Unsupported`，静默忽略）。
  bool install_desktop_entry{true};
  /// 启用系统托盘（常驻类应用的形态）。
  ///
  /// 默认关：只有“想常驻”的应用才要托盘，普通应用多一个孤立图标只是噪音。
  /// 后端不支持时（无头/未实现平台）只告警，不阻止启动。
  bool tray_enabled{false};
  /// 托盘图标 PNG（空 = 用 `window_icon_png`）。
  std::vector<std::uint8_t> tray_icon_png{};
  /// 托盘悬停提示（空 = 用窗口标题）。
  std::string tray_tooltip{};
  /// 关窗→托盘常驻：`true` 时用户点 × 只隐藏窗口（进程与托盘图标保留），
  /// 退出只能走托盘菜单（或显式 `request_quit`）。默认 `false`（关窗即退出）。
  /// 无托盘（未启用/后端不支持）时自动退化回“关窗即退出”。
  bool tray_minimize_on_close{false};
  /// **单实例模式**：再次启动时**激活已有窗口**并退出，而不是再开一个。
  ///
  /// 为何默认关：只有“常驻/单文档”型应用才要它（工具集、聊天、笔记）。
  /// 多窗口型应用（浏览器、编辑器多开）反而需要多个实例——把它默认打开会
  /// 改掉它们的心智。
  ///
  /// 与托盘的搭配：`single_instance + tray_minimize_on_close` 是“常驻工具”的
  /// 完整形态——关窗后进程还在托盘，用户再点图标时把那个窗口叫回来
  /// （后台线程等激活信号 → 主循环每帧取走 → `window_restore()`）。
  ///
  /// 未拿到锁时：`start()` 返回 `Busy`，并已投递激活信号。应用应据此**以 0 退出**
  /// （而不是报错退出）；`--st-headless` / `--max-frames` 等自检形态**不参与**单实例
  /// （它们是“临时跑一下”，不该把用户的窗口叫出来）。
  bool single_instance{false};
  /// 单实例的锁名（缺省用应用名）。
  ///
  /// 何时需要自己给：同一台机器上跑**同一应用的不同配置**（如 dev-tools 正式版与
  /// 开发调试版）时，它们该各自只能开一个，而不该互相抢。
  std::string single_instance_key{};
  std::string theme_file{};
  std::string log_level{"info"};
  std::uint32_t max_frames{0};        ///< >0 时跑满即退出（无头冒烟/CI 用）
  bool exit_on_ready{false};          ///< 首帧后立即退出（自检用）
  double frame_budget_ms{16.0};       ///< 帧间隔目标

  /// **渲染基准帧数**（>0 = 跑这么多帧、且每帧强制整帧重绘；0 = 正常交互）。
  ///
  /// ## 为何在框架而不在应用（2026-12-03）
  ///
  /// `st perf` 默认给应用传 `--bench N`——不传的话静止界面从第二帧起就不脏，
  /// `paint_frame` 走空帧早退，**拿不到稳态样本**（实测只有 3 个，报告会诚实地说
  /// “样本不足”，那份报告没用）。
  ///
  /// 但这个开关一直只有 gallery 自己实现，其它应用一律以
  /// `未知参数: --bench` 退出——于是「**只有 gallery 能被 `st perf` 量**」。
  /// 实测（gbcode）：走 `--bench 0` 才能跑，而那时量到的是空帧（p50 **0.02ms**），
  /// 与真实每帧 38ms 差三个数量级。同理还踩到过：`shuangtian_run` 与 `st perf`
  /// 用的 `--headless`（而非 `--st-headless`）也不被应用识别。
  ///
  /// 收进框架的理由与 `profile_frames` 完全相同：它是**测量口径**，不是产品行为；
  /// 每个应用各自接一次的结果就是“只有一个应用能被量”。
  ///
  /// 语义：主循环里每帧先 `root().mark_dirty_all()` 再 `tick()`（与 gallery 的
  /// `run_render_bench` 同一手法），跑满帧数后**不自己退出**——`st perf` 要靠控制
  /// 通道取报告，取完由它发 `shutdown`（开剖析时如此；没开剖析则跑完即退）。
  std::uint32_t bench_frames{0};

  /// **帧剖析采样帧数**（0 = 不剖析）。>0 时创建一个 `perf::FrameProfiler`，
  /// 逐帧记录阶段/元素，并可通过 `Application::perf_report()` 取回诊断报告。
  ///
  /// 为何是应用层选项而不是环境变量：剖析结果要被**自动化流程**消费（`st perf`
  /// 与控制通道都得能按需开），而环境变量只能启动期决定。
  std::uint32_t profile_frames{0};

  /// **`defer_gpu` 是否真的生效**：`defer_gpu` 为真、且渲染器**未被显式指定**。
  ///
  /// 抽成函数而不是在两处各写一份：`app.cpp` 用它决定“要不要交给后端”，
  /// 回归测试也用它。本仓有前车之鉴（`resolve_ink_compensation` 的注释）：
  /// 实现与测试各写一份默认值时，它们会静静地跑在不同判据上。
  ///
  /// 为何显式渲染器要排除：`--st-renderer gpu` / `software` 是“我要一条确定的路径”，
  /// 测试与基准靠它可复现。尤其 `software` 必须真的全程软件，
  /// 不能被延迟升级偷偷换成 GPU（否则基准数据就不可比了）。
  [[nodiscard]] auto defer_gpu_effective() const noexcept -> bool {
    return defer_gpu && renderer.empty();
  }
};

/// 应用：实现控制通道所需的宿主能力（`control::Host`）+ 自绘窗框所需的窗口控制
/// （`ui::WindowControl`）。
///
/// 为什么两个接口都在这一层收口：`control` 与 `ui` 都不该认识 `shell::Backend`
/// （依赖方向），而平台差异只能住 `platform_*`（`CONVENTIONS.md` §10 第 1 条）——
/// `Application` 本来就同时认识后端与 UI 树，把窗口动作在这里"折"一次，
/// 应用代码与组件就都不需要平台分支。
class Application final : public control::Host, public ui::WindowControl {
 public:
  Application(std::string name, std::string version, AppOptions options = {});
  ~Application() override;
  Application(const Application&) = delete;
  auto operator=(const Application&) -> Application& = delete;

  /// 设置根组件并运行（返回进程退出码）。
  auto run(std::unique_ptr<ui::Element> content) -> Result<int>;
  /// 直接运行**已设置**的根组件（返回进程退出码）。
  ///
  // ── 多窗口 ──
  //
  // 主窗口恒为 "main"，由 root_ + impl_->backend 直接承载；
  // 子窗口是轻量壳（自持界面树与后端窗口），共享文本端口/主题/DPI。
  //
  // 为什么不是「再建一个 Application」：实测那样能工作，但每个实例都要跑一遍
  // 完整后端初始化（注册窗口类、探测 GPU、加载字体表、起控制通道端口），
  // 而且主题、字体缩放、快捷键表这些**应用级**配置会分裂成互不相认的多份。

  /// 子窗口创建参数。
  struct WindowRequest {
    std::string id{};        ///< 空 = 自动生成 "win-N"；不可为 "main" 或与现有重复
    std::string title{};
    int width{480};
    int height{320};
    bool resizable{true};
    bool decorations{true};
  };

  /// 窗口总数（含主窗口，所以恒 >= 1）。
  [[nodiscard]] auto window_count() const -> std::size_t;
  /// 全部窗口 id（主窗口 "main" 在首位）。
  [[nodiscard]] auto window_ids() const -> std::vector<std::string>;
  /// 创建子窗口。返回实际使用的 id（自动生成时便于调用方拿名字）。
  auto create_window(const WindowRequest& request) -> Result<std::string>;
  /// 销毁子窗口（主窗口不可销毁）。
  auto destroy_window(std::string_view id) -> Status;
  /// 取某窗口的界面树（"main" 或子窗口 id；找不到 = nullptr）。
  [[nodiscard]] auto window_ui_root(std::string_view id) -> ui::UiRoot*;
  /// 该窗口是否请求关闭（宿主循环据此收尾）。
  [[nodiscard]] auto window_close_requested(std::string_view id) -> bool;
  /// 某窗口的标题。
  [[nodiscard]] auto window_title(std::string_view id) const -> std::string;
  /// 某窗口是否可见。
  [[nodiscard]] auto window_visible(std::string_view id) const -> bool;
  /// 某窗口的视口尺寸（逻辑像素）。
  [[nodiscard]] auto window_size(std::string_view id) const -> math::Size;

  /// 与 `run(content)` 的区别很实在：后者会先 `set_content(...)`，
  /// 因此 `run(nullptr)` 会把先前 `set_content` 的界面**清掉**（实测踩过：
  /// 先建好界面再 `run(nullptr)`，结果界面是空的）。
  /// 「先 set_content 建界面 → 用 on_ready 装依赖启动态的东西 → run()」是推荐写法。
  auto run() -> Result<int>;

  /// 启动完成后的回调（在 `start()` 成功之后、主循环之前调用一次）。
  ///
  /// 用途：那些"需要应用已经起来才能做"的初始化——典型是装载脚本逻辑层
  /// （脚本宿主在 `start()` 里创建，之前拿不到 `script()`）。
  void on_ready(std::function<void()> callback);
  /// 设置根组件（`run()` 内部同样调用；用 `start()`+`tick()` 自驱主循环时先调用本方法）。
  void set_content(std::unique_ptr<ui::Element> content);
  /// 请求退出（控制通道 `app.quit`、快捷键、信号均走此处）。
  void request_quit() override;
  void request_repaint() override;

  // —— control::Host ——
  [[nodiscard]] auto root() -> ui::UiRoot& override { return root_; }
  [[nodiscard]] auto app_name() const -> std::string override { return name_; }
  [[nodiscard]] auto app_version() const -> std::string override { return version_; }
  [[nodiscard]] auto backend_name() const -> std::string_view override;
  [[nodiscard]] auto headless() const -> bool override;
  [[nodiscard]] auto viewport() const -> math::Size override { return root_.viewport(); }
  // ── 全局热键（`control::Host`；委托到后端，2026-12-01 补齐）──
  //
  // 注意：这里**不能**再声明一个 `global_hotkey_supported() const`——
  // `control::Host` 已经有同名虚函数，两者会构成“同名同签名的两次声明”
  // （不是覆写也不是重载，编译直接报 cannot be overloaded）。
  // 所以 `control::Host` 那一份直接内联转发到后端的对应入口。
  [[nodiscard]] auto global_hotkey_supported() const noexcept -> bool override {
    return global_hotkey_available();
  }
  [[nodiscard]] auto registered_hotkeys() const -> std::vector<int> override {
    return registered_global_hotkeys();
  }
  [[nodiscard]] auto simulate_hotkey(int id) -> bool override;
  [[nodiscard]] auto device_scale() const -> float override;
  /// 系统基准缩放（桌面环境给的参考值；应用内切档不改它）。
  ///
  /// 应用内“切 DPI”的**下限**：低于它就会比同屏其他应用小一圈
  /// （2026-11-29 用户报“DPI 1x 怎么那么小”）。
  [[nodiscard]] auto base_scale() const -> float override;
  /// 缓冲倍率（每逻辑像素多少缓冲像素）。与 `device_scale` 不等：
  /// 后者是系统缩放（1.25），前者是协议整数倍（ceil(scale) = 2）。
  [[nodiscard]] auto buffer_scale() const -> float override;
  /// 自检：把合成器给的原始指针坐标换算成逻辑坐标（透传给后端）。
  [[nodiscard]] auto pointer_to_logical(math::Point surface) const -> math::Point override;
  auto set_device_scale(float scale) -> Status override;
  /// **系统缩放跟随**（两条 DPI 路径中的第二条，见 `shell.hpp` 里那张表）。
  ///
  /// 保持逻辑视口、把物理尺寸按比例变（桌面环境改了缩放时走这条）。
  [[nodiscard]] auto apply_system_scale(float scale) -> Status override;
  /// 当前显示器**工作区**的逻辑尺寸（已扣任务栏/系统栏）。
  ///
  /// 应用用它把窗口初始尺寸**夹到屏幕范围内**——写死逻辑尺寸（如 1280×800）
  /// 在小屏高 DPI 上会超屏：13寸 1080p 开 200% 缩放时可用逻辑区只有 960×540。
  /// 无头/后端不支持时退回当前视口尺寸（语义：“窗口就是全部可用空间”）。
  [[nodiscard]] auto work_area_logical() const -> math::Size;
  /// 这台显示器能给的最小逻辑视口（低于它三栏布局会互相挤压）。
  [[nodiscard]] auto min_logical_size() const -> math::Size;

  /// 本应用能否把外部窗口嵌进来（原生子窗口宿主能力）。
  /// 无头 / 未实现平台 / 应用尚未 `start()` 时为 `false`（**如实上报，不假装**）。
  [[nodiscard]] auto child_view_supported() const -> bool;
  /// 按子进程 pid 找它的主顶层窗口句柄（找不到/平台不支持 → `nullptr`）。
  ///
  /// 为何放在 `Application` 而不是让调用方自己调后端：句柄类型要**平台无关**地
  /// 交待给上层（`void*`），而后端是私有的（`Impl` 里）。这层转发是必要的窄接口。
  [[nodiscard]] auto find_window_by_process(std::uint64_t process_id) -> void*;

  /// 强制解除某个已嵌入窗口（后端层；`NativeHost::detach` 之外的第二道口）。
  ///
  /// 为何需要它：外部窗口的所有者（起子进程的那一方）**先于**界面树被销毁是常态
  ///（它声明得更晚），那时如果直接杀进程，子窗口会被连带销毁，而界面树里还持着
  /// 它的句柄——后续析构走 `dismiss_child_view` 时碰到的是**已失效的 HWND**。
  /// 有了这个口，销毁顺序就可以是“先摘回桌面，再杀进程”。
  void dismiss_child_view(void* child);
  /// 取嵌入物的自检读数（未嵌入时 `attached = false`）。
  ///
  /// 为何必须能读：嵌入内容的像素**不进 framebuffer**，`capture` 拍不到。
  /// 没有这组读数，“嵌入物死掉了”会静默通过所有像素回归。
  [[nodiscard]] auto child_view_probe() const -> shell::ChildViewProbe;

  /// 本应用能否嵌入**可编程浏览器**（WebView2，Windows）。
  ///
  /// 与 `child_view_supported` 是两个不同能力：那个是“把别人的窗口摆进来”，
  /// 这个是自己**拥有**一个可以导航/执行脚本/双向消息的浏览器。
  /// 无头 / 非 Windows / 未装 Runtime 时为 `false`（**如实上报**）。
  [[nodiscard]] auto webview_supported() const -> bool;
  /// 不支持时的**人话原因**（“没装 WebView2 Runtime” / “非 Windows” / “应用未启动”）。
  ///
  /// 为何必须能读：`webview_supported()==false` 只说明“不行”，而“到底缺什么”
  /// 决定了用户该装 Runtime 还是该换平台。让调用方自己猜是这类可选能力最常见的折磨。
  [[nodiscard]] auto webview_unsupported_reason() const -> std::string;

  /// 嵌入浏览器端口（给 `ui::WebView` 用）。
  ///
  /// 返回 `nullptr` = 本应用没有这个能力（组件据此退化为占位块）。
  /// 为何暴露它而不是把十几条能力平铺到 `Application`：与 `HostFocus` 侧同一个理由
  ///（见 `st/ui/core/webview_port.hpp`）——组件只需要一个能力面，不需要知道应用存在。
  [[nodiscard]] auto webview_port() -> ui::WebViewPort*;
  /// 字体栈（只读）：给需要**独立缓存域**的离屏排版用
  /// （见 `st::app::OffscreenTextPort`——后台排版若复用主线程的 `TextRenderer`，
  /// 会把它 32k 条的宽度 LRU 刷爆，主线程随后每段文字都要重新整形）。
  /// 字体数据本身不可变，多个 `TextRenderer` 共享同一个 `FontStack` 是安全的。
  ///
  /// ⚠ **`start()` 之前返回 `nullptr`**：字体是在 `start()` 里装载的（那里才知道
  /// 真实 DPI、也才能拿到后端），构造完但未启动时这里没有东西可给。
  /// 旧签名返回引用，于是“构造后、启动前”取用会**直接解空 `unique_ptr`**。
  /// 实测代价：gbcode 在 `main.cc` 的装配段就取它（早于 `app.start()`），
  /// 启动即 `Assertion 'get() != pointer()' failed` —— 整个应用起不来。
  ///
  /// 用法：需要长期持有的调用方在 **`start()` 之后**取一次并保存（那时恒非空），
  /// 而不是提前缓存一个引用。
  [[nodiscard]] auto font_stack() const -> const st::text::FontStack*;
  /// **预热一段文本的字形位图**（转发到主线程的 `TextRenderer`）。
  ///
  /// 为什么必须有这条转发（不能只给 `font_stack()` 让应用自己建 `TextRenderer`）：
  /// 预热的目的就是让**将来的绘制命中缓存**，而绘制走的是 `Application` 内部的
  /// 那一个 `TextRenderer`。应用另建一个只会写进另一份缓存——跑完看起来成功、
  /// 实际一点没快（本会话实测踩过同型陷阱：用离屏端口预热，主线程命中不到）。
  ///
  /// 用法（主线程、切片调用，每帧给一个预算）：
  /// ```cpp
  /// // 每帧最多花 8ms，把当前页/其它页的文本喂进去；返回 0 表示这一批已热
  /// const std::size_t created = app.warm_text(text, size, app.device_scale(), role, ...);
  /// ```
  ///
  /// `device_scale` 缺省用当前应用的（与绘制一致）；显式传值只在"要预热另一块
  /// 画布"的场合才需要，且**必须与那块画布的 scale 相同**（见 `warm_text` 的注释）。
  ///
  /// **`start()` 之前返回 0**（字体未装载，与 `font_stack()` 同一时序约束）。
  auto warm_text(std::string_view utf8, float size, std::optional<float> device_scale = std::nullopt,
                 text::FontRole role = text::FontRole::Proportional, bool bold = false,
                 std::uint32_t text_color = 0x000000U, int phases_x = 4, int phases_y = 4)
      -> std::size_t;

  /// 预热**单个码点**：`warm_text` 的细分入口，供“按预算切片”的调度器用。
  ///
  /// 为何必须有：`warm_text` 一次处理整段文本（一句可能有几十个码点）× 16 个相位，
  /// 单次调用就能跑几十到几百毫秒——把预算检查放到调用**前面**形同虚设（实测：
  /// gallery 启动后的预热把主线程占满 26 秒，每秒 `glyph_raster_ms` 700~900ms，
  /// `frames` 一直停在 4——用户看到的就是“一开始鼠标悬浮都很慢、全部点过一遍才快”）。
  ///
  /// `phases` 是横向/纵向相位数（1~4）。
  auto warm_codepoint(char32_t codepoint, float size, std::optional<float> device_scale = std::nullopt,
                      text::FontRole role = text::FontRole::Proportional, bool bold = false,
                      std::uint32_t text_color = 0x000000U, int phases_x = 4, int phases_y = 4)
      -> std::size_t;

  [[nodiscard]] auto metrics() const -> control::Metrics override;
  /// 控制通道 `perf` 用：报告 JSON（同 `st::perf::to_json` schema）。
  /// `capacity > 0` 时顺带把剖析器容量扩到该值（“我现在要采 2000 帧”）。
  [[nodiscard]] auto perf_report_json(std::uint32_t capacity) -> std::string override;
  auto perf_set_active(bool active, std::uint32_t capacity) -> bool override;
  void perf_reset_samples() override;
  void set_theme_mode(ui::ThemeMode mode) override;
  /// 按名字切主题（内置主题库：light/dark/nebula/qinhan/…）。
  /// 与 `set_theme_mode` 同一管线（`compose_theme_with` 重合成），
  /// `--st-theme-file` 与运行期 `theme.set` 的覆盖不丢。未知名字返回失败、不切换。
  ///
  /// ⚠ **必须写 `override`**：基类 `Host` 里有同名虚函数（控制通道 `theme`
  /// 的 `name` 分支调它）。不写 `override` 时编译器不会报错——
  /// 它只是一个「恰好同名的新成员」，基类那份默认实现（报 Unsupported）
  /// 仍然被虚派发调用，于是**切主题静默失效**。
  /// 实测：`theme name=cny` 返回成功但 `name` 仍是 `dark`。
  [[nodiscard]] auto set_theme_name(std::string_view name) -> Status override;
  /// 控制通道 `theme.set`：在当前主题上施加稀疏覆盖，成功即重绘。
  [[nodiscard]] auto apply_theme_overrides(const st::Json& overrides) -> Status override;
  /// 控制通道 `theme.tokens`：当前生效主题的完整快照。
  [[nodiscard]] auto theme_snapshot() const -> st::Json override;
  [[nodiscard]] auto capture_to_file(std::string_view path, math::IntRect region)
      -> Result<control::Host::SavedShot> override;
  [[nodiscard]] auto capture_png(math::IntRect region)
      -> Result<control::Host::PngView> override;
  /// 截取像素（RGBA8、物理分辨率）——视觉断言（像素哈希/基线比对）的取数口。
  [[nodiscard]] auto capture_pixels(math::IntRect region)
      -> Result<control::PixelView> override;
  [[nodiscard]] auto log_lines(std::size_t limit) const -> std::vector<std::string> override;
  /// 脚本宿主（`control::Host` 接口）：未启用脚本能力时为 `nullptr`。
  [[nodiscard]] auto script() -> ui::ScriptHost* override;

  // —— ui::WindowControl（自绘窗框的动作出口；实现见 app.cpp，全是对后端的转发）——
  [[nodiscard]] auto window_control_available() const -> bool override;
  [[nodiscard]] auto window_minimize() -> bool override;
  [[nodiscard]] auto window_toggle_maximize() -> bool override;
  [[nodiscard]] auto window_request_close() -> bool override;
  [[nodiscard]] auto window_begin_move() -> bool override;
  [[nodiscard]] auto window_begin_resize(ui::WindowEdge edge) -> bool override;
  [[nodiscard]] auto window_maximized() const -> bool override;
  /// 从最小化/后台恢复到前台（常驻类应用的“点托盘把我叫回来”）。
  [[nodiscard]] auto window_restore() -> bool override;
  /// 把窗口铺开到工作区 92%（外部验证用：见 `control::Host::window_control`）。
  [[nodiscard]] auto window_fit_to_work_area() -> bool override;
  /// 设为/取消钉在最底层。
  [[nodiscard]] auto window_stay_at_bottom(bool enabled) -> bool override;
  /// 铺满整块显示器（外部验证用）。
  [[nodiscard]] auto window_fit_to_monitor() -> bool override;
  /// 系统任务栏显/隐（外部验证用；非 Windows 一律如实 `false`）。
  [[nodiscard]] auto window_set_system_taskbar_visible(bool show) -> bool override;
  /// `control::Host` 的窗口控制端口（返回自身——本类同时实现了这两个接口）。
  [[nodiscard]] auto window_control() -> ui::WindowControl* override;

  /// 运行时改窗口逻辑尺寸（常驻面板的“缩成一角 / 展开主界面”）。
  ///
  /// 为何不用多个窗口：多窗口在无头后端与截图验证里都要额外路径，
  /// 而“同一个窗口换尺寸 + overlay 换内容”就能满足轻提示/主界面两种形态。
  [[nodiscard]] auto set_window_size(int width_logical, int height_logical) -> Status;

  /// 把窗口铺满**它所在那块显示器**（含系统任务栏条带）。
  ///
  /// 与 `set_window_size` 的分工：那个是“我要具体多大”，这个是“我要整块屏、
  /// 不关心数字”——多显示器/DPI 不同时后者才是对的（窗口只能知道自己那块屏）。
  /// 无头/不支持的后端如实报 `Unsupported`（不是错误：没有“显示器”这回事）。
  [[nodiscard]] auto fill_monitor() -> Status;
  /// 设为/取消**钉在窗口层最底部**（见 `AppOptions::stay_at_bottom`）。
  [[nodiscard]] auto set_stay_at_bottom(bool enabled) -> Status;
  /// 显示/隐藏**系统任务栏**（Windows）。退出前请显式还原——见 `AppOptions::system_taskbar_visible`。
  [[nodiscard]] auto set_system_taskbar_visible(bool show) -> Status;
  /// 当前是否处于“桌面壳形态”（铺满显示器 + 置底）：切回普通窗口时要恢复的基准。
  [[nodiscard]] auto desktop_shell_mode() const noexcept -> bool;
  /// 切换桌面壳形态：`true` = 铺满显示器 + 置底 + 隐藏系统任务栏；
  /// `false` = 回到普通窗口（按 `AppOptions::width/height` 与工作区 92%）。
  ///
  /// ## 为什么要有这个开关
  ///
  /// 桌面壳是一个**霸占整个屏幕**的窗口：调试/截图/与其它应用并排时需要把它降回
  /// 一个普通窗口。而这三件事（尺寸/置底/任务栏）必须**一起**切，分两次切会出现
  /// “已经变小了但还压在底下”的中间态（用户看到窗口出来一下又消失）。
  [[nodiscard]] auto set_desktop_shell_mode(bool enabled) -> Status;
  /// 任务栏/桌面壳相关能力是否齐备（给 UI 据此禁用切换按钮，而不是画个点不动的装饰）。
  ///
  /// 无头后端为 `false`（如实：没有显示器/Z 序/系统任务栏）。
  [[nodiscard]] auto desktop_shell_supported() const -> bool;

  /// 单帧推进（自检与外部驱动用）：布局 → 绘制 → present。
  void render_frame();
  /// 查询控制通道端口（0=未启动）。
  [[nodiscard]] auto control_port() const noexcept -> std::uint16_t;
  /// 最后一帧的绘制分解（**仅当 `ST_PAINT_PROFILE=1` 时非空**）：
  /// 按原语（填充/路径/描边/阴影/文字/裁剪…）给出调用次数、覆盖像素与累计耗时，
  /// 以及**每类原语最贵的调用点**（`PaintOpStat::sites`）。
  /// 存在的理由：“一帧 30ms”本身不指向任何行动——是阴影、文字还是渐变，只能靠分解看。
  [[nodiscard]] auto paint_profile() const -> const raster::PaintProfiler*;

  // —— 性能剖析（帧级）——
  /// 取一份诊断报告（含 `findings`/`caveats`/证据层）。无剖析器时返回 `nullopt`。
  ///
  /// 报告直接回答“该改哪里”：阶段主导项、元素热点、抖动帧、空转帧。
  /// 调用前不必停剖析（报告只快照当前样本）；要“从现在开始重采”先调 `perf_reset()`。
  [[nodiscard]] auto perf_report() const -> std::optional<perf::Report>;
  /// 逐帧序列 CSV（抖动分析用）。无剖析器时为空串。
  [[nodiscard]] auto perf_frames_csv() const -> std::string;
  /// 清空样本（保留剖析器）。
  void perf_reset();
  /// 是否在剖析。
  [[nodiscard]] auto perf_active() const noexcept -> bool;
  /// 按需开关剖析（控制通道 `perf start/stop` 走这条）。
  ///
  /// `capacity` 是逐帧环缓冲容量；重复开启保持原有剖析器（不丢已有样本）。
  void perf_start(std::uint32_t capacity = 600);
  void perf_stop();
  /// 受控提前启动（`run` 内部会调用；自检可先启动再注入事件）。
  auto start() -> Status;
  [[nodiscard]] auto started() const noexcept -> bool { return started_; }
  /// 主循环单步（自检用）。
  void tick();
  /// 应用级异步任务系统（`st/core/async.hpp`）：
  ///
  /// - `tasks().run_async(fn)`：独立线程（长任务/IO；返回 future + 可取消句柄）
  /// - `tasks().submit(fn)`：共享线程池（短任务/`parallel_for`）
  /// - `tasks().post_ui(fn)`：任意线程回主线程（下一帧 `tick()` 内有序执行）
  ///
  /// 生命周期随 `Application`：析构时停池、join 全部线程、清空 UI 队列。
  /// 这是「主线程只渲染」契约的一等支撑（CONVENTIONS §11）。
  [[nodiscard]] auto tasks() -> app::Tasks&;
  /// 是否收到退出请求（控制通道 `app.quit` / 自检终止条件）。
  [[nodiscard]] auto quit_requested() const noexcept -> bool;

  // ── 系统托盘（常驻形态）──
  //
  // 语义：托盘图标在 `start()` 时按 `AppOptions::tray_enabled` 创建；
  // 点击事件由应用在主循环里主动取（不引入事件类型：托盘点击只是一句“把我叫回来”）。

  /// 托盘是否真启用（后端不支持时为 false——如实反映，不假装）。
  [[nodiscard]] auto tray_ready() const noexcept -> bool;

  /// 取走自上次调用以来的托盘点击次数（取后归零）。
  ///
  /// 典型用法（主循环里一行）：
  /// ```cpp
  /// if (app.take_tray_clicks() > 0) app.window_restore();
  /// ```
  [[nodiscard]] auto take_tray_clicks() noexcept -> std::uint32_t;

  // ── 全局热键（2026-12-01 补齐）──
  //
  // 典型用法（主循环里一行）：
  // ```cpp
  // for (int id : app.take_triggered_hotkeys()) { if (id == kPasteHotkey) start_chunk_paste(); }
  // ```

  /// 本后端是否支持全局热键（无头/未实现平台为 false——界面据此决定开关要不要置灰）。
  [[nodiscard]] auto global_hotkey_available() const noexcept -> bool;

  /// 已注册的全局热键 id（控制通道/自检用）。
  [[nodiscard]] auto registered_global_hotkeys() const -> std::vector<int>;
  /// 本后端是否支持向**其它窗口**注入按键（分段粘贴靠它）。
  [[nodiscard]] auto keystroke_injection_supported() const noexcept -> bool;
  /// 向**前台窗口**模拟一次带修饰键的按键（如 Ctrl+V）。
  [[nodiscard]] auto simulate_keystroke(std::string_view key, shell::HotkeyModifiers mods)
      -> Status;

  /// 把当前按着的修饰键全部释放（左右变体都算）。
  ///
  /// 为何需要：用户按 `Ctrl+Shift+V` 触发热键时手指还在键上，此时注入 `Ctrl+V`
  /// 会被目标应用收成 `Ctrl+Shift+V`（多数应用无绑定）——那几段就静默丢失。
  /// 而 `simulate_keystroke` 发的通用 `VK_SHIFT` KEYUP 盖不住用户按住的 `VK_LSHIFT`
  /// （系统按键状态表按左右变体分别记账）。
  /// 详见 `shell::Backend::release_modifiers`。
  [[nodiscard]] auto release_modifiers() -> Status;

  // ── 前台窗口交接（2026-12-15）──
  //
  // 用途：“把历史条目粘回我刚才在用的窗口”——必须先记住目标、
  // 再最小化自己、再把前台交回目标、最后才发键。
  // 否则 `SendInput` 会送给“系统随便给的下一窗”。
  [[nodiscard]] auto remember_foreground_window() -> Status;
  [[nodiscard]] auto focus_remembered_window() -> Status;

  // ── 剪贴板历史（2026-12-09）──
  //
  // 与 `simulate_keystroke` / `release_modifiers` 同一姿态：应用层不暴露
  // `Shell*`（后端类型属于实现细节，且无头/真窗口要能互换），而是把
  // 剪贴板历史需要的那几个能力逐个转发。
  //
  // 为何不直接 `shell()`：一旦返回引用，调用方就会开始向后端类型里写东西，
  // 而后端的接口面本来就是为了“上层不依赖平台”而存在的。
  [[nodiscard]] auto clipboard_listener_supported() const noexcept -> bool;
  [[nodiscard]] auto start_clipboard_listener() -> Status;
  void stop_clipboard_listener();
  [[nodiscard]] auto take_clipboard_changes() -> std::uint32_t;
  [[nodiscard]] auto clipboard_files() -> Result<std::vector<std::string>>;
  [[nodiscard]] auto set_clipboard_files(std::span<const std::string> paths) -> Status;
  [[nodiscard]] auto clipboard_rich_text() -> Result<shell::Backend::RichText>;
  [[nodiscard]] auto set_clipboard_rich_text(std::string_view kind,
                                             std::string_view content) -> Status;
  [[nodiscard]] auto clipboard_capabilities() const noexcept -> std::uint32_t;

  /// 注册一个全局热键。`key` 支持单字母/数字与 `F1`..`F24`。
  ///
  /// **必须带修饰键**（无修饰的全键位会被系统拒，见后端实现里的说明）。
  /// 失败如上报错（被其它程序占用是最常见的一种）。
  [[nodiscard]] auto register_global_hotkey(int id, std::string_view key,
                                            shell::HotkeyModifiers mods) -> Status;
  /// 注销（未注册时为空操作）。
  void unregister_global_hotkey(int id);
  /// 取走自上次调用以来**被按下**的热键 id 列表（取后归零）。
  [[nodiscard]] auto take_triggered_hotkeys() -> std::vector<int>;

  /// 更新托盘提示文字（空串 = 用窗口标题）。
  ///
  /// 为何单独开这个：常驻应用常把“待处理几件”写在提示里，
  /// 而那是一个会变的数字——不必为改一个字符串重建图标。
  [[nodiscard]] auto set_tray_tooltip(std::string_view tooltip) -> Status;

  /// 主循环节拍（自定义主循环在每轮末尾调用；`run_loop` 用同一实现）：
  ///
  /// - **有活干**（待重绘/动画/布局脏）→ 睡到帧预算余量（60fps 节拍）；
  /// - **空闲** → 等**控制通道可读**，超时夹到最近的定时唤醒点（光标闪烁/Toast
  ///   倒计时等低频周期事件登记的到帧时刻，见 `Element::request_wake_at`）；
  ///   无唤醒点时维持 4ms 上限（输入响应保障）。没有可等句柄时回退盲睡。
  ///   盲睡会把命令落地时刻量化到节拍边界（实测延迟 = 帧节拍 − 距上次命令的间隔：
  ///   间隔 0ms → 15.7ms、8ms → 8.5ms、16ms → 3.8ms）——连续操作几乎总是白等一拍。
  ///
  /// `tick_start_ms`：本轮 `tick()` 开始前的时刻（`st::time::now_ms()`）。
  /// 非 const（2026-10-29）：空闲分支要把帧时间轴刷新到当前墙钟（`set_time`）。
  void pace_loop(std::int64_t tick_start_ms);

  /// 控制通道有新帧到达：若正处于空闲等待，立即结束它（下一轮 `tick()` 就处理）。
  /// 由 `Server` 在读到数据时回调；非空闲时是空操作。
  void wake_control();

 private:
  /// 主循环（`run()` 的公共部分）。
  auto run_loop() -> Result<int>;
  /// 启动动画泵：把**启动卡**逐帧画进画布并推到窗口，直到接近首帧时刻。
  ///
  /// 为何是一个"跑到时间到就返回"的循环，而不是把首帧拆成多帧：
  /// 首帧的 389ms 是一整块**不可分割**的工作（字体首次光栅化 + 图元缓存建表），
  /// 把它拆开要动 `paint` 的原子性，那是另一个量级的风险（见 `docs/STARTUP_UX_STUDY_20261108.md` §2.4）。
  /// 所以动画只覆盖"首帧**之前**"那段——而那正好就是用户盯着一块静态底色的 395ms。
  ///
  /// 返回前会把窗口底色恢复成"卡"的状态，调用方紧接着就调 `render_frame()`。
  /// 启动卡：**只画一帧静态画面**（见 `paint_splash_once` 的说明）。
  /// 不增加启动耗时（实测 < 3ms），且能在先于 `show_early` 时就能上屏。
  void paint_splash_once();
  /// 启动动画泵（仅在显式 `ST_SPLASH_MS` 时跑，用于演示/录屏）。
  void run_splash_animation(shell::BackdropSupport backdrop);
  /// 装载 `--st-theme-file` / `ST_THEME_FILE` 指定的自定义主题（构造函数末尾调用）。
  void apply_theme_file();
  /// 重新构造生效主题（内置基准 + 文件覆盖 + 运行期覆盖）。
  [[nodiscard]] auto compose_theme(ui::ThemeMode mode) const -> Result<ui::Theme>;
  /// `compose_theme` 的显式变体（用指定的运行期覆盖；供"先校验后落地"用）。
  [[nodiscard]] auto compose_theme_with(ui::ThemeMode mode, const st::Json& runtime) const
      -> Result<ui::Theme>;

  struct Impl;
  std::unique_ptr<Impl> impl_;
  std::string name_{};
  std::string version_{};
  AppOptions options_{};
  ui::UiRoot root_{};
  /// 生效主题（= 内置基准 + 下面两层覆盖的合成结果）。
  ///
  /// 为什么**留住一份**而不是每次 `Theme::by_mode`：自定义主题是稀疏覆盖的产物，
  /// 切主题模式时若直接重建，用户改过的 token 会静默丢失（"切一下主题，我的配色又没了"）。
  ui::Theme custom_theme_{};
  bool started_{false};
  /// 单实例守门（`options_.single_instance` 时持有；空 = 未参与单实例）。
  ///
  /// 它的行命就是锁的生命周期：析构即释放（进程退出时内核也会回收，
  /// 但正常退出走析构才能让“立刻再启动”不撞上残余）。
  platform::SingleInstance instance_{};
};

}  // namespace st::app
