"""霜天 Python 绑定 —— 原生 FFI 声明层（ctypes）。

本文件只做一件事：**把 `st_c.h` 一比一声明出来**，不含任何惯用封装。
惯用封装在 `__init__.py`（App / Element / Ui），它只依赖这里的 `_lib`。

为什么分成两层：
  · 这一层可以从 `st_c.h` 自动生成（P7 的绑定生成器就要覆盖它）；
  · 那一层是手写的语言习惯（with 语句、异常、属性访问），生成不出来。
分层后，"ABI 变了"只需重新生成本文件，封装层不用动。
"""

from __future__ import annotations

import ctypes
import ctypes.util
import os
import platform
import sys
from ctypes import (
    POINTER,
    c_char_p,
    c_double,
    c_int,
    c_void_p,
)

# ── ABI 版本（与 st_c.h 的 st_abi_version() 同编码） ──────────────────────────
ABI_MAJOR = 1
ABI_MINOR = 0
ABI_PATCH = 0
ABI_VERSION = ABI_MAJOR * 10000 + ABI_MINOR * 100 + ABI_PATCH

# ── 错误码（数值必须与 st_c.h 的 enum 一致） ─────────────────────────────────
ST_OK = 0
ST_ERR_ARG = -1
ST_ERR_STATE = -2
ST_ERR_HANDLE = -3
ST_ERR_DEAD_HANDLE = -4
ST_ERR_OWNED = -5
ST_ERR_NOT_FOUND = -6
ST_ERR_BUFFER = -7
ST_ERR_JSON = -8
ST_ERR_INTERNAL = -9
ST_ERR_UNSUPPORTED = -10
ST_ERR_BUSY = -11


class AbiError(RuntimeError):
    """ABI 层失败（携带错误码与 C 侧原文）。"""

    def __init__(self, code: int, message: str, name: str = "") -> None:
        self.code = code
        self.raw_message = message
        self.name = name or f"code_{code}"
        super().__init__(f"{self.name}({code}): {message}" if message else f"{self.name}({code})")


def _candidate_paths() -> list[str]:
    """候选 DLL 路径：环境变量 → 包内 → 常见构建目录。

    为什么不只靠 `ctypes.util.find_library`：它在 Windows 上查不到我们自己的
    `st_c.dll`（那是随仓库构建的，不在系统库路径里）。显式候选表更可靠，
    而且**失败时能报出"我找过哪些地方"**——这是排查"装好了却加载不了"的关键。
    """
    names = {
        "Windows": "st_c.dll",
        "Darwin": "libst_c.dylib",
    }.get(platform.system(), "libst_c.so")

    here = os.path.dirname(os.path.abspath(__file__))
    candidates: list[str] = []

    # 1) 显式覆盖（CI / 部署最常用）
    for env in ("ST_C_LIBRARY", "SHUANGTIAN_C_LIBRARY"):
        if value := os.environ.get(env):
            candidates.append(value)

    # 2) 包内（pip 安装时 dll 随包分发）
    candidates.append(os.path.join(here, names))
    candidates.append(os.path.join(here, "..", names))

    # 3) 仓库构建产物（开发期最常用）
    #    bindings/python/shuangtian/_ffi.py → 仓库根
    repo = os.path.abspath(os.path.join(here, "..", "..", ".."))
    for profile in ("dev", "release", "debug", "quick"):
        candidates.append(os.path.join(repo, "build", profile, "bin", names))

    # 4) 交给系统（最后尝试）
    if found := ctypes.util.find_library("st_c"):
        candidates.append(found)

    return candidates


def _add_dll_directories(dll_path: str) -> None:
    """把 DLL 所在目录以及 MinGW 运行库目录加进搜索路径。

    Windows 上 `ctypes.CDLL` 用 LoadLibraryEx，它**不会**自动找到同目录的依赖。
    `os.add_dll_directory` 是 Python 3.8+ 的官方方式（比改 PATH 干净：
    后者是进程级全局状态，会影响后续所有加载）。
    """
    if not hasattr(os, "add_dll_directory"):
        return
    directory = os.path.dirname(os.path.abspath(dll_path))
    if directory and os.path.isdir(directory):
        os.add_dll_directory(directory)
    # MinGW 构建的 DLL 依赖 libstdc++-6.dll / libwinpthread-1.dll；
    # 开发机上它们在编译器目录里。生产部署应把它们随包分发，而不是依赖这里。
    for env in ("ST_MINGW_BIN", "MINGW_BIN"):
        if value := os.environ.get(env):
            if os.path.isdir(value):
                os.add_dll_directory(value)


