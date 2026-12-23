package shuangtian;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.util.ArrayList;
import java.util.List;

import static java.lang.foreign.ValueLayout.JAVA_INT;

/**
 * 一个霜天应用。主循环归 Java。
 *
 * <h2>线程约束（本类最需要读的一段）</h2>
 *
 * {@link #start()} 记录调用它的线程，{@link #tick()} 校验仍在同一线程上。
 * 为什么必须校验：霜天的窗口消息 / 绘制 / 事件派发有线程亲和，
 * 跨线程调用不会报错，而是**静默地什么都不发生**——那种故障最难查。
 * 校验把它变成一条明确的异常。
 *
 * 也**不要**在 AWT 的 EDT 上跑主循环：EDT 有自己的消息泵，两套会互相干扰。
 * 正确做法是自己起一条线程（见 examples 里的用法）。
 */
public final class App implements AutoCloseable {

    /** 应用启动选项。 */
    public static final class Options {
        public int width = 1280;
        public int height = 720;
        public boolean headless = false;
        public String title = "";
        public double scale = 0;
        public String renderer = "";
        public String theme = "";
        public boolean enableScript = false;
        public boolean fillWorkArea = true;
        public boolean decorations = false;
        public String screenshotDir = "";

        String toJson() {
            StringBuilder sb = new StringBuilder("{");
            sb.append("\"width\":").append(width).append(",");
            sb.append("\"height\":").append(height).append(",");
            sb.append("\"headless\":").append(headless).append(",");
            sb.append("\"fill_work_area\":").append(fillWorkArea).append(",");
            sb.append("\"decorations\":").append(decorations).append(",");
            sb.append("\"enable_script\":").append(enableScript);
            // 只在非默认时下发，让 C 侧默认值继续生效（避免两处默认值漂移）
            if (!title.isEmpty()) sb.append(",\"title\":\"").append(Shuangtian.Json.escape(title)).append("\"");
            if (scale != 0) sb.append(",\"scale\":").append(scale);
            if (!renderer.isEmpty()) sb.append(",\"renderer\":\"").append(Shuangtian.Json.escape(renderer)).append("\"");
            if (!theme.isEmpty()) sb.append(",\"theme\":\"").append(Shuangtian.Json.escape(theme)).append("\"");
            if (!screenshotDir.isEmpty()) sb.append(",\"screenshot_dir\":\"").append(Shuangtian.Json.escape(screenshotDir)).append("\"");
            sb.append("}");
            return sb.toString();
        }
    }

    private MemorySegment handle;
    private final String name;
    private boolean started;
    private Thread ownerThread;
    private int frames;
    /** 最近一次 buildXml 的建树诊断（JSON 原文）。别忽略它：拼错标签只让界面少个按钮。 */
    public String lastBuildReportJson = "";

    private App(MemorySegment handle, String name) {
        this.handle = handle;
        this.name = name;
    }

    /** 建应用（尚未启动）。 */
    public static App create(String name, String version, Options options) {
        if (options == null) options = new Options();
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment nameSegment = Shuangtian.toCString(arena, name);
            MemorySegment versionSegment = Shuangtian.toCString(arena, version);
            MemorySegment optionsSegment = Shuangtian.toCString(arena, options.toJson());
            MemorySegment handle = (MemorySegment) Shuangtian.st_app_create.invokeExact(
                nameSegment, versionSegment, optionsSegment);
            if (handle.address() == 0) {
                throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL,
                    Shuangtian.lastError(), "internal");
            }
            // 句柄要活得比 Arena 久（Arena.ofConfined 会在作用域结束时释放）。
            return new App(handle.reinterpret(Long.MAX_VALUE), name);
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public static App create(String name, Options options) { return create(name, "0.1.0", options); }
    public static App createApp(String name) { return create(name, "0.1.0", new Options()); }

    // ── 生命周期 ──

