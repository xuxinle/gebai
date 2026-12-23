//! 霜天 Rust 绑定 —— 惯用封装层。
//!
//! ## 设计取向（与其它五个绑定一致）
//!
//! Rust 侧只负责**业务**，UI 用 XML 描述。API 面刻意窄：`App` / `Element`。
//! **没有** 84 个组件的类型——那是把同一个契约复制六遍。
//!
//! ## 这里安全边界画在哪里
//!
//! `unsafe` **只出现在本文件内部**，且集中在这几处：
//!   1. 句柄的裸指针操作（`element.handle`）；
//!   2. 把 C 字符串转成 `&str`；
//!   3. 缓冲区的指针传递。
//!
//! 对外暴露的全部是安全接口：`Element` 实现了 `Drop`（自动释放）、
//! 标记为 `!Send`（不能跨线程——霜天 UI 有线程亲和）、
//! 所有失败走 `Result<_, StError>`（不 panic）。
//!
//! ## 与 Go 的对比（这是 Rust 版值得说的一点）
//!
//! Go 必须显式 `runtime.LockOSThread()` 才能让主循环不挂死。
//! Rust **不需要**任何对应物：它没有线程调度器，`main` 就是一条线程。
//! 所以 Rust 反而是六门语言里 FFI 最省心的——代价是 `unsafe` 边界要自己扛。

pub mod ffi;

use std::collections::BTreeMap;
use std::ffi::{CStr, CString};
use std::fmt;
use std::marker::PhantomData;
use std::os::raw::{c_char, c_int};
use std::time::Duration;
use std::ptr;

use ffi::*;

/// ABI 错误。
#[derive(Debug, Clone)]
pub struct StError {
    pub code: i32,
    pub name: String,
    pub message: String,
}

impl fmt::Display for StError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        if self.message.is_empty() {
            write!(f, "{}({})", self.name, self.code)
        } else {
            write!(f, "{}({}): {}", self.name, self.code, self.message)
        }
    }
}

impl std::error::Error for StError {}

impl StError {
    /// 码是否等于某个常量。
    pub fn is(&self, code: i32) -> bool {
        self.code == code
    }

    /// 查询类失败（如找不到元素）——调用方通常不该当错误。
    pub fn is_not_found(&self) -> bool {
        self.code == ST_ERR_NOT_FOUND
    }
}

fn last_error() -> String {
    unsafe { cstr_to_string(st_last_error()) }
}

fn error_name(code: c_int) -> String {
    unsafe { cstr_to_string(st_error_name(code)) }
}

fn check(code: c_int, context: &str) -> Result<(), StError> {
    if code >= 0 {
        return Ok(());
    }
    let message = last_error();
    Err(StError {
        code: code as i32,
        name: error_name(code),
        message: if context.is_empty() {
            message
        } else {
            format!("{}: {}", context, message)
        },
    })
}

unsafe fn cstr_to_string(pointer: *const c_char) -> String {
    if pointer.is_null() {
        return String::new();
    }
    CStr::from_ptr(pointer).to_string_lossy().into_owned()
}

/// 两段式读取：先问长度，再按需分配。
///
/// 为什么必须两段式（2026-12-23 实测踩到）：本函数原先用固定 128 KB 缓冲，
/// 而 ABI 的 `write_out` 在 cap 不足时写 `out[0]='\0'` 并返回**真实所需长度**。
/// 判断 `code < 0` 才算错 ⇒ 超长字符串**静默读回空串**（返回 Ok）。
///
/// 「猜一个大缓冲」不是替代方案：猜 128 KB 漏 200 KB，猜 8 MB 每次白分配 8 MB，
/// 且猜错永远静默。
/// 从 C 字符串指针读出 Rust String（到第一个 NUL 为止）。
///
/// 为何需要它：`read_into` 走的是「先探头再读」的两段式，依赖底层**返回所需长度**。
/// 而 `st_window_create` / `st_window_state` 返回的是**状态码**（0 = 成功），
/// 套两段式会得到空串（成功码恰好是 0，看起来"长度为零"）。这两个函数用固定
/// 缓冲一次读完，再用本函数解码。
fn c_string_to_string(pointer: *const c_char) -> String {
    if pointer.is_null() {
        return String::new();
    }
    unsafe { std::ffi::CStr::from_ptr(pointer) }
        .to_string_lossy()
        .into_owned()
}

fn read_into<F>(call: F) -> Result<String, StError>
where
    F: Fn(*mut c_char, c_int) -> c_int,
{
    // ① 只问长度（NULL + 0 时 write_out 不写数据）
    let needed = call(ptr::null_mut(), 0);
    if needed < 0 {
        return check(needed, "read").map(|_| String::new());
    }
    if needed == 0 {
        return Ok(String::new());
    }

    // ② 开一个必然装得下的缓冲（+1 给 NUL）
    let capacity = needed as usize + 1;
    let mut buffer = vec![0u8; capacity];
    let written = call(buffer.as_mut_ptr() as *mut c_char, capacity as c_int);
    if written < 0 {
        return check(written, "read").map(|_| String::new());
    }
    let length = buffer.iter().position(|&b| b == 0).unwrap_or(capacity);
    Ok(String::from_utf8_lossy(&buffer[..length]).into_owned())
}

/// ABI 版本串。
pub fn version() -> String {
    unsafe { cstr_to_string(st_version()) }
}

/// ABI 整数版本。
pub fn abi_version() -> i32 {
    unsafe { st_abi_version() as i32 }
}

/// 启动校验：主版本不匹配即失败。
pub fn check_abi() -> Result<(), StError> {
    let actual = abi_version();
    if actual / 10000 != 1 {
        return Err(StError {
            code: ST_ERR_UNSUPPORTED,
            name: "abi_mismatch".into(),
            message: format!("ABI 主版本不匹配：Rust 绑定要 10000，库是 {}", actual),
        });
    }
    Ok(())
}

// ── 选项 ──

/// 应用启动选项。
#[derive(Debug, Clone)]
pub struct AppOptions {
    pub width: i32,
    pub height: i32,
    pub headless: bool,
    pub title: String,
    pub scale: f64,
    pub renderer: String,
    pub theme: String,
    pub enable_script: bool,
    pub fill_work_area: bool,
    pub decorations: bool,
    pub screenshot_dir: String,
}

impl Default for AppOptions {
    fn default() -> Self {
        Self {
            width: 1280,
            height: 720,
            headless: false,
            title: String::new(),
            scale: 0.0,
            renderer: String::new(),
            theme: String::new(),
            enable_script: false,
            fill_work_area: true,
            decorations: false,
            screenshot_dir: String::new(),
        }
    }
}

