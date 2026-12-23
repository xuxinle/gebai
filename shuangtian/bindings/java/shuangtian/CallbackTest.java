package shuangtian;

import java.util.ArrayList;
import java.util.List;

/** 跨语言回调自测：JS 当场调宿主 Java 方法并拿到返回值。 */
public final class CallbackTest {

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

    private static String abbrev(String text) {
        if (text == null) return "<null>";
        return text.length() <= 80 ? text : text.substring(0, 80) + "...";
    }

    public static void main(String[] args) {
        System.out.println("=== Java 跨语言回调自测 ===");

        System.out.println("\n[0] 能力声明");
        check(App.exposeSupported(), "exposeSupported() 为真");

        App.Options options = new App.Options();
        options.headless = true;
        options.enableScript = true;
        App app = App.create("cbtest", "0.1.0", options);

        System.out.println("\n[1] 注册回调");
        int[] counter = {0};
        app.callback("test.echo", arguments -> "{\"echo\":" + arguments + "}");
        app.callback("test.count", arguments -> {
            counter[0]++;
            return "{\"n\":" + counter[0] + "}";
        });
        check(app.callbacks().size() == 2, "callbacks() = " + app.callbacks());

        Element root = app.buildXml("<Column><Text id=\"label\">initial</Text></Column>");
        app.setRoot(root);
        app.start();
        app.tickOnce();
        app.pollEventsJson();

        System.out.println("\n[2] JS 调宿主并拿到返回值");
        String echo = app.scriptEval("JSON.stringify(app.test.echo('hi', 42))");
        check(echo != null && echo.contains("hi"), "eval 返回: " + abbrev(echo));

        System.out.println("\n[3] 未注册的名字在 JS 侧不可见");
        String typeofResult = app.scriptEval("typeof app.test.nosuch");
        check(typeofResult != null && typeofResult.contains("undefined"),
            "未注册名字: " + abbrev(typeofResult));

        System.out.println("\n[4] 多次调用");
        counter[0] = 0;
        for (int i = 0; i < 3; i++) {
            app.scriptEval("app.test.count()");
        }
        check(counter[0] == 3, "回调被调 " + counter[0] + " 次");

        System.out.println("\n[5] 返回 null");
        app.callback("test.null", arguments -> "null");
        String nullResult = app.scriptEval("app.test.null() === null");
        check(nullResult != null && nullResult.contains("true"),
            "null 返回: " + abbrev(nullResult));

        System.out.println("\n[6] Java 异常 -> JS catch");
        app.callback("test.boom", arguments -> {
            throw new IllegalStateException("intentional");
        });
        String caught = app.scriptEval(
            "try { app.test.boom(); 'no-error' } catch (e) { 'caught' }");
        check(caught != null && caught.contains("caught"), "JS 侧 catch: " + abbrev(caught));

        System.out.println("\n[7] 回调里改界面（重入）");
        boolean[] sawInCallback = {false};
        app.callback("test.mutate", arguments -> {
            sawInCallback[0] = app.inCallback();
            app.find("#label").set("text", "changed by java");
            return "{\"ok\":true}";
        });
        app.scriptEval("app.test.mutate()");
        app.tickOnce();
        check(sawInCallback[0], "回调内 inCallback() 为真");
        check("changed by java".equals(app.find("#label").text()), "界面被回调改动");
        check(!app.inCallback(), "回调外 inCallback() 为假");

        System.out.println("\n[8] 注销");
        app.removeCallback("test.echo");
        String after = app.scriptEval(
            "try { app.test.echo('x'); 'no-error' } catch (e) { 'caught' }");
        check(after != null && after.contains("caught"), "注销后调用报错");

        System.out.println("\n[9] 大量调用稳定性");
        counter[0] = 0;
        for (int i = 0; i < 300; i++) {
            app.scriptEval("app.test.count()");
        }
        app.tickOnce();
        check(counter[0] == 300, "300 次回调全部执行（实际 " + counter[0] + "）");

        app.destroy();

        System.out.println("\n=== " + passed + " passed, " + failures.size() + " failed ===");
        for (String failure : failures) {
            System.out.println("  FAILED: " + failure);
        }
        System.exit(failures.size());
    }
}
