#pragma once

/// UI 树根：布局 → 绘制 → 事件分发 → 焦点 → 语义/视觉快照（控制通道的数据源）。
/// 无头模式与窗口模式走同一条路径：`layout()` + `paint(canvas)`，差异只在 shell 后端。

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "st/raster/canvas.hpp"
#include "st/core/time.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/core/input_coalescer.hpp"
#include "st/ui/core/selector.hpp"
#include "st/ui/text/text_port.hpp"
#include "st/ui/style/theme.hpp"
// `WebViewPort` / `WebViewEvent` 必须**自己包含**：本头用它们做成员与参数类型
//（`host_webview_port` / `dispatch_webview_events`）。
// 原先靠 `element.hpp` 间接带入——2026-12-04 删掉那边一个多余依赖后当场暴露。
#include "st/ui/core/webview_port.hpp"

namespace st::ui {

class UiRoot : public HostFocus {
 public:
  UiRoot();
  ~UiRoot();
  UiRoot(const UiRoot&) = delete;
  auto operator=(const UiRoot&) -> UiRoot& = delete;

  void set_content(std::unique_ptr<Element> content);
  [[nodiscard]] auto content() const noexcept -> Element* { return content_.get(); }
  /// 取出根内容（调用方接管所有权；用于「包一层」重建）。无内容时返回 nullptr。
  /// 注：取出的元素**保留**其 id 与子树（不会被 assign_ids 重写）。
  [[nodiscard]] auto take_content() -> std::unique_ptr<Element>;

  /// 非 const 访问器。
  ///
  /// ⚠ **不要用它改主题内容**：改了不会 bump `theme_version_`，于是元素不会重算样式——
  /// 症状是“改了 token 但界面不变”（而且只有部分元素看着旧，因为各自 `applied_theme_version_`
  /// 不同）。改主题走 `set_theme()`。
  ///
  /// 为何不删除：它是已发布的 API，可能有外部集成在用；标成 deprecated 会制造
  /// 构建噪声而收益不明确。当前仓内所有调用点都只读（`theme().mode()` / `theme().name()`）。
  [[nodiscard]] auto theme() noexcept -> Theme& { return theme_; }
  [[nodiscard]] auto theme() const noexcept -> const Theme& { return theme_; }
  void set_theme(Theme theme);

  // —— 主题版本号 ——
  //
  // 用途：让 `Element::refresh_theme` 只在**主题内容真的变了**时跑，而不是每帧跑。
  // 为什么不用 `Theme::operator==`：见 `Element::applied_theme_version` 的说明
  //（30+ 字段逐比比重算还慢，且漏一个字段 = 换肤静默失效）。
  //
  // 为何**不复用** `version_`：那是树版本（供控制通道 `events` / `wait for=stable` 用），
  // 任何状态变更都会 bump 它（见 `note_changed`）。两者语义不同，合在一起会让
  // “改了一个标签 → 全树重算主题”。

  /// 当前主题内容的版本号（单调递增，从 `1` 起——`0` 留给元素侧“从未应用过”）。
  [[nodiscard]] auto theme_version() const noexcept -> std::uint64_t { return theme_version_; }

  /// 文本绘制端口（非拥有；为空时使用 `NullTextPort`）。
  void set_text_port(const TextPort* port);
  [[nodiscard]] auto text_port() const noexcept -> const TextPort* { return text_port_; }

  void set_viewport(math::Size size);
  [[nodiscard]] auto viewport() const noexcept -> math::Size { return viewport_; }

  /// 全树布局（脏时才重算）。
  void layout(bool force = false);
  /// 全树绘制（含遮罩裁剪与叠加层）。
  void paint(raster::Surface& canvas);

  /// 设定本帧的时间戳（秒）。
  ///
  /// 时间轴必须由应用推进：早先 `time_seconds_` **从未被赋值**（恒为 0），
  /// 于是所有基于时间的动画在真实应用里都走"静态帧直接落位"分支——
  /// 即**动画完全不播**（单元测试因为自己构造 RenderContext 而看不出来）。
  void set_time(double seconds) noexcept { time_seconds_ = seconds; }
  [[nodiscard]] auto time() const noexcept -> double { return time_seconds_; }

  /// 距下一次定时唤醒的毫秒数（无唤醒点时返回负值；已到期返回 0）。
  ///
  /// 低频周期事件（光标闪烁/Toast 倒计时）经 `Element::request_wake_at` 登记后，
  /// 帧循环用它把空闲等待夹到最近的唤醒点——期间真正睡眠，而不是 60fps 空转
  /// 重绘同一张静止画面（纯 CPU 软件光栅下实测烧 5 核的根因，2026-10-29）。
  /// 帧循环轮询它（每帧一次），必须 O(1)：收集已在 `collect_animation_requests`
  /// 里顺带做完（那一次遍历本来就在），这里只读结果。
  [[nodiscard]] auto next_wake_in_ms() const noexcept -> double {
    double result = -1.0;
    if (wake_at_ >= 0.0) {
      const double delta = (wake_at_ - time_seconds_) * 1000.0;
      result = delta < 0.0 ? 0.0 : delta;
    }
    // **悬停提示的到期时刻也是唤醒点**（2026-11-04）：hint 计时段不再用
    // `animation_pending_` 拉帧（那会让静止悬停每 16ms 全量重绘一帧——
    // 气泡还没弹，每帧都是白画）。这里把「到弹还有多久」并入唤醒计算，
    // 帧循环空闲等待被夹到它，到点那一帧 `update_hint` 弹出气泡（自带 damage）。
    //
    // 计时基准是单调墙钟（`update_hint` 的说明），与 `time_seconds_` 不同源——
    // 直接算剩余毫秒，不换算时间轴。
    if ((hint_target_ != nullptr || !hint_target_id_.empty()) && !hint_visible_ &&
        hint_start_ns_ > 0) {
      const double held_ms =
          std::max(0.0, static_cast<double>(st::time::now_ns() - hint_start_ns_) / 1e6);
      const double remain_ms = static_cast<double>(hint_delay_ms_) - held_ms;
      const double hint_wake = remain_ms <= 0.0 ? 0.0 : remain_ms;
      if (result < 0.0 || hint_wake < result) result = hint_wake;
    }
    return result;
  }

  /// 事件分发（命中测试 → 捕获链 → 冒泡；焦点/悬停状态随之更新）。
  [[nodiscard]] auto dispatch(Event& event) -> bool;

  /// 帧内合并的**入口**：宿主在它的帧循环里收到 `MouseMove` 时先调它。
  ///
  /// 返回 `true` = 已被收下（宿主**不要**再 `dispatch` 这个事件）；
  /// `false` = 不该合并（非移动事件，或正在拖拽）——宿主照常 `dispatch`。
  ///
  /// ⚠ 这是**宿主显式选择**，不是 `dispatch` 的自动行为：`dispatch` 的三类调用者里
  /// 只有真窗口帧循环有"帧"的概念（测试与控制通道期望"调一次就派发一次"）。
  /// 早期版本把合并塞进 `dispatch`，直接让整套单测在菜单用例处
  /// 越界崩溃（`opened[0]` 在派发被推迟后为空）——那是**改动引入的真回归**。
  auto feed_pointer_move(Event& event) -> bool;
  /// 帧末把本帧合并的指针移动派发出去（配合 `feed_pointer_move`）。
  ///
  /// 返回本帧实际派发的移动次数（`1 + 被合并掉的次数`；无移动返回 0）。
  /// 宿主在**画完一帧之后**调它——顺序反了就等于"没合并"。
  auto flush_coalesced_moves() -> std::size_t;
  /// 本帧被合并掉的移动次数（诊断/测试用；不含首次）。
  [[nodiscard]] auto coalesced_move_count() const noexcept -> std::size_t;

  /// 事件观察者：每次事件分发到具体元素后回调（事件引用 + 命中元素）。
  ///
  /// 用途是让脚本宿主把 UI 事件桥接给 JS，而**不需要 UiRoot 认识 ScriptHost**
  /// （保持 ui 内核与脚本层的单向依赖）。未设置时零开销。
  using EventObserver = std::function<void(const Event&, Element&)>;
  void set_event_observer(EventObserver observer) { event_observer_ = std::move(observer); }

  /// 手动通知事件观察者。
  ///
  /// 用途：协议 `invoke(click)` 这类**合成事件**不经过真实输入管线，但语义上就是一次点击，
  /// 脚本绑定必须能看到（否则"用 invoke 触发按钮、脚本却收不到"会变成难查的行为差异）。
  void notify_event_observer(const Event& event, Element& target) {
    if (event_observer_) event_observer_(event, target);
  }

