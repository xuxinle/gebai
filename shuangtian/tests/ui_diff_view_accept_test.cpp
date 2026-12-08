/// `ui::DiffView` 「接受差异」的回归测试：**纯新增 / 纯删除的双向语义**。
///
/// 这一组覆盖 2026-12-08 才通的那条路：差异块**一侧有一侧没有**。
/// 修复前 `accept_impl` 把“目标侧没有改动行”当成无事可做（`replacement` 为空也
/// 直接 return false），于是纯新增/纯删除块**箭头看得见、点下去没反应**。
///
/// 语义（用户口径）：箭头在源侧、指向目标侧。块里“只有一侧有内容”时——
///   · 从**右栏**点（箭头指向左）= 把右栏多的行**插入/应用到左侧**；
///   · 从**左栏**点（箭头指向右）= 把左栏多的行**应用到右侧**，
///     而对“右侧多出内容”的块，其正确结果就是**去掉右侧多出的行**。
///
/// 断言一律落在**文本**上（不是“返回 true”）：只判返回值会把
/// “接受了但内容错位”放过去——本组件历史上正是这样漏掉“接受后多一行”的。

#include <cstddef>
#include <memory>
#include <string>

#include "st/app/text_port.hpp"
#include "st/raster/canvas.hpp"
#include "st/test/test.hpp"
#include "st/text/text.hpp"
#include "st/ui/components/diff_view.hpp"
#include "st/ui/theme.hpp"

namespace {

using st::ui::DiffView;
using st::ui::RenderContext;
using st::ui::Theme;

struct AcceptFixture {
  Theme theme{Theme::light()};
  std::shared_ptr<st::text::FontStack> stack{};
  std::unique_ptr<st::text::TextRenderer> renderer{};
  std::unique_ptr<st::ui::TextPort> port{};
  DiffView view{};
  RenderContext context{theme, nullptr, 0.0};

  AcceptFixture() {
    auto loaded = st::text::FontStack::system_default();
    if (loaded.has_value()) {
      stack = std::make_shared<st::text::FontStack>(std::move(*loaded));
      renderer = std::make_unique<st::text::TextRenderer>(*stack);
      port = st::app::make_text_port(*renderer);
      context.text = port.get();
    }
    view.set_id("diff");
  }

  void layout(float width = 900.0f, float height = 400.0f) {
    view.apply_theme(theme);
    view.measure(context, st::ui::Constraints{width, height});
    view.arrange(context, st::math::Rect{0.0f, 0.0f, width, height});
  }

  [[nodiscard]] auto property(std::string_view name) const -> std::string {
    return view.get_property(name).value_or(std::string{});
  }
  [[nodiscard]] auto left() const -> std::string { return property("logical_left"); }
  [[nodiscard]] auto right() const -> std::string { return property("logical_right"); }
};

}  // namespace

ST_TEST(diff_view_accept_hunk_inserts_missing_lines) {
  // 纯新增（左缺一行）：从**右栏**点箭头（右→左）→ 缺失行被插入到左栏。
  AcceptFixture fx;
  fx.view.set_full_texts("A\nB", "A\nX\nB", {}, /*keep_numbers=*/true);
  fx.view.set_accept_hunks(true);
  fx.layout();
  ST_REQUIRE(fx.property("hunks") == "1");
  ST_CHECK(fx.view.accept_hunk(0));   // `accept_hunk` = 写入**左**栏
  ST_CHECK_EQ(fx.left(), std::string("A\nX\nB"));
  // 两侧一致后差异块归零——不是“还留着一个空块”。
  ST_CHECK_EQ(fx.property("hunks"), std::string("0"));
}

ST_TEST(diff_view_accept_hunk_removes_extra_lines) {
  // 同上那个块，但改从**左栏**点（左→右）：左栏没有这些行，
  // 正确结果是**把右栏多出的去掉**（而不是“无事可做”）——
  // 这正是修复前彻底失效的那一条。
  AcceptFixture fx;
  fx.view.set_full_texts("A\nB", "A\nX\nB", {}, /*keep_numbers=*/true);
  fx.view.set_accept_hunks(true);
  fx.layout();
  ST_REQUIRE(fx.property("hunks") == "1");
  ST_CHECK(fx.view.accept_hunk_to_right(0));   // 写入**右**栏
  ST_CHECK_EQ(fx.right(), std::string("A\nB"));
  ST_CHECK_EQ(fx.property("hunks"), std::string("0"));
}

