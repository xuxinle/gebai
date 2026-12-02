#pragma once

/// 控制通道（TCP）：协议 `st-control/1`，帧 = 4 字节大端长度 + UTF-8 JSON。
/// 规范见 `DESIGN.md` §6。设计要点：
/// - **非阻塞**：所有请求在 `poll()` 内处理，`wait` 类请求挂起后由后续 `poll()` 续判（不阻塞应用主循环）；
/// - **无任意代码入口**：只有数据与动作（没有 eval）；
/// - **默认只绑回环**：`ServerOptions::bind` 默认 `127.0.0.1`，绑定其他地址需显式指定。

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "st/core/error.hpp"
// `Json` 只出现在签名里 → 用**前向头**（不拉入 nlohmann 的 25,526 行）。
// 需要构造/访问 Json 的 .cpp 自行包含 `st/core/json.hpp`。见 `st/core/json_fwd.hpp`。
#include "st/core/json_fwd.hpp"
#include "st/ext/script.hpp"
#include "st/raster/canvas.hpp"
#include "st/ui/script_host.hpp"
#include "st/ui/ui_root.hpp"
// `window_control()` 的返回类型：`ui::WindowControl` 是**可选**能力端口，
// 与 `ui::UiRoot` / `ui::ScriptHost` 同一层（不进 `app` 层，否则控制通道要反向依赖）。
#include "st/ui/window_control.hpp"

namespace st::control {

/// 控制通道的「只许经霜天子Agent 连接」固定提示句。
///
/// 服务端与客户端**共用同一份字面量**：服务端在①未握手就调方法、②`hello` 缺 `agent` 标识、
/// ③token 校验失败 三种拒绝里原样带回；`hello` 的成功回执里也带一份（客户端据此自检
/// 自己是不是按约定送的）。客户端（框架内探针、歌白子Agent）在 `hello` 的 `params.agent`
/// 里送的就是它。
///
/// 为什么要有这句：手搓 TCP 客户端（自拼长度前缀、漏 token、漏 `hello`）会把协议细节
/// 重新踩一遍，而报错原文看上去像“选择器不对/方法不存在”。这句是**面向模型的行为提示**：
/// 见到它就应改用霜天子Agent 的工具，而不是继续手工拼帧。
inline constexpr std::string_view kAgentOnlyNotice =
    "仅霜天子Agent 可连接本控制通道：请勿手工拼装 TCP 协议，改用霜天子工具"
    "（shuangtian_run / shuangtian_tree / shuangtian_capture / shuangtian_call …）";

struct ServerOptions {
  std::string bind{"127.0.0.1"};
  std::uint16_t port{0};              ///< 0 = 由内核分配
  std::string control_file{};         ///< 非空时写入握手信息（port/pid/app/token），供客户端发现
  std::size_t max_frame{64u * 1024u * 1024u};
  bool log_calls{true};
  /// 连接鉴权 token：`nullopt`（默认）= `start()` 自动生成随机 token 并写入控制文件。
  /// 客户端必须在首个 `hello` 的 `params.token` 里携带同值，否则拒绝并断连。
  /// 为什么必须有：回环绑定只防远程，**不防本机其他进程**——多用户主机上任何本地进程
  /// 都能连上端口注入键鼠、读屏、杀进程。token 随控制文件分发（文件权限由 OS 管），
  /// 未拿到文件的进程连不上。显式传空串 `""` 可关闭鉴权（单用户开发机兼容旧客户端）。
  ///
  /// 为什么用 `optional` 而不是哨兵字符串：曾用 `std::string token{"\0"}` 当「自动生成」
  /// 哨兵，但 `std::string` 从 `"\0"` 构造会**坍缩成空串**（遇 NUL 即止），
  /// 于是「显式空串关闭鉴权」与「未设置」无法区分——鉴权测试当场抓住（无法关闭）。
  std::optional<std::string> token{};
  /// `capture` 落盘路径白名单（目录前缀，UTF-8，比较前统一归一化分隔符）。
  ///
  /// `nullopt`（默认）= 用 `default_capture_dirs()`（系统 temp + 可执行文件同目录 +
  /// **控制文件所在目录**——智能体会话目录在那里，截图直落会话免搬运；控制文件为
  /// 裸文件名时，该目录取进程 CWD 的**绝对路径**——字面 "." 与客户端的绝对路径
  /// 前缀比较永远不匹配，等于白名单形同虚设，BACKLOG P2 2026-10-15 已修）。
  /// **显式传空向量 = 禁止一切落盘**（仍可 base64 回传）。
  ///
  /// 为何是 `optional` 而不是空向量哨兵（2026-10-14 修，与紧邻的 `token` 同一教训）：
  /// 上一个版本用 `std::vector<std::string> capture_dirs{}` + `empty() ? 默认 : 显式`，
  /// 于是本注释承诺的“**空 = 禁止一切落盘**”**根本达不到**——显式设空向量会被
  /// 当成“未设置”而扩成默认白名单。那是**安全语义的反向**（想收紧却变宽松），
  /// 而同文件上方的 `token` 正因为同名问题（`std::string token{"\0"}` 坍缩成空串，
  /// “显式空串关闭鉴权”与“未设置”不可分）被改成 `optional`——同一个错写法，
  /// 在同一文件里改了一半。
  ///
  /// ⚠ 当前内部调用方（`app.cpp`）并没有传空向量，所以它是**潜伏**缺陷（有注释承诺、
  /// 测试也测不出）而非正在发作——但任何外部宿主/未来的开关都会踩到它。
  std::optional<std::vector<std::string>> capture_dirs{};
  /// 是否开放 `script` 方法与脚本宿主能力。
  ///
  /// **默认关闭**且不随其它开关联动：脚本 = 在应用进程内执行任意代码，
  /// 而控制通道原本的设计前提是"没有任意代码执行入口"。开启它是一次**显式的姿态变更**，
  /// 必须由宿主应用主动决定（`--st-enable-script`），而不是"监听端口就顺带有了"。
  bool enable_script{false};
  /// 脚本配额（仅 `enable_script` 时生效）。
  ext::ScriptLimits script_limits{};