  /// 用最后已知的指针位置重算悬浮态与光标（指针没动、命中结果已变的场合）。
  ///
  /// 何时需要：拖拽结束（拖拽期间 hover/光标被锁定）、浮层增删/内容替换
  /// （命中链变了）、窗口重新激活（后端会补发合成 MouseMove，但无头/测试
  /// 环境直接调它更直接）。指针不在窗口内（出窗/失活）时是空操作。
  ///
  /// 内部：先跑 `layout()`（几何可能是刚改过的）再命中——否则算的是旧几何。
  void revalidate_pointer_state();

  [[nodiscard]] auto find(std::string_view id) -> Element*;
  /// 选择器查询。`limit=0` 不限条数；`offset` 跳过前 N 条（分页取数）。
  ///
  /// 为何需要分页：真实界面上一次性全量返回会到十万字符级（实测 119 节点的 gallery
  /// 整树就有 14 万字符），而调用方（尤其外部自动化与模型）能拿到的只是被截断的一段——
  /// “命中了 88 个但只能看到前 50 个”之后，后面那些就再也拿不到了。
  [[nodiscard]] auto query(const Selector& selector, std::size_t limit = 0,
                           std::size_t offset = 0) -> std::vector<Element*>;
  [[nodiscard]] auto hit_test(math::Point point) -> Element*;
  /// 指针移动专用命中：与 `hit_test` 同构，只在浮层那一层改用
  /// `Element::hit_test_pointer_move`（屏障只拦点击、放行移动）。
  /// 见 `Element::hit_test_pointer_move` 的说明与实测。
  [[nodiscard]] auto hit_test_pointer_move(math::Point point) -> Element*;

  // —— 全局快捷键 ——
  //
  // 编辑器形态的 Ctrl+S/Ctrl+W/Ctrl+Tab 需要一个**先于焦点链**的落点：文本组件吞键
  // （只对认识的键返回 true 之外还有已消费的合法场景），事后猜测不可靠。
  // 派发顺序：快捷键表 → 浮层 → 焦点元素 → Tab 焦点环；命中即消费，不再下沉。
  /// 修饰键组合（与 `Event` 同名四位全真才命中；`register_shortcut("s", {true}, …)` = Ctrl+S）。
  struct Shortcut {
    std::string key{};                        ///< 主键（区分大小写归一：比对前统一小写）
    bool ctrl{false};
    bool shift{false};
    bool alt{false};
    bool meta{false};
  };
  /// 注册全局快捷键（后注册者优先）；handler 返回 false 表示放弃消费，继续下沉。
  /// `key` 为空或 handler 为空时不注册（返回 false）。
  [[nodiscard]] auto register_shortcut(const std::string& key, Shortcut mods,
                                       std::function<bool()> handler) -> bool;
  /// 移除全部同名同修饰键的快捷键。
  void unregister_shortcut(const std::string& key, Shortcut mods);
  [[nodiscard]] auto shortcut_count() const noexcept -> std::size_t {
    return shortcuts_.size();
  }
  /// 注册表的**只读快照**（枚举面，2026-10-16；BACKLOG「快捷键注册表无可枚举面」）。
  ///
  /// 返回**值拷贝**（不暴露 vector 内部、不暴露 handler、不持有内部引用）：
  /// 快捷键表是根级资源，帮助卡/文档生成/协议层要能枚举它，但**不得**经枚举面
  /// 改到注册表或触发 handler——枚举面只读，写入仍只有 register/unregister 两个口。
  ///
  /// 字段口径（与 `register_shortcut` 的存储一致，帮助卡从它生成）：
  /// - `name`：**登记名**（注册时传的 key，已小写归一）——派发时与归一后的
  ///   `event.key` 比对的就是它。同键位不同修饰键的多条注册同名共存
  ///   （如 f12 家族四条），它们靠 `mods` 区分。
  /// - `mods`：修饰键组合（含 `mods.key`；与登记名同值冗余存偅，枚举时两者都给）。
  ///
  /// 顺序：**注册顺序**（与 `shortcut_count()` 同源同序，不重排——派发是后注册优先，
  /// 枚举按注册序让调用方既能对上调试输出，也能自己反转出派发优先序）。
  struct ShortcutInfo {
    std::string name{};   ///< 登记名（小写归一后的注册键）
    Shortcut mods{};      ///< 修饰键组合（mods.key 与 name 同值）
  };
  [[nodiscard]] auto shortcuts() const -> std::vector<ShortcutInfo>;

  /// 设置键盘焦点（`nullptr` = 清除焦点）。
  ///
  /// **不可聚焦元素（`focusable() == false`）拒绝接受焦点**：返回 `false` 且焦点不变。
  /// `focusable()` 是「能否持有焦点」的契约（Tab 焦点环按它筛选），无条件赋值会让状态
  /// 分裂——root 焦点指向它、键盘派发给它，而 Tab 环跳过它。
  /// 返回 `true` = 焦点状态已按请求应用（含「本就如此」的幂等情形）；
  /// **调用方应当检查返回值**（控制通道/脚本据此如实报告，而不是静默丢弃焦点请求）。
  auto set_focus(Element* element) -> bool;
  /// 清空悬停状态（`hovered_` 置空 + 旧目标标脏重绘）。
  ///
  /// 用途：窗口恢复/内容替换等“鼠标没动但界面要重置交互态”的场合——
  /// 否则隐藏窗口期间残留的 hover（如关闭按钮红色高亮）会带进下一次显示。
  /// 鼠标一旦真的移动，`dispatch(MouseMove)` 会按新位置重新 hover，不受影响。
  void clear_hover();
  /// `HostFocus` 的实现（子组件隔着 `element.hpp` 请求焦点时用）。
  auto set_keyboard_focus(Element* element) -> bool override { return set_focus(element); }
  /// 当前**焦点环是否应该画出来**（键盘导航语义；组件画环前问它）。
  ///
  /// 为何要区分“有焦点”与“该画环”：鼠标按下可聚焦元素**也会给焦点**
  /// （`MouseDown` 分支），而点一下就在按钮上留一圈边框是不对的 ——
  /// Windows / VSCode 的惯例都是「**焦点环只在键盘导航时出现**」。
  /// 实测：活动栏按钮点一下就带一圈边框（用户报“不要点击时显示边框”）。
  ///
  /// 规则：键盘事件（KeyDown/TextInput，含 Tab 焦点环）置真；鼠标按下置假。
  /// **不改变焦点本身**（键盘派发仍归焦点元素）——只影响“要不要画出来”。
  [[nodiscard]] auto focus_ring_visible() const -> bool override {
    return focus_ring_visible_;
  }
  /// 焦点环可见性变了：把**焦点元素**标脏重绘（环是它画的）。
  void on_focus_ring_changed() override {
    if (focused_ != nullptr) focused_->mark_dirty();
  }
  /// 样式系统的主题真值源（`Element::apply_appearance` 立即落位用）。
  [[nodiscard]] auto host_theme() const -> const Theme* override { return &theme_; }
  /// **主题切换回调**（`Application` 装配时注入；组件经 `host_apply_theme` 触发）。
  ///
  /// 为什么 UiRoot 不直接换 `theme_`：主题名要经 `Application::set_theme_name`
  /// （合成主题/持久化/配置回调）才算真切换——那套逻辑在 app 层。空回调 =
  /// 应用没接（headless 单测里常见），如实返回 false。
  std::function<bool(std::string_view)> theme_applier{};
  auto host_apply_theme(std::string_view name) -> bool override {
    return theme_applier != nullptr && theme_applier(name);
  }
  /// **运行时显示缩放（DPI）**：转给 provider（`Application` 装的）。
  ///
  /// 与剪贴板/子视图同一手法——`UiRoot` 不认识 `shell::Backend`，只持三个
  /// `std::function`；没装时全部**如实降级**（不支持 / 1.0 / false），
  /// 于是离屏渲染与单测桩宿主一行都不用改。
  [[nodiscard]] auto host_scale_supported() const -> bool override {
    return scale_supported_ ? scale_supported_() : false;
  }
  [[nodiscard]] auto host_device_scale() const -> float override {
    return scale_getter_ ? scale_getter_() : 1.0f;
  }
  auto host_set_device_scale(float scale) -> bool override {
    return scale_setter_ ? scale_setter_(scale) : false;
  }
  /// 装 DPI provider（`Application` 在 `start()` 里接上；`nullptr` 即卸载）。
  void set_device_scale_providers(std::function<bool()> supported,
                                  std::function<float()> getter,
                                  std::function<bool(float)> setter) {
    scale_supported_ = std::move(supported);
    scale_getter_ = std::move(getter);
    scale_setter_ = std::move(setter);
  }
  /// 浮层挂/摘转发：组件能自弹模态（主题选择器）而不必让每个应用手接 overlay 回调。
  auto host_add_overlay(std::unique_ptr<Element> overlay, OverlayLayout layout) -> bool override {
    if (overlay == nullptr) return false;
    add_overlay(std::move(overlay), layout);
    return true;
  }
  auto host_remove_overlay(Element* overlay) -> bool override {
    if (overlay_at(0) == nullptr) return false;   // 一个都没挂：不在场
    remove_overlay(overlay);
    return true;
  }
  /// 焦点环可见性（**只在键盘导航时为真**；见 `focus_ring_visible()` 的说明）。
  /// 写入方只有 `UiRoot` 的事件分支——写的时候顺带把焦点元素标脏。
  void set_focus_ring_visible(bool value) {
    if (focus_ring_visible_ == value) return;
    focus_ring_visible_ = value;
    on_focus_ring_changed();
  }
  /// `HostFocus` 的剪贴板实现：转发给 provider（`Application` 装的）。
  /// 没装 provider 时如实返回空串（headless 测试里粘贴路径自然降级，不会抢错）。
  [[nodiscard]] auto host_clipboard_text() -> std::string override {
    return clipboard_provider_ ? clipboard_provider_() : std::string{};
  }
  /// 写侧（2026-10-12 补齐，与读侧对称）：转发给写 provider；没装时如实返回 false。
  auto host_set_clipboard_text(std::string_view text) -> bool override {
    return clipboard_write_provider_ ? clipboard_write_provider_(text) : false;
  }
  /// 装剪贴板 provider（`Application` 在拿到 backend 后接上；无头后端可不装）。
  void set_clipboard_provider(std::function<std::string()> provider) {
    clipboard_provider_ = std::move(provider);
  }
  /// 装剪贴板**写** provider（同上；读/写分开装配——两者失败语义不同，
  /// 读失败降级空串、写失败要如实上报 false）。
  void set_clipboard_write_provider(std::function<bool(std::string_view)> provider) {
    clipboard_write_provider_ = std::move(provider);
  }
  /// 剪贴板**能力位**：是否装了读/写 provider。
  ///
  /// 为何需要单独一个位：`host_clipboard_text()` 在“没装 provider”与
  /// “装了但剪贴板为空”两种情况下**都返回空串**。验证脚本必须能分辨这两件事——
  /// 否则“这个后端根本没有剪贴板”会被当成“剪贴板刚好是空的”而静默通过。
  [[nodiscard]] auto clipboard_available() const noexcept -> bool {
    return clipboard_provider_ != nullptr;
  }
  [[nodiscard]] auto clipboard_writable() const noexcept -> bool {
    return clipboard_write_provider_ != nullptr;
  }

