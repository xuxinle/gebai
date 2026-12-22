/// 最小复现：`sub_component` 作用域里的页面，第二次 build 时是否复用第一帧元素。
///
/// ## 为什么单独建这个测试台
///
/// 真应用里观察到：分段粘贴页首次进入时，《切分预演》标题出现 **2 份**、行列表出现
/// **2 倍**（3 段显示成 6 行），而切走再切回就正常。同一现象改两轮都没找到真因
/// （怀疑过：位置对齐、`for_each`、构造函数里写 State、变长列表与固定元素混排）。
///
/// 这里把要素抽到最小：一个父组件用 `sub_component` 挂一个页面，页面里
/// `column` + 一条固定文本 + 一个变长列表；跑两次 reconcile，数元素份数。
/// 这样能一次分清“是框架的作用域复用问题”还是“我页面写法的问题”。

#include <cstdio>
#include <memory>
#include <string>
#include <vector>
#include <format>

#include "st/test/test.hpp"
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/basic/text.hpp"
#include "st/ui/components/navigation/toolbar.hpp"
#include "st/ui/components/input/input_box.hpp"
#include "st/ui/dsl/dsl.hpp"

namespace {

using st::ui::dsl::BoxProps;
using st::ui::dsl::Component;
using st::ui::dsl::Composer;
using st::ui::dsl::State;

/// 被挂载的“页面”：一条标题 + 一个变长列表。
class ProbePage final : public Component {
 public:
  /// 列表长度（改它 → 下一帧行数变化）。
  State<int> count{3};
  /// 是否额外声明一个 `custom<Input>`（用于第 ④ 条用例）。
  bool with_custom{false};
  /// 顶层声明几张卡（真应用是 3 张；用于第 ⑥ 条用例）。
  int cards{1};
  /// 是否声明一个 overlay（用于验证“子作用域里的浮层能被摘除”）。
  ///
  /// 对应 2026-12-15 的真缺陷：页面挂在 `sub_component` 里，
  /// `overlay()` 声明的浮层在“本帧不声明”之后**永远不会被摘**——
  /// `sweep_overlays` 只在根作用域重跑时调。
  State<bool> overlay_open{false};

  void build(Composer& c) override {
    (void)count.value();
    (void)overlay_open.value();
    // 前置卡（真应用：配置卡 + 样本卡）：把结果卡推到第 3 个子位，
    // 这正是首帧位置对齐会错位的条件。
    for (int index = 1; index < cards; ++index) {
      BoxProps filler;
      filler.direction = st::ui::FlexDirection::Column;
      filler.gap = 4.0f;
      filler.id = std::format("probe-filler-{}", index);
      (void)st::ui::dsl::column(c, filler, [&] {
        BoxProps inner;
        inner.id = std::format("probe-filler-label-{}", index);
        (void)st::ui::dsl::text(c, [index] { return std::format("前置卡 {}", index); }, inner);
      });
    }
    BoxProps card;
    card.direction = st::ui::FlexDirection::Column;
    card.gap = 4.0f;
    card.id = "probe-card";
    (void)st::ui::dsl::column(c, card, [&] {
      BoxProps title_box;
      title_box.id = "probe-title";
      (void)st::ui::dsl::text(c, [] { return std::string("探针标题"); }, title_box);
      if (with_custom) {
        BoxProps input_box;
        input_box.id = "probe-input";
        input_box.height = 32.0f;
        (void)st::ui::dsl::custom<st::ui::Input>(
            c, [](st::ui::Input& input) { input.set_id("probe-input"); }, input_box);
      }
      // 变长列表：**自己的容器**（与真应用同一个形态）。
      BoxProps list_box;
      list_box.direction = st::ui::FlexDirection::Column;
      list_box.gap = 4.0f;
      list_box.id = "probe-rows";
      (void)st::ui::dsl::column(c, list_box, [&] {
        for (int index = 0; index < count.value(); ++index) {
          BoxProps row;
          row.id = std::format("probe-row-{}", index + 1);
          (void)st::ui::dsl::text(c, [index] { return std::format("行 {}", index + 1); }, row);
        }
      });
      BoxProps actions;
      actions.direction = st::ui::FlexDirection::Row;
      actions.id = "probe-actions";
      (void)st::ui::dsl::row(c, actions, [&] {
        BoxProps label;
        label.id = "probe-actions-label";
        (void)st::ui::dsl::text(c, [] { return std::string("按钮行"); }, label);
      });
    });
    // 浮层：只在 `overlay_open` 时声明（“关掉”的表达就是“不声明”）。
    if (overlay_open.value()) {
      BoxProps slot;
      slot.absolute = true;
      slot.left = 0.0f;
      slot.top = 0.0f;
      slot.right = 0.0f;
      slot.bottom = 0.0f;
      (void)st::ui::dsl::overlay(c, "probe-overlay", slot, [&] {
        BoxProps body;
        body.id = "probe-overlay-body";
        (void)st::ui::dsl::text(c, [] { return std::string("浮层"); }, body);
      });
    }
  }};

/// 父壳：一个 column + `sub_component(page)`（与 dev-tools 的 Shell 同形）。
class ProbeShell final : public Component {
 public:
  explicit ProbeShell(std::shared_ptr<ProbePage> page) : page_(std::move(page)) {}

