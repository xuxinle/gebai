#pragma once

/// 终端（Terminal）：**真终端**面板——伪终端 + ANSI 屏幕模型 + 字节级输入。
///
/// ## 什么叫"真终端"
///
/// 判据不是"看起来像"，而是**技术上是不是**：
///
/// * 子进程连着**伪终端**（`isatty()` 为真 ⇒ `ls` 上色、`vim` 能开、行规程做行内编辑）
/// * 输出是**原始字节流**（ANSI 转义序列），经 `st::text::AnsiScreen` 解释成屏幕网格
/// * 输入是**字节**——按键原样写给 PTY，**行内编辑/补全/历史全交给 shell**
/// * 光标是**屏幕状态**（`AnsiScreen` 报位置，渲染时画出来），不是一个独立的输入框光标
/// * 窗口尺寸变化**上报**给子进程（TUI 据此重排）
///
/// 与之相对的是"输出区 + 输入框"：那是**假的**终端——提示符是应用拼的、
/// 行内编辑是应用做的、`vim` 直接报错。本组件不做那种形态。
///
/// ## 分层
///
/// ```
/// Terminal（本组件：标签 / 屏幕渲染 / 键盘 → 字节 / 尺寸上报）
///    ├─ st::process::PtySession   （平台层：ConPTY / openpty）
///    ├─ st::text::AnsiScreen      （解释字节流为屏幕）
///    └─ st::exec::Channel         （可插拔执行通道：本地 PTY / SSH / 假通道）
/// ```
///
/// ## 两条模式
///
/// 1. **PTY 模式（默认）**：`open_shell()` 起一条真 shell。这是终端该有的样子。
/// 2. **行模式**：`run()` + `append()`，给**不需要 tty** 的场景（"跑一次构建看退出码"）
///    ——那些场景用 PTY 反而多一层（行规程会改写输出、退出码要穿透 shell）。
///
/// 宿主按需选；同一条会话不会同时用两种模式。

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "st/core/channel.hpp"
#include "st/core/pty.hpp"
#include "st/math/geometry.hpp"
#include "st/text/ansi_screen.hpp"
#include "st/ui/core/blink.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/style/theme.hpp"

namespace st::ui {

class ScrollView;
class ScrollBar;
class Tabs;
class Text;

/// 终端会话（一个标签）。
struct TerminalSession {
  /// 标签文字。
  std::string title{};

  // —— PTY 模式 ——
  /// 伪终端（nullptr = 本会话不在 PTY 模式）。
  ///
  /// `shared_ptr` 而不是 `unique_ptr`：读线程要持有它（线程活过会话容器的重排），
  /// 且 `terminate` 之后读线程还要靠它拿退出码。引用计数在这里是最省心的所有权。
  std::shared_ptr<st::process::PtySession> pty{};
  /// 读线程（`jthread`：析构 join，不用裸 `detach`）。
  std::jthread reader{};
  /// **屏幕模型**：PTY 的字节流解释成的网格（含光标、样式、备用屏）。
  std::shared_ptr<st::text::AnsiScreen> screen{};
  /// **字节缓冲（按会话分）**：读线程 → 主线程。多会话各自的输出互不相混。
  ///
  /// 旧实现是组件级单缓冲，两个标签各自起 shell 后字节会互相串台
  ///（实测：后台标签的输出喂进前台标签的屏幕——乱码）。锁是组件级的
  /// `pending_mutex_`（锁粒度小、争用可忽略，不值得每会话一把）。
  std::vector<std::string> pty_pending{};
  /// PTY 是否已退出、退出码多少（读线程置位，`pump` 收尾）。
  bool pty_exited{false};
  int pty_exit_code{0};
  /// 子进程/作业是否在跑。
  ///
  /// PTY 模式下它的含义是**shell 还活着**（不是“命令在跑”）——真终端里
  /// “当前有没有命令在执行”由 shell 自己的状态决定，组件看不到（
  /// 那要读 shell 的提示符/类型），因此 `busy()` 在这里回答的是
  /// “这条会话能不能用”。`send_stop` 发 `Ctrl+C` 不会把它置假。
  ///
  /// 另见 `Terminal::idle_ms()`：那条路径专门回答“命令是否已结束”（供
  /// “git 写操作后刷新状态”这类“等命令跑完再动”的宿主逻辑用）。
  bool running{false};
  /// 最近一次收到输出的时间（`st::time::now_ms()`；0 = 还没有过输出）。
  ///
  /// 为何需要它（实测踩到）：`running` 在 PTY 下只能是“shell 活着”，
  /// 于是 `any_busy()` 恒真——宿主那些 `!any_busy()` 才落地的延迟动作
  ///（如“git 写操作后刷新状态”）**永远不执行**。而“命令跑完了没有”
  /// 的一个便宜且稳的代理量就是“屏幕安静了多久”（`Terminal::idle_ms()`）。
  std::int64_t last_output_ms{0};
  /// 运行中的命令名（PTY 模式下是 shell 名；行模式下是命令）。
  std::string running_name{};
  /// 自上次绘制以来**变过的屏幕行**（0 起的网格行号，可重复）。
  ///
  /// 为何按会话存而不是组件级：每个会话的屏幕各有一套脏行标记
  ///（`AnsiScreen::set_dirty`），而后台会话的行不归本元素可见区——必须先按
  /// 会话收下、到 `pump` 末尾再决定报不报。
  std::vector<int> damage_rows{};
  /// PTY **会话层**真值：收到的字节里是否出现过提示符状的行尾（见 `Terminal::command_running`）。
  ///
  /// 为何不用它单独作答：提示符识别是启发式（不同 shell/主题写法各异），
  /// 误判会让“忙”永远为真或永远为假。所以它只参与判定（带着 `last_output_ms`
  /// 的安静期双重验证），且**只对“至少发过一条命令”的会话生效**。
  bool prompt_seen{false};
  /// 本会话是否发过至少一条命令（未发过命令时“shell 活着”不能算忙——
  /// 刚打开的终端就在跑活是假的，它只证明了“会话可用”）。
  bool command_issued{false};  /// 子进程退出码（退出后可读）。
  int exit_code{0};
  /// 用户主动往上滚过（暂停贴底跟随）。
  bool user_scrolled{false};