  // ── 剪贴板图片（2026-12-01 补齐）──
  //
  // 与文本侧同一套 provider 手法：`UiRoot` 不认识 `shell::Backend`，只持
  // `std::function`。读失败返回**空 vector**（同文本侧“降级为空串”）：
  // 组件只需知道“没拿到图”，具体原因在后端侧上报日志。
  //
  // 为何不回 `Result`：`HostFocus` 是组件层接口，不该把 `shell` 的错误码体系
  // 带进 UI 层。
  [[nodiscard]] auto host_clipboard_image_png() -> std::vector<std::uint8_t> override {
    return clipboard_image_provider_ ? clipboard_image_provider_() : std::vector<std::uint8_t>{};
  }
  auto host_set_clipboard_image_png(std::span<const std::uint8_t> png) -> bool override {
    return clipboard_image_write_provider_ ? clipboard_image_write_provider_(png) : false;
  }
  void set_clipboard_image_provider(std::function<std::vector<std::uint8_t>()> provider) {
    clipboard_image_provider_ = std::move(provider);
  }
  void set_clipboard_image_write_provider(
      std::function<bool(std::span<const std::uint8_t>)> provider) {
    clipboard_image_write_provider_ = std::move(provider);
  }
  /// 宿主**有没有**读剪贴板图片的能力（与文本侧分开问）。
  [[nodiscard]] auto clipboard_image_available() const noexcept -> bool {
    return clipboard_image_provider_ != nullptr;
  }

  // ── 剪贴板富文本（读侧）──
  //
  // 与图片侧同一套 provider 手法。为何需要它：`set_clipboard_rich_text` 会
  // **同时写富文本与纯文本两份格式**（为了适应两类粘贴方），而要验证
  // “两份都在”就必须能分别读回两条轨——只看文本轨区分不了
  // “富文本也写了”与“只写了纯文本”。
  //
  // 返回 `(kind, content)`：`kind` 空 = 没有富文本（与图片侧“空 vector”同姿态：
  // 失败/没有 都降级为“没拿到”，具体原因由后端侧上报）。
  [[nodiscard]] auto host_clipboard_rich_text() -> std::pair<std::string, std::string> {
    return clipboard_rich_provider_ ? clipboard_rich_provider_()
                                    : std::pair<std::string, std::string>{};
  }
  void set_clipboard_rich_provider(
      std::function<std::pair<std::string, std::string>()> provider) {
    clipboard_rich_provider_ = std::move(provider);
  }
  [[nodiscard]] auto clipboard_rich_available() const noexcept -> bool {
    return clipboard_rich_provider_ != nullptr;
  }

  // ── 原生子窗口嵌入：转给 provider（`Application` 装的）──
  //
  // 与剪贴板同一手法：`UiRoot` 不认识 `shell::Backend`，只持三个
  // `std::function`。没装时全部**如实降级**（`false` / 空操作），于是
  // 离屏渲染、无头测试、桩宿主都不需要任何额外装配。

  [[nodiscard]] auto host_supports_child_view() const -> bool override {
    return child_view_supported_ ? child_view_supported_() : false;
  }
  auto host_adopt_child_view(void* child, math::Rect bounds) -> bool override {
    return child_view_adopt_ ? child_view_adopt_(child, bounds) : false;
  }
  void host_sync_child_view(void* child, math::Rect bounds, math::Rect clip) override {
    if (child_view_sync_) child_view_sync_(child, bounds, clip);
  }
  void host_dismiss_child_view(void* child) override {
    if (child_view_dismiss_) child_view_dismiss_(child);
  }
  [[nodiscard]] auto host_child_view_probe() const -> ChildViewProbe override {
    return child_view_probe_ ? child_view_probe_() : ChildViewProbe{};
  }

  /// 装原生子窗口 provider（`Application` 在拿到 backend 后接上）。
  void set_child_view_providers(std::function<bool()> supported,
                                std::function<bool(void*, math::Rect)> adopt,
                                std::function<void(void*, math::Rect, math::Rect)> sync,
                                std::function<void(void*)> dismiss,
                                std::function<ChildViewProbe()> probe) {
    child_view_supported_ = std::move(supported);
    child_view_adopt_ = std::move(adopt);
    child_view_sync_ = std::move(sync);
    child_view_dismiss_ = std::move(dismiss);
    child_view_probe_ = std::move(probe);
  }

  // ── 嵌入浏览器：转给端口（`Application` 装的）──
  //
  // 比原生子窗口更简单：因为它是一个**接口指针**而不是五个回调。
  // 没装时为 `nullptr`，组件的每个动作都走默认降级（`Unsupported`）。

  [[nodiscard]] auto host_webview_port() const -> WebViewPort* override {
    return webview_port_;
  }

  /// 装嵌入浏览器端口（`Application` 在拿到后端后接上）；传 `nullptr` 即卸载。
  ///
  /// **不拥有**它：生命周期由 `Application` 管（它比 `UiRoot` 活得长）。
  void set_webview_port(WebViewPort* port) { webview_port_ = port; }

  /// 把一批页面事件派给树里所有 `WebView` 组件（由 `Application` 在帧循环里调）。
  ///
  /// ## 为何事件需要过 `UiRoot` 而不是直接从端口推给组件
  ///
  /// 一个端口可能被**多个** `WebView` 组件共用（同一个窗口里两个嵌入区），而
  /// 当前实现只有一个页面对象（`WebView2` 一个 controller 对一个页面）。
  /// 事件本身不带“属于哪个组件”的信息，所以策略是：**派给全部活着的 `WebView`**，
  /// 由组件自己用 `state().url` 等判据决定要不要理会（它们的 `ready/title` 都读自同一源，
  /// 所以多派一份不会造成不一致；而漏派会让“标题变了但界面不动”）。
  ///
  /// 实现在 `ui_root.cpp`（需要遍历树，而元素类型在实现里）。
  void dispatch_webview_events(const std::vector<WebViewEvent>& events);

