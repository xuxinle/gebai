// 平台边界：本文件集中封装系统进程 API（CONVENTIONS §2 R6 的受控例外——execvp/char* 边界）。
#include "st/core/process.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <ranges>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>

#include "st/core/fs.hpp"
#include "st/core/string.hpp"
#include "st/core/thread_role.hpp"
#include "st/core/time.hpp"
#include "process_env.hpp"   // merge_environment：子进程 env 覆盖语义的单一事实源（BACKLOG 315）

#if defined(__wasi__)
// WASI（WebAssembly）：**没有子进程**（无 fork/exec/spawn）。
// 全部公开接口保留（框架的 code 大面积调用它们，比如 `which()` 的探测），
// 行为如实报无能：`run`/`which`/`executable_path` 失败，`spawn_detached` 返回 0，
// `StreamHandle` 空实现。
// 这是「无桌面回退 headless」同一姿态：功能不可用，但编译与链接得通。
// （整个文件到这里为止，后面 Windows/POSIX 两块都不参与 wasm 编译。）

namespace st::process {

struct StreamHandle::Impl {};

StreamHandle::StreamHandle() = default;
StreamHandle::~StreamHandle() = default;
StreamHandle::StreamHandle(StreamHandle&&) noexcept = default;
auto StreamHandle::operator=(StreamHandle&&) noexcept -> StreamHandle& = default;

void StreamHandle::open(std::string_view /*program*/, const std::vector<std::string>& /*args*/,
                        std::string_view /*cwd*/, bool /*merge_stderr*/,
                        const std::map<std::string, std::string>& /*env*/) {
  error_ = "WASI 无子进程：StreamHandle 不可用";
}

auto StreamHandle::read_line(std::string& /*out*/) -> bool { return false; }

auto StreamHandle::read_some(char* /*buffer*/, std::size_t /*capacity*/) -> std::size_t { return 0; }

auto StreamHandle::write(std::string_view /*data*/) -> bool { return false; }
void StreamHandle::close_write() {}
auto StreamHandle::can_write() const noexcept -> bool { return false; }
auto StreamHandle::finish() -> int { return -1; }
void StreamHandle::terminate() {}
auto StreamHandle::valid() const noexcept -> bool { return false; }
auto StreamHandle::process_id() const noexcept -> std::uint64_t { return 0; }
auto StreamHandle::still_running() -> bool { return false; }
auto StreamHandle::error() const -> std::string_view { return error_; }

auto spawn_detached(const std::string& /*program*/) -> std::uint64_t { return 0; }
auto spawn_detached(const std::string& /*program*/, const std::vector<std::string>& /*args*/,
                    std::string_view /*workdir*/) -> std::uint64_t { return 0; }

auto run(std::string_view /*program*/, const std::vector<std::string>& /*args*/,
         const Options& /*options*/) -> Result<RunResult> {
  return unexpected(ErrorCode::Unsupported, "WASI 无子进程：run 不可用");
}

auto which(std::string_view /*program*/) -> std::optional<std::string> { return std::nullopt; }

auto executable_path() -> Result<std::string> {
  return unexpected(ErrorCode::Unsupported, "WASI 无 /proc/self/exe（无自启动路径概念）");
}

auto current_id() -> std::uint64_t { return 0; }

}  // namespace st::process

#else   // !defined(__wasi__)

#if defined(_WIN32)
// `windows.h` 默认把 `min`/`max` 定义成宏，会**静默破坏**所有 `std::min`/`std::max`/
// `std::numeric_limits<T>::max()` 调用点（报错文本是“C2589 非法标记”，离真正原因很远）。
// 必须在包含前关掉。
#define NOMINMAX 1
#include <process.h>
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
#endif

