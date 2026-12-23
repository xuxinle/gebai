// 示例用的波形绘制指令生成。
//
// 为什么单独一个文件：demo（headless 示例）与 window（真窗口示例）都要画同一张
// 波形图。早先两处各写一份 27/33 行的同构函数——改一处忘一处，两个示例的图
// 就对不上，而"对不上"用眼睛很难发现。
//
// 用法（两个 bin 里各一行）：
//     #[path = "../wave.rs"] mod wave;
//
// `src/bin/` 下每个文件是独立 crate，不能互相 import；`#[path]` 是标准库
// 提供的跨文件 include 机制，比塞进 lib.rs 更干净（示例代码不该进库的公共面）。

/// 造波形绘制指令（JSON 文本）。画布固定 360×180。
///
/// 两个示例用同一块画布——示例要展示的是"能画"，不是"画多大"，
/// 这样连尺寸参数都不需要。
pub fn chart(phase: f64) -> String {
    const WIDTH: f64 = 360.0;
    const HEIGHT: f64 = 180.0;
    const SAMPLES: usize = 64;
    const AMPLITUDE: f64 = 55.0;

    let mut items: Vec<String> = Vec::new();
    items.push(r##"{"op":"clear","color":"#0d1117"}"##.to_string());

    // 横向网格
    for index in 1..4 {
        let y = HEIGHT * index as f64 / 4.0;
        items.push(format!(
            r##"{{"op":"line","x1":0,"y1":{y},"x2":{WIDTH},"y2":{y},"stroke":"#21262d","width":1}}"##
        ));
    }
    // 纵向网格
    for index in 1..6 {
        let x = WIDTH * index as f64 / 6.0;
        items.push(format!(
            r##"{{"op":"line","x1":{x},"y1":0,"x2":{x},"y2":{HEIGHT},"stroke":"#21262d","width":1}}"##
        ));
    }

    // 正弦折线
    let mut points: Vec<String> = Vec::new();
    for index in 0..SAMPLES {
        let x = WIDTH * index as f64 / (SAMPLES - 1) as f64;
        let y = HEIGHT / 2.0
            - AMPLITUDE * ((index as f64 / SAMPLES as f64) * 4.0 * std::f64::consts::PI + phase).sin();
        points.push(format!("[{x:.2},{y:.2}]"));
    }
    items.push(format!(
        r##"{{"op":"polyline","points":[{}],"stroke":"#38bdf8","width":2}}"##,
        points.join(",")
    ));

    // 中线 + 标记圆
    items.push(format!(
        r##"{{"op":"line","x1":0,"y1":90,"x2":{WIDTH},"y2":90,"stroke":"#30363d","width":1}}"##
    ));
    items.push(format!(
        r##"{{"op":"circle","cx":{WIDTH},"cy":90,"r":5,"fill":"#f87171"}}"##
    ));

    format!("[{}]", items.join(","))
}
