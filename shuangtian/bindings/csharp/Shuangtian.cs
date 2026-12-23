// 霜天 C# 绑定 —— 惯用封装层。
//
// 设计取向与 Python 绑定一致：C# 侧只负责**业务**，UI 用 XML 描述。
// 所以 API 面刻意窄：App / Element / AppOptions。**没有** 84 个组件的类。
//
// 与 Python 版的三个差异（都是语言特性带来的，不是 ABI 差异）：
//   1. IDisposable —— C# 有确定性析构，比 Python 的 __del__ 可靠；
//   2. 索引器 + 属性 —— `el.Text` 比 `el.text` 更符合 C# 习惯；
//   3. 强类型异常 —— StException 带 Code/StName，可用 catch 分流。
//
// C# 5 兼容：本文件同样避开 $"" / => / nameof / ?.（见 Native.cs 的说明）。

using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

namespace Shuangtian
{
    /// <summary>应用启动选项。</summary>
    public sealed class AppOptions
    {
        public int Width { get; set; }
        public int Height { get; set; }
        public bool Headless { get; set; }
        public string Title { get; set; }
        public float Scale { get; set; }
        public string Renderer { get; set; }
        public string Theme { get; set; }
        public bool EnableScript { get; set; }
        public bool FillWorkArea { get; set; }
        public bool Decorations { get; set; }
        public string ScreenshotDir { get; set; }

        public AppOptions()
        {
            Width = 1280;
            Height = 720;
            Headless = false;
            Title = "";
            Scale = 0f;
            Renderer = "";
            Theme = "";
            EnableScript = false;
            FillWorkArea = true;
            Decorations = false;
            ScreenshotDir = "";
        }

        internal string ToJson()
        {
            // 手写 JSON（C# 5 没有 System.Text.Json，引 Newtonsoft 又不该是绑定层的负担）。
            // 只拼固定几个键，转义交给 Escape。
            StringBuilder sb = new StringBuilder();
            sb.Append("{");
            sb.Append("\"width\":").Append(Width).Append(",");
            sb.Append("\"height\":").Append(Height).Append(",");
            sb.Append("\"headless\":").Append(Headless ? "true" : "false").Append(",");
            sb.Append("\"fill_work_area\":").Append(FillWorkArea ? "true" : "false").Append(",");
            sb.Append("\"decorations\":").Append(Decorations ? "true" : "false").Append(",");
            sb.Append("\"enable_script\":").Append(EnableScript ? "true" : "false");
            // 只在非默认时下发，让 C 侧的默认值继续生效（避免两处默认值漂移）
            if (!string.IsNullOrEmpty(Title))
                sb.Append(",\"title\":\"").Append(Escape(Title)).Append("\"");
            if (Scale != 0f)
                sb.Append(",\"scale\":").Append(Scale.ToString(System.Globalization.CultureInfo.InvariantCulture));
            if (!string.IsNullOrEmpty(Renderer))
                sb.Append(",\"renderer\":\"").Append(Escape(Renderer)).Append("\"");
            if (!string.IsNullOrEmpty(Theme))
                sb.Append(",\"theme\":\"").Append(Escape(Theme)).Append("\"");
            if (!string.IsNullOrEmpty(ScreenshotDir))
                sb.Append(",\"screenshot_dir\":\"").Append(Escape(ScreenshotDir)).Append("\"");
            sb.Append("}");
            return sb.ToString();
        }

        internal static string Escape(string text)
        {
            StringBuilder sb = new StringBuilder(text.Length + 8);
            foreach (char c in text)
            {
                switch (c)
                {
                    case '"': sb.Append("\\\""); break;
                    case '\\': sb.Append("\\\\"); break;
                    case '\n': sb.Append("\\n"); break;
                    case '\r': sb.Append("\\r"); break;
                    case '\t': sb.Append("\\t"); break;
                    default:
                        if (c < 0x20) sb.AppendFormat("\\u{0:x4}", (int)c);
                        else sb.Append(c);
                        break;
                }
            }
            return sb.ToString();
        }
    }

    /// <summary>一个界面元素的句柄（IDisposable：确定性释放）。</summary>
    public sealed class Element : IDisposable
    {
        private IntPtr _handle;
        private App _app;
        private bool _owned;

        internal Element(IntPtr handle, App app, bool owned)
        {
            _handle = handle;
            _app = app;
            _owned = owned;
        }

        internal IntPtr Handle { get { return _handle; } }

        /// <summary>句柄是否仍有效（不解引用，销毁后也可安全查询）。</summary>
        public bool Alive
        {
            get { return _handle != IntPtr.Zero && Native.st_element_is_alive(_handle) == 1; }
        }

        internal IntPtr Require()
        {
            if (_handle == IntPtr.Zero)
                throw new StException(StError.Handle, "element handle is null", "handle");
            if (Native.st_element_is_alive(_handle) != 1)
                throw new StException(
                    StError.DeadHandle,
                    "element handle is dead (already released or transferred to a tree)",
                    "dead_handle");
            return _handle;
        }

        // ── 读 ──
        public string Type
        {
            get { return Native.ReadString1(Require(), Native.st_element_type); }
        }

        public string Text
        {
            get { return Native.ReadString1(Require(), Native.st_element_text); }
            set { Set("text", value); }
        }

        public string Id
        {
            get { return Native.ReadString1(Require(), Native.st_element_get_id); }
            set { Native.Check(Native.st_element_set_id(Require(), value), "set_id"); }
        }

        /// <summary>完整快照（JSON 原文）。</summary>
        public string SnapshotJson
        {
            get { return Native.ReadString1(Require(), Native.st_element_get); }
        }

