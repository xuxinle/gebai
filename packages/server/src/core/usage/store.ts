/**
 * 用量存储（DESIGN「用量计量与会话统计」）：会话累计 + 逐轮明细的落盘与跨会话聚合扫描。
 *
 * 存储布局（与「会话文件即真相源」一致，不引入数据库）：
 * - 累计：`SessionData.usage`（chat.json，长期真相）＋ `meta.json` 同口径快照（会话列表零成本读取）。
 * - 明细：`{会话目录}/usage.jsonl` 一行一次调用（**滚动保留尾部**，超上限先丢最旧）。
 * - 聚合：扫描 `users/{user}/sessions/**` 下各会话的 `meta.json`（跳过无需明细的维度）或 `usage.jsonl`
 *   （要按模型/用途分解时）。**不建常驻索引**——会话数在数百量级时一次扫描是几十毫秒，
 *   而索引要维护一致性（归档、导入、外部编辑、崩溃半写），代价远大于收益。
 *
 * 写入去抖：`record()` 每轮调用都会命中，若每次都重写 meta.json，长任务（几十轮）会把小文件写几十次。
 * 因此内存累计立即生效（同一进程内的读取面永远是最新值），落盘按 `flushDelayMs` 合并。
 */
import { readFile, readdir, rename, writeFile, appendFile } from "node:fs/promises"
import { join } from "node:path"
import type { LLMUsage } from "../llm/llm"
import type {
  BudgetRule,
  BudgetStatus,
  UsageBucketUnit,
  UsageEntry,
  UsageKind,
  UsageModelRow,
  UsageRecordInput,
  UsageSessionRow,
  UsageSummary,
  UsageTotals,
  UsageUserRow,
  SessionUsage,
} from "./types"
import {
  addEntry,
  addTotals,
  autoBucket,
  bucketize,
  emptyTotals,
  groupBy,
  KIND_LABELS,
  USAGE_KINDS,
  tokensOf,
} from "./aggregate"
import { computeCostByModel, parsePricing } from "./pricing"
import { normalizeStats } from "./session-stats"
import type { PricingTable } from "./types"

/** 计价表类型重导出（`routes/usage.ts` 等处从本模块取）：放在全部 import 之后，不夹在 import 之间。 */
export type { PricingTable }

/** 明细文件名（与会话目录内 chat.json/meta.json 同级）。 */
export const USAGE_FILE = "usage.jsonl"
/** 明细滚动保留行数：每行约 100~200 字节，8000 行 ≈ 1~1.6MB/会话。超出后从最旧丢起。 */
export const USAGE_MAX_LINES = 8000
/** 累计落盘去抖：合并短时间内的多次记账（长任务不再每轮重写 meta.json）。 */
export const USAGE_FLUSH_DELAY_MS = 1500
/**
 * 聚合扫描的最大会话数（防超大部署下一次请求扫描过久）。
 *
 * 超出时按**目录遍历序**截断（不是按时间取最近 N）——目录名是会话 id 的哈希分片，与新旧无关。
 * 要真正「取最近更新」需扫完全部 meta 再排序，那正是本上限要避免的成本；若落定要该语义，
 * 得先集齐 `updatedAt` 再做一次 top-K 选择（代价是“扫全部、解析全部”）。当前取舍：保证单次
 * 请求不拖死，接受极端部署下统计非全量——响应里的 `skipped` 不承担这个信号（它只记真损坏）。
 */
export const USAGE_SCAN_LIMIT = 5000

/** 用户级/全局预算汇总的缓存有效期（ms）：过期后下一次预算对账重扫一次磁盘对齐。 */
export const USER_TOTALS_TTL_MS = 60_000

/** 累计落盘回调（由会话存储注入：只重写 meta.json，不写 chat.json）。 */
export interface UsageStoreDeps {
  /** 数据根目录（`GEBAI_HOME`）。 */
  home: string
  /** 会话目录解析（群会话与普通会话路径不同，统一走存储层）。 */
  sessionDir: (sessionId: string, user: string) => string
  /** 累计变更通知（存储层据此把 `SessionUsage` 写进内存会话对象与 meta.json 快照）：
   *  同步返回（内存更新）或被 await（落盘）皆可——去抖后的落盘路径会 await 它。 */
  onUsage?: (sessionId: string, user: string, usage: SessionUsage) => void | Promise<void>
  /** 记账时钟（测试可注入）。 */
  now?: () => number
  /** 落盘去抖毫秒（测试可置 0 关掉合并）。 */
  flushDelayMs?: number
  /** 明细行上限（测试可调小）。 */
  maxLines?: number
}

/** 一条明细行 + 归属会话（聚合扫描时补入，便于按会话去重/排行）。 */
export type ScannedEntry = UsageEntry & { sessionId: string; user: string }

/** 会话扫描结果（聚合输入的中间形态）。 */
interface ScannedSession {
  sessionId: string
  user: string
  name: string
  updatedAt: number
  usage?: SessionUsage
  entries?: ScannedEntry[]
}

/** 空累计。 */
function emptyUsage(): SessionUsage {
  return { input: 0, output: 0, cached: 0, calls: 0, estimated: 0 }
}

/** 累计相加（就地写入第一个；用于跨会话聚合与「恢复备份」路径）。 */
function mergeUsage(into: SessionUsage, add: SessionUsage): SessionUsage {
  into.input += add.input || 0
  into.output += add.output || 0
  into.cached += add.cached || 0
  into.calls += add.calls || 0
  into.estimated += add.estimated || 0
  if (add.firstAt !== undefined) into.firstAt = into.firstAt === undefined ? add.firstAt : Math.min(into.firstAt, add.firstAt)
  if (add.lastAt !== undefined) into.lastAt = into.lastAt === undefined ? add.lastAt : Math.max(into.lastAt, add.lastAt)
  for (const [model, v] of Object.entries(add.byModel ?? {})) {
    const cur = (into.byModel ??= {})[model] ?? { input: 0, output: 0, cached: 0, calls: 0 }
    cur.input += v.input || 0
    cur.output += v.output || 0
    cur.cached += v.cached || 0
    cur.calls += v.calls || 0
    into.byModel[model] = cur
  }
  for (const [kind, v] of Object.entries(add.byKind ?? {}) as Array<[UsageKind, { input: number; output: number; cached: number; calls: number }]>) {
    const cur = (into.byKind ??= {})[kind] ?? { input: 0, output: 0, cached: 0, calls: 0 }
    cur.input += v.input || 0
    cur.output += v.output || 0
    cur.cached += v.cached || 0
    cur.calls += v.calls || 0
    into.byKind[kind] = cur
  }
  return into
}