namespace st::process {
namespace {

#if defined(_WIN32)

/// UTF-8 → UTF-16（宽字符才是 Windows 的真 Unicode 接口；框架内部一律 UTF-8）。
[[nodiscard]] auto to_wide(std::string_view utf8) -> std::wstring {
  if (utf8.empty()) return {};
  const int needed =
      ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  if (needed <= 0) return {};
  std::wstring out(static_cast<std::size_t>(needed), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
  return out;
}

/// UTF-16 → UTF-8。
[[nodiscard]] auto to_utf8(std::wstring_view wide) -> std::string {
  if (wide.empty()) return {};
  const int needed = ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                           nullptr, 0, nullptr, nullptr);
  if (needed <= 0) return {};
  std::string out(static_cast<std::size_t>(needed), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed,
                        nullptr, nullptr);
  return out;
}

/// 按 MSVCRT 的参数解析规则给单个参数加引号。
///
/// **为什么必须自己写**：`CreateProcessW` 只收一整条命令行字符串，参数边界靠引号与反斜杠的约定
/// （引号前连续的反斜杠要成对翻倍，末尾反斜杠同理）。拼错不会报错，只会把编译器的路径参数
/// 截断或粘成两个参数——而 `C:\Program Files\...` 这类路径在本仓库里到处都是。
[[nodiscard]] auto quote_argument(std::wstring_view text) -> std::wstring {
  if (!text.empty() && text.find_first_of(L" \t\n\v\"") == std::wstring_view::npos) {
    return std::wstring(text);
  }
  std::wstring out;
  out.push_back(L'"');
  std::size_t backslashes = 0;
  for (const wchar_t ch : text) {
    if (ch == L'\\') {
      ++backslashes;
      continue;
    }
    if (ch == L'"') {
      out.append(backslashes * 2 + 1, L'\\');
      out.push_back(L'"');
      backslashes = 0;
      continue;
    }
    out.append(backslashes, L'\\');
    backslashes = 0;
    out.push_back(ch);
  }
  // 结尾的反斜杠必须成对：否则它会转义我们随后写入的收尾引号
  out.append(backslashes * 2, L'\\');
  out.push_back(L'"');
  return out;
}

/// 组成 `CreateProcessW` 的命令行（程序路径 + 逐个加引号的参数）。
[[nodiscard]] auto build_command_line(std::string_view program, const std::vector<std::string>& args)
    -> std::wstring {
  std::wstring line = quote_argument(to_wide(program));
  for (const auto& argument : args) {
    line.push_back(L' ');
    line.append(quote_argument(to_wide(argument)));
  }
  return line;
}

/// 环境变量条目的**比较键**（Windows 的环境变量名不区分大小写：`Path` 与 `PATH` 是同一个）。
[[nodiscard]] auto env_key(std::wstring_view entry) -> std::wstring {
  const std::size_t position = entry.find(L'=');
  std::wstring key(entry.substr(0, position == std::wstring_view::npos ? entry.size() : position));
  for (auto& ch : key) {
    if (ch >= L'a' && ch <= L'z') ch = static_cast<wchar_t>(ch - L'a' + L'A');
  }
  return key;
}

/// 构造子进程环境块（宽字符、双 NUL 结尾、按名排序）。
///
/// **为什么不能“直接追加同名变量”**：环境变量名大小写不敏感，追加会同时留下两份 `PATH`/`INCLUDE`，
/// 生效的是哪一份由内部查找顺序决定——表现为“明明注入了工具链环境，编译器却找不到头文件”。
/// 因此先剔除被覆盖的旧条目，再合并。剔除/拼接的**语义契约**与 POSIX 侧同源：
/// `src/core/process_env.hpp` 的 `merge_environment`（键匹配的平台差异——本侧
/// 大小写不敏感、POSIX 敏感——在那里参数化；本函数因宽字符/双 NUL/排序三处
/// 平台格式差异保留各自实现，但“同名键至多一份、overrides 优先”两侧行为一致）。
[[nodiscard]] auto build_environment(const std::map<std::string, std::string>& overrides)
    -> std::vector<wchar_t> {
  std::vector<std::wstring> entries;
  std::vector<std::wstring> replaced_keys;
  replaced_keys.reserve(overrides.size());
  for (const auto& [key, value] : overrides) {
    entries.push_back(to_wide(std::format("{}={}", key, value)));
    replaced_keys.push_back(env_key(entries.back()));
  }
  if (wchar_t* const source = ::GetEnvironmentStringsW(); source != nullptr) {
    for (const wchar_t* entry = source; *entry != L'\0'; entry += std::wcslen(entry) + 1) {
      if (std::ranges::find(replaced_keys, env_key(entry)) != replaced_keys.end()) continue;
      entries.emplace_back(entry);
    }
    (void)::FreeEnvironmentStringsW(source);
  }
  std::ranges::sort(entries);
  std::vector<wchar_t> block;
  for (const auto& entry : entries) {
    block.insert(block.end(), entry.begin(), entry.end());
    block.push_back(L'\0');
  }
  block.push_back(L'\0');
  return block;
}

/// CRLF → LF：Windows 的编译器输出行尾是 `\r\n`，原样带进错误信息/依赖清单会污染解析
/// （也保证同一个构建在三个平台上给出同样的文本）。
void normalize_newlines(std::string& text) {
  std::string cleaned;
  cleaned.reserve(text.size());
  for (std::size_t index = 0; index < text.size(); ++index) {
    if (text[index] == '\r' && index + 1 < text.size() && text[index + 1] == '\n') continue;
    cleaned.push_back(text[index]);
  }
  text = std::move(cleaned);
}

/// 系统错误码 → 可读消息。
[[nodiscard]] auto system_message(unsigned long code) -> std::string {
  return std::system_category().message(static_cast<int>(code));
}

/// 句柄的 RAII 包装（系统句柄是 `void*`，本文件是 CONVENTIONS §2 R6 的受控例外）。
struct Handle {
  Handle() = default;
  explicit Handle(HANDLE handle) noexcept : value_(handle) {}
  Handle(const Handle&) = delete;
  auto operator=(const Handle&) -> Handle& = delete;
  Handle(Handle&& other) noexcept : value_(other.value_) { other.value_ = nullptr; }
  auto operator=(Handle&& other) noexcept -> Handle& {
    if (this != &other) {
      reset(other.value_);
      other.value_ = nullptr;
    }
    return *this;
  }
  ~Handle() { reset(nullptr); }
  void reset(HANDLE next) noexcept {
    if (value_ != nullptr) (void)::CloseHandle(value_);
    value_ = next;
  }
  [[nodiscard]] auto get() const noexcept -> HANDLE { return value_; }

 private:
  HANDLE value_{nullptr};
};

/// 从管道读到 EOF（子进程退出后写端关闭，`ReadFile` 读到 0）。
void read_pipe_to_end(HANDLE pipe, std::string& sink) {
  std::array<char, 64 * 1024> buffer{};
  DWORD read = 0;
  while (::ReadFile(pipe, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr) != 0 &&
         read > 0) {
    sink.append(buffer.data(), read);
  }
}

/// 非 UTF-8 文本 → UTF-8（按本地 ANSI 代码页解释）。
///
/// **为什么需要**：Windows 上大量工具（MSVC 的 `cl.exe`、各种本地化 CLI）按本地代码页
/// （中文机器上是 GBK）写诊断信息，而管道拿到的是**原始字节**——直接当 UTF-8 用就是满屏乱码，
/// 而"编译失败"时最需要的就是那段信息。
/// 判定方式：先按 UTF-8 校验，通过就原样保留（本框架自己的子进程输出就是 UTF-8，
/// 例如 `st run gallery` 捕获的应用输出）；不通过才按 ANSI 转。
void normalize_encoding(std::string& text) {
  if (text.empty() || st::utf8_is_valid(text)) return;
  const int count = static_cast<int>(text.size());
  const int needed = ::MultiByteToWideChar(CP_ACP, 0, text.data(), count, nullptr, 0);
  if (needed <= 0) return;
  std::wstring wide(static_cast<std::size_t>(needed), L'\0');
  ::MultiByteToWideChar(CP_ACP, 0, text.data(), count, wide.data(), needed);
  text = to_utf8(wide);
}

#else

struct PipeSet {
  int read_fd{-1};
  int write_fd{-1};
};

[[nodiscard]] auto make_pipe(PipeSet& pipe) -> bool {
  int fds[2] = {-1, -1};
  if (::pipe(fds) != 0) return false;
  pipe.read_fd = fds[0];
  pipe.write_fd = fds[1];
  return true;
}

void close_fd(int& fd) {
  if (fd >= 0) {
    ::close(fd);
    fd = -1;
  }
}

[[nodiscard]] auto drain(int fd, std::string& sink, bool blocking) -> bool {
  std::array<char, 8192> buffer{};
  while (true) {
    const auto count = ::read(fd, buffer.data(), buffer.size());
    if (count > 0) {
      sink.append(buffer.data(), static_cast<std::size_t>(count));
      continue;
    }
    if (count == 0) return true;
    if (errno == EINTR) continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      if (!blocking) return true;
      pollfd entry{};
      entry.fd = fd;
      entry.events = POLLIN;
      if (::poll(&entry, 1, 100) <= 0) return true;
      continue;
    }
    return false;
  }
}

#endif

}  // namespace