        /// <summary>该元素支持的可写属性名。</summary>
        public string[] PropertyNames
        {
            get
            {
                string json = Native.ReadString1(Require(), Native.st_element_property_names);
                return SimpleJson.StringArray(json);
            }
        }

        /// <summary>
        /// 强类型属性描述（JSON 原文）。
        /// 实测只有 44/84 个组件提供了 schema，其余返回空数组——这不是错误。
        /// </summary>
        public string PropertySchemaJson
        {
            get { return Native.ReadString1(Require(), Native.st_element_property_schema); }
        }

        // ── 写 ──
        /// <summary>设一个属性（名字走字符串，加组件不需要改绑定层）。</summary>
        public Element Set(string name, string value)
        {
            SetJson("{\"" + AppOptions.Escape(name) + "\":\"" + AppOptions.Escape(value) + "\"}");
            return this;
        }

        public Element Set(string name, int value)
        {
            SetJson("{\"" + AppOptions.Escape(name) + "\":" + value + "}");
            return this;
        }

        public Element Set(string name, bool value)
        {
            SetJson("{\"" + AppOptions.Escape(name) + "\":" + (value ? "true" : "false") + "}");
            return this;
        }

        /// <summary>
        /// 批量设属性（JSON）。返回 rejected（被拒属性）文本。
        /// 拼错的属性名会出现在 rejected 里——那是设计取向：不静默吞笔误。
        /// </summary>
        public string SetJson(string propsJson)
        {
            int cap = 8192;
            byte[] changed = new byte[cap];
            byte[] rejected = new byte[cap];
            int code = Native.st_element_set(Require(), propsJson, changed, cap, rejected, cap);
            Native.Check(code, "set");
            LastChangedJson = Decode(changed);
            return Decode(rejected);
        }

        public string LastChangedJson { get; private set; }

        /// <summary>触发动作，返回**元素是否真的处理了**（handled 才是权威答复）。</summary>
        public bool Invoke(string action, string argument)
        {
            int handled;
            int code = Native.st_element_invoke_handled(Require(), action, argument, out handled);
            Native.Check(code, "invoke(" + action + ")");
            return handled == 1;
        }

        public bool Invoke(string action) { return Invoke(action, ""); }

        // ── 树 ──
        public Element AddChild(Element child)
        {
            Native.Check(Native.st_element_add_child(Require(), child.Require()), "add_child");
            child.MarkTransferred();
            return child;
        }

        public void RemoveChild(Element child)
        {
            Native.Check(Native.st_element_remove_child(Require(), child.Require()), "remove_child");
        }

        public Element Find(string selector)
        {
            if (_app == null)
                throw new StException(StError.State, "element has no app context", "state");
            return _app.Find(selector);
        }

        internal void MarkTransferred()
        {
            _owned = false;
            _handle = IntPtr.Zero;
        }



        // ── 焦点 / 几何 / 光标 / 无障碍（元素级） ──

        /// <summary>设键盘焦点。返回 false = 元素不可聚焦（焦点不变）。</summary>
        public bool Focus() { return Native.st_element_focus(Require()) == 1; }

        public bool IsFocused { get { return Native.st_element_is_focused(Require()) == 1; } }
        public bool IsFocusable { get { return Native.st_element_is_focusable(Require()) == 1; } }

        /// <summary>元素在窗口中的矩形（JSON 文本 {x,y,width,height}）。</summary>
        public string Bounds() { return Native.ReadString1(Require(), Native.st_element_bounds); }

        /// <summary>该点应显示的光标语义名（x/y 传 int.MinValue = 元素中心）。</summary>
        public string CursorAt(int x, int y)
        {
            int needed = Native.st_element_cursor_at(Require(), x, y, null, 0);
            if (needed < 0) { Native.Check(needed, "cursor_at"); return string.Empty; }
            if (needed == 0) return string.Empty;
            byte[] buffer = new byte[needed + 1];
            Native.st_element_cursor_at(Require(), x, y, buffer, buffer.Length);
            int length = 0;
            while (length < buffer.Length && buffer[length] != 0) length++;
            return Encoding.UTF8.GetString(buffer, 0, length);
        }

        /// <summary>无障碍语义（JSON 文本 {role,type,text,value,flags}）。</summary>
        public string Semantics() { return Native.ReadString1(Require(), Native.st_element_semantics); }

        /// <summary>设置无障碍描述（读屏念的那句话）。</summary>
        public void SetSemanticsText(string text)
        {
            Native.Check(Native.st_element_set_semantics_text(Require(), text), "set_semantics_text");
        }

        // ── 自定义绘制（Canvas） ──

        /// <summary>设置绘制指令（JSON 数组文本）。</summary>
        /// <remarks>
        /// 单条指令不合法时**跳过并记录诊断**，不影响其余——
        /// 一条笔误不该让整张图空白。用 <see cref="CanvasDiagnostics"/> 查。
        /// </remarks>
        public void SetCommands(string commandsJson)
        {
            Native.Check(Native.st_canvas_set_commands(Require(), commandsJson), "set_commands");
        }

        /// <summary>当前绘制指令（JSON 数组文本）。</summary>
        public string Commands()
        {
            return Native.ReadString1(Require(), Native.st_canvas_get_commands);
        }

        /// <summary>绘制诊断（JSON 数组文本；"[]" = 全部合法）。</summary>
        public string CanvasDiagnostics()
        {
            return Native.ReadString1(Require(), Native.st_canvas_diagnostics);
        }

        /// <summary>标记需要重绘。</summary>
        public void Invalidate()
        {
            Native.Check(Native.st_canvas_invalidate(Require()), "invalidate");
        }

