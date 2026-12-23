using System;
using System.Collections.Generic;
using Shuangtian;

/// <summary>事件回调（UI → 宿主代码）自测：C#。</summary>
public static class EventTest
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
        Console.WriteLine("=== C# 事件回调自测 ===");

        AppOptions options = new AppOptions();
        options.Headless = true;
        App app = new App("ev-csharp", "0.1.0", options);
        Element root = app.BuildXml(
            "<Column>\n" +
            "  <Button id=\"save\" text=\"save\" />\n" +
            "  <Button id=\"cancel\" text=\"cancel\" />\n" +
            "</Column>");
        app.SetRoot(root);
        app.Start();
        app.TickOnce();
        app.PollEventsJson();

        Console.WriteLine("\n[1] 合成事件能被宿主收到");
        Element save = app.Find("#save");
        save.Invoke("click");
        app.TickOnce();
        string raw = app.PollEventsJson();
        Check(raw.Contains("\"kind\":\"click\""), "收到 click: " + Abbreviate(raw));
        Check(raw.Contains("\"id\":\"save\""), "目标 id = save");
        Check(raw.Contains("\"type\":\"Button\""), "类型 = Button");

        Console.WriteLine("\n[2] 分派器（On / Pump）");
        List<string> received = new List<string>();
        app.On("click", "#save", e => received.Add("save:" + e));
        app.On("click", "*", e => received.Add("any:" + e));
        save.Invoke("click");
        app.TickOnce();
        int count = app.Pump();
        Check(count == 2, "分派 " + count + " 个处理器");
        Check(received.Exists(s => s.StartsWith("save:")), "精确匹配命中");

        Console.WriteLine("\n[3] 不命中不触发");
        received.Clear();
        Element cancel = app.Find("#cancel");
        cancel.Invoke("click");
        app.TickOnce();
        app.Pump();
        Check(!received.Exists(s => s.StartsWith("save:")), "点 cancel 不触发 save");

        Console.WriteLine("\n[4] Off 注销");
        int removed = app.Off("click", "#save");
        Check(removed == 1, "移除 " + removed + " 个");
        received.Clear();
        save.Invoke("click");
        app.TickOnce();
        app.Pump();
        Check(received.Count == 1 && received[0].StartsWith("any:"), "只剩通配符");

        Console.WriteLine("\n[5] 订阅过滤");
        app.Off("click", null);
        app.Subscribe(new string[] { "click" });
        save.Invoke("click");
        app.TickOnce();
        string filtered = app.PollEventsJson();
        Check(!filtered.Contains("focus"), "只收 click，不含 focus");
        app.Subscribe(null);

        Console.WriteLine("\n[6] 队列上限");
        app.On("click", "*", e => { });
        for (int i = 0; i < 800; i++) save.Invoke("click");
        app.TickOnce();
        int dispatched = app.Pump();
        Check(dispatched == 512, "队列上限 512，实际 " + dispatched);
        Check(app.LastDropped > 0, "丢弃被报告: " + app.LastDropped);

        Console.WriteLine("\n[7] RunEvents 主循环");
        App app2 = new App("ev-csharp-2", new AppOptions { Headless = true });
        Element root2 = app2.BuildXml("<Column><Button id=\"b\" text=\"B\" /></Column>");
        app2.SetRoot(root2);
        app2.Start();
        app2.TickOnce();
        app2.PollEventsJson();
        int hits = 0;
        app2.On("click", "*", e => hits++);
        Element b = app2.Find("#b");
        b.Invoke("click");
        int frames = app2.RunEvents(3, 0);
        Check(frames == 3, "跑了 " + frames + " 帧");
        Check(hits >= 1, "主循环里分派到了 " + hits + " 次");
        app2.Destroy();

        app.Destroy();

        Console.WriteLine("\n=== " + _passed + " passed, " + Failures.Count + " failed ===");
        foreach (string failure in Failures) Console.WriteLine("  FAILED: " + failure);
        return Failures.Count;
    }

    private static string Abbreviate(string text)
    {
        return text.Length <= 90 ? text : text.Substring(0, 90) + "...";
    }
}
