// 事件回调（UI → 宿主代码）自测：Go。
package main

import (
	"fmt"
	"os"
	"strings"

	st "shuangtian/shuangtian"
)

var passed = 0
var failures []string

func check(cond bool, what string) {
	if cond {
		passed++
		fmt.Printf("  [ok]   %s\n", what)
	} else {
		failures = append(failures, what)
		fmt.Printf("  [FAIL] %s\n", what)
	}
}

func main() {
	fmt.Println("=== Go 事件回调自测 ===")

	app, err := st.NewApp("ev-go", "0.1.0", st.Options{Headless: true})
	if err != nil {
		fmt.Println("FATAL:", err)
		os.Exit(1)
	}
	defer app.Destroy()

	// Go 的线程亲和：Start 内部已 LockOSThread
	if err := app.Start(); err != nil {
		fmt.Println("FATAL start:", err)
		os.Exit(1)
	}

	root, err := app.BuildXML(`<Column>
  <Button id="save" text="save" />
  <Button id="cancel" text="cancel" />
</Column>`)
	if err != nil {
		fmt.Println("FATAL build:", err)
		os.Exit(1)
	}
	if err := app.SetRoot(root); err != nil {
		fmt.Println("FATAL setroot:", err)
		os.Exit(1)
	}
	if _, err := app.Tick(); err != nil {
		fmt.Println("FATAL tick:", err)
		os.Exit(1)
	}
	if _, _, err := app.Pump(); err != nil {
		fmt.Println("FATAL pump:", err)
		os.Exit(1)
	}

	fmt.Println("\n[1] 合成事件能被宿主收到")
	save, _ := app.Find("#save")
	if _, err := save.Invoke("click", ""); err != nil {
		fmt.Println("FATAL invoke:", err)
		os.Exit(1)
	}
	app.Tick()
	raw, _ := app.PollEvents()
	check(strings.Contains(raw, `"kind":"click"`), fmt.Sprintf("收到 click: %.90s", raw))
	check(strings.Contains(raw, `"id":"save"`), "目标 id = save")
	check(strings.Contains(raw, `"type":"Button"`), "类型 = Button")

	fmt.Println("\n[2] 分派器（On / Pump）")
	var received []string
	app.On("click", "#save", func(e string) { received = append(received, "save:"+e) })
	app.On("click", "*", func(e string) { received = append(received, "any") })
	save.Invoke("click", "")
	app.Tick()
	count, dropped, err := app.Pump()
	if err != nil {
		fmt.Println("FATAL pump:", err)
		os.Exit(1)
	}
	check(count == 2, fmt.Sprintf("分派 %d 个处理器", count))
	check(len(received) == 2, fmt.Sprintf("回调被调用 %d 次", len(received)))
	check(dropped == 0, fmt.Sprintf("无丢弃 (dropped=%d)", dropped))

	fmt.Println("\n[3] 不命中不触发")
	received = nil
	cancel, _ := app.Find("#cancel")
	cancel.Invoke("click", "")
	app.Tick()
	app.Pump()
	for _, item := range received {
		check(!strings.HasPrefix(item, "save:"), "点 cancel 不触发 save 的处理器")
	}

	fmt.Println("\n[4] Off 注销")
	removed := app.Off("click", "#save")
	check(removed == 1, fmt.Sprintf("移除 %d 个", removed))
	received = nil
	save.Invoke("click", "")
	app.Tick()
	app.Pump()
	check(len(received) == 1 && received[0] == "any", fmt.Sprintf("只剩通配符: %v", received))

	fmt.Println("\n[5] 订阅过滤（C 侧丢弃）")
	app.Off("click", "")
	app.Subscribe("click")
	save.Invoke("click", "")
	app.Tick()
	raw, _ = app.PollEvents()
	check(!strings.Contains(raw, "focus"), "只收 click，不含 focus")
	app.Subscribe()

	fmt.Println("\n[6] 队列上限（丢旧留新 + 不静默）")
	app.On("click", "*", func(e string) {})
	for i := 0; i < 800; i++ {
		save.Invoke("click", "")
	}
	app.Tick()
	events, droppedCount, _ := app.Pump()
	check(events == 512, fmt.Sprintf("队列上限 512，实际 %d", events))
	check(droppedCount > 0, fmt.Sprintf("丢弃被报告: %d", droppedCount))

	fmt.Println("\n[7] RunEvents 主循环")
	app2, _ := st.NewApp("ev-go-2", "0.1.0", st.Options{Headless: true})
	root2, _ := app2.BuildXML(`<Column><Button id="b" text="B" /></Column>`)
	app2.SetRoot(root2)
	app2.Start()
	app2.Tick()
	app2.Pump()
	hits := 0
	app2.On("click", "*", func(e string) { hits++ })
	b, _ := app2.Find("#b")
	b.Invoke("click", "")
	frames, err := app2.RunEvents(3, 0)
	if err != nil {
		fmt.Println("FATAL run:", err)
		os.Exit(1)
	}
	check(frames == 3, fmt.Sprintf("跑了 %d 帧", frames))
	check(hits >= 1, fmt.Sprintf("主循环里分派到了 %d 次", hits))
	app2.Destroy()

	fmt.Printf("\n=== %d passed, %d failed ===\n", passed, len(failures))
	for _, failure := range failures {
		fmt.Println("  FAILED:", failure)
	}
	os.Exit(len(failures))
}
