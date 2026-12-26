// 平台边界：Wayland 窗口后端（`CONVENTIONS.md` §10 第 1 条：系统头/平台 API 只在此）。
//
// ## 与 X11 后端的结构对照（同一份 `shell::Backend` 契约，两套完全不同的窗口模型）
//
// | 能力 | X11（服务端绘制） | Wayland（客户端绘制） |
// |---|---|---|
// | 建窗 | `XCreateWindow` + `_MOTIF_WM_HINTS` | `wl_compositor` + `xdg_surface`/`xdg_toplevel` |
// | 帧缓冲 | `XImage`（`XPutImage` 推给服务端） | `wl_shm` 共享内存 + `wl_buffer`（合成器直接读） |
// | 尺寸 | `XGetWindowAttributes`（随时可问） | **只有 configure 事件给**（服务端说了算） |
// | 上屏 | 立即 `XPutImage` | `attach`+`commit`，等 `wl_buffer.release` 才可复用 |
// | 拖动/缩放 | `_NET_WM_MOVERESIZE` | `xdg_toplevel.move`/`resize`（同样交给合成器） |
// | 去装饰 | `_MOTIF_WM_HINTS` | `zxdg_toplevel_decoration_v1.set_mode(client_side)` |
//
// ## 为什么手写 ABI + `dlopen`（与 X11 同因）
//
// 本机（以及任何没装 `libwayland-dev` 的机器）**没有 `<wayland-client.h>`、
// 没有 `wayland-scanner`、没有协议 XML 目录**（实测三者皆无）。而框架硬约束是
// 「系统能力一律运行时 `dlopen` 可选加载」（§10 第 1 条）。因此：
//   - 协议接口表由 `tools/wayland_bindgen.py` 自研生成（`wayland_protocol.hpp`；
//     输入是 `third_party/wayland/*.xml` 官方副本，**已入库**）；
//   - 通过 `wl_proxy_marshal_array_flags` 这套**泛型调用**接口发请求：不依赖 scanner
//     生成的包装函数，也不链接 libwayland-client；
//   - 键盘映射走 `libxkbcommon`（同样 `dlopen`）——Wayland 的键盘是"服务端发 keymap、
//     客户端自己译键"，自己解析 xkb keymap 是重造一个大轮子。
//
// **ABI 依据**（逐条核对，不凭记忆）：事件回调的确切签名取官方 `connection.c` 的
// `convert_arguments_to_ffi`；`wl_message`/`wl_interface` 字段顺序取 `wayland-util.h`。
// 两份参考副本留档在 `third_party/wayland/refs/`（不参与构建，只为"这些假设可被复查"）。
//
// ## 本版如实的能力边界（**不假装成功**）
//
//   - 窗口图标：xdg-shell 没有 `set_icon`（需 `xdg-toplevel-icon-v3`）→ 未实现，
//     基类如实报 `Unsupported`（与 X11 侧同一姿态）；
//   - 跨进程剪贴板（`wl_data_device`：data_source/data_offer + MIME 协商）→ 未实现，
//     进程内闭环可用（与 headless 同口径）；跨进程实现见 `docs/BACKLOG.md`；
//   - 分数缩放（`wp_fractional_scale_v1`）→ 未实现，用 `wl_output.scale` 的整数倍。
//   三者都不影响"界面能起、能被控制通道驱动、能截图验证"这条主线。

#if !defined(_WIN32) && !defined(__wasi__)

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <poll.h>      // lint-allow: L14 平台单点封装（事件泵的非阻塞可读判断）
#include <span>
#include <string>
#include <string_view>
#include <fcntl.h>     // lint-allow: L14 平台单点封装（O_CLOEXEC：剪贴板管道）
#include <sys/mman.h>  // lint-allow: L14 平台单点封装（wl_shm 的共享内存）
#include <time.h>      // lint-allow: L14 平台单点封装（nanosleep）
#include <unistd.h>    // lint-allow: L14 平台单点封装（memfd/ftruncate/close/pipe2/read/write）
#include <vector>

#include <dlfcn.h>  // lint-allow: L14 平台单点封装

#include <filesystem>  // lint-allow: L14 平台单点封装（安装 .desktop 与 hicolor 图标）

#include "st/codec/png.hpp"

#include "st/core/error.hpp"
#include "st/core/log.hpp"
#include "st/math/geometry.hpp"
#include "st/raster/canvas.hpp"
#include "st/raster/simd.hpp"  // 像素重排下沉点（与 X11 后端共用同一语义）
#include "st/shell/shell.hpp"
#include "st/ui/core/window_control.hpp"
#include "backend_util.hpp"
#include "click_gesture.hpp"
#include "desktop_entry.hpp"
#include "wayland_protocol.hpp"

namespace st::shell {

/// 协议接口表（`wayland_protocol.hpp` 生成物）的简写：本文件里出现几十次，
/// 写全 `st::shell::proto::` 只会淹没代码本身。
namespace proto = wayland::proto;

namespace {

// ————————————————————————————————————————————————————————————————————————————
// libwayland-client 的最小 ABI（照 `wayland-client-core.h` / `wayland-util.h` 抄写）
// ————————————————————————————————————————————————————————————————————————————

using WlDisplay = void;
using WlProxy = void;

/// `wl_argument`：泛型调用的参数联合体（`wayland-util.h` 逐字段抄写）。
///
/// 为什么要它（而不是传可变参数）：`wl_proxy_marshal_array_flags` 收**数组**——
/// 参数显式摆好就不必依赖 C 的可变参数提升规则（整数提升、指针 vs 整数是这条路上
/// 最容易踩的坑）。
union WlArgument {
  std::int32_t i;
  std::uint32_t u;
  std::int32_t f;   ///< wl_fixed_t
  const char* s;
  WlProxy* o;       ///< object / new_id：代理对象指针
  std::uint32_t n;  ///< new_id 的**对象 id**（仅服务端侧用得着）
  void* a;          ///< wl_array*
  std::int32_t h;   ///< fd
};

struct WlArray {
  std::size_t size;
  std::size_t alloc;
  void* data;
};

/// `wl_shm` 的格式枚举。
constexpr std::uint32_t kWlShmFormatXrgb8888{1};
/// `wl_keyboard.keymap` 的 `format`。
constexpr std::uint32_t kWlKeyboardKeymapFormatXkbV1{1};
/// `wl_pointer.button` 的 Linux 按钮码（evdev）。
constexpr std::uint32_t kBtnLeft{0x110};
constexpr std::uint32_t kBtnRight{0x111};
constexpr std::uint32_t kBtnMiddle{0x112};
/// `wl_pointer.axis` 的方向与 `wl_pointer.axis_source`。
constexpr std::uint32_t kWlPointerAxisVertical{0};

/// 剪贴板单次读取的字节上限（与 X11 后端同一口径）。
///
/// 为何要上限：Wayland 的 `receive` 是**对端往我们的管道里写**——不守规矩的对端
/// 可以无限写，我们边读边存就是一次可被触发的内存膨胀。1 MiB 远超过任何真实
/// 复制粘贴的文本量，超限时得到的是截断的文本（而非卡死）。
constexpr std::size_t kClipboardMaxBytes{1024U * 1024U};

/// libwayland-client 函数表（一次性取全；缺任何一个即整体视为不可用——
/// 否则"库版本太旧少了某个函数"会变成运行到某条路径才崩，而不是启动时一句明确的话）。
struct WaylandApi {
  std::string library{};
  void* handle{nullptr};

  WlDisplay* (*display_connect)(const char*);
  void (*display_disconnect)(WlDisplay*);
  int (*display_get_fd)(WlDisplay*);
  int (*display_flush)(WlDisplay*);
  int (*display_dispatch_pending)(WlDisplay*);
  int (*display_prepare_read)(WlDisplay*);
  int (*display_read_events)(WlDisplay*);
  int (*display_cancel_read)(WlDisplay*);
  int (*display_roundtrip)(WlDisplay*);
  void (*proxy_destroy)(WlProxy*);
  int (*proxy_add_listener)(WlProxy*, void (**)(void), void*);
  std::uint32_t (*proxy_get_version)(const WlProxy*);
  WlProxy* (*proxy_marshal_array_flags)(WlProxy*, std::uint32_t, const proto::Interface*,
                                        std::uint32_t, std::uint32_t, WlArgument*);
};

/// libxkbcommon 函数表（Wayland 的键盘映射必需；缺失时键盘降级为"仅键码"）。
struct XkbApi {
  std::string library{};
  void* handle{nullptr};
  void* (*context_new)(int);
  void (*context_unref)(void*);
  void* (*keymap_new_from_string)(void*, const char*, int, int);
  void (*keymap_unref)(void*);
  void* (*state_new)(void*);
  void (*state_unref)(void*);
  // 官方签名（xkbcommon.h）：`(state, depressed_mods, latched_mods, locked_mods,
  // depressed_layout, latched_layout, locked_layout)`——共 7 个参数。
  // ⚠ 抄成 8 个（多一个掩码）会在编译期就报"实参太少"，而这里按官方逐项对齐。
  void (*state_update_mask)(void*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t, std::uint32_t);
  std::uint32_t (*state_key_get_one_sym)(void*, std::uint32_t);
  int (*state_key_get_utf8)(void*, std::uint32_t, char*, std::size_t);
};

/// xkb 常量（`xkbcommon.h`）。
constexpr int kXkbContextNoFlags{0};
constexpr int kXkbKeymapFormatTextV1{1};

// xkb 修饰键**位序**（`XKB_MOD_NAME_*` 的顺序，不是 X11 的 state 位）
constexpr std::uint32_t kXkbModShift{1U << 0};
constexpr std::uint32_t kXkbModControl{1U << 2};
constexpr std::uint32_t kXkbModAlt{1U << 3};  ///< Mod1
constexpr std::uint32_t kXkbModMeta{1U << 6}; ///< Mod4（Super）

template <typename Fn>
[[nodiscard]] auto load_symbol(void* handle, const char* name, Fn& out) -> bool {
  out = reinterpret_cast<Fn>(::dlsym(handle, name));  // lint-allow: L6 dlopen 符号
  return out != nullptr;
}

[[nodiscard]] auto wayland_library() -> const WaylandApi& {
  static const WaylandApi instance = [] {
    WaylandApi api;
    const std::string name = detail::library_available("libwayland-client.so.0");
    if (name.empty()) return api;
    void* handle = ::dlopen(name.c_str(), RTLD_LAZY | RTLD_LOCAL);
    if (handle == nullptr) return api;
    const bool ok =
        load_symbol(handle, "wl_display_connect", api.display_connect) &&
        load_symbol(handle, "wl_display_disconnect", api.display_disconnect) &&
        load_symbol(handle, "wl_display_get_fd", api.display_get_fd) &&
        load_symbol(handle, "wl_display_flush", api.display_flush) &&
        load_symbol(handle, "wl_display_dispatch_pending", api.display_dispatch_pending) &&
        load_symbol(handle, "wl_display_prepare_read", api.display_prepare_read) &&
        load_symbol(handle, "wl_display_read_events", api.display_read_events) &&
        load_symbol(handle, "wl_display_cancel_read", api.display_cancel_read) &&
        load_symbol(handle, "wl_display_roundtrip", api.display_roundtrip) &&
        load_symbol(handle, "wl_proxy_destroy", api.proxy_destroy) &&
        load_symbol(handle, "wl_proxy_add_listener", api.proxy_add_listener) &&
        load_symbol(handle, "wl_proxy_get_version", api.proxy_get_version) &&
        load_symbol(handle, "wl_proxy_marshal_array_flags", api.proxy_marshal_array_flags);
    if (!ok) {
      ::dlclose(handle);
      return api;
    }
    api.library = name;
    api.handle = handle;
    return api;
  }();
  return instance;
}

[[nodiscard]] auto xkb_library() -> const XkbApi& {
  static const XkbApi instance = [] {
    XkbApi api;
    const std::string name = detail::library_available("libxkbcommon.so.0:libxkbcommon.so");
    if (name.empty()) return api;
    void* handle = ::dlopen(name.c_str(), RTLD_LAZY | RTLD_LOCAL);
    if (handle == nullptr) return api;
    const bool ok = load_symbol(handle, "xkb_context_new", api.context_new) &&
                    load_symbol(handle, "xkb_context_unref", api.context_unref) &&
                    load_symbol(handle, "xkb_keymap_new_from_string", api.keymap_new_from_string) &&
                    load_symbol(handle, "xkb_keymap_unref", api.keymap_unref) &&
                    load_symbol(handle, "xkb_state_new", api.state_new) &&
                    load_symbol(handle, "xkb_state_unref", api.state_unref) &&
                    load_symbol(handle, "xkb_state_update_mask", api.state_update_mask) &&
                    load_symbol(handle, "xkb_state_key_get_one_sym", api.state_key_get_one_sym) &&
                    load_symbol(handle, "xkb_state_key_get_utf8", api.state_key_get_utf8);
    if (!ok) {
      ::dlclose(handle);
      return api;
    }
    api.library = name;
    api.handle = handle;
    return api;
  }();
  return instance;
}

[[nodiscard]] auto wayland_available() -> bool { return wayland_library().handle != nullptr; }

// ————————————————————————————————————————————————————————————————————————————
// 键盘：keysym → 框架键名
//
// 与 X11 后端**必须逐项一致**：组件层拿 `event.key` 与字符串字面量比较。
// 两平台给不同名字就会出现"同一个界面在 Linux 上按键没反应"，而只造 `ui::Event`
// 的单元测试看不出来（它不经过键名生成）。
// ————————————————————————————————————————————————————————————————————————————

constexpr std::uint32_t kXkBackSpace{0xFF08};
constexpr std::uint32_t kXkTab{0xFF09};
constexpr std::uint32_t kXkReturn{0xFF0D};
constexpr std::uint32_t kXkEscape{0xFF1B};
constexpr std::uint32_t kXkHome{0xFF50};
constexpr std::uint32_t kXkLeft{0xFF51};
constexpr std::uint32_t kXkUp{0xFF52};
constexpr std::uint32_t kXkRight{0xFF53};
constexpr std::uint32_t kXkDown{0xFF54};
constexpr std::uint32_t kXkPrior{0xFF55};
constexpr std::uint32_t kXkNext{0xFF56};
constexpr std::uint32_t kXkEnd{0xFF57};
constexpr std::uint32_t kXkInsert{0xFF63};
constexpr std::uint32_t kXkKPEnter{0xFF8D};
constexpr std::uint32_t kXkDelete{0xFFFF};
constexpr std::uint32_t kXkFunction{0xFFBE};

[[nodiscard]] auto key_name_from_keysym(std::uint32_t keysym) -> std::string {
  if (keysym >= 0x21 && keysym <= 0x7E) {
    const auto ch = static_cast<char>(keysym);
    if (ch >= 'A' && ch <= 'Z') return std::string(1, static_cast<char>('a' + (ch - 'A')));
    return std::string(1, ch);
  }
  switch (keysym) {
    case 0x0020: return "Space";
    case kXkBackSpace: return "Backspace";
    case kXkTab: return "Tab";
    case kXkReturn: return "Enter";
    case kXkKPEnter: return "NumpadEnter";
    case kXkEscape: return "Escape";
    case kXkDelete: return "Delete";
    case kXkInsert: return "Insert";
    case kXkHome: return "Home";
    case kXkEnd: return "End";
    case kXkLeft: return "ArrowLeft";
    case kXkRight: return "ArrowRight";
    case kXkUp: return "ArrowUp";
    case kXkDown: return "ArrowDown";
    case kXkPrior: return "PageUp";
    case kXkNext: return "PageDown";
    case 0xFFE1:
    case 0xFFE2: return "Shift";
    case 0xFFE3:
    case 0xFFE4: return "Control";
    case 0xFFE9:
    case 0xFFEA: return "Alt";
    case 0xFFEB:
    case 0xFFEC:
    case 0xFFE7:
    case 0xFFE8: return "Meta";
    default: break;
  }
  if (keysym >= kXkFunction && keysym < kXkFunction + 35) {
    return std::format("F{}", keysym - kXkFunction + 1);
  }
  return {};
}

// ————————————————————————————————————————————————————————————————————————————
// 参数准备
//
// `wl_proxy_marshal_array_flags` 要 `wl_argument` 数组，且**顺序必须与消息签名逐一对齐**
// （与 scanner 生成的代码同一约束）。链式小工厂把类型写清楚，避免调用点直接摆弄联合体——
// 类型写错在 libwayland 里是**静默错读**（它按签名取字段），不是编译错误。
// ————————————————————————————————————————————————————————————————————————————

class Args {
 public:
  auto i(std::int32_t value) -> Args& {
    values_.push_back(WlArgument{.i = value});
    return *this;
  }
  auto u(std::uint32_t value) -> Args& {
    values_.push_back(WlArgument{.u = value});
    return *this;
  }
  auto str(const char* value) -> Args& {
    values_.push_back(WlArgument{.s = value});
    return *this;
  }
  auto obj(WlProxy* value) -> Args& {
    values_.push_back(WlArgument{.o = value});
    return *this;
  }
  /// `new_id`：槽位填 **nullptr**，真正的对象由 `wl_proxy_marshal_array_flags` 的
  /// `interface`/`version` 形参触发创建（它把新对象指针填回该槽并返回给我们）；
  /// 对"接口由运行时决定"的 `new_id`（如 `wl_registry.bind`）还要额外给
  /// `interface_name`(string) 与 `version`(uint) 两个**隐式参数**。
  auto new_id() -> Args& {
    values_.push_back(WlArgument{.o = nullptr});
    return *this;
  }
  auto array(WlArray* value) -> Args& {
    values_.push_back(WlArgument{.a = value});
    return *this;
  }
  auto fd(std::int32_t value) -> Args& {
    values_.push_back(WlArgument{.h = value});
    return *this;
  }
  [[nodiscard]] auto data() const -> WlArgument* {
    return const_cast<WlArgument*>(values_.data());  // lint-allow: L6 libwayland 只读该数组
  }
  [[nodiscard]] auto values() const -> const std::vector<WlArgument>& { return values_; }
  [[nodiscard]] auto values() -> std::vector<WlArgument>& { return values_; }

 private:
  std::vector<WlArgument> values_{};
};

/// 消息在接口请求表里的下标即 opcode（协议按声明顺序编号）。
[[nodiscard]] auto opcode_of(const proto::Interface& owner, const proto::Message* message)
    -> std::uint32_t {
  for (int index = 0; index < owner.request_count; ++index) {
    if (&owner.requests[index] == message) return static_cast<std::uint32_t>(index);
  }
  return 0;
}

[[nodiscard]] auto find_request(const proto::Interface& owner, std::string_view name)
    -> const proto::Message* {
  for (int index = 0; index < owner.request_count; ++index) {
    const proto::Message& message = owner.requests[index];
    if (message.name != nullptr && name == message.name) return &message;
  }
  return nullptr;
}

/// 一行像素的字节数：XRGB8888 是 4 字节/像素，天然 4 字节对齐（`wl_shm` 也要求 ≥4）。
[[nodiscard]] auto row_stride(int width) -> int { return width * 4; }

// ————————————————————————————————————————————————————————————————————————————
// 后端（连同监听器表与监听器实现，一起收在匿名命名空间里）
// ————————————————————————————————————————————————————————————————————————————

namespace {

/// Wayland 窗口后端（与 `X11Backend` 同一契约、两种系统原语；见文件头对照表）。
class WaylandBackend final : public Backend {
 public:
  WaylandBackend() = default;
  ~WaylandBackend() override { teardown(); }

  [[nodiscard]] auto name() const noexcept -> std::string_view override { return "wayland"; }
  [[nodiscard]] auto headless() const noexcept -> bool override { return false; }
  [[nodiscard]] auto close_requested() const noexcept -> bool override { return close_requested_; }

