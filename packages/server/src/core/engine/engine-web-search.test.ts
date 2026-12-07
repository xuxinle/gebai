/** 引擎层：`web_search` 的**配置门控**（配了搜索服务才提供工具）与子会话工具面同构。
 *
 * 与 `core/tools/web-search.test.ts` 的分工：那边验证「已提供后怎么搜」，这边验证
 * 「给不给」——schema 里有没有、按名调用解析不解析得到、子会话继承时是否同样收敛。
 */
import { describe, expect, test } from "bun:test"
import { mkdirSync, mkdtempSync, rmSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import type { LLMCapabilities, MessageLike } from "@gebai/sdk"
import { loadConfig } from "../base/config"
import { EventBus } from "../base/event-bus"
import { ToolRegistry } from "../base/registry"
import { SubAgentManager } from "../agents/subagents"
import { Sandbox } from "../security/sandbox"
import { EnvManager } from "../session/env"
import { SessionStore } from "../session/store"
import { createGlobalTools } from "../tools"
import { AgentEngine } from "./engine"
import type { ChatOptions, LLMChunk, LLMProvider } from "../llm/llm"

/** 最小假 Provider：默认只吐一段文本收尾；`callTool` 指定时第一轮先发一个工具调用。
 *  每轮记录收到的工具 schema 名（断言「模型看到的工具面」）。 */
class StubProvider implements LLMProvider {
  readonly id = "stub"
  seenTools: string[][] = []
  calls = 0
  callTool?: { name: string; arguments: Record<string, unknown> }
  capabilities(): LLMCapabilities {
    return { streaming: true, toolCalling: true, multimodal: false, maxContextTokens: 100_000 }
  }
  async *chat(_msgs: MessageLike[], opts?: ChatOptions): AsyncIterable<LLMChunk> {
    this.calls++
    this.seenTools.push((opts?.tools ?? []).map((t) => t.name))
    if (this.callTool && this.calls === 1) {
      yield { type: "tool_call", toolCall: { id: "tc-ws", name: this.callTool.name, arguments: this.callTool.arguments } }
      yield { type: "done" }
      return
    }
    yield { type: "text", text: "ok" }
    yield { type: "done" }
  }
}

/** 只跑一轮收尾、不入工具循环；测试要的是「模型看到的工具面」。 */
async function setup() {
  const home = mkdtempSync(join(tmpdir(), "gebai-engine-websearch-"))
  mkdirSync(join(home, "users", "default"), { recursive: true })
  const config = loadConfig({ gebaiHome: home, auth: "local", sandbox: "off", preloadSubAgents: [], binaryMode: false, safeMode: false })
  const store = new SessionStore({ home })
  const registry = new ToolRegistry()
  for (const tool of Object.values(createGlobalTools())) registry.register(tool)
  const sandbox = new Sandbox({ home, enabled: false })
  const env = new EnvManager(store)
  const events = new EventBus()
  const subAgents = new SubAgentManager({ registry, preloadOverride: [] })
  await subAgents.discover()
  const provider = new StubProvider()
  const engine = new AgentEngine({ provider, registry, store, env, sandbox, events, config, subAgents, retryBackoffMs: 5, authMode: "local" })
  // 项目根 .env 的 LLM 配置会随 process.env 并入任务 env：清掉，让「本次会话配了什么」成为唯一变量
  const saved: Record<string, string | undefined> = {}
  for (const k of Object.keys(process.env)) {
    if (k.startsWith("GEBAI_LLM_")) {
      saved[k] = process.env[k]
      delete process.env[k]
    }
  }
  const restore = () => {
    for (const [k, v] of Object.entries(saved)) {
      if (v === undefined) delete process.env[k]
      else process.env[k] = v
    }
  }
  return { home, store, engine, provider, restore }
}

const WITH_SEARCH = JSON.stringify([
  { name: "ds", model: "deepseek-flash", url: "https://api.deepseek.com", api_key: "sk-m", search_url: "https://api.deepseek.com", search_api_key: "sk-s" },
])
const WITHOUT_SEARCH = JSON.stringify([{ name: "ds", model: "deepseek-flash", url: "https://api.deepseek.com", api_key: "sk-m" }])

describe("web_search 配置门控（引擎）", () => {
  test("模型配置声明了搜索服务：schema 含 web_search，可解析执行", async () => {
    const { home, store, engine, provider, restore } = await setup()
    const s = await store.createSession("default", "t")
    await store.setEnv(s.id, "default", { GEBAI_LLM_MODELS: WITH_SEARCH })
    await engine.run(s.id, "default", "hi")
    expect(provider.seenTools[0]).toContain("web_search")
    restore()
    rmSync(home, { recursive: true, force: true })
  }, 60000)

  test("未声明搜索服务：schema 不含 web_search（模型看不到，按名调用也解析不到）", async () => {
    const { home, store, engine, provider, restore } = await setup()
    const s = await store.createSession("default", "t")
    await store.setEnv(s.id, "default", { GEBAI_LLM_MODELS: WITHOUT_SEARCH })
    await engine.run(s.id, "default", "hi")
    const tools = provider.seenTools[0]
    expect(tools).not.toContain("web_search")
    // 同批其他全局工具照旧（门控只影响这一项，不波及工具面）
    expect(tools).toContain("fetch_url")
    expect(tools).toContain("read")
    restore()
    rmSync(home, { recursive: true, force: true })
  }, 60000)

  test("未声明搜索服务时按名硬调：被拒为未知工具（不执行、不报配置错误）", async () => {
    const { home, store, engine, provider, restore } = await setup()
    provider.callTool = { name: "web_search", arguments: { query: "q" } }
    const s = await store.createSession("default", "t")
    await store.setEnv(s.id, "default", { GEBAI_LLM_MODELS: WITHOUT_SEARCH })
    await engine.run(s.id, "default", "search something")
    const doc = await store.load(s.id)
    const toolMsgs = (doc?.messages ?? []).filter((m) => m.role === "tool").map((m) => String(m.content ?? ""))
    expect(toolMsgs.some((t) => t.includes("未知工具: web_search"))).toBe(true)
    // 没有产生任何「搜索失败/配置引导」之类的工具结果（未执行）
    expect(toolMsgs.some((t) => t.includes("search_url"))).toBe(false)
    restore()
    rmSync(home, { recursive: true, force: true })
  }, 60000)

  test("同一服务端、切换会话的模型配置：工具面随配置走（切回带搜索的配置即出现）", async () => {
    const { home, store, engine, provider, restore } = await setup()
    const plain = await store.createSession("default", "plain")
    await store.setEnv(plain.id, "default", { GEBAI_LLM_MODELS: WITHOUT_SEARCH })
    await engine.run(plain.id, "default", "hi")
    const searchy = await store.createSession("default", "searchy")
    await store.setEnv(searchy.id, "default", { GEBAI_LLM_MODELS: WITH_SEARCH })
    await engine.run(searchy.id, "default", "hi")
    expect(provider.seenTools[0]).not.toContain("web_search")
    expect(provider.seenTools[1]).toContain("web_search")
    restore()
    rmSync(home, { recursive: true, force: true })
  }, 60000)
})
