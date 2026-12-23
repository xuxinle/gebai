// Canvas 自定义绘制自测：Go 侧算数据 → 推指令 → C++ 绘制 → 截图核验。
package main

import (
	"fmt"
	"math"
	"os"
	"strings"

	st "shuangtian/shuangtian"
)

var passed, failed int

func check(cond bool, what string) {
	if cond {
		passed++
		fmt.Printf("  [ok]   %s\n", what)
	} else {
		failed++
		fmt.Printf("  [FAIL] %s\n", what)
	}
}

// buildWave 在 Go 里算正弦波，生成绘制指令。
//
// 这是"宿主算数据、C++ 绘制"模式的样板：数据在 Go 算，
// 绘制在 C++ 发生，中间只过一串 JSON。
func buildWave(samples int) string {
	var sb strings.Builder
	sb.WriteString("[")
	sb.WriteString(`{"op":"clear","color":"#0d1117"}`)
	for i := 1; i < 4; i++ {
		y := 200.0 * float64(i) / 4.0
		fmt.Fprintf(&sb, `,{"op":"line","x1":0,"y1":%g,"x2":400,"y2":%g,"stroke":"#1f2937","width":1}`, y, y)
	}
	sb.WriteString(`,{"op":"polyline","points":[`)
	for i := 0; i < samples; i++ {
		x := 400.0 * float64(i) / float64(samples-1)
		y := 100.0 - 60.0*math.Sin(float64(i)/float64(samples)*4*math.Pi)
		if i > 0 {
			sb.WriteString(",")
		}
		fmt.Fprintf(&sb, "[%.2f,%.2f]", x, y)
	}
	sb.WriteString(`],"stroke":"#38bdf8","width":2}`)
	sb.WriteString(`,{"op":"circle","cx":400,"cy":100,"r":5,"fill":"#f87171"}`)
	sb.WriteString(`,{"op":"text","x":8,"y":20,"text":"signal (go)","size":14,"color":"#e6edf3"}`)
	sb.WriteString("]")
	return sb.String()
}

func main() {
	fmt.Println("=== Go Canvas 绘制自测 ===")

	app, err := st.NewApp("canvas-go", "0.1.0", st.Options{Headless: true, Width: 480, Height: 320})
	if err != nil {
		fmt.Println("create:", err)
		os.Exit(1)
	}
	defer app.Destroy()

	// ⚠ 必须先 start 再 build：headless 下布局要到后端就绪后才跑，
	// 否则所有元素的 bounds 都是 0×0（画了也看不见）。
	app.Start()

	root, err := app.BuildXML(`<Column gap="8">
  <Text id="title">Canvas demo</Text>
  <Canvas id="wave" width="400" height="200" label="正弦波形" />
</Column>`)
	if err != nil {
		fmt.Println("build:", err)
		os.Exit(1)
	}
	app.SetRoot(root)
	app.Tick()

	wave, err := app.Find("#wave")
	if err != nil || wave == nil {
		fmt.Println("find:", err)
		os.Exit(1)
	}
	check(true, "Canvas 元素就位")

	fmt.Println("\n[1] 提交绘制指令")
	commands := buildWave(60)
	if err := wave.SetCommands(commands); err != nil {
		fmt.Println("set:", err)
		os.Exit(1)
	}
	diag, _ := wave.CanvasDiagnostics()
	check(strings.TrimSpace(diag) == "[]", fmt.Sprintf("无诊断: %s", strings.TrimSpace(diag)))

	fmt.Println("\n[2] 读回指令")
	readback, _ := wave.Commands()
	check(strings.Contains(readback, "polyline"), "读回含 polyline")

	fmt.Println("\n[3] 绘制计数")
	app.Tick()
	painted, _ := wave.PaintedCount()
	// 3 条网格 + 1 清屏 + 1 折线 + 1 圆 + 1 文本 = 7
	check(painted == 7, fmt.Sprintf("本帧画了 %d 条（期望 7）", painted))

	fmt.Println("\n[4] 截图核验")
	shot, err := app.Capture()
	check(err == nil && shot != "", fmt.Sprintf("截图: %s", shot))

	fmt.Println("\n[5] 改指令 → 画面变化")
	before, _ := app.CaptureHash()
	wave.SetCommands(`[{"op":"clear","color":"#ffffff"}]`)
	app.Tick()
	after, _ := app.CaptureHash()
	check(before != after, fmt.Sprintf("哈希变化（%s → %s）", before, after))

	fmt.Println("\n[6] 一条笔误不让整张图空白")
	wave.SetCommands(`[{"op":"clear","color":"#101010"},
	                   {"op":"nosuchop"},
	                   {"op":"line","x1":0,"y1":0,"x2":50,"y2":50,"stroke":"#fff"}]`)
	diag2, _ := wave.CanvasDiagnostics()
	check(strings.Contains(diag2, "nosuchop"), "诊断指出未知 op")
	app.Tick()
	painted2, _ := wave.PaintedCount()
	check(painted2 == 2, fmt.Sprintf("合法指令照画（%d 条）", painted2))

	fmt.Printf("\n=== %d passed, %d failed ===\n", passed, failed)
	os.Exit(failed)
}
