// Package wave 提供示例用的波形绘制指令生成。
//
// 为什么单独一个包：demo（headless 示例）与 window（真窗口示例）都要画同一张
// 波形图。早先两处各写一份 25/33 行的同构函数——改一处忘一处，两个示例的图
// 就对不上，而"对不上"用眼睛很难发现。
//
// 放在独立包里而不是 cmd/demo 里导出：cmd/* 是程序（package main），
// 不能被别的 main 包 import。
package wave

import (
	"fmt"
	"math"
	"strings"
)

// Chart 造波形绘制指令（JSON 文本）。
//
// 画布固定 360×180 —— 两个示例用同一块画布，示例要展示的是"能画"，
// 不是"画多大"；这样连尺寸参数都不需要。
func Chart(phase float64) string {
	const width, height = 360.0, 180.0
	const samples = 64
	const amplitude = 55.0

	var items []string
	items = append(items, `{"op":"clear","color":"#0d1117"}`)

	// 横向网格
	for i := 1; i < 4; i++ {
		y := height * float64(i) / 4.0
		items = append(items, fmt.Sprintf(
			`{"op":"line","x1":0,"y1":%g,"x2":%g,"y2":%g,"stroke":"#21262d","width":1}`,
			y, width, y))
	}
	// 纵向网格
	for i := 1; i < 6; i++ {
		x := width * float64(i) / 6.0
		items = append(items, fmt.Sprintf(
			`{"op":"line","x1":%g,"y1":0,"x2":%g,"y2":%g,"stroke":"#21262d","width":1}`,
			x, x, height))
	}

	// 正弦折线
	var points []string
	for i := 0; i < samples; i++ {
		x := width * float64(i) / float64(samples-1)
		y := height/2 - amplitude*math.Sin(float64(i)/float64(samples)*4*math.Pi+phase)
		points = append(points, fmt.Sprintf("[%.2f,%.2f]", x, y))
	}
	items = append(items, `{"op":"polyline","points":[`+strings.Join(points, ",")+
		`],"stroke":"#38bdf8","width":2}`)

	// 中线 + 标记圆
	items = append(items, fmt.Sprintf(
		`{"op":"line","x1":0,"y1":%g,"x2":%g,"y2":%g,"stroke":"#30363d","width":1}`,
		height/2, width, height/2))
	items = append(items, fmt.Sprintf(
		`{"op":"circle","cx":%g,"cy":%g,"r":5,"fill":"#f87171"}`, width, height/2))

	return "[" + strings.Join(items, ",") + "]"
}
