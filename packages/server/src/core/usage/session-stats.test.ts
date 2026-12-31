import { describe, expect, test } from "bun:test"
import { mkdtempSync, rmSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import type { Message } from "@gebai/sdk"
import { SessionStore } from "../session/store"
import { agentOfTool, applyMessage, avgFirstReplySec, dayKey, emptyStats, isAsk, isReply, mergeStats, normalizeStats, recomputeStats } from "./session-stats"

const s = (id: string, role: string, content: string, extra: Partial<Message> = {}): Message => ({ id, role: role as Message["role"], content, createdAt: 1000, ...extra })

describe("提问口径", () => {
  test("用户消息计为提问；引擎注入/子会话存档/压缩摘要不算", () => {
    expect(isAsk(s("1", "user", "帮我看看"))).toBe(true)
    expect(isAsk(s("2", "user", "提醒", { engineNote: "verify" }))).toBe(false)
    expect(isAsk(s("3", "user", "子会话过程", { subSession: true }))).toBe(false)
    expect(isAsk(s("4", "user", "摘要", { compacted: true }))).toBe(false)
    expect(isAsk(s("5", "assistant", "回答"))).toBe(false)
  })

  test("群会话他人发言（带 speaker）同样算一次提问", () => {
    expect(isAsk(s("1", "user", "张三：帮忙", { speaker: { name: "张三", role: "成员", userId: "u2" } }))).toBe(true)
  })
})

describe("回复与首响应", () => {
  test("只有带正文的 assistant 才算「看到回复」", () => {
    expect(isReply(s("1", "assistant", "结果如下"))).toBe(true)
    expect(isReply(s("2", "assistant", ""))).toBe(false)
    expect(isReply(s("3", "assistant", "", { toolCalls: [{ id: "t", name: "ls", arguments: {} }] }))).toBe(false)
    expect(isReply(s("4", "assistant", "子会话过程", { subSession: true }))).toBe(false)
    expect(isReply({ id: "5", role: "assistant", content: [{ type: "text", text: "块正文" }] as unknown as Message["content"], createdAt: 1 })).toBe(true)
  })

  test("首响应 = 提问到第一条有正文回复的时间差；中间空轮不算样本", () => {
    const st = emptyStats()
    applyMessage(st, s("u1", "user", "问题", { createdAt: 1000 }), new Set())
    applyMessage(st, s("a1", "assistant", "", { createdAt: 1500, toolCalls: [{ id: "t", name: "ls", arguments: {} }] }), new Set())
    expect(st.replyN).toBe(0) // 工具轮不是"答上来了"
    applyMessage(st, s("a2", "assistant", "答案", { createdAt: 4000 }), new Set())
    expect(st.replyN).toBe(1)
    expect(st.replySumMs).toBe(3000)
    expect(avgFirstReplySec(st)).toBeCloseTo(3)
  })

  test("连发两条提问时，首响归属于最早的未答提问", () => {
    const st = emptyStats()
    applyMessage(st, s("u1", "user", "问 1", { createdAt: 100 }), new Set())
    applyMessage(st, s("u2", "user", "问 2", { createdAt: 900 }), new Set())
    applyMessage(st, s("a1", "assistant", "答", { createdAt: 1100 }), new Set())
    expect(st.asks).toBe(2)
    expect(st.replySumMs).toBe(1000) // 从 100 起算
  })

  test("轮次 = assistant 消息条数（含纯工具轮），与提问数分开", () => {
    const st = emptyStats()
    applyMessage(st, s("u1", "user", "问题", { createdAt: 1 }), new Set())
    applyMessage(st, s("a1", "assistant", "", { createdAt: 2 }), new Set())
    applyMessage(st, s("a2", "assistant", "答", { createdAt: 3 }), new Set())
    expect(st.asks).toBe(1)
    expect(st.turns).toBe(2)
  })
})

describe("子Agent 与项目归属", () => {
  test("工具名 {agent}_{tool} 且该 agent 装载过 → 计入该 agent", () => {
    const loaded = new Set(["train_system", "code"])
    expect(agentOfTool("train_system_list", loaded)).toBe("train_system")
    expect(agentOfTool("code_edit", loaded)).toBe("code")
    // 子Agent 名自身带下划线时必须按最长装载名匹配（按首个 _ 切分会得到 "train"，永远匹配不上）
    expect(agentOfTool("self_optimize_run_tests", new Set(["self_optimize"]))).toBe("self_optimize")
    expect(agentOfTool("storage_audit_query", new Set(["storage_audit", "storage"]) )).toBe("storage_audit")
    // 未装载的前缀不算（避免把普通工具的 snake_case 名误判成子Agent）
    expect(agentOfTool("file_read", loaded)).toBeUndefined()
    expect(agentOfTool("ls", loaded)).toBeUndefined()
  })

  test("同一条消息里的多个子Agent 调用分别归属；project 参数计入项目使用", () => {
    const st = emptyStats()
    applyMessage(
      st,
      s("a1", "assistant", "", {
        createdAt: 1,
        toolCalls: [
          { id: "t1", name: "train_system_list", arguments: { project: "modeltrain-be" } },
          { id: "t2", name: "code_read", arguments: { project: "finops" } },
          { id: "t3", name: "code_read", arguments: { path: "a.ts" } },
        ],
      }),
      new Set(["train_system", "code"]),
    )
    expect(st.agents).toEqual({ train_system: 1, code: 2 })
    expect(st.projects).toEqual({ "modeltrain-be": 1, finops: 1 })
    expect(st.toolCalls).toBe(3)
  })

  test("装载提示词消息登记装载事实，其后同批调用才归属正确", () => {
    const msgs: Message[] = [
      s("l1", "system", "子Agent 提示词", { loadedAgent: "jianmu" }),
      s("a1", "assistant", "", { toolCalls: [{ id: "t", name: "jianmu_scene", arguments: {} }] }),
    ]
    const st = recomputeStats(msgs)
    expect(st.agents).toEqual({ jianmu: 1 })
  })
})

describe("按日分桶与重算", () => {
  test("按本地自然日分桶（运营看板的「今天」是用户日历上的今天）", () => {
    const at = new Date(2026, 4, 6, 15, 30).getTime()
    const st = emptyStats()
    applyMessage(st, s("u1", "user", "问", { createdAt: at }), new Set())
    expect(dayKey(at)).toBe("2026-05-06")
    expect(st.days["2026-05-06"]!.asks).toBe(1)
  })

  test("全量重算与增量累计结果一致（截断/压缩后的口径正确）", () => {
    const msgs: Message[] = [
      { id: "l", role: "system", content: "x", loadedAgent: "code", createdAt: 1 },
      { id: "u1", role: "user", content: "问", createdAt: 1000 },
      { id: "a1", role: "assistant", content: "", createdAt: 1500, toolCalls: [{ id: "t", name: "code_read", arguments: { project: "p" } }] },
      { id: "a2", role: "assistant", content: "答", createdAt: 2000 },
      { id: "u2", role: "user", content: "再问", createdAt: 3000 },
      { id: "a3", role: "assistant", content: "再答", createdAt: 4000 },
    ]
    const incremental = emptyStats()
    const loaded = new Set<string>()
    for (const m of msgs) {
      if (m.loadedAgent) loaded.add(m.loadedAgent)
      applyMessage(incremental, m, loaded)
    }
    const recomputed = recomputeStats(msgs)
    expect(recomputed.asks).toBe(incremental.asks)
    expect(recomputed.turns).toBe(incremental.turns)
    expect(recomputed.replySumMs).toBe(incremental.replySumMs)
    expect(recomputed.agents).toEqual(incremental.agents)
    expect(recomputed.projects).toEqual(incremental.projects)
    expect(recomputed.watermark).toBe("a3")
  })

  test("统计归并（多会话合并成一行）逐项相加", () => {
    const a = emptyStats()
    applyMessage(a, s("u1", "user", "问", { createdAt: 1 }), new Set())
    applyMessage(a, s("a1", "assistant", "答", { createdAt: 2 }), new Set())
    const b = emptyStats()
    applyMessage(b, s("u2", "user", "问", { createdAt: 3 }), new Set())
    const merged = mergeStats(emptyStats(), a)
    mergeStats(merged, b)
    expect(merged.asks).toBe(2)
    expect(merged.turns).toBe(1)
    expect(merged.replyN).toBe(1)
  })

  test("归一化丢弃脏值（旧数据/手改不得让看板出现 NaN）", () => {
    const st = normalizeStats({ asks: -3, turns: "x", replySumMs: 100, replyN: 2, days: { "2026-01-01": { asks: 1, turns: 2, replySumMs: 0, replyN: 0 }, bad: { asks: 9 } }, agents: { code: 2, zero: 0 } })!
    expect(st.asks).toBe(0)
    expect(st.turns).toBe(0)
    expect(st.replySumMs).toBe(100)
    expect(st.days["2026-01-01"]!.asks).toBe(1)
    expect(st.days.bad).toBeUndefined()
    expect(st.agents).toEqual({ code: 2 })
  })
})

describe("与会话存储集成", () => {
  test("appendMessage 增量维护统计，并写进 meta.json 供看板零成本读取", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-stats-"))
    try {
      const store = new SessionStore({ home })
      const session = await store.createSession("alice")
      await store.appendMessage(session.id, s("u1", "user", "帮我看下训练系统", { createdAt: 1000 }))
      await store.appendMessage(session.id, s("a1", "assistant", "好的", { createdAt: 3000 }))
      const loaded = await store.load(session.id, "alice")
      expect(loaded!.stats).toMatchObject({ asks: 1, turns: 1, replyN: 1, replySumMs: 2000 })
      // 列表接口只读 meta.json：交互摘要随之可取
      const infos = await store.listSessionInfos("alice")
      expect(infos[0]!.stat).toMatchObject({ asks: 1, turns: 1 })
      expect(infos[0]!.stat!.avgFirstReplySec).toBeCloseTo(2)
    } finally {
      rmSync(home, { recursive: true, force: true })
    }
  })

  test("截断消息后统计随剩余正文重算（不残留已删消息的贡献）", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-stats-trunc-"))
    try {
      const store = new SessionStore({ home })
      const session = await store.createSession("alice")
      await store.appendMessage(session.id, s("u1", "user", "问 1", { createdAt: 1000 }))
      await store.appendMessage(session.id, s("a1", "assistant", "答 1", { createdAt: 2000 }))
      await store.appendMessage(session.id, s("u2", "user", "问 2", { createdAt: 3000 }))
      await store.appendMessage(session.id, s("a2", "assistant", "答 2", { createdAt: 4000 }))
      expect((await store.load(session.id, "alice"))!.stats!.asks).toBe(2)
      await store.truncateMessages(session.id, "alice", "u2")
      const after = await store.load(session.id, "alice")
      expect(after!.stats!.asks).toBe(1)
      expect(after!.stats!.turns).toBe(1)
    } finally {
      rmSync(home, { recursive: true, force: true })
    }
  })
})
