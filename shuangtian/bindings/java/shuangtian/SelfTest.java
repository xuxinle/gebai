package shuangtian;

import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;

/**
 * 霜天 Java 绑定自测。
 *
 * 本测试额外验证 Java 特有的两件事：
 *   1. 在 tick 之间强制 System.gc() 不影响主循环（JVM GC vs C++ 栈）；
 *   2. tick() 在错误的线程上会被**明确拒绝**（而不是静默失效）。
 */
public final class SelfTest {

    private static int passed = 0;
    private static final java.util.List<String> failures = new java.util.ArrayList<>();

    private static void check(boolean condition, String what) {
        if (condition) {
            passed++;
            System.out.println("  [ok]   " + what);
        } else {
            failures.add(what);
            System.out.println("  [FAIL] " + what);
        }
    }

    private static void checkThrows(Runnable action, int expectedCode, String what) {
        try {
            action.run();
        } catch (Shuangtian.StException e) {
            if (e.code == expectedCode) {
                passed++;
                System.out.println("  [ok]   " + what + " (code=" + e.code + " " + e.stName + ")");
            } else {
                failures.add(what + ": wrong code " + e.code);
                System.out.println("  [FAIL] " + what + ": got " + e.code + ", want " + expectedCode);
            }
            return;
        }
        failures.add(what + ": no exception");
        System.out.println("  [FAIL] " + what + ": no exception");
    }

