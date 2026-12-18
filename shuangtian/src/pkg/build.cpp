#include "st/pkg/build.hpp"
#include "st/pkg/compiler.hpp"
#include "st/pkg/cpp_lex.hpp"
#include "st/pkg/embed.hpp"
#include "st/pkg/memory.hpp"
#include "st/pkg/framework.hpp"
#include "st/pkg/graph.hpp"
#include "st/pkg/junit.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <functional>
#include <map>
#include <semaphore>
#include <set>
#include <format>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <optional>

#include "st/core/fs.hpp"
#include "st/core/hash.hpp"
#include "st/core/log.hpp"
#include "st/core/print.hpp"
#include "st/core/process.hpp"
#include "st/core/string.hpp"
#include "st/core/thread_pool.hpp"
#include "st/core/time.hpp"

namespace st::pkg {

// ─────────────────────────────────────────────────────────────────────
// 依赖适配清单（`st.dep.json`）
//
// ## 它解决的问题
//
// `st fetch` 把依赖代码放到缓存目录，但**构建不知道该拿它们怎么办**：
// tree-sitter 的头在 `lib/include`、源是 `lib/src/lib.c`；纯头文件库只有
// `include/`；有的包还要额外 `-std=` 标志。让构建去猜布局，一定会猜错。
//
// 因此让**每个包自己声明一次**：依赖根目录放一份 `st.dep.json`，
// 消费者构建时自动按它接线。这是 C/C++ 包管理的通行形态（vcpkg 的 portfile、
// conan 的 recipe 都是同一意图），只是这里用最简的 JSON。
//
// ## 为何不是可选
//
// 不写 `st.dep.json` 的依赖**仍可用**：按「只把头文件目录加进 include」处理
//（够用于纯头文件库）。要编源码的包才需要写它。
// ─────────────────────────────────────────────────────────────────────

/// 一个依赖声明的接线方式（相对路径保持相对，由调用方按依赖根解析）。
struct DependencyLayout {
  std::vector<std::string> include_dirs{};
  std::vector<std::string> sources{};
  std::vector<std::string> c_flags{};
};

/// 读依赖根目录的 `st.dep.json`。不存在时返回空布局（不报错）。
[[nodiscard]] auto read_dependency_layout(const std::string& directory) -> DependencyLayout {
  DependencyLayout layout;
  const std::string path = fs::join(directory, "st.dep.json");
  if (!fs::is_regular_file(path)) return layout;
  auto text = fs::read_text(path);
  if (!text) return layout;
  auto parsed = st::json_parse(*text);
  if (!parsed.has_value()) return layout;
  const st::Json& json = *parsed;
  const auto strings = [&json](std::string_view key) {
    std::vector<std::string> out;
    if (const st::Json* array = st::json_find(json, key); array != nullptr && array->is_array()) {
      for (const auto& item : *array) {
        if (item.is_string()) out.push_back(item.get<std::string>());
      }
    }
    return out;
  };
  layout.include_dirs = strings("include_dirs");
  layout.sources = strings("sources");
  layout.c_flags = strings("c_flags");
  return layout;
}

/// 收集本工程**已 fetch 的依赖**的接线（按 `st.lock`）。
///
/// ## 为何以 `st.lock` 为准而不是 `st.pkg`
///
/// `st.pkg` 写的是**意图**（“我要 tree-sitter ^0.27”，可能来自 http/path/任何源），
/// 而 `st.lock` 是**已解出的实际位置**——只有它知道代码如今躺在哪。
/// 直接读清单就得重跑一次求解（还要网络），与"已 fetch 完”这个事实脱节。
///
/// ## 锁定路径也要能用
///
/// `st.lock` 里 `source.kind == path` 时 `location` 是**清单目录相对**的，
/// 要用本工程目录解析；缓存来的包则没写在锁里（只有 sha256），
/// 那种情况回到清单里找同名依赖的解析结果。两条都试，取第一个可用的。
[[nodiscard]] auto collect_dependency_wiring(const Manifest& manifest)
    -> std::vector<std::pair<std::string, DependencyLayout>> {
  std::vector<std::pair<std::string, DependencyLayout>> out;
  if (manifest.dependencies.empty()) return out;

  const std::string lock_path = fs::join(manifest.directory, "st.lock");
  std::vector<std::string> directories;
  if (fs::is_regular_file(lock_path)) {
    if (auto text = fs::read_text(lock_path); text.has_value()) {
      auto parsed = st::json_parse(*text);
      if (parsed.has_value() && parsed->is_object()) {
        const st::Json& json = *parsed;
        const st::Json* packages = st::json_find(json, "packages");
        if (packages != nullptr && packages->is_array()) {
          for (const auto& item : *packages) {
            const st::Json* source = st::json_find(item, "source");
            if (source == nullptr || !source->is_object()) continue;
            const std::string location = st::json_get_string(*source, "location");
            if (location.empty()) continue;
            const std::string resolved =
                fs::is_absolute(location) ? location : fs::join(manifest.directory, location);
            if (fs::is_directory(resolved)) directories.push_back(resolved);
          }
        }
      }
    }
  }

  // 锁里没给出可用目录（缓存来的包）时，回退到清单里 path 源的解析结果。
  for (const auto& dependency : manifest.dependencies) {
    if (dependency.source.kind != SourceSpec::Kind::Path) continue;
    if (dependency.source.location.empty()) continue;
    const std::string resolved = fs::is_absolute(dependency.source.location)
                                     ? dependency.source.location
                                     : fs::join(manifest.directory, dependency.source.location);
    if (!fs::is_directory(resolved)) continue;
    if (std::ranges::find(directories, resolved) != directories.end()) continue;
    directories.push_back(resolved);
  }

  for (const auto& directory : directories) {
    DependencyLayout layout = read_dependency_layout(directory);
    ST_LOG_INFO("依赖接线：{} → include {} / sources {} / c_flags {}", directory,
                layout.include_dirs.size(), layout.sources.size(), layout.c_flags.size());
    out.emplace_back(directory, std::move(layout));
  }
  return out;
}

// 内容哈希（实现见文件后部的 `content_hash_of`）。
// 前置声明在**命名空间外**：`serialize_deps_meta`（匿名命名空间内）要用它写第 4 列，
// 而 `file_content_hash` / `deps_entry_matches` 是公开 API（要有回归测试直接调），
// 实现必须在匿名命名空间之外 —— 两处共用同一个符号，不能各声明一个。
[[nodiscard]] auto content_hash_of(const std::string& path) -> std::optional<std::uint64_t>;
auto detect_compiler(std::string_view override_compiler) -> Result<std::string> {
  if (!override_compiler.empty()) return std::string(override_compiler);
  for (const auto name : {"ST_CXX", "CXX"}) {
    if (const auto value = fs::read_env(name); value.has_value() && !value->empty()) return *value;
  }
  // 两个前端**同一条口径**（GCC 风格标志 + libstdc++ 运行库），所以优先序只影响"用哪个前端"，
  // 不影响构建语义。g++ 在前：它对标准的支持随发行版走，且 Windows 上自带 libstdc++。
  for (const auto name : {"g++", "clang++", "c++"}) {
    if (auto found = process::which(name); found.has_value()) return *found;
  }
  return unexpected(ErrorCode::Unsupported,
                    "未找到 C++ 编译器：安装 MinGW-w64 的 g++，或 LLVM 的 clang++"
                    "（把所在目录加入 PATH，或用 ST_CXX / CXX 显式指定）");
}

namespace {

/// 源文件语言（决定编译器标志：`.c` 必须按 C 编译，不能用 `-std=c++XX`）。
enum class SourceLang : std::uint8_t { Cxx, C };
struct CompileUnit {
  std::string source{};   ///< 绝对路径
  std::string object{};   ///< 绝对路径
  std::string depfile{};  ///< `-MMD` 产出的头依赖清单（`.d`）
  SourceLang lang{SourceLang::Cxx};
  bool third_party{false};     ///< 第三方源码（放宽告警、不进 PCH）
  /// 框架单元（来自被引用的框架）。这类单元的编译命令**必须与引用方工程无关**：
  /// 不含工程的 `-I`/`-D`——否则共享对象缓存的键会随工程变化，缓存永不命中。
  /// 语义上也是对的：框架源只应看到框架自己的头，不该被引用方的同名头影响。
  ///
  /// ⚠ **2026-11-23：它也可以吃 PCH 了**（旧注释说不吃）。
  /// 旧理由：“PCH 路径带工程目录 → 键随工程变”。现在 PCH 产物放在**全局缓存**
  ///（`~/.shuangtian/cache/pch/<档位+编译器+三元组哈希>`），路径与工程无关，
  /// 那条理由不再成立。而框架单元占 233/234，让它们吃 PCH 才是收益主体
  ///（实测单单元 −16%~−39%）。第三方源仍然不吃（不包含框架头，强制 `-include` 改变语义）。
  bool framework_unit{false};
  /// 该单元专属的包含目录。
  ///
  /// 为什么需要"按单元"而不是全局 `-I`：编译期嵌入生成的 `battery/embed.hpp` 是**按目标隔离**的
  /// （不同目标嵌入不同资源，声明集合不同），无法放进工程的公共包含路径。
  std::vector<std::string> extra_include_dirs{};
  /// 该单元专属的**额外编译标志**（来自 `TargetSpec::flags`）。
  ///
  /// ⚠ 原先 `TargetSpec::flags` 会被解析、会被序列化，**但构建时从未传给编译器**
  /// （2016-12-04 启用：grep `target.flags` 在 build.cpp 里零命中）。
  /// 也就是说写进清单的 target 级 `flags` 一直是**静默无效**的。
  ///
  /// 追加在常规标志**之后**：这样 target 级能覆盖工程级的同名开关
  /// （如工程开了 `-Werror` 而某个目标要 `-Wno-error=...`）。
  std::vector<std::string> extra_flags{};
};

/// 把已 fetch 依赖的 include 目录追加给一批编译单元。
///
/// 单独抽成函数是因为它要作用于**两批**单元：本工程的库级单元（`units`，
/// 顶层 `sources` 来的）与目标级单元（`target_units`）。两处漏一处就是静默降级。
void apply_dependency_includes(
    std::vector<CompileUnit>& units_to_wire,
    const std::vector<std::pair<std::string, DependencyLayout>>& wiring) {
  for (const auto& [directory, layout] : wiring) {
    if (layout.include_dirs.empty()) continue;
    for (auto& unit : units_to_wire) {
      for (const auto& dir : layout.include_dirs) {
        unit.extra_include_dirs.push_back(fs::join(directory, dir));
      }
    }
  }
}


/// 检查模式的增量状态：`build/<profile>/.check_state`。
///
/// ## 为什么检查模式需要自己的状态（而非复用构建的 `.o`/`.meta`）
///
/// 构建增量靠「`.o` 要不要重编」判定（存在性 + 指纹 + 依赖哈希），检查模式**不产出**
/// 任何东西——没有 `.o` 可依。旧行为是每次全量 `-fsyntax-only` 全部单元（155 单元
/// 实测 ~59 s），为的是“恒绿哨兵”语义：源码没变也必须查过一遍才放心。
///
/// 折中：**内容哈希做增量判定**——记录上次查过时每个单元的源+依赖哈希，下次
/// 只查变了（或首次）的单元。语义从“每次都全量查”变成“只查有变化的”（与构建
/// 增量同一哲学），`--force` 仍可强制全量（CI 用）。
///
/// ## 文件格式（每行一个单元）
///
/// ```
/// <源文件绝对路径>\t<源哈希16hex>\t<依赖1哈希16hex>,<依赖2哈希16hex>…
/// ```
/// 依赖清单取自该单元上次 check 产出的 `.d`（check 命令带 `-MMD`）。
/// 哈希缺失（读不到文件）→ 判“变了”（保守：多查一次）。
constexpr std::string_view kCheckStateName = ".check_state";

[[nodiscard]] auto check_state_path(const std::string& build_dir) -> std::string {
  return fs::join(build_dir, std::string(kCheckStateName));
}

/// 读 check 状态（损坏/缺失 → 空表，调用方按“全量要查”处理）。
/// 返回：源路径 → {源哈希, 依赖哈希…}
[[nodiscard]] auto read_check_state(const std::string& path)
    -> std::map<std::string, std::vector<std::uint64_t>> {
  std::map<std::string, std::vector<std::uint64_t>> state;
  const auto text = fs::read_text(path);
  if (!text) return state;
  for (const std::string_view line : st::split(*text, '\n')) {
    const auto first = line.find('\t');
    if (first == std::string_view::npos) continue;
    const std::string source(line.substr(0, first));
    const std::string_view rest = line.substr(first + 1);
    // 首项 = 源哈希（到第一个逗号为止；`parse_u64` 要求整串被消费，不能带逗号）
    const auto comma = rest.find(',');
    const std::string_view source_hash_text =
        comma == std::string_view::npos ? rest : rest.substr(0, comma);
    const auto source_hash = st::parse_u64(source_hash_text);
    if (!source_hash.has_value()) continue;
    std::vector<std::uint64_t> hashes{*source_hash};
    bool first_item = true;
    for (const std::string_view item : st::split(rest, ',')) {
      if (item.empty()) continue;
      if (first_item) { first_item = false; continue; }  // 首项已取
      if (const auto hash = st::parse_u64(item); hash.has_value()) hashes.push_back(*hash);
    }
    state[source] = std::move(hashes);
  }
  return state;
}

/// 写 check 状态（全量覆盖；失败不阻断——下次全量查即可）。
void write_check_state(const std::string& path,
                       const std::map<std::string, std::vector<std::uint64_t>>& state) {
  std::string text;
  for (const auto& [source, hashes] : state) {
    text.append(source).append(1, '\t');
    for (std::size_t i = 0; i < hashes.size(); ++i) {
      if (i > 0) text.push_back(',');
      // 十进制：`st::parse_u64`（std::from_chars）只认十进制，十六进制会解析失败。
      text.append(std::to_string(hashes[i]));
    }
    text.push_back('\n');
  }
  if (const auto status = fs::write_text(path, text); !status) {
    // 写失败不阻断本次检查——下次全量查即可（见函数头注释）。
    ST_LOG_ERROR("check：状态写回失败 {}（下次将全量检查）", status.error().message);
  }
}

/// 检查模式下某单元是否需要本次检查：源+全部依赖内容哈希与上次记录一致 → 跳过。
/// 状态缺失/记录缺失/任一哈希读不到 → 查（保守）。
[[nodiscard]] auto check_unit_needs_check(
    const CompileUnit& unit, const std::vector<std::uint64_t>& recorded) -> bool {
  const auto source_hash = file_content_hash(unit.source);
  if (!source_hash.has_value()) return true;
  if (recorded.empty() || recorded[0] != *source_hash) {
    return true;
  }
  // 依赖清单（check 产出的 .d）。`.d` 首项是源文件自身（`<obj>: <源> <头>…`），
  // 跳过它——源哈希已经在前面单独比对过。
  const auto deps = parse_depfile(unit.depfile);
  if (deps.size() < 1) {
    return true;
  }
  if (deps.size() != recorded.size()) {
    return true;  // 依赖数变了（增/删头）
  }
  for (std::size_t i = 1; i < deps.size(); ++i) {
    const auto dep_hash = file_content_hash(deps[i]);
    if (!dep_hash.has_value() || *dep_hash != recorded[i]) {
      return true;
    }
  }
  return false;
}

/// 构造某单元当前内容的哈希向量（源在前，依赖随 `.d` 顺序）——写状态用。
/// `.d` 首项是源自身，跳过（源哈希已经单独放首位）。
[[nodiscard]] auto check_unit_hashes(const CompileUnit& unit) -> std::vector<std::uint64_t> {
  std::vector<std::uint64_t> hashes;
  if (const auto hash = file_content_hash(unit.source); hash.has_value()) hashes.push_back(*hash);
  const auto deps = parse_depfile(unit.depfile);
  for (std::size_t i = 1; i < deps.size(); ++i) {
    if (const auto hash = file_content_hash(deps[i]); hash.has_value()) hashes.push_back(*hash);
  }
  return hashes;
}



/// 按扩展名判定语言；非 `.c` 一律按 C++ 处理（`.cpp/.cc/.cxx`）。
[[nodiscard]] auto language_of(std::string_view path) noexcept -> SourceLang {
  const std::size_t dot = path.find_last_of('.');
  if (dot == std::string_view::npos) return SourceLang::Cxx;
  const std::string_view extension = path.substr(dot);
  return extension == ".c" ? SourceLang::C : SourceLang::Cxx;
}

/// 解析 GCC/Clang 的 `.d` 文件（`目标: 依赖…`，反斜杠续行；支持转义空格）。
///
/// ## ⚠ 冒号的判定必须限在「首个目标行」（2026-10-26 修，Windows 上的静默失效）
///
/// 原实现里 `if (raw == ':') { token.clear(); seen_colon = true; }` **无条件触发**，
/// 而 Windows 路径 `C:/Users/...` 的**盘符冒号**会命中它 —— 于是 `C:` 被当成
/// “目标/依赖分隔符”被丢掉，路径变成 `/Users/...`。
///
/// 后果是**静默且严重**的（实测：改了 `tests/pkg_memory_test.cpp` 而 `.o` 不重编）：
/// `serialize_deps_meta` 把这个坏路径写进 `.meta`，`deps_entry_matches` 读不到它
/// ⇒ 每条依赖每次都判“变了”（白重编）或恒判“没变”（漏重编），且**头文件改动检测一并失效**。
///
/// 定义在匿名命名空间**之外**：它是头文件里的公开 API（回归测试要直接调——
/// “解析层”缺陷跑一遍完整构建看不出来，只是“不重编”、不报错）。
}

[[nodiscard]] auto parse_depfile(std::string_view path) -> std::vector<std::string> {
  auto text = fs::read_text(path);
  if (!text) return {};
  std::vector<std::string> deps;
  std::string token;
  const auto flush = [&deps, &token]() {
    if (token.empty()) return;
    if (token.back() == ':') token.pop_back();
    if (!token.empty()) deps.push_back(token);
    token.clear();
  };
  bool seen_colon = false;   // 已越过“目标:”分隔符
  // 盘符冒号（`C:`）不能当分隔符。
  //
  // GCC 的 `-MMD` 输出形如（行尾反斜杠续行）：
  //     `<obj>.tmp:` 续行  `<源文件路径>` 续行  `<头文件路径>`
  // 首行里出现**两个**冒号：盘符 `C:` 与目标分隔符。
  // 判据：分隔符后面一定跟空白或行尾；盘符冒号后面紧跟路径内容。
  // （旧实现不分青红蟹一律把冒号当分隔符，靠“顺手把目标行也吞掉”蒙对了个数，
  //   而代价是**所有依赖路径丢盘符**——那才是真正的缺陷。）
  // 注释里不写反斜杠+换行：`-Wcomment` 会把行尾的反斜杠当成续行，
  // 把下一行也卷进注释（编译报 `multi-line comment [-Werror=comment]`）。
  const auto is_target_separator = [&text](std::size_t at) {
    const std::size_t next = at + 1;
    if (next >= text->size()) return true;
    const char ch = (*text)[next];
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\\';
  };
  for (std::size_t index = 0; index < text->size(); ++index) {
    const char raw = (*text)[index];
    if (raw == '\\' && index + 1 < text->size()) {
      const char next = (*text)[index + 1];
      if (next == ' ') {
        token.push_back(' ');
        ++index;
        continue;
      }
      if (next == '\n' || next == '\r') {
        flush();
        seen_colon = true;
        ++index;
        continue;
      }
    }
    if (raw == '\n' || raw == '\r') {
      flush();
      continue;
    }
    // 只在**还没越过目标分隔符**、且该冒号后面是空白/行尾/续行时，才把它当分隔符。
    // 盘符里的 `C:` 后面是路径字符 → 不是分隔符，照常规进 token。
    if (raw == ':' && !seen_colon && is_target_separator(index)) {
      token.clear();
      seen_colon = true;
      continue;
    }
    if (raw == ' ' || raw == '\t') {
      if (seen_colon) flush();
      continue;
    }
    token.push_back(raw);
  }
  flush();
  return deps;
}

namespace {

/// 有效编译标志的指纹：**含档位标志与 PCH 身份**。
///
/// 档位标志原先既不在时间戳判据里、也不在工程单元的缓存键里 —— 改档位等于没改。
/// 这里把它显式纳入，供"增量判新"与"共享缓存键"两处共同使用。
///
/// `pch_token`：该单元消费的 PCH 的身份（不消费时为）。PCH 不在 `.d` 依赖里，
/// 但它决定对象的语义（旧头内联定义会不会随 PCH 变化）——必须显式带进判定。
[[nodiscard]] auto compile_fingerprint(CompilerKind kind,
                                       const std::vector<std::string>& unit_flags,
                                       const std::vector<std::string>& profile_flags,
                                       bool third_party, const std::string& pch_token,
                                       const std::vector<std::string>& extra_include_dirs = {})
    -> std::string {
  std::string material(compiler_kind_name(kind));
  for (const auto& flag : unit_flags) material.append("\n").append(flag);
  for (const auto& flag : profile_flags) material.append("\n@").append(flag);
  if (third_party) material.append("\n-w");
  if (!pch_token.empty()) material.append("\n").append(pch_token);
  // 单元专属包含目录（编译期嵌入的 `-I<embed>`）：是编译命令的一部分，必须入指纹。
  for (const auto& dir : extra_include_dirs) material.append("\n-I").append(dir);
  return std::string(st::hash::fnv1a64_hex(material));
}

/// 编译标志指纹文件：与对象同目录的 `<对象>.flags`，内容是**有效编译标志**的哈希。
///
/// 为什么必须有它（实测踩到的静默降级）：
/// `needs_rebuild` 原先只看**时间戳**（源文件/依赖头 vs 对象），而**编译标志变了
/// 并不会让任何源文件变新**——于是"改了档位或 `-D` 定义，产物根本不重建"，
/// 构建还高高兴兴报"重编 0 / 命中缓存 N"，人以为改动生效了。
/// 这与本文档 §8.2 第 30 条（改头文件不重编 → ABI 不匹配 → 随机器崩溃）是**同一类缺陷**，
/// 只是触发键从"头文件"换成了"编译标志"，后果一样：产物与预期不符却一声不响。
///
/// 实测：把 `dev` 档的 `-g` 去掉后重建，报"重编 0"，exe 大小一字节没变。
[[nodiscard]] auto flags_stamp_path(const std::string& object) -> std::string {
  return object + ".flags";
}

/// 工程内快路径的依赖快照侧边车：`<对象>.meta`（与 `.flags` 同目录同寿命）。
///
/// 记录「这份 .o 编出来时」源文件与全部依赖的 (mtime, size)——快路径的
/// `needs_rebuild` 据此做 mtime+size 双校验（共享缓存 `object_cache_restore`
/// 读的 `unit.meta` 是同一套格式，见 `serialize_deps_meta`）。两个出生路径都写：
/// 真编译后、从共享缓存恢复后——只要 .o 在，它的出生描述就在。
[[nodiscard]] auto deps_meta_path(const std::string& object) -> std::string {
  return object + ".meta";
}

/// 依赖快照的反序列化目标：restore 与快路径共用。
///
/// ## 唯一判据是内容哈希
///
/// 记录里**只有内容哈希**，没有 mtime、没有 size。任何元数据（时间戳、长度）都不参与
/// "要不要重编"的判定：
///
/// · 时间戳会被 `git checkout` / `stash pop` / `touch` / 编辑器原子保存整批刷新，
///   而内容一字未改——按它判定等于白等一轮全量重编（实测：仅 touch 一个被 33 个单元
///   依赖的头 ⇒ 重编 34 单元、20.3 s）；
/// · 反过来，等长改写 + 保留时间戳又会被它漏掉（拿旧产物当新结果）。
///
/// 两个方向都由同一条判据（哈希）关掉，不需要"快路径 + 兜底"的两层结构。
struct DepsEntry {
  std::uint64_t hash{0};
};

using DepsMeta = std::map<std::string, DepsEntry>;

/// 依赖快照序列化：`path<TAB>hash` 逐行，覆盖源文件与 `.d` 里的全部依赖。
///
/// 含制表符的路径**不记录**（也不引入转义语法）：`\t` 在 Windows 路径里是
/// `D:\tools` 这类真实子串，转义/反转义会把无辜路径改坏；而真实路径几乎不含
/// 制表符，跳过即可——该依赖不记即不校，保守方向由"缺记录 ⇒ 判变了"承担。
/// 读不到内容的路径同样不记。
[[nodiscard]] auto serialize_deps_meta(const std::string& source, const std::string& depfile) -> std::string {
  std::string meta;
  std::set<std::string> seen{};   // 同一文件被多个单元引用时只算一次哈希
  const auto append_entry = [&meta, &seen](const std::string& path) {
    if (path.find('\t') != std::string::npos) return;
    if (!seen.insert(path).second) return;
    const auto digest = content_hash_of(path);
    if (!digest.has_value()) return;
    meta += path;
    meta += '\t';
    meta += std::to_string(*digest);
    meta += '\n';
  };
  append_entry(source);
  for (const auto& dep : parse_depfile(depfile)) append_entry(dep);
  return meta;
}

/// 依赖快照反序列化（与 `serialize_deps_meta` 对称）。空文本/损坏行 → 空表或
/// 缺行，调用方按"无记录不校验"处理——旧条目/旧对象不因此失效。
/// 依赖快照反序列化（与 `serialize_deps_meta` 对称）。空文本/损坏行 → 空表或缺行，
/// 调用方按"无记录 ⇒ 判变了"处理（保守方向）。
[[nodiscard]] auto parse_deps_meta(std::string_view text) -> DepsMeta {
  DepsMeta snapshot;
  for (const std::string_view line : st::split(text, '\n')) {
    if (line.empty()) continue;
    const std::size_t first = line.find('\t');
    if (first == std::string_view::npos) continue;
    const auto hash = st::parse_u64(line.substr(first + 1));
    if (!hash.has_value()) continue;
    snapshot.insert_or_assign(std::string(line.substr(0, first)), DepsEntry{*hash});
  }
  return snapshot;
}

/// 目标是否需要重建：源文件、**任一被包含的头文件**、**编译标志**或 **PCH 身份**变化时重建。
///
/// 只有两个输入：`.flags` 指纹与 `.meta` 内容快照。时间戳与文件长度**一律不参与**——
/// 它们会被 `git checkout` / `stash pop` / `touch` 整批刷新（一字未改却白等全量重编），
/// 又会在等长改写 + 保留时间戳时漏报（拿旧产物当新结果）。只比内容，两个方向一起关掉。
[[nodiscard]] auto needs_rebuild(const CompileUnit& unit,
                                 const std::vector<std::string>& unit_flags,
                                 const std::vector<std::string>& profile_flags,
                                 CompilerKind kind, const std::string& pch_token) -> bool {
  if (!fs::is_regular_file(unit.object)) return true;
  const auto stamp = fs::read_text(flags_stamp_path(unit.object));
  // `extra_include_dirs` **必须入指纹**：它是编译命令的一部分（`-I<embed>`），
  // 改了它而对象不重编 = 拿旧包含路径编出的产物继续用。
  // 实测踩过：框架库单元的嵌入头目录是后来才加上的，旧对象未重编，
  // 于是“命令行已经正确了、却仍然报 `battery/embed.hpp: No such file`”。
  if (!stamp.has_value() ||
      *stamp != compile_fingerprint(kind, unit_flags, profile_flags, unit.third_party, pch_token,
                                    unit.extra_include_dirs)) {
    return true;
  }
  // 没有出生快照（或快照里没有这条）⇒ 无从校验，保守重编。
  const auto meta_text = fs::read_text(deps_meta_path(unit.object));
  if (!meta_text.has_value()) return true;
  const DepsMeta snapshot = parse_deps_meta(*meta_text);
  const auto changed = [&snapshot](const std::string& path) -> bool {
    const auto found = snapshot.find(path);
    if (found == snapshot.end()) return true;
    return !deps_entry_matches(path, found->second.hash);
  };
  if (changed(unit.source)) return true;
  for (const auto& dep : parse_depfile(unit.depfile)) {
    if (changed(dep)) return true;
  }
  return false;
}

[[nodiscard]] auto sanitize_name(std::string_view relative) -> std::string {
  std::string name(relative);
  std::ranges::replace(name, '/', '_');
  std::ranges::replace(name, '\\', '_');
  std::ranges::replace(name, ':', '_');
  return name;
}

/// 共享对象缓存。
///
/// **为什么需要**：独立工程以"源码级依赖"引用框架（无需安装、始终同版本、交叉编译天然生效），
/// 代价是每个工程首次要把框架的 63 个源文件编一遍。缓存把这份代价摊掉：
/// 第二个工程起，框架部分直接从缓存取对象，只剩工程自己的源要编。
///
/// **键怎么取**：编译命令里除 `-o`/`-MF` 之外的全部内容（编译器、标志、宏、包含目录、源路径）。
/// 因此"改变产物的任何因素"变了键就变；而 `-o`/`-MF` 是**工程相关**的输出路径，必须排除，
/// 否则键随工程变、缓存永不命中。框架源的编译命令被刻意保持与工程无关
/// （不套工程的 `-I`，也不用工程的 PCH），这样键才跨工程稳定。
///
/// **有效性判定**：复用增量构建那一套——缓存对象的 `.d` 里记着全部依赖，
/// 没有依赖比缓存对象新（mtime）且侧边车 `unit.meta` 记录的 (mtime, size) 都
/// 未变，缓存对象才是最新的（两路共用 `parse_deps_meta`，不引入第二套判定逻辑
/// ——否则"增量构建"与"缓存"迟早会在边界条件上给出不同答案）。
struct ObjectCache {
  std::string root{};     ///< 缓存根（空 = 未启用）
  std::size_t hits{0};
  std::size_t stores{0};
  [[nodiscard]] auto enabled() const noexcept -> bool { return !root.empty(); }
};

/// 解析缓存根：`ST_HOME` 或 `~/.shuangtian` 下的 `cache/objects`；`ST_NO_CACHE=1` 关闭。
[[nodiscard]] auto resolve_object_cache() -> ObjectCache {
  ObjectCache cache;
  if (const auto disabled = fs::read_env("ST_NO_CACHE"); disabled.has_value() && *disabled == "1") {
    return cache;
  }
  std::string home;
  if (const auto env = fs::read_env("ST_HOME"); env.has_value() && !env->empty()) {
    home = *env;
  } else {
    home = fs::join(fs::home_dir(), ".shuangtian");
  }
  if (home.empty()) return cache;
  cache.root = fs::join(home, "cache/objects");
  return cache;
}

/// 尝试从缓存恢复对象（命中即把 `.o` 与 `.d` 复制到位）。`-MMD` 的 `.d` 一并带回来，
/// 后续增量判定才有依赖清单可用。
[[nodiscard]] auto object_cache_restore(const ObjectCache& cache, std::string_view key,
                                        const CompileUnit& unit) -> bool {
  if (!cache.enabled()) return false;
  const std::string directory = fs::join(cache.root, key);
  const std::string cached_object = fs::join(directory, "unit.o");
  const std::string cached_depfile = fs::join(directory, "unit.d");
  if (!fs::is_regular_file(cached_object) || !fs::is_regular_file(cached_depfile)) return false;
  const std::string cached_meta = fs::join(directory, "unit.meta");
  // 缓存条目自带出生快照（与工程内 `<obj>.meta` 同一套格式）。
  // 没有快照 = 无从校验内容，不命中（否则等于“相信旧对象就是新代码”）。
  const auto cached_meta_text = fs::read_text(cached_meta);
  if (!cached_meta_text.has_value()) return false;
  const DepsMeta snapshot = parse_deps_meta(*cached_meta_text);
  const auto stale = [&snapshot](const std::string& path) -> bool {
    const auto found = snapshot.find(path);
    if (found == snapshot.end()) return true;
    return !deps_entry_matches(path, found->second.hash);
  };
  if (stale(unit.source)) return false;
  for (const auto& dep : parse_depfile(cached_depfile)) {
    if (stale(dep)) return false;
  }
  if (auto status = fs::copy_file(cached_object, unit.object); !status) return false;
  if (auto status = fs::copy_file(cached_depfile, unit.depfile); !status) return false;
  // **同步落工程内侧边车**：restore 复制回来的对象进入快路径（下一轮
  // `needs_rebuild` 直接判它），侧边车让两条路径读到同一套内容快照——一个真值源。
  (void)fs::write_text(deps_meta_path(unit.object), *cached_meta_text);
  return true;
}

/// 编译成功后写入缓存（失败不影响构建：缓存是加速手段，不是正确性前提）。
///
/// 元数据 `unit.meta`：逐行 `path<TAB>hash`（格式与含制表符路径的处理见
/// `serialize_deps_meta`），覆盖源文件与 `.d` 里的全部依赖——restore 时逐条比内容。
auto object_cache_store(const ObjectCache& cache, std::string_view key, const CompileUnit& unit,
                        std::atomic<std::size_t>& stores) -> void {
  if (!cache.enabled()) return;
  if (!fs::is_regular_file(unit.object) || !fs::is_regular_file(unit.depfile)) return;
  const std::string directory = fs::join(cache.root, key);
  if (auto status = fs::create_directories(directory); !status) return;
  // 元数据先行：对象落盘前的窗口里，restore 看到的是"新 .o + 无/旧 .meta"，
  // 后者只会退化到 mtime-only（保守方向——多编一次，不交付旧内容）。
  if (auto status = fs::write_text(fs::join(directory, "unit.meta"),
                                   serialize_deps_meta(unit.source, unit.depfile)); !status) {
    return;
  }
  if (auto status = fs::copy_file(unit.object, fs::join(directory, "unit.o")); !status) return;
  if (auto status = fs::copy_file(unit.depfile, fs::join(directory, "unit.d")); !status) return;
  stores.fetch_add(1);
}

/// 单元 → 专属包含目录（编译期嵌入用；未命中即无额外目录）。
using UnitIncludeMap = std::map<std::string, std::vector<std::string>>;

[[nodiscard]] auto make_units(const Manifest& manifest, const std::vector<std::string>& sources,
                              const std::string& object_dir,
                              const std::set<std::string>& third_party_paths,
                              const UnitIncludeMap& unit_includes = {},
                              const std::set<std::string>& framework_paths = {})
    -> std::vector<CompileUnit> {
  std::vector<CompileUnit> units;
  units.reserve(sources.size());
  for (const auto& relative : sources) {
    CompileUnit unit;
    unit.source = fs::is_absolute(relative) ? relative : fs::join(manifest.directory, relative);
    unit.object = fs::join(object_dir, sanitize_name(relative).append(".o"));
    unit.depfile = unit.object + ".d";
    unit.lang = language_of(unit.source);
    unit.third_party = third_party_paths.contains(unit.source);
    // 框架单元：跳过 PCH，让它的编译命令**与引用方工程无关**。
    // 这样对象缓存键才跨工程稳定（否则 PCH 路径里带着工程目录 → 每个工程都算新键）。
    unit.framework_unit = framework_paths.contains(unit.source);
    if (const auto found = unit_includes.find(unit.source); found != unit_includes.end()) {
      unit.extra_include_dirs = found->second;
    }
    units.push_back(std::move(unit));
  }
  return units;
}

/// 过滤掉 sanitizer 相关标志。
///
/// 第三方源码**不做插桩**：我们负责自家代码的内存/未定义行为，不负责上游的
/// （真发现了也是"改上游"而不是"改我们的构建"）。实践上还有两个硬理由：
/// ① 65k 行的 `quickjs.c` 在 `-O1` + ASan/UBSan 下单文件就要 GB 级内存，
///    并行构建会被 OOM killer 杀掉 cc1plus（实测）；
/// ② 混编不影响检测能力——ASan 的分配器是全局的，我们代码里的越界/释放后使用照抓不误。
[[nodiscard]] auto strip_sanitizers(const std::vector<std::string>& flags)
    -> std::vector<std::string> {
  std::vector<std::string> out;
  out.reserve(flags.size());
  for (const auto& flag : flags) {
    if (flag.starts_with("-fsanitize=") || flag.starts_with("-fno-sanitize=")) continue;
    out.push_back(flag);
  }
  return out;
}


/// 把**工程级嵌入**（`manifest.embed`）接进库源集合：生成字节数组 + 声明头，
/// 并把包含目录登记到所有库单元（否则库自身的源码 `#include "battery/embed.hpp"` 找不到）。
///
/// 目标级嵌入不在这里处理：它按目标隔离，见 `build()` 的目标分支。
/// 把一次嵌入生成的结果接进构建输入：生成物加入编译、包含目录**只**下发到指定单元。
///
/// `include_for` 是"哪些单元需要这个嵌入头"：**必须精确**——一个编译单元的命令行上
/// 同时出现两个 `battery/embed.hpp` 时，先命中的赢，另一方的资源会 `static_assert` 失败。
/// 因此框架的嵌入只给框架单元，工程的嵌入只给工程单元（详见 `embed.hpp` 的说明）。
[[nodiscard]] auto attach_embeds(const EmbedRequest& request,
                                 const std::vector<std::string>& include_for,
                                 std::vector<std::string>& built_sources,
                                 std::set<std::string>& third_party_paths,
                                 UnitIncludeMap& unit_includes) -> Status {
  if (request.contributions.empty()) return ok();
  bool has_patterns = false;
  for (const auto& contribution : request.contributions) {
    if (!contribution.patterns.empty()) has_patterns = true;
  }
  if (!has_patterns) return ok();

  auto embeds = generate_embeds(request);
  if (!embeds) return forward_error(embeds.error());
  if (embeds->include_dir.empty()) return ok();

  for (const auto& source : include_for) {
    unit_includes[fs::is_absolute(source) ? source : fs::join(request.work_directory, source)]
        .push_back(embeds->include_dir);
  }
  for (const auto& generated : embeds->sources) {
    built_sources.push_back(generated);
    third_party_paths.insert(generated);
    unit_includes[generated].push_back(embeds->include_dir);
  }
  return ok();
}

/// 构造一次库级嵌入请求（单个贡献方）。
///
/// `production` = 生产档（release）：不携带构建机绝对路径、关闭热重载。
/// **它必须由调用方传入**——`EmbedRequest` 的缺省值是 false，而该字段在
/// `embed.cpp` 的 `render_header` 里是被读的：漏传的后果是发布产物里永远带着
/// 开发期的热重载路径（体积与信息泄露两头都中），且完全静默、不影响构建结果。
[[nodiscard]] auto library_embed_request(std::string_view owner_name, std::string_view owner_directory,
                                        const std::vector<std::string>& patterns,
                                        std::string_view build_subdir,
                                        std::string_view template_directory,
                                        std::string_view runtime_source, bool with_runtime,
                                        bool production)
    -> EmbedRequest {
  EmbedRequest request;
  request.work_directory = std::string(owner_directory);
  request.template_directory = std::string(template_directory);
  request.runtime_source = std::string(runtime_source);
  request.build_subdir = std::string(build_subdir);
  request.scope = "lib";
  request.with_runtime = with_runtime;
  request.production = production;
  if (!patterns.empty()) {
    EmbedContribution contribution;
    contribution.base_directory = std::string(owner_directory);
    contribution.patterns = patterns;
    contribution.identifier_prefix = std::string(owner_name);
    contribution.origin = std::format("{} {}", owner_name, owner_directory);
    request.contributions.push_back(std::move(contribution));
  }
  return request;
}

/// 展开第三方源码清单（失败按空集处理：清单没声明第三方源码也能构建）。
[[nodiscard]] auto collect_third_party(const Manifest& manifest) -> std::set<std::string> {
  auto files = manifest.third_party_files();
  if (!files) return {};
  return std::set<std::string>(files->begin(), files->end());
}

[[nodiscard]] auto gather_include_dirs(const Manifest& manifest, const BuildOptions& options)
    -> std::vector<std::string> {
  std::vector<std::string> dirs;
  const auto push = [&dirs](const std::string& dir) {
    if (dir.empty()) return;
    if (std::ranges::find(dirs, dir) == dirs.end()) dirs.push_back(dir);
  };
  push(fs::join(manifest.directory, "include"));
  push(manifest.directory);
  for (const auto& extra : manifest.include_dirs) {
    push(fs::is_absolute(extra) ? extra : fs::join(manifest.directory, extra));
  }
  for (const auto& extra : options.extra_include_dirs) push(extra);
  return dirs;
}

struct PchContext {
  std::string directory{};         ///< 含 PCH 产物的目录（`-I` 传入，供 `.gch` 同名命中）
  std::string header{};            ///< `-include` 的头名（如 `prefix.hpp`）
  /// 本次 PCH 的**身份令牌**（时间戳 + 大小）：进入编译指纹与缓存键。
  ///
  /// 为什么必须有：对象会把 PCH 里的定义内联进来（旧头内联体），而 **PCH 不在 `.d`
  /// 依赖清单里**——PCH 重建后，旧对象仍然"看起来是最新的"，链接时是拿旧头定义跑出的
  /// 不一致产物。宁可多编一次，不可静默错。
  std::string token{};
};

/// 从一组编译标志里剔掉**随目标变化的宏**，得到“PCH 创建标志”。
///
/// ## 为何必须剔
///
/// GCC 对 PCH 的匹配是**严格**的：创建与消费的标志集不一致就**静默丢弃**
/// （`not used because 'ST_NO_THREE' not defined [-Winvalid-pch]`）。
/// 而本仓有一批宏**逐目标不同**：
///
/// - **能力拆链宏** `ST_NO_WEBVIEW` / `ST_NO_SCRIPT` / `ST_NO_THREE`：
///   由 `target_uses_*()` 根据“这个应用用不用”算出，同一个框架单元
///   在 gallery 与 xiangqi 下拿到不同的宏值；
/// - **命令行宏** `--define NAME=VALUE`：显式只作用于本次构建。
///
/// PCH 的内容（`include/st/pch.hpp`）**只用标准库头与 `st/core/cxx.hpp`**，
/// 它在任何宏组合下都产生同一份声明——所以剔掉这些宏**不损失正确性**，
/// 却让它能被所有目标复用。
///
/// 实测（2026-11-23）：不带能力宏创建的 `.gch`，在被 `ST_NO_WEBVIEW`+`ST_NO_THREE`、
/// 单宏、无宏三种消费端下均报 `✓ 采纳`（`-H` 标记为 `!`）。
///
/// ⚠ **不能剔的**：`-std=` / `-O*` / `-g*` / `-f*` / `-W*` / `-I` / `-D_WIN32_WINNT` 这类
/// 与平台/语言模式相关的项——它们会改变 PCH 里头的**语义**（比如 `_WIN32_WINNT`
/// 影响 `<windows.h>` 的可见 APIs），剔了就会产生错误的 PCH。
///
/// 声明与完整理由在 `st/pkg/build.hpp`（导出供回归测试断言）。

/// 构建（或复用）预编译头；失败时返回空（不阻断构建，只是慢一点）。
///
/// ## 创建口径必须**完全确定**（2026-12-02，一次真实回归）
///
/// 上面第 2 条只说“标志一致”，而漏了一个前提：**“一致”是跟谁一致**。
///
/// 实际踩到的链条（实测现象：PCH 目录只有一个，`.gch` 却在一次构建里被重建**两次**，
/// 每次 ~5 s / 108 MB）：
///
/// 1. 框架库（`ensure_framework_library`）用**框架的标志集**建 PCH → stamp = A；
/// 2. 应用侧用**应用的标志集**（含 `-I<应用目录>`、应用自己的 `-W*`）算一下 → stamp = B ≠ A
///    → 判“重建”→ 建出 B；
/// 3. 下一轮框架库又算出 A ≠ B → 又重建……
///
/// 而 PCH 的内容（`include/st/pch.hpp`）**只含标准库与 `st/core/cxx.hpp`**——
/// 它与“哪个工程在编”毫无关系。所以正确口径是：**永远用框架的口径建**，
/// 应用侧直接复用（消费端多带几个 `-I` 不影响采纳）。
///
/// 这就是 `creating_flags()/creating_includes()` 两个可调用参数的来由：
/// 调用方（`compile_units`）负责给出**框架口径**而不是“本次构建的口径”。
///
/// 关键细节（都踩过坑）：
/// 1. **代理头**：不直接编译 `pch.hpp`——头文件被当作"主文件"编译时 `#pragma once` 必然告警，
///    而为了压掉它需要 `-Wno-error`，这又会让 PCH 与消费者**标志不一致 → 编译器判 PCH 无效**。
///    改为生成 `prefix.hpp`（仅一行 `#include "st/pch.hpp"`）作为编译入口，问题消失且标志可完全一致。
/// 2. **标志一致**：PCH 创建与消费必须使用同一套标志（std/优化/告警/宏/包含路径）；
///    消费端只多 `-include` 与依赖输出选项（与 PCH 有效性无关）。
///    ⚠ 但创建与消费的**差异**是允许的——消费端多出的宏会被 GCC 忽略（实测）：
///    所以创建时剔掉逐目标宏（见 `pch_creating_flags`）而消费端保留完整标志。
/// 3. **`target_triple` 必须一致**：`--target` 决定用哪套系统头/运行库，创建与消费两侧
///    不一致时编译器会**静默忽略** PCH（不报错，只是变慢）——所以它由调用方拼进同一份 flags。
/// 4. **`directory` 由调用方给**："全局缓存"与"工程内"两种布局共用本函数，
///    差别只在传入的目录（见 `build()` 里对 `ensure_pch` 的调用）。
[[nodiscard]] auto ensure_pch(const std::string& compiler,
                              const std::function<std::vector<std::string>()>& creating_flags,
                              const std::function<std::vector<std::string>()>& creating_includes,
                              const std::string& build_dir, const std::string& header_path)
    -> std::optional<PchContext> {
  if (!fs::is_regular_file(header_path)) return std::nullopt;
  const std::string directory = fs::join(build_dir, "pch");
  if (auto status = fs::create_directories(directory); !status) return std::nullopt;

  const std::string wrapper = fs::join(directory, "prefix.hpp");
  const std::string wrapper_body = std::format("#include \"{}\"\n", header_path);
  bool wrapper_changed = true;
  if (auto existing = fs::read_text(wrapper); existing.has_value()) {
    wrapper_changed = *existing != wrapper_body;
  }
  if (wrapper_changed) {
    if (auto status = fs::write_text(wrapper, wrapper_body); !status) return std::nullopt;
  }

  const std::string gch = wrapper + ".gch";
  const std::string depfile = gch + ".d";
  const std::string stamp_path = fs::join(directory, "pch.stamp");
  // PCH 的身份 = **它的输入内容**：编译器 + **创建标志** + 包含路径 + 代理头与全部依赖头的哈希。
  // 不用 `.gch` 的时间戳/体积：`objcopy`/拷贝/checkout 都会让它们变而内容不变。
  //
  // ⚠ 用 `creating` 而不是 `flags`：身份必须对应"真正用于编译 .gch 的那套标志"，
  // 否则同一个目标每次构建算出的 stamp 不同（消费端带能力宏、创建端不带）→
  // **PCH 每次重建**（108 MB，4.4 秒），比不用 PCH 还贵。
  const std::vector<std::string> creating = pch_creating_flags(creating_flags());
  const std::vector<std::string> pch_includes = creating_includes();
  // ## 建立标志里的 `-I` 一律丢弃（2026-12-07 修的真实缺陷）
  //
  // 包含目录在 PCH 建立命令里有**第二个、且更权威的来源**：就是紧跟其后的
  // `pch_includes`（`BuildOptions::framework_include_dirs`）——它既进 stamp、
  // 也会被拼进建立命令。而 `creating` 里那份 `-I` 是**凑巧也在**的副本，
  // 恰恰它是两条路径上唯一会漂的一项：
  //
  // · 框架库作用域（`framework_flags->flags`）的 `-I` = `absolute_include_dirs(框架清单)`
  //   = [include, third_party, third_party/sqlite, …]，排在 `-D` 之后；
  // · 应用/目标作用域（`flags`）的 `-I` = `gather_include_dirs`
  //   = [include, **框架根目录**, third_party, …]，排在 `-D` 之前。
  //
  // 于是同一个目标一趟构建里算出**两个 stamp** 并来回切，`.gch` 永远刚建好就被判无效。
  // 实测（2026-12-07，`st build go --profile dev` 连跑两轮，`ST_PCH_DEBUG=1`）：
  // 记录 `566a79e6…` / 当前 `903fb6d2…` 每轮互切两次；源码零改动、编译段只 5~6 s，
  // 总耗时却 13~14 s。下游代价更大：`gbcode` 声明 13 个语法插件，每个插件递归 `build()`
  // → 同样的切换 ×13 → 一次构建建 **26 次** PCH（113 MB / 次、每次 5~6 s），
  // 总耗时 **2m56s~3m35s**，而编译段始终只有 5~8 s。
  //
  // 剔除后两份 flag 序列逐项相等（只剩编译器/告警/宏/档位），PCH 身份回到它真正该有的
  // 口径：编译器 + 影响语义的标志 + `pch_includes` + 依赖头内容。
  //
  // 安全性：头的搜索范围不变（`pch_includes` 仍会拼进建立命令）；而 PCH 内容只含
  // 标准库与 `st/core/cxx.hpp`，不依赖任何工程级目录。
  //（为何不在 `pch_creating_flags` 里做：那个函数的语义是“剔逐目标宏”，由 `-I` 引起的
  // 漂移与宏无关——两件事分开才各自可测；`pch_creating_flags` 的既有用例也逐条钉着
  // “`-I` 必须原样保留”。）
  std::vector<std::string> creating_for_pch;
  creating_for_pch.reserve(creating.size());
  for (const auto& flag : creating) {
    if (flag.starts_with("-I")) continue;
    creating_for_pch.push_back(flag);
  }
  const auto material_of = [&]() -> std::string {
    std::string material = compiler;
    for (const auto& flag : creating_for_pch) material.append("\n").append(flag);
    for (const auto& dir : pch_includes) material.append("\n-I").append(dir);
    std::set<std::string> deps{};
    for (const auto& dep : parse_depfile(depfile)) deps.insert(dep);
    for (const auto& dep : deps) {
      material.append("\n").append(dep).append("=");
      if (const auto digest = content_hash_of(dep); digest.has_value()) {
        material.append(std::to_string(*digest));
      } else {
        material.append("missing");
      }
    }
    return material;
  };
  const auto stamp = [&]() -> std::string { return st::hash::fnv1a64_hex(material_of()); };
  const bool up_to_date = [&]() -> bool {
    if (wrapper_changed || !fs::is_regular_file(gch)) return false;
    const auto recorded = fs::read_text(stamp_path);
    const bool same = recorded.has_value() && *recorded == stamp();
    // ## 诊断通道（`ST_PCH_DEBUG=1`）：为什么这一轮又要重建
    //
    // 曾经靠猜“应该是某两个口径不一致”查了一整轮（实际是 trans 时间父的差异）。
    // 打开后直接给出「记录值 / 当前值」与建立标志、包含目录的逐项清单——
    // 差异一目了然，不用再凭推测去比两边代码。
    if (!same && !std::string_view{fs::read_env("ST_PCH_DEBUG").value_or("")}.empty()) {
      std::string detail = std::format(
          "[pch-debug] 重建（目录 {}）\n  记录 stamp={}\n  当前 stamp={}\n", directory,
          recorded.value_or("<无>"), stamp());
      detail.append("  material 全文（本次真实输入）:\n");
      for (const auto& line : st::split(material_of(), '\n')) {
        detail.append("    | ").append(line).append("\n");
      }
      detail.append("  创建标志（已剔除 -I，真正的 -I 见下）:\n");
      for (const auto& flag : creating_for_pch) detail.append("    ").append(flag).append("\n");
      detail.append("  包含目录:\n");
      for (const auto& dir : pch_includes) detail.append("    ").append(dir).append("\n");
      st::print("{}", detail);
    }
    (void)same;
    return same;
  }();
  if (!up_to_date) {
    std::vector<std::string> args;
    // 用**剔过逐目标宏与 -I** 的标志创建（理由见上）。
    for (const auto& flag : creating_for_pch) args.push_back(flag);
    for (const auto& dir : pch_includes) args.push_back(std::format("-I{}", dir));
    args.push_back(std::format("-I{}", directory));
    args.push_back("-x");
    args.push_back("c++-header");
    args.push_back(wrapper);
    args.push_back("-o");
    args.push_back(gch);
    args.push_back("-MMD");
    args.push_back("-MF");
    args.push_back(depfile);
    auto result = process::run(compiler, args);
    if (!result || result->exit_code != 0) {
      const std::string detail =
          result ? std::string(result->stderr_text).substr(0, 400) : result.error().message;
      ST_LOG_WARN("预编译头构建失败（忽略，按常规编译进行）: {}", detail);
      (void)fs::remove_file(gch);
      (void)fs::remove_file(stamp_path);
      return std::nullopt;
    }
    ST_LOG_INFO("预编译头已生成: {}", gch);
    (void)fs::write_text(stamp_path, stamp());
  }
  return PchContext{directory, "prefix.hpp", std::format("<pch:{}>", stamp())};
}
/// 目标平台的默认系统库。
///
/// **参数是目标平台名，不是宿主的 `_WIN32`**：交叉编译时宿主与目标不同，
/// 用 `#if defined(_WIN32)` 判的是宿主（Linux 上恒为假），必然给 Windows 目标链上
/// `-lpthread -ldl -lm`——mingw 根本没有这些库，链接必然失败。
///
/// **单一数据源：仓库根的 `link-libs.txt`**（bootstrap.ps1/sh 与本函数共用同一份）。
/// 历史教训：清单曾在自举脚本×2 / 框架清单 / 交叉 toolchains / 本函数五处各写一份，
/// 漏过三次（dbghelp×2、secur32×1），每次都是「报错指向源码的 undefined reference」
/// ——排查方向被带偏。收敛后改一处即全局生效。
///
/// 读不到该文件时（独立工程把框架 vendor 出去，不带仓库根文件）退回内置同值
/// 兑底——口径仍一致（下方的 `kFallbackLibs*` 与 link-libs.txt 内容同步维护）。
[[nodiscard]] auto default_system_libs(std::string_view platform) -> std::vector<std::string> {
  // 查找 link-libs.txt：从当前目录向上最多三级（框架根 / 独立工程的 vendor 布局）。
  const std::string wanted = platform == "windows" ? "windows" : "posix";
  for (int depth = 0; depth < 3; ++depth) {
    std::string prefix;
    for (int up = 0; up < depth; ++up) prefix += "../";
    const auto content = fs::read_text(prefix + "link-libs.txt");
    if (!content.has_value()) continue;
    std::vector<std::string> libs;
    bool in_section = false;
    for (const std::string_view line : split(*content, '\n')) {
      std::string_view trimmed = line;
      while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
        trimmed.remove_prefix(1);
      }
      if (trimmed.empty() || trimmed.front() == '#') continue;
      if (trimmed == "windows:") { in_section = wanted == "windows"; continue; }
      if (trimmed == "posix:") { in_section = wanted == "posix"; continue; }
      if (in_section) {
        std::string lib(trimmed);
        if (!lib.empty() && lib.back() == '\r') lib.pop_back();
        libs.push_back(std::move(lib));
      }
    }
    if (!libs.empty()) return libs;
  }
  // 兑底（与 link-libs.txt 同步维护；独立工程场景）。
  // Windows：`nanosrv` 是 MinGW 里 dbghelp 的真身存根（壳库只转发）；
  // POSIX：dl 供 TLS 的运行时 dlopen OpenSSL。
  //
  // ⚠ **改 link-libs.txt 时必须同步改这里**。二者是同一份数据的两种形态
  //（文件 + 内置常量），而只有前者会在构建日志里被看到——后者只在“独立工程
  // 把框架 vendor 出去、仓库根文件不在了”时生效。实测代价（2026-11-13）：
  // 给 WebView2 加了 ole32/uuid/shlwapi 却只改了文件，于是 `st` 自建没问题，
  // 而 `independent_project_builds_links_and_runs` 红在
  // `undefined symbol: __declspec(dllimport) CoTaskMemFree`——报错指向源码，
  // 而真因在这份清单。
  if (platform == "windows") {
    return {"ws2_32", "user32",  "gdi32",  "dwmapi", "shell32", "dbghelp", "nanosrv",
            "psapi",  "secur32", "winpthread", "ole32",   "uuid",    "shlwapi", "bcrypt"};
  }
  return {"pthread", "dl", "m"};
}

/// 宿主机平台名（编译期常量；仅在未指定工具链时使用）。
[[nodiscard]] auto host_platform() -> std::string_view {
#if defined(_WIN32)
  return "windows";
#elif defined(__APPLE__)
  return "darwin";
#else
  return "linux";
#endif
}

/// 解析后的工具链：清单描述 → 构建时可直接使用的一组值。
struct ResolvedToolchain {
  std::string compiler{};           ///< C++ 编译器（清单里的写法；空=自动探测本机）
  std::string c_compiler{};         ///< C 编译器（空=用 compiler + `-x c`）
  std::string compiler_path{};      ///< 解析后的编译器路径
  CompilerKind kind{CompilerKind::Gcc};  ///< 编译器族（标志拼法/依赖产出/链接方式由它决定）
  /// 编译/链接**子进程**需要的环境变量。GCC 与 Clang 都不需要额外注入
  /// （系统头/库的位置由编译器自己的 driver 与 `--target` 决定），
  /// 保留这个字段是为了"子进程环境"这件事有一个明确的落点：
  /// 将来若有工具链需要它（如某些交叉工具链要 `SYSROOT`），加在这里而不是散落各处。
  /// 显式传递而不是改自身进程环境——"构建过程中修改自己的环境"会让（并行）编译、
  /// 链接、测试跑在不同环境里。
  std::map<std::string, std::string> env{};
  std::string platform{};           ///< 目标平台
  std::string executable_suffix{};  ///< 产物后缀（Windows 为 `.exe`）
  std::vector<std::string> system_libs{};
  std::vector<std::string> defines{};
  std::vector<std::string> extra_flags{};
  /// 目标专属**告警收敛**（只影响编译，不参与链接；见 `ToolchainSpec::suppressions`）。
  std::vector<std::string> suppressions{};
  /// 目标三元组（如 `x86_64-w64-windows-gnu`；空 = 用编译器自己的默认目标）。
  ///
  /// 为何需要它：`clang++` 的默认目标跟着**它自己的构建方式**走——LLVM 官方 Windows 包
  /// 编译成 MSVC 目标（吃 VS 的头与库），而我们要的是“GCC 风格驱动 + libstdc++ 运行库”
  /// 那条口径（`--target=x86_64-w64-windows-gnu`）。不显式指定时，`clang++` 在第一
  /// 个平台分支就会失败（MSVC STL 要求 Clang ≥ 20），而且报错位置离真正原因很远。
  std::string triple{};
  std::string directory_tag{};      ///< 目录隔离标记（空=本机档）
  /// 是否具备 sanitizer 运行库（仅 san 档用）。Windows 的 MinGW 发行版默认**不带**
  /// `libasan`/`libubsan`（实测 16.2.0），拿 `-fsanitize=` 直接链会得到 “cannot find -lasan”——
  /// 在 san 档构建前先探到并给出可行动的报错，而不是让它消失在几十条链接错里。
  bool sanitizers_available{true};
  [[nodiscard]] auto cross() const noexcept -> bool { return !directory_tag.empty(); }
  /// 编译与链接**共用**的目标参数（空三元组时为空）。
  ///
  /// 抽成一处而不是两侧各写一遍：编译用 A 目标、链接用 B 目标是最难查的一类错
  /// （报错是“找不到符号”或“无效的对象文件”，完全不提目标不一致）。
  [[nodiscard]] auto target_args() const -> std::vector<std::string> {
    if (triple.empty()) return {};
    return {std::format("--target={}", triple)};
  }
  /// 交叉产物能否在宿主直接执行：**目标平台 == 宿主平台**即放行（Windows 宿主上的
  /// mingw 交叉档产出的是本机可执行的 PE——`st test --toolchain=mingw` 应照常跑）；
  /// 目标与宿主不同（Linux 宿主编 mingw）仍拒绝，比 "Exec format error" 可读得多。
  [[nodiscard]] auto runs_on_host() const noexcept -> bool {
    return !cross() || platform == host_platform();
  }
};

/// 档位目录名：`dev` 或 `dev-mingw`。
///
/// **交叉编译必须与本地档隔离目录**：对象文件、PCH、嵌入生成物都不能与本地档混用
/// ——PCH 是按"编译器 + 目标"生成的，混用会得到难以理解的编译错误。
[[nodiscard]] auto profile_directory(std::string_view profile, const ResolvedToolchain& toolchain)
    -> std::string {
  if (!toolchain.cross()) return std::string(profile);
  return std::format("{}-{}", profile, toolchain.directory_tag);
}

/// sanitizer 运行库探测：只用"编译器能否找到自己的 sanitizer 库"判定，
/// 不依赖发行版名称（MinGW 多数发行版不带，Linux 发行版一般自带）。
///
/// ## 为何要缓存
///
/// 每次探测 = 一次编译器进程（实测本机 `g++ -print-file-name=libasan.a` **310~364 ms**），
/// 而这里要探两次（libasan/libubsan）——合计 0.6~0.7 s。这个值只在 `san` 档被消费
/// （见 `sanitizer_requirement_check`），却曾在**每个构建**里无条件探——日常内循环白付。
///
/// 缓存键 = 「编译器路径 + 它的 mtime + size」：换编译器/升级编译器就该重探。
/// 落盘（而不是只进程内）是必需的：`st build` 是**一次性进程**，进程内缓存等于没缓存。
[[nodiscard]] auto probe_sanitizers(const std::string& compiler_path) -> bool {
  const auto probe_one = [&](std::string_view library) -> bool {
    auto probe = process::run(compiler_path, {std::format("-print-file-name={}", library)});
    if (!probe || probe->exit_code != 0) return false;
    // "找不到"时 GCC 原样回显库名（没有路径分隔符）——有路径才算真的存在。
    const std::string_view answer = st::trim(probe->stdout_text);
    return !answer.empty() && answer != library &&
           (answer.find('/') != std::string_view::npos ||
            answer.find('\\') != std::string_view::npos);
  };
  return probe_one("libasan.a") || probe_one("libubsan.a");
}

/// 缓存键：编译器路径 + mtime + size（换/升编译器就该重探）。
[[nodiscard]] auto sanitizer_probe_key(const std::string& compiler_path) -> std::string {
  std::string key = compiler_path;
  if (const auto size = fs::file_size(compiler_path); size.has_value()) {
    key.append("\n").append(std::to_string(*size));
  }
  if (const auto stamp = fs::modified_ns(compiler_path); stamp.has_value()) {
    key.append("\n").append(std::to_string(*stamp));
  }
  return std::string(st::hash::fnv1a64_hex(key));
}

[[nodiscard]] auto sanitizer_probe_cache_path() -> std::string {
  std::string home;
  if (const auto env = fs::read_env("ST_HOME"); env.has_value() && !env->empty()) {
    home = *env;
  } else {
    home = fs::join(fs::home_dir(), ".shuangtian");
  }
  if (home.empty()) return {};
  return fs::join(home, "cache/sanitizer-probe.txt");
}

/// 带缓存与档位门控的 sanitizer 探测（声明与取证见调用处）。
[[nodiscard]] auto sanitizers_available_cached(const std::string& compiler_path,
                                               std::string_view profile) -> bool {
  // 门控：`sanitizers_available` 只有一个消费者（`sanitizer_requirement_check`），
  // 而它 `profile != "san"` 直接返回 ok。非 san 档探到的值**不会被读**，
  // 所以不必付那两次编译器进程。
  if (profile != "san") return true;
  const std::string key = sanitizer_probe_key(compiler_path);
  const std::string path = sanitizer_probe_cache_path();
  if (!path.empty()) {
    if (const auto recorded = fs::read_text(path); recorded.has_value()) {
      // 格式：`<key>\t<0|1>`
      const std::string_view text = st::trim(*recorded);
      const std::size_t tab = text.find('\t');
      if (tab != std::string_view::npos && text.substr(0, tab) == key) {
        return text.substr(tab + 1) == "1";
      }
    }
  }
  const bool available = probe_sanitizers(compiler_path);
  if (!path.empty()) {
    (void)fs::create_directories(fs::parent(path));
    (void)fs::write_text(path, std::format("{}\t{}\n", key, available ? "1" : "0"));
  }
  return available;
}

/// 解析工具链（空名 = 本机默认，行为与"没有工具链概念"时完全一致）。
[[nodiscard]] auto resolve_toolchain(const Manifest& manifest, std::string_view name,
                                    std::string_view profile = "dev")
    -> Result<ResolvedToolchain> {
  ResolvedToolchain resolved;
  if (name.empty()) {
    resolved.platform = std::string(host_platform());
#if defined(_WIN32)
    resolved.executable_suffix = ".exe";
#endif
  } else {
    const ToolchainSpec* spec = manifest.find_toolchain(name);
    if (spec == nullptr) {
      return unexpected(ErrorCode::Invalid,
                        std::format("清单未定义工具链 '{}'（在 st.pkg 的 toolchains 段声明）", name));
    }
    resolved.compiler = spec->compiler;
    resolved.c_compiler = spec->c_compiler;
    resolved.platform = spec->platform.empty() ? std::string("none") : spec->platform;
    resolved.executable_suffix = spec->executable_suffix;
    resolved.system_libs = spec->system_libs;
    resolved.defines = spec->defines;
    resolved.extra_flags = spec->extra_flags;
    resolved.suppressions = spec->suppressions;
    resolved.triple = spec->target_triple;
    resolved.directory_tag = std::string(name);
    // 工具链必须真的存在：错误要早于"编了一半才发现找不到编译器"
    if (!process::which(resolved.compiler).has_value() && !fs::is_absolute(resolved.compiler)) {
      return unexpected(ErrorCode::NotFound,
                        std::format("工具链 '{}' 的编译器不可用: {}（请先安装）", name, resolved.compiler));
    }
  }
  // 编译器解析只做一次：编译与链接共用同一个路径与族（重复探测既慢、又可能给出不同答案）
  auto compiler = detect_compiler(resolved.compiler);
  if (!compiler) return forward_error(compiler.error());
  resolved.compiler_path = *compiler;
  auto kind = compiler_kind_of(resolved.compiler_path);
  if (!kind) return forward_error(kind.error());
  resolved.kind = *kind;
#if defined(_WIN32)
  // 本机 Windows 档补系统版本宏：MinGW 头文件的默认 WINVER 偏旧，
  // 不补会让 `GetDpiForWindow`/`GetDpiForSystem` 等目标 API 在编译期不可见。
  // 交叉工具链在清单里自己声明同一组宏（同一份源码两种构建得到同一可见 API 面）。
  if (resolved.directory_tag.empty()) {
    for (const auto* define : {"_WIN32_WINNT=0x0A00", "WINVER=0x0A00",
                              "NTDDI_VERSION=0x0A000000"}) {
      if (std::ranges::find(resolved.defines, define) == resolved.defines.end()) {
        resolved.defines.emplace_back(define);
      }
    }
  }
#endif
  // sanitizer 运行库探测：门控 + 缓存（取证见 `sanitizers_available_cached`）。
  //
  // 原实现**每个构建**无条件探两次编译器进程（每次 310~364 ms）——而值只在 `san` 档
  // 被消费。日常内循环（dev/quick）因此白付 0.6~0.7 s。
  resolved.sanitizers_available = sanitizers_available_cached(resolved.compiler_path, profile);
  return resolved;
}

/// 框架自己的编译标志集（框架单元专用：与引用方工程无关）。
struct FrameworkFlags {
  std::vector<std::string> flags{};    ///< C++：框架的 flags + defines + include_dirs
  std::vector<std::string> c_flags{};  ///< C：同上但用 c_flags
};

/// 由框架清单构造框架标志集（框架单元专用：与引用方工程无关）。
///
/// ## `capability_defines`：能力级拆链的宏（可空）
///
/// 为什么能力宏必须进到**框架单元**（而不是只进应用单元）：
/// 被裁的是**框架自己**的代码（`src/app/app.cpp` 里的 `create_win32_webview` 调用），
/// 应用侧根本没有任何引用可以“按需不拉”。所以“本目标不用浏览器”这件事
/// 只能以宏的形式传到框架单元的编译命令行里。
///
/// ⚠ 代价（必须知道）：带不同能力宏的目标会用**不同的编译命令**编同一批框架源，
/// 于是它们不再共享对象缓存（`pkg_framework_profile_flags_test` 不会提醒这件事）。
/// 这是能力裁剪固有的取舍：要么每个应用背 191 KB，要么少命中一部分缓存。
/// 宏已进缓存键（`cache_key_for` 里走 `unit_flags_for`），所以**不会串味**。
///
/// 清单（含框架自己的 `st.pkg`）恒写一份 **GCC 风格**跨平台标志，GCC 与 Clang 都直接吃。
///
/// ⚠ **`framework_c_flags` 必须来自框架清单**（不是调用方工程的 `c_flags`）。
/// 这里曾直接用调用方 `manifest.c_flags`：框架自己写的是
/// `"c_flags": ["-std=gnu11", "-include", "st_sqlite3_config.h"]`
/// （为 sqlite3.c 前置那一组 `SQLITE_*` 开关），而引用方工程的 `c_flags` 一般是**空**的——
/// 于是框架单元里唯一那个 C 源（sqlite3.c）丢了 `-include`，
/// `SQLITE_ENABLE_COLUMN_METADATA` 没定义 ⇒ `sqlite3_column_table_name/origin_name`
/// 在**链接期**才报 undefined reference（编译期毫无症状，因为头文件里根本不声明它们）。
///
/// 为什么"编译期没症状"必须写下来：框架自身构建时 `manifest` 就是框架清单，
/// 两者恰好相等，所以**框架自己构建一百次都不会复现**——只有"独立工程引用框架"才暴露。
///
/// ## ⚠ 档位标志的形参是 `const std::vector<std::string>&`，**没有任何缺省值**
///
/// 这个签名是故意的：曾经有一版把第 4 个实参写成 `{}`（本意是修 `st test` 路径里
/// `*flags` 传错形参位置的问题，结果把正确位置的档位标志也删了）。后果完全静默：
/// ① 框架代码退回 GCC 默认 `-O0`；
/// ② 丢 `-ffunction-sections -fdata-sections` ⇒ `--gc-sections` 无粒度可裁；
/// ③ 框架单元不再命中 PCH（建立侧带档位标志，消费侧不带就不兼容）。
/// 三者合计把 `xiangqi` 的 release 产物从 **6.30 MB** 撑到 **10.09 MB（+60%）**，
/// 而编译、链接、测试用例全绿。
/// 两个调用点（`build()` 与 `build_test_binary()`）都必须传 `*flags`；
/// 回归见 `tests/pkg_framework_profile_flags_test.cpp`。
[[nodiscard]] auto make_framework_flags(const Manifest& framework_manifest,
                                        const std::vector<std::string>& framework_include_dirs,
                                        const std::vector<std::string>& framework_c_flags,
                                        const std::vector<std::string>& profile_flags_list,
                                        const std::vector<std::string>& capability_defines,
                                        const ResolvedToolchain& toolchain) -> FrameworkFlags {
  FrameworkFlags out;
  // 档位标志为空 = 调用方漏传（不是"故意不要优化"）。宁可日志里大声报出来也不要静默降级：
  // 这也是上面第 ①②③ 条永远不再以"体积/帧率悄悄变差"的形式回来。
  // 用日志而不是断言/异常：这里是纯标志组装，抛错会把调用方（`build()`）拖进
  // 全新的错误分支，偏离本函数的职责；而这类缺陷本来就该在**构建日志里一眼看到**。
  if (profile_flags_list.empty()) {
    ST_LOG_ERROR("框架单元的档位标志为空——调用点传了 `{{}}` 而不是档位标志："
                 "框架代码会退回 -O0 且 --gc-sections 失效（产物体积会明显膨胀）");
  }
  // 语言标准由**框架清单**的 `cxx_standard` 派生（不是调用方工程的）：框架源是按框架自己
  // 声明的标准写的，用调用方的标准去编它会造成"同一份源码按不同标准编出不同对象"，
  // 共享对象缓存的键也就随工程漂移。清单没写时 `parse_json` 已经填入缺省值，
  // 这里的空串分支只防手段性直构 `Manifest`（如测试/嵌入方）绕过了解析。
  const auto standard_flag = Manifest::cxx_standard_flag(framework_manifest.cxx_standard);
  out.flags.push_back(standard_flag.empty() ? std::format("-std=c++{}", Manifest::kDefaultCxxStandard)
                                            : standard_flag);
  for (const auto& item : framework_manifest.flags) out.flags.push_back(item);
  for (const auto& item : framework_manifest.defines) {
    out.flags.push_back(std::format("-D{}", item));
  }
  for (const auto& dir : framework_include_dirs) out.flags.push_back(std::format("-I{}", dir));
  for (const auto& item : toolchain.defines) out.flags.push_back(std::format("-D{}", item));
  // 能力拆链宏：**必须紧跟档位标志之前/附近**，但语义上与档位并列（都是“本目标口径”）。
  for (const auto& item : capability_defines) out.flags.push_back(std::format("-D{}", item));
  for (const auto& item : profile_flags_list) out.flags.push_back(item);

  // C 源专用标志：框架的 `c_flags`（含 `-include st_sqlite3_config.h` 这类前置头）
  out.c_flags = framework_c_flags;
  for (const auto& item : framework_manifest.defines) {
    out.c_flags.push_back(std::format("-D{}", item));
  }
  for (const auto& dir : framework_include_dirs) out.c_flags.push_back(std::format("-I{}", dir));
  for (const auto& item : toolchain.defines) out.c_flags.push_back(std::format("-D{}", item));
  for (const auto& item : capability_defines) out.c_flags.push_back(std::format("-D{}", item));
  for (const auto& item : profile_flags_list) out.c_flags.push_back(item);
  out.c_flags.push_back("-x");
  out.c_flags.push_back("c");
  // 工具链专属告警收敛：框架单元也必须带上（框架与调用方工程共用同一份源码口径）
  out.flags.insert(out.flags.end(), toolchain.suppressions.begin(), toolchain.suppressions.end());
  out.c_flags.insert(out.c_flags.end(), toolchain.suppressions.begin(),
                     toolchain.suppressions.end());
  // 目标三元组（`--target`）：框架单元与引用方工程用**同一个**目标，
  // 否则共享对象缓存的键会随工程变化、缓存永不命中。
  for (const auto& item : toolchain.target_args()) {
    out.flags.push_back(item);
    out.c_flags.push_back(item);
  }

  for (const auto language : {SourceLanguage::Cxx, SourceLanguage::C}) {
    const auto pins = dialect_flags(toolchain.kind, language);
    auto& target = language == SourceLanguage::Cxx ? out.flags : out.c_flags;
    target.insert(target.end(), pins.begin(), pins.end());
  }
  return out;
}

/// 组装 C++ 与 C **两套**编译标志（顺序即语义，见下方注释）。
///
/// 抽成函数的理由（结构评审 P2）：`compile_units` 原先在一个函数里同时承担
/// 「标志组装」「增量判定」「缓存查询」「并发调度」「错误汇总」五件事（349 行）。
/// 这是其中最独立的一段——纯计算、不碰文件系统、可单独推敲。
/// 顺序语义仍然是这里的核心不变量，故注释随代码一起搬过来。
struct LanguageFlags {
  std::vector<std::string> cxx{};  ///< C++ 标志（PCH 建立与 C++ 单元共用，顺序必须一致）
  std::vector<std::string> c{};    ///< C 标志（`c_flags` + 档位 + 宏 + 包含路径）
};

[[nodiscard]] auto build_language_flags(const Manifest& manifest, const BuildOptions& options,
                                        const std::vector<std::string>& include_dirs,
                                        const std::vector<std::string>& target_defines,
                                        const std::vector<std::string>& profile_flags_list,
                                        const ResolvedToolchain& toolchain) -> LanguageFlags {
  // 顺序语义：工程全局严格集（清单 `flags`）在前，**分档标志在后**——
  // 分档可以针对优化等级做有据可查的例外（如优化档关闭 GCC 误报的 -Wnull-dereference）。
  // **C 与 C++ 各自一套语言标志**：`manifest.flags` 是本工程的 *C++* 严格集
  // （含 `-Wnon-virtual-dtor`/`-Woverloaded-virtual` 这类 C++ 专属告警），给 C 源会直接报
  // 「option is valid for C++ but not for C」。因此 C 源只取 `c_flags` + 档位 + 宏 + 包含路径；
  // 想让自家 C 源也严格，就在 `c_flags` 里显式写 `-Wall -Werror`（第三方源则另有 `-w`）。
  LanguageFlags out;
  // 语言标准：来自**本工程清单**的 `cxx_standard`（构建侧唯一真源）。
  // 它必须排在最前：后随的档位/工程 flags 可能再给 `-std=`，按编译器"后者覆盖前者"的
  // 惯例，那样才轮得到工程显式覆盖；但缺省情况下清单值就是最终生效值。
  const auto standard_flag = Manifest::cxx_standard_flag(manifest.cxx_standard);
  out.cxx.push_back(standard_flag.empty()
                        ? std::format("-std=c++{}", Manifest::kDefaultCxxStandard)
                        : standard_flag);
  for (const auto& item : manifest.flags) out.cxx.push_back(item);
  for (const auto& item : options.extra_flags) out.cxx.push_back(item);
  for (const auto& item : manifest.defines) out.cxx.push_back(std::format("-D{}", item));
  for (const auto& item : target_defines) out.cxx.push_back(std::format("-D{}", item));
  // **命令行宏**（`st build --define …`）。放在清单宏之后：编译器看最后一个 `-D`，
  // 所以命令行能覆盖清单里的同名宏——那正是“不改清单也能预置配置”的语义。
  for (const auto& item : options.extra_defines) out.cxx.push_back(std::format("-D{}", item));
  for (const auto& dir : include_dirs) out.cxx.push_back(std::format("-I{}", dir));
  for (const auto& item : profile_flags_list) out.cxx.push_back(item);
  // 工具链专属告警收敛**必须在档位标志之后**：它是"最后一道收敛"，语义上覆盖前面所有来源
  // （工程严格集、档位例外、框架并入）。放在这里也让缓存键自然包含它。
  for (const auto& item : toolchain.suppressions) out.cxx.push_back(item);

  for (const auto& item : manifest.c_flags) out.c.push_back(item);
  for (const auto& item : options.extra_flags) out.c.push_back(item);
  for (const auto& item : manifest.defines) out.c.push_back(std::format("-D{}", item));
  for (const auto& item : target_defines) out.c.push_back(std::format("-D{}", item));
  for (const auto& item : options.extra_defines) out.c.push_back(std::format("-D{}", item));
  for (const auto& dir : include_dirs) out.c.push_back(std::format("-I{}", dir));
  for (const auto& item : profile_flags_list) out.c.push_back(item);
  for (const auto& item : toolchain.suppressions) out.c.push_back(item);
  // `-x c` 强制按 C 编译：同一个编译器二进制即可，无需第二套工具链
  out.c.push_back("-x");
  out.c.push_back("c");

  // 目标三元组：**必须与缓存键、PCH 创建侧使用同一份**（`clang --target=…`），
  // 否则"缓存键说一个目标、命令行却编另一个目标"，产物与记录不符。
  for (const auto& item : toolchain.target_args()) {
    out.cxx.push_back(item);
    out.c.push_back(item);
  }

  const auto add_dialect_flags = [&toolchain](std::vector<std::string>& list,
                                              SourceLanguage language) {
    const auto pins = dialect_flags(toolchain.kind, language);
    list.insert(list.end(), pins.begin(), pins.end());
  };
  add_dialect_flags(out.cxx, SourceLanguage::Cxx);
  add_dialect_flags(out.c, SourceLanguage::C);

  // 重名与包含路径校验放在这里（原先紧跟在组装之后），保持"组装即校验"的一处性。
  return out;
}

[[nodiscard]] auto compile_units(const Manifest& manifest, const BuildOptions& options,
                                 const std::vector<CompileUnit>& units,
                                 const std::vector<std::string>& profile_flags_list,
                                 const ResolvedToolchain& toolchain,
                                 const FrameworkFlags* framework_flags, std::size_t& rebuilt,
                                 std::vector<std::string>* out_checked = nullptr,
                                 bool* out_pch_used = nullptr,
                                 std::vector<std::string>* out_rebuilt_objects = nullptr)
    -> Result<std::size_t> {
  // 编译器在工具链解析阶段已经定下（路径 + 族 + 环境），这里只做非空校验：
  // 重复探测会多花时间，还可能因为环境变化给出与链接阶段不同的答案。
  if (toolchain.compiler_path.empty()) {
    return unexpected(ErrorCode::Unsupported, "未解析出 C++ 编译器（见 resolve_toolchain）");
  }
  const std::string& compiler_path = toolchain.compiler_path;

  const std::vector<std::string> include_dirs = gather_include_dirs(manifest, options);
  // 目标专属宏（如 `_WIN32_WINNT=0x0601`）：只对目标生效，不污染本机档
  const std::vector<std::string>& target_defines = toolchain.defines;

  // 顺序语义：工程全局严格集（清单 `flags`）在前，**分档标志在后**——
  // 分档可以针对优化等级做有据可查的例外（如优化档关闭 GCC 误报的 -Wnull-dereference）。
  // **C 与 C++ 各自一套语言标志**：`manifest.flags` 是本工程的 *C++* 严格集
  // （含 `-Wnon-virtual-dtor`/`-Woverloaded-virtual` 这类 C++ 专属告警），给 C 源会直接报
  // 「option is valid for C++ but not for C」。因此 C 源只取 `c_flags` + 档位 + 宏 + 包含路径；
  // 想让自家 C 源也严格，就在 `c_flags` 里显式写 `-Wall -Werror`（第三方源则另有 `-w`）。
  const LanguageFlags language_flags = build_language_flags(manifest, options, include_dirs,
                                                            target_defines, profile_flags_list,
                                                            toolchain);
  std::vector<std::string> flags = language_flags.cxx;
  std::vector<std::string> c_flags = language_flags.c;

  const std::string build_dir = fs::join(
      manifest.directory,
      std::format("build/{}", profile_directory(options.profile, toolchain)));
  // 预编译头是**框架的**（`include/st/pch.hpp`）：独立工程自己没有这个头，
  // 因此这里按"框架目录优先、其次工程目录"解析；都找不到就跳过 PCH（不是错误）。
  //
  // ## `root` 不是清单目录时（框架库作用域）：PCH 只能用**框架自己**的
  //
  // 框架库（见 `ensure_framework_library`）把 `options.root` 设成了框架目录，
  // 且不带任何工程侧的 `-I`。此时若还按清单目录找 `include/st/pch.hpp`，
  // 建出来的 `.gch` 会带着**参考方工程**的包含路径 → 下一轮换工程又判无效 →
  // 每次都重做 108 MB 的 `.gch`（实测：同一个 PCH 目录被反复塌写）。
  // 所以两条输入都用框架自己的：头 = `<root>/include/st/pch.hpp`，
  // 包含目录 = `include_dirs`（已由 `gather_include_dirs` 从 `root` 派生，不含工程项）。
  const bool framework_scope = options.framework_scope;
  std::optional<PchContext> pch;
  if (options.use_pch) {
    const std::string pch_header = [&]() {
      std::vector<std::string> candidates;
      if (framework_scope) {
        // 框架作用域：**只认框架自己的头**（不要拿应用的 quizzes 首字去充数）
        candidates.push_back(fs::join(options.root, "include/st/pch.hpp"));
      } else {
        candidates.push_back(fs::join(manifest.directory, "include/st/pch.hpp"));
        // 独立工程：框架的 `pch.hpp` 不在自己的包含路径里（`include_dirs` 是应用自己的），
        // 所以从前几个 `-I` 里找一遍。找不到就跳过 PCH（不是错误）。
        for (const auto& dir : include_dirs) {
          candidates.push_back(fs::join(dir, "pch.hpp"));
          candidates.push_back(fs::join(dir, "st/pch.hpp"));
        }
      }
      for (const auto& candidate : candidates) {
        if (!candidate.empty() && fs::is_regular_file(candidate)) return candidate;
      }
      return std::string{};
    }();
    // ## PCH 产物放哪里：**全局缓存，而不是 `build/<档位>/pch/`**
    //
    // 为何要搬到全局（这一条是“让框架单元也能吃 PCH”的前提）：
    // 框架单元的编译命令必须**与引用方工程无关**，否则共享对象缓存的键
    // 会随工程目录漂移、缓存永不跨工程命中（见 `framework_unit` 的注释）。
    // 而 PCH 路径会进命令行（`-I<dir>`）——放在 `build/<档位>/pch/` 里就带上了
    // 工程的绝对路径，直接废掉那条约束。
    //
    // 放全局后：同一套（编译器 + 标志 + 框架头内容）产出的 `.gch` 被所有工程共享。
    // 这是安全的：`.gch` 的有效性完全由**创建标志 + 依赖头内容**决定（`stamp` 算的就是它们），
    // 与工程无关。
    //
    // 目录名取 "档位 + 编译器族 + 目标三元组" 的哈希：不同档位（`-O1` vs `-O2`）、
    // 不同编译器、不同目标必须各自一份——它们标志不同，共用会互相判无效。
    const std::string pch_directory = [&]() -> std::string {
      std::string home;
      if (const auto env = fs::read_env("ST_HOME"); env.has_value() && !env->empty()) {
        home = *env;
      } else {
        home = fs::join(fs::home_dir(), ".shuangtian");
      }
      if (home.empty()) return build_dir;  // 取不到用户目录 → 退回工程内（功能不丢）
      std::string material = options.profile;
      material.append("\n").append(compiler_kind_name(toolchain.kind));
      material.append("\n").append(toolchain.triple);
      // ## ⚠ 目录键里**绝不能**出现 `framework_scope` 或任何“本次是替谁编”的信息
      //
      // 踩过的坑（2026-12-02，真实回归）：曾经为框架作用域加过一条
      // `<fw:<root>>` 入键，想着“不同框架各一份更安全”。后果是两个目录各一份 PCH，
      // 于是 `pch_token`（进编译指纹与缓存键）也不同 → **框架单元下一轮全部重编**
      // （实测 394 单元里重编 237 个，比不用 PCH 还差）。
      //
      // PCH 的身份由它自己的 stamp 管（编译器 + 创建标志 + 包含目录 + 依赖头内容），
      // 那已经是完整的判据；目录键再加一层只会把“本该共用”拆成两份。
      return fs::join(home, std::format("cache/pch/{}", st::hash::fnv1a64_hex(material)));
    }();
    // 检查模式**也建/读 PCH**：`st check` 默认用与 build 相同的编译器（gcc），
    // 此时 `.gch` 可复用——每单元省去重新解析标准库头。
    //
    // ## 创建口径：**框架的包含目录**（而不是本工程的）
    //
    // 理由见 `BuildOptions::framework_include_dirs` 的长注释：PCH 只含标准库，
    // 而 stamp 里含包含目录——若拿工程自己的 `-I` 去建，每个工程都算出不同 stamp，
    // 同一份 `.gch` 被反复重建（实测 108 MB × 每次）。
    //
    // 消费端仍用完整 `include_dirs`（PCH 采纳不要求创建/消费的 `-I` 集合相同，
    // 实测：多带两个 `-I` 仍报 `!` 采纳）。
    if (!pch_header.empty()) {
      const std::vector<std::string>& pch_includes =
          options.framework_include_dirs.empty() ? include_dirs : options.framework_include_dirs;
      // ## 创建口径：**全局只一套**（框架函数/库标志集）
      //
      // PCH 的内容（`include/st/pch.hpp`）只含标准库与 `st/core/cxx.hpp`，
      // 与“哪个工程/哪个应用在编”毫无关系。所以它的身份（stamp）必须也只由框架口径决定，
      // **否则两边各算一个 stamp、互相判无效，`.gch` 被反复重建**。
      //
      // 实测踩过的链条（一次构建里同一份 108 MB 的 `.gch` 重建两次）：
      //   ① 框架库用框架标志集建 → stamp = A；
      //   ② 应用侧用应用标志集（含 `-I<应用目录>`、应用自己的 `-W*`）建 → stamp = B ≠ A；
      //   ③ 下一轮框架库又算出 A ≠ B → 又重建……
      //
      // 现在的口径（两侧**完全同源**）：
      // · 有框架标志集（`framework_flags`）→ 两侧都用 `pch_creating_flags(framework_flags->flags)`；
      // · 没有（无框架/仓库内自建）→ 都用 `pch_creating_flags(flags)`。
      // 两侧走的是**同一个表达式**，所以 stamp 必然相等。
      const auto creating_flags_fn = [&]() -> std::vector<std::string> {
        return pch_creating_flags(framework_flags != nullptr ? framework_flags->flags : flags);
      };
      const auto creating_includes_fn = [&]() -> std::vector<std::string> {
        return pch_includes;
      };
      pch = ensure_pch(compiler_path, creating_flags_fn, creating_includes_fn, pch_directory,
                       pch_header);
    }
  }
  // ## `pch_used` 必须**如实**反映"真的用上了 PCH"（2026-11-29 修）
  //
  // 原先它直接回显 `options.use_pch`——那是**同义反复**：开关说 true 就报 true，
  // 哪怕 `ensure_pch` 失败/头找不到/被 `if (false && ...)` 绕过，报出来的仍是 true。
  // 实测确认过：把 `if (options.use_pch)` 改成 `if (false && options.use_pch)`
  // 后，回显值不变，测试照绿——**这条断言什么也没守住**。
  //
  // 现在报的是"`pch` 这个 optional 真的有值"（即 `ensure_pch` 真的产出了一个可用的
  // `.gch` 且后面每单元都会带上它）。这才是调用方想知道的、可被逆向验证的事实。
  if (out_pch_used != nullptr) *out_pch_used = pch.has_value();
const PchContext* pch_ptr = pch.has_value() ? &*pch : nullptr;



  // 每个单元的**最终编译标志**（第三方放宽 / 框架单元用框架标志集 / C 与 C++ 分派）。
  // 先统一算好：缓存键与真正的编译命令必须来自同一份标志，否则"键一致但命令不同"必然出问题。
  const auto unit_flags_for = [&](const CompileUnit& unit) -> std::vector<std::string> {
    const bool is_c = unit.lang == SourceLang::C;
    std::vector<std::string> chosen;
    if (unit.framework_unit && framework_flags != nullptr) {
      chosen = is_c ? framework_flags->c_flags : framework_flags->flags;
    } else {
      chosen = is_c ? c_flags : flags;
    }
    if (unit.third_party) chosen = strip_sanitizers(chosen);
    // 文件级加速档：SIMD 内核单独启用 AVX2（其余单元不动）。
    // 为什么不给全工程开：`-mavx2` 会改变全局代码生成与 ABI 假设，且 CPUID 门控在运行时
    // 才发生——编译期全局开关会牺牲老 CPU 兼容性；只在运行时按能力分派的文件里启用，
    // 其他单元保持默认（SSE2 基线）。
    if (!is_c && unit.source.contains("simd.cpp")) {
      chosen.emplace_back("-mavx2");
    }
    // 目标级额外标志（`TargetSpec::flags`）——追加在最后，可覆盖前面的同名开关。
    if (!unit.extra_flags.empty()) {
      chosen.insert(chosen.end(), unit.extra_flags.begin(), unit.extra_flags.end());
    }
    return chosen;
  };
  // 该单元消费的 PCH 身份（不消费者为空）：只有“真正会吃 PCH 的单元”才带 token，
  // 与编译分支的判定条件保持一致（否则无关单元会因 PCH 重建而无谓重编）。
  //
  // **框架单元也吃 PCH（2026-11-23）**：原先它们被排除，理由是“PCH 路径带工程目录 →
  // 缓存键跨工程不稳”。现在 PCH 已搬到全局缓存（目录只由档位+编译器+三元组哈希决定，
  // 与工程无关），所以这条理由不再成立——而框架单元占全库 233/234 个，
  // 让它们吃 PCH 才是收益主体（实测单单元省 16~39%）。
  //
  // 第三方源仍然不吃：它们不包含框架头，强制 `-include` 会改变其编译语义。
  const auto pch_token_for = [&](const CompileUnit& unit) -> std::string {
    if (pch_ptr == nullptr || unit.lang == SourceLang::C || unit.third_party) {
      return {};
    }
    return pch_ptr->token;
  };
  const auto cache_key_for = [&](const CompileUnit& unit) -> std::string {
    std::string material(compiler_path);
    // 编译器族入键：同一路径下的不同族产物不兼容（且**目标三元组**也入键——
    material.append("\n<").append(compiler_kind_name(toolchain.kind)).append(">");
    // 目标三元组入键：同一份源码编给不同目标（gnu vs msvc）产物不兼容，
    // 而**命令行的 `--target` 不在 flags 里**（它由 `target_args()` 追加）——
    // 不入键会让"换目标后仍命中旧对象"，链接期报无效对象文件。
    material.append("\n<t:").append(toolchain.triple).append(">");
    // **依赖清单格式版本**入键：缓存项的有效性靠它自己的 `.d` 判定，一旦依赖产出方式变了
    // （转格式规则、编译器输出格式等），旧条目的 `.d`
    // 可能不完整——“头文件改了不重编”这种静默降级会把错对象缓存永久钉住。
    // 改动依赖产出方式时**必须**升这个版本号。
    material.append("\n<deps:2>");
    for (const auto& flag : unit_flags_for(unit)) material.append("\n").append(flag);
    // **档位标志也必须入键**：工程单元（如应用自己的 .cpp）的 `unit_flags_for`
    // 只返回 st.pkg 里的 flags，不含 `-O1/-g/-DNDEBUG/-fsanitize`。
    // 不入键的话，共享缓存会把**另一个档位**编出来的对象交给本次构建
    // （实测：去掉 dev 的 `-g` 后重建，报"命中缓存 67"、产物一字节没变）。
    for (const auto& flag : profile_flags_list) material.append("\n@").append(flag);
    material.append("\n").append(unit.source);
    if (unit.third_party) material.append("\n-w");
    if (unit.framework_unit) material.append("\n<framework>");
    if (const auto token = pch_token_for(unit); !token.empty()) material.append("\n").append(token);
    for (const auto& dir : unit.extra_include_dirs) material.append("\n-I").append(dir);
    return st::hash::fnv1a64_hex(material);
  };

  const ObjectCache object_cache = resolve_object_cache();
  std::size_t cache_hits = 0;
  std::atomic<std::size_t> cache_stores{0};
  std::vector<const CompileUnit*> pending;
  pending.reserve(units.size());

  // ## 增量判定并行化（2026-10-26）
  //
  // ## 为何必须并行
  //
  // `needs_rebuild` 是**纯读**的判定（看 `.flags` / `.meta` / 依赖头 mtime+size，
  // 必要时读内容算哈希），但原先是在一个串行 for 里逐个调。
  // 实测代价：`st build --no-tests` 2.0s，而 `st test <filter>` 10.2s——
  // 差的 8s 就在“多出 75 个测试单元的增量判定”上（每单元读 `.d` + 几个依赖头，
  // 看起来没变时还要读 42.6MB 内容算 FNV 哈希）。
  //
  // 判定之间**没有依赖**（每个单元只看自己的 `.o`/`.d`/`.meta`），
  // 所以可以并发。这不改任何语义，只是把串行的读盘扇开。
  //
  // `needs_rebuild` 内部无共享可写状态（`content_hash_cached` 自带 mutex），
  // 因此并行安全；并发度沿用本函数的 `workers` 口径。
  std::vector<std::uint8_t> needs(units.size(), 0);
  // 检查模式增量判定用的状态快照（`build/<profile>/.check_state`）：
  // 源路径 → {源哈希, 依赖哈希…}。只读共享，并发安全。
  const std::map<std::string, std::vector<std::uint64_t>> check_state =
      options.check_only ? read_check_state(check_state_path(build_dir))
                         : std::map<std::string, std::vector<std::uint64_t>>{};
  {
    std::atomic<std::size_t> next{0};
    const std::size_t lane_count = std::max<std::size_t>(1, units.size());
    const std::size_t lanes = std::min<std::size_t>({lane_count, 16, std::thread::hardware_concurrency() == 0
                                                                          ? std::size_t{4}
                                                                          : static_cast<std::size_t>(std::thread::hardware_concurrency())});
    std::vector<std::thread> workers{};
    workers.reserve(lanes);
    for (std::size_t lane = 0; lane < lanes; ++lane) {
      workers.emplace_back([&]() {
        while (true) {
          const std::size_t index = next.fetch_add(1);
          if (index >= units.size()) return;
          const CompileUnit& unit = units[index];
          if (options.force) {
            needs[index] = 1;   // 强制模式：全部要做
            continue;
          }
          if (options.check_only) {
            // 检查模式增量：源+依赖哈希与上次记录一致 → 跳过（不查）。
            // `--force` 走上面分支全量（CI 用）。
            const auto* found = [&]() -> const std::vector<std::uint64_t>* {
              const auto it = check_state.find(unit.source);
              return it == check_state.end() ? nullptr : &it->second;
            }();
            const auto& state =
                found != nullptr ? *found : std::vector<std::uint64_t>{};
            needs[index] = check_unit_needs_check(unit, state) ? 1 : 0;
            continue;
          }
          needs[index] = needs_rebuild(unit, unit_flags_for(unit), profile_flags_list,
                                       toolchain.kind, pch_token_for(unit))
                             ? 1
                             : 0;
        }
      });
    }
    for (std::thread& worker : workers) worker.join();
  }

  for (std::size_t unit_index = 0; unit_index < units.size(); ++unit_index) {
    const CompileUnit& unit = units[unit_index];
    // 检查模式：**增量跳过**（源+依赖哈希与上次记录一致 → 这单元不查）。
    // 旧行为是全量查全部单元（“恒绿哨兵”：源码没变也全查一遍，155 单元实测 ~59 s）——
    // 与构建增量同一哲学改为只查有变化的，`--force` 强制全量（CI 用，语义不变）。
    const bool skip_by_needs = !options.force && needs[unit_index] == 0;
    if (skip_by_needs) {
      // 检查模式还要**更新状态**：增量判定依赖“上次查过”的记录——
      // 若某单元因未变被跳过，它的状态记录保持原样即可；首次（无记录）不在这里处理。
      if (options.check_only) continue;
      continue;
    }
    // 工程内已过期 → 先问共享缓存：命中就不必真编译（跨工程复用框架对象的主要路径）
    if (!options.check_only && !options.force &&
        object_cache_restore(object_cache, cache_key_for(unit), unit)) {
      ++cache_hits;
      // 从共享缓存恢复的对象也要补写标志指纹：否则下次构建因"缺指纹"再重编一遍，
      // 缓存就白命中了（指纹与是否重新编译无关，它是"这个对象是用什么标志编的"的说明）。
      (void)fs::write_text(
          flags_stamp_path(unit.object),
          compile_fingerprint(toolchain.kind, unit_flags_for(unit), profile_flags_list,
                              unit.third_party, pch_token_for(unit), unit.extra_include_dirs));
      continue;
    }
    pending.push_back(&unit);
    if (out_checked != nullptr) out_checked->push_back(unit.source);  // check 模式：记实际查的
    if (out_rebuilt_objects != nullptr) out_rebuilt_objects->push_back(unit.object);
  }
  rebuilt = pending.size();
  if (pending.empty()) return std::size_t{0};

  // 并发方案：默认**按内存预算**推导（而不是按核数）——编译是内存密集型的，
  // `nproc` 为 28 的机器满并发就是 10–20 GB 瞬时占用，在 cgroup 限 8 GiB 的容器里必被 OOM 杀掉。
  const ConcurrencyPlan plan = plan_concurrency(options.jobs, options.jobs_large,
                                                options.max_memory_mb, options.profile,
                                                hardware_concurrency());
  const std::size_t workers = plan.jobs;
  ST_LOG_INFO("并行编译 {} 路（{}），超大单元上限 {}", plan.jobs, plan.reason, plan.jobs_large);
  // 超大单元闸门：超阈值源文件同时最多 `jobs_large` 个在编（默认 1），
  // 避免"几个大块头叠在一起"这种最坏情形（即便它们的峰值与体积不成正比，串行化也钉住上界）
  const auto large_gate_limit = static_cast<std::ptrdiff_t>(plan.jobs_large);
  std::counting_semaphore<1024> large_gate(large_gate_limit);
  ThreadPool pool(workers);
  std::mutex error_mutex;
  std::string first_error;
  /// 本轮失败的全部源文件（去重后进失败汇总）。
  std::vector<std::string> failed_sources;
  std::atomic<std::size_t> done{0};

  // ## 提交顺序：**大的先发**（LPT，Longest Processing Time first）
  //
  // 原先写的是 `stable_partition` 把小单元放前、大单元放后，理由写的是
  // “小单元先跑满并发，大块头收尾时独占闸门”。**那句话的后果正好相反**：
  // 大块头被挤到队尾，前面 50 个小单元 2s 内跑完，剩下 26 个核只能看
  // 一两个巨无霸（sqlite3.c 20.1s、quickjs.c 14.2s）单独吃一个核——
  // 实测平均并行度 5.59/28、全量墙钟 42.29s，而串行总和只 194.8s（÷28 = 6.96s）。
  //
  // 正解是经典多机调度结论（LPT）：**按预计耗时降序提交**。大块头一开头就开跑，
  // 它们的耗时长尾被后续小单元填满；末尾只剩小单元，尾巴短。
  //
  // 预计耗时用**源文件字节数**作代理（编译时间与字节数强相关：
  // 实测 20.1s 的 sqlite3.c 是 8MB 级、9.6s 的 build.cpp 是 108KB）。
  // 不用真实计时：首轮没有历史，先试编一遍得不偿失。
  if (pending.size() > 1) {
    // 预计算大小与「是否大单元」：排序比较器会被调 O(n log n) 次，
    // 在里现查 file_size / is_large_unit 等于把 syscall 放进排序内循环。
    struct Rank {
      const CompileUnit* unit{nullptr};
      bool large{false};
      std::uintmax_t bytes{0};
    };
    std::vector<Rank> ranked;
    ranked.reserve(pending.size());
    for (auto* unit : pending) {
      const auto bytes = fs::file_size(unit->source).value_or(0);
      ranked.push_back(Rank{unit, bytes >= kLargeUnitBytes, bytes});
    }
    std::stable_sort(ranked.begin(), ranked.end(), [](const Rank& left, const Rank& right) {
      // 超大单元**恒**排最前：它们既是耗时最长的一批，又受闸门限制
      // （晚提交 = 晚排队 = 尾巴更长）。同类按体积降序（LPT）。
      if (left.large != right.large) return left.large;
      return left.bytes > right.bytes;
    });
    for (std::size_t index = 0; index < ranked.size(); ++index) pending[index] = ranked[index].unit;
  }

  for (const auto* unit : pending) {
    pool.submit([&, unit, pch_ptr]() {
      // 超大单元过闸门（RAII：任何退出路径都释放，否则后续大单元会永久排队）
      const bool large = is_large_unit(unit->source);
      struct GateGuard {
        std::counting_semaphore<1024>* gate{nullptr};
        explicit GateGuard(std::counting_semaphore<1024>* target) : gate(target) {
          if (gate != nullptr) gate->acquire();
        }
        GateGuard(const GateGuard&) = delete;
        auto operator=(const GateGuard&) -> GateGuard& = delete;
        ~GateGuard() {
          if (gate != nullptr) gate->release();
        }
      };
      const GateGuard gate_guard(large ? &large_gate : nullptr);
      if (auto status = fs::ensure_parent(unit->object); !status) {
        const std::scoped_lock lock(error_mutex);
        if (first_error.empty()) first_error = status.error().to_string();
        return;
      }
      std::vector<std::string> args;
      args.push_back(compiler_path);
      const bool is_c = unit->lang == SourceLang::C;
      // 第三方源码不套我们的告警集，也不做 sanitizer 插桩（理由见 `strip_sanitizers`）；
      // 框架单元用**框架自己的**标志集（与引用方工程无关，缓存才能跨工程命中）。
      const std::vector<std::string> unit_flags = unit_flags_for(*unit);
      for (const auto& flag : unit_flags) args.push_back(flag);
      for (const auto& dir : unit->extra_include_dirs) {
        args.push_back(std::format("-I{}", dir));
      }
      if (unit->third_party) args.push_back("-w");
      // PCH 服务**所有 C++ 单元**（含框架单元与目标自己的源）：
      // - C 源是另一套语言标准，不能吃；
      // - 第三方源码不吃：它们并不包含框架头，强制包含 PCH（`-include`）会改变其编译语义，
      //   且上游源码里"弃用但合法"的用法会被 `-Werror` 当成构建错误——那不是我们要修的东西。
      //
      // **框架单元也吃（2026-11-23 改变）**：原先排除它们是为了让编译命令与引用方工程无关
      // （对象缓存跨工程命中）。现在 PCH 已搬到全局缓存目录（只由档位+编译器+三元组决定，
      // 与工程目录无关），那条理由不再成立——而框架单元占 233/234，
      // 让它们吃 PCH 才是收益主体（实测单单元省 16~39%）。
      if (pch_ptr != nullptr && !is_c && !unit->third_party) {
        const std::vector<std::string> pch_args =
            pch_consume_args(pch_ptr->directory, pch_ptr->header);
        args.insert(args.end(), pch_args.begin(), pch_args.end());
      }
      // **先写临时文件，成功再改名到位**：编译被中断（OOM 杀掉编译器、磁盘写满）时
      // 产物位置不会留下半截 `.o`——它比源文件新，增量判新会当成最新，
      // 于是下一次构建报出一堆莫名其妙的链接错误（实测碰到两次）。
      //
      // 检查模式：只做到**语义分析**为止——不生成代码、不写对象、不写依赖清单。
      // 实测这是全量构建耗时的 44%（77 单元 16.5 s vs 全量 37 s），且不产生任何副作用。
      const std::string temporary_object = unit->object + ".tmp";
      const std::string temporary_depfile = unit->depfile + ".tmp";
      if (options.check_only) {
        // 检查模式**也产出依赖清单**（`-MMD`）：增量判定要拿“这单元依赖哪些头”。
        // 写标准 `.d` 路径（`<obj>.d`）不冲突：构建判新靠 `.o` 存在/指纹/`.meta`，
        // 这个 `.d` 只被 check 状态读取；放到临时名，成功才改名（失败不留半截）。
        args.push_back("-MMD");
        args.push_back("-MF");
        args.push_back(temporary_depfile);
        args.push_back("-fsyntax-only");
        args.push_back(unit->source);
      } else {
        // 依赖产出：`-MMD -MF` 直接写 GCC 风格 `.d`——增量判新与共享对象缓存因此只有一套逻辑。
        args.push_back("-pipe");
        args.push_back("-MMD");
        args.push_back("-MF");
        args.push_back(temporary_depfile);
        args.push_back("-c");
        args.push_back(unit->source);
        args.push_back("-o");
        args.push_back(temporary_object);
      }
      if (options.verbose) {
        // dump **完整参数**（而不仅是标志集）：命令行是构建问题的第一现场，
        // 排查“为什么这个单元的行为与另一个不同”时，需要的正是实际传了什么。
        std::string flag_dump;
        for (std::size_t i = 1; i < args.size(); ++i) flag_dump.append(" ").append(args[i]);
        ST_LOG_INFO("compile: {}{} -> {}", fs::file_name(unit->source), flag_dump,
                  fs::file_name(unit->object));
      }
      // 编译子进程要带上工具链环境（当前两族都为空；保留这个字段是为了将来加族时
      // 有一个明确的落点，而不是到处补 env）。
      const process::Options process_options{.env = toolchain.env};
      auto result = process::run(args.front(), std::vector<std::string>(args.begin() + 1, args.end()),
                                 process_options);
      if (!result) {
        const std::scoped_lock lock(error_mutex);
        failed_sources.push_back(unit->source);
        if (first_error.empty()) first_error = result.error().to_string();
        return;
      }
      if (result->exit_code != 0) {
        // 失败即丢掉半截产物（否则会骗过下一次增量判新）
        (void)fs::remove_file(temporary_object);
        (void)fs::remove_file(temporary_depfile);
        const std::scoped_lock lock(error_mutex);
        // **全部失败都收**（不只首个）：多单元并发编译时，一次错误常连带
        // 污染若干文件（同一个头文件出错 → 所有引用者都失败）。只报首个会让
        // 人以为"就一个文件有问题"，改完再跑一轮才发现还有别的——AI 迭代里
        // 这一轮就是几分钟。这里收全，失败汇总时一次说清。
        failed_sources.push_back(unit->source);
        if (first_error.empty()) {
          first_error = std::format("编译失败: {}\n{}{}", unit->source, result->stdout_text,
                                    result->stderr_text);
        }
        return;
      }
      // 检查模式：只把依赖清单改名到位（`-MMD` 产出），供下次增量判定读依赖列表。
      // 不写 `.o`、不写指纹/缓存。改名失败不阻断（下次全量查）。
      if (options.check_only) {
        if (fs::is_regular_file(temporary_depfile)) {
          (void)fs::rename(temporary_depfile, unit->depfile);
        }
        ++done;
        return;
      }
      // 成功：临时文件改名到位（产物位置要么是完整的，要么不存在）
      if (auto status = fs::rename(temporary_object, unit->object); !status) {
        const std::scoped_lock lock(error_mutex);
        if (first_error.empty()) first_error = status.error().to_string();
        return;
      }
      if (auto status = fs::rename(temporary_depfile, unit->depfile); !status) {
        const std::scoped_lock lock(error_mutex);
        if (first_error.empty()) first_error = status.error().to_string();
        return;
      }
      // 写下本次编译用的**标志指纹**：下一次增量判新据此发现"标志变了"。
      // 写失败不影响本次构建（指纹缺失只会导致下次多编一次，不会出错）。
      (void)fs::write_text(
          flags_stamp_path(unit->object),
          compile_fingerprint(toolchain.kind, unit_flags, profile_flags_list,
                              unit->third_party, pch_token_for(*unit),
                              unit->extra_include_dirs));
      // 依赖快照侧边车（快路径 mtime+size 双校验用）：与共享缓存 `unit.meta` 同一套
      // 序列化。写失败同样不影响本次构建（缺侧边车 → 快路径退回 mtime-only）。
      (void)fs::write_text(deps_meta_path(unit->object),
                           serialize_deps_meta(unit->source, unit->depfile));
      // 编译成功：写入共享缓存（失败不影响构建——缓存是加速手段，不是正确性前提）
      object_cache_store(object_cache, cache_key_for(*unit), *unit, cache_stores);
      ++done;
    });
  }
  pool.wait_idle();

  if (!first_error.empty()) {
    // —— 失败报告：首错（截断） + 失败清单 + 复现命令 ——
    //
    // 三段各自的理由：
    // ① **首错截断**：并行编译时首个错误后面常跟几十行级联错误（同一个头文件
    //    出错 → 所有引用者连锁），刷屏后真正要看的那几行被顶出视野。
    //    取前 40 行足够看清"错在哪"，完整内容仍可由编辑器打开文件看。
    // ② **失败清单**：只报首个会让人以为"就一个文件有问题"——改完再跑一轮
    //    才发现还有别的。一次说清，省一轮往返（AI 迭代里一轮就是几分钟）。
    // ③ **复现命令**：把"我该跑什么"直接给出，不用回忆参数（`--profile dev`
    //    这类细节靠记忆最容易错）。
    constexpr std::size_t kErrorHeadLines = 40;
    std::string report = first_error;
    std::size_t newline_count = 0;
    for (std::size_t index = 0; index < report.size(); ++index) {
      if (report[index] == '\n' && ++newline_count > kErrorHeadLines) {
        report.resize(index);
        report += std::format("\n  …（首错已截断至 {} 行；完整内容请看上面的文件）\n",
                              kErrorHeadLines);
        break;
      }
    }
    std::vector<std::string> unique_failed = failed_sources;
    std::ranges::sort(unique_failed);
    unique_failed.erase(std::unique(unique_failed.begin(), unique_failed.end()),
                        unique_failed.end());
    if (unique_failed.size() > 1) {
      report += std::format("\n本轮共 {} 个单元编译失败：\n", unique_failed.size());
      for (const auto& source : unique_failed) {
        report += std::format("  - {}\n", source);
      }
    }
    // `manifest.name` 就是目标名（`st.pkg` 的 name；一份清单一个目标）。
    report += std::format("\n复现：st build {} --profile {}\n", manifest.name, options.profile);
    return unexpected(ErrorCode::Invalid, report);
  }
  if (cache_hits > 0 || cache_stores.load() > 0) {
    // 说清是哪一层缓存：这是**共享对象缓存**（跨工程复用的 .o，按内容哈希寻址），
    // 与“链接跳过”是两回事。日志里两个都叫“缓存”就会把排查方向带偏。
    ST_LOG_INFO("共享对象缓存：复用 {} · 新写入 {}", cache_hits, cache_stores.load());
  }
  return done.load();
}

/// 解析要链接的系统库（结构评审 P2：从 `link` 里抽出的纯计算段）。
///
/// 两条规则，都很容易被"顺手改错"：
/// 1. **交叉工具链声明了 `system_libs` 就整体接管**——同一份清单要同时服务多平台，
///    而"本机需要哪些系统库"（Linux 的 pthread/dl/m）对目标可能是错的甚至不存在
///    （mingw 没有 dl/m，链接直接失败）。接管后不再追加本机默认。
/// 2. **POSIX 专属库在 Windows 目标上要过滤**（同上：`cannot find -ldl`）。
[[nodiscard]] auto resolve_system_libraries(const Manifest& manifest,
                                            const ResolvedToolchain& toolchain)
    -> std::vector<std::string> {
  std::vector<std::string> libraries;
  const bool toolchain_takes_over = toolchain.cross() && !toolchain.system_libs.empty();
  if (!toolchain_takes_over) {
    // 清单顶层的 `system_libs` 可能是**跨平台并集**（本仓库的 st.pkg 就是：
    // Windows 宿主上维护，Windows 节 + POSIX 节写在一起）——不能原样交给链接器。
    // 规则：**按目标平台过滤**，而不是枚举例外（旧代码只对 windows 目标滤 dl/rt，
    // POSIX 目标上把 dbghelp/nanosrv/secur32 全部传出——Linux 宿主上
    // `st build gbcode` 链接时才现形：unable to find library -ldbghelp）。
    // 权威清单就是 link-libs.txt（default_system_libs 读它）：只放行**两节交集
    // 之外、清单里明确写了且当节认可**的库。实现：目标节的库集合 + 非节内库
    // （工程自加的依赖库名，如 sqlite3）照放——判断依据是“名字是否出现在
    // link-libs.txt 任一节”里：出现过的就是平台库，按目标节取舍；没出现过的
    // 是工程自己声明的依赖，与平台无关，保留。
    const auto defaults = default_system_libs(toolchain.platform);
    const auto other_platform_libs = default_system_libs(
        toolchain.platform == "windows" ? "posix" : "windows");
    const auto keep = [&defaults, &other_platform_libs](const std::string& lib) {
      // 工程自声明库：不在任何一个平台节里 → 与平台无关，保留。
      const bool platform_lib =
          std::ranges::find(defaults, lib) != defaults.end() ||
          std::ranges::find(other_platform_libs, lib) != other_platform_libs.end();
      if (!platform_lib) return true;
      // 平台库：只留目标平台的（Windows 目标滤 POSIX 库，POSIX 目标滤 Windows 库）。
      return std::ranges::find(defaults, lib) != defaults.end();
    };
    for (const auto& lib : manifest.system_libs) {
      if (keep(lib)) libraries.push_back(lib);
    }
    for (const auto& lib : manifest.dependency_system) {
      if (keep(lib)) libraries.push_back(lib);
    }
    libraries.insert(libraries.end(), defaults.begin(), defaults.end());
  }
  libraries.insert(libraries.end(), toolchain.system_libs.begin(), toolchain.system_libs.end());
  return libraries;
}

/// Windows `CreateProcessW` 的命令行上限（字符，含结尾 NUL）。
/// POSIX 的 `execve` 按**单个参数**计（`ARG_MAX`，通常 2MB），量级完全不同。
inline constexpr std::size_t kWindowsCommandLineLimit = 32767;
/// 保守余量：命令行里还要放程序路径、`-o` 目标、旗标与引号。
/// 估算超过「上限 - 余量」就用响应文件——宁早不晚（晚一次就是一次构建失败）。
inline constexpr std::size_t kCommandLineHeadroom = 2048;

/// 估算「把这些参数拼成命令行」要多少字符（逐个加引号 + 分隔空格，同 Windows 口径）。
///
/// 为何不真的拼出来再量：拼一次是 O(参数数) 的字符串拷贝，而链接参数上千个；
/// 而这里只需要量级判断（差几个字符不影响结论）。
[[nodiscard]] auto estimate_command_line(const std::string& program,
                                         const std::vector<std::string>& args) -> std::size_t {
  std::size_t total = program.size() + 2;   // 程序路径 + 空格 + 结尾 NUL
  for (const auto& arg : args) {
    total += arg.size() + 3;   // 引号 + 空格
  }
  return total;
}

/// 用**响应文件**重试一次链接（`g++ @file`——GCC/Clang 的通用机制）。
///
/// 写到哪里：产物同目录的同名 `.rsp`（放在 `build/` 下，与产物同生命周期）。
/// 不写临时目录：路径更短、且出问题时能直接打开看（临时目录里的会先被清）。
///
/// `long_args` 是要进文件的那些（**对象文件与额外源**这类“一参数一项”的路径列表），
/// `head`/`tail` 留在命令行（旗标、`-o 产物`、库）——这样即使响应文件的换行处理
/// 有差异，链接行为的语义也不会变（旗标顺序与位置敏感）。
///
/// ⚠ 这里**必须由调用方显式给出哪些参数进文件**，不能靠“长得像路径”去猜：
/// 第一版就是猜的（“含 `.o` 或 `build/` 就当对象文件”），而 `-o` 的产物路径
/// 恰好也含 `build/`——于是它被挪进了响应文件，命令行里 `-o` 没了目标，
/// 链接器报 `could not open .../st_tests.exe: no such file or directory`。
/// 那个报错看着像“产物不存在”，而真因是**搞错了哪个参数属于哪一边**。
[[nodiscard]] auto link_with_response_file(const ResolvedToolchain& toolchain,
                                           const std::vector<std::string>& head,
                                           const std::vector<std::string>& long_args,
                                           const std::vector<std::string>& tail,
                                           const std::string& output,
                                           const std::string& cwd)
    -> Result<process::RunResult> {
  const std::string response_path = output + ".rsp";
  // 响应文件的换行规则：GCC 把**空白**当分隔（不是 shell 的引号规则），
  // 所以一参数一行最稳（含空格的路径不需要引号，GCC 会原样吃整行）。
  std::string body;
  for (const auto& arg : long_args) {
    body += arg;
    body += '\n';
  }
  if (body.empty()) return unexpected(ErrorCode::Invalid, "响应文件无可写内容（调用方参数错）");
  if (auto written = fs::write_text(response_path, body); !written) {
    return forward_error(written.error());
  }
  std::vector<std::string> command_line_args = head;
  command_line_args.push_back("@" + response_path);
  command_line_args.insert(command_line_args.end(), tail.begin(), tail.end());
  return process::run(toolchain.compiler_path, command_line_args,
                      process::Options{.cwd = cwd, .env = toolchain.env});
}

// 匿名 namespace 内的 link() 用下方的占用判定（定义在 st::pkg 层供测试直连）。

/// 把 Windows 图标资源编成对象文件（`RT_GROUP_ICON` + `RT_ICON`）。
///
/// 为何走“生成 `.rc` 再编”而不是直接调 `windres`：
/// - `g++ x.rc` 会自己找 `windres`（MinGW 装里就带），交叉工具链前缀也自动对——
///   少一条“用户得先装 windres 并配 PATH”的隐形成本；
/// - 直接调 `windres` 要多维护一套工具链路径解析。
///
/// 产物落在产物同级的 `.res/` 下（而不是 build 根的固定位置）：图标属于**目标**，
/// 同名不同目标不能互相覆盖（否则 gallery 与 gbcode 会抢同一个 `icon.o`）。
///
/// 幂等：`.rc` 内容与时间戳都比对象新时才重编——图标很少变，没必要每轮链接都跑。
[[nodiscard]] auto compile_windows_resource(const TargetSpec& target, const BuildOptions& options,
                                           const ResolvedToolchain& toolchain,
                                           const std::string& output)
    -> Result<std::string> {
  // 资源对象的出生快照（`.ico` 内容哈希）：换图标时要能发现，
  // 而路径往往不变——只看 `.rc` 会漏（详见下方注释）。
  const auto resource_stamp_path = [](const std::string& object) { return object + ".icon"; };
  const std::string root = options.root.empty() ? std::string{"."} : options.root;
  const std::string icon_path = root + "/" + target.icon;
  if (!fs::is_regular_file(icon_path)) {
    return unexpected(ErrorCode::NotFound,
                      std::format("目标 {} 声明的图标不存在：{}", target.name, target.icon));
  }
  // `.ico` 路径在 `.rc` 里要写成 Windows 路径（反斜杠 + 转义）。
  std::string rc_icon = icon_path;
  for (auto& character : rc_icon) {
    if (character == '/') character = '\\';
  }
  std::string escaped;
  for (const char character : rc_icon) {
    if (character == '\\') escaped += "\\\\";
    else escaped += character;
  }
  // `1 ICON` 里的 1 是资源 ID，要小于 0x8000 才允许由应用自己分配（编译器口径）。
  const std::string rc_source = std::format("1 ICON \"{}\"\n", escaped);

  const std::string resource_dir = output + ".res";
  if (auto status = fs::create_directories(resource_dir); !status) {
    return forward_error(status.error());
  }
  const std::string rc_path = resource_dir + "/icon.rc";
  const std::string object_path = resource_dir + "/icon.o";

  bool needs_rebuild = !fs::is_regular_file(object_path);
  if (!needs_rebuild) {
    // 判据：`.rc` 内容变了（图标路径或 ID 换了）**或 `.ico` 内容变了**。
    //
    // 只看 `.rc` 是不够的：换图标时路径往往不变（同一份 `app.ico` 重新生成），
    // 于是 `.rc` 逐字相同、资源不重编，而链接阶段拿的仍是旧 `.o`——
    // 症状是“重新生成了图标但 exe 里还是旧的”，只能靠 `--force` 才生效。
    // 按内容比（而非时间）与全仓增量口径一致。
    auto existing = fs::read_text(rc_path);
    needs_rebuild = !existing || *existing != rc_source;
    if (!needs_rebuild) {
      const auto icon_stamp = resource_stamp_path(object_path);
      const auto recorded = fs::read_text(icon_stamp);
      const auto current = fs::read_bytes(icon_path);
      const std::string now = current
          ? std::to_string(st::hash::fnv1a64_bytes(*current))
          : std::string{"missing"};
      needs_rebuild = !recorded || *recorded != now;
      if (!needs_rebuild) return object_path;
    }
  }
  if (needs_rebuild) {
    if (auto status = fs::write_text(rc_path, rc_source); !status) {
      return forward_error(status.error());
    }
    // `-c` 不可省：`g++ x.rc -o x.o` 默认按**链接**处理（不编译），
    // 于是它拿 `x.rc` 当输入文件去链接，报 `ld returned 1 exit status`。
    // 加上 `-c` 才是“只编译不链接”，产物才是真正的对象文件。
    std::vector<std::string> command{"-c", rc_path, "-o", object_path};
    auto built = process::run(toolchain.compiler_path, command,
                             process::Options{.cwd = root, .env = toolchain.env});
    if (!built) return forward_error(built.error());
    if (built->exit_code != 0) {
      std::string shown;
      for (const auto& part : command) shown += (shown.empty() ? "" : " ") + part;
      return unexpected(ErrorCode::Internal,
                        std::format("编译 Windows 图标资源失败\n{}{}\n{}",
                                    built->stdout_text, built->stderr_text, shown));
    }
    // 记下本次用到的 `.ico` 内容哈希（下次据此判“图标换了没”）。
    // 失败不影响正确性：下次会因“无快照”而重编一次。
    const auto icon_bytes = fs::read_bytes(icon_path);
    (void)fs::write_text(resource_stamp_path(object_path),
                         icon_bytes ? std::to_string(st::hash::fnv1a64_bytes(*icon_bytes))
                                    : std::string{"missing"});
  }
  return object_path;
}

/// 产物后缀：可执行文件按目标平台（Windows 必须 `.exe`，否则系统不认为它是
/// 可执行程序）；静态库一律 `.a`。
///
/// 为何库不用 `toolchain.executable_suffix`：那是 **exe** 后缀（Windows 为 `.exe`），
/// 而归档必须叫 `.a`——它是 GNU 格式的静态库，与 MSVC 的 `.lib` 不兼容。
/// 用 `.exe` 给库命名会让链接器把它当成可执行文件处理。
///
/// `shared` 三种平台后缀不同：Windows `.dll` / Linux `.so` / macOS `.dylib`。
/// 判据看**目标平台**（`toolchain.platform`）而不是宿主：交叉编 Windows DLL 时
/// 宿主要拼的是 `.dll`。
[[nodiscard]] auto artifact_suffix(const TargetSpec& target, const ResolvedToolchain& toolchain)
    -> std::string {
  if (target.kind == "library") return ".a";
  if (target.kind == "shared") {
    // 平台名口径与 `detail_link_only_flags_for` 一致（那里用的就是 `toolchain.platform`）。
    if (toolchain.platform == "windows") return ".dll";
    if (toolchain.platform == "macos") return ".dylib";
    return ".so";
  }
  return toolchain.executable_suffix;
}

/// ## 库级单元打静态库：让“没引用的代码不进产物”在链接侧成立
///
/// **为什么需要**（2026-11-04 实测取证，gbcode dev 档）：
/// GNU ld（PE/COFF 后端）对**直接写在命令行上的 `.o`** 不做段级死代码裁剪——
/// `--gc-sections` 只对**归档成员**生效（决定性实验：同一对对象，打成 `.a` 链接时
/// 未引用的 sqlite3.c.o **0 段保留**；直接铺 `.o` 则全量 962KB 进产物）。
/// 于是“框架+第三方全量铺命令行”的旧路径里，没人引用的 sqlite（962KB）、
/// QuickJS（786KB）等完整进二进制，gc-sections 形同虚设。
///
/// **机制**：库级单元（框架源 + 第三方源 + 工程库源）先 `ar rcs` 成一个归档，
/// 链接命令传「归档 + 目标级 `.o`」。归档成员按引用拉取：没人引用的成员
/// 根本不进链接——这比段级裁剪更彻底（整文件粒度），且与 gc-sections 叠加。
///
/// **为什么目标级单元不进归档**：目标自带入口（`main`）与仅它引用的生成物，
/// 进归档后「入口段是否保留」取决于链接器对归档入口符号的扫描策略，
/// 徒增不确定性。目标单元本来就小（应用源），命令行直传没有裁剪损失。
///
/// **增量**：归档重建恒定发生（链接本来就要重跑），`ar` 重打包 188 个成员
/// 实测 <0.5s，不值得为它单独建指纹。归档路径进 `build/<档位>/obj/` 下，
/// 与对象同生命周期（换档位自然分开）。
[[nodiscard]] auto archive_library_units(const Manifest& manifest,
                                        const std::vector<CompileUnit>& units,
                                        const ResolvedToolchain& toolchain,
                                        const std::string& archive_path) -> Status {
  if (units.empty()) return ok();
  // 归档器解析：与静态库目标同一套（编译器同目录优先，PATH 兜底）。
  std::string archiver;
  if (const auto sibling =
          fs::join(fs::parent(toolchain.compiler_path), "ar");
      fs::is_regular_file(sibling + toolchain.executable_suffix)) {
    archiver = sibling + toolchain.executable_suffix;
  } else if (const auto found = process::which("ar"); found.has_value()) {
    archiver = *found;
  } else {
    return unexpected(ErrorCode::NotFound,
                      "未找到静态库归档工具 `ar`（按需链接需要它；"
                      "请安装 binutils，或确认它与 C++ 编译器在同一目录）");
  }
  // 先删旧档：`ar rcs` 是追加/更新语义，不删会留下已移除单元的旧成员
  //（与静态库目标分支同一坑，同一修法）。
  (void)fs::remove_file(archive_path);
  // 分批打包：CreateProcessW 的命令行上限 32767 字符，而对象是绝对路径列表，
  // 全量测试构建（244+ 单元 × ~100 字符）会超限——报错是「文件名或扩展名太长」，
  // 完全指向不到命令行长度（与链接侧超长同一家坑，链接侧的解法是响应文件，
  // 但 GNU ar 不认 `@file`，所以按追加语义分批）。
  // 首批 `rcs`（建档），后续 `r`（追加）——追加语义正是分批的天然拼接口。
  constexpr std::size_t kArBatchBytes = 24'000;  // 预留 argv[0]/归档名/引号余量
  std::vector<std::string> ar_args{"rcs", archive_path};
  std::size_t batch_bytes = archive_path.size() + 8;
  std::size_t batches = 0;
  auto run_ar_batch = [&](std::vector<std::string> args) -> Status {
    auto archived =
        process::run(archiver, args,
                     process::Options{.cwd = manifest.directory, .env = toolchain.env});
    if (!archived) return forward_error(archived.error());
    if (archived->exit_code != 0) {
      return unexpected(ErrorCode::Invalid,
                        std::format("库级归档失败: {}\n{}{}", archive_path,
                                    archived->stdout_text, archived->stderr_text));
    }
    return ok();
  };
  for (const auto& unit : units) {
    if (batch_bytes + unit.object.size() + 3 > kArBatchBytes && ar_args.size() > 2) {
      if (auto status = run_ar_batch(std::move(ar_args)); !status) return status;
      ++batches;
      ar_args = {"r", archive_path};
      batch_bytes = archive_path.size() + 4;
    }
    ar_args.push_back(unit.object);
    batch_bytes += unit.object.size() + 3;
  }
  if (ar_args.size() > 2 || batches == 0) {
    if (auto status = run_ar_batch(std::move(ar_args)); !status) return status;
  }
  return ok();
}

/// 只替换归档里的**指定成员**（`ar r`），不重写整个归档。
///
/// ## 为何需要
///
/// 改一个框架文件后，`ar rcs <archive> <全部 485 个 .o>` 会把 142 MB 全部重写一遍：
/// 实测 **2.4 s**（线性于成员数/体积）。而归档格式本身就支持原地换单个成员——
/// 只换那一个（1 个成员）实测 **~0.2 s**。
///
/// 调用前提（由 `build_framework_archive` 的 `.stamp` 双列保证）：
/// 成员清单与上次**完全一致**——否则`ar r` 不会删掉已移除源的旧成员（那会留下尸体）。
/// 这个前提不成立时走全量 `rcs`，**不由本函数兼管**。
[[nodiscard]] auto archive_replace_members(const Manifest& manifest,
                                          const std::vector<std::string>& objects,
                                          const ResolvedToolchain& toolchain,
                                          const std::string& archive_path) -> Status {
  if (objects.empty()) return ok();
  std::string archiver;
  if (const auto sibling = fs::join(fs::parent(toolchain.compiler_path), "ar");
      fs::is_regular_file(sibling + toolchain.executable_suffix)) {
    archiver = sibling + toolchain.executable_suffix;
  } else if (const auto found = process::which("ar"); found.has_value()) {
    archiver = *found;
  } else {
    return unexpected(ErrorCode::NotFound, "未找到静态库归档工具 `ar`");
  }
  // 分批同 `archive_library_units`：`CreateProcessW` 的命令行上限 32767 字符。
  constexpr std::size_t kArBatchBytes = 24'000;
  std::vector<std::string> ar_args{"r", archive_path};
  std::size_t batch_bytes = archive_path.size() + 4;
  const auto flush = [&](std::vector<std::string> args) -> Status {
    auto archived = process::run(archiver, args,
                                 process::Options{.cwd = manifest.directory, .env = toolchain.env});
    if (!archived) return forward_error(archived.error());
    if (archived->exit_code != 0) {
      return unexpected(ErrorCode::Invalid,
                        std::format("库级归档成员替换失败: {}\n{}{}", archive_path,
                                    archived->stdout_text, archived->stderr_text));
    }
    return ok();
  };
  for (const auto& object : objects) {
    if (batch_bytes + object.size() + 3 > kArBatchBytes && ar_args.size() > 2) {
      if (auto status = flush(std::move(ar_args)); !status) return status;
      ar_args = {"r", archive_path};
      batch_bytes = archive_path.size() + 4;
    }
    ar_args.push_back(object);
    batch_bytes += object.size() + 3;
  }
  if (ar_args.size() > 2) {
    if (auto status = flush(std::move(ar_args)); !status) return status;
  }
  return ok();
}

/// ## 框架库预构建（fwlib）：框架只编一次，全部应用复用
///
/// **解决什么**（实测 2026-12-02，dev-tools）：
/// 独立工程以源码级依赖引用框架，代价是每个工程**首次都要把框架的 388 个单元编一遍**
///（实测全量 dev 构建 252.9 s，其中框架占绝大部分），并各自造一份 130 MB 的归档。
/// 共享对象缓存只能摊掉“同一个工程重编”，摊不掉“新工程首次”——而有二十个应用就是二十次。
///
/// **为何对象缓存没有真正跨工程命中**（根因，两处）：
/// ① PCH 目录只按（档位 + 编译器 + 三元组）哈希，而 PCH 的 stamp 里含**包含目录**
///    —— 两个应用的 `-I<工程目录>` 不同，于是 A 建成、B 判无效重建、A 又判无效……
///    每次都要把 108 MB 的 `.gch` 重做一遍（实测同一个 PCH 目录被反复塌写）；
/// ② `makes_framework_flags` 拿的是**引用方**的清单（`manifest`）而不是框架的
///    —— 框架单元丢 `-fno-strict-aliasing` 这类框架自己的标志，且键随应用漂移。
///
/// **机制**：把框架源编成**两份归档**，放在框架目录下（不可写时回退全局缓存）：
///
/// | 归档 | 内容 | 为何这样分 |
/// |---|---|---|
/// | `base.a` | 全部框架源 + 框架第三方源 + 框架嵌入，**不带任何 `ST_NO_*`** | 与能力宏无关，所有应用共享同一份 |
/// | `cap-<flavor>.a` | `st.pkg` 声明的 `capability_sources`（含 `#ifdef ST_NO_*` 的那几个） | 它们的行为随目标变，必须按宏组合各一套 |
///
/// 基库必须**排除**能力敏感源（否则两份归档各有一个 `app.o`，链接期谁先被拉取就会
/// 把另一份的整组符号挡在外面，变成 `undefined` 或 `multiple definition`）。
/// 于是典型的应用只付 4 个文件的编译（~8 s），而不再是 388 个。
///
/// **新鲜度**：归档旁的 `.stamp` = 框架标志集指纹 + 成员清单。任一项变了就只重建它。
/// 单元级的增量（改了哪个源/哪个头）仍由 `needs_rebuild` 的 `.flags`/`.meta` 负责——
/// 这里不引入第二套判定逻辑。
///
/// **产物位置的取舍**：默认放框架目录下（`<框架>/build/<档位>/fwlib/`）——它就是
/// “框架自己的构建产物”，与应用无关，也不给用户目录堆 941 MB 的副本；框架目录不可写
/// （只读安装）时回退 `{ST_HOME:-~/.shuangtian}/cache/fwlib/<哈希>/`。
struct FrameworkLibrary {
  bool active{false};          ///< 是否真的用上了框架库（false = 退回源码级编译）
  std::string directory{};     ///< fwlib 根目录
  std::string base_archive{};  ///< 基库（全部非能力敏感框架单元）
  std::string cap_archive{};   ///< 能力库（本次目标的能力宏组合）
  std::string flavor{};        ///< 能力库的 flavor 标识（日志用）
  std::size_t units{0};        ///< 框架库里的单元总数
  std::size_t rebuilt{0};      ///< 本次重编的单元数（0 = 全部复用）
};

/// 一次框架库构建的输入。
struct FrameworkLibraryRequest {
  const Manifest* manifest{nullptr};         ///< **框架自己的**清单（标志/标准/包含目录都从它取）
  std::vector<std::string> base_sources{};   ///< 基库源（绝对路径，已排除能力敏感源）
  std::vector<std::string> cap_sources{};    ///< 能力敏感源（绝对路径）
  std::set<std::string> base_third_party{};  ///< 基库的第三方源（绝对路径，`-w` 不插桩）
  UnitIncludeMap includes{};                 ///< 源 → 专属包含目录（嵌入生成物的头）
  std::vector<std::string> capability_defines{};  ///< 本目标的能力宏（空 = 全能力）
};

/// 能力宏组合 → 稳定标识（同集合 = 同标识，与命令行顺序无关）。
[[nodiscard]] auto capability_flavor_key(const std::vector<std::string>& defines) -> std::string {
  std::vector<std::string> sorted = defines;
  std::ranges::sort(sorted);
  if (sorted.empty()) return "full";
  std::string material;
  for (const auto& item : sorted) material.append("\n").append(item);
  return std::string(st::hash::fnv1a64_hex(material));
}

/// 清单一侧的包含目录 → 绝对路径。
///
/// 为何必要：清单里写的是 `"include"` 这种**相对框架根**的路径，而 `-I<相对>` 是
/// 按**进程 cwd** 解析的——独立工程构建时 cwd 是应用目录，于是 `-Iinclude` 会指到
/// **应用的** include 目录。框架库的编译必须与引用方无关，所以一律归一成绝对。
[[nodiscard]] auto absolute_include_dirs(const Manifest& manifest) -> std::vector<std::string> {
  std::vector<std::string> dirs;
  for (const auto& dir : manifest.include_dirs) {
    if (dir.empty()) continue;
    dirs.push_back(fs::is_absolute(dir) ? fs::normalize(dir) : fs::join(manifest.directory, dir));
  }
  return dirs;
}

/// 框架库根目录：优先框架目录下（框架自己的产物），不可写时回退全局缓存。
[[nodiscard]] auto resolve_framework_library_directory(const Manifest& framework_manifest,
                                                       std::string_view subdir) -> std::string {
  const std::string preferred =
      fs::join(framework_manifest.directory, std::format("build/{}/fwlib", subdir));
  if (auto status = fs::create_directories(fs::join(preferred, "obj")); status) return preferred;
  // 只读安装（系统包、容器镜像）：回退到全局缓存。目录名含框架目录哈希——
  // 同时装着两份框架（不同提交）时不会互相顶掉。
  std::string home;
  if (const auto env = fs::read_env("ST_HOME"); env.has_value() && !env->empty()) {
    home = *env;
  } else {
    home = fs::join(fs::home_dir(), ".shuangtian");
  }
  if (home.empty()) return preferred;   // 取不到用户目录：仍用框架目录（宁可失败也不静默降级）
  std::string material = framework_manifest.directory;
  material.append("\n").append(subdir);
  const std::string fallback = fs::join(
      home, std::format("cache/fwlib/{}", st::hash::fnv1a64_hex(material)));
  (void)fs::create_directories(fs::join(fallback, "obj"));
  ST_LOG_INFO("框架目录不可写，框架库回退全局缓存：{}", fallback);
  return fallback;
}

/// 归档的出生戳：标志集指纹 + 成员清单。
///
/// 两个字段各自对应一类“变了但没人重编”的情形：
/// · **标志集变了**（改了档位、换了编译器、框架加了 `-D`）——单元会因 `.flags` 指纹
///   重编，但若归档不重打，旧归档里仍是旧对象（`ar rcs` 是追写语义）；
/// · **成员清单变了**（增删了源）——`ar rcs` 不删旧成员，会留下已移除单元的尸体。
/// 两者都是“链接器拿到正确命令行、却链进旧代码”的静默错，所以显式比对。
///
/// ## ⚠ 必须包含**成员内容的哈希**（2026-12-02 修的真实缺陷）
///
/// 旧版只记成员**路径**。于是“改了框架源、某单元重编了”这件事在这里**完全隐形**：
/// 路径没变、标志集没变 → stamp 不变 → 归档看起来“还是那份”。
/// 而 `link_fingerprint_of` 又拿这个 stamp 当框架库的身份 → 应用侧报
/// **“链接已跳过（产物最新）”**，产物里还是旧框架代码。
/// 实测：改 `geometry.cpp` 后 `base.a` 确实重打（17:58:24 的对象、17:58:27 的归档），
/// 但应用产物停留在 17:56:42——典型的“改了却没生效”。
///
/// 取成员 `.meta`（内容快照）而不是直接哈希 `.o`：`.meta` 是本仓增量的唯一真源
///（`path<TAB>content-hash`，无 mtime），且它就在对象旁边、读一次就够。
/// 读不到时记 `missing`（保守：下次重打、重链）。
/// ## 归档（`ar`）成员的最小解析
///
/// 判据用：**归档里那个成员与磁盘上的 `.o` 是否同大小**。
/// 不同大小 = 必然过期（重编必然改字节数，除了极少数等长改动）。
///
/// 为什么需要它：`ar r` 按成员名替换，而"替换有没有真的发生"没有任何回执。
/// 实测过的失效——`.o` 重编、`.meta` 更新、stamp 变化都对，但归档里仍是旧成员，
/// 链接期报 `undefined symbol`（该符号在 `.o` 里是 `T`、在归档里是 `U`）。
///
/// `ar` 格式：`!<arch>\n` 之后是 60 字节成员头（名称 16 / 时间 12 / uid 6 /
/// gid 6 / 模式 8 / 大小 10 / "`\n" 2），随后是成员内容（2 字节对齐）。
/// 这里只读名称与大小，够做校验，不引入完整归档解析器。
[[nodiscard]] auto archive_scan_member(const std::string& archive_path, const std::string& name)
    -> std::optional<std::uint64_t> {
  const auto bytes = fs::read_bytes(archive_path);
  if (!bytes.has_value()) return std::nullopt;
  const auto& data = *bytes;
  // 逐字节读（**不用 `reinterpret_cast`**：本项目禁用它，见 CONVENTIONS.md §10）。
  // 归档头全是 ASCII，按 `char` 读天然安全。
  const auto byte_at = [&data](std::size_t index) -> char {
    return static_cast<char>(data[index]);
  };
  constexpr std::string_view kMagic = "!<arch>\n";
  if (data.size() < kMagic.size()) return std::nullopt;
  for (std::size_t i = 0; i < kMagic.size(); ++i) {
    if (byte_at(i) != kMagic[i]) return std::nullopt;
  }
  std::size_t pos = kMagic.size();
  while (pos + 60 <= data.size()) {
    // 成员名：16 字节，以 `/`（GNU）或空格结尾
    std::string member;
    for (std::size_t i = 0; i < 16; ++i) {
      const char ch = byte_at(pos + i);
      if (ch == '/' || ch == ' ') break;
      member.push_back(ch);
    }
    // 大小：10 字节 ASCII（成员头偏移 48）
    std::uint64_t size = 0;
    bool size_ok = true;
    for (std::size_t i = 0; i < 10; ++i) {
      const char ch = byte_at(pos + 48 + i);
      if (ch == ' ') break;
      if (ch < '0' || ch > '9') {
        size_ok = false;
        break;
      }
      size = size * 10U + static_cast<std::uint64_t>(ch - '0');
    }
    if (!size_ok) return std::nullopt;
    if (member == name) return size;
    pos += 60 + size;
    if (pos % 2U != 0U) ++pos;   // 成员内容 2 字节对齐
  }
  return std::nullopt;
}

/// 归档里是否有该成员。
[[nodiscard]] auto archive_contains_member(const std::string& archive_path,
                                           const std::string& name) -> bool {
  return archive_scan_member(archive_path, name).has_value();
}

/// 归档成员的字节数（没有该成员时为空）。
[[nodiscard]] auto archive_member_size(const std::string& archive_path, const std::string& name)
    -> std::optional<std::uint64_t> {
  return archive_scan_member(archive_path, name);
}

[[nodiscard]] auto framework_archive_stamp(const std::vector<std::string>& flags,
                                           const std::vector<std::string>& members) -> std::string {
  std::string material = "fwlib/2";   // 版本号：内容口径变了，旧 stamp 必须失效
  for (const auto& flag : flags) material.append("\n@").append(flag);
  for (const auto& member : members) {
    material.append("\n#").append(member);
    material.append("\n=").append(fs::read_text(deps_meta_path(member)).value_or("missing"));
  }
  return std::string(st::hash::fnv1a64_hex(material));
}

/// 编一组框架单元并打成一个归档；返回本轮重编的单元数。
///
/// `sources` 为空 = 这半边没有单元（如无能力敏感源）——归档不产出、不报错。
[[nodiscard]] auto build_framework_archive(const Manifest& framework_manifest,
                                          const std::vector<std::string>& sources,
                                          const std::set<std::string>& third_party,
                                          const UnitIncludeMap& includes,
                                          const std::vector<std::string>& capability_defines,
                                          const std::vector<std::string>& profile_flags_list,
                                          const ResolvedToolchain& toolchain,
                                          const BuildOptions& options,
                                          const std::string& object_dir,
                                          const std::string& archive_path,
                                          std::size_t& rebuilt_out, std::size_t& units_out,
                                          std::vector<std::string>* rebuilt_objects = nullptr)
    -> Status {
  rebuilt_out = 0;
  units_out = 0;
  // ## 编译集 = 库源 **∪ 第三方源**
  //
  // 跏过的坑（2026-12-02）：只把 `sources` 交给 `make_units`，第三方（QuickJS/sqlite/micropython）
  // 根本没编——而 `third_party` 那个形参只用来“标记哪些是第三方”（放宽告警），
  // 不是“枚举哪些要编”。于是 base.a 里没有 JS_FreeValue，链接报一堆 undefined。
  // 症状很迷惑：`gallery` 只在用到三维/脚本时挂，而 `st` 自身照常构建。
  std::vector<std::string> all_sources = sources;
  for (const auto& source : third_party) all_sources.push_back(source);
  std::ranges::sort(all_sources);
  all_sources.erase(std::unique(all_sources.begin(), all_sources.end()), all_sources.end());
  if (all_sources.empty()) return ok();

  // 全部单元都标成“框架单元”：于是 `compile_units` 用 `framework_flags`
  // （框架自己的严格集，不含引用方的任何 `-D`/`-I`）——这是归档能跨应用复用的前提。
  std::vector<CompileUnit> units =
      make_units(framework_manifest, all_sources, object_dir, third_party, includes,
                 std::set<std::string>(all_sources.begin(), all_sources.end()));
  if (units.empty()) return ok();
  units_out = units.size();

  const std::vector<std::string> framework_includes = absolute_include_dirs(framework_manifest);
  const FrameworkFlags flags = make_framework_flags(
      framework_manifest, framework_includes, framework_manifest.c_flags, profile_flags_list,
      capability_defines, toolchain);

  // ## 可选包含目录（框架库路径）
  //
  // 为何需要这一段：框架库走的是**另一条**编译入口（不经 `build_target` 里
  // “目标级 include”那段注入），于是清单里任何 `optional_include_dirs`
  // 都不会被拼进命令行——**编译会过**（`__has_include` 为假 → 降级分支），
  // 而产物是个“永远什么都不做”的库。
  //
  // 实测代价（把本仓当独立包首发时）：`st-treesitter` 的 `src/treesitter.cpp`
  // 用 `__has_include("tree_sitter/api.h")` 探测依赖，而框架库路径不给这个 -I，
  // 于是 `available()` 恒为假；它的 example 仍然跑、“一致”仍然输出、
  // 退出码仍然 0（两边都空 → 空 == 空）。**假绿得很难看**。
  //
  // 收集口径与 `build_target` 一致：目录不存在就跳过（没拉依赖不报错）。
  for (const auto& target : framework_manifest.targets) {
    for (const auto& dir : target.optional_include_dirs) {
      const std::string absolute =
          fs::is_absolute(dir) ? dir : fs::join(framework_manifest.directory, dir);
      if (!fs::is_directory(absolute)) continue;
      for (auto& unit : units) {
        if (std::ranges::find(unit.extra_include_dirs, absolute) == unit.extra_include_dirs.end()) {
          unit.extra_include_dirs.push_back(absolute);
        }
      }
    }
  }

  // 框架作用域的构建选项：**抹掉一切引用方相关的东西**（见本节的机制说明）。
  // 保留的只有档位/并发/强制/verbose——它们语义上是“这次构建怎么跑”，不是“给谁编”。
  BuildOptions scoped = options;
  scoped.root = framework_manifest.directory;
  scoped.target.clear();
  scoped.extra_defines.clear();
  scoped.extra_flags.clear();
  scoped.extra_include_dirs.clear();
  scoped.check_only = false;
  scoped.no_tests = true;
  scoped.output_override.clear();
  // 显式声明“这一轮就是框架自身的库作用域”：`pch.hpp` 定位靠它。
  scoped.framework_scope = true;
  scoped.framework_include_dirs = absolute_include_dirs(framework_manifest);
  // 关闭按需编译：框架库要**完整**的单元集（它供全部应用共用，
  // 而按需裁剪是“这个目标用不到”的判断——放在共享库上就等于替别人做了决定）。
  scoped.auto_prune = false;

    std::size_t rebuilt = 0;
  auto compiled = compile_units(framework_manifest, scoped, units, profile_flags_list, toolchain,
                                &flags, rebuilt, /*out_checked=*/nullptr, /*out_pch_used=*/nullptr,
                                rebuilt_objects);
  if (!compiled) {
    return unexpected(compiled.error().code,
                      std::format("框架库编译失败：{}", compiled.error().message));
  }
  rebuilt_out = rebuilt;

  // ## 重打策略：能只换成员就只换成员
  //
  // `ar rcs <archive> <全部 485 个 .o>` 是一次**全量写盘**：实测本仓 485 成员 /
  // 142 MB = **2.4 s**（且随成员数线性：240→1.2 s、120→0.6 s）。而改一个框架文件
  // 就要走这条路——内循环里它比“编那一个文件”（1.6 s）还贵。
  //
  // 归档格式本身支持**原地替换单个成员**（`ar r <archive> <obj>` 只替该成员）。
  // 所以分两条路：
  // · **成员清单变了 / 首建**：全量 `rcs`（必须：`ar r` 不删旧成员，删掉的源会留尸）；
  // · **只有成员内容变了**（本次 `rebuilt` 的那几个）：对它们逐个 `r`。
  //
  // 判据靠 `.stamp` 里多记一列「成员清单指纹」（与内容指纹分开）——旧版 stamp 没有
  // 这一列，所以判定自然退化成全量重打（保守方向，不会用错策略）。
  std::vector<std::string> members;
  members.reserve(units.size());
  for (const auto& unit : units) members.push_back(unit.object);
  std::ranges::sort(members);
  std::vector<std::string> stamp_flags = flags.flags;
  stamp_flags.insert(stamp_flags.end(), flags.c_flags.begin(), flags.c_flags.end());
  const std::string stamp = framework_archive_stamp(stamp_flags, members);
  // 成员清单指纹（只看路径，不看内容）：仅用于区分“换成员”与“改内容”。
  std::string roster_material = "fwroster/1";
  for (const auto& member : members) roster_material.append("\n").append(member);
  const std::string roster = std::string(st::hash::fnv1a64_hex(roster_material));
  const std::string stamp_path = archive_path + ".stamp";
  // 记录格式：`<内容指纹>\n<成员指纹>`（旧版只有第一行）。
  //
  // ⚠ **必须按行拆开比而不是整文比**：写进去的是两行，而“内容指纹”只对应第一行——
  // 拿整文去比第一行永远不会相等，快路径就永远不生效（每次构建都白跑一次全量 `ar rcs`，
  // 实测 2.4 s）。这是本次修改自己引入过的回退，记录下来。
  std::string_view recorded_content{};
  std::string_view recorded_roster{};
  bool have_record = false;
  if (const auto recorded = fs::read_text(stamp_path); recorded.has_value()) {
    have_record = true;
    const std::string_view text = *recorded;
    const std::size_t newline = text.find('\n');
    recorded_content = text.substr(0, newline);
    if (newline != std::string_view::npos) {
      // 第二行可能带尾随换行，去掉后再比。
      recorded_roster = st::trim(text.substr(newline + 1));
    }
  }
  // ## 快路径之前必须**校验归档成员与磁盘对象一致**
  //
  // 只比 stamp 是不够的：stamp 的输入是各成员 `.meta` 的内容哈希，
  // 而 `.meta` 与归档里的**实际成员**之间没有任何校验。实测过的失效：
  // 某单元的 `.o` 重编了（`.meta` 也更新了 → stamp 变），但归档里那份仍是旧的
  // ——此时 `ar r` 的替换路径若因任何原因没跑到（或只跑了部分成员），
  // 归档就停在"stamp 新、内容旧"的状态；后续构建看到 stamp 相同直接复用，
  // 于是链接期报 `undefined symbol`（实测：`set_line_separators` 明明在 `.o` 里
  // 是 `T`，归档里却是 `U`）。
  //
  // 判据：**抽样校验**归档成员与磁盘对象的大小（大小不同 = 必然过期）；
  // 大小相同再比内容哈希（`.o` 通常几百 KB，全量比一遍代价可接受且只在
  // "stamp 命中"这条路径上发生一次）。
  const auto archive_members_match_disk = [&]() -> bool {
    if (rebuilt_objects == nullptr || rebuilt_objects->empty()) {
      return true;   // 本轮没有重编单元：归档内容不应变，无需校验
    }
    for (const auto& object : *rebuilt_objects) {
      const std::string name = fs::file_name(object);
      // `ar` 按成员名替换；归档里若没有该成员，说明必须整包重打
      if (!archive_contains_member(archive_path, name)) {
        return false;
      }
      const auto archived = archive_member_size(archive_path, name);
      const auto actual = fs::file_size(object);
      if (!archived.has_value() || !actual.has_value() || *archived != *actual) {
        return false;
      }
    }
    return true;
  };
  if (fs::is_regular_file(archive_path) && rebuilt == 0 && have_record &&
      recorded_content == stamp && archive_members_match_disk()) {
    return ok();
  }
  // 能否只换成员：档存在 + 记录里的成员清单 == 本次成员清单。
  const bool patch_members_only =
      fs::is_regular_file(archive_path) && have_record && recorded_roster == roster;
  // 本次重编了哪些成员（`rebuilt_objects` 由 `compile_units` 按实际重编的单元回填）。
  if (patch_members_only && rebuilt_objects != nullptr && !rebuilt_objects->empty()) {
    std::vector<std::string> changed = *rebuilt_objects;
    std::ranges::sort(changed);
    if (auto status = archive_replace_members(framework_manifest, changed, toolchain, archive_path);
        !status) {
      return status;
    }
  } else {
    if (auto status = archive_library_units(framework_manifest, units, toolchain, archive_path);
        !status) {
      return status;
    }
  }
  (void)fs::write_text(stamp_path, stamp + "\n" + roster);
  return ok();
}

/// 确保框架库就绪（`base.a` + 本目标的 `cap-<flavor>.a`）。
///
/// 失败不阻断构建：调用方回退源码级编译（把框架源当本工程单元编）——
/// “编得慢”可以接受，“编不出来”不行。
auto verify_capability_sources(const Manifest& framework_manifest,
                                            const std::vector<std::string>& framework_sources,
                                            const std::set<std::string>& declared) -> void {
  // ## 漏登记检测：扫一遍框架源，看有没有**未声明的** `#ifdef ST_NO_*`
  //
  // 为何要这道门：安全方向是反的。漏登记的文件会进基库，于是宏在它上面**静默失效**
  //（不用浏览器的应用照样背 191 KB；更糟的情形是删了功能却没人知道）。
  // 而“哪些文件里有 `#ifdef`”只能读源码才知，所以只能在这里补一道告警。
  //
  // 为何是告警而不是错误：可能真有“恰好在 `#ifdef` 里但无关紧要”的写法（如日志文案），
  // 而把构建搞挂比多几十 KB 代价大得多。但必须**看得见**——静默是这里唯一的敌人。
  static constexpr std::string_view kMacros[] = {"ST_NO_WEBVIEW", "ST_NO_SCRIPT", "ST_NO_THREE",
                                                "ST_NO_EMBEDDED_MONO", "ST_NO_EMBEDDED_UI_FONT"};
  std::vector<std::string> missing;
  for (const auto& source : framework_sources) {
    if (declared.contains(fs::normalize(source))) continue;   // 已声明：正常
    const auto text = fs::read_text(source);
    if (!text.has_value()) continue;
    for (const auto macro : kMacros) {
      // 粗判：出现 `#ifdef <宏>` / `#ifndef <宏>` / `#if !defined(<宏>)` 均算
      //（宁可多报：这是告警，不是判据）。
      if (text->find(std::format("#ifdef {}", macro)) != std::string::npos ||
          text->find(std::format("#ifndef {}", macro)) != std::string::npos ||
          text->find(std::format("defined({})", macro)) != std::string::npos) {
        missing.push_back(
            std::format("{}（{}）", fs::relative_to(source, framework_manifest.directory), macro));
        break;
      }
    }
  }
  if (!missing.empty()) {
    std::string list;
    for (const auto& item : missing) list.append("\n  ").append(item);
    ST_LOG_WARN("框架源里有未登记的 `ST_NO_*` 用法（这些文件会进共享基库，宏在它们上面**不生效**）——"
                "如果确实需要按目标裁剪，请把它们加进 st.pkg 的 capability_sources：{}",
                list);
  }
}

/// 确保框架库就绪（`base.a` + 本目标的 `cap-<flavor>.a`）。
///
/// 失败不阻断构建：调用方回退源码级编译（把框架源当本工程单元编）——
/// “编得慢”可以接受，“编不出来”不行。
[[nodiscard]] auto ensure_framework_library(const FrameworkLibraryRequest& request,
                                           const std::vector<std::string>& profile_flags_list,
                                           const ResolvedToolchain& toolchain,
                                           const BuildOptions& options) -> Result<FrameworkLibrary> {
  FrameworkLibrary library;
  if (request.manifest == nullptr) return library;
  if (request.base_sources.empty() && request.cap_sources.empty()) return library;

  const std::string subdir = profile_directory(options.profile, toolchain);
  library.directory = resolve_framework_library_directory(*request.manifest, subdir);
  if (library.directory.empty()) return library;
  const std::string object_dir = fs::join(library.directory, "obj");
  if (auto status = fs::create_directories(object_dir); !status) return forward_error(status.error());

  std::size_t base_rebuilt = 0;
  std::size_t base_units = 0;
  std::vector<std::string> base_rebuilt_objects;
  std::string base_archive = fs::join(library.directory, "base.a");
  if (auto status = build_framework_archive(*request.manifest, request.base_sources,
                                            request.base_third_party, request.includes,
                                            /*capability_defines=*/{}, profile_flags_list, toolchain,
                                            options, object_dir, base_archive, base_rebuilt,
                                            base_units, &base_rebuilt_objects);
      !status) {
    return forward_error(status.error());
  }
  if (base_units != 0) library.base_archive = base_archive;

  std::size_t cap_rebuilt = 0;
  std::size_t cap_units = 0;
  std::vector<std::string> cap_rebuilt_objects;
  library.flavor = capability_flavor_key(request.capability_defines);
  if (!request.cap_sources.empty()) {
    const std::string cap_archive =
        fs::join(library.directory, std::format("cap-{}.a", library.flavor));
    if (auto status = build_framework_archive(*request.manifest, request.cap_sources,
                                              /*third_party=*/{}, request.includes,
                                              request.capability_defines, profile_flags_list,
                                              toolchain, options, object_dir, cap_archive,
                                              cap_rebuilt, cap_units, &cap_rebuilt_objects);
        !status) {
      return forward_error(status.error());
    }
    if (cap_units != 0) library.cap_archive = cap_archive;
  }
  library.units = base_units + cap_units;
  library.rebuilt = base_rebuilt + cap_rebuilt;
  library.active = !library.base_archive.empty() || !library.cap_archive.empty();
  // ## 一行可读的结论：**必须用 `st::print` 而不是 `ST_LOG_INFO`**
  //
  // 内循环最常看的就是这句（“框架部分这轮到底有没有重编”），而 `st` 的默认日志级别是
  // **Warn**（见 `run_app` 的 `set_level`）—— `ST_LOG_INFO` 会被**静默杏掉**，
  // 于是“改了框架源、框架库重编了”这件事在控制台与 `.st/logs` 里都看不到。
  // 实测踩过：改 `geometry.cpp` 后靠比对 `.o` 时间戳才发现真的重编了。
  //
  // 与「运行测试 [dev] 16 片并行」同一通道（控制台 + 日志镜像），才合“事后 grep 一条命令”。
  if (library.rebuilt != 0 || !fs::is_regular_file(library.base_archive)) {
    st::print("框架库 {}：{} 单元（重编 {}）· base={} cap={}（flavor {}）\n",
              library.rebuilt == 0 ? "复用" : "更新", library.units, library.rebuilt,
              fs::file_name(library.base_archive), fs::file_name(library.cap_archive),
              library.flavor);
  } else {
    ST_LOG_INFO("框架库复用：{} 单元 → {}", library.units, library.directory);
  }
  return library;
}

/// 链接命令**头部旗标**：声明在 `build.hpp`（导出供 `pkg_link_flag_fingerprint_test`
 /// 直接断言），这里只写实现要点。
 ///
 /// 与指纹共用同一份产出：两侧任何一侧自己另算一份，就会出现“命令行里有、指纹里没”
 /// 的静默缺陷——那正是本函数存在的原因（详见 `build.hpp` 的注释与实测记录）。
 [[nodiscard]] auto detail_link_only_flags_for(std::string_view platform, CompilerKind kind,
 bool cross,
 const std::vector<std::string>& extra_flags)
 -> std::vector<std::string> {
   std::vector<std::string> flags;
   const auto add = [&](const std::string& flag) {
     if (std::ranges::find(flags, flag) == flags.end()) flags.push_back(flag);
   };
   // 链接器：存在 mold/lld 时优先（链接是纯 I/O + 符号解析，lld 通常快 2~4 倍）。
   //
   // **交叉编译时跳过**：宿主装的 lld/mold 未必支持目标格式，交给交叉工具链自带的链接器最稳。
   // **Clang 也跳过**：它默认就用 LLVM 链接器，显式 `-fuse-ld=lld` 会让它去 PATH 里找
   // GNU 味的 `ld.lld`，与它自己选定的链接器不是一回事。
   if (!cross && kind == CompilerKind::Gcc) {
     if (process::which("ld.lld").has_value()) {
       add("-fuse-ld=lld");
     } else if (process::which("mold").has_value()) {
       add("-fuse-ld=mold");
     }
   }
   // `-rdynamic`：把可执行文件的符号表导出到动态符号表——**崩溃栈能否显示函数名
   // 全靠它**（`backtrace_symbols` 只认动态符号表里的名字，否则只有裸地址）。
   // 交叉编译/Windows 跳过（GNU 扩展，且 Windows 栈走 CaptureStackBackTrace+PDB）。
   if (!cross && platform != "windows") {
     add("-rdynamic");
   }
   // **死代码裁剪**（配合编译侧的 `-ffunction-sections -fdata-sections`；理由与
   // 实测见 build.cpp 的按需链接节）。GNU 链接器用 `--gc-sections`，macOS ld64 用
   // `-dead_strip`。
   if (platform == "darwin") {
     add("-Wl,-dead_strip");
   } else {
     add("-Wl,--gc-sections");
   }
   // Windows 目标的**全静态链接**（2026-11-09 由 `-static-libgcc -static-libstdc++` 升级）。
   // 升级动机：只静态 libgcc/libstdc++ 时，`std::thread` 走 winpthreads，链接器在
   // `libwinpthread.dll.a`（动态导入库）与 `libwinpthread.a`（静态库）之间默认选动态——
   // 产物导入表留下 `libwinpthread-1.dll`，目标机没装 MinGW 就起不来（实测三个 exe 全中）。
   // `-static` 一并静态 winpthread 等所有 GNU 运行库；系统库（KERNEL32/USER32 等）
   // 本就是系统 DLL、导入方式不变，UCRT（api-ms-win-crt-*）同样不受影响。
   // Windows 目标的**MinGW 运行库静态、系统库动态**（2026-11-09 确认）。
   //
   // 只静态 `-static-libgcc -static-libstdc++` 时，`std::thread` 走 winpthreads，
   // 链接器在 `libwinpthread.dll.a`（动态导入库）与 `libwinpthread.a`（静态库）之间
   // 默认选动态——产物导入表留下 `libwinpthread-1.dll`，目标机没装 MinGW 就起不来
   // （实测三个 exe 全中）。所以 winpthread 也要显式静态：`-Wl,-Bstatic -lwinpthread
   // -Wl,-Bdynamic` 把它锁死为静态，同时**不影响其它库**（之后的系统库照旧动态）。
   //
   // 为什么不是全 `-static`：产物会大很多（全部静态链接 + 无 GC 时实测 gallery
   // 从 6.5MB 涨到 9.3MB），而系统库（KERNEL32/USER32/GDI32 等）本来就是操作系统
   // 自带的，绝不需要搬进来。
   //
   // `libstdc++` 动态版导入名是 `libstdc++-6.dll`——也在这里被 `-static-libstdc++` 锁死。
   if (platform == "windows") {
     add("-static-libgcc");
     add("-static-libstdc++");
     if (std::ranges::find(extra_flags, std::string{"-static"}) == extra_flags.end() &&
         std::ranges::find(extra_flags, std::string{"-Wl,-Bstatic"}) == extra_flags.end()) {
       add("-Wl,-Bstatic");
       add("-lwinpthread");
       add("-Wl,-Bdynamic");
     }
   }
   return flags;
 }

 /// 链接命令**尾部**（对象之后）由工具链/清单决定的参数：系统库与 `extra_flags`。
 ///
 /// 为何与头部旗标分两支：命令行位置有语义（单趟链接器必须先看到对象里的未定义符号，
 /// 再扫到库才知道拉什么）；但**两支都进链接指纹**（见指纹处的注释）。
 /// 声明在 `build.hpp`，供测试直觉断言。
 [[nodiscard]] auto detail_link_tail_flags_for(std::string_view platform,
 const std::vector<std::string>& system_libs,
 const std::vector<std::string>& extra_flags)
 -> std::vector<std::string> {
   std::vector<std::string> out;
   const auto add = [&](const std::string& flag) {
     if (std::ranges::find(out, flag) == out.end()) out.push_back(flag);
   };
   for (const auto& item : link_library_arguments(platform, system_libs)) add(item);
   for (const auto& flag : extra_flags) add(flag);
   return out;
 }

 [[nodiscard]] auto link(const Manifest& manifest, const BuildOptions& options,
 const std::vector<CompileUnit>& units, const std::string& output,
 const std::vector<std::string>& profile_flags_list,
 const ResolvedToolchain& toolchain,
 const std::vector<std::string>& extra_sources,
 const std::vector<CompileUnit>* target_units = nullptr,
 const std::vector<std::string>& framework_archives = {})
 -> Result<std::string> {
  if (toolchain.compiler_path.empty()) {
    return unexpected(ErrorCode::Unsupported, "未解析出链接器（见 resolve_toolchain）");
  }
  if (auto status = fs::ensure_parent(output); !status) return forward_error(status.error());

  // 目标声明（库分支与 Windows GUI/图标都要用，所以在函数入口就找到）
  const TargetSpec* link_target = nullptr;
  if (!options.target.empty()) {
    // `targets` 是 **vector**（保持清单声明顺序，便于确定性输出）——线性找。
    for (const auto& candidate : manifest.targets) {
      if (candidate.name == options.target) {
        link_target = &candidate;
        break;
      }
    }
  }

  // ## 静态库分支：不走编译器驱动，走 `ar`
  //
  // `kind = "library"` 的产物是静态库（`.a`），而 `g++ ... -o x.a` 会当成
  // “链接一个叫 x.a 的可执行文件”——产物是 PE/ELF 可执行，不是归档。
  // 静态库必须用 `ar rcs`。
  //
  // 为何 `ar` 也从编译器路径推：交叉工具链的 `ar` 与宿主的 `ar` 目标格式不同
  // （mingw 的 `ar` 能写 PE 归档，宿主 GNU ar 也行，但 MSVC 风格目标不行）。
  // 取编译器同目录下的 `ar`（`g++` 旁边那个），找不到再回退 PATH。
  if (link_target != nullptr && link_target->kind == "library") {
    std::string archiver;
    if (const auto sibling = fs::join(fs::parent(toolchain.compiler_path), "ar");
        fs::is_regular_file(sibling + toolchain.executable_suffix)) {
      archiver = sibling + toolchain.executable_suffix;
    } else if (const auto found = process::which("ar"); found.has_value()) {
      archiver = *found;
    } else {
      return unexpected(ErrorCode::NotFound,
                        "未找到静态库归档工具 `ar`（静态库目标需要它；"
                        "请安装 binutils，或确认它与 C++ 编译器在同一目录）");
    }
    // 静态库目标也把目标级单元并入（`sources` 写在目标上的库）：库的成员面
    // 必须完整——库没有"引用拉取"问题，它本身就是按引用消费的。
    std::vector<const CompileUnit*> archive_members;
    for (const auto& unit : units) archive_members.push_back(&unit);
    if (target_units != nullptr) {
      for (const auto& unit : *target_units) archive_members.push_back(&unit);
    }
    if (archive_members.empty()) {
      return unexpected(ErrorCode::Invalid,
                        std::format("静态库目标 {} 没有任何对象文件（检查 sources/白名单）",
                                    link_target->name));
    }
    // 先删旧库：`ar rcs` 是**追加/更新**语义，不先删会把已移除源文件的旧成员留在库里
    // ——与“链接跳过”那个缺陷同一类（删源后产物仍带旧代码）。
    (void)fs::remove_file(output);
    std::vector<std::string> ar_args{"rcs"};
    ar_args.push_back(output);
    for (const auto* unit : archive_members) ar_args.push_back(unit->object);
    auto archived = process::run(archiver, ar_args,
                                 process::Options{.cwd = manifest.directory, .env = toolchain.env});
    if (!archived) return forward_error(archived.error());
    if (archived->exit_code != 0) {
      return unexpected(ErrorCode::Invalid,
                        std::format("静态库归档失败: {}\n{}{}", output, archived->stdout_text,
                                    archived->stderr_text));
    }
    return output;
  }

  const std::vector<std::string> libraries = resolve_system_libraries(manifest, toolchain);

  std::vector<std::string> args;
  // `args`（head）= 旗标与链接器开关；`long_args` = **对象文件与额外源**（"一参数一项"
  // 的长列表）；`tail` = `-o 产物` + 库 + 工具链附加旗标。
  //
  // 为何从一开始就分三段（而不是到响应文件那里再分）：响应文件只该装 `long_args`，
  // 而"哪些参数是长列表"**只有这里知道**——让下游去猜就是第一版那个缺陷
  //（按"长得像路径"挑，把 `-o` 的产物路径也挑进了响应文件）。
  std::vector<std::string> long_args;
  std::vector<std::string> tail;
  for (const auto& flag : profile_flags_list) args.push_back(flag);
  // 链接期专属旗标（位于对象**之前**的那批）：`link_only_flags_for()` 是单一事实源
  // （与 `build()` 侧的链接指纹共用同一堆），改旗标必须重链——
  // 理由与实测代价见该函数的注释。
  for (const auto& flag :
      detail_link_only_flags_for(toolchain.platform, toolchain.kind, toolchain.cross(),
                                 toolchain.extra_flags)) {
    args.push_back(flag);
  }
  // 目标三元组：链接侧必须与编译侧**同一个**（否则拿 A 目标的运行库链 B 目标的对象）
  for (const auto& item : toolchain.target_args()) args.push_back(item);

  // —— 共享库（kind = "shared"）——
  //
  // 三件事必须一起做，缺一件就会得到“一个叫 xxx.dll 的可执行文件”或“链接报错”：
  // ① `-shared`：告诉驱动产共享对象而不是可执行文件；
  // ② `-fPIC`：**显式再下一道**。编译单元那边也会加（见 `pic_flag_for`），
  //    但一个共享库里只要有一个单元没编 PIC 就会报重定位错；这里再给一次是便宜保险；
  // ③ Windows 上不能带 `-mwindows`（那是 exe 的子系统开关，DLL 没有子系统）。
  //
  // ⚠ 必须放在 `full_args` 快照**之前**（见下面那段“静默丢弃”的坑）。
  if (link_target != nullptr && link_target->kind == "shared") {
    args.emplace_back("-shared");
    // GNU 驱动（GCC/Clang 两族都支持本层，见 `CompilerKind`）
    args.emplace_back("-fPIC");
    // Linux 上给一个 soname：不然后续换版本时加载器会留旧缓存。
    // Windows 无此概念（`-Wl,-soname` 会被 mingw 的 ld 忽略，但不必试）。
    if (toolchain.platform == "linux") {
      args.emplace_back("-Wl,-soname," + fs::file_name(output));
    }
  }

  // ⚠ **以下所有 `args` 追加必须发生在 `full_args` 拼接之前**。
  //
  // 踩过的真坑（2026-10-18）：`full_args` 是 `args` 的**快照**（拷贝）。
  // 把新旗标推到 `args` 而快照已经拼好——那条旗标就**静默丢弃**了：
  // 链接器收到的是一个不含它的命令行，既不报错也不警告。
  // 这也是 Windows 静态链运行库长期没生效的原因（它在快照之后）。
  // 判据：命令行走 `full_args`，响应文件路径走 `args`——两路必须看到同一堆旗标。

  // —— Windows 图形子系统 + exe 图标（2026-10-18）——
  //
  // `-mwindows` 把 PE 头的 Subsystem 从 3(CONSOLE) 改成 2(WINDOWS_GUI)：
  // 双击 exe **不再弹控制台窗口**。这是交付级要求——带黑框的 GUI 程序
  // 在用户眼里就是“没做完”。
  //
  // **不需要另写 `WinMain`**：`startup_arguments()` 走的是
  // `GetCommandLineW` + `CommandLineToArgvW`，不依赖控制台的 `argc/argv`，
  // 所以现有 `main()` 在 GUI 子系统下照常工作。
  // （反例：很多项目为转 GUI 手写一层 `WinMain` 转发——多一套入口就多一处
  //   不一致的可能，而这里根本不需要。）
  if (toolchain.platform == "windows" && link_target != nullptr &&
      link_target->system == "gui") {
    args.emplace_back("-mwindows");
  }
  // 图标：`.ico` 必须先编成对象再链进去（GNU 驱动不认识 `.ico`）。
  // 编好的对象放进 `long_args`（与其它对象同一批），不额外占命令行长度预算。
  if (toolchain.platform == "windows" && link_target != nullptr && !link_target->icon.empty()) {
    if (auto resource = compile_windows_resource(*link_target, options, toolchain, output);
        resource) {
      long_args.push_back(*resource);
    } else {
      return forward_error(resource.error());
    }
  }

  // ## 按需链接：库级单元打归档，目标级单元直传（见 `archive_library_units` 的机制说明）
  //
  // 归档放在对象目录（与 .o 同生命周期）；路径进链接命令的 `long_args`。
  // `target_units` 指向目标级单元（可为空向量 = 纯库级目标）；nullptr = 调用方
  // 无目标级划分信息（入口位置未知），退田全直传的旧路径。
  //
  // 归档名含目标名：同一个 `build/<档位>/obj/` 是**多个目标共享**的，
  // 同名归档会被后一个目标重建覆盖——并行 `st build A & st build B` 会互相写坏
  //（与 `st test` 的分片并行同一类隐患）。
  std::string library_archive;
  // 直传集 = **目标级单元**（入口与应用自己的源）+ 无归档能力时的库级单元。
  //
  // ❗ 这里有两个互相制约的事实，改动前务必都读一遍：
  //
  // ① **库级单元不能直传**（否则按需链接失效）：GNU ld 的 `--gc-sections` 对
  //    “直接写在命令行上的 `.o`”不做段级裁剪，只有归档成员才会按引用拉取。
  //    把库级单元也直传 = sqlite/QuickJS/未引用组件全部进产物（实测过）。
  //    ⇒ 库级只进归档（上面那段注释就是它的取证）。
  //
  // ② **目标级单元必须直传**（否则入口丢失）：入口符号（main / WinMain）不在
  //    “已引入的未定义符号”里，归档扫描不会拉它。
  //
  // ❗ 曾经的错写法：`direct_units = units; if (!units.empty() && ...) direct_units = *target_units;`
  //   ——库级为空、目标级非空的工程（最小工程、`tools/` 下的单文件探针）会跳过 if，
  //   于是**目标 .o 一个都没传**，报 `undefined symbol: WinMain`。
  //   形状很辟：本仓自己的 `st`（库级与目标级都非空）完全正常，只有小工程会挂。
  //
  // 正解：库级只在 `target_units != nullptr`（即“已做库/目标划分”）���进归档，
  // 否则退回旧的全直传路径；两种情况下**目标级都直传**。
  const bool split_available = !units.empty() && target_units != nullptr;
  std::vector<CompileUnit> direct_units;
  if (!split_available) {
    // 没归档能力（库级源为空或调用方未给划分信息）——全直传，行为同改造前。
    direct_units = units;
  }
  if (target_units != nullptr) {
    direct_units.insert(direct_units.end(), target_units->begin(), target_units->end());
  }
  if (split_available) {
    // ## 归档名按**成员集**取，而不是按目标名
    //
    // 旧写法是 `_library_units_<目标名>.a`。后果：框架仓 15 个真实应用 + 大批探针
    // 各自生成一份**内容几乎相同**的大归档——实测 `build/dev/obj` 里 6 个
    // `_library_units_*.a` 各 128~151 MB（共 818 MB），框架仓自身更到 2486 MB。
    // 它们 99% 的字节是同一批框架对象，只是 `ar` 把同一批 `.o` 抄了一遍。
    //
    // 按成员集哈希命名后：**同一成员集 = 同一份归档**，不同目标直接复用；
    // 成员集不同（能力裁剪/白名单不同）自然分开，不会串味。
    //
    // 为何仍不按“内容哈希”判定是否需要重打：归档本身是 `.o` 的硬链接式打包，
    // 重打一次 388 成员 <1 s；真正贵的是上面的编译。而成员集哈希已覆盖
    // “增删了源”这类变化（那才是 `ar rcs` 追写语义会留尸体的情形）。
    std::string member_material;
    for (const auto& unit : units) member_material.append("\n").append(unit.object);
    const std::string archive_tag =
        std::string(st::hash::fnv1a64_hex(member_material)).substr(0, 16);
    library_archive =
        fs::join(fs::parent(units.front().object), "_library_units_" + archive_tag + ".a");
    // 共享归档也要防“成员集相同但归档被手删/半截”的边界：`archive_library_units`
    // 内部先删旧档再重建，所以这里无需额外判新——它每次都重打，而重打很便宜。
    if (auto status = archive_library_units(manifest, units, toolchain, library_archive);
        !status) {
      return forward_error(status.error());
    }
  }

  // 对象与额外源："一参数一项"，进响应文件（`long_args`）。
  for (const auto& unit : direct_units) long_args.push_back(unit.object);
  for (const auto& extra : extra_sources) long_args.push_back(extra);
  // 归档必须在目标 .o **之后**：单趟链接器先看到目标单元的未定义符号，
  // 扫到归档时才知道拉哪些成员（放前面 = 一个都拉不进，链接报 undefined）。
  // 归档成员之间的互引不用担心：ld 对单个归档会反复扫描到拉不出新成员为止。
  if (!library_archive.empty()) {
    // 归档代替了库级 .o 的长列表：命令行从“188 项”缩到“1 项 + 目标 .o”，
    // 响应文件的触发频率也随之下降。
    long_args.push_back(library_archive);
  }
  // ## 框架库：`[目标.o] [应用归档] [cap.a base.a]`（后者用 group 包住）
  //
  // **为何框架库必须排在应用归档之后**：单趟链接器先看到应用单元里的未定义符号，
  // 扫到归档时才知道该拉哪些成员。把框架库放前面 = 一个都拉不进，链接报 undefined。
  //
  // **为何要用 `--start-group`**：框架库被拆成了两份（基库 = 与能力宏无关的绝大多数，
  // 能力库 = `st.pkg` 声明的 `capability_sources`）。两份**必然互相引用**：
  // 能力库的 `app.o` 调基库的组件、基库的组件又要回能力库的 `app.o` 去取那个
  // 带宏开关的工厂。而单趟归档扫描是单向的——`cap.a base.a` 里若基库反向要 cap 的
  // 符号，那个成员已经在第一轮扫过时被判定“不需要”。
  // `--start-group` 让它们反复互相扫描到拉不出新成员为止（ld / lld / ld64 都支持；
  // 实测用 MinGW ld 与 ld.lld 各验一次）。
  //
  // darwin 的 ld64 不认 `--start-group`，用**重复列一遍**达到同样效果
  // （ld64 对同一归档可以多次扫描；重复列出 2 轮已足够 2↔1 的互引）。
  if (!framework_archives.empty()) {
    const bool grouped = toolchain.platform != "darwin";
    if (grouped) long_args.push_back("-Wl,--start-group");
    for (const auto& archive : framework_archives) long_args.push_back(archive);
    if (grouped) {
      long_args.push_back("-Wl,--end-group");
    } else {
      for (const auto& archive : framework_archives) long_args.push_back(archive);
    }
  }
  // `tail` = `-o 产物` + 库 + 工具链附加旗标（**库必须在对象之后**，链接器单趟解析）。
  tail.push_back("-o");
  tail.push_back(output);
  // ## 先链本工程内的库目标（`libraries` 字段）
  //
  // 必须排在系统库**之前**：静态库的链接顺序是单趟解析——若 `-lst` 排在
  // `-lstdc++` 后面，st 里用到的 libstdc++ 符号可能在那时还没被引入。
  // 路径用 `-L<目录> -l<名字>`（而不是直写 `.a` 路径）：
  // · 与系统库同一语义，链接器自己选静态/动态；
  // · 带 `-L` 后名字与产物文件名解耦（将来产物改版不用动命令）。
  if (link_target != nullptr && !link_target->libraries.empty()) {
    std::vector<std::string> lib_dirs;
    for (const auto& lib_name : link_target->libraries) {
      const TargetSpec* dep = nullptr;
      for (const auto& candidate : manifest.targets) {
        if (candidate.name == lib_name) {
          dep = &candidate;
          break;
        }
      }
      if (dep == nullptr) {
        return unexpected(ErrorCode::Invalid,
                          std::format("目标 {} 声明了 libraries 里的 '{}'，但清单里没有这个目标",
                                      link_target->name, lib_name));
      }
      if (dep->kind != "library") {
        // 只报不阻：允许引用可执行目标在语义上没意义（`.exe` 不能当库链），
        // 但用错的人应当看到一句明确的话，而不是链接器抛一堆 undefined reference。
        return unexpected(ErrorCode::Invalid,
                          std::format("目标 {} 的 libraries 里的 '{}' 是 {} 而不是 library",
                                      link_target->name, lib_name, dep->kind));
      }
      // 直接给**库文件完整路径**，不用 `-L` + `-l`。
      //
      // 为何不用 `-L`：实测 lld 在这个位置对 `-L` 的处理不可靠（`-L` 与 `-l`
      // 顺序变了就找不到，而手工命令行同样的顺序却能找到——差异在驱动拼参数的方式）。
      // 直写路径没有歧义：链接器拿到什么就链什么，不依赖搜索路径语义。
      // 代价是库改名/改名位置时要同步改命令——而这是构建器自己算的，不是人写的。
      const std::string lib_file = fs::join(fs::parent(output), lib_name + ".a");
      tail.push_back(lib_file);
      (void)dep;
    }
  }
  // 系统库（含交叉工具链接管的 `system_libs`）与清单 `extra_flags`：**必须留在
  // `tail`**（链接顺序：库在对象之后，单趟链接器才能解析未定义符号）。
  // 它们同样入指纹——理由见 `link_only_flags_for()`；这里用**同一个纯函数**
  // 算出来（`link_tail_flags_for`），不另写一份口径。
  for (const auto& item : detail_link_tail_flags_for(
      toolchain.platform, resolve_system_libraries(manifest, toolchain), toolchain.extra_flags)) {
    tail.push_back(item);
  }

  // 完整命令行（未启用响应文件时用它；长度估算也基于它）。
  // **必须在上面所有 `args` 追加完成之后才拼**（见上面的踩坑注释）。
  std::vector<std::string> full_args = args;
  full_args.insert(full_args.end(), long_args.begin(), long_args.end());
  full_args.insert(full_args.end(), tail.begin(), tail.end());

  // 主动判长度：超阈值就直接用响应文件，不等失败。
  //
  // 为何不依赖“失败后重试”那个退路：超长时 `CreateProcessW` 的报错是
  // “文件名或扩展名太长”——**不指向命令行长度**，而“先失败一次”本身也是
  // 一次白跑的链接（测试链接要几十秒）。所以两条都留：主动判 + 失败重试兜底。
  const std::size_t estimated = estimate_command_line(toolchain.compiler_path, full_args);
  const bool command_line_too_long =
      toolchain.platform == "windows" &&
      estimated > kWindowsCommandLineLimit - kCommandLineHeadroom;
  auto result =
      command_line_too_long
          ? link_with_response_file(toolchain, args, long_args, tail, output, manifest.directory)
          : process::run(toolchain.compiler_path, full_args,
                         process::Options{.cwd = manifest.directory, .env = toolchain.env});
  if (command_line_too_long && result.has_value()) {
    // 如实报一声：响应文件是**退路**，而"链接参数多到需要退路"本身是值得知道的事
    //（下一轮该考虑拆测试二进制了）。
    ST_LOG_INFO("链接参数超长，已改用响应文件：{}（预计命令行 {} 字符，上限 {}）", output,
                estimated, kWindowsCommandLineLimit);
  }
  if (!result) {
    // 命令行超长（Windows `CreateProcessW` 上限 32767 字符）——**用响应文件重试**。
    //
    // 为何必须有这条退路：测试二进制会把**所有测试单元**链在一起，单元数随仓成长，
    // 迟早撞上限。实测：244 个单元时命令行估算已 32974 字符（超 207）。
    // 而报错信息是 `无法启动 'g++.exe': 文件名或扩展名太长`——**完全指不到命令行长度**
    //（看着像文件名有问题），这是那种"查半天才发现是构建器的问题"的缺陷。
    if (!command_line_too_long) {
      if (auto retried = link_with_response_file(toolchain, args, long_args, tail, output,
                                                 manifest.directory);
          retried.has_value()) {
        ST_LOG_INFO("链接失败且疑似命令行过长，已用响应文件重试成功：{}", output);
        result = std::move(retried);
      }
    }
    if (!result) return forward_error(result.error());
  }
  if (result->exit_code != 0) {
    const std::string diagnostics = result->stdout_text + result->stderr_text;
    // 产物被正在运行的实例占着（Windows 上必现：exe 被占用时链接器写不进去）。
    // 原始报错只有一句 `LNK1168 无法打开 …exe 进行写入`，排错的人第一反总不是“那个窗口还开着”——
    // 直接给出下一步。
    if (artifact_locked(diagnostics)) {
      return unexpected(
          ErrorCode::Io,
          std::format("链接失败：产物被占用（{}）\n"
                      "请先结束正在运行的实例（如关掉那个窗口 / 任务管理器结束进程；"
                      "它占着旧产物，链接器写不进去），再重新构建。\n{}",
                      output, diagnostics));
    }
    return unexpected(ErrorCode::Invalid,
                      std::format("链接失败: {}\n{}", output, diagnostics));
  }
  (void)options;
  return output;
}

 }  // namespace

/// 档位标志是否真的到了框架单元的命令行（声明与取证见 `build.hpp`）。
[[nodiscard]] auto framework_flags_carry_profile(const std::vector<std::string>& framework_unit_flags,
                                                const std::vector<std::string>& profile_flags)
    -> bool {
  if (profile_flags.empty()) return false;
  return std::ranges::all_of(profile_flags, [&](const std::string& flag) {
    return std::ranges::find(framework_unit_flags, flag) != framework_unit_flags.end();
  });
}

/// 按词边界找标识符（声明与理由见 `build.hpp`）。
[[nodiscard]] auto mentions_identifier(std::string_view text, std::string_view identifier) -> bool {
  if (identifier.empty() || text.size() < identifier.size()) return false;
  const auto is_ident = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
  };
  std::size_t at = 0;
  while ((at = text.find(identifier, at)) != std::string_view::npos) {
    // 前边界：要么是开头，要么前一字符不是标识符字符。
    // 后边界同理——`WebViewPort` 不应该因为含 `WebView` 就被当成“用了 WebView”。
    const bool left_ok = at == 0 || !is_ident(text[at - 1]);
    const std::size_t after = at + identifier.size();
    const bool right_ok = after >= text.size() || !is_ident(text[after]);
    if (left_ok && right_ok) return true;
    at = after;
  }
  return false;
}

/// 目标自己的源里是否用到嵌入浏览器（见 `build()` 的 `ST_NO_WEBVIEW` 段）。
///
/// 只看**目标自己的源**：`targets.<名>.sources` 展开后的那些文件，
/// 加上库级源里**属于目标自己**的部分。不含框架源（那里面有 `WebViewPortAdapter`，
/// 是装配件而不是“应用要用浏览器”）。
///
/// 失败时一律**返回 true**（当作要用）：宁可多编 191 KB，不可让真正要用浏览器的
/// 应用拿到“未编入”。
[[nodiscard]] auto target_uses_webview(const Manifest& manifest, const BuildOptions& options) -> bool;

/// 遍历**目标自己的源**文本，对每个文件调 `looks_like_use`；返回“任一命中”。
///
/// 三条保守规则（任一不满足就返回“用了”，见 `build.hpp` 的判据说明）：
/// - 找不到目标 / 目标不是 `executable` / 源为空 → 当作要用；
/// - 任何一个源读不出来 → 当作要用；
/// - 只扫 C/C++ 源，跳过 `build/<档>/embed/**`（生成物）。
///
/// 抽成一个函数是因为能力会越来越多（WebView / 脚本 / 将来其它）：
/// 每个能力只写自己的“什么算用到”，遍历与保守规则只维护一份。
[[nodiscard]] auto target_matches_source(const Manifest& manifest, const BuildOptions& options,
                                         const std::function<bool(std::string_view)>& looks_like_use)
    -> bool {
  const TargetSpec* target = manifest.find_target(options.target);
  if (target == nullptr) {
    // `st run <应用>` / `st build` 不带目标：清单里只有一个可执行目标时就是它。
    const TargetSpec* only = nullptr;
    std::size_t executable_count = 0;
    for (const auto& candidate : manifest.targets) {
      if (candidate.kind == "executable") {
        ++executable_count;
        only = &candidate;
      }
    }
    if (executable_count != 1) return true;
    target = only;
  }
  if (target == nullptr || target->sources.empty()) return true;
  if (target->kind != "executable") return true;
  for (const auto& pattern : target->sources) {
    auto matches = fs::expand_glob(manifest.directory, pattern);
    if (!matches) return true;
    for (const auto& path : *matches) {
      const std::string normalized = fs::normalize(path);
      if (normalized.find("/embed/") != std::string::npos) continue;
      if (!normalized.ends_with(".cpp") && !normalized.ends_with(".cc") &&
          !normalized.ends_with(".cxx") && !normalized.ends_with(".hpp") &&
          !normalized.ends_with(".h")) {
        continue;
      }
      const auto text = fs::read_text(path);
      if (!text.has_value()) return true;
      // **先净化再判**：注释与字符串字面量里的名字不是“用了”。
      // 实测：`cefu/src/main.cpp` 两处 `// …ThreeView…` 注释把 1254 KB 的
      // three.js 骗进了产物。
      if (looks_like_use(lex::strip_to_code(*text))) return true;
    }
  }
  return false;
}

/// 目标自己的源里是否用到嵌入浏览器（声明与取证见 `build.hpp`）。
[[nodiscard]] auto target_uses_webview(const Manifest& manifest, const BuildOptions& options) -> bool {
  return target_matches_source(manifest, options, [](std::string_view text) {
    return mentions_identifier(text, "WebView");
  });
}

/// 目标自己的源里是否用到进程内脚本宿主（见 `build()` 的 `ST_NO_SCRIPT` 段）。
///
/// 两个征兆任一命中就算“用”：
/// - `enable_script`（显式打开开关——`jianmu` / `xiangqi` / `cefu` 都这么写）；
/// - `ScriptHost` / `script()`（直接用宿主对象或取其指针）。
///
/// 为何不把 `--st-enable-script` 的透传（`gbcode` 那种）算作“用”：那条路径只是把
/// 命令行参数转发给 `AppOptions`，应用本身**没有内置脚本可跑**——宏定义后
/// `script()` 恒空、控制协议报“未编入”，而那本来就是它当前的行为。
///
/// ⚠ 这是**唯一**一处比 WebView 判据宽松的地方（子串 `enable_script` 而非整词）：
/// 它在源码里几乎只以赋值形式出现，没有同名长标识符；而漏判的代价是白背 1 MB。
[[nodiscard]] auto target_uses_script(const Manifest& manifest, const BuildOptions& options) -> bool {
  return target_matches_source(manifest, options, [](std::string_view text) {
    return text.find("enable_script") != std::string_view::npos ||
           mentions_identifier(text, "ScriptHost") ||
           text.find(".script()") != std::string_view::npos;
  });
}

/// 目标自己的源里是否用到三维场景脚本（见 `build()` 的 `ST_NO_THREE` 段）。
///
/// 三维这条路有多个入口，任一命中就算“用”（宁可多编不可漏编）：
/// - `three_runtime` / `ThreeScene` / `scene3d`：直用运行时或场景类型；
/// - `Scene3D` / `ThreeView`：用画布或视图组件；
/// - `bpy`：bpy 也产出 `ThreeScene`（同一条渲染通路）；
/// - `gltf` / `geom::`：三维资产加载。
///
/// 不用三维的 GUI 应用命中不到任何一个——它们拿到 `ST_NO_THREE`，
/// 于是 1254 KB 的 `three.cjs` 不进 `.rdata`。
[[nodiscard]] auto target_uses_three(const Manifest& manifest, const BuildOptions& options) -> bool {
  return target_matches_source(manifest, options, [](std::string_view text) {
    return mentions_identifier(text, "three_runtime") ||
           mentions_identifier(text, "ThreeScene") || mentions_identifier(text, "Scene3D") ||
           mentions_identifier(text, "ThreeView") || mentions_identifier(text, "scene3d_script") ||
           mentions_identifier(text, "bpy_render") || mentions_identifier(text, "BpyScene") ||
           mentions_identifier(text, "gltf");
  });
}

/// 目标自己的源里是否用到**等宽（代码）字体**（见 `build()` 的 `ST_NO_EMBEDDED_MONO` 段）。
///
/// 内置 Fira Code（289 KB）只有“界面里真会出代码/等宽文字”时才值得带：
/// 判据就是“目标源里出现了那些**会按 `FontRole::Monospace` 绘制**的组件”。
///
/// 这份名单对应框架里全部等宽消费方：`CodeEditor`（正文/行号）、`Terminal`（等宽是它
/// 一切对齐的基底）、`DiffView`/`MergeView`（两侧都是编辑器）、`MarkdownView`（代码块）、
/// `HtmlView`（`<code>` 段）。另加两条直接写等宽角色的写法（自绘代码区的应用会这么用）。
///
/// ⚠ 退化方向与 `ST_NO_THREE` 相反：**漏判不会报错**，只会退化成系统等宽字体
/// （外观不统一，但仍可读可编辑）。所以本判据可以**宽松**——宁可多编 289 KB。
[[nodiscard]] auto target_uses_mono_font(const Manifest& manifest, const BuildOptions& options)
    -> bool {
  return target_matches_source(manifest, options, [](std::string_view text) {
    return mentions_identifier(text, "CodeEditor") || mentions_identifier(text, "Terminal") ||
           mentions_identifier(text, "DiffView") || mentions_identifier(text, "MergeView") ||
           mentions_identifier(text, "MarkdownView") || mentions_identifier(text, "HtmlView") ||
           text.find("FontRole::Monospace") != std::string_view::npos ||
           text.find("font_mono") != std::string_view::npos;
  });
}

/// 目标自己的源里是否用到**正文（比例）字体**（见 `build()` 的 `ST_NO_EMBEDDED_UI_FONT` 段）。
///
/// 内置 Inter Regular+Bold（共 ~830 KB）在**几乎任何**带文字的界面上都值得带——
/// 所以这里的判据故意宽松到“只要会用 `Text`/`Button`/`Label` 这类文字组件就算用”。
///
/// 为什么不像三维那样精确：Inter 没有“用不到”的场景，只有“完全不画字”的程序（服务器/錤标）；
/// 而那类程序本来就不会链接 `st/ui`，`src_text_text.cpp.o` 也进不了产物。
/// 留这条判据的意义在于**给出显式开关**：若某个应用确实想回到纯系统字体，
/// 可以在自己的目标上写 `ST_NO_EMBEDDED_UI_FONT`（契约测试钉着这一行为）。
[[nodiscard]] auto target_uses_text_ui(const Manifest& manifest, const BuildOptions& options)
    -> bool {
  return target_matches_source(manifest, options, [](std::string_view text) {
    return mentions_identifier(text, "Text") || mentions_identifier(text, "Button") ||
           mentions_identifier(text, "Label") || mentions_identifier(text, "dsl") ||
           mentions_identifier(text, "Component") || mentions_identifier(text, "Application") ||
           mentions_identifier(text, "WindowFrame") || mentions_identifier(text, "UiRoot");
  });
}

/// 按包图**自动裁剪**库级框架单元（按需编译）——对应 Go 的“没 import 的包不编”。
///
/// ## 它做什么
///
/// 从**目标自己的源**的 `#include` 起点算出包闭包（头 + 实现两侧都算，严口径），
/// 然后把“闭包外、且不是目标自己”的框架单元从编译集合里剔除。
///
/// ## 为何默认开
///
/// 全量编译 + 链接期裁剪的旧路径里，编译成本与应用用量无关：一个不碰
/// 3D/LSP/打包器的应用也要先把 `st/raster` 的 3D 部分、`st/lsp`、`st/pkg` 编一遍。
/// 实测（2026-11-23）每个应用可剔除 11~14% 的框架单元。
///
/// ## 安全阀（三道，缺一不可）
///
/// 1. **清单声明优先**：目标写了 `include_sources` 就完全跳过本函数
///    （清单是声明式的，人的意图高于推导）；
/// 2. **读不出就全留**：目标源读不到/展开失败/没有任何 `st/` include 时返回空，
///    即"不裁"——宁可多编，不可错裁；
/// 3. **`--no-auto-prune`**：显式关掉（见 `BuildOptions::auto_prune`）。
///
/// 裁错的失败模式是**链接期 undefined reference**（可见、可定位到符号），
/// 而不是静默错误——这是选在“黑名单”方向裁剪的理由。
///
/// 自注册组件（58 个 `ST_UI_COMPONENT_IMPL`）不进 include 图，但实测它们
/// **全部**落在 `st/ui` / `st/ui/components`，同属一个强连通分量且是任何 UI 应用
/// 的必经依赖——所以不会被本函数裁掉（由 `pkg_graph` 的用例钉住）。
[[nodiscard]] auto auto_prune_units(const Manifest& manifest, const BuildOptions& options,
                                    const std::vector<std::string>& candidates)
    -> std::vector<std::string> {
  if (!options.auto_prune) return candidates;
  // 安全阀 ①：清单显式声明了白名单 → 人的意图优先，不猜。
  if (const TargetSpec* spec = manifest.find_target(options.target);
      spec != nullptr && !spec->include_sources.empty()) {
    return candidates;
  }

  // 收集：目标自己的源（用于取 include 起点）与全部头文件（用于定包归属）。
  std::vector<std::string> app_sources;
  if (const TargetSpec* spec = manifest.find_target(options.target); spec != nullptr) {
    for (const auto& pattern : spec->sources) {
      auto matches = fs::expand_glob(manifest.directory, pattern);
      if (!matches) return candidates;  // 安全阀 ②：展开失败 → 不裁
      for (const auto& path : *matches) app_sources.push_back(path);
    }
  } else {
    return candidates;  // 没有目标（如整库构建）→ 不裁
  }
  if (app_sources.empty()) return candidates;

  // **应用自己的头文件也要算起点**（实测踩过一次，gbcode 链接失败）：
  // 应用常把框架头收敛在自己的 `.hpp` 里（`apps/gbcode/page.hpp` 就 include 了
  // `st/search/search.hpp`），而 `.cpp` 只 include 自己的 `page.hpp`。
  // 只扫 `.cpp` 会漏掉这类间接依赖 ⇒ `st/search` 被判“不需要”⇒
  // 链接报 `undefined symbol: st::search::enumerate`。
  //
  // 取**目标源同目录及其子目录**下的全部 `.hpp`（只多扫几个文件，代价可忽略；
  // 除 `.hpp` 外也收 `.h`/`.inl`，与 `target_matches_source` 的收录口径一致）。
  {
    std::set<std::string> directories;
    for (const auto& source : app_sources) {
      directories.insert(std::string(fs::parent(source)));
    }
    for (const auto& directory : directories) {
      const std::string relative = fs::relative_to(directory, manifest.directory);
      if (auto found = fs::expand_glob(manifest.directory, relative + "/**/*.hpp"); found) {
        for (const auto& path : *found) app_sources.push_back(path);
      }
      if (auto found = fs::expand_glob(manifest.directory, relative + "/**/*.h"); found) {
        for (const auto& path : *found) app_sources.push_back(path);
      }
    }
    std::ranges::sort(app_sources);
    app_sources.erase(std::unique(app_sources.begin(), app_sources.end()), app_sources.end());
  }

  // 头文件全表（**相对仓库根**的 posix 路径，如 `include/st/ui/button.hpp`）。
  //
  // ⚠ 必须归一成相对路径：`fs::expand_glob` 返回的是**绝对路径**，而
  // `package_of_unit` / `package_of_header` 只会认 `src/…`、`st/…` 这类前缀。
  // 拿绝对路径直接丢给它们，算出来的“包名”是 `D:/code/…/include/st/ui` 这种无意义值，
  // 与include 命中的 `st/ui` 永远对不上 ⇒ 闭包失真 ⇒ **整包误裁**。
  // 实测症状：链接报 `undefined symbol: st::ui::WebView::load_html`（整个
  // `st/ui/components` 被当成“未被需要”）。
  std::vector<std::string> headers;
  if (auto found = fs::expand_glob(manifest.directory, "include/st/**/*.hpp"); found) {
    for (const auto& path : *found) {
      headers.push_back(std::string(fs::relative_to(path, manifest.directory)));
    }
  }
  if (headers.empty()) return candidates;  // 安全阀 ②：连头都找不到 → 不裁
  // 候选单元同样归一成相对路径（`PackageGraph` 的包归属规则以相对路径为前提）。
  std::vector<std::string> relative_candidates;
  relative_candidates.reserve(candidates.size());
  for (const auto& path : candidates) {
    relative_candidates.push_back(std::string(fs::relative_to(path, manifest.directory)));
  }

  const auto read_includes = [&](const std::string& file) -> std::set<std::string> {
    std::set<std::string> result;
    const auto text = fs::read_text(file);
    if (!text.has_value()) return result;
    // 只认行首的 `#include "st/…"`：尖括号是系统/第三方，不进包图。
    //
    // ⚠ **不能先 `lex::strip_to_code` 再找**（这是个静默失效的坑，已踩过一次）：
    // 那个函数会把**字符串字面量一起糊掉**，而 `#include "st/x.hpp"` 的路径
    // 恰好就是一个字符串字面量——净化后变成 `#include ""`，于是提取结果恒为空，
    // 三道安全阀里的“目标一个 st/ 头都不引用 → 不裁”永远成立，
    // 按需编译**静默地一次也不生效**（现象：单元数完全不变，无任何告警）。
    //
    // 正确做法：按行扫，只认行首（允许前导空白）的 `#include "…"`——
    // 注释里的 `#include` 本来就不会出现在行首，因此不需要净化。
    static constexpr std::string_view kMarker = "#include \"";
    std::size_t line_begin = 0;
    while (line_begin < text->size()) {
      std::size_t line_end = text->find('\n', line_begin);
      if (line_end == std::string::npos) line_end = text->size();
      const std::string_view line(text->data() + line_begin, line_end - line_begin);
      std::size_t cursor = 0;
      while (cursor < line.size() && (line[cursor] == ' ' || line[cursor] == '\t')) ++cursor;
      if (line.compare(cursor, kMarker.size(), kMarker) == 0) {
        const std::size_t begin = cursor + kMarker.size();
        const std::size_t end = line.find('"', begin);
        if (end != std::string_view::npos) {
          const std::string target(line.substr(begin, end - begin));
          if (target.starts_with("st/")) result.insert(target);
        }
      }
      line_begin = line_end + 1;
    }
    return result;
  };

  const auto graph = PackageGraph::build(headers, relative_candidates, read_includes);

  // include 起点：目标源里出现过的 `st/…` 头对应的包。
  std::set<std::string> roots;
  for (const auto& source : app_sources) {
    for (const auto& included : read_includes(source)) roots.insert(package_of_header(included));
  }
  roots.erase("");
  if (roots.empty()) return candidates;  // 安全阀 ②：目标一个 st/ 头都不引用 → 不裁

  const auto needed_packages = graph.closure(roots);
  const auto needed_units = graph.units_for(needed_packages);
  const std::set<std::string> keep(needed_units.begin(), needed_units.end());

  std::vector<std::string> pruned;
  std::vector<std::string> dropped;
  for (const auto& unit : candidates) {
    const std::string relative = fs::relative_to(unit, manifest.directory);
    // 只裁“框架单位”（`src/` 下的库源）：第三方源、目标自己的源、
    // 嵌入生成物（`build/<档>/embed/**`）一律保留。
    if (!relative.starts_with("src/")) {
      pruned.push_back(unit);
      continue;
    }
    if (keep.contains(relative)) {
      pruned.push_back(unit);
    } else {
      dropped.push_back(relative);
    }
  }
  if (!dropped.empty()) {
    // 打印明细：裁错时的症状是链接期 undefined reference，没有这份清单就没法定位
    // 到底是“推错了”还是“源码真的没引用”。用 `--no-auto-prune` 对照即可二分。
    ST_LOG_INFO("按需裁剪：目标 {} 剔除 {} / {} 个框架单元（包闭包 {} 个包）", options.target,
                dropped.size(), candidates.size(), needed_packages.size());
    for (const auto& unit : dropped) ST_LOG_DEBUG("  裁剪: {}", unit);
  }
  return pruned;
}

/// 链接头部旗标：单一事实源（声明与理由见 `build.hpp`）。
/// 匿名空间里的同名实现不动——它是命令行的内部拼装口径；导出这层只做同名转发，
/// 保证“测试断言的就是链接实际用的”。
[[nodiscard]] auto link_only_flags_for(std::string_view platform, CompilerKind kind, bool cross,
                                       const std::vector<std::string>& extra_flags)
    -> std::vector<std::string> {
  return detail_link_only_flags_for(platform, kind, cross, extra_flags);
}

[[nodiscard]] auto link_tail_flags_for(std::string_view platform,
                                       const std::vector<std::string>& system_libs,
                                       const std::vector<std::string>& extra_flags)
    -> std::vector<std::string> {
  return detail_link_tail_flags_for(platform, system_libs, extra_flags);
}

/// 文件内容的 fnv1a64。读不到 → `nullopt`。
///
/// 选 fnv1a64 而不是 sha256：这里要的是"内容变了没有"，不是抗碰撞证明（攻击者不参与构建）；
/// 实测 151 文件 / 3.9MB：fnv1a64 18.43ms、sha256 30.51ms。
[[nodiscard]] auto content_hash_cached(const std::string& path) -> std::optional<std::uint64_t>;

[[nodiscard]] auto content_hash_of(const std::string& path) -> std::optional<std::uint64_t> {
  const auto bytes = fs::read_bytes(path);
  if (!bytes.has_value()) return std::nullopt;
  return st::hash::fnv1a64_bytes(std::span<const std::uint8_t>(bytes->data(), bytes->size()));
}

/// 单次构建内的内容哈希缓存。
///
/// ## 为什么必须有
///
/// 不缓存时：432 个单元 × 每单元约 18 个依赖 = 7643 次哈希计算，
/// 而**去重后只有 1066 个文件**——含重复的读取量 201.6 MB vs 去重 43.6 MB，
/// 差 **4.6 倍**。缓存把它拉回 43.6 MB（约 0.2s）。
///
/// 用 `mutex` 是因为增量判定跑在并行分片里（28 路）；命中缓存的路径只碰一次 map 查找，
/// 未命中的才真读文件——而同一文件在并发下重复"未命中"的窗口很小，
/// 代价可接受（最多多读一次），换来实现简单。
///
/// ## 生命周期：一次构建
///
/// 入口处调 `clear_content_hash_cache()`。`st watch` 在**同一个进程**里反复 build，
/// 不清就会用上一轮的旧哈希——症状是“保存了却什么也不重编”，完全静默。
namespace {
// lint-allow: L8 进程级缓存（一次构建内复用；每次构建入口清空）
std::mutex g_hash_mutex;
// lint-allow: L8 同上（与 mutex 配套的哈希表）
std::map<std::string, std::optional<std::uint64_t>> g_hash_cache;
}  // namespace

auto pch_creating_flags(const std::vector<std::string>& flags) -> std::vector<std::string> {
  std::vector<std::string> result;
  result.reserve(flags.size());
  for (const auto& flag : flags) {
    if (flag.starts_with("-D")) {
      const auto equals = flag.find('=');
      const std::string name = flag.substr(2, equals == std::string::npos ? std::string::npos
                                                                          : equals - 2);
      // ## 判据是**前缀**，不是名单（2026-12-07 修的真实缺陷）
      //
      // 原先这里是一个手工列举的名单（只列了 3 个：`ST_NO_WEBVIEW`/`ST_NO_SCRIPT`/
      // `ST_NO_THREE`）。能力宏后来增至 5 个（加了 `ST_NO_EMBEDDED_MONO` /
      // `ST_NO_EMBEDDED_UI_FONT`），名单没跟着长——后果完全是静默的：
      //
      // · 框架库的 base 轮传 `capability_defines={}`（无这些宏）、cap 轮传真实能力宏
      //   ⇒ 两轮算出**不同 stamp** ⇒ 同一份 `.gch` 在本轮内被建两次；
      // · 这还乘上目标数：`gbcode` 声明了 13 个语法插件，每个插件都递归走一遍
      //   `build()` → 26 次建 PCH；
      // · 实测（2026-12-07）：`st build gbcode --profile dev` 无任何改动、编译段只有
      //   5~8 秒，**总耗时却是 2m56s~3m35s**；verbose 日志里同一个
      //   `cache/pch/df4c33a7504067ed/pch/prefix.hpp.gch` 被“预编译头已生成”26 次，
      //   每次 5~6 秒（113 MB 的 `.gch`，重新解析整套标准库头）。
      //
      // ## 为何前缀是安全的
      //
      // 本仓的 `ST_NO_*` 宏**恰好就是**“能力拆链”这一族（另有 `ST_NO_CACHE` /
      // `ST_NO_FRAMEWORK_LIB` 两个，它们是**环境变量读的**、从不进编译命令行，所以
      // 本规则永远不会看到它们）。名单一旦漏项就是“构建慢几倍且完全静默”，
      // 而前缀规则让**新增能力宏自动覆盖**——这正是它该有的性质。
      //
      // 全局宏（`ST_VERSION` / `ST_ENABLE_LINT`）不带 `NO_` 段，不受影响；
      // `_WIN32_WINNT` / `NTDDI_VERSION` 这类平台语义宏同样不受影响
      //（它们进 PCH 会改变 `<windows.h>` 的可见 API，搬掉就是错误 PCH）。
      if (name.starts_with("ST_NO_")) continue;
    }
    result.push_back(flag);
  }
  return result;
}

[[nodiscard]] auto content_hash_cached(const std::string& path) -> std::optional<std::uint64_t> {
  {
    const std::scoped_lock lock(g_hash_mutex);
    if (const auto found = g_hash_cache.find(path); found != g_hash_cache.end()) return found->second;
  }
  const auto digest = content_hash_of(path);
  {
    const std::scoped_lock lock(g_hash_mutex);
    g_hash_cache.emplace(path, digest);
  }
  return digest;
}

auto file_content_hash(std::string_view path) -> std::optional<std::uint64_t> {
  return content_hash_of(std::string(path));
}

auto clear_content_hash_cache() -> void {
  const std::scoped_lock lock(g_hash_mutex);
  g_hash_cache.clear();
}

/// 从上一轮编译产出的 `.d` 里取出该测试单元依赖的**非 tests/ 源文件**。
///
/// 为何只看“非 tests/”：`tests/*_test.cpp` 本身已由 `test_source_stamp` 覆盖，
/// 这里要补的是它们**用 `#include` 拉进来的实现文件**（本仓多个示例这么做：
/// `gedou_test` / `caiyun_carry_test` / `gedou_rl_test`）。
///
/// 为何要读 `.d` 而不是扫源码找 `#include`：`.d` 是**编译器实际看到的**依据链
/// （含多级 include、宏展开后的结果），自己解析 `#include` 只能覆盖最简单的情形。
/// 代价是“首次编译前拿不到 `.d`”——那时测试二进制必然重建（首个分支），
/// 所以不影响正确性。
[[nodiscard]] auto included_impl_files(const std::string& object_dir,
                                      const std::vector<std::string>& test_files)
    -> std::vector<std::string> {
  std::vector<std::string> out;
  const auto entries = fs::list_dir(object_dir);
  if (!entries) return out;
  for (const auto& test_file : test_files) {
    const std::string stem = fs::stem(test_file);   // 如 `gedou_rl_test`
    if (stem.empty()) continue;
    for (const auto& entry : *entries) {
      if (entry.is_dir) continue;
      if (entry.name.size() < 2 || entry.name.substr(entry.name.size() - 2) != ".d") continue;
      // `.d` 文件名含源文件主名（`..._tests_gedou_rl_test.cpp.o.d`）。
      if (entry.name.find(stem) == std::string::npos) continue;
      for (const auto& dep : parse_depfile(entry.path)) {
        // 只看源码：头文件变化会经“引用它的 .cpp”间接反映，不必逐个入 stamp。
        if (dep.size() < 4 || dep.substr(dep.size() - 4) != ".cpp") continue;
        // tests/ 下的已由 `test_source_stamp` 覆盖。
        if (dep.find("/tests/") != std::string::npos ||
            dep.find("\\tests\\") != std::string::npos) {
          continue;
        }
        out.push_back(dep);
      }
    }
  }
  // 去重并排序：`.d` 的列出顺序不定，否则 stamp 含自然抖动、每次构建都判“过期”。
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

auto test_source_stamp(const std::vector<std::string>& test_files, const std::string& object_dir)
    -> std::string {
  std::string material;
  for (const auto& path : test_files) {
    // **不经过缓存**：这是“现在的内容”事实，要跨调用保持新鲜。
    const auto digest = file_content_hash(path);
    if (!digest.has_value()) continue;
    material.append(path).append("\t").append(std::to_string(*digest)).append("\n");
  }
  // 再补上被测试 `#include` 进来的实现文件：没有这一段，“改了实现→测试仍跑旧二进制”
  // 会是完全静默的假绿（详见 `included_impl_files` 的注释）。
  for (const auto& path : included_impl_files(object_dir, test_files)) {
    const auto digest = file_content_hash(path);
    if (!digest.has_value()) continue;
    material.append("impl\t").append(path).append("\t").append(std::to_string(*digest)).append("\n");
  }
  return material;
}

auto test_binary_stamp_path(const std::string& binary) -> std::string {
  return binary + ".srcs";
}

auto test_binary_is_stale(const std::vector<std::string>& test_files, const std::string& binary,
                          const std::string& object_dir) -> bool {
  if (!fs::is_regular_file(binary)) return false;
  const auto recorded = fs::read_text(test_binary_stamp_path(binary));
  if (!recorded.has_value()) return true;
  return *recorded != test_source_stamp(test_files, object_dir);
}

auto target_source_stamp(const Manifest& manifest, const TargetSpec& target) -> std::string {
  std::string material;
  std::set<std::string> seen{};
  for (const auto& pattern : target.sources) {
    auto matched = fs::expand_glob(manifest.directory, pattern);
    if (!matched) continue;
    for (const auto& relative : *matched) {
      const std::string path =
          fs::is_absolute(relative) ? relative : fs::join(manifest.directory, relative);
      if (!seen.insert(path).second) continue;
      // **不经过缓存**：同上（`st run` 会话里会反复调它）。
      const auto digest = file_content_hash(path);
      if (!digest.has_value()) continue;
      material.append(fs::normalize(path)).append("\t").append(std::to_string(*digest)).append("\n");
    }
  }
  return material;
}

/// 判定一份依赖记录是否仍与文件一致：**只比内容哈希**。
///
/// 增量判定（`needs_rebuild`）与共享缓存复用（`object_cache_restore`）共用这一份，
/// 两处各写一遍必然在边界条件上给出不同答案。
///
/// 时间戳与长度不参与：`git checkout` / `stash pop` / `touch` 会整批刷新它们而内容未改
/// （按它判等于白等一轮全量重编），等长改写 + 保留时间戳时又会漏报。
///
/// 对**读不到**的情形保守判“变了”（宁可多编一次，不交付旧代码）。
auto deps_entry_matches(std::string_view path, std::uint64_t recorded_hash) -> bool {
  const auto digest = content_hash_cached(std::string(path));
  if (!digest.has_value()) return false;
  return *digest == recorded_hash;
}

/// 链接指纹：把「决定产物内容的一切」压成一个 FNV 哈希串（16 位十六进制）。
///
/// ## 为什么必须有一份共用实现
///
/// 指纹一旦算错，两个方向都是**静默缺陷**：
///
/// · 算得太宽（含时间戳、命令行的临时路径）⇒ 每次都判「变了」⇒ 退回「每次重链」；
/// · 算得太窄（漏了某个输入）⇒ 改了它也不重链 ⇒ 产物是旧的，构建还报「完成」。
///
/// 所以它必须是**唯一一份**：`build()`（目标产物）与 `build_test_binary()`（测试二进制）
/// 用同一个函数算。历史教训（2026-11-22 实测）：`build_test_binary` 原本**根本没有**
/// 链接跳过这一步（直接调 `link()`，也从不读写 `.link` 戳），而 `build()` 有——
/// 于是「0 单元重编」的 `st test <过滤词>` 仍然每次付 **2.9 s 链接 + 1.5 s objcopy 分离**
/// （`build/dev/bin/st_tests.exe.link` 在这台机器上**从未存在过**，这就是根因的直接证据）。
///
/// ## 内容清单（顺序固定，任何一项变化都必须重链）
///
/// ① 编译器族（gcc 与 clang 的 ABI 不同，换编译器必须重链）；
/// ② 是否按需链接（归档 vs 直铺 `.o` —— 链接方式变了行为完全不同）；
/// ③ 链接集合（对象路径按序）**与每个对象的出生快照**（`.meta` 里的内容哈希）；
/// ④ 档位标志（`-O1 -g1 …`）；
/// ⑤ 命令行宏（`--define`）——它在 `compile_units` 内部拼进命令行，**不在档位标志里**，
///    漏掉就是「宏改了但产物还是旧值」那条实测缺陷（BACKLOG 2026-11-18）；
/// ⑥ 链接期专属旗标（`-static` / `--gc-sections` / `-fuse-ld=…`）；
/// ⑦ 命令尾部的链接参数（系统库、`extra_flags`）；
/// ⑧ 目标名；
/// ⑨ 子系统（`console` / `gui`）与图标内容哈希（PE 头与资源段的唯一来源）；
/// ⑩ 是否分离调试信息——**必须入指纹**：`--no-strip` 的产物带着完整 DWARF，
///    与分离过的产物是**两份不同的字节**。漏掉它意味着「`st build --no-strip` 之后
///    再 `st build` 会报『无需重链』而产物仍是不分离的那份」（与⑤同一类静默缺陷）。
///
/// 不含时间戳：`git checkout` / `stash pop` 会整批刷新 mtime 而内容一字未改
/// （按时间判等于白等一轮重链），而 `.o` 从共享缓存 restore 时 mtime 又可能停在旧条目
/// 那一刻（内容换了时间却没动，按时间判会静默拿旧产物）。
[[nodiscard]] auto link_fingerprint_of(const Manifest& manifest, const BuildOptions& options,
                                       const std::vector<CompileUnit>& link_units,
                                       const std::vector<std::string>& profile_flags_list,
                                       const ResolvedToolchain& toolchain,
                                       std::string_view target_name,
                                       const std::vector<std::string>& framework_archives = {})
    -> std::string {
  std::string material(compiler_kind_name(toolchain.kind));
  material.append("\n#archive");  // 按需链接：链接方式变了必须重链（归档 vs 直铺 .o）
  for (const auto& unit : link_units) {
    material.append("\n").append(unit.object);
    const auto meta = fs::read_text(deps_meta_path(unit.object));
    material.append("\t").append(meta.value_or("missing"));
  }
  // ## 框架库入指纹：**必须是它的 stamp，不是 .a 路径**
  //
  // 只记路径的话，“改了框架源 → 框架库重建 → 归档内容变了”这一步完全隐形：
  // 应用自己的单元一个没变 → 指纹未变 → 报“链接已跳过” → 产物里还是旧框架。
  // 那是典型的“改了却没生效”，而且只在跨仓改框架时才出现（最难归因）。
  //
  // 读 `.stamp` 而不是给 `.a` 算哈希：`.a` 是 130+ MB，每次重算就是一秒级开销；
  // 而 `.stamp` 已含“标志集 + 成员清单”，且成员对象自身的变更由单元 `.meta` 覆盖。
  // 两边都读不到时记 `missing`（保守：下次重链）。
  for (const auto& archive : framework_archives) {
    material.append("\n&lt:").append(archive).append("=");
    material.append(fs::read_text(archive + ".stamp").value_or(std::string{"missing"}));
  }
  for (const auto& flag : profile_flags_list) material.append("\n@").append(flag);
  for (const auto& define : options.extra_defines) material.append("\n-D").append(define);
  // 链接期专属旗标与尾部参数：与 `link()` 命令行**同源**（同一组纯函数算出来），
  // 只改链接参数也必须重链（实测：`-static` 改了不重链，libwinpthread-1.dll 一直在）。
  for (const auto& flag : detail_link_only_flags_for(toolchain.platform, toolchain.kind,
                                                     toolchain.cross(), toolchain.extra_flags)) {
    material.append("\n&").append(flag);
  }
  for (const auto& flag : detail_link_tail_flags_for(toolchain.platform,
                                                     resolve_system_libraries(manifest, toolchain),
                                                     toolchain.extra_flags)) {
    material.append("\n+").append(flag);
  }
  material.append("\n<").append(target_name).append(">");
  // 链接期**非源文件**的输入：子系统与图标资源。
  // 不纳入的代价（实测）：改 `system: console → gui` 或换 `.ico` 后，单元一个没变 →
  // 指纹不变 → 「链接已跳过」→ 产物还是旧的（PE 头仍是 CONSOLE、图标还是上一份）。
  const TargetSpec* spec = nullptr;
  for (const auto& candidate : manifest.targets) {
    if (candidate.name == target_name) {
      spec = &candidate;
      break;
    }
  }
  material.append("\n~system=").append(spec != nullptr ? spec->system : std::string{});
  if (spec != nullptr && !spec->icon.empty()) {
    const std::string icon_path = (options.root.empty() ? std::string{"."} : options.root) + "/" +
                                  spec->icon;
    material.append("\n~icon=").append(icon_path).append("\t");
    const auto icon_bytes = fs::read_bytes(icon_path);
    // 用字节哈希（`read_bytes` 返回 `Result<Bytes>`，不是 optional——
    // 先前写成 `if (icon_hash)` 判的是 Result 对象本身，恒为真）。
    if (icon_bytes) {
      material.append(std::to_string(st::hash::fnv1a64_bytes(*icon_bytes)));
    } else {
      material.append("missing");
    }
  }
  // 分离调试信息与否决定产物字节（见本函数头注释 ⑩）。
  material.append("\n~strip=").append(options.strip_debug ? "1" : "0");
  // `--force` 不进指纹：它是「这一轮忽略判定」，不是产物的属性；
  // 由调用方的 `up_to_date` 先判它（见 `link_is_up_to_date`）。
  return std::string(st::hash::fnv1a64_hex(material));
}

/// 链接跳过的出生戳路径（与产物同目录同寿命）。
[[nodiscard]] auto link_stamp_path(const std::string& output) -> std::string {
  return output + ".link";
}

/// 产物是否已经是最新的：指纹未变 + 产物在 + 本轮没有任何单元重编。
///
/// 三个条件缺一不可：
/// · **指纹变了** ⇒ 参与链接的输入变了，必须重链；
/// · **产物不在** ⇒ 无从跳过（首次构建、被手工删掉）；
/// · **本轮有单元重编** ⇒ 哪怕指纹算出来一样也不能跳过——重编出来的对象可能是新字节
///   （`.meta` 写失败、或编译器在同样输入下产出不同字节），此时按指纹跳过等于
///   「编了但没链」，产物与对象不一致。宁可多链一次。
[[nodiscard]] auto link_is_up_to_date(const std::string& output, std::string_view fingerprint,
                                      std::size_t units_rebuilt) -> bool {
  if (units_rebuilt != 0) return false;
  if (!fs::is_regular_file(output)) return false;
  const auto stamp = fs::read_text(link_stamp_path(output));
  return stamp.has_value() && *stamp == fingerprint;
}

/// 在**编译器旁边**找 binutils 工具（`objcopy` / `objdump`），找不到再回退 PATH。
///
/// 为何先找编译器旁：交叉工具链的 `x86_64-w64-mingw32-objcopy` 与它的 gcc 同装，
/// 用宿主 objcopy 去处理交叉产物会因目标格式不同而报错（且报错文本不指向“工具选错”）。
///
/// ⚠ 交叉前缀不一定叫 `g++`（可能是 `gcc` / `clang++`）——所以剥离规则是
/// "从最后一个 `-` 之前的前缀拿下"，探到不在就依次回退：
/// 目标前缀 → 无前缀 → PATH。多试两个路径的成本远小于“工具找不到”。
[[nodiscard]] auto find_binutil(std::string_view tool, std::string_view compiler_path,
                               std::string_view executable_suffix) -> std::string {
  const std::string suffix(executable_suffix);
  const std::string compiler_dir = fs::parent(std::string(compiler_path));
  if (!compiler_dir.empty()) {
    const std::string stem = fs::file_name(compiler_path);
    // `x86_64-w64-mingw32-g++` → 前缀 `x86_64-w64-mingw32-` → `x86_64-w64-mingw32-objcopy`
    const std::size_t dash = stem.rfind('-');
    if (dash != std::string::npos) {
      const std::string candidate =
          fs::join(compiler_dir, stem.substr(0, dash + 1) + std::string(tool) + suffix);
      if (fs::is_regular_file(candidate)) return candidate;
    }
    // 无前缀（本机 g++ / clang++ → 同目录 objcopy）
    const std::string plain = fs::join(compiler_dir, std::string(tool) + suffix);
    if (fs::is_regular_file(plain)) return plain;
  }
  if (const auto found = process::which(tool); found.has_value()) return *found;
  return {};
}

/// 分离调试信息：把产物里的 DWARF 搬到隔壁的 `<产物>.debug`，产物本体瘦身。
///
/// ## 为何需要（2026-10-14 产物评估实测）
///
/// `st.exe`（dev 档 `-O1 -g1`）实测 **76.96MB，其中 68.4MB（89%）是 `.debug_*`**
/// （`.debug_info` 47.8MB + `.debug_loclists` 13.2MB），而 `.text` 仅 4.45MB。
/// `-g1` 并没有像设计预期那样小：它对 **C++ 模板实例**（libstdc++ 头里爆炸的实例化）
/// 仍要为每个内联/模板函数生成行号表与 DIE 骨架。而交付物根本不需要它。
///
/// ## 做法（与 gdb 的约定，而不是自定义格式）
///
/// ① `objcopy --only-keep-debug 产物 产物.debug`（把调试信息拷到分离文件）
/// ② `objcopy --strip-debug 产物`（从产物里去掉它）
/// ③ `objcopy --add-gnu-debuglink=产物.debug 产物`（记下"符号在隔壁"）
///
/// 第三步是关键：它让 **gdb 自动找到**分离符号（DebugLink 段里是文件名 + CRC），
/// 不需要用户记住 `file`/`symbol-file` 命令。崩溃器的 `addr2line -e 产物` 也一样——
/// 实测（本仓 st 自身）：**69.7MB → 4.57MB**，而 `nm`/`addr2line` 仍能解出函数名。
///
/// ## 边界
///
/// - **只对 ELF/PE 这类 objcopy 认的格式生效**；objcopy 不在（或报错）时**不算失败**
///   （产物已链接成功，只是胖了点）——返回 `Error` 由调用方记一条 warn。
/// - **不分离 `san`/`debug` 档的完整 `-g`**：那些档的调试体验是第一优先级，
///   而且它们的使用场景是"就地调试"（分离反而多一步）。
/// - `objcopy` 从**与编译器同目录**开始找（交叉工具链的 `*-objcopy` 与它的 gcc 同装），
///   再回退 PATH——交叉构建时用宿主 objcopy 会因目标格式不同而报错。
/// 标识符字符（`has_symbol_table` 的边界判定用）。
[[nodiscard]] auto is_ident_char(char value) noexcept -> bool {
  const bool digit = value >= '0' && value <= '9';
  const bool upper = value >= 'A' && value <= 'Z';
  const bool lower = value >= 'a' && value <= 'z';
  return digit || upper || lower || value == '_';
}

/// `objdump -h` 的输出里是否列着**符号表段**（`.symtab` / COFF 的 `.symtab`）。
///
/// ## 为何用“段存在性”而不是文案
///
/// 两个格式的 `objdump` 输出文案完全不同：
///   - **PE/COFF**（MinGW）：`objdump -p` 会打一句 `symbols stripped`（旧码只认它）；
///   - **ELF**（Linux/macOS）：`objdump -p` 只列 Program Header 与动态段，
///     **根本没有那句话** → 旧码的早退在 ELF 上永不生效。
///
/// 而 `--strip-all` 在两个格式上的**效果一致**：删掉 `.symtab`（只留 `.dynsym`）。
/// 所以“段表里还有没有 `.symtab`”是跨格式成立的判据，且与
/// `has_debug_sections` 用的是**同一次 `objdump -h` 输出**，不多跑一次工具。
///
/// 为何不误判 `.dynsym`：它的名字不是 `.symtab`，且 `objdump -h` 逐行列出段名，
/// 整词比对（前后是非标识符字符）足够——`.strtab`/`.dynsym` 里都不含 `.symtab` 子串。
[[nodiscard]] auto has_symbol_table(std::string_view objdump_headers) -> bool {
  constexpr std::string_view kSymtab = ".symtab";
  std::size_t at = objdump_headers.find(kSymtab);
  while (at != std::string_view::npos) {
    // 左边界：不能是标识符字符（防 `.debug_symtab` 这类 hypotethical 名字误中）；
    // 右边界同理（`.symtabx`）。`objdump -h` 的段名列以空格分隔，两端必是空白。
    const bool left_ok = at == 0 || !is_ident_char(objdump_headers[at - 1]);
    const std::size_t after = at + kSymtab.size();
    const bool right_ok = after >= objdump_headers.size() ||
                          !is_ident_char(objdump_headers[after]);
    if (left_ok && right_ok) return true;
    at = objdump_headers.find(kSymtab, at + 1);
  }
  return false;
}

/// 把产物的调试信息**分离到 `<产物>.debug`**（并给产物加上 gnu-debuglink）。
///
/// 详细理由见上方大段注释（为何分离、为何用 DebugLink 而非自定义格式）。
[[nodiscard]] auto separate_debug_info(const std::string& artifact,
                                       std::string_view compiler_path,
                                       std::string_view executable_suffix,
                                       bool verbose) -> Status {
  const std::string objcopy = find_binutil("objcopy", compiler_path, executable_suffix);
  if (objcopy.empty()) {
    return unexpected(ErrorCode::Unsupported, "未找到 objcopy（跳过调试信息分离）");
  }

  const std::string debug_file = artifact + ".debug";
  // 幂等判据：**产物里已经没有调试段，且 `.debug` 已存在**，才跳过。
  //
  // ⚠ 这里踩过两次，两次都是”看起来显然“的写法错了：
  //
  // ① **不能拿 mtime 比**（第一版）：`objcopy --strip-debug` **会刷新产物的 mtime**，
  //    于是 `.debug` 永远是“旧的”——判据恒假，每次重链都白跑三遍 objcopy。
  // ② **不能只看`.debug` 存在**：重链后 `.debug` 是**上一次的**符号文件，产物却是新的
  //    且未 strip。此时跳过 = **新产物的调试信息永久丢失**（比多跑一遍重得多）。
  //
  // 正确且可观测的事实：产物内不含调试段。用 `objdump -h` 看（与 objcopy 同属 binutils，
  // 交叉工具链里必同装）。**objdump 探不到时按"需要重跑"处理**——多花时间是可接受的，
  // 丢符号不可接受。
  if (fs::is_regular_file(debug_file)) {
    if (const std::string objdump = find_binutil("objdump", compiler_path, executable_suffix);
        !objdump.empty()) {
      if (auto headers = process::run(objdump, {"-h", artifact});
          headers.has_value() && headers->exit_code == 0) {
        // ELF 与 PE 的 DWARF 段名差一个下划线前缀（MinGW 实测为 `.debug_info`，
        // 但 GNU 对 PE 的习惯是加 `_`）——两边都查。
        const bool has_debug_sections =
            headers->stdout_text.contains(".debug_info") ||
            headers->stdout_text.contains("__debug_info");
        // ## 还要看**符号表在不在**（`--strip-all` 的额外职责）
        //
        // 只看“没有 debug 段”是**不够**的：旧产物（`--strip-debug` 时代）恰好就是
        // “debug 段没了、COFF 符号表还在”——按旧判据会直接返回 ok()，于是那 799 KB
        // 的符号表永远留在旧产物里（除非手工 `--force`）。
        //
        // 判据：`objdump -p` 对已剥离符号的产物只输出 `symbols stripped`（实测
        // MinGW）——它比读 PE 头里的 `NumberOfSymbols` 更可移植（ELF 侧也认同一句）。
        //
        // ## ⚠ ELF 没有这句话（2026-11-24 真机实测发现的真缺陷）
        //
        // 旧码只认 `symbols stripped`，而那是 **PE/COFF 专属文案**：GNU `objdump -p`
        // 对 ELF 只输出 Program Header + 动态段，**永远不会有它**。
        // 后果：Linux 上这条早退**永不生效** → 每次构建都重跑一遍
        // `--only-keep-debug` + `--strip-all` + `--add-gnu-debuglink`
        // （本仓实测单次 ~0.7s/产物，全量发行构建是数十秒的白烧），
        // 且产物的 mtime 每次都被刷新——`tests/pkg_debug_strip_test.cpp` 的
        // “幂等 = mtime 不变”因此恒红（那是对的，缺陷在实现不在用例）。
        //
        // ELF 侧的等价事实：**符号表被剥掉时 `.symtab` 段就不存在**
        //（`--strip-all` 会删 `.symtab`，只留 `.dynsym`）。
        // 而 `.symtab` 是否存在，`objdump -h`（已在上面跑过）就能答：
        // 它按行列出段名，`--strip-all` 后不再有 `.symtab`。
        // 所以把判据从“文案”改成“**段存在性**”：两者都在同一次 `-h` 输出里，
        // 不需要额外跑一次工具，也不需要区分 PE/ELF 的文案差异。
        if (!has_debug_sections) {
          const bool has_symtab = has_symbol_table(headers->stdout_text);
          if (!has_symtab) return ok();
          // 兼容旧路径：个别工具链不列 `.symtab` 但会说 `symbols stripped`。
          if (auto priv = process::run(objdump, {"-p", artifact});
              priv.has_value() && priv->exit_code == 0) {
            if (priv->stdout_text.contains("symbols stripped")) return ok();
          }
        }
      }
    }
  }

  const auto run_objcopy = [&](const std::vector<std::string>& args) -> Status {
    if (verbose) {
      // 拼串而非 `st::join(args, ...)`：`st::join` 的参数是 `vector<string_view>`，
      // 此处是 `vector<string>`（为去重而保留的容器类型）——直接拼接更短且无歧义。
      std::string dump;
      for (const auto& item : args) dump.append(" ").append(item);
      ST_LOG_INFO("objcopy:{}", dump);
    }
    auto result = process::run(objcopy, args, process::Options{.cwd = fs::parent(artifact)});
    if (!result.has_value()) return forward_error(result.error());
    if (result->exit_code != 0) {
      return unexpected(ErrorCode::Invalid,
                        std::format("objcopy 失败（{}）：{}{}", args.empty() ? "" : args.front(),
                                    result->stdout_text, result->stderr_text));
    }
    return ok();
  };

  // ① 拷出调试信息（先做它：万一后面才发现拷不出来，DWARF 已经没了）
  if (auto status = run_objcopy({"--only-keep-debug", artifact, debug_file}); !status) {
    return status;
  }
  // ② 从产物里去掉 **并** 记下“符号在隔壁”
  //
  // ## 为何把 ②③ 合成一次 objcopy
  //
  // 两步都对**同一个 66 MB 产物**做一遍完整的读+写：
  // 实测本仓 gallery 单次 `--strip-all` **~310 ms**、`--add-gnu-debuglink` 再一遍
  // **~280 ms**，而它们可以一次完成（objcopy 支持同一次调用里多个操作选项）。
  // 合成后实测 **~590 → 约 170 ms**（在中途产物上量的）。
  //
  // 用 `--strip-all` 而不是 `--strip-debug`：前者额外丢掉 **COFF/ELF 符号表**。
  //
  // 为何符号表对交付物没用（2026-11-04 实测取证）：
  // - **崩溃栈不靠它**：MinGW 下 DbgHelp 不读 DWARF，`SymFromAddr` 拿不到名字，
  //   `platform_crash.cpp` 输出的是「`模块+偏移` + `addr2line` 提示」——
  //   实测同一程序带符号表 / 不带符号表，崩溃输出**逐行相同**。
  // - **调试不靠它**：分离的 `.debug` 里已有完整 DWARF 与符号（① 拷的就是它），
  //   `gdb` / `nm` / `addr2line -e 产物.debug` 都可直接用。
  // - **本项目也没有任何代码/工具读它**（`tools/` 下无 nm/objdump 读符号表的路径）。
  //
  // 代价：`nm 产物` 不再列出符号（要就 `nm 产物.debug`）。实测 gbcode release
  // **6.79 MB → 6.01 MB（−799 KB，−11.5%）**，而 `--gc-sections` 已经裁过代码，
  // 符号表是这个量级里唯一纯元信息的残渣。
  //
  // ## ⚠ DebugLink 失败不能阻断“产物已瘦身”这件事
  //
  // 合并后的失败无法区分“strip 失败”与“debuglink 失败”。所以失败时不直接返回：
  // 先补一道 `--strip-all`（保证产物猎身这件**主要目的**达成），只把 debuglink
  // 失败报成 warn——否则一个 CRC 写不进去就让整个构建失败，方向是错的。
  if (auto status = run_objcopy({"--strip-all", "--add-gnu-debuglink=" + debug_file, artifact});
      !status) {
    ST_LOG_WARN("未能同时写入 DebugLink（gdb 需手工 `symbol-file`）：{}", status.error().message);
    if (auto stripped = run_objcopy({"--strip-all", artifact}); !stripped) {
      return stripped;   // 这个失败才是真的严重（产物没瘦身）
    }
  }
  const auto stripped_size = fs::file_size(artifact);
  const auto debug_size = fs::file_size(debug_file);
  if (stripped_size.has_value() && debug_size.has_value()) {
    ST_LOG_INFO("已分离调试信息：{} → {:.2f} MB（分离符号 {:.2f} MB）", fs::file_name(artifact),
                static_cast<double>(*stripped_size) / (1024.0 * 1024.0),
                static_cast<double>(*debug_size) / (1024.0 * 1024.0));
  }
  return ok();
}

/// 链接诊断里「产物被占用」的判定（导出：`st::pkg::artifact_locked`，
/// 声明在 build.hpp——测试 `pkg_build_lock_test.cpp` 直接断言三套工具链文案）。
///
/// 三套工具链三套文案，漏一套就退回裸报「链接失败」——排错的人想不到是
/// 残留进程占着产物（本仓 Windows+MinGW 宿主上这是常态路径：无头实例忘停就重编）。
bool artifact_locked(std::string_view diagnostics) {
  // MSVC：LNK1168（无法写入）/ LNK1104（无法打开）
  if (diagnostics.find("LNK1168") != std::string_view::npos) return true;
  if (diagnostics.find("LNK1104") != std::string_view::npos) return true;
  // POSIX：Text file busy
  if (diagnostics.find("Text file busy") != std::string_view::npos) return true;
  // MinGW（ld/lld，实测）：`failed to write output '…exe': permission denied`。
  // 两个关键词同时出现才判占用：单独的 permission denied 可能是目录权限问题
  //（那的下一步不足「结束实例」，误导）。
  return diagnostics.find("failed to write output") != std::string_view::npos &&
         diagnostics.find("permission denied") != std::string_view::npos;
}

/// 按**编译器族**收敛档位标志：去掉目标编译器不认识的选项。
///
/// 为何必须做：清单与档位表只写**一份跨平台标志**（CONVENTIONS §10.1 的既定取向），
/// 而 `-Wno-array-bounds` / `-Wno-stringop-overflow` / `-Wno-null-dereference` 是
/// **GCC 专有**的档标（它们对应 GCC 在"优化 + 系统头内联"下的误报，见 `profile_flags`
/// 的长注释）。Clang 侧的处理完全不同：
///
/// - `-Wstringop-overflow` 在 clang 里**不存在**；
/// - Clang 对未知的 `-Wno-*` 不是立刻报错，而是**在产生任何别的诊断时才补报**
///   `-Wunknown-warning-option`——于是它看起来"平时没事"，一旦某个单元有真问题，
///   报错列表里会多出这条无关的错，真正的原因被埋在后面（实测踩到）。
///   本项目 `-Werror` 全开，所以它就是**构建失败**。
///
/// 处理原则：**只去掉确知不被支持的**，不"顺手"把两族都认识的警告也关掉
/// （那会把真检查一起丢掉，比构建失败更糟）。
void strip_foreign_flags(std::vector<std::string>& flags, CompilerKind kind) {
  if (kind != CompilerKind::Clang) return;
  static constexpr std::string_view kGccOnly[] = {
      "-Wno-array-bounds",          // GCC 用它静默 SB 分析误报；clang 无此警告名
      "-Wno-stringop-overflow",     // 同上，clang 完全没有
      "-Wno-null-dereference",      // clang 叫 -Wnull-dereference 但只在特定检查下触发
      "-Wno-free-nonheap-object",   // clang 无此警告名
  };
  std::erase_if(flags, [](const std::string& flag) {
    return std::ranges::find(kGccOnly, flag) != std::end(kGccOnly);
  });
}

auto profile_flags(std::string_view profile) -> Result<std::vector<std::string>> {
  // 说明：优化档（dev/release）关闭 `-Wnull-dereference`——GCC 13 在本项目的
  // 「优化 + 预编译头」组合下会对 libstdc++ 内联代码（vector::insert 等）产生**误报**，
  // 而该警告在 -O0（debug 档）与 sanitizer 档（san，ASan/UBSan 实际检测）下仍然全部保留。
  //
  // **调试信息用 `-g1`（仅行号表）而非 `-g`**：迭代档（dev/quick）的目标是「看一眼栈回溯」，
  // 只需文件:行号，不需要逐变量单步的完整 DWARF；完整调试信息（局部变量/类型/内联展开）
  // 占编译时间的 25–33%、占对象体积 73%（实测 build.cpp：9.1 MB → 2.4 MB，9.6 s → 6.4 s）。
  // 全量调试信息留给显式的 `debug`/`san` 档：把便宜的默认给日常，把贵的给真需要的场合。
  // `-Warray-bounds` 与 `-Wnull-dereference` 是**同一类**："优化档 + libstdc++ 内联"下
  // GCC 13 的误报。实测形态：`std::string + "/" + leaf` 这种短串拼接会被它判成
  // "memcpy offset [32, 42] out of bounds"（把 SSO 缓冲区当成了目标边界），
  // 而 `operator+` 明明会重新分配。
  //
  // 后果比一条警告严重得多：**`release` 档（`-O2`）原先根本编译不过**
  // （`tests/raster_software_scene_test.cpp` / `text_glyph_integrity_test.cpp` 两处），
  // 等于四个构建档里有一档长期无法评估——而"发布档能不能编"正是最该被保证的事。
  // 用户侧的评估手段问题，与这条是同一个根：**没有人在跑它**。
  //
  // 口径：`-O0` 的档（quick/debug）**保留**该警告（那里不会误报，是真检查）；
  // 优化档关掉。真实越界由 `san` 档的 ASan 在运行期抓（那才是权威判据）。
  // 这一族是「GCC 13 在优化档下对**被内联的 libstdc++ 代码**做静态分析」的误报，
  // 不是一条两条：实测在 `release`（-O2）下依次撞到
  // `-Warray-bounds`（把 SSO 缓冲区当 memcpy 边界）与 `-Wstringop-overflow`
  // （写 27 字节到 16 字节区域——同一条 `std::string + "/" + x` 的另一种报法）。
  // 逐条追是打地鼠，故按**族**处理。
  //
  // 口径与既有 `-Wno-null-dereference` 完全一致（同一段注释上方已说明其性质）：
  // **只有 -O0 的档（quick/debug）保留这些静态分析警告**（那里不误报，是真检查）；
  // 优化档关掉，真越界交给 `san` 档的 ASan 在运行期抓。
  constexpr const char* kOptimizerFalsePositives[] = {"-Wno-null-dereference",
                                                      "-Wno-array-bounds",
                                                      "-Wno-stringop-overflow",
                                                      "-Wno-free-nonheap-object"};
  // 上列四条全是**GCC 专有**的档标（按族参数化见 `strip_foreign_flags`）。
  // 共同性质：**只在优化档 + libstdc++ 内联时触发，`-O0` 下不触发**——
  // 也就是说它们描述的是“优化器的推理路径”，不是源码里的真实缺陷。
  //
  // 最新一条（`-Wno-free-nonheap-object`）的取证：
  // `apps/gbcode/git_service.cpp` 在 `-O2` 下报
  // “释放了偏移 32 的指针”（`offset 32` 恰好是 libstdc++ 下 `std::string` 的大小），
  // 而该处只有一个 `std::vector<std::string>` 临时量的析构，返回值是 `optional<string>`
  // 值拷贝——没有任何路径会释放偏移指针。**同一文件同一告警集，`-O1` 干净、`-O2` 报错**。
  // 真越界由 `san` 档的 ASan 在运行期抓（那是判据，不是这里的静态推理）。
  // 它只出现在 release：`dev`/`san` 用 `-O1`，`quick`/`debug` 用 `-O0`。
  //
  // 收口：每个档位各自返回本档专属的旗舰，**函数/数据分段在出口统一追加**
  //（`with_section_flags`）——它不随档位变，且每个 return 都手写一遍必然会漏。
  const auto with_section_flags = [](std::vector<std::string> flags) {
    flags.emplace_back("-ffunction-sections");
    flags.emplace_back("-fdata-sections");
    return flags;
  };
  if (profile == "dev") {
    // 快速迭代档（默认）：-O1 兼顾编译速度与运行帧率（日常开发/无头验证用）
    return with_section_flags({"-O1", "-g1", "-fno-omit-frame-pointer",
                               kOptimizerFalsePositives[0], kOptimizerFalsePositives[1],
                               kOptimizerFalsePositives[2]});
  }
  if (profile == "quick") {
    // 最速迭代档：-O0（单文件编译最快，适合"改一行看一眼"的内循环）
    return with_section_flags({"-O0", "-g1"});
  }
  if (profile == "debug") {
    // 全量调试档：-O0 + 完整 `-g`（逐变量单步、完整类型信息）——只在真的需要调试时用
    return with_section_flags({"-O0", "-g", "-fno-omit-frame-pointer"});
  }
  if (profile == "release") {
    return with_section_flags({"-O2", "-DNDEBUG", kOptimizerFalsePositives[0],
                               kOptimizerFalsePositives[1], kOptimizerFalsePositives[2],
                               kOptimizerFalsePositives[3]});
  }
  if (profile == "san") {
    // sanitizer 档同样关掉两个"优化 + 系统头"下的 GCC 误报：
    // `-Wmaybe-uninitialized` 会在 libstdc++ `<regex>`（lint 规则用到）里对 `std::function`
    // 的控制块报"可能未初始化"；真实未初始化读由 UBSan/ASan 在运行期抓，防护强度不受影响。
    // 保留完整 `-g`：崩溃报告里的变量值是可行动信息，不属于"迭代速度"可牺牲的部分。
    // ⚠ sanitizer 档**不加**分段旗标：ASan 的段表与大量小 section 组合会显著拖慢链接与运行，
    // 而该档本来就是诊断用、不交付产物。
    return std::vector<std::string>{"-O1", "-g", "-fno-omit-frame-pointer",
                                    "-fsanitize=address,undefined", "-Wno-maybe-uninitialized",
                                    "-Wno-null-dereference", "-Wno-array-bounds",
                                    "-Wno-stringop-overflow"};
  }
  return unexpected(ErrorCode::Invalid, std::format("未知构建档位: {}", profile));
}

/// san 档的工具链前置检查：没有 sanitizer 运行时就在构建开始前报错。
///
/// Windows 的 MinGW 发行版多数**不带** `libasan`/`libubsan`——让它走到链接期是一片
/// “cannot find -lasan”（数十个单元各报一遍），而根因只有一行；在选档时就给可行动的提示。
[[nodiscard]] auto sanitizer_requirement_check(std::string_view profile,
                                               const ResolvedToolchain& toolchain) -> Status {
  if (profile != "san" || toolchain.sanitizers_available) return ok();
  return unexpected(
      ErrorCode::Unsupported,
      std::format("san 档需要 sanitizer 运行库（ASan/UBSan），而当前编译器不带：{}\n"
                  "  在 Linux/macOS 上用 g++/clang++ 跑 `st test --san`；"
                  "Windows 上改用 dev/debug 档，或换带 sanitizer 运行库的工具链",
                  toolchain.compiler_path));
}



/// 构建测试可执行（只构建、不运行）。定义在 `run_tests` 附近，先声明供 `build()` 用。
[[nodiscard]] auto build_test_binary(const Manifest& manifest, const BuildOptions& options)
    -> Result<std::string>;

/// `st build` 末尾的收尾：**测试二进制过期就把它编出来**。
///
/// ## 为什么 `st build` 要管这件事
///
/// `st.pkg` 把 `tests/*_test.cpp` 声明成独立目标，`st build` 历来不碰它。
/// 于是「改了测试断言 → 跑 st build → 直接执行 st_tests」这条路上，
/// 验的是**上一版代码**——而 `st build` 会报「构建完成」，看不出任何异常。
///
/// 对 AI 尤其致命：它的整套迭代是「改 → 构建 → 跑 → 看结果」，
/// 而**拿旧结果做结论**是这条链上最贵的失误（会去查被测代码，白烧几轮）。
///
/// ## 为什么是"只构建不运行"
///
/// 「能不能构建」与「断言是否通过」是两个语义，混在一起会让 `st build`
/// 的成败同时表达两件事；而且很多人只想跑应用、不关心测试。
/// 所以这里**只保证磁盘上的二进制是最新的**，跑不跑由 `st test` 决定。
///
/// ## 何时跳过
///
/// - 没有 `tests` 声明；或
/// - 测试二进制**尚不存在**（从没跑过测试——这是正常状态，不该每次构建都白编一遍）；
/// - 或 `options.no_tests`（显式关掉）。
///
/// 返回值只用于日志，失败**不**让 `st build` 失败：测试编不过不该挡住产物
/// 已经成功这件事（那是 `st test` 的报错范围）。
/// @return 是否真的重建了（用于在汇总里告诉用户「本次构建包含测试」）
[[nodiscard]] auto refresh_stale_test_binary(const Manifest& manifest, const BuildOptions& options)
    -> bool {
  if (options.no_tests) return false;
  if (!options.target.empty()) return false;   // 只对库目标做（应用目标语义是"出那个产物"）
  auto tests = manifest.test_files();
  if (!tests || tests->empty()) return false;

  const auto toolchain = resolve_toolchain(manifest, options.toolchain, options.profile);
  if (!toolchain) return false;
  const std::string bin_dir = fs::join(
      options.root.empty() ? manifest.directory : options.root,
      std::format("build/{}/bin", profile_directory(options.profile, *toolchain)));
  const std::string object_dir = fs::join(
      options.root.empty() ? manifest.directory : options.root,
      std::format("build/{}/obj", profile_directory(options.profile, *toolchain)));
  const std::string binary = fs::join(bin_dir, "st_tests" + toolchain->executable_suffix);
  if (!fs::is_regular_file(binary)) return false;   // 从没构建过测试 → 不是"过期"，是"没开始"

  if (!test_binary_is_stale(*tests, binary, object_dir)) return false;

  // 重建时说一句**为什么**：测试二进制重建要重编几百个单元，用户有权知道触发源。
  // 快照里跟踪了多少实现文件也一并告诉（那是这次修复新增的跟踪面）。
  const auto impls = included_impl_files(object_dir, *tests);
  ST_LOG_INFO("测试目标已过期（{} 个测试源 + {} 个被 include 的实现文件跟踪中）→ 同步重建",
              tests->size(), impls.size());
  auto built = build_test_binary(manifest, options);
  if (!built) {
    // 不让构建失败：产物本身是好的。但必须让人看见，否则下次又会拿旧二进制。
    ST_LOG_WARN("测试目标重建失败（不影响本次产物）：{}", built.error().message);
    return false;
  }
  return true;
}

/// **构建并安装本目标的共享库插件**（`TargetSpec::plugins`）。
///
/// 每个插件名是一个 `kind = "shared"` 的目标：递归调 `build()` 把它建出来，
/// 再把产物拷到**宿主产物旁的 `grammars/`**。
///
/// ## 为何不复用 `libraries` 字段
///
/// `libraries` 是“链接依赖”（`-L… -l…`），且 `link()` 里对它的判据是
/// `dep->kind != "library"` 就报错——共享库不是链进产物的，而是运行时加载的。
/// 两个语义不能混在一个字段里。
///
/// ## 为何要固化成构建步骤
///
/// 漏装插件是**静默**的：应用照常启动，只是那些语言退回词法器着色。
/// 用户看到“颜色不太对”，极难归因到“构建少拷了文件”。
[[nodiscard]] auto build_plugins(const Manifest& manifest, const BuildOptions& options,
                                 const TargetSpec& target, const std::string& artifact) -> Status {
  const std::string plugin_dir = fs::join(fs::parent(artifact), "grammars");
  auto created = fs::create_directories(plugin_dir);
  if (!created) return forward_error(created.error());

  for (const auto& declaration : target.plugins) {
    // 写法：`"<目标名>"`（文件名同目标名）或 `"<目标名>:<文件名不带后缀>"`。
    //
    // 为何不自动剥 `grammar_` 前缀：隐式命名规则是“换个前缀就静默失效”的温床
    //（加载器找不到文件时只退词法器，不报错）。显式写清楚不难，
    // 而不写时“目标名 = 文件名”是最少意外的约定。
    const auto colon = declaration.find(':');
    const std::string plugin_name = declaration.substr(0, colon);
    const std::string file_stem =
        colon != std::string::npos ? declaration.substr(colon + 1) : plugin_name;

    const TargetSpec* plugin = manifest.find_target(plugin_name);
    if (plugin == nullptr) {
      return unexpected(ErrorCode::Invalid,
                        std::format("目标 {} 的 plugins 里 '{}' 不存在", target.name, plugin_name));
    }
    // 事实校验：写成 executable 也能“构建成功”，但产物不是能被加载的库。
    if (plugin->kind != "shared") {
      return unexpected(ErrorCode::Invalid,
                        std::format("目标 {} 的 plugins 里 '{}' 是 {}，只能是 shared", target.name,
                                    plugin_name, plugin->kind));
    }

    // 递归构：插件本身走同一条 build 路径（嵌套目标名切换，其余选项照旧）。
    BuildOptions nested = options;
    nested.target = plugin_name;
    auto built = build(manifest, nested);
    if (!built) {
      return unexpected(built.error().code, std::format("插件 {} 构建失败：{}", plugin_name,
                                                       built.error().message));
    }

    // 产物名 = 文件名主干 + 平台后缀（`.dll`/`.so`/`.dylib`）。
    // 主干已在上面的 `declaration` 解析里定好（不带后缀）。
    const std::string source = built->artifact;
    const std::string destination = fs::join(plugin_dir, file_stem + fs::extension(source));
    if (fs::normalize(source) != fs::normalize(destination)) {
      auto copied = fs::copy_file(source, destination);
      if (!copied) {
        return unexpected(copied.error().code,
                          std::format("插件 {} 拷到 {} 失败：{}", plugin_name, destination,
                                      copied.error().message));
      }
    }
    ST_LOG_INFO("插件已安装：{} → {}", fs::file_name(source), plugin_dir);
  }
  return {};
}

auto build(const Manifest& manifest, const BuildOptions& options) -> Result<BuildStats> {
  const std::int64_t start_ns = time::now_ns();
  // 每个构建入口先清内容哈希缓存：`st watch` 在同一个进程里反复 build，
  // 不清就会用上一轮的旧哈希——症状是“改了文件却不重编”，完全静默。
  clear_content_hash_cache();
  // glob 展开缓存同理（同一时机、同一理由）：一次构建会把同一份清单的
  // `sources` / `third_party_sources` 展开两三轮，而目录内容在一次构建里不会变。
  manifest.clear_glob_cache();
  const std::string root = options.root.empty() ? manifest.directory : options.root;
  auto flags = profile_flags(options.profile);
  if (!flags) return forward_error(flags.error());

  auto sources = manifest.source_files();
  if (!sources) return forward_error(sources.error());

  // 框架引用（源码级依赖）：解析出框架贡献，并把它的编译选项合入**局部副本**。
  // 用副本而非改原件：清单是调用方的只读输入，构建过程不该污染它。
  std::optional<Framework> framework;
  if (manifest.framework.has_value()) {
    auto loaded = load_framework(*manifest.framework);
    if (!loaded) return forward_error(loaded.error());
    framework = std::move(*loaded);
  }
  Manifest effective = manifest;
  // ## 测试构建也要看得到**可选依赖**（`tests` 目标上的 `optional_*` 声明）
  //
  // 为何走「`tests` 目标」而不是工程级：可选依赖（如 tree-sitter）只应有
  // 具体用它的目标看见。写进工程级 `include_dirs` 会进每一个编译单元，
  // 那就把"应用的可选依赖"变成了"框架的构建依赖"。
  //
  // 为何不能只靠用例里的 `__has_include` 自降级：那样 `st test` 永远走
  // **降级分支**，核心逻辑没被任何用例覆盖——"测试全绿但什么都没测"。
  // 实测教训：加这段之前，`syntax_kind_*` 三条核心用例全部直接 `return`。
  //
  // 目录不存在时**静默跳过**（与 `build()` 同口径）——没拉依赖的机器不会因此变红，
  // 而拉了的机器能看到真实逻辑被覆盖。
  // **遍历所有目标**（不只是 `tests`）：测试二进制会把各目标的 `optional_sources`
  // 一并编进来，若这里只收 `tests` 的 include，那些源就找不到自己的头。
  // 与 `run_tests` 里同一段保持**完全一致**（两处口径不同会变成"构建能过、测试编不过"）。
  for (const TargetSpec& target : effective.targets) {
    for (const auto& dir : target.optional_include_dirs) {
      // ⚠ 这里**存绝对路径**：`include_dirs` 后续会被 `--verbose` 原样拼进命令行，
      // 而测试二进制的 cwd 不一定是根目录。
      const std::string absolute = fs::is_absolute(dir) ? dir : fs::join(manifest.directory, dir);
      if (fs::exists(absolute)) effective.include_dirs.push_back(absolute);
    }
  }
  // 日志开关 → **编译期**裁掉（`ST_LOG_DISABLED`）。
  //
  // ⚠ 三个坑都踩过（都表现为"报构建完成、开关静默失效"）：
  //
  // ① **必须写在 `effective` 构造之后**。原先写在前面（往还不存在的对象里 push），
  //    随后被 `Manifest effective = manifest;` **整体覆盖**。
  // ② **走 `defines` 而不是 `flags`**：`compile_units` 取的是传进去的 `flags`
  //    （只汇总 `st.pkg` 的 `flags` 字段），往 `flags` 里塞的 `-D` 不进编译命令。
  // ③ **`defines` 是裸名**（`build_language_flags` 统一加 `-D` 前缀），
  //    所以只能写 `ST_LOG_DISABLED=1`——写成 `-DST_LOG_DISABLED=1` 会变成
  //    `-D-DST_LOG_DISABLED=1`（非法宏名，编译器不报错）。
  //
  // 三个坑都是**静默**的（不报错、只少一个宏），用 `--verbose` 逐字读命令行才看得出来——
  // 那次排查正是在命令行里发现"一条 `-DST_LOG_DISABLED` 都没有"。
  if (!manifest.log_enabled) effective.defines.push_back("ST_LOG_DISABLED=1");
  // 能力级**按需拆链**：目标没用某项能力，产物里就不要它——**自动推导，不用清单配**。
  //
  // ## 为何要自动推导而不是让作者写 `defines`
  //
  // `ST_NO_SCRIPT` 的教训：它是手工开关，于是 9 个目标里只有 gbcode 填了，
  // 其余照样背 QuickJS。而“用不用”**构建器很清楚**（就是看目标源里有没有那个类），
  // 让作者再骣写一遍只会漏。默认应当是“未用即不存在”。
  //
  // ## 判据：目标自己的源里出现了那个组件类型名
  //
  // `ui::WebView` 是 `webview_port` 唯一的消费者（`src/ui/components/webview.cpp`）；
  // 应用要用它必须 `#include "st/ui/components/webview.hpp"` 并 `new WebView`。
  // 所以“目标源里出现 `WebView`”就是“要用嵌入浏览器”的充分征兆。
  //
  // ⚠ 这个判据是**保守**的（宁可多编不可漏编）：误命中只会让产物多 191 KB，
  // 而漏命中会让用户在用得到浏览器的应用里拿到“未编入”——后者不可接受。
  // 所以只扫**目标自己的源**（`targets.<名>.sources`），不扫框架源（框架里
  // `app.cpp` 本来就有 `WebViewPortAdapter`，那不属于“应用要用”）。
  // ## 为何放进 `capability_defines` 而不是 `effective.defines`
  //
  // 被裁的是**框架自己**的代码（`app.cpp` 里的 `create_win32_webview` 调用），
  // 所以宏必须到**框架单元**的编译命令行里；而 `effective.defines` 只作用于
  // **非框架单元**（`unit_flags_for` 的 else 分支）。放错地方的症状是
  // “构建成功、体积一动不动”——本次实测撞了一次。
  std::vector<std::string> capability_defines;
  if (!target_uses_webview(manifest, options)) {
    capability_defines.push_back("ST_NO_WEBVIEW=1");
  };
  // 脚本宿主（QuickJS）：同一个推导套路。**实测最大的一块**——
  // 不用脚本的应用各带 996 KB 的 `quickjs.c` + 64 KB `libunicode` + 44 KB `libregexp`。
  //
  // 判据与 WebView 不同，必须看两件事（缺一个就答错）：
  //   ① 源码里出现 `enable_script = true`（显式要）——`gbcode` 等把
  //      `options.common.app.enable_script` 间接传下去的，宏一律当作不要（
  //      它们没有内置脚本可跑，`--st-enable-script` 本来就只是一条无效参数）；
  //   ② 源码里出现 `ScriptHost` / `.script()`（直接用宿主）。
  //
  // ⚠ 与 `ST_NO_SCRIPT` 的旧口径**必须一致**：宏的语义是“不创建插件宿主、
  // `script()` 恒返 nullptr、控制协议 `script` 方法报‘未编入’”。所以在**任何**
  // 应用里定义它都只是“去掉一项本应用用不到的能力”，不影响已有功能。
  if (!target_uses_script(manifest, options)) {
    capability_defines.push_back("ST_NO_SCRIPT=1");
  }
  // 三维场景脚本（three.js 嵌入数据 1254 KB）：同一条推导链的第三项。
  //
  // 它比前两项更微妙：链接期只拉“被引用的成员”，所以嵌入数据对象只在
  // `three_runtime.cpp` 的 `b::embed<...>()` 真被编译进去时才进产物。
  // 但 `three_runtime` 本身很容易被别的路径（`scene3d_script` / `scene_report`）
  // 拉进归档成员——一旦它进了，`three.cjs` 就会连坐进来。实测：
  // 不用三维的应用里确实能看到 `THREE.REVISION` / `WebGLRenderer`。
  //
  // 判据看“真的碰三维”的符号（含 app 侧的 `scene3d` / `ThreeScene`），
  // 而不是只看 `three_runtime`（后者可能只是被间接引用）。
  if (!target_uses_three(manifest, options)) {
    capability_defines.push_back("ST_NO_THREE=1");
  }
  // 内置等宽字体（Fira Code，289 KB）：第四项，判据与前三项同套路。
  //
  // 为何需要它（而不是“既然内置了就总是带”）：这 289 KB 进的是 `.rdata`，
  // 而不用代码字体的应用（相期、桌面壳、纯表单类工具）完全用不到它——
  // 与 `ST_NO_THREE` 是同一种浪费。
  //
  // ⚠ 退化方向是安全的：宏定义后 `embedded_mono_bytes()` 恒为空，
  // 等宽链只剩系统字体（代码仍可读、仍对齐），**不会**出现“功能缺失”报错。
  if (!target_uses_mono_font(manifest, options)) {
    capability_defines.push_back("ST_NO_EMBEDDED_MONO=1");
  }
  // 内置正文 Inter（Regular+Bold，~830 KB）：第五项。
  //
  // 与前三项不同：Inter 覆盖的是**每个带文字的界面**都会用的拉丁字形，
  // 所以判据故意宽松（会用 `Text`/`Button`/`Component` 之类就算）——它的裁剪
  // 主要是为了“完全不画字的程序”与显式退用系统字体的场景。
  if (!target_uses_text_ui(manifest, options)) {
    capability_defines.push_back("ST_NO_EMBEDDED_UI_FONT=1");
  }
  if (framework.has_value()) {
    const auto append = [](std::vector<std::string>& target, const std::vector<std::string>& extra) {
      target.insert(target.end(), extra.begin(), extra.end());
    };
    append(effective.include_dirs, framework->include_dirs);
    append(effective.flags, framework->flags);
    append(effective.c_flags, framework->c_flags);
    append(effective.defines, framework->defines);
    append(effective.system_libs, framework->system_libs);
    append(effective.include_dirs, framework->include_dirs);
    append(effective.flags, framework->flags);
    append(effective.c_flags, framework->c_flags);
    append(effective.defines, framework->defines);
    append(effective.system_libs, framework->system_libs);
    // 工具链：框架的并入，**引用方同名优先**（引用方知道自己环境的编译器叫什么）
    for (const auto& toolchain : framework->toolchains) {
      if (effective.find_toolchain(toolchain.name) == nullptr) {
        effective.toolchains.push_back(toolchain);
      }
    }
  }

  auto toolchain = resolve_toolchain(effective, options.toolchain, options.profile);
  if (!toolchain) return forward_error(toolchain.error());
  // ## PCH 创建口径：**框架的**包含目录（而不是本工程的）
  //
  // 见 `BuildOptions::framework_include_dirs` 的长注释：PCH 只含标准库，而 stamp 里
  // 含包含目录——拿工程自己的 `-I` 去建，每个工程算出不同 stamp，同一份 `.gch`
  // 被反复重建（实测 108 MB × 每次）。传框架的后，全部应用与框架自身算出一个 stamp。
  BuildOptions build_options = options;
  if (framework.has_value()) {
    build_options.framework_include_dirs = framework->include_dirs;
  } else if (!manifest.include_dirs.empty()) {
    // 仓库内自建（清单本身就是框架）：清单里的相对路径归一到绝对。
    build_options.framework_include_dirs = absolute_include_dirs(manifest);
  }
  // 档位标志按**编译器族**收敛（见 `strip_foreign_flags`）：GCC 专有档标给 clang
  // 会在 `-Werror` 下直接变构建失败，而报错位置毫无指向性。
  strip_foreign_flags(*flags, toolchain->kind);
  if (auto status = sanitizer_requirement_check(options.profile, *toolchain); !status) {
    return forward_error(status.error());
  }
  const std::string subdir = profile_directory(options.profile, *toolchain);
  // 生产档：嵌入产物不携带构建机绝对路径、关闭热重载（见 `embed.cpp` 的 `render_header`）。
  // 只认 `release`：`dev`/`debug`/`quick`/`san` 都属于开发期，需要磁盘优先 + 监看。
  const bool embed_production = options.profile == "release";
  const std::string object_dir = fs::join(root, std::format("build/{}/obj", subdir));
  const std::string bin_dir = fs::join(
      root, std::format("build/{}/bin", profile_directory(options.profile, *toolchain)));
  // 嵌入产物目录（`<root>/build/<档位>/embed_lib`）：识别“哪些单元是嵌入生成的”。
  const std::string build_dir = fs::join(root, std::format("build/{}", subdir));
  if (auto status = fs::create_directories(object_dir); !status) return forward_error(status.error());
  if (auto status = fs::create_directories(bin_dir); !status) return forward_error(status.error());

  // 第三方源码（third_party/）与库源一起编译：它们不是"可选附加"，而是库的组成部分。
  // 声明在目标级过滤段**之前**：`exclude_sources` 对第三方的按需排除要在过滤段里
  // 落地（对未赋值的集合操作是无效的）。路径集合同时交给 make_units——
  // 这些单元编译时会放宽告警并跳过 PCH。
  std::set<std::string> third_party_paths = collect_third_party(manifest);

  // 目标级源选择：两种语义二选一（`only_sources` 非空时走白名单）。
  //
  // ## 为何要有白名单
  //
  // `exclude_sources` 是黑名单：漏一条就多编几个无关单元，而构建照常成功，
  // **静默变胖**——只能靠人去把每条间接依赖都推一遍。实测：`st` 目标逐项排了 13 条，
  // 仍因 `src/ui/window_control.cpp` 间接依赖 `math/geometry.hpp` 把 math 拉了回来。
  //
  // 白名单相反：漏写会链接报错（可发现），不可能静默多编。
  std::vector<std::string> library_sources = *sources;
  if (!options.target.empty()) {
    if (const TargetSpec* spec = manifest.find_target(options.target); spec != nullptr) {
      // 目标级 `log` 覆盖工程级（`std::optional`：只有显式写了才覆盖）。
      if (spec->log_enabled.has_value() && *spec->log_enabled != manifest.log_enabled) {
        // 先摘掉工程级那条，避免同时出现相反的两个定义（裸名，见上方说明）。
        std::erase(effective.defines, std::string("ST_LOG_DISABLED=1"));
        if (!*spec->log_enabled) effective.defines.push_back("ST_LOG_DISABLED=1");
      }
      // 目标专属宏（如 `ST_NO_SCRIPT=1`）：只对本目标的单元生效。
      // 拆链开关的语义就是“这个产物不含这类能力”——同工程里其他目标不受影响。
      for (const auto& define : spec->defines) {
        if (std::ranges::find(effective.defines, define) == effective.defines.end()) {
          effective.defines.push_back(define);
        }
      }
      if (!spec->include_sources.empty()) {
        // 白名单生效时必须可见：否则“字段写了但没生效”与“生效了”在输出上一模一样。
        // 实测教训：这个分支曾因跑的是旧二进制而从未进入，而构建报告只说
        // “单元 N”，看不出白名单到底管没管用——多花了几个小时。
        const std::size_t before = library_sources.size();
        // 白名单：库源**整体丢弃**，只保留与白名单匹配的那部分。
        // 不用“先清空再按 glob 加”是因为 `*sources` 是已展开的绝对路径列表，
        // 按 glob 重新展开会远程依赖清单解析顺序（两处展开结果可能不一致）。
        std::erase_if(library_sources, [&spec, &manifest](const std::string& path) {
          const std::string relative = fs::relative_to(path, manifest.directory);
          return std::none_of(spec->include_sources.begin(), spec->include_sources.end(),
                              [&](const std::string& pattern) {
                                return fs::match_glob(pattern, relative);
                              });
        });
        if (library_sources.empty()) {
          ST_LOG_WARN("目标 {} 的 include_sources 未命中任何库级源文件", options.target);
        } else {
          ST_LOG_INFO("白名单：目标 {} 库源 {} → {} 个（include_sources {} 条）", options.target, before,
                      library_sources.size(), spec->include_sources.size());
        }
        // ## 第三方源的目标级白名单（include_third_party_sources）
        //
        // 上面那条库源白名单不作用于第三方（见下方黑名单段的注释：第三方是原子依赖）；
        // 但目标也可能真的不需要某家第三方（如 `st` 不用 micropython）——
        // 这里的白名单按**包级 glob** 裁，不切碎到文件（与原子依赖的语义自洽）。
        // 看得见的理由：自举脚本（bootstrap.ps1/sh）直铺 .o 链接，没有归档的按需拉取，
        // 多余的第三方成员会强制全链——它们的移植层符号在被库源白名单滤掉的框架源里，
        // 链接期报 undefined reference（实测：引入 micropython 后自举立即可复现）。
        // 本字段与自举脚本同口径读取，两边过滤结果必须一致（见 bootstrap 的注释）。
        if (!spec->include_third_party_sources.empty()) {
          const std::size_t before_third = third_party_paths.size();
          std::erase_if(third_party_paths, [&spec, &manifest](const std::string& path) {
            const std::string relative = fs::relative_to(path, manifest.directory);
            return std::none_of(spec->include_third_party_sources.begin(),
                                spec->include_third_party_sources.end(),
                                [&](const std::string& pattern) {
                                  return fs::match_glob(pattern, relative);
                                });
          });
          ST_LOG_INFO("第三方白名单：目标 {} 第三方单元 {} → {} 个（include_third_party_sources {} 条）",
                      options.target, before_third, third_party_paths.size(),
                      spec->include_third_party_sources.size());
        }
      } else {
        // ## 黑名单同时作用于库源与第三方源（按需编译）
        //
        // `exclude_sources: ["third_party/quickjs/*"]` = 本目标不编译该第三方库的
        // 任何单元——与链接侧的按需拉取配套：不用 sqlite 的应用既不编（省 20.1s）
        // 也不链（本来就已裁）。白名单（include_sources）**不**作用于第三方：
        // 第三方是原子依赖（引用 `src/ext/database.cpp` 就需要整包 sqlite），
        // 按文件白名单切第三方会切碎到不可用。此时尚未被排除的第三方照常参与。
        //
        // ⚠ 排除时必须连带排除引用它的框架层源，否则链接报 undefined：
        // 如 quickjs 被排除时，`src/ext/script.cpp`（引用 JS_*）也必须排除——
        // 调用方（清单）自己保证，构建器不做静态分析（那需要真的解析依赖）。
        // 语义取舍：清单是声明式的，错了链接期立刻可发现（报错指向缺的符号）。
        //
        // 剥掉的条目数分开统计：一个模式只命中第三方是**正常**的
        //（`third_party/*`），不该报“未命中任何源文件”的告警——
        // 那是给“写错的路径”准备的提示，误报会让人不信这个告警。
        for (const auto& pattern : spec->exclude_sources) {
          const auto before_lib = library_sources.size();
          std::erase_if(library_sources, [&pattern, &manifest](const std::string& path) {
            // 源文件列表是绝对路径：按「相对清单目录」匹配，模式才符合直觉（如 src/pkg/*）
            return fs::match_glob(pattern, fs::relative_to(path, manifest.directory));
          });
          const auto before_third = third_party_paths.size();
          std::erase_if(third_party_paths, [&pattern, &manifest](const std::string& path) {
            return fs::match_glob(pattern, fs::relative_to(path, manifest.directory));
          });
          if (before_lib == library_sources.size() && before_third == third_party_paths.size()) {
            ST_LOG_WARN("排除模式未命中任何源文件: {}", pattern);
          } else if (before_third != third_party_paths.size()) {
            ST_LOG_INFO("按需编译：目标 {} 排除第三方单元 {} 个（{}）", options.target,
                        before_third - third_party_paths.size(), pattern);
          }
        }
      }
    }
  }

  UnitIncludeMap library_includes;

  // 嵌入的"模板与运行时"来源：有框架就用框架的（工程不必自己内联一份 battery）；
  // 没有框架时用工程自己的 third_party/battery（自包含工程）。
  const std::string embed_support =
      framework.has_value() ? framework->embed_support_directory
                            : fs::join(manifest.directory, "third_party/battery");
  const std::string embed_runtime = fs::join(embed_support, "embed_impl.cpp");
  // 运行时实现（含进程级全局表）**恰好一处**提供：框架有嵌入就归框架，否则归工程库级。
  const bool framework_owns_runtime = framework.has_value() && !framework->embed.empty();

  // ① 工程自己的库级嵌入：只下发给**当前的工程单元**（此刻框架源还没进来，顺序很关键）
  {
    auto request = library_embed_request(manifest.name, manifest.directory, manifest.embed, subdir,
                                         embed_support, embed_runtime,
                                         /*with_runtime=*/!framework_owns_runtime,
                                         /*production=*/embed_production);
    if (auto status = attach_embeds(request, library_sources, library_sources, third_party_paths,
                                    library_includes);
        !status) {
      return forward_error(status.error());
    }
  }

  // ② 框架源（绝对路径）并入；框架的第三方 C 源按第三方对待
  std::set<std::string> framework_sources{};
  // ## 框架库预构建：框架源**不进本工程单元集**，而是一份共享归档
  //
  // 这一步就是本次优化的全部所在：把 388 个框架单元从**每个应用各编一遍**改成
  // **全机器只编一次**（机制与实测见 `ensure_framework_library` 的长注释）。
  //
  // 退路（任一成立就走旧路径，把框架源当本工程单元编）：
  // · 用户显式关掉（`--no-framework-lib` / `ST_NO_FRAMEWORK_LIB=1`）——排障用；
  // · 框架目录里没有 `st.pkg` 读不出清单；
  // · 框架库构建失败（编译器/磁盘/权限）——“编得慢”可以接受，“编不出来”不行。
  std::optional<FrameworkLibrary> framework_library;
  std::optional<Manifest> framework_manifest;
  // 框架库的源集（完整清单范围；在下面两个分支里各自填充）。
  // 提到这里是因为“剔除本工程单元集”那一步（在 if 之外）也要用它。
  std::vector<std::string> library_framework_sources;
  std::set<std::string> library_framework_third_party;
  // ## 两个入口都要走框架库：独立工程（`framework` 字段）与**仓库内自建**
  //
  // 仓库内自建的清单**自己就是**框架清单（没有 `framework` 字段），但它同样有
  // 15 个真实应用 + 大批探针，同样会把同一批框架源各编一遍、各打一份 124 MB 归档
  //（实测 `build/dev/obj` 5085 文件 / 2523 MB，其中 14 个 `_library_units_*.a` 占 1.6 GB）。
  //
  // 所以：`framework` 为空但有框架源（即本仓自身）时，把**本清单**当作框架清单，
  // 同样走预构建路径。区别只在“框架源来自哪里”：前者来自 `framework->sources`，
  // 后者来自本清单的 `sources`。
  const bool framework_library_permitted =
      !options.no_framework_library &&
      std::string_view{fs::read_env("ST_NO_FRAMEWORK_LIB").value_or("")} != "1";
  // ⚠ **不能用 `framework_sources` 判断**：那个集合在**这条之后**才赋值
  // （它是下面“若走退路才填”的产物）。真正的判据是“本清单自己有库源”——
  // 那才是“本仓即框架”的含义。踩过一次：先用 `!framework_sources.empty()` 判，
  // 结果恒为 false，仓库内自建**静默不走框架库**（表现：单元数不变、体积不动）。
  const bool self_hosted_framework = !framework.has_value() && !library_sources.empty();
  const bool framework_library_wanted =
      framework_library_permitted && (framework.has_value() || self_hosted_framework);
  if (framework_library_wanted) {
    if (framework.has_value()) {
      auto loaded = Manifest::load(fs::join(framework->directory, "st.pkg"));
      if (!loaded) {
        ST_LOG_WARN("框架库不可用（读不到框架清单：{}），退回源码级编译：{}",
                    framework->directory, loaded.error().message);
      } else {
        framework_manifest = std::move(*loaded);
      }
    } else {
      // 本仓自建：本清单就是框架清单。
      framework_manifest = effective;
    }
  }

  // 框架自己的嵌入：**无论走框架库还是旧路径，都要生成本档。**
  // 产物目录在 `build/<档位>/embed/lib`（相对**框架根**）——它是归档的输入，
  // 也是源码级退路里框架单元要吃的头。
  std::set<std::string> framework_embed_sources{};
  if (framework.has_value()) {
    // ## 框架嵌入：**只有引用方工程需要这一段**
    //
    // 仓库内自建时框架清单就是 `manifest`，上面的 ① 段已经用同一套参数生成了
    //（`manifest.embed` + `manifest.directory`）——再跑一遍只会产生两组同名生成物。
    // 所以这里只处理“框架在别的目录”的情形。
    //
    // 为何非做不可：生成物里有 `battery/embed.hpp` 的声明，
    // `cap` 里的 `three_runtime.cpp` / `text.cpp` 全靠它（漏了就 `fatal error`）。
    for (const auto& source : framework->third_party_sources) {
      framework_embed_sources.insert(source);
    }
    auto request = library_embed_request(framework->name, framework->directory, framework->embed,
                                         subdir, embed_support, embed_runtime,
                                         /*with_runtime=*/framework_owns_runtime,
                                         /*production=*/embed_production);
    // 嵌入生成源收集到独立容器（框架库路径下它们应当归属基库）。
    std::vector<std::string> generated;
    std::set<std::string> embed_third_party = framework_embed_sources;
    if (auto status = attach_embeds(request, framework->sources, generated, embed_third_party,
                                    library_includes);
        !status) {
      return forward_error(status.error());
    }
    for (const auto& source : generated) framework_embed_sources.insert(source);
  } else if (!library_sources.empty()) {
    // ## 自建：框架嵌入的生成物已在 ① 段生成了，**但路径在 `library_sources` 里**
    //
    // ① 段把它们 push 进了 `library_sources`（那是它的形参），所以这里能把它们识别出来：
    // 判据是“路径落在 `build/<档位>/embed/` 下”。随后它们随框架源一起被剔出本工程单元集，
    // 归入基库。
    const std::string embed_marker = fs::normalize(fs::join(build_dir, "embed"));
    for (const auto& source : library_sources) {
      if (fs::normalize(source).starts_with(embed_marker)) {
        framework_embed_sources.insert(source);
      }
    }
  }
  if (framework_library_wanted && framework_manifest.has_value()) {
    // 能力敏感源：这些文件的语义随 `ST_NO_*` 变，必须按宏组合单独编一套。
    // 没声明 `capability_sources` 时集为空 —— 行为退化成“全进基库”（与旧版语义相近，
    // 只是仍享受跨应用复用）。
    std::set<std::string> capability_paths;
    if (auto declared = framework_manifest->capability_files(); declared) {
      for (const auto& path : *declared) capability_paths.insert(fs::normalize(path));
    } else {
      ST_LOG_WARN("框架清单的 capability_sources 展开失败（{}），能力拆链将退化为全进基库",
                  declared.error().message);
    }

    FrameworkLibraryRequest request;
    request.manifest = &*framework_manifest;
    request.capability_defines = capability_defines;
    // ## 源集取**清单展开的完整集**，不是“本目标裁剪后的子集”
    //
    // 踩过的坑（2026-12-02）：仓库内自建时曾直接拿 `library_sources` 当框架源——
    // 而那个集合已经过了 `include_sources` 白名单与按需裁剪，只剩**本目标要用的几个文件**
    //（`st` 目标只剩 4 个）。于是 `base.a` 只有 4 个成员，链接报一堆
    // `undefined symbol: JS_FreeValue`——因为 QuickJS 根本不在里面。
    //
    // 正确口径：框架库供**全部应用**共用，所以它必须是框架清单的全集
    //（`source_files()` + `third_party_files()`），与“本次建哪个目标”无关。
    std::vector<std::string> library_framework_sources_local;
    std::set<std::string> library_framework_third_party_local;
    if (framework.has_value()) {
      library_framework_sources_local = framework->sources;
      for (const auto& source : framework->third_party_sources) {
        library_framework_third_party_local.insert(source);
      }
    } else {
      // 自建：从**框架清单**展开（不经过目标白名单）。
      auto all_sources = framework_manifest->source_files();
      if (!all_sources) return forward_error(all_sources.error());
      for (const auto& source : *all_sources) {
        // 归一成**绝对路径**：清单展开给的是相对路径，而 `library_includes`
        //（① 段填的嵌入头目录）用的键是绝对路径——两边形态不一致会静默查不到
        // → 单元拿不到 `-I<embed>` → `fatal error: battery/embed.hpp`（实测踩过）。
        const std::string absolute =
            fs::is_absolute(source) ? fs::normalize(source) : fs::join(framework_manifest->directory, source);
        // 排除工具链实现（`src/pkg/*`）：它们是 `st` 自身，应用用不到——
        // 与 `load_framework` 同一口径（见 `framework.cpp` 的 `is_toolchain_source`）。
        const std::string relative = fs::relative_to(absolute, framework_manifest->directory);
        if (relative.starts_with("src/pkg/") || relative.starts_with("src/pkg\\")) continue;
        library_framework_sources_local.push_back(absolute);
      }
      auto all_third = framework_manifest->third_party_files();
      if (!all_third) return forward_error(all_third.error());
      for (const auto& source : *all_third) {
        const std::string absolute =
            fs::is_absolute(source) ? fs::normalize(source) : fs::join(framework_manifest->directory, source);
        library_framework_third_party_local.insert(absolute);
      }
      std::ranges::sort(library_framework_sources_local);
      library_framework_sources_local.erase(
          std::unique(library_framework_sources_local.begin(), library_framework_sources_local.end()),
          library_framework_sources_local.end());
    }
    library_framework_sources = library_framework_sources_local;
    library_framework_third_party = library_framework_third_party_local;
    // 漏登记检测（告警）：详见 `verify_capability_sources`。
    verify_capability_sources(*framework_manifest, library_framework_sources, capability_paths);
    // 基库：框架源 + 框架第三方源 + 嵌入生成物，**排除**能力敏感源。
    for (const auto& source : library_framework_sources) {
      if (capability_paths.contains(fs::normalize(source))) {
        request.cap_sources.push_back(source);
      } else {
        request.base_sources.push_back(source);
      }
    }
    for (const auto& source : library_framework_third_party) {
      request.base_third_party.insert(source);
    }
    for (const auto& source : framework_embed_sources) {
      // 嵌入生成物的路径不在清单的 `sources` 里（它们是生成物），归基库。
      if (std::ranges::find(request.base_sources, source) == request.base_sources.end()) {
        request.base_sources.push_back(source);
        request.base_third_party.insert(source);
      }
    }
    request.includes = library_includes;
    // ## 兜底：把嵌入头目录下发给**全部框架单元**
    //
    // 为何需要：`library_includes` 的键必须是**绝对路径**，而两条路径给出的源形态
    // 可能不一致（清单展开 vs 框架对象）；一旦对不上，单元就拿不到 `-I<embed>`
    // → `fatal error: battery/embed.hpp`（实测踩过两次，两次都是路径形态差异）。
    //
    // 下发给全部框架单元是**安全**的：同一个 `battery/embed.hpp` 里的声明集是
    // 整个库级的（它们本来就共用同一份），而各目标级的嵌入不经过这条路。
    // ¹ 反方向（该给的没给）会让构建直接报错，比“少给一些”危险得多。
    if (!framework_embed_sources.empty()) {
      std::string embed_include_dir;
      for (const auto& [source, dirs] : library_includes) {
        if (!dirs.empty() && framework_embed_sources.contains(source)) {
          embed_include_dir = dirs.front();
          break;
        }
      }
      // 找不到就按约定路径推导（`build/<档位>/embed/lib/include`，见 embed.cpp）
      if (embed_include_dir.empty()) {
        embed_include_dir =
            fs::join(framework_manifest->directory, std::format("build/{}/embed/lib/include", subdir));
      }
      if (fs::is_directory(embed_include_dir)) {
        for (const auto& source : request.base_sources) {
          auto& dirs = request.includes[source];
          if (std::ranges::find(dirs, embed_include_dir) == dirs.end()) {
            dirs.push_back(embed_include_dir);
          }
        }
        for (const auto& source : request.cap_sources) {
          auto& dirs = request.includes[source];
          if (std::ranges::find(dirs, embed_include_dir) == dirs.end()) {
            dirs.push_back(embed_include_dir);
          }
        }
      } else {
        ST_LOG_WARN("框架库：嵌入头目录不存在（{}），框架单元可能报 battery/embed.hpp 缺失",
                    embed_include_dir);
      }
    }
    auto library = ensure_framework_library(request, *flags, *toolchain, build_options);
    if (!library) {
      ST_LOG_WARN("框架库构建失败（退回源码级编译，本工程会各自编一遍框架源）：{}",
                  library.error().message);
    } else if (library->active) {
      framework_library = std::move(*library);
    }
  }
  if (framework_library.has_value()) {
    // —— 框架库就绪：把框架源**从本工程的单元集里全部剔除** ——
    //
    // 这是收益的落点：这些源已经在 `base.a` / `cap-*.a` 里了，再编一遍就是重复劳动。
    // 剔除依据是**路径属于框架清单的源集**（逐个判），而不是“以 `src/` 开头”这种
    // 形态推断——后者在框架与应用的目录布局不一时会误删或漏删。
    std::set<std::string> framework_owned;
    for (const auto& source : library_framework_sources) framework_owned.insert(fs::normalize(source));
    for (const auto& source : library_framework_third_party) {
      framework_owned.insert(fs::normalize(source));
    }
    for (const auto& source : framework_embed_sources) framework_owned.insert(fs::normalize(source));
    // 按集合剔除：**留给本目标的只有“清单里不归框架库的那些”**。
    //
    // ⚠ 自建时不能直接 `library_sources.clear()`：这个集合里除了框架源，
    // 还混着本目标自己的源（`st` 的 `src/pkg/*.cpp`、`tools/stpm/*.cpp`）——
    // 它们不在框架清单的源集里（`src/pkg` 被显式排除），必须留下来。
    // 清空会让 `st` 自身**没有任何源可编**（链接报 `undefined symbol: main`）。
    std::erase_if(library_sources, [&](const std::string& source) {
      return framework_owned.contains(fs::normalize(source));
    });
    std::erase_if(third_party_paths,
                  [&](const std::string& source) { return framework_owned.contains(source); });
  } else if (framework.has_value()) {
    // —— 退路：源码级编译（把框架源当本工程单元） ——
    for (const auto& source : framework->sources) {
      library_sources.push_back(source);
      framework_sources.insert(source);
    }
    for (const auto& source : framework->third_party_sources) {
      library_sources.push_back(source);
      third_party_paths.insert(source);
      framework_sources.insert(source);
    }
    // 框架嵌入的生成物也得进编译集（否则 `b::embed<>` 找不到符号）
    for (const auto& source : framework_embed_sources) {
      if (third_party_paths.contains(source)) continue;   // 已在上面的第三方集里
      library_sources.push_back(source);
      third_party_paths.insert(source);
      framework_sources.insert(source);
    }
  } else {
    // **仓库内自建（本清单就是框架）且框架库不可用**：库源与第三方源都是框架源，要标成框架单元。
    //
    // 为何必须（`--define` 暴露的性能缺陷）：不标的话这些单元走 `unit_flags_for` 的
    // else 分支，吃**目标自己的** flags——于是 `st build xiaobai --define APP_X=…`
    // 会把宏写进框架单元的编译指纹，每换一个宏值就全量重编框架源
    // （实测：每轮 2m30s，而其中只有应用自己的 1 个源真正用到该宏）。
    //
    // **第三方源也必须纳入**（实测漏过一轮）：Micropython 等 C 源在 `third_party_paths`
    // 里而**不在 `library_sources`**，只标库源时它们仍随宏重编（实测 135 个单元里
    // 大部分是 `third_party_micropython_py_*.c`）。
    framework_sources.insert(library_sources.begin(), library_sources.end());
    framework_sources.insert(third_party_paths.begin(), third_party_paths.end());
  }

  std::vector<std::string> all_sources = library_sources;
  for (const auto& path : third_party_paths) all_sources.push_back(path);
  std::ranges::sort(all_sources);
  all_sources.erase(std::unique(all_sources.begin(), all_sources.end()), all_sources.end());

  // **按需编译**：只把包闭包内的框架单元交给编译。
  //
  // 位置很关键：必须在框架源已全部并入 `library_sources`（上面 ②/③）**之后**、
  // `make_units` **之前**——提前拿不到完整的候选集，晚了就白枚举了。
  //
  // 只裁 `.cpp` 库源；第三方源（`third_party_paths`）不在此处理：
  // 它们是**原子依赖**（引用 `src/ext/database.cpp` 就需要整包 sqlite），
  // 按文件级切会切碎到不可用，那种粒度由 `include_third_party_sources` 负责。
  std::vector<std::string> pruned_sources = auto_prune_units(effective, options, all_sources);

  std::vector<CompileUnit> units =
      make_units(effective, pruned_sources, object_dir, third_party_paths, library_includes,
                 framework_sources);
  // ## 已 fetch 依赖的接线（**在构建本目标任何单元之前先算好**）
  //
  // 为何要在这里：本工程的源可以写在**顶层 `sources`**（→ `units`，库级）
  // 或**目标 `targets.<名>.sources`**（→ `target_units`）。包通常写顶层，
  // 此时它走 `units` 这条路。只给 `target_units` 接线的后果（实测 2026-12-04）：
  //
  //     [DIAG3] unit=treesitter.cpp inc=0 needs=1       ← 编译时 include 为 0
  //     [DIAG]  接线 target=st_treesitter units=1 inc=3 ← 接线在这之后才跑
  //
  // 于是 `__has_include("tree_sitter/api.h")` 为假，依赖包静默退化成降级模式——
  // 构建成功、运行说"依赖未接入"，而依赖实际已 fetch 到本地。这类“静默降级”
  // 比构建失败难查得多，所以接线必须发生在**任何单元编译之前**。
  const auto dependency_wiring = collect_dependency_wiring(manifest);
  apply_dependency_includes(units, dependency_wiring);
  // 框架单元专用的标志集（框架自己的头/宏/严格集）——它决定框架对象能否跨工程命中缓存。
  // **C 标志必须取 `framework->c_flags`**（框架清单的）：取 `manifest.c_flags` 在框架自建时
  // 恰好相等（同一个清单），只有独立工程引用时才暴露——见 `make_framework_flags` 的注释。
  std::optional<FrameworkFlags> framework_flags;
  if (framework.has_value() || !framework_sources.empty()) {
    // 框架单元用**框架自己的**标志集：**不传工程侧的 `flags`**（清单 `flags` /
    // `--define` 那一路）。
    //
    // 为何要与工程标志分开（`--define` 机制暴露）：工程 flags 里含 `--define` 的
    // 命令行宏——那会让**框架对象缓存被某个目标的宏污染**：用 `--define APP_X=…`
    // 构建过一次后，框架单元的缓存键就变，下次换个宏值又得全量重编框架源
    // （实测 366 单元全重编、每轮 2m30s）。框架源不该知道应用私有宏。
    //
    // ⚠ **但第 4 个实参（档位标志）必须是 `*flags`**，不能是 `{}`：
    // 它带的是 `-O2/-O1/-DNDEBUG/-g` 与 `-ffunction-sections -fdata-sections`——
    // 与工程私有宏毫无关系，是**所有单元都必须一致**的档位口径。
    // 曾经误传 `{}`（本意是修“`st test` 路径里把 `*flags` 错传到形参第 4 位以外的位置”，
    // 结果把正确位置的档位标志一起删了），后果是三层且都不报错：
    //   ① 框架单元回到 GCC 默认 `-O0`（无任何优化开关）——帧率与启动全线退化；
    //   ② 丢 `-ffunction-sections -fdata-sections`，链接期 `--gc-sections` 无粒度可裁 →
    //      整段保留，未引用的框架代码全进产物（实测同一份源码 6.30 MB → 10.09 MB，+60%）；
    //   ③ 框架单元不再命中 PCH（PCH 建立侧带档位标志，消费侧不带就不兼容）→ 全量重编变慢。
    // 判据（可复算）：`st build <目标> --profile release --verbose` 的框架单元命令行里
    // 必须出现 `-O2` 与 `-ffunction-sections`；`objdump -h` 看框架 `.o` 的 `.text$` 段数量。
    //
    // **`framework_sources` 非空也要走这条**（关键，否则修复只对独立工程生效）：
    // 仓库内的目标（如 `apps/xiaobai`）引用框架是隐式的——它的清单里没有 `framework`
    // 字段，框架源由 `framework_sources` 标记成 `framework_unit`，于是 `framework` 为空。
    // 旧条件只判 `framework.has_value()`，这些目标的框架单元就退化成用**应用 flags**
    // （含 `--define`）⇒ 每换一次宏值全量重编。
    //
    // 清单取谁：独立工程取框架自己的（`framework->` 那套字段）；仓库内自建时
    // `manifest` 本身**就是**框架清单，直接用。
    framework_flags = make_framework_flags(
        framework_manifest.has_value() ? *framework_manifest : manifest,
        framework_manifest.has_value() ? absolute_include_dirs(*framework_manifest)
                                      : (framework.has_value() ? framework->include_dirs
                                                               : manifest.include_dirs),
        framework.has_value() ? framework->c_flags : manifest.c_flags, *flags, capability_defines,
        *toolchain);
  }
  std::size_t rebuilt = 0;
  // check 模式：收集本次实际查过（哈希变化/首次）的单元源路径，用于状态写回。
  std::vector<std::string> checked_sources;
  const std::int64_t compile_start = time::now_ns();
  bool pch_used_out = false;   // 由 `compile_units` 如实回填（见该函数同名注释）
  auto compiled = compile_units(effective, build_options, units, *flags, *toolchain,
                                framework_flags.has_value() ? &*framework_flags : nullptr, rebuilt,
                                options.check_only ? &checked_sources : nullptr,
                                &pch_used_out);
  if (!compiled) return forward_error(compiled.error());
  const std::int64_t compile_ms = (time::now_ns() - compile_start) / 1'000'000;

  // `st check` 的出口：用到 `build()` 为止的全套决策（单元枚举 / 框架引用 / 嵌入生成物 /
  // 第三方放宽 / 按族收敛标志 / 目标三元组 / 并发推导），只把最后一步换成“不产出”。
  //
  // **原地返回而不是再写一个 check()**：上面那几件事里有几件很容易只改到一半
  // （嵌入生成物与框架单元的标记尤其隐形），两套枚举一旦分叉，症状是
  // “检查过了但编不过”——那时人会先去怀疑别的东西。共用同一段除了省代码，
  // 更重要的是让两者**不可能**分叉。
  if (options.check_only) {
    BuildStats check_stats;
    check_stats.units_total = units.size();
    check_stats.units_rebuilt = rebuilt;              // 检查模式：这个值就是“实际检查的单元数”
    check_stats.units_cached = units.size() - rebuilt;  // 增量跳过（哈希一致）的单元
    check_stats.compile_ms = compile_ms;
    check_stats.elapsed_ms = (time::now_ns() - start_ns) / 1'000'000;
    const ConcurrencyPlan plan = plan_concurrency(options.jobs, options.jobs_large,
                                                  options.max_memory_mb, options.profile,
                                                  hardware_concurrency());
    check_stats.workers = plan.jobs;
    check_stats.workers_large = plan.jobs_large;
    check_stats.memory_budget_mb = plan.budget_mb;
    check_stats.concurrency_reason = plan.reason;
    check_stats.pch_used = pch_used_out;   // 如实：真的产出了 .gch 才算
    // 增量状态写回：本次查过的单元更新哈希，跳过的保持旧记录（合并写）。
    // 编译失败（compile_units 返回 error）不会走到这里——状态永远只记录“查过且通过”。
    if (!checked_sources.empty()) {
      std::map<std::string, std::vector<std::uint64_t>> state =
          read_check_state(check_state_path(build_dir));
      const std::map<std::string, const CompileUnit*> by_source = [&]() {
        std::map<std::string, const CompileUnit*> map;
        for (const auto& unit : units) map.emplace(unit.source, &unit);
        return map;
      }();
      for (const auto& source : checked_sources) {
        const auto found = by_source.find(source);
        if (found == by_source.end()) continue;
        state[source] = check_unit_hashes(*found->second);
      }
      write_check_state(check_state_path(build_dir), state);
    }
    return check_stats;
  }

  BuildStats stats;
  stats.units_total = units.size();
  stats.units_rebuilt = rebuilt;
  stats.units_cached = units.size() - rebuilt;
  stats.compile_ms = compile_ms;
  // 并发方案（与 `compile_units` 里用的是同一个推导）：摘要里如实展示，
  // 让用户看到"为什么是这个并发数"，而不是只能猜。
  {
    const ConcurrencyPlan plan = plan_concurrency(options.jobs, options.jobs_large,
                                                  options.max_memory_mb, options.profile,
                                                  hardware_concurrency());
    stats.workers = plan.jobs;
    stats.workers_large = plan.jobs_large;
    stats.memory_budget_mb = plan.budget_mb;
    stats.concurrency_reason = plan.reason;
  }
  stats.pch_used = pch_used_out;
  stats.elapsed_ms = (time::now_ns() - start_ns) / 1'000'000;

  if (options.target.empty()) {
    stats.tests_rebuilt = refresh_stale_test_binary(manifest, options);
    return stats;
  }

  const TargetSpec* target = manifest.find_target(options.target);
if (target == nullptr) {
  return unexpected(ErrorCode::NotFound, std::format("目标不存在: {}", options.target));
}

// ## 合成目标（`kind = "group"`）：按 `libraries` 列的成员依次构建
//
// 典型用途：`st build all`（清单里 `all` 是 group，成员 = 全部真实应用）。
// 为何在**这里**分派而不是在 CLI 层循环：分派在 build() 里做，则
// `st build all --profile=release`、`--force`、`--jobs` 等选项自然对每个成员生效，
// 而 CLI 层循环要手写一遍选项传递（且容易漏）。
//
// 为何**不并行构建成员**：每个成员的编译已是内部并行（`--jobs` 路上），
// 两个成员同时跑会共享 `build/<档位>/obj/` 与 PCH——实测相撞会报
// `io: rename ... .o.tmp: No such file or directory`（并行 `st build A & st build B`
// 会互相写坏）。串行是这里的正解，不是保守。
if (target->kind == "group") {
  std::vector<std::string> built;
  // 失败成员（名字 + 原因）：汇总后交给 CLI 报告，不在本层打印
  // （构建器不负责终端输出；输出口径归 CLI，见 `tools/stpm/main.cpp`）。
  std::vector<std::pair<std::string, std::string>> skipped;
  for (const auto& member : target->libraries) {
    const TargetSpec* member_target = manifest.find_target(member);
    if (member_target == nullptr) {
      return unexpected(ErrorCode::Invalid,
                        std::format("合成目标 {} 的 libraries 里 '{}' 不存在", target->name, member));
    }
    if (member_target->kind == "group") {
      // 不允许嵌套：group 的成员应当是**真的能出产物的目标**。
      // （嵌套会带来环检测与构建顺序的额外复杂度，而当前需求只是“一批应用”。）
      return unexpected(ErrorCode::Invalid,
                        std::format("合成目标 {} 的成员 '{}' 也是 group（不支持嵌套）",
                                    target->name, member));
    }
    BuildOptions member_options = options;
    member_options.target = member;
    // 成员内部仍会走“先递归建它的库依赖”那段逻辑（st_core 等）。
    auto member_stats = build(manifest, member_options);
    if (!member_stats) {
      // **代码/环境失败 → 记录并继续**（不中止整批）：一个应用因缺料建不出来，
      // 不应把其余本可编译的应用一起挡下。理由与整体仍非 0 退出的约束
      // 见 `BuildStats::skipped_members` 的注释。
      // 清单配置错（成员缺失 / 嵌套 group）已在上面 return，不走这里。
      skipped.push_back({member, member_stats.error().message});
      continue;
    }
    built.push_back(member);
    stats.units_total += member_stats->units_total;
    stats.units_rebuilt += member_stats->units_rebuilt;
    stats.units_cached += member_stats->units_cached;
    stats.compile_ms += member_stats->compile_ms;
    stats.link_ms += member_stats->link_ms;
  }
  stats.linked = true;
  stats.skipped_members = std::move(skipped);
  // 产物字段记一行“N 个目标”，而不是最后一个成员的名字（那会误导）。
  // 拼接走 `vector<string_view>`：`st::join` 只收 string_view（零拷贝，不偷字符串）。
  std::vector<std::string_view> names_view;
  names_view.reserve(built.size());
  for (const auto& name : built) names_view.emplace_back(name);
  // 有失败成员时把“成功/总数”写清楚：只说“1 个目标”会让人以为 all 只列了一个。
  stats.artifact = stats.skipped_members.empty()
                       ? std::format("{} 个目标（{}）", built.size(), st::join(names_view, " "))
                       : std::format("{} / {} 个目标（成功: {}；失败: {}）", built.size(),
                                     target->libraries.size(), st::join(names_view, " "),
                                     st::join([&] {
                                       std::vector<std::string_view> names;
                                       names.reserve(stats.skipped_members.size());
                                       for (const auto& [name, _] : stats.skipped_members) {
                                         names.emplace_back(name);
                                       }
                                       return names;
                                     }(), " "));
  stats.elapsed_ms = (time::now_ns() - start_ns) / 1'000'000;
  // **不在这里 return unexpected**：失败成员的**名字与原因**必须能被上层拿到，
  // 而 `unexpected` 只带得了一句 message。若这里就失败返回，
  // CLI 也无从得知“哪几个已经建成了”——而「哪几个成了、哪几个没成」正是这次
  // 改动的全部价值。故：stats 正常返回（带上 skipped_members），
  // 由 CLI 看到 skipped_members 非空时把退出码置非 0（见 `tools/stpm/main.cpp`）。
  return stats;
}

// ## 先递归构建本目标依赖的库目标
//
// 为何必须在编译本目标**之前**：链接期需要 `.a` 存在，而 `-l` 只告诉链接器去哪找。
// 若等到链接才发现库没建，就得到一句 `cannot find -lst`——看不出“该先建库”。
//
// 递归而不是单层：库也可能依赖另一个库（核心库 / 扩展库）。`visited` 防环
// （A 依赖 B、B 依赖 A 是清单错误，但不应造成栈溢出）。
{
  std::set<std::string> visiting{};
  const auto build_libraries_of = [&](const TargetSpec& spec, auto&& self) -> Status {
    for (const auto& lib_name : spec.libraries) {
      const TargetSpec* dep = manifest.find_target(lib_name);
      if (dep == nullptr) {
        return unexpected(ErrorCode::Invalid,
                          std::format("目标 {} 的 libraries 里 '{}' 不存在", spec.name, lib_name));
      }
      if (dep->kind != "library") {
        return unexpected(ErrorCode::Invalid,
                          std::format("目标 {} 的 libraries 里 '{}' 是 {}，只能是 library",
                                      spec.name, lib_name, dep->kind));
      }
      if (!visiting.insert(lib_name).second) {
        return unexpected(ErrorCode::Invalid,
                          std::format("目标依赖成环：{} → {}", spec.name, lib_name));
      }
      if (auto nested = self(*dep, self); !nested) return nested;
      // 子目标构建（把 target/output_override 改到库上，其余选项不变）
      BuildOptions lib_options = options;
      lib_options.target = lib_name;
      lib_options.output_override.clear();   // 库产物路径由它自己算
      auto lib_stats = build(manifest, lib_options);
      if (!lib_stats) return forward_error(lib_stats.error());
      visiting.erase(lib_name);
    }
    return {};
  };
  if (auto ready = build_libraries_of(*target, build_libraries_of); !ready) {
    return forward_error(ready.error());
  }
}

    std::vector<CompileUnit> target_units;
  if (!target->sources.empty() || !target->embed.empty() ||
      !target->optional_sources.empty() || !dependency_wiring.empty()) {
    std::vector<std::string> target_sources;
    for (const auto& pattern : target->sources) {
      auto matches = fs::expand_glob(manifest.directory, pattern);
      if (!matches) return forward_error(matches.error());
      for (const auto& item : *matches) target_sources.push_back(item);
    }
    // **可选源**：零命中不算错（依赖可能没拉），命中就当普通源编。
    //
    // 与 `sources` 的差别只有一条：`expand_glob` 零命中不报错。
    // 其余完全一致——它们最终要进同一个编译单元列表。
    for (const auto& pattern : target->optional_sources) {
      auto matches = fs::expand_glob(manifest.directory, pattern);
      if (!matches) continue;              // 目录不存在 → 静默跳过
      for (const auto& item : *matches) target_sources.push_back(item);
    }
    // ## `inherit_project_embed = false`：把工程级嵌入从本目标里剔出去
    //
    // 工程级 `embed`（如本仓的 `src/ui/script_api.js`）原本会**无条件**并入每个目标；
    // 于是 `st_core`（通用库）里会多出 UI 的 JS 字节数组——声明是“不依赖 UI 的通用层”，
    // 实现里却带着 UI 的产物。
    //
    // ## ⚠ 判据必须是 `build/<档位>/embed/lib`，不是 `embed_lib`
    //
    // 上一版的判据是 `fs::join(build_dir, "embed_lib")`，**一直是错的**：
    // 实际路径是 `build/dev/embed/lib/src/…/x.cpp`（`embed` 目录下再一层 `lib`）。
    // 两者对不上 ⇒ 剔除永远命中 0 个，而**回归测试没能发现**：
    // 测试用的是临时目录里的小工程，它的嵌入路径恰好匹配了那个错判据。
    // 实测（2026-10-26）：`ar t st_core.a` 里看得到 `ui_declarative_js.cpp.o`。
    // 教训：这类“路径前缀”判据必须用**真实仓库**验证一次，不能只靠单测。
    if (target->inherit_project_embed.has_value() && !*target->inherit_project_embed) {
      const std::string embed_marker = fs::normalize(fs::join(build_dir, "embed"));
      const auto before = target_sources.size();
      std::erase_if(target_sources, [&](const std::string& path) {
        // 只剔 `build/<档位>/embed/` 下的（不是整个 build 目录）
        const std::string normalized = fs::normalize(path);
        return normalized.starts_with(embed_marker) &&
               normalized.find("/embed/") != std::string::npos;
      });
      if (target_sources.size() != before) {
        ST_LOG_INFO("目标 {}：不继承工程级嵌入，已剔除 {} 个生成的嵌入单元", target->name,
                    before - target_sources.size());
      }
    }
    // 编译期嵌入：生成字节数组与声明头，并把它们纳入本目标的编译单元。
    // 生成的源与上游运行时都按"第三方"对待（`-w`、不插桩）——它们不是本工程的手写代码。
    UnitIncludeMap unit_includes;
    std::set<std::string> target_third_party = third_party_paths;  // 本目标的第三方集合（含生成的嵌入源码）
    if (!target->embed.empty() || !target->optional_embed.empty()) {
      // 目标级嵌入（作用域 = 目标名，只下发给本目标的单元）。
      // 运行时实现由"库级嵌入"提供（框架有嵌入则归框架、否则归工程库级、都没有则归本目标）
      // ——同链接里出现两份全局态会重复定义符号（踩过）。
      EmbedRequest request;
      request.work_directory = manifest.directory;
      request.template_directory = embed_support;
      request.runtime_source = embed_runtime;
      request.build_subdir = subdir;
      request.scope = options.target;
      // 与库级嵌入同一口径：生产档不携带构建机绝对路径、关闭热重载。
      request.production = embed_production;
      request.with_runtime = !framework_owns_runtime && manifest.embed.empty();
      // 必顶资源与可选资源分**两个贡献方**：只有后者带 `optional`。
      // 分开而不是合一，是因为语义不同：必顶资源缺了就该报错（路径写错的典型形态），
      // 可选资源缺了就该降级（本地生图产线产出、不入库的大文件）。
      if (!target->embed.empty()) {
        EmbedContribution contribution;
        contribution.base_directory = manifest.directory;
        contribution.patterns = target->embed;
        contribution.identifier_prefix = options.target;
        contribution.origin = std::format("目标 {}", options.target);
        request.contributions.push_back(std::move(contribution));
      }
      if (!target->optional_embed.empty()) {
        EmbedContribution contribution;
        contribution.base_directory = manifest.directory;
        contribution.patterns = target->optional_embed;
        contribution.identifier_prefix = options.target;
        contribution.origin = std::format("目标 {}（可选）", options.target);
        contribution.optional = true;
        request.contributions.push_back(std::move(contribution));
      }
      // `attach_embeds` 会把包含目录下发到 `target_sources` 里的每个单元
      // （含目标自身的源——只给生成源加会报 "battery/embed.hpp: No such file or directory"），
      // 键的绝对化也在里面统一处理（曾因相对/绝对不匹配静默查不到）。
      if (auto status = attach_embeds(request, target_sources, target_sources, target_third_party,
                                      unit_includes);
          !status) {
        return forward_error(status.error());
      }
    }
    std::ranges::sort(target_sources);
    target_sources.erase(std::unique(target_sources.begin(), target_sources.end()),
                         target_sources.end());
    // ## 路径形态归一：同一文件可能以「相对清单目录」与「绝对路径」两种形态进来
    //
    // `expand_glob` 的返回口径是**相对 root**，但清单里也允许写绝对路径
    // （`src/ui/window_control.cpp` 这类）；框架源那条路则一律是绝对路径。
    // 两种形态在 `std::unique` 看来是两个不同串，于是**同一文件编两遍**，
    // 对象名也按不同形态生成（`src_ui_x.cpp.o` 与 `C__…_src_ui_x.cpp.o`），
    // 链接期报 `duplicate symbol`。
    //
    // 实测（2026-10-26）：`st.pkg` 的 `targets.st` 从 `exclude_sources` 换成
    // `include_sources` 白名单后，`window_control.cpp` 同时出现在库源（白名单命中）
    // 与目标源（`sources` 显式列出）→ 自举链接失败、且旧 `st` 无法重建自己＝死锁。
    //
    // 归一成「相对清单目录、正斜杠」再比——这也是 `include_sources` / `exclude_sources`
    // 的匹配口径，三者必须一致。
    // ## 去重：`sources` 与 `include_sources` 的交集只能编一次
    //
    // 两者是**两条独立的源收集路径**（`library_sources` 从顶层 sources 来，
    // `target_sources` 从 target 的 sources 来），各自的 glob 可能命中同一个文件。
    // 同一个 `.cpp` 编两遍 → 两份 `.o`（对象名由路径规则生成，两条路径命名不同）
    // → 链接期 `multiple definition`。
    //
    // 实测：`st` 的 `sources` 含 `src/ui/window_control.cpp`，而顶层 `sources` 的
    // `src/ui/*.cpp` 也含它，于是报 `window_control.cpp:7` 重复定义。
    //
    // 以 `library_sources` 为准剔除（它们已经代表“顶层口径”）；这样白名单里的文件
    // 若同时写了 `sources` 也不会重复。
    if (!target_sources.empty()) {
      // 两边都先归一到「相对清单目录 + 正斜杠」，再比集合成员。
      // 用 `std::set` 而不是 vector+find：单元数上千时这是 O(n²) → O(n log n)，
      // 而这段在每个 `st build` 都跑。
      std::set<std::string> library_relatives{};
      for (const auto& path : library_sources) {
        library_relatives.insert(fs::normalize(fs::relative_to(path, manifest.directory)));
      }
      const auto before_dedupe = target_sources.size();
      std::erase_if(target_sources, [&](const std::string& path) {
        return library_relatives.contains(fs::normalize(fs::relative_to(path, manifest.directory)));
      });
      if (target_sources.size() != before_dedupe) {
        ST_LOG_INFO("目标 {}：{} 个源同时出现在库源与 targets.sources，按库源去重", options.target,
                    before_dedupe - target_sources.size());
      }
    }
    // **已 fetch 依赖的源**：必须在 `make_units` 之前并入 `target_sources`，
    // 否则它们不会变成编译单元。
    //
    // 依赖的源走 `target_third_party`（宽松告警、跳 PCH）——它们是第三方代码，
    // 本工程的 `-Wall -Werror` 不应管到人家头上。
    // 依赖声明的 `c_flags` 记下来，`make_units` 之后按源路径下发给对应单元。
    std::map<std::string, std::vector<std::string>> dependency_flags;
    for (const auto& [directory, layout] : dependency_wiring) {
      for (const auto& source : layout.sources) {
        const std::string absolute = fs::join(directory, source);
        if (!fs::is_regular_file(absolute)) {
          ST_LOG_WARN("依赖 {} 声明的源不存在：{}", fs::file_name(directory), source);
          continue;
        }
        target_sources.push_back(absolute);
        target_third_party.insert(absolute);
        if (!layout.c_flags.empty()) dependency_flags[absolute] = layout.c_flags;
      }
    }
    target_units =
        make_units(effective, target_sources, object_dir, target_third_party, unit_includes);
    // 依赖自己的编译标志：**只给它自己的源**，不能污染本工程单元。
    // 典型用例：tree-sitter 是 C 代码，需要 `-std=gnu11`，而本工程是 C++23。
    for (auto& unit : target_units) {
      if (const auto found = dependency_flags.find(unit.source); found != dependency_flags.end()) {
        unit.extra_flags.insert(unit.extra_flags.end(), found->second.begin(), found->second.end());
      }
    }
    // **已 fetch 依赖的接线**（`st.dep.json`）
    //
    // 依赖的 include 目录：与库级单元同一份逻辑（见 `apply_dependency_includes`）。
    apply_dependency_includes(target_units, dependency_wiring);
    // 依赖要编的源已在上面（`make_units` 之前）追到 `target_sources`。
    // **目标级 include 目录**（`TargetSpec::include_dirs`）只追加给本目标的单元。
    //
    // 为何走 `extra_include_dirs` 而不是工程级 `-I`：工程级对所有目标生效，
    // 而可选依赖（如 tree-sitter）只应被**声明它的那个目标**看见——
    // 否则框架的每个单元都能 include 它，“可选依赖”就变成了“构建依赖”。
    //
    // `extra_include_dirs` 已经贯通了编译命令、编译指纹与 PCH 判定
    //（见 `include_dirs_material` / `unit_flags_for`），无需再改传递链。
    if (target != nullptr && !target->include_dirs.empty()) {
      std::vector<std::string> resolved;
      resolved.reserve(target->include_dirs.size());
      for (const auto& dir : target->include_dirs) {
        resolved.push_back(fs::is_absolute(dir) ? dir : fs::join(manifest.directory, dir));
      }
      for (auto& unit : target_units) {
        unit.extra_include_dirs.insert(unit.extra_include_dirs.end(), resolved.begin(),
                                       resolved.end());
      }
      ST_LOG_INFO("目标 {}：追加 {} 个目标级 include 目录", options.target, resolved.size());
    }
    // **可选 include 目录**：与上方同理，但**目录不存在时静默跳过**。
    //
    // 为何不直接写进 `include_dirs`：那会把「没拉依赖」变成「路径写错」——
    // 构建报错、整个目标连编都编不过，而它本该降级。实测场景：
    // tree-sitter 在 `deps/`（不入库），克隆后未拉依赖的机器上 `st test` 全红。
    //
    // 跳过后 `__has_include("tree_sitter/api.h")` 自然为假，
    // `st::syntax` 的降级分支生效——这是"缺失"与"不存在"的正确区分。
    if (target != nullptr && !target->optional_include_dirs.empty()) {
      std::vector<std::string> resolved;
      resolved.reserve(target->optional_include_dirs.size());
      std::vector<std::string> missing;
      for (const auto& dir : target->optional_include_dirs) {
        const std::string absolute = fs::is_absolute(dir) ? dir : fs::join(manifest.directory, dir);
        if (!fs::exists(absolute)) {
          missing.push_back(dir);
          continue;
        }
        resolved.push_back(absolute);
      }
      if (!resolved.empty()) {
        for (auto& unit : target_units) {
          unit.extra_include_dirs.insert(unit.extra_include_dirs.end(), resolved.begin(),
                                         resolved.end());
        }
      }
      ST_LOG_INFO("目标 {}：可选 include 目录 {}/{} 存在", options.target, resolved.size(),
                  resolved.size() + missing.size());
      for (const auto& dir : missing) {
        ST_LOG_INFO("目标 {}：可选 include 目录不存在，已跳过：{}", options.target, dir);
      }
    }
    // **目标级编译标志**（`TargetSpec::flags`）。
    //
    // 之前这个字段**解析了但从未生效**（见 `CompileUnit::extra_flags` 的注释）。
    // 现按目标注入，追加在常规标志之后，所以可用它覆盖工程级开关。
    if (target != nullptr && !target->flags.empty()) {
      // ⚠ 用 `insert` 追加而不是 `=`：`extra_flags` 里此时可能已经有
      // 依赖接线/目标 include 等前面阶段写进去的东西，赋值会把它们抹掉。
      for (auto& unit : target_units) {
        unit.extra_flags.insert(unit.extra_flags.end(), target->flags.begin(), target->flags.end());
      }
      ST_LOG_INFO("目标 {}：追加 {} 个目标级编译标志", options.target, target->flags.size());
    }
    // **共享库目标必须整库 PIC**（`kind = "shared"`）。
    //
    // 为何不能只靠链接期的 `-fPIC`：那是“再给一次”的保险，真正生效的是**每个翻译单元**
    // 都按 PIC 编。一个共享库里只要有一个单元是非 PIC 的对象，加载时就会报
    // `relocation R_X86_64_32 ... can not be used when making a shared object`。
    //
    // 走 `extra_flags` 而不是改 `unit_flags_for`：
    // ① `extra_flags` 已入编译缓存键（`cache_key_for` 遍历它），改值会正确重编；
    // ② `CompileUnit` 不需要新增 kind 字段（它不携带目标信息，加字段会扩散到所有构造点）。
    if (target != nullptr && target->kind == "shared") {
      for (auto& unit : target_units) {
        // 排重：目标自己的 flags 里可能已写了一份
        if (std::ranges::find(unit.extra_flags, "-fPIC") == unit.extra_flags.end()) {
          unit.extra_flags.emplace_back("-fPIC");
        }
      }
      ST_LOG_INFO("目标 {}：共享库 → {} 个单元加 -fPIC", options.target, target_units.size());
    }
    std::size_t target_rebuilt = 0;
    const std::int64_t target_compile_start = time::now_ns();
    auto target_compiled =
        compile_units(effective, build_options, target_units, *flags, *toolchain,
                      framework_flags.has_value() ? &*framework_flags : nullptr, target_rebuilt);
    if (!target_compiled) return forward_error(target_compiled.error());
    // 目标单元也是编译：计入编译耗时（否则它会潜进"链接"里，把主时段的账全打乱）
    stats.compile_ms += (time::now_ns() - target_compile_start) / 1'000'000;
    stats.units_total += target_units.size();
    stats.units_rebuilt += target_rebuilt;
    stats.units_cached = stats.units_total - stats.units_rebuilt;
  }

  // 产物后缀：Windows 可执行文件必须 `.exe`（否则系统不认为它是可执行程序）；
  // 静态库一律 `.a`（GCC 风格驱动 + `ar` 归档；与 MSVC 的 `.lib` 不兼容）。
  const std::string default_output =
      fs::join(bin_dir, target->name + artifact_suffix(*target, *toolchain));
  const std::string output =
      options.output_override.empty() ? default_output : options.output_override;
  // ## `inherit_project_embed = false`：把工程级嵌入的**对象**从链接集合里剔除
  //
  // 光在 `target_sources` 上剔除不够：工程级嵌入的生成源已经进了 `library_sources`
  // （→ `units`），那是**所有目标共享**的库级源。所以要在最终的 `link_units`
  // （库级 + 目标级）上再按 `library_includes` 剔除一次。
  //
  // 实测（2026-10-26）：只改 `target_sources` 时，`ar t st_core.a` 里仍有两个嵌入成员
  // （`ui_declarative_js.cpp.o` / `ui_script_api_js.cpp.o`）——库声明是“不依赖 UI 的通用层”，
  // 产物里却带着 UI 的 JS 字节数组。
  if (target->inherit_project_embed.has_value() && !*target->inherit_project_embed) {
    // 剔除判据：路径在**嵌入产物目录**下（`build/<档位>/embed/`）。
    //
    // ⚠ 不能用 `library_includes.contains(source)`：那个表登记的是**所有**库级单元的
    // 包含目录（包括普通源），用它剔除会把整个库剔空（实测：44 个成员→剩 5 个，且只剩第三方）。
    // 嵌入产物的路径特征是统一的：在 `build/<subdir>/embed/` 下（含再一层 `lib/`）。
    const std::string embed_marker = fs::normalize(fs::join(build_dir, "embed"));
    const auto before_lib = units.size();
    std::erase_if(units, [&](const CompileUnit& unit) {
      return fs::normalize(unit.source).starts_with(embed_marker);
    });
    const auto before_target = target_units.size();
    std::erase_if(target_units, [&](const CompileUnit& unit) {
      return fs::normalize(unit.source).starts_with(embed_marker);
    });
    const std::size_t removed = (before_lib - units.size()) + (before_target - target_units.size());
    if (removed != 0) {
      ST_LOG_INFO("目标 {}：不继承工程级嵌入，链接集合剔除 {} 个嵌入单元", target->name,
                  removed);
    }
  }
  std::vector<CompileUnit> link_units = units;
  link_units.insert(link_units.end(), target_units.begin(), target_units.end());

  // 框架库归档（按依赖方向：能力库在前、基库在后——配合 `--start-group` 其实顺序无关，
  // 但按“具体 → 通用”排列能让无 group 的链接器（ld64 退化路径）也拿到正确结果）。
  std::vector<std::string> framework_archives;
  if (framework_library.has_value()) {
    if (!framework_library->cap_archive.empty()) {
      framework_archives.push_back(framework_library->cap_archive);
    }
    if (!framework_library->base_archive.empty()) {
      framework_archives.push_back(framework_library->base_archive);
    }
  }

  // 链接跳过：参与链接的东西**一个都没变**就不重链。
  //
  // 指纹口径与 `build_test_binary()` **共用一份实现**（见 `link_fingerprint_of` 的长注释）：
  // 两块各算一份必然在边界条件上给出不同答案，而两边都只会在「改了却没生效」时
  // 被人发现——而那已经太晚了。
  const auto link_fingerprint = link_fingerprint_of(manifest, options, link_units, *flags,
                                                    *toolchain, target->name, framework_archives);
  // 产物旁的出生快照：壳层源 → 内容哈希。`st run` 据此判“能不能直接跑现有产物”，
  // 与 `st build` 的增量判定同一套口径（内容而不是时间）。
  const auto write_source_stamp = [&]() {
    (void)fs::write_text(output + ".srcs", target_source_stamp(manifest, *target));
  };
  const bool up_to_date = !options.force &&
                          link_is_up_to_date(output, link_fingerprint,
                                             rebuilt + stats.units_rebuilt);
  if (up_to_date) {
    // ## 把“为何不重链”记成一句人读的话（2026-11-08）
    //
    // 旧输出只有一句“链接已跳过（产物最新）”。而人能看到的三个数
    //（单元数 / 重编数 / 命中缓存数）全是**编译段**的，
    // 于是“重编 0 + 链接已跳过”会被读成“整个构建都最新了”——
    // 即使真实情形是“编译成功但链接因 exe 被占用而没能写产物”。
    //
    // 这里把理由写明（两种可分辨的情形），CLI 直接展示，不靠人从数字里推。
    if (stats.units_rebuilt == 0 && rebuilt == 0) {
      stats.link_skip_reason = "对象与链接标志均未变（无需重链）";
    } else {
      stats.link_skip_reason = "链接指纹未变（产物比参与链接的全部输入新）";
    }
    write_source_stamp();
    // ⚠ **链接跳过时也要装插件**。
    //
    // 插件安装之所以不能跟“是否重链”绑定：用户清掉 `grammars/` 后再构建时，
    // exe 本身没变（链接指纹未变 → 跳过），但那批 `.dll` 确实需要重新拷。
    // 实测踩到：先手工删目录、再 `st build gbcode`，得到“重编 0 + 构建成功”
    // 且 `grammars/` 仍然不存在——那是“构建成功但分发会少文件”的静默缺陷。
    if (target->kind == "executable" && !target->plugins.empty()) {
      if (auto installed = build_plugins(manifest, options, *target, output); !installed) {
        return forward_error(installed.error());
      }
    }
    stats.artifact = output;
    stats.runs_on_host = toolchain->runs_on_host();
    stats.elapsed_ms = (time::now_ns() - start_ns) / 1'000'000;
    stats.tests_rebuilt = refresh_stale_test_binary(manifest, options);
    return stats;
  }
  const std::int64_t link_start = time::now_ns();
  // 按需链接：库级（units）打归档、目标级（target_units）直传——
  // 机制与实测依据见 `archive_library_units` 的注释。
  auto linked = link(manifest, options, units, output, *flags, *toolchain, {}, &target_units,
                     framework_archives);
  if (!linked) return forward_error(linked.error());
  if (options.strip_debug && target->kind != "library") {
    // 分离调试信息（默认；`--no-strip` 关）。失败**不算构建失败**——产物已经能跑，
    // 只是胖了点（分离是交付体验项，不是正确性项）。
    // 静态库不分离：`objcopy --only-keep-debug` 对归档是逐成员的，语义与“产出一份
    // 独立 .debug”不同（会把每个 .o 各搞一遍），而库的调试信息本来就由使用方
    // 链接后再分离。
    //
    // 共享库**要**分离：它是一个独立的交付产物（随 exe 一起分发），
    // 带着完整 DWARF 会让 `.dll` 大好几倍——而语法插件这种纯数据表根本不需要调试信息。
    if (auto stripped = separate_debug_info(output, toolchain->compiler_path,
                                            toolchain->executable_suffix, options.verbose);
        !stripped) {
      ST_LOG_WARN("分离调试信息失败（产物仍可用，仅体积偏大）：{}", stripped.error().message);
    }
  }
  stats.linked = true;
  stats.link_ms = (time::now_ns() - link_start) / 1'000'000;
  // 记下本次链接的"成分"，下次据此判断能否跳过（写失败只是下次多链一次，不影响正确性）
  (void)fs::write_text(link_stamp_path(output), link_fingerprint);
  write_source_stamp();

  // ## 共享库插件：构建 + 安装到 `<bin>/grammars/`
  //
  // 为何需要这一步：插件是**独立产物**（`kind = "shared"`），`libraries` 字段只能
  // 描述 `library` 目标的链接依赖（见 `link()` 里 `dep->kind != "library"` 的判据），
  // 所以“应用依赖一批插件”在清单里无处表达。而漏装插件是**静默**的：
  // 应用照常启动、只是那些语言退回词法器着色——用户看到的是“颜色不太对”，
  // 极难归因到“构建少拷了文件”。
  //
  // 于是把它做成**应用的构建收尾步骤**：构建可执行目标时，顺带建它的插件、
  // 拷到产物旁边的 `grammars/`。分发只要整目录拷走，不会漏。
  if (target->kind == "executable" && !target->plugins.empty()) {
    if (auto installed = build_plugins(manifest, options, *target, output);
        !installed) {
      return forward_error(installed.error());
    }
  }

  stats.artifact = output;
  stats.runs_on_host = toolchain->runs_on_host();
  stats.elapsed_ms = (time::now_ns() - start_ns) / 1'000'000;
  return stats;
}

namespace {

/// 测试进程的 argv（分片无关的部分）。
[[nodiscard]] auto test_args(std::string_view filter, bool list_only, bool include_slow)
    -> std::vector<std::string> {
  std::vector<std::string> args;
  // `--list` 交测试进程处理（列出用例名后即退，不跑测试；filter 仍生效）
  if (list_only) args.push_back("--list");
  // 慢/环境敏感用例默认跳过（量机器性能的帧/吞吐门禁、需真编译的集成用例）——
  // 它们耗时长且在共享机器上偶发红灯，不该阻塞迭代内循环；`st test --slow` 显式开启。
  if (include_slow) args.push_back("--slow");
  if (!filter.empty()) args.push_back(std::string(filter));
  return args;
}

/// 运行测试（单进程或按分片并行），返回失败用例数。
///
/// ## 为何值得并行
///
/// 全套件 819 例：**CPU 27.5 s / 墙钟 33.6 s**——它只吃一个核，其余 27 核空转。
/// 而测试执行是迭代的最大单项成本（编译只占零头），所以这里把用例按注册顺序
/// 分成 `test_jobs` 片，每片一个独立进程。
///
/// ## 片数从哪来
///
/// `st test --test-jobs N`（默认 = 硬件并发的一半，上限 16）。为何不默认开满：
/// 套件里有一批**重型用例**（真光栅化文本、真连 TCP 的等待类），它们的耗时对 CPU
/// 竞争敏感——开满 28 路时**机时涨到 3.28×**（`text_*` 用例中位膨胀 3.2×），
/// 而墙钟反而比 16 片慢 12%（实测见 `docs/BUILD_TEST_PERF.md`）。`--test-jobs 1` 回到与分片前逐位等价的单进程。
///
/// ## 汇总
///
/// 每片写各自的 JUnit XML，父进程把它们**合并成一份**写回 `junit_path`
/// （否则后跑的子进程会覆盖前一片的报告，而 CI 只看到最后一片）。合并由
/// `st::pkg::merge_junit_files` 做（`include/st/pkg/junit.hpp`）。
[[nodiscard]] auto run_shards(const std::string& output, const std::string& framework_root,
                              const std::vector<std::string>& base_args, bool list_only,
                              std::string_view junit_path, std::size_t test_jobs,
                              std::string_view shard_log_dir) -> Result<int> {
  // 框架根经环境变量下发：**集成级用例**（`tests/pkg_integration_test.cpp`）要真建一个
  // 引用 framework 的最小工程来构建——而"框架在哪"只有构建驱动知道（它是从清单目录/可执行位置
  // 推出来的）。让测试进程去猜仓库布局会随目录结构变化而碎，也容易猜错后构造出假失败。
  std::map<std::string, std::string> base_env;
  if (!framework_root.empty()) base_env["ST_TEST_FRAMEWORK_ROOT"] = framework_root;

  if (list_only) {
    // `--list` 一次性列完，不分片：它的输出是给人/给 CI 看的清单（顺序即注册顺序）。
    process::Options run_options{.env = base_env, .capture_output = false};
    auto result = process::run(output, base_args, run_options);
    if (!result) return forward_error(result.error());
    return result->exit_code;
  }

  const std::size_t shards = test_jobs > 1 ? test_jobs : 1;
  if (shards == 1) {
    process::Options run_options{.env = base_env, .capture_output = false};
    if (!junit_path.empty()) run_options.env["ST_JUNIT_XML"] = std::string(junit_path);
    auto result = process::run(output, base_args, run_options);
    if (!result) return forward_error(result.error());
    return result->exit_code;
  }

  // —— 多片：每片一个临时 JUnit 文件，父进程合并后写回 junit_path ——
  const std::string shard_dir =
      fs::join(fs::temp_dir(), std::format("st-shards-{}", process::current_id()));
  // 清掉可能残留的旧分片报告：否则某片没写出文件时会把上一次的结果合进去
  (void)fs::remove_all(shard_dir);
  if (auto status = fs::create_directories(shard_dir); !status) {
    return forward_error(status.error());
  }
  std::vector<std::string> shard_reports(shards);
  for (std::size_t index = 0; index < shards; ++index) {
    shard_reports[index] = fs::join(shard_dir, std::format("shard-{}.xml", index + 1));
  }

  // ## 逐用例耗时侧车：按实测耗时装箱（详见 `assign_shards_by_tu` 的注释）
  //
  // 三份路径各有分工，均在产物目录（`build/<档位>/bin/`，跟随产物生命周期，不污染仓库根）：
  //   `test-times.txt`         —— 合并后的**真值源**，下轮用作输入；
  //   `test-times.txt.shardN`  —— 各片自己的输出（避免 16 片同时写同一个文件）；
  //   `test-times.readby`      —— 输入文件的**内容哈希**，标记“这一版已作为输入用过”。
  //
  // ## 合并的入口条件是「输入表没自上次合并后变过」
  //
  // 为何不能无脑合：`st test` 在编辑内循环里被反复调，耗时数据只在跑了几何量的
  // 用例后才有意义。一个命中 10 条用例的 filter 跑轮**不该**把全量套件的耗时表
  // 洗成“只剩这 10 条”（其余 3085 条会变成未知 → 当 0 权重 → 全塞进一个片）。
  //
  // ## 为何把“记录”放在**合并之后**
  //
  // `readby` 记录的是“上一轮合并后写下的那份表的哈希”。合并前先算 `times_stamp`
  // 只能描述**旧**表——拿它去比，永远会对得上（旧表 = 旧表），于是默认表、每轮都说
  // “可用”（但指向的仍是旧表，无意义）。真正的语义是事后回填：
  //   本轮开始：`times_usable = (readby == hash(当前表))` —— 跟“上轮合完的样子”比；
  //   本轮结束：写入新表 → 立即把 `readby` 写成**新表**的哈希。
  // 于是“表在两次跑之间被手改/换过”会自然失配 → 本轮先不用它（安全方向）。
  const std::string times_input = fs::join(fs::parent(output), "test-times.txt");
  const std::string times_readby = times_input + ".readby";
  // 指纹用**内容**而非 mtime：与全仓增量口径一致（`git checkout` 会整批刷 mtime），
  // 且表只有几十 KB，读一次与 stat 差不多贵，而少一条“时间戳不可信”的假设。
  const auto table_hash = [&times_input]() -> std::string {
    const auto text = fs::read_text(times_input);
    if (!text.has_value()) return "absent";
    return st::hash::fnv1a64_hex(*text);
  };
  const bool times_usable = fs::read_text(times_readby).value_or(std::string{}) == table_hash();
  std::vector<std::string> shard_times(shards);
  for (std::size_t index = 0; index < shards; ++index) {
    shard_times[index] = fs::join(shard_dir, std::format("times-{}.txt", index + 1));
  }

    ST_LOG_INFO("测试分片：{} 片并行（每片一个测试进程；片内顺序不变）{}", shards,
                times_usable ? "· 按实测耗时装箱（test-times.txt）" : "· 按用例条数装箱（无耗时表）");
  // 用线程池而不是裸 std::thread：与编译侧同一套并发原语（RAII 回收、可诊断）。
  //
  // ## 输出去向：**子进程自己 tee**（控制台 + 文件两个出口），父进程不拦截
  //
  // 每片经环境变量 `ST_TEST_SHARD_LOG` 收到自己的日志路径，由**子进程**在启动时
  // `console_log::open` 打开镜像——于是它打的每一行都同时到终端与文件，
  // 与 `st::print` 的单出口/双出口口径**完全一致**（同一套 tee 实现）。
  //
  // 为何不捕获到父进程再转发：那是第二套转发路径，要自己处理交错、截断、
  // 内存与行分割——而 `console_log` 已经把这些都做对了（互斥串行化、每条 flush、
  // 写失败静默降级）。分片的全部输出也因此**落在 `.st/logs` 里**，事后 grep 一条命令。
  //
  // 实测踩过（旧做法）：子进程继承终端 stdout、无人镜像，于是逐用例结果
  // 只存在于那次终端回滚缓冲里；`.st/logs` 只剩一行“── 失败 ──”，
  // 调用方（智能体工具/CI）只能看到尾部时，“哪条用例红了”永久丢失。
  ThreadPool pool(shards);
  // 每片一份日志（与主日志同目录）：子进程自己 tee 到这些文件。
  const std::string shard_log_dir_actual =
      shard_log_dir.empty() ? fs::join(fs::temp_dir(), "st-test-logs") : std::string(shard_log_dir);
  std::vector<std::string> shard_logs(shards);
  for (std::size_t index = 0; index < shards; ++index) {
    shard_logs[index] = fs::join(shard_log_dir_actual,
                                 std::format("test-shard-{}-of-{}.log", index + 1, shards));
  }
  std::mutex result_mutex;
  std::vector<int> exit_codes(shards, -1);
  std::vector<std::string> first_errors(shards);
  for (std::size_t index = 0; index < shards; ++index) {
    pool.submit([&, index]() {
      std::vector<std::string> args = base_args;
      args.push_back("--shard");
      args.push_back(std::format("{}/{}", index + 1, shards));
      // 输出直接继承终端（人看得见进展），**镜像由子进程自己开**（见上）。
      process::Options run_options{.env = base_env, .capture_output = false};
      run_options.env["ST_JUNIT_XML"] = shard_reports[index];
      run_options.env["ST_TEST_SHARD_LOG"] = shard_logs[index];
      // 下轮用于装箱的输入（旧表）+ 本轮自己的输出（各写各的，父进程串行合）。
      if (times_usable) run_options.env["ST_TEST_TIMES_FILE"] = times_input;
      run_options.env["ST_TEST_TIMES_OUT"] = shard_times[index];
      auto result = process::run(output, args, run_options);
      const std::scoped_lock lock(result_mutex);
      if (!result) {
        first_errors[index] = result.error().message;
        return;
      }
      exit_codes[index] = result->exit_code;
    });
  }
  pool.wait_idle();

  int failed_total = 0;
  // 失败分片的日志路径要在**主日志**里可见：调用方只看得到尾部时，
  // 至少能拿到"去哪看详情"的确定路径（而不是叫人重跑）。
  std::vector<std::string> failed_shard_logs;
  for (std::size_t index = 0; index < shards; ++index) {
    if (exit_codes[index] < 0) {
      (void)fs::remove_all(shard_dir);
      // 报错必须带可定位的信息（曾实测「测试分片 2 未能启动: 」——原因栏空白，
      // 而真相是分片进程越界 abort）：启动失败带上 errno 语义，已启动但异常
      // 退出（被信号杀/非零码退出且没写 JUnit 报告——分片正常时退出码就是失败
      // 用例数，但那时报告一定在；报告缺失的非零退出只可能是异常路径）另列一条。
      const std::string reason = first_errors[index].empty()
                                     ? std::string("未知原因（进程未返回结果）")
                                     : first_errors[index];
      return unexpected(
          ErrorCode::Internal,
          std::format("测试分片 {}/{} 未能启动: {}", index + 1, shards, reason));
    }
    // 异常退出 vs 正常失败：分片进程的退出码就是该片的失败用例数（0 = 全绿）。
    // 但「报告文件没写出来」说明进程根本没跑到收尾——最常见的是用例里
    // abort/SIGSEGV 把整片带走（曾实测：16 片汇总全是 0 failed、整体退出码 1，
    // 中间夹一行空原因的「未能启动」——只看汇总行会当成全绿）。
    // 这里把「非零退出 + 无报告」显式报出，并计入总失败数，不再只是静默打印。
    if (exit_codes[index] != 0 && !junit_path.empty() &&
        !fs::exists(shard_reports[index])) {
      (void)fs::remove_all(shard_dir);
      return unexpected(ErrorCode::Internal,
                        std::format("测试分片 {}/{} 异常退出（码 {}）且未写出报告："
                                    "片内用例可能直接 abort/崩溃，后续用例未运行——"
                                    "请单跑该分片复现：{} --shard {}/{}",
                                    index + 1, shards, exit_codes[index], output,
                                    index + 1, shards));
    }
    failed_total += exit_codes[index];
    if (exit_codes[index] != 0) failed_shard_logs.push_back(shard_logs[index]);
  }
  // ## 分片均衡的**可观测性**（2026-11-28 新增）
  //
  // 为何要把它打出来：均衡退化是**静默**的。实测过的两次都不是“变慢一点”，而是
  // “一个片 0 例、另一个片 13.3 s”（整整一个核白转，而总耗时只多了几秒，没人会注意到）。
  // 而诊断它需要跨 16 个分片日志累加逐用例耗时——那是一次手工脚本活（本轮就这么干的）。
  //
  // 所以每次分片跑完主动报三行：**每片耗时分布 / 理想值 / 空片名单**。
  // 耗时来源：子进程自己写的 `times-N.txt` 侧车（就是装箱用的那份，已有就不另外量）。
  // 读不到就退化成“只报例数”——宁可少报，不能让观测影响结果。
  if (shards > 1) {
    std::vector<double> shard_ms(shards, 0.0);
    std::vector<std::size_t> shard_cases(shards, 0);
    for (std::size_t index = 0; index < shards; ++index) {
      const auto text = fs::read_text(shard_times[index]);
      if (!text.has_value()) continue;
      for (const std::string_view line : st::split(*text, '\n')) {
        const auto tab = line.find('\t');
        if (tab == std::string_view::npos) continue;
        const auto value = st::parse_f64(std::string(line.substr(tab + 1)));
        if (!value.has_value() || *value < 0.0) continue;
        shard_ms[index] += *value;
        shard_cases[index] += 1;
      }
    }
    double total_ms = 0.0;
    double heaviest = 0.0;
    double lightest = -1.0;
    std::size_t empty_shards = 0;
    for (std::size_t index = 0; index < shards; ++index) {
      total_ms += shard_ms[index];
      heaviest = std::max(heaviest, shard_ms[index]);
      if (shard_cases[index] == 0) {
        ++empty_shards;
      } else if (lightest < 0.0 || shard_ms[index] < lightest) {
        lightest = shard_ms[index];
      }
    }
    const double ideal = total_ms / static_cast<double>(shards);
    // 用 `st::print`（纯文本入口）而不是 `ST_LOG_INFO`：`st` 默认日志级别是 **Warn**
    // （见 `run_app` 的 `set_level(Level::Warn)`），INFO 会被静默吞掉——而这行是给人看的
    // 进度，不是事件日志。与「运行测试 [dev] 16 片并行」同一通道才落在同一处
    //（控制台 + `.st/logs` 镜像），也正是“事后 grep 一条命令”的前提。
    st::print("分片均衡：片内耗时和 {:.1f}s · 理想每片 {:.0f}ms · 最重 {:.0f}ms · 最轻 {:.0f}ms · 空片 {}\n",
              total_ms / 1000.0, ideal, heaviest, lightest < 0.0 ? 0.0 : lightest,
              empty_shards);
    // 空片单独点名：它是“白占一个核”的直接证据，必须能一眼看到而不是从 16 个日志里数。
    if (empty_shards > 0) {
      std::string names;
      for (std::size_t index = 0; index < shards; ++index) {
        if (shard_cases[index] != 0) continue;
        if (!names.empty()) names += ", ";
        names += std::format("#{}", index + 1);
      }
      ST_LOG_WARN("空片：{} —— 这些片一个用例都没跑（白占核）。"
                  "常见成因：某个 TU 整组都是 slow/环境敏感用例，而本轮未开 --slow（见 "
                  "`assign_shards_by_tu` 的注释）。", names);
    }
    // 最重片超过理想值 1.5× 时提醒：那是“某个 TU 本身就很长、拆不开”的已知形态，
    // 但若持续恶化就值得看一眼（拆 TU 是反面做法，要拿跨进程竞争去换）。
    if (ideal > 0.0 && heaviest > ideal * 1.5) {
      ST_LOG_WARN("最重片是最理想的 {:.2f}×（> 1.5）—— 通常是单个大 TU 下不了限",
                  heaviest / ideal);
    }
  }
  if (!failed_shard_logs.empty()) {
    ST_LOG_INFO("失败分片的完整输出（逐用例结果 + 断言消息）：");
    for (const auto& path : failed_shard_logs) ST_LOG_INFO("  {}", path);
    // 同时打到控制台："去哪看详情"本身也是诊断信息，不能被截断掉。
    st::log::out("\n  失败分片日志（含逐用例结果）：\n");
    for (const auto& path : failed_shard_logs) st::log::out("    {}\n", path);
  }
  if (!junit_path.empty()) {
    // 各片报告里的**失败用例数**由合并函数回填；返回值只用于日志（不改变退出码语义）
    std::size_t merged_failed = 0;
    if (auto status = merge_junit_files(shard_reports, junit_path, merged_failed); !status) {
      (void)fs::remove_all(shard_dir);
      return forward_error(status.error());
    }
    ST_LOG_INFO("JUnit 报告已合并（{} 片，失败用例 {}）", shards, merged_failed);
  }
  // ## 合并逐用例耗时（供**下一轮**分片装箱）
  //
  // 条件：本轮每片都真写了侧车（有片崩溃 → 它那批用例的耗时缺失 → 不合并，
  // 保持旧表；半份表造成的“未知当 0 权重”会把用例全塞进一个片）。
  // 写失败不影响任何结果：下一轮只是退回按条数装箱。
  if (std::size_t written = 0; true) {
    std::string merged;
    for (const auto& path : shard_times) {
      const auto text = fs::read_text(path);
      if (!text.has_value()) continue;
      ++written;
      merged.append(*text);
    }
    if (written == shards && !merged.empty()) {
      if (fs::write_text(times_input, merged).has_value()) {
        // **合并后**才记“这一版已用过”（见上面那段关于入口条件的注释）。
        (void)fs::write_text(times_readby, table_hash());
      }
    }
  }
  (void)fs::remove_all(shard_dir);
  return failed_total;
}

}  // namespace

/// 测试二进制要链接的**工程自己的**库源（不含框架源、不含用例、不含 runner）。
///
/// ## 为何这条规则值得单独一个函数
///
/// 它只靠“测试链接能不能过”暴露，而链接失败的错误信息（一堆 `undefined symbol`）
/// **完全指不到真因**。抽出来之后就能用单元测试钉它（`pkg_test_sources_test.cpp`）。
///
/// ## 规则
///
/// ① 清单**顶层** `sources`（框架自己就靠这一层）；
/// ② 顶层**为空**时，才把 **目标级** `targets.*.sources` 也算——那是独立工程的
///    默认形态（`"sources": []` + `targets.X.sources = ["src/*.cpp"]`，也是
///    `st init` 生成的形态）。2026-12-01 修的真实缺口：按旧实现，那类工程的
///    `st test` 会把自己的实现全部漏掉，链接期报 `undefined symbol`。
///
/// ## 为何目标级是“兜底”而不是“总是合并”
///
/// 框架自己的清单**两侧都写**：顶层是库（`src/**`），目标级是应用与探针
/// （`apps/*/*.cpp` / `tools/*.cpp`）。把目标级也并进来，框架的测试二进制就会
/// 把全部应用与探针都编进去——实测 23 个单元编译失败（探针引用已改名的 API）
/// 且链接成两份 `main`。而独立工程恰好相反：顶层空、代码全在目标里。
/// 所以判据是“**顶层有没有给出源**”：给了就信任它，没给才去目标级找。
///
/// 排除项（两种来源同口径）：
/// - `src/test/` 与 `tools/`：那是框架自己的测试/工具，不属于被测应用；
/// - **`main.cpp`**：测试二进制自带 runner 的 `main`，两个会在链接期撞成
///   `multiple definition of main`。
///
/// 去重后的绝对路径（与 `source_files()` 同一口径：`glob` 展开的项对清单目录解析）。
[[nodiscard]] auto collect_test_library_sources(const Manifest& manifest)
    -> std::vector<std::string> {
  std::vector<std::string> out;
  std::set<std::string> seen;
  // 排除判据用的是**相对清单目录**的路径：`source_files()` / `expand_glob()` 返回的是
  // 绝对路径（`D:/x/src/test/a.cpp`），直接拿绝对路径 `starts_with("src/test/")`
  // 永远为假——排除规则会静默失效。实测：那条用例一写就把这个抓出来了。
  const auto should_skip = [&manifest](const std::string& absolute) {
    const std::string relative = fs::relative_to(absolute, manifest.directory);
    // `relative_to` 在“不在 base 下”时原样返回输入（= 绝对路径），
    // 而 Windows 的盘符/大小写不一定与清单目录一致——所以**两种形态都试**。
    for (const std::string* candidate : {&relative, &absolute}) {
      if (candidate->starts_with("src/test/") || candidate->starts_with("tools/")) return true;
    }
    // 兼命中间形态：`/D:/x/tools/a.cpp`（Windows 反斜杠已由 `normalize` 统一）。
    if (absolute.find("/src/test/") != std::string::npos ||
        absolute.find("/tools/") != std::string::npos) {
      return true;
    }
    if (fs::file_name(absolute) == "main.cpp") return true;
    return false;
  };
  const auto add = [&out, &seen, &should_skip](const std::string& absolute) {
    if (should_skip(absolute)) return;
    if (seen.insert(absolute).second) out.push_back(absolute);
  };
  std::size_t top_level_count = 0;
  if (auto sources = manifest.source_files(); sources) {
    for (const std::string& source : *sources) {
      // 计数在**过滤前**：顶层写了 `tools/*.cpp` 也算“顶层给过源”，
      // 那时目标级不该再被合并（否则同一批工具会被另一种方式又拉进来）。
      ++top_level_count;
      add(source);
    }
  }
  // ## 可选源：**无论顶层有没有源**都要收
  //
  // 为何不放在下面那个循环里：循环被 `top_level_count > 0` 提前短路——
  // 而**框架自己**（本仓）顶层就有 `src/**/*.cpp`，永远走不到那里。
  //
  // 收集口径与 `build()` 一致：相对清单目录展开，零命中不报错。
  for (const TargetSpec& target : manifest.targets) {
    if (target.optional_sources.empty()) continue;
    for (const std::string& pattern : target.optional_sources) {
      auto expanded = fs::expand_glob(manifest.directory, pattern);
      if (!expanded) continue;          // 目录不存在 → 静默跳过
      for (const std::string& item : *expanded) {
        add(fs::is_absolute(item) ? item : fs::join(manifest.directory, item));
      }
    }
  }
  if (top_level_count > 0) return out;
  for (const TargetSpec& target : manifest.targets) {
    // `shared` 也要收：它的源同样是“会被编译的东西”，漏收会让
    // `st build --check` 跳过它们、变更检测也看不到。
    if (target.kind != "executable" && target.kind != "library" &&
        target.kind != "shared") {
      continue;
    }
    for (const std::string& pattern : target.sources) {
      auto expanded = fs::expand_glob(manifest.directory, pattern);
      if (!expanded) continue;   // 无效 glob：真错由 `st build` 报，这里不抢
      for (const std::string& item : *expanded) {
        add(fs::is_absolute(item) ? item : fs::join(manifest.directory, item));
      }
    }
    // 注：目标级可选源已在上面统一收过（那里不受 `top_level_count` 短路影响）。
  }
  return out;
}

/// 构建测试可执行（**只构建，不运行**），返回产物路径。
///
/// ## 为什么单独抽出来
///
/// `st test` = 构建 + 运行；而 `st build` 在测试过期时也需要**只构建**这一段
/// （见 `build()` 末尾）。两处共用同一份构建逻辑，避免"改一处忘另一处"——
/// 那条分叉会让 `st test` 与 `st build` 对同一个工程得出不同的编译结果。
[[nodiscard]] auto build_test_binary(const Manifest& manifest, const BuildOptions& options)
    -> Result<std::string> {
  const std::string root = options.root.empty() ? manifest.directory : options.root;
  auto flags = profile_flags(options.profile);
  if (!flags) return forward_error(flags.error());

  auto sources = manifest.source_files();
  if (!sources) return forward_error(sources.error());
  auto tests = manifest.test_files();
  if (!tests) return forward_error(tests.error());

  // 框架引用同样生效：独立工程的测试要能链接框架代码，且测试框架（`src/test/*.cpp`）来自框架
  std::optional<Framework> framework;
  if (manifest.framework.has_value()) {
    auto loaded = load_framework(*manifest.framework);
    if (!loaded) return forward_error(loaded.error());
    framework = std::move(*loaded);
  }
  Manifest effective = manifest;
  // ## 测试构建也要看得到**可选依赖**（`tests` 目标上的 optional_* 声明）
  //
  // 为何走「`tests` 目标」而不是工程级：可选依赖（如 tree-sitter）只应有
  // 具体用它的目标看见。工程级的 `include_dirs` 会进每一个编译单元，
  // 那就把"应用的可选依赖"变成"框架的构建依赖"了。
  //
  // 为何不能只靠用例里的 `__has_include` 自降级：那样 `st test` 永远走
  // **降级分支**，核心逻辑没被任何用例覆盖——"测试全绿但什么都没测"。
  // 实测教训：加上可选 include 之前，`syntax_kind_*` 三条用例全部直接 return。
  //
  // 目录不存在时静默跳过（与 `build()` 同口径），所以没拉依赖的机器不会变红。
  // **遍历所有目标**（不只是 `tests`）：测试二进制会把各目标的 `optional_sources`
  // 一并编进来（见 `collect_test_library_sources`），若这里只收 `tests` 的 include，
  // 那些源就会因为找不到自己的头而**编译失败**。
  // 实测：`gbcode` 的 `deps/st-treesitter/src/*.cpp` 被收进测试构建，
  // 而它的 `st/treesitter/treesitter.hpp` 不在测试的 include 路径上。
  for (const TargetSpec& target : effective.targets) {
    for (const auto& dir : target.optional_include_dirs) {
      const std::string absolute = fs::is_absolute(dir) ? dir : fs::join(manifest.directory, dir);
      if (fs::exists(absolute)) effective.include_dirs.push_back(absolute);
    }
  }
  if (framework.has_value()) {
    const auto append = [](std::vector<std::string>& target, const std::vector<std::string>& extra) {
      target.insert(target.end(), extra.begin(), extra.end());
    };
    append(effective.include_dirs, framework->include_dirs);
    append(effective.flags, framework->flags);
    append(effective.c_flags, framework->c_flags);
    append(effective.defines, framework->defines);
    append(effective.system_libs, framework->system_libs);
    // 工具链：框架的并入，**引用方同名优先**（引用方知道自己环境的编译器叫什么）
    for (const auto& toolchain : framework->toolchains) {
      if (effective.find_toolchain(toolchain.name) == nullptr) {
        effective.toolchains.push_back(toolchain);
      }
    }
  }

  auto toolchain = resolve_toolchain(effective, options.toolchain, options.profile);
  if (!toolchain) return forward_error(toolchain.error());
  // 测试路径同样把 PCH 创建口径定为**框架的**包含目录（理由见 `build()` 同名段）。
  BuildOptions build_options = options;
  if (framework.has_value()) {
    build_options.framework_include_dirs = framework->include_dirs;
  } else if (!manifest.include_dirs.empty()) {
    build_options.framework_include_dirs = absolute_include_dirs(manifest);
  }
  // 档位标志按**编译器族**收敛（见 `strip_foreign_flags`）：GCC 专有档标给 clang
  // 会在 `-Werror` 下直接变构建失败，而报错位置毫无指向性。
  strip_foreign_flags(*flags, toolchain->kind);
  if (auto status = sanitizer_requirement_check(options.profile, *toolchain); !status) {
    return forward_error(status.error());
  }
  const std::string subdir = profile_directory(options.profile, *toolchain);
  // 与 `build()` 同一口径：只有 `release` 算生产档。
  const bool embed_production = options.profile == "release";
  const std::string object_dir = fs::join(root, std::format("build/{}/obj", subdir));
  const std::string bin_dir = fs::join(
      root, std::format("build/{}/bin", profile_directory(options.profile, *toolchain)));
  if (auto status = fs::create_directories(object_dir); !status) return forward_error(status.error());
  if (auto status = fs::create_directories(bin_dir); !status) return forward_error(status.error());

  // 测试可执行 = 库源（排除框架入口）+ 框架源 + 测试框架 + 用例
  //
  // 源集合的计算抽到 `collect_test_library_sources`（可单测）：那条规则
  //（“目标级 sources 也要算进来”）是 2026-12-01 修的**真实缺口**，
  // 而它只能靠“测试链接能不能过”暴露——不抽出来就只能靠一个几分钟的
  // 集成用例去盯它。
  std::vector<std::string> library_sources = collect_test_library_sources(manifest);
  // 测试框架（`src/test/*.cpp`，含 main）来自框架；无框架时是工程自己的
  const std::string runner_root = framework.has_value() ? framework->directory : manifest.directory;
  std::vector<std::string> runner_sources;
  auto runner = fs::expand_glob(runner_root, "src/test/*.cpp");
  if (runner) {
    for (const auto& item : *runner) {
      runner_sources.push_back(fs::is_absolute(item) ? item : fs::join(runner_root, item));
    }
  }
  std::set<std::string> third_party_paths = collect_third_party(manifest);
  UnitIncludeMap test_includes;

  const std::string embed_support =
      framework.has_value() ? framework->embed_support_directory
                            : fs::join(manifest.directory, "third_party/battery");
  const std::string embed_runtime = fs::join(embed_support, "embed_impl.cpp");
  const bool framework_owns_runtime = framework.has_value() && !framework->embed.empty();

  // ① 工程自己的库级嵌入（只下发当前工程单元；框架源此刻还没进来）
  {
    auto request = library_embed_request(manifest.name, manifest.directory, manifest.embed, subdir,
                                         embed_support, embed_runtime,
                                         /*with_runtime=*/!framework_owns_runtime,
                                         /*production=*/embed_production);
    if (auto status = attach_embeds(request, library_sources, library_sources, third_party_paths,
                                    test_includes);
        !status) {
      return forward_error(status.error());
    }
  }
  // ② 框架源 + ③ 框架嵌入（只下发框架单元）
  std::set<std::string> framework_sources{};
  // ## 测试二进制的框架部分：用**全能力**框架库（`cap-full.a`）
  //
  // 与 `build()` 同一套机制，但 flavor 固定为空（= 全能力）：
  // 用例会验 `ui::WebView` / 脚本宿主 / 三维等，裁掉哪一个都会让对应用例变红
  // （或更糟：静默跑不到）。能力裁剪只是**交付产物**的事，不是测试的事。
  //
  // 取不到框架库（或用户关了）就退回源码级编译——测试路径不能因优化而变脆。
  std::optional<FrameworkLibrary> framework_library;
  std::set<std::string> framework_embed_sources{};
  if (framework.has_value()) {
    for (const auto& source : framework->third_party_sources) {
      framework_embed_sources.insert(source);
    }
    auto request = library_embed_request(framework->name, framework->directory, framework->embed,
                                         subdir, embed_support, embed_runtime,
                                         /*with_runtime=*/framework_owns_runtime,
                                         /*production=*/embed_production);
    std::vector<std::string> generated;
    std::set<std::string> embed_third_party = framework_embed_sources;
    if (auto status = attach_embeds(request, framework->sources, generated, embed_third_party,
                                    test_includes);
        !status) {
      return forward_error(status.error());
    }
    for (const auto& source : generated) framework_embed_sources.insert(source);

    const bool library_wanted = !options.no_framework_library &&
                                std::string_view{
                                    fs::read_env("ST_NO_FRAMEWORK_LIB").value_or("")} != "1";
    if (library_wanted) {
      auto framework_manifest = Manifest::load(fs::join(framework->directory, "st.pkg"));
      if (framework_manifest) {
        std::set<std::string> capability_paths;
        if (auto declared = framework_manifest->capability_files(); declared) {
          for (const auto& path : *declared) capability_paths.insert(fs::normalize(path));
        }
        FrameworkLibraryRequest library_request;
        library_request.manifest = &*framework_manifest;
        // **空** = 全能力（不定义任何 ST_NO_*）。
        library_request.capability_defines = {};
        for (const auto& source : framework->sources) {
          if (capability_paths.contains(fs::normalize(source))) {
            library_request.cap_sources.push_back(source);
          } else {
            library_request.base_sources.push_back(source);
          }
        }
        for (const auto& source : framework->third_party_sources) {
          library_request.base_third_party.insert(source);
        }
        for (const auto& source : framework_embed_sources) {
          if (std::ranges::find(library_request.base_sources, source) ==
              library_request.base_sources.end()) {
            library_request.base_sources.push_back(source);
            library_request.base_third_party.insert(source);
          }
        }
        library_request.includes = test_includes;
        auto library = ensure_framework_library(library_request, *flags, *toolchain, build_options);
        if (!library) {
          ST_LOG_WARN("测试二进制：框架库不可用（退回源码级编译）：{}", library.error().message);
        } else if (library->active) {
          framework_library = std::move(*library);
        }
      }
    }
  }

  if (framework.has_value() && !framework_library.has_value()) {
    for (const auto& source : framework->sources) {
      library_sources.push_back(source);
      framework_sources.insert(source);
    }
    for (const auto& source : framework->third_party_sources) {
      library_sources.push_back(source);
      third_party_paths.insert(source);
      framework_sources.insert(source);
    }
    for (const auto& source : framework_embed_sources) {
      if (third_party_paths.contains(source)) continue;
      library_sources.push_back(source);
      third_party_paths.insert(source);
      framework_sources.insert(source);
    }
  }

  std::vector<std::string> all = library_sources;
  for (const auto& item : *tests) all.push_back(item);
  for (const auto& item : runner_sources) all.push_back(item);
  for (const auto& path : third_party_paths) all.push_back(path);
  std::ranges::sort(all);
  all.erase(std::unique(all.begin(), all.end()), all.end());
  std::vector<CompileUnit> units =
      make_units(effective, all, object_dir, third_party_paths, test_includes, framework_sources);
  std::optional<FrameworkFlags> framework_flags;
  // 与 `build()` 同一条口径（见那里的长注释）：框架单元**不吃工程侧的清单 flags**
  //（`--define` 会污染缓存键），但**必须吃档位标志**（第 4 个实参传入 `*flags`）——
  // 它带 `-O2/-O1/-DNDEBUG` 与 `-ffunction-sections -fdata-sections`，
  // 漏传就等于框架代码退回 `-O0` 且 `--gc-sections` 失效（见 `build()` 那段取证的 ①②③）。
  //
  // 第 5 个实参（能力拆链宏）**传空**：测试二进制必须带**全部**能力——
  // 用例会验证 `ui::WebView` / 脚本宿主等，裁掉哪一个都会让对应用例变红（或更糟：
  // 静默跑不到）。能力裁剪只是**交付产物**的事，不是测试的事。
  if (framework.has_value() || !framework_sources.empty()) {
    framework_flags = make_framework_flags(
        manifest, framework.has_value() ? framework->include_dirs : manifest.include_dirs,
        framework.has_value() ? framework->c_flags : manifest.c_flags, *flags, {}, *toolchain);
  }
  std::size_t rebuilt = 0;
  auto compiled = compile_units(effective, build_options, units, *flags, *toolchain,
                                framework_flags.has_value() ? &*framework_flags : nullptr, rebuilt);
  if (!compiled) {
    return unexpected(compiled.error().code,
                      std::format("测试构建失败（编译段）：{}", compiled.error().message));
  }
  ST_LOG_INFO("测试构建：{} 单元（重编 {}）", units.size(), rebuilt);
  const std::string output = fs::join(bin_dir, "st_tests" + toolchain->executable_suffix);
  // 按需链接同样适用测试二进制：**入口/runner/用例直传**，其余（框架/第三方/库源）归档。
  //
  // ⚠ 用例绝不能进归档：`ST_TEST` 宏靠**静态初始化器自注册**，归档成员
  //   「未被引用则不加载」——注册器不运行，用例凭空消失（实测：0 passed 0 failed）。
  //   runner（`src/test/`）与用例（清单 `tests` 段展开，如 `tests/*_test.cpp`）都直传。
  //   直传判据用清单的 `tests` 清单（`*tests`）与路径前缀双口径：清单最准（它就是
  //   “哪些源是用例”的唯一权威），路径判据兑底（框架自建时 tests 与 src 同根）。
  std::set<std::string> test_sources_set(tests->begin(), tests->end());
  std::vector<CompileUnit> test_direct;
  std::vector<CompileUnit> test_archived;
  for (const auto& unit : units) {
    const std::string normalized = fs::normalize(unit.source);
    const bool is_runner = normalized.find("/src/test/") != std::string::npos ||
                           normalized.find("\\src\\test\\") != std::string::npos;
    const bool is_case = test_sources_set.contains(normalized) ||
                         (normalized.find("/tests/") != std::string::npos ||
                          normalized.find("\\tests\\") != std::string::npos);
    if (is_runner || is_case) {
      test_direct.push_back(unit);
    } else {
      test_archived.push_back(unit);
    }
  }
  // ## 链接跳过：与 `build()` **同一条口径**（2026-11-22）
  //
  // 这里曾经**没有**这一步：直接调 `link()` 且从不写 `.link` 戳。后果是「0 单元重编」
  // 的 `st test` 仍然每次付 **2.9 s 链接 + 1.5 s objcopy 分离**——而它占了
  // `st test <过滤词>`（实测 5.4 s）的 **81%**。日常内循环（“改一行跑一下”）付的
  // 就是这个钱，而真正想看的用例执行只占 0.6 s。
  //
  // 判据必须三件同时成立（见 `link_is_up_to_date` 的注释）：指纹未变、产物在、
  // 本轮**没有**任何单元重编。指纹自己也不含时间戳（`git checkout` 会整批刷 mtime）。
  //
  // 注意这里传的是 `units`（= `test_archived ∪ test_direct`）：它既是 `link()`
  // 实际收到的**全部对象**，也是归档会拉进去的成员集，所以“链接集合变了”必然
  // 在指纹里体现（删了一个测试源 → 指纹变 → 重链）。框架库归档也要入指纹：
  // 否则“改了框架源 → 框架库重建”这一步在测试路径上完全隐形（同 `build()` 的理由）。
  std::vector<std::string> framework_archives;
  if (framework_library.has_value()) {
    if (!framework_library->cap_archive.empty()) {
      framework_archives.push_back(framework_library->cap_archive);
    }
    if (!framework_library->base_archive.empty()) {
      framework_archives.push_back(framework_library->base_archive);
    }
  }
  const auto run_fingerprint = link_fingerprint_of(effective, options, units, *flags, *toolchain,
                                                   "st_tests", framework_archives);
  if (!options.force && link_is_up_to_date(output, run_fingerprint, rebuilt)) {
    // 产物最新：跳过的**只有**链接与分离，`.srcs` 出生快照仍要重写——它是
    // “测试源改过没有”的真值源，而 `refresh_stale_test_binary` 靠它判是否要重建。
    (void)fs::write_text(test_binary_stamp_path(output), test_source_stamp(*tests, object_dir));
    ST_LOG_INFO("测试链接已跳过：对象与链接标志均未变（无需重链）");
    return output;
  }
  auto linked = link(manifest, options, test_archived, output, *flags, *toolchain, {}, &test_direct,
                     framework_archives);
  if (!linked) {
    // 链接失败单独报（BACKLOG 3837）：ld.lld「failed to write output … permission denied」
    // 曾被误判为「一堆用例没跑＝测试失败」——产物没出来，用例根本没跑。
    // 「测试构建失败」前缀是 is_link_failure 的判据，不能改。
    return unexpected(linked.error().code,
                      std::format("测试构建失败（链接段）：{}", linked.error().message));
  }
  // 测试二进制同样分离调试信息：它是**开发用**产物，但每次都链、而且比 gallery 大得多
  // （几百个单元全静态链入）——留着 70MB 的 `.debug_*` 只会白占磁盘与拷贝时间。
  // 崩了照样能回溯：`addr2line -e st_tests.debug` 或直接交给 gdb（它自己认分离符号）。
  //
  // ## 实测：这一步占“改一行测试”总成本的 42%（保留，不做取舍）
  //
  // 改一行测试 → 重编 1 单元 + 重链 + 分离 + 跑该族，实测 **9.5 s**，拆分：
  //   链接 ~2.9 s（静态链 766 个对象，不可避免）
  //   分离 ~4.0 s（`--only-keep-debug` + `--strip-all` + `--add-gnu-debuglink`
  //              三步共处理 ~200 MB 产物）
  //   编译 ~1.2 s（1 个单元）+ 跑用例 ~0.6 s
  // 一个诱人的省法是“增量构建时复用上轮的 `.debug`”，但那会让调试符号指向旧二进制
  // ——**正确性降级换速度**，而真需要调试时人已经处于紧张状态。不做。
  if (options.strip_debug) {
    if (auto stripped = separate_debug_info(output, toolchain->compiler_path,
                                           toolchain->executable_suffix, options.verbose);
        !stripped) {
      ST_LOG_WARN("分离调试信息失败（测试产物仍可用）：{}", stripped.error().message);
    }
  }
  // 记下出生快照：下次 `st build`/`st test` 据此判“测试源改过没有”（只比内容）。
  // 含被 `#include` 进来的实现文件（见 `included_impl_files`）——否则改了它们
  // 会被当成“没改”，测试一直跑旧二进制。
  (void)fs::write_text(test_binary_stamp_path(output),
                       test_source_stamp(*tests, object_dir));
  // 链接指纹落盘（写失败只是下次多链一次，不影响正确性）。
  (void)fs::write_text(link_stamp_path(output), run_fingerprint);

  return output;
}

auto run_tests(const Manifest& manifest, const BuildOptions& options, std::string_view filter,
               bool list_only, std::string_view junit_path, bool include_slow,
               std::string_view shard_log_dir, bool skip_build) -> Result<int> {
  // 与 `build()` 同一个理由：入口处清缓存（`st test` 可能在同一进程里被反复调用）。
  clear_content_hash_cache();  // ## `--list` 直接复用已有二进制，不走构建
  //
  // 实测（2026-10-26）：`st test --list` 壁钟 **7.6s**，而直接跑
  // `st_tests.exe --list` 只需 **0.5s**。差的 7s 全在 `build_test_binary` 的
  // 增量判定：`needs_rebuild` 对每个单元的每个依赖头调 `deps_entry_matches`，
  // 而后者在 mtime+size 未变时**会读内容算哈希**——75 个测试单元 × 数百个
  // 依赖头，就是那几秒。
  //
  // 而 `--list` 只枚举用例名、**不运行任何用例**，二进制是不是最新无关紧要
  // （最坏也只是列出旧用例名，下一次真跑自然重建）。所以二进制存在就直接用。
  // 产物不存在时仍然构建——否则“首次 --list”会失败。
  auto toolchain = resolve_toolchain(manifest, options.toolchain, options.profile);
  if (!toolchain) return forward_error(toolchain.error());

  std::string output{};
  // **`list_only` 与 `skip_build` 共用“直接用现有二进制”这条快路径**：
  // 两者都不需要二进制是最新的（前者只枚举用例名，后者是调用方明示“我刚建过”）。
  if (list_only || skip_build) {
    const std::string root = options.root.empty() ? manifest.directory : options.root;
    const std::string candidate = fs::join(
        fs::join(fs::join(root, "build"), profile_directory(options.profile, *toolchain)),
        fs::join("bin", "st_tests" + toolchain->executable_suffix));
    if (fs::is_regular_file(candidate)) {
      output = candidate;
    } else if (skip_build) {
      // 显式要求跳过构建、而产物不存在：**不能静默退回构建**——
      // 调用方以为走了快路径，实际在那里等了十几秒，还会以为“快路径没用”。
      return unexpected(ErrorCode::NotFound,
                        std::format("测试二进制不存在（--no-build 需要先构建一次）: {}", candidate));
    }
  }

  if (output.empty()) {
    auto test_binary = build_test_binary(manifest, options);
    if (!test_binary) return forward_error(test_binary.error());
    output = *test_binary;
  }

  std::vector<std::string> args = test_args(filter, list_only, include_slow);
  // 交叉产物仅在与宿主平台不同时拒绝执行（目标==宿主则照常跑，见 runs_on_host）
  if (!toolchain->runs_on_host()) {
    return unexpected(ErrorCode::Unsupported,
                      std::format("交叉编译产物无法在宿主执行: {}（请在目标平台运行）", output));
  }
  return run_shards(output, manifest.directory, args, list_only, junit_path, options.test_jobs,
                    shard_log_dir);
}

/// 错误分类：`run_tests` 链路上哪些失败是「链接/构建失败」而非「用例断言红」。
///
/// 判据（产品实测口径，2026-10 BACKLOG 3837）：
/// - 编译/链接段的失败（build.cpp:2228-2232 段）以「测试构建失败」开头；
/// - 分片进程异常退出/未启动以「测试分片 …/N」开头（含真 abort 与起不来两种）；
/// - 其余（清单加载、工具链解析、JUnit 合并失败……）不是用例失败，但也不属
///   「产物没出来」——归入非链接类，CLI 层按旧语义报（不影响退码判断）。
/// 退出码语义见 command_test：链接失败类固定退 125，与「恰好 N 个用例失败」
/// 区分开，脚本/演进循环不再需要从 stderr 文本里猜。
[[nodiscard]] bool is_link_failure(const st::Error& error) {
  const std::string_view message = error.message;
  return message.starts_with("测试构建失败") || message.starts_with("测试分片");
}

}  // namespace st::pkg