        /// <summary>本帧实际画了多少条指令。</summary>
        public int PaintedCount()
        {
            return Native.st_canvas_painted_count(Require());
        }

        public void Release()
        {
            if (_handle == IntPtr.Zero) return;
            if (!_owned)
                throw new StException(StError.Owned, "element already owned by a tree", "owned");
            Native.Check(Native.st_element_release(_handle), "release");
            _handle = IntPtr.Zero;
        }

        public void Dispose()
        {
            if (_handle != IntPtr.Zero && _owned)
            {
                try { Release(); }
                catch (StException) { /* 退出路径上静默 */ }
            }
        }

        public override string ToString()
        {
            if (_handle == IntPtr.Zero) return "<Element transferred>";
            try { return "<Element " + Type + ">"; }
            catch (StException) { return "<Element dead>"; }
        }

        internal static string DecodePublic(byte[] buffer)
        {
            return Decode(buffer);
        }

        private static string Decode(byte[] buffer)
        {
            int length = 0;
            while (length < buffer.Length && buffer[length] != 0) length++;
            return Encoding.UTF8.GetString(buffer, 0, length);
        }
    }

    /// <summary>一个霜天应用。主循环归 C#。</summary>
    public sealed class App : IDisposable
    {
        // ── 快捷键 ──
        //
        // 快捷键命中**不回调宿主函数**，而是推一条事件进 PollEventsJson()。
        // 这与已有的 On/Pump 同一套用法，宿主不必学第二套机制。

        /// <summary>修饰键位标志（与 RegisterShortcut 的 mods 参数一致）。</summary>
        public const int ModCtrl = 1;
        public const int ModShift = 2;
        public const int ModAlt = 4;
        public const int ModMeta = 8;

        /// <summary>注册全局快捷键。name 是事件里回传的登记名。</summary>

        // ── 多窗口 ──
        //
        // 窗口句柄就是字符串 id（不引入新的不透明类型）：窗口 id 本来就是语言无关的
        // 字符串，跨语言传零成本。主窗口恒为 "main"，且不可销毁——
        // tick 与宿主循环都以它为主轴。

        /// <summary>窗口总数（含主窗口，恒 >= 1）。</summary>
        public int WindowCount() { return Native.st_window_count(_handle); }

        /// <summary>全部窗口 id（主窗口 "main" 在首位）。</summary>
        public string WindowIds() { return Native.ReadString1(_handle, Native.st_window_list); }

        /// <summary>最小的 JSON 字符串转义（窗口 id / 标题用）。</summary>
        /// <remarks>
        /// 不复用 AppOptions.Escape：那是 AppOptions 的私有成员，且它服务的是一组
        /// 已知的配置字段。窗口标题来自调用方，需要独立处理。
        /// </remarks>
        private static string JsonEscape(string text)
        {
            if (string.IsNullOrEmpty(text)) return "";
            StringBuilder sb = new StringBuilder(text.Length + 8);
            foreach (char c in text)
            {
                switch (c)
                {
                    case '"': sb.Append("\\\""); break;
                    case '\\': sb.Append("\\\\"); break;
                    case '\n': sb.Append("\\n"); break;
                    case '\r': sb.Append("\\r"); break;
                    case '\t': sb.Append("\\t"); break;
                    default: sb.Append(c); break;
                }
            }
            return sb.ToString();
        }

        /// <summary>创建子窗口，返回实际使用的 id（windowId 留空时自动命名）。</summary>
        public string CreateWindow(string windowId, string title, int width, int height)
        {
            StringBuilder sb = new StringBuilder();
            sb.Append("{");
            sb.Append("\"id\":\"").Append(JsonEscape(windowId)).Append("\",");
            sb.Append("\"title\":\"").Append(JsonEscape(title)).Append("\",");
            sb.Append("\"width\":").Append(width).Append(",");
            sb.Append("\"height\":").Append(height);
            sb.Append("}");
            // ⚠ st_window_create 返回的是**状态码**（0 = 成功），不是所需长度。
            // 不能走"先探头再读"两段式——按长度口径读会得到空串，
            // 因为成功码恰好是 0（实测踩到）。用固定缓冲一次读完。
            const int capacity = 256;
            byte[] buffer = new byte[capacity];
            int code = Native.st_window_create(_handle, sb.ToString(), buffer, capacity);
            Native.Check(code, "create_window");
            int length = 0;
            while (length < buffer.Length && buffer[length] != 0) length++;
            return Encoding.UTF8.GetString(buffer, 0, length);
        }

        /// <summary>销毁子窗口（主窗口 "main" 不可销毁）。</summary>
        public void DestroyWindow(string windowId)
        {
            Native.Check(Native.st_window_destroy(_handle, windowId), "destroy_window");
        }

        /// <summary>把界面树挂到指定窗口。</summary>
        public void SetWindowRoot(string windowId, Element root)
        {
            IntPtr handle = root == null ? IntPtr.Zero : root.Require();
            Native.Check(Native.st_window_set_root(_handle, windowId, handle), "set_window_root");
        }

        /// <summary>在指定窗口里找元素（找不到返回 null，与 Find 同语义）。</summary>
        public Element WindowFind(string windowId, string selector)
        {
            IntPtr found = Native.st_window_find_ptr(_handle, windowId, selector);
            if (found == IntPtr.Zero) return null;
            return new Element(found, this, false);
        }