impl AppOptions {
    fn to_json(&self) -> String {
        let mut parts = vec![
            format!("\"width\":{}", self.width),
            format!("\"height\":{}", self.height),
            format!("\"headless\":{}", self.headless),
            format!("\"fill_work_area\":{}", self.fill_work_area),
            format!("\"decorations\":{}", self.decorations),
            format!("\"enable_script\":{}", self.enable_script),
        ];
        // 只在非默认时下发，让 C 侧默认值继续生效（避免两处默认值漂移）
        if !self.title.is_empty() {
            parts.push(format!("\"title\":\"{}\"", escape(&self.title)));
        }
        if self.scale != 0.0 {
            parts.push(format!("\"scale\":{}", self.scale));
        }
        if !self.renderer.is_empty() {
            parts.push(format!("\"renderer\":\"{}\"", escape(&self.renderer)));
        }
        if !self.theme.is_empty() {
            parts.push(format!("\"theme\":\"{}\"", escape(&self.theme)));
        }
        if !self.screenshot_dir.is_empty() {
            parts.push(format!("\"screenshot_dir\":\"{}\"", escape(&self.screenshot_dir)));
        }
        format!("{{{}}}", parts.join(","))
    }
}

fn escape(text: &str) -> String {
    let mut out = String::with_capacity(text.len());
    for ch in text.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => out.push_str(&format!("\\u{:04x}", c as u32)),
            c => out.push(c),
        }
    }
    out
}

fn to_cstring(text: &str) -> Result<CString, StError> {
    CString::new(text).map_err(|_| StError {
        code: ST_ERR_ARG,
        name: "arg".into(),
        message: "string contains an interior NUL byte".into(),
    })
}

/// 建树诊断。
#[derive(Debug, Default, Clone)]
pub struct BuildReport {
    pub unknown_tags: Vec<String>,
    pub unknown_attributes: Vec<String>,
    pub ineffective_attributes: Vec<String>,
    pub parse_warning: String,
    pub elements: usize,
    pub clean: bool,
}

impl BuildReport {
    /// 从 JSON 里做最小解析（只取几个已知字段）。
    ///
    /// 为什么不引 serde：绑定层不该强制调用方接受一个 JSON 库
    /// （版本冲突是真实的运维成本）。需要完整结构时用 [`Element::snapshot_json`]
    /// 拿原文，交给调用方自己选库解析——**不替用户选**。
    fn parse(json: &str) -> Self {
        let mut report = BuildReport::default();
        report.clean = json.contains("\"clean\":true") || json.contains("\"clean\": true");
        report.elements = extract_number(json, "\"elements\":").unwrap_or(0);
        report.unknown_tags = extract_string_array(json, "\"unknown_tags\":");
        report.unknown_attributes = extract_string_array(json, "\"unknown_attributes\":");
        report.ineffective_attributes = extract_string_array(json, "\"ineffective_attributes\":");
        report
    }
}

fn extract_number(json: &str, key: &str) -> Option<usize> {
    let start = json.find(key)? + key.len();
    let rest = &json[start..];
    let end = rest
        .find(|c: char| !c.is_ascii_digit())
        .unwrap_or(rest.len());
    rest[..end].parse().ok()
}

fn extract_string_array(json: &str, key: &str) -> Vec<String> {
    let mut result = Vec::new();
    let Some(key_pos) = json.find(key) else {
        return result;
    };
    let rest = &json[key_pos + key.len()..];
    let Some(open) = rest.find('[') else { return result };
    let Some(close) = rest[open..].find(']') else { return result };
    let body = &rest[open + 1..open + close];
    for piece in body.split(',') {
        let trimmed = piece.trim();
        if trimmed.len() >= 2 && trimmed.starts_with('"') && trimmed.ends_with('"') {
            let inner = &trimmed[1..trimmed.len() - 1];
            result.push(inner.replace("\\\"", "\"").replace("\\\\", "\\"));
        }
    }
    result
}

// ── Element ──

/// 一个界面元素的句柄。
///
/// **`!Send`**：不能跨线程（霜天的 UI 有线程亲和）。
/// 用 `PhantomData<*mut ()>` 显式标记——这是 Rust 里"禁止跨线程"的标准手法，
/// 比运行时检查更早（编译期就报）。
pub struct Element {
    handle: st_element,
    /// 是否持有所有权（尚未交给树）。
    owned: bool,
    /// 所属应用（用于 `find`）。
    app: *mut st_app_t,
    /// 显式让 Element 变成 `!Send + !Sync`。
    /// 霜天的窗口/绘制/事件都要求同一条线程，跨线程传 Element 是悬垂操作。
    _not_send: PhantomData<*mut ()>,
}

impl fmt::Debug for Element {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        if self.handle.is_null() {
            return write!(f, "<Element transferred>");
        }
        match self.element_type() {
            Ok(name) => write!(f, "<Element {}>", name),
            Err(_) => write!(f, "<Element dead>"),
        }
    }
}


impl App {
    // ── 快捷键 ──
    //
    // 快捷键命中**不回调宿主函数**，而是推一条事件进事件轮询。
    // 这与已有的 on/pump 同一套用法，宿主不必学第二套机制。

    /// 注册全局快捷键。`mods` 是 MOD_CTRL/MOD_SHIFT/... 的位组合。
    pub fn register_shortcut(&self, key: &str, mods: i32, name: &str) -> Result<(), StError> {
        let key_c = to_cstring(key)?;
        let name_c = to_cstring(name)?;
        check(unsafe { st_shortcut_register(self.handle, key_c.as_ptr(), mods, name_c.as_ptr()) },
              "register_shortcut")?;
        Ok(())
    }

    /// 注销快捷键。
    pub fn unregister_shortcut(&self, key: &str, mods: i32) -> Result<(), StError> {
        let key_c = to_cstring(key)?;
        check(unsafe { st_shortcut_unregister(self.handle, key_c.as_ptr(), mods) },
              "unregister_shortcut")?;
        Ok(())
    }

    /// 已注册的快捷键（JSON 数组文本）。
    pub fn shortcuts(&self) -> Result<String, StError> {
        read_into(|buf, cap| unsafe { st_shortcut_list(self.handle, buf, cap) })
    }

    /// 模拟触发快捷键。返回是否命中。
    pub fn simulate_shortcut(&self, key: &str, mods: i32) -> Result<bool, StError> {
        let key_c = to_cstring(key)?;
        Ok(unsafe { st_shortcut_simulate(self.handle, key_c.as_ptr(), mods) } == 1)
    }

    // ── DPI / 视口 ──

    pub fn device_scale(&self) -> f64 {
        unsafe { st_app_device_scale_x100(self.handle) as f64 / 100.0 }
    }

