/// 文件拖放：`EventKind::FileDrop` 的命中、冒泡、消费语义。
///
/// ## 守的是什么
///
/// | 不变量 | 腐烂形态 |
/// |---|---|
/// | 按**松手那一点**命中（不是"最近拖过的地方"） | 拖到 A 卡片上却落给 B |
/// | 祖先链也给机会 | 拖到卡片里的子元素上，卡片装的处理器收不到 |
/// | 不接受拖放的元素**不吃**事件（handled=false） | 拖到空白处静默"成功了" |
/// | 消费后**不继续冒泡** | 父子都装了处理器，一次拖放触发两遍 |
///
/// ## 为何用真元素树而不是 mock
///
/// 「谁该接」这件事完全由 `hit_test` + `dispatch_to` 的冒泡顺序决定，
/// 而那是框架行为。用 mock 等于把被测的那一段换掉——测出来的是 mock 的行为。
/// 所以这里搭一棵真树（`UiRoot` + `Panel` + 监听元素），走真 `dispatch`。

#include <string>
#include <vector>

#include "st/test/test.hpp"

#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/basic/text.hpp"
#include "st/ui/components/basic/heading.hpp"
#include "st/ui/components/basic/icon_view.hpp"
#include "st/ui/components/basic/card.hpp"
#include "st/ui/components/basic/divider.hpp"
#include "st/ui/components/basic/key_value_row.hpp"
#include "st/ui/components/navigation/breadcrumb.hpp"
#include "st/ui/components/navigation/pagination.hpp"
#include "st/ui/components/navigation/steps.hpp"
#include "st/ui/components/input/segmented_control.hpp"
#include "st/ui/components/basic/divider_label.hpp"
#include "st/ui/components/navigation/accordion.hpp"
#include "st/ui/components/navigation/toolbar.hpp"
#include "st/ui/components/navigation/status_bar.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/core/ui_root.hpp"

namespace {

using st::math::Point;
using st::math::Rect;
using st::ui::Element;
using st::ui::Event;
using st::ui::EventKind;
using st::ui::UiRoot;

/// 记录收到哪些拖放的元素（真 `Element`，只多一个记录器）。
class DropSink : public Element {
 public:
  std::vector<std::vector<std::string>> received{};

  [[nodiscard]] auto type() const noexcept -> std::string_view override { return "DropSink"; }

  void measure(const st::ui::RenderContext& context, const st::ui::Constraints& constraints) override {
    (void)context;
    // 占满可用空间（夹具把尺寸交给 panel 的固定宽高）。
    measured_ = st::math::Size{
        constraints.max_width < st::ui::kUnbounded ? constraints.max_width : 100.0f,
        constraints.max_height < st::ui::kUnbounded ? constraints.max_height : 100.0f};
  }
  void paint_content(const st::ui::RenderContext&, st::raster::Surface&) const override {}
};

/// 夹具：外层 Panel（装处理器）+ 内层 DropSink（不装），验证冒泡。
struct DropFixture {
  UiRoot root{};
  DropSink* outer{nullptr};
  DropSink* inner{nullptr};
  std::vector<std::string> last_paths{};
  int outer_calls{0};
  int inner_calls{0};

  DropFixture() {
    auto outer_element = std::make_unique<DropSink>();
    outer_element->set_id("outer");
    outer_element->style().width = 200.0f;
    outer_element->style().height = 100.0f;
    outer_element->on_file_drop = [this](std::span<const std::string> paths) {
      ++outer_calls;
      last_paths.assign(paths.begin(), paths.end());
      return true;
    };
    outer = outer_element.get();

    auto inner_element = std::make_unique<DropSink>();
    inner_element->set_id("inner");
    inner_element->style().width = 80.0f;
    inner_element->style().height = 40.0f;
    // 注意：不装 `on_file_drop` —— 它应当**不吃**事件，让冒泡交给 outer。
    inner_element->on_file_drop = [this](std::span<const std::string> paths) {
      ++inner_calls;
      (void)paths;
      return true;
    };
    inner = inner_element.get();
    outer_element->add_child(std::move(inner_element));

    root.set_viewport(st::math::Size{200.0f, 100.0f});
    root.set_content(std::move(outer_element));
    root.layout(true);
  }

  [[nodiscard]] auto drop(Point at, std::vector<std::string> paths) -> bool {
    Event event;
    event.kind = EventKind::FileDrop;
    event.position = at;
    event.paths = std::move(paths);
    return root.dispatch(event);
  }
};

}  // namespace

