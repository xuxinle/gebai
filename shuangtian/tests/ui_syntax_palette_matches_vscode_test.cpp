/// 语法色板 ↔ VSCode「2026 Light / 2026 Dark」的**逐项对照**。
///
/// ## 为什么要这条用例（两次真实事故）
///
/// ① 声称对齐 2026，值却是估的——keyword 写成了深蓝，而 2026 的 `keyword`
///    那一条是红的，编辑器里所有关键字都错色。
/// ② 只读 `2026-light.json` **单文件**，把它里面 `keyword → #CF222E` 当成
///    C++ 关键字的色。实际 C++ 的 `#include` 打的是
///    `keyword.control.directive.include.cpp`，在**完整 include 链**里命中的是
///    `2026-light.json` 里 `keyword.control` 那条 `#0550AE`。
///    症状：`#include` / `namespace` / `class` / `public:` 全部是红的，
///    而 VSCode 里它们是蓝的——用户一眼就看出来了。
///
/// 两次的根因是同一个：**没有按 VSCode 的真实求值语义算**。所以这里把
/// "真实作用域 → 生效值"整张表钉死，任何一格偏了都会红。
///
/// ## 表里的值怎么来的（可复核）
///
/// 权威源是 VSCode **安装目录**里的那份（不是别处拷来的副本）：
///
/// ```text
/// <VSCode>/resources/app/extensions/theme-defaults/themes/2026-{light,dark}.json
/// 链：2026-* → *_modern → *_plus → *_vs（colors 按键覆盖、tokenColors 按序累加）
/// ```
///
/// 再用 TextMate 的匹配语义求值：规则的 scope 是**前缀**匹配
/// （`keyword` 命中 `keyword.control.directive.include.cpp`），同 scope 命中多条时
/// 取 specificity 最高的一条（段数优先、同类取更长）。
/// 表里每一项的"命中规则"列就是那条胜出的规则，可据此回溯。
///
/// 这份表不是手抄的：它是 `tools/vscode_theme_truth.py` 的输出，
/// 那个脚本直接读安装目录的主题链并求值。

#include "st/test/test.hpp"
#include "st/core/log.hpp"
#include "st/ui/style/theme.hpp"

#include <array>
#include <string_view>

namespace {

using st::ui::Theme;
using st::ui::ThemeMode;

/// 一行对照：字段名、真实 VSCode scope、亮色生效值、暗色生效值、命中规则（供回溯）。
struct Row {
  std::string_view field;
  std::string_view scope;
  std::uint32_t light;
  std::uint32_t dark;
  std::string_view source;
};

/// 逐项对照表（值 = `tools/vscode_theme_truth.py` 的输出）。
///
/// 顺序按"编辑里最常见"排：正文/关键字/类型/字符串/数字/注释先，标点与语义色后。
constexpr Row kRows[] = {
    // 正文默认色：**不是** `colors.foreground`
    // （2026 的 `variable.other` 有自己的值，比 foreground 略深/略浅）。
    {"plain", "variable.other.cpp", 0x1F2328FFU, 0xC9D1D9FFU, "2026: variable.other"},
    // 关键字族：`keyword.control.directive.include` 与 `storage.type.class` 都落这里。
    {"keyword", "keyword.control.directive.include.cpp", 0x0550AEFFU, 0x569CD6FFU,
     "2026: keyword.control"},
    {"keyword", "storage.type.class.cpp", 0x0550AEFFU, 0x569CD6FFU, "2026: storage.type"},
    {"keyword", "keyword.other.namespace.cpp", 0x0550AEFFU, 0x569CD6FFU, "2026: keyword"},
    {"keyword", "storage.type.modifier.access.control.cpp", 0x0550AEFFU, 0x569CD6FFU,
     "2026: storage.type"},
    // 预处理指令本身（`#include` / `#define`）与关键字同色——这是 VSCode 的实际观感。
    {"preprocessor", "keyword.control.directive.define.cpp", 0x0550AEFFU, 0x569CD6FFU,
     "2026: keyword.control"},
    // 类型名走 dark_plus / light_plus 的 `entity.name.type`（不是 2026 的 `entity.name`）。
    {"type", "entity.name.type.cpp", 0x267F99FFU, 0x4EC9B0FFU, "plus: entity.name.type"},
    {"function", "entity.name.function.cpp", 0x8250DFFFU, 0xD2A8FFFFU,
     "2026: entity.name.function"},
    {"string", "string.quoted.double.cpp", 0x0A3069FFU, 0xA5D6FFFFU, "2026: string"},
    {"number", "constant.numeric.cpp", 0x098658FFU, 0xB5CEA8FFU, "vs: constant.numeric"},
    {"comment", "comment.line.double-slash.cpp", 0x6E7781FFU, 0x8B949EFFU, "2026: comment"},
    {"comment", "comment.block.cpp", 0x6E7781FFU, 0x8B949EFFU, "2026: comment"},
    {"operator_", "keyword.operator.assignment.cpp", 0x000000FFU, 0xD4D4D4FFU,
     "vs: keyword.operator"},
    {"operator_", "keyword.operator.arithmetic.cpp", 0x000000FFU, 0xD4D4D4FFU,
     "vs: keyword.operator"},
    // 标点：VSCode **不给 C++ 标点单独上色**，它拿到的是默认前景。
    {"punctuation", "punctuation.section.parens.begin.cpp", 0x202020FFU, 0xBFBFBFFFU,
     "默认前景"},
    {"punctuation", "punctuation.terminator.statement.cpp", 0x202020FFU, 0xBFBFBFFFU,
     "默认前景"},
    {"punctuation", "punctuation.separator.dot-access.cpp", 0x202020FFU, 0xBFBFBFFFU,
     "默认前景"},
    // 语言常量（true/nullptr）走 vs 层的 `constant.language`。
    {"builtin", "constant.language.cpp", 0x0000FFFFU, 0x569CD6FFU, "vs: constant.language"},
};

/// 取当前主题里某字段的值（按字段名分派，保持与生产代码同一个真值源）。
[[nodiscard]] auto value_of(const Theme& theme, std::string_view field) -> std::uint32_t {
  const auto& s = theme.syntax();
  if (field == "plain") return s.plain.to_hex();
  if (field == "keyword") return s.keyword.to_hex();
  if (field == "type") return s.type.to_hex();
  if (field == "string") return s.string.to_hex();
  if (field == "number") return s.number.to_hex();
  if (field == "comment") return s.comment.to_hex();
  if (field == "function") return s.function.to_hex();
  if (field == "operator_") return s.operator_.to_hex();
  if (field == "punctuation") return s.punctuation.to_hex();
  if (field == "preprocessor") return s.preprocessor.to_hex();
  if (field == "builtin") return s.builtin.to_hex();
  if (field == "self") return s.self.to_hex();
  return 0U;
}

}  // namespace

