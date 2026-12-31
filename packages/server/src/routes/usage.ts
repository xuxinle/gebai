/** 用量与会话统计路由（DESIGN「用量计量与会话统计」）：
 * - `GET  /api/v1/usage/summary`       区间聚合（趋势/模型/用户/Top 会话 + 费用）
 * - `GET  /api/v1/usage/sessions/:id`  单会话明细（逐轮调用行）
 * - `GET  /api/v1/usage/export`        JSON / CSV 导出
 * - `GET  /api/v1/usage/budget`        预算规则与当前用量
 *
 * 多用户隔离：普通用户只能看自己的用量；管理员可传 `all=1` 看全站分布。
 * 群会话按成员资格放行（与 /sessions/:id 同规则）。
 */
import type { Context } from "hono"
import type { RouteCtx } from "./context"
import { isValidSessionId } from "../core/base/paths"
import { evaluateBudget, KIND_LABELS, parseBudgetRules, BUDGET_ENV, toTotals } from "../core/usage/store"
import { avgFirstReplySec, type SessionStats } from "../core/usage/session-stats"
import type { UsageBucketUnit, UsageEntry } from "../core/usage/types"

/** 默认聚合区间：近 30 天。 */
const DEFAULT_RANGE_DAYS = 30
/** 单次查询允许的最大跨度（天）：防「from=0&to=now」把整站历史一次扫穿。 */
const MAX_RANGE_DAYS = 3660
/** 明细导出上限（行）：CSV 远超此量级已不适合直出，让调用方缩小区间。 */
const MAX_EXPORT_ROWS = 200_000

const DAY_MS = 24 * 3600_000

/** 区间解析：缺省近 30 天；非法/倒置/超跨度的值夹取到合法范围（不报错——看板不该因为时间参数手抖而空白）。 */
function parseRange(fromRaw: string | null, toRaw: string | null): { from: number; to: number } {
  const now = Date.now()
  let to = toRaw ? Number(toRaw) : now
  let from = fromRaw ? Number(fromRaw) : to - DEFAULT_RANGE_DAYS * DAY_MS
  if (!Number.isFinite(to) || to <= 0) to = now
  if (!Number.isFinite(from) || from <= 0) from = to - DEFAULT_RANGE_DAYS * DAY_MS
  if (from >= to) from = to - DAY_MS
  const maxSpan = MAX_RANGE_DAYS * DAY_MS
  if (to - from > maxSpan) from = to - maxSpan
  return { from, to }
}