    pub fn set_device_scale(&mut self, scale: f64) -> Result<(), StError> {
        check(unsafe { st_app_set_device_scale_x100(self.handle, (scale * 100.0).round() as i32) },
              "set_device_scale")?;
        Ok(())
    }

    pub fn buffer_scale(&self) -> f64 {
        unsafe { st_app_buffer_scale_x100(self.handle) as f64 / 100.0 }
    }

    pub fn viewport(&self) -> Result<String, StError> {
        read_into(|buf, cap| unsafe { st_app_viewport(self.handle, buf, cap) })
    }

    pub fn work_area(&self) -> Result<String, StError> {
        read_into(|buf, cap| unsafe { st_app_work_area(self.handle, buf, cap) })
    }

    // ── 焦点 / 命中 / 无障碍（App 级） ──

    pub fn focused_id(&self) -> Result<String, StError> {
        read_into(|buf, cap| unsafe { st_app_focused_id(self.handle, buf, cap) })
    }

    pub fn hit_test(&self, x: i32, y: i32) -> Result<String, StError> {
        read_into(|buf, cap| unsafe { st_app_hit_test(self.handle, x, y, buf, cap) })
    }

    pub fn semantics_tree(&self) -> Result<String, StError> {
        read_into(|buf, cap| unsafe { st_app_semantics_tree(self.handle, buf, cap) })
    }

    // ── WebView ──
    //
    // 全部走「先问 supported()」的模式：不支持时给得出人话原因，
    // 而不是让调用方在面对空白 WebView 时去猜。

    pub fn webview_supported(&self) -> bool {
        (unsafe { st_webview_supported(self.handle) }) == 1
    }

    pub fn webview_unsupported_reason(&self) -> Result<String, StError> {
        read_into(|buf, cap| unsafe { st_webview_unsupported_reason(self.handle, buf, cap) })
    }

    pub fn webview_state(&self) -> Result<String, StError> {
        read_into(|buf, cap| unsafe { st_webview_state(self.handle, buf, cap) })
    }

    pub fn webview_create(&mut self, bounds_json: Option<&str>) -> Result<(), StError> {
        let bounds = match bounds_json {
            Some(text) => Some(to_cstring(text)?),
            None => None,
        };
        let ptr = bounds.as_ref().map_or(std::ptr::null(), |c| c.as_ptr());
        check(unsafe { st_webview_create(self.handle, ptr) }, "webview_create")?;
        Ok(())
    }

    pub fn webview_destroy(&mut self) -> Result<(), StError> {
        check(unsafe { st_webview_destroy(self.handle) }, "webview_destroy")?;
        Ok(())
    }

    pub fn webview_navigate(&self, url: &str) -> Result<(), StError> {
        let url_c = to_cstring(url)?;
        check(unsafe { st_webview_navigate(self.handle, url_c.as_ptr()) }, "webview_navigate")?;
        Ok(())
    }

    pub fn webview_load_html(&self, html: &str) -> Result<(), StError> {
        let html_c = to_cstring(html)?;
        check(unsafe { st_webview_load_html(self.handle, html_c.as_ptr()) }, "webview_load_html")?;
        Ok(())
    }

    pub fn webview_execute_script(&self, script: &str) -> Result<(), StError> {
        let script_c = to_cstring(script)?;
        check(unsafe { st_webview_execute_script(self.handle, script_c.as_ptr()) },
              "webview_execute_script")?;
        Ok(())
    }

    pub fn webview_post_message(&self, text: &str) -> Result<(), StError> {
        let text_c = to_cstring(text)?;
        check(unsafe { st_webview_post_message(self.handle, text_c.as_ptr()) },
              "webview_post_message")?;
        Ok(())
    }

    pub fn webview_set_zoom(&mut self, zoom: f64) -> Result<(), StError> {
        check(unsafe { st_webview_set_zoom(self.handle, (zoom * 100.0).round() as i32) },
              "webview_set_zoom")?;
        Ok(())
    }
}


impl Element {
    // ── 焦点 / 几何 / 光标 / 无障碍（元素级） ──

    /// 设键盘焦点。返回 false = 元素不可聚焦（焦点不变）。
    pub fn focus(&self) -> Result<bool, StError> {
        let handle = self.require()?;
        Ok(unsafe { st_element_focus(handle) } == 1)
    }

    pub fn is_focused(&self) -> Result<bool, StError> {
        let handle = self.require()?;
        Ok(unsafe { st_element_is_focused(handle) } == 1)
    }

    pub fn is_focusable(&self) -> Result<bool, StError> {
        let handle = self.require()?;
        Ok(unsafe { st_element_is_focusable(handle) } == 1)
    }

    pub fn bounds(&self) -> Result<String, StError> {
        let handle = self.require()?;
        read_into(|buf, cap| unsafe { st_element_bounds(handle, buf, cap) })
    }

    /// 该点应显示的光标语义名（x/y 传 i32::MIN = 元素中心）。
    pub fn cursor_at(&self, x: i32, y: i32) -> Result<String, StError> {
        let handle = self.require()?;
        read_into(|buf, cap| unsafe { st_element_cursor_at(handle, x, y, buf, cap) })
    }

    pub fn semantics(&self) -> Result<String, StError> {
        let handle = self.require()?;
        read_into(|buf, cap| unsafe { st_element_semantics(handle, buf, cap) })
    }

    pub fn set_semantics_text(&self, text: &str) -> Result<(), StError> {
        let handle = self.require()?;
        let text_c = to_cstring(text)?;
        check(unsafe { st_element_set_semantics_text(handle, text_c.as_ptr()) },
              "set_semantics_text")?;
        Ok(())
    }
}

impl Element {
    fn from_raw(handle: st_element, app: *mut st_app_t, owned: bool) -> Self {
        Self {
            handle,
            owned,
            app,
            _not_send: PhantomData,
        }
    }

    /// 句柄是否仍有效（不解引用，销毁后也可安全查询）。
    pub fn alive(&self) -> bool {
        !self.handle.is_null() && unsafe { st_element_is_alive(self.handle) } == 1
    }

    fn require(&self) -> Result<st_element, StError> {
        if self.handle.is_null() {
            return Err(StError {
                code: ST_ERR_HANDLE,
                name: "handle".into(),
                message: "element handle is null (transferred or released)".into(),
            });
        }
        if unsafe { st_element_is_alive(self.handle) } != 1 {
            return Err(StError {
                code: ST_ERR_DEAD_HANDLE,
                name: "dead_handle".into(),
                message: "element handle is dead".into(),
            });
        }
        Ok(self.handle)
    }

