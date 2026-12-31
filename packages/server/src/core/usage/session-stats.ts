/**
 * 会话交互统计（DESIGN「用量计量与会话统计」·交互面）：从会话消息流在线累计运营指标，
 * 落到会话元信息层，使「提问量 / 轮次 / 首响应 / 子Agent 分布 / 项目使用」**不必回读 chat.json 正文**即可取到。
 *
 * 为什么必须在写入侧累计：会话正文是单一真相源，但它随会话长度线性增长（实测数十个会话即数十 MB）。
 * 任何"事后聚合"的做法（逐会话解析正文、拉全部会话详情）代价都在正文体量上，而运营看板要按日/按人/
 * 按 Agent 多维切片——每次看板刷新都扫一遍正文是不可接受的。这些指标**全部可由消息流增量推出**，
 * 因此放在写入侧做一次、之后只读元信息（十几毫秒、十几 KB）。
 *
 * 口径（运营看板与前端共用，改动须同步 DESIGN）：
 * - **提问（ask）**：`role=user` 且非引擎注入（`engineNote`）、非子会话存档（`subSession`）、非压缩摘要。
 *   群会话里他人发言带 `speaker`，同样算一次提问（它就是一次人机交互的起点）。
 * - **首响应（first reply）**：一次提问之后**第一条带正文的 assistant 消息**的到达时间差。中间的工具轮与
 *   空文本轮不计——用户感知的"答上来了"是看到文字的那一刻，不是工具在跑的时候。
 *   一次提问只计一个样本；run 结束时仍无回复的提问不计样本（记为未响应），由 `pendingAskAt` 跨 run 保留。
 * - **轮次（turns）**：assistant 消息条数（含工具轮），即"这场对话里模型行动了几次"。
 * - **子Agent 调用**：工具名 `{agent}_` 前缀且该 agent 在本会话装载过 → 计入该 agent（工具前缀是子Agent
 *   命名空间的既定约定，比"按时间窗口归属"精确：同一条消息里并行调用多个子Agent 也能分清）。
 * - **项目使用**：工具调用参数里的 `project` 值（预置项目名/项目根），即"这次动作落在哪个工程上"。
 *
 * 全部计数按**本地时区的自然日**分桶（运营看板的"今天"必须是用户日历上的今天）。
 */
import type { Message } from "@gebai/sdk"

/** 单日交互桶。 */
export interface StatsDay {
  /** 当日提问条数。 */
  asks: number
  /** 当日 assistant 消息条数（轮次）。 */
  turns: number
  /** 当日首响应累计毫秒。 */
  replySumMs: number
  /** 当日首响应样本数。 */
  replyN: number
  /** 当日工具调用次数。 */
  toolCalls?: number
}

/** 会话交互统计（`SessionData.stats`，随 chat.json 持久化；meta.json 有同口径快照供看板零成本读取）。 */
export interface SessionStats {
  /** 累计提问条数。 */
  asks: number
  /** assistant 消息条数（轮次）。 */
  turns: number
  /** 首响应累计毫秒（÷ `replyN` = 平均首响）。 */
  replySumMs: number
  /** 首响应样本数。 */
  replyN: number
  /** 工具调用总次数。 */
  toolCalls: number
  /** 按自然日（本地时区 `YYYY-MM-DD`）分桶；只保留有活动的日子。 */
  days: Record<string, StatsDay>
  /** 子Agent 调用次数（键 = 子Agent 名，由工具名前缀归属）。 */
  agents: Record<string, number>
  /** 模型产出消息数（键 = 消息上记录的模型名）。 */
  models: Record<string, number>
  /** 项目使用次数（键 = 工具调用参数里的 project 值）。 */
  projects: Record<string, number>
  /** 最近一次尚无回复的提问时刻（ms）：跨 run 保留，用于"这次提问还没等到回答"的识别。 */
  pendingAskAt?: number
  /** 增量水位（最后一条已统计消息的 id）：`appendMessage` 据此防重复计数。 */
  watermark?: string
}

/** 空统计。 */
export function emptyStats(): SessionStats {
  return { asks: 0, turns: 0, replySumMs: 0, replyN: 0, toolCalls: 0, days: {}, agents: {}, models: {}, projects: {} }
}