auto spawn_detached(const std::string& program) -> std::uint64_t {
  return spawn_detached(program, {}, {});
}

auto spawn_detached(const std::string& program, const std::vector<std::string>& args,
                    std::string_view workdir) -> std::uint64_t {
#if defined(_WIN32)
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION child{};
  // 必须经 `build_command_line`：它按 MSVCRT 的规则给每个参数加引号。
  // 直接拿 `program` 当命令行会让带空格的路径（`C:\Program Files\…`）被拆成两个参数。
  std::wstring command = build_command_line(program, args);
  const std::wstring cwd = workdir.empty() ? std::wstring{} : to_wide(std::string(workdir));
  const BOOL created =
      ::CreateProcessW(nullptr, command.data(), nullptr, nullptr,
                       /*bInheritHandles=*/FALSE, /*dwCreationFlags=*/0, nullptr,
                       workdir.empty() ? nullptr : cwd.c_str(), &startup, &child);
  if (created == 0) return 0;
  const std::uint64_t pid = static_cast<std::uint64_t>(child.dwProcessId);
  (void)::CloseHandle(child.hProcess);   // 分离：不持有
  (void)::CloseHandle(child.hThread);
  return pid;
#else
  const pid_t forked = ::fork();
  if (forked < 0) return 0;
  if (forked == 0) {
    (void)::setsid();
    // 工作目录：子进程自己 chdir（失败就不换——总比不启动强）；
    // 不用 `posix_spawn` 的 file_actions：那需要把参数也换成 `argv` 数组的
    // 生命周期管理，而 `execv` 这条路径已在用，不新增第二套。
    if (!workdir.empty()) {
      const std::string dir(workdir);
      // 失败不处理（子进程照常启动，只是不换目录）；但 glibc 给 `chdir` 标了
      // `warn_unused_result`，`(void)` 强转在 GCC 下不再豁免——接住返回值才能等价表达这一语义。
      if (::chdir(dir.c_str()) != 0) {  // NOLINT(l14)
      }
    }
    std::vector<std::string> argv_storage;
    argv_storage.reserve(args.size() + 1);
    argv_storage.push_back(program);
    for (const auto& argument : args) argv_storage.push_back(argument);
    std::vector<char*> argv;
    argv.reserve(argv_storage.size() + 1);
    for (auto& entry : argv_storage) argv.push_back(entry.data());
    argv.push_back(nullptr);
    (void)::execv(program.c_str(), argv.data());
    ::_exit(127);
  }
  return static_cast<std::uint64_t>(forked);
#endif
}

