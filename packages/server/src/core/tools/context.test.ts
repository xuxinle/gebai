/** context 工具（模型主动控制自己的上下文）：参数校验 + 服务调用 + 「编辑后必须重建运行态」的实证。
 *
 * 最后一类是这里最要紧的：工具改了磁盘（chat.json）不等于改了这一轮的上下文——messages 是 run 开始时
 * 的切片。引擎不重建的话，下一轮模型调用仍会发着旧上下文，模型看到的现象是「我删了它还在」。
 * 这条链路只能在引擎级验证（工具单测证明不了）。
 */
import { describe, expect, test } from "bun:test"
import { mkdtempSync, rmSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import type { MessageLike } from "@gebai/sdk"
import type { ToolContext } from "../base/types"
import { contextTool } from "./context"
import type { ContextEditOp } from "../session/store"

/** 最小 ToolContext（只填 context 工具会用到的字段）。 */
function ctxWith(edit: (ops: ContextEditOp[]) => unknown): ToolContext & { edited: number } {
  const state = { edited: 0 }
  return {
    ...state,
    user: "alice",
    sessionId: "s1",
    workdir: "/tmp",
    home: "/tmp",
    env: {},
    sandboxed: false,
    projects: [],
    get edited() {
      return state.edited
    },
    contextEdit: {
      edit: async (ops: ContextEditOp[]) => {
        const r = (await edit(ops)) as { applied: string[]; changed: number; removed: number; total: number }
        return r
      },
      markEdited: () => {
        state.edited++
      },
    },
  } as never
}

const ok = (changed: number, removed = 0) => ({ applied: [`改动 ${changed}`], changed, removed, total: 10 - removed })

describe("context 工具：参数校验（坏参数不执行、如实报因）", () => {
  test("缺注入服务时明确说明（不假装成功）", async () => {
    const r = await contextTool.execute({ ops: [{ op: "delete", match: "x" }] }, { sessionId: "s1" } as never)
    expect(r.output).toContain("未注入上下文编辑服务")
  })

  test("ops 为空/单个对象/非法操作都给出可执行的说明", async () => {
    const ctx = ctxWith(() => ok(1))
    expect((await contextTool.execute({}, ctx)).output).toContain("没有要做的事")
    expect((await contextTool.execute({ ops: [] }, ctx)).output).toContain("没有要做的事")
    // 单个对象（不带数组）也接受——模型常这么写
    const single = await contextTool.execute({ ops: { op: "delete", match: "x" } }, ctx)
    expect(single.output).toContain("上下文已更新")
    // 未知 operation / 缺 match / 非法 scope
    expect((await contextTool.execute({ ops: [{ op: "purge", match: "x" }] }, ctx)).output).toContain("未知")
    expect((await contextTool.execute({ ops: [{ op: "delete" }] }, ctx)).output).toContain("缺定位")
    expect((await contextTool.execute({ ops: [{ op: "delete", match: "x", scope: "line" }] }, ctx)).output).toContain("scope 只能是")
  })

  test("操作数超过 100 才拒（上限抬高：鼓励一次写完，但不放任无界）", async () => {
    const ctx = ctxWith(() => ok(1))
    const ops = Array.from({ length: 101 }, () => ({ op: "delete", match: "x" }))
    expect((await contextTool.execute({ ops }, ctx)).output).toContain("最多 100 个操作")
  })

  test("定位失败（找不到/命中多处）转成可读原因，不是抛栈", async () => {
    const ctx = ctxWith(() => {
      throw new Error("「xyz」命中 3 处，未做任何修改")
    })
    const r = await contextTool.execute({ ops: [{ op: "delete", match: "xyz" }] }, ctx)
    expect(r.output).toContain("上下文编辑未执行")
    expect(r.output).toContain("命中 3 处")
  })
})

describe("context 工具：整理后立即派生（原会话不改）", () => {
  const withHandoff = () => {
    let gotInstructions: string | undefined
    let handoffs = 0
    const ctx = ctxWith(() => ok(2, 1))
    ;(ctx as unknown as { contextEdit: Record<string, unknown> }).contextEdit.handoff = async (instructions?: string) => {
      handoffs++
      gotInstructions = instructions
      return { sessionId: "new1", name: "长任务（续）", messages: 8, started: true, originalIntact: true }
    }
    return { ctx, got: () => gotInstructions, count: () => handoffs }
  }

  test("有改动：整理完自动派生新会话并继续执行，不再原地留着", async () => {
    const { ctx, got } = withHandoff()
    const r = await contextTool.execute({ ops: [{ op: "delete", match: "旧内容" }], instructions: "接着做第二步" }, ctx)
    expect(r.output).toContain("上下文已整理")
    expect(r.output).toContain("已派生新会话「长任务（续）」")
    expect(r.output).toContain("并继续执行")
    expect(r.output).toContain("原会话（s1）一字未改")
    expect(got()).toBe("接着做第二步")
    expect((r.data as { handoff?: unknown }).handoff).toBeDefined()
  })

  test("无实际改动就不派生（没有值得搬的东西）", async () => {
    const ctx = ctxWith(() => ok(0))
    const r = await contextTool.execute({ ops: [{ op: "delete", match: "不存在" }] }, ctx)
    expect(r.output).toContain("未派生新会话")
    expect((r.data as { handoff?: unknown }).handoff).toBeUndefined()
  })

  test("派生失败如实报出（副本已整理、但尚未接续）", async () => {
    const ctx = ctxWith(() => ok(2))
    ;(ctx as unknown as { contextEdit: Record<string, unknown> }).contextEdit.handoff = async () => {
      throw new Error("磁盘写入失败")
    }
    const r = await contextTool.execute({ ops: [{ op: "delete", match: "x" }] }, ctx)
    expect(r.output).toContain("派生新会话失败：磁盘写入失败")
    expect(r.output).toContain("尚未接续执行")
  })

  test("子会话运行（无派生能力）：就地生效，不派生", async () => {
    const ctx = ctxWith(() => ok(2))
    // ctxWith 默认不挂 handoff → 子会话运行形态
    const r = await contextTool.execute({ ops: [{ op: "delete", match: "x" }] }, ctx)
    expect(r.output).toContain("本次运行内的上下文已更新")
    expect((r.data as { handoff?: unknown }).handoff).toBeUndefined()
  })
})

/** 引擎级：编辑的是**上下文副本**，改完派生新会话接着跑，原会话一字不改。
 *  这也是「原会话不落改动」这条设计的实测：老会话的 chat.json 在交接后不应有任何变化。 */
describe("引擎级：整理 → 派生新会话（原会话留档）", () => {
  const setupEngine = async (home: string, script: (call: number) => unknown) => {
    const { AgentEngine } = await import("../engine/engine")
    const { SessionStore } = await import("../session/store")
    const { ToolRegistry } = await import("../base/registry")
    const { createGlobalTools } = await import("../tools")
    const { Sandbox } = await import("../security/sandbox")
    const { EnvManager } = await import("../session/env")
    const { EventBus } = await import("../base/event-bus")
    const { SubAgentManager } = await import("../agents/subagents")
    const { loadConfig } = await import("../base/config")
    const config = loadConfig({ gebaiHome: home, auth: "local", sandbox: "off", preloadSubAgents: [], binaryMode: false })
    for (const k of Object.keys(process.env)) if (k.startsWith("GEBAI_LLM_")) delete process.env[k]
    const store = new SessionStore({ home })
    const registry = new ToolRegistry({})
    for (const tool of Object.values(createGlobalTools({ GEBAI_CONTEXT_TOOL: "on" }))) registry.register(tool)
    const sandbox = new Sandbox({ home, enabled: false })
    const env = new EnvManager(store)
    const events = new EventBus()
    const subAgents = new SubAgentManager({ registry, preloadOverride: [] })
    await subAgents.discover()
    const seen: MessageLike[][] = []
    let calls = 0
    const provider = {
      id: "fake",
      capabilities: () => ({ streaming: false, toolCalling: true, multimodal: false, maxContextTokens: 10000 }),
      async *chat(msgs: MessageLike[]) {
        calls++
        seen.push(JSON.parse(JSON.stringify(msgs)) as MessageLike[])
        for (const piece of script(calls) as Array<Record<string, unknown>>) {
          if (piece) yield piece as never
        }
      },
    }
    const engine = new AgentEngine({ provider, registry, store, env, sandbox, events, config, subAgents, retryBackoffMs: 5, authMode: "local" } as never)
    return { engine, store, seen, calls: () => calls }
  }
  const toolCall = (name: string, args: Record<string, unknown>) => ({ type: "tool_call", toolCall: { id: `tc-${Math.random().toString(36).slice(2)}`, name, arguments: args } })
  const DONE = [{ type: "text", text: "done" }, { type: "done" }]

  test("原会话一字不改：编辑只作用于派生出去的新会话", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-ctx-engine-"))
    const saved = process.env.GEBAI_APPROVAL_SKIP
    process.env.GEBAI_APPROVAL_SKIP = ""
    try {
      const { engine, store } = await setupEngine(home, (call) =>
        call === 1 ? [toolCall("context", { ops: [{ op: "delete", match: "待删除的中间结论" }] }), { type: "done" }] : DONE,
      )
      const session = await store.createSession("default", "原会话")
      await store.appendMessage(session.id, { id: "u1", role: "user", content: "开始任务", createdAt: 1 } as never, "default")
      await store.appendMessage(session.id, { id: "a1", role: "assistant", content: "待删除的中间结论", createdAt: 2 } as never, "default")

      await engine.run(session.id, "default", "继续")

      // 原会话：内容与标题前缀（标题加标记、消息不变）
      const src = (await store.load(session.id, "default"))!
      expect(src.messages.some((m) => m.content === "待删除的中间结论")).toBe(true)
      expect(src.name.startsWith("【已交接】")).toBe(true)

      // 新会话：继承了上下文但已删掉那段
      const infos = await store.listSessionInfos("default")
      const fresh = infos.find((s) => s.id !== session.id)!
      const freshData = (await store.load(fresh.id, "default"))!
      expect(freshData.messages.some((m) => String(m.content).includes("待删除的中间结论"))).toBe(false)
    } finally {
      if (saved === undefined) delete process.env.GEBAI_APPROVAL_SKIP
      else process.env.GEBAI_APPROVAL_SKIP = saved
      rmSync(home, { recursive: true, force: true })
    }
  }, 60000)

  test("跨消息匹配同样只在副本上生效（原会话完整保留）", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-ctx-engine2-"))
    const saved = process.env.GEBAI_APPROVAL_SKIP
    process.env.GEBAI_APPROVAL_SKIP = ""
    try {
      const { engine, store } = await setupEngine(home, (call) =>
        call === 1 ? [toolCall("context", { ops: [{ op: "delete", match: "旧上半\n旧下半" }] }), { type: "done" }] : DONE,
      )
      const session = await store.createSession("default", "t")
      await store.appendMessage(session.id, { id: "u1", role: "user", content: "前文 旧上半", createdAt: 1 } as never, "default")
      await store.appendMessage(session.id, { id: "a1", role: "assistant", content: "旧下半 后文", createdAt: 2 } as never, "default")

      await engine.run(session.id, "default", "继续")

      const src = (await store.load(session.id, "default"))!
      expect(src.messages[0].content).toBe("前文 旧上半")
      expect(src.messages[1].content).toBe("旧下半 后文")
      const infos = await store.listSessionInfos("default")
      const fresh = infos.find((s) => s.id !== session.id)!
      const fd = (await store.load(fresh.id, "default"))!
      expect(fd.messages.some((m) => String(m.content).includes("旧上半"))).toBe(false)
      expect(fd.messages.some((m) => String(m.content).includes("后文"))).toBe(true)
    } finally {
      if (saved === undefined) delete process.env.GEBAI_APPROVAL_SKIP
      else process.env.GEBAI_APPROVAL_SKIP = saved
      rmSync(home, { recursive: true, force: true })
    }
  }, 60000)

  test("代代新生：派生会话里 context 工具仍可用，且能再派生出下一代", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-ctx-gen-"))
    const saved = process.env.GEBAI_APPROVAL_SKIP
    process.env.GEBAI_APPROVAL_SKIP = ""
    try {
      // 假模型每轮整理不同的片段（参数必须不同：引擎的重复检测会拦下「参数完全相同且其间无其他调用」的
      // 连续调用，那与代代新生无关，只是测试自己撞了护栏）
      const { engine, store } = await setupEngine(home, () => [])
      const providerRef = (engine as unknown as { opts: { provider: Record<string, unknown> } }).opts.provider
      const FRAGMENTS = ["废料甲", "废料乙", "废料丙", "废料丁", "废料戊", "废料己"]
      let contextToolSeenInFreshGen = false
      let runs = 0
      providerRef.chat = async function* (_msgs: MessageLike[], opts?: { tools?: Array<{ name: string }> }) {
        runs++
        const names = (opts?.tools ?? []).map((t) => t.name)
        if (runs > 1 && names.includes("context")) contextToolSeenInFreshGen = true
        if (runs > FRAGMENTS.length) {
          yield { type: "text", text: "done" } as never
          yield { type: "done" } as never
          return
        }
        yield toolCall("context", { ops: [{ op: "delete", match: FRAGMENTS[runs - 1] }], instructions: "继续" }) as never
        yield { type: "done" } as never
      }
      const session = await store.createSession("default", "第0代")
      await store.appendMessage(session.id, { id: "u1", role: "user", content: `开始 ${FRAGMENTS.join(" ")}`, createdAt: 1 } as never, "default")

      await engine.run(session.id, "default", "开始")
      const deadline = Date.now() + 20000
      let infos = await store.listSessionInfos("default")
      // 等派生链**跑完**（假模 6 个片段用完后下一轮返回 done）：只看长度 >=3 就断言是竞态的——
      // 那时交接还在进行（新一代已建、上一代尚未改名 【已交接】），窗口内必然撞上断言失败。
      // 该窗口与存储快慢有关：快读取（并发 listSessionInfos）更容易逮到它。
      while (Date.now() < deadline && (runs <= FRAGMENTS.length || infos.length < 3)) {
        await new Promise((r) => setTimeout(r, 50))
        infos = await store.listSessionInfos("default")
      }
      // 代代新生：至少繁衍出两代
      expect(infos.length).toBeGreaterThanOrEqual(3)
      // 派生会话照样拿得到 context 工具（链能继续靠它）
      expect(contextToolSeenInFreshGen).toBe(true)
      // 被交出去的每一代都带标记，正在跑的那一代不带
      expect(infos.filter((s) => s.name.startsWith("【已交接】")).length).toBe(infos.length - 1)
    } finally {
      if (saved === undefined) delete process.env.GEBAI_APPROVAL_SKIP
      else process.env.GEBAI_APPROVAL_SKIP = saved
      rmSync(home, { recursive: true, force: true })
    }
  }, 60000)
})

