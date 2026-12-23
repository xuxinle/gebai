using System;
using System.Collections.Generic;
using System.IO;
using System.Text;
using Shuangtian;

/// <summary>霜天六语言示例（C# 版）。与 Python 版跑同一份界面、同一张图。</summary>
public static class ExampleDemo
{
    private const string UiXml =
        "<Column gap=\"10\" padding=\"16\">\n" +
        "  <Text id=\"title\" size=\"20\" weight=\"bold\">霜天 · C# 示例</Text>\n" +
        "  <Text id=\"hint\" size=\"12\" color=\"#8b949e\">点按钮看事件；Ctrl+S 触发快捷键</Text>\n" +
        "  <Row gap=\"8\">\n" +
        "    <Button id=\"btn-a\" text=\"加一次点击\" />\n" +
        "    <Button id=\"btn-b\" text=\"换个颜色\" />\n" +
        "  </Row>\n" +
        "  <Canvas id=\"chart\" width=\"360\" height=\"180\" label=\"正弦波形图\" />\n" +
        "  <Text id=\"status\" size=\"12\" color=\"#58a6ff\">等待操作…</Text>\n" +
        "</Column>";

    
    public static int Main(string[] args)
    {
        Console.WriteLine("=== 霜天 C# 示例 ===");

        AppOptions options = new AppOptions();
        options.Headless = true;
        options.Width = 440;
        options.Height = 420;
        App app = new App("demo-csharp", "0.1.0", options);
        app.Start();

        // ① 建界面
        app.SetRoot(app.BuildXml(UiXml));
        app.TickOnce();
        Console.WriteLine("① 界面已建：windowCount=" + app.WindowCount()
            + ", viewport=" + app.Viewport());

        // ② 画图
        Element chart = app.Find("#chart");
        chart.SetCommands(Wave.Chart(0.0));
        app.TickOnce();
        Console.WriteLine("② Canvas 已画：" + chart.PaintedCount()
            + " 条指令，诊断=" + chart.CanvasDiagnostics());

        // ③ 事件 + 交互
        int clicks = 0;
        // C# 的 On 回调签名是 Action<string>（事件 JSON 文本，按需自己解析）
        app.On("click", "#btn-a", delegate(string eventJson)
        {
            clicks++;
            Element status = app.Find("#status");
            if (status != null) status.Set("text", "按钮 A 被点了 " + clicks + " 次");
            app.TickOnce();
        });
        Element btnA = app.Find("#btn-a");
        bool handledClick = false;
        for (int i = 0; i < 2; i++)
        {
            handledClick = btnA.Invoke("click", "");
            app.TickOnce();
            app.Pump();
        }
        Console.WriteLine("③ 事件：点击处理了 " + clicks + " 次（invoke 返回 "
            + handledClick + "），状态文本 = " + app.Find("#status").Text);

        // ④ 快捷键
        app.RegisterShortcut("s", App.ModCtrl, "demo.save");
        app.PollEventsJson();
        bool handledShortcut = app.SimulateShortcut("s", App.ModCtrl);
        app.TickOnce();
        string shortcutEvents = app.PollEventsJson();
        Console.WriteLine("④ 快捷键：Ctrl+S handled=" + handledShortcut
            + ", 事件含登记名=" + shortcutEvents.Contains("demo.save"));

        // ⑤ 焦点 / 命中 / 无障碍
        bool focused = btnA.Focus();
        app.TickOnce();
        string bounds = btnA.Bounds();
        Console.WriteLine("⑤ 焦点=" + focused + "/" + app.FocusedId()
            + ", bounds=" + bounds
            + ", 光标=" + btnA.CursorAt(int.MinValue, int.MinValue)
            + ", 画布无障碍=" + (chart.Semantics().Contains("\"image\"") ? "image" : "?"));

        // ⑥ 多窗口
        string palette = app.CreateWindow("palette", "调色板", 240, 160);
        app.SetWindowRoot(palette, app.BuildXml(
            "<Column padding=\"12\"><Text id=\"p-title\">子窗口</Text>" +
            "<Canvas id=\"p-viz\" width=\"180\" height=\"80\" /></Column>"));
        app.TickOnce();
        Element subViz = app.WindowFind(palette, "#p-viz");
        if (subViz != null)
        {
            subViz.SetCommands(
                "[{\"op\":\"clear\",\"color\":\"#161b22\"}," +
                "{\"op\":\"circle\",\"cx\":90,\"cy\":40,\"r\":30,\"fill\":\"#238636\"}," +
                "{\"op\":\"text\",\"x\":8,\"y\":20,\"text\":\"子窗口\",\"size\":12," +
                "\"color\":\"#e6edf3\"}]");
            app.TickOnce();
            Console.WriteLine("⑥ 多窗口：ids=" + app.WindowIds()
                + ", 子窗画布画了 " + subViz.PaintedCount() + " 条");
        }

        // ⑦ 换相位，验证指令真的驱动画面
        string hashBefore = app.CaptureHash();
        chart.SetCommands(Wave.Chart(Math.PI / 2));
        app.TickOnce();
        string hashAfter = app.CaptureHash();
        Console.WriteLine("⑦ 改指令后画面变化：" + hashBefore + " → " + hashAfter
            + " (" + (hashBefore != hashAfter ? "变了" : "没变！") + ")");

        // ⑧ 截图落盘
        string shot = app.Capture();
        string target = args.Length > 0 ? args[0] : "demo-csharp.png";
        File.Copy(shot, target, true);
        try { File.Delete(shot); } catch (Exception) { }
        Console.WriteLine("⑧ 截图：" + Path.GetFullPath(target));

        app.Destroy();
        Console.WriteLine("\n=== C# 示例完成 ===");
        return 0;
    }
}