auto run(std::string_view program, const std::vector<std::string>& args, const Options& options)
    -> Result<RunResult> {
  const std::int64_t start_ns = time::now_ns();
  const std::string program_text(program);

#if defined(_WIN32)
  // Windows 分支：`CreateProcessW` 直接启动，不经 cmd.exe。
  //
  // **为什么不能再用 `std::system`**（本文件曾经如此，四个问题都造成了实际故障）：
  // ① 整条命令行交给 cmd.exe 二次解析——`&`、`^`、`%VAR%`、`>` 都是 cmd 的元字符，
  //    编译器命令行里出现它们会被静默改写；
  // ② `cwd` 与 `env` 只能靠 `cd`/`set` 前缀拼接，参数里一旦含引号就拼错（而 `Options` 里的
  //    这两个字段在 Windows 上**被直接丢掉了**）；
  // ③ 输出重定向到**固定文件名**的临时文件——本框架默认并行编译，多个进程互相踩踏；
  // ④ 拿不到真实退出码，编译失败可能被当成成功。
  // 注意：`CreateProcessW` 的第二个参数是 `LPWSTR`（非 const）——它可能在原地修改缓冲区，
  // 因此命令行必须放在**可写**的 `std::wstring` 里。
  std::wstring command_line = build_command_line(program_text, args);
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION child{};
  Handle out_read;
  Handle out_write;
  Handle err_read;
  Handle err_write;
  bool inherit_handles = false;
  DWORD creation_flags = 0;
  if (options.capture_output) {
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;
    HANDLE raw_out_read = nullptr;
    HANDLE raw_out_write = nullptr;
    if (::CreatePipe(&raw_out_read, &raw_out_write, &attributes, 0) == 0) {
      return unexpected(ErrorCode::Io,
                        std::format("创建输出管道失败: {}", system_message(::GetLastError())));
    }
    out_read.reset(raw_out_read);
    out_write.reset(raw_out_write);
    // 读端不得继承：否则子进程自己再启动进程时会把读端一并传下去，读端永远不关闭 → 读线程死等
    (void)::SetHandleInformation(out_read.get(), HANDLE_FLAG_INHERIT, 0);
    if (!options.merge_stderr) {
      HANDLE raw_err_read = nullptr;
      HANDLE raw_err_write = nullptr;
      if (::CreatePipe(&raw_err_read, &raw_err_write, &attributes, 0) == 0) {
        return unexpected(ErrorCode::Io,
                          std::format("创建错误输出管道失败: {}", system_message(::GetLastError())));
      }
      err_read.reset(raw_err_read);
      err_write.reset(raw_err_write);
      (void)::SetHandleInformation(err_read.get(), HANDLE_FLAG_INHERIT, 0);
    }
    startup.dwFlags |= STARTF_USESTDHANDLES;
    startup.hStdOutput = out_write.get();
    startup.hStdError = options.merge_stderr ? out_write.get() : err_write.get();
    startup.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
    inherit_handles = true;
    // 输出已经重定向，子进程不需要控制台：不设该标志时，无控制台的宿主（服务/守护进程）下
    // 每个编译器进程都会创建/弹出一个控制台窗口，并行构建时刷屏。
    creation_flags |= CREATE_NO_WINDOW;
  }
  std::vector<wchar_t> environment_block;
  // `CreateProcessW` 的环境块参数是 `LPVOID`（非 const）：必须传可写指针（`data()` 即可）
  wchar_t* environment = nullptr;
  if (!options.env.empty()) {
    environment_block = build_environment(options.env);
    environment = environment_block.data();
    creation_flags |= CREATE_UNICODE_ENVIRONMENT;
  }
  const std::wstring working_directory = to_wide(options.cwd);
  const BOOL created =
      ::CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, inherit_handles ? TRUE : FALSE,
                       creation_flags, environment,
                       working_directory.empty() ? nullptr : working_directory.c_str(), &startup,
                       &child);
  const DWORD create_error = ::GetLastError();
  // 父进程立刻关掉写端：子进程退出后读端才会读到 EOF（否则读线程会永久阻塞在 ReadFile）
  out_write.reset(nullptr);
  err_write.reset(nullptr);
  if (created == 0) {
    return unexpected(ErrorCode::NotFound, std::format("无法启动 '{}': {}", program_text,
                                                       system_message(create_error)));
  }
  Handle process_handle(child.hProcess);
  Handle thread_handle(child.hThread);

  RunResult result;
  std::optional<std::jthread> out_reader;
  std::optional<std::jthread> err_reader;
  if (options.capture_output) {
    const HANDLE out_target = out_read.get();
    out_reader.emplace([&result, out_target]() { read_pipe_to_end(out_target, result.stdout_text); });
    if (!options.merge_stderr) {
      const HANDLE err_target = err_read.get();
      err_reader.emplace(
          [&result, err_target]() { read_pipe_to_end(err_target, result.stderr_text); });
    }
  }
  if (::WaitForSingleObject(process_handle.get(), INFINITE) == WAIT_FAILED) {
    return unexpected(ErrorCode::Internal, std::format("等待子进程失败 '{}': {}", program_text,
                                                       system_message(::GetLastError())));
  }
  // 子进程已退出 → 写端全部关闭 → 读线程读到 EOF 后自然结束（reset 即 join，不丢输出）
  out_reader.reset();
  err_reader.reset();

  DWORD exit_code = 0;
  if (::GetExitCodeProcess(process_handle.get(), &exit_code) == 0) {
    return unexpected(ErrorCode::Internal,
                      std::format("获取子进程退出码失败 '{}': {}", program_text,
                                  system_message(::GetLastError())));
  }
  result.exit_code = static_cast<int>(exit_code);
  normalize_newlines(result.stdout_text);
  normalize_newlines(result.stderr_text);
  normalize_encoding(result.stdout_text);
  normalize_encoding(result.stderr_text);
  result.elapsed_ms = (time::now_ns() - start_ns) / 1'000'000;
  // 主线程帧内同步起子进程 = 冻结界面（实测 `git status` 513ms/次）。
  // 这里只上报（日志 + 计数），不抛不拦——拦截的责任在调用方 / `st lint` L23。
  thread_role::report_blocking("process::run", program_text.c_str(),
                               static_cast<double>(result.elapsed_ms));
  return result;
#else
  PipeSet out_pipe;
  PipeSet err_pipe;
  if (options.capture_output) {
    if (!make_pipe(out_pipe)) return unexpected(ErrorCode::Io, "创建管道失败");
    if (!options.merge_stderr && !make_pipe(err_pipe)) {
      close_fd(out_pipe.read_fd);
      close_fd(out_pipe.write_fd);
      return unexpected(ErrorCode::Io, "创建管道失败");
    }
  }

  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  if (options.capture_output) {
    posix_spawn_file_actions_adddup2(&actions, out_pipe.write_fd, STDOUT_FILENO);
    if (!options.merge_stderr) {
      posix_spawn_file_actions_adddup2(&actions, err_pipe.write_fd, STDERR_FILENO);
    } else {
      posix_spawn_file_actions_adddup2(&actions, out_pipe.write_fd, STDERR_FILENO);
    }
    posix_spawn_file_actions_addclose(&actions, out_pipe.read_fd);
    posix_spawn_file_actions_addclose(&actions, out_pipe.write_fd);
    if (!options.merge_stderr) {
      posix_spawn_file_actions_addclose(&actions, err_pipe.read_fd);
      posix_spawn_file_actions_addclose(&actions, err_pipe.write_fd);
    }
  }
  if (!options.cwd.empty()) posix_spawn_file_actions_addchdir_np(&actions, options.cwd.c_str());

  std::vector<std::string> storage;
  storage.reserve(args.size() + 1);
  storage.push_back(program_text);
  for (const auto& argument : args) storage.push_back(argument);
  std::vector<char*> argv;
  argv.reserve(storage.size() + 1);
  for (auto& item : storage) argv.push_back(item.data());
  argv.push_back(nullptr);

  // 子进程环境：overrides 优先（BACKLOG 315 修复）——曾经是**追加式**：overrides 拼
  // 在 environ 之后，POSIX 的 `getenv` 取**首个**同名条目，注入的新值永远取不到
  // （覆盖已存在键时静默失效；Windows 侧 `build_environment` 一直是正确的剔除式）。
  // 现在两侧同语义：先剔除 environ 中被 overrides 命中的键再拼接，同名键至多一份。
  // POSIX 键大小写敏感（`Path` 与 `PATH` 是两个键），与 Windows 的不敏感匹配
  // （build_environment 里 env_key 归一）不同——这正是两平台的真实差异，由参数钉住。
  std::vector<std::string> env_storage;
  std::vector<char*> envp;
  char** base_env = environ;
  if (!options.env.empty()) {
    std::vector<std::string> inherited;
    for (char** item = environ; item != nullptr && *item != nullptr; ++item) {
      inherited.emplace_back(*item);
    }
    env_storage = merge_environment(inherited, options.env, /*case_insensitive=*/false);
    envp.reserve(env_storage.size() + 1);
    for (auto& item : env_storage) envp.push_back(item.data());
    envp.push_back(nullptr);
    base_env = envp.data();
  }

  pid_t child = -1;
  const int spawn_result =
      posix_spawnp(&child, program_text.c_str(), &actions, nullptr, argv.data(), base_env);
  posix_spawn_file_actions_destroy(&actions);
  if (options.capture_output) {
    close_fd(out_pipe.write_fd);
    close_fd(err_pipe.write_fd);
  }
  if (spawn_result != 0) {
    close_fd(out_pipe.read_fd);
    close_fd(err_pipe.read_fd);
    return unexpected(ErrorCode::NotFound,
                      std::format("无法启动 '{}': {}", program_text, std::strerror(spawn_result)));
  }

  RunResult result;
  bool reaped = false;
  if (options.capture_output) {
    const bool has_err = !options.merge_stderr;
    if (has_err) {
      std::array<pollfd, 2> entries{};
      entries[0].fd = out_pipe.read_fd;
      entries[0].events = POLLIN;
      entries[1].fd = err_pipe.read_fd;
      entries[1].events = POLLIN;
      bool out_done = false;
      bool err_done = false;
      while (!out_done || !err_done) {
        for (auto& entry : entries) entry.revents = 0;
        const int ready = ::poll(entries.data(), entries.size(), 200);
        if (ready < 0 && errno != EINTR) break;
        if ((entries[0].revents & (POLLIN | POLLHUP)) != 0) {
          (void)drain(out_pipe.read_fd, result.stdout_text, false);
        }
        if ((entries[1].revents & (POLLIN | POLLHUP)) != 0) {
          (void)drain(err_pipe.read_fd, result.stderr_text, false);
        }
        int status = 0;
        const pid_t waited = ::waitpid(child, &status, WNOHANG);
        if (waited == child) {
          (void)drain(out_pipe.read_fd, result.stdout_text, false);
          (void)drain(err_pipe.read_fd, result.stderr_text, false);
          out_done = true;
          err_done = true;
          reaped = true;
          result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        }
      }
    } else {
      (void)drain(out_pipe.read_fd, result.stdout_text, true);
    }
    close_fd(out_pipe.read_fd);
    close_fd(err_pipe.read_fd);
  }

  // 只在尚未回收时 waitpid——重复回收会以 ECHILD 失败并**把 status 留在 0**，
  // 从而把「失败退出码」错当成功（曾直接掩盖编译/链接失败）。
  if (!reaped) {
    int status = 0;
    pid_t waited = -1;
    do {
      waited = ::waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited == child) {
      result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    } else if (waited < 0) {
      return unexpected(ErrorCode::Internal,
                        std::format("等待子进程失败 '{}': {}", program_text, std::strerror(errno)));
    }
  }
  result.elapsed_ms = (time::now_ns() - start_ns) / 1'000'000;
  thread_role::report_blocking("process::run", program_text.c_str(),
                               static_cast<double>(result.elapsed_ms));
  return result;
