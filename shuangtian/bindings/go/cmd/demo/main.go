// 霜天六语言示例（Go 版）。与 Python 版跑同一份界面、同一张图。
package main

import (
	"fmt"
	"math"
	"os"
	"strings"

	st "shuangtian/shuangtian"
	"shuangtian/wave"
)

const uiXML = `<Column gap="10" padding="16">
  <Text id="title" size="20" weight="bold">霜天 · Go 示例</Text>
  <Text id="hint" size="12" color="#8b949e">点按钮看事件；Ctrl+S 触发快捷键</Text>
  <Row gap="8">
    <Button id="btn-a" text="加一次点击" />
    <Button id="btn-b" text="换个颜色" />
  </Row>
  <Canvas id="chart" width="360" height="180" label="正弦波形图" />
  <Text id="status" size="12" color="#58a6ff">等待操作…</Text>
</Column>`


func main() {
	fmt.Println("=== 霜天 Go 示例 ===")

	app, err := st.NewApp("demo-go", "0.1.0", st.Options{Headless: true, Width: 440, Height: 420})
	if err != nil {
		fmt.Println("create:", err)
		os.Exit(1)
	}
	defer app.Destroy()
	app.Start()

	// ① 建界面
	root, err := app.BuildXML(uiXML)
	if err != nil {
		fmt.Println("build:", err)
		os.Exit(1)
	}
	app.SetRoot(root)
	app.Tick()
	ids, _ := app.WindowIds()
	viewport, _ := app.Viewport()
	fmt.Printf("① 界面已建：windowCount=%d, viewport=%s\n", app.WindowCount(), viewport)

	// ② 画图
	chart, _ := app.Find("#chart")
	commands := wave.Chart(0)
	if err := chart.SetCommands(commands); err != nil {
		fmt.Println("   SetCommands 失败：", err)
	}
	app.Tick()
	painted, _ := chart.PaintedCount()
	diag, _ := chart.CanvasDiagnostics()
	fmt.Printf("② Canvas 已画：%d 条指令，诊断=%s\n", painted, diag)

	// ③ 事件 + 交互
	clicks := 0
	app.On("click", "#btn-a", func(eventJSON string) {
		clicks++
		if status, err := app.Find("#status"); err == nil && status != nil {
			status.Set(map[string]any{"text": fmt.Sprintf("按钮 A 被点了 %d 次", clicks)})
		}
		app.Tick()
	})
	btnA, _ := app.Find("#btn-a")
	handledClick := false
	for i := 0; i < 2; i++ {
		handledClick, _ = btnA.Invoke("click", "")
		app.Tick()
		app.Pump()
	}
	statusText := ""
	if status, err := app.Find("#status"); err == nil && status != nil {
		statusText, _ = status.Text()
	}
	fmt.Printf("③ 事件：点击处理了 %d 次（invoke 返回 %v），状态文本 = %q\n",
		clicks, handledClick, statusText)

	// ④ 快捷键
	app.RegisterShortcut("s", st.ModCtrl, "demo.save")
	app.PollEvents()
	handledShortcut, _ := app.SimulateShortcut("s", st.ModCtrl)
	app.Tick()
	events, _ := app.PollEvents()
	fmt.Printf("④ 快捷键：Ctrl+S handled=%v, 事件含登记名=%v\n",
		handledShortcut, strings.Contains(events, "demo.save"))

	// ⑤ 焦点 / 命中 / 无障碍
	focused, _ := btnA.Focus()
	app.Tick()
	bounds, _ := btnA.Bounds()
	cursor, _ := btnA.CursorAt(math.MinInt32, math.MinInt32)
	semantics, _ := chart.Semantics()
	focusedID, _ := app.FocusedID()
	fmt.Printf("⑤ 焦点=%v/%s, bounds=%s, 光标=%q, 画布无障碍=%v\n",
		focused, focusedID, bounds, cursor, strings.Contains(semantics, `"image"`))

	// ⑥ 多窗口
	palette, _ := app.CreateWindow("palette", "调色板", 240, 160)
	subRoot, _ := app.BuildXML(`<Column padding="12"><Text id="p-title">子窗口</Text>` +
		`<Canvas id="p-viz" width="180" height="80" /></Column>`)
	app.SetWindowRoot(palette, subRoot)
	app.Tick()
	ids, _ = app.WindowIds()
	fmt.Printf("⑥ 多窗口：ids=%s\n", ids)

	// ⑦ 换相位
	hashBefore, _ := app.CaptureHash()
	chart.SetCommands(wave.Chart(math.Pi / 2))
	app.Tick()
	painted2, _ := chart.PaintedCount()
	hashAfter, _ := app.CaptureHash()
	fmt.Printf("⑦ 改指令后画面变化：%s → %s (%v)，重画 %d 条\n",
		hashBefore, hashAfter, hashBefore != hashAfter, painted2)

	// ⑧ 截图
	target := "demo-go.png"
	if len(os.Args) > 1 {
		target = os.Args[1]
	}
	shot, captureErr := app.Capture()
	if captureErr == nil && shot != "" {
		if renameErr := os.Rename(shot, target); renameErr != nil {
			target = shot     // 改名失败就报临时路径，别假装成功
		}
	} else {
		fmt.Println("   截图失败：", captureErr)
	}
	fmt.Printf("⑧ 截图：%s\n", target)

	fmt.Println("\n=== Go 示例完成 ===")
}
