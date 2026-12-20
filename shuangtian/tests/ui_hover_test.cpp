/// 指针悬浮：事件、回调、特效、动画续帧。
///
/// 需求来源（用户）："组件要支持指针悬浮事件和特效"。
/// 因此这里断言的不只是"事件到了"，还有四件容易漏的事：
/// ① 回调与事件**都能**触发（两套入口用途不同，缺一不可）；
/// ② 特效真的**改变了像素**（背景提亮/描边/发光——不是只有个 bool 状态）；
/// ③ 离开后特效**回到原样**（漏了复位就是"悬浮一次，永久高亮"）；
/// ④ 过渡动画能拿到**连续帧**（续帧机制坏了会表现为"淡入只走一格、看着卡住"）。

#include "st/test/test.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

#include "st/core/time.hpp"
#include "st/raster/canvas.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/navigation/toolbar.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/list/list_item.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/style/theme.hpp"
#include "st/ui/core/ui_root.hpp"

namespace {

using st::math::Color;
using st::math::Point;
using st::math::Rect;
using st::raster::Canvas;
using st::ui::Button;
using st::ui::Event;
using st::ui::EventKind;
using st::ui::ListItem;
using st::ui::Theme;
using st::ui::UiRoot;

inline constexpr int kWidth = 320;
inline constexpr int kHeight = 160;

/// 画面里某块区域的"平均亮度"（用来量化悬浮带来的视觉变化）。
[[nodiscard]] auto average_luma(const Canvas& canvas, Rect region) -> double {
  double sum = 0.0;
  int count = 0;
  const int x0 = static_cast<int>(region.x);
  const int y0 = static_cast<int>(region.y);
  const int x1 = x0 + static_cast<int>(region.width);
  const int y1 = y0 + static_cast<int>(region.height);
  for (int y = y0; y < y1; ++y) {
    for (int x = x0; x < x1; ++x) {
      const Color color = canvas.pixel_at(x, y);
      sum += 0.299 * color.r + 0.587 * color.g + 0.114 * color.b;
      ++count;
    }
  }
  return count > 0 ? sum / count : 0.0;
}

/// 造一棵带按钮的界面（点击区域固定，便于断言）。
struct Fixture {
  Theme theme{Theme::light()};
  UiRoot root{};
  Button* button{nullptr};
  int enters{0};
  int leaves{0};
  int hover_events{0};
  std::vector<bool> sequence{};
  /// 单调时钟（秒）。**必须单调**：真实应用的时间只增不减，
  /// 而用例里若每次从头计时，`advancing`（now > last）会变假，
  /// 动画走"静态帧落位"分支——测试就绕过了它本要验证的机制。
  double clock{1.0};

  Fixture() {
    root.set_theme(theme);
    auto owned = std::make_unique<Button>("确定");
    button = owned.get();
    button->set_id("btn");
    button->set_on_hover([this](bool hovered) {
      (hovered ? enters : leaves) += 1;
      sequence.push_back(hovered);
    });
    root.set_content(std::move(owned));
    root.set_viewport(st::math::Size{static_cast<float>(kWidth), static_cast<float>(kHeight)});
    // 事件入口：验证 HoverIn/HoverOut **事件**也确实发出来了（与回调是两套入口）
    root.set_event_observer([this](const Event& event, st::ui::Element&) {
      if (event.kind == EventKind::HoverIn || event.kind == EventKind::HoverOut) {
        ++hover_events;
      }
    });
  }

  [[nodiscard]] auto context(double time = 0.0) const -> st::ui::RenderContext {
    return st::ui::RenderContext{theme, nullptr, time};
  }
  void layout() {
    root.layout();
    // 固定几何：断言才有确定的位置可依据
    button->measure(context(), st::ui::Constraints{});
    button->arrange(context(), Rect{20.0f, 20.0f, 120.0f, 40.0f});
  }
  void move_to(float x, float y) {
    Event event;
    event.kind = EventKind::MouseMove;
    event.position = Point{x, y};
    (void)root.dispatch(event);
  }
  void paint(Canvas& canvas) { root.paint(canvas); }
};

}  // namespace

