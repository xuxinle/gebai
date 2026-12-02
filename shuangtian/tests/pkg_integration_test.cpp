/// 独立工程（引用 framework）的**集成级**回归：真建一个最小工程，真构建、真跑起来。
///
/// ## 为什么必须有这一层（框架单测两层都漏掉了同一个缺陷）
///
/// 框架单测与 `st test` 覆盖不到这条路径——它们验的是**框架自己**怎么构建，
/// 而缺陷恰恰只在「**引用方工程**怎么构建框架」时才显形。实测踩到的两个都在本用例覆盖内：
///
/// 1. **框架 `c_flags` 被调用方工程的顶掉**：`make_framework_flags` 曾取调用方的
///    `manifest.c_flags`（独立工程一般是**空**的）而不是框架的，于是框架单元里那个 C 源
///    （`third_party/sqlite/sqlite3.c`）丢了 `-include st_sqlite3_config.h` ⇒
///    `SQLITE_ENABLE_COLUMN_METADATA` 未定义 ⇒ `sqlite3_column_table_name` 在**链接期**
///    undefined reference（`src/ext/database.cpp` 老老实实调了它）。
///    关键：**框架自己构建时两者恰好相等**（同一个清单），所以只有独立工程能暴露。
/// 2. **CLI 不认 `--st-shots`**：驱动方启动应用的固定契约含 `--st-shots <dir>`，
///    共享 CLI 不认 → `Invalid` 退出 → 应用根本起不来
///    （`tests/app_cli_test.cpp` 钉解析那一半，本用例钉「模板工程真能跑」这一半）。
///
/// 所以判据是**产物能不能真跑起来**，不是「函数返回了 ok」：第 1 个缺陷在编译期**零症状**
/// （头文件里根本不声明那两个符号），任何不走到「链接 + 执行」的检查都会漏掉它。
///
/// ## 成本控制
///
/// 真构建 ≈ 10 s（83 单元，多数命中共享对象缓存；框架规模决定，本仓库实测）。
/// `ST_INTEGRATION_BUILD=0` 可关——但关掉时用例**明确跳过并计入汇总**（ST_SKIP，
/// 不算通过也不算失败），不制造假绿信号。

#include <cstdlib>
#include <format>
#include <string>
#include <vector>

#include "st/core/log.hpp"
#include "st/core/fs.hpp"
#include "st/core/print.hpp"
#include "st/core/process.hpp"
#include "st/core/string.hpp"
#include "st/pkg/build.hpp"
#include "st/pkg/manifest.hpp"
#include "st/test/test.hpp"

namespace {

using st::pkg::BuildOptions;

/// 框架根：`st test` 注入 `ST_TEST_FRAMEWORK_ROOT`；拿不到就**跳过而不是猜仓库布局**
/// （猜错比跳过更糟：会构造出一个假的失败）。
[[nodiscard]] auto framework_root() -> std::string {
  if (const char* from_env = std::getenv("ST_TEST_FRAMEWORK_ROOT");
      from_env != nullptr && *from_env != '\0') {
    return std::string(from_env);
  }
  return {};
}

/// 这个源文件同时是拼装用的**片段**（不是最终格式串）：所有 `{}` 都是字面量。
constexpr std::string_view kManifestTemplate = R"JSON({
  "name": "st_integration",
  "version": "0.1.0",
  "kind": "executable",
  "framework": { "path": "@FRAMEWORK@" },
  "sources": [],
  "targets": { "st_integration": { "kind": "executable", "sources": ["src/*.cpp"] } },
  "dependencies": { "modules": [], "source": [], "system": [] }
}
)JSON";

/// 最小应用：只做两件"必须能过"的事——
/// ① 声明 `st::ext::Database` 并用到它的元信息接口（**链接** sqlite3.c 的那条路径）；
/// ② 解析通用命令行（触到 `--st-shots` 那条路径）；成功打印标记并以 0 退出。
constexpr std::string_view kMainSource = R"CPP(// 由 tests/pkg_integration_test.cpp 生成的最小独立工程。
#include <cstdio>

#include "st/app/cli.hpp"
#include "st/core/entry.hpp"
#include "st/core/log.hpp"
#include "st/ext/database.hpp"

auto run_app(int argc, char** argv) -> int {
  st::ext::Database database;   // 链接 sqlite3.c：缺 COLUMN_METADATA 时在链接期炸
  st::app::CommonOptions options;
  if (auto parsed = st::app::parse_common_options(argc, argv, options); !parsed) {
    std::fprintf(stderr, "%s\n", parsed.error().to_string().c_str());
    return 1;
  }
  std::printf("integration-ok\n");
  return 0;
}