  // —— 行模式（非 PTY）——
  /// 滚回：**分块**存（追加 O(新增)，截断只丢头几块）。
  std::vector<std::string> chunks{};
  /// 命令历史（行模式下由组件记；PTY 模式下 shell 自己记，这里不用）。
  std::vector<std::string> history{};

  /// 生效的工作目录（PTY 起 shell 时用；`cd` 在 PTY 模式下归 shell 管）。
  std::string cwd{};

  /// 回看滚动偏移（**行数**，0 = 贴底看屏幕现在；>0 = 往上翻了多少行）。
  ///
  /// 与 `user_scrolled` 的关系：它记录精确位置（滚轮事件推进/回退；
  /// `user_scrolled` 仍是"是否不贴底"的布尔，供行为模式判断——两个状态同步维护）。
  int scrollback_offset{0};

  [[nodiscard]] auto in_pty_mode() const noexcept -> bool { return pty != nullptr; }
};

class Terminal : public Element {
 public:
  /// 行模式滚回上限（**行**）。
  static constexpr std::size_t kMaxLines{4000};

  Terminal();
  ~Terminal() override;
  Terminal(const Terminal&) = delete;
  auto operator=(const Terminal&) -> Terminal& = delete;
  Terminal(Terminal&&) = delete;
  auto operator=(Terminal&&) -> Terminal& = delete;

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "Terminal"; }
  [[nodiscard]] auto role() const noexcept -> Role override { return Role::Code; }

  /// 内部件（标签条/滚动容器/回看滚动条）不归声明式管：它们排在调用方
  /// 子元素之后，末尾裁剪只看 `content_child_count()`（与 `ScrollView` 同一条
  /// 不变式，见 `Element::content_child_count` 的教训注释）。
  [[nodiscard]] auto content_child_count() const noexcept -> std::size_t override;

  // ────────────────────────────────────────────────────────────────────────
  // 会话（标签）
  // ────────────────────────────────────────────────────────────────────────

  /// 会话数（构造时自动建第一个，**至少为 1**）。
  [[nodiscard]] auto session_count() const noexcept -> std::size_t { return sessions_.size(); }
  /// 新建会话；返回序号。新会话继承当前会话的工作目录。
  /// 默认标题用 **shell 短名**（如 `bash`/`pwsh`）——真实身份比序号有用；
  /// shell 的 `OSC 0/2` 标题到达后经 `on_title_change` 覆盖它（也可显式传 title）。
  auto add_session(std::string title = {}) -> std::size_t;
  /// 关闭会话。**拒绝关闭有作业在跑的**（返回 false，理由经 `on_error`）。
  /// 关掉最后一个不留空面板（补一个全新的）；是否收起面板由宿主定。
  auto close_session(std::size_t index) -> bool;
  void set_active_session(std::size_t index);
  /// 切到下一/上一会话（循环；只有一个会话时不动）。
  /// 多标签的键盘导航（Ctrl+PageDown/PageUp、Ctrl+Tab）归这里，宿主只管绑键。
  void cycle_session(bool forward);
  [[nodiscard]] auto active_session() const noexcept -> std::size_t { return active_; }
  [[nodiscard]] auto session(std::size_t index) -> TerminalSession*;
  [[nodiscard]] auto session(std::size_t index) const -> const TerminalSession*;
  void set_session_title(std::size_t index, std::string title);