#endif
}

// —— StreamHandle：长命令的实时输出 ——
//
// 两个平台共用的**对外语义**：open（非阻塞起进程）→ read_line（阻塞取行，给工作线程）
// → finish（回收 + 退出码）→ terminate（杀进程）。缓冲区逐字节组行，不依赖平台的
// 文本模式（否则 Windows 的 \r\n 会漏到显示层）。

struct StreamHandle::Impl {
#if defined(_WIN32)
  Handle process{};
  Handle pipe{};        // 读端（stdout+stderr 合并）
  Handle stdin_pipe{};  // 写端（子进程的 stdin；双向通信用）
#else
  int read_fd{-1};
  int write_fd{-1};     // 写端（子进程的 stdin；双向通信用）
  int child{-1};
#endif
  std::string pending{};   // 已读未成行的字节
  bool finished{false};
  int exit_code{0};
};

// 析构/移动**必须定义在 `Impl` 完整类型之后**：`unique_ptr<Impl>` 的析构器
// 内联展开时要 `sizeof(Impl)`，而头里只有一个前置声明（实测报 “incomplete type”）。
StreamHandle::StreamHandle() = default;
StreamHandle::~StreamHandle() = default;
StreamHandle::StreamHandle(StreamHandle&&) noexcept = default;
auto StreamHandle::operator=(StreamHandle&&) noexcept -> StreamHandle& = default;