ST_MAIN(run_app)
)CPP";

/// 执行产物并返回退出码（-1 = 没能启动）。**参数用数组传**，不经 shell——
/// 免得给路径加引号这件事把失败原因搅浑。
[[nodiscard]] auto run_artifact(const std::string& path, const std::vector<std::string>& arguments)
    -> int {
  const auto result = st::process::run(path, arguments);
  if (!result) {
    st::log::out("[独立工程] 无法执行产物: {}\n", result.error().to_string());
    return -1;
  }
  if (!result->stdout_text.empty()) {
    st::log::out("[独立工程] 产物输出: {}\n", result->stdout_text);
  }
  if (!result->stderr_text.empty()) {
    st::log::out("[独立工程] 产物 stderr: {}\n", result->stderr_text);
  }
  return result->exit_code;
}

}  // namespace

/// 软超时 60s：真生成+真构建+真链接+真跑产物，耗时由工具链决定（debug 实测
/// Linux ~18s / Windows 9~13s，共享机器还会被邻居抬高）——不覆盖默认 10s 的话
/// 把「框架默认值不适合集成用例」误报成被测对象问题（2026-10-15 Windows 全量
/// 实测 12.43s 误红，用例本身成功：产物输出 integration-ok）。
///
/// ## 为何是 `ST_TEST_WITH_TIMEOUT_SLOW`（双重口径，2026-11-22 修）
///
/// 两个维度它都占：**耗时由环境决定**（真编译，~12-18s）+ **超过默认 10s 软超时**。
/// 旧注册只用 `ST_TEST_WITH_TIMEOUT`，于是它**每轮全量都跑**——实测 16 片并行时
/// 它独占一片跑 18s，其余 15 片 6s 就完了，测试程序整体壁钟 32.3s 里它占 60%。
/// 而本仓另两处注释（`src/test/test_main.cpp` 的「默认不跑慢用例」、
/// `tests/skip_visibility_test.cpp` 的「它是 SLOW 用例（默认不跑）」）
/// **都按它是 SLOW 写的**——“文档说 A、代码写 B”就是这条被漏掉的注册口径。
///
/// 修后的口径：默认全量不跑它（与其它集成/性能用例一致）；`st test --slow`
/// 与显式指名（`st test independent_project`）照常跑，仍然吃 60s 超时。
/// 回归见 `tests/skip_visibility_test.cpp` 的 `slow_set_contains_integration_case`。
ST_TEST_WITH_TIMEOUT_SLOW(independent_project_builds_links_and_runs, 60'000) {
  if (const char* disabled = std::getenv("ST_INTEGRATION_BUILD");
      disabled != nullptr && std::string_view(disabled) == "0") {
    ST_SKIP("[独立工程] ST_INTEGRATION_BUILD=0 → 跳过（真构建被显式关闭，非通过）");
    return;
  }
  const std::string framework = framework_root();
  if (framework.empty()) {
    // ST_SKIP：计入汇总"跳过 N"（不算通过）——门禁环境下"没验"必须可见，
    // 不能藏在 PASS 计数里（BACKLOG 3903）。
    ST_SKIP("[独立工程] 未提供 ST_TEST_FRAMEWORK_ROOT → 跳过（不猜仓库布局）");
    return;
  }
  if (!st::fs::is_regular_file(st::fs::join(framework, "st.pkg"))) {
    ST_SKIP(std::format("[独立工程] {} 下没有 st.pkg → 跳过", framework));
    return;
  }

  // 临时工程目录：每次跑都从零开始（残留的 build/ 会让"到底编了什么"不可知；
  // 共享对象缓存另有 ST_HOME 管，不影响正确性）
  const std::string root = st::fs::join(
      st::fs::temp_dir(), std::format("st-integration-{}", st::process::current_id()));
  st::log::out("[独立工程] 生成并构建 {}（framework={}）\n", root, framework);
  (void)st::fs::remove_all(root);

  // ## 必须自己清理（2026-11-29 踩到真事故）
  //
  // 本用例会在这个目录里**真编译**一个独立工程——构建产物实测 **333 MB**。
  // 原先它从不清理，靠 /tmp 的 tmpfs 兜着。而 tmpfs 常只有几 GB：
  // 连跑十几次后 /tmp 涨到 80%，于是**本用例自身**（和所有其他用 /tmp 的测试）
  // 开始莫名失败，且报错点在 `Manifest::load` / 写文件处——**离真因极远**。
  //
  // 实测现场：27 个 `st-integration-*` 残留 × 333 MB = 9 GB（tmpfs 总共 7.6 GB）。
  //
  // 用 RAII 而不是在末尾写一句 remove_all：用例中途 `ST_REQUIRE` 失败会直接 return，
  // 末尾那句根本执行不到——而"失败时才更需要清理"。
  struct Cleanup {
    std::string path;
    ~Cleanup() { (void)st::fs::remove_all(path); }
  } cleanup_guard{root};
  ST_REQUIRE(st::fs::create_directories(st::fs::join(root, "src")).has_value());

  // ## 路径写进 JSON 之前必须转义反斜杠
  //
  // Windows 路径形如 `C:\Users\...`，直接塞进 JSON 后 `\U` 是**非法转义**，
  // `Manifest::load` 会整个失败——而失败信息只说“解析失败”，看不到根因。
  // 实测：这条用例在 Windows 上稳定红，而 Linux 上永远绿（路径没有反斜杠），
  // 所以只在某个平台上暴露。
  std::string framework_json = framework;
  {
    std::string escaped;
    escaped.reserve(framework_json.size() * 2);
    for (const char c : framework_json) {
      if (c == '\\' || c == '"') escaped.push_back('\\');
      escaped.push_back(c);
    }
    framework_json = escaped;
  }
  const std::string manifest_text =
      st::replace_all(kManifestTemplate, "@FRAMEWORK@", framework_json);
  ST_REQUIRE(st::fs::write_text(st::fs::join(root, "st.pkg"), manifest_text).has_value());
  ST_REQUIRE(st::fs::write_text(st::fs::join(root, "src/main.cpp"), std::string(kMainSource))
                 .has_value());

  auto manifest = st::pkg::Manifest::load(st::fs::join(root, "st.pkg"));
  ST_REQUIRE(manifest.has_value());

  BuildOptions options;
  options.root = root;
  options.target = "st_integration";
  options.profile = "dev";
  const auto stats = st::pkg::build(*manifest, options);
  if (!stats) {
    // 构建失败就是本用例要抓的东西，不能静默跳过
    st::log::out("[独立工程] 构建失败: {}\n", stats.error().to_string());
    ST_CHECK(false);
    return;
  }
  ST_CHECK(stats->units_total > 0);
  ST_CHECK(stats->linked);
  ST_REQUIRE(!stats->artifact.empty());
  ST_CHECK(st::fs::is_regular_file(stats->artifact));

  // ① 产物真能跑（链接期缺陷到这里才显形）
  ST_CHECK_EQ(run_artifact(stats->artifact, {}), 0);
  // ② 驱动方的完整契约参数也能跑（`--st-shots` 是其中最容易漏的一个）。
  //    注意分工：「`--st-shots` 被吸收且落到了 `screenshot_dir`」由 `app_cli_test.cpp` 钉
  //    （那需要读到 `CommonOptions`）；这里钉的是「带上它整条启动链路不报错退出」。
  ST_CHECK_EQ(
      run_artifact(stats->artifact,
                   {"--st-headless", "--st-control-port", "0", "--st-shots", root + "/shots"}),
      0);
}

