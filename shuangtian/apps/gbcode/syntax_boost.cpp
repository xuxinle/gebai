#include "syntax_boost.hpp"

#include <chrono>
#include <cstdio>
#include <optional>
#include <string>

#include "grammar_loader.hpp"

#if __has_include("st/treesitter/treesitter.hpp")
#include "st/treesitter/treesitter.hpp"
#define GBCODE_HAS_TREESITTER 1
#else
#define GBCODE_HAS_TREESITTER 0
#endif

#if GBCODE_HAS_TREESITTER
// ## 两层策略（体积治理，2026-12-05）
//
// **静态链接 8 种**（下面的 extern 声明 + `st.pkg` 的 `optional_sources`）：
// 最高频的语言，零延迟。
//
// **插件 13 种**（`grammars/<tree_sitter_name>.dll`）：首次真用到才 `dlopen`。
// 它们**不在这里声明**——指针从 DLL 取（见 `resolve_language`）。
//
// 为何这样分：21 种语法表共 26.5MB（一个 35.4MB exe 的 75%），而最大那几门
// （C# 5.2 / Swift 4.1 / Kotlin 4.0 / Ruby 2.1）恰好最少被打开；
// 而 C++（3.2MB）虽然也大，却是本项目的主体语言——打开任意 .cpp 的第一帧就要它，
// 不能改成加载（首次着色会多一次 dlopen 的耗时）。
//
// 新增语言时的完整步骤：
//  ① `st.pkg` 加 `optional_sources` 两行（静态）或加一个 `grammar_<名>` 共享库目标（插件）；
//  ② 静态：加这里的 `extern "C"` + `kLanguages` 表项（`plugin = false`）；
//     插件：只加 `kLanguages` 表项（`plugin = true`，`entry` 留空）。
extern "C" const void* tree_sitter_c(void);
extern "C" const void* tree_sitter_cpp(void);
extern "C" const void* tree_sitter_python(void);
extern "C" const void* tree_sitter_rust(void);
extern "C" const void* tree_sitter_javascript(void);
extern "C" const void* tree_sitter_typescript(void);
extern "C" const void* tree_sitter_tsx(void);
extern "C" const void* tree_sitter_json(void);
extern "C" const void* tree_sitter_markdown(void);
extern "C" const void* tree_sitter_markdown_inline(void);
#endif