ST_TEST(syntax_palette_matches_vscode_2026_light) {
  const Theme theme = Theme::light();
  for (const Row& row : kRows) {
    const std::uint32_t got = value_of(theme, row.field);
    if (got != row.light) {
      st::log::out("[syntax-vscode] light {} ({}) 期望 #{:08X} 实际 #{:08X} —— 命中规则应来自 {}\n",
                   row.field, row.scope, row.light, got, row.source);
    }
    ST_CHECK_EQ(got, row.light);
  }
}

ST_TEST(syntax_palette_matches_vscode_2026_dark) {
  const Theme theme = Theme::dark();
  for (const Row& row : kRows) {
    const std::uint32_t got = value_of(theme, row.field);
    if (got != row.dark) {
      st::log::out("[syntax-vscode] dark {} ({}) 期望 #{:08X} 实际 #{:08X} —— 命中规则应来自 {}\n",
                   row.field, row.scope, row.dark, got, row.source);
    }
    ST_CHECK_EQ(got, row.dark);
  }
}

/// `#include` / `#define` 这类**预处理指令**必须与关键字同色（都是 `keyword.control`）。
///
/// 单独钉这一条：它正是那次"编辑器里 include 全红"的直接判据，
/// 而它又容易被"preprocessor 单开一档紫"的做法破坏（早先的实现就是紫）。
ST_TEST(syntax_preprocessor_directive_shares_keyword_color) {
  for (const Theme& theme : {Theme::light(), Theme::dark()}) {
    ST_CHECK_EQ(theme.syntax().preprocessor.to_hex(), theme.syntax().keyword.to_hex());
  }
}

/// `this` / `self` 走**独立色位**（VSCode 的 `variable.language.this`）。
///
/// 为何单开：暗色下它与 `true`/`nullptr` 的 `#569CD6` 不同——是 `#79C0FF`（亮一档）。
/// 亮色下两档恰好同值，所以**亮色看不出差别**，但色位必须分开，否则暗色永远对齐不了。
ST_TEST(syntax_self_keyword_has_its_own_slot) {
  // 两档都必须**真的**与 builtin 分开存在（不能只是别名）。
  ST_CHECK(Theme::light().syntax().self.a > 0U);
  ST_CHECK(Theme::dark().syntax().self.a > 0U);
  // 暗色：自指关键字比常量亮（这是它与 builtin 分家的理由）
  const st::math::Color self_dark = Theme::dark().syntax().self;
  const st::math::Color builtin_dark = Theme::dark().syntax().builtin;
  ST_CHECK(self_dark.to_hex() != builtin_dark.to_hex());
  // 亮度必须更大（`#79C0FF` 亮于 `#569CD6`）
  ST_CHECK(self_dark.r > builtin_dark.r);
  ST_CHECK(self_dark.g > builtin_dark.g);
}

/// 正文默认色**不等于** `colors.foreground`——2026 的 `variable.other` 有自己的值。
///
/// 为何要钉：这两者在旧实现里被当成同一个东西（`plain = colors.foreground`），
/// 而 VSCode 实际渲染的正文用的是 `variable.other`。差了 4~10 级灰，
/// 单看代码看不出来，并排截图才能发现。
ST_TEST(syntax_plain_follows_variable_other_not_foreground) {
  const auto check = [](const Theme& theme) {
    const st::math::Color foreground = theme.colors().text;
    // 亮色 foreground #202020 vs plain #1F2328；暗色 #BFBFBF vs #C9D1D9。
    ST_CHECK(theme.syntax().plain.to_hex() != foreground.to_hex());
  };
  check(Theme::light());
  check(Theme::dark());
}