  /// `HostFocus::host_structure_changed` 的实现：内容树/浮层结构变了，
  /// 命中链就可能变，而指针位置没动——下一帧按最后指针位置重算悬浮/光标。
  ///
  /// 它由 `Element::add_child`/`insert_child`/`remove_child`/`clear_children`
  /// 沿父链上报（见 `Element::notify_structure_changed`）。
  ///
  /// ## 为何必须同时搞掉旧答案
  ///
  /// 光置 `pointer_state_dirty_` 不够：重算时 `update_hover` 开头有
  /// `if (hovered_ == target) return;`。而 `clear_children` + 逐项重建（列表刷新
  /// 的标准写法）里**新元素常拿到刚释放的地址**——`hovered_` 指向的旧地址
  /// “新恰好”就是新实例，比较相等 → 提前返回 → 新实例永远不会收到 HoverIn。
  /// 实测症状：相期的卡片刷新后，“悬停才显示”的控件一直不出来；
  /// 屏上看起来“悬浮还在”（因为那个位置真有东西），实际是另一个对象的地址。
  ///
  /// 所以这里把“指针上一次命中”的答案（`hovered_` 与整条悬浮链）**作废**：
  /// 它们描述的是旧树上的命中，结构变了就不再成立，也不能靠“还在不在树上”去辨
  ///（地址复用让那个判据失效）。下一帧重算会从新树上重建一份。
  void host_structure_changed(bool removed) override {
    // 命中链可能整体作废。
    //
    // ## 为何光置脏不够
    //
    // 重算时 `update_hover` 开头有 `if (hovered_ == target) return;`。而
    // `clear_children` + 逐项重建（列表刷新的标准写法）里**新元素常拿到刚释放的
    // 地址**——`hovered_` 指向的旧地址“恰好”就是新实例，比较相等 → 提前返回
    // → 新实例永远收不到 HoverIn。实测症状：相期的卡片刷新后，“悬停才显示”
    // 的控件一直不出来；屏上看着“悬浮还在”，实际是另一个对象的地址。
    //
    // 所以只要**有东西被拿走**，就把“指针上一次命中”的答案（`hovered_` 与整条
    // 悬浮链）作废——它们描述的是旧树上的命中，那个元素已经不存在，也无法靠
    // “还在不在树上”去辨（地址复用让那个判据失效）。下一帧重算会重建一份。
    //
    // 只挂入（`removed == false`）不动作废：往列表里加一张卡不该让指针下现存的
    // 悬浮抖一下（否则每次流式输出都闪一次）。那种情形只需要重算。
    if (removed) {
      hovered_ = nullptr;
      hover_chain_.clear();
      // 提示目标与之同理：声明式重建（`clear_children` + 逐项重建）销毁了旧实例，
      // 而 `hint_target_on_tree_` 仍是上一次 `prune` 的答案（“当时在树上”）。
      // 不在这里失效，`update_hint` 的快路径就会拿**已释放**的指针去读 `hint()`
      // ——实测 ASan 报在 `live_hint_target()`（heap-use-after-free）。
      //
      // 只作废“在树上”这个事实，**保留** `hint_target_` 的指针值不碰（不去解引用、
      // 也不清 id 与计时）：按 id 重新定位是下一帧 `live_hint_target()` 的事，
      // 而计时一清，声明式界面每帧重组都会重新等延时（实测：气泡一直不出来）。
      hint_target_on_tree_ = false;
    }
    pointer_state_dirty_ = true;
  }
  /// 当前焦点元素（**调用前会清理悬垂指针**，树里已不在则返回 `nullptr`）。
  [[nodiscard]] auto focused() -> Element*;
  void focus_next(bool backwards = false);

  /// 悬停提示（气泡）的当前状态——自动化/测试的**可断言面**。
  [[nodiscard]] auto hint_text() const -> std::string { return hint_text_cache_; }
  [[nodiscard]] auto hint_visible() const noexcept -> bool { return hint_visible_; }
  /// 悬停延时（毫秒；0 = 立刻弹）。默认 450ms——与系统惯例同量级：
  /// 太短会在“鼠标扫过一排按钮”时闪出一堆气泡，太长又让人以为没提示。
  /// 实例级覆盖（测试用小延时；应用可以按平台习惯调）。
  void set_hint_delay_ms(int delay_ms) { hint_delay_ms_ = std::max(0, delay_ms); }
  /// 提示计时的推进次数与最后一次 delta（**诊断面**：
  /// “延时到底有没有生效”只能看这两个数——它们直接回答
  /// “推进了几次、每次多少毫秒”，而“气泡什么时候出现”是间接观测量）。
  [[nodiscard]] auto hint_update_calls() const noexcept -> std::uint64_t;
  [[nodiscard]] auto hint_last_delta_ms() const noexcept -> double;
  /// 诊断：`set_hint_target` 的调用/失联/换目标次数（定位“提示不出”用）。
  [[nodiscard]] auto hint_target_calls() const noexcept -> std::uint64_t;
  [[nodiscard]] auto hint_target_null_count() const noexcept -> std::uint64_t;
  [[nodiscard]] auto hint_target_changed_count() const noexcept -> std::uint64_t;
  /// 诊断：`update_hint` 的两个早退分支命中次数（定位“计时不走”用）。
  [[nodiscard]] auto hint_bail_prune_count() const noexcept -> std::uint64_t;
  [[nodiscard]] auto hint_bail_start_count() const noexcept -> std::uint64_t;
  /// 诊断：当前提示起点的单调钟值（0 = 未立）。
  [[nodiscard]] auto hint_start_ns() const noexcept -> std::int64_t { return hint_start_ns_; }
  [[nodiscard]] auto hint_bail_live_count() const noexcept -> std::uint64_t;
  /// 诊断：按 id 也找不到目标（真没了）的次数。
  [[nodiscard]] auto hint_bail_gone_count() const noexcept -> std::uint64_t;
  /// 当前已累计的悬停毫秒数（诊断面：与延时对比即知“等够没有”）。
  [[nodiscard]] auto hint_elapsed_ms() const noexcept -> double { return hint_elapsed_ms_; }
  [[nodiscard]] auto hint_delay_ms() const noexcept -> int { return hint_delay_ms_; }

  /// 当前**焦点环是否应该画出来**（键盘导航语义）。
  ///
  /// 为何要区分“有焦点”与“该画环”：鼠标按下可聚焦元素**也会给焦点**
  /// （`MouseDown` 分支），而点一下就在按钮上留一圈边框是不对的 ——
  /// Windows / VSCode 的惯例都是「**焦点环只在键盘导航时出现**」。
  /// 实测：活动栏按钮点一下就带一圈边框（用户报“不要点击时显示边框”）。
  ///
  /// 规则：键盘事件（KeyDown/TextInput，含 Tab 焦点环）置真；鼠标按下置假。
  /// **不改变焦点本身**（键盘派发仍归焦点元素）——只影响“要不要画出来”。
  /// 写入方只有 `UiRoot` 的事件分支（定义在 `HostFocus` 实现那一段里）。

  /// 登记一棵**声明式树的推进回调**（由 `dsl::DeclarativeHost` 构造时自登记、
  /// 析构时落旗标失活）：帧首由 UI 统一推进。
  ///
  /// 为什么需要它：同一个页面可以占**多处树位**（`mount_into` 把声明式树挂到既有元素
  /// 的子位，如标题栏的附属槽）——于是进程里同时存在多棵声明式树，每棵都要在每帧被
  /// “kick”一下才会重组。曾经的做法是**让调用方自己记得**：主循环里写 `host->tick()`；
  /// 漏掉第二棵时，点击命中了、状态也变了，**但面板永远不出现**
  /// （实测：gbcode 菜单与标题栏合并成一行时踩到）。
  ///
  /// 登记后 `tick_declarative_hosts()` 一次推全部——漏不掉，调用方也不必知道有几棵。
  /// 用回调而不是存 `DeclarativeHost*`：`ui_root` 不该反向依赖 `dsl`。
  void register_declarative_host(std::function<bool()> advance);
  [[nodiscard]] auto declarative_host_count() const noexcept -> std::size_t {
    return declarative_hosts_.size();
  }
  /// 推进全部已登记的声明式树（主循环里、`app.tick()` 之前调）。
  /// 回调自己判定“本帧要不要做事”（不脏就返回）——与调用方原先写的
  /// `if (host->dirty()) host->tick()` 同义。
  ///
  /// 返回本次**真的重组了**的树数：调用方据此决定要不要 `request_repaint()`
  /// （帧节拍：重组出了新内容才需要重绘）。
  auto tick_declarative_hosts() -> std::size_t;

  /// 语义树（`tree` 协议；`max_depth == 0` 表示不限）。
  [[nodiscard]] auto semantics(std::uint32_t max_depth = 0) const -> SemanticsNode;
  /// 视觉树（`visual` 协议）。
  [[nodiscard]] auto visual_tree() const -> VisualNode;

