package shuangtian;

import java.io.File;
import java.util.ArrayList;
import java.util.List;

/**
 * 霜天 Java 绑定 —— 全部自测入口（只做编排）。
 *
 * <p>各组测试是独立的 main 类，这里用**子进程**依次跑它们。
 *
 * <p>为什么不反射直接调用：各组 main 结尾都有 {@code System.exit(failures)}，
 * 反射调用第一个组就会把整个进程带走——实测症状是"只跑了 selftest 就结束"。
 * 改成子进程后各组互不影响，也顺带还原了它们单独运行时的行为。
 */
public final class TestAll {

    private static final String[][] PARTS = {
        {"selftest", "shuangtian.SelfTest"},
        {"events", "shuangtian.EventTest"},
        {"longtext", "shuangtian.LongTextTest"},
        {"callback", "shuangtian.CallbackTest"},
        {"canvas", "shuangtian.CanvasTest"},
        {"control", "shuangtian.Stage3Test"},
        {"window", "shuangtian.WindowTest"},
    };

    public static void main(String[] args) {
        System.out.println("=== 霜天 Java 绑定 · 全部自测 ===");

        // 用当前 JVM 的可执行路径 + 同样的 JVM 参数起子进程，
        // 这样 --enable-native-access 之类的必需参数不必在代码里重复一遍。
        String java = System.getProperty("java.home") + File.separator + "bin"
            + File.separator + "java";
        String classPath = System.getProperty("java.class.path");

        int failed = 0;
        for (String[] part : PARTS) {
            String name = part[0];
            String className = part[1];
            int padding = Math.max(0, 60 - name.length());
            System.out.println();
            System.out.println("-- " + name + " " + "-".repeat(padding));

            List<String> command = new ArrayList<>();
            command.add(java);
            command.add("--enable-native-access=ALL-UNNAMED");
            command.add("-cp");
            command.add(classPath);
            command.add(className);

            try {
                ProcessBuilder builder = new ProcessBuilder(command);
                builder.inheritIO();
                Process process = builder.start();
                int exitCode = process.waitFor();
                if (exitCode != 0) {
                    System.out.println("  [FAIL] " + name + " 退出码 " + exitCode);
                    failed++;
                }
            } catch (Exception error) {
                System.out.println("  [FAIL] " + name + " 起不来：" + error);
                failed++;
            }
        }

        System.out.println();
        System.out.println("=".repeat(68));
        System.out.println(failed == 0 ? "  ALL PASSED" : "  " + failed + " part(s) FAILED");
        System.out.println("=".repeat(68));
        System.exit(failed);
    }
}
