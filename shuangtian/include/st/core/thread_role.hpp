#pragma once

/// **线程角色**：谁是 UI 主线程、当前是否处在「一帧之内」。
///
/// ## 为什么需要它
///
/// 帧路径（`Application::tick()` 及其派生的排版/绘制/事件派发）必须**只做短活**：
/// 任何同步阻塞——起子进程等输出、读大文件、睡眠、`future.get()`——都会把用户可见的
/// 交互冻住（实测：gallery 字形预热在主线程跑 40 秒，期间点击延迟 17~36ms 而帧本身
/// 只 5~6ms；gbcode 在主线程同步跑 `git status` 实测 513ms/次）。
///
/// 光有文档不够（「不要在主线程阻塞」写了没人执行）。这里给**框架级的两道闸**提供判据：
///
/// 1. **运行期告警**：`st::process::run` / `platform::sleep_ms` / `fs::read_text` 等
///    阻塞原语在**帧内**（`in_frame()`）执行且耗时超过阈值时打一条 WARN 日志
///    （带耗时与调用目标名）——它直接点名「谁阻塞了主线程」，而不是只说“这一帧慢”。
/// 2. **静态检查**：`st lint` 的 L23 禁止 `src/ui/` 与帧路径函数里同步起子进程/睡眠。
///
/// ## 为什么是 thread_local 而不是一个全局 atomic<thread::id>
///
/// `std::thread::id` 不能原子读写（`atomic<thread::id>` 不是标准形态）。而“当前线程
/// 是不是 UI 线程”“当前是不是帧内”天然是**每线程**的事实：`thread_local` 一次读就够，
/// 无锁、无争用、不会在后台任务上误报。
///
/// 未标记时（`st lint` / 单测 / CLI 这些不起 `Application` 的进程）`is_ui_thread()`
/// 返回 false、`in_frame()` 返回 false——**告警不会在非 UI 进程里刷屏**。

#include <cstdint>

namespace st::thread_role {

/// 把**当前线程**标记为 UI 主线程。由 `Application` 在其构造/启动时调用。
///
/// 只标一次即可（重复调用幂等）。同一个进程内有多个 `Application`（测试里的常见形态）
/// 时最后一次生效——这与“UI 线程就是跑 tick 的那个线程”的语义一致。
void mark_ui_thread() noexcept;

/// 当前线程是否被标记为 UI 主线程。
[[nodiscard]] auto is_ui_thread() noexcept -> bool;

/// 进程内是否**有人**标记过 UI 线程（用于“要不要做这项检查”的总开关判断）。
[[nodiscard]] auto ui_thread_known() noexcept -> bool;

/// 进入/离开「帧内」。由 `Application::tick()` 在入口/出口调用（RAII 见下方 `FrameScope`）。
///
/// 「帧内」= 从 `tick()` 开始到它返回：事件派发、声明式重组、排版、绘制、控制通道轮询
/// 全在里面。`pace_loop()`（节拍睡眠）**不在**帧内——那是合法的空等。
void set_in_frame(bool value) noexcept;

/// 当前线程是否处在 `Application::tick()` 之内。
[[nodiscard]] auto in_frame() noexcept -> bool;

/// RAII：进入一帧（异常/早退都能正确复位）。
class FrameScope {
 public:
  FrameScope() noexcept { set_in_frame(true); }
  ~FrameScope() noexcept { set_in_frame(false); }
  FrameScope(const FrameScope&) = delete;
  auto operator=(const FrameScope&) -> FrameScope& = delete;
  FrameScope(FrameScope&&) = delete;
  auto operator=(FrameScope&&) -> FrameScope& = delete;
};

/// 报告一次「UI 线程上的阻塞原语」——供阻塞原语的实现（`process::run` 等）调用。
///
/// 只有同时满足 `is_ui_thread() && in_frame()` 且耗时 >= `threshold_ms` 才会真的打日志，
/// 所以**热路径上的普通调用只是两次 thread_local 读 + 一次比较**。
///
/// @param what        原语名（如 "process::run"）
/// @param target      操作对象（如 "git status --porcelain" / 文件路径），可空
/// @param elapsed_ms  实测耗时（毫秒）
void report_blocking(const char* what, const char* target, double elapsed_ms) noexcept;

/// 阻塞告警阈值（毫秒）：低于它不报（一次 1~2ms 的文件读不算“阻塞”）。
inline constexpr double kBlockingWarnMs = 12.0;

/// 累计统计（给控制通道 `metrics` 用：**累计**不是单帧，跨帧读）。
struct BlockingStats {
  std::uint64_t count{0};      ///< 触发了告警的阻塞次数
  double max_ms{0.0};          ///< 其中最大的一次
};
[[nodiscard]] auto blocking_stats() noexcept -> BlockingStats;
void reset_blocking_stats() noexcept;

}  // namespace st::thread_role
