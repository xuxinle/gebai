// 霜天 Rust 绑定 —— 全部自测入口（只做编排）。
//
// 各组测试是独立的 bin，这里依次跑它们。加一组只改下面的表。
//
// 为什么用「跑编译好的 exe」而不是把各组的 fn 拼进来：
// 各组顶部都 `use shuangtian::...`，拼进同一个 crate 后会有大量重复导入
// 与命名冲突，还得逐组改。编排式入口不动它们。

use std::process::Command;

const PARTS: &[(&str, &str)] = &[
    ("selftest", "selftest"),
    ("events", "events"),
    ("longtext", "longtext"),
    ("callback", "callback"),
    ("canvas", "canvas"),
    ("control", "stage3"),
    ("window", "windowtest"),
];

fn main() {
    println!("=== 霜天 Rust 绑定 · 全部自测 ===");

    // 当前 exe 所在目录 = target/release
    let directory = std::env::current_exe()
        .ok()
        .and_then(|path| path.parent().map(|parent| parent.to_path_buf()))
        .unwrap_or_else(|| std::path::PathBuf::from("."));

    // 把 st_c.dll 放到 exe 旁边。
    //
    // 为什么必须做：cargo 的产物在 target/release/，而 st_c.dll 在包根目录。
    // Windows 的 DLL 搜索路径**优先看 exe 所在目录**，不看 cwd —— 所以
    // 不拷过去时每个组都以 0xC0000135（找不到 DLL）退出，而且
    // `Command::status()` 只给一个退出码，控制台什么也不打。
    // 实测症状：七个组"全部 FAILED"但一个字输出都没有。
    let dll_source = directory.join("..").join("..").join("st_c.dll");
    let dll_target = directory.join("st_c.dll");
    if dll_source.exists() && !dll_target.exists() {
        let _ = std::fs::copy(&dll_source, &dll_target);
    }

    let mut failed = 0usize;
    for (name, binary) in PARTS {
        let padding = 60usize.saturating_sub(name.len());
        println!("\n── {} {}", name, "-".repeat(padding));

        let exe = directory.join(format!("{binary}.exe"));
        let exe = if exe.exists() {
            exe
        } else {
            directory.join(binary) // 非 Windows 没有 .exe 后缀
        };

        if !exe.exists() {
            // 打出实际找的路径：路径拼接错了会让七个组一起"找不到"，
            // 而错误信息里不带路径就无从判断是没构建还是找错地方。
            println!("  [SKIP] 找不到 {}（先 cargo build --release --bins）", exe.display());
            failed += 1;
            continue;
        }

        match Command::new(&exe).current_dir(&directory).status() {
            Ok(status) => {
                if !status.success() {
                    failed += 1;
                }
            }
            Err(error) => {
                println!("  [FAIL] 起不来：{error}");
                failed += 1;
            }
        }
    }

    println!();
    println!("{}", "=".repeat(68));
    if failed == 0 {
        println!("  ALL PASSED");
    } else {
        println!("  {failed} part(s) FAILED");
    }
    println!("{}", "=".repeat(68));
    std::process::exit(failed as i32);
}
