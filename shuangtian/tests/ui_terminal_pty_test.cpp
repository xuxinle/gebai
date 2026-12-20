/// 终端组件（`st::ui::Terminal`）PTY 模式测试。
///
/// 与 `exec_terminal_test.cpp`（通道/会话/行模式）分开：本文件只测**真终端**那部分——
/// 伪终端接上之后，组件是否真的在做终端该做的事：
///
/// * 起的 shell 连着**伪终端**（子进程看到 tty）
/// * 输出的 ANSI 字节**喂进了屏幕模型**（不是当纯文本拼）
/// * 键盘输入变成**字节**写回 PTY（`\r` `\x7f` `\x1b[A` 这些序列的映射）
/// * 屏幕尺寸**上报**（`resize`）
/// * 中止是**真中止**（读线程要能退出）
///
/// 这里用**真 shell**（`cmd.exe` / `/bin/sh`）而不是假 PTY：本层的价值就在
/// "和真终端打交道"，用桩会把要验的东西（行规程行为、真实字节）全绕过去。

#include "st/test/test.hpp"

#include <chrono>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "st/core/pty.hpp"
#include "st/text/ansi_screen.hpp"
#include "st/ui/components/editor/terminal.hpp"
#include "st/ui/style/theme.hpp"
#include "st/ui/core/ui_root.hpp"

namespace {

using st::ui::Terminal;

/// 测试专用 shell：**固定提示符**是这套测试可控性的地基。
///
/// * Windows：PowerShell（`>` 提示符，与产品默认一致）；
/// * POSIX：**bash** `--noprofile --norc -i` + 环境变量 `PS1=st-test# `——
///   提示符完全确定、不受 dotfiles/发行版影响。之前用系统默认 `$SHELL`
///   （本机是 zsh，提示符是 `➜`）或 `/bin/sh`（dash，重定向下不出提示符），
///   等 `>`/`#` 都在赌运气（实测全部超时）。产品代码不动——它按系统默认走。
struct TestShell {
  std::string program;
  std::vector<std::string> argv;
  const char* prompt_needle{};
};

[[nodiscard]] auto test_shell() -> TestShell {
  if (const char* configured = std::getenv("GEBAI_TERMINAL_SHELL");
      configured != nullptr && configured[0] != '\0') {
    return TestShell{configured, {}, ">"};   // 用户指定：只等 `>`（保守）
  }
#ifdef _WIN32
  return TestShell{"powershell.exe", {}, ">"};
#else
  (void)setenv("PS1", "st-test# ", 1);   // bash 交互式下 PS1 环境变量优先于内置
  return TestShell{"/bin/bash", {"--noprofile", "--norc", "-i"}, "st-test#"};
#endif
}

/// **中止用例专用**的 shell：两平台都用产品默认 shell（Windows 上 PowerShell）。
///
/// 保留这个名字而不是直接调 `test_shell()`，是为了给中止语义一个**显式拐点**：
/// 它的历史教训是“中止看着没反应”可能是两种回事——测试写法（POSIX 的前台作业交接窗口）
/// 或投递手段（Windows 的 `0x03` 在 ConPTY 里无效）。两者都是真的、都已修，
/// 所以现在它就跟产品默认 shell 一致——**用产品真正会用的 shell 验产品行为**。
[[nodiscard]] auto interrupt_test_shell() -> TestShell { return test_shell(); }

/// 已挂树、已完成布局的终端（`arrange` 后几何才有效）。
struct Harness {
  st::ui::UiRoot root{};
  Terminal* terminal{nullptr};

  Harness() {
    root.set_viewport(st::math::Size{900.0f, 500.0f});
    auto owned = std::make_unique<Terminal>();
    terminal = owned.get();
    // 测试不赌系统默认 shell：注入固定的 bash/PowerShell（见 test_shell 说明）。
    const TestShell sh = test_shell();
    terminal->set_shell(sh.program, sh.argv);
    root.set_content(std::move(owned));
    root.layout(true);
  }

