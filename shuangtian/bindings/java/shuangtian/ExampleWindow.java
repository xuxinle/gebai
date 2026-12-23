package shuangtian;

/** 霜天常驻窗口示例（Java）。 */
public final class ExampleWindow {

    private static final String UI_XML =
        "<Column gap=\"10\" padding=\"16\">\n"
        + "  <Text id=\"title\" size=\"20\" weight=\"bold\">霜天 · 常驻窗口（Java）</Text>\n"
        + "  <Text id=\"hint\" size=\"12\" color=\"#8b949e\">点按钮、按 Ctrl+S、关窗口都能看到反应</Text>\n"
        + "  <Row gap=\"8\">\n"
        + "    <Button id=\"btn-add\" text=\"点我 +1\" />\n"
        + "    <Button id=\"btn-wave\" text=\"切换波形\" />\n"
        + "  </Row>\n"
        + "  <Canvas id=\"chart\" width=\"360\" height=\"180\" label=\"波形图\" />\n"
        + "  <Text id=\"status\" size=\"12\" color=\"#58a6ff\">等待操作…</Text>\n"
        + "</Column>";

    // 波形绘制复用 ExampleDemo.chartCommands，本文件不写波形代码。
    // 早先这里有一份 27 行 buildWave，与 demo 的是同一算法两次手写（只差画布尺寸）。
    private static String buildWave(double phase) { return ExampleDemo.chartCommands(phase); }

    public static void main(String[] args) {
        int maxFrames = 0;
        for (int i = 0; i < args.length - 1; i++) {
            if ("--frames".equals(args[i])) {
                try {
                    maxFrames = Integer.parseInt(args[i + 1]);
                } catch (NumberFormatException ignored) {
                    maxFrames = 0;
                }
            }
        }

        App.Options options = new App.Options();
        options.width = 520;
        options.height = 560;
        options.title = "霜天 · 常驻窗口（Java）";
        options.fillWorkArea = false;   // 默认 true 会铺满工作区
        options.decorations = true;     // 默认 false 是无边框
        // 必须显式给渲染器：留空会 defer_gpu 后台升 GPU，之后截图是空白
        options.renderer = "software";

        App app = App.create("resident-java", "0.1.0", options);
        app.start();
        System.out.println("指标 = " + app.metricsJson());
        System.out.println("视口 = " + app.viewport());

        app.setRoot(app.buildXml(UI_XML));
        app.tickOnce();

        final int[] clicks = {0};
        final double[] phase = {0.0};
        Element chart = app.find("#chart");
        Element status = app.find("#status");

        chart.setCommands(buildWave(0.0));
        app.tickOnce();

        app.on("click", "#btn-add", event -> {
            clicks[0]++;
            status.set("text", "被点了 " + clicks[0] + " 次");
            System.out.println("  点击 #" + clicks[0]);
        });

        app.on("click", "#btn-wave", event -> {
            phase[0] += Math.PI / 2;
            chart.setCommands(buildWave(phase[0]));
            status.set("text", String.format(java.util.Locale.ROOT, "波形相位 %.2f", phase[0]));
            System.out.println("  切换波形 → 相位 " + String.format(java.util.Locale.ROOT, "%.2f", phase[0]));
        });

        app.registerShortcut("s", App.MOD_CTRL, "demo.save");

        System.out.println("\n窗口已弹出，关掉它（或 Ctrl+C）退出。\n");

        int frame = 0;
        long started = System.nanoTime();
        while (!app.shouldQuit()) {
            app.tickOnce();     // 排版 + 绘制 + 送显
            app.pump();         // 分派事件
            frame++;
            if (maxFrames > 0 && frame >= maxFrames) break;
            try {
                Thread.sleep(16);   // 让出 CPU
            } catch (InterruptedException interrupted) {
                Thread.currentThread().interrupt();
                break;
            }
        }

        double elapsed = (System.nanoTime() - started) / 1_000_000_000.0;
        double fps = elapsed > 0 ? frame / elapsed : 0;
        System.out.printf(java.util.Locale.ROOT, "%n共 %d 帧 / %.1f 秒 ≈ %.0f fps%n",
            frame, elapsed, fps);
        System.out.println("点击 " + clicks[0] + " 次，最后状态文本 = " + status.text());

        app.destroy();
        System.out.println("窗口已关闭");
    }
}
