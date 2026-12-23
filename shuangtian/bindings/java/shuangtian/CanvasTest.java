package shuangtian;

import java.util.ArrayList;
import java.util.List;

/** Canvas 自定义绘制自测：Java 侧算数据 → 推指令 → C++ 绘制 → 截图核验。 */
public final class CanvasTest {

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

    /** 在 Java 里算正弦波，生成绘制指令（宿主算数据、C++ 绘制）。 */
    private static String buildWave(int samples) {
        StringBuilder sb = new StringBuilder("[");
        sb.append("{\"op\":\"clear\",\"color\":\"#0d1117\"}");
        for (int i = 1; i < 4; i++) {
            double y = 200.0 * i / 4.0;
            sb.append(String.format(java.util.Locale.ROOT,
                ",{\"op\":\"line\",\"x1\":0,\"y1\":%s,\"x2\":400,\"y2\":%s,"
                + "\"stroke\":\"#1f2937\",\"width\":1}", y, y));
        }
        sb.append(",{\"op\":\"polyline\",\"points\":[");
        for (int i = 0; i < samples; i++) {
            double x = 400.0 * i / (samples - 1);
            double y = 100.0 - 60.0 * Math.sin((double) i / samples * 4 * Math.PI);
            if (i > 0) sb.append(',');
            sb.append(String.format(java.util.Locale.ROOT, "[%.2f,%.2f]", x, y));
        }
        sb.append("],\"stroke\":\"#38bdf8\",\"width\":2}");
        sb.append(",{\"op\":\"circle\",\"cx\":400,\"cy\":100,\"r\":5,\"fill\":\"#f87171\"}");
        sb.append(",{\"op\":\"text\",\"x\":8,\"y\":20,\"text\":\"signal (java)\","
            + "\"size\":14,\"color\":\"#e6edf3\"}");
        sb.append("]");
        return sb.toString();
    }

    public static void main(String[] args) {
        System.out.println("=== Java Canvas 绘制自测 ===");

        App.Options options = new App.Options();
        options.headless = true;
        options.width = 480;
        options.height = 320;
        App app = App.create("canvas-java", "0.1.0", options);

        // ⚠ 必须先 start 再 buildXml：headless 下布局要到后端就绪后才跑，
        // 否则所有元素 bounds 是 0×0（画了也看不见）。
        app.start();

        Element root = app.buildXml(
            "<Column gap=\"8\">\n"
            + "  <Text id=\"title\">Canvas demo</Text>\n"
            + "  <Canvas id=\"wave\" width=\"400\" height=\"200\" label=\"正弦波形\" />\n"
            + "</Column>");
        app.setRoot(root);
        app.tickOnce();

        Element wave = app.find("#wave");
        check(wave != null, "Canvas 元素就位");

        System.out.println("\n[1] 提交绘制指令");
        wave.setCommands(buildWave(60));
        String diagnostics = wave.canvasDiagnostics();
        check("[]".equals(diagnostics), "无诊断: " + diagnostics);

        System.out.println("\n[2] 读回指令");
        String readback = wave.commands();
        check(readback.contains("polyline"), "读回含 polyline");

        System.out.println("\n[3] 绘制计数");
        app.tickOnce();
        int painted = wave.paintedCount();
        check(painted == 7, "本帧画了 " + painted + " 条（期望 7）");

        System.out.println("\n[4] 截图核验");
        String shot = app.capture();
        check(shot != null && !shot.isEmpty(), "截图: " + shot);

        System.out.println("\n[5] 改指令 → 画面变化");
        String before = app.captureHash();
        wave.setCommands("[{\"op\":\"clear\",\"color\":\"#ffffff\"}]");
        app.tickOnce();
        String after = app.captureHash();
        check(!before.equals(after), "哈希变化（" + before + " → " + after + "）");

        System.out.println("\n[6] 一条笔误不让整张图空白");
        wave.setCommands(
            "[{\"op\":\"clear\",\"color\":\"#101010\"},"
            + "{\"op\":\"nosuchop\"},"
            + "{\"op\":\"line\",\"x1\":0,\"y1\":0,\"x2\":50,\"y2\":50,\"stroke\":\"#fff\"}]");
        String diagnostics2 = wave.canvasDiagnostics();
        check(diagnostics2.contains("nosuchop"), "诊断指出未知 op");
        app.tickOnce();
        check(wave.paintedCount() == 2, "合法指令照画（" + wave.paintedCount() + " 条）");

        app.destroy();

        System.out.println("\n=== " + passed + " passed, " + failures.size() + " failed ===");
        for (String failure : failures) {
            System.out.println("  FAILED: " + failure);
        }
        System.exit(failures.size());
    }
}
