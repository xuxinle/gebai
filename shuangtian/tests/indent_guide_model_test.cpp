// 缩进参考线模型：算法不变量（严格对齐 IDEA 语义）。
//
// 这些用例的价值：缩进线是**纯观感**的东西，画错了不会有任何断言报错，
// 只能靠肉眼在真实文件上发现——所以把「块范围」「线的列」「空行怎么办」
// 全变成可断言的数字。

#include <format>
#include <string>

#include "st/test/test.hpp"
#include "st/ui/text/indent_guide_model.hpp"
#include "st/ui/text/text_view.hpp"

namespace {

auto model_of(const std::string& source, std::uint32_t tab = 4) -> st::ui::IndentGuideModel {
  st::ui::TextView text;
  text.set_text(source);
  st::ui::IndentGuideModel model;
  model.rebuild(text, tab);
  return model;
}

/// 某行是否被 `level` 列的线覆盖。
auto covers(const st::ui::IndentGuideModel& model, std::size_t line, std::uint32_t level) -> bool {
  for (const auto& guide : model.guides()) {
    if (guide.indent_level == level && line >= guide.start_line && line < guide.end_line) {
      return true;
    }
  }
  return false;
}

auto dump(const st::ui::IndentGuideModel& model) -> std::string {
  std::string out;
  for (const auto& guide : model.guides()) {
    out += std::format("[L{}->L{} @{}] ", guide.start_line, guide.end_line, guide.indent_level);
  }
  return out;
}

}  // namespace

// **一个块一条线**，且线在「开括列 / 闭括列 / 块内最小缩进」三者最小处。
//
// 为何不是“每层一条”：那会把线推到块内部内容上
// （用户原话：「缩进线要和段开头对齐，不是和内容对齐」）。
//
// 为何 `class A {` 体**不出线**：它的块内最小缩进是 4，但闭括列是 0
//（`};` 顶格）——三者取最小得 0，而列 0 正是首字符位置。
// 旧实现在这种情况下就不画（线会压在字上）。
ST_TEST(indent_guide_one_line_per_block) {
  const auto model = model_of(
      "class A {\n"        // L0
      "    void f() {\n"   // L1 缩进 4
      "        int a;\n"   // L2 缩进 8
      "        int b;\n"   // L3 缩进 8
      "    }\n"            // L4 缩进 4
      "};\n");             // L5 缩进 0（`};` 顶格）

  ST_REQUIRE(!model.guides().empty());
  // 函数体 @4 一条；class 体因为闭括列 0 而取最小 0 → 不画
  if (model.guides().size() != 1) {
    ST_FAIL("应当只有函数体一条线，实际: " + dump(model));
  }
  ST_CHECK_EQ(model.guides()[0].indent_level, 4U);
  ST_CHECK(covers(model, 2, 4));
  ST_CHECK(covers(model, 3, 4));
  // **不能**在列 8 出现线（那会压在 `int a;` 的第一个字上）
  ST_CHECK(!covers(model, 2, 8));
  ST_CHECK(!covers(model, 3, 8));
}

// 嵌套：每层的块各自一条线，线在「三者取最小」处。
ST_TEST(indent_guide_nested_blocks) {
  const auto model = model_of(
      "void f() {\n"        // L0
      "    if (x) {\n"      // L1 缩进 4
      "        g();\n"      // L2 缩进 8
      "    }\n"             // L3 缩进 4
      "}\n");               // L4 缩进 0
  // if 块：开括列很大、闭括列 5（`    }` 的 `}` 在第5列）、块内最小缩进 8
  // → 三者最小 = 5 → 0 基 4，即 @4
  // 函数体块：闭括列 1（`}` 顶格）→ 最小 = 1 → 0 基 0，被过滤（顶格）
  if (model.guides().size() != 1) {
    ST_FAIL("应当只有 if 块一条线，实际: " + dump(model));
  }
  ST_CHECK(covers(model, 2, 4));   // if 块覆盖 `g();`
}

