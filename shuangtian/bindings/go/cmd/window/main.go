// 霜天常驻窗口示例（Go）。
//
// 用法：
//   go run ./cmd/window              弹窗
//   go run ./cmd/window -frames 60   只跑 60 帧
package main

import (
	"flag"
	"fmt"
	"math"
	"os"
	"time"

	st "shuangtian/shuangtian"
	"shuangtian/wave"
)

const uiXML = `<Column gap="10" padding="16">
  <Text id="title" size="20" weight="bold">霜天 · 常驻窗口（Go）</Text>
  <Text id="hint" size="12" color="#8b949e">点按钮、按 Ctrl+S、关窗口都能看到反应</Text>
  <Row gap="8">
    <Button id="btn-add" text="点我 +1" />
    <Button id="btn-wave" text="切换波形" />
  </Row>
  <Canvas id="chart" width="360" height="180" label="波形图" />
  <Text id="status" size="12" color="#58a6ff">等待操作…</Text>
</Column>`


func main() {
	maxFrames := flag.Int("frames", 0, "只跑 N 帧后退出（0 = 一直跑）")
	flag.Parse()

	options := st.Options{
		Width:  520,
		Height: 560,
		Title:  "霜天 · 常驻窗口（Go）",
		// FillWorkArea=false：默认 true 会铺满工作区
		FillWorkArea: false,
		// Decorations=true：默认 false 是无边框
		Decorations: true,
		// Renderer 必须显式给：留空会 defer_gpu 后台升 GPU，之后截图是空白
		Renderer: "software",
	}

	app, err := st.NewApp("resident-go", "0.1.0", options)
	if err != nil {
		fmt.Println("create:", err)
		os.Exit(1)
	}
	defer app.Destroy()
	app.Start()

	metrics, _ := app.Metrics()
	fmt.Println("后端/指标：", metrics)
	viewport, _ := app.Viewport()
	fmt.Println("视口 =", viewport)

	root, err := app.BuildXML(uiXML)
	if err != nil {
		fmt.Println("build:", err)
		os.Exit(1)
	}
	app.SetRoot(root)
	app.Tick()

	clicks := 0
	phase := 0.0
	chart, _ := app.Find("#chart")
	status, _ := app.Find("#status")

	repaint := func() {
		if chart != nil {
			chart.SetCommands(wave.Chart(phase))
		}
	}
	repaint()
	app.Tick()

	app.On("click", "#btn-add", func(eventJSON string) {
		clicks++
		if status != nil {
			status.Set(map[string]any{"text": fmt.Sprintf("被点了 %d 次", clicks)})
		}
		fmt.Printf("  点击 #%d\n", clicks)
	})

	app.On("click", "#btn-wave", func(eventJSON string) {
		phase += math.Pi / 2
		repaint()
		if status != nil {
			status.Set(map[string]any{"text": fmt.Sprintf("波形相位 %.2f", phase)})
		}
		fmt.Printf("  切换波形 → 相位 %.2f\n", phase)
	})

	app.RegisterShortcut("s", st.ModCtrl, "demo.save")

	fmt.Println("\n窗口已弹出，关掉它（或 Ctrl+C）退出。\n")

	frame := 0
	started := time.Now()
	for !app.ShouldQuit() {
		app.Tick()  // 排版 + 绘制 + 送显
		app.Pump()  // 分派事件
		frame++
		if *maxFrames > 0 && frame >= *maxFrames {
			break
		}
		time.Sleep(time.Second / 60) // 让出 CPU
	}

	elapsed := time.Since(started).Seconds()
	fps := 0.0
	if elapsed > 0 {
		fps = float64(frame) / elapsed
	}
	fmt.Printf("\n共 %d 帧 / %.1f 秒 ≈ %.0f fps\n", frame, elapsed, fps)
	if status != nil {
		text, _ := status.Text()
		fmt.Printf("点击 %d 次，最后状态文本 = %q\n", clicks, text)
	}
	fmt.Println("窗口已关闭")
}
