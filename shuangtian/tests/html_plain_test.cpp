/// `html_to_plain`：把 HTML 转成给人看的纯文本。
///
/// ## 为何它必须靠解析树而不是字符串扫描
///
/// “剔掉尖括号”看起来是一行正则的事，但真数据里到处是反例——而它们恰好都是
/// **从网页复制**时最常见的那几种：注释里的尖括号、`<script>` 里的比较运算、
/// 已被转义的 `&lt;`、未闭合的 `<p>`。字符串扫描版会在这些地方切错内容，
/// 而错法是“多删一段”或“漏删一个标签”，两者都很难事后发现。
///
/// 这组用例按“输入 → 期望”把每条钉住，失败时能直接看出是哪一类。

#include "st/test/test.hpp"

#include <string>

#include "st/html/dom.hpp"

namespace {

using st::html::html_to_plain;

}  // namespace

/// 基本形态：去标签、保留文字、块级换行。
ST_TEST(html_plain_strips_tags_and_keeps_text) {
  ST_CHECK_EQ(html_to_plain("<p>hello</p>"), std::string("hello"));
  ST_CHECK_EQ(html_to_plain("<b>粗体</b>与<i>斜体</i>相连"), std::string("粗体与斜体相连"));
}

/// 块级元素产生换行（否则整篇会挤成一行）。
ST_TEST(html_plain_block_elements_become_newlines) {
  ST_CHECK_EQ(html_to_plain("<p>一</p><p>二</p>"), std::string("一\n二"));
  ST_CHECK_EQ(html_to_plain("甲<br>乙"), std::string("甲\n乙"));
  // 连续块边界不产生空行（首尾也不留空行）。
  ST_CHECK_EQ(html_to_plain("<div><p>一</p></div><div><p>二</p></div>"), std::string("一\n二"));
}

/// `<script>` / `<style>` 的内容**不入纯文本**：它们不是给人看的内容。
///
/// 而 `<script>` 里常有 `<`（`if (a<b)`）：这正是字符串扫描版会切错的地方。
ST_TEST(html_plain_skips_script_and_style) {
  ST_CHECK_EQ(html_to_plain("<script>if (a<b) { x(); }</script><p>正文</p>"),
              std::string("正文"));
  ST_CHECK_EQ(html_to_plain("<style>.a>b{color:red}</style><p>正文</p>"), std::string("正文"));
}

/// 注释里的尖括号不能影响结果（字符串扫描版会从这里开始错位）。
ST_TEST(html_plain_ignores_comments) {
  ST_CHECK_EQ(html_to_plain("<!-- <b>隐藏</b> --><p>可见</p>"), std::string("可见"));
  ST_CHECK_EQ(html_to_plain("<p>前<!-- 注释 -->后</p>"), std::string("前后"));
}

/// 实体：`&lt;` 要变成 `<`（而不是被当成标签开始）。
ST_TEST(html_plain_decodes_entities) {
  ST_CHECK_EQ(html_to_plain("<p>a &lt; b &amp;&amp; c &gt; d</p>"), std::string("a < b && c > d"));
  ST_CHECK_EQ(html_to_plain("<p>中文&nbsp;空格</p>"), std::string("中文 空格"));
}

/// 空白折叠：连续空白压成一个空格，行首不要空格。
ST_TEST(html_plain_collapses_whitespace) {
  ST_CHECK_EQ(html_to_plain("<p>  a     b  </p>"), std::string("a b"));
  ST_CHECK_EQ(html_to_plain("<p>&gt; 引用块</p>"), std::string("> 引用块"));
  // `<pre>` 里保留缩进（那里的空白有意义）。
  ST_CHECK_EQ(html_to_plain("<pre>a   b</pre>"), std::string("a   b"));
}

/// 列表项补圆点（否则转出来分不清哪几行是条目）。
ST_TEST(html_plain_list_items_get_bullets) {
  ST_CHECK_EQ(html_to_plain("<ul><li>甲</li><li>乙</li></ul>"), std::string("- 甲\n- 乙"));
}

/// `img` 的 `alt` 是它的文字内容；没有 `alt` 时不产出任何东西（不乱塞占位）。
ST_TEST(html_plain_uses_img_alt) {
  ST_CHECK_EQ(html_to_plain(R"(<p>图：<img alt="示意图"> 完</p>)"), std::string("图：示意图 完"));
  ST_CHECK_EQ(html_to_plain("<p>图：<img src=\"a.png\"> 完</p>"), std::string("图：完"));
}

/// 浏览器导出的富文本碎片（真实数据形态：`<html><head>…</head><body><!--StartFragment--><span style=…>文字</span>`）
/// —— 转出来必须**只有那段文字**，不能是空串（那就等于什么都没粘到）。
ST_TEST(html_plain_handles_browser_fragment) {
  const std::string html =
      R"html(<html><head><meta charset="utf-8"></head><body>)html"
      R"html(<!--StartFragment--><span style="color: rgb(255, 255, 255); background-color: rgb(49, 53, 58)">system-team</span><!--EndFragment-->)html"
      R"html(</body></html>)html";
  ST_CHECK_EQ(html_to_plain(html), std::string("system-team"));
}

/// 未闭合标签不能把后面的内容吞掉（HTML 隐式闭合规则）。
ST_TEST(html_plain_tolerates_unclosed_tags) {
  ST_CHECK_EQ(html_to_plain("<p>甲<p>乙"), std::string("甲\n乙"));
  ST_CHECK_EQ(html_to_plain("<li>甲<li>乙"), std::string("- 甲\n- 乙"));
}

/// 空输入 / 纯空白 / 非 HTML 文本：都不崩、不产出假内容。
ST_TEST(html_plain_handles_empty_and_plain_input) {
  ST_CHECK_EQ(html_to_plain(""), std::string(""));
  ST_CHECK_EQ(html_to_plain("   \n\t  "), std::string(""));
  // 裸文本（不是 HTML）原样返回——调用方可能把 RTF/纯文本也传进来。
  ST_CHECK_EQ(html_to_plain("just text"), std::string("just text"));
}

/// 大段内容不会因为逐字符拼接而出现首尾空白（可**直接粘进输入框**）。
ST_TEST(html_plain_output_is_trimmed) {
  const std::string out = html_to_plain("<html><body>\n\n  <p>  内容  </p>\n\n</body></html>");
  ST_CHECK_EQ(out, std::string("内容"));
}
