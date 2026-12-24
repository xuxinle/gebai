import { describe, expect, test } from "bun:test"
import { HOST_AGENT_MAX_TOOLS, buildHostAgentDef, normalizeHostAgent, validateHostAgentSpec } from "./host-agents"

const baseSpec = {
  name: "hostui",
  description: "宿主页面提供的界面操作能力",
  tools: [
    { name: "get_state", description: "读宿主当前界面状态" },
    { name: "set_field", description: "改宿主某个表单字段", parameters: { type: "object", properties: { path: { type: "string" } } }, approval: false, label: "改字段" },
  ],
}

describe("宿主子代理定义校验", () => {
  test("合法载荷：名字/描述/工具原样保留，参数 schema 与审批声明随载荷走", () => {
    const spec = normalizeHostAgent(baseSpec)
    expect(spec.name).toBe("hostui")
    expect(Object.keys(spec.tools ?? {}).sort()).toEqual(["get_state", "set_field"])
    // 默认需审批（执行权在宿主页面，批准权留给用户）；显式 approval:false 才免审
    expect(spec.requiresApproval).toEqual({ get_state: true, set_field: false })
    expect(spec.tools!.set_field!.parameters).toEqual({ type: "object", properties: { path: { type: "string" } } })
    expect(spec.tools!.set_field!.label).toBe("改字段")
    // 无参工具补空对象 schema（模型调用时不会缺 parameters）
    expect(spec.tools!.get_state!.parameters).toEqual({ type: "object", properties: {} })
  })

  test("未给 systemPrompt 时自动生成（说明这些工具由宿主页面执行）", () => {
    const spec = normalizeHostAgent(baseSpec)
    expect(spec.systemPrompt).toContain("宿主页面")
    expect(spec.systemPrompt).toContain("hostui_get_state")
    expect(spec.systemPrompt).toContain("默认需用户审批")
  })

  test("给了 systemPrompt 就原样使用（宿主自己定义这组能力的用法）", () => {
    const spec = normalizeHostAgent({ ...baseSpec, systemPrompt: "你是宿主界面的操作手。" })
    expect(spec.systemPrompt).toBe("你是宿主界面的操作手。")
  })

  test("名字非法/描述为空/工具名非法/参数 schema 非对象/工具重名 一律抛错", () => {
    expect(() => validateHostAgentSpec({ ...baseSpec, name: "HostUI" })).toThrow(/子代理名非法/)
    expect(() => validateHostAgentSpec({ ...baseSpec, name: "1host" })).toThrow(/子代理名非法/)
    expect(() => validateHostAgentSpec({ ...baseSpec, description: "  " })).toThrow(/description 不能为空/)
    expect(() => validateHostAgentSpec({ ...baseSpec, tools: [{ name: "Bad Name", description: "x" }] })).toThrow(/工具名非法/)
    expect(() => validateHostAgentSpec({ ...baseSpec, tools: [{ name: "ok", description: "x", parameters: [1] }] })).toThrow(/parameters 须为 JSON Schema 对象/)
    expect(() => validateHostAgentSpec({ ...baseSpec, tools: [{ name: "dup", description: "a" }, { name: "dup", description: "b" }] })).toThrow(/工具名重复/)
  })

  test("工具数超上限抛错（转发是跨窗口往返，接口不宜过宽）", () => {
    const tools = Array.from({ length: HOST_AGENT_MAX_TOOLS + 1 }, (_, i) => ({ name: `t${i}`, description: "x" }))
    expect(() => validateHostAgentSpec({ ...baseSpec, tools })).toThrow(/工具数超上限/)
  })

  test("非对象载荷直接拒绝", () => {
    expect(() => validateHostAgentSpec(null)).toThrow(/须为对象/)
    expect(() => validateHostAgentSpec([baseSpec])).toThrow(/须为对象/)
  })
})

describe("宿主子代理工具执行（转发）", () => {
  test("成功：把会话/子代理/工具/参数原样交给转发器，结果回给模型", async () => {
    const calls: Array<Record<string, unknown>> = []
    const def = buildHostAgentDef(validateHostAgentSpec(baseSpec), async (args) => {
      calls.push(args)
      return { ok: true, output: "界面已是目标状态", data: { rows: 3 } }
    })
    const res = await def.tools!.set_field!.execute({ path: "#name" }, { sessionId: "s1" } as never)
    expect(calls).toEqual([{ sessionId: "s1", agent: "hostui", tool: "set_field", args: { path: "#name" } }])
    expect(res.output).toBe("界面已是目标状态")
    expect(res.data).toEqual({ rows: 3 })
  })

  test("转发器返回 null（宿主不在线/超时）：如实说明未执行，而不是假装成功", async () => {
    const def = buildHostAgentDef(validateHostAgentSpec(baseSpec), async () => null)
    const res = await def.tools!.get_state!.execute({}, { sessionId: "s1" } as never)
    expect(res.output).toContain("宿主页面未响应")
    expect(res.output).toContain("hostui_get_state")
  })

  test("宿主报错：把宿主给的原因转述给模型（模型据此调整，不重试同一调用）", async () => {
    const def = buildHostAgentDef(validateHostAgentSpec(baseSpec), async () => ({ ok: false, error: "字段不存在: #name" }))
    const res = await def.tools!.set_field!.execute({ path: "#name" }, { sessionId: "s1" } as never)
    expect(res.output).toBe("宿主执行失败: 字段不存在: #name")
  })

  test("不给转发器时回落到 ctx.waitForHostCall（引擎按任务注入的通道）", async () => {
    const seen: Array<Record<string, unknown>> = []
    const def = buildHostAgentDef(validateHostAgentSpec(baseSpec))
    const ctx = {
      sessionId: "s2",
      waitForHostCall: async (call: Record<string, unknown>) => {
        seen.push(call)
        return { ok: true, output: "ok-from-ctx" }
      },
    }
    const res = await def.tools!.get_state!.execute({}, ctx as never)
    expect(seen).toEqual([{ agent: "hostui", tool: "get_state", arguments: {} }])
    expect(res.output).toBe("ok-from-ctx")
  })

  test("既无转发器又无 ctx 通道：同样按「宿主未响应」返回（不抛错中断工具批）", async () => {
    const def = buildHostAgentDef(validateHostAgentSpec(baseSpec))
    const res = await def.tools!.get_state!.execute({}, { sessionId: "s3" } as never)
    expect(res.output).toContain("宿主页面未响应")
  })
})
