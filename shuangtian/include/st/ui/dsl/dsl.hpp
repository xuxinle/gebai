#pragma once

/// 声明式 UI：组件（Component）+ 状态（State）+ 重组器（Composer）。
///
/// 对标 Jetpack Compose（remember/mutableStateOf/重组）与鸿蒙 ArkTS（@Component/@State/build）。
/// 形态：
/// ```cpp
/// struct CounterPage : dsl::Component {
///   dsl::State<int> count{0};                     // ≈ @State count = 0
///   void build(dsl::Composer& c) override;        // ≈ build()
/// };
/// dsl::mount(app, std::make_shared<CounterPage>());
/// ```
///
/// 三条铁律（与 docs/declarative.md 的不变式一致）：
/// 1. 真值树唯一——DSL 产出的修改全部经 `ui::apply_properties`/元素树 API 落地；
/// 2. 一套语义——`tree`/`get`/`set`/`invoke` 对 DSL 元素照常可用；
/// 3. 不挂即零开销——不 mount 声明式根时帧循环无任何额外成本。

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "st/core/print.hpp"
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

// 本头对 `Json` 只用**前向声明**（见 `st/core/json_fwd.hpp`），收益是砍掉每个 TU
// 无条件解析 nlohmann 的代价（实测 -23% 预处理行数）。
//
// ✅ **本头所有声明与模板体都只在前向声明下成立**——`custom<T>` 也不例外：
// 它把 `empty_json_object()`（返回 `const Json&`）直传给 `create_element(const Json&)`，
// 全链都是引用，不需要 `Json` 完整类型。**因此使用 `custom<T>` 的 .cpp 无需额外包含
// `st/core/json.hpp`**（历史上需要过，是因为 `empty_json_object()` 曾按值返回；
// 改为返回引用后该需求从根上消失——理由与实测见 `st/core/json_fwd.hpp` 该函数的注释）。
//
// ⚠ 若将来有人把 `empty_json_object()` 改回按值返回，这里会重新变成硬需求：
// 使用方将在一个塔的模板栈里报 “invalid use of incomplete type … basic_json”，
// 很难反推到本头。详见 `st/core/json_fwd.hpp` 的里注释。
#include "st/core/json_fwd.hpp"
#include "st/core/log.hpp"
#include "st/ui/core/component_registry.hpp"
#include "st/ui/core/element.hpp"
#include "st/ui/style/styling.hpp"
#include "st/ui/core/ui_root.hpp"

namespace st::ui {
class MenuBar;      // 菜单栏（组件头在实现文件；声明式这里只用引用）
struct MenuItem;    // 菜单条目（`context_menu` 形参用：声明处只需名字可见，
                    // 完整类型是定义/调用点的要求——两者都在 .cpp 里含 menu.hpp）
class ContextMenu;  // 右键上下文菜单（`context_menu` 包装返回引用）
class TitleBar;     // 自绘标题栏（`title_bar()` 包装用）
class WindowFrame;  // 窗框容器（`window_frame()` 包装用）
}

namespace st::ui::dsl {

class Composer;
class StateBase;

namespace detail {
/// State 读/写的接线点（dsl.cpp 实现；StateBase 虚函数默认实现调用）。
void on_state_read(StateBase* state);
void on_state_write(StateBase* state);
}

/// 声明式组件基类（≈ @Component struct）。
class Component {
 public:
  virtual ~Component() = default;
  /// 构建界面（≈ build()）。重组时反复调用：只做「声明」，不做副作用重的活。
  virtual void build(Composer& c) = 0;
};

// ──────────────────────────────────────────────────────────────────────────
// 状态：读时登记依赖、写时失效并调度重组
// ──────────────────────────────────────────────────────────────────────────

/// 状态基类（依赖登记与失效传播；持有方为 shared_ptr——闭包捕获安全）。
class StateBase {
 public:
  virtual ~StateBase() = default;
  /// 读：把「当前重组作用域」登记为订阅者（重组期间由 thread-local 提供当前 Composer）。
  virtual void subscribe() { detail::on_state_read(this); }
  /// 写：失效订阅它的所有活跃 Composer（调度下一帧重组）。
  virtual void invalidate() {
    ++version_;
    detail::on_state_write(this);
  }

  /// 写版本号（每次失效自增）。
  ///
  /// 用途：`memo`/`effect` 的依赖比较——「依赖变过没有」只能靠版本（值类型未必可比较，
  /// 且「写回等值」已被 `State::set` 挡掉，所以版本变 ⇔ 真变）。
  [[nodiscard]] auto version() const noexcept -> std::uint64_t { return version_; }

 private:
  std::uint64_t version_{0};
};

/// thread-local：当前正在重组的 Composer（State 读时用它登记依赖）。
/// 无重组进行时为 nullptr（如事件回调里读状态——不登记依赖，属正常读）。
[[nodiscard]] Composer* current_composer() noexcept;

/// 响应式状态句柄（≈ mutableStateOf / @State）。State<T> 成员由 Component 持有；
/// 事件回调捕获 `this` 安全（Component 由宿主 shared_ptr 持有）。
template <class T>
class State : public StateBase {
 public:
  explicit State(T initial = {}) : value_(std::move(initial)) {}
  State(const State&) = delete;
  auto operator=(const State&) = delete;

  /// 读值（重组期间调用会登记依赖）。
  [[nodiscard]] const T& value() const {
    invalidate_const();
    return value_;
  }
  /// 非响应式读（不登记依赖）：`ref` 用——读它不该建立订阅。
  [[nodiscard]] auto peek() const noexcept -> const T& { return value_; }
  /// 非响应式可变引用（不登记依赖、不失效）：`ref` 的落点——改它不触发重组。
  [[nodiscard]] auto peek_mut() noexcept -> T& { return value_; }
  /// 写值（相等不触发；变化才失效 + 调度重组）。
  void set(T next) {
    if (next == value_) return;
    value_ = std::move(next);
    invalidate();
  }
  /// 原地修改（读-改-写便捷路径；总是触发失效——无法廉价判等）。
  template <class F>
  void update(F&& fn) {
    fn(value_);
    invalidate();
  }

 private:
  /// const 读路径的依赖登记（subscribe 非 const，这里转发）。
  void invalidate_const() const { const_cast<State*>(this)->subscribe(); }

  T value_{};
};

/// 依赖集（memo/effect 用）：按 StateBase 指针 + 写版本比较。
///
/// 用法：`c.deps(a, b)` 或直接 `Deps{{&a, &b}}`——顺序参与指纹（同一写法每帧顺序相同）。
struct Deps {
  std::vector<StateBase*> items{};
};

/// memo 的缓存槽：依赖指纹 + 缓存值。
///
/// 相等性只比 `valid`/`signature`（不比值）：缓存值类型 T 不必可比较，
/// 而「依赖没变」本就等价于「缓存仍然有效」。
template <class T>
struct MemoSlot {
  bool valid{false};
  std::string signature{};
  T value{};

  auto operator==(const MemoSlot& other) const -> bool {
    return valid == other.valid && signature == other.signature;
  }
};

/// effect 的槽：依赖指纹 + 上一次的清理函数。
struct EffectSlot {
  bool valid{false};
  std::string signature{};
  std::function<void()> cleanup{};

  auto operator==(const EffectSlot& other) const -> bool {
    return valid == other.valid && signature == other.signature;
  }
};

// ── 异步资源（`resource`，对应 JS 侧 `useResource`）───────────────────────
//
// 语义（与 docs/declarative.md §3.1 一致）：
// - 返回 `State<AsyncValue<T>>` 引用，状态为 pending/ok/error；
// - `input` 变化 → 重发（代次计数：旧代次结果丢弃）；
// - fetcher 在**工作线程**上跑（不阻塞帧），结果回主线程后才写状态；
// - 依赖 `Composer::pump_async()` 在主循环每帧取结果（不能从工作线程写 State——
//   重组是单线程的，跨线程写会与遍历中的树竞争）。

enum class AsyncStatus : std::uint8_t { Pending, Ok, Error };

/// 异步值（三态 + 负载）。
template <class T>
struct AsyncValue {
  AsyncStatus status{AsyncStatus::Pending};
  T value{};
  std::string error{};

  auto operator==(const AsyncValue& other) const -> bool = default;
};

/// 取消牌：一次异步执行的「还要不要这结果」。（≈ JS `AbortSignal`）
///
/// 两处用到：
/// - **输入变化**：`resource` 开新代时翻牌——旧代的结果丢弃（不再写状态），
///   旧代的工作线程可在耗时点调 `is_cancelled()` 提前放弃；
/// - **Composer 销毁**：全牌翻掉（未开始的任务丢弃，已开始的在下一个检查点退出）。
///
/// 为何用 `shared_ptr<atomic<bool>>` 而不是 Composer 里的一个标记：取消牌的生命周期
/// 长于 Composer（线程可能还在跑），引用计数保证牌总是有效——销毁时翻牌即可，
/// 不需要等线程结束（避免析构阻塞在长任务上）。
class AsyncCancel {
 public:
  AsyncCancel() : flag_(std::make_shared<std::atomic<bool>>(false)) {}
  /// 是否已被取消（工作线程在耗时点调；fetcher 可接收它以提前退出）。
  [[nodiscard]] auto is_cancelled() const noexcept -> bool {
    return flag_ != nullptr && flag_->load(std::memory_order_relaxed);
  }
  void cancel() noexcept {
    if (flag_ != nullptr) flag_->store(true, std::memory_order_relaxed);
  }