    // ── 读 ──
    pub fn element_type(&self) -> Result<String, StError> {
        let handle = self.require()?;
        read_into(|buf, cap| unsafe { st_element_type(handle, buf, cap) })
    }

    pub fn text(&self) -> Result<String, StError> {
        let handle = self.require()?;
        read_into(|buf, cap| unsafe { st_element_text(handle, buf, cap) })
    }

    pub fn id(&self) -> Result<String, StError> {
        let handle = self.require()?;
        read_into(|buf, cap| unsafe { st_element_get_id(handle, buf, cap) })
    }

    /// 完整快照（JSON 原文）。
    pub fn snapshot_json(&self) -> Result<String, StError> {
        let handle = self.require()?;
        read_into(|buf, cap| unsafe { st_element_get(handle, buf, cap) })
    }

    /// 该元素支持的可写属性名。
    pub fn property_names(&self) -> Result<Vec<String>, StError> {
        let raw = self.property_names_json()?;
        Ok(extract_string_array(&format!("{}:", raw), ""))
    }

    fn property_names_json(&self) -> Result<String, StError> {
        let handle = self.require()?;
        read_into(|buf, cap| unsafe { st_element_property_names(handle, buf, cap) })
    }

    /// 强类型属性 schema（JSON 原文）。
    /// 实测只有 44/84 个组件提供了 schema，其余返回空数组——这不是错误。
    pub fn property_schema_json(&self) -> Result<String, StError> {
        let handle = self.require()?;
        read_into(|buf, cap| unsafe { st_element_property_schema(handle, buf, cap) })
    }

    // ── 写 ──
    /// 批量设属性（JSON）。返回 `(changed, rejected)` 两段原文。
    ///
    /// 拼错的属性名会出现在 rejected 里——那是设计取向：不静默吞笔误。
    pub fn set_json(&self, props_json: &str) -> Result<(String, String), StError> {
        let handle = self.require()?;
        let props = to_cstring(props_json)?;
        const CAP: usize = 8192;
        let mut changed = vec![0u8; CAP];
        let mut rejected = vec![0u8; CAP];
        let code = unsafe {
            st_element_set(
                handle,
                props.as_ptr(),
                changed.as_mut_ptr() as *mut c_char,
                CAP as c_int,
                rejected.as_mut_ptr() as *mut c_char,
                CAP as c_int,
            )
        };
        check(code, "set")?;
        Ok((decode(&changed), decode(&rejected)))
    }

    /// 设一个文本属性（最常用的便捷形式）。
    pub fn set_text(&self, text: &str) -> Result<(), StError> {
        let json = format!("{{\"text\":\"{}\"}}", escape(text));
        let (_, rejected) = self.set_json(&json)?;
        if rejected.contains("unknown_name") {
            return Err(StError {
                code: ST_ERR_ARG,
                name: "arg".into(),
                message: format!("text property rejected: {}", rejected),
            });
        }
        Ok(())
    }

    /// 触发动作，返回**元素是否真的处理了**（handled 才是权威答复）。
    pub fn invoke(&self, action: &str, argument: &str) -> Result<bool, StError> {
        let handle = self.require()?;
        let action_c = to_cstring(action)?;
        let argument_c = to_cstring(argument)?;
        let mut handled: c_int = 0;
        let code = unsafe {
            st_element_invoke_handled(handle, action_c.as_ptr(), argument_c.as_ptr(), &mut handled)
        };
        check(code, "invoke")?;
        Ok(handled == 1)
    }

    // ── 树 ──
    /// 挂一个子元素（所有权交给树）。
    pub fn add_child(&self, child: &mut Element) -> Result<(), StError> {
        let parent = self.require()?;
        let child_handle = child.require()?;
        check(unsafe { st_element_add_child(parent, child_handle) }, "add_child")?;
        child.mark_transferred();
        Ok(())
    }

    pub fn remove_child(&self, child: &Element) -> Result<(), StError> {
        let parent = self.require()?;
        let child_handle = child.require()?;
        check(
            unsafe { st_element_remove_child(parent, child_handle) },
            "remove_child",
        )
    }

    /// 按选择器找第一个子孙。
    pub fn find(&self, selector: &str) -> Result<Option<Element>, StError> {
        if self.app.is_null() {
            return Err(StError {
                code: ST_ERR_STATE,
                name: "state".into(),
                message: "element has no app context".into(),
            });
        }
        let selector_c = to_cstring(selector)?;
        let handle = unsafe { st_element_find(self.app, selector_c.as_ptr()) };
        if handle.is_null() {
            return Ok(None);
        }
        Ok(Some(Element::from_raw(handle, self.app, false)))
    }

    /// 显式释放（仅当还没交给树）。`Drop` 也会调它。
    pub fn release(&mut self) -> Result<(), StError> {
        if self.handle.is_null() {
            return Ok(());
        }
        if !self.owned {
            return Err(StError {
                code: ST_ERR_OWNED,
                name: "owned".into(),
                message: "element owned by a tree".into(),
            });
        }
        check(unsafe { st_element_release(self.handle) }, "release")?;
        self.handle = ptr::null_mut();
        Ok(())
    }

    fn mark_transferred(&mut self) {
        self.owned = false;
        self.handle = ptr::null_mut();
    }
}

impl Drop for Element {
    fn drop(&mut self) {
        // 只兜底释放"自己还持有"的；已交给树的不能也不该动。
        if !self.handle.is_null() && self.owned {
            unsafe {
                st_element_release(self.handle);
            }
        }
    }
}

fn decode(buffer: &[u8]) -> String {
    let length = buffer.iter().position(|&b| b == 0).unwrap_or(buffer.len());
    String::from_utf8_lossy(&buffer[..length]).into_owned()
}

// ── App ──

/// 一个霜天应用。主循环由 Rust 拥有。
///
/// **`!Send`**：同 [`Element`]，UI 有线程亲和。
pub struct App {
    handle: st_app,
    started: bool,
    frames: i32,
    /// 最近一次 `build_xml*` 的建树诊断（别忽略它）。
    pub last_build_report: BuildReport,
    /// 事件处理器表：kind -> 条目列表。
    handlers: std::collections::HashMap<String, Vec<HandlerEntry>>,
    /// 最近一次队列溢出丢弃的条数。
    last_dropped: u64,
    /// 跨语言回调的 user 指针表（注销时用来回收 handler 内存）。
    callback_users: std::collections::HashMap<String, usize>,
    _not_send: PhantomData<*mut ()>,
}

/// 一个已注册的事件处理器。
struct HandlerEntry {
    selector: String,
    handler: Box<dyn FnMut(&BTreeMap<String, String>)>,
}

