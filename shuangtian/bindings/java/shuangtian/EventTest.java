package shuangtian;

import java.util.ArrayList;
import java.util.List;

/** 事件回调（UI → 宿主代码）自测：Java。 */
public final class EventTest {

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

    public static void main(String[] args) {
        System.out.println("=== Java 事件回调自测 ===");

        App.Options options = new App.Options();
        options.headless = true;
        App app = App.create("ev-java", "0.1.0", options);
        Element root = app.buildXml(
            "<Column>\n"
            + "  <Button id=\"save\" text=\"save\" />\n"
            + "  <Button id=\"cancel\" text=\"cancel\" />\n"
            + "</Column>");
        app.setRoot(root);
        app.start();
        app.tickOnce();
        app.pollEventsJson();

        System.out.println("\n[1] 合成事件能被宿主收到");
        Element save = app.find("#save");
        save.invoke("click");
        app.tickOnce();
        String raw = app.pollEventsJson();
        check(raw.contains("\"kind\":\"click\""), "收到 click: " + abbreviate(raw));
        check(raw.contains("\"id\":\"save\""), "目标 id = save");
        check(raw.contains("\"type\":\"Button\""), "类型 = Button");

        System.out.println("\n[2] 分派器（on / pump）");
        List<String> received = new ArrayList<>();
        app.on("click", "#save", event -> received.add("save:" + event));
        app.on("click", "*", event -> received.add("any:" + event));
        save.invoke("click");
        app.tickOnce();
        int count = app.pump();
        check(count == 2, "分派 " + count + " 个处理器");
        check(received.stream().anyMatch(s -> s.startsWith("save:")),
            "精确匹配命中: " + received.size() + " 次");

        System.out.println("\n[3] 不命中不触发");
        received.clear();
        Element cancel = app.find("#cancel");
        cancel.invoke("click");
        app.tickOnce();
        app.pump();
        check(received.stream().noneMatch(s -> s.startsWith("save:")),
            "点 cancel 不触发 save");

        System.out.println("\n[4] off 注销");
        int removed = app.off("click", "#save");
        check(removed == 1, "移除 " + removed + " 个");
        received.clear();
        save.invoke("click");
        app.tickOnce();
        app.pump();
        check(received.size() == 1 && received.get(0).startsWith("any:"),
            "只剩通配符: " + received);

        System.out.println("\n[5] 订阅过滤");
        app.off("click", null);
        app.subscribe("click");
        save.invoke("click");
        app.tickOnce();
        String filtered = app.pollEventsJson();
        check(!filtered.contains("focus"), "只收 click，不含 focus");
        app.subscribe();

        System.out.println("\n[6] 队列上限");
        app.on("click", "*", event -> {});
        for (int i = 0; i < 800; i++) {
            save.invoke("click");
        }
        app.tickOnce();
        int dispatched = app.pump();
        check(dispatched == 512, "队列上限 512，实际 " + dispatched);
        check(app.lastDropped > 0, "丢弃被报告: " + app.lastDropped);

        System.out.println("\n[7] runEvents 主循环");
        App app2 = App.createApp("ev-java-2");
        Element root2 = app2.buildXml("<Column><Button id=\"b\" text=\"B\" /></Column>");
        app2.setRoot(root2);
        app2.start();
        app2.tickOnce();
        app2.pollEventsJson();
        int[] hits = {0};
        app2.on("click", "*", event -> hits[0]++);
        Element b = app2.find("#b");
        b.invoke("click");
        int frames = app2.runEvents(3, 0);
        check(frames == 3, "跑了 " + frames + " 帧");
        check(hits[0] >= 1, "主循环里分派到了 " + hits[0] + " 次");
        app2.close();

        app.destroy();

        System.out.println("\n=== " + passed + " passed, " + failures.size() + " failed ===");
        for (String failure : failures) {
            System.out.println("  FAILED: " + failure);
        }
        System.exit(failures.size());
    }

    private static String abbreviate(String text) {
        return text.length() <= 90 ? text : text.substring(0, 90) + "...";
    }
}
