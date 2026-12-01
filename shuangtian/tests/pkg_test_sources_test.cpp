/// `collect_test_library_sources`：测试二进制该链接哪些**工程自己的**源。
///
/// ## 守的是什么（每一条都对应一次真实失败）
///
/// | 不变量 | 腐烂形态 |
/// |---|---|
/// | **目标级** sources 在顶层为空时生效 | 独立工程的 `st test` 报一堆 `undefined symbol`，指不到真因 |
/// | 顶层非空时**不**合并目标级 | 框架自己的测试二进制把全部应用/探针编进去（实测 23 单元编译失败 + 两份 main） |
/// | 顶层 sources 仍生效 | 框架自己（以及惯用顶层清单的工程）退化 |
/// | 两边重叠只算一次 | 同一 `.cpp` 编两遍 → `multiple definition` |
/// | 排除 `main.cpp` | 与 runner 的 `main` 撞 → `multiple definition of main` |
/// | 排除 `src/test/` 与 `tools/` | 框架自己的测试/工具被打进应用的测试二进制 |
///
/// ## 为何必须有一条能脱离真构建的用例
///
/// 这条规则的失效**只在链接期**显形，而链接失败的错误信息（`undefined symbol`）
/// 完全不指向“st.pkg 少了目标级 sources”。没有这条用例，它只能靠几分钟的
/// `independent_project_*` 集成用例偶然覆盖到——而那条用例的清单恰好写了顶层
/// 以外的形态（`"sources": []` + 目标级），所以它当年没暴露出来。

#include <fstream>
#include <format>
#include <string>
#include <vector>

#include "st/core/fs.hpp"
#include "st/core/process.hpp"
#include "st/pkg/build.hpp"
#include "st/pkg/manifest.hpp"
#include "st/test/test.hpp"

namespace {

/// 在临时目录里造一个工程骨架并返回其 `st.pkg` 内容对应的清单。
///
/// 为何要真写文件：`source_files()` / `expand_glob` 是**按磁盘现状**展开的，
/// 用假路径拿不到任何东西——那样测出来的只是“函数没崩”，而不是“选中了哪些源”。
struct Fixture {
  std::string root{};
  explicit Fixture(const std::string& tag) {
    root = st::fs::join(st::fs::temp_dir(), std::format("st-test-sources-{}-{}",
                                                       st::process::current_id(), tag));
    (void)st::fs::remove_all(root);
    (void)st::fs::create_directories(root);
  }
  ~Fixture() { (void)st::fs::remove_all(root); }
  Fixture(const Fixture&) = delete;
  auto operator=(const Fixture&) -> Fixture& = delete;

  /// 写一个文件（自动建父目录）。
  void write(const std::string& relative, const std::string& body = "// x\n") {
    const std::string path = st::fs::join(root, relative);
    (void)st::fs::ensure_parent(path);
    std::ofstream out(path, std::ios::binary);
    out << body;
  }
  void manifest(const std::string& body) {
    std::ofstream out(st::fs::join(root, "st.pkg"), std::ios::binary);
    out << body;
  }
  [[nodiscard]] auto load() const -> st::pkg::Manifest {
    auto loaded = st::pkg::Manifest::load(st::fs::join(root, "st.pkg"));
    if (!loaded.has_value()) return {};   // 调用方后续断言：真错在用例里显形
    return *loaded;
  }
};

/// 结果里是否含某个文件名（只看末段：临时目录前缀每次不同，比绝对路径会假红）。
[[nodiscard]] auto contains_leaf(const std::vector<std::string>& paths, std::string_view leaf)
    -> bool {
  for (const auto& each : paths) {
    if (st::fs::file_name(each) == leaf) return true;
  }
  return false;
}

/// 某个文件名出现了几次（去重断言用）。
[[nodiscard]] auto count_leaf(const std::vector<std::string>& paths, std::string_view leaf)
    -> std::size_t {
  std::size_t n = 0;
  for (const auto& each : paths) {
    if (st::fs::file_name(each) == leaf) ++n;
  }
  return n;
}

}  // namespace

ST_TEST(test_sources_include_target_level_sources) {
  // ★ 2026-12-01 修的那条缺口：顶层 `sources` 留空、代码写在目标里。
  // 这就是 `st init` 生成的默认形态，也是 dev-tools 的形态。
  Fixture fixture("target-level");
  fixture.write("src/impl.cpp");
  fixture.write("src/main.cpp");
  fixture.manifest(R"({
    "name": "app", "kind": "executable",
    "sources": [],
    "targets": { "app": { "kind": "executable", "sources": ["src/*.cpp"] } }
  })");
  const auto sources = st::pkg::collect_test_library_sources(fixture.load());
  ST_CHECK(contains_leaf(sources, "impl.cpp"));      // ← 旧实现这里会缺
  ST_CHECK(!contains_leaf(sources, "main.cpp"));     // 与 runner 的 main 冲突
}

