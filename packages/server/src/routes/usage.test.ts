/**
 * `/api/v1/usage/*` 的**跨用户导出契约**（`scope=entries` 的归属）。
 *
 * 为什么值得单独钉一条：`export?scope=entries&all=1` 里逐轮明细要按会话**真实归属人**去读
 * `usage.jsonl`，而早前写成用**请求者**（`user.id`）调 `store.load`——管理员 `all=1` 时
 * summary 扫出的是全站会话，而 `load(id, 请求者)` 对别人的会话恒返回 null，于是这个分支
 * 在他人会话上一行也导不出：**CSV 只有表头**，看上去像“这段时间真的没有调用”。
 * 同一时刻 `scope=sessions` 有数据、`summary.topSessions` 也有数据——三处口径不一致，极难察觉。
 *
 * 另一条：普通用户（非管理员）即使传 `all=1` 也只能导自己的（越权防线在 summary 的 scopeUser 上）。
 */
import { describe, expect, test } from "bun:test"
import { mkdirSync, mkdtempSync, rmSync, writeFileSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import { createApp, type AppDeps } from "../app"
import type { ServerConfig } from "../core/base/config"
import { UsageStore } from "../core/usage/store"
import { USAGE_FILE } from "../core/usage/store"

const dirs: string[] = []
function tmpHome(prefix = "usage-route-"): string {
  const d = mkdtempSync(join(tmpdir(), prefix))
  dirs.push(d)
  return d
}

/** 直接造一个「某用户的某会话」的落盘形态（meta.json + usage.jsonl），不走 SessionStore 写路径。 */
function seedSession(home: string, user: string, id: string, opts: { input: number; calls: number }): string {
  const dir = join(home, "users", user, "sessions", id.slice(0, 2), id.slice(2, 4), id)
  mkdirSync(dir, { recursive: true })
  writeFileSync(
    join(dir, "meta.json"),
    JSON.stringify({
      id,
      name: `会话 ${id.slice(0, 4)}`,
      userId: user,
      createdAt: 1,
      updatedAt: 2,
      messageCount: opts.calls,
      usage: { input: opts.input, output: 10, cached: 0, calls: opts.calls, estimated: 0 },
    }),
  )
  const lines = Array.from({ length: opts.calls }, (_, i) =>
    JSON.stringify({ at: Date.now() - 1000 + i, model: "m", kind: "chat", input: opts.input / opts.calls, output: 1, measured: true }),
  )
  writeFileSync(join(dir, USAGE_FILE), `${lines.join("\n")}\n`)
  return dir
}

function makeDeps(home: string, user: { id: string; username: string; role: string }): AppDeps {
  const config = { auth: "local", gebaiHome: home, fsEnabled: true, fsWrite: true } as unknown as ServerConfig
  const usage = new UsageStore({ home, sessionDir: (id, u) => join(home, "users", u, "sessions", id.slice(0, 2), id.slice(2, 4), id), flushDelayMs: 0 })
  return {
    config,
    auth: { defaultUser: () => ({ ...user, disabled: false, createdAt: 0, salt: "", hash: "" }) },
    sandbox: { enforcedFor: () => true, isExempt: () => false },
    engine: { workbenchProjects: () => [] },
    // load 按归属判定（与真实 SessionStore 同语义）：他人会话返回 null——这正是缺陷的触发点
    store: {
      getEnv: async () => ({}),
      load: async (id: string, u?: string) => {
        const owner = id.endsWith("aa") ? "alice" : "bob"
        if (u && u !== owner) return null
        return { id, name: `会话 ${id.slice(0, 4)}`, userId: owner, messages: [], todos: [] }
      },
    },
    usage,
  } as unknown as AppDeps
}

const ADMIN = { id: "admin", username: "admin", role: "admin" }
const BOB = { id: "bob", username: "bob", role: "user" }

describe("/api/v1/usage/export 逐轮明细的归属", () => {
  test("管理员 all=1 能导出他人会话的明细行（不再只有表头）", async () => {
    const home = tmpHome()
    seedSession(home, "alice", "aliceaa0001", { input: 100, calls: 2 })
    seedSession(home, "bob", "bobbb00001", { input: 50, calls: 1 })
    const app = createApp(makeDeps(home, ADMIN))
    const res = await app.request("/api/v1/usage/export?scope=entries&format=csv&all=1")
    expect(res.status).toBe(200)
    const text = await res.text()
    const lines = text.split("\n").filter(Boolean)
    // 表头 + 3 行明细（alice 2 + bob 1）
    expect(lines.length).toBe(1 + 3)
    expect(text).toContain("aliceaa0001")
    expect(text).toContain("bobbb00001")
  })

  test("普通用户即使传 all=1 也只导自己的（越权防线在 scopeUser 上）", async () => {
    const home = tmpHome()
    seedSession(home, "alice", "aliceaa0001", { input: 100, calls: 2 })
    seedSession(home, "bob", "bobbb00001", { input: 50, calls: 1 })
    const app = createApp(makeDeps(home, BOB))
    const res = await app.request("/api/v1/usage/export?scope=entries&format=csv&all=1")
    const text = await res.text()
    expect(text).toContain("bobbb00001")
    expect(text).not.toContain("aliceaa0001")
  })

  test("会话汇总导出与明细导出覆盖同一批会话（两处口径不得漂移）", async () => {
    const home = tmpHome()
    seedSession(home, "alice", "aliceaa0001", { input: 100, calls: 2 })
    seedSession(home, "bob", "bobbb00001", { input: 50, calls: 1 })
    const app = createApp(makeDeps(home, ADMIN))
    const sessionsText = await (await app.request("/api/v1/usage/export?scope=sessions&format=csv&all=1")).text()
    const entriesText = await (await app.request("/api/v1/usage/export?scope=entries&format=csv&all=1")).text()
    for (const id of ["aliceaa0001", "bobbb00001"]) {
      expect(sessionsText).toContain(id)
      // 回归点：修复前这里恒 false（明细分支按请求者 load → 他人会话全被跳过）
      expect(entriesText).toContain(id)
    }
  })
})

describe("/api/v1/usage/summary.skipped 可信度字段", () => {
  test("损坏的 meta.json 计入 skipped，完好会话照常统计", async () => {
    const home = tmpHome()
    seedSession(home, "alice", "aliceaa0001", { input: 100, calls: 2 })
    const bad = join(home, "users", "alice", "sessions", "zz", "yy", "broken000001")
    mkdirSync(bad, { recursive: true })
    writeFileSync(join(bad, "meta.json"), "{ 半写的坏 JSON")
    const app = createApp(makeDeps(home, ADMIN))
    const body = (await (await app.request("/api/v1/usage/summary?all=1")).json()) as { skipped: number; totals: { input: number } }
    expect(body.skipped).toBeGreaterThanOrEqual(1)
    expect(body.totals.input).toBeGreaterThanOrEqual(100)
  })
})

process.on("exit", () => {
  for (const d of dirs) rmSync(d, { recursive: true, force: true })
})
