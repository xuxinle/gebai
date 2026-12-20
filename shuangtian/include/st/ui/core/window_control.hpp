#pragma once

/// 自绘窗框的**平台中立**契约：窗口边缘判定 + 窗口控制端口。
///
/// 为什么这两样放在 `ui` 而不是 `shell`：**依赖方向**。`shell.hpp` 已经包含
/// `st/ui/core/element.hpp`（事件类型），`ui` 反向包含 shell 会成环；而窗框组件（`ui::TitleBar`）
/// 必须能直接调"最小化/最大化/关闭/拖动"，平台后端也必须用**同一个**边缘判定
/// （否则"同一次拖拽在 Windows 与 Linux 上差几像素"就成了没法复现的幽灵）。
/// 于是：契约放 `ui`（无平台依赖），`shell::Backend` 实现它，`app` 层把两者接起来。
///
/// 本文件**不包含任何系统头**，也不认识窗口系统（`CONVENTIONS.md` §10 第 1 条）。

#include <cstdint>

#include "st/math/geometry.hpp"

namespace st::ui {

/// 窗口边缘/角落（自绘窗框的缩放命中区）。
enum class WindowEdge : std::uint8_t {
  None,
  Left,
  Right,
  Top,
  Bottom,
  TopLeft,
  TopRight,
  BottomLeft,
  BottomRight,
};

/// 缩放命中带宽（逻辑像素）。
///
/// 6px 是实测手感阈值：窗口边缘没有系统边框可"看着抓"，太窄会让自绘窗框变得难用。
/// 后端与 UI 必须取同一个值——这是"判定只有一份"的一部分。
inline constexpr float kWindowResizeBorder = 6.0f;

/// **角部**命中带宽度（逻辑像素），比边宽。
///
/// 为何角要单独加宽（用户实测："圆角没有斜向拖动的能力"）：
/// 角命中要求**同时**落在水平带与垂直带内，可抓区就是 `band × band` 的正方形。
/// 按边的 6px 算，1.5× DPI 下只有 **9×9 物理像素** —— 鼠标很难正对那个小方块，
/// 实际操作中几乎总是先命中了上/左边（变成单向缩放）。
///
/// 加倍到 12px 后角区是 18×18 物理像素，才和系统窗口角的手感相当。
/// 这里只放宽角，边宽保持 6px（边一旦变宽，从侧边拖窗口就变成拖缩放）。
inline constexpr float kWindowCornerResizeBorder = 12.0f;

/// 窗口边缘判定（**纯函数，所有平台共用**）：`point` 为窗口内（或邻近）的**逻辑**坐标，
/// `size` 为窗口逻辑尺寸，`border` 为缩放带宽。
///
/// 落在带外（含远离窗口的点）一律返回 `None`——Win32 的 `WM_NCHITTEST` 在拖拽期间会收到
/// 远离窗口的坐标（鼠标可以跑到屏幕另一角），不设上界就会把"指针在屏幕另一头"当成
/// "正在抓左边框"，表现为"鼠标在别处、窗口却跟着变宽"。
[[nodiscard]] auto resize_edge_at(math::Point point, math::Size size, float border) noexcept
    -> WindowEdge;

/// 窗口控制端口：自绘窗框把窗口级动作转给宿主（"存在"与"可用"是两件事）。
///
/// 为什么是**抽象端口**而不是直接调后端：`ui` 层不认识 `shell::Backend`（依赖方向），
/// 而单测里也不该为了测一个标题栏去开真窗口。宿主实现它（`st::app::Application` 转发给
/// 后端），标题栏只认这个接口。
///
/// 契约：**不支持就返回 `false`，不静默无效**——"点了没反应"与"这个环境压根没窗口"
/// 是两件事，调用方（以及自动化验证）要靠返回值区分。另：`available()` 为假时
/// **像素仍然照画**（`cross_platform.md` §7：无头与窗口的窗框画面必须一致），
/// 只是交互如实拒绝。
class WindowControl {
 public:
  virtual ~WindowControl() = default;

  /// 当前环境是否具备窗口控制能力（无头后端为 `false`）。
  [[nodiscard]] virtual auto window_control_available() const -> bool = 0;
  [[nodiscard]] virtual auto window_minimize() -> bool = 0;
  /// 最大化/还原（切换）。
  [[nodiscard]] virtual auto window_toggle_maximize() -> bool = 0;
  [[nodiscard]] virtual auto window_request_close() -> bool = 0;
  /// 开始拖动窗口（标题栏按下时调用；等价于拖系统标题栏，吸附等手势随之生效）。
  [[nodiscard]] virtual auto window_begin_move() -> bool = 0;
  /// 开始缩放窗口（边缘按下时调用；X11/Wayland 用得上，Win32 由 `WM_NCHITTEST` 覆盖）。
  [[nodiscard]] virtual auto window_begin_resize(WindowEdge edge) -> bool = 0;
  /// 窗口当前是否最大化（标题栏据此切换"最大化/还原"按钮形态）。
  [[nodiscard]] virtual auto window_maximized() const -> bool = 0;

  /// 把窗口**恢复到前台并取得焦点**（从最小化/后台恢复）。
  ///
  /// 为何这是一等能力而不是应用自己调平台 API：
  /// 常驻类应用的典型交互就是"点托盘图标把我叫回来"，而那一步在各平台的
  /// 做法完全不同（Win32 需 `ShowWindow(SW_RESTORE)` + 前台抢焦点，
  /// 且系统有前台锁限制；X11 需 `_NET_ACTIVE_WINDOW`；Wayland 基本不允许）。
  /// 把它收敛到后端，应用只写一句 `window_restore()`。
  ///
  /// 默认实现返回 `false`（未实现的后端如实拒绝，不假装成功）。
  [[nodiscard]] virtual auto window_restore() -> bool { return false; }

  /// 把窗口**铺开到屏幕工作区的 92%**（与启动时的 `fill_work_area` 同一口径）。
  ///
  /// 为何需要从外部触发（而不是只在启动时做一次）：
  /// `tools/linux_window_semantics_check.py` 要从 **X 服务器侧**验证“铺开真生效”，
  /// 而那条路只在启动时序里跑一次——测试无法区分“碰巧初始尺寸就是它”与“铺开真改了尺寸”。
  /// 提供这个入口后，验证可以用“先改成另一个尺寸 → 再铺开 → 看是否回到 92%”这个闭环。
  [[nodiscard]] virtual auto window_fit_to_work_area() -> bool { return false; }

  /// 设为/取消“钉在最底层”。
  ///
  /// 同 `window_restore` 的姿态：不支持就返回 `false`，不静默无效。
  [[nodiscard]] virtual auto window_stay_at_bottom(bool /*enabled*/) -> bool { return false; }

  /// 铺满**它所在那块显示器**（含任务栏条带；桌面壳用）。
  ///
  /// 与 `window_fit_to_work_area` 的区别：那个是“工作区的 92%”（普通主窗口），
  /// 这个要整块屏（桌面壳/屏保/展示）。两件事在后端各有入口
  /// （`fill_monitor` / `fill_work_area_on_create`），这里只是把第二个也暴露给外部验证。
  [[nodiscard]] virtual auto window_fit_to_monitor() -> bool { return false; }

  /// 系统任务栏显/隐（仅 Windows 桌面壳有意义；其他平台如实 `false`）。
  [[nodiscard]] virtual auto window_set_system_taskbar_visible(bool /*show*/) -> bool {
    return false;
  }
};

}  // namespace st::ui