/** 引擎级：交接后的**审批姿态**必须跟着走（实测缺陷回归防线）。
 *
 * 缺陷形态：UI 的免审开关走会话 env `GEBAI_APPROVAL_SKIP`（不是请求级 autoApprove），
 * 而交接时只按 `approvalPolicy === "auto"` 推导 → 派生会话退回需审批姿态，用户看到的是
 * 「新会话里工具执行不再自动审批」。两个层面都要对：
 *   ① 本代自动接管时就免审（本次 run 的姿态）
 *   ② 用户之后在新会话里继续对话仍免审（会话 env 也要带上）
 */
describe("引擎级：交接继承免审姿态", () => {
  const setupApproval = async (home: string, source: "env" | "autoApprove") => {
    const { AgentEngine } = await import("../engine/engine")
    const { SessionStore } = await import("../session/store")
    const { ToolRegistry } = await import("../base/registry")
    const { createGlobalTools } = await import("../tools")
    const { Sandbox } = await import("../security/sandbox")
    const { EnvManager } = await import("../session/env")
    const { EventBus } = await import("../base/event-bus")
    const { SubAgentManager } = await import("../agents/subagents")
    const { loadConfig } = await import("../base/config")
    const config = loadConfig({ gebaiHome: home, auth: "local", sandbox: "off", preloadSubAgents: [], binaryMode: false })
    for (const k of Object.keys(process.env)) if (k.startsWith("GEBAI_LLM_")) delete process.env[k]
    const store = new SessionStore({ home })
    const registry = new ToolRegistry({})
    for (const tool of Object.values(createGlobalTools({ GEBAI_CONTEXT_TOOL: "on" }))) registry.register(tool)
    const sandbox = new Sandbox({ home, enabled: false })
    const env = new EnvManager(store)
    const events = new EventBus()
    const subAgents = new SubAgentManager({ registry, preloadOverride: [] })
    await subAgents.discover()
    let runs = 0
    const provider: Record<string, unknown> = {
      id: "fake",
      capabilities: () => ({ streaming: false, toolCalling: true, multimodal: false, maxContextTokens: 10000 }),
      async *chat(msgs: Array<{ role?: string; content?: unknown; toolCalls?: Array<{ name?: string }> }>) {
        runs++
        // 按**内容**判所处阶段（不能按全局调用次数：原会话与派生会话共用计数器，会错位）
        const joined = JSON.stringify(msgs)
        const inFresh = joined.includes("继续") // 开工指令只出现在派生会话里
        const usedContext = msgs.some((m) => m.role === "assistant" && (m.toolCalls ?? []).some((t) => t.name === "context"))
        const usedWrite = msgs.some((m) => m.role === "assistant" && (m.toolCalls ?? []).some((t) => t.name === "write"))
        if (!inFresh && !usedContext) {
          // 原会话：整理 + （自动）派生
          yield { type: "tool_call", toolCall: { id: "tc1", name: "context", arguments: { ops: [{ op: "delete", match: "废料甲" }], instructions: "继续" } } }
          yield { type: "done" }
          return
        }
        if (inFresh && !usedWrite) {
          // 派生会话：调一个**需审批**的工具（write），验证姿态
          yield { type: "tool_call", toolCall: { id: "tc2", name: "write", arguments: { path: "probe.txt", content: "hi" } } }
          yield { type: "done" }
          return
        }
        yield { type: "text", text: "done" }
        yield { type: "done" }
      },
    }
    const engine = new AgentEngine({ provider, registry, store, env, sandbox, events, config, subAgents, retryBackoffMs: 5, authMode: "local" } as never)
    const session = await store.createSession("default", "带免审的长任务")
    await store.appendMessage(session.id, { id: "u1", role: "user", content: "开始 废料甲", createdAt: 1 } as never, "default")
    if (source === "env") await store.setEnv(session.id, "default", { GEBAI_APPROVAL_SKIP: "true" })
    return { engine, store, session, source }
  }

  test("免审来自会话 env（UI 开关）：派生的新会话也免审", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-handoff-appr-"))
    const saved = process.env.GEBAI_APPROVAL_SKIP
    process.env.GEBAI_APPROVAL_SKIP = ""
    try {
      const { engine, store, session } = await setupApproval(home, "env")
      await engine.run(session.id, "default", "开始", { envOverride: { GEBAI_APPROVAL_SKIP: "true" } })
      // 新会话（自动接管）写文件成功 → 说明免审生效
      const deadline = Date.now() + 15000
      let freshEnv: Record<string, string> | undefined
      let freshId: string | undefined
      while (Date.now() < deadline && !freshId) {
        const infos = await store.listSessionInfos("default")
        const hit = infos.find((s) => s.id !== session.id)
        if (hit) {
          freshId = hit.id
          const doc = await store.load(hit.id, "default")
          if ((doc?.messages ?? []).some((m) => m.role === "tool" && m.name === "write")) break
        }
        await new Promise((r) => setTimeout(r, 120))
      }
      expect(freshId).toBeDefined()
      // ① 本代免审：write 没有被拒
      const fresh = (await store.load(freshId!, "default"))!
      const writeResult = fresh.messages.find((m) => m.name === "write")
      expect(writeResult).toBeDefined()
      expect(String(writeResult!.content)).not.toContain("需要审批")
      // ② 会话 env 也带上（用户之后继续对话仍免审）
      freshEnv = await store.getEnv(freshId!, "default")
      expect(freshEnv.GEBAI_APPROVAL_SKIP).toBe("true")
    } finally {
      if (saved === undefined) delete process.env.GEBAI_APPROVAL_SKIP
      else process.env.GEBAI_APPROVAL_SKIP = saved
      rmSync(home, { recursive: true, force: true })
    }
  }, 60000)

  test("原会话本就无免审：派生会话也不臆造免审", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-handoff-noappr-"))
    const saved = process.env.GEBAI_APPROVAL_SKIP
    process.env.GEBAI_APPROVAL_SKIP = ""
    try {
      const { engine, store, session } = await setupApproval(home, "autoApprove")
      // 不传 env、不传 autoApprove：本地模式默认姿态（本地无交互自动通过也算免审），
      // 这里只验证「不会因为交接而凭空多写一个 GEBAI_APPROVAL_SKIP」
      await engine.run(session.id, "default", "开始")
      const deadline = Date.now() + 15000
      let freshId: string | undefined
      while (Date.now() < deadline && !freshId) {
        const infos = await store.listSessionInfos("default")
        freshId = infos.find((s) => s.id !== session.id)?.id
        if (!freshId) await new Promise((r) => setTimeout(r, 120))
      }
      if (freshId) {
        const freshEnv = await store.getEnv(freshId, "default")
        // 原会话 env 里没有该键 → 新会话也不该被写上（姿态继承而非无条件放宽）
        const srcEnv = await store.getEnv(session.id, "default")
        expect(freshEnv.GEBAI_APPROVAL_SKIP).toBe(srcEnv.GEBAI_APPROVAL_SKIP)
      }
    } finally {
      if (saved === undefined) delete process.env.GEBAI_APPROVAL_SKIP
      else process.env.GEBAI_APPROVAL_SKIP = saved
      rmSync(home, { recursive: true, force: true })
    }
  }, 60000)

  test("服务模式 + 免审仅来自会话 env：派生会话里需审批工具（sh）不被卡审批", async () => {
    // 这条是缺陷的精确复现条件，也是唯一的辨别配置：
    //  · 本地模式无交互会自动免审 → 测不出差别
    //  · 请求级 autoApprove 会被旧实现认到 → 测不出差别
    //  · 服务模式下需审批工具会**真的卡在审批等待**，旧实现（按 approvalPolicy==="auto" 推导）在此必失败
    const home = mkdtempSync(join(tmpdir(), "gebai-handoff-server-"))
    const saved = process.env.GEBAI_APPROVAL_SKIP
    process.env.GEBAI_APPROVAL_SKIP = ""
    try {
      const { AgentEngine } = await import("../engine/engine")
      const { SessionStore } = await import("../session/store")
      const { ToolRegistry } = await import("../base/registry")
      const { createGlobalTools } = await import("../tools")
      const { Sandbox } = await import("../security/sandbox")
      const { EnvManager } = await import("../session/env")
      const { EventBus } = await import("../base/event-bus")
      const { SubAgentManager } = await import("../agents/subagents")
      const { loadConfig } = await import("../base/config")
      const config = loadConfig({ gebaiHome: home, auth: "server", sandbox: "on", preloadSubAgents: [], binaryMode: false })
      for (const k of Object.keys(process.env)) if (k.startsWith("GEBAI_LLM_")) delete process.env[k]
      const store = new SessionStore({ home })
      const registry = new ToolRegistry({})
      for (const tool of Object.values(createGlobalTools({ GEBAI_CONTEXT_TOOL: "on" }))) registry.register(tool)
      const sandbox = new Sandbox({ home, enabled: true })
      const env = new EnvManager(store)
      const events = new EventBus()
      const subAgents = new SubAgentManager({ registry, preloadOverride: [] })
      await subAgents.discover()
      const provider = {
        id: "fake",
        capabilities: () => ({ streaming: false, toolCalling: true, multimodal: false, maxContextTokens: 10000 }),
        async *chat(msgs: MessageLike[]) {
          const arr = msgs as unknown as Array<{ role?: string; content?: unknown; toolCalls?: Array<{ name: string }> }>
          const usedCtx = arr.some((m) => m.toolCalls?.some((t) => t.name === "context"))
          const usedSh = arr.some((m) => m.toolCalls?.some((t) => t.name === "sh"))
          const inFresh = arr.some((m) => m.role === "user" && String(m.content ?? "").includes("交接续跑"))
          if (!inFresh && !usedCtx) {
            yield { type: "tool_call", toolCall: { id: "tc-ctx", name: "context", arguments: { ops: [{ op: "delete", match: "废料" }], instructions: "交接续跑：继续执行" } } }
            yield { type: "done" }
            return
          }
          if (inFresh && !usedSh) {
            // 需审批工具，**不传 approval:false**（否则测的是按次免审，不是会话姿态）
            yield { type: "tool_call", toolCall: { id: "tc-sh", name: "sh", arguments: { command: "echo handed-off" } } }
            yield { type: "done" }
            return
          }
          yield { type: "text", text: "done" }
          yield { type: "done" }
        },
      }
      const engine = new AgentEngine({ provider, registry, store, env, sandbox, events, config, subAgents, retryBackoffMs: 5, authMode: "server" } as never)
      const src = await store.createSession("u1", "服务模式长任务")
      await store.setEnv(src.id, "u1", { GEBAI_APPROVAL_SKIP: "true" }) // UI 开关的真实形态
      await store.appendMessage(src.id, { id: "u1m", role: "user", content: "开始 废料", createdAt: 1 } as never, "u1")
      await engine.run(src.id, "u1", "开始")

      const deadline = Date.now() + 20000
      let freshId: string | undefined
      let shResult: string | undefined
      while (Date.now() < deadline) {
        const infos = await store.listSessionInfos("u1")
        const hit = infos.find((s) => s.id !== src.id)
        if (hit) {
          freshId = hit.id
          const doc = await store.load(hit.id, "u1")
          const sh = (doc?.messages ?? []).find((m) => m.name === "sh")
          if (sh) {
            shResult = String(sh.content)
            break
          }
        }
        await new Promise((r) => setTimeout(r, 200))
      }
      expect(freshId).toBeDefined()
      // 关键：有结果 = 没卡在审批等待（旧实现在此超时无结果）
      expect(shResult).toBeDefined()
      expect(shResult).not.toContain("需要审批")
      expect(shResult).toContain("handed-off")
      // 会话 env 一并继承：用户之后在该会话继续对话仍免审
      expect((await store.getEnv(freshId!, "u1")).GEBAI_APPROVAL_SKIP).toBe("true")
    } finally {
      if (saved === undefined) delete process.env.GEBAI_APPROVAL_SKIP
      else process.env.GEBAI_APPROVAL_SKIP = saved
      rmSync(home, { recursive: true, force: true })
    }
  }, 60000)
})