void StreamHandle::open(std::string_view program, const std::vector<std::string>& args,
                        std::string_view cwd, bool merge_stderr,
                        const std::map<std::string, std::string>& env) {
  (void)merge_stderr;   // 两个平台都合并：终端要的是时间顺序
  impl_ = std::make_unique<Impl>();
  error_.clear();
  const std::string program_text(program);
#if defined(_WIN32)
  SECURITY_ATTRIBUTES attributes{};
  attributes.nLength = sizeof(attributes);
  attributes.bInheritHandle = TRUE;
  HANDLE raw_read = nullptr;
  HANDLE raw_write = nullptr;
  if (::CreatePipe(&raw_read, &raw_write, &attributes, 0) == 0) {
    error_ = "创建管道失败";
    impl_.reset();
    return;
  }
  impl_->pipe.reset(raw_read);
  Handle write_handle(raw_write);
  (void)::SetHandleInformation(impl_->pipe.get(), HANDLE_FLAG_INHERIT, 0);
  // stdin 管道（双向通信：LSP 写请求进去）。读端给子进程、写端留在父进程。
  HANDLE in_read = nullptr;
  HANDLE in_write = nullptr;
  if (::CreatePipe(&in_read, &in_write, &attributes, 0) != 0) {
    (void)::SetHandleInformation(in_write, HANDLE_FLAG_INHERIT, 0);
    impl_->stdin_pipe.reset(in_write);
  } else {
    in_read = nullptr;   // 建失败：退回继承父进程 stdin（与 POSIX 同一降级）
  }
  std::wstring command_line = build_command_line(program_text, args);
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdOutput = write_handle.get();
  startup.hStdError = write_handle.get();
  startup.hStdInput = in_read != nullptr ? in_read : ::GetStdHandle(STD_INPUT_HANDLE);
  PROCESS_INFORMATION child{};
  const std::wstring working_directory = to_wide(std::string(cwd));
  // 环境块：与 `run()` 同一构造（同名键只留覆盖值、按名排序、双 NUL 结尾）。
  // 空表时传 nullptr = 原样继承父进程环境。
  std::vector<wchar_t> environment_block;
  LPVOID environment = nullptr;
  DWORD creation_flags = CREATE_NO_WINDOW;
  if (!env.empty()) {
    environment_block = build_environment(env);
    environment = environment_block.data();
    creation_flags |= CREATE_UNICODE_ENVIRONMENT;
  }
  const BOOL created = ::CreateProcessW(
      nullptr, command_line.data(), nullptr, nullptr, TRUE, creation_flags, environment,
      working_directory.empty() ? nullptr : working_directory.c_str(), &startup, &child);
  const DWORD create_error = ::GetLastError();
  write_handle.reset(nullptr);   // 父进程立刻关写端：子进程退出后读端才 EOF
  if (in_read != nullptr) (void)::CloseHandle(in_read);   // 子进程已持有副本
  if (created == 0) {
    error_ = std::format("无法启动 '{}': {}", program_text, system_message(create_error));
    impl_.reset();
    return;
  }
  impl_->process.reset(child.hProcess);
  (void)::CloseHandle(child.hThread);
#else
  int fds[2] = {-1, -1};
  if (::pipe(fds) != 0) {
    error_ = "创建管道失败";
    impl_.reset();
    return;
  }
  impl_->read_fd = fds[0];
  const int write_fd = fds[1];
  // stdin 管道（双向通信：LSP 写请求进去）——不建时子进程继承父进程 stdin
  // （终端场景的行为，保持向后兼容）。
  int in_fds[2] = {-1, -1};
  const bool has_stdin_pipe = ::pipe(in_fds) == 0;
  if (has_stdin_pipe) impl_->write_fd = in_fds[1];
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, write_fd, STDOUT_FILENO);
  posix_spawn_file_actions_adddup2(&actions, write_fd, STDERR_FILENO);
  if (has_stdin_pipe) {
    posix_spawn_file_actions_adddup2(&actions, in_fds[0], STDIN_FILENO);
    posix_spawn_file_actions_addclose(&actions, in_fds[0]);
    posix_spawn_file_actions_addclose(&actions, in_fds[1]);
  }
  posix_spawn_file_actions_addclose(&actions, fds[0]);
  posix_spawn_file_actions_addclose(&actions, fds[1]);
  if (!cwd.empty()) posix_spawn_file_actions_addchdir_np(&actions, std::string(cwd).c_str());
  std::vector<std::string> storage;
  storage.reserve(args.size() + 1);
  storage.push_back(program_text);
  for (const auto& argument : args) storage.push_back(argument);
  std::vector<char*> argv;
  argv.reserve(storage.size() + 1);
  for (auto& item : storage) argv.push_back(item.data());
  argv.push_back(nullptr);
  // 环境（覆盖表为空时直接用父进程 environ；非空则按“同名只留一份、覆盖优先”合并——
  // 与 Windows 侧 `build_environment` 同一语义契约，见 `src/core/process_env.hpp`）。
  std::vector<std::string> environment_storage;
  std::vector<char*> environment_pointers;
  char** child_environment = environ;
  if (!env.empty()) {
    const std::vector<std::string> base = [&] {
      std::vector<std::string> collected;
      for (char** item = environ; item != nullptr && *item != nullptr; ++item) {
        collected.emplace_back(*item);
      }
      return collected;
    }();
    environment_storage = merge_environment(base, env, false);
    environment_pointers.reserve(environment_storage.size() + 1);
    for (auto& item : environment_storage) environment_pointers.push_back(item.data());
    environment_pointers.push_back(nullptr);
    child_environment = environment_pointers.data();
  }
  pid_t child = -1;
  // **让子进程自成进程组**（`SETPGROUP` + pgid 0）：这样 `terminate()` 的
  // `kill(-pid)` 能一次带走整组（含它 spawn 的孙进程）。
  // 为什么需要：语言服务器/终端命令常会再起子进程（索引器、`sh -c "cmd"`），
  // 只杀直接子进程时孙进程活着并**持有管道写端**——读线程永远等不到 EOF，
  // 表现是"点了停止没反应"（实测：`sh -c "read; sleep 30"` 拖满 30 秒）。
  posix_spawnattr_t attributes;
  posix_spawnattr_init(&attributes);
  (void)posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
  (void)posix_spawnattr_setpgroup(&attributes, 0);   // 0 = 以子进程 pid 建新组
  const int spawn_result =
      posix_spawnp(&child, program_text.c_str(), &actions, &attributes, argv.data(),
                   child_environment);
  posix_spawnattr_destroy(&attributes);
  posix_spawn_file_actions_destroy(&actions);
  (void)::close(write_fd);
  if (has_stdin_pipe) (void)::close(in_fds[0]);   // 父进程不读自己的 stdin 写端
  if (spawn_result != 0) {
    (void)::close(impl_->read_fd);
    if (impl_->write_fd >= 0) (void)::close(impl_->write_fd);
    impl_->write_fd = -1;
    error_ = std::format("无法启动 '{}': {}", program_text, std::strerror(spawn_result));
    impl_.reset();
    return;
  }
  impl_->child = child;
#endif
}

auto StreamHandle::read_line(std::string& out) -> bool {
  if (!impl_) return false;
  // 先在已缓冲的字节里找完整行（一次读可能含多行）
  const auto take_buffered = [this, &out]() -> bool {
    const std::size_t newline = impl_->pending.find('\n');
    if (newline == std::string::npos) return false;
    out = impl_->pending.substr(0, newline);
    if (!out.empty() && out.back() == '\r') out.pop_back();
    impl_->pending.erase(0, newline + 1);
    return true;
  };
  if (take_buffered()) return true;
  std::array<char, 4096> buffer{};
  while (true) {
#if defined(_WIN32)
    DWORD read = 0;
    if (::ReadFile(impl_->pipe.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &read,
                   nullptr) == 0 ||
        read == 0) {
      break;
    }
    impl_->pending.append(buffer.data(), read);
#else
    const auto count = ::read(impl_->read_fd, buffer.data(), buffer.size());
    if (count <= 0) {
      if (count < 0 && errno == EINTR) continue;
      break;
    }
    impl_->pending.append(buffer.data(), static_cast<std::size_t>(count));
#endif
    if (take_buffered()) return true;
  }
  // EOF：把最后一行（无换行结尾）也交出去
  if (!impl_->pending.empty()) {
    out = impl_->pending;
    impl_->pending.clear();
    if (!out.empty() && out.back() == '\r') out.pop_back();
    return true;
  }
  return false;
}

