// 阶段 3 六语言封装自测（Rust 侧）。

use shuangtian::{App, AppOptions};

fn main() {
    println!("=== 阶段 3 控制面自测（Rust）===");
    let mut passed = 0;
    let mut failures: Vec<String> = Vec::new();
    macro_rules! chk {
        ($cond:expr, $what:expr $(,)?) => {
            if $cond {
                passed += 1;
                println!("  [ok]   {}", $what);
            } else {
                failures.push($what.to_string());
                println!("  [FAIL] {}", $what);
            }
        };
    }

    let mut options = AppOptions::default();
    options.headless = true;
    let mut app = App::new("stage3", "0.1.0", options).expect("create");
    app.start().expect("start");

    let mut root = app
        .build_xml(
            r#"<Column gap="8">
  <Text id="title">控制面</Text>
  <Input id="field" />
  <Button id="save" text="保存" />
  <Canvas id="viz" width="120" height="60" label="可视化" />
</Column>"#,
        )
        .expect("build");
    app.set_root(Some(&mut root)).expect("set_root");
    app.tick().expect("tick");

    // ── 1. 快捷键 ──
    println!("\n[1] 快捷键");
    app.register_shortcut("s", 1 /* MOD_CTRL */, "file.save")
        .expect("register");
    let list = app.shortcuts().expect("shortcuts");
    chk!(list.contains("\"s\""), "注册后出现在 shortcuts 里");

    let _ = app.poll_events_json(); // 清空启动期事件
    let handled = app.simulate_shortcut("s", 1).expect("simulate");
    chk!(handled, "模拟 Ctrl+S 被处理");

    app.tick().expect("tick");
    let events = app.poll_events_json().unwrap_or_default();
    chk!(events.contains("file.save"), "事件里带登记名");

    chk!(!app.simulate_shortcut("x", 1).unwrap_or(true), "未注册的 Ctrl+X 不命中");

    app.unregister_shortcut("s", 1).expect("unregister");
    let list = app.shortcuts().expect("shortcuts");
    chk!(!list.contains("\"s\""), "注销后消失");

    // ── 2. DPI / 视口 ──
    println!("\n[2] DPI / 视口");
    chk!(app.device_scale() > 0.0, format!("deviceScale = {}", app.device_scale()));
    chk!(app.buffer_scale() > 0.0, format!("bufferScale = {}", app.buffer_scale()));
    let viewport = app.viewport().expect("viewport");
    chk!(viewport.contains("width"), format!("viewport = {}", viewport));
    let work_area = app.work_area().expect("work_area");
    chk!(work_area.contains("width"), "workArea 可读");

    // ── 3. 焦点 ──
    println!("\n[3] 焦点");
    let field = app.find("#field").expect("find").expect("exists");
    let title = app.find("#title").expect("find").expect("exists");

    chk!(field.is_focusable().unwrap_or(false), "Input 可聚焦");
    chk!(!title.is_focusable().unwrap_or(true), "Text 不可聚焦");

    chk!(field.focus().unwrap_or(false), "Input 接受焦点");
    app.tick().expect("tick");
    chk!(field.is_focused().unwrap_or(false), "Input 现在是聚焦态");
    let focused_id = app.focused_id().expect("focused_id");
    chk!(focused_id == "field", format!("focusedId = {}", focused_id));

    chk!(!title.focus().unwrap_or(true), "Text 拒绝焦点（返回 false）");

    // ── 4. 命中 / 几何 ──
    println!("\n[4] 命中 / 几何");
    let bounds = field.bounds().expect("bounds");
    chk!(bounds.contains("width"), format!("field.bounds = {}", bounds));

    let mut found = false;
    'outer: for x in (0..400).step_by(20) {
        for y in (0..300).step_by(5) {
            if app.hit_test(x, y).unwrap_or_default() == "field" {
                found = true;
                break 'outer;
            }
        }
    }
    chk!(found, "扫描能找到命中 #field 的位置");

    chk!(
        app.hit_test(99999, 99999).unwrap_or_default().is_empty(),
        "窗口外不命中"
    );

    // ── 5. 光标 ──
    println!("\n[5] 光标");
    let cursor = field.cursor_at(i32::MIN, i32::MIN).expect("cursor_at");
    chk!(cursor == "text", format!("Input 上是文本光标（实际 {}）", cursor));
    let save = app.find("#save").expect("find").expect("exists");
    let save_cursor = save.cursor_at(i32::MIN, i32::MIN).expect("cursor_at");
    chk!(save_cursor == "hand", format!("Button 上是手形（实际 {}）", save_cursor));

    // ── 6. 无障碍 ──
    println!("\n[6] 无障碍");
    let viz = app.find("#viz").expect("find").expect("exists");
    let semantics = viz.semantics().expect("semantics");
    chk!(semantics.contains("\"image\""), "Canvas role = image");
    chk!(semantics.contains("可视化"), "Canvas 的 label 出现在语义里");

    viz.set_semantics_text("改过的描述").expect("set_semantics_text");
    let semantics = viz.semantics().expect("semantics");
    chk!(semantics.contains("改过的描述"), "新描述生效");

    let tree = app.semantics_tree().expect("semantics_tree");
    chk!(tree.contains("children"), "语义树含 children");

    // ── 7. WebView 降级 ──
    println!("\n[7] WebView（可选能力降级）");
    chk!(!app.webview_supported(), "headless 下如实报告不支持");
    let reason = app.webview_unsupported_reason().unwrap_or_default();
    chk!(!reason.is_empty(), format!("给出人话原因：{}", reason));

    let state = app.webview_state().unwrap_or_default();
    chk!(state.contains("\"supported\":false"), "state 里 supported=false");
    chk!(state.contains("reason"), "state 里带 reason");

    let nav = app.webview_navigate("https://example.com");
    chk!(nav.is_err(), "不支持时返回错误");
    if let Err(error) = nav {
        chk!(
            error.to_string().to_lowercase().contains("webview"),
            "错误说明是 webview 能力不足"
        );
    }

    println!("\n=== {} passed, {} failed ===", passed, failures.len());
    for failure in &failures {
        println!("  FAILED: {}", failure);
    }
    std::process::exit(failures.len() as i32);
}