        /// <summary>用 XML 在指定窗口里建树。</summary>
        public Element WindowBuildXml(string windowId, string xml)
        {
            IntPtr[] outHandle = new IntPtr[1];
            int code = Native.st_window_build_xml(_handle, windowId, xml, null, 0, outHandle);
            Native.Check(code, "window_build_xml");
            return outHandle[0] == IntPtr.Zero ? null : new Element(outHandle[0], this, false);
        }

        /// <summary>窗口状态（JSON 文本）。</summary>
        public string WindowState(string windowId)
        {
            // 同上：返回状态码而非长度。
            const int capacity = 4096;
            byte[] buffer = new byte[capacity];
            int code = Native.st_window_state(_handle, windowId, buffer, capacity);
            Native.Check(code, "window_state");
            int length = 0;
            while (length < buffer.Length && buffer[length] != 0) length++;
            return Encoding.UTF8.GetString(buffer, 0, length);
        }

        /// <summary>该窗口是否请求关闭（宿主循环据此收尾）。</summary>
        public bool WindowCloseRequested(string windowId)
        {
            return Native.st_window_close_requested(_handle, windowId) == 1;
        }

        /// <summary>当前有键盘焦点的窗口 id（无 = 空串）。</summary>
        public string FocusedWindow() { return Native.ReadString1(_handle, Native.st_window_focused); }

        public void RegisterShortcut(string key, int mods, string name)
        {
            Native.Check(Native.st_shortcut_register(_handle, key, mods, name), "register_shortcut");
        }

        /// <summary>注销快捷键。</summary>
        public void UnregisterShortcut(string key, int mods)
        {
            Native.Check(Native.st_shortcut_unregister(_handle, key, mods), "unregister_shortcut");
        }

        /// <summary>已注册的快捷键（JSON 数组文本）。</summary>
        public string Shortcuts()
        {
            return Native.ReadString1(_handle, Native.st_shortcut_list);
        }

        /// <summary>模拟触发快捷键。返回是否命中。</summary>
        public bool SimulateShortcut(string key, int mods)
        {
            return Native.st_shortcut_simulate(_handle, key, mods) == 1;
        }

        // ── DPI / 视口 ──
        //
        // 对外是 float（1.5 倍），内部走 ABI 的 x100 整数——
        // 用整数是为了消掉跨语言 ABI 的浮点传递差异。

        public double DeviceScale
        {
            get { return Native.st_app_device_scale_x100(_handle) / 100.0; }
        }

        public void SetDeviceScale(double scale)
        {
            Native.Check(Native.st_app_set_device_scale_x100(_handle, (int)Math.Round(scale * 100)),
                "set_device_scale");
        }

        public double BufferScale
        {
            get { return Native.st_app_buffer_scale_x100(_handle) / 100.0; }
        }

        /// <summary>视口尺寸（JSON 文本 {width,height}）。</summary>
        public string Viewport() { return Native.ReadString1(_handle, Native.st_app_viewport); }

        /// <summary>工作区尺寸（JSON 文本）。</summary>
        public string WorkArea() { return Native.ReadString1(_handle, Native.st_app_work_area); }

        /// <summary>当前持有键盘焦点的元素 id（无 = 空串）。</summary>
        public string FocusedId() { return Native.ReadString1(_handle, Native.st_app_focused_id); }

        /// <summary>屏幕坐标处最内层命中的元素 id。未命中 = 空串。</summary>
        public string HitTest(int x, int y)
        {
            int needed = Native.st_app_hit_test(_handle, x, y, null, 0);
            if (needed < 0) { Native.Check(needed, "hit_test"); return string.Empty; }
            if (needed == 0) return string.Empty;
            byte[] buffer = new byte[needed + 1];
            Native.st_app_hit_test(_handle, x, y, buffer, buffer.Length);
            int length = 0;
            while (length < buffer.Length && buffer[length] != 0) length++;
            return Encoding.UTF8.GetString(buffer, 0, length);
        }

        /// <summary>整棵界面树的语义快照（JSON 文本）。</summary>
        public string SemanticsTree() { return Native.ReadString1(_handle, Native.st_app_semantics_tree); }

        // ── WebView ──
        //
        // 全部走「先问 Supported」的模式：不支持时给得出人话原因，
        // 而不是让调用方在面对空白 WebView 时去猜是 HTML 错还是 Runtime 没装。

        /// <summary>本应用能否嵌入 WebView。</summary>
        public bool WebViewSupported() { return Native.st_webview_supported(_handle) == 1; }

        /// <summary>不支持时的原因。</summary>
        public string WebViewUnsupportedReason()
        {
            return Native.ReadString1(_handle, Native.st_webview_unsupported_reason);
        }

        /// <summary>WebView 状态（始终可读；含 supported 与 reason）。</summary>
        public string WebViewState() { return Native.ReadString1(_handle, Native.st_webview_state); }

        public void WebViewCreate(string boundsJson)
        {
            Native.Check(Native.st_webview_create(_handle, boundsJson), "webview_create");
        }

        public void WebViewDestroy() { Native.Check(Native.st_webview_destroy(_handle), "webview_destroy"); }

        public void WebViewNavigate(string url)
        {
            Native.Check(Native.st_webview_navigate(_handle, url), "webview_navigate");
        }

        public void WebViewLoadHtml(string html)
        {
            Native.Check(Native.st_webview_load_html(_handle, html), "webview_load_html");
        }

        public void WebViewExecuteScript(string script)
        {
            Native.Check(Native.st_webview_execute_script(_handle, script), "webview_execute_script");
        }

        public void WebViewPostMessage(string text)
        {
            Native.Check(Native.st_webview_post_message(_handle, text), "webview_post_message");
        }