  /// 变更计数（每次布局/状态变化自增；控制通道事件与等待逻辑据此判定"已重绘"）。
  [[nodiscard]] auto version() const noexcept -> std::uint64_t { return version_; }
  void bump_version() noexcept { ++version_; }

  /// 登记"这个元素变了"（供 `ui.changed` 事件携带变更 id 清单）。
  ///
  /// 语义边界：登记的是**状态/内容变化**（set/invoke/输入/增删）——不是"重绘"。
  /// 悬浮过渡、光标闪烁这类每帧都在动的视觉变化不该登记（否则事件流会变成逐帧刷屏，
  /// "变更清单"就失去了"哪些元素真的变了"的信噪比）。去重、上限截断（见 kMaxChangedIds）。
  void note_changed(const Element& element);
  /// 取走累积的变更 id 清单（调用后清零；控制通道 `ui.changed` 事件消费）。
  [[nodiscard]] auto take_changed_ids() -> std::vector<ElementId>;

  void mark_dirty_all();
  [[nodiscard]] auto dirty() const noexcept -> bool { return needs_frame(); }
  /// 帧是否需要渲染：布局脏 / 有损坏区待重绘 / 动画续帧 / 定时唤醒到期。
  ///
  /// 与旧语义的差别：动画续帧不再要求"重新布局"（只重画动画元素那块），
  /// 元素级损坏区也计入（增量重绘的输入）；树根上**帧间**登记的损坏区
  /// 直接计入（不再依赖帧首搬运，2026-10-29 修盲区）。
  [[nodiscard]] auto needs_frame() const noexcept -> bool;
  /// 树根上是否有未搬运的损坏区（帧间盲区的补口，见实现处说明）。
  [[nodiscard]] auto tree_damage_pending() const noexcept -> bool;
  /// 上一帧**实际绘制**的元素数（视口剔除后）。诊断与控制通道用。
  [[nodiscard]] auto painted_elements() const noexcept -> std::uint64_t {
    return painted_elements_;
  }
  /// 上一帧重绘的区域（逻辑像素；全量时=整视口）。诊断与控制通道用。
  [[nodiscard]] auto dirty_rect() const noexcept -> math::IntRect { return dirty_rect_; }
  /// 上一帧是否走了**区域重绘**（增量）路径。
  [[nodiscard]] auto last_frame_partial() const noexcept -> bool { return last_frame_partial_; }
  /// 上一帧走整帧的**成因**（机器可读短名；空串 = 局部帧/尚未绘制）。
  ///
  /// 取值：`no_partial_support`（画布不支持局部）/ `damage_empty`（无损坏区，
  /// 被定时唤醒拉起）/ `damage_too_large`（超视口 55%）/ `explicit_full`（显式整帧标记）/
  /// `element_margin_unknown`（元素首次绘制前就标脏：外扩量未知）/ `layout_changed`
  /// （重排后几何真的变了）。
  ///
  /// 为何要把它抛到可观测层：`partial_frame=false` 只说“整帧了”，不说“为什么”。
  /// 六条成因的修法完全不同（改画布 / 改阈值 / 改标脏时机 / 改布局），
  /// 而看不到成因就只能反复改代码重编（一轮 20~30 秒）——实测 gbcode 稳态
  /// 每 500ms 一帧 47ms 整帧重绘，定位它花了多轮实验。
  [[nodiscard]] auto last_full_reason() const -> const std::string& { return last_full_reason_; }
  /// 上一帧“要求整帧”的那个元素（id，退化为类型名；可能为空）。
  [[nodiscard]] auto last_full_culprit() const -> const std::string& { return last_full_culprit_; }
  /// **本帧是否有可上屏的变化**（2026-10-29）：`paint_frame` 走了空帧路径
  ///（损坏区空、无整帧标记——hint 计时等驱动但画面未变）时为 false。
  /// 上层（`Application::render_frame`）据此跳过 present，避免每帧整窗拷贝
  /// 上屏一个没变的画面（WARP 下实测 ~7ms/帧的 CPU 白烧）。
  [[nodiscard]] auto last_frame_presentable() const noexcept -> bool {
    return last_frame_presentable_;
  }
  void clear_dirty() noexcept;

  /// 增量重绘：绘制一帧（自动选择全量/局部），返回是否走了局部路径。
  ///
  /// - 全量：清整屏 → 绘制整树（GPU 画布恒走这条，语义与旧版完全一致）
  /// - 局部（软件画布 + 损坏区可控）：清损坏区 → 推裁剪 → 绘制整树
  ///   （越界元素由 `Element::paint` 的裁剪剔除自动跳过，z 序天然正确）
  ///
  /// 决策与消费都在这里：帧首收集元素上报的损坏区；本帧新产生的（绘制期间的
  /// `request_animation`）留给下一帧。
  auto paint_frame(raster::Surface& canvas) -> bool;

  /// 叠加层排布形态：`Stack`（自上而下堆叠，历史行为）或 `FillViewport`
  /// （铺满视口，由 overlay 自己在 bounds 内定位卡片——模态遮罩/命令面板的标准形态）。
  /// 定义在 `element.hpp`（顶层枚举，`HostFocus` 的浮层接口要用）；这里复用。
  using OverlayLayout = st::ui::OverlayLayout;

  /// 叠加层（对话框 / Toast / 菜单）：绘制在内容之上，事件优先命中。
  /// `layout` 选排布形态：`FillViewport` 时 measure 拿到完整视口约束、arrange 全视口矩形，
  /// 组件在 `arrange` 里自行计算遮罩与卡片（不再需要调用方注入视口尺寸）。
  void add_overlay(std::unique_ptr<Element> overlay, OverlayLayout layout = OverlayLayout::Stack);
  /// 某个浮层的排布形态（不在浮层列表中返回 Stack）。
  [[nodiscard]] auto overlay_layout(const Element* overlay) const -> OverlayLayout;
  [[nodiscard]] auto overlay_count() const noexcept -> std::size_t { return overlays_.size(); }
  [[nodiscard]] auto overlay_at(std::size_t index) const noexcept -> Element*;
  void remove_overlay(Element* overlay);
  void clear_overlays();

  [[nodiscard]] auto render_context() const -> RenderContext;

  /// 收集 content/overlays 根元素上报的损坏区（帧首；含"外扩未知→整帧"标记）。
  void collect_tree_damage();
  /// 帧首推进**时间驱动的视觉状态**（光标闪烁/Toast 倒计时），必须在
  /// `collect_tree_damage` **之前**跑。
  ///
  /// 为何要有（实测驱动，2026-12-03）：`paint_frame` 的次序是
  /// 「推进 → 收集损坏区 → 决定全量/局部 → 绘制」，而光标闪烁旧写法只在
  /// `paint_content`（最后一步）里推进。于是翻转帧的损坏区只能进**下一帧**，
  /// 当前帧看到“有唤醒、零损坏区”，落进「损坏区为空 → 整帧」兜底。
  /// 实测：gbcode 静止时每 500ms 一帧 **47ms 全量重绘**（`full_reason=damage_empty`）。
  ///
  /// 只在上一帧有唤醒点**真的到期**时跑（见 `time_advance_pending_`）。
  void advance_time_driven_states();
  /// 树里是否有元素需要重新布局（根元素上的汇总标记；O(1)）。
  [[nodiscard]] auto tree_layout_dirty() const noexcept -> bool;