def _load() -> ctypes.CDLL:
    tried: list[str] = []
    for candidate in _candidate_paths():
        if not candidate:
            continue
        tried.append(candidate)
        if not os.path.isfile(candidate):
            continue
        _add_dll_directories(candidate)
        try:
            return ctypes.CDLL(candidate)
        except OSError as error:  # 依赖缺失等
            tried[-1] = f"{candidate}  ({error})"

    raise ImportError(
        "找不到霜天 C ABI 库（st_c）。\n"
        "构建：st build st_c --profile=dev\n"
        "或用环境变量 ST_C_LIBRARY 指定完整路径。\n"
        "已尝试：\n  " + "\n  ".join(tried or ["(没有候选路径)"])
    )


_lib = _load()


# ══════════════════════════════════════════════════════════════════════════════
# 函数签名（与 st_c.h 逐条对应；顺序与头文件一致，便于人工核对）
# ══════════════════════════════════════════════════════════════════════════════
#
# ⚠ 每条都必须显式声明 argtypes/restype：
#   ctypes 默认把返回值当 c_int，而我们的句柄是 64 位指针——
#   在 64 位平台上不声明 restype 会被截断成 32 位，症状是"句柄看起来能创建，
#   一用就崩"。这是 ctypes 最常见、也最难查的坑。

P = c_void_p
S = c_char_p
I = c_int


def _sig(name: str, restype, argtypes) -> None:
    fn = getattr(_lib, name)
    fn.restype = restype
    fn.argtypes = argtypes


# ── 版本 ──
_sig("st_version", S, [])
_sig("st_abi_version", I, [])

