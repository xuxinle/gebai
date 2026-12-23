// Canvas 自定义绘制自测：Rust 侧算数据 → 推指令 → C++ 绘制 → 截图核验。

use shuangtian::App;

/// 在 Rust 里算正弦波，生成绘制指令（宿主算数据、C++ 绘制）。
fn build_wave(samples: usize) -> String {
    let mut out = String::from("[{\"op\":\"clear\",\"color\":\"#0d1117\"}");
    for index in 1..4 {
        let y = 200.0 * index as f64 / 4.0;
        out.push_str(&format!(
            ",{{\"op\":\"line\",\"x1\":0,\"y1\":{y},\"x2\":400,\"y2\":{y},\
             \"stroke\":\"#1f2937\",\"width\":1}}"
        ));
    }
    out.push_str(",{\"op\":\"polyline\",\"points\":[");
    for index in 0..samples {
        let x = 400.0 * index as f64 / (samples - 1) as f64;
        let y = 100.0 - 60.0 * ((index as f64 / samples as f64) * 4.0 * std::f64::consts::PI).sin();
        if index > 0 {
            out.push(',');
        }
        out.push_str(&format!("[{x:.2},{y:.2}]"));
    }
    out.push_str("],\"stroke\":\"#38bdf8\",\"width\":2}");
    out.push_str(",{\"op\":\"circle\",\"cx\":400,\"cy\":100,\"r\":5,\"fill\":\"#f87171\"}");
    out.push_str(
        ",{\"op\":\"text\",\"x\":8,\"y\":20,\"text\":\"signal (rust)\",\"size\":14,\
         \"color\":\"#e6edf3\"}",
    );
    out.push(']');
    out
}

fn main() {
    println!("=== Rust Canvas 绘制自测 ===");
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
    options.width = 480;
    options.height = 320;
    let mut app = App::new("canvas-rust", "0.1.0", options).expect("create");

    // ⚠ 必须先 start 再 build：headless 下布局要到后端就绪后才跑，
    // 否则所有元素 bounds 是 0×0（画了也看不见）。
    app.start().expect("start");

    let mut root = app
        .build_xml(
            r#"<Column gap="8">
  <Text id="title">Canvas demo</Text>
  <Canvas id="wave" width="400" height="200" label="正弦波形" />
</Column>"#,
        )
        .expect("build");
    app.set_root(Some(&mut root)).expect("set_root");
    app.tick().expect("tick");

    let wave = app.find("#wave").expect("find").expect("wave exists");
    chk!(true, "Canvas 元素就位");

    println!("\n[1] 提交绘制指令");
    wave.set_commands(&build_wave(60)).expect("set_commands");
    let diagnostics = wave.canvas_diagnostics().expect("diagnostics");
    chk!(diagnostics.trim() == "[]", format!("无诊断: {}", diagnostics.trim()));

    println!("\n[2] 读回指令");
    let readback = wave.commands().expect("commands");
    chk!(readback.contains("polyline"), "读回含 polyline");

    println!("\n[3] 绘制计数");
    app.tick().expect("tick");
    let painted = wave.painted_count().expect("painted_count");
    chk!(painted == 7, format!("本帧画了 {} 条（期望 7）", painted));

    println!("\n[4] 截图核验");
    let shot = app.capture().expect("capture");
    chk!(!shot.is_empty(), format!("截图: {}", shot));

    println!("\n[5] 改指令 → 画面变化");
    let before = app.capture_hash().expect("hash");
    wave.set_commands(r##"[{"op":"clear","color":"#ffffff"}]"##).expect("set");
    app.tick().expect("tick");
    let after = app.capture_hash().expect("hash");
    chk!(before != after, format!("哈希变化（{} → {}）", before, after));

    println!("\n[6] 一条笔误不让整张图空白");
    wave
        .set_commands(
            r##"[{"op":"clear","color":"#101010"},
                {"op":"nosuchop"},
                {"op":"line","x1":0,"y1":0,"x2":50,"y2":50,"stroke":"#fff"}]"##,
        )
        .expect("set");
    let diagnostics2 = wave.canvas_diagnostics().expect("diagnostics");
    chk!(diagnostics2.contains("nosuchop"), "诊断指出未知 op");
    app.tick().expect("tick");
    let painted2 = wave.painted_count().expect("painted_count");
    chk!(painted2 == 2, format!("合法指令照画（{} 条）", painted2));

    println!("\n=== {} passed, {} failed ===", passed, failures.len());
    for failure in &failures {
        println!("  FAILED: {}", failure);
    }
    std::process::exit(failures.len() as i32);
}