  // ────────────────────────────────────────────────────────────────────────
  // PTY 模式（真终端）
  // ────────────────────────────────────────────────────────────────────────

  /// 在当前会话里起一条**真 shell**（伪终端 + 屏幕模型）。
  ///
  /// 真实尺寸由 `size` 决定（TUI 程序据此排版）；不传则用上次布局量到的尺寸。
  /// 重复调用会被忽略（已有一条在跑）。
  ///
  /// 失败经 `on_error` 报出（如老系统上 ConPTY 不可用）。
  void open_shell(st::process::PtySize size = {});

  /// 当前会话是否在 PTY 模式且子进程活着。
  [[nodiscard]] auto pty_active() const -> bool;

  /// 直接绑定一个已经建好的 PTY（宿主要自己控制创建过程时用；少见）。
  void attach_pty(std::shared_ptr<st::process::PtySession> pty);

  /// 键盘输入（**原始字节**，逐键写回 PTY）。
  ///
  /// 这是真终端的输入方式：`Tab`/方向键/`Ctrl+C` 都只是字节，
  /// 补全与行内编辑由 shell 与内核行规程做——组件不模拟它们。
  void send_bytes(std::string_view bytes);

  /// 上报窗口尺寸（布局变化时调用；子进程收到 `SIGWINCH`）。
  void set_terminal_size(st::process::PtySize size);

  // ────────────────────────────────────────────────────────────────────────
  // 行模式（非 PTY：不需要 tty 的场景）
  // ────────────────────────────────────────────────────────────────────────

  /// 通道工厂（缺省 = 本机子进程管道）。换它就能换执行方式（SSH / 测试桩）。
  void set_channel_factory(st::exec::ChannelFactory factory);
  [[nodiscard]] auto channel_factory() const -> const st::exec::ChannelFactory& {
    return factory_;
  }
  /// 通道描述（宿主改它来换目标主机/类型）。
  [[nodiscard]] auto channel_spec() -> st::exec::ChannelSpec& { return spec_; }
  [[nodiscard]] auto channel_spec() const -> const st::exec::ChannelSpec& { return spec_; }

  /// 设 shell（行模式用；PTY 模式另见 `set_pty_shell`）。
  void set_shell(std::string program, std::vector<std::string> args = {});
  [[nodiscard]] auto shell_program() const noexcept -> const std::string& { return shell_; }

  /// 默认工作目录（会话没设 `cwd` 时用它）。
  void set_working_directory(std::string dir);
  [[nodiscard]] auto working_directory() const -> std::string;

  /// 行模式：在当前会话里起一条命令（异步，输出经 `pump` 回流）。
  void run(std::string command);
  /// 行模式：直接起一个程序（宿主自己做了解析/白名单时用）。
  void run_program(std::string program, std::vector<std::string> args, std::string display);

  /// 中止：PTY 模式杀子进程；行模式终止通道。
  void send_stop();
  /// 清屏（PTY 模式清屏幕模型；行模式清滚回）。
  void clear();

  /// **粘贴**：把宿主剪贴板的文本写进当前会话（PTY 模式 = 字节流；
  /// 多行文本逐行送，`\n` 归一为 `\r`——shell 只认 CR）。无剪贴板/空内容时静默。
  /// 键盘入口在 `on_event`（`Ctrl+Shift+V`，Windows Terminal 同款键位）。
  void paste_clipboard();

  /// 当前会话选中内容（**有选区时只回选区**；无选区时回整屏纯文本以兼容旧语义）。
  [[nodiscard]] auto selected_text() const -> std::string;

  /// 是否有非空选区（供宿主决定「复制」菜单项是否可用）。
  [[nodiscard]] auto has_selection() const noexcept -> bool { return selection_.has_value(); }
  /// 清空选区（宿主在切换会话/清屏时可调）。
  void clear_selection() noexcept { selection_.reset(); }
  /// 全选（Ctrl+A / 宿主动作）。无屏幕时无操作。
  void select_all();

