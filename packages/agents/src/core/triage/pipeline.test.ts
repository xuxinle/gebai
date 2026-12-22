import { afterAll, describe, expect, test } from "bun:test"
import { existsSync, mkdirSync, mkdtempSync, readFileSync, readdirSync, rmSync, utimesSync, writeFileSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import {
  buildL1Schema,
  captureEnabled,
  defaultL1Concurrency,
  defaultL1MaxTokens,
  keepDays,
  keepJobs,
  pruneOldJobDirs,
  pruneOldJobDirsAsync,
  pruneBudgetMs,
  TRIAGE_DEFAULT_PRUNE_BUDGET_MS,
  TRIAGE_DEFAULT_L1_MAX_TOKENS,
  buildL1Prompt,
  buildL2Prompt,
  classifyL1,
  defaultJobDir,
  hasOwnConfidence,
  isRetriableL1Failure,
  parseL2Output,
  runTriage,
  toL1Record,
} from "./pipeline"
import type { BatchResult } from "../../agents/llm_infer/api"
import type { L1Record, TriageOptions } from "./types"

// ── 测试替身 ──────────────────────────────────────────────────────────────

const dirs: string[] = []
function tempJobDir(label: string): string {
  const d = mkdtempSync(join(tmpdir(), `triage-${label}-`))
  dirs.push(d)
  return d
}
afterAll(() => {
  for (const d of dirs) rmSync(d, { recursive: true, force: true })
})

function jsonResponse(body: unknown, status = 200): Response {
  return new Response(JSON.stringify(body), { status, headers: { "content-type": "application/json" } })
}

/** 模拟小模型调用输出工具的成功响应。 */
function toolReply(args: unknown): Response {
  return jsonResponse({
    choices: [
      {
        message: {
          role: "assistant",
          content: "",
          tool_calls: [{ id: "c1", type: "function", function: { name: "submit_result", arguments: JSON.stringify(args) } }],
        },
        finish_reason: "tool_calls",
      },
    ],
    usage: { prompt_tokens: 20, completion_tokens: 8 },
    timings: { predicted_n: 8, predicted_ms: 40 },
  })
}

/** 模拟小模型不调用工具、只回正文。 */
function textReply(text: string): Response {
  return jsonResponse({
    choices: [{ message: { role: "assistant", content: text }, finish_reason: "stop" }],
    usage: { prompt_tokens: 20, completion_tokens: 5 },
  })
}

const LABELS = ["代码退出", "调度", "网络", "未知"]

// ── 原始请求落盘（requests.jsonl） ────────────────────────────────────────

describe("原始请求落盘", () => {
  test("每次外呼都落一行：含渲染后的提示词、tools、采样参数与响应原文", async () => {
    const ep = l1Fetch({ a: () => toolReply({ result: { label: "调度" }, confidence: 0.9, reason: "r", evidence_index: ["exit 1 at step"] }) })
    const jobDir = tempJobDir("capture")
    await runTriage({
      user: "tester",
      jobId: "cap1",
      jobDir,
      items: [{ id: "a", features: "只有一行报错" }],
      labelEnum: LABELS,
      l1: { kind: "remote", baseUrl: "http://cap", fetchImpl: ep.fetchImpl, headers: { authorization: "Bearer sk-secret-123456789" } },
      escalate: false,
    })

    const lines = readFileSync(join(jobDir, "requests.jsonl"), "utf-8").trim().split("\n")
    expect(lines.length).toBeGreaterThanOrEqual(1)
    const rec = JSON.parse(lines[0])
    // 对号与序列号
    expect(rec.item_id).toBe("a")
    expect(rec.seq).toBe(1)
    expect(rec.job_id).toBe("cap1")
    // 实际发出的请求体：提示词已渲染、tools 与 tool_choice 都在
    expect(rec.body.messages.some((m: { content: string }) => m.content.includes("只有一行报错"))).toBe(true)
    expect(rec.body.tools[0].function.name).toBeDefined()
    expect(rec.body.tool_choice).toBe("required")
    expect(rec.body.max_tokens).toBe(32768)
    expect(rec.body.chat_template_kwargs.enable_thinking).toBe(false)
    // 响应原文、状态码、耗时
    expect(rec.status).toBe(200)
    expect(typeof rec.response).toBe("string")
    expect(rec.response).toContain("tool_calls")
    expect(typeof rec.elapsed_ms).toBe("number")
    // 密钥必须脱敏（原文不得出现）
    expect(JSON.stringify(rec.headers)).not.toContain("sk-secret-123456789")
    expect(rec.headers.authorization).toContain("***")
  })

  test("同一个 job 内 seq 递增（重试/多次外呼可区分）", async () => {
    const ep = l1Fetch({
      a: () => toolReply({ result: { label: "调度" }, confidence: 0.9, reason: "r", evidence_index: ["exit 1"] }),
      b: () => toolReply({ result: { label: "网络" }, confidence: 0.9, reason: "r", evidence_index: ["conn reset"] }),
    })
    const jobDir = tempJobDir("capture-seq")
    await runTriage({
      user: "tester",
      jobId: "cap2",
      jobDir,
      items: [
        { id: "a", features: "fa" },
        { id: "b", features: "fb" },
      ],
      labelEnum: LABELS,
      l1: { kind: "remote", baseUrl: "http://cap2", fetchImpl: ep.fetchImpl, concurrency: 1 },
      escalate: false,
    })
    const recs = readFileSync(join(jobDir, "requests.jsonl"), "utf-8")
      .trim()
      .split("\n")
      .map((l) => JSON.parse(l))
    expect(recs.length).toBe(2)
    expect(recs.map((r) => r.seq)).toEqual([1, 2])
    expect(recs.map((r) => r.item_id)).toEqual(["a", "b"])
  })

  test("GEBAI_TRIAGE_CAPTURE_REQUEST=0 可关闭（不生成 requests.jsonl）", async () => {
    const ep = l1Fetch({ a: () => toolReply({ result: { label: "调度" }, confidence: 0.9, reason: "r", evidence_index: ["exit 1"] }) })
    const jobDir = tempJobDir("capture-off")
    await runTriage({
      user: "tester",
      jobId: "cap3",
      jobDir,
      items: [{ id: "a", features: "fa" }],
      labelEnum: LABELS,
      l1: { kind: "remote", baseUrl: "http://cap3", fetchImpl: ep.fetchImpl },
      escalate: false,
      env: { GEBAI_TRIAGE_CAPTURE_REQUEST: "0" },
    })
    expect(existsSync(join(jobDir, "requests.jsonl"))).toBe(false)
    // job.json 也不声明 requests_file
    const job = JSON.parse(readFileSync(join(jobDir, "job.json"), "utf-8"))
    expect(job.requests_file).toBeUndefined()
  })

  test("job.json 记录请求文件路径与外呼次数", async () => {
    const ep = l1Fetch({ a: () => toolReply({ result: { label: "调度" }, confidence: 0.9, reason: "r", evidence_index: ["exit 1"] }) })
    const jobDir = tempJobDir("capture-job")
    await runTriage({
      user: "tester",
      jobId: "cap4",
      jobDir,
      items: [{ id: "a", features: "fa" }],
      labelEnum: LABELS,
      l1: { kind: "remote", baseUrl: "http://cap4", fetchImpl: ep.fetchImpl },
      escalate: false,
    })
    const job = JSON.parse(readFileSync(join(jobDir, "job.json"), "utf-8"))
    expect(job.requests_file).toBe(join(jobDir, "requests.jsonl"))
    expect(job.requests_count).toBeGreaterThanOrEqual(1)
    // 采样参数也进了快照（之前只有 notes 里一句文字）
    expect(job.options.l1.max_tokens).toBe(32768)
    expect(job.options.l1.enable_thinking).toBe(false)
    expect(job.options.l1.concurrency).toBe(4) // remote 缺省
  })
})

// ── 保留策略清理（天数 + 任务数上限） ──────────────────────────────

describe("保留策略清理", () => {
  const day = 86400_000
  const now = Date.UTC(2026, 10, 30, 12, 0, 0)

  /** 在 root 下造一个 job 目录，mtime 拉到 ageDays 天前。 */
  const mkJob = (root: string, name: string, ageDays: number, withJobJson = true) => {
    const d = join(root, name)
    mkdirSync(d, { recursive: true })
    if (withJobJson) writeFileSync(join(d, "job.json"), `{"job_id":"${name}"}`, "utf-8")
    const t = new Date(now - ageDays * day)
    if (withJobJson) utimesSync(join(d, "job.json"), t, t)
    utimesSync(d, t, t)
    return d
  }

  test("只删超过保留期的目录；未超期与无 job.json 的新目录保留", () => {
    const root = mkdtempSync(join(tmpdir(), "triage-prune-"))
    dirs.push(root)
    const old8 = mkJob(root, "triage-old8", 8)
    const old6 = mkJob(root, "triage-old6", 6)
    const brandNew = mkJob(root, "triage-new", 0, false) // 刚建、还没 job.json（未完成）

    const removed = pruneOldJobDirs(root, 7, { now })
    expect(removed).toBe(1)
    expect(existsSync(old8)).toBe(false)
    expect(existsSync(old6)).toBe(true)
    expect(existsSync(brandNew)).toBe(true)
  })

  test("天数与条数都为 0 → 不清理", () => {
    const root = mkdtempSync(join(tmpdir(), "triage-prune0-"))
    dirs.push(root)
    const d = mkJob(root, "ancient", 999)
    expect(pruneOldJobDirs(root, 0, { now })).toBe(0)
    expect(existsSync(d)).toBe(true)
  })

  test("任务数上限：超出部分从旧到新删，保留最新的 N 个", () => {
    const root = mkdtempSync(join(tmpdir(), "triage-keepjobs-"))
    dirs.push(root)
    // 10 个 job，年龄 0~9 天（全部在天数保留期内，只靠条数上限约束）
    const paths = Array.from({ length: 10 }, (_, i) => mkJob(root, `triage-j${i}`, i))
    const removed = pruneOldJobDirs(root, 7, { keepAtMost: 3, now })
    expect(removed).toBe(7)
    // 剩下的必须是年龄最小的 3 个（j0/j1/j2）
    expect(existsSync(paths[0])).toBe(true)
    expect(existsSync(paths[1])).toBe(true)
    expect(existsSync(paths[2])).toBe(true)
    for (let i = 3; i < 10; i++) expect(existsSync(paths[i])).toBe(false)
  })

  test("任务数上限：未超限时不删", () => {
    const root = mkdtempSync(join(tmpdir(), "triage-keepjobs-under-"))
    dirs.push(root)
    mkJob(root, "a", 1)
    mkJob(root, "b", 2)
    expect(pruneOldJobDirs(root, 0, { keepAtMost: 5, now })).toBe(0)
  })

  test("两个上限协同：先删超期，再按条数删剩余最旧的", () => {
    const root = mkdtempSync(join(tmpdir(), "triage-both-"))
    dirs.push(root)
    const expired = mkJob(root, "expired", 30) // 超期，直接删
    const old1 = mkJob(root, "old1", 6)
    const old2 = mkJob(root, "old2", 5)
    const fresh = mkJob(root, "fresh", 1)
    // 天数 7 删 expired；剩 3 个，keepAtMost=2 再删最旧的 old1
    const removed = pruneOldJobDirs(root, 7, { keepAtMost: 2, now })
    expect(removed).toBe(2)
    expect(existsSync(expired)).toBe(false)
    expect(existsSync(old1)).toBe(false)
    expect(existsSync(old2)).toBe(true)
    expect(existsSync(fresh)).toBe(true)
  })

  test("keepDays：缺省 7、非法值回落、0 生效", () => {
    expect(keepDays({})).toBe(7)
    expect(keepDays(undefined)).toBe(7)
    expect(keepDays({ GEBAI_TRIAGE_KEEP_DAYS: "3" })).toBe(3)
    expect(keepDays({ GEBAI_TRIAGE_KEEP_DAYS: "0" })).toBe(0)
    expect(keepDays({ GEBAI_TRIAGE_KEEP_DAYS: "abc" })).toBe(7)
    expect(keepDays({ GEBAI_TRIAGE_KEEP_DAYS: "-1" })).toBe(7)
  })

  test("keepJobs：缺省 100、非法值回落、0 = 不限", () => {
    expect(keepJobs({})).toBe(100)
    expect(keepJobs(undefined)).toBe(100)
    expect(keepJobs({ GEBAI_TRIAGE_KEEP_JOBS: "50" })).toBe(50)
    expect(keepJobs({ GEBAI_TRIAGE_KEEP_JOBS: "0" })).toBe(0)
    expect(keepJobs({ GEBAI_TRIAGE_KEEP_JOBS: "abc" })).toBe(100)
    expect(keepJobs({ GEBAI_TRIAGE_KEEP_JOBS: "-5" })).toBe(100)
  })

  test("captureEnabled：缺省开，0/false/off 关", () => {
    expect(captureEnabled({})).toBe(true)
    expect(captureEnabled(undefined)).toBe(true)
    expect(captureEnabled({ GEBAI_TRIAGE_CAPTURE_REQUEST: "0" })).toBe(false)
    expect(captureEnabled({ GEBAI_TRIAGE_CAPTURE_REQUEST: "false" })).toBe(false)
    expect(captureEnabled({ GEBAI_TRIAGE_CAPTURE_REQUEST: "off" })).toBe(false)
    expect(captureEnabled({ GEBAI_TRIAGE_CAPTURE_REQUEST: "1" })).toBe(true)
  })
})

/** L1 端点的 fetch 替身：按条目 id 决定产出（从 prompt 里认出 id）。 */
function l1Fetch(byId: Record<string, () => Response>): { fetchImpl: typeof fetch; calls: number } {
  const state = { calls: 0 }
  const fetchImpl = (async (_input: unknown, init?: RequestInit) => {
    state.calls++
    const body = JSON.parse(String(init?.body ?? "{}")) as { messages?: Array<{ content: string }> }
    const text = body.messages?.map((m) => m.content).join("\n") ?? ""
    for (const [id, make] of Object.entries(byId)) {
      if (text.includes(`【条目】${id}`)) return make()
    }
    return textReply("我不知道")
  }) as unknown as typeof fetch
  return {
    fetchImpl,
    get calls() {
      return state.calls
    },
  } as unknown as { fetchImpl: typeof fetch; calls: number }
}

// ── 失败重试谓词（纯函数，先固定语义） ────────────────────────────────────

describe("isRetriableL1Failure", () => {
  const r = (over: Partial<BatchResult>): BatchResult => ({ id: "a", index: 0, ok: false, attempts: 1, elapsed_ms: 0, ...over })
  test("传输类失败可重试", () => {
    expect(isRetriableL1Failure(r({ error: "请求失败：fetch failed" }))).toBe(true)
    expect(isRetriableL1Failure(r({ error: "请求中止或超时（30000 ms）：aborted" }))).toBe(true)
    expect(isRetriableL1Failure(r({ error: "HTTP 503: upstream busy" }))).toBe(true)
    expect(isRetriableL1Failure(r({ error: "HTTP 429: too many requests" }))).toBe(true)
  })
  test("模型不调工具 / 结构化不过：不重试（重试只会再付一次生成成本）", () => {
    expect(isRetriableL1Failure(r({ error: "模型未调用输出工具 submit_result（已提醒 3 次）", tool_call_missing: true }))).toBe(false)
    expect(isRetriableL1Failure(r({ error: "输出工具参数不合法", json_errors: ["label 不是枚举值"] }))).toBe(false)
  })
  test("成功、非暂停类 4xx：不重试", () => {
    expect(isRetriableL1Failure(r({ ok: true }))).toBe(false)
    expect(isRetriableL1Failure(r({ error: "HTTP 400: bad request" }))).toBe(false)
    expect(isRetriableL1Failure(r({}))).toBe(false)
  })
})

// ── schema 信封 ───────────────────────────────────────────────────────────

describe("L1 schema 与信封", () => {
  test("调用方 schema 未含 confidence → 外包分析信封，标签枚举注入 label.enum", () => {
    const business = { type: "object", properties: { label: { type: "string" } }, required: ["label"] }
    const { schema, wrapped } = buildL1Schema(business, LABELS)
    expect(wrapped).toBe(true)
    expect((schema.required as string[]).sort()).toEqual(["confidence", "evidence_index", "reason", "result"])
    const props = schema.properties as Record<string, Record<string, unknown>>
    expect((props.result.properties as Record<string, Record<string, unknown>>).label.enum).toEqual(LABELS)
    const confidence = props.confidence as Record<string, unknown>
    expect(confidence.minimum).toBe(0)
    expect(confidence.maximum).toBe(1)
  })

  test("无 schema 时用标签枚举组缺省业务 schema", () => {
    const { schema, wrapped } = buildL1Schema(undefined, LABELS)
    expect(wrapped).toBe(true)
    const props = schema.properties as Record<string, Record<string, unknown>>
    expect((props.result.properties as Record<string, Record<string, unknown>>).label.enum).toEqual(LABELS)
  })

  test("调用方 schema 自带 confidence → 不再包信封（尊重完整定义）", () => {
    const own = {
      type: "object",
      properties: { label: { type: "string" }, confidence: { type: "number" } },
      required: ["label", "confidence"],
    }
    expect(hasOwnConfidence(own)).toBe(true)
    const { schema, wrapped } = buildL1Schema(own, LABELS)
    expect(wrapped).toBe(false)
    expect(schema.required).toEqual(["label", "confidence"])
    // 仍按调用方给的标签枚举收敛取值空间
    expect((schema.properties as Record<string, Record<string, unknown>>).label.enum).toEqual(LABELS)
    // 未给标签枚举时原样透传（不做任何改写）
    expect(buildL1Schema(own).schema).toBe(own)
  })
})

// ── 提示词 ────────────────────────────────────────────────────────────────

describe("提示词组装", () => {
  test("L1 模板占位符替换（含标签清单）", () => {
    const p = buildL1Prompt({ id: "t1", title: "任务失败", features: "exit 1" }, { labelEnum: LABELS })
    expect(p).toContain("【条目】t1 / 任务失败")
    expect(p).toContain("exit 1")
    expect(p).toContain("代码退出 | 调度")
    expect(p).toContain("置信度填 0")
  })

  test("L2 模板带 L1 初判、证据索引与输出契约，且逐条列全", () => {
    const p = buildL2Prompt(
      [
        { id: "a", title: "A", features: "fa", l1: { ok: true, confidence: 0.3, result: { label: "调度" }, reason: "r1", evidence_index: ["e1"] } },
        { id: "b", features: "fb", l1: { ok: false, confidence: 0, error: "未调用输出工具" } },
      ],
      { labelEnum: LABELS },
    )
    expect(p).toContain("id=a")
    expect(p).toContain("confidence=0.3")
    expect(p).toContain("e1")
    expect(p).toContain("L1 未取得可用结论")
    expect(p).toContain("未调用输出工具")
    expect(p).toContain("证据不足")
    expect(p).toContain('"revised"')
    // id 不得被序号混淄：只给 id=，且明确要求逐字照抄
    expect(p).not.toContain("【条目 1】")
    expect(p).toContain("逐字照抄")
  })
})

// ── 分流规则 ──────────────────────────────────────────────────────────────

describe("分流规则", () => {
  // 证据用真实形态（报错行/退出码）：证据质量下限（缺省 6 字符）会挡住无信息量的短文本
  const ok = (over: Partial<L1Record>): L1Record => ({ ok: true, confidence: 0.9, evidence_index: ["exit 137 at step 4"], ...over })

  test("高置信度 + 有证据 → 采纳", () => {
    expect(classifyL1(ok({ result: { label: "调度" } }), 0.85)).toBe("adopted")
  })

  test("低于阈值 → 进 L2", () => {
    expect(classifyL1(ok({ confidence: 0.5 }), 0.85)).toBe("escalate")
  })

  test("0 置信度（信息不足）→ 必进 L2", () => {
    expect(classifyL1(ok({ confidence: 0 }), 0.85)).toBe("escalate")
  })

  test("证据索引为空 → 进 L2（证据不足=不可信）", () => {
    expect(classifyL1(ok({ evidence_index: [] }), 0.85)).toBe("escalate")
    expect(classifyL1(ok({ evidence_index: undefined }), 0.85)).toBe("escalate")
  })

  test("弱证据（无信息量的短文本）→ 进 L2，挡住高置信度的错误结论", () => {
    // 实测场景：1.5B 把「任务失败」当证据，conf=1；这类证据无定位价值
    expect(classifyL1(ok({ confidence: 1, evidence_index: ["任务失败"], result: { label: "调度" } }), 0.85)).toBe("escalate")
    // 真实证据（报错行）即使很短也远超阈值
    expect(classifyL1(ok({ confidence: 0.9, evidence_index: ["exit 137"] }), 0.85)).toBe("adopted")
    // 多条里只要有一条够长即算有效
    expect(classifyL1(ok({ confidence: 0.9, evidence_index: ["failed", "torch.cuda.OutOfMemoryError"] }), 0.85)).toBe("adopted")
  })

  test("min_evidence_chars=0 可关闭该检查（兼容旧行为）", () => {
    expect(classifyL1(ok({ confidence: 1, evidence_index: ["任务失败"] }), 0.85, undefined, 0)).toBe("adopted")
  })

  test("未取到结论（未调用工具/解析失败）→ 强制进 L2", () => {
    expect(classifyL1({ ok: false, confidence: 0, tool_call_missing: true }, 0.85)).toBe("escalate")
  })

  test("白名单标签直接采纳，不看置信度", () => {
    expect(classifyL1(ok({ confidence: 0.1, evidence_index: [], result: { label: "未知" } }), 0.85, ["未知"])).toBe("adopted")
  })
})

describe("L1 产出 → 记录", () => {
  const batch = (over: Record<string, unknown>) =>
    ({ id: "x", index: 0, ok: true, attempts: 1, elapsed_ms: 1, ...over }) as never

  test("信封形态：result/confidence/reason/evidence_index 归位", () => {
    const rec = toL1Record(
      batch({ json: { result: { label: "网络" }, confidence: 0.9, reason: "r", evidence_index: ["e"] } }),
      true,
    )
    expect(rec).toMatchObject({ ok: true, confidence: 0.9, result: { label: "网络" }, reason: "r" })
  })

  test("置信度越界被夹取；缺 confidence 记失败", () => {
    expect(toL1Record(batch({ json: { result: {}, confidence: 3, reason: "", evidence_index: [] } }), true).confidence).toBe(1)
    const bad = toL1Record(batch({ json: { result: {} } }), true)
    expect(bad.ok).toBe(false)
    expect(bad.error).toContain("confidence")
  })

  test("未调用输出工具 → 失败并带标记", () => {
    const rec = toL1Record(batch({ ok: false, error: "模型未调用输出工具 submit_result（已提醒 3 次）", tool_call_missing: true, tool_reminders_used: 3 }), true)
    expect(rec.ok).toBe(false)
    expect(rec.tool_call_missing).toBe(true)
    expect(rec.tool_reminders_used).toBe(3)
  })

  test("自带 confidence 的调用方 schema：整个对象作为业务结果", () => {
    const rec = toL1Record(batch({ json: { label: "调度", confidence: 0.7 } }), false)
    expect(rec.result).toEqual({ label: "调度", confidence: 0.7 })
  })
})

describe("L2 输出解析", () => {
  test("标准形态 {results:[...]}", () => {
    const { results } = parseL2Output(
      '{"results":[{"id":"a","result":{"label":"网络"},"confidence":0.9,"reason":"r","evidence_chain":[{"tool":"query_log","finding":"连接超时"}],"revised":true,"action":"修正"}]}',
    )
    const a = results.get("a")!
    expect(a.confidence).toBe(0.9)
    expect(a.revised).toBe(true)
    expect(a.action).toBe("修正")
    expect(a.evidence_chain).toEqual([{ tool: "query_log", finding: "连接超时" }])
  })

  test("容错：围栏代码块与裸数组", () => {
    const { results } = parseL2Output('```json\n[{"id":"a","result":{},"confidence":0.5,"action":"证据不足"}]\n```')
    expect(results.get("a")?.action).toBe("证据不足")
  })

  test("无 id 条目 / 非 JSON → 报错而不抛异常", () => {
    expect(parseL2Output('{"results":[{"confidence":1}]}').error).toContain("不匹配")
    expect(parseL2Output("我看不出来").error).toContain("不是可解析的 JSON")
  })

  test("位置对齐兜底：模型改写了 id 但条数一致时按顺序回填", () => {
    const { results, error } = parseL2Output(
      '{"results":[{"id":"条目 1","result":{"label":"OOM"},"confidence":0.9},{"id":"条目 2","result":{"label":"网络问题"},"confidence":0.8}]}',
      ["t-1001", "t-1002"],
    )
    expect(error).toBeUndefined()
    expect(results.get("t-1001")?.confidence).toBe(0.9)
    expect((results.get("t-1002")?.result as Record<string, unknown>).label).toBe("网络问题")
  })

  test("有条目 id 命中时不做位置对齐（避免误配）", () => {
    const { results } = parseL2Output('{"results":[{"id":"t-1002","result":{"label":"网络问题"},"confidence":0.8}]}', ["t-1001", "t-1002"])
    expect([...results.keys()]).toEqual(["t-1002"])
  })

  test("id 完全不匹配且条数不一致 → 报错（不猜）", () => {
    const { error } = parseL2Output('{"results":[{"id":"x","result":{},"confidence":1}]}', ["t-1001", "t-1002"])
    expect(error).toContain("不匹配")
  })
})

describe("L1 输出预算（max_tokens）", () => {
  test("缺省 32768——不是 300（300 会因预算不够截断工具参数，整批报「参数不是合法 JSON」）", () => {
    expect(TRIAGE_DEFAULT_L1_MAX_TOKENS).toBe(32768)
    expect(defaultL1MaxTokens({})).toBe(32768)
    expect(defaultL1MaxTokens(undefined)).toBe(32768)
  })

  test("`GEBAI_TRIAGE_L1_MAX_TOKENS` 可全局覆写；非法值回落缺省", () => {
    expect(defaultL1MaxTokens({ GEBAI_TRIAGE_L1_MAX_TOKENS: "8000" })).toBe(8000)
    expect(defaultL1MaxTokens({ GEBAI_TRIAGE_L1_MAX_TOKENS: "0" })).toBe(32768)
    expect(defaultL1MaxTokens({ GEBAI_TRIAGE_L1_MAX_TOKENS: "abc" })).toBe(32768)
    expect(defaultL1MaxTokens({ GEBAI_TRIAGE_L1_MAX_TOKENS: "  " })).toBe(32768)
  })

  test("接口/工具参数优先于环境变量（notes 里能看到实际用的值）", async () => {
    let seen: number | undefined
    const fetchImpl = (async (_i: unknown, init?: RequestInit) => {
      const body = JSON.parse(String(init?.body ?? "{}")) as { max_tokens?: number }
      seen = body.max_tokens
      return toolReply({ result: { label: "无异常" }, confidence: 0.95, reason: "r", evidence_index: ["exit 0"] })
    }) as unknown as typeof fetch
    const summary = await runTriage({
      user: "tester",
      jobId: "max-tokens",
      jobDir: tempJobDir("maxtok"),
      items: [{ id: "a", features: "fa" }],
      labelEnum: LABELS,
      l1: { kind: "local", baseUrl: "http://maxtok", fetchImpl, maxTokens: 4096 },
      env: { GEBAI_TRIAGE_L1_MAX_TOKENS: "9000" },
    })
    expect(seen).toBe(4096) // 显式参数赢
    expect(summary.notes.join(" ")).toContain("单条输出上限 4096 token")
  })
})

describe("缺省任务目录", () => {
  test("用户级路径可预测", () => {
    expect(defaultJobDir("/home/gebai", "admin", "t1").replaceAll("\\", "/")).toBe("/home/gebai/users/admin/triage/t1")
  })
})

// ── 保留策略清理：异步版与时间预算 ───────────────────────────────

/** 造 n 个 job 目录，mtime 依次递增（越后面的越新）。 */
function makeJobDirs(root: string, n: number): string[] {
  const dirs: string[] = []
  const base = 1_600_000_000_000
  for (let i = 0; i < n; i++) {
    const d = join(root, `triage-${String(i).padStart(5, "0")}`)
    mkdirSync(d, { recursive: true })
    writeFileSync(join(d, "job.json"), "{}", "utf-8")
    const t = (base + i * 1000) / 1000
    utimesSync(d, t, t)
    utimesSync(join(d, "job.json"), t, t)
    dirs.push(d)
  }
  return dirs
}

describe("pruneOldJobDirsAsync：异步清理与时间预算", () => {
  test("预算缺省与解析（非法/0 语义）", () => {
    expect(pruneBudgetMs(undefined)).toBe(TRIAGE_DEFAULT_PRUNE_BUDGET_MS)
    expect(pruneBudgetMs({})).toBe(TRIAGE_DEFAULT_PRUNE_BUDGET_MS)
    expect(pruneBudgetMs({ GEBAI_TRIAGE_PRUNE_BUDGET_MS: "500" })).toBe(500)
    // 0 是有效值（= 不限），不能被当成非法回落缺省
    expect(pruneBudgetMs({ GEBAI_TRIAGE_PRUNE_BUDGET_MS: "0" })).toBe(0)
    expect(pruneBudgetMs({ GEBAI_TRIAGE_PRUNE_BUDGET_MS: "abc" })).toBe(TRIAGE_DEFAULT_PRUNE_BUDGET_MS)
    expect(pruneBudgetMs({ GEBAI_TRIAGE_PRUNE_BUDGET_MS: "-5" })).toBe(TRIAGE_DEFAULT_PRUNE_BUDGET_MS)
  })

  test("与同步版行为一致：条数上限按旧→新删", async () => {
    const root = mkdtempSync(join(tmpdir(), "triage-prune-async-"))
    try {
      makeJobDirs(root, 10)
      const { removed, truncated } = await pruneOldJobDirsAsync(root, 0, { keepAtMost: 4 })
      expect(removed).toBe(6)
      expect(truncated).toBe(false)
      // 剩下的是最后 4 个（最新的）
      const left = readdirSync(root).sort()
      expect(left).toEqual(["triage-00006", "triage-00007", "triage-00008", "triage-00009"])
    } finally {
      rmSync(root, { recursive: true, force: true })
    }
  })

  test("天数维度：超期删除", async () => {
    const root = mkdtempSync(join(tmpdir(), "triage-prune-days-"))
    try {
      makeJobDirs(root, 5)
      // now 设到最后一个目录之后 40 天 → 全部超期
      const now = 1_600_000_000_000 + 5 * 1000 + 40 * 86400_000
      const { removed } = await pruneOldJobDirsAsync(root, 7, { now })
      expect(removed).toBe(5)
      expect(readdirSync(root)).toHaveLength(0)
    } finally {
      rmSync(root, { recursive: true, force: true })
    }
  })

  test("★ 预算 0 = 完全不清（不是“不限”）：防误配把事件循环堵死", async () => {
    const root = mkdtempSync(join(tmpdir(), "triage-prune-budget0-"))
    try {
      makeJobDirs(root, 40)
      const { removed, truncated } = await pruneOldJobDirsAsync(root, 0, { keepAtMost: 1, budgetMs: 0 })
      expect(removed).toBe(0)
      expect(truncated).toBe(false)
      expect(readdirSync(root)).toHaveLength(40)
    } finally {
      rmSync(root, { recursive: true, force: true })
    }
  })

  test("★ 预算极紧：删多少算多少，但绝不丢目录、不谎报", async () => {
    const root = mkdtempSync(join(tmpdir(), "triage-prune-tight-"))
    try {
      makeJobDirs(root, 40)
      // 1ms 预算。注意：**断言只能验行为契约，不能验机器速度**——
      // 缓存热时 1ms 也可能把 40 个删完，所以不断言“一定没删完”。
      const { removed, truncated } = await pruneOldJobDirsAsync(root, 0, { keepAtMost: 1, budgetMs: 1 })
      const left = readdirSync(root).length
      // ① 守恒：删掉的 + 剩下的 = 全部（没有任何目录无故消失）
      expect(removed + left).toBe(40)
      // ② 一致性：报 truncated 就一定是没清完（还剩不止 keepAtMost 个）
      if (truncated) expect(left).toBeGreaterThan(1)
      // ③ 没报 truncated 就一定是真清完了
      if (!truncated) expect(left).toBe(1)
    } finally {
      rmSync(root, { recursive: true, force: true })
    }
  })

  test("空目录 / 不存在的根：不抛错、当没清", async () => {
    const root = mkdtempSync(join(tmpdir(), "triage-prune-empty-"))
    try {
      expect((await pruneOldJobDirsAsync(root, 7, { keepAtMost: 10 })).removed).toBe(0)
      const missing = join(root, "nope")
      expect(await pruneOldJobDirsAsync(missing, 7, { keepAtMost: 10 })).toEqual({ removed: 0, truncated: false })
    } finally {
      rmSync(root, { recursive: true, force: true })
    }
  })
})

// ── 端到端（mock L1 端点 + mock L2 执行器） ─────────────────────────────────

describe("两级研判端到端", () => {
  test("分流 + L2 兜底 + 修正统计 + 落盘", async () => {
    const jobDir = tempJobDir("e2e")
    const l1 = l1Fetch({
      good: () => toolReply({ result: { label: "代码退出" }, confidence: 0.92, reason: "日志含 exit 1", evidence_index: ["exit 1 at step 4"] }),
      low: () => toolReply({ result: { label: "调度" }, confidence: 0.4, reason: "疑似", evidence_index: ["pending"] }),
      zero: () => toolReply({ result: { label: "未知" }, confidence: 0, reason: "信息不足：缺时间线", evidence_index: [] }),
      bad: () => textReply("我觉得是网络问题"),
    })

    const l2Prompts: string[] = []
    const summary = await runTriage({
      user: "tester",
      jobId: "e2e",
      jobDir,
      items: [
        { id: "good", features: "命令 exit 1" },
        { id: "low", features: "状态卡在 pending" },
        { id: "zero", features: "只有一行报错" },
        { id: "bad", features: "连接失败" },
      ],
      labelEnum: LABELS,
      l1: { kind: "local", baseUrl: "http://l1", fetchImpl: l1.fetchImpl, reminders: 1 },
      threshold: 0.85,
      l2: {
        runner: async ({ prompt }) => {
          l2Prompts.push(prompt)
          return JSON.stringify({
            results: [
              { id: "low", result: { label: "调度" }, confidence: 0.95, reason: "查到队列阻塞", evidence_chain: [{ tool: "query_job", finding: "queue=blocked" }], revised: false, action: "采纳" },
              { id: "zero", result: { label: "网络" }, confidence: 0.8, reason: "查到连接超时", evidence_chain: [{ tool: "query_log", finding: "timeout" }], revised: true, action: "修正" },
              { id: "bad", result: { label: "网络" }, confidence: 0.9, reason: "日志确证", evidence_chain: [{ tool: "query_log", finding: "conn reset" }], revised: false, action: "采纳" },
            ],
          })
        },
        batchSize: 5,
        model: "big-model",
      },
    })

    expect(summary.total).toBe(4)
    expect(summary.adopted).toBe(1)
    expect(summary.escalated).toBe(3)
    expect(summary.reviewed).toBe(3)
    expect(summary.revised).toBe(1)
    expect(summary.failed).toBe(0)
    expect(summary.pending_review).toBe(0)

    const byId = new Map(summary.results.map((r) => [r.id, r]))
    expect(byId.get("good")).toMatchObject({ layer: "L1", ok: true, confidence: 0.92 })
    expect(byId.get("good")?.evidence_index).toEqual(["exit 1 at step 4"])
    expect(byId.get("low")).toMatchObject({ layer: "L2", ok: true, action: "采纳", model: "big-model" })
    expect(byId.get("zero")).toMatchObject({ layer: "L2", revised: true, action: "修正" })
    expect(byId.get("zero")?.evidence_chain?.[0]).toEqual({ tool: "query_log", finding: "timeout" })
    // L1 初判被完整保留，便于校准对比
    expect(byId.get("zero")?.l1?.confidence).toBe(0)
    expect(byId.get("bad")?.l1?.tool_call_missing).toBe(true)

    // L2 提示词确实带上了三条待精审条目
    expect(l2Prompts.length).toBe(1)
    expect(l2Prompts[0]).toContain("待复核条目 id=low")
    expect(l2Prompts[0]).toContain("信息不足：缺时间线")

    // 落盘：一行一条的干净快照
    const rows = readFileSync(join(jobDir, "results.jsonl"), "utf-8").trim().split("\n").map((l) => JSON.parse(l))
    expect(rows.length).toBe(4)
    expect(readFileSync(join(jobDir, "items.jsonl"), "utf-8").trim().split("\n").length).toBe(4)
    const job = JSON.parse(readFileSync(join(jobDir, "job.json"), "utf-8"))
    expect(job.state).toBe("done")
    expect(job.summary.reviewed).toBe(3)
    expect(job.options.l2.enabled).toBe(true)
  })

  test("上升但未注入执行器：低置信度条目如实标记待精审，不谎报成功", async () => {
    const jobDir = tempJobDir("nol2")
    const l1 = l1Fetch({ a: () => toolReply({ result: { label: "调度" }, confidence: 0.2, reason: "疑似", evidence_index: ["x"] }) })
    const summary = await runTriage({
      user: "tester",
      jobId: "nol2",
      jobDir,
      items: [{ id: "a", features: "f" }],
      labelEnum: LABELS,
      l1: { kind: "local", baseUrl: "http://l1", fetchImpl: l1.fetchImpl },
    })
    expect(summary.adopted).toBe(0)
    expect(summary.escalated).toBe(1)
    expect(summary.pending_review).toBe(1)
    const r = summary.results[0]
    expect(r.ok).toBe(false)
    expect(r.error).toContain("待精审")
    expect(summary.notes.join(" ")).toContain("未注入精审执行器")
  })

  test("escalate=false：低置信度结论按小模型原样输出（不上升、不标失败）", async () => {
    const jobDir = tempJobDir("noesc")
    const l1 = l1Fetch({ a: () => toolReply({ result: { label: "调度" }, confidence: 0.2, reason: "只有部分线索", evidence_index: ["queue=blocked"] }) })
    const summary = await runTriage({
      user: "tester",
      jobId: "noesc",
      jobDir,
      items: [{ id: "a", features: "f" }],
      labelEnum: LABELS,
      l1: { kind: "local", baseUrl: "http://l1", fetchImpl: l1.fetchImpl },
      escalate: false, // 不注入 l2：只跑小模型
    })
    // 结论按原样输出：置信度如实偏低，但已定案（不待精审、不计失败）
    expect(summary.adopted).toBe(1)
    expect(summary.pending_review).toBe(0)
    expect(summary.failed).toBe(0)
    const r = summary.results[0]
    expect(r.ok).toBe(true)
    expect(r.layer).toBe("L1")
    expect(r.confidence).toBe(0.2)
    expect(r.result).toEqual({ label: "调度" })
    expect(summary.notes.join(" ")).toContain("按小模型原样输出")
  })

  test("maxItems 限制精审条数，其余标记待精审", async () => {
    const jobDir = tempJobDir("max")
    const l1 = l1Fetch({
      a: () => toolReply({ result: { label: "调度" }, confidence: 0.1, reason: "x", evidence_index: ["e"] }),
      b: () => toolReply({ result: { label: "调度" }, confidence: 0.1, reason: "x", evidence_index: ["e"] }),
    })
    const summary = await runTriage({
      user: "tester",
      jobId: "max",
      jobDir,
      items: [
        { id: "a", features: "fa" },
        { id: "b", features: "fb" },
      ],
      l1: { kind: "local", baseUrl: "http://l1", fetchImpl: l1.fetchImpl },
      l2: {
        maxItems: 1,
        runner: async () =>
          JSON.stringify({ results: [{ id: "a", result: { label: "调度" }, confidence: 0.9, reason: "ok", evidence_chain: [], action: "采纳" }] }),
      },
    })
    expect(summary.escalated).toBe(2)
    expect(summary.reviewed).toBe(1)
    expect(summary.pending_review).toBe(1)
    expect(summary.notes.join(" ")).toContain("maxItems")
  })

  test("L2 执行失败：该条如实失败，且不影响已采纳条目", async () => {
    const jobDir = tempJobDir("l2fail")
    const l1 = l1Fetch({
      a: () => toolReply({ result: { label: "代码退出" }, confidence: 0.9, reason: "r", evidence_index: ["exit 1 at step 4"] }),
      b: () => toolReply({ result: { label: "调度" }, confidence: 0.3, reason: "r", evidence_index: ["queue=blocked"] }),
    })
    const summary = await runTriage({
      user: "tester",
      jobId: "l2fail",
      jobDir,
      items: [
        { id: "a", features: "fa" },
        { id: "b", features: "fb" },
      ],
      l1: { kind: "local", baseUrl: "http://l1", fetchImpl: l1.fetchImpl },
      l2: { runner: async () => "模型没按格式回" },
    })
    expect(summary.adopted).toBe(1)
    expect(summary.failed).toBe(1)
    const b = summary.results.find((r) => r.id === "b")!
    expect(b.ok).toBe(false)
    expect(b.error).toContain("精审未返回")
    expect(summary.notes.join(" ")).toContain("不是可解析的 JSON")
  })

  test("断点续跑：同 job_id 复用已有 L1 结果，不重复请求", async () => {
    const jobDir = tempJobDir("resume")
    const spec = { a: () => toolReply({ result: { label: "代码退出" }, confidence: 0.95, reason: "r", evidence_index: ["exit 1 at step 4"] }) }
    const first = l1Fetch(spec)
    const opts = (fetchImpl: typeof fetch): TriageOptions => ({
      user: "tester",
      jobId: "resume",
      jobDir,
      items: [{ id: "a", features: "fa" }],
      labelEnum: LABELS,
      l1: { kind: "local", baseUrl: "http://l1", fetchImpl },
    })
    const s1 = await runTriage(opts(first.fetchImpl))
    expect(s1.adopted).toBe(1)
    expect(first.calls).toBe(1)

    const second = l1Fetch(spec)
    const s2 = await runTriage(opts(second.fetchImpl))
    expect(second.calls).toBe(0) // 命中 l1.jsonl 缓存
    expect(s2.adopted).toBe(1)
    expect(s2.notes.join(" ")).toContain("断点续跑")
  })
})

// ── 结果落盘顺序（断点续跑/长任务 tail 的语义基础） ─────────────────────

describe("结果落盘顺序", () => {
  test("条目乱序完成，results.jsonl 仍按输入顺序（续跑与 tail 都好读）", async () => {
    const jobDir = tempJobDir("order")
    // a 最慢、c 最快：完成顺序 c → b → a，但落盘必须是 a → b → c
    const delays: Record<string, number> = { a: 30, b: 8, c: 1 }
    const fetchImpl = (async (_i: unknown, init?: RequestInit) => {
      const body = JSON.parse(String(init?.body ?? "{}")) as { messages?: Array<{ content: string }> }
      const text = body.messages?.map((m) => m.content).join("\n") ?? ""
      const id = ["a", "b", "c"].find((x) => text.includes(`【条目】${x}`)) ?? "c"
      await new Promise((r) => setTimeout(r, delays[id] ?? 0))
      return toolReply({ result: { label: "代码退出" }, confidence: 0.95, reason: "r", evidence_index: ["exit 1 at step 4"] })
    }) as unknown as typeof fetch

    const summary = await runTriage({
      user: "tester",
      jobId: "order",
      jobDir,
      items: [
        { id: "a", features: "fa" },
        { id: "b", features: "fb" },
        { id: "c", features: "fc" },
      ],
      labelEnum: LABELS,
      l1: { kind: "local", baseUrl: "http://l1", fetchImpl, concurrency: 3 },
    })
    expect(summary.adopted).toBe(3)
    const rows = readFileSync(join(jobDir, "results.jsonl"), "utf-8").trim().split("\n").map((l) => JSON.parse(l).id)
    expect(rows).toEqual(["a", "b", "c"])
  })
})

// ── 全局公平闸门（小任务不被大任务饿死） ──────────────────────────────────

describe("L1 全局公平闸门", () => {
  /** 带延迟的 L1 端点替身：记录**实际在途峰值**，用于断言全局上限真的生效。 */
  function delayedL1(delayMs: number): { fetchImpl: typeof fetch; peak: () => number; calls: () => number } {
    let inflight = 0
    let peak = 0
    let calls = 0
    const fetchImpl = (async (_i: unknown, init?: RequestInit) => {
      calls++
      inflight++
      peak = Math.max(peak, inflight)
      const body = JSON.parse(String(init?.body ?? "{}")) as { messages?: Array<{ content: string }> }
      const text = body.messages?.map((m) => m.content).join("\n") ?? ""
      const m = /【条目】(\S+)/.exec(text)
      const id = m?.[1] ?? "x"
      await new Promise((r) => setTimeout(r, delayMs))
      inflight--
      return toolReply({ result: { label: "代码退出" }, confidence: 0.95, reason: "r", evidence_index: ["exit 1 at step 4"], id })
    }) as unknown as typeof fetch
    return { fetchImpl, peak: () => peak, calls: () => calls }
  }

  const items = (n: number, prefix: string): Array<{ id: string; features: string }> =>
    Array.from({ length: n }, (_, i) => ({ id: `${prefix}${i}`, features: `f${i}` }))

  test("两个任务共用一个端点：全局在途不超过上限（不相加）", async () => {
    const ep = delayedL1(20)
    const opts = (jobId: string, baseUrl: string, ids: Array<{ id: string; features: string }>): TriageOptions => ({
      user: "tester",
      jobId,
      jobDir: tempJobDir(jobId),
      items: ids,
      labelEnum: LABELS,
      l1: { kind: "local", baseUrl, fetchImpl: ep.fetchImpl, concurrency: 4 },
    })
    // 两个 job 共用**同一端点**（同一 baseUrl）→ 共享闸门
    const url = "http://gate-shared"
    const [sa, sb] = await Promise.all([
      runTriage(opts("gateA", url, items(6, "a"))),
      runTriage(opts("gateB", url, items(6, "b"))),
    ])
    expect(sa.adopted + sb.adopted).toBe(12)
    expect(ep.peak()).toBeLessThanOrEqual(4) // 4（不是 8）：跨任务共享额度
    expect(`${sa.notes.join(" ")} ${sb.notes.join(" ")}`).toContain("与同端点其他任务共享在途额度")
  })

  test("闸门上限可显式指定（GEBAI_TRIAGE_L1_GATE / l1_gate）", async () => {
    const ep = delayedL1(10)
    const summary = await runTriage({
      user: "tester",
      jobId: "gate-cap",
      jobDir: tempJobDir("gatecap"),
      items: items(5, "c"),
      labelEnum: LABELS,
      l1: { kind: "local", baseUrl: "http://gate-cap", fetchImpl: ep.fetchImpl, concurrency: 5 },
      env: { GEBAI_TRIAGE_L1_GATE: "2" },
    })
    expect(summary.adopted).toBe(5)
    expect(ep.peak()).toBeLessThanOrEqual(2)
    expect(summary.notes.join(" ")).toContain("全局在途上限 2")
  })

  test("并发缺省按端点类型：远程 4 / 本机 1（可在 notes 里看到依据）", async () => {
    const ep = delayedL1(1)
    const remote = await runTriage({
      user: "tester",
      jobId: "conc-remote",
      jobDir: tempJobDir("concremote"),
      items: items(3, "r"),
      labelEnum: LABELS,
      l1: { baseUrl: "http://conc-remote", kind: "remote", fetchImpl: ep.fetchImpl },
    })
    expect(remote.notes.join(" ")).toContain("缺省 4（远程）")

    const local = await runTriage({
      user: "tester",
      jobId: "conc-local",
      jobDir: tempJobDir("conclocal"),
      items: items(3, "l"),
      labelEnum: LABELS,
      l1: { baseUrl: "http://conc-local", kind: "local", fetchImpl: ep.fetchImpl },
    })
    expect(local.notes.join(" ")).toContain("缺省 1（本机）")

    const overridden = await runTriage({
      user: "tester",
      jobId: "conc-env",
      jobDir: tempJobDir("concenv"),
      items: items(3, "e"),
      labelEnum: LABELS,
      l1: { baseUrl: "http://conc-env", kind: "local", fetchImpl: ep.fetchImpl },
      env: { GEBAI_TRIAGE_L1_CONCURRENCY: "3" },
    })
    expect(overridden.notes.join(" ")).toContain("缺省 3")
  })

  test("defaultL1Concurrency：kind 缺失时按远程兜底（宁可让本机内部排队，不把远程压成串行）", () => {
    expect(defaultL1Concurrency("remote")).toBe(4)
    expect(defaultL1Concurrency("local")).toBe(1)
    expect(defaultL1Concurrency(undefined)).toBe(4)
  })
})

// ── L1 失败重试（只重试传输类） ───────────────────────────────────────────

describe("L1 失败重试", () => {
  const okReply = () => toolReply({ result: { label: "代码退出" }, confidence: 0.95, reason: "r", evidence_index: ["exit 1 at step 4"] })

  test("传输类失败（5xx）重试一次即成功", async () => {
    const jobDir = tempJobDir("retry-net")
    let calls = 0
    const fetchImpl = (async () => {
      calls++
      if (calls === 1) return jsonResponse({ error: { message: "upstream busy" } }, 503)
      return okReply()
    }) as unknown as typeof fetch
    const summary = await runTriage({
      user: "tester",
      jobId: "retry-net",
      jobDir,
      items: [{ id: "a", features: "fa" }],
      labelEnum: LABELS,
      l1: { kind: "local", baseUrl: "http://retry-net", fetchImpl, retryDelayMs: 1 },
    })
    expect(calls).toBe(2)
    expect(summary.adopted).toBe(1)
    expect(summary.failed).toBe(0)
    expect(summary.notes.join(" ")).toContain("失败重试 1 次")
    expect(JSON.parse(readFileSync(join(jobDir, "l1.jsonl"), "utf-8").trim()).ok).toBe(true)
  })

  test("模型不调输出工具：**不**重试（再跑也是白付一次生成）", async () => {
    let calls = 0
    const fetchImpl = (async () => {
      calls++
      return textReply("我就是不调用工具")
    }) as unknown as typeof fetch
    const summary = await runTriage({
      user: "tester",
      jobId: "retry-tool",
      jobDir: tempJobDir("retrytool"),
      items: [{ id: "a", features: "fa" }],
      labelEnum: LABELS,
      l1: { kind: "local", baseUrl: "http://retry-tool", fetchImpl, reminders: 0, retryDelayMs: 1 },
    })
    expect(calls).toBe(1) // 只调用一次
    expect(summary.escalated).toBe(1) // 如实上升兜底
  })

  test("始终 5xx：重试耗尽后如实失败（不谎报成功）", async () => {
    let calls = 0
    const fetchImpl = (async () => {
      calls++
      return jsonResponse({ error: { message: "boom" } }, 500)
    }) as unknown as typeof fetch
    const summary = await runTriage({
      user: "tester",
      jobId: "retry-exhaust",
      jobDir: tempJobDir("retryexhaust"),
      items: [{ id: "a", features: "fa" }],
      labelEnum: LABELS,
      l1: { kind: "local", baseUrl: "http://retry-exhaust", fetchImpl, retryDelayMs: 1 },
    })
    expect(calls).toBe(2) // 1 + 1 次重试
    expect(summary.escalated).toBe(1)
    expect(summary.results[0].l1?.ok).toBe(false)
  })

  test("l1_retries=0 可关掉重试（旧行为）", async () => {
    let calls = 0
    const fetchImpl = (async () => {
      calls++
      return jsonResponse({ error: { message: "boom" } }, 500)
    }) as unknown as typeof fetch
    const summary = await runTriage({
      user: "tester",
      jobId: "retry-off",
      jobDir: tempJobDir("retryoff"),
      items: [{ id: "a", features: "fa" }],
      labelEnum: LABELS,
      l1: { kind: "local", baseUrl: "http://retry-off", fetchImpl, retries: 0 },
    })
    expect(calls).toBe(1)
    expect(summary.escalated).toBe(1)
  })
})