/**
 * 把一次调用的 usage 真值折算成明细行（纯函数，便于单测）：接口一个字段都没给时 `measured: false`
 * 并带上估算量级——「这次没测到」必须能被看见，否则统计偏低而无人知晓。
 */
export function toEntry(input: UsageRecordInput, now: number): UsageEntry {
  const measured =
    input.input !== undefined || input.output !== undefined || input.total !== undefined || input.cached !== undefined
  const entry: UsageEntry = {
    at: now,
    model: input.model || "default",
    kind: input.kind,
    measured,
  }
  if (input.modelId) entry.modelId = input.modelId
  if (input.input !== undefined) entry.input = Math.max(0, input.input)
  if (input.output !== undefined) entry.output = Math.max(0, input.output)
  if (input.cached !== undefined) entry.cached = Math.max(0, input.cached)
  const total = input.total ?? (measured ? (input.input ?? 0) + (input.output ?? 0) : undefined)
  if (total !== undefined) entry.total = Math.max(0, total)
  if (!measured) {
    if (input.estInput !== undefined) entry.estInput = Math.max(0, input.estInput)
    if (input.estOutput !== undefined) entry.estOutput = Math.max(0, input.estOutput)
  }
  if (input.round !== undefined) entry.round = input.round
  if (input.genMs !== undefined) entry.genMs = input.genMs
  if (input.stopReason) entry.stopReason = input.stopReason
  return entry
}

/** 累计一条明细（纯函数）：只累加真值，未测到的那次只加 `estimated` 计数。 */
export function accumulate(usage: SessionUsage, entry: UsageEntry, now: number): SessionUsage {
  usage.calls += 1
  usage.lastAt = now
  usage.firstAt ??= now
  if (entry.measured === false) {
    usage.estimated += 1
    return usage
  }
  usage.input += entry.input ?? 0
  usage.output += entry.output ?? 0
  usage.cached += entry.cached ?? 0
  const model = (usage.byModel ??= {})[entry.model] ?? { input: 0, output: 0, cached: 0, calls: 0 }
  model.input += entry.input ?? 0
  model.output += entry.output ?? 0
  model.cached += entry.cached ?? 0
  model.calls += 1
  usage.byModel[entry.model] = model
  const kinds = (usage.byKind ??= {})
  const kind = kinds[entry.kind] ?? { input: 0, output: 0, cached: 0, calls: 0 }
  kind.input += entry.input ?? 0
  kind.output += entry.output ?? 0
  kind.cached += entry.cached ?? 0
  kind.calls += 1
  kinds[entry.kind] = kind
  return usage
}

export class UsageStore {
  private readonly home: string
  private readonly now: () => number
  private readonly flushDelayMs: number
  private readonly maxLines: number
  /** 内存累计（会话 id → 累计值）：进程内读取面永远最新，落盘另有去抖。 */
  private readonly live = new Map<string, SessionUsage>()
  /** 待落盘的会话（会话 id → {user, timer}）：合并短时间内的多次记账。 */
  private readonly pending = new Map<string, { user: string; timer: ReturnType<typeof setTimeout> }>()
  /** 明细写队列（同一会话的追加串行化：并发 append 交错会写出半行）。 */
  private readonly writeChains = new Map<string, Promise<void>>()
  /** 计价表（`GEBAI_USAGE_PRICING` 解析一次缓存；env 变更后下一次 `reloadPricing` 生效）。 */
  private pricing?: PricingTable

  constructor(private readonly deps: UsageStoreDeps) {
    this.home = deps.home
    this.now = deps.now ?? Date.now
    this.flushDelayMs = deps.flushDelayMs ?? USAGE_FLUSH_DELAY_MS
    this.maxLines = deps.maxLines ?? USAGE_MAX_LINES
    this.pricing = parsePricing(process.env.GEBAI_USAGE_PRICING)
  }

  /** 重新读取计价表（配置变更后调用；返回是否已配置计价）。 */
  reloadPricing(raw = process.env.GEBAI_USAGE_PRICING): boolean {
    this.pricing = parsePricing(raw)
    return !!this.pricing
  }

  /** 当前计价表（未配置为 undefined）。 */
  pricingTable(): PricingTable | undefined {
    return this.pricing
  }

  /** 进程内已知累计（未落盘的最新值也包含在内）。 */
  liveUsage(sessionId: string): SessionUsage | undefined {
    return this.live.get(sessionId)
  }

  /**
   * 记账：内存累计立即生效 → 追加明细 → 去抖落盘累计。
   *
   * `usage` 为服务商返回的真值（`LLMUsage`）；调用方已在 `LLMUsage` 层面做完口径统一（cached ⊆ input），
   * 这里不再二次折算。返回值是记账后的累计快照（调用方用于推送事件），同一会话并发调用时返回的是
   * 「包含本次在内的当前值」，可能已含其他并发记账（这是期望语义：事件里的数字只会更多不会更少）。
   */
  async record(input: UsageRecordInput, usage?: LLMUsage): Promise<SessionUsage> {
    const now = this.now()
    const merged: UsageRecordInput = {
      ...input,
      ...(usage?.inputTokens !== undefined ? { input: usage.inputTokens } : {}),
      ...(usage?.outputTokens !== undefined ? { output: usage.outputTokens } : {}),
      ...(usage?.cachedTokens !== undefined ? { cached: usage.cachedTokens } : {}),
      ...(usage?.totalTokens !== undefined ? { total: usage.totalTokens } : {}),
    }
    const entry = toEntry(merged, now)
    let current = this.live.get(input.sessionId)
    if (!current) {
      current = emptyUsage()
      this.live.set(input.sessionId, current)
    }
    accumulate(current, entry, now)
    // 用户级/全局的增量汇总（预算对账用，见 `userTotals`）：按**增量**累加，O(1) 摊销。
    // 不做全站扫描——每轮调用都在热路径上，扫目录不可接受（这也是不建常驻索引的代价）。
    this.applyUserDelta(input.user, entry)
    // 明细与落盘都不阻塞调用方（记账不能拖慢主循环）
    void this.appendEntry(input.user, input.sessionId, entry).catch(() => {})
    this.scheduleFlush(input.sessionId, input.user)
    this.deps.onUsage?.(input.sessionId, input.user, current)
    return current
  }

