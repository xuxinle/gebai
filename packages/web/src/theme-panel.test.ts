import { describe, expect, test } from "bun:test"
import { readFileSync } from "node:fs"
import { join } from "node:path"

/**
 * 主题面板：二次选择行（黑白/面额/变体）**必须真的切到该主题**。
 *
 * 面板里每个色块的语义是「我要**这个主题**的这个形态」，所以点色块除了写入档位，
 * 还得把主题切过去。这一条很容易在重构里静默丢掉（`dim.set()` 看着就“已经做了事”），
 * 而丢掉后的现象是「点了像没反应」——不报错、不写日志。故按代码形态钉住：
 *   ① `renderOptionSet` 把切主题回调真的执行掉（不是只赋值不用）；
 *   ② 每个调用点都传入「切到该主题」的回调（`() => setTheme(t.id)`），
 *      变体（`variants`）与内置维度（`options`）两个来源都不能漏。
 *
 * 为什么不写运行时用例：面板渲染依赖整套 DOM 桩（state/ui/keymap 的元素树），
 * 单测复现成本远高于价值；真正的交互验证在浏览器里做（见 journal 记录的手工验证步骤）。
 */

const SRC = join(import.meta.dirname, "theme.ts")

describe("主题面板：二次选择色块必须真正切主题", () => {
  const src = readFileSync(SRC, "utf8")

  test("点击色块的回调真的执行「切主题」，且色块与重置共用同一段逻辑", () => {
    const start = src.indexOf("function renderOptionSet(")
    expect(start).toBeGreaterThanOrEqual(0)
    const rest = src.slice(start)
    const end = rest.search(/\n(?:function |const |let |export )/)
    const body = end >= 0 ? rest.slice(0, end) : rest
    // 切主题回调必须被真的调用（void xxx().then(...) 或 await xxx()），不能只赋值不用
    expect(body, "choose() 里未见切主题回调的执行").toMatch(/void\s+\w+\(\)\s*\.then\(|await\s+\w+\(\)/)
    // 色块与重置两个入口都走同一段 choose，不各自另写一份
    expect((body.match(/choose\(/g) ?? []).length).toBeGreaterThanOrEqual(2)
  })

  test("每个二次选择行的调用点都传入「切到该主题」的回调", () => {
    // 渲染处形如 `shell.appendChild(renderOptionSet(dim, () => setTheme(t.id)))`：
    // 按行取调用（含回调里的括号，不能用单层正则），variants 与 options 两个来源都要传
    const lines = src.split("\n").filter((l) => l.includes("renderOptionSet(") && l.includes("appendChild"))
    expect(lines.length, "未找到 renderOptionSet 的调用点").toBeGreaterThan(0)
    for (const line of lines) expect(line, `调用点缺「切到该主题」回调：${line.trim()}`).toContain("setTheme(t.id)")
  })
})
