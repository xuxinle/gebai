/// 终端组件实现（见 `terminal.hpp` 的设计说明）。
///
/// 结构（真终端）：
///
/// ```
/// [标签][标签][+]                       ← tabs_rect_
/// ┌─────────────────────────────────┐
/// │ 屏幕（逐格渲染 AnsiScreen）        │  ← output_rect_（自绘：逐格画样式 + 画光标）
/// │                                  │
/// └─────────────────────────────────┘
/// ```
///
/// **没有输入框**：键盘事件直接转字节写回 PTY（`send_bytes`），
/// 行内编辑/补全/历史全由 shell 与内核行规程做——那才叫终端。
/// 光标是**屏幕状态**（`AnsiScreen::cursor_*`），渲染时画出来。

#include "st/ui/components/editor/terminal.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <format>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>
#include <optional>

#include "st/core/channel.hpp"
#include "st/core/fs.hpp"
#include "st/core/log.hpp"
#include "st/core/process.hpp"
#include "st/core/string.hpp"
#include "st/core/time.hpp"
#include "st/text/text.hpp"   // `text::FontRole`（终端必须用等宽角色）
#include "st/ui/components/basic/text.hpp"
#include "st/ui/components/basic/divider.hpp"
#include "st/ui/components/scroll/scroll_bar.hpp"
#include "st/ui/components/scroll/scroll_view.hpp"
#include "st/ui/components/navigation/tabs.hpp"
#include "st/ui/text/text_port.hpp"
#include "../components_internal.hpp"

