#pragma once

/// **通用数值相位**：把「一个 0..1 的标量按时间缓动地走到目标值」这件事
/// 从组件手里收回到框架。
///
/// ## 为什么需要它（这笔账记在 BACKLOG「统一动画系统」里）
///
/// 框架已有 `anim`（关键帧 + 过渡），但它作用的对象是**已知样式属性**
/// （`Property`：opacity / translate / background / radius …）。
/// 而组件的自定义标量不在那张表里：
///
/// | 组件 | 自写标量 | 语义 |
/// |---|---|---|
/// | `Switch` | `toggle_time_` | 滑块位置 0↔1 |
/// | `Accordion` | 展开进度 | 面板高度 0↔1 |
/// | `ProgressRing` | 扫掠相位 | 无限循环 |
/// | `Tabs` | 指示条位置 | 索引间移动 |
///
/// 于是每个组件各写一套「起点时间 + 是否还在动 + 续帧 + 报脏区」。
/// **实测代价（2026-12-07）**：`Switch` 漏了其中三件事中的三件，用户报
/// 「点完卡在中间」→「背景变了钮没动，鼠标移走才动」→「还是不丝滑」，
/// 三轮返工。漏任何一件的症状都不同、都不报错：
///
/// 1. 漏「起点 `request_animation`」→ 一帧都不动（死锁，见下）；
/// 2. 漏「绘制期重立」→ 只出一帧就停（消费-重立协议的要求）；
/// 3. 漏「只报自己那块脏区」→ 每帧整帧重绘（`damage_too_large`）。
///
/// 本类型把这四件事（起点 / 重立 / 脏区 / 收敛）一次做完，
/// 组件只剩「`to(目标)`」与「`value()`」两句。
///
/// ## 用法
///
/// ```cpp
/// // 成员：ScalarPhase open_;   // 需可读也可写（绘制期会推进）
///
/// void Accordion::set_expanded(bool on) {
///   open_.to(on ? 1.0f : 0.0f, context);   // 目标变了才起动画
/// }
/// auto Accordion::paint_content(const RenderContext& ctx, Surface& canvas) const {
///   const float progress = open_.advance(ctx, damage_rect());  // 推进 + 续帧 + 报脏
///   ...
/// }
/// ```
///
/// ## 三条设计取舍（都不是随意定的）
///
/// **① 只做标量，不做任意属性**。标量覆盖了上表全部真实需求，而“任意属性”
/// 会退化成又一个泛型插值框架（缓存、类型擦除、可比较性…），收益不抵成本。
///
/// **② 不建独立时间线程**。UI 树是单线程的，时间线程回调改树要么加锁
/// （每帧锁树）要么投递回主线程（还是回到帧循环）。而动画要的是
/// **跟垂直同步对齐**，不是微秒级精度——`wake_at_` 已经能做到“睡到那一刻”。
/// 统一驱动点就在 `Element::on_time_advance()` 与各组件绘制期，两者都在主线程帧内。
///
/// **③ 脏区由调用方给**。框架不知道“滑块只占控件左侧 40px”，
/// 而报整块 bounds 会让整页退化成整帧重绘（第 3 条症状）。所以 `advance`
/// 要求传一块矩形：组件最清楚自己哪部分会变。

#include <cmath>

#include "st/math/geometry.hpp"

namespace st::ui {

/// 缓动曲线（本类型自足，不依赖主题：主题只提供**时长**）。
///
/// 为什么曲线不查主题：曲线是语义（“滑块该怎样到位”），
/// 而主题该管的是快慢与配色。两者混在一处会让“换主题改手感”变成意外。
enum class PhaseEasing {
  Linear,
  /// 减速（快起慢收）——UI 里绝大多数状态变化的默认手感。
  EaseOut,
  /// 加速（慢起快收）——退场/收起更自然。
  EaseIn,
  EaseInOut,
};

namespace detail {
/// 三次缓出（与 CSS `ease-out` 同族）：t' = 1-(1-t)³。足够，且零依赖。
[[nodiscard]] inline auto phase_ease(PhaseEasing easing, float t) noexcept -> float {
  if (t <= 0.0F) return 0.0F;
  if (t >= 1.0F) return 1.0F;
  const float inv = 1.0F - t;
  switch (easing) {
    case PhaseEasing::Linear:
      return t;
    case PhaseEasing::EaseIn:
      return t * t * t;
    case PhaseEasing::EaseOut:
      return 1.0F - inv * inv * inv;
    case PhaseEasing::EaseInOut:
      return t < 0.5F ? 4.0F * t * t * t : 1.0F - 4.0F * inv * inv * inv;
  }
  return t;
}
}  // namespace detail

/// 一个 0..1 的标量，按时间缓动地走向目标值。
///
/// 内部状态只有五个字段，`mutable` 的部分都靠 `advance()` 推进——
/// 因为它必须在 `paint_content`（const 方法）里跑。
class ScalarPhase {
 public:
  ScalarPhase() = default;
  explicit ScalarPhase(float initial) noexcept : current_(initial), target_(initial) {}

