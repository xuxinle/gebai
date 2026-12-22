#include "st/ui/core/ui_root.hpp"

#include "st/ui/core/input_coalescer.hpp"

#include <algorithm>
#include <cmath>
#include <bit>
#include <cctype>
#include <cstdint>
#include <format>
#include <ranges>

#include "st/core/log.hpp"
#include "st/core/print.hpp"
#include "st/core/time.hpp"   // `now_ns`（悬停提示计时的单调钟）
#include "st/ui/components/basic/button.hpp"
#include "st/ui/components/feedback/tooltip.hpp"   // Tooltip（共享悬停提示气泡）
#include "st/ui/components/layout/webview.hpp"    // 事件派发要按类型识别 WebView

namespace st::ui {

// 提示计时的**诊断计数**（文件作用域：只为“延时有没有生效”提供可读证据，
// 不参与任何业务逻辑；量级是进程内两个标量）。
//
// lint-allow: L8 这两项是**诊断计数器**（与 `log.cpp` 的进程级配置同类）：
// 它们只被读来回答“延时到底生效了没”（有一轮悬停提示延时缺陷就靠它们定位），
// 不参与任何业务判断——注入 Context 会让每个构造点都得传一对“只给调试看”的数。
static std::uint64_t g_hint_update_calls = 0;
static double g_hint_last_delta = -1.0;

// lint-allow: L8 诊断计数器（同 `g_hint_update_calls` 的豁免理由）：
// 只用于回答“`set_hint_target` 走到了哪个分支”——不给业务用。
static std::uint64_t g_hint_target_calls = 0;   ///< 被调用次数
static std::uint64_t g_hint_target_null = 0;    ///< owner==nullptr 次数
static std::uint64_t g_hint_target_changed = 0; ///< 真的换了 owner 次数
static std::uint64_t g_hint_bail_prune = 0;     ///< update_hint 里被 prune 清空
static std::uint64_t g_hint_bail_start = 0;     ///< update_hint 里起点未立
static std::uint64_t g_hint_bail_live = 0;      ///< 按 id 定位不到目标
static std::uint64_t g_hint_bail_gone = 0;      ///< 按 id 找不到（真没了）
auto UiRoot::hint_bail_gone_count() const noexcept -> std::uint64_t {
  return g_hint_bail_gone;
}
auto UiRoot::hint_bail_live_count() const noexcept -> std::uint64_t {
  return g_hint_bail_live;
}

auto UiRoot::hint_bail_prune_count() const noexcept -> std::uint64_t {
  return g_hint_bail_prune;
}
auto UiRoot::hint_bail_start_count() const noexcept -> std::uint64_t {
  return g_hint_bail_start;
}

auto UiRoot::hint_target_calls() const noexcept -> std::uint64_t { return g_hint_target_calls; }
auto UiRoot::hint_target_null_count() const noexcept -> std::uint64_t {
  return g_hint_target_null;
}
auto UiRoot::hint_target_changed_count() const noexcept -> std::uint64_t {
  return g_hint_target_changed;
}

/// 提示的“离开宽限期”（毫秒）：指针离开控件后，**过这么久才收起气泡**。
///
/// 为何需要：云桌面/远程桌面的鼠标位置会挥手（实测指针在控件边缘 1~2px 抖动），
/// 严格“离开即收”会让气泡闪得不能用；同理也不能“离开即清零计时”（那样提示
/// 永远攒不够）。本宽限同时服务两边。
///
/// 取值：太短（<100ms）拦不住抖动；太长（>600ms）会觉得“鼠标移开了还赖着”。
/// 250ms 与提示出现延时（280ms）同一量级，手感一致。
constexpr double kHintLeaveGraceMs = 250.0;

/// 气泡显示后的**最短保持期**（毫秒）：期内不因悬停变化而收起。
///
/// 为何需要：云桌面/远程桌面会持续回传**真实指针位置**（往往不在刚 hover 的
/// 控件上），`hovered` 很快变 false。实测：脚本发完 move 后 100ms 内按钮的
/// `hovered` 就回落、`hover_progress` 归 0——据此收起的话气泡“一闪就没”。
///
/// 900ms：够看清名称与快捷键（用户要的就是这两样），又不至于“黏住不放”。
constexpr double kHintMinVisibleMs = 900.0;

auto UiRoot::hint_update_calls() const noexcept -> std::uint64_t { return g_hint_update_calls; }
auto UiRoot::hint_last_delta_ms() const noexcept -> double { return g_hint_last_delta; }

UiRoot::UiRoot() : theme_(Theme::light()) {}

UiRoot::~UiRoot() = default;

void UiRoot::wire_owner(Element& element) {
  // 把宿主契约写到整棵子树：子组件（如命令面板要“打开即拿到焦点”）需要主动
  // 调 `UiRoot::set_focus`，而焦点簿记归根所有。边走边写，幂等。
  element.set_host(this);
  for (std::size_t index = 0; index < element.child_count(); ++index) {
    if (Element* child = element.child_at(index); child != nullptr) wire_owner(*child);
  }
}

void UiRoot::set_content(std::unique_ptr<Element> content) {
  content_ = std::move(content);
  if (content_ != nullptr) {
    wire_owner(*content_);
    content_->mark_layout_dirty();
    assign_ids(*content_, "root");
  }
  focused_ = nullptr;
  hovered_ = nullptr;
  pressed_ = nullptr;
  mouse_down_target_ = nullptr;   // 整棵内容树被换：上一次按放的归属也失效
  hover_chain_.clear();   // 整棵内容树被换：链上的观察者全部失效（不发 HoverOut——对象即将销毁）
  pointer_state_dirty_ = true;   // 整棵内容换了：按新树重算悬浮/光标（若有指针在窗内）
  mark_dirty_all();
}

auto UiRoot::take_content() -> std::unique_ptr<Element> {
  // 取出根内容：不清焦点/不标脏（调用方会立即重新 set_content，避免中间态闪烁）。
  // 注意：不动 `assign_ids`（元素 id 保持——重新挂回时 setId 已非空，不会被重写）。
  //
  // **必须清主题版本**：取出的子树常常被“包一层”再放回来（`ui.create` 协议这样做），
  // 也可能挂到另一棵树（桌面壳换 Dock）。不清就会因版本号撞号而漏算主题
  //（见 `Element::reset_applied_theme_version`）。
  if (content_ != nullptr) content_->reset_applied_theme_version();
  return std::move(content_);
}

void UiRoot::set_theme(Theme theme) {
  theme_ = std::move(theme);
  // **主题内容变了 → bump 版本号**，这是 `layout()` 里那次全树重算的唯一开关。
  //
  // 为何不在这里直接重算全树：`set_theme` 可能在帧外被调（控制通道 `theme.set`、
  // 启动时套主题），而重算需要视口/文本端口就绪。只做 O(1) 的版本递增，
  // 真正的下发留给下一帧的 `layout()`（那里本来就要遍历树）。
  //
  // ⚠ 这是**所有主题写入路径的唯一收敛点**（`Application::set_theme_mode` /
  // `set_theme_name` / `apply_theme_overrides` 都调它）。若将来新增旁路写入，
  // 必须同步递增 `theme_version_`，否则换肤会静默不生效——`theme()` 非 const
  // 访问器就是这个敷口（见那边的警告注释）。
  ++theme_version_;
  mark_dirty_all();
}

void UiRoot::dispatch_webview_events(const std::vector<WebViewEvent>& events) {
  if (events.empty()) return;
  // 遍历内容树 + 每个覆盖层，把事件派给所有 `WebView`。
  //
  // ## 为何按类型 `dynamic_cast` 而不是登记表
  //
  // 登记表要求“组件上树时自己报到、下树时自己注销”，而任何一条遗漏的注销路径
  //（`clear_children` / 整棵内容替换 / 覆盖层移除）都会留下悬垂指针。
  // 一次树遍历的代价远低于这个风险面，而事件派发本来就极稀疏（导航/标题变化才发生）。
  //
  // ## 为何不跳过不可见子树
  //
  // 隐藏页里的 `WebView` 仍然需要知道“导航完成了”——它在切回来时要能立刻显示
  // 真实状态（`ready`/`title`），而不是一片“未加载”。
  // 递归 lambda 指向自身时，`auto` 推导还没完成（即便写了 `-> void`，变量本身仍是
  // 推导类型）。用显式 `std::function` 把它钉住——代价是一次间接调用，而事件派发
  // 本来就极稀疏（导航/标题变化才发生）。
  const std::function<void(Element*)> visit = [&events, &visit](Element* node) -> void {
    if (node == nullptr) return;
    if (auto* webview = dynamic_cast<WebView*>(node); webview != nullptr) {
      for (const auto& event : events) webview->handle_webview_event(event);
    }
    for (auto& child : node->children()) visit(child.get());
  };
  visit(content_.get());
  for (auto& overlay : overlays_) {
    if (overlay != nullptr) visit(overlay.get());
  }
}

void UiRoot::set_text_port(const TextPort* port) {
  text_port_ = port;
  mark_dirty_all();
}

void UiRoot::set_viewport(math::Size size) {
  if (size.width == viewport_.width && size.height == viewport_.height) return;
  viewport_ = size;
  mark_dirty_all();
}

void UiRoot::assign_ids(Element& element, const std::string& prefix) {
  const std::string path = element.id().empty() ? prefix : element.id();
  if (element.id().empty()) element.set_id(path);
  for (std::size_t index = 0; index < element.children().size(); ++index) {
    Element* child = element.child_at(index);
    if (child == nullptr) continue;
    assign_ids(*child, std::format("{}/{}[{}]", path, child->type(), index));
  }
}

auto UiRoot::render_context() const -> RenderContext {
  RenderContext context{theme_, text_port_, time_seconds_};
  return context;
}

void UiRoot::layout(bool force) {
  if (content_ == nullptr) return;
  // **主题传播放在早退之前**（2026-10-18）。
  //
  // 为何与重排解耦：主题下发原本在 `dirty_/tree_layout_dirty()` 守卫**之内**，
  // 于是“主题下发”变成了“重排的副作用”——只要这一帧没人要求重排，主题就不往下走。
  // 声明显式界面会**新建元素**（命令面板/对话框都是条件声明），新元素本该在
  // “上树后的第一次 layout”里拿到当前主题；它能不能拿到，取决于当帧恰好有没有
  // 别的东西也在要求重排。这是隐式耦合，早晚出问题。
  //
  // ## 2026-11-23：从“每帧整树重算”改成“版本变更才重算 + 新元素补算”
  //
  // 旧实现（上面那条注释的版本）**无条件**对每个元素调 `refresh_theme`，而
  // `paint()` 第一行就是 `layout()` ⇒ **每帧×每个元素都在重算主题**。
  //
  // 由此链出一条正反馈：组件 `apply_theme` 每帧把 `style_` 重置成主题值
  // → 调用方的显式声明被吃掉 → 只好在 `RenderExtras` 存一份存档回放
  // → 存档又被每帧重算改写 → 再存一份原始值（`top_highlight_base_alpha`
  // 就是“补偿的二次方”）。实测：2026-11-19 一天之内涨了 8 个这样的字段。
  //
  // 现在按两个条件逐元素判定是否重算：
  //   ① `applied_theme_version_ != 当前版本`（主题换过，或从未应用过——值为 0）
  //   ② `theme_refresh_requested()`（该元素自己的样式输入变了；setter 声明）
  // 两个都不成立就**什么都不做**——那是绝大多数元素的绝大多数帧。
  //
  // 为何不能只留 ①：旧模型里 setter 只改成员、标脏，靠下一帧的 `apply_theme`
  // 把成员翻译成 `style_`（全仓 36 处）。只留 ① 会把“声明被覆盖”换成
  // “setter 静默失效”，比原问题更难查——所以 setter 改为显式调
  // `request_theme_refresh()`（见 `Element` 里那个函数的说明）。
  //
  // 为何判定不冒泡到子树：版本号是**逐元素**存的，子元素自己会判自己的。
  // 所以这一趟遍历仍然是 O(节点数) 的指针/整数比较，但重算次数从
  // “节点数×帧数”降到“只在需要时”。遍历本身不能省：新上树的元素必须被发现。
  const std::uint64_t want_version = theme_version_;
  const auto apply_theme_tree = [want_version, this](auto&& self, Element& element) -> void {
    // `refresh_theme`（非虚）而不是 `apply_theme`（虚）：它先派发组件自己的样式，
    // 再统一回放**显式声明**。用虚函数就会把“统一层要不要跑”变成组件的自觉——
    // 实测代价：72 个覆写里 65 个忘了转调基类，`surface` 在它们上静默失效。
    //
    // 两个条件有先后：先消费“请求”（无条件清零，避免标记滞留到下一帧
    // 导致重复重算），再与版本一起决定要不要真的跑。
    const bool requested = element.theme_refresh_requested();
    element.clear_theme_refresh_request();
    if (requested || element.applied_theme_version() != want_version) {
      element.refresh_theme(theme_);
      element.set_applied_theme_version(want_version);
      // 声明式宿主的子树是**上一帧新建**的：它们的 `applied_theme_version_`
      // 都是 0，会各自命中条件 ①。不需要从父往下传播。
    }
    for (std::size_t index = 0; index < element.children().size(); ++index) {
      self(self, *element.child_at(index));
    }
  };
  apply_theme_tree(apply_theme_tree, *content_);
  for (auto& overlay : overlays_) apply_theme_tree(apply_theme_tree, *overlay);

  if (!force && !dirty_ && !tree_layout_dirty()) return;
  const RenderContext context = render_context();
  Constraints constraints;
  constraints.max_width = viewport_.width;
  constraints.max_height = viewport_.height;
  constraints.available_width = viewport_.width;
  constraints.available_height = viewport_.height;

  content_->measure(context, constraints);
  const math::Size measured = content_->measured_size();
  // 根内容按"**至少铺满视口**"排布（内容更高时保持自然高度，不外溢裁剪）：
  // 这样根页面里的 `style().grow` 子项（如撑满窗口的编辑器/滚动区）能真正拿到剩余空间；
  // 若按内容自然高度排布，`grow` 在根层就退化成无效属性（页面永远"上半截"）。
  const float width = std::max(measured.width, viewport_.width);
  const float height = std::max(measured.height, viewport_.height);
  // 注意：这里**不要**先 arrange 一次再去比几何签名（见下方签名段的说明）——
  // 树只排一次（签名取 before → arrange → after）。重复 arrange 既白跑一整棵树，
  // 又会让签名比较恒等（before 已经是 arrange 后的几何）而恒判「没变」。

  float overlay_offset = 0.0f;
  for (std::size_t index = 0; index < overlays_.size(); ++index) {
    Element& overlay = *overlays_[index];
    overlay.measure(context, constraints);
    if (index < overlay_layouts_.size() &&
        overlay_layouts_[index] == OverlayLayout::FillViewport) {
      // 铺满视口：遮罩/命令面板自定位形态——组件在 arrange 里自行计算卡片矩形，
      // 不再需要调用方注入视口尺寸（每个应用重复造轮子的历史缺口）。
      layout_subtree(overlay, math::Rect{0.0f, 0.0f, viewport_.width, viewport_.height});
      continue;
    }
    const math::Size overlay_size = overlay.measured_size();
    layout_subtree(overlay,
                   math::Rect{0.0f, overlay_offset, overlay_size.width, overlay_size.height});
    overlay_offset += overlay_size.height;
  }

  dirty_ = false;
  // 重排会挪动任意兄弟（波及范围难界定）→ 保守整帧重绘（与旧行为一致）。
  //
  // **但只在几何真的变了时才整帧**：`layout()` 的进入条件是“树里有人置过 layout 脏标记”，
  // 而现实应用里这个标记**处处会亮**——文本内容变、列表项刷新、标签条同步修改点……
  // 每一次都会让整棵树重排一遍，哪怕所有元素最后都落在**完全相同的矩形**上。
  // 无条件 `pending_full_ = true` 的代价是：任何一次内容变更都退化成整帧重绘
  // （实测 gbcode 1280×800：整帧 paint **11.5 ms**，增量重绘形同虚设；
  //   控制通道上表现为写操作 p50 **15.8 ms** vs 读操作 **4.1 ms**）。96 卡片基准
  //   场景的量化对照见 `script_write_partial_vs_full_frame_cost`（局部帧中位
  //   **0.69 ms** vs 整帧 **15.0 ms**，单次 JS 写文本的差距 ~22×）。
  //
  // 判据用**几何签名**：重排前后各走一遍树，把所有元素的矩形摊平比较——90 个节点两次
  // 遍历是微秒级，换来的是一条正确的分界线：**没挑动任何东西的重排不该触发重画**。
  const auto geometry_signature = [](auto&& self, const Element& element,
                                     std::uint64_t& out) -> void {
    const math::Rect& rect = element.bounds();
    const auto mix = [&out](float value) {
      out = out * 1099511628211ULL ^
            static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(value));
    };
    mix(rect.x);
    mix(rect.y);
    mix(rect.width);
    mix(rect.height);
    for (std::size_t index = 0; index < element.child_count(); ++index) {
      if (const Element* child = element.child_at(index); child != nullptr) self(self, *child, out);
    }
  };
  constexpr std::uint64_t kSignatureSeed = 1469598103934665603ULL;
  std::uint64_t before = kSignatureSeed;
  geometry_signature(geometry_signature, *content_, before);
  layout_subtree(*content_, math::Rect{0.0f, 0.0f, width, height});
  std::uint64_t after = kSignatureSeed;
  geometry_signature(geometry_signature, *content_, after);
  // 抽开单独比对覆层：覆层重排同样只会影响它自己（保守起见一并纳入签名）
  if (after != before) {
    pending_full_ = true;
    layout_forced_full_ = true;   // 成因归因用（见 `last_full_reason`）
  }
  // **几何变了就刷新输入法锚点**：窗口缩放 / 面板开合 / 消息区滚动都会挪动输入框，
  // 而候选窗靠这个坐标。不管的话：开完设置面板再输入，候选窗还在旧位置。
  // `publish_ime_caret` 自身做相等早退，几何没变时是一次矩形比较。
  if (after != before) publish_ime_caret();
  ++version_;
}

