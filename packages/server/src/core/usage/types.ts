/**
 * 用量计量数据契约（DESIGN「用量计量与会话统计」）。
 *
 * 三层结构各自回答一个问题：
 * - `SessionUsage`（**累计**，chat.json + meta.json）：这个会话到目前为止一共花了多少？
 * - `UsageEntry`（**逐轮明细**，`usage.jsonl` 每行一次调用）：钱具体花在哪些调用上（哪一轮/哪个模型/是不是摘要）？
 * - `UsageSummary`（**聚合**，按需扫描生成）：这段时间跨会话/跨模型的分布与趋势。
 *
 * 口径约定（三层共用，避免各处各算一套）：
 * - token 一律为**服务商返回的真值**（`LLMUsage`）；`undefined` 的值不累加也不计入分母——
 *   接口不返回 usage 时宁可不统计，也不拿估算值充真值（估算在 `estimated` 计数里单列）。
 * - `cached` ⊆ `input`（已在 `llm.ts` 的 `pickUsage` 统一折算）：缓存命中是 input 的一部分，
 *   计价时按"命中部分打折"算，不重复计入总量。
 */

/** 一次模型调用的用途（成本归因维度：会话消耗里有多少是"聊天"、多少是"压缩/摘要"）。 */
export type UsageKind =
  /** 主循环对话调用（含工具轮）。 */
  | "chat"
  /** 上下文压缩摘要（含缓存前缀路径与分块/合并摘要）。 */
  | "summary"
  /** 子会话报告摘要（`merge=summary` 合入粒度）。 */
  | "subreport"

/** 会话累计用量（`SessionData.usage`，随 chat.json 持久化；meta.json 有同口径快照供列表零成本读取）。 */
export interface SessionUsage {
  /** 累计 input tokens（**含缓存命中部分**；真实 usage 之和，不含估算）。 */
  input: number
  /** 累计 output tokens。 */
  output: number
  /** 累计缓存命中 tokens（⊆ input，单列用于算命中率与打折计价）。 */
  cached: number
  /** 成功记账的调用次数（有 usage 真值的调用；摘要与子会话报告摘要同样计入）。 */
  calls: number
  /** 其中接口未返回 usage、只有估算量的调用次数（真值缺失的心跳：不为 0 说明统计偏低）。 */
  estimated: number
  /** 首次记账时间（ms）；未定义 = 从未产生过可计量的调用。 */
  firstAt?: number
  /** 最近一次记账时间（ms）。 */
  lastAt?: number
  /** 按模型配置名分解（键 = `GEBAI_LLM_MODELS` 的 name，缺省配置用 `default`）：多模型会话的成本归属。 */
  byModel?: Record<string, { input: number; output: number; cached: number; calls: number }>
  /** 按用途分解（chat/summary/subreport）。 */
  byKind?: Partial<Record<UsageKind, { input: number; output: number; cached: number; calls: number }>>
}

/** 计价表（`GEBAI_USAGE_PRICING` 的解析结果）：按模型配置名/实际模型名查单价。 */
export interface PricingTable {
  /** 货币单位（缺省 CNY）。 */
  currency: string
  /** 表外模型的缺省单价（缺省不估算——表外一律计入 unknownModels 且不产生金额）。 */
  fallback?: PricingRule
  /** 缓存命中相对 input 单价的折扣（缺省 0.25，即命中部分按 1/4 计价）。 */
  cacheDiscount: number
  /** 模型名/配置名 → 单价。 */
  rules: Record<string, PricingRule>
}

/** 单次调用的明细行（`usage.jsonl` 一行；滚动保留尾部，超上限由最早的行先淘汰）。 */
export interface UsageEntry {
  /** 记账时刻（ms）。 */
  at: number
  /** 模型配置名（与 `byModel` 的键同口径）。 */
  model: string
  /** 实际模型名（服务商侧的模型标识，便于核对计价表）。 */
  modelId?: string
  /** 调用用途。 */
  kind: UsageKind
  /** input tokens（真值；含缓存命中）。 */
  input?: number
  /** output tokens（真值）。 */
  output?: number
  /** 缓存命中 tokens（⊆ input）。 */
  cached?: number
  /** 总 tokens（接口直接给出时采用，否则调用方按 input+output 补）。 */
  total?: number
  /** 本次是否有 usage 真值；false/缺省 = 只有估算量（`estInput`/`estOutput` 给出量级）。 */
  measured?: boolean
  /** 估算 input（接口不返回 usage 时的兜底量级，仅用于说明"这次没测到"）。 */
  estInput?: number
  /** 估算 output。 */
  estOutput?: number
  /** 第几轮工具循环（1 起；摘要类调用不带）。 */
  round?: number
  /** 生成窗口毫秒（首个输出 chunk 到末个输出 chunk；无输出/非流式时缺省）。 */
  genMs?: number
  /** 结束原因（length/max_tokens = 输出被截断；与引擎截断检测同口径）。 */
  stopReason?: string
}

/** 一个时间桶（日/周/月趋势的一格）。 */
export interface UsageBucket {
  /** 桶起始时刻（ms）。 */
  start: number
  input: number
  output: number
  cached: number
  calls: number
  /** 该桶覆盖的会话数（去重后）。 */
  sessions: number
}

/** 一组用量合计（聚合维度的一个分组行）。 */
export interface UsageTotals {
  input: number
  output: number
  cached: number
  calls: number
  /** 这组用量里接口未返回 usage 的调用次数（统计可信度提示）。 */
  estimated?: number
}

/** 会话维度的聚合行（Top 会话排行）。 */
export interface UsageSessionRow extends UsageTotals {
  sessionId: string
  name: string
  userId: string
  updatedAt: number
}

