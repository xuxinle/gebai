package shuangtian;

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.StandardCopyOption;

/** 霜天六语言示例（Java 版）。与 Python 版跑同一份界面、同一张图。 */
public final class ExampleDemo {

    private static final String UI_XML =
        "<Column gap=\"10\" padding=\"16\">\n"
        + "  <Text id=\"title\" size=\"20\" weight=\"bold\">霜天 · Java 示例</Text>\n"
        + "  <Text id=\"hint\" size=\"12\" color=\"#8b949e\">点按钮看事件；Ctrl+S 触发快捷键</Text>\n"
        + "  <Row gap=\"8\">\n"
        + "    <Button id=\"btn-a\" text=\"加一次点击\" />\n"
        + "    <Button id=\"btn-b\" text=\"换个颜色\" />\n"
        + "  </Row>\n"
        + "  <Canvas id=\"chart\" width=\"360\" height=\"180\" label=\"正弦波形图\" />\n"
        + "  <Text id=\"status\" size=\"12\" color=\"#58a6ff\">等待操作…</Text>\n"
        + "</Column>";

    /** 造波形图：数据在 Java 里算，绘制在 C++ 发生。 */
    static String chartCommands(double phase) {
        StringBuilder sb = new StringBuilder("[");
        sb.append("{\"op\":\"clear\",\"color\":\"#0d1117\"}");
        for (int i = 1; i < 4; i++) {
            double y = 180.0 * i / 4.0;
            sb.append(String.format(java.util.Locale.ROOT,
                ",{\"op\":\"line\",\"x1\":0,\"y1\":%s,\"x2\":360,\"y2\":%s,"
                + "\"stroke\":\"#21262d\",\"width\":1}", y, y));
        }
        for (int i = 1; i < 6; i++) {
            double x = 360.0 * i / 6.0;
            sb.append(String.format(java.util.Locale.ROOT,
                ",{\"op\":\"line\",\"x1\":%s,\"y1\":0,\"x2\":%s,\"y2\":180,"
                + "\"stroke\":\"#21262d\",\"width\":1}", x, x));
        }
        sb.append(",{\"op\":\"polyline\",\"points\":[");
        for (int i = 0; i < 64; i++) {
            double x = 360.0 * i / 63.0;
            double y = 90.0 - 55.0 * Math.sin((double) i / 64.0 * 4 * Math.PI + phase);
            if (i > 0) sb.append(',');
            sb.append(String.format(java.util.Locale.ROOT, "[%.2f,%.2f]", x, y));
        }
        sb.append("],\"stroke\":\"#38bdf8\",\"width\":2}");
        sb.append(",{\"op\":\"line\",\"x1\":0,\"y1\":90,\"x2\":360,\"y2\":90," +
                  "\"stroke\":\"#30363d\",\"width\":1}");
        sb.append(",{\"op\":\"circle\",\"cx\":360,\"cy\":90,\"r\":5,\"fill\":\"#f87171\"}");
        sb.append("]");
        return sb.toString();
    }

    public static void main(String[] args) {
        System.out.println("=== 霜天 Java 示例 ===");

        App.Options options = new App.Options();
        options.headless = true;
        options.width = 440;
        options.height = 420;
        App app = App.create("demo-java", "0.1.0", options);
        app.start();

        // ① 建界面
        app.setRoot(app.buildXml(UI_XML));
        app.tickOnce();
        System.out.println("① 界面已建：windowCount=" + app.windowCount()
            + ", viewport=" + app.viewport());

        // ② 画图
        Element chart = app.find("#chart");
        chart.setCommands(chartCommands(0.0));
        app.tickOnce();
        System.out.println("② Canvas 已画：" + chart.paintedCount()
            + " 条指令，诊断=" + chart.canvasDiagnostics());

        // ③ 事件 + 交互
        final int[] clicks = {0};
        app.on("click", "#btn-a", event -> {
            clicks[0]++;
            app.find("#status").set("text", "按钮 A 被点了 " + clicks[0] + " 次");
            app.tickOnce();
        });
        Element btnA = app.find("#btn-a");
        boolean handledClick = false;
        for (int i = 0; i < 2; i++) {
            handledClick = btnA.invoke("click");
            app.tickOnce();
            app.pump();
        }
        System.out.println("③ 事件：点击处理了 " + clicks[0] + " 次（invoke 返回 "
            + handledClick + "），状态文本 = " + app.find("#status").text());

        // ④ 快捷键
        app.registerShortcut("s", App.MOD_CTRL, "demo.save");
        app.pollEventsJson();
        boolean handledShortcut = app.simulateShortcut("s", App.MOD_CTRL);
        app.tickOnce();
        String shortcutEvents = app.pollEventsJson();
        System.out.println("④ 快捷键：Ctrl+S handled=" + handledShortcut
            + ", 事件含登记名=" + shortcutEvents.contains("demo.save"));

        // ⑤ 焦点 / 命中 / 无障碍
        boolean focused = btnA.focus();
        app.tickOnce();
        System.out.println("⑤ 焦点=" + focused + "/" + app.focusedId()
            + ", bounds=" + btnA.bounds()
            + ", 光标=" + btnA.cursorAt(Integer.MIN_VALUE, Integer.MIN_VALUE)
            + ", 画布无障碍=" + (chart.semantics().contains("\"image\"") ? "image" : "?"));

        // ⑥ 多窗口
        String palette = app.createWindow("palette", "调色板", 240, 160);
        app.setWindowRoot(palette, app.buildXml(
            "<Column padding=\"12\"><Text id=\"p-title\">子窗口</Text>"
            + "<Canvas id=\"p-viz\" width=\"180\" height=\"80\" /></Column>"));
        app.tickOnce();
        Element subViz = app.windowFind(palette, "#p-viz");
        if (subViz != null) {
            subViz.setCommands(
                "[{\"op\":\"clear\",\"color\":\"#161b22\"},"
                + "{\"op\":\"circle\",\"cx\":90,\"cy\":40,\"r\":30,\"fill\":\"#238636\"},"
                + "{\"op\":\"text\",\"x\":8,\"y\":20,\"text\":\"子窗口\",\"size\":12,"
                + "\"color\":\"#e6edf3\"}]");
            app.tickOnce();
            System.out.println("⑥ 多窗口：ids=" + app.windowIds()
                + ", 子窗画布画了 " + subViz.paintedCount() + " 条");
        }

        // ⑦ 换相位
        String hashBefore = app.captureHash();
        chart.setCommands(chartCommands(Math.PI / 2));
        app.tickOnce();
        String hashAfter = app.captureHash();
        System.out.println("⑦ 改指令后画面变化：" + hashBefore + " → " + hashAfter
            + " (" + (hashBefore.equals(hashAfter) ? "没变！" : "变了") + ")");

        // ⑧ 截图落盘
        String shot = app.capture();
        String target = args.length > 0 ? args[0] : "demo-java.png";
        try {
            Files.copy(Paths.get(shot), Paths.get(target), StandardCopyOption.REPLACE_EXISTING);
            Files.deleteIfExists(Paths.get(shot));
            System.out.println("⑧ 截图：" + Paths.get(target).toAbsolutePath());
        } catch (IOException error) {
            System.out.println("⑧ 截图失败：" + error.getMessage());
        }

        app.destroy();
        System.out.println("\n=== Java 示例完成 ===");
    }
}
