using System;
using System.Globalization;
using System.Text;

/// <summary>示例用的波形绘制指令生成。</summary>
/// <remarks>
/// 为什么单独一个文件：ExampleDemo（headless 示例）与 ExampleWindow（真窗口示例）
/// 都要画同一张波形图。早先两处各写一份 32 行左右的同构函数——改一处忘一处，
/// 两个示例的图就对不上，而"对不上"用眼睛很难发现。
///
/// 注意：C# 的两个示例是**独立 exe**，不能互相调用（ExampleWindow 引不到
/// ExampleDemo 的内部方法）。所以共享的是**源文件**——build.bat 把 Wave.cs
/// 同时编进两个 exe。
/// </remarks>
internal static class Wave
{
    /// <summary>造波形绘制指令（JSON 文本）。画布固定 360×180。</summary>
    internal static string Chart(double phase)
    {
        const double width = 360.0;
        const double height = 180.0;
        const int samples = 64;
        const double amplitude = 55.0;

        StringBuilder sb = new StringBuilder("[");
        sb.Append("{\"op\":\"clear\",\"color\":\"#0d1117\"}");

        for (int i = 1; i < 4; i++)
        {
            double y = height * i / 4.0;
            sb.AppendFormat(CultureInfo.InvariantCulture,
                ",{{\"op\":\"line\",\"x1\":0,\"y1\":{0},\"x2\":{1},\"y2\":{0}," +
                "\"stroke\":\"#21262d\",\"width\":1}}", y, width);
        }
        for (int i = 1; i < 6; i++)
        {
            double x = width * i / 6.0;
            sb.AppendFormat(CultureInfo.InvariantCulture,
                ",{{\"op\":\"line\",\"x1\":{0},\"y1\":0,\"x2\":{0},\"y2\":{1}," +
                "\"stroke\":\"#21262d\",\"width\":1}}", x, height);
        }

        sb.Append(",{\"op\":\"polyline\",\"points\":[");
        for (int i = 0; i < samples; i++)
        {
            double x = width * i / (samples - 1);
            double y = height / 2.0 - amplitude * Math.Sin((double)i / samples * 4 * Math.PI + phase);
            if (i > 0) sb.Append(',');
            sb.AppendFormat(CultureInfo.InvariantCulture, "[{0:F2},{1:F2}]", x, y);
        }
        sb.Append("],\"stroke\":\"#38bdf8\",\"width\":2}");

        sb.AppendFormat(CultureInfo.InvariantCulture,
            ",{{\"op\":\"line\",\"x1\":0,\"y1\":90,\"x2\":{0},\"y2\":90," +
            "\"stroke\":\"#30363d\",\"width\":1}}", width);
        sb.AppendFormat(CultureInfo.InvariantCulture,
            ",{{\"op\":\"circle\",\"cx\":{0},\"cy\":90,\"r\":5,\"fill\":\"#f87171\"}}", width);
        sb.Append("]");
        return sb.ToString();
    }
}
