/// `Button` 的实现（从 `basic.cpp` 聚合文件拆出，2026-12-20）。

#include "st/ui/components/basic/button.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <format>
#include <functional>
#include <optional>
#include <string>

#include "st/core/print.hpp"
#include "st/core/string.hpp"
#include "st/core/log.hpp"
#include "st/raster/paint.hpp"
#include "st/math/path.hpp"
#include "../components_internal.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/graphics/icon.hpp"
#include "st/ui/text/text_port.hpp"

namespace st::ui {

using components_internal::text_port_of;
using components_internal::paint_focus_ring;

namespace {

/// 焦点环是否该画（**只在键盘导航时**）。
///
/// 为何需要：鼠标按下可聚焦元素也会给焦点，而点一下就在按钮上留一圈边框不对
///——Windows / VSCode 的惯例是“焦点环只在键盘导航时出现”（用户实测报过
/// “活动栏按钮不要点击时显示边框”）。
///
/// 判据问宿主（`HostFocus::focus_ring_visible`）而不是各自推断：
/// “上一次输入是键盘还是鼠标”是**全局**状态，组件无从知道；分散实现必然
/// 漂移成“有的按钮带框有的不带”。
///
/// ⚠ 但**组件可以否决**（`FocusRingPolicy::Never`）：容器类（滚动/面板/列表）
/// 要焦点只为接键，本身不是“可操作目标”；全局启发式盖不住它们的场景：
/// 窗口激活时焦点默认落在第一个可聚焦元素上，而那一下既非键盘也非鼠标，
/// `focus_ring_visible` 停在默认 true，一整圈灰框就出来了（相期实测：
/// 切回前台卡片区多一圈灰框，鼠标一动就消失）。把“要不要环”
/// 从全局启发式降维成组件声明，两类场景各得其所。
[[nodiscard]] auto focus_ring_wanted(const Element& element) -> bool {
  // 唯一判定处已上提到 `Element::wants_focus_ring()`（容器可以否决）。
  // 这里保留一个同名转发，是因为多个组件已经写了 `focus_ring_wanted(*this)`；
  // 新代码建议直接用 `element.wants_focus_ring()`。
  return element.wants_focus_ring();
}

/// 未知图标名**提示一次**（同一名字只报一次）。
///
/// 为什么需要（实测踩到）：图标名写错时 `Icon::has` 为假 → **静默不画**，
/// 按钮看着就是"空白/少一块"，没有任何线索指向"名字错了"。
/// 实测那次：活动栏用了 `diff`，而图标表里没有它——按钮位置空着，
/// 排查先怀疑渲染、再怀疑布局，最后才发现是"名字不存在"。
///
/// 报一次而不是每帧报：绘制每帧都跑，不去的化会把日志刷满。
/// 用 `set` 记已报过的名字（诊断基建，量级很小）。
void warn_unknown_icon_once(const std::string& name) {
  if (name.empty() || Icon::has(name)) return;
  // 去重状态用**函数内 atomic 位图**（图标名数量有限：`Icon` 表几十个）——
  // 避免可变全局状态（L8），也避免 `set` 的动态分配进入绘制热路径。
  //
  // 为什么不去重就用 `static bool`：绘制每帧都跑，不去重会把日志刷满
  //（实测：一帧一次，2 秒跑出几百行）。
  // lint-allow: L8 诊断去重（进程级且只看自己：128 位标志，无业务状态）。
  // 为什么不做成注入式：`paint_content` 是绘制热路径，为一条"名字写错"的提示
  // 给 `RenderContext` 加一个诊断槽位、再让每处调用点透传，代价远大于收益——
  // 而这段状态**不参与任何业务逻辑**，只影响"同一名字报几次"。
  constexpr std::size_t kMaxTracked = 128;
  static std::array<std::atomic<bool>, kMaxTracked> reported{};
  // 名字 → 槽位：用名字哈希（同一名字稳定落同一槽；碰撞只会"少报一次"，
  // 对诊断来说可接受——真正要紧的是"这个名字有问题"被说出来）。
  const std::size_t slot = std::hash<std::string>{}(name) % kMaxTracked;
  bool expected = false;
  if (!reported[slot].compare_exchange_strong(expected, true)) return;
  st::log::err("[ui] 未知图标名 `{}`（该按钮的图标不会绘制）——图标需登记在 `Icon` 表"
             "（src/ui/graphics/icon.cpp）里，`apps/*/assets/icons.svg` 那份是另一套",
             name);
}

}  // namespace

Button::Button(std::string label, Variant variant, Size size)
    : label_(std::move(label)), variant_(variant), size_(size) {
  set_focusable(true);
  // 按钮 = 可点开 → 手形指针。这是“这块能点”最省事的全局提示，
  // 用户不必先悬停看有没有高亮才知道。
  set_cursor(MouseCursor::Hand);
  // 悬浮/按下的**底色变化由基类通用层统一做**（`Element::paint_box`）：
  // 那里在同向提亮/压暗的幅度上做、而且**保持色相**（主按钮仍看得出是蓝的），
  // 按下比悬停再深一档。`Button::apply_theme` 只管各变体的**常态语气**。
  //
  // **不上浮**（`.lift = false`）：按钮的悬浮反馈是“悬停高亮”，而不是“抬起”——
  // 上浮会把整块（含文字与图标）在 hover 时上移 `metrics.hover_lift`（默认 1.5px），
  // 鼠标掠过时按钮看着在**抖/跳**（用户报「按钮悬浮时不要上移」）。
  // 反馈仍由 `background` + `border` 承担（实测两者都有可见变化）。
  // 卡片这类“浮起来”的容器仍可用 `lift`（那是它们该有的手感，不是按钮的）。
  //
  // 为什么必须分开：`apply_theme` **只在 layout 时跑**（见 `DESIGN.md` §4.2.6），
  // 而悬停/按下只标重绘、不触发布局——组件里那份 `hovered_ ? ... : ...` 分支
  // 算出的色会**永远停在旧状态**（实测：真实应用里按下态与悬停态像素完全一样）。
  // 两处同时做还会**叠乘**（组件一层 + 通用层）——`Soft` 因此被洗成中性灰。
  set_hover_effect(HoverEffect{.enabled = true, .background = true, .border = true,
                               .lift = false, .glow = false, .cursor = true});
}

// **幂等写入**：值没变就不标脏。
//
// 为何这是必须的（2026-12-03 实测驱动）：声明式重组每次都会把同一批属性
// 重新 `set_*` 一遍（`build()` 无条件重跑），而这些 setter 旧写法无条件
// `mark_layout_dirty()` / `mark_dirty()`——后者会调 `record_damage()`，
// 于是**每个静态元素都上报一次损坏区**。实测 gbcode 单字符输入产生 **113 次**
// damage（96 个 Button + 12 个 Icon + 4 个 Text，全是侧栏/面包屑这些
// 与输入毫无关系的元素），合并后必然超过视口 55% 的 `damage_too_large` 阈值
// ⇒ 每次按键都退化成整帧重绘（46~50ms/帧）。
//
// 幂等写入本身也是声明式的基本要求：同一份声明重复应用应当零副作用。

void Button::set_label(std::string label) {
  if (label_ == label) return;
  label_ = std::move(label);
  mark_layout_dirty();
}

void Button::set_icon(std::string icon) {
  if (icon_ == icon) return;
  icon_ = std::move(icon);
  mark_layout_dirty();
}

void Button::set_variant(Variant variant) {
  // 幂等早退（2026-12-03）：声明式每次重组都会重写 variant，值没变时
  // `apply_appearance` + `mark_dirty()` 白干一遍——而 `mark_dirty` 会上报损坏区
  //（见 `set_label` 处的实测说明）。
  if (variant_ == variant) return;
  // **写进声明（`Appearance`），不是只改成员**（2026-11-10，词汇表统一）。
  //
  // 为何：`variant` 有两个来源——组件自己（构造参数/`set_variant`）与声明
  // （XML/协议的 `variant`）。旧实现只改 `variant_` 成员，而声明式那条
  // **只写 `Appearance` 从不回写成员**，于是“实际生效值”要看两条通道的叠加，
  // 而 `get_property` 只报一个——相期蓝底事故里 `get(variant)=primary`
  // 但屏幕上是 Ghost 色就是这样来的。
  //
  // 两条入口写到**同一个字段**（`extras().appearance.variant`）后：
  // `apply_theme`（`apply_declared_overrides` 回放）、`get_property`、主题切换
  // 三处看的是同一份事实，不可能再分叉。
  Appearance declared = appearance().value_or(Appearance{});
  declared.variant = variant;
  (void)apply_appearance(declared);
  variant_ = variant;   // 保留成员：`apply_theme` 的禁用态分支需要它做**无分配**判断
  mark_dirty();
}

void Button::set_size(Size size) {
  if (size_ == size) return;
  size_ = size;
  mark_layout_dirty();
  // 字号/图标盒径/内边距三档全部由 `apply_theme` 按 `size_` 查 `Metrics`。
  request_theme_refresh();
}

void Button::set_tone(Tone tone) {
  if (tone_ == tone) return;
  tone_ = tone;
  mark_dirty();
  request_theme_refresh();
}

void Button::apply_theme(const Theme& theme) {
  const Palette& colors = theme.colors();
  const Metrics& metrics = theme.metrics();
  // **生效档位来自声明优先**（2026-11-10，词汇表统一）。
  //
  // 为何不是直接用 `variant_` 成员：`variant` 有两条来源——组件自己
  // （构造参数/`set_variant`）与外观声明（XML/协议的 `variant` → `Appearance`）。
  // 渲染顺序是“组件默认 → 声明回放”（`refresh_theme` 的两步），
  // 所以**声明优先**是那个顺序的直接体现；本函数只负责拿“该画哪个档”
  // 去查 token，不再自己决定优先级。
  const Variant active_variant = [&] {
    if (const auto declared = appearance(); declared.has_value() && declared->variant.has_value()) {
      return *declared->variant;
    }
    return variant_;
  }();
  style_.radius = metrics.radius_md;
  style_.font_size = size_ == Size::Small ? metrics.font_sm
                                          : (size_ == Size::Large ? metrics.font_lg : metrics.font_base);
  // 图标盒径：三档取自 `Metrics::icon_size*`（独立令牌，不从字号推——见其定义处）。
  icon_size_ = size_ == Size::Small ? metrics.icon_size_sm
                                    : (size_ == Size::Large ? metrics.icon_size_lg : metrics.icon_size);
  // 字重 **Regular**：按钮标签是“控件文案”，不是标题。加重会让整排按钮看着
  // 挤、发脏（尤其小字号 + 合成加粗同时存在时）。需要突出的按钮靠变体色
  // （`Primary`/`Soft`/`Danger`）表达，不靠字重。
  style_.font_weight = FontWeight::Regular;
  style_.align_items = Align::Center;
  style_.justify = Justify::Center;
  style_.direction = FlexDirection::Row;
  style_.text_align = TextAlign::Center;

  // **悬浮/按下的底色变化交给基类的通用层**（`Element::paint_box`）——
  // 那里在同向提亮/压暗的幅度上做，且**保持色相**（主按钮仍看得出是蓝的）。
  // 本函数只管"**静态语气**"：每个变体的常态色。
  //
  // 为什么不在这里按 `hovered_`/`pressed_` 分支：本函数**不在每帧路径上**
  //（2026-11-23 起重构后更硬：只在主题变更 / 新元素上树 / 样式输入声明了变化时跑，
  // 见 `DESIGN.md` §4.2.6），而悬停/按下只标重绘——于是那些分支算出来的色
  // **永远停在旧状态上**，真实应用里按下态根本不生效（实测：按下与悬停像素完全一样）。
  // 两处同时做还会**叠乘**（组件一层 + 通用层）——Soft 变体因此被洗成中性灰。
  //
  // 与 `inactive` 的区别：`enabled_` 是**样式输入**（变化时 `set_enabled` 会
  // `request_theme_refresh()`），而 `hovered_`/`pressed_` 是**瞬时绘制状态**
  // （由 `paint_box` 每帧现算）。两者搁在一起看正好是这条纪律的分界线。
  const bool inactive = !enabled_;
  // **先清渐变，再按变体写底**。
  //
  // 为何必须在 `switch` **之前**（2026-11-10，实测）：旧写法把 `reset()` 放在
  // `case Primary` 分支**内部**，于是从 Primary 切到其它变体的路径**永不清渐变**——
  // `set_variant(Ghost)` 只标脏、不重跑本函数以外的任何清理，而绘制时
  // 「渐变优先于纯色」⇒ 侧栏开关（`set_variant(on ? Soft : Ghost)`，初值 Primary）
  // 每个都带一块主色残影。这是同一类缺陷的 C++ 侧入口。
  style_.set_solid_background(math::Color{0, 0, 0, 0});

  // **取色统一走 `Tokens::variant_colors`**（不再在按钮里手拼一套）。
  //
  // 为何要统一（2026-11-10，词表统一）：按钮原先自己写了一份
  // “每个变体什么底/什么字”，而 `styling.cpp` 的 `variant_colors()` 是
  // 样式系统给**所有**组件用的同一份表。两份表并存时：
  //   · 同一档在两处颜色不同（“Secondary 和 Neutral 看着一样但实现两处”）；
  //   · 样式系统的表定义了 hover/pressed 色，按钮那份没有——
  //     而 `paint_box` 的通用悬浮层**读的就是这份色**，于是按钮的
  //     悬浮/按下只能靠“同向提亮”猜（这正是历史上“按下与悬停像素完全一样”的成因）。
  // 统一后按钮白得正确的 `background_hover`/`background_pressed` 语义。
  const Tokens tokens(theme);
  const Tokens::VariantColors tint = tokens.variant_colors(active_variant);
  // 底色与渐变**二选一**，由词表决定（`VariantColors::background_gradient`）：
  // 两个写入口各自把对面清掉，所以“透明底 + 残留渐变”在结构上不可能发生。
  if (tint.background_gradient.has_value()) {
    style_.set_gradient_background(*tint.background_gradient, tint.background);
  } else {
    style_.set_solid_background(tint.background);
  }
  style_.border_color = tint.border;
  style_.color = tint.text;
  // `border` 宽度：只有真给了描边色的变体才该画边。
  // 否则 `Neutral`（surface 底 + border 描边）会丢那一圈边，
  // 而 `Ghost`/`Primary` 会凭空多出一圈。
  style_.border_width = tint.border.a != 0U ? metrics.border_width : 0.0f;

  // 禁用态：降调（而不是把色直接换掉——换色会让禁用按钮看着像另一个变体）。
  // 每档的“降调色”各有其语义，所以仍按变体分支（与 `variant_colors` 正交）。
  if (inactive) {
    switch (active_variant) {
      case Variant::Primary: style_.set_solid_background(colors.primary_soft); break;
      case Variant::Soft:
      case Variant::Accent:
      case Variant::Success:
      case Variant::Warning: style_.set_solid_background(colors.primary_soft); break;
      case Variant::Danger: style_.set_solid_background(colors.danger.with_alpha_f(0.2f)); break;
      case Variant::Plain:
      case Variant::Neutral:
      case Variant::Ghost: break;   // 无底/中性底：底不变，字降调
    }
    style_.color = colors.text_faint;
    // 主色系变体的禁用字用主色（低饱和底上白字看不清）
    if (active_variant == Variant::Primary) style_.color = colors.primary;
  }

  // **渐变层已由词表负责**（`VariantColors::background_gradient`，见上方取色段）——
  // 这里不再重算一遍。旧的重复实现正是“同一件事两处写”的典型：
  // 两处的判据（`accent != primary`、`!inactive`）必须永远一致，否则
  // 一处画一处不画，而屏幕上看不出是哪一处决定的。
  // 禁用态已在上方通过 `set_solid_background` 把渐变清掉（禁用不画渐变）。
  if (tone_ != Tone::Default) {
    if (tone_ == Tone::OnPrimary) {
      style_.color = colors.on_primary;
    } else if (active_variant == Variant::Ghost || active_variant == Variant::Neutral ||
               active_variant == Variant::Plain) {
      // 只有“无底/中性底”的变体允许用 tone 把字标色（红/绿/黄…）——
      // 实底变体（Primary/Soft/Danger）的前景色是**底色的配对色**，改它会失去对比。
      style_.color = tone_color(theme, tone_);
    }
  }
  if (style_.shadow.color.a == 0U && variant_ == Variant::Primary && !inactive) {
    // 主按钮的轻微投影提升层次
  }
  // 显式排版覆盖最后回放（与 Text 同口径）：错误提示/危险按钮想标红时，
  // 不必再为“把颜色写到按钮上”去开后门
  apply_text_overrides();
}

void Button::measure(const RenderContext& context, const Constraints& constraints) {
  const Metrics& metrics = context.theme.metrics();
  const float control_height = size_ == Size::Small
                                   ? metrics.control_height_sm
                                   : (size_ == Size::Large ? metrics.control_height_lg
                                                           : metrics.control_height);
  const float horizontal_padding = size_ == Size::Small ? metrics.space_md : metrics.space_lg;
  const TextPort& port = text_port_of(context);
  warn_unknown_icon_once(icon_);
  // 图标占位：**按墨迹宽、且图标真画得出来才计入**（与 `paint_content` 同一判据）。
  //
  // ⚠ 按图标实际墨迹宽计，不是盒宽：`Icon::path` 会把墨迹等比缩放并**居中**
  // 到盒里，于是盒两侧有透明留白（描边式图标约 30%）。按盒宽排版会让那些留白
  // 也占位置——而绘制时墨迹居中，重心因此偏向文字一侧。
  // 实测（图标+文字按钮）：偏移恰为 `(盒宽 − 墨迹宽) / 4`，且**随盒变大而线性变大**
  // （图标盒 16→20 时偏差从 0.5 涨到 1.5px）。按墨迹排版后两个量是同一个事实。
  float icon_extent = 0.0f;
  if (!icon_.empty() && Icon::has(icon_)) {
    // **纯图标按钮的宽度要落整像素**（自检台 `布局整像素` 会因此报 FAIL）：
    //
    // 墨迹宽是矢量路径的浮点量（实测 refresh 47.16 / settings 46.06 /
    // search|edit|send 47.58 / trash 46.02）——直接当宽度会让每个图标按钮的
    // 外框落在半像素上，1px 描边被掰成两行各 50%、相邻按钮间距也不等。
    //
    // 为何只对**纯图标**取整：带文字时宽度由 `measure_width` 的字体 advance 合计
    // 主导（它本来就带小数，且那是对的：强取整会拉宽/压窄字距）；而纯图标按钮
    // 是**方形控件**，它的宽没有文字度量参与，不该继承墨迹的亚像素。
    //
    // 为何是 `ceil` 而不是 `round`：墨迹按盒居中绘制，盒只能变大不能变小——
    // 取小会把墨迹按比例缩一点点（`Icon::path` 是等比缩放到盒内）。
    icon_extent = label_.empty() ? std::ceil(icon_ink_size().width) : icon_ink_size().width;
    if (!label_.empty()) icon_extent += metrics.space_sm;
  }
  float width = port.measure_width(label_, style_.font_size) + horizontal_padding * 2.0f;
  width += icon_extent;
  width = std::max(width, control_height);
  // **显式宽度优先**：与其它组件同口径（`style_.width` 是宿主/DSL 的明确意图）。
  if (style_.has_explicit_width()) width = style_.width;
  // **约束要听**：旧实现在这里 `(void)constraints`——宽度只看标签文本，
  // 于是窄容器里的长标签按钮**横向溢出**到相邻面板之上（实测：侧栏 Git 变更项
  // 叠在代码编辑器上面，看起来像绘制错乱，实质是测量忽略了可用宽度）。
  // 夹到 `constraints` 后，超长文本由 `paint_content` 末位省略号收束
  // （开了 `set_label_wrap` 时改为折行，见下）。
  if (constraints.max_width < kUnbounded) width = std::min(width, constraints.max_width);
  if (style_.min_width > 0.0f) width = std::max(width, style_.min_width);
  width = std::min(width, style_.max_width);

  // —— 折行时高度按行数自适应 ——
  //
  // 单行语义下高度恒为控件高（`control_height*`）。开了 `set_label_wrap` 后
  // 标签可能排成多行，仍固定高度就会把第二行起**裁掉**——那和“省略号截断”
  // 一样是内容不可见（实测：相期选项按钮标签 50+ 字时右端连边框一起跑到卡片外）。
  // 多出的高度取“行数 × 行高 + 上下各半个 `space_xs`”，让多行块不贴边。
  float height = style_.has_explicit_height() ? style_.height : control_height;
  if (!style_.has_explicit_height() && label_wrap_ && !label_.empty() && width < kUnbounded) {
    const float budget = wrap_budget(context, width);
    const std::size_t rows = wrapped_label(context, budget).size();
    if (rows > 1U) {
      const float content = static_cast<float>(rows) * port.line_height(style_.font_size) +
                            metrics.space_xs * 2.0f;
      height = std::max(control_height, content);
    }
  }
  height = std::clamp(height, style_.min_height, style_.max_height);
  measured_ = math::Size{width, height};
}

/// 折行时可分给标签的宽度（已扣除内边距与图标占位）。
///
/// `measure` 与 `paint_content` 必须用**同一个函数**算它：两处各写一份的话，
/// 量出来的行数与画出来的行数会分家——而症状是“最后一行被切掉半截”这种
/// 极难归因的表现（与 `MarkdownView` 里“宽度口径分家 ⇒ 末行被裁”同一类缺陷）。

auto Button::wrap_budget(const RenderContext& context, float limit) const -> float {
  if (limit >= kUnbounded) return kUnbounded;
  const Metrics& metrics = context.theme.metrics();
  const float horizontal_padding = size_ == Size::Small ? metrics.space_md : metrics.space_lg;
  float reserved = horizontal_padding * 2.0f;
  if (!icon_.empty() && Icon::has(icon_)) {
    reserved += icon_ink_size().width;
    if (!label_.empty()) reserved += metrics.space_sm;
  }
  return std::max(0.0f, limit - reserved);
}

auto Button::wrapped_label(const RenderContext& context, float available) const
    -> const std::vector<std::string>& {
  const TextPort& port = text_port_of(context);
  const float size = style_.font_size;
  if (wrap_cache_content_ == label_ && wrap_cache_width_ == available &&
      wrap_cache_font_size_ == size && wrap_cache_port_ == context.text) {
    return wrapped_lines_;
  }
  wrapped_lines_.clear();
  if (available > 0.0f && !label_.empty()) {
    for (const auto& line : port.wrap(label_, size, available)) {
      wrapped_lines_.emplace_back(line);
    }
  }
  if (wrapped_lines_.empty()) wrapped_lines_.emplace_back(label_);
  wrap_cache_content_ = label_;
  wrap_cache_width_ = available;
  wrap_cache_font_size_ = size;
  wrap_cache_port_ = context.text;
  return wrapped_lines_;
}

void Button::paint_content(const RenderContext& context, raster::Surface& canvas) const {
  const Metrics& metrics = context.theme.metrics();
  const TextPort& port = text_port_of(context);
  const float font_size = style_.font_size;
  // 图标盒径：`apply_theme` 写入的档位值（与 `measure` 里**同一个量**，
  // 否则「量出来的宽度」与「画出来的图标」会对不上）。
  const float icon_size = icon_size_;
  // **图标名必须真的画得出来，才给它预留空间**。
  //
  // `icon_` 非空 ≠ 画得出来：名字不在内置表（也不是已装载的 SVG id）时，
  // `Icon::draw` 静默什么都不画，但这里仍按 `icon_size + gap` 预留了空位——
  // 文字于是被推到一侧。实测：画廊把 `btn-refresh` 的图标写成 `activity`
  // （内置 73 个图标里没有它，正确的是 `refresh`），结果**文字右偏 11.9px**。
  //
  // 判据用 `Icon::has`（与 `Icon::draw` 内部同一个查找）——
  // “算不算宽度”与“画不画得出”必须是同一个事实，否则这类静默偏移会反复出现。
  warn_unknown_icon_once(icon_);
  const bool draws_icon = !icon_.empty() && Icon::has(icon_);
  const float gap = (draws_icon && !label_.empty()) ? metrics.space_sm : 0.0f;
  // **按墨迹宽的排版占位**：盒里有透明留白（描边式图标约 30%），而绘制时
  // 墨迹是**居中**在盒里的——占位与墨迹同宽，内容才真的居中。
  // （与 `measure` 用的是同一个量；见那里的推导与实测数据。）
  //
  // ⚠ 纯图标按钮的取整**必须与 `measure` 同步**：一处取整、另一处不取，
  // 就会“量的宽度”与“画的宽度”差半个像素——图标看起来偏 0.5px，
  // 而这种偏移在居中的圆形图标上很难归因。
  const float icon_ink = draws_icon ? (label_.empty() ? std::ceil(icon_ink_size().width)
                                                      : icon_ink_size().width)
                                    : 0.0f;
  const float icon_extent = draws_icon ? icon_ink + gap : 0.0f;
  const float center_y = bounds_.center().y;

  // —— 折行标签（`set_label_wrap`）——
  //
  // 逐行绘制、整块垂直居中。**宽度预算走同一个 `wrap_budget`**（与 `measure`
  // 同一个函数），否则“量出的行数”与“画出的行数”会分家——症状是末行被
  // 切掉半截，而它看起来像字体/裁剪问题（与 `MarkdownView` 里同一个坑）。
  if (label_wrap_ && !label_.empty()) {
    const std::vector<std::string>& lines =
        wrapped_label(context, wrap_budget(context, bounds_.width));
    const float line_height = port.line_height(font_size);
    float widest = 0.0f;
    for (const auto& line : lines) {
      widest = std::max(widest, port.measure_width(line, font_size));
    }
    const float block_height = line_height * static_cast<float>(lines.size());
    // 图标跟着**整块**一起居中（图标在左时靠块左缘、在右时靠块右缘）。
    float block_left = content_align_ == Align::Start
                           ? bounds_.x + style_.padding.left
                           : bounds_.x + (bounds_.width - widest - icon_extent) * 0.5f;
    block_left = std::max(block_left, bounds_.x + style_.padding.left);
    float text_left = block_left;
    if (draws_icon && icon_leading) {
      Icon::draw(canvas, icon_,
                 math::Rect{block_left - (icon_size - icon_ink) * 0.5f,
                            center_y - icon_size * 0.5f, icon_size, icon_size},
                 style_.color, 0.0f);
      text_left += icon_extent;
    }
    float y = bounds_.y + (bounds_.height - block_height) * 0.5f;
    for (const auto& line : lines) {
      // 行内水平：`Start` 贴左（列表行），否则按行宽居中。
      const float line_wide = port.measure_width(line, font_size);
      const float x = content_align_ == Align::Start ? text_left
                                                     : text_left + (widest - line_wide) * 0.5f;
      port.draw(canvas, line,
                math::Point{x, centered_line_top(port, line, font_size, y, line_height)}, font_size,
                style_.color);
      y += line_height;
    }
    if (draws_icon && !icon_leading) {
      Icon::draw(canvas, icon_,
                 math::Rect{text_left + widest + gap - (icon_size - icon_ink) * 0.5f,
                            center_y - icon_size * 0.5f, icon_size, icon_size},
                 style_.color, 0.0f);
    }
    if (focused_ && focus_ring_wanted(*this)) {
      paint_focus_ring(context, canvas, bounds_, style_.radius);
    }
    return;
  }

  // **文本先按可用宽度截断再加省略号**：不截断时超长标签会画到按钮之外
  // （按钮被父容器夹窄了，但文本宽度还是它自己的量法），于是相邻面板上会多出
  // 一截看不清源头的字——实测就是侧栏 Git 变更项的路径叠到了代码上。
  const float available = std::max(0.0f, bounds_.width - icon_extent);
  // 省略位置：默认尾部（句子/标题）；**路径与长标识**用中段（保留文件名）。
  const std::string clipped =
      ellipsize_middle_ ? port.ellipsize_middle(label_, font_size, available)
                        : port.ellipsize(label_, font_size, available);
  const float text_width = port.measure_width(clipped, font_size);
  const float total = text_width + icon_extent;
  // 横向对齐：默认居中（既有界面零变化）；**列表行**用 `Start` 贴左缘。
  // 列表是拿来“扫”的，扫的是左缘——居中会让几十行参差不齐（实测截图）。
  // 贴左时带上左内边距：否则文字紧贴描边（居中时看不出来——居中本就不靠边）。
  float cursor = content_align_ == Align::Start ? bounds_.x + style_.padding.left
                                               : bounds_.x + (bounds_.width - total) * 0.5f;

  if (draws_icon && icon_leading) {
    // 盒的左缘 = 当前光标 **减去墨迹在盒内的左边距**（`(盒 − 墨迹) / 2`，
    // 与 `Icon::path` 的居中同一口径）——墨迹才会落在 `cursor` 处。
    const float icon_left = cursor - (icon_size - icon_ink) * 0.5f;
    // 线宽传 0：`Icon::draw` 会按 `stroke/24 × 盒径` 随盒缩放（与 `IconView`、
    // 标题栏同口径）。固定 2px 会让大盒里笔画偏细、小盒里偏粗——同一个图标在
    // 不同档按钮里“看着不一样重”，而笔画粗细是另一个正交量。
    Icon::draw(canvas, icon_,
               math::Rect{icon_left, center_y - icon_size * 0.5f, icon_size, icon_size},
               style_.color, 0.0f);
    cursor += icon_extent;
  }
  if (!clipped.empty()) {
    // 垂直居中走**全仓统一口径**（`centered_line_top`：按墨迹区居中，不是行盒）。
    // 自己算一份的表现是"按钮字比菜单字偏一两像素"。
    const float y = centered_line_top(port, clipped, font_size, bounds_.y,
                                                           bounds_.height);
    port.draw(canvas, clipped, math::Point{cursor, y}, font_size, style_.color);
  }
  if (draws_icon && !icon_leading) {
    const float icon_left = cursor - (icon_size - icon_ink) * 0.5f;
    Icon::draw(canvas, icon_,
               math::Rect{icon_left, center_y - icon_size * 0.5f, icon_size, icon_size},
               style_.color, 0.0f);
  }
  if (focused_) {
    // **与其它组件走同一条焦点环**（`paint_focus_ring`），不再自己画一份。
    //
    // 旧实现在按钮**内部**缩进 2px 画一圈：不透明底（`Primary`/`Soft`/`Danger`）
    // 上环落在底色里，看着像“按钮里面又有个小框”；`Secondary` 则同时看到外框、
    // 2px 空白、内环三层。统一到“盖住自己描边的一道环”后，各变体都只是一道。
    //
    // ⚠ 条件里还有 `focus_ring_wanted(*this)`：**鼠标点出来的焦点不画环**
    //（用户报过“活动栏按钮不要点击时显示边框”）；键盘一按就恢复。
    // 与 CSS `:focus-visible` 同一套启发式（程序化聚焦默认算“该画”）。
    if (focus_ring_wanted(*this)) {
      paint_focus_ring(context, canvas, bounds_, style_.radius);
    }
  }
}

auto Button::on_event(const RenderContext& context, Event& event) -> bool {
  (void)context;
  switch (event.kind) {
    case EventKind::HoverIn:
      mark_dirty();
      return false;
    case EventKind::HoverOut:
      mark_dirty();
      return false;
    case EventKind::MouseDown:
      // **右键**：只报“右键了这个按钮（在这个位置）”，既不激活也不按下去。
      //
      // 为何不等 `Click`：右键是否产生 `Click` 取决于后端，而“按下”在所有
      // 后端上都是确定的（`Tree` / `Tabs` 已因同一个原因这样做）。
      // `mark_dirty()` / `pressed_` 也不动：右键不是“按了一下”。
      if (event.button == 2) {
        if (!on_context_menu) return false;
        on_context_menu(event.position);
        event.handled = true;
        return true;
      }
      mark_dirty();
      return true;
    case EventKind::KeyDown: {
      if (event.key == "Enter" || event.key == " " || event.key == "Space") {
        activate();
        return true;
      }
      return false;
    }
    default:
      // 点击族（三种同权）：**一次按放恰好一条**（后端契约，见 `shell/click_gesture.hpp`），
      // 所以这里就是“按一下就激活一次”。
      //
      // 旧写法只列 `Click` + `DoubleClick`，于是连点三下的**第三下静默丢失**
      // （实测：三连点只触发 2 次，用户看到“第三下没反应”）。
      if (!is_click_family(event.kind)) return false;
      mark_dirty();
      activate();
      return true;
  }
}

void Button::activate() {
  if (!enabled_) return;
  if (on_click) on_click();
}

auto Button::semantics_flags() const -> SemanticsFlags {
  SemanticsFlags flags = Element::semantics_flags();
  flags.pressed = pressed_;
  return flags;
}

auto Button::get_property(std::string_view name) const -> std::optional<std::string> {
  if (name == "label" || name == "text") return label_;
  if (name == "icon") return icon_;
  // 档位：`variant`（外观）/ `scale`（尺寸档）/ `hint`（悬停提示）。
  //
  // ⚠ `variant` 必须报**真正在画的那个档位**，而不是 `variant_` 成员。
  //
  // 为何（2026-11-10，相期蓝底事故的“读回说谎”那一半）：
  // `variant` 有两条通道——组件自己（`set_variant`/构造参数）与外观声明
  // （XML/协议的 `variant` → `Appearance`）。旧实现只报 `variant_` 成员，
  // 而声明式那条**从不回写成员**——于是 `<Button variant="ghost"/>` 在
  // `get` 里报 `primary`，而屏幕上是“主色渐变底 + Ghost 灰字”的缝合怪。
  //
  // 调试时这个谎最致命：它直接把人往“XML 没生效”的反方向指（实际生效了，
  // 只是生效在另一层）。读回口必须与**实际生效值**同一份事实。
  if (name == "variant") {
    // 声明优先（`apply_declared_overrides` 的回放顺序就是它的优先级）。
    if (const auto declared = appearance(); declared.has_value() && declared->variant.has_value()) {
      return std::string(st::ui::variant_name(*declared->variant));
    }
    return std::string(st::ui::variant_name(variant_));
  }
  // 按钮的 `size` 是**枚举**（small/medium/large），不是长度——
  // 改叫 `scale` 以免与长度类字段混淆。
  if (name == "scale") {
    switch (size_) {
      case Size::Small: return "small";
      case Size::Medium: return "medium";
      case Size::Large: return "large";
    }
    return "medium";
  }
  if (name == "hint") return hint();
  if (name == "tone") return std::string(components_internal::tone_name(tone_));
  // 折行开关（属性面可读写）：声明式/控制通道都靠它把长标签按钮改成折行。
  if (name == "label_wrap") return label_wrap_ ? "true" : "false";
  return Element::get_property(name);
}

auto Button::set_property(std::string_view name, std::string_view value) -> bool {
  if (name == "label" || name == "text") {
    set_label(std::string(value));
    return true;
  }
  if (name == "icon") {
    set_icon(std::string(value));
    return true;
  }
  if (name == "tone") {
    const auto parsed = components_internal::tone_from_name(value);
    if (!parsed.has_value()) return false;
    set_tone(*parsed);
    return true;
  }
  if (name == "variant") {
    // **组件不再接受 `variant` 写入，但也不装作不认识它**（2026-11-10）。
    //
    // 为何不能简单地 `return false`：`apply_properties` 的拒因分类靠
    // “名字在不在 `property_names()` 里”——返回 false 会让它报 `unknown_name`
    // （“这个名字不认识”），而事实是**名字认得、只是写入通道不是这一层**。
    // 那个错根因会把排查人指到“拼错属性名”的错方向（实测就把
    // `set_reports_rejected_properties` 的断言撞红了：期望 invalid_value，实得 unknown_name）。
    //
    // 真正的事实是：`variant` 的**写入通道是样式系统**（`Appearance`）——
    // XML/协议 那条路径里 `is_appearance_name` 分支**先于**本函数执行，
    // 所以正常链路根本到不了这。能到这里的只有直接调 `set_property("variant")` 的代码，
    // 而它应该被告知的是“这个值在这层不合法”，不是“这个名字不存在”。
    //
    // 所以：名字列入 `property_names()`（可读写契约），写入直接落到**声明**上——
    // 两条入口最终到同一个事实（`appearance().variant`），不再有“一个字段两条通道”。
    const std::string text(value);
    constexpr std::array kAll{Variant::Plain,  Variant::Neutral, Variant::Primary,
                              Variant::Accent, Variant::Success, Variant::Warning,
                              Variant::Danger, Variant::Ghost,   Variant::Soft};
    std::optional<Variant> parsed;
    for (const Variant candidate : kAll) {
      if (text == st::ui::variant_name(candidate)) {
        parsed = candidate;
        break;
      }
    }
    if (!parsed.has_value()) return false;   // 值不合法 → invalid_value（正确的拒因）
    // 写进**声明**（Appearance），不是 `variant_` 成员：
    // 与 XML/协议 完全同一条通道，于是 `get_property("variant")`、`apply_theme`、
    // 主题重放三处看的是**同一份事实**。
    Appearance declared = appearance().value_or(Appearance{});
    declared.variant = *parsed;
    (void)apply_appearance(declared);
    mark_dirty();
    return true;
  }
  if (name == "scale") {
    const std::string text(value);
    if (text == "small") {
      set_size(Size::Small);
    } else if (text == "medium") {
      set_size(Size::Medium);
    } else if (text == "large") {
      set_size(Size::Large);
    } else {
      return false;
    }
    return true;
  }
  if (name == "hint") {
    set_hint(std::string(value));
    return true;
  }
  if (name == "label_wrap") {
    set_label_wrap(value == "true" || value == "1");
    return true;
  }
  return Element::set_property(name, value);
}

auto Button::property_names() const -> std::vector<std::string_view> {
  // `variant` **在这张表里**（名字认得、可写），但它的写入落到**声明**
  // （`Appearance`）而不是组件自己的 `variant_` 成员——见 `set_property` 的说明。
  // 读回也走同一份事实（`get_property` 优先报声明的值）。
  return Element::with_universal({"label", "text", "icon", "variant", "scale", "hint", "tone",
                                  "label_wrap"});
}

auto Button::property_schema() const -> std::span<const PropertyDesc> {
  static constexpr std::string_view kTones[] = {"default", "muted",   "faint",  "primary",
                                               "accent",  "success", "warning", "danger",
                                               "on_primary"};
  // 候选必须与 `variant_name()` 的枚举名逐字一致——面板列一个"选了不生效"的名字
  // 比不列更糟（用户会反复试那个不存在的档）。
  static constexpr std::string_view kVariants[] = {"plain",   "neutral", "primary", "accent",
                                                   "success", "warning", "danger",  "ghost",
                                                   "soft"};
  static constexpr std::string_view kScales[] = {"small", "medium", "large"};
  static constexpr PropertyDesc kDescs[] = {
      {.name = "label", .type = PropertyType::Text, .summary = "按钮文字（与 text 同义）"},
      {.name = "icon", .type = PropertyType::Text, .summary = "前置图标名（内置图标表）"},
      {.name = "variant",
       .type = PropertyType::Choice,
       .summary = "外观变体（写的是声明 Appearance，不是组件成员）",
       .choices = kVariants},
      {.name = "scale",
       .type = PropertyType::Choice,
       .summary = "尺寸档位（与 Text 的 font_size 不同义）",
       .choices = kScales},
      {.name = "tone",
       .type = PropertyType::Choice,
       .summary = "语义色调",
       .choices = kTones},
      // 注意：**不写 enabled**。它是 `Element` 的通用名字，而 `Button` 的
      // `property_names()` 没把它列进可写表——给描述里加它就变成“面板有控件、
      // 控制通道读不到”的孤儿。这条正是守卫用例
      // `component_property_schema_matches_its_name_tables` 当场抓到的。
      {.name = "hint", .type = PropertyType::Text, .summary = "悬停提示（进 UiRoot 的 hint-bubble）"},
  };
  return kDescs;
}

auto Button::invoke_action(std::string_view action, std::string_view argument) -> bool {
  if (action == "click" || action == "activate") {
    activate();
    return true;
  }
  return Element::invoke_action(action, argument);
}

// —— Card ——

}  // namespace st::ui

ST_UI_COMPONENT_IMPL(::st::ui::Button);
