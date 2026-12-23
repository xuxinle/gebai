// 霜天 C# 绑定 —— 原生 FFI 声明（DllImport）
//
// ## 为什么这个文件叫 "Native"
//
// 本文件只做一件事：把 st_c.h 一比一声明出来。不含任何惯用封装。
// 分层理由与 Python 绑定相同（那一层可自动生成，这一层不行）：
//   · Native.cs    ← 可从 st_c.h 生成（P7）
//   · App.cs 等    ← 手写的语言习惯（IDisposable / 属性 / 异常）
//
// ## C# 5 兼容（这是本文件的硬约束）
//
// 本机只有 .NET Framework 4.8 的 csc.exe，它**只支持到 C# 5**（编译器自己说的）。
// 所以本文件刻意避开：
//   · 字符串插值 `$"{x}"`        → 用 string.Format / 拼接
//   · 表达式体成员 `=> expr`      → 用 { return ...; }
//   · nameof(...)                 → 写字面量
//   · null 条件运算符 `?.`        → 显式判空
//   · 元组、局部函数、switch 表达式、record、init-only → 全部不用
// 这不是保守，是**实测**:上一轮把 $"" 写进代码里，csc 直接报 CS1056。
// （同一份代码交给 PowerShell 7 的 Roslyn 就没事——但绑定不能只支持新宿主。）

using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

namespace Shuangtian
{
    /// <summary>ABI 错误码（数值必须与 st_c.h 的 enum 一致）。</summary>
    public static class StError
    {
        public const int Ok = 0;
        public const int Arg = -1;
        public const int State = -2;
        public const int Handle = -3;
        public const int DeadHandle = -4;
        public const int Owned = -5;
        public const int NotFound = -6;
        public const int Buffer = -7;
        public const int Json = -8;
        public const int Internal = -9;
        public const int Unsupported = -10;
        public const int Busy = -11;
    }

    /// <summary>ABI 层失败（携带错误码与 C 侧原文）。</summary>
    public class StException : Exception
    {
        public int Code { get; private set; }
        public string StName { get; private set; }

        public StException(int code, string message, string name)
            : base(string.Format("{0}({1}): {2}", name, code, message))
        {
            Code = code;
            StName = name;
        }

        /// <summary>某个错误码是否应当被视为"正常结果"（如查询未命中）。</summary>
        public bool Is(int code) { return Code == code; }
    }

    /// <summary>
    /// 原生 FFI 声明层。
    ///
    /// ⚠ 每条 DllImport 都必须显式给 CallingConvention —— C 侧是 cdecl，
    /// 而 DllImport 的默认是 Winapi（= StdCall）。在 x64 上两者恰好一致所以
    /// 不写也能跑，但**在 x86 上会直接栈损坏**。显式声明是唯一稳的做法。
    /// </summary>
    internal static class Native
    {
        internal const string Dll = "st_c.dll";

        // ── 版本 ──
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern IntPtr st_version();
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_abi_version();

        // ── 错误 ──
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern IntPtr st_last_error();
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern void st_clear_error();
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern IntPtr st_error_name(int code);

