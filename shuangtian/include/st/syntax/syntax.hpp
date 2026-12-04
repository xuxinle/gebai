#pragma once

/// 语法解析：**基于 tree-sitter**（可选依赖，放在 `deps/tree-sitter/`，动态拉取不入库）。
///
/// 定位：给 gbcode 这类需要**结构感知**的编辑器用——从源码里取出真实的语法节点
/// （函数名、参数表、字符串边界），而不是靠正则猜。词法器负责"能高亮"，
/// 这一层负责"知道那是什么"。
///
/// ## 为什么公共头里没有 `tree_sitter/api.h`
///
/// 与 `st::ext::database` 同一姿态（见那里的长注释）：三方 C 库的符号若出现在
/// 公共头里，**每个**包含本头的翻译单元都会被污染，且"绕过封装直接用 C API"
/// 变得随手可做。因此这里只暴露 `st::syntax` 的 C++ 类型，
/// `TSParser`/`TSTree`/`TSNode` 一个都不出现在签名上。
///
/// 手段是最朴素的 pimpl：C 类型全部藏在 `.cpp` 里，头文件只用
/// `std::shared_ptr`/`std::unique_ptr` 持有一个不完整类型的句柄。
///
/// ## 可选依赖：没装也能编译
///
/// tree-sitter **不是**框架依赖，也不进 `third_party/`（体量大、只有个别应用要）。
/// 它放在 `deps/`（不入库，用 `tools/fetch_deps.py` 拉取）。应用在自己的
/// `targets.<名>` 里接入（`include_dirs` + `sources`），框架与其它目标看不到。
///
/// 若 `deps/tree-sitter` 不在（别人克隆仓库但没拉依赖），本头照样能编译：
/// 实现文件用 `__has_include` 判分支，`st::syntax::available()` 返回 false，
/// 解析退化为空结果。调用方据此降级到词法器——**别让缺失的可选依赖变成构建失败**。
///
/// ## 生命周期（本层唯一比原始 API 多做的事）
///
/// tree-sitter 的 `TSNode` 指向树内部，树销毁后节点全部失效。本层让每个
/// `Node` 持有树的 `shared_ptr`——忘了顺序也不会悬垂，代价只是一次原子递增。
///
/// ## 典型用法
///
/// ```cpp
/// if (!st::syntax::available()) { /* 降级到词法器 */ }
/// auto language = st::syntax::language_from_shared_object("cpp", path);
/// auto tree = st::syntax::parse(language, source);
/// for (const auto& node : tree.root().named_children()) { ... }
/// ```

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace st::syntax {

/// 实现细节（不完整类型，定义在 `.cpp`）：持有 C 句柄与源码。
/// 头里只出现这个名字，`TSTree`/`TSNode` 一概不出现。
struct TreeImpl;
struct NodeImpl;

/// 依赖是否就绪（`deps/tree-sitter` 已拉取并接进本次构建）。
/// 为 false 时所有接口返回空结果、不崩溃——调用方据此降级。
[[nodiscard]] auto available() -> bool;

/// 源码中的一个位置（0 起算；列是**字节**偏移，不是显示列）。
struct Point {
  std::uint32_t row = 0;
  std::uint32_t column = 0;
};

/// 源码中的一段范围（半开区间 `[start, end)`）。
struct Range {
  Point start;
  Point end;
};

/// 一门语言（tree-sitter 的语法定义，由**语言包**提供）。
///
/// 语言包（如 `tree-sitter-cpp`）是另一个依赖，与运行时分开。本层只承载
/// "拿到了一门语言"这件事，不决定语言包从哪来——那由应用定
/// （动态库 / 静态链接 / 内置一组）。
class Language {
 public:
  Language() = default;

  /// 从已加载的语言构造。
  ///
  /// `handle` 必须是语言包导出的 `tree_sitter_<lang>()` 的返回值；
  /// `name` 只用于日志与调试（如 `"cpp"`）。
  ///
  /// **为何不做"从共享库路径加载"**：tree-sitter 本身不负责这件事——
  /// 它的 API 里没有任何 `ts_language_open`/`dlopen` 封装（已核对 api.h）。
  /// 语言包加载属于**宿主应用**的职责（`LoadLibrary`/`dlopen` + `dlsym`），
  /// 因为各平台差异大、且静态链接时根本不需要它。本层不去包一层
  /// 二手抽象——那只会让静态链接场景多绕一步。
  [[nodiscard]] static auto from_handle(void* handle, std::string_view name) -> Language;

  [[nodiscard]] auto valid() const -> bool { return raw_ != nullptr; }
  [[nodiscard]] auto name() const -> std::string_view { return name_; }

 private:
  void* raw_ = nullptr;   ///< `const TSLanguage*`，公共头不写它的类型
  std::string name_;

  friend auto parse(const Language& language, std::string_view source) -> class Tree;
};

/// 一个语法节点（值类型，可复制、可移动）。
class Node {
 public:
  Node() = default;

  /// 节点种类的原始名字（语法包定义的，如 `function_definition`）。
  /// 空节点返回空串。
  [[nodiscard]] auto type() const -> std::string;

  /// 在源码中的范围。
  [[nodiscard]] auto range() const -> Range;

  /// 节点的源码文本（视图指向树持有的源码副本，树活着就有效）。
  [[nodiscard]] auto text() const -> std::string_view;

  /// 命名的子节点（排除标点、运算符等匿名节点）。
  [[nodiscard]] auto named_children() const -> std::vector<Node>;

  /// 命名的子节点个数（比 `named_children().size()` 省一次分配）。
  [[nodiscard]] auto named_child_count() const -> std::uint32_t;

  /// 按字段名取子节点（`name`、`parameters`、`body` 等）；没有则返回空节点。
  [[nodiscard]] auto child_by_field(std::string_view field) const -> Node;

  /// 下一个兄弟（同层遍历用；没有则返回空节点）。
  [[nodiscard]] auto next_sibling() const -> Node;

  /// 是否有效（空节点、或指向已销毁树的节点为 false）。
  [[nodiscard]] auto valid() const -> bool;

 private:
  std::shared_ptr<const NodeImpl> impl_;

  explicit Node(std::shared_ptr<const NodeImpl> impl);

  friend class Tree;
  friend auto parse(const Language& language, std::string_view source) -> Tree;
};

/// 语法树（一次解析的结果）。
class Tree {
 public:
  Tree() = default;
  Tree(Tree&&) noexcept;
  auto operator=(Tree&&) noexcept -> Tree&;
  Tree(const Tree&) = delete;
  auto operator=(const Tree&) -> Tree& = delete;
  ~Tree();

  /// 根节点。
  [[nodiscard]] auto root() const -> Node;

  /// 是否有效（依赖缺失、语言无效、解析失败都会得到 false）。
  [[nodiscard]] auto valid() const -> bool;

  /// 解析时传入的源码副本。
  [[nodiscard]] auto source() const -> std::string_view;

 private:
  std::shared_ptr<TreeImpl> impl_;

  friend auto parse(const Language& language, std::string_view source) -> Tree;
};

/// 解析源码，返回语法树。语言无效或依赖缺失时返回 `valid() == false` 的空树。
[[nodiscard]] auto parse(const Language& language, std::string_view source) -> Tree;

}  // namespace st::syntax
