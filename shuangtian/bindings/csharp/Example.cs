using System;
using System.Diagnostics;
using System.IO;

/// <summary>霜天示例（C#）—— 一个入口，两种模式。</summary>
/// <remarks>
/// <code>
/// exampledemo.exe              headless：离屏渲染 → 存 PNG
/// exampledemo.exe --window     真窗口
/// </code>
/// 两种模式的实现分别在 ExampleDemo.cs / ExampleWindow.cs，本文件只做转发。
/// </remarks>
public static class Example
{
    public static int Main(string[] args)
    {
        bool window = false;
        foreach (string arg in args)
        {
            if (arg == "--window") window = true;
        }

        string directory = AppDomain.CurrentDomain.BaseDirectory;
        string target = Path.Combine(directory, window ? "example-window.exe" : "example-headless.exe");

        if (!File.Exists(target))
        {
            Console.WriteLine("[FAIL] 找不到 " + Path.GetFileName(target) + "（先跑 build.bat）");
            return 1;
        }

        // 转发时去掉 --window：两个子程序各自认识自己的模式
        System.Collections.Generic.List<string> forwarded = new System.Collections.Generic.List<string>();
        foreach (string arg in args)
        {
            if (arg != "--window") forwarded.Add(arg);
        }

        // 参数转义：含空格或引号的项必须整体加引号，且内部引号要重复一次。
        //
        // 为什么不用 ArgumentList：那是 .NET Core 的 API，本绑定走的是
        // .NET Framework 的 csc.exe（见 build.bat），编译不过。
        // 为什么必须正确处理引号：漏了会让子进程收到被空格拆开的参数，
        // 而错误信息极难读（实测报出"由于 Exception.ToString() 失败，
        // 因此无法打印异常字符串"——完全看不出是参数拼错了）。
        ProcessStartInfo start = new ProcessStartInfo(target);
        start.UseShellExecute = false;
        start.WorkingDirectory = directory;
        start.Arguments = string.Join(" ", forwarded.ConvertAll(delegate(string item)
        {
            if (item.IndexOf(' ') < 0 && item.IndexOf('"') < 0) return item;
            return "\"" + item.Replace("\"", "\\\"") + "\"";
        }));
        using (Process process = Process.Start(start))
        {
            process.WaitForExit();
            return process.ExitCode;
        }
    }
}
