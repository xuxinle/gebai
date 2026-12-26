/// `st` —— 霜天自研工具链 CLI（构建 / 测试 / 禁令扫描 / 依赖管理 / 自检）。
/// 自举：`bootstrap.sh` 用编译器直接产出本程序，之后一切构建都走这里（不经 CMake/Make）。

#include <algorithm>
#include <chrono>
#include <set>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "st/core/entry.hpp"
#include "st/core/fs.hpp"
#include "st/core/hash.hpp"
#include "st/core/print.hpp"
#include "st/core/log.hpp"
#include "st/core/process.hpp"
#include "st/core/string.hpp"
#include "st/core/thread_pool.hpp"
#include "st/core/time.hpp"
#include "st/pkg/build.hpp"
#include "st/pkg/cpp_lex.hpp"
#include "st/pkg/fetch.hpp"
#include "st/pkg/lint.hpp"
#include "st/pkg/manifest.hpp"
#include "st/pkg/memory_budget.hpp"
#include "st/pkg/registry.hpp"
#include "st/pkg/semver.hpp"
#include "st/pkg/stats.hpp"
#include "st/pkg/watch.hpp"

#include "cli_log.hpp"
#include "perf_request.hpp"

namespace {

struct Arguments {
  std::string command{};
  std::vector<std::string> positional{};
  std::map<std::string, std::string> options{};
  std::vector<std::string> flags{};
  /// **可重复选项**的多次取值（如 `--define A=1 --define B=2`）。
  ///
  /// 为何另开一份：`options` 是 map，同名会被**静默覆盖**——
  /// `--define A --define B` 只剩最后一个，编译器那边就少一个宏，
  /// 而这个丢失**不报错**（构建成功、只是行为不对）。
  std::map<std::string, std::vector<std::string>> repeated{};

