#pragma once

#include <string>
#include <string_view>

/// **运行时动态库**（跨平台封装）：加载共享库、按名字取符号。
///
/// ## 为什么需要这一层
///
/// `CONVENTIONS.md` §10 的硬约束：**系统头与平台 API 只能出现在 `platform_*` 里**。
/// `dlopen`（POSIX）与 `LoadLibraryW`（Windows）是两套完全不同的接口
/// （字符串编码、错误查询、符号类型都不同），直接出现在业务代码里
/// 会让那一处无法跨平台编译。
///
/// 本接口只暴露三件事：**打开、取符号、是否成功**——故意不做引用计数、
/// 不做卸载、不抛异常。理由：
/// * 动态库的生命周期在这些使用场景里都是**进程级**（插件、可选依赖）；
/// * 主动卸载（`dlclose`/`FreeLibrary`）在有缓存指针指向库内数据时是**崩溃来源**，
///   而进程退出时系统会统一回收——多一个“卸载”入口只会多一种误用。
///
/// ## 典型用法
///
/// ```cpp
/// auto lib = st::dynlib::open("grammars/java.dll");
/// if (!lib) return fallback();            // 找不到 = 正常降级，不是错误
/// using Entry = const void* (*)();
/// auto fn = lib->symbol_as<Entry>("tree_sitter_java");
/// if (fn == nullptr) return fallback();
/// const void* language = fn();
/// ```
///
/// ## 路径与编码
///
/// 所有路径都是 **UTF-8**（与 `st::fs` 同一口径）。Windows 侧内部转 UTF-16
/// 走宽字符 API——`LoadLibraryA` 按 ANSI 解释，中文路径必坏。
namespace st::dynlib {

/// 一个已打开的动态库。
///
/// 可移动、不可复制。析构**不卸载**（见文件头说明）——句柄随进程结束回收。
class Library {
 public:
  Library() = default;
  ~Library() = default;
  Library(const Library&) = delete;
  auto operator=(const Library&) -> Library& = delete;
  Library(Library&& other) noexcept;
  auto operator=(Library&& other) noexcept -> Library&;

  /// 是否持有一个已打开的库。
  [[nodiscard]] auto valid() const noexcept -> bool { return handle_ != nullptr; }

  /// 库里的符号地址（`nullptr` = 不存在）。
  ///
  /// 用 `void*` 而不是模板返回函数指针：**取符号本身就是平台相关的**
  /// （Windows 是 `FARPROC`，POSIX 是 `void*`），在这里统一抹成 `void*`
  /// 让调用方自己 `reinterpret_cast`——转换点显式可见，比藏在模板里好排查。
  [[nodiscard]] auto symbol(const char* name) const -> void*;

  /// 最近一次失败的原因（`open` 失败或 `symbol` 返回空时查看）。
  [[nodiscard]] auto error() const -> const std::string& { return error_; }

 private:
  friend auto open(const std::string& path) -> Library;

  void* handle_{nullptr};
  mutable std::string error_{};
};

/// 打开动态库（UTF-8 路径；相对路径按**当前工作目录**解析）。
///
/// 失败时返回一个 `valid() == false` 的对象，原因在 `error()` 里——
/// **不抛异常**：插件缺失是正常的降级场景，不该让调用方写 try/catch。
[[nodiscard]] auto open(const std::string& path) -> Library;

/// 平台约定的共享库文件名（`name` 不带后缀与前缀）。
///
/// Windows：`name.dll` / Linux：`libname.so` / macOS：`libname.dylib`
///
/// ⚠ 故意**不加** `lib` 前缀的推导也支持：调用方常直接把完整文件名给它
/// （`grammars/java.dll`），那时这个函数不该再动手脚。判据：
/// **传入的已含扩展名就原样返回**。
[[nodiscard]] auto file_name(std::string_view name) -> std::string;

}  // namespace st::dynlib