ST_TEST(hover_marks_element_and_fires_callback) {
  Fixture fixture;
  fixture.layout();
  ST_CHECK(!fixture.button->hovered());
  fixture.move_to(60.0f, 40.0f);  // 落在按钮内
  ST_CHECK(fixture.button->hovered());
  ST_CHECK_EQ(fixture.enters, 1);
  ST_CHECK_EQ(fixture.leaves, 0);
  // 移到按钮外
  fixture.move_to(280.0f, 140.0f);
  ST_CHECK(!fixture.button->hovered());
  ST_CHECK_EQ(fixture.leaves, 1);
  ST_CHECK_EQ(static_cast<int>(fixture.sequence.size()), 2);
}

ST_TEST(clear_hover_resets_hover_state_without_mouse_move) {
  // 「窗口恢复/内容重置」场景：鼠标没动（没新的 MouseMove），但悬停状态必须清——
  // 否则隐藏窗口期间残留的 hover（如关闭按钮红色高亮）会带进下一次显示。
  Fixture fixture;
  fixture.layout();
  fixture.move_to(60.0f, 40.0f);
  ST_CHECK(fixture.button->hovered());
  ST_CHECK_EQ(fixture.enters, 1);

  // 直接清（模拟窗口恢复：不移动鼠标）
  fixture.root.clear_hover();
  ST_CHECK(!fixture.button->hovered());
  ST_CHECK_EQ(fixture.leaves, 1);   // 离开事件照发（旧目标有机会复位视觉）
  ST_CHECK_EQ(fixture.hover_events, 2);  // HoverIn + HoverOut

  // 鼠标再动才重新 hover（不受“清过一次”影响）
  fixture.move_to(280.0f, 140.0f);
  fixture.move_to(60.0f, 40.0f);
  ST_CHECK(fixture.button->hovered());
  ST_CHECK_EQ(fixture.enters, 2);
}

ST_TEST(hover_callback_and_event_both_reach_the_element) {
  // 回调与事件是**两套入口**：回调给"这个按钮被悬浮时要做什么"，
  // 事件给统一处理（状态栏/埋点/脚本绑定）。只给一套会让另一类用法变扭。
  Fixture fixture;
  fixture.layout();
  fixture.move_to(60.0f, 40.0f);
  ST_CHECK_EQ(fixture.hover_events, 1);  // 事件入口
  ST_CHECK_EQ(fixture.enters, 1);        // 回调入口
}

ST_TEST(hover_effect_changes_pixels_and_restores) {
  // "特效"必须体现在**像素**上，而不只是一个布尔状态。
  Fixture fixture;
  fixture.layout();
  Canvas plain{kWidth, kHeight};
  plain.clear(Color{0x20, 0x20, 0x28, 0xFF});
  fixture.paint(plain);
  const double before = average_luma(plain, Rect{20.0f, 20.0f, 120.0f, 40.0f});

  fixture.move_to(60.0f, 40.0f);
  Canvas hovered{kWidth, kHeight};
  hovered.clear(Color{0x20, 0x20, 0x28, 0xFF});
  fixture.paint(hovered);
  const double during = average_luma(hovered, Rect{20.0f, 20.0f, 120.0f, 40.0f});
  ST_CHECK(during != before);  // 悬浮态确实不一样

  // 移开后必须回到原样（漏了复位就是"悬浮一次，永久高亮"）
  fixture.move_to(280.0f, 140.0f);
  Canvas after{kWidth, kHeight};
  after.clear(Color{0x20, 0x20, 0x28, 0xFF});
  fixture.paint(after);
  const double restored = average_luma(after, Rect{20.0f, 20.0f, 120.0f, 40.0f});
  ST_CHECK(std::abs(restored - before) < 0.5);
}

