import { describe, expect, test } from "bun:test"
import { mkdirSync, mkdtempSync, rmSync, writeFileSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import { UsageStore } from "./store"
import { aggregateOps, dayKeysInRange, type OpsSessionInput } from "./ops"
import { emptyStats, type SessionStats } from "./session-stats"

/** 构造一个会话统计：指定若干日的提问/轮次/首响与字典维度。 */
function statsOf(days: Record<string, { asks?: number; turns?: number; replySumMs?: number; replyN?: number }>, extra: Partial<SessionStats> = {}): SessionStats {
  const st = emptyStats()
  for (const [k, v] of Object.entries(days)) {
    st.days[k] = { asks: v.asks ?? 0, turns: v.turns ?? 0, replySumMs: v.replySumMs ?? 0, replyN: v.replyN ?? 0 }
    st.asks += v.asks ?? 0
    st.turns += v.turns ?? 0
    st.replySumMs += v.replySumMs ?? 0
    st.replyN += v.replyN ?? 0
  }
  Object.assign(st, extra)
  return st
}

const D1 = new Date(2026, 2, 10).getTime()
const D2 = new Date(2026, 2, 11).getTime()
const D3 = new Date(2026, 2, 12).getTime()
const TO = new Date(2026, 2, 13).getTime()

describe("日期序列", () => {
  test("区间内逐日补齐（含首日，不含结束日）", () => {
    const keys = dayKeysInRange(D1, new Date(2026, 2, 13).getTime())
    expect(keys).toEqual(["2026-03-10", "2026-03-11", "2026-03-12"])
  })

  test("空区间返回空数组", () => {
    expect(dayKeysInRange(D2, D1)).toEqual([])
  })
})

describe("看板聚合", () => {
  const sessions: OpsSessionInput[] = [
    {
      sessionId: "s1",
      user: "alice",
      messageCount: 20,
      stats: statsOf(
        { "2026-03-10": { asks: 3, turns: 6, replySumMs: 9000, replyN: 3 }, "2026-03-11": { asks: 1, turns: 2, replySumMs: 3000, replyN: 1 } },
        { agents: { code: 5 }, projects: { "modeltrain-be": 7 } },
      ),
    },
    {
      sessionId: "s2",
      user: "bob",
      messageCount: 10,
      stats: statsOf({ "2026-03-10": { asks: 2, turns: 4, replySumMs: 4000, replyN: 2 } }, { agents: { code: 1, jianmu: 3 }, projects: { finops: 4 } }),
    },
    // 区间内无活动：整体不计入（避免把老会话算进本期）
    { sessionId: "s3", user: "carol", stats: statsOf({ "2026-02-01": { asks: 10, turns: 20 } }, { projects: { finops: 9 } }) },
    // 无统计（旧会话）：跳过而非算 0
    { sessionId: "s4", user: "dave" },
  ]

  const ops = aggregateOps(sessions, D1, TO, { topWorkspaces: 5 })

  test("总量只统计区间内有活动的会话", () => {
    expect(ops.totals.sessions).toBe(2)
    expect(ops.totals.users).toBe(2)
    expect(ops.totals.questions).toBe(6) // 3+1+2
    expect(ops.totals.turns).toBe(12) // 6+2+4
    expect(ops.totals.active_days).toBe(2)
  })

  test("逐日走势覆盖区间每一格，空日补 0（折线不被压缩）", () => {
    expect(ops.daily.map((d) => d.date)).toEqual(["2026-03-10", "2026-03-11", "2026-03-12"])
    const d1 = ops.daily[0]!
    expect(d1.questions).toBe(5)
    expect(d1.users).toBe(2)
    expect(d1.sessions).toBe(2)
    const d3 = ops.daily[2]!
    expect(d3.questions).toBe(0)
    expect(d3.users).toBe(0)
  })

  test("当日平均首响由样本加权（无样板的日给 null，不画 0 秒）", () => {
    // D1: (9000+4000)/(3+2)/1000 = 2.6 秒
    expect(ops.daily[0]!.avg_first_response_sec).toBe(2.6)
    expect(ops.daily[2]!.avg_first_response_sec).toBeNull()
  })

  test("按项目归属：取会话主项目，提问/轮次整场计入", () => {
    const ws = new Map(ops.by_workspace.map((w) => [w.workspace, w]))
    expect(ws.get("modeltrain-be")).toMatchObject({ questions: 4, turns: 8, sessions: 1 })
    expect(ws.get("finops")).toMatchObject({ questions: 2, turns: 4, sessions: 1 })
    // 老会话（区间外）不计入
    expect(ws.get("finops")!.sessions).toBe(1)
  })

  test("项目占比按全量提问算", () => {
    const ws = new Map(ops.by_workspace.map((w) => [w.workspace, w]))
    expect(ws.get("modeltrain-be")!.pct).toBeCloseTo(4 / 6, 4)
  })

  test("Top 项目按提问数降序截取", () => {
    expect(ops.top_workspaces.length).toBe(2)
    expect(ops.top_workspaces[0]!.workspace).toBe("modeltrain-be")
  })

  test("子Agent 分布按调用数降序，占比按全部子Agent 调用算", () => {
    const cat = new Map(ops.categories.map((c) => [c.name, c]))
    expect(cat.get("code")!.count).toBe(6) // s1 的 5 + s2 的 1
    expect(cat.get("jianmu")!.count).toBe(3)
    expect(ops.categories[0]!.name).toBe("code")
    expect(cat.get("code")!.pct).toBeCloseTo(6 / 9, 4)
  })

  test("子Agent 的当日分摊：按当日轮次占比计入对应日（日粒度不重复计总量）", () => {
    const d1 = ops.daily[0]!
    const d2 = ops.daily[1]!
    const codeD1 = d1.cats.find((c) => c.name === "code")!.count
    const codeD2 = d2.cats.find((c) => c.name === "code")!.count
    // s1 的 5 次调用按轮次 6:2 分摊到两天；s2 的 1 次全在 D1
    expect(codeD1).toBeGreaterThan(codeD2)
    expect(codeD1 + codeD2).toBeGreaterThanOrEqual(6)
  })

  test("日榜不出现 0 次的子Agent（分摊取整为 0 的行是噪声）", () => {
    for (const d of ops.daily) for (const c of d.cats) expect(c.count).toBeGreaterThan(0)
  })

  test("无项目记录的会话归入「未标注」（不静默丢掉）", () => {
    const only = aggregateOps([{ sessionId: "x", user: "u", stats: statsOf({ "2026-03-10": { asks: 1, turns: 1 } }) }], D1, TO)
    expect(only.by_workspace[0]!.workspace).toBe("未标注")
  })

  test("会话数/单场轮次派生指标自洽", () => {
    expect(ops.totals.avg_turns).toBeCloseTo(12 / 2, 2)
    expect(ops.totals.messages).toBe(30) // messageCount 20 + 10
  })
})

describe("看板聚合：空输入", () => {
  test("没有任何会话时给出完整的空结构（前端不必判空）", () => {
    const ops = aggregateOps([], D1, TO)
    expect(ops.totals.questions).toBe(0)
    expect(ops.totals.avg_first_response_sec).toBeNull()
    expect(ops.daily.length).toBe(3)
    expect(ops.by_workspace).toEqual([])
    expect(ops.categories).toEqual([])
  })
})

describe("UsageStore.opsSummary（端到端：只读 meta 快照）", () => {
  test("从会话目录的 meta.json 聚合出运营口径，且不依赖 usage.jsonl", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-ops-"))
    try {
      const usage = new UsageStore({ home, sessionDir: (sid, user) => join(home, "users", user, "sessions", sid.slice(0, 2), sid.slice(2, 4), sid) })
      // 造两个会话目录（只写 meta.json，不写 chat.json / usage.jsonl）
      const mk = (sid: string, name: string, stats: SessionStats) => {
        const dir = join(home, "users", "alice", "sessions", sid.slice(0, 2), sid.slice(2, 4), sid)
        mkdirSync(dir, { recursive: true })
        writeFileSync(join(dir, "meta.json"), JSON.stringify({ id: sid, name, userId: "alice", createdAt: D1, updatedAt: D2, messageCount: 8, stats }))
      }
      const s1 = "aa" + "bb" + "0".repeat(28)
      const s2 = "cc" + "dd" + "0".repeat(28)
      mk(s1, "会话一", statsOf({ "2026-03-10": { asks: 2, turns: 4, replySumMs: 4000, replyN: 2 } }, { agents: { code: 3 }, projects: { p1: 2 } }))
      mk(s2, "会话二", statsOf({ "2026-03-11": { asks: 1, turns: 2, replySumMs: 1000, replyN: 1 } }, { agents: { code: 1 }, projects: { p2: 5 } }))
      const ops = await usage.opsSummary({ from: D1, to: TO })
      expect(ops.totals.sessions).toBe(2)
      expect(ops.totals.questions).toBe(3)
      expect(ops.categories[0]!.name).toBe("code")
      expect(ops.by_workspace.length).toBe(2)
    } finally {
      rmSync(home, { recursive: true, force: true })
    }
  })

  test("多用户隔离：scopeUser 只扫该用户目录", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-ops-scope-"))
    try {
      const usage = new UsageStore({ home, sessionDir: (sid, user) => join(home, "users", user, "sessions", sid.slice(0, 2), sid.slice(2, 4), sid) })
      const mk = (user: string, sid: string) => {
        const dir = join(home, "users", user, "sessions", sid.slice(0, 2), sid.slice(2, 4), sid)
        mkdirSync(dir, { recursive: true })
        writeFileSync(join(dir, "meta.json"), JSON.stringify({ id: sid, userId: user, messageCount: 2, stats: statsOf({ "2026-03-10": { asks: 1, turns: 1 } }) }))
      }
      mk("alice", "aa" + "bb" + "1".repeat(28))
      mk("bob", "cc" + "dd" + "1".repeat(28))
      const only = await usage.opsSummary({ from: D1, to: TO, scopeUser: "alice" })
      expect(only.totals.sessions).toBe(1)
      const all = await usage.opsSummary({ from: D1, to: TO })
      expect(all.totals.sessions).toBe(2)
      // 两条会话的日期键都在区间内
      expect(all.daily.map((d) => d.date)).toContain("2026-03-10")
      expect(D3).toBeGreaterThan(D2)
    } finally {
      rmSync(home, { recursive: true, force: true })
    }
  })
})
