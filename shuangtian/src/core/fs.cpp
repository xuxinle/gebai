#include "st/core/fs.hpp"
#include "st/core/fs_time.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <cstdlib>
#include <filesystem>
#include <array>
#include <system_error>
#include <thread>
#include <vector>
#include <optional>

#include "st/core/string.hpp"
#include "st/core/fs_map.hpp"
#include "st/core/thread_role.hpp"
#include "st/core/time.hpp"

namespace st::fs {
namespace {

/// UTF-8 文本 → 文件系统路径。
///
/// **这是全框架路径处理的唯一入口**，跨平台语义就钉在这里：
/// 本框架对外一律用 **UTF-8 `std::string`** 表示路径；但 Windows 上
/// `std::filesystem::path(std::string)` 会按**本地 ANSI 代码页**解释（如 GBK），
/// 于是含中文的路径会直接找不到文件（Linux 上却一切正常——典型的“写的人测不出来”的缺陷）。
/// Windows 必须显式从 UTF-8 转为宽字符（宽字符才是它的真 Unicode 接口）。
[[nodiscard]] auto to_path(std::string_view utf8) -> std::filesystem::path {
#if defined(_WIN32)
  // **绝不允许抛异常**：路径字符串的来源极杂（PATH 环境变量、外部清单、命令行），
  // 只要其中任何一条含非法 UTF-8 字节（例如安装器写下的 GBK 目录名），
  // MSVC 的 `path(u8string)` 就会抛 `filesystem_error`——而本函数在"判断文件存不存在"
  // 这类纯查询路径上被调用，于是**整个进程直接 terminate**。
  // 实测：`st build --toolchain=mingw`（编译器不在 PATH 里，要逐条扫 PATH）因此 abort，
  // 连错误信息都来不及输出。排错成本极高，故此处宁可退化为“按字节放宽”也不抛：
  // 最差结果是“找不到那个文件”（正常的 NotFound），而不是“工具无声崩掉”。
  try {
    return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
  } catch (const std::exception&) {
    // 非法 UTF-8：逐字节放宽（字节值保留，不解释为多字节序列）
  }
  std::wstring widened;
  widened.reserve(utf8.size());
  for (const char byte : utf8) {
    widened.push_back(static_cast<wchar_t>(static_cast<unsigned char>(byte)));
  }
  return std::filesystem::path(std::move(widened));
#else
  return std::filesystem::path(utf8);
#endif
}

/// 文件系统路径 → UTF-8 文本（返回的永远是 UTF-8，不会因为平台而变编码）。
///
/// **同样不得抛异常**：Windows 上宽→窄（`generic_string()`）会按本地代码页转换，
/// 遇到代码页表达不了的字符就抛 `filesystem_error`。实测：`st test` 在扫描源码目录时
/// 因某个文件名转不过去而直接 abort（连测试都没开始跑）；同时它也是**编码错误**——
/// 中文路径会变成 GBK 字节流，与“路径一律 UTF-8”的契约相抵。
[[nodiscard]] auto to_utf8(const std::filesystem::path& path) -> std::string {
  try {
    const std::u8string encoded = path.generic_u8string();
    return std::string(encoded.begin(), encoded.end());
  } catch (const std::exception&) {
#if defined(_WIN32)
    // 宽串含非法 UTF-16（语言对代理项）：退化为“字节保留”，路径会被当不存在处理
    const std::wstring& wide = path.native();
    std::string narrow;
    narrow.reserve(wide.size());
    for (const wchar_t unit : wide) {
      narrow.push_back(static_cast<char>(static_cast<unsigned char>(unit & 0xFFU)));
    }
    return narrow;
#else
    // POSIX：native 本身就是字节串（char），“字节保留”直接取原值
    return path.native();
#endif
  }
}

namespace sys = std::filesystem;

/// 内部沿用原名（实现委托给上面的 `to_path`/`to_utf8`，避免大范围重命名）。
[[nodiscard]] auto to_std_path(std::string_view path) -> sys::path { return to_path(path); }

}  // namespace

auto open_file(std::string_view path, const char* mode) -> std::FILE* {
#if defined(_WIN32)
  // UTF-8 → 宽字符（与全框架同一入口，不另造转换）→ `_wfopen`（真 Unicode 接口）。
  const sys::path wide_path = to_std_path(path);
  // mode 是常量小串（"rb"/"wb"/"ab"），逐字符放宽即可。
  std::wstring wide_mode;
  for (const char* cursor = mode; *cursor != '\0'; ++cursor) {
    wide_mode.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*cursor)));
  }
  return ::_wfopen(wide_path.c_str(), wide_mode.c_str());
#else
  // POSIX：路径本就是字节串，UTF-8 直接可用。
  return std::fopen(std::string(path).c_str(), mode);
#endif
}

