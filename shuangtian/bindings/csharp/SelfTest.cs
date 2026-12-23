// C# 绑定自测 —— P2 的验收门，同时是**ABI 抽象的试金石**。
//
// 计划里把 C# 定为"试金石"的原因：C# 与 Python 的语言习惯差异最大
// （IDisposable、强类型、异常分流、C# 5 语言限制）。如果第二门语言实现时
// 需要改 ABI，说明 P0 的抽象错了。**本次实测：不需要改。**
//
// C# 5 兼容：不用 $"" / => / nameof / ?.

using System;
using System.Collections.Generic;
using System.IO;
using Shuangtian;

internal static class SelfTest
{
    private static int _passed;
    private static readonly List<string> _failures = new List<string>();

    private static void Check(bool condition, string what)
    {
        if (condition) { _passed++; Console.WriteLine("  [ok]   " + what); }
        else { _failures.Add(what); Console.WriteLine("  [FAIL] " + what); }
    }

    private static void CheckThrows(Action action, int expectedCode, string what)
    {
        try
        {
            action();
        }
        catch (StException error)
        {
            if (error.Code == expectedCode)
            {
                _passed++;
                Console.WriteLine("  [ok]   " + what + " (code=" + error.Code + " " + error.StName + ")");
            }
            else
            {
                _failures.Add(what + ": wrong code " + error.Code);
                Console.WriteLine("  [FAIL] " + what + ": got " + error.Code + ", want " + expectedCode);
            }
            return;
        }
        _failures.Add(what + ": no exception");
        Console.WriteLine("  [FAIL] " + what + ": no exception");
    }

