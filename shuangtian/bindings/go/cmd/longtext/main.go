// 长文本往返自测：校验 st_element_text 在大数据下不截断、不返回垃圾。
//
// 为什么专门有这一个测试：2026-12-23 实测发现 st_element_text 有悬垂引用缺陷
// （std::string_view 接临时 std::string），返回的「所需长度」是对的但内容是乱码。
// 当时 292 项多语言回归全部漏检——都只写了 "Hello" 这种短串。
// 本测试逐字节 + CRC 校验，让这类缺陷不可能再溜过去。
package main

import (
	"fmt"
	"hash/crc32"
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

// payload 造一段可校验的文本：每个位置字符不同，任何偏移或损坏都会让 CRC 不符。
// 用纯 'A' 填不出问题——截断、错位、乱码都可能恰好还是 'A'。
func payload(size int) string {
	alphabet := "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
	var sb strings.Builder
	sb.Grow(size)
	for i := 0; i < size; i++ {
		sb.WriteByte(alphabet[i%len(alphabet)])
	}
	return sb.String()
}

func crc(text string) uint32 { return crc32.ChecksumIEEE([]byte(text)) }

func main() {
	fmt.Println("=== 长文本往返自测（逐字节 + CRC 校验）===")

	app, err := st.NewApp("longtext", "0.1.0", st.Options{Headless: true})
	if err != nil {
		fmt.Println("create:", err)
		os.Exit(1)
	}
	defer app.Destroy()
	app.Start()

	root, err := app.BuildXML(`<Column><Text id="big"></Text></Column>`)
	if err != nil {
		fmt.Println("build:", err)
		os.Exit(1)
	}
	app.SetRoot(root)
	app.Tick()
	big, _ := app.Find("#big")
	check(big != nil, "元素就位")

	fmt.Println("\n[1] 短文本基线")
	big.SetText("hello")
	text, _ := big.Text()
	check(text == "hello", fmt.Sprintf("短文本往返: %q", text))

	fmt.Println("\n[2] 三档数据量（逐字节 + CRC）")
	for _, size := range []int{1024, 128 * 1024, 256 * 1024} {
		expected := payload(size)
		if err := big.SetText(expected); err != nil {
			check(false, fmt.Sprintf("%d 字节：set 失败 %v", size, err))
			continue
		}
		actual, err := big.Text()
		sameLen := len(actual) == size
		sameCRC := crc(actual) == crc(expected)
		firstDiff := -1
		if !(sameLen && sameCRC) {
			for i := 0; i < len(actual) && i < size; i++ {
				if actual[i] != expected[i] {
					firstDiff = i
					break
				}
			}
		}
		extra := ""
		if !(sameLen && sameCRC) {
			extra = fmt.Sprintf(" 首个差异=%d err=%v", firstDiff, err)
		}
		check(sameLen && sameCRC, fmt.Sprintf("%7d 字节：长度 %d/%d%s", size, len(actual), size, extra))
	}

	fmt.Println("\n[5] 相邻元素不受影响")
	app2, _ := st.NewApp("longtext2", "0.1.0", st.Options{Headless: true})
	defer app2.Destroy()
	app2.Start()
	root2, _ := app2.BuildXML(`<Column><Text id="a">A</Text><Text id="b">B</Text><Text id="big2"></Text></Column>`)
	app2.SetRoot(root2)
	app2.Tick()
	big2, _ := app2.Find("#big2")
	big2.SetText(payload(300 * 1024))
	a, _ := app2.Find("#a")
	b, _ := app2.Find("#b")
	at, _ := a.Text()
	bt, _ := b.Text()
	check(at == "A", "前一个元素未被污染")
	check(bt == "B", "中间元素未被污染")

	fmt.Printf("\n=== %d passed, %d failed ===\n", passed, failed)
	os.Exit(failed)
}