  /// **当前会话是否忙**（命令在跑）。⚠ 只回答"眼前这个标签"；问"还有没有活"用 `any_busy()`。
  ///
  /// 语义（2026-10-18 修正，实测驱动）：**命令在跑**，而不是“shell 活着”。
  /// - 行模式：作业在跑；
  /// - PTY：提示符回显 + 安静期的双重判定（`pty_command_running`）——
  ///   未发过命令不忙，发出命令后到提示符回归之前忙。
  ///
  /// 旧语义（PTY 下 = shell 活着）让 `any_busy()` 恒真，宿主侧所有
  /// “等终端空闲再动”的逻辑永不落地。想看 shell 进程是否活着请读属性 `running`。
  [[nodiscard]] auto busy() const -> bool;
  /// **任意**会话是否忙碌（与 `busy()` 同一语义，逐会话汇总）。
  [[nodiscard]] auto any_busy() const -> bool;

  /// 命令过滤钩子（**行模式**）：返回非空 = 拒绝执行，字符串作为理由显示。
  /// PTY 模式下不经过它——真 shell 里一切都能跑，策略该由 shell 层的权限模型管。
  std::function<std::string(const std::string& command)> before_run{};

  // ────────────────────────────────────────────────────────────────────────
  // 输出（行模式 / 宿主自己写文本）
  // ────────────────────────────────────────────────────────────────────────

  void append(std::string line);
  void append_to(std::size_t index, std::string line);
  /// 会话的**纯文本**（PTY 模式取屏幕内容；行模式拼接滚回）。
  [[nodiscard]] auto session_text(std::size_t index) const -> std::string;
  /// 距最近一次终端输出过了多少毫秒（0 = 刚刚还有输出；从未有过输出 = 一个很大的值，
  /// 即“早已安静”，不会阻塞宿主的延迟动作）。
  ///
  /// 用途：判断“在终端里跑的命令大概跑完了没有”。`busy()` 在 PTY 下答不了
  /// 这个问题（它只能是“shell 活着”）——见 `TerminalSession::last_output_ms`。
  [[nodiscard]] auto idle_ms(std::int64_t now_ms) const -> std::int64_t;
  [[nodiscard]] auto line_count(std::size_t index) const -> std::size_t;
  /// 屏幕模型（PTY 模式下非空；渲染与断言用）。
  [[nodiscard]] auto screen(std::size_t index) const
      -> const st::text::AnsiScreen*;

  // ────────────────────────────────────────────────────────────────────────
  // 回调
  // ────────────────────────────────────────────────────────────────────────

  std::function<void(std::size_t)> on_session_change{};
  std::function<void(std::size_t)> on_session_close{};
  /// 关闭**是否关掉了最后一个**（宿主据此决定收不收面板）。
  ///
  /// 为何要单独一个回调：`on_session_close` 里判不出——`apply_pending_close`
  /// 会立即补一个全新会话，于是 `session_count()` 恒为 1。
  /// 两个标签关一个不该收面板，关到没标签了才收；这个布尔就是那个区别。
  std::function<void(bool last)> on_close_last_session{};
  std::function<void(bool)> on_busy_change{};
  std::function<void(const std::string&)> on_error{};
  /// 行模式的回车（宿主自己分发命令时接）。PTY 模式下**不装**——
  /// 回车就是 `\r` 字节，shell 自己处理。
  std::function<void(const std::string&)> on_submit{};
  /// PTY 模式的窗口标题变化（`OSC 0/2`；shell 会设成当前命令/目录）。
  std::function<void(std::size_t, const std::string&)> on_title_change{};

  // ────────────────────────────────────────────────────────────────────────
  // 每帧
  // ────────────────────────────────────────────────────────────────────────

  /// 把读线程收到的字节喂进屏幕模型、收尾已退出的会话。
  ///
  /// **必须每帧调**。不能放 `paint` 里：`paint` 可能被视口剔除跳过
  ///（元素滚出可视区就不画），那样"看不见时屏幕永远不刷新"。
  void pump();

  /// 关闭会话**已受理**但还没执行（下一帧 `pump` 做）——测试与宿主可据此判断。
  [[nodiscard]] auto close_pending() const noexcept -> bool {
    return pending_close_.has_value();
  }

  // ────────────────────────────────────────────────────────────────────────
  // 外观
  // ────────────────────────────────────────────────────────────────────────

