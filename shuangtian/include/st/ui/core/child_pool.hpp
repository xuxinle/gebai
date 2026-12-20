#pragma once

/// 子元素**复用池**：按业务 key 复用同一批元素，而不是每帧重建。
///
/// ## 为什么要有它
///
/// "按数据行显示一组控件"是极常见的形态（`List` 的列表项、`CodeEditor`
/// 行号槽里的动作按钮、表格的行内操作）。朴素写法是每帧
/// `clear_children()` + 重新 `add_child()`，这会丢三样东西：
///
/// | 丢失的东西 | 现象 |
/// |---|---|
/// | 焦点 | 每帧重建 ⇒ 输入框永远拿不到焦点 |
/// | 悬浮 / 按下态 | 鼠标停在按钮上，帧一过就"弹起" |
/// | 元素身份（id/指针） | id 随位置漂移，外部持有的指针悬空 |
///
/// 三者都是"数据面全对、交互全废"的类型，靠读代码很难发现。
///
/// ## 为什么它必须知道父元素
///
/// 第一版设计成 `take_or_create` 返回裸指针、再用 `take_pending()` 交接所有权，
/// 于是调用方要**记住两步**、且顺序错了会漏挂或双挂。那个 API 是错的。
///
/// 现在构造时就传入父元素：池子自己 `add_child`，调用方只管"要哪个 key、
/// 把它摆在哪"。所有权始终只有一个归属（父元素的 `children_`）。
///
/// ## 用法
///
/// ```cpp
/// ChildPool pool{*this};            // 构造一次，之后长期持有
///
/// // 每轮 sync：
/// pool.begin();                     // 全部标为"未取用"
/// for (const auto& row : rows) {
///   auto* button = pool.acquire(row.key, [&] {
///     return std::make_unique<Button>(row.label);   // 只在池里没有时调用
///   });
///   button->set_label(row.label);   // 取到就"改"，不重建
///   button->arrange(context, row_rect);
/// }
/// pool.finish();                    // 未取用的隐藏（留着下轮复用）
/// ```
///
/// ## 与 `List::sync_items` 的关系
///
/// 那个是同一模式在 `List` 里的第一份实现（按 key 复用 + 保留选中）。
/// 本类把它抽成框架能力，新组件不必再写第二遍。`List` 额外要维护
/// "选中项按 key 记住"——那是列表语义，不属于池子。
///
/// ## 生命周期
///
/// 池子**不拥有**元素（所有权在父元素的 `children_` 里），只记观察指针。
/// 父元素析构时子元素一并销毁，池子不再被使用，无需额外清理。

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "st/ui/core/element.hpp"

namespace st::ui {

/// 按 key 复用子元素的池子（元素由父元素持有）。
class ChildPool {
 public:
  /// `parent` 必须是本池所管理的元素的**直接父元素**，且活得比池子久。
  explicit ChildPool(Element& parent) : parent_(&parent) {}
  ~ChildPool() = default;
  ChildPool(const ChildPool&) = delete;
  auto operator=(const ChildPool&) -> ChildPool& = delete;
  ChildPool(ChildPool&&) = delete;
  auto operator=(ChildPool&&) -> ChildPool& = delete;

  /// 开始一轮 sync：所有元素标为"未取用"，并**清空 key 索引**。
  ///
  /// ⚠ `keyed_` 必须每轮清空，不能只标记未取用。
  ///
  /// 不清的后果（实测）：键是**业务身份**（比如行号），而元素是**复用的池子**。
  /// 第 2 行滚出视口后，它那个元素被复用给第 6 行；此时 `keyed_["2"]` 仍指着
  /// 那个元素。等第 2 行再滚回来，`acquire("2")` 拿到的是同一元素，
  /// 而它同时已被 `acquire("6")` 占用 ⇒ **一个元素被两行共用**，
  /// 界面上的症状是同一处画了两个箭头、或箭头跑到别的行上。
  ///
  /// 清空后，每轮的 key→element 映射都按本轮实际取用重建，天然一对一。
  void begin() noexcept {
    for (auto& slot : slots_) {
      slot.used = false;
    }
    keyed_.clear();
  }

  /// 取用 `key` 对应的元素；池里没有就调 `create` 造一个并挂到父元素。
  ///
  /// `create` 只在**真正需要新建**时调用——这是复用的意义。
  /// 返回 nullptr 仅当 `create` 返回了空指针。
  [[nodiscard]] auto acquire(const std::string& key,
                             const std::function<std::unique_ptr<Element>()>& create) -> Element* {
    // 本轮已取用过的同 key：继续返回同一个（同一帧里重复 acquire 不该造两个）
    if (const auto found = keyed_.find(key); found != keyed_.end()) {
      if (Element* element = found->second; element != nullptr) {
        for (auto& slot : slots_) {
          if (slot.element == element) {
            slot.used = true;
            return element;
          }
        }
      }
    }
    // ## 落这里 = 本轮还没有这个 key 的元素。优先**复用空闲元素**，不够才新建。
    //
    // 复用而不是新建：元素树的重建是"身份"层面的操作，每帧增删会丢
    // 焦点/悬浮/按下态，也让 id 随位置漂移（`ChildPool` 存在的理由）。
    // 取一个本轮还没被占用的 slot——它的旧 key 已经随 `begin()` 清空，
    // 这里只要把新 key 记上，映射就重新变成一对一。
    for (auto& slot : slots_) {
      if (slot.used || slot.element == nullptr) {
        continue;
      }
      slot.used = true;
      keyed_[key] = slot.element;
      return slot.element;
    }
    auto created = create();
    if (created == nullptr) {
      return nullptr;
    }
    Element* raw = created.get();
    if (parent_ == nullptr) {
      return nullptr;
    }
    (void)parent_->add_child(std::move(created));
    slots_.push_back(Slot{raw, true});
    keyed_[key] = raw;
    return raw;
  }

  /// 按 key 查已取用的元素（本轮取到过才有；用于"取回来再摆位置"）。
  [[nodiscard]] auto find(std::string_view key) const -> Element* {
    const auto found = keyed_.find(std::string{key});
    return found == keyed_.end() ? nullptr : found->second;
  }

  /// 结束一轮 sync：**本轮未取用**的元素隐藏（不销毁，留给下轮复用）。
  void finish() {
    for (auto& slot : slots_) {
      if (slot.element != nullptr) {
        slot.element->set_visible(slot.used);
      }
    }
  }

  /// 池内元素总数（诊断/测试用）。
  [[nodiscard]] auto size() const noexcept -> std::size_t { return slots_.size(); }

  /// 本轮被取用的元素数（诊断/测试用）。
  [[nodiscard]] auto used_count() const noexcept -> std::size_t {
    std::size_t count = 0;
    for (const auto& slot : slots_) {
      if (slot.used) {
        ++count;
      }
    }
    return count;
  }

 private:
  struct Slot {
    Element* element{nullptr};
    bool used{false};
  };

  Element* parent_{nullptr};
  std::vector<Slot> slots_{};
  std::unordered_map<std::string, Element*> keyed_{};
};

}  // namespace st::ui