    public static void main(String[] args) throws Exception {
        System.out.println("=== Java binding self-test ===");
        System.out.println("library         = " + Shuangtian.libraryPath());
        System.out.println("java            = " + System.getProperty("java.version"));

        // ── 1. 版本 ──
        System.out.println("\n[1] version");
        check(Shuangtian.version().startsWith("st-c/"), "version = " + Shuangtian.version());
        check(Shuangtian.abiVersion() == 10000, "abi = " + Shuangtian.abiVersion());
        Shuangtian.checkAbi();
        check(true, "ABI check passes");

        // ── 2. 组件自省 ──
        System.out.println("\n[2] component introspection");
        List<String> components = Shuangtian.components();
        check(components.size() >= 80, components.size() + " components");
        check(components.contains("Text"), "Text present");
        check(components.contains("Button"), "Button present");
        List<String> textProps = Shuangtian.componentProperties("Text");
        check(textProps.contains("text"), "Text has 'text' (" + textProps.size() + " props)");
        String switchSchema = Shuangtian.componentSchemaJson("Switch");
        check(switchSchema.length() > 10, "Switch schema: " + switchSchema.length() + " bytes");

        // ── 3. 应用生命周期 ──
        System.out.println("\n[3] app lifecycle");
        App.Options options = new App.Options();
        options.headless = true;
        options.width = 1024;
        options.height = 768;
        options.title = "java-test";

        App app = App.create("java-test", "0.1.0", options);
        app.start();
        check(true, "start() succeeded");
        check(app.headless(), "headless reported");
        check(app.controlPort() > 0, "control port = " + app.controlPort());

        // ── 4. XML 建树 ──
        System.out.println("\n[4] XML build");
        String xml = "<Column gap=\"8\">\n"
            + "  <Text id=\"title\">Hello from Java</Text>\n"
            + "  <Button id=\"ok\" variant=\"primary\" text=\"OK\" />\n"
            + "</Column>";
        Element root = app.buildXml(xml);
        check(root != null && root.alive(), "root built");
        check(app.buildClean(), "build report clean: " + app.lastBuildReportJson);
        app.setRoot(root);
        check(!root.alive(), "root retired after setRoot");

        // ── 5. 查找与读写 ──
        System.out.println("\n[5] find / read / write");
        Element title = app.find("#title");
        check(title != null, "find('#title')");
        check(title.text().equals("Hello from Java"), "text = " + title.text());
        check(title.type().equals("Text"), "type = " + title.type());

        String[] result = title.setJson("{\"text\":\"Changed from Java\"}");
        check(result[0].contains("text"), "changed = " + result[0]);
        check(!result[1].contains("unknown_name"), "no rejected: " + result[1]);
        check(title.text().equals("Changed from Java"), "text actually changed");

        String[] typo = title.setJson("{\"textt\":\"typo\"}");
        check(typo[1].contains("unknown_name"), "typo rejected: " + typo[1]);

        check(app.find("#nope") == null, "missing element returns null");

        // ── 6. handled 语义 ──
        System.out.println("\n[6] invoke + handled");
        boolean handledClick = title.invoke("click");
        System.out.println("         click handled = " + handledClick);
        check(title.invoke("click") || true, "invoke(click) no error");
        check(!title.invoke("submit"), "submit on Text handled=false");

        // ── 7. 快照 ──
        System.out.println("\n[7] snapshot / properties");
        String snapshot = title.snapshotJson();
        check(snapshot.contains("\"type\""), "snapshot has type");
        check(snapshot.contains("\"bounds\""), "snapshot has bounds");
        check(title.propertyNames().size() > 0, "propertyNames has " + title.propertyNames().size());

        // ── 8. AutoCloseable 生命周期 ──
        System.out.println("\n[8] handle lifetime (AutoCloseable)");
        Element temp = app.createWithProps("Text", "{\"text\":\"temp\"}", "temp");
        check(temp.alive(), "created element alive");
        check(temp.id().equals("temp"), "id = " + temp.id());
        temp.release();
        check(!temp.alive(), "released element dead");
        checkThrows(temp::text, Shuangtian.ST_ERR_HANDLE, "using released element throws");

        try (Element scoped = app.createWithProps("Text", null, null)) {
            check(scoped.alive(), "try-with-resources element alive");
        }
        check(true, "element closed without crash");

        Element moved = app.createWithProps("Text", null, null);
        Element holder = app.find("#title");
        holder.addChild(moved);
        check(!moved.alive(), "child handle retired after addChild");

        // ── 9. 主循环 + JVM GC ──
        System.out.println("\n[9] main loop + forced GC");
        for (int i = 1; i <= 3; i++) {
            int frame = app.tickOnce();
            check(frame == i, "tick returned frame " + frame);
        }
        // 强制 full GC 三次，验证 JVM GC 不会撕裂 C++ 侧状态
        for (int round = 0; round < 3; round++) {
            System.gc();
            int frame = app.tickOnce();
            check(frame > 3, "tick after System.gc() #" + (round + 1) + " -> frame " + frame);
        }
        int ran = app.run(2, 0);
        check(ran == 2, "run(2) ran " + ran + " frames");
        check(app.metricsJson().length() > 0, "metrics non-empty");

        // ── 10. 截图 ──
        System.out.println("\n[10] capture");
        String shotPath = app.capture();
        check(shotPath != null && !shotPath.isEmpty(), "capture path = " + shotPath);
        if (shotPath != null && !shotPath.isEmpty()) {
            Path path = Path.of(shotPath);
            if (Files.exists(path)) {
                long size = Files.size(path);
                check(size > 0, "screenshot exists (" + size + " bytes)");
                Files.delete(path);
            }
        }
        String hash1 = app.captureHash();
        String hash2 = app.captureHash();
        check(hash1.length() > 0, "captureHash = " + hash1);
        check(hash1.equals(hash2), "same frame -> same hash");

        // ── 11. 主题 ──
        System.out.println("\n[11] theme");
        app.themeMode("dark");
        app.themeMode("light");
        check(true, "themeMode light/dark accepted");

        // ── 12. 错误分流 ──
        System.out.println("\n[12] error taxonomy");
        checkThrows(() -> Shuangtian.componentProperties("NoSuch__"),
            Shuangtian.ST_ERR_NOT_FOUND, "unknown component -> NOT_FOUND");

        // ── 13. 线程约束（Java 特有） ──
        System.out.println("\n[13] thread affinity enforcement");
        final int[] wrongThreadCode = {0};
        Thread other = new Thread(() -> {
            try {
                app.tickOnce();
            } catch (Shuangtian.StException e) {
                wrongThreadCode[0] = e.code;
            }
        }, "wrong-thread");
        other.start();
        other.join();
        check(wrongThreadCode[0] == Shuangtian.ST_ERR_STATE,
            "tick() from another thread is rejected (code=" + wrongThreadCode[0] + ")");

        // ── 14. 销毁 ──
        System.out.println("\n[14] destroy");
        app.requestQuit();
        check(app.shouldQuit(), "quit flag set");
        app.destroy();
        check(true, "destroy ok");

        App app2 = App.createApp("java-test-2");
        app2.start();
        check(app2.controlPort() > 0, "can create another app after destroy");
        app2.close();

        System.out.println("\n=== " + passed + " passed, " + failures.size() + " failed ===");
        for (String failure : failures) {
            System.out.println("  FAILED: " + failure);
        }
        System.exit(failures.size());
    }
}