  void refresh_cursor(math::Point point);
  /// 直接把光标置为给定形态（只在变化时下发后端）。
  ///
  /// 与 `refresh_cursor` 的分工：那边“按位置解析”，这边“给定目标值”——
  /// 清理路径（WindowLeave/失活）没有位置可解析，只需要复位 Arrow。
  void apply_cursor(MouseCursor cursor);
  /// 把焦点元素的文本插入点上报给宿主（只在几何变化时）。
  ///
  /// 调用时机：焦点元素处理完键/文本/组合事件之后，以及焦点切换后——
  /// 这三处是“光标可能跑到别处”的全部来源。
  void publish_ime_caret();
  /// 当前生效的指针形态（控制通道只读属性 / 测试断言 / 拖拽锁定判断）。
  [[nodiscard]] auto cursor() const noexcept -> MouseCursor { return cursor_; }
  /// 指针变化时的出口（宿主注入为 `Backend::set_cursor` 的转发）。
  ///
  /// 为何用回调而不是让 UiRoot 持有 `shell::Backend*`：`ui` 层不依赖 `shell` 层
  ///（依赖方向是 shell → ui）。用回调把这件事留在装配处（`app`），
  /// UI 层只知道“光标变了要通知一声”。
  ///
  /// 不注入时（单测/无头）什么也不发生——与 `text_port_` 同一姿态。
  std::function<void(MouseCursor)> cursor_sink{};
  /// 文本插入点变化的出口（宿主注入为 `Backend::set_ime_caret` 的转发）。
  ///
  /// 与 `cursor_sink` 同一姿态：`ui` 层不知道后端存在，只负责“焦点元素的光标
  /// 位置变了，说一声”——输入法的候选窗贴在哪里是后端的事。
  ///
  /// 只在**几何真的变了**才调（同 `apply_cursor` 的纪律）：鼠标在编辑器里移动时
  /// 每帧都会走这条路径，无条件上报等于每帧做一次 `ImmSetCandidateWindow`。
  /// 第二参数是插入点的**字符偏移**（`IMECHARPOSITION::dwCharPos` 用；0 = 行首）。
  std::function<void(math::Rect, std::size_t)> ime_caret_sink{};
 private:
  void assign_ids(Element& element, const std::string& prefix);
  /// 回收"派发或绘制期间摘除的叠加层"（延迟析构的墓场）。
  void reap_overlays();
  /// 逐个绘制叠加层，并在对象之间回收墓场。
  ///
  /// 单独抽出来是因为 **叠加层的 `paint` 可以摘除自己**（`Toast` 到期），
  /// 那时 `remove_overlay` 必须延后释放，而延后就得有人在绘完当前对象之后回收。
  void paint_overlays(const RenderContext& context, raster::Surface& canvas);
  /// 把宿主契约（`this`，作为 `HostFocus`）写到整棵子树（`Element::set_host`）。
  /// 子组件据此请求焦点，同时保持 `element.hpp` 不反向依赖 `ui_root.hpp`。
  void wire_owner(Element& element);
  void layout_subtree(Element& element, math::Rect rect);
  void paint_subtree(const RenderContext& context, Element& element, raster::Surface& canvas);
  /// 绘制后汇总"还有元素在过渡中"（决定要不要再给一帧）。
  void collect_animation_requests();
  /// 清空树根上残留的损坏区（不搬运——调用方已在本帧画出它们）。
  ///
  /// 见 `paint_frame` 尾部的说明：本帧绘制期产生的 damage 会被
  /// `tree_damage_pending()` 误读成"帧间新变更"，残留会令 `dirty()` 恒真。
  /// 但注意：这只清**树根元素**的 extras 残留（帧首 `collect_tree_damage`
  /// 搬完后的余量），元素自身新增的（绘制中 `request_animation`）仍留给
  /// 下一帧帧首——两条路径互不干扰。
  void take_root_damage() noexcept;
  [[nodiscard]] auto hit_test_subtree(Element& element, math::Point point) -> Element*;
  [[nodiscard]] auto dispatch_to(Element& element, Event& event) -> bool;
  /// `node` 是否仍在本 root 的内容树/浮层里（悬垂安全阀）。
  ///
  /// 存在的理由：事件回调里改 State 会触发声明式重组，**旧元素被销毁重建**，
  /// 而事件观察者与冒泡链拿的都是裸引用——直接传就是 use-after-free
  ///（实测：点变更项的“暂存”钮后程序崩溃）。
  [[nodiscard]] auto is_alive(const Element& node) const -> bool;
  /// 清掉已不在树上的 `focused_` / `hovered_` / `pressed_`。
  ///
  /// 存在的理由：它们是裸指针，而元素能被移除并销毁（列表按数据刷新、页面替换）。
  /// 元件从树上摘下时无法通知到这里（`Element` 没有 root 反指），因此采用
  /// "**用前校验**"：只做**指针比较**、不触碰那块内存——树上找不到就说明它已经死了，
  /// 置空而不是继续持有（继续持有的话，下一次解引用就是未定义行为）。
  void prune_stale_pointers();
  void collect_focus_order(Element& element, std::vector<Element*>& order);
  /// 悬浮链分发（见 DESIGN.md §5.0.2「悬浮链」）：对离开旧链/进入新链的元素
  /// 逐一发 HoverOut/HoverIn。**直达、不冒泡**（祖先后代各收各的，不重复）。
  void send_hover_chain_events(const std::vector<Element*>& leaving,
                               const std::vector<Element*>& entering);
  void update_hover(Element* target);

  /// 浮层键盘下钻：深度优先（后声明者优先）找**第一个能处理**该键的节点，
  /// 子树都不处理再问 `root` 自身。浮层容器（铺满视口的声明式宿主）自己不认键，
  /// 真正的面板在子树里——见 `dispatch` 的模态分支注释。
  auto dispatch_key_into(Element* root, Event& event) -> bool;

  Theme theme_{};
  std::unique_ptr<Element> content_{};
  std::vector<std::unique_ptr<Element>> overlays_{};
  /// 与 `overlays_` 同序的排布形态。
  std::vector<OverlayLayout> overlay_layouts_{};
  /// 事件分发期间被摘除的叠加层（**延迟析构**）。
  ///
  /// 分发栈里可能还持着该子树内元素的裸指针（`dispatch_to` 沿 `parent()` 链回溯），
  /// 立即释放就是 use-after-free（实测 SIGSEGV）。用 `dispatching_` 标记 +
  /// 分发末尾 `reap_overlays()` 统一回收。
  std::vector<std::unique_ptr<Element>> graveyard_{};
  /// 事件派发期间被**重组移除的内容树子树**（延迟析构）。
  ///
  /// 为何与 `graveyard_` 分开：那个是“叠加层摘除”，这个是“声明式重组的裁剪”——
  /// 两者的释放时机相同（派发结束）但回收路径不同（这里由 Composer 交进来）。
  /// 为何不能立即释放（实测 SIGSEGV，2026-11-05）：
  /// 点击回调里改 `State` → 标脏 → 同一轮派发内重组 → 旧元素 `remove_child`
  /// 返回后立即析构，而 `dispatch_to` 的冒泡链/事件观察者还拿着它的裸引用。
  /// 症状：点变更项的“暂存”钮后程序崩溃。
  std::vector<std::unique_ptr<Element>> decl_graveyard_{};
  bool dispatching_{false};

 public:
  /// 把一个被重组裁掉的子树交给 root 延后到派发结束再释放（派发期内部用）。
  ///
  /// 不在派发期时**立即析构**（不积压）：无人在栈上持它的引用，早点释放更好。
  void retire_subtree(std::unique_ptr<Element> subtree) {
    if (subtree == nullptr) return;
    if (dispatching_) {
      decl_graveyard_.push_back(std::move(subtree));
      return;
    }
    subtree.reset();
  }
  /// 回收重组墓场（派发结束/下一帧帧首调；幂等）。
  void reap_decl_graveyard() { decl_graveyard_.clear(); }

