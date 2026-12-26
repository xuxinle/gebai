#pragma once

/// `st::MoveOnlyFunction<Sign>`：**只可移动**的可调用对象容器。
///
/// ## 为什么需要这一层（2026-01 实测）
///
/// 框架用 `std::move_only_function<void()>`（C++23）承载线程池任务队列
/// （见 `st/core/thread_pool.hpp`）。C++23 标准有这个类，但**两族标准库并不同步**：
/// - libstdc++（GCC 16）：有；
/// - **libc++（wasi-sdk 35 / llvm 23 自带那份）：没有**——`__cpp_lib_move_only_function`
///   被注释掉、`<functional>` 里查无此类，报 `no template named 'move_only_function'
///   in namespace 'std'`。于是整条 wasm 构建（走 wasi-sdk 的 libc++）卡在 thread_pool.hpp。
///
/// 本头给出**同签名的最小替身**：有标准实现时直接别名过去（零成本、零差异），
/// 没有时用 type-erasure 顶上（虚函数 + 一次堆分配，与 `std::function` 同量级）。
/// 调用方统一写 `st::MoveOnlyFunction<void()>`，不再各写 `#ifdef`。
///
/// 当前只实例化 `void()` 签名（框架唯一在用的形态）；替身也只实现无参调用——
/// 若将来要 `MoveOnlyFunction<void(int)>`，在 `Concept` 与 `Model` 的 `call` 处补参数即可
/// （不要提前写没人用的通用模板分支）。

#include <cstddef>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>

namespace st {

#if defined(__cpp_lib_move_only_function)

/// 标准库有 `std::move_only_function`（libstdc++ / libc++ 新版）→ 直接别名，零开销。
template <class Signature>
using MoveOnlyFunction = std::move_only_function<Signature>;

#else

/// 标准库没有 `std::move_only_function`（libc++ 23 / wasi-sdk）→ 最小替身。
///
/// 语义与标准版对"只移动、无拷贝"的那部分一致：可默认构造、可空、可 `explicit bool`、
/// 可 `operator()`、可移动、不可拷贝。**不可拷贝**是刻意的（线程池任务里可能捕获
/// `unique_ptr`；若这里退化成 `std::function`，那类任务就编不过，且悄悄改变契约）。
///
/// 只支持 `void()` 这一种签名（见文件头的说明）。
template <class Signature>
class MoveOnlyFunction;

template <>
class MoveOnlyFunction<void()> {
 public:
  MoveOnlyFunction() noexcept = default;
  // NOLINTNEXTLINE(*-explicit-constructor)：与标准版一致，nullptr 可隐式
  MoveOnlyFunction(std::nullptr_t) noexcept {}

  /// 由任意可调用对象构造（lambda / 函数指针 / 仿函数）。
  ///
  /// 排除自身（否则会把 `MoveOnlyFunction` 当成"可调用对象"再包一层——
  /// 那会导致移动构造被模板抢走，而不是走默认的移动构造）。
  template <class Fn,
            std::enable_if_t<!std::is_same_v<std::decay_t<Fn>, MoveOnlyFunction>, int> = 0>
  // NOLINTNEXTLINE(*-explicit-constructor)：与标准版一致，lambda 可隐式转
  MoveOnlyFunction(Fn&& fn) : impl_(std::make_unique<Model<std::decay_t<Fn>>>(std::forward<Fn>(fn))) {}

  MoveOnlyFunction(MoveOnlyFunction&&) noexcept = default;
  auto operator=(MoveOnlyFunction&&) noexcept -> MoveOnlyFunction& = default;
  MoveOnlyFunction(const MoveOnlyFunction&) = delete;
  auto operator=(const MoveOnlyFunction&) -> MoveOnlyFunction& = delete;
  ~MoveOnlyFunction() = default;

  /// 是否持有可调用对象（空对象为 false）。
  explicit operator bool() const noexcept { return impl_ != nullptr; }

  /// 调用。**空对象是未定义行为**（与标准版一致；调用方先判 `operator bool`）。
  void operator()() const {
    if (impl_ != nullptr) impl_->call();
  }

 private:
  struct Concept {
    virtual ~Concept() = default;
    virtual void call() = 0;
  };

  template <class Fn>
  struct Model final : Concept {
    explicit Model(Fn&& fn) : fn_(std::move(fn)) {}
    void call() override { fn_(); }
    Fn fn_;
  };

  std::unique_ptr<Concept> impl_{};
};

#endif

}  // namespace st
