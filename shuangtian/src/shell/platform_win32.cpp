// 平台边界：本文件集中封装 Win32 窗口与输入 API（CONVENTIONS §10：系统头/平台宏/char* 边界只在此处）。
//
// Win32 后端的职责：把框架的"逻辑坐标 UI + 物理像素帧缓冲"映射到一个真实窗口上。
//   - 帧缓冲仍是软件光栅器（唯一真相源），本文件只负责**把像素搬到窗口**；
//   - 输入从窗口消息翻译成框架的 `ui::Event`，坐标换算逻辑像素（与协议、脚本同一口径）；
//   - 无窗口系统时（如服务会话）由上层回退 headless，本文件不做降级判断。

// 本文件只在 Windows 目标编译：`src/shell/*.cpp` 的 glob 是所有平台共用的，
// 若不加守卫，Linux/macOS 构建会去包含 `<windows.h>` 直接失败。
// （对比：X11/Wayland 用运行时 dlopen，所以不需要这个守卫。）
#if defined(_WIN32)

// `windows.h` 默认把 `min`/`max` 定义成宏：一旦带上，`std::min`/`std::max` 的调用点
// 会以“C2589 非法标记”报错，与真正原因相隔很远（实测本文件 8 处报错都源于此）。
#define NOMINMAX 1
#include <windows.h>

// DWM（桌面窗口管理器）：窗口外阴影。头文件必须在 `windows.h` 之后。
#include <dwmapi.h>
// `DROPFILES`（CF_HDROP 的内存布局）声明在 **`shlobj.h`**，不在 `shellapi.h`：
// 实测（MinGW 16.2）——`shellapi.h` 只有 `DragAcceptFiles` 这类函数，
// 结构体在 `shlobj.h`。两个都要（前者给函数、后者给结构体）。
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

#include "st/core/error.hpp"
#include "st/core/fs.hpp"
#include "st/core/log.hpp"
#include "st/codec/image.hpp"
#include "st/codec/png.hpp"
#include "st/html/dom.hpp"
#include "st/raster/canvas.hpp"
#include "st/raster/gpu.hpp"
#include "st/raster/simd.hpp"
#include "st/shell/icon_scale.hpp"
#include "st/shell/shell.hpp"
#include "st/ui/core/window_control.hpp"

#include "child_view_geometry.hpp"

#include "click_gesture.hpp"   // 连击计数（三个后端共用一份，见头文件里的实测代价）

namespace st::shell {
namespace {

/// RTF → 纯文本：去掉控制字与分组符号，只留可读内容。
///
/// 框架没有 RTF 解析器（那要一张控制字表 + 字体/颜色表），而这里只需要
/// “粘到普通输入框时能看懂”。所以按 RTF 的语法骨架做一个**保守剔除**：
/// - `\word` 控制字（连同它可能带的参数）连同**后面的一个空格**一起丢掉；
/// - `{\*…}` 目标组（`\*` 开头的可忽略组）整段跳过；
/// - `\'hh` 十六进制字节按 GBK/UTF-8 单字节处理（中文 RTF 常见，解不对也比
///   把 `\'d6\'d0` 原样贴出去好）；
/// - 分组花括号与 `\par`/`\line` 转成换行。
///
/// 不追求完整解码：目标是“能看懂”，而不是“与 Word 逐字一致”（与 `html_to_plain`
/// 同一姿态：它也不做完整 HTML 解码）。
[[nodiscard]] auto rtf_to_plain(std::string_view rtf) -> std::string {
  std::string out;
  out.reserve(rtf.size() / 2);
  const auto is_alpha = [](char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
  };
  const auto is_digit = [](char ch) { return ch >= '0' && ch <= '9'; };
  const auto hex_value = [](char ch) -> int {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
  };
  // `\*` 目标组需要在嵌套里跳过：用栈记“当前这几层里有没有可忽略组”。
  std::vector<bool> skip_stack;
  bool skipping = false;
  for (std::size_t index = 0; index < rtf.size();) {
    const char ch = rtf[index];
    if (ch == '{') {
      skip_stack.push_back(skipping);
      // `{\*` = 可忽略目标组（`\*` 后紧跟控制字）。
      if (!skipping && index + 2 < rtf.size() && rtf[index + 1] == '\\' &&
          rtf[index + 2] == '*') {
        skipping = true;
      }
      ++index;
      continue;
    }
    if (ch == '}') {
      if (!skip_stack.empty()) {
        const bool previous = skip_stack.back();
        skip_stack.pop_back();
        skipping = previous;
      }
      ++index;
      continue;
    }
    if (ch == '\\') {
      std::size_t cursor = index + 1;
      if (cursor >= rtf.size()) break;
      const char symbol = rtf[cursor];
      // `\'hh`：一个字节
      if (symbol == '\'') {
        if (cursor + 2 < rtf.size()) {
          const int high = hex_value(rtf[cursor + 1]);
          const int low = hex_value(rtf[cursor + 2]);
          if (high >= 0 && low >= 0 && !skipping) {
            out.push_back(static_cast<char>(high * 16 + low));
          }
          cursor += 3;
        }
        index = cursor;
        continue;
      }
      // `\\` `\{` `\}`：转义的字面字符
      if (symbol == '\\' || symbol == '{' || symbol == '}') {
        if (!skipping) out.push_back(symbol);
        index = cursor + 1;
        continue;
      }
      // `\word`：控制字 + 可选参数
      if (is_alpha(symbol)) {
        const std::size_t begin = cursor;
        while (cursor < rtf.size() && is_alpha(rtf[cursor])) ++cursor;
        const std::string_view word = rtf.substr(begin, cursor - begin);
        std::int32_t parameter = 0;
        bool has_parameter = false;
        bool negative = false;
        if (cursor < rtf.size() && rtf[cursor] == '-') {
          negative = true;
          ++cursor;
        }
        while (cursor < rtf.size() && is_digit(rtf[cursor])) {
          parameter = parameter * 10 + (rtf[cursor] - '0');
          has_parameter = true;
          ++cursor;
        }
        if (negative) parameter = -parameter;
        // 控制字后面的**一个**空格是分隔符，不属于正文。
        if (cursor < rtf.size() && rtf[cursor] == ' ') ++cursor;
        if (!skipping) {
          if (word == "par" || word == "line" || word == "row") {
            out.push_back('\n');
          } else if (word == "tab") {
            out.push_back('\t');
          } else if (word == "u" && has_parameter && parameter > 0) {
            // `\uNNNN?`：Unicode 码点（UTF-16 单元，后面那个 `?` 是给不支持者的坑）
            const auto code = static_cast<char32_t>(parameter);
            if (code < 0x80) {
              out.push_back(static_cast<char>(code));
            } else if (code < 0x800) {
              out.push_back(static_cast<char>(0xC0 | (code >> 6)));
              out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
            } else {
              out.push_back(static_cast<char>(0xE0 | (code >> 12)));
              out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
              out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
            }
            // 跳过替代字符 `?`（RTF 规范要求 `\uN` 后面跟一个 ASCII 替代）。
            if (cursor < rtf.size() && rtf[cursor] == '?') ++cursor;
          }
          // 其余控制字（字体/颜色/排版命令）一律不产出字符。
        }
        index = cursor;
        continue;
      }
      // `\` 后跟其它符号（如 `\~`）：丢掉符号本身。
      ++index;
      continue;
    }
    if (ch == '\r' || ch == '\n') {   // RTF 的换行只是排版空白
      ++index;
      continue;
    }
    if (!skipping) out.push_back(ch);
    ++index;
  }
  // 收尾：压掉多余空白（RTF 的源码换行不应变成正文的多行）。
  std::string trimmed;
  trimmed.reserve(out.size());
  bool last_space = true;
  for (const char ch : out) {
    const bool space = ch == ' ' || ch == '\t';
    if (space) {
      if (!last_space && !trimmed.empty() && trimmed.back() != '\n') trimmed.push_back(' ');
      last_space = true;
      continue;
    }
    last_space = ch == '\n';
    trimmed.push_back(ch);
  }
  while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\n')) trimmed.pop_back();
  return trimmed;
}

constexpr wchar_t kWindowClass[] = L"ShuangtianWindow";

// ── DWM 外阴影（`CONVENTIONS.md` §10 第 7 条的可视补充）────────────────────────
//
// 去装饰窗口（`WS_POPUP` + 客户区=整窗）**没有系统阴影**：DWM 只给"框架窗口"
// 画阴影，而被我们去掉的正是那个框架。后果不是"少一点装饰"，而是**层次丢失**——
// 浅色桌面上窗口与背景连成一片，边界只能靠自绘的 1px 边框勉强分开，
// 用户的原话是"和其他窗口不区分，没有层次"。
//
// `DwmExtendFrameIntoClientArea` 是**唯一**能让 DWM 重新认为"这窗口有框、要投影"
// 而客户区尺寸不变的手段（实测：客户区 300x200 前后一致）。
// 另外两个副作用必须同时关掉，否则自绘窗框会被系统覆盖：
//   - Win11 给这种窗口画**圆角**（四角裁掉，客户区像素被吃掉）；
//   - 窗内 1px **系统描边**（与自绘边框打架，实测边缘亮度差 33）。
// 两者都用 `DwmSetWindowAttribute` 关（`DWMWA_WINDOW_CORNER_PREFERENCE` /
// `DWMWA_BORDER_COLOR`）。三个调用全设之后实测：阴影峰 19.8（平滑衰减到 0），
// 角点与边缘 Δ ≤ 4.9 ≈ 背景噪声，即"有阴影、无圆角、无描边"。
//
// ⚠ **必须挂在 `WS_THICKFRAME` 上**：无 `WS_THICKFRAME` 的 `WS_POPUP` 窗口
// （不可缩放）即使三个属性全设，阴影仍是 0.0——DWM 不认。所以不可缩放的窗口
// 也得带上 `WS_THICKFRAME`，靠 `WM_GETMINMAXINFO` 把 min == max 锁死尺寸
// （实测：锁死后阴影 19.8，边缘命中 `HTCLIENT`，真的拖不动）。
//
// 失败一律**不致命**：DWM 不可用（远程会话/服务模式/旧系统）时窗口照常工作，
// 只是没有阴影。因此返回值只用于日志，不向上报错。
constexpr DWORD kDwmwaWindowCornerPreference = 33;  // Win11+，未进 mingw 头
constexpr DWORD kDwmwaBorderColor = 34;             // Win11+
constexpr DWORD kDwmColorNone = 0xFFFFFFFE;         // DWMWA_COLOR_NONE
constexpr int kDwmCornerDoNotRound = 1;             // DWMWCP_DONOTROUND
constexpr int kDwmCornerRound = 2;                  // DWMWCP_ROUND
/// 背景磨砂（`DWMWA_SYSTEMBACKDROP_TYPE`，Win11 22H2+；未进 mingw 头）。
///
/// 取值与实测结论见 `Win32Backend::set_backdrop_blur` 的注释：只有 `TRANSIENTWINDOW`
///（Acrylic）能"透出窗口身后那块内容并模糊"，`MAINWINDOW`（Mica）只采桌面壁纸。
constexpr DWORD kDwmwaSystemBackdropType = 38;
constexpr int kDwmBackdropNone = 1;                 // DWMSBT_NONE
constexpr int kDwmBackdropTransient = 3;            // DWMSBT_TRANSIENTWINDOW（Acrylic）

/// 是否让 DWM 画外阴影。`false` 只用于"确实要系统窗框"的宿主与远程会话诊断。
struct ShadowOptions {
  bool enabled{true};
};

/// 给一个**已经建好**的窗口挂上 DWM 外阴影；圆角交给谁画由 `round_corners` 决定。
///
/// `round_corners = true`：让 **DWM 画圆角**（`DWMWCP_ROUND`）。这是圆角能真正
/// 光滑的唯一途径——`SetWindowRgn` 是一位区域，弧上必然有台阶（实测：每行跳
/// 2~3 像素的硬边，零过渡）。DWM 的圆角由合成器做抗锯齿，零成本、无每帧开销。
/// 代价：① 半径由系统决定（Win11 约 8 逻辑像素，不可调）；
///       ② 仅 Win11+ 有效，Win10 上退化为直角（自绘的 `SetWindowRgn` 可以作为
///          兼容补充——两边同时开会让角被裁两次，所以调用方只能选一种）。
///
/// `round_corners = true`（当前默认）：DWM 同时画阴影与圆角。
/// `false`：只画阴影，圆角由自绘 `SetWindowRgn` 负责（DWM 不可用时的退路）。
///
/// 返回 `false` 表示 DWM 不接受（旧系统/无合成/远程会话），调用方只记日志。
[[nodiscard]] auto apply_dwm_window_shadow(HWND window, bool round_corners = true) -> bool {
  if (window == nullptr) return false;
  // ① 触发阴影：1px 的"框架"扩展到客户区。传 0 会关掉阴影，故至少 1。
  const MARGINS margins{1, 1, 1, 1};
  if (::DwmExtendFrameIntoClientArea(window, &margins) != S_OK) return false;
  // ② 圆角：默认关（旧行为：自绘 `SetWindowRgn` 负责）。
  // `round_corners` 时交给 DWM——它能做抗锯齿。
  const int corner = round_corners ? kDwmCornerRound : kDwmCornerDoNotRound;
  (void)::DwmSetWindowAttribute(window, kDwmwaWindowCornerPreference, &corner, sizeof(corner));
  // ③ 关系统描边：否则窗内多一条 1px 系统色边，与自绘边框叠成双线。
  const COLORREF none = kDwmColorNone;
  (void)::DwmSetWindowAttribute(window, kDwmwaBorderColor, &none, sizeof(none));
  return true;
}

[[nodiscard]] auto to_wide(std::string_view utf8) -> std::wstring {
  if (utf8.empty()) return {};
  const int needed =
      ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  if (needed <= 0) return {};
  std::wstring out(static_cast<std::size_t>(needed), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
  return out;
}

[[nodiscard]] auto to_utf8(std::wstring_view wide) -> std::string {
  if (wide.empty()) return {};
  const int needed = ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                           nullptr, 0, nullptr, nullptr);
  if (needed <= 0) return {};
  std::string out(static_cast<std::size_t>(needed), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed,
                        nullptr, nullptr);
  return out;
}

/// `WM_NCHITTEST` 的 `lparam` → **未缩放的屏幕像素**坐标。
///
/// 为什么要手拆而不是用 `GET_X_LPARAM` 宏：那两个宏在 `windowsx.h` 里，带不进 `-Wpedantic`；
/// 而 `LOWORD/HIWORD` 给的是 16 位无符号，直接赋给 `LONG` 会把负坐标（副显示器在主屏左侧）
/// 变成 +65000——于是"在左副屏上点窗口"会落到屏幕外，命中全是 `HTCLIENT`。
[[nodiscard]] constexpr auto hit_point(LPARAM lparam) noexcept -> math::Point {
  const auto raw_x = static_cast<std::int16_t>(static_cast<std::uint16_t>(lparam & 0xFFFFU));
  const auto raw_y =
      static_cast<std::int16_t>(static_cast<std::uint16_t>((lparam >> 16U) & 0xFFFFU));
  return math::Point{static_cast<float>(raw_x), static_cast<float>(raw_y)};
}

/// 窗口边缘/角落（自绘窗框的缩放命中区）——**定义在 `st/ui/core/window_control.hpp`**。
///
/// 为什么不在这里另立一个：判定规则必须只有一份，而**两端都要用它**——后端拿它决定
/// `HT*` 命中码，UI 层（`ui::TitleBar`）拿它决定"这次按下是拖动还是缩放"。依赖方向
/// 决定了落点：`shell.hpp` 已经包含 ui 头，反向包含会成环，所以枚举与纯函数
/// （`ui::WindowEdge` / `ui::resize_edge_at`）住 ui 层，后端包含它并用它。
using ui::WindowEdge;

/// 缩放命中带（逻辑像素）：与 UI 层同一常量（`ui::kWindowResizeBorder`）。
///
/// 自绘窗框的边缘没有系统边框可"看着抓"——太窄会让它变得难用（实测手感阈值 ~6px）；
/// 两端取同一个值，"判定只有一份"才算落实。
constexpr float k_resize_border = ui::kWindowResizeBorder;
/// 最小客户区尺寸（逻辑像素）：窗框要放得下"图标 + 标题 + 三个控制按钮"（约 140px），
/// 再留出正文宽度。低于它时窗框会被裁掉一截，而**窗口一旦比内容还小就再也拖不回来**
/// （边缘落在已画区域之外）——必须靠最小尺寸护栏堵住。
constexpr float k_min_client_width = 240.0f;
constexpr float k_min_client_height = 120.0f;

/// 虚拟键 → 框架键名（与 X11 后端 / 控制通道使用同一套名字，UI 逻辑跨平台一致）。
[[nodiscard]] auto key_name(WPARAM key) -> std::string {
  if (key >= 'A' && key <= 'Z') return std::string(1, static_cast<char>('a' + (key - 'A')));
  if (key >= '0' && key <= '9') return std::string(1, static_cast<char>(key));
  switch (key) {
    case VK_RETURN: return "Enter";
    case VK_ESCAPE: return "Escape";
    case VK_TAB: return "Tab";
    case VK_BACK: return "Backspace";
    case VK_DELETE: return "Delete";
    case VK_SPACE: return "Space";
    case VK_LEFT: return "ArrowLeft";
    case VK_RIGHT: return "ArrowRight";
    case VK_UP: return "ArrowUp";
    case VK_DOWN: return "ArrowDown";
    case VK_HOME: return "Home";
    case VK_END: return "End";
    case VK_PRIOR: return "PageUp";
    case VK_NEXT: return "PageDown";
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT: return "Shift";
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL: return "Control";
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU: return "Alt";
    default: break;
  }
  return {};
}

/// UTF-16 码元 → UTF-8（`WM_CHAR` 可能给到代理对的一半，需按窗口状态成对处理）。
void append_utf8(std::string& out, char32_t code_point) {
  if (code_point <= 0x7F) {
    out.push_back(static_cast<char>(code_point));
  } else if (code_point <= 0x7FF) {
    out.push_back(static_cast<char>(0xC0 | (code_point >> 6)));
    out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
  } else if (code_point <= 0xFFFF) {
    out.push_back(static_cast<char>(0xE0 | (code_point >> 12)));
    out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (code_point >> 18)));
    out.push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
  }
}

/// UTF-16 串 → UTF-8，**正确合成代理对**。
///
/// 为何单独写：`WM_CHAR` 一次只给一个码元，而非 BMP 字符（emoji、部分 CJK 扩展）
/// 需要用**两个码元**拼成一个码点。旧实现把单个码元当码点编码，于是 emoji 会变成
/// 三个字节的乱码（而它看起来只是“某个字坏了”，很难追到输入路径上）。
/// IME 提交的串里这类字符很常见（候选词里带 emoji）。
void append_utf16_as_utf8(std::string& out, std::wstring_view text) {
  for (std::size_t index = 0; index < text.size(); ++index) {
    const auto unit = static_cast<std::uint32_t>(text[index]);
    if (unit >= 0xD800U && unit <= 0xDBFFU && index + 1 < text.size()) {
      const auto low = static_cast<std::uint32_t>(text[index + 1]);
      if (low >= 0xDC00U && low <= 0xDFFFU) {
        const char32_t combined =
            0x10000U + ((unit - 0xD800U) << 10U) + (low - 0xDC00U);
        append_utf8(out, combined);
        ++index;
        continue;
      }
    }
    append_utf8(out, static_cast<char32_t>(unit));
  }
}

// ── 输入法（imm32，**运行时动态加载**）──────────────────────────────────────
//
// 为何不用链接期导入：霜天的窗口后端一直坚持“能零编译期依赖就零依赖”
//（X11/Wayland 也是 `dlopen`），而 imm32 只在 Windows 上存在、且只为输入法候选窗
// 定位这一件事服务。动态加载把它降级成**可选能力**：拿不到就像以前一样工作
//（候选窗位置由系统决定，其余一切正常），而不是整个产物多一条链接依赖。
struct CompositionForm {
  DWORD style{0};
  POINT current_pos{};
  RECT area{};
};

struct CandidateForm {
  DWORD index{0};
  DWORD style{0};
  POINT current_pos{};
  RECT area{};
  RECT exclude{};
};

constexpr DWORD kCfsPoint{0x0002};
/// `CFS_CANDIDATEPOS`（0x0040）：`current_pos` 是**屏幕坐标**，按它钉住候选窗。
constexpr DWORD kCfsCandidatePos{0x0040};
constexpr DWORD kGcsCompStr{0x0008};
constexpr DWORD kGcsCursorPos{0x0080};
constexpr DWORD kGcsResultStr{0x0800};
/// `WM_IME_REQUEST` 的子请求（`wParam`）。
///
/// **现代输入法（搜狗/微软拼音/QQ 拼音）靠它问“光标在哪”**，而
/// `ImmSetCandidateWindow` 是 IMM32 老接口——只做后者时输入法拿不到位置。
///
/// ## 三个值必须与 `imm.h` 逐字一致（2026-11-28 实测修正）
///
/// 旧实现写的是 `{0x0005, 0x0006, 0x0007}`，整体**错位一位**。真值是：
///
/// | 常量 | 真值 | 旧写的 | 后果 |
/// |---|---|---|---|
/// | `IMR_CANDIDATEWINDOW` | **0x0002** | 0x0006 | 输入法问 0x6 时走进了“回填 CANDIDATEFORM”分支 |
/// | `IMR_QUERYCHARPOSITION` | **0x0006** | 0x0005 | 从未被回答 |
/// | `IMR_DOCUMENTFEED` | 0x0007 | 0x0007（碰巧对） | — |
///
/// 错位的后果不是“完全不工作”，而是**静默错位**：输入法问
/// `IMR_QUERYCHARPOSITION`（该回填 `IMECHARPOSITION`，40 字节，含 `pt`/
/// `cLineHeight`/`rcDocument`），而我们按 `CANDIDATEFORM`（28 字节）去写——
/// 字段偏移全错，输入法读到垃圾后**退回自己的推算**。
/// 实测现象：组合窗出现在**窗口水平中央**（而非光标下方），纵向反而是对的
/// （纵向恰好落在两个结构的重叠区）。
constexpr WPARAM kImrCandidateWindow{0x0002};
constexpr WPARAM kImrQueryCharPosition{0x0006};
constexpr WPARAM kImrDocumentFeed{0x0007};
/// `WM_IME_SETCONTEXT` 的 lParam 位：让系统自己画组合窗。
constexpr LPARAM kIscShowUiCompositionWindow{0x80000000L};

/// imm32 的函数指针集合（懒加载一次；`ok` 为假时全部为 null）。
struct ImmApi {
  using GetContext = void*(*)(HWND);
  using ReleaseContext = int (*)(HWND, void*);
  using SetCompositionWindow = int (*)(void*, const CompositionForm*);
  using SetCandidateWindow = int (*)(void*, const CandidateForm*);
  using GetCompositionStringW = long (*)(void*, DWORD, void*, DWORD);

  GetContext get_context{nullptr};
  ReleaseContext release_context{nullptr};
  SetCompositionWindow set_composition_window{nullptr};
  SetCandidateWindow set_candidate_window{nullptr};
  GetCompositionStringW get_composition_string{nullptr};

  [[nodiscard]] auto ok() const noexcept -> bool {
    return get_context != nullptr && set_candidate_window != nullptr &&
           set_composition_window != nullptr;
  }
};

/// 进程级单例（`LoadLibraryW` 只需要一次；失败也记着，不重试）。
auto imm_api() -> const ImmApi& {
  static const ImmApi api = [] {
    ImmApi loaded;
    HMODULE module = ::LoadLibraryW(L"imm32.dll");
    if (module == nullptr) return loaded;
    loaded.get_context = reinterpret_cast<ImmApi::GetContext>(
        reinterpret_cast<void*>(::GetProcAddress(module, "ImmGetContext")));
    loaded.release_context = reinterpret_cast<ImmApi::ReleaseContext>(
        reinterpret_cast<void*>(::GetProcAddress(module, "ImmReleaseContext")));
    loaded.set_composition_window = reinterpret_cast<ImmApi::SetCompositionWindow>(
        reinterpret_cast<void*>(::GetProcAddress(module, "ImmSetCompositionWindow")));
    loaded.set_candidate_window = reinterpret_cast<ImmApi::SetCandidateWindow>(
        reinterpret_cast<void*>(::GetProcAddress(module, "ImmSetCandidateWindow")));
    loaded.get_composition_string = reinterpret_cast<ImmApi::GetCompositionStringW>(
        reinterpret_cast<void*>(::GetProcAddress(module, "ImmGetCompositionStringW")));
    return loaded;
  }();
  return api;
}


class Win32Backend final : public Backend {
 public:
  Win32Backend() = default;
  ~Win32Backend() override {
    // 后台预建线程必须在**任何内部状态被拆**之前收尾：它会写 `gpu_ready_`/`gpu_ok_`
    // 与 `this` 的生命周期绑定。`available()` 本身是进程级 static（可能还要用几十毫秒），
    // 所以这里真的是“等它跑完”，而不是只置个退出标志。
    if (gpu_worker_.joinable()) gpu_worker_.join();
    if (dib_ != nullptr) ::DeleteObject(dib_);
    if (memory_dc_ != nullptr) ::DeleteDC(memory_dc_);
    if (window_ != nullptr) ::DestroyWindow(window_);
    if (icon_large_ != nullptr) ::DestroyIcon(icon_large_);
    if (icon_small_ != nullptr) ::DestroyIcon(icon_small_);
    // **不注销窗口类**（进程级共享资源）。
    //
    // 踩到的坑（2026-12-23，多 App 场景实测）：`class_registered_` 是**每实例**的成员，
    // 而 `kWindowClass` 是**进程级**的全局类名。于是「建 App A -> 建 App B ->
    // 销毁 A」时，A 的析构会把 B 正依赖的窗口类注销掉——B 之后任何
    // `CreateWindowExW`（例如 B 的 WebView、子宿主窗口）都会失败，
    // 而错误报在最远的地方（"窗口创建失败"），根本看不出是 A 的析构干的。
    //
    // 窗口类只占几十字节且随进程消亡，不注销没有任何代价；
    // 而注销的代价是一个只在「多实例 + 特定销毁顺序」下出现的幽灵缺陷。
    // 同文件 `kChildHostClass()` 早就是这个取舍（注册一次、从不注销）。
  }

  [[nodiscard]] auto name() const noexcept -> std::string_view override { return "win32"; }
  [[nodiscard]] auto headless() const noexcept -> bool override { return false; }
  [[nodiscard]] auto close_requested() const noexcept -> bool override { return close_requested_; }

  // —— 自绘窗框所需的窗口控制（契约见 `shell.hpp`）——
  //
  // 实现方式一律走**系统原语**而不是自己重造：拖动/缩放交给 `WM_NCLBUTTONDOWN` 的模态
  // 循环（Aero Snap、双屏间拖动、贴边吸附全部随之生效），最小化/最大化交给 `ShowWindow`。
  // 自己算窗口位置看似简单，实则要重实现吸附、多显示器 DPI 变化、任务栏避让——那是纯亏。
  [[nodiscard]] auto supports_window_control() const noexcept -> bool override {
    return window_ != nullptr;
  }

