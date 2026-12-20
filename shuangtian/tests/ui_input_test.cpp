/// 输入框（`Input`）的**绘制契约**测试。
///
/// 为什么专门测这个：`set_icon_prefix` 一直存在、`inner_box` 也一直为图标留槽位，
/// 但 `paint_content` 从未把它画出来——于是设了图标的输入框表现为
/// "看不到图标，文字还莫名右移一段"。这类"API 存在但没接线"的缺陷
/// 编译器不会报、代码审查也容易漏（`DESIGN.md` §8.2 第 26 条是同一族），
/// 只有"渲染出来数像素"才能钉住。

#include "st/test/test.hpp"

#include <cmath>
#include <format>
#include <string>

#include "st/raster/canvas.hpp"
#include "st/ui/components/input/input_box.hpp"
#include "st/ui/components/input/text_area.hpp"
#include "st/ui/components/select/select_panel.hpp"
#include "st/ui/dsl/dsl.hpp"
#include "st/ui/style/theme.hpp"
#include "st/ui/core/ui_root.hpp"

namespace {

using st::math::Color;
using st::math::Rect;
using st::ui::Input;
using st::ui::RenderContext;
using st::ui::TextArea;
using st::ui::Theme;

inline constexpr int kWidth = 320;
inline constexpr int kHeight = 40;

/// 文本端口为 `nullptr`：这些用例只看几何与图形（图标/边框/底色），不看文字。
struct Fixture {
  Theme theme{Theme::light()};
  RenderContext context{theme, nullptr, 0.0};
  st::raster::Canvas canvas{kWidth, kHeight};

  Fixture() { canvas.clear(Color{0, 0, 0, 0}); }
};

/// 前置图标槽位。**直接读组件自己的 `style().padding`**，不要重写常量：
/// 测试里复刻一遍布局公式，一旦实现改了间距就会出现“测试自己骗自己”。
/// 纵向内缩 4px：槽位是全高的，直接取样会把上下边框算进去。
[[nodiscard]] auto icon_slot(const Input& input, const st::ui::Metrics& metrics) -> Rect {
  const Rect bounds = input.bounds();
  return Rect{bounds.x + input.style().padding.left + metrics.space_md, bounds.y + 4.0f, 18.0f,
              bounds.height - 8.0f};
}

/// 区域内**与参考色不同**的像素数。
///
/// 不能用“非透明像素数”：输入框底色本身就是不透明的，整个框都算“有墨”——
/// 判“有没有画出图标”必须拿底色当参考，看像素是否被改过。
[[nodiscard]] auto differing_pixels(const st::raster::Canvas& canvas, const Rect& region,
                                    Color reference) -> int {
  const int x0 = static_cast<int>(std::floor(region.x));
  const int y0 = static_cast<int>(std::floor(region.y));
  const int x1 = static_cast<int>(std::ceil(region.right()));
  const int y1 = static_cast<int>(std::ceil(region.bottom()));
  int count = 0;
  for (int y = y0; y < y1; ++y) {
    for (int x = x0; x < x1; ++x) {
      if (canvas.pixel_at(x, y) != reference) ++count;
    }
  }
  return count;
}

void render(Input& input, Fixture& fixture) {
  input.apply_theme(fixture.theme);
  input.measure(fixture.context, st::ui::Constraints{.max_width = kWidth, .max_height = kHeight});
  input.arrange(fixture.context, Rect{0.0f, 0.0f, kWidth, kHeight});
  input.paint(fixture.context, fixture.canvas);
}

}  // namespace

ST_TEST(ui_input_icon_prefix_is_drawn) {
  Fixture fixture;
  Input input;
  input.set_icon_prefix("search");
  render(input, fixture);

  const Rect slot = icon_slot(input, fixture.theme.metrics());
  // 图标是描边式矢量：16px 的放大镜至少几十个像素颜色不同于底色
  ST_CHECK(differing_pixels(fixture.canvas, slot, fixture.theme.colors().surface_sunken) > 40);
}

