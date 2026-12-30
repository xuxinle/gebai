/// 剪贴板**富文本**写入必须**同时提供纯文本**（适应两类粘贴方）。
///
/// ## 守的是什么（这条抓的是一个“半个功能”的缺陷）
///
/// | 不变量 | 腐烂形态 |
/// |---|---|
/// | 写富文本后，**纯文本轨**也能读出可见文字 | 粘到记事本/终端/普通输入框时**一个字都没有**（目标找不到自己认识的格式） |
/// | 富文本轨保留原文（Word/浏览器拿格式） | 把 HTML 提前剔成纯文本，粘到 Word 只剩文字、格式全丢 |
/// | 纯文本轨是**可见文本**（去标签、去脚本） | 把 `<html><body><!—StartFragment—>…` 原样贴出去 |
/// | 写纯文本**不会**凭空产生富文本轨 | 普通文本被“升级”成富文本，粘到 Word 会带上莫名其妙的格式 |
///
/// ## 为何要专门测“两条轨”
///
/// 只测其中一条都会假绿：只看富文本轨 → 粘到记事本是空的也过；只看文本轨
/// → 富文本被提前剔平也过。这个缺陷的形态正是“一边对、另一边错”。
///
/// 用 headless 后端：它是**进程内**的两条轨，行为与真机同姿态（同一份
/// `set_clipboard_rich_text` 语义），而真机上只能人眼看“粘到记事本有没有字”。

#include <string>

#include "st/test/test.hpp"

#include "st/html/dom.hpp"
#include "st/shell/shell.hpp"

namespace {

using st::shell::Backend;

/// 取**无头**后端（进程内剪贴板）：行为与真机同姿态，而别名不会被显示环境干扰。
[[nodiscard]] auto backend() -> Backend& {
  static std::unique_ptr<Backend> instance = [] {
    auto created = st::shell::create_backend("headless");
    return created.has_value() ? std::move(*created) : nullptr;
  }();
  return *instance;
}

}  // namespace

/// 写 HTML 富文本后，**纯文本轨**必须是剔过标签的可见文字。
///
/// 这就是“不要把富文本贴进普通文本”的那一半：目标只认文本时，它拿到的是
/// `system-team` 而不是 `<html><body><!--StartFragment-->…`。
ST_TEST(clipboard_rich_text_also_writes_plain_text) {
  Backend& shell = backend();
  const std::string html =
      R"html(<html><body><!--StartFragment--><span style="color: rgb(255, 255, 255)">system-team</span><!--EndFragment--></body></html>)html";
  ST_REQUIRE(shell.set_clipboard_rich_text("html", html).has_value());

  // ① 富文本轨：原文（Word/浏览器会拿它）
  auto rich = shell.clipboard_rich_text();
  ST_REQUIRE(rich.has_value());
  ST_CHECK_EQ(rich->kind, std::string("html"));
  ST_CHECK(rich->content.find("system-team") != std::string::npos);

  // ② 纯文本轨：可见文字（记事本/终端会拿它）
  auto plain = shell.clipboard_text();
  ST_REQUIRE(plain.has_value());
  ST_CHECK_EQ(*plain, std::string("system-team"));
  // 不能把标记漏进纯文本轨（那才是“把富文本贴进普通文本”）
  ST_CHECK(plain->find('<') == std::string::npos);
  ST_CHECK(plain->find("StartFragment") == std::string::npos);
}

/// 富文本的纯文本轨要经过**可见文本**转换：脚本、样式、注释都不进来。
///
/// 为何必须：从网页复制时那三段是常态，而它们正是“字符串扫描版剔标签”
/// 会漏掉的内容（`<script>` 里的 `<`、注释里的尖括号）。
ST_TEST(clipboard_rich_text_plain_skips_scripts_and_comments) {
  Backend& shell = backend();
  const std::string html =
      R"html(<html><head><style>.a>b{color:red}</style></head><body>)html"
      R"html(<!-- 注释里的 <b> 不算 --><script>if (a<b) x();</script>)html"
      R"html(<p>正文</p></body></html>)html";
  ST_REQUIRE(shell.set_clipboard_rich_text("html", html).has_value());
  auto plain = shell.clipboard_text();
  ST_REQUIRE(plain.has_value());
  ST_CHECK_EQ(*plain, std::string("正文"));
}

/// 写**纯文本**不会凭空产生富文本轨（普通文本不该被升级成富文本）。
///
/// 反向不变量：否则粘到 Word 会带上莫名其妙的格式，而且“我复制的是一行字，
/// 怎么变成带样式的块了”。
ST_TEST(clipboard_plain_text_does_not_create_rich_text) {
  Backend& shell = backend();
  ST_REQUIRE(shell.set_clipboard_text("just text").has_value());
  ST_CHECK(!shell.clipboard_rich_text().has_value());
  auto plain = shell.clipboard_text();
  ST_REQUIRE(plain.has_value());
  ST_CHECK_EQ(*plain, std::string("just text"));
}

/// 两种格式的数据**互相清场**：写富文本会清掉旧的纯文本，反之亦然。
///
/// 真剪贴板一次只有一个“当前内容”。若两轨都留着，`clipboard_text()` 会
/// 返回上一次的旧文本——用户粘出来的是旧内容（这类“粘到上一段”极难查）。
ST_TEST(clipboard_rich_and_plain_are_mutually_exclusive) {
  Backend& shell = backend();
  ST_REQUIRE(shell.set_clipboard_text("旧的纯文本").has_value());
  ST_REQUIRE(shell.set_clipboard_rich_text("html", "<p>新的富文本</p>").has_value());
  // 纯文本轨现在是富文本的可见文本，而不是“旧的纯文本”。
  auto plain = shell.clipboard_text();
  ST_REQUIRE(plain.has_value());
  ST_CHECK_EQ(*plain, std::string("新的富文本"));

  // 反过来：写纯文本要清掉富文本轨。
  ST_REQUIRE(shell.set_clipboard_text("又一段纯文本").has_value());
  ST_CHECK(!shell.clipboard_rich_text().has_value());
  auto again = shell.clipboard_text();
  ST_REQUIRE(again.has_value());
  ST_CHECK_EQ(*again, std::string("又一段纯文本"));
}

/// 不认识的 `kind` 如实拒绝（不猜、不静默当成 html）。
ST_TEST(clipboard_rich_text_rejects_unknown_kind) {
  Backend& shell = backend();
  auto status = shell.set_clipboard_rich_text("markdown", "# 标题");
  ST_CHECK(!status.has_value());
  ST_CHECK(status.error().code == st::ErrorCode::Invalid);
}