ST_TEST(diff_view_accept_pure_delete_both_directions) {
  // 纯删除（左有右无）：两个方向都要能用。
  {
    AcceptFixture fx;   // 左→右：把缺失行插到右侧
    fx.view.set_full_texts("A\nX\nB", "A\nB", {}, /*keep_numbers=*/true);
    fx.view.set_accept_hunks(true);
    fx.layout();
    ST_REQUIRE(fx.property("hunks") == "1");
    ST_CHECK(fx.view.accept_hunk_to_right(0));
    ST_CHECK_EQ(fx.right(), std::string("A\nX\nB"));
  }
  {
    AcceptFixture fx;   // 右→左：把左侧多出的去掉
    fx.view.set_full_texts("A\nX\nB", "A\nB", {}, /*keep_numbers=*/true);
    fx.view.set_accept_hunks(true);
    fx.layout();
    ST_REQUIRE(fx.property("hunks") == "1");
    ST_CHECK(fx.view.accept_hunk(0));
    ST_CHECK_EQ(fx.left(), std::string("A\nB"));
  }
}

ST_TEST(diff_view_accept_insert_handles_head_and_tail) {
  // 头部插入：锚点是“第一个改动行之前最后一个上下文行”，全在块头时它是 0
  // ——这里最容易把 `0` 当成“没有锚点”而插错位置。
  {
    AcceptFixture fx;
    fx.view.set_full_texts("A\nB", "X\nA\nB", {}, /*keep_numbers=*/true);
    fx.view.set_accept_hunks(true);
    fx.layout();
    ST_CHECK(fx.view.accept_hunk(0));
    ST_CHECK_EQ(fx.left(), std::string("X\nA\nB"));
  }
  // 尾部插入：锚点是上下文区末行，必须追加到末尾而不是文件中间。
  {
    AcceptFixture fx;
    fx.view.set_full_texts("A\nB", "A\nB\nX", {}, /*keep_numbers=*/true);
    fx.view.set_accept_hunks(true);
    fx.layout();
    ST_CHECK(fx.view.accept_hunk(0));
    ST_CHECK_EQ(fx.left(), std::string("A\nB\nX"));
  }
}

ST_TEST(diff_view_accept_on_empty_side_creates_content) {
  // 一侧完全为空（新文件 / 清空）：接受后对侧应得到全部内容。
  {
    AcceptFixture fx;
    fx.view.set_full_texts("", "X", {}, /*keep_numbers=*/true);
    fx.view.set_accept_hunks(true);
    fx.layout();
    ST_CHECK(fx.view.accept_hunk(0));
    ST_CHECK_EQ(fx.left(), std::string("X"));
  }
  {
    AcceptFixture fx;
    fx.view.set_full_texts("X", "", {}, /*keep_numbers=*/true);
    fx.view.set_accept_hunks(true);
    fx.layout();
    ST_CHECK(fx.view.accept_hunk_to_right(0));
    ST_CHECK_EQ(fx.right(), std::string("X"));
  }
}

ST_TEST(diff_view_accept_replacement_still_exact) {
  // 替换块（两侧都有改动行）必须**换掉**而不是插入。
  // 早先源侧取“该侧所有行号（含上下文）”、目标侧只取改动行，
  // 于是接受后多出一行（用户截图：右栏 `YYY/111` → `YYY/111/111`）。
  AcceptFixture fx;
  fx.view.set_full_texts("A\nY\nB", "A\nYYY\nB", {}, /*keep_numbers=*/true);
  fx.view.set_accept_hunks(true);
  fx.layout();
  ST_REQUIRE(fx.property("hunks") == "1");
  // `accept_hunk` 写入**左**栏，所以断言在左侧。
  ST_CHECK(fx.view.accept_hunk(0));
  // 关键：**不是** `A/YYY/YYY/B`（多一行），也不是 `A/YYY/Y/B`（上下文被搬）。
  ST_CHECK_EQ(fx.left(), std::string("A\nYYY\nB"));
  ST_CHECK_EQ(fx.property("hunks"), std::string("0"));
}

ST_TEST(diff_view_accept_is_disabled_when_configured_off) {
  // `set_accept_hunks(false)` 是**能力开关**：动作面仍可调用（本组只验配置面
  // 确实传达到了 `accept_hunks`），但默认值必须是 true（自带操作栏的默认形态）。
  AcceptFixture fx;
  ST_CHECK(fx.property("accept_hunks") == "true");
  fx.view.set_accept_hunks(false);
  ST_CHECK(fx.property("accept_hunks") == "false");
}
