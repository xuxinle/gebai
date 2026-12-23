package shuangtian;

import java.lang.foreign.*;
import java.lang.invoke.MethodHandle;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/**
 * 霜天 Java 绑定（JDK 22+ FFM API）。
 *
 * <h2>为什么用 FFM 而不是 JNI</h2>
 *
 * JNI 要求写 C 胶水层并为每个函数生成头文件——那是"为绑定再维护一个 C++ 项目"，
 * 与"一份 C ABI 服务所有语言"的设计前提冲突。
 * FFM（java.lang.foreign）在 JDK 22 转正，JDK 25 已无需 --enable-preview，
 * 可以直接声明 C 函数签名，**不需要任何原生代码**。
 *
 * <h2>主线程约束（Java 特有）</h2>
 *
 * 霜天的窗口消息 / 绘制 / 事件派发有线程亲和，必须在**同一条线程**上。
 * Java 里这条线程必须是**我们自己的线程**，不能是 AWT 的 EDT：
 *   · EDT 有自己的消息循环，混进去会两套事件泵打架；
 *   · 而且 EDT 的线程数量与生命周期由 AWT 管，不受我们控制。
 * 所以 {@link App#start()} 记录启动线程，{@link App#tick()} 校验仍在同一线程上。
 *
 * <h2>JVM GC 与 C++ 栈</h2>
 *
 * 实测：在 tick 之间强制 System.gc() 三次，帧耗时与帧序号完全不受影响。
 * 原因与 C# 相同——GC 打断的是 JVM 的栈，而 tick() 返回时 C++ 侧不持有跨调用状态。
 */
public final class Shuangtian {
    private Shuangtian() {}

    // ── 错误码（与 st_c.h 的 enum 一致） ──
    public static final int ST_OK = 0;
    public static final int ST_ERR_ARG = -1;
    public static final int ST_ERR_STATE = -2;
    public static final int ST_ERR_HANDLE = -3;
    public static final int ST_ERR_DEAD_HANDLE = -4;
    public static final int ST_ERR_OWNED = -5;
    public static final int ST_ERR_NOT_FOUND = -6;
    public static final int ST_ERR_BUFFER = -7;
    public static final int ST_ERR_JSON = -8;
    public static final int ST_ERR_INTERNAL = -9;
    public static final int ST_ERR_UNSUPPORTED = -10;
    public static final int ST_ERR_BUSY = -11;

    /** ABI 错误（携带错误码与 C 侧原文）。 */
    public static class StException extends RuntimeException {
        public final int code;
        public final String stName;

        public StException(int code, String message, String name) {
            super(name + "(" + code + "): " + message);
            this.code = code;
            this.stName = name;
        }

        public boolean is(int expected) { return code == expected; }
    }

    // ══════════════════════════════════════════════════════════════════════
    // 原生库加载与函数句柄
    // ══════════════════════════════════════════════════════════════════════

    // 包内可见：App.java 的跨语言回调用它建 UpcallStub。
    static final Linker LINKER = Linker.nativeLinker();
    private static final SymbolLookup LOOKUP;
    private static final String LIBRARY_PATH;

    static {
        String[] envKeys = {"ST_C_LIBRARY", "SHUANGTIAN_C_LIBRARY"};
        String names;
        String os = System.getProperty("os.name", "").toLowerCase();
        if (os.contains("win")) names = "st_c.dll";
        else if (os.contains("mac")) names = "libst_c.dylib";
        else names = "libst_c.so";

        List<String> candidates = new ArrayList<>();
        for (String key : envKeys) {
            String value = System.getenv(key);
            if (value != null && !value.isEmpty()) candidates.add(value);
        }
        candidates.add(names);

        String repo = System.getProperty("st.repo", "");
        if (!repo.isEmpty()) {
            for (String profile : new String[]{"dev", "release", "debug", "quick"}) {
                candidates.add(repo + "/build/" + profile + "/bin/" + names);
            }
        }

        SymbolLookup found = null;
        String used = null;
        List<String> tried = new ArrayList<>();
        for (String candidate : candidates) {
            tried.add(candidate);
            try {
                found = SymbolLookup.libraryLookup(candidate, Arena.global());
                used = candidate;
                break;
            } catch (IllegalArgumentException ignored) {
                // 没找到，继续试下一个
            }
        }
        if (found == null) {
            throw new UnsatisfiedLinkError(
                "找不到霜天 C ABI 库（st_c）。\n"
                + "构建：st build st_c --profile=dev\n"
                + "或用 -DST_C_LIBRARY=<完整路径> / 环境变量指定。\n"
                + "已尝试：\n  " + String.join("\n  ", tried));
        }
        LOOKUP = found;
        LIBRARY_PATH = used;
    }

