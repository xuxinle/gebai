/**
 * 计价纯逻辑（DESIGN「用量计量与会话统计」）：把 token 用量按计价表折算为金额。
 *
 * **为什么不内置单价**：各服务商、各模型、各时段价差极大且随时调整，把单价写死在代码里会立刻过期，
 * 算出来的金额比没有更糟。因此计价表一律由配置提供（`GEBAI_USAGE_PRICING`），未配置时**不产出金额字段**，
 * UI 只展示 tokens——「不知道」比「猜一个」诚实。
 *
 * 缓存命中的计价口径与 `LLMUsage.cachedTokens` 一致：`cached ⊆ input`，命中部分单独按 `cached` 单价计，
 * 未命中部分按 `input` 单价计，两部分相加即该次输入的金额（不重复计入总量）。
 */
import type { PricingRule, PricingTable, UsageCost, UsageTotals } from "./types"

/** 缓存命中相对 input 单价的缺省折扣（未在计价条目里声明 `cached` 时用）。 */
export const DEFAULT_CACHE_DISCOUNT = 0.25
/** 缺省货币单位。 */
export const DEFAULT_CURRENCY = "CNY"
/** 单价的计价基数（每百万 tokens）。 */
export const PRICE_PER_TOKENS = 1_000_000

/** 单价归一：非有限/负数的值按 0 处理（配置写错不得让金额变成 NaN 或负数）。 */
function price(v: unknown): number {
  const n = typeof v === "number" ? v : typeof v === "string" ? Number(v) : NaN
  return Number.isFinite(n) && n >= 0 ? n : 0
}

/** 解析单条计价规则；结构不合法返回 null。 */
function parseRule(raw: unknown): PricingRule | null {
  if (!raw || typeof raw !== "object") return null
  const r = raw as Record<string, unknown>
  const input = price(r.input)
  const output = price(r.output)
  // 输入输出都为 0 的条目等于「没配」，按无效跳过（避免把模型误判为"已知免费"）
  if (input === 0 && output === 0) return null
  const cached = r.cached === undefined ? undefined : price(r.cached)
  return { input, output, ...(cached !== undefined ? { cached } : {}) }
}

/**
 * 解析计价表配置（`GEBAI_USAGE_PRICING` 的 JSON 文本）。
 *
 * 接受两种形态（都合法，选短的那种写）：
 * 1. 完整表：`{ "currency": "CNY", "cacheDiscount": 0.25, "fallback": {...}, "rules": { "模型名": {"input": 2, "output": 8} } }`
 * 2. 简写：`{ "模型名": {"input": 2, "output": 8} }`（直接以模型名为键，其余取缺省）
 *
 * 解析失败/为空/没有任何有效规则 → 返回 undefined（调用方据此不估算费用）。
 * 单条规则非法只跳过该条，不影响其余（配置里写错一个模型不该让整张表失效）。
 */
export function parsePricing(raw: string | undefined | null): PricingTable | undefined {
  if (!raw || !raw.trim()) return undefined
  let data: unknown
  try {
    data = JSON.parse(raw)
  } catch {
    return undefined
  }
  if (!data || typeof data !== "object") return undefined
  const obj = data as Record<string, unknown>
  const isFullForm = obj.rules && typeof obj.rules === "object"
  const rawRules = isFullForm ? (obj.rules as Record<string, unknown>) : obj
  const rules: Record<string, PricingRule> = {}
  for (const [name, v] of Object.entries(rawRules)) {
    // 完整表形态下 currency/cacheDiscount/fallback 是表级字段，不是模型名
    if (isFullForm && (name === "currency" || name === "cacheDiscount" || name === "fallback")) continue
    const rule = parseRule(v)
    if (rule) rules[name] = rule
  }
  if (!Object.keys(rules).length) return undefined
  const discountRaw = price(obj.cacheDiscount)
  const discount = obj.cacheDiscount !== undefined && discountRaw > 0 && discountRaw <= 1 ? discountRaw : DEFAULT_CACHE_DISCOUNT
  const fallback = isFullForm ? parseRule(obj.fallback) : undefined
  return {
    currency: typeof obj.currency === "string" && obj.currency.trim() ? obj.currency.trim() : DEFAULT_CURRENCY,
    cacheDiscount: discount,
    ...(fallback ? { fallback } : {}),
    rules,
  }
}

/** 取某模型（先按配置名、再按实际模型名）的单价条目。 */
function ruleFor(table: PricingTable, model: string, modelId?: string): PricingRule | undefined {
  return table.rules[model] ?? (modelId ? table.rules[modelId] : undefined)
}

/**
 * 计算一组用量的金额。
 *
 * 返回 undefined 的情形：计价表为空（没配置就不估算）。配置了表但某模型不在表内且无 fallback 时，
 * 该模型的用量**不计金额**并列入 `unknownModels`——调用方可据此提示用户补配置，而不是拿到一个
 * 偏低却看不出偏低的数字（`complete: false`）。
 */
export function computeCost(
  totals: UsageTotals,
  table: PricingTable | undefined,
  model?: string,
  modelId?: string,
): UsageCost | undefined {
  if (!table) return undefined
  const rule = model ? ruleFor(table, model, modelId) : undefined
  const effective = rule ?? table.fallback
  if (!effective) {
    // 表在但没有该模型也没有 fallback：不产生金额，如实标记未知模型
    return {
      amount: 0,
      currency: table.currency,
      complete: false,
      ...(model ? { unknownModels: [modelId && modelId !== model ? `${model}(${modelId})` : model] } : {}),
    }
  }
  const cached = Math.min(Math.max(totals.cached, 0), Math.max(totals.input, 0))
  const uncached = Math.max(Math.max(totals.input, 0) - cached, 0)
  const cachedPrice = effective.cached ?? effective.input * table.cacheDiscount
  const amount = (uncached * effective.input + cached * cachedPrice + Math.max(totals.output, 0) * effective.output) / PRICE_PER_TOKENS
  return { amount: round6(amount), currency: table.currency, complete: !!rule }
}

/**
 * 多组用量按模型分别计价后求和（聚合视图用：不同模型单价不同，必须先分组再计价）。
 * 计价表为空返回 undefined；有模型不在表内时 `complete: false` 并给出 `unknownModels`。
 */
export function computeCostByModel(
  rows: Array<{ model: string; modelId?: string; totals: UsageTotals }>,
  table: PricingTable | undefined,
): UsageCost | undefined {
  if (!table) return undefined
  let amount = 0
  let complete = true
  const unknown: string[] = []
  for (const row of rows) {
    const c = computeCost(row.totals, table, row.model, row.modelId)
    if (!c) continue
    amount += c.amount
    if (!c.complete) {
      complete = false
      for (const u of c.unknownModels ?? []) if (!unknown.includes(u)) unknown.push(u)
    }
  }
  return { amount: round6(amount), currency: table.currency, complete, ...(unknown.length ? { unknownModels: unknown } : {}) }
}

/** 金额保留 6 位小数（tokens 量级小的时候 2 位小数会全被舍成 0）。 */
function round6(v: number): number {
  return Math.round(v * 1e6) / 1e6
}
