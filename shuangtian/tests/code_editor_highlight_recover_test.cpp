/// 切语言回来后，**每行 token 必须真的带类别**（不是空 token + 满进度）。
///
/// ## 缺陷形态（用户报「切了标签后语法高亮全没了」，2026-12-04）
///
/// 画面整篇一片 plain（`#pragma once` 不是橙色、注释不是灰色），而属性面
/// `language = cpp`、`highlight_progress = 13/13` 全部"正常"。
///
/// 根因在 `mark_highlight_dirty()`：
///
/// ```cpp
/// const bool full = token_full_dirty_;   // ← 读**进来之前**的值
/// if (full) token_full_dirty_ = true;    // ← 之前是 false 就永远保持 false
/// ```
///
/// `set_language()` / `set_text()` 进来时 `token_full_dirty_` 通常是 false，
/// 于是 `full` 恒为假 ⇒ 既不置全量、也只标脏一行 ⇒ 后续 `rebuild_tokens`
/// 判成**增量**，只重扫 `dirty_from_byte_` 那一小段，**其余行的 token 保持空**。
///
/// ## 为什么不能只看 `highlight_progress`
///
/// 它是"已扫到第几行"的推进量，**空 token 也计入**——所以全篇空 token 时它照样
/// 报满。第一版用例正是踩了这个坑：写完后做逆向验证，回退缺陷代码**仍然全绿**。
/// 下面改为**逐行核对 token 是否非空**。
///
/// ## 判据
///
/// 切 `plain` → 切回 `cpp` 后，**每一行都必须重新带上 token**
/// （`app_icon.hpp` 那类文件：除空行外行行有结构）。

#include <string>

#include "st/test/test.hpp"
#include "st/text/text.hpp"
#include "st/ui/components/code_editor.hpp"

namespace {

using st::ui::CodeEditor;

/// 12 行、除第 2 行外每行都有语法结构的 C++ 片段（模拟用户复现用的 `app_icon.hpp`）。
auto sample_text() -> std::string {
  return "#pragma once\n"
         "\n"
         "/// @deprecated 已提升为公开头。\n"
         "///\n"
         "// 保留这个转发头。\n"
         "//   换成 st/app/icon.hpp。\n"
         "///\n"
         "/// 为何当初放在这里。\n"
         "/// 直到写独立工程时才发现。\n"
         "/// （uint8_t vs char），\n"
         "/// 而外部工程根本 include 不到相对路径。\n"
         "#include \"st/app/icon.hpp\"\n";
}

}  // namespace

ST_TEST(code_editor_language_switch_restores_tokens_not_just_progress) {
  CodeEditor editor;
  editor.set_text(sample_text());
  editor.set_language("cpp");
  editor.rebuild_line_geometry_for_test();

  // 基线：11 个非空行应当都有 token（第 2 行是空行）。
  const std::size_t before = editor.token_line_count_for_test();
  ST_CHECK(before >= 10U);

  // 切去无词法语言（模拟切到 .txt 标签）：所有 token 被清空。
  editor.set_language("plain");
  editor.rebuild_line_geometry_for_test();
  ST_CHECK_EQ(editor.token_line_count_for_test(), std::size_t{0});

  // **切回 cpp**：token 必须全部回来。
  // 旧实现（`const bool full = token_full_dirty_;`）在这里只补了一小段，
  // 其余行永远为空 —— 而 `highlight_progress` 照样报满（所以它拦不住）。
  editor.set_language("cpp");
  editor.rebuild_line_geometry_for_test();
  ST_CHECK_EQ(editor.token_line_count_for_test(), before);
}