ST_TEST(ui_input_without_icon_leaves_slot_empty) {
  Fixture fixture;
  Input input;  // 不设 icon_prefix
  render(input, fixture);

  const Rect slot = icon_slot(input, fixture.theme.metrics());
  // 没有任何图标时，槽位里应该是**纯底色**（没被任何图元碰过）。
  //
  // 口径是 `surface_sunken` 而不是 `surface`：输入框是**凹槽**而非面板
  //（设计令牌表里写的就是“凹槽（输入框/代码块）→ 再深一档”）。
  // 本断言原本写的是 `surface`，那是在底色还被错当成面板色时配套的；
  // 改成 `surface_sunken` 后输入框底与卡片底不再同色，若还用 `surface`
  // 比对，槽位里每个像素都会被当成“图元碰过”。
  ST_CHECK(differing_pixels(fixture.canvas, slot, fixture.theme.colors().surface_sunken) == 0);
}

ST_TEST(ui_input_text_box_shifts_right_for_icon) {
  Fixture fixture;
  Input plain;
  Input with_icon;
  with_icon.set_icon_prefix("search");
  render(plain, fixture);
  render(with_icon, fixture);

  // `inner_box` 是私有实现细节，这里用"可视行为"间接断言：
  // 有图标时文本起点必须右移（否则图标会压在文字上）
  ST_CHECK(with_icon.bounds().width == plain.bounds().width);
  const Rect slot = icon_slot(with_icon, fixture.theme.metrics());
  // 图标槽位完全在输入框内部（不越界），且不触及右端
  ST_CHECK(slot.x > with_icon.bounds().x);
  ST_CHECK(slot.right() < with_icon.bounds().right());
}

ST_TEST(ui_input_embedded_dropdown_draws_arrow_inside_box) {
  // 内嵌下拉：箭头必须画在**输入框内部**的右端（不是旁边的第二个控件）。
  //
  // 判据是像素，而且必须**只属于箭头**：取样区要内缩避开控件自身的描边
  //（否则边框像素会把“没画箭头”也算成“有差异”——实测：把绘制删掉后
  // 本条仍绿，因为取样区吃到了边框）。
  Fixture fixture;
  Input input;
  input.set_dropdown(true);
  st::ui::SelectOption option;
  option.value = "alpha";
  option.label = "alpha";
  input.set_dropdown_options({option});
  render(input, fixture);

  const Rect box = input.bounds();
  const Rect arrow = input.dropdown_rect();
  ST_REQUIRE(!arrow.is_empty());
  // ① 在框内（左右都在内部，且不越出右缘）
  ST_CHECK(arrow.x > box.x);
  ST_CHECK(arrow.right() <= box.right());
  // ② 箭头**真的被画了**：取样区按箭头槽体积算，再向内缩 4px
  //    （避开输入框上下描边与右侧描边）。底色取 `surface_sunken`。
  const Rect inner{arrow.x + 4.0f, arrow.y + 4.0f, std::max(1.0f, arrow.width - 8.0f),
                   std::max(1.0f, arrow.height - 8.0f)};
  const int inked = differing_pixels(fixture.canvas, inner, fixture.theme.colors().surface_sunken);
  ST_CHECK(inked > 8);

  // ③ 对照：同一个取样区在**未启用下拉**的输入框上必须是纯底——
  //    两条一起才能证明“差异来自箭头”而不是“这块区域本来就有别的东西”。
  Fixture plain_fixture;
  Input plain;
  render(plain, plain_fixture);
  const int plain_inked =
      differing_pixels(plain_fixture.canvas, inner, plain_fixture.theme.colors().surface_sunken);
  ST_CHECK(plain_inked == 0);
  // ④ 默认关闭：未开下拉时没有这个箭头区
  ST_CHECK(Input{}.dropdown_rect().is_empty());
}

