// 跨语言回调自测：JS 当场调宿主 Go 函数并拿到返回值。
package main

import (
	"fmt"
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

func main() {
	fmt.Println("=== Go 跨语言回调自测 ===")

	fmt.Println("\n[0] 能力声明")
	check(st.ExposeSupported(), "ExposeSupported() 为真")

	app, err := st.NewApp("cbtest", "0.1.0", st.Options{Headless: true, EnableScript: true})
	if err != nil {
		fmt.Println("create:", err)
		os.Exit(1)
	}
	defer app.Destroy()

	fmt.Println("\n[1] 注册回调")
	counter := 0
	app.Callback("test.echo", func(args string) string {
		return `{"echo":` + args + `}`
	})
	app.Callback("test.count", func(args string) string {
		counter++
		return fmt.Sprintf(`{"n":%d}`, counter)
	})
	names, _ := app.Callbacks()
	check(len(names) == 2, fmt.Sprintf("Callbacks() = %v", names))

	root, err := app.BuildXML(`<Column><Text id="label">initial</Text></Column>`)
	if err != nil {
		fmt.Println("build:", err)
		os.Exit(1)
	}
	app.SetRoot(root)
	app.Start()
	app.Tick()

	fmt.Println("\n[2] JS 调宿主并拿到返回值")
	raw, err := app.ScriptEval(`JSON.stringify(app.test.echo('hi', 42))`)
	check(err == nil && strings.Contains(raw, "hi"), fmt.Sprintf("eval 返回: %.80s", raw))

	fmt.Println("\n[3] 未注册的名字在 JS 侧不可见")
	typeofResult, _ := app.ScriptEval(`typeof app.test.nosuch`)
	check(strings.Contains(typeofResult, "undefined"),
		fmt.Sprintf("未注册名字是 undefined（不存在全量轮询）: %s", typeofResult))

	fmt.Println("\n[4] 多次调用")
	counter = 0
	for i := 0; i < 3; i++ {
		app.ScriptEval(`app.test.count()`)
	}
	check(counter == 3, fmt.Sprintf("回调被调 %d 次", counter))

	fmt.Println("\n[5] 返回 null")
	app.Callback("test.null", func(args string) string { return "null" })
	nullResult, _ := app.ScriptEval(`app.test.null() === null`)
	check(strings.Contains(nullResult, "true"), "null 返回被正确识别")

	fmt.Println("\n[6] Go panic -> JS catch")
	app.Callback("test.boom", func(args string) string {
		panic("intentional failure")
	})
	// 注意：Go 回调里的 panic 会被 trampoline 的 recover 转成 __error，
	// 但 panic 走覆盖一次；这里先确认不会崩进程，再确认能被 catch。
	caught, _ := app.ScriptEval(`try { app.test.boom(); 'no-error' } catch (e) { 'caught' }`)
	check(strings.Contains(caught, "caught"), fmt.Sprintf("JS 侧 catch 到了: %s", caught))

	fmt.Println("\n[7] 回调里改界面（重入）")
	sawInCallback := false
	app.Callback("test.mutate", func(args string) string {
		sawInCallback = app.InCallback()
		label, _ := app.Find("#label")
		label.Set(map[string]any{"text": "changed by go"})
		return `{"ok":true}`
	})
	app.ScriptEval(`app.test.mutate()`)
	app.Tick()
	label, _ := app.Find("#label")
	labelText, _ := label.Text()
	check(sawInCallback, "回调内 InCallback() 为真")
	check(labelText == "changed by go", fmt.Sprintf("界面被回调改动: %q", labelText))
	check(!app.InCallback(), "回调外 InCallback() 为假")

	fmt.Println("\n[8] 注销")
	app.RemoveCallback("test.echo")
	after, _ := app.ScriptEval(`try { app.test.echo('x'); 'no-error' } catch (e) { 'caught' }`)
	check(strings.Contains(after, "caught"), "注销后调用报错")

	fmt.Println("\n[9] 大量调用稳定性")
	counter = 0
	for i := 0; i < 300; i++ {
		app.ScriptEval(`app.test.count()`)
	}
	app.Tick()
	check(counter == 300, fmt.Sprintf("300 次回调全部执行（实际 %d）", counter))

	fmt.Printf("\n=== %d passed, %d failed ===\n", passed, failed)
	os.Exit(failed)
}
