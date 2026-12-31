/**
 * 运营看板聚合（DESIGN「用量计量与会话统计」·运营口径）：把各会话的交互统计快照折算成
 * 「日 × 维度」的多维切片，供外部看板（训练系统运营看板等）直接消费。
 *
 * 数据源是 `meta.json` 的 `stats` 快照（写入侧增量维护，见 `session-stats.ts`）——**不回读会话正文**：
 * 逐会话解析正文的代价随历史体量线性增长（实测数十个会话即数十 MB、数百毫秒），而看板要按日/按人/
 * 按子Agent 反复切片，每次刷新扫正文不可接受。
 *
 * 维度归属的近似（都在字段注释里写清，避免下游误读）：
 * - **项目（workspace）**：会话维度的事实是「这个会话用过哪些项目」，而看板要的是「这个项目被问了多少」。
 *   归属规则：取该会话在本区间内**工具调用次数最多**的项目作为它的主项目，再把整场的提问/轮次记到该项目下
 *   （`projects` 只有计数没有时间戳，无法精确到日，故按会话整体归属）。没有项目记录的会话归入「未标注」。
 * - **子Agent（categories）**：`agents` 是跨整个会话的累计计数（无时间戳），因此按会话归属到区间：
 *   只统计**区间内有活动**（`days` 命中）的会话的子Agent 计数。这是跨区间的近似——区间切得越细，
 *   归属误差相对越大；`daily` 与 `turns`/`asks` 这些有日桶的指标不受此近似影响。
 */
import type { SessionStats } from "./session-stats"
import { avgFirstReplySec } from "./session-stats"

/** 单日聚合行（看板时间序列的一格）。 */
export interface OpsDayRow {
  /** 日期（本地时区 `YYYY-MM-DD`）。 */
  date: string
  /** 当日活跃用户数（去重）。 */
  users: number
  /** 当日提问条数。 */
  questions: number
  /** 当日有活动的会话数（去重）。 */
  sessions: number
  /** 当日轮次（assistant 消息条数）。 */
  turns: number
  /** 当日平均首响应秒数（无样本为 null——看板据此断线而非画 0）。 */
  avg_first_response_sec: number | null
  /** 当日子Agent 调用分布（按会话归属，见文件头）。 */
  cats: Array<{ name: string; count: number }>
}

/** 项目（workspace）维度的聚合行。 */
export interface OpsWorkspaceRow {
  workspace: string
  /** 该项目的会话数。 */
  sessions: number
  /** 提问数（按会话主项目归属）。 */
  questions: number
  /** 轮次合计。 */
  turns: number
  /** 单场平均轮次。 */
  avg_turns: number | null
  /** 去重用户数。 */
  users: number
  /** 提问占全量比例。 */
  pct: number | null
}

/** 子Agent 维度聚合行。 */
export interface OpsCategoryRow {
  /** 子Agent 名（工具名前缀）。 */
  name: string
  /** 调用次数。 */
  count: number
  /** 占全部子Agent 调用的比例。 */
  pct: number | null
  /** 区间内使用该子Agent 的会话的平均首响（秒，无样本 null）。 */
  avg_first_response_sec: number | null
}

/** 区间总量与派生指标。 */
export interface OpsTotals {
  /** 活跃用户数（去重）。 */
  users: number
  /** 会话数（去重）。 */
  sessions: number
  /** 提问合计。 */
  questions: number
  /** 轮次合计。 */
  turns: number
  /** 消息条数合计（由各会话 `messageCount` 提供，缺席则按轮次+提问估算）。 */
  messages: number
  /** 平均首响应秒（全部样本加权）。 */
  avg_first_response_sec: number | null
  /** 单场平均轮次。 */
  avg_turns: number | null
  /** 活跃天数（有活动的自然日数）。 */
  active_days: number
}

/** 一个会话的输入（扫描结果，已归一）。 */
export interface OpsSessionInput {
  sessionId: string
  user: string
  /** 会话创建/更新时间（用于无 `days` 数据时的兜底归属）。 */
  createdAt?: number
  updatedAt?: number
  /** 消息条数（meta 里的 messageCount）。 */
  messageCount?: number
  stats?: SessionStats
}

/** 看板聚合结果（`GET /api/v1/usage/agent-ops`）。 */
export interface OpsSummary {
  from: number
  to: number
  /** 区间总量。 */
  totals: OpsTotals
  /** 逐日走势（区间内每一格都在，空日补 0 行——折线不压缩空白）。 */
  daily: OpsDayRow[]
  /** 按项目（提问数降序）。 */
  by_workspace: OpsWorkspaceRow[]
  /** Top 项目（提问数前 N，与 `by_workspace` 同口径）。 */
  top_workspaces: OpsWorkspaceRow[]
  /** 子Agent 分布（调用数降序）。 */
  categories: OpsCategoryRow[]
  /** 扫描跳过的不可读会话数。 */
  skipped: number
}

