using System;
using System.Collections.Generic;
using Shuangtian;

/// <summary>跨语言回调自测：JS 当场调宿主 C# 函数并拿到返回值。</summary>
public static class CallbackTest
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
        Console.WriteLine("=== C# 跨语言回调自测 ===");

        Console.WriteLine("\n[0] 能力声明");
        Check(App.ExposeSupported(), "ExposeSupported() 为真");

        AppOptions options = new AppOptions();
        options.Headless = true;
        options.EnableScript = true;
        App app = new App("cbtest", "0.1.0", options);

        Console.WriteLine("\n[1] 注册回调");
        int counter = 0;
        app.Callback("test.echo", args => "{\"echo\":" + args + "}");
        app.Callback("test.count", args => { counter++; return "{\"n\":" + counter + "}"; });
        Check(app.Callbacks().Length == 2, "Callbacks() = " + string.Join(",", app.Callbacks()));

        Element root = app.BuildXml("<Column><Text id=\"label\">initial</Text></Column>");
        app.SetRoot(root);
        app.Start();
        app.TickOnce();

        Console.WriteLine("\n[2] JS 调宿主并拿到返回值");
        string raw = app.ScriptEval("JSON.stringify(app.test.echo('hi', 42))");
        Check(raw != null && raw.Contains("hi"), "eval 返回包含参数: " + Abbrev(raw));

        Console.WriteLine("\n[3] 未注册的名字在 JS 侧不可见");
        // ScriptEval 返回的是 JSON 原文，所以 "undefined" 会带引号
        string typeofResult = app.ScriptEval("typeof app.test.nosuch");
        Check(typeofResult != null && typeofResult.Contains("undefined"),
            "未注册名字是 undefined（不存在全量轮询）: " + typeofResult);

        Console.WriteLine("\n[4] 多次调用");
        counter = 0;
        for (int i = 0; i < 3; i++) app.ScriptEval("app.test.count()");
        Check(counter == 3, "回调被调 " + counter + " 次");

        Console.WriteLine("\n[5] 返回 None -> null");
        app.Callback("test.null", args => "null");
        Check(app.ScriptEval("app.test.null() === null") == "true", "null 返回被正确识别");

        Console.WriteLine("\n[6] C# 异常 -> JS catch");
        app.Callback("test.boom", args => { throw new InvalidOperationException("intentional"); });
        string caught = app.ScriptEval("try { app.test.boom(); 'no-error' } catch (e) { 'caught' }");
        Check(caught != null && caught.Contains("caught"), "JS 侧 catch 到了: " + Abbrev(caught));

        Console.WriteLine("\n[7] 回调里改界面（重入）");
        bool sawInCallback = false;
        app.Callback("test.mutate", args =>
        {
            sawInCallback = app.InCallback();
            app.Find("#label").Set("text", "changed by csharp");
            return "{\"ok\":true}";
        });
        app.ScriptEval("app.test.mutate()");
        app.TickOnce();
        Check(sawInCallback, "回调内 InCallback() 为真");
        Check(app.Find("#label").Text == "changed by csharp", "界面被回调改动");
        Check(!app.InCallback(), "回调外 InCallback() 为假");

        Console.WriteLine("\n[8] 注销");
        app.RemoveCallback("test.echo");
        string afterRemove = app.ScriptEval(
            "try { app.test.echo('x'); 'no-error' } catch (e) { 'caught' }");
        Check(afterRemove != null && afterRemove.Contains("caught"), "注销后调用报错");

        Console.WriteLine("\n[9] 大量调用稳定性");
        counter = 0;
        for (int i = 0; i < 300; i++) app.ScriptEval("app.test.count()");
        app.TickOnce();
        Check(counter == 300, "300 次回调全部执行（实际 " + counter + "）");

        app.Destroy();

        Console.WriteLine("\n=== " + _passed + " passed, " + Failures.Count + " failed ===");
        foreach (string failure in Failures) Console.WriteLine("  FAILED: " + failure);
        return Failures.Count;
    }

    private static string Abbrev(string text)
    {
        if (text == null) return "<null>";
        return text.Length <= 80 ? text : text.Substring(0, 80) + "...";
    }
}