  /// 输出区是否用等宽字体（默认 true）。等宽是终端的**可读性前提**——
  /// 比例字体下表格化输出（`ls -l` 的列对齐）会散架。
  void set_monospace(bool value);
  [[nodiscard]] auto monospace() const noexcept -> bool { return monospace_; }
  /// 标签栏可见（单会话场景可关；默认 true）。
  void set_tabs_visible(bool value) noexcept { tabs_visible_ = value; }
  [[nodiscard]] auto tabs_visible() const noexcept -> bool { return tabs_visible_; }
  /// 标签栏**左右避让**（默认 0）。
  ///
  /// 为何需要它：`Terminal` 把标签栏铺满自己的整个宽度，当它被放进一个
  /// **圆角 + `clip_children`** 的卡片（如 gbcode 的面板卡片）时，卡片自身的
  /// 圆角弧线会把胶囊两端与尾部动作钮切掉一块（实测 45 行里前 18 行受影响，
  /// 右上角动作钮切 18×18）。宿主把卡片半径对应的避让量传进来即可。
  /// 只影响标签栏（输出区不避：打字区的边线本就该贴边）。
  void set_tabs_inset_x(float inset) noexcept;
  [[nodiscard]] auto tabs_inset_x() const noexcept -> float { return tabs_inset_x_; }
  /// 标签栏「+」（复用 `Tabs` 的能力；默认 true）。装了 `on_session_add`
  /// 才有点击效果。
  void set_add_button_visible(bool value) noexcept;
  [[nodiscard]] auto add_button_visible() const noexcept -> bool;
  /// 「+」的回调（新建会话；不装则按钮不响应）。默认内部接 `add_session`，
  /// 宿主可换成自己的逻辑（如先确认）。
  std::function<void()> on_session_add{};

  // —— 面板头动作钮（并入标签栏尾部；`Tabs` 的通用 trailing 机制）——
  //
  // 面板头（"终端 · 标题 + 动作 + 收起"独立一行）已删——那 32px 还给屏幕，
  // 动作全部住进标签栏尾部（Windows Terminal / VSCode 同款形态）。
  /// 挂一个动作钮（图标 + 回调；返回槽位）。默认内置三个（见构造）：
  /// 中止（busy 时启用）/ 清屏 / 收起面板（后者接 `on_request_collapse`）。
  auto add_header_action(std::string icon, std::string tooltip,
                         std::function<void()> on_click, bool enabled = true) -> std::size_t;
  /// 改动作钮可用态（槽位来自 `add_header_action`）。
  void set_header_action_enabled(std::size_t slot, bool enabled);
  /// 「+」的命中区/动作钮命中区（测试与自动化用；转发自 `Tabs`）。
  [[nodiscard]] auto header_action_rect(std::size_t slot) const -> math::Rect;

  /// 收起面板请求（内置"收起"钮触发）。不装则不建收起钮——面板收起是
  /// **宿主的布局决策**（有没有 SplitView、收起后哪块长高，组件不知道）。
  std::function<void()> on_request_collapse{};

  /// 字号**档位倍数**（实际字号 = 主题基准 × 本值）。
  void set_font_scale(float scale);
  [[nodiscard]] auto font_scale() const noexcept -> float { return font_scale_; }

  /// **光标默认形状**（宿主偏好）。
  ///
  /// 只对**接下来新建**的屏幕模型生效，且会被程序的 `DECSCUSR` 覆盖：
  /// `vim`/`htop` 会明确要求竖线（插入模式），用户的偏好不该把程序的话撞掉。
  void set_cursor_shape(st::text::AnsiCursorShape shape) noexcept { cursor_shape_ = shape; }
  [[nodiscard]] auto cursor_shape() const noexcept -> st::text::AnsiCursorShape {
    return cursor_shape_;
  }

  // Element 接口
  void apply_theme(const Theme& theme) override;
  void measure(const RenderContext& context, const Constraints& constraints) override;
  void arrange(const RenderContext& context, math::Rect rect) override;
  void paint_content(const RenderContext& context, raster::Surface& canvas) const override;
  auto on_event(const RenderContext& context, Event& event) -> bool override;

  /// **键盘/文本事件 → 写回 PTY 的字节**（PTY 模式的输入翻译契约）。
  ///
  /// 提出来单列的理由：这是终端对外的**输入合约**（哪些事件对应哪些字节序列），
  /// 而它此前埋在 `on_event` 里——只能靠“起真 shell 再看屏幕”间接验证，
  /// 映射表本身没有可断言的入口。纯函数（不碰 PTY/屏幕/成员状态）使这张表
  /// 可以被逐条钉死。
  ///
  /// 两条不信则：① **可打印字符只认 `TextInput`**（`KeyDown` 里的裸字符返回空串）——
  /// 与 `Input`/`CodeEditor`/`TextArea` 同一份契约；Win32 上一次按键同时产生
  /// `WM_KEYDOWN` 与 `WM_CHAR`，两边都送就会双回显。
  /// ② 修饰 + 方向/Home/End 必须先于裸键判断（裸键按字符串比较，会全抢走）。
  [[nodiscard]] static auto key_bytes(const Event& event) -> std::string;