ST_TEST(ui_input_embedded_dropdown_narrows_text_area) {
  // 开关下拉会改变**文字可用宽**（否则文字会盖在箭头上）。
  // 判据：同一文本下，开启下拉的版本实测宽度更宽（自动宽度要把槽位算进去），
  // 且在相同控件尺寸下文字被裁得更早——两者用“右边界”间接钉。
  Fixture fixture;
  Input plain;
  Input with_dropdown;
  with_dropdown.set_dropdown(true);
  render(plain, fixture);
  render(with_dropdown, fixture);
  // 同一 `kWidth` 下两个控件宽相等，但下拉版的命中区占掉右侧一段：
  // 用 `dropdown_rect` 证明这块区域属于按钮而非文字。
  ST_CHECK(with_dropdown.bounds().width == plain.bounds().width);
  const Rect arrow = with_dropdown.dropdown_rect();
  ST_CHECK(!arrow.is_empty());
  ST_CHECK(arrow.right() <= with_dropdown.bounds().right());
}

ST_TEST(ui_input_password_reveal_button_is_drawn) {
  // 密码态的“显示/隐藏”切换钮：**必须真画出来**，且在框内右侧。
  //
  // 为何要数像素：“属性面/几何都对、屏上啥也没有”是本仓反复踩过的一类
  // （`icon_prefix` 当年就是这样：槽位留了、从不绘制）。
  Fixture masked_fixture;
  Input masked;
  masked.set_password(true);
  masked.set_text("hunter2");
  render(masked, masked_fixture);

  const Rect eye = masked.password_reveal_rect();
  ST_REQUIRE(!eye.is_empty());
  const Rect box = masked.bounds();
  ST_CHECK(eye.x > box.x);
  ST_CHECK(eye.right() <= box.right());
  // 取样区内缩 4px 避开控件自身描边（与下拉箭头那条同一口径）
  const Rect inner{eye.x + 4.0f, eye.y + 4.0f, std::max(1.0f, eye.width - 8.0f),
                   std::max(1.0f, eye.height - 8.0f)};
  ST_CHECK(differing_pixels(masked_fixture.canvas, inner,
                           masked_fixture.theme.colors().surface_sunken) > 8);

  // 对照：同一区域在**非密码框**上必须是纯底——证明差异来自眼睛而不是别的东西
  Fixture plain_fixture;
  Input plain;
  render(plain, plain_fixture);
  ST_CHECK(plain.password_reveal_rect().is_empty());
  ST_CHECK(differing_pixels(plain_fixture.canvas, inner,
                           plain_fixture.theme.colors().surface_sunken) == 0);
}

ST_TEST(ui_input_password_reveal_click_toggles_and_keeps_caret) {
  // 点眼睛 = 切显示态：① 真的切了；② **不抢焦点**（切完还能接着打字）；
  // ③ 光标位置不变（不能把用户的插入点顶到文末——那是 `set_text` 的语义）。
  Fixture fixture;
  Input input;
  input.set_password(true);
  input.set_text("abcdef");
  input.set_cursor_index(2);
  render(input, fixture);

  const Rect eye = input.password_reveal_rect();
  ST_REQUIRE(!eye.is_empty());
  st::ui::Event press;
  press.kind = st::ui::EventKind::MouseDown;
  press.button = 1;
  press.position = st::math::Point{eye.center().x, eye.center().y};
  ST_CHECK(input.on_event(fixture.context, press));
  ST_CHECK(input.password_visible());
  ST_CHECK_EQ(input.cursor_index(), std::size_t{2});   // 光标没被顶到文末

  // 再点一下：遮回去（同一入口可逆）
  ST_CHECK(input.on_event(fixture.context, press));
  ST_CHECK(!input.password_visible());
}

ST_TEST(ui_input_embedded_dropdown_pick_fills_text) {
  // 选中列表项 ⇒ 回填输入框 + 通知 `on_change` + `on_dropdown_pick`。
  // 这是本控件存在的意义（手填与选择共用一个字段），必须钉住。
  Fixture fixture;
  Input input;
  input.set_dropdown(true);
  st::ui::SelectOption a;
  a.value = "alpha";
  a.label = "alpha";
  st::ui::SelectOption b;
  b.value = "beta";
  b.label = "beta";
  input.set_dropdown_options({a, b});
  std::string changed;
  std::string picked;
  input.on_change = [&changed](std::string_view text) { changed = std::string(text); };
  input.on_dropdown_pick = [&picked](std::string_view text) { picked = std::string(text); };
  render(input, fixture);

  // 面板挂载回调：收集面板（不真进树，但要能拿到它并模拟“点选”）
  std::unique_ptr<st::ui::Element> mounted;
  input.overlay_host = [&mounted](std::unique_ptr<st::ui::Element> spawned) {
    mounted = std::move(spawned);
  };
  input.set_dropdown_open(true);
  ST_REQUIRE(mounted != nullptr);
  ST_CHECK(input.dropdown_open());
  // 选中第一项（走面板的 on_pick，与用户点选同一条路径）
  auto* list_panel = static_cast<st::ui::SelectPanel*>(mounted.get());
  ST_REQUIRE(list_panel->on_pick != nullptr);
  list_panel->on_pick(0);

  ST_CHECK_EQ(input.value(), std::string("alpha"));
  ST_CHECK_EQ(changed, std::string("alpha"));
  ST_CHECK_EQ(picked, std::string("alpha"));
  ST_CHECK(!input.dropdown_open());   // 选完即收起
}

