/// `SyntaxRefresher` 的节流契约。
///
/// ## 这条测试钉什么
///
/// 优化前的实现是「每次 `on_change` 直接全量解析」。实测代价（release 档）：
/// 2000 行 11 ms、5000 行 29 ms、40000 行 241 ms——放到键入路径上就是打字发粘。
///
/// 优化后必须保证三件事，缺一条优化就没意义：
///
/// 1. **连续编辑合并成一次**：两次 `notify_edit` 间隔小于 `kIdleDelay`，
///    中间不产出任何结论（否则等于每次都解）；
/// 2. **停手后才产出**：超过 `kIdleDelay` 才拿到结果；
/// 3. **超限安全**：超过 `kMaxLines` 的文本不解析，但必须返回**空 vector**
///    而不是 `nullopt`——两者语义不同（空 = "我查过了，没有"，
///    `nullopt` = "我没意见，别动"）。返回 `nullopt` 会让上一次大文件的
///    覆盖一直留在画面上。
///
/// ## 为什么用真实计时而不是注入假时钟
///
/// `kIdleDelay` 是 150ms。测试里真等 150ms 完全可接受（一条用例 0.2 秒），
/// 而注入时钟要改生产接口（多一个可测性参数），代价大于收益。
/// 这一条也顺便验证了「间隔真的按 steady_clock 算」而不是某个常量被跳过。

#include <chrono>
#include <string>
#include <thread>

#include "st/test/test.hpp"

#include "apps/gbcode/syntax_boost.hpp"

