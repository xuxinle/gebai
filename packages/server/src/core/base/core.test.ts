import { describe, expect, test } from "bun:test"
import { mkdtempSync, mkdirSync, rmSync, symlinkSync, writeFileSync, existsSync } from "node:fs"
import { readFile, rename, writeFile } from "node:fs/promises"
import { tmpdir } from "node:os"
import { join, resolve, sep } from "node:path"
import { ToolRegistry } from "./registry"
import { shardPath, sessionPath, resolveInSandbox, sha256Hex, isValidSessionId } from "./paths"
import { EnvManager, isSensitive, filterEnvInjection, cleanupLegacyUserEnv } from "../session/env"
import { Sandbox, resolveWinShell } from "../security/sandbox"
import { SessionStore, toSessionInfo, estimateCtxTokens, isProtectedMessage, resolveMaxCacheMessages, trimTargets } from "../session/store"
import type { Tool, ToolContext } from "./types"

function tool(name: string, approval = false): Tool {
  return {
    name,
    description: name,
    parameters: { type: "object", properties: {} },
    requiresApproval: approval,
    execute: async () => ({ output: name }),
  }
}

describe("ToolRegistry namespace resolution", () => {
  test("global exact match wins", () => {
    const r = new ToolRegistry()
    r.register(tool("read"))
    expect(r.resolve("read")?.name).toBe("read")
  })

  test("sub-agent tools get {agent}_ prefix and resolve", () => {
    const r = new ToolRegistry()
    r.registerSubAgentTools("web", { search: tool("search") })
    expect(r.resolve("web_search")?.name).toBe("web_search")
    expect(r.resolve("web_search")?.agent).toBe("web")
    expect(r.resolve("search")).toBeUndefined()
  })

  test("sub-agent names must not be prefixes of each other (register-time check)", () => {
    const r = new ToolRegistry()
    r.registerSubAgentTools("web", { get: tool("get") })
    // DESIGN「命名约束」：子Agent 名不得互为前缀（构建时报错）
    expect(() => r.registerSubAgentTools("web_page", { get: tool("get") })).toThrow(/prefix collision/)
  })

  test("global tool name must not collide with sub-agent namespace", () => {
    const r = new ToolRegistry()
    r.registerSubAgentTools("web", { get: tool("get") })
    expect(() => r.register(tool("web_read"))).toThrow(/collides/)
  })

  test("sub-agent tool resolves via {agent}_ prefix", () => {
    const r = new ToolRegistry()
    r.registerSubAgentTools("web", { get: tool("get"), post: tool("post") })
    expect(r.resolve("web_get")?.name).toBe("web_get")
    expect(r.resolve("web_post")?.name).toBe("web_post")
    expect(r.resolve("get")).toBeUndefined()
  })

  test("separator normalization retry (dash/dot/colon)", () => {
    const r = new ToolRegistry()
    r.register(tool("my_tool"))
    expect(r.resolve("my-tool")?.name).toBe("my_tool")
    expect(r.resolve("my.tool")?.name).toBe("my_tool")
  })

  test("disabled tool is not resolved", () => {
    const r = new ToolRegistry()
    r.register(tool("read"))
    r.setEnabled("read", false)
    expect(r.resolve("read")).toBeUndefined()
  })

  test("enable/disable via set", () => {
    const r = new ToolRegistry()
    r.register(tool("a"))
    r.register(tool("b"))
    r.enableSet(["a"], ["b"])
    expect(r.resolve("a")).toBeDefined()
    expect(r.resolve("b")).toBeUndefined()
  })

  test("agent wildcard disable", () => {
    const r = new ToolRegistry()
    r.registerSubAgentTools("web", { get: tool("get"), post: tool("post") })
    r.enableSet(undefined, ["web_*"])
    expect(r.resolve("web_get")).toBeUndefined()
    expect(r.resolve("web_post")).toBeUndefined()
  })

  test("启动级策略在注册时判定：白名单对后注册工具同样生效（子Agent 装载/热加载不绕过裁剪）", () => {
    const r = new ToolRegistry()
    r.register(tool("read"))
    r.setPolicy({ enable: ["read"] })
    expect(r.resolve("read")).toBeDefined()
    r.register(tool("write"))
    expect(r.resolve("write")).toBeUndefined()
    r.registerSubAgentTools("web", { get: tool("get") })
    expect(r.resolve("web_get")).toBeUndefined()
  })

  test("策略通配：白名单也支持 {agent}_*（按命名空间整包启用），黑名单同规则", () => {
    const r = new ToolRegistry()
    r.setPolicy({ enable: ["web_*"] })
    r.register(tool("read"))
    r.registerSubAgentTools("web", { get: tool("get") })
    expect(r.resolve("web_get")).toBeDefined()
    expect(r.resolve("read")).toBeUndefined()
    const r2 = new ToolRegistry()
    r2.setPolicy({ disable: ["web_*"] })
    r2.registerSubAgentTools("web", { get: tool("get") })
    expect(r2.resolve("web_get")).toBeUndefined()
  })

  test("运行时 setEnabled 不受策略阻断（策略只定注册基线，管理员开关仍可事后再开）", () => {
    const r = new ToolRegistry()
    r.register(tool("read"))
    r.register(tool("write"))
    r.setPolicy({ disable: ["write"] })
    expect(r.resolve("write")).toBeUndefined()
    r.setEnabled("write", true)
    expect(r.resolve("write")).toBeDefined()
  })
})

