using System;
using System.Collections.Generic;
using System.Globalization;
using System.Text;
using Shuangtian;

/// <summary>Canvas 自定义绘制自测：C# 侧算数据 → 推指令 → C++ 绘制 → 截图核验。</summary>
public static class CanvasTest
{
    private static int _passed = 0;
    private static readonly List<string> Failures = new List<string>();

    private static void Check(bool condition, string what)
    {
        if (condition) { _passed++; Console.WriteLine("  [ok]   " + what); }
        else { Failures.Add(what); Console.WriteLine("  [FAIL] " + what); }
    }

    /// <summary>在 C# 里算正弦波，生成绘制指令（宿主算数据、C++ 绘制）。</summary>
    private static string BuildWave(int samples)
    {
        StringBuilder sb = new StringBuilder("[");
        sb.Append("{\"op\":\"clear\",\"color\":\"#0d1117\"}");
        for (int i = 1; i < 4; i++)
        {
            double y = 200.0 * i / 4.0;
            sb.AppendFormat(CultureInfo.InvariantCulture,
                ",{{\"op\":\"line\",\"x1\":0,\"y1\":{0},\"x2\":400,\"y2\":{0}," +
                "\"stroke\":\"#1f2937\",\"width\":1}}", y);
        }
        sb.Append(",{\"op\":\"polyline\",\"points\":[");
        for (int i = 0; i < samples; i++)
        {
            double x = 400.0 * i / (samples - 1);
            double y = 100.0 - 60.0 * Math.Sin((double)i / samples * 4 * Math.PI);
            if (i > 0) sb.Append(',');
            sb.AppendFormat(CultureInfo.InvariantCulture, "[{0:F2},{1:F2}]", x, y);
        }
        sb.Append("],\"stroke\":\"#38bdf8\",\"width\":2}");
        sb.Append(",{\"op\":\"circle\",\"cx\":400,\"cy\":100,\"r\":5,\"fill\":\"#f87171\"}");
        sb.Append(",{\"op\":\"text\",\"x\":8,\"y\":20,\"text\":\"signal (csharp)\"," +
                  "\"size\":14,\"color\":\"#e6edf3\"}");
        sb.Append("]");
        return sb.ToString();
    }

    public static int Main()
    {
        Console.WriteLine("=== C# Canvas 绘制自测 ===");

        AppOptions options = new AppOptions();
        options.Headless = true;
        options.Width = 480;
        options.Height = 320;
        App app = new App("canvas-csharp", "0.1.0", options);

        // ⚠ 必须先 Start 再 BuildXml：headless 下布局要到后端就绪后才跑，
        // 否则所有元素 bounds 是 0×0（画了也看不见）。
        app.Start();

        Element root = app.BuildXml(
            "<Column gap=\"8\">\n" +
            "  <Text id=\"title\">Canvas demo</Text>\n" +
            "  <Canvas id=\"wave\" width=\"400\" height=\"200\" label=\"正弦波形\" />\n" +
            "</Column>");
        app.SetRoot(root);
        app.TickOnce();

        Element wave = app.Find("#wave");
        Check(wave != null, "Canvas 元素就位");

        Console.WriteLine("\n[1] 提交绘制指令");
        wave.SetCommands(BuildWave(60));
        string diagnostics = wave.CanvasDiagnostics();
        Check(diagnostics == "[]", "无诊断: " + diagnostics);

        Console.WriteLine("\n[2] 读回指令");
        string readback = wave.Commands();
        Check(readback.Contains("polyline"), "读回含 polyline");

        Console.WriteLine("\n[3] 绘制计数");
        app.TickOnce();
        int painted = wave.PaintedCount();
        Check(painted == 7, "本帧画了 " + painted + " 条（期望 7）");

        Console.WriteLine("\n[4] 截图核验");
        string shot = app.Capture();
        Check(!string.IsNullOrEmpty(shot), "截图: " + shot);

        Console.WriteLine("\n[5] 改指令 → 画面变化");
        string before = app.CaptureHash();
        wave.SetCommands("[{\"op\":\"clear\",\"color\":\"#ffffff\"}]");
        app.TickOnce();
        string after = app.CaptureHash();
        Check(before != after, "哈希变化（" + before + " → " + after + "）");

        Console.WriteLine("\n[6] 一条笔误不让整张图空白");
        wave.SetCommands(
            "[{\"op\":\"clear\",\"color\":\"#101010\"}," +
            "{\"op\":\"nosuchop\"}," +
            "{\"op\":\"line\",\"x1\":0,\"y1\":0,\"x2\":50,\"y2\":50,\"stroke\":\"#fff\"}]");
        string diagnostics2 = wave.CanvasDiagnostics();
        Check(diagnostics2.Contains("nosuchop"), "诊断指出未知 op");
        app.TickOnce();
        Check(wave.PaintedCount() == 2, "合法指令照画（" + wave.PaintedCount() + " 条）");

        app.Destroy();

        Console.WriteLine("\n=== " + _passed + " passed, " + Failures.Count + " failed ===");
        foreach (string failure in Failures) Console.WriteLine("  FAILED: " + failure);
        return Failures.Count;
    }
}