  [[nodiscard]] auto has(std::string_view name) const -> bool {
    return std::ranges::find(flags, name) != flags.end();
  }
  /// 同名选项的全部取值（没给过 = 空）。
  [[nodiscard]] auto all(std::string_view name) const -> std::vector<std::string> {
    const auto iterator = repeated.find(std::string(name));
    return iterator != repeated.end() ? iterator->second : std::vector<std::string>{};
  }
  [[nodiscard]] auto get(std::string_view name, std::string fallback = {}) const -> std::string {
    const auto iterator = options.find(std::string(name));
    return iterator != options.end() ? iterator->second : fallback;
  }
  [[nodiscard]] auto number(std::string_view name, double fallback) const -> double {
    if (const auto iterator = options.find(std::string(name)); iterator != options.end()) {
      if (auto parsed = st::parse_f64(iterator->second); parsed.has_value()) return *parsed;
    }
    return fallback;
  }
  /// 多个别名里任一命中即取（如 `-j` 与 `--jobs`）——只认短形式会让 `--jobs 4` **静默失效**。
  [[nodiscard]] auto number_any(const std::vector<std::string_view>& names, double fallback) const
      -> double {
    for (const auto name : names) {
      if (const auto iterator = options.find(std::string(name)); iterator != options.end()) {
        if (auto parsed = st::parse_f64(iterator->second); parsed.has_value()) return *parsed;
      }
    }
    return fallback;
  }
};

/// `st` 版本——**单一真源**（`st version` / `st doctor` 共用）。
/// 与 `st.pkg` 的 `version`、`ST_VERSION` 宏（清单 defines）同步升版：
/// 此前两处字面量各写各的，已经漂移过一轮。
constexpr const char* kStpmVersion = "0.1.0";

/// **布尔选项**名单：它们没有值，后面跟的东西是**位置参数**，不是它们的值。
///
/// 为何必须显式列：解析器把 `--name <非减号开头>` 一律当成“带值选项”（见下方分支），
/// 于是 `st test --slow frame_cost` 会把 `frame_cost` 当成 `--slow` 的值——
/// filter 变空、全部用例都跑（实测）。同样的坑对 `--list`/`--san` 一直存在（如
/// `st test --list pkg_` 会列全部）。列在这里就一次性堵住。
[[nodiscard]] auto is_boolean_option(std::string_view name) -> bool {
  static constexpr std::string_view kBooleanOptions[] = {
      "san", "list", "slow", "verbose", "v", "force", "all", "help", "rules",
      "pch", "no-pch", "no-strip", "offline", "locked", "quiet", "release", "no-build",
      "no-auto-prune", "no-tests",
  };
  return std::ranges::find(kBooleanOptions, name) != std::end(kBooleanOptions);
}

/// **可重复选项**名单：同名可以给多次，值全部保留（见 `Arguments::repeated`）。
///
/// 只列“天然可累积”的：`--define`（多个宏）、`--include`（多个包含目录）。
/// 其余有值选项保持“最后一个生效”（如 `--profile`）。
[[nodiscard]] auto is_repeatable_option(std::string_view name) -> bool {
  static constexpr std::string_view kRepeatable[] = {"define", "include"};
  return std::ranges::find(kRepeatable, name) != std::end(kRepeatable);
}

[[nodiscard]] auto parse_arguments(int argc, char** argv) -> Arguments {
  Arguments arguments;
  for (int index = 1; index < argc; ++index) {
    const std::string_view raw = argv[index];
    if (raw.starts_with("--")) {
      const std::string_view body = raw.substr(2);
      const std::size_t equals = body.find('=');
      if (equals != std::string_view::npos) {
        const std::string name(body.substr(0, equals));
        const std::string value(body.substr(equals + 1));
        arguments.options[name] = value;
        if (is_repeatable_option(name)) arguments.repeated[name].push_back(value);
        continue;
      }
      // 布尔选项：直接记 flag，**绝不吃下一个参数**（见 `is_boolean_option`）。
      if (is_boolean_option(body)) {
        arguments.flags.emplace_back(body);
        continue;
      }
      // 下一个参数只要以 `-` 开头就不当值：否则 `--san -j 6` 会把 `-j` 吃成 `--san` 的值
      // （表现为"档位变成 debug + filter 变成 6"，两处都不报错，极难察觉）。
      if (index + 1 < argc && !std::string_view(argv[index + 1]).starts_with("-")) {
        const std::string name(body);
        const std::string value(argv[index + 1]);
        arguments.options[name] = value;
        if (is_repeatable_option(name)) arguments.repeated[name].push_back(value);
        ++index;
        continue;
      }
      arguments.flags.emplace_back(body);
      continue;
    }
    // 单破折号短选项（`-j 6` / `-j=6`）：不能只认 `--`——
    // 实测 `st test --san -j 6` 里 `-j` 与 `6` 都落进 positional，`6` 被当成测试过滤器
    // （表现为"只跑了 4 个测试"），并发设置完全没生效。
    if (raw.size() > 1 && raw.starts_with("-")) {
      const std::string_view body = raw.substr(1);
      const std::size_t equals = body.find('=');
      if (equals != std::string_view::npos) {
        const std::string name(body.substr(0, equals));
        const std::string value(body.substr(equals + 1));
        arguments.options[name] = value;
        if (is_repeatable_option(name)) arguments.repeated[name].push_back(value);
        continue;
      }
      // 短布尔选项（`-v`）同理不吃下一个参数。
      if (is_boolean_option(body)) {
        arguments.flags.emplace_back(body);
        continue;
      }
      if (index + 1 < argc && !std::string_view(argv[index + 1]).starts_with("-")) {
        const std::string name(body);
        const std::string value(argv[index + 1]);
        arguments.options[name] = value;
        if (is_repeatable_option(name)) arguments.repeated[name].push_back(value);
        ++index;
        continue;
      }
      arguments.flags.emplace_back(body);
      continue;
    }
    if (raw.starts_with("-") && raw.size() > 1) {
      arguments.flags.emplace_back(raw.substr(1));
      continue;
    }
    if (arguments.command.empty()) {
      arguments.command = std::string(raw);
    } else {
      arguments.positional.emplace_back(raw);
    }
  }
  return arguments;
}

void print_usage() {
  st::log::out(R"((霜天工具链 st — 自研包管理器与构建驱动

用法: st <命令> [参数]

命令:
  build [target]        构建工程或指定目标（--profile=quick|dev|debug|release|san，默认 dev；
                        -j N，--verbose，--force）
                        `st build all` = 构建**全部真实应用**（清单里的 `kind: "group"` 合成目标；
                        不含 ~140 个一次性探针）。新增应用时把它加进 `all` 的 libraries。
                                                  --no-strip 保留产物内调试信息（默认链接后分离到 <产物>.debug，
  产物本体可小 ~94%；gdb 会自动找分离符号）
  --no-pch          关闭预编译头（默认**开**：`.gch` 放全局缓存，233/234 个框架单元
  全部受益，6 个代表单元实测 −25.6%；排查 PCH 与编译器不兼容时用它）
  --define NAME=VALUE 追加编译宏（可重复；只作用于本次构建，不改 st.pkg）
  用途：打包“配置已预置”的产物而不把部署参数提交进仓库。
  例：st build xiaobai --define 'XIAOBAI_MODEL=\"deepseek-v4.1-flash\"'
  同名宏会覆盖清单里的（命令行写在清单宏之后）。
  --no-auto-prune   关闭**按需编译**（默认开）：默认根据包级依赖图，
  只编目标真正用到的框架单元（实测每个应用省 11~14% 单元）。
  排查“链接报 undefined reference 而源码里确实用了”时先加它验证推断。
                        --no-tests 不刷新过期的测试二进制（默认会**只构建不运行**地
                        同步一次，避免「改了断言→st build→直跑 st_tests→验旧代码」）
                        并发默认按**内存预算**推导（读 cgroup 上限，不再默认吃满核数）；
                        --jobs-large N 限超大单元并发（默认 1）；--max-memory MiB 覆盖预算
                        交叉编译：--toolchain=<名>（工具链在 st.pkg 的 toolchains 段声明）
  watch [target]        常驻监视源文件，改动后自动增量构建（Ctrl+C 退出）
                        --once 只盯一轮（脚本/CI）；--interval=ms 轮询间隔（默认 300）；
                        --debounce=ms 静默期（默认 250，防“保存到一半”）；
                        --initial-build 起手先编一次
                        不清“秒出”的边界：编译本身的时间不会变，省的是**等待**
  run <target> [args]   构建并运行目标（无头演示：run gallery -- --st-headless --st-frames 3）
                        ⚠ 壳层源码未改的目标**跳过构建**（XML/JS 是运行期读的，改它们不用编）：
                        判据是目标第一条 sources 比产物新不新；要强制重建加 `--force`
                        XML/JS 应用的改文件即生效（热重载）见 docs/hot-reload.md
  test [filter]         构建并运行单元测试（--san 开 ASan/UBSan 档，-j N 控并发；同支持 --jobs-large/--max-memory）
                        --slow 额外跑“慢/环境敏感”用例（量帧耗时/吞吐的性能门禁、
                        真编译的集成用例）——它们默认跳过：占测试壁钟近三分之一，
                        且在共享机器上会偶发红灯；显式写用例名仍会跑它
                        --list 只列用例不跑；--format junit [--junit-out 路径] 写逐用例报告（CI）
  lint [--explain RULE] 禁令扫描（CONVENTIONS §8；无参数即扫描工程，--rules 列出规则）
  check                  **只检查不产出**（-fsyntax-only）：不写 .o/.d、不读 PCH、不链接
                        与 build 走**同一套**单元枚举与标志组装，所以"检查过了"就是"编得过"
                        主要是**跨编译器门禁**：`st check --toolchain=clang`
                        实测全量 77 单元 ~15s（gcc 全量构建 36s），且无副作用、可重复跑
                        可查：未使用私有字段/未使用 lambda 捕获/隐式变号/死代码……
                        **不查链接期问题**（ODR 违反、符号缺失、ABI 不匹配）——那些得真链接
  deps                  列出并**回溯求解**第三方源码依赖（语义版本；--locked 只读 st.lock，
                        锁不住即失败——CI 可复现构建的兜底；传递依赖读各依赖自己的 st.pkg）
  fetch                 求解 + 获取依赖到共享缓存并写 st.lock（path/已解包目录源可直接用；
                        sha256 缺失时如实计算；http/归档解包待 st::codec 接入，见 DESIGN §7.4）
  vendor                把已获取的依赖源码固化进 vendor/ + vendor.lock（随仓库分发、
                        离线可构建）；--offline 禁网络只走本地/缓存
  doctor                环境自检（编译器/字体/显示后端/GPU/缓存）
  log [--tail N] [--grep 文本] [--list] [--full] [--action X]
                        读最近一次构建/测试日志（默认尾部 40 行；路径规则 .st/logs/）
  tree                  打印清单概览（目标、源文件数、依赖）
  init <name>           生成工程骨架（--framework=框架根；默认由 st 位置推断）
  clean [--all]         删除 build/ 全部档位与测试产物；--all 连 ~/.shuangtian/cache 一起清
  version               版本信息
  help                  本帮助
)");
}

[[nodiscard]] auto project_root() -> st::Result<std::string> {
  auto current = st::fs::current_dir();
  if (!current) return st::forward_error(current.error());
  return st::fs::absolute(*current);
}

[[nodiscard]] auto load_manifest(const Arguments& arguments) -> st::Result<st::pkg::Manifest> {
  const std::string path = arguments.get("manifest", "st.pkg");
  if (st::fs::is_regular_file(path)) return st::pkg::Manifest::load(path);
  auto root = project_root();
  if (!root) return st::forward_error(root.error());
  return st::pkg::Manifest::find(*root);
}

// —— 命令实现 ——

// 自检相关（定义在文件后部）：重建完要落一份出生快照，而 `st rebuild` 在更前面。
[[nodiscard]] auto self_stamp_path(const std::string& exe) -> std::string;
auto write_self_stamp(const std::string& exe) -> void;

/// **回收一次自重建留在 staging 旁边的所有副产品**。
///
/// ## 为何需要它（2026-11-28 实测：一个仓库里积了 15 GB）
///
/// 自重建把产物链到 `st.exe.new-<pid>`，而一把构建会在它旁边写下**四个**文件：
///
/// ```
/// st.exe.new-<pid>            ← 产物（会被 rename 成 st.exe，自然消失）
/// st.exe.new-<pid>.debug      ← 分离的调试信息（65 MB / 次）
/// st.exe.new-<pid>.link       ← 链接指纹侧车
/// st.exe.new-<pid>.srcs       ← 测试源快照侧车
/// ```
///
/// 旧代码只 `remove_file(staging)` 了**产物本体**，三个侧车从未被删——而它们已经
/// **rename 走了/没用**，于是每次自举留三份垃圾。实测：`build/bin` 下 795 个 pid ×
/// 3 个侧车 = **2393 个文件 / 15.0 GB**（`.debug` 一份 15~65 MB）。
///
/// 失败路径（编译失败/替换失败）同理：那时产物本体也还在，一起回收。
///
/// 注意：**不能**按目录扫描删所有 `*.new-*`——同一台机器可能同时跑着另一个 `st`
/// （并行构建/两个终端），它自己的 staging 正在用。所以只回收**本次进程的 pid**
/// 对应的那组文件名。
auto discard_staging_set(const std::string& staging) -> void {
  (void)st::fs::remove_file(staging);
  (void)st::fs::remove_file(staging + ".debug");
  (void)st::fs::remove_file(staging + ".link");
  (void)st::fs::remove_file(staging + ".srcs");
  (void)st::fs::remove_file(staging + ".rsp");
}

/// `st rebuild`：手工触发重建（与自动重建**同一份实现**）。
///
/// 与自动路径的差别只有一点：手工重建**不重跑命令**（人只是想更新工具），
/// 自动重建**必须重跑**（否则本次命令还在旧逻辑上跑，等于白重建）。
auto command_rebuild(const Arguments& arguments) -> int {
  auto manifest = load_manifest(arguments);
  if (!manifest) {
    std::fprintf(stderr, "错误: %s\n", manifest.error().to_string().c_str());
    return 1;
  }
  const auto exe_result = st::process::executable_path();
  if (!exe_result.has_value()) return 1;
  const std::string self = st::fs::normalize(*exe_result);
  const std::string staging = self + std::format(".new-{}", st::process::current_id());

  st::pkg::BuildOptions options;
  options.profile = arguments.get("profile", "dev");   // 与 bootstrap 默认一致
  options.target = "st";
  // ## 为何**不**设 `force = true`（2026-10-26 实测）
  //
  // 原先这里写 `force = true`，理由是“产物路径变了，增量缓存也对不上”。
  // 那句话是错的：`output_override` 只影响**最终链接产物的路径**
  // （见 `build.cpp`：`options.output_override.empty() ? default_output : options.output_override`），
  // 而对象目录 `object_dir` 完全不变 —— 那些 `.o` 仍然可复用。
  //
  // 代价实测：`st rebuild` 热态（无任何源码改动）**48.2s**，而它实际只需链接。
  // 构建工具自己的构建时间应当是**秒级**：改一行 `src/pkg/*.cpp` 只该重编它一个。
  //
  // 正确性：交付物是否正确取决于 `.o` 是不是新代码，而那由 `needs_rebuild`（含内容哈希）
  // 保证，与最终产物叫什么无关。自举后**用新工具重跑本次命令**（`rebuild_self_and_reexec`）
  // 也保证“新逻辑真的生效”——若新代码没进去，重跑后行为不会变，那是可观测的。
  options.force = false;
  options.no_tests = true;     // 只重建工具本身
  options.strip_debug = !arguments.has("no-strip");
  options.verbose = arguments.has("verbose") || arguments.has("v");
  options.output_override = staging;

  st::log::out("重建构建工具（目标 st，档位 {}）…\n", options.profile);
  const std::int64_t start = st::time::now_ns();
  auto stats = st::pkg::build(*manifest, options);
  if (!stats) {
    std::fprintf(stderr, "%s\n", stats.error().message.c_str());
    discard_staging_set(staging);   // 产物 + .debug/.link/.srcs 一起回收（见函数注释）
    return 1;
  }
  const std::string built = stats->artifact.empty() ? staging : stats->artifact;
  if (!st::fs::is_regular_file(built)) {
    std::fprintf(stderr, "重建失败：产物不存在（%s）\n", built.c_str());
    discard_staging_set(staging);
    return 1;
  }
  const std::string elapsed = st::time::format_duration_ns(st::time::now_ns() - start);

  // 旧文件改名而不是删除：Windows 上删不掉正在运行的 exe，但改名可以；
  // 留着它还能在"新版起不来"时立刻换回去。
  const std::string backup = self + ".old";
  (void)st::fs::remove_file(backup);
  if (auto moved = st::fs::rename(self, backup); !moved) {
    std::fprintf(stderr,
                 "无法替换正在运行的 %s（改名失败：%s）\n"
                 "  新产物已保留：%s\n",
                 self.c_str(), moved.error().message.c_str(), built.c_str());
    return 1;
  }
  if (auto placed = st::fs::rename(built, self); !placed) {
    std::fprintf(stderr, "新产物就位失败：%s\n", placed.error().message.c_str());
    (void)st::fs::rename(backup, self);
    return 1;
  }

  st::log::out("已重建 → {}（{}）\n", self, elapsed);
  // 落出生快照：下一次自检拿它比对（没快照只能保守跳过，那会让改构建逻辑不生效）。
  write_self_stamp(self);
  st::log::out("  旧版本备份在 {}\n", backup);
  st::log::out("  **当前进程仍跑旧逻辑；下次运行 st 即为新版。**\n");
  return 0;
}

/// 把**与命令无关**的构建选项从参数搬到 `BuildOptions`。
///
/// ## 这个函数存在的唯一理由：防止"某个 command 漏接某个选项"
///
/// 真实事故（2026-11-29）：`command_check` 自己手写了一份选项组装，漏掉了
/// `use_pch`，于是 `st check --no-pch` 的编译命令里**照样有** `-include prefix.hpp`
/// ——PCH 一直生效，而文档说它被关了。
///
/// 这个 bug 的形态值得记住：**它是静默的**。选项有默认值，漏接 = 静默用默认值，
/// 没有编译错误、没有运行时警告，只有"你以为的配置"和"实际配置"不一致。
/// 而 `--no-pch` 的用途恰恰是排查 PCH 相关问题——它不生效意味着那类排查
/// 一直在自欺（你以为关了，于是"PCH 无关"的结论全不成立）。
///
/// 所以这里把"参数 → 选项"集中一处：两个 command 调同一个函数，
/// **漏接在结构上不可能**（新增选项时只改这里）。
///
/// 不在本函数里的三类，因为它们**与命令语义相关**：
/// - `check_only` / `force`：检查与构建的增量语义不同
/// - `jobs` 的默认值：检查是纯 CPU（无写盘/无链接），构建要按内存预算推导
/// - `target` 的默认来源：build 取位置参数，check 取 `--target`
[[nodiscard]] auto apply_common_options(const Arguments& arguments) -> st::pkg::BuildOptions {
  st::pkg::BuildOptions options;
  options.profile = arguments.get("profile", "dev");
  options.toolchain = arguments.get("toolchain", "");
  options.verbose = arguments.has("verbose") || arguments.has("v");
  // 命令行宏与额外包含路径：构建与检查必须看到**同一份源码视图**，
  // 否则"构建能过、检查说不过"（或反过来）都毫无意义。
  options.extra_defines = arguments.all("define");
  options.extra_include_dirs = arguments.all("include");
  // PCH 默认**开**（`--no-pch` 关）。
  //
  // 历史提醒（别再走回头路）：2026-11-22 曾因“PCH 净损失 13%”把它默认关掉——
  // 那批测量里 GCC **静默丢弃**了 PCH（标志不匹配），量到的是“白读 108MB 再扔掉”。
  // 真实情况下 PCH 是净收益；且现在它已搬到全局缓存 + 创建时剔逐目标宏，
  // 233/234 个框架单元全部受益（6 个代表单元实测 −25.6%）。
  // 详见 `st::pkg::BuildOptions::use_pch` 的长注释。
  options.use_pch = !arguments.has("no-pch");
  // 按需编译默认**开**（`--no-auto-prune` 关）：从目标源算包包闭包，
  // 闭包外的框架单元不参与编译。实测每个应用可剔除 11~14% 的框架单元。
  // 详见 `st::pkg::BuildOptions::auto_prune` 与 `auto_prune_units`（含三道安全阀）。
  options.auto_prune = !arguments.has("no-auto-prune");
  // 调试信息分离默认开（`--no-strip` 关）：不分离的代价是“每个产物白胖 ~70MB”
  //（实测 dev 档 st.exe 76.96MB，其中 89% 是 `.debug_*`），而分离的代价是零。
  options.strip_debug = !arguments.has("no-strip");
  // 默认会顺带刷新过期的测试二进制（只构建、不运行）；`--no-tests` 关掉它。
  // 理由见 `BuildOptions::no_tests`：拿旧测试二进制做结论是 AI 迭代链上最贵的失误。
  options.no_tests = arguments.has("no-tests");
  // 框架库预构建默认**开**（`--no-framework-lib` 关）：把霜天框架源编成共享归档，
  // 独立应用只编自己的源（实测 388 个框架单元不再逐工程重编）。
  // 详见 `BuildOptions::no_framework_library` 与 `src/pkg/build.cpp` 的 `FrameworkLibrary` 长注释。
  options.no_framework_library = arguments.has("no-framework-lib");
  return options;
}

auto command_build(const Arguments& arguments) -> int {
  auto manifest = load_manifest(arguments);
  if (!manifest) {
    std::fprintf(stderr, "错误: %s\n", manifest.error().to_string().c_str());
    return 1;
  }
  // 与 `st check` 共用同一份选项组装（漏接在结构上不可能，见该函数的长注释）。
  st::pkg::BuildOptions options = apply_common_options(arguments);
  options.target = arguments.positional.empty() ? std::string{} : arguments.positional.front();
  options.force = arguments.has("force");
  const auto jobs = arguments.number_any({"j", "jobs"}, 0.0);
  options.jobs = jobs > 0.0 ? static_cast<std::size_t>(jobs) : 0;
  // 0 = 自动：按内存预算推导（见 `pkg/memory.hpp`）；显式给出则完全接管
  const auto jobs_large = arguments.number("jobs-large", 0.0);
  options.jobs_large = jobs_large > 0.0 ? static_cast<std::size_t>(jobs_large) : 0;
  const auto max_memory = arguments.number("max-memory", 0.0);
  options.max_memory_mb = max_memory > 0.0 ? static_cast<std::uint64_t>(max_memory) : 0;

  const std::int64_t start = st::time::now_ns();
  auto stats = st::pkg::build(*manifest, options);
  if (!stats) {
    std::fprintf(stderr, "%s\n", stats.error().message.c_str());
    return 1;
  }
  // ════════════════════════════════════════════════════════════════════════
  // 输出口径：**把三层不同的“缓存”拆开说**（2026-11-08）
  // ════════════════════════════════════════════════════════════════════════
  //
  // 旧输出的歧义（真实踩过两次）：
  //
  //   “构建完成 [dev] 单元 335（重编 1 / 命中缓存 334）”
  //   “  编译 8.2s · 链接已跳过（产物最新）· 总 9.1s · 并行 28 路”
  //
  // 两层问题：
  //
  // ① **“命中缓存 N”只描述编译段**。链接要不要重做是另一个判据，
  //    而人把“命中缓存 334”读成“整个构建都最新了”。
  //    实测现场：改了 `.cpp` → 编译成功 → **链接因 exe 被占用而失败**，
  //    输出里仍写着“命中缓存 334”，看上去像“什么都没发生”。
  // ② **“缓存”指什么没说清**。同一个词在这个工具里指三件事：
  //
  //    | 名字 | 是什么 | 判据 | 在哪看 |
  //    |---|---|---|---|
  //    | **对象复用** | 不重编 .o | 源内容哈希未变 | `units_cached` |
  //    | **链接跳过** | 不重跑链接器 | 产物比全部链接输入新 | `linked` / `link_skip_reason` |
  //    | 内容哈希缓存 | 一次构建内不重复读同一文件的哈希 | 进程内 map | 不可见（内部优化） |
  //
  // 所以现在：
  //   · 第一行只说**编译段**，并直接把概念写在标签里（“对象复用”，不是“命中缓存”）；
  //   · 第二行只说**链接段**：真的重链了（给耗时）/ 跳过了（给**理由**）。
  //
  // **编译段与链接段必须在同一行**（日得改回单行的原因）：
  // 智能体管道里常带过滤（`| Select-String "error:|构建完成"`），而链接段的
  // “链接 {}” 落在**下一行**——被过滤掉，于是看起来“编译完了但不知道链没链”，
  // 甚至误以为没构建。把链接结果并进第一行，**任何只需要一行的过滤都能拿到全貌**。
  const std::string link_part =
      stats->linked
          ? std::format(" · 链接 {}",
                        st::time::format_duration_ns(stats->link_ms * 1'000'000))
          : std::format(" · 链接已跳过 · {}",
                        stats->link_skip_reason.empty() ? std::string("产物已是最新")
                                                        : stats->link_skip_reason);
  st::log::out("构建完成 [{}] · 编译段：单元 {}（重编 {} / 对象复用 {}）{} · 编译 {} · 总 {}",
               options.profile, stats->units_total, stats->units_rebuilt, stats->units_cached,
               link_part, st::time::format_duration_ns(stats->compile_ms * 1'000'000),
               st::time::format_duration_ns(st::time::now_ns() - start));
  st::log::out(" · 并行 {} 路{}\n", stats->workers, stats->pch_used ? " · PCH" : "");
  // 并发决策必须可见："为什么是 14 路而不是 28"是运维/排查会问的第一个问题
  if (!stats->concurrency_reason.empty()) {
    st::log::out("  并发依据: {}（超大单元上限 {}）\n", stats->concurrency_reason,
                stats->workers_large);
  }
  if (!stats->artifact.empty()) st::log::out("产物: {}\n", stats->artifact);
  // 合成目标（`st build all`）里的失败成员：**逐个点名**并给退出码非 0。
  //
  // 为何不能只打一句“N 个失败”（2026-10-29）：失败原因各不相同（格斗是缺立绘资源、
  // 别的可能是编译错），而用户下一步要做的事就取决于“是谁、为啥”。
  // 为何仍要非 0 退出：少建了一个应用就是“没成功”——如果这里返回 0，
  // CI 与「我全编过了」的结论会一起失真（而这正是当初写 `all` 要防的事）。
  if (!stats->skipped_members.empty()) {
    st::log::out("\n以下 {} 个目标未能构建（已跳过，其余已完成）：\n",
                stats->skipped_members.size());
    for (const auto& [name, reason] : stats->skipped_members) {
      st::log::out("  ✗ {}: {}\n", name, reason);
    }
    std::fprintf(stderr, "错误: %zu 个目标构建失败（见上方清单）\n", stats->skipped_members.size());
    return 1;
  }
  // 测试二进制被顺带重建时必须说一声——这个动作的全部价值就在于消除
  // 「以为验了新代码，其实跑的是旧的」。静默重建等于把功劳埋了。
  if (stats->tests_rebuilt) {
    st::log::out("  测试: 目标已过期 → 已同步重建（只构建，未运行；跑测试用 `st test`）\n");
  }

  return 0;
}

/// `st watch`：常驻监视源文件，改动后自动增量构建。

/// 当前本地时间 `HH:MM:SS`（watch 的每行前缀：多轮输出要能区分先后）。
[[nodiscard]] auto clock_text() -> std::string {
  const auto now = std::chrono::system_clock::now();
  const auto secs = std::chrono::floor<std::chrono::seconds>(now);
  return std::format("{:%H:%M:%S}", secs);
}
/// ## 它解决的到底是什么（不要把预期说大）
///
/// 实测（2026-10-26，本机 28 核）：
/// · 零改动构建 0.25 s、改 1 个 .cpp 3.49 s、改 10 个 .cpp 6.80 s、
///   改 `error.hpp` 20.24 s、全量 31.39 s。
///
/// 也就是说“编译本身”是真实成本，watch **不会让它变快**。它省的是**等待**：
/// 你改完最后一笔时，watch 已经在编了；你切回来时产物往往已经好了。
/// 对于“改 → 看结果”这种高频循环，感知上就是“秒出”。
///
/// ## 为什么它比“重新跑一次 st build”更划算
///
/// 每次新建进程都要重付：加载清单、探测编译器、算 PCH 身份、遍历全部单元判增量。
/// 那些固定开销在 0.25 s 的零改动构建里能看到。常驻把这些“做一次”。
///
/// ## 参数
///
/// · `--once`：只盯一轮（供脚本/CI 用），不常驻
/// · `--interval=<ms>`：轮询间隔（默认 300）
/// · `--debounce=<ms>`：静默期（默认 250）——防“保存到一半就读到半个文件”
/// · `--initial-build`：起手先构建一次（默认不构建，假定你刚跑过）
auto command_watch(const Arguments& arguments) -> int {
  auto manifest = load_manifest(arguments);
  if (!manifest) {
    std::fprintf(stderr, "错误: %s\n", manifest.error().to_string().c_str());
    return 1;
  }

  const bool once = arguments.has("once");
  const auto interval_ms = static_cast<std::int64_t>(
      arguments.number_any({"interval"}, 300.0));
  const auto debounce_ms = static_cast<std::int64_t>(
      arguments.number_any({"debounce"}, 250.0));

  // 构建选项：与 `st build` 同口径（watch 只是“重复调用 build”的调度器）
  st::pkg::BuildOptions options;
  options.profile = arguments.get("profile", "dev");
  options.target = arguments.positional.empty() ? std::string{} : arguments.positional.front();
  options.toolchain = arguments.get("toolchain", "");
  options.no_tests = arguments.has("no-tests");
  options.verbose = arguments.has("verbose") || arguments.has("v");

  auto plan = st::pkg::watch_plan_from_manifest(*manifest);
  if (!plan) {
    std::fprintf(stderr, "无法建立监视列表: %s\n", plan.error().message.c_str());
    return 1;
  }
  if (plan->empty()) {
    std::fprintf(stderr, "监视列表为空（清单里没有可监视的源/头？）\n");
    return 1;
  }

  st::log::out("监视 {} 个文件（间隔 {}ms · 静默期 {}ms）\n", plan->size(), interval_ms,
            debounce_ms);
  st::log::out("  档位 {} · 目标 {}\n", options.profile,
            options.target.empty() ? std::string("(库)") : options.target);
  st::log::out("  Ctrl+C 退出。\n\n");

  const auto build_once = [&](std::string_view why) -> int {
    const std::int64_t start = st::time::now_ns();
    auto stats = st::pkg::build(*manifest, options);
    const std::string took = st::time::format_duration_ns(st::time::now_ns() - start);
    if (!stats) {
      st::log::err("[{}] 失败（{}）：{}\n", clock_text(), took, stats.error().message);
      return 1;
    }
    st::log::out("[{}] {} → 重编 {} / 命中 {} · {}{}\n", clock_text(), why, stats->units_rebuilt,
              stats->units_cached, took, stats->linked ? "" : " （未重链）");
    return 0;
  };

  if (arguments.has("initial-build")) {
    (void)build_once("初始构建");
  }
  // `--once` 的语义：**构建一次就退**（而不是“等一次变更再退”）。
  //
  // 为何改（实测踩到）：原实现是“等检测到变更才 break”，结果在脚本/CI 里
  // 没有变更时它会**永远跑**——用户看到的是一行“监视 650 个文件”然后挂住。
  // 而 `--once` 的用途恰恰是“我现在就要一次构建结果”，不该依赖有变更。
  if (once) {
    const int code = build_once("一次性构建");
    st::log::out("\n--once：构建完成（退出码 {}）\n", code);
    return code;
  }

  std::vector<st::pkg::WatchedFile> snapshot = std::move(*plan);
  for (;;) {
    std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));

