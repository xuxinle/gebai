/// 可选依赖（`?` 前缀 / `"optional": true`）的**真实语义**。
///
/// ## 缺陷史（2026-12-04）
///
/// `DependencySpec::version_req` 的文档写着"前缀 `?` 表示可选依赖"，
/// 而实际上 **`?` 只在版本校验时被 trim 掉，不产生任何行为差异**：
///
/// ```cpp
/// // manifest.cpp 的 validate_version_req —— 旧版全部逻辑
/// if (!body.empty() && body.front() == '?') body = st::trim(body.substr(1));
/// ```
///
/// 求解器里倒是有一套完整的 optional 逻辑（`suppress_optional`/`all_optional`），
/// 但它没接到"拉取失败要不要跳过"上——所以一个**可选**依赖拉不到时，
/// 整个工程仍然编不过。那等于把"可选"变成了"必需"。
///
/// ## 这条用例钉什么
///
/// 1. 解析层：`?1.2.3` 与 `{"optional": true}` 两种写法都置 `optional`
/// 2. 求解层：只被可选需求指向的包，`ResolvedPackage::optional` 为真；
///    一旦也有必需需求指向它，就变假（"可选"是相对**全部需求**的，不是单条）

#include <string>
#include <vector>

#include "st/test/test.hpp"

#include "st/pkg/manifest.hpp"
#include "st/pkg/registry.hpp"

namespace {

auto parse_manifest(std::string_view text) -> st::Result<st::pkg::Manifest> {
  return st::pkg::Manifest::parse_json(st::Json::parse(text), "/tmp/deps_probe");
}

constexpr std::string_view kPathSource = R"("source": {"kind": "path", "location": "deps/x"})";

}  // namespace

ST_TEST(dependency_question_mark_prefix_marks_optional) {
  // `"name@?1.0"` 字符串形态
  const auto manifest = parse_manifest(R"({
    "name": "probe", "version": "0.1.0", "kind": "executable",
    "dependencies": [{"name": "ts", "version": "?1.0", "source": {"kind": "path", "location": "deps/ts"}}]
  })");
  ST_CHECK(manifest.has_value());
  if (!manifest) return;
  ST_CHECK_EQ(manifest->dependencies.size(), std::size_t{1});
  ST_CHECK(manifest->dependencies[0].optional);
  // **版本约束本身不能带 `?`**——它要被剥掉，否则 VersionReq::parse 会失败。
  ST_CHECK_EQ(manifest->dependencies[0].version_req, std::string("1.0"));
}

ST_TEST(dependency_optional_field_marks_optional) {
  // 对象形态的显式 `"optional": true`（与 `?` 前缀等价，但更好读）
  const auto manifest = parse_manifest(R"({
    "name": "probe", "version": "0.1.0", "kind": "executable",
    "dependencies": [{"name": "ts", "version": "1.0", "optional": true,
                      "source": {"kind": "path", "location": "deps/ts"}}]
  })");
  ST_CHECK(manifest.has_value());
  if (!manifest) return;
  ST_CHECK(manifest->dependencies[0].optional);
  ST_CHECK_EQ(manifest->dependencies[0].version_req, std::string("1.0"));
}

ST_TEST(dependency_without_marker_is_required) {
  // 反向验证：不写 `?` 也不是 optional —— 否则"可选"这个概念就没意义了。
  const auto manifest = parse_manifest(R"({
    "name": "probe", "version": "0.1.0", "kind": "executable",
    "dependencies": [{"name": "sqlite", "version": "1.0",
                      "source": {"kind": "path", "location": "deps/sqlite"}}]
  })");
  ST_CHECK(manifest.has_value());
  if (!manifest) return;
  ST_CHECK(!manifest->dependencies[0].optional);
}

ST_TEST(resolved_package_is_optional_only_when_no_required_demands_it) {
  // 「整个包是否可选」是**相对全部需求**的判定，不是单条依赖说了算。
  //
  // 场景：根依赖 `a`（必需）与 `b`（可选）都指向 `c`。
  // 因为 `a` 是必需的，`c` 就是必需的 —— `optional` 必须为假。
  // 反例（若只看"某条需求标了可?"）：`c` 会被当成可选，拉取失败时静默跳过，
  // 而真正需要的 `a → c` 链路断了却没人发现。
  using st::pkg::DependencyProvider;
  using st::pkg::ResolvedPackage;
  using st::pkg::SourceSpec;

  const auto source_of = [](std::string_view name) {
    SourceSpec spec;
    spec.kind = SourceSpec::Kind::Path;
    spec.location = std::string{"deps/"} + std::string{name};
    return spec;
  };

  const DependencyProvider provider = [&](const ResolvedPackage& package)
      -> st::Result<std::vector<st::pkg::DependencySpec>> {
    std::vector<st::pkg::DependencySpec> out;
    if (package.name == "root") {
      st::pkg::DependencySpec required;
      required.name = "a";
      required.version_req = "*";
      required.source = source_of("a");
      out.push_back(required);

      st::pkg::DependencySpec maybe;
      maybe.name = "b";
      maybe.version_req = "*";
      maybe.optional = true;
      maybe.source = source_of("b");
      out.push_back(maybe);
    } else if (package.name == "a" || package.name == "b") {
      st::pkg::DependencySpec shared;
      shared.name = "c";
      shared.version_req = "*";
      shared.source = source_of("c");
      out.push_back(shared);
    }
    return out;
  };

  st::pkg::DependencySpec root;
  root.name = "root";
  root.version_req = "*";
  root.source = source_of("root");

  // `Registry` 缺省构造 = 空索引（无远端包）；显式来源的依赖可解出合成版本。
  const auto graph = st::pkg::resolve({root}, st::pkg::Registry{}, provider);
  ST_CHECK(graph.has_value());
  if (!graph) return;

  const auto* c = graph->find("c");
  ST_CHECK(c != nullptr);
  if (c != nullptr) {
    // `a` 必有 ⇒ `c` 必有 ⇒ 不算可选。
    ST_CHECK(!c->optional);
  }
  const auto* b = graph->find("b");
  // `b` 只被可选需求指向 ⇒ 可选。
  if (b != nullptr) ST_CHECK(b->optional);
}