impl App {
    /// 建应用（尚未启动）。
    pub fn new(name: &str, version: &str, options: AppOptions) -> Result<Self, StError> {
        let name_c = to_cstring(name)?;
        let version_c = to_cstring(version)?;
        let options_c = to_cstring(&options.to_json())?;
        let handle =
            unsafe { st_app_create(name_c.as_ptr(), version_c.as_ptr(), options_c.as_ptr()) };
        if handle.is_null() {
            return Err(StError {
                code: ST_ERR_INTERNAL,
                name: "internal".into(),
                message: last_error(),
            });
        }
        Ok(Self {
            handle,
            started: false,
            frames: 0,
            last_build_report: BuildReport::default(),
            handlers: std::collections::HashMap::new(),
            last_dropped: 0,
            callback_users: std::collections::HashMap::new(),
            _not_send: PhantomData,
        })
    }

    /// 注册事件处理器。`selector` 与 `find` 同语法；写 `"*"` 表示不过滤。
    pub fn on<F>(&mut self, kind: &str, selector: &str, handler: F)
    where
        F: FnMut(&BTreeMap<String, String>) + 'static,
    {
        self.handlers
            .entry(kind.to_string())
            .or_default()
            .push(HandlerEntry { selector: selector.to_string(), handler: Box::new(handler) });
    }

    /// 注销处理器；`selector` 为 `None` 表示该种类全部。返回移除个数。
    pub fn off(&mut self, kind: &str, selector: Option<&str>) -> usize {
        let Some(list) = self.handlers.get_mut(kind) else {
            return 0;
        };
        match selector {
            None => {
                let all = list.len();
                list.clear();
                all
            }
            Some(target) => {
                let before = list.len();
                list.retain(|entry| entry.selector != target);
                before - list.len()
            }
        }
    }

    /// 用默认选项建应用。
    pub fn with_defaults(name: &str) -> Result<Self, StError> {
        Self::new(name, "0.1.0", AppOptions::default())
    }

    /// 启动。**必须在将要跑主循环的那条线程上调用。**
    pub fn start(&mut self) -> Result<(), StError> {
        if self.started {
            return Ok(());
        }
        check(unsafe { st_app_start(self.handle) }, "start")?;
        self.started = true;
        Ok(())
    }

    /// 推进一帧，返回帧序号。
    pub fn tick(&mut self) -> Result<i32, StError> {
        self.start()?;
        let frame = unsafe { st_app_tick(self.handle) };
        check(frame, "tick")?;
        self.frames = frame;
        Ok(frame)
    }

    /// 跑主循环。`max_frames > 0` 时跑满即退出。
    pub fn run(&mut self, max_frames: i32, fps: f64) -> Result<i32, StError> {
        self.start()?;
        let interval = if fps > 0.0 {
            Some(std::time::Duration::from_secs_f64(1.0 / fps))
        } else {
            None
        };
        let mut frames = 0;
        while !self.should_quit() {
            self.tick()?;
            frames += 1;
            if max_frames > 0 && frames >= max_frames {
                break;
            }
            if let Some(duration) = interval {
                std::thread::sleep(duration);
            }
        }
        self.frames = frames;
        Ok(frames)
    }

    pub fn should_quit(&self) -> bool {
        (unsafe { st_app_should_quit(self.handle) }) == 1
    }

    pub fn request_quit(&self) {
        unsafe { st_app_request_quit(self.handle) }
    }

    pub fn frames(&self) -> i32 {
        self.frames
    }

    pub fn control_port(&self) -> i32 {
        unsafe { st_app_control_port(self.handle) as i32 }
    }

    pub fn headless(&self) -> bool {
        (unsafe { st_app_headless(self.handle) }) == 1
    }

    /// 运行时指标（JSON 原文）。
    pub fn metrics_json(&self) -> Result<String, StError> {
        read_into(|buf, cap| unsafe { st_app_metrics(self.handle, buf, cap) })
    }

    // ── 界面 ──
    /// 从 XML 建整棵树。
    pub fn build_xml(&mut self, xml: &str) -> Result<Element, StError> {
        let xml_c = to_cstring(xml)?;
        let mut report = vec![0u8; 1 << 16];
        let handle = unsafe {
            st_build_xml(
                self.handle,
                xml_c.as_ptr(),
                report.as_mut_ptr() as *mut c_char,
                report.len() as c_int,
            )
        };
        self.last_build_report = BuildReport::parse(&decode(&report));
        if handle.is_null() {
            return Err(StError {
                code: ST_ERR_INTERNAL,
                name: "internal".into(),
                message: last_error(),
            });
        }
        Ok(Element::from_raw(handle, self.handle, true))
    }

    /// 从文件建树。
    pub fn build_xml_file(&mut self, path: &str) -> Result<Element, StError> {
        let path_c = to_cstring(path)?;
        let mut report = vec![0u8; 1 << 16];
        let handle = unsafe {
            st_build_xml_file(
                self.handle,
                path_c.as_ptr(),
                report.as_mut_ptr() as *mut c_char,
                report.len() as c_int,
            )
        };
        self.last_build_report = BuildReport::parse(&decode(&report));
        if handle.is_null() {
            return Err(StError {
                code: ST_ERR_INTERNAL,
                name: "internal".into(),
                message: last_error(),
            });
        }
        Ok(Element::from_raw(handle, self.handle, true))
    }

    /// 设根内容（所有权转移）。
    pub fn set_root(&mut self, root: Option<&mut Element>) -> Result<(), StError> {
        match root {
            None => check(unsafe { st_set_root(self.handle, ptr::null_mut()) }, "set_root"),
            Some(element) => {
                let handle = element.require()?;
                check(unsafe { st_set_root(self.handle, handle) }, "set_root")?;
                element.mark_transferred();
                Ok(())
            }
        }
    }

    /// 按类型名动态建元素。`id` 为空表示不设。
    pub fn create(
        &mut self,
        type_name: &str,
        props_json: Option<&str>,
        id: Option<&str>,
    ) -> Result<Element, StError> {
        let type_c = to_cstring(type_name)?;
        let props_c = match props_json {
            Some(json) => Some(to_cstring(json)?),
            None => None,
        };
        let handle = unsafe {
            st_element_create(
                self.handle,
                type_c.as_ptr(),
                props_c
                    .as_ref()
                    .map(|c| c.as_ptr())
                    .unwrap_or(ptr::null()),
            )
        };
        if handle.is_null() {
            return Err(StError {
                code: ST_ERR_NOT_FOUND,
                name: "not_found".into(),
                message: last_error(),
            });
        }
        let mut element = Element::from_raw(handle, self.handle, true);
        if let Some(element_id) = id {
            let id_c = to_cstring(element_id)?;
            check(unsafe { st_element_set_id(handle, id_c.as_ptr()) }, "set_id")?;
        }
        Ok(element)
    }