namespace {

[[nodiscard]] auto from_std_path(const sys::path& path) -> std::string { return to_utf8(path); }

[[nodiscard]] auto io_error(std::string_view what, std::string_view path, const std::error_code& ec) -> Error {
  return make_error(ErrorCode::Io,
                    std::string(what).append(" '").append(path).append("': ").append(ec.message()));
}

/// stdio 句柄 RAII（**全部**字节与文本读写都走它）。
///
/// ## 为何不能直接 `std::fopen(path.c_str(), mode)`（真缺陷，实测）
///
/// `std::fopen` 收的是 **`char*`**：Windows 上它按**本地 ANSI 代码页**（如 GBK）
/// 解释这个字节串，而本框架对外一律用 **UTF-8** 表示路径（见 `to_path` 的长注释）。
/// 两者一旦不一致，**含中文/中文标点的目录就打不开任何文件**——而症状会跑成
/// “文件不存在 / open failed”，完全看不出是编码问题。
///
/// 实测（本机，路径含中文与全角逗号）：
///
/// | 调用 | 含中文目录 | 纯 ASCII 目录 |
/// |---|---|---|
/// | `create_directories`（走 `std::filesystem` → 宽字符）| ✓ | ✓ |
/// | **`write_bytes` / `read_bytes` / `read_span`（本类）** | **✗ open failed** | ✓ |
///
/// 桌面端物化用的正是 `read_span`（读自身尾部 payload）——于是把 `gebai-desktop.exe`
/// 放进带中文标点的目录后，它读不到自己尾巴，报“没有 payload”。
/// 而本机（全 ASCII 路径）始终验证通过，所以这个问题只能靠**用户环境**发现。
///
/// 修法：Windows 上改用 **`_wfopen`**（宽字符 → 真 Unicode 接口）；
/// 非 Windows 仍走 `fopen`（POSIX 的路径本来就是字节串，UTF-8 直接可用）。
class FileHandle {
 public:
  static auto open(std::string_view path, const char* mode) -> Result<FileHandle> {
    std::FILE* handle = open_file(path, mode);
    if (handle == nullptr) {
      return unexpected(ErrorCode::NotFound, std::string("open failed '").append(path).append("'"));
    }
    return FileHandle(handle);
  }

  FileHandle(const FileHandle&) = delete;
  auto operator=(const FileHandle&) -> FileHandle& = delete;
  FileHandle(FileHandle&& other) noexcept : handle_(other.handle_) { other.handle_ = nullptr; }
  auto operator=(FileHandle&& other) noexcept -> FileHandle& {
    if (this != &other) {
      close();
      handle_ = other.handle_;
      other.handle_ = nullptr;
    }
    return *this;
  }
  ~FileHandle() { close(); }

  [[nodiscard]] auto raw() noexcept -> std::FILE* { return handle_; }

 private:
  explicit FileHandle(std::FILE* handle) noexcept : handle_(handle) {}
  void close() noexcept {
    if (handle_ != nullptr) {
      std::fclose(handle_);
      handle_ = nullptr;
    }
  }
  std::FILE* handle_{nullptr};
};

/// 段内通配（`*` / `?`）匹配：两指针 + 回溯，无递归深度风险。
[[nodiscard]] auto match_segment(std::string_view pattern, std::string_view text) noexcept -> bool {
  std::size_t p = 0;
  std::size_t t = 0;
  std::size_t star = std::string_view::npos;
  std::size_t backtrack = 0;
  while (t < text.size()) {
    if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == text[t])) {
      ++p;
      ++t;
    } else if (p < pattern.size() && pattern[p] == '*') {
      star = p;
      backtrack = t;
      ++p;
    } else if (star != std::string_view::npos) {
      p = star + 1;
      ++backtrack;
      t = backtrack;
    } else {
      return false;
    }
  }
  while (p < pattern.size() && pattern[p] == '*') ++p;
  return p == pattern.size();
}

[[nodiscard]] auto match_segments(const std::vector<std::string_view>& pattern, std::size_t pi,
                                  const std::vector<std::string_view>& parts, std::size_t si) -> bool {
  if (pi == pattern.size()) return si == parts.size();
  if (pattern[pi] == "**") {
    for (std::size_t skip = si; skip <= parts.size(); ++skip) {
      if (match_segments(pattern, pi + 1, parts, skip)) return true;
    }
    return false;
  }
  if (si == parts.size()) return false;
  if (!match_segment(pattern[pi], parts[si])) return false;
  return match_segments(pattern, pi + 1, parts, si + 1);
}

}  // namespace

auto read_text(std::string_view path) -> Result<std::string> {
  const std::int64_t started_ns = time::now_ns();
  auto handle = FileHandle::open(path, "rb");
  if (!handle) {
    return unexpected(ErrorCode::NotFound,
                      std::string("read failed '").append(path).append("'"));
  }
  std::string content;
  // **读到 EOF，不用 `fseek/ftell` 定长读**：`/proc`、`/sys`、cgroup 的虚拟文件报出的
  // size 是 0（内容却非空），按 size 读会静默得到空字符串——而"读系统状态"恰好是
  // 这些文件的唯一用途。实测后果：cgroup 内存上限探测永远拿到 0，使"按内存推导
  // 编译并发"失效。
  std::array<char, 16 * 1024> buffer{};
  while (true) {
    const std::size_t taken = std::fread(buffer.data(), 1, buffer.size(), handle->raw());
    if (taken > 0) content.append(buffer.data(), taken);
    if (taken < buffer.size()) break;  // 短读 = 到 EOF（或读错，两者都该停）
  }
  // **剥 UTF-8 BOM**（EF BB BF）：编辑器不该把不可见的 U+FEFF 当一个字符。
  //
  // 实测（gbcode 打开 Windows 上保存过的文件）：正文首字符是 U+FEFF，光标在
  // 行首按 “向右” 要按两次，而首行看起来“多一个空格”；更阴的是把这样的文本
  // 原样写回去会让 BOM 变成双份。本函数是文本读取的公共入口（编辑器/配置/样例
  // 全走它），在这里剥离则所有调用方口径一致。
  //
  // 为何不在 `write_text` 一侧剥：写侧的字节可能是用户有意为之（二进制粘贴），
  // 而“读到的文本里不应包含编码前缀”是文本语义的常态。
  if (content.size() >= 3 && static_cast<unsigned char>(content[0]) == 0xEFU &&
      static_cast<unsigned char>(content[1]) == 0xBBU &&
      static_cast<unsigned char>(content[2]) == 0xBFU) {
    content.erase(0, 3);
  }
  // **CRLF → LF 归一**（与剥 BOM 同一口径：读到的文本里不该带平台杂质）。
  //
  // ## 为什么必须在读侧做（不能在编辑器里“剥着看”）
  //
  // 编辑器按**字节偏移**定位光标与选区。若缓冲里保留 `\r`，每行就多占一个
  // 字节，而切行时又把它剥掉——两个口径对不上，实测表现为：
  //   · 光标移到行尾要按两次“向右”；
  //   · 跨行选中时选中的是 `\r` 而不是换行序列（复制出来带脏字节）；
  //   · 列号逐一偏一位；
  //   · 行尾被当成普通字符渲染成一个方块。
  //
  // 在**公共读入口**归一，所有调用方（编辑器/配置/样例/对比）口径一致；
  // 写侧 `write_text` 原样写，而缓冲里已经只有 `\n`——于是保存出的永远是 LF。
  //
  // 这是有意放弃“保留原文件行尾风格”：统一 LF 让同一份代码在不同机器上
  // 不产生纯换行符的 diff。
  if (content.find('\r') != std::string::npos) {
    std::string normalized;
    normalized.reserve(content.size());
    for (std::size_t at = 0; at < content.size(); ++at) {
      // `\r\n` 与孤立 `\r`（旧 Mac 行尾）都归一成 `\n`。
      if (content[at] == '\r') {
        if (at + 1 < content.size() && content[at + 1] == '\n') ++at;
        normalized.push_back('\n');
        continue;
      }
      normalized.push_back(content[at]);
    }
    content = std::move(normalized);
  }
  // 大文件在主线程帧内读取 = 冻结界面（实测 gallery 读 12MB 的日志会卡十几毫秒）。
  thread_role::report_blocking(
      "fs::read_text", path.data(),
      static_cast<double>(time::now_ns() - started_ns) / 1'000'000.0);
  return content;
}

