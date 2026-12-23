// 长文本往返自测：校验 st_element_text 在大数据下不截断、不返回垃圾。
//
// 为什么专门有这一个测试：2026-12-23 实测发现 st_element_text 有悬垂引用缺陷
// （std::string_view 接临时 std::string），返回的「所需长度」是对的但内容是乱码。
// 当时 292 项多语言回归全部漏检 —— 都只写了 "Hello" 这种短串。
// 本测试逐字节 + CRC 校验，让这类缺陷不可能再溜过去。

use shuangtian::App;

fn payload(size: usize) -> String {
    // 每个位置字符不同：任何偏移或损坏都会让 CRC 不符。
    // 用纯 'A' 填不出问题——截断、错位、乱码都可能恰好还是 'A'。
    const ALPHABET: &[u8] = b"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    (0..size).map(|i| ALPHABET[i % ALPHABET.len()] as char).collect()
}

fn crc32(text: &str) -> u32 {
    // 标准 CRC-32（与 zlib 同参）
    let mut table = [0u32; 256];
    for (i, entry) in table.iter_mut().enumerate() {
        let mut c = i as u32;
        for _ in 0..8 {
            c = if c & 1 != 0 { 0xEDB8_8320 ^ (c >> 1) } else { c >> 1 };
        }
        *entry = c;
    }
    let mut crc = 0xFFFF_FFFFu32;
    for byte in text.as_bytes() {
        crc = table[((crc ^ *byte as u32) & 0xFF) as usize] ^ (crc >> 8);
    }
    crc ^ 0xFFFF_FFFF
}

fn main() {
    println!("=== 长文本往返自测（逐字节 + CRC 校验）===");
    let mut passed = 0;
    let mut failures: Vec<String> = Vec::new();
    // 两形状：chk!(cond, "字面") 与 chk!(cond, &format!(...))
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

    let mut app = App::with_defaults("longtext").expect("create");
    let mut root = app
        .build_xml(r#"<Column><Text id="big"></Text></Column>"#)
        .expect("build");
    app.set_root(Some(&mut root)).expect("set_root");
    app.start().expect("start");
    app.tick().expect("tick");
    let big = app.find("#big").expect("find").expect("big exists");
    chk!(true, "元素就位");

    println!("\n[1] 短文本基线");
    big.set_json(r#"{"text":"hello"}"#).expect("set");
    chk!(big.text().expect("text") == "hello", "短文本往返");

    println!("\n[2] 三档数据量（逐字节 + CRC）");
    for size in [1024usize, 128 * 1024, 256 * 1024] {
        let expected = payload(size);
        let encoded = serde_escape(&expected);
        if big
            .set_json(&format!("{{\"text\":\"{}\"}}", encoded))
            .is_err()
        {
            chk!(false, &format!("{} 字节：set 失败", size));
            continue;
        }
        match big.text() {
            Ok(actual) => {
                let same_len = actual.len() == size;
                let same_crc = crc32(&actual) == crc32(&expected);
                let first_diff = if same_len && same_crc {
                    None
                } else {
                    actual
                        .char_indices()
                        .zip(expected.chars())
                        .find(|((_, a), e)| a != e)
                        .map(|((i, _), _)| i)
                };
                chk!(
                    same_len && same_crc,
                    &format!(
                        "{:>7} 字节：长度 {}/{}{}",
                        size,
                        actual.len(),
                        size,
                        first_diff
                            .map(|i| format!(" 首个差异位置={}", i))
                            .unwrap_or_default()
                    ),
                );
            }
            Err(error) => chk!(false, &format!("{} 字节：读失败 {}", size, error)),
        }
    }

    println!("\n[5] 相邻元素不受影响");
    let mut app2 = App::with_defaults("longtext2").expect("create");
    let mut root2 = app2
        .build_xml(r#"<Column><Text id="a">A</Text><Text id="b">B</Text><Text id="big2"></Text></Column>"#)
        .expect("build");
    app2.set_root(Some(&mut root2)).expect("set_root");
    app2.start().expect("start");
    app2.tick().expect("tick");
    let big2 = app2.find("#big2").expect("find").expect("big2 exists");
    big2.set_json(&format!(
        "{{\"text\":\"{}\"}}",
        serde_escape(&payload(300 * 1024))
    ))
    .expect("set");
    chk!(
        app2.find("#a").expect("find").expect("a").text().expect("t") == "A",
        "前一个元素未被污染",
    );
    chk!(
        app2.find("#b").expect("find").expect("b").text().expect("t") == "B",
        "中间元素未被污染",
    );

    println!("\n=== {} passed, {} failed ===", passed, failures.len());
    for failure in &failures {
        println!("  FAILED: {}", failure);
    }
    std::process::exit(failures.len() as i32);
}

/// 最小 JSON 字符串转义（只处理本测试会出现的字符）。
fn serde_escape(text: &str) -> String {
    let mut out = String::with_capacity(text.len());
    for ch in text.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            other => out.push(other),
        }
    }
    out
}