    /** 启动。**必须在将要跑主循环的那条线程上调用**（本方法会记录它）。 */
    public App start() {
        if (started) return this;
        try {
            int code = (int) Shuangtian.st_app_start.invokeExact(handle);
            Shuangtian.check(code, "start");
            started = true;
            ownerThread = Thread.currentThread();
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
        return this;
    }

    /**
     * 校验仍在启动线程上。
     *
     * 为什么不"自动切过去"：霜天的线程亲和是**必须在建窗那条线程上**，
     * 无法从别处切过来。这里只能尽早暴露错误，让调用方改代码。
     */
    private void requireOwnerThread() {
        if (ownerThread != null && Thread.currentThread() != ownerThread) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_STATE,
                "tick() 必须与 start() 在同一条线程上（当前 " + Thread.currentThread().getName()
                + "，启动于 " + ownerThread.getName() + "）。"
                + "霜天的窗口消息与绘制有线程亲和，跨线程调用会静默失效。",
                "state");
        }
    }

    /** 推进一帧，返回帧序号。 */
    public int tickOnce() {
        start();
        requireOwnerThread();
        try {
            int frame = (int) Shuangtian.st_app_tick.invokeExact(handle);
            Shuangtian.check(frame, "tick");
            frames = frame;
            return frame;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /** 阻塞跑主循环。maxFrames &gt; 0 时跑满即退出。 */
    public int run(int maxFrames, double fps) {
        start();
        long intervalMs = fps > 0 ? Math.max(1, Math.round(1000.0 / fps)) : 0;
        int count = 0;
        while (!shouldQuit()) {
            tickOnce();
            count++;
            if (maxFrames > 0 && count >= maxFrames) break;
            if (intervalMs > 0) {
                try {
                    Thread.sleep(intervalMs);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    break;
                }
            }
        }
        frames = count;
        return count;
    }

    public int run(int maxFrames) { return run(maxFrames, 60.0); }
    public int run() { return run(0, 60.0); }

    public boolean shouldQuit() {
        try {
            return ((int) Shuangtian.st_app_should_quit.invokeExact(handle)) == 1;
        } catch (Throwable t) {
            return true;
        }
    }

    public void requestQuit() {
        try {
            Shuangtian.st_app_request_quit.invokeExact(handle);
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public int frames() { return frames; }

    public int controlPort() {
        try {
            return (int) Shuangtian.st_app_control_port.invokeExact(handle);
        } catch (Throwable t) {
            return 0;
        }
    }

    public boolean headless() {
        try {
            return ((int) Shuangtian.st_app_headless.invokeExact(handle)) == 1;
        } catch (Throwable t) {
            return true;
        }
    }

    public String metricsJson() {
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_app_metrics.invokeExact(handle, buffer, cap));
    }

    // ── 界面 ──

    public Element buildXml(String xml) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment xmlSegment = Shuangtian.toCString(arena, xml);
            final String[] reportHolder = new String[1];
            MemorySegment reportBuffer = arena.allocate(1 << 16);
            MemorySegment element = (MemorySegment) Shuangtian.st_build_xml.invokeExact(
                handle, xmlSegment, reportBuffer, (1 << 16));
            lastBuildReportJson = reportBuffer.getString(0);
            if (element.address() == 0) {
                throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL,
                    Shuangtian.lastError(), "internal");
            }
            return new Element(element.reinterpret(Long.MAX_VALUE), this, true);
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public Element buildXmlFile(String path) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment pathSegment = Shuangtian.toCString(arena, path);
            MemorySegment reportBuffer = arena.allocate(1 << 16);
            MemorySegment element = (MemorySegment) Shuangtian.st_build_xml_file.invokeExact(
                handle, pathSegment, reportBuffer, (1 << 16));
            lastBuildReportJson = reportBuffer.getString(0);
            if (element.address() == 0) {
                throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL,
                    Shuangtian.lastError(), "internal");
            }
            return new Element(element.reinterpret(Long.MAX_VALUE), this, true);
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /** 建树诊断是否干净。 */
    public boolean buildClean() {
        return lastBuildReportJson.contains("\"clean\":true")
            || lastBuildReportJson.contains("\"clean\": true");
    }

    public void setRoot(Element root) {
        try {
            MemorySegment rootHandle = (root == null) ? MemorySegment.NULL : root.handle();
            int code = (int) Shuangtian.st_set_root.invokeExact(handle, rootHandle);
            Shuangtian.check(code, "set_root");
            if (root != null) root.markTransferred();
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /** 按类型名动态建元素。id 为 null 表示不设。 */
    public Element createWithProps(String typeName, String propsJson, String elementId) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment typeSegment = Shuangtian.toCString(arena, typeName);
            MemorySegment propsSegment = (propsJson == null || propsJson.isEmpty())
                ? MemorySegment.NULL
                : Shuangtian.toCString(arena, propsJson);
            MemorySegment element = (MemorySegment) Shuangtian.st_element_create.invokeExact(
                handle, typeSegment, propsSegment);
            if (element.address() == 0) {
                throw new Shuangtian.StException(Shuangtian.ST_ERR_NOT_FOUND,
                    Shuangtian.lastError(), "not_found");
            }
            Element created = new Element(element.reinterpret(Long.MAX_VALUE), this, true);
            if (elementId != null && !elementId.isEmpty()) {
                MemorySegment idSegment = Shuangtian.toCString(arena, elementId);
                int code = (int) Shuangtian.st_element_set_id.invokeExact(created.handle(), idSegment);
                Shuangtian.check(code, "set_id");
            }
            return created;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /** 按类型名建元素（最简形式）。 */
    public Element create(String typeName) { return createWithProps(typeName, null, null); }

    /** 按选择器找首个元素。**找不到返回 null**。 */
    public Element find(String selector) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment selectorSegment = Shuangtian.toCString(arena, selector);
            MemorySegment element = (MemorySegment) Shuangtian.st_element_find.invokeExact(
                handle, selectorSegment);
            if (element.address() == 0) return null;
            return new Element(element.reinterpret(Long.MAX_VALUE), this, false);
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public List<Element> findAll(String selector) {
        List<Element> result = new ArrayList<>();
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment selectorSegment = Shuangtian.toCString(arena, selector);
            int total = (int) Shuangtian.st_element_find_all.invokeExact(
                handle, selectorSegment, MemorySegment.NULL, 0);
            if (total <= 0) return result;
            MemorySegment array = arena.allocate((long) total * java.lang.foreign.ValueLayout.ADDRESS.byteSize());
            int written = (int) Shuangtian.st_element_find_all.invokeExact(
                handle, selectorSegment, array, total);
            for (int i = 0; i < Math.min(total, written); i++) {
                MemorySegment element = array.getAtIndex(java.lang.foreign.ValueLayout.ADDRESS, i);
                result.add(new Element(element.reinterpret(Long.MAX_VALUE), this, false));
            }
            return result;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    // ── 主题 / 截图 ──

    public void themeMode(String mode) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment modeSegment = Shuangtian.toCString(arena, mode);
            int code = (int) Shuangtian.st_theme_mode.invokeExact(handle, modeSegment);
            Shuangtian.check(code, "theme_mode");
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public String capture() {
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_capture.invokeExact(handle, MemorySegment.NULL, buffer, cap));
    }

    public String captureHash() {
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_capture_hash.invokeExact(handle, MemorySegment.NULL, buffer, cap));
    }

    public String pollEventsJson() {
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_events_poll.invokeExact(handle, buffer, cap));
    }

    // ── 事件（UI 回调宿主代码的通道） ──
    //
    // 设计取向与其他绑定一致：**不用跨语言函数指针回调**，用「轮询 + 分派」。
    // Java 的 FFM 确实支持 C 回调（UpcallStub），但代价是：
    //   · 回调发生在霜天主循环的栈上，处理器抛异常会直接穿到 C++；
    //   · UpcallStub 的生命周期归 Arena 管，忘了保留引用会被 GC 回收 → 野指针。
    // 轮询 + 分派把这两件事都变成普通方法调用，且开销可忽。

    private final java.util.Map<String, java.util.List<HandlerEntry>> handlers =
        new java.util.HashMap<>();

    /** 最近一次队列溢出丢弃的条数（0 = 没丢）。 */
    public int lastDropped = 0;

    private static final class HandlerEntry {
        final String selector;
        final java.util.function.Consumer<String> handler;

        HandlerEntry(String selector, java.util.function.Consumer<String> handler) {
            this.selector = selector;
            this.handler = handler;
        }
    }

    /** 只收指定种类的事件（null / 空 = 全部）。在 C 侧过滤，不进队列。 */
    public void subscribe(String... kinds) {
        StringBuilder sb = new StringBuilder();
        if (kinds != null && kinds.length > 0) {
            sb.append('[');
            for (int i = 0; i < kinds.length; i++) {
                if (i > 0) sb.append(',');
                sb.append('"').append(Shuangtian.Json.escape(kinds[i])).append('"');
            }
            sb.append(']');
        }
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment payload = Shuangtian.toCString(arena, sb.toString());
            int code = (int) Shuangtian.st_events_subscribe.invokeExact(handle, payload);
            Shuangtian.check(code, "subscribe");
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /** 注册事件处理器。selector 与 find 同语法；写 "*" 表示不过滤。 */
    public App on(String kind, String selector, java.util.function.Consumer<String> handler) {
        handlers.computeIfAbsent(kind, k -> new java.util.ArrayList<>())
            .add(new HandlerEntry(selector, handler));
        return this;
    }

    /** 注销处理器；selector=null 表示该种类全部。返回移除个数。 */
    public int off(String kind, String selector) {
        java.util.List<HandlerEntry> list = handlers.get(kind);
        if (list == null || list.isEmpty()) return 0;
        if (selector == null) {
            int all = list.size();
            list.clear();
            return all;
        }
        int before = list.size();
        list.removeIf(entry -> entry.selector.equals(selector));
        return before - list.size();
    }

    /** 取事件并分派给已注册的处理器，返回处理条数。 */
    public int pump() {
        String raw = pollEventsJson();
        lastDropped = 0;
        if (raw == null || raw.isEmpty() || raw.equals("[]")) return 0;

        String body = raw;
        // 溢出形态：{events:[...], dropped:N}——在这里拆开，让调用方只面对一种形状。
        if (raw.trim().startsWith("{")) {
            int eventsIndex = raw.indexOf("\"events\":");
            if (eventsIndex >= 0) {
                int arrayStart = raw.indexOf('[', eventsIndex);
                int arrayEnd = raw.lastIndexOf(']');
                if (arrayStart >= 0 && arrayEnd > arrayStart) {
                    body = raw.substring(arrayStart, arrayEnd + 1);
                }
            }
            int droppedIndex = raw.indexOf("\"dropped\":");
            if (droppedIndex >= 0) {
                int valueStart = droppedIndex + 10;
                int valueEnd = valueStart;
                while (valueEnd < raw.length() && Character.isDigit(raw.charAt(valueEnd))) valueEnd++;
                try {
                    lastDropped = Integer.parseInt(raw.substring(valueStart, valueEnd));
                } catch (NumberFormatException ignored) {
                    // 解析失败不影响事件分派
                }
            }
        }

        int dispatched = 0;
        for (String objectText : splitObjects(body)) {
            String kind = extractString(objectText, "kind");
            String id = extractString(objectText, "id");
            String type = extractString(objectText, "type");
            java.util.List<HandlerEntry> list = handlers.get(kind);
            if (list == null) continue;
            for (HandlerEntry entry : list) {
                if (!entry.selector.equals("*") && !entry.selector.equals(id)
                    && !entry.selector.equals("#" + id) && !entry.selector.equals(type)) {
                    continue;
                }
                entry.handler.accept(objectText);
                dispatched++;
            }
        }
        return dispatched;
    }

    /** 带事件分派的主循环。 */
    public int runEvents(int maxFrames, double fps) {
        start();
        long intervalMs = fps > 0 ? Math.max(1, Math.round(1000.0 / fps)) : 0;
        int frames = 0;
        while (!shouldQuit()) {
            tickOnce();
            pump();
            frames++;
            if (maxFrames > 0 && frames >= maxFrames) break;
            if (intervalMs > 0) {
                try {
                    Thread.sleep(intervalMs);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    break;
                }
            }
        }
        return frames;
    }

    public int runEvents(int maxFrames) { return runEvents(maxFrames, 60.0); }
    public int runEvents() { return runEvents(0, 60.0); }

    /** 把 JSON 数组切成一个个对象文本（只处理本 ABI 的事件形状）。 */
    private static java.util.List<String> splitObjects(String arrayText) {
        java.util.List<String> result = new java.util.ArrayList<>();
        int depth = 0;
        int startIndex = -1;
        boolean inString = false;
        boolean escape = false;
        for (int i = 0; i < arrayText.length(); i++) {
            char c = arrayText.charAt(i);
            if (inString) {
                if (escape) escape = false;
                else if (c == '\\') escape = true;
                else if (c == '"') inString = false;
                continue;
            }
            if (c == '"') { inString = true; continue; }
            if (c == '{') {
                if (depth == 0) startIndex = i;
                depth++;
            } else if (c == '}') {
                depth--;
                if (depth == 0 && startIndex >= 0) {
                    result.add(arrayText.substring(startIndex, i + 1));
                    startIndex = -1;
                }
            }
        }
        return result;
    }

    /** 从对象文本里取一个字符串字段（不存在返回空串）。 */
    private static String extractString(String objectText, String key) {
        String needle = "\"" + key + "\":";
        int index = objectText.indexOf(needle);
        if (index < 0) return "";
        int quoteOffset = objectText.indexOf('"', index + needle.length());
        if (quoteOffset < 0) return "";
        StringBuilder sb = new StringBuilder();
        boolean escape = false;
        for (int i = quoteOffset + 1; i < objectText.length(); i++) {
            char c = objectText.charAt(i);
            if (escape) {
                sb.append(c == 'n' ? '\n' : c == 'r' ? '\r' : c == 't' ? '\t' : c);
                escape = false;
                continue;
            }
            if (c == '\\') { escape = true; continue; }
            if (c == '"') break;
            sb.append(c);
        }
        return sb.toString();
    }

    public String scriptEval(String code) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment codeSegment = Shuangtian.toCString(arena, code);
            return Shuangtian.readWith((buffer, cap) ->
                (int) Shuangtian.st_script_eval.invokeExact(handle, codeSegment, buffer, cap));
        }
    }

    // ── 跨语言回调（JS 当场调 Java 方法并拿到返回值）──
    //
    // 与 on/pump 的分工：on/pump 是 UI 事件**推给**宿主（每帧一批）；
    // callback 是 JS **当场调**宿主并等返回值（同步、不丢）。
    //
    // ## 为何用全局 static 表而不是实例字段
    //
    // Java 的 FFM UpcallStub 只能指向**静态方法**（不像 koffi 能捕闭包）。
    // 所以 handler 得放在一个能从静态方法访问到的地方；
    // 而 C 侧回调的 `user` 参数在本绑定里恒为 NULL（没有传实例）。
    // 用名字做 key 的全局表是这种情况下的标准做法。

    private static final java.util.Map<String, java.util.function.Function<String, String>>
        CALLBACK_HANDLERS = new java.util.concurrent.ConcurrentHashMap<>();

    /**
     * 回调 stub 的强引用表。
     *
     * <p>⚠ 必须留住：UpcallStub 的生命周期归 Arena 管，而这里用的
     * {@link #CALLBACK_ARENA} 是共享且不关闭的图方便。若改用局部 Arena，
     * 方法一返回 stub 就失效 → C 侧拿着野指针。
     */
    private static final java.util.Map<String, MemorySegment> CALLBACK_STUBS =
        new java.util.concurrent.ConcurrentHashMap<>();

    private static final Arena CALLBACK_ARENA = Arena.ofShared();

    private static final MemorySegment CALLBACK_STUB = buildCallbackStub();

    private static MemorySegment buildCallbackStub() {
        try {
            java.lang.invoke.MethodHandle target =
                java.lang.invoke.MethodHandles.lookup().findStatic(
                    App.class,
                    "callbackTrampoline",
                    java.lang.invoke.MethodType.methodType(
                        MemorySegment.class, MemorySegment.class, MemorySegment.class,
                        MemorySegment.class));
            return Shuangtian.LINKER.upcallStub(
                target,
                java.lang.foreign.FunctionDescriptor.of(Shuangtian.P, Shuangtian.P,
                                                        Shuangtian.P, Shuangtian.P),
                CALLBACK_ARENA);
        } catch (ReflectiveOperationException error) {
            throw new IllegalStateException("无法建回调 stub", error);
        }
    }

    /** 本 ABI 是否支持真回调。 */
    public static boolean exposeSupported() {
        try {
            return ((int) Shuangtian.st_script_expose_supported.invokeExact()) == 1;
        } catch (Throwable t) {
            return false;
        }
    }

    /**
     * 注册一个能被 JS 调用的函数（JS 侧名字是 app.&lt;name&gt;）。
     *
     * handler 接收 JS 传来的参数（JSON 数组文本），返回要交回 JS 的 JSON 文本。
     * 抛异常时自动转成 JS 侧可 catch 的错误。
     */
    public App callback(String name, java.util.function.Function<String, String> handler) {
        CALLBACK_HANDLERS.put(name, handler);
        CALLBACK_STUBS.put(name, CALLBACK_STUB);
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment nameSegment = Shuangtian.toCString(arena, name);
            int code = (int) Shuangtian.st_app_set_callback.invokeExact(
                handle, nameSegment, CALLBACK_STUB, MemorySegment.NULL);
            Shuangtian.check(code, "callback");
            return this;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /**
     * 所有 Java 回调的统一入口（FFM 要求静态方法）。
     *
     * <p>按名字在全局表里分派——与 Node 绑定同一个思路（那边是因为 koffi
     * 多次建 trampoline 会互相覆盖；这边是因为 FFM 不能指向实例方法）。
     */
    private static MemorySegment callbackTrampoline(
        MemorySegment nameSegment, MemorySegment argsSegment, MemorySegment userSegment) {
        String name = Shuangtian.readCString(nameSegment);
        String args = Shuangtian.readCString(argsSegment);
        java.util.function.Function<String, String> handler = CALLBACK_HANDLERS.get(name);

        String result;
        if (handler == null) {
            result = "{\"__error\":\"callback not registered: "
                + Shuangtian.Json.escape(name) + "\"}";
        } else {
            try {
                result = handler.apply(args);
            } catch (RuntimeException error) {
                // 异常绝不穿 C ABI；用保留键 __error 让 C 侧转成 JS 错误。
                result = "{\"__error\":\""
                    + Shuangtian.Json.escape(
                        error.getClass().getSimpleName() + ": " + error.getMessage())
                    + "\"}";
            }
        }

        // 返回的 MemorySegment 必须活得比这次调用久 —— 用共享 Arena 分配。
        return CALLBACK_ARENA.allocateFrom(result == null ? "null" : result);
    }

    /** 注销一个回调。 */
    public void removeCallback(String name) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment nameSegment = Shuangtian.toCString(arena, name);
            int code = (int) Shuangtian.st_app_remove_callback.invokeExact(handle, nameSegment);
            Shuangtian.check(code, "remove_callback");
            CALLBACK_HANDLERS.remove(name);
            CALLBACK_STUBS.remove(name);
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /** 已注册的回调名。 */
    public java.util.List<String> callbacks() {
        String raw = Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_app_callbacks_list.invokeExact(handle, buffer, cap));
        return Shuangtian.Json.stringArray(raw);
    }

    /** 当前是否正处在某个回调里。 */
    public boolean inCallback() {
        try {
            return ((int) Shuangtian.st_app_in_callback.invokeExact(handle)) == 1;
        } catch (Throwable t) {
            return false;
        }
    }

    // ── 销毁 ──


    // ── 快捷键 ──
    //
    // 快捷键命中**不回调宿主方法**，而是推一条事件进 pollEventsJson()。
    // 这与已有的 on/pump 同一套用法，宿主不必学第二套机制。

    /** 修饰键位标志（与 C ABI 的 ST_MOD_* 一致）。 */
    public static final int MOD_CTRL = 1;
    public static final int MOD_SHIFT = 2;
    public static final int MOD_ALT = 4;
    public static final int MOD_META = 8;

    /** 注册全局快捷键。mods 是 MOD_* 的位组合。 */

    // ── 多窗口 ──
    //
    // 窗口句柄就是字符串 id（不引入新的不透明类型）。主窗口恒为 "main"，
    // 且不可销毁——tick 与宿主循环都以它为主轴。

    /** 窗口总数（含主窗口，恒 >= 1）。 */
    public int windowCount() {
        try {
            return (int) Shuangtian.st_window_count.invokeExact(handle);
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /** 全部窗口 id（JSON 数组文本）。 */
    public String windowIds() {
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_window_list.invokeExact(handle, buffer, cap));
    }

    /** 创建子窗口，返回实际使用的 id。 */
    public String createWindow(String windowId, String title, int width, int height) {
        try (Arena arena = Arena.ofConfined()) {
            String json = String.format(java.util.Locale.ROOT,
                "{\"id\":\"%s\",\"title\":\"%s\",\"width\":%d,\"height\":%d}",
                windowId == null ? "" : windowId,
                title == null ? "" : title, width, height);
            MemorySegment text = Shuangtian.toCString(arena, json);
            // ⚠ st_window_create 返回的是**状态码**（0 = 成功），不是所需长度。
            // 不能走 readWith 那套"先探头再读"——按长度口径读会得到空串，
            // 因为成功码恰好是 0（实测踩到）。用固定缓冲一次读完。
            int capacity = 256;
            MemorySegment buffer = arena.allocate(capacity);
            try {
                int code = (int) Shuangtian.st_window_create.invokeExact(
                    handle, text, buffer, capacity);
                Shuangtian.check(code, "create_window");
                return buffer.getString(0);
            } catch (Shuangtian.StException e) {
                throw e;
            } catch (Throwable t) {
                throw new Shuangtian.StException(
                    Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
            }
        }
    }

    /** 销毁子窗口（主窗口 "main" 不可销毁）。 */
    public App destroyWindow(String windowId) {
        try (Arena arena = Arena.ofConfined()) {
            int code = (int) Shuangtian.st_window_destroy.invokeExact(
                handle, Shuangtian.toCString(arena, windowId));
            Shuangtian.check(code, "destroy_window");
            return this;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /** 把界面树挂到指定窗口。 */
    public App setWindowRoot(String windowId, Element root) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment idText = Shuangtian.toCString(arena, windowId);
            MemorySegment rootHandle = root == null ? MemorySegment.NULL : root.handle();
            int code = (int) Shuangtian.st_window_set_root.invokeExact(handle, idText, rootHandle);
            Shuangtian.check(code, "set_window_root");
            return this;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /** 在指定窗口里找元素（找不到返回 null）。 */
    public Element windowFind(String windowId, String selector) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment idText = Shuangtian.toCString(arena, windowId);
            MemorySegment selText = Shuangtian.toCString(arena, selector);
            MemorySegment found = (MemorySegment) Shuangtian.st_window_find_ptr.invokeExact(
                handle, idText, selText);
            if (found == null || found.address() == 0) return null;
            return Element.adopt(found, this);
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /** 窗口状态（JSON 文本）。 */
    public String windowState(String windowId) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment text = Shuangtian.toCString(arena, windowId);
            // 同上：返回状态码而非长度。
            int capacity = 4096;
            MemorySegment buffer = arena.allocate(capacity);
            try {
                int code = (int) Shuangtian.st_window_state.invokeExact(
                    handle, text, buffer, capacity);
                Shuangtian.check(code, "window_state");
                return buffer.getString(0);
            } catch (Shuangtian.StException e) {
                throw e;
            } catch (Throwable t) {
                throw new Shuangtian.StException(
                    Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
            }
        }
    }

    /** 该窗口是否请求关闭。 */
    public boolean windowCloseRequested(String windowId) {
        try (Arena arena = Arena.ofConfined()) {
            return (int) Shuangtian.st_window_close_requested.invokeExact(
                handle, Shuangtian.toCString(arena, windowId)) == 1;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /** 当前有键盘焦点的窗口 id（无 = 空串）。 */
    public String focusedWindow() {
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_window_focused.invokeExact(handle, buffer, cap));
    }

    public App registerShortcut(String key, int mods, String name) {
        try (Arena arena = Arena.ofConfined()) {
            int code = (int) Shuangtian.st_shortcut_register.invokeExact(
                handle, Shuangtian.toCString(arena, key), mods,
                Shuangtian.toCString(arena, name));
            Shuangtian.check(code, "register_shortcut");
            return this;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /** 注销快捷键。 */
    public App unregisterShortcut(String key, int mods) {
        try (Arena arena = Arena.ofConfined()) {
            int code = (int) Shuangtian.st_shortcut_unregister.invokeExact(
                handle, Shuangtian.toCString(arena, key), mods);
            Shuangtian.check(code, "unregister_shortcut");
            return this;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /** 已注册的快捷键（JSON 数组文本）。 */
    public String shortcuts() {
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_shortcut_list.invokeExact(handle, buffer, cap));
    }

    /** 模拟触发快捷键。返回是否命中。 */
    public boolean simulateShortcut(String key, int mods) {
        try (Arena arena = Arena.ofConfined()) {
            return (int) Shuangtian.st_shortcut_simulate.invokeExact(
                handle, Shuangtian.toCString(arena, key), mods) == 1;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    // ── DPI / 视口 ──

    public double deviceScale() {
        try {
            return (int) Shuangtian.st_app_device_scale_x100.invokeExact(handle) / 100.0;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public double bufferScale() {
        try {
            return (int) Shuangtian.st_app_buffer_scale_x100.invokeExact(handle) / 100.0;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public String viewport() {
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_app_viewport.invokeExact(handle, buffer, cap));
    }

    public String workArea() {
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_app_work_area.invokeExact(handle, buffer, cap));
    }

    // ── 焦点 / 命中 / 无障碍（App 级） ──

    public String focusedId() {
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_app_focused_id.invokeExact(handle, buffer, cap));
    }

    public String hitTest(int x, int y) {
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_app_hit_test.invokeExact(handle, x, y, buffer, cap));
    }

    public String semanticsTree() {
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_app_semantics_tree.invokeExact(handle, buffer, cap));
    }

    // ── WebView ──
    //
    // 全部走「先问 supported」的模式：不支持时给得出人话原因。

    public boolean webviewSupported() {
        try {
            return (int) Shuangtian.st_webview_supported.invokeExact(handle) == 1;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public String webviewUnsupportedReason() {
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_webview_unsupported_reason.invokeExact(handle, buffer, cap));
    }

    public String webviewState() {
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_webview_state.invokeExact(handle, buffer, cap));
    }

    public App webviewCreate(String boundsJson) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment text = boundsJson == null ? MemorySegment.NULL
                : Shuangtian.toCString(arena, boundsJson);
            int code = (int) Shuangtian.st_webview_create.invokeExact(handle, text);
            Shuangtian.check(code, "webview_create");
            return this;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public App webviewDestroy() { return webviewVoid(Shuangtian.st_webview_destroy, "webview_destroy"); }

    public App webviewNavigate(String url) {
        try (Arena arena = Arena.ofConfined()) {
            int code = (int) Shuangtian.st_webview_navigate.invokeExact(
                handle, Shuangtian.toCString(arena, url));
            Shuangtian.check(code, "webview_navigate");
            return this;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public App webviewLoadHtml(String html) {
        try (Arena arena = Arena.ofConfined()) {
            int code = (int) Shuangtian.st_webview_load_html.invokeExact(
                handle, Shuangtian.toCString(arena, html));
            Shuangtian.check(code, "webview_load_html");
            return this;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public App webviewExecuteScript(String script) {
        try (Arena arena = Arena.ofConfined()) {
            int code = (int) Shuangtian.st_webview_execute_script.invokeExact(
                handle, Shuangtian.toCString(arena, script));
            Shuangtian.check(code, "webview_execute_script");
            return this;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public App webviewPostMessage(String text) {
        try (Arena arena = Arena.ofConfined()) {
            int code = (int) Shuangtian.st_webview_post_message.invokeExact(
                handle, Shuangtian.toCString(arena, text));
            Shuangtian.check(code, "webview_post_message");
            return this;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public App webviewReload() { return webviewVoid(Shuangtian.st_webview_reload, "webview_reload"); }
    public App webviewStop() { return webviewVoid(Shuangtian.st_webview_stop, "webview_stop"); }
    public App webviewGoBack() { return webviewVoid(Shuangtian.st_webview_go_back, "webview_go_back"); }
    public App webviewGoForward() {
        return webviewVoid(Shuangtian.st_webview_go_forward, "webview_go_forward");
    }

    public App webviewSetZoom(double zoom) {
        try {
            int code = (int) Shuangtian.st_webview_set_zoom.invokeExact(
                handle, (int) Math.round(zoom * 100));
            Shuangtian.check(code, "webview_set_zoom");
            return this;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /// 无参、无返回值的 WebView 操作的统一收口（8 个方法只有一句 catch 骨架，重复没意义）。
    private App webviewVoid(java.lang.invoke.MethodHandle operation, String what) {
        try {
            int code = (int) operation.invokeExact(handle);
            Shuangtian.check(code, what);
            return this;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public void destroy() {
        if (handle != null && handle.address() != 0) {
            try {
                Shuangtian.st_app_destroy.invokeExact(handle);
            } catch (Throwable ignored) {
                // 销毁路径上不再抛：调用方多半在 finally 里
            }
            handle = MemorySegment.NULL;
            started = false;
        }
    }

    @Override
    public void close() { destroy(); }

    MemorySegment handle() { return handle; }

    @Override
    public String toString() {
        return "<App " + name + " " + (started ? "started" : "created") + " frames=" + frames + ">";
    }
}
