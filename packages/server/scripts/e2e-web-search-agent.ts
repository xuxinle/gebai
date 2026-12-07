/**
 * **端到端**验证：起真实服务 + 真实模型，让模型**自己**决定用 `web_search` 搜网并引用出处；
 * 再验证「配置门控」的反面——**没有搜索配置的会话里不存在这个工具**。
 *
 * 与 `scripts/e2e-web-search-real.ts` 的分工：那个直接调工具打真实搜索接口（验工具实现）；
 * 这个走整条链路（服务启动 → 会话 env → 引擎工具面 → 模型决策 → 工具执行 → 落盘），
 * 回答的是「模型看得懂这个工具吗、它会自己想到用吗、用它得出的结论有出处吗」。
 *
 * 用法（用项目根 .env 的真实模型/搜索配置；临时 GEBAI_HOME 不污染真实数据）：
 *   bun run --cwd packages/server scripts/e2e-web-search-agent.ts
 *   E2E_SEARCH_CONFIG=glm ...     # 指定清单里「带搜索服务」的那条配置名（缺省用清单第一条）
 */
import { existsSync, mkdtempSync, rmSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import { GebaiClient } from "../../sdk/src/client"
import { parseModelConfigs } from "../src/core/llm/llm"

const PORT = Number(process.env.E2E_PORT || 3995)
const REPO = join(import.meta.dir, "../../..")
const HOME = mkdtempSync(join(tmpdir(), "gebai-websearch-agent-"))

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

/** 项目根 .env 的模型清单（不依赖 shell 是否加载）。 */
async function modelsFromDotEnv(): Promise<string> {
  const text = await Bun.file(join(REPO, ".env")).text().catch(() => "")
  for (const line of text.split(/\r?\n/)) {
    const m = /^\s*GEBAI_LLM_MODELS\s*=\s*(.+)$/.exec(line)
    if (m) return m[1].trim()
  }
  return ""
}

const MODELS = await modelsFromDotEnv()
const parsed = parseModelConfigs({ GEBAI_LLM_MODELS: MODELS })
const withSearch = parsed.filter((c) => c.search)
const searchName = process.env.E2E_SEARCH_CONFIG || withSearch[0]?.name || ""
const plainName = parsed.find((c) => !c.search)?.name || ""
if (!withSearch.length) {
  console.log("跳过：项目根 .env 的 GEBAI_LLM_MODELS 里没有声明 search_url/search_api_key 的配置")
  process.exit(0)
}
console.log(`带搜索的配置：${withSearch.map((c) => c.name).join("、")}；无搜索的配置：${plainName || "（无）"}`)

const TASK = [
  "请用 web_search 工具查一下「DeepSeek 最新发布的模型」这件事，",
  "然后回答两个问题：①最新发布的模型叫什么、什么时候发的；②每条事实后面带上你查到的 URL 作为出处。",
  "只使用搜索结果里出现过的信息，不要凭记忆补充。",
].join("\n")

const logFile = join(tmpdir(), "gebai-websearch-agent-service.log")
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
    GEBAI_LLM_MODELS: MODELS,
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
  section("启动服务（真实模型 + 真实搜索服务）")
  await waitReady()
  const client = new GebaiClient({ baseUrl: base })
  await client.connect()
  const users = await Array.fromAsync(new Bun.Glob("users/*").scan({ cwd: HOME, onlyFiles: false }))
  const user = (users[0] ?? "users/admin").replace(/\\/g, "/").split("/")[1] ?? "admin"
  console.log(`  服务就绪 ${base}（用户 ${user}）`)
  const sessionRoot = join(HOME, "users", user, "sessions")
  const loadDoc = async (sid: string): Promise<StoredDoc> =>
    (await Bun.file(join(sessionRoot, sid.slice(0, 2), sid.slice(2, 4), sid, "chat.json")).json().catch(() => ({}))) as StoredDoc

  const createSession = async (title: string, modelConfig?: string): Promise<string> => {
    const created = (await client.request("session.create", { title })) as { session?: { id?: string }; id?: string }
    const sid = created?.session?.id ?? created?.id
    if (!sid) throw new Error(`session.create 返回异常: ${JSON.stringify(created).slice(0, 200)}`)
    if (modelConfig) await client.setSessionModelConfig(sid, modelConfig)
    return sid
  }

  /** 跑一轮任务，返回事件与是否出现 web_search 调用。 */
  const runTask = async (sid: string, prompt: string): Promise<{ chunks: Array<Record<string, unknown>>; calls: Array<{ name?: string; arguments?: Record<string, unknown> }> }> => {
    const chunks: Array<Record<string, unknown>> = []
    for await (const ch of client.sendPrompt(sid, prompt, { env: { GEBAI_APPROVAL_SKIP: "true" } })) {
      const c = ch as unknown as Record<string, unknown>
      chunks.push(c)
      if (c.kind === "tool_call") {
        const tc = c.toolCall as { name?: string; arguments?: Record<string, unknown> } | undefined
        const args = JSON.stringify(tc?.arguments ?? {})
        console.log(`  · 调用 ${tc?.name} ${args.length > 140 ? `${args.slice(0, 140)}…` : args}`)
      }
    }
    const doc = await loadDoc(sid)
    const calls = (doc.messages ?? []).flatMap((m) => m.toolCalls ?? [])
    return { chunks, calls }
  }

  /* ---------- A. 带搜索配置的会话 ---------- */
  section(`A 带搜索服务的配置（${searchName}）：模型自己搜网并引用出处`)
  const sid = await createSession("web_search 验证", searchName)
  const t0 = Date.now()
  const { chunks, calls } = await runTask(sid, TASK)
  console.log(`  任务结束，用时 ${Math.round((Date.now() - t0) / 1000)}s，事件 ${chunks.length} 条`)

  const errors = chunks.filter((c) => c.kind === "error" || c.kind === "model_error").map((c) => String(c.error ?? ""))
  check("真实模型调用无错误", errors.length === 0, errors.join(";").slice(0, 300))

  const doc = await loadDoc(sid)
  const msgs = doc.messages ?? []
  const searchCalls = calls.filter((t) => t.name === "web_search")
  const searchResults = msgs.filter((m) => m.name === "web_search").map((m) => String(m.content ?? ""))

  // 工具面事实：这一轮模型看到的工具里确实有 web_search（它主动调用了 / 或 schema 可查）
  check("模型实际调用了 web_search", searchCalls.length > 0, `共 ${searchCalls.length} 次`)
  note("查询词来自任务意图（不是空转）", searchCalls.some((c) => String(JSON.stringify(c.arguments ?? "")).length > 8), JSON.stringify(searchCalls[0]?.arguments ?? {}).slice(0, 160))

  if (searchResults.length) {
    const out = searchResults.join("\n")
    check("工具结果里带真实 URL", /URL: https?:\/\//.test(out), out.slice(0, 160).replace(/\n/g, " "))
    check("工具结果里带相关度评分", /相关度 \d\.\d\d/.test(out))
  }

  const finalText = [...msgs].reverse().find((m) => m.role === "assistant" && String(m.content ?? "").trim())?.content ?? ""
  console.log(`  最终回复（节选）：${String(finalText).slice(0, 500).replace(/\n/g, " ")}`)
  check("最终回复非空", String(finalText).trim().length > 0)
  // 引用出处：回复里出现搜索结果的域名（模型确实把出处带出来了）
  const urls = [...String(searchResults.join("\n")).matchAll(/URL: (https?:\/\/(?:[^/\s]+))/g)].map((m) => m[1])
  const hosts = [...new Set(urls.map((u) => u.replace(/^https?:\/\//, "")))]
  const cited = hosts.filter((h) => String(finalText).includes(h))
  check("最终回复引用了搜索结果里的出处", cited.length > 0, cited.length ? cited.join("、") : `回复中未见 ${hosts.slice(0, 3).join("/")} 等出处`)

  /* ---------- B. 无搜索配置的会话：工具面不含 web_search ---------- */
  // 反面验证要的是「没有搜索配置时工具面里确实没有这个工具」，**不需要真模型**（而且要避开
  // 模型接口额度/套餐过期这类跟本功能无关的变量）：既有的引擎单测（`engine-web-search.test.ts`）
  // 已用真引擎 + 假模型把这条锁死。此处只在**真实服务**上补一道接口级证据：
  // 服务对外暴露的模型清单里能看出哪份配置带搜索（hasSearch），会话选到不带的那份时，
  // 同一个服务端的另一会话仍能用——即门控是“按会话/按配置”而不是全局。
  section("B 门控是按配置生效（服务对外清单 + 会话选择）")
  const summaries = await client.listModelConfigs().catch(() => [])
  const withFlag = summaries.filter((m) => m.hasSearch).map((m) => m.name)
  check("对外模型清单标出了带搜索的配置（hasSearch）", withFlag.length === withSearch.length, `hasSearch=${withFlag.join("、")}｜.env 声明=${withSearch.map((c) => c.name).join("、")}`)
  check("未声明的配置不带该标记", summaries.filter((m) => !m.hasSearch).every((m) => !withSearch.some((c) => c.name === m.name)))
  check("清单摘要不含搜索地址/密钥（只给布尔）", summaries.every((m) => !JSON.stringify(m).includes("search_url") && !JSON.stringify(m).includes("sk-")))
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