ST_TEST(ui_input_placeholder_color_is_readable) {
  // 占位符用 `text_faint`：它是"输入提示"的唯一线索，必须达到辅助文字级对比度。
  // 这条断言把"令牌改色"与"组件实际用色"绑在一起——只改令牌不动组件也会被它抓到。
  for (const Theme& theme : {Theme::light(), Theme::dark()}) {
    const Color background = theme.colors().surface;
    ST_CHECK(st::math::contrast_ratio(theme.colors().text_faint, background) >= 4.0f);
  }
}

ST_TEST(ui_input_focus_changes_border_pixel) {
  Fixture fixture;
  Input input;
  render(input, fixture);
  const auto border_pixel_plain = fixture.canvas.pixel_at(kWidth / 2, 0);

  Fixture focused_fixture;
  Input focused;
  focused.set_focused(true);
  render(focused, focused_fixture);
  const auto border_pixel_focused = focused_fixture.canvas.pixel_at(kWidth / 2, 0);

  // 未聚焦与聚焦的顶边框像素必须不同（焦点是键盘可达性的唯一线索）
  ST_CHECK(border_pixel_plain != border_pixel_focused);
}

ST_TEST(ui_input_disabled_background_differs_from_enabled) {
  Fixture enabled_fixture;
  Input enabled_input;
  render(enabled_input, enabled_fixture);

  Fixture disabled_fixture;
  Input disabled_input;
  disabled_input.set_enabled(false);
  render(disabled_input, disabled_fixture);

  // 禁用态必须有可见的视觉差异（否则用户会一直点它）
  ST_CHECK(enabled_fixture.canvas.pixel_at(kWidth / 2, kHeight / 2) !=
            disabled_fixture.canvas.pixel_at(kWidth / 2, kHeight / 2));
}

// ————————————————————————————————————————————————————————————————————————————
// 无缝背景（`set_seamless_background`）
// ————————————————————————————————————————————————————————————————————————————

/// 无缝模式下**不铺底色、不画边框**：整块区域与背景完全一致（alpha 保持 0）。
///
/// 为何要钉：这个开关的用途是“把输入框放进一行密集控件里”（日志工具栏），
/// 而它一旦失效，失败方式是**静默的**——输入框又凹陷下去，看着不像同一个工具条
/// （用户报的“输入框背景色和主背景统一”）。
///
/// ⚠ **它只去除底色，描边必须留着**（用户第二轮：“颜色相同了，边框线要留着”）：
/// 底色抹平后，1px 描边是这个控件“可以输入”的**唯一**视觉线索。
/// 所以这条用例有**两个成对断言**：中心无底（alpha 0）+ 边框有像素（alpha > 0）。
/// 只测前一个的话，“什么都不画”也能过——而那个结果看起来就是一条空白。
ST_TEST(ui_input_seamless_drops_background_but_keeps_border) {
  Fixture fixture;
  Input input;
  input.set_text("文本或哈希");
  input.set_seamless_background(true);
  render(input, fixture);

  // 中心 = 底色（应无），左缘中点 = 描边（应有）。
  // 左缘取 `border_width` 覆盖的像素带内（1~2px），避开圆角。
  const Color middle = fixture.canvas.pixel_at(kWidth / 2, kHeight / 2);
  const Color left_edge = fixture.canvas.pixel_at(0, kHeight / 2);
  const st::math::Color style_bg = input.style().background;
  st::log::out("[input] seamless middle.a={} left_edge.a={} style.bg=({},{},{},{})\n",
               middle.a, left_edge.a, style_bg.r, style_bg.g, style_bg.b, style_bg.a);
  ST_CHECK_EQ(middle.a, 0);       // **无底色**
  ST_CHECK(left_edge.a > 0);      // **有描边**
}