  /// **滚轮增量 → 回看偏移的变化量**（行，向上为正、向下为负）。
  ///
  /// 提出来单列的理由与 `key_bytes` 同一回事：这是终端的**滚动方向合约**，
  /// 而它此前埋在 `on_event` 里——只能靠“滚一下看画面变没变”间接验证，
  /// 而**单向错**（只能往上或只能往下）恰好是那种很难从现象反推的缺陷。
  /// 纯函数使"方向 + 一格步长 + 半格不动"都能直接断言。
  ///
  /// 不信则：返回值与 `wheel_delta` **同号**（系统口径：向上为正）；
  /// `|delta| < 1/3` 时返回 0（不足一行就不动，不做四舍五入）。
  [[nodiscard]] static auto wheel_scroll_lines(float wheel_delta) -> int;

  /// 光标形状的**可读名**（属性面用；`block`/`underline`/`bar`）。
  [[nodiscard]] static auto cursor_shape_name(st::text::AnsiCursorShape shape) -> std::string_view;
  [[nodiscard]] auto property_names() const -> std::vector<std::string_view> override;
  /// 属性**描述**（数据驱动面板用；范围/步进必须与 `set_property` 同源）。
  [[nodiscard]] auto property_schema() const -> std::span<const PropertyDesc> override;
  /// 只读属性（`selection`）：`get` 能读、`set` 不生效。
  [[nodiscard]] auto readonly_property_names() const -> std::vector<std::string_view> override;
  [[nodiscard]] auto get_property(std::string_view name) const
      -> std::optional<std::string> override;
  auto set_property(std::string_view name, std::string_view value) -> bool override;
  auto invoke_action(std::string_view action, std::string_view argument) -> bool override;
  [[nodiscard]] auto semantics_value() const -> std::string override;

  // —— 几何（测试与命中共用；arrange 后有效）——
  [[nodiscard]] auto tabs_rect() const noexcept -> math::Rect { return tabs_rect_; }
  [[nodiscard]] auto output_rect() const noexcept -> math::Rect { return output_rect_; }
  /// 输出区的内边距（逻辑 px）：文字起点、字符网格、光标、选区、高亮**全部**
  /// 从它推导（一处可调，不会出现“改了 padding 但光标不跟”）。
  ///
  /// 公开给测试的理由：锁“文字 origin 与行顶几何同源”时该用它，
  /// 而不是在测试里手写第二份常量（那会把“两者同源”错锁成“内边距永远是 4”）。
  static constexpr float kOutputInset = 10.0f;

 private:
  /// 会话容器：**`unique_ptr`**——会话里含 `jthread`/`shared_ptr`（不可拷贝），
  /// 而容器会随增删重排。指针保地址稳定，也保住了"会话对象不搬家"这条不变式。
  std::vector<std::unique_ptr<TerminalSession>> sessions_{};
  std::size_t active_{0};

  /// 光标默认形状（宿主偏好；程序可用 `DECSCUSR` 覆盖）。默认**竖线**：
  /// 终端里最常用的是插入点（提示符处、`vim` 插入模式），
  /// 竖线不遮挡字符，而且不会与“反显/背景色”混淆。
  st::text::AnsiCursorShape cursor_shape_{st::text::AnsiCursorShape::Bar};

  /// 当前会话的 PTY 读线程体：读字节 → 喂屏幕模型。
  void start_pty(const std::shared_ptr<st::process::PtySession>& pty,
                 const std::shared_ptr<st::text::AnsiScreen>& screen,
                 const std::string& display);
  /// 收尾某个会话（子进程退出 / 中止之后）。
  void finish_session(TerminalSession& session);
  /// 真正执行关闭（延迟到 `pump`；见 `close_session` 的说明）。
  void apply_pending_close();
  /// 待关闭的会话（只记一个——连点多个关闭按钮时前者先被处理）。
  std::optional<std::size_t> pending_close_{};
  /// 行模式：把滚回同步进 `Text` 子件（只在**值真变了**时写）。
  void sync_screen(TerminalSession& session);

