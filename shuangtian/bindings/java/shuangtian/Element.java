package shuangtian;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.util.List;

/**
 * 一个界面元素的句柄。
 *
 * <h2>为什么实现 AutoCloseable 而不是靠 GC</h2>
 *
 * 句柄是 C 侧的对象，JVM 的 GC **看不见它**（它不在 Java 堆上）。
 * 只依赖 finalize/Cleaner 会让 C 侧内存迟迟不释放——在这个场景里意味着
 * 整棵界面树（含字体缓存引用）都留着。所以：
 *   · 正常路径用 try-with-resources 或 {@link #release()}；
 *   · 交给树后（setRoot / addChild）本对象自动标记为已移交，不能再用。
 *
 * <h2>为什么 alive() 存在</h2>
 *
 * 元素被树销毁后，旧句柄不该变成野指针。C 侧用"代数"实现了这件事：
 * 旧句柄失效后 {@code alive()} 返回 false、任何操作返回明确错误码，
 * 而不是随机崩溃。Java 侧把它暴露成一个可查询的状态。
 */
public final class Element implements AutoCloseable {

    private MemorySegment handle;
    private final App app;
    private boolean owned;

    /** 从裸句柄造一个**非拥有**的元素（内部用：find 的结果）。 */
    static Element adopt(MemorySegment handle, App app) {
        return new Element(handle, app, false);
    }

    Element(MemorySegment handle, App app, boolean owned) {
        this.handle = handle;
        this.app = app;
        this.owned = owned;
    }

    MemorySegment handle() { return handle; }

    /** 句柄是否仍有效（不解引用，销毁后也可安全查询）。 */
    public boolean alive() {
        if (handle == null || handle.address() == 0) return false;
        try {
            return ((int) Shuangtian.st_element_is_alive.invokeExact(handle)) == 1;
        } catch (Throwable t) {
            return false;
        }
    }

