// 事件回调（UI → 宿主代码）自测：Rust。
//
// Rust 在这个自测里额外演示一件事：`FnMut` 闭包天然能捕可变状态，
// 所以处理器不需要任何所有权体操 —— 直接 `move` 进一个 `Rc<RefCell<>>` 就行。
// 这是 Rust 相对 C#/Java 的一个实际便利（那里得靠 lambda 捕外部变量）。

use shuangtian::{App, AppOptions};
use std::cell::RefCell;
use std::rc::Rc;

fn main() {
    println!("=== Rust 事件回调自测 ===");

    let mut passed = 0;
    let mut failures: Vec<String> = Vec::new();
    macro_rules! check {
        ($cond:expr, $what:expr) => {
            if $cond {
                passed += 1;
                println!("  [ok]   {}", $what);
            } else {
                failures.push($what.to_string());
                println!("  [FAIL] {}", $what);
            }
        };
    }

    let mut app = App::with_defaults("ev-rust").expect("create");
    let mut options = AppOptions::default();
    options.headless = true;
    app = App::new("ev-rust", "0.1.0", options).expect("create with options");

    let mut root = app
        .build_xml(
            r#"<Column>
  <Button id="save" text="save" />
  <Button id="cancel" text="cancel" />
</Column>"#,
        )
        .expect("build");
    app.set_root(Some(&mut root)).expect("set_root");
    app.start().expect("start");
    app.tick().expect("tick");
    let _ = app.poll_events();

    println!("\n[1] 合成事件能被宿主收到");
    let mut save = app.find("#save").expect("find").expect("save exists");
    save.invoke("click", "").expect("invoke");
    app.tick().expect("tick");
    let events = app.poll_events().expect("poll");
    check!(events.len() == 1, format!("收到 {} 条", events.len()));
    check!(
        events[0].get("kind").map(|s| s.as_str()) == Some("click"),
        format!("kind = {:?}", events[0].get("kind"))
    );
    check!(
        events[0].get("id").map(|s| s.as_str()) == Some("save"),
        format!("id = {:?}", events[0].get("id"))
    );

    println!("\n[2] 分派器（on / pump）");
    let received: Rc<RefCell<Vec<String>>> = Rc::new(RefCell::new(Vec::new()));
    let bucket = Rc::clone(&received);
    app.on("click", "#save", move |event| {
        bucket
            .borrow_mut()
            .push(format!("save:{}", event.get("kind").cloned().unwrap_or_default()));
    });
    let bucket2 = Rc::clone(&received);
    app.on("click", "*", move |event| {
        bucket2
            .borrow_mut()
            .push(format!("any:{}", event.get("id").cloned().unwrap_or_default()));
    });
    save.invoke("click", "").expect("invoke");
    app.tick().expect("tick");
    let count = app.pump().expect("pump");
    check!(count == 2, format!("分派 {} 个处理器", count));
    check!(
        received.borrow().iter().any(|s| s.starts_with("save:")),
        format!("精确匹配: {:?}", received.borrow())
    );

    println!("\n[3] 不命中不触发");
    received.borrow_mut().clear();
    let mut cancel = app.find("#cancel").expect("find").expect("cancel exists");
    cancel.invoke("click", "").expect("invoke");
    app.tick().expect("tick");
    app.pump().expect("pump");
    check!(
        !received.borrow().iter().any(|s| s.starts_with("save:")),
        format!("点 cancel 不触发 save: {:?}", received.borrow())
    );

    println!("\n[4] off 注销");
    let removed = app.off("click", Some("#save"));
    check!(removed == 1, format!("移除 {} 个", removed));
    received.borrow_mut().clear();
    save.invoke("click", "").expect("invoke");
    app.tick().expect("tick");
    app.pump().expect("pump");
    check!(
        received.borrow().len() == 1 && received.borrow()[0].starts_with("any:"),
        format!("只剩通配符: {:?}", received.borrow())
    );

    println!("\n[5] 订阅过滤");
    app.off("click", None);
    app.subscribe(&["click"]).expect("subscribe");
    save.invoke("click", "").expect("invoke");
    app.tick().expect("tick");
    let filtered = app.poll_events().expect("poll");
    check!(
        filtered.iter().all(|e| e.get("kind").map(|s| s.as_str()) == Some("click")),
        format!("只收到 click（{} 条）", filtered.len())
    );
    app.subscribe(&[]).expect("subscribe all");

    println!("\n[6] 队列上限");
    app.on("click", "*", |_| {});
    for _ in 0..800 {
        save.invoke("click", "").expect("invoke");
    }
    app.tick().expect("tick");
    let bulk = app.poll_events().expect("poll");
    check!(bulk.len() == 512, format!("队列上限 512，实际 {}", bulk.len()));
    check!(app.last_dropped() > 0, format!("丢弃被报告: {}", app.last_dropped()));

    println!("\n[7] run_events 主循环");
    let mut app2 = App::with_defaults("ev-rust-2").expect("create");
    let mut root2 = app2
        .build_xml(r#"<Column><Button id="b" text="B" /></Column>"#)
        .expect("build");
    app2.set_root(Some(&mut root2)).expect("set_root");
    app2.start().expect("start");
    app2.tick().expect("tick");
    let _ = app2.poll_events();
    let hits: Rc<RefCell<usize>> = Rc::new(RefCell::new(0));
    let counter = Rc::clone(&hits);
    app2.on("click", "*", move |_| {
        *counter.borrow_mut() += 1;
    });
    let mut b = app2.find("#b").expect("find").expect("b exists");
    b.invoke("click", "").expect("invoke");
    let frames = app2.run_events(3, 0.0).expect("run_events");
    check!(frames == 3, format!("跑了 {} 帧", frames));
    check!(*hits.borrow() >= 1, format!("主循环里分派到了 {} 次", hits.borrow()));

    println!("\n=== {} passed, {} failed ===", passed, failures.len());
    for failure in &failures {
        println!("  FAILED: {}", failure);
    }
    std::process::exit(failures.len() as i32);
}