namespace st::ui {

namespace {

// 内边距的**单源**是 `Terminal::kOutputInset`（头文件公开），这里不再定义第二个常量：
// 本文件是匿名命名空间作用域，与成员常量同名会遮蔽它（-Wshadow）。

/// 平台默认 shell。
///
/// Windows 上默认用 **PowerShell**（`pwsh.exe` 优先，回落 `powershell.exe`），
/// 不用 `cmd.exe`：`cmd` 缺管道对象（`|` 只传文本）、没有 `&&`/`||` 之外的
/// 现代语法、UTF-8 支持靠代码页，开发场景里处处受限。
/// `pwsh`（PowerShell 7+）优先于 Windows PowerShell 5.1——前者的默认编码就是 UTF-8。
[[nodiscard]] auto default_shell() -> std::string {
  if (const char* configured = std::getenv("GEBAI_TERMINAL_SHELL");
      configured != nullptr && configured[0] != '\0') {
    return configured;
  }
#ifdef _WIN32
  // 先试 `pwsh.exe`（PowerShell 7+），再 `powershell.exe`（系统自带 5.1）。
  // `where` 不经 shell，直接用 `st::process::which` 查。
  if (auto found = st::process::which("pwsh"); found.has_value()) return *found;
  if (auto found = st::process::which("powershell"); found.has_value()) return *found;
  return "powershell.exe";   // 都查不到也交给系统解析（PATH 可能在运行期变化）
#else
  if (const char* shell = std::getenv("SHELL"); shell != nullptr && shell[0] != '\0') {
    return shell;
  }
  return "/bin/sh";
#endif
}

/// 尾段名（`/a/b/c` → `c`）。
[[nodiscard]] auto tail_name(const std::string& path) -> std::string {
  const std::size_t slash = path.find_last_of("/\\");
  const std::string tail = slash == std::string::npos ? path : path.substr(slash + 1);
  return tail.empty() ? path : tail;
}

/// 标签标题用的 shell 短名：去掉目录与 `.exe`。
///
/// 为何不只用 `tail_name`（实测踩到）：Windows 上 `which("pwsh")` 返回的是**完整
/// 路径**（`C:\Program Files\WindowsApps\…\pwsh.exe`），而旧实现把它直接当标签标题
/// ——标签栏于是撞成 `C:\Program Files\WindowsApps\Microsoft.PowerShell_7.6.7.0_…`，
/// 用户看不到那个标签到底叫什么（截图实测）。标签只需要“哪种 shell”。
[[nodiscard]] auto shell_label(const std::string& path) -> std::string {
  std::string name = tail_name(path);
  constexpr std::string_view kExe = ".exe";
  if (name.size() > kExe.size() &&
      st::ascii_lower(std::string_view(name).substr(name.size() - kExe.size())) == kExe) {
    name.resize(name.size() - kExe.size());
  }
  return name.empty() ? std::string("shell") : name;
}

/// OSC 标题 → 标签文字：路径形态的标题取尾名（去目录、去 `.exe`），其余原样（限长）。
///
/// 为何两者要分开：`shell_label` 处理的是「我们自己的 shell 路径」，而 OSC 标题是
/// **shell 自己定的**（PowerShell 默认就发完整 exe 路径；bash 发目录或 `用户@主机: 目录`）。
/// 对前者用文件名、对后者保留原意（它可能包含有用的命令名/目录名）——但**路径形态**
/// 一律取尾名，否则标签栏会被一整条路径撞碎（截图实测）。限长 48 字符，超出用 `…`。
[[nodiscard]] auto tab_label(const std::string& title) -> std::string {
  std::string value = title;
  // 路径形态：带目录分隔符且没有空格以外的 shell 提示符特征 → 取尾名。
  const bool looks_like_path =
      value.find('/') != std::string::npos || value.find('\\') != std::string::npos;
  if (looks_like_path) value = shell_label(value);
  constexpr std::size_t kMaxLabel = 48;
  if (value.size() > kMaxLabel) {
    // 按码点边界截（不能把 UTF-8 字符切成半个）。
    std::size_t cut = kMaxLabel;
    while (cut > 0 && (static_cast<unsigned char>(value[cut]) & 0xC0U) == 0x80U) --cut;
    value.resize(cut);
    value.append("…");
  }
  return value;
}

/// 终端索引色 → RGB（xterm 的 256 色表）。
///
/// 前 16 色**来自主题**（`TerminalPalette::ansi`）——它们是协议固定语义
///（`31` 永远是红），但**明度必须跟底色走**（深底的亮黄放白底上对比度只有 1.0，
/// 字面看不见）；16..231 的 6×6×6 立方与 232..255 的灰阶是**设备无关标准值**，
/// 不随主题变。
[[nodiscard]] auto index_to_rgb(std::uint8_t index, bool bright, const TerminalPalette& palette)
    -> math::Color {
  if (index < 16) {
    // 加粗（SGR 1）把 0-7 提升到对应的亮色（8-15）—— xterm 的老约定，
    // 也是许多工具“粗体高亮”的实现方式。
    const std::size_t slot = bright && index < 8 ? static_cast<std::size_t>(index) + 8
                                                 : static_cast<std::size_t>(index);
    return palette.ansi[slot];
  }
  if (index < 232) {
    const int value = index - 16;
    const int r = value / 36;
    const int g = (value / 6) % 6;
    const int b = value % 6;
    const auto level = [](int step) -> std::uint8_t {
      return static_cast<std::uint8_t>(step == 0 ? 0 : 55 + step * 40);
    };
    return math::Color{level(r), level(g), level(b), 255};
  }
  const auto grey = static_cast<std::uint8_t>(8 + (index - 232) * 10);
  return math::Color{grey, grey, grey, 255};
}

/// 把 UTF-8 码点编回字节。
auto utf8_append(char32_t ch, std::string& out) -> void {
  if (ch < 0x80U) {
    out.push_back(static_cast<char>(ch));
  } else if (ch < 0x800U) {
    out.push_back(static_cast<char>(0xC0U | (ch >> 6U)));
    out.push_back(static_cast<char>(0x80U | (ch & 0x3FU)));
  } else if (ch < 0x10000U) {
    out.push_back(static_cast<char>(0xE0U | (ch >> 12U)));
    out.push_back(static_cast<char>(0x80U | ((ch >> 6U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (ch & 0x3FU)));
  } else {
    out.push_back(static_cast<char>(0xF0U | (ch >> 18U)));
    out.push_back(static_cast<char>(0x80U | ((ch >> 12U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | ((ch >> 6U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (ch & 0x3FU)));
  }
}

/// 解析颜色到 RGB（默认色走调用方给的兜底色）。
[[nodiscard]] auto resolve(const st::text::AnsiColor& color, const math::Color& fallback, bool bright,
                          const TerminalPalette& palette) -> math::Color {
  switch (color.kind) {
    case st::text::AnsiColor::Kind::Default: return fallback;
    case st::text::AnsiColor::Kind::Indexed: return index_to_rgb(color.index, bright, palette);
    case st::text::AnsiColor::Kind::Rgb: return math::Color{color.r, color.g, color.b, 255};
  }
  return fallback;
}

}  // namespace

// ════════════════════════════════════════════════════════════════════════════
// 生命周期
// ════════════════════════════════════════════════════════════════════════════

Terminal::Terminal() {
  shell_ = default_shell();
  set_focusable(true);
  // 不变式：**永远至少一个会话**。默认标题用 shell 短名（`bash`/`pwsh`）——
  // 真实身份比序号有用；shell 的 OSC 标题到达后覆盖它。
  sessions_.push_back(std::make_unique<TerminalSession>(
      TerminalSession{.title = shell_label(shell_)}));
  // 面板头动作钮（标签栏尾部）在 `ensure_children` 里装：清屏常驻，
  // "中止"与"收起"按忙闲/回调有无动态出现（见那儿的说明）。
}

Terminal::~Terminal() {
  // 析构顺序敏感：先让 PTY 与读线程都停下，再放会话容器。
  // 读线程捕了 `shared_ptr<PtySession>`，会话对象被析构后线程还在跑也不悬垂
  //（这正是用 shared_ptr 的原因），但**仍要 join**——否则进程退出时线程还在读。
  //
  // ⚠ 这里**不调 `wait()`**：它要等子进程退出，而析构可能发生在 UI 线程
  //（宿主重组把本元素拆掉时）；等一下就冻界面。子进程由 `terminate` 杀。
  for (auto& session : sessions_) {
    if (session == nullptr) continue;
    if (session->reader.joinable()) session->reader.request_stop();
    if (session->pty != nullptr && session->pty->valid()) session->pty->terminate();
    if (session->reader.joinable()) session->reader.join();
  }
  if (reader_.joinable()) {
    stop_requested_.store(true);
    if (channel_ != nullptr && channel_->valid()) channel_->terminate();
    reader_.join();
  }
}

auto Terminal::default_factory() const -> const st::exec::ChannelFactory& {
  static const st::exec::ChannelFactory kDefault = st::exec::default_channel_factory();
  return kDefault;
}

// ════════════════════════════════════════════════════════════════════════════
// 会话
// ════════════════════════════════════════════════════════════════════════════

auto Terminal::current() -> TerminalSession& {
  if (sessions_.empty()) {
    sessions_.push_back(std::make_unique<TerminalSession>(
        TerminalSession{.title = shell_label(shell_)}));
  }
  if (active_ >= sessions_.size()) active_ = sessions_.size() - 1;
  return *sessions_[active_];
}

auto Terminal::current() const -> const TerminalSession& {
  // 越界时返回**函数内静态**的空白会话，而不是返回引用到可能被写的位置：
  // 这是只读路径，调用方拿不到可写句柄（L8 规则针对的是可变全局状态，
  // 针对的是可变全局状态，这是 const 的例外，已用 `const` 限定意图）。
  if (sessions_.empty() || active_ >= sessions_.size()) {
    static const TerminalSession kEmpty{};
    return kEmpty;
  }
  return *sessions_[active_];
}

auto Terminal::session(std::size_t index) -> TerminalSession* {
  return index < sessions_.size() ? sessions_[index].get() : nullptr;
}

auto Terminal::session(std::size_t index) const -> const TerminalSession* {
  return index < sessions_.size() ? sessions_[index].get() : nullptr;
}

auto Terminal::screen(std::size_t index) const -> const st::text::AnsiScreen* {
  const TerminalSession* found = session(index);
  return found != nullptr ? found->screen.get() : nullptr;
}

auto Terminal::add_session(std::string title) -> std::size_t {
  // 新会话继承当前会话的工作目录与**模式**：用户点“+ 新标签”的意图就是
  // “再开一个终端”——新标签空空如也、还得再点一次才能用，那是没把意图接住。
  const bool spawn_pty = pty_active();
  // 新会话继承当前会话的工作目录（用户在某个目录里开新 shell，
  // 期待是在同一个地方接着干）。
  auto fresh = std::make_unique<TerminalSession>();
  // 默认标题 = shell 短名（与首个会话同口径；多会话下由 OSC 标题自然区分）。
  fresh->title = title.empty() ? shell_label(shell_) : std::move(title);
  fresh->cwd = sessions_.empty() ? std::string{} : current().cwd;
  sessions_.push_back(std::move(fresh));
  const std::size_t index = sessions_.size() - 1;
  active_ = index;
  last_active_key_.clear();   // 标签同步缓存失效（新会话立即上标签栏）
  mark_layout_dirty();
  mark_dirty();
  if (on_session_change) on_session_change(index);
  if (spawn_pty) open_shell();
  return index;
}

auto Terminal::close_session(std::size_t index) -> bool {
  if (index >= sessions_.size()) return false;
  TerminalSession& target = *sessions_[index];
  // **只有行模式的作业才拦**：那种情况下关会话会把通道的读线程悬在外面。
  // PTY 模式下 `running` 的含义是“shell 活着”——那**不是**关不掉的理因
  //（关标签本来就该结束它的 shell）。旧写法把两者混为一谈，
  // 结果是真终端里每个标签都关不掉（实测踩到）。
  if (target.running && target.pty == nullptr) {
    if (on_error) on_error("该会话有命令在运行，先中止再关闭");
    return false;
  }
  // **延迟到下一帧真做**：本函数可能是从 `Tabs` 的 `on_close` 回调里进来的，
  // 而关闭会让宿主把本元素拆掉（最后一个标签 → 面板收起）——
  // 那就等于“在子组件的回调里强拆自己”，回到调用方时 `this` 已失效。
  // 记下待办，让 `pump`（顶层调用）去执行；调用方只需知道“受理了”。
  pending_close_ = index;
  return true;
}

/// 真正执行关闭（由 `pump` 在安全的时机调；见 `close_session` 的说明）。
void Terminal::apply_pending_close() {
  if (!pending_close_.has_value()) return;
  const std::size_t index = *pending_close_;
  pending_close_.reset();
  if (index >= sessions_.size()) return;
  // **先算清“用户是不是关掉了最后一个”**：erase 之后就判不出了
  //（自动补的那个会让 `session_count()` 恒为 1）。宿主据此决定收不收面板：
  // 两个标签关一个 —— 不该收；关到没标签了 —— 才收。
  const bool was_last = sessions_.size() <= 1;
  TerminalSession& target = *sessions_[index];
  // 读线程要先停干净再放对象：
  // ① `request_stop()` 让循环跳出（即使 `read` 因故没返回）——
  // ② `terminate()` 关伪控制台 ⇒ `read` 返回 0（两个保险都要）。
  // 缺①时读线程只能靠 EOF 退出，而 EOF 依赖平台细节；缺②时子进程留在后台。
  if (target.reader.joinable()) target.reader.request_stop();
  if (target.pty != nullptr && target.pty->valid()) target.pty->terminate();
  if (target.reader.joinable()) target.reader.join();
  // ⚠ **`wait()` 不在这里调**。它要等子进程退出，而这是 **UI 线程**；
  // 对方卡一下就冻界面（实测：关最后一个会话时整个应用无响应）。
  // 子进程已由 `terminate` 杀死 + 系统回收；退出码对“已关闭的会话”无意义。
  // 真正退出码的读取在 `pump` 里（读线程自己调 `wait`）。

  sessions_.erase(sessions_.begin() + static_cast<std::ptrdiff_t>(index));
  if (sessions_.empty()) {
    // 不留空面板：补一个全新的。是否收起整个面板由宿主在 `on_session_close` 定
    //（它拿 `last` 参数判断）。**补的这个不自动起 shell**——面板马上要收起，
    // 白起一个进程；用户再打开时 `open_shell` 会补上。
    sessions_.push_back(std::make_unique<TerminalSession>(
        TerminalSession{.title = shell_label(shell_)}));
    active_ = 0;
  } else if (active_ >= sessions_.size()) {
    active_ = sessions_.size() - 1;
  } else if (active_ > index) {
    --active_;
  }
  mark_dirty();
  mark_layout_dirty();
  last_output_.clear();   // 会话被关：行模式文本缓存作废，防止下个会话漏刷新
  last_active_key_.clear();   // 标签同步缓存失效（关掉的那个要从标签栏消失）
  // ⚠⚠ **这一块之后绝对不能再碰 `this`**。
  //
  // 回调可能引发宿主重组，而重组会把**本元素整个拆掉**（关最后一个标签
  // ⇒ 面板收起 ⇒ 容器不再声明 `Terminal`）。实测的两种后果都踩到过：
  // 直接段错误 `0xC0000005`、以及 UI 线程死锁。
  //
  // 因此这里**最多发一个回调**，并且它必须是最后一步：
  // 若不变量（关掉的是最后一个）成立，就只发 `on_close_last_session`
  //（宿主据此收面板，不需要再知道"换成哪个标签"）。
  // 早先写成"先 `on_session_change` 再 `on_close_last_session`"——
  // 前者就会把 `this` 拆掉，后者成了纯 UAF。
  if (was_last && on_close_last_session) {
    on_close_last_session(true);
  } else if (on_session_close) {
    on_session_close(index);
  }
}

void Terminal::set_active_session(std::size_t index) {
  if (index >= sessions_.size() || index == active_) return;
  active_ = index;
  // 会话切换时清行模式的文本缓存：`last_output_` 是「上次写给 Text 的内容」，
  // 新会话内容若恰好与旧会话相同（如都为空），不清会漏刷新。
  last_output_.clear();
  last_active_key_.clear();   // 标签同步缓存失效（活动指示要跟到新标签）
  mark_dirty();
  mark_layout_dirty();   // PTY/行模式的子件可见性随活动会话变化
  if (on_session_change) on_session_change(index);
}

void Terminal::cycle_session(bool forward) {
  if (sessions_.size() <= 1) return;
  const std::size_t next = forward ? (active_ + 1) % sessions_.size()
                                   : (active_ + sessions_.size() - 1) % sessions_.size();
  set_active_session(next);
}

void Terminal::set_session_title(std::size_t index, std::string title) {
  TerminalSession* found = session(index);
  if (found == nullptr) return;
  found->title = std::move(title);
  // 标题变了要重画标签：直接作废 `last_labels_` 缓存，下一帧 `sync_tabs` 重建
  //（标签同步的变更检测靠它比对；这里只清一个下标会在增删后错位）。
  last_labels_.clear();
  mark_dirty();
}

auto Terminal::effective_cwd(std::size_t index) const -> std::string {
  const TerminalSession* found = session(index);
  if (found != nullptr && !found->cwd.empty()) return found->cwd;
  return cwd_default_;
}

// ════════════════════════════════════════════════════════════════════════════
// PTY 模式
// ════════════════════════════════════════════════════════════════════════════

void Terminal::start_pty(const std::shared_ptr<st::process::PtySession>& pty,
                         const std::shared_ptr<st::text::AnsiScreen>& screen,
                         const std::string& display) {
  TerminalSession& target = current();
  target.pty = pty;
  target.screen = screen;
  target.running = true;
  target.running_name = display;
  // 读线程：读字节 → 喂屏幕。**在 `pump` 里喂**（线程只往缓冲塞，
  // 界面状态只能主线程改——与行模式同一套分工）。
  //
  // 缓冲是**会话自己的**（捕裸 `this` + 目标会话在容器里的序号不行——重排会失效，
  // 所以直接捕 `TerminalSession*`：会话容器是 `unique_ptr` 持有，地址稳定
  //（见 `sessions_` 的注释），会话销毁前读线程必先 join（析构/关闭路径都保证了）。
  TerminalSession* sink = &target;
  target.reader = std::jthread([this, pty, screen, sink](std::stop_token stop) {
    std::vector<char> buffer(8192);
    for (;;) {
      if (stop.stop_requested()) break;
      const std::size_t got = pty->read(buffer.data(), buffer.size());
      if (got == 0) break;   // 读到 EOF／被 `terminate` 关掉（见 `PtySession::terminate`）
      {
        const std::scoped_lock guard(pending_mutex_);
        sink->pty_pending.emplace_back(std::string(buffer.data(), got));
      }
    }
    // ⚠ `wait()` **只在读到 EOF 时**叫：如果是因为 `stop_requested` 跳出，
    // 子进程可能还在（那是“丢掉这个会话”的路径，会话对象已要销毁）——
    // 那时不应再阻塞等进程（子进程由 `terminate` 负责杀）。
    if (!stop.stop_requested()) {
      const int code = pty->wait();
      const std::scoped_lock guard(pending_mutex_);
      sink->pty_exit_code = code;
      sink->pty_exited = true;
    }
    (void)screen;
  });
}

void Terminal::open_shell(st::process::PtySize size) {
  TerminalSession& target = current();
  if (target.pty != nullptr && target.pty->valid()) return;   // 已有一条
  if (!st::process::PtySession::supported()) {
    if (on_error) on_error("本机不支持伪终端（Windows 需要 10 1809+）");
    return;
  }
  if (size.cols <= 0) size.cols = pty_size_.cols;
  if (size.rows <= 0) size.rows = pty_size_.rows;
  pty_size_ = size;

  auto pty = std::make_shared<st::process::PtySession>();
  const std::vector<std::string> argv = shell_args_;
  pty->open(shell_, argv, effective_cwd(active_), size);
  if (!pty->valid()) {
    const std::string reason = pty->error();
    if (on_error) on_error(std::format("启动终端失败：{}", reason));
    return;
  }
  // 屏幕模型与 PTY 同尺寸（TUI 程序的排版按这个来）。
  auto screen = std::make_shared<st::text::AnsiScreen>(size.cols, size.rows);
  screen->set_cursor_shape(cursor_shape_);   // 宿主默认形状（程序可用 DECSCUSR 覆盖）
  start_pty(pty, screen, shell_label(shell_));
  if (on_busy_change) on_busy_change(true);
  mark_dirty();
  mark_layout_dirty();
}

void Terminal::attach_pty(std::shared_ptr<st::process::PtySession> pty) {
  if (pty == nullptr || !pty->valid()) return;
  auto screen = std::make_shared<st::text::AnsiScreen>(pty_size_.cols, pty_size_.rows);
  screen->set_cursor_shape(cursor_shape_);
  start_pty(pty, screen, shell_label(shell_));
  mark_dirty();
}

auto Terminal::pty_active() const -> bool {
  const TerminalSession& target = current();
  return target.pty != nullptr && target.pty->valid();
}

void Terminal::send_bytes(std::string_view bytes) {
  TerminalSession& target = current();
  if (target.pty == nullptr || !target.pty->valid() || bytes.empty()) return;
  // **发出字节 = 开始干活**（`busy()` 的前提）：真键盘敲的字节也算。
  //
  // 为何不只在 `send_line` 里置位：用户是真键盘一下下敲的（`input.key` 送单个
  // 字符），“是否发过命令”得从第一个字节就开始跟踪——否则一条敲回车发出去的
  // `sleep 30` 永远不会被看成忙（中止按钮不出现、运行面板不转）。
  target.command_issued = true;
  // PTY 写入可能部分成功；补齐剩余部分（否则长粘贴会丢尾巴）。
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const std::size_t written =
        target.pty->write(bytes.data() + offset, bytes.size() - offset);
    if (written == 0) break;
    offset += written;
  }
}

void Terminal::set_terminal_size(st::process::PtySize size) {
  if (size.cols <= 0 || size.rows <= 0) return;
  if (size.cols == pty_size_.cols && size.rows == pty_size_.rows) return;
  pty_size_ = size;
  for (auto& session : sessions_) {
    if (session == nullptr || session->pty == nullptr) continue;
    session->pty->resize(size);
    if (session->screen != nullptr) {
      session->screen->resize(size.cols, size.rows);
      // ⚠ **把 resize 产生的整屏脏标记当场消费掉**（只留一次整块上报）。
      //
      // `AnsiScreen::resize` 会 `mark_all_dirty()`；而 `pump` 只在**有新字节到达**时
      // 才 `take_dirty_rows()`。不在这里清掉的话，那批行会一直积在屏幕里，
      // 等到用户下一次敲键时才连同那一个字符一起报上来——
      // 于是“一次按键”变成了整屏重绘（正是本文件要修的那个现象）。
      (void)session->screen->take_dirty_rows();
      session->damage_rows.clear();
    }
  }
  mark_dirty();
}

// ════════════════════════════════════════════════════════════════════════════
// 行模式
// ════════════════════════════════════════════════════════════════════════════

void Terminal::set_channel_factory(st::exec::ChannelFactory factory) {
  factory_ = std::move(factory);
}

void Terminal::set_shell(std::string program, std::vector<std::string> args) {
  if (!program.empty()) shell_ = std::move(program);
  shell_args_ = std::move(args);
  spec_.program = shell_;
  spec_.args = shell_args_;
}

void Terminal::set_working_directory(std::string dir) {
  // **值未变不标脏**（2026-10-29 修“鼠标一动 CPU 拉满”）：gbcode 每帧重组
  // 都会重设一遍 cwd——无条件 mark_dirty 让终端（占视口 30%）每帧报
  // 损坏区，与编辑器合并后恒超 55% 阈值退化成整帧+整窗上屏。
  if (cwd_default_ == dir) return;
  cwd_default_ = std::move(dir);
  mark_dirty();
}

auto Terminal::working_directory() const -> std::string { return cwd_default_; }

void Terminal::append_to(std::size_t index, std::string line) {
  TerminalSession* target = session(index);
  if (target == nullptr) return;
  if (!line.empty() && line.back() != '\n') line.push_back('\n');
  auto& chunks = target->chunks;
  chunks.push_back(std::move(line));
  std::size_t lines = 0;
  for (const auto& chunk : chunks) {
    lines += static_cast<std::size_t>(std::count(chunk.begin(), chunk.end(), '\n'));
  }
  while (lines > kMaxLines && !chunks.empty()) {
    lines -= static_cast<std::size_t>(
        std::count(chunks.front().begin(), chunks.front().end(), '\n'));
    chunks.erase(chunks.begin());
  }
  mark_dirty();
}

void Terminal::append(std::string line) { append_to(active_, std::move(line)); }

auto Terminal::session_text(std::size_t index) const -> std::string {
  const TerminalSession* target = session(index);
  if (target == nullptr) return {};
  // PTY 模式：屏幕内容（含回看？不含——回看是历史，屏幕是"现在"）。
  if (target->screen != nullptr) return target->screen->plain_text();
  std::string out;
  for (const auto& chunk : target->chunks) out += chunk;
  if (target->running && !target->running_name.empty()) {
    out += std::format("· {} 运行中…\n", target->running_name);
  }
  return out;
}

auto Terminal::line_count(std::size_t index) const -> std::size_t {
  const TerminalSession* target = session(index);
  if (target == nullptr) return 0;
  if (target->screen != nullptr) return static_cast<std::size_t>(target->screen->rows());
  std::size_t lines = 0;
  for (const auto& chunk : target->chunks) {
    lines += static_cast<std::size_t>(std::count(chunk.begin(), chunk.end(), '\n'));
  }
  return lines;
}

void Terminal::clear() {
  TerminalSession& target = current();
  if (target.screen != nullptr) {
    // 用**屏幕的**清屏语义（`\e[2J\e[H`），而不是自己清字符串——
    // 这样回看缓冲、样式、光标都按终端规范被正确处理。
    target.screen->feed("\x1b[2J\x1b[H");
  }
  target.chunks.clear();
  target.user_scrolled = false;
  mark_dirty();
}

/// PTY 会话“命令是否在跑”的判定（**框架唯一一处**，`busy()` 与 `running_name` 共用）。
///
/// 为什么要启发式：真终端里“命令跑完了没有”只有 shell 自己知道（它没义务告诉外界），
/// 组件能看到的只有屏幕。两条信号组合后足够稳：
/// - **提示符回显**：无论 bash 的 `$ ` / PowerShell 的 `PS C:\…> ` / zsh 的 `❯ `，
///   提示符都出现在一行**末尾**。发出命令后“末尾行以提示符结尾”≈ 命令已跑完。
///   交互式程序（top/vim）占屏时末行不是提示符，于是仍判忙——正是想要的。
/// - **安静期**：命令刚发出、回显还没到时屏幕上仍是上一条提示符，单看提示符会立即
///   判“已结束”；所以要求“最近一次输出距今 ≥ `kQuietMs`”才行。
///
/// 与旧的 `running` 的区别（实测）：后者在 PTY 下只在**进程退出**时才清，shell
/// 活着期间恒真——宿主侧 `!any_busy()` 的延迟动作永不落地，侧栏「运行」面板永远
/// 转圈显示「终端忙」。
[[nodiscard]] static auto pty_command_running(const TerminalSession& session, std::int64_t now_ms)
    -> bool {
  constexpr std::int64_t kQuietMs = 180;
  if (!session.command_issued) return false;
  if (session.screen == nullptr) return false;
  if (session.last_output_ms <= 0) return true;   // 发过命令却从未有输出：还在跑
  if (now_ms - session.last_output_ms < kQuietMs) return true;   // 还在刷 → 忙
  // 安静了：看最后一条**非空**行是不是提示符。
  for (int row = session.screen->rows() - 1; row >= 0; --row) {
    std::string line = session.screen->row_text(row);
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.pop_back();
    if (line.empty()) continue;
    const char tail = line.back();
    const bool prompt = tail == '>' || tail == '$' || tail == '#' || tail == '%' ||
                        line.ends_with("❯") || line.ends_with("→");
    return !prompt;
  }
  return true;   // 屏幕全空（清屏后）：保守判忙
}

auto Terminal::busy() const -> bool {
  // **语义：“命令在跑”，不是“shell 活着”**（见 `pty_command_running`）。
  //
  // 行模式下 `running` 就是作业在跑，直接用；PTY 下用屏幕/安静期启发式。
  const TerminalSession& target = current();
  if (target.pty == nullptr) return target.running;
  return pty_command_running(target, st::time::now_ms());
}

auto Terminal::idle_ms(std::int64_t now_ms) const -> std::int64_t {
  // 取所有会话里**最新**的一次输出：只要还有一条在刷，就不算安静。
  // 没有任何输出过时返回一个很大的值（视为早已安静）。
  std::int64_t newest = 0;
  for (const auto& session : sessions_) {
    if (session == nullptr) continue;
    newest = std::max(newest, session->last_output_ms);
  }
  if (newest <= 0) return 60000;   // 从未有输出：当作已安静（不阻塞宿主）
  return now_ms > newest ? now_ms - newest : 0;
}

auto Terminal::any_busy() const -> bool {
  // 与 `busy()` 同语义（“命令在跑”），逐会话汇总。
  //
  // 为何不能继续用 `session->running`：PTY 下那是“shell 活着”（恒真），
  // 使宿主所有 `!any_busy()` 的延迟动作永不生效（实测）。
  const std::int64_t now_ms = st::time::now_ms();
  return std::any_of(sessions_.begin(), sessions_.end(),
                     [now_ms](const std::unique_ptr<TerminalSession>& session) {
                       if (session == nullptr) return false;
                       if (session->pty == nullptr) return session->running;   // 行模式作业
                       return pty_command_running(*session, now_ms);
                     });
}

void Terminal::run_program(std::string program, std::vector<std::string> args,
                           std::string display) {
  if (current().running) {
    append_to(active_, std::format("[跳过] “{}”还在跑（先中止）", current().running_name));
    return;
  }
  append_to(active_, "❯ " + display);
  spec_.program = std::move(program);
  spec_.args = std::move(args);
  spec_.cwd = effective_cwd(active_);
  spec_.command.clear();
  const st::exec::ChannelFactory& factory = factory_ ? factory_ : default_factory();
  job_session_ = active_;
  auto channel = factory(spec_);
  if (channel == nullptr) {
    append_to(job_session_,
              std::format("[启动失败] 没有可用的通道（kind=\"{}\"）", spec_.kind));
    return;
  }
  channel->open(spec_);
  if (!channel->valid()) {
    append_to(job_session_, std::format("[启动失败] {}：{}", display, channel->error()));
    return;
  }
  channel_ = std::move(channel);
  sessions_[job_session_]->running = true;
  sessions_[job_session_]->running_name = display;
  stop_requested_.store(false);
  if (on_busy_change) on_busy_change(true);
  reader_ = std::jthread([this](std::stop_token stop) {
    std::string line;
    while (channel_ != nullptr && channel_->read_line(line)) {
      if (stop.stop_requested() || stop_requested_.load()) break;
      const std::scoped_lock guard(pending_mutex_);
      pending_.push_back(line);
    }
    const int code = channel_ != nullptr ? channel_->finish() : -1;
    const std::scoped_lock guard(pending_mutex_);
    job_finished_ = true;
    job_code_ = code;
  });
}

void Terminal::run(std::string command) {
  const std::string trimmed = std::string(st::trim(command));
  if (trimmed.empty()) return;
  // PTY 模式：字符串只是**输入**——原样送给 shell（回车要一起给）。
  if (pty_active()) {
    send_bytes(trimmed + "\r");
    return;
  }
  auto& history = current().history;
  if (history.empty() || history.back() != trimmed) history.push_back(trimmed);
  append_to(active_, "❯ " + trimmed);
  if (before_run) {
    if (std::string reason = before_run(trimmed); !reason.empty()) {
      append_to(active_, "[拒绝] " + reason);
      return;
    }
  }
  if (current().running) {
    append_to(active_, std::format("[跳过] “{}”还在跑（先中止）", current().running_name));
    return;
  }
  spec_.program = shell_;
  spec_.args = shell_args_;
  spec_.cwd = effective_cwd(active_);
  spec_.command = trimmed;
  const st::exec::ChannelFactory& factory = factory_ ? factory_ : default_factory();
  job_session_ = active_;
  auto channel = factory(spec_);
  if (channel == nullptr) {
    append_to(job_session_,
              std::format("[启动失败] 没有可用的通道（kind=\"{}\"）", spec_.kind));
    if (on_error) on_error("没有可用的通道");
    return;
  }
  channel->open(spec_);
  if (!channel->valid()) {
    append_to(job_session_, std::format("[启动失败] {}：{}", trimmed, channel->error()));
    if (on_error) on_error(std::format("启动失败：{}", channel->error()));
    return;
  }
  channel_ = std::move(channel);
  sessions_[job_session_]->running = true;
  sessions_[job_session_]->running_name = trimmed;
  stop_requested_.store(false);
  if (on_busy_change) on_busy_change(true);
  reader_ = std::jthread([this](std::stop_token stop) {
    std::string line;
    while (channel_ != nullptr && channel_->read_line(line)) {
      if (stop.stop_requested() || stop_requested_.load()) break;
      const std::scoped_lock guard(pending_mutex_);
      pending_.push_back(line);
    }
    const int code = channel_ != nullptr ? channel_->finish() : -1;
    const std::scoped_lock guard(pending_mutex_);
    job_finished_ = true;
    job_code_ = code;
  });
}

void Terminal::paste_clipboard() {
  // 剪贴板是**平台**能力：经 `HostFocus` 窄接口取（实现在 UiRoot→backend）。
  // 没宿主/没内容时静默——粘贴是锦上添花，不该在这里报错抓注意力。
  if (host() == nullptr) return;
  std::string text = host()->host_clipboard_text();
  if (text.empty()) return;
  // CRLF/LF 归一为 CR：shell 的行 delimiter 是 `\r`（回车键发的就是它）。
  std::string normalized;
  normalized.reserve(text.size());
  for (std::size_t at = 0; at < text.size(); ++at) {
    if (text[at] == '\r') {
      if (at + 1 < text.size() && text[at + 1] == '\n') ++at;   // CRLF → CR
      normalized.push_back('\r');
      continue;
    }
    if (text[at] == '\n') {
      normalized.push_back('\r');
      continue;
    }
    normalized.push_back(text[at]);
  }
  send_bytes(normalized);
}

auto Terminal::grid_line_count() const -> int {
  const TerminalSession& target = current();
  if (target.screen == nullptr) return 0;
  return static_cast<int>(target.screen->scrollback_count()) + target.screen->rows();
}

auto Terminal::grid_line_text(int line) const -> std::string {
  const TerminalSession& target = current();
  if (target.screen == nullptr) return {};
  const st::text::AnsiScreen& screen = *target.screen;
  const int sb_total = static_cast<int>(screen.scrollback_count());
  if (line < 0 || line >= sb_total + screen.rows()) return {};
  std::string text;
  if (line < sb_total) {
    text = screen.scrollback_line(static_cast<std::size_t>(line));
  } else {
    // 屏幕行：逐格拼接（宽字符占两列——`continuation` 格跳过，避免重复）。
    const int row = line - sb_total;
    for (int col = 0; col < screen.cols();) {
      const st::text::AnsiCell& cell = screen.cell(row, col);
      if (cell.continuation) {   // 宽字符的右半格：内容已在左半格写入
        ++col;
        continue;
      }
      if (cell.ch != 0) utf8_append(cell.ch, text);
      col += st::text::cell_width(cell.ch);
    }
  }
  // 行尾空白裁掉（终端行用空格填满，不裁会把大量空格拷进剪贴板——
  // 这是终端复制的通行行为）。
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.pop_back();
  return text;
}

auto Terminal::selection_ordered() const -> std::pair<GridCaret, GridCaret> {
  if (!selection_.has_value()) return {GridCaret{}, GridCaret{}};
  return *selection_;
}

auto Terminal::caret_at(const RenderContext& context, math::Point point) const -> GridCaret {
  const TerminalSession& target = current();
  if (target.screen == nullptr) return GridCaret{};
  const st::text::AnsiScreen& screen = *target.screen;
  const TextPort& port = components_internal::text_port_of(context);
  const float font = base_font_size_ * font_scale_;
  const float cell_w = measured_cell_width_ > 0.0f
      ? measured_cell_width_
      : port.measure_width("M", font, text::FontRole::Monospace);
  const float line_h = measured_line_height_ > 0.0f ? measured_line_height_ : port.line_height(font);
  const float origin_x = output_rect_.x + kOutputInset;
  const float origin_y = output_rect_.y + kOutputInset;
  // 与 `paint_content` 同一份几何（`sb_first` 是回看区起点）。
  const int sb_total = static_cast<int>(screen.scrollback_count());
  const int sb_offset = std::clamp(target.scrollback_offset, 0, sb_total);
  const int sb_first = sb_total - sb_offset;

  // 行：视口行 → 绝对行号。
  const float local_y = point.y - origin_y;
  const int view_row = cell_w > 0.0f ? static_cast<int>(std::floor(local_y / std::max(line_h, 1.0f))) : 0;
  int line = view_row + sb_first;
  const int last = grid_line_count() - 1;
  line = std::clamp(line, 0, std::max(last, 0));

  // 列：按格宽取最近的格边界（等宽网格下就是四舍五入）。
  const float local_x = point.x - origin_x;
  int column = cell_w > 0.0f ? static_cast<int>(std::lround(local_x / cell_w)) : 0;
  column = std::clamp(column, 0, std::max(screen.cols(), 0));
  return GridCaret{line, column};
}

void Terminal::select_all() {
  const int count = grid_line_count();
  if (count <= 0) {
    selection_.reset();
    return;
  }
  const TerminalSession& target = current();
  const int last_column = target.screen != nullptr ? target.screen->cols() : 0;
  selection_ = std::make_pair(GridCaret{0, 0}, GridCaret{count - 1, last_column});
}

void Terminal::paint_selection_layer(const RenderContext& context, raster::Surface& canvas,
                                     math::Point origin, float cell_w, float line_h, int sb_first,
                                     int sb_total) const {
  (void)context;
  (void)sb_total;
  if (!selection_.has_value() || cell_w <= 0.0f) return;
  const auto [begin, end] = *selection_;
  const TerminalSession& target = current();
  if (target.screen == nullptr) return;
  const int columns = target.screen->cols();
  // ⚠ `origin` 传入的已是 `{output_rect_.x + 4, output_rect_.y + 4}`（与 `paint_content`
  //  里画文本用的同一个 `origin_x/origin_y`）。**不能再加一次 4**——那是
  //  “padding 加两次”，表现为高亮整体右移下移几像素、与字形错开（实测：
  //  vision 复核报“高亮位于文字下半部分”）。
  const float base_x = origin.x;
  const float base_y = origin.y;
  const math::Color color = context.theme.colors().selection;
  for (int line = begin.line; line <= end.line; ++line) {
    // 视口行 = 绝对行号 - sb_first；不在可见区就跳过。
    const int view_row = line - sb_first;
    if (view_row < 0) continue;
    const float y = base_y + static_cast<float>(view_row) * line_h;
    if (y + line_h < output_rect_.y || y > output_rect_.bottom()) continue;
    const int from = line == begin.line ? begin.column : 0;
    const int to = line == end.line ? end.column : columns;
    const int lo = std::clamp(std::min(from, to), 0, columns);
    const int hi = std::clamp(std::max(from, to), 0, columns);
    // 高亮块的**垂直范围**：与文本**同行同高**（`y` 是 `paint_content` 里画文本用的
    // origin.y，字形就从它起——见那里的注释“不要加 ascent”）。
    //
    // 两条错路（都实测走过）：
    //   ① `y + (line_h - font)/2`（行框居中）：字形靠行框上方，高亮偏下；
    //   ② `y + ascent`（把 ascent 当“字形上缘偏移”）：origin 本就是行顶，
    //      再位移一个 ascent 直接把高亮推到行底（像素测量：文字在 y≈18~33，
    //      高亮在 y≈36~44）。
    // 正解是**不位移**：高亮与字形共用同一个起点，高度取行高。
    const float band_y = y;
    const float band_h = line_h;
    if (hi <= lo) {
      // 整行选中时若未到行尾，仍画到列 0 处的一点（让“空行也被选中”可见）。
      if (from == to) continue;
      const math::Rect mark{base_x + static_cast<float>(lo) * cell_w, band_y, cell_w * 0.5f, band_h};
      canvas.fill_rect(mark, raster::Paint::solid(color));
      continue;
    }
    const math::Rect band{base_x + static_cast<float>(lo) * cell_w, band_y,
                          static_cast<float>(hi - lo) * cell_w, band_h};
    canvas.fill_rect(band, raster::Paint::solid(color));
  }
}

auto Terminal::selected_text() const -> std::string {
  const TerminalSession& target = current();
  // 无选区：保持**旧语义**（回整屏纯文本）——宿主可能依赖它做「复制屏幕」，
  // 并且这条路径也是「Ctrl+C 无选择时拷全屏」的兑底。
  if (!selection_.has_value()) {
    return target.screen != nullptr ? target.screen->plain_text() : std::string{};
  }
  const auto [begin, end] = *selection_;
  std::string out;
  for (int line = begin.line; line <= end.line; ++line) {
    const std::string text = grid_line_text(line);
    const int from = line == begin.line ? begin.column : 0;
    const int to = line == end.line ? end.column : std::numeric_limits<int>::max();
    if (line > begin.line) out += '\n';
    if (to <= 0 && line == end.line) continue;   // 末行选到行首之前：该行不贡献内容
    // 列 → 字节偏移：逐码点累加显示列宽（CJK 占 2 列）。
    std::size_t byte_begin = text.size();
    std::size_t byte_end = text.size();
    int column = 0;
    const std::size_t count = st::utf8_length(text);
    for (std::size_t i = 0; i <= count; ++i) {
      if (column <= from) byte_begin = st::utf8_offset(text, i);
      if (column <= to) byte_end = st::utf8_offset(text, i);
      if (i == count) break;
      const char32_t ch = st::utf8_decode(st::utf8_slice(text, i, 1)).front();
      column += st::text::cell_width(ch);
    }
    if (byte_end > byte_begin) {
      out += text.substr(byte_begin, byte_end - byte_begin);
    }
  }
  return out;
}

void Terminal::send_stop() {
  TerminalSession& target = current();
  if (target.pty != nullptr && target.pty->valid()) {
    // **PTY 模式：中断当前命令，而不是杀 shell**。
    //
    // 这是真终端里“中止”的语义：当前命令停掉、shell 自己活着（接着给你提示符）。
    // 杀 shell（`terminate`）会把整个会话弄没：用户想着“停一下这条”，
    // 结果终端直接死了、得重新开一个（实测踩到）。真要把整条会话关掉，
    // 那是 `close_session` 的事。
    //
    // 为何不直接在这里写 `0x03`：那在 POSIX 上是正确的，但在 **Windows 的
    // ConPTY 里完全不起作用**（实测：命令照常跑、shell 也不回提示符）。
    // 投递手段的平台差异封装在 `PtySession::interrupt_foreground()` 里，
    // 那一层已实测两边都能真的停掉命令。
    (void)target.pty->interrupt_foreground();
    return;
  }
  if (!target.running) {
    if (on_error) on_error("没有正在运行的命令");
    return;
  }
  stop_requested_.store(true);
  if (channel_ != nullptr) channel_->terminate();
}

void Terminal::finish_session(TerminalSession& session) {
  if (session.pty != nullptr && session.pty->valid()) session.pty->terminate();
  if (session.reader.joinable()) session.reader.join();
  if (session.pty != nullptr) (void)session.pty->wait();
  session.running = false;
  session.running_name.clear();
  if (!any_busy() && on_busy_change) on_busy_change(false);
}

// ════════════════════════════════════════════════════════════════════════════
// 每帧
// ════════════════════════════════════════════════════════════════════════════

void Terminal::pump() {
  // ⓪ 先处理“上一帧受理的关闭”。
  //
  // ⚠ **必须立即返回**：`apply_pending_close` 会发 `on_close_last_session`，
  // 宿主可能据此**把本元素整个拆掉**（关最后一个标签 ⇒ 面板收起）。
  // 那之后再碰 `this` 就是 use-after-free——实测表现为直接段错误
  //（`0xC0000005`，进程当场退出）。所以这里用了“处理完就走”。
  if (pending_close_.has_value()) {
    apply_pending_close();
    return;
  }

  // ① PTY 字节 → 屏幕（**逐会话各自喂**——缓冲按会话分，多标签不串台）。
  bool any_pty_data = false;
  // **本帧是否真的看过脏行**：没看过（没有字节）而下面又整块上报，是正确的。
  // 看过就按行报——哪怕行集为空（那说明屏幕真没变）。
  bool dirty_rows_scanned = false;
  {
    std::vector<std::pair<TerminalSession*, std::vector<std::string>>> ready;
    {
      const std::scoped_lock guard(pending_mutex_);
      for (auto& session : sessions_) {
        if (session == nullptr || session->pty_pending.empty()) continue;
        ready.emplace_back(session.get(), std::move(session->pty_pending));
        session->pty_pending.clear();
      }
    }
    for (auto& [target, chunks] : ready) {
      if (target->screen == nullptr) continue;
      // 贴底跟随：没往上翻时新内容到达即回到底部。
      if (!target->user_scrolled && target->scrollback_offset != 0) target->scrollback_offset = 0;
      for (const auto& chunk : chunks) target->screen->feed(chunk);
      // 标题变化（`OSC 0/2`）：shell 会设成"当前命令/目录"，标签跟着变更好用。
      // ⚠ 归属修正：标题属于**这个会话**，用它在容器里的真实序号——
      // 旧实现硬发 `active_`，后台会话改标题会把前台标签改掉（串台另一型）。
      //
      // ⚠ **不能直接把 OSC 标题当标签**（实测）：Windows PowerShell 7 一启动就发
      // `OSC 0;C:\Program Files\WindowsApps\Microsoft.PowerShell_7.6.7.0_x64__…\pwsh.exe`
      // ——整整一条路径把标签栏撑满，用户看不到这个标签叫什么。所以经 `tab_label`
      // 归一（去目录、去 `.exe`），与默认标题 `shell_label` 同一口径。
      const std::string raw_title = target->screen->title();
      const std::string title = raw_title.empty() ? raw_title : tab_label(raw_title);
      if (!title.empty() && title != target->title && on_title_change) {
        std::size_t index = sessions_.size();
        for (std::size_t at = 0; at < sessions_.size(); ++at) {
          if (sessions_[at].get() == target) { index = at; break; }
        }
        if (index < sessions_.size()) on_title_change(index, title);
      }
      any_pty_data = true;
      // 最近一次输出时间（`idle_ms` 的输入）——每喂一次字节就刷新。
      target->last_output_ms = st::time::now_ms();
      // **按行取走变动行**：屏幕模型自己就维护了「哪些行变过」
      //（`AnsiScreen::set_dirty`），这里把它转成像素矩形。
      //
      // ❗ 不取走就会累积：下次输出会把上一次的行一起报进来（损坏区只大不小）。
      // 后台会话的行不在本元素可见区，取走后直接丢。
      const auto rows = target->screen->take_dirty_rows();
      dirty_rows_scanned = true;
      if (target == &current()) {
        target->damage_rows.insert(target->damage_rows.end(), rows.begin(), rows.end());
      }
    }
  }
  if (any_pty_data) {
    // **按行上报，不整块报**：终端占视口 30%（gbcode 底部面板），一次按键回显
    // 只改一行。整块 `bounds` 上报会与其它元素的损坏区合并后恒超 55% 阀值，
    // 退化成每敲一个字整帧重绘（实测 paint 28.7ms / painted_elements 51，
    // 而按行上报时 15ms / 41）。
    TerminalSession& front = current();
    if (!dirty_rows_scanned || front.screen == nullptr) {
      // 这一帧没走到「取脏行」（无新字节/屏幕刚建好）→ 整块兼底，正确性优先。
      // ❗ 不能因为 `damage_rows` 为空就整块报：那会把「屏幕真的没变」也变成整屏重绘。
      mark_dirty();
    } else if (!front.damage_rows.empty()) {
      // 行号可能超出屏幕（刚 resize 过的旧行）：夹到屏内，否则会报出一条
      // 画在输出区外面的带子（高度仍然对不上屏）。
      const int rows = front.screen->rows();
      for (const int row : front.damage_rows) {
        if (row >= 0 && row < rows) record_damage_rect(output_row_band(row));
      }
      front.damage_rows.clear();
      // 光标可能刚跳行：把光标所在行也带上（旧行的光标块没人报就抹不掉）。
      if (const int caret_row = front.screen->cursor_row(); caret_row >= 0 && caret_row < rows) {
        record_damage_rect(output_row_band(caret_row));
      }
    }  }
  // ② PTY 退出收尾（逐会话；只收**已退出**的那些）。
  std::vector<std::pair<TerminalSession*, int>> finished;
  {
    const std::scoped_lock guard(pending_mutex_);
    for (auto& session : sessions_) {
      if (session == nullptr || !session->pty_exited) continue;
      finished.emplace_back(session.get(), session->pty_exit_code);
      session->pty_exited = false;
    }
  }
  for (auto& [target, exit_code] : finished) {
    if (target->reader.joinable()) target->reader.join();
    target->exit_code = exit_code;
    target->running = false;
    // 找回它在容器里的序号（行模式滚回追加用）。
    std::size_t index = sessions_.size();
    for (std::size_t at = 0; at < sessions_.size(); ++at) {
      if (sessions_[at].get() == target) { index = at; break; }
    }
    if (index < sessions_.size()) {
      append_to(index, std::format("[退出码 {}] {}", exit_code,
                                  target->running_name.empty() ? std::string("shell")
                                                               : target->running_name));
    }
    target->running_name.clear();
    mark_dirty();
  }
  if (!finished.empty() && !any_busy() && on_busy_change) on_busy_change(false);

  // ③ 行模式作业回流（与之前同一套：作业归属发起它的会话）。
  const std::size_t job = job_session_;
  if (job >= sessions_.size() || !sessions_[job]->running) {
    if (job < sessions_.size() && sessions_[job]->pty == nullptr) {
      const std::scoped_lock guard(pending_mutex_);
      pending_.clear();
    }
    return;
  }
  std::vector<std::string> ready;
  bool job_done = false;
  int code = 0;
  {
    const std::scoped_lock guard(pending_mutex_);
    ready.swap(pending_);
    job_done = job_finished_;
    code = job_code_;
  }
  if (job_done && reader_.joinable()) reader_.join();
  for (auto& line : ready) append_to(job, std::move(line));
  if (!job_done) return;
  append_to(job, std::format("[退出码 {}] {}（中止={}）", code, job_name_, stop_requested_.load()));
  sessions_[job]->running = false;
  sessions_[job]->running_name.clear();
  stop_requested_.store(false);
  job_finished_ = false;
  channel_.reset();
  if (!any_busy() && on_busy_change) on_busy_change(false);
  mark_dirty();
}

// ════════════════════════════════════════════════════════════════════════════
// 外观
// ════════════════════════════════════════════════════════════════════════════

void Terminal::set_monospace(bool value) {
  if (monospace_ == value) return;
  monospace_ = value;
  mark_dirty();
  mark_layout_dirty();
}

void Terminal::set_font_scale(float scale) {
  const float next = std::clamp(scale, 0.5f, 3.0f);
  if (next == font_scale_) return;
  font_scale_ = next;
  mark_dirty();
  mark_layout_dirty();
}

void Terminal::set_tabs_inset_x(float inset) noexcept {
  const float next = inset > 0.0f ? inset : 0.0f;
  if (next == tabs_inset_x_) return;
  tabs_inset_x_ = next;
  mark_layout_dirty();
  mark_dirty();
}

void Terminal::set_add_button_visible(bool value) noexcept {
  add_button_visible_ = value;
  if (tabs_ != nullptr) tabs_->set_show_add_button(value);
}

[[nodiscard]] auto Terminal::add_button_visible() const noexcept -> bool {
  return add_button_visible_;
}

auto Terminal::add_header_action(std::string icon, std::string tooltip,
                                 std::function<void()> on_click, bool enabled) -> std::size_t {
  ensure_children();
  const std::size_t slot = tabs_->add_trailing_button(std::move(icon), std::move(tooltip),
                                                       std::move(on_click), enabled);
  // 宿主自挂的钮排在内置钮之后（更靠左）——内置的清屏/中止/收起是面板身份的一部分。
  return slot;
}

void Terminal::set_header_action_enabled(std::size_t slot, bool enabled) {
  if (tabs_ != nullptr) tabs_->set_trailing_enabled(slot, enabled);
}

[[nodiscard]] auto Terminal::header_action_rect(std::size_t slot) const -> math::Rect {
  return tabs_ != nullptr ? tabs_->trailing_rect(slot) : math::Rect{};
}

void Terminal::sync_header_actions() {
  // 内置三钮的动态集合（每帧幂等比对，不靠标记）：清屏常驻；"中止"在
  // 当前会话忙时（PTY 模式下 busy = shell 活着，是常态——中止发送 Ctrl+C
  // 中断当前命令，不杀 shell）；"收起"在宿主装了 `on_request_collapse` 时。
  // 期望态与实际不一致才重建（钮少，比较成本可忽）。
  if (tabs_ == nullptr) return;
  const bool want_stop = busy();
  const bool want_collapse = static_cast<bool>(on_request_collapse);
  const bool have_stop = stop_slot_ >= 0;
  const bool have_collapse = collapse_slot_ >= 0;
  if (want_stop == have_stop && want_collapse == have_collapse) return;
  tabs_->clear_trailing_buttons();
  stop_slot_ = -1;
  collapse_slot_ = -1;
  // 清屏（常驻）。
  //
  // 图标用 `eraser` 而不是 `trash`：终端里“清空屏幕”不是“删除”，
  // 垃圾桶会让人以为“丢掉历史/清掉内容”（且与右侧收起/关闭挨着，容易误点）。
  // IDEA / VSCode 的终端清屏也是“擦拭屏”语义而非删除。
  (void)tabs_->add_trailing_button("eraser", "清屏", [this] { clear(); });
  // 中止（忙时）。`square` 是“停止”的通行图形（媒体播放器的 stop）。
  if (want_stop) {
    stop_slot_ = static_cast<int>(tabs_->add_trailing_button(
        "square", "中止（Ctrl+C）", [this] { send_stop(); }));
  }
  // 收起（宿主装了回调才有）。
  //
  // 图标用 `arrow-down` 而不是 `close`：`close` 与标签上的关闭 × 同形，
  // 用户分不清“关掉这个终端”与“收起整个面板”（实测会被当成关标签）。
  // 也不用 `chevron-down`：它的路径在 24 网格里只占 6 单位高（0.25），
  // 20px 盒里实际只画出 ~7px 高——与旁边 12px/13px 的橡皮擦、+ 并排时
  // 明显“矮一截”（用户报“大大小小不统一”）。`arrow-down` 占 15 单位（0.63），
  // 与其它图标同一视觉重量，且“向下”就是收起方向。
  if (want_collapse) {
    collapse_slot_ = static_cast<int>(tabs_->add_trailing_button(
        "arrow-down", "收起面板", [this] {
          if (on_request_collapse) on_request_collapse();
        }));
  }
}

void Terminal::apply_theme(const Theme& theme) {
  const Metrics& metrics = theme.metrics();
  style_.background = math::Color{0, 0, 0, 0};
  style_.color = theme.colors().text;
  style_.font_size = metrics.font_base;
  base_font_size_ = metrics.font_base;
  // 单元格尺寸：等宽字体下"一列"的宽度。用它把**列数**换算成像素，
  // 屏幕才能按真实几何渲染（而不是让文本自己流式排）。
  cell_width_ = metrics.font_base * 0.6f;
  line_height_ = metrics.font_base * 1.35f;
  if (tabs_ != nullptr) tabs_->apply_theme(theme);
  if (view_ != nullptr) view_->apply_theme(theme);
  if (text_out_ != nullptr) text_out_->apply_theme(theme);
}

// ════════════════════════════════════════════════════════════════════════════
// 渲染
// ════════════════════════════════════════════════════════════════════════════

void Terminal::ensure_children() {
  if (tabs_ != nullptr) return;
  tabs_ = dynamic_cast<Tabs*>(add_child(std::make_unique<Tabs>()));
  tabs_->set_id("terminal-tabs");
  tabs_->on_change = [this](std::size_t index) { set_active_session(index); };
  tabs_->on_close = [this](std::size_t index) { (void)close_session(index); };
  // 「+」新建（`Tabs` 的通用能力）：默认直接建会话，宿主可用 `on_session_add` 换掉。
  tabs_->set_show_add_button(true);
  tabs_->on_add = [this] {
    if (on_session_add) {
      on_session_add();
    } else {
      add_session();
    }
  };
  // 输出区：
  //
  // * **PTY 模式不用子件**——屏幕必须由本元素**逐格自绘**（颜色、反显、光标
  //   都是逐格的事实）。套一个 `Text` 子件会出真 bug：子件在父的自绘**之后**
  //   重绘，把单色的纯文本盖在上面，于是"颜色全丢了"（实测：整片输出只剩
  //   主题文字色，ANSI 白解析了）。
  // * **行模式**才要子件：那是纯文本滚回，交给 `ScrollView` + `Text` 最省事。
  view_ = dynamic_cast<ScrollView*>(add_child(std::make_unique<ScrollView>()));
  view_->set_id("terminal-scroll");
  view_->set_follow_end(true);
  view_->set_on_scroll([this](float) {
    current().user_scrolled = view_ != nullptr && !view_->at_end();
  });
  text_out_ = dynamic_cast<Text*>(view_->add_child(std::make_unique<Text>()));
  text_out_->set_id("terminal-output");
  text_out_->set_multiline(true);
  // 回看滚动条（PTY 模式）：复用 `ScrollBar`——拖拽/点击轨道/滑块几何都是
  // 既有组件的事，这里只做「回看偏移 ↔ 滚动偏移」的换算（同一状态，两个视图）。
  scroll_bar_ = dynamic_cast<ScrollBar*>(add_child(std::make_unique<ScrollBar>()));
  scroll_bar_->set_id("terminal-scrollbar");
  scroll_bar_->set_on_scroll([this](float offset) {
    // 滚动条的偏移语义：从**内容顶**往下量；回看偏移是**从底部往上翻**。
    // 换算：scrollback_offset = max_offset - offset（两者都在各自的最大值内）。
    TerminalSession& target = current();
    if (target.screen == nullptr) return;
    const float line_h = measured_line_height_ > 0.0f ? measured_line_height_
                                                     : line_height_ * font_scale_;
    if (line_h <= 0.0f) return;
    const int total = static_cast<int>(target.screen->scrollback_count());
    const int max_off = scroll_bar_ != nullptr
        ? static_cast<int>(scroll_bar_->max_offset() / line_h + 0.5f) : 0;
    int next = total - static_cast<int>(offset / line_h + 0.5f);
    next = std::clamp(next, 0, total);
    if (next != target.scrollback_offset) {
      target.scrollback_offset = next;
      target.user_scrolled = next > 0;
      mark_dirty();
    }
    (void)max_off;
  });
}

void Terminal::sync_tabs() {
  if (tabs_ == nullptr) return;
  sync_header_actions();   // 内置钮的忙闲/回调同步（幂等，见其说明）
  // 会话表 → `Tabs`（稳定 key = 会话序号；标题变化只更新 label，不重建活动态）。
  // 只在「标签集合或活动项」真变了时才写——每帧全量 `sync_tabs` 会把指示条
  // 动画重置成 pending（视觉：切换标签时指示条永远从旧位重走一次）。
  if (tabs_ == nullptr) return;
  bool changed = last_labels_.size() != sessions_.size() || last_active_key_ != std::to_string(active_);
  if (!changed) {
    for (std::size_t index = 0; index < sessions_.size(); ++index) {
      if (sessions_[index] == nullptr || sessions_[index]->title != last_labels_[index]) {
        changed = true;
        break;
      }
    }
  }
  if (!changed) return;
  std::vector<Tabs::Tab> tabs;
  tabs.reserve(sessions_.size());
  for (std::size_t index = 0; index < sessions_.size(); ++index) {
    tabs.push_back(Tabs::Tab{
        .key = std::to_string(index),
        .label = sessions_[index] != nullptr ? sessions_[index]->title : std::string{},
        .modified = false,
        // 关闭键：PTY 会话永远可关（关 = 结束它的 shell，那是用户的意图）；
        // 会话唯一时也保留（关最后一个 ⇒ 面板收起，由宿主定）。
        .closable = true,
    });
  }
  tabs_->sync_tabs(tabs);
  tabs_->set_active(active_);
  last_labels_.clear();
  for (const auto& session : sessions_) {
    last_labels_.push_back(session != nullptr ? session->title : std::string{});
  }
  last_active_key_ = std::to_string(active_);
}

void Terminal::sync_screen(TerminalSession& session) {
  if (text_out_ == nullptr) return;
  const std::string text = session_text(active_);
  if (text == last_output_) return;
  text_out_->set_content(text);
  last_output_ = text;
  (void)session;
}

void Terminal::measure(const RenderContext& context, const Constraints& constraints) {
  ensure_children();
  const float width = constraints.max_width < kUnbounded ? constraints.max_width : 480.0f;
  const float height = constraints.max_height < kUnbounded ? constraints.max_height : 240.0f;
  measured_ = math::Size{width, height};
  (void)context;
}

void Terminal::refresh_cell_metrics(const RenderContext& context) {
  // 实测格宽/行高（与 `paint_content` 同一个口径）：字号 × 缩放。
  const float font = base_font_size_ * font_scale_;
  if (context.text != nullptr) {
    const float cell_w = context.text->measure_width("M", font, text::FontRole::Monospace);
    const float line_h = context.text->line_height(font);
    if (cell_w > 0.0f) measured_cell_width_ = cell_w;
    if (line_h > 0.0f) measured_line_height_ = line_h;
  }
}

auto Terminal::content_child_count() const noexcept -> std::size_t {
  // 内部件（tabs/view/scrollbar）全部在 `children_` 末尾且不归声明式管。
  // 当前没有调用方子元素（终端是叶子组件），恒 0；写成减法是为了未来加
  // 前置子件时不用改这里。
  return children_.empty() ? 0 : 0;
}

void Terminal::sync_scrollbar(const TerminalSession& session, float line_h) {
  // 回看滚动条几何（PTY 模式）：内容高 =（屏幕 + 可回看行数）×行高。
  // 备用屏（vim/htop）里主屏滚回不属于当前视图——隐藏整个滚动条。
  if (scroll_bar_ == nullptr) return;
  const bool usable = session.screen != nullptr && !session.screen->in_alt_screen();
  scroll_bar_->set_visible(usable && session.screen != nullptr &&
                           session.screen->scrollback_count() > 0);
  if (!scroll_bar_->visible()) return;
  // 行数统一到 `size_t` 再加：`rows()` 是 `int`、`scrollback_count()` 是 `size_t`，
  // 直接相加会走隐式变号转换（clang 的 `-Wsign-conversion` 会直接报）。
  const auto total_rows = static_cast<std::size_t>(session.screen->rows()) +
                          session.screen->scrollback_count();
  const float content = static_cast<float>(total_rows) * line_h;
  const float viewport = static_cast<float>(session.screen->rows()) * line_h;
  // 滚动条偏移语义（从内容顶量）：底部 = content - viewport，
  // 回看偏移是从底往上翻的行数——贴底时 offset = max，翻到底时 = 0。
  const float offset = content - viewport -
                       static_cast<float>(session.scrollback_offset) * line_h;
  scroll_bar_->set_scroll_geometry(content, viewport, std::max(0.0f, offset));
}

auto Terminal::scroll_to_end_rect() const -> math::Rect {
  // 「回到底部」浮钮（PTY 模式且翻离底部时出现；贴右下角，让开滚动条）。
  if (scroll_bar_ == nullptr || !scroll_bar_->visible()) return math::Rect{};
  const TerminalSession& session = current();
  if (session.screen == nullptr || session.scrollback_offset <= 0) return math::Rect{};
  constexpr float kSize = 26.0f;
  constexpr float kGap = 8.0f;
  const float right = output_rect_.right() - ScrollBar::kBarWidthHover - kGap;
  return math::Rect{right - kSize, output_rect_.bottom() - kSize - kGap, kSize, kSize};
}

void Terminal::arrange(const RenderContext& context, math::Rect rect) {
  ensure_children();
  bounds_ = rect;
  refresh_cell_metrics(context);
  sync_tabs();
  const Metrics& metrics = context.theme.metrics();
  // 标签栏高度 = `control_height`（34），**与编辑器标签栏一致**。
  //
  // 之前是 `control_height - 6`（28）——终端标签比编辑器标签矮一截，
  // 两者上下相邻时高度不齐（用户 2026-10-21：“tab 的大小也参照编辑器”）。
  const float tabs_h = tabs_visible_ ? metrics.control_height : 0.0f;
  // 标签栏左右避让（`tabs_inset_x_`）：宿主卡片是圆角 + `clip_children` 时，
  // 卡片弧线会把胶囊两端与尾部钮切掉；让出去即可（输出区不让，跑贴边）。
  const float inset_x = std::min(tabs_inset_x_, std::max(0.0f, rect.width * 0.25f));
  tabs_rect_ = math::Rect{rect.x + inset_x, rect.y,
                          std::max(0.0f, rect.width - inset_x * 2.0f), tabs_h};
  output_rect_ = math::Rect{rect.x, rect.y + tabs_h, rect.width,
                            std::max(0.0f, rect.height - tabs_h)};
  if (tabs_ != nullptr && !tabs_rect_.is_empty()) {
    tabs_->measure(context, Constraints{});
    tabs_->arrange(context, tabs_rect_);
  }
  // **PTY 模式下把行模式的子件藏起来**：它们是单色的纯文本，会在本元素的
  // 逐格自绘之后重绘，把颜色/反显/光标全盖掉（见 `ensure_children` 的说明）。
  const bool pty = session(active_) != nullptr && session(active_)->screen != nullptr;
  if (view_ != nullptr) {
    view_->set_visible(!pty);
    if (!pty && !output_rect_.is_empty()) {
      view_->measure(context, Constraints{});
      view_->arrange(context, output_rect_.inset(math::Insets{kOutputInset, kOutputInset,
                                                                kOutputInset, kOutputInset}));
    }
  }
  // 回看滚动条：贴输出区右缘满高（PTY 模式；几何与可见性在 `sync_scrollbar`）。
  const float line_h = measured_line_height_ > 0.0f ? measured_line_height_
                                                   : line_height_ * font_scale_;
  if (scroll_bar_ != nullptr && pty && !output_rect_.is_empty()) {
    const float bar_w = ScrollBar::kBarWidthHover;
    const math::Rect bar_rect{output_rect_.right() - bar_w, output_rect_.y + 2.0f, bar_w,
                              std::max(0.0f, output_rect_.height - 4.0f)};
    // ⚠ `set_scroll_geometry` 会夹取 offset 并可能触发 `on_scroll_` 回调（回调里
    // 只改回看状态，不碰布局），安全。每帧同步——回看行数随输出增长。
    scroll_bar_->measure(context, Constraints{});
    scroll_bar_->arrange(context, bar_rect);
    if (session(active_) != nullptr) sync_scrollbar(*session(active_), line_h);
  } else if (scroll_bar_ != nullptr) {
    scroll_bar_->set_visible(false);
  }
  // 把可用**列数/行数**换算出来上报给 PTY（TUI 程序据此排版）。
  //
  // ⚠ 格宽必须与 `paint_content` **同源**：都用 `measure_width("M")` 实测值。
  // 旧实现这里用「字号×系数」估算、渲染却用实测——两数不等时 shell 认为的
  // 换行列与实际渲染错开，光标逐行漂移（实测：中文行长输出后错位明显）。
  const float usable_w = std::max(0.0f, output_rect_.width - 8.0f);
  const float usable_h = std::max(0.0f, output_rect_.height - 8.0f);
  const float cell_w = measured_cell_width_ > 0.0f ? measured_cell_width_
                                                   : cell_width_ * font_scale_;
  const float cell_h = measured_line_height_ > 0.0f ? measured_line_height_
                                                    : line_height_ * font_scale_;
  if (cell_w > 0.0f && cell_h > 0.0f) {
    // ⚠ **被隐藏/被压成零高度时不要把尺寸报给 PTY**。
    //
    // 旧行为：照算、被下限夹到 `rows = max(4, …)`，于是 PTY 真的被 resize 成 4 行
    //——屏幕缓冲随之上移/被截，用户看到的是“把终端收起来再打开，里面的内容被清理了”
    //（实测：收起→展开后 `output` 从 9 行变 12 行，而 shell 本身还在）。
    //
    // 判据用“算出来的行列是否退化到不可用”而不是 `visible()`：宿主可能只是把面板
    // 压得很矮（分栏比例、动画中间帧），那同样不该报一个假尺寸给程序。
    // 尺寸真正变回来时本函数会再次走到这里，自然同步。
    constexpr int kMinUsableRows = 2;
    constexpr int kMinUsableCols = 8;
    const int rows_raw = static_cast<int>(usable_h / cell_h);
    const int cols_raw = static_cast<int>(usable_w / cell_w);
    if (rows_raw >= kMinUsableRows && cols_raw >= kMinUsableCols) {
      const int cols = std::max(kMinUsableCols, cols_raw);
      const int rows = std::max(kMinUsableRows, rows_raw);
      if (cols != pty_size_.cols || rows != pty_size_.rows) {
        // 只**登记候选**，不上报；上报在 `paint_content`（每帧都跑）里做确认。
        //
        // ⚠ 确认必须是**按帧**的，不能“在这里连续几次才算数”：`arrange` 只在
        // 布局脏时才跑（静态界面里可能只跑一次），那样尺寸就**永远报不出去**
        //——PTY/屏幕尺寸跟不上面板高度，渲染行数与滚动条视口不一致，表现为
        // “滚动不准、用不了”（实测：面板压矮到 177px 后滚动条视口 ≈8 行，
        // 而屏幕仍是 24 行）。确认放在每帧都走的 `paint_content` 里既保住了
        // “滤掉过渡尺寸”，也不会漏掉只跑一次的布局。
        pending_size_ = st::process::PtySize{cols, rows};
        pending_size_set_ = true;
      }
    }
  }
  layout_dirty_ = false;
}

auto Terminal::output_row_band(int row) const -> math::Rect {
  if (output_rect_.is_empty()) return {};
  // 与 `paint_content` 同源：行高取实测值，没有则回退到构造参数。
  // （格宽不进这个矩形：带子是**整宽**的，命中不需要横向精度。）
  const float cell_h = measured_line_height_ > 0.0f ? measured_line_height_
                                                    : line_height_ * font_scale_;
  if (cell_h <= 0.0f) return {};
  // 文本起点与 `paint_content` 一致（`origin_x/origin_y = output_rect + 4`）。
      const float y = output_rect_.y + kOutputInset + static_cast<float>(row) * cell_h;
  // 行高向上/下各取整一像素：字形可能轻微溢出格高（下伸部/行距），
  // 少一像素就会残留半截墨迹。宽度取**整个输出区**（含行右缘空白与滚动条带），
  // 因为同一行里可能同时有背景色块、选区和光标。
  const float top = std::floor(y) - 1.0f;
  const float height = std::ceil(cell_h) + 2.0f;
  return math::Rect{output_rect_.x, top, output_rect_.width, height};
}

void Terminal::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty()) return;
  // 终端有**自己的**色板（挂主题）：底色/前景/光标 + 16 个 ANSI 色。
  // 不借 `colors.surface_sunken`——那是通用凹槽语义（输入框/代码底共用），
  // 亮色下它发灰、暗色下它奇黑，都不像"一块屏幕"；且用它当底时
  // 16 色的对比度无从上标（协议固定语义的色必须对着真正的屏幕底验）。
  const TerminalPalette& palette = context.theme.terminal();
  auto* self = const_cast<Terminal*>(this);
  if (pending_size_set_) {
    // **按帧确认**（见 `arrange` 里的说明）：
    // 第一帧只记为“看过的候选”；下一帧如果还是同一个候选，才认为布局稳定、真上报。
    // 过渡尺寸（展开那一帧先按零/旧高度量一次）在下一帧就会被换掉，因此永远
    // 拿不到确认——这保住了“收起/展开不会把 PTY 缩错”。
    const bool confirmed = seen_pending_set_ && seen_pending_.cols == pending_size_.cols &&
                           seen_pending_.rows == pending_size_.rows;
    if (confirmed) {
      self->pending_size_set_ = false;
      self->seen_pending_set_ = false;
      const st::process::PtySize size = pending_size_;
      self->set_terminal_size(size);
    } else {
      self->seen_pending_ = pending_size_;
      self->seen_pending_set_ = true;
    }
  }
  // 屏幕底色（终端是"一屏文本"，底色把它与普通面板分开）。
  canvas.fill_rect(output_rect_, raster::Paint::solid(palette.bg));
  // **标签栏下方的发丝分割线**（与编辑器标签栏下方那条同一厚度/颜色）。
  //
  // 为何需要：终端标签栏底色与输出区底色本来就不同（`surface_alt` vs 终端屏幕底），
  // 但没有明确的分界线时两块颜色“渐变”得很模糊，看起来像标签浮在内容上方；
  // 一条细线把“控制区”与“输出区”分开（用户 2026-10-21 要求）。
  if (tabs_visible_ && tabs_rect_.height > 0.0f) {
    const float thickness = Divider::kLineThickness;
    const math::Rect line{tabs_rect_.x, tabs_rect_.bottom() - thickness, tabs_rect_.width,
                          thickness};
    canvas.fill_rect(line, raster::Paint::solid(context.theme.colors().border_subtle));
  }

  const TerminalSession& session = current();
  if (session.screen == nullptr) {
    // 行模式：`Text` 子件自己画（已挂进 `view_`）。
    self->sync_screen(const_cast<TerminalSession&>(session));
    return;
  }



  // ── PTY 模式：**逐格渲染屏幕** ──
  const st::text::AnsiScreen& screen = *session.screen;
  const TextPort& port = components_internal::text_port_of(context);
  const float font = base_font_size_ * font_scale_;
  // 单元格尺寸从**字体端口实际量出来**，不用猜的系数：
  // 猜出来的宽度会让"列 → 像素"换算与真实字形错位（表格列对不齐、光标飘）。
  // （与 `arrange` 报给 PTY 的列数同一口径——`refresh_cell_metrics` 已存了一份。）
  const float cell_w = measured_cell_width_ > 0.0f ? measured_cell_width_
                                                   : port.measure_width("M", font, text::FontRole::Monospace);
  const float line_h = measured_line_height_ > 0.0f ? measured_line_height_ : port.line_height(font);
  // ⚠ **不要加 ascent**：`TextPort::draw` 的 `origin` 是**行左上角**（契约写明，
  // 实现里 `TextRenderer::draw` 自己算 `origin.y + ascent(size)` 作为基线）。
  // 旧代码传的是 `y + ascent`——ascent 被**加了两次**，文字每行整体下移约半行
  //（实测：光标块画在行顶、文字却低 8px，看起来"光标在上一行"）。
  const float origin_x = output_rect_.x + kOutputInset;
  const float origin_y = output_rect_.y + kOutputInset;

  const math::Color default_fg = palette.fg;
  const math::Color default_bg = palette.bg;
  // 输出区背景：**清屏色 = 终端自己的底色**，铺满整个输出矩形。
  //
  // 为何必须显式填：默认只在“非默认背景的字符格”上填色，于是面板底色是
  // **父级卡片色**而不是终端底色——与 IDEA / Windows Terminal 那种
  // “终端是一块独立面”的观感不符，分界靠的是“突发色差”而非设计。
  canvas.fill_rect(output_rect_, raster::Paint::solid(default_bg));

  // —— 回看滚动 ——
  // 往上翻时把 scrollback 的末尾接在屏幕上方一起画：
  // `offset > 0` 表示从底部往上翻了多少行。
  const int sb_total = static_cast<int>(screen.scrollback_count());
  const int sb_offset = std::clamp(session.scrollback_offset, 0, sb_total);

  // —— 选区高亮（2026-10-14）——
  // 画在**文本层之下**（后画的字形盖在上面，着色不受影响），且用与文本
  // 完全同源的 `origin/cell_w/line_h` 与 `sb_first`——否则高亮会与字符错位。
  if (has_selection()) {
    const int sb_first = sb_total - sb_offset;
    self->paint_selection_layer(context, canvas, math::Point{origin_x, origin_y}, cell_w, line_h,
                                sb_first, sb_total);
  }
  // 本次要画的 scrollback 行数 = 有偏移时从 `sb_total - sb_offset` 开始的全部。
  const int sb_visible = sb_offset;
  const int sb_first = sb_total - sb_offset;

  // 屏幕上第 0 行就画在输出区**顶部**——滚动已经由屏幕模型自己做了
  //（输出越过底部时它把整体上移）。这里再做一次“贴底”会把内容推到面板中间，
  // 看起来像“提示符跑到中间去了”（实测踩到）。
  for (int row = 0; row < screen.rows() + sb_visible; ++row) {
    // 前 `sb_visible` 行是回看区，后面是屏幕。
    const bool is_scrollback = row < sb_visible;
    const int screen_row = is_scrollback ? -1 : row - sb_visible;
    // 逐行取文本与样式：回看行只有文本（`AnsiScreen` 只存了单元格，样式已丢——
    // 但历史输出主要是阅读用途，单色可接受；真要带样式需扩展 scrollback 存储）。
    const std::size_t sb_index = is_scrollback
        ? static_cast<std::size_t>(sb_first + row)
        : static_cast<std::size_t>(-1);
    (void)sb_index;
    const float y = origin_y + static_cast<float>(row) * line_h;
    if (y + line_h < output_rect_.y || y > output_rect_.bottom()) continue;   // 视口剔除
    // 逐格画：同一行的**相邻同风格**格子合成一段（减少绘制调用）。
    // 分段键是"样式 + 是否粗体"——粗体走单独的字形外扩参数，混在一段里会丢。
    int col = 0;
    while (col < screen.cols()) {
      const st::text::AnsiStyle style = is_scrollback ? st::text::AnsiStyle{}
                                                     : screen.cell(screen_row, col).style;
      int end = col;
      std::string run;
      while (end < screen.cols()) {
        if (is_scrollback) {
          // 回看行：`scrollback_line` 只出文本——逐字符扫列（宽字符按两列推。
          // 文本不携带列信息，这里用与屏幕模型同源的宽度规则重建）。简化处理：
          // 直接把整行文本作为一段画（背景/前景用默认色）。
          break;
        }
        const st::text::AnsiCell& next = screen.cell(screen_row, end);
        if (next.continuation) {
          ++end;
          continue;
        }
        if (!(next.style == style)) break;
        utf8_append(next.ch, run);
        end += (next.ch >= 0x1100U && next.ch <= 0x3FFFDUL) ? 2 : 1;   // 宽字符占两列
      }
      if (is_scrollback) {
        // 整行一段（默认色）：历史输出是阅读用途，样式丢失可接受。
        const std::string text_line = screen.scrollback_line(sb_index);
        if (!text_line.empty()) {
          port.draw(canvas, text_line, math::Point{origin_x, y}, font, default_fg,
                    text::FontRole::Monospace);
        }
        break;   // 回看行整行已画，跳出列循环
      }
      if (run.empty()) {
        col = end > col ? end : col + 1;
        continue;
      }
      const float x = origin_x + static_cast<float>(col) * cell_w;
      const float width = static_cast<float>(end - col) * cell_w;
      math::Color fg = resolve(style.fg, default_fg, style.bold, palette);
      math::Color bg = resolve(style.bg, default_bg, false, palette);
      if (style.reverse) std::swap(fg, bg);
      if (style.dim) fg = math::Color{fg.r, fg.g, fg.b, 150};
      if (!(bg == default_bg)) {
        canvas.fill_rect(math::Rect{x, y, width, line_h}, raster::Paint::solid(bg));
      }
      // `FontRole::Monospace` 是**必须**的：终端的一切对齐（表格列、进度条、
      // 光标位置）都建立在"每列等宽"上；用比例字体渲染会整体散架。
      port.draw(canvas, run, math::Point{x, y}, font, fg, text::FontRole::Monospace,
                0.0f, style.bold);
      col = end;
    }
  }

  // **光标画出来**（这是"终端"与"输出区"在视觉上的分水岭）。
  //
  // ⚠ 备用屏里也要画：vim/htop 的**插入光标**正是屏幕状态的一部分——
  // 旧实现 `!in_alt_screen()` 把它禁了，vim 里看不到光标在哪（实测踩到）。
  // 回看滚动时（`sb_offset > 0`）不画——那是在看历史，不在编辑。
  //
  // ⚠ 闪烁走**定时唤醒**（`request_wake_at`），不走连续续帧：一秒只翻转两次的
  // 东西若每帧 `request_animation()`，帧循环就永不停歇——以帧预算上限（60fps）
  // 空转重绘同一张静止画面，纯 CPU 软件光栅下实测烧满 5 核（2026-10-29
  // 用户报"gbcode CPU 70%"的根因）。现在只在下一个相位翻转点拉一帧。
  const bool blinking = screen.cursor_visible() && sb_offset == 0 && focused();
  if (blinking) {
    // 闪烁协议见 `blink.hpp`。
    const BlinkState blink = caret_blink_.tick(context.time_seconds, *this);
    const bool visible_now = blink.visible;
    // 只在相位真翻转的那帧上报损坏区：光标那一格的重画由翻转驱动，
    // 平时（同相位内的帧）上报只会与帧间损坏判据（`tree_damage_pending`）
    // 互相触发成又一个每帧续帧循环（实测 headless 35fps 空转）。
    // 屏幕内容/光标位置的其它变化走 PTY 泉的标脏路径，不在这几。
    if (blink.needs_damage()) record_damage();
    // 挂起态（写满一行还没换行）：光标停在**最后一个字符上**，不是下一列——
    // 多画一格会出现"光标永远多跳一列"的错位感。
    const int cursor_col = screen.pending_wrap() && screen.cursor_col() > 0
                               ? screen.cursor_col() - (screen.cols() > 0 ? 1 : 0)
                               : screen.cursor_col();
    const float cx = origin_x + static_cast<float>(cursor_col) * cell_w;
    const float cy = origin_y + static_cast<float>(screen.cursor_row()) * line_h;
    if (visible_now) {
      switch (screen.cursor_shape()) {
        case st::text::AnsiCursorShape::Block:
          canvas.fill_rect(math::Rect{cx, cy, cell_w, line_h},
                           raster::Paint::solid(palette.cursor));
          break;
        case st::text::AnsiCursorShape::Underline:
          canvas.fill_rect(math::Rect{cx, cy + line_h - 2.0f, cell_w, 2.0f},
                           raster::Paint::solid(palette.cursor));
          break;
        case st::text::AnsiCursorShape::Bar:
          // 竖线：一格宽、右缘内缩一点，看着是"插入点"而不是"一块填充"。
          canvas.fill_rect(math::Rect{cx, cy, 1.5f, line_h}, raster::Paint::solid(palette.cursor));
          break;
      }
    }
  }

  // 「回到底部」浮钮：翻离底部时出现（贴右下、让开滚动条）。
  // 图形语言与主题的浮层一致（surface 底 + border 描边 + 向下箭头），
  // 悬停提亮（hover_to_end_）——它是一个可点的按钮，不是装饰。
  if (const math::Rect zone = scroll_to_end_rect(); !zone.is_empty()) {
    const Palette& colors = context.theme.colors();
    const math::Color bg = hover_to_end_ ? colors.surface_alt : colors.surface;
    canvas.fill_rect(zone, raster::Paint::solid(bg),
                      context.theme.metrics().radius_pill);
    math::Path ring;
    ring.add_rounded_rect(zone, context.theme.metrics().radius_pill);
    canvas.stroke_path(ring, raster::Paint::solid(colors.border), 1.0f);
    // 向下箭头（两笔折线，与 `Tabs` 溢出箭头同一笔法）。
    math::Path arrow;
    const math::Point center = zone.center();
    const float size = 4.0f;
    arrow.move_to(math::Point{center.x - size, center.y - size * 0.4f});
    arrow.line_to(math::Point{center.x, center.y + size * 0.6f});
    arrow.line_to(math::Point{center.x + size, center.y - size * 0.4f});
    canvas.stroke_path(arrow, raster::Paint::solid(colors.text_muted), 1.5f);
  }
}

// ════════════════════════════════════════════════════════════════════════════
// 事件
// ════════════════════════════════════════════════════════════════════════════

auto Terminal::wheel_scroll_lines(float wheel_delta) -> int {
  // 一格滚轮 = 3 行（与 `ScrollView` 同一族的滚动手感）。
  // 用 `trunc` 而非 `round`：半格（`|delta| < 1/3`）应当**不动**，
  // 而不是被四舍五入成 1 行（那种手感是“轻轻滚一下跳一大格”）。
  return static_cast<int>(wheel_delta * 3.0f);
}

auto Terminal::cursor_shape_name(st::text::AnsiCursorShape shape) -> std::string_view {
  switch (shape) {
    case st::text::AnsiCursorShape::Block: return "block";
    case st::text::AnsiCursorShape::Underline: return "underline";
    case st::text::AnsiCursorShape::Bar: return "bar";
  }
  return "bar";
}

auto Terminal::key_bytes(const Event& event) -> std::string {
  if (event.kind == EventKind::TextInput) return event.text;   // 文本的唯一来源
  if (event.kind != EventKind::KeyDown) return {};
  const std::string& key = event.key;
  // **修饰 + 方向/Home/End 必须先于裸键分支判断**：裸键分支是按 `key` 字符串
  // 比较的（`key == "ArrowUp"`），会无条件抢先匹配，把修饰组合整片吃成死代码
  //（实测：Ctrl+← 只左移一格，xterm 的 `CSI 1;5D` 从未送出）。
  const bool is_nav = key == "ArrowUp" || key == "ArrowDown" || key == "ArrowRight" ||
                      key == "ArrowLeft" || key == "Home" || key == "End";
  if (is_nav && (event.ctrl || event.shift || event.alt)) {
    // xterm 修饰参数 = 1 + Shift(1) + Alt(2) + Ctrl(4)（组合键各份相加：
    // Shift+Ctrl = 6、Alt+Shift = 4…）；单份取值 Shift=2、Alt=3、Ctrl=5。
    const int mod = 1 + (event.shift ? 1 : 0) + (event.alt ? 2 : 0) + (event.ctrl ? 4 : 0);
    const char final_ch = key == "ArrowUp" ? 'A'
                        : key == "ArrowDown" ? 'B'
                        : key == "ArrowRight" ? 'C'
                        : key == "ArrowLeft" ? 'D'
                        : key == "Home" ? 'H' : 'F';
    return std::format("\x1b[1;{}{}", mod, final_ch);
  }
  if (key == "Enter" || key == "NumpadEnter") return "\r";
  if (key == "Backspace") return "\x7f";
  if (key == "Tab") return "\t";
  if (key == "Escape" || key == "Esc") return "\x1b";
  if (key == "Insert") return "\x1b[2~";
  if (key == "ArrowUp") return "\x1b[A";
  if (key == "ArrowDown") return "\x1b[B";
  if (key == "ArrowRight") return "\x1b[C";
  if (key == "ArrowLeft") return "\x1b[D";
  if (key == "Home") return "\x1b[H";
  if (key == "End") return "\x1b[F";
  if (key == "Delete") return "\x1b[3~";
  if (key == "PageUp") return "\x1b[5~";
  if (key == "PageDown") return "\x1b[6~";
  if (event.alt && key.size() == 1) {
    // **Alt+字母**：xterm 的标准编码是 `ESC` 前缀（bash 的 `Alt+b`/`Alt+f`
    // 按单词跳、`Alt+.` 取上条参数全靠它）。这类组合不走 `TextInput`，
    // 是这些字节的唯一来源。
    return std::string(1, '\x1b') + key;
  }
  if (event.ctrl && key.size() == 1) {
    // Ctrl+字母 → 0x01..0x1A（`Ctrl+C` = 0x03、`Ctrl+D` = 0x04…）。
    const char lower = static_cast<char>(std::tolower(static_cast<unsigned char>(key[0])));
    if (lower >= 'a' && lower <= 'z') {
      return std::string(1, static_cast<char>(lower - 'a' + 1));
    }
    if (key == "[") return "\x1b";
  }
  // 其余（含**无修饰的可打印字符**）一律不送：文本归 `TextInput`——见头文件说明。
  return {};
}

auto Terminal::on_event(const RenderContext& context, Event& event) -> bool {
  // **键盘 → 字节**（PTY 模式）：这是真终端的输入方式。
  // 补全（Tab）、历史（↑↓）、行内编辑（←→/Home/Backspace）全交给 shell，
  // 组件只做"按键翻译成字节序列"这一件事（映射表在 `key_bytes`，那里有两条不信则）。
  if (event.kind == EventKind::KeyDown || event.kind == EventKind::TextInput) {
    // **组件级快捷键先行**（粘贴/字号/会话循环）：这些是宿主 UI 的能力，
    // 不该变成字节流送给 shell（shell 收到 `^V` 会当"字面量下一字符"用）。
    if (event.kind == EventKind::KeyDown && (event.ctrl || event.meta)) {
      const bool shift = event.shift;
      const std::string& key = event.key;
      // Ctrl+Shift+V：粘贴（Windows Terminal 同款；`Ctrl+V` 留给 shell 的字面量模式）。
      if (event.ctrl && shift && (key == "v" || key == "V")) {
        paste_clipboard();
        event.handled = true;
        return true;
      }
      // Ctrl+= / Ctrl+- / Ctrl+0：字号档位（浏览器惯例；`=` 与 `+` 同键位）。
      if (event.ctrl && !shift && (key == "=" || key == "+")) {
        set_font_scale(font_scale_ + 0.1f);
        event.handled = true;
        return true;
      }
      if (event.ctrl && !shift && key == "-") {
        set_font_scale(font_scale_ - 0.1f);
        event.handled = true;
        return true;
      }
      if (event.ctrl && !shift && key == "0") {
        set_font_scale(1.0f);
        event.handled = true;
        return true;
      }
      // Ctrl+PageUp/PageDown / Ctrl+Tab：会话循环（多标签导航，不进字节流）。
      if (event.ctrl && (key == "PageDown" || key == "Tab")) {
        cycle_session(true);
        event.handled = true;
        return true;
      }
      if (event.ctrl && key == "PageUp") {
        cycle_session(false);
        event.handled = true;
        return true;
      }
      // —— 文本选择（2026-10-14）：与 Windows Terminal / GNOME Terminal 同属一组键位——
      // `Ctrl+Shift+C` 复制选中（`Ctrl+C` **必须**留给 shell 发中断）、
      // `Ctrl+Shift+A` 全选（`Ctrl+A` 留给 readline 的「行首」）。
      // 这不是“不敢用标准键位”，而是终端里那两组键位已被 shell 占了语义。
      if (event.ctrl && shift && (key == "c" || key == "C")) {
        const std::string picked = has_selection() ? selected_text() : std::string{};
        if (!picked.empty() && host() != nullptr) {
          (void)host()->host_set_clipboard_text(picked);
          event.handled = true;
          return true;
        }
        return false;   // 无选区：不吞（让宿主/系统处理）
      }
      if (event.ctrl && shift && (key == "a" || key == "A")) {
        select_all();
        mark_dirty();
        event.handled = true;
        return true;
      }
      // Esc：清选区（不与 shell 争——仅在真有选区时吞）
      if (!event.ctrl && key == "Escape" && has_selection()) {
        clear_selection();
        mark_dirty();
        event.handled = true;
        return true;
      }
    }
    if (!pty_active()) return Element::on_event(context, event);
    const std::string bytes = key_bytes(event);
    if (!bytes.empty()) {
      send_bytes(bytes);
      event.handled = true;
      return true;
    }
  }
  // 回看滚动条与「回到底部」浮钮：优先于屏幕点击/滚轮（它们是右缘小控件，
  // 坐标上本就与屏幕区重叠，不先接会永远点不到）。
  if ((event.kind == EventKind::MouseDown || event.kind == EventKind::MouseMove ||
       event.kind == EventKind::MouseUp || event.kind == EventKind::Click) &&
      scroll_bar_ != nullptr && scroll_bar_->visible()) {
    if (const math::Rect to_end = scroll_to_end_rect(); !to_end.is_empty()) {
      if (to_end.contains(event.position)) {
        if (event.kind == EventKind::MouseMove) {
          if (!hover_to_end_) {
            hover_to_end_ = true;
            mark_dirty();
          }
          return false;   // 移动不吞（悬停反馈之余不阻断屏幕的 hover）
        }
        if (event.kind == EventKind::Click) {
          TerminalSession& target = current();
          if (target.screen != nullptr) {
            target.scrollback_offset = 0;
            target.user_scrolled = false;
            mark_dirty();
          }
        }
        event.handled = true;
        return true;
      }
      if (event.kind == EventKind::MouseMove && hover_to_end_) {
        hover_to_end_ = false;
        mark_dirty();
      }
    }
    // 拖拽中把移动事件续给滚动条（抓取状态跨事件，命中判断只在按下时做）。
    if (scroll_bar_->dragging() && event.kind == EventKind::MouseMove) {
      (void)scroll_bar_->on_event(context, event);
      event.handled = true;
      return true;
    }
    if (event.kind == EventKind::MouseDown &&
        scroll_bar_->bounds().inflate(2.0f).contains(event.position)) {
      (void)scroll_bar_->on_event(context, event);
      event.handled = true;
      return true;
    }
    if ((event.kind == EventKind::MouseUp || event.kind == EventKind::Click) &&
        scroll_bar_->dragging()) {
      (void)scroll_bar_->on_event(context, event);
      event.handled = true;
      return true;
    }
  }
  // —————————— 文本选择：拖选 / 双击选词 / Shift+点击扩选（2026-10-14）——————————
  //
  // 放在滚动条之后（右缘小控件优先，否则永远点不到）；仅当当前会话有屏幕
  //（行模式没有网格，选择无意义）。
  if (pty_active() && current().screen != nullptr && output_rect_.contains(event.position)) {
    const bool down = event.kind == EventKind::MouseDown && event.button == 1;
    if (down) {
      // **双击选词**：与上一次按下很近（<500ms、<6px）则取词。
      // 时间取自 `RenderContext::time_seconds`（事件本身不带时间戳）——
      // 它在同一帧内一致，而双击判定只需“两次按下相隔多久”。
      const std::int64_t now_ms = static_cast<std::int64_t>(context.time_seconds * 1000.0);
      const bool near = std::abs(event.position.x - last_click_pos_.x) < 6.0f &&
                        std::abs(event.position.y - last_click_pos_.y) < 6.0f;
      const bool double_click = last_click_ms_ >= 0 && (now_ms - last_click_ms_) < 500 && near;
      last_click_ms_ = now_ms;
      last_click_pos_ = event.position;

      const GridCaret caret = caret_at(context, event.position);
      if (double_click) {
        // 双击：选中该位置所在的**词**（词界由公共算法给）。
        const std::string text = grid_line_text(caret.line);
        const auto column_of = [&](std::size_t byte) -> int {
          int col = 0;
          const std::size_t upto =
              st::utf8_length(text.substr(0, std::min(byte, text.size())));
          for (std::size_t i = 0; i < upto; ++i) {
            col += st::text::cell_width(
                st::utf8_decode(st::utf8_slice(text, i, 1)).front());
          }
          return col;
        };
        // 列 → 字节偏移（与复制同一换算）。
        const auto byte_of = [&](int wanted) -> std::size_t {
          int col = 0;
          const std::size_t count = st::utf8_length(text);
          for (std::size_t i = 0; i <= count; ++i) {
            if (col >= wanted) return st::utf8_offset(text, i);
            if (i == count) break;
            col += st::text::cell_width(
                st::utf8_decode(st::utf8_slice(text, i, 1)).front());
          }
          return text.size();
        };
        const auto [word_begin, word_end] =
            components_internal::word_range_at(text, byte_of(caret.column));
        if (word_end > word_begin) {
          select_anchor_ = GridCaret{caret.line, column_of(word_begin)};
          select_focus_ = GridCaret{caret.line, column_of(word_end)};
          selection_ = std::make_pair(select_anchor_, select_focus_);
        } else {
          clear_selection();
        }
        selecting_ = false;
        mark_dirty();
        event.handled = true;
        return true;
      }

      // Shift+点击：扩展已有选区（保留 anchor，只移 focus）。
      if (event.shift && has_selection()) {
        select_focus_ = caret;
        selection_ = select_anchor_.line < select_focus_.line ||
                             (select_anchor_.line == select_focus_.line &&
                              select_anchor_.column <= select_focus_.column)
                         ? std::make_pair(select_anchor_, select_focus_)
                         : std::make_pair(select_focus_, select_anchor_);
      } else {
        selecting_ = true;
        select_anchor_ = caret;
        select_focus_ = caret;
        clear_selection();   // 点一下还没选中任何格（拖了才有）
      }
      event.handled = true;
      return true;
    }
    const bool move = event.kind == EventKind::MouseMove;
    const bool up = event.kind == EventKind::MouseUp && event.button == 1;
    if (move && selecting_) {
      select_focus_ = caret_at(context, event.position);
      if (select_anchor_.line != select_focus_.line ||
          select_anchor_.column != select_focus_.column) {
        selection_ = select_anchor_.line < select_focus_.line ||
                             (select_anchor_.line == select_focus_.line &&
                              select_anchor_.column <= select_focus_.column)
                         ? std::make_pair(select_anchor_, select_focus_)
                         : std::make_pair(select_focus_, select_anchor_);
      } else {
        clear_selection();
      }
      // **拖出视口边缘 → 自动回看滚动**（与编辑器控件同一手感）：
      // 每拖出 1px 按行高折算，最少滚一行（避免抖动）。
      TerminalSession& target = current();
      const int total = static_cast<int>(target.screen->scrollback_count());
      const float line_h = measured_line_height_ > 0.0f ? measured_line_height_ : line_height_;
      if (line_h > 0.0f) {
        if (event.position.y < output_rect_.y) {
          const int lines =
              std::max(1, static_cast<int>((output_rect_.y - event.position.y) / line_h) + 1);
          target.scrollback_offset = std::clamp(target.scrollback_offset + lines, 0, total);
          target.user_scrolled = target.scrollback_offset > 0;
          mark_layout_dirty();
        } else if (event.position.y > output_rect_.bottom()) {
          const int lines =
              std::max(1, static_cast<int>((event.position.y - output_rect_.bottom()) / line_h) + 1);
          target.scrollback_offset = std::clamp(target.scrollback_offset - lines, 0, total);
          target.user_scrolled = target.scrollback_offset > 0;
          mark_layout_dirty();
        }
      }
      mark_dirty();
      event.handled = true;
      return true;
    }
    if (up && selecting_) {
      selecting_ = false;
      mark_dirty();
      event.handled = true;
      return true;
    }
  }
  if (event.kind == EventKind::MouseDown) {
    // 点哪里都算"聚焦终端"，但**不**在应用层做"点击定位光标"——
    // 那是 shell 的事（光标位置属于屏幕状态，不是我们可以随便挪的）。
    if (output_rect_.contains(event.position)) {
      event.handled = true;
      return true;
    }
  }
  if (event.kind == EventKind::Wheel) {
    // **回看滚动**（PTY 模式）：往上翻看历史、往下翻回底部。
    // 回看缓冲由屏幕模型维护（`scrollback_`，上限 4000 行）——旧实现从未渲染它，
    // 滚出屏幕的内容彻底看不见；这里接上：`paint_content` 里把回看行画在屏幕上方。
    if (pty_active() && output_rect_.contains(event.position)) {
      TerminalSession& target = current();
      if (target.screen != nullptr) {
        const int total = static_cast<int>(target.screen->scrollback_count());
        // **方向跟 `wheel_delta` 的符号走**：向上滚为正、向下为负（与系统一致，
        // 同 `ScrollView` 的口径）。`scrollback_offset` 是"从底部往上翻了多少行"，
        // 所以偏移变化与 `delta` **同号**——向上（正）让 offset 增大。
        //
        // ⚠ 绝不能再写成 `std::max(1, static_cast<int>(-delta * 3.0f))`：
        // 那个 `max(1, …)` 把**符号抹掉了**，于是向下滚也变成 `offset += 正数`，
        // 表现为"能往上滚、不能往下滚"（用户实测报的现象）。
        const int per = wheel_scroll_lines(event.wheel_delta);
        if (per != 0) {
          const int next = std::clamp(target.scrollback_offset + per, 0, total);
          if (next != target.scrollback_offset) {
            target.scrollback_offset = next;
            // 回到底部就恢复"贴底跟随"（与 `ScrollView` 路径同一状态语义）。
            target.user_scrolled = next > 0;
            // 回看偏移变了 → 滚动条几何（thumb 位置）要重算：标脏布局，
            // 下一帧 `sync_scrollbar` 拿到新偏移（只 mark_dirty 重绘不重排，
            // 滚动条会停在旧位置——e2e 实测抓到）。
            mark_dirty();
            mark_layout_dirty();
          }
        }
        event.handled = true;
        return true;
      }
    }
  }
  return Element::on_event(context, event);
}

// ════════════════════════════════════════════════════════════════════════════
// 属性面 / 动作面
// ════════════════════════════════════════════════════════════════════════════

auto Terminal::property_names() const -> std::vector<std::string_view> {
  auto names = Element::property_names();
    names.insert(names.end(),
              {"sessions", "active_session", "session_title", "working_directory", "busy",
               "output", "screen", "cursor", "cursor_rect", "pty", "alt_screen", "scroll",
               "user_scrolled", "cursor_shape", "screen_cursor_shape", "monospace",
                                                 "tabs_visible", "tabs_inset", "add_button", "font_scale", "scrollbar",
               // 命令忙闲面（供侧栏「运行」面板/自动化断言）：
               // `running` = shell 进程是否活着（旧 busy 语义，仍可读）；
               // `running_name` = 正在跑的命令名（忙时非空）；
               // `idle_ms` = 距最近一次输出的毫秒。
               "running", "running_name", "idle_ms", "command_issued"});
  return Element::with_universal(names);
}

auto Terminal::property_schema() const -> std::span<const PropertyDesc> {
  static constexpr PropertyDesc kDescs[] = {
      {.name = "active_session",
       .type = PropertyType::Integer,
       .min_value = 0.0f,
       .max_value = 64.0f,
       .step = 1.0f,
       .summary = "活动会话下标"},
      {.name = "session_title", .type = PropertyType::Text, .summary = "活动会话的标签名"},
      {.name = "tabs_visible", .type = PropertyType::Boolean, .summary = "是否显示标签栏"},
      {.name = "tabs_inset",
       .type = PropertyType::Number,
       .min_value = 0.0f,
       .max_value = 40.0f,
       .step = 1.0f,
       .summary = "标签栏左右避让（宿主卡片圆角用；默认 0）"},
      {.name = "add_button", .type = PropertyType::Boolean, .summary = "标签栏是否带“+”"},
      {.name = "font_scale",
       .type = PropertyType::Number,
       .min_value = 0.5f,
       .max_value = 3.0f,
       .step = 0.05f,
       .summary = "字号缩放（相对等宽基准）"},
      {.name = "scroll",
       .type = PropertyType::Number,
       .min_value = 0.0f,
       .max_value = 1000000.0f,
       .step = 1.0f,
       .summary = "回滚偏移（0 = 贴底）"},
      {.name = "cursor_shape", .type = PropertyType::Text, .summary = "光标形状（block/bar/underline）"},
  };
  return kDescs;
}

auto Terminal::readonly_property_names() const -> std::vector<std::string_view> {
  // `selection` 只读（`get` 能读、`set` 不生效）。
  return Element::with_universal_readonly({"selection"});
}

auto Terminal::get_property(std::string_view name) const -> std::optional<std::string> {
  const TerminalSession* target = session(active_);
  if (name == "sessions") return std::to_string(sessions_.size());
  if (name == "active_session") return std::to_string(active_);
  if (name == "session_title") {
    return target != nullptr ? target->title : std::string{};
  }
  if (name == "working_directory") return effective_cwd(active_);
  if (name == "busy") return busy() ? "true" : "false";
  // —— 命令忙闲面（与 `busy()` 同一套判定，单一真值源）——
  //
  // 为何要三个新属性：旧的 `busy` 在 PTY 下曾是“shell 活着”（恒真），宿主
  // 想把“还有活干”与“会话可用”分开就无从下手（侧栏「运行」面板实测恒转圈）。
  // 现在 `busy` 是真语义，另补：`running`（shell 进程活着）、
  // `running_name`（在跑的命令名；空 = 空闲）、`idle_ms`（距最近输出多久）。
  if (name == "running") return current().running ? "true" : "false";
  if (name == "command_issued") return current().command_issued ? "true" : "false";
  if (name == "running_name") return busy() ? current().running_name : std::string{};
  if (name == "idle_ms") return std::to_string(idle_ms(st::time::now_ms()));
  if (name == "output") return session_text(active_);
  if (name == "cursor") {
    if (target == nullptr || target->screen == nullptr) return std::string("0,0");
    return std::format("{},{}", target->screen->cursor_row(), target->screen->cursor_col());
  }
  if (name == "cursor_rect") {
    // 光标块的**像素矩形**（`x,y,w,h`）——供自动化/测试验证光标与文字同口径。
    // 「光标画在哪一行」是可断言的几何事实；没有它就只能在截图里肉眼判，
    // 而半行级偏移（实测 8px）肉眼看不清、也不可回归。
    if (target == nullptr || target->screen == nullptr) return std::string("0,0,0,0");
    const float cell_w = measured_cell_width_ * font_scale_;
    const float line_h = measured_line_height_ * font_scale_;
    const float x = output_rect_.x + kOutputInset +
                    static_cast<float>(target->screen->cursor_col()) * cell_w;
    const float y = output_rect_.y + kOutputInset +
                    static_cast<float>(target->screen->cursor_row()) * line_h;
    return std::format("{:.1f},{:.1f},{:.1f},{:.1f}", x, y, cell_w, line_h);
  }
  if (name == "alt_screen") {
    if (target == nullptr || target->screen == nullptr) return std::string("false");
    return target->screen->in_alt_screen() ? "true" : "false";
  }
  if (name == "pty") {
    if (target == nullptr || target->pty == nullptr) return std::string("false");
    return target->pty->valid() ? "true" : "false";
  }
  if (name == "screen") {
    // 屏幕内容按**行**回报（`\n` 分隔、行尾去空白）——与 `output` 的区别是
    // 它保留**空格定位**（`output` 是 plain_text，行尾 trim）。
    if (target == nullptr || target->screen == nullptr) return std::string{};
    std::string out;
    for (int row = 0; row < target->screen->rows(); ++row) {
      if (row != 0) out.push_back('\n');
      out += target->screen->row_text(row);
    }
    return out;
  }
  if (name == "scroll" || name == "user_scrolled") {
    // **回看状态**（供自动化/测试断言）。为何必须暴露：回看是 `paint_content`
    // 画在屏幕**上方**的叠加层——`screen` 属性读的是**屏幕模型**，它看不到回看；
    // 而像素又会被**光标闪烁**污染（两次采样同相时看起来"没变"）。
    // 这个读数与被测机制（偏移量）同构，不受重绘/闪烁影响。
    // 格式 `偏移:总行数`（如 `9:80`）；无屏幕模型时为空。
    if (target == nullptr || target->screen == nullptr) return std::string{};
    return std::format("{}:{}", target->scrollback_offset,
                       target->screen->scrollback_count());
  }
  if (name == "cursor_shape") {
    // 宿主**默认**形状（程序可用 `DECSCUSR` 覆盖；它们不冲突，两个都报）。
    // 为何要两个：`cursor_shape` 是宿主设置，`screen_cursor_shape` 是实际生效的——
    // 自动化要断言"vim 把光标切成竖线"时必须看后者。
    return std::string(cursor_shape_name(cursor_shape_));
  }
  if (name == "screen_cursor_shape") {
    if (target == nullptr || target->screen == nullptr) return std::string{};
    return std::string(cursor_shape_name(target->screen->cursor_shape()));
  }
  if (name == "monospace") return monospace_ ? "true" : "false";
  if (name == "tabs_visible") return tabs_visible_ ? "true" : "false";
  if (name == "tabs_inset") return std::format("{:.0f}", tabs_inset_x_);
  if (name == "add_button") return add_button_visible_ ? "true" : "false";
  if (name == "scrollbar") {
    // 回看滚动条几何（`内容高:视口高:偏移`；不可见时为空）——供自动化断言
    // 「有滚回时滚动条在/拖拽后偏移跟随」这类事实（与 `scroll` 同一动机）。
    if (scroll_bar_ == nullptr || !scroll_bar_->visible()) return std::string{};
    const float content = scroll_bar_->max_offset() + scroll_bar_->bounds().height;
    return std::format("{:.0f}:{:.0f}:{:.0f}", content, scroll_bar_->bounds().height,
                       scroll_bar_->offset());
  }
  if (name == "font_scale") return std::format("{:.2f}", font_scale_);
  if (name == "selection") {
    // 选中文本（只读快照）——供自动化断言「拖选后拷出的是哪几个字」。
    // 无选区时返回空串（不回整屏：那是 `selected_text()` 的兼容行为，
    // 而本属性专门回答“选了什么”，混在一起会让断言写不出精确判据）。
    if (!has_selection()) return std::string{};
    return selected_text();
  }
  return Element::get_property(name);
}

auto Terminal::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "working_directory") {
    set_working_directory(std::string(value));
    return true;
  }
  if (name == "monospace") {
    set_monospace(value == "true" || value == "1");
    return true;
  }
  if (name == "tabs_visible") {
    set_tabs_visible(value == "true" || value == "1");
    mark_layout_dirty();
    return true;
  }
  if (name == "tabs_inset") {
    const auto parsed = parse_f64(value);
    if (!parsed.has_value()) return false;
    set_tabs_inset_x(static_cast<float>(*parsed));
    return true;
  }
  if (name == "add_button") {
    set_add_button_visible(value == "true" || value == "1");
    return true;
  }
  if (name == "font_scale") {
    set_font_scale(static_cast<float>(std::strtod(std::string(value).c_str(), nullptr)));
    return true;
  }
  return Element::set_property(name, value);
}

auto Terminal::invoke_action(std::string_view action, std::string_view argument) -> bool {
  if (action == "open_shell" || action == "shell") {
    open_shell();
    return true;
  }
  if (action == "run") {   // PTY 模式 = 送一行输入；行模式 = 跑一条命令
    run(std::string(argument));
    return true;
  }
  if (action == "send") {  // 原样送字节（自动化驱动按键序列用；`\r` 等用转义写）
    send_bytes(argument);
    return true;
  }
  if (action == "send_line") {   // 送一行并回车
    send_bytes(std::string(argument) + "\r");
    return true;
  }
  // —— 文本选择（2026-10-14，与 MarkdownView / CodeEditor 同一套动作名）——
  if (action == "select_all") {
    select_all();
    mark_dirty();
    return true;
  }
  if (action == "clear_selection") {
    clear_selection();
    mark_dirty();
    return true;
  }
  if (action == "copy") {
    // 与 `Ctrl+Shift+C` 同一路径（有选区拷选区，无选区拷整屏）。
    if (host() == nullptr) return false;
    const std::string text = selected_text();
    if (text.empty()) return false;
    return host()->host_set_clipboard_text(text);
  }
  if (action == "stop") {
    send_stop();
    return true;
  }
  if (action == "clear") {
    clear();
    return true;
  }
  if (action == "collapse") {
    // 面板收起（内置"收起"钮同一条链路；自动化/e2e 用）。
    if (on_request_collapse) {
      on_request_collapse();
      return true;
    }
    return false;
  }
  if (action == "new_session") {
    add_session(std::string(argument));
    return true;
  }
  if (action == "next_session") {
    cycle_session(true);
    return true;
  }
  if (action == "prev_session" || action == "previous_session") {
    cycle_session(false);
    return true;
  }
  if (action == "paste") {
    paste_clipboard();
    return true;
  }
  if (action == "copy") {
    // 兑现此前空转的 copy（写侧窄接口 2026-10-12 补齐）：
    // 复制能力的基础面——当前回整屏纯文本（选区建设中）。
    // 空屏/无宿主/写失败 → false 如实上报，不假装成功。
    const std::string picked = selected_text();
    if (picked.empty() || host() == nullptr) return false;
    return host()->host_set_clipboard_text(picked);
  }
  if (action == "scroll_to_end" || action == "scroll_bottom") {
    TerminalSession& target = current();
    if (target.screen != nullptr && target.scrollback_offset != 0) {
      target.scrollback_offset = 0;
      target.user_scrolled = false;
      mark_dirty();
      mark_layout_dirty();   // 滚动条几何同步重算（同滚轮路径的理由）
    }
    return true;
  }
  if (action == "close_session") {
    std::size_t index = active_;
    if (!argument.empty()) {
      index = static_cast<std::size_t>(std::strtoul(std::string(argument).c_str(), nullptr, 10));
    }
    return close_session(index);
  }
  if (action == "select_session") {
    set_active_session(
        static_cast<std::size_t>(std::strtoul(std::string(argument).c_str(), nullptr, 10)));
    return true;
  }
  if (action == "submit") {
    if (on_submit) on_submit(session_text(active_));
    return true;
  }
  return Element::invoke_action(action, argument);
}

auto Terminal::semantics_value() const -> std::string {
  const TerminalSession* target = session(active_);
  const std::string title = target != nullptr ? target->title : std::string{"-"};
  return std::format("{} | {} | {}", title, pty_active() ? "PTY" : "行模式",
                     current().running ? "运行中" : "空闲");
}

}  // namespace st::ui

// ── 组件登记（`st/ui/core/component_registry.hpp`）────────────────────────
//
// 一行一个组件，展开后包含**静态登记**（本 .o 进产物即在 main 前完成注册）
// 与**导入锚点**（`import_components<T>()` 取它的地址，把本 .o 拉进产物）。
// 所以：真的用到组件 → 自动注册；要按名字建 → 另调 import。
ST_UI_COMPONENT_IMPL(::st::ui::Terminal);