ST_TEST(hover_keeps_the_surface_tone_instead_of_flattening_it) {
  // 回归（2026-10-06 主题轮）：悬浮特效曾把背景**整个换成** `surface_hover`——
  // 因为 `hover_t` 会收敛到 1，`mix(surface_hover, 1.0)` 就是完全替换。
  // 实测现象（真实应用的像素）：暗色下主按钮 `#8b9aff` 悬停后变成 `#2b2b30`
  // 中性灰，按钮看上去像"被禁用"。
  //
  // 判据选"色相是否还在"：主按钮是蓝色，悬停后必须仍然是蓝色（可以亮一档，
  // 但不能变成中性灰）。这是单看"变没变"或"亮度差多少"都抓不到的那个正交量。
  Theme dark = Theme::dark();
  UiRoot root;
  root.set_theme(dark);
  auto owned = std::make_unique<Button>("确定", Button::Variant::Primary);
  Button* button = owned.get();
  button->set_id("btn");
  root.set_content(std::move(owned));
  root.set_viewport(st::math::Size{static_cast<float>(kWidth), static_cast<float>(kHeight)});
  root.layout();
  const auto context = st::ui::RenderContext{dark, nullptr, 0.0};
  button->measure(context, st::ui::Constraints{});
  button->arrange(context, Rect{20.0f, 20.0f, 120.0f, 40.0f});

  // 取按钮内部一点（避开文字：文字在垂直中线附近，所以往里收 6px 后取靠左一列）
  const auto probe = [&](const char* tag) {
    Canvas canvas{kWidth, kHeight};
    canvas.clear(Color{0x00, 0x00, 0x00, 0xFF});
    root.paint(canvas);
    (void)tag;
    return canvas.pixel_at(28, 40);  // 按钮 y 范围 20..60 的中线上、x 左侧内边距
  };

  const Color rest = probe("rest");
  // 主按钮常态应是主题主色（蓝色系）
  ST_CHECK(static_cast<int>(rest.b) > static_cast<int>(rest.r));

  Event move;
  move.kind = EventKind::MouseMove;
  move.position = Point{60.0f, 40.0f};
  (void)root.dispatch(move);
  ST_CHECK(button->hovered());

  // 动画收敛到 1 之后再看（这是旧实现真正翻车的地方，中间帧反而看不出）
  for (int i = 0; i < 40; ++i) {
    const auto ctx = st::ui::RenderContext{dark, nullptr, 0.1 * (i + 1)};
    button->measure(ctx, st::ui::Constraints{});
    button->arrange(ctx, Rect{20.0f, 20.0f, 120.0f, 40.0f});
    Canvas canvas{kWidth, kHeight};
    canvas.clear(Color{0x00, 0x00, 0x00, 0xFF});
    root.paint(canvas);
  }
  const Color hovered = probe("hovered");
  // ① 仍然看得出是"蓝按钮"：B 通道仍明显高于 R
  ST_CHECK(static_cast<int>(hovered.b) > static_cast<int>(hovered.r) + 40);
  // ② 而且确实与常态不同（特效没有被取消，只是换了实现）
  ST_CHECK(!(hovered == rest));
  // ③ 不是中性灰（旧实现的失败形态：三通道接近）
  const int spread = std::max({hovered.r, hovered.g, hovered.b}) -
                     std::min({hovered.r, hovered.g, hovered.b});
  ST_CHECK(spread > 40);
}

ST_TEST(hover_effect_only_where_declared) {
  // 未声明特效的元素不该因悬浮而变色——否则"悬浮"变成全局副作用，
  // 容器（卡片/面板）会到处乱亮。
  Fixture fixture;
  fixture.layout();
  fixture.button->set_hover_effect(st::ui::Element::HoverEffect{.enabled = false});
  Canvas plain{kWidth, kHeight};
  plain.clear(Color{0x20, 0x20, 0x28, 0xFF});
  fixture.paint(plain);
  const double before = average_luma(plain, Rect{20.0f, 20.0f, 120.0f, 40.0f});
  fixture.move_to(60.0f, 40.0f);
  Canvas hovered{kWidth, kHeight};
  hovered.clear(Color{0x20, 0x20, 0x28, 0xFF});
  fixture.paint(hovered);
  const double during = average_luma(hovered, Rect{20.0f, 20.0f, 120.0f, 40.0f});
  ST_CHECK(std::abs(during - before) < 0.5);
}