    auto fresh = st::pkg::watch_plan_from_manifest(*manifest);
    if (!fresh) continue;   // 扫描失败（例如保存中途）→ 等下一轮，不报错
    auto changed = st::pkg::diff_watched(snapshot, *fresh);
    if (changed.empty()) continue;

    // 防抖：等到“静默”（最后一次变更后 debounce_ms 内无新变化）再构建。
    // 不静默的话，多段写入的文件会被读到半个。
    std::this_thread::sleep_for(std::chrono::milliseconds(debounce_ms));
    auto settled = st::pkg::watch_plan_from_manifest(*manifest);
    if (!settled) continue;
    auto again = st::pkg::diff_watched(*fresh, *settled);
    snapshot = std::move(*settled);
    if (!again.empty()) {
      // 静默期内又变了 → 合并本次变更，直接构建（下一次循环会看到最终态）
      for (const auto& path : again) {
        if (std::ranges::find(changed, path) == changed.end()) changed.push_back(path);
      }
    }

    // 变更报告：只报文件名（完整路径太长，而相对路径已经足够定位）
    const std::size_t shown = std::min<std::size_t>(changed.size(), 3);
    std::string names;
    for (std::size_t index = 0; index < shown; ++index) {
      const std::string rel = st::fs::normalize(
          st::fs::relative_to(changed[index], manifest->directory));
      names += (names.empty() ? "" : ", ") + rel;
    }
    if (changed.size() > shown) names += std::format(" 等 {} 个", changed.size());

    if (build_once(std::format("检测到 {} 处改动（{}）", changed.size(), names)) != 0) {
    }
  }

  return 0;
}

///
/// 为何不写成常量的 `.exe`：那会把"在 Linux 上干活"变成“永远找不到产物→永远重编”，
/// 即"不重编"这条优化在 Linux 上完全不生效（而 Linux 正是本框架的主战场之一）。
/// 带 `--toolchain` 时**不走**快路径（那条是交叉档，跑的可能是别的平台的产物），
/// 所以这里只需要宿主的口径。
[[nodiscard]] auto host_executable_suffix() -> std::string {
#if defined(_WIN32)
  return ".exe";
#else
  return {};
#endif
}

/// 「资源文件是运行期读的」目标：壳层源码没改就直接跑现有产物。
///
/// 返回 `nullopt` = 走正常构建路径（因为 `--force`/`--toolchain`/无清单/无目标/
/// 无产物/无出生快照/壳层源码内容改过）；返回带退出码的值 = 已经跑完。
///
/// 判据是**内容哈希**：`st::pkg::build` 在产物旁落一份 `<产物>.srcs`（壳层源 → 内容哈希），
/// 这里用**同一个函数**重算比对。时间戳在这里不可用：`git checkout` 会整批刷新它
/// （白构建一轮），等长改写又能绕过它。它**必须自己报告**“没重编”——那是让人
/// 以为构建过了的陷阱。
[[nodiscard]] auto run_without_build(const Arguments& arguments, const std::string& target,
                                     const std::vector<std::string>& app_args)
    -> std::optional<int> {
  if (arguments.has("force") || !arguments.get("toolchain", "").empty()) return std::nullopt;
  auto manifest = load_manifest(arguments);
  if (!manifest.has_value()) return std::nullopt;
  const st::pkg::TargetSpec* spec = manifest->find_target(target);
  if (spec == nullptr || spec->sources.empty()) return std::nullopt;
  const std::string profile = arguments.get("profile", "release");
  const std::string artifact = st::fs::join(
      manifest->directory,
      st::fs::join(std::format("build/{}/bin", profile), target + host_executable_suffix()));
  if (!st::fs::is_regular_file(artifact)) return std::nullopt;
  const auto recorded = st::fs::read_text(artifact + ".srcs");
  if (!recorded.has_value() || *recorded != st::pkg::target_source_stamp(*manifest, *spec)) {
    return std::nullopt;
  }

  st::log::out("未重编：资源文件（XML/JS）是运行期读的——产物较壳层源码新，直接用。\n");
  st::log::out("  （改了 C++ 才需要构建；要强制重建加 build 或 --force）\n");
  st::log::out("运行: {}\n", artifact);
  std::fflush(stdout);
  st::process::Options run_options;
  run_options.capture_output = false;
  auto result = st::process::run(artifact, app_args, run_options);
  if (!result) {
    std::fprintf(stderr, "错误: %s\n", result.error().to_string().c_str());
    return 1;
  }
  return result->exit_code;
}

auto command_run(const Arguments& arguments) -> int {
  if (arguments.positional.empty()) {
    std::fprintf(stderr, "错误: run 需要目标名（如 st run gallery --st-headless）\n");
    return 1;
  }
  const std::string target = arguments.positional.front();
  std::vector<std::string> app_args;
  for (std::size_t index = 1; index < arguments.positional.size(); ++index) {
    app_args.push_back(arguments.positional[index]);
  }

  // ## 「XML + JS 应用」（xmlapp / xiangqi 这类）的**不重编**通路
  //
  // 这类应用的界面与逻辑都在**运行期读**的文件里（`ui/*.xml` / `ui/*.js`），
  // 改它们**不需要构建**：产物的源码边界只是 `apps/xmlapp/*.cpp` 那几百行壳层。
  // 但旧行为是无条件先 `build`（编辑一个 `gap` → 等 6~8 秒链接，而且产物被在跑的
  // 实例占用时直接报「结束实例再重编」）——把"调一个间距"变成一次编译。
  if (const auto reused = run_without_build(arguments, target, app_args);
      reused.has_value()) {
    return *reused;
  }

  auto manifest = load_manifest(arguments);
  if (!manifest) {
    std::fprintf(stderr, "错误: %s\n", manifest.error().to_string().c_str());
    return 1;
  }
  st::pkg::BuildOptions options;
  options.profile = arguments.get("profile", "release");
  options.target = target;
  // 交叉编译：`--toolchain=<名>`（与 build/test 同一口径）——不带此参数才走本机档
  options.toolchain = arguments.get("toolchain", "");
  auto stats = st::pkg::build(*manifest, options);
  if (!stats) {
    std::fprintf(stderr, "%s\n", stats.error().message.c_str());
    return 1;
  }
  st::log::out("运行: {}\n", stats->artifact);
  std::fflush(stdout);
  // ## wasm 产物：走 WASI 宿主运行（而不是直接 exec）
  //
  // `.wasm` 不是宿主的可执行格式（`runs_on_host` 为 false 会直接拒跑），但 WASI 模块
  // 可由 Node 的 preview1 实现起起来（实测 Node 20.17 可用：`--experimental-wasi-unstable-preview1`）。
  // 这里把着点放在**后缀判据**上（而不是另开一个命令）：`st run --toolchain=wasm <目标>`
  // 就要能跑——否则 wasm 的“编完还能跑”链路中间缺一环，使用者得自己去找 runner。
  if (stats->artifact.size() > 5 &&
      stats->artifact.compare(stats->artifact.size() - 5, 5, ".wasm") == 0) {
    const auto node = st::process::which("node");
    if (!node) {
      std::fprintf(stderr, "错误: 未找到 node（跑 WASI 模块需要 Node 20+ 的 WASI preview1）\n");
      return 1;
    }
    const std::string runner = st::fs::join(manifest->directory, "tools/wasm_run.mjs");
    if (!st::fs::is_regular_file(runner)) {
      std::fprintf(stderr, "错误: 找不到 wasm 运行器: %s\n", runner.c_str());
      return 1;
    }
    std::vector<std::string> node_args{"--experimental-wasi-unstable-preview1", runner,
                                        stats->artifact};
    node_args.insert(node_args.end(), app_args.begin(), app_args.end());
    st::process::Options wasi_options;
    wasi_options.capture_output = false;
    auto wasi_result = st::process::run(*node, node_args, wasi_options);
    if (!wasi_result) {
      std::fprintf(stderr, "错误: %s\n", wasi_result.error().to_string().c_str());
      return 1;
    }
    return wasi_result->exit_code;
  }
  // 交叉产物仅在与宿主平台不同时拒绝执行（目标==宿主则照常跑，见 BuildStats.runs_on_host）
  if (!stats->runs_on_host) {
    std::fprintf(stderr, "错误: 交叉编译产物无法在宿主执行: %s（请在目标平台运行）\n",
                 stats->artifact.c_str());
    return 1;
  }
  st::process::Options run_options;
  run_options.capture_output = false;
  auto result = st::process::run(stats->artifact, app_args, run_options);
  if (!result) {
    std::fprintf(stderr, "错误: %s\n", result.error().to_string().c_str());
    return 1;
  }
  return result->exit_code;
}

auto command_test(const Arguments& arguments) -> int {
  auto manifest = load_manifest(arguments);
  if (!manifest) {
    std::fprintf(stderr, "错误: %s\n", manifest.error().to_string().c_str());
    return 1;
  }
  st::pkg::BuildOptions options;
  // 默认 **dev 档**（与 `st build` 日常档同档）：库对象与日常构建**全复用**，
  // `st test` 只需编测试源文件本身——此前默认 debug（-O0）与 dev（-O1）指纹不同，
  // 两套对象各编各的，改一行代码跑测试要等全量重编（实测 250 单元 59s）。
  // UB/内存检测的主力是 `--san`（ASan+UBSan 插桩）显式档；需要 -O0 调试时
  // `--profile debug` 仍在。
  options.profile = arguments.has("san") ? "san" : arguments.get("profile", "dev");
  options.verbose = arguments.has("verbose");
  // 测试二进制同样默认分离调试信息（它链入几百个单元，`.debug_*` 比 gallery 还大）
  options.strip_debug = !arguments.has("no-strip");
  // 测试构建同样要能控并发：`san` 档插桩后编译期内存更高，受限容器里需要降并发
  // （实测 8 GiB cgroup 下全量 san 的 28 路并行会被 OOM killer 杀掉 cc1plus，
  //   表现为莫名其妙的链接错误——`.o` 只写了一半）。
  const auto jobs = arguments.number_any({"j", "jobs"}, 0.0);
  options.jobs = jobs > 0.0 ? static_cast<std::size_t>(jobs) : 0;
  // 测试构建同样跑完整的编译流程：并发默认按内存预算推导（否则大单元照样撞内存墙）
  const auto test_jobs_large = arguments.number("jobs-large", 0.0);
  options.jobs_large = test_jobs_large > 0.0 ? static_cast<std::size_t>(test_jobs_large) : 0;
  const auto test_max_memory = arguments.number("max-memory", 0.0);
  options.max_memory_mb = test_max_memory > 0.0 ? static_cast<std::uint64_t>(test_max_memory) : 0;
  options.toolchain = arguments.get("toolchain", "");
  // 测试并行度：**按机器实际资源推导**（与编译并发同一套探测：硬件核数 / CPU 配额 /
  // 内存上限），见 `plan_test_shards`。为何不能用"核数/2"：测试进程实测只占
  // 112 MB 工作集（内存很宽松）却占满一个核，所以它的上界是**核数**而非内存——
  // 与编译并发（内存敏感）不是同一个约束，不能共用一条公式。
  // **`--test-jobs 1` 回到与分片前逐位等价的单进程。
  //
  // `kTestShardsCap` 是策略上限而非资源上界：实测 18 片时并行度 11.0、19 片降到 9
  // （CPU 密集型用例超订后互相抢核），即超过某点墙钟不再改善；上限只挡这一头，
  // 真实的机器资源（少核/小配额容器）仍会先把片数压下来。
  constexpr std::size_t kTestShardsCap = 16;
  const st::pkg::ShardPlan shard_plan = st::pkg::plan_test_shards(0, st::hardware_concurrency(),
                                                                  0, 0, kTestShardsCap);
  // ## 带过滤词时不分片（2026-10-26 实测）
  //
  // 分片是为**全量套件**设计的：每片一个独立进程，各自加载 27MB 的 st_tests.exe
  // 并枚举全部用例，所以片数越多固定成本越高。
  //
  // 实测（`st test caiyun`，命中 27 条用例）：
  //   单分片 **5.5s**　｜　4 片 5.9s　｜　16 片 **7.6s**
  // 也就是说“并行”在少量用例上是净亏损——多出的 8 个进程启动（约 2.1s）
  // 远超它们并行省下的执行时间（27 条用例一共才 0.44s）。
  //
  // 判据：有过滤词 = 只跑一小批 ⇒ 单进程直跑。
  // 全量（无过滤词）仍然分片——那时单进程要跑几分钟。
  const std::string filter = arguments.positional.empty() ? std::string{} : arguments.positional.front();
  const std::size_t default_shards = filter.empty() ? shard_plan.shards : 1;
  const auto test_jobs = arguments.number_any({"test-jobs", "test_jobs"},
                                              static_cast<double>(default_shards));
  options.test_jobs = test_jobs > 0.0 ? static_cast<std::size_t>(test_jobs) : 1;
  // `--list`：只列用例不跑（交测试框架入口）；`--format junit`：经 ST_JUNIT_XML 写逐用例报告
  const bool list_only = arguments.has("list");
  // `--no-build`：直接用已构建的测试二进制（跳过增量判定与重建）。
  // 实测：改一条测试后带它 **0.4s**、不带 **10.5s**（见 `run_tests` 头注释）。
  const bool skip_build = arguments.has("no-build");
  std::string junit_path;
  if (arguments.get("format", "") == "junit") {
    junit_path = arguments.get("junit-out", "");
    if (junit_path.empty()) junit_path = st::fs::join(manifest->directory, "build/test-results.xml");
  }
  st::log::out("{}测试 [{}]{}{}{}", list_only ? "列出" : "运行", options.profile,
              filter.empty() ? "" : std::format(" 过滤: {}", filter),
              options.test_jobs > 1 ? std::format(" {} 片并行", options.test_jobs) : "",
              junit_path.empty() ? "" : std::format(" → {}", junit_path));
  st::log::out("{}\n", arguments.has("slow") ? "（含慢/环境敏感用例）" : "");
  auto code = st::pkg::run_tests(*manifest, options, filter, list_only, junit_path,
                                 /*include_slow=*/arguments.has("slow"),
                                 // 分片日志与主日志**同一目录**（`.st/logs`）：
                                 // 事后只需 `ls .st/logs` 一个地方，不必再猜临时目录。
                                 st::fs::join(manifest->directory, std::string(st::cli_log::kDirectory)),
                                 /*skip_build=*/skip_build);
  if (!code) {
    const st::Error& error = code.error();
    if (st::pkg::is_link_failure(error)) {
      // 链接/构建失败 ≠ 用例失败：固定退 125，脚本不用再从 stderr 猜（BACKLOG 3837）。
      // 125 同 POSIX「命令不可运行」位（timeout 命令的同款语义），不会与任何失败用例数碰撞。
      std::fprintf(stderr, "\n===== 链接/构建失败 =====\n%s\n（产物未产出或分片进程未跑完，"
                  "本轮没有任何用例结果——不是测试失败）\n", error.message.c_str());
      return 125;
    }
    std::fprintf(stderr, "%s\n", error.message.c_str());
    return 1;
  }
  if (*code > 0) {
    // 126 = 过滤未命中（见 `test_runner.cpp` 的 `matched_nothing`）。
    // 它不是“用例失败”，误报成“失败用例（126）”会把“名字拼错”指成一片红。
    if (*code == 126) {
      std::fprintf(stderr, "\n===== 过滤未命中 =====\n本轮没有任何用例被选中——"
                           "**不是测试失败，也不是通过**（名字拼错了？）\n");
      return 126;
    }
    std::fprintf(stderr, "\n===== 失败用例（%d）=====\n（以上为用例断言红；产物正常、分片正常）\n", *code);
  }
  return *code;
}