  // ── 配置（构造期或运行期都行；改时长不影响正在进行的动画的**起点**）──
  void set_easing(PhaseEasing easing) noexcept { easing_ = easing; }
  [[nodiscard]] auto easing() const noexcept -> PhaseEasing { return easing_; }
  /// 进度归零时是否直接落到目标（`duration <= 0` 时总是直落）。
  void set_duration_ms(double ms) noexcept { duration_ms_ = ms < 0.0 ? 0.0 : ms; }
  [[nodiscard]] auto duration_ms() const noexcept -> double { return duration_ms_; }

  // ── 起点 ──
  /// 立刻落到目标（不走动画；`set_checked(初始值)` / 首帧用）。
  void snap(float value) noexcept {
    current_ = clamp01(value);
    target_ = current_;
    animating_ = false;
    start_seconds_ = 0.0;
    from_ = current_;
  }

  /// 设定新目标。`now_seconds` 传 `context.time_seconds`。
  ///
  /// 语义上**等于 CSS transition**：从**当前显示值**补间到新目标
  /// （不是从上一次目标重来——连点两次时这很重要，否则滑块会跳回去）。
  ///
  /// ⚠ **目标没变时不重置起点**（`from_` / `start_seconds_` 保持不变）。
  /// 调用方通常在每帧绘制里调本方法；若目标没变还重置，`elapsed` 永远为 0、
  /// 值永远停在起点——而 `animating()` 又是 true，看上去像“卡在旧位置”。
  /// 实测 2026-12-07（`SegmentedControl` 的 `RectPhase` 同型缺陷）。
  ///
  /// 返回是否**真的起了动画**（目标没变、或时长为 0 时返回 false），
  /// 调用方据此决定要不要报脏区/申请续帧。
  auto to(float value, double now_seconds) noexcept -> bool {
    const float wanted = clamp01(value);
    if (wanted == target_) return false;
    target_ = wanted;
    if (duration_ms_ <= 0.0 || current_ == target_) {
      current_ = target_;
      animating_ = false;
      return false;
    }
    from_ = current_;
    start_seconds_ = now_seconds;
    animating_ = true;
    return true;
  }

  // ── 推进（每帧一次，在绘制期调用）──
  /// 按 `now_seconds` 推进到该时刻的值。**幂等**：同一时刻调多次结果相同
  /// （两处都推进不会跑成两倍速——`elapsed` 由绝对时间算，不累加）。
  auto sample(double now_seconds) const noexcept -> float {
    if (!animating_) return current_;
    const double duration = duration_ms_ / 1000.0;
    if (duration <= 0.0) return target_;
    const double elapsed = now_seconds - start_seconds_;
    if (elapsed >= duration) return target_;
    if (elapsed <= 0.0) return from_;
    const float t = detail::phase_ease(easing_, static_cast<float>(elapsed / duration));
    return from_ + (target_ - from_) * t;
  }

  /// 推进并**吸收结果**；返回本帧该显示的值。
  ///
  /// 这是组件在 `paint_content` 里唯一需要调的推进入口。它负责：
  /// ① 按当前时刻算值；② 到达终点时**收敛**（`animating_ = false`，
  /// 之后不再要求续帧——否则帧循环永不停止，静止界面持续重绘）。
  auto advance(double now_seconds) const noexcept -> float {
    if (!animating_) return current_;
    const float value = sample(now_seconds);
    const double duration = duration_ms_ / 1000.0;
    if (duration <= 0.0 || now_seconds - start_seconds_ >= duration) {
      current_ = target_;
      animating_ = false;
      return target_;
    }
    current_ = value;
    return value;
  }

  // ── 查询 ──
  [[nodiscard]] auto value() const noexcept -> float { return current_; }
  [[nodiscard]] auto target() const noexcept -> float { return target_; }
  [[nodiscard]] auto animating() const noexcept -> bool { return animating_; }
  /// 从起点到现在是否真的在等时间（诊断用；与 `animating` 同义，语义更清楚）。
  [[nodiscard]] auto in_flight() const noexcept -> bool { return animating_; }

 private:
  static auto clamp01(float value) noexcept -> float {
    if (value < 0.0F) return 0.0F;
    if (value > 1.0F) return 1.0F;
    return value;
  }

