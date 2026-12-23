using System;
using System.Collections.Generic;
using Shuangtian;

/// <summary>阶段 3 六语言封装自测（C# 侧）。</summary>
public static class Stage3Test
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
        Console.WriteLine("=== 阶段 3 控制面自测（C#）===");

        AppOptions options = new AppOptions();
        options.Headless = true;
        App app = new App("stage3", "0.1.0", options);
        app.Start();

        Element root = app.BuildXml(
            "<Column gap=\"8\">\n" +
            "  <Text id=\"title\">控制面</Text>\n" +
            "  <Input id=\"field\" />\n" +
            "  <Button id=\"save\" text=\"保存\" />\n" +
            "  <Canvas id=\"viz\" width=\"120\" height=\"60\" label=\"可视化\" />\n" +
            "</Column>");
        app.SetRoot(root);
        app.TickOnce();

        // ── 1. 快捷键 ──
        Console.WriteLine("\n[1] 快捷键");
        app.RegisterShortcut("s", App.ModCtrl, "file.save");
        Check(app.Shortcuts().Contains("\"s\""), "注册后出现在 Shortcuts 里");

        app.PollEventsJson();   // 清空启动期事件
        Check(app.SimulateShortcut("s", App.ModCtrl), "模拟 Ctrl+S 被处理");

        app.TickOnce();
        Check(app.PollEventsJson().Contains("file.save"), "事件里带登记名");
        Check(!app.SimulateShortcut("x", App.ModCtrl), "未注册的 Ctrl+X 不命中");

        app.UnregisterShortcut("s", App.ModCtrl);
        Check(!app.Shortcuts().Contains("\"s\""), "注销后消失");

        // ── 2. DPI / 视口 ──
        Console.WriteLine("\n[2] DPI / 视口");
        Check(app.DeviceScale > 0, "DeviceScale = " + app.DeviceScale);
        Check(app.BufferScale > 0, "BufferScale = " + app.BufferScale);
        Check(app.Viewport().Contains("width"), "Viewport = " + app.Viewport());
        Check(app.WorkArea().Contains("width"), "WorkArea 可读");

        // ── 3. 焦点 ──
        Console.WriteLine("\n[3] 焦点");
        Element field = app.Find("#field");
        Element title = app.Find("#title");
        Check(field.IsFocusable, "Input 可聚焦");
        Check(!title.IsFocusable, "Text 不可聚焦");

        Check(field.Focus(), "Input 接受焦点");
        app.TickOnce();
        Check(field.IsFocused, "Input 现在是聚焦态");
        Check(app.FocusedId() == "field", "FocusedId = " + app.FocusedId());

        Check(!title.Focus(), "Text 拒绝焦点（返回 false）");

        // ── 4. 命中 / 几何 ──
        Console.WriteLine("\n[4] 命中 / 几何");
        string bounds = field.Bounds();
        Check(bounds.Contains("width"), "field.Bounds = " + bounds);

        bool found = false;
        for (int x = 0; x < 400 && !found; x += 20)
            for (int y = 0; y < 300 && !found; y += 5)
                if (app.HitTest(x, y) == "field") found = true;
        Check(found, "扫描能找到命中 #field 的位置");
        Check(app.HitTest(99999, 99999).Length == 0, "窗口外不命中");

        // ── 5. 光标 ──
        Console.WriteLine("\n[5] 光标");
        string cursor = field.CursorAt(int.MinValue, int.MinValue);
        Check(cursor == "text", "Input 上是文本光标（实际 " + cursor + "）");
        string saveCursor = app.Find("#save").CursorAt(int.MinValue, int.MinValue);
        Check(saveCursor == "hand", "Button 上是手形（实际 " + saveCursor + "）");

        // ── 6. 无障碍 ──
        Console.WriteLine("\n[6] 无障碍");
        Element viz = app.Find("#viz");
        string semantics = viz.Semantics();
        Check(semantics.Contains("\"image\""), "Canvas role = image");
        Check(semantics.Contains("可视化"), "Canvas 的 label 出现在语义里");

        viz.SetSemanticsText("改过的描述");
        Check(viz.Semantics().Contains("改过的描述"), "新描述生效");
        Check(app.SemanticsTree().Contains("children"), "语义树含 children");

        // ── 7. WebView 降级 ──
        Console.WriteLine("\n[7] WebView（可选能力降级）");
        Check(!app.WebViewSupported(), "headless 下如实报告不支持");
        string reason = app.WebViewUnsupportedReason();
        Check(reason.Length > 0, "给出人话原因：" + reason);

        string state = app.WebViewState();
        Check(state.Contains("\"supported\":false"), "state 里 supported=false");
        Check(state.Contains("reason"), "state 里带 reason");

        bool threw = false;
        try { app.WebViewNavigate("https://example.com"); }
        catch (Exception error) { threw = error.Message.ToLower().Contains("webview"); }
        Check(threw, "不支持时抛错且说明是 webview 能力不足");

        app.Destroy();

        Console.WriteLine("\n=== " + _passed + " passed, " + Failures.Count + " failed ===");
        foreach (string failure in Failures) Console.WriteLine("  FAILED: " + failure);
        return Failures.Count;
    }
}