  void build(Composer& c) override {
    BoxProps content;
    content.direction = st::ui::FlexDirection::Column;
    content.grow = true;
    content.id = "probe-content";
    (void)st::ui::dsl::column(c, content, [&] {
      st::ui::dsl::sub_component(c, page_, "page");
    });
  }

 private:
  std::shared_ptr<ProbePage> page_{};
};

/// 数一个 id 在整棵树里出现几次（按 id 精确匹配：`find` 的选择器语义）。
[[nodiscard]] auto count_id(const st::ui::Element& root, std::string_view id) -> std::size_t {
  std::size_t total = 0;
  const auto walk = [&](auto&& self, const st::ui::Element& element) -> void {
    if (element.id() == id) ++total;
    for (std::size_t index = 0; index < element.children().size(); ++index) {
      if (const st::ui::Element* child = element.child_at(index); child != nullptr) {
        self(self, *child);
      }
    }
  };
  walk(walk, root);
  return total;
}

/// 数整棵树里类型为 `Text` 且内容含 `needle` 的元素份数。
[[nodiscard]] auto count_text(const st::ui::Element& root, std::string_view needle) -> std::size_t {
  std::size_t total = 0;
  const auto walk = [&](auto&& self, const st::ui::Element& element) -> void {
    if (element.type() == "Text") {
      // 文本内容经属性面读（`Element` 基类没有 `text()`；那是 `Text` 组件的成员）。
      const auto text_value = element.get_property("text");
      if (text_value.has_value() && text_value->find(needle) != std::string::npos) ++total;
    }
    for (std::size_t index = 0; index < element.children().size(); ++index) {
      if (const st::ui::Element* child = element.child_at(index); child != nullptr) {
        self(self, *child);
      }
    }
  };
  walk(walk, root);
  return total;
}

}  // namespace

/// ① 首次挂载后各元素**各一份**（真应用里这一步就出了两份）。
ST_TEST(sub_component_page_first_mount_has_single_copy) {
  auto page = std::make_shared<ProbePage>();
  auto shell = std::make_shared<ProbeShell>(page);
  st::ui::UiRoot root;
  auto host = st::ui::dsl::mount(root, shell);
  ST_REQUIRE(host != nullptr);
  ST_REQUIRE(root.content() != nullptr);

  ST_CHECK_EQ(count_text(*root.content(), "探针标题"), 1U);
  ST_CHECK_EQ(count_id(*root.content(), "probe-rows"), 1U);
  ST_CHECK_EQ(count_id(*root.content(), "probe-actions"), 1U);
  ST_CHECK_EQ(count_id(*root.content(), "probe-actions-label"), 1U);
  ST_CHECK_EQ(count_id(*root.content(), "probe-row-1"), 1U);
  ST_CHECK_EQ(count_id(*root.content(), "probe-row-3"), 1U);
}

