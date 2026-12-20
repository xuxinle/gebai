#include "st/ui/core/element.hpp"
#include "st/ui/style/stylesheet.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <tuple>
#include <optional>
#include "st/core/log.hpp"
#include "st/core/fs.hpp"
#include "st/perf/clock.hpp"
#include "st/perf/frame.hpp"
#include "st/raster/paint.hpp"
#include "st/raster/translated_surface.hpp"
#include "st/math/path.hpp"
#include "st/ui/core/component_registry.hpp"
#include "st/ui/graphics/svg.hpp"   // parse_color（`color` 属性写入口；与协议/DSL 同一份解析）   // Panel / Spacer 的登记（文件末尾）
#include "st/ui/components/panel/panel.hpp"      // `component_meta<Panel/Spacer>` 的声明
#include "st/ui/text/line_layout.hpp"

namespace st::ui {
namespace {

[[nodiscard]] auto text_port_or_null(const RenderContext& context) -> const TextPort& {
  static const NullTextPort fallback;
  return context.text != nullptr ? *context.text : fallback;
}

/// 元素可能画到 `bounds_` 之外的**安全外扩量**（逻辑像素）。
///
/// 阴影的模糊与偏移、外发光、悬浮上浮都会溢出元素矩形；剔除时如果只按 `bounds_` 判断，
/// 这些行会被整块剔掉（表现为"卡片浮起来时边缘缺一块"这类难查的视觉回归）。
/// 因此这里按**当前主题**算实际外扩，而不是拍一个魔法数字。
///
/// ## 为何要按**元素自身**的样式分开算（2026-12-03）
///
/// 旧写法对所有元素都返回满配的 `lg` 阴影外扩（本机实测 **60.5px**）——
/// 而实际带大阴影的只有卡片这类元素，绝大多数元素（色块/文字/图标/转圈）
/// 一点也不溢出。那个 60.5 会把每个动画元素的损坏区**四周各胀 60px**：
/// 一个 132×84 的脉冲块上报出 252×204，几十个动画块一合并就超过
/// 视口 55% 的阈值，于是**每次局部重绘都退化成整帧**（实测动效页常驻
/// `full_reason=damage_empty`、45fps 全量重绘 8ms/帧）。
///
/// 判据必须与**实际绘制**一致：真画出溢出量的元素才给对应外扩。
[[nodiscard]] auto paint_margin(const RenderContext& context, const Style& style) -> float {
  const Metrics& metrics = context.theme.metrics();
  // 判据是「这个元素**真会画出溢出**吗」——溢出只可能来自阴影与悬浮发光/上浮。
  //
  // ⚠ 这里曾无条件给 `2.0 + hover_glow_width + hover_lift`（实测 **6px**）。
  // 后果是**每个元素标脏时都多报一圈**：一个占视口 63% 的编辑器（984×590）
  // 膨胀成 994×603（视口 **67.8%**），单这一块就过 `damage_too_large` 的 55% 阈值
  // ⇒ 退化成整帧。实测：40000 行文件敲一次回车 **50ms**，而真正变了的
  // 只是编辑行那三个行带（107px 一块）。
  //
  // 而绝大多数元素（编辑器/面板/文本）**不画阴影也不画悬浮发光**，外扩应为 0。
  // 基线 `2.0` 原意是“给描边/圆角一点余量”，但那些绘制的裁剪由画布 clip 保证，
  // 不靠损坏区外扩。
  float margin = 0.0f;
  const Shadow& shadow = style.shadow;
  const bool has_shadow = shadow.blur > 0.0f || shadow.blur2 > 0.0f ||
                          shadow.offset_x != 0.0f || shadow.offset_y != 0.0f ||
                          shadow.offset2_x != 0.0f || shadow.offset2_y != 0.0f;
  if (has_shadow) {
    margin = std::max(shadow.blur + std::abs(shadow.offset_y),
                      shadow.blur2 + std::abs(shadow.offset2_y)) +
             2.0f;
    // 悬浮发光/上浮只附在“会画影子”的元素上（它们共用 `paint_style` 的阴影体系）。
    margin += metrics.hover_glow_width + metrics.hover_lift;
  }
  return margin;
}

/// 子树里是否**可能**有元素与 `clip`（逻辑坐标）相交。
///
/// 为什么不能只看自己的矩形：框架允许子元素排到父容器之外（如外挂面板），
/// 按父矩形剔除会把可见的子元素一起剔掉。所以"自己有交集 → 直接画"，
/// "自己没交集 → 还要看后代"。这一步是纯矩形运算，相对绘制开销可忽略。
[[nodiscard]] auto subtree_may_paint(const Element& element, const math::Rect& clip,
                                     float margin) -> bool {
  const math::Rect inflated = element.bounds().inset(math::Insets::all(-margin));
  if (!inflated.is_empty() && !inflated.intersect(clip).is_empty()) return true;
  const auto children = element.children();
  for (const auto& child : children) {
    if (child == nullptr) continue;
    if (!child->visible()) continue;
    if (subtree_may_paint(*child, clip, margin)) return true;
  }
  return false;
}

[[nodiscard]] auto main_size(FlexDirection direction, math::Size size) noexcept -> float {
  return direction == FlexDirection::Row ? size.width : size.height;
}

[[nodiscard]] auto cross_size(FlexDirection direction, math::Size size) noexcept -> float {
  return direction == FlexDirection::Row ? size.height : size.width;
}

/// 把业务 key 转成 id 安全片段。
///
/// 为什么要转：id 会出现在**选择器**里（`#tasks/ListItem@task-42`），而选择器在
/// `#`/`.`/`:`/`[`/空白 处切词——业务 key 里带一个空格或点，选择器就再也定位不到这个元素。
/// 而 id 的用途本就是"被外部引用"，所以这里对不安全字符坚决替换，宁可变形不可坏用。
[[nodiscard]] auto sanitize_key(std::string_view key) -> std::string {
  std::string out;
  out.reserve(key.size());
  for (const char raw : key) {
    const auto value = static_cast<unsigned char>(raw);
    const bool safe = (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
                      (value >= '0' && value <= '9') || value == '_' || value == '-';
    out.push_back(safe ? raw : '-');
  }
  return out;
}

/// 兄弟间 key 撞车检测：撞了会生成**相同的 id**，于是按 id 查找可能命中另一个元素——
/// 这类错误静默且难查，所以在插入时就如实报出来。
void warn_on_duplicate_key(const Element& parent, const Element& child) {
  const std::string sanitized = sanitize_key(child.key());
  if (sanitized.empty()) return;
  for (const auto& sibling : parent.children()) {
    if (sibling.get() == &child || sibling->type() != child.type()) continue;
    if (sanitize_key(sibling->key()) != sanitized) continue;
    ST_LOG_WARN("同一父节点下 {} 的 key 重复（'{}'）：自动 id 会撞车，按 id 查找可能命中另一个元素",
              child.type(), child.key());
    return;
  }
}

}  // namespace

// —— NullTextPort ——

auto NullTextPort::instance() -> const NullTextPort& {
  static const NullTextPort port;
  return port;
}

auto NullTextPort::measure(std::string_view utf8, float size) const -> math::Size {
  (void)utf8;
  return math::Size{0.0f, size * 1.45f};
}

auto NullTextPort::measure_width(std::string_view utf8, float size, text::FontRole role) const -> float {
  (void)role;  // 无字体环境：角色无意义
  (void)utf8;
  (void)size;
  return 0.0f;
}

auto NullTextPort::line_height(float size) const -> float { return size * 1.45f; }

/// 无字体环境下的基线位：按常见的 ascent/descent 比例给（约 0.8 / 0.2）。
/// 布局单测用不上精确值，但**垂直居中**的公式需要它，否则除数会是 0。
auto NullTextPort::ascent(float size) const -> float { return size * 1.16f; }

auto NullTextPort::descent(float size) const -> float { return size * 0.29f; }

void NullTextPort::draw(raster::Surface& canvas, std::string_view utf8, math::Point origin, float size,
                        math::Color color, text::FontRole role, float embolden, bool bold,
                        TextDrawOptions options) const {
  (void)role;  // 无字体环境：角色与字重都无意义
  (void)embolden;
  (void)bold;
  (void)options;
  (void)canvas;
  (void)utf8;
  (void)origin;
  (void)size;
  (void)color;
}

auto NullTextPort::ellipsize(std::string_view utf8, float size, float max_width) const
    -> std::string {
  (void)size;
  (void)max_width;
  return std::string(utf8);
}

// 无字体环境没有字宽概念，中段省略与尾部省略行为一致（量宽恒 0，也就无从省略）。
auto NullTextPort::ellipsize_middle(std::string_view utf8, float size,
                                   float max_width) const -> std::string {
  return ellipsize(utf8, size, max_width);
}

auto NullTextPort::wrap(std::string_view utf8, float size, float max_width) const
    -> std::vector<std::string_view> {
  (void)size;
  (void)max_width;
  return {utf8};
}

auto NullTextPort::wrap_limited(std::string_view utf8, float size, float max_width,
                                std::size_t max_lines) const -> std::vector<std::string> {
  (void)size;
  (void)max_width;
  (void)max_lines;
  return {std::string(utf8)};
}

// —— Element ——

// 读取侧用的静态空值（无附属状态时返回它，避免为"读一下"就分配）。
const std::optional<math::Color> Element::kNoColor{};
const std::optional<Tone> Element::kNoTone{};
const std::optional<FontWeight> Element::kNoWeight{};

Element::Element() = default;

Element::~Element() {
  // **析构期间先把子元素的 `parent_` 断开**。
  //
  // 为何必须有这道：`children_` 会在本类成员析构时逐个销毁，而子元素析构有可能
  // 走 `mark_dirty()`（例：`NativeHost::~NativeHost` 调 `detach()` 解除嵌入，
  // 那是必须做的事——否则外部窗口会挂在一个正在消失的窗口下）。而
  // `mark_dirty` / `record_damage` 会沿 `parent_` 链向上写 `dirty_` 与 `extras()`
  // ——**此时父元素（含本对象）已不在有效生命周期内**，那是 write-after-free
  //（实测 ASan：`Element::record_damage()` 写已释放的 `Element::dirty_`，
  //  调用栈 `NativeHost::~NativeHost` → `detach` → `mark_dirty`）。
  //
  // 断开后子元素沿链走一步就停（`parent_ == nullptr`），不碰任何已释放对象；
  // 同时 `notify_structure_changed` 也不会再沿链找回本对象上报结构变化。
  // `clear_children()` 里已有同样的处理，这里补的是“析构”这条路径。
  for (auto& child : children_) {
    if (child != nullptr) child->parent_ = nullptr;
  }
}

auto Element::child_at(std::size_t index) const noexcept -> Element* {
  return index < children_.size() ? children_[index].get() : nullptr;
}

auto Element::derived_id() const -> ElementId {
  if (!id_.empty()) return id_;
  // **必须是拥有型容器**：下面 `std::format(...)` 产生的是临时 `std::string`，
  // 若存成 `std::string_view` 会立刻悬垂，拼出来的 id 里就会出现垃圾字节
  // （实测：列表项 id 变成 `task-list/task-list/\x00`，且相邻项 id 相同——
  //   选择器/协议/脚本全都拿不到正确的元素）。
  std::vector<std::string> parts;
  const Element* current = this;
  std::size_t depth = 0;
  while (current != nullptr && depth < 64) {
    if (!current->id_.empty()) {
      parts.push_back(current->id_);
      break;
    }
    const Element* parent = current->parent_;
    if (parent == nullptr) {
      parts.push_back("root");
      break;
    }
    const auto& siblings = parent->children_;
    std::size_t index = 0;
    for (std::size_t position = 0; position < siblings.size(); ++position) {
      if (siblings[position].get() == current) {
        index = position;
        break;
      }
    }
    // 有 key 就用 key：索引会随插入/删除/筛选整体位移，key 不会。
    // 这是"列表刷新后同一项仍能按 id 找到"的关键（选择器安全字符见 `sanitize_key`）。
    if (const std::string sanitized = sanitize_key(current->key_); !sanitized.empty()) {
      parts.push_back(std::format("{}@{}", current->type(), sanitized));
    } else {
      parts.push_back(std::format("{}[{}]", current->type(), index));
    }
    current = parent;
    ++depth;
  }
  std::string out;
  for (auto iterator = parts.rbegin(); iterator != parts.rend(); ++iterator) {
    if (!out.empty()) out.push_back('/');
    out.append(*iterator);
  }
  return out;
}

void Element::notify_structure_changed(bool removed) {
  // 沿父链找宿主：元素不知道 root 是谁，但容器链最终都属于同一个 `UiRoot`。
  HostFocus* owner = host_;
  for (const Element* node = parent_; owner == nullptr && node != nullptr;
       node = node->parent_) {
    owner = node->host_;
  }
  if (owner != nullptr) owner->host_structure_changed(removed);
}

auto Element::add_child(std::unique_ptr<Element> child) -> Element* {
  if (child == nullptr) return nullptr;
  child->parent_ = this;
  Element* raw = child.get();
  warn_on_duplicate_key(*this, *raw);
  children_.push_back(std::move(child));
  // 新子元素继承本元素的宿主（与 UiRoot::wire_owner 同一契约）：不这样做的话，
  // 声明式每帧新建的元素 `host_` 恒为空——“要宿主给我焦点”的组件全部失效。
  raw->adopt_host();
  mark_layout_dirty();
  notify_structure_changed(false);
  return raw;
}

auto Element::insert_child(std::size_t index, std::unique_ptr<Element> child) -> Element* {
  if (child == nullptr) return nullptr;
  child->parent_ = this;
  Element* raw = child.get();
  const std::size_t position = index > children_.size() ? children_.size() : index;
  warn_on_duplicate_key(*this, *raw);
  children_.insert(children_.begin() + static_cast<std::ptrdiff_t>(position), std::move(child));
  raw->adopt_host();   // 同 add_child：新挂入的子元素继承宿主契约
  mark_layout_dirty();
  notify_structure_changed(false);
  return raw;
}

auto Element::remove_child(Element* child) -> std::unique_ptr<Element> {
  for (auto iterator = children_.begin(); iterator != children_.end(); ++iterator) {
    if (iterator->get() == child) {
      // **先把腾出的位置登记成损坏区，再摘**。
      //
      // 为何必须在这里（而不是靠 `mark_layout_dirty`）：
      // `mark_layout_dirty` **刻意不报 damage**（它的注释写了理由：重排会挑动兄弟，
      // 窄脏区盖不住——那条理由对“位置变了”成立，但对“这里**曾经有东西、现在没了**”
      // 不成立）。于是移除一整棵子树时，**没有任何存活元素**为腾空的那块区域负责：
      // 局部重绘只重画“有元素声称变脏”的地方，旧页的像素原封不动留在后备缓冲里。
      //
      // 实测（dev-tools 切页签）：`tree` 里已经是新的一页，屏上还是上一页；
      // 进一步验证——内容区一旦铺了不透明底色就看不见了，因为那块底色由**新页**
      // 绘制、顺带盖掉了旧像素。“铺个底色盖过去”不是修法，那是把缺陷推到
      // “必须有东西盖着才正确”。
      //
      // 顺序不能反：摘下后 `bounds_` 虽然还在，但子树可能当场被调用方释放
      // （`retire_subtree`），那时再读就是悬垂。
      record_damage_rect(iterator->get()->bounds());
      std::unique_ptr<Element> detached = std::move(*iterator);
      detached->parent_ = nullptr;
      children_.erase(iterator);
      // **清主题版本**：摘下的子树可能挂到另一棵树，而那棵树的版本号
      // 可能恰好等于本树的——不清就漏算（见 `reset_applied_theme_version`）。
      detached->reset_applied_theme_version();
      mark_layout_dirty();
      // 必须在**返回前**上报：调用方常把返回值当场释放，那之后子树已销毁，
      // 宿主再想按指针找回“指针现在在哪”就不可能了。
      notify_structure_changed(true);
      return detached;
    }
  }
  return nullptr;
}

void Element::clear_children() {
  if (children_.empty()) return;
  for (auto& child : children_) {
    if (child == nullptr) continue;
    // 同 `remove_child`：腾出的每一块都要有人负责重绘（否则旧内容留在屏上）。
    // 逐个子树各报一次而不是合并成父 bounds：父 bounds 可能远大于实际旧内容
    // （大面积卡片区），逐块上报才能让 damage 保持可裁剪的粒度。
    record_damage_rect(child->bounds());
    child->parent_ = nullptr;
    // 同 `remove_child`：这些子元素可能被调用方接走再挂到别处。
    // 即使它们随后被销毁，这只是一次树遍历（与 `children_.clear()` 同一量级）。
    child->reset_applied_theme_version();
  }
  children_.clear();
  mark_layout_dirty();
  notify_structure_changed(true);
}

auto Element::hit_test(math::Point point) const noexcept -> bool {
  if (!visible_) return false;
  return bounds_.contains(point);
}

auto Element::hit_test_children(math::Point point) const noexcept -> bool {
  for (const auto& child : children_) {
    if (child == nullptr || !child->visible()) continue;
    if (child->hit_test(point) || child->hit_test_children(point)) return true;
  }
  return false;
}

void Element::adopt_host() {
  if (parent_ != nullptr) host_ = parent_->host_;
  for (const auto& child : children_) {
    if (child != nullptr) child->adopt_host();
  }
}

auto Element::visible_rect() const noexcept -> math::Rect {
  // 口径与**绘制链**逐条对齐（`paint()` 的 `if (!visible_) return;` + `paint_impl()`
  // 的 `if (style_.clip_children) push_clip(bounds_)`）：
  //   · 自己或任一祖先不可见 ⇒ 空矩形（整棵子树都不上屏）；
  //   · `clip_children` 的祖先额外裁一道（滚动容器、声明式视口）；
  //   · **不裁剪的祖先不限制**子元素超出自己的矩形——巨出边框/阴影/凸出标签
  //     都是合法用法，拿祖先矩形硬裁会把它们误切。
  if (!visible_) return math::Rect{};
  math::Rect result = bounds_;
  for (const Element* node = parent_; node != nullptr; node = node->parent_) {
    if (!node->visible_) return math::Rect{};
    if (node->style_.clip_children) result = result.intersect(node->bounds_);
    if (result.is_empty()) return math::Rect{};
  }
  return result.is_empty() ? math::Rect{} : result;
}

void Element::notify_visibility_changed() {
  on_visibility_changed();
  for (const auto& child : children_) {
    if (child != nullptr) child->notify_visibility_changed();
  }
}


auto Element::semantics_flags() const -> SemanticsFlags {
  SemanticsFlags flags;
  flags.visible = visible_;
  flags.enabled = enabled_;
  flags.focused = focused_;
  flags.hovered = hovered_;
  flags.pressed = pressed_;
  return flags;
}

void Element::collect_semantics(SemanticsNode& node) const {
  node.id = derived_id();
  node.type = std::string(type());
  node.role = role();
  node.bounds = bounds_;
  node.text = semantics_text();
  node.value = semantics_value();
  node.flags = semantics_flags();
  for (const auto& child : children_) {
    if (!child->visible_) continue;
    SemanticsNode child_node;
    child->collect_semantics(child_node);
    node.children.push_back(std::move(child_node));
  }
}

void Element::collect_visual(VisualNode& node) const {
  node.id = derived_id();
  node.type = std::string(type());
  node.bounds = bounds_;
  node.visible = visible_;
  node.opacity = style_.opacity;
  node.fill = style_.background.a != 0U ? style_.background.to_css() : std::string{};
  node.radius = style_.radius;
  node.text = semantics_text();
  // 文本**颜色/字号/字重**上报（只在本层真的画了文字时；语义文本为空就不报）：
  // 这三项既不在语义树里、像素里也不好断言，是"标红生效了吗"唯一便宜的读数口。
  // 判据用 `style_.background` 之外的信息也可，但**以语义文本为准最诚实**——
  // 没有文本的层就算 style 里有色值，画面上也没有那笔颜色可断言。
  if (!node.text.empty()) {
    node.text_color = style_.color.to_css();
    node.font_size = style_.font_size;
    node.font_weight = std::string(ui::to_string(style_.font_weight));
  }
  node.hit_target = true;
  for (const auto& child : children_) {
    if (!child->visible_) continue;
    VisualNode child_node;
    child_node.depth = node.depth + 1;
    child->collect_visual(child_node);
    node.children.push_back(std::move(child_node));
  }
}

namespace {

/// `Style` 字段的**读回元数据表**：名字 → “怎么读成一个字符串”。
///
/// ## 为何是一张表而不是一长串 `if`
///
/// 这批字段的读写必须**同名同源**：`set` 走统一解析层（`apply_stylesheet`，
/// 它有一份权威键表），`get` 走本表。两处一旦漂移，就会出现
/// “能设、读不回来”或“读到的不是那个字段”——都是静默的。
/// 把它们排成一张表，名字与字段在同一行，加字段时不容易只改一边。
///
/// 未收录的可读字段由各组件自己的 `property_names()` 负责（如 `radius` 在
/// `Card` 上有它自己的语义），本表只补充 `Style` 这一层。
struct StyleField {
  std::string_view name;       ///< 控制通道上的属性名（= `Style` 字段名）
  std::string_view sheet_key;  ///< 统一解析层（样式串）里这个字段的键名
  std::string (*read)(const Style& style);
};

[[nodiscard]] auto fmt_f2(float v) { return std::format("{:.2f}", static_cast<double>(v)); }

/// 布局枚举的名字（与 `actions.cpp` 的 `parse_align` / `justify` 分支**同一口径**）。
///
/// 为何不复用 `ui::to_string`：那套是给语义层（`Role`/`Tone`）用的，布局枚举没有
/// 对应重载；而写入侧解析用的就是这几个字面名字，读侧必须与之对齐（否则
/// “写 `center` 读回 `Center`”——字符串不等的假失败）。
[[nodiscard]] auto align_name(Align value) -> std::string_view {
  switch (value) {
    case Align::Start: return "start";
    case Align::Center: return "center";
    case Align::End: return "end";
    case Align::Stretch: return "stretch";
  }
  return "start";
}

[[nodiscard]] auto justify_name(Justify value) -> std::string_view {
  switch (value) {
    case Justify::Start: return "start";
    case Justify::Center: return "center";
    case Justify::End: return "end";
    case Justify::SpaceBetween: return "space_between";
    case Justify::SpaceAround: return "space_around";
  }
  return "start";
}

const StyleField kStyleFields[] = {
    // —— 布局 ——
    {"width", "width", +[](const Style& s) { return fmt_f2(s.width); }},
    {"min_width", "min_width", +[](const Style& s) { return fmt_f2(s.min_width); }},
    {"max_width", "max_width", +[](const Style& s) { return fmt_f2(s.max_width); }},
    {"min_height", "min_height", +[](const Style& s) { return fmt_f2(s.min_height); }},
    {"max_height", "max_height", +[](const Style& s) { return fmt_f2(s.max_height); }},
    {"gap", "gap", +[](const Style& s) { return fmt_f2(s.gap); }},
    {"grow", "grow", +[](const Style& s) { return std::string(s.grow ? "true" : "false"); }},
    {"shrink", "shrink", +[](const Style& s) { return std::string(s.shrink ? "true" : "false"); }},
    {"wrap", "wrap", +[](const Style& s) { return std::string(s.wrap ? "true" : "false"); }},
    {"absolute", "absolute", +[](const Style& s) { return std::string(s.absolute ? "true" : "false"); }},
    {"left", "left", +[](const Style& s) { return fmt_f2(s.left); }},
    {"top", "top", +[](const Style& s) { return fmt_f2(s.top); }},
    {"right", "right", +[](const Style& s) { return fmt_f2(s.right); }},
    {"bottom", "bottom", +[](const Style& s) { return fmt_f2(s.bottom); }},
    // —— 绘制 ——
    {"background", "background", +[](const Style& s) { return s.background.to_css(); }},
    {"gradient_opacity", "gradient_opacity", +[](const Style& s) { return fmt_f2(s.gradient_opacity); }},
    {"radius", "radius", +[](const Style& s) { return fmt_f2(s.radius); }},
    {"radius_max", "radius_max", +[](const Style& s) { return fmt_f2(s.radius_max); }},
    {"opacity", "opacity", +[](const Style& s) { return fmt_f2(s.opacity); }},
    {"clip_children", "clip", +[](const Style& s) { return std::string(s.clip_children ? "true" : "false"); }},
    // —— 玻璃 ——
    {"use_theme_backdrop", "theme_backdrop", +[](const Style& s) { return std::string(s.use_theme_backdrop ? "true" : "false"); }},
    {"theme_glass", "theme_glass", +[](const Style& s) { return std::string(s.theme_glass ? "true" : "false"); }},
    {"backdrop_blur", "blur", +[](const Style& s) { return fmt_f2(s.backdrop_blur); }},
    {"backdrop_tint", "tint", +[](const Style& s) { return fmt_f2(s.backdrop_tint); }},
    {"backdrop_refraction", "refraction", +[](const Style& s) { return fmt_f2(s.backdrop_refraction); }},
    {"backdrop_dispersion", "dispersion", +[](const Style& s) { return fmt_f2(s.backdrop_dispersion); }},
    {"top_highlight", "highlight_color", +[](const Style& s) { return s.top_highlight.to_css(); }},
    {"highlight_top", "edge_top", +[](const Style& s) { return fmt_f2(s.highlight_top); }},
    {"highlight_bottom", "edge_bottom", +[](const Style& s) { return fmt_f2(s.highlight_bottom); }},
    {"highlight_left", "edge_left", +[](const Style& s) { return fmt_f2(s.highlight_left); }},
    {"highlight_right", "edge_right", +[](const Style& s) { return fmt_f2(s.highlight_right); }},
    {"highlight_width", "ring", +[](const Style& s) { return fmt_f2(s.highlight_width); }},
    // —— 玻璃短名别名（与样式串的写法一致，报账更好认）——
    {"glass_edge_top", "edge_top", +[](const Style& s) { return fmt_f2(s.highlight_top); }},
    {"glass_edge_bottom", "edge_bottom", +[](const Style& s) { return fmt_f2(s.highlight_bottom); }},
    {"glass_edge_left", "edge_left", +[](const Style& s) { return fmt_f2(s.highlight_left); }},
    {"glass_edge_right", "edge_right", +[](const Style& s) { return fmt_f2(s.highlight_right); }},
    {"glass_ring", "ring", +[](const Style& s) { return fmt_f2(s.highlight_width); }},
    {"glass_highlight", "highlight", +[](const Style& s) { return fmt_f2(static_cast<float>(s.top_highlight.a) / 255.0f); }},
    {"glass_highlight_color", "highlight_color", +[](const Style& s) { return s.top_highlight.to_css(); }},
};

[[nodiscard]] auto style_field(std::string_view name) -> const StyleField* {
  for (const auto& field : kStyleFields) {
    if (field.name == name) return &field;
  }
  return nullptr;
}

}  // namespace

auto Element::get_property(std::string_view name) const -> std::optional<std::string> {
  // `hovered` 暴露给控制通道：悬浮是**只能看像素、看不出状态**的交互态，
  // 不给读取口就只能靠截图猜（自动化验证会很脆）。
  if (name == "hovered") return hovered_ ? "true" : "false";
  // `cursor` 同理，而且更硬：光标是**系统级效果，截图里根本不存在**。
  // 没有读取口时，“悬停可选中文字应变成 I-beam”这条只能靠人眼看——
  // 回归测试完全没法钉。返回语义短串（`text`/`hand`/`arrow`…，见
  // `mouse_cursor_name`）：与平台无关，可直接在断言里比。
  //
  // 读的是 **`cursor_at(元素中心点)`**，不是 `cursor()`：很多控件按位置细分光标
  // （编辑器正文是 Text、行号栏是 Arrow；`MarkdownView` 在链接上是 Hand），
  // 而 `cursor()` 只给"整体声明"，多数组件压根不调 `set_cursor`。
  // 中心点代表"这个控件的主体区域"，是属性面能给出的最接近答案。
  if (name == "mouse_cursor") {
    const math::Point center{bounds_.x + bounds_.width * 0.5f,
                             bounds_.y + bounds_.height * 0.5f};
    return std::string(mouse_cursor_name(cursor_at(center)));
  }
  if (name == "hover_progress") return std::format("{:.3f}", static_cast<double>(hover_progress()));
  if (name == "hover_effect") return hover_effect_.enabled ? "true" : "false";
  // —— 布局枚举的读回口 ——
  //
  // `direction` / `align_items` / `align_self` / `justify` 一直在
  // `property_names()` 里（声明可写）且能 `set`（走 `actions.cpp` 的布局分支），
  // 但**读不到**——`get direction` 返回 `nullopt`。那是“声明了却读不到”的分裂，
  // 后果是自动化无从断言“这个容器到底是行还是列”（而 `Row`/`Column` 在霜天里
  // 都是 `Panel`，除了本属性没有别的区分办法）。
  //
  // 读回值必须与**写入侧解析的字面名字**一致（`parse_align` / 那个 if 链），
  // 否则“写 `center` 读回 `Center`”就成了字符串不等的假失败。
  if (name == "direction") {
    return std::string(style_.direction == FlexDirection::Row ? "row" : "column");
  }
  if (name == "align_items") return std::string(align_name(style_.align_items));
  if (name == "align_self") return std::string(align_name(style_.align_self));
  if (name == "justify") return std::string(justify_name(style_.justify));
  // 显式排版覆盖的读回口（与写入口 `set_text_*` 对称）：
  // `color` 读的是**最终生效值**（`style_.color`，已是主题或覆盖的结果），
  // 而 `color_override` 读的是"有没有显式设过"——两者用途不同：
  // 前者给"看起来对不对"，后者给"我设的有没有被主题盖掉"。
  if (name == "color") return style_.color.to_css();
  if (name == "color_override") {
    const auto& override_color = text_color_override();
    return override_color.has_value() ? std::optional<std::string>(override_color->to_css())
                                      : std::nullopt;
  }
  if (name == "tone_override") {
    const auto& override_tone = text_tone_override();
    return override_tone.has_value()
               ? std::optional<std::string>(std::string(tone_name(*override_tone)))
               : std::nullopt;
  }
  // ## 字号统一叫 `font_size`（不再叫 `size`）
  //
  // 旧名 `size` 与三维场景的 `size`（全长）**同名不同义**——那是模型最容易踩的
  // 一类坑（名字一样、含义完全无关，且两边都不报错）。
  // 这里改成与内部字段 `Style::font_size` 一致。
  //
  // 兼容期：仍接受 `size`，但走告警路径（见 set_property）。
  if (name == "font_size") return std::format("{:.2f}", static_cast<double>(style_.font_size));
  if (name == "weight") return std::string(ui::to_string(style_.font_weight));
  // —— 全部 `Style` 字段的读回口（与 `property_names()` 声明的那批同名）——
  //
  // 读**实际生效值**（`style_`），不是当初写进去的字符串：这些值会被主题回放与
  // `apply_declared_paint` 改写，调用方要断言的是“最终效果”。
  //
  // 为何集中在这里而不是各组件自己报：`Style` 是基类的，绘制也在基类
  //（`paint_box` / `paint_background`），组件层并不知道它的最终值。
  if (const auto* field = style_field(name); field != nullptr) return field->read(style_);
  // —— 动画诊断口 ——
  //
  // `animation` 返回**空串** = 未设动画（而不是 `"none"`：后者在 CSS 里是隔写，
  // 两者的语义一样但读者容易把它们当成“设了但没效果”）。
  if (name == "animation") {
    const RenderExtras* state = extras_if_any();
    return state != nullptr && state->anim_active ? std::optional<std::string>(state->animation.name)
                                                  : std::nullopt;
  }
  if (name == "animation_running") return animation_running() ? "true" : "false";
  // 本帧的动画透明度（`get` 能读到“现在到底多淡”，比截图量像素可靠）。
  if (name == "animation_opacity") {
    const anim::Props& props = animation_props();
    return props.opacity.has_value()
               ? std::optional<std::string>(std::format("{:.3f}", static_cast<double>(*props.opacity)))
               : std::nullopt;
  }
  if (name == "animation_translate") {
    return std::format("{:.2f},{:.2f}", static_cast<double>(animation_translate_.x),
                       static_cast<double>(animation_translate_.y));
  }
  if (name == "transition") {
    const RenderExtras* state = extras_if_any();
    return state != nullptr && state->transition.active()
               ? std::optional<std::string>(std::format("{:.3f}s", state->transition.duration))
               : std::nullopt;
  }
  return std::nullopt;
}

auto Element::set_property(std::string_view name, std::string_view value) -> bool {
  // 基类的**兜底写入口**（组件覆写时应在末尾转调本函数）。
  //
  // 为何只有“文字”这几项：它们都是基类的显式覆盖机制（`set_text_*`）。
  //
  // ⚠ **不能无条件接受**（2026-11-10 实测踩到）：`IconView` 的大小是
  // **直径**不是字号（`diameter`），它刻意不接受 `font_size`。基类无脑接
  // 会把“直径 vs 字号”这条语义边界抹掉（既有护欄 `ui_icon_diameter_is_not_font_size`
  // 因此变红）。判据是**元素自己声明了这些名字**（`property_names()`）——
  // 那才是“这个元素有哪些属性”的唯一真源，而不是基类猜它“像不像文字元素”。
  const auto declared = property_names();
  const auto accepts = [&declared](std::string_view candidate) {
    return std::ranges::find(declared, candidate) != declared.end();
  };
  // 基类支持的可写名：收口到 `is_base_writable_property`（与 `apply_properties`
  // 的名字识别用**同一份名单**——两处分散就会回到“认了但落不上”）。
  const auto base_accepts = [](std::string_view candidate) {
    return is_base_writable_property(candidate);
  };
  // ⚠ **名字必须与读侧一致**。实测不一致（2026-11-10）：读侧叫 `color`、
  // 协议侧叫 `text_color`——两个名字写同一状态，读又只认一个，很难查。
  if (name == "color") {
    if (!accepts("color") && !base_accepts("color")) return false;
    const auto parsed = svg::parse_color(std::string(value));
    if (!parsed.has_value()) return false;
    set_text_color(*parsed);
    return true;
  }
  if (name == "font_size" || name == "text_size") {
    if (!accepts("font_size") && !base_accepts("font_size")) return false;
    // `font_size` 是读侧与 `Style` 的名字；`text_size` 是控制通道的历史别名
    //（`actions.cpp` 的布局表用这个名字）。两个都接，写同一个状态。
    const std::string text(value);
    char* end = nullptr;
    const float size = std::strtof(text.c_str(), &end);
    if (end == text.c_str() || size <= 0.0f) return false;
    set_text_size(size);
    return true;
  }
  if (name == "weight" || name == "font_weight") {
    // `weight` 是读侧名（`read_property` 用），`font_weight` 是写侧名。
    //
    // 两个名字必须都落到 `set_text_weight`（而不是直接写 `style_`）：
    // `style_.font_weight` 是**派生值**，`Text::apply_theme` 每次都用 `weight_` 重写它；
    // 直接写 `style_` 会在下一次主题回放时被默默重置——实测症状正是
    // “`set font_weight=bold` 返回 changed、读回却是 regular、字重一点没变”。
    if (!accepts("weight") && !base_accepts("weight")) return false;
    const std::string text(value);
    if (text == "regular") {
      set_text_weight(FontWeight::Regular);
    } else if (text == "medium") {
      set_text_weight(FontWeight::Medium);
    } else if (text == "semibold" || text == "semi_bold") {
      set_text_weight(FontWeight::SemiBold);
    } else if (text == "bold") {
      set_text_weight(FontWeight::Bold);
    } else {
      return false;
    }
    return true;
  }
  // —— 全部 `Style` 字段：一律走**统一解析层** ——
  //
  // 为何不在这里逐个手写：`Style` 的键本来就有唯一权威解析器
  //（`apply_stylesheet`，DSL/XML/样式串/控制通道共用同一份键表），
  // 在这里再写一遍就是把“一个字段两个落点”重新引回来——框架自己的头注释
  //（`stylesheet.hpp`）记着这条踩过五次的教训。
  //
  // 于是：能通过样式串配的东西，都能通过 `set <名字>=<值>` 配，校验/夹取/报错
  // 与样式串完全同一套。名字不对不会静默失败（解析器会回错误）。
  if (const auto* field = style_field(name); field != nullptr) {
    SheetReport report;
    // ⚠ 写的是 **`sheet_key`**（统一解析层的键名），不是字段名——
    // 两者并不总相同：`Style::backdrop_blur` 在样式串里叫 `blur`、
    // `highlight_top` 叫 `edge_top`、`highlight_width` 叫 `ring`。
    // 直接拿字段名去拼样式串会得到“未知键”（实测：11 个键里 9 个静默不生效）。
    const std::string sheet = std::format("{} {}", field->sheet_key, value);
    const std::size_t applied = apply_stylesheet(*this, sheet, &report);
    if (applied > 0 && report.ok()) {
      // 高光色/强度需要同步存档，否则下一帧 `apply_declared_paint` 会把旧值回放回来。
      if (name == "top_highlight" || name == "glass_highlight_color" ||
          name == "glass_highlight") {
        set_top_highlight_override(style_.top_highlight);
        if (name != "glass_highlight") set_top_highlight_color_declared();
      }
      return true;
    }
    return false;
  }
  return false;
}


auto Element::property_names() const -> std::vector<std::string_view> {
  // 基类元素的**可写**表。
  //
  // ⚠ 这张表是**超集**，不是 `kUniversalPropertyNames`：`color`/`font_size`/`weight`
  // 在基类元素上确实可写（值合法就落位），但它们**不下发给组件**——
  // 因为通用护欄“表里声明的名字，`set` 必须生效（填 `"测试值"`）”会对它们必败。
  // 两者分工：这张表 = “这个元素有什么”；`with_universal` = “能无条件并给所有组件的”。
  //
  // ## 为何要声明**全部** `Style` 字段
  //
  // `Style` 的每个字段都能通过 `set style="blur 16, ring 1.2, edge_top 1.0"`
  // 一路落到绘制层（统一解析层 `apply_stylesheet` 就是四套入口的唯一落点），
  // 但**读不回来**——调用方只能凭写入值猜“到底生效了没有”，而其中多数值会被
  // 主题回放、`apply_declared_paint` 改写。实测代价：调一个边缘参数只能反复截图猜，
  // 每档还要重编一轮。
  //
  // 这里声明的是**字段名**（与 `Style` 一致），`set` 走 `apply_stylesheet`（同一个键表、
  // 同一套校验与错误回报），`get` 走字段直读。两边名字必须一处一致，
  // 否则就是“认了但落不上”。
  //
  // ## 哪些字段**不能**上这张表
  //
  // 凡是**组件自己也声明了只读**的同名字，一律不放在基类可写表里——
  // 契约测试要求“同一名字不能既声明可写又声明只读”。实测冲突的：
  //   · `height`：`HtmlView`/`Skeleton`/`StatusBar` 自报实际高度（由内容决定）。
  //
  // `color` / `font_size` **必须留在这里**：`ColorPicker` 刻意不重复声明 `color`、
  // 而是依赖基类表（它自己的 `get/set_property` 覆写了取值）——删了它
  // `color_picker_properties_expose_and_accept_color` 立刻变红。
  return {"color_override", "tone_override", "color", "font_size", "weight", "font_weight",
          // —— 布局 ——（`height` 除外，见上）
          "width", "min_width", "max_width", "min_height", "max_height",
          "gap", "grow", "shrink", "wrap", "absolute", "left", "top", "right", "bottom",
          "direction", "align_items", "align_self", "justify",
          // —— 绘制 ——
          "background", "gradient_opacity", "radius", "radius_max", "opacity", "clip_children",
          // —— 玻璃 ——
          "use_theme_backdrop", "theme_glass", "backdrop_blur", "backdrop_tint",
          "backdrop_refraction", "backdrop_dispersion",
          "top_highlight", "highlight_edges", "highlight_top", "highlight_bottom",
          "highlight_left", "highlight_right", "highlight_width",
          // —— 玻璃的短名别名（与样式串同口径，便于报账可读）——
          "glass_edge_top", "glass_edge_bottom", "glass_edge_left", "glass_edge_right",
          "glass_ring", "glass_highlight", "glass_highlight_color"};
}

auto Element::readonly_property_names() const -> std::vector<std::string_view> {
  // 基类的**只读诊断表**。
  //
  // 两类都在这里：
  // - 动画五项：反映“这一帧播到哪了”（由时间轴推出），写入无意义。
  //   要起播走 `invoke_action("animate", 预设名)`——那是**动作**不是属性。
  // - `hovered` / `hover_progress` / `hover_effect`：交互态，**只能从像素/驱动事件产生**。
  //   曾经它们在可写表里，而“可写”意味着“`set` 必须生效”——那是做不到的
  //  （实测：`set hovered=true` 没任何效果，而表在宣布它能写）。
  // - `cursor`：**系统级效果，截图里根本不存在**，不暴露就只能靠人眼看
  //  （“悬停可选中文字应变成 I-beam”这类回归完全没法钉）。
  //   它由 `cursor_at(点)` 推出，与元素坐标有关，写入无意义。
  //   名字用 `mouse_cursor`（不是 `cursor`）：`cursor` 已被 `Terminal` / `CodeEditor`
  //   用作**文本光标**位置的可写属性——同名会让两张表重叠（契约用例会红）。
  return {"animation",       "animation_running", "animation_opacity", "animation_translate",
          "transition",      "hovered",           "hover_progress",    "hover_effect",
          "mouse_cursor"};
}

auto Element::property_schema() const -> std::span<const PropertyDesc> {
  // 默认空表：**未声明的组件零成本**。
  //
  // 为何不在这里“根据 `property_names()` 自动合成一份描述”：
  // 那只能猜出 `Text` 类型与无范围，而错误的范围比没有范围更危险
  // （面板会生成一个拖到底也不动的控件）。宁缺毋滥。
  return {};
}

auto Element::invoke_action(std::string_view action, std::string_view argument) -> bool {
  if (action == "click" || action == "activate") {
    activate();
    return true;
  }
  if (action == "focus") {
    set_focused(true);
    return true;
  }
  if (action == "blur") {
    set_focused(false);
    return true;
  }
  // 动画的**动作**入口（属性面只暴露只读诊断，原因见 `readonly_property_names`）：
  //   invoke animate <预设名>   —— 用内置预设起播（名字见 `anim::preset_names()`）
  //   invoke stop-animation     —— 清除动画
  // 为何走动作而不走 `set animation=…`：起播是**带副作用的动作**（重置起点、标脏、
  // 请求续帧），而 `set` 的契约是“改一个值”——把它做成属性会让
  // “重复 `set` 同一个名字”反复重播（声明式每帧下发属性时会变成死循环动画）。
  if (action == "animate") {
    return set_preset_animation(argument);
  }
  if (action == "stop-animation") {
    clear_animation();
    return true;
  }
  return false;
}

void Element::mark_dirty() {
  dirty_ = true;
  for (Element* current = parent_; current != nullptr; current = current->parent_) {
    current->dirty_ = true;
  }
  // 增量重绘：把"我变了"上报给所在树的根（UiRoot 帧首收集）
  record_damage();
}

void Element::record_damage() const noexcept {
  // **不可见元素不上报**（含被隐藏在另一页 / 父链上有 `visible=false`）：
  // 它的变更不可能造成可见损坏——没人画它。
  //
  // 为何这条不能只靠调用方（实测驱动，2026-12-03）：
  // `request_animation` / `Advance` 现在都判了可见性，但**旧写法/组件自写**的
  // 上报路径仍有（如编辑器 `paint_content` 里的兜底推进）。而不可见元素的
  // `paint_margin_hint` 永远停在 −1（`paint` 在 `visible_` 处就返回），
  // 于是它一上报就要求整帧——一个隐藏页里的 18px 转圈能把整页逼成 45fps
  // 全量重绘（实测 `full_culprit=demo-code-editor`）。
  //
  // 语义上也成立：重新可见时 `set_visible` 会 `mark_layout_dirty` → 重绘，
  // 那一帧会把它完整画一遍。
  if (!effective_visible()) return;
  const Element* top = this;
  for (const Element* current = parent_; current != nullptr; current = current->parent_) {
    top = current;
  }
  if (extras_if_any() == nullptr || extras().paint_margin_hint < 0.0f) {
    // **零几何元素不占像素：它的变更不可能造成可见损坏，不该要求整帧。**
    //
    // 为何这条单独成立（不依赖 margin 是否已知）：`bounds` 为空时，
    // `bounds_.inflate(margin)` 也只会得到 margin 大小的包围盒——而它实际画不出任何东西
    // （`Element::paint` 的 `paint_box` 第一行就是 `if (bounds_.is_empty()) return;`）。
    //
    // 实测代价：gbcode 稳态下一次改文字事件里有 **226 次**这样的 `needs_full`
    // （git/终端面板隐藏时的 0×0 控件），于是每次交互都退化成整帧。
    if (bounds_.is_empty()) return;
    // 非零几何且从未绘制过 → 外扩量未知，保守要求整帧。
    // 记下**是谁**要的（第一个报的为准：后面再报也不会改变本帧结局，不必重写字符串）。
    RenderExtras& root_state = top->extras();
    if (!root_state.damage_needs_full) {
      root_state.damage_full_culprit = derived_id().empty() ? std::string(type()) : derived_id();
    }
    root_state.damage_needs_full = true;
    root_state.damage_valid = true;
    return;
  }
  const RenderExtras& self = extras();
  const math::Rect extent = bounds_.inflate(self.paint_margin_hint);
  RenderExtras& top_state = top->extras();
  // 包围盒（保守上界/诊断）与**逐块列表**（真正的增加重绘依据）同时维护。
  top_state.damage = top_state.damage_valid ? top_state.damage.union_with(extent) : extent;
  top_state.damage_list.push_back(extent);
  top_state.damage_valid = true;
}

void Element::record_damage_rect(math::Rect rect) const noexcept {
  // 空矩形不登记（与 `record_damage` 对零几何元素的处理同一逻辑：画不出的东西
  // 不占像素）。矩形有效性由调用方保证（它是唯一知道“改了哪块”的人）。
  if (rect.is_empty()) return;
  const Element* top = this;
  for (const Element* current = parent_; current != nullptr; current = current->parent_) {
    top = current;
  }
  RenderExtras& top_state = top->extras();
  top_state.damage = top_state.damage_valid ? top_state.damage.union_with(rect) : rect;
  top_state.damage_list.push_back(rect);
  top_state.damage_valid = true;
}

auto Element::take_damage() const noexcept -> DamageReport {
  DamageReport report;
  const RenderExtras& state = extras();
  report.rect = state.damage;
  report.valid = state.damage_valid;
  report.needs_full = state.damage_needs_full;
  report.full_culprit = state.damage_full_culprit;
  report.pieces = state.damage_list;
  RenderExtras& mutable_state = extras();
  mutable_state.damage = math::Rect{};
  mutable_state.damage_list.clear();
  mutable_state.damage_valid = false;
  mutable_state.damage_needs_full = false;
  mutable_state.damage_full_culprit.clear();
  return report;
}

void Element::mark_layout_dirty() {
  layout_dirty_ = true;
  dirty_ = true;
  for (Element* current = parent_; current != nullptr; current = current->parent_) {
    current->layout_dirty_ = true;
    current->dirty_ = true;
  }
  // **刻意不在这里 `record_damage()`**。
  //
  // 重排会挑动兄弟（挨着排的元素跟着位移），波及范围难界定——因此“需要重排”
  // 在 `paint_frame` 里走的是**整帧**（`damage_empty` 或 `layout()` 的几何签名）。
  // 若在这里上报一个“本元素 bounds”的窄脏区，会让布局变更也能通过 `use_full`
  // 检查走局部重绘，**而那个窄区盖不住被挑动的兄弟**。
  // 回归：`tests/ui_damage_test.cpp` 的 `damage_layout_change_falls_back_to_full_frame`。
}

void Element::clear_dirty() noexcept {
  dirty_ = false;
  layout_dirty_ = false;
}

// —— 动画（CSS 式；引擎在 `st/ui/animation.cpp`）——

void Element::set_animation(anim::Animation animation, anim::Keyframes frames) {
  if (animation.empty() || frames.empty()) {
    clear_animation();
    return;
  }
  RenderExtras& state = extras();
  state.animation = std::move(animation);
  // **归一化在设值时做一次**（排序/去重/补端点）：采样是每帧都跑的，
  // 把排序放在采样里等于每帧排一次序（动画越复杂越贵，且排序结果毫无变化）。
  state.keyframes = std::move(frames).normalized();
  state.anim_active = true;
  state.anim_running = true;
  // 起点由**首帧绘制**定（`-1`）：这样“设好动画、下帧才上屏”的元素不会因为
  // 构造与首帧之间的时间差而生从半程开始播。
  state.anim_start = -1.0;
  state.anim_props = anim::Props{};
  mark_dirty();
}

auto Element::set_preset_animation(std::string_view preset) -> bool {
  std::optional<anim::Keyframes> frames = anim::preset_keyframes(preset);
  std::optional<anim::Animation> animation = anim::preset_animation(preset);
  if (!frames.has_value() || !animation.has_value()) {
    // 名字不存在：**不静默装个空的**——那会让“写错动画名”看起来像“动画生效了但看不出”。
    ST_LOG_WARN("未知的动画预设：{}（可用：fadeIn/fadeInUp/fadeOut/modalIn/slideInLeft/"
                "slideInRight/pulse/shake）", preset);
    return false;
  }
  set_animation(std::move(*animation), std::move(*frames));
  return true;
}

void Element::clear_animation() {
  const RenderExtras* state = extras_if_any();
  if (state == nullptr || !state->anim_active) return;
  RenderExtras& mutable_state = extras();
  mutable_state.anim_active = false;
  mutable_state.anim_running = false;
  mutable_state.anim_start = -1.0;
  mutable_state.anim_props = anim::Props{};
  animation_translate_ = math::Point{};
  animation_scale_ = 1.0f;
  mark_dirty();
}

void Element::set_animation_delay(double seconds) {
  const RenderExtras* state = extras_if_any();
  if (state == nullptr || !state->anim_active) return;
  RenderExtras& mutable_state = extras();
  mutable_state.animation.delay = seconds;
  // 改延迟等于“重新计时”：起点抬到下帧（否则已播的时长会跟新延迟叠在一起）。
  mutable_state.anim_start = -1.0;
  mark_dirty();
}

auto Element::transition_configured() const noexcept -> bool {
  const RenderExtras* state = extras_if_any();
  return state != nullptr && state->transition.active();
}

auto Element::animation_running() const noexcept -> bool {  const RenderExtras* state = extras_if_any();
  return state != nullptr && state->anim_running;
}

auto Element::animation_props() const noexcept -> const anim::Props& {
  static const anim::Props kEmpty{};
  const RenderExtras* state = extras_if_any();
  return state != nullptr ? state->anim_props : kEmpty;
}

auto Element::animation_transforms() const noexcept -> bool {
  return animation_translate_.x != 0.0f || animation_translate_.y != 0.0f ||
         animation_scale_ != 1.0f;
}

void Element::set_transition(anim::Transition transition) {
  RenderExtras& state = extras();
  state.transition = std::move(transition);
  state.transition_start = -1.0;
  state.transition_running = false;
  state.transition_from = anim::Props{};
  state.transition_to = anim::Props{};
  state.style_snapshot = anim::Props{};
  mark_dirty();
}

void Element::clear_transition() {
  const RenderExtras* state = extras_if_any();
  if (state == nullptr || !state->transition.active()) return;
  RenderExtras& mutable_state = extras();
  mutable_state.transition = anim::Transition{};
  mutable_state.transition_start = -1.0;
  mutable_state.transition_running = false;
  mutable_state.transition_from = anim::Props{};
  mutable_state.transition_to = anim::Props{};
  mutable_state.style_snapshot = anim::Props{};
  mark_dirty();
}

auto Element::transition_active() const noexcept -> bool {
  const RenderExtras* state = extras_if_any();
  return state != nullptr && state->transition_running;
}

namespace {

/// 把一份 `Style` 里**可动画的项**取成 `Props`（过渡的起止点与“值变没变”判据）。
[[nodiscard]] auto snapshot_style(const Style& style) -> anim::Props {
  anim::Props out{};
  out.opacity = style.opacity;
  out.background = style.background;
  out.border_color = style.border_color;
  out.color = style.color;
  out.radius = style.radius;
  out.border_width = style.border_width;
  out.font_size = style.font_size;
  return out;
}

/// 把动画/过渡算出的属性**写进一份 `Style` 副本**（返回 `paint_style()` 要用的快照）。
void apply_props(Style& style, const anim::Props& props) {
  // 逐项只在声明了才写——**未声明的项必须保持样式原值**（关键帧 `from{opacity:0}`
  // 只该动 opacity，若把其余字段写成默认值，背景色也会被一起冲掉）。
  if (props.opacity.has_value()) style.opacity = *props.opacity;
  if (props.background.has_value()) style.background = *props.background;
  if (props.border_color.has_value()) style.border_color = *props.border_color;
  if (props.color.has_value()) style.color = *props.color;
  if (props.radius.has_value()) style.radius = *props.radius;
  if (props.border_width.has_value()) style.border_width = *props.border_width;
  if (props.font_size.has_value()) style.font_size = *props.font_size;
}

}  // namespace

void Element::apply_declared_overrides(const Theme& theme) {
    // 页面底渐变最先（它是“我比默认更靠后”的底，后面的 `surface`/`fill` 应当盖过它）。
    apply_theme_backdrop(theme);
    apply_surface(theme);
    apply_text_overrides();
    // 外观规则回放：Tokens 从新主题现解析——换肤一致性只在 `apply_appearance` 一处发生。
    if (extras_ != nullptr && extras_->appearance.has_value()) {
      const Tokens tokens(theme);
      (void)ui::apply_appearance(*this, tokens, *extras_->appearance);
    }
    // 显式填充/描边**必须排在 `appearance` 之后**：`elevation`/`variant` 档位走的也是
    // `apply_appearance`，它会把 `background` 重置成 `elevation_surface()`。
    apply_declared_paint(theme);
    // **玻璃缺省档排在声明回放之后**（2026-11-23 调顺序）：旧顺序是玻璃在前，
    // 那时 `apply_theme_glass` 会把主题底色**写进存档**，于是需要
    // `fill_override_from_declaration` 去区分“谁写的”。现在玻璃**只写 `style_`、
    // 不碰存档**，于是存档恒等于“调用方声明了什么”（单一事实源），那个区分字段
    // 与 `top_highlight_base_alpha`（因回写存档而需另存原始强度）都随之消失。
    // 前提是它必须排在声明之后：显式 `fill` 已落，玻璃看一眼存档就知道该不该让位。
    apply_theme_glass(theme);
    apply_text_overrides();   // 文本显式覆盖最后回放（盖过 appearance 的 text）
  }

void Element::apply_theme_backdrop(const Theme& theme) {
    if (!style_.use_theme_backdrop) return;
    if (const auto& gradient = theme.backdrop_gradient()) {
      style_.set_gradient_background(*gradient, theme.colors().bg);
    } else {
      style_.set_solid_background(theme.colors().bg);   // 无渐变则退回纯色
    }
  }

void Element::apply_theme_glass(const Theme& theme) {
    if (!style_.theme_glass) return;
    // **只在调用方没显式要求底色时**才用主题档：`theme_glass` 是“缺省值”，
    // 而 `fill` 是“这块就是某色”；无条件盖底会把显式的 `fill` 吃掉。
    // 判据直接查存档：本函数**不再写入** `fill`（旧实现会写，于是必须用
    // `fill_override_from_declaration` 再区分“谁写的”）。现在存档只由声明写入。
    if (extras_ == nullptr || !extras_->declared_paint.fill.has_value()) {
      style_.set_solid_background(theme.metrics().glass_fill);
    }
    // `tint` 同理：**显式声明优先**（实测 2026-11-19：无条件写 tint 会把运行时
    // `set glass=…tint:0.9` 盖回 0.22——现象是“回读成功、画面完全不变”）。
    if (!style_.backdrop_tint_declared) {
      style_.backdrop_tint = theme.metrics().glass_tint;
    }
    // **高光颜色随主题**（2026-11-19 用户：“高光亮度和颜色要随主题背景”）：
    // 只在调用方**没显式给颜色**时取主题值，强度保持调用方给的比例、按主题的
    // `glass_highlight_strength` 再乘一道亮度（暗底白线对比远高于亮底，不降会“白得发假”）。
    //
    // 旧实现还要 `top_highlight_base_alpha`（另存“原始强度”）与 `top_highlight_color_declared`，
    // 因为那时本函数**每帧**跑且会把合成结果**回写存档**——存档里的 `a` 已乘过 `strength`，
    // 下帧再乘就逐帧衰减到 0；且首帧 `style_.top_highlight.a` 还是 0 → 跳过合成 → 黑边。
    // 现在只在主题变更时跑、且**不回写存档**，两个前提都没了，两个字段随之消失。
    if (extras_ != nullptr && extras_->declared_paint.top_highlight.has_value() &&
        !extras_->declared_paint.top_highlight_color_declared) {
      const math::Color tint = theme.metrics().glass_highlight;
      const float strength = theme.metrics().glass_highlight_strength;
      const std::uint8_t base_alpha = extras_->declared_paint.top_highlight->a;
      if (base_alpha != 0U) {
        const auto scaled = static_cast<std::uint8_t>(std::clamp(
            static_cast<float>(base_alpha) * strength, 0.0f, 255.0f));
        style_.top_highlight = math::Color{tint.r, tint.g, tint.b, scaled};
      }
    }
  }

void Element::apply_declared_paint(const Theme& theme) {
    (void)theme;
    if (extras_ == nullptr) return;
    const PaintDeclarations& paint = extras_->declared_paint;
    if (!paint.any()) return;   // 无声明：整个回放空转，直接跳过
    // 逐项回放。顺序内只有一条拘束：`fill` 与 `surface` 都给时它优先（与
    // `BoxProps` 文档口径一致）；其余四项彼此正交。
    if (paint.fill.has_value()) {
      // 走 `set_solid_background`：它清掉组件可能铺的渐变，
      // 否则渐变残影会盖住显式要求的纯色（与 `apply_surface` 同一条义务）。
      style_.set_solid_background(*paint.fill);
    }
    if (paint.border_color.has_value()) style_.border_color = *paint.border_color;
    // 显式高光：`Card::apply_theme` 按抬升档位重写它，而 `elevation = Flat`
    //（青璃卡片必需）会把 `highlight:0.75` 抹成透明。
    if (paint.top_highlight.has_value()) style_.top_highlight = *paint.top_highlight;
    // 显式阴影（含**内阴影**）：`Card::apply_theme` 在抬升档位 0 时清空 `shadow`。
    if (paint.shadow.has_value()) style_.shadow = *paint.shadow;
    // 显式描边宽度最后落（描边画在高光之后，所以它得能看到高光的最终值）。
    if (paint.border_width.has_value()) style_.border_width = *paint.border_width;
  }

void Element::apply_surface(const Theme& theme) {
    if (extras_ == nullptr || extras_->surface == Surface::None) return;
    const Palette& colors = theme.colors();
    switch (extras_->surface) {
      case Surface::None: return;
      // 逐档都走 `set_solid_background`：`surface` 的语义是“我要**这个纯色底**”，
      // 而组件可能已经铺了渐变（Button 的 Primary）——只写 `background` 会让渐变残影盖住它。
      case Surface::Base: style_.set_solid_background(colors.surface); return;
      case Surface::Alt: style_.set_solid_background(colors.surface_alt); return;
      case Surface::Sunken: style_.set_solid_background(colors.surface_sunken); return;
      // 内容区（编辑器/差异视图这些"阅读面"）：走 `code_bg`。
      //
      // 为何不再用 `sunken`/`raised`（2026-12-04，用户要求编辑器配色对齐 VSCode）：
      // `surface_sunken` 是**全局凹槽**语义（输入框/代码块/面板内槽），
      // 而 `ui_theme_test` 锁着它比面板暗 ≥1.10——那是外壳的层次约束，
      // 与"编辑器自己的底色"不是同一件事。
      // 内容区只服务编辑器，改用专用 token 后：
      //   · 深色 → VSCode `editor.background` #1E1E1E；
      //   · 亮色 → VSCode `editor.background` #FFFFFF（与旧值相同）。
      // 两者都不再受外壳阶梯的约束。
      case Surface::Content:
        style_.set_solid_background(colors.code_bg);
        return;
    }
  }

void Element::set_text_tone(Tone tone) {
    extras().text_tone_override = tone;
    extras().text_color_override.reset();
    // 色调要查主题才能得出具体色值：有宿主就当场解，没宿主要等下一帧。
    if (const Theme* theme = host() != nullptr ? host()->host_theme() : nullptr) {
      style_.color = tone_color(*theme, tone);
    }
    mark_dirty();
  }

void Element::apply_text_overrides() {
    const RenderExtras* state = extras_if_any();
    if (state == nullptr) return;   // 从未设过覆盖：不动（连分配都不做）
    if (state->text_color_override.has_value()) style_.color = *state->text_color_override;
    if (state->text_size_override >= 0.0f) style_.font_size = state->text_size_override;
    if (state->text_weight_override.has_value()) style_.font_weight = *state->text_weight_override;
  }

void Element::clear_text_overrides() {
    RenderExtras* state = extras_if_any() != nullptr ? extras_.get() : nullptr;
    if (state != nullptr) {
      state->text_color_override.reset();
      state->text_tone_override.reset();
      state->text_size_override = -1.0f;
      state->text_weight_override.reset();
    }
    mark_layout_dirty();
  }

auto Element::advance_hover(const RenderContext& context) const -> float {
  RenderExtras& state = extras();   // 惰性创建：第一次推进悬浮过渡时才分配
  const float target = hovered_ ? 1.0f : 0.0f;
  const double duration = context.theme.metrics().hover_duration;
  const double now = context.time_seconds;
  // `advancing`：时间在走吗？静态帧（首帧/离屏单帧/测试）直接到位，
  // 免得画面停在半程。这条与 `Switch::knob_progress` 同一口径。
  const bool advancing = now > state.last_hover_time;
  state.last_hover_time = now;

  // ⚠ 这里必须严格区分"正在过渡"与"已经静止"。
  // 早先的写法是"只要 elapsed < 1 就声明 animating"，而静止元素每帧都会把
  // `hover_start_` 重置为当前时间 → elapsed 恒为 0 → **永久声明 animating**
  // → 根节点每帧都脏 → 应用 100% 占一个核（实测 6 秒耗 6.12 秒 CPU）。
  // 忙循环对"帧耗时基准"是不可见的，所以当时没被测出来。
  if (state.hover_start >= 0.0) {   // —— 过渡中 ——
    if (duration <= 0.0 || !advancing) {
      state.hover_t = target;
      state.hover_start = -1.0;
      state.hover_animating = false;
      return state.hover_t;
    }
    const double progress = (now - state.hover_start) / duration;
    if (progress >= 1.0) {
      state.hover_t = target;
      state.hover_start = -1.0;
      state.hover_animating = false;
    } else {
      state.hover_t = state.hover_from + (target - state.hover_from) * static_cast<float>(progress);
      state.hover_animating = true;   // 只在这一支声明"还要下一帧"
      // 同时上报损坏区：过渡帧只需重画该元素那块（增量重绘；否则下一帧
      // 损坏区为空 → 回落整帧，实测悬停过渡仍然每帧全屏）。
      record_damage();
    }
    return state.hover_t;
  }

  // —— 静止：只有目标与当前值不同才启动过渡 ——
  if (state.hover_t != target) {
    if (duration <= 0.0 || !advancing) {
      state.hover_t = target;   // 静态帧直接落位（不卡半程）
      state.hover_animating = false;
      return state.hover_t;
    }
    state.hover_from = state.hover_t;   // 从**当前视觉进度**接着动（不跳变）
    state.hover_start = now;
    state.hover_animating = true;
    record_damage();
    return state.hover_t;
  }
  state.hover_animating = false;   // 真正静止：不请求下一帧
  return state.hover_t;
}

auto Element::advance_animation(const RenderContext& context) const -> bool {
  const RenderExtras* existing = extras_if_any();
  const bool has_animation = existing != nullptr && existing->anim_active;
  const bool has_transition = existing != nullptr && existing->transition.active();
  if (!has_animation && !has_transition) {
    animation_translate_ = math::Point{};
    animation_scale_ = 1.0f;
    return false;
  }
  RenderExtras& state = extras();
  anim::Props combined{};
  bool running = false;

  if (state.anim_active) {
    if (state.anim_start < 0.0) state.anim_start = context.time_seconds;
    if (context.reduced_motion) {
      // 无障碍：不播中间帧，直接落终态。用“一个足够大的 elapsed”让采样器
      // 走**它自己的结束分支**（而不是让这里再造一套“终态是什么”的逻辑）——
      // 两份实现必然漂移（`fill`/`direction`/`iterations` 全都参与终态判定）。
      const double span = state.animation.delay +
                          state.animation.duration *
                              static_cast<double>(state.animation.iterations > 0
                                                      ? state.animation.iterations
                                                      : 1) +
                          1.0;
      const anim::Sample sample =
          anim::sample_animation(state.keyframes, state.animation, span);
      state.anim_props = sample.props;
      state.anim_running = false;
    } else {
      const anim::Sample sample = anim::sample_animation(
          state.keyframes, state.animation, context.time_seconds - state.anim_start);
      state.anim_props = sample.props;
      state.anim_running = sample.running;
      running = running || sample.running;
    }
    combined = anim::overlay_props(combined, state.anim_props);
  }

  if (state.transition.active()) {
    const anim::Props target = snapshot_style(style_);
    if (!state.style_snapshot_valid) {
      // 第一次推进：只记基准，**不开过渡**（否则首帧会无端播一段）。
      state.style_snapshot = target;
      state.style_snapshot_valid = true;
    } else if (!anim::props_equal(target, state.style_snapshot)) {
      // 值变了：从“当前视觉值”起步（不是从上一份声明的目标值——那会让
      // 连续多次变化（如快速划过一排按钮）出现跳变）。
      anim::Props from = state.style_snapshot;
      anim::Props current = anim::lerp_props(
          state.transition_from, state.transition_to,
          anim::transition_progress(state.transition,
                                    state.transition_start < 0.0
                                        ? 0.0
                                        : context.time_seconds - state.transition_start));
      // 只把**参与过渡的属性**换成当前视觉值，其余用新目标（新目标里没动的项不追）。
      from = anim::overlay_props(from, current);
      state.transition_from = from;
      state.transition_to = target;
      state.transition_start = context.time_seconds;
      state.transition_running = true;
      state.style_snapshot = target;
    }
    if (state.transition_running) {
      // 无障碍：直接落位（不播中间帧）。
      const float progress =
          context.reduced_motion
              ? 1.0f
              : anim::transition_progress(state.transition,
                                          context.time_seconds - state.transition_start);
      if (progress >= 1.0f) {
        state.transition_running = false;
      } else {
        running = true;
      }
      const anim::Props interpolated =
          anim::lerp_props(state.transition_from, state.transition_to, progress);
      combined = anim::overlay_props(combined, interpolated);
    }
  }

  // 几何变换取**动画**的属性（过渡不参与位移：过渡的触发是“值变了”，
  // 而位移/缩放没有“样式值”可比较——它们是动画专有的表达）。
  animation_translate_ = math::Point{state.anim_props.translate_x.value_or(0.0f),
                                     state.anim_props.translate_y.value_or(0.0f)};
  animation_scale_ = state.anim_props.scale.value_or(1.0f);

  if (combined.empty()) {
    return running;
  }
  state.animated_style = style_;
  apply_props(state.animated_style, combined);
  // 位置变了 → 本帧必须重画（损坏区由续帧协议带着上报）。
  if (running) {
    record_damage();
    // **几何变化时的损坏区要盖住“旧位置 + 新位置”**：只报原地那一块，
    // 元素滑出之后的残影就没人清（局部重绘路径会把画布上的旧像素留着）。
    if (animation_transforms()) {
      const float margin = state.paint_margin_hint > 0.0f ? state.paint_margin_hint : 0.0f;
      const math::Rect here = bounds_.inflate(margin);
      const math::Rect there = bounds_.offset(animation_translate_.x, animation_translate_.y)
                                   .inflate(margin);
      record_damage_rect(here.union_with(there));
    }
  }
  return running;
}

auto Element::paint_style() const noexcept -> const Style& {
  if (style_override_ != nullptr) return *style_override_;
  const RenderExtras* state = extras_if_any();
  if (state == nullptr) return style_;
  // 判据是“本帧动画/过渡真的算出了覆盖”而不是“设过动画”：后者在播完之后
  // 仍为真（`fill: none` 时终态就是原样式），那时应当回到零成本的 `style_`。
  if (state->anim_props.empty() && !state->transition_running) return style_;
  return state->animated_style;
}

auto Element::content_box() const noexcept -> math::Rect { return bounds_.inset(style_.padding); }

void Element::measure(const RenderContext& context, const Constraints& constraints) {
  const float horizontal_padding = style_.padding.horizontal();
  const float vertical_padding = style_.padding.vertical();
  // **可用尺寸要回退到 `available_*`**（不能直接取 `max_*`）。
  //
  // `max_*` 是**上界**，而行布局给子节点的上界是 `kUnbounded`（1e9）——
  // 直接拿它算可用宽，无界就会一层层传下去：Row(avail=1150) → Card(max=1e9
  // avail=1150) → 内层容器(max=1e9 avail=**1e9**)，下游再也拿不到真实宽度。
  // 后果是自适应的文本/视图只能回退到兑底宽（或把内容压成细条），
  // 而父级仍按行宽摆位——**宽度不随内容走**（实测：161 字符的推理块只有 80px 宽）。
  //
  // 这正是 `fill_width` 存在的理由（`Constraints` 旁有它的说明）：
  // “`available_*` 才是父级**实际可用**的尺寸”。
  const float own_width_constraint =
      style_.has_explicit_width() ? style_.width : kAuto;
  float available_width =
      fill_width(constraints, own_width_constraint, constraints.available_width);
  // **本元素自己的 `max_width`/`min_width` 也要约束给子元素的可用宽**。
  //
  // 遗漏它的后果（实测 2026-11-18）：气泡 `Card` 声明了 `max_width=520`
  // （气泡上限），但它给子元素的「可用宽」仍是父级的 1106——子控件按 1106 排版
  // （行少、内容矮），而 `arrange` 只拿到真实 488（行多、内容高）。
  // 两边口径分家 ⇒ 内容末行被裁、*且多轮重排不收敛*（每轮都各自按自己的宽排）。
  //
  // 口径与全仓其它夹取一致：先父级上界，再自己的 `min/max`（显式声明优先）。
  available_width = std::clamp(available_width, style_.min_width, style_.max_width);
  available_width = std::max(0.0f, available_width - horizontal_padding);
  const float available_height =
      style_.has_explicit_height() ? style_.height - vertical_padding : constraints.max_height;

  const bool row = style_.direction == FlexDirection::Row;
  // **wrap 只在有可用宽约束时才可能生效**：没有上界就永远装得下，自然只有一行。
  const bool wrapping = row && style_.wrap && available_width < kUnbounded;
  float main_total = 0.0f;
  float cross_max = 0.0f;
  std::size_t visible_children = 0;
  std::vector<math::Size> child_sizes;
  if (wrapping) child_sizes.reserve(children_.size());

  for (auto& child : children_) {
    if (!child->visible_) continue;
    // **绝对定位的子元素不进流，也不参与父的测量**（与 `layout_children` 同一口径）。
    //
    // 但它**自己要被量一次**：`place_absolute` 拿的是 `measured_size()`，而绝对定位
    // 元素的 `width/height` 常为 `kAuto`（靠内容定尺寸）。跳过量会把它摆成 0×0。
    //
    // 为何必须跳过（实测）：`Style::absolute` 的文档承诺“不影响父的 `measure`”，
    // 而旧实现只改了一半（排流跳了、测量没跳）。后果是任何 absolute 覆盖层
    //（连线层、缩略图、拖拽浮标）都会把父容器量得更大 → 兄弟位置、页面高度、
    // 滚动范围全跟着变，而样式里明明写着 absolute、`get` 回来也是 true。
    if (child->style().absolute) {
      // 约束与流内子元素**完全一致**（只是不把结果计入本元素的尺寸）：
      // 绝对定位改变的是“占不占位”，不是“能多大”。约束不同的话，同一个子元素
      // 在两种摆法下会量出不同尺寸——那不是这个字段该管的事。
      Constraints own;
      own.max_width = row ? (wrapping ? available_width : kUnbounded) : available_width;
      own.max_height = row ? available_height : kUnbounded;
      own.available_width = available_width;
      own.available_height = available_height;
      child->measure(context, own);
      continue;
    }
    Constraints child_constraints;
    // **换行的行里，子项上界 = 行自己的可用宽**（不是 `kUnbounded`）。
    //
    // 为何：换行的意义就是“装不下就换行”，而那假定了子项**不会比行更宽**。
    // 上一版对行内子项给的是无界宽，于是超长标签的按钮按自身内容量出
    // **528px（而行只有 484）**：它既不换行也不被夹，右端连边框一起跑到
    // 卡片外面（实测：相期选项按钮的尾字与圆角在卡片外，看不见也点不到）。
    // 约束到行宽后，“超长文本怎么办”交回控件自己（省略号 / 折行）。
    child_constraints.max_width = row ? (wrapping ? available_width : kUnbounded) : available_width;
    child_constraints.max_height = row ? available_height : kUnbounded;
    child_constraints.available_width = available_width;
    child_constraints.available_height = available_height;
    child->measure(context, child_constraints);
    const math::Size child_size = child->measured_size();
    main_total += main_size(style_.direction, child_size);
    cross_max = std::max(cross_max, cross_size(style_.direction, child_size));
    if (wrapping) child_sizes.push_back(child_size);
    ++visible_children;
  }
  if (visible_children > 1) main_total += style_.gap * static_cast<float>(visible_children - 1);

  float width = 0.0f;
  float height = 0.0f;
  if (row) {
    if (wrapping && !child_sizes.empty()) {
      // 换行容器的尺寸**不能**把小节点宽高"全累加"（那是单行语义）：
      // 宽度取最宽的一行、高度取各行高之和。缺了这段，容器高度只等于最高的一行，
      // 于是第二行起被父容器裁掉——图标全表这类界面会直接少一半（实测踩到）。
      float line_width = 0.0f;
      float line_height = 0.0f;
      float widest_line = 0.0f;
      float total_height = 0.0f;
      bool line_empty = true;
      for (const math::Size& size : child_sizes) {
        if (!line_empty && line_width + style_.gap + size.width > available_width) {
          widest_line = std::max(widest_line, line_width);
          total_height += line_height + style_.gap;
          line_width = size.width;
          line_height = size.height;
        } else {
          line_width += (line_empty ? 0.0f : style_.gap) + size.width;
          line_height = std::max(line_height, size.height);
        }
        line_empty = false;
      }
      widest_line = std::max(widest_line, line_width);
      total_height += line_height;
      // 行宽不会超过可用宽（超过就换行了）；夹一刀防止单个超宽子节点把容器撑破
      width = std::min(widest_line, available_width);
      height = total_height;
    } else {
      width = main_total;
      height = cross_max;
    }
  } else {
    width = cross_max;
    height = main_total;
  }

  if (style_.has_explicit_width()) {
    width = style_.width;
  } else {
    width += horizontal_padding;
  }
  if (style_.has_explicit_height()) {
    height = style_.height;
  } else {
    height += vertical_padding;
  }

  width = std::clamp(width, style_.min_width, style_.max_width);
  height = std::clamp(height, style_.min_height, style_.max_height);
  if (constraints.max_width < kUnbounded) width = std::min(width, constraints.max_width);
  if (constraints.max_height < kUnbounded) height = std::min(height, constraints.max_height);
  measured_ = math::Size{width, height};
}

void Element::place_absolute(const RenderContext& context, Element& child, math::Rect content) {
  const Style& child_style = child.style();
  math::Size size = child.measured_size();
  if (child_style.width != kAuto) size.width = child_style.width;
  if (child_style.height != kAuto) size.height = child_style.height;
  float x = child_style.left >= 0.0f ? content.x + child_style.left : content.x;
  float y = child_style.top >= 0.0f ? content.y + child_style.top : content.y;
  // 右/下缘锚定：优先于 left/top（两者同给时以**具体边**为准，与 CSS 的
  // “left+right 同时给则由宽度反解”不同——这里选择更可预测的那个：
  // 贴右缘是常见需求，而“又贴左又贴右”等于让别人替你算宽，不如用 width）。
  //
  // ⚠ 右缘基准用的是**本元素的 bounds_ 右缘**，不是 `content` 的：
  // `content` 已扣过 padding，贴右缘若按它算会往左缩一个 padding。
  // 而“贴右缘”的直觉是“贴容器的右边缘”（与 CSS 一致）。
  //
  // **两边缘都锚定且没给尺寸 = 拉伸**（CSS 的 `left:0; right:0` 语义）。
  //
  // 为何需要它：全宽/全高的覆盖层（桌面壳的底栏、页面级遮罩、横幅）必须**跟随容器**
  // 宽度，而“显式给 width”要把窗口宽度抄一份到样式里（窗口一改就不对）。
  //
  // ## 两个基准**必须统一**（2026-11-15 实测踩过）
  //
  // `left/top` 以**内容盒**（已扣 padding）为原点，而 `right/bottom` 以**边框盒**右缘
  // 为基准——两边基准不同，则“四边归零”不再是铺满：实测 112px 图标格、padding 6，
  // 拉伸结果宽 106（左边进 6、右边不进），而 106 是个“不左不右”的怪数。
  // 修法：拉伸时把左边也换到**边框盒**坐标（`bounds_.x + left`，与 CSS 同口径）。
  //
  // 为何拉伸判定必须在右锚**之前**：右锚会先算出 `x`（此时用的还是测量宽度），
  // 随后再按那条 `x` 反解宽度只会得到原测量值——成为一个静默的空操作。
  //
  // ## 拉伸必须**两端都锚定**（2026-11-17 修）
  //
  // 旧判据只要求“给了 `right`/`bottom`”，于是“只给 `bottom` + 高度 auto”也会被纵向
  // 拉到父高——而那正是“贴底”的最常见写法（内容自适应的悬浮输入框、贴底状态条）。
  // 现象极隐蔽：`get` 回来的属性全对，只是控件莫名其妙铺满整块。
  // 修法与 CSS 对齐：`left+right`（或 `top+bottom`）同时给且尺寸为 auto 才拉伸；
  // 只给一侧 = 贴边 + 按内容定尺寸。
  const bool stretches_x = child_style.width == kAuto && child_style.right >= 0.0f &&
                           child_style.left >= 0.0f;
  const bool stretches_y = child_style.height == kAuto && child_style.bottom >= 0.0f &&
                           child_style.top >= 0.0f;
  if (stretches_x) {
    // 左边改用边框盒原点：左右同基准才能“归零 = 铺满”。
    x = bounds_.x + child_style.left;
    const float stretched = bounds_.right() - child_style.right - x;
    if (stretched > 0.0f) size.width = stretched;
  } else if (child_style.right >= 0.0f) {
    x = bounds_.right() - child_style.right - size.width;
  }
  if (stretches_y) {
    y = bounds_.y + child_style.top;
    const float stretched = bounds_.bottom() - child_style.bottom - y;
    if (stretched > 0.0f) size.height = stretched;
  } else if (child_style.bottom >= 0.0f) {
    y = bounds_.bottom() - child_style.bottom - size.height;
  }
  child.arrange(context, math::Rect{x, y, size.width, size.height});
}

void Element::arrange(const RenderContext& context, math::Rect rect) {
  // **自己的 `max_width`/`min_width` 也要夹住自己的矩形**。
  //
  // 与 `measure` 里夹「给子元素的可用宽」是同一件事的两端：那边算约束给子元素，
  // 这边落实到自己实际占据的矩形。只做前一半时，父级（如 `Row`，主轴无界）
  // 给多宽就摆多宽——容器自己声明了 `max_width` 也不生效（实测：气泡上限 520
  // 形同虚设），而里面的 `grow` 子项照样填满整幅。
  if (rect.width > style_.max_width) rect.width = style_.max_width;
  if (rect.width < style_.min_width) rect.width = style_.min_width;
  bounds_ = rect;
  layout_children(context, content_box());
  layout_dirty_ = false;
}