  // —— 行模式的作业（同一时刻只有一个通道）——
  std::unique_ptr<st::exec::Channel> channel_{};
  st::exec::ChannelFactory factory_{};
  st::exec::ChannelSpec spec_{};
  std::jthread reader_{};
  std::vector<std::string> pending_{};
  /// （PTY 字节已改按会话存：`TerminalSession::pty_pending`——多会话不串台。）
  mutable std::mutex pending_mutex_{};
  std::atomic<bool> stop_requested_{false};
  bool job_finished_{false};
  int job_code_{0};
  std::string job_name_{};
  std::size_t job_session_{0};
  /// 待上报的 PTY 尺寸（在 `arrange` 里算、在下一帧 `paint_content` 里报——
  /// 布局阶段不直接改 PTY，免得测量多次导致尺寸抖动）。
  st::process::PtySize pending_size_{80, 24};
  bool pending_size_set_{false};
  /// **按帧确认**用的“上一帧看到的候选尺寸”（见 `paint_content` 里的两帧确认）。
  st::process::PtySize seen_pending_{80, 24};
  bool seen_pending_set_{false};
  /// 生效的通道工厂（未注入时用缺省，惰性初始化）。
  [[nodiscard]] auto default_factory() const -> const st::exec::ChannelFactory&;

  // —— 外观 ——
  std::string shell_{};
  std::vector<std::string> shell_args_{};
  st::process::PtySize pty_size_{80, 24};
  std::string cwd_default_{};
  bool monospace_{true};
  bool tabs_visible_{true};
  /// 标签栏左右避让（宿主卡片圆角用；见 `set_tabs_inset_x`）。
  float tabs_inset_x_{0.0f};
  bool add_button_visible_{true};
  float font_scale_{1.0f};
  /// 主题基准字号（`apply_theme` 存下，渲染时 × `font_scale_`）。
  float base_font_size_{13.0f};
  float line_height_{17.0f};
  float cell_width_{8.0f};
  /// **实测格宽缓存**（`measure_width("M")`，布局与渲染共用一个数）。
  ///
  /// 为什么必须缓存：旧实现 `arrange` 用「字号×系数」估列数上报 PTY、
  /// `paint_content` 却用实测格宽渲染——两个数不相等时，shell 认为的换行列与
  /// 实际渲染的换行列错开，光标逐行漂移（实测：输出几行后光标与字符错位）。
  /// 现在 `arrange` 也用实测值（经 `RenderContext::text` 拿端口），缓存到成员、
  /// 两处严格同源。无字体环境（端口为空）时退回系数估算。
  float measured_cell_width_{-1.0f};
  float measured_line_height_{-1.0f};

  // —————————————— 文本选择（2026-10-14）——————————————
  //
  // 终端是**等宽网格**，选择用 `{绝对行号, 列}` 而不是字节偏移：
  // 网格里“列”就是天然坐标系（字符宽度不一——CJK 占 2 列——但列数恒定）。
  //
  // **统一行号空间**（关键）：回看缓冲与当前屏是两个数组，但用户眼里是一根
  // 连续的滚动条，所以选择必须建在一个行号上：
  //   `[0, sb_total)`                   → 回看行（`AnsiScreen::scrollback_line`）
  //   `[sb_total, sb_total + rows)`     → 当前屏幕行（`AnsiScreen::cell`）
  // 视口里的绘制行 = `绝对行号 - sb_first`（`sb_first = sb_total - sb_offset`，
  // 与 `paint_content` 同一份几何）。
  struct GridCaret {
    int line{-1};   ///< 绝对行号（见上）
    int column{0};  ///< 列（0 起）
    [[nodiscard]] auto operator==(const GridCaret& other) const noexcept -> bool {
      return line == other.line && column == other.column;
    }
  };
  /// 选区两端（anchor = 按下那一端；focus = 跟随鼠标那一端）。
  GridCaret select_anchor_{};
  GridCaret select_focus_{};
  bool selecting_{false};
  /// 归一化后的选区（为空 = 无选择）。用 `optional` 而不是“两端相等”判定：
  /// 单击（两端相等）不应当成“有选择”。
  std::optional<std::pair<GridCaret, GridCaret>> selection_{};
  /// 双击选词：记录上一次按下的时刻/位置（用事件时间戳判定双击）。
  std::int64_t last_click_ms_{-1};
  math::Point last_click_pos_{};
  /// 拖选时的自动滚动累积（超出视口边缘时按行滚）。

  // —— 子件（组合而非自绘：标签与滚动是既有组件）——
  Tabs* tabs_{nullptr};
  ScrollView* view_{nullptr};
  Text* text_out_{nullptr};   ///< 行模式的输出（PTY 模式不建）
  ScrollBar* scroll_bar_{nullptr};   ///< 回看滚动条（PTY 模式；复用框架组件）