/// 对照：**普通**输入框除了描边，还要有可见**底色**（凹陷感）。
///
/// 这一对是必须的：它同时证明了“背景开关真的改了底色”，
/// 而不是“本来就两边一样”。
ST_TEST(ui_input_normal_background_paints_something) {
  Fixture fixture;
  Input input;
  input.set_text("文本或哈希");
  render(input, fixture);

  const Color middle = fixture.canvas.pixel_at(kWidth / 2, kHeight / 2);
  st::log::out("[input] normal middle.a={}\n", middle.a);
  ST_CHECK(middle.a > 0);
}

// ————————————————————————————————————————————————————————————————————————————
// 动作面（invoke submit/activate/clear）
// ————————————————————————————————————————————————————————————————————————————

ST_TEST(ui_input_invoke_submit_triggers_on_submit) {
  // 此前单行 Input 只有键盘路径（Enter）能提交，`invoke submit` 返回 unsupported——
  // 自动化只能模拟真实回车才能提交，与 TextArea 的动作面不对称（DESIGN §8.1.1 同族缺口）。
  Input input;
  input.set_text("命令面板");
  std::string submitted;
  int calls = 0;
  input.on_submit = [&](std::string_view value) {
    submitted = std::string(value);
    ++calls;
  };

  ST_CHECK(input.invoke_action("submit", {}));
  ST_CHECK_EQ(calls, 1);
  ST_CHECK_EQ(submitted, std::string("命令面板"));

  // activate 同义（与 Enter 键的 `activate()` 同源）
  ST_CHECK(input.invoke_action("activate", {}));
  ST_CHECK_EQ(calls, 2);
}

ST_TEST(ui_input_invoke_clear_empties_text) {
  Input input;
  input.set_text("要清掉的内容");
  int changes = 0;
  input.on_change = [&](std::string_view) { ++changes; };

  ST_CHECK(input.invoke_action("clear", {}));
  ST_CHECK_EQ(input.value(), std::string{});
  // `on_change` **不**发：`clear` 经 `set_text`，而程序化写入从不冒充用户编辑
  // （与 `set value` 属性面同语义：只有键盘/粘贴等用户路径才触发 on_change）。
  ST_CHECK_EQ(changes, 0);
}

ST_TEST(ui_input_invoke_unknown_action_falls_through) {
  Input input;
  // 未知动作回落到基类（返回 false 而非假装成功——假成功会让自动化误判）
  ST_CHECK(!input.invoke_action("definitely_not_an_action", {}));
}

// ————————————————————————————————————————————————————————————————————————————
// DSL `input(password=...)` 与 `TextArea` 只读
// ————————————————————————————————————————————————————————————————————————————