    /// 按选择器找首个元素。**找不到返回 `Ok(None)`**。
    pub fn find(&self, selector: &str) -> Result<Option<Element>, StError> {
        let selector_c = to_cstring(selector)?;
        let handle = unsafe { st_element_find(self.handle, selector_c.as_ptr()) };
        if handle.is_null() {
            return Ok(None);
        }
        Ok(Some(Element::from_raw(handle, self.handle, false)))
    }

    // ── 自省 ──
    pub fn components() -> Result<Vec<String>, StError> {
        let raw = read_into(|buf, cap| unsafe { st_component_list(buf, cap) })?;
        Ok(extract_string_array(&format!("{}:", raw), ""))
    }

    pub fn component_properties(type_name: &str) -> Result<Vec<String>, StError> {
        let type_c = to_cstring(type_name)?;
        let raw =
            read_into(|buf, cap| unsafe { st_component_properties(type_c.as_ptr(), buf, cap) })?;
        Ok(extract_string_array(&format!("{}:", raw), ""))
    }

    pub fn component_schema_json(type_name: &str) -> Result<String, StError> {
        let type_c = to_cstring(type_name)?;
        read_into(|buf, cap| unsafe { st_component_schema(type_c.as_ptr(), buf, cap) })
    }

    // ── 主题 / 截图 ──
    pub fn theme_mode(&self, mode: &str) -> Result<(), StError> {
        let mode_c = to_cstring(mode)?;
        check(unsafe { st_theme_mode(self.handle, mode_c.as_ptr()) }, "theme_mode")
    }

    pub fn capture(&self) -> Result<String, StError> {
        read_into(|buf, cap| unsafe { st_capture(self.handle, ptr::null(), buf, cap) })
    }

    pub fn capture_hash(&self) -> Result<String, StError> {
        read_into(|buf, cap| unsafe { st_capture_hash(self.handle, ptr::null(), buf, cap) })
    }

    pub fn poll_events_json(&self) -> Result<String, StError> {
        read_into(|buf, cap| unsafe { st_events_poll(self.handle, buf, cap) })
    }

    // ── 事件（UI 回调宿主代码的通道） ──
    //
    // 设计取向与其他绑定一致：**不用跨语言函数指针回调**，用「轮询 + 分派」。
    //
    // Rust 在这里比别的语言多一层好处：`FnMut` 闭包天然能捕可变状态，
    // 所以处理器不需要 `&mut self` 重入——把业务状态包进 `Rc<RefCell<...>>`
    // 即可（这是 Rust 的惯用写法，封装层不替用户决定）。

    /// 只收指定种类的事件（空 = 全部）。在 C 侧过滤，不进队列。
    pub fn subscribe(&mut self, kinds: &[&str]) -> Result<(), StError> {
        let payload = if kinds.is_empty() {
            String::new()
        } else {
            let parts: Vec<String> = kinds.iter().map(|k| format!("\"{}\"", escape_json(k))).collect();
            format!("[{}]", parts.join(","))
        };
        let text = CString::new(payload)
            .map_err(|_| StError { code: ST_ERR_ARG, name: "arg".into(), message: "interior NUL in kinds".into() })?;
        check(unsafe { st_events_subscribe(self.handle, text.as_ptr()) }, "subscribe")?;
        Ok(())
    }

    /// 取一批已解析事件（`kind`/`id`/`type` 等字段以字符串形式取出）。
    ///
    /// 为何不给强类型 `Event` 结构：本 ABI 的事件字段是**可扩展**的，
    /// 硬编码成结构体会让“C 侧加了字段”变成“Rust 绑定编译不过”。
    /// 需要强类型时用户自己 serde。
    pub fn poll_events(&mut self) -> Result<Vec<BTreeMap<String, String>>, StError> {
        let raw = self.poll_events_json()?;
        self.last_dropped = 0;
        if raw.is_empty() || raw == "[]" {
            return Ok(Vec::new());
        }
        let body = if raw.trim_start().starts_with('{') {
            // 溢出形态：{ events: [...], dropped: N }
            if let Some(index) = raw.find("\"dropped\":") {
                let rest = &raw[index + 10..];
                let digits: String = rest.chars().take_while(|c| c.is_ascii_digit()).collect();
                self.last_dropped = digits.parse().unwrap_or(0);
            }
            match (raw.find('['), raw.rfind(']')) {
                (Some(start), Some(end)) if end > start => raw[start..=end].to_string(),
                _ => "[]".to_string(),
            }
        } else {
            raw
        };
        Ok(parse_event_objects(&body))
    }

    /// 最近一次队列溢出丢弃的条数（0 = 没丢）。
    pub fn last_dropped(&self) -> u64 {
        self.last_dropped
    }

    /// 取事件并分派给已注册的处理器，返回处理条数。
    pub fn pump(&mut self) -> Result<usize, StError> {
        let events = self.poll_events()?;
        let mut dispatched = 0usize;
        for event in &events {
            let kind = event.get("kind").cloned().unwrap_or_default();
            let id = event.get("id").cloned().unwrap_or_default();
            let type_name = event.get("type").cloned().unwrap_or_default();
            // 先取出要调的处理器索引，避免借用冲突（Rust 特有的一点麻烦）
            let mut hits: Vec<usize> = Vec::new();
            if let Some(list) = self.handlers.get(&kind) {
                for (index, entry) in list.iter().enumerate() {
                    if entry.selector == "*"
                        || entry.selector == id
                        || entry.selector == format!("#{}", id)
                        || entry.selector == type_name
                    {
                        hits.push(index);
                    }
                }
            }
            for index in hits {
                if let Some(list) = self.handlers.get_mut(&kind) {
                    if let Some(entry) = list.get_mut(index) {
                        (entry.handler)(event);
                        dispatched += 1;
                    }
                }
            }
        }
        Ok(dispatched)
    }

    /// 带事件分派的主循环。
    pub fn run_events(&mut self, max_frames: usize, fps: f64) -> Result<usize, StError> {
        self.start()?;
        let interval = if fps > 0.0 {
            Some(Duration::from_secs_f64(1.0 / fps))
        } else {
            None
        };
        let mut frames = 0usize;
        while !self.should_quit() {
            self.tick()?;
            self.pump()?;
            frames += 1;
            if max_frames > 0 && frames >= max_frames {
                break;
            }
            if let Some(duration) = interval {
                std::thread::sleep(duration);
            }
        }
        Ok(frames)
    }
}

