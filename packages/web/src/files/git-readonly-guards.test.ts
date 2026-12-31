/**
 * 只读部署的**写入口守卫**（`git.ts` 的源码契约）。
 *
 * 为什么这类断言要扫描源码而不是走单测：`git.ts` 的渲染函数依赖真实 DOM + 面板实例，
 * 单测起不了；而这几处缺陷的共同形态是「**按钮/菜单挡住了，另一条等价路径没挡**」——
 * 用户双击或按 Ctrl+Enter 真发了写请求，然后吃一个 403。
 *
 * 已修的三处（都属“只展示能用的东西”原则，见 docs/file-workbench-implementation.md §5.54）：
 *  ① 分支行双击 / Ctrl+Enter 检出 —— 工具条与右键都挡了，行上没挡；
 *  ② 储存栏「储存当前更改」按钮 —— 无条件渲染；
 *  ③ 储存行双击 pop / 右键 pop·apply·drop —— 确认后撞 403。
 *
 * 断言写法用 `normalized()`（剥注释 + 压空白）：判据是“这段代码在不在”，不是“怎么排版”。
 * 注释里会出现 `checkoutBranchRow`、`stash` 等字样（解释为什么挡），不剥注释就会把解释当证据。
 */
import { describe, expect, test } from "bun:test"
import { readFileSync } from "node:fs"
import { join } from "node:path"

const SRC = join(import.meta.dir, "..")
const raw = readFileSync(join(SRC, "files", "git.ts"), "utf8")

/** 剥注释（块 + 行）后压空白：与 style-contract.test.ts 同款工具，避免把解释性注释当证据。 */
function code(source: string): string {
  return source
    .replace(/\/\*[\s\S]*?\*\//g, "")
    .replace(/(^|[^:])\/\/[^\n]*/g, "$1")
    .replace(/\s+/g, " ")
}

const git = code(raw)

describe("分支行：检出是写操作，两条等价路径都要挡", () => {
  test("双击与 Ctrl+Enter 都经同一个带 writable 守卫的入口", () => {
    // 存在守卫函数且它先判 writable
    const at = git.indexOf("const checkoutIfWritable")
    expect(at).toBeGreaterThan(-1)
    const body = git.slice(at, at + 320)
    expect(body).toContain("hooks.writable()")
    // 守卫不通过时直接 return（不发请求）
    expect(body).toMatch(/if \(!hooks\.writable\(\)\) \{/)
    // 两条路径都走它，而不是直接调 checkoutBranchRow
    const after = git.slice(at, at + 900)
    expect(after).toContain("row.ondblclick = () => checkoutIfWritable()")
    expect(after).toContain("checkoutIfWritable()")
    // 反向：行上不得再有裸调（裸调 = 只读时照发写请求）
    expect(after).not.toContain("row.ondblclick = () => void checkoutBranchRow(b)")
  })
})

describe("储存栏：写动作按 writable 条件渲染，且进指纹", () => {
  test("「储存当前更改」受 writeOn 控制", () => {
    const at = git.indexOf("function renderStash(")
    expect(at).toBeGreaterThan(-1)
    const end = git.indexOf("function renderStashStatus", at)
    const body = git.slice(at, end > at ? end : at + 5000)
    expect(body).toContain("const writeOn = hooks.writable()")
    // 按钮在 writeOn 分支里（展开写法：...(writeOn ? [...] : [])）
    expect(body).toMatch(/\.\.\.\(writeOn \? \[/)
    expect(body).toContain("储存当前更改")
    // 指纹必须含 writeOn：能力位是异步到达的，不进指纹会停在“可写”的旧状态
    const fpAt = body.indexOf("fingerprint([")
    expect(fpAt).toBeGreaterThan(-1)
    expect(body.slice(fpAt, fpAt + 320)).toContain("writeOn")
  })

  test("双击恢复与右键 pop/apply/drop 都受 writeOn 控制", () => {
    const at = git.indexOf("function renderStash(")
    const end = git.indexOf("function renderStashStatus", at)
    const body = git.slice(at, end > at ? end : at + 5000)
    // 双击：只读时提示并 return，不发 stash pop
    expect(body).toMatch(/row\.ondblclick = \(\) => \{ if \(!writeOn\) \{/)
    // 右键：写类动作在 writeOn 分支里
    for (const label of ["弹出（pop", "应用（apply", "删除该储存"]) {
      expect(body).toContain(label)
    }
    expect(body).toMatch(/\.\.\.\(writeOn \? \[ \{ label: "弹出/)
    // 只读时仍保留的只读动作（不是把菜单清空）
    expect(body).toContain("查看内容差异（与父提交逐文件对比）")
    expect(body).toContain("复制引用")
  })
})

describe("小切换（分支/标签/储存/远程）：指纹取真正参与筛选的那个量", () => {
  test("tabsKey 用 writable()，不是 remoteEnabled()", () => {
    const at = git.indexOf("function renderRefsTabs(")
    expect(at).toBeGreaterThan(-1)
    const body = git.slice(at, at + 900)
    // 筛选规则：远程栏只在可写时列出
    expect(body).toContain('k !== "remotes" || hooks.writable()')
    // 指纹必须与筛选同源——用 remoteEnabled() 会在 GEBAI_GIT_REMOTE=false + 可写时
    // 筛选结果变了而指纹没变，栏停在旧状态
    const keyAt = body.indexOf("const tabsKey =")
    expect(keyAt).toBeGreaterThan(-1)
    const keyLine = body.slice(keyAt, keyAt + 120)
    expect(keyLine).toContain("hooks.writable()")
    expect(keyLine).not.toContain("hooks.remoteEnabled()")
  })
})
