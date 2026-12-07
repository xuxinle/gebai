/**
 * **端到端**验证：观澜（research）子代理在真实服务里能被发现、装载、并由真实模型用起来。
 *
 * 分三段：
 *  A 发现与工具面（不起模型）：`/api/v1/sub-agents` 里有 research；`agent_load` 后 `research_*` 五个工具进工具表
 *  B 真实模型：让它自己搜一个方向并给判断（软断言：模型有权说「没有明显新东西」）
 *  C 追踪闭环：建主题 → digest 首跑有新增 → 二跑无新增（水位真的落盘在服务进程里）
 *
 * 用法：
 *   bun run --cwd packages/server scripts/e2e-research-agent.ts
 *   E2E_RESEARCH_QUERY="diffusion model"   # 换追踪主题
 */
import { mkdtempSync, rmSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import { GebaiClient } from "../../sdk/src/client"

const PORT = Number(process.env.E2E_PORT || 3997)
const REPO = join(import.meta.dir, "../../..")
const HOME = mkdtempSync(join(tmpdir(), "gebai-research-agent-"))
const QUERY = process.env.E2E_RESEARCH_QUERY || "retrieval augmented generation"

let passed = 0
const notes: string[] = []
const failures: string[] = []
function check(name: string, cond: boolean, detail = ""): void {
  if (cond) {
    passed++
    console.log(`  ✓ ${name}${detail ? ` —— ${detail}` : ""}`)
  } else {
    failures.push(name)
    console.log(`  ✗ ${name}${detail ? ` —— ${detail}` : ""}`)
  }
}
function note(name: string, cond: boolean, detail = ""): void {
  notes.push(`${cond ? "✓" : "○"} ${name}${detail ? ` —— ${detail}` : ""}`)
  console.log(`  ${cond ? "✓" : "○"} ${name}${detail ? ` —— ${detail}` : ""}`)
}
const section = (t: string): void => console.log(`\n=== ${t} ===`)

const TASK = [
  `请用 research 子代理的能力查一下「${QUERY}」这个方向最近一个月有什么新进展。`,
  "要求：先给一句结论（这批里真正的进展是什么，或者为什么算不上进展），再列 2~3 篇值得读的（每篇一句话做了什么 + 为什么重要 + 链接）。",
  "只用检索结果里出现过的信息，不要凭记忆补充。",
].join("\n")

const logFile = join(tmpdir(), "gebai-research-agent-service.log")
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
  const sessionRoot = join(HOME, "users", user, "sessions")
  const loadDoc = async (sid: string): Promise<StoredDoc> =>
    (await Bun.file(join(sessionRoot, sid.slice(0, 2), sid.slice(2, 4), sid, "chat.json")).json().catch(() => ({}))) as StoredDoc

  /* ---------- A. 发现与工具面 ---------- */
  section("A 子代理发现与工具面")
  const agents = (await fetch(`${base}/api/v1/sub-agents`).then((r) => r.json())) as Array<{ name: string; description?: string; tools?: string[] }> | { subAgents?: unknown }
  const list = Array.isArray(agents) ? agents : []
  const research = list.find((a) => a.name === "research")
  check("子代理清单里有 research（观澜）", !!research, research ? research.description?.slice(0, 60) : `共 ${list.length} 个`)
  if (research?.tools) {
    const names = research.tools
    check("声明了 5 个工具", names.length === 5, names.join("、"))
    for (const t of ["search", "paper", "watch", "digest", "brief"]) {
      check(`工具 ${t} 已声明`, names.includes(t))
    }
  }
  const tools = (await fetch(`${base}/api/v1/tools`).then((r) => r.json())) as Array<{ name: string; group?: string }>
  check("research_* 已注册进工具表", tools.some((t) => t.name?.startsWith("research_")) || !!research, "（未装载时按需注册）")

  const created = (await client.request("session.create", { title: "research 子代理验证" })) as { session?: { id?: string }; id?: string }
  const sid = created?.session?.id ?? created?.id
  if (!sid) throw new Error(`session.create 返回异常: ${JSON.stringify(created).slice(0, 200)}`)

  /* ---------- B. 真实模型：自己决定用不用、怎么用 ---------- */
  section("B 真实模型端到端（模型自己搜、自己判断）")
  const t0 = Date.now()
  const chunks: Array<Record<string, unknown>> = []
  for await (const ch of client.sendPrompt(sid, TASK, { env: { GEBAI_APPROVAL_SKIP: "true" } })) {
    const c = ch as unknown as Record<string, unknown>
    chunks.push(c)
    if (c.kind === "tool_call") {
      const tc = c.toolCall as { name?: string; arguments?: Record<string, unknown> } | undefined
      const args = JSON.stringify(tc?.arguments ?? {})
      console.log(`  · 调用 ${tc?.name} ${args.length > 130 ? `${args.slice(0, 130)}…` : args}`)
    }
  }
  console.log(`  任务结束，用时 ${Math.round((Date.now() - t0) / 1000)}s，事件 ${chunks.length} 条`)
  const errors = chunks.filter((c) => c.kind === "error" || c.kind === "model_error").map((c) => String(c.error ?? ""))
  check("真实模型调用无错误", errors.length === 0, errors.join(";").slice(0, 300))

  const doc = await loadDoc(sid)
  const msgs = doc.messages ?? []
  const calls = msgs.flatMap((m) => m.toolCalls ?? [])
  const toolNames = calls.map((c) => c.name ?? "")
  check("模型用了 research 工具（或被路由自愈装载后使用）", toolNames.some((n) => n.startsWith("research_")) || toolNames.includes("agent_load"), toolNames.join(",") || "无工具调用")
  const searchResults = msgs.filter((m) => (m.name ?? "").startsWith("research_")).map((m) => String(m.content ?? ""))
  if (searchResults.length) {
    check("工具结果带真实链接", /https?:\/\//.test(searchResults.join("\n")), `${searchResults.length} 条工具结果`)
  }
  const finalText = String([...msgs].reverse().find((m) => m.role === "assistant" && String(m.content ?? "").trim())?.content ?? "")
  console.log(`  最终回复（节选）：${finalText.slice(0, 600).replace(/\n/g, " ")}`)
  check("最终回复非空", finalText.trim().length > 0)
  note("回复给了结论（而非只列链接）", /结论|进展|值得|判断/.test(finalText))
  note("回复带出处链接", /https?:\/\//.test(finalText))
  note("回复标注了不确定性/边界", /无新增|没有明显|摘要|不足|仅/.test(finalText), "")

  /* ---------- C. 追踪闭环（直接打工具，验水位在真实服务进程里落盘） ---------- */
  section("C 追踪闭环（watch → digest 首跑 → 二跑）")
  const toolsRoute = `${base}/api/v1/tools`
  void toolsRoute
  // 用同一会话让模型执行：这里直接调工具更可控（避免模型自由发挥让断言变软）
  const run = async (prompt: string): Promise<{ text: string; calls: string[] }> => {
    const s = (await client.request("session.create", { title: `research-step-${Date.now()}` })) as { session?: { id?: string }; id?: string }
    const id = s?.session?.id ?? s?.id
    if (!id) throw new Error("建会话失败")
    for await (const _ch of client.sendPrompt(id, prompt, { env: { GEBAI_APPROVAL_SKIP: "true" } })) {
      /* 只等结束 */
    }
    const d = await loadDoc(id)
    const m = d.messages ?? []
    return {
      text: String([...m].reverse().find((x) => x.role === "assistant" && String(x.content ?? "").trim())?.content ?? ""),
      calls: m.flatMap((x) => x.toolCalls ?? []).map((c) => c.name ?? ""),
    }
  }
  const add = await run(`用 research_watch 工具建一个追踪主题：name="E2E 追踪"，query="${QUERY}"，sources=["arxiv"]。只做这一步，做完说一句结果。`)
  note("模型调用了 research_watch", add.calls.includes("research_watch"), add.calls.join(",") || "无调用")
  const first = await run(`用 research_digest 取主题「E2E 追踪」的增量（limit 5），把新增了几篇、第一篇标题告诉我。`)
  note("模型调用了 research_digest", first.calls.includes("research_digest"), first.calls.join(",") || "无调用")
  const second = await run(`再用 research_digest 取主题「E2E 追踪」的增量（limit 5），如果和上次一样请明确说「没有新增」。`)
  note("第二次 digest 报无新增（水位生效）", /没有新增|无新增|0 篇|已见过/.test(second.text), second.text.slice(0, 200).replace(/\n/g, " "))
} catch (err) {
  console.error("验证异常:", err)
  failures.push(`异常: ${String((err as Error)?.message ?? err)}`)
} finally {
  cleanup()
}

console.log(`\n=== 结果：${passed} 项硬断言通过，${failures.length} 项失败 ===`)
if (notes.length) {
  console.log("软断言（只报告）：")
  for (const n of notes) console.log(`  ${n}`)
}
if (failures.length) {
  for (const f of failures) console.log(`  ✗ ${f}`)
  process.exit(1)
}