// ══════════════════════════════════════════════════════════════════════════
// 脚本桥 + 跨语言回调（Rust 版）
// ══════════════════════════════════════════════════════════════════════════

impl App {
    /// 求值一段 JS，返回最后一条表达式的值（JSON 原文）。
    ///
    /// 返回的是 JSON 文本（如 `"hello"` 带引号、`42` 不带）。
    /// 需要结构化值请自行 serde——绑定层不替调用方选 JSON 库。
    pub fn script_eval(&self, code: &str) -> Result<String, StError> {
        let code_c = to_cstring(code)?;
        read_into(|buf, cap| unsafe { st_script_eval(self.handle, code_c.as_ptr(), buf, cap) })
    }

    /// 本 ABI 是否支持真回调。
    pub fn expose_supported(&self) -> bool {
        unsafe { st_script_expose_supported() == 1 }
    }

    /// 注册一个能被 JS 调用的函数（JS 侧名字是 `app.<name>`）。
    ///
    /// `handler` 接收 JS 传来的参数（JSON 数组文本），返回要交回 JS 的 JSON 文本。
    /// 若想表达错误，返回 `{"__error":"..."}`，JS 侧即可 try/catch 到。
    ///
    /// ## 内存取舍（这里刻意选择泄漏）
    ///
    /// `handler` 被 `Box::leak` 泄漏出去：Rust 的 C 回调需要一个 `'static` 指针，
    /// 而 handler 的生命周期归调用方。泄漏换来的好处是「注册一次、永久可用」，
    /// 且不需要在 App 上维护异构 handler 集合（那会引入 dyn + 生命周期擦除）。
    /// 代价：注销后 handler 仍占内存（一个闭包的大小）。
    ///
    /// 返回值同样刻意泄漏：C 侧承诺"用完立即拷贝"，但拷贝发生在回调返回**之后**，
    /// 我们无法知道那个时刻。崩溃 vs 泄漏几百字节 —— 选泄漏。
    pub fn callback<F>(&mut self, name: &str, handler: F) -> Result<(), StError>
    where
        F: Fn(&str) -> String + 'static,
    {
        let boxed: Box<dyn Fn(&str) -> String> = Box::new(handler);
        let user = Box::into_raw(Box::new(boxed));

        let name_c = to_cstring(name)?;
        let code = unsafe {
            st_app_set_callback(
                self.handle,
                name_c.as_ptr(),
                Some(callback_trampoline),
                user as *mut std::os::raw::c_void,
            )
        };
        check(code, "callback")?;
        // 存一份名字→指针的映射，注销时用来释放
        self.callback_users.insert(name.to_string(), user as usize);
        Ok(())
    }

    /// 注销一个回调（同时释放 handler 的内存）。
    pub fn remove_callback(&mut self, name: &str) -> Result<(), StError> {
        let name_c = to_cstring(name)?;
        check(unsafe { st_app_remove_callback(self.handle, name_c.as_ptr()) }, "remove_callback")?;
        if let Some(pointer) = self.callback_users.remove(name) {
            // 这里才真正回收 handler —— 在注销之前它必须一直活着。
            unsafe {
                let _ = Box::from_raw(pointer as *mut Box<dyn Fn(&str) -> String>);
            }
        }
        Ok(())
    }

    /// 已注册的回调名。
    pub fn callbacks(&self) -> Result<Vec<String>, StError> {
        let raw = read_into(|buf, cap| unsafe { st_app_callbacks_list(self.handle, buf, cap) })?;
        // 用与事件解析同一个小状态机（只处理字符串数组这一种形状）
        let wrapped = format!("[{}]", raw.trim().trim_start_matches('[').trim_end_matches(']'));
        Ok(parse_event_objects(&wrapped)
            .into_iter()
            .filter_map(|fields| fields.get("kind").cloned().or_else(|| fields.get("id").cloned()))
            .collect())
    }

    /// 当前是否正处在某个回调里。
    pub fn in_callback(&self) -> bool {
        unsafe { st_app_in_callback(self.handle) == 1 }
    }
}

/// 所有 Rust 回调的统一入口。
///
/// `user` 是 `Box<Box<dyn Fn(&str) -> String>>` 的裸指针。
unsafe extern "C" fn callback_trampoline(
    _name: *const c_char,
    args_json: *const c_char,
    user: *mut std::os::raw::c_void,
) -> *const c_char {
    let args = if args_json.is_null() {
        ""
    } else {
        CStr::from_ptr(args_json).to_str().unwrap_or("[]")
    };

    if user.is_null() {
        return leaked_string(r#"{"__error":"null user pointer"}"#);
    }

    // ⚠ 不取所有权（不 Box::from_raw）：这个 Box 要活到注销，
    // 每次回调都取一次所有权会立刻释放它，第二次回调就是 use-after-free。
    let handler: &Box<dyn Fn(&str) -> String> =
        &*(user as *const Box<dyn Fn(&str) -> String>);

    // ── panic 绝不穿 C ABI ──
    // Rust 的 panic 穿过 extern "C" 边界是未定义行为。
    let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| handler(args)))
        .unwrap_or_else(|_| r#"{"__error":"rust panic in callback"}"#.to_string());

    let text = if result.is_empty() { "null".to_string() } else { result };
    leaked_string(&text)
}

/// 把字符串泄漏成 C 指针（由 C 侧拷贝后自然失效）。
fn leaked_string(text: &str) -> *const c_char {
    match CString::new(text) {
        Ok(value) => value.into_raw() as *const c_char,
        Err(_) => std::ptr::null(),
    }
}


impl Element {
    // ── 自定义绘制（Canvas） ──

    /// 设置绘制指令（JSON 数组文本）。
    ///
    /// 单条指令不合法时**跳过并记录诊断**，不影响其余。
    pub fn set_commands(&self, commands_json: &str) -> Result<(), StError> {
        let handle = self.require()?;
        let text = to_cstring(commands_json)?;
        check(unsafe { st_canvas_set_commands(handle, text.as_ptr()) }, "set_commands")?;
        Ok(())
    }

    /// 当前绘制指令（JSON 数组文本）。
    pub fn commands(&self) -> Result<String, StError> {
        let handle = self.require()?;
        read_into(|buf, cap| unsafe { st_canvas_get_commands(handle, buf, cap) })
    }

    /// 绘制诊断（JSON 数组文本；"[]" = 全部合法）。
    pub fn canvas_diagnostics(&self) -> Result<String, StError> {
        let handle = self.require()?;
        read_into(|buf, cap| unsafe { st_canvas_diagnostics(handle, buf, cap) })
    }