/** 日期键 → 当日桶（聚合内部用）。 */
interface DayAcc {
  users: Set<string>
  sessions: Set<string>
  questions: number
  turns: number
  replySumMs: number
  replyN: number
  agents: Map<string, number>
  /** 该日活跃会话的 id（用于按会话归属子Agent 计数）。 */
  sessionIds: Set<string>
}

/** 日期键加减（本地时区；用于补齐空日）。 */
function nextDayKey(key: string): string {
  const [y, m, d] = key.split("-").map(Number)
  const dt = new Date(y!, m! - 1, d!)
  dt.setDate(dt.getDate() + 1)
  const p = (n: number) => String(n).padStart(2, "0")
  return `${dt.getFullYear()}-${p(dt.getMonth() + 1)}-${p(dt.getDate())}`
}

/** 区间内的全部日期键（本地时区，含首尾）。 */
export function dayKeysInRange(from: number, to: number): string[] {
  const p = (n: number) => String(n).padStart(2, "0")
  const start = new Date(from)
  const key = `${start.getFullYear()}-${p(start.getMonth() + 1)}-${p(start.getDate())}`
  const out: string[] = []
  const end = to
  let cur = key
  const MAX = 4000
  while (out.length < MAX) {
    const [y, m, d] = cur.split("-").map(Number)
    const ms = new Date(y!, m! - 1, d!).getTime()
    if (ms >= end) break
    out.push(cur)
    cur = nextDayKey(cur)
  }
  return out
}

/** 会话的主项目（工具调用次数最多者；无记录返回 undefined）。 */
function primaryProject(stats: SessionStats | undefined): string | undefined {
  let best: string | undefined
  let max = 0
  for (const [name, count] of Object.entries(stats?.projects ?? {})) {
    if (count > max || (count === max && best && name.localeCompare(best) < 0)) {
      best = name
      max = count
    }
  }
  return max > 0 ? best : undefined
}

/**
 * 聚合运营看板数据（纯函数：入参是扫描出的会话统计，出参是看板结构）。
 *
 * `topWorkspaces` 控制 Top 项目条数（看板表格通常 5 行）。
 */