# ── 错误 ──
# <st-abi:begin> 由 tools/gen_bindings.py --sync 生成，勿手改
_sig("st_last_error", S, [])
_sig("st_app_create", P, [S, S, S])
_sig("st_app_start", I, [P])
_sig("st_app_tick", I, [P])
_sig("st_app_destroy", None, [P])
_sig("st_build_xml", P, [P, S, S, I])
_sig("st_element_create", P, [P, S, S])
_sig("st_element_find", P, [P, S])
_sig("st_set_root", I, [P, P])
_sig("st_element_add_child", I, [P, P])
_sig("st_element_release", I, [P])
_sig("st_version", S, [])
_sig("st_abi_version", I, [])
_sig("st_clear_error", None, [])
_sig("st_error_name", S, [I])
_sig("st_app_should_quit", I, [P])
_sig("st_app_request_quit", None, [P])
_sig("st_app_frames", I, [P])
_sig("st_app_metrics", I, [P, S, I])
_sig("st_app_control_port", I, [P])
_sig("st_app_headless", I, [P])
_sig("st_build_xml_file", P, [P, S, S, I])
_sig("st_element_remove_child", I, [P, P])
_sig("st_element_get", I, [P, S, I])
_sig("st_element_set", I, [P, S, S, I, S, I])
_sig("st_element_invoke", I, [P, S, S])
_sig("st_element_invoke_handled", I, [P, S, S])
_sig("st_element_find_all", I, [P, S, I])
_sig("st_element_text", I, [P, S, I])
_sig("st_element_property_names", I, [P, S, I])
_sig("st_element_property_schema", I, [P, S, I])
_sig("st_element_is_alive", I, [P])
_sig("st_element_type", I, [P, S, I])
_sig("st_element_set_id", I, [P, S])
_sig("st_element_get_id", I, [P, S, I])
_sig("st_component_list", I, [S, I])
_sig("st_component_properties", I, [S, S, I])
_sig("st_component_schema", I, [S, S, I])
_sig("st_events_poll", I, [P, S, I])
_sig("st_events_subscribe", I, [P, S])
_sig("st_element_on", I, [P, S, S])
_sig("st_element_off", I, [P, S])
_sig("st_theme_get", I, [P, S, I])
_sig("st_theme_set", I, [P, S])
_sig("st_theme_mode", I, [P, S])
_sig("st_capture", I, [P, S, S, I])
_sig("st_capture_region", I, [P, I, I, I, I, S, I])
_sig("st_capture_hash", I, [P, S, S, I])
_sig("st_script_eval", I, [P, S, S, I])
_sig("st_script_call", I, [P, S, S, S, I])
_sig("st_script_state", I, [P, S, I])
_sig("st_script_set_state", I, [P, S])
_sig("st_script_pump", I, [P])
_sig("st_app_set_callback", I, [P, S, P, P])
_sig("st_script_expose_supported", I, [])
_sig("st_app_remove_callback", I, [P, S])
_sig("st_app_callbacks_list", I, [P, S, I])
_sig("st_app_in_callback", I, [P])
_sig("st_canvas_set_commands", I, [P, S])
_sig("st_canvas_get_commands", I, [P, S, I])
_sig("st_canvas_invalidate", I, [P])
_sig("st_canvas_diagnostics", I, [P, S, I])
_sig("st_canvas_painted_count", I, [P])
_sig("st_shortcut_register", I, [P, S, I, S])
_sig("st_shortcut_unregister", I, [P, S, I])
_sig("st_shortcut_list", I, [P, S, I])
_sig("st_shortcut_simulate", I, [P, S, I])
_sig("st_app_device_scale_x100", I, [P])
_sig("st_app_set_device_scale_x100", I, [P, I])
_sig("st_app_buffer_scale_x100", I, [P])
_sig("st_app_viewport", I, [P, S, I])
_sig("st_app_work_area", I, [P, S, I])
_sig("st_element_focus", I, [P])
_sig("st_element_is_focused", I, [P])
_sig("st_element_is_focusable", I, [P])
_sig("st_app_focused_id", I, [P, S, I])
_sig("st_app_hit_test", I, [P, I, I, S, I])
_sig("st_element_bounds", I, [P, S, I])
_sig("st_element_cursor_at", I, [P, I, I, S, I])
_sig("st_element_semantics", I, [P, S, I])
_sig("st_element_set_semantics_text", I, [P, S])
_sig("st_app_semantics_tree", I, [P, S, I])
_sig("st_webview_supported", I, [P])
_sig("st_webview_unsupported_reason", I, [P, S, I])
_sig("st_webview_create", I, [P, S])
_sig("st_webview_destroy", I, [P])
_sig("st_webview_navigate", I, [P, S])
_sig("st_webview_load_html", I, [P, S])
_sig("st_webview_execute_script", I, [P, S])
_sig("st_webview_post_message", I, [P, S])
_sig("st_webview_reload", I, [P])
_sig("st_webview_stop", I, [P])
_sig("st_webview_go_back", I, [P])
_sig("st_webview_go_forward", I, [P])
_sig("st_webview_set_zoom", I, [P, I])
_sig("st_webview_state", I, [P, S, I])
_sig("st_window_create", I, [P, S, S, I])
_sig("st_window_count", I, [P])
_sig("st_window_list", I, [P, S, I])
_sig("st_window_destroy", I, [P, S])
_sig("st_window_set_root", I, [P, S, P])
_sig("st_window_find", I, [P, S, S])
_sig("st_window_find_ptr", P, [P, S, S])
_sig("st_window_build_xml", I, [P, S, S, S, I])
_sig("st_window_show", I, [P, S])
_sig("st_window_hide", I, [P, S])
_sig("st_window_set_title", I, [P, S, S])
_sig("st_window_set_bounds", I, [P, S, I, I, I, I])
_sig("st_window_state", I, [P, S, S, I])
_sig("st_window_capture", I, [P, S, S, S, I])
_sig("st_window_close_requested", I, [P, S])
_sig("st_window_focused", I, [P, S, I])
# <st-abi:end>





def callback_type():
    """宿主回调的 ctypes 类型：`const char* (const char*, const char*, void*)`。

    为何要封装成函数而不直接算模块级常量：`CFUNCTYPE` 的构造依赖 ctypes 的
    内部初始化顺序，而本模块顶部已经调过 `ctypes.CDLL`——延迟到首次使用时
    构造更安全，也让“不用回调的人”不承担任何构造开销。
    """
    return ctypes.CFUNCTYPE(ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_void_p)


# ══════════════════════════════════════════════════════════════════════════════
# 低层辅助
# ══════════════════════════════════════════════════════════════════════════════

_INITIAL_BUFFER = 4096


def last_error() -> str:
    return (_lib.st_last_error() or b"").decode("utf-8", "replace")


def error_name(code: int) -> str:
    return (_lib.st_error_name(code) or b"").decode("utf-8", "replace")


def raise_last_error(code: int) -> None:
    """把返回码翻译成 Python 异常。

    ⚠ 只在 code < 0 时调用。`ST_ERR_NOT_FOUND` 这类在查询场景是正常的，
    由调用方自己决定是否当错误（见 `Element.find` 返回 None）。
    """
    raise AbiError(code, last_error(), error_name(code))


