package shuangtian;

import java.util.ArrayList;
import java.util.List;

/** 多窗口自测（Java 侧）。 */
public final class WindowTest {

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
        System.out.println("=== 多窗口自测（Java）===");

        App.Options options = new App.Options();
        options.headless = true;
        App app = App.create("multiwindow", "0.1.0", options);
        app.start();
        app.setRoot(app.buildXml("<Column><Text id=\"main-label\">主窗口</Text></Column>"));
        app.tickOnce();

        System.out.println("\n[1] 初始状态");
        check(app.windowCount() == 1, "只有主窗口（count == 1）");
        check(app.windowIds().contains("main"), "ids 含 main");
        check(app.windowState("main").contains("\"id\":\"main\""), "main 的 state 可读");

        System.out.println("\n[2] 创建子窗口");
        String palette = app.createWindow("palette", "调色板", 320, 240);
        check("palette".equals(palette), "创建成功，id = " + palette);
        check(app.windowCount() == 2, "窗口数变成 2");
        String autoId = app.createWindow("", "自动命名", 200, 150);
        check(autoId.startsWith("win-"), "自动命名 = " + autoId);
        check(app.windowCount() == 3, "窗口数变成 3");

        System.out.println("\n[3] id 校验");
        boolean threw = false;
        try {
            app.createWindow("palette", "重复", 100, 100);
        } catch (RuntimeException error) {
            threw = true;
        }
        check(threw, "重复 id 被拒绝");
        threw = false;
        try {
            app.createWindow("main", "占用保留名", 100, 100);
        } catch (RuntimeException error) {
            threw = true;
        }
        check(threw, "保留名 main 被拒绝");

        System.out.println("\n[4] 独立的界面树");
        app.setWindowRoot("palette",
            app.buildXml("<Column><Text id=\"palette-label\">色板</Text></Column>"));
        app.tickOnce();
        check(app.windowFind("palette", "#palette-label") != null,
            "在 palette 里找得到 palette-label");
        check(app.windowFind("main", "#palette-label") == null,
            "在主窗口里找不到 palette 的元素（树是独立的）");
        check(app.windowFind("main", "#main-label") != null, "主窗口自己的元素仍在");

        System.out.println("\n[5] 单次 tick 驱动全部窗口");
        app.setWindowRoot("palette",
            app.buildXml("<Column><Canvas id=\"sub-viz\" width=\"100\" height=\"50\" /></Column>"));
        app.tickOnce();
        Element subViz = app.windowFind("palette", "#sub-viz");
        check(subViz != null, "子窗口里的 Canvas 就位");
        if (subViz != null) {
            subViz.setCommands(
                "[{\"op\":\"clear\",\"color\":\"#000\"},"
                + "{\"op\":\"line\",\"x1\":0,\"y1\":0,\"x2\":50,\"y2\":50,\"stroke\":\"#fff\"}]");
            app.tickOnce();
            check(subViz.paintedCount() == 2,
                "子窗口的 Canvas 在同一 tick 里被绘制（painted = " + subViz.paintedCount() + "）");
        }

        System.out.println("\n[6] 主窗口保护");
        threw = false;
        try {
            app.destroyWindow("main");
        } catch (RuntimeException error) {
            threw = true;
        }
        check(threw, "销毁 main 被拒绝");
        check(app.windowCount() == 3, "拒绝后窗口数不变");

        System.out.println("\n[7] 销毁子窗口");
        app.destroyWindow("palette");
        check(app.windowCount() == 2, "窗口数回到 2");
        check(!app.windowIds().contains("palette"), "ids 里不再有 palette");
        check("palette".equals(app.createWindow("palette", "复用", 200, 200)),
            "销毁后同名 id 可复用");

        System.out.println("\n[8] 找不到窗口的处理");
        check(app.windowFind("nosuchwindow", "#x") == null, "find 返回 null");
        check(app.windowState("nosuchwindow").contains("nosuchwindow"),
            "state 仍返回结构化信息（便于排障）");
        check(app.windowState("nosuchwindow").contains("\"visible\":false"),
            "未知窗口 visible = false");

        System.out.println("\n[9] 关闭请求 / 焦点窗口");
        check(!app.windowCloseRequested("main"), "主窗口未请求关闭");
        check(!app.windowCloseRequested("nosuchwindow"), "未知窗口不算请求关闭");
        check("main".equals(app.focusedWindow()), "焦点窗口 = " + app.focusedWindow());

        app.destroy();
        System.out.println("\n=== " + passed + " passed, " + failures.size() + " failed ===");
        for (String failure : failures) System.out.println("  FAILED: " + failure);
        System.exit(failures.size());
    }
}