void UiRoot::layout_subtree(Element& element, math::Rect rect) {
  const RenderContext context = render_context();
  element.arrange(context, rect);
}

/// 绘制后扫一遍：还有元素在悬浮过渡中就请求下一帧。
///
/// 为什么要这一次遍历：过渡动画需要**连续帧**，而帧末 `clear_dirty()` 会清脏。
/// 遍历只做指针判读（元素数量级几百），相对一次绘制可以忽略；
/// 换来的是"淡入真的是淡入"而不是卡在第一格。
void UiRoot::collect_animation_requests() {
  animation_pending_ = false;
  // **定时唤醒点也在这同一次遍历里顺带汇总**（取最早）：到点要帧的低频事件
  //（闪烁/倒计时）与连续动画共用这一趟树遍历，零额外成本。分开收集就得再遍历一次。
  wake_at_ = -1.0;
  // **悬停提示在计时中 → 登记到期唤醒点**（不再拉帧）。
  //
  // 历史与为何改：这里曾是 `animation_pending_ = true`——那会让 hint 的 450ms
  // 计时段**每 16ms 拉一帧**，而那段时间里没有任何像素变化（气泡还没弹），
  // 每帧都走「damage 空 → 全量重绘」（实测 headless 6.9ms/帧、4K 软件窗口
  // 20+7ms/帧——鼠标悬停不动，CPU 却按 60fps 满转，2026-11-04 实测）。
  //
  // 改成唤醒点后：计时期间的空闲等待被夹到到期时刻（见 `next_wake_in_ms` 的
  // hint 分支），到点那一帧 `update_hint` 弹出气泡（自带 damage/整帧），
  // 语义与光标闪烁同一套「消费-重立」协议。
  //
  // 计时推进仍靠 `paint_frame` 开头的 `update_hint`（那里按帧间墙钟差推进）——
  // 只要到期前有任何帧（事件/动画）来过，计时就是准的；到期前完全静止时，
  // 唤醒点保证到期那一刻有一帧。
  // （hint 计时用单调墙钟 ns，见 `update_hint` 的说明；这里不需要另记时间戳。）
  const auto walk = [this](auto&& self, Element& element) -> void {
    // **定时唤醒：汇总后立即消费（清元素侧）**。与 `animation_requested_` 同一
    // 套"消费-重立"协议：元素在自己的下一次绘制里重新登记新的唤醒点。
    // 不清的话过期唤醒点会永远留在元素上，之后每帧都被汇总上来——静止时
    // UiRoot 侧被 clear_dirty 清掉后没有新帧去重新登记，光标就冻结了
    //（2026-10-29 修 CPU 空转时引入，实测 headless 下光标不动，当天即修）。
    if (const double wake = element.wake_at(); wake >= 0.0) {
      element.clear_wake_request();
      if (wake_at_ < 0.0 || wake < wake_at_) wake_at_ = wake;
    }
    if (element.animation_requested()) {
      animation_pending_ = true;
      element.clear_animation_request();  // 消费：元素在下一次绘制里重新置位
      return;
    }
    for (std::size_t index = 0; index < element.children().size(); ++index) {
      self(self, *element.child_at(index));
      if (animation_pending_) return;
    }
  };
  if (content_ != nullptr) walk(walk, *content_);
  for (const auto& overlay : overlays_) {
    if (animation_pending_) break;
    if (overlay != nullptr) walk(walk, *overlay);
  }
}

void UiRoot::paint(raster::Surface& canvas) {
  layout();
  RenderContext context = render_context();
  painted_elements_ = 0;
  context.painted_elements = &painted_elements_;
  // 叠加层在内容之后绘制（浮层在景上；与 paint_frame 同一 z 序，见其注释）。
  if (content_ != nullptr) paint_subtree(context, *content_, canvas);
  paint_overlays(context, canvas);
  // ⚠ 必须在**所有绘制之后**汇总。
  //
  // 早先这一行放在内容绘制之前（插在了浮层绘制后面）——于是它看不到本帧刚产生的
  // 动画请求（`hover_animating_` 是绘制时才置位的），下一帧 `dirty_` 被清零后
  // **永不再重绘**：过渡永久冻结在当时的进度上。
  // 现象：鼠标划过某项时过渡走到 1.0，移开后开始淡出却停在 1.0 → **该项永久高亮**，
  // 侧栏看起来有两个"选中项"（实测现象）。
  collect_animation_requests();
  // 与 `paint_frame` 同一语义的尾部收口：清掉树根上本帧绘制期产生的
  // 损坏区残留（否则 `tree_damage_pending` 把它们误读成帧间变更，
  // `dirty()` 永真——hover 过渡结束后仍请求帧，5 个过渡测试变红）。
  take_root_damage();
}

/// 逐个绘制叠加层，并在**两个绘制之间**回收上一轮摘除的对象。
///
/// 为什么不能直接 `for (auto& overlay : overlays_) overlay->paint(...)`：
/// 叠加层的 `paint` **可以摘除自己**（单帧不再重绘的约定）——`Toast` 的自动消失就是
/// 在 `paint` 里置 `expired_`、`record_damage()`、调 `on_dismiss()`，而宿主的
/// `on_dismiss` 会 `remove_overlay`。若那时 `dispatching_` 为假（帧循环里就是如此），
/// `remove_overlay` 会**立即释放**该对象，而它的 `paint` 还在栈上——
/// 回调返回后继续读成员就是 use-after-free。
///
/// 这不是假想：ASan 实测（2026-10-06 主题轮，`tools/` 里的重现脚本）给出的现场是
/// `Toast::paint → on_dismiss → 宿主 lambda 读已释放的 Toast` 与
/// `paint_frame 的 overlays 循环 → Toast::paint → on_dismiss` 两条都指着同一块内存。
/// 症状是偶发 SIGSEGV（依赖编译器把窄回调优化成内联还是真调用，因而是脆弱的）。
///
/// 修法与事件派发**同源**（`dispatch` 的 `graveyard_`）：绘制期间摘除的一律进墓场，
/// 延到本轮绘制结束再统一释放。这样指针在整个绘制过程里始终有效。
void UiRoot::paint_overlays(const RenderContext& context, raster::Surface& canvas) {
  // 只对**当轮**的叠加层遍历：paint 内部新加的（如弹层链式打开）下一帧才画，
  // 与 `dispatch` 的"派发期间不改容器"同一约定。
  //
  // 游标不用 `for (auto& overlay : overlays_)`：叠加层的 `paint` 可能经
  // `remove_overlay` 改动容器（见 `remove_overlay` 的注释），范围 for 的迭代器
  // 会当场失效。按下标 + 每轮重查 `size()` 是安全的形式。
  const bool was_painting = painting_overlays_;
  painting_overlays_ = true;
  const std::size_t count = overlays_.size();
  for (std::size_t index = 0; index < count; ++index) {
    if (index >= overlays_.size()) break;  // 自己或别人把它摘了
    overlays_[index]->paint(context, canvas);
    // 本叠加层摘除了自己（或别人）：先回收墓场再继续。
    // 回收必须在**当前对象已绘制完**之后（此时它的栈帧已退，不再有人持其指针）。
    reap_overlays();
  }
  painting_overlays_ = was_painting;
  // 统一收尾：`paint` 里摘除的都延到这里才真的析构（与事件派发同源）。
  reap_overlays();
}

void UiRoot::paint_subtree(const RenderContext& context, Element& element, raster::Surface& canvas) {
  element.paint(context, canvas);
}

auto UiRoot::hit_test(math::Point point) -> Element* {
  for (auto iterator = overlays_.rbegin(); iterator != overlays_.rend(); ++iterator) {
    if (Element* hit = hit_test_subtree(**iterator, point); hit != nullptr) return hit;
  }
  if (content_ == nullptr) return nullptr;
  return hit_test_subtree(*content_, point);
}

auto UiRoot::hit_test_pointer_move(math::Point point) -> Element* {
  // 与 `hit_test` 同构，只在**浮层那一层**换成 `hit_test_pointer_move`：
  // 浮层内容自身的命中不变（子树递归仍用普通命中），只有“宿主矩形算不算命中”
  // 这一条判据按事件类型区分。见 `Element::hit_test_pointer_move` 的说明。
  for (auto iterator = overlays_.rbegin(); iterator != overlays_.rend(); ++iterator) {
    Element& overlay = **iterator;
    if (!overlay.visible() || !overlay.intercepts_input()) continue;
    if (!overlay.hit_test_pointer_move(point)) continue;
    if (Element* hit = hit_test_subtree(overlay, point); hit != nullptr) return hit;
  }
  if (content_ == nullptr) return nullptr;
  return hit_test_subtree(*content_, point);
}

auto UiRoot::hit_test_subtree(Element& element, math::Point point) -> Element* {
  if (!element.visible() || !element.intercepts_input()) return nullptr;
  // **动画平移要反算进命中坐标**（与绘制同源）：元素在画面上被偏移了
  // `animation_translate()`，它的可点区域也跟着走——不补偿就是“看着在那里、点不到”。
  // 坐标只在**本元素这一层**反算，下钻时传的是已补偿的坐标，
  // 于是每一层各管自己那一段平移（与绘制时嵌套 `TranslatedSurface` 同构）。
  if (element.animation_translate().x != 0.0f || element.animation_translate().y != 0.0f) {
    point = math::Point{point.x - element.animation_translate().x,
                        point.y - element.animation_translate().y};
  }
  // **裁剪器件的命中也要裁**：`clip_children` 为真的元素（`ScrollView` 的内层、
  // `CodeEditor` 等）把子元素画到自己的矩形外——那些像素根本不存在，自然不可点。
  //
  // 反例（实测，gbcode 的终端滚回）：滚动后滚回 `Text` 的 bounds 是
  // `y=-119.3 / height=851.3`（内容远高于视口、被排到负坐标），而它的祖先链上
  // 只有绘制裁剪——于是**点标题栏/菜单栏**时命中的是这个看不见的 `#terminal-output`。
  // 用户感受：“顶部那条点不动了、菜单打不开”。
  //
  // 这里逐层收紧：子元素先要落在当前元素的矩形内（`clip_children` 时），递归下钻时
  // 矩形自然逐层收窄——与绘制时逐层 `push_clip_rounded_rect` 同口径（只差圆角：
  // 命中用包围矩形，比像素级圆角宽松一点点，与系统控件的命中语义一致）。
  const bool clip = element.style().clip_children;
  if (clip && !element.bounds().contains(point)) return nullptr;
  // **子元素与自身的命中优先级可以倒置**（2026-10-18）。
  //
  // 默认语义是“子元素优先”（下面的循环先递归、最后才问自己）——那对绝大多数
  // 容器是对的。但存在一类控件，它自己拥有一个**与子元素几何重叠**的交互区：
  // `SplitView` 的分隔手柄就是（贴边重叠，两侧各张开半个手柄，否则会留一条
  // 露出页面底色的缝）。这种重叠区如果仍按“子元素优先”，手柄永远收不到
  // MouseDown——拖拽直接失效（实测：侧栏完全拖不动）。
  //
  // 所以给出一个显式钩子：`claims_hit_before_children(point)` 返回 true 的元素
  // 在递归子元素**之前**先拿命中。默认 false，行为与既有一致。
  if (element.claims_hit_before_children(point) && element.hit_test(point)) return &element;
  const auto children = element.children();
  for (auto iterator = children.rbegin(); iterator != children.rend(); ++iterator) {
    if (*iterator == nullptr || !(*iterator)->visible()) continue;
    if (Element* hit = hit_test_subtree(**iterator, point); hit != nullptr) return hit;
  }
  return element.hit_test(point) ? &element : nullptr;
}

