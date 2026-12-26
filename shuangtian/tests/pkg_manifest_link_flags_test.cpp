/// 目标级链接标志（`TargetSpec::link_flags`）的清单语义测试。
///
/// 为什么单开一份：这个字段有两个「静默错」的方向（都已在别处踩过同类的坑）——
/// ① **读不到**：解析漏了 → wasm 的 `-mexec-model=reactor` 永远传不到链接器，
///    产物就没有导出函数（`WebAssembly.Module.exports` 里找不到 `st_render_card`）；
/// ② **往返丢失**：`Manifest::write` 不写回 → `st add` 类工具重写清单后字段没了。
/// 两条都不是“报错”，而是“下次构建莫名其妙不对”，所以用测试钉住。

#include <optional>
#include <string>

#include "st/core/json.hpp"
#include "st/pkg/manifest.hpp"
#include "st/test/test.hpp"

namespace {

using st::pkg::Manifest;

/// 解析清单文本（`json_parse` 失败时返回 nullopt，供用例断言）。
[[nodiscard]] auto parse_manifest(const std::string& text) -> std::optional<Manifest> {
  const auto json = st::json_parse(text);
  if (!json) return std::nullopt;
  const auto manifest = Manifest::parse_json(*json, "/probe");
  if (!manifest) return std::nullopt;
  return *manifest;
}

/// 最小清单文本；`wasm_abi` 目标带 `link_flags`。
[[nodiscard]] auto manifest_text() -> std::string {
  return R"({
  "name": "probe",
  "version": "0.1.0",
  "kind": "executable",
  "targets": {
    "wasm_abi": {
      "kind": "executable",
      "sources": ["tools/a.cpp"],
      "link_flags": ["-mexec-model=reactor", "-Wl,--export-dynamic"]
    }
  }
})";
}

/// 不带 `link_flags` 的清单文本。
[[nodiscard]] auto plain_manifest_text() -> std::string {
  return R"({
  "name": "probe",
  "version": "0.1.0",
  "kind": "executable",
  "targets": {
    "app": { "kind": "executable", "sources": ["tools/a.cpp"] }
  }
})";
}

}  // namespace

ST_TEST(pkg_manifest_parses_target_link_flags) {
  const auto parsed = parse_manifest(manifest_text());
  ST_REQUIRE(parsed.has_value());
  const auto* target = parsed->find_target("wasm_abi");
  ST_REQUIRE(target != nullptr);
  // 顺序必须保持（链接器参数是有序的）
  ST_CHECK(target->link_flags.size() == 2);
  ST_CHECK(target->link_flags[0] == "-mexec-model=reactor");
  ST_CHECK(target->link_flags[1] == "-Wl,--export-dynamic");
}

ST_TEST(pkg_manifest_target_without_link_flags_stays_empty) {
  // 没写就空——空是「不追加链接标志」的判据；回填默认值会污染所有既有目标。
  const auto parsed = parse_manifest(plain_manifest_text());
  ST_REQUIRE(parsed.has_value());
  const auto* target = parsed->find_target("app");
  ST_REQUIRE(target != nullptr);
  ST_CHECK(target->link_flags.empty());
}

ST_TEST(pkg_manifest_link_flags_survives_round_trip) {
  // 序列化往返：`to_json` → `parse_json` 之后必须还在（否则重写清单就丢字段）。
  const auto parsed = parse_manifest(manifest_text());
  ST_REQUIRE(parsed.has_value());
  const auto reparsed = Manifest::parse_json(parsed->to_json(), "/probe");
  ST_REQUIRE(reparsed.has_value());
  const auto* target = reparsed->find_target("wasm_abi");
  ST_REQUIRE(target != nullptr);
  ST_CHECK(target->link_flags.size() == 2);
  ST_CHECK(target->link_flags[0] == "-mexec-model=reactor");
}