    /// 标记需要重绘。
    pub fn invalidate(&self) -> Result<(), StError> {
        let handle = self.require()?;
        check(unsafe { st_canvas_invalidate(handle) }, "invalidate")?;
        Ok(())
    }

    /// 本帧实际画了多少条指令。
    pub fn painted_count(&self) -> Result<i32, StError> {
        let handle = self.require()?;
        let count = unsafe { st_canvas_painted_count(handle) };
        if count < 0 {
            return Err(StError { code: count, name: "canvas".into(), message: "painted_count failed".into() });
        }
        Ok(count)
    }
}

impl Drop for App {
    fn drop(&mut self) {
        if !self.handle.is_null() {
            unsafe { st_app_destroy(self.handle) };
            self.handle = ptr::null_mut();
        }
    }
}

// ── 事件 JSON 的最小解析（只处理本 ABI 的事件形状）──
//
// 为何手写而不引 serde_json：绑定层不应该强制调用方接受一个 JSON 库
// （与 Java/C# 绑定的取向一致）。事件对象只有扁平字符串/数字字段，
// 用一个小状态机就能完整处理——引 serde 反而给“只想用基础库”的用户添麻烦。

/// 把一个 JSON 数组切成一个个对象文本。
fn split_json_objects(array_text: &str) -> Vec<String> {
    let mut result = Vec::new();
    let mut depth = 0i32;
    let mut start: Option<usize> = None;
    let mut in_string = false;
    let mut escape = false;
    for (index, ch) in array_text.char_indices() {
        if in_string {
            if escape {
                escape = false;
            } else if ch == '\\' {
                escape = true;
            } else if ch == '"' {
                in_string = false;
            }
            continue;
        }
        match ch {
            '"' => in_string = true,
            '{' => {
                if depth == 0 {
                    start = Some(index);
                }
                depth += 1;
            }
            '}' => {
                depth -= 1;
                if depth == 0 {
                    if let Some(begin) = start.take() {
                        let end = index + ch.len_utf8();
                        result.push(array_text[begin..end].to_string());
                    }
                }
            }
            _ => {}
        }
    }
    result
}

/// 从事件对象里取一个字符串字段（不存在或非字符串时返回空串）。
fn extract_json_string(object_text: &str, key: &str) -> String {
    let needle = format!("\"{}\":", key);
    let Some(index) = object_text.find(&needle) else {
        return String::new();
    };
    let rest = &object_text[index + needle.len()..];
    let Some(quote_offset) = rest.find('"') else {
        return String::new();
    };
    let mut output = String::new();
    let mut chars = rest[quote_offset + 1..].chars();
    while let Some(ch) = chars.next() {
        match ch {
            '\\' => {
                if let Some(escaped) = chars.next() {
                    output.push(match escaped {
                        'n' => '\n',
                        'r' => '\r',
                        't' => '\t',
                        other => other,
                    });
                }
            }
            '"' => break,
            other => output.push(other),
        }
    }
    output
}

/// 把事件数组文本解析成一组字段表。
fn parse_event_objects(array_text: &str) -> Vec<BTreeMap<String, String>> {
    let mut events = Vec::new();
    for object_text in split_json_objects(array_text) {
        let mut fields = BTreeMap::new();
        for key in ["kind", "id", "type", "key", "code", "text"] {
            let value = extract_json_string(&object_text, key);
            if !value.is_empty() {
                fields.insert(key.to_string(), value);
            }
        }
        events.push(fields);
    }
    events
}

/// 转义一个字符串值（拼请求 JSON 用）。
fn escape_json(text: &str) -> String {
    let mut output = String::with_capacity(text.len() + 4);
    for ch in text.chars() {
        match ch {
            '"' => output.push_str("\\\""),
            '\\' => output.push_str("\\\\"),
            '\n' => output.push_str("\\n"),
            '\r' => output.push_str("\\r"),
            '\t' => output.push_str("\\t"),
            other => output.push(other),
        }
    }
    output
}

impl App {
    // ── 多窗口 ──
    //
    // 窗口句柄就是字符串 id（不引入新的不透明类型）。主窗口恒为 "main"，
    // 且不可销毁——tick 与宿主循环都以它为主轴。

    pub fn window_count(&self) -> i32 {
        unsafe { st_window_count(self.handle) }
    }

    pub fn window_ids(&self) -> Result<String, StError> {
        read_into(|buf, cap| unsafe { st_window_list(self.handle, buf, cap) })
    }

    /// 创建子窗口，返回实际使用的 id（id 留空时自动命名）。
    ///
    /// 注意：底层返回**状态码**（0 = 成功）而非所需长度，所以不能用
    /// `read_into` 那套「先探头再读」——按长度口径读会得到空串
    ///（成功码恰好是 0，实测踩到）。这里用固定缓冲一次读完。
    pub fn create_window(&mut self, options_json: &str) -> Result<String, StError> {
        let text = to_cstring(options_json)?;
        let mut buffer = vec![0i8; 256];
        let code = unsafe {
            st_window_create(self.handle, text.as_ptr(), buffer.as_mut_ptr(), buffer.len() as i32)
        };
        check(code, "create_window")?;
        Ok(c_string_to_string(buffer.as_ptr()))
    }

    /// 销毁子窗口（主窗口 "main" 不可销毁）。
    pub fn destroy_window(&mut self, window_id: &str) -> Result<(), StError> {
        let text = to_cstring(window_id)?;
        check(unsafe { st_window_destroy(self.handle, text.as_ptr()) }, "destroy_window")?;
        Ok(())
    }

    /// 把界面树挂到指定窗口。
    pub fn set_window_root(&mut self, window_id: &str, root: Option<&Element>) -> Result<(), StError> {
        let text = to_cstring(window_id)?;
        let handle = match root {
            Some(element) => element.require()?,
            None => std::ptr::null_mut(),
        };
        check(unsafe { st_window_set_root(self.handle, text.as_ptr(), handle) },
              "set_window_root")?;
        Ok(())
    }

    /// 窗口状态（JSON 文本）。
    pub fn window_state(&self, window_id: &str) -> Result<String, StError> {
        let text = to_cstring(window_id)?;
        let mut buffer = vec![0i8; 4096];
        let code = unsafe {
            st_window_state(self.handle, text.as_ptr(), buffer.as_mut_ptr(), buffer.len() as i32)
        };
        check(code, "window_state")?;
        Ok(c_string_to_string(buffer.as_ptr()))
    }

    /// 该窗口是否请求关闭。
    pub fn window_close_requested(&self, window_id: &str) -> Result<bool, StError> {
        let text = to_cstring(window_id)?;
        Ok(unsafe { st_window_close_requested(self.handle, text.as_ptr()) } == 1)
    }
}