export function aggregateOps(sessions: OpsSessionInput[], from: number, to: number, opts: { topWorkspaces?: number; skipped?: number } = {}): OpsSummary {
  const dayKeys = dayKeysInRange(from, to)
  const days = new Map<string, DayAcc>()
  for (const k of dayKeys) {
    days.set(k, { users: new Set(), sessions: new Set(), questions: 0, turns: 0, replySumMs: 0, replyN: 0, agents: new Map(), sessionIds: new Set() })
  }

  const allUsers = new Set<string>()
  const allSessions = new Set<string>()
  let totalQuestions = 0
  let totalTurns = 0
  let totalMessages = 0
  let replySumMs = 0
  let replyN = 0

  // 按项目/按子Agent 的会话级累计（子Agent 计数无时间戳，只能按会话归属区间）
  const workspaceAgg = new Map<string, { sessions: number; questions: number; turns: number; users: Set<string> }>()
  const categoryAgg = new Map<string, { count: number; sessions: Set<string> }>()

  /** 会话在区间内是否有活动（任一日桶落在区间里）。 */
  const activeInRange = (stats: SessionStats | undefined): string[] => {
    const hits: string[] = []
    for (const [k, d] of Object.entries(stats?.days ?? {})) {
      if (!days.has(k)) continue
      if ((d.asks ?? 0) + (d.turns ?? 0) === 0) continue
      hits.push(k)
    }
    return hits
  }

  for (const s of sessions) {
    const stats = s.stats
    const hits = activeInRange(stats)
    if (!hits.length) continue
    const project = primaryProject(stats) ?? "未标注"
    const ws = workspaceAgg.get(project) ?? { sessions: 0, questions: 0, turns: 0, users: new Set<string>() }
    let sessionQuestions = 0
    let sessionTurns = 0

    for (const key of hits) {
      const d = stats!.days[key]!
      const acc = days.get(key)!
      acc.users.add(s.user)
      acc.sessions.add(s.sessionId)
      acc.sessionIds.add(s.sessionId)
      acc.questions += d.asks ?? 0
      acc.turns += d.turns ?? 0
      acc.replySumMs += d.replySumMs ?? 0
      acc.replyN += d.replyN ?? 0
      sessionQuestions += d.asks ?? 0
      sessionTurns += d.turns ?? 0
      allUsers.add(s.user)
      allSessions.add(s.sessionId)
      totalQuestions += d.asks ?? 0
      totalTurns += d.turns ?? 0
      replySumMs += d.replySumMs ?? 0
      replyN += d.replyN ?? 0
    }
    // 子Agent：只统计区间内有活动的会话（`agents` 是会话级累计，无时间戳）
    for (const [name, count] of Object.entries(stats!.agents ?? {})) {
      if (count <= 0) continue
      const cat = categoryAgg.get(name) ?? { count: 0, sessions: new Set<string>() }
      cat.count += count
      cat.sessions.add(s.sessionId)
      categoryAgg.set(name, cat)
      for (const key of hits) {
        const acc = days.get(key)!
        // 按该日的轮次占比分摊（无轮次则整份记在首日）：日粒度上不重复计总量
        const share = sessionTurns > 0 ? ((stats!.days[key]!.turns ?? 0) / sessionTurns) * count : key === hits[0] ? count : 0
        if (share <= 0) continue
        acc.agents.set(name, (acc.agents.get(name) ?? 0) + share)
      }
    }

    ws.sessions += 1
    ws.questions += sessionQuestions
    ws.turns += sessionTurns
    ws.users.add(s.user)
    workspaceAgg.set(project, ws)
    totalMessages += s.messageCount ?? sessionQuestions + sessionTurns
  }

  const daily: OpsDayRow[] = dayKeys.map((key) => {
    const acc = days.get(key)!
    return {
      date: key,
      users: acc.users.size,
      questions: acc.questions,
      sessions: acc.sessions.size,
      turns: acc.turns,
      avg_first_response_sec: acc.replyN > 0 ? round1(acc.replySumMs / acc.replyN / 1000) : null,
      // 分摊后不足 0.5 次的不入日榜（取整为 0 的行只会让看板出现「0 次的子Agent」这一噪声）
      cats: [...acc.agents.entries()]
        .map(([name, v]) => ({ name, count: Math.round(v) }))
        .filter((c) => c.count > 0)
        .sort((a, b) => b.count - a.count || a.name.localeCompare(b.name)),
    }
  })

  const pctOf = (v: number) => (totalQuestions > 0 ? round4(v / totalQuestions) : null)
  const byWorkspace: OpsWorkspaceRow[] = [...workspaceAgg.entries()]
    .map(([workspace, v]) => ({
      workspace,
      sessions: v.sessions,
      questions: v.questions,
      turns: v.turns,
      avg_turns: v.sessions > 0 ? round2(v.turns / v.sessions) : null,
      users: v.users.size,
      pct: pctOf(v.questions),
    }))
    .sort((a, b) => b.questions - a.questions || a.workspace.localeCompare(b.workspace))

  const totalCat = [...categoryAgg.values()].reduce((a, v) => a + v.count, 0)
  const categories: OpsCategoryRow[] = [...categoryAgg.entries()]
    .map(([name, v]) => {
      // 使用该子Agent 的会话的平均首响（会话级样本加权）
      let sum = 0
      let n = 0
      for (const sid of v.sessions) {
        const st = sessions.find((x) => x.sessionId === sid)?.stats
        if (!st) continue
        sum += st.replySumMs
        n += st.replyN
      }
      return {
        name,
        count: v.count,
        pct: totalCat > 0 ? round4(v.count / totalCat) : null,
        avg_first_response_sec: n > 0 ? round1(sum / n / 1000) : null,
      }
    })
    .sort((a, b) => b.count - a.count || a.name.localeCompare(b.name))

  return {
    from,
    to,
    totals: {
      users: allUsers.size,
      sessions: allSessions.size,
      questions: totalQuestions,
      turns: totalTurns,
      messages: totalMessages,
      avg_first_response_sec: replyN > 0 ? round1(replySumMs / replyN / 1000) : null,
      avg_turns: allSessions.size > 0 ? round2(totalTurns / allSessions.size) : null,
      active_days: daily.filter((d) => d.questions + d.turns > 0).length,
    },
    daily,
    by_workspace: byWorkspace,
    top_workspaces: byWorkspace.slice(0, opts.topWorkspaces ?? 5),
    categories,
    skipped: opts.skipped ?? 0,
  }
}

/** 一位小数（秒）。 */
function round1(v: number): number {
  return Math.round(v * 10) / 10
}
/** 两位小数（轮次）。 */
function round2(v: number): number {
  return Math.round(v * 100) / 100
}
/** 四位小数（占比，前端按需转百分比）。 */
function round4(v: number): number {
  return Math.round(v * 10000) / 10000
}

/** 复用：会话平均首响（供外部调用方与内部保持一致口径）。 */
export { avgFirstReplySec }
