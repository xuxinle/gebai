// 阶段 3 六语言封装自测（Go 侧）。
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

func main() {
	fmt.Println("=== 阶段 3 控制面自测（Go）===")

	app, err := st.NewApp("stage3", "0.1.0", st.Options{Headless: true})
	if err != nil {
		fmt.Println("create:", err)
		os.Exit(1)
	}
	defer app.Destroy()

	app.Start()
	root, err := app.BuildXML(`<Column gap="8">
  <Text id="title">控制面</Text>
  <Input id="field" />
  <Button id="save" text="保存" />
  <Canvas id="viz" width="120" height="60" label="可视化" />
</Column>`)
	if err != nil {
		fmt.Println("build:", err)
		os.Exit(1)
	}
	app.SetRoot(root)
	app.Tick()

	// ── 1. 快捷键 ──
	fmt.Println("\n[1] 快捷键")
	if err := app.RegisterShortcut("s", st.ModCtrl, "file.save"); err != nil {
		fmt.Println("register:", err)
		os.Exit(1)
	}
	list, _ := app.Shortcuts()
	check(strings.Contains(list, `"s"`), "注册后出现在 Shortcuts 里")

	app.PollEvents() // 清空启动期事件
	handled, _ := app.SimulateShortcut("s", st.ModCtrl)
	check(handled, "模拟 Ctrl+S 被处理")

	app.Tick()
	events, _ := app.PollEvents()
	check(strings.Contains(events, "file.save"), "事件里带登记名")

	notHandled, _ := app.SimulateShortcut("x", st.ModCtrl)
	check(!notHandled, "未注册的 Ctrl+X 不命中")

	app.UnregisterShortcut("s", st.ModCtrl)
	list, _ = app.Shortcuts()
	check(!strings.Contains(list, `"s"`), "注销后消失")

	// ── 2. DPI / 视口 ──
	fmt.Println("\n[2] DPI / 视口")
	scale, _ := app.DeviceScale()
	check(scale > 0, fmt.Sprintf("DeviceScale = %g", scale))
	bufferScale, _ := app.BufferScale()
	check(bufferScale > 0, fmt.Sprintf("BufferScale = %g", bufferScale))
	viewport, _ := app.Viewport()
	check(strings.Contains(viewport, "width"), "Viewport = "+viewport)
	workArea, _ := app.WorkArea()
	check(strings.Contains(workArea, "width"), "WorkArea 可读")

	// ── 3. 焦点 ──
	fmt.Println("\n[3] 焦点")
	field, _ := app.Find("#field")
	title, _ := app.Find("#title")
	focusable, _ := field.IsFocusable()
	check(focusable, "Input 可聚焦")
	titleFocusable, _ := title.IsFocusable()
	check(!titleFocusable, "Text 不可聚焦")

	focused, _ := field.Focus()
	check(focused, "Input 接受焦点")
	app.Tick()
	isFocused, _ := field.IsFocused()
	check(isFocused, "Input 现在是聚焦态")
	focusedId, _ := app.FocusedID()
	check(focusedId == "field", "FocusedID = "+focusedId)

	titleFocused, _ := title.Focus()
	check(!titleFocused, "Text 拒绝焦点（返回 false）")

	// ── 4. 命中 / 几何 ──
	fmt.Println("\n[4] 命中 / 几何")
	bounds, _ := field.Bounds()
	check(strings.Contains(bounds, "width"), "field.Bounds = "+bounds)

	// 在自己矩形中心点必须命中自己（用 Bounds 里的数值粗略定位）
	hit := ""
	found := false
	for x := 0; x < 400 && !found; x += 20 {
		for y := 0; y < 300 && !found; y += 5 {
			id, _ := app.HitTest(x, y)
			if id == "field" {
				found = true
				hit = id
			}
		}
	}
	check(found, "扫描能找到命中 #field 的位置（找到 "+hit+"）")

	outside, _ := app.HitTest(99999, 99999)
	check(outside == "", "窗口外不命中")

	// ── 5. 光标 ──
	fmt.Println("\n[5] 光标")
	cursor, _ := field.CursorAt(math.MinInt32, math.MinInt32)
	check(cursor == "text", "Input 上是文本光标（实际 "+cursor+"）")
	save, _ := app.Find("#save")
	saveCursor, _ := save.CursorAt(math.MinInt32, math.MinInt32)
	check(saveCursor == "hand", "Button 上是手形（实际 "+saveCursor+"）")

	// ── 6. 无障碍 ──
	fmt.Println("\n[6] 无障碍")
	viz, _ := app.Find("#viz")
	semantics, _ := viz.Semantics()
	check(strings.Contains(semantics, `"image"`), "Canvas role = image")
	check(strings.Contains(semantics, "可视化"), "Canvas 的 label 出现在语义里")

	viz.SetSemanticsText("改过的描述")
	semantics, _ = viz.Semantics()
	check(strings.Contains(semantics, "改过的描述"), "新描述生效")

	tree, _ := app.SemanticsTree()
	check(strings.Contains(tree, "children"), "语义树含 children")

	// ── 7. WebView 降级 ──
	fmt.Println("\n[7] WebView（可选能力降级）")
	check(!app.WebViewSupported(), "headless 下如实报告不支持")
	reason, _ := app.WebViewUnsupportedReason()
	check(reason != "", "给出人话原因："+reason)

	state, _ := app.WebViewState()
	check(strings.Contains(state, `"supported":false`), "state 里 supported=false")
	check(strings.Contains(state, "reason"), "state 里带 reason")

	navErr := app.WebViewNavigate("https://example.com")
	check(navErr != nil, "不支持时返回错误")
	if navErr != nil {
		check(strings.Contains(strings.ToLower(navErr.Error()), "webview"),
			"错误说明是 webview 能力不足")
	}

	fmt.Printf("\n=== %d passed, %d failed ===\n", passed, failed)
	os.Exit(failed)
}