namespace gbcode {
namespace {

#if GBCODE_HAS_TREESITTER
/// 语言名 → （语言包入口, tree-sitter 用的语言名）。
///
/// 两处名字**不一样**：编辑器叫 `"cpp"`，而 `Kind` 映射表里的语言键也必须是
/// `"cpp"`（表按它匹配专属项）。语言包入口则是 C 符号 `tree_sitter_cpp`。
struct LanguageEntry {
  std::string_view editor_name;
  /// 静态链接的入口（高频 8 种）。**插件语言为空**。
  const void* (*entry)();
  std::string_view tree_sitter_name;
  /// 是否来自插件（`grammars/<键>.dll`）。
  bool plugin{false};
};

constexpr LanguageEntry kLanguages[] = {
    // `editor_name` 用词法层注册的主名；`tree_sitter_name` 必须与
    // st-treesitter 的 kKindTable 语言键**逐字一致**（不一致 = 静默无着色）。
    //
    // ## 两层策略（体积治理，2026-12-05）
    //
    // **高频 8 种静态链接**（`plugin = false`）：它们是最常用的，零延迟最重要。
    // **其余 13 种走插件**（`plugin = true`）：首次真用到才 `dlopen`，
    //   exe 里不再包含它们的语法表。
    //
    // 为何分两层而不是全插件：C++ 的语法表 3.2MB，而打开任意 .cpp 的第一帧
    // 就要用它——为省 3.2MB 让每个 C++ 文件的首次着色卡 5ms 不划算。
    // 反过来 C#/Swift/Kotlin 合计 13MB，而绝大多数会话一个文件也没打开过。
    {"c", &tree_sitter_c, "c", false},
    {"cpp", &tree_sitter_cpp, "cpp", false},
    {"python", &tree_sitter_python, "python", false},
    {"rust", &tree_sitter_rust, "rust", false},
    {"javascript", &tree_sitter_javascript, "javascript", false},
    {"typescript", &tree_sitter_typescript, "typescript", false},
    {"json", &tree_sitter_json, "json", false},
    {"markdown", &tree_sitter_markdown, "markdown", false},

    // —— 插件语言（`grammars/<tree_sitter_name>.dll`）——
    // `entry` 留空，实际指针在首次加载时从 DLL 取（见 `resolve_entry`）。
    {"csharp", nullptr, "c_sharp", true},
    {"swift", nullptr, "swift", true},
    {"kotlin", nullptr, "kotlin", true},
    {"ruby", nullptr, "ruby", true},
    {"shell", nullptr, "bash", true},
    {"php", nullptr, "php", true},
    {"java", nullptr, "java", true},
    {"go", nullptr, "go", true},
    {"yaml", nullptr, "yaml", true},
    {"css", nullptr, "css", true},
    {"lua", nullptr, "lua", true},
    {"toml", nullptr, "toml", true},
    {"html", nullptr, "html", true},
};

/// 找编辑器语言对应的语言包条目；没有则 `nullptr`。
[[nodiscard]] auto language_entry_for(std::string_view editor_language) -> const LanguageEntry* {
  for (const auto& item : kLanguages) {
    if (item.editor_name == editor_language) return &item;
  }
  return nullptr;
}

/// 取条目的**语言指针**（`const TSLanguage*`，交给 `Language::from_handle`）。
///
/// 两条路径归一到这里：
/// · **静态语言**：调它的 `entry()` 函数（直接链进 exe，零开销）；
/// · **插件语言**：交给 `GrammarLoader` 去 `dlopen` + 取符号 + 调一次。
///   找不到插件时返回 `nullptr`（**正常降级**，不是错误）。
///
/// 为何把两条路径合在一个函数：调用方（`compute()`）不该关心
/// “这门语言是链进来的还是加载的”——那是实现细节，泄漏出去就是两处开关。
[[nodiscard]] auto resolve_language(const LanguageEntry& item) -> const void* {
  if (!item.plugin) {
    return item.entry != nullptr ? item.entry() : nullptr;
  }
  return grammar_loader().load(item.tree_sitter_name);
}

/// 把 tree-sitter 的 `Kind` 映射到编辑器的 `TokenKind`。
///
/// ## 为何要映射这么多
///
/// `semantic_spans` 输出的是**全语义类别**。只映射字符串/注释/数字的话，
/// 函数名、类型名、命名空间名就会被丢掉，于是一堆位置退回词法器的猜测——
/// 而词法器恰好在这些点上只能靠字符形态猜：
///
/// | 位置 | 词法器看到 | 实际语义 |
/// |---|---|---|
/// | `namespace st::app` 的 `app` | 一个标识符 | 命名空间名 |
/// | `-> Status` 的 `Status` | 一个标识符 | 返回类型 |
/// | `<string>` | 一个 `<` 号 | 头文件名 |
///
/// 所以**每一类有能力表达的都要输出**。`Identifier`/`Other` 不输出：
/// 前者默认就是前景色（输出了也看不出差别），后者拿不到类型名。
auto to_token_kind(st::treesitter::Kind kind) -> st::text::TokenKind {
  switch (kind) {
    case st::treesitter::Kind::Comment: return st::text::TokenKind::Comment;
    case st::treesitter::Kind::String: return st::text::TokenKind::String;
    case st::treesitter::Kind::Char: return st::text::TokenKind::String;
    case st::treesitter::Kind::Number: return st::text::TokenKind::Number;
    case st::treesitter::Kind::Keyword: return st::text::TokenKind::Keyword;
    case st::treesitter::Kind::Type: return st::text::TokenKind::Type;
    // 内建类型（int/char/bool）：VSCode 的 C++ 语法把它标成 storage.type（浅色主题红），
    // 与用户类型（CommonOptions，青绿）不同色。这边唯一的红色类别是 Keyword。
    case st::treesitter::Kind::PrimitiveType: return st::text::TokenKind::Keyword;
    case st::treesitter::Kind::Function: return st::text::TokenKind::Function;
    case st::treesitter::Kind::Call: return st::text::TokenKind::Function;
    case st::treesitter::Kind::Class: return st::text::TokenKind::Type;
    case st::treesitter::Kind::Namespace: return st::text::TokenKind::Type;
    case st::treesitter::Kind::Preprocessor: return st::text::TokenKind::Preprocessor;
    case st::treesitter::Kind::Operator: return st::text::TokenKind::Operator;
    case st::treesitter::Kind::Punctuation: return st::text::TokenKind::Punctuation;
    case st::treesitter::Kind::Constant: return st::text::TokenKind::Builtin;
    default: return st::text::TokenKind::Plain;
  }
}
#endif

}  // namespace

auto syntax_available() -> bool {
#if GBCODE_HAS_TREESITTER
  return st::treesitter::available();
#else
  return false;
#endif
}

auto pick_highlight_language(std::string_view page_language,
                            const std::vector<std::string>& buffer_languages,
                            std::size_t active) -> std::string {
  // 真值源 = 当前活动缓冲的语言（由 `open_path` / `activate` 写入）。
  //
  // 用 `language_`（页面级）的后果（实测）：那个字段只在 `set_language()`
  // 里写，打开文件不碰它——于是它会停在「上一次手动切的那门语言」。
  // 432 行 README 被当 C++ 解：`parse + semantic_spans` **16.5ms → 905ms**。
  if (active < buffer_languages.size() && !buffer_languages[active].empty()) {
    return buffer_languages[active];
  }
  // 缓冲给不出答案时（无缓冲 / 扩展名不认识）才回退到页面级语言。
  return std::string(page_language);
}

auto syntax_language_for(std::string_view editor_language) -> std::string_view {
#if GBCODE_HAS_TREESITTER
  for (const auto& item : kLanguages) {
    if (item.editor_name == editor_language) return item.tree_sitter_name;
  }
#else
  (void)editor_language;
#endif
  return {};
}

// ─────────────────────────────────────────────────────────────────────
// SyntaxRefresher —— 把连续编辑合并成停手后的一次**增量**解析
// ─────────────────────────────────────────────────────────────────────

/// 由两份文本推导出**一次编辑区间**（公共前缀 + 公共后缀法）。
///
/// ## 为何不向编辑器要编辑点
///
/// 编辑器内部确实有 `dirty_from_byte_`，但它只记"起点"、不记"旧终点"，
/// 而 `TSInputEdit` 需要三者（start / old_end / new_end）。为这一个可由
/// 文本对算出的量去改一个通用组件的公开接口，代价大于收益——
/// 而且算错的编辑区间正是增量解析最危险的输入（`api.h` 明说"可能产生
/// 无意义的结果"，症状是着色莫名少一段，极难归因）。
///
/// ## 口径
///
/// 取「最长公共前缀」与「最长公共后缀」，中间那段就是编辑：
/// 插入 → `old_end == start`；删除 → `new_end == start`。
/// 与 tree-sitter 自己的 `ts_tree_edit` 用法一致。
///
/// 纯插入/纯删除/替换都能正确推导。**代价可忽略**：两个 `memcmp` 级别的线性扫描，
/// 且在"停手 150ms 后"才跑一次。
auto derive_edit(std::string_view old_text, std::string_view new_text) -> DerivedEdit {
  const std::size_t shorter = std::min(old_text.size(), new_text.size());
  std::size_t prefix = 0;
  while (prefix < shorter && old_text[prefix] == new_text[prefix]) ++prefix;

  std::size_t suffix = 0;
  while (suffix < shorter - prefix &&
         old_text[old_text.size() - 1 - suffix] == new_text[new_text.size() - 1 - suffix]) {
    ++suffix;
  }

  DerivedEdit edit;
  edit.start = prefix;
  edit.old_end = old_text.size() - suffix;
  edit.new_end = new_text.size() - suffix;
  return edit;
}

struct SyntaxRefresher::State {
#if GBCODE_HAS_TREESITTER
  /// 上一次解析的树（增量解析的"锚"）。
  std::optional<st::treesitter::Tree> tree{};
  /// 与 `tree` 配套的语言（切语言后旧树不可复用）。
  std::string language{};
  /// 是否已经因“大文件”推迟过一次全量建树。
  ///
  /// 它的作用是让“推迟”只发生**一次**：首次不建（不阻塞），下一轮 poll 就建。
  /// 若不用这个标志，每次都会重新推迟——大文件就永远拿不到树。
  bool needs_baseline{false};
#endif
};

SyntaxRefresher::SyntaxRefresher() : state_(std::make_unique<State>()) {}
SyntaxRefresher::~SyntaxRefresher() = default;
SyntaxRefresher::SyntaxRefresher(SyntaxRefresher&&) noexcept = default;
auto SyntaxRefresher::operator=(SyntaxRefresher&&) noexcept -> SyntaxRefresher& = default;

void SyntaxRefresher::notify_edit(std::string_view text) {
  // 存副本：编辑器传的 view 指向它自己的缓冲，下一帧可能就失效了。
  // 这里不解析——正是"合并在停手后"的关键：解析只发生一次。
  text_.assign(text);
  dirty_ = true;
  last_edit_ = std::chrono::steady_clock::now();
}

void SyntaxRefresher::notify_language(std::string_view language) {
  // 切语言/切文件：旧树与新语言无关，**必须丢弃**。
  // 留着它去做增量的后果是拿 cpp 的树去解 python——tree-sitter 会给出
  // 一棵看似正常、实则毫无意义的树。
  if (language_ != language) {
#if GBCODE_HAS_TREESITTER
    state_->tree.reset();
    state_->language.clear();
#endif
  }
  language_.assign(language);
  // 切语言时**把待处理的编辑一并吃掉**：旧语言的重解结果对新语言毫无意义。
  dirty_ = true;
  last_edit_ = std::chrono::steady_clock::now();
}

void SyntaxRefresher::sync_language(std::string_view language) {
  // 幂等：相同就直接返回。
  //
  // 为什么必须幂等：帧泵每帧都调。若这里每次都把 `dirty_` 置上并重置停手计时，
  // 就**永远停在“不到 150ms”的状态，一次也不会解析**。
  if (language_ == language) return;
  notify_language(language);
}

auto SyntaxRefresher::poll() -> std::optional<std::vector<st::text::Token>> {
  if (!dirty_) return std::nullopt;
  if (std::chrono::steady_clock::now() - last_edit_ < kIdleDelay) return std::nullopt;

  dirty_ = false;
  return compute();
}

auto SyntaxRefresher::resolve_now(std::string_view text, std::string_view language)
    -> std::vector<st::text::Token> {
  // 换文档场景：文本与语言**一起**收下，不判节流，立刻算。
  //
  // 不能只收文本：`compute()` 的第一道门是 `language_.empty()`，而 `language_`
  // 只由 `notify_language` / `sync_language` 更新（帧泵要下一帧才调）。
  // 分开交给两个接口就给了“文本新、语言还空”的窗口，那时算出的结论是空集——
  // 语义着色从未生效（实测：切完标签 `int`/`char` 一直是词法器的类型青绿，
  // 而不是 `storage.type` 的橙红）。
  //
  // 语言变了必须丢旧树：`notify_language` 里做了那件事，直接复用。
  if (language_ != language) {
    notify_language(language);
  }
  text_.assign(text);
  dirty_ = false;
  return compute();
}

auto SyntaxRefresher::compute() -> std::vector<st::text::Token> {

  if (language_.empty()) {
    return std::vector<st::text::Token>{};
  }

#if GBCODE_HAS_TREESITTER
  const auto language = language_entry_for(language_);
  if (language == nullptr) {
    // 这个语言没有语法包：清掉覆盖，并丢弃旧树（它属于别的语言）。
    state_->tree.reset();
    state_->language.clear();
    return std::vector<st::text::Token>{};
  }

  // 取语言指针：静态语言调 `entry()`，插件语言首次用时 `dlopen`。
  //
  // ⚠ 插件缺失时 `resolve_language` 返 `nullptr` —— 那是**正常降级**，
  // 不是错误：清掉外部覆盖、只用词法器，用户看不出异常（只是少一些颜色）。
  const void* language_ptr = resolve_language(*language);
  if (language_ptr == nullptr) {
    state_->tree.reset();
    state_->language.clear();
    return std::vector<st::text::Token>{};
  }
  const auto handle = st::treesitter::Language::from_handle(
      const_cast<void*>(language_ptr), std::string{language->tree_sitter_name});
  if (!handle.valid()) {
    return std::vector<st::text::Token>{};
  }

  // ## 首次 vs 后续
  //
  // **首次全量**受 `kMaxLines` 约束（2000 行 11ms，超过它第一次打开就要等一下）。
  // **后续增量**不受行数限制：实测 16500 行单字插入 2ms，与文件大小基本无关。
  //
  // ⚠ 但「超限就永远不管」是个陷阱：那样大文件**永远拿不到树**，
  // 于是 `reusable` 永远为假，增量永远启动不了——功能对最需要它的场景失效。
  //
  // 所以超限时**降级成后台任务**：本次先返回空（不阻塞帧），
  // 把全文解析挂牌，下一帧或更晚空闲时再做，做完就有树了。
  // 这样“打开大文件”不会卡，而“打开后编辑”能拿到增量。
  const bool reusable = state_->tree.has_value() && state_->tree->valid() &&
                        state_->language == language_;
  std::size_t lines = 1;
  for (const char ch : text_) {
    if (ch == '\n') ++lines;
  }

  st::treesitter::Tree next;
  if (reusable) {
    const auto derived = derive_edit(parsed_text_, text_);
    st::treesitter::Edit edit;
    edit.start = derived.start;
    edit.old_end = derived.old_end;
    edit.new_end = derived.new_end;
    next = st::treesitter::parse_incremental(handle, parsed_text_, text_, edit, *state_->tree);
  } else {
    // ## 没有可用旧树（首次打开 / 切了语言 / 上轮解析失败）
    //
    // 大文件的全量解析要几百毫秒，不能直接卡在帧里。所以：
    //
    // · **首次**（`needs_baseline == false`）遇到大文件 → 只返回空、把 `needs_baseline`
    //   置上，**不解析**。用户看到一个没结构高亮的编辑器（但能立刻输入）；
    // · **后续**（`needs_baseline == true`，即已经停手过至少一个 kIdleDelay）
    //   → 做那一次全量，把树备好。之后所有编辑都走增量。
    //
    // 于是大文件的代价是“打开后多停一拍才有高亮”，而不是“永远没有”或“打开就卡”。
    if (lines > kMaxLines && !state_->needs_baseline) {
      state_->tree.reset();
      state_->language.clear();
      parsed_text_ = text_;
      state_->needs_baseline = true;
      dirty_ = true;               // 下一轮 poll 继续（那时会真的建树）
      last_edit_ = std::chrono::steady_clock::now();
      return std::vector<st::text::Token>{};
    }
    next = st::treesitter::parse(handle, text_);
    state_->needs_baseline = false;
  }

  if (!next.valid()) {
    state_->tree.reset();
    state_->language.clear();
    parsed_text_ = text_;
    return std::vector<st::text::Token>{};
  }

  // ## 用语义着色，但**不接管关键字**
  //
  // `semantic_spans` 给的是全语义类别。直接全部交给编辑器有一个真实问题：
  //
  // tree-sitter 只暴露**命名节点**，`namespace`/`struct`/`auto`/`if` 这些
  // **匿名节点不在 `named_children()` 里**——它们**永远**不会出现在结果中。
  // 而编辑器的“外部高亮覆盖”是**按区间**的，不覆盖就等于词法器继续说。
  // 两者正好互补：关键字交给词法器，其余语义点交给解析器。
  //
  // 唯一的例外是 `Preprocessor`：词法器把它**整行**染成一个颜色
  //（`line_of(TokenKind::Preprocessor, true)`），于是 `#include <string>` 里的
  // `<string>` 拿不到自己的颜色。而解析器只把它染到 `#include` 这 8 个字节，
  // 行内其余部分交给内层节点——这是 VSCode 的样子。
  auto spans = st::treesitter::semantic_spans(next);
  state_->tree = std::move(next);
  state_->language = std::string{language_};
  parsed_text_ = text_;

  std::vector<st::text::Token> tokens;
  tokens.reserve(spans.size());
  for (const auto& span : spans) {
    const auto kind = to_token_kind(span.kind);
    if (kind == st::text::TokenKind::Plain) continue;
    tokens.push_back(st::text::Token{kind, span.begin, span.end});
  }
  return tokens;
#else
  // 没有依赖：只保留"该清掉了"的语义。
  parsed_text_ = text_;
  return std::vector<st::text::Token>{};
#endif
}

}  // namespace gbcode