 private:
  std::shared_ptr<std::atomic<bool>> flag_{};
};

/// 订阅登记辅助（Composer 侧调用）。
void detail_subscribe(StateBase& state);

/// 依赖指纹：`(指针, 版本)` 逐项拼接（顺序敏感——与调用方书写顺序一致）。
/// `memo`/`effect` 用它判断「依赖是否变过」：指纹相同即视为未变（不重算、不重跑）。
[[nodiscard]] auto deps_signature(const Deps& deps) -> std::string;

// ──────────────────────────────────────────────────────────────────────────
// 重组器
// ──────────────────────────────────────────────────────────────────────────

/// 重组护栏（双宿主同参数；docs/declarative.md §4.2）。
struct Guardrails {
  double frame_budget_ms{4.0};   ///< 单帧重组预算（超时作用域顺延下一帧）
  int max_depth{64};             ///< 作用域嵌套上限（防递归 build）
  bool freeze_on_error{true};    ///< build 抛异常冻结该作用域（保留上一帧 UI）
};

/// 重组结果（诊断与测试用）。
struct ReconcileStats {
  int scopes_rerun{0};        ///< 本次重组重跑的作用域数
  int elements_created{0};    ///< 新建元素数
  int elements_removed{0};    ///< 移除元素数
  int elements_moved{0};      ///< 因 key 重排而换位的元素数（诊断：增量对齐的代价）
  /// 对齐阶段扫描的**子元素槽位次数**（诊断：复杂度证据）。
  ///
  /// 为什么值得单独统计：对齐的复杂度是**看代码看不出来、只在规模上显形**的那类问题。
  /// 实测事故：keyed 匹配从位置 0 扫而游标单调推进 → O(N²)，5000 项改一条数据要 43.6 ms
  /// （同一列表去掉 key 只要 0.67 ms）。时间会随机器负载抖动，不足以当回归判据；
  /// 而这个计数是确定性的——「规模 4 倍时它涨 4 倍还是 16 倍」一眼可判。
  std::uint64_t alignment_probes{0};
  /// 本次 keyed 区段里出现的**重名 key**（去重后的清单，诊断用）。
  ///
  /// 为什么值得单独统计：key 重名时对齐会退回「按位置」，而按位置在数据重排后会
  /// 把状态带到别的行上（勾选/光标/滚动这类元素级状态会“串台”）。这类缺陷在画面上
  /// **看不出来**（行数、文案都对），只有操作性判断（“点第三条却改了第一条”）能暴露。
  /// 有了这个计数，至少能在测试与诊断里一眼看到“你的 key 重了”。
  std::vector<std::string> key_collisions{};
  /// **构建期写入的 State**（去重后的可读描述，诊断用）。
  ///
  /// 为什么值得单独统计：在 build/声明函数里写 State 会**在重组栈上再触发重组**
  /// （`notify_state_written` 判 `tls_composer == this` → 立即 `mark_state_dirty`
  /// → 递归 reconcile）。它的表现极难猜：可能是"某次点击后 SIGSEGV"、
  /// "状态偶尔丢失"、"同一次重组跑两遍把树拆了"——而**栈上看不到调用者是自己**。
  /// 本会话实测过一次：在 `custom<Tabs>` 的构建 lambda 里 `state.set(...)`
  /// 导致切标签崩溃，排查绕了三轮（根因是"注释里写不要这么做、代码里做了"）。
  ///
  /// 现在：构建期写入不再立即标脏（帧末统一落地），并把写入点记在这里 + 打一条
  /// 结构化诊断——从"神秘崩溃"变成"一行说清哪次重组、写了什么"。
  std::vector<std::string> build_time_state_writes{};
  /// **同位置类型切换**的清单（「旧类型→新类型」描述，诊断用）。
  ///
  /// 为什么值得单独统计：位置对齐遇到类型不符时会**新建并销毁旧元素**——
  /// 这在「换页」里是合法能力，但元素级状态（编辑器文本/滚动位置/展开态）
  /// 会**静默丢失**。实测：gbcode 的 md 预览与编辑器互切，新编辑器空白，
  //  而应用层的「已装载」判据还没失效——表现是「切回源码一片空白」。
  /// 把它记下来（并在日志里提一句），这类缺陷从"猜哪个状态丢了"变成
  /// "一眼看到哪次切换丢了哪棵子树"。
  std::vector<std::string> type_switches{};
  int properties_applied{0};  ///< 经 apply_properties 落地的属性数
  int effects_run{0};         ///< 本次执行的 effect 数（依赖变化的）
  bool budget_exceeded{false};///< 预算耗尽（剩余作用域顺延）
  std::string error;          ///< 首个错误（frozen 时填）
};

/// 重组器：驱动 Component::build 产出/更新真值树。
///
/// 生命周期：`mount()` 后由 `DeclarativeHost` 持有；`reconcile()` 在帧首调用
/// （UiRoot 布局之前），事件回调写状态 → 下一帧 reconcile → mark_dirty → 正常绘制。
class Composer {
 public:
  explicit Composer(UiRoot& root, Guardrails guardrails = {});
  ~Composer();
  Composer(const Composer&) = delete;
  auto operator=(const Composer&) = delete;

  /// 挂载根组件（替换之前的根）。返回是否成功。
  auto mount(std::shared_ptr<Component> root_component) -> bool;
  /// 挂载到**既有元素的子树**（不替换 `UiRoot::content()`）——宿主元素由调用方提供，
  /// 声明式产出的顶层元素成为它的子元素（位置对齐 + 末尾裁剪同普通容器）。
  /// 用途：宿主界面（如 gallery）里的一页用声明式描述，其余部分仍手搭。
  auto mount_into(Element& host, std::shared_ptr<Component> root_component) -> bool;
  /// 重组一帧：失效作用域重跑 build → diff → 落地。返回统计。
  auto reconcile() -> ReconcileStats;
  /// 是否有失效作用域待重组。
  [[nodiscard]] auto dirty() const noexcept -> bool;
  /// 强制全量重建（调试/主题切换后的兜底路径）。
void rebuild_all();

/// 最近一次重组的统计（含 `mount` 那一次；`stats()` 的宿主侧读数）。
[[nodiscard]] auto last_reconcile_stats() const noexcept -> const ReconcileStats&;

  /// 进入一个「按 key 对齐的区段」（`for_each` 用）：先把本区段全部 key 交给重组器。
  ///
  /// 为何要整集合而不只当前 item：新建项顶到游标位时，那个位置上的兄弟可能**只是
  /// 还没轮到**（它的 key 在本区段里，待会儿会被复用）——分不清这一点就会把它当残留
  /// 销毁，key 复用整个失效（实测：头插一项后其余项全部重建、id 漂移）。
  /// 与 `end_keyed_region()` 成对。
  ///
  /// **key 必须唯一**：重复的 key 会被**旁路**（该 item 退回按位置对齐），
  /// 否则同一个 key 的第二项会把第一项的元素“偷”走——列表直接少一行。
  /// 旁路而不是报错：重复 key 是常见业务数据（两条待办同名），不该让界面直接不渲染。
  /// 重名清单一并记进 `ReconcileStats::key_collisions`（诊断可见）。
  void begin_keyed_region(const std::vector<std::string>& keys);
  /// 收尾一个 keyed 区段（与 `begin_keyed_region` 成对）。
  void end_keyed_region();

  /// 进入一个「按 key 对齐的项」（`for_each` 用）：随后本次声明的首个元素
  /// 自动带上这个业务 key（显式传 `.key` 时以显式为准），并按 key 跨位置复用既有元素。
  /// 与 `end_keyed_item()` 成对（`for_each` 已包好；手写区段时才需要直接调）。
  void begin_keyed_item(const std::string& key, std::size_t index);
  /// 收尾一个 keyed item（与 `begin_keyed_item` 成对）。
  void end_keyed_item();

  // —— build() 内可用的声明 API（由组件包装函数调用；也可直接用）——
  /// 登记一个状态订阅（State::value() 读时自动调到这里）。
  void add_dependency(StateBase* state);
  /// 内部：State 写通知。**线程安全**——按调用线程分流：
  /// 重组线程/UI 线程直接标脏；其他线程投递回 UI 线程（下一帧 `pump_async` 落地）。
  void notify_state_written(StateBase* state);

  // —─ hook 槽位（`resource` 等需要跨重组保持的状态；与 JS 侧游标同理）—─
  /// 本次 build 的 hook 序号（每次重组从 0 起，逐个递增）。
  [[nodiscard]] auto hook_index() -> std::size_t;
  [[nodiscard]] auto hook_state_count() const -> std::size_t;
  [[nodiscard]] auto hook_state_ptr(std::size_t index) -> StateBase*;
  void hook_state_replace(std::size_t index, std::unique_ptr<StateBase> state);

  /// 按序号取/建强类型状态槽（`resource`/自定义 hook 用）。
  template <class T>
  [[nodiscard]] auto state_slot(std::size_t index, T initial) -> State<T>& {
    StateBase* existing = index < hook_state_count() ? hook_state_ptr(index) : nullptr;
    if (auto* typed = dynamic_cast<State<T>*>(existing); typed != nullptr) return *typed;
    auto fresh = std::make_unique<State<T>>(std::move(initial));
    State<T>* raw = fresh.get();
    if (index < hook_state_count()) {
      hook_state_replace(index, std::move(fresh));
    } else {
      hook_state_push(std::move(fresh));
    }
    return *raw;
  }

  /// 子作用域登记（`sub_component` 调；首次记录宿主位置，之后复用）。
  void register_sub_scope(std::shared_ptr<Component> component, const std::string& key);

  // —─ 会话级持久状态（`persisted` 的底座）—─
  /// 按**名字**（不是调用点序号）取/建强类型状态槽。
  ///
  /// 与 `state_slot`（按序号）的区别：名字是稳定的业务身份——不但跟调用点顺序无关，
  /// 还能在组件被临时条件剪掉又重新声明时拿回旧值（“会话级持久”的含义）。
  template <class T>
  [[nodiscard]] auto persisted_slot(const std::string& key, T initial) -> State<T>& {
    StateBase* existing = persisted_lookup(key);
    if (auto* typed = dynamic_cast<State<T>*>(existing); typed != nullptr) return *typed;
    auto fresh = std::make_unique<State<T>>(std::move(initial));
    State<T>* raw = fresh.get();
    persisted_store(key, std::move(fresh));
    return *raw;
  }
  /// 会话级状态仓里的键列表（诊断/测试；协议可读回）。
  [[nodiscard]] auto persisted_keys() const -> std::vector<std::string>;
  /// 按名字查已存在的状态（无则 nullptr）。
  [[nodiscard]] auto persisted_lookup(const std::string& key) -> StateBase*;
  /// 按名字放入状态（已有同名则替换）。
  void persisted_store(const std::string& key, std::unique_ptr<StateBase> state);
  // —─ 副作用（`effect` 的底座）—─
  /// `effect` 的落地：依赖变化时登记待执行；真正的执行在**本帧重组结束之后**
  /// （`run_pending_effects`）——副作用里写状态属于「连锁写」，隔帧生效（§4.2），
  /// 内联执行会让这次写被同帧的脏标记清理吞掉。
  void effect_impl(std::function<std::function<void()>()> body, const Deps& deps);
  /// 执行本帧登记的副作用（重组末尾调用）：依赖变化的作用域先跑旧清理，再跑新体。
  /// 返回执行数。
  auto run_pending_effects() -> std::size_t;
  /// 跑全部已登记 effect 的清理函数（Composer 析构时调用；不抛异常）。
  void run_all_effect_cleanups();
  /// 本帧登记的待跑 effect 数（诊断/测试用；跑完清空）。
  [[nodiscard]] auto pending_effect_count() const noexcept -> std::size_t;

  // —─ 异步（`resource` 的底座）—─
  /// 输入指纹变化时开新一代：**旧代翻牌取消**，返回新 token；未变化返回 0（不重发）。
  [[nodiscard]] auto async_begin(std::size_t slot, std::string fingerprint) -> std::uint64_t;
  /// 代次是否仍为当前（结果写回前的校验——旧代丢弃）。
  [[nodiscard]] auto async_token_current(std::uint64_t token) -> bool;
  /// 取某代次的取消牌（`resource` 交给 fetcher，供其在耗时点提前退出）。
  [[nodiscard]] auto async_cancel_for(std::uint64_t token) -> AsyncCancel;

