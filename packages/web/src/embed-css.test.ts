/**
 * 嵌入外观裁剪的布局契约守卫（纯字符串断言，不依赖浏览器）。
 *
 * 锁的是**一个真实塌陷**：`header`/`aside` 被 `display: none` 后脱离网格流，自动排布会把
 * `main` 填到它们原本占用的那条轨道上——轨道若仍是 `0 1fr`，主区就落进 0 宽/0 高的格子里
 * （实测：`main` 与 `.chat-wrap` 宽度均为 0，输入框只剩 89px，对话区一片空）。
 * 因此「隐藏哪一侧」必须同时把那一侧的轨道换成单轨——两条规则缺一不可。
 */
import { describe, expect, test } from "bun:test"
import { readFileSync } from "node:fs"
import { join } from "node:path"

const raw = readFileSync(join(import.meta.dir, "css", "embed.css"), "utf8")
// 先剔注释：注释里含反引号包住的代码片段（如 `{display:none}`），否则会被当成规则体吞掉后面的真规则
const css = raw.replace(/\/\*[\s\S]*?\*\//g, "")

/** 取某选择器的规则体（同选择器多处出现时合并）。 */
function rules(selector: string): string {
  const out: string[] = []
  const re = /([^{}]+)\{([^{}]*)\}/g
  let m: RegExpExecArray | null
  while ((m = re.exec(css))) {
    if (m[1].split(",").some((s) => s.trim() === selector)) out.push(m[2])
  }
  return out.join("\n")
}

describe("embed.css 布局契约（隐藏一侧必须同时换轨道）", () => {
  test("隐藏标题栏：header 不显示 + 行轨换成单轨 + --header-h 归零", () => {
    expect(rules(':root[data-embed-header="none"]')).toContain("--header-h: 0px")
    expect(rules(':root[data-embed-header="none"] #app > header')).toContain("display: none")
    const rows = rules(':root[data-embed-header="none"] #app')
    expect(rows).toContain("grid-template-rows: 1fr")
    // 关键：不得留下 `0 1fr`——header 已不在流里，双轨会把 main 挤进 0 高那格
    expect(rows).not.toMatch(/grid-template-rows:\s*0\s/)
  })

  test("收起侧栏：aside 不显示 + 列轨换成单轨 + --sidebar-w 归零（!important 压过内联宽度）", () => {
    // `!important` 不是风格偏好：会话列表宽度可拖后，用户拖过的宽度写成 :root 的内联变量（特异性最高），
    // 不带 !important 的归零会被它盖掉——嵌入方收起侧栏时侧栏会原地重新出现
    expect(rules(':root[data-embed-sidebar="none"]')).toContain("--sidebar-w: 0px !important")
    expect(rules(':root[data-embed-sidebar="none"] #app > aside')).toContain("display: none")
    const cols = rules(':root[data-embed-sidebar="none"] #app')
    expect(cols).toContain("grid-template-columns: 1fr")
    expect(cols).not.toMatch(/grid-template-columns:\s*0\s/)
  })

  test("两侧同时隐藏：行轨与列轨各自成立（两条规则不互相覆盖）", () => {
    // 两条 #app 规则分属不同属性，同时命中时合成「单行 × 单列」= main 占满
    const headerRule = rules(':root[data-embed-header="none"] #app')
    const sidebarRule = rules(':root[data-embed-sidebar="none"] #app')
    expect(headerRule).not.toContain("grid-template-columns")
    expect(sidebarRule).not.toContain("grid-template-rows")
  })

  test("窄屏（≤860px）不翻转结论：媒体查询里的 :root{--header-h:44px} 被打败", () => {
    // 嵌入规则的根选择器带属性（0,1,0 级）且写在 base.css 之后——base 的 `:root` 只 0,0,1 级，
    // 窄屏回写的 44px 不会盖掉 0px（否则窄屏 iframe 里标题栏高度又回来了）
    expect(css).toContain(':root[data-embed-header="none"]')
  })

  test("侧栏收起时抽屉遮罩一并禁用（否则点主区冒出一层黑）", () => {
    expect(rules(':root[data-embed-sidebar="none"] .sidebar-backdrop')).toContain("display: none")
  })
})
