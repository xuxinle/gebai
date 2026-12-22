import { describe, expect, test } from "bun:test"

/* compact-status 的 DOM 装配（气泡结构、挂载位置）由真机验证覆盖；
   这里只测纯逻辑：中文名称来源（服务端 Tool.label 声明）、兜底、以及状态机不抛错。
   跨包 bun test 不加载 web 的 preload，而 state.ts 在模块加载期就捕获了 document，
   与其搭一套会被模块加载顺序击穿的 DOM 桩，不如把纯逻辑抽出来单测。 */

const mod = await import("./compact-status")
const cards = await import("./tool-cards")

describe("简略模式运行中气泡——中文名称来自服务端声明", () => {
  test("工具声明了 label 就用它（各工具各有其名，不共用一个笼统词）", () => {
    cards.__setToolCardMetaForTest([
      ["read", { titleParams: ["path"] }],
      ["sh", { args: "code" }],
      ["js", { args: "code" }],
    ])
    cards.__setToolLabelsForTest([
      ["read", "读取中"],
      ["sh", "命令执行中"],
      ["js", "脚本运行中"],
      ["grep", "搜索中"],
      ["ls", "列目录中"],
      ["web_search", "联网搜索中"],
      ["bg_task", "后台任务中"],
    ])
    expect(mod.toolWord("read")).toBe("读取中")
    expect(mod.toolWord("grep")).toBe("搜索中")
    expect(mod.toolWord("ls")).toBe("列目录中")
    expect(mod.toolWord("web_search")).toBe("联网搜索中")
    expect(mod.toolWord("bg_task")).toBe("后台任务中")
    // 执行类必须能区分开：不能都叫同一个词
    expect(mod.toolWord("sh")).toBe("命令执行中")
    expect(mod.toolWord("js")).toBe("脚本运行中")
    expect(mod.toolWord("sh")).not.toBe(mod.toolWord("js"))
  })

  test("子Agent 命名空间前缀：全名登记优先，其次退短名", async () => {
    // 短名回退依赖「已注册子Agent 名单」（splitToolName 按它拆前缀）——测试里显式设上
    const state = await import("./state")
    state.setSubAgentNames(["code", "playwright"])
    cards.__setToolLabelsForTest([
      ["read", "读取中"],
      ["code_read", "代码读取中"],
    ])
    // 全名命中
    expect(mod.toolWord("code_read")).toBe("代码读取中")
    // 全名未登记 → 退短名
    expect(mod.toolWord("playwright_read")).toBe("读取中")
    state.setSubAgentNames([])
  })

  test("未声明 label / 元数据未拉到 → 兜底词「执行工具中」", () => {
    cards.__setToolLabelsForTest([])
    expect(mod.toolWord("read")).toBe("执行工具中")
    expect(mod.toolWord("vendor_widget")).toBe("执行工具中")
    expect(mod.toolWord("")).toBe("执行工具中")
    expect(mod.toolWord(undefined)).toBe("执行工具中")
  })
})

describe("简略模式运行中气泡——状态机（会话级）", () => {
  test("工具栈：开始→结束，多工具并发时末项在顶", () => {
    expect(() => {
      mod.beginCompactTool("sm1", "a", "列目录中")
      mod.beginCompactTool("sm1", "b", "搜索中")
      mod.endCompactTool("sm1", "b")
      mod.endCompactTool("sm1", "a")
      mod.endCompactTool("sm1", "a") // 重复结束是幂等的
    }).not.toThrow()
  })

  test("会话隔离：A 会话的进行中状态不影响 B 会话", () => {
    expect(() => {
      mod.beginCompactTool("sA", "x", "读取中")
      mod.beginCompactTool("sB", "y", "写入中")
      mod.clearCompactStatus("sA")
      mod.endCompactTool("sB", "y")
    }).not.toThrow()
  })

  test("空会话 id 一律忽略（不抛错、不建状态）", () => {
    expect(() => {
      mod.beginCompactTool("", "a", "命令执行中")
      mod.endCompactTool("", "a")
      mod.setCompactThinking("", true)
      mod.clearCompactStatus("")
    }).not.toThrow()
  })
})
