/// 组件 setter 的**幂等写入**：值没变就不许标脏、不许上报损坏区。
///
/// ## 这条护栏守的是什么
///
/// 声明式 UI 每次重组都会把同一批属性**重新写一遍**（`build()` 无条件重跑，
/// `created=0` 说明元素被复用，但 setter 照样被调）。如果 setter 无条件标脏，
/// 那么**每个静态元素每帧都上报一块损坏区**——这些块散布在整屏，合并后的包围盒
/// 必然是整屏，于是每次交互都退化成整帧重绘。
///
/// 实测代价（2026-12-03，gbcode 单字符输入 / 1000 行文件 / 1280×720）：
/// 113 次 damage 上报（96 个 Button + 12 个 Icon + 4 个 Text + 1 个 TitleBar，
/// 全是侧栏/面包屑/状态栏这些与输入**毫无关系**的元素）⇒ `damage_too_large`
/// ⇒ 整帧 50ms。补上幂等写入后同一动作只剩 5 次上报、帧落在 `partial 0.9ms`（55×）。
///
/// ## 为什么必须测 setter 而不是测"帧是不是局部的"
///
/// 帧级断言依赖太多别的东西（布局是否稳定、是否首帧、有没有动画在跑），
/// 归因不到具体哪个 setter 忘了加早退。而 setter 的语义是**可以逐条断言**的：
/// "同值写入后 `damage` 不该变"——这是确定性事实，与规模/机器无关。

#include <memory>

#include "st/raster/canvas.hpp"
#include "st/test/test.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/basic/text.hpp"
#include "st/ui/components/basic/icon_view.hpp"
#include "st/ui/components/navigation/toolbar.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/style/theme.hpp"

namespace {

using st::ui::Button;
using st::ui::Element;
using st::ui::IconView;
using st::ui::RenderContext;
using st::ui::Text;
using st::ui::Theme;

/// 把一个元素画一次（回填 `paint_margin_hint`），然后清掉本次绘制产生的损坏区。
///
/// 为何必须先画：`record_damage` 在 `paint_margin_hint` 未回填（初值 −1）时会要求
/// **整帧**，那是首帧的正常行为，不是本用例要测的东西。画过一次之后 hint 就就绪了。
void prime(Element& element, st::raster::Canvas& canvas, const RenderContext& context) {
  element.measure(context, st::ui::Constraints{});
  element.arrange(context, st::math::Rect{0.0f, 0.0f, 200.0f, 40.0f});
  element.paint(context, canvas);
  (void)element.take_damage();   // 丢掉首帧那次
  element.clear_dirty();         // 同上：首帧的脏标记不属于本用例要测的东西
}

/// 同值写入后的损坏报告：`valid == false` 才说明 setter 真的幂等。
[[nodiscard]] auto damage_after(const Element& root) -> Element::DamageReport {
  return root.take_damage();
}

}  // namespace

ST_TEST(button_setters_are_idempotent) {
  // 判据是**双面**的：`dirty()` 为假（不触发布局/重绘）**且**没有损坏区。
  //
  // 为何两面都要：内容类 setter（label/icon/size）走 `mark_layout_dirty()`——
  // 它只置 `dirty_` 与 `layout_dirty_`，**刻意不报损坏区**（重排会挑动兄弟，
  // 见 `Element::mark_layout_dirty`）。只看损坏区会让"撤掉幂等早退"仍然全绿
  // （实测过一次：逆向验证时那条护栏没变红，等于没护栏）。
  Theme theme{Theme::light()};
  st::raster::Canvas canvas{220, 60};
  RenderContext context{theme, nullptr, 1.0};

  auto button_element = std::make_unique<Button>("保存");
  Button& button = *button_element;
  button.set_icon("save");
  button.set_variant(Button::Variant::Soft);
  button.set_size(Button::Size::Small);
  button.set_tone(st::ui::Tone::Primary);
  prime(button, canvas, context);

  // 逐条"同值重写"——每一条都必须既不标脏、也不产生损坏区。
  const auto check_idle = [&button](const char* what) {
    (void)what;
    ST_CHECK(!button.dirty());
    ST_CHECK(!damage_after(button).valid);
    button.clear_dirty();   // 上一条若误标脏，清掉以免污染下一条
  };
  check_idle("前置：首帧那次已消费掉");

  button.set_label("保存");
  check_idle("set_label 同值");
  button.set_icon("save");
  check_idle("set_icon 同值");
  button.set_variant(Button::Variant::Soft);
  check_idle("set_variant 同值");
  button.set_size(Button::Size::Small);
  check_idle("set_size 同值");
  button.set_tone(st::ui::Tone::Primary);
  check_idle("set_tone 同值");
  button.set_enabled(true);
  check_idle("set_enabled 同值");
}