  // —— 面板头动作钮（标签栏尾部）——
  /// "中止"钮槽位（-1 = 未装；忙时装、闲时拆——动作对当前会话才有意义）。
  int stop_slot_{-1};
  /// "收起"钮槽位（-1 = 未装；装了 `on_request_collapse` 才出现）。
  int collapse_slot_{-1};
  /// 同步动作钮集合（每帧布局前经 `sync_tabs` 调；幂等比对期望态）。
  void sync_header_actions();

  /// 回看滚动条的几何/交互：与滚轮路径同一状态（`scrollback_offset`/`user_scrolled`）。
  /// 布局期把「屏幕+滚回」总行数×行高、视口高、偏移喂给 `scroll_bar_`；
  /// 拖拽回调里反向映射回 `scrollback_offset`。
  void sync_scrollbar(const TerminalSession& session, float line_h);
  /// 「回到底部」浮钮矩形（贴右下角；贴底/备用屏/无滚回时不出现）。
  [[nodiscard]] auto scroll_to_end_rect() const -> math::Rect;
  /// 标签同步：会话表 → `Tabs`（稳定 key = 会话序号字符串；只在真变了时写）。
  void sync_tabs();
  /// 屏幕第 `row` 行（0 起）的像素矩形（**整宽**：背景/选区/光标都可能跨行改）。
  ///
  /// 格宽/行高与 `paint_content` **同源**（`measured_cell_width_` /
  /// `measured_line_height_`）——用别的系数算出来的带会错位，重绘时就会把
  /// 邻行的墨迹抹掉（表现为“光标闪烁时上一行闪一下空白”）。
  [[nodiscard]] auto output_row_band(int row) const -> math::Rect;

  math::Rect tabs_rect_{};
  math::Rect output_rect_{};
  math::Rect input_rect_{};
  /// 上次写给 `Text` 的文本（避免每帧无条件 `set_content`）。
  mutable std::string last_output_{};
  mutable std::vector<std::string> last_labels_{};
  /// 标签同步的活跃 key 缓存（空 = 未同步过；避免每帧重建 tab 表）。
  mutable std::string last_active_key_{};
  /// 「回到底部」按钮的悬停态（高亮反馈）。
  mutable bool hover_to_end_{false};
  /// 光标闪烁状态机（协议见 `st/ui/core/blink.hpp`）。`mutable`：`paint_content` 是 const。
  mutable BlinkCursor caret_blink_{};
  /// 屏幕文本的渲染缓存（逐行，避免每帧重建整屏字符串）。
  mutable std::vector<std::string> screen_lines_{};
  /// 刷新实测格宽缓存（字体端口/字号/缩放变化时调用；`arrange` 里先于列数计算）。
  void refresh_cell_metrics(const RenderContext& context);

  // —— 选择辅助（实现见 terminal.cpp 的「文本选择」段）——
  /// 选中区间归一化（拖选方向任意）；返回 `{begin, end}`。
  [[nodiscard]] auto selection_ordered() const -> std::pair<GridCaret, GridCaret>;
  /// 控件坐标 → 网格车符位（超出网格时夹到边界；用于拖选与「Shift+点击」）。
  [[nodiscard]] auto caret_at(const RenderContext& context, math::Point point) const -> GridCaret;
  /// 取某一**绝对行**的纯文本（回看行走 scrollback，屏幕行走逐格拼接，行尾空白裁掉）。
  [[nodiscard]] auto grid_line_text(int line) const -> std::string;
  /// 当前绝对行总数（回看 + 屏幕）。
  [[nodiscard]] auto grid_line_count() const -> int;
  /// 画选区高亮（逐行算选中列区间，画在文本层之下）。
  void paint_selection_layer(const RenderContext& context, raster::Surface& canvas,
                             math::Point origin, float cell_w, float line_h, int sb_first,
                             int sb_total) const;

  /// 取当前会话（容器为空时先补一个——不变式：**永远至少一个会话**）。
  auto current() -> TerminalSession&;
  [[nodiscard]] auto current() const -> const TerminalSession&;
  /// 生效工作目录。
  [[nodiscard]] auto effective_cwd(std::size_t index) const -> std::string;
  /// 懒建子件。
  void ensure_children();
};

}  // namespace st::ui

// ── 自注册声明（`st/ui/core/component_registry.hpp`）───────────────────────
// 只声明导入函数；真正的登记在实现文件里（静态初始化在静态库中不可靠，
// 见 component_registry.hpp 文件头的实测记录）。
//
// ⚠ include 本头 + 调用 `st::ui::import_components<类名>()` 才真正可用；
//   `st/ui/components/all.hpp` 一次做完全部导入。
#include "st/ui/core/component_registry.hpp"

ST_UI_COMPONENT(::st::ui::Terminal, "Terminal")