/// `st stats [--top N]`：源码结构度量（见 `st/pkg/stats.hpp` 的说明）。
///
/// 为什么把它做进工具链而不是留一次性脚本：结构评审反复要数同几件事
/// （最大函数、热点头、复杂度），一次性脚本既慢又不可复现——"最大函数 511 行"
/// 这种结论下次没人能一键复核。做进 `st` 之后，这把尺子随代码一起演进。
auto command_stats(const Arguments& arguments) -> int {
  auto root = project_root();
  if (!root) {
    std::fprintf(stderr, "错误: %s\n", root.error().to_string().c_str());
    return 1;
  }
  std::size_t top = 10;
  if (!arguments.get("top").empty()) {
    top = static_cast<std::size_t>(std::strtoul(arguments.get("top").c_str(), nullptr, 10));
    if (top == 0) top = 10;
  }
  auto stats = st::pkg::collect_stats(*root, top);
  if (!stats) {
    std::fprintf(stderr, "错误: %s\n", stats.error().to_string().c_str());
    return 1;
  }
  st::log::out("源码结构度量（{} 个文件）\n", stats->files);
  st::log::out("  总行数 {} · 非空行 {} · 函数 {}\n\n", stats->lines, stats->code_lines,
            stats->functions);

  st::log::out("最大文件\n");
  for (const auto& f : stats->biggest_files) st::log::out("  {:5d} 行  {}\n", f.lines, f.path);
  st::log::out("\n最大函数（含注释与签名）\n");
  for (const auto& f : stats->biggest_functions) {
    st::log::out("  {:5d} 行  {}:{}  {}\n", f.lines, f.file, f.line, f.name);
  }
  st::log::out("\n最复杂函数（近似圈复杂度）\n");
  for (const auto& f : stats->complex_functions) {
    st::log::out("  CC≈{:4d}  {:5d} 行  {}:{}  {}\n", f.complexity, f.lines, f.file, f.line, f.name);
  }
  st::log::out("\n函数长度分布\n");
  st::log::out("  >=200 行 {} · 150-199 {} · 100-149 {}\n", stats->functions_over_200,
            stats->functions_over_150, stats->functions_over_100);
  st::log::out("\n被包含最多的头（直接包含数）\n");
  for (const auto& h : stats->hot_headers) st::log::out("  {:4d}   {}\n", h.includers, h.header);
  st::log::out("\n爆炸半径（改它要重编多少 .cpp，含传递）\n");
  for (const auto& h : stats->blast_radius) st::log::out("  {:4d}   {}\n", h.includers, h.header);
  return 0;
}

auto command_check(const Arguments& arguments) -> int {
  auto manifest = load_manifest(arguments);
  if (!manifest) {
    std::fprintf(stderr, "错误: %s\n", manifest.error().to_string().c_str());
    return 1;
  }
  // 与 `st build` 共用同一份选项组装。**这是本函数曾经漏接 `use_pch` 的根修**：
  // 各写一份时，"漏一个字段"是静默的（选项有默认值，不报错只不生效）。
  st::pkg::BuildOptions options = apply_common_options(arguments);
  options.target = arguments.get("target", "");
  options.check_only = true;               // ← 关键：同一段决策，不产出
  // `--force` = 全量检查（忽略增量状态；CI 兜底用）
  options.force = arguments.has("force");
  // 并发：检查是**纯 CPU**（无对象写盘、无链接），不需按编译的内存预算保守推导，
  // 所以不用 `plan_concurrency` 的内存口径；但也不超订硬件核数（超了只会互相抢）。
  const auto jobs = arguments.number_any({"j", "jobs"}, 0.0);
  options.jobs = jobs > 0.0 ? static_cast<std::size_t>(jobs) : st::hardware_concurrency();

  st::log::out("检查 [{}]{}{}", options.profile,
            options.toolchain.empty() ? "" : std::format(" 工具链: {}", options.toolchain),
            options.target.empty() ? "" : std::format(" 目标: {}", options.target));
  st::log::out("{}\n", options.verbose ? "（详细）" : "");

  const auto started = st::time::now_ns();
  auto stats = st::pkg::build(*manifest, options);
  if (!stats) {
    st::log::out("\n检查未通过\n{}", stats.error().to_string());
    return 1;
  }
  const auto elapsed = (st::time::now_ns() - started) / 1'000'000;
  st::log::out("检查通过 [{}] 单元 {}（{:.2f}s）并行 {} 路 · {}\n", options.profile,
            stats->units_total, static_cast<double>(elapsed) / 1000.0, stats->workers,
            stats->concurrency_reason);
  return 0;
}

auto command_lint(const Arguments& arguments) -> int {
  if (arguments.has("rules")) {
    for (const auto& [rule, description] : st::pkg::known_rules()) {
      st::log::out("  {:<4} {}\n", rule, description);
    }
    return 0;
  }
  if (!arguments.get("explain").empty()) {
    st::log::out("{}\n", st::pkg::explain_rule(arguments.get("explain")));
    return 0;
  }
  auto root = project_root();
  if (!root) {
    std::fprintf(stderr, "错误: %s\n", root.error().to_string().c_str());
    return 1;
  }
  auto manifest = load_manifest(arguments);
  if (!manifest) {
    std::fprintf(stderr, "错误: %s\n", manifest.error().to_string().c_str());
    return 1;
  }
  // 清单里的 `lint.exempt`：成片边界（如业务层 worker 线程用异常传错）的工程级豁免。
  // 需在 `CONVENTIONS.md` §8 登记——「哪些边界可以不同」变成可复查的清单，
  // 而不是散落各处的行内注释。
  auto report = st::pkg::lint_project(*root, manifest->lint_exempt);
  if (!report) {
    std::fprintf(stderr, "错误: %s\n", report.error().to_string().c_str());
    return 1;
  }
  std::size_t failing = 0;
  for (const auto& violation : report->violations) {
    if (!violation.advisory) ++failing;
    st::log::out("{}{}:{} [{}] {}\n", violation.advisory ? "(提示) " : "", violation.file,
                violation.line, violation.rule, violation.text);
  }
  // 豁免计数**分开报**：行内（单点破例）与清单（工程级边界）是两种性质的东西，
  // 混在一起就看不出全局边界有多宽。
  //
  // ⚠ 行内数必须**减前先夹取**：`suppressed` 是两条通道的合计，是无符号数——
  // 一旦清单计数大于合计（计数器语义漂移、单文件入口不接清单等），
  // `suppressed - suppressed_by_manifest` 会下溢成天文数字。实测报出过
  // 「行内 18446744073709550046」，读起来像内存损坏，实际只是格式化时的下溢：
  // 这种数字被看见时，人的第一反应是去查堆破坏，而真相在 printf 里。
  const std::size_t by_manifest = report->suppressed_by_manifest;
  const std::size_t inline_suppressed =
      report->suppressed > by_manifest ? report->suppressed - by_manifest : 0U;
  st::log::out("\n扫描 {} 个文件，违反 {} 项（提示 {} 项，豁免 {} 处：行内 {} / 清单 {}）\n",
              report->files_scanned, failing, report->violations.size() - failing,
              report->suppressed, inline_suppressed, by_manifest);
  return failing == 0 ? 0 : 1;
}