describe("sharding and sandbox", () => {
  test("shardPath returns hex prefix layers", () => {
    const [s0, s1] = shardPath("session-abc")
    expect(s0).toMatch(/^[0-9a-f]{2}$/)
    expect(s1).toMatch(/^[0-9a-f]{2}$/)
  })

  test("sessionPath embeds user and shards（分片段=ID 自身前缀，肉眼可推路径）", () => {
    const p = sessionPath("/home", "alice", "0123456789abcdef0123456789abcdef")
    expect(p).toContain("users")
    expect(p).toContain("alice")
    expect(p).toContain("sessions")
    expect(p).toContain("sessions" + sep + "01" + sep + "23" + sep + "0123456789abcdef0123456789abcdef")
  })

  test("sessionPath rejects invalid ids (traversal / malformed)", () => {
    // 路径穿越串与畸形 id 一律拒绝（多用户隔离防线）
    expect(() => sessionPath("/home", "alice", "a/../../bob/sessions/x")).toThrow("invalid session id")
    expect(() => sessionPath("/home", "alice", "..")).toThrow("invalid session id")
    expect(() => sessionPath("/home", "alice", "deadbeef")).toThrow("invalid session id")
    expect(() => sessionPath("/home", "alice", "")).toThrow("invalid session id")
  })

  test("sha256 is 64 hex chars", () => {
    expect(sha256Hex("x")).toMatch(/^[0-9a-f]{64}$/)
  })

  test("resolveInSandbox rejects traversal", () => {
    expect(() => resolveInSandbox("/root", "../secret")).toThrow()
    expect(() => resolveInSandbox("/root", "/etc/passwd")).toThrow()
    expect(resolveInSandbox("/root", "a/b.txt")).toBe(resolve("/root", "a", "b.txt"))
  })

  test("resolveInSandbox rejects symlinks escaping the sandbox", () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-symlink-"))
    const outside = mkdtempSync(join(tmpdir(), "gebai-symlink-out-"))
    writeFileSync(join(outside, "secret.txt"), "top secret")
    mkdirSync(join(home, "sub"), { recursive: true })
    try {
      // Windows 建真符号链接需管理员/开发者模式（EPERM）；junction 不需特权且同样经 realpath
      // 解析到目标——否则这条逃逸检查在 Windows 上永远是空跑
      try {
        symlinkSync(outside, join(home, "sub", "link"), process.platform === "win32" ? "junction" : "dir")
      } catch {
        return
      }
      // 直接指向外部
      expect(() => resolveInSandbox(home, "sub/link/secret.txt")).toThrow(/symlink/)
      // 祖先目录是符号链接（新建文件场景）
      expect(() => resolveInSandbox(home, "sub/link/new.txt")).toThrow(/symlink/)
      // 正常路径不受影响
      expect(resolveInSandbox(home, "sub/normal.txt")).toBe(resolve(home, "sub", "normal.txt"))
    } finally {
      rmSync(home, { recursive: true, force: true })
      rmSync(outside, { recursive: true, force: true })
    }
  })
})

describe("SessionStore context tokens", () => {
  test("estimateCtxTokens ignores system role and counts messages/toolCalls", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-ctx-"))
    const store = new SessionStore({ home })
    const session = await store.createSession("default")
    // 旧会话（新版本前创建）：无 ctxTokens 字段 → 列表兜底估算
    await store.appendMessage(session.id, {
      id: "m1",
      role: "user",
      content: "你好，请帮我写一个很长的 Python 脚本用于数据处理。",
      createdAt: Date.now(),
    })
    await store.appendMessage(session.id, {
      id: "m2",
      role: "assistant",
      content: "好的，脚本如下。",
      toolCalls: [{ id: "tc1", name: "write_tool", arguments: { path: "a.py", content: "x".repeat(400) } }],
      createdAt: Date.now(),
    })
    const sessions = await store.listSessions("default")
    expect(sessions[0].ctxTokens).toBeUndefined() // 磁盘上无持久化值
    // toSessionInfo 兜底：按消息估算（>0）
    const info = toSessionInfo(sessions[0])
    expect(info.ctxTokens).toBeGreaterThan(0)
    // estimateCtxTokens 忽略 system 消息
    const withSystem = [{ role: "system", content: "S".repeat(4000) }, ...sessions[0].messages]
    const base = estimateCtxTokens(sessions[0].messages)
    expect(estimateCtxTokens(withSystem)).toBe(base)
    expect(base).toBeGreaterThan(0)
    cleanup(home)
  })

  test("compactMessages 清除真实 usage 基线（消息被替换后索引锚点失效）", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-ctx-"))
    const store = new SessionStore({ home })
    const session = await store.createSession("default")
    for (let i = 0; i < 4; i++) {
      await store.appendMessage(session.id, { id: crypto.randomUUID(), role: "assistant", content: `a${i}`, createdAt: Date.now() })
    }
    const loaded = await store.load(session.id)
    loaded!.ctxInputTokens = 1234
    loaded!.ctxAtMessage = 4
    await store.save(loaded!)
    await store.compactMessages(session.id, "default", { from: 0, to: 2, summary: "摘要" })
    const after = await store.load(session.id)
    expect(after!.ctxInputTokens).toBeUndefined()
    expect(after!.ctxAtMessage).toBeUndefined()
    cleanup(home)
  })

  test("compactMessages 区间内仅剩系统提示词时不做改动（不创建摘要、保留 usage 基线）", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-ctx-"))
    const store = new SessionStore({ home })
    const session = await store.createSession("default")
    // 区间内只有 system 消息（系统提示词不压缩）→ 无可压缩内容
    for (let i = 0; i < 4; i++) {
      await store.appendMessage(session.id, { id: crypto.randomUUID(), role: "system", loadedAgent: "code", content: `p${i}`, createdAt: Date.now() })
    }
    const loaded = await store.load(session.id)
    loaded!.ctxInputTokens = 1234
    loaded!.ctxAtMessage = 4
    await store.save(loaded!)
    await store.compactMessages(session.id, "default", { from: 0, to: 2, summary: "摘要" })
    const after = await store.load(session.id)
    expect(after!.messages).toHaveLength(4) // 系统提示词不压缩
    expect(after!.ctxInputTokens).toBe(1234) // 消息未被替换：基线锚点仍有效
    cleanup(home)
  })
})