def check(code: int, context: str = "") -> int:
    """返回码断言：负数即抛异常。"""
    if code < 0:
        if context:
            raise AbiError(code, f"{context}: {last_error()}", error_name(code))
        raise_last_error(code)
    return code


def read_string(fn, *args) -> str:
    """按 ABI 的两段式缓冲约定读一个字符串。

    契约（st_c.h 文件头）：返回**所需长度**；cap 不足时数据被截断但长度是真的。
    所以先用一个小缓冲试探，长度不够再按需重开——这正是契约要求调用方做的事。
    """
    needed = fn(*args, None, 0)
    if needed < 0:
        raise_last_error(needed)
    if needed == 0:
        return ""
    buffer = ctypes.create_string_buffer(needed + 1)
    written = fn(*args, buffer, needed + 1)
    if written < 0:
        raise_last_error(written)
    return buffer.value.decode("utf-8", "replace")


def read_string_with_arg(fn, arg1, arg2) -> str:
    """读 `fn(arg1, arg2, out, cap)` 形态的字符串。

    为何单独一个：`read_string` 把可变参数放在缓冲之前（`fn(*args, buf, cap)`），
    只适用于「输出缓冲在末尾」的签名。而 `st_window_state(app, id, out, cap)`
    的 id 夹在中间，套不进去——早先直接套用会得到
    `ctypes.ArgumentError: wrong type`（实测踩到）。
    """
    needed = fn(arg1, arg2, None, 0)
    if needed < 0:
        raise_last_error(needed)
    if needed == 0:
        return ""
    buffer = ctypes.create_string_buffer(needed + 1)
    written = fn(arg1, arg2, buffer, needed + 1)
    if written < 0:
        raise_last_error(written)
    return buffer.value.decode("utf-8", "replace")


def read_string_2(fn, handle, props_utf8: bytes) -> dict:
    """`st_element_set` 专用的双出参读法。

    ⚠ 它与 `read_string` 的约定**不同**（实测才发现的）:
      · `read_string` 类函数返回**所需长度**，可先传 NULL 试探；
      · `st_element_set` 返回的是**状态码**（0=成功），两个出参是纯粹的输出缓冲。
    所以不能"先探头再读"——直接给一个足够大的固定缓冲即可。
    牺牲了精确尺寸，换来一次调用；对属性下发这个频率完全值得。
    """
    changed_capacity = 8192
    rejected_capacity = 8192
    changed_buf = ctypes.create_string_buffer(changed_capacity)
    rejected_buf = ctypes.create_string_buffer(rejected_capacity)
    code = fn(
        handle, props_utf8,
        changed_buf, changed_capacity,
        rejected_buf, rejected_capacity,
    )
    if code < 0:
        raise_last_error(code)

    import json

    changed_raw = changed_buf.value.decode("utf-8", "replace")
    rejected_raw = rejected_buf.value.decode("utf-8", "replace")
    return {
        "changed": json.loads(changed_raw) if changed_raw else [],
        "rejected": json.loads(rejected_raw) if rejected_raw else [],
    }


def check_abi() -> None:
    """启动校验：主版本不同就拒绝工作。

    为什么必须有：ABI 一旦不兼容（比如 C 侧改了函数签名而 Python 侧没更新），
    症状是**随机崩溃或静默错值**，而不是一句明确的报错。这一条把
    "版本对不上"变成启动期的确定失败。
    """
    actual = _lib.st_abi_version()
    if actual // 10000 != ABI_MAJOR:
        raise AbiError(
            ST_ERR_UNSUPPORTED,
            f"ABI 主版本不匹配：Python 绑定要 {ABI_VERSION}，库是 {actual}",
            "abi_mismatch",
        )


check_abi()

__all__ = [
    "ABI_VERSION",
    "AbiError",
    "ST_OK",
    "ST_ERR_ARG",
    "ST_ERR_STATE",
    "ST_ERR_HANDLE",
    "ST_ERR_DEAD_HANDLE",
    "ST_ERR_OWNED",
    "ST_ERR_NOT_FOUND",
    "ST_ERR_BUFFER",
    "ST_ERR_JSON",
    "ST_ERR_INTERNAL",
    "ST_ERR_UNSUPPORTED",
    "ST_ERR_BUSY",
    "check",
    "check_abi",
    "error_name",
    "last_error",
    "raise_last_error",
    "read_string",
    "read_string_2",
    "_lib",
]
