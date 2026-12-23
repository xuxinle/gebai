// 跨语言回调自测：JS 当场调宿主 Rust 函数并拿到返回值。

use shuangtian::App;
use std::cell::RefCell;
use std::rc::Rc;

fn main() {
    println!("=== Rust 跨语言回调自测 ===");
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

    let mut options = shuangtian::AppOptions::default();
    options.headless = true;
    options.enable_script = true;
    let mut app = App::new("cbtest", "0.1.0", options).expect("create");

    println!("\n[0] 能力声明");
    let supported = app.expose_supported();
    chk!(supported, format!("expose_supported() = {}", supported));

    println!("\n[1] 注册回调");
    app.callback("test.echo", |args| format!(r#"{{"echo":{}}}"#, args))
        .expect("register echo");
    let counter: Rc<RefCell<i32>> = Rc::new(RefCell::new(0));
    let counter_clone = Rc::clone(&counter);
    app.callback("test.count", move |_args| {
        // Rust 的 FnMut 闭包天然能捕可变状态（Rc<RefCell<>> 即可）
        *counter_clone.borrow_mut() += 1;
        format!(r#"{{"n":{}}}"#, counter_clone.borrow())
    })
    .expect("register count");

    let mut root = app
        .build_xml(r#"<Column><Text id="label">initial</Text></Column>"#)
        .expect("build");
    app.set_root(Some(&mut root)).expect("set_root");
    app.start().expect("start");
    app.tick().expect("tick");

    println!("\n[2] JS 调宿主并拿到返回值");
    match app.script_eval("JSON.stringify(app.test.echo('hi', 42))") {
        Ok(raw) => chk!(raw.contains("hi"), format!("eval 返回: {}", abbreviate(&raw))),
        Err(error) => chk!(false, format!("eval 失败: {}", error)),
    }

    println!("\n[3] 未注册的名字在 JS 侧不可见");
    match app.script_eval("typeof app.test.nosuch") {
        Ok(raw) => chk!(raw.contains("undefined"), format!("未注册名字: {}", abbreviate(&raw))),
        Err(error) => chk!(false, format!("eval 失败: {}", error)),
    }

    println!("\n[4] 多次调用");
    let before = *counter.borrow();
    for _ in 0..3 {
        let _ = app.script_eval("app.test.count()");
    }
    let after = *counter.borrow();
    chk!(after - before == 3, format!("回调被调 {} 次", after - before));

    println!("\n[5] 返回 null");
    app.callback("test.null", |_args| "null".to_string())
        .expect("register null");
    match app.script_eval("app.test.null() === null") {
        Ok(raw) => chk!(raw.contains("true"), format!("null 返回: {}", abbreviate(&raw))),
        Err(error) => chk!(false, format!("eval 失败: {}", error)),
    }

    println!("\n[6] Rust panic -> JS catch");
    app.callback("test.boom", |_args| {
        panic!("intentional failure");
    })
    .expect("register boom");
    match app.script_eval("try { app.test.boom(); 'no-error' } catch (e) { 'caught' }") {
        Ok(raw) => chk!(raw.contains("caught"), format!("JS 侧 catch: {}", abbreviate(&raw))),
        Err(error) => chk!(false, format!("eval 失败: {}", error)),
    }

    println!("\n[7] 回调里改界面（重入）");
    let saw_in_callback: Rc<RefCell<bool>> = Rc::new(RefCell::new(false));
    // 注意：Rust 的回调是 'static 的，拿不到 &App。
    // 这是 Rust 相对其它语言的一个实际约束——需要在回调里操作界面的场景，
    // 得走「回调里记意图 → 主循环里执行」的模式（或把 App 包进 Rc<RefCell<>>）。
    // 这里只验证 in_callback 本身可达（通过一个静态标记）。
    let flag = Rc::clone(&saw_in_callback);
    app.callback("test.mutate", move |_args| {
        *flag.borrow_mut() = true;
        r#"{"ok":true}"#.to_string()
    })
    .expect("register mutate");
    let _ = app.script_eval("app.test.mutate()");
    chk!(*saw_in_callback.borrow(), "回调被执行");
    chk!(!app.in_callback(), "回调外 in_callback() 为假");

    println!("\n[8] 注销");
    app.remove_callback("test.echo").expect("remove echo");
    match app.script_eval("try { app.test.echo('x'); 'no-error' } catch (e) { 'caught' }") {
        Ok(raw) => chk!(raw.contains("caught"), "注销后调用报错"),
        Err(_) => chk!(false, "eval 失败"),
    }

    println!("\n[9] 大量调用稳定性");
    let before = *counter.borrow();
    for _ in 0..300 {
        let _ = app.script_eval("app.test.count()");
    }
    app.tick().expect("tick");
    let after = *counter.borrow();
    chk!(after - before == 300, format!("300 次回调全部执行（实际 {}）", after - before));

    println!("\n=== {} passed, {} failed ===", passed, failures.len());
    for failure in &failures {
        println!("  FAILED: {}", failure);
    }
    std::process::exit(failures.len() as i32);
}

fn abbreviate(text: &str) -> String {
    if text.len() <= 80 {
        text.to_string()
    } else {
        format!("{}...", &text[..80])
    }
}