describe("SessionStore pinned", () => {
  test("setPinned 持久化且不刷新 updatedAt；取消置顶清字段；toSessionInfo 归一为 boolean", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-pin-"))
    const store = new SessionStore({ home })
    const session = await store.createSession("default")
    const ts0 = session.updatedAt
    await new Promise((r) => setTimeout(r, 5)) // 保证与 Date.now() 有区分度（touch 回归可被捕获）
    await store.setPinned(session.id, true, "default")
    // 新实例读盘验证持久化（绕过内存缓存）
    const store2 = new SessionStore({ home })
    const pinned = await store2.load(session.id, "default")
    expect(pinned!.pinned).toBe(true)
    expect(pinned!.updatedAt).toBe(ts0) // 置顶是元数据操作，不动排序基线
    expect(toSessionInfo(pinned!).pinned).toBe(true)
    // 取消置顶：字段清除（落盘干净），updatedAt 依旧不动
    await store.setPinned(session.id, false, "default")
    const store3 = new SessionStore({ home })
    const unpinned = await store3.load(session.id, "default")
    expect(unpinned!.pinned).toBeUndefined()
    expect(unpinned!.updatedAt).toBe(ts0)
    expect(toSessionInfo(unpinned!).pinned).toBe(false)
    cleanup(home)
  })

  test("listSessions 置顶优先（置顶的旧会话排在未置顶的新会话前）", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-pin2-"))
    const store = new SessionStore({ home })
    const old = await store.createSession("default", "old")
    await new Promise((r) => setTimeout(r, 5))
    const fresh = await store.createSession("default", "fresh")
    await store.setPinned(old.id, true, "default")
    const list = await store.listSessions("default")
    expect(list[0].id).toBe(old.id)
    expect(list[1].id).toBe(fresh.id)
    cleanup(home)
  })

  test("setPinned 归属校验：跨用户操作抛 session not found", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-pin3-"))
    const store = new SessionStore({ home })
    const session = await store.createSession("alice")
    await expect(store.setPinned(session.id, true, "bob")).rejects.toThrow("session not found")
    cleanup(home)
  })
})

describe("EnvManager precedence", () => {
  test("session（内存态）> global，会话 env 零落盘（服务端不留存）", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-env-"))
    const store = new SessionStore({ home })
    const env = new EnvManager(store)
    const session = await store.createSession("default")
    process.env.FOO_GLOBAL = "global"
    await store.setEnv(session.id, "default", { FOO: "session-foo" })
    const resolved = await env.resolve(session.id, "default")
    expect(resolved.FOO).toBe("session-foo")
    expect(resolved.FOO_GLOBAL).toBe("global")
    // 用户环境变量只存浏览器本地：会话目录不产生 env.json
    expect(existsSync(join(store.getSessionDir(session.id, "default"), "env.json"))).toBe(false)
    delete process.env.FOO_GLOBAL
    cleanup(home)
  })

  test("存量会话 env.json 首次触达惰性清理（迁移，不再读取）", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-env-mig-"))
    const store = new SessionStore({ home })
    const session = await store.createSession("default")
    const p = join(store.getSessionDir(session.id, "default"), "env.json")
    writeFileSync(p, JSON.stringify({ LEGACY: "1" }))
    expect(await store.getEnv(session.id, "default")).toEqual({})
    expect(existsSync(p)).toBe(false)
    cleanup(home)
  })

  test("cleanupLegacyUserEnv 启动清理历史用户级 env.json（用户层废弃）", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-env-user-"))
    mkdirSync(join(home, "users", "alice"), { recursive: true })
    writeFileSync(join(home, "users", "alice", "env.json"), "{}")
    await cleanupLegacyUserEnv(home)
    expect(existsSync(join(home, "users", "alice", "env.json"))).toBe(false)
    cleanup(home)
  })

  test("sensitive detection", () => {
    expect(isSensitive("API_KEY")).toBe(true)
    expect(isSensitive("OPENAI_API_KEY")).toBe(true)
    expect(isSensitive("GEBAI_ADMIN_PASSWORD_HASH")).toBe(true)
    expect(isSensitive("AWS_ACCESS_KEY_ID")).toBe(true)
    expect(isSensitive("DATABASE_URL")).toBe(true)
    // 裸名形态同样视为敏感（TOKEN 历史漏判已修复）
    expect(isSensitive("TOKEN")).toBe(true)
    expect(isSensitive("PATH")).toBe(false)
    expect(isSensitive("GEBAI_HOME")).toBe(false)
  })
})

describe("Sandbox exec", () => {
  test("runs a command and captures output", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-sandbox-"))
    const sandbox = new Sandbox({ home, enabled: false })
    const res = await sandbox.exec(`echo hello`)
    expect(res.stdout.trim()).toBe("hello")
    cleanup(home)
  })

  test("enabled sandbox restricts path to session tmp dir", () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-sandbox2-"))
    const sandbox = new Sandbox({ home, enabled: true })
    const session = "0123456789abcdef0123456789abcdef"
    const root = sessionPath(home, "alice", session)
    const inside = sandbox.resolvePath("alice", session, "tmp/a.txt")
    expect(inside.startsWith(join(root, "tmp"))).toBe(true)
    // 相对路径基准 = 会话 tmp/：a.txt 与 tmp/a.txt 同一目标（tmp/ 前缀剥离兼容）
    expect(sandbox.resolvePath("alice", session, "a.txt")).toBe(join(root, "tmp", "a.txt"))
    expect(() => sandbox.resolvePath("alice", session, "../x")).toThrow()
    expect(() => sandbox.resolvePath("alice", session, "/etc/passwd")).toThrow()
    cleanup(home)
  })

  test("disabled sandbox allows absolute and parent paths (local run)", () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-sandbox5-"))
    const sandbox = new Sandbox({ home, enabled: false })
    const session = "0123456789abcdef0123456789abcdef"
    // 绝对路径必须带上本机的根前缀：Windows 下 `/tmp/x` 没有盘符，resolve 会锚到当前盘符，
    // 与期望值（resolve 同一个字面量）不是一回事——用 tmpdir 派生路径，两平台都是真绝对路径
    const absPath = join(tmpdir(), "gebai-anywhere", "anywhere.txt")
    expect(sandbox.resolvePath("alice", session, absPath)).toBe(resolve(absPath))
    // 相对路径仍基于会话 tmp/ 解析（与 sh/py 工作目录一致），允许越界
    const parent = sandbox.resolvePath("alice", session, "../x.txt")
    expect(parent).toBe(resolve(join(sessionPath(home, "alice", session), "tmp"), "../x.txt"))
    cleanup(home)
  })

  test("exec times out and kills the child", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-sandbox3-"))
    const sandbox = new Sandbox({ home, enabled: false })
    const res = await sandbox.exec(`node -e "setTimeout(()=>{},5000)"`, { timeoutMs: 200 })
    expect(res.code).toBe(124)
    expect(res.stderr).toContain("timed out")
    cleanup(home)
  })

  test("exec surfaces spawn errors", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-sandbox4-"))
    const sandbox = new Sandbox({ home, enabled: false })
    const res = await sandbox.exec("definitely-not-a-real-cmd-xyz")
    expect(res.code).not.toBe(0)
    cleanup(home)
  })

  test("sandboxed exec scrubs sensitive env vars from child process (server deployment)", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-sandbox6-"))
    const prevSecret = process.env.GEBAI_TEST_SECRET_KEY
    const prevPlain = process.env.GEBAI_TEST_PLAIN
    process.env.GEBAI_TEST_SECRET_KEY = "supersecret"
    process.env.GEBAI_TEST_PLAIN = "visible"
    // 读取单个环境变量的探测命令，按**实际解析出的解释器**选择：
    // Windows 默认走 PowerShell（resolveWinShell），而 `set` 是 **cmd 内建**——在 PowerShell 里
    // `set` 是 Set-Variable 的别名，无参调用不打印任何东西（旧写法因此在本平台必然失败：
    // 断言 `stdout` 含变量值，而 stdout 为空）。探测命令必须跟解释器匹配。
    const winShell = process.platform === "win32" ? resolveWinShell() : null
    const probe = (name: string): string =>
      process.platform === "win32"
        ? winShell!.powershell
          ? `[Environment]::GetEnvironmentVariable('${name}')`
          : `echo %${name}%`
        : `printenv ${name}`
    try {
      // 沙箱（服务端部署）：敏感变量（*_KEY 等）不进入脚本子进程，防任意用户经 sh/py 外泄服务端密钥
      const sandboxOn = new Sandbox({ home, enabled: true })
      const onSecret = await sandboxOn.exec(probe("GEBAI_TEST_SECRET_KEY"))
      expect(onSecret.stdout).not.toContain("supersecret")
      const onPlain = await sandboxOn.exec(probe("GEBAI_TEST_PLAIN"))
      expect(onPlain.stdout).toContain("visible")
      // 本地模式（沙箱关闭）：不脱敏（用户本机环境，密钥归用户自己）
      const sandboxOff = new Sandbox({ home, enabled: false })
      const off = await sandboxOff.exec(probe("GEBAI_TEST_SECRET_KEY"))
      expect(off.stdout).toContain("supersecret")
    } finally {
      if (prevSecret === undefined) delete process.env.GEBAI_TEST_SECRET_KEY
      else process.env.GEBAI_TEST_SECRET_KEY = prevSecret
      if (prevPlain === undefined) delete process.env.GEBAI_TEST_PLAIN
      else process.env.GEBAI_TEST_PLAIN = prevPlain
      cleanup(home)
    }
  })
})

