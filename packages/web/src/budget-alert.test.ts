/**
 * 预算告警的前端分级（`sessions.ts` 的 `showBudgetAlert`）。
 *
 * 为什么值得单独钉：DESIGN「用量计量与会话统计·预算」承诺的是 `warn` 会「让前端提示」——
 * 而服务端只负责推 `event.usage.budget`，**推了没人接就等于告警只存在日志里**（这个缺陷真发生过）。
 * 分级语义也有讲究：
 *  - `blocked`（后续任务会被拒绝）必须是**常驻浮层**，不能是会自动消失的 toast——
 *    "你已经被拦住了"这种信息不该在被看到之前自己淡出；
 *  - `warnings`（接近上限）用 toast 即可。
 *
 * 这类断言只能钉「选了哪条通道」：`ui.ts` 的两个通道最终都写 DOM，单测里没有真 DOM
 * （见 scripts/test-preload.ts），因此用源码契约 + 纯逻辑两层结合。
 */
import { describe, expect, test } from "bun:test"
import { readFileSync } from "node:fs"
import { join } from "node:path"

const SRC = join(import.meta.dir)
const raw = readFileSync(join(SRC, "sessions.ts"), "utf8")

/** 剥注释后压空白：判据是「这段代码在不在」，不是排版（注释里也会提到这两个通道名）。 */
function code(source: string): string {
  return source
    .replace(/\/\*[\s\S]*?\*\//g, "")
    .replace(/(^|[^:])\/\/[^\n]*/g, "$1")
    .replace(/\s+/g, " ")
}

const src = code(raw)

describe("预算告警：分级与去重", () => {
  const at = src.indexOf("export function showBudgetAlert")
  const body = at >= 0 ? src.slice(at, at + 1400) : ""

  test("函数存在且先判 blocked、再判 warnings", () => {
    expect(at).toBeGreaterThan(-1)
    expect(body).toContain("blocked")
    expect(body).toContain("warnings")
    // blocked 分支必须在 warnings 之前且带 return（超阈阻断与"接近上限"不能都弹）
    const bi = body.indexOf("if (blocked.length)")
    const wi = body.indexOf("if (warnings.length)")
    expect(bi).toBeGreaterThan(-1)
    expect(wi).toBeGreaterThan(bi)
    expect(body.slice(bi, wi)).toContain("return")
  })

  test("blocked 走常驻浮层（showNoticeDialog level=error），不是 toast", () => {
    const bi = body.indexOf("if (blocked.length)")
    const seg = body.slice(bi, body.indexOf("if (warnings.length)"))
    expect(seg).toContain("showNoticeDialog")
    expect(seg).toContain('level: "error"')
    expect(seg).not.toContain("toast(")
  })

  test("warnings 走 toast", () => {
    const wi = body.indexOf("if (warnings.length)")
    const seg = body.slice(wi)
    expect(seg).toContain("toast(")
  })

  test("金额与 tokens 两种 metric 的文案单位不同", () => {
    expect(body).toContain('r.metric === "cost"')
  })
})

describe("预算告警：事件接线（推了必须有人接）", () => {
  const main = code(readFileSync(join(SRC, "main.ts"), "utf8"))

  test("main.ts 的事件分发里有 event.usage.budget 分支且调用了 showBudgetAlert", () => {
    // 回归：服务端推 event.usage.budget 而前端无人订阅，告警只存在日志里
    expect(main).toContain('ev.type === "event.usage.budget"')
    const at = main.indexOf('ev.type === "event.usage.budget"')
    const seg = main.slice(at, at + 700)
    expect(seg).toContain("showBudgetAlert")
  })

  test("按内容指纹去抖（每轮调用都推一次，不能每轮弹一个）", () => {
    const at = main.indexOf('ev.type === "event.usage.budget"')
    const seg = main.slice(at, at + 700)
    // 指纹比较 + 只在变化时提示
    expect(seg).toMatch(/const fp = JSON\.stringify/)
    expect(seg).toMatch(/if \(fp !== lastBudgetAlertFp\)/)
  })
})