/** 自然日键（本地时区 `YYYY-MM-DD`）。 */
export function dayKey(ms: number): string {
  const d = new Date(ms)
  const p = (n: number) => String(n).padStart(2, "0")
  return `${d.getFullYear()}-${p(d.getMonth() + 1)}-${p(d.getDate())}`
}

/** 取/建当日桶。 */
function dayOf(stats: SessionStats, ms: number): StatsDay {
  const key = dayKey(ms)
  return (stats.days[key] ??= { asks: 0, turns: 0, replySumMs: 0, replyN: 0 })
}

/** 消息是否计为一次用户提问（口径见文件头）。 */
export function isAsk(m: Message): boolean {
  if (m.role !== "user") return false
  if (m.engineNote) return false
  if (m.subSession || m.subAgent) return false
  if (m.compacted) return false
  // 子会话报告合入（role=user + engineNote:"subsession"）已在上面被 engineNote 排除
  return true
}

/** 消息是否为一次「可感知的回复」（assistant 且有正文文本）。 */
export function isReply(m: Message): boolean {
  if (m.role !== "assistant") return false
  if (m.subSession || m.subAgent) return false
  if (m.compacted) return false
  if (typeof m.content === "string") return m.content.trim().length > 0
  // 多模态内容块：有非空文本块才算"看到回复"
  if (!Array.isArray(m.content)) return false
  return (m.content as Array<{ type?: string; text?: string }>).some((b) => b?.type === "text" && String(b.text ?? "").trim().length > 0)
}

/**
 * 工具调用归属的子Agent 名：`{agent}_{tool}` 且 agent 在该会话装载过（未装载返回 undefined）。
 *
 * **必须按最长装载名匹配，不能按首个下划线切分**：子Agent 名本身常带下划线
 * （`train_system`、`storage_audit`、`self_optimize`），按首个 `_` 切出来的是 `train`，
 * 永远匹配不上装载名——归属统计会静默归零。
 */
export function agentOfTool(toolName: string, loaded: ReadonlySet<string>): string | undefined {
  let best: string | undefined
  for (const name of loaded) {
    if (toolName.length <= name.length + 1) continue
    if (!toolName.startsWith(`${name}_`)) continue
    if (!best || name.length > best.length) best = name
  }
  return best
}

/**
 * 把一条消息并入统计（**在线增量**，写入侧调用）。
 *
 * `loadedAgents` 为该会话当前装载的子Agent 名集合：用于把工具调用归属到具体子Agent。
 * 返回是否产生了变更（无变更时调用方可跳过落盘）。
 */
export function applyMessage(stats: SessionStats, m: Message, loadedAgents: ReadonlySet<string>): boolean {
  const at = typeof m.createdAt === "number" && m.createdAt > 0 ? m.createdAt : Date.now()
  if (isAsk(m)) {
    stats.asks += 1
    dayOf(stats, at).asks += 1
    // 仅当上一问还没有被回答时记为待回复（连发多条提问时，首响归属于最早的未答提问）
    stats.pendingAskAt ??= at
  } else if (isReply(m)) {
    stats.turns += 1
    dayOf(stats, at).turns += 1
    if (stats.pendingAskAt !== undefined) {
      const delta = Math.max(0, at - stats.pendingAskAt)
      stats.replySumMs += delta
      stats.replyN += 1
      const d = dayOf(stats, at)
      d.replySumMs += delta
      d.replyN += 1
      stats.pendingAskAt = undefined
    }
  } else if (m.role === "assistant") {
    // 空文本轮（纯工具调用）：不计首响，但算一次"模型行动"
    stats.turns += 1
    dayOf(stats, at).turns += 1
  }
  if (m.model) stats.models[m.model] = (stats.models[m.model] ?? 0) + 1
  const calls = m.toolCalls
  if (calls?.length) {
    stats.toolCalls += calls.length
    const d = dayOf(stats, at)
    d.toolCalls = (d.toolCalls ?? 0) + calls.length
    for (const tc of calls) {
      const agent = agentOfTool(tc.name ?? "", loadedAgents)
      if (agent) stats.agents[agent] = (stats.agents[agent] ?? 0) + 1
      const project = (tc.arguments as Record<string, unknown> | undefined)?.project
      if (typeof project === "string" && project && project.length <= 120) {
        stats.projects[project] = (stats.projects[project] ?? 0) + 1
      }
    }
  }
  stats.watermark = m.id
  return true
}