auto write_text(std::string_view path, std::string_view content) -> Status {
  // **写出前兜底归一**：本仓的约定是「读取时适配所有换行，内部与保存统一 `\n`」。
  //
  // 读侧（`read_text`）已经归一过一次，所以正常路径上这里是空转。但写侧仍要
  // 再兜一层，因为文本可能不是从 `read_text` 来的：粘贴的 CRLF、外部生成的
  // 片段、日志拼接——全靠每个调用方自己归一是不可能的。
  //
  // 只在中国路径分配：`memchr` 扫一遍无 `\r` 就直接原样写。
  std::string normalized;
  if (content.find('\r') != std::string_view::npos) {
    normalized.reserve(content.size());
    for (std::size_t at = 0; at < content.size(); ++at) {
      if (content[at] == '\r') {
        if (at + 1 < content.size() && content[at + 1] == '\n') ++at;
        normalized.push_back('\n');
        continue;
      }
      normalized.push_back(content[at]);
    }
    content = normalized;
  }
  if (auto status = ensure_parent(path); !status) return status;
  auto handle = FileHandle::open(path, "wb");
  if (!handle) return unexpected(ErrorCode::Io, std::string("write failed '").append(path).append("'"));
  if (!content.empty()) {
    const std::size_t written = std::fwrite(content.data(), 1, content.size(), handle->raw());
    if (written != content.size()) {
      return unexpected(ErrorCode::Io, std::string("write incomplete '").append(path).append("'"));
    }
  }
  return ok();
}

auto append_text(std::string_view path, std::string_view content) -> Status {
  if (auto status = ensure_parent(path); !status) return status;
  auto handle = FileHandle::open(path, "ab");
  if (!handle) return unexpected(ErrorCode::Io, std::string("append failed '").append(path).append("'"));
  if (!content.empty()) {
    const std::size_t written = std::fwrite(content.data(), 1, content.size(), handle->raw());
    if (written != content.size()) {
      return unexpected(ErrorCode::Io, std::string("append incomplete '").append(path).append("'"));
    }
  }
  return ok();
}

auto read_bytes(std::string_view path) -> Result<Bytes> {
  auto file = FileHandle::open(path, "rb");
  if (!file) return forward_error(file.error());
  if (std::fseek(file->raw(), 0, SEEK_END) != 0) {
    return unexpected(ErrorCode::Io, std::string("seek failed '").append(path).append("'"));
  }
  // ftell 的返回类型就是 long（C 标准签名）：这里接的是**系统 API 的值**，不是我们选的数据
  // 宽度；随即升到 int64_t 并检查负值（>2GB 在 32 位 long 上返回 -1，而不是静默截断）。
  const long size = std::ftell(file->raw());  // lint-allow: L17 接 C 标准库返回类型
  if (size < 0) return unexpected(ErrorCode::Io, std::string("size failed '").append(path).append("'"));
  if (std::fseek(file->raw(), 0, SEEK_SET) != 0) {
    return unexpected(ErrorCode::Io, std::string("seek failed '").append(path).append("'"));
  }
  Bytes bytes(static_cast<std::size_t>(size));
  if (!bytes.empty()) {
    const std::size_t read = std::fread(bytes.data(), 1, bytes.size(), file->raw());
    if (read != bytes.size()) {
      return unexpected(ErrorCode::Io, std::string("read incomplete '").append(path).append("'"));
    }
  }
  return bytes;
}

auto write_bytes(std::string_view path, std::span<const std::uint8_t> data) -> Status {
  if (auto status = ensure_parent(path); !status) return status;
  auto file = FileHandle::open(path, "wb");
  if (!file) return forward_error(file.error());
  if (!data.empty()) {
    const std::size_t written = std::fwrite(data.data(), 1, data.size(), file->raw());
    if (written != data.size()) {
      return unexpected(ErrorCode::Io, std::string("write incomplete '").append(path).append("'"));
    }
  }
  return ok();
}

