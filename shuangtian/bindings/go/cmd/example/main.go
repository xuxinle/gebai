// 霜天示例（Go）—— 一个入口，两种模式。
//
//	go run ./cmd/example            headless：离屏渲染 → 存 PNG
//	go run ./cmd/example --window   真窗口
//
// 两种模式的实现在 cmd/demo 与 cmd/window，本包只做转发。
package main

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
)

// moduleRoot 找到含 go.mod 的目录：从可执行文件位置逐级上溯。
func moduleRoot() (string, error) {
	executable, err := os.Executable()
	if err != nil {
		return "", err
	}
	dir := filepath.Dir(executable)
	for index := 0; index < 12; index++ {
		if _, statErr := os.Stat(filepath.Join(dir, "go.mod")); statErr == nil {
			return dir, nil
		}
		parent := filepath.Dir(dir)
		if parent == dir {
			break
		}
		dir = parent
	}
	return "", os.ErrNotExist
}

func main() {
	window := false
	var programArgs []string
	for _, arg := range os.Args[1:] {
		if arg == "--window" {
			window = true
			continue
		}
		programArgs = append(programArgs, arg)
	}

	pkg := "./cmd/demo"
	if window {
		pkg = "./cmd/window"
	}

	// 顺序必须是 `go run <包> <程序参数>`。
	// 早先把包放在程序参数之后，go 就把输出路径当成包名去解析，
	// 报 `stat <路径>: directory not found` —— 那个路径看着完全正常，
	// 很难联想到是参数顺序问题。
	forwarded := append([]string{"run", pkg}, programArgs...)
	forwarded = append(forwarded, pkg)

	cmd := exec.Command("go", forwarded...)
	// cwd 必须是 go 模块根（含 go.mod 的目录）。
	//
	// 为什么要显式设：`go run ./cmd/demo` 里的相对包路径是相对**进程 cwd**
	// 解析的。不设时子进程继承调用方 cwd，从别处调用就找不到包——
	// 而错误信息会把转发下去的输出路径当成包名，报 `stat <路径>: directory not found`，
	// 完全指不到真正原因。
	//
	// 定位方式用**可执行文件位置**反推，而不是 cwd：用 cwd 猜（"往上退两级"）
	// 在 `go run` 下并不可靠（临时目录里没有 go.mod）。
	if root, err := moduleRoot(); err == nil {
		cmd.Dir = root
	}
	cmd.Stdout = os.Stdout
	cmd.Stderr = os.Stderr
	cmd.Stdin = os.Stdin
	if err := cmd.Run(); err != nil {
		fmt.Println("[FAIL]", err)
		os.Exit(1)
	}
}