describe("filterEnvInjection (prompt 注入通道宽容过滤)", () => {
  test("非 string/null 值丢弃，合法变量保留", () => {
    expect(filterEnvInjection({ A: "1", B: null, C: 2 as never })).toEqual({ A: "1" })
  })

  test("非法标识符名与 __proto__ 丢弃（原型污染防御）", () => {
    const out = filterEnvInjection({ "a-b": "x", "__proto__": "p", OK_VAR: "1" })
    expect(out).toEqual({ OK_VAR: "1" })
    expect(({} as Record<string, string>).polluted).toBeUndefined()
  })

  test("GEBAI_APPROVAL_SKIP 不再按角色过滤（会话级审批跳过对所有用户开放，注入通道保留）", () => {
    expect(filterEnvInjection({ GEBAI_APPROVAL_SKIP: "true", CODE_PROJECT: "/x" })).toEqual({ GEBAI_APPROVAL_SKIP: "true", CODE_PROJECT: "/x" })
  })
})

describe("SessionStore ownership", () => {
  test("ownerOf tracks loaded/created sessions and clears on delete", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-owner-"))
    const store = new SessionStore({ home })
    const s = await store.createSession("alice")
    expect(store.ownerOf(s.id)).toBe("alice")
    // 缓存失效后仍可从最近记录解析（webhook 事件过滤场景）
    store.evict(s.id)
    expect(store.ownerOf(s.id)).toBe("alice")
    await store.delete(s.id)
    expect(store.ownerOf(s.id)).toBeNull()
    cleanup(home)
  })

  test("delete 同时失效缓存：已删会话不可再读，陈旧引用不复活数据", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-del-cache-"))
    const store = new SessionStore({ home })
    const s = await store.createSession("alice")
    await store.appendMessage(s.id, { id: "m1", role: "user", content: "hi", createdAt: Date.now() })
    const dir = sessionPath(home, "alice", s.id)
    const stale = await store.load(s.id, "alice")
    await store.delete(s.id, "alice")
    // 目录已删 **且缓存已失效**：load 不得命中内存残留（否则 REST GET/WS 仍返还已删数据）
    expect(existsSync(dir)).toBe(false)
    expect(await store.load(s.id, "alice")).toBeNull()
    // 会话列表也不含已删会话
    expect((await store.listSessions("alice")).some((x) => x.id === s.id)).toBe(false)
    /** 删后 store 级写入路径一律拒绝且不重建目录（均经 load 前置）。 */
    await expect(store.appendMessage(s.id, { id: "m2", role: "user", content: "after delete", createdAt: Date.now() })).rejects.toThrow(/not found/)
    await expect(store.setTodos(s.id, [{ id: "t1", title: "x", status: "pending", priority: "medium" }])).rejects.toThrow(/not found/)
    expect(existsSync(dir)).toBe(false)
    /** 陈旧引用直接 save（运行中任务收尾/压缩/任务结果写回 的真实形态）：拒绝落盘且目录不重建。 */
    stale!.messages.push({ id: "m3", role: "user", content: "stale", createdAt: Date.now() })
    await expect(store.save(stale!)).rejects.toThrow(/deleted/)
    expect(existsSync(dir)).toBe(false)
    cleanup(home)
  })

  test("GC 归档置移除标记：归档后陈旧引用不复活；恢复后（clearRemoved）可正常落盘", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-archive-"))
    const store = new SessionStore({ home })
    const s = await store.createSession("alice")
    await store.appendMessage(s.id, { id: "m1", role: "user", content: "hi", createdAt: Date.now() })
    const dir = sessionPath(home, "alice", s.id)
    const stale = await store.load(s.id, "alice")
    // 模拟 GC 归档：目录移入 trash 后置移除标记
    const trashDir = join(home, "users", "alice", "trash", "2020-01-01", s.id)
    mkdirSync(join(home, "users", "alice", "trash", "2020-01-01"), { recursive: true })
    await rename(dir, trashDir)
    store.markRemoved(s.id, "archived")
    await expect(store.save(stale!)).rejects.toThrow(/archived/)
    expect(existsSync(dir)).toBe(false)
    // 恢复（回收站移回 + clearRemoved）：可正常读写
    await rename(trashDir, dir)
    store.clearRemoved(s.id)
    const loaded = await store.load(s.id, "alice")
    expect(loaded).not.toBeNull()
    await expect(store.appendMessage(s.id, { id: "m2", role: "user", content: "back", createdAt: Date.now() })).resolves.toBeUndefined()
    expect(existsSync(join(dir, "chat.json"))).toBe(true)
    cleanup(home)
  })

  test("recreateSession：已删除/已归档会话以同 id 主动重建（清移除标记）；clean 清空旧目录", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-recreate-"))
    const store = new SessionStore({ home })
    const s = await store.createSession("alice")
    await store.appendMessage(s.id, { id: "m1", role: "user", content: "hi", createdAt: Date.now() })
    const dir = sessionPath(home, "alice", s.id)
    mkdirSync(join(dir, "tmp"), { recursive: true })
    await writeFile(join(dir, "tmp", "note.txt"), "attachment")
    const now = Date.now()
    const blank = () => ({ id: s.id, name: "重建", userId: "alice", messages: [], todos: [], createdAt: now, updatedAt: now })
    /** 删除后主动重建：同 id 落盘成功（陈旧引用的 save 仍被拒，两类调用方由此区分）。 */
    await store.delete(s.id, "alice")
    expect(existsSync(dir)).toBe(false)
    await store.recreateSession(blank())
    const rebuilt = await store.load(s.id, "alice")
    expect(rebuilt?.messages).toEqual([])
    expect(rebuilt?.name).toBe("重建")
    await expect(store.appendMessage(s.id, { id: "m2", role: "user", content: "after", createdAt: Date.now() })).resolves.toBeUndefined()
    /** GC 归档后：磁盘无目录 + archived 标记，主动重建同样成功。 */
    const trashDir = join(home, "users", "alice", "trash", "2020-01-01", s.id)
    mkdirSync(join(home, "users", "alice", "trash", "2020-01-01"), { recursive: true })
    await rename(dir, trashDir)
    store.markRemoved(s.id, "archived")
    // 模拟 GC 归档时一并归档 tmp 附件
    mkdirSync(join(trashDir, "tmp"), { recursive: true })
    await writeFile(join(trashDir, "tmp", "note.txt"), "archived attachment")
    /** clean: true 先删旧目录（含 tmp 附件）再落盘空会话。 */
    await store.recreateSession(blank(), { clean: true })
    expect((await store.load(s.id, "alice"))!.messages).toEqual([])
    expect(existsSync(join(dir, "tmp", "note.txt"))).toBe(false)
    // 归档副本仍在回收站（恢复通道对已存在会话返回冲突，不覆盖重建后的内容）
    expect(existsSync(join(trashDir, "chat.json"))).toBe(true)
    cleanup(home)
  })

  test("legacy session without userId cannot be resolved cross-user via index", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-legacy-"))
    const store = new SessionStore({ home })
    const s = await store.createSession("alice")
    // 模拟旧版会话（无 userId 字段）：直接改写 chat.json 并失效缓存
    const chatPath = join(sessionPath(home, "alice", s.id), "chat.json")
    const parsed = JSON.parse(await readFile(chatPath, "utf8")) as Record<string, unknown>
    delete parsed.userId
    await writeFile(chatPath, JSON.stringify(parsed))
    store.evict(s.id)
    // alice 自己的索引可命中（legacy 归属兜底），bob 的索引为空不可经索引跨用户命中
    await store.listSessions("alice")
    expect(await store.load(s.id, "alice")).not.toBeNull()
    expect(await store.load(s.id, "bob")).toBeNull()
    cleanup(home)
  })

  test("traversal session ids are rejected and never touch other users' data", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-traversal-"))
    const store = new SessionStore({ home })
    const victim = await store.createSession("victim")
    const attack = `a/../../../${victim.id}/x` // 若未拦截将解析进 victim 目录
    // load：穿越串视为不存在，不返回任何会话
    expect(await store.load(attack, "attacker")).toBeNull()
    // getEnv/setEnv/delete 同样拒绝（路径构造抛错或安全返回，绝不写他人目录）
    expect(() => store.getTmpDir(attack, "attacker")).toThrow()
    expect(() => store.getSessionDir(attack, "attacker")).toThrow()
    await expect(store.setEnv(attack, "attacker", { A: "1" })).rejects.toThrow()
    await expect(store.delete(attack, "attacker")).resolves.toBeUndefined() // load 前置返回 null，不删任何东西
    // 受害者数据完好
    const victimChat = join(sessionPath(home, "victim", victim.id), "chat.json")
    expect(JSON.parse(await readFile(victimChat, "utf8"))).toHaveProperty("id", victim.id)
    expect(await store.load(victim.id, "victim")).not.toBeNull()
    cleanup(home)
  })
})