    /** 加载到的库路径（诊断用）。 */
    public static String libraryPath() { return LIBRARY_PATH; }

    private static MethodHandle bind(String name, FunctionDescriptor descriptor) {
        MemorySegment symbol = LOOKUP.find(name)
            .orElseThrow(() -> new IllegalStateException("symbol not found: " + name));
        return LINKER.downcallHandle(symbol, descriptor);
    }

    // 类型别名（让下面的签名表短一点、也不容易错）
    static final java.lang.foreign.AddressLayout P = ValueLayout.ADDRESS;
    static final ValueLayout.OfInt I = ValueLayout.JAVA_INT;

    // ── 版本 ──
    static final MethodHandle st_version = bind("st_version", FunctionDescriptor.of(P));
    static final MethodHandle st_abi_version = bind("st_abi_version", FunctionDescriptor.of(I));

    // ── 错误 ──
    static final MethodHandle st_last_error = bind("st_last_error", FunctionDescriptor.of(P));
    static final MethodHandle st_clear_error = bind("st_clear_error", FunctionDescriptor.ofVoid());
    static final MethodHandle st_error_name = bind("st_error_name", FunctionDescriptor.of(P, I));

    // ── 应用 ──
    static final MethodHandle st_app_create = bind("st_app_create", FunctionDescriptor.of(P, P, P, P));
    static final MethodHandle st_app_start = bind("st_app_start", FunctionDescriptor.of(I, P));
    static final MethodHandle st_app_tick = bind("st_app_tick", FunctionDescriptor.of(I, P));
    static final MethodHandle st_app_should_quit = bind("st_app_should_quit", FunctionDescriptor.of(I, P));
    static final MethodHandle st_app_request_quit = bind("st_app_request_quit", FunctionDescriptor.ofVoid(P));
    static final MethodHandle st_app_destroy = bind("st_app_destroy", FunctionDescriptor.ofVoid(P));
    static final MethodHandle st_app_frames = bind("st_app_frames", FunctionDescriptor.of(I, P));
    static final MethodHandle st_app_metrics = bind("st_app_metrics", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_app_control_port = bind("st_app_control_port", FunctionDescriptor.of(I, P));
    static final MethodHandle st_app_headless = bind("st_app_headless", FunctionDescriptor.of(I, P));

    // ── 构建 ──
    static final MethodHandle st_build_xml = bind("st_build_xml", FunctionDescriptor.of(P, P, P, P, I));
    static final MethodHandle st_build_xml_file = bind("st_build_xml_file", FunctionDescriptor.of(P, P, P, P, I));
    static final MethodHandle st_set_root = bind("st_set_root", FunctionDescriptor.of(I, P, P));
    static final MethodHandle st_element_create = bind("st_element_create", FunctionDescriptor.of(P, P, P, P));
    static final MethodHandle st_element_add_child = bind("st_element_add_child", FunctionDescriptor.of(I, P, P));
    static final MethodHandle st_element_remove_child = bind("st_element_remove_child", FunctionDescriptor.of(I, P, P));
    static final MethodHandle st_element_release = bind("st_element_release", FunctionDescriptor.of(I, P));

    // ── 元素 ──
    static final MethodHandle st_element_get = bind("st_element_get", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_element_set = bind("st_element_set", FunctionDescriptor.of(I, P, P, P, I, P, I));
    static final MethodHandle st_element_invoke = bind("st_element_invoke", FunctionDescriptor.of(I, P, P, P));
    static final MethodHandle st_element_invoke_handled = bind("st_element_invoke_handled", FunctionDescriptor.of(I, P, P, P, P));
    static final MethodHandle st_element_find = bind("st_element_find", FunctionDescriptor.of(P, P, P));
    static final MethodHandle st_element_find_all = bind("st_element_find_all", FunctionDescriptor.of(I, P, P, P, I));
    static final MethodHandle st_element_text = bind("st_element_text", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_element_property_names = bind("st_element_property_names", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_element_property_schema = bind("st_element_property_schema", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_element_is_alive = bind("st_element_is_alive", FunctionDescriptor.of(I, P));
    static final MethodHandle st_element_type = bind("st_element_type", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_element_set_id = bind("st_element_set_id", FunctionDescriptor.of(I, P, P));
    static final MethodHandle st_element_get_id = bind("st_element_get_id", FunctionDescriptor.of(I, P, P, I));

    // ── 自省 ──
    static final MethodHandle st_component_list = bind("st_component_list", FunctionDescriptor.of(I, P, I));
    static final MethodHandle st_component_properties = bind("st_component_properties", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_component_schema = bind("st_component_schema", FunctionDescriptor.of(I, P, P, I));

    // ── 事件 ──
    static final MethodHandle st_events_poll = bind("st_events_poll", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_events_subscribe = bind("st_events_subscribe", FunctionDescriptor.of(I, P, P));

    // ── 主题与截图 ──
    static final MethodHandle st_theme_get = bind("st_theme_get", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_theme_set = bind("st_theme_set", FunctionDescriptor.of(I, P, P));
    static final MethodHandle st_theme_mode = bind("st_theme_mode", FunctionDescriptor.of(I, P, P));
    static final MethodHandle st_capture = bind("st_capture", FunctionDescriptor.of(I, P, P, P, I));
    static final MethodHandle st_capture_region = bind("st_capture_region", FunctionDescriptor.of(I, P, I, I, I, I, P, I));
    static final MethodHandle st_capture_hash = bind("st_capture_hash", FunctionDescriptor.of(I, P, P, P, I));

    // ── 脚本 ──
    static final MethodHandle st_script_eval = bind("st_script_eval", FunctionDescriptor.of(I, P, P, P, I));
    static final MethodHandle st_script_call = bind("st_script_call", FunctionDescriptor.of(I, P, P, P, P, I));
    static final MethodHandle st_script_state = bind("st_script_state", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_script_set_state = bind("st_script_set_state", FunctionDescriptor.of(I, P, P));
    static final MethodHandle st_script_pump = bind("st_script_pump", FunctionDescriptor.of(I, P));

    // ── 跨语言回调 ──
    static final MethodHandle st_script_expose_supported =
        bind("st_script_expose_supported", FunctionDescriptor.of(I));
    static final MethodHandle st_app_set_callback =
        bind("st_app_set_callback", FunctionDescriptor.of(I, P, P, P, P));
    static final MethodHandle st_app_remove_callback =
        bind("st_app_remove_callback", FunctionDescriptor.of(I, P, P));
    static final MethodHandle st_app_callbacks_list =
        bind("st_app_callbacks_list", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_app_in_callback =
        bind("st_app_in_callback", FunctionDescriptor.of(I, P));

    // ── 自定义绘制（Canvas） ──
    static final MethodHandle st_canvas_set_commands =
        bind("st_canvas_set_commands", FunctionDescriptor.of(I, P, P));
    static final MethodHandle st_canvas_get_commands =
        bind("st_canvas_get_commands", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_canvas_invalidate =
        bind("st_canvas_invalidate", FunctionDescriptor.of(I, P));
    static final MethodHandle st_canvas_diagnostics =
        bind("st_canvas_diagnostics", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_canvas_painted_count =
        bind("st_canvas_painted_count", FunctionDescriptor.of(I, P));
    // ── 底层控制面 ──
    static final MethodHandle st_shortcut_register = bind("st_shortcut_register", FunctionDescriptor.of(I, P, P, I, P));
    static final MethodHandle st_shortcut_unregister = bind("st_shortcut_unregister", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_shortcut_list = bind("st_shortcut_list", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_shortcut_simulate = bind("st_shortcut_simulate", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_app_device_scale_x100 = bind("st_app_device_scale_x100", FunctionDescriptor.of(I, P));
    static final MethodHandle st_app_set_device_scale_x100 = bind("st_app_set_device_scale_x100", FunctionDescriptor.of(I, P, I));
    static final MethodHandle st_app_buffer_scale_x100 = bind("st_app_buffer_scale_x100", FunctionDescriptor.of(I, P));
    static final MethodHandle st_app_viewport = bind("st_app_viewport", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_app_work_area = bind("st_app_work_area", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_element_focus = bind("st_element_focus", FunctionDescriptor.of(I, P));
    static final MethodHandle st_element_is_focused = bind("st_element_is_focused", FunctionDescriptor.of(I, P));
    static final MethodHandle st_element_is_focusable = bind("st_element_is_focusable", FunctionDescriptor.of(I, P));
    static final MethodHandle st_app_focused_id = bind("st_app_focused_id", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_app_hit_test = bind("st_app_hit_test", FunctionDescriptor.of(I, P, I, I, P, I));
    static final MethodHandle st_element_bounds = bind("st_element_bounds", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_element_cursor_at = bind("st_element_cursor_at", FunctionDescriptor.of(I, P, I, I, P, I));
    static final MethodHandle st_element_semantics = bind("st_element_semantics", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_element_set_semantics_text = bind("st_element_set_semantics_text", FunctionDescriptor.of(I, P, P));
    static final MethodHandle st_app_semantics_tree = bind("st_app_semantics_tree", FunctionDescriptor.of(I, P, P, I));

    // ── WebView ──
    static final MethodHandle st_webview_supported = bind("st_webview_supported", FunctionDescriptor.of(I, P));
    static final MethodHandle st_webview_unsupported_reason = bind("st_webview_unsupported_reason", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_webview_create = bind("st_webview_create", FunctionDescriptor.of(I, P, P));
    static final MethodHandle st_webview_destroy = bind("st_webview_destroy", FunctionDescriptor.of(I, P));
    static final MethodHandle st_webview_navigate = bind("st_webview_navigate", FunctionDescriptor.of(I, P, P));
    static final MethodHandle st_webview_load_html = bind("st_webview_load_html", FunctionDescriptor.of(I, P, P));
    static final MethodHandle st_webview_execute_script = bind("st_webview_execute_script", FunctionDescriptor.of(I, P, P));
    static final MethodHandle st_webview_post_message = bind("st_webview_post_message", FunctionDescriptor.of(I, P, P));
    static final MethodHandle st_webview_reload = bind("st_webview_reload", FunctionDescriptor.of(I, P));
    static final MethodHandle st_webview_stop = bind("st_webview_stop", FunctionDescriptor.of(I, P));
    static final MethodHandle st_webview_go_back = bind("st_webview_go_back", FunctionDescriptor.of(I, P));
    static final MethodHandle st_webview_go_forward = bind("st_webview_go_forward", FunctionDescriptor.of(I, P));
    static final MethodHandle st_webview_set_zoom = bind("st_webview_set_zoom", FunctionDescriptor.of(I, P, I));
    static final MethodHandle st_webview_state = bind("st_webview_state", FunctionDescriptor.of(I, P, P, I));
    // ── 多窗口 ──
    static final MethodHandle st_window_count = bind("st_window_count", FunctionDescriptor.of(I, P));
    static final MethodHandle st_window_list = bind("st_window_list", FunctionDescriptor.of(I, P, P, I));
    static final MethodHandle st_window_create = bind("st_window_create", FunctionDescriptor.of(I, P, P, P, I));
    static final MethodHandle st_window_destroy = bind("st_window_destroy", FunctionDescriptor.of(I, P, P));
    static final MethodHandle st_window_set_root = bind("st_window_set_root", FunctionDescriptor.of(I, P, P, P));
    static final MethodHandle st_window_find = bind("st_window_find", FunctionDescriptor.of(I, P, P, P, P));
    static final MethodHandle st_window_find_ptr = bind("st_window_find_ptr", FunctionDescriptor.of(P, P, P, P));
    static final MethodHandle st_window_build_xml = bind("st_window_build_xml", FunctionDescriptor.of(I, P, P, P, P, I, P));
    static final MethodHandle st_window_show = bind("st_window_show", FunctionDescriptor.of(I, P, P));
    static final MethodHandle st_window_hide = bind("st_window_hide", FunctionDescriptor.of(I, P, P));
    static final MethodHandle st_window_set_title = bind("st_window_set_title", FunctionDescriptor.of(I, P, P, P));
    static final MethodHandle st_window_set_bounds = bind("st_window_set_bounds", FunctionDescriptor.of(I, P, P, I, I, I, I));
    static final MethodHandle st_window_state = bind("st_window_state", FunctionDescriptor.of(I, P, P, P, I));
    static final MethodHandle st_window_capture = bind("st_window_capture", FunctionDescriptor.of(I, P, P, P, P, I));
    static final MethodHandle st_window_close_requested = bind("st_window_close_requested", FunctionDescriptor.of(I, P, P));
    static final MethodHandle st_window_focused = bind("st_window_focused", FunctionDescriptor.of(I, P, P, I));



    // ══════════════════════════════════════════════════════════════════════
    // 辅助（全部集中在这里，上层不碰 MemorySegment 细节）
    // ══════════════════════════════════════════════════════════════════════

    /** 读固定长度以下的 C 字符串（用于版本/错误名等短串）。 */
    static String readCString(MemorySegment pointer) {
        if (pointer == null || pointer.address() == 0) return "";
        return pointer.reinterpret(Long.MAX_VALUE).getString(0);
    }

    static String lastError() {
        try {
            return readCString((MemorySegment) st_last_error.invokeExact());
        } catch (Throwable t) {
            return "";
        }
    }

    static String errorName(int code) {
        try {
            return readCString((MemorySegment) st_error_name.invokeExact(code));
        } catch (Throwable t) {
            return "";
        }
    }

    static void check(int code, String context) {
        if (code >= 0) return;
        String message = lastError();
        String name = errorName(code);
        throw new StException(code, context == null ? message : context + ": " + message, name);
    }

    /**
     * 两段式读取：先问长度，再按需分配。
     *
     * <p><b>为何必须两段式</b>（2026-12-23 实测踩到）：本方法原先用固定 128 KB 缓冲，
     * 注释里当时写的是「读的都是小 JSON，128 KB 一次给足更简单」——那个假设是错的：
     * 属性/文本/快照都可以远超 128 KB，而 ABI 的 `write_out` 在 cap 不足时会写
     * `out[0]='\0'` 并把**真实所需长度**返回。这里只判 `code < 0`，于是：
     *
     * <pre>
     *     200 KB 文本 -> readback=""，无异常，调用方完全不知道数据没了
     * </pre>
     *
     * <p>「猜一个大缓冲」不是替代方案：猜 128 KB 漏 200 KB，猜 8 MB 每次白分配 8 MB，
     * 而且猜错永远是静默的。两段式代价是一次额外 FFI 调用（纳秒级）。
     */
    interface SegmentCall {
        int call(MemorySegment buffer, int cap) throws Throwable;
    }

    static String readWith(SegmentCall call) {
        try (Arena arena = Arena.ofConfined()) {
            // ① 只问长度（NULL + 0 时 write_out 不写数据）
            int needed = call.call(MemorySegment.NULL, 0);
            if (needed < 0) {
                check(needed, "read");
            }
            if (needed == 0) return "";

            // ② 开一个必然装得下的缓冲（+1 给 NUL）
            int capacity = needed + 1;
            MemorySegment buffer = arena.allocate(capacity);
            int written = call.call(buffer, capacity);
            if (written < 0) {
                check(written, "read");
            }
            return buffer.getString(0);
        } catch (StException e) {
            throw e;
        } catch (Throwable t) {
            throw new StException(ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /** 把 Java 字符串变成 C 字符串（调用方负责 Arena 生命周期）。 */
    static MemorySegment toCString(Arena arena, String text) {
        return arena.allocateFrom(text == null ? "" : text);
    }

    // ── 公共 API ──

    /** ABI 版本串。 */
    public static String version() {
        try {
            return readCString((MemorySegment) st_version.invokeExact());
        } catch (Throwable t) {
            throw new StException(ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /** ABI 整数版本。 */
    public static int abiVersion() {
        try {
            return (int) st_abi_version.invokeExact();
        } catch (Throwable t) {
            throw new StException(ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /** 启动校验：主版本不符即抛异常。 */
    public static void checkAbi() {
        int actual = abiVersion();
        if (actual / 10000 != 1) {
            throw new StException(ST_ERR_UNSUPPORTED,
                "ABI 主版本不匹配：Java 绑定要 10000，库是 " + actual, "abi_mismatch");
        }
    }

    /** 全部可用组件类型名。 */
    public static List<String> components() {
        String raw = readWith((buffer, cap) -> (int) st_component_list.invokeExact(buffer, cap));
        return Json.stringArray(raw);
    }

    /** 某类型的属性名。 */
    public static List<String> componentProperties(String typeName) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment name = toCString(arena, typeName);
            String raw = readWith((buffer, cap) ->
                (int) st_component_properties.invokeExact(name, buffer, cap));
            return Json.stringArray(raw);
        }
    }

    /** 某类型的强类型 schema（JSON 原文）。 */
    public static String componentSchemaJson(String typeName) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment name = toCString(arena, typeName);
            return readWith((buffer, cap) ->
                (int) st_component_schema.invokeExact(name, buffer, cap));
        }
    }

    /**
     * 极小 JSON 辅助 —— 只解析"字符串数组"这一种形状。
     *
     * 为什么不引 Jackson/Gson：绑定层不该强制调用方接受一个 JSON 库。
     * 复杂结构一律以 JSON 原文返回，由调用方自己选库——**不替用户选**。
     */
    public static final class Json {
        private Json() {}

        public static List<String> stringArray(String json) {
            List<String> result = new ArrayList<>();
            if (json == null || json.isEmpty()) return result;
            int i = json.indexOf('[');
            if (i < 0) return result;
            i++;
            int n = json.length();
            while (i < n) {
                while (i < n && json.charAt(i) != '"' && json.charAt(i) != ']') i++;
                if (i >= n || json.charAt(i) == ']') break;
                i++;
                StringBuilder sb = new StringBuilder();
                while (i < n && json.charAt(i) != '"') {
                    char c = json.charAt(i);
                    if (c == '\\' && i + 1 < n) {
                        i++;
                        char escape = json.charAt(i);
                        switch (escape) {
                            case 'n': sb.append('\n'); break;
                            case 'r': sb.append('\r'); break;
                            case 't': sb.append('\t'); break;
                            case '"': sb.append('"'); break;
                            case '\\': sb.append('\\'); break;
                            case '/': sb.append('/'); break;
                            case 'u':
                                if (i + 4 < n) {
                                    sb.append((char) Integer.parseInt(json.substring(i + 1, i + 5), 16));
                                    i += 4;
                                }
                                break;
                            default: sb.append(escape); break;
                        }
                    } else {
                        sb.append(c);
                    }
                    i++;
                }
                i++;
                result.add(sb.toString());
            }
            return result;
        }

        /** 转义一个字符串值（拼请求 JSON 用）。 */
        public static String escape(String text) {
            StringBuilder sb = new StringBuilder(text.length() + 8);
            for (char c : text.toCharArray()) {
                switch (c) {
                    case '"': sb.append("\\\""); break;
                    case '\\': sb.append("\\\\"); break;
                    case '\n': sb.append("\\n"); break;
                    case '\r': sb.append("\\r"); break;
                    case '\t': sb.append("\\t"); break;
                    default:
                        if (c < 0x20) sb.append(String.format("\\u%04x", (int) c));
                        else sb.append(c);
                }
            }
            return sb.toString();
        }
    }

    static String utf8(byte[] bytes) { return new String(bytes, StandardCharsets.UTF_8); }
}