auto StreamHandle::read_some(char* buffer, std::size_t capacity) -> std::size_t {
  if (!impl_ || buffer == nullptr || capacity == 0) return 0;
  // 已有缓冲字节先交出去（与 `read_line` 共用 `pending`：两者混用也正确）。
  if (!impl_->pending.empty()) {
    const std::size_t take = std::min(capacity, impl_->pending.size());
    std::copy_n(impl_->pending.data(), take, buffer);
    impl_->pending.erase(0, take);
    return take;
  }
  while (true) {
#if defined(_WIN32)
    DWORD read = 0;
    if (::ReadFile(impl_->pipe.get(), buffer, static_cast<DWORD>(capacity), &read, nullptr) == 0) {
      return 0;
    }
    return static_cast<std::size_t>(read);
#else
    const auto count = ::read(impl_->read_fd, buffer, capacity);
    if (count < 0) {
      if (errno == EINTR) continue;
      return 0;
    }
    return static_cast<std::size_t>(count);
#endif
  }
}

auto StreamHandle::write(std::string_view data) -> bool {
  if (!impl_ || data.empty()) return impl_ != nullptr;
#if defined(_WIN32)
  if (impl_->stdin_pipe.get() == nullptr) return false;
  std::size_t offset = 0;
  while (offset < data.size()) {
    DWORD written = 0;
    const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(data.size() - offset, 64U * 1024U));
    if (::WriteFile(impl_->stdin_pipe.get(), data.data() + offset, chunk, &written, nullptr) == 0 ||
        written == 0) {
      return false;   // 管道断开（子进程死了）——调用方应如实上报
    }
    offset += written;
  }
  return true;
#else
  if (impl_->write_fd < 0) return false;
  std::size_t offset = 0;
  while (offset < data.size()) {
    // ⚠ **写管道必须屏蔽 SIGPIPE**：子进程已退出时向无读者的管道写会**直接杀进程**
    //（默认动作）。这不是理论风险：LSP server 崩溃后 IDE 继续发请求 = 整个编辑器
    // 突然消失（实测：测试进程 exit=141 = 128+SIGPIPE，汇总行都没来得及打）。
    // 做法：写前把 SIGPIPE 置 IGN，写后恢复原处置（只在**非默认**时恢复，避免
    // 频繁 syscall；`MSG_NOSIGNAL` 只能用于 socket，普通管道不适用）。
    const auto previous = ::signal(SIGPIPE, SIG_IGN);
    const auto count = ::write(impl_->write_fd, data.data() + offset, data.size() - offset);
    const int saved_errno = errno;
    if (previous != SIG_IGN) (void)::signal(SIGPIPE, previous);
    if (count < 0) {
      if (saved_errno == EINTR) continue;
      return false;   // 管道断开（EPIPE）或其它写错：如实返回，不静默
    }
    if (count == 0) return false;
    offset += static_cast<std::size_t>(count);
  }
  return true;
#endif
}

void StreamHandle::close_write() {
  if (!impl_) return;
#if defined(_WIN32)
  impl_->stdin_pipe.reset(nullptr);
#else
  if (impl_->write_fd >= 0) {
    (void)::close(impl_->write_fd);
    impl_->write_fd = -1;
  }
#endif
}

auto StreamHandle::can_write() const noexcept -> bool {
  if (!impl_) return false;
#if defined(_WIN32)
  return impl_->stdin_pipe.get() != nullptr;
#else
  return impl_->write_fd >= 0;
#endif
}

auto StreamHandle::finish() -> int {
  if (!impl_) return -1;
  // `terminate()` 可能已经回收过（`finished` 置位）——那时 `child` 已是 -1，
  // 再 `waitpid` 会拿到 ECHILD 并写坏 exit_code（实测：停止路径拿到错误的退出码）。
  if (!impl_->finished) {
#if defined(_WIN32)
    (void)::WaitForSingleObject(impl_->process.get(), INFINITE);
    DWORD code = 0;
    (void)::GetExitCodeProcess(impl_->process.get(), &code);
    impl_->exit_code = static_cast<int>(code);
#else
    if (impl_->child <= 0) {   // 已被 terminate 回收
      impl_->finished = true;
      return impl_->exit_code;
    }
    int status = 0;
    while (::waitpid(impl_->child, &status, 0) < 0 && errno == EINTR) {
    }
    impl_->exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif
    impl_->finished = true;
  }
  return impl_->exit_code;
}

