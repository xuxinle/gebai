// 霜天常驻窗口示例（Rust）。
//
// 用法：
//   cargo run --release --bin window               弹窗
//   cargo run --release --bin window -- --frames 60  只跑 60 帧

use std::cell::Cell;
use std::rc::Rc;
use std::time::Instant;

use shuangtian::{App, AppOptions};

const UI_XML: &str = r##"<Column gap="10" padding="16">
  <Text id="title" size="20" weight="bold">霜天 · 常驻窗口（Rust）</Text>
  <Text id="hint" size="12" color="#8b949e">点按钮、按 Ctrl+S、关窗口都能看到反应</Text>
  <Row gap="8">
    <Button id="btn-add" text="点我 +1" />
    <Button id="btn-wave" text="切换波形" />
  </Row>
  <Canvas id="chart" width="360" height="180" label="波形图" />
  <Text id="status" size="12" color="#58a6ff">等待操作…</Text>
</Column>"##;

#[path = "../examples/wave.rs"]
mod wave;


fn main() {
    let args: Vec<String> = std::env::args().collect();
    let max_frames: usize = args
        .iter()
        .position(|value| value == "--frames")
        .and_then(|index| args.get(index + 1))
        .and_then(|value| value.parse().ok())
        .unwrap_or(0);

    let mut options = AppOptions::default();
    options.width = 520;
    options.height = 560;
    options.title = "霜天 · 常驻窗口（Rust）".to_string();
    options.fill_work_area = false; // 默认 true 会铺满工作区
    options.decorations = true;     // 默认 false 是无边框
    // 必须显式给渲染器：留空会 defer_gpu 后台升 GPU，之后截图是空白
    options.renderer = "software".to_string();

    let mut app = App::new("resident-rust", "0.1.0", options).expect("create");
    app.start().expect("start");
    println!("视口 = {}", app.viewport().unwrap_or_default());

    let mut root = app.build_xml(UI_XML).expect("build");
    app.set_root(Some(&mut root)).expect("set_root");
    app.tick().expect("tick");

    let chart = app.find("#chart").expect("find").expect("chart");
    chart.set_commands(&wave::chart(0.0)).expect("set_commands");
    app.tick().expect("tick");

    // Rust 的处理器是 FnMut + 'static，而 pump(&mut self) 独占借用 app ——
    // 所以处理器只能写共享格子，由外部读格子去改界面。
    let clicks = Rc::new(Cell::new(0usize));
    let phase = Rc::new(Cell::new(0.0f64));

    let clicks_add = Rc::clone(&clicks);
    app.on("click", "#btn-add", move |_event| {
        clicks_add.set(clicks_add.get() + 1);
    });
    let phase_wave = Rc::clone(&phase);
    app.on("click", "#btn-wave", move |_event| {
        phase_wave.set(phase_wave.get() + std::f64::consts::PI / 2.0);
    });

    app.register_shortcut("s", 1, "demo.save").expect("register_shortcut");

    println!("\n窗口已弹出，关掉它（或 Ctrl+C）退出。\n");

    let started = Instant::now();
    let mut frame = 0usize;
    let mut last_clicks = 0usize;
    let mut last_phase = 0.0f64;

    while !app.should_quit() {
        app.tick().expect("tick");   // 排版 + 绘制 + 送显
        let _ = app.pump();          // 分派事件给处理器

        // 处理器改的是格子；这里读格子并落到界面上
        let clicks_now = clicks.get();
        if clicks_now != last_clicks {
            last_clicks = clicks_now;
            if let Ok(Some(status)) = app.find("#status") {
                let _ = status.set_text(&format!("被点了 {clicks_now} 次"));
            }
            println!("  点击 #{clicks_now}");
        }
        let phase_now = phase.get();
        if (phase_now - last_phase).abs() > f64::EPSILON {
            last_phase = phase_now;
            let _ = chart.set_commands(&wave::chart(phase_now));
            if let Ok(Some(status)) = app.find("#status") {
                let _ = status.set_text(&format!("波形相位 {phase_now:.2}"));
            }
            println!("  切换波形 → 相位 {phase_now:.2}");
        }

        frame += 1;
        if max_frames > 0 && frame >= max_frames {
            break;
        }
        std::thread::sleep(std::time::Duration::from_millis(16)); // 让出 CPU
    }

    let elapsed = started.elapsed().as_secs_f64();
    let fps = if elapsed > 0.0 { frame as f64 / elapsed } else { 0.0 };
    println!("\n共 {frame} 帧 / {elapsed:.1} 秒 ≈ {fps:.0} fps");
    println!("点击 {} 次", clicks.get());
    println!("窗口已关闭");
}