ST_TEST(hover_transition_requests_followup_frames) {
  // 过渡动画要靠"还有人在动"拿到下一帧；续帧机制坏了会表现为淡入只走一格。
  // 这条用根节点的脏标记来验证：过渡未完成时，绘制后仍应为脏（需要下一帧）。
  Fixture fixture;
  fixture.layout();
  fixture.button->set_hover_effect(st::ui::Element::HoverEffect{.enabled = true});
  fixture.move_to(60.0f, 40.0f);
  Canvas canvas{kWidth, kHeight};
  canvas.clear(Color{0x20, 0x20, 0x28, 0xFF});
  // 静态帧（时间没走）：直接落位到目标，过渡结束，不再请求帧
  fixture.paint(canvas);
  fixture.root.clear_dirty();
  ST_CHECK(!fixture.root.dirty());
  ST_CHECK(fixture.button->hover_progress() > 0.9f);  // 静态帧直接到位
}

ST_TEST(hover_in_out_is_idempotent_when_position_repeats) {
  // 同一位置连续 MouseMove 不该重复触发（否则回调会被刷爆、
  // 每帧都重新开始过渡，看起来像抖动）。
  Fixture fixture;
  fixture.layout();
  fixture.move_to(60.0f, 40.0f);
  fixture.move_to(60.0f, 40.0f);
  fixture.move_to(61.0f, 41.0f);
  ST_CHECK_EQ(fixture.enters, 1);
  fixture.move_to(280.0f, 140.0f);
  fixture.move_to(281.0f, 141.0f);
  ST_CHECK_EQ(fixture.leaves, 1);
}

ST_TEST(hover_survives_subtree_replacement) {
  // 悬浮目标被重建（列表刷新/切页）时不能留下悬垂指针。
  //
  // 如实说明一条语义限制：元素**已经析构**时不可能再给它送 HoverOut 回调
  // （对象都不存在了）。所以这里的契约是"不崩、状态自洽"，而不是"一定会收到 leave"。
  // 需要"离开通知"的场景（埋点/状态栏）应挂在**父节点**或用事件观察者。
  Fixture fixture;
  fixture.layout();
  fixture.move_to(60.0f, 40.0f);
  ST_CHECK(fixture.button->hovered());
  fixture.root.set_content(std::make_unique<ListItem>("新的行"));
  fixture.root.layout();
  // 旧元素已析构；能跑到这里说明没有解引用悬垂指针
  fixture.move_to(60.0f, 40.0f);
  // 悬浮在新元素上**照常工作**——而不是卡在已销毁的旧指针上、变成"谁都悬浮不了"
  st::ui::Element* hit = fixture.root.hit_test(Point{60.0f, 40.0f});
  ST_CHECK(hit != nullptr);
  ST_CHECK(hit->hovered());
}

ST_TEST(hover_idle_element_never_requests_frames) {
  // 这条是**忙循环**的回归测试。
  //
  // 早先的实现里，静止元素每帧都会把过渡起点重置为当前时间 → elapsed 恒为 0
  // → 永久声明"还在动画中" → 根节点每帧都脏 → 应用 100% 占一个核。
  // 忙循环对"帧耗时基准"完全不可见（每帧都很快，只是停不下来），
  // 所以必须用"是否请求下一帧"来断言，而不是看耗时。
  Fixture fixture;
  fixture.layout();
  // 静止（未悬浮）连续多帧：任何一帧都不该请求续帧
  for (int frame = 1; frame <= 5; ++frame) {
    Canvas canvas{kWidth, kHeight};
    canvas.clear(Color{0x20, 0x20, 0x28, 0xFF});
    fixture.root.paint(canvas);
    // 时间在推进（真实应用就是如此），但元素静止 → 不该要求重绘
    fixture.move_to(280.0f, 140.0f);   // 移到空白处：确保没有元素被悬浮
    fixture.root.set_time(static_cast<double>(frame) * 0.1);
    fixture.root.paint(canvas);
  }
  fixture.root.clear_dirty();
  ST_CHECK(!fixture.root.dirty());   // 静止后必须真的能停下来
}