        public void WebViewReload() { Native.Check(Native.st_webview_reload(_handle), "webview_reload"); }
        public void WebViewStop() { Native.Check(Native.st_webview_stop(_handle), "webview_stop"); }
        public void WebViewGoBack() { Native.Check(Native.st_webview_go_back(_handle), "webview_go_back"); }
        public void WebViewGoForward() { Native.Check(Native.st_webview_go_forward(_handle), "webview_go_forward"); }

        public void WebViewSetZoom(double zoom)
        {
            Native.Check(Native.st_webview_set_zoom(_handle, (int)Math.Round(zoom * 100)),
                "webview_set_zoom");
        }



        private IntPtr _handle;
        private bool _started;
        private string _name;

        /// <summary>最近一次 build_xml* 的建树诊断（JSON 原文）。别忽略它：
        /// 拼错的标签只让界面"少一个按钮"，没有任何其他症状。</summary>
        public string LastBuildReportJson { get; private set; }

        public App(string name, string version, AppOptions options)
        {
            if (options == null) options = new AppOptions();
            _handle = Native.st_app_create(name, version, options.ToJson());
            if (_handle == IntPtr.Zero)
                throw new StException(StError.Internal, Native.LastError(), "internal");
            _name = name;
            LastBuildReportJson = "";
        }

        public App(string name) : this(name, "0.1.0", new AppOptions()) { }
        public App(string name, AppOptions options) : this(name, "0.1.0", options) { }

        // ── 生命周期 ──
        /// <summary>
        /// 建后端 / 装字体 / 开控制通道。
        /// ⚠ 必须在**将要跑主循环的那条线程**上调用。
        /// </summary>
        public App Start()
        {
            if (!_started)
            {
                Native.Check(Native.st_app_start(_handle), "start");
                _started = true;
            }
            return this;
        }

        public int TickOnce()
        {
            Start();
            int frame = Native.st_app_tick(_handle);
            Native.Check(frame, "tick");
            return frame;
        }

        /// <summary>阻塞跑主循环。maxFrames > 0 时跑满即退出（CI 用）。</summary>
        public int Run(int maxFrames, double fps)
        {
            Start();
            int intervalMs = fps > 0 ? (int)(1000.0 / fps) : 0;
            int frames = 0;
            try
            {
                while (!ShouldQuit)
                {
                    TickOnce();
                    frames++;
                    if (maxFrames > 0 && frames >= maxFrames) break;
                    if (intervalMs > 0) System.Threading.Thread.Sleep(intervalMs);
                }
            }
            finally
            {
                Frames = frames;
            }
            return frames;
        }

        public int Run(int maxFrames) { return Run(maxFrames, 60.0); }
        public int Run() { return Run(0, 60.0); }

        public bool ShouldQuit { get { return Native.st_app_should_quit(_handle) == 1; } }
        public void RequestQuit() { Native.st_app_request_quit(_handle); }
        public int Frames { get; private set; }
        public int ControlPort { get { return Native.st_app_control_port(_handle); } }
        public bool Headless { get { return Native.st_app_headless(_handle) == 1; } }
        public string MetricsJson { get { return Native.ReadString1(_handle, Native.st_app_metrics); } }

        public void Destroy()
        {
            if (_handle != IntPtr.Zero)
            {
                Native.st_app_destroy(_handle);
                _handle = IntPtr.Zero;
                _started = false;
            }
        }

        // ── 界面 ──
        public Element BuildXml(string xml)
        {
            byte[] report = new byte[1 << 16];
            IntPtr handle = Native.st_build_xml(_handle, xml, report, report.Length);
            LastBuildReportJson = Element.DecodePublic(report);
            if (handle == IntPtr.Zero)
                throw new StException(StError.Internal, Native.LastError(), "internal");
            return new Element(handle, this, true);
        }

        public Element BuildXmlFile(string path)
        {
            byte[] report = new byte[1 << 16];
            IntPtr handle = Native.st_build_xml_file(_handle, path, report, report.Length);
            LastBuildReportJson = Element.DecodePublic(report);
            if (handle == IntPtr.Zero)
                throw new StException(StError.Internal, Native.LastError(), "internal");
            return new Element(handle, this, true);
        }

        /// <summary>建树诊断是否干净（无未识别标签/属性/无效属性）。</summary>
        public bool BuildClean
        {
            get
            {
                if (string.IsNullOrEmpty(LastBuildReportJson)) return true;
                return LastBuildReportJson.IndexOf("\"clean\":true", StringComparison.Ordinal) >= 0
                    || LastBuildReportJson.IndexOf("\"clean\": true", StringComparison.Ordinal) >= 0;
            }
        }

        public void SetRoot(Element root)
        {
            if (root == null) { Native.Check(Native.st_set_root(_handle, IntPtr.Zero), "set_root"); return; }
            Native.Check(Native.st_set_root(_handle, root.Require()), "set_root");
            root.MarkTransferred();
        }

        /// <summary>按类型名动态建元素（走同一个注册表，加组件不需要改绑定）。</summary>
        public Element Create(string typeName)
        {
            return CreateJson(typeName, null, null);
        }

        public Element CreateJson(string typeName, string propsJson, string elementId)
        {
            IntPtr handle = Native.st_element_create(_handle, typeName, propsJson);
            if (handle == IntPtr.Zero)
                throw new StException(StError.NotFound, Native.LastError(), "not_found");
            Element element = new Element(handle, this, true);
            if (!string.IsNullOrEmpty(elementId))
                Native.Check(Native.st_element_set_id(handle, elementId), "set_id");
            return element;
        }

