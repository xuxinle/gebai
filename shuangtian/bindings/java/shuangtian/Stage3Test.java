package shuangtian;

import java.util.ArrayList;
import java.util.List;

/** 阶段 3 六语言封装自测（Java 侧）。 */
public final class Stage3Test {

    private static int passed = 0;
    private static final List<String> failures = new ArrayList<>();

    private static void check(boolean condition, String what) {
        if (condition) {
            passed++;
            System.out.println("  [ok]   " + what);
        } else {
            failures.add(what);
            System.out.println("  [FAIL] " + what);
        }
    }

    public static void main(String[] args) {
        System.out.println("=== 阶段 3 控制面自测（Java）===");

        App.Options options = new App.Options();
        options.headless = true;
        App app = App.create("stage3", "0.1.0", options);
        app.start();

        Element root = app.buildXml(
            "<Column gap=\"8\">\n"
            + "  <Text id=\"title\">控制面</Text>\n"
            + "  <Input id=\"field\" />\n"
            + "  <Button id=\"save\" text=\"保存\" />\n"
            + "  <Canvas id=\"viz\" width=\"120\" height=\"60\" label=\"可视化\" />\n"
            + "</Column>");
        app.setRoot(root);
        app.tickOnce();

        // ── 1. 快捷键 ──
        System.out.println("\n[1] 快捷键");
        app.registerShortcut("s", App.MOD_CTRL, "file.save");
        check(app.shortcuts().contains("\"s\""), "注册后出现在 shortcuts 里");

        app.pollEventsJson(); // 清空启动期事件
        check(app.simulateShortcut("s", App.MOD_CTRL), "模拟 Ctrl+S 被处理");

        app.tickOnce();
        check(app.pollEventsJson().contains("file.save"), "事件里带登记名");
        check(!app.simulateShortcut("x", App.MOD_CTRL), "未注册的 Ctrl+X 不命中");

        app.unregisterShortcut("s", App.MOD_CTRL);
        check(!app.shortcuts().contains("\"s\""), "注销后消失");

        // ── 2. DPI / 视口 ──
        System.out.println("\n[2] DPI / 视口");
        check(app.deviceScale() > 0, "deviceScale = " + app.deviceScale());
        check(app.bufferScale() > 0, "bufferScale = " + app.bufferScale());
        check(app.viewport().contains("width"), "viewport = " + app.viewport());
        check(app.workArea().contains("width"), "workArea 可读");

        // ── 3. 焦点 ──
        System.out.println("\n[3] 焦点");
        Element field = app.find("#field");
        Element title = app.find("#title");
        check(field.isFocusable(), "Input 可聚焦");
        check(!title.isFocusable(), "Text 不可聚焦");

        check(field.focus(), "Input 接受焦点");
        app.tickOnce();
        check(field.isFocused(), "Input 现在是聚焦态");
        check("field".equals(app.focusedId()), "focusedId = " + app.focusedId());

        check(!title.focus(), "Text 拒绝焦点（返回 false）");

        // ── 4. 命中 / 几何 ──
        System.out.println("\n[4] 命中 / 几何");
        String bounds = field.bounds();
        check(bounds.contains("width"), "field.bounds = " + bounds);

        boolean found = false;
        for (int x = 0; x < 400 && !found; x += 20) {
            for (int y = 0; y < 300 && !found; y += 5) {
                if ("field".equals(app.hitTest(x, y))) found = true;
            }
        }
        check(found, "扫描能找到命中 #field 的位置");
        check(app.hitTest(99999, 99999).isEmpty(), "窗口外不命中");

        // ── 5. 光标 ──
        System.out.println("\n[5] 光标");
        String cursor = field.cursorAt(Integer.MIN_VALUE, Integer.MIN_VALUE);
        check("text".equals(cursor), "Input 上是文本光标（实际 " + cursor + "）");
        String saveCursor = app.find("#save").cursorAt(Integer.MIN_VALUE, Integer.MIN_VALUE);
        check("hand".equals(saveCursor), "Button 上是手形（实际 " + saveCursor + "）");

        // ── 6. 无障碍 ──
        System.out.println("\n[6] 无障碍");
        Element viz = app.find("#viz");
        String semantics = viz.semantics();
        check(semantics.contains("\"image\""), "Canvas role = image");
        check(semantics.contains("可视化"), "Canvas 的 label 出现在语义里");

        viz.setSemanticsText("改过的描述");
        check(viz.semantics().contains("改过的描述"), "新描述生效");
        check(app.semanticsTree().contains("children"), "语义树含 children");

        // ── 7. WebView 降级 ──
        System.out.println("\n[7] WebView（可选能力降级）");
        check(!app.webviewSupported(), "headless 下如实报告不支持");
        String reason = app.webviewUnsupportedReason();
        check(!reason.isEmpty(), "给出人话原因：" + reason);

        String state = app.webviewState();
        check(state.contains("\"supported\":false"), "state 里 supported=false");
        check(state.contains("reason"), "state 里带 reason");

        boolean threw = false;
        try {
            app.webviewNavigate("https://example.com");
        } catch (Shuangtian.StException error) {
            threw = error.getMessage().toLowerCase().contains("webview");
        }
        check(threw, "不支持时抛错且说明是 webview 能力不足");

        app.destroy();

        System.out.println("\n=== " + passed + " passed, " + failures.size() + " failed ===");
        for (String failure : failures) System.out.println("  FAILED: " + failure);
        System.exit(failures.size());
    }
}
