/** 宿主子代理端到端：注册 → 装载进会话 → 模型调用其工具 → 引擎把调用转发给宿主 → 宿主回传结果。
 *  锁的是「agent 能操作宿主窗口」这条链路的完整性（iframe 嵌入场景的核心承诺）。 */
import { describe, expect, test } from "bun:test"
import { mkdtempSync, mkdirSync, rmSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import type { LLMCapabilities, MessageLike } from "@gebai/sdk"
import type { LLMChunk, LLMProvider, ChatOptions } from "../llm/llm"
import { AgentEngine } from "./engine"
import { SessionStore } from "../session/store"
import { ToolRegistry } from "../base/registry"
import { createGlobalTools } from "../tools"
import { Sandbox } from "../security/sandbox"
import { EnvManager } from "../session/env"
import { EventBus } from "../base/event-bus"
import { SubAgentManager } from "../agents/subagents"
import { loadConfig } from "../base/config"
import { normalizeHostAgent } from "../agents/host-agents"

/** 两轮假模型：第一轮调用宿主工具，第二轮收尾（断言工具结果已回灌）。 */
class HostProvider implements LLMProvider {
  readonly id = "fake"
  calls = 0
  seenTools: string[][] = []
  constructor(private toolName: string) {}
  capabilities(): LLMCapabilities {
    return { streaming: true, toolCalling: true, multimodal: false, maxContextTokens: 10000 }
  }
  async *chat(msgs: MessageLike[], opts?: ChatOptions): AsyncIterable<LLMChunk> {
    this.calls++
    this.seenTools.push((opts?.tools ?? []).map((t) => t.name))
    if (this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-host", name: this.toolName, arguments: { text: "新标题" } } }
      yield { type: "done" }
      return
    }
    yield { type: "text", text: `宿主答复：${msgs.at(-1)?.content}` }
    yield { type: "done" }
  }
}

async function setup(toolName = "hostui_set_headline") {
  const home = mkdtempSync(join(tmpdir(), "gebai-host-agent-"))
  mkdirSync(join(home, "users", "default"), { recursive: true })
  const config = loadConfig({ gebaiHome: home, auth: "local", sandbox: "off", preloadSubAgents: [], binaryMode: false })
  const store = new SessionStore({ home, maxMessages: config.maxCacheMessages })
  const registry = new ToolRegistry()
  for (const tool of Object.values(createGlobalTools())) registry.register(tool)
  const sandbox = new Sandbox({ home, enabled: false })
  const env = new EnvManager(store)
  const events = new EventBus()
  const subAgents = new SubAgentManager({ registry, preloadOverride: [] })
  await subAgents.discover()
  const provider = new HostProvider(toolName)
  const engine = new AgentEngine({ provider, registry, store, env, sandbox, events, config, subAgents, retryBackoffMs: 5, authMode: "local" })
  return { home, store, registry, sandbox, env, events, subAgents, engine, provider }
}

describe("宿主子代理端到端（iframe 嵌入的核心承诺）", () => {
  test("注册 → 装载 → 模型调用工具 → 引擎发 event.host.call → 宿主回传 → 结果回灌模型", async () => {
    const s = await setup()
    try {
      const session = await s.store.createSession("default", "t")
      // ① 宿主注册（宿主页面载荷 → 真子代理定义）
      const def = normalizeHostAgent({
        name: "hostui",
        description: "操作宿主页面",
        tools: [{ name: "set_headline", description: "改宿主标题", parameters: { type: "object", properties: { text: { type: "string" } } }, approval: false }],
      })
      s.subAgents.registerHostAgent(def)
      // ② 装载进会话：工具以 {agent}_ 前缀可解析
      await s.engine.loadAgentToSession(session.id, "default", "hostui")
      expect(s.registry.resolve("hostui_set_headline")).toBeDefined()

      // ③ 订阅宿主调用：像前端桥那样把它转给宿主页面并回传结果
      let seenArgs: Record<string, unknown> | undefined
      s.events.subscribe((e) => {
        if (e.type !== "event.host.call") return
        seenArgs = e.payload.arguments as Record<string, unknown>
        void s.engine.decideHostCallResult(session.id, String(e.payload.callId), {
          ok: true,
          output: "宿主标题已改为「新标题」",
          data: { changed: true },
        })
      })
      await s.engine.run(session.id, "default", "把宿主标题改一下")

      // 转发载荷：子代理名/工具名/参数原样到达宿主
      expect(seenArgs).toEqual({ text: "新标题" })
      // 宿主结果回灌模型：第二轮的工具消息内容是宿主输出
      const loaded = await s.store.load(session.id)
      const toolMsg = loaded!.messages.find((m) => m.role === "tool" && m.name === "hostui_set_headline")
      expect(toolMsg?.content).toContain("宿主标题已改为「新标题」")
      // 第一轮模型能看到该工具 schema；第二轮最终回复基于宿主结果
      expect(s.provider.seenTools[0]).toContain("hostui_set_headline")
      const last = loaded!.messages.filter((m) => m.role === "assistant").at(-1)
      expect(String(last?.content)).toContain("宿主答复")
      // 任务结束后无残留等待
      expect(s.engine.attachSnapshot(session.id)).toBeNull()
    } finally {
      rmSync(s.home, { recursive: true, force: true })
    }
  })

  test("等待期间 attach 快照带 host 待决调用（页面刷新后能被前端桥重放）", async () => {
    const s = await setup("hostui_get_headline")
    try {
      const session = await s.store.createSession("default", "t")
      s.subAgents.registerHostAgent(normalizeHostAgent({ name: "hostui", description: "d", tools: [{ name: "get_headline", description: "读标题", approval: false }] }))
      await s.engine.loadAgentToSession(session.id, "default", "hostui")
      let callId = ""
      // 不主动回传：让它保持等待（模拟宿主页面刚被刷新，新页面靠 attach 快照才能知道要执行什么呢）
      s.events.subscribe((e) => {
        if (e.type === "event.host.call") callId = String(e.payload.callId)
      })
      const run = s.engine.run(session.id, "default", "读取标题")
      const t0 = Date.now()
      while (!callId) {
        if (Date.now() - t0 > 2000) throw new Error("host.call not published")
        await new Promise((r) => setTimeout(r, 20))
      }
      const snap = s.engine.attachSnapshot(session.id)
      const pending = (snap?.pending ?? []).find((p) => p.type === "host")
      expect(pending).toBeDefined()
      expect(pending!.callId).toBe(callId)
      expect(pending!.agent).toBe("hostui")
      expect(pending!.tool).toBe("get_headline")
      // 收尾：回传后等待解开，任务正常结束
      await s.engine.decideHostCallResult(session.id, callId, { ok: true, output: "当前标题：X" })
      await run
    } finally {
      rmSync(s.home, { recursive: true, force: true })
    }
  })

  test("宿主未回传（页面关了）：工具结果如实报「宿主未响应」，模型据此调整而非以为成功", async () => {
    const s = await setup()
    try {
      const session = await s.store.createSession("default", "t")
      const def = normalizeHostAgent({ name: "hostui", description: "d", tools: [{ name: "set_headline", description: "改标题", approval: false }] })
      s.subAgents.registerHostAgent(def)
      await s.subAgents.load("hostui", session.id)
      // 不订阅、不回传：模拟宿主页面已消失（引擎等满超时后返回 null）
      const tool = s.registry.resolve("hostui_set_headline")!.tool
      const res = await tool.execute({}, { sessionId: session.id } as never).catch((err: Error) => ({ output: `THROW: ${err.message}` }))
      // 注：无任务运行时不发事件、直接返回「未响应」——与任务内的超时语义一致
      expect(String(res.output)).toContain("宿主页面未响应")
    } finally {
      rmSync(s.home, { recursive: true, force: true })
    }
  })
})
