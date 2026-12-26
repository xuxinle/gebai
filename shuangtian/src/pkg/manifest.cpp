#include "st/pkg/manifest.hpp"

#include <array>
#include <cstddef>
#include <format>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "st/core/error.hpp"
#include "st/core/fs.hpp"
#include "st/core/json.hpp"
#include "st/core/string.hpp"
#include "st/pkg/semver.hpp"

namespace st::pkg {
namespace {

/// 本层已识别的顶层字段（其余进 `extra_fields`，回写时保留）。
inline constexpr std::array<std::string_view, 24> known_keys{
    "name",       "version",     "kind",        "modules",        "include_dirs",
    "sources",    "tests",       "flags",       "defines",        "system_libs",
    "targets",    "dependencies", "dependency_modules", "dependency_system",
    "third_party_sources", "capability_sources", "c_flags", "embed", "optional_embed",
    "toolchains", "framework",
    "shuangtian_pkg_format", "log", "cxx_standard"};

[[nodiscard]] auto known_key(std::string_view key) -> bool {
  for (const auto candidate : known_keys) {
    if (candidate == key) return true;
  }
  return false;
}

[[nodiscard]] auto to_array(const std::vector<std::string>& items) -> st::Json {
  st::Json array = st::Json::array();
  for (const auto& item : items) array.push_back(item);
  return array;
}

[[nodiscard]] auto parse_target(const std::string& name, const st::Json& json) -> Result<TargetSpec> {
  if (!json.is_object()) {
    return unexpected(ErrorCode::Parse, std::format("目标 {} 必须是 JSON 对象", name));
  }
    TargetSpec target;
  target.name = name;
  target.kind = json_get_string(json, "kind", "executable");
  // kind 必须显式合法：拼错（如 "lib" / "static-library"）不能静默当 executable——
  // 那会得到一个名叫 `xxx` 的可执行文件，而清单里写的是“库”，排查时看不出。
  //
  // `"group"`（2026-11-04 新增）：**合成目标**——本身不编译任何单元，只是把
  // `targets` 里列的一批目标串起来依次构建（
  // `st build all` = 构建清单里所有真实应用）。
  // 为何需要它：仓里有 150+ 个目标，其中 ~140 个是一次性探针（`tools/*_probe.cpp`）；
  // “把应用全编一遗”不该把所有探针也带上（那是几分钟到十几分钟的差别）。
  //
  // `"shared"`（2026-12-05 新增）：**共享库**（Windows `.dll` / Linux `.so` / macOS `.dylib`）。
  // 用途：把可选的大体积能力（如 tree-sitter 语法表）搬出 exe，按需要使用。
  // 与 `library` 的区别：`library` 是静态归档（链接时并入产物），`shared` 是运行时加载
  //（产物独立存在，调用方自己 `dlopen`/`LoadLibrary`）。
  if (target.kind != "executable" && target.kind != "library" && target.kind != "group" &&
      target.kind != "shared") {
    return unexpected(ErrorCode::Parse,
                      std::format("目标 {} 的 kind 非法：{}（只能是 executable / library / shared / group）",
                                  name, target.kind));
  }
  target.sources = json_get_string_array(json, "sources");
  target.flags = json_get_string_array(json, "flags");
  // 目标级链接标志（只给链接器）：见 `TargetSpec::link_flags` 的注释。
  target.link_flags = json_get_string_array(json, "link_flags");
  target.plugins = json_get_string_array(json, "plugins");
  target.exclude_sources = json_get_string_array(json, "exclude_sources");
  target.include_sources = json_get_string_array(json, "include_sources");
  target.include_third_party_sources =
      json_get_string_array(json, "include_third_party_sources");
  target.include_dirs = json_get_string_array(json, "include_dirs");
  target.optional_include_dirs = json_get_string_array(json, "optional_include_dirs");
  target.optional_sources = json_get_string_array(json, "optional_sources");
  target.embed = json_get_string_array(json, "embed");
  target.optional_embed = json_get_string_array(json, "optional_embed");
  target.libraries = json_get_string_array(json, "libraries");
  if (const st::Json* flag = st::json_find(json, "inherit_project_embed");
      flag != nullptr && flag->is_boolean()) {
    target.inherit_project_embed = flag->get<bool>();
  }
  // `log`：目标级覆盖（缺省吃工程级）。
  // 用 `st::json_find` 判“键在不在”——否则无法区分“未指定”与“显式 false”。
  if (const st::Json* log_value = st::json_find(json, "log"); log_value != nullptr && log_value->is_boolean()) {
    target.log_enabled = log_value->get<bool>();
  }
  // 链接子系统与图标。解析层**不做平台判断**：清单是纯数据，
  // “非 Windows 时忽略”由构建层决定（否则同一份清单在不同宿主上语义不一）。
  target.system = json_get_string(json, "system", "console");
  target.icon = json_get_string(json, "icon", "");
  // 共享库导出白名单（`.def` 文件）。语义与平台判断同上：解析层只收值，
  // “非 Windows 时忽略”由构建层决定。
  target.exports = json_get_string(json, "exports", "");
  if (target.system != "console" && target.system != "gui") {
    return unexpected(ErrorCode::Parse, std::format("目标 {} 的 system 只能是 console 或 gui，得到：{}",
                                                    name, target.system));
  }
  // 目标专属宏（如 `ST_NO_SCRIPT=1`）：只对本目标的单元生效。
  // 写法与工程级 `defines` 一致（裸名，不带 `-D`）。交叉工具链的 `defines`
  // 是另一回事（那个在 toolchains 段，作用是整条工具链）。
  target.defines = json_get_string_array(json, "defines");
  return target;
}

/// 版本约束文本：前缀 `?` 表示可选依赖（求解器语义），校验时剥离。
[[nodiscard]] auto validate_version_req(std::string_view text, std::string_view name) -> Status {
  std::string_view body = st::trim(text);
  if (!body.empty() && body.front() == '?') body = st::trim(body.substr(1));
  if (body.empty()) return ok();
  const auto parsed = VersionReq::parse(body);
  if (!parsed) {
    return unexpected(parsed.error().code,
                      std::format("依赖 {} 的版本约束非法（{}）：{}", name, body,
                                  parsed.error().message));
  }
  return ok();
}

[[nodiscard]] auto parse_dependency(const st::Json& json) -> Result<DependencySpec> {
  DependencySpec spec;
  if (json.is_string()) {
    const std::string text = json_as_string(json);
    const std::size_t at = text.rfind('@');
    if (at == std::string::npos || at == 0) {
      spec.name = text;
    } else {
      spec.name = text.substr(0, at);
      spec.version_req = text.substr(at + 1);
    }
  } else if (json.is_object()) {
    spec.name = json_get_string(json, "name");
    spec.version_req = json_get_string(json, "version", "*");
    const auto source = source_spec_from_object(json);
    if (!source) return forward_error(source.error());
    spec.source = *source;
  } else {
    return unexpected(ErrorCode::Parse, "依赖项必须是对象或 \"name@req\" 字符串");
  }
  if (spec.name.empty()) return unexpected(ErrorCode::Parse, "依赖项缺少 name");
  if (spec.version_req.empty()) spec.version_req = "*";
  // **`?` 前缀 = 可选依赖**（从版本约束里取出来，存成布尔）。
  //
  // 之前它只在校验时被 trim 掉、**不产生任何行为差异**（写不写一样）。
  // 现在它决定"拉取/目录缺失时是否允许跳过"（见 `DependencySpec::optional`）。
  {
    const std::string_view trimmed = st::trim(spec.version_req);
    if (!trimmed.empty() && trimmed.front() == '?') {
      spec.optional = true;
      spec.version_req = std::string(st::trim(trimmed.substr(1)));
      if (spec.version_req.empty()) spec.version_req = "*";
    }
  }
  // 对象形态也允许显式写 `"optional": true`（比 `?` 前缀好读，两种都支持）。
  if (json.is_object() && st::json_get_bool(json, "optional", false)) spec.optional = true;
  if (const Status valid = validate_version_req(spec.version_req, spec.name); !valid) {
    return forward_error(valid.error());
  }
  return spec;
}

[[nodiscard]] auto expand_patterns(const std::string& directory,
                                   const std::vector<std::string>& patterns,
                                   std::string_view field) -> Result<std::vector<std::string>> {
  if (patterns.empty()) return std::vector<std::string>{};
  if (directory.empty()) {
    return unexpected(ErrorCode::Invalid,
                      std::format("清单缺少 directory，无法展开 {} 的 glob", field));
  }
  std::vector<std::string> files;
  std::set<std::string> seen;
  for (const auto& pattern : patterns) {
    const auto matched = st::fs::expand_glob(directory, pattern);
    if (!matched) return forward_error(matched.error());
    for (const auto& relative : *matched) {
      if (!seen.insert(relative).second) continue;
      files.push_back(st::fs::join(directory, relative));
    }
  }
  return files;
}

// ## glob 展开缓存（进程级，键 = 清单目录 + 字段名）
//
// 一次构建里同一份清单会被展开两三轮（`source_files` / `third_party_files` /
// 框架清单的同一对），而每轮都是一次目录遍历（实测本仓 `source_files` **~300 ms**、
// `third_party_files` **~190 ms**）。目录内容在一次构建里不会变。
//
// 为什么键是「目录 + 字段 + 模式清单」而不是 `this`：`build()` 里会出现多份 `Manifest` 副本
// （`effective = manifest`、`framework_manifest`），但它们的**源集语义相同**。
// 用目录+字段才能让这些副本共享同一份展开结果。
//
// ⚠ **模式清单必须入键**（不包含全局地址）：只按目录+字段做键时，
// 同一目录下**两份不同清单**（测试里的小工程与它自己、或工程清单与框架清单）会
// 互相拿到对方的展开结果——症状是“只检出了 0 个单元”（`check_only_writes_no_artifacts`
// 就是这么红的）。比内容比地址稳：副本也照样命中。
//
// 失效：`build()` / `run_tests()` 入口 `clear_glob_cache()`（与
// `clear_content_hash_cache` 同一时机、同一理由：`st watch` 会在同一进程里反复构建）。
// lint-allow: L8 进程级缓存（一次构建内复用；入口随 clear_glob_cache() 清空）
std::mutex g_expand_mutex{};
// lint-allow: L8 同上（与 mutex 配套的展开结果表）
std::map<std::string, Result<std::vector<std::string>>> g_expand_cache{};

[[nodiscard]] auto expand_patterns_cached(const Manifest& manifest, std::string_view field)
    -> Result<std::vector<std::string>> {
  const std::vector<std::string>& patterns = [&]() -> const std::vector<std::string>& {
    if (field == "sources") return manifest.sources;
    if (field == "third_party_sources") return manifest.third_party_sources;
    if (field == "capability_sources") return manifest.capability_sources;
    return manifest.tests;
  }();
  // 键 = 目录 + 字段 + **模式清单**（见上方注释：只按目录+字段会让同目录的两份
  // 不同清单互相串味——实测症状是 `check_only_writes_no_artifacts` 报“只检出 0 个单元”）。
  std::string key = manifest.directory;
  key.append("\n").append(field);
  for (const auto& pattern : patterns) key.append("\n").append(pattern);
  {
    const std::scoped_lock lock(g_expand_mutex);
    if (const auto found = g_expand_cache.find(key); found != g_expand_cache.end()) return found->second;
  }
  auto expanded = expand_patterns(manifest.directory, patterns, field);
  {
    const std::scoped_lock lock(g_expand_mutex);
    g_expand_cache.emplace(key, expanded);
  }
  return expanded;
}

void clear_expand_cache() {
  const std::scoped_lock lock(g_expand_mutex);
  g_expand_cache.clear();
}

}  // namespace

auto source_kind_name(SourceSpec::Kind kind) -> std::string_view {
  switch (kind) {
    case SourceSpec::Kind::Path: return "path";
    case SourceSpec::Kind::Http: return "http";
    case SourceSpec::Kind::GitTarball: return "git-tarball";
    case SourceSpec::Kind::Registry: return "registry";
  }
  return "path";
}

auto parse_source_kind(std::string_view text) -> Result<SourceSpec::Kind> {
  const std::string lowered = st::ascii_lower(st::trim(text));
  if (lowered == "path" || lowered == "local" || lowered == "dir" || lowered == "directory") {
    return SourceSpec::Kind::Path;
  }
  if (lowered == "http" || lowered == "https" || lowered == "url") return SourceSpec::Kind::Http;
  if (lowered == "git-tarball" || lowered == "git_tarball" || lowered == "tarball" ||
      lowered == "git" || lowered == "archive") {
    return SourceSpec::Kind::GitTarball;
  }
  if (lowered == "registry" || lowered == "index") return SourceSpec::Kind::Registry;
  return unexpected(ErrorCode::Parse, std::format("未知依赖来源类型: {}", std::string(text)));
}

auto source_to_json(const SourceSpec& spec) -> st::Json {
  st::Json json = st::Json::object();
  json["kind"] = std::string(source_kind_name(spec.kind));
  json["location"] = spec.location;
  if (!spec.sha256.empty()) json["sha256"] = spec.sha256;
  return json;
}

auto source_spec_from_object(const st::Json& json) -> Result<SourceSpec> {
  if (!json.is_object()) return unexpected(ErrorCode::Parse, "依赖来源必须是 JSON 对象");
  SourceSpec spec;
  const st::Json* nested = json_find(json, "source");
  const st::Json& outer_sha256 = json_child(json, "sha256");
  if (nested != nullptr && nested->is_object()) {
    const auto kind = parse_source_kind(json_get_string(*nested, "kind", "path"));
    if (!kind) return forward_error(kind.error());
    spec.kind = *kind;
    spec.location = json_get_string(*nested, "location", json_get_string(*nested, "url"));
    spec.sha256 = json_get_string(*nested, "sha256");
    if (spec.sha256.empty()) spec.sha256 = json_as_string(outer_sha256);
    return spec;
  }
  if (nested != nullptr && !nested->is_null()) {
    return unexpected(ErrorCode::Parse, "source 字段必须是 JSON 对象");
  }
  const auto kind = parse_source_kind(json_get_string(json, "kind", "path"));
  if (!kind) return forward_error(kind.error());
  spec.kind = *kind;
  spec.location = json_get_string(json, "location");
  if (spec.location.empty()) spec.location = json_get_string(json, "url");
  spec.sha256 = json_get_string(json, "sha256");
  return spec;
}

auto Manifest::find_target(std::string_view target_name) const -> const TargetSpec* {
  for (const auto& target : targets) {
    if (target.name == target_name) return &target;
  }
  return nullptr;
}

auto Manifest::find_toolchain(std::string_view toolchain_name) const -> const ToolchainSpec* {
  for (const auto& toolchain : toolchains) {
    if (toolchain.name == toolchain_name) return &toolchain;
  }
  return nullptr;
}

auto Manifest::source_files() const -> Result<std::vector<std::string>> {
  return expand_patterns_cached(*this, "sources");
}

auto Manifest::third_party_files() const -> Result<std::vector<std::string>> {
  return expand_patterns_cached(*this, "third_party_sources");
}

auto Manifest::capability_files() const -> Result<std::vector<std::string>> {
  return expand_patterns_cached(*this, "capability_sources");
}

auto Manifest::test_files() const -> Result<std::vector<std::string>> {
  return expand_patterns_cached(*this, "tests");
}

auto Manifest::clear_glob_cache() const -> void { clear_expand_cache(); }

auto Manifest::parse_json(const st::Json& json, std::string_view directory) -> Result<Manifest> {
  if (!json.is_object()) return unexpected(ErrorCode::Parse, "清单根节点必须是 JSON 对象");

  Manifest manifest;
  manifest.name = json_get_string(json, "name");
  if (manifest.name.empty()) return unexpected(ErrorCode::Parse, "清单缺少 name 字段");
  manifest.version = json_get_string(json, "version", "0.1.0");
  if (manifest.version.empty()) manifest.version = "0.1.0";
  const auto version = Version::parse(manifest.version);
  if (!version) {
    return unexpected(ErrorCode::Parse, std::format("清单 version 非法（{}）：{}", manifest.version,
                                                    version.error().message));
  }
  manifest.kind = json_get_string(json, "kind", "static_library");
  if (manifest.kind.empty()) manifest.kind = "static_library";
  // `cxx_standard`：C++ 语言标准年号（`-std=c++XX` 的 XX）。构建侧所有标志的**唯一来源**。
  // 允许的取值域由 `cxx_standard_flag` 判定：域外值直接报错而不是静默回落——
  // 静默回落会让"清单写了 23、实际用 20 编"这种偏差一路隐形到产物里。
  const auto standard = json_get_i64(json, "cxx_standard",
                                     static_cast<std::int64_t>(Manifest::kDefaultCxxStandard));
  if (standard < 0 || standard > 999 || Manifest::cxx_standard_flag(
                                            static_cast<std::uint32_t>(standard))
                                        .empty()) {
    return unexpected(ErrorCode::Parse,
                      std::format("清单 cxx_standard 非法（{}）：支持 20..26", standard));
  }
  manifest.cxx_standard = static_cast<std::uint32_t>(standard);
  manifest.directory = std::string(directory);
  manifest.modules = json_get_string_array(json, "modules");
  manifest.include_dirs = json_get_string_array(json, "include_dirs");
  manifest.sources = json_get_string_array(json, "sources");
  manifest.third_party_sources = json_get_string_array(json, "third_party_sources");
  manifest.capability_sources = json_get_string_array(json, "capability_sources");
  manifest.c_flags = json_get_string_array(json, "c_flags");
  if (manifest.c_flags.empty()) manifest.c_flags = {"-std=gnu11"};
  manifest.tests = json_get_string_array(json, "tests");
  manifest.flags = json_get_string_array(json, "flags");
  manifest.embed = json_get_string_array(json, "embed");
  manifest.defines = json_get_string_array(json, "defines");
  manifest.system_libs = json_get_string_array(json, "system_libs");
  // `log`：日志代码是否编进产物（缺省 `true` = 编进）。目标级同名键可覆盖单个目标。
  // 与构建档的关系：非 release 档默认**日志打开且落盘**（见 `entry.cpp` 的
  // `startup_configure_diagnostics`）；release 档默认不落盘（常驻进程写日志无止境），
  // 而要不要**编进**由这个开关定。
  manifest.log_enabled = json_get_bool(json, "log", true);

  // `lint.exempt`：`{ "L5": ["src/app/*.cpp"], … }` —— 规则 id → 路径 glob 列表。
  // 用于"这一层与框架的约定不同"这类**成片边界**（如业务层 worker 线程用异常传错）。
  // 非对象/非数组一律忽略而不是报错：清单里的 lint 段是**辅助配置**，
  // 写错它不该让构建失败——构建失败的原因应当是代码，不是 lint 配置的笔误。
  if (const st::Json* lint = st::json_find(json, "lint"); lint != nullptr && lint->is_object()) {
    if (const st::Json* exempt = st::json_find(*lint, "exempt");
        exempt != nullptr && exempt->is_object()) {
      // 注：nlohmann 的 `items()` 返回**代理对象**（不是 pair）——必须用结构化绑定，
      // 写 `entry.first/.second` 编译不过（与 `src/pkg/*.cpp` 其它遍历同口径）。
      for (const auto& [rule, patterns] : exempt->items()) {
        if (!patterns.is_array()) continue;
        std::vector<std::string> list;
        for (const auto& item : patterns) {
          if (item.is_string()) list.push_back(st::json_as_string(item));
        }
        if (!list.empty()) manifest.lint_exempt[rule] = std::move(list);
      }
    }
  }

  // `framework`：字符串简写或对象形态（`{"path": "...", "inherit_flags": true}`）
  if (const st::Json* framework = st::json_find(json, "framework"); framework != nullptr &&
                                                                    !framework->is_null()) {
    FrameworkSpec spec;
    if (framework->is_string()) {
      spec.path = st::json_as_string(*framework);
    } else if (framework->is_object()) {
      spec.path = json_get_string(*framework, "path");
      spec.inherit_flags = st::json_get_bool(*framework, "inherit_flags", true);
    } else {
      return unexpected(ErrorCode::Parse, "framework 必须是路径字符串或对象");
    }
    if (spec.path.empty()) {
      return unexpected(ErrorCode::Parse, "framework 缺少 path（框架根目录）");
    }
    // 相对路径按**清单所在目录**解析（不是调用者的 cwd）：否则从别的目录构建时框架会找不到
    if (st::fs::is_absolute(spec.path)) {
      spec.directory = st::fs::normalize(spec.path);
    } else {
      spec.directory = st::fs::normalize(st::fs::join(std::string(directory), spec.path));
    }
    manifest.framework = std::move(spec);
  }

  const st::Json& toolchains = json_child(json, "toolchains");
  if (toolchains.is_object()) {
    for (const auto& [name, value] : toolchains.items()) {
      if (!value.is_object()) {
        return unexpected(ErrorCode::Parse, std::format("工具链 {} 必须是 JSON 对象", name));
      }
      ToolchainSpec spec;
      spec.name = name;
      spec.compiler = json_get_string(value, "compiler");
      spec.c_compiler = json_get_string(value, "c_compiler");
      spec.platform = json_get_string(value, "platform");
      spec.system_libs = json_get_string_array(value, "system_libs");
      spec.defines = json_get_string_array(value, "defines");
      spec.executable_suffix = json_get_string(value, "executable_suffix");
      spec.extra_flags = json_get_string_array(value, "extra_flags");
  spec.suppressions = json_get_string_array(value, "suppressions");
  spec.target_triple = json_get_string(value, "target_triple");
      if (spec.compiler.empty()) {
        return unexpected(ErrorCode::Parse,
                          std::format("工具链 {} 缺少 compiler（交叉编译必须显式指定编译器）", name));
      }
      manifest.toolchains.push_back(std::move(spec));
    }
  }

  const st::Json& targets = json_child(json, "targets");
  if (!targets.is_null()) {
    if (!targets.is_object()) return unexpected(ErrorCode::Parse, "targets 必须是 JSON 对象");
    for (const auto& [name, value] : targets.items()) {
      const auto target = parse_target(name, value);
      if (!target) return forward_error(target.error());
      manifest.targets.push_back(*target);
    }
  }

  const st::Json& dependencies = json_child(json, "dependencies");
  const st::Json* source_deps = nullptr;
  if (dependencies.is_array()) {
    source_deps = &dependencies;
  } else if (dependencies.is_object()) {
    manifest.dependency_modules = json_get_string_array(dependencies, "modules");
    manifest.dependency_system = json_get_string_array(dependencies, "system");
    source_deps = json_find(dependencies, "source");
    if (source_deps != nullptr && !source_deps->is_array()) {
      if (source_deps->is_object()) {
        const auto single = parse_dependency(*source_deps);
        if (!single) return forward_error(single.error());
        manifest.dependencies.push_back(*single);
        source_deps = nullptr;
      } else if (!source_deps->is_null()) {
        return unexpected(ErrorCode::Parse, "dependencies.source 必须是数组或对象");
      } else {
        source_deps = nullptr;
      }
    }
  } else if (!dependencies.is_null()) {
    return unexpected(ErrorCode::Parse, "dependencies 必须是对象或数组");
  }

  if (source_deps != nullptr) {
    for (const auto& item : *source_deps) {
      const auto dependency = parse_dependency(item);
      if (!dependency) return forward_error(dependency.error());
      manifest.dependencies.push_back(*dependency);
    }
  }
  // 顶层兼容写法
  if (manifest.dependency_modules.empty()) {
    manifest.dependency_modules = json_get_string_array(json, "dependency_modules");
  }
  if (manifest.dependency_system.empty()) {
    manifest.dependency_system = json_get_string_array(json, "dependency_system");
  }

  for (const auto& [key, value] : json.items()) {
    if (known_key(key)) continue;
    manifest.extra_fields[key] = value;
  }
  return manifest;
}

auto Manifest::load(std::string_view path) -> Result<Manifest> {
  const auto text = st::fs::read_text(path);
  if (!text) return forward_error(text.error());
  const auto json = st::json_parse(*text);
  if (!json) {
    return unexpected(json.error().code,
                      std::format("清单解析失败（{}）：{}", std::string(path),
                                  json.error().message));
  }
  std::string directory = st::fs::parent(path);
  if (directory.empty()) directory = ".";
  const auto absolute = st::fs::absolute(directory);
  if (!absolute) return forward_error(absolute.error());
  return parse_json(*json, *absolute);
}

auto Manifest::find(std::string_view directory) -> Result<Manifest> {
  const std::string candidate = st::fs::join(directory, "st.pkg");
  if (!st::fs::is_regular_file(candidate)) {
    return unexpected(ErrorCode::NotFound,
                      std::format("目录下未找到 st.pkg: {}", std::string(directory)));
  }
  return load(candidate);
}

auto Manifest::cxx_standard_flag(std::uint32_t standard) -> std::string {
  // 接受域 20..26：下限是本仓源码的**实际**要求（`std::expected`/`<format>` 等已全面使用，
  // C++17 编不过）；上限是"还没发布的标准不猜拼法"。两种编译器族的拼法相同（都是 `-std=c++XX`），
  // 所以这里不需要按族分叉——这也是清单能保持跨平台的一点依据。
  if (standard < 20 || standard > 26) return {};
  return std::format("-std=c++{}", standard);
}

auto Manifest::to_json() const -> st::Json {
  st::Json json = st::Json::object();
  json["name"] = name;
  json["version"] = version;
  json["kind"] = kind;
  // `cxx_standard` **总是写出**（包括等于缺省值时）：它决定产物能不能用，
  // 隐式缺省在"清单被另一份工具读取"时就丢了语义。
  json["cxx_standard"] = static_cast<std::int64_t>(cxx_standard);
  json["modules"] = to_array(modules);
  json["include_dirs"] = to_array(include_dirs);
  json["sources"] = to_array(sources);
  if (!third_party_sources.empty()) json["third_party_sources"] = to_array(third_party_sources);
  if (!capability_sources.empty()) json["capability_sources"] = to_array(capability_sources);
  if (!c_flags.empty()) json["c_flags"] = to_array(c_flags);
  json["tests"] = to_array(tests);
  json["flags"] = to_array(flags);
  if (!embed.empty()) json["embed"] = to_array(embed);
  json["defines"] = to_array(defines);
  json["system_libs"] = to_array(system_libs);

  st::Json target_map = st::Json::object();
  for (const auto& target : targets) {
    st::Json entry = st::Json::object();
    entry["kind"] = target.kind;
    entry["sources"] = to_array(target.sources);
    if (!target.flags.empty()) entry["flags"] = to_array(target.flags);
    if (!target.link_flags.empty()) entry["link_flags"] = to_array(target.link_flags);
    if (!target.exclude_sources.empty()) entry["exclude_sources"] = to_array(target.exclude_sources);
    if (!target.include_sources.empty()) entry["include_sources"] = to_array(target.include_sources);
    if (!target.include_third_party_sources.empty()) {
      entry["include_third_party_sources"] = to_array(target.include_third_party_sources);
    }
    if (!target.include_dirs.empty()) entry["include_dirs"] = to_array(target.include_dirs);
    // 可选 include/源同样回写：丢了这两行，`st add` 类工具重写清单时会**静默丢掉**
    // 降级声明，于是下一台机器上构建又变成硬失败。
    if (!target.optional_include_dirs.empty()) {
      entry["optional_include_dirs"] = to_array(target.optional_include_dirs);
    }
    if (!target.optional_sources.empty()) {
      entry["optional_sources"] = to_array(target.optional_sources);
    }
    if (!target.embed.empty()) entry["embed"] = to_array(target.embed);
// 可选嵌入也回写：丢这一行会让 `st add` 类工具重写清单时**静默丢掉**降级声明，
// 于是下一台机器上构建又变成硬失败（而症状是“以前能编、现在不行”）。
if (!target.optional_embed.empty()) entry["optional_embed"] = to_array(target.optional_embed);
    if (!target.libraries.empty()) entry["libraries"] = to_array(target.libraries);
    if (target.inherit_project_embed.has_value()) {
      entry["inherit_project_embed"] = *target.inherit_project_embed;
    }
    target_map[target.name] = entry;
  }
  json["targets"] = target_map;

  if (framework.has_value()) {
    st::Json entry = st::Json::object();
    entry["path"] = framework->path;
    if (!framework->inherit_flags) entry["inherit_flags"] = false;
    json["framework"] = std::move(entry);
  }

  if (!toolchains.empty()) {
    st::Json toolchain_map = st::Json::object();
    for (const auto& toolchain : toolchains) {
      st::Json entry = st::Json::object();
      entry["compiler"] = toolchain.compiler;
      if (!toolchain.c_compiler.empty()) entry["c_compiler"] = toolchain.c_compiler;
      if (!toolchain.platform.empty()) entry["platform"] = toolchain.platform;
      if (!toolchain.system_libs.empty()) entry["system_libs"] = to_array(toolchain.system_libs);
      if (!toolchain.defines.empty()) entry["defines"] = to_array(toolchain.defines);
      if (!toolchain.executable_suffix.empty()) {
        entry["executable_suffix"] = toolchain.executable_suffix;
      }
      if (!toolchain.extra_flags.empty()) entry["extra_flags"] = to_array(toolchain.extra_flags);
      toolchain_map[toolchain.name] = entry;
    }
    json["toolchains"] = toolchain_map;
  }

  st::Json dependency_map = st::Json::object();
  dependency_map["modules"] = to_array(dependency_modules);
  st::Json source_deps = st::Json::array();
  for (const auto& dependency : dependencies) {
    st::Json entry = st::Json::object();
    entry["name"] = dependency.name;
    entry["version"] = dependency.version_req;
    if (dependency.optional) entry["optional"] = true;
    entry["source"] = source_to_json(dependency.source);
    source_deps.push_back(entry);
  }
  dependency_map["source"] = source_deps;
  dependency_map["system"] = to_array(dependency_system);
  json["dependencies"] = dependency_map;

  for (const auto& [key, value] : extra_fields.items()) {
    if (known_key(key)) continue;
    json[key] = value;
  }
  return json;
}

auto Manifest::write(std::string_view path, const Manifest& manifest) -> Status {
  return json_write_file(path, manifest.to_json(), true);
}

}  // namespace st::pkg