auto command_doctor(const Arguments& arguments) -> int {
  (void)arguments;
  st::log::out("霜天环境自检\n");
  st::log::out("  版本            : {}\n", kStpmVersion);
  const auto compiler = st::pkg::detect_compiler();
  st::log::out("  C++ 编译器      : {}\n",
              compiler ? compiler->c_str() : std::format("未找到（{}）", compiler.error().message));
  if (compiler) {
    auto version = st::process::run(*compiler, {"--version"});
    if (version && version->exit_code == 0) {
      st::log::out("  编译器版本      : {}\n", st::trim(version->stdout_text).data());
    }
  }
  st::log::out("  逻辑核心        : {}\n", st::hardware_concurrency());
  // 容器/系统 CPU 配额：与核数不同的第二个并发上界（配额小于核数时以配额为准）
  if (const std::size_t quota = st::pkg::detect_cpu_quota(); quota > 0) {
    st::log::out("  CPU 配额        : {} 核（cgroup/ST_CPU_LIMIT）\n", quota);
  } else {
    st::log::out("  CPU 配额        : 不可知（容器 CFS 配额探测失败，按逻辑核心数；可用 ST_CPU_LIMIT 指定）\n");
  }
  // 内存预算与推导出的并发：编译是内存密集型的，这两个数字比核数更能决定能不能跑完
  {
    const auto limit = st::pkg::detect_memory_limit();
    if (limit.limit_mb > 0) {
      st::log::out("  内存上限        : {} MiB（{}）\n", limit.limit_mb, limit.source);
    } else {
      st::log::out("  内存上限        : 不可知（并发将退回按核数推导；可用 ST_MEMORY_MB 指定）\n");
    }
    for (const auto profile : {"dev", "san"}) {
      const auto plan = st::pkg::plan_concurrency(0, 0, 0, profile, st::hardware_concurrency());
      st::log::out("  默认并发 [{}]    : {} 路（超大单元 {}）· {}\n", profile, plan.jobs,
                  plan.jobs_large, plan.reason);
    }
    // 测试分片：与编译并发**同一套资源探测**，但约束不同（测试进程内存轻、吃满一个核），
    // 所以它有自己的推导（见 `plan_test_shards`）。两行并列显示才能看出"为何两类并行不一样"。
    const auto shard_plan = st::pkg::plan_test_shards(0, st::hardware_concurrency(), 0, 0,
                                                      16);
    st::log::out("  默认测试分片    : {} 片 · {}\n", shard_plan.shards, shard_plan.reason);
  }
  // 交叉编译工具链探测：清单里声明了什么、本机是否真的装了
  if (auto manifest = load_manifest(arguments); manifest) {
    if (manifest->toolchains.empty()) {
      st::log::out("  交叉工具链      : 未声明（st.pkg 的 toolchains 段可声明，如 mingw）\n");
    }
    for (const auto& toolchain : manifest->toolchains) {
      const auto found = st::process::which(toolchain.compiler);
      st::log::out("  交叉工具链 [{}]  : {} → {}\n", toolchain.name, toolchain.compiler,
                  found ? *found : std::string("未安装"));
      // 工具链声明的**目标三元组**必须与编译器自报的默认目标并列可见：
      // 两者不同不是错（`--target` 覆盖默认），但不显示会让人在错的方向上找原因——
      // 实测：`clang++` 自报 `Target: x86_64-pc-windows-msvc`，而本工程实际按
      // `x86_64-w64-windows-gnu` 编译，只看 `--version` 的输出会得出相反结论。
      if (!toolchain.target_triple.empty()) {
        st::log::out("                    --target={}（覆盖上面这行自报的默认目标）\n",
                  toolchain.target_triple);
      }
      if (found) {
        auto version = st::process::run(toolchain.compiler, {"--version"});
        if (version && version->exit_code == 0) {
          st::log::out("                    {}\n", st::trim(version->stdout_text).data());
        }
      }
    }
  }
  const auto display_env = []() -> bool {
    const auto display = st::fs::read_env("DISPLAY");
    const auto wayland = st::fs::read_env("WAYLAND_DISPLAY");
    return (display.has_value() && !display->empty()) || (wayland.has_value() && !wayland->empty());
  }();
  const std::string backend_hint = !display_env ? "headless"
      : (st::fs::exists("/usr/lib/x86_64-linux-gnu/libX11.so.6") ? "x11（窗口实现规划 v0.2）" : "headless");
  st::log::out("  显示服务        : {}\n", display_env ? "有" : "无（无头模式）");
  st::log::out("  图形后端        : {}\n", backend_hint);
  const auto fonts = [] {
    std::vector<std::string> found;
    for (const auto path : {"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
                            "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                            "C:/Windows/Fonts/msyh.ttc"}) {
      if (st::fs::is_regular_file(path)) found.emplace_back(path);
    }
    return found;
  }();
  st::log::out("  系统字体        : {} 个候选{}\n", fonts.size(),
              fonts.empty() ? "（文本将不渲染）" : "");
  for (const auto& font : fonts) st::log::out("      - {}\n", font);
  const std::string cache = st::fs::join(st::fs::home_dir(), ".shuangtian/cache");
  st::log::out("  依赖缓存        : {}{}\n", cache, st::fs::is_directory(cache) ? "" : "（尚未创建）");
  // ## 框架库状态（`build/<档位>/fwlib/`）
  //
  // 为何在 doctor 里看：它是“框架只编一次”的落点，而它一旦不新鲜/缺失，
  // 构建会**静默退回源码级编译**（正确但慢很多）。把它的位置、体积、新鲜度
  // 摆在一处，排查“为什么这个工程构建那么慢”时就不用猜了。
  if (auto manifest = load_manifest(arguments); manifest) {
    const std::string fw_root = manifest->framework.has_value()
                                    ? manifest->framework->directory
                                    : manifest->directory;
    if (st::fs::is_regular_file(st::fs::join(fw_root, "st.pkg"))) {
      st::log::out("  框架库          : {}\n", fw_root);
      for (const auto profile : {"dev", "release"}) {
        const std::string dir = st::fs::join(fw_root, std::format("build/{}/fwlib", profile));
        if (!st::fs::is_directory(dir)) {
          st::log::out("      [{}] 尚未构建\n", profile);
          continue;
        }
        std::uint64_t total = 0;
        std::size_t archives = 0;
        if (auto entries = st::fs::list_dir(dir); entries) {
          for (const auto& entry : *entries) {
            if (entry.is_dir) continue;
            if (entry.name.size() > 2 &&
                entry.name.substr(entry.name.size() - 2) == ".a") {
              total += entry.size;
              ++archives;
            }
          }
        }
        st::log::out("      [{}] {} 个归档 · {:.1f} MiB · {}\n", profile, archives,
                    static_cast<double>(total) / (1024.0 * 1024.0), dir);
      }
      if (st::fs::read_env("ST_NO_FRAMEWORK_LIB").value_or("") == "1") {
        st::log::out("      ⚠ ST_NO_FRAMEWORK_LIB=1：已禁用（将逐工程重编框架源）\n");
      }
    }
  }
  st::log::out("  控制通道        : 可用（TCP，默认只绑 127.0.0.1）\n");
  st::log::out("  无头开发        : 可用（headless 后端 = 软件光栅器，像素结果与窗口一致）\n");
  return 0;
}

auto command_tree(const Arguments& arguments) -> int {
  auto manifest = load_manifest(arguments);
  if (!manifest) {
    std::fprintf(stderr, "错误: %s\n", manifest.error().to_string().c_str());
    return 1;
  }
  auto sources = manifest->source_files();
  auto tests = manifest->test_files();
  st::log::out("{} {} ({})\n", manifest->name, manifest->version,
              manifest->kind);
  st::log::out("  清单        : {}\n", st::fs::join(manifest->directory, "st.pkg"));
  st::log::out("  模块        : {} 个\n", manifest->modules.size());
  st::log::out("  源文件      : {} 个\n", sources ? sources->size() : 0U);
  st::log::out("  测试文件    : {} 个\n", tests ? tests->size() : 0U);
  st::log::out("  目标        :\n");
  for (const auto& target : manifest->targets) {
    st::log::out("      {:<10} {:<14} {}\n", target.name, target.kind,
                target.sources.empty() ? "-" : target.sources.front());
  }
  st::log::out("  依赖        : 源码 {} 个 / 模块 {} 个 / 系统库 {} 个\n",
              manifest->dependencies.size(), manifest->dependency_modules.size(),
              manifest->dependency_system.size());
  for (const auto& dependency : manifest->dependencies) {
    st::log::out("      - {} {}\n", dependency.name, dependency.version_req);
  }
  return 0;
}

// —— 依赖命令三兄弟（deps / fetch / vendor）的公共前置 ——

/// 共享缓存根（与 `st clean --all`、doctor 同一处）：`{ST_HOME:-~/.shuangtian}/cache`。
[[nodiscard]] auto shared_cache_dir() -> std::string {
  std::string home;
  if (const auto env = st::fs::read_env("ST_HOME"); env.has_value() && !env->empty()) {
    home = *env;
  } else {
    home = st::fs::join(st::fs::home_dir(), ".shuangtian");
  }
  return st::fs::join(home, "cache");
}

/// 求解出的（或 `--locked` 从锁文件读入的）依赖图。
struct DependencyPlan {
  st::pkg::ResolvedGraph graph{};   ///< 拓扑序，依赖在前
  std::string lock_path{};          ///< st.lock 的落盘位置（清单旁）
};

/// registry 源：任一 Registry 依赖给出索引地址（多个时取第一个，并在解析处如实校验）；
/// 无 registry 依赖 → **空索引**（path/http 源依赖仍可解，求解器会给出合成版本）。
///
/// ⚠ 空索引必须是一个**合法的空 packages 数组**，不能是空对象：
/// `Registry::parse_json` 对对象形态要求有 `packages` 字段，缺失即报
/// “索引缺少 packages 数组”——于是**只用 http/path 源的工程连 `st fetch` 都跑不起来**。
/// 实测（2026-12-04）：一个只依赖 GitHub tarball 的包，`st fetch` 直接报这个错，
/// 而它根本没有 registry 依赖。
[[nodiscard]] auto load_registry(const st::pkg::Manifest& manifest)
    -> st::Result<st::pkg::Registry> {
  for (const auto& dependency : manifest.dependencies) {
    if (dependency.source.kind == st::pkg::SourceSpec::Kind::Registry &&
        !dependency.source.location.empty()) {
      return st::pkg::Registry::load(dependency.source.location);
    }
  }
  // 构造 `{"packages": []}`：形状合法且空，求解器会走"无索引条目但有显式来源"的路。
  st::Json empty = st::Json::object();
  empty["packages"] = st::Json::array();
  return st::pkg::Registry::parse_json(empty, "(empty)");
}

/// 求解（或 `--locked` 时读锁）。
/// 传递依赖的清单读**依赖自己的 st.pkg**（`DependencyProvider` 注入：求解器不做 I/O，
/// 生产侧在这里读依赖目录）。归档/http 源当前拿不到源码目录（解包待 st::codec），
/// 如实报错而不是假装"无传递依赖"——那会把缺依赖静默漏掉。
[[nodiscard]] auto plan_dependencies(const st::pkg::Manifest& manifest, bool locked,
                                    const st::pkg::FetchOptions& cached_fetch_options)
    -> st::Result<DependencyPlan> {
  const std::string lock_path = st::fs::join(manifest.directory, "st.lock");
  if (locked) {
    auto graph = st::pkg::lock_read(lock_path);
    if (!graph) return st::forward_error(graph.error());
    return DependencyPlan{std::move(*graph), lock_path};
  }
  auto registry = load_registry(manifest);
  if (!registry) return st::forward_error(registry.error());
  // ## 传递依赖的清单从哪来
  //
  // 求解器不做 I/O，`DependencyProvider` 负责“给我这个包的依赖清单”。
  //
  // · 目录源（path / 已解包的 GitTarball）→ 直接读它的 `st.pkg`；
  // · **归档源（http）→ 当场取一次**（下载 → 校验 → 解包 → 读清单）。
  //
  // 后者曾经直接报 `Unsupported`（“归档解包待 st::codec 接入”）。那在**解包已接通后
  // 就成了假限制**：一个只有 http 依赖、且那个包自己无依赖的工程，
  // 连 `st fetch` 都跑不起来（实测 2026-12-04）。
  //
  // 代价：求解阶段可能多下载一次。可接受——结果落内容寻址缓存，后续 fetch 直接命中。
  const st::pkg::FetchOptions& fetch_options = cached_fetch_options;
  const st::pkg::DependencyProvider provider = [&fetch_options](const st::pkg::ResolvedPackage& package)
      -> st::Result<std::vector<st::pkg::DependencySpec>> {
    std::string directory;
    if (package.source.is_directory_source() && !package.source.location.empty()) {
      directory = package.source.location;
    } else {
      // 归档源：取一次（缓存命中时只是读本地）。
      auto fetched = st::pkg::fetch_package(package, fetch_options);
      if (!fetched) return st::forward_error(fetched.error());
      directory = fetched->directory;
    }
    const std::string manifest_path = st::fs::join(directory, "st.pkg");
    // 无 `st.pkg` 的包（纯 C 库、非霜天包）就是**没有传递依赖**，不是错误。
    if (!st::fs::is_regular_file(manifest_path)) return std::vector<st::pkg::DependencySpec>{};
    auto nested = st::pkg::Manifest::load(manifest_path);
    if (!nested) return st::forward_error(nested.error());
    return nested->dependencies;
  };
  auto graph = st::pkg::resolve(manifest.dependencies, *registry, provider);
  if (!graph) return st::forward_error(graph.error());
  return DependencyPlan{std::move(*graph), lock_path};
}

auto command_deps(const Arguments& arguments) -> int {
  auto manifest = load_manifest(arguments);
  if (!manifest) {
    std::fprintf(stderr, "错误: %s\n", manifest.error().to_string().c_str());
    return 1;
  }
  if (manifest->dependencies.empty()) {
    // 引导语不再提不存在的 `st add`：登记依赖就是编辑 st.pkg 的 dependencies 段。
    st::log::out("无第三方源码依赖（框架本体零依赖；需要时在 st.pkg 的 dependencies.source 段登记）\n");
    return 0;
  }
  auto plan = plan_dependencies(*manifest, arguments.has("locked"),
                                st::pkg::FetchOptions{.cache_dir = shared_cache_dir(),
                                                      .work_dir = manifest->directory,
                                                      .offline = arguments.has("offline")});
  if (!plan) {
    std::fprintf(stderr, "错误: %s\n", plan.error().to_string().c_str());
    return 1;
  }
  st::log::out("依赖解析（回溯求解 · 语义版本）{}\n",
            arguments.has("locked") ? " · --locked（只读 st.lock）" : "");
  for (const auto& package : plan->graph.packages) {
    // 标记直接依赖（*）：求解后的图是全量的，混在一起看不出哪些是清单自己声明的。
    const bool direct = std::any_of(manifest->dependencies.begin(), manifest->dependencies.end(),
                                    [&](const st::pkg::DependencySpec& root) {
                                      return root.name == package.name;
                                    });
    st::log::out("  {} {:<20} {:<12} {:<12} {}\n", direct ? "*" : " ", package.name,
              package.version.to_string(),
              st::pkg::source_kind_name(package.source.kind), package.source.location);
  }
  st::log::out("\n共 {} 个直接依赖；解析后共 {} 个包（拓扑序，依赖在前；* = 直接依赖）\n",
            manifest->dependencies.size(), plan->graph.packages.size());
  return 0;
}

auto command_fetch(const Arguments& arguments) -> int {
  auto manifest = load_manifest(arguments);
  if (!manifest) {
    std::fprintf(stderr, "错误: %s\n", manifest.error().to_string().c_str());
    return 1;
  }
  if (manifest->dependencies.empty()) {
    st::log::out("无第三方源码依赖，无需获取\n");
    return 0;
  }
  auto plan = plan_dependencies(*manifest, arguments.has("locked"),
                                st::pkg::FetchOptions{.cache_dir = shared_cache_dir(),
                                                      .work_dir = manifest->directory,
                                                      .offline = arguments.has("offline")});
  if (!plan) {
    std::fprintf(stderr, "错误: %s\n", plan.error().to_string().c_str());
    return 1;
  }
  st::pkg::FetchOptions options;
  options.work_dir = manifest->directory;
  options.cache_dir = shared_cache_dir();
  options.offline = arguments.has("offline");
  auto fetched = st::pkg::fetch_all(plan->graph, options);
  if (!fetched) {
    std::fprintf(stderr, "错误: %s\n", fetched.error().to_string().c_str());
    return 1;
  }
  for (const auto& item : *fetched) {
    st::log::out("  {:<20} → {}（sha256 {}）\n", item.package.name, item.directory,
              item.sha256.empty() ? "-" : item.sha256);
  }
  // `--locked` 时不重写锁（只读语义）；否则锁是求解结果的落盘。
  if (!arguments.has("locked")) {
    if (auto status = st::pkg::lock_write(plan->lock_path, plan->graph); !status) {
      std::fprintf(stderr, "错误: %s\n", status.error().to_string().c_str());
      return 1;
    }
    st::log::out("已写 {}\n", plan->lock_path);
  }
  st::log::out("获取完成，共 {} 个包\n", fetched->size());
  return 0;
}

auto command_vendor(const Arguments& arguments) -> int {
  auto manifest = load_manifest(arguments);
  if (!manifest) {
    std::fprintf(stderr, "错误: %s\n", manifest.error().to_string().c_str());
    return 1;
  }
  if (manifest->dependencies.empty()) {
    st::log::out("无第三方源码依赖，无需固化\n");
    return 0;
  }
  // vendor 走真求解（不吃 --locked：固化的是"现在解出来的"这棵树，锁是它的产物之一）。
  auto plan = plan_dependencies(*manifest, /*locked=*/false,
                                st::pkg::FetchOptions{.cache_dir = shared_cache_dir(),
                                                      .work_dir = manifest->directory,
                                                      .offline = arguments.has("offline")});
  if (!plan) {
    std::fprintf(stderr, "错误: %s\n", plan.error().to_string().c_str());
    return 1;
  }
  st::pkg::FetchOptions options;
  options.work_dir = manifest->directory;
  options.cache_dir = shared_cache_dir();
  options.offline = arguments.has("offline");
  auto fetched = st::pkg::fetch_all(plan->graph, options);
  if (!fetched) {
    std::fprintf(stderr, "错误: %s\n", fetched.error().to_string().c_str());
    return 1;
  }
  const std::string vendor_root = st::fs::join(manifest->directory, "vendor");
  if (auto status = st::pkg::vendor_packages(*fetched, vendor_root); !status) {
    std::fprintf(stderr, "错误: %s\n", status.error().to_string().c_str());
    return 1;
  }
  if (auto status = st::pkg::lock_write(plan->lock_path, plan->graph); !status) {
    std::fprintf(stderr, "错误: %s\n", status.error().to_string().c_str());
    return 1;
  }
  st::log::out("已固化 {} 个包到 {}（vendor.lock 随源码树；离线可构建）\n", fetched->size(),
            vendor_root);
  st::log::out("已写 {}\n", plan->lock_path);
  return 0;
}

auto command_init(const Arguments& arguments) -> int {
  if (arguments.positional.empty()) {
    std::fprintf(stderr, "错误: init 需要工程名\n");
    return 1;
  }
  const std::string location = arguments.positional.front();
  // 绝对路径直接用：`fs::join` 会剥离 leaf 的前导 `/`（那是"拼接子路径"的语义），
  // 拿它拼绝对路径会静默变成相对路径（实测 `st init /tmp/x` 落到了 `./tmp/x`）。
  const std::string root = st::fs::is_absolute(location) ? location : st::fs::join(".", location);
  // 工程名：`--name` 优先；否则取目录基名。
  // **不能拿 `location` 当名字**：那样写进 st.pkg 的 name/target 会是完整路径
  // （实测 `st init /tmp/x` 生成了 `"name": "/tmp/x"`），既不合法也不好看。
  std::string name = arguments.get("name", "");
  if (name.empty()) {
    // 取**目录基名**作工程名（`st init /tmp/x` → `x`）。
    // 注意：`root` 可能是绝对路径、可能带反斜杠（Windows），两者都要处理——
    // 否则生成的清单 `name` / 目标名 / C++ 命名空间会是整条路径，
    // 而后者会直接把源码编译炸掉（`st init D:\x` → `D:\x::greeting(...)`）。
    const std::size_t slash = root.find_last_of("/\\");
    name = slash == std::string::npos ? root : root.substr(slash + 1);
    if (name.empty()) name = "app";
  }
  // C++ 命名空间 / 目标名只能是标识符：把非 `[A-Za-z0-9_]` 的字符换成 `_`。
  // 为何不报错让用户改名：`st init` 的输入是一个**路径**，路径里带 `-`/空格/中文
  // 都很正常（`my-app` 是最常见的项目名形态），拒绝反而更难用。
  {
    std::string normalized_name;
    normalized_name.reserve(name.size());
    for (const char c : name) {
      const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '_';
      normalized_name.push_back(ok ? c : '_');
    }
    if (!normalized_name.empty() && normalized_name.front() >= '0' && normalized_name.front() <= '9') {
      normalized_name.insert(normalized_name.begin(), '_');
    }
    if (!normalized_name.empty()) name = normalized_name;
  }
  if (st::fs::exists(root)) {
    std::fprintf(stderr, "错误: 目录已存在: %s\n", root.c_str());
    return 1;
  }
  if (auto status = st::fs::create_directories(st::fs::join(root, "src")); !status) {
    std::fprintf(stderr, "错误: %s\n", status.error().to_string().c_str());
    return 1;
  }
  // 清单结构必须与解析器一致——旧模板有三个独立缺陷，导致 `st init` 生成的工程**一律构建不了**
  // （这条路径原先没有任何测试覆盖）：
  //   ① `targets` 写成**数组**，而解析器要对象（`parse: targets 必须是 JSON 对象`）；
  //   ② 工程名用了完整路径（`st init /tmp/x` → `"name": "/tmp/x"`）而非 `--name`；
  //   ③ 顶层 `sources` 与 target 的源重复匹配 `src/main.cpp` → **符号重复定义**。
  // 框架头路径也一并写入：`st` 自己知道框架在哪（可执行文件在 `<framework>/build/bin/st`），
  // 写进去让新工程开箱即可构建（否则用户得手工配 include 路径）。
  const std::string framework_root = []() -> std::string {    auto executable = st::process::executable_path();
    if (!executable) return {};
    // `<framework>/build/bin/st` → 上溯三级
    std::string path = st::fs::normalize(*executable);
    for (int level = 0; level < 3; ++level) {
      const std::size_t slash = path.find_last_of('/');
      if (slash == std::string::npos) return {};
      path = path.substr(0, slash);
    }
    return path;
  }();
  // 框架引用：写进清单的 `framework` 段，由 stpm 在构建时并入框架的源/头/标志/嵌入。
  // **不再手工塞 include 路径**——那只解决"找得到头"，链接照样缺符号（实测踩过）。
  const std::string explicit_framework = arguments.get("framework", "");
  std::string framework_path = explicit_framework;
  if (framework_path.empty()) framework_path = framework_root;
  if (framework_path.empty()) {
    std::fprintf(stderr,
                 "错误: 无法确定框架位置（用 --framework=<霜天框架根> 显式指定，"
                 "或从框架的 build/bin/st 运行本命令）\n");
    return 1;
  }
  framework_path = st::fs::normalize(framework_path);
  if (!st::fs::is_regular_file(st::fs::join(framework_path, "st.pkg"))) {
    std::fprintf(stderr, "错误: %s 下没有 st.pkg（--framework 应指向霜天框架根目录）\n",
                 framework_path.c_str());
    return 1;
  }
  // ## JSON 里的路径必须先转义（2026-12-01 实测的真缺陷）
  //
  // Windows 路径形如 `D:\code\x`，直接塞进 JSON 后 `\c` 是**非法转义**，
  // `Manifest::load` 整个失败——而报错只说“清单解析失败”，看不到根因。
  // 更糟的是它在 Linux 上永远复现不了（路径没有反斜杠），所以只在 Windows 暴露。
  //
  // 同一段转义在 `tests/pkg_integration_test.cpp` 里早已有一份——
  // 那正好说明“生成清单”这个动作有两处实现，而当时只修了测试那一份。
  const auto json_escape = [](std::string_view text) {
    std::string escaped;
    escaped.reserve(text.size() + 8);
    for (const char c : text) {
      if (c == '\\' || c == '"') escaped.push_back('\\');
      escaped.push_back(c);
    }
    return escaped;
  };
  const std::string escaped_framework = json_escape(framework_path);
  // 工程名同样可能带特殊字符（`st init "my app"`）——一致处理。
  const std::string escaped_name = json_escape(name);
  const std::string manifest = std::format(
      "{{\n  \"name\": \"{}\",\n  \"version\": \"0.1.0\",\n  \"kind\": \"executable\",\n"
      "  \"framework\": {{ \"path\": \"{}\" }},\n"
      // 顶层 sources 留空：本项目只有一个入口，放在 target 里（两边都匹配会重复定义符号）。
      // 而 `st test` 会在顶层为空时**自动回退到目标级 sources**（见
      // `collect_test_library_sources`）——所以测试照样测得到 `src/` 里的实现。
      "  \"sources\": [],\n"
      "  \"//tests\": \"`st test` 展开的用例 glob（独立工程也走同一套 runner 与退出码）\",\n"
      "  \"tests\": [\"tests/*_test.cpp\"],\n"
      // `include_dirs` 要包含 `src`：测试与实现不在同一个目录，用例里的
      // `#include \"你的头.hpp\"` 得找得到。
      "  \"include_dirs\": [\"src\"],\n"
      "  \"targets\": {{ \"{}\": {{ \"kind\": \"executable\", \"sources\": [\"src/*.cpp\"] }} }},\n"
      "  \"dependencies\": {{ \"modules\": [], \"source\": [], \"system\": [] }}\n}}\n",
      escaped_name, escaped_framework, escaped_name);
  if (auto status = st::fs::write_text(st::fs::join(root, "st.pkg"), manifest); !status) {
    std::fprintf(stderr, "错误: %s\n", status.error().to_string().c_str());
    return 1;
  }
  const std::string main_template = R"CPP(#include <cstdio>
#include <cstdlib>

#include "st/app/app.hpp"
#include "st/app/cli.hpp"
#include "st/core/entry.hpp"
#include "st/ui/components/basic/text.hpp"
#include "st/ui/components/basic/heading.hpp"

#include "greeting.hpp"

auto run_app(int argc, char** argv) -> int {
  // 通用命令行（`--st-headless` / `--st-control-port` / `--st-control-file` / `--st-theme` / …）：
  // **必须解析**——控制通道的端口与控制文件就是从这里来的，不解析的话
  // 外部工具（包括歌白）就找不到这个应用，也就谈不上"可被驱动"。
  st::app::CommonOptions common;
  if (auto parsed = st::app::parse_common_options(argc, argv, common); !parsed) {
    std::fprintf(stderr, "%s\n", parsed.error().to_string().c_str());
    return 1;
  }
  if (common.show_help) {
    std::fputs(st::app::common_options_usage("@NAME@").c_str(), stdout);
    return 0;
  }
  if (common.app.title.empty()) common.app.title = "@NAME@";
  common.app.max_frames = common.max_frames;
  // 后端交给框架自动判断：有显示服务就开窗口，没有就落 headless
  // （**不要**在这里强制 headless——那会让 Windows/Linux 桌面上的应用永远不出窗口；
  //   自动化流程自己传 `--st-headless` 即可）

  st::app::Application app("@NAME@", "0.1.0", common.app);
  auto page = std::make_unique<st::ui::Panel>(st::ui::FlexDirection::Column);
  page->style().padding = st::math::Insets::all(24.0f);
  // 标题走被测的那个函数：模板里的业务逻辑与测试滻的是同一份实现
  // （否则一条全绿的用例可能压根没测到应用真正用到的东西）。
  page->add_child(std::make_unique<st::ui::Heading>(@NAME@::greeting("霜天"), 1));
  page->add_child(std::make_unique<st::ui::Text>("控制通道：tree / find / capture / input.*"));
  page->add_child(std::make_unique<st::ui::Text>("单元测试：st test（例：st test greeting）"));
  // `Application::run` 返回 `Result<int>`（框架不设异常；错误经 Result 返回），
  // **没有 `value_or`**——旧模板写成 `.value_or(1)` 导致生成的项目一律编译不过。
  auto outcome = app.run(std::move(page));
  if (!outcome) {
    std::fprintf(stderr, "运行失败: %s\n", outcome.error().to_string().c_str());
    return 1;
  }
  return *outcome;
}

// 跨平台入口（同框架示例）：正规化 argv 编码并设好控制台代码页
ST_MAIN(run_app)

)CPP";
  const std::string main_source = st::replace_all(main_template, "@NAME@", name);
  if (auto status = st::fs::write_text(st::fs::join(root, "src/main.cpp"), main_source); !status) {
    std::fprintf(stderr, "错误: %s\n", status.error().to_string().c_str());
    return 1;
  }
  if (auto status = st::fs::create_directories(st::fs::join(root, "tests")); !status) {
    std::fprintf(stderr, "错误: %s\n", status.error().to_string().c_str());
    return 1;
  }
  // 一个**能跑起来的示例用例**（而不仅是一个空目录）：
  // 没有这条时，“工程到底能不能 `st test`”要等到用户自己写下第一条用例后才暴露，
  // 而那时的失败看起来像是“我写错了”。这一条把清单/头路径/链接链三件一起验住。
  const std::string test_template = R"CPP(/// `st test` 的最小示例：独立工程与框架自己走同一条命令与同一套退出码。
///
/// ```sh
/// %ST% test            # 全量
/// %ST% test greeting   # 按用例名过滤
/// %ST% test --list     # 只列用例名
/// ```
///
/// 断言宏（`st/test/test.hpp`）：`ST_CHECK*`（失败仍继续）、`ST_REQUIRE*`（失败即跳出本条）、
/// `ST_SKIP("原因")`（计为跳过，不算通过）、`ST_TEST_WITH_TIMEOUT_SLOW`（慢用例，默认不跑）。
#include <string>

#include "st/test/test.hpp"

#include "greeting.hpp"

ST_TEST(greeting_contains_name) {
  ST_CHECK_EQ(@NAME@::greeting("霜天"), std::string("Hello, 霜天!"));
}

ST_TEST(greeting_handles_empty_name) {
  // 边界：空名不该拼出 `Hello, !`
  ST_CHECK_EQ(@NAME@::greeting(""), std::string("Hello!"));
}
)CPP";
  const std::string test_source = st::replace_all(
      st::replace_all(test_template, "@NAME@", name),
      "%ST%", st::fs::join(framework_path, "build/bin/st"));
  if (auto status = st::fs::write_text(st::fs::join(root, "tests/greeting_test.cpp"), test_source);
      !status) {
    std::fprintf(stderr, "错误: %s\n", status.error().to_string().c_str());
    return 1;
  }
  // 被测的那一小块业务逻辑单独放一个头：只有“能脱离 UI/窗口跑的东西”才测得起来。
  // 这不是为了测试而拆——把纯函数从 `main.cpp` 里拿出来本来就更易读、改起来更安全。
  const std::string greeting_header = R"CPP(#pragma once