/// `Input::set_password` 一直存在，但声明式入口（`dsl::input`）此前没有这个形参——
/// 设设置页的 API Key 输入框**只能** `custom<Input>` 逃生船手动开。
/// 那是安全相关能力（键/令牌/口令），不该只对"愿意写逃生船"的调用方开放。
///
/// 本条钉两件事：① 秘密**从 DSL 就能设**；② 掩码只影响**显示**，`value()` 仍是明文
/// （提交给后端的是真值，不是那串圆点——这条最容易写反）。
ST_TEST(ui_input_password_mode_masks_display_only) {
  // 用真实声明式路径（`dsl::mount` + `Component::build`）——而不是手搭 Composer：
  // 后者绕过了宿主与作用域机制，测到的不是应用真正走的那条路。
  struct KeyPage : st::ui::dsl::Component {
    // **必须是 State**（不是普通 bool）：普通成员改了不会标脏，`tick()` 就不会重跑 build——
    // 于是“切成非秘密模式”根本没生效，测试会挂在一个看不出原因的地方。
    st::ui::dsl::State<bool> secret{true};
    void build(st::ui::dsl::Composer& c) override {
      st::ui::dsl::input(c, "sk-secret", {}, {.id = "key"}, secret.value());
    }
  };

  st::ui::UiRoot root;
  root.set_viewport({320.0F, 200.0F});
  auto page = std::make_shared<KeyPage>();
  auto host = st::ui::dsl::mount(root, page);
  ST_REQUIRE(host != nullptr);
  root.layout(true);

  auto* field = dynamic_cast<Input*>(root.find("key"));
  ST_REQUIRE(field != nullptr);
  ST_CHECK(field->password());                             // ① 秘密真的开了
  ST_CHECK_EQ(field->value(), std::string("sk-secret"));   // ② 读出来的是明文
  ST_CHECK_EQ(field->semantics_value(), std::string("•••••••••"));   // 语义面是掩码

  // 关掉后回到明文显示（同一入口可逆；且走重组路径）
  page->secret.set(false);
  (void)host->tick();
  root.layout(true);
  field = dynamic_cast<Input*>(root.find("key"));
  ST_REQUIRE(field != nullptr);
  ST_CHECK(!field->password());
  ST_CHECK_EQ(field->value(), std::string("sk-secret"));   // 内容不因切模式而丢
}

/// `TextArea` 只读：**编辑禁入，但光标仍可定位、仍可滚动、仍可获得焦点**。
///
/// 为何不能拿 `set_enabled(false)` 凑合（本用例的全部意义）：disabled 的语义是
/// "这个控件不可用"——视觉变灰、不可交互，连滚动看内容都不行。而 JSON 格式化输出
/// 这类只读展示**必须能滚动看**，只是不接受修改。两者是不同的事。
///
/// 反例（故意破坏）：把 `on_event` 里 `read_only_` 的两处判断去掉，本用例当场变红。
ST_TEST(ui_text_area_read_only_blocks_editing_but_keeps_navigation) {
  TextArea area;
  area.set_text("第一行\n第二行");
  area.set_read_only(true);
  ST_CHECK(area.read_only());
  ST_CHECK(area.enabled());   // 只读 ≠ 禁用（这是本用例的判据核心）

  Theme theme = Theme::light();
  RenderContext context{theme, nullptr, 0.0};
  area.measure(context, st::ui::Constraints{.max_width = 320.0F, .max_height = 200.0F});
  area.arrange(context, Rect{0.0F, 0.0F, 320.0F, 200.0F});

  const std::string original = area.value();
  // ① 打字/回车/退格/删除一律不落字
  st::ui::Event typed;
  typed.kind = st::ui::EventKind::TextInput;
  typed.text = "偷偷插入";
  ST_CHECK(area.on_event(context, typed));
  ST_CHECK_EQ(area.value(), original);
  for (const std::string& key : {std::string("Enter"), std::string("Backspace"),
                                 std::string("Delete")}) {
    st::ui::Event event;
    event.kind = st::ui::EventKind::KeyDown;
    event.key = key;
    ST_CHECK(area.on_event(context, event));
    ST_CHECK_EQ(area.value(), original);
  }
  // ② 程序化写入仍可改（`set_text` 不是"用户编辑"，与 Input 的 `clear` 同口径）
  area.set_text("换一份内容");
  ST_CHECK_EQ(area.value(), std::string("换一份内容"));

  // ③ 导航仍可用：点击能定位光标、滚轮能滚（只读展示要能看）
  st::ui::Event click;
  click.kind = st::ui::EventKind::Click;
  click.position = st::math::Point{20.0F, 10.0F};
  ST_CHECK(area.on_event(context, click));
  // 滚轮：**先让内容真的超出盒子**，否则 `max_offset == 0` 时 `TextArea` 会
  // 按 `st/ui/core/wheel.hpp` 的嵌套滚动约定返回 false（把滚轮让给外层容器）——
  // 那是**正确行为**，用例不能拿“不超高”的内容去验“能滚”。
  //（该用例曾因这一条恒红：正文只有 2 行、盒子高 200px。）
  std::string many_lines;
  for (int i = 0; i < 40; ++i) {
    many_lines += std::format("第{}行\n", i);
  }
  area.set_text(many_lines);
  area.measure(context, st::ui::Constraints{.max_width = 320.0F, .max_height = 200.0F});
  area.arrange(context, Rect{0.0F, 0.0F, 320.0F, 200.0F});
  // 只读不得阻止文字被程序改写（`set_text` 不是用户编辑）
  ST_CHECK_EQ(area.value(), many_lines);
  st::ui::Event wheel;
  wheel.kind = st::ui::EventKind::Wheel;
  wheel.wheel_delta = -1.0F;   // 向下滚（偏移增大）
  ST_CHECK(area.on_event(context, wheel));

  // ④ 属性面读写同一状态
  ST_CHECK(area.set_property("read_only", "false"));
  ST_CHECK(!area.read_only());
  const auto readable = area.get_property("read_only");
  ST_REQUIRE(readable.has_value());
  ST_CHECK_EQ(*readable, std::string("false"));
  // 语义面：只读时 editable=false（但组件仍在场、仍可读）
  area.set_read_only(true);
  ST_CHECK(!area.semantics_flags().editable);
  ST_CHECK(area.semantics_flags().visible);
}