namespace {

/// 造一段有注释与字符串的 C++ 源码（够触发 `lexical_spans` 的产出路径）。
auto sample_source(int lines) -> std::string {
  std::string text;
  for (int index = 0; index < lines; ++index) {
    text += "// line ";
    text += std::to_string(index);
    text += "\n";
  }
  return text;
}

/// 等到刷新器不再 pending（或超时）——避免测试依赖精确的毫秒。
template <typename Predicate>
auto wait_until(Predicate done, std::chrono::milliseconds limit) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + limit;
  while (std::chrono::steady_clock::now() < deadline) {
    if (done()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return done();
}

}  // namespace

ST_TEST(syntax_refresher_merges_rapid_edits) {
  gbcode::SyntaxRefresher refresher;
  const std::string text = sample_source(50);

  refresher.notify_edit(text);
  ST_CHECK(refresher.pending());

  // 立刻 poll：还没到停手时限 ⇒ **必须没有结论**。
  // 这一条就是"合并"的全部意义：连续敲字期间不做解析工作。
  auto immediate = refresher.poll();
  ST_CHECK(!immediate.has_value());
  ST_CHECK(refresher.pending());

  // 再连着"编辑"几次（模拟连续键入），每次都重置停手计时。
  for (int index = 0; index < 5; ++index) {
    refresher.notify_edit(text);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    ST_CHECK(!refresher.poll().has_value());   // 仍然不该产出
  }

  // 停手足够久 → 产出一次结论，且 pending 归零。
  const bool produced = wait_until(
      [&] {
        auto spans = refresher.poll();
        if (!spans.has_value()) return false;
        // ## 不假设依赖在场
        //
        // 框架测试构建默认看不到 `deps/`（tree-sitter 是 gbcode 的可选依赖），
        // 所以这里产出**空 vector** 是正确结果——它的含义是"我查过了，没有结构可覆盖"，
        // 调用方会完整退回词法器。
        //
        // 本用例要钉的是**节流行为**（合并 + 停手后才产出），那不是
        // "解析出几个节点"能证明的事。想验解析结果，去依赖在场的构建里跑
        // `tools/syntax_parse_bench.cpp` 或独立包的 examples。
        return true;
      },
      std::chrono::milliseconds(1500));
  ST_CHECK(produced);
  ST_CHECK(!refresher.pending());

  // 产出之后再 poll：没有新编辑 ⇒ 不该重复产出（否则帧泵会每帧重设高亮）。
  ST_CHECK(!refresher.poll().has_value());
}

ST_TEST(syntax_refresher_language_switch_takes_effect) {
  gbcode::SyntaxRefresher refresher;
  refresher.notify_language("cpp");
  refresher.notify_edit(sample_source(20));

  const bool produced = wait_until(
      [&] { return refresher.poll().has_value(); },
      std::chrono::milliseconds(1500));
  ST_CHECK(produced);
}

ST_TEST(syntax_refresher_skips_oversized_text_but_clears) {
  gbcode::SyntaxRefresher refresher;
  refresher.notify_language("cpp");

  // 超过 `kMaxLines` 的文本：不解析（省掉几百毫秒），但**必须给出结论**。
  const std::string huge = sample_source(static_cast<int>(gbcode::SyntaxRefresher::kMaxLines) + 50);
  refresher.notify_edit(huge);

  const bool produced = wait_until(
      [&] {
        auto spans = refresher.poll();
        if (!spans.has_value()) return false;
        // 关键断言：**空 vector 而不是 nullopt**（见文件头第 3 条）。
        ST_CHECK(spans->empty());
        return true;
      },
      std::chrono::milliseconds(1500));
  ST_CHECK(produced);
}

ST_TEST(syntax_refresher_downgrades_cleanly_without_language_pack) {
  gbcode::SyntaxRefresher refresher;
  // 没有语法包的语言：必须给"空"结论（清掉旧覆盖），而不是一直挂 nullopt。
  //
  // ⚠ 取样语言必须是真的**没有语法包**的。旧版用的 `"python"` 在那个版本
  // 确实没有包，但 21 语言扩展（提交 11493ffc）加了 python 语法包——
  // 于是本用例变成了“测 python 能解出东西”，与它想钉的降级行为无关，
  // 一直红着。改用一种确实没接的语言（`Makefile` 这类不在 kLanguages 里的名字）。
  refresher.notify_language("no-such-language");
  refresher.notify_edit("whatever text\n");

  const bool produced = wait_until(
      [&] {
        auto spans = refresher.poll();
        if (!spans.has_value()) return false;
        ST_CHECK(spans->empty());
        return true;
      },
      std::chrono::milliseconds(1500));
  ST_CHECK(produced);
}

/// **结构高亮必须按「当前标签自己的语言」解析，不能沿用上一次的语言**。
///
/// ## 缺陷（用户报「切换 README.md，切入和切出都很卡」）
///
/// `pump_syntax_highlight` 每帧拿**页面级 `language_`** 去 `sync_language`，
/// 而这个字段**只在手动切语言时写**（`set_language()`），**打开文件不碰它**。
/// 于是它停在「上一次手动切的那门语言」，拿错的语法去解当前文件。
///
/// 实测代价（真机探针，README.md = 432 行 / 59KB）：
///
/// | 解析语言 | parse + semantic_spans |
/// |---|---|
/// | markdown（正确） | **16.5 ms** |
/// | cpp（残留值） | **905 ms** |
///
/// 差 **55 倍**——用户感知就是「切进切出都卡一下」。
///
/// ## 判据落点
///
/// 生产逻辑抽在 `gbcode::pick_highlight_language()`（单一事实源，
/// `refresh_syntax_highlight` 与 `pump_syntax_highlight` 都走它）。
/// 这里直接调它——**不在测试里复写一份等价逻辑**：
/// 复写只能证明「我写的这段对」，证明不了「生产代码用的是它」。
ST_TEST(gbcode_pick_highlight_language_follows_active_buffer) {
  using gbcode::pick_highlight_language;

  // ① 核心：页面级语言残留为 cpp（模拟「上次手动切过 cpp」），
  //    当前标签是 markdown ⇒ 必须给出 markdown。
  //    若实现退回 `return page_language`，这里立刻变红。
  ST_CHECK_EQ(pick_highlight_language("cpp", {"cpp", "markdown"}, 1), std::string("markdown"));

  // ② 反向也要成立：当前标签是 cpp 时给出 cpp。
  ST_CHECK_EQ(pick_highlight_language("markdown", {"cpp", "markdown"}, 0), std::string("cpp"));

  // ③ 没有任何缓冲 → 回退到页面级语言（空工作区首帧）。
  ST_CHECK_EQ(pick_highlight_language("markdown", {}, 0), std::string("markdown"));

  // ④ 缓冲语言是空串（扩展名不认识）→ 同样回退，不能返回空串
  //    （返回空串会让 `sync_language("")` 把高亮整个关掉）。
  ST_CHECK_EQ(pick_highlight_language("json", {""}, 0), std::string("json"));

  // ⑤ 越界索引（活动项暂时超出缓冲表）→ 回退而不是崩。
  ST_CHECK_EQ(pick_highlight_language("markdown", {"cpp"}, 9), std::string("markdown"));
}