describe("SessionStore 导入会话（importSession，见 DESIGN「会话管理·会话导入/导出」）", () => {
  test("合法载荷：新 id、导入者为 owner、messages/todos/装载名单落盘可读回", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-import-"))
    const store = new SessionStore({ home })
    const s = await store.importSession("alice", {
      name: "  从别处导出的会话  ",
      pinned: true,
      messages: [
        { id: "m1", role: "user", content: "你好", createdAt: 1 },
        { id: "m2", role: "assistant", content: "好的", toolCalls: [{ id: "tc1", name: "ls", arguments: {} }], createdAt: 2 },
      ],
      todos: [{ id: "t1", title: "任务", status: "in_progress" }],
      loadedSubAgents: ["code", ""], // 空串过滤
    })
    // 名称去空白；id 新分配且合法；归属导入者
    expect(s.name).toBe("从别处导出的会话")
    expect(isValidSessionId(s.id)).toBe(true)
    expect(s.userId).toBe("alice")
    expect(s.pinned).toBe(true)
    // 磁盘可读回（chat.json 全量持久化，含装载名单）
    const loaded = await store.load(s.id, "alice")
    expect(loaded!.messages).toHaveLength(2)
    expect(loaded!.messages[1]!.toolCalls![0]!.name).toBe("ls")
    expect(loaded!.todos).toHaveLength(1)
    expect(loaded!.loadedSubAgents).toEqual(["code"])
    // 列表可见（meta 缓存随 save 同步建立）
    const infos = await store.listSessionInfos("alice")
    expect(infos.some((x) => x.id === s.id)).toBe(true)
    cleanup(home)
  })

  test("载荷剥离：id/userId/ctx 统计字段不收（跨实例导入不冲突、不可指名注入会话 id）", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-import-strip-"))
    const store = new SessionStore({ home })
    // 预置同 id 会话，导入同名同 id 不应命中它
    const existing = await store.createSession("alice")
    const s = await store.importSession("alice", {
      id: existing.id, // 恶意/巧合携带：应被忽略
      userId: "bob", // 同上
      name: "x",
      messages: [],
      ctxTokens: 999,
    } as Record<string, unknown>)
    expect(s.id).not.toBe(existing.id)
    expect(s.userId).toBe("alice")
    expect(s.ctxTokens).toBeUndefined()
    cleanup(home)
  })

  test("非法载荷拒收：非对象/缺名/角色非法/messages 非数组", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-import-bad-"))
    const store = new SessionStore({ home })
    await expect(store.importSession("alice", null)).rejects.toThrow("object")
    await expect(store.importSession("alice", { name: " " })).rejects.toThrow("name required")
    await expect(store.importSession("alice", { name: "x", messages: "no" })).rejects.toThrow("messages")
    await expect(store.importSession("alice", { name: "x", messages: [{ id: "m", role: "hacker", content: "" }] })).rejects.toThrow("role")
    // todos 宽容归一：缺 id 补号、非法状态归 pending（与 messages 严格角色校验不同——todo 坏一条不值得拒整个会话）
    const s = await store.importSession("alice", { name: "x", todos: [{ title: "t", status: "weird" }] })
    expect(s.todos).toEqual([{ title: "t", status: "pending", id: "imported-1" }])
    cleanup(home)
  })

  test("时间与缺失字段规范化：未来时间夹列当前、缺省补齐、消息超上限截断", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-import-norm-"))
    // 条数上限需显式配置（缺省不限）：这里验截断行为本身
    const LIMIT = 2000
    const store = new SessionStore({ home, maxMessages: LIMIT })
    const future = Date.now() + 10_000_000
    const s = await store.importSession("alice", { name: "x", createdAt: future, updatedAt: future })
    expect(s.createdAt).toBeLessThanOrEqual(Date.now())
    expect(s.updatedAt).toBe(s.createdAt)
    // 空载荷：messages/todos 补空数组（可正常打开的空会话）
    const s2 = await store.importSession("alice", { name: "y" })
    expect(s2.messages).toEqual([])
    expect(s2.todos).toEqual([])
    // 超上限截断（保留末尾：最新消息更有价值，与 append 裁剪丢头部同向）
    const big = await store.importSession("alice", {
      name: "z",
      messages: Array.from({ length: LIMIT + 50 }, (_, i) => ({ id: `m${i}`, role: "user", content: "x", createdAt: i })),
    })
    expect(big.messages).toHaveLength(LIMIT)
    expect(big.messages[0]!.id).toBe("m50")
    expect(big.messages[LIMIT - 1]!.id).toBe(`m${LIMIT + 49}`)
    // 缺省（不限）：同样的超长载荷原样全收
    const unlimited = await new SessionStore({ home }).importSession("alice", {
      name: "w",
      messages: Array.from({ length: LIMIT + 50 }, (_, i) => ({ id: `m${i}`, role: "user", content: "x", createdAt: i })),
    })
    expect(unlimited.messages).toHaveLength(LIMIT + 50)
    cleanup(home)
  })

  test("条数上限解析：缺省不限，off/inf/非法/过小均按不限，正整数生效", () => {
    expect(resolveMaxCacheMessages(undefined)).toBe(Number.POSITIVE_INFINITY)
    for (const raw of ["", "off", "OFF", "inf", "infinity", "unlimited", "∞", "-1", "0", "1", "abc", "3.7e999"]) {
      expect(resolveMaxCacheMessages(raw)).toBe(Number.POSITIVE_INFINITY)
    }
    expect(resolveMaxCacheMessages("2000")).toBe(2000)
    expect(resolveMaxCacheMessages(" 300 ")).toBe(300)
    expect(resolveMaxCacheMessages(120)).toBe(120)
    // 低水位 = 上限 90%，单批余量 = 差额
    expect(trimTargets(2000)).toEqual({ low: 1800, batch: 200 })
  })
})

