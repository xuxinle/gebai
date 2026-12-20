/// `TextArea` 的滚轮**必须能冒泡给外层滚动容器**。
///
/// ## 钉的是什么（2026-12-02 实测的缺陷）
///
/// dev-tools 的「分段粘贴」页：整页可滚 146px，但**滚轮落在样本文本框上就完全无效**。
///
/// 根因是 `TextArea::on_event` 对 Wheel **无条件消费**：
///
/// ```cpp
/// case EventKind::Wheel:
///   scroll_ = scroll_ - event.wheel_delta;
///   sync_scroll(context);   // 内部把 scroll_ 夹回 [0, 0]
///   return true;            // ← 事件到此为止
/// ```
///
/// 框里只有几行、`max_scroll == 0`，`scroll_` 被夹回 0，视觉上滚不动，
/// 而事件已经被吞掉，外层 `ScrollView` 再也收不到。
///
/// 框架在 `st/ui/core/wheel.hpp` 的用法注释里写得很明确：**自身不可滚时 `return false`**，
/// 「这是嵌套滚动的正解，不要静默消费」。`ScrollView` 自己就是这么写的，`TextArea` 没有。
///
/// ## 判据为什么是 `on_event` 的返回值
///
/// 这里测的是「事件被不被让出去」这个**契约**，不是像素——像素上看不出
/// “滚不动是因为没内容还是因为被吞了”。

#include <format>
#include <memory>
#include <string>

#include "st/test/test.hpp"

#include "st/ui/components/input/text_area.hpp"
#include "st/ui/components/scroll/scroll_view.hpp"
#include "st/ui/style/theme.hpp"

#include "tests/support/text_port_fixtures.hpp"

namespace {

constexpr float kBoxWidth{400.0f};
constexpr float kBoxHeight{300.0f};

/// 造一个已布局好的 `TextArea`（`RenderContext` 带真实文本端口，行布局才生效）。
struct LaidOutArea {
  st::test::FixedAdvanceTextPort port;
  st::ui::Theme theme{st::ui::Theme::dark()};   // 存成成员：绑定点需要活过构造
  st::ui::RenderContext context{theme, &port, 0.0};
  st::ui::TextArea area;

  explicit LaidOutArea(const std::string& text) {
    area.set_text(text);
    area.style().width = kBoxWidth;
    area.style().height = kBoxHeight;
    area.measure(context, st::ui::Constraints{.max_width = kBoxWidth,
                                              .max_height = kBoxHeight,
                                              .available_width = kBoxWidth,
                                              .available_height = kBoxHeight});
    area.arrange(context, st::math::Rect{0.0f, 0.0f, kBoxWidth, kBoxHeight});
  }

  /// 造一个滚轮事件（`wheel_delta` 向上为正，一格 = 1）。
  static auto wheel(float delta) -> st::ui::Event {
    st::ui::Event event{};
    event.kind = st::ui::EventKind::Wheel;
    event.wheel_delta = delta;
    return event;
  }
};

/// 短文本（不超出框高，无可滚空间）：滚轮**必须**让出去。
ST_TEST(textarea_wheel_bubbles_when_no_scrollable_content) {
  LaidOutArea laid{"第一行\n第二行\n第三行"};   // 3 行 × ~20px ≪ 300px
  auto event = LaidOutArea::wheel(1.0f);
  const bool consumed = laid.area.on_event(laid.context, event);
  if (consumed) {
    ST_FAIL(
        "没有可滚内容时 TextArea 吞掉了滚轮事件（应 return false 让给外层 ScrollView）——"
        "这就是「嵌在大列表里的小文本框把整页滚动锁死」的形态");
  }
  ST_CHECK(!event.handled);
  // 顺带确认它确实无处可滚（不是为了别的缘故让出去的）。
  ST_CHECK_EQ(laid.area.scroll_offset(), 0.0f);
}

/// 长文本（远超框高）：滚轮**必须自己消费**（不能反过来让外层抢走）。
ST_TEST(textarea_wheel_consumes_when_content_overflows) {
  std::string text;
  for (int index = 0; index < 60; ++index) text += std::format("第 {} 行内容\n", index + 1);
  LaidOutArea laid{text};
  // 方向按 `st/ui/core/wheel.hpp` 的约定：`wheel_delta` **向上为正**、偏移向下增大，
  // 所以要看到更靠下的内容（offset 增大）得传**负**值。
  auto event = LaidOutArea::wheel(-1.0f);
  const bool consumed = laid.area.on_event(laid.context, event);
  ST_CHECK(consumed);
  ST_CHECK(laid.area.scroll_offset() > 0.0f);
  // 反向滚回去能回到顶部。
  auto back = LaidOutArea::wheel(1.0f);
  (void)laid.area.on_event(laid.context, back);
  ST_CHECK_EQ(laid.area.scroll_offset(), 0.0f);
}

/// 让出去之后，外层容器才真的能滚——用 `ScrollView` 串起来验一遍真实链路。
///
/// 这条是前两条的**合成判据**：前两条只看 `return false`，
/// 这条看「滚轮从内层穿到外层后，外层的偏移真变了」。
ST_TEST(textarea_wheel_reaches_enclosing_scroll_view) {
  st::test::FixedAdvanceTextPort port;
  st::ui::Theme theme{st::ui::Theme::dark()};
  const st::ui::RenderContext context{theme, &port, 0.0};

  st::ui::ScrollView outer;
  outer.style().width = 400.0f;
  outer.style().height = 200.0f;
  // 塞足够多内容把外层撑高（每个子元素 250 高，三个就远超 200 视口）。
  for (int index = 0; index < 3; ++index) {
    auto panel = std::make_unique<st::ui::Panel>();
    panel->style().height = 250.0f;
    outer.add_child(std::move(panel));
  }
  outer.measure(context, st::ui::Constraints{.max_width = 400.0f,
                                             .max_height = 200.0f,
                                             .available_width = 400.0f,
                                             .available_height = 200.0f});
  outer.arrange(context, st::math::Rect{0.0f, 0.0f, 400.0f, 200.0f});
  ST_REQUIRE(outer.max_scroll() > 0.0f);

  auto event = LaidOutArea::wheel(-1.0f);   // 向下滚（见上条用例的方向说明）
  const bool consumed = outer.on_event(context, event);
  ST_CHECK(consumed);
  ST_CHECK(outer.scroll_offset() > 0.0f);
}

}  // namespace
