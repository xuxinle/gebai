// 霜天示例（Rust）—— 一个入口，两种模式。
//
//   cargo run --release --bin example              headless
//   cargo run --release --bin example -- --window  真窗口
//
// 两种模式的实现在 bin/demo 与 bin/window，本文件只做转发。

use std::process::Command;

fn main() {
    let mut window = false;
    let mut forwarded: Vec<String> = Vec::new();
    for arg in std::env::args().skip(1) {
        if arg == "--window" {
            window = true;
            continue;
        }
        forwarded.push(arg);
    }

    let binary = if window { "window" } else { "demo" };
    let directory = std::env::current_exe()
        .ok()
        .and_then(|path| path.parent().map(|parent| parent.to_path_buf()))
        .unwrap_or_else(|| std::path::PathBuf::from("."));

    let mut target = directory.join(binary);
    if !target.exists() {
        target = directory.join(format!("{binary}.exe"));
    }
    if !target.exists() {
        eprintln!("[FAIL] 找不到 {binary}（先 cargo build --release --bins）");
        std::process::exit(1);
    }

    match Command::new(&target).args(&forwarded).current_dir(&directory).status() {
        Ok(status) => std::process::exit(status.code().unwrap_or(1)),
        Err(error) => {
            eprintln!("[FAIL] 起不来：{error}");
            std::process::exit(1);
        }
    }
}