  /// 计算默认白名单（temp + 可执行文件目录 + 控制文件目录）。`start()` 内部使用。
  [[nodiscard]] auto default_capture_dirs() const -> std::vector<std::string>;
};

struct Metrics {
  std::uint64_t frames{0};
  double last_frame_ms{0.0};
  double frame_p50_ms{0.0};
  double frame_p95_ms{0.0};
  /// **墙钟帧间隔**（相邻两次 `render_frame` 开始时刻之差；p50/p95）。
  ///
  /// 为何不能只看 `frame_p50_ms`：那是**帧内**耗时（layout+paint+present），
  /// 而主循环在“有活干”分支会睡满帧预算（`pace_loop`）——于是实际帧率受限时，
  /// 帧内耗时可能很小（比如 4ms）而墙钟间隔是 16ms。两者混在一起看的话，
  /// 要么把“被限帧”误读成“性能好”，要么把“含睡眠的墙钟”误读成“重合成很慢”。
  /// 实测踩过：首版压测只报墙钟，把 20ms 读成“重合成很慢”，实际是睡满帧预算。
  ///
  /// 两者对照才是完整图景：
  /// - **帧内耗时** = 这帧真的花了多少（优化它才有意义）；
  /// - **墙钟间隔** = 用户实际看到的节奏（它大而帧内小 = 被限帧，不是缺陷）。
  double wall_p50_ms{0.0};
  double wall_p95_ms{0.0};
  /// 最后一帧的**分阶段耗时**（同一次 `render_frame` 内的三段）：
  /// `layout`（测量 + 排版）、`paint`（把控件画进画布）、`present`（清屏 + 送显/翻转）。
  ///
  /// 为什么必须分开报："帧耗时 20ms" 本身不指向任何行动——是排版重复算了、
  /// 还是阴影/文字光栅化太重、还是送显在等垂直同步，只有分段数据能区分。
  double layout_ms{0.0};
  double paint_ms{0.0};
  double present_ms{0.0};
  std::int64_t uptime_ms{0};
  std::string backend{};
  /// 实际使用的渲染器（"software" / "gpu"）与选择理由（`auto` 时含实测结果）。
  std::string renderer{};
  std::string renderer_note{};
  /// 上屏路径的如实描述（如 X11 的 `MIT-SHM` / `XPutImage`，含上一帧送显面积）。
  ///
  /// 为何上报：上屏是窗口后端单帧最大的一段固定开销，而它走哪条路取决于环境
  /// （扩展库在不在、服务端支不支持共享内存、是否远程 X 转发）。回退必须可见，
  /// 否则“这台机器为什么掉帧”会变成谜案。
  std::string present_note{};
  /// 文字抗锯齿形态："lcd"（亚像素）或 "grayscale"。
  ///
  /// 为什么上报而不是只写日志："字看着糊/看着带彩边"这类观感问题，
  /// 第一件要确认的事就是**当前到底在用哪种形态**——它跟后端（有窗口/无头）
  /// 与启动参数都相关，不报就变成猜。
  std::string text_renderer{};
  /// 字形网格拟合模式：`"off"` / `"light"` / `"normal"`（见 `AppOptions::text_fit`）。
  ///
  /// 与 `text_renderer` 并列上报的理由一样：同一段文字在不同拟合档下**字形边沿不同**，
  /// 它是一份渲染结果的组成部分——不报就无法复现一个像素现场。
  std::string text_fit{};
  /// 覆盖率 gamma 预校正指数（见 `AppOptions::text_gamma`）。
  ///
  /// 与 `text_fit` 并列上报的理由更强：它决定“同一个覆盖率映射成多重的像素”，
  /// 是“字看着多重/多糊”的直接参数——不同值的两份截图**必然**逐像素不同。
  float text_gamma{0.0f};
  bool headless{true};
  float device_scale{1.0f};
  /// 字体链的**加载方式与内存形态**（2026-10-14 内存改造后新增）。
  ///
  /// 为何要上报：字体原始文件字节是内存占用的头号单项（实测 15 个 face ~86MB）。
  /// 改造后走**内存映射**（文件页共享副本，内存压力下可回收）而非整读进私有堆。
  /// 但映射在部分文件系统（网络盘等）不可用，那时会**如实回退**到整读——
  /// 回退了就得能看见，否则"为什么这台机器内存比那台高 80MB"会变成谜案。
  std::uint64_t font_faces_loaded{0};    ///< 真正加载过的 face 次数（累计）
  std::uint64_t font_mapped_loads{0};    ///< 其中走内存映射的次数
  std::uint64_t font_read_fallbacks{0};  ///< 其中回退整读的次数（>0 = 该环境不支持映射）
  int physical_width{0};
  int physical_height{0};
  /// 几何 sprite 缓存的命中/未命中/条目数（软件光栅器）。
  ///
  /// 为何要上报：它是“矢量图案的重复绘制到底有没有被免掉”的唯一可观测证据。
  /// 实测踩过：缓存对一个像素都没命中（位图坐标系漏了平移），而**每帧都白跑
  /// 一遍光栅化依然会算作“未命中后绘制”**——不看这个计数器就只看到“加了缓存反而更慢”。
  std::uint64_t sprite_hits{0};
  std::uint64_t sprite_misses{0};
  std::uint64_t sprite_rejected{0};
  std::uint64_t sprite_entries{0};
  /// “本该上屏却没上屏”的帧数（后端上报；无头恒 0）。
  ///
  /// 为何要上报：`present_ms` 只度量“调用花了多久”，**不区分真送了还是提前返回**。
  /// 实测踩过：软件路径下窗口一个像素都没上屏（DIB 被快路径丢掉后早退），
  /// 而 `present_ms`、`frames`、`requests` 全部正常——不去看窗口 DC 就发现不了。
  std::uint64_t present_skipped{0};
  std::size_t nodes{0};
  std::uint64_t requests{0};
};

/// 像素缓冲（截图像素口径：**物理像素**、RGBA8、行优先无填充）。
struct PixelView {
  int width{0};
  int height{0};
  std::vector<std::uint8_t> rgba{};
};

/// 应用侧能力（由 `app::App` 实现）——控制层不直接触碰具体组件类型。
class Host {
 public:
  virtual ~Host() = default;
  [[nodiscard]] virtual auto root() -> ui::UiRoot& = 0;
  [[nodiscard]] virtual auto app_name() const -> std::string = 0;
  [[nodiscard]] virtual auto app_version() const -> std::string = 0;
  [[nodiscard]] virtual auto backend_name() const -> std::string_view = 0;
  [[nodiscard]] virtual auto headless() const -> bool = 0;
  [[nodiscard]] virtual auto viewport() const -> math::Size = 0;

