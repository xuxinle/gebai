/**
 * 服务级端到端验证：`context` 工具（整理上下文 → 自动派生新会话续跑）——**真实歌白服务进程**
 * （REST/WS/会话落盘/工具注册表全接线）+ 脚本化假模型，走真实 HTTP/WS 链路。
 *
 * 覆盖（每条都是「只改内存副本、原会话一字不改」这个设计的可观测面）：
 *   ① 原会话：消息内容完整保留（被删的那段还在）、标题加【已交接】前缀、此后不再追加消息
 *   ② 新会话：继承编辑后的上下文（被删内容已不在）、带开工指令（engineNote=context）
 *   ③ 跨消息边界匹配在真实链路生效
 *   ④ 代代新生：派生会话里 context 工具仍在工具表里，且能再派生出下一代
 *   ⑤ 无实际改动时不派生（不制造空会话）
 *   ⑥ 一次到位：同批多操作全部生效，且失败时整批一字不改
 *
 * 用法：bun run --cwd packages/server scripts/e2e-context.ts
 * 自带假模型与临时 GEBAI_HOME（不污染真实数据），结束自动清理；服务日志在系统临时目录。
 */
import { existsSync, mkdtempSync, rmSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import { GebaiClient } from "../../sdk/src/client"

const FAKE_PORT = Number(process.env.E2E_FAKE_PORT || 9821)
const PORT = Number(process.env.E2E_PORT || 3997)
const REPO = join(import.meta.dir, "../../..")
const HOME = mkdtempSync(join(tmpdir(), "gebai-e2e-context-"))

let passed = 0
const failures: string[] = []
function check(name: string, cond: boolean, detail = ""): void {
  if (cond) {
    passed++
    console.log(`  ✓ ${name}`)
  } else {
    failures.push(name)
    console.log(`  ✗ ${name}${detail ? ` —— ${detail}` : ""}`)
  }
}
const section = (title: string): void => console.log(`\n=== ${title} ===`)

/* ---------- 脚本化假模型 ---------- */

type RawMsg = { role?: string; content?: unknown; net?: unknown; toolCalls?: Array<{ name?: string }> }
type ToolCall = { id: string; name: string; args: Record<string, unknown> }
type Step = { text?: string; toolCall?: ToolCall }

interface Seen {
  joined: string
  toolNames: string[]
  sys: string
  msgCount: number
}
const seen: Seen[] = []

/**
 * 分流状态：**每代只整理一次**。
 *
 * 不能用「上下文里有没有 context 调用」判定——派生会话会完整继承前几代的调用记录，那个判断在本代
 * 第一条请求上就为真，链会在第一代之后停死（单测里踩过同一个坑）。这里用「本次运行的开工指令里
 * 带没带代号」+ 进程内计数判定：假模型是脚本回放器，按场景阶段推进即可。
 */
const allText = (msgs: RawMsg[]): string => msgs.map((m) => String(m.content ?? "")).join("\n")

let phase = 0
let currentScene = ""
/** 进入新场景时归零，随后自增：首个请求 phase=1。 */
const advance = (scene: string): number => {
  if (currentScene !== scene) {
    currentScene = scene
    phase = 0
  }
  return ++phase
}

/** 场景分流：由首条用户消息里的场景代号决定这一代做什么；phase 记本场景已发生的调用数。 */
function decide(msgs: RawMsg[]): Step {
  const text = allText(msgs)
  const scene =
    text.includes("C1 ") ? "C1"
    : text.includes("CROSS") ? "C2"
    : text.includes("BATCH") ? "C3"
    : text.includes("ATOMIC") ? "C4"
    : text.includes("NOOP") ? "C5"
    : text.includes("GEN") ? "C6"
    : "?"
  const first = advance(scene) === 1

  if (scene === "C1") {
    // 第一代：整理掉「废料一」并派生；后代（拿到开工指令后）直接收尾
    if (text.includes("废料一 之后")) return { text: "本代收尾。" }
    if (first) {
      return { toolCall: { id: "c-c1", name: "context", args: { ops: [{ op: "delete", match: "废料一" }], instructions: "继续处理 废料一 之后的部分" } } }
    }
    return { text: "本代收尾。" }
  }
  if (scene === "C2") {
    // 需要两条消息拼成「旧上半\n旧下半」的跨消息连续文本：
    //   第 1 轮 → 模型回复「旧下半」（形成 assistant 消息）
    //   第 2 轮 → 跨这两条消息匹配并删除，然后派生
    if (text.includes("跨消息已删")) return { text: "本代收尾。" }
    if (first) return { text: "旧下半 这段先记下。" }
    if (phase === 2) return { toolCall: { id: "c-cross", name: "context", args: { ops: [{ op: "delete", match: "旧上半\n旧下半" }], instructions: "跨消息已删，继续" } } }
    return { text: "本代收尾。" }
  }
  if (scene === "C3") {
    if (text.includes("同批三处已改")) return { text: "本代收尾。" }
    if (first) {
      return {
        toolCall: {
          id: "c-batch",
          name: "context",
          args: {
            ops: [
              { op: "delete", match: "片段甲 " },
              { op: "replace", match: "片段乙", with: "乙已改" },
              { op: "delete", match: "整条作废", scope: "message" },
            ],
            instructions: "同批三处已改，继续",
          },
        },
      }
    }
    return { text: "本代收尾。" }
  }
  if (scene === "C4") {
    if (first) {
      return {
        toolCall: {
          id: "c-atomic",
          name: "context",
          args: { ops: [{ op: "delete", match: "应保留原样" }, { op: "delete", match: "根本不存在的文本XYZ" }] },
        },
      }
    }
    return { text: "本代收尾。" }
  }
  if (scene === "C5") {
    // 用「替换成完全相同的文本」表达无改动：定位成功但内容不变 → 不该派生空会话
    if (first) return { toolCall: { id: "c-noop", name: "context", args: { ops: [{ op: "replace", match: "保留不变", with: "保留不变" }] } } }
    return { text: "本代收尾。" }
  }
  if (scene === "C6") {
    // 代代新生：每一代整理一段不同的废料并派生下一代。
    // 世代进度按**本条对话里已有的开工指令条数**推进——phase 是进程级计数，跨代会一直增长，
    // 拿它判「本代第一次调用」会在第二代就判假（链直接停死）。
    const gens = ["废料一", "废料二", "废料三", "废料四", "废料五", "废料六"]
    const done = (text.match(/继续处理 废料/g) ?? []).length
    // 「本代还没整理过」= 末条消息是 user（开工指令/首条输入）；整理过一次后末条变成 tool 结果 → 收尾
    const last = msgs[msgs.length - 1]
    const notYet = last?.role === "user"
    if (!notYet) return { text: "本代收尾。" }
    if (done >= 4) return { text: "本代收尾。" }
    const target = gens[done]
    return { toolCall: { id: `c-gen-${done}`, name: "context", args: { ops: [{ op: "delete", match: target }], instructions: `继续处理 ${target} 之后的部分` } } }
  }
  return { text: "默认收尾。" }
}

const fakeServer = Bun.serve({
  port: FAKE_PORT,
  async fetch(req) {
    if (!new URL(req.url).pathname.endsWith("/chat/completions")) return new Response("not found", { status: 404 })
    const body = (await req.json()) as { messages?: RawMsg[]; tools?: Array<{ name?: string; function?: { name?: string } }> }
    const msgs = body.messages ?? []
    const toolNames = (body.tools ?? []).map((t) => t.function?.name ?? t.name ?? "")
    const step = decide(msgs)
    seen.push({ joined: JSON.stringify(msgs), toolNames, sys: String(msgs[0]?.content ?? ""), msgCount: msgs.length })
    const chunks: string[] = []
    if (step.text) for (const piece of step.text.match(/[\s\S]{1,12}/g) ?? []) chunks.push(JSON.stringify({ choices: [{ delta: { content: piece } }] }))
    if (step.toolCall) {
      chunks.push(JSON.stringify({ choices: [{ delta: { tool_calls: [{ index: 0, id: step.toolCall.id, type: "function", function: { name: step.toolCall.name, arguments: "" } }] } }] }))
      chunks.push(JSON.stringify({ choices: [{ delta: { tool_calls: [{ index: 0, function: { arguments: JSON.stringify(step.toolCall.args) } }] } }] }))
      chunks.push(JSON.stringify({ choices: [{ delta: {}, finish_reason: "tool_calls" }] }))
    } else {
      chunks.push(JSON.stringify({ choices: [{ delta: {}, finish_reason: "stop" }] }))
    }
    chunks.push(JSON.stringify({ choices: [], usage: { prompt_tokens: 120, completion_tokens: 30, total_tokens: 150 } }))
    return new Response(chunks.map((c) => `data: ${c}\n\n`).join("") + "data: [DONE]\n\n", { status: 200, headers: { "Content-Type": "text/event-stream" } })
  },
})
console.log(`[e2e] fake-llm on ${FAKE_PORT}, gebai home=${HOME}`)

/* ---------- 启动真实歌白服务 ---------- */

const logFile = join(tmpdir(), "gebai-e2e-context-service.log")
const service = Bun.spawn(["bun", "--preload", "./scripts/build-env-embed.ts", "./src/index.ts"], {
  cwd: join(REPO, "packages/server"),
  env: {
    ...process.env,
    GEBAI_HOME: HOME,
    GEBAI_PORT: String(PORT),
    GEBAI_AUTH: "local",
    GEBAI_SANDBOX: "off",
    GEBAI_TASKS_ENABLED: "false",
    GEBAI_LLM_API_BASE: `http://127.0.0.1:${FAKE_PORT}/v1`,
    GEBAI_LLM_API_KEY: "test",
    GEBAI_LLM_MODEL: "fake-e2e",
    GEBAI_LLM_MAX_CONTEXT: "512000",
    // 模型清单必须一并覆盖：项目根 .env 若配了 GEBAI_LLM_MODELS（多模型清单），它会优先于
    // GEBAI_LLM_API_BASE 等单模型变量——不覆盖就连到真实网关，假模型永远收不到请求
    GEBAI_LLM_MODELS: JSON.stringify([{ name: "fake-e2e", model: "fake-e2e", url: `http://127.0.0.1:${FAKE_PORT}/v1`, api_key: "test", max_context: 512000 }]),
    GEBAI_LOG_LEVEL: "warn",
  },
  stdout: Bun.file(logFile),
  stderr: Bun.file(logFile),
})

const base = `http://127.0.0.1:${PORT}`
async function waitReady(timeoutMs = 60000): Promise<void> {
  const deadline = Date.now() + timeoutMs
  for (;;) {
    try {
      const res = await fetch(`${base}/api/v1/sub-agents`)
      if (res.ok) return
    } catch {
      /* 未就绪 */
    }
    if (Date.now() > deadline) throw new Error(`服务未在 ${timeoutMs}ms 内就绪（日志 ${logFile}）`)
    await new Promise((r) => setTimeout(r, 300))
  }
}

const cleanup = (): void => {
  try {
    service.kill()
  } catch {
    /* 已退出 */
  }
  fakeServer.stop(true)
  rmSync(HOME, { recursive: true, force: true })
}

interface StoredMsg {
  role?: string
  content?: unknown
  name?: string
  engineNote?: string
  loadedAgent?: string
}
interface StoredDoc {
  name?: string
  messages?: StoredMsg[]
}

try {
  section("启动服务")
  await waitReady()
  const client = new GebaiClient({ baseUrl: base })
  await client.connect()
  const users = await Array.fromAsync(new Bun.Glob("users/*").scan({ cwd: HOME, onlyFiles: false }))
  const user = (users[0] ?? "users/admin").replace(/\\/g, "/").split("/")[1] ?? "admin"
  console.log(`  服务就绪 ${base}（用户 ${user}）`)

  const sessionFile = (sid: string): string => join(HOME, "users", user, "sessions", sid.slice(0, 2), sid.slice(2, 4), sid, "chat.json")
  const loadDoc = async (sid: string): Promise<StoredDoc> => (await Bun.file(sessionFile(sid)).json().catch(() => ({}))) as StoredDoc
  // 会话清单直接扫盘（不依赖 WS 列表接口的排序/缓存——派生会话在后台建立，列表接口可能还没反映）
  const allSessions = async (): Promise<Array<{ id: string; name?: string }>> => {
    const root = join(HOME, "users", user, "sessions")
    const out: Array<{ id: string; name?: string }> = []
    if (!existsSync(root)) return out
    // 目录层级：<s0>/<s1>/<sessionId>/chat.json
    for await (const f of new Bun.Glob("*/*/*/chat.json").scan({ cwd: root })) {
      const parts = f.split("/")
      const id = parts[2]
      if (!/^[0-9a-f]{8,64}$/.test(id)) continue
      const doc = (await Bun.file(join(root, f)).json().catch(() => ({}))) as { name?: string }
      out.push({ id, name: doc.name })
    }
    return out
  }

  const run = async (prompt: string): Promise<{ sid: string; chunks: Array<Record<string, unknown>> }> => {
    const created = (await client.request("session.create", { title: `e2e-${prompt.slice(0, 12)}` })) as { session?: { id?: string }; id?: string }
    const sid = created?.session?.id ?? created?.id
    if (!sid) throw new Error(`session.create 返回异常: ${JSON.stringify(created).slice(0, 200)}`)
    const chunks: Array<Record<string, unknown>> = []
    for await (const ch of client.sendPrompt(sid, prompt, { env: { GEBAI_APPROVAL_SKIP: "true" } })) chunks.push(ch as unknown as Record<string, unknown>)
    return { sid, chunks }
  }
  const toolResults = (chunks: Array<Record<string, unknown>>, name: string): string[] =>
    chunks.filter((c) => c.kind === "tool_result" && (c.toolCall as { name?: string } | undefined)?.name === name).map((c) => String(c.output ?? ""))
  const errors = (chunks: Array<Record<string, unknown>>): string[] =>
    chunks.filter((c) => c.kind === "error" || c.kind === "model_error").map((c) => String(c.error ?? ""))
  /** 等派生会话跑起来并落盘（派生在后台执行）。 */
  const waitFor = async <T>(fn: () => Promise<T | undefined>, timeoutMs = 15000): Promise<T | undefined> => {
    const deadline = Date.now() + timeoutMs
    for (;;) {
      const hit = await fn()
      if (hit !== undefined) return hit
      if (Date.now() > deadline) return undefined
      await new Promise((r) => setTimeout(r, 120))
    }
  }

  /* ---------- C1 基本链路：整理副本 → 派生新会话，原会话一字不改 ---------- */
  section("C1 整理 → 派生：原会话留档、新会话继承编辑后的上下文")
  const before = new Set((await allSessions()).map((s) => s.id))
  const c1 = await run("C1 请整理：这段是废料一，后面才是重点。")
  check("无模型错误", errors(c1.chunks).length === 0, errors(c1.chunks).join(";"))
  const c1Tool = toolResults(c1.chunks, "context").join("\n")
  check("工具结果报告了整理与派生", c1Tool.includes("上下文已整理") && c1Tool.includes("已派生新会话"), c1Tool.slice(0, 200))
  check("工具结果声明原会话一字未改", c1Tool.includes("一字未改"), c1Tool.slice(0, 260))

  // 原会话：内容不变 + 标题加前缀 + 不再追加
  const c1Src = await loadDoc(c1.sid)
  const c1SrcText = JSON.stringify(c1Src.messages ?? [])
  check("原会话：被删的文本仍在（一字未改）", c1SrcText.includes("废料一"), c1SrcText.slice(0, 200))
  check("原会话：标题加【已交接】前缀", String(c1Src.name ?? "").startsWith("【已交接】"), String(c1Src.name))
  check("原会话：未多出派生会话的消息", (c1Src.messages ?? []).filter((m) => String(m.content ?? "").includes("已派生新会话")).every((m) => m.name === "context"), "工具结果消息应在原会话（这是它自己产生的）")

  // 新会话：继承编辑后的上下文
  const fresh = await waitFor(async () => {
    const list = await allSessions()
    const hit = list.find((s) => !before.has(s.id) && s.id !== c1.sid)
    if (!hit) return undefined
    const doc = await loadDoc(hit.id)
    // 等它落盘出开工指令（run() 以普通 user 消息追加，不带 engineNote）
    const ready = (doc.messages ?? []).some((m) => m.role === "user" && String(m.content ?? "").includes("继续处理 废料一 之后"))
    return ready ? { info: hit, doc } : undefined
  })
  check("新会话已创建并落盘", !!fresh, "超时未见派生会话")
  if (!fresh && process.env.E2E_DEBUG) {
    for (const s of (await allSessions()).filter((x) => !before.has(x.id))) {
      const d = await loadDoc(s.id)
      console.log(`[newsess] ${s.id.slice(0,6)} ${s.name} msgs=${(d.messages ?? []).length}`)
      for (const m of d.messages ?? []) console.log(`    ${m.role}|${String(m.content ?? "").slice(0, 50).replace(/\n/g, " ")}`)
    }
  }
  if (fresh) {
    const freshText = JSON.stringify(fresh.doc.messages ?? [])
    if (process.env.E2E_DEBUG) {
      for (const m of fresh.doc.messages ?? []) {
        const c = String(m.content ?? "").replace(/\s+/g, " ").slice(0, 90)
        console.log(`[fresh] ${m.role}${m.name ? "/" + m.name : ""}${m.engineNote ? "[note:" + m.engineNote + "]" : ""}: ${c}`)
      }
    }
    // 只看可编辑消息（system 段是运行时装配的提示词，不含会话原文，不能作为编辑证据）
    const editable = (fresh.doc.messages ?? []).filter((m) => m.role !== "system")
    const editableText = editable.map((m) => String(m.content ?? "")).join("\n")
    check("新会话：继承原会话历史", editableText.includes("C1 请整理"), editableText.slice(0, 200))
    // 只排除「开工指令」这条（它写着「继续处理 废料一 之后的部分」，提到该词是合理的设计）
    const historyText = editable.filter((m) => !String(m.content ?? "").includes("继续处理 废料一 之后")).map((m) => String(m.content ?? "")).join("\n")
    check("新会话：历史里被删的废料已不在", !historyText.includes("废料一"), historyText.slice(0, 300))
    check("新会话：开工指令已作为末条用户消息落盘", (fresh.doc.messages ?? []).some((m) => m.role === "user" && String(m.content ?? "").includes("继续处理 废料一 之后")), JSON.stringify((fresh.doc.messages ?? []).filter((m) => m.role === "user").map((m) => String(m.content).slice(0, 40))))
    check("新会话：标题不带【已交接】前缀（只有被交出去的那代才带）", !String(fresh.info.name ?? "").startsWith("【已交接】"), String(fresh.info.name))
    // 新会话确实跑起来了（有 assistant 收尾回复）
    const ranFresh = await waitFor(async () => {
      const doc = await loadDoc(fresh.info.id)
      return (doc.messages ?? []).some((m) => m.role === "assistant" && String(m.content ?? "").includes("本代收尾")) ? true : undefined
    })
    check("新会话：已自动接管执行（有模型回复）", !!ranFresh)
  }

  /* ---------- C2 跨消息边界匹配 ---------- */
  section("C2 跨消息边界：连续文本可一次切除")
  const c2Before = new Set((await allSessions()).map((s) => s.id))
  // 首轮让模型把「旧下半」说进历史（形成跨消息相邻的两条）；再发一轮触发跨消息删除
  const c2 = await run("C2 CROSS 前半段 旧上半")
  // 同一会话再发一轮（复用 run 的形态，但指定已有会话）
  const runOn = async (sid: string, prompt: string): Promise<Array<Record<string, unknown>>> => {
    const chunks: Array<Record<string, unknown>> = []
    for await (const ch of client.sendPrompt(sid, prompt, { env: { GEBAI_APPROVAL_SKIP: "true" } })) chunks.push(ch as unknown as Record<string, unknown>)
    return chunks
  }
  const c2b = await runOn(c2.sid, "C2 CROSS 继续")
  check("C2 第二轮回合无模型错误", errors(c2b).length === 0, errors(c2b).join(";"))
  const c2ToolIn = toolResults(c2b, "context").join("\n")
  check("无模型错误", errors(c2.chunks).length === 0, errors(c2.chunks).join(";"))
  check("跨消息命中被报告", c2ToolIn.includes("跨消息边界"), c2ToolIn.slice(0, 240))
  // 按「本次新增的会话」定位派生会话（不靠名字猜）
  const c2Fresh = await waitFor(async () => {
    const list = await allSessions()
    for (const hit of list.filter((s) => !c2Before.has(s.id))) {
      const doc = await loadDoc(hit.id)
      const msgs = doc.messages ?? []
      // 开工指令 = 末条用户消息（run() 落盘）。按位置定位而不是按正文关键词——
      // 开工指令本身就写着「跨消息已删」，用关键词会把真正要验证的历史一并排除掉。
      const lastUserIdx = msgs.map((m) => m.role).lastIndexOf("user")
      if (lastUserIdx < 0 || !String(msgs[lastUserIdx].content ?? "").includes("跨消息已删")) continue
      // 历史 = 除开工指令外的全部非 system 消息（编辑证据只能从这里取）
      const history = msgs.filter((m, i) => m.role !== "system" && i !== lastUserIdx).map((m) => String(m.content ?? "")).join("\n")
      return { info: hit, history, opening: String(msgs[lastUserIdx].content ?? "") }
    }
    return undefined
  })
  check("派生会话已落盘跨消息编辑结果", !!c2Fresh)
  if (c2Fresh) {
    check("跨消息：两侧被切（旧上半/旧下半都已不在）", !c2Fresh.history.includes("旧上半") && !c2Fresh.history.includes("旧下半"), c2Fresh.history.slice(0, 300))
    check("跨消息：其余内容保留", c2Fresh.history.includes("C2 CROSS 前半段"), c2Fresh.history.slice(0, 200))
    check("跨消息：开工指令带交接说明", c2Fresh.opening.includes("跨消息已删"), c2Fresh.opening.slice(0, 120))
  }

  /* ---------- C3 一次到位：同批多操作 ---------- */
  section("C3 一次到位：同批删/换/整条删全部生效")
  const c3 = await run("C3 BATCH 片段甲 片段乙 整条作废 保留我")
  check("无模型错误", errors(c3.chunks).length === 0, errors(c3.chunks).join(";"))
  const c3Tool = toolResults(c3.chunks, "context").join("\n")
  check("同批三处改动都报告了", c3Tool.includes("删除正文片段") && c3Tool.includes("替换正文片段") && c3Tool.includes("删除整条消息"), c3Tool.slice(0, 300))

  /* ---------- C4 原子性：一条失败则整批不改 ---------- */
  section("C4 原子性：任一操作失败则整批一字不改")
  const c4 = await run("C4 ATOMIC 应保留原样")
  check("无模型错误", errors(c4.chunks).length === 0, errors(c4.chunks).join(";"))
  const c4Tool = toolResults(c4.chunks, "context").join("\n")
  check("工具结果说明未执行", c4Tool.includes("上下文编辑未执行"), c4Tool.slice(0, 200))
  const c4Doc = await loadDoc(c4.sid)
  check("原会话：应保留的文本仍在", JSON.stringify(c4Doc.messages ?? []).includes("应保留原样"))
  check("失败时不派生新会话（标题不加前缀）", !String(c4Doc.name ?? "").startsWith("【已交接】"), String(c4Doc.name))

  /* ---------- C5 无实际改动不派生 ---------- */
  section("C5 无实际改动：不制造空会话")
  const c5 = await run("C5 NOOP 保留不变 这段不该触发派生")
  const c5Tool = toolResults(c5.chunks, "context").join("\n")
  check("工具结果说明无改动且未派生", c5Tool.includes("未派生新会话"), c5Tool.slice(0, 200))
  const c5Doc = await loadDoc(c5.sid)
  check("不派生：标题不加前缀", !String(c5Doc.name ?? "").startsWith("【已交接】"), String(c5Doc.name))

  /* ---------- C6 代代新生 ---------- */
  section("C6 代代新生：派生会话里 context 仍可用并能再派生")
  const genBefore = (await allSessions()).length
  const c6 = await run("C6 GEN 废料一 废料二 废料三 废料四 废料五")
  // 等链条繁衍出多代（假模型在 done>=4 时收尾，预期 4~5 代）
  const chained = await waitFor(async () => {
    const list = await allSessions()
    return list.length - genBefore >= 3 ? list : undefined
  }, 30000)
  check("链条繁衍出多代（≥3 个新会话）", !!chained, `当前新增 ${(await allSessions()).length - genBefore} 个`)
  // 派生会话的工具表里仍含 context（链能继续靠它）
  const genSeen = seen.filter((s) => s.joined.includes("GEN"))
  check("派生会话的请求里 context 工具仍在工具表", genSeen.some((s) => s.toolNames.includes("context")), `共 ${genSeen.length} 次相关请求`)
  const markedCount = (await allSessions()).filter((s) => String(s.name ?? "").startsWith("【已交接】")).length
  check("每代被交出去的都带标记前缀", markedCount >= 2, `${markedCount} 个带前缀`)
  void c6
} catch (err) {
  console.error("e2e 异常:", err)
  failures.push(`异常: ${String((err as Error)?.message ?? err)}`)
} finally {
  cleanup()
}

console.log(`\n=== 结果：${passed} 通过，${failures.length} 失败 ===`)
if (failures.length) {
  for (const f of failures) console.log(`  ✗ ${f}`)
  process.exit(1)
}