/** 模型维度的聚合行。 */
export interface UsageModelRow extends UsageTotals {
  model: string
}

/** 用户维度的聚合行（服务模式下的多用户分布）。 */
export interface UsageUserRow extends UsageTotals {
  userId: string
  sessions: number
}

/**
 * 区间聚合结果（`GET /api/v1/usage/summary`）。
 *
 * 费用字段（`cost`）只在配置了计价表时有值——**未配置就如实缺省**，不拿默认单价编造金额
 * （各服务商/模型价差极大，猜出来的数字比没有更糟）。
 */
export interface UsageSummary {
  /** 聚合区间（闭开区间 [from, to)）。 */
  from: number
  to: number
  /** 区间内合计。 */
  totals: UsageTotals
  /** 趋势桶（按 `bucket` 粒度切分；空桶同样出现在数组里，前端可直接画连续折线）。 */
  buckets: UsageBucket[]
  /** 桶粒度。 */
  bucket: UsageBucketUnit
  /** 按用途分解。 */
  byKind: Array<UsageTotals & { kind: UsageKind }>
  /** 按模型分解（按 input+output 降序）。 */
  byModel: UsageModelRow[]
  /** 按用户分解（服务模式；单用户部署只有一条）。 */
  byUser: UsageUserRow[]
  /** Top 会话（按 input+output 降序，取前 N）。 */
  topSessions: UsageSessionRow[]
  /** 费用估算（仅在配置了计价表时给出）。 */
  cost?: UsageCost
  /** 统计覆盖到的会话数（去重）。 */
  sessions: number
  /** 扫描期间跳过的损坏/不可读会话数（数据可信度提示）。 */
  skipped: number
}

/** 趋势桶粒度。 */
export type UsageBucketUnit = "hour" | "day" | "week" | "month"

/** 费用估算结果（货币单位由计价表配置声明，缺省人民币元）。 */
export interface UsageCost {
  /** 总金额。 */
  amount: number
  /** 货币单位（如 CNY/USD）。 */
  currency: string
  /** 本次计价使用的单价是否全部命中计价表（false = 有模型按缺省单价估算）。 */
  complete: boolean
  /** 未在计价表中出现的模型名（按缺省单价计的部分，便于用户补配置）。 */
  unknownModels?: string[]
}

/** 计价条目：某模型的每百万 token 单价（货币单位由整体配置声明）。 */
export interface PricingRule {
  /** 输入（未命中缓存）每百万 tokens 单价。 */
  input: number
  /** 输出每百万 tokens 单价。 */
  output: number
  /** 输入命中缓存每百万 tokens 单价（缺省 = input × `cacheDiscount`）。 */
  cached?: number
}

/** 计价表（`GEBAI_USAGE_PRICING` 的解析结果）。 */
export interface PricingTable {
  /** 货币单位（缺省 CNY）。 */
  currency: string
  /** 表外模型的缺省单价（缺省不估算——表外一律计入 unknownModels 且不产生金额）。 */
  fallback?: PricingRule
  /** 缓存命中相对 input 单价的折扣（缺省 0.25，即命中部分按 1/4 计价）。 */
  cacheDiscount: number
  /** 模型名/配置名 → 单价。 */
  rules: Record<string, PricingRule>
}

/** 预算口径：按什么计量。 */
export type BudgetMetric = "tokens" | "cost"

/** 一条预算阈值（会话级或用户级）。 */
export interface BudgetRule {
  /** 作用域：`session:<id>` 会话级；`user:<id>` 用户级；`global` 全局。 */
  scope: string
  /** 计量口径：tokens（input+output 合计）或 cost（金额，需配计价表）。 */
  metric: BudgetMetric
  /** 阈值：tokens 个数或金额。 */
  limit: number
  /** 超阈动作：`warn` 只告警（缺省）；`block` 拒绝新任务（破坏性，须显式配置）。 */
  action?: "warn" | "block"
  /** 该规则当前用量（由评估时填入）。 */
  used?: number
  /** 是否已超阈（由评估时填入）。 */
  exceeded?: boolean
  /** 预算周期：`total` 累计（缺省）或 `daily` 当日（UTC 日切）。 */
  period?: "total" | "daily"
}

/** 预算评估结果（`event.usage.budget` 推送与 REST 读取同形）。 */
export interface BudgetStatus {
  /** 全部规则（含未超阈的，前端可画进度条）。 */
  rules: Array<BudgetRule & { used: number; exceeded: boolean }>
  /** 已超阈且动作为 warn 的规则（前端据此展示提示条）。 */
  warnings: Array<BudgetRule & { used: number; exceeded: boolean }>
  /** 已超阈且动作为 block 的规则（引擎据此拒绝新任务）。 */
  blocked: Array<BudgetRule & { used: number; exceeded: boolean }>
}

/** 记账入参（引擎调用 `UsageStore.record` 的载荷）：`SessionUsage` 的增量由它换算。 */
export interface UsageRecordInput {
  /** 会话 id（记账目标）。 */
  sessionId: string
  /** 会话属主用户（聚合按用户分组、预算按用户评估）。 */
  user: string
  /** 调用用途。 */
  kind: UsageKind
  /** 模型配置名（缺省 `default`）。 */
  model?: string
  /** 实际模型名。 */
  modelId?: string
  /** 服务商返回的 usage 真值；缺省 = 本次未测到（只计 estimated）。 */
  input?: number
  output?: number
  cached?: number
  total?: number
  /** 未测到时的估算量级（仅落明细，不进累计真值）。 */
  estInput?: number
  estOutput?: number
  /** 第几轮工具循环。 */
  round?: number
  /** 生成窗口毫秒。 */
  genMs?: number
  /** 结束原因。 */
  stopReason?: string
}