// ── 只读内存映射（`MappedFile`）────────────────────────────────────────────────
//
// 为何要它：**内存归属**而非速度。`read_bytes` 拿到的是私有堆副本，常驻到 free 为止；
// 映射拿到的是文件页的共享副本，内存压力下系统可直接回收（后备存储就是文件本身）。
// 字体链 15 个 face 的 ~86MB 常驻就是整读造成的（见 2026-10-14 内存评估）。
//
// 平台实现单点在 `platform_fs_map.cpp`（L14：系统头不出现在通用层）——本文件只做
// **生命周期外壳**，让 `MappedFile` 出现在 `fs.hpp` 里而不把平台头带进几百个包含者。

MappedFile::MappedFile(MappedFile&& other) noexcept
    : view_(other.view_),
      data_(other.data_),
      size_(other.size_) {
  other.view_ = MappedView{};
  other.data_ = nullptr;
  other.size_ = 0;
}

auto MappedFile::operator=(MappedFile&& other) noexcept -> MappedFile& {
  if (this != &other) {
    reset();
    view_ = other.view_;
    data_ = other.data_;
    size_ = other.size_;
    other.view_ = MappedView{};
    other.data_ = nullptr;
    other.size_ = 0;
  }
  return *this;
}

void MappedFile::reset() noexcept {
  close_file_mapping(view_);
  data_ = nullptr;
  size_ = 0;
}

MappedFile::~MappedFile() { reset(); }

auto MappedFile::open(std::string_view path) -> Result<MappedFile> {
  auto view = open_file_mapping(path);
  if (!view) return forward_error(view.error());
  MappedFile result;
  result.view_ = *view;
  result.data_ = view->data;
  result.size_ = view->size;
  return result;
}

auto MappedFile::span() const noexcept -> std::span<const std::uint8_t> {
  return data_ != nullptr ? std::span<const std::uint8_t>(data_, size_)
                          : std::span<const std::uint8_t>{};
}

auto read_span(std::string_view path, std::uint64_t offset, std::size_t length) -> Result<Bytes> {
  auto file = FileHandle::open(path, "rb");
  if (!file) return forward_error(file.error());
  // `std::fseek` 的偏移量参数是 `long`：>2GB 偏移在 32 位 long 平台上会**静默截断**
  // （转成一个看起来合法的位置）。所以先判上界再转，宁可报错也不读错位置。
  // 判上界必须知道 fseek 的偏移量类型宽度（long），无法避开这个类型名。
  if (offset > static_cast<std::uint64_t>(std::numeric_limits<long>::max())) {  // lint-allow: L17 需 long 宽度
    return unexpected(ErrorCode::Io,
                      std::string("offset exceeds long range '").append(path).append("'"));
  }
  // fseek 的第二个参数就是 long（C 标准签名），必须转成它才能调用。
  if (std::fseek(file->raw(), static_cast<long>(offset), SEEK_SET) != 0) {  // lint-allow: L17 接 C 标准库参数类型
    return unexpected(ErrorCode::Io, std::string("seek failed '").append(path).append("'"));
  }
  Bytes bytes(length);
  if (length == 0) return bytes;
  const std::size_t read = std::fread(bytes.data(), 1, length, file->raw());
  // 短读 = 文件提前结束：**截断而不报错**（调用方按实际长度判别）。
  bytes.resize(read);
  return bytes;
}

auto exists(std::string_view path) noexcept -> bool {
  std::error_code ec;
  return sys::exists(to_std_path(path), ec);
}

auto is_directory(std::string_view path) noexcept -> bool {
  std::error_code ec;
  return sys::is_directory(to_std_path(path), ec);
}

auto is_regular_file(std::string_view path) noexcept -> bool {
  std::error_code ec;
  return sys::is_regular_file(to_std_path(path), ec);
}

auto file_size(std::string_view path) -> Result<std::uint64_t> {
  std::error_code ec;
  const auto size = sys::file_size(to_std_path(path), ec);
  if (ec) return unexpected(ErrorCode::NotFound, io_error("size", path, ec).message);
  return static_cast<std::uint64_t>(size);
}

/// 文件最后写时刻（纳秒）。实现在 `platform_fs_time.cpp`（按平台取到 100ns/ns 精度）。
///
/// ## 为什么不能直接用 `std::filesystem::last_write_time`
///
/// MinGW 的实现把 Win32 的 100ns 时间戳**截断到整秒**：实测同一秒内先后写两个
/// 文件，两边返回值 `% 1e9` 都是 0，连"谁先写的"都分不出来。
/// 代价是**所有按 mtime 的增量判断粒度退到秒**——同一秒内改源码再构建会判成
/// "没变"，拿旧产物当新结果。所以精度这件事必须由平台层保证。
auto modified_ns(std::string_view path) -> Result<std::int64_t> {
  return platform_modified_ns(std::string(path));
}

auto touch_now(std::string_view path) -> Status {
  std::error_code ec;
  // 用文件系统时钟（`file_time_type::clock`）而不是系统时钟：
  // `last_write_time` 就在这个时基上，拿 `system_clock::now()` 赋值需额外转换
  // 且容易在不同平台产生偏移。
  sys::last_write_time(to_std_path(path), sys::file_time_type::clock::now(), ec);
  if (ec) return unexpected(ErrorCode::NotFound, io_error("touch", path, ec).message);
  return ok();
}

