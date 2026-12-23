using System;
using System.Diagnostics;
using System.IO;

/// <summary>霜天 C# 绑定 —— 全部自测入口（只做编排）。</summary>
public static class TestAll
{
    private static readonly string[,] Parts =
    {
        { "selftest",  "selftest.exe" },
        { "events",    "eventstest.exe" },
        { "longtext",  "longtext.exe" },
        { "callback",  "callbacktest.exe" },
        { "canvas",    "canvastest.exe" },
        { "control",   "stage3test.exe" },
        { "window",    "windowtest.exe" },
    };

    public static int Main()
    {
        string directory = AppDomain.CurrentDomain.BaseDirectory;
        int failed = 0;
        Console.WriteLine("=== 霜天 C# 绑定 · 全部自测 ===");

        for (int index = 0; index < Parts.GetLength(0); index++)
        {
            string name = Parts[index, 0];
            string exe = Path.Combine(directory, Parts[index, 1]);
            Console.WriteLine();
            Console.WriteLine("── " + name + " " + new string('-', Math.Max(0, 60 - name.Length)));

            if (!File.Exists(exe))
            {
                Console.WriteLine("  [SKIP] 找不到 " + Parts[index, 1] + "（先跑 build.bat）");
                failed++;
                continue;
            }

            ProcessStartInfo start = new ProcessStartInfo(exe);
            start.UseShellExecute = false;
            start.WorkingDirectory = directory;
            using (Process process = Process.Start(start))
            {
                process.WaitForExit();
                if (process.ExitCode != 0) failed++;
            }
        }

        Console.WriteLine();
        Console.WriteLine(new string('=', 68));
        Console.WriteLine(failed == 0 ? "  ALL PASSED" : "  " + failed + " part(s) FAILED");
        Console.WriteLine(new string('=', 68));
        return failed;
    }
}
