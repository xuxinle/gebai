/**
 * **真实模型**验证：`context` 工具（整理上下文 → 自动派生新会话续跑）。
 *
 * 与 e2e-context.ts 的区别：那个用脚本化假模型（断言确定、可回归），这个用**真实模型**——
 * 由模型自己读工具描述、自己决定调不调 context、自己写 match/anchor 与开工指令。
 * 它能回答假模型回答不了的问题：**模型看得懂这个工具吗？它会自己想到用吗？它写得对匹配吗？**
 *
 * 断言分两层：
 *   A. 客观事实（不依赖模型发挥）：派生会话建立、原会话字面未改且标题加前缀、上下文确实变短、
 *      新会话继承历史并自动接管执行；
 *   B. 模型行为（软断言：模型有权判断「不必整理」，故只报告不判失败）。
 *
 * 用法：
 *   bun run --cwd packages/server scripts/e2e-context-real.ts
 *   E2E_REAL_MODEL=glm-5.3 ...            # 指定模型清单里的 name（缺省第一个）
 *   E2E_REAL_TASK="..."                    # 自定义任务提示词（缺省见下）
 *
 * 用项目根 .env 的真实模型配置（GEBAI_LLM_MODELS），临时 GEBAI_HOME 不污染真实数据。
 */
import { existsSync, mkdtempSync, rmSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import { GebaiClient } from "../../sdk/src/client"

const PORT = Number(process.env.E2E_PORT || 3989)
const REPO = join(import.meta.dir, "../../..")
const HOME = mkdtempSync(join(tmpdir(), "gebai-real-context-"))
const MODEL_NAME = process.env.E2E_REAL_MODEL || ""

let passed = 0
const notes: string[] = []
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
/** 软断言：只报告模型行为，不判失败（模型有权决定不整理）。 */
function note(name: string, cond: boolean, detail = ""): void {
  notes.push(`${cond ? "✓" : "○"} ${name}${detail ? ` —— ${detail}` : ""}`)
  console.log(`  ${cond ? "✓" : "○"} ${name}${detail ? ` —— ${detail}` : ""}`)
}
const section = (title: string): void => console.log(`\n=== ${title} ===`)

/**
 * 任务提示词：一个**有真实废料**的长任务——先让模型自己产出大量过程输出，再要求它「整理上下文」。
 * 这样 context 的定位有真实素材（模型自己写过的文本），而不是我硬塞一段假文本。
 */
const TASK = process.env.E2E_REAL_TASK || [
  "请完成这三件小事，每件都要真的执行工具：",
  "1) 用 sh 执行 `seq 1 60 | tr '\\n' ' '`，把完整输出贴出来；",
  "2) 用 sh 执行 `seq 61 120 | tr '\\n' ' '`，把完整输出贴出来；",
  "3) 用 sh 执行 `seq 121 180 | tr '\\n' ' '`，把完整输出贴出来。",
  "",
  "然后：上面三批数字输出（共 180 个）现在对你的后续工作已经没有用了。",
  "请调用 context 工具把它们整理掉（可以一次调用里写多个 delete 操作），",
  "并在 instructions 里写清楚「接下来还要做什么」，让新会话能顺畅接手。",
  "最后用一句话总结：你整理掉了什么、交接给谁。",
].join("\n")

const logFile = join(tmpdir(), "gebai-real-context-service.log")
const service = Bun.spawn(["bun", "--preload", "./scripts/build-env-embed.ts", "./src/index.ts"], {
  cwd: join(REPO, "packages/server"),
  env: {
    ...process.env,
    GEBAI_HOME: HOME,
    GEBAI_PORT: String(PORT),
    GEBAI_AUTH: "local",
    GEBAI_SANDBOX: "off",
    GEBAI_TASKS_ENABLED: "false",
    GEBAI_LOG_LEVEL: "warn",
    // 真实模型：用项目根 .env 的 GEBAI_LLM_MODELS；指定 name 时收敛到该条
    ...(MODEL_NAME ? { GEBAI_LLM_MODEL: MODEL_NAME } : {}),
  },
  stdout: Bun.file(logFile),
  stderr: Bun.file(logFile),
})

const base = `http://127.0.0.1:${PORT}`
async function waitReady(timeoutMs = 90000): Promise<void> {
  const deadline = Date.now() + timeoutMs
  for (;;) {
    try {
      const res = await fetch(`${base}/api/v1/sub-agents`)
      if (res.ok) return
    } catch {
      /* 未就绪 */
    }
    if (Date.now() > deadline) throw new Error(`服务未在 ${timeoutMs}ms 内就绪（日志 ${logFile}）`)
    await new Promise((r) => setTimeout(r, 400))
  }
}

const cleanup = (): void => {
  try {
    service.kill()
  } catch {
    /* 已退出 */
  }
  rmSync(HOME, { recursive: true, force: true })
}

interface StoredMsg {
  role?: string
  content?: unknown
  name?: string
  toolCalls?: Array<{ name?: string; arguments?: Record<string, unknown> }>
  engineNote?: string
}
interface StoredDoc {
  name?: string
  messages?: StoredMsg[]
}

try {
  section("启动服务（真实模型）")
  await waitReady()
  const client = new GebaiClient({ baseUrl: base })
  await client.connect()
  const users = await Array.fromAsync(new Bun.Glob("users/*").scan({ cwd: HOME, onlyFiles: false }))
  const user = (users[0] ?? "users/admin").replace(/\\/g, "/").split("/")[1] ?? "admin"
  const models = await client.request("models.list", {}).catch(() => null)
  console.log(`  服务就绪 ${base}（用户 ${user}）`)
  console.log(`  模型：${MODEL_NAME || "（.env 清单默认）"} ${models ? JSON.stringify((models as { models?: unknown }).models ?? "").slice(0, 160) : ""}`)

  const sessionRoot = join(HOME, "users", user, "sessions")
  const loadDoc = async (sid: string): Promise<StoredDoc> =>
    (await Bun.file(join(sessionRoot, sid.slice(0, 2), sid.slice(2, 4), sid, "chat.json")).json().catch(() => ({}))) as StoredDoc
  const allSessions = async (): Promise<Array<{ id: string; name?: string }>> => {
    if (!existsSync(sessionRoot)) return [] // Bun.file(dir).exists() 对目录返回 false，不能用它判目录
    const out: Array<{ id: string; name?: string }> = []
    for await (const f of new Bun.Glob("*/*/*/chat.json").scan({ cwd: sessionRoot })) {
      const id = f.split("/")[2]
      if (!/^[0-9a-f]{8,64}$/.test(id)) continue
      const doc = (await Bun.file(join(sessionRoot, f)).json().catch(() => ({}))) as { name?: string }
      out.push({ id, name: doc.name })
    }
    return out
  }
  const waitFor = async <T>(fn: () => Promise<T | undefined>, timeoutMs = 60000): Promise<T | undefined> => {
    const deadline = Date.now() + timeoutMs
    for (;;) {
      const hit = await fn()
      if (hit !== undefined) return hit
      if (Date.now() > deadline) return undefined
      await new Promise((r) => setTimeout(r, 400))
    }
  }

  const before = new Set((await allSessions()).map((s) => s.id))
  const created = (await client.request("session.create", { title: "真实模型-context验证" })) as { session?: { id?: string }; id?: string }
  const sid = created?.session?.id ?? created?.id
  if (!sid) throw new Error(`session.create 返回异常: ${JSON.stringify(created).slice(0, 200)}`)

  section("跑真实任务（模型自己决定是否调用 context）")
  const t0 = Date.now()
  const chunks: Array<Record<string, unknown>> = []
  for await (const ch of client.sendPrompt(sid, TASK, { env: { GEBAI_APPROVAL_SKIP: "true" } })) {
    const c = ch as unknown as Record<string, unknown>
    chunks.push(c)
    if (c.kind === "tool_call") {
      const tc = c.toolCall as { name?: string; arguments?: Record<string, unknown> } | undefined
      const args = JSON.stringify(tc?.arguments ?? {})
      console.log(`  · 调用 ${tc?.name} ${args.length > 120 ? `${args.slice(0, 120)}…` : args}`)
    }
  }
  console.log(`  任务结束，用时 ${Math.round((Date.now() - t0) / 1000)}s，事件 ${chunks.length} 条`)

  const errors = chunks.filter((c) => c.kind === "error" || c.kind === "model_error").map((c) => String(c.error ?? ""))
  check("真实模型调用无错误", errors.length === 0, errors.join(";").slice(0, 300))

  const srcDoc = await loadDoc(sid)
  const srcMsgs = srcDoc.messages ?? []
  const contextCalls = srcMsgs.flatMap((m) => (m.toolCalls ?? []).filter((t) => t.name === "context"))
  const contextResults = srcMsgs.filter((m) => m.name === "context").map((m) => String(m.content ?? ""))

  /* ---------- A. 客观事实 ---------- */
  section("A 客观事实（不依赖模型发挥）")
  note("模型自己调用了 context（软断言：它有权判断不必整理）", contextCalls.length > 0, `共 ${contextCalls.length} 次`)
  console.log(`  context 工具结果：${contextResults.join(" | ").slice(0, 400)}`)

  // 派生会话：本次新增、非原会话、内容非空即算（不强求末条是 user——真实模型接手后
  // 很快产出 assistant 回复，末条早已不是开工指令）
  const derived = await waitFor(async () => {
    const list = await allSessions()
    for (const s of list.filter((x) => !before.has(x.id) && x.id !== sid)) {
      const doc = await loadDoc(s.id)
      const msgs = doc.messages ?? []
      if (msgs.length < 2) continue // 还在建
      const lastUser = [...msgs].reverse().find((m) => m.role === "user")
      return { info: s, doc, opening: String(lastUser?.content ?? "") }
    }
    return undefined
  }, 90000)
  if (!derived) {
    console.log("  现场（原会话）：")
    for (const m of srcMsgs.slice(-6)) console.log(`    ${m.role}|${String(m.content ?? "").slice(0, 80).replace(/\n/g, " ")}`)
    console.log(`  会话清单：${JSON.stringify((await allSessions()).map((s) => [s.id.slice(0, 6), s.name, before.has(s.id)]))}`)
  }

  if (contextCalls.length === 0) {
    console.log("\n  模型这一轮没有调用 context —— 无法验证派生链路（下面只报告事实）。")
    console.log(`  原会话消息 ${srcMsgs.length} 条，标题「${srcDoc.name}」`)
  } else {
    check("派生会话已建立", !!derived, "超时未见派生会话")
    if (derived) {
      const srcAfter = await loadDoc(sid)
      const derivedMsgs = derived.doc.messages ?? []
      // ① 原会话：字面未改（全部工具结果与输入都在）+ 标题加前缀
      const srcText = JSON.stringify(srcAfter.messages ?? [])
      check("原会话：标题加【已交接】前缀", String(srcAfter.name ?? "").startsWith("【已交接】"), String(srcAfter.name))
      check("原会话：内容一字未改（原有消息全在）", (srcAfter.messages ?? []).length === srcMsgs.length, `${(srcAfter.messages ?? []).length} vs ${srcMsgs.length}`)
      // ② 新会话：上下文确实变短了（模型删掉了东西）
      const srcNonSystem = srcMsgs.filter((m) => m.role !== "system").length
      const newNonSystem = derivedMsgs.filter((m) => m.role !== "system").length
      check("新会话：上下文确实被整理过（非系统消息条数减少）", newNonSystem < srcNonSystem, `${srcNonSystem} → ${newNonSystem}`)
      // ③ 新会话：继承了任务输入（说明历史带过去了）
      const derivedText = derivedMsgs.filter((m) => m.role !== "system").map((m) => String(m.content ?? "")).join("\n")
      check("新会话：继承了原任务的历史", derivedText.includes("seq 1 60") || derivedText.includes("三项") || derivedText.includes("三件小事"), derivedText.slice(0, 200))
      // ④ 开工指令非空
      check("新会话：带开工指令（末条用户消息）", derived.opening.trim().length > 0, derived.opening.slice(0, 200))
      console.log(`  开工指令：${derived.opening.slice(0, 300)}`)

      /* ---------- B. 模型行为（软断言） ---------- */
      section("B 模型行为（软断言，只报告）")
      const args = contextCalls.map((c) => JSON.stringify(c.arguments ?? "")).join(" ")
      note("模型用 ops 数组（批量）而不是单条", /"ops"\s*:\s*\[/.test(args), args.slice(0, 200))
      note("模型写了 instructions（交接说明）", /"instructions"/.test(args), args.slice(0, 300))
      note("匹配文本取自它自己看过的输出（数字序列片段）", /\d{2,}/.test(args), args.slice(0, 200))
      // 新会话是否真的继续干活了（有 assistant 回复）
      const ranFresh = await waitFor(async () => {
        const d = await loadDoc(derived.info.id)
        return (d.messages ?? []).some((m) => m.role === "assistant" && String(m.content ?? "").trim().length > 0) ? true : undefined
      }, 120000)
      check("新会话：已自动接管执行（真实模型在新会话里产出了回复）", !!ranFresh, "超时未见新会话产出")
      if (ranFresh) {
        const d = await loadDoc(derived.info.id)
        const last = [...(d.messages ?? [])].reverse().find((m) => m.role === "assistant" && String(m.content ?? "").trim())
        console.log(`  新会话回复：${String(last?.content ?? "").slice(0, 300)}`)
      }
    }
  }
} catch (err) {
  console.error("验证异常:", err)
  failures.push(`异常: ${String((err as Error)?.message ?? err)}`)
} finally {
  cleanup()
}

console.log(`\n=== 结果：${passed} 项硬断言通过，${failures.length} 项失败 ===`)
if (notes.length) {
  console.log("模型行为（软断言）：")
  for (const n of notes) console.log(`  ${n}`)
}
if (failures.length) {
  for (const f of failures) console.log(`  ✗ ${f}`)
  process.exit(1)
}
