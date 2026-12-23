// 霜天 Go 绑定自测。
//
// 这个测试能跑通本身就是最重要的一条：Go 的 cgo + LockOSThread + 霜天主循环
// 三者共存是"最容易静默挂死"的组合（实测过不 LockOSThread 会卡死）。
package main

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"

	st "shuangtian/shuangtian"
)

var passed int
var failures []string

func check(condition bool, what string) {
	if condition {
		passed++
		fmt.Printf("  [ok]   %s\n", what)
	} else {
		failures = append(failures, what)
		fmt.Printf("  [FAIL] %s\n", what)
	}
}

func checkErr(err error, expectedCode int, what string) {
	if err == nil {
		failures = append(failures, what+": no error")
		fmt.Printf("  [FAIL] %s: no error\n", what)
		return
	}
	var stErr *st.Error
	if errors.As(err, &stErr) && stErr.Code == expectedCode {
		passed++
		fmt.Printf("  [ok]   %s (code=%d %s)\n", what, stErr.Code, stErr.Name)
		return
	}
	failures = append(failures, what+": wrong code")
	fmt.Printf("  [FAIL] %s: got %v, want %d\n", what, err, expectedCode)
}

func main() {
	fmt.Println("=== Go binding self-test ===")

	// ── 1. 版本 ──
	fmt.Println("\n[1] version")
	check(len(st.Version()) > 0, fmt.Sprintf("version = %s", st.Version()))
	check(st.ABIVersion() == 10000, fmt.Sprintf("abi = %d", st.ABIVersion()))
	check(st.CheckABI() == nil, "ABI check passes")

	// ── 2. 组件自省 ──
	fmt.Println("\n[2] component introspection")
	components, err := st.Components()
	check(err == nil, "Components() no error")
	check(len(components) >= 80, fmt.Sprintf("%d components", len(components)))
	foundText, foundButton := false, false
	for _, c := range components {
		if c == "Text" {
			foundText = true
		}
		if c == "Button" {
			foundButton = true
		}
	}
	check(foundText, "Text present")
	check(foundButton, "Button present")

	textProps, _ := st.ComponentProperties("Text")
	hasText := false
	for _, p := range textProps {
		if p == "text" {
			hasText = true
		}
	}
	check(hasText, fmt.Sprintf("Text has 'text' (%d props)", len(textProps)))

	schema, _ := st.ComponentSchema("Switch")
	check(len(schema) > 10, fmt.Sprintf("Switch schema: %d bytes", len(schema)))

	// ── 3. 应用生命周期 ──
	fmt.Println("\n[3] app lifecycle")
	options := st.DefaultOptions()
	options.Headless = true
	options.Width = 1024
	options.Height = 768
	options.Title = "go-test"

	app, err := st.NewApp("go-test", "0.1.0", options)
	check(err == nil, "NewApp no error")
	if app == nil {
		fmt.Println("FATAL: cannot continue")
		os.Exit(1)
	}

	if err := app.Start(); err != nil {
		fmt.Printf("FATAL: start failed: %v\n", err)
		os.Exit(1)
	}
	check(true, "Start() succeeded (LockOSThread inside)")
	check(app.Headless(), "headless reported")
	check(app.ControlPort() > 0, fmt.Sprintf("control port = %d", app.ControlPort()))

	// ── 4. XML 建树 ──
	fmt.Println("\n[4] XML build")
	xml := `<Column gap="8">
  <Text id="title">Hello from Go</Text>
  <Button id="ok" variant="primary" text="OK" />
</Column>`
	root, err := app.BuildXML(xml)
	check(err == nil && root != nil, "BuildXML no error")
	check(app.LastBuildReport.Clean, fmt.Sprintf("build report clean (elements=%d)", app.LastBuildReport.Elements))

	if err := app.SetRoot(root); err != nil {
		fmt.Printf("FATAL: SetRoot failed: %v\n", err)
		os.Exit(1)
	}
	check(!root.Alive(), "root retired after SetRoot")

	// ── 5. 查找与读写 ──
	fmt.Println("\n[5] find / read / write")
	title, err := app.Find("#title")
	check(err == nil && title != nil, "Find('#title')")
	if title == nil {
		fmt.Println("FATAL: title not found")
		os.Exit(1)
	}

	text, _ := title.Text()
	check(text == "Hello from Go", fmt.Sprintf("text = %q", text))
	elementType, _ := title.Type()
	check(elementType == "Text", fmt.Sprintf("type = %s", elementType))

	result, err := title.Set(map[string]any{"text": "Changed from Go"})
	check(err == nil, "Set no error")
	check(len(result.Changed) == 1 && result.Changed[0] == "text", fmt.Sprintf("changed = %v", result.Changed))
	check(len(result.Rejected) == 0, "no rejected")

	text, _ = title.Text()
	check(text == "Changed from Go", "text actually changed")

	// 拼错属性名必须进 rejected
	typo, _ := title.Set(map[string]any{"textt": "typo"})
	check(len(typo.Rejected) == 1 && typo.Rejected[0].Reason == "unknown_name",
		fmt.Sprintf("typo rejected: %v", typo.Rejected))

	missing, _ := app.Find("#nope")
	check(missing == nil, "missing element returns nil (no error)")

	// ── 6. handled 语义 ──
	fmt.Println("\n[6] invoke + handled")
	handledClick, err := title.Invoke("click", "")
	check(err == nil, "Invoke(click) no error")
	fmt.Printf("         click handled = %v\n", handledClick)
	handledSubmit, err := title.Invoke("submit", "")
	check(err == nil, "Invoke(submit) no error")
	check(!handledSubmit, "submit on Text handled=false")

	// ── 7. 快照 ──
	fmt.Println("\n[7] snapshot / properties")
	snapshot, _ := title.Snapshot()
	check(snapshot["type"] == "Text", "snapshot has type")
	check(snapshot["bounds"] != nil, "snapshot has bounds")
	names, _ := title.PropertyNames()
	check(len(names) > 0, fmt.Sprintf("propertyNames has %d", len(names)))

	// ── 8. 句柄生命周期 ──
	fmt.Println("\n[8] handle lifetime")
	temp, err := app.Create("Text", map[string]any{"text": "temp"}, "temp")
	check(err == nil && temp != nil, "Create no error")
	check(temp.Alive(), "created element alive")
	tempID, _ := temp.ID()
	check(tempID == "temp", fmt.Sprintf("id = %s", tempID))

	_ = temp.Release()
	check(!temp.Alive(), "released element dead")
	_, err = temp.Text()
	checkErr(err, st.ErrHandle, "using released element returns error")

	moved, _ := app.Create("Text", nil, "")
	_ = title.AddChild(moved)
	check(!moved.Alive(), "child handle retired after AddChild")

	// ── 9. 主循环 ──
	fmt.Println("\n[9] main loop")
	for i := 1; i <= 3; i++ {
		frame, err := app.Tick()
		check(err == nil && frame == i, fmt.Sprintf("tick returned frame %d", frame))
	}
	metrics, err := app.Metrics()
	check(err == nil && len(metrics) > 0, fmt.Sprintf("metrics keys = %d", len(metrics)))

	// Run() 形式
	ran, err := app.Run(2, 0)
	check(err == nil && ran == 2, fmt.Sprintf("Run(2) ran %d frames", ran))

	// ── 10. 截图 ──
	fmt.Println("\n[10] capture")
	shotPath, err := app.Capture()
	check(err == nil && len(shotPath) > 0, fmt.Sprintf("capture path = %s", shotPath))
	if shotPath != "" {
		if info, statErr := os.Stat(shotPath); statErr == nil {
			check(info.Size() > 0, fmt.Sprintf("screenshot exists (%d bytes)", info.Size()))
			_ = os.Remove(shotPath)
		}
	}
	hash1, _ := app.CaptureHash()
	hash2, _ := app.CaptureHash()
	check(len(hash1) > 0, fmt.Sprintf("captureHash = %s", hash1))
	check(hash1 == hash2, "same frame -> same hash")

	// ── 11. 主题 ──
	fmt.Println("\n[11] theme")
	check(app.ThemeMode("dark") == nil, "themeMode(dark)")
	check(app.ThemeMode("light") == nil, "themeMode(light)")

	// ── 12. 错误分流 ──
	fmt.Println("\n[12] error taxonomy")
	_, err = st.ComponentProperties("NoSuch__")
	checkErr(err, st.ErrNotFound, "unknown component -> ErrNotFound")

	// ── 13. 并发：业务在 goroutine，界面操作回主线程 ──
	//
	// 这是 Go 版最有价值的验证：霜天主循环锁着 OS 线程，
	// 而 Go 的 goroutine 依然能并发跑业务 —— 两者不冲突。
	fmt.Println("\n[13] concurrency (goroutine + locked UI thread)")
	done := make(chan string, 1)
	go func() {
		// 业务计算在另一个 goroutine 上
		sum := 0
		for i := 1; i <= 100000; i++ {
			sum += i
		}
		done <- fmt.Sprintf("sum=%d", sum)
	}()
	// 主线程继续出帧（不被 goroutine 阻塞）
	for i := 0; i < 3; i++ {
		if _, err := app.Tick(); err != nil {
			break
		}
	}
	result2 := <-done
	check(result2 == "sum=5000050000", fmt.Sprintf("goroutine computed %s while UI ticked", result2))

	// ── 14. 销毁 ──
	fmt.Println("\n[14] destroy")
	app.RequestQuit()
	check(app.ShouldQuit(), "quit flag set")
	app.Destroy()
	check(true, "destroy ok (and OS thread unlocked)")

	// 销毁后能否再建 —— 验证 UnlockOSThread 是对的
	app2, err := st.NewApp("go-test-2", "0.1.0", st.DefaultOptions())
	if err == nil {
		app2.Destroy()
	}
	check(err == nil, "can create another app after destroy")

	report, _ := os.Getwd()
	fmt.Printf("\n=== %d passed, %d failed === (cwd=%s)\n", passed, len(failures), filepath.Base(report))
	for _, f := range failures {
		fmt.Printf("  FAILED: %s\n", f)
	}
	os.Exit(len(failures))
}