void StreamHandle::terminate() {
  if (!impl_) return;
#if defined(_WIN32)
  (void)::TerminateProcess(impl_->process.get(), 1);
  // 唤醒阻塞中的读：关读端（Windows 上 `CancelIoEx` 亦可，关句柄更简单且够用）。
  impl_->pipe.reset(nullptr);
#else
  // ⚠ **先断流，再杀进程**（顺序不能反）：
  //
  // 1) `shutdown(SHUT_RD)` 让阻塞在 `read()` 的线程立刻返回 0。不用 `close`——
  //    close 会释放 fd 号，另一线程正读同一 fd 时可能读到刚被复用的新 fd
  //    （经典 use-after-close）。shutdown 只断流、不回收 fd，安全。
  // 2) 杀**进程组**而不是单进程：`sh -c "sleep 30"` 这类会把命令交给孙进程，
  //    只 SIGTERM 直接子进程时孙进程仍活着——实测"点了停止，界面卡 30 秒"。
  //    用 `kill(-pid)`（负号 = 进程组）把整组带走。
  // 3) SIGTERM → 有界等 200ms → SIGKILL：给 server 一点收尾时间（写日志、删临时文件），
  //    但不为它无限等——"停止"按钮必须真的停。
  if (impl_->read_fd >= 0) (void)::shutdown(impl_->read_fd, SHUT_RD);
  if (impl_->child > 0) {
    (void)::kill(-impl_->child, SIGTERM);
    (void)::kill(impl_->child, SIGTERM);
    for (int attempt = 0; attempt < 20; ++attempt) {
      int status = 0;
      const pid_t done = ::waitpid(impl_->child, &status, WNOHANG);
      if (done == impl_->child) {
        impl_->child = -1;   // 已回收：finish() 不再等
        impl_->finished = true;
        impl_->exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    (void)::kill(-impl_->child, SIGKILL);
    (void)::kill(impl_->child, SIGKILL);
  }
#endif
}

auto StreamHandle::valid() const noexcept -> bool { return impl_ != nullptr; }

auto StreamHandle::process_id() const noexcept -> std::uint64_t {
  if (!impl_ || impl_->finished) return 0;
#if defined(_WIN32)
  return static_cast<std::uint64_t>(::GetProcessId(impl_->process.get()));
#else
  return impl_->child > 0 ? static_cast<std::uint64_t>(impl_->child) : 0;
#endif
}

auto StreamHandle::still_running() -> bool {
  if (!impl_ || impl_->finished) return false;
#if defined(_WIN32)
  // 零超时等待：`WAIT_TIMEOUT` = 还活着；`WAIT_OBJECT_0` = 已退出（未回收）。
  return ::WaitForSingleObject(impl_->process.get(), 0) == WAIT_TIMEOUT;
#else
  if (impl_->child <= 0) return false;
  // `WNOHANG` 探测：
  // 返回 0 = 有子进程但尚未退出（还活着）；
  // 返回 child = 已退出（**此时已顺手回收**，必须置 `finished`，否则后续 `finish()`
  // 会对同一个 pid 再 `waitpid` 一次，拿到 ECHILD 并写脏退出码——与 `terminate()`
  // 里那段注释是同一个坑）。
  int status = 0;
  const pid_t reaped = ::waitpid(impl_->child, &status, WNOHANG);
  if (reaped == impl_->child) {
    impl_->finished = true;
    impl_->exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WIFSIGNALED(status);
    return false;
  }
  return reaped == 0;
#endif
}

auto StreamHandle::error() const -> std::string_view { return error_; }

namespace {
/// `which` 的缓存与锁（与 `which` 同寿命：进程级、进程退出即丢）。
// lint-allow: L8 进程级缓存（PATH 在一次构建内不变；与 g_hash_cache 同一口径）
std::mutex g_which_mutex{};
// lint-allow: L8 同上（与 mutex 配套的查找缓存）
std::unordered_map<std::string, std::optional<std::string>> g_which_cache{};

/// 真正走 PATH 的那一份（`which` 在它之上加缓存）。
[[nodiscard]] auto which_uncached(const std::string& name) -> std::optional<std::string> {
  const auto path = fs::read_env("PATH");
  if (!path) return std::nullopt;
#if defined(_WIN32)
  // Windows 的 PATH 分隔符是 `;`。用 `:` 切会得到“整条 PATH 当作一个目录”，
  // 于是**任何**查找都必然失败（编译器探测因此恒失败）；可执行文件还必须补扩展名
  // （PATH 里不会写 `g++.exe`），否则同样找不到。
  constexpr char kPathSeparator = ';';
  constexpr std::array<std::string_view, 4> kExtensions = {".exe", ".cmd", ".bat", ".com"};
#else
  constexpr char kPathSeparator = ':';
  constexpr std::array<std::string_view, 1> kExtensions = {""};
#endif
  for (const auto part : st::split(*path, kPathSeparator)) {
    if (part.empty()) continue;
    const std::string directory(part);
    for (const auto extension : kExtensions) {
      const std::string candidate = fs::join(directory, name + std::string(extension));
      if (fs::is_regular_file(candidate)) return candidate;
    }
  }
  return std::nullopt;
}
}  // namespace

auto which(std::string_view program) -> std::optional<std::string> {
  const std::string name(program);
  if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos) {
    return fs::is_regular_file(name) ? std::optional<std::string>(name) : std::nullopt;
  }
  // ## 缓存：同一个进程里 `which` 是热路径
  //
  // 每次调用要拆 PATH（本机 20+ 条目录）+ 对每条试 1~4 个扩展名 = 几十次
  // `is_regular_file`（每次一个 stat 系统调用）。而 `st` 在一次构建里会反复问
  // 同一批名字：`detect_compiler` 试 `g++`/`clang++`/`c++`，
  // `detail_link_only_flags_for` 试 `ld.lld`/`mold`，`resolve_toolchain` 再问一次……
  //
  // 缓存的正确性边界：构建**不安装工具**（它只消费现有编译器）。同一进程内
  // `st watch` 反复构建也不改变这一点。进程退出即丢——换编译器/装了 lld 后
  // 下一次 `st` 自然重探。这与 `detect_compiler` 已有的“只解析一次”同一口径。
  {
    const std::scoped_lock lock(g_which_mutex);
    if (const auto found = g_which_cache.find(name); found != g_which_cache.end()) return found->second;
  }
  const auto resolved = which_uncached(name);
  {
    const std::scoped_lock lock(g_which_mutex);
    g_which_cache.emplace(name, resolved);
  }
  return resolved;
}

auto executable_path() -> Result<std::string> {
#if defined(_WIN32)
  // 必须用宽字符版：`GetModuleFileNameA` 按**本地 ANSI 代码页**输出，中文/日文路径会被改写
  // （安装目录带非 ASCII 时，“重启自身”这类功能会指向一个不存在的路径）。
  std::array<wchar_t, 4096> buffer{};
  const DWORD length = ::GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
  if (length == 0) return unexpected(ErrorCode::Io, "无法获取可执行文件路径");
  return to_utf8(std::wstring_view(buffer.data(), static_cast<std::size_t>(length)));
#else
  std::array<char, 4096> buffer{};
  const auto length = ::readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
  if (length <= 0) return unexpected(ErrorCode::Io, "无法获取可执行文件路径");
  return std::string(buffer.data(), static_cast<std::size_t>(length));
#endif
}

auto current_id() -> std::uint64_t {
#if defined(_WIN32)
  // Windows 没有 `getpid()`（POSIX 接口）；对应的是 `GetCurrentProcessId()`。
  return static_cast<std::uint64_t>(::GetCurrentProcessId());
#else
  return static_cast<std::uint64_t>(::getpid());
#endif
}

}  // namespace st::process

#endif  // defined(__wasi__)
