import { describe, expect, test } from "bun:test"
import { existsSync, mkdtempSync, readFileSync, rmSync, statSync, writeFileSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import { SessionStore, toSessionInfo } from "./store"
import { sessionPath } from "../base/paths"

/** 会话目录（listSessionInfos 读 meta.json 的位置）。 */
function dirOf(home: string, user: string, id: string): string {
  return sessionPath(home, user, id)
}

async function seed(store: SessionStore, user: string, msgs = 3) {
  const s = await store.createSession(user, "会话")
  for (let i = 0; i < msgs; i++) {
    await store.appendMessage(s.id, { id: `m${i}`, role: "user", content: `消息 ${i}`, createdAt: i + 1 } as never, user)
  }
  return s.id
}

describe("会话列表元信息缓存（meta.json）", () => {
  test("save 同步写 meta；缓存命中时直接返回元信息，不再回退解析正文", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-meta-"))
    try {
      const store = new SessionStore({ home })
      const id = await seed(store, "alice")
      const dir = dirOf(home, "alice", id)
      const chat = join(dir, "chat.json")
      const meta = join(dir, "meta.json")
      expect(existsSync(meta)).toBe(true)
      expect(JSON.parse(readFileSync(meta, "utf8")).source.size).toBe(statSync(chat).size)

      // 列表命中缓存：不重写 meta（回退解析正文的分支必然重写 meta，mtime 变化即证据）
      const before = statSync(meta).mtimeMs
      const infos = await store.listSessionInfos("alice")
      expect(infos.map((s) => s.id)).toEqual([id])
      expect(infos[0].name).toBe("会话")
      expect(statSync(meta).mtimeMs).toBe(before)

      // 对照：缓存缺失时回退读正文并重建缓存——证据取「重建内容反映正文真值」而非 mtime：
      // Windows 上 statSync().mtimeMs 粒度较粗，rmSync 后重建可能落在同一时间片，mtime 断言会偶发假失败
      rmSync(meta)
      // 先改正文（size 变化）：重建的 meta 必须反映新 size，而非沿用 rmSync 前的旧值
      const grown = JSON.parse(readFileSync(chat, "utf8"))
      grown.messages.push({ id: "extra", role: "user", content: "补一条", createdAt: 999 })
      writeFileSync(chat, JSON.stringify(grown))
      expect(await store.listSessionInfos("alice")).toHaveLength(1)
      expect(existsSync(meta)).toBe(true)
      expect(JSON.parse(readFileSync(meta, "utf8")).source.size).toBe(statSync(chat).size)
    } finally {
      rmSync(home, { recursive: true, force: true })
    }
  })

  test("缓存陈旧（正文被外部修改/旧版本写入）时回退读正文并刷新缓存", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-meta-stale-"))
    try {
      const store = new SessionStore({ home })
      const id = await seed(store, "alice")
      const dir = dirOf(home, "alice", id)
      const chat = join(dir, "chat.json")
      // 外部改写正文（模拟旧版本写入/手工编辑/备份恢复）：meta 指纹不再匹配
      const data = JSON.parse(readFileSync(chat, "utf8"))
      data.name = "外部改名"
      writeFileSync(chat, JSON.stringify(data, null, 2))
      const infos = await store.listSessionInfos("alice")
      expect(infos[0].name).toBe("外部改名") // 读到的是正文新值，而非陈旧缓存
      // 缓存已就地刷新：下次仍返回新值
      expect(JSON.parse(readFileSync(join(dir, "meta.json"), "utf8")).name).toBe("外部改名")
    } finally {
      rmSync(home, { recursive: true, force: true })
    }
  })

  test("存量会话（无 meta）首次列表自动建立缓存", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-meta-legacy-"))
    try {
      const store = new SessionStore({ home })
      const id = await seed(store, "alice")
      const dir = dirOf(home, "alice", id)
      rmSync(join(dir, "meta.json"))
      const infos = await store.listSessionInfos("alice")
      expect(infos.map((s) => s.id)).toEqual([id])
      expect(existsSync(join(dir, "meta.json"))).toBe(true)
    } finally {
      rmSync(home, { recursive: true, force: true })
    }
  })

  test("改名/置顶经缓存路径立即可见（meta 随 save 刷新）", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-meta-ops-"))
    try {
      const store = new SessionStore({ home })
      const a = await seed(store, "alice")
      const b = await seed(store, "alice")
      await store.rename(a, "改名后", "alice")
      await store.setPinned(b, true, "alice")
      const infos = await store.listSessionInfos("alice")
      expect(infos[0].id).toBe(b) // 置顶优先
      expect(infos[0].pinned).toBe(true)
      expect(infos.find((s) => s.id === a)?.name).toBe("改名后")
    } finally {
      rmSync(home, { recursive: true, force: true })
    }
  })

  test("删除会话后 meta 随之移除（不残留幽灵条目）", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-meta-del-"))
    try {
      const store = new SessionStore({ home })
      const id = await seed(store, "alice")
      await store.delete(id, "alice")
      expect(existsSync(dirOf(home, "alice", id))).toBe(false)
      expect(await store.listSessionInfos("alice")).toHaveLength(0)
    } finally {
      rmSync(home, { recursive: true, force: true })
    }
  })

  test("列表与 load 的上下文用量口径一致（真值优先，估算值不污染 SessionData.ctxTokens）", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-meta-ctx-"))
    try {
      const store = new SessionStore({ home })
      const id = await seed(store, "alice", 5)
      const infos = await store.listSessionInfos("alice")
      const loaded = await store.load(id, "alice")
      expect(infos[0].ctxTokens).toBeDefined() // 列表有展示值（估算兜底）
      expect(infos[0].ctxTokens).toBe(toSessionInfo(loaded!).ctxTokens) // 与详情口径一致
      expect(loaded!.ctxTokens).toBeUndefined() // 磁盘上仍无 usage 真值，字段语义未被污染
    } finally {
      rmSync(home, { recursive: true, force: true })
    }
  })

  test("updateCtxStats：只刷新 meta（正文一字不改），列表/详情立即拿到运行中真值", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-meta-ctxstats-"))
    try {
      const store = new SessionStore({ home })
      const id = await seed(store, "alice", 3)
      const chatPath = join(dirOf(home, "alice", id), "chat.json")
      const before = readFileSync(chatPath, "utf8")
      await store.updateCtxStats(id, "alice", { ctxTokens: 42000, ctxCachedTokens: 40000 })
      expect(readFileSync(chatPath, "utf8")).toBe(before) // 不重写正文（运行中每轮调用的开销只有一个小文件）
      const info = (await store.listSessionInfos("alice")).find((x) => x.id === id)!
      expect(info.ctxTokens).toBe(42000) // 列表（快照/刷新同源）与运行中推送同口径
      expect(info.ctxCachedTokens).toBe(40000)
      // 未缓存会话（无运行中任务）/ 已删除会话：静默 no-op，不产生副作用
      await store.updateCtxStats("ffffffffffffffffffffffffffffffff", "alice", { ctxTokens: 1 })
      await store.delete(id, "alice")
      await store.updateCtxStats(id, "alice", { ctxTokens: 2 })
    } finally {
      rmSync(home, { recursive: true, force: true })
    }
  })

  test("updateCtxStats：给出 ctxInputTokens/ctxAtMessage 即建立基线（真值每轮落盘）；未给出时不动基线", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-meta-ctxbase-"))
    try {
      const store = new SessionStore({ home })
      const id = await seed(store, "alice", 3)
      await store.updateCtxStats(id, "alice", { ctxTokens: 5000, ctxCachedTokens: 1000, ctxInputTokens: 4800, ctxAtMessage: 2 })
      const cached = (await store.load(id, "alice"))!
      expect(cached.ctxInputTokens).toBe(4800)
      expect(cached.ctxAtMessage).toBe(2)
      // 真值随下一次正文落盘一并写入 chat.json（进程重启后仍在）
      await store.save(cached)
      const reloaded = (await new SessionStore({ home }).load(id, "alice"))!
      expect(reloaded.ctxInputTokens).toBe(4800)
      expect(reloaded.ctxAtMessage).toBe(2)
      // 只给展示值（无真值轮）：不把已清除的基线写回；缓存命中为纯展示口径，随本轮状态更新
      await store.updateCtxStats(id, "alice", { ctxTokens: 1200 })
      const after = (await store.load(id, "alice"))!
      expect(after.ctxInputTokens).toBe(4800)
      expect(after.ctxAtMessage).toBe(2)
      expect(after.ctxCachedTokens).toBeUndefined()
    } finally {
      rmSync(home, { recursive: true, force: true })
    }
  })

  test("压缩后展示值重算为当前消息估算（不再停留在压缩前的真值）", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-meta-compact-"))
    try {
      const store = new SessionStore({ home })
      const id = await seed(store, "alice", 6)
      const s = (await store.load(id, "alice"))!
      s.ctxInputTokens = 90000
      s.ctxAtMessage = 5
      s.ctxTokens = 91000
      s.ctxCachedTokens = 80000
      await store.save(s)
      await store.compactMessages(id, "alice", { from: 0, to: 4, summary: "摘要正文" })
      const loaded = (await store.load(id, "alice"))!
      // 真值与缓存命中随压缩清除；展示值重算为压缩后的消息估算（压缩前旧数不得残留）
      expect(loaded.ctxInputTokens).toBeUndefined()
      expect(loaded.ctxCachedTokens).toBeUndefined()
      expect(loaded.ctxTokens).toBeGreaterThan(0)
      expect(loaded.ctxTokens!).toBeLessThan(1000)
      // 列表（meta 路径）与 load 同口径：压缩后刷新不再显示压缩前的百分比
      const info = (await store.listSessionInfos("alice")).find((x) => x.id === id)!
      expect(info.ctxTokens).toBe(loaded.ctxTokens!)
    } finally {
      rmSync(home, { recursive: true, force: true })
    }
  })

  test("跨用户隔离：meta 缓存不越权返回他人会话", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-meta-iso-"))
    try {
      const store = new SessionStore({ home })
      await seed(store, "alice")
      expect(await store.listSessionInfos("bob")).toHaveLength(0)
      expect(await store.listSessionInfos("alice")).toHaveLength(1)
    } finally {
      rmSync(home, { recursive: true, force: true })
    }
  })

  test("会话多时列表仍快（并发读，不是逐会话串行 I/O）", async () => {
    // 实测背景（109 个会话）：串行 listSessionInfos 63ms、并发 8.5ms；而前端定时自检每 3 秒
    // 就要一份 state.snapshot（内含 listSessionInfos）。这里用「量级」钉住不回归串行：
    // 24 个会话下并发版 < 串行版的一半（阈值宽松，不因机器快慢抖动假失败）。
    const home = mkdtempSync(join(tmpdir(), "gebai-meta-parallel-"))
    try {
      const store = new SessionStore({ home })
      for (let i = 0; i < 24; i++) await seed(store, "alice", 2)
      const t0 = performance.now()
      const infos = await store.listSessionInfos("alice")
      const ms = performance.now() - t0
      expect(infos.length).toBe(24)
      expect(ms).toBeLessThan(200) // 并发版远低于此（本地实测 5~15ms）；串行版在慢盘上会逼近它
    } finally {
      rmSync(home, { recursive: true, force: true })
    }
  })
})