  void Element::layout_children(const RenderContext& context, math::Rect content) {
  const bool row = style_.direction == FlexDirection::Row;
  std::vector<Element*> visible;
  visible.reserve(children_.size());
  for (auto& child : children_) {
    if (!child->visible_) continue;
    // 绝对定位的子元素**不进流**：它不占位、不影向兄弟与父的尺寸。
    // 单独在函数末尾摆放（见 `place_absolute`）——两件事必须分开，
    // 否则“叠在上层的东西”会把下面的兄弟挤走（那正是没有叠放能力的旧症状）。
    if (child->style().absolute) {
      place_absolute(context, *child, content);
      continue;
    }
    visible.push_back(child.get());
  }
  if (visible.empty()) return;

  // —— 换行排布（`wrap`）——
  //
  // 实现方式：先分行（每行能装下多少），再逐行排。两趟是必要的——
  // 行高由该行**最高**的子元素决定，而"谁和谁同一行"又取决于行宽，
  // 一遍扫无法同时知道两件事（试过一遍扫，结果是与 `measure` 的估算不一致）。
  if (row && style_.wrap && content.width < kUnbounded) {
    struct Line {
      std::size_t begin{0};
      std::size_t end{0};
      float height{0.0f};
      float width{0.0f};
    };
    std::vector<Line> lines;
    for (std::size_t index = 0; index < visible.size(); ++index) {
      Element* child = visible[index];
      const auto& child_style = child->style();
      float main_extent = main_size(style_.direction, child->measured_size());
      if (child_style.width != kAuto) main_extent = child_style.width;
      const float cross_extent = cross_size(style_.direction, child->measured_size());
      if (lines.empty()) lines.push_back(Line{});
      Line& line = lines.back();
      const float needed = line.end == line.begin
                               ? main_extent
                               : line.width + style_.gap + main_extent;
      if (line.end > line.begin && needed > content.width) {
        lines.push_back(Line{.begin = index, .end = index + 1, .height = cross_extent,
                             .width = main_extent});
        continue;
      }
      line.end = index + 1;
      line.width = needed;
      line.height = std::max(line.height, cross_extent);
    }

    float cursor_y = content.y;
    for (const Line& line : lines) {
      // 本行的 `grow` / `justify` 处理（`Row` 单行与它同一套语义）。
      //
      // 为何必须在换行分支里补：这个分支在 `grow`/`justify` 那两段**之前** `return`，
      // 于是带 `wrap` 的行里 `grow` 子项拿 0 宽、`justify` 完全不生效。
      // 实测：卡片操作行为让「复制」靠右而开了 `wrap`，结果 Spacer 宽从 **306 掉到 0**，
      // 「复制」右缘从 515.6 退到 209.6（距内容右缘 306px）；把 `wrap` 关掉立刻归位。
      // 分清两个量：`wrap` 只该决定“换不换行”，不该顺带取消主轴对齐。
      float fixed_width = 0.0f;
      float grow_weight = 0.0f;
      std::size_t line_count = 0;
      for (std::size_t index = line.begin; index < line.end; ++index) {
        Element* child = visible[index];
        const auto& child_style = child->style();
        if (child_style.grow) {
          grow_weight += 1.0f;
        } else {
          fixed_width += child_style.width != kAuto
                             ? child_style.width
                             : main_size(style_.direction, child->measured_size());
        }
        ++line_count;
      }
      const float gaps = line_count > 1 ? style_.gap * static_cast<float>(line_count - 1) : 0.0f;
      const float leftover = std::max(0.0f, content.width - gaps - fixed_width);
      const float grow_unit = grow_weight > 0.0f ? leftover / grow_weight : 0.0f;
      // 没有 `grow` 子项时才由 `justify` 分配剩余空间（与单行分支同一优先级）。
      float line_offset = 0.0f;
      float extra_gap = 0.0f;
      if (grow_weight == 0.0f) {
        const float slack = std::max(0.0f, content.width - line.width);
        switch (style_.justify) {
          case Justify::Center: line_offset = slack * 0.5f; break;
          case Justify::End: line_offset = slack; break;
          case Justify::SpaceBetween:
            extra_gap = line_count > 1 ? slack / static_cast<float>(line_count - 1) : 0.0f;
            break;
          case Justify::SpaceAround:
            extra_gap = slack / static_cast<float>(line_count);
            line_offset = extra_gap * 0.5f;
            break;
          case Justify::Start: break;
        }
      }
      float cursor_x = content.x + line_offset;
      for (std::size_t index = line.begin; index < line.end; ++index) {
        Element* child = visible[index];
        const auto& child_style = child->style();
        float main_extent = main_size(style_.direction, child->measured_size());
        if (child_style.width != kAuto) main_extent = child_style.width;
        if (child_style.grow) main_extent = grow_unit;
        float cross_extent = cross_size(style_.direction, child->measured_size());
        if (child_style.height != kAuto) cross_extent = child_style.height;

        const Align align = child_style.align_self != Align::Stretch ? child_style.align_self
                                                                     : style_.align_items;
        float cross_offset = 0.0f;
        if (align == Align::Center) cross_offset = (line.height - cross_extent) * 0.5f;
        else if (align == Align::End) cross_offset = line.height - cross_extent;

        child->arrange(context, math::Rect{cursor_x, cursor_y + cross_offset, main_extent,
                                           cross_extent}
                                      .inset(child_style.margin));
        cursor_x += main_extent + style_.gap + extra_gap;
      }
      cursor_y += line.height + style_.gap;
    }
    return;
  }

  const auto count = static_cast<float>(visible.size());
  const float total_gap = style_.gap * (count - 1.0f);
  const float main_available = row ? content.width : content.height;
  const float cross_available = row ? content.height : content.width;

  float fixed_main = 0.0f;
  float grow_weight = 0.0f;
  for (const auto* child : visible) {
    const auto& child_style = child->style();
    const float size = main_size(style_.direction, child->measured_size());
    const float explicit_size = row ? child_style.width : child_style.height;
    if (child_style.grow) {
      grow_weight += 1.0f;
      continue;
    }
    fixed_main += explicit_size == kAuto ? size : explicit_size;
  }

  float leftover = main_available - total_gap - fixed_main;
  if (leftover < 0.0f) leftover = 0.0f;
  const float grow_unit = grow_weight > 0.0f ? leftover / grow_weight : 0.0f;

  // **把均分产生的整像素余数按顺序补给前几个 `grow` 子项**。
  //
  // ## 为何不能直接均分（实测代价）
  //
  // `leftover / grow_weight` 常常落在半像素上：gallery 的四张统计卡是
  // 858 可用宽 - 3×8 gap = 834，÷4 = **208.5**，于是每张卡宽 214.5、
  // 第二张卡的 x 落在 **490.5**。后果是卡片的**左右边界跨在半个像素上**，
  // 1px 描边被劈成两半（各 50% 覆盖）——观感是“左右边缘发虚”。
  //
  // 实测同一张卡的两个方向的边界剖面（暗色）：
  //   上边缘（y 为整数）  14 → **88**          一处锐利过渡
  //   右边缘（x 为 .5）   54 → **50** → 9      分散在两三个像素上
  // 这种“只在一个方向发虚”最容易被读成渲染 bug。
  //
  // ## 为何是“补给前几个”而不是四舍五入每个
  //
  // 四舍五入每个子项会让总宽不再等于可用宽（4×208.5 各自取整后可能多出 2px），
  // 表现为末尾空隙或溢出。按顺序发余数则总和不变，且偏差均摊（每个子项最多差 1px）。
  // 与 Chromium 的 `LayoutUnit` 处理同构。
  const int grow_count = static_cast<int>(grow_weight);
  const int base_extent = static_cast<int>(grow_unit);
  int grow_remainder = 0;
  if (grow_count > 0) {
    grow_remainder = static_cast<int>(std::lround(leftover)) - base_extent * grow_count;
  }
  int grow_index = 0;

  float cursor = row ? content.x : content.y;
  // **从 0 起累加**：`fixed_main` 已在上面的循环里把非 grow 子项的尺寸算过一次，
  // 这里再从它起算会把它们算两遍——`used` 于是约等于「内容宽 × 2 + gap」，
  // `justify` 的 `slack = main_available - used` 就永远少算一个内容宽。
  // 实测症状：`justify="end"` 的一个 80px 按钮停在 x=384 而不是贴右缘 544，
  // 偏差 80px **恰好等于按钮自身宽**；换成 52px 按钮时偏差也恰好变 52px。
  float used = total_gap;
  for (auto* child : visible) {
    const auto& child_style = child->style();
    float main_extent = main_size(style_.direction, child->measured_size());
    const float explicit_main = row ? child_style.width : child_style.height;
    if (explicit_main != kAuto) main_extent = explicit_main;
    if (child_style.grow) {
      // 前 `grow_remainder` 个子项各多拿 1px（余数均摊），其余崄基准值。
      main_extent = static_cast<float>(base_extent +
                                       (grow_index < grow_remainder ? 1 : 0));
      ++grow_index;
    }

    float cross_extent = cross_size(style_.direction, child->measured_size());
    const float explicit_cross = row ? child_style.height : child_style.width;
    if (explicit_cross != kAuto) cross_extent = explicit_cross;

    const Align align = child_style.align_self != Align::Stretch ? child_style.align_self
                                                                 : style_.align_items;
    float cross_offset = 0.0f;
    if (align == Align::Stretch) {
      cross_extent = cross_available;
    } else if (align == Align::Center) {
      cross_offset = (cross_available - cross_extent) * 0.5f;
    } else if (align == Align::End) {
      cross_offset = cross_available - cross_extent;
    }

    math::Rect target;
    if (row) {
      target = math::Rect{cursor, content.y + cross_offset, main_extent, cross_extent};
    } else {
      target = math::Rect{content.x + cross_offset, cursor, cross_extent, main_extent};
    }
    target = target.inset(child_style.margin);
    child->arrange(context, target);

    cursor += main_extent + style_.gap;
    used += main_extent;
  }

  // 主轴剩余空间分配（无 grow 子节点时按 justify 处理）。
  //
  // ⚠ 这里只补「偏移 + 每空隙的 extra_gap」：上面的第一遍排布已经把步长
  //（width + gap）走完了，位移段若再按 width+gap 累加，步长就被计两次
  //（实测：7×30px 图标 + gap22 步长变成 104 而不是 52，整组右偏）。
  if (grow_weight == 0.0f && style_.justify != Justify::Start) {
    const float slack = main_available - used;
    if (slack > 0.0f) {
      float offset = 0.0f;
      float extra_gap = 0.0f;
      const std::size_t gaps = visible.size() > 1 ? visible.size() - 1 : 0;
      switch (style_.justify) {
        case Justify::Center: offset = slack * 0.5f; break;
        case Justify::End: offset = slack; break;
        case Justify::SpaceBetween:
          extra_gap = gaps > 0 ? slack / static_cast<float>(gaps) : 0.0f;
          break;
        case Justify::SpaceAround:
          extra_gap = slack / count;
          offset = extra_gap * 0.5f;
          break;
        case Justify::Start: break;
      }
      std::size_t index = 0;
      for (auto* child : visible) {
        const float delta = offset + extra_gap * static_cast<float>(index);
        math::Rect moved = child->bounds();
        if (row) {
          moved.x += delta;
        } else {
          moved.y += delta;
        }
        child->arrange(context, moved);
        ++index;
      }
    }
  }
}

/// 悬浮特效的**唯一实现点**（基类绘制）：背景提亮 / 描边变色 / 上浮 / 外发光。
///
/// 为什么放在基类而不是每个组件里：悬浮反馈是**跨组件一致性**问题——
/// 按钮、列表项、表格行、标签页各写一套，观感一定会散（间距、时长、色阶都不同）。
/// 组件只需声明"要哪些效果"（`HoverEffect`），参数由主题令牌统一给。
namespace {

/// 四条边按各自权重绘制高光 / 阴影环带（`Element::paint_box` 的渲染细节）。
///
/// ## 结构
///
/// 一个环路径 `make_rounded_border_ring(box, radius, ring)`，四条边各用**矩形裁剪**
/// 从同一个环里取出来画一次。裁剪而非“每条边单独造路径”的理由：
/// 环只有 76 条边、四条边共用；且圆角处路径天然连续，不会在接缝处出现缺口。
///
/// ## 每条边的颜色与衰减
///
/// | 权重 | 颜色 | 纵向衰减 |
/// |---|---|---|
/// | `> 0` | `top_highlight`（通常白） | 上下边：向卡内淡出；左右边：向两端淡出 |
/// | `< 0` | 黑 | 同上，alpha 按 `|权重| × 45%` |
///
/// **为什么暗边必须是黑**：半透明白叠在灰底上永远是“变亮”（实测侧边 +21/+42），
/// 无论 alpha 多低。“阴影”的语义是比周围暗，只能靠暗色叠加。这条只能量像素看出来。
///
/// **为什么左右边要纵向淡出**：左右边的两端正好落在圆角上，而圆角同时被上下边
/// 覆盖。若左右边满强度顶到角上，会在四个角形成“角比上下边还亮/还暗”的硬块；
/// 淡出到 0 让圆角的中段由上下边接管，交界连续。
/// 把 `HighlightEdges` 枚举展开成四条边的权重（`top, bottom, left, right`）。
///
/// 枚举是**公开接口**（`Style::highlight_edges`、`BoxProps::highlight_edges`
/// 直接写它），所以绘制层必须能把它展开成四个权重。
///
/// 与 `stylesheet.cpp` 的 `apply_edges_preset` **同一套取值**：那边是写进
/// `Style` 的时机，这边是“只设了枚举、没设四字段”时的回退——两处口径必须一致，
/// 否则同一个枚举名在两条路径下画出来不一样。
[[nodiscard]] auto edges_preset_weights(HighlightEdges edges)
    -> std::tuple<float, float, float, float> {
  switch (edges) {
    case HighlightEdges::Top:
      return {1.0f, 0.0f, 0.0f, 0.0f};
    case HighlightEdges::TopBottom:
      return {1.0f, 0.55f, 0.0f, 0.0f};    // 侧边完全无光 → 读作“薄片”
    case HighlightEdges::TopBottomShaded:
      return {1.0f, 0.55f, -1.0f, -1.0f};  // 侧边压暗：亮暗互为对照，体积感
    case HighlightEdges::All:
    default:
      return {1.0f, 1.0f, 1.0f, 1.0f};
  }
}

void paint_highlight_edges(const Style& style, raster::Surface& canvas, const math::Rect& box,
                           float radius, const std::array<float, 4>& weights) {
  const math::Color bright = style.top_highlight;
  const float ring = style.highlight_width;
  const math::Path light_ring = math::make_rounded_border_ring(box, radius, ring);

  /// 亮边的 alpha：权重 1.0 → 原 alpha。
  const auto bright_alpha = [&](float weight) {
    const float a = std::clamp(std::abs(weight), 0.0f, 1.0f);
    return bright.with_alpha(static_cast<std::uint8_t>(
        std::lround(static_cast<float>(bright.a) * a)));
  };
  /// 暗边的 alpha：权重 1.0 → 原 alpha 的 45%（叠在亮带之上同样可见）。
  const auto dark_alpha = [&](float weight) {
    const float a = std::clamp(std::abs(weight), 0.0f, 1.0f);
    return math::Color{0, 0, 0,
        static_cast<std::uint8_t>(std::lround(static_cast<float>(bright.a) * 0.45f * a))};
  };
  const auto edge_color = [&](float weight) {
    return weight > 0.0f ? bright_alpha(weight) : dark_alpha(weight);
  };

  const math::Color top_c = edge_color(weights[0]);
  const math::Color bottom_c = edge_color(weights[1]);
  const math::Color left_c = edge_color(weights[2]);
  const math::Color right_c = edge_color(weights[3]);

  const raster::DrawOptions opts{.opacity = style.opacity};

  // —— 上下两条边 ——
  //
  // 画法：整个环铺一次**纵向渐变**，再用矩形裁剪只留上（下）那一条。
  //
  // 渐变必须用**同一个定义**给上下两带（各建一次），否则会出现“下带比上带亮”
  // ——实测下带误用满亮实心色时，底部 126 vs 顶部 72，光照方向整个反掉。
  //
  // 上下带的渐变在 `cap_h` 处淡出到 0：那是圆角开始转向侧边的位置，
  // 过了它就交给左右边接管，两者交接才连续。
  const float cap_h = std::min(box.height * 0.5f, radius + ring);
  // 上下两带**横向只让出一个亚像素级的量**（不是让出半径）。
  //
  // 实测教训：曾让出 `radius`（想“圆角以外不属于这条边”），结果**整个圆角被切掉**——
  // 亮带从圆角外侧才开始，两端悬空在弧的对侧，读作“卡上方浮着一条白线”。
  // 剖面证据：y=60 时 x=67 仍是背景色 21，到 x=72 突然跳到 98。
  //
  // 圆角**本来就应该**受光（上边转向侧边的过渡就在那里），所以只让出
  // 半像素避开边界重复取样即可。
  constexpr float kSideGuard = 0.5f;
  const float side_inset = std::min(kSideGuard, box.width * 0.25f);
  const bool want_top = top_c.a != 0U;
  const bool want_bottom = bottom_c.a != 0U;
  if (want_top) {
    // 渐变只用 **2 个色标**（满亮 → 透明）。
    //
    // 为何不是 3 个（旧写法 `满亮@0, 满亮@0.45, 透明@1`）：环带就是渐变的画布，
    // 窄环上三个色标挤在一两个物理像素内，`@0.45` 那个平台会把过渡吃掉，
    // 实测剖面退化成 `125 → 105 → 44`（跳崖）。两个色标的线性过渡在任何宽度下都成立，
    // 这才让 `ring` 可以向下调到 1.2 左右。
    const raster::Gradient g = raster::Gradient::linear(
        math::Point{box.x, box.y}, math::Point{box.x, box.y + std::max(cap_h, 1.0f)},
        std::vector<raster::GradientStop>{raster::GradientStop{0.0f, top_c},
                                          raster::GradientStop{1.0f, top_c.with_alpha(0)}});
    const float inset = side_inset;
    canvas.push_clip_rect(
        math::Rect{box.x + inset, box.y, std::max(0.0f, box.width - inset * 2.0f),
                   std::max(cap_h, ring * 1.5f)});
    canvas.fill_path(light_ring, raster::Paint::with_gradient(g), opts);
    canvas.pop_clip();
  }
  if (want_bottom) {
    const float band_h = std::max(cap_h, 1.0f);
    const raster::Gradient g = raster::Gradient::linear(
        math::Point{box.x, box.y + box.height - band_h},
        math::Point{box.x, box.y + box.height},
        std::vector<raster::GradientStop>{raster::GradientStop{0.0f, bottom_c.with_alpha(0)},
                                          raster::GradientStop{0.55f, bottom_c},
                                          raster::GradientStop{1.0f, bottom_c}});
    const float inset = side_inset;
    canvas.push_clip_rect(
        math::Rect{box.x + inset, box.y + box.height - std::max(cap_h, ring * 1.5f),
                   std::max(0.0f, box.width - inset * 2.0f), std::max(cap_h, ring * 1.5f)});
    canvas.fill_path(light_ring, raster::Paint::with_gradient(g), opts);
    canvas.pop_clip();
  }

  // —— 左右两条边 ——
  //
  // 纵向渐变：两端（圆角处）淡出到 0，中段满强度。这样圆角中段由上下边接管，
  // 两者交界连续——而不是在圆角上出现“亮→暗”的硬切。
  //
  // **在上下边之后画**（两条理由，取决于侧边是暗还是亮）：
  // · 侧边压暗（`< 0`）时：暗线必须叠在亮带之上才看得见；反过来画会被亮带盖掉。
  // · 侧边亮起（`> 0`）时：两端淡出到 0，所以不会在圆角处与上下边叠加成一块更亮的光斑。
  const auto side_gradient = [&](const math::Color& c) {
    const float t = box.height > 0.0f
                        ? std::clamp(cap_h / box.height, 0.02f, 0.45f)
                        : 0.1f;
    return raster::Gradient::linear(
        math::Point{box.x, box.y}, math::Point{box.x, box.y + box.height},
        std::vector<raster::GradientStop>{raster::GradientStop{0.0f, c.with_alpha(0)},
                                          raster::GradientStop{t, c},
                                          raster::GradientStop{1.0f - t, c},
                                          raster::GradientStop{1.0f, c.with_alpha(0)}});
  };
  const float side_w = std::max(ring * 2.0f, 1.0f);
  if (left_c.a != 0U) {
    canvas.push_clip_rect(math::Rect{box.x, box.y, side_w, box.height});
    canvas.fill_path(light_ring, raster::Paint::with_gradient(side_gradient(left_c)), opts);
    canvas.pop_clip();
  }
  if (right_c.a != 0U) {
    canvas.push_clip_rect(
        math::Rect{box.x + box.width - side_w, box.y, side_w, box.height});
    canvas.fill_path(light_ring, raster::Paint::with_gradient(side_gradient(right_c)), opts);
    canvas.pop_clip();
  }
}

}  // namespace

void Element::paint_box(const RenderContext& context, raster::Surface& canvas) const {
  if (bounds_.is_empty()) return;
  // 动画值在这里生效：`paint_style()` 无动画时就是 `style_` 本身（零开销），
  // 有动画时是「样式 + 动画覆盖」的快照。**不能把动画值写回 `style_`**——那是
  // 真实样式，主题切换/控制通道读回会看到被污染的假值（详见 `paint_style` 的说明）。
  const Style& style = paint_style();
  const auto& colors = context.theme.colors();
  const Metrics& metrics = context.theme.metrics();
  // **本帧生效圆角**：`radius_max` 上限（若设）之后再交给绘制层——
  // 绘制层还有一步“夹到短边一半”（CSS 语义），两步合起来就是：
  // `min(radius, radius_max>0 ? radius_max : ∞)` 再夹到半边长。
  // 为何要 `radius_max`：胶囊随高度自适应时，单靠“夹到半高”会让多行的胶囊
  // 两端变成半径 = 半个高度的大半圆（看着像椭圆）；加上上限才能“矮时胶囊、
  // 长高后圆角矩形”。
  const float radius = style.radius_max > 0.0f ? std::min(style.radius, style.radius_max)
                                                : style.radius;
  // 悬浮进度（0..1）：未开特效的组件恒为 0，走的是原有路径，零额外开销
  const float hover_t = hover_effect_.enabled ? advance_hover(context) : 0.0f;
  const bool hovering = hover_t > 0.001f;
  // 上浮：把整块框体（背景/描边/阴影）上移，配合阴影形成"抬起"感。
  // 只移框体、不移内容？——不移内容会显得文字"陷"在框里。
  // 因此这里把绘制用的框体整体上移，内容由组件自己的 `paint_content` 决定
  // （组件若要用上浮，从 `hover_lift_offset()` 取同一个位移）。
  const math::Rect box = hovering && hover_effect_.lift
                             ? bounds_.offset(0.0f, -metrics.hover_lift * hover_t)
                             : bounds_;
  math::Color background = style.background;
  math::Color border = style.border_color;
  if (hovering && hover_effect_.background) {
    // **不透明底要"同向提亮/压暗"，不能换成中性灰**。
    //
    // 旧实现是 `background.mix(surface_hover, hover_t)`，而 `hover_t` 会收敛到 1——
    // 于是 hover 稳定后它是一个**完全替换**：实测暗色下主按钮 `#8b9aff`
    // 悬停后变成 `#2b2b30` 中性灰，按钮看起来像"被禁用"。
    //
    // 幅度取 `surface_hover` 相对 `surface` 的**实际明度偏移**（两个都是实色：
    // 亚克力调色板里它们已经不透明了），命中 `surface` 时正好等于主题定的悬浮档。
    // ⚠ 不要用 `surface_hover.a / 255` 当幅度：那是 alpha（现在恒为 1），
    // 会得到 0.45 的荒谬幅度（实测把 `#15151a` 直接抬到 `#7e7e81`）。
    const float up = static_cast<float>(colors.surface_hover.r) -
                     static_cast<float>(colors.surface.r);
    const float down = static_cast<float>(colors.surface.r) -
                       static_cast<float>(colors.surface_pressed.r);
    if (background.a == 0U) {
      // 无底（Ghost）平铺一层半透明中性色：它的"语气"本就不在底色上。
      //
      // ⚠ 这里**不能用 `surface_hover`**：Ghost 按钮的宿主底色通常就是
      // `surface_alt`（活动栏/标题栏/标签栏），而 `surface_hover` 与它几乎同色——
      // 实测暗色下 hover 后底色仅从 `(42,46,69)` 变 `(52,56,78)`（Δ≈10/255，
      // 约 4%），用户直接读成“没反应”（反馈：菜单栏/活动栏悬浮响应又慢又不好）。
      //
      // 改用**白/黑半透光**：在任意底色上都能拉开亮度，强度与 `border` 同一口径
      // （`theme.hpp` 亚克力口径：描边用半透光而不是合成实色，才能在四种底色上强度一致）。
      // 暗色提亮、亮色压暗——跟随 `surface_hover` 相对 `surface` 的方向，
      // 不是写死“提亮”（亮色主题里提亮会直接消失）。
      const bool host_is_dark = colors.surface_alt.r < 128U;
      const float strength = 0.10f * hover_t;   // 稳定后 10% 白/黑光
      const std::uint8_t channel = host_is_dark ? 255U : 0U;
      background = math::Color{channel, channel, channel,
                               static_cast<std::uint8_t>(strength * 255.0f)};
    } else {
      const bool dark_base = static_cast<float>(background.r) < 128.0f;
      const float delta = dark_base ? up : -down;
      // **按下比悬停再深一档**：否则两者像素完全相同，用户看不到"按下去了"
      // （实测：`pressed_` 在旧实现里算出的色因为 `apply_theme` 不重跑而永远不生效，
      // 于是按下与悬停一模一样）。系数 1.6 取自 `surface_pressed` 相对 `surface_hover`
      // 的额外偏移量级（暗色 36 vs 23、亮色 23 vs 13）。
      const float pressed_boost = pressed_ ? 1.6f : 1.0f;
      const float amount = delta / 255.0f * hover_t * pressed_boost;
      background = amount >= 0.0f ? background.lighten(amount) : background.darken(-amount);
      // 按下时把透明度抬满：`Soft` 这类带 alpha 的底在叠加后仍要看得出变化。
      if (pressed_ && background.a != 0U) background.a = 255U;
    }
  } else if (pressed_ && hover_effect_.enabled && hover_effect_.background &&
             style.background.a != 0U) {
    // 极窄的一条缝：按下了但 hover_t 尚未起来（如程序化 `set_pressed`）。
    // 给一个固定压暗，保证"按下"本身在任何情况下都可见。
    //
    // ⚠ 这一支**必须一并看 `enabled`**：它不经过 `hover_t`（`advance_hover` 只在
    // `enabled` 时才被调用），所以只查 `background` 就会在关掉特效的组件上
    // 仍然压暗——实测：标题栏显式 `set_hover_effect({.enabled=false})` 后，
    // 按住标题栏拖动时整条栏依旧从 #EDEDF2 变 #DADADF。
    background = background.darken(0.08f);
  }
  if (hovering && hover_effect_.border && colors.border_hover.a != 0U) {
    border = border.mix(colors.border_hover, hover_t);
  }
  // **元素级背板毛玻璃**：在本元素任何自绘内容（辉光/阴影/底色）之前执行。
  //
  // 顺序是硬约束（`paint_raised_surface` 同一条教训）：`blur_region` 模糊的是
  // “这一步之前已画在画布上的像素”，画在阴影/辉光之后就会把它们也模糊进去；
  // 画在底色之后则只能模糊到自己的底，白做。
  //
  // 圆角裁剪同弹层：`blur_region` 只认矩形，不裁会把模糊溢到圆角外成“毛边”。
  // 后端不支持时静默跳过（退实色底）；`tint` 只有在模糊真的发生时才生效，
  // 否则保持 1 ——降级路径的观感与“从未开过玻璃”完全一致。
  float backdrop_tint = 1.0f;
  if (style.backdrop_blur > 0.0f && canvas.supports_blur()) {
    // **液态玻璃优先**：折射强度 > 0 且后端支持时走 `refract_region`
    //（透镜畸变 + 色散，自带模糊）；失败或不受支持再退回普通 `blur_region`。
    // 两条部都失败才算“毛玻璃未发生”，tint 回到 1（实色底）。
    bool glass_done = false;
    if (style.backdrop_refraction > 0.0f && canvas.supports_refraction()) {
      glass_done = canvas.refract_region(box, style.backdrop_blur, style.backdrop_refraction,
                                         style.backdrop_dispersion, radius);
    }
    if (!glass_done) {
      if (radius > 0.0f) canvas.push_clip_rounded_rect(box, radius);
      glass_done = canvas.blur_region(box, style.backdrop_blur);
      if (radius > 0.0f) canvas.pop_clip();
    }
    if (glass_done) backdrop_tint = style.backdrop_tint;
  }
  // 外发光：把强调色以低不透明度铺一层**放大**的圆角矩形（v0.2 的阴影/模糊机制复用）
  if (hovering && hover_effect_.glow && colors.glow.a != 0U) {
    const float spread = metrics.hover_glow_width * hover_t;
    const math::Color glow{colors.glow.r, colors.glow.g, colors.glow.b,
                           static_cast<std::uint8_t>(colors.glow.a * hover_t)};
    canvas.fill_rect(box.inflate(spread), raster::Paint::solid(glow),
                     radius + spread, raster::DrawOptions{.opacity = style.opacity});
  }
  if (style.shadow.visible() && !style.shadow.inset) {
    // 上浮时阴影跟着走（否则“抬起”会被阴影钉在原地，看着像两层错位）
    const math::Rect shadow_box = box.inset(style.margin);
    // **告诉后端“哪块随后会被不透明底盖掉”**（`covered_region`）。
    //
    // 语义：下文（第 820 行附近）会用 `background` 以同半径铺满 `box`。若它
    // **不透明**（`a == 255`）、`opacity >= 0.999` 且 `SrcOver`，则阴影落在
    // `box` 内的部分**必然被完全覆盖**——那部分先画一遍是纯浪费。
    //
    // 正确性是硬保证而非近似（`src-over` 结合律）：设贴图贡献 U、底色 B 不透明，
    // 则 `over(B, over(D, U)) == B` 对任意 D、U 成立（不透明源的 `over` 就是替换）。
    // 后端据此按行解析出精确跨度跳过（圆角处不能整矩形跳，否则四角丢阴影）。
    //
    // 为何要显式判 `opacity >= 0.999`：半透明合成后底色仍半透明，不能跳
    //（契约第 1 条要求“完全覆盖”，而 `opacity < 1` 的底不满足）。
    const bool can_skip_covered =
        background.a == 255U && style.opacity >= 0.999f && backdrop_tint >= 0.999f;
    const auto options = raster::DrawOptions{
        .opacity = style.opacity,
        .covered_region = can_skip_covered ? box : math::Rect{},
        .covered_radius = can_skip_covered ? radius : 0.0f,
    };
    // **走 `draw_shadow_layered`，不是调两次 `draw_shadow`**：
    // 两层的遮罩都只取决于几何，后端可以把它们预合成成**一张**缓存贴图、只做一次
    // 逐像素合成（软件光栅器就是这样做的）。实测 96 张卡片：14.0 ms/帧 → 6.9 ms/帧
    // （`docs/PAINT_DIAGNOSIS.md` §3.1）。语义（先环境层、后关键层）写进了接口，
    // 因此换后端不会改变观感。
    //
    // 单层阴影（`second_visible()` 为假）时 `ambient_blur` 传 0——后端据此退回
    // 单层路径，行为与以前逐像素相同。
    const bool has_ambient = style.shadow.second_visible();
    canvas.draw_shadow_layered(
        shadow_box, radius, style.shadow.color, style.shadow.blur,
        math::Point{style.shadow.offset_x, style.shadow.offset_y},
        has_ambient ? style.shadow.color2 : math::Color{0, 0, 0, 0},
        has_ambient ? style.shadow.blur2 : 0.0f,
        math::Point{style.shadow.offset2_x, style.shadow.offset2_y}, options);
  }
  // **渐变底优先**：设了 `background_gradient` 就用它（`background` 退为回退色）。
  //
  // `Style` 里存的是 **0~1 归一化**几何（`apply_theme` 跑在布局之前，拿不到尺寸），
  // 而光栅器要的是**绝对逻辑坐标**（`canvas.cpp` 按 `(p - from) / (to - from)` 算 t）。
  // 这里做一次映射：
  //
  //   `from_box = box.xy + from_norm * box.wh`
  //   `to_box   = box.xy + to_norm   * box.wh`
  //
  // 对圆形/径向渐变同理（圆心与半径一起缩放）。非线性的径向/扫掠这里**不处理**：
  // 目前只有线性渐变在用（主按钮的双色），非线性的语义需要“非等比缩放”决策，
  // 与其拍一个再重做，不如等真有需求时按那时候的场景定。
  bool painted_gradient = false;
  if (style.background_gradient != nullptr &&
      !style.background_gradient->stops().empty() && style.gradient_opacity > 0.0f) {
    const raster::Gradient& source = *style.background_gradient;

    // ① 色标：悬停/按下的明度偏移必须也作用到渐变，否则主按钮悬浮时“没反应”——
    //    渐变分支不看 `background`，而上面那整段提亮/压暗改的正是 `background`。
    //    用与纯色路径**同一个量**，只是把它应用到每个色标上，而不是重算一套。
    std::vector<raster::GradientStop> stops;
    stops.reserve(source.stops().size());
    const float grad_up =
        static_cast<float>(colors.surface_hover.r) - static_cast<float>(colors.surface.r);
    const float grad_down =
        static_cast<float>(colors.surface.r) - static_cast<float>(colors.surface_pressed.r);
    const bool dark_base = colors.surface.r < 128U;
    const float delta = dark_base ? grad_up : -grad_down;
    const float pressed_boost = pressed_ ? 1.6f : 1.0f;
    const float amount = delta / 255.0f * hover_t * pressed_boost;
    for (const auto& stop : source.stops()) {
      math::Color color = stop.color;
      if (hovering && hover_effect_.background && amount != 0.0f) {
        color = amount >= 0.0f ? color.lighten(amount) : color.darken(-amount);
      }
      stops.push_back(raster::GradientStop{stop.offset, color});
    }

    // ② 几何：`Style` 存的是 **0~1 归一化**，光栅器要**绝对坐标**，
    //    所以三种渐变都要映射（不只线性）。
    //
    //    ⚠ 只映射线性时，径向/扫掠的圆心会停在画布原点附近而半径按 0~1 算，
    //    于是整个元素被推出渐变范围、clamp 到**端点色**——实测整块纯色（中心与
    //    角落同色 `(0,0,255)`），看上去像“没画渐变”。
    const auto map_point = [&](math::Point p) {
      return math::Point{box.x + p.x * box.width, box.y + p.y * box.height};
    };
    // 半径按**较短边**缩放：0~1 的半径语义是“相对元素尺寸”，
    // 用较长边会让圆形渐变在宽元素上被拉成椭圆（CSS 的 `farthest-side` 同口径）。
    const float radius_scale = std::min(box.width, box.height);
    // ⚠ `Gradient` 的构造函数是私有的（只能经 static 工厂创建），所以不能用
    // “先默认构造再 switch 赋值”；这里用 `std::optional` 承接，每个分支各造一份。
    std::optional<raster::Gradient> mapped;
    switch (source.kind()) {
      case raster::Gradient::Kind::Linear:
        mapped = raster::Gradient::linear(map_point(source.start()), map_point(source.end()),
                                          std::move(stops));
        break;
      case raster::Gradient::Kind::Radial:
        mapped = raster::Gradient::radial(map_point(source.start()),
                                          source.radius() * radius_scale, std::move(stops));
        break;
      case raster::Gradient::Kind::Sweep:
        // 扫掠是纯角度量，圆心要映射，半径与角度无关联（无需缩放）。
        mapped = raster::Gradient::sweep(map_point(source.start()), std::move(stops));
        break;
    }
    canvas.fill_rect(box, raster::Paint::with_gradient(std::move(*mapped)), radius,
                     raster::DrawOptions{.opacity = style.opacity * style.gradient_opacity *
                                                     backdrop_tint});
    painted_gradient = true;
  }
  // ── 「整块行」视觉（`RowVisual`）──
  //
  // 画在底色**之前**：它是“行底”（选中/悬浮），而行自己的 `background` 若也设了
  // 应当盖住它（与 CSS 里 `div` 的背景、内部元素的背景同一层次关系）。
  //
  // 画的对象是 `box`（= 本帧生效的整个元素矩形，含 hover 上浮偏移），
  // 所以"整行"天然成立——这就是要的“HTML div 效果”：
  // 不需要嵌套、不依赖 `variant`、鼠标落在哪个子元素上都算本行。
  //
  // 优先级：选中 > 悬浮（与 `ListItem` 同口径）。
  if (row_visual().enabled) {
    const RowVisual& rv = row_visual();
    // 主题默认色（声明方没显式给时）。与 `ListItem` 取同一对 token，
    // 这样同一个列表里“用 ListItem 的行”与“自定义 RowVisual 的行”色调一致。
    const math::Color sel_fill = rv.selected_fill.a != 0U
                                     ? rv.selected_fill
                                     : colors.primary_soft;
    const math::Color hov_fill = rv.hover_fill.a != 0U ? rv.hover_fill : colors.surface_alt;
    if (row_selected()) {
      canvas.fill_rect(box, raster::Paint::solid(sel_fill), radius,
                       raster::DrawOptions{.opacity = style.opacity});
      // 左侧强调竖条（`ListItem` 的 `kIndicatorWidth` 同形态）。
      if (rv.indicator_width > 0.0f) {
        const float bar_height = std::max(0.0f, box.height - metrics.space_lg);
        const math::Rect bar{box.x + 1.0f, box.y + (box.height - bar_height) * 0.5f,
                             rv.indicator_width, bar_height};
        canvas.fill_rect(bar, raster::Paint::solid(colors.primary), rv.indicator_width * 0.5f,
                         raster::DrawOptions{.opacity = style.opacity});
      }
    } else if (hovering) {
      // 悬浮：用 `hover_t` 做淡入，与其它悬浮反馈的节奏一致（不瞬间闪）。
      math::Color fill = hov_fill;
      fill.a = static_cast<std::uint8_t>(static_cast<float>(hov_fill.a) * hover_t);
      canvas.fill_rect(box, raster::Paint::solid(fill), radius,
                       raster::DrawOptions{.opacity = style.opacity});
    }
  }
  if (!painted_gradient && background.a != 0U) {
    canvas.fill_rect(box, raster::Paint::solid(background), radius,
                     raster::DrawOptions{.opacity = style.opacity * backdrop_tint});
  }
  // **内阴影（`inset`）在底色之后画**——它要压在底色之上才看得见。
  //
  // ## 为何不用 `draw_shadow`（实测踩到，两轮才想清楚）
  //
  // 最初想“内阴影 = 外投影的偏移取反 + 裁剪到框内”，以为能直接复用。
  // 但 `draw_shadow` 的遮罩语义是「**矩形内满强度、矩形外只有 blur 宽度的衰减带**」
  // （见 `tools/draw_shadow_profile_probe.cpp` 的实测剖面：矩形内 3.1 恒定、
  // 边缘 4~6px 内降到 0）。于是把矩形放到框内 → 整块都吃满阴影，
  // 变成了“换了个更深的底色”而不是“边缘压暗”。把矩形外扩也不行：
  // 衰减带只有 blur 宽，而框宽几百像素，中心永远落在矩形内。
  //
  // ## 正确的形状：四条渐变带（与 CSS `inset box-shadow` 同构）
  //
  // 每条带从**框边**的 `shadow.color` 渐变到**框内 `spread` 处**的透明；
  // 四条叠在一起就是“四周内缘压暗”。用圆角裁剪把四角收齐。
  // 偏移（`offset_x/offset_y`）通过**偏置四条带的过渡长度**表达方向：
  // 偏移为正的那一侧带更窄（光从那侧来），负的那侧更宽。
  if (style.shadow.visible() && style.shadow.inset) {
    const float spread = std::max(style.shadow.blur * 2.0f, 2.0f);
    const math::Color edge = style.shadow.color;
    const math::Color clear = edge.with_alpha(0);
    // 偏移归一化到 [-1, 1]，用来把两侧过渡长度调成不对称。
    const float ox = std::clamp(style.shadow.offset_x / spread, -1.0f, 1.0f);
    const float oy = std::clamp(style.shadow.offset_y / spread, -1.0f, 1.0f);
    // 偏移为正 ⇒ 该侧变窄（受光），为负 ⇒ 变宽（背光）。
    const float top_len = spread * (1.0f - oy * 0.5f);
    const float bottom_len = spread * (1.0f + oy * 0.5f);
    const float left_len = spread * (1.0f - ox * 0.5f);
    const float right_len = spread * (1.0f + ox * 0.5f);

    canvas.push_clip_rounded_rect(box, radius);
    const auto band = [&](math::Point from, math::Point to, math::Rect rect) {
      if (rect.width <= 0.0f || rect.height <= 0.0f) return;
      canvas.fill_rect(
          rect,
          raster::Paint::with_gradient(raster::Gradient::linear(
              from, to,
              std::vector<raster::GradientStop>{raster::GradientStop{0.0f, edge},
                                                raster::GradientStop{1.0f, clear}})),
          0.0f, raster::DrawOptions{.opacity = style.opacity});
    };
    const float ix = box.x + std::min(style.margin.left, 0.0f);
    const float iy = box.y + std::min(style.margin.top, 0.0f);
    const float iw = box.width;
    const float ih = box.height;
    // 上带：从顶边往下渐变
    band(math::Point{ix, iy}, math::Point{ix, iy + top_len},
         math::Rect{ix, iy, iw, top_len});
    // 下带：从底边往上渐变
    band(math::Point{ix, iy + ih}, math::Point{ix, iy + ih - bottom_len},
         math::Rect{ix, iy + ih - bottom_len, iw, bottom_len});
    // 左带
    band(math::Point{ix, iy}, math::Point{ix + left_len, iy},
         math::Rect{ix, iy, left_len, ih});
    // 右带
    band(math::Point{ix + iw, iy}, math::Point{ix + iw - right_len, iy},
         math::Rect{ix + iw - right_len, iy, right_len, ih});
    canvas.pop_clip();
  }
  // 顶部内高光（亚克力的“玻璃边缘”）：最后画，压在描边之上。
  //
  // 为什么不是一条实线：等宽实线在两端会被读成“多了一道边框”，
  // 而玻璃边缘的受光是中间强、向两侧衰减的。渐变两端 alpha 归零，于是自然消失在
  // 圆角处（不需要额外裁剪，也不会在圆角处露出直角）。
  //
  // **2026-10-27 改为径向（左上受光）**：横向单条在宽卡片上会被读成“贴了一条亮胶带”——
  // 因为真实的受光不在“顶边中点”，而在**光源方向**（约定左上）。
  // 改成以左上角为圆心的径向后，亮度沿对角线向向衰减，与 `Shadow` 的“光从上来”
  // （内阴影压在上内缘）方向一致——两者方向一致才像一个物体，否则会自相矛盾。
  // **边缘高光**：颜色与亮度随主题（`glass_highlight` / `glass_highlight_strength`）。
  //
  // ## 为何不再硬编码纯白（实测 2026-11-19，用户：“高光亮度和颜色要随主题背景”）
  //
  // 高光在 `glass` 字符串里被写死为 `255,255,255`。三个主题下的实测后果：
  // · 亮色：卡底已接近 255，纯白只能提 5~12 个阶（勉强可见）；
  // · 暗色：白得发假——暗底上应该是一道**弱冷光**，不是 1px 白线；
  // · 彩底（cny/qinhan 的暗红/棕调）：完全不搭。
  //
  // 现在颜色与强度都由主题给（`Metrics::glass_highlight*`），而**调用方仍可覆盖**：
  // `glass="…,highlight_color:#RRGGBB"` 优先——那才是“这块玻璃就要这个光”。
  //
  // ## 四形态（厚度 × 哪些边）
  //
  // · `Top`：只在顶边一条——早期实现，用户标图说“这个上边框是怎么回事”；
  // · `All`：沿一整圈环带，四边都受光；
  // · `TopBottom`：只上下两条——侧边无光时读作“薄片”；
  // · `TopBottomShaded`：上下两道亮带 + 左右两道暗线——**当下取值**，
  //   亮与暗互为对照，“卡是有厚度的一块”才立得起来。
  //
  // 共同实现：用 `make_rounded_border_ring` 构环路径（不用 `stroke_path`——
  // 它把圆角矩形展开成 ~152 条边，而环形只有 76 条；本函数每张卡片每帧都走）。
  // 选边靠**矩形裁剪**：把整圈环填一次，再裁掉不要的边——比“每条边单独造路径”
  // 少一半路径数据，且圆角处天然连续。
  // ## 四条边各自一个权重（厚度 × 每条边多亮/多暗）
  //
  // `Style::highlight_top/bottom/left/right` 各是一个**带符号的强度**：
  // `> 0` 亮边（取 `top_highlight` 色相）、`< 0` 暗边（黑色）、`0` 不画。
  //
  // 为什么不再用 `HighlightEdges` 枚举做唯一入口：枚举只有 4 种固定组合
  // （整圈 / 只上下 / 只顶 / 上亮下暗），表达不了“上强下弱、左右微弱”这类
  // 真实光照——而那才是玻璃卡片最常见的样子。枚举现在只是**预设别名**
  // （`edges tbs` 等仍可用，由 `apply_glass_shorthand` 展开成四个值）。
  //
  // 共同实现：用 `make_rounded_border_ring` 构环路径（不用 `stroke_path`——
  // 它把圆角矩形展开成 ~152 条边，而环形只有 76 条；本函数每张卡片每帧都走）。
  // 每条边用**矩形裁剪**从同一个环里取出来，圆角处天然连续。
  if (style.top_highlight.a != 0U && style.highlight_width > 0.0f && box.width > 0.0f &&
      box.height > 0.0f) {
    // 四条边权重优先；四个都是 0（未声明）时回退到 `highlight_edges` 枚举。
    //
    // 为何必须保留这个回退：枚举是**公开接口**——`style.highlight_edges = X`
    // 直接写、`BoxProps::highlight_edges` 不走 `apply_edges_preset`、以及旧代码
    // 都依赖它。只读四个字段会让那些写法**静默失效**（实测：四条
    // `highlight_topbottom_*` 用例全红，侧边本该无光却画上了边）。
    //
    // 两个入口共用同一份展开规则（`edges_preset_weights`），避免两处漂移。
    float top_w = style.highlight_top;
    float bottom_w = style.highlight_bottom;
    float left_w = style.highlight_left;
    float right_w = style.highlight_right;
    if (top_w == 0.0f && bottom_w == 0.0f && left_w == 0.0f && right_w == 0.0f) {
      std::tie(top_w, bottom_w, left_w, right_w) = edges_preset_weights(style.highlight_edges);
    }
    if (top_w != 0.0f || bottom_w != 0.0f || left_w != 0.0f || right_w != 0.0f) {
      paint_highlight_edges(style, canvas, box, radius,
                            std::array<float, 4>{top_w, bottom_w, left_w, right_w});
    }
  }
  if (style.border_width > 0.0f && border.a != 0U) {
    // **环形填充**而不是描边：卡片边框是界面里出现次数最多的描边，而 `stroke_path`
    // 把圆角矩形展开成 ~152 条边（每段一个四边形 + 顶点补圆），环形只有 76 条边。
    // 实测 96 张卡片：6.9 ms/帧 → 3.9 ms/帧（`docs/PAINT_DIAGNOSIS.md` §2.2）。
    //
    // **矩形先对齐到整像素再画边**：环形填充是**向内**的，所以只要外缘落在整像素上，
    // 1px 的边就恰好盖满一整行（列）像素——这是边框锐利的充分条件。
    // 不齐时外缘被抗锯齿摊在两行上、各约 50%，看上去就是"边缘发虚"：
    // 实测小数坐标的卡片 `y=143.727` 上缘是 `#131317`+`#2a2f2f` 两行各半，
    // 而整像素的 `y=244` 是一行满值 `#313136`。
    //
    // 只对齐**边框这一道**（不对齐背景/阴影/文本）：它们的观感取决于面积与
    // 连续位置，硬吸到格上会让卡片高度跳变、圆角起阶梯（弧线无法同时对齐两边）。
    const math::Rect snapped{
        std::round(box.x), std::round(box.y),
        std::max(0.0f, std::round(box.right()) - std::round(box.x)),
        std::max(0.0f, std::round(box.bottom()) - std::round(box.y))};
    canvas.fill_path(
        math::make_rounded_border_ring(snapped, radius, style.border_width),
        raster::Paint::solid(border),
        raster::DrawOptions{.opacity = style.opacity});
  }
}

auto Element::paint_text(const RenderContext& context, raster::Surface& canvas, std::string_view text,
                         math::Rect box) const -> void {
  if (text.empty()) return;
  // 字号/字色/对齐都取**本帧生效样式**（动画可以动 `font-size` 与 `color`）。
  const Style& style = paint_style();
  const TextPort& port = text_port_or_null(context);
  const float size = style.font_size;
  const std::string clipped = port.ellipsize(text, size, box.width);
  if (clipped.empty()) return;
  const float width = port.measure_width(clipped, size);
  float x = box.x;
  if (style.text_align == TextAlign::Center) {
    x = box.x + (box.width - width) * 0.5f;
  } else if (style.text_align == TextAlign::End) {
    x = box.right() - width;
  }
  // **按墨迹区居中**（全仓统一口径，见 `st::ui::centered_line_top`）。
  //
  // 行高含字体预留的头尾空间（实测 DejaVu Sans `hhea.ascender = 0.928em`，
  // 而大写字母墨迹只有 `0.729em`），按行盒居中会把文字**推下约 2.5px**。
  // `centered_line_top` 在端口报不出墨迹时自动退回行盒居中。
  const float y = centered_line_top(port, clipped, size, box.y, box.height);
  // **字重落像素**：框架没有独立字重的字体面，非 Regular 档用合成加粗（沿水平外扩）。
  // 不读 `style.font_weight` 时，界面里所有 SemiBold/Bold 都与 Regular 逐像素相同——
  // 「字重」就只是个落不到画面上的属性。
  //
  // 端口只持有物理口径的语义量（半径），采样格步数由渲染器按自己的模式换算。
  const float physical = size * canvas.device_scale();
  // **Bold 档优先走真粗体字体面**（实测比合成加粗锐 36~37%、英文字间离散 14.1%→0%，
  // 见 `prefers_real_bold`）：此时**不再叠加合成加粗**——叠了会把真粗体的字再撑开、
  // 字腔粘住。探不到真粗体面时自动回退常规面，此时仍用合成加粗补足（Medium/SemiBold 同理）。
  const bool real_bold = prefers_real_bold(style.font_weight) && port.has_real_bold();
  const float embolden = real_bold ? 0.0f : embolden_radius(physical, style.font_weight);
  port.draw(canvas, clipped, math::Point{x, y}, size, style.color, text::FontRole::Proportional,
            embolden, real_bold);
}

void Element::paint(const RenderContext& context, raster::Surface& canvas) const {
  // **外扩量回填必须在 `visible_` 检查之前**。
  //
  // 为何：`paint_margin_hint` 是“元素标脏时能安全上报多大损坏区”的依据，
  // 而它只能在绘制时拿到 `RenderContext`。旧位置在 visible 之后 ——
  // 于是**隐藏元素永远回填不了**，margin 恒为初值 −1，它一标脏就退化成整帧。
  //
  // 回填本身只算一次浮点（`paint_margin` 只依赖主题，与元素无关），
  // 放在这里对可见元素零额外开销。
  extras().paint_margin_hint = paint_margin(context, paint_style());
  if (!visible_) return;
  // **动画推进必须早于一切几何与样式读取**：`paint_style()` / 位移量都在这一行之后
  // 才是本帧的值。与 `advance_hover` 同一个位置理由（绘制是元素的唯一时间源）。
  const bool animating = advance_animation(context);
  if (animating) request_animation();   // 走既有汇总链：播完自然不再续帧
  // **视口剔除**：与当前裁剪区无交集就整块不画。
  //
  // 为什么必须有：绘制是自顶向下的，一个排到屏幕外很远的元素（例如滚动到视野外的
  // 三维视图、长列表的尾部项）照样会被完整绘制——`SceneView` 因此每帧白付一次
  // 渲染+回读（实测 13.9 ms，而整帧其余部分才 4.3 ms）。事件、布局都不受影响，只有绘制跳过。
  //
  // 安全前提（两条，缺一就会"东西不见了"）：
  // ① 按**主题实际值**外扩（阴影/发光/上浮都会画到 bounds 之外，见 `paint_margin`）；
  // ② 自己无交集时还要看**后代**（框架允许子元素排到父容器之外）。
  {
    const math::IntRect physical = canvas.clip_rect();
    const float scale = canvas.device_scale();
    const float inv = scale > 0.0f ? 1.0f / scale : 1.0f;
    const math::Rect logical_clip{static_cast<float>(physical.x) * inv,
                                  static_cast<float>(physical.y) * inv,
                                  static_cast<float>(physical.width) * inv,
                                  static_cast<float>(physical.height) * inv};
    const float margin = paint_margin(context, paint_style());
    // 外扩量已在函数入口回填（见那里的说明：隐藏元素也要回填）。
    if (!subtree_may_paint(*this, logical_clip, margin)) return;
  }
  if (context.painted_elements != nullptr) ++*context.painted_elements;
  // **元素级剖析**（关闭时只多两次判空，不读时钟）：计时包住整个 `paint_impl`，
  // 于是子类的绘制与它重写的流程都在这里面。自身耗时 = 子树 − 直接子元素
  // （子元素自己也调 `paint`，所以 `paint_cost_ns()` 已是含子孙的量）。
  perf::FrameProfiler* profiler =
      ::st::perf::enabled() ? ::st::perf::active_frame_profiler() : nullptr;
  if (profiler == nullptr) {
    paint_animated(context, canvas);
    return;
  }
  const std::int64_t element_start = ::st::perf::now_ticks();
  paint_animated(context, canvas);
  const std::int64_t subtree_ns = ::st::perf::ticks_to_ns(::st::perf::now_ticks() - element_start);
  // 只减**本帧真的画过**的子孙：被视口剔除的子元素不会重新计时，
  // 它手里的是旧帧的值——减它会把别人的账算进来（或得出负值）。
  const std::uint64_t serial = profiler->frame_serial();
  std::int64_t children_ns = 0;
  for (const auto& child : children_) {
    if (child->paint_cost_serial() == serial) children_ns += child->paint_cost_ns();
  }
  const std::int64_t self_ns = subtree_ns > children_ns ? subtree_ns - children_ns : 0;
  RenderExtras& state = extras();
  state.paint_cost_ns = subtree_ns;  // 供父元素相减（**必须记含子孙的量**）
  state.paint_cost_serial = serial;
  profiler->record_element(type(), id_, self_ns, subtree_ns);
}

void Element::paint_animated(const RenderContext& context, raster::Surface& canvas) const {
  const RenderExtras* state = extras_if_any();
  const anim::Props& props = state != nullptr ? state->anim_props : anim::Props{};
  const float opacity = props.opacity.has_value() ? std::clamp(*props.opacity, 0.0f, 1.0f) : 1.0f;
  const bool scaled = animation_scale_ != 1.0f;
  // 三条路：
  // ① 纯平移（最常见：滑入/抖动/上浮）——包一层 `TranslatedSurface`，零像素代价；
  // ② 缩放或子树透明度——只能离屏合成（缩放要重采样，透明度要乘到整个子树）；
  // ③ 无几何变化——直接画（零开销，与没有动画时完全同一条路径）。
  const bool need_offscreen = scaled || opacity < 0.999f;
  if (!need_offscreen) {
    if (animation_translate_.x != 0.0f || animation_translate_.y != 0.0f) {
      raster::TranslatedSurface shifted(canvas, animation_translate_);
      paint_impl(context, shifted);
      return;
    }
    paint_impl(context, canvas);
    return;
  }

  // —— 离屏合成 ——
  //
  // 区域取 `bounds + paint_margin`：阴影/发光/内高光都画到盒子外，
  // 按 bounds 截会把它们削掉（“缩放动画期间卡片边缘发硬”）。
  const float margin = paint_margin(context, paint_style());
  const math::Rect region = bounds_.offset(animation_translate_.x, animation_translate_.y)
                                .inflate(margin);
  if (region.is_empty()) return;
  const int width = std::max(1, static_cast<int>(region.width));
  const int height = std::max(1, static_cast<int>(region.height));
  raster::Canvas scratch = raster::Canvas::for_logical_size(width, height, canvas.device_scale());
  // 画进 scratch 时把坐标平移到 scratch 原点，并**临时改走未含透明度的样式**：
  // 透明度由最后那次合成统一乘上（否则会叠两次：里面乘一次、外面再乘一次）。
  Style& original_style = extras().animated_style;
  const Style saved = original_style;
  if (opacity < 0.999f) {
    original_style = paint_style();
    original_style.opacity = style_.opacity;   // 去掉动画透明度（合成时统一乘）
  }
  const Style* saved_override = style_override_;
  style_override_ = &original_style;
  {
    raster::TranslatedSurface shifted(scratch, math::Point{-region.x, -region.y});
    paint_impl(context, shifted);
  }
  style_override_ = saved_override;
  original_style = saved;
  // 目标矩形：以 `bounds_` 中心为基准缩放（CSS `transform-origin: center` 默认）。
  const math::Point center = bounds_.offset(animation_translate_.x, animation_translate_.y).center();
  const float factor = animation_scale_;
  const math::Rect destination{
      center.x + (region.x - center.x) * factor,
      center.y + (region.y - center.y) * factor,
      region.width * factor,
      region.height * factor,
  };
  canvas.draw_canvas(scratch, destination, raster::DrawOptions{.opacity = opacity});
}

void Element::paint_impl(const RenderContext& context, raster::Surface& canvas) const {
  paint_box(context, canvas);
  paint_content(context, canvas);
  // 文本选区高亮：**盖在内容之上**（半透明主色），不改变组件的绘制逻辑。
  //
  // 为何用叠加而不是让各组件自己画：这是基类统一能力（`set_text_selectable`），
  // 十几个展示型组件各有自己的排版，逐个插“选区分段”必然漏几个；
  // 而它们需要的只是“整块看起来被选中了”。
  if (text_selectable_ && text_selected_ && !bounds_.is_empty()) {
    const math::Color accent = context.theme.colors().primary;
    canvas.fill_rect(bounds_, raster::Paint::solid(math::Color{accent.r, accent.g, accent.b, 56}),
                     style_.radius);
  }
  if (style_.clip_children) {
    canvas.push_clip_rounded_rect(bounds_, style_.radius);
    for (const auto& child : children_) child->paint(context, canvas);
    canvas.pop_clip();
    return;
  }
  for (const auto& child : children_) child->paint(context, canvas);
}

auto Element::on_event(const RenderContext& context, Event& event) -> bool {
  (void)context;
  if (text_selectable_ && enabled() && event.kind == EventKind::MouseDown &&
      event.button == 1 && bounds_.contains(event.position)) {
    // 点击即拿焦点（同 `Text::on_event` 的理由：不拿就收不到 `Ctrl+C`）。
    // 这里把整块标为已选——这批展示型组件没有字级选区，整块选中就是它们的语义。
    if (auto* h = host(); h != nullptr) (void)h->set_keyboard_focus(this);
    text_selected_ = true;
    mark_dirty();
    event.handled = true;
    return true;
  }
  // **文本可选复制**（基类能力，默认关）：三个键位，内容取 `semantics_text()`。
  //
  // 认领规则与组件层契约一致：只处理自己认识的组合键，其余一律**放行**
  //（否则全局快捷键 `Ctrl+S` 没落点）。
  if (text_selectable_ && enabled() && event.kind == EventKind::KeyDown) {
    const bool mod = event.ctrl || event.meta;
    if (mod && (event.key == "a" || event.key == "A")) {
      text_selected_ = true;
      mark_dirty();
      event.handled = true;
      return true;
    }
    if (mod && (event.key == "c" || event.key == "C")) {
      const std::string text = semantics_text();
      if (!text.empty()) {
        // 写失败**如实上报**（无宿主剪贴板时），不假装成功。
        // 剪贴板是**平台**能力，经窄接口 `HostFocus::host_set_clipboard_text` 下发。
        if (auto* h = host(); h != nullptr) (void)h->host_set_clipboard_text(text);
      }
      event.handled = true;
      return true;
    }
    if (event.key == "Escape" && text_selected_) {
      clear_text_selection();
      event.handled = true;
      return true;
    }
  }
  // **文件拖放**（基类能力，默认无处理器）：装了就转给 `on_file_drop`。
  //
  // 为何在基类做这道转接而不是让每个组件自己在 `on_event` 里判：
  // 拖放是“把外部东西交给某个元素”的一件事，而组件的 switch 里没人会记得
  // 加这个 case（实测 49 个文件写 `case EventKind::`，新增一种就全部漏）。
  // 在这里转一次，只需装回调就能用。
  if (event.kind == EventKind::FileDrop && enabled()) {
    if (on_file_drop) {
      // 用户松手的**那一点**决定归属：命中测试已经在 `UiRoot` 做过（派发到
      // 命中元素及其祖先链），这里只再核一次自身矩形——防止祖先链上的元素
      // 把明明拖在别处的文件吃掉。
      if (bounds_.contains(event.position)) {
        event.handled = true;
        return on_file_drop(event.paths);
      }
    }
  }
  // 基类不消费；但行为注入的 handler 仍要给机会（组件覆写若已消费则不会走到这里）。
  if (event_handler_) return event_handler_(event);
  return false;
}

void Element::set_text_selectable(bool selectable) {
  if (text_selectable_ == selectable) return;
  text_selectable_ = selectable;
  if (!selectable) text_selected_ = false;
  // 开关一变就把自己变成**可聚焦**：`Ctrl+A`/`Ctrl+C` 是键盘事件，
  // 而键盘事件先走焦点链——不可聚焦的元素永远收不到它们（实测：
  // 只设开关不加焦点，按键全部落到别处，看起来就像“这个功能没实现”）。
  if (selectable) set_focusable(true);
  mark_dirty();
}

auto Element::has_text_selection() const noexcept -> bool {
  return text_selectable_ && text_selected_;
}

void Element::clear_text_selection() {
  if (!text_selected_) return;
  text_selected_ = false;
  mark_dirty();
}

// —— Panel / Spacer ——

Panel::Panel(FlexDirection direction) {
  style_.direction = direction;
  style_.background = math::Color{0, 0, 0, 0};
}

Spacer::Spacer(float size) {
  style_.width = size;
  style_.height = size;
  style_.grow = false;
}

void Spacer::arrange(const RenderContext& context, math::Rect rect) {
  // 副轴尺寸夹到非负：占位块没有内容，比它的容器还高时只会得到一个**负高度矩形**
  // （实测：30px 高的行里 `grow` 占位块的 `bounds.height == −18`）。矩形本身不画东西，
  // 但负尺寸会被协议/测试当成异常值读走——“这块多大”的答案不该是负数。
  Element::arrange(context, math::Rect{rect.x, rect.y, std::max(0.0f, rect.width),
                                       std::max(0.0f, rect.height)});
}

}  // namespace st::ui

// ── 基础框架容器的登记（`st/ui/core/component_registry.hpp`）────────────────────
//
// `Panel` / `Spacer` 定义在本文件（基类布局代码要用它们，搬到组件头会形成环），
// 但它们的**登记**同样要走这条路：声明在 `st/ui/components/panel/panel.hpp`，
// 定义在这里。于是 `dsl::make_element("Panel")` 能造 `<Row>` / `<Column>`。
ST_UI_COMPONENT_IMPL_NAMED(::st::ui::Panel, "Panel")
ST_UI_COMPONENT_IMPL_NAMED(::st::ui::Spacer, "Spacer")