function cleanup(home: string) {
  rmSync(home, { recursive: true, force: true })
  void (null as unknown as ToolContext)
}

describe("SessionStore 装载提示词消息保护", () => {
  test("appendMessage 超限截断保留系统提示词与用户输入且不调整顺序（不压缩不改变）", async () => {
    const LIMIT = 2000
    const { low: TRIM_LOW_WATER_MESSAGES } = trimTargets(LIMIT)
    const home = mkdtempSync(join(tmpdir(), "gebai-store-load-"))
    // 条数上限需显式配置（缺省不限，见 DESIGN「上下文保护」）
    const store = new SessionStore({ home, maxMessages: LIMIT })
    const session = await store.createSession("default")
    // 超限历史直接铺满消息数组（逐条 appendMessage 会做上千次全量落盘），由末尾一次 append 触发截断。
    // 场景：先有历史，中途 append 装载提示词（末尾），再有大量普通消息把会话推过上限
    const OVER = 57 // 溢出量：末尾 append 把长度推过上限（LIMIT + 1 + OVER）
    const TOTAL = LIMIT + 1 + OVER // = 铺满的历史（TOTAL-1 条）+ 触发截断的末尾 append（1 条）
    const DROP = TOTAL - TRIM_LOW_WATER_MESSAGES // 按批裁剪一次降到低水位：本次移除目标（全是可丢的 assistant）
    const seed = (await store.load(session.id))!
    const seeded: Array<Record<string, unknown>> = []
    for (let i = 0; i < 5; i++) seeded.push({ id: `m-${i}`, role: "user", content: `msg ${i}`, createdAt: i + 1 })
    seeded.push({ id: "load-1", role: "system", loadedAgent: "code", content: "### code（提示词）", createdAt: 6 })
    // 前 6 条为受保护消息（5 条用户输入 + 1 条装载提示词），其余全部为可丢弃的 assistant
    for (let i = 5; i < TOTAL - 2; i++) seeded.push({ id: `m-${i}`, role: "assistant", content: `msg ${i}`, createdAt: i + 2 })
    seed.messages = seeded as never
    await store.save(seed)
    await store.appendMessage(session.id, { id: "tail", role: "assistant", content: "tail", createdAt: 99_999 } as never)

    const loaded = await store.load(session.id)
    // 一次裁到低水位（而非刚好压回上限）：腾出的余量让后续一批新消息不再触发裁剪
    expect(loaded!.messages.length).toBe(TRIM_LOW_WATER_MESSAGES)
    // 用户输入与系统提示词全部保留（截断只丢可压缩的 assistant 消息）
    for (let i = 0; i < 5; i++) expect(loaded!.messages.some((m) => m.id === `m-${i}`)).toBe(true)
    const loadIdx = loaded!.messages.findIndex((m) => m.loadedAgent === "code")
    expect(loadIdx).toBeGreaterThan(-1)
    // 顺序保持：截断为「原数组子序列」（从最早的非 protected 丢弃），装载提示词后的消息仍是原序后续（未被重排/穿插）
    const ids = loaded!.messages.map((m) => m.id)
    expect(ids[ids.indexOf("load-1") + 1]).toBe(`m-${5 + DROP}`) // 丢最早 DROP 条 assistant 后，装载消息后紧跟原序后续
    rmSync(home, { recursive: true, force: true })
  })

  test("appendMessage 超限截断按 tool_call 配对原子丢弃（不产生孤儿 tool 消息）", async () => {
    const LIMIT = 2000
    const { low: TRIM_LOW_WATER_MESSAGES } = trimTargets(LIMIT)
    const home = mkdtempSync(join(tmpdir(), "gebai-store-trim-pair-"))
    const store = new SessionStore({ home, maxMessages: LIMIT })
    const session = await store.createSession("default")
    // 历史铺到上限（2 条受保护消息 + 999 轮工具调用 = 2000 条），末尾 append 第 1000 轮的
    // assistant(toolCalls) 触发按批截断——被丢的 assistant 其 tool 结果必须连带丢弃（配对原子性关键场景）
    const ROUNDS = (LIMIT - 2) / 2
    const seed = (await store.load(session.id))!
    const seeded: Array<Record<string, unknown>> = [
      { id: "u-0", role: "user", content: "q", createdAt: 1 },
      { id: "load-1", role: "system", loadedAgent: "code", content: "### code（提示词）", createdAt: 2 },
    ]
    for (let i = 0; i < ROUNDS; i++) {
      seeded.push({ id: `a-${i}`, role: "assistant", toolCalls: [{ id: `tc-${i}`, name: "read", arguments: {} }], content: "", createdAt: 3 + i * 2 })
      seeded.push({ id: `t-${i}`, role: "tool", toolCallId: `tc-${i}`, name: "read", content: "ok", createdAt: 4 + i * 2 })
    }
    seed.messages = seeded as never
    await store.save(seed)
    await store.appendMessage(session.id, { id: `a-${ROUNDS}`, role: "assistant", toolCalls: [{ id: `tc-${ROUNDS}`, name: "read", arguments: {} }], content: "", createdAt: 1002 } as never)

    const msgs = (await store.load(session.id))!.messages
    // 移除目标 201 条（2001 - 低水位 1800），按轮成对移除即 101 轮（202 条）——配对原子性使实际保留
    // 条数略低于低水位（软上限允许）
    expect(msgs.length).toBe(TRIM_LOW_WATER_MESSAGES - 1)
    // 首轮 assistant 与其 tool 结果一起消失（而非只丢 assistant 留下孤儿 tool）
    expect(msgs.some((m) => m.id === "a-0" || m.id === "t-0")).toBe(false)
    // 每条 tool 消息的前一条都是包含其 toolCallId 的 assistant（配对完整，无孤儿）
    for (let i = 1; i < msgs.length; i++) {
      if (msgs[i].role !== "tool") continue
      const prev = msgs[i - 1]
      expect(prev?.role === "assistant" && prev.toolCalls?.some((tc) => tc.id === msgs[i].toolCallId)).toBe(true)
    }
    // 首个非保护消息是某轮的 assistant（而非被拆散出来的 tool）
    expect(msgs.find((m) => !isProtectedMessage(m))?.role).toBe("assistant")
    rmSync(home, { recursive: true, force: true })
  })

  test("compactMessages 系统提示词原位保留（用户输入随区间被摘要替换）", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-store-compact-load-"))
    const store = new SessionStore({ home })
    const session = await store.createSession("default")
    for (let i = 0; i < 6; i++) {
      await store.appendMessage(session.id, { id: `m-${i}`, role: "user", content: `msg ${i}`, createdAt: i + 1 } as never)
    }
    await store.appendMessage(session.id, { id: "load-1", role: "system", loadedAgent: "code", content: "### code（提示词）", createdAt: 7 } as never)
    for (let i = 6; i < 10; i++) {
      await store.appendMessage(session.id, { id: `m-${i}`, role: "assistant", content: `msg ${i}`, createdAt: i + 2 } as never)
    }
    // 压缩中间区间（含系统提示词与用户输入）：系统提示词原位保留，其余（含用户输入）并入摘要
    await store.compactMessages(session.id, "default", { from: 1, to: 9, summary: "压缩摘要" })
    const loaded = await store.load(session.id)
    expect(loaded!.messages.some((m) => m.loadedAgent === "code")).toBe(true)
    // 区间内的用户输入（m-1..m-5）已被摘要替换并移除（远消息完全抛弃）
    for (let i = 1; i < 6; i++) expect(loaded!.messages.some((m) => m.id === `m-${i}`)).toBe(false)
    // 区间内的 assistant 消息同被摘要替换（m-6/m-7 在区间内；m-8/m-9 区间外保留）
    expect(loaded!.messages.some((m) => m.compacted)).toBe(true)
    expect(loaded!.messages.some((m) => m.id === "m-6" || m.id === "m-7")).toBe(false)
    expect(loaded!.messages.some((m) => m.id === "m-8")).toBe(true)
    // 摘要计数 = 实际移除条数（区间内 5 条 user + 2 条 assistant）
    expect(loaded!.messages.find((m) => m.compacted)!.summary).toContain("已压缩 7 条")
    rmSync(home, { recursive: true, force: true })
  })

  test("compactMessages 边界切在 assistant(toolCalls)/tool 配对中间时不产生孤儿（配对修复）", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-store-compact-pair-"))
    const store = new SessionStore({ home })
    const session = await store.createSession("default")
    // [A(tc), T, A(tc), T, U] 压缩 [0,2)：第一条配对整体入摘要，第二条保留——不产生孤儿
    await store.appendMessage(session.id, { id: "a1", role: "assistant", content: "call1", toolCalls: [{ id: "tc1", name: "sh", arguments: {} }], createdAt: 1 } as never)
    await store.appendMessage(session.id, { id: "t1", role: "tool", content: "r1", toolCallId: "tc1", name: "sh", createdAt: 2 } as never)
    await store.appendMessage(session.id, { id: "a2", role: "assistant", content: "call2", toolCalls: [{ id: "tc2", name: "sh", arguments: {} }], createdAt: 3 } as never)
    await store.appendMessage(session.id, { id: "t2", role: "tool", content: "r2", toolCallId: "tc2", name: "sh", createdAt: 4 } as never)
    await store.appendMessage(session.id, { id: "u1", role: "user", content: "next", createdAt: 5 } as never)
    await store.compactMessages(session.id, "default", { from: 0, to: 2, summary: "第一对已压缩" })
    const loaded = await store.load(session.id)
    const tools = loaded!.messages.filter((m) => m.role === "tool")
    const assistants = loaded!.messages.filter((m) => m.role === "assistant")
    // 剩余 tool 消息（t2）必有发起 assistant（a2）；孤儿 tool（tc1 随 a1 被压缩）不残留
    expect(tools.every((t) => assistants.some((a) => a.toolCalls?.some((tc) => tc.id === t.toolCallId)))).toBe(true)
    expect(loaded!.messages.some((m) => m.role === "tool" && m.toolCallId === "tc1")).toBe(false)
    rmSync(home, { recursive: true, force: true })
  })

  test("repairToolPairing：孤儿 tool 丢弃/受保护补桩、中途未应答补占位（磁盘装载自愈）", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-store-repair-"))
    const store = new SessionStore({ home })
    const session = await store.createSession("default")
    // 构造历史损坏：中途未应答 toolCalls（a1 无结果即被 u1 跟随）、孤儿普通 tool（t-x）、孤儿受保护 tool（t-run）
    await store.appendMessage(session.id, { id: "a1", role: "assistant", content: "x", toolCalls: [{ id: "tc-1", name: "sh", arguments: {} }], createdAt: 1 } as never)
    await store.appendMessage(session.id, { id: "u1", role: "user", content: "q", createdAt: 2 } as never)
    await store.appendMessage(session.id, { id: "t-x", role: "tool", content: "orphan", toolCallId: "tc-none", name: "sh", createdAt: 3 } as never)
    await store.appendMessage(session.id, { id: "t-run", role: "tool", content: "archive", toolCallId: "tc-run", name: "subsession_run", subSessionArchive: { entries: [] }, createdAt: 4 } as never)
    // 新实例（无内存缓存）从磁盘装载：readFileByPath 修复
    const store2 = new SessionStore({ home })
    const loaded = await store2.load(session.id, "default")
    // a1 的 tc-1 得到占位结果（在 u1 之前，保持 assistant→tool 相邻）
    const placeholder = loaded!.messages.find((m) => m.role === "tool" && m.toolCallId === "tc-1")
    expect(placeholder).toBeTruthy()
    expect(loaded!.messages.indexOf(placeholder!)).toBeLessThan(loaded!.messages.findIndex((m) => m.id === "u1"))
    // 孤儿普通 tool 丢弃；受保护 t-run 前补最小 assistant 桩（紧邻其后）
    expect(loaded!.messages.some((m) => m.id === "t-x")).toBe(false)
    const stubIdx = loaded!.messages.findIndex((m) => m.role === "assistant" && m.toolCalls?.some((tc) => tc.id === "tc-run"))
    expect(stubIdx).toBeGreaterThan(-1)
    expect(loaded!.messages.findIndex((m) => m.id === "t-run")).toBe(stubIdx + 1)
    // 全序列两两配对完整（OpenAI/Anthropic 校验前提）
    const seen = new Set<string>()
    for (const m of loaded!.messages) {
      if (m.role === "tool") expect(seen.has(m.toolCallId!)).toBe(true)
      if (m.role === "assistant" && m.toolCalls) for (const tc of m.toolCalls) seen.add(tc.id)
    }
    rmSync(home, { recursive: true, force: true })
  })
})

