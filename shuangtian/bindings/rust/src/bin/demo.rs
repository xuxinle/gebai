// 霜天六语言示例（Rust 版）。与 Python 版跑同一份界面、同一张图。

use std::cell::Cell;
use std::rc::Rc;

use shuangtian::{App, AppOptions};

const UI_XML: &str = r##"<Column gap="10" padding="16">
  <Text id="title" size="20" weight="bold">霜天 · Rust 示例</Text>
  <Text id="hint" size="12" color="#8b949e">点按钮看事件；Ctrl+S 触发快捷键</Text>
  <Row gap="8">
    <Button id="btn-a" text="加一次点击" />
    <Button id="btn-b" text="换个颜色" />
  </Row>
  <Canvas id="chart" width="360" height="180" label="正弦波形图" />
  <Text id="status" size="12" color="#58a6ff">等待操作…</Text>
</Column>"##;

#[path = "../examples/wave.rs"]
mod wave;


fn main() {
    println!("=== 霜天 Rust 示例 ===");
    let mut passed = 0;
    let mut failures: Vec<String> = Vec::new();
    macro_rules! chk {
        ($cond:expr, $what:expr $(,)?) => {
            if $cond { passed += 1; println!("  [ok]   {}", $what); }
            else { failures.push($what.to_string()); println!("  [FAIL] {}", $what); }
        };
    }

    let mut options = AppOptions::default();
    options.headless = true;
    options.width = 440;
    options.height = 420;
    let mut app = App::new("demo-rust", "0.1.0", options).expect("create");
    app.start().expect("start");

    // ① 建界面
    let mut root = app.build_xml(UI_XML).expect("build");
    app.set_root(Some(&mut root)).expect("set_root");
    app.tick().expect("tick");
    chk!(app.window_count() == 1, "① 界面已建（windowCount=1）");
    println!("     viewport = {}", app.viewport().unwrap_or_default());

    // ② 画图
    let chart = app.find("#chart").expect("find").expect("chart");
    chart.set_commands(&wave::chart(0.0)).expect("set_commands");
    app.tick().expect("tick");
    let painted = chart.painted_count().unwrap_or(-1);
    chk!(painted == 12, format!("② Canvas 已画 {} 条指令", painted));
    chk!(
        chart.canvas_diagnostics().unwrap_or_default().trim() == "[]",
        "   诊断为空"
    );

    // ③ 事件 + 交互
    //
    // Rust 这里与其它语言有一处必须知道的区别：`pump(&mut self)` 独占借用 app，
    // 而处理器是 `FnMut + 'static`——所以**处理器里拿不到 `&app`**。
    // 惯用解法是把要改的状态放进 `Rc<Cell<_>>`，处理器只写那个格子，
    // 由处理器外部读格子并操作 app。封装层不替用户决定这层（见 README）。
    let clicks = Rc::new(Cell::new(0usize));
    let clicks_in_handler = Rc::clone(&clicks);
    app.on("click", "#btn-a", move |_event| {
        clicks_in_handler.set(clicks_in_handler.get() + 1);
    });

    let btn_a = app.find("#btn-a").expect("find").expect("btn-a");
    let mut handled_click = false;
    for _ in 0..2 {
        handled_click = btn_a.invoke("click", "").unwrap_or(false);
        app.tick().expect("tick");
        // pump 之后再按格子里的计数更新界面（处理器自己碰不到 app）
        let _ = app.pump();
        let count = clicks.get();
        if let Ok(Some(status)) = app.find("#status") {
            let _ = status.set_text(&format!("按钮 A 被点了 {count} 次"));
        }
        app.tick().expect("tick");
    }
    let status_text = app
        .find("#status")
        .ok()
        .flatten()
        .and_then(|element| element.text().ok())
        .unwrap_or_default();
    chk!(
        clicks.get() == 2,
        format!(
            "③ 事件：点击处理了 {} 次（invoke 返回 {}）",
            clicks.get(),
            handled_click
        )
    );
    chk!(status_text.contains("2 次"), format!("   状态文本 = {:?}", status_text));

    // ④ 快捷键
    app.register_shortcut("s", 1 /* MOD_CTRL */, "demo.save")
        .expect("register_shortcut");
    let _ = app.poll_events_json();
    let handled_shortcut = app.simulate_shortcut("s", 1).unwrap_or(false);
    app.tick().expect("tick");
    let events = app.poll_events_json().unwrap_or_default();
    chk!(handled_shortcut, "④ 快捷键：Ctrl+S 被处理");
    chk!(events.contains("demo.save"), "   事件里带登记名 demo.save");

    // ⑤ 焦点 / 命中 / 无障碍
    let focused = btn_a.focus().unwrap_or(false);
    app.tick().expect("tick");
    let bounds = btn_a.bounds().unwrap_or_default();
    let cursor = btn_a.cursor_at(i32::MIN, i32::MIN).unwrap_or_default();
    let semantics = chart.semantics().unwrap_or_default();
    chk!(focused, "⑤ 焦点：按钮接受焦点");
    chk!(
        app.focused_id().unwrap_or_default() == "btn-a",
        "   focused_id = btn-a"
    );
    chk!(cursor == "hand", format!("   光标 = {}", cursor));
    chk!(semantics.contains("\"image\""), "   画布无障碍 role = image");
    println!("     bounds = {}", bounds);

    // ⑥ 多窗口
    let palette = app
        .create_window(r##"{"id":"palette","title":"调色板","width":240,"height":160}"##)
        .expect("create_window");
    let mut sub_root = app
        .build_xml(
            r#"<Column padding="12"><Text id="p-title">子窗口</Text>
            <Canvas id="p-viz" width="180" height="80" /></Column>"#,
        )
        .expect("build");
    app.set_window_root("palette", Some(&sub_root))
        .expect("set_window_root");
    app.tick().expect("tick");
    let ids = app.window_ids().unwrap_or_default();
    chk!(palette == "palette", "⑥ 多窗口：创建 palette 成功");
    chk!(ids.contains("palette"), format!("   ids = {}", ids));

    // ⑦ 换相位
    let hash_before = app.capture_hash().unwrap_or_default();
    chart.set_commands(&wave::chart(std::f64::consts::PI / 2.0)).expect("set");
    app.tick().expect("tick");
    let hash_after = app.capture_hash().unwrap_or_default();
    chk!(
        hash_before != hash_after,
        format!("⑦ 改指令后画面变化：{} → {}", hash_before, hash_after)
    );

    // ⑧ 截图
    let target = std::env::args().nth(1).unwrap_or_else(|| "demo-rust.png".to_string());
    let shot = app.capture().expect("capture");
    std::fs::copy(&shot, &target).expect("copy screenshot");
    let _ = std::fs::remove_file(&shot);
    chk!(true, format!("⑧ 截图：{}", target));

    // 不显式 destroy：Rust 版 App 实现了 Drop，离开作用域自动收尾。
    println!("\n=== {} 项通过，{} 项失败 ===", passed, failures.len());
    for failure in &failures {
        println!("  FAILED: {}", failure);
    }
    println!("=== Rust 示例完成 ===");
    std::process::exit(failures.len() as i32);
}