ST_TEST(file_drop_reaches_handler_and_carries_paths) {
  DropFixture fixture;
  // 拖到**外层**区域（避开内层）：外层接。
  const Rect outer_box = fixture.outer->bounds();
  const Point at{outer_box.x + outer_box.width - 10.0f, outer_box.y + outer_box.height - 10.0f};
  const bool handled = fixture.drop(at, {"C:\\a.png", "C:\\b.jpg"});
  ST_CHECK(handled);
  ST_CHECK_EQ(fixture.outer_calls, 1);
  // ⚠ 先断言尺寸再索引：断言失败不会中断用例（`ST_CHECK` 不是 `ST_REQUIRE`），
  // 直接 `[0]` 会越界崩溃——而崩溃会把「断言红」变成「进程异常」，
  // 逆向验证时看到的信号就变成了 `0xC0000005` 而不是那条断言（本轮实测踩到）。
  ST_REQUIRE(fixture.last_paths.size() == 2U);
  ST_CHECK_EQ(fixture.last_paths[0], std::string("C:\\a.png"));
  ST_CHECK_EQ(fixture.last_paths[1], std::string("C:\\b.jpg"));
}

ST_TEST(file_drop_bubbles_from_child_to_ancestor) {
  DropFixture fixture;
  // 拖到**内层**中心：内层自己也装了处理器，所以它先接（子优先）。
  const Point at = fixture.inner->bounds().center();
  (void)fixture.drop(at, {"x.png"});
  ST_CHECK_EQ(fixture.inner_calls, 1);
  ST_CHECK_EQ(fixture.outer_calls, 0);   // 子已消费 → 不继续冒泡
}

ST_TEST(file_drop_bubbles_when_child_has_no_handler) {
  // 真正的冒泡路径：内层**没装**处理器，事件必须向上找到祖先。
  //
  // 为何这条必须是**独立**用例：上面那条内层装了处理器，走的是
  // “子优先消费”，根本不会碰冒泡链。而“拖到卡片里的子元素上，卡片收不到”
  // 正是这类能力最常见的失效形态（每个子元素都得转一层，总会漏一个）。
  DropFixture fixture;
  fixture.inner->on_file_drop = nullptr;
  ST_CHECK_EQ(fixture.inner->accepts_file_drop(), false);
  const Point at = fixture.inner->bounds().center();
  const bool handled = fixture.drop(at, {"via-bubble.png"});
  ST_CHECK(handled);
  ST_CHECK_EQ(fixture.inner_calls, 0);
  ST_CHECK_EQ(fixture.outer_calls, 1);
  ST_REQUIRE(fixture.last_paths.size() == 1U);
  ST_CHECK_EQ(fixture.last_paths[0], std::string("via-bubble.png"));
}

ST_TEST(file_drop_outside_any_handler_is_not_handled) {
  DropFixture fixture;
  // 容器之外（viewport 右下角外面）：没人接 → handled=false。
  // 这条是"失败必须如实"的守卫：若返回 true，界面会显示"已导入"而什么也没发生。
  const bool handled = fixture.drop(Point{1000.0f, 1000.0f}, {"x.png"});
  ST_CHECK(!handled);
  ST_CHECK_EQ(fixture.outer_calls, 0);
  ST_CHECK_EQ(fixture.inner_calls, 0);
}

ST_TEST(file_drop_without_handler_is_not_accepted) {
  // 没装 `on_file_drop` 的元素不该吃事件（否则父级永远收不到）。
  UiRoot root;
  auto sink = std::make_unique<DropSink>();
  sink->set_id("no-handler");
  sink->style().width = 100.0f;
  sink->style().height = 50.0f;
  DropSink* raw = sink.get();
  root.set_viewport(st::math::Size{100.0f, 50.0f});
  root.set_content(std::move(sink));
  root.layout(true);

  Event event;
  event.kind = EventKind::FileDrop;
  event.position = raw->bounds().center();
  event.paths = {"x.png"};
  ST_CHECK(!root.dispatch(event));
  ST_CHECK(!raw->accepts_file_drop());
}

ST_TEST(file_drop_accepts_flag_follows_handler) {
  // `accepts_file_drop()` 是"这个元素接不接拖放"的唯一判据（控制器/光标据此决定），
  // 它必须跟着处理器走——装了就真，清掉就假。
  DropSink sink;
  ST_CHECK(!sink.accepts_file_drop());
  sink.on_file_drop = [](std::span<const std::string>) { return true; };
  ST_CHECK(sink.accepts_file_drop());
  sink.on_file_drop = nullptr;
  ST_CHECK(!sink.accepts_file_drop());
}

ST_TEST(file_drop_empty_paths_still_dispatches) {
  // 空路径列表是**合法**的（某些合成器只发"拖进来了"不发路径）。
  // 它不该被框架拦掉——要不要理会是处理器的事。
  DropFixture fixture;
  const Rect outer_box = fixture.outer->bounds();
  const Point at{outer_box.x + outer_box.width - 10.0f, outer_box.y + outer_box.height - 10.0f};
  const bool handled = fixture.drop(at, {});
  ST_CHECK(handled);
  ST_CHECK_EQ(fixture.outer_calls, 1);
  ST_CHECK(fixture.last_paths.empty());
}