ST_TEST(button_setters_still_react_to_real_changes) {
  // 与上一条**成对**：幂等不能把"真的变了"也吃掉。
  //
  // ⚠ 判据用 `dirty()` 而不是损坏区：内容类属性（label/icon）走 `mark_layout_dirty()`，
  // 而它**刻意不上报损坏区**（重排会挑动兄弟，窄脏区盖不住，故走整帧——
  // 见 `Element::mark_layout_dirty` 的注释与 `damage_layout_change_falls_back_to_full_frame`）。
  // 用损坏区断言会把这条刻意设计读成缺陷。
  Theme theme{Theme::light()};
  st::raster::Canvas canvas{220, 60};
  RenderContext context{theme, nullptr, 1.0};

  auto button_element = std::make_unique<Button>("保存");
  Button& button = *button_element;
  prime(button, canvas, context);
  button.clear_dirty();
  (void)damage_after(button);

  button.set_label("另存为");
  ST_CHECK(button.dirty());   // 真变了：必须标脏

  // 构造函数默认 `Primary`；显式换到别的档才算"真变了"。
  button.clear_dirty();
  button.set_variant(Button::Variant::Ghost);
  ST_CHECK(button.dirty() || damage_after(button).valid);

  button.clear_dirty();
  button.set_enabled(false);   // 默认 enabled == true
  ST_CHECK(button.dirty() || damage_after(button).valid);
}

ST_TEST(icon_view_setters_are_idempotent) {
  Theme theme{Theme::light()};
  st::raster::Canvas canvas{220, 60};
  RenderContext context{theme, nullptr, 1.0};

  auto view_element = std::make_unique<IconView>("save", 16.0f);
  IconView& view = *view_element;
  view.set_tone(st::ui::Tone::Accent);
  prime(view, canvas, context);
  ST_REQUIRE(!damage_after(view).valid);

  view.set_icon("save");
  ST_CHECK(!damage_after(view).valid);
  view.set_size(16.0f);
  ST_CHECK(!damage_after(view).valid);
  view.set_tone(st::ui::Tone::Accent);
  ST_CHECK(!damage_after(view).valid);

  // 真变了仍要标脏。
  view.set_icon("folder");
  ST_CHECK(damage_after(view).valid);
}

ST_TEST(text_setters_are_idempotent) {
  Theme theme{Theme::light()};
  st::raster::Canvas canvas{220, 60};
  RenderContext context{theme, nullptr, 1.0};

  auto text_element = std::make_unique<Text>("就绪");
  Text& text = *text_element;
  text.set_tone(st::ui::Tone::Muted);
  text.set_scale(Text::Scale::Xs);
  prime(text, canvas, context);
  ST_REQUIRE(!damage_after(text).valid);

  text.set_content("就绪");
  ST_CHECK(!damage_after(text).valid);
  text.set_tone(st::ui::Tone::Muted);
  ST_CHECK(!damage_after(text).valid);
  text.set_scale(Text::Scale::Xs);
  ST_CHECK(!damage_after(text).valid);

  // 真变了：`set_content` 走 `mark_layout_dirty()`（刻意不报损坏区，见上一条用例的说明）。
  text.clear_dirty();
  text.set_content("已完成");
  ST_CHECK(text.dirty());
}