ST_TEST(test_sources_target_level_only_when_top_level_is_empty) {
  // 顶层非空时**不**合并目标级：框架自己的清单两侧都写（顶层=库、目标级=应用/工具），
  // 合并的后果是测试二进制把全部应用与探针都编进去（实测 23 个单元编译失败、两份 main）。
  Fixture fixture("top-wins");
  fixture.write("src/lib.cpp");
  fixture.write("tools/probe.cpp");
  fixture.manifest(R"({
    "name": "app", "kind": "executable",
    "sources": ["src/*.cpp"],
    "targets": { "probe": { "kind": "executable", "sources": ["tools/*.cpp"] } }
  })");
  const auto sources = st::pkg::collect_test_library_sources(fixture.load());
  ST_CHECK(contains_leaf(sources, "lib.cpp"));
  ST_CHECK(!contains_leaf(sources, "probe.cpp"));   // 目标级没被合并
}

ST_TEST(test_sources_still_include_top_level_sources) {
  // 框架自己就靠顶层这一层；不能因为支持目标级就把顶层丢了。
  Fixture fixture("top-level");
  fixture.write("src/top.cpp");
  fixture.write("src/app_main.cpp");
  fixture.manifest(R"({
    "name": "app", "kind": "executable",
    "sources": ["src/*.cpp"],
    "targets": {}
  })");
  const auto sources = st::pkg::collect_test_library_sources(fixture.load());
  ST_CHECK(contains_leaf(sources, "top.cpp"));
  ST_CHECK(contains_leaf(sources, "app_main.cpp"));   // 只有严格叫 main.cpp 的才排除
}

ST_TEST(test_sources_deduplicate_overlap) {
  // 顶层与目标级同时命中同一个文件时（顶层空的那类工程也可能多个目标重叠）：
  // 只出现一次。出现两次的后果是 `multiple definition`。
  Fixture fixture("dedupe");
  fixture.write("src/shared.cpp");
  fixture.manifest(R"({
    "name": "app", "kind": "executable",
    "sources": [],
    "targets": {
      "a": { "kind": "executable", "sources": ["src/shared.cpp"] },
      "b": { "kind": "library", "sources": ["src/*.cpp"] }
    }
  })");
  const auto sources = st::pkg::collect_test_library_sources(fixture.load());
  ST_CHECK_EQ(count_leaf(sources, "shared.cpp"), 1U);
}

ST_TEST(test_sources_exclude_framework_test_and_tools) {
  // `src/test/` 与 `tools/` 是框架自己的东西：打进应用的测试二进制会让
  // “应用测试”跑进框架的用例（于是 `st test` 的输出里混着几百条不相干的断言）。
  Fixture fixture("exclusions");
  fixture.write("src/impl.cpp");
  fixture.write("src/test/runner.cpp");
  fixture.write("tools/probe.cpp");
  fixture.manifest(R"({
    "name": "app", "kind": "executable",
    "sources": ["src/**/*.cpp", "tools/*.cpp"],
    "targets": {}
  })");
  const auto sources = st::pkg::collect_test_library_sources(fixture.load());
  ST_CHECK(contains_leaf(sources, "impl.cpp"));
  ST_CHECK(!contains_leaf(sources, "runner.cpp"));   // src/test/
  ST_CHECK(!contains_leaf(sources, "probe.cpp"));    // tools/
}

ST_TEST(test_sources_skip_non_code_targets) {
  // `kind: group` / `shader` 之类的目标不该把它们的 sources 拖进来
  // （group 的 `sources` 语义是“构建顺序”，不是“要链接的代码”）。
  Fixture fixture("kinds");
  fixture.write("src/impl.cpp");
  fixture.write("apps/member.cpp");
  fixture.manifest(R"({
    "name": "app", "kind": "executable",
    "sources": [],
    "targets": {
      "app": { "kind": "executable", "sources": ["src/*.cpp"] },
      "all": { "kind": "group", "libraries": ["app"], "sources": ["apps/*.cpp"] }
    }
  })");
  const auto sources = st::pkg::collect_test_library_sources(fixture.load());
  ST_CHECK(contains_leaf(sources, "impl.cpp"));
  ST_CHECK(!contains_leaf(sources, "member.cpp"));
}

ST_TEST(test_sources_empty_manifest_yields_empty) {
  // 没有源就没有源：不能凭空造出条目（否则空工程会莫名链接失败）。
  Fixture fixture("empty");
  fixture.write("only-here-to-keep-dir");
  fixture.manifest(R"({ "name": "app", "kind": "executable", "sources": [], "targets": {} })");
  const auto sources = st::pkg::collect_test_library_sources(fixture.load());
  ST_CHECK(sources.empty());
}