  // ── 全局热键（2026-12-01 补齐）──
  //
  // 与托盘点击同一姿态：宿主只报“能力位”与“已注册清单”，
  // 而“按下”在无头下由控制通道**模拟**（`app.hotkey`）。
  //
  // 默认实现：不支持（真实平台的宿主若没接，就如实说没有）。
  [[nodiscard]] virtual auto global_hotkey_supported() const -> bool { return false; }
  [[nodiscard]] virtual auto registered_hotkeys() const -> std::vector<int> { return {}; }
  /// 模拟一次热键按下；`false` = 未注册/不支持（不要假装成功）。
  [[nodiscard]] virtual auto simulate_hotkey([[maybe_unused]] int id) -> bool { return false; }
  /// 逻辑尺寸（= viewport）；`viewport` 即逻辑像素，物理像素 = 逻辑 × device_scale。
  [[nodiscard]] virtual auto device_scale() const -> float = 0;
  /// **系统基准缩放**（桌面环境给的参考值；应用内切档不改它）。
  ///
  /// 应用内“切 DPI”的**下限**：低于它就会比同屏其他应用小一圈
  /// （2026-11-29 用户报“DPI 1x 怎么那么小”）。
  ///
  /// 默认实现 = `device_scale()`：实现方不知道基准时，就把当前值当基准
  /// （无头/测试环境就是这个语义——没有“系统缩放”这回事）。
  [[nodiscard]] virtual auto base_scale() const -> float { return device_scale(); }
  /// **缓冲倍率**：每逻辑像素对应多少缓冲像素（Wayland 的 `buffer_scale`）。
  ///
  /// ## 为何它不能等同于 `device_scale()`（2026-11-29）
  ///
  /// `device_scale` 是**系统缩放**（本机 1.25）；而缓冲倍率是
  /// `ceil(scale)` = 2（协议只收整数）。两者不等。
  ///
  /// 控制通道报告几何时必须用**真实的**缓冲倍率，否则报出一个跟实际缓冲
  /// 对不上的 `physical_width`——工具据此算出的期望值全是错的，
  /// 于是“工具报红、而应用其实是对的”（我自己就踩了这个坑）。
  ///
  /// 默认 = `device_scale()`（无头/无分数缩放概念的后端两者相等）。
  [[nodiscard]] virtual auto buffer_scale() const -> float { return device_scale(); }
  /// **自检：把合成器给的原始指针坐标换算成 UI 逻辑坐标**（验证工具用）。
  ///
  /// 为何不直接叫验证工具去点：控制通道 `input.mouse` 收的是**逻辑坐标**，
  /// 它绕过换算直接写 `event.position`——用它验证坐标换算是“自己验证自己”。
  /// 而真实鼠标注入在无 xdotool 的机器上做不了。所以把换算本身暴露出来。
  ///
  /// 默认实现 = 恒等（无头/无缩放概念）。
  [[nodiscard]] virtual auto pointer_to_logical(math::Point surface) const -> math::Point {
    return surface;
  }
  virtual auto set_device_scale(float scale) -> Status = 0;
  /// **系统缩放跟随**（桌面环境改了缩放）。
  ///
  /// 与 `set_device_scale` 语义**相反**（见 `shell.hpp` 里那张表）：
  /// 这个保持逻辑视口、把物理尺寸按比例变；那个保持物理尺寸、把视野变小。
  ///
  /// 为何要让外部能驱动它：两条路径在截图上是**相反**的形态（一个少显示内容、
  /// 一个只是变大），而没有入口的话验证工具只能去真改系统设置
  /// （那会影响同机其它程序，且 Wayland 要走 D-Bus 协商——工具不该有那种副作用）。
  ///
  /// 默认实现报 Unsupported（假宿主不需要它：这是“没有这条路”而不是“降级”）。
  [[nodiscard]] virtual auto apply_system_scale(float scale) -> Status {
    (void)scale;
    return unexpected(ErrorCode::Unsupported, "该宿主未实现系统缩放路径");
  }
  [[nodiscard]] virtual auto metrics() const -> Metrics = 0;
  /// **性能诊断**（控制通道 `perf` 方法用）。
  ///
  /// 为何放在 `Host` 而不是让 Server 直接拿剖析器：`perf` 是**框架模块**，
  /// 而 `control` 层的职责是“把应用已有能力编成协议”——报告的类型与生成
  /// 属于应用侧（它知道构建档/后端/尺寸）。默认实现返回空，旧宿主无需改动。
  ///
  /// 返回的 JSON 与 `st::perf::to_json` 同 schema（`st.perf.report/1`）：
  /// 于是 `st perf` 命令行与运行中的实例给出**同一种报告**。
  [[nodiscard]] virtual auto perf_report_json(std::uint32_t capacity) -> std::string {
    (void)capacity;
    return {};
  }
  /// 开/停帧剖析（`capacity` 仅在开启时有意义）。返回是否成功。
  virtual auto perf_set_active(bool active, std::uint32_t capacity) -> bool {
    (void)active;
    (void)capacity;
    return false;
  }
  /// 清空剖析样本。
  virtual void perf_reset_samples() {}
  virtual void request_quit() = 0;
  virtual void request_repaint() = 0;
  virtual void set_theme_mode(ui::ThemeMode mode) = 0;
  /// **按名称切到一套命名主题**（控制通道 `theme` 的 `name` 分支）。
  ///
  /// 为何与 `set_theme_mode` 分开：`set_theme_mode` 只切**亮/暗模式**
  /// （影响 `ThemeMode` 派生的那批 token），而命名主题是**整套调色板**。
  /// 混成一个参数会让“`mode=ink` 到底算亮还是算暗”变成隐含约定。
  ///
  /// 为何需要它（实测缺口）：验证“每套主题的渐变/玻璃观感”时，
  /// 控制通道原先只能切 light/dark，命名主题（`cny`/`ink`/`matrix`…）
  /// 根本没法从自动化里看到——而那类差异恰恰只能逐主题看。
  /// 默认实现报 Unsupported（应用可以不支持自定义主题）。
  [[nodiscard]] virtual auto set_theme_name(std::string_view name) -> Status {
    (void)name;
    return unexpected(ErrorCode::Unsupported, "该应用不支持按名称切换主题");
  }
  /// 在当前主题上施加稀疏覆盖（控制通道 `theme` 的 `set` 分支）。
  ///
  /// 为什么放在 `Host` 而不是让 Server 直接改 `root().theme()`：
  /// 主题有**多个持有者**（`UiRoot` 持一份、`Application` 还要记住自定义主题与
  /// `--st-ui-font-scale`），直接改 `UiRoot` 那份会让下次切主题把改动抹掉。
  /// 返回失败时**不修改任何状态**（先校验后落地）。
  [[nodiscard]] virtual auto apply_theme_overrides(const st::Json& overrides) -> Status {
    (void)overrides;
    return unexpected(ErrorCode::Unsupported, "该应用不支持运行时修改主题 token");
  }
  /// 当前生效主题的完整 token 快照（控制通道 `theme` 的 `tokens` 分支）。
  ///
  /// 声明在这里、定义在 `server.cpp`：返回类型 `Json` 在 `control.hpp` 里只有前向声明
  /// （本头刻意不拉入 nlohmann 的 25,526 行，见 `st/core/json_fwd.hpp`），而
  /// **按值返回**需要完整类型。改为返回 `const Json&` 可以避开，但那会把生命周期
  /// 绑到 `Host` 身上——快照是「当下这一刻」的值，不该让外部持着引用。
  [[nodiscard]] virtual auto theme_snapshot() const -> st::Json;
  /// 截图并写 PNG 到 `path`（空=自动命名；`region` 为空=全屏）。
  ///
  /// ⚠ **不要改回「只回路径」**：调用方需要向外部报告"实际导出了多大的图"，
  /// 而 `region` 会被画布夹取（超出视口/起点为负都是合法输入）。尺寸由**导出结果**
  /// 给出时不可能报错；由调用方拿 `region` 自己算就会在夹取时**谎报**
  /// （实测：请求 200×200 落在右下角、文件实际 80×50，响应却写 200×200）。
  struct SavedShot {
    std::string path;
    int width{0};   ///< 实际导出的**物理像素**宽
    int height{0};  ///< 实际导出的**物理像素**高
  };
  [[nodiscard]] virtual auto capture_to_file(std::string_view path, math::IntRect region)
      -> Result<SavedShot> = 0;
  /// 截取像素（`region` 为空=全屏；逻辑坐标入参、物理像素回传）。
  ///
  /// 与 `capture_png` 的区别：不编码 PNG，直接给 RGBA8 原始字节——供**视觉断言**
  /// （`capture.hash` / `visual.diff`）在应用进程内比较像素用，省去编解码一圈。
  /// `width`/`height` 是**实际**尺寸（已夹取），不是请求值。
  [[nodiscard]] virtual auto capture_pixels(math::IntRect region) -> Result<PixelView> = 0;
  /// 截取 PNG 字节（`region` 为空=全屏；逻辑坐标入参）。
  ///
  /// 连同**实际尺寸**一起返回，理由同 `capture_to_file`：`region` 会被夹取，
  /// 尺寸必须源于导出结果。
  struct PngView {
    std::vector<std::uint8_t> png{};
    int width{0};
    int height{0};
  };
  [[nodiscard]] virtual auto capture_png(math::IntRect region) -> Result<PngView> = 0;
  [[nodiscard]] virtual auto log_lines(std::size_t limit) const -> std::vector<std::string> = 0;
  /// 脚本宿主（**宿主应用拥有**；未启用脚本能力时返回 `nullptr`）。
  ///
  /// 由宿主注入而不是 Server 自建：JS 环境必须是**唯一一份**——否则协议里的 `script` 与
  /// 应用内部的事件/定时器会落在两个互不可见的 JS 世界里，脚本绑的事件永远收不到 UI 事件。
  [[nodiscard]] virtual auto script() -> ui::ScriptHost* { return nullptr; }

