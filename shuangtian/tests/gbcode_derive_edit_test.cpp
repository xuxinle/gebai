/// `SyntaxRefresher` 的**增量**契约：编辑区间推导必须正确。
///
/// ## 为什么单独钉这一条
///
/// `syntax_refresher_*` 那组用例证明的是「节流生效」（合并 + 停手后产出）。
/// 但增量解析的**正确性**取决于一个不那么显眼的前提：**推导出的编辑区间要对**。
///
/// 推导错的后果非常难查——`ts_tree_edit` 对违反不变量的编辑"可能产生无意义的
/// 结果"（tree-sitter `api.h` 原话）。树看着正常、节点还在，但范围偏了，
/// 于是**着色位置整体错位**，而没有任何报错。
///
/// 所以这里不依赖 tree-sitter（测试构建默认看不到 `deps/`），
/// 只钉**纯函数** `derive_edit`：它是整条增量链路上唯一由我们自己写的部分。
///
/// ## 三种编辑形态都覆盖
///
/// 纯插入（`old_end == start`）、纯删除（`new_end == start`）、替换（两者都动）。
/// 这三种之外还有"多处同时改"——那种情况下公共前后缀法会退化成一个**大区间**
/// （把中间全算作改动）。那是**正确但保守**的：tree-sitter 会重解那一大段，
/// 结果仍然对。这一条也要钉住，免得以后有人"优化"成会出错的版本。

#include <string>
#include <utility>
#include <vector>

#include "st/test/test.hpp"

#include "apps/gbcode/syntax_boost.hpp"

namespace {

/// 把 `derive_edit` 的结果应用到旧文本上，看能否重建新文本。
///
/// 这是编辑区间的**定义式校验**：一个正确的 edit 必须满足
/// `old[0,start) + new[start,new_end) + old[old_end,end) == new`。
/// 比逐字段断言强——它同时约束了三个偏移的**一致性**。
auto apply_edit(std::string_view old_text, std::string_view new_text,
                const gbcode::DerivedEdit& edit) -> std::string {
  std::string rebuilt;
  rebuilt.append(old_text.substr(0, edit.start));
  rebuilt.append(new_text.substr(edit.start, edit.new_end - edit.start));
  rebuilt.append(old_text.substr(edit.old_end));
  return rebuilt;
}

/// 校验一对文本：推导出的 edit 必须能重建新文本，且满足 tree-sitter 的不变量。
auto check_pair(std::string_view old_text, std::string_view new_text) -> void {
  const auto edit = gbcode::derive_edit(old_text, new_text);

  // tree-sitter `api.h` 的硬前置条件：
  //   `start_byte <= old_end_byte` 且 `start_byte <= new_end_byte`
  ST_CHECK(edit.start <= edit.old_end);
  ST_CHECK(edit.start <= edit.new_end);

  // 定义式校验：能重建 = 三个偏移互相自洽。
  ST_CHECK(apply_edit(old_text, new_text, edit) == new_text);
}

}  // namespace

ST_TEST(derive_edit_pure_insertion) {
  // 真正的纯插入：旧文本是新文本的**子序列**（一个字节都没被替换）。
  // 反差例子：`"return 0"` → `"return 42"` 不是纯插入——公共后缀 `";\n}\n"`
  // 会被匹配上，于是中间段是 `"0"` → `"42"`，那是**替换**。
  const std::string before = "int x;\n";
  const std::string after = "int x = 1;\n";
  const auto edit = gbcode::derive_edit(before, after);

  // 纯插入：旧终点 == 起点。
  ST_CHECK(edit.old_end == edit.start);
  ST_CHECK(edit.new_end > edit.start);
  check_pair(before, after);
}

ST_TEST(derive_edit_pure_deletion) {
  const std::string before = "int x = 1;\n";
  const std::string after = "int x;\n";
  const auto edit = gbcode::derive_edit(before, after);

  // 纯删除：新终点 == 起点。
  ST_CHECK(edit.new_end == edit.start);
  ST_CHECK(edit.old_end > edit.start);
  check_pair(before, after);
}

ST_TEST(derive_edit_replacement) {
  // 替换：两段长度不同，起点处既有删又有插。
  const std::string before = "const char* s = \"hello\";\n";
  const std::string after = "const char* s = \"goodbye world\";\n";
  check_pair(before, after);

  const auto edit = gbcode::derive_edit(before, after);
  ST_CHECK(edit.old_end > edit.start);   // 删了东西
  ST_CHECK(edit.new_end > edit.start);   // 也插了东西
}

ST_TEST(derive_edit_common_prefix_and_suffix_are_preserved) {
  // 前后缀都被正确排除：只在中间那段上做文章。
  const std::string before = "AAAAmiddleCCCC";
  const std::string after = "AAAAchangedCCCC";
  const auto edit = gbcode::derive_edit(before, after);

  // 起点必须落在 AAAA 之后（前缀 4 字节）。
  ST_CHECK(edit.start == 4);
  check_pair(before, after);
}

ST_TEST(derive_edit_multiple_edits_degrades_to_one_big_region) {
  // 两处远隔的改动：公共前后缀法会把中间整段算作改动。
  //
  // 这**不是错误**——它是"正确但保守"的结果：tree-sitter 会重解这一大段，
  // 得到的树仍然正确，只是比"精确两处"慢一点。
  // 这条用例存在的意义：把它钉成**已知行为**，免得以后有人为了"优化"
  // 而改成会算错的版本（比如只取第一处差异就返回）。
  const std::string before = "AAA111BBB222CCC";
  const std::string after = "AAAxxxBBBxxxCCC";
  const auto edit = gbcode::derive_edit(before, after);

  ST_CHECK(edit.start == 3);                 // 第一处改动前
  ST_CHECK(edit.old_end >= before.size() - 3);  // 覆盖到第���处改动之后
  check_pair(before, after);
}

ST_TEST(derive_edit_identical_texts_yield_empty_edit) {
  // 两份完全相同的文本：空的编辑（不删不插）。
  // 调用方不应在这种情况下调增量解析，但推导本身必须自洽。
  const std::string same = "void f() {}\n";
  const auto edit = gbcode::derive_edit(same, same);

  ST_CHECK(edit.start == same.size());
  ST_CHECK(edit.old_end == same.size());
  ST_CHECK(edit.new_end == same.size());
  check_pair(same, same);
}

ST_TEST(derive_edit_handles_empty_sides) {
  // 从空文本长出内容（打开一个空文件后开始键入）。
  check_pair("", "int x = 1;\n");
  // 从有内容清空。
  check_pair("int x = 1;\n", "");
  // 两边都空。
  check_pair("", "");
}

ST_TEST(derive_edit_is_byte_based_not_codepoint_based) {
  // 中文/UTF-8：字节偏移必须按**字节**算，不能按字符算。
  // 按字符算的话，tree-sitter 拿到的 start_byte 会偏小，于是切在
  // 多字节字符中间——树会解出乱码般的结构。
  const std::string before = "// 中文注释\nint x = 1;\n";
  const std::string after = "// 中文注释改过了\nint x = 1;\n";
  check_pair(before, after);

  // 插入点必须在多字节序列之后，不能落在某个汉字的字节中间。
  const auto edit = gbcode::derive_edit(before, after);
  // "// " 是 3 字节，"中文注释" 是 4 个字共 12 字节 → 起点应 >= 3 且是 3 的倍数附近，
  // 但确切值不重要；重要的是它前面那段能整除一个完整字符的字节数。
  ST_CHECK(edit.start >= 3);
  ST_CHECK(apply_edit(before, after, edit) == after);
}
