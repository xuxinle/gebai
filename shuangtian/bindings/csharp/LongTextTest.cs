using System;
using System.Collections.Generic;
using System.Text;
using Shuangtian;

/// <summary>
/// 长文本往返自测：校验 st_element_text 在大数据下不截断、不返回垃圾。
///
/// 为什么专门有这一个测试：2026-12-23 实测发现 st_element_text 有悬垂引用缺陷，
/// 返回的「所需长度」是对的但内容是乱码。当时 292 项多语言回归全部漏检
/// （都只写了 "Hello" 这种短串）。本测试逐字节 + CRC 校验。
/// </summary>
public static class LongTextTest
{
    private static int _passed = 0;
    private static readonly List<string> Failures = new List<string>();

    private static void Check(bool condition, string what)
    {
        if (condition) { _passed++; Console.WriteLine("  [ok]   " + what); }
        else { Failures.Add(what); Console.WriteLine("  [FAIL] " + what); }
    }

    /// <summary>造一段可校验文本：每个位置字符不同，任何偏移或损坏都会让 CRC 不符。</summary>
    private static string Payload(int size)
    {
        const string alphabet = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
        StringBuilder sb = new StringBuilder(size);
        for (int i = 0; i < size; i++) sb.Append(alphabet[i % alphabet.Length]);
        return sb.ToString();
    }

    /// <summary>标准 CRC-32（与 zlib 同参）。</summary>
    private static uint Crc32(string text)
    {
        uint[] table = new uint[256];
        for (uint i = 0; i < 256; i++)
        {
            uint c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) != 0 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        uint crc = 0xFFFFFFFFu;
        foreach (byte b in Encoding.UTF8.GetBytes(text))
            crc = table[(crc ^ b) & 0xFF] ^ (crc >> 8);
        return crc ^ 0xFFFFFFFFu;
    }

    public static int Main()
    {
        Console.WriteLine("=== 长文本往返自测（逐字节 + CRC 校验）===");

        AppOptions options = new AppOptions();
        options.Headless = true;
        App app = new App("longtext", "0.1.0", options);
        Element root = app.BuildXml("<Column><Text id=\"big\"></Text></Column>");
        app.SetRoot(root);
        app.Start();
        app.TickOnce();
        app.PollEventsJson();
        Element big = app.Find("#big");
        Check(big != null, "元素就位");

        Console.WriteLine("\n[1] 短文本基线");
        big.Set("text", "hello");
        Check(big.Text == "hello", "短文本往返: \"" + big.Text + "\"");

        Console.WriteLine("\n[2] 三档数据量（逐字节 + CRC）");
        foreach (int size in new[] { 1024, 128 * 1024, 256 * 1024 })
        {
            string expected = Payload(size);
            big.Set("text", expected);
            string actual = big.Text;
            bool sameLen = actual.Length == size;
            bool sameCrc = Crc32(actual) == Crc32(expected);
            int firstDiff = -1;
            if (!(sameLen && sameCrc))
            {
                int limit = Math.Min(actual.Length, size);
                for (int i = 0; i < limit; i++)
                {
                    if (actual[i] != expected[i]) { firstDiff = i; break; }
                }
            }
            Check(sameLen && sameCrc,
                string.Format("{0,7} 字节：长度 {1}/{2}{3}", size, actual.Length, size,
                    sameLen && sameCrc ? "" : " 首个差异位置=" + firstDiff));
        }

        Console.WriteLine("\n[5] 相邻元素不受影响");
        App app2 = new App("longtext2", new AppOptions { Headless = true });
        Element root2 = app2.BuildXml(
            "<Column><Text id=\"a\">A</Text><Text id=\"b\">B</Text><Text id=\"big2\"></Text></Column>");
        app2.SetRoot(root2);
        app2.Start();
        app2.TickOnce();
        app2.PollEventsJson();
        app2.Find("#big2").Set("text", Payload(300 * 1024));
        Check(app2.Find("#a").Text == "A", "前一个元素未被污染");
        Check(app2.Find("#b").Text == "B", "中间元素未被污染");
        app2.Destroy();

        app.Destroy();

        Console.WriteLine("\n=== " + _passed + " passed, " + Failures.Count + " failed ===");
        foreach (string failure in Failures) Console.WriteLine("  FAILED: " + failure);
        return Failures.Count;
    }
}