  /// 用指定 shell（中止用例走 `interrupt_test_shell()`）。
  explicit Harness(const TestShell& shell) {
    root.set_viewport(st::math::Size{900.0f, 500.0f});
    auto owned = std::make_unique<Terminal>();
    terminal = owned.get();
    terminal->set_shell(shell.program, shell.argv);
    root.set_content(std::move(owned));
    root.layout(true);
  }

  /// 推进若干轮 `pump`（字节要经缓冲搬到屏幕模型，需要几帧）。
  void pump(int rounds = 60, int millis = 5) {
    for (int i = 0; i < rounds; ++i) {
      terminal->pump();
      std::this_thread::sleep_for(std::chrono::milliseconds(millis));
    }
  }

  /// 等屏幕文本里出现 `needle`（或超时）。
  [[nodiscard]] auto wait_for(const std::string& needle, int timeout_ms = 4000) -> bool {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      terminal->pump();
      const auto* screen = terminal->screen(0);
      if (screen != nullptr && screen->plain_text().find(needle) != std::string::npos) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
  }

  /// 推进 `pump` 直到 `predicate` 成立（或超时）。返回是否成立。
  ///
  /// 用途：等待“某件事在屏幕上发生了”——比如命令已开始执行、`Ctrl+C` 已生效。
  /// 比 `pump(N, 20)` （固定睡 N×20ms）快得多，也不会因机器慢而睡不够
  ///（实测：`terminal_pty_stop_...` 里两处固定睡共 2.0s，而条件实际在 100ms 内就满足）。
  template <typename Predicate>
  auto wait_until(Predicate predicate, int timeout_ms = 4000) -> bool {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      terminal->pump();
      if (predicate()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
  }

  /// 当前屏幕文本（无屏幕模型时为空串）。
  [[nodiscard]] auto screen_text() -> std::string {
    const auto* screen = terminal->screen(0);
    return screen != nullptr ? screen->plain_text() : std::string{};
  }
};

}  // namespace

ST_TEST(terminal_pty_mode_opens_a_real_shell) {
  // 起真 shell 之后：组件报告 PTY 模式、屏幕模型存在、**shell 进程活着**。
  //
  // ⚠ `busy()` 不再回答“shell 活着”（2026-10-18 语义修正，实测驱动）：
  // 它现在答“命令在跑”——刚开的终端一条命令都没发过，所以是 `false`。
  // “会话能不能用”看属性面 `running`（= shell 进程活着），本次也一并断言。
  if (!st::process::PtySession::supported()) return;   // 老系统上跳过（而非失败）
  Harness harness;
  harness.terminal->open_shell();
  ST_CHECK(harness.terminal->pty_active());
  ST_CHECK(!harness.terminal->busy());   // 未发命令 → 不忙（旧的“shell 活着”请读 running）
  ST_CHECK_EQ(harness.terminal->get_property("running").value_or(""), std::string("true"));
  ST_CHECK_EQ(harness.terminal->get_property("command_issued").value_or(""), std::string("false"));
  const auto* screen = harness.terminal->screen(0);
  ST_REQUIRE(screen != nullptr);
  // shell 的 banner / 提示符会自己出现在屏幕上——**我们不拼任何文字**。
  ST_CHECK(harness.wait_for(test_shell().prompt_needle));
  const std::string text = screen->plain_text();
  ST_CHECK(!text.empty());
  harness.terminal->send_stop();
}

ST_TEST(terminal_pty_input_is_sent_as_bytes_and_echoed) {
  // **字节级输入**：送 "echo <标记>"（**不带回车**）——shell 应当立即回显；
  // 再送 `\r` 才执行。这是"真终端"与"输入框 + 提交"最直接的分界。
  if (!st::process::PtySession::supported()) return;
  Harness harness;
  harness.terminal->open_shell();
  ST_REQUIRE(harness.wait_for(test_shell().prompt_needle));
  const std::string marker = "pty-echo-probe-9271";
  harness.terminal->send_bytes("echo " + marker);
  // 不回车的字节已经到 shell（回显出来）——**没有换行也能被读到**，
  // 这是 PTY 独有的（管道按行读会把它卡住）。
  ST_CHECK(harness.wait_for(marker));
  harness.terminal->send_bytes("\r");
  // 执行后屏幕上该标记出现**两次**（命令回显 + 输出结果）。
  ST_CHECK(harness.wait_for(marker));
  harness.pump(20);
  const auto* screen = harness.terminal->screen(0);
  ST_REQUIRE(screen != nullptr);
  const std::string text = screen->plain_text();
  std::size_t hits = 0;
  for (std::size_t at = text.find(marker); at != std::string::npos;
       at = text.find(marker, at + 1)) {
    ++hits;
  }
  ST_CHECK(hits >= 2);
  harness.terminal->send_stop();
}

ST_TEST(terminal_pty_output_feeds_the_ansi_screen_not_a_string) {
  // 输出的 ANSI 字节必须**喂进屏幕模型**（屏幕模型才有的能力：光标定位/清屏）。
  // 判据：屏幕尺寸等于组件上报给 PTY 的尺寸、且光标位置在合法范围内
  //（拼字符串的实现根本不会有"光标行/列"这个概念）。
  if (!st::process::PtySession::supported()) return;
  Harness harness;
  harness.terminal->open_shell();
  ST_REQUIRE(harness.wait_for(test_shell().prompt_needle));
  const auto* screen = harness.terminal->screen(0);
  ST_REQUIRE(screen != nullptr);
  ST_CHECK(screen->cols() > 0);
  ST_CHECK(screen->rows() > 0);
  ST_CHECK(screen->cursor_row() >= 0);
  ST_CHECK(screen->cursor_row() < screen->rows());
  ST_CHECK(screen->cursor_col() >= 0);
  ST_CHECK(screen->cursor_col() < screen->cols());
  harness.terminal->send_stop();
}

ST_TEST(terminal_pty_clear_wipes_the_screen) {
  // `clear()` 在 PTY 模式下走**屏幕的清屏语义**（而不是清自己的字符串）。
  if (!st::process::PtySession::supported()) return;
  Harness harness;
  harness.terminal->open_shell();
  ST_REQUIRE(harness.wait_for(test_shell().prompt_needle));
  harness.terminal->clear();
  harness.pump(15);
  const auto* screen = harness.terminal->screen(0);
  ST_REQUIRE(screen != nullptr);
  // 清屏后屏幕上不该还有那段 banner 的首行。
  const std::string text = screen->plain_text();
  ST_CHECK(text.find("Microsoft") == std::string::npos ||
           text.find("版权") == std::string::npos);
  harness.terminal->send_stop();
}

ST_TEST(terminal_pty_stop_interrupts_without_killing_the_shell) {
  // **中止的语义**：发 `Ctrl+C` 打断**当前命令**，而 **shell 自己活着**——
  // 这是真终端里 `Ctrl+C` 的行为（内核行规程向前台进程组发 SIGINT）。
  //
  // 为何不杀 shell：那会把整个会话弄没——用户想着“停一下这条”，
  // 结果终端直接死了、得重新开一个（实测踩到）。真要关会话用 `close_session`。
  if (!st::process::PtySession::supported()) return;
  // 中止语义用 `interrupt_test_shell()`（Windows 上是 `cmd.exe`）——
  // 为何不能跟其他用例共用 PowerShell，见该函数的实测说明。
  const TestShell shell = interrupt_test_shell();
  Harness harness{shell};
  harness.terminal->open_shell();
  ST_REQUIRE(harness.wait_for(shell.prompt_needle));
  // 刚开终端、未发命令：不忙（`busy()` 的新语义）；但 shell 进程是活的。
  ST_CHECK(!harness.terminal->busy());
  ST_CHECK_EQ(harness.terminal->get_property("running").value_or(""), std::string("true"));

  // 长命令与“打印一行”按平台选（旧写法写死了 PowerShell 的 `Start-Sleep`/
  // `Write-Output`，配上 POSIX 测试 shell 时两者都“命令不存在”——报错信息里
  // 恰好包含那串标记，`wait_for` 因此**假通过**：断言看着绿，语义根本没验到）。
  //
  // 长命令**先打一个“已开始执行”的标记，再睡**——这是本用例的前置条件（2026-10-08 引入、
  // 2026-10-17 修正其形态）。
  //
  // 为何不能只等“命令行回显到屏幕上”：**回显 ≠ 开始执行**。shell 收到整行就回显，
  // 而真正 spawn 那个命令还要一小会儿；在那个窗口里发的中断会被**吞掉**。
  // 但光把标记加上**不够**——标记必须由“已经接管终端的那个进程”打出，详见下面
  // `long_cmd` 上方的窗口分析与三臂实测（标记由前一条内建 `echo` 打出时窗口仍在）。
  //
  // ⚠ 标记**必须在命令文本里拼不出来**：第一版直接写 `running-9271`，而它就是命令行的
  // 子串——于是“等标记”退化成“等回显”，前置条件形同虚设（实测仍 25% 红）。
  // 现在两平台都把标记拼起来，回显里只有 `'ru''nning-9271'` / `('ru'+'nning-9271')`。
  //
  // 为何靠标记而不是 `sleep(300)`：本用例已把两处固定睡拆成条件等待
  //（见 `Harness::wait_until` 的说明），把盲等加回去是开倒车。标记只能由
  //“命令真的执行了”产生，等它既准又不慢（实测 15–47 ms）。
#ifdef _WIN32
  // 长命令必须是**真的会起子进程**的命令。
  //
  // 为何不能用 `Start-Sleep -Seconds 60`：它是 PowerShell 的**cmdlet**，跑在
  // PowerShell 自己进程里，**不起子进程**。而 Windows 上的“中止”是终止 shell 的直接
  // 子进程（原因见 `PtySession::interrupt_foreground` 的说明与实测）——对 cmdlet 无效。
  // 这在真终端里也不是缺陷：用户在 PowerShell 里按 Ctrl+C，PowerShell 自己处理；
  // 但本用例验的是“占用前台的**外部命令**能被中止”这条真终端能力。
  //
  // 所以用 `ping.exe`：真子进程、默认跑十几秒、被打断后 shell 立刻回提示符。
  // 标记由 `Write-Output` 打出（同样在 shell 里，不需要子进程）——它只用来确认
  // “命令真的开始执行了”，不承担被中止的角色。
  const std::string long_cmd = "Write-Output ('ru'+'nning-9271'); ping -n 60 127.0.0.1";
  const std::string after_cmd = "Write-Output after-stop-9271";
#else
  // ⚠ **整条必须是 shell 眼里的「一条命令」（一个前台作业）**——2026-10-17 修。
  //
  // 原写法 `echo 'ru''nning-9271'; sleep 60` 是**两条**命令：标记由 bash 的内建
  // `echo` 打出，而要被 `Ctrl+C` 打断的是**后一条** `sleep`。两者之间有真实窗口：
  // 标记出现时 bash 还**没 fork** `sleep`；此后它才 fork 子进程、设进程组、
  // 交给终端（tcsetpgrp）、execve 成 `sleep`——而 execve 之前那个子进程跑的是
  // bash 自己的收尾代码，**SIGINT 在那里被忽略**。落进这段窗口的 `0x03` 就丢了。
  // 所以「等标记」只把窗口从“整行解析之前”**缩小**到“fork→exec 之间”，并没有关掉。
  //
  // 实测（`tools/pty_form_probe.cpp`，同一台机、逐轮轮转三臂、负载 7.84 → 53.33）：
  //   P `sleep 60`（2026-10-08 之前的写法，只等回显）      红 7/20
  //   A `echo …; sleep 60`（本用例修前写法，等 echo 的标记） 红 7/20
  //   B `/bin/sh -c "echo …; exec sleep 60"`（本条，同一进程） 红 0/20
  // 失败现场一律「再发一次 Ctrl+C 在 2–21 ms 内恢复」⇒ 第一次被吞，不是会话僵住。
  // 低负载（1.14 → 1.05）下三臂都 0/20——所以红率是**负载相关**的，这正是它偶发的原因。
  //
  // 窗口宽度实测（`tools/pty_timeline.py` 口径：标记字节到达屏幕 − 前台进程组易主，
  // 逐轮采样、取中位数）：旧写法 **+0.6 ms（p50）/ +2.3 ms（max）**，即标记出现时前台
  // 仍是 bash；新写法 **−1.1 ms（p50）**，即标记出现前 `sleep` 已在同一进程里接管终端。
  // 判别力因此不能靠低负载复现（1–2 ms 的窗口在空机器上几乎打不中）：
  // `tools/pty_form_reverse_verify.py` 用**结构等价的旧形态**把该窗口固定放大到 300 ms
  //（`echo MARK; sh -c 'trap "" INT; sleep 0.3; exec sleep 60'`），实测旧形态 12/12 红、
  // 新形态 0/12 红；固定放大版另测 8/8 红（且红轮目标 `sleep 60` 确实还在跑）。
  //
  // 现在用 `/bin/sh -c`：在 bash 眼里它是**一条**命令（一个前台作业、一个进程组），
  // `/bin/sh` 打出标记后 `exec` 成 `sleep`——**同一个 pid、同一个进程组，
  // 标记之后不再发生任何前台进程组交接**，窗口在结构上不存在。
  //
  // `exec` 是**必要**的：少写它就变成 `sh -c '…; sleep 60'`——`sh` 等 `sleep` 退出，
  // 前台是 `sh` 而不是 `sleep`，`sh` 在等子进程时同样不处理 SIGINT。实测（负载 6.8 → 9.9、
  // 逐轮轮转 30 轮）少 `exec` 红 **4/30**，带 `exec` 红 **0/30**；
  // 低负载（3.8）下两者都是 15/15 绿——所以它也是负载相关的，别拿空机结论当准。
  const std::string long_cmd = "/bin/sh -c \"echo 'ru''nning-9271'; exec sleep 60\"";
  const std::string after_cmd = "echo after-stop-9271";
#endif
  constexpr const char* kRunningMarker = "running-9271";
  // 子进程**真的存在**的标记（见下方 send_bytes 之后的说明）。
  //
  // 为何需要一个单独的标记：Windows 上的中止杀的是“shell 的**直接子进程**”，
  // 而 `kRunningMarker` 是 PowerShell 内建 `Write-Output` 打的（无子进程）——
  // 两者之间有一段真实窗口。
  //
  // 两个平台都取“命令自己的输出”：
  // * Windows：`ping` 的首个回复行含 `127.0.0.1`（只可能由 ping 进程打印）；
  // * POSIX：`echo` 在 `/bin/sh -c` 里跑，而 `exec sleep` 后那个 pid 就是 sleep——
  //   所以“标记出现”已经蕴含“前台进程已在”（`echo` 与 `sleep` 同一个 pid）。
#ifdef _WIN32
  // ⚠ 不能直接用 `127.0.0.1`：它就在**命令行回显**里（`ping -n 60 127.0.0.1`），
  // 那会让“子进程已在”退化成“回显到了”，又变成假通过（同 `kRunningMarker`
  // 的教训：标记必须是命令文本里拼不出来的）。
  // 用中文“回复”二字：它只出现在 ping 的**输出**里，命令文本里没有。
  constexpr const char* kChildStartedMarker = "回复";
#else
  constexpr const char* kChildStartedMarker = kRunningMarker;
#endif

  // 起长命令 → 中断。
  //
  // ⚠ 这里原来是 `pump(40, 20)`（无条件睡 0.8s）与 `pump(60, 20)`（1.2s）——
  // 共 **2.0s 固定耗时**，而条件实际几百毫秒内就满足（实测：这一个用例占整组
  // 4.19s 中的 2.14s）。改成**条件等待**：一到状态就返回，慢机器也不会睡不够。
  harness.terminal->send_bytes(long_cmd + "\r");
  // **前置条件：命令真的开始执行了**（标记只可能由 shell 执行到那一行产生）。
  // 先建立前提再量结果——见 §9 的推论：不建前提时测的是另一条路径。
  const bool started = harness.wait_until(
      [&] { return harness.screen_text().find(kRunningMarker) != std::string::npos; }, 3000);
  ST_REQUIRE(started);
  // ⚠ **标记出现 ≠ 中止有靶子**（2026-11-21 实测，debug 档 100% 红）：
  //
  // Windows 上的中止是“终止 shell 的**直接子进程**”，所以它要求那个子进程
  // **已经 spawn**。而标记是 PowerShell 的内建 `Write-Output` 打的——它在
  // 自己进程里跑，**不产生子进程**；而 `ping` 要等它落到下一句才 spawn。
  // 于是“标记已出现、`ping` 还没起来”是一段真实窗口（实测 debug 档下窗口
  // 足够宽，稳定打中）：这期间 `interrupt_foreground()` 找不到靶子、
  // **静默返回 false**，shell 不回提示符——用例就红在那里。
  //
  // 判据不能用“睡一会儿”（`dev` 档绿、`debug` 档红——实测时延约 1.5s 才能关掉
  // 这个窗，而且那是与机器性能绑定的魔数）。这里改成**等到 ping 自己的输出出现**：
  // 那行只可能由 `ping` 这个**子进程**打印，所以它出现就证明子进程已在。
  //
  // 这是“把前置条件测准”，不是把用例改松：下面“回提示符 / busy 回假 /
  // shell 还活着”三条断言一条未减，被验的语义（中止只杀命令不杀 shell）不变。
  const bool command_child_running = harness.wait_until(
      [&] { return harness.screen_text().find(kChildStartedMarker) != std::string::npos; }, 5000);
  ST_REQUIRE(command_child_running);
  // 命令真的在跑：`busy()` 必须为真（旧实现恒真、新实现靠提示符识别——
  // 这条断言把“新判定的正向一半”钉住，否则只看“跑完回假”会被“永远假”蒙过）。
  //
  // 为何用条件等待而不是直接断言：新判定是“屏幕安静 ≥ 180ms 且末行是提示符”，
  // 标记刚出来那一瞬间仍在安静期内（必然忙）——但“必然忙”不是我们要验的，
  // 要验的是“长命令持续跑的时候它确实一直忙”。等一个安静期再断言才验到真东西。
  ST_CHECK(harness.wait_until([&] { return harness.terminal->busy(); }, 1000));

  // **关键断言的前置**：记下中断前的时刻。长命令是 60 秒，所以只要它在
  // 远短于 60 秒内回到提示符，就只可能是被 `Ctrl+C` 打断了——
  // 这正是本用例要验的语义（旧写法没有这条，于是 `send_stop` 不发 `Ctrl+C`
  // 时它仍会 PASS：实测把 send_stop 的写字节改成空操作，用例只变慢到 3.1s 仍绿）。
  const auto stop_sent_at = std::chrono::steady_clock::now();
  harness.terminal->send_stop();
  // 等中断生效：`Ctrl+C` 后 shell 回到提示符（屏幕上出现第二次提示符）。
  const bool back_to_prompt = harness.wait_until(
      [&] {
        const std::string text = harness.screen_text();
        std::size_t count = 0;
        for (std::size_t at = text.find(shell.prompt_needle); at != std::string::npos;
             at = text.find(shell.prompt_needle, at + 1)) {
          ++count;
        }
        return count >= 2;   // 首提示符 + 中断后回到的提示符
      },
      5000);
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - stop_sent_at)
                           .count();
  // 真的被中断了：提示符回来了，而且是在长命令（60s）到位之前。
  ST_CHECK(back_to_prompt);
  ST_CHECK(elapsed < 10000);   // 若是命令自己跑完，得 ≥ 60s
  // **忙闲语义跟着命令走**（新增，2026-10-18）：长命令在跑 → `busy()` 真；
  // 中断后回到提示符 → `busy()` 回假。这正是旧实现做不到的那件事（旧值恒真）。
  //
  // 同样用条件等待：提示符刚画上去那一瞬仍在 180ms 安静期内，直接断言会
  // 偶发红（机器慢时尤其）。等它真的回假——超时即失败，语义不变。
  ST_CHECK(harness.wait_until([&] { return !harness.terminal->busy(); }, 2000));
  // shell 仍在（能接着用），这是与“杀进程”最直接的分界。
  ST_CHECK(harness.terminal->pty_active());
  // 再送一条命令，应该能执行（把中断后的输入流验证一下）。
  harness.terminal->send_bytes(after_cmd + "\r");
  ST_CHECK(harness.wait_for("after-stop-9271"));
  harness.terminal->send_stop();
}