/** 交接后原会话必须收敛：否则新一代与老一代并发写同一批文件（实测：同一文件被两边交替改写）。
 *  两道防线：① 交接成功的工具结果带 endsTask（引擎据此结束本轮）；② 已交接的会话再调 handoff 被拒。 */
describe("交接后原会话收敛", () => {
  test("交接成功的工具结果带 endsTask（引擎据此终止本轮任务）", async () => {
    const ctx = ctxWith(() => ok(2))
    ;(ctx as unknown as { contextEdit: Record<string, unknown> }).contextEdit.handoff = async () => ({
      sessionId: "new1",
      name: "续",
      messages: 5,
      started: true,
      originalIntact: true,
    })
    const r = await contextTool.execute({ ops: [{ op: "delete", match: "x" }] }, ctx)
    expect((r as { endsTask?: boolean }).endsTask).toBe(true)
  })

  test("交接未能启动执行时不终止（本会话还要继续干活）", async () => {
    const ctx = ctxWith(() => ok(2))
    ;(ctx as unknown as { contextEdit: Record<string, unknown> }).contextEdit.handoff = async () => ({
      sessionId: "new1",
      name: "续",
      messages: 5,
      started: false, // 新会话没跑起来：原会话若就此收尾，任务就断了
      originalIntact: true,
    })
    const r = await contextTool.execute({ ops: [{ op: "delete", match: "x" }] }, ctx)
    expect((r as { endsTask?: boolean }).endsTask).toBeUndefined()
  })
})


