/// `sub_component` 的宿主元素不能被父容器的尾部截断当作残留削掉。
///
/// ## 缺陷（2026-12-07，devtools 实测：点一个开关 → 整页 86 个元素全部新建）
///
/// `sub_component(c, page, key)` 只是**登记作用域**（真正的元素由子作用域自己
/// build），它**不推进父容器的游标**。而 `pop_parent` 在父容器的 lambda 结束时
/// 比较 `child_cursor[parent]` 与 `content_child_count()`：
///
/// ```cpp
/// const std::size_t declared = impl_->child_cursor[parent];   // 0（子作用域没推游标）
/// while (parent->content_child_count() > declared) { ... 削掉 ... }   // 削掉了宿主元素
/// ```
///
/// 于是每帧都把子作用域的宿主元素削掉，下一帧子作用域只能在**空容器**上重建
/// 整棵子树。实测日志：
///
/// ```text
/// [prune]   parentId='content' declared=0 count=1
/// [run]     scope='ssh' hostParent='content' slot=0 hostKids=0
/// [run-end] hostKidsNow=1
/// ```
///
/// 症状：`Switch` 回到构造默认 `checked_=false`，随后 `set_checked(true)` 重放
/// 「关→开」滑入动画——用户看到「所有开着的开关一起跳一下」；而 `Input` 丢焦点、
/// `ScrollView` 回顶部这些同类后果只是不容易被看见。
///
/// ## 判据
///
/// 用**元素地址**：父组件重跑 6 轮后，子作用域里的元素必须还是同一个实例。
/// 不看文本/属性（configure 每帧重设，属性全对也不代表是同一个实例）。

#include "st/test/test.hpp"
#include "st/ui/dsl/dsl.hpp"

#include <memory>
#include <string>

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
#include "st/ui/core/ui_root.hpp"

namespace {

using namespace st::ui;
using namespace st::ui::dsl;

/// 子页面：一个带 id 的块（内容不重要，身份才重要）。
struct Child final : Component {
  void build(Composer& c) override {
    BoxProps box;
    box.id = "child-block";
    (void)column(c, box, [&] { (void)text(c, [] { return std::string("子页面"); }); });
  }
};

/// 父页面：用 `sub_component` 挂子页面（与 devtools Shell 的形态一致）。
struct Parent final : Component {
  State<int> rev{0};
  std::shared_ptr<Child> child{std::make_shared<Child>()};

  void build(Composer& c) override {
    (void)rev.value();   // 父订阅：rev 变 → 父重跑（子作用域应被复用）
    BoxProps outer;
    outer.id = "outer";
    (void)column(c, outer, [&] { sub_component(c, child, "child"); });
  }
};

[[nodiscard]] auto find_by_id(Element& node, std::string_view id) -> Element* {
  if (node.id() == id) return &node;
  for (std::size_t index = 0; index < node.content_child_count(); ++index) {
    Element* child = node.child_at(index);
    if (child == nullptr) continue;
    if (Element* hit = find_by_id(*child, id); hit != nullptr) return hit;
  }
  return nullptr;
}

}  // namespace

/// 父容器重跑 6 轮：`sub_component` 的宿主子树必须整棵复用。
ST_TEST(dsl_sub_component_host_is_not_pruned_as_stale) {
  UiRoot root;
  root.set_viewport({400.0f, 300.0f});
  auto page = std::make_shared<Parent>();
  auto host = dsl::mount(root, page);
  ST_REQUIRE(host != nullptr);
  root.layout();

  Element* content = root.content();
  ST_REQUIRE(content != nullptr);
  Element* first = find_by_id(*content, "child-block");
  ST_REQUIRE(first != nullptr);

  for (int round = 0; round < 6; ++round) {
    page->rev.set(page->rev.value() + 1);
    (void)host->tick();
    root.layout();

    Element* content_now = root.content();
    ST_REQUIRE(content_now != nullptr);
    Element* now = find_by_id(*content_now, "child-block");
    // 削掉再重建时这里会是 nullptr（宿主没了）或换了地址。
    ST_REQUIRE(now != nullptr);
    ST_CHECK(now == first);
  }
}

/// 同一事实的**数量面**：父重跑时不该新建元素（子作用域已存在，只需重跑）。
ST_TEST(dsl_sub_component_host_reuses_without_creating) {
  UiRoot root;
  root.set_viewport({400.0f, 300.0f});
  auto page = std::make_shared<Parent>();
  auto host = dsl::mount(root, page);
  ST_REQUIRE(host != nullptr);
  root.layout();

  int created = 0;
  for (int round = 0; round < 6; ++round) {
    page->rev.set(page->rev.value() + 1);
    created += host->tick().elements_created;
    root.layout();
  }
  ST_CHECK(created == 0);
}