 private:
  /// 是否正在绘制叠加层（`paint_overlays` 置位）。
  /// 与 `dispatching_` 并列：摘除发生在**绘制**里时同样要延后释放，
  /// 否则当前对象的 `paint` 栈帧还在用 `this`（use-after-free，ASan 有现场）。
  bool painting_overlays_{false};
  const TextPort* text_port_{nullptr};
  math::Size viewport_{1280.0f, 720.0f};
  Element* focused_{nullptr};
  /// 共享悬停提示气泡（**只有一个**：悬停的对象每次至多一个，
  /// 每个元素自建气泡会让几百个图标按钮带几百个隐藏子元素）。
  /// 所有权在 `overlays_`（经 `add_overlay`）；这里只留**裸指针**观察。
  ///
  /// 为何不留 `unique_ptr` 成员：“插进叠加层就交出了所有权”，留一个
  /// `unique_ptr` 就会变成**双重持有**（析构两次）。裸指针 + `prune` 校验
  /// 与 `focused_`/`hovered_` 同一套契约（都是“树上的观察者”）。
  /// 类型用基类指针：本头文件不必知道 `Tooltip` 是谁（少一个包含依赖），
  /// 而它只承担“显示/隐藏、给文本与目标矩形”这几个动作。
  Element* hint_bubble_raw_{nullptr};
  Element* hint_target_{nullptr};       ///< 当前悬停的、带提示的元素
  /// 目标的 **id**：声明式界面每帧重组会**销毁重建**元素，裸指针随时可能悬垂
  ///（`hint_target_->hint()` 读到空串 → 当成“没提示”直接 hide，计时跟着清零）。
  /// 存 id 就能在需要时从树上重新定位——id 是声明式稳定不变量，指针不是。
  std::string hint_target_id_{};
  /// `hint_target_` 当前是否**确实在这棵树上**（由 `prune_stale_pointers` 写入）。
  ///
  /// `live_hint_target()` 的快路径要解引用 `hint_target_`，而它的调用点在
  /// `prune_stale_pointers()` **之前**——没有这个标志就只能两种选择：
  /// 每次悬停都全树遍历（贵），或者盲解引用悬垂指针（实测 ASan 报 UAF）。
  /// 声明式每帧重组会 `clear_children()` 销毁元素，所以后者不是理论风险。
  bool hint_target_on_tree_{false};
  /// 按 id 取当前目标（悬垂时返回 nullptr）。
  [[nodiscard]] auto live_hint_target() -> Element*;
  std::string hint_text_cache_{};       ///< 当前气泡文本（可断言面）
  double hint_elapsed_ms_{0.0};         ///< 悬停已持续多久（与延时比）
  bool hint_visible_{false};
  /// 悬停提示的出现延时（毫秒）。
  /// 450 → **280**（用户 2026-10-22：“悬浮提示出来的太慢了”）：
  /// 450ms 是桌面平台的“保险值”（防止扫过一排图标时连弹），但实测本应用的
  /// 提示是**共享气泡**（同时只会有一个）+ 鼠标真停在控件上才计时，
  /// 所以不需要那么保守。280ms 仍在“不是一碰就弹”的区间，但明显地跟手。
  /// 调低到 <150ms 会开始出现“划过就闪”的干扰。
  int hint_delay_ms_{280};
  /// 悬停开始的**单调钟**时间戳（纳秒，`st::time::now_ns` 同源）。
  ///
  /// 用它**直接算已悬停时长**，而不是每帧累加间隔——后者在丢帧/卡顿时会漂移
  ///（实测同一控件三次 322/389/627ms），且空闲不重绘时根本不走。见 `update_hint`。
  std::int64_t hint_start_ns_{0};
  /// 指针“失联”（落在无 hint 节点上）的起始时刻；0 = 未失联。
  ///
  /// 用于**去抖**：云桌面指针会在控件间隙里抖动，严格“离开即收”会让气泡闪。
  /// 只有持续失联 ≥ `kHintLeaveGraceMs` 才真收起。见 `set_hint_target`。
  std::int64_t hint_lost_ns_{0};
  /// 气泡**刚显示**的时刻（秒，单调钟）；0 = 未显示。
  ///
  /// 用于“最短保持期”（见 `kHintMinVisibleMs`）：云桌面下 `hovered` 很快回落，
  /// 不粘滞一下气泡根本看不清。
  std::int64_t hint_shown_ns_{0};
  /// 上一次推进提示时看到的 `time_seconds_`（算帧间隔；不引入新时钟）。
  double hint_time_seconds_{0.0};
  /// 悬停刚发生、下一帧**先立基准再计时**（见 `set_hint_target`）。
  bool hint_base_pending_{false};

  /// 悬停对象变了：重开计时（没延时就直接弹）。
  void set_hint_target(Element* target);
  /// 推进提示计时（每帧/每次事件调用）；到点就插气泡并摆位。
  void update_hint(double delta_ms);
  /// 收起提示（移开/点击/按键/切页都调）。
  void hide_hint();