/// ② 让页面重跑一帧（改列表长度），固定元素仍各一份、行数等于新值。
ST_TEST(sub_component_page_rerun_keeps_single_copy) {
  auto page = std::make_shared<ProbePage>();
  auto shell = std::make_shared<ProbeShell>(page);
  st::ui::UiRoot root;
  auto host = st::ui::dsl::mount(root, shell);
  ST_REQUIRE(host != nullptr);
  ST_REQUIRE(root.content() != nullptr);

  // 改行数 → 页面作用域标脏 → 下一帧重跑它自己。
  page->count.set(7);
  (void)host->tick();
  ST_REQUIRE(root.content() != nullptr);

  // 固定元素不能因行数变化而重复。
  ST_CHECK_EQ(count_text(*root.content(), "探针标题"), 1U);
  ST_CHECK_EQ(count_id(*root.content(), "probe-rows"), 1U);
  ST_CHECK_EQ(count_id(*root.content(), "probe-actions"), 1U);
  ST_CHECK_EQ(count_id(*root.content(), "probe-actions-label"), 1U);
  // 行数严格等于新值（多出来的是残留、少了是被截断）。
  ST_CHECK_EQ(count_id(*root.content(), "probe-row-1"), 1U);
  ST_CHECK_EQ(count_id(*root.content(), "probe-row-7"), 1U);
  ST_CHECK_EQ(count_id(*root.content(), "probe-row-8"), 0U);
}

/// ③ 连续多帧重跑（3 → 9 → 21 → 3）：固定元素始终一份（真应用的“改段长”路径）。
ST_TEST(sub_component_page_repeated_reruns_never_accumulate) {
  auto page = std::make_shared<ProbePage>();
  auto shell = std::make_shared<ProbeShell>(page);
  st::ui::UiRoot root;
  auto host = st::ui::dsl::mount(root, shell);
  ST_REQUIRE(host != nullptr);

  for (const int target : {9, 21, 3, 9, 3}) {
    page->count.set(target);
    (void)host->tick();
    ST_REQUIRE(root.content() != nullptr);
    ST_CHECK_EQ(count_text(*root.content(), "探针标题"), 1U);
    ST_CHECK_EQ(count_id(*root.content(), "probe-actions"), 1U);
    ST_CHECK_EQ(count_id(*root.content(), "probe-row-1"), 1U);
  }
}

/// ⑤ **`mount_into`**（真应用用的就是这个，不是 `mount`）：挂到既有元素的子位。
///
/// 为何单独一条：`mount` 与 `mount_into` 的差异在于 `anchor`（前者根层单根、
/// 后者挂到 host 的多子）。真应用里首进页重复的那一帧，只在这个形态下出现。
ST_TEST(sub_component_page_under_mount_into_has_single_copy) {
  auto page = std::make_shared<ProbePage>();
  auto shell = std::make_shared<ProbeShell>(page);
  st::ui::UiRoot root;
  // 真应用同形：根内容先挂一个容器，声明式树挂到它下面。
  auto slot = std::make_unique<st::ui::Panel>(st::ui::FlexDirection::Column);
  slot->set_id("probe-slot");
  auto* slot_raw = slot.get();
  root.set_content(std::move(slot));
  auto host = st::ui::dsl::mount_into(root, *slot_raw, shell);
  ST_REQUIRE(host != nullptr);

  ST_CHECK_EQ(count_text(*slot_raw, "探针标题"), 1U);
  ST_CHECK_EQ(count_id(*slot_raw, "probe-rows"), 1U);
  ST_CHECK_EQ(count_id(*slot_raw, "probe-actions"), 1U);

  // 主循环第一帧（真应用就是 `tick_declarative_hosts()` 那一下）——
  // **这一帧不能把元素再声明一遍**。
  (void)host->tick();
  ST_CHECK_EQ(count_text(*slot_raw, "探针标题"), 1U);
  ST_CHECK_EQ(count_id(*slot_raw, "probe-rows"), 1U);
  ST_CHECK_EQ(count_id(*slot_raw, "probe-actions"), 1U);
  ST_CHECK_EQ(count_id(*slot_raw, "probe-row-1"), 1U);
  ST_CHECK_EQ(count_id(*slot_raw, "probe-row-3"), 1U);
}

