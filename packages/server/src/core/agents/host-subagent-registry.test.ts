/** 宿主子代理注册（iframe 嵌入）：与内置/二开/客卿同处一套定义表，差别在两条约束——
 *  同名一律拒绝（宿主页面无权替换歌白自身能力）、重注册视为更新（工具 execute 换成新的）。 */
import { describe, expect, test } from "bun:test"
import { SubAgentManager } from "./subagents"
import { ToolRegistry } from "../base/registry"
import type { SubAgentDef, Tool } from "../base/types"

function hostDef(name: string, marker: string): SubAgentDef {
  const tool: Tool = {
    name: "ping",
    description: "宿主探针",
    parameters: { type: "object", properties: {} },
    async execute() {
      return { output: marker }
    },
  }
  return { name, description: `宿主页面 ${name}`, systemPrompt: "宿主能力", tools: { ping: tool }, requiresApproval: { ping: true } }
}

describe("宿主子代理注册", () => {
  test("注册后进入定义表与 agent_list，装载后工具以 {agent}_ 前缀可解析", async () => {
    const registry = new ToolRegistry()
    const m = new SubAgentManager({ registry, preloadOverride: [] })
    const { replaced } = m.registerHostAgent(hostDef("hostui", "v1"))
    expect(replaced).toBe(false)
    expect(m.def("hostui")?.description).toBe("宿主页面 hostui")
    expect(m.hostAgentNames()).toEqual(["hostui"])
    await m.load("hostui", "s1")
    const rt = registry.resolve("hostui_ping")
    expect(rt?.agent).toBe("hostui")
    // 默认需审批（执行权在宿主页面，批准权留给用户）
    expect(rt?.tool.requiresApproval).toBe(true)
    expect((await rt!.tool.execute({}, {} as never)).output).toBe("v1")
  })

  test("与内置/二开同名一律拒绝（不覆盖歌白自身能力）", () => {
    const registry = new ToolRegistry()
    const m = new SubAgentManager({ registry, preloadOverride: [] })
    m.register({ name: "code", description: "内置", systemPrompt: "x" })
    expect(() => m.registerHostAgent(hostDef("code", "v1"))).toThrow(/已被占用/)
    expect(m.def("code")?.description).toBe("内置")
  })

  test("同来源重注册视为更新：工具 execute 换成新闭包，装载态保持", async () => {
    const registry = new ToolRegistry()
    const m = new SubAgentManager({ registry, preloadOverride: [] })
    m.registerHostAgent(hostDef("hostui", "v1"))
    await m.load("hostui", "s1")
    expect((await registry.resolve("hostui_ping")!.tool.execute({}, {} as never)).output).toBe("v1")
    const { replaced } = m.registerHostAgent(hostDef("hostui", "v2"))
    expect(replaced).toBe(true)
    // 旧 execute 不得残留：重注册先注销注册表里的旧工具，再装新的
    expect((await registry.resolve("hostui_ping")!.tool.execute({}, {} as never)).output).toBe("v2")
    expect(m.def("hostui")?.description).toBe("宿主页面 hostui")
  })

  test("注销：工具注册与定义一并消失，重复注销幂等", async () => {
    const registry = new ToolRegistry()
    const m = new SubAgentManager({ registry, preloadOverride: [] })
    m.registerHostAgent(hostDef("hostui", "v1"))
    await m.load("hostui", "s1")
    expect(m.unregisterHostAgent("hostui")).toBe(true)
    expect(registry.resolve("hostui_ping")).toBeUndefined()
    expect(m.def("hostui")).toBeUndefined()
    expect(m.hostAgentNames()).toEqual([])
    expect(m.unregisterHostAgent("hostui")).toBe(false)
  })

  test("普通 register 注册的同名定义不算宿主来源：宿主注销动不到它", () => {
    const registry = new ToolRegistry()
    const m = new SubAgentManager({ registry, preloadOverride: [] })
    m.register({ name: "manual_agent", description: "手工", systemPrompt: "x" })
    expect(m.unregisterHostAgent("manual_agent")).toBe(false)
    expect(m.def("manual_agent")?.description).toBe("手工")
  })
})