  /**
   * 用户级与全局的增量汇总表（键 = `userId`；`""` 这一项存全局），**仅存本进程记账所增的量**。
   *
   * 为何要它：`evaluateBudget` 的 `user:<id>` / `global` 两个 scope 需要「该用户全部会话之和」与
   * 「全站之和」，而 `record()` 是每次模型调用都会进的热路径——在那里扫描 `users/**` 不可接受。
   * 之前调用方直接把**当前会话**的累计当成用户总量传进去，于是 `user:` / `global` 规则的 `used`
   * 实际只是单个会话的量：用户开 10 个会话各烧 50 万也不会告警；`block` 更直接可绕过
   * （新会话累计为 0 → 永远不超限）。这里用“增量加法”把热路径成本压到 O(1)。
   *
   * **口径**：表里只有本进程启动以来的增量，不是历史全量。要拿“含历史”的准确值请用
   * `userTotals()`（扫盘一次作为基准 + 本表里**扫盘之后**的增量）。
   */
  private readonly liveByUser = new Map<string, UsageTotals>()

  /** 把一条明细的增量并入用户级/全局汇总。 */
  private applyUserDelta(user: string, entry: UsageEntry): void {
    const add = (into: UsageTotals) => {
      into.input += entry.input ?? entry.estInput ?? 0
      into.output += entry.output ?? entry.estOutput ?? 0
      into.cached += entry.cached ?? 0
      into.calls += 1
      if (entry.measured === false) into.estimated = (into.estimated ?? 0) + 1
    }
    for (const key of [user, ""]) {
      let t = this.liveByUser.get(key)
      if (!t) {
        t = emptyTotals()
        this.liveByUser.set(key, t)
      }
      add(t)
    }
  }

  /** 用户级/全局汇总的缓存（值是**扫盘基准**，不含扫盘之后的增量）。 */
  private readonly userTotalsCache = new Map<string, UsageTotals>()

  /**
   * 扫盘时 `liveByUser[key]` 的快照：增量 = 当前值 − 快照值。
   *
   * 为何用快照差值而不是序号：扫盘读的是磁盘、磁盘又会先含一部分内存增量（去抖已落盘），
   * 序号无法表达“扫盘实际含到了哪一笔”；而快照差值天然不自相矛盾：
   * 扫盘那一刻内存里的存量是多少，之后新增了多少，两者一减就是没被扫到的部分。
   * 这不会高估超过本进程真实产出（本进程只可能产出 `liveByUser` 那么多）。
   */
  private readonly liveSnapshotAtScan = new Map<string, UsageTotals>()

  /**
   * 取某个用户或全站的用量合计（`user` 省略 → 全站）。**预算对账用**（`user:` / `global` scope）。
   *
   * ## 两段式：基准 + 基准之后的新增
   *
   * 返回 `max(扫盘值, 扫盘时的内存快照) + (当前内存 − 扫盘时的内存快照)`。四个值各自的含义：
   *  · `scanned`：磁盘上的已落盘量（含其他进程/节点）；
   *  · `snap`：**扫盘开始前**（`await` 之前）的内存存量；
   *  · `live`：当前内存存量；
   *  · 基准取 `max(scanned, snap)`：两者都是“扫盘那一刻”的量度（磁盘会含一部分已落盘的内存增量），
   *    取大者不会重复计数，且能挡住“记账后立刻查”这个最典型的时序：
   *    `record → checkBudget` 紧邻时，`snap` 已含本次增量而 `scanned` 还没有（去抖未落盘），
   *    若只取 `scanned` 就会把本次增量永久丢掉（实测 `used` 恒落后真实累计一整笔）。
   *
   * ## 为何必须两段（不能只取扫盘值）
   *
   * `onUsage` 是去抖落盘的（`USAGE_FLUSH_DELAY_MS`），内存总比磁盘新。若缓存命中时直接返回旧值，
   * “这期间又烧掉的量”完全不可见：`used` 冻结，`action:"block"` 超阈后仍**继续放行**。
   * 那比“晚告警”严重得多——它是**反向**的（该拦时告诉用户没超）。
   *
   * ## 并发：同一个 key 同时只扫一次
   *
   * 扫盘是异步的，期间可能有新记账、也可能触发去抖落盘。若两次调用各自扫盘并各自写快照，
   * 后来的那次会把前一次的增量当成“扫盘已含”而重复计数（实测超计）。因此用 `inflight` 去重：
   * 后来的调用**等同一次扫盘结果**。
   */
  async userTotals(opts: { user?: string; maxAgeMs?: number } = {}): Promise<UsageTotals> {
    const key = opts.user ?? ""
    const ttl = opts.maxAgeMs ?? USER_TOTALS_TTL_MS
    const cachedAt = this.userTotalsCacheAt.get(key) ?? 0
    const fresh = this.userTotalsCache.has(key) && this.now() - cachedAt < ttl
    if (!fresh) {
      // 并发去重：同一 key 只跑一次扫盘，其余调用等它的结果
      let inflight = this.inflightScan.get(key)
      if (!inflight) {
        inflight = this.rescan(key, opts.user).finally(() => this.inflightScan.delete(key))
        this.inflightScan.set(key, inflight)
      }
      await inflight
    }
    const base = this.userTotalsCache.get(key) ?? emptyTotals()
    const snap = this.liveSnapshotAtScan.get(key) ?? emptyTotals()
    const live = this.liveByUser.get(key) ?? emptyTotals()
    const total: UsageTotals = {
      input: base.input + Math.max(0, live.input - snap.input),
      output: base.output + Math.max(0, live.output - snap.output),
      cached: base.cached + Math.max(0, live.cached - snap.cached),
      calls: base.calls + Math.max(0, live.calls - snap.calls),
    }
    const est = (base.estimated ?? 0) + Math.max(0, (live.estimated ?? 0) - (snap.estimated ?? 0))
    if (est > 0) total.estimated = est
    return total
  }