  // 推进点发生在 `paint_content`（const 方法）里，所以推进下列状态的成员都必须是
  // `mutable`。这一点刻意保留：动画的“当前显示值”本质上是个**缓存**，
  // 不是对象的逻辑状态（逻辑状态是 `target_`，它由非 const 的 `to()` 改），
  // 所以 const 方法里刷新它是正当的。
  mutable float current_{0.0F};
  float target_{0.0F};
  float from_{0.0F};
  mutable double start_seconds_{0.0};
  double duration_ms_{200.0};   // 与主题 `motion_normal` 的默认量级一致
  PhaseEasing easing_{PhaseEasing::EaseOut};
  mutable bool animating_{false};
};

// ────────────────────────────────────────────────────────────────────────────
// RectPhase：四个标量同驱动
// ────────────────────────────────────────────────────────────────────────────

/// 一个矩形随目标变化而补间（四个边同起同落）。
///
/// ## 为何不能简单用四个 `ScalarPhase`
///
/// 四个相位各自持有一个 `start_seconds_`：先后调两次 `to()` 会让它们
/// **起步时刻不同**——视觉上就是“左边先动、右边跟牛”。而指示条类是**一个整体**
/// 从旧位置滑到新位置，四个边必须用同一个时钟与同一条曲线。
///
/// 所以这个类型自己持一份时钟，四个值只是同一条时间轴上的四个标量。
///
/// ## 适用
///
/// `Tabs` 指示条（x / width 双变量）、`SegmentedControl` 滑块（四边全变）、
/// 以及任何“一个矩形从 A 滑到 B”的场景。
class RectPhase {
 public:
  RectPhase() = default;
  explicit RectPhase(math::Rect initial) noexcept : current_(initial), target_(initial) {}

  void set_easing(PhaseEasing easing) noexcept { easing_ = easing; }
  void set_duration_ms(double ms) noexcept { duration_ms_ = ms < 0.0 ? 0.0 : ms; }

  /// 立刻落到目标（初始值 / 静态帧）。
  void snap(math::Rect value) noexcept {
    current_ = value;
    target_ = value;
    from_ = value;
    animating_ = false;
  }

  /// 设定新目标（语义同 `ScalarPhase::to`：从**当前显示值**补间）。
  ///
  /// ⚠ **目标没变时不会重置起点**（`from_` / `start_seconds_` 保持不变）。
  /// 这条很关键：调用方通常在每帧的绘制里调本方法，若目标没变还重置起点，
  /// `elapsed` 永远为 0、值永远停在起点（症状：`animating()` 为真但位置不动）。
  /// 实测 2026-12-07：`SegmentedControl` 就是这样“卡在旧位置”的。
  auto to(math::Rect value, double now_seconds) noexcept -> bool {
    if (same(value, target_)) {
      // 目标相同：只补上“若上次因时长为 0 直接落位”的边界，不动起点。
      return false;
    }
    const math::Rect previous_target = target_;
    target_ = value;
    if (duration_ms_ <= 0.0 || same(current_, target_)) {
      current_ = target_;
      animating_ = false;
      return false;
    }
    // 目标真变了：从当前显示值重新起步。
    from_ = current_;
    start_seconds_ = now_seconds;
    animating_ = true;
    (void)previous_target;
    return true;
  }

  /// 按时刻采样（幂等）。
  [[nodiscard]] auto sample(double now_seconds) const noexcept -> math::Rect {
    if (!animating_) return current_;
    const double duration = duration_ms_ / 1000.0;
    if (duration <= 0.0) return target_;
    const double elapsed = now_seconds - start_seconds_;
    if (elapsed >= duration) return target_;
    if (elapsed <= 0.0) return from_;
    const float t = detail::phase_ease(easing_, static_cast<float>(elapsed / duration));
    return math::Rect{from_.x + (target_.x - from_.x) * t, from_.y + (target_.y - from_.y) * t,
                      from_.width + (target_.width - from_.width) * t,
                      from_.height + (target_.height - from_.height) * t};
  }

  /// 推进并吸收；到终点时收敛（`animating()` 转 false）。
  auto advance(double now_seconds) const noexcept -> math::Rect {
    if (!animating_) return current_;
    const double duration = duration_ms_ / 1000.0;
    if (duration <= 0.0 || now_seconds - start_seconds_ >= duration) {
      current_ = target_;
      animating_ = false;
      return target_;
    }
    const math::Rect value = sample(now_seconds);
    current_ = value;
    return value;
  }

  [[nodiscard]] auto value() const noexcept -> math::Rect { return current_; }
  [[nodiscard]] auto target() const noexcept -> math::Rect { return target_; }
  [[nodiscard]] auto animating() const noexcept -> bool { return animating_; }

 private:
  static auto same(math::Rect a, math::Rect b) noexcept -> bool {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
  }

  mutable math::Rect current_{};
  math::Rect target_{};
  math::Rect from_{};
  mutable double start_seconds_{0.0};
  double duration_ms_{200.0};
  PhaseEasing easing_{PhaseEasing::EaseOut};
  mutable bool animating_{false};
};

}  // namespace st::ui