  /// 开一次异步任务：`work` 在**工作线程**执行，结果回主线程校验代次后写入 `cell`。
  /// `cell` 必须是本 Composer 的 `state_slot` 持有的状态（生命周期与 Composer 对齐）。
  template <class T>
  void async_run(std::function<AsyncValue<T>()> work, std::uint64_t token,
                 State<AsyncValue<T>>* cell) {
    // ① 工序（工作线程）：结果经 `post_to_main` 回主线程
    run_on_worker([this, work = std::move(work), token, cell]() mutable {
      AsyncValue<T> result = work();
      // ② 回主线程：代次校验 + 写状态
      post_to_main([this, result = std::move(result), token, cell]() {
        if (!async_token_current(token)) return;   // 旧代次（已被取消）：丢弃
        cell->set(std::move(result));
      });
    });
  }

  /// 注入外部任务执行器（`resource` 的 fetcher 改走它；`nullptr` = 恢复内置池）。
  ///
  /// 为什么留注入缝：应用层有 `app::Tasks`（统一线程池/观测/收尾）时，声明式
  /// 不该再养一套私池——两个池 = 双倍线程、两处收尾顺序要各自小心。注入后
  /// `resource` 与应用其它异步共用同一池与同一 UI 回调通道（`post_to_main` 仍走
  /// 本 Composer 的 inbox——resource 的结果投递路径不变）。
  void set_executor(std::function<void(std::function<void()>)> submit);

  /// 在主线程执行的任务入队（`pump_async` 取走）；线程安全。
  void post_to_main(std::function<void()> task);
  /// 在**工作线程**执行任务（起短命线程；完成后经 `post_to_main` 回主线程）。
  void run_on_worker(std::function<void()> task);
  /// 主线程每帧：执行已投递任务，返回执行数。
  auto pump_async() -> std::size_t;

  /// 清理未认领的 overlay（`reconcile` 末尾调）。
  void sweep_overlays();
  /// 叠加层槽位登记（Overlays 的内部数据在实现文件）。
  struct Overlays;
  /// 当前正在构建的父元素（组件包装的落点）。
  [[nodiscard]] Element* current_parent() const noexcept;
  /// 压入/弹出构建父元素（组件包装函数用；RAII 由 BuildScope 保证）。
  void push_parent(Element* parent);
  void pop_parent();
  /// 组内创建元素：type → 工厂构造；props 经 `ui::apply_properties` 落地。
  /// 返回裸指针（所有权在真值树上）。
  [[nodiscard]] auto create_element(std::string_view type, const st::Json& props,
                                    std::string_view key = {}) -> Element*;
  /// 事件回调直连（不经属性面）：Button.on_click 等一等接口。
  void connect(Element& element, std::string_view event, std::function<void()> handler);

  // —— 声明式叠加层（overlay）生命周期 ——
  //
  // 难点：overlay 挂在 root 上而不是声明树的当前位置，「这一帧还要不要它」不能靠位置
  // 对齐推出来。解法：**按 key 认领**——重组开头把所有声明式 overlay 标为“未认领”，
  // 本次 build 里重新声明的 key 会被认领（复用同一元素），末尾仍未认领的被移除。
  //
  // ```cpp
  // if (palette_open_.value()) {
  //   overlay(c, "palette", {}, [&] { ... });   // 关掉时本次不声明 → 自动消失
  // }
  // ```

  /// 声明一个叠加层（`key` 是身份：同 key 复用元素，帧间状态不丢）。
  [[nodiscard]] auto overlay_slot(std::string_view key) -> Element*;
  /// 把元素挂进某个 overlay 槽（槽不存在则新建并挂到 root）。
  void attach_overlay(Element& host, std::unique_ptr<Element> content);

  /// 注册全局快捷键（转发到 `UiRoot::register_shortcut`，供声明式组件用）。
  void register_shortcut(std::string key, UiRoot::Shortcut mods, std::function<bool()> handler);

  /// 压入强类型状态槽（`state_slot` 内部用；`StateBase` 已 type-erased）。
  void hook_state_push(std::unique_ptr<StateBase> state);

  /// 护栏（const 访问给测试）。
  [[nodiscard]] auto guardrails() const noexcept -> const Guardrails&;
  /// 真值树根（叠加层等需要 root 的声明 API 用）。
  [[nodiscard]] auto root() noexcept -> UiRoot&;

 private:
  struct Impl;
  /// 真正落地标脏（**只允许在 UI 线程/重组线程调用**）：查订阅表 → 标脏根或对应子作用域。
  /// `notify_state_written` 分流出这条路径；其他线程必须先投递回 UI 线程。
  void mark_state_dirty(StateBase* state);
  std::unique_ptr<Impl> impl_;
};

/// build 作用域 RAII（包装函数用：进入时 push_parent + 捕获新建元素，退出时 pop）。
class BuildScope {
 public:
  BuildScope(Composer& c, Element* parent) : composer_(c) { c.push_parent(parent); }
  ~BuildScope() { composer_.pop_parent(); }
  BuildScope(const BuildScope&) = delete;
  auto operator=(const BuildScope&) = delete;