  /** 在跑的扫盘（并发去重）。 */
  private readonly inflightScan = new Map<string, Promise<void>>()

  /**
   * 扫盘一次并更新基准与快照（只由 `userTotals` 在缓存过期/缺失时调）。
   *
   * 顺序很关键：
   *  ① **`await` 之前**取 `snap`（扫盘期间新记的量才能归入增量一侧，不会停失）；
   *  ② 扫盘得到 `scanned`；
   *  ③ 基准 = `max(scanned, snap)`——两者都是“扫盘开始那一刻”的量度，取大者既不高估也不丢掉
   *     “已记但未落盘”的那一笔；
   *  ④ 快照推进到 `snap`（而非扫盘回来时的 `live`）——因为扫盘**看不到** `await` 期间去抖未落盘的量，
   *     那部分仍应由增量项贡献；推进到 `live` 就会把它们停失。
   */
  private async rescan(key: string, scopeUser: string | undefined): Promise<void> {
    const snap = { ...(this.liveByUser.get(key) ?? emptyTotals()) }
    const scanned = await this.summary({
      from: 0,
      to: Number.POSITIVE_INFINITY,
      ...(scopeUser !== undefined ? { scopeUser } : {}),
      withEntries: false,
      topSessions: 1,
    }).catch(() => undefined)
    if (!scanned) {
      // 扫盘失败：**不写缓存**（不留 `base=0` 的空白）：一次偶发读盘抖动不该让
      // 该用户/全站在整个 TTL 内只看到本进程增量。保留旧基准与旧快照（下一次调用立即重试）。
      this.userTotalsCacheAt.delete(key)
      return
    }
    const disk: UsageTotals = {
      input: scanned.totals.input,
      output: scanned.totals.output,
      cached: scanned.totals.cached,
      calls: scanned.totals.calls,
      ...(scanned.totals.estimated !== undefined ? { estimated: scanned.totals.estimated } : {}),
    }
    // 扫盘返回时的内存存量（`await` 期间可能又记了账）
    const liveAfter = { ...(this.liveByUser.get(key) ?? emptyTotals()) }
    /**
     * 扫盘实际覆盖到的内存水位（逐维度）：`disk` 夹在 `[snap, liveAfter]` 区间内。
     *
     * 为何三个边界缺一不可（三个真实时序，实测各对应一类错误）：
     *  ① **记账后立刻查**（`record → checkBudget` 紧邻，去抖未落盘）：`disk < snap`，
     *     水位必须取 `snap`——否则本次增量永久丢掉（`used` 恒落后一笔，`block` 晚一步）；
     *  ② **扫盘期间记账并落盘**：`snap < disk ≤ liveAfter`，水位取 `disk`——
     *     否则这笔会被“基准（已含磁盘值）”与“增量”各算一次（实测超计一倍）；
     *  ③ **扫盘期间记账但**未**落盘**：`disk < snap < liveAfter`，水位仍取 `snap`——
     *     那笔必须留给增量项，否则被停失。
     *
     * 合起来就是 `min(max(disk, snap), liveAfter)`。任何偏方向都只可能**少计**（延后告警），
     * 不会超计（误拒正常任务）。
     */
    const watermark = (d: number, s: number, a: number): number => Math.min(Math.max(d, s), Math.max(s, a))
    const mark: UsageTotals = {
      input: watermark(disk.input, snap.input, liveAfter.input),
      output: watermark(disk.output, snap.output, liveAfter.output),
      cached: watermark(disk.cached, snap.cached, liveAfter.cached),
      calls: watermark(disk.calls, snap.calls, liveAfter.calls),
    }
    // 基准 = max(磁盘, 水位)：两者都是“已确定的量”，取大者既不重复也不丢掉
    const base: UsageTotals = {
      input: Math.max(disk.input, mark.input),
      output: Math.max(disk.output, mark.output),
      cached: Math.max(disk.cached, mark.cached),
      calls: Math.max(disk.calls, mark.calls),
    }
    const est = Math.max(disk.estimated ?? 0, snap.estimated ?? 0)
    if (est > 0) base.estimated = est
    this.userTotalsCache.set(key, base)
    this.userTotalsCacheAt.set(key, this.now())
    // 快照推进到扫盘实际覆盖到的水位（不是 `snap`，也不是 `liveAfter`）
    this.liveSnapshotAtScan.set(key, { ...mark, ...(est > 0 ? { estimated: est } : {}) })
  }

  /** `userTotalsCache` 的时间戳（TTL 判定）。 */
  private readonly userTotalsCacheAt = new Map<string, number>()

  /** 使某用户（省略=全局）的预算汇总缓存失效：下次 `userTotals` 重扫一次磁盘。 */
  invalidateUserTotals(user?: string): void {
    const key = user ?? ""
    this.userTotalsCache.delete(key)
    this.userTotalsCacheAt.delete(key)
    this.liveSnapshotAtScan.delete(key)
  }

  /** 会话从存储加载时对齐累计基线（内存值优先——进程内更新的值比磁盘新）。 */
  seed(sessionId: string, usage: SessionUsage | undefined): SessionUsage {
    const live = this.live.get(sessionId)
    if (live) return live
    const base: SessionUsage = usage ? (normalizeUsage(usage) ?? emptyUsage()) : emptyUsage()
    this.live.set(sessionId, base)
    return base
  }

  /** 立即冲刷某会话的待落盘累计（任务收尾/进程退出前调用）。 */
  async flush(sessionId?: string): Promise<void> {
    const targets = sessionId ? [sessionId] : [...this.pending.keys()]
    for (const id of targets) {
      const p = this.pending.get(id)
      if (!p) continue
      clearTimeout(p.timer)
      this.pending.delete(id)
      await this.persist(id, p.user).catch(() => {})
    }
  }

