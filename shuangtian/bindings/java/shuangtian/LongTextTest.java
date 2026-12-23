package shuangtian;

import java.util.ArrayList;
import java.util.List;

/**
 * 长文本往返自测：校验 st_element_text 在大数据下不截断、不返回垃圾。
 *
 * <p>为什么专门有这一个测试：2026-12-23 实测发现 st_element_text 有悬垂引用缺陷，
 * 返回的「所需长度」是对的但内容是乱码。当时 292 项多语言回归全部漏检
 * （都只写了 "Hello" 这种短串）。本测试逐字节 + CRC 校验。
 */
public final class LongTextTest {

    private static int passed = 0;
    private static final List<String> failures = new ArrayList<>();

    private static void check(boolean condition, String what) {
        if (condition) {
            passed++;
            System.out.println("  [ok]   " + what);
        } else {
            failures.add(what);
            System.out.println("  [FAIL] " + what);
        }
    }

    /** 造一段可校验文本：每个位置字符不同，任何偏移或损坏都会让 CRC 不符。 */
    private static String payload(int size) {
        String alphabet = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
        StringBuilder sb = new StringBuilder(size);
        for (int i = 0; i < size; i++) {
            sb.append(alphabet.charAt(i % alphabet.length()));
        }
        return sb.toString();
    }

    /** 标准 CRC-32（与 zlib 同参）。 */
    private static int crc32(String text) {
        int[] table = new int[256];
        for (int i = 0; i < 256; i++) {
            int c = i;
            for (int k = 0; k < 8; k++) {
                c = (c & 1) != 0 ? 0xEDB88320 ^ (c >>> 1) : c >>> 1;
            }
            table[i] = c;
        }
        int crc = 0xFFFFFFFF;
        for (byte b : text.getBytes(java.nio.charset.StandardCharsets.UTF_8)) {
            crc = table[(crc ^ b) & 0xFF] ^ (crc >>> 8);
        }
        return crc ^ 0xFFFFFFFF;
    }

    public static void main(String[] args) {
        System.out.println("=== 长文本往返自测（逐字节 + CRC 校验）===");

        App.Options options = new App.Options();
        options.headless = true;
        App app = App.create("longtext", "0.1.0", options);
        Element root = app.buildXml("<Column><Text id=\"big\"></Text></Column>");
        app.setRoot(root);
        app.start();
        app.tickOnce();
        app.pollEventsJson();
        Element big = app.find("#big");
        check(big != null, "元素就位");

        System.out.println("\n[1] 短文本基线");
        big.set("text", "hello");
        check("hello".equals(big.text()), "短文本往返: \"" + big.text() + "\"");

        System.out.println("\n[2] 三档数据量（逐字节 + CRC）");
        for (int size : new int[] {1024, 128 * 1024, 256 * 1024}) {
            String expected = payload(size);
            big.set("text", expected);
            String actual = big.text();
            boolean sameLen = actual.length() == size;
            boolean sameCrc = crc32(actual) == crc32(expected);
            int firstDiff = -1;
            if (!(sameLen && sameCrc)) {
                int limit = Math.min(actual.length(), size);
                for (int i = 0; i < limit; i++) {
                    if (actual.charAt(i) != expected.charAt(i)) {
                        firstDiff = i;
                        break;
                    }
                }
            }
            check(sameLen && sameCrc,
                String.format("%7d 字节：长度 %d/%d%s", size, actual.length(), size,
                    sameLen && sameCrc ? "" : " 首个差异位置=" + firstDiff));
        }

        System.out.println("\n[5] 相邻元素不受影响");
        App app2 = App.createApp("longtext2");
        Element root2 = app2.buildXml(
            "<Column><Text id=\"a\">A</Text><Text id=\"b\">B</Text>"
            + "<Text id=\"big2\"></Text></Column>");
        app2.setRoot(root2);
        app2.start();
        app2.tickOnce();
        app2.pollEventsJson();
        app2.find("#big2").set("text", payload(300 * 1024));
        check("A".equals(app2.find("#a").text()), "前一个元素未被污染");
        check("B".equals(app2.find("#b").text()), "中间元素未被污染");
        app2.close();

        app.destroy();

        System.out.println("\n=== " + passed + " passed, " + failures.size() + " failed ===");
        for (String failure : failures) {
            System.out.println("  FAILED: " + failure);
        }
        System.exit(failures.size());
    }
}