        // ── 查询 ──
        /// <summary>找首个元素。**找不到返回 null，不抛异常。**</summary>
        public Element Find(string selector)
        {
            IntPtr handle = Native.st_element_find(_handle, selector);
            if (handle == IntPtr.Zero) return null;
            return new Element(handle, this, false);
        }

        public Element[] FindAll(string selector)
        {
            int total = Native.st_element_find_all(_handle, selector, null, 0);
            Native.Check(total, "find_all");
            if (total == 0) return new Element[0];
            IntPtr[] array = new IntPtr[total];
            int written = Native.st_element_find_all(_handle, selector, array, total);
            Native.Check(written, "find_all");
            int count = Math.Min(total, written);
            Element[] result = new Element[count];
            for (int i = 0; i < count; i++)
                result[i] = new Element(array[i], this, false);
            return result;
        }

        // ── 自省 ──
        public static string[] Components()
        {
            return SimpleJson.StringArray(Native.ReadString(Native.st_component_list));
        }

        public static string[] ComponentProperties(string typeName)
        {
            return SimpleJson.StringArray(Native.ReadStringS(typeName, Native.st_component_properties));
        }

        public static string ComponentSchemaJson(string typeName)
        {
            return Native.ReadStringS(typeName, Native.st_component_schema);
        }

        // ── 主题 ──
        public void ThemeMode(string mode) { Native.Check(Native.st_theme_mode(_handle, mode), "theme_mode"); }
        public string ThemeJson { get { return Native.ReadString1(_handle, Native.st_theme_get); } }

        // ── 截图 ──
        public string Capture() { return CaptureWith(null); }

        /// <summary>st_capture 有第二个参数 args_json，签名与单参读取器不同，单独包一层。</summary>
        private string CaptureWith(string argsJson)
        {
            int needed = Native.st_capture(_handle, argsJson, null, 0);
            if (needed < 0) { Native.Check(needed, "capture"); return string.Empty; }
            if (needed == 0) return string.Empty;
            byte[] buffer = new byte[needed + 1];
            int written = Native.st_capture(_handle, argsJson, buffer, buffer.Length);
            if (written < 0) { Native.Check(written, "capture"); return string.Empty; }
            int length = 0;
            while (length < buffer.Length && buffer[length] != 0) length++;
            return Encoding.UTF8.GetString(buffer, 0, length);
        }

        public string CaptureRegion(int x, int y, int width, int height)
        {
            return Native.ReadString(_handle, x, y, width, height, Native.st_capture_region);
        }

        public string CaptureHash()
        {
            int needed = Native.st_capture_hash(_handle, null, null, 0);
            if (needed < 0) { Native.Check(needed, "capture_hash"); return string.Empty; }
            if (needed == 0) return string.Empty;
            byte[] buffer = new byte[needed + 1];
            int written = Native.st_capture_hash(_handle, null, buffer, buffer.Length);
            if (written < 0) { Native.Check(written, "capture_hash"); return string.Empty; }
            int length = 0;
            while (length < buffer.Length && buffer[length] != 0) length++;
            return Encoding.UTF8.GetString(buffer, 0, length);
        }

        // ── 事件（UI 回调宿主代码的通道） ──
        //
        // 设计取向与其他绑定一致：**不用跨语言函数指针回调**，用「轮询 + 分派」。
        // 理由见 bindings/README.md 的「为什么不做真回调」。
        //
        // 用法：
        //     app.On("click", "#save", e => Save());
        //     while (!app.ShouldQuit) { app.TickOnce(); app.Pump(); }

        private readonly Dictionary<string, List<KeyValuePair<string, Action<string>>>> _handlers =
            new Dictionary<string, List<KeyValuePair<string, Action<string>>>>();

        /// <summary>最近一次队列溢出丢弃的条数（0 = 没丢）。</summary>
        public int LastDropped { get; private set; }

        /// <summary>取一批待处理事件（JSON 原文）。</summary>
        public string PollEventsJson() { return Native.ReadString1(_handle, Native.st_events_poll); }

        /// <summary>只收指定种类的事件（null / 空 = 全部）。在 C 侧过滤，不进队列。</summary>
        public void Subscribe(string[] kinds)
        {
            string json = "";
            if (kinds != null && kinds.Length > 0)
            {
                StringBuilder sb = new StringBuilder("[");
                for (int i = 0; i < kinds.Length; i++)
                {
                    if (i > 0) sb.Append(',');
                    sb.Append('"').Append(AppOptions.Escape(kinds[i])).Append('"');
                }
                sb.Append(']');
                json = sb.ToString();
            }
            Native.Check(Native.st_events_subscribe(_handle, json), "subscribe");
        }

        /// <summary>注册事件处理器。selector 与 Find 同语法；写 "*" 表示不过滤。</summary>
        public void On(string kind, string selector, Action<string> handler)
        {
            List<KeyValuePair<string, Action<string>>> list;
            if (!_handlers.TryGetValue(kind, out list))
            {
                list = new List<KeyValuePair<string, Action<string>>>();
                _handlers[kind] = list;
            }
            list.Add(new KeyValuePair<string, Action<string>>(selector, handler));
        }

        /// <summary>注销处理器；selector=null 表示该种类全部。返回移除个数。</summary>
        public int Off(string kind, string selector)
        {
            List<KeyValuePair<string, Action<string>>> list;
            if (!_handlers.TryGetValue(kind, out list) || list.Count == 0) return 0;
            if (selector == null)
            {
                int all = list.Count;
                list.Clear();
                return all;
            }
            int before = list.Count;
            list.RemoveAll(delegate(KeyValuePair<string, Action<string>> item) {
                return item.Key == selector;
            });
            return before - list.Count;
        }