/// ⑥ 顶层有**多张卡**（真应用是配置卡 + 样本卡 + 结果卡）：结果卡在第 3 个子位。
///
/// 为何单独一条：真应用实测“只留结果卡 → 正常；加回前两张卡 → 首帧重复”，
/// 说明触发条件与**结果卡所处的子位**有关（前两张卡把游标推到了 2）。
ST_TEST(sub_component_page_with_three_cards_has_single_copy) {
  auto page = std::make_shared<ProbePage>();
  page->cards = 3;
  auto shell = std::make_shared<ProbeShell>(page);
  st::ui::UiRoot root;
  auto host = st::ui::dsl::mount(root, shell);
  ST_REQUIRE(host != nullptr);
  ST_REQUIRE(root.content() != nullptr);
  for (const std::string_view id : {"probe-filler-1", "probe-filler-2", "probe-card",
                                   "probe-rows", "probe-actions"}) {
    ST_CHECK_EQ(count_id(*root.content(), id), 1U);
  }
  ST_CHECK_EQ(count_text(*root.content(), "探针标题"), 1U);

  (void)host->tick();
  ST_REQUIRE(root.content() != nullptr);
  for (const std::string_view id : {"probe-filler-1", "probe-filler-2", "probe-card",
                                   "probe-rows", "probe-actions"}) {
    ST_CHECK_EQ(count_id(*root.content(), id), 1U);
  }
  ST_CHECK_EQ(count_text(*root.content(), "探针标题"), 1U);
  ST_CHECK_EQ(count_id(*root.content(), "probe-row-1"), 1U);
}

/// ④ 页面里用 `custom<T>`（真应用的 Input / Switch / TextArea / Button 全是它）：
/// 元素身份对齐会不会因为“自定义组件包了一层”而失效？
ST_TEST(sub_component_page_with_custom_children_has_single_copy) {
  auto page = std::make_shared<ProbePage>();
  page->with_custom = true;
  auto shell = std::make_shared<ProbeShell>(page);
  st::ui::UiRoot root;
  auto host = st::ui::dsl::mount(root, shell);
  ST_REQUIRE(host != nullptr);
  ST_REQUIRE(root.content() != nullptr);

  // 首帧：各一份。
  ST_CHECK_EQ(count_id(*root.content(), "probe-input"), 1U);
  ST_CHECK_EQ(count_text(*root.content(), "探针标题"), 1U);
  ST_CHECK_EQ(count_id(*root.content(), "probe-actions"), 1U);

  // 再来一帧（改行数）：`custom<T>` 不能重复。
  page->count.set(5);
  (void)host->tick();
  ST_REQUIRE(root.content() != nullptr);
  ST_CHECK_EQ(count_id(*root.content(), "probe-input"), 1U);
  ST_CHECK_EQ(count_text(*root.content(), "探针标题"), 1U);
  ST_CHECK_EQ(count_id(*root.content(), "probe-rows"), 1U);
  ST_CHECK_EQ(count_id(*root.content(), "probe-actions"), 1U);
  ST_CHECK_EQ(count_id(*root.content(), "probe-actions-label"), 1U);
}

/// ⑤ `sub_component` 作用域里声明的 overlay，**不声明了就必须被摘除**。
///
/// ## 这条守的是什么（2026-12-15 的真缺陷）
///
/// `sweep_overlays` 只在**根作用域重跑**的末尾调用。而声明式页面普遍挂在
/// `sub_component` 里（子作用域细粒度重组）——于是页面里 `overlay(c, key, ...)`
/// 声明的浮层，在“本帧不声明”之后**永远不会被摘**：`run_scope` 不扫，
/// 而根又不重跑。
///
/// 实测后果（devtools 剪贴板页的右键菜单）：菜单点完动作内容生效了，
/// 但面板留在屏幕上不消失，而且总停在**第一次**弹出的位置。
/// 外面看起来像“点了没反应”，日志里却能看见回调已经执行。
ST_TEST(sub_component_overlay_is_removed_when_not_declared) {
  auto page = std::make_shared<ProbePage>();
  auto shell = std::make_shared<ProbeShell>(page);
  st::ui::UiRoot root;
  auto host = st::ui::dsl::mount(root, shell);
  ST_REQUIRE(host != nullptr);

  // 判据看 `root.overlay_count()` 而不是查 content 树：overlay 挂在
  // root 的叠加层通道上，不在 content 里（用 `count_id(*root.content(), ...)`
  // 会永远得 0，于是“打开”那一步就假绿了——实测踩过）。
  host->tick();
  ST_CHECK_EQ(root.overlay_count(), 0U);

  // 打开：浮层出现。
  page->overlay_open.set(true);
  host->tick();
  ST_CHECK_EQ(root.overlay_count(), 1U);

  // 关闭（本帧不声明）：浮层**必须消失**。
  //
  // 这就是旧实现失效的那一步：只靠根作用域的 `sweep_overlays`，
  // 子作用域重跑完它还在。
  page->overlay_open.set(false);
  host->tick();
  ST_CHECK_EQ(root.overlay_count(), 0U);

  // 再开一次：不能因为上次摘除而出现重复/异常。
  page->overlay_open.set(true);
  host->tick();
  ST_CHECK_EQ(root.overlay_count(), 1U);
  page->overlay_open.set(false);
  host->tick();
  ST_CHECK_EQ(root.overlay_count(), 0U);
}

