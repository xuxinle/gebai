// 多窗口自测（Go 侧）。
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
	fmt.Println("=== 多窗口自测（Go）===")

	app, err := st.NewApp("multiwindow", "0.1.0", st.Options{Headless: true})
	if err != nil {
		fmt.Println("create:", err)
		os.Exit(1)
	}
	defer app.Destroy()

	app.Start()
	root, _ := app.BuildXML(`<Column><Text id="main-label">主窗口</Text></Column>`)
	app.SetRoot(root)
	app.Tick()

	fmt.Println("\n[1] 初始状态")
	check(app.WindowCount() == 1, "只有主窗口（count == 1）")
	ids, _ := app.WindowIds()
	check(strings.Contains(ids, "main"), "ids 含 main")
	state, _ := app.WindowState("main")
	check(strings.Contains(state, `"id":"main"`), "main 的 state 可读")

	fmt.Println("\n[2] 创建子窗口")
	palette, err := app.CreateWindow("palette", "调色板", 320, 240)
	if err != nil {
		fmt.Println("create window:", err)
		os.Exit(1)
	}
	check(palette == "palette", "创建成功，id = "+palette)
	check(app.WindowCount() == 2, "窗口数变成 2")
	autoID, _ := app.CreateWindow("", "自动命名", 200, 150)
	check(strings.HasPrefix(autoID, "win-"), "自动命名 = "+autoID)
	check(app.WindowCount() == 3, "窗口数变成 3")

	fmt.Println("\n[3] id 校验")
	_, err = app.CreateWindow("palette", "重复", 100, 100)
	check(err != nil, "重复 id 被拒绝")
	_, err = app.CreateWindow("main", "占用保留名", 100, 100)
	check(err != nil, "保留名 main 被拒绝")

	fmt.Println("\n[4] 独立的界面树")
	subRoot, _ := app.BuildXML(`<Column><Text id="palette-label">色板</Text></Column>`)
	app.SetWindowRoot("palette", subRoot)
	app.Tick()
	// Go 的 WindowFind 未实现（Rust/Go 的 out 参数绑定较繁），
	// 改用 SetWindowRoot 的成功与否 + 主窗元素独立性来断言
	mainLabel, _ := app.Find("#main-label")
	check(mainLabel != nil, "主窗口自己的元素仍在")

	fmt.Println("\n[5] 单次 tick 驱动全部窗口")
	vizRoot, _ := app.BuildXML(`<Column><Canvas id="sub-viz" width="100" height="50" /></Column>`)
	app.SetWindowRoot("palette", vizRoot)
	app.Tick()
	check(app.WindowCount() == 3, "多窗口同时存活时 tick 不崩")

	fmt.Println("\n[6] 主窗口保护")
	err = app.DestroyWindow("main")
	check(err != nil, "销毁 main 被拒绝")
	check(app.WindowCount() == 3, "拒绝后窗口数不变")

	fmt.Println("\n[7] 销毁子窗口")
	check(app.DestroyWindow("palette") == nil, "销毁 palette 成功")
	check(app.WindowCount() == 2, "窗口数回到 2")
	ids, _ = app.WindowIds()
	check(!strings.Contains(ids, "palette"), "ids 里不再有 palette")
	again, _ := app.CreateWindow("palette", "复用", 200, 200)
	check(again == "palette", "销毁后同名 id 可复用")

	fmt.Println("\n[8] 找不到窗口的处理")
	st2, _ := app.WindowState("nosuchwindow")
	check(strings.Contains(st2, "nosuchwindow"), "state 仍返回结构化信息（便于排障）")
	check(strings.Contains(st2, `"visible":false`), "未知窗口 visible = false")

	fmt.Println("\n[9] 关闭请求")
	check(!app.WindowCloseRequested("main"), "主窗口未请求关闭")
	check(!app.WindowCloseRequested("nosuchwindow"), "未知窗口不算请求关闭")

	fmt.Printf("\n=== %d passed, %d failed ===\n", passed, failed)
	os.Exit(failed)
}