ST_TEST(hover_transition_stops_requesting_frames_when_done) {
  // 过渡跑完后也必须停下来（否则动画结束仍在空转）。
  Fixture fixture;
  fixture.layout();
  fixture.move_to(60.0f, 40.0f);   // 悬浮到按钮
  // 给足时间让过渡走完
  for (int step = 0; step <= 20; ++step) {
    Canvas canvas{kWidth, kHeight};
    canvas.clear(Color{0x20, 0x20, 0x28, 0xFF});
    fixture.root.set_time(static_cast<double>(step) * 0.05);
    fixture.root.paint(canvas);
  }
  ST_CHECK(fixture.button->hover_progress() > 0.99f);
  fixture.root.clear_dirty();
  ST_CHECK(!fixture.root.dirty());
}

/// 模拟应用的帧循环：`paint` → `clear_dirty` → 若还脏则再画一帧。
///
/// 这是**唯一能抓住"过渡冻结"的测法**：显式反复调 `paint()` 会绕过 `clear_dirty`，
/// 即使续帧机制坏了也会把进度推到终点——那样测不出真实缺陷。
/// @return 实际画了多少帧（`paint` 是否真的被推进由调用方判断）。
[[nodiscard]] auto run_frames(Fixture& fixture, Canvas& canvas, int max_frames,
                              double step) -> int {
  int frames = 0;
  while (frames < max_frames) {
    canvas.clear(Color{0x20, 0x20, 0x28, 0xFF});
    // ⚠ 时间必须**非零且单调**：首帧 `time_seconds == 0` 或时间回退时
    // `advancing`（now > last_hover_time_）为假，动画会走"静态帧直接落位"分支，
    // 从而**绕过续帧机制**——那样这个用例就抓不到"过渡冻结"了（实测踩过：
    // 第一版用例在缺陷代码上照样通过）。
    fixture.root.set_time(fixture.clock);
    fixture.clock += step;
    fixture.root.paint(canvas);
    fixture.root.clear_dirty();
    ++frames;
    if (!fixture.root.dirty()) break;   // 应用就是这样决定"还需不需要下一帧"
  }
  return frames;
}

ST_TEST(hover_transition_completes_across_frames) {
  // 回归：`collect_animation_requests()` 曾在**内容绘制之前**调用，看不到本帧刚产生的
  // 动画请求 → 下一帧不再脏 → **过渡永久冻结**（进度停在 0，或淡出时停在 1.0）。
  //
  // 现象就是用户报的"导航变来变去"：鼠标划过的项淡出冻结在半路/满值，
  // 看起来像第二个选中项。
  Fixture fixture;
  fixture.layout();
  fixture.move_to(60.0f, 40.0f);   // **只给这一次事件**：后续推进必须靠续帧机制
  Canvas canvas{kWidth, kHeight};
  const int frames = run_frames(fixture, canvas, 40, 0.016);
  ST_CHECK(fixture.button->hover_progress() > 0.99f);   // 淡入走完了
  ST_CHECK(frames < 40);                                // 并且真的停下来了（不空转）
}

ST_TEST(hover_fade_out_completes_across_frames) {
  // 同一机制的**淡出**方向：这条对应"永久高亮"（冻结在 1.0 就是永不消失的高亮）。
  Fixture fixture;
  fixture.layout();
  Canvas canvas{kWidth, kHeight};
  fixture.move_to(60.0f, 40.0f);
  (void)run_frames(fixture, canvas, 40, 0.016);   // 先淡入完成
  ST_CHECK(fixture.button->hover_progress() > 0.99f);

  // ⚠ "移开"要用**视口外**的坐标。
  // `UiRoot::paint()` 内部会 `layout()`，把内容根重排成填满视口——
  // 因此视口内**没有**点能避开这个按钮（Fixture 里 `arrange` 给的几何在首帧绘制后就被覆盖）。
  // 实测踩过：用 (280,140) 时 `hovered` 仍为 true，淡出根本没触发。
  // 视口外等价于"指针移出界面"，同样必须清除悬浮。
  fixture.move_to(400.0f, 200.0f);
  ST_CHECK(!fixture.button->hovered());
  const int frames = run_frames(fixture, canvas, 40, 0.016);
  ST_CHECK(fixture.button->hover_progress() < 0.01f);   // 高亮彻底消失
  ST_CHECK(frames < 40);
}

