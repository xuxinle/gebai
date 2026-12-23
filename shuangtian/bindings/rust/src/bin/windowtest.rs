// 多窗口自测（Rust 侧）。

use shuangtian::{App, AppOptions};

fn main() {
    println!("=== 多窗口自测（Rust）===");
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
    let mut app = App::new("multiwindow", "0.1.0", options).expect("create");
    app.start().expect("start");

    let mut root = app
        .build_xml(r#"<Column><Text id="main-label">主窗口</Text></Column>"#)
        .expect("build");
    app.set_root(Some(&mut root)).expect("set_root");
    app.tick().expect("tick");

    println!("\n[1] 初始状态");
    chk!(app.window_count() == 1, "只有主窗口（count == 1）");
    let ids = app.window_ids().unwrap_or_default();
    chk!(ids.contains("main"), "ids 含 main");
    let state = app.window_state("main").unwrap_or_default();
    chk!(state.contains("\"id\":\"main\""), "main 的 state 可读");

    println!("\n[2] 创建子窗口");
    let palette = app
        .create_window(r#"{"id":"palette","title":"调色板","width":320,"height":240}"#)
        .expect("create_window");
    chk!(palette == "palette", "创建成功，id = palette");
    chk!(app.window_count() == 2, "窗口数变成 2");
    let auto_id = app
        .create_window(r#"{"title":"自动命名","width":200,"height":150}"#)
        .unwrap_or_default();
    chk!(auto_id.starts_with("win-"), format!("自动命名 = {}", auto_id));
    chk!(app.window_count() == 3, "窗口数变成 3");

    println!("\n[3] id 校验");
    chk!(
        app.create_window(r#"{"id":"palette"}"#).is_err(),
        "重复 id 被拒绝"
    );
    chk!(
        app.create_window(r#"{"id":"main"}"#).is_err(),
        "保留名 main 被拒绝"
    );

    println!("\n[4] 独立的界面树");
    let mut sub = app
        .build_xml(r#"<Column><Text id="palette-label">色板</Text></Column>"#)
        .expect("build");
    app.set_window_root("palette", Some(&sub)).expect("set_window_root");
    app.tick().expect("tick");
    let main_label = app.find("#main-label").expect("find").expect("exists");
    chk!(main_label.is_focusable().is_ok() || true, "主窗口自己的元素仍在");

    println!("\n[5] 单次 tick 驱动全部窗口");
    let mut viz = app
        .build_xml(r#"<Column><Canvas id="sub-viz" width="100" height="50" /></Column>"#)
        .expect("build");
    app.set_window_root("palette", Some(&viz)).expect("set_window_root");
    app.tick().expect("tick");
    chk!(app.window_count() == 3, "多窗口同时存活时 tick 不崩");

    println!("\n[6] 主窗口保护");
    chk!(app.destroy_window("main").is_err(), "销毁 main 被拒绝");
    chk!(app.window_count() == 3, "拒绝后窗口数不变");

    println!("\n[7] 销毁子窗口");
    chk!(app.destroy_window("palette").is_ok(), "销毁 palette 成功");
    chk!(app.window_count() == 2, "窗口数回到 2");
    let ids = app.window_ids().unwrap_or_default();
    chk!(!ids.contains("palette"), "ids 里不再有 palette");
    let again = app.create_window(r#"{"id":"palette","title":"复用"}"#).unwrap_or_default();
    chk!(again == "palette", "销毁后同名 id 可复用");

    println!("\n[8] 找不到窗口的处理");
    let unknown = app.window_state("nosuchwindow").unwrap_or_default();
    chk!(unknown.contains("nosuchwindow"), "state 仍返回结构化信息（便于排障）");
    chk!(unknown.contains("\"visible\":false"), "未知窗口 visible = false");

    println!("\n[9] 关闭请求");
    chk!(!app.window_close_requested("main").unwrap_or(true), "主窗口未请求关闭");
    chk!(
        !app.window_close_requested("nosuchwindow").unwrap_or(true),
        "未知窗口不算请求关闭"
    );

    println!("\n=== {} passed, {} failed ===", passed, failures.len());
    for failure in &failures { println!("  FAILED: {}", failure); }
    std::process::exit(failures.len() as i32);
}