 private:
  Composer& composer_;
};

// ──────────────────────────────────────────────────────────────────────────
// 组件包装（32 内置组件的声明式入口；build() 里用）
// ──────────────────────────────────────────────────────────────────────────

/// 通用属性包（布局/外观/排版，映射 `Style`；字符串键省着先走属性面+style 直写）。
///
/// 注：指定初始化器（`{.gap = 8.0f}`）**必须按声明顺序**——声明顺序即推荐书写顺序。
///
/// ## 排版三件套（`color` / `hex_color` / `size` / `weight`）
///
/// 它们是 `BoxProps` 里**唯一一组会盖过主题 token** 的字段（其余字段只影响本元素的盒模型，
/// 而颜色/字号/字重平时由 `apply_theme` 从主题落进 `style_`），所以用 `std::optional`
/// 表达「没设」：缺省（nullopt / -1）不干预主题，设了就以它为准。
///
/// 为何必须有（2026-10-05，来自实战）：错误提示想标红、标题想加大加粗，而 DSL 主路径
/// 当时只能表达「盒模型」——于是只能把 `#dc2626` 这类色值、字号、字重全塞进
/// `custom<Text>` 逃生船，或者放弃并写成“错误：”前缀。靠文案前缀区分严重程度，
/// 观感差且无法自动化断言。
///
/// 两种色值写法都支持：**主题语义色调**（`Tone::Danger`，跟着主题走，首选）与
/// **字面色值**（`.hex_color = "#dc2626"`，要精确对标设计稿时用；两者同给时它优先）。
struct BoxProps {
  // 布局
  float gap{-1.0f};                       ///< -1 = 不设置
  float padding{-1.0f};                   ///< 四边统一内边距（-1 = 不设置）
  float margin{-1.0f};
  /// 水平/垂直内边距（-1 = 不设置；在 `padding` 之后应用，故可只覆盖一侧）。
  ///
  /// 为何必须有（2026-10-05，来自实测故障）：只有四边统一的 `padding` 时，
  /// 「固定高度的行 + 想要左右留白」这个最常见的组合写不出来——`padding = 10`
  /// 会把上下各 10px 也吃掉。实测后果很隐蔽：状态栏 `height = 26` 的**每个子元素
  /// 只剩 6px 高**（26 − 10×2），图标与文字全被压扁，而容器本身尺寸「正确」，
  /// 单看容器 bounds 看不出问题。
  ///
  /// 名字与控制通道属性面的 `padding_x`/`padding_y` **对齐**（见 `actions.cpp`
  /// 的布局属性表）——同一概念不另起名字，否则「协议能设、DSL 不能写」会变成
  /// 又一个静默分裂。
  float padding_x{-1.0f};
  float padding_y{-1.0f};
  float width{kAuto};
  float height{kAuto};
  /// 宽/高上限（`kAuto`/极值 = 不限）。
  ///
  /// 用途：**气泡类内容**——“按内容自适应，但不超过可用宽的一截”。
  /// 只给 `width` 就得写死像素（长文本会溢出、短文本留白）；
  /// 只靠 `grow` 则会拉满整行。两者结合才能“短则短、长则封顶”。
  float max_width{kAuto};
  float max_height{kAuto};
  bool grow{false};
  /// 主轴方向（仅容器有意义：默认列）。
  ///
  /// 为何要暴露：`column()`/`row()` 两个包装函数已覆盖常见情况，但
  /// **`custom_container<T>` 拿不到这个选择**（它只声明一次类型，方向在构造里）——
  /// 于是“横向的自绘容器”只能写 `p.style().direction = Row` 逃生。
  std::optional<FlexDirection> direction{};
  /// 主轴换行（仅 `row` 有意义；见 `Style::wrap`）。
  ///
  /// 为何要暴露：窄容器里放一排定高标签、且标签���量/宽度随数据变化时，
  /// 不换行就会被排到容器右缘之外——**面板会裁掉它，而命中测试按未裁的
  /// 框计算**，于是“看得见的最后一个标签点不动”（实测：git 左栏四个分组
  /// 标签，点「远程」穿透到了背后的 SplitView）。
  bool wrap{false};
  // 外观
  float radius{-1.0f};
  // 排版（盖过主题 token；缺省 = 不干预）
  std::optional<Tone> color{};         ///< 语义色调（跟着主题走）
  std::string hex_color{};             ///< 字面色值（`#rrggbb`/`#rgb`/带 alpha 的 `#rrggbbaa`）
  float size{-1.0f};                   ///< 字号（-1 = 不设置，沿用主题）
  std::optional<FontWeight> weight{};  ///< 字重（缺省 = 不设置）
  /// 容器**背景表面档位**（背景色跟着主题走，而不是硬编码色值）。
  ///
  /// 为什么需要：工作台的横向条带（标题栏/活动栏/状态栏）必须同色——它们
  /// 合起来是一圈“外壳”，色不一致在拐角处就露馅。标题栏由 `TitleBar` 自己取
  /// `surface_alt`，而活动栏/状态栏是通用 `Panel`，没地方表达“跟标题栏同色”。
  /// 有了这个字段，应用侧只声明语义，主题切换自动跟随。
  ///
  /// 与 `color`/`hex_color` 的分工：那两个是**文字**色，这个是**背景**。
  Element::Surface surface{Element::Surface::None};
  /// 直接指定**填充色**（与 `surface` 并行：两都给出时它优先）。
  ///
  /// 用于语义表面档位表达不了的底色：半透明遮罩（弹窗背后那层）、
  /// 特定色调的提示条。透明（`a == 0`）= 不干预。
  ///
  /// 为何不是“扩展 Surface 枚举”：遮罩色需要带 alpha 的任意值（如 `#00000038`），
  /// 而枚举只能表达主题里预先定义的那几档。
  math::Color fill{0, 0, 0, 0};
  // —— 叠放（绝对定位）——
  /// 本元素**脱离 flex 流**，按下面的偏移叠在父元素内容盒上（`Style::absolute`）。
  /// 典型用途：「文字层盖在整行可点区上」（文字不拦截输入）、
  /// 「右缘缩略条」（覆盖层不该把主内容挤窄）。
  bool absolute{false};
  /// 左上偏移（`<0` = 不锚定，与 `right`/`bottom` 同口径 —— 四个都是可选锚点）。
  ///
  /// 为什么是 `-1` 而不是 `0`：`left`+`right` **同时锚定**才触发横向拉伸（CSS 语义）。
  /// 若默认 `0`，则“只写 `right`”的元素会被当成两端都锚定而拉满——属性看着对、
  /// 画面却铺满整块。只写 `bottom`（贴底、尺寸跟内容）同理。
  float left{-1.0f};
  float top{-1.0f};
  /// 贴右/底缘（<0 = 不用；见 `Style::right`）。
  float right{-1.0f};
  float bottom{-1.0f};
  /// 圆角（`<0` = 不干预）。
  ///
  /// 胶囊类元素可用极大值（如 `999`）：绘制层会夹到短边一半（CSS `border-radius`），
  /// 配合 `radius_max` 就是“矮时胶囊、长高后圆角矩形”。
  float radius_max{0.0f};
  /// 描边宽度（`<= 0` = 不画）与描边色（透明 = 不画）。
  ///
  /// 为何要暴露：容器类元素（胶囊/卡片/输入框外壳）常常需要一道细边框把自身
  /// 从背景里“提”出来，而这只能靠 `custom<Panel>` + 手写 `style()`——
  /// 声明式里应能一句写完。
  float border_width{0.0f};
  /// **显式声明“这块不要描边”**。
  ///
  /// 为何不能用 `border_width > 0` 当判据：`0` 既是默认值、也是“不要描边”的
  /// 合法取值——两者分不开。而 `Card::apply_theme` 每帧会把 `border_width`
  /// 重置为主题值（1px）**不管调用方写没写**；描边又画在 `top_highlight`
  /// **之后**，于是玻璃卡片的亮边被一道灰线盖掉
  ///（实测：`highlight:0.75` 完全看不见，边缘只剩灰线）。
  /// 玻璃元素要“由高光勾边”时置本字段。
  bool border_none{false};
  math::Color border_color{0, 0, 0, 0};
  // —— 液态玻璃（元素级背板）——
  //
  // 三个字段直通 `Style` 的同名项（`backdrop_blur` / `backdrop_refraction` /
  // `backdrop_dispersion` / `backdrop_tint`）：能力本来就在绘制层，缺的只是
  // 声明式入口——不接通就只能退到 `custom<Panel>` 手写 `style()`，
  // 而那正是“一行能写完的事要开一个回调”的典型绕路。
  //
  // 降级链（三个后端都得说清楚，否则会得到“某些机器上是一块实心白”）：
  // · 支持折射的后端（GPU）：模糊 + 透镜畸变 + 边缘色散 = 液态玻璃；
  // · 只支持模糊：退回毛玻璃（`backdrop_refraction` 自动失效）；
  // · 都不支持：实色底（`surface`/`fill` 照常画），不是透明裸底。
  /// 背板模糊半径（逻辑像素；`<= 0` = 不模糊）。配 `backdrop_tint` 叠半透明底色。
  float backdrop_blur{0.0f};
  /// 毛玻璃上叠的底色不透明度（`0` = 只模糊不叠色，`1` = 完全不透明）。
  /// 只模糊不叠色时背后内容抢眼、文字读不出来；只叠色不模糊就是实色底。
  /// 默认 `1` 与 `Style` 一致（不改变既有声明的行为）。
  float backdrop_tint{1.0f};
  /// 液态玻璃折射强度（逻辑像素，`> 0` 且后端支持时生效）。
  float backdrop_refraction{0.0f};
  /// 色散强度（无量纲，`0` = 关；仅在 `backdrop_refraction > 0` 时可见）。
  float backdrop_dispersion{0.0f};
  /// **内边缘高光**（玻璃顶部/四周一圈亮线）。
  ///
  /// 为何它属于玻璃而不是装饰（`apps/st_desktop` 的实测结论）：
  /// 玻璃的“亮”很大一部分来自这条**内边缘高光**——人眼看玻璃是先看“边被光打亮”，
  /// 才把它读成固体。没有它时，低 tint + 模糊看上去只是一块“均匀的淡色”。
  /// 透明 = 不画。
  math::Color top_highlight{0, 0, 0, 0};
  /// 高光画在哪几条边（默认 `All` = 一整圈）。
  ///
  /// 只在 `top_highlight` 非透明时有意义。四种形态的语义见 `HighlightEdges`。
  HighlightEdges highlight_edges{HighlightEdges::All};
  /// 四条边各自的强度（`> 0` 亮边 / `< 0` 暗边 / `0` = 不写入，走 `highlight_edges` 预设）。
  ///
  /// 与样式串的 `edge_top` / `edge_bottom` / `edge_left` / `edge_right` 同义。
  /// 四个全为 0（默认）时完全等价于旧行为。
  float edge_top{0.0f};
  float edge_bottom{0.0f};
  float edge_left{0.0f};
  float edge_right{0.0f};
  /// 高光宽度（逻辑像素；`<= 0` 时用主题默认）。
  float highlight_width{0.0f};
  /// **内边缘暗边（内阴影）**：给玻璃/凹槽块做出“体积”。
  ///
  /// 为何亮色下必须有它（实测 2026-11-19）：浅色底的卡片本身已经接近 255，
  /// 白色高光叠上去**最多到 243 就封顶**（实测：四边峰值与内部只差 1 个亮度阶）。
  /// 也就是说：**光靠提亮做不出立体感**——必须有暗侧与之对比。
  /// 典型组合：顶部高光（受光）+ 这条内阴影（下缘/内侧背光）。
  ///
  /// 透明度 0 = 不画。
  math::Color inset_shadow{0, 0, 0, 0};
  /// 内阴影的模糊半径（逻辑像素；它决定暗边的过渡宽度）。
  float inset_shadow_blur{0.0f};
  /// **玻璃配置的紧凑字符串形式**（与 XML 的 `glass="…"` 同一语法、同一解析器）。
  ///
  /// 为何除了逐字段还给一个字符串入口：调一组玻璃参数要同时给 4~5 个字段，
  /// 漏一个就静默半开（只给 `blur` 忘了 `tint`，得到一块“模糊但实心”）；
  /// 而调参时往往从别处拷一串现成的配置过来。字符串形式让“开开关 + 参数”
  /// 成为**一条声明**，也自然和 XML 属性对齐。
  ///
  /// 语法：`"blur:8,tint:0.22,refraction:20,dispersion:0.35,highlight:0.35"`；
  /// `"on"` / `"off"` / 纯数字（= blur）。**本字段非空时优先于上面几个字段**：
  /// 同时写容易产生“到底哪个生效”的疑问，所以取一个确定口径。
  std::string_view glass{};
  /// **CSS 式的统一入口**（推荐新代码用它，而不是上面的扁平字段）。
  ///
  /// 四组原语各占一段，用换行或 `;` 分隔：
  /// ```
  /// .style = "width 428, gap 10, padding 12"                       // 布局
  ///          "fill #FFFFFF99, radius 14, border 0"               // 外观
  ///          "blur 16, tint 0.32, refraction 6, highlight 0.85,"
  ///          "ring 1, edges all"                              // 玻璃
  ///          "color #1A1A1A, size 14, weight semibold";          // 文字
  /// ```
  ///
  /// 为何要有它（而不是继续加字段）：改造前 54 个扁平字段 + 四套入口各自解析，
  /// 一个属性两个落点的缺陷实测踩到五次（每次都表现为“写了不生效”）。
  /// 本字段走 `apply_stylesheet`——**一份键表、一个落点**，拼错立刻报错。
  ///
  /// 与上面扁平字段的关系：**本字段后应用**（它更“晚期”），所以同名的键
  /// 以它为准。新代码优先用它；旧字段保留以兼容存量调用点。
  std::string_view style{};
  /// **玻璃底色与 `tint` 跟随主题缺省档**（`Metrics::glass_fill` / `glass_tint`）。
  ///
  /// 为何需要：亮暗主题的玻璃**不能共用同一组亮度**。实测暗色下沿用亮色的
  /// 纯白 + `tint 0.22`，气泡内亮度 **73.7** vs 背景 **23.0**（亮 50）——
  /// 看上去是一块“发辉的灰纸”。声明它后，`refresh_theme` 会按当前主题写
  /// 底色与 `tint`（`blur`/`refraction` 不跟随，它们不是亮度量）。
  ///
  /// 与 `fill`/`glass` 的优先级：本项只填**缺省值**，显式 `fill` 仍然盖过它。
  bool theme_glass{false};
  /// 本元素是否拦截输入（默认 `true`；`false` = 点击穿透到下层）。
  ///
  /// 为何要属性化：叠放层几乎总需要“上层穿透”，而 `column()`/`row()` 返回的是
  /// `Element&`——拿它 `dynamic_cast<Panel*>` 也可以，但声明式里写不出中间变量，
  /// 于是“一句声明定完”只能靠属性面。
  bool intercepts{true};
  // —— 「整块行」视觉（= HTML 里带 :hover / .active 的 div）——
  //
  // 开启后本元素会按 `row_selected` / 悬浮状态**画满整个矩形**（见
  // `Element::RowVisual`）。列表行、侧边栏项、表格行都可以直接用它，
  // 不再需要“外层 Panel 装视觉 + 内层子元素”那种嵌套。
  bool row_visual{false};
  /// 本行是否选中（只影响 `row_visual` 的绘制）。
  bool row_selected{false};
  /// 选中时左侧竖条的宽度（0 = 不画）。
  float row_indicator_width{0.0f};
  // —— 样式系统（`st/ui/style/styling.hpp`；一行声明 = CSS class 的声明式写法）——
  std::optional<Variant> variant{};        ///< 视觉语气（Primary/Ghost/Danger…）
  std::optional<Elevation> elevation{};    ///< 抬升档（阴影+表面+高光联动）
  std::optional<RadiusMode> radius_mode{}; ///< 圆角档（SM/MD/LG/Pill；缺省不动）
  std::optional<ControlSize> control_size{}; ///< 尺寸档（高度+字号+图标联动）
  std::optional<Density> density{};        ///< 密度（padding/gap 缩放）
  // —— 弹性布局对齐（对应 `Style` 的 `justify`/`align_items`）——
  //
  // 为何要在 DSL 主路径暴露：声明式写法是框架的主力入口，而没有对齐时
  // “把一块内容放在容器正中”这个最常见的一行布局写得出来——只能退到
  // `custom<>` 逃生舱手取 `element.style()`，而那里拿不到声明式元素的生命周期
  // 保证（重组会销毁重建）。实测代价：gbcode 空状态因为没法居中，只能用
  // `elevation=Raised` 的铺满卡片来代替，结果变一块盖住文案的大灰块。
  //
  // 名字与 `Style` 对齐（`justify` = 主轴分布，`align_items` = 交叉轴对齐），
  // 不用 CSS 之外的别名。
  std::optional<Justify> justify{};            ///< 主轴分布（行=水平、列=垂直）
  std::optional<Align> align_items{};          ///< 交叉轴对齐
  std::optional<Align> align_self{};           ///< 单项覆盖父容器的交叉轴对齐
  std::optional<TextAlign> text_align{};       ///< 文本内部对齐（对 text 生效）
  // —— 动画（CSS 式；引擎见 `st/ui/graphics/animation.hpp`）——
  //
  // 一行声明就能起播一个入场动效：`column(c, {.animate = "fadeInUp"}, …)`。
  // 名字走 `anim::preset_names()`（fadeIn/fadeInUp/fadeOut/modalIn/slideInLeft/
  // slideInRight/pulse/shake）。
  //
  // 为何不是 `std::optional<Animation>`：声明式每帧重建元素，
  // 而把一个带“起点时间”的对象每帧重传会让动画**每帧重新起播**（永远播不完）。
  // 传**名字**，落点函数只在“名字变了”时真正重设（见 `apply_box`）。
  std::string animate{};
  /// 动画延迟（秒；与 `animate` 配合。`-1` = 不设置）。批量入场时用来做 stagger。
  double animate_delay{-1.0};
  /// 属性过渡（`transition`）：值变化时补间。`<= 0` = 不设（每个元素最多一条）。
  double transition_duration{-1.0};
  std::string id{};                       ///< 显式 id（空 = 自动）
  std::string key{};                      ///< 业务身份（自动 id 用 Type@key）
};

/// 应用 BoxProps 到元素（padding/gap 等映射 Style 成员；id/key 先行截获）。
void apply_box(Element& element, const BoxProps& props);

/// 工厂没注册到该类型时的统一报错（**带类型名、可定位、直接 abort**）。
///
/// 为何导出：便利函数（`dsl::text` / `dsl::table` …）住在独立的
/// `dsl_convenience.cpp`，它们也要报同一个错。放在这里是为了**只有一份文案**——
/// 两处各写一个 `abort()` 会让“到底哪个类型没登记”这个信息在某一边丢掉。
[[noreturn]] void fail_missing_element_factory(std::string_view type);

/// 行容器（子元素声明在 children 回调里）。
auto row(Composer& c, const BoxProps& props, std::function<void()> children) -> Element&;
/// 列容器。
auto column(Composer& c, const BoxProps& props, std::function<void()> children) -> Element&;
/// 文本（content 可为惰性闭包——重组时重新求值）。
auto text(Composer& c, std::function<std::string()> content, const BoxProps& props = {}) -> Element&;
/// 按钮（label + 点击回调）。
auto button(Composer& c, std::string label, std::function<void()> on_click,
            const BoxProps& props = {}) -> Element&;
/// 复选框。
auto checkbox(Composer& c, std::string label, bool checked,
              std::function<void(bool)> on_change = {}, const BoxProps& props = {}) -> Element&;
/// 开关。
auto switch_(Composer& c, bool checked, std::function<void(bool)> on_change = {},
             const BoxProps& props = {}) -> Element&;
/// 滑杆。
auto slider(Composer& c, float value, std::function<void(float)> on_change = {},
            const BoxProps& props = {}) -> Element&;
/// 输入框。`password = true` 时显示为掩码 `•`（`Input::value()` 仍返回明文）；
/// `password_reveal = true`（默认）在框内右侧再给一个“显示/隐藏”切换钮——
/// 用 `Input::set_password_reveal` 关掉会自动让出槽位。
///
/// 为何要在 DSL 主路径暴露它（2026-10-05）：`Input::set_password` 一直存在，但声明式
/// 入口没有这个形参——设设置页的 API Key 输入框只能 `custom<Input>` 逃生船手动
/// `set_password(true)`。那是**安全相关**的能力（键/令牌/口令），不该只对
/// “愿意写逃生船”的调用方开放。
auto input(Composer& c, std::string value, std::function<void(std::string)> on_input = {},
           const BoxProps& props = {}, bool password = false, bool password_reveal = true)
    -> Element&;
/// 进度条。
auto progress(Composer& c, float value, const BoxProps& props = {}) -> Element&;
/// 徽标。
auto badge(Composer& c, std::string text, const BoxProps& props = {}) -> Element&;
/// 标题。
auto heading(Composer& c, std::string content, std::uint32_t level = 1,
             const BoxProps& props = {}) -> Element&;
/// 分隔线。
[[nodiscard]] auto divider(Composer& c, bool vertical = false) -> Element&;
/// 日期选择器（`YYYY-MM-DD`）。`value` 为空 = 不改初值。
[[nodiscard]] auto date_picker(Composer& c, std::string value = {},
                               const BoxProps& props = {}) -> Element&;
/// 时间选择器（`HH:MM`）。
[[nodiscard]] auto time_picker(Composer& c, std::string value = {},
                               const BoxProps& props = {}) -> Element&;
/// 日期 + 时间（可空：`value` 空串 = 无值）。
[[nodiscard]] auto date_time_field(Composer& c, std::string value = {},
                                   const BoxProps& props = {}) -> Element&;
/// 卡片容器。
[[nodiscard]] auto card(Composer& c, const BoxProps& props, std::function<void()> children)
    -> Element&;
/// 窗框容器（自绘窗框的**声明式入口**）：标题栏置顶 + 内容槽 + 八向缩放边缘。
///
/// 它是把"无系统窗框的窗口"写成一行的基础：应用外壳只声明一次，而边缘判定
/// 与平台后端同源（见 `st/ui/components/layout/window_frame.hpp`）。
/// 窗口动作端口经 `configure` 注入（`WindowFrame::set_window_control`），与手搭同一套。
/// `children()` 声明在**内容槽**里（不是标题栏——标题栏用 `configure` 里的 `add_trailing`）。
[[nodiscard]] auto window_frame(Composer& c, std::string title,
                                std::function<void(WindowFrame&)> configure, const BoxProps& props,
                                std::function<void()> children) -> Element&;
/// 自绘标题栏（独立使用时用；窗框内置已带一根，通常不需要单独声明）。
[[nodiscard]] auto title_bar(Composer& c, std::string title,
                             std::function<void(TitleBar&)> configure = {},
                             const BoxProps& props = {}) -> Element&;
/// 弹性/固定占位。
///
/// - `size > 0`：固定尺寸的空块。
/// - `size <= 0`（**含默认参数**）：**弹性空隙**（`grow = true`），把同行/同列的
///   其余内容推到两端。
///
/// 为什么默认值必须是弹性而不是“0 宽固定块”：`spacer()` 是右对齐的惯用写法，
/// “固定 0 宽”与“什么也不做”在观感上完全一样——而调用方要的是**推开**。
/// 早先默认 `size = 0` 且直接把它当尺寸写入，于是 `spacer()` 静默失效：
/// 标题栏的窗口控制按钮紧跟在标题文字后面，而不是贴右缘（实测 x=209 而非 1268）。
[[nodiscard]] auto spacer(Composer& c, float size = 0.0f) -> Element&;
/// 图标（自绘矢量集；`name` 是 IconName）。
[[nodiscard]] auto icon(Composer& c, std::string name, float size = 18.0f,
                        const BoxProps& props = {}) -> Element&;

/// Markdown 视图（`MarkdownView`）：把 `st::md` 的块模型渲染成自绘组件，支持流式增量。
///
/// `source` 是**惰性闭包**（与 `text` 同口径）：重组时重新求值，闭包内读 State 即自动订阅。
/// 增量流式的场景用 `append` 属性或直接拿返回的元素调 `append_chunk`（返回强类型引用）。
///
/// ```cpp
/// markdown(c, [&] { return answer.value(); }, {.grow = true, .width = 640.0F});
/// ```
///
/// 为什么需要这个包装（2026-10-05，实战）：三页（时间 / JSON / 待办）渲染 LLM 的
/// Markdown 结果，每页都写一遗 `custom<MarkdownView>` + 手工 `set_markdown` +
/// 字号码/最大宽度/贴底等一串配置（每页 ~15 行样板）。样板不只是冗——它让
/// “三页行为是否一致”变成人工对照，而包装把配置收敛到一处。
///
/// `props.size` / `props.color` 会映射到**正文字号 / 正文色**（排版三件套的下放）。
/// 其余格式（标题阶梯、行内码、代码块、表格、语言标签）的字号以及行高/内边距等
/// 纵向度量**全部由正文字号派生**——调一个 `size` 就能整体缩放，不存在
/// “正文改了而代码块没改”这种半跟随（详见 `MarkdownView::derive_metrics`）。
[[nodiscard]] auto markdown(Composer& c, std::function<std::string()> source,
                            const BoxProps& props = {}) -> Element&;

// —— 逃生舱：任意组件 + 一等接口访问 ——
///
/// 声明式元素类型名（与 `make_element` 的注册名一致）。
///
/// `custom<T>` 用它把 C++ 类型转成注册名。**与 `make_element` 同源**——两边都查
/// `st/ui/core/component_registry.hpp` 那张表，所以不存在"两张类型表"的可能。
///
/// 为什么要显式取 type 名而不是 `T{}.type()`：组件构造函数参数各异（`Button(label)`、
/// `Table(columns)`），`T{}` 不成立。取 type 名的正道是**问注册表**（那里就是权威），
/// 而注册表的内容由每个组件头的 `ST_UI_COMPONENT(TYPE, "名字")` 在静态初始化期填写。
///
/// ## 2026-11-08：这张表不再需要手写
///
/// 原先它是 `dsl.cpp` 里由 `ST_COMPONENT_LIST` 展开的特化表（一个组件一行、
/// 忘了加就静默失效）。现在**注册名随组件本身走**（`ST_UI_COMPONENT` 里就写着
/// 类型与名字），所以 `type_name<T>` 只剩一个声明——它的定义在 `dsl.cpp`，
/// 内容就是"查 token 表"（与 `element_type_name<T>` 完全同一条路）。
template <class T>
[[nodiscard]] auto type_name() -> std::string;

template <class T>
[[nodiscard]] auto element_type_name() -> std::string;   // 见下方定义（分派：内置特化 / 外部注册槽）

namespace detail {
/// 每个类型一个**进程唯一**的 token（inline 函数内 static：COMDAT 折叠保证跨 TU 同址）。
///
/// 为何不用 `typeid`/`type_index` 做键：动态库各自持一份 type_info 时同一类型会有
/// 多个键，那会让“注册了却查不到”以最难查的形式出现。地址折叠不受此影响。
///
/// 实现转发到 `component_registry::type_token<T>()`——**必须是同一个函数**：
/// 若这里另写一份 inline static，两处的 token 地址不同，于是组件头登记的
/// （在 `component_registry` 那边）与 `custom<T>` 查的（在这里）就对不上，
/// 表现为"注册了却查不到"（本仓踩过这个坑的同类）。
template <class T>
auto element_type_token() -> const void* {
  return ::st::ui::component_registry::type_token<T>();
}

/// 按 token 登记类型名（实现在 `dsl.cpp`）。
void register_element_type_by_token(const void* token, std::string name);
/// 按 token 查类型名；未登记时返回空串。
[[nodiscard]] auto lookup_element_type(const void* token) -> std::string;

/// `register_element_type<T>` 的非模板落点（实现在 `dsl.cpp`）。
///
/// 单独一个函数而不写成 `inline` 模板体：注册表是**进程级状态**，定义散在头里
/// 会变成每个 TU 各一份——那正是“注册了却查不到”的经典成因。
[[nodiscard]] auto register_external_element(
    std::string type, std::function<std::unique_ptr<Element>()> create) -> bool;
}  // namespace detail

/// 逃生舱：声明式创建任意组件 + 容器语义，构造后经配置回调接一等接口。
///
/// 为什么需要它：49 个内置组件各有**构造参数与一等接口**（`Tabs::sync_tabs`、
/// `MenuBar::on_action`、`CodeEditor::on_change`…）——为每个都写专用包装是无穷尽的追尾
/// （新组件就要新包装），而属性面（`apply_properties`）只覆盖可序列化值。
/// `custom<T>` 给出**一个**通用入口：声明式创建 + 容器语义 + 强类型指针。
///
/// ```cpp
/// auto& ed = custom<CodeEditor>(c, [](CodeEditor& e) { e.set_language("cpp"); });
/// ed.on_change = ...;   // 一等接口直用
/// ```
template <class T>
[[nodiscard]] auto custom(Composer& c, std::function<void(T&)> configure = {},
                          const BoxProps& props = {}, std::string_view key = {}) -> T& {
  // ⚠ **身份必须在这里交给对齐器**，不能用 `props.key` 事后补。
  //
  // `create_element` 的第三个参数就是“对齐依据”，而 `apply_box` 里的 `set_key`
  // 只是写属性（对齐已经做完了）。旧实现只传第 4 个参数，于是只写 `BoxProps.key`
  // 的调用全部退化成**纯位置对齐**：兄弟数量一变（条件声明的那段文字从无到有），
  // 整行元素右移一格，每个按钮按位置抓到“上一个角色的实例”。
  //
  // 实测（gbcode 日志表头）：写 `set_label("仅当前分支")` 的按钮拿到了刷新按钮的实例，
  // 于是保留着 `icon=refresh` / `hint=重新读取日志`，画面上是**两个刷新图标**。
  // 这类属性泄漏单看任一帧的代码都正确，错的是**跨帧的元素身份**。
  const std::string_view identity = !key.empty() ? key : std::string_view(props.key);
  // ★ **这里必须声明“我要 T 这个组件”**。
  //
  // 为何不能靠“模板里用了 T”就够了：`T` 只在模板体里出现（`dynamic_cast<T*>`），
  // 而那不需要 `T` 的 `.cpp` —— 它的静态登记（`ST_UI_COMPONENT` 写 token 表）
  // 在另一个 `.o` 里。按需链接下那个 `.o` 没人引用就不进产物，于是
  // `element_type_name<T>()` 查回空、`create_element` 拿到 nullptr，
  // 最终在这里 abort（实测 caiyun：`custom<T> 未注册的组件类型: `）。
  //
  // `import_components<T>()` 取导入锥点的地址，把那条强依赖补上。
  ::st::ui::import_if_builtin<T>();
  Element* element = c.create_element(element_type_name<T>(), st::empty_json_object(), identity);
  // 未知类型：**必须是显式错误**——静默返回假元素会让界面缺块而不报，最难查。
  // 这里不做异常（禁令 L5：业务错误走 Result/致命断言）：编译期类型 + 注册表
  // 应当一致，不一致就是程序缺陷——直接终止并打印出缺的类型名。
  if (element == nullptr) {
    st::log::err("[dsl] custom<T> 未注册的组件类型: {}（内置类型需补 type_name 特化；\n",
               element_type_name<T>());
    st::log::err("      外部类型需先 dsl::register_element_type<T>(\"名字\")）\n");
    std::abort();
  }
  apply_box(*element, props);
  auto* typed = dynamic_cast<T*>(element);
  if (typed != nullptr && configure) configure(*typed);
  return *static_cast<T*>(element);
}

/// 子作用域：容器型组件的 `custom` + 子节点声明（如 ScrollView 内嵌 List）。
template <class T, class Fn>
auto custom_container(Composer& c, Fn&& children, std::function<void(T&)> configure = {},
                      const BoxProps& props = {}) -> T& {
  T& element = custom<T>(c, std::move(configure), props);
  BuildScope scope(c, &element);
  children();
  return element;
}

/// 叠加层（overlay）：模态/浮层内容挂到 `UiRoot` 的叠加层（在内容之上）。
///
/// `key` 是身份：同 key 复用同一个 overlay 宿主元素（帧间状态保持）；
/// **本次 build 不声明 = 本帧消失**（重组末尾清理未认领的 overlay）。
/// 典型用法：`if (open_.value()) overlay(c, "palette", {}, [&] { ...面板内容... });`
[[nodiscard]] auto overlay(Composer& c, std::string_view key, const BoxProps& props,
                          std::function<void()> children) -> Element&;

/// 菜单栏（数据驱动；`on_action(menu_id, item_id)` 是唯一动作出口）。
struct MenuItemData {
  std::string id{};
  std::string label{};
  bool separator{false};
};
struct MenuData {
  std::string id{};
  std::string label{};
  std::vector<MenuItemData> items{};
};
/// 声明菜单栏；返回 MenuBar 引用（调用方留存，供 `menu_panel_overlay` 挂下拉面板）。
/// `on_open_menu(index)` 由调用方接：把「打开哪个菜单」写进自己状态，下一帧由
/// `menu_panel_overlay` 声明面板。
[[nodiscard]] auto menu_bar(Composer& c, const std::vector<MenuData>& menus,
                            std::function<void(const std::string& menu,
                                               const std::string& item)> on_action,
                            std::function<void(std::size_t)> on_open_menu,
                            const BoxProps& props = {}) -> MenuBar*;
  /// 把 `bar` 的第 `index` 个菜单的下拉面板挂成 overlay（**只在菜单打开时调用**）。
/// 槽位 key 取 `bar->menu_id(index)`；不调用 → 下一帧 sweep 自动移除。
void menu_panel_overlay(Composer& c, MenuBar& bar, std::size_t index);

/// 右键上下文菜单：`anchor` 为期望的面板左上角（通常鼠标位置），条目直接用
/// 组件层的 `MenuItem`（`st/ui/components/navigation/menu.hpp`；dsl 层不另造镜像结构——
/// 上下文菜单的条目没有「菜单栏那套 MenuData/MenuItemData」的转发需求，
/// 声明处就是消费处）。
///
/// 从注册名 `"ContextMenu"` 造元素（与 `menu_bar` 同一条工厂路径），锚点与条目
/// 构造后写入（与 `ContextMenu::make` 工厂同一套两段式）。返回引用供接线
/// `on_close`（Esc / 点面板外 / 条目激活后由调用方摘除）；与 `menu_panel_overlay`
/// 同一「不声明 = 消失」语义：本帧不调，下一帧 sweep 自动移除。
///
/// 挂载形态提示：上下文菜单是 `FillViewport` 浮层，通常声明在 `overlay(c, key, ...)`
/// 槽位里而不是根层（dismiss barrier 才接得到 Esc / 点击，见回归
/// `dsl_context_menu_creates_from_registry_and_writes_anchor_items`）；条目每帧
/// 重设（`set_items` 内容没变就早退），声明式逐帧调用无额外代价。
[[nodiscard]] auto context_menu(Composer& c, math::Point anchor, std::vector<MenuItem> items,
                               const BoxProps& props = {}) -> ContextMenu&;

// —— 列表类（数据型子项走 sync 接口，v1 覆盖 List；Table/Tabs 见 v1.1）——
/// 列表项数据。
struct ListItemData {
  std::string key{};
  std::string label{};
  std::string subtitle{};
  /// 前置图标名（内置图标集；空 = 不画）。落点是 `ListItem::set_icon`。
  std::string icon{};
};
/// 列表（数据驱动；按 key 复用，语义同 List::sync_items）。
auto list(Composer& c, const std::vector<ListItemData>& items,
          std::function<void(std::size_t index)> on_click = {}, const BoxProps& props = {})
    -> Element&;
/// Tab 页数据（`Tabs::sync_tabs` 语义：key 复用，活动态跟 key）。
struct TabData {
  std::string key{};
  std::string label{};
  bool modified{false};
  bool closable{true};
};
/// 标签栏（数据驱动：按 key 复用标签元素）。
auto tabs(Composer& c, const std::vector<TabData>& items, std::size_t active,
          std::function<void(std::size_t)> on_change = {},
          std::function<void(const std::string& key)> on_close = {}, const BoxProps& props = {})
    -> Element&;

// —— 构造期属性组件（选项/列/节点在构造时给定；属性面表达不了）——

/// 下拉选项（`Select::set_options` 的声明式入口）。
struct SelectOptionData {
  std::string value{};
  std::string label{};
};
/// 下拉选择（选项 + 选中索引 + 变更回调，均数据驱动）。
auto select(Composer& c, const std::vector<SelectOptionData>& options,
            std::optional<std::size_t> selected = std::nullopt,
            std::function<void(std::size_t)> on_change = {}, const BoxProps& props = {})
    -> Element&;

/// 表格列定义。
struct TableColumnData {
  std::string label{};
  float width{kAuto};
};
/// 表格（列 + 行数据驱动；行点击回调）。
auto table(Composer& c, const std::vector<TableColumnData>& columns,
           const std::vector<std::vector<std::string>>& rows,
           std::function<void(std::size_t)> on_row_click = {}, const BoxProps& props = {})
    -> Element&;

/// 树节点（扁平化数组 + depth；数据表达状态——与 `Tree::sync_nodes` 同语义）。
struct TreeNodeData {
  std::string key{};
  std::string label{};
  bool expanded{false};
  bool is_dir{false};
  int depth{0};
  /// 行首图标名（`ui::Icon` 的名字；空 = 不画）。见 `TreeNode::icon`。
  std::string icon{};
};
/// 树（节点数组数据驱动；展开/选中回调）。
auto tree(Composer& c, const std::vector<TreeNodeData>& nodes,
          std::function<void(const std::string& key, bool expanded)> on_toggle = {},
          std::function<void(const std::string& key)> on_select = {}, const BoxProps& props = {})
    -> Element&;
/// For 控制流：数据数组按 key 对齐复用子元素。
///
/// **按 key 复用**（与 JS 侧 `ForEach`、与 `List::sync_items` 同一语义）：
/// 同一 key 的项在增删/重排后仍拿到**同一个元素**（id 形如 `Type@key`，与位置无关），
/// 于是外部按 id 引用（选择器/协议/脚本）不会因为“前面插了一项”而指到别的数据。
/// 中间插入/删除只动变化的那几项，已有元素不重建（元素级状态如滚动位置、
/// 编辑光标得以保留）。
///
/// ```cpp
/// for_each<Row>(c, rows.value(), [](const Row& r) { return r.id; },
///               [&](const Row& r, std::size_t index) {
///   list_item(c, {.text = r.name});   // index：回调里按位置动手（勾选/删除/上下移）时用
/// });
/// ```
///
/// 契约（与 hooks 同一类，不知道就会写错）：
/// - **`item_fn` 必须为每个 item 恰好声明一个顶层元素**（对齐单位是「一个子元素 ↔ 一个 key」）；
/// - **`item_fn` 可只收 item（不写第二参）**：弧数按签名分派，两种写法都编译得过——
///   不想用索引就不必写（不强迫每个调用方都接一个用不上的参数）；
/// - `key_fn` 返回的业务身份在一帧内**不得重复**（重复时后一个按位置落位）；
/// - 与 `sub_component` 不同，这里**不为每个 item 建独立作用域**——独立作用域需要
///   「每个 item 一个 Component」，而 `for_each` 的形态是就地声明（避免为简单列表
///   逼用户把 item 抽成组件）。需要 item 级细粒度失效时用 `sub_component`。
///
/// **`index` 参数为何必须给**（2026-10-05 新增，来自实战）：列表项的回调
/// （勾选 / 删除 / 上下移）都要知道“我是第几项”。没有它时只能拿业务 key 反查整份数据
/// （`find_if` 全表）——而当 key 用的是**显示文案**（“写周报”这类天然会重复的字符串）时，
/// 反查只能命中**第一**个同文案的项：界面表现为「点第二条的勾选框，第一条被勾上」。
/// 索引是唯一能确定“就是这一条”的凭据。
template <class T, class KeyFn, class ItemFn>
void for_each(Composer& c, const std::vector<T>& items, KeyFn key_fn, ItemFn item_fn) {
  // 先交整集合给重组器：它据此区分「还没轮到的兄弟」与「真残留」。
  std::vector<std::string> keys;
  keys.reserve(items.size());
  for (const T& item : items) keys.push_back(std::string(key_fn(item)));
  c.begin_keyed_region(keys);
  for (std::size_t index = 0; index < items.size(); ++index) {
    c.begin_keyed_item(keys[index], index);
    // 按签名分派：只收一个形参的 item_fn 也直接用（见上方契约）
    if constexpr (std::is_invocable_v<ItemFn&, const T&, std::size_t>) {
      item_fn(items[index], index);
    } else {
      item_fn(items[index]);
    }
    c.end_keyed_item();
  }
  c.end_keyed_region();
}

// ──────────────────────────────────────────────────────────────────────────

// ──────────────────────────────────────────────────────────────────────────
// 宿主：挂在应用上驱动重组
// ──────────────────────────────────────────────────────────────────────────

/// 声明式宿主：持有 Composer，接进 `st::app::Application` 的帧循环。
/// （M2 与 Application 集成；此处先提供独立可测的形态。）
class DeclarativeHost {
 public:
  explicit DeclarativeHost(UiRoot& root, Guardrails guardrails = {});
  /// **自登记**的收尾：落存活旗标，此后宿主回调直接返回（见构造函数注释）。
  ~DeclarativeHost();
  DeclarativeHost(const DeclarativeHost&) = delete;
  DeclarativeHost& operator=(const DeclarativeHost&) = delete;
  auto mount(std::shared_ptr<Component> root_component) -> bool;
  /// 子树挂载：声明式树挂到 `host` 的子位（宿主元素已在真值树上）。
  auto mount_into(Element& host, std::shared_ptr<Component> root_component) -> bool;
  /// 帧首推进（reconcile 有失效才做事；UiRoot 布局前调用）。
  /// 内部会先执行已投递的异步结果（`pump_async`）——异步任务的结果同帧可见。
  auto tick() -> ReconcileStats;
  /// 只推进异步结果（不起重组）；需要更细粒度控制时用。返回执行的任务数。
  auto pump_async() -> std::size_t;
  [[nodiscard]] auto dirty() const noexcept -> bool;
  [[nodiscard]] auto stats() const noexcept -> const ReconcileStats&;
  /// 底层 `Composer`（注入外部任务执行器等宿主级接线用；见 `set_executor`）。
  [[nodiscard]] auto composer() -> Composer& { return *composer_; }