/// `st test` 在**独立工程**上能跑：模板自带的那两条用例真能链上 `src/` 的实现。
///
/// ## 为何必须单独一条（而不是并进上面那条）
///
/// 上面那条只验“应用能构建并跑”。而测试二进制是**另一套源集合**：它要
/// ① 把工程的实现链进来，② 不能把 `main.cpp` 链进来（两份 `main`），
/// ③ 要能拿到工程的 `include_dirs`。这三件事任缺其一，现象都是链接失败，
/// 而错误信息（`undefined symbol` / `multiple definition of main`）
/// 完全不指向“清单/源集合怎么算的”。
///
/// 实测背景（2026-12-01）：dev-tools 工程只在 `targets.X.sources` 里写代码，
/// `st test` 因此报 `undefined symbol: ChunkPaster::load`——旧实现只读顶层 `sources`。
/// 这条用例把“模板工程 + 它自带的用例”整条链验住。
ST_TEST_WITH_TIMEOUT_SLOW(independent_project_runs_unit_tests, 120'000) {
  if (const char* disabled = std::getenv("ST_INTEGRATION_BUILD");
      disabled != nullptr && std::string_view(disabled) == "0") {
    ST_SKIP("[独立工程测试] ST_INTEGRATION_BUILD=0 → 跳过（真构建被显式关闭，非通过）");
    return;
  }
  const std::string framework = framework_root();
  if (framework.empty()) {
    ST_SKIP("[独立工程测试] 未提供 ST_TEST_FRAMEWORK_ROOT → 跳过（不猜仓库布局）");
    return;
  }
  if (!st::fs::is_regular_file(st::fs::join(framework, "st.pkg"))) {
    ST_SKIP(std::format("[独立工程测试] {} 下没有 st.pkg → 跳过", framework));
    return;
  }
  const std::string tool = st::fs::join(framework, "build/bin/st");
  if (!st::fs::is_regular_file(tool) && !st::fs::is_regular_file(tool + ".exe")) {
    ST_SKIP(std::format("[独立工程测试] 找不到 st 工具链（{}）→ 跳过", tool));
    return;
  }

  const std::string root = st::fs::join(
      st::fs::temp_dir(), std::format("st-integration-tests-{}", st::process::current_id()));
  (void)st::fs::remove_all(root);
  struct Cleanup {
    std::string path;
    ~Cleanup() { (void)st::fs::remove_all(path); }
  } cleanup_guard{root};

  // ① 用 `st init` 生成工程（**走真实模板**，而不是手写一份 st.pkg——
  //    手写的那份永远跟模板漂移，而模板才是用户实际拿到的东西）。
  const std::string executable = st::fs::is_regular_file(tool) ? tool : tool + ".exe";
  // ## 子进程的 cwd 必须显式指定（不靠继承）
  //
  // `st` 默认在**当前工作目录**找 `st.pkg`。测试进程的 cwd 是跑测试的地方
  // （本仓根），所以不传 cwd 时 `st test` 会去跑**框架自己**的用例——
  // 实测就是这个形状：断言拿到 9 条失败（框架的用例跑进了独立工程目录里）。
  st::process::Options child{};
  // 注意：此时 `root` **还不存在**（`st init` 的职责就是创建它）——
  // 把 cwd 指向它会让子进程启动失败（Windows 上报的是“目录名无效”，
  // 而错误文本是 GBK 乱码，很容易误判成“可执行文件没了”）。
  // 取它的**父目录**：存在、且不带任何工程语义（`st init` 不看 cwd，
  // 只看传入的路径）。
  child.cwd = st::fs::parent(root);
  st::log::out("[独立工程测试] st init {}（framework={}）\n", root, framework);
  const auto init_result =
      st::process::run(executable, {"init", root, "--framework=" + framework}, child);
  if (!init_result) {
    st::log::out("[独立工程测试] 无法执行 st init: {}\n", init_result.error().to_string());
    ST_CHECK(false);
    return;
  }
  if (init_result->exit_code != 0) {
    st::log::out("[独立工程测试] st init 失败: {}{}\n", init_result->stdout_text,
                 init_result->stderr_text);
    ST_CHECK_EQ(init_result->exit_code, 0);
    return;
  }
  ST_REQUIRE(st::fs::is_regular_file(st::fs::join(root, "st.pkg")));
  ST_REQUIRE(st::fs::is_regular_file(st::fs::join(root, "tests/greeting_test.cpp")));

  // ② 生成的清单必须能被解析（`st init` 曾把 Windows 路径里的反斜杠原样写进 JSON，
  //    生成一个**解析就失败**的工程；而它在 Linux 上永远复现不了）。
  auto manifest = st::pkg::Manifest::load(st::fs::join(root, "st.pkg"));
  if (!manifest) {
    st::log::out("[独立工程测试] 生成的清单无法解析: {}\n", manifest.error().to_string());
    ST_CHECK(false);
    return;
  }

  // ③ `st test` 真能跑起来：模板自带两条用例，必须**两条都过**。
  //    退出码非 0 = 有失败用例 / 构建失败 / 过滤未命中，脚本与 CI 直接靠它判。
  //
  //    cwd 此时改到 `root`：`st` 默认在**当前工作目录**找 `st.pkg`。
  //    实测两种错法都撞过：不传 cwd 时它去跑框架自己的用例（坏路径会报 9 条失败）；
  //    传父目录时它报“未找到 st.pkg”。
  child.cwd = root;
  const auto test_result = st::process::run(executable, {"test", "--no-self-rebuild"}, child);
  if (!test_result) {
    st::log::out("[独立工程测试] 无法执行 st test: {}\n", test_result.error().to_string());
    ST_CHECK(false);
    return;
  }
  if (test_result->exit_code != 0) {
    st::log::out("[独立工程测试] st test 输出:\n{}\n{}", test_result->stdout_text,
                 test_result->stderr_text);
  }
  ST_CHECK_EQ(test_result->exit_code, 0);
  // 两条都过才算真的“测到了”：只跑 0 条也能退 0（过滤未命中是 126，但空套件不是）。
  ST_CHECK(test_result->stdout_text.find("2 passed") != std::string::npos);
}