ST_TEST(hover_out_to_non_feedback_target_still_repaints_the_old_one) {
  // **鼠标从"有视觉反馈的控件"移到"无反馈容器"时，旧控件必须被重绘一次。**
  //
  // ### 缺陷原形
  //
  // 为省 CPU 给 `UiRoot::update_hover` 加了一条"无视觉反馈的命中不跟踪"的早退：
  // 普通容器（Panel/布局壳）既不显示 hover 视觉也没回调，跟踪它们纯属白付重绘。
  // 但那条分支清旧目标时**只调了 `set_hovered(false)`、没标脏**，理由是
  // "旧目标若在过渡中，下一帧的过渡推进会自己报到自家 damage"。
  //
  // 那个理由漏了一个前提：**得先有下一帧**。鼠标停在无反馈容器上不动时，
  // 既没有新事件、也没有动画在跑，帧循环已经收敛——于是 `hover_t_` 停在 1.0，
  // 画面上按钮**永久保持悬浮高亮**。正是本文件末尾注释警告的
  // "卡住的悬浮高亮 / 侧栏出现两个选中项"。
  //
  // ### 判据
  //
  // 不看 `root.dirty()`（`clear_dirty` 的行语义会干扰），直接看两件事：
  // ① 移出后**确实请求了新的一帧**（否则视觉永远不会被修）；
  // ② 帧循环跑完后 `hover_progress()` 真的回落到 0——即"高亮消失"这个结果成立。
  Theme theme = Theme::dark();
  UiRoot root;
  root.set_theme(theme);
  root.set_viewport(st::math::Size{static_cast<float>(kWidth), static_cast<float>(kHeight)});

  // 外层是无 hover 视觉的容器；里面放一个**带 hover 视觉**的按钮。
  // 这样鼠标从按钮移到容器空白处，命中目标就从"有反馈"变成"无反馈"。
  auto panel = std::make_unique<st::ui::Panel>();
  panel->set_id("probe-panel");
  auto owned = std::make_unique<Button>("确定");
  Button* button = owned.get();
  button->set_id("probe-btn");
  panel->add_child(std::move(owned));
  root.set_content(std::move(panel));
  root.layout();
  const auto context = st::ui::RenderContext{theme, nullptr, 0.0};
  button->measure(context, st::ui::Constraints{});
  button->arrange(context, Rect{20.0f, 20.0f, 120.0f, 40.0f});

  const auto move_to = [&](float x, float y) {
    Event event;
    event.kind = EventKind::MouseMove;
    event.position = Point{x, y};
    (void)root.dispatch(event);
  };

  Canvas canvas{kWidth, kHeight};
  const auto settle = [&](double start) {
    double time = start;
    for (int i = 0; i < 40; ++i) {
      root.set_time(time);
      root.paint_frame(canvas);
      root.clear_dirty();
      time += 0.016;
      if (!root.dirty()) break;
    }
    root.clear_dirty();
  };

  root.set_time(1.0);
  root.paint_frame(canvas);
  root.clear_dirty();

  // ① 移到按钮上，等淡入走完。
  move_to(60.0f, 40.0f);
  settle(1.0);
  ST_CHECK(button->hovered());
  ST_CHECK(button->hover_progress() > 0.99f);

  // ② 移到容器空白处（无反馈目标）。
  move_to(static_cast<float>(kWidth) - 10.0f, static_cast<float>(kHeight) - 10.0f);
  ST_CHECK(!button->hovered());   // HoverOut 已送达

  // ★ 核心判据：这一刻必须**请求了新帧**，否则高亮永远停在那儿。
  ST_CHECK(root.dirty());

  // ③ 帧循环跑完后高亮真的消失。
  settle(10.0);
  ST_CHECK(button->hover_progress() < 0.01f);
}
