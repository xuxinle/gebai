#pragma once

/// 选择器（控制通道 `find` 与内部查询共用）：`#id` / `Type` / `Role:state` / `[attr op value]` / `>` 层级。
/// 语法见 `DESIGN.md` §6.3。

#include <string>
#include <string_view>
#include <vector>

#include "st/core/error.hpp"
#include "st/ui/core/element.hpp"

namespace st::ui {

class Selector {
 public:
  struct Term {
    enum class Kind : std::uint8_t { Id, Type, Role, Attribute, State, Universal };
    Kind kind{Kind::Universal};
    std::string name{};   ///< 属性名 / 状态名
    std::string op{};     ///< `=` `~=` `^=` `$=` `!=`
    std::string value{};  ///< 属性值 / id / 类型名 / 角色名
  };
  struct Compound {
    std::vector<Term> terms{};
    bool child_combinator{false};  ///< 与前一个 compound 之间是否为 `>`（直接父子）
  };

  static auto parse(std::string_view text) -> Result<Selector>;

  /// 构造「整串精确 id 匹配」的选择器：不做 CSS 拆分，`id` 里的 `.`/`:` 等字符
  /// 按字面处理。控制通道 `find` 对 `#xxx` 形态用它做「完整 id 匹配优先」的容错
  /// （BACKLOG P2 2026-10-15：含点 id 被 CSS 拆分后 count 恒 0，报错离真因很远）。
  static auto exact_id(std::string_view id) -> Selector;

  [[nodiscard]] auto matches(const Element& element) const -> bool;
  /// 带层级匹配（`>` 要求直接父子）。
  [[nodiscard]] auto matches_with_ancestors(const Element& element) const -> bool;
  [[nodiscard]] auto text() const -> const std::string& { return text_; }
  [[nodiscard]] auto compounds() const noexcept -> const std::vector<Compound>& { return compounds_; }

  /// 若选择器是「单个 `#id` 精确匹配」（如 `#card-3`），返回该 id；否则返回空串。
  ///
  /// 用途：宿主回收失效绑定时需要判断"这条绑定指向的元素还在不在"。
  /// 只有 id 选择器能这样判——类型/角色/属性选择器在重建后可能**又有同类元素**
  /// 出现，不能因为当前无命中就当作失效。
  [[nodiscard]] auto primary_id() const -> std::string;

 private:
  std::string text_{};
  std::vector<Compound> compounds_{};
};

/// 读取元素上可用于选择器匹配的属性（text/value/role/type/id/checked/…）。
[[nodiscard]] auto element_attribute(const Element& element, std::string_view name) -> std::string;

}  // namespace st::ui