/**
 * 全量重算（截断/压缩/旧会话首次访问时调用）：从消息列表重建统计。
 *
 * 截断会删掉后缀消息、压缩会把区间替换成一条摘要——增量口径无法"减去"已删除部分的贡献，
 * 而这些操作本身就要读全文并重写正文，顺带重算一次是零边际成本且永远正确的做法。
 *
 * `loadedAgents` 由消息里的 `loadedAgent` 标记重建（装载提示词消息即装载事实，按出现顺序累积）。
 */
export function recomputeStats(messages: Message[], knownAgents?: ReadonlySet<string>): SessionStats {
  const stats = emptyStats()
  const loaded = new Set<string>(knownAgents ?? [])
  for (const m of messages) {
    if (m.loadedAgent) loaded.add(m.loadedAgent)
    applyMessage(stats, m, loaded)
  }
  // 重算后水位指向末条消息
  stats.watermark = messages.length ? messages[messages.length - 1]!.id : undefined
  return stats
}

/** 统计归并（多会话聚合到一行时用；`days`/字典类逐项相加）。 */
export function mergeStats(into: SessionStats, add: SessionStats): SessionStats {
  into.asks += add.asks || 0
  into.turns += add.turns || 0
  into.replySumMs += add.replySumMs || 0
  into.replyN += add.replyN || 0
  into.toolCalls += add.toolCalls || 0
  for (const [k, v] of Object.entries(add.days ?? {})) {
    const cur = (into.days[k] ??= { asks: 0, turns: 0, replySumMs: 0, replyN: 0 })
    cur.asks += v.asks || 0
    cur.turns += v.turns || 0
    cur.replySumMs += v.replySumMs || 0
    cur.replyN += v.replyN || 0
    if (v.toolCalls) cur.toolCalls = (cur.toolCalls ?? 0) + v.toolCalls
  }
  for (const field of ["agents", "models", "projects"] as const) {
    for (const [k, v] of Object.entries(add[field] ?? {})) into[field][k] = (into[field][k] ?? 0) + v
  }
  return into
}

/** 统计归一（旧数据/缺失字段补齐；脏值按 0，防 NaN 扩散到看板）。 */
export function normalizeStats(raw: unknown): SessionStats | undefined {
  if (!raw || typeof raw !== "object") return undefined
  const r = raw as Record<string, unknown>
  const num = (v: unknown) => (typeof v === "number" && Number.isFinite(v) && v > 0 ? v : 0)
  const stats = emptyStats()
  stats.asks = num(r.asks)
  stats.turns = num(r.turns)
  stats.replySumMs = num(r.replySumMs)
  stats.replyN = num(r.replyN)
  stats.toolCalls = num(r.toolCalls)
  if (r.days && typeof r.days === "object") {
    for (const [k, v] of Object.entries(r.days as Record<string, unknown>)) {
      if (!/^\d{4}-\d{2}-\d{2}$/.test(k) || !v || typeof v !== "object") continue
      const d = v as Record<string, unknown>
      stats.days[k] = {
        asks: num(d.asks),
        turns: num(d.turns),
        replySumMs: num(d.replySumMs),
        replyN: num(d.replyN),
        ...(d.toolCalls !== undefined ? { toolCalls: num(d.toolCalls) } : {}),
      }
    }
  }
  for (const field of ["agents", "models", "projects"] as const) {
    const src = r[field]
    if (!src || typeof src !== "object") continue
    for (const [k, v] of Object.entries(src as Record<string, unknown>)) {
      const n = num(v)
      if (n > 0) stats[field][k] = n
    }
  }
  if (typeof r.pendingAskAt === "number" && r.pendingAskAt > 0) stats.pendingAskAt = r.pendingAskAt
  if (typeof r.watermark === "string") stats.watermark = r.watermark
  return stats
}

/** 平均首响应秒（无样本返回 null——前端据此显示「—」而不是 0 秒）。 */
export function avgFirstReplySec(stats: Pick<SessionStats, "replySumMs" | "replyN">): number | null {
  return stats.replyN > 0 ? stats.replySumMs / stats.replyN / 1000 : null
}