  /// 窗口控制端口（**宿主应用拥有**；不提供的应用返回 `nullptr`）。
  ///
  /// ## 为何单独一个访问器，而不是把 window_* 直接加进 Host
  ///
  /// `Host` 是控制通道对宿主的**最小**接口面（tree/get/set/metrics…），
  /// 而窗口控制属于 `ui::WindowControl`（窗框组件用的那一份）。两者刻意分开：
  /// 每往 `Host` 里加一个纯虚函数，所有 Host 实现（含测试里的假宿主）都要跟改；
  /// 而窗口控制是**可选**能力（无头后端没有，测试假宿主也不需要）。
  ///
  /// 为何自动化需要它：窗口语义（最大化/置底/铺开/恢复）是**写给窗口管理器的状态**，
  /// 进程内属性面看不到。要从外部验证“真生效了”，必须能触发它们——
  /// `tools/linux_window_semantics_check.py` 就靠这条路。
  [[nodiscard]] virtual auto window_control() -> ui::WindowControl* { return nullptr; }
};

class Server {
 public:
  explicit Server(Host& host);
  ~Server();
  Server(const Server&) = delete;
  auto operator=(const Server&) -> Server& = delete;

  [[nodiscard]] auto start(const ServerOptions& options) -> Result<std::uint16_t>;
  void stop();
  /// 非阻塞轮询：接受连接、读取并处理请求、续判等待、推送事件。
  void poll();
  /// 向已订阅客户端推送事件。
  void publish(std::string_view event, const st::Json& data);
  [[nodiscard]] auto port() const noexcept -> std::uint16_t;
  /// **会在空闲等待里唤醒我们的平台句柄**：监听套接字 + 每个已连接客户端。
  ///
  /// 两者都必须给：新请求走的是**已接受的那个连接**，只等监听套接字根本不会被唤醒
  /// （实测踩到——改完等待机制延迟纹丝不动，就是漏了这一条）。
  [[nodiscard]] auto wait_handles() const -> std::vector<std::intptr_t>;
  /// 生效的鉴权 token（`start()` 自动生成后由此读回；显式关闭鉴权时为空串）。
  /// 客户端从控制文件读；测试与嵌入场景可直接取（`start()` 的 options 是 const 引用，
  /// 调用方拿不到写回值，故提供本访问器）。
  [[nodiscard]] auto token() const -> std::string;
  [[nodiscard]] auto client_count() const noexcept -> std::size_t;
  [[nodiscard]] auto running() const noexcept -> bool;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace st::control
