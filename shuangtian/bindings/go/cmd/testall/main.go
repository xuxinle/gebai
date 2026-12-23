// 霜天 Go 绑定 —— 全部自测入口（只做编排）。
//
// 各组测试是独立的 cmd/*，这里依次跑它们。加一组只改下面的表。
package main

import (
	"fmt"
	"os"
	"os/exec"
	"strings"
)

var parts = [][2]string{
	{"selftest", "./cmd/selftest"},
	{"events", "./cmd/events"},
	{"longtext", "./cmd/longtext"},
	{"callback", "./cmd/callback"},
	{"canvas", "./cmd/canvas"},
	{"control", "./cmd/stage3"},
	{"window", "./cmd/windowtest"},
}

func main() {
	root, err := os.Getwd()
	if err != nil {
		fmt.Println("cwd:", err)
		os.Exit(1)
	}

	fmt.Println("=== 霜天 Go 绑定 · 全部自测 ===")
	failed := 0

	for _, part := range parts {
		name, pkg := part[0], part[1]
		padding := 60 - len(name)
		if padding < 0 {
			padding = 0
		}
		fmt.Printf("\n── %s %s\n", name, strings.Repeat("-", padding))

		// 用 `go run` 而不是自己 `go build` 出 exe 再跑。
		//
		// ⚠ 这条不是风格偏好，是实测踩出来的：
		// 在本程序内部调 `go build -o st-part-longtext.exe ./cmd/longtext`
		// 产出的二进制，跑起来会崩在 `fatal error: unknown caller pc`（GC 扫栈）；
		// 而**在命令行里手工执行同一条 go build**、生成同名同路径的文件，却能通过。
		// 同一个产物、同一个名字，只因构建发起者的进程不同而行为不同——
		// 继续用 go build 就得跟这种偶发崩溃长期共处，不划算。
		//
		// `go run` 由 go 命令自己管理产物，实测稳定。
		run := exec.Command("go", "run", pkg)
		run.Dir = root
		run.Stdout = os.Stdout
		run.Stderr = os.Stderr
		run.Env = os.Environ()
		if err := run.Run(); err != nil {
			fmt.Printf("  [FAIL] %s: %v\n", name, err)
			failed++
		}

	}

	fmt.Println()
	fmt.Println(strings.Repeat("=", 68))
	if failed == 0 {
		fmt.Println("  ALL PASSED")
	} else {
		fmt.Printf("  %d part(s) FAILED\n", failed)
	}
	fmt.Println(strings.Repeat("=", 68))
	os.Exit(failed)
}