// 空行必须连续通过（线不能断）。
ST_TEST(indent_guide_passes_through_blank_lines) {
  const auto model = model_of(
      "class A {\n"       // L0 @0
      "    void f() {\n"  // L1 @4
      "        int a;\n"  // L2 @8
      "\n"                // L3 空行
      "\n"                // L4 空行
      "        int b;\n"  // L5 @8
      "    }\n"           // L6 @4
      "}\n");             // L7 @0
  // 空行的缩进按上下文推断为 8
  ST_CHECK_EQ(model.indent_of(3), 8U);
  ST_CHECK_EQ(model.indent_of(4), 8U);
  ST_CHECK(covers(model, 3, 4));
  ST_CHECK(covers(model, 4, 4));
}

// 收块 `}` 之前的空行：保持块内缩进（不被 `}` 拉低）。
ST_TEST(indent_guide_blank_before_close_brace_keeps_inner_indent) {
  const auto model = model_of(
      "class A {\n"        // L0 @0
      "    void f() {\n"   // L1 @4
      "        if (x) {\n" // L2 @8
      "            g();\n" // L3 @12
      "\n"                // L4 空行（后面是 `}`）
      "        }\n"       // L5 @8
      "    }\n"           // L6 @4
      "}\n");              // L7 @0
  ST_CHECK_EQ(model.indent_of(4), 12U);
}

// Tab 必须按制表位对齐（不是算 1 列）。
ST_TEST(indent_guide_tab_width_aligns_to_stops) {
  ST_CHECK_EQ(model_of("\t    int a;\n", 4).indent_of(0), 8U);
  ST_CHECK_EQ(model_of("\t    int a;\n", 2).indent_of(0), 6U);
}

// 顶格块（块内容无缩进）**不画线**（旧实现的 `column_min > 1` 过滤）。
//
// 理由：顶格块的线必然落在列 0 = 代码区左边界，而那里正是首字符的位置——
// 线会直接压在 `i` / `n` 上。且顶格块没有可标记的缩进留白，画了也帮不上读结构。
ST_TEST(indent_guide_top_level_block_has_no_line) {
  const auto model = model_of(
      "namespace foo {\n"   // L0
      "int a = 1;\n"        // L1 顶格
      "int b = 2;\n"        // L2 顶格
      "}\n");               // L3
  ST_CHECK(model.empty());
}

// 平铺文本无块。
ST_TEST(indent_guide_flat_text_has_no_guides) {
  ST_CHECK(model_of("a\nb\nc\n").empty());
}

// 当前作用域：取**最内层**（缩进最深）那块。
ST_TEST(indent_guide_deepest_at_line) {
  const auto model = model_of(
      "class A {\n"         // L0 @0
      "    void f() {\n"    // L1 @4
      "        if (x) {\n"  // L2 @8
      "            g();\n"  // L3 @12
      "        }\n"         // L4 @8
      "    }\n"            // L5 @4
      "}\n");               // L6 @0
  // L3 同时属于 @4 与 @8 两个块 → 取最内层 @8
  const auto* deep = model.deepest_guide_at(3);
  ST_REQUIRE(deep != nullptr);
  ST_CHECK_EQ(deep->indent_level, 8U);
}

// 单行块（`{` 与 `}` 同行或紧邻）不应产生线。
ST_TEST(indent_guide_single_line_block_has_no_line) {
  const auto model = model_of("void f() {\n}\n");
  ST_CHECK(model.empty());
}

// 字符串/注释里的花括号不能被当成块（轻量扫描必须跳过它们）。
ST_TEST(indent_guide_ignores_braces_in_strings_and_comments) {
  const auto model = model_of(
      "class A {\n"
      "    const char* s = \"{ not a block }\";\n"
      "    // } 注释里的括号也不算\n"
      "    int a = 1;\n"
      "}\n");
  // 字符串/注释里的花括号不得凭空造块。
  // 这个例子中 class 体因闭括列 0 → 取最小 0 → 不画（旧算法设计），
  // 所以正确结果是 **0 个块**——关键是“不得因为字符串/注释里的花括号而多出块”。
  if (model.guides().size() > 1) {
    ST_FAIL("字符串/注释里的括号造出了多余块: " + dump(model));
  }
  // 数字符串/注释里的假块：它们会落在 L1/L2 这两行
  for (const auto& guide : model.guides()) {
    ST_CHECK(guide.start_line != 1 && guide.start_line != 2);
  }
}