  /// 按 `point` 重新解析该显示的指针形态并下发给后端。
  ///
  /// 解析规则（**逐级向上回退**，这是本机制的核心）：
  /// 1. `hit_test_pointer_move` 找到最内层命中的元素；
  /// 2. 沿 `parent` 链向上，第一个 `cursor_at(point)` 返回非 Arrow 的就是它；
  /// 3. 都没有 → Arrow。
  ///
  /// 为何要回退而不是只看命中元素：`cursor_at` 返回 Arrow 有两种含义——
  /// “我这一块就要箭头”与“我这里没意见”。若不回退，一个没声明光标的容器
  /// 会把它里面的按钮（Hand）盖成箭头。回退让**只有最具体的那层**说了算。
  ///
  /// 只在**变化时**才调后端：`SetCursor` 是每次鼠标移动都跑的路径，
  /// 无脑调用会把消息泵的 CPU 白烧掉。
  /// 焦点环是否可见（**默认真**：没有过任何鼠标交互时按“该画”算）。
  ///
  /// 为何默认真：这与浏览器 `:focus-visible` 的启发式一致——**程序化聚焦**
  /// （代码 `set_focus`、初始聚焦）按“最近一次输入是键盘（或还没输过）”处理；
  /// 只有**鼠标按下**才把它按下去。默认假会让所有“程序化聚焦后断言环在”的
  /// 既有回归（滑块/开关/下拉/标签…）全部变红，也会让离屏/测试渲染的观感改变。
  bool focus_ring_visible_{true};
  Element* hovered_{nullptr};
  /// 指针所在位置的元素链（命中元素沿 parent 到根）——悬浮态的**真值源**。
  ///
  /// 为何要链而不是只有 `hovered_`：一批组件是「自持位置悬浮」（MenuBar 标题
  /// 高亮、TitleBar 按钮、Table 行……命中它们的子区域时链上没有任何被跟踪
  /// 元素），离开通知若只发给被跟踪者，它们永远收不到 HoverOut——出窗、
  /// 失活、甚至只是移到隔壁区域，高亮就残留（gbcode 菜单栏实测）。
  /// 链模型下「谁在指针下面」是 UiRoot 的账，组件只听通知（DOM 的
  /// mouseenter/mouseleave 同款语义）。
  ///
  /// 与 `hovered_`（视觉跟踪，有门控）分工：链负责**通知面**（所有链上元素），
  /// `hovered_` 负责**重绘账**（只跟有视觉反馈的，性能优化 2026-10-29 原样保留）。
  std::vector<Element*> hover_chain_{};
  Element* pressed_{nullptr};
  /// 当前生效的指针形态（上次下发给后端的值）。
  MouseCursor cursor_{MouseCursor::Arrow};
  /// 最近一次上报给宿主的输入法插入点（变化才下发，同 `cursor_`）。
  math::Rect ime_caret_{};
  /// 随插入点一起上报的**字符偏移**（`IMECHARPOSITION::dwCharPos`）。
  ///
  /// 为何要单独记住它：矩形不变而字符序号变的情况真实存在（同行内把光标
  /// 从左移到右，行高不变、x 微变），而输入法需要的是“第几个字符”。
  std::size_t ime_caret_char_offset_{0};
  /// 是否已经下发过一次插入点。
  ///
  /// 为何需要：`ime_caret_` 初值是空矩形，而“当前没有插入点”的**首次**上报值
  /// 也是空矩形——单看相等就当成“无变化”吞掉，于是后端永远没拿到过位置，
  /// 输入法把候选窗放到客户区左上角。
  bool ime_caret_published_{false};
  /// 最近一次 MouseMove 的位置与它是否仍有效。
  ///
  /// 为何要记：悬浮/光标平时只随鼠标事件重算，但有三类时刻**指针不动而命中
  /// 结果已变**——重新激活（浮层被系统动画短暂遮挡后回来）、浮层增删（对话框
  /// 弹出/收起改变了命中链）、拖拽结束（拖拽期间 hover 被锁定）。这些时刻
  /// 用它重算，才能让悬浮态与光标跟上界面实际状态。
  ///
  /// `has_pointer_ == false` 表示指针不在窗口内（出窗/失活时置假）：那时坐标
  /// 不代表“现在在哪”，重算没有意义，等后端合成的新 MouseMove 重建。
  math::Point last_pointer_{};
  bool has_pointer_{false};
  /// 指针态需要重算（浮层增删/内容替换置位；下一帧布局后消费）。
  ///
  /// 为何不在置位处直接算：叠加层刚 add 时布局还没跑，命中算出来的是旧几何；
  /// 挂到帧首（`layout()` 之后）才算，语义才是“按新几何重算”。
  bool pointer_state_dirty_{false};
  /// 本次按下时的指针位置（与 `pressed_` 同生命周期）。
  ///
  /// 用途：区分「点击」与「拖动后的释放」——后端在 `LBUTTONUP` 后无条件补发 `Click`
  ///（见 `platform_win32.cpp`），而 `Click` 分支的兜底 `activate()` 会把拖动过的松手
  /// 误当成激活（实测：拖 SplitView 手柄松手 → `activate()` → 比例归位 0.5，
  /// 表现为“面板拖动后回弹到一半”）。阈值判定见 `dispatch` 的 `Click` 分支。
  math::Point pressed_at_{};
  /// 「最近一次按放」是否拖动过（`MouseUp` 时结算，`Click` 分支消费后复位）。
  ///
  /// 为什么不直接在 Click 里比对 `pressed_at_`：后端补发的 Click 到达时 `pressed_`
  /// 已清空；而**只有 Click、没有 down/up**的派发（控制通道 `input.mouse{kind:"click"}`、
  /// 单测夹具）里 `pressed_at_` 是无效默认值——直接比对会把普通点击误判成拖动（实测踩到）。
  bool last_release_dragged_{false};
  /// **本次按放的归属**（MouseDown 时锁定，随后的 Click 消费后清空）。
  ///
  /// 为何需要：后端在 `LBUTTONUP` 之后**无条件补发一个 Click**，而有些按放会在
  /// 按下与 Click 之间**改变几何**（点最大化 → 窗口重排 → 标题栏按钮整体右移）。
  /// Click 若按落点重新命中，就会落到新位置上的**另一个控件**并把它 `activate()`。
  /// 实测（用户 2026-11-08）：「gallery 点最大化，DPI 从 1.5x 变成 2x」——同一个逻辑点
  /// (2286.3, 17.0) 在窗口化布局里够不着任何按钮，窗口一放大就落进「DPI 1.5x」
  /// 的 bounds `[2193.3, 2293.8]`。
  ///
  /// 只在**有先导 down/up** 时才有值；无先导的 Click（控制通道
  /// `input.mouse{kind:"click"}`、单测夹具）仍走按位置命中——那是协议语义。
  Element* mouse_down_target_{nullptr};
  /// 本次按放是否**属于一个已被摘除的浮层**（关闭面板的那一下）。
  ///
  /// ## 为何必须有它（2026-11-29 实测的真实缺陷）
  ///
  /// 弹窗的“点面板外关闭”是一个**按放**（`MouseDown → MouseUp → Click`），
  /// 而 `on_close` 会当场 `remove_overlay`，于是实测得到：
  ///
  /// ```
  /// down : hit=dpi-popup      handled=true   ← 浮层还在，它消费了并请求关闭
  /// up   : hit=nav-components handled=false  ← 浮层已不在树上，回落到下层导航
  /// click: hit=nav-components handled=true   ← 下层导航被 activate → 切页
  /// ```
  ///
  /// 用户只是“点外面把弹窗关掉”，却顺手切了页面。只消费 down 不够：
  /// **后两个事件已经找不到那个浮层了**（它被摘除了），谁也拦不住。
  ///
  /// 所以在 `MouseDown` 被浮层（或它的拦截层）消费时置位，在 `MouseUp` 与
  /// 后续点击族上**丢弃**这两个事件（不派发，但报 `handled=true`——
  /// 它们确实属于一次“关闭手势”）。
  bool press_consumed_by_overlay_{false};
  /// 「拖动过」的位移阈值（逻辑 px）：超过它就不再把这次松手当点击。
  ///
  /// 取手柄命中区的同一量级（SplitView 手柄 8px）：太小会把手抖误判成拖动
  ///（拖选/拖拽都会中招），太大则小幅拖动仍触发激活。命中区的一半是实测最佳平衡。
  static constexpr float kDragThreshold{4.0f};
  /// 帧内指针移动的合并器（见 `input_coalescer.hpp`）。
  ///
  /// 只在**未按下**时使用（拖拽期间每次移动都要派发——那是连续几何，合并会断笔）。
  InputCoalescer moves_{};
  EventObserver event_observer_{};
  /// 全局快捷键表（后注册优先）。
  struct ShortcutEntry {
    Shortcut mods{};
    std::function<bool()> handler{};
  };
  std::vector<std::pair<std::string, ShortcutEntry>> shortcuts_{};
  /// 剪贴板 provider（`set_clipboard_provider` 装入；空 = 无剪贴板能力）。
  std::function<std::string()> clipboard_provider_{};
  /// 剪贴板**写** provider（`set_clipboard_write_provider` 装入；空 = 无写能力）。
  std::function<bool(std::string_view)> clipboard_write_provider_{};
  /// 剪贴板**图片**读/写 provider（空 = 无图能力；见 `host_clipboard_image_png`）。
  std::function<std::vector<std::uint8_t>()> clipboard_image_provider_{};
  std::function<bool(std::span<const std::uint8_t>)> clipboard_image_write_provider_{};
  /// 剪贴板**富文本**读 provider（空 = 无此能力；见 `host_clipboard_rich_text`）。
  std::function<std::pair<std::string, std::string>()> clipboard_rich_provider_{};
  /// 运行时显示缩放 provider（`set_device_scale_providers` 装入；空 = 该能力不可用）。
  std::function<bool()> scale_supported_{};
  std::function<float()> scale_getter_{};
  std::function<bool(float)> scale_setter_{};
  /// 原生子窗口 provider（`set_child_view_providers` 装入；空 = 该能力不可用）。
  std::function<bool()> child_view_supported_{};
  std::function<bool(void*, math::Rect)> child_view_adopt_{};
  std::function<void(void*, math::Rect, math::Rect)> child_view_sync_{};
  std::function<void(void*)> child_view_dismiss_{};
  std::function<ChildViewProbe()> child_view_probe_{};
  /// 嵌入浏览器端口（`set_webview_port` 装入；`nullptr` = 该能力不可用）。非拥有。
  WebViewPort* webview_port_{nullptr};
  /// 已登记的声明式树推进回调（见 `register_declarative_host`）。
  /// 回调返回 true 表示“本帧真的重组了”（用于统计重组次数）。
  std::vector<std::function<bool()>> declarative_hosts_{};
  /// 上限：单帧变更清单超过它即截断——事件流是对"改了什么"的提示，
  /// 不是全量日志；无界清单会把一次批量操作变成巨型事件帧。
  static constexpr std::size_t kMaxChangedIds = 64;
  std::vector<ElementId> changed_ids_{};   ///< 累积的变更元素 id（见 note_changed）
  std::uint64_t version_{1};
  /// 主题内容版本（与 `version_` 无关：后者是树版本，任何状态变更都 bump）。
  /// 只在 `set_theme` 里递增——所有主题写入路径都收敛到那里
  ///（`Application::set_theme_mode` / `set_theme_name` / `apply_theme_overrides`
  /// 均调 `root_.set_theme(...)`）。从 `1` 起：`0` 是元素侧“从未应用过”的保留值。
  std::uint64_t theme_version_{1};
  /// 需要重新布局（mark_dirty_all 置位；布局跑过后清）。
  bool dirty_{true};
  std::uint64_t painted_elements_{0};
  /// 本次绘制后是否还有元素在过渡中（由 `collect_animation_requests` 填）。
  bool animation_pending_{false};
  /// 上一帧之后仍需下一帧（动画续帧；clear_dirty 时从 animation_pending_ 滚动）。
  bool followup_{false};
  /// 最近的定时唤醒时刻（单调秒；< 0 = 无）。
  ///
  /// 与 `followup_` 的分工：那是"连续动画要下一帧"（时间不定，必须马上续），
  /// 这是"到点才要帧"（闪烁/倒计时）——`needs_frame()` 在时刻未到时**不**因它置真，
  /// 帧循环只拿它夹空闲等待的时长（`next_wake_in_ms`）。
  double wake_at_{-1.0};
  /// 累积损坏区（逻辑像素）与"整帧"标记（帧首消费，绘制期间新记录的留给下一帧）。
  ///
  /// ## 为何是**多个矩形**而不是一个包围盒（2026-12-04）
  ///
  /// 旧实现把所有上报 `union_with` 成一个矩形。问题：一次输入往往只改动几个
  /// **相距很远**的小块（标题栏文字、侧栏标题、底部状态栏），它们的**包围盒**
  /// 就是整屏——于是 `damage_too_large`（超过视口 55%）退化成整帧。
  /// 实测（gbcode 单字符输入）：全部上报只有 **5 次**（4 个 Text + 1 个 TitleBar），
  /// 但它们分别落在 y=42/92/114/692 与 x=52/60/200——包围盒 = 1280×720 = 整屏。
  ///
  /// 代价是绘制时要逐个剪裁（每个矩形一次 `push_clip_rect` + 清底），
  /// 但那次遍历里越界分支全部 O(1) 跳过，总成本仍远低于整帧。
  std::vector<math::Rect> pending_damage_list_{};
  math::Rect pending_damage_{};
  bool pending_full_{true};
  /// 本帧「整帧」是否由**重排后几何真的变了**引起（`layout` 尾部置位；
  /// 帧首消费）。与 `last_full_culprit_` 一起分辨整帧成因。
  bool layout_forced_full_{false};
  /// 上一帧重绘区域/是否局部（诊断用）。
  math::IntRect dirty_rect_{};
  bool last_frame_partial_{false};
  /// 上一帧走整帧的**成因**（空串 = 局部帧或还没画过）。
  std::string last_full_reason_{};
  /// 上一帧“想要整帧”的那个元素（id 或类型；可能为空）。
  std::string last_full_culprit_{};
  /// 本帧是否真的有可上屏的变化（空帧 = false；见 `last_frame_presentable`）。
  bool last_frame_presentable_{true};
  double time_seconds_{0.0};
};

}  // namespace st::ui
