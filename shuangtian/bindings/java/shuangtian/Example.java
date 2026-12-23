package shuangtian;

import java.io.File;
import java.util.ArrayList;
import java.util.List;

/**
 * 霜天示例（Java）—— 一个入口，两种模式。
 *
 * <pre>
 * java -cp out shuangtian.Example              headless：离屏渲染 → 存 PNG
 * java -cp out shuangtian.Example --window     真窗口
 * </pre>
 *
 * 两种模式的实现在 ExampleDemo / ExampleWindow，本类只做转发（子进程，
 * 因为两者的 main 结尾都会 System.exit）。
 */
public final class Example {

    public static void main(String[] args) {
        boolean window = false;
        List<String> forwarded = new ArrayList<>();
        for (String arg : args) {
            if ("--window".equals(arg)) {
                window = true;
                continue;
            }
            forwarded.add(arg);
        }

        String java = System.getProperty("java.home") + File.separator + "bin"
            + File.separator + "java";
        String classPath = System.getProperty("java.class.path");
        String target = window ? "shuangtian.ExampleWindow" : "shuangtian.ExampleDemo";

        List<String> command = new ArrayList<>();
        command.add(java);
        command.add("--enable-native-access=ALL-UNNAMED");
        command.add("-cp");
        command.add(classPath);
        command.add(target);
        command.addAll(forwarded);

        try {
            ProcessBuilder builder = new ProcessBuilder(command);
            builder.inheritIO();
            System.exit(builder.start().waitFor());
        } catch (Exception error) {
            System.out.println("[FAIL] 起不来：" + error);
            System.exit(1);
        }
    }
}
