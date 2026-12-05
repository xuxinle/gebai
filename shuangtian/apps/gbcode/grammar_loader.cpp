#include "grammar_loader.hpp"

#include <format>
#include <string>
#include <unordered_map>
#include <utility>

#include "st/core/fs.hpp"
#include "st/core/log.hpp"
#include "st/core/process.hpp"

namespace gbcode {
namespace {

/// 可执行文件所在目录。插件按 `<exe目录>/grammars/` 找——
/// 与「分发形态下工作目录 = exe 目录」的约定一致，
/// 但按 exe 路径推导更稳：不依赖调用方的 cwd（用户可能从任意目录启动）。
[[nodiscard]] auto executable_directory() -> std::string {
  const auto path = st::process::executable_path();
  if (!path.has_value() || path->empty()) return {};
  return std::string(st::fs::parent(*path));
}

}  // namespace

auto plugin_file_name(std::string_view tree_sitter_name) -> std::string {
  // 插件文件按 **tree-sitter 语言键**命名：符号名必须是 `tree_sitter_<键>`，
  // 所以文件名跟着键走最不容易错（`c_sharp.dll` 导出 `tree_sitter_c_sharp`）。
  return st::dynlib::file_name(tree_sitter_name);
}

auto GrammarLoader::load(std::string_view tree_sitter_name) -> const void* {
  const std::string key{tree_sitter_name};
  if (const auto found = entries_.find(key); found != entries_.end()) {
    return found->second.entry;  // 已尝试过（成功或失败），直接给结论
  }

  // 首次调用：确定插件目录。
  if (directory_.empty()) {
    const std::string exe_dir = executable_directory();
    if (exe_dir.empty()) {
      // 拿不到 exe 路径（极少数嵌入场景）：**不报错**，当成“没有插件”。
      entries_.emplace(key, Entry{});
      return nullptr;
    }
    directory_ = st::fs::join(exe_dir, "grammars");
  }

  const std::string path = st::fs::join(directory_, plugin_file_name(key));
  auto library = st::dynlib::open(path);
  if (!library.valid()) {
    // **失败也是正常路径**：用户可能只拷了 exe、或构建时没编插件。
    // 记一条日志（不是 error——这不是异常），缓存失败结论避免重复尝试。
    //
    // 用 `log::out` 而不是 `log::info`：后者默认级别下不进日志文件，
    // 而“插件到底加载了没有”是排查语法高亮问题的**第一手证据**——
    // 查不到它就只能靠截图反推（实测浪费了一轮）。
    st::log::out("[grammar] 插件未加载（退回词法器）：{}\n", library.error());
    entries_.emplace(key, Entry{});
    return nullptr;
  }

  // 符号名就是 `tree_sitter_<语言键>`，与语法包源码里的导出一致。
  const std::string symbol_name = "tree_sitter_" + key;
  void* raw = library.symbol(symbol_name.c_str());
  if (raw == nullptr) {
    st::log::out("[grammar] 插件缺少符号（退回词法器）：{} · {}\n", path, library.error());
    entries_.emplace(key, Entry{});
    return nullptr;
  }

  // 符号本身是「返回 `const TSLanguage*` 的函数」——调一次拿到语言指针。
  //
  // 这里的 `reinterpret_cast` 是**无法回避**的：符号地址在 C++ 类型系统里
  // 只能以 `void*` 传递（`dynlib` 层不能声明函数指针类型，那是 tree-sitter 的 ABI），
  // 而调用时必须是一个具体签名的函数指针。
  using LanguageEntry = const void* (*)();
  const auto entry_fn = reinterpret_cast<LanguageEntry>(raw);  // lint-allow: L6 动态库符号→函数指针（跨模块 ABI 固有边界）
  const void* language = entry_fn();
  if (language == nullptr) {
    st::log::out("[grammar] 插件返回空语言指针（退回词法器）：{}\n", path);
    entries_.emplace(key, Entry{});
    return nullptr;
  }

  st::log::out("[grammar] 插件已加载：{} → {}\n", path, symbol_name);
  // 句柄必须**随 Entry 一起存活**：语法表指针指向 DLL 内的只读数据，
  // 库一卸载就成了悬垂。`Entry::library` 持有它。
  entries_.emplace(key, Entry{.library = std::move(library), .entry = language});
  return language;
}

auto grammar_loader() -> GrammarLoader& {
  // 进程级单例：语法表只读、按需加载一次。
  // lint-allow: L8 进程级插件表（按设计跨实例共享），持有不可变数据
  static GrammarLoader instance;  // NOLINT(cppcoreguidelines-avoid-non-const-global-vars)
  return instance;
}

}  // namespace gbcode
