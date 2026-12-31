/**
 * 用量聚合纯逻辑（DESIGN「用量计量与会话统计」）：把逐轮明细行折算成趋势桶与各维度分组。
 *
 * 设计约束：
 * - **纯函数、不碰 IO**：入参是已经读出来的明细行，出参是聚合结构——聚合口径因此可单测，
 *   也不会因为「顺手读了个文件」而让 REST 路由与引擎记账各自维护一套算法。
 * - **桶边界按服务进程本地时区**：用户看到的日期应当是自己日历上的日期（UTC 会让东八区的
 *   「今天」从早上 8 点才开始），故一律用 `Date` 的本地时间方法取年月日。
 * - **空桶保留**：区间内没有任何调用的那一格也要出现在结果里（补齐为 0），否则前端折线图会把
 *   空白区间压缩成一段——「连续 7 天没跑」和「4 天跑得很密」必须一眼可分。
 */
import type { UsageBucket, UsageBucketUnit, UsageEntry, UsageKind, UsageTotals } from "./types"

/** 全部用途（分组时保证 chat/summary/subreport 三个分类都在，哪怕某类用量为 0）。 */
export const USAGE_KINDS: readonly UsageKind[] = ["chat", "summary", "subreport"] as const

/** 用途中文名（服务端与前端共用一套文案，避免两处各写一份）。 */
export const KIND_LABELS: Record<UsageKind, string> = {
  chat: "对话",
  summary: "上下文压缩",
  subreport: "子会话摘要",
}

/** 零值合计。 */
export function emptyTotals(): UsageTotals {
  return { input: 0, output: 0, cached: 0, calls: 0 }
}

/** 累计一条明细到合计（非有限/负值按 0，杜绝脏数据把统计拖成 NaN）。 */
export function addEntry(t: UsageTotals, e: UsageEntry): UsageTotals {
  const num = (v: number | undefined) => (typeof v === "number" && Number.isFinite(v) && v > 0 ? v : 0)
  t.input += num(e.input)
  t.output += num(e.output)
  t.cached += num(e.cached)
  t.calls += 1
  if (e.measured === false) t.estimated = (t.estimated ?? 0) + 1
  return t
}

/** 两个合计相加（就地写入第一个）。 */
export function addTotals(t: UsageTotals, other: UsageTotals): UsageTotals {
  t.input += other.input
  t.output += other.output
  t.cached += other.cached
  t.calls += other.calls
  if (other.estimated) t.estimated = (t.estimated ?? 0) + other.estimated
  return t
}

/**
 * 时间点所属桶的起点（本地时区）。
 * - hour：整点；day：当日 0 点；week：本周一 0 点（ISO 周，周一为一周之始）；month：当月 1 日 0 点。
 */
export function bucketStart(ms: number, unit: UsageBucketUnit): number {
  const d = new Date(ms)
  d.setMinutes(0, 0, 0)
  if (unit === "hour") return d.getTime()
  d.setHours(0, 0, 0, 0)
  if (unit === "day") return d.getTime()
  if (unit === "week") {
    // getDay(): 0=周日；换算成「距本周一几天」——周日要回退 6 天而不是前进 1 天
    const back = (d.getDay() + 6) % 7
    d.setDate(d.getDate() - back)
    return d.getTime()
  }
  d.setDate(1)
  return d.getTime()
}

/** 下一个桶的起点（本地时区；跨月/跨年用 Date 的进位语义，不手算天数）。 */
export function nextBucket(start: number, unit: UsageBucketUnit): number {
  const d = new Date(start)
  if (unit === "hour") d.setHours(d.getHours() + 1)
  else if (unit === "day") d.setDate(d.getDate() + 1)
  else if (unit === "week") d.setDate(d.getDate() + 7)
  else d.setMonth(d.getMonth() + 1)
  return d.getTime()
}

/** 区间内的全部桶起点（含首尾覆盖到的桶）：空桶一并给出，前端可直接画连续折线。 */
export function bucketStarts(from: number, to: number, unit: UsageBucketUnit): number[] {
  if (!(to > from)) return []
  const out: number[] = []
  let cur = bucketStart(from, unit)
  // 上限保护：异常区间（如 from 传了 0、unit=hour）不得生成百万级数组
  const MAX_BUCKETS = 2000
  while (cur < to && out.length < MAX_BUCKETS) {
    out.push(cur)
    cur = nextBucket(cur, unit)
  }
  return out
}

/** 默认趋势粒度：短区间用小时、长区间用日/周/月（按跨度自动选，无需调用方指定）。 */
export function autoBucket(from: number, to: number): UsageBucketUnit {
  const span = Math.max(to - from, 0)
  const HOUR = 3600_000
  const DAY = 24 * HOUR
  if (span <= 2 * DAY) return "hour"
  if (span <= 62 * DAY) return "day"
  if (span <= 366 * DAY) return "week"
  return "month"
}

/** 明细行是否落在区间内（闭开区间 [from, to)）。 */
export function inRange(e: UsageEntry, from: number, to: number): boolean {
  return e.at >= from && e.at < to
}

/** 趋势桶累计：把明细行铺进对应桶（`sessions` 由调用方按会话去重后回填）。 */
export function bucketize(entries: UsageEntry[], from: number, to: number, unit: UsageBucketUnit): UsageBucket[] {
  const starts = bucketStarts(from, to, unit)
  const index = new Map<number, number>()
  starts.forEach((s, i) => index.set(s, i))
  const buckets: UsageBucket[] = starts.map((start) => ({ start, ...emptyTotals(), sessions: 0 }))
  // 每个桶的会话集合（同时用于去重计数）
  const seen: Array<Set<string>> = starts.map(() => new Set())
  for (const e of entries) {
    if (!inRange(e, from, to)) continue
    const i = index.get(bucketStart(e.at, unit))
    if (i === undefined) continue
    addEntry(buckets[i]!, e)
    const sid = (e as UsageEntry & { sessionId?: string }).sessionId
    if (sid) seen[i]!.add(sid)
  }
  buckets.forEach((b, i) => (b.sessions = seen[i]!.size))
  return buckets
}

/** 按任意键分组累计（内部工具：byModel/byUser/topSessions 共用一套累加口径）。
 *  条目类型对调用方开放（扫描结果带 sessionId/user 等归属字段，分组键从这些字段取）。 */
export function groupBy<E extends UsageEntry, K extends string, V extends UsageTotals>(
  entries: E[],
  keyOf: (e: E) => K | undefined,
  make: (k: K) => V,
  map: Map<K, V>,
): Map<K, V> {
  for (const e of entries) {
    const k = keyOf(e)
    if (!k) continue
    let row = map.get(k)
    if (!row) {
      row = make(k)
      map.set(k, row)
    }
    addEntry(row, e)
  }
  return map
}

/** token 合计（input+output；排序与预算判定共用口径）。 */
export function tokensOf(t: UsageTotals): number {
  return t.input + t.output
}

/** 命中率（cached ÷ input；无 input 时 0）。用于 UI 展示与统计说明。 */
export function cacheHitRate(t: UsageTotals): number {
  return t.input > 0 ? Math.min(t.cached / t.input, 1) : 0
}
