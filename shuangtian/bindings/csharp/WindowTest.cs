using System;
using System.Collections.Generic;
using Shuangtian;

/// <summary>多窗口自测（C# 侧）。</summary>
public static class WindowTest
{
    private static int _passed = 0;
    private static readonly List<string> Failures = new List<string>();

    private static void Check(bool condition, string what)
    {
        if (condition) { _passed++; Console.WriteLine("  [ok]   " + what); }
        else { Failures.Add(what); Console.WriteLine("  [FAIL] " + what); }
    }

    public static int Main()
    {
        Console.WriteLine("=== 多窗口自测（C#）===");

        AppOptions options = new AppOptions();
        options.Headless = true;
        App app = new App("multiwindow", "0.1.0", options);
        app.Start();
        app.SetRoot(app.BuildXml("<Column><Text id=\"main-label\">主窗口</Text></Column>"));
        app.TickOnce();

        Console.WriteLine("\n[1] 初始状态");
        Check(app.WindowCount() == 1, "只有主窗口（count == 1）");
        Check(app.WindowIds().Contains("main"), "ids 含 main");
        Check(app.WindowState("main").Contains("\"id\":\"main\""), "main 的 state 可读");

        Console.WriteLine("\n[2] 创建子窗口");
        string palette = app.CreateWindow("palette", "调色板", 320, 240);
        Check(palette == "palette", "创建成功，id = " + palette);
        Check(app.WindowCount() == 2, "窗口数变成 2");
        string autoId = app.CreateWindow("", "自动命名", 200, 150);
        Check(autoId.StartsWith("win-"), "自动命名 = " + autoId);
        Check(app.WindowCount() == 3, "窗口数变成 3");

        Console.WriteLine("\n[3] id 校验");
        bool threw = false;
        try { app.CreateWindow("palette", "重复", 100, 100); }
        catch (Exception) { threw = true; }
        Check(threw, "重复 id 被拒绝");
        threw = false;
        try { app.CreateWindow("main", "占用保留名", 100, 100); }
        catch (Exception) { threw = true; }
        Check(threw, "保留名 main 被拒绝");

        Console.WriteLine("\n[4] 独立的界面树");
        app.SetWindowRoot("palette",
            app.BuildXml("<Column><Text id=\"palette-label\">色板</Text></Column>"));
        app.TickOnce();
        Check(app.WindowFind("palette", "#palette-label") != null,
            "在 palette 里找得到 palette-label");
        Check(app.WindowFind("main", "#palette-label") == null,
            "在主窗口里找不到 palette 的元素（树是独立的）");
        Check(app.WindowFind("main", "#main-label") != null, "主窗口自己的元素仍在");

        Console.WriteLine("\n[5] 单次 tick 驱动全部窗口");
        app.SetWindowRoot("palette",
            app.BuildXml("<Column><Canvas id=\"sub-viz\" width=\"100\" height=\"50\" /></Column>"));
        app.TickOnce();
        Element subViz = app.WindowFind("palette", "#sub-viz");
        Check(subViz != null, "子窗口里的 Canvas 就位");
        if (subViz != null)
        {
            subViz.SetCommands(
                "[{\"op\":\"clear\",\"color\":\"#000\"}," +
                "{\"op\":\"line\",\"x1\":0,\"y1\":0,\"x2\":50,\"y2\":50,\"stroke\":\"#fff\"}]");
            app.TickOnce();
            Check(subViz.PaintedCount() == 2,
                "子窗口的 Canvas 在同一 tick 里被绘制（painted = " + subViz.PaintedCount() + "）");
        }

        Console.WriteLine("\n[6] 主窗口保护");
        threw = false;
        try { app.DestroyWindow("main"); }
        catch (Exception) { threw = true; }
        Check(threw, "销毁 main 被拒绝");
        Check(app.WindowCount() == 3, "拒绝后窗口数不变");

        Console.WriteLine("\n[7] 销毁子窗口");
        app.DestroyWindow("palette");
        Check(app.WindowCount() == 2, "窗口数回到 2");
        Check(!app.WindowIds().Contains("palette"), "ids 里不再有 palette");
        Check(app.CreateWindow("palette", "复用", 200, 200) == "palette", "销毁后同名 id 可复用");

        Console.WriteLine("\n[8] 找不到窗口的处理");
        Check(app.WindowFind("nosuchwindow", "#x") == null, "find 返回 null");
        Check(app.WindowState("nosuchwindow").Contains("nosuchwindow"),
            "state 仍返回结构化信息（便于排障）");
        Check(app.WindowState("nosuchwindow").Contains("\"visible\":false"),
            "未知窗口 visible = false");

        Console.WriteLine("\n[9] 关闭请求 / 焦点窗口");
        Check(!app.WindowCloseRequested("main"), "主窗口未请求关闭");
        Check(!app.WindowCloseRequested("nosuchwindow"), "未知窗口不算请求关闭");
        Check(app.FocusedWindow() == "main", "焦点窗口 = " + app.FocusedWindow());

        app.Destroy();
        Console.WriteLine("\n=== " + _passed + " passed, " + Failures.Count + " failed ===");
        foreach (string failure in Failures) Console.WriteLine("  FAILED: " + failure);
        return Failures.Count;
    }
}