  auto create_window(const WindowOptions& options) -> Status override;
  void show_when_ready() override;
  void present() override;
  [[nodiscard]] auto poll_event() -> std::optional<ui::Event> override;
  void set_title(std::string_view title) override;
  [[nodiscard]] auto supports_window_control() const noexcept -> bool override {
    return xdg_toplevel_ != nullptr;
  }
  [[nodiscard]] auto minimize() -> Status override;
  [[nodiscard]] auto toggle_maximize() -> Status override;
  [[nodiscard]] auto request_close() -> Status override;
  [[nodiscard]] auto begin_move() -> Status override;
  [[nodiscard]] auto begin_resize(WindowEdge edge) -> Status override;
  /// 从最小化/后台恢复到前台。
  ///
  /// ## Wayland 做不到“把自己提到前台”（如实上报，不假装成功）
  ///
  /// `xdg_toplevel` 只有 `set_minimized`，**没有**“去最小化”与“聚焦”请求。
  /// 这是协议的**有意设计**：防止后台应用抢用户注意力（focus stealing）。
  /// 能做的只有 `set_minimized(0)`（对已被最小化的窗口，部分合成器接受）。
  ///
  /// 为何不“假装做了”：那样调用方（相期的弹卡）会以为卡片已经弹到人眼前
  /// 而实际没有——“要紧的事弹到人眼前”是那个应用的**全部价值**，
  /// 静默失败比报错严重得多。Win32 靠三层抢前台，X11 靠 `_NET_ACTIVE_WINDOW`，
  /// 到 Wayland 这条路**不存在**。
  [[nodiscard]] auto restore() -> Status override;
  /// 把窗口铺满**它所在那块显示器**（含面板/任务栏条带；桌面壳用）。
  ///
  /// xdg-shell 没有“铺满某块显示器”的请求，也不能指定位置。但有一组等价手段：
  /// `set_fullscreen`（合成器自己选“窗口当前所在输出”并铺满它）——那正是
  /// 桌面壳想要的语义。所以这条路**能做**，且多屏时比 X11 拿根窗口尺寸更准。
  [[nodiscard]] auto fit_window_to_monitor() -> Status override;
  /// 置底：**xdg-shell 没有这个概念**，如实 `Unsupported`。
  ///
  /// X11 有 `_NET_WM_STATE_BELOW`（一个持续的 WM 状态）——桌面壳靠它钉在最底层。
  /// Wayland 的 `xdg_toplevel` 状态表只有 maximized/fullscreen/minimized/
  /// activated，**没有 below/above**：层序完全由合成器决定，客户端无权干涉
  /// （与“不能指定位置”同一类设计）。所以此能力在 Wayland 上**不存在**。
  [[nodiscard]] auto set_stay_at_bottom(bool enabled) -> Status override;
  /// 系统任务栏：Wayland 没有“系统任务栏”这个概念（任务栏是桌面壳自己的事）。
  /// 与 X11 侧同一口径地如实拒绝。
  [[nodiscard]] auto set_system_taskbar_visible(bool show) -> Status override;
  [[nodiscard]] auto maximized() const noexcept -> bool override { return maximized_; }
  [[nodiscard]] auto clipboard_text() -> Result<std::string> override;
  [[nodiscard]] auto set_clipboard_text(std::string_view text) -> Status override;
  void set_resize_repaint(std::function<void()> repaint) override {
    repaint_ = std::move(repaint);
  }
  [[nodiscard]] auto framebuffer() -> raster::Surface& override;
  [[nodiscard]] auto renderer_name() const noexcept -> std::string_view override {
    return renderer_name_;
  }
  [[nodiscard]] auto renderer_note() const -> std::string override { return renderer_note_; }
  /// 上屏路径 + **本帧实际重排的像素面积**。
  ///
  /// 面积是量出来的事实：“局部上屏到底生效了没有”只能靠它回答
  /// （生效时远小于缓冲尺寸；等于缓冲尺寸就是走了整屏）。
  [[nodiscard]] auto present_note() const -> std::string override {
    return std::format("wl_shm 共享缓冲（{} 块双缓冲；上帧重排 {}x{}）", buffers_.size(),
                       last_present_width_, last_present_height_);
  }
  void set_present_region(math::IntRect region) override { present_region_ = region; }
  [[nodiscard]] auto frame_count() const noexcept -> std::uint64_t override { return frames_; }
  [[nodiscard]] auto device_scale() const noexcept -> float override { return scale_; }
  /// 系统基准缩放：`server_scale_`（桌面环境给的值，不受应用内切档影响）。
  /// 详见基类 `base_scale()` 的说明——应用内循环切档拿它当**下限**。
  [[nodiscard]] auto base_scale() const noexcept -> float override {
    return server_scale_ > 0.0f ? server_scale_ : scale_;
  }
  /// 缓冲倍率：实际发给 `set_buffer_scale` 的那个整数（= ceil(scale_)）。
  ///
  /// 与 `device_scale()` **不是一回事**：后者是系统缩放（1.25），这里是协议整数（2）。
  /// 控制通道/验证工具必须拿到**真实**倍率，否则上报的 `physical_width` 与
  /// 实际缓冲对不上，据此推的期望值全错（实测：工具报红而应用其实是对的）。
  [[nodiscard]] auto buffer_scale() const noexcept -> float override {
    return static_cast<float>(buffer_scale_);
  }
  [[nodiscard]] auto logical_size() const noexcept -> math::Size override {
    return math::Size{logical_width_exact_, logical_height_exact_};
  }
  auto set_device_scale(float scale) -> Status override;
  /// 系统缩放跟随（合成器发来的 `wl_output.scale` / `preferred_scale`）。
  /// 语义与 `set_device_scale`（页内缩放）区分，见 `shell.hpp` 里那张表。
  auto apply_system_scale(float scale) -> Status override;
  /// 运行时改变窗口逻辑尺寸。
  ///
  /// xdg-shell 没有“把窗口改成 N×M”的直接请求，只能通过**尺寸约束**表达：
  /// `set_min_size` + `set_max_size` 同时设成 N×M，合成器就会回一个 N×M 的 configure
  ///（这是官方推荐的“客户端行尺寸”手法，tiling 合成器也认）。之后必须再提交一帧，
  /// 新的约束才会被合成器采纳并发回 configure。
  [[nodiscard]] auto set_size(int width_logical, int height_logical) -> Status override;
  /// 工作区逻辑尺寸。
  ///
  /// `xdg-toplevel.configure_bounds`（v4+）正是合成器告诉客户端“建议的窗口尺寸上限”——
  /// 它就是 Wayland 世界的“工作区”：多屏、缩放、Dock 全部已由合成器算完。
  /// 拿不到（老合成器）时退到“当前窗口尺寸”（= 不改既有行为）。
  [[nodiscard]] auto work_area_logical() const noexcept -> math::Size override;
  [[nodiscard]] auto min_logical_size() const noexcept -> math::Size override;
  /// 把窗口铺开到工作区的 92%（与 Win32/X11 同一口径）。
  auto fit_window_to_work_area() -> Status override;
  /// Wayland 的**位置由合成器决定**（`xdg-shell` 没有“客户端指定全局坐标”的请求）：
  /// 客户端只能说“我把窗口画多大”，不能说“放哪里”——这是协议设计而非缺失。
  /// 所以如实报 `Unsupported`，让上层把它当成“此平台没有居中这个话题”，
  /// 而不是偷偷装成做了（那样“为什么这个平台没居中”就变成谜）。
  /// 光标形状：把框架的 `MouseCursor` 映射到 `cursor-shape-v1` 的命名形状。
  ///
  /// ## 为何 Wayland 必须走协议（2026-11-29 用户：“指针没有跟随组件变化”）
  ///
  /// 框架层早就通知了光标变化（`Element::set_cursor` → `UiRoot` → `Backend::set_cursor`），
  /// X11 后端也实现了（`XDefineCursor`），但 Wayland 后端**从未实现**，
  /// 于是继承基类的空实现——指针永远是箭头。
  ///
  /// Wayland 没有“设一张光标图”的请求（安全模型：不让客户端定义光标外观），
  /// 标准做法是 `wp_cursor_shape_manager_v1.set_shape(serial, shape)`
  /// ——告诉合成器“我这里是手型/文本/缩放”，由**合成器按自己的主题渲染**。
  /// 好处是缩放、高分屏、主题一致性全都自动对。
  void set_cursor(ui::MouseCursor cursor) override {
    if (cursor == cursor_kind_ && cursor_shape_device_ != nullptr) return;
    cursor_kind_ = cursor;
    // 没有管理器（老合成器）→ 静默保持系统默认箭头：光标形状是外观而非功能。
    if (cursor_shape_manager_ == nullptr || pointer_ == nullptr) return;
    ensure_cursor_shape_device();
    if (cursor_shape_device_ == nullptr) return;
    const proto::Message* set_shape =
        find_request(proto::kwp_cursor_shape_device_v1, "set_shape");
    if (set_shape == nullptr) return;
    Args args;
    args.u(last_input_serial_).u(cursor_shape_value(cursor));
    (void)marshal(cursor_shape_device_, proto::kwp_cursor_shape_device_v1, set_shape, nullptr, 0,
                  args);
    (void)flush();
  }

  auto center_window() -> Status override {
    return unexpected(ErrorCode::Unsupported, "Wayland 下窗口位置由合成器决定");
  }
  /// 自检：把合成器给的 surface-local 坐标换算成逻辑坐标。
  /// **直接调 `to_logical`**（不另写公式：那样验证的就是副本而不是真路径）。
  [[nodiscard]] auto pointer_to_logical(math::Point surface) const noexcept
      -> math::Point override {
    return to_logical(static_cast<std::int32_t>(surface.x),
                      static_cast<std::int32_t>(surface.y));
  }
  /// 窗口图标：**Wayland 协议层做不到**，但 Linux 桌面有一条标准替代路径。
  ///
  /// ## 为何不能像 X11/Win32 那样直接设
  ///
  /// X11 有 `_NET_WM_ICON`、Win32 有 `WM_SETICON`——都是“把像素交给窗口管理器”。
  /// Wayland **至今没有等价协议**：`xdg-toplevel-icon-v1` 仍是提案，未进
  /// wayland-protocols，GNOME 50 / KDE 均未支持。这是**平台设计差异**（合成器
  /// 不信任客户端提供的像素，按 app_id 从已安装的应用里取图标）。
  ///
  /// ## Linux 的标准做法：`.desktop` + hicolor 图标主题
  ///
  /// ```
  /// 1. 写 ~/.local/share/icons/hicolor/<尺寸>/apps/<app_id>.png
  /// 2. 写 ~/.local/share/applications/<app_id>.desktop（Icon=<app_id>）
  /// 3. 窗口声明 app_id，合成器据此反查 -> dock/任务栏/概览都出图标
  /// ```
  /// 这条路径另外还带来用户真正想要的“**文件管理器图标**”（见 `install_desktop_entry`）。
  ///
  /// 所以这里**不报 Unsupported**，而是把 PNG 交给同一套安装逻辑（见下）。
  [[nodiscard]] auto set_window_icon(std::span<const std::uint8_t> png) -> Status override;
  [[nodiscard]] auto supports_window_icon() const noexcept -> bool override { return true; }
  /// 安装（或刷新）`.desktop` 与 hicolor 图标，返回给用户看的说明。
  ///
  /// 为何做成公开能力：这是 Linux 上**唯一**能同时解决“运行时窗口图标”与
  /// “文件管理器/应用列表图标”的手段，应用层应当能主动调（而不是偷偷在
  /// `set_window_icon` 里做副作用）。
  [[nodiscard]] auto install_desktop_entry(std::span<const std::uint8_t> png,
                                           std::string_view executable) -> Status override;

  // —— 协议调用与内部流程（实现见文件末；对外不可见）——

  /// 发一条请求。
  ///
  /// `new_interface`/`version` 只在请求含"**接口由客户端指定**的 `new_id`"时给
  /// （如 `wl_compositor.create_surface`、`xdg_wm_base.get_xdg_surface`）；
  /// **其余情况必须传 `nullptr`/0**，否则 libwayland 会按"要创建新对象"处理，
  /// 在错误的位置建对象（表现为句柄错乱，而不是报错）。
  [[nodiscard]] auto marshal(WlProxy* proxy, const proto::Interface& owner,
                             const proto::Message* message, const proto::Interface* new_interface,
                             std::uint32_t version, const Args& args) -> WlProxy* {
    const WaylandApi& api = wayland_library();
    if (proxy == nullptr || message == nullptr) return nullptr;
    return api.proxy_marshal_array_flags(proxy, opcode_of(owner, message), new_interface, version,
                                         0, args.data());
  }

  // 事件处理需被文件内的静态监听器调用 → 公开；其余实现细节保持私有。
  void on_registry_global(std::uint32_t name, const char* interface, std::uint32_t version);
  void on_shm_format(std::uint32_t format);
  void on_wm_base_ping(std::uint32_t serial);
  void on_xdg_surface_configure(std::uint32_t serial);
  void on_toplevel_configure(std::int32_t width, std::int32_t height, WlArray* states);
  void on_toplevel_configure_bounds(std::int32_t width, std::int32_t height);
  /// 发 `set_min_size` + `set_max_size`（两个都传同一个值 = 锁死尺寸）。
  /// 传 0,0 = 解除约束（回到“可自由缩放”）。
  void apply_size_constraints(int width, int height);
  void on_toplevel_close();
  void on_buffer_release(WlProxy* buffer);
  void on_decoration_configure(std::uint32_t mode);
  /// `wp_fractional_scale_v1.preferred_scale`：参数是 **120 分之一单位**
  /// （150 = 1.25 倍，240 = 2 倍——与 `wl_output.scale` 的整数倍不同）。
  void on_fractional_preferred_scale(std::uint32_t scale_120);
  void on_seat_capabilities(std::uint32_t capabilities);
  void on_keyboard_keymap(std::uint32_t format, std::int32_t fd, std::uint32_t size);
  void on_keyboard_key(std::uint32_t serial, std::uint32_t key, std::uint32_t state);
  void on_keyboard_modifiers(std::uint32_t depressed, std::uint32_t latched,
                             std::uint32_t locked, std::uint32_t group);
  void on_pointer_enter(std::uint32_t serial, std::int32_t sx, std::int32_t sy);
  void on_pointer_leave();
  void on_pointer_motion(std::int32_t sx, std::int32_t sy);
  void on_pointer_button(std::uint32_t serial, std::uint32_t button, std::uint32_t state);
  void on_pointer_axis(std::uint32_t axis, std::int32_t value);
  void on_output_scale(std::int32_t factor);
  void on_frame_callback_done(WlProxy* proxy);
  void on_preferred_buffer_scale(std::int32_t factor);
  // —— 剪贴板（wl_data_device / wl_data_source）——
  void on_data_device_offer(void* offer);
  void on_data_device_selection(void* offer);
  void on_data_source_target(const char* mime_type);
  void on_data_source_send(const char* mime_type, std::int32_t fd);
  void on_data_source_cancelled();
  void on_data_offer_mime(const char* mime_type);
  /// 建 `wl_data_device`（剪贴板通道）；幂等，等 data_device_manager 与 seat 都就绪。
  void ensure_data_device();

 private:
  [[nodiscard]] auto bind_globals() -> bool;
  /// 懒建 `wp_cursor_shape_device_v1`（`set_cursor` 首次调用时）。
  auto ensure_cursor_shape_device() -> void;
  /// 框架光标枚举 → `cursor-shape-v1` 命名形状值。
  [[nodiscard]] static auto cursor_shape_value(ui::MouseCursor cursor) -> std::uint32_t;
  [[nodiscard]] auto create_xdg_window(const WindowOptions& options) -> Status;
  [[nodiscard]] auto ensure_buffers() -> Status;
  void release_buffers();
  [[nodiscard]] auto sync_buffers_to_client() -> Status;
  [[nodiscard]] auto commit_frame() -> Status;
  /// 只 `wl_surface.commit`、**不 attach 缓冲**（提交尺寸约束/geometry/scale 用）。
  [[nodiscard]] auto commit_surface_only() -> Status;
  /// 建窗时应用是否要求“铺开工作区”（`fill_work_area_on_create`）。
  /// 建窗那一刻 bounds 还没到，铺不开；bounds 到达后靠它补一次。
  bool fill_work_area_requested_{false};
  /// 铺开是否已完成（防止 bounds 多次到达时反复改尺寸）。
  bool work_area_fitted_{false};
  /// bounds 已到但**还没到能锁尺寸的时机**（需等首个 configure 之后）。
  bool pending_work_area_fit_{false};
  /// 应用标识（同 `WindowOptions::app_id`，空则用默认值）。
  /// 图标安装时用作 hicolor 文件名与 `.desktop` 文件名——**三处必须一致**。
  std::string app_id_{};
  /// `set_window_icon` 收到的 PNG（留给 `install_desktop_entry` 用）。
  std::vector<std::uint8_t> window_icon_png_{};
  void pump_events();
  [[nodiscard]] auto flush() -> bool;

  void apply_modifiers(ui::Event& event) const;
  [[nodiscard]] auto to_logical(std::int32_t sx, std::int32_t sy) const -> math::Point;
  /// 连击阈值。Wayland 同样没有系统级双击时间可问，用桌面通行值（与 X11 一致）。
  [[nodiscard]] static auto click_config() -> detail::ClickConfig { return detail::ClickConfig{}; }
  void teardown();

  // —— 数据 ——
  WlDisplay* display_{nullptr};
  WlProxy* registry_{nullptr};
  WlProxy* compositor_{nullptr};
  WlProxy* shm_{nullptr};
  WlProxy* xdg_wm_base_{nullptr};
  WlProxy* decoration_manager_{nullptr};  WlProxy* seat_{nullptr};
  WlProxy* keyboard_{nullptr};
  WlProxy* pointer_{nullptr};
  WlProxy* output_{nullptr};
  WlProxy* surface_{nullptr};
  WlProxy* xdg_surface_{nullptr};
  WlProxy* xdg_toplevel_{nullptr};
  WlProxy* decoration_{nullptr};
  /// 分数缩放管理器（`wp_fractional_scale_manager_v1`，staging）。
  ///
  /// ## 为何必须有它（2026-11-29 实测）
  /// 合成器在 GNOME 下给的是**分数缩放**（1.25 / 1.5 / 1.75）：
  /// `wl_output.scale` 只能表达**整数倍**，于是它只报 1（或 2 的倍数），
  /// 用户把缩放从 1.25 改到 1.5 时**什么事件都不会发**——本后端此前完全拿不到通知，
  /// 界面就停在旧倍率（字变糊、命中区错位、重启才恢复）。
  ///
  /// 实测证据：`WAYLAND_DEBUG=1` 里能看到合成器提供了
  /// `wp_fractional_scale_manager_v1` 全局，而本进程从未 `bind` 它；
  /// 改缩放后 `wl_output.scale` 与 `preferred_buffer_scale` 都无事件。
  WlProxy* fractional_scale_manager_{nullptr};
  /// 光标形状管理器（`wp_cursor_shape_manager_v1`，staging）。
  ///
  /// Wayland **没有**“把一张图设为光标”的协议（那是 X11 的 `XDefineCursor` 思路）。
  /// 标准做法是向合成器**要一个命名形状**，由它按自己的主题/缩放渲染。
  /// 拿不到（老合成器）时退化为“不设光标”，保持系统默认箭头。
  WlProxy* cursor_shape_manager_{nullptr};
  /// 每个 seat 一个 `wp_cursor_shape_device_v1`（懒建，`set_cursor` 时才要）。
  WlProxy* cursor_shape_device_{nullptr};
  /// 当前生效的形状（避免每次移动都发一条请求）。
  ui::MouseCursor cursor_kind_{ui::MouseCursor::Arrow};
  /// **基准物理尺寸**（首次拿到 configure 时记录，之后不随 DPI 变）。
  ///
  /// “页面缩放”的锚点：切 DPI 时用 `逻辑 = 基准物理 / 新 scale` 重算视口，
  /// 保证窗口在屏幕上的物理占用不变、元素随倍率变大变小。
  /// 若改用“当前逻辑 × buffer_scale”当输入，会自我循环、算回原值（实测踩过）。
  /// 页面缩放倍率：`系统缩放 / 应用缩放`。1.0 = 不缩放；<1 = 放大页面（视野变小）。
  /// 由 `set_device_scale` / `apply_system_scale` 维护，`sync_buffers_to_client`
  /// 据此判断是否采用算好的逻辑尺寸。
  float zoom_{1.0f};
  /// **页内缩放因子**（`device_scale / 系统缩放`）——只是**参考值**，不参与渲染。
  ///
  /// 为何不拿它去抵消系统缩放（2026-11-29 用户口径“不要和系统DPI叠加”）：
  /// 应用内那个按钮写的是**绝对倍率**（“2x”就是 2x），不该随系统缩放漂移。
  /// 真正起作用的判据是 `app_scale_override_`：只要应用调过 `set_device_scale`，
  /// 之后的系统缩放变化就只记录（与 Win32 的 `explicit_scale` 同一条规则）。
  float page_factor_{1.0f};
  /// 应用是否已显式选过档位（= 它接管了绘制倍率，系统缩放不再叠加）。
  bool app_scale_override_{false};
  /// 每个 surface 一个分数缩放对象；`preferred_scale` 回调给出 120 分之一单位的值。
  WlProxy* fractional_scale_{nullptr};
  WlProxy* frame_callback_{nullptr};
  WlProxy* shm_pool_{nullptr};

  // —— 剪贴板（wl_data_device 链路）——
  WlProxy* data_device_manager_{nullptr};
  WlProxy* data_device_{nullptr};
  /// 写入方向：本进程持有的 **data_source**（`set_clipboard_text` 时新建）。
  WlProxy* data_source_{nullptr};
  /// 读取方向：合成器发来的 **data_offer**（选区变化时给，下一次再用时替换）。
  WlProxy* data_offer_{nullptr};
  /// data_offer 声明的 MIME 类型（`offer` 事件逐条追加）。
  std::vector<std::string> offer_mime_types_{};
  /// 进程内缓存（与 X11/headless 同口径：“读回自己刚写的”与“无合成器时的降级”）。
  std::string clipboard_cache_{};
  /// 是否已经拿到 data_device（= 能接剪贴板）。
  bool clipboard_ready_{false};

  /// 一块共享内存缓冲（池里切出来的一格）。
  struct ShmBuffer {
    WlProxy* buffer{nullptr};
    std::uint32_t* pixels{nullptr};
    bool busy{false};
  };
  std::vector<ShmBuffer> buffers_{};
  void* mapped_{nullptr};
  std::size_t mapped_bytes_{0};
  int shm_fd_{-1};
  std::uint32_t shm_format_{kWlShmFormatXrgb8888};
  int buffer_width_{0};
  int buffer_height_{0};
  int configure_width_{0};
  int configure_height_{0};
  /// 合成器给的 `configure_bounds`（逻辑尺寸；0 = 未收到/老合成器）。
  /// 它是 Wayland 世界的“工作区”——多屏/缩放/Dock 已由合成器算完。
  int configure_bounds_width_{0};
  int configure_bounds_height_{0};

  void* xkb_context_{nullptr};
  void* xkb_keymap_{nullptr};
  void* xkb_state_{nullptr};
  std::uint32_t depressed_{0};
  std::uint32_t latched_{0};
  std::uint32_t locked_{0};
  std::uint32_t group_{0};

  std::unique_ptr<raster::Surface> canvas_{};
  std::deque<ui::Event> events_{};
  std::function<void()> repaint_{};

  std::string title_{};
  std::string renderer_{"auto"};
  std::string renderer_name_{"software"};
  std::string renderer_note_{};