auto list_dir(std::string_view path) -> Result<std::vector<DirEntry>> {
  const std::int64_t started_ns = time::now_ns();
  std::error_code ec;
  sys::directory_iterator iterator(to_std_path(path), ec);
  if (ec) return unexpected(ErrorCode::NotFound, io_error("list", path, ec).message);
  std::vector<DirEntry> entries;
  for (const auto& item : iterator) {
    DirEntry entry;
    entry.name = to_utf8(item.path().filename());
    entry.path = from_std_path(item.path());
    // **一次 `status()` 拿全部信息**。
    //
    // 为何要这么写：旧实现是 `is_directory()` + `is_regular_file()` + `file_size()`
    // ——三次独立查询。而在 MinGW/libstdc++ 的 Win32 上，**每次查询都真落系统调用**
    //（`directory_entry` 的 status 缓存没生效）。实测（`tools/list_dir_cost_probe.cpp`，
    //  `src/raster` 9 个条目）：
    //
    // | 实现 | 耗时 | 每条目 |
    // |---|---|---|
    // | 只枚举（不查状态） | **351 µs** | 39 µs |
    // | 旧：3 次查询/条目 | **3900 µs** | 433 µs |
    //
    // 即**91% 的时间花在逐条 stat 上**。`status()` 一次拿到类型，
    // 目录项就**不再查 `file_size`**（目录不需要，文件才查）。
    const sys::file_status status = item.status(ec);
    if (ec) {
      ec.clear();
      entries.push_back(std::move(entry));
      continue;
    }
    entry.is_dir = sys::is_directory(status);
    if (!entry.is_dir && sys::is_regular_file(status)) {
      const auto size = item.file_size(ec);
      entry.size = ec ? 0U : static_cast<std::uint64_t>(size);
      ec.clear();
    }
    entries.push_back(std::move(entry));
  }
  std::ranges::sort(entries, {}, &DirEntry::name);
  thread_role::report_blocking(
      "fs::list_dir", path.data(),
      static_cast<double>(time::now_ns() - started_ns) / 1'000'000.0);
  return entries;
}

auto walk(std::string_view root, std::uint32_t max_depth) -> Result<std::vector<DirEntry>> {
  if (!is_directory(root)) {
    return unexpected(ErrorCode::NotFound, std::string("not a directory: ").append(root));
  }
  std::vector<DirEntry> entries;
  const auto base = to_std_path(root);
  std::error_code ec;
  for (auto iterator = sys::recursive_directory_iterator(
           base, sys::directory_options::skip_permission_denied, ec);
       iterator != sys::recursive_directory_iterator(); iterator.increment(ec)) {
    if (ec) return unexpected(ErrorCode::Io, io_error("walk", root, ec).message);
    const auto depth = static_cast<std::uint32_t>(iterator.depth()) + 1U;
    if (depth > max_depth) {
      iterator.disable_recursion_pending();
      continue;
    }
    const auto& item = *iterator;
    DirEntry entry;
    entry.name = to_utf8(item.path().filename());
    entry.path = from_std_path(item.path().lexically_relative(base));
    entry.is_dir = item.is_directory(ec);
    if (!entry.is_dir && item.is_regular_file(ec)) {
      const auto size = item.file_size(ec);
      entry.size = ec ? 0U : static_cast<std::uint64_t>(size);
    }
    entries.push_back(std::move(entry));
  }
  std::ranges::sort(entries, {}, &DirEntry::path);
  return entries;
}

auto is_valid_utf8(std::string_view text) noexcept -> bool {
  // 严格按 Unicode 标准判：拒绝超长编码、代理区、> U+10FFFF。
  //
  // 不用“能解码就算合法”的宽松口径：我们要的判据是“这串字节能不能当作一个名字”，
  // 而宽松实现会把部分非法序列当合法吞下。
  const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());  // lint-allow: L6
  const std::size_t size = text.size();
  std::size_t index = 0;
  while (index < size) {
    const unsigned char lead = bytes[index];
    if (lead < 0x80U) {   // ASCII
      ++index;
      continue;
    }
    std::size_t continuation = 0;
    std::uint32_t codepoint = 0;
    if ((lead & 0xE0U) == 0xC0U) {         // 110xxxxx → 2 字节
      continuation = 1;
      codepoint = lead & 0x1FU;
    } else if ((lead & 0xF0U) == 0xE0U) {   // 1110xxxx → 3 字节
      continuation = 2;
      codepoint = lead & 0x0FU;
    } else if ((lead & 0xF8U) == 0xF0U) {   // 11110xxx → 4 字节
      continuation = 3;
      codepoint = lead & 0x07U;
    } else {
      return false;   // 孤立续字节（0x80..0xBF）或 5/6 字节首字节
    }
    if (index + continuation >= size) return false;   // 截断
    for (std::size_t offset = 1; offset <= continuation; ++offset) {
      const unsigned char next = bytes[index + offset];
      if ((next & 0xC0U) != 0x80U) return false;   // 后继必须 10xxxxxx
      codepoint = (codepoint << 6U) | (next & 0x3FU);
    }
    // 超长编码（overlong）拒绝：`0xC0 0x80` 与 `0x00` 同值，能绕过 NUL 检查。
    if (continuation == 1 && codepoint < 0x80U) return false;
    if (continuation == 2 && codepoint < 0x800U) return false;
    if (continuation == 3 && codepoint < 0x10000U) return false;
    if (codepoint > 0x10FFFFU) return false;
    if (codepoint >= 0xD800U && codepoint <= 0xDFFFU) return false;   // 代理区
    index += continuation + 1;
  }
  return true;
}

