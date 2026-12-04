#include "st/syntax/syntax.hpp"

// ─────────────────────────────────────────────────────────────────────
// 依赖探测：tree-sitter 是**可选**依赖（`deps/tree-sitter/`，不入库）。
//
// 用 `__has_include` 而不是构建期宏：这样「没拉依赖」与「拉了但没接进构建」
// 都能正确降级，不需要构建系统额外传 `-DST_HAS_TREE_SITTER`。
// ─────────────────────────────────────────────────────────────────────
#if __has_include("tree_sitter/api.h")
#include "tree_sitter/api.h"
#define ST_HAS_TREE_SITTER 1
#else
#define ST_HAS_TREE_SITTER 0
#endif

namespace st::syntax {

auto available() -> bool { return ST_HAS_TREE_SITTER != 0; }

// ─────────────────────────────────────────────────────────────────────
// 两个 Impl —— 唯一持有 C 类型的地方。
//
// `TSNode` 在 api.h 里是**公开字段的结构体**，放进头文件就泄漏了；
// pimpl 把它挡在 .cpp 里，代价是每个 Node 多一次堆分配——
// 但 Node 只在遍历时短命存在，用这点换"公共头零 C 类型"是划算的。
// ─────────────────────────────────────────────────────────────────────
struct NodeImpl {
#if ST_HAS_TREE_SITTER
  TSNode node{};
#endif
  // 树的引用：让节点比树活得久时不会悬垂（`TSNode` 只是指向树内部的下标，
  // 树一销毁就全部失效）。
  std::shared_ptr<const TreeImpl> tree;
};

struct TreeImpl {
#if ST_HAS_TREE_SITTER
  TSTree* tree = nullptr;
  const TSLanguage* language = nullptr;
#endif
  std::string source;