    private MemorySegment require() {
        if (handle == null || handle.address() == 0) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_HANDLE,
                "element handle is null (transferred or released)", "handle");
        }
        try {
            if (((int) Shuangtian.st_element_is_alive.invokeExact(handle)) != 1) {
                throw new Shuangtian.StException(Shuangtian.ST_ERR_DEAD_HANDLE,
                    "element handle is dead", "dead_handle");
            }
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
        return handle;
    }

    // ── 读 ──

    public String type() {
        MemorySegment h = require();
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_element_type.invokeExact(h, buffer, cap));
    }

    public String text() {
        MemorySegment h = require();
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_element_text.invokeExact(h, buffer, cap));
    }

    public String id() {
        MemorySegment h = require();
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_element_get_id.invokeExact(h, buffer, cap));
    }

    /** 完整快照（JSON 原文）。 */
    public String snapshotJson() {
        MemorySegment h = require();
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_element_get.invokeExact(h, buffer, cap));
    }

    /** 该元素支持的可写属性名。 */
    public List<String> propertyNames() {
        MemorySegment h = require();
        String raw = Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_element_property_names.invokeExact(h, buffer, cap));
        return Shuangtian.Json.stringArray(raw);
    }

    /**
     * 强类型属性 schema（JSON 原文）。
     * 实测只有 44/84 个组件提供了 schema，其余返回空数组——这不是错误。
     */
    public String propertySchemaJson() {
        MemorySegment h = require();
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_element_property_schema.invokeExact(h, buffer, cap));
    }

    // ── 写 ──

    /**
     * 批量设属性（JSON）。返回 {@code [changed, rejected]} 两段原文。
     *
     * 拼错的属性名会出现在 rejected 里——那是设计取向：不静默吞笔误。
     */
    public String[] setJson(String propsJson) {
        MemorySegment h = require();
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment props = Shuangtian.toCString(arena, propsJson);
            int capacity = 8192;
            MemorySegment changed = arena.allocate(capacity);
            MemorySegment rejected = arena.allocate(capacity);
            int code = (int) Shuangtian.st_element_set.invokeExact(
                h, props, changed, capacity, rejected, capacity);
            Shuangtian.check(code, "set");
            return new String[]{changed.getString(0), rejected.getString(0)};
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /** 设一个字符串属性。 */
    public Element set(String name, String value) {
        setJson("{\"" + Shuangtian.Json.escape(name) + "\":\"" + Shuangtian.Json.escape(value) + "\"}");
        return this;
    }

    public Element set(String name, int value) {
        setJson("{\"" + Shuangtian.Json.escape(name) + "\":" + value + "}");
        return this;
    }

    public Element set(String name, boolean value) {
        setJson("{\"" + Shuangtian.Json.escape(name) + "\":" + value + "}");
        return this;
    }

    /** 触发动作，返回**元素是否真的处理了**（handled 才是权威答复）。 */
    public boolean invoke(String action, String argument) {
        MemorySegment h = require();
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment actionSegment = Shuangtian.toCString(arena, action);
            MemorySegment argumentSegment = Shuangtian.toCString(arena, argument);
            MemorySegment handledSegment = arena.allocate(JAVA_INT);
            int code = (int) Shuangtian.st_element_invoke_handled.invokeExact(
                h, actionSegment, argumentSegment, handledSegment);
            Shuangtian.check(code, "invoke");
            return handledSegment.get(JAVA_INT, 0) == 1;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public boolean invoke(String action) { return invoke(action, ""); }

    // ── 树 ──

    public Element addChild(Element child) {
        try {
            int code = (int) Shuangtian.st_element_add_child.invokeExact(require(), child.require());
            Shuangtian.check(code, "add_child");
            child.markTransferred();
            return child;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public void removeChild(Element child) {
        try {
            int code = (int) Shuangtian.st_element_remove_child.invokeExact(require(), child.require());
            Shuangtian.check(code, "remove_child");
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public Element find(String selector) {
        if (app == null) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_STATE,
                "element has no app context", "state");
        }
        return app.find(selector);
    }

    void markTransferred() {
        owned = false;
        handle = MemorySegment.NULL;
    }

    /** 显式释放（仅当还没交给树时）。 */


    // ── 焦点 / 几何 / 光标 / 无障碍（元素级） ──

    /** 设键盘焦点。返回 false = 元素不可聚焦（焦点不变）。 */
    public boolean focus() {
        try {
            return (int) Shuangtian.st_element_focus.invokeExact(require()) == 1;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public boolean isFocused() {
        try {
            return (int) Shuangtian.st_element_is_focused.invokeExact(require()) == 1;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public boolean isFocusable() {
        try {
            return (int) Shuangtian.st_element_is_focusable.invokeExact(require()) == 1;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public String bounds() {
        MemorySegment handle = require();
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_element_bounds.invokeExact(handle, buffer, cap));
    }

    /** 该点应显示的光标语义名（x/y 传 Integer.MIN_VALUE = 元素中心）。 */
    public String cursorAt(int x, int y) {
        MemorySegment handle = require();
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_element_cursor_at.invokeExact(handle, x, y, buffer, cap));
    }

    public String semantics() {
        MemorySegment handle = require();
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_element_semantics.invokeExact(handle, buffer, cap));
    }

    public Element setSemanticsText(String text) {
        try (Arena arena = Arena.ofConfined()) {
            int code = (int) Shuangtian.st_element_set_semantics_text.invokeExact(
                require(), Shuangtian.toCString(arena, text));
            Shuangtian.check(code, "set_semantics_text");
            return this;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    // ── 自定义绘制（Canvas） ──

    /** 设置绘制指令（JSON 数组文本）。 */
    public Element setCommands(String commandsJson) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment text = Shuangtian.toCString(arena, commandsJson);
            int code = (int) Shuangtian.st_canvas_set_commands.invokeExact(require(), text);
            Shuangtian.check(code, "set_commands");
            return this;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /** 当前绘制指令（JSON 数组文本）。 */
    public String commands() {
        MemorySegment handle = require();
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_canvas_get_commands.invokeExact(handle, buffer, cap));
    }

    /** 绘制诊断（JSON 数组文本；"[]" = 全部合法）。 */
    public String canvasDiagnostics() {
        MemorySegment handle = require();
        return Shuangtian.readWith((buffer, cap) ->
            (int) Shuangtian.st_canvas_diagnostics.invokeExact(handle, buffer, cap));
    }

    /** 标记需要重绘。 */
    public Element invalidate() {
        try {
            int code = (int) Shuangtian.st_canvas_invalidate.invokeExact(require());
            Shuangtian.check(code, "invalidate");
            return this;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    /** 本帧实际画了多少条指令。 */
    public int paintedCount() {
        try {
            return (int) Shuangtian.st_canvas_painted_count.invokeExact(require());
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    public void release() {
        if (handle == null || handle.address() == 0) return;
        if (!owned) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_OWNED,
                "element owned by a tree", "owned");
        }
        try {
            int code = (int) Shuangtian.st_element_release.invokeExact(handle);
            Shuangtian.check(code, "release");
            handle = MemorySegment.NULL;
        } catch (Shuangtian.StException e) {
            throw e;
        } catch (Throwable t) {
            throw new Shuangtian.StException(Shuangtian.ST_ERR_INTERNAL, t.toString(), "internal");
        }
    }

    @Override
    public void close() {
        if (handle != null && handle.address() != 0 && owned) {
            try {
                Shuangtian.st_element_release.invokeExact(handle);
            } catch (Throwable ignored) {
                // 关闭路径上不抛
            }
            handle = MemorySegment.NULL;
        }
    }

    @Override
    public String toString() {
        if (handle == null || handle.address() == 0) return "<Element transferred>";
        try {
            return "<Element " + type() + ">";
        } catch (RuntimeException e) {
            return "<Element dead>";
        }
    }

    private static final java.lang.foreign.ValueLayout.OfInt JAVA_INT =
        java.lang.foreign.ValueLayout.JAVA_INT;
}