  /** 定时落盘（去抖）：同一会话的多次记账合并成一次 meta.json 重写。 */
  private scheduleFlush(sessionId: string, user: string): void {
    if (this.flushDelayMs <= 0) {
      void this.persist(sessionId, user).catch(() => {})
      return
    }
    const existing = this.pending.get(sessionId)
    if (existing) {
      clearTimeout(existing.timer)
      existing.timer = setTimeout(() => {
        this.pending.delete(sessionId)
        void this.persist(sessionId, user).catch(() => {})
      }, this.flushDelayMs)
      if (typeof existing.timer.unref === "function") existing.timer.unref()
      return
    }
    const timer = setTimeout(() => {
      this.pending.delete(sessionId)
      void this.persist(sessionId, user).catch(() => {})
    }, this.flushDelayMs)
    // 不因待落盘定时器拖住进程退出（未落盘部分由下次记账/会话保存自然带上）
    if (typeof timer.unref === "function") timer.unref()
    this.pending.set(sessionId, { user, timer })
  }

  /** 落盘累计（交给会话存储写内存会话对象 + meta.json 快照）。 */
  private async persist(sessionId: string, user: string): Promise<void> {
    const usage = this.live.get(sessionId)
    if (!usage) return
    await this.deps.onUsage?.(sessionId, user, usage)
  }

  /** 逐行追加明细；超过上限时滚动截断（保留最近 `maxLines` 行）。 */
  private appendEntry(user: string, sessionId: string, entry: UsageEntry): Promise<void> {
    const key = `${user}/${sessionId}`
    const prev = this.writeChains.get(key) ?? Promise.resolve()
    const next = prev
      .then(async () => {
        const dir = this.deps.sessionDir(sessionId, user)
        const file = join(dir, USAGE_FILE)
        const line = `${JSON.stringify(entry)}\n`
        // 行数缓存**必须以磁盘真值为基准**：进程刚起（或该会话首次记账）时缓存里没有这一项，
        // 而磁盘上可能已有一份使用多时的明细文件（重启/多进程/上次未截断）。此时按“从 1 起算”
        // 记数会让计数器系统性偏小，滚动截断要等它慢慢追平真实行数才生效——DESIGN 承诺的
        // 「8000 行上限、约 1~1.6MB/会话」在此期间不成立。故冷缓存先统计一次（每会话每进程一次）。
        await this.ensureLineCount(key, file)
        await appendFile(file, line, "utf8")
        this.lineCounts.set(key, (this.lineCounts.get(key) ?? 0) + 1)
        if (this.lineCounts.get(key)! > this.maxLines) await this.rotate(key, file)
      })
      .catch(() => {})
    this.writeChains.set(key, next)
    return next
  }

  /**
   * 滚动截断的低水位：截到 `maxLines × 0.8`（而不是刚好 `maxLines`）。
   *
   * 为何不截到与上限相等：那样**下一笔就又超限**，于是每一笔记账都触发一次全文重写
   * （实测：连续 6 次记账 = 6 个不同 inode，即 6 次 tmp+rename）。一次性多腾出 20% 余量后，
   * 整文件重写从「每笔一次」降到「每 1600 笔一次」（maxLines=8000 时）——追加仍是 O(1)。
   * 这与存储层对 `chat.json` 按批裁剪是同一个分子（`trimTargets` 一次裁到低水位）。
   */
  private get rotateToLines(): number {
    return Math.max(1, Math.floor(this.maxLines * 0.8))
  }

  /** 已知行数缓存（避免每行都统计全文）。`-1` = 尚未知（下次记账前统计一次磁盘真值）。 */
  private readonly lineCounts = new Map<string, number>()

  /**
   * 取得文件真实行数并写入缓存（缓存命中则原样返回，不再读文件）。
   *
   * 用 `-1` 作为“未知”哨兵而不是 `undefined`：`Map.get` 的 `undefined` 与“值为 undefined”
   * 无法区分，而 `(known ?? 0) + 1` 这种写法一旦把“未知”当成 0，就会把真实行数整段丢掉
   * （这正是本函数此前的缺陷形态：冷启动后计数器从 0 起算，滚动截断永不触发）。
   */
  private async ensureLineCount(key: string, file: string): Promise<number> {
    const known = this.lineCounts.get(key)
    if (known !== undefined && known >= 0) return known
    let n = 0
    try {
      const text = await readFile(file, "utf8")
      n = text ? text.split("\n").filter(Boolean).length : 0
    } catch {
      n = 0 // 文件还不存在（首次记账）：从 0 起算
    }
    this.lineCounts.set(key, n)
    return n
  }

  /**
   * 滚动截断：保留末尾行（tmp + rename 原子替换，写一半不会破坏文件）。
   *
   * 两个必须做对的地方：
   *  ① **必须真裁到低水位**（`rotateToLines`）——只裁到 `maxLines` 的话，下一笔又超限，
   *     整文件重写会从「每几百笔一次」退回成「每笔一次」；
   *  ② **成功后必须把行数缓存回写成实际保留量**：不回写则计数器停在超限值，
   *     于是下一笔又判超限再重写一次——长会话到上限后就是**每轮重写 ~1.5MB**。
   *
   * 截断失败时把缓存置为未知，让下一笔重新对齐磁盘真值后再判（宁可多读一次全文，不能静默不截）。
   */
  private async rotate(key: string, file: string): Promise<void> {
    try {
      const text = await readFile(file, "utf8")
      const lines = text.split("\n").filter(Boolean)
      if (lines.length <= this.maxLines) {
        // 与实际不符（例如外部追加过）：以实测为准，避免反复判定超限
        this.lineCounts.set(key, lines.length)
        return
      }
      // 一次裁到低水位（而非刚好 maxLines）：否则下一笔又超限，每笔都整文件重写
      const keep = this.rotateToLines
      const kept = lines.slice(lines.length - keep).join("\n") + "\n"
      const tmp = `${file}.tmp`
      await writeFile(tmp, kept, "utf8")
      await rename(tmp, file)
      // 截断后行数 = 实际保留量：下一笔从它继续累加，要到再长满 20% 才触发下一次重写
      this.lineCounts.set(key, keep)
    } catch {
      // 截断失败不影响记账：清掉缓存，下一笔重新对齐磁盘真值后再判
      this.lineCounts.delete(key)
    }
  }