 private:
  std::unique_ptr<Composer> composer_;
  ReconcileStats last_{};
  std::shared_ptr<std::atomic<bool>> alive_{};   ///< 登记回调的存活旗标
};

/// 子组件作用域：让一个子 `Component` 拥有**独立的重组作用域**——
/// 它订阅的状态变化只重跑它自己，不重跑父组件（更细粒度的失效传播）。
///
/// ```cpp
/// struct Page : Component {
///   State<int> title_seq{0};
///   void build(Composer& c) override {
///     column(c, {}, [&] {
///       text(c, [&] { return "标题 #" + std::to_string(title_seq.value()); });
///       sub_component(c, subs_[0]);   // 子组件内的状态变化不触发本函数重跑
///     });
///   }
///   std::vector<std::shared_ptr<Component>> subs_{std::make_shared<Sidebar>()};
/// };
/// ```
///
/// 实现要点：重跑前把当前组件/父游标压栈，子作用域的 `build()` 在**同一个 Composer**
/// 上运行（真值树位置由游标对齐）；失效时只把子作用域标脏，不脏父。
void sub_component(Composer& c, std::shared_ptr<Component> component,
                   std::string_view key = {});

/// 便捷挂载：root + component → 挂载并立即重组一次（无头测试/简单场景）。
auto mount(UiRoot& root, std::shared_ptr<Component> root_component, Guardrails guardrails = {})
    -> std::unique_ptr<DeclarativeHost>;

/// 便捷挂载（子树形态）：声明式树挂到既有元素 `host` 下并立即重组一次。
/// 宿主界面里「一页用声明式描述」的场景用它（整根语义见 `mount`）。
auto mount_into(UiRoot& root, Element& host, std::shared_ptr<Component> root_component,
                Guardrails guardrails = {}) -> std::unique_ptr<DeclarativeHost>;

/// 异步资源 hook（≈ JS 侧 `useResource`）：
///
/// ```cpp
/// const auto data = resource<std::vector<std::string>>(c, [](const std::string& query) {
///   return st::fs::list(query);          // 工作线程上跑（不阻塞帧）
/// }, query.value());
/// if (data.value().status == AsyncStatus::Ok) text(c, [&]{ return data.value().value.size(); });
/// ```
///
/// - `input` 变化 → 重发（**旧代翻牌取消**：迟到结果丢弃）；相等则不重发；
/// - fetcher 在**工作线程**执行，结果经 `Composer::pump_async()` 回主线程写状态
///   （跨线程写 State 会与遍历中的树竞争——硬约束）；
/// - `T` 是资源值的类型（fetcher 的返回类型）。
///
/// **取消**：需要提前退出长任务时，让 fetcher 收 `AsyncCancel` 参数——
/// 在耗时点检查 `cancel.is_cancelled()` 并返回（这是 C++ 里唯一安全的取消方式，
/// 强杀线程会留下锁/堆损坏）：
///
/// ```cpp
/// resource<Data>(c, [](const std::string& q, AsyncCancel cancel) {
///   for (auto& chunk : chunks(q)) {
///     if (cancel.is_cancelled()) return Data{};   // 输入已变，不必算完
///     accumulate(chunk);
///   }
///   return result;
/// }, query.value());
/// ```
/// `memo`（≈ `remember` / `useMemo`）：依赖未变则复用上次结果，变了才重算。
///
/// ```cpp
/// const auto rows = dsl::memo<std::vector<Row>>(c, [&] { return filter(items.value()); },
///                                               Deps{{&items, &query}});
/// ```
///
/// 「变了才重算」的判据 = 依赖集的 `(指针, 写版本)` 指纹（§状态系统的 Deps）。
/// 结果缓存在 hook 槽里（跨重组保持）；**槽对齐按调用点序号**——与 `resource` 同规则，
/// 所以 `memo` 不能写在条件分支里（同 React Hooks 的规则）。
template <class T, class Fn>
[[nodiscard]] auto memo(Composer& c, Fn&& fn, const Deps& deps) -> const T& {
  const std::string signature = deps_signature(deps);
  State<MemoSlot<T>>& slot = c.state_slot<MemoSlot<T>>(c.hook_index(), MemoSlot<T>{});
  const MemoSlot<T>& current = slot.peek();
  if (!current.valid || current.signature != signature) {
    MemoSlot<T> next;
    next.valid = true;
    next.signature = signature;
    next.value = static_cast<T>(fn());
    slot.peek_mut() = std::move(next);   // 非响应式写：缓存槽不是界面状态
  }
  return slot.peek().value;
}

/// `effect`（≈ `useEffect` / `LaunchedEffect`）：依赖变化时执行一次。
///
/// - 依赖指纹未变 → 不重跑；变了 → **先跑上次的清理**，再跑本次的体；
/// - 体可返回清理函数（`[]() -> std::function<void()>`），也可以什么都不返回；
/// - 执行时机是**本帧重组结束之后**（不是 build 中途）：副作用里写状态属于连锁写，
///   隔帧生效——内联执行的那次写会被同帧脏标记清理吞掉（界面停在旧值）。
/// - Composer 析构时跑全部清理（≈ 组件卸载）。
///
/// ```cpp
/// dsl::effect(c, [&] {
///   auto conn = subscribe(topic.value());
///   return [conn] { conn.close(); };        // 清理（可省略）
/// }, Deps{{&topic}});
/// ```
template <class Fn>
void effect(Composer& c, Fn&& fn, const Deps& deps) {
  using Result = std::invoke_result_t<Fn&>;
  if constexpr (std::is_void_v<Result>) {
    c.effect_impl(
        [body = std::forward<Fn>(fn)]() mutable -> std::function<void()> {
          body();
          return {};
        },
        deps);
  } else {
    c.effect_impl(
        [body = std::forward<Fn>(fn)]() mutable -> std::function<void()> { return body(); }, deps);
  }
}

/// `ref`（≈ `useRef` / `remember { mutableStateOf() }` 的非响应式版）：
/// 跨重组稳定的可变槽。**改它不触发重组**（要驱动界面就用 `State`）。
///
/// 典型用途：跨帧保留的元素指针/定时器号/游标等「实现细节状态」，
/// 与「界面状态」分开——后者写一次就要重建界面，前者写不该重建。
///
/// ```cpp
/// auto& pending = dsl::ref<bool>(c, false);   // 同一调用点每帧拿回同一个槽
/// ```
template <class T>
[[nodiscard]] auto ref(Composer& c, T initial = {}) -> T& {
  State<T>& slot = c.state_slot<T>(c.hook_index(), std::move(initial));
  return slot.peek_mut();
}

/// `persisted`（≈ JS 侧 `usePersisted`）：**会话级持久**状态。
///
/// 与 `state_slot`（按调用点序号）的区别在**身份**：按名字取槽——跟顺序无关，
/// 而且组件被条件分支剪掉又重新声明时值还在（这正是「持久」的含义）。
/// 生命周期 = Composer（即会话）。
///
/// ```cpp
/// auto& draft = dsl::persisted<std::string>(c, "editor.draft", "");
/// ```
template <class T>
[[nodiscard]] auto persisted(Composer& c, const std::string& key, T initial = {}) -> State<T>& {
  return c.persisted_slot<T>(key, std::move(initial));
}

template <class T, class Fetcher, class Input>
[[nodiscard]] auto resource(Composer& c, Fetcher fetcher, const Input& input)
    -> State<AsyncValue<T>>& {
  const std::size_t slot = c.hook_index();
  State<AsyncValue<T>>& cell = c.state_slot<AsyncValue<T>>(slot, AsyncValue<T>{});
  // 输入指纹（相等的输入不重发）；支持 string / 算术 / 字符串可转换类型
  std::string fingerprint;
  if constexpr (std::is_convertible_v<Input, std::string>) {
    fingerprint = std::string(input);
  } else if constexpr (std::is_arithmetic_v<Input>) {
    fingerprint = std::to_string(input);
  } else {
    // 不可序列化的类型（自定义结构体）：用**对象地址**作指纹。
    // 语义：同一对象（地址不变）视为同一输入，不重发；换了对象则重发。
    // 这是保守而正确的选择（宁可多发不少发）——真要精确比较就传可比较的输入。
    fingerprint = std::to_string(reinterpret_cast<std::uintptr_t>(&input));  // lint-allow: L6 地址作指纹（不可序列化类型的保守回退，非哨兵解引用）
  }
  const std::uint64_t token = c.async_begin(slot, std::move(fingerprint));
  if (token != 0) {
    AsyncValue<T> pending{};
    pending.status = AsyncStatus::Pending;
    cell.set(std::move(pending));
    const AsyncCancel cancel = c.async_cancel_for(token);   // 交给 fetcher：耗时点可提前退出
    Input input_copy = input;
    c.async_run<T>(
        [fetcher, input_copy, cancel]() -> AsyncValue<T> {
          AsyncValue<T> result;
          try {
            if constexpr (std::is_invocable_v<Fetcher, Input, AsyncCancel>) {
              result.value = fetcher(input_copy, cancel);   // fetcher 想收取消牌
            } else {
              result.value = fetcher(input_copy);            // 常规 fetcher
            }
            result.status = AsyncStatus::Ok;
          } catch (const std::exception& error) {
            result.status = AsyncStatus::Error;
            result.error = error.what();
          } catch (...) {
            result.status = AsyncStatus::Error;
            result.error = "未知异常";
          }
          return result;
        },
        token, &cell);
  }
  return cell;
}

/// 元素工厂：类型名 → 构造（dsl 内部与后续协议/脚本建元素共用；未知类型返回 nullptr）。
///
/// ## “按名字造组件”是**可选能力**，这里用注册表而非直接调用
///
/// 按名字造意味着**整套组件都得在产物里**（编译期不知道会造哪个）。
/// 而只有 XML / 脚本 / 协议驱动的界面需要它——直 `new` 组件的应用不需要。
///
/// 所以全量导入的实现（`dsl_component_imports.cpp`）靠**静态初始化器自注册**
/// 把函数挂到下面的注册表；本文件只在注册表非空时调用它。
/// 效果：不用按名造组件的应用中，那个 `.o` 是归档成员、无人引用 → **不进产物**
/// （实测 `gedou` 因此省下 656 KB）。
[[nodiscard]] auto make_element(std::string type) -> std::unique_ptr<Element>;

/// 保证**框架自带的全部组件**已导入（一次，惰性）。
///
/// 实现（与 `import_all_components()` 的调用）住在 `dsl_component_imports.cpp`。
/// **只有按名创建的入口才调用它**：`xml_ui.cpp`（XML 标签）、`script_bridge.cpp`
/// （`ui.create("Tree")`）、`control/server.cpp`（协议 `create`）。
///
/// 为什么必须这样分：`dsl::make_element` 只是上述三处的共用工具，若它在
/// `dsl.cpp` 里直接引用本函数，链接器会把整套组件拉进**每一个** UI 应用
/// （实测 `gedou` 白背 656 KB —— 它一个组件都不按名字建）。
void ensure_builtin_components_imported();

/// **外部（示例级）组件注册**：把一个自定义 `Element` 子类接入声明式。
///
/// ## 为何需要这个口子
///
/// `make_element` 只查**内置**组件表（`ST_COMPONENT_LIST`，框架自己的 48 个）——
/// 而 `custom<T>` 的全部实现都建立在“能从名字造出元素”上。于是**示例级的自绘
/// 组件**（鏤月的 `CanvasView`、裁云的时间轴）无法用 `custom<T>`：
/// 它们不该为了能被声明式创建而挤进框架的组件清单（那会让框架的公开组件面
/// 被具体示例的需求撑大，而单测 `dsl_registry_*` 也在守那张表的唯一性）。
///
/// 实测（鈥月落地时）：没有这个口子时，唯一的替代写法是“先 `custom<Panel>`
/// 造个容器、再手工 `add_child` 把自绘元素塞进去”——那条路有两个坑：
/// ① 自绘元素处于声明式树里但不被重组器认领（帧间会被当“多余子元素”摘掉）；
/// ② 声明式重组重建容器时，自绘元素与它的帧间状态一起没了。
///
/// ## 契约
///
/// - `type` 是**稳定性契约**（同 `ST_COMPONENT_LIST` 的注册名）：它与
///   `T::type()` 返回值一致，也是 `custom<T>` 向重组器报的名字；
/// - **不得与内置名重名**（重名时 `make_element` 先命中内置表，外部注册**静默失效**）；
///   重名会在注册时就返回 false；
/// - 在**启动期**注册（建界面之前）——不提供注销：声明式元素的生命周期
///   跨越若干帧，中途抽走工厂会让它们变成悬垂指针。
///
/// 用法（示例的 `main()` 开头）：
/// ```cpp
/// (void)st::ui::dsl::register_element_type<louyue::CanvasView>("CanvasView");
/// ```
namespace detail {
/// `register_element_type<T>` 的非模板落点（实现在 `dsl.cpp`）。
///
/// 单独一个函数而不写成 `inline` 模板体：注册表是**进程级状态**，定义散在头里
/// 会变成每个 TU 各一份——那正是“注册了却查不到”的经典成因。
[[nodiscard]] auto register_external_element(
    std::string type, std::function<std::unique_ptr<Element>()> create) -> bool;
}  // namespace detail

template <class T>
auto register_element_type(std::string type) -> bool {
  static_assert(std::is_base_of_v<Element, T>,
                "register_element_type<T> 的 T 必须是 Element 的子类");
  // 同时登记**类型名**：`element_type_name<T>()` 靠 token 查它
  //（不再需要为每个外部类型手写 `type_name` 特化）。
  detail::register_element_type_by_token(detail::element_type_token<T>(), type);
  return detail::register_external_element(
      std::move(type), [] { return std::unique_ptr<Element>(std::make_unique<T>()); });
}

/// 取类型的注册名。
///
/// **唯一**一条查表路径：内置类型在 `dsl.cpp` 启动期由 `ST_COMPONENT_LIST` 的
/// token 展开登记，外部类型由 `register_element_type<T>` 登记。
///
/// 为何不写成“先查外部表、没有则回退 `type_name<T>()`”：那是一个**运行时**分支，
/// 两支都会被 ODR-use——而外部类型只有 `type_name` 的声明、没有定义，链接期就报
/// 未定义符号（实测 `undefined symbol type_name<CanvasView>`）。
/// 启动期登记把选择从“运行时”提到“登记时”，`type_name<T>` 因此**只在
/// `dsl.cpp` 内部使用**，头文件路径不再碰它。
template <class T>
[[nodiscard]] auto element_type_name() -> std::string {
  // 两条来源都要查：
  // ① 组件头自注册（`ST_UI_COMPONENT`）→ `component_registry` 的 token 表；
  // ② 示例级注册（`register_element_type<T>`）→ `detail` 的外部 token 表。
  // 先查①：自注册是"include 了那个头"的直接后果，比运行期注册更权威。
  if (auto name = ::st::ui::component_registry::type_name_of(detail::element_type_token<T>());
      !name.empty()) {
    return name;
  }
  return detail::lookup_element_type(detail::element_type_token<T>());
}

/// `type_name<T>()` 的定义（2026-11-08 起与 `element_type_name` **完全同一条路**）。
///
/// ## 为何不再是一张手写特化表
///
/// 原先它是 `dsl.cpp` 里由 `ST_COMPONENT_LIST` 展开的特化表（一个组件一行，
/// 忘了加 → `custom<T>` 报「未注册」）。现在**注册名就在组件自己的头里**
/// （`ST_UI_COMPONENT(::st::ui::Button, "Button")`），它在静态初始化期通过
/// `register_element_type_by_token` 把「类型 token → 名字」登进同一张表。
/// 于是 `type_name<T>` 只是"查那张表"，与 `element_type_name<T>` **同一个函数体**。
///
/// 为何两个名字都保留：`type_name` 是既有公开面（单测与文档里都按它写），
/// `element_type_name` 是 `custom<T>` 的实际入口。合成一个会改公开 API，收益为零。
template <class T>
[[nodiscard]] auto type_name() -> std::string {
  return element_type_name<T>();
}

/// 全部可声明组件的注册名（内置 + 已注册的外部类型，按清单顺序）。
///
/// 用途：诊断、控制协议 `ui.create` 的合法类型枚举，以及**一致性单测**——
/// 钉住「`make_element(名)` 构造出的元素，其 `type()` 就是该名；且 `custom<T>` 取的
/// 名字也在表里」这一不变量。原先是两套表，破了吗编译器不会说（静默失效的温床）。
[[nodiscard]] auto registered_element_types() -> std::vector<std::string>;

}  // namespace st::ui::dsl