describe("resolvePreviewFile（files/preview 接口路径解析：会话相对 + 项目绝对路径，用户隔离）", () => {
  const SID = "abcdef01abcdef01abcdef01abcdef01"
  const home = mkdtempSync(join(tmpdir(), "gebai-preview-"))
  const store = new SessionStore({ home })

  test("相对路径与 resolveSessionTmpFile 同规则（会话 tmp/ 为根，兼容 tmp/ 前缀）", () => {
    const a = store.resolvePreviewFile(SID, "u1", "tmp/a.txt", false)
    const b = store.resolvePreviewFile(SID, "u1", "a.txt", false)
    expect(a).toBe(b)
    expect(a.startsWith(join(sessionPath(home, "u1", SID), "tmp"))).toBe(true)
  })

  test("沙箱用户：绝对路径仅允许本用户数据目录内（跨用户目录/数据根外拒绝）", () => {
    const inside = store.resolvePreviewFile(SID, "u1", join(home, "users", "u1", "projects", "app", "a.ts"), true)
    expect(inside).toBe(join(home, "users", "u1", "projects", "app", "a.ts"))
    expect(() => store.resolvePreviewFile(SID, "u1", join(home, "users", "u2", "secret.txt"), true)).toThrow()
    expect(() => store.resolvePreviewFile(SID, "u1", join(home, "config.json"), true)).toThrow()
    expect(() => store.resolvePreviewFile(SID, "u1", resolve(join(tmpdir(), "gebai-outside.txt")), true)).toThrow()
  })

  test("非沙箱（本地模式操作者本人）：绝对路径放开（与文件工具能力对齐）", () => {
    const abs = resolve(join(tmpdir(), "some-project", "src", "a.ts"))
    expect(store.resolvePreviewFile(SID, "u1", abs, false)).toBe(abs)
  })

  test("沙箱用户相对路径仍拒绝穿越（../ 越界会话 tmp）", () => {
    expect(() => store.resolvePreviewFile(SID, "u1", "../chat.json", true)).toThrow()
  })

  rmSync(home, { recursive: true, force: true })
})