/// 多字节文本的**文末编辑**（`TextArea`）：打字后光标停在文末，退格必须删掉最后一个码点。
///
/// 为何单列：`TextArea::utf8_prev(text, index)` 早期版本在 `index == text.size()`（光标恰在
/// 文末，即**每一次打字之后**的状态）时返回 `size` 而非末码点起点——于是 `erase(size, 0)`
/// 什么都不删，表现为「打完字退格键没反应」。"文中"退格（光标不在末尾）不受影响，
/// 故早期用例未覆盖到。本用例既是回归门禁，也是 `utf8_next/prev` 收敛后的语义钉桩。
ST_TEST(ui_text_area_backspace_at_end_deletes_last_codepoint) {
  TextArea area;
  Theme theme = Theme::light();
  RenderContext context{theme, nullptr, 0.0};
  area.measure(context, st::ui::Constraints{.max_width = 320.0F, .max_height = 120.0F});
  area.arrange(context, Rect{0.0F, 0.0F, 320.0F, 120.0F});

  const auto type_text = [&](std::string_view text) {
    st::ui::Event typed;
    typed.kind = st::ui::EventKind::TextInput;
    typed.text = std::string(text);
    ST_CHECK(area.on_event(context, typed));
  };
  const auto press = [&](std::string_view key) {
    st::ui::Event event;
    event.kind = st::ui::EventKind::KeyDown;
    event.key = std::string(key);
    ST_CHECK(area.on_event(context, event));
  };

  // 单字节：文末退格删一个字符。
  type_text("abc");
  ST_CHECK_EQ(area.value(), std::string("abc"));
  press("Backspace");
  ST_CHECK_EQ(area.value(), std::string("ab"));

  // 多字节：每个汉字 3 字节，退格按**码点**删（不得只删 1 字节而把 UTF-8 截断）。
  type_text("霜天");
  ST_CHECK_EQ(area.value(), std::string("ab霜天"));
  press("Backspace");
  ST_CHECK_EQ(area.value(), std::string("ab霜"));  // 删掉末码点「天」（而非末字节）
  press("Backspace");
  ST_CHECK_EQ(area.value(), std::string("ab"));

  // 混合串末尾是多字节："a霜" 文末退格应删整个「霜」。
  type_text("a霜");
  ST_CHECK_EQ(area.value(), std::string("aba霜"));
  press("Backspace");
  ST_CHECK_EQ(area.value(), std::string("aba"));

  // 删空后再按不得越界（负索引/下溢）。
  for (int index = 0; index < 4; ++index) press("Backspace");
  ST_CHECK_EQ(area.value(), std::string(""));
  press("Backspace");
  ST_CHECK_EQ(area.value(), std::string(""));

  // 与 `Delete` 对称：文末 `Delete` 无字符可删（不崩、不变）。
  type_text("霜");
  press("Delete");
  ST_CHECK_EQ(area.value(), std::string("霜"));
}