auto UiRoot::register_shortcut(const std::string& key, Shortcut mods,
                               std::function<bool()> handler) -> bool {
  if (key.empty() || !handler) return false;
  std::string normalized(key);
  std::ranges::transform(normalized, normalized.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  for (auto iterator = shortcuts_.rbegin(); iterator != shortcuts_.rend(); ++iterator) {
    if (iterator->first == normalized &&
        iterator->second.mods.ctrl == mods.ctrl && iterator->second.mods.shift == mods.shift &&
        iterator->second.mods.alt == mods.alt && iterator->second.mods.meta == mods.meta) {
      iterator->second.handler = std::move(handler);  // 同键位重复注册：覆盖（不叠加）
      return true;
    }
  }
  shortcuts_.emplace_back(std::move(normalized), ShortcutEntry{mods, std::move(handler)});
  return true;
}

void UiRoot::unregister_shortcut(const std::string& key, Shortcut mods) {
  std::string normalized(key);
  std::ranges::transform(normalized, normalized.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  std::erase_if(shortcuts_, [&](const auto& entry) {
    return entry.first == normalized &&
           entry.second.mods.ctrl == mods.ctrl && entry.second.mods.shift == mods.shift &&
           entry.second.mods.alt == mods.alt && entry.second.mods.meta == mods.meta;
  });
}

auto UiRoot::shortcuts() const -> std::vector<ShortcutInfo> {
  // 值快照（只读枚举面）：见 ui_root.hpp 的 ShortcutInfo 说明。
  //
  // 为何不返回 span/引用：①枚举面不得交出可变视图（硬约束：只读不可变）；
  // ②注册表随时可能被 register/unregister 改动，调用方拿着引用就是悬垂窗口。
  // 快照的成本是一次 vector 拷贝（帮助卡只在开卡/对账时调，非热路径）。
  std::vector<ShortcutInfo> out;
  out.reserve(shortcuts_.size());
  for (const auto& entry : shortcuts_) {
    // 存偅形状是 pair<string, ShortcutEntry>（first=登记名）；快照里把
    // Shortcut 的 key 字段同步为登记名（mods.key 原本就存注册时传的值，
    // 与登记名同源——但历史注册点存在两者不同字的写法，如 gbcode 的
    // "alt-up"（登记名）vs "ArrowUp"（mods.key）：枚举面以登记名为准，
    // 它才是派发比对真正用的那个）。
    ShortcutInfo info;
    info.name = entry.first;
    info.mods = entry.second.mods;
    info.mods.key = entry.first;
    out.push_back(std::move(info));
  }
  return out;
}

auto UiRoot::dispatch_to(Element& element, Event& event) -> bool {
  const RenderContext context = render_context();
  bool handled = false;
  // ⚠ **冒泡的下一跳必须在回调之前取好**。
  //
  // 为何（实测代价，2026-11-05）：点击回调里改 `State` 会标脏重组，
  // 而声明式重组**销毁重建**元素。原先写成
  //   `for (…; current = current->parent())`
  // 即“递增表达式在 `on_event` 之后求值”——那时 `current` 可能已经被销毁，
  // `current->parent()` 就是 use-after-free。
  // 症状：点变更项的“暂存”钮后程序**崩溃**（headless 下有时期幸不崩，
  // 真实鼠标路径下稳崩）；不崩时表现为“点了一下但什么也没发生”——
  // 因为崩在生产环境之前已经把冒泡链走坏了。
  Element* current = &element;
  while (current != nullptr) {
    // 下一跳先算：哪怕回调销毁本元素，这个指针也已经拿到手。
    Element* next = current->parent();
    const bool self_handled = current->on_event(context, event);
    if (self_handled) {
      handled = true;
      break;
    }
    // 行为注入的 handler 在**组件自身未消费之后**给机会（免子类化的小交互）。
    // 放在这一层而不是让每个组件覆写自己调：覆写点有二十多个，漏一个就是
    // “设了处理器、无报错、无效果”的静默失效（实测：`Input` 的 ↑↓ 历史就是这样丢的）。
    if (current->invoke_event_handler(event)) {
      handled = true;
      break;
    }
    current = next;
  }
  // 脚本桥：在**元素自身处理之后**通知观察者（各分支都经此函数）。
  //
  // 顺序很关键：若在 C++ 处理**之前**通知，脚本写入会被随后的 C++ 处理器覆盖，
  // 表现为"用 JS 改了界面却没生效"（实测踩过：语言标签点击后状态栏仍是 C++ 写的文案）。
  // 放在之后 = 脚本看到的是处理后的状态，且它的写入是最终态。
  //
  // ⚠ **回调可能把 `element` 自己销毁掉**（改 State → 标脏 → 声明式重组）。
  // 所以先确认它还在树上；不在就**跳过观察者**——
  // “已触发重组”本身就是脚本能观察到的事件，比 use-after-free 好得多。
  if (event_observer_ && is_alive(element)) event_observer_(event, element);
  return handled;
}

/// `node` 是否仍在本 root 的内容树/浮层里（悬垂安全阀）。
///
/// 为何需要：事件回调里改 State 会触发声明式重组，**旧元素被销毁重建**，
/// 而观察者拿的是 `Element&`——直接传就是 use-after-free。
auto UiRoot::is_alive(const Element& node) const -> bool {
  // 递归下降找指针相等。用显式函数对象而不是 `auto` lambda：
  // 递归 lambda 对自身调用时，`auto` 返回值还没推导完（编译报
  // "use of 'walk' before deduction of 'auto'"）。
  struct Finder {
    const Element* needle;
    auto operator()(const Element* current) const -> bool {
      if (current == nullptr) return false;
      if (current == needle) return true;
      for (const auto& child : current->children()) {
        if ((*this)(child.get())) return true;
      }
      return false;
    }
  };
  const Finder find{&node};
  if (find(content_.get())) return true;
  for (const auto& overlay : overlays_) {
    if (find(overlay.get())) return true;
  }
  return false;
}

  void UiRoot::clear_hover() {
    update_hover(nullptr);
  }

void UiRoot::send_hover_chain_events(const std::vector<Element*>& leaving,
                                     const std::vector<Element*>& entering) {
  // 直达、不冒泡：`dispatch_to` 会沿 parent 链回溯——那会让祖先后代重复收
  // 到同一个离开/进入（链上每个元素都各自收一份，语义就是 DOM 的
  // mouseenter/mouseleave）。这里逐个直接调 `on_event`。
  //
  // 顺序：先全部离开、再全部进入（同一位置切换时视觉不叠加）。
  //
  // ⚠ mark_dirty 只给**有悬浮视觉反馈**的元素（同跟踪门控）：链上大多数是
  // 普通容器（Panel/布局壳），它们悬浮不变样，标脏纯属自费重绘——链上有根
  // 容器时 damage = 整窗口，增量重绘直接退化成每帧整帧（2026-10-29 实测踩过）。
  const auto visual = [](const Element* node) {
    return node->hover_effect().enabled || node->has_hover_callback();
  };
  // **直达、不冒泡，但观察者照通知**：链上每个元素恰好收一份（DOM 的
  // mouseenter/mouseleave 语义）。`dispatch_to` 会沿 parent 回溯——链上祖先
  // 也在收各自的份，回溯就是重复通知（实测 CountingPanel 出窗收到两次
  // HoverOut）。所以这里直接调 `on_event`，另把事件观察者（脚本桥/状态栏/
  // 埋点）挂在同一条出口——可见性与既有路径一致，又不冒泡。
  const auto deliver = [this](Element& node, Event& event) {
    const RenderContext context = render_context();
    (void)node.on_event(context, event);
    if (event_observer_) event_observer_(event, node);
  };
  Event out;
  out.kind = EventKind::HoverOut;
  for (Element* node : leaving) {
    if (node == nullptr) continue;
    node->set_hovered(false);
    node->notify_hover(false);
    deliver(*node, out);
    if (visual(node)) node->mark_dirty();
  }
  Event in;
  in.kind = EventKind::HoverIn;
  for (Element* node : entering) {
    if (node == nullptr) continue;
    deliver(*node, in);
    node->notify_hover(true);
    node->set_hovered(true);
    if (visual(node)) node->mark_dirty();
  }
}

  void UiRoot::update_hover(Element* target) {
  // ── 悬浮链分发（通知面，2026-11-02）──
  //
  // 对「离开旧链/进入新链」的元素逐一发 HoverOut/HoverIn，**直达不冒泡**。
  // 这是悬浮态的**真值源**：自持位置悬浮的组件（MenuBar 标题、TitleBar 按钮、
  // Table 行……）链上没有任何被跟踪元素，离开通知只发给被跟踪者的话，
  // 它们永远收不到——高亮残留（gbcode 菜单栏实测：指针移进编辑器/出窗，
  // 标题高亮冻结）。链模型下通知与视觉跟踪解耦：通知面看链，重绘账看门控。
  //
  // ⚠ 即使 `hovered_ == target`（视觉跟踪没变）链也可能变：从 MenuBar 标题
  // （无视觉反馈，不在跟踪集）移到 Table 行（也不在）——两个都不是 hovered_，
  // 但各自都该收到离开/进入。所以链分发在 `hovered_ == target` 早退**之前**。
  {
    std::vector<Element*> next_chain;
    for (Element* node = target; node != nullptr; node = node->parent()) {
      next_chain.push_back(node);
    }
    // 旧链里的元素可能已被重建（声明式每帧重组）——先清理悬垂指针再比较。
    prune_stale_pointers();
    std::vector<Element*> leaving;
    for (Element* node : hover_chain_) {
      if (std::find(next_chain.begin(), next_chain.end(), node) == next_chain.end()) {
        leaving.push_back(node);
      }
    }
    std::vector<Element*> entering;
    for (Element* node : next_chain) {
      if (std::find(hover_chain_.begin(), hover_chain_.end(), node) == hover_chain_.end()) {
        entering.push_back(node);
      }
    }
    hover_chain_ = std::move(next_chain);
    send_hover_chain_events(leaving, entering);
  }
  // ⚠ **失联/回来的判定必须在提前返回之前**：
  //
  // `hovered_ == target` 时下面会提前 return，于是 `set_hint_target` 不调——
  // 而指针“冲出控件再回到同一点”恰恰是同一 target。若只在 `set_hint_target`
  // 里清 `hint_lost_ns_`，冲出去的记时就永远消不掉，累积到宽限期把气泡收掉
  //（实测：抖动 3 次×70ms 后气泡消失，而每次都在宽限内）。
  //
  // 判据用**沿父链找到的 owner 是否仍是当前目标**（而不是 target 非空）：
  // 指针落在无 hint 的兄弟元素上时 target 非空、但 owner 为 null——那也是离开。
  {
    Element* owner = nullptr;
    for (Element* node = target; node != nullptr; node = node->parent()) {
      if (!node->hint().empty()) {
        owner = node;
        break;
      }
    }
    // 比较用 **id** 而不是指针：声明式每帧重组会重建元素，指针换了个实例
    // 但“还是同一个控件”（id 相同）——那种情况下指针比较会认不出来，
    // 失联计时就消不掉。
    if (owner != nullptr && !hint_target_id_.empty() && owner->id() == hint_target_id_) {
      hint_lost_ns_ = 0;
    }
  }
  if (hovered_ == target) return;
  prune_stale_pointers();  // `hovered_` 可能已悬垂（子树被重建）
  // ⚠ **无视觉反馈的命中不跟踪**（2026-10-29 修"鼠标一动 CPU 拉满"）：
  //
  // 普通容器（Panel/Column/布局壳/CodeEditor 容器层）命中时既不显示 hover 视觉
  //（`hover_effect_` 全 false）也没有回调——把它们的切换记进 `hovered_` 并标脏，
  // 纯属给每次都掠过它们的鼠标付出大块重绘。实测两例：鼠标扫过 activity-bar
  // 按钮间隙命中 690 高的列容器（damage=整列）；鼠标进编辑器命中带 hint 的
  // 容器层（沿父链有 hint 曾被放行）→ 每帧 mark_dirty 整个编辑器（1211×540，
  // 占视口 58% → 恒整帧 + 整窗上屏，WARP 下 382% 单核）。
  //
  // **门控只看视觉**：`hover_effect().enabled || has_hover_callback()`。
  // hint 不算视觉反馈——气泡是独立 overlay（hint 机制自己驱动重绘），
  // 因此这里照样把 hint 目标交给 `set_hint_target`（计时/弹出不受影响），
  // 但 hovered_ 不跟踪、不标脏。
  {
    const bool has_feedback =
        target != nullptr &&
        (target->hover_effect().enabled || target->has_hover_callback());
    if (!has_feedback) {
      // hint 归 hint：无视觉反馈的目标仍可能是某个 hint owner 的命中点
      //（沿父链），计时照常交给 hint 机制；没有 owner 就清空目标。
      Element* hint_owner = nullptr;
      for (Element* node = target; node != nullptr; node = node->parent()) {
        if (!node->hint().empty()) {
          hint_owner = node;
          break;
        }
      }
      set_hint_target(hint_owner);
      // 清掉旧的（它可能带特效，离开要收）。悬浮通知（HoverOut 事件/回调/
      // set_hovered）已由链分发统一发出（见函数头），这里只管重绘账：
      //
      // ⚠ **必须标脏**：`set_hovered(false)` 只改标志，视觉过渡（`hover_t_`）是在
      // `paint` 里推进的。鼠标停在无反馈容器上不动时**不会再有帧**，不标脏的话
      // 旧控件就停在悬浮外观上——就是本文件末尾警告的“卡住的悬浮高亮 / 侧栏出现
      // 两个选中项”。旧目标若还在过渡中，它的 `record_damage` 也靠下一帧才能发生，
      // 同样需要这里先把帧拉起来。
      if (hovered_ != nullptr) {
        hovered_->mark_dirty();
        hovered_ = nullptr;
        ++version_;
      }
      return;
    }
  }
  // 悬停对象变了 → 提示重新计时（见 `update_hint`）。
  set_hint_target(target);
  const RenderContext context = render_context();
  Element* const previous = hovered_;   // 旧目标：尾部要给它标脏（见那里的说明）
  hovered_ = target;
  // 悬浮通知（事件/回调/set_hovered）已由链分发统一发出，这里只管重绘账
  //（新旧目标都要标脏——漏掉旧目标会留下"卡住的悬浮高亮"，实测踩过）。
  //
  // 只标**元素本身**：`mark_dirty()` 内部会把脏标记冒泡到全部祖先；
  // 逐个链上调用会把**根元素**也记进损坏区——根=整窗口，增量重绘直接
  // 退化成每帧整帧（实测踩过：悬停一次，全帧重画）。
  if (previous != nullptr) previous->mark_dirty();
  if (target != nullptr) target->mark_dirty();
  ++version_;
  (void)context;
}

// ════════════════════════════════════════════════════════════════════════════
// 悬停提示（共享气泡）
// ════════════════════════════════════════════════════════════════════════════
//
// 设计要点（为何这样做）：
//
// · **一个共享气泡**，而不是每个元素一个：悬停的对象每次至多一个，而界面里有
//   几百个图标按钮。每个元素自建一个 `Tooltip` 子元素 = 几百个隐藏元素参与
//   测量/遍历/对账（内存与帧时间都白付）。共享气泡只多一个元素，且只在需要时
//   插进叠加层。
// · **延时是必需的**（默认 450ms）：“鼠标扫过一排按钮”时立刻弹会闪出一串气泡——
//   那是干扰而不是提示。
// · **提示挂在叠加层**：它是“浮在最上”的东西，挂进内容树会被父容器的裁剪/滚动
//   切掉（实测：侧栏里的气泡被裁到只剩半行）。
// · **属于哪个元素**：从悬停元素沿父链向上找第一个 `hint()` 非空的——这样
//   点侧栏一行、点行里的图标、点行里的文本，三者得到同一个提示（与 Web 的
//   `title` 冒泡语义一致）；否则调用方得在每一层都写一遍。

auto UiRoot::live_hint_target() -> Element* {
  // 没存 id = 没有目标
  if (hint_target_id_.empty()) return nullptr;
  // 原生指针仍在树上且 hint 没变 → 直接用（不走 id 查询，省一次遍历）
  //
  // ⚠ 这个“快路径”必须先证明指针**没悬垂**才能解引用。
  // 调用点（`update_hint`）在 `prune_stale_pointers()` **之前**调本函数，
  // 而声明式界面每帧重组会 `clear_children()` 销毁元素——此时
  // `hint_target_->hint()` 就是 use-after-free（实测 ASan 报在地址 828 行）。
  // 判据就是 `prune_stale_pointers` 里那个 `on_tree`：只做指针相等比较，
  // 结果缓存为成员 `hint_target_on_tree_`，避免每次悬停快路径都全树遍历。
  if (hint_target_ != nullptr && hint_target_on_tree_ && !hint_target_->hint().empty() &&
      hint_target_->id() == hint_target_id_) {
    return hint_target_;
  }
  hint_target_on_tree_ = false;
  // 声明式重建：按 id 重新找。
  //
  // ⚠ 找到了也要**校验 hint 非空**：重组初期新实例可能还没调到 `set_hint`，
  // 拿一个“空 hint 的新实例”当目标会让下游 `text.empty()` 分支直接 hide，
  // 把计时清零（实测：`bail_start` 上千次、气泡永不出现，而 `bail_live` 为 0
  // ——因为 id 确实找得到，只是那个实例还没配好 hint）。
  if (Element* found = find(hint_target_id_); found != nullptr && !found->hint().empty()) {
    return found;
  }
  return nullptr;
}

void UiRoot::set_hint_target(Element* target) {
  ++g_hint_target_calls;
  Element* owner = nullptr;
  for (Element* node = target; node != nullptr; node = node->parent()) {
    if (!node->hint().empty()) {
      owner = node;
      break;
    }
  }
  // ⚠ **鼠标抖动不能影响提示**（云桌面场景实测：指针会在控件边缘/间隙里 1~2px 抖动）：
  //
  // `set_hint_target` 收到的是**悬停到的那个最内层元素**。抖动会导致两种误判：
  //   ① 指针落进控件间隙（`owner == nullptr`）——旧实现直接 hide，气泡闪一下就没；
  //   ② 抖出控件再回来——如果重置计时，提示永远攒不够。
  //
  // 对策（两道宽限，两者都用单调钟，不依赖帧）：
  //   · **去隐藏**：`owner == nullptr` 时**这里什么都不做**——收起由 `update_hint`
  //      逐帧按目标的 `hovered()` 判定（见那里：云桌面会持续重发 mouse move，
  //      用命中结果判“离开”会误收）。
  //   · **保计时**：未显示时保留目标与起点，不重启计时。
  //
  // 真移到另一个控件时 owner 会变成那个新控件，走重置——那才是“换了目标”。
  if (owner == nullptr) {
    ++g_hint_target_null;
    return;
  }
  hint_lost_ns_ = 0;   // 回到控件上：取消宽限
  // 比较用 **id**：声明式每帧重组会重建元素，`owner` 与 `hint_target_` 可能
  // 是不同实例但属于**同一个控件**——指针比较会把它当成“换了目标”而重置计时，
  // 于是计时永远攒不够（实测：`changed` 不断增长而 `start_ns` 总是 0）。
  // id 为空（未命名控件）时退回指针比较。
  const std::string& owner_id = owner->id();
  const bool same_owner =
      !owner_id.empty() ? owner_id == hint_target_id_ : owner == hint_target_;
  if (same_owner) {
    hint_target_ = owner;   // 跟上新实例（但计时不动）
    hint_target_on_tree_ = true;   // `owner` 刚从悬停链上来，本帧一定在树上
    return;
  }
  ++g_hint_target_changed;
  hide_hint();   // 新目标先收掉上一个的气泡（否则会挂在错误的位置上）
  hint_target_ = owner;
  hint_target_on_tree_ = true;
  hint_target_id_ = owner->id();   // 声明式重建后靠 id 重新定位（指针会悬垂）
  hint_elapsed_ms_ = 0.0;
  // 起点用**单调钟**（`st::time::now_ns`）而不是 `time_seconds_`
  //
  // `time_seconds_` 是上一帧帧首写入的，事件分发期读到的是旧值；拿它做起点会让
  // 已悬停时长偏大（实测 816ms，延时被整帧跳过）。单调钟在事件期就是“现在”。
  hint_start_ns_ = st::time::now_ns();
  hint_base_pending_ = false;
}

void UiRoot::update_hint(double delta_ms) {
  // ⚠ 判据用 **id**，不是指针：`prune_stale_pointers()` 会在目标悬垂时把
  // `hint_target_` 清成 nullptr，而声明式界面**每帧重组都会重建元素**。
  // 若这里再拿指针判“没目标”，就再也走不到下面的按 id 重新定位——
  // 一次 prune 之后计时永久停在 0（实测：`bail_start` 上百次、气泡永不出现，
  // 而 `changed` 只有 1）。
  if (hint_target_id_.empty() && hint_target_ == nullptr) {
    return;
  }
  ++g_hint_update_calls;
  g_hint_last_delta = delta_ms;
  // **声明式重建后指针会悬垂**：按 id 重新定位。
  //
  // 必须在 `prune_stale_pointers()` **之前**做：prune 会把不在树上的
  // `hint_target_` 清成 nullptr（连同计时），而声明式界面**每帧重组都会重建元素**，
  // 于是每帧都被当成“目标没了”——计时永远是 0（实测 `bail_start` 几百次）。
  if (Element* live = live_hint_target(); live != nullptr) {
    hint_target_ = live;
    hint_target_on_tree_ = true;   // `live` 经 `find()` / 悬停链来，一定在树上
  } else if (find(hint_target_id_) != nullptr) {
    // **元素还在，但 hint 还是空**（声明式重组尚未调到 `set_hint`）：
    // 这一帧跳过，保留目标与计时——不能当成“目标没了”把状态清掉。
    ++g_hint_bail_live;
    return;
  } else {
    ++g_hint_bail_gone;
    hint_target_ = nullptr;
    hint_target_on_tree_ = false;
    hint_target_id_.clear();
    hide_hint();
    return;
  }
  prune_stale_pointers();
  // 气泡已显示时，**逐帧检查失联宽限**：判据用**目标元素自己的 `hovered()`**，
  // 而不是指针命中了什么。
  //
  // 为何不用命中：云桌面/远程桌面会**持续重发 mouse move**（哪怕指针没动），
  // 而重发的位置极易落在控件边缘外/兄弟节点上 → `owner` 频繁变 null，
  // 失联计时累积到宽限就把气泡收掉（实测：静止悬停 700ms 后气泡自己没了，
  // `set_hint_target` 里 null 分支命中 22 次）。
  //
  // `hovered()` 是元素自己的状态：指针在控件内它就一直为真，与“这帧的命中
  // 结果是谁”无关——正好抹平抖动的干扰。
  if (hint_visible_) {
    // 收起判据：**当前悬停元素（`hovered_`）是否仍属于目标控件**（沿父链比 id）。
    //
    // 不能看 `hint_target_->hovered()`：声明式重建后 `hint_target_` 是**新实例**。
    //
    // ⚠ 云桌面下 `hovered_` 本身就不可靠：系统会持续回传**真实指针位置**
    //（往往不在刚 hover 的控件上），于是 `hovered` 很快变 false。
    // 实测：脚本发完 move 后 100ms 内按钮的 `hovered` 就回落到 false、
    // `hover_progress` 归 0。若据此收起，气泡在云桌面上“一闪就没”。
    //
    // 因此：**气泡显示后 `kHintMinVisibleMs` 内不因悬停变化而收**（粘滞期）。
    // 过了粘滞期再按“持续离开 `kHintLeaveGraceMs`”收——两者都用单调钟。
    const double shown_ms =
        static_cast<double>(st::time::now_ns() - hint_shown_ns_) / 1e6;
    if (shown_ms >= kHintMinVisibleMs) {
      bool still_inside = false;
      for (Element* node = hovered_; node != nullptr; node = node->parent()) {
        if (!hint_target_id_.empty() ? node->id() == hint_target_id_
                                      : node == hint_target_) {
          still_inside = true;
          break;
        }
      }
      if (still_inside) {
        hint_lost_ns_ = 0;
      } else if (hint_lost_ns_ <= 0) {
        hint_lost_ns_ = st::time::now_ns();
      } else {
        const double lost_ms = static_cast<double>(st::time::now_ns() - hint_lost_ns_) / 1e6;
        if (lost_ms >= kHintLeaveGraceMs) {
          hide_hint();
          return;
        }
      }
    }
  }
  if (!hint_visible_) {
    // ⚠ 用**时间戳差**而不是累加 `delta_ms`：
    //
    // 旧实现 `hint_elapsed_ms_ += delta_ms` 而 `delta_ms` 是“本帧与上帧的间隔”。
    // 丢帧/卡顿（如切主题、后台构建）时这个间隔会被夹小或跳变，累加值就不再等于
    // “真的悬停了多久”——实测同一按钮连续测三次得到 322 / 389 / 627ms 的漂移
    //（用户报“不稳定”）。
    //
    // 直接算 `(now - hint_start_ns_)`，**两边都用单调钟**，与帧率无关。
    // 这也顺带治好了“空闲不重绘→计时不走”（提示要么不出、要么碰巧有别的重绘才出）。
    if (hint_start_ns_ <= 0) {
      ++g_hint_bail_start;
      return;
    }
    const double held_ms =
        std::max(0.0, static_cast<double>(st::time::now_ns() - hint_start_ns_) / 1e6);
    hint_elapsed_ms_ = held_ms;
    if (held_ms < static_cast<double>(hint_delay_ms_)) return;
  }
  const std::string& text = hint_target_->hint();
  if (text.empty()) {
    hide_hint();
    return;
  }
  if (hint_bubble_raw_ == nullptr) {
    auto bubble = std::make_unique<Tooltip>();
    bubble->set_id("hint-bubble");
    bubble->set_focusable(false);   // 只看的：不参与 Tab 焦点环
    hint_bubble_raw_ = bubble.get();
    add_overlay(std::move(bubble), OverlayLayout::Stack);
  }
  // ⚠ **显示时要让元素真的可见**（与 `hide_hint` 里的 `set_visible(false)` 对）：
  // `Tooltip` 自己的命中测试看 `active_`，而控制通道 `find`/语义树看 `visible()`
  //——两者必须一起翻转，否则“弹着”与“收着”在自动化眼里没区别。
  hint_bubble_raw_->set_visible(true);
  Tooltip* bubble = dynamic_cast<Tooltip*>(hint_bubble_raw_);
  if (bubble == nullptr) return;
  bubble->set_text(text);
  bubble->set_target_rect(hint_target_->bounds());
  bubble->set_viewport(viewport_);   // 夹在窗口内（否则贴边控件的气泡会溢出）
  bubble->set_active(true);
  hint_text_cache_ = text;
  if (!hint_visible_) {
    hint_visible_ = true;
    hint_shown_ns_ = st::time::now_ns();   // 粘滞期的起点
    mark_dirty_all();
  }
}

void UiRoot::hide_hint() {
  hint_elapsed_ms_ = 0.0;
  hint_start_ns_ = 0;
  hint_lost_ns_ = 0;
  hint_shown_ns_ = 0;
  if (!hint_visible_) return;
  hint_visible_ = false;
  hint_text_cache_.clear();
  if (hint_bubble_raw_ != nullptr) {
    if (auto* bubble = dynamic_cast<Tooltip*>(hint_bubble_raw_); bubble != nullptr) {
      bubble->set_active(false);
    }
    // **也置不可见**：只清 `active_` 的话，气泡在树上依旧 `visible`，
    // `find #hint-bubble` 永远命中——“收没收起”变得不可断言。
    hint_bubble_raw_->set_visible(false);
  }
  mark_dirty_all();
}

auto UiRoot::dispatch_key_into(Element* root, Event& event) -> bool {
  // 顺序：**先问本元素自身 → 焦点所在的子元素链 → 其余子元素**。
  //
  // ① 先问本元素：方向键/Enter/Esc 在浮层里是**容器级语义**（命令面板的 ↑↓ 移高亮、
  //    菜单面板的 ↑↓ 选项），而焦点子元素（过滤输入框）会先把 ArrowDown 当
  //    “光标移动”吞掉——“面板的方向键导航永远不生效”就是这么来的。容器先拿，
  //    它不认（返回 false）才继续下沉。
  //
  // ② 焦点链必须排在其他子元素**之前**：早期实现只是**逆序问所有子元素**，
  //    于是“谁被最后声明”谁先抢键——浮层里带输入框时，尾部的「×」按钮
  //    （`Button` 对 Enter 会 `activate()`）把本该属于输入框的 Enter 吃掉了。
  //    实测（gbcode 的“转到行”浮层）：在行号输入框里敲 Enter，结果是**浮层被关掉**、
  //    `on_submit` 根本没跑；查找条（尾部也有「×」）同理。
  //    这不是某个组件的问题：浮层的按键必须先交给**焦点元素**。
  if (root == nullptr) return false;
  // **不可见子树不接键**：焦点元素随面板隐藏后（如收起的终端），它的 bounds
  // 还停在上一帧的位置——不拦的话，隐藏面板里的组件会继续吃键盘
  //（实测风险：收起终端后按快捷键，先被隐藏的 Terminal 翻成字节流）。
  if (!root->visible()) return false;
  const RenderContext context = render_context();
  if (root->on_event(context, event)) return true;
  if (focused_ != nullptr) {
    // 只在“焦点确实在这棵子树里”时才走链，否则会把键送给不相干的元素。
    for (Element* walk = focused_; walk != nullptr; walk = walk->parent()) {
      if (walk != root) continue;
      Event focused_event = event;   // 副本：消费后把 `handled` 回写给调用方
      if (dispatch_to(*focused_, focused_event)) {
        if (focused_event.handled) event.handled = true;
        return true;
      }
      break;
    }
  }
  for (std::size_t index = root->child_count(); index > 0; --index) {
    Element* child = root->child_at(index - 1);
    if (child == nullptr || !child->visible()) continue;
    if (dispatch_key_into(child, event)) return true;
  }
  return false;
}

auto UiRoot::coalesced_move_count() const noexcept -> std::size_t {
  return moves_.merged_count();
}

auto UiRoot::feed_pointer_move(Event& event) -> bool {
  // **由宿主在"知道帧边界"的地方调用**（见 `input_coalescer.hpp` 的说明）。
  //
  // 为何不在 `dispatch` 里自动合并：`dispatch` 的调用者有三类——真窗口帧循环、
  // 测试、控制通道脚本。后两者**期望"调一次就派发一次"**（它们没有帧的概念）。
  // 在 `dispatch` 里扣住会让 `root.dispatch(move)` 之后状态还没变，于是
  // `opened[0]` 那类断言直接越界崩溃（实测：整套单测在菜单用例处 0xC0000005）。
  // 所以合并是**宿主的显式选择**：调它 = "我现在在帧循环里"。
  if (event.kind != EventKind::MouseMove) return false;
  if (pressed_ != nullptr) {
    // 按下期间不合并：拖拽（画线、拖滑块）是连续几何，合并掉中间的会断笔。
    moves_.reset();
    return false;
  }
  moves_.feed(event.position, event.ctrl, event.shift, event.alt, event.meta);
  return true;   // 已收下：宿主不必再 dispatch 它
}

auto UiRoot::flush_coalesced_moves() -> std::size_t {
  const auto move = moves_.take();
  if (!move.has_value()) return 0;
  if (move->left && !move->moved() && move->merged == 0) {
    Event leave;
    leave.kind = EventKind::HoverOut;
    leave.position = move->latest;
    (void)dispatch(leave);
    return 0;
  }
  Event event;
  event.kind = EventKind::MouseMove;
  event.position = move->latest;
  event.ctrl = move->ctrl;
  event.shift = move->shift;
  event.alt = move->alt;
  event.meta = move->meta;
  (void)dispatch(event);
  return 1 + move->merged;
}

auto UiRoot::refresh_cursor(math::Point point) -> void {
  MouseCursor wanted = MouseCursor::Arrow;
  Element* hit = hit_test_pointer_move(point);
  // 沿 parent 链向上找第一个“有自己意见”的那层。
  for (Element* node = hit; node != nullptr; node = node->parent()) {
    const MouseCursor candidate = node->cursor_at(point);
    if (candidate != MouseCursor::Arrow) {
      wanted = candidate;
      break;
    }
  }
  // 没有命中任何元素（点在窗口空白处）时保持 Arrow——上面的初值就是它。
  apply_cursor(wanted);
}

void UiRoot::apply_cursor(MouseCursor wanted) {
  // 只在**变化时**才调后端（分离出本函数的理由：清理路径（WindowLeave/失活/
  // 浮层变化）也要复位光标，而它们没有“指针位置”可解析——直接给目标值）。
  if (wanted == cursor_) return;
  cursor_ = wanted;
  // 后端可能为空（测试里 UiRoot 单独使用）；空实现的后端在这里什么也不做。
  if (cursor_sink) cursor_sink(cursor_);
}

void UiRoot::publish_ime_caret() {
  if (!ime_caret_sink) return;
  // ⚠ **先用前校验焦点指针**（2026-12-21 实测崩溃：`gbcode` 里 Ctrl+G → 输入行号 →
  // Enter 后进程 0xC0000005 死掉，栈是 `publish_ime_caret` ← `layout`）。
  //
  // 为何需要：`focused_` 只在**派发开头**与**帧首**被 `prune_stale_pointers()` 校一次，
  // 而**一次派发内部**就可能发生子树的销毁重建（回车关闭浮层 → 浮层里的 `Input`
  // 被摘除；声明式重组更是一帧多次）。本函数在三个地方被调，其中两处正在这个窗口内：
  //   · `layout()` 末尾（几何变了就刷新锚点）；
  //   · `dispatch()` 末尾（键/文本/点击后上报插入点）。
  // 于是“刚被销毁的 `focused_`”被解引用——那是 use-after-free，且**只在
  // “按回车关浮层”这类组合下出现**，单测/截图都看不出。
  //
  // 代价：一次全树指针相等遍历（与 `layout` 里已有的两次几何签名遍历同量级）；
  // 换来的是本函数“任何时候调都安全”——它是三个调用点的共同入口，修在这里
  // 比要求每个调用点自己先 prune 更难漏。
  prune_stale_pointers();
  const math::Rect caret = focused_ != nullptr ? focused_->caret_rect() : math::Rect{};
  // —— 空矩形：本元素没有插入点 ⇒ 什么都不发 ——
  //
  // 为何这条是「首次输入候选窗没对准」的直接根因（2026-11-28 真窗口实测日志）：
  // 首次聚焦发生在首次布局**之后**还可能正好撞上“光标几何尚未就绪”那几帧，
  // 旧实现把 `(0,0,0,0)` 当成一个位置送了出去：
  //
  //   [ime] set_caret x=0.0 y=0.0 w=0.0 h=0.0   ← 空矩形
  //   [ime] apply screen=(153,113) logical=(0.0,0.0)   ← 候选窗被钉到左上角
  //   [ime] SETCONTEXT caret=0.0,0.0            ← 输入法就用这个弹窗 = 错位
  //   ...
  //   [ime] set_caret x=38.0 y=1228.7           ← 真实值，但已经晚了
  //
  // 更阴的一步：`ime_caret_` 被写成空矩形，于是**稍后真正的值一旦也恰好是空**
  // 就被相等早退吞掉；而 `ime_caret_published_` 又被置真 ⇒ 首个有效值反而要靠
  // “矩形不同”才能挤出去（实测能出去，但只在缓存填上之后）。
  // 第二次输入之所以“对”：那时缓存已被首帧绘制填上。
  //
  // 语义：**空矩形 = “我这里没有插入点”**，不是“插入点在 (0,0)”。不能上报。
  // 保留“首次必下发”那条规则的意义：允许**第一个非空**矩形通过
  //（`ime_caret_` 初值也是空，单靠相等判定会把第一个非空值放过去——那是对的，
  //  但“第一个值就是空”时不能把它当成已发布）。
  if (caret.is_empty()) return;

  // 字符偏移也要一起跟上（输入法的 `dwCharPos`）：它在矩形不变时也会变
  //（纯在行内左右移动光标，矩形宽/高可能相同而位置微变；反之同行内
  // 插入中文与英文时 rect 可能一样但字符序号不同）。纳入相等早退的判据。
  const std::size_t char_offset = focused_->caret_char_offset();

  // 首次（`ime_caret_` 还是初值空）必须下发；之后相等则早退。
  if (ime_caret_published_ && caret.x == ime_caret_.x && caret.y == ime_caret_.y &&
      caret.width == ime_caret_.width && caret.height == ime_caret_.height &&
      char_offset == ime_caret_char_offset_) {
    return;
  }
  ime_caret_published_ = true;
  ime_caret_ = caret;
  ime_caret_char_offset_ = char_offset;
  ime_caret_sink(caret, char_offset);
}

void UiRoot::revalidate_pointer_state() {
  // 指针不在窗口内：没有可信坐标，重算无意义（等后端的新 MouseMove 重建）。
  if (!has_pointer_) return;
  // 先跑布局：本函数常在“浮层刚弹/内容刚换”的同一帧被调，那时刻几何还是旧的——
  // 布局是幂等的（不脏直接返回），真有变更时它就是“把新几何算出来”的那一步。
  layout();
  // 与 MouseMove 分支同一条路径：命中 → 悬浮切换（含 HoverIn/Out 回调）→ 光标解析。
  Element* target = hit_test_pointer_move(last_pointer_);
  update_hover(target);
  refresh_cursor(last_pointer_);
}

auto UiRoot::dispatch(Event& event) -> bool {
  // 分发前先清悬垂指针：界面每帧都可能重建子树（列表刷新、页面替换），
  // 而焦点/悬停/按压指针可能正指着已被销毁的元素
  prune_stale_pointers();
  // 分发期间摘除的叠加层走**延迟析构**（见 `remove_overlay`）：
  // 分发栈里可能还持着该子树内元素的裸指针（`dispatch_to` 沿 parent 链回溯），
  // 立即释放就是 use-after-free。这里标记 + 分发结束后统一回收。
  dispatching_ = true;
  struct DispatchGuard {
    UiRoot& root;
    ~DispatchGuard() {
      root.dispatching_ = false;
      // 派发结束：重组裁掉的子树到这里才真正释放。
      // 放在 guard 里而不是函数末尾：派发函数有多条 `return` 路径
      //（分早期返回），写在末尾必漏——而漏的那条就是“墓场只进不出”（内存滞）
      // 或“不回收就一直挂着”。
      root.reap_decl_graveyard();
    }
  } guard{*this};
  layout();
  // 任何**非悬停类**输入都先把提示收起来：点击/按键/滚轮之后还挂着上次的提示，
  // 是“黏在屏幕上”的感觉。
  //
  // ⚠ **MouseMove 不能收**：云桌面/远程桌面会**持续重发 mouse move**（哪怕指针
  // 根本没动），若每条 move 都 hide，气泡刚显示就被下一条 move 收掉——
  // 现象是“悬停提示时有时无/根本不出”（实测：`null` 计数持续增长，
  // 本地鼠标复现不出来，因为本地不动就不发事件）。
  //
  // 鼠标离开的收起由 `update_hint` 的失联宽限负责（判据是 `hovered_`）。
  if (event.kind != EventKind::MouseMove) hide_hint();
  bool handled = false;

  switch (event.kind) {
    case EventKind::MouseMove: {
      // 拖拽归属：按下时锁定的元素在释放前持续接收 move（即使指针已拖出它）——
      // 否则 CodeEditor 拖选、ScrollBar 拖滑块一出边界就断（事件按命中转发，
      // 而拖拽语义属于"按下的那个元素"，与 Web/Qt 的隐式捕获一致）。
      if (pressed_ != nullptr) {
        // 拖拽中光标**锁住不动**：拉分隔线时指针很容易跑出那条 12px 的手柄，
        // 若每帧重新解析，光标会在 Resize 与 Arrow 之间抳动——用户正在拖的东西
        // 看起来“丢了”。这是原生拖拽的惯例（拖到哪都是拖拽光标）。
        //
        // 但**位置仍要记**：`last_pointer_` 是“指针现在在哪”的客观事实（与 hover/
        // 光标要不要锁无关）——MouseUp 的重算（见那处）靠它才能把悬浮落到**松手
        // 位置**上。不记的话重算会用拖拽前的旧位置（实测：拖到另一按钮上松手，
        // 悬浮仍留在拖拽起点）。hover/光标锁定的语义由“不走 update_hover/
        // refresh_cursor”保证，与记位置不冲突。
        last_pointer_ = event.position;
        has_pointer_ = true;
        handled = dispatch_to(*pressed_, event);
        break;
      }
      // 光标解析放在**命中之前**（它只看位置、不改任何状态，先算不影响派发）。
      last_pointer_ = event.position;   // 记住“指针现在在哪”：后续无需鼠标也能重算
      has_pointer_ = true;              // （窗口重新激活/浮层变化/拖拽结束时用）
      refresh_cursor(event.position);
      // 指针移动走**移动专用命中**：屏障类元素只拦点击、放行移动，
      // 否则宿主（菜单栏/工具栏）收不到 hover（实测：面板开着时菜单栏无法悬停切换）。
      Element* target = hit_test_pointer_move(event.position);
      update_hover(target);
      handled = dispatch_to(target != nullptr ? *target : *content_, event);
      break;
    }
    case EventKind::MouseDown: {
      Element* target = hit_test(event.position);
      if (target == nullptr) {
        // ⚠ **命中不到任何元素时不要动 `pressed_`**（把上一次的所有权留给 MouseUp）。
        //
        // 为何：指针按下在控件外、再移入后释放（或本帧布局还没完成导致命中
        // 未命中）时，若在这里清空 `pressed_`，**后续的 MouseMove 会丢掉拖拽
        // 归属**——旧实现只在这一支里赋值，而按下命中不到就不该改变已有状态。
        // 实测：滑块拖拽用例在一次 `MouseDown`（命中不到）之后，
        // 后续 `MouseMove` 全部失效（值停在 0.5 不动），看着像“滑块坏了”。
        //
        // 但**按放的归属要清**：否则上一次遗留的 `mouse_down_target_` 会被
        // 随后的 Click 拿去激活一个本次根本没按到的控件（不一致）。归零后 Click
        // 回到按位置命中——正是“在空白处按下”应有的语义。
        mouse_down_target_ = nullptr;
        break;
      }
      pressed_ = target;
      pressed_at_ = event.position;   // 拖动判定基准（见 Click 分支的兑底拦截）
      mouse_down_target_ = target;    // 本次按放的归属（Click 用它，见那条长注释）
      if (target->focusable() && focused_ != target) set_focus(target);
      // 鼠标按下**不给焦点环**（见 `focus_ring_visible()`）：点一下就在按钮上
      // 留一圈边框不是任何人要的，而且它会一直留着。键盘一按就回来
      //（Tab/任何 KeyDown），需要时仍能看到焦点在哪。
      set_focus_ring_visible(false);
      target->mark_dirty();
      // ⚠ `set_pressed(true)` 不能漏：组件的“按住拖动中”靠它判（滑块/滚动条/
      // 拖选都要），子元素自己的 `pressed_` 与 UiRoot 的 `pressed_`（指针归属）
      // 是**两个**东西。
      target->set_pressed(true);
      // ## 浮层“点外面关闭”这一手势要**整个吞掉**（2026-11-29 实测缺陷）
      //
      // 若本次按下命中的是**某个浮层自身**（= 弹窗的遮罩），那这次按放属于
      // “关闭面板”而不是“点面板后面那个控件”。而浮层的 `on_close` 会当场
      // `remove_overlay`（同步、就在下面的 `dispatch_to` 里），于是后续的
      // `MouseUp`/`Click` **已经找不到它**——会回落到下层的导航控件并 `activate()` 它
      // （实测：点外关闭顺手切了页）。
      //
      // ## ⚠ 判据必须在 `dispatch_to` **之前**求值（本轮实测踩到的坑）
      //
      // 我先把这段写在 `dispatch_to` 之后，结果永远不生效：`on_close` 在派发
      // **期间**就把浮层摘掉了，事后遍历 `overlays_` 已经是空的（日志证据：
      // `down target=dpi-popup overlay_count=0`——命中是浮层，但列表里已经没有它）。
      // 这类“先派发、后判据”的顺序错误不会报错，只会让修法静默无效。
      //
      // ## 为何只认“命中的就是浮层自身”，不认“在浮层子树里”
      //
      // 弹窗里的**按钮与滑杆**也在同一个子树里，按子树判会把正常选档的收尾一起吞掉
      // （实测：点 `1.25x` 只生效到 1.0、标题与按钮标签分叉）。真正的信号是：
      // 命中的就是那个拦截层本身。
      //
      // ## ⚠ 但“命中浮层自身”还不够，必须再加一条“**它真的关了**”（本轮实测踩到）
      //
      // `MenuPanel`（菜单面板）与 `Popover`（弹窗）都是“填满视口的拦截层”，也都
      // 命中自身——但**点它们的条目是正常交互**，条目激活后面板才关。若只按
      // “命中浮层自身”就吞掉 `MouseUp`/`Click`，菜单项的点击就永远不生效
      // （实测：`ST_CHECK_EQ(actions.size(), 1U)` 得 0，紧接着 `actions.front()`
      // 越界 —— 一个断言失败被下一个未定义行为掩成了 SIGSEGV）。
      //
      // 真正的区分是：**这一下按下是不是把那个浮层弄没了**。
      // 用“派发前后该浮层是否还在 `overlays_` 里”判（摘除是同步的，见上）。
      Element* pressed_overlay = nullptr;
      for (const auto& overlay : overlays_) {
        if (overlay.get() == target) {
          pressed_overlay = overlay.get();
          break;
        }
      }
      const bool pressed_on_overlay = pressed_overlay != nullptr;
      handled = dispatch_to(*target, event);
      // 派发后该浮层已不在列表里 ⇒ 这是一次“关闭手势”，收尾事件必须吐掉。
      // 否则（菜单项被点、面板仍在）就让它走正常路径。
      bool overlay_dismissed = false;
      if (pressed_on_overlay) {
        overlay_dismissed = true;
        for (const auto& overlay : overlays_) {
          if (overlay.get() == pressed_overlay) {
            overlay_dismissed = false;
            break;
          }
        }
      }
      press_consumed_by_overlay_ = pressed_on_overlay && handled && overlay_dismissed;
      break;
    }
    case EventKind::MouseUp: {
      // **“关闭浮层”那一手势的收尾**：直接吞掉（见 `press_consumed_by_overlay_` 的注释）。
      //
      // 不派发是有意的：这次按放已经在 `MouseDown` 时由浮层处理完了，收尾不应
      // 再落到任何其他控件上（那会变成“关个弹窗顺便点到了后面的东西”）。
      if (press_consumed_by_overlay_) {
        if (pressed_ != nullptr) {
          pressed_->set_pressed(false);
          pressed_->mark_dirty();
        }
        pressed_ = nullptr;
        handled = true;
        break;
      }
      // **拖拽归属（释放侧）**：按下时锁定的元素**先**收 MouseUp——
      // 拖出手柄/滑块后释放不再丢失（SplitView 拖分栏、ScrollBar 拖滑块同属此类；
      // 与上方 MouseMove 的 `pressed_` 分支同一契约：拖拽语义属于「按下的那个元素」）。
      // 它不处理时回落命中元素（普通点击的释放路径完全不变）。
      //
      // 释放时结算「本次按放是否拖动过」（见 Click 分支的兜底拦截）——
      // 放在这里而不是 Click 里读 `pressed_at_`：后端补发的 Click 到达时 `pressed_`
      // 已清空，而**只有 Click、没有 down/up**的派发（控制通道/测试常态）里
      // `pressed_at_` 是无效默认值，用它判会把普通点击也误判成拖动（实测踩到）。
      last_release_dragged_ =
          std::abs(event.position.x - pressed_at_.x) > kDragThreshold ||
          std::abs(event.position.y - pressed_at_.y) > kDragThreshold;
      Element* target = hit_test(event.position);
      Element* pressed = pressed_;
      if (pressed_ != nullptr) {
        pressed_->set_pressed(false);
        pressed_->mark_dirty();
      }
      pressed_ = nullptr;
      if (pressed != nullptr) {
        handled = dispatch_to(*pressed, event);
        if (!handled && target != nullptr && target != pressed) {
          handled = dispatch_to(*target, event);
        }
      } else {
        handled = target != nullptr && dispatch_to(*target, event);
      }
      // **松手后立即重算悬浮/光标**：拖拽期间 MouseMove 走 `pressed_` 锁定分支，
      // hover 与光标一直停在拖拽开始时的状态；拖拽往往伴随界面变化（面板尺寸变了、
      // 列表滚动过、拖出的元素自己消失了），不重算的话它们停在旧命中上。
      //（这里几何未变也能算——`layout()` 幂等；真正的重排在下帧帧首也无妨，
      // 那时 `pointer_state_dirty_` 还会再补一次。）
      revalidate_pointer_state();
      break;
    }
    case EventKind::Click:
    case EventKind::DoubleClick:
    case EventKind::TripleClick: {
      // “关闭浮层”那一手势的**最后一步**：同样吞掉，随后清标记（一次按放一个周期）。
      if (press_consumed_by_overlay_) {
        press_consumed_by_overlay_ = false;
        mouse_down_target_ = nullptr;
        handled = true;
        break;
      }
      // ## 目标 = **按下时锁定的那个元素**，而不是“按落点重新命中的那个”
      //
      // 真实缺陷（用户 2026-11-08）：“gallery 点最大化，DPI 从 1.5x 变 2x”。三件事叠起来：
      //   ① 后端在 `LBUTTONUP` 后**无条件补发一个 `Click`**（`platform_win32.cpp`）；
      //   ② 点最大化会**当场改变几何**（视口 2355 → 2560 逻辑，标题栏右端按钮整体右移，
      //      实测 `#dpi-toggle` 从 x=1988.6 到 x=2193.3）；
      //   ③ 旧写法在这里重新 `hit_test(event.position)`——同一个屏幕点在新布局里落到了
      //      **另一个控件**上，把它 `activate()` 了（那一点正好掉进“DPI 1.5x”按钮）。
      //   于是“点最大化”顺手把 DPI 切到 2.0（窗口宽度不同就差几十像素，所以时有时无）。
      //
      // 语义依据：一次按放是一个**手势**，归属在 MouseDown 那一刻就定了（与 `pressed_`
      // 的拖拽归属同一契约）；Up/Click 是它的收尾，不是新的一次命中。
      //
      // ⚠ **不能改成“Click 一律不激活”**：没有先导 down/up 的 Click（控制通道
      // `input.mouse{kind:"click"}`、单测夹具）本来就没有归属，必须回到按位置命中——
      // 那是协议语义（`tests/control_protocol_test.cpp` 覆盖），丢了就是“点了没反应”。
      Element* pressed = mouse_down_target_;
      mouse_down_target_ = nullptr;   // 一次性：下一次按放重新锁定
      // 拖动过的松手**不是点击**：这种按放回到老路径（按落点命中），不动本次按放的
      // 归属——拖动后激活“按下的那个元素”是错的（在按钮上按下、拖出窗外松手不该触发）。
      // （这道护栏原本挡在下面的兜底 activate() 上；目标改成“锁定的元素”后，
      // 组件自己消费 `Click` 就不再经过兜底了，所以必须提到选目标这一步。）
      const bool dragged = event.kind == EventKind::Click && last_release_dragged_;
      last_release_dragged_ = false;   // 一次性：下一次按放重新结算
      Element* target = (pressed != nullptr && !dragged) ? pressed : hit_test(event.position);
      if (pressed_ != nullptr) {
        pressed_->set_pressed(false);
        pressed_->mark_dirty();
      }
      pressed_ = nullptr;
      handled = target != nullptr && dispatch_to(*target, event);
      // 兜底激活：组件没自己消费 `Click` 时才由这里 `activate()`。
      //
      // 拖动过的松手**不走兜底**（Win32 在 `LBUTTONUP` 后无条件补发 `Click`）：
      // 「拖 SplitView 手柄松手」曾被当成激活 → `SplitView::activate()` 归位到
      // `default_ratio`，表现是面板拖完弹回一半（实测用户报的那个缺陷）。
      // 判据已在上面**选目标之前**算好（`dragged`，并且已消费复位）。
      if (!handled && !dragged && target != nullptr && event.kind == EventKind::Click) {
        target->activate();
        handled = true;
      }
      break;
    }
      case EventKind::Wheel: {
    Element* target = hit_test(event.position);
    handled = target != nullptr && dispatch_to(*target, event);
    break;
  }
  case EventKind::FileDrop: {
    // 拖放：按**松手那一点**命中，与它的祖先链逐级给机会。
    //
    // 为何不要求命中元素自己就接受（而是让冒泡去试祖先）：与点击同一姿态——
    // 用户把图拖到卡片里的**图片预览区**上，真正装处理器的是卡片外层；
    // 若只问命中元素，就得每个子元素都转一层（实测这个模式的组件总是漏几个）。
    //
    // 派发前把位置写进事件：`Element::on_event` 的默认实现会用它再核一次
    // 自身矩形，那段判断依赖的就是这个字段。
    Element* target = hit_test(event.position);
    handled = target != nullptr && dispatch_to(*target, event);
    break;
  }
    case EventKind::KeyDown: {
      // 键盘一到就恢复焦点环（见 `focus_ring_visible()`）：用键盘的人需要看到
      // 焦点在哪；用鼠标的人不该被一圈边框打扰。
      set_focus_ring_visible(true);
      // ① 全局快捷键**最先**：编辑器形态的 Ctrl+S/Ctrl+W 需要先于一切组件的落点
      //    （文本组件合法吞键时，快捷键仍是全局语义；handler 返回 false 则放弃下沉继续）。
      if (!shortcuts_.empty()) {
        std::string key(event.key);
        std::ranges::transform(key, key.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        for (auto iterator = shortcuts_.rbegin(); iterator != shortcuts_.rend(); ++iterator) {
          if (iterator->first != key) continue;
          const Shortcut& mods = iterator->second.mods;
          if (mods.ctrl != event.ctrl || mods.shift != event.shift || mods.alt != event.alt ||
              mods.meta != event.meta) {
            continue;
          }
          if (iterator->second.handler && iterator->second.handler()) {
            handled = true;
            break;
          }
        }
        if (handled) break;
      }
      // ② 模态语义：有叠加层（Dialog/Toast/下拉面板）时键盘事件先给最上层浮层——
      //    否则「Esc 关对话框」永远送不进去（焦点还在被遮住的内容元素上）。
      //    浮层不处理再回落焦点元素（浅层浮层如 Toast 不拦截正常输入）。
      //    不拦截命中的浮层（`intercepts_input()` 为假，如已隐藏的命令面板）跳过。
      //
      //    为什么是**递归下钻**而不是只问最上层：声明式浮层的根是一个铺满视口的
      //    宿主容器（它自己不会处理 Esc），真正认 Esc 的 `MenuPanel`/`CommandPalette`
      //    在其子树里。只问宿主 → 宿主返回 false → 整个浮层链被跳过，
      //    「Esc 关面板」永远失效（实测：菜单/命令面板都关不掉）。
      //    深度优先（后声明者优先）与命中测试同一序：最上面的浮层先拿。
      for (auto iterator = overlays_.rbegin(); iterator != overlays_.rend() && !handled; ++iterator) {
        Element* overlay = iterator->get();
        if (overlay == nullptr || !overlay->visible()) continue;
        if (!overlay->intercepts_input()) continue;
        handled = dispatch_key_into(overlay, event);
      }
      if (handled) break;
      // ③ 焦点元素优先处理（含冒泡）：组件对自己认识的键返回 true。
      if (focused_ != nullptr && dispatch_to(*focused_, event)) {
        handled = true;
        break;
      }
      // ④ Tab 焦点环**最后**：焦点元素未消费（如文本编辑器声明 Tab 自含、或无焦点）时，
      //    Tab 才作为全局焦点遍历语义生效；带 Shift 的 Tab 同样先给焦点元素机会
      //    （反向切标签等用户语义优先）。
      if (event.key == "Tab" && focused_ != nullptr) {
        focus_next(event.shift);
        handled = true;
      }
      break;
    }
    case EventKind::KeyUp:
    case EventKind::TextInput:
    case EventKind::ImeComposition: {
      set_focus_ring_visible(true);
      handled = focused_ != nullptr && dispatch_to(*focused_, event);
      break;
    }
    case EventKind::WindowLeave: {
      // **窗口级指针离开**（滑出客户区/窗口失活——非元素级事件，不派发给元素）。
      //
      // 三件事必须一次做全：
      // ① 清 hover：出窗后不再有 MouseMove，不清的话高亮与手型光标会卡在
      //    最后命中的元素上（HoverOut 照发给旧目标——它要收自己的悬浮视觉）；
      // ② 光标复位 Arrow：指针已不在我们的窗口里，语义光标失去意义；
      // ③ 丢掉合并器里挂着的移动：那些移动发生在出窗之前，若帧末照常 flush，
      //    会用旧位置重建 hover——把刚清掉的残留又带回来。
      //
      // 最后指针位置也一并失效（`has_pointer_` 置假）：指针在窗外，那个坐标
      // 不再代表“现在在哪”，重新激活时由后端合成的新 MouseMove 重新建立。
      moves_.reset();
      has_pointer_ = false;
      apply_cursor(MouseCursor::Arrow);
      update_hover(nullptr);
      handled = true;
      break;
    }
    case EventKind::FocusIn:
    case EventKind::FocusOut:
    case EventKind::HoverIn:
    case EventKind::HoverOut:
      handled = false;
      break;
  }
  if (handled) ++version_;
  // 键/文本/组合三类事件都可能挪动光标（方向键、组合串变长、点击定位）——
  // 一次派发结束后统一上报插入点：输入法候选窗跟着光标走靠的就是这一步。
  // 放在这里而不是每个分支里：分支已有七八个，逐个加必漏（而漏的那个分支
  // 就是“某种情况下候选窗跑到屏幕左上角”）。
  if (event.kind == EventKind::KeyDown || event.kind == EventKind::TextInput ||
      event.kind == EventKind::ImeComposition || event.kind == EventKind::MouseDown ||
      event.kind == EventKind::Click) {
    publish_ime_caret();
  }
  reap_overlays();
  return handled;
}

auto UiRoot::find(std::string_view id) -> Element* {
  // 叠加层（Dialog/Toast/Select 面板）与内容树同属语义面：按 id 定位必须两者都搜——
  // 只搜内容会让"打开的对话框/轻提示"从协议 `get/set/invoke` 里消失
  // （2026-09-30 审视发现：gallery 打开 Dialog 后 find/#demo-dialog 永远 not_found）。
  //
  // ⚠ 同 id 多实例时**优先可见者**（2026-10-13，gbcode 亲历）：「常驻+隐藏」的侧栏
  // 视图会让同一 id 有两份（一份可见、一份 0x0 的隐藏残留），盲取第一个意味着
  // `get`/按 id 点击命中哪份取决于声明顺序——自动化会点到隐藏那份且表现为
  // 「点了没反应」。两遍口径：可见实例优先；全部不可见时退回盲取第一个
  // （兼容「真隐藏但就是要读它属性」的场景）。
  Element* found_visible = nullptr;
  Element* found_any = nullptr;
  const auto walk = [&](auto&& self, Element& element) -> void {
    if (found_visible != nullptr) return;
    if (element.derived_id() == id) {
      if (element.visible()) {
        found_visible = &element;
        return;
      }
      if (found_any == nullptr) found_any = &element;
    }
    for (std::size_t index = 0; index < element.children().size(); ++index) {
      self(self, *element.child_at(index));
      if (found_visible != nullptr) return;
    }
  };
  const auto overlays_walk = [&] {
    for (auto& overlay : overlays_) {
      if (overlay == nullptr) continue;
      walk(walk, *overlay);
      if (found_visible != nullptr) return;
    }
  };
  if (content_ != nullptr) walk(walk, *content_);
  if (found_visible == nullptr) overlays_walk();
  return found_visible != nullptr ? found_visible : found_any;
}

auto UiRoot::query(const Selector& selector, std::size_t limit, std::size_t offset) -> std::vector<Element*> {
  // 同 find(id)：选择器也要覆盖叠加层，否则 `Dialog`/`Toast`/`Select 面板` 全部选不到。
  std::vector<Element*> matches;
  // 先跳过 offset 条再收集 limit 条：分页的一部分。早退条件因此要算上 offset。
  const std::size_t want = limit == 0 ? 0 : offset + limit;
  const auto walk = [&](auto&& self, Element& element) -> void {
    if (want != 0 && matches.size() >= want) return;
    if (selector.matches_with_ancestors(element)) matches.push_back(&element);
    for (std::size_t index = 0; index < element.children().size(); ++index) {
      self(self, *element.child_at(index));
      if (want != 0 && matches.size() >= want) return;
    }
  };
  if (content_ != nullptr) walk(walk, *content_);
  for (auto& overlay : overlays_) {
    if (overlay == nullptr) continue;
    walk(walk, *overlay);
  }
  if (offset == 0) return matches;
  if (offset >= matches.size()) return {};
  return {matches.begin() + static_cast<std::ptrdiff_t>(offset), matches.end()};
}

void UiRoot::prune_stale_pointers() {
  if (focused_ == nullptr && hovered_ == nullptr && pressed_ == nullptr &&
      mouse_down_target_ == nullptr && hint_target_ == nullptr &&
      hint_bubble_raw_ == nullptr && hover_chain_.empty()) {
    return;
  }
  // 只做指针相等比较：候选指针可能已指向销毁的元素，**绝不能解引用**
  const auto on_tree = [this](const Element* candidate) -> bool {
    if (candidate == nullptr) return false;
    const auto walk = [&candidate](auto&& self, const Element& node) -> bool {
      if (&node == candidate) return true;
      for (std::size_t index = 0; index < node.children().size(); ++index) {
        if (self(self, *node.child_at(index))) return true;
      }
      return false;
    };
    if (content_ != nullptr && walk(walk, *content_)) return true;
    for (const auto& overlay : overlays_) {
      if (overlay != nullptr && walk(walk, *overlay)) return true;
    }
    return false;
  };
  if (!on_tree(focused_)) focused_ = nullptr;
  if (!on_tree(hovered_)) hovered_ = nullptr;
  if (!on_tree(pressed_)) pressed_ = nullptr;
  // 按放归属同治：声明式重组会销毁重建元素（按下与补发的 Click 之间正好嵌着一次
  // 重组），悬垂的指针拿去 `dispatch_to` 就是 use-after-free。
  if (!on_tree(mouse_down_target_)) mouse_down_target_ = nullptr;
  // 悬浮链同治：链上的元素可能已被重建（声明式每帧重组），悬垂的不光不能
  // 解引用——还必须在下一次链比较前摘掉，否则新链里的同位新实例会被误判为
  // "新进入"（发重复 HoverIn）而旧实例的 HoverOut 永远发不出去。
  //
  // ⚠ 这里**不能**把“摘掉了”当成“结构变了”的信号：地址会被复用，
  // 新元素落在刚释放的地址上时 `on_tree` 会认为旧指针仍在树上，链长不变。
  // 结构变化走 `Element::notify_structure_changed` 主动上报（见
  // `UiRoot::host_structure_changed`），不在本函数里猜。
  std::erase_if(hover_chain_, [&on_tree](Element* node) { return !on_tree(node); });
  // 提示的两个观察者：目标（在内容树）与气泡（在叠加层——上面的 `on_tree`
  // 也遍历 `overlays_`，所以同一条判据能用）。气泡被外部摘掉（`clear_overlays`）
  // 之后不能继续用，否则下一帧 `set_active` 就是 use-after-free。
  //
  // 目标的结果**缓存成成员** `hint_target_on_tree_`：`live_hint_target()` 的快路径
  // （在 `update_hint` 里、**早于**本函数执行）必须能判断指针是否悬垂，而它自己
  // 不遍历树（那是每帧都付的成本）。本函数就是那唯一一次遍历。
  hint_target_on_tree_ = on_tree(hint_target_);
  if (!hint_target_on_tree_) {
    // 只清**指针**，保留 id 与计时：声明式重建后新实例可由 id 找回，
    // 而一旦把 id 也清了就永久失去目标；把计时也清了则每帧重组都会重新等延时
    //（实测：气泡一直不出来）。
    hint_target_ = nullptr;
  }
  if (!on_tree(hint_bubble_raw_)) hint_bubble_raw_ = nullptr;
}

auto UiRoot::focused() -> Element* {
  // 协议/脚本/动作层都靠这个访问器拿焦点元素——它们会**直接解引用**返回值，
  // 所以悬垂判断必须在这里做（不能指望调用方自己检查）
  prune_stale_pointers();
  return focused_;
}

auto UiRoot::set_focus(Element* element) -> bool {
  // 不可聚焦元素拒绝接受焦点（见头文件声明处）：`focusable()` 是「能否持有焦点」的
  // 契约，Tab 焦点环按它筛选——无条件赋值会产生「焦点在这、Tab 环里没它」的状态分裂。
  if (element != nullptr && !element->focusable()) return false;
  if (focused_ == element) return true;
  prune_stale_pointers();  // `focused_` 可能已悬垂：清掉再走 FocusOut 通告
  const RenderContext context = render_context();
  if (focused_ != nullptr) {
    focused_->set_focused(false);
    Event event;
    event.kind = EventKind::FocusOut;
    (void)dispatch_to(*focused_, event);
    focused_->mark_dirty();
  }
  focused_ = element;
  if (focused_ != nullptr) {
    focused_->set_focused(true);
    Event event;
    event.kind = EventKind::FocusIn;
    (void)dispatch_to(*focused_, event);
    focused_->mark_dirty();
  }
  // 焦点变更是状态变更源（"哪个元素被选中/可输入"是界面状态的一部分）：登记进变更清单。
  if (element != nullptr) note_changed(*element);
  ++version_;
  // 焦点换了 ⇒ 打字位置也换了：立刻把新插入点告诉后端，否则输入法候选窗
  // 还停在**上一个**输入框那里（切标签/点另一个输入框时最明显）。
  publish_ime_caret();
  (void)context;
  return true;
}

void UiRoot::collect_focus_order(Element& element, std::vector<Element*>& order) {
  if (!element.visible() || !element.enabled()) return;
  if (element.focusable()) order.push_back(&element);
  for (std::size_t index = 0; index < element.children().size(); ++index) {
    collect_focus_order(*element.child_at(index), order);
  }
}

void UiRoot::focus_next(bool backwards) {
  if (content_ == nullptr) return;
  std::vector<Element*> order;
  collect_focus_order(*content_, order);
  if (order.empty()) return;
  if (focused_ == nullptr) {
    set_focus(order.front());
    return;
  }
  const auto iterator = std::ranges::find(order, focused_);
  if (iterator == order.end()) {
    set_focus(order.front());
    return;
  }
  const auto index = static_cast<std::ptrdiff_t>(std::distance(order.begin(), iterator));
  const auto size = static_cast<std::ptrdiff_t>(order.size());
  const std::ptrdiff_t next = backwards ? (index - 1 + size) % size : (index + 1) % size;
  set_focus(order[static_cast<std::size_t>(next)]);
}

auto UiRoot::semantics(std::uint32_t max_depth) const -> SemanticsNode {
  SemanticsNode root;
  root.id = "root";
  root.type = "Root";
  root.role = Role::Panel;
  root.bounds = math::Rect{0.0f, 0.0f, viewport_.width, viewport_.height};
  root.flags = SemanticsFlags{};

  if (content_ != nullptr) {
    SemanticsNode node;
    content_->collect_semantics(node);
    root.children.push_back(std::move(node));
  }
  for (const auto& overlay : overlays_) {
    SemanticsNode node;
    overlay->collect_semantics(node);
    root.children.push_back(std::move(node));
  }

  if (max_depth > 0) {
    const auto prune = [](auto&& self, SemanticsNode& node, std::uint32_t depth,
                          std::uint32_t limit) -> void {
      if (depth + 1 >= limit) {
        node.children.clear();
        return;
      }
      for (auto& child : node.children) self(self, child, depth + 1, limit);
    };
    prune(prune, root, 0, max_depth);
  }
  return root;
}

auto UiRoot::visual_tree() const -> VisualNode {
  VisualNode root;
  root.id = "root";
  root.type = "Root";
  root.bounds = math::Rect{0.0f, 0.0f, viewport_.width, viewport_.height};
  root.fill = theme_.colors().bg.to_css();
  if (content_ != nullptr) {
    VisualNode node;
    node.depth = 1;
    content_->collect_visual(node);
    root.children.push_back(std::move(node));
  }
  for (const auto& overlay : overlays_) {
    VisualNode node;
    node.depth = 1;
    overlay->collect_visual(node);
    root.children.push_back(std::move(node));
  }
  return root;
}

void UiRoot::mark_dirty_all() {
  dirty_ = true;
  // 整树重排/主题切换等全局变化：整帧重绘（局部路径不适用）。
  pending_full_ = true;
  ++version_;
  // **必须走全全部子树**：内容树 **+ 每个覆盖层**（2026-10-18 修，
  // 用户报“Ctrl+P 面板配色不对”）。
  //
  // 旧实现只走了 `content_`。而 `layout()` 的进入条件是
  // “`dirty_` 或 `tree_layout_dirty()`”，且 `apply_theme_tree`
  // **只在 `layout()` 里**跑。于是只要内容树干净，切主题就会跳过整个 layout——
  // 覆盖层的 `apply_theme` 永远不执行，配色停在它第一次被排出来时那个主题上。
  // 实测症状：暗色界面里命令面板是白底（拿到的是浅色令牌），切到浅色反而变暗。
  // 这类“某个子树收不到主题”的缺陷在内容树里看不出来（内容树自己是对的）。
  const auto walk = [](auto&& self, Element& element) -> void {
    element.mark_layout_dirty();
    for (std::size_t index = 0; index < element.children().size(); ++index) {
      self(self, *element.child_at(index));
    }
  };
  if (content_ != nullptr) walk(walk, *content_);
  for (const auto& overlay : overlays_) {
    if (overlay != nullptr) walk(walk, *overlay);
  }
}

void UiRoot::note_changed(const Element& element) {
  if (changed_ids_.size() >= kMaxChangedIds) return;
  const ElementId id = element.derived_id();
  if (id.empty()) return;
  // 去重：同一元素在一帧内多次变化只报一次（"哪些元素变了"是集合语义，不是计数）
  if (std::ranges::find(changed_ids_, id) != changed_ids_.end()) return;
  changed_ids_.push_back(id);
  // 状态变更也是版本变更：`ui.changed` 事件与 `wait for=stable` 都靠版本号
  // 感知"界面变了"——只登记清单而不动版本，事件永远发不出去。
  ++version_;
}

auto UiRoot::take_changed_ids() -> std::vector<ElementId> {
  std::vector<ElementId> taken = std::move(changed_ids_);
  changed_ids_.clear();
  return taken;
}

void UiRoot::clear_dirty() noexcept {
  // 动画未结束就**保持脏**：元素在本次绘制里声明的"还在动"是下一帧的依据。
  // 清掉它会让动画停在第一帧；而每帧重新声明，所以动画结束后重绘会自然停下。
  //
  // `animation_pending_` 由绘制阶段汇总（遍历一次），这里只消费；
  // 注意**不动**元素侧新累积的损坏区：绘制期间新产生的（`request_animation`）
  // 要留给下一帧做增量重绘（帧首由 `paint_frame` 收集消费）。
  followup_ = animation_pending_;
  animation_pending_ = false;
  // **到期的定时唤醒消费掉**：本帧正是被它拉起的（元素在本次绘制里会重新登记
  // 下一个唤醒点——闪烁的下一翻转、Toast 的新到期时刻）。不清的话
  // `needs_frame()` 会一直为真，帧循环永远不停——那就成了另一个烧 CPU 的死循环。
  // 未到期的保留（收集时取 min，可能登记了比本帧更远的点）。
  if (wake_at_ >= 0.0 && time_seconds_ >= wake_at_) wake_at_ = -1.0;
  // 帧级"整帧"标记的兜底清理：正常流程里 `paint_frame` 已消费（帧首快照）；
  // 直接调 `layout()/paint()` 的路径（测试/手写循环）没有消费者，留着会让
  // `dirty()` 永不安静。
  pending_full_ = false;
}

auto UiRoot::tree_layout_dirty() const noexcept -> bool {
  // 元素 mark_layout_dirty 会把标记沿 parent 链冒泡到所在树的根（content/overlay 根），
  // 因此根上的标记就是"树里有人要重排"的 O(1) 汇总。
  if (content_ != nullptr && content_->layout_dirty()) return true;
  for (const auto& overlay : overlays_) {
    if (overlay != nullptr && overlay->layout_dirty()) return true;
  }
  return false;
}

auto UiRoot::tree_damage_pending() const noexcept -> bool {
  // **帧间登记盲区**（2026-10-29 修）：元素的 `mark_dirty`/`record_damage` 把损坏区
  // 记到**树根元素**的 extras 上，而搬运进 `pending_damage_` 发生在帧首
  // （`collect_tree_damage`，`paint_frame` 里）——只看 UiRoot 侧的话，两帧之间
  // 的变更永远等不来帧（无事件伴随的状态变化：`invoke focus` 后界面不重绘、
  // 光标闪烁拿不到首帧去登记定时唤醒点，headless 实测光标冻结）。
  // 与 `tree_layout_dirty` 同一姿势：只读根元素的标志，O(1)。
  if (content_ != nullptr && content_->has_pending_damage()) return true;
  for (const auto& overlay : overlays_) {
    if (overlay != nullptr && overlay->has_pending_damage()) return true;
  }
  return false;
}

auto UiRoot::needs_frame() const noexcept -> bool {
  // 悬停提示需要我们出帧的情况（2026-11-04 改为唤醒点语义）：
  //   ① 气泡还没显示且**延时已到**——不到点不拉帧（计时段的空闲等待被
  //      `next_wake_in_ms` 夹到到期时刻；期间每 16ms 拉一帧是白画——气泡
  //      未弹，帧帧全量重绘，实测鼠标悬停不动 CPU 按 60fps 满转）；
  //   ② 气泡已显示但指针已**失联**——靠逐帧检查宽限期来收起（鼠标停住不动时
  //      不会再有 MouseMove 事件，只靠事件侧检查就永远收不了）。
  // 气泡正常展示中（未失联、粘滞期已过）不要求帧，因此不会常驻重绘。
  const bool hint_due =
      (hint_target_ != nullptr || !hint_target_id_.empty()) && !hint_visible_ &&
      hint_start_ns_ > 0 &&
      static_cast<double>(st::time::now_ns() - hint_start_ns_) / 1e6 >=
          static_cast<double>(hint_delay_ms_);
  const bool hint_leave_pending = hint_lost_ns_ > 0;
  // 粘滞期内需要帧：过了 `kHintMinVisibleMs` 才能开始判“是否该收起”，
  // 不出帧就不会有人去算这个时间点，气泡会永久挂在屏幕上。
  const bool hint_sticky =
      hint_visible_ && hint_shown_ns_ > 0 &&
      (static_cast<double>(st::time::now_ns() - hint_shown_ns_) / 1e6) <
          kHintMinVisibleMs;
  // **定时唤醒到期 → 要帧**：不到点不置真，这就是它省 CPU 的未质——
  // 低频周期事件（光标闪烁/Toast 倒计时）登记的唤醒点在时刻未到时完全不妨
  // 帧循环睡眠，到点那一刻才拉起一帧。时间轴是 `set_time` 推进的单调秒，
  // 与元素登记 `request_wake_at` 时用的口径同源。
  const bool wake_due = wake_at_ >= 0.0 && time_seconds_ >= wake_at_;
  // **相位驱动中的动画**也要下一帧。
  //
  // ⚠ 漏了它的症状（实测 2026-12-08，用户原话「鼠标移走动画才刷新」）：
  // `drive_phase` 在绘制期只置 `RenderExtras::phase_running`，真正的
  // `request_animation` 要等 **下一帧帧首**的 `flush_pending_phase()`。
  // 而「下一帧来不来」由本函数决定——
  // 看不到 `phase_running` 就形成死锁：**续帧请求要下一帧才发，
  // 而下一帧来不来要等这个请求**。于是主循环直接睡过去，
  // 醒来时真实时间已远超 `motion_normal`，动画一步跳到终点。
  //
  // 只加这一处就够了（不要再动 `paint_frame` 的空帧判据）：下一帧进来后，
  // 帧首的 `flush_pending_phase()` 会报出**局部**脏区，走正常局部重绘。
  //
  // ⚠ **叠加层也必须查**（2026-12-22 实测，用户原话“弹窗的动画怎么会卡在中间，
  // 要鼠标再在上面悬浮下才恢复”）：只看 `content_` 时，**浮层里的**相位动画
  // 永远进不了续帧链——弹窗（模态/命令面板/菜单）整个挂在 `overlays_` 上，
  // 它的 `drive_phase` 落了脏区、置了 `phase_running`，而这里看不见，
  // 于是死锁：下一帧要等续帧请求，续帧请求要下一帧。
  // 主循环于是直接睡过去，动画停在中间某处；之后**任意一次鼠标移动**
  // （产生 damage）把帧拉起来，才继续走——就是用户说的“悬浮一下就恢复”。
  // 两个判断点（本函数与 `advance_time_driven_states`）必须同一口径，
  // 漏一个都是同一个缺陷的一半。
  if (content_ != nullptr && content_->any_phase_running()) return true;
  for (const auto& overlay : overlays_) {
    if (overlay != nullptr && overlay->any_phase_running()) return true;
  }
  return dirty_ || followup_ || pending_full_ ||
         !pending_damage_list_.empty() || !pending_damage_.is_empty() || tree_layout_dirty() ||
         tree_damage_pending() || hint_due || hint_leave_pending || hint_sticky || wake_due;
}

void UiRoot::advance_time_driven_states() {
  // **两个驱动力**（原先只认第一个，导致连续动画每帧退化成整帧）：
  //
  // ① `wake_at_`：定时唤醒点已到（光标闪烁 / Toast 倒计时）。
  // ② `followup_`：上一帧还有元素在连续动（关键帧 / 过渡 / 自转三维）。
  //
  // 为何②必须也在这里推进（2026-12-03 实测驱动）：关键帧推进写在
  // `Element::paint`（`advance_animation`），它上报的损坏区会在**帧尾**被
  // `take_root_damage` 清掉（那一帧已经画了它）——于是下一帧
  // `collect_tree_damage` 拿到空，落进“损坏区为空 → 整帧”兜底。
  // 实测：动效页的 `pulse`（无限循环）把整页逼成 45fps 全量重绘
  //（6~8ms/帧），而它只是一个 132×84 色块在呼吸。
  //
  // 现在帧首也走一遍时间驱动：元素的 `on_time_advance` 推进自己的动画
  // 并上报**局部**损坏区，本帧就能真正走增量路径。
  //
  // ⚠ 两项都不成立时直接返回（绝大多数帧，零开销）。
  //
  // ⚠ 不能拿“元素侧 `wake_at()` 非负”当判据：`collect_animation_requests` 采集时
  // 已经 `clear_wake_request()`（“消费-重立”协议），所以醒来那一刻元素侧是 -1。
  //
  // ⚠ 也不能只看 `time_seconds_ >= wake_at_`：空闲等待前 `Application::pace_loop`
  // 会把时间轴刷新到**当前墙钟**（否则算不准剩余时长），于是醒来那帧的
  // `time_seconds_` 已经越过唤醒点——这正是我们要认的情形，不能把它排除掉。
  // ## 三个驱动力（原先只认前两个）
  //
  // ① `wake_at_`：定时唤醒点已到（光标闪烁 / Toast 倒计时）。
  // ② `followup_`：上一帧还有元素在连续动。
  // ③ 任一元素声明了 `phase_running()`：**上一帧绘制期有 `ScalarPhase` 在走**。
  //
  // 为何必须有③（2026-12-07 实测驱动）：`drive_phase` 只能在绘制期推进相位
  // （那里才知道“要画什么”），而绘制期报的脏区会被帧尾 `take_root_damage()` 清掉。
  // 若只靠①②，第 1 帧就不满足条件 → 不进本函数 → 相位脏区没人 flush
  // → 动画停在第一帧。用户看到的就是“第一帧动了、后面不动”。
  //
  // ⚠ **叠加层也必须算在内**（2026-12-22）：弹窗/菜单/命令面板整个挂在
  // `overlays_` 上，它的相位动画与内容树是同一套机制。只认 `content_` 时，
  // 浮层里的动画既不续帧也不 flush——停在中间，直到有鼠标事件把帧拉起来。
  bool phase_pending = content_ != nullptr && content_->any_phase_running();
  if (!phase_pending) {
    for (const auto& overlay : overlays_) {
      if (overlay != nullptr && overlay->any_phase_running()) {
        phase_pending = true;
        break;
      }
    }
  }
  if (wake_at_ < 0.0 && !followup_ && !phase_pending) return;
  const RenderContext context = render_context();
  // 全树调一次（基类默认空实现，只有真正按时间变外观的组件覆写）。
  // 为何不在绘制里做：本帧要重绘哪一块由 `collect_tree_damage`（紧接着）决定，
  // 而闪烁只改光标那一小条——在绘制阶段上报就只能落到下一帧，本帧落进
  // 「损坏区为空 → 整帧」兜底（实测 gbcode 静止每 500ms 一帧 47ms 全量重绘）。
  const auto walk = [&context](auto&& self, Element& element) -> void {
    element.on_time_advance(context);
    for (std::size_t index = 0; index < element.children().size(); ++index) {
      self(self, *element.child_at(index));
    }
  };
  if (content_ != nullptr) walk(walk, *content_);
  for (const auto& overlay : overlays_) {
    if (overlay != nullptr) walk(walk, *overlay);
  }
}

void UiRoot::collect_tree_damage() {
  const auto merge = [this](const Element* root) {
    if (root == nullptr) return;
    const Element::DamageReport report = root->take_damage();
    if (!report.valid) return;
    if (report.needs_full) {
      pending_full_ = true;
      // 成因定位：第一个要求整帧的元素就是答案（后面的不会改变结局）。
      if (last_full_culprit_.empty()) last_full_culprit_ = report.full_culprit;
      return;
    }
    // **累积逐块列表而不是包围盒**（见 `pending_damage_list_` 的声明处说明）：
    // 几个相距很远的改动点，包围盒就是整屏。同时仍维护包围盒（给 `dirty_rect_`
    // 这个诊断值与“保守上界”用）。
    //
    // `report.pieces` 是元素侧逐块记的（`Element::record_damage` / `record_damage_rect`
    // 都会 push），它才是“真正变了哪几块”；`report.rect` 只是它们的包围盒。
    for (const math::Rect& piece : report.pieces) {
      if (!piece.is_empty()) pending_damage_list_.push_back(piece);
    }
    pending_damage_ = pending_damage_.is_empty() ? report.rect
                                                 : pending_damage_.union_with(report.rect);
  };
  merge(content_.get());
  for (const auto& overlay : overlays_) merge(overlay.get());
}

void UiRoot::take_root_damage() noexcept {
  // 见头文件声明处的说明：清掉树根上"本帧绘制期产生"的损坏区残留。
  // `take_damage` 本身幂等（没登记时返回 invalid），content/overlay 根各清一次。
  if (content_ != nullptr) (void)content_->take_damage();
  for (const auto& overlay : overlays_) {
    if (overlay != nullptr) (void)overlay->take_damage();
  }
}

auto UiRoot::paint_frame(raster::Surface& canvas) -> bool {
  // 0) 推进悬停提示的计时（提示是“延后出现”的，跟 `context.time_seconds` 同源；
  //    没有提示在计时时这件事是空操作）。放在损坏区收集**之前**：
  //    提示刚弹出/刚收起都要进本帧的损坏区，否则要等下一帧才看得见。
  {
    const double previous = hint_time_seconds_;
    hint_time_seconds_ = time_seconds_;
    if (hint_target_ != nullptr) {
      update_hint(std::max(0.0, (time_seconds_ - previous) * 1000.0));
    }
  }
  // 0.5) **帧首推进时间驱动的视觉状态**（光标闪烁/Toast 倒计时）。
  //
  // 为何必须在 `collect_tree_damage` 之前：本帧的“全量 or 局部”是由那一步收到的
  // 损坏区决定的。早先这类状态只在 `paint_content`（绘制阶段）推进，于是翻转帧的
  // 损坏区只能落到下一帧——当前帧看到“有唤醒、零损坏区”，落进下面的
  // 「损坏区为空 → 整帧」兜底。实测：gbcode 静止每 500ms 一帧 47ms 全量重绘。
  advance_time_driven_states();
  // 1) 收集元素上报的损坏区（上一帧之后到现在的所有变更）。
  collect_tree_damage();
  // 帧首的裁剪栈基准（画布自带的一层）。帧末要与它对上（见那里的说明）。
  const std::size_t base_depth = canvas.clip_depth();
  // 2) 必要时重排；真跑了重排 → 保守整帧（见 `layout` 尾部说明）。
  //
  // **先清悬垂指针**：内容树可能在上次绘制后被重建，而指针可能还指着已销毁的元素
  //（下面 `layout` 会读几何，悬垂指针在手上很危险）。结构变化本身由
  // `host_structure_changed` 上报，不靠这里发现。
  prune_stale_pointers();
  layout();
  // 2.5) 指针态重算（浮层增删/内容替换置位）：布局已出新几何，此刻按最后指针
  //      位置重算悬浮/光标才准。放这里而不是事件路径里——那些时刻几何还是旧的。
  //      重算产生的 mark_dirty 会进**下一帧**的损坏区（本帧已收集完），恰好：
  //      悬浮过渡本来就是逐帧动画，多一帧不产生观感差异。
  if (pointer_state_dirty_) {
    pointer_state_dirty_ = false;
    revalidate_pointer_state();
  }
  // 3) 快照并消费本次帧的损坏区（绘制期间新记录的走元素，留给下一帧）。
  const math::Rect damage = pending_damage_;
  std::vector<math::Rect> damage_list = std::move(pending_damage_list_);
  pending_damage_list_.clear();
  const bool full_flag = pending_full_;
  const bool layout_full = layout_forced_full_;
  pending_damage_ = math::Rect{};
  pending_full_ = false;
  layout_forced_full_ = false;

  const math::Rect viewport_rect{0.0f, 0.0f, viewport_.width, viewport_.height};
  const math::Rect clipped_damage = damage.intersect(viewport_rect);
  const float viewport_area =
      std::max(1.0f, viewport_rect.width * viewport_rect.height);
  // **面积按逐块相加**（不是包围盒面积）：几个相距很远的小块，
  // 各自都很小，相加才是它们真实的绘制成本。用包围盒面积就回到“整屏”。
  //
  // ⚠ 但**重叠的块不能重复计面积**（2026-12-04 实测）：一次插行时编辑器
  // 既报了整块（`mark_dirty` 的 997×603）又报了行区间（984×107），
  // 后者完全落在前者里——相加就成 157% 视口，直接越 55% 阈值退化成整帧。
  // 而实际只需画一次（重叠处重画是幂等的，但**面积统计不能重复**）。
  //
  // 做法：先**去掉被其他块完全包含的块**（O(n²)，n 是个位数）。
  // 这不是单纯为了算面积好看：绘制时也少走一遍整树遍历。
  std::vector<math::Rect> merged;
  merged.reserve(damage_list.size());
  for (std::size_t index = 0; index < damage_list.size(); ++index) {
    const math::Rect& candidate = damage_list[index];
    bool covered = false;
    for (std::size_t other = 0; other < damage_list.size(); ++other) {
      if (other == index) continue;
      const math::Rect& container = damage_list[other];
      // 相等时只保留**下标最小**的那个，避免同尺寸互删。
      const bool same = candidate.x == container.x && candidate.y == container.y &&
                        candidate.width == container.width &&
                        candidate.height == container.height;
      // 用**四边比较**而不是“交集尺寸相等”：后者要浮点相等，边界差 0.01 就不成立。
      constexpr float kEps = 0.01f;
      const bool inside = candidate.x + kEps >= container.x &&
                          candidate.y + kEps >= container.y &&
                          candidate.x + candidate.width <= container.x + container.width + kEps &&
                          candidate.y + candidate.height <= container.y + container.height + kEps;
      if (inside && (!same || other < index)) {
        covered = true;
        break;
      }
    }
    if (!covered) merged.push_back(candidate);
  }
  damage_list = std::move(merged);
  for (math::Rect& piece : damage_list) {
    piece = piece.intersect(viewport_rect);
  }
  std::erase_if(damage_list, [](const math::Rect& piece) { return piece.is_empty(); });
  // 面积 = 这些块的**并集**面积（不是逐块相加）。
  //
  // ⚠ 逐块相加会**重复计重叠部分**（2026-12-04 实测）：一次回车/退格
  // 会上报 3 个**部分重叠**的 984×107（编辑行带 + 光标行带，彼此错开几行），
  // 相加就成了 3×107 = 321px 高、占视口 37%；再叠上侧栏/标题栏就过 55%，
  // 于是 `damage_too_large` 退化成整帧——而实际要画的只是**一个合并后的
  // 连续行带**（~190px）。
  //
  // 绘制时重叠重画是幂等的（同源同管线），但“要画多少像素”这个判据必须用并集。
  // 扫描线求并集：n 是个位数，代价可忽略。
  float damage_area = 0.0f;
  {
    std::vector<float> cuts;
    cuts.reserve(damage_list.size() * 2);
    for (const math::Rect& piece : damage_list) {
      cuts.push_back(piece.y);
      cuts.push_back(piece.y + piece.height);
    }
    std::sort(cuts.begin(), cuts.end());
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
    for (std::size_t band = 0; band + 1 < cuts.size(); ++band) {
      const float top = cuts[band];
      const float bottom = cuts[band + 1];
      const float thickness = bottom - top;
      if (thickness <= 0.0f) continue;
      // 本横带内被覆盖的 x 区间求并集。
      std::vector<std::pair<float, float>> spans;
      for (const math::Rect& piece : damage_list) {
        if (piece.y <= top && piece.y + piece.height >= bottom) {
          spans.emplace_back(piece.x, piece.x + piece.width);
        }
      }
      if (spans.empty()) continue;
      std::sort(spans.begin(), spans.end());
      float covered = 0.0f;
      float span_begin = spans.front().first;
      float span_end = spans.front().second;
      for (std::size_t index = 1; index < spans.size(); ++index) {
        if (spans[index].first <= span_end) {
          span_end = std::max(span_end, spans[index].second);
        } else {
          covered += span_end - span_begin;
          span_begin = spans[index].first;
          span_end = spans[index].second;
        }
      }
      covered += span_end - span_begin;
      damage_area += covered * thickness;
    }
  }
  // **定时唤醒到期**：本帧就是被它拉起的（光标要求翻转/Tost 到期）。
  //
  // ⚠ 这一帧**必须真的画**：元素的 `request_wake_at` 是“消费-重立”协议
  // （`collect_animation_requests` 汇总时清掉元素侧），新的唤醒点只能在
  // `paint` 里重新登记。若这里跟普通空帧一样跳过绘制，元素就永远没机会
  // 重立 → `clear_dirty` 再把到期的 `wake_at_` 清掉 → **无唤醒点也无损坏区
  // ⇒ 光标/Toast 永久冻结**（实测：唤醒帧走空帧路径，闪烁链第二帧就断）。
  const bool wake_due = wake_at_ >= 0.0 && time_seconds_ >= wake_at_;
  // **续帧中的动画**：上一帧末声明的“还在动”（`followup_`，由 `clear_dirty` 从
  // `animation_pending_` 滚过来）。
  //
  // ⚠ 这一帧**也必须真的画**，理由与 `wake_due` 同类：过渡推进本身就在
  // `paint` 里（`Element::advance_hover`），跳过绘制会让动画停在半程；
  // 而且“启动过渡”那一帧返回的是**旧值**（先记 `hover_start`，下一帧才开始动），
  // 所以那一帧并不产生自己的 damage——只看 damage 就永远拿不到后续帧。
  // 实测（悬停淡出）：第 0 帧建成过渡并返回 1.0，第 1 帧因损坏区空而走空帧路径
  // → `hover_t` 永久停在 1.0（按钮看起来“一直亮着”）。
  //
  // ⚠ 反例：`followup_` 为真但**本帧根本没有元素在动**时，它就是**陈旧的**。
  // 那一帧会被当成“必须画”而 `damage_list` 为空 ⇒ 落进 `damage_empty` 整帧。
  // 实测（2026-12-04）：40000 行文件敲一个字符 → 按键帧 27ms 局部帧，
  // 紧跟的下一帧 **48.9ms 整帧**，而那帧没有任何像素要变。
  // 根因不在这一行而在“谁发出那个陈旧的续帧请求”：见
  // `CodeEditor::rebuild_tokens` 收尾帧判据的说明（普通键入被误判成
  // “本轮批量重建刚好扫完”）。
  const bool animating = followup_;
  // **空帧**：损坏区为空、无整帧标记、没有到期的定时唤醒、也没有续帧中的动画
  // ——本帧没有任何像素要变。此时**不画也不报局部**
  //（`last_frame_presentable_` = false），上层据此跳过 present
  //（后备缓冲里的画面就是最新，多拷一次是纯浪费；WARP 下那是 CPU 多线程的
  // 整纹理拷贝，实测每帧 ~7ms）。hint 计时已在本函数开头推进过，跳过绘制不影响它。
  if (!full_flag && damage_list.empty() && !wake_due && !animating) {
    last_frame_presentable_ = false;
    collect_animation_requests();
    (void)take_root_damage();
    return false;
  }
  // **纯计时帧也不画**（2026-11-04 修「hover 后连续全量重绘」）：损坏区为空、
  // 无整帧标记，但被 wake/animating 拉起——旧路径在这里落入
  //「damage 空 → use_full」，把一次**没有任何像素变化**的帧画成全量重绘。
  // 实测（hover nav 后 450ms 提示计时段）：每 16ms 一帧全量重绘（paint 6.9ms），
  // 4K 软件窗口下是 20ms + 7ms 送显——鼠标悬停什么都不做，CPU 却按 60fps 满转。
  //
  // 为什么可以不画：① 真在动的元素（hover 过渡/开关动画）每帧自己
  // `record_damage()`，damage 不会空；② hint 计时在函数开头已推进；
  // ③ `wake_due` 的消费者（光标闪烁）翻转时自己上报 damage——真正需要像素的
  // 帧必有 damage，damage 空就说明这一帧不需要像素。`collect_animation_requests`
  // 仍要跑：它维护「下一帧要不要来」的判定（hint 计时中 → 要），停了提示就冻结。
  // 与空帧分支同样报 `last_frame_presentable_ = false`（本帧没产生新像素，
  // present 是纯浪费）。
  // 全量条件：显式整帧标记 / 画布不支持局部 / 损坏区为空（无可裁剪的区，
  // 通常是“只有定时唤醒到期”的帧）/ 损坏区过大。
  //
  // ⚠ “损坏区过大”的判据不能只看面积比（2026-12-04 实测驱动）：
  // 旧实现是 `damage_area > viewport * 0.55`，理由是“整帧更划算——跳过裁剪开销
  // 与小块拼接”。但那理由只在**多块**时成立（每块一次 `push_clip/pop` + 一次
  // 整树遍历）；**一块**时裁剪只做一次，而整帧会多画“损坏区以外”的像素。
  //
  // 实测（`CONVENTIONS.md` 1643 行 / 34% 汉字）：滚动一屏时编辑器报自身整块
  // （984×590 = 63% 视口），旧判据直接退化成整帧（**121~228ms**）；
  // 而同一画面强制重绘只需 30ms——多出来的全是不必要的整屏重绘。
  //
  // 因此：**单块且占比 < 90%** 时仍走局部帧（省下那部分像素，且无拼接成本）。
  const bool single_block_near_full =
      damage_list.size() == 1 && damage_area <= viewport_area * 0.90f;
  const bool use_full = full_flag || !canvas.supports_partial_repaint() ||
                        damage_list.empty() ||
                        (!single_block_near_full && damage_area > viewport_area * 0.55f);
  // 记录整帧成因（可观测性）：六条路修法完全不同，不记就等于丢掉了“为什么”。
  if (use_full) {
    if (!canvas.supports_partial_repaint()) {
      last_full_reason_ = "no_partial_support";
    } else if (!damage.is_empty() && damage_area > viewport_area * 0.55f) {
      // 优先级：损坏区过大是“最底层的物理原因”（即便同时有整帧标记，
      // 收紧标脏也救不回这一帧）——先报它才不会把人引去错的地方。
      last_full_reason_ = "damage_too_large";
    } else if (layout_full) {
      last_full_reason_ = "layout_changed";
    } else if (full_flag) {
      // `pending_full_` 不区分来源：有 culprit = 元素首次绘制前标脏（外扩未知）；
      // 无 culprit = 显式整帧标记（`mark_dirty_all`）。
      last_full_reason_ = last_full_culprit_.empty() ? "explicit_full" : "element_margin_unknown";
    } else {
      last_full_reason_ = "damage_empty";
    }
  } else {
    last_full_reason_.clear();
    last_full_culprit_.clear();
  }

  painted_elements_ = 0;
  RenderContext context = render_context();
  context.painted_elements = &painted_elements_;
  last_frame_presentable_ = true;

  if (use_full) {
    // 整帧：清屏 + 绘制整树（GPU 画布恒走这条，与旧行为完全一致）。
    // ⠇叠加层在内容之后绘制（浮层在景上：遮罩/对话框/轻提示必须盖住内容）。
    //   旧序（先 overlay 后 content）会让内容把 Dialog 卡片/遮罩全部盖住
    //   （2026-09-30 画廊补全时实测发现：dialog-open 截图里什么都看不到）。
    canvas.clear(theme_.colors().bg);
    if (content_ != nullptr) paint_subtree(context, *content_, canvas);
    for (auto& overlay : overlays_) overlay->paint(context, canvas);
    last_frame_partial_ = false;
    dirty_rect_ = math::IntRect{0, 0, static_cast<int>(viewport_.width),
                                static_cast<int>(viewport_.height)};
  } else {
        // 局部：**逐个矩形**清底 + 推裁剪 + 绘制整树。
    //
    // 为什么"重画整树"而不是只重画变化的元素：区域内可能叠着其他元素（z 序在后的
    // 邻层），只画变化元素会把邻居盖掉；而 `Element::paint` 自带**按裁剪域剔除**
    //（与视口剔除同一机制，含阴影/发光外扩），整树遍历里越界分支全部 O(1) 跳过，
    // 留下的正好是"与损坏区相交的全部元素"——z 序自然正确。
    //
    // 多个矩形逐个画（而不是合并包围盒）：相距很远的几块合并后就是整屏。
    // 重叠部分重画两遍也无害——重画是幂等的（同源同管线的同一批像素）。
    for (const math::Rect& piece : damage_list) {
      canvas.push_clip_rect(piece);
      canvas.fill_rect(piece, raster::Paint::solid(theme_.colors().bg), 0.0f,
                       raster::DrawOptions{.blend = raster::BlendMode::Src});
      if (content_ != nullptr) paint_subtree(context, *content_, canvas);
      // 叠加层绘制与回收走 `paint_overlays`（`paint` 里摘除自己的那条路要延后析构，
      // 见其注释——范围 for 在这里会因容器被改而迭代器失效）。
      paint_overlays(context, canvas);
      canvas.pop_clip();
    }
    last_frame_partial_ = true;
    // `dirty_rect_` 对外仍报**包围盒**（它是“本帧动过哪一大块”的诊断值，
    // 不是绘制成本）；需要逐块信息的可以加字段，但不影响重绘正确性。
    dirty_rect_ = clipped_damage.round_out();
  }
  // 绘制后汇总"还有谁在动"（与 `paint()` 同一时机：必须在所有绘制之后）。
  collect_animation_requests();
  // **耗尽树根上本帧绘制期产生的 damage**：`paint` 已经画了它们（整树遍历
  // 覆盖），残留只会让 `tree_damage_pending()` 永远为真——那是"本帧壁画"
  // 不是"帧间新变更"，不该再要一帧（2026-10-29 修：hover 落位帧残留导致
  // `dirty()` 恒真，5 个过渡测试变红）。帧首的 `collect_tree_damage` 已把
  // 帧间登记搬进 `pending_damage_`，这里清的是它搬完后的余量。
  (void)take_root_damage();
  // **裁剪栈必须归位**：某处漏了 `pop_clip` 时，留存的那层裁剪会静默地约束
  // **后续所有绘制**（包括别的组件）——而 `pop_clip` 在栈底是 no-op，漏弹不会
  // 当场报错，只会逐帧累积。这里在帧末把它变成一条显式错误。
  if (canvas.clip_depth() != base_depth) {
    ST_LOG_ERROR("[clip-leak] 本帧结束时裁剪栈深 {}（期望 {}）· 残留 clip=({},{},{},{})",
                 canvas.clip_depth(), base_depth, canvas.clip_rect().x, canvas.clip_rect().y,
                 canvas.clip_rect().width, canvas.clip_rect().height);
  }
  return last_frame_partial_;
}

void UiRoot::add_overlay(std::unique_ptr<Element> overlay, OverlayLayout layout) {
  if (overlay == nullptr) return;
  wire_owner(*overlay);
  assign_ids(*overlay, std::format("overlay[{}]", overlays_.size()));
  overlays_.push_back(std::move(overlay));
  overlay_layouts_.push_back(layout);
  // 浮层改变了命中链（遮罩接管/浮层接替）：指针没动但悬浮/光标可能已错——
  // 下一帧布局后按最后指针位置重算（见 `revalidate_pointer_state`）。
  pointer_state_dirty_ = true;  mark_dirty_all();
}

auto UiRoot::overlay_at(std::size_t index) const noexcept -> Element* {
  return index < overlays_.size() ? overlays_[index].get() : nullptr;
}

void UiRoot::register_declarative_host(std::function<bool()> advance) {
  if (!advance) return;
  declarative_hosts_.push_back(std::move(advance));
}

auto UiRoot::tick_declarative_hosts() -> std::size_t {
  // **索引式遍历 + 条数快照**（2026-10-14）：旧实现先把整个 vector **拷一份**再遍历
  //（`const auto hosts = declarative_hosts_;`）——每帧一次堆分配 + 拷贝，宿主数多时不小。
  //
  // 为何不能改成直接范围 for：推进过程中组件可能重建子树、甚至**登记新的宿主**
  //（如页面切换）——`advance` 里 `push_back` 会让范围 for 的迭代器失效。
  // 索引式 + 条数快照兼容了这个矛盾：
  //   * 已存在的宿主在原位（不搬动，引用稳定）；
  //   * 本轮新登记的宿主排在末尾，而 `index < count` 挡住了它——**本轮不跑**
  //     （与旧快照实现“快照里没有它”逐帧等价），下一帧自然会轮到；
  //   * 三个条件的 `index < declarative_hosts_.size()` 是**防御性**的：
  //     万一将来出现“推进中移除宿主”（当前无此路径），也不会越界读。
  std::size_t rebuilt = 0;
  const std::size_t count = declarative_hosts_.size();
  for (std::size_t index = 0; index < count && index < declarative_hosts_.size(); ++index) {
    if (declarative_hosts_[index]()) ++rebuilt;
  }
  return rebuilt;
}

void UiRoot::remove_overlay(Element* overlay) {
  for (auto iterator = overlays_.begin(); iterator != overlays_.end(); ++iterator) {
    if (iterator->get() == overlay) {
      // **延迟析构**：本函数可能在**事件分发栈内部**被调用（被分发的那棵子树自己要求
      // 摘除自己，如 `Select` 选完之后收起面板）——此时 `dispatch_to` 正持着该子树内
      // 元素的裸指针沿 `parent()` 链回溯，立即析构就是 use-after-free。
      //
      // 实测踩到（本仓库 `ui_select_opens_via_overlay_host` 当场 SIGSEGV）：
      // 改了主循环的“空闲等待”后，每帧都能跑 `layout`，于是一向靠“下一帧布局才摘除”
      // 才侥幸不崩的路径被提前执行，悬垂指针立刻暴露。
      //
      // 修法：从激活列表里立即摘掉（`find/query/绘制/命中` 当场看不到它），
      // 但**对象延到事件派发结束或下一帧布局前再释放**——指针保持有效，
      // 回溯链上的任何访问都不会踩到已释放内存。
      //
      // **叠加层自身也可能主动摘除自己**（`Toast` 在 `paint` 里到期）——那条路径
      // 上 `dispatching_` 为假，曾经就是**立即 delete**，而它的 `paint` 栈帧
      // 还在用 `this`（ASan 现场见 `paint_overlays` 的注释）。现在只要处于
      // "正在绘制叠加层"或"正在派发事件"，就一律进墓场延后释放。
      // **清主题版本**：浮层摘除后可能被重新 `add_overlay` 挂回来（也可能挂到
      // 另一个 `UiRoot`）；版本号撞号会漏算主题。与 `Element::remove_child` 同一条契约。
      if (overlay != nullptr) overlay->reset_applied_theme_version();
      if (dispatching_ || painting_overlays_) {
        graveyard_.push_back(std::move(*iterator));
      }
      const auto index = static_cast<std::size_t>(std::distance(overlays_.begin(), iterator));
      overlays_.erase(iterator);
      if (index < overlay_layouts_.size()) {
        // `begin() + index` 要求 `difference_type`（ptrdiff_t），而 `index` 是 size_t——
        // GCC 静默接受（同一宽度下的重解释），**clang 的 `-Wsign-conversion` 直接报错**。
        // 这里显式转换，把“确实是有符号偏移”写在代码里而不是依赖编译器宽容。
        overlay_layouts_.erase(overlay_layouts_.begin() +
                               static_cast<std::ptrdiff_t>(index));
      }
      // 面板收起后它遮住的区域重新可命中：悬浮/光标要回到下面的元素上
      //（对话框里点「确定」后指针仍停在原处——旧 hover 停在已摘除的浮层上）。
      pointer_state_dirty_ = true;
      mark_dirty_all();
      return;
    }
  }
}

void UiRoot::reap_overlays() {
  graveyard_.clear();
}

void UiRoot::clear_overlays() {
  // 先清主题版本再清容器：被接走的浮层可能挂到别处（同 `remove_overlay`）。
  for (const auto& overlay : overlays_) {
    if (overlay != nullptr) overlay->reset_applied_theme_version();
  }
  overlays_.clear();
  overlay_layouts_.clear();
  // 链上可能挂着浮层元素（面板内悬浮时）：对象即将销毁，不发 HoverOut，
  // 直接摘链（只留内容树上的元素）；下一次 revalidate（pointer_state_dirty_
  // 已置）按新命中重建。
  std::erase_if(hover_chain_, [this](Element* node) { return node != content_.get(); });
  pointer_state_dirty_ = true;   // 同 remove_overlay：命中链变了，悬浮/光标要重算
  mark_dirty_all();
}

auto UiRoot::overlay_layout(const Element* overlay) const -> OverlayLayout {
  for (std::size_t index = 0; index < overlays_.size(); ++index) {
    if (overlays_[index].get() == overlay) {
      return index < overlay_layouts_.size() ? overlay_layouts_[index] : OverlayLayout::Stack;
    }
  }
  return OverlayLayout::Stack;
}

}  // namespace st::ui