auto create_directories(std::string_view path) -> Status {
  // ## 建目录前拦住非法 UTF-8 名字（2026-11-29）
  //
  // 缘由见 `is_valid_utf8` 的声明注释：Linux 内核不管文件名编码，任何半截字符都能
  // 落地成真实目录，而那个目录之后几乎无法用名字访问（`ls` 印成 `$'\303'(\`、
  // 脚本按名寻址全部失联）。
  //
  // 这里是**成本最低的拦截点**：所有建目录都必经它（含 `ensure_parent`）。
  // 拒绝比事后清理划算得多——名字一旦非法，连删除都得靠遍历字节才能做到。
  if (!is_valid_utf8(path)) {
    return unexpected(ErrorCode::Invalid,
                      "路径不是合法 UTF-8（拒绝创建，否则会得到一个无法用名字访问的目录）");
  }
  std::error_code ec;
  sys::create_directories(to_std_path(path), ec);
  if (ec && ec != std::errc::file_exists) {
    return unexpected(ErrorCode::Io, io_error("mkdir", path, ec).message);
  }
  return ok();
}

auto ensure_parent(std::string_view path) -> Status {
  const std::string dir = parent(path);
  if (dir.empty()) return ok();
  if (is_directory(dir)) return ok();
  return create_directories(dir);
}

auto remove_all(std::string_view path) -> Status {
  std::error_code ec;
  sys::remove_all(to_std_path(path), ec);
  if (ec) return unexpected(ErrorCode::Io, io_error("remove", path, ec).message);
  return ok();
}

auto remove_file(std::string_view path) -> Status {
  std::error_code ec;
  sys::remove(to_std_path(path), ec);
  if (ec) return unexpected(ErrorCode::Io, io_error("unlink", path, ec).message);
  return ok();
}

auto rename(std::string_view from, std::string_view to) -> Status {
  if (auto status = ensure_parent(to); !status) return status;
  std::error_code ec;
  // Windows：刚写完的文件可能短暂地被索引/杀毒进程占用，`rename` 会以"另一个进程正在
  // 使用此文件"失败（实测：并行编译时偶发地把整次构建弄挂）。这是可恢复的瞬态错误，
  // 短暂重试即可——不重试的代价是"构建偶尔神秘失败一次"，最难排查的那类问题。
  constexpr int kAttempts = 12;
  for (int attempt = 0; attempt < kAttempts; ++attempt) {
    ec.clear();
    sys::rename(to_std_path(from), to_std_path(to), ec);
    if (!ec) return ok();
#if defined(_WIN32)
    // 32 = ERROR_SHARING_VIOLATION，5 = ERROR_ACCESS_DENIED（被占用时的典型错误码）
    if (ec.value() == 32 || ec.value() == 5) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5 * (attempt + 1)));
      continue;
    }
#endif
    break;
  }
  return unexpected(ErrorCode::Io, io_error("rename", from, ec).message);
}

auto copy_file(std::string_view from, std::string_view to) -> Status {
  if (auto status = ensure_parent(to); !status) return status;
  std::error_code ec;
  sys::copy_file(to_std_path(from), to_std_path(to), sys::copy_options::overwrite_existing, ec);
  if (ec) return unexpected(ErrorCode::Io, io_error("copy", from, ec).message);
  return ok();
}

auto copy_tree(std::string_view from, std::string_view to) -> Status {
  if (!is_directory(from)) {
    return unexpected(ErrorCode::NotFound, std::string("not a directory: ").append(from));
  }
  std::error_code ec;
  sys::copy(to_std_path(from), to_std_path(to),
            sys::copy_options::recursive | sys::copy_options::overwrite_existing, ec);
  if (ec) return unexpected(ErrorCode::Io, io_error("copy tree", from, ec).message);
  return ok();
}

auto current_dir() -> Result<std::string> {
  std::error_code ec;
  const auto path = sys::current_path(ec);
  if (ec) return unexpected(ErrorCode::Io, io_error("cwd", ".", ec).message);
  return from_std_path(path);
}

auto temp_dir() -> std::string {
  std::error_code ec;
  const auto path = sys::temp_directory_path(ec);
  if (ec) return "/tmp";
  return from_std_path(path);
}

auto home_dir() -> std::string {
  if (const auto home = read_env("HOME"); home.has_value() && !home->empty()) return *home;
  if (const auto profile = read_env("USERPROFILE"); profile.has_value() && !profile->empty()) return *profile;
  std::error_code ec;
  return from_std_path(sys::current_path(ec));
}

auto read_env(std::string_view name) -> std::optional<std::string> {
  const std::string key(name);
  const char* const value = std::getenv(key.c_str());
  if (value == nullptr) return std::nullopt;
  return std::string(value);
}

auto set_env(std::string_view name, std::string_view value) -> bool {
  const std::string key(name);
  const std::string text(value);
#if defined(_WIN32)
  // `_putenv_s` 拒绝名字为空或含 `=`（返回非 0）。
  return ::_putenv_s(key.c_str(), text.c_str()) == 0;
#else
  return ::setenv(key.c_str(), text.c_str(), 1) == 0;
#endif
}

auto unset_env(std::string_view name) -> bool {
  const std::string key(name);
#if defined(_WIN32)
  // Windows 的“删除”就是把值设成空串（`_putenv_s` 传空串即移除该变量）。
  return ::_putenv_s(key.c_str(), "") == 0;
#else
  return ::unsetenv(key.c_str()) == 0;
#endif
}

auto join(std::string_view base, std::string_view leaf) -> std::string {
  if (base.empty()) return std::string(leaf);
  if (leaf.empty()) return std::string(base);
  std::string out(base);
  if (out.back() != '/') out.push_back('/');
  std::string_view rest = leaf;
  while (!rest.empty() && rest.front() == '/') rest.remove_prefix(1);
  out.append(rest);
  return normalize(out);
}