/// ⑥ **浮层保持打开、页面因自己的状态重跑时，浮层内容不能越叠越多**。
///
/// ## 这条守的是什么（2026-12-21 的真缺陷）
///
/// 现象（devtools 待办页）：点「编辑」弹出编辑弹窗，随便在标题框里打一个字——
/// 屏上就**再多出一层完全相同的弹窗**；再打一个字又多一层。用户口径是
/// “一编辑就不断画新弹窗”。
///
/// 真因：`overlay` 宿主挂在 `UiRoot` 的**叠加层通道**上，不在声明式子树里。
/// 而 `run_scope` 重跑前只沿**声明子树**清子游标（`reset_subtree_cursor`），
/// 走不到浮层宿主——于是浮层内容的游标跨帧单调增长，本作用域每跑一次 build
/// 就往同一个宿主里再 append 一份遮罩 + 面板。
///
/// 为什么以前测不出来：根作用域重跑开头有 `child_cursor.clear()`，把浮层宿主的
/// 游标一起清了 ⇒“关掉再打开”“切页签回来”都正常。只有**子作用域单独重跑**
/// （页面自己的状态变化，壳与根都不跑）才踩到，而声明式页面普遍挂在
/// `sub_component` 里——所以上面的用例全绿，真机上却一眼看得见。
ST_TEST(sub_component_overlay_kept_open_across_scope_reruns_does_not_stack) {
  auto page = std::make_shared<ProbePage>();
  auto shell = std::make_shared<ProbeShell>(page);
  st::ui::UiRoot root;
  root.set_viewport({800.0F, 600.0F});
  auto host = st::ui::dsl::mount(root, shell);
  ST_REQUIRE(host != nullptr);

  page->overlay_open.set(true);
  host->tick();
  root.layout(true);
  ST_CHECK_EQ(root.overlay_count(), 1U);
  st::ui::Element* overlay_host = root.overlay_at(0);
  ST_REQUIRE(overlay_host != nullptr);
  ST_CHECK_EQ(overlay_host->child_count(), 1U);   // 浮层内容一份
  st::ui::Element* slot = overlay_host;

  // 「在弹窗里打字」：页面作用域重跑三轮，浮层每轮都照样声明（保持打开）。
  for (int round = 0; round < 3; ++round) {
    page->count.set(3 + round * 2);   // 页面自己的状态 → 只重跑页面作用域
    host->tick();
    root.layout(true);
    ST_CHECK_EQ(root.overlay_count(), 1U);
    // 宿主还是那一个（同 key 复用），内容不许叠份
    ST_CHECK(root.overlay_at(0) == slot);
    ST_CHECK_EQ(slot->child_count(), 1U);
    ST_CHECK_EQ(count_id(*slot, "probe-overlay-body"), 1U);
  }

  // 关掉后重启一次，仍是干净的一份（复位不能把“复用”弄坏）。
  page->overlay_open.set(false);
  host->tick();
  ST_CHECK_EQ(root.overlay_count(), 0U);
  page->overlay_open.set(true);
  host->tick();
  root.layout(true);
  ST_CHECK_EQ(root.overlay_count(), 1U);
  ST_REQUIRE(root.overlay_at(0) != nullptr);
  ST_CHECK_EQ(root.overlay_at(0)->child_count(), 1U);
}