/** 防重复交接（纵深防御）：本会话已被交接出去时拒绝再派一代。
 *  这是「上一代没收敛住」时的最后一道闸——否则会派出第二个后继，多个会话并发写同一批文件
 *  （实测现象：同一文件被两边交替改写、互相覆盖）。 */
describe("防重复交接", () => {
  test("已交接的会话再派一代被拒，只留一个后继", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-nodouble-"))
    const saved = process.env.GEBAI_APPROVAL_SKIP
    const savedCtx = process.env.GEBAI_CONTEXT_TOOL
    process.env.GEBAI_APPROVAL_SKIP = ""
    process.env.GEBAI_CONTEXT_TOOL = "on" // context 工具默认不注册，本用例需显式开启
    try {
      const { AgentEngine } = await import("../engine/engine")
      const { SessionStore } = await import("../session/store")
      const { ToolRegistry } = await import("../base/registry")
      const { createGlobalTools } = await import("../tools")
      const { Sandbox } = await import("../security/sandbox")
      const { EnvManager } = await import("../session/env")
      const { EventBus } = await import("../base/event-bus")
      const { SubAgentManager } = await import("../agents/subagents")
      const { loadConfig } = await import("../base/config")
      const config = loadConfig({ gebaiHome: home, auth: "local", sandbox: "off", preloadSubAgents: [], binaryMode: false })
      for (const k of Object.keys(process.env)) if (k.startsWith("GEBAI_LLM_")) delete process.env[k]
      const store = new SessionStore({ home })
      const registry = new ToolRegistry({})
      for (const tool of Object.values(createGlobalTools())) registry.register(tool)
      const sandbox = new Sandbox({ home, enabled: false })
      const env = new EnvManager(store)
      const events = new EventBus()
      const subAgents = new SubAgentManager({ registry, preloadOverride: [] })
      await subAgents.discover()
      let calls = 0
      const provider = {
        id: "fake",
        capabilities: () => ({ streaming: false, toolCalling: true, multimodal: false, maxContextTokens: 10000 }),
        async *chat() {
          calls++
          if (calls === 1) {
            yield { type: "tool_call", toolCall: { id: "tc-x", name: "context", arguments: { ops: [{ op: "delete", match: "废料" }], instructions: "接着做" } } }
            yield { type: "done" }
            return
          }
          yield { type: "text", text: "done" }
          yield { type: "done" }
        },
      }
      const engine = new AgentEngine({ provider, registry, store, env, sandbox, events, config, subAgents, retryBackoffMs: 5, authMode: "local" } as never)
      // 标题已带交接标记 = 这一代已经交出去过
      const s = await store.createSession("default", "【已交接】已经交出去的那一代")
      await store.appendMessage(s.id, { id: "m1", role: "user", content: "开始 废料", createdAt: 1 } as never, "default")
      await engine.run(s.id, "default", "开始")

      const infos = await store.listSessionInfos("default")
      expect(infos.filter((x) => x.id !== s.id)).toHaveLength(0) // 没有派出第二个后继
      const res = (await store.load(s.id, "default"))!.messages.filter((m) => m.name === "context").map((m) => String(m.content)).join("\n")
      expect(res).toContain("已完成交接")
    } finally {
      if (saved === undefined) delete process.env.GEBAI_APPROVAL_SKIP
      else process.env.GEBAI_APPROVAL_SKIP = saved
      if (savedCtx === undefined) delete process.env.GEBAI_CONTEXT_TOOL
      else process.env.GEBAI_CONTEXT_TOOL = savedCtx
      rmSync(home, { recursive: true, force: true })
    }
  }, 60000)
})