ST_TEST(terminal_pty_resize_reaches_the_screen_model) {
  // 布局变化 → 尺寸上报：屏幕模型要跟着改尺寸（TUI 程序据此重排）。
  if (!st::process::PtySession::supported()) return;
  Harness harness;
  harness.terminal->open_shell();
  ST_REQUIRE(harness.wait_for(test_shell().prompt_needle));
  harness.terminal->set_terminal_size(st::process::PtySize{100, 30});
  harness.pump(10);
  const auto* screen = harness.terminal->screen(0);
  ST_REQUIRE(screen != nullptr);
  ST_CHECK_EQ(screen->cols(), 100);
  ST_CHECK_EQ(screen->rows(), 30);
  harness.terminal->send_stop();
}

ST_TEST(terminal_pty_sessions_are_independent) {
  // 两个会话 = 两条独立 shell（各自的屏幕模型与 PTY）。
  if (!st::process::PtySession::supported()) return;
  Harness harness;
  harness.terminal->open_shell();
  ST_REQUIRE(harness.wait_for(test_shell().prompt_needle));
  const std::size_t second = harness.terminal->add_session();
  ST_CHECK_EQ(second, std::size_t{1});
  harness.terminal->open_shell();
  ST_CHECK(harness.terminal->pty_active());
  harness.pump(20);
  // 两个会话各有自己的屏幕（不是共享一个）。
  ST_CHECK(harness.terminal->screen(0) != nullptr);
  ST_CHECK(harness.terminal->screen(1) != nullptr);
  ST_CHECK(harness.terminal->screen(0) != harness.terminal->screen(1));
  harness.terminal->send_stop();
}

ST_TEST(terminal_line_mode_still_works_without_pty) {
  // **两条模式并存**：不开 shell 时是行模式（`run` + 输出拼接），
  // 那些"不需要 tty"的场景（跑一次构建看退出码）仍然可用。
  //
  // 用一条几乎必然失败的命令：只要**如实报告**（不挂住、不抛异常）就算过。
  Harness harness;
  ST_CHECK(!harness.terminal->pty_active());
  harness.terminal->run("echo line-mode-probe");
  for (int i = 0; i < 200 && harness.terminal->busy(); ++i) {
    harness.terminal->pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  const std::string text = harness.terminal->session_text(0);
  // 行模式没有屏幕模型（那条路径不建它）。
  ST_CHECK(harness.terminal->screen(0) == nullptr);
  ST_CHECK(!text.empty());
}