  /** 读取某会话的明细（倒序：最新在前；`from`/`to` 为闭开区间）。 */
  async readEntries(user: string, sessionId: string, opts: { from?: number; to?: number; limit?: number } = {}): Promise<UsageEntry[]> {
    const file = join(this.deps.sessionDir(sessionId, user), USAGE_FILE)
    let text: string
    try {
      text = await readFile(file, "utf8")
    } catch {
      return []
    }
    const from = opts.from ?? 0
    const to = opts.to ?? Number.POSITIVE_INFINITY
    const out: UsageEntry[] = []
    for (const line of text.split("\n")) {
      if (!line) continue
      try {
        const e = JSON.parse(line) as UsageEntry
        if (typeof e?.at !== "number") continue
        if (e.at < from || e.at >= to) continue
        out.push(e)
      } catch {
        /* 半行/损坏行跳过：明细是可重建的观测数据，不为一行坏数据让整次查询失败 */
      }
    }
    out.reverse()
    return opts.limit !== undefined && opts.limit >= 0 ? out.slice(0, opts.limit) : out
  }

  /**
   * 跨会话聚合（`GET /api/v1/usage/summary`）。
   *
   * `scopeUser` 为普通用户时只扫该用户目录（多用户隔离：普通用户不得看到他人的用量分布）；
   * 管理视角传 undefined 扫全部用户。`withEntries` 为真时逐会话读 `usage.jsonl`（按模型/用途分解与
   * 趋势桶需要明细时间戳），否则只读 `meta.json`（只要合计时便宜一个数量级）。
   */
  async summary(opts: {
    from: number
    to: number
    bucket?: UsageBucketUnit
    scopeUser?: string
    topSessions?: number
    withEntries?: boolean
  }): Promise<UsageSummary> {
    const from = opts.from
    const to = opts.to
    const bucket = opts.bucket ?? autoBucket(from, to)
    const withEntries = opts.withEntries ?? true
    const sessions = await this.scanSessions(opts.scopeUser, withEntries, from, to)
    const rows: ScannedEntry[] = []
    for (const s of sessions) for (const e of s.entries ?? []) rows.push(e)

    const totals = emptyTotals()
    const byKindMap = new Map<UsageKind, UsageTotals>()
    const byModelMap = new Map<string, UsageModelRow>()
    const byUserMap = new Map<string, UsageUserRow>()
    const bySessionMap = new Map<string, UsageSessionRow>()
    const userSessions = new Map<string, Set<string>>()

    if (withEntries) {
      for (const e of rows) {
        addEntry(totals, e)
        groupBy([e], (x) => x.kind, (k) => ({ kind: k, ...emptyTotals() }), byKindMap)
        groupBy([e], (x) => x.model, (m) => ({ model: m, ...emptyTotals() }), byModelMap)
        groupBy([e], (x) => x.user, (u) => ({ userId: u, sessions: 0, ...emptyTotals() }), byUserMap)
        groupBy([e], (x) => x.sessionId, (sid) => {
          const info = sessions.find((s) => s.sessionId === sid)
          return { sessionId: sid, name: info?.name ?? "", userId: info?.user ?? "", updatedAt: info?.updatedAt ?? 0, ...emptyTotals() }
        }, bySessionMap)
        const set = userSessions.get(e.user) ?? new Set<string>()
        set.add(e.sessionId)
        userSessions.set(e.user, set)
      }
    } else {
      // 只读 meta：无明细时间戳，趋势桶与模型/用途分解不可得（如实返回合计）
      for (const s of sessions) {
        if (!s.usage) continue
        // 用 `addTotals` 而不是手写四行："合计怎么累加"只该有一处实现
        // （手写版已多次漏掉 `estimated`，而漏了它就等于把"统计偏低"的线索丢掉）
        addTotals(totals, toTotals(s.usage))
      }
    }

    // 补齐全部用途分类（某类为 0 也要出现，前端不做缺项判断）
    const byKind = USAGE_KINDS.map((kind) => ({ kind, ...(byKindMap.get(kind) ?? emptyTotals()) }))
    for (const [, row] of byUserMap) row.sessions = userSessions.get(row.userId)?.size ?? 0
    const topN = opts.topSessions ?? 10
    const modelRows = [...byModelMap.values()].sort((a, b) => tokensOf(b) - tokensOf(a) || a.model.localeCompare(b.model))
    const sessionRows = [...bySessionMap.values()].sort((a, b) => tokensOf(b) - tokensOf(a) || a.sessionId.localeCompare(b.sessionId))
    const cost = computeCostByModel(
      modelRows.map((r) => ({ model: r.model, totals: r })),
      this.pricing,
    )

    return {
      from,
      to,
      bucket,
      totals,
      buckets: withEntries ? bucketize(rows, from, to, bucket) : [],
      byKind,
      byModel: modelRows,
      byUser: [...byUserMap.values()].sort((a, b) => tokensOf(b) - tokensOf(a) || a.userId.localeCompare(b.userId)),
      topSessions: sessionRows.slice(0, topN),
      sessions: new Set(rows.map((r) => r.sessionId)).size || sessions.filter((s) => s.usage).length,
      skipped: this.skipped,
      ...(cost ? { cost } : {}),
    }
  }

  /** 上次扫描跳过的损坏会话数（数据可信度）。 */
  private skipped = 0

