use std::ffi::c_void;
use std::os::raw::c_char;

#[repr(C)]
pub struct st_app_t {
    _private: [u8; 0],
}
#[repr(C)]
pub struct st_element_t {
    _private: [u8; 0],
}

pub type st_app = *mut st_app_t;
pub type st_element = *mut st_element_t;

pub const ST_OK: i32 = 0;
pub const ST_ERR_ARG: i32 = -1;
pub const ST_ERR_STATE: i32 = -2;
pub const ST_ERR_HANDLE: i32 = -3;
pub const ST_ERR_DEAD_HANDLE: i32 = -4;
pub const ST_ERR_OWNED: i32 = -5;
pub const ST_ERR_NOT_FOUND: i32 = -6;
pub const ST_ERR_BUFFER: i32 = -7;
pub const ST_ERR_JSON: i32 = -8;
pub const ST_ERR_INTERNAL: i32 = -9;
pub const ST_ERR_UNSUPPORTED: i32 = -10;
pub const ST_ERR_BUSY: i32 = -11;

#[link(name = "st_c")]
extern "C" {
    pub fn st_version() -> *const c_char;
    pub fn st_abi_version() -> i32;
    pub fn st_last_error() -> *const c_char;
    pub fn st_clear_error();
    pub fn st_error_name(code: i32) -> *const c_char;

    pub fn st_app_create(name: *const c_char, version: *const c_char, options_json: *const c_char) -> st_app;
    pub fn st_app_start(app: st_app) -> i32;
    pub fn st_app_tick(app: st_app) -> i32;
    pub fn st_app_should_quit(app: st_app) -> i32;
    pub fn st_app_request_quit(app: st_app);
    pub fn st_app_destroy(app: st_app);
    pub fn st_app_frames(app: st_app) -> i32;
    pub fn st_app_metrics(app: st_app, out: *mut c_char, cap: i32) -> i32;
    pub fn st_app_control_port(app: st_app) -> i32;
    pub fn st_app_headless(app: st_app) -> i32;

    pub fn st_build_xml(app: st_app, xml: *const c_char, report: *mut c_char, cap: i32) -> st_element;
    pub fn st_build_xml_file(app: st_app, path: *const c_char, report: *mut c_char, cap: i32) -> st_element;
    pub fn st_set_root(app: st_app, root: st_element) -> i32;
    pub fn st_element_create(app: st_app, type_name: *const c_char, props_json: *const c_char) -> st_element;
    pub fn st_element_add_child(parent: st_element, child: st_element) -> i32;
    pub fn st_element_remove_child(parent: st_element, child: st_element) -> i32;
    pub fn st_element_release(element: st_element) -> i32;

    pub fn st_element_get(element: st_element, out: *mut c_char, cap: i32) -> i32;
    pub fn st_element_set(element: st_element, props_json: *const c_char, changed: *mut c_char, cap_changed: i32, rejected: *mut c_char, cap_rejected: i32) -> i32;
    pub fn st_element_invoke(element: st_element, action: *const c_char, argument: *const c_char) -> i32;
    pub fn st_element_invoke_handled(element: st_element, action: *const c_char, argument: *const c_char, handled: *mut i32) -> i32;
    pub fn st_element_find(app: st_app, selector: *const c_char) -> st_element;
    pub fn st_element_find_all(app: st_app, selector: *const c_char, out: *mut st_element, cap: i32) -> i32;
    pub fn st_element_text(element: st_element, out: *mut c_char, cap: i32) -> i32;
    pub fn st_element_property_names(element: st_element, out: *mut c_char, cap: i32) -> i32;
    pub fn st_element_property_schema(element: st_element, out: *mut c_char, cap: i32) -> i32;
    pub fn st_element_is_alive(element: st_element) -> i32;
    pub fn st_element_type(element: st_element, out: *mut c_char, cap: i32) -> i32;
    pub fn st_element_set_id(element: st_element, id: *const c_char) -> i32;
    pub fn st_element_get_id(element: st_element, out: *mut c_char, cap: i32) -> i32;

    pub fn st_component_list(out: *mut c_char, cap: i32) -> i32;
    pub fn st_component_properties(type_name: *const c_char, out: *mut c_char, cap: i32) -> i32;
    pub fn st_component_schema(type_name: *const c_char, out: *mut c_char, cap: i32) -> i32;

    pub fn st_events_poll(app: st_app, out: *mut c_char, cap: i32) -> i32;
    pub fn st_events_subscribe(app: st_app, kinds_json: *const c_char) -> i32;

    pub fn st_theme_get(app: st_app, out: *mut c_char, cap: i32) -> i32;
    pub fn st_theme_set(app: st_app, patch_json: *const c_char) -> i32;
    pub fn st_theme_mode(app: st_app, mode: *const c_char) -> i32;
    pub fn st_capture(app: st_app, args_json: *const c_char, out_path: *mut c_char, cap: i32) -> i32;
    pub fn st_capture_region(app: st_app, x: i32, y: i32, width: i32, height: i32, out_path: *mut c_char, cap: i32) -> i32;
    pub fn st_capture_hash(app: st_app, args_json: *const c_char, out: *mut c_char, cap: i32) -> i32;

    pub fn st_script_eval(app: st_app, code: *const c_char, out: *mut c_char, cap: i32) -> i32;
    pub fn st_script_call(app: st_app, function: *const c_char, args_json: *const c_char, out: *mut c_char, cap: i32) -> i32;
    pub fn st_script_state(app: st_app, out: *mut c_char, cap: i32) -> i32;
    pub fn st_script_set_state(app: st_app, patch_json: *const c_char) -> i32;
    pub fn st_script_pump(app: st_app) -> i32;
    pub fn st_script_expose_supported() -> i32;

    // ── 跨语言回调 ──
    pub fn st_app_set_callback(
        app: st_app,
        name: *const c_char,
        callback: Option<CallbackFn>,
        user: *mut c_void,
    ) -> i32;
    pub fn st_app_remove_callback(app: st_app, name: *const c_char) -> i32;
    pub fn st_app_callbacks_list(app: st_app, out: *mut c_char, cap: i32) -> i32;
    pub fn st_app_in_callback(app: st_app) -> i32;

    // ── 自定义绘制（Canvas） ──
    pub fn st_canvas_set_commands(element: st_element, commands_json: *const c_char) -> i32;
    pub fn st_canvas_get_commands(element: st_element, out: *mut c_char, cap: i32) -> i32;
    pub fn st_canvas_invalidate(element: st_element) -> i32;
    pub fn st_canvas_diagnostics(element: st_element, out: *mut c_char, cap: i32) -> i32;
    pub fn st_canvas_painted_count(element: st_element) -> i32;

    // ── 底层控制面 ──
    pub fn st_shortcut_register(app: st_app, key: *const c_char, mods: i32,
                                name: *const c_char) -> i32;
    pub fn st_shortcut_unregister(app: st_app, key: *const c_char, mods: i32) -> i32;
    pub fn st_shortcut_list(app: st_app, out: *mut c_char, cap: i32) -> i32;
    pub fn st_shortcut_simulate(app: st_app, key: *const c_char, mods: i32) -> i32;
    pub fn st_app_device_scale_x100(app: st_app) -> i32;
    pub fn st_app_set_device_scale_x100(app: st_app, scale: i32) -> i32;
    pub fn st_app_buffer_scale_x100(app: st_app) -> i32;
    pub fn st_app_viewport(app: st_app, out: *mut c_char, cap: i32) -> i32;
    pub fn st_app_work_area(app: st_app, out: *mut c_char, cap: i32) -> i32;
    pub fn st_element_focus(element: st_element) -> i32;
    pub fn st_element_is_focused(element: st_element) -> i32;
    pub fn st_element_is_focusable(element: st_element) -> i32;
    pub fn st_app_focused_id(app: st_app, out: *mut c_char, cap: i32) -> i32;
    pub fn st_app_hit_test(app: st_app, x: i32, y: i32, out: *mut c_char, cap: i32) -> i32;
    pub fn st_element_bounds(element: st_element, out: *mut c_char, cap: i32) -> i32;
    pub fn st_element_cursor_at(element: st_element, x: i32, y: i32,
                                out: *mut c_char, cap: i32) -> i32;
    pub fn st_element_semantics(element: st_element, out: *mut c_char, cap: i32) -> i32;
    pub fn st_element_set_semantics_text(element: st_element, text: *const c_char) -> i32;
    pub fn st_app_semantics_tree(app: st_app, out: *mut c_char, cap: i32) -> i32;

    // ── WebView ──
    pub fn st_webview_supported(app: st_app) -> i32;
    pub fn st_webview_unsupported_reason(app: st_app, out: *mut c_char, cap: i32) -> i32;
    pub fn st_webview_create(app: st_app, bounds_json: *const c_char) -> i32;
    pub fn st_webview_destroy(app: st_app) -> i32;
    pub fn st_webview_navigate(app: st_app, url: *const c_char) -> i32;
    pub fn st_webview_load_html(app: st_app, html: *const c_char) -> i32;
    pub fn st_webview_execute_script(app: st_app, script: *const c_char) -> i32;
    pub fn st_webview_post_message(app: st_app, text: *const c_char) -> i32;
    pub fn st_webview_reload(app: st_app) -> i32;
    pub fn st_webview_stop(app: st_app) -> i32;
    pub fn st_webview_go_back(app: st_app) -> i32;
    pub fn st_webview_go_forward(app: st_app) -> i32;
    pub fn st_webview_set_zoom(app: st_app, zoom_x100: i32) -> i32;
    pub fn st_webview_state(app: st_app, out: *mut c_char, cap: i32) -> i32;

    // ── 多窗口 ──
    pub fn st_window_count(app: st_app) -> i32;
    pub fn st_window_list(app: st_app, out: *mut c_char, cap: i32) -> i32;
    pub fn st_window_create(app: st_app, options_json: *const c_char,
                            out: *mut c_char, cap: i32) -> i32;
    pub fn st_window_destroy(app: st_app, window_id: *const c_char) -> i32;
    pub fn st_window_set_root(app: st_app, window_id: *const c_char,
                              root: st_element) -> i32;
    pub fn st_window_find(app: st_app, window_id: *const c_char, selector: *const c_char,
                          out: *mut st_element) -> i32;
    pub fn st_window_find_ptr(app: st_app, window_id: *const c_char,
                              selector: *const c_char) -> st_element;
    pub fn st_window_build_xml(app: st_app, window_id: *const c_char, xml: *const c_char,
                               report: *mut c_char, report_cap: i32,
                               out: *mut st_element) -> i32;
    pub fn st_window_show(app: st_app, window_id: *const c_char) -> i32;
    pub fn st_window_hide(app: st_app, window_id: *const c_char) -> i32;
    pub fn st_window_set_title(app: st_app, window_id: *const c_char,
                               title: *const c_char) -> i32;
    pub fn st_window_set_bounds(app: st_app, window_id: *const c_char,
                                x: i32, y: i32, width: i32, height: i32) -> i32;
    pub fn st_window_state(app: st_app, window_id: *const c_char,
                           out: *mut c_char, cap: i32) -> i32;
    pub fn st_window_capture(app: st_app, window_id: *const c_char, args_json: *const c_char,
                             out: *mut c_char, cap: i32) -> i32;
    pub fn st_window_close_requested(app: st_app, window_id: *const c_char) -> i32;
    pub fn st_window_focused(app: st_app, out: *mut c_char, cap: i32) -> i32;



}

/// 宿主回调的 C 签名。
///
/// 用 `extern "C"` + 裸指针：这是唯一能跨 ABI 的形状。
type CallbackFn = unsafe extern "C" fn(
    name: *const c_char,
    args_json: *const c_char,
    user: *mut c_void,
) -> *const c_char;

#[allow(dead_code)]
const _UNUSED: Option<*mut c_void> = None;