        /// <summary>取事件并分派给已注册的处理器，返回处理条数。</summary>
        public int Pump()
        {
            string raw = PollEventsJson();
            LastDropped = 0;
            if (string.IsNullOrEmpty(raw) || raw == "[]") return 0;

            string body = raw;
            // 溢出时 C 侧回的是 {events:[...], dropped:N}——这里拆开，
            // 让调用方只面对「事件列表」一种形状。
            if (raw.TrimStart().StartsWith("{"))
            {
                int eventsIndex = raw.IndexOf("\"events\":", StringComparison.Ordinal);
                if (eventsIndex >= 0)
                {
                    int arrayStart = raw.IndexOf('[', eventsIndex);
                    int arrayEnd = raw.LastIndexOf(']');
                    if (arrayStart >= 0 && arrayEnd > arrayStart)
                        body = raw.Substring(arrayStart, arrayEnd - arrayStart + 1);
                }
                int droppedIndex = raw.IndexOf("\"dropped\":", StringComparison.Ordinal);
                if (droppedIndex >= 0)
                {
                    int valueStart = droppedIndex + 10;
                    int valueEnd = valueStart;
                    while (valueEnd < raw.Length && char.IsDigit(raw[valueEnd])) valueEnd++;
                    int dropped;
                    if (int.TryParse(raw.Substring(valueStart, valueEnd - valueStart), out dropped))
                        LastDropped = dropped;
                }
            }

            int dispatched = 0;
            foreach (string objectText in SplitObjects(body))
            {
                string kind = ExtractString(objectText, "kind");
                string id = ExtractString(objectText, "id");
                string type = ExtractString(objectText, "type");
                List<KeyValuePair<string, Action<string>>> list;
                if (!_handlers.TryGetValue(kind, out list)) continue;
                foreach (KeyValuePair<string, Action<string>> item in list)
                {
                    if (item.Key != "*" && item.Key != id && item.Key != "#" + id && item.Key != type)
                        continue;
                    item.Value(objectText);
                    dispatched++;
                }
            }
            return dispatched;
        }

        /// <summary>带事件分派的主循环。</summary>
        public int RunEvents(int maxFrames, double fps)
        {
            Start();
            int intervalMs = fps > 0 ? (int)(1000.0 / fps) : 0;
            int frames = 0;
            while (!ShouldQuit)
            {
                TickOnce();
                Pump();
                frames++;
                if (maxFrames > 0 && frames >= maxFrames) break;
                if (intervalMs > 0) System.Threading.Thread.Sleep(intervalMs);
            }
            return frames;
        }

        public int RunEvents(int maxFrames) { return RunEvents(maxFrames, 60.0); }
        public int RunEvents() { return RunEvents(0, 60.0); }

        /// <summary>把 JSON 数组切成一个个对象文本（只处理本 ABI 的事件形状）。</summary>
        private static List<string> SplitObjects(string arrayText)
        {
            List<string> result = new List<string>();
            int depth = 0;
            int start = -1;
            bool inString = false;
            for (int i = 0; i < arrayText.Length; i++)
            {
                char c = arrayText[i];
                if (inString)
                {
                    if (c == '\\') { i++; continue; }
                    if (c == '"') inString = false;
                    continue;
                }
                if (c == '"') { inString = true; continue; }
                if (c == '{')
                {
                    if (depth == 0) start = i;
                    depth++;
                }
                else if (c == '}')
                {
                    depth--;
                    if (depth == 0 && start >= 0)
                    {
                        result.Add(arrayText.Substring(start, i - start + 1));
                        start = -1;
                    }
                }
            }
            return result;
        }

        /// <summary>从对象文本里取一个字符串字段（不存在返回空串）。</summary>
        private static string ExtractString(string objectText, string key)
        {
            string needle = "\"" + key + "\":";
            int index = objectText.IndexOf(needle, StringComparison.Ordinal);
            if (index < 0) return "";
            int quote = objectText.IndexOf('"', index + needle.Length);
            if (quote < 0) return "";
            StringBuilder sb = new StringBuilder();
            for (int i = quote + 1; i < objectText.Length; i++)
            {
                char c = objectText[i];
                if (c == '\\' && i + 1 < objectText.Length) { sb.Append(objectText[++i]); continue; }
                if (c == '"') break;
                sb.Append(c);
            }
            return sb.ToString();
        }

        // ── 脚本 ──
        public string ScriptEval(string code)
        {
            return Native.ReadString2(_handle, code, Native.st_script_eval);
        }

        // ── 跨语言回调（JS 当场调 C# 函数并拿到返回值）──
        //
        // 与 On/Pump 的分工：On/Pump 是 UI 事件**推给**宿主（每帧一批，可丢旧事件）；
        // Callback 是 JS **当场调**宿主并等返回值（同步、不丢）。
        // 只有注册过的名字会被回调——未注册的名字在 JS 侧根本不可见。

        /// <summary>
        /// 回调对象的强引用表。
        /// ⚠ 必须留住：委托被 GC 回收后，C 侧持着的就是野指针（最难查的一类崩溃）。
        /// </summary>
        private readonly Dictionary<string, Native.CallbackFn> _callbacks =
            new Dictionary<string, Native.CallbackFn>();

        /// <summary>本 ABI 是否支持真回调。</summary>
        public static bool ExposeSupported() { return Native.st_script_expose_supported() == 1; }