auto normalize(std::string_view path) -> std::string {
  std::string input(path);
  std::ranges::replace(input, '\\', '/');
  std::vector<std::string_view> stack;
  for (auto part : split(input, '/')) {
    if (part.empty() || part == ".") continue;
    if (part == "..") {
      if (!stack.empty() && stack.back() != "..") {
        stack.pop_back();
        continue;
      }
      if (!input.empty() && input.front() == '/') continue;
    }
    stack.push_back(part);
  }
  std::string out;
  const bool rooted = !input.empty() && input.front() == '/';
  if (rooted) out.push_back('/');
  out.append(st::join(stack, "/"));
  if (out.empty()) out = rooted ? "/" : ".";
  return out;
}

auto absolute(std::string_view path) -> Result<std::string> {
  std::error_code ec;
  const auto resolved = sys::absolute(to_std_path(path), ec);
  if (ec) return unexpected(ErrorCode::Io, io_error("absolute", path, ec).message);
  return normalize(from_std_path(resolved));
}

auto canonical_or_self(std::string_view path) -> std::string {
  // 先做字串归一：`canonical` 对带 `..` / 多余分隔符的输入也能处理，
  // 但路径**不存在**时它会报错退回原串——那个原串应当是干净的形式。
  const std::string cleaned = normalize(path);
  std::error_code ec;
  auto resolved = sys::weakly_canonical(to_std_path(cleaned), ec);
  std::string text = ec ? cleaned : from_std_path(resolved);
  if (text.empty()) text = cleaned;
  // **Windows 另需一次长名展开**：`weakly_canonical` 在 Windows 上**不展开 8.3 短名**
  // （实测：`C:/Users/ADMINI~1/AppData/Local/Temp` 原样返回，而 `GetLongPathNameW`
  // 给的是 `C:/Users/Administrator/...`）。而"两者是同一目录"这类判断（例：落盘白名单）
  // 恰恰卡在这里——短名与长名逐字节不同。系统头只在 `platform_fs_path.cpp` 里（§10）。
  //
  // ⚠ **路径不存在时 `GetLongPathNameW` 会失败**（返回 0）。而白名单校验恰恰
  // 常碰到不存在的目标（“要把基线写到这里”——文件当然还没生成）。于是这里
  // 做一次**逐级上查**：把末尾成分逐个退回，直到找到一个**存在的**祖先，
  // 展开它的长名，再把退回的成分拼回去。
  //
  // 为何一定要这么做（2026-11-08 实测）：否则
  // `Temp/ADMINI~1/st-xxx/baseline.png` 与
  // `Temp/Administrator/st-xxx/baseline.png` 会被判成两个目录，
  // 合法写入被拒（`visual.diff` 的基线落盘红）。
  if (auto widened = platform_long_path_name(text); widened.has_value()) {
    text = std::move(*widened);
  } else {
    // 逐级上查：拆出末尾成分，直到祖先存在
    std::string head = text;
    std::vector<std::string> tail;
    while (true) {
      const std::size_t slash = head.find_last_of("/\\");
      if (slash == std::string::npos || slash == 0) break;
      if (fs::exists(head)) break;   // 自己存在：直接用
      tail.push_back(head.substr(slash + 1));
      head = head.substr(0, slash);
      if (auto up = platform_long_path_name(head); up.has_value()) {
        head = std::move(*up);
        break;
      }
    }
    if (!tail.empty()) {
      std::string joined = head;
      for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
        if (!joined.empty() && joined.back() != '/' && joined.back() != '\\') joined.push_back('/');
        joined.append(*it);
      }
      text = std::move(joined);
    }
  }
  return normalize(text);
}

auto parent(std::string_view path) -> std::string {
  std::string text = normalize(path);
  const std::size_t pos = text.find_last_of('/');
  if (pos == std::string::npos) return {};
  if (pos == 0) return "/";
  return text.substr(0, pos);
}

auto file_name(std::string_view path) -> std::string {
  const std::string text = normalize(path);
  const std::size_t pos = text.find_last_of('/');
  return pos == std::string::npos ? text : text.substr(pos + 1);
}

auto extension(std::string_view path) -> std::string {
  const std::string name = file_name(path);
  const std::size_t pos = name.find_last_of('.');
  if (pos == std::string::npos || pos == 0) return {};
  return name.substr(pos);
}

auto stem(std::string_view path) -> std::string {
  const std::string name = file_name(path);
  const std::size_t pos = name.find_last_of('.');
  if (pos == std::string::npos || pos == 0) return name;
  return name.substr(0, pos);
}

auto is_absolute(std::string_view path) noexcept -> bool {
  if (path.empty()) return false;
  if (path.front() == '/' || path.front() == '\\') return true;
  return path.size() > 1 && path[1] == ':';
}

auto relative_to(std::string_view path, std::string_view base) -> std::string {
  const std::string target = normalize(path);
  const std::string root = normalize(base);
  if (target == root) return ".";
  if (target.size() > root.size() && target.compare(0, root.size(), root) == 0 &&
      target[root.size()] == '/') {
    return target.substr(root.size() + 1);
  }
  return target;
}