  ~TreeImpl() {
#if ST_HAS_TREE_SITTER
    if (tree != nullptr) ts_tree_delete(tree);
#endif
  }
};

auto Language::from_handle(void* handle, std::string_view name) -> Language {
  Language language;
  language.raw_ = handle;
  language.name_ = std::string{name};
  return language;
}

// ─────────────────────────────────────────────────────────────────────
// parse
// ─────────────────────────────────────────────────────────────────────
auto parse(const Language& language, std::string_view source) -> Tree {
  Tree tree;
#if ST_HAS_TREE_SITTER
  if (language.raw_ == nullptr) return tree;      // 语言无效 → 空树

  auto impl = std::make_shared<TreeImpl>();
  impl->language = static_cast<const TSLanguage*>(language.raw_);
  impl->source = std::string{source};

  // 源码指针必须活到 tstree 建好（tree-sitter 只读一次、会把需要的东西拷进树）。
  // 这里用 impl->source 而不是调用方传来的 view——view 可能短命。
  TSParser* parser = ts_parser_new();
  if (parser == nullptr) return tree;
  if (!ts_parser_set_language(parser, impl->language)) {
    ts_parser_delete(parser);
    return tree;
  }

  TSInput input{};
  // tree-sitter 的 TSInput 用函数指针读源码；这里给一个直接把整个字符串
  // 递过去的实现（大文件也能工作，因为 tree-sitter 按需索取）。
  input.payload = &impl->source;
  input.read = [](void* payload, std::uint32_t byte_index, TSPoint position, std::uint32_t* bytes_read)
      -> const char* {
    (void)position;
    const auto* text = static_cast<const std::string*>(payload);
    if (byte_index >= text->size()) {
      *bytes_read = 0;
      return nullptr;
    }
    // 返回从 byte_index 起到结尾的指针；tree-sitter 会在下一个 read 里带新偏移回来。
    const char* start = text->data() + byte_index;
    *bytes_read = static_cast<std::uint32_t>(text->size() - byte_index);
    return start;
  };
  input.encoding = TSInputEncodingUTF8;

  impl->tree = ts_parser_parse(parser, nullptr, input);
  ts_parser_delete(parser);

  if (impl->tree == nullptr) return tree;
  tree.impl_ = std::move(impl);
#else
  (void)language;
  (void)source;
#endif
  return tree;
}

// ─────────────────────────────────────────────────────────────────────
// Tree
// ─────────────────────────────────────────────────────────────────────
Tree::Tree(Tree&&) noexcept = default;
auto Tree::operator=(Tree&&) noexcept -> Tree& = default;
Tree::~Tree() = default;

auto Tree::valid() const -> bool { return impl_ != nullptr; }

auto Tree::source() const -> std::string_view {
  return impl_ != nullptr ? std::string_view{impl_->source} : std::string_view{};
}

auto Tree::root() const -> Node {
  if (impl_ == nullptr) return Node{};
#if ST_HAS_TREE_SITTER
  auto node_impl = std::make_shared<NodeImpl>();
  node_impl->node = ts_tree_root_node(impl_->tree);
  node_impl->tree = impl_;
  return Node{std::move(node_impl)};
#else
  return Node{};
#endif
}

// ─────────────────────────────────────────────────────────────────────
// Node
// ─────────────────────────────────────────────────────────────────────
Node::Node(std::shared_ptr<const NodeImpl> impl) : impl_(std::move(impl)) {}

auto Node::valid() const -> bool {
#if ST_HAS_TREE_SITTER
  return impl_ != nullptr && ts_node_is_null(impl_->node) == false;
#else
  return false;
#endif
}

auto Node::type() const -> std::string {
#if ST_HAS_TREE_SITTER
  if (!valid()) return {};
  return std::string{ts_node_type(impl_->node)};
#else
  return {};
#endif
}

auto Node::range() const -> Range {
#if ST_HAS_TREE_SITTER
  if (!valid()) return {};
  const TSPoint start = ts_node_start_point(impl_->node);
  const TSPoint end = ts_node_end_point(impl_->node);
  return Range{Point{start.row, start.column}, Point{end.row, end.column}};
#else
  return {};
#endif
}

auto Node::text() const -> std::string_view {
#if ST_HAS_TREE_SITTER
  if (!valid() || impl_->tree == nullptr) return {};
  const std::string& source = impl_->tree->source;
  const std::uint32_t start = ts_node_start_byte(impl_->node);
  const std::uint32_t end = ts_node_end_byte(impl_->node);
  if (start >= source.size() || end > source.size() || start > end) return {};
  return std::string_view{source}.substr(start, end - start);
#else
  return {};
#endif
}

auto Node::named_child_count() const -> std::uint32_t {
#if ST_HAS_TREE_SITTER
  if (!valid()) return 0;
  return ts_node_named_child_count(impl_->node);
#else
  return 0;
#endif
}

auto Node::named_children() const -> std::vector<Node> {
  std::vector<Node> children;
#if ST_HAS_TREE_SITTER
  if (!valid()) return children;
  const std::uint32_t count = ts_node_named_child_count(impl_->node);
  children.reserve(count);
  for (std::uint32_t index = 0; index < count; ++index) {
    auto child_impl = std::make_shared<NodeImpl>();
    child_impl->node = ts_node_named_child(impl_->node, index);
    child_impl->tree = impl_->tree;
    children.push_back(Node{std::move(child_impl)});
  }
#else
  (void)children;
#endif
  return children;
}

auto Node::child_by_field(std::string_view field) const -> Node {
#if ST_HAS_TREE_SITTER
  if (!valid()) return Node{};
  const std::string name{field};
  const TSFieldId id = ts_language_field_id_for_name(
      ts_node_language(impl_->node), name.c_str(), static_cast<std::uint32_t>(name.size()));
  if (id == 0) return Node{};
  const TSNode child = ts_node_child_by_field_id(impl_->node, id);
  if (ts_node_is_null(child)) return Node{};
  auto child_impl = std::make_shared<NodeImpl>();
  child_impl->node = child;
  child_impl->tree = impl_->tree;
  return Node{std::move(child_impl)};
#else
  (void)field;
  return Node{};
#endif
}

auto Node::next_sibling() const -> Node {
#if ST_HAS_TREE_SITTER
  if (!valid()) return Node{};
  const TSNode sibling = ts_node_next_named_sibling(impl_->node);
  if (ts_node_is_null(sibling)) return Node{};
  auto sibling_impl = std::make_shared<NodeImpl>();
  sibling_impl->node = sibling;
  sibling_impl->tree = impl_->tree;
  return Node{std::move(sibling_impl)};
#else
  return Node{};
#endif
}

}  // namespace st::syntax