/** CSV 字段转义：含分隔符/引号/换行时加引号（表格工具都认这套）。 */
function csvCell(v: unknown): string {
  const s = v === undefined || v === null ? "" : String(v)
  return /[",\n\r]/.test(s) ? `"${s.replace(/"/g, '""')}"` : s
}

export function registerUsageRoutes(rc: RouteCtx): void {
  const { app, d } = rc
  const userOf = rc.userOf

  /** 统计能力未启用（嵌入式装配未注入记账器）时就地给出 503 响应；可用时返回 null。
   *  **必须由调用方 return 这个响应**——只调 c.json 不返回会让 Hono 判「Context is not finalized」而 500。 */
  const unavailable = (c: Context): Response | null =>
    d.usage ? null : c.json({ error: "用量统计未启用（未装配 UsageStore）" }, 503)

  /** 是否要求全站视角（仅管理员可放行；普通用户忽略该参数，防越权看到他人用量）。 */
  const wantsAll = (c: { req: { query: (k: string) => string | undefined } }, user: { role?: string }) =>
    c.req.query("all") === "1" && user.role === "admin"

  // 区间聚合（趋势/模型/用户/Top 会话 + 费用估算）
  app.get("/api/v1/usage/summary", async (c) => {
    const unavailableResp = unavailable(c)
    if (unavailableResp) return unavailableResp
    const user = await userOf(c)
    const { from, to } = parseRange(c.req.query("from") ?? null, c.req.query("to") ?? null)
    const bucketRaw = c.req.query("bucket")
    const bucket = bucketRaw === "hour" || bucketRaw === "day" || bucketRaw === "week" || bucketRaw === "month" ? (bucketRaw as UsageBucketUnit) : undefined
    const summary = await d.usage!.summary({
      from,
      to,
      ...(bucket ? { bucket } : {}),
      // 全站视角仅管理员；其余一律收敛到自己名下
      scopeUser: wantsAll(c, user) ? undefined : user.id,
      topSessions: Number(c.req.query("top") ?? 10) || 10,
      withEntries: c.req.query("entries") !== "0",
    })
    return c.json(summary)
  })

  // 运营看板聚合（交互口径）：日 × 维度切片、项目与子Agent 分布。
  // 供外部看板（训练系统运营看板等）直接消费——只读 meta 快照，不回读会话正文。
  app.get("/api/v1/usage/agent-ops", async (c) => {
    const unavailableResp = unavailable(c)
    if (unavailableResp) return unavailableResp
    const user = await userOf(c)
    const { from, to } = parseRange(c.req.query("from") ?? null, c.req.query("to") ?? null)
    const ops = await d.usage!.opsSummary({
      from,
      to,
      scopeUser: wantsAll(c, user) ? undefined : user.id,
      topWorkspaces: Number(c.req.query("top") ?? 5) || 5,
    })
    return c.json(ops)
  })

  // 单会话明细（逐轮调用行，倒序）+ 该会话的交互统计
  app.get("/api/v1/usage/sessions/:id", async (c) => {
    const unavailableResp = unavailable(c)
    if (unavailableResp) return unavailableResp
    const user = await userOf(c)
    const id = c.req.param("id")
    if (!isValidSessionId(id)) return c.json({ error: `invalid session id: ${id}` }, 400)
    const session = await d.store.load(id, user.id)
    // load 已按归属判定（他人会话返回 null）：这里统一按「不存在」响应，不泄漏会话是否存在
    if (!session) return c.json({ error: "会话不存在" }, 404)
    const from = Number(c.req.query("from") ?? 0) || 0
    const to = Number(c.req.query("to") ?? 0) || Number.POSITIVE_INFINITY
    const limit = Number(c.req.query("limit") ?? 500) || 500
    const entries = await d.usage!.readEntries(session.userId, id, { from, ...(Number.isFinite(to) ? { to } : {}), limit })
    const usage = session.usage ?? d.usage!.liveUsage(id)
    const stats: SessionStats | undefined = session.stats
    return c.json({
      sessionId: id,
      name: session.name,
      usage: usage ?? null,
      stats: stats
        ? {
            ...stats,
            avgFirstReplySec: avgFirstReplySec(stats),
            kindLabels: KIND_LABELS,
          }
        : null,
      entries,
    })
  })

  // 导出（JSON / CSV）：区间内逐轮明细或会话汇总
  app.get("/api/v1/usage/export", async (c) => {
    const unavailableResp = unavailable(c)
    if (unavailableResp) return unavailableResp
    const user = await userOf(c)
    const { from, to } = parseRange(c.req.query("from") ?? null, c.req.query("to") ?? null)
    const format = (c.req.query("format") ?? "json").toLowerCase()
    const scope = c.req.query("scope") === "sessions" ? "sessions" : "entries"
    const all = wantsAll(c, user)

    if (scope === "sessions") {
      const summary = await d.usage!.summary({ from, to, scopeUser: all ? undefined : user.id, topSessions: MAX_EXPORT_ROWS })
      const rows = summary.topSessions
      if (format === "csv") {
        const head = ["sessionId", "name", "userId", "updatedAt", "input", "output", "cached", "calls"]
        const body = rows.map((r) => [r.sessionId, r.name, r.userId, new Date(r.updatedAt).toISOString(), r.input, r.output, r.cached, r.calls].map(csvCell).join(","))
        return csvResponse(`${head.join(",")}\n${body.join("\n")}`, `usage-sessions-${from}-${to}.csv`)
      }
      return c.json({ from, to, sessions: rows, totals: summary.totals, ...(summary.cost ? { cost: summary.cost } : {}) })
    }

    // 逐轮明细：需要遍历会话目录（与 summary 共用扫描逻辑，取回区间内全部行）
    const summary = await d.usage!.summary({ from, to, scopeUser: all ? undefined : user.id, topSessions: MAX_EXPORT_ROWS })
    const entries: Array<UsageEntry & { sessionId: string; name: string }> = []
    for (const row of summary.topSessions) {
      if (entries.length >= MAX_EXPORT_ROWS) break
      // **用 row.userId（会话归属人）而不是请求者的 user.id**：`all=1` 的管理员视角下，
      // summary 扫出的是全站会话，而 `store.load(id, 请求者)` 对别人的会话恒返回 null——
      // 结果就是这个分支在非本人会话上一行也导不出（只有表头，看着像“没有数据”）。
      // 访问范围已由 summary 的 scopeUser 圈定（普通用户恒限自己），这里只需按会话真实归属读目录。
      const rows = await d.usage!.readEntries(row.userId, row.sessionId, { from, to, limit: MAX_EXPORT_ROWS - entries.length })
      for (const e of rows) entries.push({ ...e, sessionId: row.sessionId, name: row.name })
    }
    if (format === "csv") {
      const head = ["at", "sessionId", "name", "kind", "model", "modelId", "input", "output", "cached", "total", "measured", "round", "genMs", "stopReason"]
      const body = entries.map((e) =>
        [
          new Date(e.at).toISOString(),
          e.sessionId,
          e.name,
          e.kind,
          e.model,
          e.modelId,
          e.input,
          e.output,
          e.cached,
          e.total,
          e.measured === false ? "0" : "1",
          e.round,
          e.genMs,
          e.stopReason,
        ]
          .map(csvCell)
          .join(","),
      )
      return csvResponse(`${head.join(",")}\n${body.join("\n")}`, `usage-entries-${from}-${to}.csv`)
    }
    return c.json({ from, to, entries, totals: summary.totals, ...(summary.cost ? { cost: summary.cost } : {}) })
  })

  // 预算：读取当前规则与用量（规则来自 GEBAI_USAGE_BUDGET，运行时只读——改配置走环境变量）
  app.get("/api/v1/usage/budget", async (c) => {
    const user = await userOf(c)
    const rules = parseBudgetRules(process.env[BUDGET_ENV])
    if (!rules.length) return c.json({ enabled: false, rules: [], currency: d.usage?.pricingTable()?.currency ?? null })
    // 对帐基准必须与引擎热路径的 `checkBudget` 同口径：
    //  · `user:` → 该用户全部会话之和（含历史）；
    //  · `global` → 全站之和（仅管理员看得到真实值，普通用户只拿自己的观察值）；
    //  · `session:` → 本接口不传 sessionId，这类规则自然不参与（与引擎的“只看当前会话”互补）。
    // 以前这里把 `summary(scopeUser=自己)` 的合计兼作 user 与 global 两个 scope 的值，
    // 于是 global 规则在这个接口上看到的是“这个账号的量”，与引擎口径又不同。
    const userTotals = d.usage ? await d.usage.userTotals({ user: user.id }) : { input: 0, output: 0, cached: 0, calls: 0 }
    const globalTotals = user.role === "admin" && d.usage ? await d.usage.userTotals({}) : userTotals
    const status = await evaluateBudget({
      rules,
      user: user.id,
      userUsage: async () => userTotals,
      globalUsage: async () => globalTotals,
      pricing: d.usage?.pricingTable(),
    })
    return c.json({
      enabled: true,
      currency: d.usage?.pricingTable()?.currency ?? null,
      totals: userTotals,
      // 管理员额外看到全站合计（普通用户不暴露他人用量）
      ...(user.role === "admin" ? { globalTotals } : {}),
      ...status,
    })
  })
}

/** CSV 下载响应（UTF-8 BOM：Excel 打开中文表头不乱码）。 */
function csvResponse(body: string, filename: string): Response {
  return new Response(`\uFEFF${body}`, {
    headers: {
      "content-type": "text/csv; charset=utf-8",
      "content-disposition": `attachment; filename="${filename}"`,
    },
  })
}

/** 供调用方复用的合计口径（避免各处手写 input+output）。 */
export { toTotals }