#include <string>
#include <string_view>

namespace @NAME@ {

/// 示例业务逻辑（`tests/greeting_test.cpp` 测的就是它）。
///
/// 它在 `main.cpp` 之外单独成文件，是为了让 `#include "@NAME@/greeting.hpp"` 能在
/// 应用与测试两侧共用同一份实现——测试直接链 `src/*.cpp`，不重复实现。
[[nodiscard]] auto greeting(std::string_view name) -> std::string;

}  // namespace @NAME@
)CPP";
  const std::string greeting_source = R"CPP(#include "greeting.hpp"

namespace @NAME@ {

auto greeting(std::string_view name) -> std::string {
  if (name.empty()) return "Hello!";
  return std::string("Hello, ") + std::string(name) + "!";
}

}  // namespace @NAME@
)CPP";
  if (auto status = st::fs::write_text(st::fs::join(root, "src/greeting.hpp"),
                                       st::replace_all(greeting_header, "@NAME@", name));
      !status) {
    std::fprintf(stderr, "错误: %s\n", status.error().to_string().c_str());
    return 1;
  }
  if (auto status = st::fs::write_text(st::fs::join(root, "src/greeting.cpp"),
                                       st::replace_all(greeting_source, "@NAME@", name));
      !status) {
    std::fprintf(stderr, "错误: %s\n", status.error().to_string().c_str());
    return 1;
  }
  // `build.sh`：让人不必记住 st 的位置与参数（Agent 用绝对路径直接调 st 即可）
  const std::string build_script = std::format(
      "#!/bin/sh\n"
      "# 由 `st init` 生成：把霜天框架的工具链与参数固定下来，便于直接构建/运行。\n"
      "# 交叉编译：./build.sh --toolchain=mingw\n"
      "set -e\n"
      "ST=\"${{ST:-{}/build/bin/st}}\"\n"
      "\"$ST\" build {} \"$@\"\n",
      framework_path, name);
  if (auto status = st::fs::write_text(st::fs::join(root, "build.sh"), build_script); !status) {
    std::fprintf(stderr, "错误: %s\n", status.error().to_string().c_str());
    return 1;
  }
  // `.gitignore`：构建产物不入库
  if (auto status = st::fs::write_text(st::fs::join(root, ".gitignore"), "build/\n"); !status) {
    std::fprintf(stderr, "错误: %s\n", status.error().to_string().c_str());
    return 1;
  }

  st::log::out("工程已创建: {}\n  {}\n  {}\n  {}\n  {}\n  {}\n", root,
              st::fs::join(root, "st.pkg"), st::fs::join(root, "src/main.cpp"),
              st::fs::join(root, "src/greeting.cpp"), st::fs::join(root, "tests/greeting_test.cpp"),
              st::fs::join(root, "build.sh"));
  st::log::out("引用框架: {}\n", framework_path);
  st::log::out("下一步: cd {} && ./build.sh\n", root);
  st::log::out("跑单元测试: cd {} && {} test\n", root, st::fs::join(framework_path, "build/bin/st"));
  return 0;
}

auto command_perf(const Arguments& arguments) -> int {
  // 只做**参数搬运**：真正的实现在 `perf_command.cpp`（它依赖 `st/perf`）。
  stpkg_cli::PerfRequest request{};
  request.target = arguments.positional.empty() ? std::string{} : arguments.positional.front();
  request.profile = arguments.get("profile", "release");
  request.frames = static_cast<std::uint32_t>(arguments.number("frames", 200.0));
  request.bench = static_cast<std::uint32_t>(arguments.number("bench", 0.0));
  request.bench_given = arguments.has("bench") || !arguments.get("bench").empty();
  request.out = arguments.get("out");
  request.baseline = arguments.get("baseline");
  request.compare = arguments.get("compare");
  request.threshold = arguments.number("threshold", 0.05);
  request.as_json = arguments.has("json");
  return stpkg_cli::command_perf(request);
}

/// `st clean [--all]`：删除构建产物。
/// 背景：`build/` 含多个档位（dev/debug/release/san）与测试产物，实测堆积到 1.5GB+
/// 而此前没有任何清理命令。`--all` 连共享对象缓存（`~/.shuangtian/cache`）一起清——
/// 下次构建会重新全量编译，只在磁盘告急或怀疑缓存污染时用。
[[nodiscard]] auto command_clean(const Arguments& arguments) -> int {
  const auto manifest = load_manifest(arguments);
  std::string root;
  if (manifest) {
    root = manifest->directory;
  } else {
    // 没有清单也能清：默认当前目录（把"删产物"做成不依赖工程解析的操作）
    const auto current = st::fs::current_dir();
    root = current ? *current : std::string{"."};
  }
  const std::string build_dir = st::fs::join(root, "build");
  std::uint64_t removed = 0;
  if (st::fs::is_directory(build_dir)) {
    // 先量一下再删：用户应该知道刚才释放了多少
    std::function<void(const std::string&)> visit = [&](const std::string& dir) {
      const auto entries = st::fs::list_dir(dir);
      if (!entries) return;
      for (const auto& entry : *entries) {
        if (entry.is_dir) {
          visit(entry.path);
        } else {
          removed += entry.size;
        }
      }
    };
    visit(build_dir);
    if (auto status = st::fs::remove_all(build_dir); !status) {
      std::fprintf(stderr, "删除失败: %s\n", status.error().message.c_str());
      return 1;
    }
  }
  const auto format_mb = [](std::uint64_t bytes) {
    return bytes >= 1024ULL * 1024ULL
               ? std::format("{:.1f} MiB", static_cast<double>(bytes) / 1048576.0)
               : std::format("{} KiB", bytes / 1024ULL);
  };
  st::log::out("已清理 {}（释放 {}）\n", build_dir, removed > 0 ? format_mb(removed) : std::string{"0"});

  if (arguments.has("all")) {
    std::string home;
    if (const auto env = st::fs::read_env("ST_HOME"); env.has_value() && !env->empty()) {
      home = *env;
    } else {
      home = st::fs::join(st::fs::home_dir(), ".shuangtian");
    }
    const std::string cache_dir = st::fs::join(home, "cache");
    if (st::fs::is_directory(cache_dir)) {
      if (auto status = st::fs::remove_all(cache_dir); !status) {
        std::fprintf(stderr, "缓存删除失败: %s\n", status.error().message.c_str());
        return 1;
      }
      st::log::out("已清理共享缓存 {}（对象缓存；下次构建全量重编）\n", cache_dir);
    }
  }
  return 0;
}