auto match_glob(std::string_view pattern, std::string_view path) -> bool {
  // 分隔符归一化：Windows 的 `recursive_directory_iterator` 返回反斜杠路径，
  // 而清单豁免的 glob 写的是正斜杠（`tools/**`）。不归一化时两个字符都参与 split，
  // `tools\dw.cpp` 被拆成一段、永远匹配不上 `tools/**`——豁免静默失效
  //（lint 报违规而清单里明明写着豁免，最难得查的那种偏）。
  const std::string pat_norm = [&] {
    std::string out(pattern);
    for (auto& ch : out)
      if (ch == '\\') ch = '/';
    return out;
  }();
  const std::string path_norm = [&] {
    std::string out(path);
    for (auto& ch : out)
      if (ch == '\\') ch = '/';
    return out;
  }();
  const std::vector<std::string_view> pattern_parts = split(pat_norm, '/');
  const std::vector<std::string_view> path_parts = split(path_norm, '/');
  std::vector<std::string_view> clean_pattern;
  for (const auto part : pattern_parts) {
    if (!part.empty()) clean_pattern.push_back(part);
  }
  std::vector<std::string_view> clean_path;
  for (const auto part : path_parts) {
    if (!part.empty() && part != ".") clean_path.push_back(part);
  }
  return match_segments(clean_pattern, 0, clean_path, 0);
}

/// 模式里的**字面前缀目录**（第一个含通配符的段之前）与「是否全为字面」。
///
/// 用途：`expand_glob` 只需在那棵子树里遍历；全字面模式甚至不需要 walk。
/// 为何必须做（实测）：本仓库 `st.pkg` 有 14 个模式（`src/core/*.cpp` 等），
/// 而旧实现**每个模式都从根 walk 一次** → 全仓（含 `build/` 数千个产物）被扫 14 遍。
/// 实测：14 次 walk 共 **3.75s**，其中 **2.9s（78%）** 花在 `build/` 上——
/// 对匹配零贡献，却是每次 `st build`/`st test`（含空构建）都付的固定成本。
///
/// 语义上这是纯优化：`match_glob` 要求模式段与路径段**逐段匹配**，因此
/// 不以字面前缀开头的路径不可能命中——排除它们不改变结果。
struct LiteralPrefix {
  std::string dir{};
  /// 模式里**没有任何通配符**（`*?[`）：它本身就是一个路径，无需遍历。
  bool exact{false};
};

[[nodiscard]] auto literal_prefix(std::string_view pattern) -> LiteralPrefix {
  LiteralPrefix out{};
  bool saw_wildcard = false;
  std::size_t begin = 0;
  while (begin <= pattern.size()) {
    const std::size_t end = pattern.find('/', begin);
    const std::string_view segment =
        pattern.substr(begin, end == std::string_view::npos ? std::string_view::npos : end - begin);
    // 段内一旦出现通配符，之后的段都不可当字面前缀。
    if (segment.find_first_of("*?[") != std::string_view::npos) {
      saw_wildcard = true;
      break;
    }
    if (segment == "." || segment.empty()) {   // `.` 与空段（`a//b`）不影响语义
      if (end == std::string_view::npos) break;
      begin = end + 1;
      continue;
    }
    if (!out.dir.empty()) out.dir.push_back('/');
    out.dir.append(segment);
    if (end == std::string_view::npos) break;
    begin = end + 1;
  }
  out.exact = !saw_wildcard;
  return out;
}

auto glob_literal_prefix(std::string_view pattern) -> std::string {
  return literal_prefix(pattern).dir;
}

auto expand_glob(std::string_view root, std::string_view pattern) -> Result<std::vector<std::string>> {
  // 只遍历模式字面前缀对应的子树（见 `literal_prefix` 的实测记录）。
  const LiteralPrefix info = literal_prefix(pattern);
  // ① 模式**全是字面**：就是一个路径。不去 walk——直接把该文件（若存在）归一化成
  //    相对 root 的路径。必要时回退到“模式相对 root”的解读（清单里两者都在用）。
  if (info.exact) {
    const std::string as_root_relative = join(root, pattern);
    if (is_regular_file(as_root_relative)) {
      return std::vector<std::string>{std::string(pattern)};
    }
    // 清单在 `expand_patterns` 里会 `join(directory, relative)`，所以这里也允许
    // “模式本身已是相对清单目录的完整路径”的解读。
    if (is_regular_file(pattern)) return std::vector<std::string>{std::string(pattern)};
    return std::vector<std::string>{};
  }
  const std::string& prefix = info.dir;
  if (prefix.empty()) {
    auto entries = walk(root);
    if (!entries) return forward_error(entries.error());
    std::vector<std::string> matches;
    for (const auto& entry : *entries) {
      if (entry.is_dir) continue;
      if (match_glob(pattern, entry.path)) matches.push_back(entry.path);
    }
    std::ranges::sort(matches);
    return matches;
  }
  const std::string base = join(root, prefix);
  if (!is_directory(base)) return std::vector<std::string>{};   // 前缀不存在 ⇒ 无匹配
  auto entries = walk(base);
  if (!entries) return forward_error(entries.error());
  std::vector<std::string> matches;
  for (const auto& entry : *entries) {
    if (entry.is_dir) continue;
    // `walk(base)` 给的是相对 base 的路径，拼回前缀后才是相对 root 的（返回值口径不变）。
    const std::string relative = join(prefix, entry.path);
    if (match_glob(pattern, relative)) matches.push_back(relative);
  }
  std::ranges::sort(matches);
  return matches;
}

auto make_temp_dir(std::string_view prefix) -> Result<std::string> {
  const std::string base = temp_dir();
  for (int attempt = 0; attempt < 64; ++attempt) {
    const std::string candidate =
        join(base, std::string(prefix).append("-").append(to_string(static_cast<std::uint64_t>(
            static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count())) ^
            static_cast<std::uint64_t>(attempt) * std::uint64_t{2654435761ULL})));
    if (exists(candidate)) continue;
    if (auto status = create_directories(candidate); !status) return forward_error(status.error());
    return candidate;
  }
  return unexpected(ErrorCode::Busy, "无法创建唯一临时目录");
}

}  // namespace st::fs