  [[nodiscard]] auto minimize() -> Status override {
    if (window_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");
    ::ShowWindow(window_, SW_MINIMIZE);
    return ok();
  }

  /// 从最小化/后台/隐藏恢复到前台并取得焦点。
  ///
  /// 两步都必须做，且顺序有讲究：
  /// - `SW_RESTORE` 先解除最小化（否则 `SetForegroundWindow` 对最小化窗口无效）；
  ///   **隐藏（SW_HIDE，托盘常驻）窗口还要先 `SW_SHOW`**——SW_HIDE 不是最小化，
  ///   `IsIconic` 不认它，光 SW_RESTORE 不会让它重新出现。
  /// - 把焦点拿过来：**单靠 `SetForegroundWindow` 不够**（见下）。
  ///
  /// ## Windows 前台锁：为什么这里要做三层
  ///
  /// `SetForegroundWindow` 只对「当前已在前台」或「由用户输入触发」的进程生效。
  /// 相期的两种调用方处境完全不同：
  ///
  /// | 调用方 | 有用户输入？ | 直接 SetForegroundWindow |
  /// |---|---|---|
  /// | 托盘点击 | 有（鼠标） | 能成功 |
  /// | **弹卡（WS 推来的新卡片）** | **没有** | **被拒 → 只闪任务栏** |
  ///
  /// 实测就是这个现象：来了待办卡，任务栏图标亮一下，窗口留在后面。
  /// 「要紧的事要弹到人眼前」是这个应用的**全部价值**，所以不能接受“只闪一下”。
  ///
  /// 三层依次尝试（前一层成功就不再往下）：
  /// 1. **临时置顶**：`SetWindowPos(HWND_TOPMOST)` 再取消置顶。置顶不受前台锁约束，
  ///    窗口会真的盖到其它窗口之上；取消置顶保证它不一劳永逸地压住人。
  /// 2. **AttachThreadInput 绕过**：把自己线程的输入队列附到当前前台窗口的线程上，
  ///    此时系统“认为”我们是前台进程树的一部分，`SetForegroundWindow` 即生效。
  ///    附完立刻解附（不解会把自己与那个线程的输入状态绑在一起，后患很大）。
  /// 3. **`FlashWindowEx`**：前两层都失败时至少让任务栏明确闪烁（而不是默默无闻）。
  ///
  /// 不把失败当硬错误：窗口已经可见、也会被置到最上层（第 1 层几乎总能成），
  /// 只是“键盘焦点”未必给了它。返回失败是为了让调用方能在日志里看到真实情况。
  [[nodiscard]] auto restore() -> Status override {
    if (window_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");
    // 隐藏（托盘常驻）→ 先 SHOW；最小化 → 先 RESTORE；两者都会让窗口可见
    if (::IsWindowVisible(window_) == 0) ::ShowWindow(window_, SW_SHOW);
    if (::IsIconic(window_) != 0) ::ShowWindow(window_, SW_RESTORE);

    // 第 ① 层：临时置顶（不受前台锁约束）。
    // SWP_SHOWWINDOW 确保隐藏态也一并显出来；不去动尺寸/位置（那是用户的选择）。
    const bool raised = ::SetWindowPos(window_, HWND_TOPMOST, 0, 0, 0, 0,
                                       SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW) != 0 &&
                        ::SetWindowPos(window_, HWND_NOTOPMOST, 0, 0, 0, 0,
                                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE) != 0;

    // 第 ② 层：真拿前台焦点。先直接试（有用户输入时这一步就成），不行再附着绕锁。
    auto grab_focus = [this]() -> bool {
      if (::GetForegroundWindow() == window_) return true;
      if (::SetForegroundWindow(window_) != 0 && ::GetForegroundWindow() == window_) return true;
      // 附着到当前前台窗口的输入线程：系统据此把本次调用算作“前台进程树内部发起的”。
      const HWND fg = ::GetForegroundWindow();
      if (fg == nullptr) return false;
      const DWORD fg_thread = ::GetWindowThreadProcessId(fg, nullptr);
      const DWORD my_thread = ::GetCurrentThreadId();
      bool ok_now = false;
      if (fg_thread != 0 && fg_thread != my_thread && ::AttachThreadInput(my_thread, fg_thread, TRUE) != 0) {
        ::BringWindowToTop(window_);
        ::SetForegroundWindow(window_);
        ::SetFocus(window_);
        ok_now = ::GetForegroundWindow() == window_;
        // 必须解附：不解会让两个线程的输入状态（焦点/键盘队列）纠缠，
        // 表现为“切到别的窗口后按键跑到相期里”这类灵异现象。
        ::AttachThreadInput(my_thread, fg_thread, FALSE);
      }
      return ok_now;
    };
    const bool focused = grab_focus();

    // 第 ③ 层：实在拿不到焦点，至少明确闪任务栏（不让提醒默默无闻）。
    if (!focused) {
      FLASHWINFO fi{};
      fi.cbSize = sizeof(fi);
      fi.hwnd = window_;
      fi.dwFlags = FLASHW_ALL | FLASHW_TIMERNOFG;  // 一直闪到用户切过去（比固定次数可靠）
      ::FlashWindowEx(&fi);
    }

    if (!focused) {
      // 窗口已显示且已置到最上层（第 ① 层），只是没拿到键盘焦点。如实上报。
      return unexpected(ErrorCode::Io,
                        raised ? "窗口已置到最上层但未取得键盘焦点（系统前台锁）"
                               : "窗口已恢复但未能置顶也未取得前台焦点（系统前台锁）");
    }
    return ok();
  }

  /// 运行时改窗口尺寸（逻辑坐标；物理像素由 DPI 决定）。
  ///
  /// 画布重建不在这里做：`WM_SIZE` 会把 `size_dirty_` 置位，
  /// 下一帧 `framebuffer()` 里统一走 `sync_buffers_to_client`——
  /// 这正是“所有影响尺寸的路径必须汇到一处”的那一处。
  [[nodiscard]] auto set_size(int width_logical, int height_logical) -> Status override {
    if (window_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");
    if (width_logical <= 0 || height_logical <= 0) {
      return unexpected(ErrorCode::Invalid, "窗口尺寸必须为正");
    }
    const float scale = scale_ > 0.0f ? scale_ : 1.0f;
    const int physical_w = static_cast<int>(static_cast<float>(width_logical) * scale + 0.5f);
    const int physical_h = static_cast<int>(static_cast<float>(height_logical) * scale + 0.5f);
    if (::SetWindowPos(window_, nullptr, 0, 0, physical_w, physical_h,
                       SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE) == 0) {
      return unexpected(ErrorCode::Io, "SetWindowPos 失败");
    }
    return ok();
  }

  [[nodiscard]] auto toggle_maximize() -> Status override {
    if (window_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");
    ::ShowWindow(window_, ::IsZoomed(window_) != 0 ? SW_RESTORE : SW_MAXIMIZE);
    return ok();
  }

  [[nodiscard]] auto request_close() -> Status override {
    if (window_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");
    // 与用户点关闭按钮**同一条路**：发 WM_CLOSE，由窗口过程置 `close_requested_`，
    // 应用主循环收尾（进程内还有控制通道/脚本宿主要正常停止）。
    if (::PostMessageW(window_, WM_CLOSE, 0, 0) == 0) {
      return unexpected(ErrorCode::Io, "PostMessage(WM_CLOSE) 失败");
    }
    return ok();
  }

  [[nodiscard]] auto begin_move() -> Status override {
    if (window_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");
    start_system_caption(HTCAPTION);
    return ok();
  }

  [[nodiscard]] auto begin_resize(WindowEdge edge) -> Status override {
    if (window_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");
    const int hit = hit_code(edge);
    if (hit == HTCLIENT) return unexpected(ErrorCode::Invalid, "非边缘（无可缩放方向）");
    start_system_caption(hit);
    return ok();
  }

  [[nodiscard]] auto maximized() const noexcept -> bool override {
    return window_ != nullptr && ::IsZoomed(window_) != 0;
  }

  auto create_window(const WindowOptions& options) -> Status override {
    // DPI 感知：不声明的话系统会把我们的窗口位图**再拉伸一次**（模糊 + 坐标错位）。
    // 目标为 Win10 1703+（`SetProcessDpiAwarenessContext`）；更老的系统上该导入不存在，
    // 因此这里用**弱加载**语义：只在探测到导入可用时调用，否则退回 Vista 的 `SetProcessDPIAware`。
    if (::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) == 0) {
      (void)::SetProcessDPIAware();
    }

        logical_width_ = options.width > 0 ? options.width : 1280;
    logical_height_ = options.height > 0 ? options.height : 720;
              decorations_ = options.decorations;
    shadow_enabled_ = options.window_shadow;
    window_resizable_ = options.resizable;
  defer_gpu_ = options.defer_gpu;
  tray_minimize_on_close_ = options.tray_minimize_on_close;
  stay_at_bottom_ = options.stay_at_bottom;
  fill_monitor_ = options.fill_monitor;
  scale_ = options.scale > 0.0f ? options.scale : 1.0f;
    // 显式给了 `--st-scale` 就**不再被窗口 DPI 覆盖**：它是测试/复现用的覆盖值。
    // 关键在于"窗口尺寸"与"缓冲尺寸"必须用**同一个** scale——早先窗口按请求值建、
    // 缓冲按查询值建，两者不一致时 GPU 呈现只能让 DXGI 缩放 → 整屏发糊。
    const bool explicit_scale = options.scale > 0.0f;
  renderer_ = options.renderer.empty() ? "auto" : options.renderer;

    if (!class_registered_) {
      WNDCLASSEXW window_class{};
      window_class.cbSize = sizeof(window_class);
      // `CS_DBLCLKS`：双击/三击由系统识别（否则要自己算时间窗，与其它平台行为不一致）
      window_class.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
      window_class.lpfnWndProc = &Win32Backend::window_proc;
      window_class.hInstance = ::GetModuleHandleW(nullptr);
      // 32512 = 标准箭头光标（`IDC_ARROW` 是 ANSI 资源宏，类型与宽字符 API 不匹配，故用数值）
      window_class.hCursor = ::LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
      window_class.lpszClassName = kWindowClass;
      // `ERROR_CLASS_ALREADY_EXISTS` 不是错误：同进程里已经有别的 App 注册过
      // 同名窗口类（多 App / 多窗口是合法用法）。此时类名已可用，直接继续。
      if (::RegisterClassExW(&window_class) == 0 &&
          ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return unexpected(ErrorCode::Unsupported, "RegisterClassExW 失败（无窗口系统会话？）");
      }
      class_registered_ = true;
    }

    // ## 建窗即铺到工作区（可选，`fill_work_area_on_create`）
    //
    // 旧路径让启动期画布分配 **4 次**：先按请求尺寸建窗（1920×1080）→
    // `fit_work_area` 铺开（3533×1921，重分配 27MB）→ 启动期小窗（510×483）→
    // 恢复真实尺寸（3533×1922）。前两次可以合并：**工作区在建窗前就能算**
    //（`MonitorFromPoint` + `rcWork`，不需要窗口存在）。
    //
    // ⚠ 默认关闭：建窗尺寸是“黑框/白闪”历史缺陷高发区，改了要跟真窗口验证。
    //
    // `fill_monitor`（桌面壳）走**另一条口径**：`rcMonitor`、不收边距（见下面分支）。
    if (options.fill_monitor) {
      // 桌面壳：直接按**整块显示器**建窗（含任务栏条带）。
      POINT probe{0, 0};
      const HMONITOR monitor = ::MonitorFromPoint(probe, MONITOR_DEFAULTTOPRIMARY);
      MONITORINFO info{};
      info.cbSize = sizeof(MONITORINFO);
      if (monitor != nullptr && ::GetMonitorInfoW(monitor, &info) != 0) {
        float s = scale_;
        if (HDC dc = ::GetDC(nullptr); dc != nullptr) {
          const int dpi = ::GetDeviceCaps(dc, LOGPIXELSX);
          ::ReleaseDC(nullptr, dc);
          if (dpi > 0) s = static_cast<float>(dpi) / 96.0f;
        }
        if (s <= 0.0f) s = 1.0f;
        // `rcMonitor` 是物理像素，`logical_*` 是逻辑像素：必须除以 s（与上面同一坑）。
        const float w = static_cast<float>(info.rcMonitor.right - info.rcMonitor.left) / s;
        const float h = static_cast<float>(info.rcMonitor.bottom - info.rcMonitor.top) / s;
        logical_width_ = static_cast<int>(std::lround(w));
        logical_height_ = static_cast<int>(std::lround(h));
        ST_LOG_INFO("建窗即铺满显示器：{}x{} 物理 / 缩放 {:.2f} → 窗口 {}x{} 逻辑",
                    static_cast<int>(info.rcMonitor.right - info.rcMonitor.left),
                    static_cast<int>(info.rcMonitor.bottom - info.rcMonitor.top),
                    static_cast<double>(s), logical_width_, logical_height_);
      }
    } else if (options.fill_work_area_on_create) {
      // 主屏（窗口还不存在，只能拿默认屏；多屏下先落在主屏再被 `center_window` 修正）
      POINT probe{0, 0};
      const HMONITOR monitor = ::MonitorFromPoint(probe, MONITOR_DEFAULTTOPRIMARY);
      MONITORINFO info{};
      info.cbSize = sizeof(MONITORINFO);
      if (monitor != nullptr && ::GetMonitorInfoW(monitor, &info) != 0) {
        // ⚠ **建窗前拿不到真实 DPI**（`GetDpiForWindow` 要窗口），
        // 但屏幕 DC 的 `LOGPIXELSX` 已经够用——它就是系统缩放的那个值
        //（`GetDpiForWindow` 在单屏下与它一致；多屏下建窗后还会再校一次）。
        float s = scale_;
        if (HDC dc = ::GetDC(nullptr); dc != nullptr) {
          const int dpi = ::GetDeviceCaps(dc, LOGPIXELSX);
          ::ReleaseDC(nullptr, dc);
          if (dpi > 0) s = static_cast<float>(dpi) / 96.0f;
        }
        if (s <= 0.0f) s = 1.0f;
        // 与 `fit_window_to_work_area` 同一口径：工作区 92%，但夹在 [最小, 92%] 之间。
        // ⚠ **`rcWork` 是物理像素，而 `logical_width_` 是逻辑像素**：必须除以 s。
        // 实测漏了这一步：工作区 3840 被当成逻辑宽，得到的窗口物理宽 5300（超屏）。
        const float w = static_cast<float>(info.rcWork.right - info.rcWork.left) / s;
        const float h = static_cast<float>(info.rcWork.bottom - info.rcWork.top) / s;
        const math::Size min_size = min_logical_size();
        const float target_w = std::max(min_size.width, w * 0.92f);
        const float target_h = std::max(min_size.height, h * 0.92f);
        logical_width_ = static_cast<int>(std::lround(std::min(target_w, w)));
        logical_height_ = static_cast<int>(std::lround(std::min(target_h, h)));
        ST_LOG_INFO("建窗即铺开：工作区 {}x{} 物理 / 缩放 {:.2f} → 窗口 {}x{} 逻辑",
                    static_cast<int>(info.rcWork.right - info.rcWork.left),
                    static_cast<int>(info.rcWork.bottom - info.rcWork.top),
                    static_cast<double>(s), logical_width_, logical_height_);
      }
    }

    // 客户区要正好等于逻辑尺寸 × 缩放：先算"含边框的整体尺寸"再创建
    const int physical_width = static_cast<int>(std::lround(static_cast<float>(logical_width_) * scale_));
    const int physical_height = static_cast<int>(std::lround(static_cast<float>(logical_height_) * scale_));
    RECT rect{0, 0, physical_width, physical_height};
    // —— 窗口风格：装饰默认**自绘**（`CONVENTIONS.md` §10 第 7 条）——
    //
    // 为什么不沿用 `WS_OVERLAPPEDWINDOW`：它自带 `WS_CAPTION`/`WS_SYSMENU`，系统标题栏
    // 会在客户区之上再画一条，而应用层（`ui::TitleBar`）另有一条自绘的 —— **两条标题栏并存**；
    // 且系统标题栏的字号/高度/按钮形态由系统决定，三平台各不相同，"一块代码三平台外观一致"
    // 正是从窗框处漏掉。去掉 `WS_CAPTION`/`WS_SYSMENU`，客户区即整窗，窗框完全由 UI 画。
    //
    // 保留 `WS_THICKFRAME`：它是"窗口可缩放"的标志，**Aero Snap（拖到屏幕边缘吸附）与
    // 边缘缩放的系统实现都挂在它上面**。客户区覆盖整窗后边缘不再可见，但命中由
    // `WM_NCHITTEST` 接管（见那里）——**外观自绘、行为仍用系统**，不重造一遍拖拽手势。
    // （这一条是自绘窗框最容易做坏的地方：把 `WS_THICKFRAME` 一起去掉，拖动吸附与边缘缩放
    //   就同时消失，而它不会报错，只表现为"变得不好用"。）
    DWORD style = 0;
    bool need_adjust = true;
    if (decorations_) {
      style = WS_OVERLAPPEDWINDOW;
      if (!options.resizable) style &= ~static_cast<DWORD>(WS_THICKFRAME | WS_MAXIMIZEBOX);
    } else {
      style = WS_POPUP | WS_CLIPCHILDREN | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
      // `WS_THICKFRAME` **不管可缩放与否都要带**：
      //  - 可缩放时：它承载 Aero Snap 与边缘缩放（见上）；
      //  - 不可缩放时：它是 DWM 画外阴影的**前置条件**——实测无此位的 `WS_POPUP`
      //    窗口即使挂上 `DwmExtendFrameIntoClientArea` 阴影也是 0.0。尺寸锁死改由
      //    `WM_GETMINMAXINFO` 的 min == max 承担（实测锁死后拖不动，阴影仍在）。
      //    若无阴影（关闭或 DWM 不认），再把这一位去掉以回到最轻的窗口类型。
      if (options.resizable || shadow_enabled_) style |= WS_THICKFRAME;
      // `WS_POPUP` 弹窗的客户区就是整窗（系统边框不占面积，命中由 `WM_NCHITTEST`
      // 接管）——再对它调 `AdjustWindowRectEx` 会为 `WS_THICKFRAME` 加上
      // 8px/边的外框，实际却不占：窗口比目标物理尺寸大 16px，客户区
      // 与无头通道不同源（实测 125% 下 1616x1016 vs 1600x1000）。
      // 跳过：物理尺寸即整体尺寸。
      need_adjust = false;
    }
    if (need_adjust) ::AdjustWindowRectEx(&rect, style, FALSE, 0);
    // 空标题回落成中性文字（单一来源 `k_title_fallback`）：
    // `AppOptions::title` 的默认值已改为空串，好让应用的
    // `if (title.empty()) title = "..."` 真能生效（见那里的完整说明）。
    const std::wstring title =
        to_wide(options.title.empty() ? std::string(k_title_fallback) : options.title);

    window_ = ::CreateWindowExW(0, kWindowClass, title.c_str(), style, CW_USEDEFAULT, CW_USEDEFAULT,
                                rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr,
                                ::GetModuleHandleW(nullptr), this);
    if (window_ == nullptr) {
      return unexpected(ErrorCode::Unsupported,
                        std::format("CreateWindowExW 失败（错误码 {}）", ::GetLastError()));
    }
    // 窗口一建好就挂阴影（在 `ShowWindow` 之前）：晚于首帧会出现"先无影后补影"的闪一下。
    //
    // ## 圆角与阴影全交给 DWM
    //
    // `round_corners = true`：让 DWM 既画外阴影也画圆角。
    //
    // 为何改为这一路线：自绘方案（`SetWindowRgn` 裁形状 + 另一个分层窗口画
    // 边缘抗锯齿）本质上是**两个独立窗口在各自合成**，无法保证同一帧上屏。
    // 拖动/缩放时主窗的硬边圆角会短暂露出（用户看到“偶现锯齿”）——
    // 这不是参数问题，是架构必有的帧偏差。DWM 在合成器内部一次完成，
    // 天然没有这个问题，也不多一次 `SetWindowPos` 与整张上传。
    //
    // 平台差异：DWM 是 Windows 独有；其他平台由各自后端处理
    //（Linux 的 XFixes 区域、macOS 的 CALayer）。
    //
    // DWM 不可用时（Win10/远程会话/无合成）窗口照常工作，只是没有圆角与外阴影
    // —— 这是有意接受的降级：自绘退路为了修一点点观感而引入两个窗口的帧偏差，
    // 得不偿失（详见 git 历史）。
    if (shadow_enabled_ && !decorations_) {
      if (!apply_dwm_window_shadow(window_, /*round_corners=*/true)) {
        // 要让日志里看得见，否则"为什么这台机器没阴影"又要重新猜一遍。
        ST_LOG_INFO("win32 窗口阴影未启用（DWM 不接受：远程会话/无合成/旧系统）");
        shadow_enabled_ = false;
        // 阴影不可用时把为此加上的 `WS_THICKFRAME` 撤掉（不可缩放的窗口本该最轻）。
        if (!window_resizable_) {
          const LONG_PTR current = ::GetWindowLongPtrW(window_, GWL_STYLE);
          (void)::SetWindowLongPtrW(window_, GWL_STYLE,
                                    current & ~static_cast<LONG_PTR>(WS_THICKFRAME));
        }
      }
    }
    // 注意：**不在这里 `ShowWindow`**——见 `show_when_ready` 的说明。
    // 先建窗口（不显示）才能拿到它落在哪个显示器、那个显示器的 DPI 是多少。
    // 窗口实际 DPI 可能与请求不同（多显示器/系统缩放）。
    // 未显式指定时以窗口为准；**但必须连窗口尺寸一起改**——
    // 上面是按"请求的 scale"建的窗口，若实际 DPI 不同就会出现
    // "1920×1200 的画布塞进 1280×800 的窗口"：GPU 呈现器只能让 DXGI 缩放，
    // 结果是**整屏发糊**（软件路径则表现为裁切）。这曾是一个真实缺陷，实测确认。
    const float requested_scale = scale_;
    if (!explicit_scale) scale_ = query_window_scale(window_, requested_scale);
    if (auto status = resize_window_to_scale(); !status) return status;
    if (!explicit_scale && scale_ != requested_scale) {
      ST_LOG_INFO("win32 窗口 DPI 与请求不同：请求 {:.2f} → 实际 {:.2f}（窗口已按实际缩放调整）",
                static_cast<double>(requested_scale), static_cast<double>(scale_));
    }
    // 背景磨砂（`WindowOptions::backdrop_blur`）：**在建窗末尾、显窗之前**开。
    //
    // 为何不能晚于 `show_early`：那之后窗口已可见，开磨砂会让"纯底色 → 磨砂"
    // 在屏上闪一下（实测：磨砂开启时会把已有不透明底色顶掉，需要 `InvalidateRect` 重绘）。
    // 失败不影响启动（旧系统/远程会话），但要留日志让人查得到。
    if (options.backdrop_blur) {
      if (set_backdrop_blur(true) == BackdropSupport::Unsupported) {
        ST_LOG_INFO("窗口磨砂未启用（DWM 不接受或读回不一致：旧系统/无合成/远程会话）");
      }
    }
    // 以**客户区为准**分配：窗口尺寸可能被系统调整过，逻辑尺寸反过来迁就它
    if (auto status = sync_buffers_to_client(scale_); !status) return status;
        ST_LOG_INFO("win32 窗口已创建（逻辑 {}x{} · 缩放 {:.2f} · 物理 {}x{}）", logical_width_,
                logical_height_, static_cast<double>(scale_), surface_->physical_width(),
                surface_->physical_height());
    // 画布物理尺寸必须**等于**客户区，否则 DXGI 会缩放整块纹理（整屏发糊）。
    // 这条不变量在此显式核对一次：文件日志里看得见，比事发后再猜省事。
    if (window_ != nullptr) {
      RECT client{};
      if (::GetClientRect(window_, &client) != 0 &&
          (client.right != surface_->physical_width() || client.bottom != surface_->physical_height())) {
        ST_LOG_WARN("画布与客户区不一致：画布 {}x{}，客户区 {}x{}（GPU 呈现会被 DXGI 缩放）",
                  surface_->physical_width(), surface_->physical_height(), client.right,
                  client.bottom);
      }
    }
    // 画布已经就绪（软件路径，或显式指定的路径）：若允许延迟升级，
    // 现在才启动后台 GPU 预建——这笔 ~385 ms 不再堵在窗口露出之前。
    start_gpu_prewarm();
    // **接受文件拖放**（`WM_DROPFILES` 的启用开关）。
    //
    // 为何必须显式调：不调 `DragAcceptFiles(window, TRUE)` 时系统**根本不发**
    // `WM_DROPFILES`，也没有任何报错——表现是“拖上去光标一直是禁止符号”，
    // 而窗口过程里那段处理代码永远跑不到（实测排查路径最长的一类）。
    //
    // 无条件启用：拖放是**应用层决定要不要接**的事（`Element::on_file_drop`
    // 不装就没人接，事件自然没人消费），而不是窗口层开关——在这里按
    // “有没有接了拖放的组件”去开关得先遍历整棵树，不划算。
    ::DragAcceptFiles(window_, TRUE);
    return ok();
  }

  /// 缩放命中带宽（逻辑像素）：比系统默认的 `GetSystemMetricsForDpi(SM_CXSIZEFRAME)` 略宽，
  /// 因为窗口边缘没有系统边框可“看着抓”——太窄会让自绘窗框变得难用（实测手感阈值 ~6px）。
  [[nodiscard]] auto resize_border() const noexcept -> float {
        return k_resize_border / (scale_ > 0.0f ? scale_ : 1.0f);
  }

  /// `WindowEdge` → `WM_NCHITTEST` 命中码（两张表同源，判定规则只有 `resize_edge_at` 一份）。
  [[nodiscard]] static auto hit_code(WindowEdge edge) noexcept -> int {
    switch (edge) {
      case WindowEdge::Left: return HTLEFT;
      case WindowEdge::Right: return HTRIGHT;
      case WindowEdge::Top: return HTTOP;
      case WindowEdge::Bottom: return HTBOTTOM;
      case WindowEdge::TopLeft: return HTTOPLEFT;
      case WindowEdge::TopRight: return HTTOPRIGHT;
      case WindowEdge::BottomLeft: return HTBOTTOMLEFT;
      case WindowEdge::BottomRight: return HTBOTTOMRIGHT;
      case WindowEdge::None: break;
    }
    return HTCLIENT;
  }

  /// 交给系统开始"移动/缩放"模态循环（`begin_move` / `begin_resize` 共用）。
  ///
  /// 释放鼠标捕获：我们自己 `SetCapture` 过，不释放的话模态循环期间按下的键状态是脏的
  /// （表现为"拖完窗口后鼠标像是一直按着"）。
  void start_system_caption(int hit) {
    ::ReleaseCapture();
    // 坐标传 (0,0)：命中码已定方向，坐标仅供系统内部做像素跟踪（传实测屏幕坐标反而会让
    // 缩放起点从屏幕原点算起，表现为"一按下窗口就跳到角落"）。
    (void)::SendMessageW(window_, WM_NCLBUTTONDOWN, static_cast<WPARAM>(hit), MAKELPARAM(0, 0));
  }

  /// 按当前窗口状态手工给最大化尺寸（**去装饰后才需要这一步**）。
  ///
  /// 为什么必须自己做：`WS_POPUP` + `WM_NCCALCSIZE` 返回 0 之后，系统算最大化矩形时
  /// 拿不到"该给非客户区留多少"，结果窗口会**盖住任务栏**、并且比工作区多出边框那几像素。
  /// 这是无边框窗口最经典的副作用（“最大化后任务栏被盖住 / 底部多一条”）。
  void apply_maximized_bounds() {
    if (window_ == nullptr) return;
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    const HMONITOR monitor = ::MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST);
    if (::GetMonitorInfoW(monitor, &info) == 0) return;
    const RECT& work = info.rcWork;
    (void)::SetWindowPos(window_, nullptr, work.left, work.top, work.right - work.left,
                         work.bottom - work.top, SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
  }


  /// 按**当前客户区**分配绘制面（收缩后可在调整尺寸/最大化前后复用）。
  ///
  /// 所有会影响尺寸的路径（创建 / 改 DPI / WM_SIZE）都必须走这里，
  /// 否则就会重新引入"画布与客户区差 1px → DXGI 缩放 → 整屏发糊"。
  [[nodiscard]] auto sync_buffers_to_client(float scale) -> Status {
    if (window_ == nullptr) return ok();
    RECT client{};
    if (::GetClientRect(window_, &client) == 0) {
      return unexpected(ErrorCode::Io, "GetClientRect 失败");
    }
    // 客户区**原样**作为画布物理尺寸：不再做任何"逻辑尺寸 ↔ 物理尺寸"的往返换算，
    // 因此不可能出现 1 像素的偏差（那个偏差会让 DXGI 拉伸整块纹理 → 整屏发糊）。
    return allocate_buffers(std::max(1, static_cast<int>(client.right)),
                            std::max(1, static_cast<int>(client.bottom)), scale);
  }

  /// 把窗口**客户区**调整到 "逻辑尺寸 × 当前 scale"（保持左上角不动）。
  ///
  /// 为什么必须有它：`CreateWindowExW` 用的是创建时的 scale，而窗口落地在哪个显示器、
  /// 那个显示器是什么 DPI，只有创建之后才知道。两者不一致就会出现画布与窗口尺寸不符，
  /// 而 GPU 呈现器遇到这种情况会**静默缩放**（不报错，只是糊）。
  [[nodiscard]] auto resize_window_to_scale() -> Status {
    if (window_ == nullptr) return ok();
    const int client_width = std::max(1, static_cast<int>(std::lround(
        static_cast<double>(logical_width_) * static_cast<double>(scale_))));
    const int client_height = std::max(1, static_cast<int>(std::lround(
        static_cast<double>(logical_height_) * static_cast<double>(scale_))));
          RECT rect{0, 0, client_width, client_height};
      const DWORD style = static_cast<DWORD>(::GetWindowLongPtrW(window_, GWL_STYLE));
      // 自绘窗框（`WS_POPUP`）：客户区即整窗，不能再让 `AdjustWindowRectEx` 加
      // `WS_THICKFRAME` 的 8px/边（同创建路径的说明——两处口径必须一致，
      // 否则 DPI 变化后窗口又胖一圈）。
      if ((style & WS_POPUP) == 0) {
        if (::AdjustWindowRectEx(&rect, style, FALSE, 0) == 0) {
          return unexpected(ErrorCode::Io, "AdjustWindowRectEx 失败");
        }
      }
    RECT current{};
    if (::GetWindowRect(window_, &current) == 0) return ok();
    const int wanted_width = rect.right - rect.left;
    const int wanted_height = rect.bottom - rect.top;
    if (current.right - current.left == wanted_width &&
        current.bottom - current.top == wanted_height) {
      return ok();   // 已经一致：不做无意义的 SetWindowPos（会引起闪烁）
    }
    if (::SetWindowPos(window_, nullptr, current.left, current.top, wanted_width, wanted_height,
                       SWP_NOZORDER | SWP_NOACTIVATE) == 0) {
      return unexpected(ErrorCode::Io, "SetWindowPos 失败");
    }
    return ok();
  }

  /// 首帧画完后把窗口显出来（见接口声明处的说明）。
  ///
  /// 幂等：重复调用只在第一次生效。
  void show_when_ready() override {
    if (window_ == nullptr) return;
    // 主界面露面时**必须撤销启动期的临时置顶**（见 `show_early`）。
    // 放在这里而不是只靠 `set_layered_present(false)`：后者不一定被调到
    //（无磨砂且不分层时启动卡走 GDI，不走分层位），而置顶是 `show_early` 自己加的。
    // 幂等：本来就不置顶时这次调用无副作用。
    (void)::SetWindowPos(window_, HWND_NOTOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    // **已由 `show_early` 显过**：不重复 `ShowWindow`/抢焦点，但**必须补一次 present**
    // ——那正是首帧内容贴上去的时机（`show_early` 只填了底色）。
    if (shown_) {
      if (canvas_painted_ && presenter_ != nullptr) {
        (void)presenter_->present(*surface_, surface_->physical_width(),
                                  surface_->physical_height());
      } else if (surface_ != nullptr) {
        // 内容还没画（或只有软件画布）：走 GDI——`blit()` 会在画布无内容时
        // 用主题底色顶上，而不是把全零画布贴出去。
        (void)blit();
      }
      ::UpdateWindow(window_);
      ::SetForegroundWindow(window_);
      return;
    }
    shown_ = true;
    // 先设为**不激活**显示，避免系统在窗口还没内容时把焦点/重绘抢过去；
    // 内容贴好后再真正前置。
        ::ShowWindow(window_, SW_SHOWNOACTIVATE);

    // 把当前画布内容同步贴上去。`ShowWindow` 返回时窗口已被映射，此时呈现才有效。
    //
    // ⚠ **不要在这里判 `dib_ != nullptr`**：`blit()` 第一步就是 `ensure_dib()`，
    // 它本来就是「需要就建」的语义。多加一道 `dib_` 非空守卫，等于要求调用方
    // 先保证 DIB 存在——而 `resize_buffers_in_place()` 会**故意**把 DIB 丢掉
    // （惰性重建），于是窗口从此再也不上屏（见 `present()` 处的完整说明）。
    if (canvas_painted_ && presenter_ != nullptr) {
      (void)presenter_->present(*surface_, surface_->physical_width(), surface_->physical_height());
    } else if (surface_ != nullptr) {
      (void)blit();
    }
    ::UpdateWindow(window_);
    ::SetForegroundWindow(window_);
    // 让主循环下一帧再重画一次：`framebuffer()` 见到 `size_dirty_` 会重建缓冲，
    // 确保呈现路径与最终尺寸一致（也是失败时的保底重画）。
    size_dirty_ = true;
  }

  void present() override {
    pump_messages();
    if (surface_ == nullptr || window_ == nullptr) return;
    // （尺寸重建已挪到 `framebuffer()`——见那里的说明：重建必须发生在"画"之前，
    // 否则本帧画在旧画布、present 时才换新画布，新画布要等下一帧才有内容，
    // 而"下一帧"没有必然的触发（repaint 已消费）→ 屏幕停在拉伸的旧内容上。）
    // GPU 画布优先走 swapchain（零 CPU 拷贝）；软件画布或未就绪时落回 GDI blit。
    //
    // **局部上屏**（软件路径，2026-11-04）：应用已告知本帧唯一被改动的区域
    //（`set_present_region`，逻辑像素），只重排 + 只 BitBlt 那块行带。4K 屏实测：
    // 整屏 8.8 ms → hover 一个按钮（32×32）<0.1 ms。DIB 是保留型的，其余像素
    // 留的是上帧内容，只拷脏区不会留黑块（与 swapchain 的 DISCARD 语义不同）。
    //
    // 三种时候必须整屏（`region = nullptr`）：① 应用报了空矩形（全量帧/回调未装）；
    // ② 本帧发生了尺寸重建（`size_dirty_` 消费过，新 DIB 内容未定义）；③ 首帧。
    // ②靠 `ensure_dib` 尺寸不匹配即重建 + 重建后 DIB 全零不可用的事实，这里用
    // `present_region_` 每帧消费后清零的时序保证“尺寸变化那帧必是全量”
    //（WM_SIZE → repaint_for_resize → present 时 app 尚未设新区域）。
    const bool full_frame = present_region_.is_empty();
    // 应用自己交了一帧 = 画布里有它画的内容（软件路径的 present 与「画完了」同义）。
    // GPU 路径同理：能走到这里就说明换型与绘制都已就位。
    canvas_painted_ = true;
    // **磨砂退场**：应用交出了真帧，启动卡阶段结束——磨砂留着会让"主界面本来是
    // 不透明的"变成一扇磨砂窗（产品口径：磨砂只属于启动期，见 `WindowOptions::backdrop_blur`）。
    // 只做一次（`backdrop_active_` 随之置假，不会每帧重复调用）。
    if (backdrop_active_) (void)set_backdrop_blur(false);
    if (presenter_ != nullptr) {
      if (auto presented = presenter_->present(*surface_, surface_->physical_width(),
                                               surface_->physical_height());
          presented) {
        ++present_frames_;
        return;
      } else if (!present_fallback_logged_) {
        // 只报一次：每帧刷屏会把日志淹掉，而"回退了"这个事实报一次就够
        ST_LOG_WARN("swapchain 呈现失败（{}），回退 GDI blit", presented.error().message);
        present_fallback_logged_ = true;
      }
    }
    // ⚠ **这里不能是 `if (dib_ == nullptr) return;`**（2026-10-20 修的真实缺陷）。
    //
    // DIB 是**惰性**的：`resize_buffers_in_place()`（拖动/DPI 变化/启动自适应所走的
    // 快路径）会 `release_dib()` 把它丢掉，理由是“GPU 路径的呈现根本不碰它，等下次
    // `blit()` 再建”。而 `blit()` 自己第一步就是 `ensure_dib()`——重建责任在它身上。
    //
    // 早退一句把这个约定打断了：快路径丢掉 DIB → 本函数见到空 DIB 直接 return →
    // `blit()` 永不执行 → DIB 永不重建 → **窗口从此一个像素都不上屏**。
    // 实测（本机 NVIDIA L20-6Q，`auto` 实测选了软件路径 + 启动时的窗口自适应走了快路径）：
    // 窗口可见、命中测试正常、按钮点击有回调，窗口 DC 里却全是 `0x00000000`
    // （5 个采样点均为 0），屏幕上显示的是它下面的其它窗口。
    //
    // 为何有的机器没问题：GPU 路径走 `presenter_->present()` 直接 return，根本
    // 到不了这一行。也就是“渲染器 autu 选型的机器差异”决定了这个缺陷是否发作。
    if (blit(full_frame ? nullptr : &present_region_)) {
      ++frames_;
    } else {
      // 建 DIB 失败（内存不足等）：如实计入“没上屏”，而不是静默当作已呈现——
      // 否则 `present_ms` 正常、`frames` 正常，而屏幕是空的（这正是本缺陷难查的原因）。
      ++present_skipped_;
    }
    present_region_ = math::IntRect{};   // 每帧消费：不消费会让下一帧误走局部
  }

  [[nodiscard]] auto poll_event() -> std::optional<ui::Event> override {
    pump_messages();
    if (events_.empty()) return std::nullopt;
    ui::Event event = std::move(events_.front());
    events_.pop_front();
    return event;
  }

  /// 启动慢阶段保活：只 `pump_messages()`（它会调 `PeekMessage`/`DispatchMessage`），
  /// 不取事件——见接口声明处的说明。
  void pump_events() override { pump_messages(); }

  /// 启动阶段提前显窗：映射窗口 + 立刻用**主题底色**填一帧（不是黑块）。
  ///
  /// 为何不直接用 `show_when_ready`：那个函数假设"首帧已经画好了"，会直接
  /// `present` 当前画布——而启动阶段画布还是空的（全零 = 黑）。所以这里单独一条：
  /// 显示后用背景色把整个窗口涂一遍，再 `SetForegroundWindow`。
  ///
  /// 副作用：`shown_` 会被置真，于是后面那次 `show_when_ready` 走幂等路径
  /// （只补 present），不会重复 `ShowWindow` 或重复抢焦点。
  void show_early() override {
    if (window_ == nullptr || shown_) return;
    shown_ = true;
    ::ShowWindow(window_, SW_SHOWNOACTIVATE);
    // ## 启动卡必须**真的在最上面**（2026-11-08，用户截图发现）
    //
    // `SW_SHOWNOACTIVATE` 只映射窗口，**不改 Z 序**：窗口会按创建时的位置待在
    // 其它窗口下面（启动瞬间常常有个终端/编辑器在前台）。于是用户看到的是
    // “卡的环与图标被那个窗口压住，从那块透明区域里透出别人的内容”——
    // 看起来像“透明度算错了”，实际是**层级不对**。
    //
    // 为何用 `HWND_TOPMOST` 而不是 `HWND_TOP`：
    // - `HWND_TOP` 只在**非置顶**那一堆里提到最高，仍低于任何置顶窗口；
    // - `HWND_TOPMOST` 能盖过它们（启动卡只活几百毫秒，不存在“长期骚扰”）；
    // - 而且 `TOPMOST` 不受前台锁约束（`SetForegroundWindow` 受）。
    //
    // 退场时**必须**取消置顶：见 `set_layered_present(false)` 与主界面显示前的清位。
    if (::SetWindowPos(window_, HWND_TOPMOST, 0, 0, 0, 0,
                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW) == 0) {
      ST_LOG_INFO("启动卡窗口未能置顶（错误码 {}）：可能被前台窗口遮住", ::GetLastError());
    }
    // 用主题背景色填一帧：`HWND` 背景刷足够，不需要走画布与交换链
    // （那一步要等 GPU 就绪，正是我们要避开的那 1.4s）。
    //
      // ⚠ **分层窗口不填底色**（2026-11-08）。
  //
  // 两个理由：
  // ① 分层窗口的像素只能经 `UpdateLayeredWindow` 进屏，`paint_early_matte()`
  //    走的是 `FillRect`，在分层窗口上会把整窗变成**不透明底色**
  //    （实测：启动卡与背后桌面全被盖成一片纯色）；
  // ② 启动卡只要“卡外真透明”才能悬浮在桌面上（用户要求）。
  //
  // 所以判据从“是否开磨砂”换成“是否分层”：两者都靠分层通道上屏。
      if (!layered_window() && !backdrop_active_) paint_early_matte();
    ::SetForegroundWindow(window_);
  }

  /// 用主题底色把客户区涂满（`show_early` 的兜底，也是无磨砂时的视觉连续手段）。
  void paint_early_matte() {
    if (window_ == nullptr) return;
    RECT client{};
    if (::GetClientRect(window_, &client) == 0) return;
    HDC dc = ::GetDC(window_);
    if (dc == nullptr) return;
    HBRUSH brush = ::CreateSolidBrush(RGB((chrome_edge_rgb_ >> 16) & 0xFF,
                                         (chrome_edge_rgb_ >> 8) & 0xFF,
                                         chrome_edge_rgb_ & 0xFF));
    if (brush != nullptr) {
      ::FillRect(dc, &client, brush);
      ::DeleteObject(brush);
    }
    ::ReleaseDC(window_, dc);
  }

  /// 窗口底色（**跟随主题**）。
  ///
  /// 早先它是成员初值 `0xF7F7FA`，等于把"亮色"写死进了后端——暗色主题的应用
  /// 启动时会先白闪一块再跳深色（实测：`--st-theme dark` 采样到的启动底色仍是 `F7F7FA`）。
  /// 底色是**产品口径**，由应用层按主题告知。
  void set_window_background(math::Color color) override {
    const std::uint32_t rgb = (static_cast<std::uint32_t>(color.r) << 16U) |
                              (static_cast<std::uint32_t>(color.g) << 8U) |
                              static_cast<std::uint32_t>(color.b);
    // ## 顺带把磨砂色调也钉到主题上（2026-11-08）
    //
    // 底色与磨砂色调必须同源：它们共同决定"窗口在启动期长什么样"。
    // 具体色取 `bg` 的 R/G/B 压深一档（磨砂层只提供材质，真正的颜色由启动卡的
    // 17% 白去抬）——所以暗色主题得到暗色玻璃、亮色主题得到亮色，无需分岔判断。
    //
    // alpha 60%：低于它就挡不住身后的高频内容（文字会“扎”出来），
    // 高于它玻璃感变弱、更像一块灰板（实测 0x99 是分界点）。
    constexpr std::uint32_t kTintAlpha = 0x99U;
    const auto dim = [](std::uint8_t channel) -> std::uint32_t {
      return static_cast<std::uint32_t>(channel) * 3U / 4U;
    };
    acrylic_tint = (kTintAlpha << 24U) | (dim(color.b) << 16U) | (dim(color.g) << 8U) |
                   dim(color.r);   // 注意 `ABGR` 字节序
    // 暗/亮由底色亮度判（同一个判据同时决定磨砂材质与卡片观感）。
    acrylic_dark_ = (static_cast<int>(color.r) * 299 + static_cast<int>(color.g) * 587 +
                     static_cast<int>(color.b) * 114) / 1000 < 96;
    if (rgb == chrome_edge_rgb_) return;
    chrome_edge_rgb_ = rgb;
    // 已经显过窗时才需要立刻重涂（尚未显窗时由 `show_early` 用新底色涂）。
    if (shown_ && !backdrop_active_ && surface_ != nullptr && !canvas_painted_) {
      paint_early_matte();
    }
  }

  /// 窗口背景磨砂（DWM Acrylic）。
  ///
  /// ## 为何是 Acrylic（`DWMSBT_TRANSIENTWINDOW`）而不是 Mica
  ///
  /// 实测（`tmp/backdrop_probe3.py`，本仓同形态窗口、背景铺红/绿/蓝三色条）：
  ///
  /// | 档位 | 窗口内三点 RGB | 一行内色值数 | 读法 |
  /// |---|---|---|---|
  /// | `none` | 红 / 绿 / 蓝 | 3 | 直接透出背景，无模糊 |
  /// | `mica` | 全 `(236,246,249)` | 2 | **看不见身后的窗口**（只采桌面壁纸） |
  /// | **`acrylic`** | `(255,123,123)` / `(95,255,95)` / `(132,132,255)` | **219** | **透出背景且带模糊过渡带** |
  /// | `tabbed` | 全 `(203,223,230)` | 3 | 同 mica |
  ///
  /// 所以 Mica 对本需求（启动卡要透出**它身后那块桌面/上一个窗口**）是无效档位。
  ///
  /// ## 为何不用 `--` 别的路线
  ///
  /// 自绘 `Canvas::blur_region` 只能模糊**自己画布里已有的像素**（启动时画布是空的），
  /// 对"透出窗口背后的东西"无能为力。分层窗口（`WS_EX_LAYERED`）能把四角变成真透明，
  /// 但实测每帧 +2.8ms 且把上屏从异步变同步（`docs/BACKLOG.md` 的代价表）。
  /// 而 Acrylic 是合成器在做，应用侧**零每帧成本**。
  /// 窗口背景磨砂（DWM Acrylic）。
  ///
  /// ## ⚠ 已被启动卡弃用（2026-11-08，用户要求“只看到悬浮的卡”）
  ///
  /// Acrylic 是**整窗材质**：即使画布 alpha=0，那层玻璃照样铺满整个窗口。
  /// 实测（`tools/backdrop_level_probe.cpp`）：
  ///
  /// | 档位 | 窗口角像素 | 与桌面一致 | 读法 |
  /// |---|---|---|---|
  /// | Acrylic 开 | `#1E1E20` | **否** | 一块可见的方块，卡在里面 |
  /// | Acrylic 关（纯分层） | `#15151A` | **是** | 只有卡悬浮在桌面上 |
  ///
  /// 所以启动卡现在**不用它**（`AppOptions::splash_backdrop_blur` 默认已关）。
  /// 这个能力仍保留，因为它是通用窗口能力（以后可能有“磨砂面板”这类需求）——
  /// 但启动卡那条路不再调它。
  [[nodiscard]] auto set_backdrop_blur(bool enabled) -> BackdropSupport override {
    if (window_ == nullptr) return BackdropSupport::Unsupported;
    // ## 为何用 `SetWindowCompositionAttribute` 而不是 `DWMWA_SYSTEMBACKDROP_TYPE`
    //
    // 实测（`tmp/backdrop_probe3.py` / `4` / `5`）：两个接口都能把背景模糊出来，
    // 但对我们这种"自绘窗框 + 应用内容"的窗口行为不同：
    //
    // | 通路 | 背景模糊 | 应用内容（GDI 上屏） | 应用内容（分层上屏） |
    // |---|---|---|---|
    // | `DWMWA_SYSTEMBACKDROP_TYPE`（Mica/Acrylic） | 有（Mica 只采桌面墙纸） | **被盖掉** | 可用 |
    // | `SetWindowCompositionAttribute(ACRYLICBLURBEHIND)` | 有 | **被盖掉** | **可用（选它）** |
    //
    // 两条的共同点：开了磨砂 + `DwmExtendFrameIntoClientArea(-1)` 后客户区变成"玻璃"，
    // **GDI 往窗口 DC 上 BitBlt 的像素不参与合成**（实测屏幕采样为一片纯色）。
    // 而 `WS_EX_LAYERED` + `UpdateLayeredWindow`（逐像素预乘 alpha）能共存：
    // 实测层上 alpha=0 处透出模糊背景、alpha=255 处显示我们画的内容。
    // 所以启动卡走磨砂时**必须同时切到分层上屏**（见 `refresh_early`）。
    if (!enabled) {
      if (!backdrop_active_) return BackdropSupport::Active;
      AccentPolicy policy{};
      policy.accent_state = kAccentDisabled;
      (void)apply_accent_policy(&policy);
      backdrop_active_ = false;
      // 退回普通窗口：分层位去掉，上屏回到 GDI `blit()`（主界面就是这条路）。
      // 不去掉会让主界面的 `blit()` 也不参与合成（黑屏）。
      set_layered(false);
      return BackdropSupport::Active;
    }

    // ## 先告诉 DWM “这是暗色窗口”（2026-11-08 实测真因）
    //
    // 本机系统是暗色（`AppsUseLightTheme=0`），但旧版启动卡窗口采样到的是
    // **(243,253,253) 整片白**——根因就在缺这一步：
    // legacy Acrylic 的**基础材质颜色取自窗口框架的深浅色**，而`DWMWA_USE_IMMERSIVE_DARK_MODE`
    // 没设时 DWM 一律当亮色窗口处理。于是暗色主题 + 亮色玻璃 = 一块白板，
    // `policy.gradient_color` 的深色染色被那层白底冲掉（肉眼上像“设置没生效”）。
    //
    // 必须先于 Acrylic 设置：材质颜色在建合成表面时就定了，之后改窗口属性不会重算。
    set_dark_frame(acrylic_dark_);

    // 磨砂要求"整窗都是客户区"：把边框延伸进客户区（与本仓自绘窗框同一手法）。
    const MARGINS margins{-1, -1, -1, -1};
    (void)::DwmExtendFrameIntoClientArea(window_, &margins);

    AccentPolicy policy{};
    policy.accent_state = kAccentEnableAcrylicBlurBehind;
    // 染色：低 alpha 的深色（磨砂层只提供"材质"，颜色由我们画的卡控制）。
    policy.gradient_color = acrylic_tint;
    policy.accent_flags = 0;
    // 返回值不可靠（Win10 1803+ 才有；镜像/远程会话静默忽略），调用失败就视为不支持。
    if (!apply_accent_policy(&policy)) return BackdropSupport::Unsupported;
    // **上屏通道切到分层**：否则接下来画的卡会被玻璃层盖掉（见上面那张对比表）。
    // 必须在 `show_early` 之前设：先显普通窗口再转分层会闪一下。
    set_layered(true);
    backdrop_active_ = true;
    return BackdropSupport::Active;
  }

  /// 切换 `WS_EX_LAYERED`（分层窗口位）。
  ///
  /// 为何要按阶段切它：磨砂档需要 `UpdateLayeredWindow` 上屏（逐像素 alpha），
  /// 而它**要求 `WS_EX_LAYERED`**；主界面走 GDI `blit()`，带着这一位会让
  /// 主界面也不参与合成（黑屏）。
  ///
  /// ⚠ `SetWindowLongPtrW(GWL_EXSTYLE)` 后必须 `SetWindowPos(..., SWP_FRAMECHANGED)`，
  /// 否则新样式不会立即生效（经典的"改了样式看起来没变"）。
  void set_layered(bool enabled) {
    if (window_ == nullptr) return;
    const LONG_PTR current = ::GetWindowLongPtrW(window_, GWL_EXSTYLE);
    const bool is_layered = (current & WS_EX_LAYERED) != 0;
    if (is_layered == enabled) return;
    const LONG_PTR updated =
        enabled ? (current | WS_EX_LAYERED)
                : (current & ~static_cast<LONG_PTR>(WS_EX_LAYERED));
    ::SetWindowLongPtrW(window_, GWL_EXSTYLE, updated);
    ::SetWindowPos(window_, nullptr, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
  }

  /// 窗口磨砂的 WCA（Window Composition Attribute）私有接口。
  ///
  /// 为何用它：这是"背景磨砂 + 前景自有内容"的**唯一**可用通路（对比见
  /// `set_backdrop_blur` 的注释）。它是未文档化接口，但自 Win10 1803 起稳定存在，
  /// Win11 仍可用；`user32` 里没有导出声明，所以 `GetProcAddress` 动态取。
  struct AccentPolicy {
    int accent_state{0};
    int accent_flags{0};
    std::uint32_t gradient_color{0};
    int animation_id{0};
  };
  struct WindowCompositionAttributeData {
    int attribute{0};
    void* data{nullptr};
    std::size_t size{0};
  };

  static constexpr int kAccentDisabled = 0;
  static constexpr int kAccentEnableAcrylicBlurBehind = 4;
  static constexpr int kWcaAccentPolicy = 19;
  /// 亚克力色调（`AABBGGRR`）：alpha 越低越透明。
///
/// ## 为何是成员而不是常量（2026-11-08 修）
///
/// 旧版写死 `0x99202020`（深灰 32/32/32、alpha 60%）。在**暗色主题 + 卡片只有
/// 17% 白**时，那个偏灰的中性底色被卡片抬一下就变成了**浅灰白板**——
/// 实测在深色桌面上像一张白纸，完全不是“暗色玻璃”。
/// 磨砂色调必须跟随主题：暗色主题给暗色，亮色主题给亮色。
/// 由 `set_window_background` 顺带设（它已经是“主题色 ⇒ 后端”的那个入口）。
  std::uint32_t acrylic_tint{0x99202020U};
  /// 磨砂窗口是否要走**暗色框架**（跟主题走，由 `set_window_background` 定）。
  ///
  /// 为何必须有它：legacy Acrylic 的基础材质色取自窗口框架的深浅；
  /// 不告诉 DWM“这是暗色窗口”，暗色主题下会得到一块**白板**（实测 243,253,253）。
  bool acrylic_dark_{true};

  /// 当前窗口是否是分层窗口（`WS_EX_LAYERED`）。
  ///
  /// 把“窗口是否分层”这个判据收成一处：它现在被 **三处** 用到
  ///（`show_early` 不填底色 / `refresh_early` 走 ULW / `blit` 不填底色），
  /// 三处散写很容易漏掉一处——实测就是这样漏到一半（启动卡外多了一圈不透明底）。
  [[nodiscard]] auto layered_window() const noexcept -> bool {
    if (window_ == nullptr) return false;
    return (::GetWindowLongPtrW(window_, GWL_EXSTYLE) & static_cast<LONG_PTR>(WS_EX_LAYERED)) != 0;
  }

  /// 告诉 DWM 框架该用深色还是浅色（Win10 1809+ / Win11）。
  ///
  /// 属性号：20 = `DWMWA_USE_IMMERSIVE_DARK_MODE`（19 是 1809~1903 的旧号），
  /// 两个都试一遍——不同小版本号不一样，而失败只是“颜色不如预期”，不该硬失败。
  void set_dark_frame(bool dark) {
    if (window_ == nullptr) return;
    const BOOL value = dark ? TRUE : FALSE;
    if (::DwmSetWindowAttribute(window_, 20, &value, sizeof(value)) != S_OK) {
      (void)::DwmSetWindowAttribute(window_, 19, &value, sizeof(value));
    }
  }

  bool apply_accent_policy(const AccentPolicy* policy) {
    using SetWindowCompositionAttributeFn = int (*)(HWND, WindowCompositionAttributeData*);
    // lint-allow: L8 进程级函数指针缓存（动态加载，不重建）
    static const auto setter = [] {
      const HMODULE user32 = ::GetModuleHandleW(L"user32.dll");
      if (user32 == nullptr) return SetWindowCompositionAttributeFn{nullptr};
      return reinterpret_cast<SetWindowCompositionAttributeFn>(
          reinterpret_cast<void*>(::GetProcAddress(user32, "SetWindowCompositionAttribute")));
    }();
    if (setter == nullptr) return false;
    WindowCompositionAttributeData data{};
    data.attribute = kWcaAccentPolicy;
    data.data = const_cast<AccentPolicy*>(policy);
    data.size = sizeof(AccentPolicy);
    return setter(window_, &data) != 0;
  }

  /// 让窗口**只开分层通道**（`WS_EX_LAYERED`），不开磨砂。
  ///
  /// ## 为何需要它（用户要求“只看到悬浮的动画”）
  ///
  /// 启动卡要让卡外**真透明**（透出桌面），这必须靠逐像素 alpha，
  /// 而逐像素 alpha 只能经 `WS_EX_LAYERED` + `UpdateLayeredWindow` 送给合成器。
  /// 但磨砂（Acrylic）是**整窗材质**，开了它就会铺满整个窗口，
  /// 用户看到的是“一块方块，卡在里面”（实测窗口角 `#1E1E20` vs 桌面 `#15151A`）。
  ///
  /// 所以启动卡现在走这条：**只开分层、不开磨砂**。
  /// 实测（`tools/backdrop_level_probe.cpp`）此时窗口角与桌面**完全一致**，
  /// 即“只有卡悬浮在桌面上”。
  ///
  /// 代价：失去背景模糊（卡内透出的是清晰背景）——用户已确认接受这个取舍。
  [[nodiscard]] auto set_layered_present(bool enabled) -> Status override {
    if (window_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");
    set_layered(enabled);
    // 启动期结束后**撤销置顶**（见 `show_early` 里置顶的理由）：
    // 不退的话主界面会一直压在其它窗口之上，那是真骚扰。
    if (!enabled) {
      (void)::SetWindowPos(window_, HWND_NOTOPMOST, 0, 0, 0, 0,
                           SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    return ok();
  }

  /// 启动动画帧上屏：**只上屏，不改任何状态位**（见接口声明处的说明）。
  ///
  /// 走的是与 `blit()` 同一条通道，但**不**置 `canvas_painted_`、也**不**碰
  /// `present_region_`——启动卡不属于"应用的一帧"。
  void refresh_early() override {
    if (window_ == nullptr || surface_ == nullptr) return;
    early_content_active_ = true;   // 让 `WM_PAINT`/`blit` 重贴卡而不是涂底色
    // ## 何时走 `UpdateLayeredWindow`（2026-11-08）
    //
    // 旧版判据是 `backdrop_active_`（= 开了磨砂）。现在启动卡**不再开磨砂**
    //（用户要“只看到悬浮的卡”），所以判据换成“窗口是否是分层窗口”：
    // 只要是分层窗口，GDI `BitBlt` 就不参与合成（会把整窗涂成不透明），
    // 必须走 ULW。
    if (layered_window()) {
      // 磨砂档：**必须走分层窗口通道**（`UpdateLayeredWindow`）。
      //
      // 为何不能用 GDI BitBlt（实测，`tmp/backdrop_probe*.py`）：
      // 一旦给窗口开了磨砂（Acrylic/Mica 任一接口）+ `DwmExtendFrameIntoClientArea(-1)`，
      // 客户区就变成"玻璃"，**GDI 往窗口 DC 上 BitBlt 的像素不参与合成**——
      // 屏幕采样到的是背景模糊层（实测 211,211,211 / 255,255,255），卡完全看不到。
      // 而 `UpdateLayeredWindow` 是应用把**每个像素的 alpha** 交给合成器的公开通路，
      // 实测两者能共存：层上 alpha=0 处透出模糊背景，alpha=255 处显示内容。
      present_early_layered();
    } else {
      present_early_canvas();
    }
    ::UpdateWindow(window_);
  }

  /// 把启动卡按**逐像素预乘 alpha** 交给合成器（分层窗口通道）。
  ///
  /// 画布本身就是预乘 `0xRRGGBBAA`，而 `UpdateLayeredWindow` 要的
  /// 正是预乘 BGRA（`AC_SRC_ALPHA`）——但**字节序不同**：
  /// 画布是 RGBA 序、DIB 是 BGRA 序，所以仍需一次通道重排（与 `blit()` 同一条 SIMD 路径）。
  void present_early_layered() {
    if (window_ == nullptr || surface_ == nullptr) return;
    if (!ensure_dib()) return;
    const std::span<const std::uint32_t> source = surface_->pixels();
    const int width = surface_->physical_width();
    const int height = surface_->physical_height();
    const std::size_t count = static_cast<std::size_t>(width);
    // ⚠ **不能用 `rotate_bgra_row`**：它末尾是 `| 0xFF000000U`——把 alpha 强制成
    // 不透明（GDI `BitBlt` 不认 alpha，必须全不透明，那是它存在的理由）。
    // 而 `UpdateLayeredWindow` 要的正是**真实 alpha**。用它就是这个后果：
    // 整窗被当成 100% 不透明，屏幕上只剩一片纯主题底色（实测 (27,27,28) 均匀一块，
    // 卡完全看不见——而且 `UpdateLayeredWindow` 返回成功，不看像素根本发现不了）。
    //
    // 这里做的是**保留 alpha** 的同一种字节循环：
    //   画布 `0xRRGGBBAA`（预乘）→ DIB 内存序 BGRA（预乘）= uint32 `0xAARRGGBB`
    // 即 uint32 意义上的循环右移 8 位（与 `rotate_bgra_row` 只差 alpha 那一个字节）。
    //
    // ## 为何**不能**只写非空行（2026-11-08 实测真因）
    //
    // 曾经按“源行是否全空”跳过写入，理由是省掉那些 0 的拷贝。那是错的：
    // DIB 是**保留型**的——它里面还留着**上一次 GDI 填的不透明底色**
    //（`fill_dib_with_matte` 写的 `FF1F1F28`）。跳过那些行，等于把旧的不透明
    // 像素当成“最新的空像素”交给 ULW → 卡外出现一圈浅色方块（实测 DIB 边中
    // = `FF1F1F28`，alpha=FF）。
    //
    // 而 ULW 的语义是“把这块 DIB 当成整个窗口的新内容”，它无法区分“没写”与“写了 0”。
    // 所以分层通路必须在**本帧要覆盖的矩形内逐行写满**。
    for (int row = 0; row < height; ++row) {
      const std::size_t offset = static_cast<std::size_t>(row) * count;
      if (offset + count > source.size()) break;
      std::uint32_t* dst = dib_pixels_ + offset;
      const std::uint32_t* src = source.data() + offset;
      for (std::size_t index = 0; index < count; ++index) {
        dst[index] = (src[index] >> 8U) | ((src[index] & 0xFFU) << 24U);
      }
    }
    RECT rect{};
    ::GetWindowRect(window_, &rect);
    POINT destination{rect.left, rect.top};
    SIZE size{width, height};
    POINT origin{0, 0};
    // 诊断：把**真正要交给 ULW 的 DIB 像素**读出来（不是画布）。
    // 为何要这一步："画布对"与"送给 ULW 的位对"是两件事，而我们已实测踩到
    // 两者不一致的坑（`rotate_bgra_row` 强制 alpha=255）。
    if (const auto flag = ::st::fs::read_env("ST_SPLASH_DEBUG");
        flag.has_value() && !flag->empty() && *flag != "0") {
      const std::uint32_t mid = dib_pixels_[static_cast<std::size_t>(height / 2) *
                                            static_cast<std::size_t>(width) +
                                            static_cast<std::size_t>(width / 2)];
      const std::uint32_t corner = dib_pixels_[2U * static_cast<std::size_t>(width) + 2U];
      // **卡外、但仍在窗口内**的一点：这是“卡外是否真透明”的直接证据。
      // 为何要单独看它：`corner` 只验证到窗口最边上一个像素，
      // 而用户看到的那圈“浅色方块”在窗口边与卡之间（实测 DIB 里那处曾是 FF1F1F28）。
      const std::uint32_t body = dib_pixels_[static_cast<std::size_t>(height / 4) *
                                            static_cast<std::size_t>(width) +
                                            static_cast<std::size_t>(width / 8)];
      ST_LOG_INFO("启动卡诊断：ULW 位 {}x{} · DIB 中心 {:08X} · DIB 边中 {:08X} · DIB 卡外 "
                  "{:08X} · layered={}",
                  width, height, mid, corner, body,
                  (::GetWindowLongPtrW(window_, GWL_EXSTYLE) & WS_EX_LAYERED) != 0);
    }
    // `SourceConstantAlpha = 255` + `AC_SRC_ALPHA` = "按像素 alpha 合成"。
    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;
    const BOOL ok = ::UpdateLayeredWindow(window_, nullptr, &destination, &size, memory_dc_, &origin,
                                          0, &blend, ULW_ALPHA);
    if (!ok && !layered_fail_logged_) {
      layered_fail_logged_ = true;
      ST_LOG_WARN("启动卡：UpdateLayeredWindow 失败（错误码 {}）", ::GetLastError());
    }
  }

  /// 把画布当前像素整块推到窗口（启动卡用；**不碰任何状态位**）。
  void present_early_canvas() {
    if (window_ == nullptr || surface_ == nullptr) return;
    if (!ensure_dib()) return;
    const std::span<const std::uint32_t> source = surface_->pixels();
    const int width = surface_->physical_width();
    const int height = surface_->physical_height();
    const std::size_t count = static_cast<std::size_t>(width);
    for (int row = 0; row < height; ++row) {
      const std::size_t offset = static_cast<std::size_t>(row) * count;
      if (offset + count > source.size()) break;
      raster::simd::rotate_bgra_row(dib_pixels_ + offset, source.data() + offset, count);
    }
    HDC window_dc = ::GetDC(window_);
    if (window_dc == nullptr) return;
    ::BitBlt(window_dc, 0, 0, width, height, memory_dc_, 0, 0, SRCCOPY);
    ::ReleaseDC(window_, window_dc);
  }

  void set_title(std::string_view title) override {
    if (window_ != nullptr) ::SetWindowTextW(window_, to_wide(title).c_str());
    title_ = std::string(title);
  }

  /// 语义光标 → Win32 资源 ID → `SetCursor`。
  ///
  /// ⚠ **必须在 `WM_SETCURSOR` 里重新应用**（见该 case 的注释），
  /// 只在这里设一次是不够的：Windows 在每次鼠标移动后都会用窗口类的
  /// 默认光标（`hCursor`，标准箭头）覆盖回来。那是最容易踩的一处——
  /// 表现正是“我明明设了光标，动一下就变回箭头了”。
  void set_cursor(ui::MouseCursor cursor) override {
    cursor_ = cursor;
    apply_cursor();
  }

  /// 文本插入点上报（输入法候选窗贴哪里）。
  ///
  /// 只存不立即定位：真正的 `ImmSet*Window` 在 `apply_ime_forms()` 里，
  /// 由**组合开始/更新**时调用——光标每走一步就调一次跨进程 IME API 是浪费，
  /// 而 IME 只在组合期间才需要这个坐标。
  void set_ime_caret(math::Rect logical_rect, std::size_t char_offset = 0) override {
    last_ime_caret_ = logical_rect;
    ime_char_offset_ = char_offset;
    if (composing_) apply_ime_forms();
  }
  [[nodiscard]] auto supports_window_icon() const noexcept -> bool override {
    return window_ != nullptr;
  }

  /// 窗口/任务栏图标：PNG → 两种尺寸的 `HICON` → `WM_SETICON`。
  ///
  /// 两个尺寸都必须设：`ICON_BIG` 是 Alt+Tab / 任务栏大图标，`ICON_SMALL` 是
  /// **标题栏与任务栏小图标**。只设大图标时 Windows 会把大图缩成一团糊掉的小图
  ///（自绘窗框下看不到系统标题栏，但任务栏与 Alt+Tab 仍在用）。
  ///
  /// 为何自己建 `HICON` 而不加载 `.ico` 资源：应用是**单文件交付**的，
  /// 旁边没有资源目录；图标随可执行文件走，就只能拿**内存里的字节**去建图标。
  /// `CreateIconFromResourceEx` 只认 `RT_ICON` 格式（PNG 压缩过的不行），
  /// 所以这里解码后自己拼 `BITMAPV5HEADER + 预乘 BGRA + 掩码位`——
  /// 这是 Windows 从 Vista 起就支持的 **32 位带 alpha 图标**的标准形态。
  [[nodiscard]] auto set_window_icon(std::span<const std::uint8_t> png) -> Status override {
    if (window_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");
    const auto decoded = codec::png_decode(png);
    if (!decoded) {
      return unexpected(ErrorCode::Parse, "窗口图标不是有效 PNG：" + decoded.error().message);
    }
    HICON large = nullptr;
    HICON small = nullptr;
    if (auto status = make_icon(decoded->rgba, static_cast<int>(decoded->width),
                                static_cast<int>(decoded->height), 32, &large);
        !status) {
      return status;
    }
    if (auto status = make_icon(decoded->rgba, static_cast<int>(decoded->width),
                                static_cast<int>(decoded->height), 16, &small);
        !status) {
      ::DestroyIcon(large);
      return status;
    }
    // 先设新的，再销毁旧的：反了会出现一瞬“无图标”的空白任务栏格。
    // 返回值是旧图标句柄（`LRESULT` 整数），必须经 `reinterpret_cast` 回到指针——
    // 它是内核对象句柄，不是 C++ 对象指针，`static_cast` 在这里不合法。
    auto* previous_large = reinterpret_cast<HICON>(::SendMessageW(
        window_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(large)));
    auto* previous_small = reinterpret_cast<HICON>(::SendMessageW(
        window_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(small)));
    if (previous_large != nullptr && previous_large != large) ::DestroyIcon(previous_large);
    if (previous_small != nullptr && previous_small != small) ::DestroyIcon(previous_small);
    if (icon_large_ != large && icon_large_ != nullptr) ::DestroyIcon(icon_large_);
    if (icon_small_ != small && icon_small_ != nullptr) ::DestroyIcon(icon_small_);
    icon_large_ = large;
    icon_small_ = small;
    return ok();
  }

  // ── 系统托盘 ──

  // ── 原生子窗口宿主（路线 B：把外部窗口嵌进来）──
  //
  // 外部程序（典型：浏览器在 `--app` 模式下自绘标题栏）的客户区里除了真内容还有
  // **它自己的标题栏**（图标/标题/关闭按钮，实测高 37px @120DPI）。要让内容顶到
  // 目标矩形，必须给外部窗口一个**负的 y 偏移**把标题栏顶出去。
  //
  // 而负偏移会把外部窗口画到目标矩形**之外**。宿主窗口（`WS_CLIPCHILDREN`）是
  // 白送的裁剪：子窗口超出宿主客户区的部分不参与绘制，于是圆角/边框/相邻控件
  // 天然安全，不必再 `SetWindowRgn`。
  //
  // ## 为什么用 `WS_EX_NOACTIVATE` 宿主
  //
  // 宿主是**纯容器**，不应抢焦点：点了宿主空白处应当什么都不发生（跟没嵌入时
  // 一样），而不是把焦点从界面控件上抢走。

  [[nodiscard]] auto native_window() -> void* override { return window_; }

  [[nodiscard]] auto supports_child_view() const noexcept -> bool override {
    return window_ != nullptr;
  }

  /// 嵌入外部窗口。
  ///
  /// ## 失败时不能留半嵌入状态
  ///
  /// `SetParent` 成功、但后续拿不到真视口偏移（外部程序可能还没建好渲染子窗口）
  /// 也是可能的。那时**必须反手 reparent 回桌面**（`SetParent(child, nullptr)`），
  /// 否则那个外部窗口会变成一个看不见/点不到的 `WS_CHILD`——比嵌入失败本身更糟。
  [[nodiscard]] auto adopt_child_view(void* child, math::Rect bounds) -> Status override {
    if (window_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");
    if (child == nullptr) return unexpected(ErrorCode::Invalid, "子窗口句柄为空");
    HWND child_window = static_cast<HWND>(child);

    // 已经嵌过同一个句柄：当作“重新落位”，不重复建宿主
    if (child_host_ != nullptr && child_view_ == child_window) {
      sync_child_view(child, bounds, bounds);
      return ok();
    }
    // 已经嵌了**别的**窗口：先把旧的还原（一个后端只维护一个嵌入位，
    // 多个独立嵌入物用多个 `NativeHost` 时各自走自己的后端调用——
    // 目前一个窗口只有一个宿主槽，第二个会覆盖并用显式错误告知）
    if (child_view_ != nullptr && child_view_ != child_window) {
      return unexpected(ErrorCode::Invalid,
                        "该窗口已嵌入另一个子视图，请先 dismiss_child_view");
    }

    const float safe_scale = scale_ > 0.0f ? scale_ : 1.0f;
    const RECT host_rect = to_client_rect(bounds, safe_scale);

    // 先确保父窗口带 WS_CLIPCHILDREN：少了它子窗口会画到父窗口的绘制区外面去
    // （自绘窗框/圆角会被盖住）。
    const LONG_PTR parent_style = ::GetWindowLongPtrW(window_, GWL_STYLE);
    if ((parent_style & WS_CLIPCHILDREN) == 0) {
      ::SetWindowLongPtrW(window_, GWL_STYLE, parent_style | WS_CLIPCHILDREN);
    }

    // 宿主窗口：纯容器，不抢焦点、不画背景（真背景由子窗口填）
    HWND host = ::CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TRANSPARENT, kChildHostClass(), L"",
                                  WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN, host_rect.left,
                                  host_rect.top, host_rect.right - host_rect.left,
                                  host_rect.bottom - host_rect.top, window_, nullptr,
                                  ::GetModuleHandleW(nullptr), nullptr);
    if (host == nullptr) {
      return unexpected(ErrorCode::Io,
                        std::format("建子视图宿主失败（GetLastError={}）", ::GetLastError()));
    }

    // 切成子窗口样式：保留原样式里除顶层标志以外的全部位（窗口类/滚动条/边框标志
    // 都有意义），只把 WS_POPUP 换掉并补 WS_CHILD。
    //
    // **先记下嵌入前的屏幕矩形**：`SetParent` 之后 `GetWindowRect` 给的是相对宿主的
    // 坐标，原值就再也拿不回来了。而解除嵌入必须把窗口送回用户记得的那个位置
    //（否则标题栏可能落在屏幕上方之外——见 `dismiss_child_view` 的说明）。
    RECT saved_rect{};
    if (::GetWindowRect(child_window, &saved_rect) != 0) {
      child_rect_saved_.emplace(detail::PixelRect{saved_rect.left, saved_rect.top,
                                                  saved_rect.right, saved_rect.bottom});
    } else {
      child_rect_saved_.reset();
    }
    const LONG_PTR child_style = ::GetWindowLongPtrW(child_window, GWL_STYLE);
    child_style_saved_ = child_style;
    const LONG_PTR new_style =
        (child_style & ~static_cast<LONG_PTR>(WS_POPUP)) |
        static_cast<LONG_PTR>(WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS);
    ::SetWindowLongPtrW(child_window, GWL_STYLE, new_style);
    const LONG_PTR child_ex = ::GetWindowLongPtrW(child_window, GWL_EXSTYLE);
    child_ex_style_saved_ = child_ex;
    ::SetWindowLongPtrW(child_window, GWL_EXSTYLE,
                        child_ex & ~static_cast<LONG_PTR>(WS_EX_APPWINDOW));

    ::SetParent(child_window, host);

    // 落位到最终尺寸并显示。
    //
    // **不在这里量标题栏偏移**：刚 reparent 的外部窗口还没按最终尺寸重排，
    // 此时量到的是旧布局的值（实测：量到 107，重排后的真值是 0）。
    // 首帧按“无标题栏”落位（内容从客户区顶部开始，比猜一个数安全），
    // 后续帧由组件侧 `NativeHost::refine_bounds` 的短收敛重测修正。
    const int host_w = std::max(1, static_cast<int>(host_rect.right - host_rect.left));
    const int host_h = std::max(1, static_cast<int>(host_rect.bottom - host_rect.top));
    // 子窗口相对宿主先按 (0,0) 对齐，宿主自己正落在 `host_rect` 上（客户区坐标
    // 即父窗口客户区坐标），两者相加才是屏幕位置——不在这里补 "宿主偏移"。
    title_bar_height_ = 0;
    ::SetWindowPos(child_window, HWND_TOP, 0, 0, host_w, host_h,
                   SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
    ::ShowWindow(child_window, SW_SHOW);
    // 子窗口在宿主里也带 WS_CLIPCHILDREN，防它自己的子窗口溢出到我们界面上
    ::ShowWindow(host, SW_SHOWNA);

    child_host_ = host;
    child_view_ = child_window;
    return ok();
  }

  void sync_child_view(void* child, math::Rect bounds, math::Rect clip) override {
    if (child_host_ == nullptr || child_view_ == nullptr || child != child_view_) return;
    const float safe_scale = scale_ > 0.0f ? scale_ : 1.0f;
    const RECT view_rect = to_client_rect(bounds, safe_scale);
    // 只露出 `bounds ∩ clip`：平台子窗口**只能被父窗口矩形裁剪**，所以宿主窗口
    // 本身就是那块交汇区。这是“切页/滚出视口时嵌入物必须一起消失”的唯一手段
    //（它不走 UI 的 paint clip 栈，`WS_CLIPCHILDREN` 只裁溢出、裁不掉一部分）。
    const RECT clip_rect = to_client_rect(clip, safe_scale);
    RECT show{};
    show.left = std::max(view_rect.left, clip_rect.left);
    show.top = std::max(view_rect.top, clip_rect.top);
    show.right = std::min(view_rect.right, clip_rect.right);
    show.bottom = std::min(view_rect.bottom, clip_rect.bottom);
    if (show.right <= show.left || show.bottom <= show.top) {
      // 完全看不见：隐藏（而不是缩成 1px，那会留一条缝）。
      if (!hidden_by_clip_) {
        hidden_by_clip_ = true;
        ::ShowWindow(child_host_, SW_HIDE);
      }
      return;
    }
    ::SetWindowPos(child_host_, HWND_TOP, show.left, show.top, show.right - show.left,
                   show.bottom - show.top, SWP_NOACTIVATE | SWP_NOZORDER);
    if (hidden_by_clip_) {
      hidden_by_clip_ = false;
      ::ShowWindow(child_host_, SW_SHOWNA);
    }
    // 子窗口相对**宿主**落位：宿主被裁小了，偏移要补回来（否则内容会整体位移）。
    const int offset_x = view_rect.left - show.left;
    const int offset_y = view_rect.top - show.top;
    const int view_w = std::max(1, static_cast<int>(view_rect.right - view_rect.left));
    const int view_h = std::max(1, static_cast<int>(view_rect.bottom - view_rect.top));
    // **不先动子窗口位置**：只在尺寸真的变了时落位（避免每帧 `SetWindowPos` 引发
    // 闪烁与额外重绘），然后重测标题栏。尺寸没变时只重测——重排可能是
    // 上一帧的 resize 引起的，位置仍需要跟着标题栏修正。
    RECT child_rect{};
    ::GetWindowRect(child_view_, &child_rect);
    const int child_w = static_cast<int>(child_rect.right - child_rect.left);
    const int child_h = static_cast<int>(child_rect.bottom - child_rect.top);
    if (child_w != view_w || child_h != view_h + title_bar_height_) {
      // 先按新尺寸落位（不顶偏移），重排稳定后下一帧才量得准。
      ::SetWindowPos(child_view_, HWND_TOP, offset_x, offset_y, view_w, view_h,
                     SWP_NOACTIVATE | SWP_NOZORDER);
      title_bar_height_ = 0;   // 旧值已失效（尺寸变了，布局重来）
      return;
    }
    const int measured = detect_title_bar_height(child_view_);
    if (measured == title_bar_height_) return;   // 已到位，不动
    title_bar_height_ = measured;
    ::SetWindowPos(child_view_, HWND_TOP, offset_x, offset_y - title_bar_height_, view_w,
                   std::max(1, view_h + title_bar_height_), SWP_NOACTIVATE | SWP_NOZORDER);
  }

  /// 解除嵌入：**必须真的 reparent 回桌面**，并**把几何还原成嵌入前的样子**。
  ///
  /// ## 为何不能只解除父子关系
  ///
  /// 只销毁宿主是不够的：子窗口会被 Windows 连带销毁（`WS_CHILD` 的父销毁时
  /// 子窗口随之销毁），于是外部进程的主窗口就没了——下次再用就再也找不到窗口。
  /// 所以顺序是：先 `SetParent(child, nullptr)` 把它拉回顶层 → 恢复原样式 →
  /// 再销毁宿主。
  ///
  /// ## 为何还要还原矩形（实测缺陷）
  ///
  /// 嵌入期为把外部窗口的自绘标题栏退到宿主之外，它的矩形被改过：上移一个
  /// 标题栏高度、高度再补上同样多。解除嵌入若只恢复**样式**不恢复**矩形**，
  /// 它就带着那个上移量留在原处——变成顶层窗口后，那个上移量直接变成屏幕坐标，
  /// 于是标题栏正好落在屏幕上方之外：窗口看得见、拖不动。
  ///
  /// 实测数据（Chrome，1.25x）：解除后矩形 `(0, -107)-(1955, 525)`，
  /// 而标题栏就在 `y ∈ [-107, 0)` 那一带——完全在屏幕外。
  void dismiss_child_view(void* child) override {
    if (child_view_ == nullptr || child == child_view_) {
      HWND child_window = child_view_;
      HWND host_window = child_host_;
      child_view_ = nullptr;
      child_host_ = nullptr;
      title_bar_height_ = 0;
      hidden_by_clip_ = false;
      if (child_window != nullptr) {
        ::SetParent(child_window, nullptr);
        // 恢复嵌入前的样式（否则它会永久保持 WS_CHILD，桌面看不见也点不到）
        if (child_style_saved_ != 0) {
          ::SetWindowLongPtrW(child_window, GWL_STYLE, child_style_saved_);
        }
        if (child_ex_style_saved_ != 0) {
          ::SetWindowLongPtrW(child_window, GWL_EXSTYLE, child_ex_style_saved_);
        }
        restore_child_rect(child_window);
      }
      if (host_window != nullptr) ::DestroyWindow(host_window);
      child_style_saved_ = 0;
      child_ex_style_saved_ = 0;
      child_rect_saved_.reset();
      return;
    }
    (void)child;
  }

  /// 把外部窗口送回**嵌入前**的屏幕矩形。
  ///
  /// 嵌入前的位置就是用户记得的位置，所以默认原样送回。但那个位置可能已经不可达
  /// （换了显示器、缩放变了、嵌入期间屏幕配置变了），那时夹回**它所在那块**工作区：
  /// 夹取只改位置、不改尺寸，且不搬到主屏（多显示器下“程序乱跑到另一块屏”
  /// 最容易被当成缺陷）。决策本身在 `child_view_geometry.hpp`，可单测。
  ///
  /// 注意：`SWP_FRAMECHANGED` 是必须的——刚恢复的样式位（`WS_CAPTION` /
  /// `WS_THICKFRAME`）只有过了 `WM_NCCALCSIZE` 才会真的变成非客户区；
  /// 不加它，“还原了样式但边框/标题栏尺寸还是子窗口那套”。
  void restore_child_rect(HWND child) {
    RECT current{};
    if (::GetWindowRect(child, &current) == 0) return;
    const detail::PixelRect now{current.left, current.top, current.right, current.bottom};
    std::vector<detail::PixelRect> work_areas = monitor_work_areas();
    const detail::PixelRect target =
        detail::plan_detach_placement(child_rect_saved_, now, work_areas);
    if (!target.is_valid()) return;
    ::SetWindowPos(child, HWND_TOP, target.left, target.top, target.width(), target.height(),
                   SWP_NOACTIVATE | SWP_NOZORDER | SWP_FRAMECHANGED);
  }

  /// 枚举所有显示器的**工作区**（已扣任务栏），屏幕像素。
  ///
  /// 为何不用 `SPI_GETWORKAREA`：它只给主屏，多显示器下会把窗口夹到错的屏幕。
  [[nodiscard]] static auto monitor_work_areas() -> std::vector<detail::PixelRect> {
    struct Ctx {
      std::vector<detail::PixelRect>* out;
    } ctx{nullptr};
    std::vector<detail::PixelRect> areas;
    ctx.out = &areas;
    ::EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
          auto* state = reinterpret_cast<Ctx*>(data);
          MONITORINFO info{};
          info.cbSize = sizeof(info);
          if (::GetMonitorInfoW(monitor, &info) == 0) return TRUE;
          state->out->push_back(detail::PixelRect{info.rcWork.left, info.rcWork.top,
                                                  info.rcWork.right, info.rcWork.bottom});
          return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return areas;
  }

  /// 嵌入式子视图的自检信息（组件属性面的数据源）。
  ///
  /// 为何需要它：嵌入内容的像素**不进 framebuffer**，`capture` 拍不到。
  /// 没有这组读数，嵌入物静默死掉（外部进程崩了/窗口没了/内容没在跑）时
  /// 所有像素回归仍然全绿。
  [[nodiscard]] auto child_view_probe() const -> ChildViewProbe override {
    ChildViewProbe probe;
    if (child_view_ == nullptr) return probe;
    probe.attached = true;
    probe.title_bar_height = static_cast<float>(title_bar_height_);
    probe.visible = !hidden_by_clip_;
    // 内容子窗口在宿主客户区里的矩形：正常应当是 (0,0) 起、填满宿主
    HWND content = detect_content_window(child_view_);
    if (content != nullptr && child_host_ != nullptr) {
      RECT content_rect{};
      ::GetWindowRect(content, &content_rect);
      POINT top_left{content_rect.left, content_rect.top};
      ::ScreenToClient(child_host_, &top_left);
      probe.content_x = static_cast<float>(top_left.x);
      probe.content_y = static_cast<float>(top_left.y);
      probe.content_width = static_cast<float>(content_rect.right - content_rect.left);
      probe.content_height = static_cast<float>(content_rect.bottom - content_rect.top);
    }
    // 宿主客户区尺寸（与上面合起来就能判断“内容是否真的填满了”而不是被裁了一半）
    if (child_host_ != nullptr) {
      RECT host_client{};
      ::GetClientRect(child_host_, &host_client);
      probe.host_width = static_cast<float>(host_client.right - host_client.left);
      probe.host_height = static_cast<float>(host_client.bottom - host_client.top);
    }
    return probe;
  }

  /// 按 pid 找它的主顶层窗口。
  ///
  /// 为何要用 pid 而不是类名/标题：同一台机器上可能开着多个同类窗口（多个 Chrome
  /// 窗口、用户自己的浏览器），按类名抓会嵌错到别人的窗口上。pid 是唯一能把
  /// “我刚起的那个进程”圈出来的依据。
  ///
  /// 筛选口径见基类注释。要点：**排除 `Chrome_WidgetWin_0`**——它是浏览器的外层
  /// 宿主，真正渲染网页内容的是它的子窗口；嵌错层会得到一片空白（实测）。
  [[nodiscard]] auto find_window_by_process(std::uint64_t process_id) -> void* override {
    if (process_id == 0) return nullptr;
    struct Search {
      DWORD pid{0};
      HWND best{nullptr};
      long long best_area{0};
    } search{static_cast<DWORD>(process_id), nullptr, 0};

    ::EnumWindows(
        [](HWND candidate, LPARAM context) -> BOOL {
          auto* state = reinterpret_cast<Search*>(context);
          DWORD owner_pid = 0;
          (void)::GetWindowThreadProcessId(candidate, &owner_pid);
          if (owner_pid != state->pid) return TRUE;
          if (::IsWindowVisible(candidate) == 0) return TRUE;
          // 有 owner = 工具窗/对话框（主窗口没有 owner）。
          if (::GetWindow(candidate, GW_OWNER) != nullptr) return TRUE;
          if (::GetWindowTextLengthW(candidate) == 0) return TRUE;
          // 类的中间层：Chrome/Edge 的外层宿主窗口不画内容，嵌它等于嵌一张白板。
          wchar_t class_name[128]{};
          if (::GetClassNameW(candidate, class_name, 128) > 0) {
            if (std::wstring_view(class_name) == L"Chrome_WidgetWin_0") return TRUE;
          }
          RECT bounds{};
          if (::GetWindowRect(candidate, &bounds) == 0) return TRUE;
          const long long width = bounds.right - bounds.left;
          const long long height = bounds.bottom - bounds.top;
          if (width <= 0 || height <= 0) return TRUE;
          const long long area = width * height;
          do {
            if (area <= state->best_area) break;
            state->best_area = area;
            state->best = candidate;
          } while (false);
          return TRUE;
        },
        reinterpret_cast<LPARAM>(&search));
    return search.best;
  }

  [[nodiscard]] auto supports_tray_icon() const noexcept -> bool override {
    return window_ != nullptr;
  }

  /// 创建/更新托盘图标（`Shell_NotifyIconW`）。
  ///
  /// ## 为何自己维护 `NOTIFYICONDATAW` 而不是每次重建
  ///
  /// 托盘图标是**系统侧资源**：重复 `NIM_ADD` 会得到多个图标（或直接失败），
  /// 而 `NIM_MODIFY` 才是更新已有个图的正确调用。所以这里区分"首次"与"后续"。
  ///
  /// ## 回调消息
  ///
  /// 用 `WM_APP + 1`（自定义消息区间）而不是注册 `RegisterWindowMessage`：
  /// 后者是跨进程广播消息，本场景不需要，且多一个全局名字会增加冲突面。
  ///
  /// ## 销毁责任
  ///
  /// 图标必须在窗口销毁**之前**移除，否则通知区会留下殫尸图标（鼠标划过才消失）。
  /// 因此 `WM_DESTROY` 里调 `remove_tray_icon()`。
  [[nodiscard]] auto set_tray_icon(std::span<const std::uint8_t> png,
                                   std::string_view tooltip) -> Status override {
    if (window_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");

    // 图标：空 span = 沿用当前图标（只改提示文字）
    if (!png.empty()) {
      const auto decoded = codec::png_decode(png);
      if (!decoded) {
        return unexpected(ErrorCode::Parse, "托盘图标不是有效 PNG：" + decoded.error().message);
      }
      // 托盘用小图标（通知区按 16px 逻辑尺寸显示；高 DPI 由系统缩放）
      HICON fresh = nullptr;
      if (auto status = make_icon(decoded->rgba, static_cast<int>(decoded->width),
                                  static_cast<int>(decoded->height), 16, &fresh);
          !status) {
        return status;
      }
      if (tray_icon_ != nullptr && tray_icon_ != fresh) ::DestroyIcon(tray_icon_);
      tray_icon_ = fresh;
    }
    if (tray_icon_ == nullptr) {
      return unexpected(ErrorCode::Invalid, "托盘图标未设置（先传 PNG 字节）");
    }

    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = window_;
    data.uID = kTrayIconId;
    data.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    data.uCallbackMessage = kTrayMessage;
    data.hIcon = tray_icon_;
    // 提示文字上限 128 个宽字符（含结尾 0）；超出会被系统截断——这里显式截，
    // 避免“超长提示导致整条 NIM_MODIFY 失败”这种难查的问题。
    const int max_tip = static_cast<int>(std::size(data.szTip)) - 1;
    const int len = MultiByteToWideChar(CP_UTF8, 0, tooltip.data(), static_cast<int>(tooltip.size()),
                                        data.szTip, max_tip);
    data.szTip[len > 0 ? len : 0] = L'\0';

    const DWORD action = tray_added_ ? NIM_MODIFY : NIM_ADD;
    if (::Shell_NotifyIconW(action, &data) == FALSE) {
      // 关型失败不影响其它功能，但必须如实报（“图标没出来”不该靠猜）
      return unexpected(ErrorCode::Io, "Shell_NotifyIconW 失败（通知区不可用？）");
    }
    tray_added_ = true;
    return ok();
  }

  void remove_tray_icon() override {
    if (!tray_added_ || window_ == nullptr) {
      if (tray_icon_ != nullptr) {
        ::DestroyIcon(tray_icon_);
        tray_icon_ = nullptr;
      }
      return;
    }
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = window_;
    data.uID = kTrayIconId;
    (void)::Shell_NotifyIconW(NIM_DELETE, &data);
    tray_added_ = false;
    if (tray_icon_ != nullptr) {
      ::DestroyIcon(tray_icon_);
      tray_icon_ = nullptr;
    }
  }

  [[nodiscard]] auto take_tray_clicks() noexcept -> std::uint32_t override {
    const std::uint32_t count = tray_clicks_;
    tray_clicks_ = 0;
    return count;
  }

  /// 把 RGBA8 图像缩放到 `size×size` 并建成 `HICON`（32 位带 alpha）。
  ///
  /// ## 为何走 `CreateDIBSection` + `CreateIconIndirect`（而不是 `CreateIconFromResourceEx`）
  ///
  /// 后者要的是 `RT_ICON` 的**资源位**布局（height = 2×size：下半颜色、上半掩码），
  /// 手拼字节很容易在某个细节上错位，而它**只回一个 `ERROR_FILE_NOT_FOUND`（2）**——
  /// 与“文件”毫无关系的错误码（实测：按 MSDN 拼字节仍得到 2）。
  /// 前者的输入是两个**真实位图句柄**，格式由 GDI 自己持有，不存在“字节布局对不对”
  /// 这一类无法从错误码定位的问题。
  ///
  /// ## 三项 Windows 硬约定（错任一项都不报错，只是图标看着不对）
  ///
  /// ① 32 位 DIB 的颜色通道序是 **BGRA**；
  /// ② 32 位带 alpha 的图标里颜色**必须预乘**（否则半透明边缘会泛白）；
  /// ③ 需要一张**掩码位图**（与 alpha 并存）：全零 = “不透明”，
  ///    实际透明度由 alpha 通道决定——这是 32 位图标的标准做法。
  [[nodiscard]] auto make_icon(std::span<const std::uint8_t> rgba, int width, int height,
                               int size, HICON* out) const -> Status {
    if (out == nullptr || width <= 0 || height <= 0 || size <= 0) {
      return unexpected(ErrorCode::Invalid, "窗口图标尺寸非法");
    }
    HDC dc = ::CreateCompatibleDC(nullptr);
    if (dc == nullptr) return unexpected(ErrorCode::Io, "CreateCompatibleDC 失败");

    // 颜色位图：32 位自上而下（负高）——行序与我们的 RGBA 源一致，不用翻转。
    BITMAPV5HEADER header{};
    header.bV5Size = sizeof(BITMAPV5HEADER);
    header.bV5Width = size;
    header.bV5Height = -size;
    header.bV5Planes = 1;
    header.bV5BitCount = 32;
    header.bV5Compression = BI_BITFIELDS;
    header.bV5RedMask = 0x00FF0000U;
    header.bV5GreenMask = 0x0000FF00U;
    header.bV5BlueMask = 0x000000FFU;
    header.bV5AlphaMask = 0xFF000000U;
    header.bV5CSType = 0x42475273U;   // 'sRGB'（多字符常量在 -Wmultichar 下编不过）
    void* bits = nullptr;
    HBITMAP color = ::CreateDIBSection(dc, reinterpret_cast<BITMAPINFO*>(&header),
                                       DIB_RGB_COLORS, &bits, nullptr, 0);
    if (color == nullptr || bits == nullptr) {
      ::DeleteDC(dc);
      return unexpected(ErrorCode::Io, "CreateDIBSection 失败");
    }
    auto* pixels = static_cast<std::uint8_t*>(bits);
    // 重采样成目标尺寸：**面积平均**（算法与实测数据见 `shell/icon_scale.hpp`）。
    //
    // 为何不在这里自己写：这段逻辑直接决定「图标糊不糊」，而各平台后端（Win32/X11/...）
    // 都要做同一件事——埋在平台文件里就既没测试、也容易被各写一遍。抽成
    // `st::shell::resample_rgba` 后可以用纯逻辑钉住（含「源=目标时恒等」）。
    const auto scaled = resample_rgba(rgba, width, height, size, size);
    if (scaled.empty()) {
      ::DeleteObject(color);
      ::DeleteDC(dc);
      return unexpected(ErrorCode::Invalid, "图标重采样失败（源位图尺寸或数据非法）");
    }
    for (int y = 0; y < size; ++y) {
      for (int x = 0; x < size; ++x) {
        const std::size_t src_idx =
            (static_cast<std::size_t>(y) * static_cast<std::size_t>(size) +
             static_cast<std::size_t>(x)) * 4U;
        const std::uint8_t r = scaled[src_idx];
        const std::uint8_t g = scaled[src_idx + 1U];
        const std::uint8_t b = scaled[src_idx + 2U];
        const std::uint8_t a = scaled[src_idx + 3U];
        // ① 32 位 DIB 的通道序是 **BGRA**；② 带 alpha 的图标颜色**必须预乘**
        // （否则半透明边缘会泛白）——两条硬约定，错任一项都不报错、只是看着不对。
        const auto premul = [a](std::uint8_t channel) -> std::uint8_t {
          return static_cast<std::uint8_t>((static_cast<unsigned>(channel) *
                                            static_cast<unsigned>(a) + 127U) / 255U);
        };
        pixels[src_idx] = premul(b);
        pixels[src_idx + 1U] = premul(g);
        pixels[src_idx + 2U] = premul(r);
        pixels[src_idx + 3U] = a;
      }
    }

    // 掩码位图：1 位/像素，全零（= 掩码不透明，透明度交给 alpha）。
    // 行按 4 字节对齐（32 像素 → 4 字节），行数 = size。
    const std::size_t mask_row = ((static_cast<std::size_t>(size) + 31U) / 32U) * 4U;
    std::vector<std::uint8_t> mask_bits(mask_row * static_cast<std::size_t>(size), 0U);
    HBITMAP mask = ::CreateBitmap(size, size, 1, 1, mask_bits.data());
    if (mask == nullptr) {
      ::DeleteObject(color);
      ::DeleteDC(dc);
      return unexpected(ErrorCode::Io, "CreateBitmap（掩码）失败");
    }

    ICONINFO info{};
    info.fIcon = TRUE;
    info.hbmColor = color;
    info.hbmMask = mask;
    const HICON icon = ::CreateIconIndirect(&info);
    // `CreateIconIndirect` 会**拷贝**两张位图，所以这里可以把它们释放。
    ::DeleteObject(color);
    ::DeleteObject(mask);
    ::DeleteDC(dc);
    if (icon == nullptr) {
      return unexpected(ErrorCode::Io, "CreateIconIndirect 失败");
    }
    *out = icon;
    return ok();
  }

  [[nodiscard]] auto clipboard_text() -> Result<std::string> override {
    if (!::OpenClipboard(window_)) {
      return unexpected(ErrorCode::Io, "打开剪贴板失败（可能被其它进程占用）");
    }
    std::string text;
    if (HANDLE handle = ::GetClipboardData(CF_UNICODETEXT); handle != nullptr) {
      if (const auto* wide = static_cast<const wchar_t*>(::GlobalLock(handle)); wide != nullptr) {
        text = to_utf8(wide);
        ::GlobalUnlock(handle);
      }
    }
    ::CloseClipboard();
    return text;
  }

  [[nodiscard]] auto set_clipboard_text(std::string_view text) -> Status override {
    const std::wstring wide = to_wide(text);
    if (!::OpenClipboard(window_)) {
      return unexpected(ErrorCode::Io, "打开剪贴板失败（可能被其它进程占用）");
    }
    // ## 每一步都必须检查返回值（2026-12-09 修）
    //
    // 旧实现把 `EmptyClipboard` 与 `SetClipboardData` 的返回值一律 `(void)` 丢掉，
    // 最后无条件 `return ok()`。后果不是“失败报不明显”而是**报成功、实际没写进去**：
    //   · `EmptyClipboard` 成功后若 `GlobalAlloc` 失败 → 剪贴板变成**空的**；
    //   · `SetClipboardData` 失败 → 剪贴板仍然是空的（已 Empty）。
    // 两种情形下调用方都以为写好了，接着发 Ctrl+V → 目标贴不出东西，
    // 而它读到的可能是**上一次**的遗留内容——这正是“频繁粘到上一段”的成因之一。
    if (::EmptyClipboard() == 0) {
      const DWORD error = ::GetLastError();
      ::CloseClipboard();
      return unexpected(ErrorCode::Io, std::format("清空剪贴板失败（错误码 {}）", error));
    }
    const std::size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
    HGLOBAL memory = ::GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (memory == nullptr) {
      ::CloseClipboard();
      return unexpected(ErrorCode::Io, "为剪贴板分配内存失败");
    }
    void* target = ::GlobalLock(memory);
    if (target == nullptr) {
      (void)::GlobalFree(memory);
      ::CloseClipboard();
      return unexpected(ErrorCode::Io, "锁定剪贴板内存失败");
    }
    std::memcpy(target, wide.c_str(), bytes);
    ::GlobalUnlock(memory);
    // `SetClipboardData` 成功后内存所有权交给系统，**不能**再 GlobalFree。
    if (::SetClipboardData(CF_UNICODETEXT, memory) == nullptr) {
      const DWORD error = ::GetLastError();
      (void)::GlobalFree(memory);   // 失败时所有权还在我们手上
      ::CloseClipboard();
      return unexpected(ErrorCode::Io, std::format("设置剪贴板数据失败（错误码 {}）", error));
    }
    ::CloseClipboard();
    return ok();
  }

  // ── 剪贴板图片（2026-12-01 补齐）──
  //
  // ## 为何走 CF_DIB 而不是 CF_BITMAP
  //
  // `CF_BITMAP` 给的是 HBITMAP，取像素必须建兼容 DC + `GetDIBits`（要先知道尺寸
  // 才建得对）。而 `CF_DIB` 是一个**自描述的内存块**（BITMAPINFOHEADER + 调色板 +
  // 像素），解析它不需要 DC、不需要窗口——这也正是“无头/无窗口下也能读剪贴板图”
  // 的前提。代价是要自己处理**两种行序**（24/32 位是自下而上，负高度才是自上而下）
  // 与 32 位像素里的 alpha 语义（多半是 0，得当作不透明）。
  [[nodiscard]] auto clipboard_image_png() -> Result<std::vector<std::uint8_t>> override {
    if (!::OpenClipboard(window_)) {
      return unexpected(ErrorCode::Io, "打开剪贴板失败（可能被其它进程占用）");
    }
    struct Closer {
      ~Closer() { ::CloseClipboard(); }
    } closer{};
    // 格式优先级：PNG（浏览器/现代应用会同时上这个）→ DIB（老应用只有它）。
    //
    // 为何 PNG 优先：`CF_DIB` 丢失像素格式的细节（比如 32 位下 alpha 多半被置 0），
    // 而 PNG 是原样的 RGBA。实测：从截图工具复制的半透明图走 CF_DIB 会变成全不透明。
    const UINT png_format = ::RegisterClipboardFormatW(L"PNG");
    if (png_format != 0 && ::IsClipboardFormatAvailable(png_format) != 0) {
      if (HANDLE handle = ::GetClipboardData(png_format); handle != nullptr) {
        if (const void* source = ::GlobalLock(handle); source != nullptr) {
          const auto size = ::GlobalSize(handle);
          std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
          std::memcpy(bytes.data(), source, bytes.size());
          ::GlobalUnlock(handle);
          // 转一手：验证它确实是可解的 PNG（坏数据不如早报错）。
          auto decoded = st::codec::decode_image(bytes);
          if (!decoded.has_value()) {
            return unexpected(ErrorCode::Invalid,
                              std::format("剪贴板 PNG 解码失败：{}", decoded.error().to_string()));
          }
          return bytes;
        }
      }
    }
    if (::IsClipboardFormatAvailable(CF_DIB) == 0) {
      // 不是错误：剪贴板里就是一段文字（用户刚复制了文本）。
      // 调用方（找到贴图的按钮）据此提示“剪贴板里没有图片”。
      return unexpected(ErrorCode::Unsupported, "剪贴板里没有图片（只有文本或为空）");
    }
    HANDLE handle = ::GetClipboardData(CF_DIB);
    if (handle == nullptr) return unexpected(ErrorCode::Io, "取剪贴板 DIB 失败");
    const auto* base = static_cast<const std::uint8_t*>(::GlobalLock(handle));
    if (base == nullptr) return unexpected(ErrorCode::Io, "锁定剪贴板 DIB 失败");
    const SIZE_T total = ::GlobalSize(handle);
    auto png = dib_to_png(base, static_cast<std::size_t>(total));
    ::GlobalUnlock(handle);
    if (!png.has_value()) return unexpected(png.error().code, png.error().to_string());
    return *png;
  }

  [[nodiscard]] auto set_clipboard_image_png(std::span<const std::uint8_t> png)
      -> Status override {
    // 写侧只上 PNG 格式：现代应用（浏览器/微信/Office 2016+）都认，
    // 而 `CF_DIB` 会丢掉透明通道。要兼容老应用可以再补一份 DIB，
    // 但那需要一次 DIB 编码器——在真正有人需要之前不做。
    auto decoded = st::codec::decode_image(png);
    if (!decoded.has_value()) {
      return unexpected(ErrorCode::Invalid,
                        std::format("要写入的 PNG 解码失败：{}", decoded.error().to_string()));
    }
    const UINT png_format = ::RegisterClipboardFormatW(L"PNG");
    if (png_format == 0) return unexpected(ErrorCode::Unsupported, "注册剪贴板 PNG 格式失败");
    if (!::OpenClipboard(window_)) {
      return unexpected(ErrorCode::Io, "打开剪贴板失败（可能被其它进程占用）");
    }
    (void)::EmptyClipboard();
    if (HGLOBAL memory = ::GlobalAlloc(GMEM_MOVEABLE, png.size()); memory != nullptr) {
      if (void* target = ::GlobalLock(memory); target != nullptr) {
        std::memcpy(target, png.data(), png.size());
        ::GlobalUnlock(memory);
        if (::SetClipboardData(png_format, memory) == nullptr) {
          ::GlobalFree(memory);
          ::CloseClipboard();
          return unexpected(ErrorCode::Io, "写入剪贴板 PNG 失败");
        }
      } else {
        ::GlobalFree(memory);
      }
    }
    ::CloseClipboard();
    return ok();
  }

  [[nodiscard]] auto supports_clipboard_image() const noexcept -> bool override { return true; }

  // ── 剪贴板历史：变化通知（2026-12-09）──
  //
  // `AddClipboardFormatListener` 不需要钩子、不要管理员权限，也不轮询：
  // 系统在剪贴板内容变化时向注册的窗口发 `WM_CLIPBOARDUPDATE`。
  //
  // 为何不放回调而只记计数：窗口过程那一刻应用可能在排版/绘制中途，
  // 而抓剪贴板要开全局锁、要分配内存。与热键/托盘同一姿态。
  [[nodiscard]] auto clipboard_listener_supported() const noexcept -> bool override {
    return true;
  }

  auto start_clipboard_listener() -> Status override {
    if (window_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");
    if (clipboard_listening_) return ok();   // 幂等：重复调用不重复注册
    if (::AddClipboardFormatListener(window_) == 0) {
      return unexpected(ErrorCode::Io, std::format("注册剪贴板监听失败（错误码 {}）",
                                                   ::GetLastError()));
    }
    clipboard_listening_ = true;
    return ok();
  }

  void stop_clipboard_listener() override {
    if (window_ == nullptr || !clipboard_listening_) return;
    (void)::RemoveClipboardFormatListener(window_);
    clipboard_listening_ = false;
  }

  [[nodiscard]] auto take_clipboard_changes() -> std::uint32_t override {
    const std::uint32_t count = clipboard_changes_.exchange(0);
    return count;
  }

  [[nodiscard]] auto clipboard_capabilities() const noexcept -> std::uint32_t override {
    // 1=文本 2=图片 4=文件 8=富文本
    return 1U | 2U | 4U | 8U;
  }

  // ── 剪贴板历史：文件列表（CF_HDROP）──
  //
  // `CF_HDROP` 的内存块是一个 `DROPFILES` 头 + 一段**双空字符结尾**的
  // 宽字符路径表（每个路径也以 `\0` 分隔）。`pFiles` 字段给出路径表相对
  // 块首的偏移——不能假设它就等于 `sizeof(DROPFILES)`（`fWide` 也会告诉你
  // 是宽字符还是 ANSI，虽然现代应用几乎全是宽字符）。
  [[nodiscard]] auto clipboard_files() -> Result<std::vector<std::string>> override {
    if (!::OpenClipboard(window_)) {
      return unexpected(ErrorCode::Io, "打开剪贴板失败（可能被其它进程占用）");
    }
    std::vector<std::string> paths;
    if (HANDLE handle = ::GetClipboardData(CF_HDROP); handle != nullptr) {
      if (const auto* drop = static_cast<const DROPFILES*>(::GlobalLock(handle)); drop != nullptr) {
        const std::size_t total = ::GlobalSize(handle);
        const auto* bytes = reinterpret_cast<const std::byte*>(drop);
        if (drop->pFiles < total) {
          if (drop->fWide != 0) {
            const auto* cursor = reinterpret_cast<const wchar_t*>(
                bytes + drop->pFiles);
            // 双 \0 结尾：单个空串表示列表结束。
            while (*cursor != L'\0') {
              const wchar_t* end = cursor;
              while (*end != L'\0') ++end;
              paths.push_back(to_utf8(std::wstring(cursor, static_cast<std::size_t>(end - cursor))));
              cursor = end + 1;
            }
          } else {
            const auto* cursor = reinterpret_cast<const char*>(bytes + drop->pFiles);
            while (*cursor != '\0') {
              const char* end = cursor;
              while (*end != '\0') ++end;
              paths.emplace_back(cursor, static_cast<std::size_t>(end - cursor));
              cursor = end + 1;
            }
          }
        }
        ::GlobalUnlock(handle);
      }
    }
    ::CloseClipboard();
    return paths;
  }

  [[nodiscard]] auto set_clipboard_files(std::span<const std::string> paths) -> Status override {
    if (paths.empty()) return unexpected(ErrorCode::Invalid, "文件列表为空");
    // 组装 `DROPFILES` + 双 \0 结尾的宽字符路径表。
    //
    // 为何自己算总字节而不是逐个 GlobalAlloc：剪贴板只接受 **GMEM_MOVEABLE**
    // 的单一内存块，把头部与路径表放在同一块里才能一次 `SetClipboardData`。
    std::vector<wchar_t> table;
    for (const std::string& path : paths) {
      const std::wstring wide = to_wide(path);
      table.insert(table.end(), wide.begin(), wide.end());
      table.push_back(L'\0');
    }
    table.push_back(L'\0');   // 列表结束的第二个 \0

    const std::size_t header = sizeof(DROPFILES);
    const std::size_t payload = table.size() * sizeof(wchar_t);
    if (!::OpenClipboard(window_)) {
      return unexpected(ErrorCode::Io, "打开剪贴板失败（可能被其它进程占用）");
    }
    if (::EmptyClipboard() == 0) {
      ::CloseClipboard();
      return unexpected(ErrorCode::Io, "清空剪贴板失败");
    }
    HGLOBAL memory = ::GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, header + payload);
    if (memory == nullptr) {
      ::CloseClipboard();
      return unexpected(ErrorCode::Io, "为剪贴板分配内存失败");
    }
    if (void* target = ::GlobalLock(memory); target != nullptr) {
      auto* drop = static_cast<DROPFILES*>(target);
      drop->pFiles = static_cast<DWORD>(header);
      drop->fWide = TRUE;
      std::memcpy(static_cast<std::byte*>(target) + header, table.data(), payload);
      ::GlobalUnlock(memory);
      if (::SetClipboardData(CF_HDROP, memory) == nullptr) {
        (void)::GlobalFree(memory);
        ::CloseClipboard();
        return unexpected(ErrorCode::Io, "设置剪贴板文件列表失败");
      }
    } else {
      (void)::GlobalFree(memory);
      ::CloseClipboard();
      return unexpected(ErrorCode::Io, "锁定剪贴板内存失败");
    }
    ::CloseClipboard();
    return ok();
  }

  // ── 剪贴板历史：富文本（CF_HTML / CF_RTF）──
  //
  // ## CF_HTML 为什么需要解析头
  //
  // 它不是“一段 HTML”，而是一个带 `Version:0.9` / `StartHTML:…` /
  // `EndHTML:…` 等偏移头的文本块，真正的 HTML 从 `StartHTML` 所指偏移开始。
  // 直接把整块当 HTML 呈现会先看到十个莫名其妙的头行。
  //
  // 写法上必须保留**原始头部**（回写时目标应用要按它定位），所以内部存的是
  // “已经切出来”的片段 + 自己重建一个最小头。
  [[nodiscard]] auto clipboard_rich_text() -> Result<RichText> override {
    if (!::OpenClipboard(window_)) {
      return unexpected(ErrorCode::Io, "打开剪贴板失败（可能被其它进程占用）");
    }
    RichText out;
    const UINT html_format = ::RegisterClipboardFormatW(L"HTML Format");
    const UINT rtf_format = ::RegisterClipboardFormatW(L"Rich Text Format");
    bool found = false;
    if (html_format != 0 && ::IsClipboardFormatAvailable(html_format) != 0) {
      if (HANDLE handle = ::GetClipboardData(html_format); handle != nullptr) {
        if (const auto* raw = static_cast<const char*>(::GlobalLock(handle)); raw != nullptr) {
          const std::size_t size = ::GlobalSize(handle);
          const std::string_view whole(raw, size);
          // 在头部里找 `StartHTML:` 的数字——它才是真正 HTML 的起点。
          std::size_t start = std::string_view::npos;
          if (const std::size_t key = whole.find("StartHTML:"); key != std::string_view::npos) {
            std::size_t cursor = key + 10;
            while (cursor < whole.size() && (whole[cursor] == ' ' || whole[cursor] == '\t')) {
              ++cursor;
            }
            std::size_t value = 0;
            bool any = false;
            while (cursor < whole.size() && whole[cursor] >= '0' && whole[cursor] <= '9') {
              value = value * 10 + static_cast<std::size_t>(whole[cursor] - '0');
              any = true;
              ++cursor;
            }
            if (any && value < whole.size()) start = value;
          }
          // 没有头（有些应用直接放裸 HTML）：整块都是正文。
          out.kind = "html";
          out.content = std::string(start == std::string_view::npos ? whole
                                                                  : whole.substr(start));
          found = true;
          ::GlobalUnlock(handle);
        }
      }
    }
    if (!found && rtf_format != 0 && ::IsClipboardFormatAvailable(rtf_format) != 0) {
      if (HANDLE handle = ::GetClipboardData(rtf_format); handle != nullptr) {
        if (const auto* raw = static_cast<const char*>(::GlobalLock(handle)); raw != nullptr) {
          out.kind = "rtf";
          out.content.assign(raw, ::GlobalSize(handle));
          found = true;
          ::GlobalUnlock(handle);
        }
      }
    }
    ::CloseClipboard();
    if (!found) return unexpected(ErrorCode::Unsupported, "剪贴板里没有富文本");
    return out;
  }

  [[nodiscard]] auto set_clipboard_rich_text(std::string_view kind,
                                             std::string_view content) -> Status override {
    const bool is_html = kind == "html";
    const bool is_rtf = kind == "rtf";
    if (!is_html && !is_rtf) {
      return unexpected(ErrorCode::Invalid, std::format("不认识的富文本类型「{}」", kind));
    }
    // ## 同时上两种格式：富文本 + 纯文本（用户口径：“要适应粘贴方的普通问题和富文本”）
    //
    // 只上 `CF_HTML`/`CF_RTF` 一个格式的后果不是“格式少了一点”，而是
    // **粘到只认文本的目标（记事本/终端/普通输入框）时一个字都粘不到**——
    // 那些程序找不到自己认识的格式，于是什么也不做。而多上一份
    // `CF_UNICODETEXT` 之后，两种目标各自取自己认识的那一份：Word 拿格式、
    // 记事本拿文字——这正是 Windows 剪贴板的原生机制，不需要探测目标窗口。
    //
    // 优先用调用方给的纯文本（它可能比机械剔标签更准），没给才自己算。
    const std::string plain = is_html ? st::html::html_to_plain(content)
                                      : rtf_to_plain(content);
    // `CF_HTML` 回写时必须**重建头部**：偏移量是按字节算的绝对值，
    // 直接拼一个 `<html>` 进去会让接收方按错的偏移切片。
    std::string payload;
    if (is_html) {
      // 头部留固定宽度（`%010zu`），这样“算偏移”与“写偏移”不会自相矛盾。
      constexpr std::size_t kHeaderSize = 105;
      std::string header = std::format(
          "Version:0.9\r\nStartHTML:{:010}\r\nEndHTML:{:010}\r\n"
          "StartFragment:{:010}\r\nEndFragment:{:010}\r\n",
          kHeaderSize + 8, kHeaderSize + 8 + content.size(), kHeaderSize + 8,
          kHeaderSize + 8 + content.size());
      // 固定长度头：占位后补空格/截断到常量（避免 format 宽度算错时偏移漂移）
      header.resize(kHeaderSize, ' ');
      payload = header;
      payload += "<html><body><!--StartFragment-->";
      payload += content;
      payload += "<!--EndFragment--></body></html>";
    } else {
      payload.assign(content);
    }
    if (!::OpenClipboard(window_)) {
      return unexpected(ErrorCode::Io, "打开剪贴板失败（可能被其它进程占用）");
    }
    if (::EmptyClipboard() == 0) {
      ::CloseClipboard();
      return unexpected(ErrorCode::Io, "清空剪贴板失败");
    }
    const UINT format = is_html ? ::RegisterClipboardFormatW(L"HTML Format")
                                : ::RegisterClipboardFormatW(L"Rich Text Format");
    if (format == 0) {
      ::CloseClipboard();
      return unexpected(ErrorCode::Io, "注册剪贴板格式失败");
    }
    // 两个格式各占一块内存，**所有权在 SetClipboardData 成功后才交给系统**；
    // 失败时要自己释放。
    const auto put = [](UINT clipboard_format, const void* data, std::size_t bytes) -> bool {
      HGLOBAL memory = ::GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
      if (memory == nullptr) return false;
      void* target = ::GlobalLock(memory);
      if (target == nullptr) {
        (void)::GlobalFree(memory);
        return false;
      }
      std::memcpy(target, data, bytes);
      ::GlobalUnlock(memory);
      if (::SetClipboardData(clipboard_format, memory) == nullptr) {
        (void)::GlobalFree(memory);
        return false;
      }
      return true;
    };
    // ① 富文本本体（+1 是给尾部 `\0`，接收方有时按 C 串读）
    const bool rich_ok = put(format, payload.data(), payload.size() + 1);
    // ② 纯文本伴生格式：**与富文本无关地尝试**——它失败不应把已经写进去的富文本
    //   弄丢（只说明这个目标用纯文本时拿不到内容，而它本来就可能不支持富文本）。
    const std::wstring wide = to_wide(plain);
    const bool plain_ok =
        !plain.empty() &&
        put(CF_UNICODETEXT, wide.c_str(), (wide.size() + 1) * sizeof(wchar_t));
    ::CloseClipboard();
    if (!rich_ok) return unexpected(ErrorCode::Io, "设置剪贴板富文本失败");
    (void)plain_ok;
    return ok();
  }

  // ── 全局热键（2026-12-01 补齐）──
  //
  // `RegisterHotKey` 的两条硬事实（实测）：
  //
  // 1. **必须带至少一个修饰键**：无修饰的全键位（如单一个 `V`）会被系统拒绝
  //（它会把所有程序的 V 键吞掉）；
  // 2. **组合键全局唯一**：已被其它进程注册过的组合在这里会失败（`ERROR_HOTKEY_ALREADY_REGISTERED`）
  // ——这正是“不能静默失败”的理由。
  //
  // 按下时系统往消息队列发 `WM_HOTKEY`（`wParam` = 我们自己给的 id），
  // 所以窗口过程里把它记入 `hotkey_hits_`。
  [[nodiscard]] auto register_global_hotkey(int id, std::string_view key,
                                             HotkeyModifiers mods) -> Status override {
    if (window_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");
    if (id <= 0) return unexpected(ErrorCode::Invalid, "热键 id 必须为正整数");
    if (key.empty()) return unexpected(ErrorCode::Invalid, "热键必须给出按键名");
    // 映射：字母/数字直接取大写 ASCII（VK 与 ASCII 同值）；
    // `F1`..`F24` 用 VK_F1 + n（与 ASCII 不连续，必须单独算）。
    UINT virtual_key = 0;
    const char letter = key[0];
    if (key.size() == 1U && ((letter >= 'a' && letter <= 'z') || (letter >= 'A' && letter <= 'Z'))) {
      virtual_key = static_cast<UINT>(std::toupper(static_cast<unsigned char>(letter)));
    } else if (key.size() == 1U && letter >= '0' && letter <= '9') {
      virtual_key = static_cast<UINT>(letter);
    } else if ((letter == 'F' || letter == 'f') && key.size() <= 3U) {
      unsigned number = 0;
      for (std::size_t i = 1; i < key.size(); ++i) {
        if (key[i] < '0' || key[i] > '9') {
          return unexpected(ErrorCode::Invalid, std::format("不是合法的功能键：「{}」", key));
        }
        number = number * 10U + static_cast<unsigned>(key[i] - '0');
      }
      if (number < 1U || number > 24U) {
        return unexpected(ErrorCode::Invalid, std::format("功能键只有 F1..F24，收到「{}」", key));
      }
      virtual_key = VK_F1 + (number - 1U);
    } else {
      return unexpected(ErrorCode::Invalid,
                        std::format("不支持的热键键名「{}」（支持单字母/数字与 F1..F24）", key));
    }
    UINT modifiers = 0;
    if (mods.ctrl) modifiers |= MOD_CONTROL;
    if (mods.shift) modifiers |= MOD_SHIFT;
    if (mods.alt) modifiers |= MOD_ALT;
    if (mods.meta) modifiers |= MOD_WIN;
    if (modifiers == 0) {
      // 系统会拒，但自己先拒能给出更清楚的错误（不用靠 `GetLastError` 解释）。
      return unexpected(ErrorCode::Invalid, "全局热键必须带至少一个修饰键");
    }
    // 先注销旧的（`RegisterHotKey` 对同一个 id 重复调用会失败）。
    ::UnregisterHotKey(window_, id);
    if (::RegisterHotKey(window_, id, modifiers, virtual_key) == 0) {
      const DWORD error = ::GetLastError();
      if (error == ERROR_HOTKEY_ALREADY_REGISTERED) {
        return unexpected(ErrorCode::Io, "该组合键已被其它程序占用");
      }
      return unexpected(ErrorCode::Io, std::format("RegisterHotKey 失败（错误码 {}）", error));
    }
    registered_hotkeys_.insert(id);
    return ok();
  }

  void unregister_global_hotkey(int id) override {
    if (window_ == nullptr) return;
    if (registered_hotkeys_.erase(id) == 0U) return;   // 未注册：空操作
    ::UnregisterHotKey(window_, id);
  }

  [[nodiscard]] auto take_triggered_hotkeys() -> std::vector<int> override {
    std::vector<int> out = std::move(hotkey_hits_);
    hotkey_hits_.clear();
    return out;
  }

  /// **模拟**一次热键按下（控制通道 `app.hotkey` / 自动化回归用）。
  ///
  /// ## 为何 win32 后端必须覆写（2026-12-01 修的真实缺口）
  ///
  /// 基类默认返回 `false`（= “本后端不支持模拟”）。而这条能力对 win32 **必须**有：
  /// 真机上热键由系统 `WM_HOTKEY` 送达，自动化进程没法“手动按一下真实键盘”，
  /// 于是驱动方（包括回归测试与歌白）**完全无法验证“按下热键之后发生了什么”**。
  ///
  /// 实测现象：`app hotkey id=1001` 在真实窗口下报
  /// “热键 1001 未注册（或本后端不支持模拟）”，而 `app hotkeys` 同时回
  /// `registered:[1001]` —— 两句话直接矛盾，把排查引向“热键没注册”。
  ///
  /// 语义与 headless 后端一致：**只把 id 推进自己的队列**，与 `WM_HOTKEY`
  /// 走同一条 `hotkey_hits_`，所以后续 `take_triggered_hotkeys()` 看到的
  /// 与真按键完全一样。未注册的 id 返回 false（不伪造“按了一个不存在的键”）。
  [[nodiscard]] auto simulate_hotkey(int id) -> bool override {
    if (registered_hotkeys_.find(id) == registered_hotkeys_.end()) return false;
    hotkey_hits_.push_back(id);
    return true;
  }

  [[nodiscard]] auto registered_global_hotkey_ids() const -> std::vector<int> override {
    std::vector<int> out(registered_hotkeys_.begin(), registered_hotkeys_.end());
    return out;
  }

  [[nodiscard]] auto supports_global_hotkey() const noexcept -> bool override { return true; }

  // ── 按键注入（2026-12-01 补齐）──
  //
  // `SendInput` 发的是**合成输入**：它会进入系统输入队列，目标应用分不出它与
  // 真实键盘（这是分段粘贴能工作的基础）。
  //
  // ## 为何需要 `SHORT` 扫描码
  //
  // 只给虚拟键码（`VK_V`）在当前布局下可能对应另一个物理键（非 QWERTY 布局）；
  // 而 `SendInput` 的 `KEYEVENTF_SCANCODE` 路径能绕过布局直接给物理键。
  // 这里两者都给：`wVk` 给虚拟键、`wScan` 给扫描码，由系统自己选。
  [[nodiscard]] auto simulate_keystroke(std::string_view key, HotkeyModifiers mods)
      -> Status override {
    if (key.size() != 1U) {
      return unexpected(ErrorCode::Invalid, "只支持单字符键（字母/数字）");
    }
    const char letter = key[0];
    UINT virtual_key = 0;
    if ((letter >= 'a' && letter <= 'z') || (letter >= 'A' && letter <= 'Z')) {
      virtual_key = static_cast<UINT>(std::toupper(static_cast<unsigned char>(letter)));
    } else if (letter >= '0' && letter <= '9') {
      virtual_key = static_cast<UINT>(letter);
    } else {
      return unexpected(ErrorCode::Invalid, std::format("不支持注入的键「{}」", key));
    }
  std::vector<INPUT> inputs;
  // 按下与释放**填完全相同的一组键码**（只差 `dwFlags` 那一位）：  // 系统靠 `wVk`/`wScan` 匹配哪一次按下对应哪一次释放。
  const auto push_key = [&inputs](WORD vk, bool release) {
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = vk;
    input.ki.wScan = static_cast<WORD>(::MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    input.ki.dwFlags = release ? KEYEVENTF_KEYUP : 0U;
    inputs.push_back(input);
  };
  const auto push = [&push_key](WORD vk) { push_key(vk, false); };
  // ## 释放事件**必须带上键码**（2026-12-01 修的实测缺陷）
  //
  // 旧写法是 `push_release()` 不带参数——它只把 `dwFlags` 置为
  // `KEYEVENTF_KEYUP`，而 `wVk`/`wScan` 停留在零初始化的 0。于是 `SendInput`
  // 收到的是“释放 VK 0、扫描码 0”——**任何键都没被释放**。
  //
  // 后果不是“偶尔失控”而是**每次注定**：注入 Ctrl+V 之后，Ctrl（以及 shift/alt/win）
  // 与主键全部卡在按下态。实测（同一会话）：贴完最后一段，
  // `GetAsyncKeyState(VK_CONTROL/VK_SHIFT/VK_V)` 三个都报按下，用户接下来
  // 敲的每一个键都变成 Ctrl+某键——看起来就像“程序把键盘弄坏了”。
  const auto push_release = [&push_key](WORD vk) { push_key(vk, true); };
  // 顺序必须：修饰键按下 → 主键按下 → 主键释放 → 修饰键释放。
  // 反了的话目标应用会收到“先按 V 再按 Ctrl”——那是两个单键，不是组合键
  //（实测：粘贴没反应，因为单独一个 `v` 只是输入字母）。
  if (mods.ctrl) push(VK_CONTROL);
  if (mods.shift) push(VK_SHIFT);
  if (mods.alt) push(VK_MENU);
  if (mods.meta) push(VK_LWIN);
  push(static_cast<WORD>(virtual_key));
  push_release(static_cast<WORD>(virtual_key));
  if (mods.meta) push_release(VK_LWIN);
  if (mods.alt) push_release(VK_MENU);
  if (mods.shift) push_release(VK_SHIFT);
  if (mods.ctrl) push_release(VK_CONTROL);
  const UINT sent = ::SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
    if (sent != static_cast<UINT>(inputs.size())) {
      const DWORD error = ::GetLastError();
      // `ERROR_ACCESS_DENIED` 的典型成因：前台窗口是**提权进程**，
      // 而我们是普通权限（UIPI 拦截）。这条必须说清楚，否则用户只会看到“没反应”。
      return unexpected(ErrorCode::Io,
                        error == ERROR_ACCESS_DENIED
                            ? std::string("SendInput 被拦截（前台窗口权限更高，UIPI 限制）")
                            : std::format("SendInput 失败（错误码 {}）", error));
    }
    return ok();
  }

  [[nodiscard]] auto supports_keystroke_injection() const noexcept -> bool override { return true; }

  /// 释放当前按下的修饰键（左右变体全算）。
  ///
  /// 为何要逐个变体发：Windows 的按键状态表按 **`VK_LSHIFT` / `VK_RSHIFT`**
  /// 分开记账，而 `simulate_keystroke` 发的通用 `VK_SHIFT` KEYUP **盖不住**
  /// 用户按住的 `VK_LSHIFT`——这正是“热键触发后前几段丢失”的机理。
  [[nodiscard]] auto release_modifiers() -> Status override {
    // 先查实际状态，只发真正按着的（避免多余事件干扰目标应用）。
    const auto is_down = [](int vk) {
      return (::GetAsyncKeyState(vk) & 0x8000) != 0;
    };
    std::vector<WORD> to_release;
    for (const int vk : {VK_LCONTROL, VK_RCONTROL, VK_LSHIFT, VK_RSHIFT, VK_LMENU, VK_RMENU,
                         VK_LWIN, VK_RWIN}) {
      if (is_down(vk)) to_release.push_back(static_cast<WORD>(vk));
    }
    if (to_release.empty()) return ok();   // 都已经松了
    std::vector<INPUT> inputs;
    inputs.reserve(to_release.size());
    for (const WORD vk : to_release) {
      INPUT input{};
      input.type = INPUT_KEYBOARD;
      input.ki.wVk = vk;
      input.ki.wScan = static_cast<WORD>(::MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
      input.ki.dwFlags = KEYEVENTF_KEYUP;
      inputs.push_back(input);
    }
    const UINT sent = ::SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
    if (sent != static_cast<UINT>(inputs.size())) {
      return unexpected(ErrorCode::Io, std::format("释放修饰键失败（错误码 {}）", ::GetLastError()));
    }
    return ok();
  }

  // ── 前台窗口记忆（2026-12-15）──
  //
  // ## 为何需要它（实测代价）
  //
  // 场景：“回车把历史条目粘回我刚才在用的窗口”。旧实现是
  // “写剪贴板 → 最小化自己 → 发 Ctrl+V”，而 `SendInput` 只送给**当时的前台**：
  // 自己最小化后，系统把前台给了“下一个窗口”（实测是浏览器），
  // 于是那段内容贴到了**毫不相干的窗口**里，目标应用一个字都没收到。
  //
  // 正确顺序：① 记住目标 → ② 最小化自己 → ③ 把前台交回目标 → ④ 发键。
  [[nodiscard]] auto remember_foreground_window() -> Status override {
    const HWND foreground = ::GetForegroundWindow();
    if (foreground == nullptr) {
      return unexpected(ErrorCode::NotFound, "当前没有前台窗口可记");
    }
    // **不能记自己**：调用方通常在自己占着前台时调这个，
    // 记下来再“恢复”回去就是把焦点给了自己（等于什么也没做）。
    if (foreground == window_) {
      return unexpected(ErrorCode::NotFound,
                        "当前前台就是本窗口，没有可记住的外部目标");
    }
    remembered_foreground_ = foreground;
    return ok();
  }

  [[nodiscard]] auto focus_remembered_window() -> Status override {
    const HWND target = remembered_foreground_;
    if (target == nullptr || !::IsWindow(target)) {
      return unexpected(ErrorCode::NotFound, "没有可恢复的前台窗口（未记录或已关闭）");
    }
    // 若目标已最小化，先还原：最小化的窗口拿到前台也收不到粘贴。
    if (::IsIconic(target)) ::ShowWindow(target, SW_RESTORE);
    // ⚠ `SetForegroundWindow` 受**前台激活锁**限制：只有“当前正在处理输入的
    // 前台进程”才能改前台。我们刚最小化了自己，此时调用通常能成功；
    // 失败时用 `AttachThreadInput` + `SetFocus` 的兼容手法——
    // 这是 Windows 上把焦点交给另一个进程的标准做法。
    if (::SetForegroundWindow(target) != 0) return ok();
    const HWND foreground = ::GetForegroundWindow();
    if (foreground == target) return ok();

    const DWORD target_thread = ::GetWindowThreadProcessId(target, nullptr);
    const DWORD self_thread = ::GetCurrentThreadId();
    bool attached = false;
    if (target_thread != 0 && target_thread != self_thread) {
      attached = ::AttachThreadInput(self_thread, target_thread, TRUE) != 0;
    }
    (void)::SetForegroundWindow(target);
    (void)::BringWindowToTop(target);
    if (attached) (void)::AttachThreadInput(self_thread, target_thread, FALSE);
    if (::GetForegroundWindow() != target) {
      return unexpected(ErrorCode::NotFound, "无法把前台交回目标窗口");
    }
    return ok();
  }

  /// `CF_DIB` 内存块 → PNG 字节。
  ///
  /// 支持 **BITMAPINFOHEADER**（40 字节，事实标准）与 **BITMAPV4/V5** 头
  /// （108/124 字节，带显式 alpha 掩码）：它们的像素布局与头字段偏移是兼容的，
  /// 只是多了尾部字段（掩码） —— 所以要按 `biSize` 跳过，不能假设 40。
  /// 位深支持 24 / 32（实践中剪贴板只会出现这两种）。
  [[nodiscard]] static auto dib_to_png(const std::uint8_t* base, std::size_t total)
      -> Result<std::vector<std::uint8_t>> {
    if (base == nullptr || total < 40U) {
      return unexpected(ErrorCode::Invalid, "剪贴板 DIB 太短（不足一个 BITMAPINFOHEADER）");
    }
    const auto* header = reinterpret_cast<const BITMAPINFOHEADER*>(base);
    const std::uint32_t header_size = header->biSize;
    if (header_size < 40U || header_size > total) {
      return unexpected(ErrorCode::Invalid,
                        std::format("剪贴板 DIB 头尺寸非法：{}", header_size));
    }
    const int raw_width = header->biWidth;
    // **负高度 = 自上而下**：这是 DIB 里唯一表示行序的方式，忽略它会把图上下颠倒。
    const bool top_down = header->biHeight < 0;
    const int height = top_down ? -header->biHeight : header->biHeight;
    if (raw_width <= 0 || height <= 0) {
      return unexpected(ErrorCode::Invalid,
                        std::format("剪贴板 DIB 尺寸非法：{}x{}", header->biWidth,
                                    header->biHeight));
    }
    if (header->biPlanes != 1) {
      return unexpected(ErrorCode::Invalid, "剪贴板 DIB 的 biPlanes 不是 1");
    }
    const std::uint16_t depth = header->biBitCount;
    if (depth != 24U && depth != 32U) {
      return unexpected(ErrorCode::Unsupported,
                        std::format("剪贴板 DIB 位深 {} 不支持（只支持 24/32）", depth));
    }
    // 调色板：24/32 位通常是 0 项，但 `biClrUsed` 非零时也必须跳过。
    const std::size_t palette_bytes = static_cast<std::size_t>(header->biClrUsed) * 4U;
    const std::size_t pixel_offset = header_size + palette_bytes;
    const std::size_t bytes_per_pixel = depth / 8U;
    // 行对齐到 4 字节：**24 位宽度为奇数时每行会多 4-pad**，
    // 不按对齐读整张图就会斜切（这是 DIB 最经典的坑）。
    const std::size_t stride = ((static_cast<std::size_t>(raw_width) * bytes_per_pixel) + 3U) & ~3U;
    const std::size_t pixels_bytes = stride * static_cast<std::size_t>(height);
    if (pixel_offset + pixels_bytes > total) {
      return unexpected(ErrorCode::Invalid,
                        std::format("剪贴板 DIB 数据截断：需要 {} 字节，实得 {}",
                                    pixel_offset + pixels_bytes, total));
    }
    st::codec::PngImage image{};
    image.width = static_cast<std::uint32_t>(raw_width);
    image.height = static_cast<std::uint32_t>(height);
    image.rgba.resize(static_cast<std::size_t>(raw_width) * static_cast<std::size_t>(height) * 4U);
    // 32 位 DIB 的 alpha 语义：**实测绝大多数是 0**（GDI 不填 alpha），
    // 全信它会把整张图变全透明。判据：全图 alpha 全 0 → 当作全不透明。
    bool any_alpha = false;
    const std::uint8_t* pixels = base + pixel_offset;
    for (int y = 0; y < height; ++y) {
      const std::size_t source_row = top_down ? static_cast<std::size_t>(y)
                                              : static_cast<std::size_t>(height - 1 - y);
      const std::uint8_t* row = pixels + source_row * stride;
      auto* target = image.rgba.data() +
                     static_cast<std::size_t>(y) * static_cast<std::size_t>(raw_width) * 4U;
      for (int x = 0; x < raw_width; ++x) {
        const std::uint8_t* source = row + static_cast<std::size_t>(x) * bytes_per_pixel;
        target[static_cast<std::size_t>(x) * 4U + 0U] = source[2];   // BGR(A)
        target[static_cast<std::size_t>(x) * 4U + 1U] = source[1];
        target[static_cast<std::size_t>(x) * 4U + 2U] = source[0];
        const std::uint8_t alpha = depth == 32U ? source[3] : 0xFFU;
        target[static_cast<std::size_t>(x) * 4U + 3U] = alpha;
        if (alpha != 0U) any_alpha = true;
      }
    }
    if (depth == 32U && !any_alpha) {
      for (std::size_t i = 3U; i < image.rgba.size(); i += 4U) image.rgba[i] = 0xFFU;
    }
    return st::codec::png_encode(image, 6);
  }

  // **尺寸重建发生在取画布时**，不在 present()。
  //
  // 时序原因（真实缺陷）：render_frame 的顺序是"取画布 → 画 → present"。
  // 重建若放在 present()，本帧画的是**旧**画布，present 时才换新画布——
  // 新画布是**空的**，而"下一帧重画"没有必然触发（repaint 只在逻辑尺寸
  // 又变化时置位，已经变过了）→ 屏幕停留在拉伸的旧内容上，直到某个
  // 输入事件再触发重绘。用户实测"最大化后没有立即变锐利"就是这个时序。
  // 放在 framebuffer()：重建 → 本帧就画进新画布 → present 一帧到位。
  //
  // ⚠ **不再有 `!in_size_loop_` 这个条件**。旧实现在拖动模态循环里跳过重建
  // （怕的是"每个中间尺寸都做全套重建"），结果是：拖动中虽然被驱动着重画，
  // 但每帧都画进**旧尺寸**的画布，再由 DXGI 拉到新客户区——实测拖动中画面仍有
  // 25.5% 像素与"同尺寸正确渲染"不同（内容整体被横向拉了 ~1.16 倍）。
  // 现在重建已经变便宜（见 `resize_buffers_in_place`），拖动期间必须真重建。
  [[nodiscard]] auto framebuffer() -> raster::Surface& override {
    // **画布必须跟客户区一致**（不变式，每帧守卫一次）。
    //
    // 为何在这里兜底：窗口尺寸可能被**外部**改变而 `WM_SIZE` 没走到我们的
    // 重建路径（系统夹窗口、最大化、DPI 迁移、窗口管理器干预……）。一旦画布大于
    // 客户区，超出那部分**永远不会显示**，用户看到的就是“内容只占左上角”。
    //
    // 代价：每帧一次 `GetClientRect`（~百纳秒级），而它换来的是
    // “无论哪条路径改了窗口，画布都不会与它脱节”。这是结构性防护，
    // 不依赖任何一条路径记得调 `sync_buffers_to_client`。
    if (window_ != nullptr && surface_ != nullptr) {
      RECT client{};
      if (::GetClientRect(window_, &client) != 0) {
        const int cw = static_cast<int>(client.right);
        const int ch = static_cast<int>(client.bottom);
        if (cw > 0 && ch > 0 &&
            (cw != surface_->physical_width() || ch != surface_->physical_height())) {
          size_dirty_ = true;   // 与 `WM_SIZE` 同一条重建路径
        }
      }
    }
    if (size_dirty_) {
      size_dirty_ = false;
      (void)sync_buffers_to_client(scale_);
    }
    // 延迟升级：后台 GPU 就绪后，在这里换型（被 `upgrade_paused_` 暂停时不动）。
    try_upgrade_to_gpu();
    // 应用**取走画布** = 接下来就要往里画。
    //
    // 为何在这里置位而不只在 `present()`：`WM_PAINT` 随时可能插入（系统重绘），
    // 而「应用正在画」与「画布里有上帧内容」必须在同一个事实面上——否则
    // 尺寸变化后系统重绘抢在首帧绘制之前，就会把全零画布贴出去（本类修改的起因）。
    // 置真之后即使内容只画了一半，也比一块纯黑更接近真实（且下一帧就补齐）。
    canvas_painted_ = true;
    return *surface_;
  }

  /// 拖动/缩放中"尺寸已变、需要重画"时由后端同步重画一帧（接口契约见 `shell.hpp`）。
  void set_resize_repaint(std::function<void()> repaint) override {
    repaint_ = std::move(repaint);
  }

  /// 启动动画期间**暂停 GPU 换型**（见 `Backend::pause_deferred_upgrade`）。
  void pause_deferred_upgrade(bool paused) override { upgrade_paused_ = paused; }

  [[nodiscard]] auto renderer_name() const noexcept -> std::string_view override {
    return renderer_name_;
  }
  [[nodiscard]] auto renderer_note() const -> std::string override { return renderer_note_; }
  /// “本该上屏却没上屏”的帧数。
  ///
  /// 为何要单独立一个可观测项：`frame_count()` 只数“真的送出了”的帧，于是
  /// “软件路径下一帧都没上屏”与“主循环根本没在跑”在计数器上长得一模一样，
  /// 而两者要查的地方完全不同。>0 就是“调了 present、但没送到屏幕”。
  [[nodiscard]] auto present_skipped() const noexcept -> std::uint64_t override {
    return present_skipped_;
  }
  [[nodiscard]] auto frame_count() const noexcept -> std::uint64_t override { return frames_; }
  /// 应用告知本帧唯一被改动的区域（逻辑像素；空 = 整帧）。
  ///
  /// ⚠ 本后端**不据此做局部上屏**：swapchain 是 `DXGI_SWAP_EFFECT_DISCARD`，
  /// `Present` 后后备缓冲内容未定义，只拷损坏区会留黑块（实测 NVIDIA L20-6Q
  /// 上大片黑区）。要靠它省拷贝量，得先换成保留型 swapchain（`FLIP_SEQUENTIAL`）
  /// 并重做上屏路径。现在只记录逻辑像素区域供诊断，不参与像素搬运。
  void set_present_region(math::IntRect region) override { present_region_ = region; }

  [[nodiscard]] auto device_scale() const noexcept -> float override { return scale_; }

  /// 自检：窗口给的**物理客户区坐标** → UI 逻辑坐标。
  ///
  /// 与 `to_logical(LPARAM)` 同一公式（那是事件路径用的），这里把公式**暴露出去**
  /// 供验证工具断言。为何需要单独暴露（2026-11-29，一个真实的验证困境）：
  /// 控制通道 `input.mouse` 收的就是逻辑坐标（直接写 `event.position`，
  /// 不经过换算），用它测等于“自己验证自己”；而真实鼠标注入需要额外工具。
  ///
  /// 默认实现是恒等（无头/无缩放概念的后端），在 1.25/1.5 这些**非整数**缩放下
  /// 恒等 = 错，而那个错在 scale=1.0 下数学上不可见——所以它必须可被单独量到。
  [[nodiscard]] auto pointer_to_logical(math::Point surface) const noexcept
      -> math::Point override {
    const float s = scale_ > 0.0f ? scale_ : 1.0f;
    return math::Point{surface.x / s, surface.y / s};
  }

  // ── 原生子窗口宿主的几何工具 ──

  /// 逻辑像素矩形 → 父窗口客户区物理矩形。
  ///
  /// `SetWindowPos(child, ..., parent)` 的坐标**已经是相对父客户区**的，所以只需
  /// 逻辑 `× scale` 一步；不需要 `ClientToScreen`（多了会把窗口位置算进去两次，
  /// 现象是嵌入物整体偏一个窗口位置）。
  [[nodiscard]] static auto to_client_rect(math::Rect bounds, float safe_scale) -> RECT {
    RECT rect{};
    rect.left = static_cast<LONG>(std::lround(bounds.x * safe_scale));
    rect.top = static_cast<LONG>(std::lround(bounds.y * safe_scale));
    rect.right = static_cast<LONG>(std::lround((bounds.x + bounds.width) * safe_scale));
    rect.bottom = static_cast<LONG>(std::lround((bounds.y + bounds.height) * safe_scale));
    return rect;
  }

  /// 找外部窗口里的**真内容子窗口**（典型：浏览器的渲染视口）。
  ///
  /// 为什么要找它而不是直接用外部窗口的客户区：目标程序（浏览器）把标题栏画在
  /// **客户区内部**，所以客户区顶部 ≠ 真内容顶部。只有拿到内容子窗口的矩形才能对齐。
  ///
  /// ## 为什么不能只取“面积最大的子窗口”
  ///
  /// 实测（Chrome/Edge）：两个子窗口面积几乎一样大——
  ///
  /// | 类名 | 位置 | 意义 |
  /// |---|---|---|
  /// | `Intermediate D3D Window` | 从**窗口顶端**开始（含标题栏那块） | 合成层载体，不是内容 |
  /// | `Chrome_RenderWidgetHostHWND` | 从**标题栏下方**开始 | 真渲染视口 |
  ///
  /// 取面积最大的会拿到 D3D 层：它的 top 相对客户区是负的（正好是标题栏高度），
  /// 于是“量出来的偏移”永远是窗口顶端而不是内容顶端 —— 表现为内容被多顶了一截、
  /// 底边溢出。而**所有属性面读数看着都正常**（都读的是同一个错窗口）。
  ///
  /// ## 判据
  ///
  /// 真内容必须在窗口客户区的**顶边之下**（标题栏是它上面的东西）。所以：
  /// 只在“top 严格大于客户区 top”的可见子窗口里取面积最大的。
  /// 一个都没有（无标题栏的应用）时，退回“取面积最大的”——那种情况下
  /// 整个客户区就是内容，面积最大者对。
  [[nodiscard]] static auto detect_content_window(HWND parent) -> HWND {
    if (parent == nullptr) return nullptr;
    struct Ctx {
      HWND below_bar;
      long long below_area;
      HWND largest;
      long long largest_area;
      LONG client_top;
    } ctx{nullptr, 0, nullptr, 0, 0};
    POINT client_top_left{0, 0};
    ::ClientToScreen(parent, &client_top_left);
    ctx.client_top = client_top_left.y;
    ::EnumChildWindows(
        parent,
        [](HWND hwnd, LPARAM param) -> BOOL {
          auto* c = reinterpret_cast<Ctx*>(param);
          if (::IsWindowVisible(hwnd) == 0) return TRUE;
          RECT rc{};
          ::GetWindowRect(hwnd, &rc);
          const long long area = static_cast<long long>(rc.right - rc.left) *
                                 static_cast<long long>(rc.bottom - rc.top);
          if (area > c->largest_area) {
            c->largest_area = area;
            c->largest = hwnd;
          }
          // 真内容在标题栏下方：top 严格大于客户区顶边。
          if (rc.top > c->client_top && area > c->below_area) {
            c->below_area = area;
            c->below_bar = hwnd;
          }
          return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return ctx.below_bar != nullptr ? ctx.below_bar : ctx.largest;
  }

  /// 外部窗口客户区内，真内容顶边的偏移 = 它自绘标题栏的高度。
  ///
  /// **只读几何，不读像素**。实测教训（见报告 §9.3）：像素判据在标题栏上四种
  /// 写法全部不准——标题栏内部有图标/白字/亮线，不是一种纯色；而且探针若
  /// DPI-unaware，同一标题栏会在不同位置量出 38/44/49/58/66 五个值。
  /// 几何矩形与位置无关，是唯一稳定通道。
  [[nodiscard]] auto detect_title_bar_height(HWND child) const -> int {
    if (child == nullptr) return 0;
    HWND content = detect_content_window(child);
    if (content == nullptr) return 0;
    RECT content_rect{};
    ::GetWindowRect(content, &content_rect);
    POINT top_left{content_rect.left, content_rect.top};
    ::ScreenToClient(child, &top_left);
    // 只信非负值：负偏移意味着内容窗口跑到客户区外（异常形态），
    // 那时当作“无标题栏”处理，比拿个负数当偏移安全。
    return top_left.y > 0 ? static_cast<int>(top_left.y) : 0;
  }

  [[nodiscard]] auto logical_size() const noexcept -> math::Size override {
    // 用**精确**值（物理 / scale）而不是取整后的整数：布局按它排布，
    // 取整会让右侧/底部留下 1px 的空隙或溢出，与画布实际可绘区域不符。
    return math::Size{logical_width_exact_, logical_height_exact_};
  }

  /// 当前显示器**工作区**（已扣任务栏）的逻辑尺寸。
  ///
  /// 不用 `SystemParametersInfo(SPI_GETWORKAREA)`：它给的是**主屏**的物理工作区，
  /// 多显示器下会把窗口放在副屏时的尺寸算错。`MonitorFromWindow` 拿窗口**所在**
  /// 那块屏，`MONITORINFO.rcWork` 已扣掉该屏的任务栏，再除以本窗口 DPI 得到逻辑值。
  [[nodiscard]] auto work_area_logical() const noexcept -> math::Size override {
    MONITORINFO info{};
    info.cbSize = sizeof(MONITORINFO);
    const HMONITOR monitor = ::MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST);
    if (monitor == nullptr || ::GetMonitorInfoW(monitor, &info) == 0) {
      return logical_size();   // 拿不到就当作“窗口本身是全部可用空间”
    }
    const RECT& work = info.rcWork;
    const float s = scale_ > 0.0f ? scale_ : 1.0f;
    return math::Size{static_cast<float>(work.right - work.left) / s,
                      static_cast<float>(work.bottom - work.top) / s};
  }
  /// 最小可用逻辑视口：低于这个尺寸界面会互相挤压（侧栏 + 编辑区 + 状态栏）。
  [[nodiscard]] auto min_logical_size() const noexcept -> math::Size override {
    return math::Size{640.0f, 400.0f};
  }
  /// 启动期改尺寸：**先藏窗口、再改，且无论成败都把 `shown_` 复位**。
  ///
  /// 为何把 `shown_` 也复位：那个位是“窗口已露过面”的判据，
  /// 隐藏后它就不再为真；不复位会让后面的 `show_when_ready()` 走幂等分支
  /// （只补 present 不再 `ShowWindow`）——窗口就永远不出来了。
  [[nodiscard]] auto resize_hidden_for_startup(int width_logical, int height_logical)
      -> Status override {
    if (window_ == nullptr) return unexpected(ErrorCode::Io, "窗口未创建");
    const bool was_shown = shown_;
    if (was_shown) {
      ::ShowWindow(window_, SW_HIDE);
      shown_ = false;
    }
    const auto resized = set_size(width_logical, height_logical);
    // 失败也把 `shown_` 归零：此时窗口已经藏了，不归零就再也不会被显出来。
    // 宁可“尺寸没改对但界面能看到”，不要“尺寸改了但窗口消失”。
    shown_ = false;
    return resized;
  }

  /// 把窗口移到**它所在那块显示器工作区的中心**（尺寸不动）。
  ///
  /// 为何单独成一个方法、且用 `MonitorFromWindow` 而不是主屏：多显示器下窗口可能落在
  /// 副屏，拿主屏工作区算会把窗口搬到另一块屏上（实测口径错位那类最难查的缺陷）。
  /// `rcWork` 已扣除任务栏，所以居中后四边都有余量——这也是外阴影可见的前提
  /// （影子层要向外扩 `shadow_margin`，窗口贴边时那一侧的阴影就在屏外）。
  auto center_window() -> Status override {
    if (window_ == nullptr) return unexpected(ErrorCode::Invalid, "窗口未创建");
    MONITORINFO info{};
    info.cbSize = sizeof(MONITORINFO);
    const HMONITOR monitor = ::MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST);
    if (monitor == nullptr || ::GetMonitorInfoW(monitor, &info) == 0) {
      return unexpected(ErrorCode::Unsupported, "拿不到窗口所在显示器的工作区");
    }
    RECT current{};
    if (::GetWindowRect(window_, &current) == 0) {
      return unexpected(ErrorCode::Io, "GetWindowRect 失败");
    }
    const RECT& work = info.rcWork;
    // 居中数学走**共享纯函数**（与 X11 同一份）：两边各写一遍就会差 1px，
    // 而那种偏差只在真屏上看得到、很难归因。
    const math::IntPoint origin = centered_origin(
        math::IntRect{static_cast<int>(current.left), static_cast<int>(current.top),
                      static_cast<int>(current.right - current.left),
                      static_cast<int>(current.bottom - current.top)},
        math::IntRect{static_cast<int>(work.left), static_cast<int>(work.top),
                      static_cast<int>(work.right - work.left),
                      static_cast<int>(work.bottom - work.top)});
    // 已经居中就不动：避免启动时无意义的 SetWindowPos（会多一次重绘）。
    if (origin.x == static_cast<int>(current.left) && origin.y == static_cast<int>(current.top)) {
      return ok();
    }
    if (::SetWindowPos(window_, nullptr, origin.x, origin.y, 0, 0,
                       SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE) == 0) {
      return unexpected(ErrorCode::Io, "SetWindowPos 失败");
    }
    return ok();
  }

  /// 把窗口铺满**它所在那块显示器**（`rcMonitor`，含系统任务栏条带）。
  ///
  /// 与 `fit_window_to_work_area` 的区别只有“用哪块矩形”：那个用 `rcWork` 且留 92%
  /// 边距（普通应用要留边），这个用整块显示器且**零边距**（桌面壳要取代它）。
  auto fit_window_to_monitor() -> Status override {
    if (window_ == nullptr) return unexpected(ErrorCode::Invalid, "窗口未创建");
    MONITORINFO info{};
    info.cbSize = sizeof(MONITORINFO);
    const HMONITOR monitor = ::MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST);
    if (monitor == nullptr || ::GetMonitorInfoW(monitor, &info) == 0) {
      return unexpected(ErrorCode::Unsupported, "拿不到窗口所在显示器的矩形");
    }
    const math::IntRect rect = monitor_fill_rect(
        math::IntRect{static_cast<int>(info.rcMonitor.left), static_cast<int>(info.rcMonitor.top),
                      static_cast<int>(info.rcMonitor.right - info.rcMonitor.left),
                      static_cast<int>(info.rcMonitor.bottom - info.rcMonitor.top)});
    if (rect.is_empty()) return unexpected(ErrorCode::Unsupported, "显示器矩形无效");
    // 已经铺满就不动：避免启动时一次无意义的 SetWindowPos（会多一次重绘）。
    RECT current{};
    if (::GetWindowRect(window_, &current) != 0 && current.left == rect.x &&
        current.top == rect.y && (current.right - current.left) == rect.width &&
        (current.bottom - current.top) == rect.height) {
      return ok();
    }
    // `SWP_NOACTIVATE`：铺满屏不该抢焦点（桌面壳不是前台应用）。
    // 不传 `SWP_NOZORDER`——保留当前 Z 序；置底由 `stay_at_bottom_` 单独监督。
    if (::SetWindowPos(window_, nullptr, rect.x, rect.y, rect.width, rect.height,
                       SWP_NOACTIVATE | SWP_FRAMECHANGED) == 0) {
      return unexpected(ErrorCode::Io, "SetWindowPos 失败");
    }
    // 与 `fit_window_to_work_area` 同一收尾：改完必须重同步缓冲（与 WM_SIZE 同一条路径）。
    return sync_buffers_to_client(scale_);
  }

  /// 设/取消“钉在最底层”。
  ///
  /// ## 为何不是一次性 `SetWindowPos(HWND_BOTTOM)`
  ///
  /// 那只能管当下。窗口被点击、另一个应用抢前台、被最小化后恢复——任意一件事都会
  /// 把它顶到别处。所以这里设的是**一个位**（`stay_at_bottom_`），真正的置底在
  /// 窗口过程的 `WM_WINDOWPOSCHANGING` 里**每次改 Z 序时强制改写**。
  [[nodiscard]] auto set_stay_at_bottom(bool enabled) -> Status override {
    if (window_ == nullptr) return unexpected(ErrorCode::Invalid, "窗口未创建");
    stay_at_bottom_ = enabled;
    if (enabled) {
      (void)::SetWindowPos(window_, HWND_BOTTOM, 0, 0, 0, 0,
                           SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    return ok();
  }

  /// 显示/隐藏系统任务栏（`Shell_TrayWnd`）。
  ///
  /// ## 为何必须配一个**守卫进程**（2026-11-15，实测代价）
  ///
  /// `ShowWindow(SW_HIDE)` 改的是 **explorer 的**窗口：那是进程外的全局状态。正常退出
  /// 走 `WM_DESTROY` 能还原，但这三条路径**都不会**执行任何 C++ 代码：
  ///
  /// | 路径 | 实测结果 |
  /// |---|---|
  /// | 任务管理器“结束任务” / `TerminateProcess` | 任务栏**永久隐藏** |
  /// | 进程崩溃（未处理异常） | 同上 |
  /// | 断电/注销后重登 | 任务栏正常（explorer 重建） |
  ///
  /// 而“桌面壳开机自启 + 被强杀一次”是很容易撞到的组合——用户会失去任务栏且
  /// 自己完全不知道怎么同复。所以隐藏任务栏时**同时拉起一个同名 exe 的守卫子进程**
  /// （`--taskbar-guard`）：它不建窗口，只等父进程结束（std 句柄 + `WaitForSingleObject`），
  /// 一旦父进程没了（**包括被强杀**），立即 `ShowWindow(SW_SHOW)` 后退出。
  ///
  /// 选“同 exe 子进程”而不是脚本（VBScript/PowerShell）的理由：
  /// ① 无可执行文件路径依赖（分发形态下临时目录不一定可写、杀毒软件会拦脚本）；
  /// ② 逻辑不发散（还原代码就在本文件，与隐藏代码同一份常量）；
  /// ③ 无新进程类型（不引入 `wscript.exe` 这类“用户会问这是什么”的东西）。
  [[nodiscard]] auto set_system_taskbar_visible(bool show) -> Status override {
    const HWND taskbar = ::FindWindowW(L"Shell_TrayWnd", nullptr);
    if (taskbar == nullptr) {
      // explorer 没跑（或不是标准 shell）：不是错误，如实报“控制不了”。
      return unexpected(ErrorCode::Unsupported, "未找到系统任务栏（Shell_TrayWnd）");
    }
    if (show) {
      // **先显任务栏、再收守卫**：反过来会有一个窗口（守卫已退、任务栏还藏）。
      ::ShowWindow(taskbar, SW_SHOW);
      stop_taskbar_guard();
      system_taskbar_hidden_ = false;
      ST_LOG_INFO("系统任务栏已还原");
      return ok();
    }
    ::ShowWindow(taskbar, SW_HIDE);
    system_taskbar_hidden_ = true;
    // 先拉守卫再返回：中间不加长“已隐藏但无守卫”的窗口期
    //（那几微秒恰好强杀就还是会丢任务栏，但这是能接受的最小窗口）。
    start_taskbar_guard();
    ST_LOG_INFO("系统任务栏已隐藏（守卫：{}）",
                taskbar_guard_ != nullptr ? "已启动" : "启动失败");
    return ok();
  }

  /// 拉起守卫子进程（幂等：已在跑就不重复拉）。
  ///
  /// 守卫是**同一个 exe** 的 `--taskbar-guard <pid>` 模式（不建窗、不读配置、不画任何
  /// 东西，只轮询父进程是否还在；父走了就还原任务栏）。应用层负责它的实现，
  /// 后端只负责拉起来与收掉。
  ///
  /// 为何不在这里写守卫逻辑：它要知道自己的 exe 路径与参数语义——那是**应用**的
  /// 知识；后端只该知道“需要有一个存活监视”。这个分工也让无头/X11 后端零成本
  /// （它们根本不支持隐藏任务栏）。
  void start_taskbar_guard() {
    if (taskbar_guard_ != nullptr) return;
    wchar_t self[MAX_PATH]{};
    if (::GetModuleFileNameW(nullptr, self, MAX_PATH) == 0) return;
    std::wstring command = L"\"";
    command.append(self);
    command.append(L"\" --taskbar-guard ");
    command.append(std::to_wstring(static_cast<std::uint32_t>(::GetCurrentProcessId())));
    // `CreateProcessW` 的第二参数是 `LPWSTR`（可能原地修改），必须给可写缓冲。
    std::vector<wchar_t> buffer(command.begin(), command.end());
    buffer.push_back(L'\0');
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION child{};
    if (::CreateProcessW(nullptr, buffer.data(), nullptr, nullptr, FALSE,
                         CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, nullptr, &startup,
                         &child) == 0) {
      ST_LOG_WARN("任务栏守卫没起来（{}）：强杀本程序后需手动还原任务栏（或重启 explorer）",
                  static_cast<int>(::GetLastError()));
      return;
    }
    ::CloseHandle(child.hThread);
    taskbar_guard_ = child.hProcess;
    ST_LOG_INFO("任务栏守卫已启动（pid={}）", static_cast<int>(child.dwProcessId));
  }

  /// 结束守卫（幂等）。
  ///
  /// 为何是 `TerminateProcess` 而不是“给个信号让它自己退”：守卫阻塞在等待里，
  /// 让它优雅退出要多一条通信通道（命名事件/管道）；而它完全没有状态
  /// （唯一的动作是 `ShowWindow(SW_SHOW)`，且那一步在父进程正常还原时已经做过）。
  void stop_taskbar_guard() {
    if (taskbar_guard_ == nullptr) return;
    (void)::TerminateProcess(taskbar_guard_, 0);
    ::CloseHandle(taskbar_guard_);
    taskbar_guard_ = nullptr;
  }

  /// 把窗口开到**屏幕工作区**（DPI 适配的主路径：不是“超屏才缩”，而是“按屏幕铺开”）。
  ///
  /// 为何不是“只夹上限”：实测用户场景——屏幕 3840×2160、DPI 1.5 ⇒ 工作区
  /// 2560×1392 逻辑，而应用的期望尺寸是 1440×900。只夹上限时窗口就一直停在
  /// 1440×900（占屏 56%×65%），**右边与下方全是桌面**，用户描述为“页面混乱、不可用”。
  /// 桌面应用的正确行为是像 IDEA/VSCode 那样**按可用区域铺开**。
  ///
  /// 仍保留两个边界：不小于 `min_logical_size()`（否则三栏挤在一起），
  /// 不大于工作区 92%（留边距，不贴死屏幕边）。
  ///
  /// `sizable = true` 时连**小**也放大；用于“首次打开”与“用户点了重置布局”。
  /// `sizable = false` 时只缩不放大——用户手动调过窗口尺寸后不该被每帧抹回。
  auto fit_window_to_work_area() -> Status override {
    if (window_ == nullptr) return unexpected(ErrorCode::Invalid, "窗口未创建");
    const math::Size work = work_area_logical();
    const math::Size min_size = min_logical_size();
    if (work.width <= 0.0f || work.height <= 0.0f) {
      return unexpected(ErrorCode::Unsupported, "拿不到工作区尺寸");
    }
    // 目标 = 工作区 92%，但夹在 [最小可用, 工作区 92%] 之间。
    const float target_w = std::max(min_size.width, work.width * 0.92f);
    const float target_h = std::max(min_size.height, work.height * 0.92f);
    const math::Size current = logical_size();
    // 已经接近目标（±2px）就不动：避免每次启动都是“无意义的 SetWindowPos”。
    if (std::abs(current.width - target_w) <= 2.0f && std::abs(current.height - target_h) <= 2.0f) {
      return ok();
    }
    const float s = scale_ > 0.0f ? scale_ : 1.0f;
    const auto client_w = static_cast<int>(std::lround(target_w * s));
    const auto client_h = static_cast<int>(std::lround(target_h * s));

    // **只改尺寸，不碰位置**。
    //
    // 为何分开（旧写法在这里顺手居中）：居中在任何尺寸下都该做，包括走
    // `fill_work_area = false` 跳过本函数的小窗口应用（相期那类常驻卡片）——
    // 它们以前直接建在 (0,0)，即屏幕左上角。而 X11/Wayland 根本不进本函数，
    // 同样只能靠 `center_window`。三处口径收成一处的判据：
    // 位置只能由一个方法决定。
    if (!::SetWindowPos(window_, nullptr, 0, 0, client_w, client_h,
                        SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE)) {
      return unexpected(ErrorCode::Invalid, "SetWindowPos 失败");
    }
    // 改完必须重同步缓冲（与 WM_SIZE 同一条路径）。
    return sync_buffers_to_client(scale_);
  }

  /// 按**当前 `scale_`** 把 `logical_width_/height_` 夹到屏幕能容纳的范围内。
  ///
  /// 为何是“逻辑尺寸”而不是“窗口像素”：`resize_window_to_scale()` 的输入是逻辑尺寸，
  /// 它乘以 `scale_` 得客户区。屏幕容量是个**物理**量，所以先把工作区物理尺寸
  /// 除回逻辑（按同一 `scale_`），再夹逻辑值。
  [[nodiscard]] auto clamp_logical_to_work_area() -> Status {
    MONITORINFO info{};
    info.cbSize = sizeof(MONITORINFO);
    const HMONITOR monitor = ::MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST);
    if (monitor == nullptr || ::GetMonitorInfoW(monitor, &info) == 0) {
      return unexpected(ErrorCode::Unsupported, "拿不到工作区");
    }
    const float s = scale_ > 0.0f ? scale_ : 1.0f;
    const float work_w = static_cast<float>(info.rcWork.right - info.rcWork.left) / s;
    const float work_h = static_cast<float>(info.rcWork.bottom - info.rcWork.top) / s;
    if (work_w <= 0.0f || work_h <= 0.0f) {
      return unexpected(ErrorCode::Unsupported, "工作区尺寸无效");
    }
    // **只缩不放大**：名字是“夹到工作区”，所以当前尺寸不超工作区时**一律不动**。
    //
    // 这里曾经写成“直接开到工作区 92%”——那与函数名相反，效果是任何窗口
    // 不论请求多小都被撑到满屏（实测：相期请求 460×620，实际得到 2355×1280，
    // 用户看到的是“窗口没有圆角”，实际是窗口比屏幕还大、圆角在屏外）。
    // 铺开是另一个函数的职责（`fit_window_to_work_area`，且由
    // `AppOptions::fill_work_area` 开关控制）。
    const math::Size current = logical_size();
    const float limit_w = work_w;
    const float limit_h = work_h;
    if (current.width <= limit_w && current.height <= limit_h) return ok();
    const math::Size min_size = min_logical_size();
    logical_width_ = std::max(1, static_cast<int>(std::lround(
        current.width > limit_w ? std::max(min_size.width, limit_w) : current.width)));
    logical_height_ = std::max(1, static_cast<int>(std::lround(
        current.height > limit_h ? std::max(min_size.height, limit_h) : current.height)));
    logical_width_exact_ = static_cast<float>(logical_width_);
    logical_height_exact_ = static_cast<float>(logical_height_);
    return ok();
  }

  auto set_device_scale(float scale) -> Status override {
    if (scale <= 0.0f) return unexpected(ErrorCode::Invalid, "DPI 缩放必须为正数");
    // **页面缩放不改窗口尺寸**（2026-10-20 修的真实缺陷）。
    //
    // 旧序试图把客户区改成「逻辑 × 新 scale」——那在工作区放不下时会被系统卡住，
    // 而 `scale_` 已改成新值 ⇒ 布局按「画布 / 新 scale」算逻辑尺寸，比真实可用空间小，
    // 于是内容只占左上角（实测：窗口 3533×1921、scale=2.0 ⇒ 布局按 1766 逻辑宽，
    // 实际内容只画到 2650 = 1766×1.5 像素处，**右边与下边各空 25%**）。
    //
    // 正确语义（与 IDEA/VSCode 的“放大页面”一致）：**窗口不动，视野变小**。
    // 即：物理客户区不变，逻辑视口 = 客户区 / 新 scale——放大一档就少显示一些内容，
    // 而不是把窗口撑到屏幕外面去。
    //
    // ⚠ **不要在这里先写 `scale_`**：`allocate_buffers` 靠“新旧 scale 是否不同”
    // 来判定能否走“原地换缓冲”快路径（那条路不更新画布的缩放，会让绘制用旧缩放）。
    // 提前赋值会让比较简化为 `|x - x| = 0` ⇒ 恒认定为“没改缩放” ⇒ 快路径照走 ⇒
    // 布局按新逻辑尺寸、绘制却按旧缩放（实测就是这个 bug：1676 逻辑布局、1.5 绘制）。
    // 因此把缩放变更交给 `sync_buffers_to_client` → `allocate_buffers` 一次性完成。
    return sync_buffers_to_client(scale);
  }

 private:
  /// 把当前语义光标落到系统光标上。
  ///
  /// 用**数值型资源 ID** 而不是 `IDC_*` 宏：那批宏在 MinGW 下是 ANSI 资源
  ///（`MAKEINTRESOURCEA`），与宽字符 API 的类型不匹配；而它们本身就是
  /// 固定的整数序数，直接写数值更直白（与上面 `hCursor` 用 32512 同一理由）。
  void apply_cursor() {
    ::SetCursor(::LoadCursorW(nullptr, MAKEINTRESOURCEW(cursor_resource_id(cursor_))));
  }

  /// 语义光标 → Windows 标准光标资源号（`IDC_*` 的数值形式）。
  ///
  /// 对照表刻意**只映射有标准对应的那些**：Windows 没有“禁用”以外的
  /// 更多语义，缺的就落到箭头（`NotAllowed` 用 `IDC_NO`，那是唯一有专属
  /// 图标的禁止态）。自绘光标（如更细的双向箭头）留待将来。
  [[nodiscard]] static auto cursor_resource_id(ui::MouseCursor cursor) noexcept -> int {
    switch (cursor) {
      case ui::MouseCursor::Arrow: return 32512;      // IDC_ARROW
      case ui::MouseCursor::Hand: return 32649;       // IDC_HAND（Win2000+ 的手形）
      case ui::MouseCursor::Text: return 32513;       // IDC_IBEAM
      case ui::MouseCursor::ResizeH: return 32644;    // IDC_SIZEWE
      case ui::MouseCursor::ResizeV: return 32645;    // IDC_SIZENS
      case ui::MouseCursor::ResizeNWSE: return 32642; // IDC_SIZENWSE
      case ui::MouseCursor::ResizeNESW: return 32643; // IDC_SIZENESW
      case ui::MouseCursor::Move: return 32646;       // IDC_SIZEALL
          case ui::MouseCursor::Crosshair: return 32515;  // IDC_CROSS
    case ui::MouseCursor::NotAllowed: return 32648; // IDC_NO
    // 滚动条：用**系统默认箭头**（与 VSCode 的滚动条一致，不是 I-beam、也不是双向箭头）。
    // 语义枚举不能省：`Arrow` 在 `cursor_at` 里兼着“交给上层”的含义，
    // 若把 `Scroll` 也映射成 Arrow，那一层就分不清“我要箭头”与“我没意见”。
    case ui::MouseCursor::Scroll: return 32512;     // IDC_ARROW
    }
    return 32512;
  }

  /// 窗口实际 DPI 缩放（优先 `GetDpiForWindow`，Win10 以下退回屏幕 DC 的 LOGPIXELSX）。
  [[nodiscard]] static auto query_window_scale(HWND window, float fallback) -> float {

    const UINT window_dpi = ::GetDpiForWindow(window);
    if (window_dpi > 0) return static_cast<float>(window_dpi) / 96.0f;
    if (HDC dc = ::GetDC(nullptr); dc != nullptr) {
      const int screen_dpi = ::GetDeviceCaps(dc, LOGPIXELSX);
      ::ReleaseDC(nullptr, dc);
      if (screen_dpi > 0) return static_cast<float>(screen_dpi) / 96.0f;
    }
    return fallback;
  }

  /// 按逻辑尺寸 + 缩放重建帧缓冲与 DIB（32bpp BGRA，正好是 GDI 能直接搬的格式）。
  /// 按**物理像素**尺寸分配绘制面（逻辑尺寸由 `物理 / scale` 折算）。
  ///
  /// 为什么参数是物理而不是逻辑：逻辑尺寸是整数，而 scale 常是 1.5 / 1.25 这类分数，
  /// `round(逻辑 × scale)` **取不到所有整数**——例如 1.5x 下奇数宽度根本不可达
  /// （`741×1.5 = 1111.5` 只能取到 1112）。于是画布与窗口客户区差 1 像素，
  /// DXGI 就会把整块纹理拉伸到客户区：**整屏发糊**（用户实测："切 DPI 后模糊、
  /// 重新缩放一下才好"）。把物理尺寸作为输入，这个偏差从根上消失。
  auto allocate_buffers(int physical_width, int physical_height, float scale) -> Status {
    const float incoming = scale > 0.0f ? scale : 1.0f;
    // **在覆盖 `scale_` 之前**判定本次是否改了缩放（见快路径处的说明：
    // `scale_` 被提前赋值后，“scale == scale_”恒真，无法用来判断）。
    const bool scale_changed = std::abs(incoming - scale_) > 0.001f;
    scale_ = incoming;
    const int clamped_width = std::max(1, physical_width);
    const int clamped_height = std::max(1, physical_height);
    // 逻辑尺寸只用于**报告**（`logical_size()`）与"改窗口尺寸"时的换算，取最接近的整数即可
    logical_width_ = std::max(1, static_cast<int>(std::lround(
        static_cast<double>(clamped_width) / static_cast<double>(scale_))));
    logical_height_ = std::max(1, static_cast<int>(std::lround(
        static_cast<double>(clamped_height) / static_cast<double>(scale_))));
    // 长宽比与 scale 无关；这里顺带记下精确值（`logical_size_exact_`），
    // 供 `logical_size()` 汇报——避免"整数折算"再被下游当成精确值使用
    logical_width_exact_ = static_cast<float>(clamped_width) / scale_;
    logical_height_exact_ = static_cast<float>(clamped_height) / scale_;
    // ⚠ 渲染器**只在首次建面时选型一次**（`resolved_renderer_`）。
    //
    // 为什么必须记住：`auto` 的判据是"实测哪条更快"，要建两块探测画布并各跑 3 轮负载；
    // 而 `allocate_buffers` 是**每次尺寸变化都要走**的路径——拖动缩放时每个中间尺寸一次。
    // 实测（gallery 1600×1000 @1.5x，GPU）：一次尺寸变化后的一帧 31.9ms，其中
    // 布局 0.16 + 绘制 2.75 + 送显 0.17 = 3.1ms，**剩下 ~29ms 全是这笔重复选型**。
    // 同一进程、同一设备下"谁更快"不会变，重复测只是白花时间（还堵在拖动路径上）。
    const std::string wanted = resolved_renderer_.empty()
                                   ? (defer_gpu_ && renderer_ == "auto" ? std::string("software")
                                                                         : renderer_)
                                   : resolved_renderer_;

    // ── 快路径：已有画布 + 同缩放 + 只是尺寸变了 → **原地换缓冲** ──
    //
    // 拖动缩放时这条路径每个中间尺寸都要走一次（实测一次拖动 30~100 次）。
    // 它省掉的是：重建 D3D11 设备层资源、重传字形/路径遮罩缓存、重建 swapchain。
    // 失败（如实报 `Unsupported` / 重建目标失败）就**落到下面的全套重建**——
    // 快路径是优化而不是新的正确性前提。
    //
    // ⚠ `scale_` 在函数开头已经被赋成本次的 `scale`，所以这里的 `scale == scale_`
    // 恒为真——它实际表达的是“**本次调用是否改过缩放**”。改过就不能走快路径：
    // 快路径只换缓冲尺寸，不会把新缩放告诉画布（`Canvas::set_device_scale`），
    // 而画布拿旧缩放映射逻辑坐标 ⇒ 绘制范围 = 新逻辑尺寸 × 旧缩放，
    // 于是内容只画到画布的一角（实测：客户区 3533×1921、scale 1.5→2.0 后
    // 逻辑视口 1766×960，但内容仍绘到 2649×1440 = 1766×1.5，右侧与下方各空 25%）。
    // 所以把“是否改过缩放”用独立变量记住，而不是靠 `scale == scale_` 自比较。
    if (!resolved_renderer_.empty() && surface_ != nullptr && !scale_changed) {
      if (auto fast = resize_buffers_in_place(clamped_width, clamped_height); fast) {
        renderer_note_ = renderer_base_note_;
        if (presenter_ != nullptr) renderer_note_ += std::format(" · {}", presenter_->note());
        ST_LOG_INFO("缓冲区原地换：{}x{}（缩放未变 {:.2f}）", clamped_width, clamped_height,
                    static_cast<double>(scale_));
        return ok();
      }
    }

    const auto surface_select_start = std::chrono::steady_clock::now();
    SurfaceChoice choice = create_surface_for(clamped_width, clamped_height, scale_, wanted);
    if (choice.surface == nullptr) return unexpected(ErrorCode::Io, "创建绘制面失败");
    // **选型耗时进日志**（仅首次，因为 `resolved_renderer_` 会记住结论）。
    //
    // 为何要留住这个数：它直接在**窗口可见之前**的路径上，实测可达 ~500 ms
    // （`gpu::available()` 建 D3D11 设备 ~330 ms + 着色器管线 ~55 ms + 缩尺基准）。
    // 这是“双击后一秒多没反应”的可归因项；没有这条日志，下次只能靠重新插桩才能知道。
    if (resolved_renderer_.empty()) {
      const double select_ms = std::chrono::duration<double, std::milli>(
                                   std::chrono::steady_clock::now() - surface_select_start)
                                   .count();
      ST_LOG_INFO("渲染器选型：{} · {:.1f} ms · {}", choice.name, select_ms, choice.note);
    }
    if (resolved_renderer_.empty()) {
      resolved_renderer_ = choice.name;
      // 首次的选型理由（含 `auto 实测（…）` 那段）要留住：它是"为什么是这条"的答案，
      // 重建时丢掉它，`metrics.renderer_note` 就变成一个无法复现的选择说明。
      renderer_base_note_ = choice.note;
    }
    surface_ = std::move(choice.surface);
    renderer_name_ = std::move(choice.name);
    renderer_note_ = renderer_base_note_;
    surface_->clear(math::Color{0, 0, 0, 0});
    // 刚建的画布是**空的**（上面这行就是把它清成全零）：同样不允许当内容贴出去。
    canvas_painted_ = false;

    // GPU 画布 + 真实窗口 → 建 swapchain 呈现器（这一步是"零拷贝上屏"的全部前提）
    presenter_.reset();
    if (renderer_name_ == "gpu" && window_ != nullptr) {
      if (auto created = raster::gpu::create_presenter(window_, surface_->physical_width(),
                                                       surface_->physical_height());
          created.has_value()) {
        presenter_ = std::move(*created);
        renderer_note_ += std::format(" · {}", presenter_->note());
      } else {
        renderer_note_ += std::format(" · 呈现回退 GDI（{}）", created.error().message);
      }
    }

    dib_width_ = 0;
    dib_height_ = 0;
    if (!ensure_dib()) return unexpected(ErrorCode::Io, "CreateDIBSection 失败");
    return ok();
  }

  /// 快路径：**保留设备/上下文/缓存，只换与尺寸相关的缓冲**。
  ///
  /// 由 `allocate_buffers` 在"已经建过面、同缩放、只是尺寸变了"时优先尝试。
  /// 失败时返回错误，调用方回落全套重建（快路径不是新的正确性前提）。
  [[nodiscard]] auto resize_buffers_in_place(int physical_width, int physical_height) -> Status {
    if (surface_ == nullptr) return unexpected(ErrorCode::Invalid, "尚未分配绘制面");
    if (surface_->physical_width() == physical_width &&
        surface_->physical_height() == physical_height) {
      return ok();
    }
    if (auto status = surface_->resize(physical_width, physical_height); !status) {
      return status;
    }
    // 新缓冲内容**未定义**（实测全零）——在应用重画之前不允许把它当内容贴出去。
    canvas_painted_ = false;
    // swapchain 跟着改：`ResizeBuffers` 只换后备缓冲（不重建 swapchain，不会闪一下）。
    // 失败就把呈现器丢掉：下一次 `present()` 会自动落到 GDI blit（语义与旧行为一致），
    // 而不是让一个尺寸错的后备缓冲继续呈现（那正是"拉伸发糊"的老病根）。
    if (presenter_ != nullptr) {
      if (auto resized = presenter_->resize(physical_width, physical_height); !resized) {
        ST_LOG_WARN("swapchain 改尺寸失败（{}），本轮呈现回退 GDI blit",
                  resized.error().message);
        presenter_.reset();
      }
    }
    // DIB **惰性重建**：GPU 路径的呈现根本不碰它，而它是一块物理像素大小的内存
    // （1900×1200 ≈ 9 MiB），每帧重建等于每帧白写一遍内存。下次 `blit()` 时再建。
    release_dib();
    return ok();
  }

  /// 丢掉 DIB 与内存 DC（下一次 `blit()` 按当前尺寸重建）。
  void release_dib() {
    dib_pixels_ = nullptr;
    if (dib_ != nullptr) {
      ::DeleteObject(dib_);
      dib_ = nullptr;
    }
    if (memory_dc_ != nullptr) {
      ::DeleteDC(memory_dc_);
      memory_dc_ = nullptr;
    }
  }

  /// 确保 DIB 与内存 DC 匹配当前画布尺寸（软件路径的 `blit()` 用）。
  ///
  /// 尺寸不匹配就重建：DIB 比画布小的话 `blit()` 会写出界（那是内存破坏，不是花屏）。
  [[nodiscard]] auto ensure_dib() -> bool {
    if (surface_ == nullptr) return false;
    if (dib_ != nullptr && dib_width_ == surface_->physical_width() &&
        dib_height_ == surface_->physical_height()) {
      return true;
    }
    release_dib();
    HDC screen = ::GetDC(window_ != nullptr ? window_ : nullptr);
    memory_dc_ = ::CreateCompatibleDC(screen);
    if (window_ != nullptr) {
      ::ReleaseDC(window_, screen);
    } else {
      ::ReleaseDC(nullptr, screen);
    }
    if (memory_dc_ == nullptr) return false;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = surface_->physical_width();
    // 负高度 = 自上而下：与画布的像素顺序（第一行在顶）一致，省一次翻转
    info.bmiHeader.biHeight = -surface_->physical_height();
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    dib_ = ::CreateDIBSection(memory_dc_, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (dib_ == nullptr || pixels == nullptr) {
      release_dib();
      return false;
    }
    dib_pixels_ = static_cast<std::uint32_t*>(pixels);
    dib_width_ = surface_->physical_width();
    dib_height_ = surface_->physical_height();
    (void)::SelectObject(memory_dc_, dib_);
    return true;
  }

  /// 建绘制面：与 headless 后端同一套语义（`auto` = 实测选更快的那条）。
  ///
  /// 为什么窗口后端的 `auto` 不直接信任 GPU：真实窗口下 `present()` 目前仍是
  /// "逐像素重排 + GDI BitBlt"（1.5x/1600x1000 实测约 1.25ms/帧）。GPU 画得快，
  /// 但这笔 CPU 拷贝会原样保留——所以判据仍应是**实测**，而不是想当然。
  struct SurfaceChoice {
    std::unique_ptr<raster::Surface> surface{};
    std::string name{"software"};
    std::string note{};
  };

  /// 启动后台预建（`defer_gpu_` 为真时）。
  ///
  /// 只做两件事：把进程级 D3D11 设备建出来、把着色器管线预热一次。
  /// 两者都是 `static` 局部变量（线程安全），主线程随后调用时直接命中缓存。
  ///
  /// **不在这里建 swapchain**：`CreateSwapChain` 需要消息泵（要与窗口同线程），
  /// 后台线程上会把 `HWND` 交给它却等不到窗口消息，结果是失败或挂死。
  void start_gpu_prewarm() {
    if (!defer_gpu_ || gpu_worker_.joinable()) return;
    gpu_ready_.store(false);
    gpu_ok_.store(false);
    const auto started = std::chrono::steady_clock::now();
    gpu_worker_ = std::thread([this, started] {
      // **降优先级**：建 D3D11 设备是 CPU 密集的重活（实测 ~385 ms），
      // 而这段时间主线程正在画首帧、响应输入。不降优先级会抢核，
      // 实测造成“窗口已显示但 UI 线程 600 ms 才应答”（首帧被挤）。
      ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
      const bool ok = raster::gpu::available();
      if (ok) {
        // 预热：建一块极小的画布，它的构造会惰性建着色器管线。
        // 失败不影响结论（管线会在真正绘制时再试），只要设备在就算成功。
        (void)raster::gpu::create_canvas(4, 4, 1.0f);
      }
      const double ms = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - started)
                            .count();
      if (ok) {
        ST_LOG_INFO("GPU 设备后台就绪：{:.1f} ms（窗口已先用软件画布运行）", ms);
      } else {
        ST_LOG_INFO("GPU 不可用（{:.1f} ms 探测）：继续用软件画布", ms);
      }
      gpu_ok_.store(ok, std::memory_order_relaxed);
      // release：确保 `gpu_ok_` 的写入对看到 `ready == true` 的线程可见
      //（主线程用 acquire 读它）。
      gpu_ready_.store(true, std::memory_order_release);
    });
  }

  /// 后台就绪后，把软件画布换成 GPU 画布（在**帧边界**调用，上层无感）。
  ///
  /// 失败就静默保留软件画布——“升级失败”不应该让应用变形或崩溃。
  void try_upgrade_to_gpu() {
    if (!defer_gpu_ || upgraded_ || window_ == nullptr) return;
    // **启动动画期间不换型**：换型会把软件画布换成 GPU 画布，而启动卡只能在
    // `raster::Canvas` 上画（GPU 画布回读很贵且语义不同）。不暂停的后果实测：
    // 第 12 帧（GPU 就绪 ~410ms）起启动卡直接不再绘制，屏幕上只剩磨砂底。
    if (upgrade_paused_) return;
    // acquire：与后台线程的 release 配对（见 `start_gpu_prewarm`）。
    if (!gpu_ready_.load(std::memory_order_acquire)) return;
    upgraded_ = true;   // 无论成败都只试一次
    if (!gpu_ok_.load()) return;
    // 尺寸按**当前客户区**：窗口开出来之后用户可能已经缩放过。
    RECT client{};
    if (::GetClientRect(window_, &client) == 0) return;
    const int width = std::max(1, static_cast<int>(client.right));
    const int height = std::max(1, static_cast<int>(client.bottom));
    const auto upgrade_start = std::chrono::steady_clock::now();
    auto gpu = raster::gpu::create_canvas(width, height, scale_);
    if (!gpu.has_value()) {
      ST_LOG_INFO("GPU 升级放弃（建画布失败：{}），继续用软件画布", gpu.error().message);
      return;
    }
    // 新画布是空的。**不尝试把软件画布的像素拷过去**：
    //
    // `GpuCanvas::pixels()` 虽然返回非 const 引用，但它是**回读缓存**的视图，
    // 写入不会回到 GPU 纹理（需要 upload 路径，而 Surface 没有这个接口）。
    // 而升级发生在 `framebuffer()` 里、**本帧排版与绘制之前**——所以
    // 本帧就会把完整内容画进新画布，不存在“闪一帧空白”的问题。
    //
    // swapchain 必须在**主线程**建（`CreateSwapChain` 需要消息泵）。
    auto presenter = raster::gpu::create_presenter(window_, width, height);
    if (!presenter.has_value()) {
      ST_LOG_INFO("GPU 升级放弃（建 swapchain 失败：{}），继续用软件画布",
                  presenter.error().message);
      return;
    }
    surface_ = std::move(*gpu);
    presenter_ = std::move(*presenter);
    renderer_name_ = "gpu";
    resolved_renderer_ = "gpu";
    renderer_base_note_ = std::format(
        "D3D11 · {} · 后台预热后升级",
        raster::gpu::probe().has_value() ? raster::gpu::probe()->adapter : std::string("GPU"));
    renderer_note_ = std::format("{} · {}", renderer_base_note_, presenter_->note());
    // DIB 是软件路径的东西：换到 GPU 后**先留着**（GPU 呈现失败时还要回落它）。
    const double ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - upgrade_start)
                          .count();
    ST_LOG_INFO("已升级到 GPU 画布：{}x{}，升级耗时 {:.1f} ms", width, height, ms);
  }

  /// 建绘制面：`auto` = **有 GPU 就用 GPU**，否则软件。
  ///
  /// 为何不再做「实测哪条更快」：那样选型的判据是**性能对比**，代价是
  /// `gpu::available()`（建 D3D11 设备，本机 ~317ms）+ 着色器管线（~55ms）+
  /// 缩尺基准——全部发生在**窗口可见之前**，用户看到的就是“双击后一秒多没反应”；
  /// 而且两条路径性能接近时结论会**抖动**（实测同一机器两次启动分别选到 gpu/software）。
  ///
  /// 取「有就用」的理由：GPU 画得快是主流事实，而软件路径只在**没有可用 GPU**时
  /// 才是正确选择。若真遇到“有 GPU 但更慢”的极端环境，用 `--st-renderer software` 显式指定
  /// ——那是用户/开发者的一次性判断，不该让每次启动都去测。
  ///
  /// `--st-renderer gpu` 仍保留“不可用就回退软件”的语义（不能因为要不到就启不来）。
  [[nodiscard]] static auto create_surface_for(int physical_width, int physical_height, float scale,
                                               const std::string& renderer) -> SurfaceChoice {
    SurfaceChoice choice;
    // 直接按物理尺寸建面：逻辑尺寸由 `物理 / scale` 折算（`Canvas` 已有这个契约）。
    // 反过来说"先定逻辑尺寸再乘 scale"就必然在某些尺寸上取不到目标物理值。
    const auto make_software = [&]() {
      return std::make_unique<raster::Canvas>(physical_width, physical_height, scale);
    };
    if (renderer == "software") {
      choice.note = "显式指定软件光栅器";
      choice.surface = make_software();
      return choice;
    }
    // "gpu" 与 "auto" 走同一条：尝试 GPU，拿不到就回退软件。
    // 两者的区别只在**注释/日志措辞**，不在行为——`gpu` 是“我要 GPU”，
    // `auto` 是“有就用”；两者在不具备时都该能启动。
    if (!raster::gpu::available()) {
      const auto probe = raster::gpu::probe();
      choice.note = renderer == "gpu"
                        ? std::format("GPU 不可用（{}），已回退软件", probe.error().message)
                        : "auto：GPU 不可用，选软件";
      choice.surface = make_software();
      return choice;
    }
    if (auto gpu = raster::gpu::create_canvas(physical_width, physical_height, scale, {});
        gpu.has_value()) {
      const auto info = raster::gpu::probe();
      const std::string label = info.has_value() ? info->adapter : std::string("D3D11");
      choice.surface = std::move(*gpu);
      choice.name = "gpu";
      choice.note = std::format("D3D11 · {} · {}", label,
                                info.has_value() ? info->feature_level : std::string("-"));
      return choice;
    } else {
      choice.note = std::format("GPU 画布创建失败（{}），已回退软件", gpu.error().message);
      choice.surface = make_software();
      return choice;
    }
  }

  /// 画布像素 → DIB 像素并交给窗口。
  ///
  /// 画布内部是 `0xRRGGBBAA`（预乘），而 GDI 的 32bpp DIB 是内存序 B,G,R,A
  /// （即小端 `0xAARRGGBB`）——**必须逐像素重排**，否则红蓝互换（截图看着像"色调不对"）。
  ///
  /// 返回 `false` = 本帧**没有**送到窗口（DIB 建不出来 / 拿不到窗口 DC）。
  /// 为何要这个返回值：调用方需要把"没上屏"当成可观测事件。旧签名是 `void`，
  /// 于是“每帧都调用、每帧都失败”与“每帧都成功”在上层完全不可区分。
  ///
  /// ⚠ **`ensure_dib()` 在这里，不能挪到调用方**：DIB 是惰性的
  /// （`resize_buffers_in_place()` 会故意丢掉它），重建就该发生在“真正要画”的这一刻。
  [[nodiscard]] auto blit(const math::IntRect* region = nullptr) -> bool {
    if (!ensure_dib()) return false;
    const std::span<const std::uint32_t> source = surface_->pixels();
    const int canvas_width = surface_->physical_width();
    const int canvas_height = surface_->physical_height();
    // **局部上屏区域解析**（与 X11 同一纯函数 `resolve_present_area`）：
    //
    // `present_region_` 是**逻辑像素**（`UiRoot::dirty_rect()` 的口径），而重排与
    // `BitBlt` 要的是物理像素行带。换算规则两端共用一份，否则同一个应用在两个
    // 后端的局部重绘边缘会差一列像素（X11 处的说明同理）。
    //
    // `region == nullptr` = 整屏（曝光/首帧/尺寸变化必须走这条）。
    // DIB 是**保留型**的：局部帧只重写脏区行带，其余像素留的是上帧内容——
    // 这正是只 BitBlt 脏区的前提（DIB 里的旧内容仍有效）。
    math::IntRect area{0, 0, canvas_width, canvas_height};
    if (region != nullptr) {
      area = resolve_present_area(*region, scale_, canvas_width, canvas_height);
      if (area.is_empty()) return true;   // 区域在画布外：本帧无事可做，但没有失败
    }
    const std::size_t stride = static_cast<std::size_t>(canvas_width);
    const std::size_t count = static_cast<std::size_t>(area.width);
    // 通道重排：画布 `0xRRGGBBAA` → DIB `0xAARRGGBB`，**按行带只处理脏区**。
    //
    // 把四个字节依次看：(R,G,B,A) → (A,R,G,B)——这正好是**像素内字节循环右移一位**，
    // 即 `(p >> 8) | (p << 24)`。实现下沉到 `raster::simd::rotate_bgra_row`（AVX2
    // shuffle 单条指令重排 8 像素 / SSE2 4 像素 / 标量兼容，运行时检测，
    // 三路逐像素一致由 `raster_simd_test` 钉住）：
    //
    // | 写法 | 3533×1921 median | 每像素 |
    // |---|---|---|
    // | 逐通道拆掩码再拼（旧旧） | 6.07 ms | 0.89 ns/px |
    // | 64 位成一处理 2 像素 + ×8 展开（旧） | 2.97 ms | 0.44 ns/px |
    // | **AVX2 shuffle（现，支持时）** | 见 simd 路径基准 | — |
    // | 纯 `memcpy`（理论下限） | 1.71 ms | 0.25 ns/px |
    //
    // 为什么不去掉这趟重排（曾试过两条路，都不行）：
    // ① 让 GDI 按掩码自己解读（`BI_BITFIELDS`）：通道正确，但它内部逐像素重打包，
    //    `BitBlt` 从 0.245 ms 涨到 **14.4 ms**（`tools/dib_bitfields_probe.cpp` 实测）；
    // ② 改画布像素格式为 BGRA：会动到整个绘制/合成层的字节序假设，风险远大于 3 ms。
    if (canvas_painted_) {
      for (int row = 0; row < area.height; ++row) {
        const std::size_t offset = static_cast<std::size_t>(area.y + row) * stride +
                                   static_cast<std::size_t>(area.x);
        if (offset + count > source.size()) break;
        raster::simd::rotate_bgra_row(dib_pixels_ + offset, source.data() + offset, count);
      }
    } else if (early_content_active_) {
      // 启动卡阶段：画布里有**卡**（非应用的一帧，`canvas_painted_` 因此还是假）。
      //
      // ⚠ **磨砂档不能走这条 GDI 路**（2026-11-08 实测真因）：
      // 分层窗口 + `BitBlt` 会把整个窗口 DC 当成**不透明**位图——
      // 而 `rotate_bgra_row` 本来就把 alpha 强制成 255。屏幕上一整片白。
      // 系统每次 `WM_PAINT`（启动期至少有 2~3 条）都会重贴一次，所以哪怕
      // `refresh_early()` 先贴对了，也会立刻被涂白。
      //
      // 磨砂档的像素**只能**经 `UpdateLayeredWindow` 进屏，所以这里重新走它。
      // 判据是“窗口是否分层”（而非“是否开了磨砂”）：启动卡现在只分层、不磨砂。
      if (layered_window()) {
        present_early_layered();
        return true;
      }
      for (int row = 0; row < area.height; ++row) {
        const std::size_t offset = static_cast<std::size_t>(area.y + row) * stride +
                                   static_cast<std::size_t>(area.x);
        if (offset + count > source.size()) break;
        raster::simd::rotate_bgra_row(dib_pixels_ + offset, source.data() + offset, count);
      }
    } else if (backdrop_active_ || layered_window()) {
      // ## 磨砂档 / **分层窗口**且画布还没内容：什么都不贴（2026-11-08）
      //
      // 旧版这里走 `fill_dib_with_matte`，把主题底色用 `BitBlt` 贴上去。
      // 但分层窗口（`WS_EX_LAYERED`）下这个 DIB 是 **ULW 的源**：
      // 一旦把它填成不透明（`A=0xFF`），接下来 `UpdateLayeredWindow` 就会
      // 把整窗当成不透明——实测启动卡窗口整片 `(31,31,40)`、四角 `FF1F1F28`
      // （alpha=FF），卡外那圈“浅色方块”就是这么来的。
      //
      // 正确姿态：分层档的像素**只能**由 `present_early_layered()` 按真实 alpha 写，
      // 而那是 `refresh_early()` 的职责。这里一旦没内容就什么都不做。
      if (!layered_paint_skipped_logged_) {
        layered_paint_skipped_logged_ = true;
        ST_LOG_INFO("上屏：分层/磨砂档画布无内容，本次不贴（交由 UpdateLayeredWindow）");
      }
    } else {
      // 只报一次：启动期这条日志就是"黑屏被换成底色"的**可观测证据**，
      // 而每帧刷屏会把其它信息涅没（同 `present_fallback_logged_` 的姿态）。
      if (!matte_logged_) {
        matte_logged_ = true;
        ST_LOG_INFO("上屏：画布尚无内容，本次贴主题底色 {:#08X}（{}x{}）而不是空画布",
                    chrome_edge_rgb_, area.width, area.height);
      }
    }
    // 只 BitBlt 脏区行带：整帧时 area 覆盖全画布，行为与旧实现完全一致。
    HDC window_dc = ::GetDC(window_);
    if (window_dc == nullptr) return false;
    ::BitBlt(window_dc, area.x, area.y, area.width, area.height, memory_dc_, area.x, area.y,
             SRCCOPY);
    ::ReleaseDC(window_, window_dc);
    return true;
  }

  /// 用**主题底色**填充 DIB 的指定区域（画布尚无有效内容时的上屏替身影）。
  ///
  /// 为何不是「什么都不做」：不发上屏就什么都不发生，但 `WM_PAINT` 场景下窗口已被
  /// 系统要求重画（背景可能被错掉）；而「先把底色刷上去」是 `show_early` 的同一
  /// 手法，视觉上前后一致、无闪变。
  ///
  /// 为何不“把画布清成底色”：那是改应用的数据——画布的清屏颜色由主题与 UI 层管，
  /// 后端不应当先替它做决定（下一帧 `canvas.clear()` 会重写，白费一次整屏写）。
  void fill_dib_with_matte(math::IntRect area) {
    if (dib_pixels_ == nullptr || area.is_empty()) return;
    const int width = std::max(0, area.width);
    const std::size_t row_pixels = static_cast<std::size_t>(width);
    if (row_pixels == 0) return;
    // DIB 是 `0xAARRGGBB`（内存序 B,G,R,A）。A=0xFF，否则 GDI 会当透明色处理。
    const std::uint32_t value = 0xFF000000U |
                                ((chrome_edge_rgb_ & 0xFFU) << 16U) |   // B
                                (chrome_edge_rgb_ & 0xFF00U) |          // G
                                ((chrome_edge_rgb_ >> 16U) & 0xFFU);    // R
    std::vector<std::uint32_t> row(row_pixels, value);
    for (int line = 0; line < area.height; ++line) {
      const std::size_t offset = static_cast<std::size_t>(area.y + line) *
                                     static_cast<std::size_t>(surface_->physical_width()) +
                                 static_cast<std::size_t>(area.x);
      if (offset + row_pixels >
          static_cast<std::size_t>(surface_->physical_width()) *
              static_cast<std::size_t>(surface_->physical_height())) {
        break;
      }
      std::memcpy(dib_pixels_ + offset, row.data(), row_pixels * sizeof(std::uint32_t));
    }
  }

  /// 拖动/缩放中：**同步重建缓冲 + 重绘一帧 + 送显**。
  ///
  /// 为什么必须在窗口过程里做：用户拖边框走的是窗口系统的模态循环
  /// （Win32：`DefWindowProc` 拿到 `SC_SIZE` 后自己跑消息循环），**整个模态循环期间
  /// 应用主循环一次都不转**。实测（真鼠标拖边 30 步）：`metrics.frames` 只涨 0~2——
  /// 也就是说旧实现下的"拉伸贴满"其实连触发都少，屏幕上就是旧尺寸那一帧被
  /// DXGI 非等比拉到新客户区（逐像素差异 21.8% 像素明显不同）。
  ///
  /// 两个必须的护栏：
  ///
  /// ① **重入保护** `resizing_`：`repaint` 内部会调 `framebuffer()`/`present()`，
  ///    而它们又会 `pump_messages()` 并可能再次进入 `WM_SIZE`。没有这个标志
  ///    就是无限递归（实测表现：拖动时直接栈溢出崩掉）。
  /// ② **期间禁止 `pump_messages`**（`suppress_pump_`）：`PeekMessage(PM_REMOVE)`
  ///    取的是**本线程整个消息队列**，会把系统缩放手势赖以跟踪鼠标的 `WM_MOUSEMOVE`
  ///    一并抽走——实测症状极隐蔽：帧渲染了 31 次（说明本函数在跑），
  ///    但**窗口尺寸一动不动**（手势被饿死）。重绘只需“重建 + 画 + 送显”，
  ///    不需要抽消息；系统会把 `WM_SIZE`/`WM_PAINT` 直接派发进来。
  void repaint_for_resize() {
    if (resizing_ || repaint_ == nullptr) return;
    resizing_ = true;
    suppress_pump_ = true;
    repaint_();
    suppress_pump_ = false;
    resizing_ = false;
  }

  /// 取空窗口消息并入队（`WM_PAINT` 等由系统消息驱动；应用循环调用本函数推进）。
  void pump_messages() {
    // 拖动重绘期间**绝不抽消息**：那会把系统缩放手势的 `WM_MOUSEMOVE` 抢走，
    // 结果是"帧在渲染、窗口却不动"（见 `repaint_for_resize` 的②）。
    if (suppress_pump_) return;
    MSG message{};
    while (::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != 0) {
      if (message.message == WM_QUIT) {
        close_requested_ = true;
        continue;
      }
      // **输入法组合中的按键不能当普通键送**：IME 把物理键吞成 `VK_PROCESSKEY(0xE5)`，
      // `key_name` 对它返回空串——会把一条空键事件送到 UI，而它若碰巧被当成
      // “无修饰的某个键”就会触发快捷键（实测风险：输入中文时意外触发单键快捷键）。
      // `TranslateMessage` 仍要给：它才是 `WM_CHAR`/`WM_IME_*` 的来源。
      if (message.message == WM_KEYDOWN && message.wParam == VK_PROCESSKEY) {
        ::TranslateMessage(&message);
        ::DispatchMessageW(&message);
        continue;
      }
      ::TranslateMessage(&message);
      ::DispatchMessageW(&message);
    }
  }

  /// 物理像素 → 逻辑像素（协议/脚本/UI 一律逻辑坐标）。
  [[nodiscard]] auto to_logical(LPARAM lparam) const -> math::Point {
    const auto physical_x = static_cast<short>(LOWORD(lparam));
    const auto physical_y = static_cast<short>(HIWORD(lparam));
    return math::Point{static_cast<float>(static_cast<double>(physical_x) / static_cast<double>(scale_)),
                       static_cast<float>(static_cast<double>(physical_y) / static_cast<double>(scale_))};
  }

  /// 鼠标事件同样带修饰键状态。
  ///
  /// 为什么必须问系统而不是不填：`Ctrl+点击`这类手势（编辑器跳定义、列表多选）只能靠
  /// `Event::ctrl` 表达，而**按键状态在鼠标消息里没有**——`WM_LBUTTONDOWN` 的 `wParam`
  /// 只有键位与（自 Vista 起的）`MK_SHIFT`/`MK_CONTROL`，`Alt` 与 `Meta` 一律不带。
  /// 只读 `wParam` 会得到"Ctrl 有、Alt 恒无"的半吊子事实，于是同一份组件逻辑在
  /// 两个平台表现不同。统一走 `GetKeyState`：**与 `push_key` 同一口径**，
  /// 修饰键的判定只有一份。
  void push_mouse(ui::EventKind kind, LPARAM lparam, int button, int clicks) {
    ui::Event event;
    event.kind = kind;
    event.position = to_logical(lparam);
    event.button = button;
    event.click_count = clicks;
    apply_mouse_modifiers(event);
    events_.push_back(std::move(event));
  }

  void apply_mouse_modifiers(ui::Event& event) const {
    event.ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
    event.shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
    event.alt = (::GetKeyState(VK_MENU) & 0x8000) != 0;
  }

  /// 当前时刻（毫秒，单调）。连击判定用它，而不是消息里的 `time`：
  /// 后者是 32 位、约 49 天回绕，做减法就会出现“跨越回绕点算成负数”的自由度数。
  [[nodiscard]] static auto now_ms() -> double {
    using clock = std::chrono::steady_clock;
    return static_cast<double>(
        std::chrono::duration_cast<std::chrono::microseconds>(clock::now().time_since_epoch())
            .count()) /
           1000.0;
  }

  [[nodiscard]] auto click_config() const -> detail::ClickConfig {
    detail::ClickConfig config;
    // `GetDoubleClickTime()` 是**用户可在系统设置里调**的双击阈值（默认 500ms）。
    // 写死 400 会让“把双击调慢到 700ms”的用户永远点不出双击。
    config.window_ms = static_cast<double>(::GetDoubleClickTime());
    return config;
  }

  /// 一次左键按下的公共收尾：登记连击账 + 送 `MouseDown`。
  ///
  /// `WM_LBUTTONDBLCLK` 与 `WM_LBUTTONDOWN` 都走它——系统用前者**代替**了第二次的
  /// 按下消息，而“按下的归属”（`UiRoot::mouse_down_target_`）、按住态、
  /// 焦点转移全都要在按下那一刻生效。旧实现只给 `DBLCLK` 发了 `DoubleClick`，
  /// 于是第二次按下在框架里**根本不存在**：实测一次双击 `mousedown=1 / mouseup=2`。
  void begin_primary_press(LPARAM lparam, bool confirmed_repeat) {
    const math::Point point = to_logical(lparam);
    const int streak = left_clicks_.press(now_ms(), point, click_config(), confirmed_repeat);
    push_mouse(ui::EventKind::MouseDown, lparam, 1, streak);
  }

  /// 一次左键松手的公共收尾：`MouseUp` + **恰好一条**点击族事件。
  void end_primary_press(LPARAM lparam) {
    const int streak = left_clicks_.count() > 0 ? left_clicks_.count() : 1;
    push_mouse(ui::EventKind::MouseUp, lparam, 1, streak);
    push_mouse(left_clicks_.click_kind(), lparam, 1, streak);
  }

  void push_key(ui::EventKind kind) {
    ui::Event event;
    event.kind = kind;
    event.key = key_name(pending_key_);
    event.ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
    event.shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
    event.alt = (::GetKeyState(VK_MENU) & 0x8000) != 0;
    events_.push_back(std::move(event));
  }

  // —— 输入法辅助 ——

  /// 取 IME 组合串（`GCS_RESULTSTR` = 已选定 / `GCS_COMPSTR` = 未选定）。
  /// 拿不到上下文或 imm32 不可用时返回空——**调用方按“没有组合”处理**，
  /// 而不是报错：没装输入法/没启用的环境下这就是常态。
  [[nodiscard]] auto composition_string(DWORD flag) const -> std::wstring {
    const ImmApi& api = imm_api();
    if (window_ == nullptr || !api.ok() || api.get_composition_string == nullptr) {
      return {};
    }
    void* context = api.get_context(window_);
    if (context == nullptr) return {};
    std::wstring out;
    const long bytes = api.get_composition_string(context, flag, nullptr, 0);
    if (bytes > 0) {
      out.resize(static_cast<std::size_t>(bytes) / sizeof(wchar_t));
      const long written =
          api.get_composition_string(context, flag, out.data(), static_cast<DWORD>(bytes));
      if (written > 0) {
        out.resize(static_cast<std::size_t>(written) / sizeof(wchar_t));
      } else {
        out.clear();
      }
    }
    if (api.release_context != nullptr) (void)api.release_context(window_, context);
    return out;
  }

  /// 组合串内的光标位置（**UTF-16 码元**偏移；IME 原生口径）。
  [[nodiscard]] auto composition_cursor_units() const -> int {
    const ImmApi& api = imm_api();
    if (window_ == nullptr || !api.ok() || api.get_composition_string == nullptr) return 0;
    void* context = api.get_context(window_);
    if (context == nullptr) return 0;
    const long position = api.get_composition_string(context, kGcsCursorPos, nullptr, 0);
    if (api.release_context != nullptr) (void)api.release_context(window_, context);
    return position > 0 ? static_cast<int>(position) : 0;
  }

  /// 宿主窗口类名（惰性注册）。
  ///
  /// 为何单独注册一个类而不是用内置的 `STATIC`：`STATIC` 会把 `WM_ERASEBKGND`
  /// 交给系统画灰底，嵌入物 resize 的瞬间会闪一下灰。自建类里直接返回 1
  ///（“背景已画好”）就能避开。
  [[nodiscard]] static auto kChildHostClass() -> const wchar_t* {
    static const wchar_t* const kName = [] {
      const wchar_t* name = L"StChildViewHost";
      WNDCLASSEXW cls{};
      cls.cbSize = sizeof(cls);
      cls.lpfnWndProc = ::DefWindowProcW;
      cls.hInstance = ::GetModuleHandleW(nullptr);
      cls.hCursor = ::LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
      cls.lpszClassName = name;
      // 已注册（第二次建实例）时 `RegisterClassExW` 返回 0 / ERROR_CLASS_ALREADY_EXISTS，
      // 这不是错误——类名已可用。
      ::RegisterClassExW(&cls);
      return name;
    }();
    return kName;
  }

  /// 把插入点告诉 IME：组合窗与候选窗都贴在光标所在行。
  ///
  /// 坐标转换两步：UI 给的是客户区**逻辑**坐标，`× scale_` 得**物理**客户区像素
  /// （本进程是 PER_MONITOR_AWARE，系统 API 一律按物理像素），再 `ClientToScreen`
  /// 得屏幕坐标——IME 要的是屏幕坐标。两步少一步都会偏。
  ///
  /// **不要拿外部进程的 `GetClientRect` 当依据**（实测代价：一轮修正方向跑反）：
  /// PowerShell 等 DPI-unaware 进程问到的是虚拟化后的逻辑尺寸（1884×1023），
  /// 而本进程自己问同一 API 得到物理尺寸（2355×1279）。
  void apply_ime_forms() {
    const ImmApi& api = imm_api();
    if (window_ == nullptr || !api.ok()) return;
    if (!last_ime_caret_.has_value()) return;
    const math::Rect caret = *last_ime_caret_;
    const float safe_scale = scale_ > 0.0f ? scale_ : 1.0f;
    // **下移一个行高**：IME 把 `current_pos` 当作候选窗的**顶边**，
    // 而 UI 给的 `caret.y` 是光标行的**顶边**——原样交出去候选窗就盖住光标行
    // （实测：候选窗顶边比输入框底边高 8~9px，正好压在正在输入的那一行上）。
    // 加上行高，候选窗就从下一行开始。
    const float line_h = caret.height > 0.0f ? caret.height : 20.0f;
    POINT origin{static_cast<LONG>(caret.x * safe_scale),
                 static_cast<LONG>((caret.y + line_h) * safe_scale)};
    if (::ClientToScreen(window_, &origin) == 0) return;
    void* context = api.get_context(window_);
    if (context == nullptr) return;
    CompositionForm composition{};
    composition.style = kCfsPoint;
    composition.current_pos = origin;
    (void)api.set_composition_window(context, &composition);
    CandidateForm candidate{};
    // **只给 `CFS_CANDIDATEPOS`**：把候选窗钉在 `current_pos`。
    //
    // 不要加 `CFS_EXCLUDE` + `rcArea`：那是“请避开这块矩形”的语义，
    // 输入法据此在周边找位，于是位置会随**横向**空间而变（实测：光标越靠右，
    // 候选窗越会往左/往下躲——看起来就像“被 x 坐标干扰”）。
    candidate.style = kCfsCandidatePos;
    candidate.current_pos = origin;
    const auto cand_ok = api.set_candidate_window(context, &candidate);
    const auto comp_ok = api.set_composition_window(context, &composition);
    (void)cand_ok;
    (void)comp_ok;
    if (api.release_context != nullptr) (void)api.release_context(window_, context);
  }

  static auto CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
      -> LRESULT {
    Win32Backend* self = nullptr;
    if (message == WM_NCCREATE) {
      const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
      self = static_cast<Win32Backend*>(create->lpCreateParams);
      ::SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
      self->window_ = window;
    } else {
      self = reinterpret_cast<Win32Backend*>(::GetWindowLongPtrW(window, GWLP_USERDATA));
    }
    if (self == nullptr) return ::DefWindowProcW(window, message, wparam, lparam);
    return self->handle_message(window, message, wparam, lparam);
  }

  /// 托盘右键菜单：打开主界面 / 退出。
  ///
  /// 这是托盘常驻应用的**退出入口**（关窗只隐藏，进程没有其它常规退出路径）。
  /// 用 `TrackPopupMenu` 弹系统菜单，选择由返回值同步判定：
  /// -「打开主界面」→ 显示窗口并抢前台（与托盘左键同语义）
  /// -「退出」→ 置 `close_requested_`（与关窗即退出的收尾路径一致，进程资源正常释放）
  void show_tray_menu() {
    if (window_ == nullptr || !tray_added_) return;
    // 菜单必须先建再弹；命令 id 用固定值，与窗口过程同一作用域内判定。
    HMENU menu = ::CreatePopupMenu();
    if (menu == nullptr) return;
    ::AppendMenuW(menu, MF_STRING, 1, L"打开主界面");
    ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(menu, MF_STRING, 2, L"退出");
    // 在鼠标位置弹出；`SetForegroundWindow` 是 `TrackPopupMenu` 能正常收
    // WM_COMMAND 的惯例（否则菜单可能立即消失）。
    ::SetForegroundWindow(window_);
    POINT cursor{};
    ::GetCursorPos(&cursor);
    const int cmd = ::TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD, cursor.x,
                                     cursor.y, 0, window_, nullptr);
    ::DestroyMenu(menu);
    if (cmd == 1) {
      if (::IsIconic(window_) != 0) ::ShowWindow(window_, SW_RESTORE);
      ::ShowWindow(window_, SW_SHOW);
      ::SetForegroundWindow(window_);
    } else if (cmd == 2) {
      close_requested_ = true;
    }
  }

  auto handle_message(HWND window, UINT message, WPARAM wparam, LPARAM lparam) -> LRESULT {    // 托盘图标事件（自定义消息）：
    // - 左键单击/双击 = “把我叫回来”（计数，应用主循环取走）
    // - 右键 = 弹出系统菜单（打开主界面 / 退出）——托盘常驻应用的退出入口
    if (message == kTrayMessage) {
      const auto event = static_cast<UINT>(lparam);
      if (event == WM_LBUTTONUP || event == WM_LBUTTONDBLCLK) {
        ++tray_clicks_;
      } else if (event == WM_RBUTTONUP) {
        show_tray_menu();
      }
      return 0;
    }
    switch (message) {
      // **全局热键**（`RegisterHotKey` → `WM_HOTKEY`）：只记录 id，
      // 由应用在主循环里 `take_triggered_hotkeys` 取（与托盘点击同一姿态）。
          case WM_HOTKEY: {
      // 高位带修饰位，低位才是 id（见 `RegisterHotKey` 文档：`wParam` 就是注册时
      // 传的 id；修饰位在 `lParam` 里）。这里只取 id，修饰键与注册时一致。
      hotkey_hits_.push_back(static_cast<int>(wparam));
      return 0;
    }
    // **剪贴板内容变了**（`AddClipboardFormatListener` 送达）：只记次数，
    // 由应用在主循环里 `take_clipboard_changes` 取。
    //
    // 为何不在这里直接读剪贴板：消息可能在应用排版/绘制中途到达，
    // 而读剪贴板要开全局锁、要分配内存（数据量可能到 MB）。
    case WM_CLIPBOARDUPDATE: {
      clipboard_changes_.fetch_add(1);
      return 0;
    }
      // **文件拖放**（`WM_DROPFILES`）：资源管理器把文件拖进窗口时系统发这条。
      //
      // 启用前提：`DragAcceptFiles(window, TRUE)`——在 `create_window` 末尾调
      //（见那里的说明：不调则系统根本不会发这条消息，且没有任何报错，
      // 表现是“拖上去光标一直是禁止符号”）。
      //
      // ⚠ **`DragFinish` 必须调**：`hdrop` 持有系统资源，不还就会泄漏
      //（每次拖放漏一点，长时间运行才看得出来）。
      //
      // ⚠ 本过程可能不在主线程派发链上，所以事件只**入队**（`events_`），
      // 由 `poll_event` 交给帧循环——与鼠标/键盘同一姿态。
      case WM_DROPFILES: {
        auto drop = reinterpret_cast<HDROP>(wparam);
        if (drop == nullptr) return 0;
        const UINT count = ::DragQueryFileW(drop, 0xFFFFFFFFU, nullptr, 0);
        std::vector<std::string> paths;
        paths.reserve(count);
        for (UINT i = 0; i < count; ++i) {
          const UINT length = ::DragQueryFileW(drop, i, nullptr, 0);
          if (length == 0) continue;
          std::wstring wide(static_cast<std::size_t>(length) + 1U, L'\0');
          const UINT copied = ::DragQueryFileW(drop, i, wide.data(), length + 1U);
          if (copied == 0) continue;
          wide.resize(copied);
          paths.push_back(to_utf8(wide.c_str()));
        }
        // 落点：`DragQueryPoint` 给的是**客户区**坐标（物理像素）——
        // 而 UI 层要的是逻辑坐标，所以要除 `device_scale`。
        POINT point{};
        ::DragQueryPoint(drop, &point);
        ::DragFinish(drop);
        ui::Event event;
        event.kind = ui::EventKind::FileDrop;
        const float scale_value = scale_ > 0.0f ? scale_ : 1.0f;
        event.position = math::Point{static_cast<float>(point.x) / scale_value,
                                     static_cast<float>(point.y) / scale_value};
        event.paths = std::move(paths);
        events_.push_back(std::move(event));
        return 0;
      }
      // **置底监督**（`stay_at_bottom_`）：桌面壳要“永远在最底层”，而这是一个
      // **每帧都要维持的不变量**——不是一次 `SetWindowPos(HWND_BOTTOM)` 就能达成的状态。
      //
      // 为何挂在 `WM_WINDOWPOSCHANGING`：系统在**每次改变窗口位置/尺寸/Z 序之前**都先
      // 发这条消息，改它的 `WINDOWPOS` 就能在不产生额外一次 SetWindowPos 的情况下
      // 把目标 Z 序顶回去（不会闪）。
      //
      // ⚠ **不能改 `x/y/cx/cy`**：那些是布局真源，改写后 `WM_SIZE` 会收到幻觉尺寸，
      // 画布与窗口会逐步漂移。这里只碰 Z 序位。
      case WM_WINDOWPOSCHANGING: {
        if (stay_at_bottom_) {
          auto* pos = reinterpret_cast<WINDOWPOS*>(lparam);
          if (pos != nullptr && (pos->flags & SWP_NOZORDER) == 0) {
            pos->hwndInsertAfter = HWND_BOTTOM;
            // 清掉 NOZORDER：带着它系统会忽略刚改的 `hwndInsertAfter`。
            pos->flags &= ~static_cast<UINT>(SWP_NOZORDER);
          }
        }
        break;   // 继续走 DefWindowProc（不改其它字段）
      }
      case WM_CLOSE:
        // 关窗→托盘常驻：隐藏窗口而非退出（进程/托盘图标保留，从托盘菜单或
        // 显式 request_quit 退出）。未启用该行为（或托盘没建起来）才走“关窗即退出”。
        if (tray_minimize_on_close_ && tray_added_) {
          ::ShowWindow(window, SW_HIDE);
          return 0;
        }
        // 关窗即请求退出：交由应用主循环收尾（进程内还有控制通道等资源要停）
        close_requested_ = true;
        return 0;
      case WM_DESTROY:
        // 托盘图标必须在窗口销毁**之前**移除：否则通知区会留下殫尸图标
        // （鼠标划过才消失）。
        remove_tray_icon();
        // **全局热键必须显式注销**：`RegisterHotKey` 与窗口绑定，窗口没了系统
        // 会回收，但应该自己先还——否则进程在窗口销毁后到退出前那一小段里，
        // 那个组合键仍是“已被占用”（其它程序注册会失败）。
        for (const int hotkey : registered_hotkeys_) ::UnregisterHotKey(window, hotkey);
        registered_hotkeys_.clear();
        // **系统任务栏兜底还原**：我们 hid 了 explorer 的任务栏，如果就这么退出，
        // 用户会面对一个没有任务栏的桌面（且资源管理器里也找不到它）。
        //
        // 这里只覆盖“正常销毁”这条路径；崩溃/强杀无法拦住，所以调用方仍必须
        // 在退出路径上显式还原（见 `WindowOptions::set_system_taskbar_visible`）。
        if (system_taskbar_hidden_) {
          if (const HWND taskbar = ::FindWindowW(L"Shell_TrayWnd", nullptr); taskbar != nullptr) {
            ::ShowWindow(taskbar, SW_SHOW);
            system_taskbar_hidden_ = false;
          }
        }
        // 守卫也收掉：任务栏已经还原，它再跑下去只是空转。
        stop_taskbar_guard();
        ::PostQuitMessage(0);
        return 0;

      case WM_PAINT: {
        // 系统要求重绘：把离屏帧缓冲重新贴上去（我们不能只依赖 present 的节奏）
        PAINTSTRUCT paint{};
        ::BeginPaint(window, &paint);
        ::EndPaint(window, &paint);
        // 系统要求重绘：GPU 画布用 swapchain 重呈（blit 会触发 GPU→CPU 回读，白花几毫秒），
        // 软件画布才走 GDI blit。
        //
        // ⚠ **画布尚无有效内容时不走 swapchain**（2026-11-08，黑屏直接起因）：
        // 新 resize/新建的画布是全零的，把 swapchain 的后备缓冲交上去就是**整窗纯黑**。
        // 走 GDI 路径——`blit()` 会用主题底色填 DIB，与 `show_early` 的视觉连续。
        if (canvas_painted_ && presenter_ != nullptr) {
          (void)presenter_->present(*surface_, surface_->physical_width(),
                                    surface_->physical_height());
        } else if (surface_ != nullptr) {
          // 同样**不判 `dib_`**：重建责任在 `ensure_dib()`，见 `present()` 处的说明。
          // 这里不计数（系统重绘路径，不归入“本帧没上屏”的统计）。
          (void)blit();
        }
        return 0;
      }

      // ── 调整窗口大小：**逐帧跟上**（不再"拖动中拉伸贴满、松手才重建"）──
      //
      // 旧做法与它的问题（用户实测："拖动边框缩放时内置高度或宽度被拉伸扭曲，
      // 只在拖动释放才重新渲染"）：
      // - `WM_ENTERSIZEMOVE` 置标志 → 拖动期间**不重建也不重绘**；
      // - 送显时把旧尺寸那一帧交给 DXGI，由它**非等比拉伸**铺满新客户区。
      // 实测（真鼠标拖边，1920×1200 @1.5x，GPU）：拖动 30 步只渲染了 **0~2 帧**，
      // "拖动中的画面"与"同一尺寸的正确渲染"逐像素差异 `mean|Δ|=19.3`、
      // **21.8% 的像素明显不同**（文字、边框、分隔线全被拉变形）。
      //
      // 那时怕的是"每个中间尺寸都做全套重建"（建 Canvas + D3D11 纹理/RT + 整个
      // swapchain + DIB，实测一次拖动几十次、界面明显卡）。现在这笔成本已被拆掉：
      // ① 渲染器选型只做一次（`resolved_renderer_`，此前**每次重建都在重跑 `auto`
      //    基准**，实测占一次重建 ~29ms 里的绝大部分）；
      // ② 画布走 `Surface::resize` 原地换缓冲（不重建设备/上下文/字形与路径缓存）；
      // ③ 交换链走 `ResizeBuffers`（不重建 swapchain）。
      // 于是"逐帧重建 + 逐帧重绘"变得可行（GPU 路径实测整帧 1.3~3.1ms）。
      //
      // `WM_SIZE` 只负责**记录尺寸**；真正的重建 + 重绘在下面 `repaint_for_resize()`
      // 里同步做——因为拖动期间应用主循环被系统模态循环堵住，窗口过程是唯一机会。
      case WM_ENTERSIZEMOVE: {
        in_size_loop_ = true;
        return 0;
      }
      case WM_EXITSIZEMOVE: {
        in_size_loop_ = false;
        // 松手：按最终客户区重建一次（拖动中可能丢帧；这里是"最后一次对齐机会"）。
        if (surface_ != nullptr) {
          RECT client{};
          if (::GetClientRect(window, &client) != 0 &&
              (client.right != surface_->physical_width() ||
               client.bottom != surface_->physical_height())) {
            size_dirty_ = true;
          }
        }
        repaint_for_resize();
        return 0;
      }
      case WM_GETMINMAXINFO: {
        if (!decorations_) {
          auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
          if (info != nullptr) {
            if (!window_resizable_) {
              // 不可缩放窗口的**尺寸锁死**就在这里。
              //
              // 背景：为了让 DWM 画外阴影（`apply_dwm_window_shadow`），不可缩放的
              // 窗口也带了 `WS_THICKFRAME`（无这一位就没有阴影——实测 0.0）。
              // 但 `WS_THICKFRAME` 本身就是"可缩放"的声明，所以必须在这里把 min == max
              // 顶回去，否则"不可缩放"的窗口真能被拖大。
              //
              // 锁的是**整体窗口矩形**（与 `WM_NCHITTEST` 无关）：客户区=整窗，两者同值。
              // 实测：锁死后拖边无效（边缘命中仍按 `window_resizable_` 回 `HTCLIENT`），阴影不变。
              // 用**创建时的目标尺寸**：不可缩放窗口的尺寸就是它哥的尺寸
              // （应用说多大就多大），不是"最小尺寸"。
              const int locked_width = static_cast<int>(std::lround(
                  static_cast<double>(logical_width_) * static_cast<double>(scale_)));
              const int locked_height = static_cast<int>(std::lround(
                  static_cast<double>(logical_height_) * static_cast<double>(scale_)));
              info->ptMinTrackSize.x = locked_width;
              info->ptMinTrackSize.y = locked_height;
              info->ptMaxTrackSize.x = locked_width;
              info->ptMaxTrackSize.y = locked_height;
              return 0;
            }
            // 无边框下系统给的默认最小宽度/高度来自"可见框"，与我们的自绘窗框无关；
            // 不接管的话窗口能被拖到比标题栏按钮还窄（按钮被裁掉一半，且再也拖不回来）。
            const int min_width = static_cast<int>(std::lround(k_min_client_width * scale_));
            const int min_height = static_cast<int>(std::lround(k_min_client_height * scale_));
            if (info->ptMinTrackSize.x < min_width) info->ptMinTrackSize.x = min_width;
            if (info->ptMinTrackSize.y < min_height) info->ptMinTrackSize.y = min_height;
          }
          // **无边框窗口的最大化矩形必须显式给出**。
          //
          // `WM_NCCALCSIZE` 返回 0（客户区 = 整窗）之后，系统算最大化尺寸时
          // 拿不到“该给非客户区留多少”，会按**含隐式边框的整体矩形**算。
          // 这里直接告诉系统“最大化就占满工作区”：`ptMaxSize` 给尺寸、
          // `ptMaxPosition` 给左上角（**相对显示器原点**，不是屏幕绝对坐标）。
          // 两处都必须写：只给尺寸不给位置时，非主显示器上窗口会偏出屏幕。
          if (!decorations_) {
            MONITORINFO monitor_info{};
            monitor_info.cbSize = sizeof(monitor_info);
            const HMONITOR monitor = ::MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
            if (::GetMonitorInfoW(monitor, &monitor_info) != 0) {
              const RECT& work = monitor_info.rcWork;
              const RECT& area = monitor_info.rcMonitor;
              info->ptMaxSize.x = work.right - work.left;
              info->ptMaxSize.y = work.bottom - work.top;
              info->ptMaxPosition.x = work.left - area.left;
              info->ptMaxPosition.y = work.top - area.top;
            }
          }
          return 0;
        }
        break;
      }

      case WM_NCCALCSIZE: {
        // 去装饰的关键一步：把**整个窗口**都算作客户区。
        //
        // `WS_POPUP` 已无标题栏，但 `WS_THICKFRAME` 仍会让系统为"不可见边框"预留几像素
        // （那是给鼠标抓边用的），客户区就比窗口小一圈 —— 表现为自绘窗框的右/下边缘
        // 被系统裁掉、且画布与窗口尺寸不一致（GPU 呈现会静默拉伸整块纹理 → 整屏发糊）。
        // 返回 0 = 客户区 = 整个窗口矩形。
        //
        // `wParam` 的两个取值必须**分别处理**，只挡住一个会留下 1px 的缝：
        //  - `wParam != 0`（带 `WINDOWPOS` 的完整调用）→ 返回 0；
        //  - `wParam == 0`（**改尺寸时**的简化调用，`lParam` 只是一个 `RECT*`）→
        //    交给 `DefWindowProc` 时会按 `WS_THICKFRAME` 预留边框，客户区因此比窗口少 1px。
        //    实测（gbcode，1.5x）：窗口 2355x1281、客户区 2355x1280。
        //    而画布是按客户区分派的 ⇒ GPU 腿会把整块纹理缩放 1px → 整屏发糊；
        //    画面内容跟着少一排像素。标准修法：先让 `DefWindowProc` 算，再把客户区改回整窗。
        if (!decorations_) {
          if (wparam != 0) return 0;
          const LRESULT result = ::DefWindowProcW(window, message, wparam, lparam);
          auto* rect = reinterpret_cast<RECT*>(lparam);
          if (rect != nullptr) {
            RECT whole{};
            if (::GetWindowRect(window, &whole) != 0) {
              rect->left = 0;
              rect->top = 0;
              rect->right = whole.right - whole.left;
              rect->bottom = whole.bottom - whole.top;
            }
          }
          return result;
        }
        break;
      }

      case WM_NCHITTEST: {
        // 外观自绘、**命中也自绘**：系统按 `HT*` 码决定"这次按下是拖动还是缩放"，
        // 于是自绘窗框的边缘拖动与 Aero Snap 全部走系统实现（不重造手势、不丢手势）。
        //
        // 坐标：`lparam` 给的是**未缩放的屏幕像素**，要先换成客户区再除 scale
        // （与 `to_logical` 同一口径——协议/UI/脚本一律逻辑坐标）。
        const math::Point screen = hit_point(lparam);
        POINT point{static_cast<LONG>(screen.x), static_cast<LONG>(screen.y)};
        ::ScreenToClient(window, &point);
        RECT client{};
        if (::GetClientRect(window, &client) == 0) break;
        const float safe_scale = scale_ > 0.0f ? scale_ : 1.0f;
        const math::Point logical{static_cast<float>(static_cast<double>(point.x) /
                                                    static_cast<double>(safe_scale)),
                                  static_cast<float>(static_cast<double>(point.y) /
                                                    static_cast<double>(safe_scale))};
        const math::Size client_size{static_cast<float>(client.right) / safe_scale,
                                     static_cast<float>(client.bottom) / safe_scale};
        if (window_resizable_) {
          const WindowEdge edge = ui::resize_edge_at(logical, client_size, resize_border());
          if (edge != WindowEdge::None) return hit_code(edge);
        }
        // 最大化后不该再能拖边缩放（与系统行为一致：最大化窗口没有可见边缘）。
        if (::IsZoomed(window) != 0) return HTCLIENT;
        // 其余落点交回默认处理（系统会按位置给出 HTCLIENT/HTCAPTION 等）。
        break;
      }

      case WM_NCLBUTTONDOWN: {
        // 命中码是我们自己回给系统的（拖拖动/缩放区域）：系统此时会发 WM_NCLBUTTONDOWN
        // 启动模态循环——非客户区被我们去掉了，不转发的话拖动**根本不会开始**
        // （表现为"按在标题栏上没反应"）。
        if (!decorations_) {
          const int hit = static_cast<int>(wparam);
          switch (hit) {
            case HTCAPTION:
            case HTLEFT:
            case HTRIGHT:
            case HTTOP:
            case HTBOTTOM:
            case HTTOPLEFT:
            case HTTOPRIGHT:
            case HTBOTTOMLEFT:
            case HTBOTTOMRIGHT:
              return ::DefWindowProcW(window, WM_NCLBUTTONDOWN, wparam, lparam);
            default: break;
          }
        }
        break;
      }

      case WM_SYSCOMMAND: {
        // 最大化交给系统的默认实现会在"无装饰"下算出错误尺寸（见 `apply_maximized_bounds`），
        // 因此在这里拦下并给工作区矩形。其余系统命令（最小化/还原/系统菜单）原样下传——
        // 它们不依赖边框，按默认路径走才不会丢 `Alt+Space` 等系统手势。
        if (!decorations_) {
          const WPARAM command = wparam & 0xFFF0U;
          if (command == SC_MAXIMIZE) {
            apply_maximized_bounds();
            return 0;
          }
        }
        break;
      }

      case WM_SIZE: {
        if (surface_ == nullptr) return 0;
        // 最小化不用管（恢复时还会来一次非最小化的 WM_SIZE）
        if (wparam == SIZE_MINIMIZED) return 0;
        // 最大化/还原后重新校正一次尺寸：`WM_SYSCOMMAND` 拦下的是"用户点最大化"，
        // 而 `ShowWindow(SW_MAXIMIZE)`（自绘按钮路径）与系统手势绕过它——统一在这里兜底，
        // 否则那条路径下窗口会盖住任务栏。
        if (!decorations_ && (wparam == SIZE_MAXIMIZED) && ::IsZoomed(window) != 0) {
          MONITORINFO info{};
          info.cbSize = sizeof(info);
          const HMONITOR monitor = ::MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
          RECT current{};
          if (::GetMonitorInfoW(monitor, &info) != 0 && ::GetWindowRect(window, &current) != 0) {
            const RECT& work = info.rcWork;
            const int width = current.right - current.left;
            const int height = current.bottom - current.top;
            if (current.left != work.left || current.top != work.top ||
                width != work.right - work.left || height != work.bottom - work.top) {
              (void)::SetWindowPos(window, nullptr, work.left, work.top, work.right - work.left,
                                   work.bottom - work.top,
                                   SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
            }
          }
        }
        // **只记"尺寸脏"与"待定尺寸"**，实际重建推迟到 `framebuffer()`（本函数给的重绘
        // 一帧里就会用到）——而不在窗口过程里直接重建，因为重建还要更新 `logical_*`
        // 与 swapchain，那些由 `allocate_buffers` 一处口径管。
        // 同时**立即**更新 `logical_size()` 的数据源——这是打破"等待输入"死锁的关键：
        //
        //   tick 的渲染条件是 `logical_size() != root.viewport()`；若 logical_size
        //   仍报旧值（等重建时才更新），则 viewport 也是旧值 → 两者相等 →
        //   repaint 不置位 → render_frame 不执行 → framebuffer() 不被调 →
        //   重建永不发生 → 屏幕停在拉伸的旧内容上，直到某个输入事件置 repaint。
        //   （用户实测："要鼠标动一下才清晰"——就是这个死锁。）
        // 尺寸信息**先**于缓冲更新：布局/视口可以立即跟随新尺寸，缓冲在
        // 本帧取画布时一次重建到位。
        RECT client{};
        if (::GetClientRect(window, &client) != 0 && client.right > 0 && client.bottom > 0) {
          size_dirty_ = true;
          pending_width_ = static_cast<int>(client.right);
          pending_height_ = static_cast<int>(client.bottom);
          logical_width_exact_ = static_cast<float>(client.right) / scale_;
          logical_height_exact_ = static_cast<float>(client.bottom) / scale_;
          logical_width_ = std::max(1, static_cast<int>(std::lround(logical_width_exact_)));
          logical_height_ = std::max(1, static_cast<int>(std::lround(logical_height_exact_)));
          repaint_for_resize();
        }
        return 0;
      }

      case WM_DPICHANGED: {
        const float new_scale = static_cast<float>(LOWORD(wparam)) / 96.0f;
        const auto* suggested = reinterpret_cast<const RECT*>(lparam);
        if (suggested != nullptr) {
          ::SetWindowPos(window, nullptr, suggested->left, suggested->top,
                         suggested->right - suggested->left, suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        // 与 `set_device_scale` 同一口径：**客户区是唯一真源**。
        // 手写 `client / scale` 取整再回乘可能差 1px，那会让 DXGI 拉伸整块纹理（整屏发糊）。
        (void)sync_buffers_to_client(new_scale);
        return 0;
      }

      // 光标必须在这里设：Windows 每次鼠标移动后都会用**窗口类默认光标**
      // 覆盖掉 `SetCursor` 的效果，所以“只在别处设一次”等于没设。
      // `WM_SETCURSOR` 是系统在真正绘制光标之前给的最后一个改口机会。
      //
      // 返回 TRUE 表示“我处理了光标，别再按默认来”——返回 FALSE 会让系统
      // 接着用类光标（箭头）覆盖。
      case WM_SETCURSOR:
        if (LOWORD(lparam) == HTCLIENT) {
          apply_cursor();
          return TRUE;
        }
        break;
      case WM_MOUSEMOVE:
        // 首次进入客户区时订阅 `WM_MOUSELEAVE`（一次性事件，触发后需重新订阅）。
        // 没有它，指针滑出窗口后不再有任何消息——悬浮高亮与语义光标会卡在
        // 最后命中的元素上（用户报的“高亮不灭/手型光标被带出窗口”）。
        if (!tracking_mouse_leave_) {
          TRACKMOUSEEVENT track{};
          track.cbSize = sizeof(track);
          track.dwFlags = TME_LEAVE;
          track.hwndTrack = window;
          if (::TrackMouseEvent(&track) != 0) tracking_mouse_leave_ = true;
        }
        push_mouse(ui::EventKind::MouseMove, lparam, 0, 1);
        return 0;
      case WM_MOUSELEAVE: {
        // 指针离开客户区：发**窗口级**离开（UiRoot 清 hover/光标/合并移动）。
        // 订阅是一次性的，这里清标记——下次 WM_MOUSEMOVE 会重新订阅。
        tracking_mouse_leave_ = false;
        events_.push_back(ui::Event{.kind = ui::EventKind::WindowLeave});
        return 0;
      }
      case WM_LBUTTONDOWN:
        ::SetCapture(window);
        begin_primary_press(lparam, /*confirmed_repeat=*/false);
        return 0;
      case WM_LBUTTONUP:
        ::ReleaseCapture();
        end_primary_press(lparam);
        return 0;
      case WM_LBUTTONDBLCLK:
        // 系统识别出的“又一次按下”。
        //
        // **`DBLCLK` 代替了第二次的 `LBUTTONDOWN`**（不是额外多一条）：真实序列是
        // `DOWN, UP, **DBLCLK**, UP`。所以它必须**当一次按下**处理——
        // 送 `MouseDown` 并把连击数推到 2。
        //
        // 旧实现在这里只发 `DoubleClick`（并在 `UP` 里再补一个 `Click`），后果有两半：
        //   ｜ 第二次按下在框架里根本不存在 ⇒ 实测一次双击 `mousedown=1 / mouseup=2`，
        //   ｜ 按下归属、按住态、焦点转移全部跳过；
        //   ｜ 一次双击产出 `Click` + `DoubleClick` + `Click` **三个**点击族事件，
        //   ｜ `Button` 在 `Click` 与 `DoubleClick` 上都激活 ⇒ 用户点一次被触发 **3** 次。
        // “一次手势算几次点击”的账只能由后端记（`ClickStreak`，三个平台共用一份），
        // 让每个组件自己用标志位去猜，就是每新增一个组件就再踩一次。
        begin_primary_press(lparam, /*confirmed_repeat=*/true);
        return 0;
      case WM_RBUTTONDOWN:
        push_mouse(ui::EventKind::MouseDown, lparam, 2, 1);
        return 0;
      case WM_RBUTTONUP:
        push_mouse(ui::EventKind::MouseUp, lparam, 2, 1);
        return 0;
      case WM_MBUTTONDOWN:
        push_mouse(ui::EventKind::MouseDown, lparam, 3, 1);
        return 0;
      case WM_MBUTTONUP:
        push_mouse(ui::EventKind::MouseUp, lparam, 3, 1);
        return 0;
      case WM_MOUSEWHEEL: {
        ui::Event event;
        event.kind = ui::EventKind::Wheel;
        // 滚轮消息的坐标是**屏幕**坐标，要转到客户区
        POINT point{static_cast<LONG>(static_cast<short>(LOWORD(lparam))),
                    static_cast<LONG>(static_cast<short>(HIWORD(lparam)))};
        ::ScreenToClient(window, &point);
        event.position = math::Point{static_cast<float>(static_cast<double>(point.x) / static_cast<double>(scale_)),
                                     static_cast<float>(static_cast<double>(point.y) / static_cast<double>(scale_))};
        // 一格 = WHEEL_DELTA(120) → 1.0；与 X11 后端的"行"口径一致
        event.wheel_delta = static_cast<float>(static_cast<short>(HIWORD(wparam))) / 120.0f;
        events_.push_back(std::move(event));
        return 0;
      }

      case WM_KEYDOWN:

      case WM_SYSKEYDOWN:
        pending_key_ = wparam;
        push_key(ui::EventKind::KeyDown);
        return message == WM_SYSKEYDOWN ? ::DefWindowProcW(window, message, wparam, lparam) : 0;
      case WM_KEYUP:
      case WM_SYSKEYUP:
        pending_key_ = wparam;
        push_key(ui::EventKind::KeyUp);
        return 0;
      case WM_CHAR: {

        ui::Event event;
        event.kind = ui::EventKind::TextInput;
        // 控制字符（\r \t \b 等）不是"文本输入"，由键事件表达
        if (wparam >= 32 && wparam != 127) {
          // 代理对：高半先挂起，低半到达才拼成一个码点。
          const auto unit = static_cast<std::uint32_t>(wparam);
          if (unit >= 0xD800U && unit <= 0xDBFFU) {
            pending_high_surrogate_ = unit;
            return 0;
          }
          char32_t code = static_cast<char32_t>(unit);
          if (unit >= 0xDC00U && unit <= 0xDFFFU) {
            if (pending_high_surrogate_ != 0U) {
              code = static_cast<char32_t>(0x10000U +
                                           ((pending_high_surrogate_ - 0xD800U) << 10U) +
                                           (unit - 0xDC00U));
            }
            pending_high_surrogate_ = 0U;
          }
          append_utf8(event.text, code);
          events_.push_back(std::move(event));
        }
        return 0;
      }

      // —— 输入法（IME）——
      //
      // 这四条消息是“中文输入能在窗口里用”的全部。旧实现一条都不处理，
      // 于是：组合串不显示、候选窗飘在系统默认位置（屏幕左上角），
      // 用户看到的是“打字没反应、突然蹦出一串字在某处”。
      case WM_IME_REQUEST: {


        // **TSF 系输入法询问位置就在这里**。
        //
        // 为何必须有：`ImmSetCandidateWindow` 是 IMM32 老接口，而搜狗/微软拼音/
        // QQ 拼音这些走 TSF 的输入法通过 `WM_IME_REQUEST` 问“光标在哪”。
        // 不回应就视为“不知道位置”——候选窗与组合窗全摆到客户区 (0,0)，
        // 也就是窗口左上角（实测截图：候选窗压在标题栏上，而光标在底部输入框）。
        if (!last_ime_caret_.has_value()) break;
        const math::Rect caret = *last_ime_caret_;
        const float safe_scale = scale_ > 0.0f ? scale_ : 1.0f;
        const float line_h = caret.height > 0.0f ? caret.height : 20.0f;

        // ## 两条分支的 `pt` 语义**不同**（2026-11-28 实测：统一就多下移一整个行高）
        //
        // | 接口 | `pt` 是什么 | 要不要自己加行高 |
        // |---|---|---|
        // | `IMECHARPOSITION`（`IMR_QUERYCHARPOSITION`） | **插入点所在字符的位置** | **不加**：行高由 `cLineHeight` 单独给，输入法自己往下摆 |
        // | `CANDIDATEFORM`（`IMR_CANDIDATEWINDOW`） | 候选窗**左上角** | **要加**：否则候选窗盖住正在输入的那一行 |
        //
        // 曾经把两者“统一成行底”，结果 `IMECHARPOSITION` 那条让输入法
        // 在“行底”上再加一次行高，候选窗跑到输入框**下方很远**
        //（用户实测截图：`ni'hao` 的候选窗浮在输入框下面一整个行高处）。
        POINT caret_origin{static_cast<LONG>(caret.x * safe_scale),
                           static_cast<LONG>(caret.y * safe_scale)};
        if (::ClientToScreen(window, &caret_origin) == 0) break;
        const auto line_height = static_cast<UINT>(line_h * safe_scale);
        // 候选窗左上角 = 字符位置的**下一行**（行底）。
        POINT below_line{caret_origin.x, caret_origin.y + static_cast<LONG>(line_height)};

        // —— `IMR_QUERYCHARPOSITION`：现代输入法问“光标字符在哪”——
        //
        // 回填 `IMECHARPOSITION`（**不是** `CANDIDATEFORM`）。
        // 两者字段布局完全不同（前者 36 字节：dwSize/dwCharPos/pt/cLineHeight/
        // rcDocument；后者 32 字节：dwIndex/dwStyle/ptCurrentPos/rcArea），
        // 写错会“成功返回、但输入法读到垃圾后自己推算”。
        if (wparam == kImrQueryCharPosition) {
          auto* info = reinterpret_cast<IMECHARPOSITION*>(lparam);
          if (info == nullptr) return FALSE;
          info->dwSize = sizeof(IMECHARPOSITION);
          // 真实字符偏移：恒给 0 而文本非空时，搜狗会只采信 `pt.y`、
          // 丢弃 `pt.x`（候选窗退回窗口水平中心）。
          info->dwCharPos = static_cast<DWORD>(ime_char_offset_);
          // **行顶**，不是行底（见上面那段说明）。
          info->pt = caret_origin;
          info->cLineHeight = line_height;
          // `rcDocument` 给客户区屏幕矩形（零矩形时输入法会把它当“无有效文档”）。
          RECT client{};
          ::GetClientRect(window, &client);
          POINT doc_tl{client.left, client.top};
          POINT doc_br{client.right, client.bottom};
          ::ClientToScreen(window, &doc_tl);
          ::ClientToScreen(window, &doc_br);
          info->rcDocument = RECT{doc_tl.x, doc_tl.y, doc_br.x, doc_br.y};
          // 纵向位置关键（本次修复的判据）：`pt` 必须是**行顶**，
          // 行高由 `cLineHeight` 单独给。留一行日志便于真窗口核验。
          ST_LOG_INFO("[ime] IMR_QUERYCHARPOSITION charPos={} pt=({},{}) lineH={}",
                      static_cast<unsigned long>(info->dwCharPos),
                      static_cast<long>(info->pt.x), static_cast<long>(info->pt.y),
                      static_cast<unsigned long>(info->cLineHeight));
          return TRUE;
        }
        // —— `IMR_CANDIDATEWINDOW`：老式输入法问“候选窗该放哪”——
        if (wparam == kImrCandidateWindow) {
          auto* form = reinterpret_cast<CandidateForm*>(lparam);
          if (form == nullptr) return FALSE;
          // **`style` 必须给**：回填 `CANDIDATEFORM` 时只有 `CFS_CANDIDATEPOS`
          // 才表示“按我给的 `current_pos` 放”。留 0 时输入法视为没有有效位置，
          // 退回它自己的推算。
          form->style = kCfsCandidatePos;
          form->index = 0;
          // 这里是**候选窗左上角**，所以给行底（与 `IMECHARPOSITION` 反着来）。
          form->current_pos = below_line;
          // **`area` 全零**：真正“不给排除区”的写法是零矩形，而不是一条零宽线。
          form->area = RECT{0, 0, 0, 0};
          return TRUE;
        }
        break;
      }

      case WM_IME_SETCONTEXT:

        // 让系统自己画组合窗（我们只负责把位置告诉它）；
        // 不清 `ISC_SHOWUICOMPOSITIONWINDOW` 的话组合串不显示。
        // 同时告知后端“有人要编辑了”让默认 IME 窗口（DefWindowProc 不做）。
        //
        // **这里也要定位一次**：系统正是在本消息前后才决定候选窗/组合窗的第一帧位置。
        // 只在 `WM_IME_STARTCOMPOSITION` 里定位时，某些输入法（搜狗/微软拼音的弹窗）
        // 会先用系统默认位置画一帧、后续 COMPOSITION 才纠正——
        // 用户看到的就是“候选窗没对准光标”。
        apply_ime_forms();
        return ::DefWindowProcW(window, message, wparam,
                                lparam | kIscShowUiCompositionWindow);

      case WM_IME_STARTCOMPOSITION:

        composing_ = true;
        preedit_.clear();
        // 组合一开始就把候选窗定位到光标的当前行：这是“首次弹出就对”的关键，
        // 否则第一次组合会用系统默认位置（要等 100ms 后的第一次 COMPOSITION 才纠正）。
        apply_ime_forms();
        return 0;

      case WM_IME_COMPOSITION: {

        // 结果串（用户选定）→ 作为一条正常的 `TextInput` 送出（走既有编辑路径，
        // 进撤销栈的是**一次完整的插入**，而不是每个组合步一条）。
        if ((lparam & kGcsResultStr) != 0) {
          const std::wstring result = composition_string(kGcsResultStr);
          ui::Event event;
          event.kind = ui::EventKind::TextInput;
          append_utf16_as_utf8(event.text, result);
          if (!event.text.empty()) events_.push_back(std::move(event));
          preedit_.clear();
          composing_ = false;
          apply_ime_forms();
          // ⚠ **不在这里再补一条 `WM_CHAR`**：`GCS_RESULTSTR` 已经给出了完整串，
          // 而 `WM_CHAR` 也会由系统在本条消息之后自己发（与 `CONVENTIONS.md`
          // “一次物理按键 = KEYDOWN + 一条 CHAR，不要再补”同一条纪律）。
          return 0;
        }
        // 组合串（尚未选定）→ 预编辑事件（**不进文本**，只是显示态）。
        if ((lparam & kGcsCompStr) != 0) {
          const std::wstring text = composition_string(kGcsCompStr);
          std::string utf8;
          append_utf16_as_utf8(utf8, text);
          // 预编辑串内的光标（UTF-16 码元偏移 → 码点数）：IME 给的是码元口径，
          // UI 层要的是“第几个字后面”，否则 CJK 之外的字符会漂位。
          const int units = composition_cursor_units();
          int code_points = 0;
          for (int index = 0; index < units && static_cast<std::size_t>(index) < text.size();
               ++index) {
            const auto unit = static_cast<std::uint32_t>(text[static_cast<std::size_t>(index)]);
            // 代理对的低半不单独计数（它不构成一个码点）。
            if (unit >= 0xDC00U && unit <= 0xDFFFU) continue;
            ++code_points;
          }
          ui::Event event;
          event.kind = ui::EventKind::ImeComposition;
          event.text = std::move(utf8);
          event.preedit_cursor = code_points;
          events_.push_back(std::move(event));
          preedit_ = text;
          composing_ = !text.empty();
          apply_ime_forms();
        }
        return 0;
      }

      case WM_IME_ENDCOMPOSITION:
        composing_ = false;
        preedit_.clear();
        // 组合结束（无论选定还是取消）：发一条**空预编辑**，让编辑器擦掉临时串。
        events_.push_back(ui::Event{.kind = ui::EventKind::ImeComposition});
        return 0;

      case WM_KILLFOCUS:
        events_.push_back(ui::Event{.kind = ui::EventKind::FocusOut});
        return 0;
      case WM_SETFOCUS:
        events_.push_back(ui::Event{.kind = ui::EventKind::FocusIn});
        return 0;

      case WM_ACTIVATE: {
        // **窗口激活/失活**（Alt+Tab、任务栏点击、点击别的程序）。
        //
        // 失活（WA_INACTIVE）：指针没动但用户已不在本窗口——悬浮态留着就是
        // 「切回来时按钮还亮着」的残影；发一条 WindowLeave 让 UiRoot 一次性清掉
        // （hover/光标/合并移动，语义同滑出窗口）。        //
        // 激活（WA_ACTIVE/WA_CLICKACTIVE）：用 `GetCursorPos` **合成一条 MouseMove**——
        // 指针可能正停在窗口内某个控件上，但切换过程没有鼠标事件，悬浮与光标
        // 停在切换前的旧状态（用户报的「切前台但没点击过、指针无变化」）。
        // 合成的 move 会走正常解析链，悬浮/光标立刻跟上真实位置。
        // 坐标在窗外时 `to_logical` 会给出越界值——那没关系：命中不到任何元素，
        // hover 自然为空，等价于离开语义。
        const int active = LOWORD(wparam);
        if (active == WA_INACTIVE) {
          events_.push_back(ui::Event{.kind = ui::EventKind::WindowLeave});
        } else {
          POINT cursor{};
          if (::GetCursorPos(&cursor) != 0 && ::ScreenToClient(window, &cursor) != 0) {
            const float safe_scale = scale_ > 0.0f ? scale_ : 1.0f;
            ui::Event move;
            move.kind = ui::EventKind::MouseMove;
            move.position = math::Point{
                static_cast<float>(static_cast<double>(cursor.x) / static_cast<double>(safe_scale)),
                static_cast<float>(static_cast<double>(cursor.y) / static_cast<double>(safe_scale))};
            // 修饰键状态与真实鼠标事件同口径（`push_mouse` 同一判定）。
            move.ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
            move.shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
            move.alt = (::GetKeyState(VK_MENU) & 0x8000) != 0;
            events_.push_back(std::move(move));
          }
        }
        return 0;
      }

      case WM_ERASEBKGND:
        return 1;  // 我们整屏重绘，抑制系统擦背景（否则闪白）

      case WM_NCACTIVATE: {
        // 去装饰窗口的**未激活边框**：必须在这里拦掉系统的「框架重画」。
        //
        // 现象（用户报）：窗口失焦（点别的程序、Alt+Tab）后，四周内侧冒出一圈约 10px
        // 的灰白边框，把应用画的外圈像素盖掉；激活后自己消失。
        //
        // 真因（实测，`tools/window_frame_dwm_policy.cpp` 逐变体）：
        // `DefWindowProc(WM_NCACTIVATE)` 会按 `WS_THICKFRAME` 画「未激活边框」。而自绘窗框
        // 用 `WM_NCCALCSIZE` 返回 0 把客户区扩成整窗，于是那圈边框**正好画在客户区里**
        // （窗口自己的重定向表面），盖掉外圈 10px 的应用像素。它与 DWM 属性、
        // `WS_EX_LAYERED`、是否 TOPMOST 全无关；只有 `WM_NCCALCSIZE` 不归零时才不出现
        // ——但那条路会把客户区缩掉一圈，等于放弃自绘窗框（`CONVENTIONS.md` §10 第 7 条）。
        //
        // 修法：`lParam = -1` 调 `DefWindowProc`。这个取值（`TRUE`/`FALSE` 之外的第三个值）
        // 的语义就是「只更新激活状态，**不重画**非客户区」——两件事都要，不能省：
        //   · 直接 `return TRUE` 不调默认实现：激活状态位不更新，后续系统判定错乱；
        //   · 直接 `return FALSE`：系统认为「框架状态没改完」，有些路径会把窗口标记成
        //     仍处于失活态（实测探针里「失焦生效=0」）。
        // 实测同一探针：默认实现 → 失焦带 10px；`lParam=-1` → **0px**，且窗口其余行为不变。
        //
        // 成本：零（不做任何额外绘制，只是不再让系统画那 10px）。
        if (!decorations_) {
          (void)::DefWindowProcW(window, message, wparam, -1);
          return TRUE;
        }
        break;
      }

      default: break;
    }
    return ::DefWindowProcW(window, message, wparam, lparam);
  }

  HWND window_{nullptr};
  /// `remember_foreground_window()` 记下的外部窗口（“之后把焦点还给它”）。
  /// 不持引用（`IsWindow` 只在用前校验），因为目标窗口可能中途被关掉。
  HWND remembered_foreground_{nullptr};
  /// 已注册的全局热键 id（注销时用；也是幂等的依据）。
  std::unordered_set<int> registered_hotkeys_{};
  /// 自上次 `take_clipboard_changes` 以来剪贴板变了几次（`WM_CLIPBOARDUPDATE` 填）。
  /// 原子：消息可能在另一个线程的泵里到达（虽然当前架构下都在主线程）。
  std::atomic<std::uint32_t> clipboard_changes_{0};
  /// 是否已 `AddClipboardFormatListener`（幂等与 `stop` 共用）。
  bool clipboard_listening_{false};
  /// 自上次 `take_triggered_hotkeys` 以来被按下的热键 id（`WM_HOTKEY` 填）。
  std::vector<int> hotkey_hits_{};
  /// 是否已 `ShowWindow`（与 `create_window` 分离，见 `show_when_ready`）。
  bool shown_{false};
  /// 是否让窗口系统画标题栏/边框（默认 `false` = 自绘，见 `CONVENTIONS.md` §10 第 7 条）。
  bool decorations_{false};
  /// 关窗→托盘常驻：用户点 × 时隐藏窗口而非请求退出（见 `WindowOptions::tray_minimize_on_close`）。
  bool tray_minimize_on_close_{false};
  /// 窗口是否可缩放（`WindowOptions::resizable`）：关掉后边缘命中不参与缩放。
  bool window_resizable_{true};
  /// 是否给窗口挂 DWM 外阴影（`WindowOptions::window_shadow`）。
  /// 运行时会因 DWM 不接受而转 `false`（见 `create_window`）。
  bool shadow_enabled_{true};
  /// 是否**钉在窗口层最底部**（桌面壳）。由 `WM_WINDOWPOSCHANGING` 持续维持。
  bool stay_at_bottom_{false};
  /// 启动是否铺满整块显示器（`WindowOptions::fill_monitor`）：只影响建窗尺寸排，
  /// 后续尺寸/位置全走 `WM_SIZE` 与 `fit_window_to_monitor`。
  bool fill_monitor_{false};
  /// 本进程是否 hid 了系统任务栏（`WM_DESTROY` 与显式还原都用它判）。
  bool system_taskbar_hidden_{false};
  /// 任务栏守卫子进程句柄（隐藏任务栏时拉起；父进程一死——**包括被强杀**——它还原）。
  void* taskbar_guard_{nullptr};
  /// 背景磨砂是否已确认生效（`set_backdrop_blur` 读回成功才置位）。
  ///
  /// `show_early` 靠它决定要不要涂不透明底色：磨砂开着的时候涂底色会把
  /// DWM 刚垫上的模糊层盖掉（用户会看到"磨砂闪一下变纯色块"）。
  bool backdrop_active_{false};
  /// 画布里当前是**启动卡**（非应用的一帧）。
  ///
  /// 为何要与 `canvas_painted_` 分开：`canvas_painted_` 的语义是"里面的内容可信，
  /// 系统任何 `WM_PAINT` 都可以拿它重贴"——而启动卡确实是可信的，但它**不属于应用**。
  /// 合成一个位会让后者（“应用已交出第一帧”）失去判据（那正是黑屏守卫的锚点）。
  bool early_content_active_{false};
  /// 磨砂档“画布无内容、本次不贴”的日志只报一次。
  bool layered_paint_skipped_logged_{false};
  /// `UpdateLayeredWindow` 失败只报一次（否则每帧刷屏）。
  bool layered_fail_logged_{false};

  // ── 窗口底色（用于 `WM_ERASEBKGND` 的背景刷、`show_early` 的填充、以及
  //    **画布尚无有效内容时的上屏替身**）──
  //
  // 圆角与外阴影均交给 DWM（见 `create_window`），底色那么也要跟主题走
  // （`set_window_background`），这里只留一个**兜底初值**：
  // 它只在应用尚未告知前生效（如创建就失败的早期路径）。
  std::uint32_t chrome_edge_rgb_{0xF7F7FAU};
  /// 画布里是否已有**被应用绘制过**的内容（`canvas_painted_`）。
  ///
  /// 为什么需要这个位：画布会**变空**而不只是变尺寸——`resize_buffers_in_place()`
  /// 调 `Surface::resize` 后新缓冲内容未定义（实测全零），而 `WM_PAINT` 会立刻
  /// 无条件 `blit()`。于是「一块全零画布」被贴到屏幕上，盖掉了 `show_early`
  /// 刚涂好的主题底色，用户看到一段纯黑（实测 1.5x 下 133ms、1.0x 下 99ms，
  /// 时长随画布面积增长——那正是首帧绘制的耗时）。
  ///
  /// 何时置真：应用通过 `framebuffer()` 取走画布（= 接下来就要往里画），
  /// 或应用 `present()` 了一帧（在软件路径上 present 与「画完了」同义）。
  /// 何时置假：任何让缓冲内容失效的操作——`Surface::resize`（快路径）与
  /// 整块重建（`allocate_buffers`）。
  bool canvas_painted_{false};
  /// 上一条日志只报一次（见 `blit()` 的底色分支）。
  bool matte_logged_{false};
  HDC memory_dc_{nullptr};
  HBITMAP dib_{nullptr};
  std::uint32_t* dib_pixels_{nullptr};
  /// DIB 当前覆盖的物理尺寸（0 = 未分配）。`blit()` 靠它判断要不要惰性重建。
  int dib_width_{0};
  int dib_height_{0};
  WPARAM pending_key_{0};
  /// `WM_CHAR` 的高位代理挂起位（非 BMP 字符成对合成用）。
  std::uint32_t pending_high_surrogate_{0};
  /// 输入法组合中（`WM_IME_STARTCOMPOSITION` 置、`ENDCOMPOSITION` 清）。
  bool composing_{false};
  /// 最近一条预编辑串（UTF-16；仅用于调试/重置，不参与事件内容）。
  std::wstring preedit_{};
  /// 最近一次从 UI 上报的**文本插入点**（逻辑像素，客户区坐标）。
  std::optional<math::Rect> last_ime_caret_{};
  /// 插入点的**字符偏移**（`IMECHARPOSITION::dwCharPos` 的来源）。
  std::size_t ime_char_offset_{0};
  /// 绘制面：软件或 GPU（由 `--st-renderer` / `auto` 决定）。
  /// 之前这里是具体 `Canvas` 且完全忽略 `options.renderer`——真实窗口下**永远走软件**，
  /// `--st-renderer gpu` 静默失效（实测绘制耗时 22.95ms vs 无头 GPU 的 1.31ms 才发现）。
  std::unique_ptr<raster::Surface> surface_{};
  /// DXGI 呈现器（仅 GPU 画布 + 真实窗口时存在）；为空时走 GDI blit。
  std::unique_ptr<raster::gpu::Presenter> presenter_{};
  std::uint64_t present_frames_{0};
  /// 本帧**应该上屏却没能上屏**的次数（DIB 建不出来 / 拿不到窗口 DC）。
  ///
  /// 为何要单独计数而不只看 `frames_`：`frames_` 旧口径只在真送显时自增，
  /// 而“完全不上屏”与“根本没人调 present”在计数器上长得一模一样。
  /// 本字段让“调了但没送出去”成为一个能看见的数（发布时间正常、屏幕却空着，
  /// 正是 2026-10-20 那个软件路径空白窗口的典型形态）。
  std::uint64_t present_skipped_{0};
  bool present_fallback_logged_{false};
  /// 应用声明的本帧改动区（**逻辑像素**；空 = 整帧）——由 `set_present_region` 写入。
  ///
  /// **软件路径已真用它做局部上屏**（2026-11-04）：只重排 + 只 BitBlt 这块区域
  //（物理换算用 `resolve_present_area`，与 X11 同一纯函数）。GPU swapchain 路径
  /// 仍走 `CopySubresourceRegion`（app.cpp:1082 的局部上屏另一条腿）。
  /// `present()` 每帧消费后清零——不消费会让下一帧误走局部路径。
  math::IntRect present_region_{};
  /// 请求的渲染器（来自 `--st-renderer`；`auto` 表示"首次建面时实测选优"）。
  std::string renderer_{"auto"};
  /// **已解析**的渲染器（`"gpu"` / `"software"`）；空 = 尚未选型。
  /// 见 `allocate_buffers` 里的说明：选型只做一次，尺寸变化不再重跑基准。
  std::string resolved_renderer_{};
  /// 首次选型的理由（`auto 实测（…）` 那段）；后续重建沿用，不丢可复现性。
  std::string renderer_base_note_{};
  std::string renderer_name_{"software"};
  std::string renderer_note_{};
  std::deque<ui::Event> events_{};
  std::string title_{};
  /// 当前语义光标（`WM_SETCURSOR` 每次都用它重设——见那个 case 的说明）。
  /// 是否已订阅 `WM_MOUSELEAVE`（`TrackMouseEvent` 是一次性的，触发后要重新订阅）。
  ///
  /// 为何每次 move 都要问一遍而不是订阅一次永久有效：`TME_LEAVE` 在触发
  /// （或窗口失活被系统撤销）后自动失效，标志位跟着清——下次进窗重新订阅。
  bool tracking_mouse_leave_{false};
  /// 左键连击账（一次按放 = 一条 `MouseDown` + 一条 `MouseUp` + **恰好一条**点击族事件）。
  /// 与 X11/Wayland 共用同一份实现：三个平台对“双击算几下”必须是同一笔账。
  detail::ClickStreak left_clicks_{};
  ui::MouseCursor cursor_{ui::MouseCursor::Arrow};
  int logical_width_{1280};   ///< 逻辑尺寸（取整；用于"改窗口尺寸"时的换算与日志）
  int logical_height_{720};
  /// 精确逻辑尺寸 = 物理 / scale（供 `logical_size()` 汇报；布局按它排布）
  float logical_width_exact_{1280.0f};
  float logical_height_exact_{720.0f};
  float scale_{1.0f};
  std::uint64_t frames_{0};
  bool class_registered_{false};
  bool close_requested_{false};
  /// 自建的窗口图标（`set_window_icon`）：必须自己 `DestroyIcon`——
  /// 它们是本进程创建的内核对象，不随窗口销毁释放。
  HICON icon_large_{nullptr};
  HICON icon_small_{nullptr};

  // ── 原生子窗口宿主（路线 B）──

  /// 宿主窗口（`WS_CHILD | WS_CLIPCHILDREN`）：外部窗口挂它下面，溢出部分被裁掉。
  HWND child_host_{nullptr};
  /// 当前嵌入的外部窗口（`nullptr` = 没嵌）。
  HWND child_view_{nullptr};
  /// 外部窗口客户区内真内容顶边的偏移（它的自绘标题栏高）。
  /// 靠**几何**测得（读渲染子窗口矩形），不靠像素判据——见 `detect_title_bar_height`。
  int title_bar_height_{0};
  /// 当前是否因为“与可见区无交集”而把宿主藏了起来。
  bool hidden_by_clip_{false};  /// 嵌入前的原样式（`dismiss` 时**必须**恢复，否则外部窗口永久变成`WS_CHILD`）。
  LONG_PTR child_style_saved_{0};
  LONG_PTR child_ex_style_saved_{0};
  /// **嵌入前**外部窗口的屏幕矩形（`dismiss` 时还原它，否则标题栏可能落在屏外）。
  ///
  /// 为何必须自己记：`SetParent` 之后 `GetWindowRect` 给的是相对宿主的坐标，
  /// 原值已经无从恢复；而嵌入期又会把窗口上移一个标题栏高度来藏标题栏。
  std::optional<detail::PixelRect> child_rect_saved_{};

  /// 托盘图标自定义消息（`WM_APP + 1`；见 `set_tray_icon` 说明）。
  static constexpr UINT kTrayMessage = WM_APP + 1;
  /// 托盘图标 id（一个窗口一个图标）。
  static constexpr UINT kTrayIconId = 1;
  /// 当前托盘图标句柄（通知区显示的那一个）。
  HICON tray_icon_{nullptr};

  // ── 延迟 GPU 升级（`WindowOptions::defer_gpu`，见 AppOptions 的说明）──
  //
  // 窗口用软件画布先开出来，这个线程只做耗时的大头（建 D3D11 设备 +
  // 预热着色器管线，实测共 ~385 ms）。**swapchain 不在后台建**：
  // `CreateSwapChain` 内部要跑消息泵（与创建它的窗口同线程），
  // 在别的线程上调会失败——所以它留在主线程、到帧边界再建。
  bool defer_gpu_{false};
  /// 后台预建是否已结束（成功与否都置位，避免主线程无限等）。
  std::atomic<bool> gpu_ready_{false};
  /// 后台线程看到的“设备可用吗”（与 `gpu_ready_` 配对读）。
  std::atomic<bool> gpu_ok_{false};
  /// 是否已尝试过升级（无论成败都只试一次）。
  bool upgraded_{false};
  /// 启动动画期间置真：**暂停 GPU 换型**（否则启动卡画到一半画布就换了）。
  bool upgrade_paused_{false};
  std::thread gpu_worker_{};
  /// 是否已 `NIM_ADD`（决定下次是 ADD 还是 MODIFY）。
  bool tray_added_{false};
  /// 托盘点击累计（`take_tray_clicks` 取走后归零）。
  std::uint32_t tray_clicks_{0};
  /// 拖动/缩放期间"尺寸已变、需要重画"时由后端调用的钩子（见接口声明）。
  std::function<void()> repaint_{};
  /// 拖放重绘的重入保护（见 `repaint_for_resize`）。
  bool resizing_{false};
  /// 拖动重绘期间抑制抽消息（见 `repaint_for_resize` 的②）。
  bool suppress_pump_{false};
  /// 正处于"移动/缩放"模态循环（`WM_ENTERSIZEMOVE`..`WM_EXITSIZEMOVE`）。
  bool in_size_loop_{false};
  /// 客户区尺寸已变化、待 `framebuffer()` 重建（每帧至多一次的节流）。
  /// 最大化/还原不走拖动模态，靠它把重建从窗口过程挪到帧循环里。
  bool size_dirty_{false};
  /// 待重建的目标尺寸（`WM_SIZE` 里记下，`sync_buffers_to_client` 用）。
  int pending_width_{0};
  int pending_height_{0};
};

}  // namespace

auto win32_display_scale() noexcept -> float {
  // 先声明 DPI 感知：不声明的话本进程被虚拟化为 96 DPI，`GetDpiForSystem` 返回 96——
  // 系统实际 150% 缩放时无头会拿到 1.0，与窗口（1.5）再度分家。
  // 与 `create_window` 的内声明同一口径（弱加载语义：老系统上退回 Vista 版 API）。
  if (::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) == 0) {
    (void)::SetProcessDPIAware();
  }
  const UINT dpi = ::GetDpiForSystem();
  if (dpi > 0) return static_cast<float>(dpi) / 96.0f;
  if (HDC dc = ::GetDC(nullptr); dc != nullptr) {
    const int screen_dpi = ::GetDeviceCaps(dc, LOGPIXELSX);
    ::ReleaseDC(nullptr, dc);
    if (screen_dpi > 0) return static_cast<float>(screen_dpi) / 96.0f;
  }
  return 1.0f;
}

auto create_win32_backend() -> Result<std::unique_ptr<Backend>> {
  return std::unique_ptr<Backend>(std::make_unique<Win32Backend>());
}

}  // namespace st::shell

#endif  // defined(_WIN32)