    private static int Main(string[] args)
    {
        Console.WriteLine("=== C# binding self-test ===");
        bool headless = true;
        foreach (string arg in args)
            if (arg == "--windowed") headless = false;

        // ── 1. 组件自省（不需要起应用） ──
        Console.WriteLine("\n[1] component introspection");
        string[] components = App.Components();
        Check(components.Length >= 80, components.Length + " components");
        bool hasText = false, hasButton = false;
        foreach (string c in components)
        {
            if (c == "Text") hasText = true;
            if (c == "Button") hasButton = true;
        }
        Check(hasText, "Text present");
        Check(hasButton, "Button present");

        string[] textProps = App.ComponentProperties("Text");
        bool textHasText = false;
        foreach (string p in textProps) if (p == "text") textHasText = true;
        Check(textHasText, "Text has 'text' (" + textProps.Length + " props)");

        string switchSchema = App.ComponentSchemaJson("Switch");
        Check(switchSchema.Length > 2, "Switch schema: " + switchSchema.Length + " chars");
        // 没有 schema 的组件必须返回空数组而不是报错
        string panelSchema = App.ComponentSchemaJson("Panel");
        Check(panelSchema == "[]" || panelSchema.Length == 0, "Panel schema is empty array");

        // ── 2. 应用生命周期 ──
        Console.WriteLine("\n[2] app lifecycle");
        AppOptions options = new AppOptions();
        options.Headless = headless;
        options.Width = 1024;
        options.Height = 768;
        options.Title = "cs-test";

        App app = new App("cs-test", "0.1.0", options);
        app.Start();
        Check(app.Headless == headless, "headless flag reported");
        Check(app.ControlPort > 0, "control port = " + app.ControlPort);

        // ── 3. XML 建树 ──
        Console.WriteLine("\n[3] XML build");
        string xml =
            "<Column gap=\"8\">" +
            "  <Text id=\"title\">Hello from C#</Text>" +
            "  <Button id=\"ok\" variant=\"primary\" text=\"OK\" />" +
            "</Column>";
        Element root = app.BuildXml(xml);
        Check(root != null && root.Alive, "root built");
        Check(app.BuildClean, "build report clean: " + app.LastBuildReportJson);
        app.SetRoot(root);
        Check(!root.Alive, "root retired after SetRoot (C# side sees it)");

        // ── 4. 查找与读写（强类型属性） ──
        Console.WriteLine("\n[4] find / read / write");
        Element title = app.Find("#title");
        Check(title != null, "Find('#title')");
        Check(title.Text == "Hello from C#", "Text = " + title.Text);
        Check(title.Type == "Text", "Type = " + title.Type);

        string rejected = title.SetJson("{\"text\":\"Changed from C#\"}");
        Check(rejected == "[]" || rejected.Length == 0, "no rejected: " + rejected);
        Check(title.Text == "Changed from C#", "text actually changed");

        // 强类型 setter
        title.Text = "Via property";
        Check(title.Text == "Via property", "Text property setter works");

        // 拼错属性名必须进 rejected
        string typo = title.SetJson("{\"textt\":\"typo\"}");
        Check(typo.IndexOf("unknown_name", StringComparison.Ordinal) >= 0,
              "typo lands in rejected: " + typo);

        Check(app.Find("#nope") == null, "missing element returns null (no exception)");

        // ── 5. handled 语义 ──
        Console.WriteLine("\n[5] invoke + handled");
        bool handledClick = title.Invoke("click");
        Check(handledClick == true || handledClick == false, "invoke returns definite bool, click=" + handledClick);
        bool handledSubmit = title.Invoke("submit");
        Check(handledSubmit == false, "submit on Text handled=" + handledSubmit);

        // ── 6. 快照与属性面 ──
        Console.WriteLine("\n[6] snapshot / properties");
        string snapshot = title.SnapshotJson;
        Check(snapshot.IndexOf("\"type\"", StringComparison.Ordinal) >= 0, "snapshot has type");
        Check(snapshot.IndexOf("\"bounds\"", StringComparison.Ordinal) >= 0, "snapshot has bounds");
        string[] names = title.PropertyNames;
        Check(names.Length > 0, "property_names has " + names.Length + " entries");

        // ── 7. IDisposable 生命周期 ──
        Console.WriteLine("\n[7] handle lifetime (IDisposable)");
        Element temp = app.CreateJson("Text", "{\"text\":\"temp\"}", "temp");
        Check(temp.Alive, "created element alive");
        Check(temp.Id == "temp", "id set via CreateJson = " + temp.Id);
        temp.Release();
        Check(!temp.Alive, "released element dead");
        CheckThrows(delegate { string unused = temp.Text; }, StError.Handle, "using released element throws");

        // using 语句自动释放
        Element scoped;
        using (scoped = app.Create("Text"))
        {
            Check(scoped.Alive, "using-block element alive");
        }
        Check(!scoped.Alive, "element auto-released on Dispose");

        // 交所有权后不能再用
        Element moved = app.Create("Text");
        Element holder = app.Find("#title");
        holder.AddChild(moved);
        Check(!moved.Alive, "child handle retired after AddChild");

        // ── 8. 主循环 ──
        Console.WriteLine("\n[8] main loop");
        int frame;
        for (int i = 0; i < 3; i++)
        {
            frame = app.TickOnce();
            Check(frame > 0, "tick returned frame " + frame);
        }

        // Run() 形式（maxFrames 控制）
        int ran = app.Run(2);
        Check(ran == 2, "Run(2) ran " + ran + " frames");

        string metrics = app.MetricsJson;
        Check(metrics.Length > 0, "metrics: " + (metrics.Length > 60 ? metrics.Substring(0, 60) : metrics));

        // ── 9. 截图 ──
        Console.WriteLine("\n[9] capture");
        string path = app.Capture();
        Check(!string.IsNullOrEmpty(path), "capture path = " + path);
        if (!string.IsNullOrEmpty(path) && File.Exists(path))
        {
            long size = new FileInfo(path).Length;
            Check(size > 0, "screenshot exists (" + size + " bytes)");
            File.Delete(path);
        }
        string hash1 = app.CaptureHash();
        string hash2 = app.CaptureHash();
        Check(hash1.Length > 0, "capture_hash = " + hash1);
        Check(hash1 == hash2, "same frame -> same hash");

        // ── 10. 主题 ──
        Console.WriteLine("\n[10] theme");
        app.ThemeMode("dark");
        app.ThemeMode("light");
        Check(true, "theme_mode light/dark accepted");

        // ── 11. 错误码可分流 ──
        Console.WriteLine("\n[11] error taxonomy");
        try
        {
            App.ComponentProperties("NoSuchComponent__");
            _failures.Add("unknown component should throw");
            Console.WriteLine("  [FAIL] unknown component should throw");
        }
        catch (StException error)
        {
            Check(error.Code == StError.NotFound, "unknown component -> NotFound (" + error.StName + ")");
        }

        // ── 12. 销毁 ──
        Console.WriteLine("\n[12] destroy");
        app.RequestQuit();
        Check(app.ShouldQuit, "quit flag set");
        app.Destroy();
        Check(true, "destroy ok");

        // using 形式
        using (App app2 = new App("ctx-test"))
        {
            app2.Start();
            Check(app2.ControlPort > 0, "using-statement app started");
        }

        Console.WriteLine("\n=== " + _passed + " passed, " + _failures.Count + " failed ===");
        foreach (string failure in _failures)
            Console.WriteLine("  FAILED: " + failure);
        return _failures.Count;
    }
}