  bool decorations_{false};
  /// 是否要窗口外阴影（wayland 由合成器绘制；这里只如实接住开关）。
  bool window_shadow_{true};
  bool window_resizable_{true};
  bool shown_{false};
  bool close_requested_{false};
  bool maximized_{false};
  bool size_dirty_{false};
  /// 本帧被改动的区域（逻辑像素；空 = 整帧）——由 `set_present_region` 写入。
  math::IntRect present_region_{};
  /// 上一帧重排上屏的区域尺寸（诊断用；`present_note` 报它）。
  int last_present_width_{0};
  int last_present_height_{0};
  bool resizing_{false};
  bool explicit_scale_{false};
  bool xdg_configured_{false};
  /// 是否已用 min==max 锁住尺寸（建窗时为“不让合成器自己铺满”而锁）。
  /// `set_size` 后会解锁（用户/应用显式要换尺寸 = 应当能换）。
  bool size_locked_{false};

  int logical_width_{1280};
  int logical_height_{720};
  /// **surface-local 尺寸**（合成器说了算，不含页内缩放）。
  ///
  /// 为何要单独存：`logical_width_` 是 **UI 逻辑视口**（= surface × zoom_），
  /// 而 `set_window_geometry` 与 `to_logical` 的折算比都必须用 **surface-local**。
  /// 旧实现只有一个 `logical_width_` 兼两职，于是页内缩放一开，几何声明就跟着偏。
  int surface_width_{0};
  int surface_height_{0};
  /// 发给 `set_buffer_scale` 的**整数**倍率（= ceil(scale_)）。
  /// 分数缩放时它与 `scale_` 不同：前者是协议要求的整数，后者是真实倍率。
  int buffer_scale_{1};
  /// 是否已经收到过分数缩放值（`preferred_scale`）。
  /// 一旦为真，`wl_output.scale` 就**不再**用来定值：那个只是整数上限，
  /// 而分数值才是真值（详见 `on_output_scale` / `on_fractional_preferred_scale`）。
  bool fractional_seen_{false};
  float fractional_scale_value_{0.0f};
  float logical_width_exact_{1280.0f};
  float logical_height_exact_{720.0f};
  float scale_{1.0f};
  float server_scale_{1.0f};
  std::uint64_t frames_{0};
  std::uint32_t last_input_serial_{0};
  /// 左键连击账（与 Win32/X11 共用 `detail::ClickStreak`）。
  detail::ClickStreak left_clicks_{};
  std::int32_t last_pointer_x_{0};
  std::int32_t last_pointer_y_{0};
  bool pointer_inside_{false};
};

// ————————————————————————————————————————————————————————————————————————————
// 监听器表
//
// 形态是 `void (**)(void)`：libwayland 用 libffi 按**协议签名**调用它们，因此
// 每个槽位的函数必须与事件参数逐项一致（依据：官方 `convert_arguments_to_ffi`）。
// ⚠ 数组长度必须**恰好等于该接口的 `event_count`**——少了会越界读函数指针
//   （`wl_closure_invoke` 直接按 opcode 索引），多了无害但说明有误解。
// ————————————————————————————————————————————————————————————————————————————

void registry_global(void* data, void* proxy, std::uint32_t name, const char* interface,
                     std::uint32_t version);
void registry_global_remove(void* data, void* proxy, std::uint32_t name);
void shm_format(void* data, void* proxy, std::uint32_t format);
void wm_base_ping(void* data, void* proxy, std::uint32_t serial);
void xdg_surface_configure(void* data, void* proxy, std::uint32_t serial);
void toplevel_configure(void* data, void* proxy, std::int32_t width, std::int32_t height,
                        WlArray* states);
void toplevel_close(void* data, void* proxy);
void toplevel_configure_bounds(void* data, void* proxy, std::int32_t width, std::int32_t height);
void toplevel_wm_capabilities(void* data, void* proxy, WlArray* capabilities);
void decoration_configure(void* data, void* proxy, std::uint32_t mode);
void fractional_preferred_scale(void* data, void* proxy, std::uint32_t scale_120);
void buffer_release(void* data, void* proxy);
void seat_capabilities(void* data, void* proxy, std::uint32_t capabilities);
void seat_name(void* data, void* proxy, const char* name);
void keyboard_keymap(void* data, void* proxy, std::uint32_t format, std::int32_t fd,
                     std::uint32_t size);
void keyboard_enter(void* data, void* proxy, std::uint32_t serial, void* surface, WlArray* keys);
void keyboard_leave(void* data, void* proxy, std::uint32_t serial, void* surface);
void keyboard_key(void* data, void* proxy, std::uint32_t serial, std::uint32_t time,
                  std::uint32_t key, std::uint32_t state);
void keyboard_modifiers(void* data, void* proxy, std::uint32_t serial, std::uint32_t depressed,
                        std::uint32_t latched, std::uint32_t locked, std::uint32_t group);
void keyboard_repeat_info(void* data, void* proxy, std::int32_t rate, std::int32_t delay);
void pointer_enter(void* data, void* proxy, std::uint32_t serial, void* surface, std::int32_t sx,
                   std::int32_t sy);
void pointer_leave(void* data, void* proxy, std::uint32_t serial, void* surface);
void pointer_motion(void* data, void* proxy, std::uint32_t time, std::int32_t sx, std::int32_t sy);
void pointer_button(void* data, void* proxy, std::uint32_t serial, std::uint32_t time,
                    std::uint32_t button, std::uint32_t state);
void pointer_axis(void* data, void* proxy, std::uint32_t time, std::uint32_t axis,
                  std::int32_t value);
void pointer_frame(void* data, void* proxy);
void pointer_axis_source(void* data, void* proxy, std::uint32_t source);
void pointer_axis_stop(void* data, void* proxy, std::uint32_t time, std::uint32_t axis);
void pointer_axis_discrete(void* data, void* proxy, std::uint32_t axis, std::int32_t discrete);
void pointer_axis_value120(void* data, void* proxy, std::uint32_t axis, std::int32_t value120);
void pointer_axis_relative_direction(void* data, void* proxy, std::uint32_t axis,
                                     std::uint32_t direction);
void output_geometry(void* data, void* proxy, std::int32_t x, std::int32_t y,
                     std::int32_t physical_width, std::int32_t physical_height,
                     std::int32_t subpixel, const char* make, const char* model,
                     std::int32_t transform);
void output_mode(void* data, void* proxy, std::uint32_t flags, std::int32_t width,
                 std::int32_t height, std::int32_t refresh);
void output_done(void* data, void* proxy);
void output_scale(void* data, void* proxy, std::int32_t factor);
void output_name(void* data, void* proxy, const char* name);
void output_description(void* data, void* proxy, const char* description);
void callback_done(void* data, void* proxy, std::uint32_t callback_data);
void surface_enter(void* data, void* proxy, void* output);
void surface_leave(void* data, void* proxy, void* output);
void surface_preferred_buffer_scale(void* data, void* proxy, std::int32_t factor);
void surface_preferred_buffer_transform(void* data, void* proxy, std::uint32_t transform);
// ——— wl_data_device / wl_data_source 的回调（剪贴板 + 拖放）———
void data_device_offer(void* data, void* proxy, void* offer);
void data_device_selection(void* data, void* proxy, void* offer);
void data_device_dnd_noop(void* data, void* proxy);
void data_source_target(void* data, void* proxy, const char* mime_type);
void data_source_send(void* data, void* proxy, const char* mime_type, std::int32_t fd);
void data_source_cancelled(void* data, void* proxy);
void data_source_dnd_noop(void* data, void* proxy);
void data_offer_offer(void* data, void* proxy, const char* mime_type);
void data_offer_noop(void* data, void* proxy);

template <typename Fn>
[[nodiscard]] constexpr auto slot(Fn fn) -> void (*)(void) {
  return reinterpret_cast<void (*)(void)>(fn);  // lint-allow: L6 libwayland 回调表
}

/// 取后端实例（所有 `add_listener` 都把 `this` 作为 `data` 传入）。
template <typename T>
[[nodiscard]] auto self_of(void* data) -> T& {
  return *static_cast<T*>(data);
}

[[nodiscard]] auto registry_listener() -> void (**)(void) {
  static void (*table[])(void) = {slot(&registry_global), slot(&registry_global_remove)};
  return table;
}
[[nodiscard]] auto shm_listener() -> void (**)(void) {
  static void (*table[])(void) = {slot(&shm_format)};
  return table;
}
[[nodiscard]] auto wm_base_listener() -> void (**)(void) {
  static void (*table[])(void) = {slot(&wm_base_ping)};
  return table;
}
[[nodiscard]] auto xdg_surface_listener() -> void (**)(void) {
  static void (*table[])(void) = {slot(&xdg_surface_configure)};
  return table;
}
[[nodiscard]] auto toplevel_listener() -> void (**)(void) {
  static void (*table[])(void) = {slot(&toplevel_configure), slot(&toplevel_close),
                                  slot(&toplevel_configure_bounds),
                                  slot(&toplevel_wm_capabilities)};
  return table;
}
[[nodiscard]] auto decoration_listener() -> void (**)(void) {
  static void (*table[])(void) = {slot(&decoration_configure)};
  return table;
}
[[nodiscard]] auto fractional_scale_listener() -> void (**)(void) {
  static void (*table[])(void) = {slot(&fractional_preferred_scale)};
  return table;
}
[[nodiscard]] auto buffer_listener() -> void (**)(void) {
  static void (*table[])(void) = {slot(&buffer_release)};
  return table;
}
[[nodiscard]] auto seat_listener() -> void (**)(void) {
  static void (*table[])(void) = {slot(&seat_capabilities), slot(&seat_name)};
  return table;
}
[[nodiscard]] auto surface_listener() -> void (**)(void) {
  static void (*table[])(void) = {slot(&surface_enter), slot(&surface_leave),
                                  slot(&surface_preferred_buffer_scale),
                                  slot(&surface_preferred_buffer_transform)};
  return table;
}
[[nodiscard]] auto keyboard_listener() -> void (**)(void) {
  static void (*table[])(void) = {slot(&keyboard_keymap),  slot(&keyboard_enter),
                                  slot(&keyboard_leave),   slot(&keyboard_key),
                                  slot(&keyboard_modifiers), slot(&keyboard_repeat_info)};
  return table;
}
[[nodiscard]] auto pointer_listener() -> void (**)(void) {
  static void (*table[])(void) = {
      slot(&pointer_enter),     slot(&pointer_leave),          slot(&pointer_motion),
      slot(&pointer_button),    slot(&pointer_axis),           slot(&pointer_frame),
      slot(&pointer_axis_source), slot(&pointer_axis_stop),    slot(&pointer_axis_discrete),
      slot(&pointer_axis_value120), slot(&pointer_axis_relative_direction)};
  return table;
}
[[nodiscard]] auto output_listener() -> void (**)(void) {
  static void (*table[])(void) = {slot(&output_geometry), slot(&output_mode), slot(&output_done),
                                  slot(&output_scale),    slot(&output_name),
                                  slot(&output_description)};
  return table;
}
[[nodiscard]] auto callback_listener() -> void (**)(void) {
  static void (*table[])(void) = {slot(&callback_done)};
  return table;
}
[[nodiscard]] auto data_device_listener() -> void (**)(void) {
  // `wl_data_device` 的事件表（顺序必须与协议 XML 一致）：
  //   data_offer · enter · leave · motion · drop · selection
  // 本版只接 `data_offer`（拿到 offer 才能读）与 `selection`（选区变了）。
  // `enter`/`leave`/`motion`/`drop` 是拖放（DnD）的，剪贴板不走它们；
  // 但不体位留空必须是合法函数指针（表长必须齐全，否则 libwayland 会越界读）。
  static void (*table[])(void) = {
      slot(&data_device_offer), slot(&data_device_dnd_noop),    slot(&data_device_dnd_noop),
      slot(&data_device_dnd_noop), slot(&data_device_dnd_noop), slot(&data_device_selection)};
  return table;
}
[[nodiscard]] auto data_source_listener() -> void (**)(void) {
  // `wl_data_source` 的事件表：target · send · cancelled · dnd_drop_performed ·
  // dnd_finished · action。
  //
  // **`send` 是剪贴板的命脉**：别的应用要粘贴时会发它（带一个 fd），客户端必须
  // 把文本写进那个 fd。不应答的表现是“在别的应用里粘贴无反应”。
  static void (*table[])(void) = {slot(&data_source_target), slot(&data_source_send),
                                  slot(&data_source_cancelled), slot(&data_source_dnd_noop),
                                  slot(&data_source_dnd_noop), slot(&data_source_dnd_noop)};
  return table;
}
[[nodiscard]] auto data_offer_listener() -> void (**)(void) {
  // `wl_data_offer` 的事件表：offer · source_actions · action。
  // 本版只接 `offer`（逐条报 MIME 类型）——读剪贴板必须先知道对方能提供什么。
  static void (*table[])(void) = {slot(&data_offer_offer), slot(&data_offer_noop),
                                  slot(&data_offer_noop)};
  return table;
}

// ————————————————————————————————————————————————————————————————————————————
// 监听器实现（把事件转给后端）
// ————————————————————————————————————————————————————————————————————————————

void registry_global(void* data, void* /*proxy*/, std::uint32_t name, const char* interface,
                     std::uint32_t version) {
  self_of<WaylandBackend>(data).on_registry_global(name, interface, version);
}
void registry_global_remove(void* /*data*/, void* /*proxy*/, std::uint32_t /*name*/) {}
void shm_format(void* data, void* /*proxy*/, std::uint32_t format) {
  self_of<WaylandBackend>(data).on_shm_format(format);
}
void wm_base_ping(void* data, void* /*proxy*/, std::uint32_t serial) {
  self_of<WaylandBackend>(data).on_wm_base_ping(serial);
}
void xdg_surface_configure(void* data, void* /*proxy*/, std::uint32_t serial) {
  self_of<WaylandBackend>(data).on_xdg_surface_configure(serial);
}
void toplevel_configure(void* data, void* /*proxy*/, std::int32_t width, std::int32_t height,
                        WlArray* states) {
  self_of<WaylandBackend>(data).on_toplevel_configure(width, height, states);
}
void toplevel_close(void* data, void* /*proxy*/) { self_of<WaylandBackend>(data).on_toplevel_close(); }
void toplevel_configure_bounds(void* data, void* /*proxy*/, std::int32_t width,
                               std::int32_t height) {
  self_of<WaylandBackend>(data).on_toplevel_configure_bounds(width, height);
}
void toplevel_wm_capabilities(void* /*data*/, void* /*proxy*/, WlArray* /*capabilities*/) {}
void decoration_configure(void* data, void* /*proxy*/, std::uint32_t mode) {
  self_of<WaylandBackend>(data).on_decoration_configure(mode);
}
void fractional_preferred_scale(void* data, void* /*proxy*/, std::uint32_t scale_120) {
  self_of<WaylandBackend>(data).on_fractional_preferred_scale(scale_120);
}
void buffer_release(void* data, void* proxy) {
  self_of<WaylandBackend>(data).on_buffer_release(proxy);
}
void seat_capabilities(void* data, void* /*proxy*/, std::uint32_t capabilities) {
  self_of<WaylandBackend>(data).on_seat_capabilities(capabilities);
}
void seat_name(void* /*data*/, void* /*proxy*/, const char* /*name*/) {}
void keyboard_keymap(void* data, void* /*proxy*/, std::uint32_t format, std::int32_t fd,
                     std::uint32_t size) {
  self_of<WaylandBackend>(data).on_keyboard_keymap(format, fd, size);
}
void keyboard_enter(void* /*data*/, void* /*proxy*/, std::uint32_t /*serial*/, void* /*surface*/,
                    WlArray* /*keys*/) {}
void keyboard_leave(void* /*data*/, void* /*proxy*/, std::uint32_t /*serial*/, void* /*surface*/) {}
void keyboard_key(void* data, void* /*proxy*/, std::uint32_t serial, std::uint32_t /*time*/,
                  std::uint32_t key, std::uint32_t state) {
  self_of<WaylandBackend>(data).on_keyboard_key(serial, key, state);
}
void keyboard_modifiers(void* data, void* /*proxy*/, std::uint32_t /*serial*/,
                        std::uint32_t depressed, std::uint32_t latched, std::uint32_t locked,
                        std::uint32_t group) {
  self_of<WaylandBackend>(data).on_keyboard_modifiers(depressed, latched, locked, group);
}
void keyboard_repeat_info(void* /*data*/, void* /*proxy*/, std::int32_t /*rate*/,
                          std::int32_t /*delay*/) {}
/// `wl_fixed` → 整数：**24.8 定点数，必须除 256**（2026-11-29 真凶）。
///
/// `wl_pointer.enter/motion` 的 `surface_x/surface_y` 类型是 `wl_fixed`，
/// 当成 `int32` 直接用会让值放大 256 倍：鼠标在 (639,612) 收到 (163635,156672)，
/// 于是命中永远落在窗口外——hover 不亮、点击落空（而画面渲染完全正常）。
[[nodiscard]] constexpr auto fixed_to_int(std::int32_t raw) noexcept -> std::int32_t {
  return raw / 256;
}

void pointer_enter(void* data, void* /*proxy*/, std::uint32_t serial, void* /*surface*/,
                   std::int32_t sx, std::int32_t sy) {
  self_of<WaylandBackend>(data).on_pointer_enter(serial, fixed_to_int(sx), fixed_to_int(sy));
}
void pointer_leave(void* data, void* /*proxy*/, std::uint32_t /*serial*/,
                   void* /*surface*/) {
  self_of<WaylandBackend>(data).on_pointer_leave();
}
void pointer_motion(void* data, void* /*proxy*/, std::uint32_t /*time*/, std::int32_t sx,
                    std::int32_t sy) {
  self_of<WaylandBackend>(data).on_pointer_motion(fixed_to_int(sx), fixed_to_int(sy));
}
void pointer_button(void* data, void* /*proxy*/, std::uint32_t serial, std::uint32_t /*time*/,
                    std::uint32_t button, std::uint32_t state) {
  self_of<WaylandBackend>(data).on_pointer_button(serial, button, state);
}
void pointer_axis(void* data, void* /*proxy*/, std::uint32_t /*time*/, std::uint32_t axis,
                  std::int32_t value) {
  self_of<WaylandBackend>(data).on_pointer_axis(axis, value);
}
void pointer_frame(void* /*data*/, void* /*proxy*/) {}
void pointer_axis_source(void* /*data*/, void* /*proxy*/, std::uint32_t /*source*/) {}
void pointer_axis_stop(void* /*data*/, void* /*proxy*/, std::uint32_t /*time*/,
                       std::uint32_t /*axis*/) {}
void pointer_axis_discrete(void* /*data*/, void* /*proxy*/, std::uint32_t /*axis*/,
                           std::int32_t /*discrete*/) {}
void pointer_axis_value120(void* /*data*/, void* /*proxy*/, std::uint32_t /*axis*/,
                           std::int32_t /*value120*/) {}
void pointer_axis_relative_direction(void* /*data*/, void* /*proxy*/, std::uint32_t /*axis*/,
                                     std::uint32_t /*direction*/) {}
void output_geometry(void* /*data*/, void* /*proxy*/, std::int32_t /*x*/, std::int32_t /*y*/,
                     std::int32_t /*physical_width*/, std::int32_t /*physical_height*/,
                     std::int32_t /*subpixel*/, const char* /*make*/, const char* /*model*/,
                     std::int32_t /*transform*/) {}
void output_mode(void* /*data*/, void* /*proxy*/, std::uint32_t /*flags*/, std::int32_t /*width*/,
                 std::int32_t /*height*/, std::int32_t /*refresh*/) {}
void output_done(void* /*data*/, void* /*proxy*/) {}
void output_scale(void* data, void* /*proxy*/, std::int32_t factor) {
  self_of<WaylandBackend>(data).on_output_scale(factor);
}
void output_name(void* /*data*/, void* /*proxy*/, const char* /*name*/) {}
void output_description(void* /*data*/, void* /*proxy*/, const char* /*description*/) {}
void callback_done(void* data, void* proxy, std::uint32_t /*callback_data*/) {
  auto& self = self_of<WaylandBackend>(data);
  self.on_frame_callback_done(proxy);
}
void surface_enter(void* /*data*/, void* /*proxy*/, void* /*output*/) {}
void surface_leave(void* /*data*/, void* /*proxy*/, void* /*output*/) {}
void surface_preferred_buffer_scale(void* data, void* /*proxy*/, std::int32_t factor) {
  // `wl_surface.preferred_buffer_scale`（v6）：合成器**建议**的缓冲缩放。
  // 优先级高于 `wl_output.scale`——它表达的是"这块 surface 该用几倍渲染"。
  self_of<WaylandBackend>(data).on_preferred_buffer_scale(factor);
}
void surface_preferred_buffer_transform(void* /*data*/, void* /*proxy*/,
                                        std::uint32_t /*transform*/) {}

// —— 剪贴板（wl_data_device / wl_data_source）——

void data_device_offer(void* data, void* /*proxy*/, void* offer) {
  self_of<WaylandBackend>(data).on_data_device_offer(offer);
}
void data_device_selection(void* data, void* /*proxy*/, void* offer) {
  self_of<WaylandBackend>(data).on_data_device_selection(offer);
}
void data_source_target(void* data, void* /*proxy*/, const char* mime_type) {
  self_of<WaylandBackend>(data).on_data_source_target(mime_type);
}
void data_source_send(void* data, void* /*proxy*/, const char* mime_type, std::int32_t fd) {
  self_of<WaylandBackend>(data).on_data_source_send(mime_type, fd);
}
void data_source_cancelled(void* data, void* /*proxy*/) {
  self_of<WaylandBackend>(data).on_data_source_cancelled();
}

// 拖放（DnD）的事件本版不实现，但回调表的每个位必须是**合法函数指针**
// （表长不齐 libwayland 会越界读）。所以这些位指向同一个空实现。
void data_device_dnd_noop(void* /*data*/, void* /*proxy*/) {}
void data_source_dnd_noop(void* /*data*/, void* /*proxy*/) {}
void data_offer_offer(void* data, void* /*proxy*/, const char* mime_type) {
  self_of<WaylandBackend>(data).on_data_offer_mime(mime_type);
}
void data_offer_noop(void* /*data*/, void* /*proxy*/) {}

}  // namespace

// ————————————————————————————————————————————————————————————————————————————
// 后端实现
// ————————————————————————————————————————————————————————————————————————————

auto WaylandBackend::create_window(const WindowOptions& options) -> Status {
  const WaylandApi& api = wayland_library();
  if (api.handle == nullptr) {
    return unexpected(ErrorCode::Unsupported, "未探测到 libwayland-client");
  }
  const auto* display_env = std::getenv("WAYLAND_DISPLAY");  // lint-allow: L14 平台边界
  if (display_env == nullptr || *display_env == '\0') {
    return unexpected(ErrorCode::Unsupported, "无 WAYLAND_DISPLAY 环境变量（非 Wayland 会话）");
  }
  display_ = api.display_connect(nullptr);  // nullptr = 用 WAYLAND_DISPLAY
  if (display_ == nullptr) {
    return unexpected(ErrorCode::Unsupported,
                      std::format("wl_display_connect 失败（WAYLAND_DISPLAY={}）", display_env));
  }
      decorations_ = options.decorations;
    window_shadow_ = options.window_shadow;
    window_resizable_ = options.resizable;
  logical_width_ = options.width > 0 ? options.width : 1280;
  logical_height_ = options.height > 0 ? options.height : 720;
  renderer_ = options.renderer.empty() ? "auto" : options.renderer;
  // Wayland 的缩放是**整数倍**（`wl_output.scale`）：先按 1 起，拿到输出后按真实值校正。
  // 显式 `--st-scale`/`ST_SCALE` 完全接管——与 win32/x11 同一语义（0 = 未指定）。
  explicit_scale_ = options.scale > 0.0f;
  scale_ = explicit_scale_ ? options.scale : 1.0f;
  // surface-local 初始值 = 请求的逻辑尺寸（拿到 configure 后才换成真值）。
  // 页内缩放未生效时两者相等，所以这不改变既有行为。
  surface_width_ = logical_width_;
  surface_height_ = logical_height_;
  // app_id 在**建窗一开始**就定下（不只给 `set_app_id` 用）：
  // 图标安装（hicolor 文件名）、`.desktop` 文件名、窗口 app_id **三处必须是同一个字符串**，
  // 否则合成器反查不到 .desktop，图标就不出（这正是本轮要修的那个现象）。
  //
  // ## 为空时**大声告警**，而不是静默回退（2026-11-29）
  //
  // 回退值是 `shuangtian`——一个**所有霜天应用共用**的身份。后果不是“少一个图标”，
  // 而是所有应用在 dock/概览里**挤成同一个图标**、彼此分不清。
  // 实测：框架 11 个应用里只有 gallery 设了 app_id，其余全在静默共用这个值，
  // 而现象看起来像“图标功能没实现”——排查方向一开始就会错。
  if (options.app_id.empty()) {
    ST_LOG_WARN("app_id 为空，回退到公共身份 `shuangtian`：dock/概览里会与其他霜天应用"
                "挤成同一个图标。每个应用都应在 AppOptions::app_id 里给反向域名（如 "
                "`dev.shuangtian.Gallery`），且与 `.desktop` 文件名逐字一致");
  }
  app_id_ = options.app_id.empty() ? std::string{"shuangtian"} : options.app_id;

  if (!bind_globals()) {
    teardown();
    return unexpected(ErrorCode::Unsupported,
                      "缺少必需的 Wayland 全局对象（wl_compositor / wl_shm / xdg_wm_base）");
  }
  // 先用 `wl_output.scale` 作**初值**（拿不到分数协议时的兼底）：
  // 它只是整数上限，所以在分数缩放下会偏大——下面 `create_xdg_window` 里
  // 会等 `preferred_scale` 回来再修正（那一刻才是真值）。
  if (!explicit_scale_ && server_scale_ > 0.0f) scale_ = server_scale_;
  // 基准 = 启动时的值（= 系统缩放，或用户显式给的那个）——它**不随应用内切档变**，
  // 否则页内缩放循环拿不到稳定的参照系（与 X11 的 `base_scale_` 同一理由）。
  if (!(server_scale_ > 0.0f)) server_scale_ = scale_;
  zoom_ = 1.0f;

  if (auto status = create_xdg_window(options); !status) {
    teardown();
    return status;
  }

  WindowOptions resolved = options;
  resolved.scale = scale_;
  // 初始画布按 **surface-local** 建（不是 UI 逻辑尺寸）：页内缩放时两者不等，
  // 而缓冲 = surface × buffer_scale（见 `sync_buffers_to_client`）。
  resolved.width = surface_width_ > 0 ? surface_width_ : logical_width_;
  resolved.height = surface_height_ > 0 ? surface_height_ : logical_height_;
  detail::SurfaceChoice choice = detail::create_surface(resolved, renderer_);
  if (choice.surface == nullptr) {
    teardown();
    return unexpected(ErrorCode::Unsupported, "创建绘制面失败");
  }
  canvas_ = std::move(choice.surface);
  renderer_name_ = std::move(choice.name);
  renderer_note_ = std::move(choice.note);
  canvas_->clear(math::Color{0, 0, 0, 0});
  if (auto status = sync_buffers_to_client(); !status) {
    teardown();
    return status;
  }
  ST_LOG_INFO("wayland 窗口已创建（逻辑 {}x{} · 缩放 {:.2f} · 库 {} · 渲染器 {} · 装饰 {}）",
              logical_width_, logical_height_, static_cast<double>(scale_), api.library,
              renderer_name_, decorations_ ? "服务端" : "客户端自绘");
  return ok();
}

auto WaylandBackend::bind_globals() -> bool {
  // `wl_display.get_registry`：接口由客户端指定 → 用 make-new-id 的通用写法
  const proto::Message* get_registry = find_request(proto::kwl_display, "get_registry");
  if (get_registry == nullptr) return false;
  {
    Args args;
    args.new_id();
    registry_ = marshal(display_, proto::kwl_display, get_registry, &proto::kwl_registry,
                        proto::kwl_registry.version, args);
  }
  if (registry_ == nullptr) return false;
  (void)wayland_library().proxy_add_listener(registry_, registry_listener(), this);
  // 第一轮：收服务端的全局对象广告（`global` 事件）
  if (wayland_library().display_roundtrip(display_) < 0) return false;
  // 第二轮：等我们 bind 出来的对象把初始事件发完（`wl_shm.format`/`wl_output.*`/
  // `wl_seat.capabilities`/`xdg_wm_base.ping`）。**两轮是官方推荐做法**：
  // 少了第二轮会出现"格式列表还是空的就建了缓冲"这类时序缺陷。
  if (wayland_library().display_roundtrip(display_) < 0) return false;
  return compositor_ != nullptr && shm_ != nullptr && xdg_wm_base_ != nullptr;
}

auto WaylandBackend::create_xdg_window(const WindowOptions& options) -> Status {
  // 通用建对象：`new_id` 请求 + 挂监听
  // 建对象：`new_id` 的**位置由签名决定**，必须摆在它真正出现的地方。
  // 本函数覆盖的这几条请求（`create_surface(n)`、`get_xdg_surface(no)`、
  // `get_toplevel(n)`、`get_toplevel_decoration(no)`、`get_keyboard(n)`/`get_pointer(n)`）
  // 都是 **new_id 打头、紧随其后才是参数**——所以这里先放 `new_id()` 再放 `extra`。
  // ⚠ 顺序错了 libwayland 会直接报 "null value passed for arg N"（它按签名取参数）——
  //   实测踩过：把 surface 放到 new_id 前面，`get_xdg_surface` 立刻以
  //   "null value passed for arg 1" 失败（要的是对象、收到的却是别的东西）。
  //   签名里 `new_id` 不在首位的请求（如 `wl_registry.bind` 的 `"usun"`）不走本函数，
  //   各自的调用点按签名顺序手工摆（见 `on_registry_global`）。
  const auto make = [&](WlProxy* parent, const proto::Interface& owner, const char* request,
                        const proto::Interface* interface, void (**listener)(void),
                        const Args& extra) -> WlProxy* {
    const proto::Message* message = find_request(owner, request);
    if (message == nullptr) return nullptr;
    Args args;
    args.new_id();
    Args merged = args;
    (void)merged;
    Args combined;
    combined.new_id();
    // 把 extra 的参数接在 new_id 之后（`Args` 只提供追加，故这里逐项搬）
    for (const WlArgument& value : extra.values()) combined.values().push_back(value);
    WlProxy* created = marshal(parent, owner, message, interface, interface->version, combined);
    if (created != nullptr && listener != nullptr) {
      (void)wayland_library().proxy_add_listener(created, listener, this);
    }
    return created;
  };

  surface_ = make(compositor_, proto::kwl_compositor, "create_surface", &proto::kwl_surface,
                  surface_listener(), {});
  if (surface_ == nullptr) return unexpected(ErrorCode::Io, "wl_compositor.create_surface 失败");
  {
    Args args;
    args.obj(surface_);
    xdg_surface_ = make(xdg_wm_base_, proto::kxdg_wm_base, "get_xdg_surface",
                        &proto::kxdg_surface, xdg_surface_listener(), args);
  }
  if (xdg_surface_ == nullptr) {
    return unexpected(ErrorCode::Io, "xdg_wm_base.get_xdg_surface 失败");
  }
  {
    Args args;
    args.obj(xdg_surface_);
    xdg_toplevel_ = make(xdg_surface_, proto::kxdg_surface, "get_toplevel",
                         &proto::kxdg_toplevel, toplevel_listener(), args);
  }
  if (xdg_toplevel_ == nullptr) return unexpected(ErrorCode::Io, "xdg_surface.get_toplevel 失败");

  // 分数缩放：每个 surface 建一个 `wp_fractional_scale_v1`，
  // 合成器会在缩放变化时通过 `preferred_scale`（120 分之一单位）告知。
  // 不建它就只剩 `wl_output.scale` 的整数倍——非整数缩放（GNOME 默认 1.25/1.5）
  // 下完全收不到通知（详见字段声明处）。
  if (fractional_scale_manager_ != nullptr && surface_ != nullptr) {
    Args args;
    args.obj(surface_);
    fractional_scale_ = make(fractional_scale_manager_, proto::kwp_fractional_scale_manager_v1,
                             "get_fractional_scale", &proto::kwp_fractional_scale_v1,
                             fractional_scale_listener(), args);
    // ## 先把 `preferred_scale` 等回来（2026-11-29 修的真缺陷）
    //
    // 实测（GNOME 46，系统缩放 1.25）的启动序列：
    //   1. `wl_output#6.scale(2)` —— bind 时第二轮 roundtrip 就拿到了
    //   2. `preferred_scale(150)` —— 在 create_surface/get_fractional_scale **之后**才到
    //
    // 而 `wl_output.scale` 在非整数缩放下只能报**整数上限**（1.25 的屏幕报 2）。
    // 旧代码在 bind 后就拿它定了 `scale_`，于是系统 1.25 而窗口按 2.0 建：
    // 内容画得比实际需要大一倍，窗口却只有 800×500 逻辑——**右上/下方露出一大片
    // 别的窗口**（用户说“切 DPI 不行”的真实现象，桌面截图可证）。
    //
    // `preferred_scale` 才是这块 surface 的真值，所以建画布之前先把它 roundtrip 回来。
    (void)wayland_library().display_roundtrip(display_);
  }

  // 去装饰（自绘窗框的前提）：`xdg-shell` 本身**没有**"不要服务端装饰"的表示，
  // 而 GNOME 默认给 `xdg_toplevel` 加服务端标题栏——`xdg-decoration` 就是补这个缺口。
  if (!decorations_ && decoration_manager_ != nullptr) {
    Args args;
    args.obj(xdg_toplevel_);
    decoration_ = make(decoration_manager_, proto::kzxdg_decoration_manager_v1,
                       "get_toplevel_decoration", &proto::kzxdg_toplevel_decoration_v1,
                       decoration_listener(), args);
    if (decoration_ != nullptr) {
      const proto::Message* set_mode =
          find_request(proto::kzxdg_toplevel_decoration_v1, "set_mode");
      if (set_mode != nullptr) {
        Args mode;
        mode.u(1);  // zxdg_toplevel_decoration_v1_mode::client_side
        (void)marshal(decoration_, proto::kzxdg_toplevel_decoration_v1, set_mode, nullptr, 0, mode);
      }
    } else {
      ST_LOG_WARN("wayland: 未能取得 toplevel decoration 对象（可能仍会显示服务端标题栏）");
    }
  }
  // 空标题回落成中性文字（单一来源 `k_title_fallback`）——
  // 旧写法是“空就不设”，于是 Wayland 下窗口名完全空白。
  set_title(options.title.empty() ? std::string_view(k_title_fallback) : options.title);
  // ## 先 roundtrip 一次把 `configure_bounds` 拿回来（2026-11-29 实测定论）
  //
  // 为什么必须在这里：`configure_bounds` 是**工作区的唯一信源**（Wayland 下没有
  // 其他办法知道屏幕多大）。而它由合成器在 toplevel 创建后发——不主动等，
  // 下面的“锁尺寸”就会在 `bounds=0` 时执行，把窗口锁在**请求值**（如 1280×720）。
  //
  // 而实测证明：**先锁小、事后想扩大，GNOME 一律拒绝**（试过直接改 min/max、
  // commit_frame 后改、先解除再设，三种写法回的 configure 都还是请求值）。
  // 反之，**建窗时就锁对尺寸，它接受**（同参数用 `--st-width 1351 --st-height 765`
  // 启动时 configure 就是 1351×765）。所以一切要在“锁”之前把 bounds 拿到。
  //
  // 代价：多一次 roundtrip（~1ms 量级）。启动卡机制本来就在等首帧，无观感损失。
  (void)wayland_library().display_roundtrip(display_);
  // **建窗时就锁定初始尺寸**（2026-11-29 修的真缺陷）。
  //
  // 为何必须在**第一次** configure 之前发：xdg-shell 在客户端没声明尺寸时，
  // 合成器只能“自己猜”——GNOME 猜的方式就是用 `configure_bounds`（= 工作区）
  // 把窗口填满，并发一个 `configure(工作区宽, 工作区高)`。一旦收到那个 configure，
  // 我们的 `configure_width_` 就被写成了工作区尺寸（而它又被当成“客户区真源”），
  // 于是之后所有尺寸计算都基于一个被顶过的值——无论后续怎么 `set_size` 都回不去。
  //
  // 实测（相期，请求 560×720）：`configure(0,0)` → 正确上屏 1120×1440 → 合成器
  // 再发 `configure(1469, 832)` → 窗口被改成 2938×1664（整屏）。X11 同尺寸正常，
  // 差别就在 X11 建窗时已把尺寸写进 `XCreateWindow`，而 xdg-shell 没有该参数。
  //
  // 手段就是官方的“客户端行尺寸”手法：`set_min_size == set_max_size == 期待尺寸`。
  //
  // 期待尺寸的选择（与 Windows 的 `fill_work_area_on_create` 同一口径）：
  //   - 应用要铺工作区（`fill_work_area_on_create`）⇒ 工作区 × 92%；
  //   - 否则就是它自己的 `width×height`（常驻面板/游戏舞台这类“尺寸就是语义”的）；
  //   - 工作区这时候还没拿到（`configure_bounds` 尚未到）⇒ 先用请求尺寸，
  //     之后 `fit_window_to_work_area` 会再走一次 `set_size` 把布局拉到位。
  if (xdg_toplevel_ != nullptr) {
    const math::Size work = work_area_logical();
    const bool have_work = configure_bounds_width_ > 0 && configure_bounds_height_ > 0;
      const math::Size min_size = min_logical_size();
    int want_w = options.width;
    int want_h = options.height;
    if (options.fill_work_area_on_create && have_work) {
      want_w = static_cast<int>(std::lround(
          static_cast<double>(std::max(min_size.width, work.width * 0.92f))));
      want_h = static_cast<int>(std::lround(
          static_cast<double>(std::max(min_size.height, work.height * 0.92f))));
    }
    // ## 建窗时**不锁尺寸**，等 `configure_bounds` 到了再锁（2026-11-29 实测定论）
    //
    // 实测时序（GNOME 46，零参数启动）：
    //
    // ```
    // [create] bounds=0x0 have_work=false fill=true     <- 建窗这一刻 bounds 还没到
    // 补做铺开：1351×765（bounds 1469×832）              <- 3ms 后 bounds 到了
    // toplevel.configure 1280x720                       <- 合成器仍按请求值给
    // ```
    //
    // 我在 bounds 到达时补做铺开，试过三种写法，GNOME **全部拒绝**
    // （回的 configure 始终是 1280×720）：
    //   1. 直接改 min/max 为新尺寸；
    //   2. 先 commit_frame 再改；
    //   3. 先 set_min/max(0,0) 解除、commit、再设新值。
    // 结论：**先把窗口锁在一个尺寸后，GNOME 不会再接受“扩大”的约束**。
    //
    // 所以正确做法是反过来——**建窗时不锁**，让窗口以“未约束”状态上去，
    // 由 bounds 到达后那一次 `apply_size_constraints` 定下最终尺寸（那时还没锁过）。
    // 代价：未约束的那几毫秒窗口按合成器默认尺寸出现（首帧前），
    // 而启动卡本来就会遮住这段时间（`启动期小窗` 机制）——无观感损失。
    fill_work_area_requested_ = options.fill_work_area_on_create;
    // 要铺开的路径**不在建窗时锁**：`have_work` 此时必为 false（bounds 还没到），
    // 锁了就用请求值定下且再也改不了。改由 `on_toplevel_configure` 里首个
    // configure 后锁（那里 bounds 刚好到手、且还没锁过）。
    if (!(fill_work_area_requested_ && !have_work)) {
      if (want_w > 0 && want_h > 0) {
        apply_size_constraints(want_w, want_h);
        size_locked_ = true;
      }
      if (fill_work_area_requested_ && have_work) work_area_fitted_ = true;
    }
    // ⚠ **未锁带来的风险：合成器可能把我们顶到满屏**
    //
    // 上面那段注释（“为何必须在第一次 configure 之前发”）记录的是真实事故：
    // 未声明尺寸时 GNOME 用 `configure_bounds`（= 工作区）把窗口填满。
    // 但那说的是“**完全不声明**”——而我们现在在 bounds 到达后（见
    // `on_toplevel_configure_bounds`）立刻声明 92% 的尺寸，比“从未声明”早得多。
    // 若这段时序不成立（别的合成器更晚发 bounds），`fit_window_to_work_area`
    // 在应用层还会再试一次（见 `app.cpp` 的铺开路径）。
  }
  // 应用标识：合成器/任务栏据此归类（Wayland 没有 `_NET_WM_PID` 那类属性，app_id 就是它）
  //
  // ## `app_id` 在 Linux 上就是“图标身份”（2026-11-29）
  //
  // Wayland **没有设置窗口图标的协议**（`xdg-toplevel-icon-v1` 未进
  // wayland-protocols），GNOME 50 / KDE 都用 `app_id` 反查同名 `.desktop`，
  // 再从其 `Icon=` 取图标。所以这个字段不是“美化用的标签”，
  // 而是**图标能不能显示、dock 能不能把窗口归到正确应用**的唯一依据。
  //
  // 旧代码写死 `"shuangtian"`：所有霜天应用共享一个身份，
  // 无法与各自的 `.desktop` 对应（gallery 与相期会挤成同一个 dock 图标）。
  {
    const proto::Message* set_app_id = find_request(proto::kxdg_toplevel, "set_app_id");
    if (set_app_id != nullptr) {
      Args args;
      args.str(app_id_.c_str());
      (void)marshal(xdg_toplevel_, proto::kxdg_toplevel, set_app_id, nullptr, 0, args);
    }
  }
  // **建窗后必须先 commit 一次（不带缓冲）**：xdg-shell 的握手起手式——
  // 不 commit，合成器永远不会发第一个 `xdg_surface.configure`，窗口就永远不出现。
  {
    const proto::Message* commit = find_request(proto::kwl_surface, "commit");
    if (commit != nullptr) {
      (void)marshal(surface_, proto::kwl_surface, commit, nullptr, 0, {});
    }
  }
  (void)flush();
  // 等 configure（合成器给出尺寸/状态）——这是 xdg-shell 的**强制**握手：
  // 没收到 configure 就 attach 缓冲是协议错误（合成器会直接断开连接）。
  for (int attempt = 0; attempt < 500 && !xdg_configured_; ++attempt) {
    pump_events();
    (void)flush();
    if (!xdg_configured_) {
      const timespec pause{.tv_sec = 0, .tv_nsec = 2'000'000};  // 2ms
      nanosleep(&pause, nullptr);
    }
  }
  if (!xdg_configured_) {
    return unexpected(ErrorCode::Timeout, "未收到 xdg_surface.configure（合成器未响应）");
  }
  return ok();
}

auto WaylandBackend::ensure_cursor_shape_device() -> void {
  // ## 参数是 **`wl_pointer`**，不是 `wl_seat`（2026-11-29 窗口消失的元凶）
  //
  // `wp_cursor_shape_manager_v1.get_pointer(new_id, wl_pointer)` —— 第二个参数
  // 必须是**已经建好的 pointer 对象**。我最初传了 `seat_`，于是合成器收到一个
  // 类型不匹配的对象，直接判定协议错误并**销毁了 surface**：
  // 表现是“终端里进程还活着、日志停在建窗后、窗口却不见了”。
  if (cursor_shape_device_ != nullptr || cursor_shape_manager_ == nullptr ||
      pointer_ == nullptr) {
    return;
  }
  const proto::Message* get_device =
      find_request(proto::kwp_cursor_shape_manager_v1, "get_pointer");
  if (get_device == nullptr) return;
  Args args;
  args.new_id().obj(pointer_);
  cursor_shape_device_ = marshal(cursor_shape_manager_, proto::kwp_cursor_shape_manager_v1,
                                 get_device, &proto::kwp_cursor_shape_device_v1,
                                 proto::kwp_cursor_shape_device_v1.version, args);
}

auto WaylandBackend::cursor_shape_value(ui::MouseCursor cursor) -> std::uint32_t {
  // `cursor-shape-v1` 的命名形状（枚举值见协议 XML；这里只映射框架用到的那些）。
  // 未列出的回 default（箭头）——比“保持上一个形状”安全（停在 not_allowed 上更糟）。
  switch (cursor) {
    case ui::MouseCursor::Hand: return 4;         // pointer
    case ui::MouseCursor::Text: return 9;         // text
    case ui::MouseCursor::Crosshair: return 8;    // crosshair
    case ui::MouseCursor::Move: return 13;        // move
    case ui::MouseCursor::NotAllowed: return 15;  // not_allowed
    case ui::MouseCursor::ResizeH: return 18;     // e_resize（水平）
    case ui::MouseCursor::ResizeV: return 19;     // n_resize（垂直）
    case ui::MouseCursor::ResizeNWSE: return 21;  // nw_resize
    case ui::MouseCursor::ResizeNESW: return 20;  // ne_resize
    // `Scroll` 与 `Arrow` 都用默认箭头（与 VSCode/终端一致：滚动条不换手型）。
    case ui::MouseCursor::Scroll:
    case ui::MouseCursor::Arrow:
    default: return 1;  // default
  }
}

auto WaylandBackend::ensure_buffers() -> Status {
  const WaylandApi& api = wayland_library();
  if (shm_ == nullptr || canvas_ == nullptr) return ok();
  const int width = canvas_->physical_width();
  const int height = canvas_->physical_height();
  const int stride = row_stride(width);
  const std::size_t frame_bytes = static_cast<std::size_t>(stride) *
                                  static_cast<std::size_t>(height);
  if (!buffers_.empty() && buffer_width_ == width && buffer_height_ == height) return ok();
  release_buffers();
  // `MFD_CLOEXEC`：子进程（PTY 里的 shell）不该继承这块内存。
  // `memfd_create`：Linux 上创建可共享匿名内存的标准手段（无需落盘）。
  // 用 glibc 的声明而不用 `syscall(319)`：后者是 x86_64 私有号，换架构（aarch64 是 279）
  // 就静默错——而这是**静默**的，只在别的架构上表现为"打不开窗口"。
  constexpr unsigned int kMfdCloexec{1U};
  shm_fd_ = ::memfd_create("shuangtian-shm", kMfdCloexec);
  if (shm_fd_ < 0) {
    return unexpected(ErrorCode::Io, "memfd_create 失败（wl_shm 需要共享内存）");
  }
  constexpr int kBufferCount = 2;  // 双缓冲：一块在合成器手里时还能画另一块
  const std::size_t pool_bytes = frame_bytes * kBufferCount;
  if (::ftruncate(shm_fd_, static_cast<off_t>(pool_bytes)) != 0) {
    return unexpected(ErrorCode::Io, "ftruncate 失败");
  }
  void* mapped = ::mmap(nullptr, pool_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd_, 0);
  if (mapped == MAP_FAILED) {
    return unexpected(ErrorCode::Io, "mmap 共享内存失败");
  }
  {
    const proto::Message* create_pool = find_request(proto::kwl_shm, "create_pool");
    if (create_pool == nullptr) return unexpected(ErrorCode::Unsupported, "wl_shm 无 create_pool");
    Args args;
    args.new_id().fd(shm_fd_).i(static_cast<std::int32_t>(pool_bytes));
    shm_pool_ = marshal(shm_, proto::kwl_shm, create_pool, &proto::kwl_shm_pool,
                        proto::kwl_shm_pool.version, args);
  }
  if (shm_pool_ == nullptr) return unexpected(ErrorCode::Io, "wl_shm.create_pool 失败");
  buffers_.resize(kBufferCount);
  const proto::Message* create_buffer = find_request(proto::kwl_shm_pool, "create_buffer");
  if (create_buffer == nullptr) {
    return unexpected(ErrorCode::Unsupported, "wl_shm_pool 无 create_buffer");
  }
  auto* base = static_cast<std::uint8_t*>(mapped);
  for (int index = 0; index < kBufferCount; ++index) {
    const std::size_t offset = frame_bytes * static_cast<std::size_t>(index);
    Args args;
    args.new_id()
        .i(static_cast<std::int32_t>(offset))
        .i(width)
        .i(height)
        .i(stride)
        .u(shm_format_);
    ShmBuffer& buffer = buffers_[static_cast<std::size_t>(index)];
    buffer.buffer = marshal(shm_pool_, proto::kwl_shm_pool, create_buffer, &proto::kwl_buffer,
                            proto::kwl_buffer.version, args);
    if (buffer.buffer == nullptr) return unexpected(ErrorCode::Io, "create_buffer 失败");
    (void)api.proxy_add_listener(buffer.buffer, buffer_listener(), this);
    buffer.pixels = reinterpret_cast<std::uint32_t*>(base + offset);  // lint-allow: L6 像素视图
    buffer.busy = false;
  }
  mapped_ = mapped;
  mapped_bytes_ = pool_bytes;
  buffer_width_ = width;
  buffer_height_ = height;
  return ok();
}

void WaylandBackend::release_buffers() {
  const WaylandApi& api = wayland_library();
  for (ShmBuffer& buffer : buffers_) {
    if (buffer.buffer != nullptr) {
      api.proxy_destroy(buffer.buffer);
      buffer.buffer = nullptr;
    }
  }
  buffers_.clear();
  if (shm_pool_ != nullptr) {
    api.proxy_destroy(shm_pool_);
    shm_pool_ = nullptr;
  }
  if (mapped_ != nullptr) {
    ::munmap(mapped_, mapped_bytes_);
    mapped_ = nullptr;
    mapped_bytes_ = 0;
  }
  if (shm_fd_ >= 0) {
    ::close(shm_fd_);
    shm_fd_ = -1;
  }
  buffer_width_ = 0;
  buffer_height_ = 0;
}

auto WaylandBackend::sync_buffers_to_client() -> Status {
  if (canvas_ == nullptr) return ok();
  // ###########################################################################
  // ## 三个尺寸的真值链（2026-11-29 按 Win32 契约重推，换掉了旧的四段矛盾注释）
  //
  // 本后端同时受两个外部因约束：合成器给的 **surface-local 尺寸 L**，
  // 和桌面环境的 **系统缩放 S**。它们共同决定“窗口在屏上占多少物理像素”：
  //
  //     A(物理面积) = L × S        ← S 是合成器拿 surface-local 到屏上的倍率
  //
  // 而应用要的两个语义是：
  //
  // | 入口 | A | UI 逻辑视口 U | 绘制倍率 d |
  // |---|---|---|---|
  // | `set_device_scale(d)`（页内缩放） | **不变** | A / d | = d |
  // | `apply_system_scale(S')`（系统缩放） | 随 S 变 | 由合成器新给的 L 决定 | = S'×zoom |
  //
  // 把 A 不变代进去，三个量就全部定下来了：
  //
  // ```
  // K(声明倍率) = max(1, round(max(S, d)))    // 协议只能给整数
  // buffer     = L × K                        // ⚠ **不含 zoom**！
  // U          = A / d = L × S / d = L × zoom_
  // 画布倍率 c = buffer / U = K / zoom_
  // set_window_geometry(0, 0, L, L_h)         // surface-local，不含 zoom
  // ```
  //
  // ## 旧实现错在哪里（两个真缺陷，都在真桌面上验过）
  //
  // ① `buffer = (L × zoom_) × K`：把页内缩放乘进了 buffers 尺寸 ⇒ **物理面积跟着档位变**，
  //    与 Win32 的“窗口物理面积不变”直接矛盾；且 zoom_<1 时 buffer 变小而画布倍率不变，
  //    绘制写出边界（实测窗口秒退）。
  // ② `K = ceil(scale_)`：把“应用内档位”当成了协议倍率。1.25/1.5/2.0 全 ceil 成 2，
  //    于是三档算出的缓冲尺寸完全相同，**界面一个像素都不变**
  //    （用户看到的就是“点了按钮、数值变了、没有实质缩放效果”）。
  //
  // 而 `K` 真正该跟的是 **系统缩放 S**（它才是“surface-local → 物理”的倍率），
  // 页内缩放只该进 `U` 与画布倍率。
  //
  // ## 为何 `K` 取 `max(S, d)` 而不是只取 S
  //
  // 放大页面时（d > S）元素物理上变大，字就该多给像素——这是 `d` 那一侧的真需求；
  // 而 `K` 只能整数，给到 `round(d)` 等于让合成器把多出来的像素**缩小**回屏（超采样，
  // 不会糊）。缩小页面（d < S）时保持 `K = round(S)`：仍然一像素对一像素，不偷像素。
  //
  // ## surface-local 尺寸从哪来
  //
  // Wayland 的窗口本体尺寸**只能由合成器给**（`configure`）。页内缩放**不改 L**：
  // 它改的是“这扇窗口里能装多少逻辑单位”。所以这里不再用 `zoom_` 去夺 L 的真源。
  const int surface_w = configure_width_ > 0 ? configure_width_ : logical_width_;
  const int surface_h = configure_height_ > 0 ? configure_height_ : logical_height_;
  const float system = server_scale_ > 0.0f ? server_scale_ : (scale_ > 0.0f ? scale_ : 1.0f);
  const float draw = scale_ > 0.0f ? scale_ : system;      // 绘制倍率 d（= device_scale）
  // `zoom_` = S / d：1 = 无页内缩放；<1 = 放大页面（视野变小）；>1 = 缩小页面。
  zoom_ = draw > 0.0f ? system / draw : 1.0f;
  const int buffer_scale = std::max(
      1, static_cast<int>(std::lround(static_cast<double>(std::max(system, draw)))));
  const int physical_width = std::max(1, surface_w * buffer_scale);
  const int physical_height = std::max(1, surface_h * buffer_scale);
  buffer_scale_ = buffer_scale;
  // surface-local 也存一份：`to_logical` 要用它现算折算比（不写死公式）。
  surface_width_ = surface_w;
  surface_height_ = surface_h;
  // UI 逻辑视口 = A / d = L × zoom_
  logical_width_exact_ = static_cast<float>(surface_w) * zoom_;
  logical_height_exact_ = static_cast<float>(surface_h) * zoom_;
  logical_width_ = std::max(1, static_cast<int>(std::lround(static_cast<double>(logical_width_exact_))));
  logical_height_ = std::max(1, static_cast<int>(std::lround(static_cast<double>(logical_height_exact_))));
  // 告诉合成器“这块缓冲是几倍渲染的”——两边必须用**同一个** K 算，
  // 否则合成器算出的 surface 尺寸 ≠ `set_window_geometry` 声明的值，
  // 它会**不归还缓冲**（`wl_buffer.release` 从不触发）→ 窗口一片空白。
  if (surface_ != nullptr)   {
    // `preferred_scale` 是合成器直接告诉“surface-local 到屏幕”的倍率（帧内已验），
    // 它恰好就是我们的 `scale_` 的语义（**含**系统缩放）。所以写 `scale_`，
    // 让 `buffer_scale = round(max(S, d))` 能把小数放大成整数缓冲（不变形）。
    const proto::Message* set_buffer_scale = find_request(proto::kwl_surface, "set_buffer_scale");
    if (set_buffer_scale != nullptr) {
      Args args;
      args.i(buffer_scale);
      (void)marshal(surface_, proto::kwl_surface, set_buffer_scale, nullptr, 0, args);
    }
  }
  if (canvas_->physical_width() != physical_width ||
      canvas_->physical_height() != physical_height) {
    if (auto status = canvas_->resize(physical_width, physical_height); !status) return status;
    canvas_->clear(math::Color{0, 0, 0, 0});
  }
  // 画布按 `K / zoom_` 绘制：这就是“每个 UI 逻辑单位占多少缓冲像素”。
  // 与 buffer / U 严格相等——三个量（buffer、声明倍率、画布倍率）永远同步算出来。
  if (auto* canvas = dynamic_cast<raster::Canvas*>(canvas_.get()); canvas != nullptr) {
    const float canvas_scale = zoom_ > 0.0f ? static_cast<float>(buffer_scale_) / zoom_ : 1.0f;
    canvas->set_device_scale(canvas_scale > 0.0f ? canvas_scale : 1.0f);
  }
  if (auto status = ensure_buffers(); !status) return status;
  // 告诉合成器“这块内容哪部分是窗口本体”（有阴影/圆角留白时才有区别；我们的帧缓冲
  // 就是整窗）。**必须**在 attach 之前设，否则合成器按默认几何摆放（窗口位置偏移）。
  //
  // ⚠ **本调用用的是 surface-local 逻辑坐标，不是物理像素**（2026-11-29 修的真缺陷）。
  // 这两套坐标系差一个 `buffer_scale`：协议原文是「arguments are given in the
  // surface-local coordinate space」。旧代码传的是物理尺寸（逻辑×scale），而缓冲区
  // 又被按 scale 声明——于是合成器算出的可见尺寸是逻辑的 **scale 倍**；实测（GNOME 46，
  // 2× 缩放，请求 800×500）可见尺寸变成 800×500 的 4 倍 → 超出 `configure_bounds`
  // 给出的工作区 → 合成器直接回一个“必须为 1536×832（= 工作区本身）”的强制 configure。
  // 现象是“我请求 800×500，窗口变成了 3072×1664”，且**尺寸越小越容易被顶飞**
  // （600×400 反而正常），看上去像个随机的合成器怪癖。
  if (xdg_surface_ != nullptr) {
    const proto::Message* set_geometry = find_request(proto::kxdg_surface, "set_window_geometry");
    if (set_geometry != nullptr) {
      Args args;
      // **surface-local 尺寸**（= 缓冲像素 / buffer_scale），不是 UI 逻辑视口。
      // 协议原文：“arguments are given in the surface-local coordinate space”。
      // 传 UI 逻辑尺寸（含 zoom）会让合成器算出的可见尺寸与缓冲对不上 → 顶飞窗口。
      args.i(0).i(0).i(surface_width_).i(surface_height_);
      (void)marshal(xdg_surface_, proto::kxdg_surface, set_geometry, nullptr, 0, args);
    }
  }
  return ok();
}

auto WaylandBackend::commit_frame() -> Status {
  if (surface_ == nullptr || canvas_ == nullptr || buffers_.empty()) return ok();
  if (!xdg_configured_) return ok();  // 握手未完成前不 attach（协议要求）
  // 找空闲缓冲：都被合成器占用就跳过本帧——**绝不能改写正在被读的缓冲**
  //（改了就是画面撕裂；Wayland 的模型就是靠 `wl_buffer.release` 表达"用完了"）。
  ShmBuffer* target = nullptr;
  for (ShmBuffer& buffer : buffers_) {
    if (!buffer.busy) {
      target = &buffer;
      break;
    }
  }
  if (target == nullptr) {
    return ok();
  }
  // 画布（预乘 0xRRGGBBAA）→ XRGB8888（小端 0x00RRGGBB）：与 X11 的转换**同源**
  // （共用 `simd::convert_rgba_to_xrgb_row`，AVX2/SSE2/标量三路逐像素一致有测试钉住）；
  // 差异只在 alpha 位（XRGB 的 X 被忽略，填 0 或 0xFF 都行——这里保持与旧实现逐字节相同）。
  //
  // ⚠ **本后端不能做“只重排损坏区”的局部上屏**（与 X11 的关键差异）：
  // Wayland 的 `wl_surface` 是**双缓冲**（`ensure_buffers` 建两块，交替 attach），
  // 而每块缓冲都必须是一张**完整帧**——只重排当前 `target` 的损坏区，另一块还是
  // 上一帧（甚至更早）的像素，下一次 attach 它时就是旧内容（交替提交时表现为闪烁）。
  // 协议里确实有 `wl_surface.damage_buffer` + buffer age 这类增量手段，
  // 但那要求客户端能查询缓冲年龄（`wp_presentation`/EGL 扩展），本后端不用它们。
  // X11 之所以能安全局部：它每次都是把同一块画布内容推给服务端，没有“另一块”。
  const std::span<const std::uint32_t> source = canvas_->pixels();
  const std::size_t count = std::min(
      source.size(),
      static_cast<std::size_t>(buffer_width_) * static_cast<std::size_t>(buffer_height_));
  raster::simd::convert_rgba_to_xrgb_row(target->pixels, source.data(), count);
  last_present_width_ = buffer_width_;
  last_present_height_ = buffer_height_;
  const WaylandApi& api = wayland_library();
  const proto::Message* attach = find_request(proto::kwl_surface, "attach");
  const proto::Message* damage = find_request(proto::kwl_surface, "damage");
  const proto::Message* commit = find_request(proto::kwl_surface, "commit");
  const proto::Message* frame = find_request(proto::kwl_surface, "frame");
  if (attach == nullptr || damage == nullptr || commit == nullptr) return ok();
  {
    Args args;
    args.obj(target->buffer).i(0).i(0);
    (void)marshal(surface_, proto::kwl_surface, attach, nullptr, 0, args);
  }
  {
    Args args;
    args.i(0).i(0).i(buffer_width_).i(buffer_height_);
    (void)marshal(surface_, proto::kwl_surface, damage, nullptr, 0, args);
  }
  // 帧回调：合成器下次合成完会发 `done`——既是节流也是"帧真被呈现"的凭据。
  if (frame != nullptr) {
    if (frame_callback_ != nullptr) {
      api.proxy_destroy(frame_callback_);
      frame_callback_ = nullptr;
    }
    Args args;
    args.new_id();
    frame_callback_ = marshal(surface_, proto::kwl_surface, frame, &proto::kwl_callback,
                              proto::kwl_callback.version, args);
    if (frame_callback_ != nullptr) {
      (void)api.proxy_add_listener(frame_callback_, callback_listener(), this);
    }
  }
  (void)marshal(surface_, proto::kwl_surface, commit, nullptr, 0, {});
  target->busy = true;
  ++frames_;
  (void)flush();
  return ok();
}

void WaylandBackend::pump_events() {
  const WaylandApi& api = wayland_library();
  if (display_ == nullptr) return;
  (void)api.display_dispatch_pending(display_);
  if (api.display_prepare_read(display_) != 0) {
    // 队列里还有待派发事件：先派发，不读（prepare 失败表示"读已经在进行"）
    (void)api.display_dispatch_pending(display_);
    return;
  }
  // **非阻塞**读取：用 poll 判断有没有数据可读。
  // 为什么不用 `wl_display_dispatch`：那会阻塞到有事件为止，而应用主循环还要渲染、
  // 跑控制通道、推进动画（`prepare_read`/`read_events`/`cancel_read` 三件套正是
  // libwayland 官方给出的"与自己的事件循环集成"方式）。
  pollfd descriptor{};
  descriptor.fd = api.display_get_fd(display_);
  descriptor.events = POLLIN;
  if (::poll(&descriptor, 1, 0) > 0 && (descriptor.revents & POLLIN) != 0) {
    if (api.display_read_events(display_) != 0) {
      (void)api.display_dispatch_pending(display_);
      return;
    }
  } else {
    api.display_cancel_read(display_);
  }
  (void)api.display_dispatch_pending(display_);
}

auto WaylandBackend::flush() -> bool {
  const WaylandApi& api = wayland_library();
  if (display_ == nullptr) return false;
  // EAGAIN 表示内核缓冲满（下次再冲），不是错误——libwayland 返回 -1 且 errno=EAGAIN
  return api.display_flush(display_) >= 0 || errno == EAGAIN;
}

void WaylandBackend::show_when_ready() {
  // Wayland 没有"映射窗口"这一步：surface 在**首次带内容的 commit** 后出现。
  // 与 win32/x11 同一时序契约：首帧画完再让它可见。
  if (shown_ || xdg_surface_ == nullptr) return;
  shown_ = true;
  // **解除建窗期的尺寸锁**（见 `create_xdg_window` 里那段）。
  //
  // 时序不能更早：锁还没起作用就解开，合成器又会把窗口铺满；也不能更晚：
  // 晚于首帧就意味着用户面对一个拉不动的窗口。`show_when_ready` 正好是
  // “尺寸已定、内容已画、马上要露给用户”那个点。
  //
  // 可缩放的应用：min/max 都归 0（不约束下限/上限，回到合成器默认行为）。
  // 不可缩放的应用：保持锁（那正是它声明的语义）。
  if (size_locked_ && window_resizable_) {
    apply_size_constraints(0, 0);
    size_locked_ = false;
  }
  (void)commit_frame();
  size_dirty_ = true;  // 让主循环下一帧再画一次（尺寸/内容都对齐）
}

void WaylandBackend::present() {
  pump_events();
  if (xdg_surface_ == nullptr) return;
  if (size_dirty_) {
    size_dirty_ = false;
    (void)sync_buffers_to_client();
  }
  (void)commit_frame();
}

auto WaylandBackend::poll_event() -> std::optional<ui::Event> {
  pump_events();
  if (events_.empty()) return std::nullopt;
  ui::Event event = std::move(events_.front());
  events_.pop_front();
  return event;
}

void WaylandBackend::set_title(std::string_view title) {
  title_ = std::string(title);
  if (xdg_toplevel_ == nullptr) return;
  const proto::Message* message = find_request(proto::kxdg_toplevel, "set_title");
  if (message == nullptr) return;
  Args args;
  args.str(title_.c_str());
  (void)marshal(xdg_toplevel_, proto::kxdg_toplevel, message, nullptr, 0, args);
  (void)flush();
}

auto WaylandBackend::minimize() -> Status {
  if (xdg_toplevel_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");
  const proto::Message* message = find_request(proto::kxdg_toplevel, "set_minimized");
  if (message == nullptr) {
    return unexpected(ErrorCode::Unsupported, "xdg_toplevel 无 set_minimized");
  }
  Args args;
  args.i(1);
  (void)marshal(xdg_toplevel_, proto::kxdg_toplevel, message, nullptr, 0, args);
  (void)flush();
  return ok();
}

auto WaylandBackend::toggle_maximize() -> Status {
  // `set_maximized`/`unset_maximized` 是**一对独立请求**（xdg-shell 没有 toggle）。
  // "当前是否最大化"以收到的 **configure 状态**为准（见 `on_toplevel_configure`）——
  // 不能拿"我们发过什么请求"记状态：合成器可以拒绝或改写，改的是它说了算。
  if (xdg_toplevel_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");
  const proto::Message* message =
      find_request(proto::kxdg_toplevel, maximized_ ? "unset_maximized" : "set_maximized");
  if (message == nullptr) return unexpected(ErrorCode::Unsupported, "xdg_toplevel 无最大化请求");
  (void)marshal(xdg_toplevel_, proto::kxdg_toplevel, message, nullptr, 0, {});
  (void)flush();
  return ok();
}

auto WaylandBackend::request_close() -> Status {
  // xdg_toplevel **没有**"请求关闭自己"的请求（关闭是合成器发给我们的 `close` 事件）。
  // 与 win32/x11 同姿态：走应用内**同一条收尾路径**——置 `close_requested_`，
  // 由应用主循环退出（进程内还有控制通道/脚本宿主要正常停止）。
  if (xdg_toplevel_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");
  close_requested_ = true;
  return ok();
}

auto WaylandBackend::begin_move() -> Status {
  if (xdg_toplevel_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");
  if (seat_ == nullptr) return unexpected(ErrorCode::Unsupported, "无 wl_seat（无法发起移动）");
  // 交合成器的手势：`xdg_toplevel.move(seat, serial)`。serial **必须**取自最近一次真实
  // 输入事件——合成器拿它校验"这次请求是否对应一次真实按下"（与 X11 的
  // `_NET_WM_MOVERESIZE` 需要事件时间戳同理，少了它请求被静默丢弃）。
  if (last_input_serial_ == 0) {
    return unexpected(ErrorCode::Unsupported, "尚无输入事件 serial（无法发起移动）");
  }
  const proto::Message* message = find_request(proto::kxdg_toplevel, "move");
  if (message == nullptr) return unexpected(ErrorCode::Unsupported, "xdg_toplevel 无 move");
  Args args;
  args.obj(seat_).u(last_input_serial_);
  (void)marshal(xdg_toplevel_, proto::kxdg_toplevel, message, nullptr, 0, args);
  (void)flush();
  return ok();
}

auto WaylandBackend::begin_resize(WindowEdge edge) -> Status {
  if (xdg_toplevel_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");
  if (!window_resizable_) return unexpected(ErrorCode::Unsupported, "窗口声明为不可缩放");
  if (seat_ == nullptr) return unexpected(ErrorCode::Unsupported, "无 wl_seat（无法发起缩放）");
  if (last_input_serial_ == 0) {
    return unexpected(ErrorCode::Unsupported, "尚无输入事件 serial（无法发起缩放）");
  }
  // xdg-shell 的边缘枚举（`xdg_toplevel.resize` 的 edge）：
  //   1=top 2=bottom 4=left 5=top_left 6=bottom_left 8=right 9=top_right 10=bottom_right
  // ⚠ 这是**位掩码式**枚举，与 Win32 的 HT*（13/14/15/16/17…）和 EWMH 的 0..10
  //   方向序号都不同——三套各自对照，抄错的表现是"拖右下角却往左上收"。
  std::uint32_t code = 0;
  switch (edge) {
    case WindowEdge::Top: code = 1; break;
    case WindowEdge::Bottom: code = 2; break;
    case WindowEdge::Left: code = 4; break;
    case WindowEdge::TopLeft: code = 5; break;
    case WindowEdge::BottomLeft: code = 6; break;
    case WindowEdge::Right: code = 8; break;
    case WindowEdge::TopRight: code = 9; break;
    case WindowEdge::BottomRight: code = 10; break;
    case WindowEdge::None: break;
  }
  if (code == 0) return unexpected(ErrorCode::Invalid, "非边缘（无可缩放方向）");
  const proto::Message* message = find_request(proto::kxdg_toplevel, "resize");
  if (message == nullptr) return unexpected(ErrorCode::Unsupported, "xdg_toplevel 无 resize");
  Args args;
  args.obj(seat_).u(last_input_serial_).u(code);
  (void)marshal(xdg_toplevel_, proto::kxdg_toplevel, message, nullptr, 0, args);
  (void)flush();
  return ok();
}

auto WaylandBackend::restore() -> Status {
  if (xdg_toplevel_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");
  // ## 能做的部分：解除最小化（对部分合成器有效）
  //
  // `set_minimized(0)` 在 Mutter 上会去最小化；在 wlroots 家族里通常是空操作
  // （那边把“恢复”完全交给用户）。两种都不报错——但**不能声称“已提到前台”**。
  if (const proto::Message* message = find_request(proto::kxdg_toplevel, "set_minimized");
      message != nullptr) {
    Args args;
    args.i(0);
    (void)marshal(xdg_toplevel_, proto::kxdg_toplevel, message, nullptr, 0, args);
    (void)flush();
  }
  // ## 做不到的部分：抢前台（如实上报，并写清调用方该怎么降级）
  //
  // 协议只提供 `xdg_activation_v1`（需**由接受方提供 token**，且桌面环境不会把
  // token 发给一个无输入的后台应用）——那需要一连串协商（请求 activation 对象 →
  // 合成器回 activated → 应用在限定时间内 apply），而不是一个“救我回来”的接口。
  //
  // 所以如实报 Unsupported，并在消息里写清降级路径：相期/常驻提醒类应用在
  // Wayland 下应该发**桌面通知**（`org.freedesktop.Notifications`），至少能被看到。
  return unexpected(ErrorCode::Unsupported,
                    "Wayland 不允许应用抢前台（无 xdg_activation token）；"
                    "已尝试解除最小化，但不能保证窗口到人眼前——"
                    "常驻提醒类应用应改用桌面通知");
}

auto WaylandBackend::fit_window_to_monitor() -> Status {
  if (xdg_toplevel_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");
  // ## 为何用 `set_fullscreen` 而不是自己算一个矩形
  //
  // Wayland 的位置与尺寸都在合成器手里（客户端连“窗口左上角在哪”都不知道）。
  // “铺满这块显示器”在协议里正好有一个语义对应的请求：`set_fullscreen`
  // （output 传 NULL = 当前所在输出）。面板/任务栏的避让也由合成器按自己的策略管。
  //
  // 而 Win32 用 `rcMonitor`、X11 用根窗口尺寸——那两边能自己算，所以更“控制型”
  // （桌面壳想要的就是“连任务栏那条带子一起要”）。三者在这里收敛到
  // “合成器说了算”：差别不在能力，而在谁决定。
  if (const proto::Message* message = find_request(proto::kxdg_toplevel, "set_fullscreen");
      message != nullptr) {
    Args args;
    args.obj(nullptr);  // output = NULL：由合成器选“窗口当前所在”的那块
    (void)marshal(xdg_toplevel_, proto::kxdg_toplevel, message, nullptr, 0, args);
    (void)flush();
    return ok();
  }
  return unexpected(ErrorCode::Unsupported, "xdg_toplevel 无 set_fullscreen");
}

auto WaylandBackend::set_stay_at_bottom(bool enabled) -> Status {
  (void)enabled;
  return unexpected(ErrorCode::Unsupported,
                    "xdg-shell 无“置底”状态（层序完全由合成器决定）");
}

auto WaylandBackend::set_system_taskbar_visible(bool show) -> Status {
  (void)show;
  return unexpected(ErrorCode::Unsupported,
                    "Wayland 无系统任务栏概念（任务栏是桌面壳/合成器的一部分）");
}

// —— 剪贴板（wl_data_device：真跨进程）——
//
// ## Wayland 的剪贴板模型与 X11 的差别
//
// | | X11 | Wayland |
// |---|---|---|
// | 所有权 | 客户端自己当所有者，应答 SelectionRequest | **合成器转**：客户端给 data_source |
// | 写 | XSetSelectionOwner + 回属性 | 新建 data_source + offer(mime) + set_selection |
// | 读 | XConvertSelection 等 SelectionNotify | 拿 data_offer + receive(mime, fd) 读 fd |
// | 发现 | 查 selection owner | 合成器发 `data_device.selection` 事件 |
//
// 关键结论：**两边都是异步但形态相反**：X11 是“我应答”、Wayland 是“我读 fd”
// （`receive` 把内容写进一个 pipe，我们读完就完事）。而写入是“对方来 `send`，
// 我把内容写进他给的 fd”——两个方向都必须能在**事件泵里**处理，不能阻塞主循环。

auto WaylandBackend::clipboard_text() -> Result<std::string> {
  // 先把已有事件处理完：`data_device.selection` 可能刚到（别的应用刚写入剪贴板）。
  pump_events();
  if (data_offer_ == nullptr) {
    // 没有 offer：要么合成器还没发、要么剪贴板为空。
    //
    // 这里不能报“跨进程剪贴板未实现”了——那是旧版姿态。如实区分两种情况：
    //   ① 本进程自己就是内容持有者（刚 set 过）：直接给缓存；
    //   ② 真没有任何内容：报空。
    if (!clipboard_cache_.empty()) return clipboard_cache_;
    return unexpected(ErrorCode::Unsupported, "剪贴板为空（合成器未提供 data_offer）");
  }

  // 选一个可用的 UTF-8 MIME。按优先序试：
  //   `text/plain;charset=utf-8` → `text/plain` → `UTF8_STRING`（少数合成器用 X11 名）。
  // 为何要列表而不用一个固定值：不同合成器（GNOME/KDE/wlroots）声明的集合不同，
  // 只认一个会在别的桌面上“复制了但粘贴不出来”。
  const std::string* chosen = nullptr;
  for (const auto* candidate : {"text/plain;charset=utf-8", "text/plain", "UTF8_STRING",
                                "text/plain;charset=UTF-8"}) {
    for (const auto& available : offer_mime_types_) {
      if (available == candidate) {
        chosen = &available;
        break;
      }
    }
    if (chosen != nullptr) break;
  }
  if (chosen == nullptr) {
    return unexpected(ErrorCode::Unsupported,
                      "剪贴板里没有可用的文本 MIME（数据不是纯文本）");
  }

  // `receive(mime, fd)`：把 fd 的写端交给合成器，它把内容写进来。
  // 必须用 pipe 2（Linux 的 `pipe2`）：O_CLOEXEC 防止 fd 漏给子进程。
  int fds[2] = {-1, -1};
  if (::pipe2(fds, O_CLOEXEC) != 0) {
    return unexpected(ErrorCode::Io, "创建剪贴板管道失败");
  }
  const proto::Message* message = find_request(proto::kwl_data_offer, "receive");
  if (message == nullptr) {
    ::close(fds[0]);
    ::close(fds[1]);
    return unexpected(ErrorCode::Unsupported, "wl_data_offer 无 receive 请求");
  }
  Args args;
  args.str(chosen->c_str()).fd(fds[1]);
  (void)marshal(data_offer_, proto::kwl_data_offer, message, nullptr, 0, args);
  (void)flush();
  ::close(fds[1]);  // 写端已交出去，本进程留读端

  // 读满整条管道。⚠ 必须读到 EOF：合成器写完会关写端，`read` 返回 0。
  // 不能只读一次——一次 `read` 可能只拿到一部分（管道缓冲区默认 64 KiB）。
  std::string collected;
  std::array<char, 8192> chunk{};
  for (;;) {
    const ssize_t got = ::read(fds[0], chunk.data(), chunk.size());
    if (got < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (got == 0) break;
    collected.append(chunk.data(), static_cast<std::size_t>(got));
    // 上限保护：异常对端可能无限写（同 X11 侧 1 MiB 口径）。
    if (collected.size() > kClipboardMaxBytes) break;
  }
  ::close(fds[0]);

  if (collected.empty()) {
    return unexpected(ErrorCode::Unsupported, "剪贴板读取为空（对端未写入内容）");
  }
  clipboard_cache_ = collected;
  return collected;
}

auto WaylandBackend::set_clipboard_text(std::string_view text) -> Status {
  clipboard_cache_ = std::string(text);
  if (data_device_manager_ == nullptr || data_device_ == nullptr) {
    // 内容已在本进程内可用（组件层的复制/粘贴仍能工作）——但要如实说跨进程不可用。
    ST_LOG_WARN("wayland 剪贴板写入未完成：data_device_manager={} data_device={}",
                data_device_manager_ != nullptr ? "有" : "无",
                data_device_ != nullptr ? "有" : "无");
    return unexpected(ErrorCode::Unsupported, "无 wl_data_device（剪贴板仅在进程内可用）");
  }
  // 旧的 data_source 要被替换：合成器只认最新一次 set_selection 的源。
  if (data_source_ != nullptr) {
    const WaylandApi& api = wayland_library();
    if (const proto::Message* destroy = find_request(proto::kwl_data_source, "destroy");
        destroy != nullptr) {
      Args args;
      (void)marshal(data_source_, proto::kwl_data_source, destroy, nullptr, 0, args);
    }
    api.proxy_destroy(data_source_);
    data_source_ = nullptr;
  }
  const proto::Message* create = find_request(proto::kwl_data_device_manager, "create_data_source");
  if (create == nullptr) return unexpected(ErrorCode::Unsupported, "无 create_data_source 请求");
  {
    Args args;
    args.new_id();
    data_source_ = marshal(data_device_manager_, proto::kwl_data_device_manager, create,
                           &proto::kwl_data_source, proto::kwl_data_source.version, args);
  }
  if (data_source_ == nullptr) return unexpected(ErrorCode::Io, "创建 data_source 失败");
  (void)wayland_library().proxy_add_listener(data_source_, data_source_listener(), this);

  // 声明我们**能提供的** MIME。只声明 UTF-8 一档：
  // 本框架内文本恒为 UTF-8，声称支持其它编码就是在骗对方（对方按 latin-1 读会乱码）。
  if (const proto::Message* offer = find_request(proto::kwl_data_source, "offer");
      offer != nullptr) {
    Args args;
    args.str("text/plain;charset=utf-8");
    (void)marshal(data_source_, proto::kwl_data_source, offer, nullptr, 0, args);
    Args args2;
    args2.str("text/plain");  // 老客户端的兼容名
    (void)marshal(data_source_, proto::kwl_data_source, offer, nullptr, 0, args2);
  }
  // `set_selection(data_source, serial)`：serial 必须是**最近一次输入事件的序列号**
  // —— 这是 Wayland 的防滥用机制（防后台应用抢剪贴板）。拿不到 serial 就只能进程内用。
  const proto::Message* set_selection = find_request(proto::kwl_data_device, "set_selection");
  if (set_selection == nullptr) return unexpected(ErrorCode::Unsupported, "无 set_selection 请求");
  if (last_input_serial_ == 0) {
    // 无法拿 serial 时的**降级策略**：退到 X11 后端那条路？不行——这里已经是
    // Wayland 会话。所以只能如实拒绝，但把缓存留住（进程内复制粘贴仍可用）。
    //
    // 为何会有这种情形：serial 只能来自**真实的输入事件**（键盘/指针）。
    // 自动化测试走控制通道投递的事件不经过合成器，所以没有 serial；
    // 而无输入的纯后台应用在 Wayland 下本来也抢不到剪贴板（安全模型使然）。
    ST_LOG_WARN("wayland 剪贴板写入未完成：缺少输入序列号（last_input_serial_=0）");
    return unexpected(ErrorCode::Unsupported,
                      "缺少输入序列号（合成器会拒绝没输入的后台应用抢剪贴板；"
                      "点一下窗口后再试）");
  }
  Args args;
  args.obj(data_source_).u(last_input_serial_);
  (void)marshal(data_device_, proto::kwl_data_device, set_selection, nullptr, 0, args);
  (void)flush();
  return ok();
}

void WaylandBackend::on_data_device_offer(void* offer) {
  // 新的 data_offer：之后会用 `data_offer.offer` 事件逐条报 MIME。
  // 旧的要销毁（否则每换一次剪贴板就漏一个代理）。
  const WaylandApi& api = wayland_library();
  if (data_offer_ != nullptr) {
    api.proxy_destroy(data_offer_);
    data_offer_ = nullptr;
  }
  offer_mime_types_.clear();
  data_offer_ = static_cast<WlProxy*>(offer);
  if (data_offer_ == nullptr) return;
  (void)api.proxy_add_listener(data_offer_, data_offer_listener(), this);
}

void WaylandBackend::on_data_device_selection(void* offer) {
  // `selection`：当前选区的内容变了。`offer == nullptr` = 剪贴板被清空。
  if (offer == nullptr) {
    const WaylandApi& api = wayland_library();
    if (data_offer_ != nullptr) {
      api.proxy_destroy(data_offer_);
      data_offer_ = nullptr;
    }
    offer_mime_types_.clear();
    clipboard_cache_.clear();
    return;
  }
  on_data_device_offer(offer);
}

void WaylandBackend::on_data_source_send(const char* mime_type, std::int32_t fd) {
  // 别的应用在粘贴：把我们的文本写进他给的 fd。
  //
  // ⚠ **写失败不能报错到调用方**（这里没有调用方）——但要写**日志**：
  // 写不出去的表现是“在别的应用里粘贴出来是空的”，而本进程一切正常，
  // 不记日志就只能靠猜。
  if (fd < 0) return;
  const std::string& text = clipboard_cache_;
  std::size_t written = 0;
  while (written < text.size()) {
    const ssize_t chunk = ::write(fd, text.data() + written, text.size() - written);
    if (chunk < 0) {
      if (errno == EINTR) continue;
      ST_LOG_WARN("剪贴板写入失败（mime={}，已写 {}/{} 字节，errno={}）",
                  mime_type != nullptr ? mime_type : "?", written, text.size(), errno);
      break;
    }
    written += static_cast<std::size_t>(chunk);
  }
  ::close(fd);  // 必须关：不关对方会一直等到超时（“粘贴卡一下才出内容”）
}

void WaylandBackend::on_data_source_target(const char* /*mime_type*/) {
  // 合成器告诉我们即将发生一次粘贴协商。不需要做什么（内容已在 set 时就备份在缓存里）。
}

void WaylandBackend::on_data_source_cancelled() {
  // 别人抢走了剪贴板：本进程不再是所有者。缓存保留（“读回自己刚写的”）。
}

void WaylandBackend::on_data_offer_mime(const char* mime_type) {
  if (mime_type == nullptr) return;
  offer_mime_types_.emplace_back(mime_type);
}

auto WaylandBackend::framebuffer() -> raster::Surface& {
  // 与 win32/x11 同一时序结论：尺寸重建在**取画布**处（"画"之前），不在 present。
  if (size_dirty_) {
    size_dirty_ = false;
    (void)sync_buffers_to_client();
  }
  return *canvas_;
}

auto WaylandBackend::set_device_scale(float scale) -> Status {
  if (scale <= 0.0f) return unexpected(ErrorCode::Invalid, "DPI 缩放必须为正数");
  // ## **页内缩放**（与 Win32 同一语义，2026-11-29 对齐）
  //
  // ```
  // 物理面积 A = L × S   （L = surface-local，S = 系统缩放）
  // UI 逻辑视口 U = A / d = L × (S / d) = L × zoom_
  // 绘制倍率   d = 新 scale
  // ```
  //
  // ## **应用内档位是绝对倍率：不与系统缩放叠加**（2026-11-29 用户口径）
  //
  // 一旦应用自己调过这个入口，它就接管了绘制倍率：`d = 新 scale`（与 Win32
  // 完全一致——那边就是 `scale_ = 新值`），之后再来的系统缩放变化**只记录不应用**
  // （否则用户按了 2x、系统又是 1.25，两者相乘就变成 2.5x——那不是任何一个按钮
  // 上写着的数字）。所以这里把 `app_scale_override_` 置位，`apply_system_scale` 据此跳过。
  scale_ = scale;
  if (!(server_scale_ > 0.0f)) server_scale_ = scale;
  app_scale_override_ = true;
  zoom_ = server_scale_ / scale_;
  size_dirty_ = true;
  auto status = sync_buffers_to_client();
  // 切档改了缓冲尺寸 ⇒ 必须让上层重绘一帧（画布刚被 clear 成透明，
  // 不重绘就是“窗口一片黑、帧计数照常增长”——BACKLOG 记过这个形态）。
  if (repaint_ != nullptr) repaint_();
  return status;
}

auto WaylandBackend::apply_system_scale(float scale) -> Status {
  if (scale <= 0.0f) return unexpected(ErrorCode::Invalid, "DPI 缩放必须为正数");
  // ## **系统缩放跟随**：逻辑视口不变，物理面积随 S 变
  //
  // 触发方是合成器（`wl_output.scale` / `wp_fractional_scale_v1.preferred_scale`）。
  // 用户改系统缩放时要的是“一切都变大”，而不是“少显示几行”——所以不能走
  // `set_device_scale`（那是页内缩放，会让视野变小）。
  server_scale_ = scale;
  // ## 应用内档位接管后，系统缩放**只记录不应用**（不叠加）
  //
  // 与 Win32 同一条规则（那边 `explicit_scale` 一旦为真，`WM_DPICHANGED`
  // 也只重建缓冲、不改 `scale_`）：应用里那个按钮写的“2x”就该是 2x，
  // 而不是“2x × 系统 1.25 = 2.5x”。
  if (explicit_scale_ || app_scale_override_) return ok();
  const float previous = scale_;
  scale_ = scale;
  zoom_ = server_scale_ / scale_;   // = 1（两者刚被设成同一个值）
  size_dirty_ = true;
  auto status = sync_buffers_to_client();
  if (std::abs(previous - scale_) > 0.01f && repaint_ != nullptr) repaint_();
  return status;
}

// ── 应用标识与图标（Linux 桌面集成）──

namespace {

}  // namespace

auto WaylandBackend::set_window_icon(std::span<const std::uint8_t> png) -> Status {
  // 存一份：`install_desktop_entry` 需要它（应用层可以只给图标、让后端决定装到哪）。
  window_icon_png_.assign(png.begin(), png.end());
  // 真正的安装动作交给 `install_desktop_entry`（由应用层带可执行路径调用）。
  // 这里只记住字节：没有可执行路径就写不出有意义的 `Exec=`。
  return ok();
}

auto WaylandBackend::install_desktop_entry(std::span<const std::uint8_t> png,
                                           std::string_view executable) -> Status {
  // 实现已抽到 `desktop_entry.cpp`（共享给 X11——那份后端以前**根本没实现这个
  // 方法**，于是 X11 会话下 dock 认得应用、文件管理器里却是齿轮）。
  //
  // 本后端只负责一件事：**身份串从哪来**（`app_id_` 是建窗时给合成器的那个，
  // 它必须与 `.desktop` 文件名、hicolor 图标名逐字一致，否则合成器反查不到）。
  detail::DesktopEntryResult result;
  if (auto status = detail::install_linux_desktop_entry(png, app_id_, executable, &result);
      !status) {
    return status;
  }
  ST_LOG_INFO("桌面入口已安装：{}（图标 {}/{} 档已写，文件管理器图标：{}）",
              result.desktop_path, result.icon_root, result.icons_written,
              result.file_manager_icon ? "已设" : "未设");
  return ok();
}

auto WaylandBackend::set_size(int width_logical, int height_logical) -> Status {
  if (xdg_toplevel_ == nullptr) return unexpected(ErrorCode::Unsupported, "窗口未创建");
  if (width_logical <= 0 || height_logical <= 0) {
    return unexpected(ErrorCode::Invalid, "窗口尺寸必须为正数");
  }
  // xdg-shell 没有“把窗口改成 N×M”的请求，替代手段是**尺寸约束**：
  // min = max = N×M → 合成器只能回 N×M 的 configure（官方推荐的“客户端行尺寸”手法）。
  //
  // 为何不“直接改画布尺寸”：Wayland 的窗口尺寸**只能由合成器 configure 说了算**，
  // 客户端单方面换缓冲尺寸只会被当成“内容画小了/画大了”，窗口矩形不变
  //（X11 能这么干是因为服务端有窗口实体，两边的尺寸所有权不同）。
  apply_size_constraints(width_logical, height_logical);
  // 约束是**待定状态**，必须提交到 surface 才会被合成器采纳（它会据此回一个新 configure）。
  //
  // ## ⚠ 必须是“**光 commit surface**”，不能走 `commit_frame()`（2026-11-29 实测）
  //
  // 旧代码调的是 `commit_frame()`——它要求 attach 一块**空闲缓冲**，而：
  //   - 启动早期缓冲还没建完 / 都被合成器占着时，它会直接 `return ok()` **什么都不发**；
  //   - 于是 `set_min_size/set_max_size` 始终停在客户端本地，合成器永远不知道。
  //
  // 实测症状（正是“默认启动偏小”的一半原因）：
  // `fit_window_to_work_area` 明明算出 1351×765 并调了 `set_size`，
  // 但合成器回的 configure 仍是 **1280×720**（请求尺寸），窗口就永远铺不开。
  //
  // 而 xdg-shell 的尺寸约束**不需要缓冲**：一个空的 `wl_surface.commit`
  // 就足以让合成器处理待定的 min/max 并回新 configure。
  (void)commit_surface_only();
  (void)flush();
  return ok();
}

/// 只 `wl_surface.commit`，**不 attach 缓冲**。
///
/// 用途：提交“与内容无关”的状态变更（尺寸约束、window geometry、buffer_scale）。
/// 带缓冲的路径见 `commit_frame()`（那条路要有空闲缓冲才能走）。
auto WaylandBackend::commit_surface_only() -> Status {
  if (surface_ == nullptr || xdg_surface_ == nullptr) return ok();
  const proto::Message* commit = find_request(proto::kwl_surface, "commit");
  if (commit == nullptr) return unexpected(ErrorCode::Unsupported, "wl_surface 无 commit 请求");
  (void)marshal(surface_, proto::kwl_surface, commit, nullptr, 0, Args{});
  return ok();
}

void WaylandBackend::apply_size_constraints(int width, int height) {
  if (xdg_toplevel_ == nullptr) return;
  // min == max = 锁死；0,0 = 解除约束（回到“可自由缩放”）。
  //
  // ⚠ 为何必须能**解除**：为不让合成器建窗时把窗口铺满，我们在首次 configure 前
  // 就用 min==max 锁了尺寸。但那是**一次性防呆**，不是“这个窗口永远不可缩放”——
  // 不能解除的话，`resizable = true` 的普通应用（含相期这类面板）就再也不能被用户拉边，
  // 而且缩放后 `configure` 会与我们的约束冲突（合成器只能无视用户）。
  // 所以：显式指定尺寸时锁、之后按 `resizable` 释放。
  for (const char* request : {"set_min_size", "set_max_size"}) {
    const proto::Message* message = find_request(proto::kxdg_toplevel, request);
    if (message == nullptr) continue;
    Args args;
    args.i(width).i(height);
    (void)marshal(xdg_toplevel_, proto::kxdg_toplevel, message, nullptr, 0, args);
  }
}

auto WaylandBackend::work_area_logical() const noexcept -> math::Size {
  // `configure_bounds` 就是合成器算好的“最大可给尺寸” = 工作区。
  // 拿不到（老合成器无 v4 / 尚未收到）则退到当前窗口尺寸——
  // 语义是“不知道屏幕多大，就当窗口本身是全部可用空间”（与基类默认同口径，
  // 不改变既有行为）。
  if (configure_bounds_width_ > 0 && configure_bounds_height_ > 0) {
    return math::Size{static_cast<float>(configure_bounds_width_),
                      static_cast<float>(configure_bounds_height_)};
  }
  return logical_size();
}

auto WaylandBackend::min_logical_size() const noexcept -> math::Size {
  return math::Size{640.0f, 400.0f};
}

auto WaylandBackend::fit_window_to_work_area() -> Status {
  const math::Size work = work_area_logical();
  if (work.width <= 0.0f || work.height <= 0.0f) {
    return unexpected(ErrorCode::Unsupported, "拿不到工作区尺寸");
  }
  const math::Size min_size = min_logical_size();
  const float target_w = std::max(min_size.width, work.width * 0.92f);
  const float target_h = std::max(min_size.height, work.height * 0.92f);
  const math::Size current = logical_size();
  // 已经接近目标（±2px）就不动：避免每次启动都是一次无意义的约束往返。
  if (std::abs(current.width - target_w) <= 2.0f &&
      std::abs(current.height - target_h) <= 2.0f) {
    return ok();
  }

  // ⚠ **与 X11 不同的时序要求**：X11 那边必须等 WM 处理完 map 才改（否则 GNOME
  // 会把它自动最大化），而 Wayland 没有这个坑——`configure_bounds` 只能由合成器发，
  // 所以“拿到了 bounds”本身就已经证明握手完成。这里不需要 `fit_pending_` 那套延迟。
  return set_size(static_cast<int>(std::lround(static_cast<double>(target_w))),
                  static_cast<int>(std::lround(static_cast<double>(target_h))));
}

// —— 事件处理 ——

void WaylandBackend::on_registry_global(std::uint32_t name, const char* interface,
                                        std::uint32_t version) {
  if (interface == nullptr) return;
  const std::string_view iface(interface);
  // 只 bind 需要的全局对象；其余（wl_data_device_manager/dnd 等）本版不使用——
  // bind 了就得欠着实现它的回调。
  const proto::Interface* wanted = nullptr;
  void (**listener)(void) = nullptr;
  if (iface == "wl_compositor" && compositor_ == nullptr) {
    wanted = &proto::kwl_compositor;
  } else if (iface == "wl_shm" && shm_ == nullptr) {
    wanted = &proto::kwl_shm;
    listener = shm_listener();
  } else if (iface == "xdg_wm_base" && xdg_wm_base_ == nullptr) {
    wanted = &proto::kxdg_wm_base;
    listener = wm_base_listener();
  } else if (iface == "zxdg_decoration_manager_v1" && decoration_manager_ == nullptr) {
    wanted = &proto::kzxdg_decoration_manager_v1;
  } else if (iface == "wp_fractional_scale_manager_v1" && fractional_scale_manager_ == nullptr) {
    // 分数缩放（1.25/1.5/1.75）：`wl_output.scale` 只能说整数倍，
    // GNOME 下的非整数缩放全靠这条协议通知（详细理由见字段声明处）。
    wanted = &proto::kwp_fractional_scale_manager_v1;
  } else if (iface == "wl_seat" && seat_ == nullptr) {
    wanted = &proto::kwl_seat;
    listener = seat_listener();
  } else if (iface == "wl_data_device_manager" && data_device_manager_ == nullptr) {
    // 剪贴板 + 拖放的入口（拿它才能 `get_data_device` 建 data_device）。
    wanted = &proto::kwl_data_device_manager;
  } else if (iface == "wp_cursor_shape_manager_v1" && cursor_shape_manager_ == nullptr) {
    // 光标形状（`cursor-shape-v1`，staging）：Wayland 没有“直接设置光标图标”的协议，
    // 这是标准做法——向合成器**要一个命名形状**（default/pointer/text/…），
    // 由它按自己的主题渲染（缩放、高 DPI、主题一致性全都自动对）。
    wanted = &proto::kwp_cursor_shape_manager_v1;
  } else if (iface == "wl_output" && output_ == nullptr) {
    wanted = &proto::kwl_output;
    listener = output_listener();
  }
  if (wanted == nullptr) return;
  // `wl_registry.bind` 是"接口由运行时给"的 new_id：额外要 `interface`(string) 与
  // `version`(uint) 两个**隐式参数**（见生成器注释与官方 `emit_messages`）。
  const proto::Message* message = find_request(proto::kwl_registry, "bind");
  if (message == nullptr) return;
  Args args;
  const auto usable_version = static_cast<std::uint32_t>(
      std::min(version, static_cast<std::uint32_t>(wanted->version)));
  args.u(name).str(interface).u(usable_version).new_id();
  WlProxy* bound = marshal(registry_, proto::kwl_registry, message, wanted, usable_version, args);
  if (bound == nullptr) return;
  if (listener != nullptr) {
    (void)wayland_library().proxy_add_listener(bound, listener, this);
  }
  if (iface == "wl_compositor") compositor_ = bound;
  else if (iface == "wl_shm") shm_ = bound;
  else if (iface == "xdg_wm_base") xdg_wm_base_ = bound;
  else if (iface == "zxdg_decoration_manager_v1") decoration_manager_ = bound;
  else if (iface == "wp_fractional_scale_manager_v1") fractional_scale_manager_ = bound;
  else if (iface == "wl_seat") seat_ = bound;
  else if (iface == "wl_data_device_manager") data_device_manager_ = bound;
  else if (iface == "wp_cursor_shape_manager_v1") cursor_shape_manager_ = bound;
  else if (iface == "wl_output") output_ = bound;
  // data_device_manager 后到时，seat 可能已经就绪——所以两边都要试。
  if (iface == "wl_data_device_manager" || iface == "wl_seat") ensure_data_device();
}

void WaylandBackend::on_shm_format(std::uint32_t format) {
  // 优先 XRGB8888（不透明 32 位，几乎所有合成器都支持）
  if (format == kWlShmFormatXrgb8888) shm_format_ = format;
}

void WaylandBackend::on_wm_base_ping(std::uint32_t serial) {
  // `xdg_wm_base.ping`：合成器探活，**必须**用 `pong` 回应，否则它认为客户端无响应
  const proto::Message* message = find_request(proto::kxdg_wm_base, "pong");
  if (message == nullptr) return;
  Args args;
  args.u(serial);
  (void)marshal(xdg_wm_base_, proto::kxdg_wm_base, message, nullptr, 0, args);
  (void)flush();
}

void WaylandBackend::on_xdg_surface_configure(std::uint32_t serial) {
  // xdg-shell 握手：收到 configure 必须 `ack_configure`，之后才能 attach 缓冲。
  const proto::Message* message = find_request(proto::kxdg_surface, "ack_configure");
  if (message != nullptr) {
    Args args;
    args.u(serial);
    (void)marshal(xdg_surface_, proto::kxdg_surface, message, nullptr, 0, args);
  }
  xdg_configured_ = true;
}

void WaylandBackend::on_toplevel_configure(std::int32_t width, std::int32_t height,
                                           WlArray* states) {
  // 尺寸：0/0 表示"你自己定"（保持当前逻辑尺寸）。带宽高的是 **window geometry 坐标**
  // 即 surface-local 逻辑像素（不是帧缓冲物理像素）。
  //
  // ⚠ 合成器**有权不听**：它给的尺可能与请求不同（用户手工拉边、平铺策略、
  // 或我们请求的尺寸超出 `configure_bounds`）。那就是真实的窗口尺寸——
  // 必须采纳，否则画布/命中区与实际窗口不一致（后面所有坐标都错）。
  // 旧代码在这里不区分「用户/合成器改的」与「我们请求的」，于是两者一模一样时
  // 就静默走“没变”分支——而那些情况下的错误尺寸已经先被写进 `configure_*` 了。
  // ## 首个 configure 后 **立即** 锁定目标尺寸（2026-11-29 实测定论）
  //
  // 实测三条事实拼起来才看清这个时序：
  //
  // 1. `configure_bounds` 在**首个 `xdg_surface.configure` 之后**才到
  //    （建窗那一刻 `bounds=0x0`，3ms 后才有值）；
  // 2. 但**建窗时锁对尺寸，GNOME 接受**（`--st-width 1469 --st-height 832` 实测 configure 就是它）；
  // 3. 而**一旦 lock 过（min==max=请求值），之后再改一律被忽略**
  //    （试过直接改 min/max、只改 min、先解除再设，回的全是原值）。
  //
  // 所以唯一有效的时机就是**这里**：首个 configure 到达、`configure_*` 还没被
  // 写进逻辑尺寸之前——此刻还没锁过任何东西，也刚好拿到了 bounds。
  //
  // 旧实现把这个时机给了“用请求值锁死”（1280×720 写死），于是默认启动永远是
  // 1280×720，占屏 83%，与同屏原生应用不成比例（用户报“不只是字体小”）。
  if (pending_work_area_fit_ && !work_area_fitted_ && configure_bounds_width_ > 0 &&
      configure_bounds_height_ > 0) {
    work_area_fitted_ = true;
    const math::Size min_size = min_logical_size();
    const auto want_w = static_cast<int>(std::lround(static_cast<double>(
        std::max(min_size.width, static_cast<float>(configure_bounds_width_) * 0.92f))));
    const auto want_h = static_cast<int>(std::lround(static_cast<double>(
        std::max(min_size.height, static_cast<float>(configure_bounds_height_) * 0.92f))));
    if (want_w > 0 && want_h > 0) {
      ST_LOG_INFO("首个 configure 后锁定目标尺寸：{}×{}（bounds {}×{}）", want_w, want_h,
                  configure_bounds_width_, configure_bounds_height_);
      apply_size_constraints(want_w, want_h);
      size_locked_ = true;
      // 本帧不采纳 `width/height`（那是请求值/0），改用目标值上屏；
      // 合成器会在下一轮 configure 里回同值（实测接受）。
      configure_width_ = want_w;
      configure_height_ = want_h;
    }
  }
  if (width > 0 && height > 0) {
    configure_width_ = width;
    configure_height_ = height;
  }
  // 状态位（`xdg_toplevel.state`）：1=maximized 2=fullscreen 3=resizing 4=activated
  bool maximized = false;
  if (states != nullptr && states->data != nullptr && states->size > 0) {
    const auto* values = static_cast<const std::uint32_t*>(states->data);  // lint-allow: L6
    const std::size_t count = states->size / sizeof(std::uint32_t);
    for (std::size_t index = 0; index < count; ++index) {
      if (values[index] == 1) maximized = true;
    }
  }
  maximized_ = maximized;
  if (configure_width_ > 0 && configure_height_ > 0) {
    const int previous_w = surface_width_;
    const int previous_h = surface_height_;
    // ## 只记 **surface-local**，逻辑视口交给 `sync_buffers_to_client` 算
    //
    // 旧实现直接把 configure 写进 `logical_*_`——那在“无页内缩放”时恰好相等，
    // 于是看不出错；一旦页内缩放（zoom_ ≠ 1），逻辑视口 = surface × zoom_，
    // 而这里会把 zoom 抹掉（表现为“拉一下窗口，页面缩放就没了”）。
    surface_width_ = configure_width_;
    surface_height_ = configure_height_;
    size_dirty_ = true;
    (void)sync_buffers_to_client();
    // 尺寸真变了才驱动重绘（与 X11 的 ConfigureNotify 同姿态：拖动/缩放在合成器侧
    // 是模态的，主循环可能被堵住，这里是唯一的执行机会）。
    const bool changed = configure_width_ != previous_w || configure_height_ != previous_h;
    // ⚠ 首次 configure（`previous_* == 0`）也算“变了”：窗口刚拿到真实尺寸，
    // 日志与首帧都要据此走一遍（旧实现在这里也会重绘，不要因重写而漏掉）。
    if ((changed || previous_w == 0 || previous_h == 0) && repaint_ != nullptr && !resizing_) {
      resizing_ = true;
      repaint_();
      resizing_ = false;
    }
  }
}

void WaylandBackend::on_toplevel_close() {
  // 合成器要求关闭（用户点了它的关闭按钮/快捷键）——与应用内 request_close 同一条路
  close_requested_ = true;
}

void WaylandBackend::on_toplevel_configure_bounds(std::int32_t width, std::int32_t height) {
  // `configure_bounds`（v4+）= 合成器告诉客户端“窗口尺寸建议不要超过这个”。
  // 这就是 Wayland 世界的**工作区**：多屏、缩放、Dock 全部已由合成器算完，
  // 客户端不需要再读显示器几何（也读不到）。
  //
  // 为何必须接：旧代码把这个事件丢掉，于是 `work_area_logical()` 只能返回
  // “当前窗口尺寸”——`fit_window_to_work_area` 于是把自己的尺寸当成工作区，
  // 铺开 92% 变成了“把窗口缩到自身的 92%”（每次启动都莫名小一圈），
  // 且 `set_size`（启动卡缩窗）根本没有工作区可用。
  //
  // ⚠ 语义细节：宽/高为 0 表示“该方向无约束”（不是 0 尺寸）。
  if (width > 0 && height > 0) {
    const bool first_bounds = configure_bounds_width_ <= 0 || configure_bounds_height_ <= 0;
    configure_bounds_width_ = width;
    configure_bounds_height_ = height;
    // ## bounds 首次到达时补做“铺开工作区”（2026-11-29 实测缺陷）
    //
    // 建窗那一刻 `configure_bounds` **还没来**（它由合成器在首个 configure 后发），
    // 于是 `fill_work_area_on_create` 那条路明明想铺开，却 `have_work == false`，
    // 只能把尺寸锁在**请求值**（如 1280×720）。等 bounds 到了，
    // `fit_window_to_work_area` 确实算出了 92%（1351×765）并调了 `set_size`，
    // 但实测**合成器不理会 min==max 的扩大请求**（回的 configure 仍是 1280×720）。
    //
    // 实测症状：零参数启动后窗口占屏 83%×83%，而所有测试都传了固定尺寸
    // ——所以这条只在“默认启动”上暴露（与 §A 的 Xwayland 问题是两个独立缺陷，
    // 两个都在“默认启动”这条无人测的路径上）。
    //
    // 修法：bounds 首次到达且当初没铺开时，现在补一次。此时尺寸还是“未锁”的，
    // 约束能被合成器正常接受。
    if (first_bounds && fill_work_area_requested_ && !work_area_fitted_) {
      // ## **不在这里锁尺寸**，只记下意图（2026-11-29 实测时序）
      //
      // 实测顺序（GNOME 46，零参数启动，反复验证过）：
      //
      // ```
      // toplevel 创建 -> bounds 到达 (1469×832) -> toplevel.configure(0,0)
      //                                            -> toplevel.configure(1280×720)
      // ```
      //
      // bounds **早于**首个 configure。而尺寸约束在“首个 configure 之前”发出
      // 是无效的（实测：在这里锁 1351×765，回的仍是 1280×720）——
      // xdg-shell 的尺寸意图必须在客户端已开始响应 configure 之后才有意义。
      //
      // 所以在建窗时锁、或在这里锁，**都不行**。正确时机是 `on_toplevel_configure`：
      // 首个 configure 到达后、`configure_*` 还没被写进逻辑尺寸那一瞬。
      pending_work_area_fit_ = true;
    }
  }
}

void WaylandBackend::on_buffer_release(WlProxy* buffer) {
  for (ShmBuffer& item : buffers_) {
    if (item.buffer == buffer) {
      item.busy = false;
      return;
    }
  }
}

void WaylandBackend::on_decoration_configure(std::uint32_t mode) {
  // 合成器回报它**实际接受**的模式（可能与我们请求的 client_side 不同）——
  // 不覆盖我们的决定（自绘窗框是框架契约），但记一条日志便于排查外观差异。
  if (mode != 1) {
    ST_LOG_WARN("wayland: 合成器未接受 client_side 装饰（mode={}）——可能仍会画服务端标题栏",
                mode);
  }
}

void WaylandBackend::on_frame_callback_done(WlProxy* proxy) {
  const WaylandApi& api = wayland_library();
  if (frame_callback_ == proxy) {
    api.proxy_destroy(frame_callback_);
    frame_callback_ = nullptr;
  }
}

void WaylandBackend::on_preferred_buffer_scale(std::int32_t factor) {
  // 优先级高于 `wl_output.scale`：它表达的是“这块 surface 该用几倍渲染”。
  // 显式 `--st-scale` 仍完全接管。
  if (explicit_scale_ || factor <= 0) return;
  server_scale_ = static_cast<float>(factor);
  if (scale_ == server_scale_) return;
  // 与 `on_output_scale` 走**同一条**路径（2026-11-29 统一）。
  // 旧写法只置 `size_dirty_`，靠下一帧的 `sync_buffers_to_client` 重建画布——
  // 但那条路**不发 `set_buffer_scale`**，于是合成器仍按旧倍率解释新尺寸缓冲，
  // 结果是“缓冲变了、呈现倍率没变”的错位。
  (void)set_device_scale(server_scale_);
  size_dirty_ = true;
  if (repaint_ != nullptr) repaint_();
}

void WaylandBackend::on_fractional_preferred_scale(std::uint32_t scale_120) {
  // `wp_fractional_scale_v1.preferred_scale`：参数以 **120 分之一**为单位
  // （150 = 1.25，180 = 1.5，240 = 2.0）。
  //
  // 这是非整数缩放下**唯一**的通知渠道：`wl_output.scale` 只能说整数倍，
  // 所以 GNOME 把用户设的 1.25/1.5 发在这里（上一版完全没 bind 这条协议，
  // 于是“运行中改缩放界面不跟随”只能重启才好）。
  if (scale_120 == 0) return;
  if (explicit_scale_) return;  // 显式 --st-scale 接管（与其它两条信号同一条规则）
  // ## 为什么不靠“谁先到”判（前几版的错误方向，留档免得再走回去）
  //
  // 曾经花了几轮去比对 `wl_output.scale` 与 `preferred_scale` 的到达先后
  // （实测到两种相位：1.25→2.0 时整数先到；2.0→1.25 时只有分数到），
  // 并据此写了“按时间差判谁是残留值”的分支。**那是错的**：两者不是同一个量的
  // 两次测量，而是两个不同含义的信号（见下面那段），按时间判只会对一半相位对。
  const auto fractional = static_cast<float>(scale_120) / 120.0f;
  if (fractional <= 0.0f) return;
  fractional_seen_ = true;
  fractional_scale_value_ = fractional;
  // ## 真值规则：**`preferred_scale` 就是这块 surface 的真值**（2026-11-29 实测定论）
  //
  // 前几版一直在纠结“`wl_output.scale` 与 `preferred_scale` 谁新”——那是错的。
  // 两者的**语义**不同，不是两份互相竞争的测量值：
  //
  //   - `wl_output.scale` = 合成器希望的**整数倍率上限**（分数缩放下只能取向上取整：
  //     系统 1.25 报 2、1.5 报 2）——它是给“只会整数缩放的客户端”的兼容值；
  //   - `preferred_scale` = 这块 surface **实际应该按几倍渲染**（150=1.25、180=1.5、240=2.0）。
  //
  // 实测坐实（系统 1.5）：`wl_output.scale(2)` 与 `preferred_scale(180)` 同时到；
  // 若按 `wl_output.scale` 定 2.0，界面就被放大成大一号——截图可见：窗口内部
  // 整体变大而窗口矩形不变 → **右侧/下方露出一大片别的窗口**，
  // 或反之（按 2.0 渲染而系统按 1.5 缩回 → 内容变小、字发糊）。
  //
  // 所以：**只要收到过 `preferred_scale`，就以它为准**，不再拿 `wl_output.scale`
  // 去覆盖（`on_output_scale` 那边有对应的“已被分数协议接管”判据）。
  fractional_seen_ = true;
  if (std::abs(fractional - scale_) <= 0.01f) return;
  // ## 走 `apply_system_scale`（2026-11-29 拆分两条 DPI 路径）
  //
  // 合成器发来的缩放是**系统缩放**：它要的是“一切变大、布局不变”，
  // 而不是页内缩放那条（“元素变大、视野变小”）。旧实现两者共用一个入口，
  // 于是改系统缩放会走错语义（视野跟着变小）。
  (void)apply_system_scale(fractional);
  size_dirty_ = true;
  if (repaint_ != nullptr) repaint_();
}

void WaylandBackend::on_seat_capabilities(std::uint32_t capabilities) {
  // `wl_seat.capability`：1=pointer 2=keyboard 4=touch
  const bool has_pointer = (capabilities & 1U) != 0;
  const bool has_keyboard = (capabilities & 2U) != 0;
  const WaylandApi& api = wayland_library();
  const auto make = [&](const char* request, const proto::Interface* interface,
                        void (**listener)(void)) -> WlProxy* {
    const proto::Message* message = find_request(proto::kwl_seat, request);
    if (message == nullptr) return nullptr;
    Args args;
    args.new_id();
    WlProxy* created = marshal(seat_, proto::kwl_seat, message, interface, interface->version, args);
    if (created != nullptr && listener != nullptr) {
      (void)api.proxy_add_listener(created, listener, this);
    }
    return created;
  };
  if (has_keyboard && keyboard_ == nullptr) {
    keyboard_ = make("get_keyboard", &proto::kwl_keyboard, keyboard_listener());
  } else if (!has_keyboard && keyboard_ != nullptr) {
    api.proxy_destroy(keyboard_);
    keyboard_ = nullptr;
  }
  if (has_pointer && pointer_ == nullptr) {
    pointer_ = make("get_pointer", &proto::kwl_pointer, pointer_listener());
  } else if (!has_pointer && pointer_ != nullptr) {
    api.proxy_destroy(pointer_);
    pointer_ = nullptr;
  }
  // 剪贴板（`wl_data_device`）：它由 **wl_data_device_manager + wl_seat** 共同建出来，
  // 因此必须等 seat 就绪。两个全局到齐的时机不固定（registry 事件顺序不定），
  // 所以两边都试：谁后到就由谁触发。
  ensure_data_device();
}

/// 建 `wl_data_device`（剪贴板通道）。幂等：已建过直接返回。
void WaylandBackend::ensure_data_device() {
  if (data_device_ != nullptr) return;
  if (data_device_manager_ == nullptr || seat_ == nullptr) return;
  const proto::Message* message = find_request(proto::kwl_data_device_manager, "get_data_device");
  if (message == nullptr) return;
  Args args;
  args.new_id().obj(seat_);
  data_device_ = marshal(data_device_manager_, proto::kwl_data_device_manager, message,
                         &proto::kwl_data_device, proto::kwl_data_device.version, args);
  if (data_device_ == nullptr) return;
  (void)wayland_library().proxy_add_listener(data_device_, data_device_listener(), this);
  clipboard_ready_ = true;
  ST_LOG_INFO("wayland 剪贴板通道就绪（wl_data_device 已建）");
  (void)flush();
}

void WaylandBackend::on_keyboard_keymap(std::uint32_t format, std::int32_t fd, std::uint32_t size) {
  if (format != kWlKeyboardKeymapFormatXkbV1 || fd < 0) {
    if (fd >= 0) ::close(fd);
    return;
  }
  // keymap 通过 fd 传来（NUL 结尾的 xkb 文本）；映射后即可关闭 fd。
  // ⚠ 必须 `munmap` 而不是 `free`——这是映射，不是堆分配。
  void* mapped = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
  if (mapped == MAP_FAILED) {
    ::close(fd);
    return;
  }
  const XkbApi& xkb = xkb_library();
  if (xkb.handle != nullptr) {
    if (xkb_context_ == nullptr) xkb_context_ = xkb.context_new(kXkbContextNoFlags);
    if (xkb_context_ != nullptr) {
      void* keymap =
          xkb.keymap_new_from_string(xkb_context_, static_cast<const char*>(mapped),
                                     kXkbKeymapFormatTextV1, 0);
      if (keymap != nullptr) {
        if (xkb_state_ != nullptr) xkb.state_unref(xkb_state_);
        if (xkb_keymap_ != nullptr) xkb.keymap_unref(xkb_keymap_);
        xkb_keymap_ = keymap;
        xkb_state_ = xkb.state_new(keymap);
      } else {
        ST_LOG_WARN("wayland: xkb keymap 解析失败（键盘退化为仅键码）");
      }
    }
  } else {
    ST_LOG_WARN("wayland: 未探测到 libxkbcommon（键盘退化为仅键码）");
  }
  ::munmap(mapped, size);
  ::close(fd);
}

void WaylandBackend::on_keyboard_key(std::uint32_t serial, std::uint32_t key, std::uint32_t state) {
  last_input_serial_ = serial;
  ui::Event event;
  event.kind = state == 1 ? ui::EventKind::KeyDown : ui::EventKind::KeyUp;
  // Wayland 的键码 = evdev keycode + 8（xkb 的约定）
  const std::uint32_t keycode = key + 8;
  const XkbApi& xkb = xkb_library();
  std::uint32_t keysym = 0;
  if (xkb.handle != nullptr && xkb_state_ != nullptr) {
    keysym = xkb.state_key_get_one_sym(xkb_state_, keycode);
  }
  event.key = key_name_from_keysym(keysym);
  apply_modifiers(event);
  events_.push_back(std::move(event));
  if (state == 1 && xkb.handle != nullptr && xkb_state_ != nullptr) {
    // 文本输入走 xkb（与 X11 的 `XLookupString` 对应）：比自己按 keysym 拼正确得多，
    // 中文/日文输入法与重音组合键都靠它。
    char buffer[64] = {};
    const int length = xkb.state_key_get_utf8(xkb_state_, keycode, buffer, sizeof(buffer));
    if (length > 0) {
      ui::Event text;
      text.kind = ui::EventKind::TextInput;
      text.text.assign(buffer, static_cast<std::size_t>(length));
      if (!text.text.empty() && static_cast<unsigned char>(text.text[0]) >= 32) {
        apply_modifiers(text);
        events_.push_back(std::move(text));
      }
    }
  }
}

void WaylandBackend::on_keyboard_modifiers(std::uint32_t depressed, std::uint32_t latched,
                                           std::uint32_t locked, std::uint32_t group) {
  depressed_ = depressed;
  latched_ = latched;
  locked_ = locked;
  group_ = group;
  const XkbApi& xkb = xkb_library();
  if (xkb.handle != nullptr && xkb_state_ != nullptr) {
    xkb.state_update_mask(xkb_state_, depressed, latched, locked, 0, 0, group);
  }
}

void WaylandBackend::apply_modifiers(ui::Event& event) const {
  // xkb 的修饰位序与 X11 的 state 位不同（Shift=0, Lock=1, Control=2, Mod1=3, Mod4=6）
  const std::uint32_t effective = depressed_ | latched_ | locked_;
  event.shift = (effective & kXkbModShift) != 0;
  event.ctrl = (effective & kXkbModControl) != 0;
  event.alt = (effective & kXkbModAlt) != 0;
  event.meta = (effective & kXkbModMeta) != 0;
}

void WaylandBackend::on_pointer_enter(std::uint32_t serial, std::int32_t sx, std::int32_t sy) {
  last_input_serial_ = serial;
  pointer_inside_ = true;
  last_pointer_x_ = sx;
  last_pointer_y_ = sy;
  ui::Event event;
  event.kind = ui::EventKind::HoverIn;
  event.position = to_logical(sx, sy);
  apply_modifiers(event);
  events_.push_back(std::move(event));
}

void WaylandBackend::on_pointer_leave() {
  // **窗口级**指针离开：发 WindowLeave（UiRoot 清 hover/光标/合并移动）。
  // 旧实现这里是空的——Wayland 下指针滑出后悬浮与光标永久卡在最后命中的元素上。
  // （`pointer_inside_` 是合成器光标协议的输入侧状态，与本事件互不替代。）
  pointer_inside_ = false;
  ui::Event event;
  event.kind = ui::EventKind::WindowLeave;
  events_.push_back(std::move(event));
}

void WaylandBackend::on_pointer_motion(std::int32_t sx, std::int32_t sy) {
  last_pointer_x_ = sx;
  last_pointer_y_ = sy;
  ui::Event event;
  event.kind = ui::EventKind::MouseMove;
  event.position = to_logical(sx, sy);
  apply_modifiers(event);
  events_.push_back(std::move(event));
}

void WaylandBackend::on_pointer_button(std::uint32_t serial, std::uint32_t button,
                                       std::uint32_t state) {
  last_input_serial_ = serial;
  // Wayland 的按钮码是 Linux evdev 码：0x110=左 0x111=右 0x112=中。
  // 框架侧与 Win32 对齐：1=左 2=右 3=中（**顺序不同**，必须换算）。
  int code = 1;
  switch (button) {
    case kBtnLeft: code = 1; break;
    case kBtnRight: code = 2; break;
    case kBtnMiddle: code = 3; break;
    default: code = static_cast<int>(button); break;
  }
  const bool pressed = state == 1;
  ui::Event event;
  event.kind = pressed ? ui::EventKind::MouseDown : ui::EventKind::MouseUp;
  event.position = to_logical(last_pointer_x_, last_pointer_y_);
  event.button = code;
  apply_modifiers(event);
  if (pressed) {
    // 双击/三击：与 X11 后端同一套自算逻辑（Wayland 也没有 Win32 的 `CS_DBLCLKS`）。
    // 判据收在 `detail::ClickStreak`（三个后端共用一份，见该头文件）。
    const double at_ms = static_cast<double>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count()) /
                         1000.0;
    if (code == 1) {
      left_clicks_.press(at_ms, event.position, click_config());
    } else {
      left_clicks_.reset();   // 其它键打断了左键连击
    }
  }
  events_.push_back(std::move(event));
  if (!pressed && code == 1) {
    // 与 win32/x11 同一份事件序列（Down → Up → **恰好一条**点击族）：`Element::activate()`
    // 只在 `UiRoot::dispatch` 的 `Click` 分支里被调用——只发 Down/Up 会让按钮
    // "有按压效果但点了没反应"。
    ui::Event click;
    click.kind = left_clicks_.click_kind();
    click.position = to_logical(last_pointer_x_, last_pointer_y_);
    click.button = 1;
    click.click_count = left_clicks_.count() > 0 ? left_clicks_.count() : 1;
    apply_modifiers(click);
    events_.push_back(std::move(click));
  }
}

void WaylandBackend::on_pointer_axis(std::uint32_t axis, std::int32_t value) {
  ui::Event event;
  event.kind = ui::EventKind::Wheel;
  event.position = to_logical(last_pointer_x_, last_pointer_y_);
  apply_modifiers(event);
  // `wl_pointer.axis` 的值是 wl_fixed（8.8 定点）；正值 = **向下/向右**滚
  //（`wayland.xml` 里 axis 的正方向定义）。而 `Event::wheel_delta` 的约定是
  // **向上为正 / 向下为负**——所以这里取负（与 X11 后端 button 4/5 的映射同源）。
  const float delta = -static_cast<float>(value) / 256.0f;
  event.wheel_delta = delta;
  (void)axis;  // 水平/垂直都用同一个字段表达（框架侧口径，与 X11 一致）
  events_.push_back(std::move(event));
}

void WaylandBackend::on_output_scale(std::int32_t factor) {
  if (factor <= 0) return;
  // ⚠ **必须真的应用，不能只记下**（2026-11-29 修的真缺陷）。
  //
  // `wl_output.scale` 会在**运行中**变：用户在 GNOME 设置里改缩放、把窗口拖到
  // 另一块不同缩放的屏幕、热插拔显示器——合成器都会重发这个事件。
  // 旧实现只写了 `server_scale_` 这一个“备查变量”，界面据此**永远不跟随**：
  // 缩放从 2 改成 1 后，缓冲仍按 2 倍分配，而 `set_buffer_scale` 也停在 2，
  // 于是合成器把 2 倍大的缓冲当成 2 倍窗口 → 界面显得小一号、字变糊、
  // 命中区错位；改成 1→2 则相反（界面被放大一倍、超出工作区被裁）。
  //
  // 启动时那条路径（`create_window` 里 `scale_ = server_scale_`）本来就是对的，
  // 缺的正是运行中这一条——两者必须同一口径。
  server_scale_ = static_cast<float>(factor);
  if (explicit_scale_) return;  // 显式 `--st-scale` 完全接管（与启动期同一条规则）
  // ## 分数缩放接管后，整数信号不再覆盖（2026-11-29 实测定论）
  //
  // `wl_output.scale` 是**整数上限**（系统 1.5 时它报 2），而 `preferred_scale`
  // 才是真值（180 = 1.5）。两条事件在切缩放时会同时到，若让整数值后到就覆盖，
  // 系统 1.5 会被当成 2.0——截图可见：窗口内部整体放大而窗口矩形不变，
  // 右侧/下方露出一大片别的窗口。
  //
  // 所以：一旦收到过 `preferred_scale`，就不再让 `wl_output.scale` 定值；
  // 它只在“拿不到分数协议”（老合成器 / 未 bind 成功）时充当兼底。
  if (fractional_seen_) return;
  if (std::abs(scale_ - server_scale_) <= 0.01f) return;
  // 换缩放 = 换整块缓冲尺寸，且要让合成器知道新的 `buffer_scale`。
  // **走 `apply_system_scale`**（2026-11-29 拆分两条 DPI 路径）：合成器发来的
  // 是系统缩放（“一切变大、布局不变”），不是页内缩放（“元素变大、视野变小”）。
  // 它内部统一负责重建画布/缓冲/`set_buffer_scale`/`set_window_geometry` 四件事。
  (void)apply_system_scale(server_scale_);
  size_dirty_ = true;
  // 告诉上层“界面尺寸变了”：驱动一次重绘，否则新尺寸的画布要等下一次别的原因
  // 才会被画（表现为“改了缩放后窗口停在上一个缩放的内容上，回一下才正常”）。
  if (repaint_ != nullptr) repaint_();
}

auto WaylandBackend::to_logical(std::int32_t sx, std::int32_t sy) const -> math::Point {
  // ## 换算方向：surface-local → 逻辑 是**乘** `zoom_`（不是除）
  //
  // 协议铁律：`wl_pointer` 给的 `sx/sy` 是 **surface-local 坐标**。而我们定义的
  //
  //     UI 逻辑视口 U = L × zoom_     （zoom_ = S / d，见 `sync_buffers_to_client`）
  //
  // 于是同一个相对位置要满足：
  //
  //     sx / L = 逻辑x / U   ⇒   逻辑x = sx × (U / L) = sx × zoom_
  //
  // ## 为何不是除（本轮改回的一个真缺陷，由 `linux_backend_parity_check` 抳到）
  //
  // 我先写成了 `sx / zoom_`，并把注释写得振振有词（“把窗口中间那一点换到逻辑坐标”）。
  // 实测（页内放大一档，surface 800、逻辑 640）算出 **1000**，而正确答案是 640：
  // 乘与除的方向刚好反了。这种错在 `zoom == 1` 时**完全不可见**（两边都是恒等），
  // 只有“页内缩放 + 真实指针”同时成立才暴露——所以必须由工具拓住。
  //
  // ## 为何不再“从缓冲现算”（旧写法）
  //
  // 旧实现算 `(缓冲 / 声明) / 逻辑`——三个量都是它自己接的口径，
  // 一对不上就自己打自己（历史上在 `scale_` / `buffer_scale_` / 恒等之间反复改）。
  // 现在三个量都在 `sync_buffers_to_client` 里一次算出来，这里只需一个比率。
  const float factor = zoom_ > 0.0f ? zoom_ : 1.0f;
  return math::Point{static_cast<float>(sx) * factor, static_cast<float>(sy) * factor};
}

void WaylandBackend::teardown() {
  const WaylandApi& api = wayland_library();
  release_buffers();
  if (display_ == nullptr) return;
  const auto drop = [&](WlProxy*& proxy) {
    if (proxy != nullptr) {
      api.proxy_destroy(proxy);
      proxy = nullptr;
    }
  };
  const XkbApi& xkb = xkb_library();
  if (xkb.handle != nullptr) {
    if (xkb_state_ != nullptr) xkb.state_unref(xkb_state_);
    if (xkb_keymap_ != nullptr) xkb.keymap_unref(xkb_keymap_);
    if (xkb_context_ != nullptr) xkb.context_unref(xkb_context_);
  }
  xkb_state_ = nullptr;
  xkb_keymap_ = nullptr;
  xkb_context_ = nullptr;
  drop(frame_callback_);
  drop(decoration_);
  drop(xdg_toplevel_);
  drop(xdg_surface_);
  drop(surface_);
  drop(keyboard_);
  drop(pointer_);
  drop(seat_);
  drop(output_);
  drop(decoration_manager_);
  drop(xdg_wm_base_);
  drop(shm_);
  drop(compositor_);
  drop(registry_);
  api.display_disconnect(display_);
  display_ = nullptr;
  canvas_.reset();
}

}  // namespace

/// 工厂入口（声明见 `shell.hpp`；与 `create_x11_backend`/`create_win32_backend` 同形）。
///
/// 两道判据缺一不可，且**必须与 X11 侧对称**：
/// · 库不在 → 失败（本机根本没有这条路）；
/// · 库在但 `WAYLAND_DISPLAY` 未设 → **也要失败**。
///   只查库就会返回一个“建窗必然失败”的桩对象，而调用方看到的是
///   “后端可用”——`platform_backends_report_unavailable_honestly` 就是钉这个的
///   （实测：无显示服务的容器里本分支曾直接第三个地返回对象，用例红在
///   `!backend.has_value()`）。X11 侧早就有这道检查（`has_display()`）。
[[nodiscard]] auto create_wayland_backend() -> Result<std::unique_ptr<Backend>> {
  if (!wayland_available()) {
    return unexpected(ErrorCode::Unsupported, "未探测到 libwayland-client");
  }
  if (!has_display()) {
    return unexpected(ErrorCode::Unsupported,
                      "存在 libwayland-client 但无 WAYLAND_DISPLAY 环境变量（非 Wayland 会话）");
  }
  return std::unique_ptr<Backend>(std::make_unique<WaylandBackend>());
}

}  // namespace st::shell

#endif  // !defined(_WIN32)