/// `st log`：读最近一次（或指定的）构建/测试日志。
///
/// ## 为何要一个命令而不是直接 `cat`
///
/// 日志路径带时间戳与 pid，人记不住；而且“最新一份”要按**文件名里的时间**排
/// （不是 mtime——拷来拷去后 mtime 会变）。这个命令把两件事都做成一行：
///
/// ```
/// st log                  # 最近一次日志的尾部（默认 40 行）
/// st log --tail 200       # 更多行
/// st log --grep error     # 只看出错行（带文件名/行号前缀）
/// st log --full           # 全量（构建日志一般几 KB，直接灌给模型都行）
/// st log --list           # 列出最近 10 份（看“最近跑过什么”）
/// st log --action test    # 只看最近一次 test（不看 build）
/// ```
///
/// 输出**带日志路径前缀**（多文件时）或首行声明来源：不给出处就等于把
/// “哪一次跑的输出”变成谜。
[[nodiscard]] auto command_log(const Arguments& arguments) -> int {
  const auto manifest = load_manifest(arguments);
  std::string root;
  if (manifest) {
    root = manifest->directory;
  } else {
    const auto current = st::fs::current_dir();
    root = current ? *current : std::string{"."};
  }
  const std::string dir = st::fs::join(root, std::string(st::cli_log::kDirectory));
  if (!st::fs::is_directory(dir)) {
    st::log::out("还没有日志目录：{}\n", dir);
    return 1;
  }
  const auto entries = st::fs::list_dir(dir);
  if (!entries) {
    st::log::out("读不了日志目录：{}\n", dir);
    return 1;
  }
  // 文件名里的时间戳决定了“新旧”（不用 mtime：拷贝/恢复会改 mtime）。
  // `action` 过滤对前缀匹配——`--action build` 同时命中 `build-` 与 `build_tests-`。
  const std::string action = arguments.get("action", "");
  std::vector<std::string> files;
  for (const auto& entry : *entries) {
    if (entry.is_dir) continue;
    if (!entry.path.ends_with(".log")) continue;
    const std::string leaf = st::fs::file_name(entry.path);
    if (!action.empty() && !leaf.starts_with(action)) continue;
    files.push_back(entry.path);
  }
  if (files.empty()) {
    st::log::out("没有匹配的日志（目录 {}{}）\n", dir,
              action.empty() ? std::string{} : std::format("，过滤 {}", action));
    return 1;
  }
  std::ranges::sort(files);
  if (arguments.has("list")) {
    const std::size_t shown = std::min<std::size_t>(files.size(), 10);
    st::log::out("最近 {} 份日志（共 {}）：\n", shown, files.size());
    for (std::size_t index = files.size() - shown; index < files.size(); ++index) {
      const auto size = st::fs::file_size(files[index]).value_or(0);
      st::log::out("  {}  {} 字节\n", st::fs::file_name(files[index]), size);
    }
    return 0;
  }
  const std::string& latest = files.back();
  const auto text = st::fs::read_text(latest);
  if (!text) {
    st::log::out("读不了日志：{}\n", latest);
    return 1;
  }
  // 日志文件自己的首行就是「日志：<它自己的路径>」（见 `cli_log::begin`）——
  // 这里就不再重复一遍。只在本行与首行不同时才打（如 --action 筛到旧文件）。
  if (!(*text).starts_with("日志：")) st::log::out("日志：{}\n", latest);
  const auto lines = st::split(*text, '\n');
  const std::string pattern = arguments.get("grep", "");
  if (!pattern.empty()) {
    std::size_t hits = 0;
    for (std::size_t index = 0; index < lines.size(); ++index) {
      if (!lines[index].contains(pattern)) continue;
      // 行号前缀：与源码的 `文件:行` 习惯对齐，方便再回到日志里定位
      st::log::out("{:>4}: {}\n", index + 1, lines[index]);
      ++hits;
    }
    st::log::out("── 命中 {} 行（共 {} 行）\n", hits, lines.size());
    return hits == 0 ? 1 : 0;
  }
  if (arguments.has("full")) {
    st::print_raw(*text);
    return 0;
  }
  const auto tail_text = arguments.number("tail", 40.0);
  const std::size_t tail_lines =
      tail_text > 0.0 ? static_cast<std::size_t>(tail_text) : std::size_t{40};
  const std::size_t begin = lines.size() > tail_lines ? lines.size() - tail_lines : 0;
  for (std::size_t index = begin; index < lines.size(); ++index) {
    st::print_raw(lines[index]);
    if (index + 1 < lines.size()) st::print_raw("\n");
  }
  if (begin > 0) {
    st::log::out("\n── 尾部 {} 行（共 {} 行；--full 看全部）\n", lines.size() - begin, lines.size());
  }
  return 0;
}

/// `st` 目标源集的 `#include "…"` **传递闭包**（含它们自己）。
///
/// ## 为何要算闭包（而不是把 `include/st/**` 整目录算进去）
///
/// 自重建的判据是「`st.exe` 的候选源内容变了吗」。候选集必须恰好是
/// **“改它就可能让 `st.exe` 变”的文件**：
///
/// · 少了 → 改了构建逻辑不重建 → 新逻辑静默不生效（错，绝对不行）；
/// · 多了 → 改任何一份与 `st` 无关的框架头（`ui/theme.hpp` 等）也触发 1 分半重建（慢）。
///
/// 旧实现把 `include_dirs` 整棵目录 `walk` 进去（= `include/st/**` 全 300 份），
/// 于是改 `include/st/core/error.hpp` 就触发 1m36s 全量自重建（实测 123 s）。
/// 改成按 include 闭包收：改 `st/ui/core/element.hpp` 这类与 `st` 无包含关系的头不再触发。
///
/// ## 口径
///
/// 用 `st::pkg::lex::lex_line` 的**双视图**（与 `build.cpp` 的 `target_matches_source` 同款）：
/// `code` 视图判定“这一行真是 `#include`”（注释/字符串/裸串里的不算），
/// `uncommented` 视图取路径（`code` 视图把字符串内容抹成了空白）。
/// 不净化就意味着 `tools/stpm/main.cpp` 里的 `main_template` 裸串（它内嵌一串
/// `#include "st/app/app.hpp"` 作为生成的工程模板文本）会把整条 UI 链拖进闭包。
///
/// `closure_ok=false` = 读不到任何源/一个 include 都解不出——调用方应保守回退。
[[nodiscard]] auto st_include_closure(const std::string& root, const st::pkg::Manifest& manifest,
                                     const std::set<std::string>& seed,
                                     bool& closure_ok) -> std::set<std::string> {
  closure_ok = false;
  std::set<std::string> seen{};
  std::vector<std::string> queue{};
  for (const auto& path : seed) {
    if (seen.insert(st::fs::normalize(path)).second) queue.push_back(st::fs::normalize(path));
  }
  if (queue.empty()) return seen;

  // include 搜索根：与构建驱动的 `-I` 同口径（清单 `include_dirs` + 工程根）。
  std::vector<std::string> roots{};
  for (const auto& dir : manifest.include_dirs) {
    roots.push_back(st::fs::is_absolute(dir) ? st::fs::normalize(dir)
                                             : st::fs::join(root, dir));
  }
  roots.push_back(root);

  const auto resolve = [&](const std::string& from, const std::string& include) -> std::string {
    // ① 同目录（引号 include 的 C++ 规则）
    const std::string local = st::fs::join(st::fs::parent(from), include);
    if (st::fs::is_regular_file(local)) return st::fs::normalize(local);
    // ② 搜索根
    for (const auto& r : roots) {
      const std::string candidate = st::fs::join(r, include);
      if (st::fs::is_regular_file(candidate)) return st::fs::normalize(candidate);
    }
    return {};
  };

  bool read_any = false;
  for (std::size_t index = 0; index < queue.size(); ++index) {
    const std::string path = queue[index];
    const auto text = st::fs::read_text(path);
    if (!text.has_value()) continue;
    read_any = true;
    st::pkg::lex::State lex_state{};
    std::size_t begin = 0;
    while (begin <= text->size()) {
      const std::size_t end = text->find('\n', begin);
      const std::string_view line = std::string_view{*text}.substr(
          begin, end == std::string::npos ? std::string_view::npos : end - begin);
      const auto lexed = st::pkg::lex::lex_line(line, lex_state);
      const std::string_view code = st::trim(lexed.code);
      if (code.starts_with("#include")) {
        // 路径从 uncommented 取（code 视图把字面量内容抹掉了），且只认引号形式
        // （尖括号是系统/第三方头，本仓自己的头都是 `st/…` 引号包含）。
        const std::size_t quote = lexed.uncommented.find('"');
        if (quote != std::string::npos) {
          const std::size_t close = lexed.uncommented.find('"', quote + 1);
          if (close != std::string::npos && close > quote + 1) {
            const std::string include = lexed.uncommented.substr(quote + 1, close - quote - 1);
            if (const std::string resolved = resolve(path, include); !resolved.empty()) {
              if (seen.insert(resolved).second) queue.push_back(resolved);
            }
          }
        }
      }
      if (end == std::string::npos) break;
      begin = end + 1;
    }
  }
  closure_ok = read_any;
  return seen;
}

/// 自检结果：构建工具自身的源码内容是否与可执行文件出生时一致。
struct SelfStaleness {
  bool stale{false};
  std::size_t newer_count{0};
  std::string newest_path{};
};

/// 自检基准：`<exe>.selfsrcs`（路径<TAB>内容哈希）。
///
/// 与产物旁的 `<产物>.srcs` **不同名也不同义**：后者是目标壳层源快照（供 `st run`
/// 判断能不能直接跑），这里的是 `st` 自己的全部候选源（含顶层 `src/**`）。
[[nodiscard]] auto self_stamp_path(const std::string& exe) -> std::string {
  return exe + ".selfsrcs";
}

/// 把候选集算成快照文本（写入与比对共用这一份）。
[[nodiscard]] auto self_stamp_of(const std::set<std::string>& candidates) -> std::string {
  std::string material;
  for (const auto& path : candidates) {
    const auto digest = st::pkg::file_content_hash(path);
    if (!digest.has_value()) continue;
    material.append(st::fs::normalize(path)).append("\t").append(std::to_string(*digest)).append("\n");
  }
  return material;
}

/// 构建工具**自检**：`st` 自己的源码内容是否还与 `st.exe` 出生时一致。
///
/// ## 为什么必须有这一步
///
/// `st` 是**自举**产物。改 `src/pkg/build.cpp`（构建逻辑本身）之后，
/// `st build <目标>` 只编目标、**永远不重编 `st`** —— 新逻辑不生效，
/// 而它照样报"构建完成"。实测代价：5 轮实验（含逆向验证）全跑在旧二进制上。
///
/// ## 候选集怎么算
///
/// 按清单的真实规则：顶层 `sources` 减去 `exclude_sources` 的前缀，再并上 target 自己的
/// `sources`；白名单（`include_sources`）存在时以它为准。
/// 两版都因为“按目录猜”而失明过：第一版拿 bootstrap 的 `.d` 当清单（路径是 basename，
/// 一个都对不上），第二版只取 target 的 `sources`（漏掉顶层 `src/pkg/*`，而那正是构建逻辑）。
///
/// ## 判据为什么是内容哈希
///
/// 时间戳会被 `git checkout` / `stash pop` / `touch` 整批刷新而内容一字未改——按它判
/// 就是一次完全白费的自举（实测 55 s）；反过来等长改写又能绕过时间戳。
/// 读一遍候选源码（去重后 ~350 个文件）约几十毫秒，换掉一次误判就回本。
/// 候选源集：`st` 这个可执行文件“由哪些源与头构成”。
///
/// 按清单的真实规则算：顶层 `sources` 减去 `exclude_sources` 的前缀，再并上 target 自己的
/// `sources`；白名单（`include_sources`）存在时以它为准。
/// 两版都因为“按目录猜”而失明过：第一版拿 bootstrap 的 `.d` 当清单（路径是 basename，
/// 一个都对不上），第二版只取 target 的 `sources`（漏掉顶层 `src/pkg/*`，而那正是构建逻辑）。
///
/// 返回 `nullopt` = 没有清单/没有 `st` 目标（独立工程里跑本工具时会这样，不自检）。
///
/// ⚠ `include_sources`（白名单）**必须优先于** `exclude_sources` 参与判定，
/// 与 `build()` 的库源选择同口径。只按黑名单算的症状不是“多算几个文件”而是两头都错：
/// · 多算：`src/raster`/`src/text`/… 也被当成候选——改一个与 `st` 无关的文件就白重建一次；
/// · 漏算：白名单命中的文件（`src/pkg/*`、`src/core/*`……）不在候选里。
[[nodiscard]] auto self_source_candidates(const std::string& root) -> std::optional<std::set<std::string>> {
  const std::string manifest_path = st::fs::join(root, "st.pkg");
  if (!st::fs::is_regular_file(manifest_path)) return std::nullopt;
  const auto manifest = st::pkg::Manifest::load(manifest_path);
  if (!manifest.has_value()) return std::nullopt;
  const st::pkg::TargetSpec* st_target = nullptr;
  for (const auto& spec : manifest->targets) {
    if (spec.name == "st") {
      st_target = &spec;
      break;
    }
  }
  if (st_target == nullptr) return std::nullopt;

  std::set<std::string> candidates{};
  const auto add_tree = [&candidates](const std::string& dir) {
    const auto walked = st::fs::walk(dir, 8);
    if (!walked.has_value()) return;
    for (const auto& entry : *walked) {
      if (entry.is_dir) continue;
      if (!entry.path.ends_with(".cpp") && !entry.path.ends_with(".hpp") &&
          !entry.path.ends_with(".c")) {
        continue;
      }
      candidates.insert(st::fs::join(dir, entry.path));
    }
  };

  std::set<std::string> exclude_prefixes{};
  if (st_target->include_sources.empty()) {
    for (const auto& pattern : st_target->exclude_sources) {
      const std::size_t star = pattern.find('*');
      exclude_prefixes.insert(st::fs::normalize(pattern.substr(0, star)));
    }
    for (const auto& pattern : manifest->sources) {
      const std::size_t slash = pattern.find_last_of("/\\");
      if (slash == std::string::npos) continue;
      const std::string dir = st::fs::normalize(st::fs::join(root, pattern.substr(0, slash)));
      bool excluded = false;
      for (const auto& prefix : exclude_prefixes) {
        if (dir.starts_with(prefix)) {
          excluded = true;
          break;
        }
      }
      if (!excluded) add_tree(dir);
    }
  } else {
    // 白名单：只展开它点名的源（与 `build()` 里那条 `erase_if` 等价）。
    // 用 `expand_glob` 而不是从顶层模式推目录：白名单里既有 `src/pkg/*.cpp`
    // 这种目录 glob，也有 `src/ext/database.cpp` 这种精确文件，推前缀两种都会算错。
    for (const auto& pattern : st_target->include_sources) {
      const auto matched = st::fs::expand_glob(root, pattern);
      if (!matched.has_value()) continue;
      for (const auto& relative : *matched) {
        candidates.insert(st::fs::normalize(st::fs::join(root, relative)));
      }
    }
  }
  for (const auto& pattern : st_target->sources) {
    // "精确文件"模式（如 `src/ui/core/window_control.cpp`）必须用 `expand_glob`：
    // 否则 `add_tree(父目录)` 会把 `src/ui/` **整个目录**（32 个源）都收进来——
    // 那不是"st 目标自己的源"，而是名字刚好落在那个目录里的无关单元。
    if (auto matched = st::fs::expand_glob(root, pattern); matched.has_value()) {
      for (const auto& relative : *matched) {
        candidates.insert(st::fs::normalize(st::fs::join(root, relative)));
      }
    } else {
      const std::size_t slash = pattern.find_last_of("/\\");
      if (slash != std::string::npos) add_tree(st::fs::join(root, pattern.substr(0, slash)));
    }
  }
  // ## `include/` 不再整目录入候选：按 `st` 自己的 include 闭包收
  //
  // 以前这里写的是 `for (const auto& inc : manifest->include_dirs) add_tree(...)`
  // —— 把 `include/st/**` 的**全部头**（~300 份）都算进「工具出生快照」。
  // 后果：改任何一份框架头（如 `st/ui/style/theme.hpp`、`st/text/text.hpp`，与 `st` 的
  // 编译单元**毫无包含关系**）都会让 `st.exe` 判「源码变了」→ 触发 1 分半的
  // 全量自重建（实测 `include/st/core/error.hpp` 一跳 = 123 s，其中自重建 96 s）。
  //
  // 判据改为：**从 `st` 目标自己的源出发的 `#include "…"` 传递闭包**。
  // 这是「改它会不会让 st.exe 变」的真值源——与编译器看到的依赖一致。
  bool closure_ok = false;
  const std::set<std::string> closure = st_include_closure(root, *manifest, candidates, closure_ok);
  if (closure_ok) {
    candidates = closure;
  } else {
    // 安全阀：算不出闭包（源码读不出/无 include）→ **保守**地把 include/ 全收。
    // 方向与"宁少勿多"相反：多收只会多一次重建（慢），少收会让新逻辑静默不生效（错）。
    for (const auto& inc : manifest->include_dirs) add_tree(st::fs::join(root, inc));
  }
  return candidates;
}