  /**
   * 运营看板聚合（DESIGN「用量计量与会话统计」·运营口径）：把各会话的交互统计快照折算成
   * 「日 × 维度」切片。**只读 meta.json**（不碰正文也不读 usage.jsonl）——
   * 交互指标已由写入侧增量维护在快照里，因此这条路是「读几十个小文件」而不是「解析几十 MB 正文」。
   */
  async opsSummary(opts: { from: number; to: number; scopeUser?: string; topWorkspaces?: number }): Promise<import("./ops").OpsSummary> {
    const { aggregateOps } = await import("./ops")
    const inputs: import("./ops").OpsSessionInput[] = []
    let skipped = 0
    const users = opts.scopeUser ? [opts.scopeUser] : await this.safeDirs(join(this.home, "users"))
    for (const user of users) {
      const sessionsRoot = join(this.home, "users", user, "sessions")
      for (const shard of await this.safeDirs(sessionsRoot)) {
        for (const dir of await this.safeDirs(join(sessionsRoot, shard))) {
          for (const id of await this.safeDirs(join(sessionsRoot, shard, dir))) {
            if (inputs.length >= USAGE_SCAN_LIMIT) break
            const file = join(sessionsRoot, shard, dir, id, "meta.json")
            try {
              const meta = JSON.parse(await readFile(file, "utf8")) as Record<string, unknown>
              const stats = normalizeStats(meta.stats)
              // `skipped` 的口径与 `summary` **必须一致**（同名同义字段，两个聚合接口不能各算一套）：
              // 只统计「meta.json 存在但读不懂」的**真损坏**。
              //  • `!stats`（旧会话还没统计快照）是**正常形态**，不是损坏——把它算进去会让
              //    有历史数据的部署恒报 `skipped: 45`，看着像数据大面积损坏，信号价值反而归零；
              //  • meta 不存在（ENOENT）同样不算（群会话/旧会话目录没有 meta 是正常的）。
              if (!stats) continue
              inputs.push({
                sessionId: id,
                user,
                ...(typeof meta.createdAt === "number" ? { createdAt: meta.createdAt } : {}),
                ...(typeof meta.updatedAt === "number" ? { updatedAt: meta.updatedAt } : {}),
                ...(typeof meta.messageCount === "number" ? { messageCount: meta.messageCount } : {}),
                stats,
              })
            } catch (err) {
              if ((err as NodeJS.ErrnoException)?.code !== "ENOENT") skipped += 1
            }
          }
        }
      }
    }
    return aggregateOps(inputs, opts.from, opts.to, { skipped, ...(opts.topWorkspaces !== undefined ? { topWorkspaces: opts.topWorkspaces } : {}) })
  }

  /** 扫描会话目录，收集累计与（可选）区间内明细。 */
  private async scanSessions(scopeUser: string | undefined, withEntries: boolean, from: number, to: number): Promise<ScannedSession[]> {
    this.skipped = 0
    const out: ScannedSession[] = []
    const users = scopeUser ? [scopeUser] : await this.safeDirs(join(this.home, "users"))
    for (const user of users) {
      const sessionsRoot = join(this.home, "users", user, "sessions")
      for (const shard of await this.safeDirs(sessionsRoot)) {
        for (const dir of await this.safeDirs(join(sessionsRoot, shard))) {
          // 会话目录形态：sessions/{s0}/{s1}/{id}；此处 shard=s0、dir=s1，第三层才是会话 id 目录
          for (const id of await this.safeDirs(join(sessionsRoot, shard, dir))) {
            if (out.length >= USAGE_SCAN_LIMIT) break
            const sessionDir = join(sessionsRoot, shard, dir, id)
            const scanned = await this.scanOne(user, id, sessionDir, withEntries, from, to)
            if (scanned.broken) this.skipped += 1
            if (scanned.row) out.push(scanned.row)
          }
        }
      }
    }
    return out
  }

  /** 读单个会话的 meta（累计）与可选明细。
   *
   * 返回 `broken`：meta.json 存在但解析不了（损坏/半写）——与“没有 meta、靠明细兜底”区分开，
   * 前者计入 `summary.skipped` 供看板判断数字可信度，后者不跳。 */
  private async scanOne(
    user: string,
    sessionId: string,
    dir: string,
    withEntries: boolean,
    from: number,
    to: number,
  ): Promise<{ row: ScannedSession | null; broken: boolean }> {
    let meta: Record<string, unknown> | undefined
    let broken = false
    try {
      meta = JSON.parse(await readFile(join(dir, "meta.json"), "utf8")) as Record<string, unknown>
    } catch (err) {
      // ENOENT = 旧会话没 meta（靠明细兜底，不算损坏）；其余（坏 JSON / 读失败 / 半写）算跳过
      broken = (err as NodeJS.ErrnoException)?.code !== "ENOENT"
    }
    const usage = normalizeUsage(meta?.usage as SessionUsage | undefined)
    let entries: ScannedEntry[] | undefined
    if (withEntries) {
      try {
        const text = await readFile(join(dir, USAGE_FILE), "utf8")
        entries = []
        for (const line of text.split("\n")) {
          if (!line) continue
          try {
            const e = JSON.parse(line) as UsageEntry
            if (typeof e?.at !== "number" || e.at < from || e.at >= to) continue
            entries.push({ ...e, sessionId, user })
          } catch {
            /* 半行跳过 */
          }
        }
      } catch {
        /* 无明细文件：该会话只贡献累计（若 meta 有） */
      }
    }
    if (!entries?.length && !(usage && usage.calls > 0)) return { row: null, broken }
    return {
      row: {
        sessionId,
        user,
        name: typeof meta?.name === "string" ? meta.name : "",
        updatedAt: typeof meta?.updatedAt === "number" ? meta.updatedAt : 0,
        ...(usage ? { usage } : {}),
        ...(entries ? { entries } : {}),
      },
      broken,
    }
  }

  /** 目录下的子目录名（不存在/不可读返回空）。 */
  private async safeDirs(dir: string): Promise<string[]> {
    try {
      return (await readdir(dir, { withFileTypes: true })).filter((e) => e.isDirectory()).map((e) => e.name)
    } catch {
      return []
    }
  }
}

/** 累计值归一（旧数据/缺失字段补齐；脏值按 0）。 */
export function normalizeUsage(raw: unknown): SessionUsage | undefined {
  if (!raw || typeof raw !== "object") return undefined
  const r = raw as Record<string, unknown>
  const num = (v: unknown) => (typeof v === "number" && Number.isFinite(v) && v > 0 ? v : 0)
  const usage: SessionUsage = {
    input: num(r.input),
    output: num(r.output),
    cached: num(r.cached),
    calls: num(r.calls),
    estimated: num(r.estimated),
  }
  if (typeof r.firstAt === "number") usage.firstAt = r.firstAt
  if (typeof r.lastAt === "number") usage.lastAt = r.lastAt
  if (r.byModel && typeof r.byModel === "object") usage.byModel = r.byModel as SessionUsage["byModel"]
  if (r.byKind && typeof r.byKind === "object") usage.byKind = r.byKind as SessionUsage["byKind"]
  return usage
}

