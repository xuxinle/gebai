#pragma once

/// **语法插件的运行时加载器**：把「大体积语法表」从 exe 里搬出来，按需 `dlopen`。
///
/// ## 为什么要这一层
///
/// tree-sitter 的语法表是**纯只读数据**（`TSLanguage` 结构 + 状态转移表），
/// 体积与语法复杂度成正比：C# 5.2MB / Swift 4.1MB / Kotlin 4.0MB / Ruby 2.1MB。
/// 全链进 exe 后，一个 17.5MB 的 gbcode 里有 7.2MB 是语法表。
///
/// 但**绝大多数会话只用一两种语言**——为一个 50 行的 `.java` 文件
/// 常年背着 5.2MB 的语法表并不划算。所以：
/// · 高频 8 种（C/C++/Rust/TS/JS/Python/Markdown/JSON）**仍静态链接**（零延迟）；
/// · 其余 13 种打成 `grammars/<lang>.dll`，**第一次真用到才加载**。
///
/// ## 三条硬约束
///
/// 1. **找不到插件不是错误**。用户可能只拷了 exe、或构建时没编插件。
///    此时 `load()` 返回 `nullptr`，调用方退回词法器着色——
///    功能降级但一切照常，绝不弹错、绝不崩。
/// 2. **加载一次，进程内复用**。语法表只读，`dlopen` 的句柄缓存起来；
///    同一个语言反复打开文件不会重复加载。
/// 3. **不在 DLL 卸载上花心思**。进程退出时系统统一回收；
///    主动 `dlclose` 反而有风险（句柄可能仍被缓存的语言指针引用）。
///
/// ## 线程安全
///
/// 只在 UI 线程调用（gbcode 的结构高亮全部在帧泵里跑），不做加锁。
/// 若将来要在别处用，先加锁——`entries_` 是普通 map。

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>

#include "st/core/dynlib.hpp"

namespace gbcode {

/// 语法插件加载器（进程内单例，见 `grammar_loader()`）。
class GrammarLoader {
 public:
  GrammarLoader() = default;
  ~GrammarLoader() = default;
  GrammarLoader(const GrammarLoader&) = delete;
  auto operator=(const GrammarLoader&) -> GrammarLoader& = delete;
  GrammarLoader(GrammarLoader&&) = delete;
  auto operator=(GrammarLoader&&) -> GrammarLoader& = delete;

  /// 取某语言的 `tree_sitter_<name>()` 入口（即返回 `const TSLanguage*` 的函数）。
  ///
  /// `tree_sitter_name` 是 tree-sitter 的语言键（`"c_sharp"` / `"bash"` …），
  /// 与 `st-treesitter` 的 `kKindTable` 同一口径（不一致 = 静默无着色）。
  ///
  /// 返回 `nullptr` 的三种情形，调用方**一律按“没有语法包”处理**：
  /// ① 插件文件不存在；② 动态库打不开；③ 库里没有 `tree_sitter_<name>` 符号。
  [[nodiscard]] auto load(std::string_view tree_sitter_name) -> const void*;

  /// 插件目录（缺省 `<exe 所在目录>/grammars`）。测试与嵌入场景可覆盖。
  void set_directory(std::string directory);

  /// 当前已加载的插件数（诊断用）。
  [[nodiscard]] auto loaded_count() const -> std::size_t { return entries_.size(); }

 private:
  struct Entry {
    /// 动态库句柄（**持有所有权**）。默认构造 = 加载失败的占位。
    /// 显式持有而不是靠“`Library` 析构不卸载”的隐式约定：
    /// 后者一旦有人给 `Library` 加上卸载就会变成悬垂指针。
    st::dynlib::Library library{};
    const void* entry{nullptr};  ///< 已解析好的 `tree_sitter_<name>()` 返回值
  };

  /// 插件目录（空 = 尚未探测，首次 `load` 时按 exe 位置推导）。
  std::string directory_{};
  /// `tree_sitter_name` → 加载结果。**失败的也记**（`entry == nullptr`），
  /// 避免每次打开同一种语言的文件都去尝试打开一个不存在的文件。
  std::unordered_map<std::string, Entry> entries_{};
};

/// 进程级单例（与 `st::ui::svg_registry()` 同一套路）。
[[nodiscard]] auto grammar_loader() -> GrammarLoader&;

/// tree-sitter 语言键 → 插件文件名（含扩展名）。
///
/// 两套名字只在 C# 这一处不一致：编辑器/构建目标是 `csharp`（与 `kLanguages`
/// 的 `editor_name` 一致），而 tree-sitter 的语言键是 `c_sharp`。
/// 插件文件按**语言键**命名（`c_sharp.dll`），因为符号名必须是 `tree_sitter_c_sharp`。
[[nodiscard]] auto plugin_file_name(std::string_view tree_sitter_name) -> std::string;

}  // namespace gbcode
