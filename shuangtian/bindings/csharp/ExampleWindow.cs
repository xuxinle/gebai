using System;
using System.IO;
using System.Text;
using System.Threading;
using Shuangtian;

/// <summary>霜天常驻窗口示例（C#）。</summary>
public static class ExampleWindow
{
    private const string UiXml =
        "<Column gap=\"10\" padding=\"16\">\n" +
        "  <Text id=\"title\" size=\"20\" weight=\"bold\">霜天 · 常驻窗口（C#）</Text>\n" +
        "  <Text id=\"hint\" size=\"12\" color=\"#8b949e\">点按钮、按 Ctrl+S、关窗口都能看到反应</Text>\n" +
        "  <Row gap=\"8\">\n" +
        "    <Button id=\"btn-add\" text=\"点我 +1\" />\n" +
        "    <Button id=\"btn-wave\" text=\"切换波形\" />\n" +
        "  </Row>\n" +
        "  <Canvas id=\"chart\" width=\"360\" height=\"180\" label=\"波形图\" />\n" +
        "  <Text id=\"status\" size=\"12\" color=\"#58a6ff\">等待操作…</Text>\n" +
        "</Column>";

    
    public static int Main(string[] args)
    {
        int maxFrames = 0;
        for (int i = 0; i < args.Length - 1; i++)
        {
            if (args[i] == "--frames") int.TryParse(args[i + 1], out maxFrames);
        }

        AppOptions options = new AppOptions();
        options.Width = 520;
        options.Height = 560;
        options.Title = "霜天 · 常驻窗口（C#）";
        options.FillWorkArea = false;      // 默认 true 会铺满工作区
        options.Decorations = true;        // 默认 false 是无边框
        options.Renderer = "software";     // 必须显式给：否则升 GPU 后截图空白

        App app = new App("resident-csharp", "0.1.0", options);
        app.Start();
        string metrics = app.MetricsJson;
        Console.WriteLine("后端/视口：" + metrics);
        Console.WriteLine("视口 = " + app.Viewport());

        app.SetRoot(app.BuildXml(UiXml));
        app.TickOnce();

        int[] clicks = new int[1];
        double[] phase = new double[1];
        Element chart = app.Find("#chart");
        Element status = app.Find("#status");

        Action repaint = delegate { chart.SetCommands(Wave.Chart(phase[0])); };
        repaint();
        app.TickOnce();

        app.On("click", "#btn-add", delegate(string eventJson)
        {
            clicks[0]++;
            status.Set("text", "被点了 " + clicks[0] + " 次");
            Console.WriteLine("  点击 #" + clicks[0]);
        });

        app.On("click", "#btn-wave", delegate(string eventJson)
        {
            phase[0] += Math.PI / 2;
            repaint();
            status.Set("text", "波形相位 " + phase[0].ToString("F2"));
            Console.WriteLine("  切换波形 → 相位 " + phase[0].ToString("F2"));
        });

        app.RegisterShortcut("s", App.ModCtrl, "demo.save");

        Console.WriteLine("\n窗口已弹出，关掉它（或 Ctrl+C）退出。\n");

        int frame = 0;
        DateTime started = DateTime.Now;
        while (!app.ShouldQuit)
        {
            app.TickOnce();     // 排版 + 绘制 + 送显
            app.Pump();         // 分派事件
            frame++;
            if (maxFrames > 0 && frame >= maxFrames) break;
            Thread.Sleep(16);   // 让出 CPU（不睡就是满核）
        }

        double elapsed = (DateTime.Now - started).TotalSeconds;
        double fps = elapsed > 0 ? frame / elapsed : 0;
        Console.WriteLine("\n共 " + frame + " 帧 / " + elapsed.ToString("F1") + " 秒 ≈ "
            + fps.ToString("F0") + " fps");
        Console.WriteLine("点击 " + clicks[0] + " 次，最后状态文本 = " + status.Text);

        app.Destroy();
        Console.WriteLine("窗口已关闭");
        return 0;
    }
}