// ---------------------------------------------------------------------------
// 预算
// ---------------------------------------------------------------------------

/** 预算缺省配置：**空**（不设预算即不告警；歌白默认不该替用户定"花多少算多"）。 */
export const BUDGET_ENV = "GEBAI_USAGE_BUDGET"

/**
 * 解析预算配置（`GEBAI_USAGE_BUDGET`，JSON 数组）：
 * `[{ "scope": "session:abc", "metric": "tokens", "limit": 2000000, "action": "warn" }]`
 * 也接受简写对象 `{ "user:admin": 5000000 }`（缺省 tokens + warn）。
 * 非法条目单独跳过；整体解析失败返回空数组（预算配错不得阻断服务）。
 */
export function parseBudgetRules(raw: string | undefined | null): BudgetRule[] {
  if (!raw || !raw.trim()) return []
  let data: unknown
  try {
    data = JSON.parse(raw)
  } catch {
    return []
  }
  const out: BudgetRule[] = []
  const pushRule = (scope: string, v: unknown) => {
    if (typeof v === "number") {
      if (Number.isFinite(v) && v > 0) out.push({ scope, metric: "tokens", limit: v, action: "warn" })
      return
    }
    if (!v || typeof v !== "object") return
    const r = v as Record<string, unknown>
    const limit = typeof r.limit === "number" ? r.limit : Number(r.limit)
    if (!Number.isFinite(limit) || limit <= 0) return
    const metric: BudgetRule["metric"] = r.metric === "cost" ? "cost" : "tokens"
    const action: BudgetRule["action"] = r.action === "block" ? "block" : "warn"
    const period: BudgetRule["period"] = r.period === "daily" ? "daily" : "total"
    out.push({ scope, metric, limit, action, period })
  }
  if (Array.isArray(data)) {
    for (const item of data) {
      if (!item || typeof item !== "object") continue
      const r = item as Record<string, unknown>
      const scope = typeof r.scope === "string" ? r.scope.trim() : ""
      if (!scope) continue
      pushRule(scope, r)
    }
  } else if (data && typeof data === "object") {
    for (const [scope, v] of Object.entries(data as Record<string, unknown>)) pushRule(scope, v)
  }
  return out
}

/**
 * 预算评估：把规则与当前用量对账（会话级读该会话累计；用户级读该用户全部会话之和）。
 *
 * 只告警不阻断是缺省：无人值守任务被静默掐断比超预算更难察觉与恢复；
 * `action: "block"` 须用户显式配置（调用方据此拒绝新任务）。
 */
export async function evaluateBudget(opts: {
  rules: BudgetRule[]
  sessionUsage?: SessionUsage
  sessionId?: string
  user: string
  /** 用户级用量（`user:<id>` scope 用）。**必须是该用户全部会话之和**，不能传当前会话。 */
  userUsage?: (user: string) => Promise<UsageTotals>
  /** 全站用量（`global` scope 用）。未给时回退到当前会话量——仅供单测/嵌入形态，
   *  生产路径必须传（否则 `global` 规则退化成“当前的会话级”）。 */
  globalUsage?: () => Promise<UsageTotals>
  /** 计价表（metric=cost 时用于折算金额）。 */
  pricing?: PricingTable
  sessionModel?: string
}): Promise<BudgetStatus> {
  const status: BudgetStatus = { rules: [], warnings: [], blocked: [] }
  if (!opts.rules.length) return status
  let userTotals: UsageTotals | undefined
  let globalTotals: UsageTotals | undefined
  /** 当前会话合计（仅在调用方没给 globalUsage 且 `session:` 规则需要时用）。 */
  const sessionTotals = (): UsageTotals | undefined => (opts.sessionUsage ? toTotals(opts.sessionUsage) : undefined)
  for (const rule of opts.rules) {
    /** 该规则对帐所依据的合计（token 与金额两口径在它之上再换算）。 */
    let basis: UsageTotals | undefined
    if (rule.scope === "global") {
      if (opts.globalUsage) {
        if (!globalTotals) globalTotals = await opts.globalUsage()
        basis = globalTotals
      } else basis = sessionTotals()
    } else if (rule.scope.startsWith("session:")) {
      // 只有「当前会话」的规则能在这里对账（别的会话的累计不在本次请求手里）
      if (rule.scope.slice(8) !== opts.sessionId) continue
      basis = sessionTotals()
      if (!basis) continue
    } else if (rule.scope.startsWith("user:")) {
      const u = rule.scope.slice(5)
      if (u !== opts.user) continue
      if (!userTotals) userTotals = opts.userUsage ? await opts.userUsage(u) : undefined
      basis = userTotals ?? sessionTotals()
    } else {
      continue
    }
    // `cost` 必须按**同一份 basis** 折算：以前一律拿当前会话去算金额，
    // 导致 `user:` / `global` 的 cost 规则实际也在看会话量。
    const normalizedUsed = rule.metric === "cost"
      ? (basis ? computeCostByModel([{ model: opts.sessionModel ?? "default", totals: basis }], opts.pricing)?.amount ?? 0 : 0)
      : basis ? tokensOf(basis) : 0
    const evaluated = { ...rule, used: normalizedUsed, exceeded: normalizedUsed >= rule.limit }
    status.rules.push(evaluated)
    if (!evaluated.exceeded) continue
    if (rule.action === "block") status.blocked.push(evaluated)
    else status.warnings.push(evaluated)
  }
  return status
}

/** 累计 → 合计（预算与计价共用口径）。 */
export function toTotals(u: SessionUsage): UsageTotals {
  return { input: u.input, output: u.output, cached: u.cached, calls: u.calls, estimated: u.estimated }
}

/** 供 UI/API 复用的用途文案。 */
export { KIND_LABELS }
/** 供调用方计算合计（避免各处手写 input+output）。 */
export { tokensOf }
/** 累计合并（会话导入/备份恢复时合并两段统计）。 */
export { mergeUsage }