        /// <summary>
        /// 注册一个能被 JS 调用的函数（JS 侧名字是 app.&lt;name&gt;）。
        /// handler 接收 JS 传来的参数数组（JSON 文本），返回要交回 JS 的 JSON 文本。
        /// 抛异常时自动转成 JS 侧可 catch 的错误。
        /// </summary>
        public App Callback(string name, Func<string, string> handler)
        {
            Native.CallbackFn fn = delegate(IntPtr namePtr, IntPtr argsPtr, IntPtr user)
            {
                // 返回给 C 侧的字符串必须由**我们自己**持有直到调用结束；
                // 用静态字段而非局部变量：委托返回后局部会被回收。
                try
                {
                    string argsJson = Native.Utf8(argsPtr);
                    string result = handler(argsJson);
                    return MarshalToNative(result);
                }
                catch (Exception error)
                {
                    // 异常绝不穿 C ABI；用保留键 __error 让 C 侧转成 JS 错误。
                    return MarshalToNative(
                        "{\"__error\":\"" + EscapeJson(error.GetType().Name + ": " + error.Message) + "\"}");
                }
            };
            _callbacks[name] = fn;
            Native.Check(Native.st_app_set_callback(_handle, name, fn, IntPtr.Zero), "callback");
            return this;
        }

        /// <summary>注销一个回调。</summary>
        public void RemoveCallback(string name)
        {
            Native.Check(Native.st_app_remove_callback(_handle, name), "remove_callback");
            _callbacks.Remove(name);
        }

        /// <summary>已注册的回调名。</summary>
        public string[] Callbacks()
        {
            string raw = Native.ReadString1(_handle, Native.st_app_callbacks_list);
            return Native.ParseStringArray(raw);
        }

        /// <summary>当前是否正处在某个回调里。</summary>
        public bool InCallback() { return Native.st_app_in_callback(_handle) == 1; }

        /// <summary>
        /// 把托管字符串转成 C 侧可读的 UTF-8 指针。
        ///
        /// 用 AllocHGlobal + 留到下一次回调才释放：C 侧承诺“用完立即拷贝”，
        /// 但拷贝发生在回调返回**之后**，所以不能在这里释放。
        /// 只保留最后一份（回调是同步串行的，上一份不会再被用）。
        /// </summary>
        private static IntPtr MarshalToNative(string text)
        {
            if (_lastCallbackBuffer != IntPtr.Zero)
            {
                Marshal.FreeHGlobal(_lastCallbackBuffer);
                _lastCallbackBuffer = IntPtr.Zero;
            }
            if (text == null) return IntPtr.Zero;
            byte[] bytes = Encoding.UTF8.GetBytes(text);
            IntPtr buffer = Marshal.AllocHGlobal(bytes.Length + 1);
            Marshal.Copy(bytes, 0, buffer, bytes.Length);
            Marshal.WriteByte(buffer, bytes.Length, 0);
            _lastCallbackBuffer = buffer;
            return buffer;
        }

        private static IntPtr _lastCallbackBuffer = IntPtr.Zero;

        private static string EscapeJson(string text)
        {
            StringBuilder sb = new StringBuilder(text.Length + 8);
            foreach (char c in text)
            {
                switch (c)
                {
                    case '"': sb.Append("\\\""); break;
                    case '\\': sb.Append("\\\\"); break;
                    case '\n': sb.Append("\\n"); break;
                    case '\r': sb.Append("\\r"); break;
                    case '\t': sb.Append("\\t"); break;
                    default: sb.Append(c); break;
                }
            }
            return sb.ToString();
        }

        public string ScriptState() { return Native.ReadString1(_handle, Native.st_script_state); }

        public void Dispose() { Destroy(); }

        public override string ToString()
        {
            return "<App " + _name + " " + (_started ? "started" : "created") + ">";
        }
    }

    /// <summary>
    /// 极小 JSON 辅助（只解析"字符串数组"与"取一个字段"这两种形状）。
    ///
    /// 为什么不引 Newtonsoft / System.Text.Json：
    ///   · 绑定层不该强制调用方接受一个 JSON 库（版本冲突是真实的运维成本）；
    ///   · 我们只需要两种形状：字符串数组、以及"把整个 JSON 原样交给调用方"。
    /// 复杂结构一律以 JSON 原文返回，由调用方用自己喜欢的库解析——**不替用户选**。
    /// </summary>
    public static class SimpleJson
    {
        public static string[] StringArray(string json)
        {
            if (string.IsNullOrEmpty(json)) return new string[0];
            List<string> result = new List<string>();
            int i = 0;
            int n = json.Length;
            // 跳过开头到 '['
            while (i < n && json[i] != '[') i++;
            i++;
            while (i < n)
            {
                // 找下一个引号
                while (i < n && json[i] != '"' && json[i] != ']') i++;
                if (i >= n || json[i] == ']') break;
                i++;  // 越过开引号
                StringBuilder sb = new StringBuilder();
                while (i < n && json[i] != '"')
                {
                    if (json[i] == '\\' && i + 1 < n)
                    {
                        i++;
                        switch (json[i])
                        {
                            case 'n': sb.Append('\n'); break;
                            case 'r': sb.Append('\r'); break;
                            case 't': sb.Append('\t'); break;
                            case '"': sb.Append('"'); break;
                            case '\\': sb.Append('\\'); break;
                            case '/': sb.Append('/'); break;
                            case 'u':
                                if (i + 4 < n)
                                {
                                    int code = Convert.ToInt32(json.Substring(i + 1, 4), 16);
                                    sb.Append((char)code);
                                    i += 4;
                                }
                                break;
                            default: sb.Append(json[i]); break;
                        }
                    }
                    else
                    {
                        sb.Append(json[i]);
                    }
                    i++;
                }
                i++;  // 越过闭引号
                result.Add(sb.ToString());
            }
            return result.ToArray();
        }
    }
}
