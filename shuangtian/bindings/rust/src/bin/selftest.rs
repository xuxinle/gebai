// 霜天 Rust 绑定自测。
//
// Rust 在这六门语言里是唯一"没有运行时"的，所以本测试额外验证两件事：
//   1. Drop 真的会释放（用「先 drop 再用」触发 dead handle 错误）；
//   2. Element 是 !Send（这一条在编译期就成立，见 lib.rs 的 PhantomData 注释，
//      运行期测不了——所以这里只测运行期能测的部分）。

use shuangtian::{App, AppOptions, StError};
use std::fs;

static mut PASSED: i32 = 0;
static mut FAILURES: Vec<String> = Vec::new();

fn check(condition: bool, what: &str) {
    unsafe {
        if condition {
            PASSED += 1;
            println!("  [ok]   {}", what);
        } else {
            FAILURES.push(what.to_string());
            println!("  [FAIL] {}", what);
        }
    }
}

fn check_err(result: Result<(), StError>, expected_code: i32, what: &str) {
    match result {
        Ok(()) => {
            unsafe {
                FAILURES.push(format!("{}: no error", what));
            }
            println!("  [FAIL] {}: no error", what);
        }
        Err(error) if error.code == expected_code => {
            unsafe {
                PASSED += 1;
            }
            println!("  [ok]   {} (code={} {})", what, error.code, error.name);
        }
        Err(error) => {
            unsafe {
                FAILURES.push(format!("{}: wrong code {}", what, error.code));
            }
            println!("  [FAIL] {}: got {}, want {}", what, error.code, expected_code);
        }
    }
}