        // ── 应用 ──
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern IntPtr st_app_create(
            [MarshalAs(UnmanagedType.LPUTF8Str)] string name,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string version,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string optionsJson);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_app_start(IntPtr app);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_app_tick(IntPtr app);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_app_should_quit(IntPtr app);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern void st_app_request_quit(IntPtr app);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern void st_app_destroy(IntPtr app);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_app_frames(IntPtr app);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_app_metrics(IntPtr app, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_app_control_port(IntPtr app);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_app_headless(IntPtr app);

        // ── 构建 ──
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern IntPtr st_build_xml(
            IntPtr app,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string xml,
            byte[] report, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern IntPtr st_build_xml_file(
            IntPtr app,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string path,
            byte[] report, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_set_root(IntPtr app, IntPtr element);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern IntPtr st_element_create(
            IntPtr app,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string typeName,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string propsJson);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_add_child(IntPtr parent, IntPtr child);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_remove_child(IntPtr parent, IntPtr child);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_release(IntPtr element);

        // ── 元素 ──
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_get(IntPtr element, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_set(
            IntPtr element,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string propsJson,
            byte[] changed, int capChanged,
            byte[] rejected, int capRejected);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_invoke(
            IntPtr element,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string action,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string argument);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_invoke_handled(
            IntPtr element,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string action,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string argument,
            out int handled);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern IntPtr st_element_find(
            IntPtr app,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string selector);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_find_all(
            IntPtr app,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string selector,
            IntPtr[] output, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_text(IntPtr element, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_property_names(IntPtr element, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_property_schema(IntPtr element, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_is_alive(IntPtr element);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_type(IntPtr element, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_set_id(
            IntPtr element, [MarshalAs(UnmanagedType.LPUTF8Str)] string id);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_get_id(IntPtr element, byte[] buffer, int cap);

        // ── 自省 ──
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_component_list(byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_component_properties(
            [MarshalAs(UnmanagedType.LPUTF8Str)] string typeName, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_component_schema(
            [MarshalAs(UnmanagedType.LPUTF8Str)] string typeName, byte[] buffer, int cap);

        // ── 事件 ──
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_events_poll(IntPtr app, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_events_subscribe(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string kindsJson);

        // ── 主题与截图 ──
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_theme_get(IntPtr app, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_theme_set(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string patchJson);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_theme_mode(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string mode);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_capture(
            IntPtr app,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string argsJson,
            byte[] outPath, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_capture_region(
            IntPtr app, int x, int y, int width, int height, byte[] outPath, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_capture_hash(
            IntPtr app,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string argsJson,
            byte[] outHash, int cap);

        // ── 脚本 ──
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_script_eval(
            IntPtr app,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string code,
            byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_script_call(
            IntPtr app,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string function,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string argsJson,
            byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_script_state(IntPtr app, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_script_set_state(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string patchJson);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_script_pump(IntPtr app);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_script_expose_supported();

        // ── 跨语言回调 ──
        //
        // 函数指针用同签名的 delegate。用 UnmanagedFunctionPointer(Cdecl)
        // 而不是默认 Winapi：x86 上两者不同，漏写会直接栈损坏。
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate IntPtr CallbackFn(
            IntPtr name, IntPtr argsJson, IntPtr user);

        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_app_set_callback(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string name,
            CallbackFn fn, IntPtr user);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_app_remove_callback(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string name);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_app_callbacks_list(IntPtr app, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_app_in_callback(IntPtr app);
        // ── 自定义绘制（Canvas） ──
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_canvas_set_commands(
            IntPtr element, [MarshalAs(UnmanagedType.LPUTF8Str)] string commandsJson);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_canvas_get_commands(IntPtr element, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_canvas_invalidate(IntPtr element);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_canvas_diagnostics(IntPtr element, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_canvas_painted_count(IntPtr element);
        // ── 底层控制面 ──
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_shortcut_register(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string key, int mods,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string name);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_shortcut_unregister(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string key, int mods);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_shortcut_list(IntPtr app, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_shortcut_simulate(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string key, int mods);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_app_device_scale_x100(IntPtr app);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_app_set_device_scale_x100(IntPtr app, int scale);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_app_buffer_scale_x100(IntPtr app);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_app_viewport(IntPtr app, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_app_work_area(IntPtr app, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_focus(IntPtr element);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_is_focused(IntPtr element);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_is_focusable(IntPtr element);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_app_focused_id(IntPtr app, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_app_hit_test(
            IntPtr app, int x, int y, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_bounds(IntPtr element, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_cursor_at(
            IntPtr element, int x, int y, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_semantics(IntPtr element, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_element_set_semantics_text(
            IntPtr element, [MarshalAs(UnmanagedType.LPUTF8Str)] string text);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_app_semantics_tree(IntPtr app, byte[] buffer, int cap);

        // ── WebView ──
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_webview_supported(IntPtr app);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_webview_unsupported_reason(IntPtr app, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_webview_create(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string boundsJson);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_webview_destroy(IntPtr app);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_webview_navigate(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string url);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_webview_load_html(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string html);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_webview_execute_script(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string script);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_webview_post_message(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string text);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_webview_reload(IntPtr app);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_webview_stop(IntPtr app);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_webview_go_back(IntPtr app);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_webview_go_forward(IntPtr app);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_webview_set_zoom(IntPtr app, int zoomX100);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_webview_state(IntPtr app, byte[] buffer, int cap);
        // ── 多窗口 ──
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_window_count(IntPtr app);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_window_list(IntPtr app, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_window_create(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string optionsJson,
            byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_window_destroy(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string windowId);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_window_set_root(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string windowId, IntPtr root);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_window_find(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string windowId,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string selector, IntPtr[] outHandle);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern IntPtr st_window_find_ptr(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string windowId,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string selector);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_window_build_xml(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string windowId,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string xml, byte[] report, int reportCap,
            IntPtr[] outHandle);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_window_show(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string windowId);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_window_hide(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string windowId);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_window_set_title(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string windowId,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string title);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_window_set_bounds(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string windowId,
            int x, int y, int width, int height);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_window_state(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string windowId,
            byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_window_capture(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string windowId,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string argsJson, byte[] buffer, int cap);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_window_close_requested(
            IntPtr app, [MarshalAs(UnmanagedType.LPUTF8Str)] string windowId);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int st_window_focused(IntPtr app, byte[] buffer, int cap);




        // ── 辅助 ──
        internal static string Utf8(IntPtr pointer)
        {
            if (pointer == IntPtr.Zero) return string.Empty;
            int length = 0;
            // 手写字节长度：Marshal.PtrToStringUTF8 在 .NET Framework 4.6 才有，
            // 而本绑定要照顾更老的运行时（4.0 也能跑）。
            while (Marshal.ReadByte(pointer, length) != 0) length++;
            byte[] bytes = new byte[length];
            Marshal.Copy(pointer, bytes, 0, length);
            return Encoding.UTF8.GetString(bytes);
        }

        internal static string LastError()
        {
            return Utf8(st_last_error());
        }

        internal static void Check(int code, string context)
        {
            if (code < 0)
            {
                string name = Utf8(st_error_name(code));
                string message = LastError();
                throw new StException(
                    code,
                    context == null ? message : context + ": " + message,
                    name);
            }
        }

        /// <summary>
        /// 两段式缓冲读取：先问长度、再按需开缓冲。
        /// 这是 st_c.h 约定的用法（返回所需长度，cap 不足时也返回真长度）。
        /// </summary>
        internal static string ReadString(ReadFn fn)
        {
            int needed = fn(null, 0);
            if (needed < 0)
            {
                Check(needed, "read");
                return string.Empty;   // 不可达
            }
            if (needed == 0) return string.Empty;
            byte[] buffer = new byte[needed + 1];
            int written = fn(buffer, buffer.Length);
            if (written < 0)
            {
                Check(written, "read");
                return string.Empty;
            }
            // 缓冲里是 UTF-8 + NUL；按实际长度解码
            int length = 0;
            while (length < buffer.Length && buffer[length] != 0) length++;
            return Encoding.UTF8.GetString(buffer, 0, length);
        }

        internal delegate int ReadFn(byte[] buffer, int cap);

        // 带一个前置参数的版本（绝大多数读函数都需要 handle/type_name）
        internal delegate int ReadFn1(IntPtr arg, byte[] buffer, int cap);
        internal delegate int ReadFnS(string arg, byte[] buffer, int cap);
        internal delegate int ReadFn2(IntPtr a, string b, byte[] buffer, int cap);

        internal static string ReadString1(IntPtr arg, ReadFn1 fn)
        {
            int needed = fn(arg, null, 0);
            if (needed < 0) { Check(needed, "read"); return string.Empty; }
            if (needed == 0) return string.Empty;
            byte[] buffer = new byte[needed + 1];
            int written = fn(arg, buffer, buffer.Length);
            if (written < 0) { Check(written, "read"); return string.Empty; }
            int length = 0;
            while (length < buffer.Length && buffer[length] != 0) length++;
            return Encoding.UTF8.GetString(buffer, 0, length);
        }

        internal static string ReadStringS(string arg, ReadFnS fn)
        {
            int needed = fn(arg, null, 0);
            if (needed < 0) { Check(needed, "read"); return string.Empty; }
            if (needed == 0) return string.Empty;
            byte[] buffer = new byte[needed + 1];
            int written = fn(arg, buffer, buffer.Length);
            if (written < 0) { Check(written, "read"); return string.Empty; }
            int length = 0;
            while (length < buffer.Length && buffer[length] != 0) length++;
            return Encoding.UTF8.GetString(buffer, 0, length);
        }

        internal static string ReadString2(IntPtr a, string b, ReadFn2 fn)
        {
            int needed = fn(a, b, null, 0);
            if (needed < 0) { Check(needed, "read"); return string.Empty; }
            if (needed == 0) return string.Empty;
            byte[] buffer = new byte[needed + 1];
            int written = fn(a, b, buffer, buffer.Length);
            if (written < 0) { Check(written, "read"); return string.Empty; }
            int length = 0;
            while (length < buffer.Length && buffer[length] != 0) length++;
            return Encoding.UTF8.GetString(buffer, 0, length);
        }

        /// <summary>
        /// 解析一个 JSON 字符串数组（只处理 string[] 这一种形状）。
        ///
        /// 为何不引 JSON 库：绑定层不该强制调用方接受一个 JSON 依赖。
        /// 复杂结构一律以 JSON 原文返回，由调用方自己选库——不替用户选。
        /// </summary>
        internal static string[] ParseStringArray(string json)
        {
            List<string> result = new List<string>();
            if (string.IsNullOrEmpty(json)) return result.ToArray();
            int i = json.IndexOf('[');
            if (i < 0) return result.ToArray();
            i++;
            int n = json.Length;
            while (i < n)
            {
                while (i < n && json[i] != '"' && json[i] != ']') i++;
                if (i >= n || json[i] == ']') break;
                i++;
                StringBuilder sb = new StringBuilder();
                while (i < n && json[i] != '"')
                {
                    char c = json[i];
                    if (c == '\\' && i + 1 < n)
                    {
                        i++;
                        char escape = json[i];
                        switch (escape)
                        {
                            case 'n': sb.Append('\n'); break;
                            case 'r': sb.Append('\r'); break;
                            case 't': sb.Append('\t'); break;
                            case '"': sb.Append('"'); break;
                            case '\\': sb.Append('\\'); break;
                            default: sb.Append(escape); break;
                        }
                    }
                    else
                    {
                        sb.Append(c);
                    }
                    i++;
                }
                i++;
                result.Add(sb.ToString());
            }
            return result.ToArray();
        }

        // ── st_capture_region(app, x, y, w, h, out, cap) 的专用重载 ──
        internal delegate int CaptureRegionFn(IntPtr app, int x, int y, int w, int h,
                                              byte[] buffer, int cap);

        internal static string ReadString(IntPtr app, int x, int y, int w, int h, CaptureRegionFn fn)
        {
            int needed = fn(app, x, y, w, h, null, 0);
            if (needed < 0) { Check(needed, "capture_region"); return string.Empty; }
            if (needed == 0) return string.Empty;
            byte[] buffer = new byte[needed + 1];
            int written = fn(app, x, y, w, h, buffer, buffer.Length);
            if (written < 0) { Check(written, "capture_region"); return string.Empty; }
            int length = 0;
            while (length < buffer.Length && buffer[length] != 0) length++;
            return Encoding.UTF8.GetString(buffer, 0, length);
        }
    }
}