/// 给刚重建出来的 `st` 落一份出生快照（下一次自检拿它比对）。
///
/// 写失败不算错：缺快照只会让下一次自检保守跳过（不重建），不会影响正确性。
auto write_self_stamp(const std::string& exe) -> void {
  const std::string root = st::fs::parent(st::fs::parent(st::fs::parent(exe)));
  if (root.empty()) return;
  const auto candidates = self_source_candidates(root);
  if (!candidates.has_value()) return;
  (void)st::fs::write_text(self_stamp_path(exe), self_stamp_of(*candidates));
}

[[nodiscard]] auto check_self_staleness() -> SelfStaleness {
  SelfStaleness result{};
  const auto exe_result = st::process::executable_path();
  if (!exe_result.has_value()) return result;
  const std::string exe = st::fs::normalize(*exe_result);
  // exe 在 <root>/build/bin/st → root 是上三级
  const std::string root = st::fs::parent(st::fs::parent(st::fs::parent(exe)));
  if (root.empty()) return result;
  const auto candidates = self_source_candidates(root);
  if (!candidates.has_value()) return result;

  const std::string stamp = self_stamp_of(*candidates);
  const auto recorded = st::fs::read_text(self_stamp_path(exe));
  if (!recorded.has_value()) {
    // 没有出生快照：只可能是 `bootstrap` 直接编出来的（它与当前源码必然一致），
    // 或者旧版产物。两种情况都把当前状态记为基准——以后就靠内容比对了。
    (void)st::fs::write_text(self_stamp_path(exe), stamp);
    return result;
  }
  if (stamp == *recorded) return result;
  result.stale = true;
  // 差异定位：只为了把“哪些文件变了”报出来（判据已由上面的整份快照给出）。
  std::set<std::string> recorded_lines{};
  for (const std::string_view line : st::split(*recorded, '\n')) {
    if (!line.empty()) recorded_lines.insert(std::string(line));
  }
  for (const std::string_view line : st::split(stamp, '\n')) {
    if (line.empty() || recorded_lines.contains(std::string(line))) continue;
    ++result.newer_count;
    if (result.newest_path.empty()) {
      result.newest_path = std::string(line.substr(0, line.find('\t')));
    }
  }
  return result;
}

/// 重建构建工具自身，并**用新工具重跑本次命令**。
///
/// ## 为什么是"自动"而不是"提示"
///
/// 提示会被人忽略（我自己就会），而"改了构建逻辑却在跑旧逻辑"是**静默失效**——
/// 它让"我改了、也验证了"这句话整个不成立。所以默认自动重建。
///
/// ## 为什么要"用新工具重跑本次命令"
///
/// 重建后当前进程仍是**旧的代码映像**（Windows 上旧 exe 只是被改名，映射还在）。
/// 若在这里继续执行本次命令，用的还是旧逻辑 —— 等于重建白做。
/// 所以：重建 → 起一个新进程把自己重新执行一遍（`capture_output = false`
/// 让子进程直通终端）→ 把它的退出码原样返回。
///
/// `--no-self-rebuild` 可关掉这条（CI 里想固定用某个二进制时有用）。
[[nodiscard]] auto rebuild_self_and_reexec(const std::vector<std::string>& argv,
                                           const std::string& profile) -> int {
  const auto manifest_result = st::pkg::Manifest::load("st.pkg");
  if (!manifest_result.has_value()) {
    std::fprintf(stderr, "自动重建失败：读不到 st.pkg\n");
    return 1;
  }
  const auto exe_result = st::process::executable_path();
  if (!exe_result.has_value()) return 1;
  const std::string self = st::fs::normalize(*exe_result);
  const std::string staging = self + std::format(".new-{}", st::process::current_id());

  st::log::out("检测到构建工具源码有更新 → 自动重建（档位 {}）…\n", profile);

  st::pkg::BuildOptions options;
  options.profile = profile;
  options.target = "st";
  // ## 为何**不**用 `force = true`（2026-10-26 实测）
  //
  // 原先这里写 `force = true`，理由写在 BACKLOG 里：“产物路径变了，增量缓存也对不上”。
  // 那句话是错的：`output_override` 只影响**最终链接产物的路径**
  //（`build.cpp`：`options.output_override.empty() ? default_output : options.output_override`），
  // 而对象目录 `object_dir` 完全不变 —— 那些 `.o` 仍然可复用。
  //
  // 代价实测：改一行 `src/pkg/*.cpp` → 自举 **55.5s**（全量 43 单元），
  // 而实际只需重编 1~2 个单元 + 链接（预期个位数秒）。
  // 构建工具自己的重建时间应当是**秒级**——它是每次改构建逻辑都要付的固定成本。
  //
  // ## 正确性靠什么保证（这是当初写 `force = true` 想防的事）
  //
  // 担心是合理的：若增量判定漏了改动，新 `st` 会是**旧逻辑**，而它照样报“重建完成”。
  // 三道防线，都不靠“相信增量”：
  //
  // 1. **`.meta` 第三列是内容哈希**（`deps_entry_matches`）：不是只比 mtime/size。
  //    `copy2`/`git checkout` 把旧 mtime 搬回来也骗不过它。
  // 2. **链接指纹含对象的 (mtime,size)**：缓存 restore 换了内容却不换时间戳也会被拓出。
  // 3. **重建后必须用新工具重跑本次命令**（本函数末尾）：若新代码没进去，
  //    重跑后的行为与旧的一致——那是**可观测**的（见 `ST_VERIFY_SELF_REBUILD`）。
  //
  // 另外提供一个**可复核的手段**（verify 开关）：设 `ST_VERIFY_SELF_REBUILD=1` 时，
  // 重建后比一次“产物里是否含新源文件的内容哈希”——不符即报错并拒绝继续。
  options.force = false;
  options.no_tests = true;
  options.strip_debug = true;
  options.verbose = false;
  options.output_override = staging;

  const std::int64_t start = st::time::now_ns();
  auto stats = st::pkg::build(*manifest_result, options);
  if (!stats) {
    std::fprintf(stderr, "自动重建失败：%s\n  请修好后重试，或加 --no-self-rebuild 跳过。\n",
                 stats.error().message.c_str());
    discard_staging_set(staging);   // 产物 + .debug/.link/.srcs 一起回收（见函数注释）
    return 1;
  }
  const std::string built = stats->artifact.empty() ? staging : stats->artifact;
  const std::string elapsed = st::time::format_duration_ns(st::time::now_ns() - start);

  // 替换：旧文件改名（Windows 上删不掉正在运行的 exe，但改名可以）
  const std::string backup = self + ".old";
  (void)st::fs::remove_file(backup);
  if (auto moved = st::fs::rename(self, backup); !moved) {
    // 改名失败：如实报并保留新产物，让用户手动处理
    std::fprintf(stderr,
                 "自动重建的产物已生成（%s），但无法替换正在运行的 %s：%s\n"
                 "  请关闭其他 st 进程后重跑。\n",
                 built.c_str(), self.c_str(), moved.error().message.c_str());
    return 1;
  }
  if (auto placed = st::fs::rename(built, self); !placed) {
    (void)st::fs::rename(backup, self);   // 尽力回滚
    std::fprintf(stderr, "新产物就位失败：%s\n", placed.error().message.c_str());
    return 1;
  }
  // 新生效的 `st` 需要一份出生快照来支撑下一次自检（否则下轮无从比对）。
  write_self_stamp(self);
  st::log::out("已重建（{}），用新工具重跑本次命令…\n", elapsed);
  // 产物本体已 rename 成 `st.exe`，但**它旁边三个侧车还在**（`.debug`/`.link`/`.srcs`）——
  // 那是本次 staging 专属的名字，不会再被任何东西用到，必须回收（见 `discard_staging_set`）。
  // 注意：这里不能只删 staging（它已经不在了），得删整组。
  discard_staging_set(staging);

  // ## 可信增量校验（`ST_VERIFY_SELF_REBUILD=1` 时开）
  //
  // 从 `force = true` 改成增量后，“新 `st` 真的是新逻辑吗”必须能被**独立复核**，
  // 而不能只靠“我相信 `.meta` 的哈希”。这里做一件不依赖构建器自述的事：
  // **在重建产物里搜本次改动源文件的内容**。
  //
  // 为何这个判据能抓“假增量”：若增量判定漏了改动，产物就是**旧代码**，
  // 而旧代码里不可能有本次新增的字符串。这是“产物里有没有新字符串”那条
  //（PITFALLS 场景 20 的取证手法）的自动化版。
  //
  // 只查**语义可预期**的一类痕迹：命令行开关名、错误文案、函数名都可以，
  // 但由调用方指定（没法自己猜“这次改了什么”）。所以它是个显式开关，
  // 不进默认路径（默认路径多一次全文件扫描会给每次自举加 100ms+）。
  if (const auto verify = st::fs::read_env("ST_VERIFY_SELF_REBUILD");
      verify.has_value() && !verify->empty() && *verify != "0") {
    // 把要搜的字符串写成“参与本次构建的源文件里，比旧 exe 新的那些文件名”
    // ——文件名本身就会进 `.debug`/符号表吗？不一定。所以改为搜**编译进来的字符串**：
    // 用 `ST_VERIFY_TOKEN` 显式给出（例如刚加的一条文案）。
    const auto token = st::fs::read_env("ST_VERIFY_TOKEN");
    if (token.has_value() && !token->empty()) {
      const auto bytes = st::fs::read_bytes(self);   // 产物已 rename 成 self，staging 已不存在
      if (!bytes.has_value()) {
        std::fprintf(stderr, "可信增量校验失败：读不了新产物 %s\n", self.c_str());
        return 1;
      }
      const std::string haystack(reinterpret_cast<const char*>(bytes->data()),  // lint-allow: L6 字节视图（uint8_t→char，只做子串搜索）
                                 bytes->size());
      if (!haystack.contains(*token)) {
        std::fprintf(stderr,
                     "可信增量校验失败：新产物里找不到 ST_VERIFY_TOKEN=%s\n"
                     "  说明增量判定漏了本次改动（产物仍是旧代码）。\n"
                     "  排查：① 查对应 `.o.meta` 第三列是否等于当前源文件的内容哈希；\n"
                     "        ② 临时用 `st rebuild --force` 看是否就好（能好则是增量判据的问题）。\n",
                     token->c_str());
        discard_staging_set(staging);
        return 1;
      }
      st::log::out("可信增量校验通过（产物含 {}）\n", *token);
    }
  }

  // 用新二进制重跑同一条命令（不含程序名）
  st::process::Options run_options{};
  run_options.capture_output = false;   // 子进程直通终端，不要再套一层捕获
  auto rerun = st::process::run(self, argv, run_options);
  if (!rerun.has_value()) {
    std::fprintf(stderr, "重跑失败：%s\n  新工具已就位，请手动重跑原命令。\n",
                 rerun.error().message.c_str());
    return 1;
  }
  return rerun->exit_code;
}

}  // namespace

auto run_app(int argc, char** argv) -> int {
  st::log::set_level(st::log::Level::Warn);
  const Arguments arguments = parse_arguments(argc, argv);
  if (arguments.command.empty() || arguments.command == "help" || arguments.has("help")) {
    print_usage();
    return arguments.command.empty() ? 1 : 0;
  }
  if (arguments.has("verbose") || arguments.has("v")) st::log::set_level(st::log::Level::Info);

  // ## 控制台镜像（日志落盘）：一个出口覆盖全部命令
  //
  // 放在 `run_app` 而不是各个 `command_*` 里：构建/测试/lint/rebuild/check 的输出
  // 最终都经 `st::print`/`st::eprint`，在**分发命令之前**打开镜像，
  // 就不存在“新加一个命令忘了接日志”的可能。
  //
  // 为何默认开：失败时“为了看一眼错误而重跑一遍”是直接的迭代时间损失，
  // 而写一份日志的代价是几毫秒。`--no-log` / `ST_NO_CONSOLE_LOG=1` 可关。
  //
  // 只在**有实际输出**的命令上开（`version`/`help` 之类纯查询不落盘）：
  // 否则 `ls .st/logs` 会被大量“看一眼版本号”的空日志淹没。
  static const char* const kLogged[] = {"build", "watch", "run", "test", "lint", "check", "rebuild",
                                        "clean", "vendor", "fetch", "deps"};
  const bool logged_command = std::any_of(
      std::begin(kLogged), std::end(kLogged), [&](const char* name) { return arguments.command == name; });
  const bool want_log = logged_command && !arguments.has("no-log");
  // 日志根：清单所在目录（找不到清单时退回当前目录）。不提前 load_manifest——
  // 那会在“清单本身有语法错误”时把日志开在错误的位置，而那正是最需要日志的时候。
  if (want_log) {
    std::string log_root = ".";
    if (const auto root = project_root(); root.has_value()) log_root = *root;
    (void)st::cli_log::begin(log_root, arguments.command,
                            arguments.positional.empty() ? std::string{} : arguments.positional.front(),
                            arguments.get("profile", ""));
  }
  // 退出前收尾（**不靠 RAII**：这个函数有多处 `return`，而收尾必须在**最外层**
  // 那一个出口执行；写成局部对象会被每一处 return 提前析构，日志尾部就丢了）。
  const auto finish = [&](int code) -> int {
    if (want_log) st::cli_log::end(code);
    return code;
  };

  // ## 自检 + **自动重建**（每次运行都查）
  //
  // 只在**会受构建逻辑影响**的命令上做：`version`/`help` 之类纯查询不重建，
  // 免得"看一眼版本号"要等 40 秒。`rebuild` 自己也不走这条（它本来就是重建）。
  //
  // 重建后**用新工具重跑本次命令**——当前进程是旧映像，在这里继续执行
  // 用的还是旧逻辑，等于白重建。
  static const char* const kSelfAware[] = {"build", "run", "test", "lint", "check",
                                           "stats", "tree", "deps", "doctor"};
  const bool self_aware = std::any_of(std::begin(kSelfAware), std::end(kSelfAware),
                                      [&](const char* name) { return arguments.command == name; });
  if (self_aware && !arguments.has("no-self-rebuild")) {
    const SelfStaleness stale = check_self_staleness();
    if (stale.stale) {
      std::vector<std::string> rerun_args{};
      rerun_args.reserve(static_cast<std::size_t>(argc));
      for (int i = 1; i < argc; ++i) rerun_args.emplace_back(argv[i]);
      return rebuild_self_and_reexec(rerun_args, arguments.get("profile", "dev"));
    }
  }

  if (arguments.command == "version") {
    st::log::out("st (霜天工具链) {}\n", kStpmVersion);
    const auto compiler = st::pkg::detect_compiler();
    st::log::out("编译器: {}\n", compiler ? compiler->c_str() : "未找到");
    return 0;
  }
  if (arguments.command == "rebuild") return finish(command_rebuild(arguments));
  if (arguments.command == "build") return finish(command_build(arguments));
  if (arguments.command == "watch") return finish(command_watch(arguments));
  if (arguments.command == "run") return finish(command_run(arguments));
  if (arguments.command == "test") return finish(command_test(arguments));
  if (arguments.command == "lint") return finish(command_lint(arguments));
  if (arguments.command == "check") return finish(command_check(arguments));
  if (arguments.command == "stats") return command_stats(arguments);
  if (arguments.command == "doctor") return command_doctor(arguments);
  if (arguments.command == "tree") return command_tree(arguments);
  if (arguments.command == "deps") return finish(command_deps(arguments));
  if (arguments.command == "fetch") return finish(command_fetch(arguments));
  if (arguments.command == "vendor") return finish(command_vendor(arguments));
  if (arguments.command == "init") return command_init(arguments);
  if (arguments.command == "clean") return finish(command_clean(arguments));
  if (arguments.command == "log") return command_log(arguments);
  if (arguments.command == "perf") return finish(command_perf(arguments));


  std::fprintf(stderr, "未知命令: %s\n\n", arguments.command.c_str());
  print_usage();
  return 1;
}
// 跨平台入口：正规化 argv 编码（Windows 的 argv 是 ANSI）并设好控制台代码页
ST_MAIN(run_app)
