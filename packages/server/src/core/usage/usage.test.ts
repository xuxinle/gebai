import { describe, expect, test } from "bun:test"
import { mkdtempSync, mkdirSync, readFileSync, rmSync, writeFileSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import { SessionStore } from "../session/store"
import {
  BUDGET_ENV,
  USAGE_FILE,
  UsageStore,
  accumulate,
  evaluateBudget,
  normalizeUsage,
  parseBudgetRules,
  toEntry,
  toTotals,
} from "./store"
import { computeCost, computeCostByModel, parsePricing } from "./pricing"
import { autoBucket, bucketStart, bucketStarts, cacheHitRate, nextBucket, tokensOf } from "./aggregate"
import type { UsageEntry } from "./types"

/** 临时 GEBAI_HOME + 会话存储 + 记账器（去抖关闭，测试直接看落盘结果）。 */
async function setup(opts: { maxLines?: number; pricing?: string } = {}) {
  const home = mkdtempSync(join(tmpdir(), "gebai-usage-"))
  const store = new SessionStore({ home })
  const session = await store.createSession("alice")
  const prior = process.env.GEBAI_USAGE_PRICING
  if (opts.pricing !== undefined) process.env.GEBAI_USAGE_PRICING = opts.pricing
  const usage = new UsageStore({
    home,
    sessionDir: (sessionId, user) => store.getSessionDir(sessionId, user),
    flushDelayMs: 0,
    ...(opts.maxLines !== undefined ? { maxLines: opts.maxLines } : {}),
    onUsage: (sessionId, user, totals) => {
      void store.updateUsage(sessionId, user, totals)
    },
  })
  return {
    home,
    store,
    session,
    usage,
    cleanup() {
      if (opts.pricing !== undefined) {
        if (prior === undefined) delete process.env.GEBAI_USAGE_PRICING
        else process.env.GEBAI_USAGE_PRICING = prior
      }
      rmSync(home, { recursive: true, force: true })
    },
  }
}

describe("用量明细行折算", () => {
  test("接口返回 usage 时记为实测，cached/total 原样保留", () => {
    const e = toEntry({ sessionId: "s", user: "u", kind: "chat", model: "m", input: 120, output: 30, cached: 100, total: 150, round: 2 }, 1000)
    expect(e).toMatchObject({ at: 1000, model: "m", kind: "chat", input: 120, output: 30, cached: 100, total: 150, measured: true, round: 2 })
  })

  test("接口不返回 usage 时标记 measured=false 并带估算量级（统计偏低要能自证）", () => {
    const e = toEntry({ sessionId: "s", user: "u", kind: "chat", estInput: 900, estOutput: 40 }, 5)
    expect(e.measured).toBe(false)
    expect(e.estInput).toBe(900)
    expect(e.input).toBeUndefined()
  })

  test("负值/脏值按 0 处理，不把统计拖成负数", () => {
    const e = toEntry({ sessionId: "s", user: "u", kind: "chat", input: -5, output: -1 }, 1)
    expect(e.input).toBe(0)
    expect(e.output).toBe(0)
  })
})

describe("会话累计", () => {
  test("只累加真值；未测到的调用只计 estimated（不虚增 token）", () => {
    const u = normalizeUsage({})!
    accumulate(u, { at: 1, model: "a", kind: "chat", input: 100, output: 20, cached: 80, measured: true }, 1)
    accumulate(u, { at: 2, model: "a", kind: "chat", measured: false, estInput: 500 }, 2)
    expect(u.input).toBe(100)
    expect(u.output).toBe(20)
    expect(u.cached).toBe(80)
    expect(u.calls).toBe(2)
    expect(u.estimated).toBe(1)
    expect(u.byModel!.a).toMatchObject({ input: 100, output: 20, calls: 1 })
    expect(u.firstAt).toBe(1)
    expect(u.lastAt).toBe(2)
  })

  test("按用途分解：对话/压缩/子会话摘要各归各的", () => {
    const u = normalizeUsage({})!
    accumulate(u, { at: 1, model: "m", kind: "chat", input: 100, output: 10, measured: true }, 1)
    accumulate(u, { at: 2, model: "m", kind: "summary", input: 900, output: 200, measured: true }, 2)
    accumulate(u, { at: 3, model: "m", kind: "subreport", input: 50, output: 20, measured: true }, 3)
    expect(u.byKind!.chat).toMatchObject({ input: 100, calls: 1 })
    expect(u.byKind!.summary).toMatchObject({ input: 900, calls: 1 })
    expect(u.byKind!.subreport).toMatchObject({ input: 50, calls: 1 })
  })
})

describe("UsageStore 记账与落盘", () => {
  test("记账后端到端：累计写进 meta.json、明细写进 usage.jsonl（不重写 chat.json）", async () => {
    const ctx = await setup()
    try {
      await ctx.usage.record({ sessionId: ctx.session.id, user: "alice", kind: "chat", model: "cfg-a" }, { inputTokens: 1000, outputTokens: 200, cachedTokens: 800, totalTokens: 1200 })
      // 明细追加是异步的：等写队列排空
      await new Promise((r) => setTimeout(r, 30))
      const entries = await ctx.usage.readEntries("alice", ctx.session.id)
      expect(entries.length).toBe(1)
      expect(entries[0]).toMatchObject({ kind: "chat", model: "cfg-a", input: 1000, output: 200, cached: 800, measured: true })

      const loaded = await ctx.store.load(ctx.session.id, "alice")
      expect(loaded!.usage).toMatchObject({ input: 1000, output: 200, cached: 800, calls: 1 })
    } finally {
      ctx.cleanup()
    }
  })

  test("会话列表项带上用量摘要（列表读 meta 即可，无需解析正文）", async () => {
    const ctx = await setup()
    try {
      await ctx.usage.record({ sessionId: ctx.session.id, user: "alice", kind: "chat" }, { inputTokens: 500, outputTokens: 50, cachedTokens: 400 })
      await new Promise((r) => setTimeout(r, 30))
      const infos = await ctx.store.listSessionInfos("alice")
      expect(infos[0]!.usage).toMatchObject({ input: 500, output: 50, cached: 400, calls: 1 })
    } finally {
      ctx.cleanup()
    }
  })

  test("明细超过上限时滚动保留尾部（最旧的行先丢）", async () => {
    const ctx = await setup({ maxLines: 3 })
    try {
      for (let i = 0; i < 6; i++) {
        await ctx.usage.record({ sessionId: ctx.session.id, user: "alice", kind: "chat", round: i + 1 }, { inputTokens: i + 1, outputTokens: 1 })
        await new Promise((r) => setTimeout(r, 5))
      }
      const entries = await ctx.usage.readEntries("alice", ctx.session.id)
      expect(entries.length).toBeLessThanOrEqual(3)
      // 保留的应是最近几轮（round 递增在尾部）
      expect(Math.min(...entries.map((e) => e.round ?? 0))).toBeGreaterThan(1)
    } finally {
      ctx.cleanup()
    }
  })

  test("冷启动（磁盘已有超限明细）第一笔就收敛到上限内——行数按磁盘真值起算", async () => {
    // 回归：以前计数器在缓存缺失时按“从 1 起算”，把磁盘上已有的行数整段丢掉，
    // 滚动截断要等计数器慢慢追平真实行数才生效（重启后长会话的 usage.jsonl 会一直超限）。
    const home = mkdtempSync(join(tmpdir(), "gebai-usage-cold-"))
    const dir = join(home, "users", "alice", "sessions", "aa", "bb", "coldsession0001")
    mkdirSync(dir, { recursive: true })
    // 预置 20 行（模拟上一个进程留下的、使用多时的明细）
    const pre = Array.from({ length: 20 }, (_, i) => JSON.stringify({ at: 1000 + i, model: "m", kind: "chat", input: 1 })).join("\n")
    writeFileSync(join(dir, USAGE_FILE), `${pre}\n`)
    const usage = new UsageStore({ home, sessionDir: () => dir, flushDelayMs: 0, maxLines: 5 })
    try {
      await usage.record({ sessionId: "coldsession0001", user: "alice", kind: "chat" }, { inputTokens: 1, outputTokens: 1 })
      await new Promise((r) => setTimeout(r, 40))
      const lineCount = readFileSync(join(dir, USAGE_FILE), "utf8").split("\n").filter(Boolean).length
      // 第一笔就该截到低水位（5 × 0.8 = 4），而不是继续往 21 行长
      expect(lineCount).toBeLessThanOrEqual(5)
    } finally {
      rmSync(home, { recursive: true, force: true })
    }
  })

  test("超限后不是每笔都整文件重写（截断一次裁到低水位，随后持续追加）", async () => {
    // 回归：截断后若把计数器写成 maxLines，下一笔立即又超限——变成每笔记账都 tmp+rename 重写全文件
    // （长会话到 8000 行后就是每轮重写 ~1.5MB）。此处用 inode 变化次数当“重写次数”的探针。
    const ctx = await setup({ maxLines: 10 })
    try {
      const file = join(ctx.store.getSessionDir(ctx.session.id, "alice"), USAGE_FILE)
      const { statSync } = await import("node:fs")
      // 先长到超限（并完成第一次截断）
      for (let i = 0; i < 12; i++) {
        await ctx.usage.record({ sessionId: ctx.session.id, user: "alice", kind: "chat" }, { inputTokens: 1, outputTokens: 1 })
        await new Promise((r) => setTimeout(r, 5))
      }
      const inos: number[] = []
      for (let i = 0; i < 8; i++) {
        await ctx.usage.record({ sessionId: ctx.session.id, user: "alice", kind: "chat" }, { inputTokens: 1, outputTokens: 1 })
        await new Promise((r) => setTimeout(r, 5))
        inos.push(statSync(file).ino)
      }
      let rewrites = 0
      for (let i = 1; i < inos.length; i++) if (inos[i] !== inos[i - 1]) rewrites += 1
      // 理论值：低水位 = floor(10 × 0.8) = 8，截到 8 后要再长到 11 才超限 → 每 3 笔一次，
      // 8 笔里就是 2~3 次。关键是**远小于 8**（旧实现是每笔都重写）；maxLines=8000 时
      // 对应“每 1600 笔一次”，这才是 DESIGN「追加 O(1)」的实际含义。
      expect(rewrites).toBeLessThanOrEqual(3)
      expect(rewrites).toBeLessThan(8)
      expect(readFileSync(file, "utf8").split("\n").filter(Boolean).length).toBeLessThanOrEqual(10)
    } finally {
      ctx.cleanup()
    }
  })

  test("聚合：按区间扫出总量/按模型/按用途/趋势桶", async () => {
    const ctx = await setup()
    try {
      const now = Date.now()
      await ctx.usage.record({ sessionId: ctx.session.id, user: "alice", kind: "chat", model: "cfg-a" }, { inputTokens: 100, outputTokens: 10, cachedTokens: 50 })
      await ctx.usage.record({ sessionId: ctx.session.id, user: "alice", kind: "summary", model: "cfg-b" }, { inputTokens: 900, outputTokens: 90 })
      await new Promise((r) => setTimeout(r, 40))
      const sum = await ctx.usage.summary({ from: now - 3600_000, to: now + 3600_000 })
      expect(sum.totals.input).toBe(1000)
      expect(sum.totals.output).toBe(100)
      expect(sum.totals.calls).toBe(2)
      expect(sum.byModel.map((m) => m.model).sort()).toEqual(["cfg-a", "cfg-b"])
      expect(sum.byKind.find((k) => k.kind === "chat")!.input).toBe(100)
      expect(sum.byKind.find((k) => k.kind === "summary")!.input).toBe(900)
      expect(sum.buckets.length).toBeGreaterThan(0)
      expect(sum.topSessions[0]!.sessionId).toBe(ctx.session.id)
      expect(sum.sessions).toBe(1)
    } finally {
      ctx.cleanup()
    }
  })

  test("`userTotals` 汇总该用户**全部会话**的量（预算 user:/global 的对账基准）", async () => {
    // 回归：`user:` / `global` 预算以前拿到的“用户总量”其实是单个会话的累计。
    // 这里真实开两个会话各记一笔，确认 userTotals 是两者之和、global 是全站之和。
    const ctx = await setup()
    try {
      const s2 = await ctx.store.createSession("alice")
      await ctx.usage.record({ sessionId: ctx.session.id, user: "alice", kind: "chat" }, { inputTokens: 300, outputTokens: 30 })
      await ctx.usage.record({ sessionId: s2.id, user: "alice", kind: "chat" }, { inputTokens: 700, outputTokens: 70 })
      await new Promise((r) => setTimeout(r, 60))
      const mine = await ctx.usage.userTotals({ user: "alice" })
      expect(mine.input).toBe(1000)
      expect(mine.output).toBe(100)
      expect(mine.calls).toBe(2)
      const all = await ctx.usage.userTotals({})
      expect(all.input).toBeGreaterThanOrEqual(1000)
    } finally {
      ctx.cleanup()
    }
  })

  test("记账后**立刻**查不得少计（record → checkBudget 紧邻 = 生产常态）", async () => {
    // 回归（会话 00ea9521 终审实测）：去抖落盘 1500ms 期间，扫盘读到的磁盘值还没有这一笔，
    // 而快照又已含它——若基准只取扫盘值，本次增量就永久算不进来，`used` 恒落后真实累计一整笔
    // （`block` 永远晚一步）。基准取 `max(扫盘值, 扫盘前内存)` 后不再发生。
    const ctx = await setup() // setup 里 flushDelayMs: 0，这里改用真实默认去抖来复现时序
    try {
      const home = mkdtempSync(join(tmpdir(), "gebai-usage-lag-"))
      const dirs = new Map<string, string>()
      const store = new UsageStore({
        home,
        sessionDir: (sid: string, user: string) => {
          let d = dirs.get(sid)
          if (!d) {
            d = join(home, "users", user, "sessions", sid.slice(0, 2), sid.slice(2, 4), sid)
            mkdirSync(d, { recursive: true })
            dirs.set(sid, d)
          }
          return d
        },
        flushDelayMs: 1500, // 真实默认：内存总比磁盘新
      })
      try {
        let real = 0
        for (let i = 0; i < 4; i++) {
          const sid = `lag${String(i).padStart(13, "0")}`
          await store.record({ sessionId: sid, user: "alice", kind: "chat" }, { inputTokens: 1000, outputTokens: 0 })
          real += 1000
          const used = await store.userTotals({ user: "alice" })
          expect(used.input).toBe(real)
        }
      } finally {
        rmSync(home, { recursive: true, force: true })
      }
    } finally {
      ctx.cleanup()
    }
  })

  test("并发调用 + 扫盘期间记账不得超计（宁可低估不可高估）", async () => {
    // 回归：扫盘是异步的，期间可能新记账并触发落盘。若并发调用各自扫盘、各自写快照，
    // 同一笔增量会被算两次（实测超计 4000）。超计会让正常任务被误拒（block 是破坏性的）。
    const ctx = await setup()
    try {
      const sid = ctx.session.id
      await ctx.usage.record({ sessionId: sid, user: "alice", kind: "chat" }, { inputTokens: 1000, outputTokens: 0 })
      const pending = Promise.all(Array.from({ length: 5 }, () => ctx.usage.userTotals({ user: "alice" })))
      await ctx.usage.record({ sessionId: sid, user: "alice", kind: "chat" }, { inputTokens: 4000, outputTokens: 0 })
      const results = (await pending).map((r) => r.input)
      // 任何一个并发结果都不得超过本进程真实产出上界（5000）
      expect(Math.max(...results)).toBeLessThanOrEqual(5000)
      const after = await ctx.usage.userTotals({ user: "alice" })
      expect(after.input).toBe(5000)
    } finally {
      ctx.cleanup()
    }
  })

  test("`userTotals` 在 TTL 窗口内**不冻结**：又烧掉的量必须立即可见", async () => {
    // 回归（会话 00ea9521 终审实测发现）：旧实现缓存命中时直接返回旧值，而 `onUsage` 又是
    // 去抖落盘的——于是 60 秒内连续烧掉多少都看不到，`action:"block"` 在超阈后仍会**继续放行**。
    // 这比“晚告警”严重：它是反向的（该拦时告诉用户没超）。
    const ctx = await setup()
    try {
      await ctx.usage.record({ sessionId: ctx.session.id, user: "alice", kind: "chat" }, { inputTokens: 1000, outputTokens: 0 })
      const first = await ctx.usage.userTotals({ user: "alice" })
      expect(first.input).toBe(1000)
      // TTL 窗口内再记一笔：第二次调用（缓存命中）必须反映新增
      await ctx.usage.record({ sessionId: ctx.session.id, user: "alice", kind: "chat" }, { inputTokens: 4000, outputTokens: 0 })
      const second = await ctx.usage.userTotals({ user: "alice" })
      expect(second.input).toBe(5000)
      expect(second.calls).toBe(2)
      // 第三次调用（仍在 TTL 内、且没有新记账）不得重复计数
      const third = await ctx.usage.userTotals({ user: "alice" })
      expect(third.input).toBe(5000)
      // 重扫后也不得回退或翻倍
      const forced = await ctx.usage.userTotals({ user: "alice", maxAgeMs: 0 })
      expect(forced.input).toBe(5000)
    } finally {
      ctx.cleanup()
    }
  })

  test("超阈后 `block` 规则立即可用（不会因缓存窗口而被绕过）", async () => {
    // 消费上一条的要害：预算对账拿 `userTotals` 当基准，它冻结就等于 block 失效。
    const ctx = await setup()
    try {
      const rules = [{ scope: "user:alice", metric: "tokens" as const, limit: 3000, action: "block" as const }]
      await ctx.usage.record({ sessionId: ctx.session.id, user: "alice", kind: "chat" }, { inputTokens: 1000, outputTokens: 0 })
      const before = await evaluateBudget({
        rules,
        user: "alice",
        userUsage: () => ctx.usage.userTotals({ user: "alice" }),
        globalUsage: () => ctx.usage.userTotals({}),
      })
      expect(before.blocked.length).toBe(0) // 1000 < 3000
      await ctx.usage.record({ sessionId: ctx.session.id, user: "alice", kind: "chat" }, { inputTokens: 4000, outputTokens: 0 })
      const after = await evaluateBudget({
        rules,
        user: "alice",
        userUsage: () => ctx.usage.userTotals({ user: "alice" }),
        globalUsage: () => ctx.usage.userTotals({}),
      })
      // 5000 > 3000：必须立即阻断（旧实现这里报 1000、继续放行）
      expect(after.blocked.length).toBe(1)
      expect(after.blocked[0]!.used).toBe(5000)
    } finally {
      ctx.cleanup()
    }
  })

  test("区间外的调用不计入聚合", async () => {
    const ctx = await setup()
    try {
      await ctx.usage.record({ sessionId: ctx.session.id, user: "alice", kind: "chat" }, { inputTokens: 1000, outputTokens: 100 })
      await new Promise((r) => setTimeout(r, 30))
      const future = await ctx.usage.summary({ from: Date.now() + 60_000, to: Date.now() + 120_000 })
      expect(future.totals.calls).toBe(0)
    } finally {
      ctx.cleanup()
    }
  })

  test("损坏的 meta.json 计入 skipped（看板数字偏少时能自证原因）", async () => {
    // 回归：`this.skipped` 以前只声明与清零、从不累加，summary.skipped 恒为 0——
    // 而 types.ts 承诺它是“扫描期间跳过的损坏/不可读会话数”。坏数据不影响其他会话照样统计。
    const ctx = await setup()
    try {
      await ctx.usage.record({ sessionId: ctx.session.id, user: "alice", kind: "chat" }, { inputTokens: 10, outputTokens: 1 })
      // 另造一个 meta.json 写坏的会话目录（不在 store 缓存里，只存在于磁盘）
      const badDir = join(ctx.home, "users", "alice", "sessions", "zz", "yy", "badsession0001")
      mkdirSync(badDir, { recursive: true })
      writeFileSync(join(badDir, "meta.json"), "{ 半写的坏 JSON")
      const sum = await ctx.usage.summary({ from: Date.now() - 3600_000, to: Date.now() + 3600_000 })
      expect(sum.skipped).toBeGreaterThanOrEqual(1)
      // 完好会话照常统计（坏一个不得拖垮全部）
      expect(sum.totals.input).toBeGreaterThanOrEqual(10)
    } finally {
      ctx.cleanup()
    }
  })
})

describe("计价", () => {
  test("完整表形态：区分命中/未命中/输出三段计价", () => {
    const table = parsePricing(JSON.stringify({ currency: "CNY", cacheDiscount: 0.25, rules: { m: { input: 2, output: 8 } } }))!
    const cost = computeCost({ input: 1_000_000, output: 1_000_000, cached: 500_000, calls: 1 }, table, "m")!
    // 未命中 50 万 × 2/百万 + 命中 50 万 × 0.5/百万 + 输出 100 万 × 8/百万
    expect(cost.amount).toBeCloseTo(1 + 0.25 + 8, 4)
    expect(cost.currency).toBe("CNY")
    expect(cost.complete).toBe(true)
  })

  test("简写形态（直接以模型名为键）等价", () => {
    const table = parsePricing(JSON.stringify({ m: { input: 2, output: 8 } }))!
    expect(table.rules.m).toEqual({ input: 2, output: 8 })
  })

  test("表外模型不产金额且 complete=false（不猜价）", () => {
    const table = parsePricing(JSON.stringify({ known: { input: 2, output: 8 } }))!
    const cost = computeCost({ input: 100, output: 10, cached: 0, calls: 1 }, table, "unknown")!
    expect(cost.amount).toBe(0)
    expect(cost.complete).toBe(false)
    expect(cost.unknownModels).toEqual(["unknown"])
  })

  test("未配置计价表 → 不产出费用（宁缺勿猜）", () => {
    expect(parsePricing(undefined)).toBeUndefined()
    expect(parsePricing("")).toBeUndefined()
    expect(parsePricing("not json")).toBeUndefined()
    expect(computeCost({ input: 1, output: 1, cached: 0, calls: 1 }, undefined)).toBeUndefined()
  })

  test("多模型分别计价后求和", () => {
    const table = parsePricing(JSON.stringify({ a: { input: 1, output: 1 }, b: { input: 2, output: 2 } }))!
    const cost = computeCostByModel(
      [
        { model: "a", totals: { input: 1_000_000, output: 0, cached: 0, calls: 1 } },
        { model: "b", totals: { input: 1_000_000, output: 0, cached: 0, calls: 1 } },
      ],
      table,
    )!
    expect(cost.amount).toBeCloseTo(3, 6)
    expect(cost.complete).toBe(true)
  })
})

describe("趋势桶", () => {
  test("日桶按本地日历日对齐，跨日不进错桶", () => {
    const t = new Date(2026, 2, 15, 23, 30).getTime()
    const start = bucketStart(t, "day")
    const d = new Date(start)
    expect([d.getFullYear(), d.getMonth(), d.getDate(), d.getHours()]).toEqual([2026, 2, 15, 0])
    expect(nextBucket(start, "day")).toBe(new Date(2026, 2, 16, 0, 0).getTime())
  })

  test("周桶以周一为一周之始（周日回退 6 天而不是前进）", () => {
    // 2026-03-15 是周日
    const sunday = new Date(2026, 2, 15, 12, 0).getTime()
    const start = bucketStart(sunday, "week")
    const d = new Date(start)
    expect([d.getMonth(), d.getDate()]).toEqual([2, 9]) // 回到周一 3/9
  })

  test("区间内空桶照样补齐（折线不会把没数据的日子压缩掉）", () => {
    const from = new Date(2026, 0, 1).getTime()
    const to = new Date(2026, 0, 6).getTime()
    expect(bucketStarts(from, to, "day").length).toBe(5)
  })

  test("自动粒度：短区间用小时、长区间用日/周/月", () => {
    const DAY = 86_400_000
    expect(autoBucket(0, DAY)).toBe("hour")
    expect(autoBucket(0, 10 * DAY)).toBe("day")
    expect(autoBucket(0, 200 * DAY)).toBe("week")
    expect(autoBucket(0, 800 * DAY)).toBe("month")
  })

  test("命中率与合计口径", () => {
    expect(cacheHitRate({ input: 100, output: 0, cached: 80, calls: 1 })).toBeCloseTo(0.8)
    expect(cacheHitRate({ input: 0, output: 0, cached: 0, calls: 1 })).toBe(0)
    expect(tokensOf({ input: 100, output: 20, cached: 0, calls: 1 })).toBe(120)
  })
})

describe("预算", () => {
  test("解析：数组形态与简写对象形态都支持，非法条目单独跳过", () => {
    const rules = parseBudgetRules(JSON.stringify([{ scope: "user:alice", metric: "tokens", limit: 100 }, { scope: "" }, { scope: "session:s1", limit: -5 }]))
    expect(rules.length).toBe(1)
    expect(rules[0]).toMatchObject({ scope: "user:alice", metric: "tokens", limit: 100 })
    const short = parseBudgetRules(JSON.stringify({ "user:bob": 500 }))
    expect(short[0]).toMatchObject({ scope: "user:bob", metric: "tokens", limit: 500, action: "warn" })
    expect(parseBudgetRules("坏 JSON")).toEqual([])
    expect(BUDGET_ENV).toBe("GEBAI_USAGE_BUDGET")
  })

  test("超阈只告警（缺省）与显式阻断区分开", async () => {
    const usage = { input: 900, output: 200, cached: 0, calls: 1, estimated: 0 }
    const warn = await evaluateBudget({ rules: [{ scope: "session:s1", metric: "tokens", limit: 1000 }], sessionUsage: usage, sessionId: "s1", user: "alice" })
    expect(warn.warnings.length).toBe(1)
    expect(warn.blocked.length).toBe(0)
    const block = await evaluateBudget({ rules: [{ scope: "session:s1", metric: "tokens", limit: 1000, action: "block" }], sessionUsage: usage, sessionId: "s1", user: "alice" })
    expect(block.blocked.length).toBe(1)
    expect(block.blocked[0]!.used).toBe(1100)
    expect(toTotals(usage).calls).toBe(1)
  })

  test("未超阈不产生告警；别的会话规则不参与当前会话对账", async () => {
    const usage = { input: 10, output: 10, cached: 0, calls: 1, estimated: 0 }
    const status = await evaluateBudget({
      rules: [
        { scope: "session:s1", metric: "tokens", limit: 1000 },
        { scope: "session:other", metric: "tokens", limit: 1 },
      ],
      sessionUsage: usage,
      sessionId: "s1",
      user: "alice",
    })
    expect(status.warnings.length).toBe(0)
    expect(status.rules.length).toBe(1)
  })

  test("`user:` / `global` 按传入的真实总量对账，不是当前会话量", async () => {
    // 回归：以前调用方把「当前会话」的累计当用户总值传进 `userUsage`，而 `global` 直接取
    // `sessionUsage`——两个 scope 实际都只是“换了个名字的会话级”：用户开 10 个会话各烧 50 万
    // 也不会告警，`block` 更可绕过（新会话累计为 0）。
    const sessionUsage = { input: 100, output: 0, cached: 0, calls: 1, estimated: 0 }
    const status = await evaluateBudget({
      rules: [
        { scope: "user:alice", metric: "tokens", limit: 1000, action: "block" },
        { scope: "global", metric: "tokens", limit: 5000, action: "warn" },
      ],
      sessionUsage,
      sessionId: "s1",
      user: "alice",
      userUsage: async () => ({ input: 900, output: 200, cached: 0, calls: 5 }),
      globalUsage: async () => ({ input: 8000, output: 500, cached: 0, calls: 40 }),
    })
    const userRule = status.rules.find((r) => r.scope === "user:alice")!
    const globalRule = status.rules.find((r) => r.scope === "global")!
    expect(userRule.used).toBe(1100) // 用户总量，而不是会话的 100
    expect(globalRule.used).toBe(8500) // 全站总量
    expect(status.blocked.map((b) => b.scope)).toEqual(["user:alice"])
    expect(status.warnings.map((w) => w.scope)).toEqual(["global"])
  })

  test("`global` 的 cost 也按全站总量折算（不是会话量）", async () => {
    // 以前 `metric=cost` 一律拿当前会话去 computeCostByModel，于是 user/global 的金额规则
    // 也只看单个会话——明明是“全站花了多少钱”，算出来的却是“这个会话花了多少钱”。
    const pricing = parsePricing(
      JSON.stringify({ currency: "CNY", rules: { default: { input: 2, output: 10 } } }),
    )!
    const status = await evaluateBudget({
      rules: [{ scope: "global", metric: "cost", limit: 1, action: "warn" }],
      sessionUsage: { input: 0, output: 0, cached: 0, calls: 1, estimated: 0 },
      sessionId: "s1",
      user: "alice",
      globalUsage: async () => ({ input: 1_000_000, output: 0, cached: 0, calls: 1 }),
      pricing,
      sessionModel: "default",
    })
    // 100 万 input × 2 元/百万 = 2 元 → 超过 limit=1
    expect(status.warnings.length).toBe(1)
    expect(status.warnings[0]!.used).toBeCloseTo(2)
  })
})

describe("明细文件位置", () => {
  test("usage.jsonl 与 chat.json 同目录（会话归档/删除随之带走，不留孤儿数据）", async () => {
    const ctx = await setup()
    try {
      await ctx.usage.record({ sessionId: ctx.session.id, user: "alice", kind: "chat" }, { inputTokens: 1 })
      await new Promise((r) => setTimeout(r, 30))
      const dir = ctx.store.getSessionDir(ctx.session.id, "alice")
      const { existsSync } = await import("node:fs")
      expect(existsSync(join(dir, USAGE_FILE))).toBe(true)
      expect(existsSync(join(dir, "chat.json"))).toBe(true)
    } finally {
      ctx.cleanup()
    }
  })
})

describe("明细行类型守卫", () => {
  test("readEntries 跳过损坏行（半行/坏 JSON 不让整次查询失败）", async () => {
    const ctx = await setup()
    try {
      const { appendFileSync } = await import("node:fs")
      const dir = ctx.store.getSessionDir(ctx.session.id, "alice")
      const good: UsageEntry = { at: Date.now(), model: "m", kind: "chat", input: 10, output: 1, measured: true }
      appendFileSync(join(dir, USAGE_FILE), `${JSON.stringify(good)}\n{坏行\n`)
      const rows = await ctx.usage.readEntries("alice", ctx.session.id)
      expect(rows.length).toBe(1)
      expect(rows[0]!.input).toBe(10)
    } finally {
      ctx.cleanup()
    }
  })
})