fn main() {
    println!("=== Rust binding self-test ===");

    // ── 1. 版本 ──
    println!("\n[1] version");
    check(!shuangtian::version().is_empty(), &format!("version = {}", shuangtian::version()));
    check(shuangtian::abi_version() == 10000, &format!("abi = {}", shuangtian::abi_version()));
    check(shuangtian::check_abi().is_ok(), "ABI check passes");

    // ── 2. 组件自省 ──
    println!("\n[2] component introspection");
    let components = App::components().unwrap_or_default();
    check(components.len() >= 80, &format!("{} components", components.len()));
    check(components.iter().any(|c| c == "Text"), "Text present");
    check(components.iter().any(|c| c == "Button"), "Button present");

    let text_props = App::component_properties("Text").unwrap_or_default();
    check(
        text_props.iter().any(|p| p == "text"),
        &format!("Text has 'text' ({} props)", text_props.len()),
    );
    let switch_schema = App::component_schema_json("Switch").unwrap_or_default();
    check(switch_schema.len() > 10, &format!("Switch schema: {} bytes", switch_schema.len()));

    // ── 3. 应用生命周期 ──
    println!("\n[3] app lifecycle");
    let mut options = AppOptions::default();
    options.headless = true;
    options.width = 1024;
    options.height = 768;
    options.title = "rust-test".into();

    let mut app = match App::new("rust-test", "0.1.0", options) {
        Ok(app) => app,
        Err(error) => {
            println!("FATAL: {}", error);
            std::process::exit(1);
        }
    };
    if let Err(error) = app.start() {
        println!("FATAL: start failed: {}", error);
        std::process::exit(1);
    }
    check(true, "start() succeeded");
    check(app.headless(), "headless reported");
    check(app.control_port() > 0, &format!("control port = {}", app.control_port()));

    // ── 4. XML 建树 ──
    println!("\n[4] XML build");
    let xml = r#"<Column gap="8">
  <Text id="title">Hello from Rust</Text>
  <Button id="ok" variant="primary" text="OK" />
</Column>"#;
    let mut root = match app.build_xml(xml) {
        Ok(root) => root,
        Err(error) => {
            println!("FATAL: build_xml failed: {}", error);
            std::process::exit(1);
        }
    };
    check(true, "build_xml no error");
    check(
        app.last_build_report.clean,
        &format!("build report clean (elements={})", app.last_build_report.elements),
    );

    if let Err(error) = app.set_root(Some(&mut root)) {
        println!("FATAL: set_root failed: {}", error);
        std::process::exit(1);
    }
    check(!root.alive(), "root retired after set_root");

    // ── 5. 查找与读写 ──
    println!("\n[5] find / read / write");
    let title = match app.find("#title") {
        Ok(Some(element)) => element,
        Ok(None) => {
            println!("FATAL: #title not found");
            std::process::exit(1);
        }
        Err(error) => {
            println!("FATAL: find failed: {}", error);
            std::process::exit(1);
        }
    };
    check(true, "find('#title')");

    check(title.text().unwrap_or_default() == "Hello from Rust", &format!("text = {:?}", title.text().unwrap_or_default()));
    check(title.element_type().unwrap_or_default() == "Text", &format!("type = {}", title.element_type().unwrap_or_default()));

    let (changed, rejected) = title.set_json(r#"{"text":"Changed from Rust"}"#).unwrap_or_default();
    check(changed.contains("text"), &format!("changed = {}", changed));
    check(!rejected.contains("unknown_name"), "no rejected unknown_name");
    check(title.text().unwrap_or_default() == "Changed from Rust", "text actually changed");

    // 拼错属性名必须进 rejected
    let (_, typo_rejected) = title.set_json(r#"{"textt":"typo"}"#).unwrap_or_default();
    check(typo_rejected.contains("unknown_name"), &format!("typo rejected: {}", typo_rejected));

    // 找不到 → Ok(None)
    check(app.find("#nope").unwrap_or(None).is_none(), "missing element returns Ok(None)");

    // ── 6. handled 语义 ──
    println!("\n[6] invoke + handled");
    let handled_click = title.invoke("click", "").unwrap_or(false);
    println!("         click handled = {}", handled_click);
    check(title.invoke("click", "").is_ok(), "invoke(click) no error");
    check(!title.invoke("submit", "").unwrap_or(true), "submit on Text handled=false");

    // ── 7. 快照 ──
    println!("\n[7] snapshot / properties");
    let snapshot = title.snapshot_json().unwrap_or_default();
    check(snapshot.contains("\"type\""), "snapshot has type");
    check(snapshot.contains("\"bounds\""), "snapshot has bounds");
    let names = title.property_names().unwrap_or_default();
    check(!names.is_empty(), &format!("property_names has {}", names.len()));

    // ── 8. Drop 真的释放 ──
    println!("\n[8] Drop semantics");
    let mut temp = app.create("Text", Some(r#"{"text":"temp"}"#), Some("temp")).unwrap();
    check(temp.alive(), "created element alive");
    check(temp.id().unwrap_or_default() == "temp", &format!("id = {}", temp.id().unwrap_or_default()));

    temp.release().unwrap();
    check(!temp.alive(), "released element dead");
    check_err(temp.text().map(|_| ()), shuangtian::ffi::ST_ERR_HANDLE, "using released element errors");

    // Drop 路径：作用域结束后句柄应失效
    {
        let scoped = app.create("Text", None, None).unwrap();
        check(scoped.alive(), "scoped element alive");
    }
    check(true, "scoped element dropped without crash");

    // ── 9. 主循环 ──
    println!("\n[9] main loop");
    for i in 1..=3 {
        let frame = app.tick().unwrap_or(0);
        check(frame == i, &format!("tick returned frame {}", frame));
    }
    let ran = app.run(2, 0.0).unwrap_or(0);
    check(ran == 2, &format!("run(2) ran {} frames", ran));
    check(app.metrics_json().map(|m| !m.is_empty()).unwrap_or(false), "metrics non-empty");

    // ── 10. 截图 ──
    println!("\n[10] capture");
    let shot_path = app.capture().unwrap_or_default();
    check(!shot_path.is_empty(), &format!("capture path = {}", shot_path));
    if !shot_path.is_empty() {
        if let Ok(info) = fs::metadata(&shot_path) {
            check(info.len() > 0, &format!("screenshot exists ({} bytes)", info.len()));
            let _ = fs::remove_file(&shot_path);
        }
    }
    let hash1 = app.capture_hash().unwrap_or_default();
    let hash2 = app.capture_hash().unwrap_or_default();
    check(!hash1.is_empty(), &format!("capture_hash = {}", hash1));
    check(hash1 == hash2, "same frame -> same hash");

    // ── 11. 主题 ──
    println!("\n[11] theme");
    check(app.theme_mode("dark").is_ok(), "theme_mode(dark)");
    check(app.theme_mode("light").is_ok(), "theme_mode(light)");

    // ── 12. 错误分流 ──
    println!("\n[12] error taxonomy");
    match App::component_properties("NoSuch__") {
        Err(error) if error.code == shuangtian::ffi::ST_ERR_NOT_FOUND => {
            unsafe { PASSED += 1; }
            println!("  [ok]   unknown component -> NOT_FOUND ({})", error.name);
        }
        other => {
            unsafe { FAILURES.push("unknown component error".into()); }
            println!("  [FAIL] unknown component: {:?}", other.err());
        }
    }

    // ── 13. 销毁 ──
    println!("\n[13] destroy");
    app.request_quit();
    check(app.should_quit(), "quit flag set");
    drop(app);
    check(true, "app dropped cleanly");

    // 销毁后能否再建
    let mut app2 = App::with_defaults("rust-test-2").unwrap();
    app2.start().unwrap();
    check(app2.control_port() > 0, "can create another app after drop");

    unsafe {
        println!("\n=== {} passed, {} failed ===", PASSED, FAILURES.len());
        for failure in &FAILURES {
            println!("  FAILED: {}", failure);
        }
        std::process::exit(FAILURES.len() as i32);
    }
}
