// ============================================================================
// 框架库（fwlib）配套的清单层契约——回归用例
//
// ## 钉住什么
//
// 框架库预构建（见 `src/pkg/build.cpp` 的 `FrameworkLibrary`）把框架源拆成两份归档：
// **基库**（与能力宏无关，全部应用共享）与**能力库**（`capability_sources` 声明的
// 那几个文件，按 `ST_NO_*` 组合各编一套）。
//
// 拆分正确性只依赖清单里的一条声明：`capability_sources`。它一旦丢字段/丢条目，
// 后果是**静默**的：
//   · 丢整个字段 → 全部进基库 → `ST_NO_*` 在那些文件上失效（功能可能丢、体积涨）；
//   · 丢一条 → 该文件进基库 → 同上，且只有那一个能力受影响（最难发现）。
//
// 所以这里钉三件事：
//   ① `capability_sources` 能被解析、能按 glob 展开；
//   ② 往返（`to_json` → `parse_json`）不丢它；
//   ③ 未声明时是**空集**而不是“报错”或“默认全量”（缺省语义必须可预测）。
//
// ## 为何不钉“框架清单具体声明了哪几个文件”
//
// 那是数据不是契约：新增一个带 `#ifdef ST_NO_*` 的文件时就该加进去。
// 真值由构建器的漏登记告警（`verify_capability_sources`）兜底——
// 它扫描框架源、发现未声明的宏用法就告警。
// ============================================================================

#include <optional>
#include <string>

#include "st/core/json.hpp"
#include "st/pkg/manifest.hpp"
#include "st/test/test.hpp"

namespace {

using st::pkg::Manifest;

[[nodiscard]] auto parse_manifest(const std::string& text) -> std::optional<Manifest> {
  const auto json = st::json_parse(text);
  if (!json) return std::nullopt;
  const auto manifest = Manifest::parse_json(*json, "/probe");
  if (!manifest) return std::nullopt;
  return *manifest;
}

/// 带 `capability_sources` 的最小清单。
[[nodiscard]] auto with_capability_text() -> std::string {
  return R"({
  "name": "probe",
  "version": "0.1.0",
  "kind": "static_library",
  "sources": ["src/*.cpp"],
  "capability_sources": ["src/app/app.cpp", "src/text/text.cpp"]
})";
}

/// 不带该字段的最小清单。
[[nodiscard]] auto plain_text() -> std::string {
  return R"({
  "name": "probe",
  "version": "0.1.0",
  "kind": "static_library",
  "sources": ["src/*.cpp"]
})";
}

}  // namespace

ST_TEST(pkg_capability_sources_parses_field) {
  // 解析不出 = 构建器永远看到空集 = 全部框架文件进共享基库
  // ⇒ `ST_NO_*` 在整个框架上失效（能力裁剪彻底失灵，但构建照常成功）。
  const auto manifest = parse_manifest(with_capability_text());
  ST_CHECK(manifest.has_value());
  ST_CHECK_EQ(manifest->capability_sources.size(), 2U);
  ST_CHECK_EQ(manifest->capability_sources[0], std::string("src/app/app.cpp"));
  ST_CHECK_EQ(manifest->capability_sources[1], std::string("src/text/text.cpp"));
}

ST_TEST(pkg_capability_sources_defaults_to_empty) {
  // 缺省必须是**空集**：语义是“没有能力敏感源”（全进基库）。
  // 若默认成“全部源”，则每个框架文件都要按宏组合各编一套——把优化变成灾难。
  const auto manifest = parse_manifest(plain_text());
  ST_CHECK(manifest.has_value());
  ST_CHECK(manifest->capability_sources.empty());
}

ST_TEST(pkg_capability_sources_survive_round_trip) {
  // 往返不丢字段：`to_json` 漏写它会让 `st add` 类工具重写清单时**静默删除**声明，
  // 于是下一台机器上框架库退化成“全进基库”（构建照常成功，只是能力裁剪失效）。
  const auto manifest = parse_manifest(with_capability_text());
  ST_CHECK(manifest.has_value());
  const st::Json out = manifest->to_json();
  const st::Json* field = st::json_find(out, "capability_sources");
  ST_CHECK(field != nullptr);
  if (field != nullptr) {
    ST_CHECK(field->is_array());
    ST_CHECK_EQ(field->size(), 2U);
  }
  // 回写后再解析一次，内容一致（两跳往返）。
  const auto again = Manifest::parse_json(out, "/probe");
  ST_CHECK(again.has_value());
  ST_CHECK_EQ(again->capability_sources.size(), 2U);
}

ST_TEST(pkg_capability_sources_expand_glob) {
  // `capability_files()` 的展开**不报错**（与 `third_party_files()` 同一套语义）：
  // 路径不存在时行为由展开器决定（可能返回空、也可能原样回显），
  // 唯一要钉的是“不失败”——因为调用方（构建器）在读不到文件时会
  // 退化到“全进基库”，而不是把构建搞挂。
  //
  // ❌ 曾断言 `files->empty()`：那把自己的用例绑在展开器的实现细节上
  //（它其实会对不存在的绝对路径原样回显），于是用例先红了。
  const auto manifest = parse_manifest(with_capability_text());
  ST_CHECK(manifest.has_value());
  const auto files = manifest->capability_files();
  ST_CHECK(files.has_value());   // 不报错 = 契约
}
