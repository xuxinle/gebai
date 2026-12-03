/**
 * 霜天子代理工具测试：用真实 TCP mock 控制通道 + 假 ToolContext（真实临时目录）验证
 * ① 查询类工具（tree/find/get/visual/metrics/wait）的透传与错误处理；
 * ② 写类工具（set/invoke/click/type/key）的参数整形与审批声明；
 * ③ run 工具的生命周期（自举判定/构建失败传播/启动握手/停止优雅退出）；
 * ④ capture 的截图落盘与图片块。
 */
import { afterEach, describe, expect, test } from "bun:test"
import { existsSync, mkdirSync, readFileSync, writeFileSync } from "node:fs"
import { tmpdir, homedir } from "node:os"
import { isAbsolute, dirname, join } from "node:path"
import { createServer, type Server, type Socket } from "node:net"
import { mkdtempSync } from "node:fs"
import type { ToolContext } from "@gebai/sdk"
import { tools } from "./shuangtian_tools"

// 平台差异（测试夹具面向 Windows/Linux 两平台；此前只在 POSIX 下跑，Windows 上夹具会拼坏路径）
const IS_WIN = process.platform === "win32"
const BOOTSTRAP_SCRIPT = IS_WIN ? "bootstrap.ps1" : "bootstrap.sh"
const LAUNCH_MARK = IS_WIN ? "Start-Process" : "setsid"

interface MockControl {
  port: number
  calls: Array<{ method: string; params: Record<string, unknown> }>
  close: () => Promise<void>
  setHandler: (handler: (method: string, params: Record<string, unknown>) => unknown | { __error: { code: string; message: string } }) => void
}

async function startControl(): Promise<MockControl> {
  const calls: Array<{ method: string; params: Record<string, unknown> }> = []
  let handler: (method: string, params: Record<string, unknown>) => unknown | { __error: { code: string; message: string } } = (method) => ({ method })
  const sockets = new Set<Socket>()
  const server: Server = createServer((socket) => {
    sockets.add(socket)
    socket.on("close", () => sockets.delete(socket))
    let buffer = Buffer.alloc(0)
    socket.on("data", (chunk: Buffer) => {
      buffer = Buffer.concat([buffer, chunk])
      while (buffer.length >= 4) {
        const length = buffer.readUInt32BE(0)
        if (buffer.length < 4 + length) break
        const message = JSON.parse(buffer.subarray(4, 4 + length).toString("utf8")) as {
          id: number
          method: string
          params: Record<string, unknown>
        }
        buffer = buffer.subarray(4 + length)
        // 客户端每次连接会自动前置一个合成 hello（服务端协议门所必需）；
        // 测试关注的是“用户请求”，故把它过滤出 calls 视图（仍会被应答——
        // 握手行为本身由 shuangtian_client.test.ts 的专项用例验证）。
        const synthetic_handshake =
          message.method === "hello" && (message.params ?? {}).client === "shuangtian-agent"
        if (!synthetic_handshake) calls.push({ method: message.method, params: message.params ?? {} })
        const result = handler(message.method, message.params ?? {})
        const payload =
          typeof result === "object" && result !== null && "__error" in result
            ? JSON.stringify({ id: message.id, ok: false, error: (result as { __error: unknown }).__error })
            : JSON.stringify({ id: message.id, ok: true, result })
        const encoded = Buffer.from(payload, "utf8")
        const header = Buffer.alloc(4)
        header.writeUInt32BE(encoded.length, 0)
        socket.write(Buffer.concat([header, encoded]))
      }
    })
  })
  await new Promise<void>((resolve) => server.listen(0, "127.0.0.1", resolve))
  const address = server.address()
  const port = typeof address === "object" && address !== null ? address.port : 0
  return {
    port,
    calls,
    setHandler: (next) => {
      handler = next
    },
    close: async () => {
      for (const socket of sockets) socket.destroy()
      await new Promise<void>((resolve) => server.close(() => resolve()))
    },
  }
}

interface FakeEnv {
  ctx: ToolContext
  commands: Array<{ cmd: string; workdir?: string }>
  home: string
}

/** 假 ToolContext：真实临时目录 + 记录型 runCommand（不真起进程）。 */
function makeCtx(
  home: string,
  responder: (cmd: string) => { stdout?: string; stderr?: string; code?: number } = () => ({}),
): FakeEnv {
  const workdir = join(home, "users", "default", "sessions", "s1", "tmp")
  mkdirSync(workdir, { recursive: true })
  const commands: Array<{ cmd: string; workdir?: string }> = []
  const ctx: ToolContext = {
    projects: [],
    resolveProjectPath: (name: string) => join(home, name),
    getTodos: async () => [],
    setTodos: async () => {},
    registry: {
      schemas: () => [],
      resolve: () => undefined,
      getAgentNames: () => [],
    },
    listSubAgentDefs: () => [],
    loadSubAgent: async () => {},
    waitForChoice: async () => ({ choice: null, cancelled: true }) as never,
    waitForEnv: async () => false,
    waitForDraw: async () => null,
    user: "default",
    sessionId: "s1",
    workdir,
    sessionWorkdir: workdir,
    home,
    env: {},
    sandboxed: false,
    // 绝对路径必须原样返回：Windows 的 `C:\…` 不以 `/` 开头，旧判定会把它拼到 workdir 后（夹具 bug）
    resolvePath: (p) => (isAbsolute(p) ? p : join(workdir, p)),
    readFile: async (p) => await Bun.file(p).text(),
    readBinaryFile: async (p) => new Uint8Array(await Bun.file(p).arrayBuffer()),
    writeFile: async (p, content) => {
      const { mkdir, writeFile } = await import("node:fs/promises")
      await mkdir(join(p, ".."), { recursive: true })
      await writeFile(p, content)
    },
    listFiles: async () => [],
    listDir: async (p) => {
      const { readdir } = await import("node:fs/promises")
      try {
        const entries = await readdir(p, { withFileTypes: true })
        return entries.map((entry) => ({ name: entry.name, path: join(p, entry.name), isDir: entry.isDirectory() })) as never
      } catch {
        return []
      }
    },
    deleteFile: async (p) => {
      const { rm } = await import("node:fs/promises")
      await rm(p, { force: true })
    },
    moveFile: async () => {},
    runCommand: async (cmd, opts) => {
      commands.push({ cmd, workdir: opts?.workdir })
      const outcome = responder(cmd)
      return { stdout: outcome.stdout ?? "", stderr: outcome.stderr ?? "", code: outcome.code ?? 0 }
    },
    uploadAttachment: async () => "",
    publish: () => {},
  }
  return { ctx, commands, home }
}

/** 造一个最小框架工程目录（含 st.pkg 与已自举的 st）。 */
function makeFramework(home: string): string {
  const root = join(home, "shuangtian")
  mkdirSync(join(root, "build", "bin"), { recursive: true })
  writeFileSync(join(root, "st.pkg"), JSON.stringify({ name: "shuangtian", version: "0.1.0" }))
  // 平台正确的二进制名：Windows 是 st.exe（stBinary 按平台拼名，写错就永远走自举）
  writeFileSync(join(root, "build", "bin", IS_WIN ? "st.exe" : "st"), "#!/bin/sh\nexit 0\n")
  return root
}

const controls: MockControl[] = []
afterEach(async () => {
  while (controls.length > 0) {
    const control = controls.pop()
    if (control) await control.close()
  }
})

async function control(): Promise<MockControl> {
  const server = await startControl()
  controls.push(server)
  return server
}

/** 取一个**当前无人监听**的端口（绑完立即释放）：用来制造“陈旧控制文件”。 */
async function closedPort(): Promise<number> {
  const server: Server = createServer()
  await new Promise<void>((resolve) => server.listen(0, "127.0.0.1", resolve))
  const address = server.address()
  const port = typeof address === "object" && address !== null ? address.port : 0
  await new Promise<void>((resolve) => server.close(() => resolve()))
  return port
}

describe("只读查询工具", () => {
  test("tree/find/get/visual/metrics 透传参数并返回结构化 data", async () => {
    const server = await control()
    server.setHandler((method, params) => ({ method, params, tree: { id: "root" } }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const target = `127.0.0.1:${server.port}`

    const tree = await tools.tree.execute({ depth: 2, target }, ctx)
    expect(tree.output).toContain("tree")
    expect(server.calls[0]).toEqual({ method: "tree", params: { depth: 2 } })

    await tools.find.execute({ selector: "Button[text~=保存]", limit: 5, target }, ctx)
    expect(server.calls[1].params).toEqual({ selector: "Button[text~=保存]", limit: 5 })

    await tools.get.execute({ id: "#btn-save", target }, ctx)
    expect(server.calls[2].params).toEqual({ id: "#btn-save" })

    await tools.visual.execute({ target }, ctx)
    expect(server.calls[3].method).toBe("visual")

    const metrics = await tools.metrics.execute({ target }, ctx)
    expect(metrics.data).toMatchObject({ method: "metrics" })
  })

  test("大结果集裁剪：tree/visual 的 compact/types/max_chars、find 的 offset/compact 都只在给了才下发", async () => {
    const server = await control()
    server.setHandler((method, params) => ({ method, params }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const target = `127.0.0.1:${server.port}`

    await tools.tree.execute({ depth: 0, compact: true, types: ["Button", "Input"], max_chars: 8000, target }, ctx)
    expect(server.calls[0]).toEqual({
      method: "tree",
      params: { depth: 0, compact: true, types: ["Button", "Input"], max_chars: 8000 },
    })
    // 不给就不带：服务端靠“有没有这个键”区分默认行为，补个 false 会把语义改掉
    await tools.tree.execute({ target }, ctx)
    expect(server.calls[1].params).toEqual({ depth: 3 })

    await tools.visual.execute({ compact: true, types: ["Text"], target }, ctx)
    expect(server.calls[2].params).toEqual({ compact: true, types: ["Text"] })

    await tools.find.execute({ selector: "Button", limit: 5, offset: 10, compact: true, target }, ctx)
    expect(server.calls[3].params).toEqual({ selector: "Button", limit: 5, offset: 10, compact: true })
  })

  test("控制通道错误被转成可读文本（工具不抛异常）", async () => {    const server = await control()
    server.setHandler(() => ({ __error: { code: "not_found", message: "未找到元素: #nope" } }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const result = await tools.get.execute({ id: "#nope", target: `127.0.0.1:${server.port}` }, ctx)
    expect(result.output).toContain("not_found")
    expect(result.output).toContain("解析失败".slice(0, 0) + "未找到元素")
  })

  test("无运行实例时给出可操作的指引", async () => {
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const result = await tools.tree.execute({}, ctx)
    expect(result.output).toContain("未找到运行中的应用")
    expect(result.output).toContain("shuangtian_run")
  })

  test("apps：扫描运行期控制文件并校验连通性", async () => {
    // 夹具走**真 ToolContext 的形状**：`scanControlFilesSync` 自己读目录，
    // 与运行时（listDir 回 path 而非 name 的那个版本）口径一致——
    // 旧实现的假 ctx 返回 `{name}`，恰好避开了“读 name 恒为空”的真缺陷（§7.2 假绿）。
    const server = await control()
    server.setHandler(() => ({ app: { name: "mdeditor" }, backend: "headless" }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const dir = join(ctx.resolvePath(".shuangtian"))
    mkdirSync(dir, { recursive: true })
    writeFileSync(join(dir, "mdeditor-control.json"), JSON.stringify({ port: server.port, pid: 4242 }))

    const result = await tools.apps.execute({}, ctx)
    expect(result.output).toContain("mdeditor")
    expect(result.output).toContain("可控制")
    expect(result.data).toMatchObject({ ok: true })
    const apps = (result.data as { apps: Array<{ app: string }> }).apps
    expect(apps).toHaveLength(1)
    expect(apps[0].app).toBe("mdeditor")
  })

  // ————————————————————————————————————————————————————————————————
  // 回归：目标发现（小模型“工具用不了”的真因）
  // ————————————————————————————————————————————————————————————————
  test("省略 target：自动选中本会话唯一存活实例（不再写死 mdeditor/gallery）", async () => {
    const server = await control()
    server.setHandler((method) => ({ method, tree: { id: "root" } }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const dir = join(ctx.resolvePath(".shuangtian"))
    mkdirSync(dir, { recursive: true })
    // 名字故意不是 mdeditor/gallery：旧实现会因此找不到实例。
    // pid=0 → 跳过“判活”（测试进程名与 app 名不匹配会被当成 PID 复用）。
    writeFileSync(join(dir, "gbcode-control.json"), JSON.stringify({ port: server.port, pid: 0 }))

    const result = await tools.tree.execute({ depth: 1 }, ctx)
    expect(result.output).toContain("root")
    expect(server.calls.map((call) => call.method)).toContain("tree")
  })

  test("多个存活实例：报 ambiguous 并要求指定，绝不静默猜一个", async () => {
    const first = await control()
    const second = await control()
    first.setHandler(() => ({ tree: { id: "first" } }))
    second.setHandler(() => ({ tree: { id: "second" } }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const dir = join(ctx.resolvePath(".shuangtian"))
    mkdirSync(dir, { recursive: true })
    writeFileSync(join(dir, "alpha-control.json"), JSON.stringify({ port: first.port, pid: 0 }))
    writeFileSync(join(dir, "beta-control.json"), JSON.stringify({ port: second.port, pid: 0 }))
    const ambiguous = await tools.tree.execute({ depth: 1 }, ctx)
    expect(ambiguous.output).toContain("ambiguous")
    expect(ambiguous.output).toContain("alpha")
    expect(ambiguous.output).toContain("beta")
    // 指定之后才能落到具体实例
    const chosen = await tools.tree.execute({ depth: 1, app: "beta" }, ctx)
    expect(chosen.output).toContain("second")
  })

  test("指定 app：按名字选中对应控制文件（多实例下的确定性入口）", async () => {
    const server = await control()
    server.setHandler(() => ({ tree: { id: "gb" } }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const dir = join(ctx.resolvePath(".shuangtian"))
    mkdirSync(dir, { recursive: true })
    writeFileSync(join(dir, "gbcode-control.json"), JSON.stringify({ port: server.port, pid: 0 }))

    const result = await tools.tree.execute({ depth: 1, app: "gbcode" }, ctx)
    expect(result.output).toContain("gb")
  })

  test("capture：服务端返回空 path 时回落到请求路径，且文件不存在就明说", async () => {
    const server = await control()
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const path = join(home, "shot.png")
    // ① 服务端没回 path（如 encode=base64 分支）→ 用请求路径，并把**真实存在**的文件报出来
    server.setHandler(() => ({ format: "png", bytes: 4 }))
    writeFileSync(path, Buffer.from([0x89, 0x50, 0x4e, 0x47]))
    const ok = await tools.capture.execute({ path, target: `127.0.0.1:${server.port}` }, ctx)
    expect(ok.output).toContain(path)
    expect(ok.blocks?.[0]).toMatchObject({ type: "image", path })

    // ③ 服务端回**空串 path**（不是 undefined）→ 不得把空串当路径报出去。
    // 这条是区分“按类型取”与“String() 吞掉”的关键：旧写法 `String("" ?? path)`
    // 得到空串，输出会变成“截图已保存: ”（下游拿到空路径）。
    server.setHandler(() => ({ path: "", format: "png" }))
    const blank = await tools.capture.execute({ path, target: `127.0.0.1:${server.port}` }, ctx)
    expect(blank.output).toContain(path)
    expect(blank.output).not.toMatch(/已保存:\s*$/)

    // ② 声称成功但文件并不在磁盘上 → 不得照常报“截图已保存”
    const ghost = join(home, "ghost.png")
    server.setHandler(() => ({ path: ghost, format: "png" }))
    const bad = await tools.capture.execute({ path: join(home, "wanted.png"), target: `127.0.0.1:${server.port}` }, ctx)
    expect(bad.output).toContain("未落盘")
    expect(bad.blocks).toBeUndefined()
  })

  test("capture：自然路径（会话下非 .shuangtian）自动落到白名单内的 shots/", async () => {
    // 应用侧白名单是“temp / 可执行文件目录 / 控制文件目录且**不递归**”，
    // 而控制文件在 <会话>/.shuangtian/ → 只有 .shuangtian 子树可写。
    // 传 <会话>/qa/x.png 时服务端会直接拒；工具应先把它落到 shots/ 并明说。
    const server = await control()
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    // 用**明确不在白名单里**的绝对路径（home 下）：会话目录本身在 /tmp 下，
    // 而 /tmp 恰好在应用的 temp 白名单内——用例若用 <会话>/qa/x.png 就恰好
    // 绕过改写分支（夹具环境比真实环境宽松，CONVENTIONS §7.2 那类）。
    const wanted = join(homedir(), "gebai-shot-whitelist-probe.png")
    server.setHandler((method, params) => {
      // 只应答 capture：同一连接上还有合成的 hello 握手（也走这个 handler）
      if (method !== "capture") return { ok: true }
      const p = String(params.path ?? "")
      mkdirSync(dirname(p), { recursive: true })
      writeFileSync(p, Buffer.from([0x89, 0x50, 0x4e, 0x47]))
      return { path: p, format: "png" }
    })
    const result = await tools.capture.execute({ path: wanted, target: `127.0.0.1:${server.port}` }, ctx)
    const called = String(server.calls.at(-1)?.params.path ?? "")
    expect(called.replace(/\\/g, "/")).toContain("/.shuangtian/shots/gebai-shot-whitelist-probe.png")
    expect(result.output).toContain("已改落")
    expect(result.blocks?.[0]).toMatchObject({ type: "image" })
  })

  test("wait：超时返回 satisfied=false（不报错）", async () => {
    const server = await control()
    server.setHandler(() => ({ satisfied: false, elapsed_ms: 1000, detail: "等待超时: text" }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const result = await tools.wait.execute(
      { for: "text", text: "完成", timeout_ms: 200, target: `127.0.0.1:${server.port}` },
      ctx,
    )
    expect(result.data).toMatchObject({ satisfied: false })
  })
})

describe("写类工具", () => {
  test("set/invoke/click/type/key 需要审批（写与输入类）", () => {
    expect(tools.set.requiresApproval).toBe(true)
    expect(tools.invoke.requiresApproval).toBe(true)
    expect(tools.click.requiresApproval).toBe(true)
    expect(tools.type.requiresApproval).toBe(true)
    expect(tools.key.requiresApproval).toBe(true)
      // 只读类免审批
  for (const name of ["tree", "find", "get", "visual", "metrics", "capture", "capture_hash", "visual_diff", "wait", "apps", "doc"] as const) {
    expect(tools[name].requiresApproval ?? false).toBe(false)
  }
  })

  test("click 坐标与修饰键按协议整形（逻辑像素）", async () => {
    const server = await control()
    server.setHandler(() => ({ handled: true, hit: { id: "#btn" } }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    await tools.click.execute(
      { x: 120.5, y: 64, kind: "dblclick", ctrl: true, shift: true, target: `127.0.0.1:${server.port}` },
      ctx,
    )
    expect(server.calls[0].method).toBe("input.mouse")
    expect(server.calls[0].params).toMatchObject({
      kind: "dblclick",
      x: 120.5,
      y: 64,
      ctrl: true,
      shift: true,
      alt: false,
      button: 1,
    })
  })

  test("type 支持先聚焦指定组件再输入", async () => {
    const server = await control()
    server.setHandler(() => ({ handled: true, focused: "#editor" }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    await tools.type.execute({ text: "霜天", id: "#editor", target: `127.0.0.1:${server.port}` }, ctx)
    expect(server.calls[0].params).toEqual({ text: "霜天", id: "#editor" })
  })

  test("set 传 props 对象", async () => {
    const server = await control()
    server.setHandler(() => ({ changed: ["text"] }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const result = await tools.set.execute(
      { id: "#title", props: { text: "新标题" }, target: `127.0.0.1:${server.port}` },
      ctx,
    )
    expect(server.calls[0].params).toEqual({ id: "#title", props: { text: "新标题" } })
    expect(result.data).toMatchObject({ changed: ["text"] })
  })

  test("call 逃生门透传任意方法与参数", async () => {
    const server = await control()
    server.setHandler((method, params) => ({ method, params }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    await tools.call.execute(
      { method: "app", params: { action: "set_scale", scale: 2 }, target: `127.0.0.1:${server.port}` },
      ctx,
    )
    expect(server.calls[0]).toMatchObject({ method: "app", params: { action: "set_scale", scale: 2 } })
  })

  test("click：按 id 点元素（不要求手算坐标）", async () => {
    const server = await control()
    server.setHandler(() => ({ handled: true, hit: { id: "#btn-save" } }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const result = await tools.click.execute({ id: "#btn-save", target: `127.0.0.1:${server.port}` }, ctx)
    expect(server.calls[0].method).toBe("input.mouse")
    expect(server.calls[0].params).toMatchObject({ kind: "click", id: "#btn-save", button: 1 })
    expect(result.output).not.toContain("没有命中")
  })

  test("click：drag 缺 to_x/to_y、wheel 缺 delta 时明确拒绝（不下发半成品事件）", async () => {
    const server = await control()
    server.setHandler(() => ({ handled: true }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const target = `127.0.0.1:${server.port}`
    const drag = await tools.click.execute({ x: 10, y: 10, kind: "drag", target }, ctx)
    expect(drag.output).toContain("to_x")
    const wheel = await tools.click.execute({ x: 10, y: 10, kind: "wheel", target }, ctx)
    expect(wheel.output).toContain("delta")
    expect(server.calls.length).toBe(0)

    await tools.click.execute({ x: 10, y: 10, kind: "drag", to_x: 90, to_y: 40, target }, ctx)
    expect(server.calls[0].params).toMatchObject({ kind: "drag", to_x: 90, to_y: 40 })
    await tools.click.execute({ x: 10, y: 10, kind: "wheel", delta: -120, target }, ctx)
    expect(server.calls[1].params).toMatchObject({ kind: "wheel", delta: -120 })
  })

  test("invoke：force 只在显式要求时下发", async () => {
    const server = await control()
    server.setHandler(() => ({ handled: true }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const target = `127.0.0.1:${server.port}`
    await tools.invoke.execute({ id: "#panel", action: "click", target }, ctx)
    expect(server.calls[0].params).not.toHaveProperty("force")
    await tools.invoke.execute({ id: "#panel", action: "click", force: true, target }, ctx)
    expect(server.calls[1].params).toMatchObject({ force: true })
  })

  test("wait：property 条件带 property/value、frames 带帧数（value 不给则不下发）", async () => {
    const server = await control()
    server.setHandler(() => ({ satisfied: true, elapsed_ms: 3, detail: "ok" }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const target = `127.0.0.1:${server.port}`
    await tools.wait.execute(
      { for: "property", selector: "#tab-a", property: "selected", value: "true", target },
      ctx,
    )
    expect(server.calls[0].params).toMatchObject({
      for: "property",
      selector: "#tab-a",
      property: "selected",
      value: "true",
    })
    // 不给 value = 只等「该属性可读」：服务端靠「有没有 value 键」区分，绝不能补个空串
    await tools.wait.execute({ for: "property", selector: "#tab-a", property: "selected", target }, ctx)
    expect(server.calls[1].params).not.toHaveProperty("value")
    await tools.wait.execute({ for: "frames", frames: 3, target }, ctx)
    expect(server.calls[2].params).toMatchObject({ for: "frames", frames: 3 })
  })
})

describe("静默失败提到首行（不让“成功了”盖住“没生效”）", () => {
  test("set 的 rejected：输出首行告警，原始回包完整保留", async () => {
    const server = await control()
    server.setHandler(() => ({ changed: [], rejected: [{ name: "texxt", reason: "unknown_name" }] }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const result = await tools.set.execute(
      { id: "#title", props: { texxt: "x" }, target: `127.0.0.1:${server.port}` },
      ctx,
    )
    expect(result.output.split("\n")[0]).toContain("属性被拒")
    expect(result.output).toContain("texxt")
    expect(result.output).toContain("unknown_name")
  })

  test("invoke 的 handled=false：告警带上服务端原因", async () => {
    const server = await control()
    server.setHandler(() => ({ handled: false, action: "clik", error: "元素 #btn 不支持动作 clik" }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const result = await tools.invoke.execute(
      { id: "#btn", action: "clik", target: `127.0.0.1:${server.port}` },
      ctx,
    )
    expect(result.output.split("\n")[0]).toContain("动作未执行")
    expect(result.output).toContain("不支持动作")
  })

  test("点击落空（hit 为空）与 wait 超时：都给出可行动告警", async () => {
    const server = await control()
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const target = `127.0.0.1:${server.port}`
    server.setHandler(() => ({ handled: false, hit: {} }))
    const clicked = await tools.click.execute({ x: 3, y: 4, target }, ctx)
    expect(clicked.output).toContain("没有命中")
    server.setHandler(() => ({ satisfied: false, elapsed_ms: 200, detail: "等待超时: text" }))
    const waited = await tools.wait.execute({ for: "text", text: "完成", timeout_ms: 200, target }, ctx)
    expect(waited.output.split("\n")[0]).toContain("条件未满足")
  })
})

describe("batch（一次调用多指令）", () => {
  test("多条指令按序发在同一条连接上，结果逐条汇总", async () => {
    const server = await control()
    server.setHandler((method) => ({ method, ok: true }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const result = await tools.batch.execute(
      {
        actions: [
          { method: "set", params: { id: "#a", props: { text: "1" } } },
          { method: "invoke", params: { id: "#btn" } },
          { method: "wait", params: { for: "frames", frames: 1 } },
        ],
        target: `127.0.0.1:${server.port}`,
      },
      ctx,
    )
    expect(server.calls.map((call) => call.method)).toEqual(["set", "invoke", "wait"])
    expect(result.data).toMatchObject({ ok: true, total: 3, executed: 3, failed: 0 })
    expect(result.output).toContain("全部成功")
  })

  test("首条失败即停（默认），continue_on_error 时跑完并标出失败项", async () => {
    const server = await control()
    server.setHandler((method) =>
      method === "set"
        ? { __error: { code: "not_found", message: "未找到元素: #a" } }
        : { method, ok: true },
    )
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const target = `127.0.0.1:${server.port}`
    const stop = await tools.batch.execute(
      { actions: [{ method: "set", params: { id: "#a" } }, { method: "invoke", params: { id: "#b" } }], target },
      ctx,
    )
    // 遇错即停是**真的没下发**：首条失败后，第二条帧根本不会写出（不是“发了再标红”）
    expect(server.calls.map((call) => call.method)).toEqual(["set"])
    expect(stop.data).toMatchObject({ ok: false, failed: 1, first_failure: 0, executed: 1, not_sent: 1 })
    expect(stop.output).toContain("未下发")
    expect(stop.output).toContain("not_found")

    const keep = await tools.batch.execute(
      {
        actions: [
          { method: "set", params: { id: "#a" } },
          { method: "set", params: { id: "#b" } },
          { method: "invoke", params: { id: "#c" } },
        ],
        continue_on_error: true,
        target,
      },
      ctx,
    )
    expect(keep.data).toMatchObject({ ok: false, executed: 3, failed: 2 })
  })

  test("batch 里的静默失败也进告警行（避免“全绿”假象）", async () => {
    const server = await control()
    server.setHandler(() => ({ handled: false, action: "nope" }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const result = await tools.batch.execute(
      { actions: [{ method: "invoke", params: { id: "#x", action: "nope" } }], target: `127.0.0.1:${server.port}` },
      ctx,
    )
    expect(result.output).toContain("动作未执行")
  })

  test("batch 需审批；actions 为空时明确报错（不发空连接）", async () => {
    expect(tools.batch.requiresApproval).toBe(true)
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const result = await tools.batch.execute({ actions: [] }, ctx)
    expect(result.output).toContain("actions")
  })
})

  test("wait 超时且选择器不像 id 时，直接指出“漏了 #就查不到”（实测最贵的一脚）", async () => {
    const server = await control()
    server.setHandler(() => ({ satisfied: false, elapsed_ms: 100, detail: "等待超时: property" }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const target = `127.0.0.1:${server.port}`
    const bare = await tools.wait.execute(
      { for: "property", selector: "nav-overview", property: "text", value: "概览", timeout_ms: 100, target },
      ctx,
    )
    expect(bare.output).toContain("#nav-overview")
    const hashed = await tools.wait.execute(
      { for: "property", selector: "#nav-overview", property: "text", value: "概览", timeout_ms: 100, target },
      ctx,
    )
    expect(hashed.output).not.toContain("请写成")
  })

describe("theme / app / clipboard（补齐控制通道已有能力）", () => {
  test("theme：纯查询免审批，写类需审批", async () => {
    const decide = tools.theme.requiresApproval as (args: Record<string, unknown>) => boolean
    expect(decide({})).toBe(false)
    expect(decide({ tokens: true })).toBe(false)
    expect(decide({ mode: "dark" })).toBe(true)
    expect(decide({ name: "cny" })).toBe(true)
    expect(decide({ set: { colors: { primary: "#fff" } } })).toBe(true)
  })

  test("theme：回包首行给出主题名与 token 项数", async () => {
    const server = await control()
    server.setHandler(() => ({ mode: "dark", name: "ink", tokens: { colors: { primary: "#111", bg: "#000" } } }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const result = await tools.theme.execute({ tokens: true, target: `127.0.0.1:${server.port}` }, ctx)
    expect(result.output).toContain("ink")
    expect(result.output).toContain("token 2 项")
    expect(server.calls[0]).toEqual({ method: "theme", params: { tokens: true } })
  })

  test("app：log 免审批并把日志展开成行；窗口/DPI 类需审批", async () => {
    const decide = tools.app.requiresApproval as (args: Record<string, unknown>) => boolean
    expect(decide({ action: "log" })).toBe(false)
    expect(decide({})).toBe(false)
    expect(decide({ action: "maximize" })).toBe(true)
    expect(decide({ action: "set_scale", scale: 2 })).toBe(true)

    const server = await control()
    server.setHandler(() => ({ lines: ["[info] a", "[warn] b"] }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const result = await tools.app.execute({ action: "log", limit: 2, target: `127.0.0.1:${server.port}` }, ctx)
    expect(result.output).toContain("[info] a")
    expect(result.output).toContain("[warn] b")
    expect(server.calls[0]).toEqual({ method: "app", params: { action: "log", limit: 2 } })
  })

  test("app：DPI 类缺 scale 时不下发；quit 引导到 run(action=stop)", async () => {
    const server = await control()
    server.setHandler(() => ({ ok: true }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const target = `127.0.0.1:${server.port}`
    expect((await tools.app.execute({ action: "set_scale", target }, ctx)).output).toContain("scale")
    expect((await tools.app.execute({ action: "quit", target }, ctx)).output).toContain("run(action=stop)")
    expect(server.calls.length).toBe(0)
  })

  test("clipboard：get 免审批、set 需审批，写入字节数如实回报", async () => {
    const decide = tools.clipboard.requiresApproval as (args: Record<string, unknown>) => boolean
    expect(decide({})).toBe(false)
    expect(decide({ action: "get" })).toBe(false)
    expect(decide({ action: "set", text: "x" })).toBe(true)

    const server = await control()
    server.setHandler((_method, params) =>
      (params as Record<string, unknown>).action === "set" ? { ok: true, length: 6 } : { text: "hello", available: true },
    )
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const target = `127.0.0.1:${server.port}`
    expect((await tools.clipboard.execute({ target }, ctx)).output).toContain("hello")
    expect((await tools.clipboard.execute({ action: "set", text: "霜天", target }, ctx)).output).toContain(
      "6 字节",
    )
  })
})

describe("capture", () => {
  test("按指定路径落盘并返回图片块", async () => {
    const server = await control()
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const path = join(home, "shot.png")
    server.setHandler(() => {
      // 模拟服务端写盘（真实实现由应用侧写 PNG）
      writeFileSync(path, Buffer.from([0x89, 0x50, 0x4e, 0x47]))
      return { path, format: "png", region: { x: 0, y: 0, width: 1280, height: 800 } }
    })
    const result = await tools.capture.execute({ path, target: `127.0.0.1:${server.port}` }, ctx)
    expect(result.output).toContain(path)
    expect(result.blocks?.[0]).toMatchObject({ type: "image", path })
    expect(server.calls[0].params).toMatchObject({ encode: "file", path })
    expect(existsSync(path)).toBe(true)
  })

  test("region 参数只在同时给出宽高时下发", async () => {
    const server = await control()
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    server.setHandler(() => ({ path: join(home, "x.png"), format: "png" }))
    await tools.capture.execute({ x: 10, y: 20, width: 100, height: 50, path: join(home, "x.png"), target: `127.0.0.1:${server.port}` }, ctx)
    expect(server.calls[0].params.region).toEqual({ x: 10, y: 20, width: 100, height: 50 })
  })

  test("控制通道失败时返回文本且不带图片块", async () => {
    const server = await control()
    server.setHandler(() => ({ __error: { code: "invalid", message: "截图区域为空" } }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const result = await tools.capture.execute({ target: `127.0.0.1:${server.port}` }, ctx)
    expect(result.blocks).toBeUndefined()
    expect(result.output).toContain("invalid")
  })
})

describe("视觉断言（capture_hash / visual_diff）", () => {
  test("capture_hash：默认全屏、region 随宽高下发（逻辑坐标）", async () => {
    const server = await control()
    server.setHandler(() => ({ hash: "abc", algorithm: "fnv1a64", width: 100, height: 50 }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const target = `127.0.0.1:${server.port}`

    const full = await tools.capture_hash.execute({ target }, ctx)
    expect(server.calls[0]).toEqual({ method: "capture.hash", params: {} })
    expect(full.data).toMatchObject({ hash: "abc" })

    await tools.capture_hash.execute({ id: "#panel", x: 1, y: 2, width: 8, height: 9, target }, ctx)
    expect(server.calls[1].params).toEqual({ id: "#panel", region: { x: 1, y: 2, width: 8, height: 9 } })
  })

  test("visual_diff：path 解析为绝对路径，写基线/参数透传", async () => {
    const server = await control()
    server.setHandler((method, params) => ({ method, params }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const result = await tools.visual_diff.execute(
      { path: "baselines/home.png", write_baseline: true, threshold: 2, tolerance: 0.001, target: `127.0.0.1:${server.port}` },
      ctx,
    )
    expect(server.calls[0].method).toBe("visual.diff")
    expect(String(server.calls[0].params.path)).toContain("baselines")
    expect(server.calls[0].params).toMatchObject({ write_baseline: true, threshold: 2, tolerance: 0.001 })
    expect(result.data).toMatchObject({ method: "visual.diff" })
  })

  test("视觉断言工具免审批（只读）", () => {
    expect(tools.capture_hash.requiresApproval ?? false).toBe(false)
    expect(tools.visual_diff.requiresApproval ?? false).toBe(false)
  })

  test("visual_diff 与 capture 同一套路径口径：自然路径改落白名单并明说实际路径", async () => {
    const server = await control()
    server.setHandler(() => ({ written: true, changed: false, diff_ratio: 0 }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const target = `127.0.0.1:${server.port}`
    // 会话目录本身在系统 temp 之下时，自然路径**就在白名单内**（temp 是白名单之一），
    // 原样透传才是对的。要验“改落”分支，得把会话目录摆到 temp 之外（仍不落盘：只做路径解析）。
    const outside = join(homedir(), "fake-st-tools-session", "tmp")
    const remote = {
      ...ctx,
      workdir: outside,
      sessionWorkdir: outside,
      resolvePath: (p: string) => (isAbsolute(p) ? p : join(outside, p)),
    } as typeof ctx
    const result = await tools.visual_diff.execute({ path: "qa/base.png", write_baseline: true, target }, remote)
    const sent = String(server.calls[0].params.path)
    expect(sent).toContain(".shuangtian")
    expect(sent).toContain("shots")
    expect(sent).toContain("base.png")
    // 改写过就明说：否则调用方会去 qa/base.png 找基线
    expect(result.output).toContain("不在应用的落盘白名单内")
    expect(result.output).toContain(sent)

    // 白名单内路径原样透传、不加提示
    const inside = join(outside, ".shuangtian", "shots", "keep.png")
    const ok = await tools.visual_diff.execute({ path: inside, target }, remote)
    expect(String(server.calls[1].params.path)).toBe(inside)
    expect(ok.output).not.toContain("不在应用的落盘白名单内")
  })
})

describe("wait_event（事件流）", () => {
  test("订阅 hello 后收到推送的 ui.changed 事件（含 changed 清单）", async () => {
    // 自建一个会**推送事件**的 mock：客户端连上后先回 hello 响应，再主动推事件帧。
    const sockets = new Set<Socket>()
    const server: Server = createServer((socket) => {
      sockets.add(socket)
      socket.on("close", () => sockets.delete(socket))
      socket.on("data", () => {
        // hello 响应（id=0 会被客户端当合成握手忽略；无论 id 都会忽略响应帧
        // —— wait_for_event 只收事件帧；这里 id 填 7 也无所谓）
        const hello = JSON.stringify({ id: 7, ok: true, result: { protocol: 1 } })
        const header = Buffer.alloc(4)
        header.writeUInt32BE(Buffer.byteLength(hello), 0)
        socket.write(Buffer.concat([header, Buffer.from(hello, "utf8")]))
        // 紧接两帧事件（先给一个无 changed 的版本事件，再给带 changed 的）
        for (const data of [{ version: 2 }, { version: 3, changed: ["#save"] }]) {
          const body = JSON.stringify({ event: "ui.changed", seq: 1, data })
          const eventHeader = Buffer.alloc(4)
          eventHeader.writeUInt32BE(Buffer.byteLength(body), 0)
          socket.write(Buffer.concat([eventHeader, Buffer.from(body, "utf8")]))
        }
      })
    })
    await new Promise<void>((resolve) => server.listen(0, "127.0.0.1", resolve))
    const address = server.address()
    const port = typeof address === "object" && address !== null ? address.port : 0
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)

    try {
      const result = await tools.wait_event.execute(
        { kinds: ["ui.changed"], count: 2, timeout_ms: 3000, target: `127.0.0.1:${port}` },
        ctx,
      )
      const data = result.data as { count: number; events: Array<{ event: string; data: unknown }> }
      expect(data.count).toBe(2)
      expect(data.events[0]).toMatchObject({ event: "ui.changed", data: { version: 2 } })
      expect(data.events[1]).toMatchObject({ event: "ui.changed", data: { changed: ["#save"] } })
    } finally {
      for (const socket of sockets) socket.destroy()
      await new Promise<void>((resolve) => server.close(() => resolve()))
    }
  })

  test("超时无事件：返回空列表而不报错（由调用方判 satisfied）", async () => {
    const server = await control()
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const result = await tools.wait_event.execute(
      { timeout_ms: 300, target: `127.0.0.1:${server.port}` },
      ctx,
    )
    const data = result.data as { count: number; events: unknown[] }
    expect(data.count).toBe(0)
    expect(data.events).toEqual([])
  })
})

describe("run 生命周期", () => {
  test("target=build：缺工具链时先自举，再构建", async () => {
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const root = join(home, "shuangtian")
    mkdirSync(root, { recursive: true })
    writeFileSync(join(root, "st.pkg"), JSON.stringify({ name: "shuangtian" }))
    const { ctx, commands } = makeCtx(home, (cmd) =>
      cmd.includes("bootstrap") ? { stdout: "bootstrap ok" } : { stdout: "构建完成 [dev]" },
    )
    const result = await tools.run.execute({ action: "build", target: "gallery", framework: root }, ctx)
    expect(commands[0].cmd).toContain(BOOTSTRAP_SCRIPT)
    // `st` 用框架自带的绝对路径（工程可能不在框架目录下），构建发生在**工程目录**
    expect(commands[1].cmd).toContain("build gallery")
    expect(commands[1].cmd).toContain("--profile dev")
    expect(result.output).toContain("构建完成")
  })

  test("构建失败：把编译输出尾部原样透出（便于定位）", async () => {
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const root = makeFramework(home)
    const { ctx } = makeCtx(home, (cmd) =>
      cmd.includes("build") ? { code: 1, stderr: "error: 'foo' was not declared" } : {},
    )
    const result = await tools.run.execute({ action: "build", target: "gallery", framework: root }, ctx)
    expect(result.output).toContain("构建失败")
    expect(result.output).toContain("not declared")
  })

  test("交叉编译：--toolchain 透传给 st，产物目录与 .exe 后缀如实告知", async () => {
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const root = makeFramework(home)
    const commands: string[] = []
    const { ctx } = makeCtx(home, (cmd) => {
      commands.push(cmd)
      return { stdout: "构建完成 [release]" }
    })
    const result = await tools.run.execute(
      { action: "build", target: "gallery", profile: "release", toolchain: "mingw", framework: root },
      ctx,
    )
    // 命令行必须带上工具链（否则只是"普通构建"，用户以为交叉编译了）
    expect(commands.some((c) => c.includes("--toolchain=mingw"))).toBe(true)
    expect(result.output).toContain("交叉编译完成")
    expect(result.output).toContain("build/release-mingw/bin/gallery.exe")
  })

  test("交叉编译产物不能在本机启动：start 明确拒绝而非启动失败", async () => {
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const root = makeFramework(home)
    const { ctx } = makeCtx(home, () => ({ stdout: "构建完成 [release]" }))
    const result = await tools.run.execute(
      { action: "start", target: "gallery", toolchain: "mingw", framework: root },
      ctx,
    )
    expect(result.output).toContain("无法在本机启动")
    // 不能把工具链名渲染成对象（参数与内部引导变量曾同名遮蔽）
    expect(result.output).not.toContain("[object Object]")
  })

  test("action=init：在指定目录创建独立工程（并告知下一步）", async () => {
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const root = makeFramework(home)
    const { ctx, commands } = makeCtx(home, () => ({ stdout: "工程已创建: /tmp/app" }))
    const result = await tools.run.execute({ action: "init", project: join(home, "app"), name: "myapp", framework: root }, ctx)
    const init = commands.find((item) => item.cmd.includes("init"))
    expect(init).toBeDefined()
    expect(init!.cmd).toContain("--framework")
    expect(init!.cmd).toContain("myapp")
    expect(result.output).toContain("下一步")
  })

  test("独立工程：project 与 framework 是不同目录时，构建发生在工程目录", async () => {
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const root = makeFramework(home)
    const app = join(home, "app")
    mkdirSync(app, { recursive: true })
    writeFileSync(join(app, "st.pkg"), JSON.stringify({ name: "app", framework: { path: root } }))
    const { ctx, commands } = makeCtx(home, (cmd) =>
      cmd.includes("build") ? { stdout: "构建完成 [dev]" } : { stdout: "" },
    )
    const result = await tools.run.execute(
      { action: "build", target: "app", project: app, framework: root },
      ctx,
    )
    const build = commands.find((item) => item.cmd.includes("build app"))
    expect(build).toBeDefined()
    // workdir 必须是工程目录（否则 st 会去框架里找目标）
    expect(build!.workdir).toBe(app)
    expect(result.output).toContain("构建完成")
  })

  test("工程清单缺失：提示用 init 创建（而不是含糊失败）", async () => {
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const root = makeFramework(home)
    const { ctx } = makeCtx(home)
    const result = await tools.run.execute(
      { action: "build", target: "app", project: join(home, "missing"), framework: root },
      ctx,
    )
    expect(result.output).toContain("未找到工程清单")
    expect(result.output).toContain("action=init")
  })

  test("应用找不到：列全**按名搜索过的位置**（而非静默/含糊失败）", async () => {
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const { ctx } = makeCtx(home)
    const result = await tools.run.execute({ action: "build", framework: join(home, "nope") }, ctx)
    expect(result.output).toContain("未找到应用")
    // 搜索清单必须列出来（这是修好它的唯一线索）
    expect(result.output).toContain("按应用名找过")
  })

  // ——————————————————————————————————————————————————————————————
  // 纯二进制分发（无源码）：按需分发单个应用的 exe
  // ——————————————————————————————————————————————————————————————

  /** 造假一个“只有 exe、无源码”的分发目录（exe 不需要真能跑：本组只验定位与决策）。 */
  function makeBinaryOnly(home: string, app = "jianmu"): string {
    const dir = join(home, "bin")
    mkdirSync(dir, { recursive: true })
    writeFileSync(join(dir, IS_WIN ? `${app}.exe` : app), "#!/bin/sh\nexit 0\n")
    return dir
  }

  test("纯二进制分发：start **跳过构建**，直接用 GEBAI_HOME/bin 里的 exe", async () => {
    // 这是本次改造的核心：旧实现无条件走 `st build`，于是没有源码时
    // 连“把应用跑起来”都做不到（卡在“引导工具链失败”）。
    const server = await control()
    server.setHandler(() => ({ app: { name: "jianmu" }, backend: "headless", headless: true }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const binDir = makeBinaryOnly(home, "jianmu")

    const { ctx, commands } = makeCtx(home, (cmd) => {
      if (cmd.includes(LAUNCH_MARK)) {
        const controlDir = join(ctx.sessionWorkdir ?? ctx.workdir, ".shuangtian")
        mkdirSync(controlDir, { recursive: true })
        writeFileSync(
          join(controlDir, "jianmu-control.json"),
          JSON.stringify({ port: server.port, pid: 777, token: "" }),
        )
        return { stdout: "" }
      }
      return {}
    })

    const result = await tools.run.execute(
      { action: "start", target: "jianmu", framework: join(home, "no-such-source") },
      ctx,
    )
    // ① 不能有任何构建/引导命令
    expect(commands.some((c) => c.cmd.includes("bootstrap"))).toBe(false)
    expect(commands.some((c) => c.cmd.includes(" build "))).toBe(false)
    // ② 真的启动起来了，且指向那个分发的 exe
    expect(result.output).toContain("已启动 jianmu")
    expect(result.output).toContain("跳过构建")
    const launch = commands.find((item) => item.cmd.includes(LAUNCH_MARK))
    expect(launch?.cmd).toContain(binDir)
    expect((result.data as Record<string, unknown>).mode).toBe("binary")
  })

  test("纯二进制分发：build/test/lint 明确拒绝而非伪装成功", async () => {
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    makeBinaryOnly(home, "jianmu")
    const { ctx } = makeCtx(home, () => ({ stdout: "" }))
    // 四者一致：没有源码就没有 build / test / lint / init
    for (const action of ["build", "test", "lint"] as const) {
      const result = await tools.run.execute(
        { action, target: "jianmu", framework: join(home, "no-such-source") },
        ctx,
      )
      expect(result.output).toContain("纯二进制分发")
      expect(result.output).toContain("无法执行")
      // 必须指出“该用什么”（否则调用方只知道错，不知道怎么办）
      expect(result.output).toContain("action=start")
    }
  })

  test("源码构建目录优先于分发目录（源码树里跑 start 仍看得到新产物）", async () => {
    // 两种形态同时存在时必须**源码优先**：否则改完源码、构建完了，
    // start 却还去跑旧的 dist exe——那种“改了没生效”极难查。
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const root = makeFramework(home)
    mkdirSync(join(root, "build", "dev", "bin"), { recursive: true })
    writeFileSync(join(root, "build", "dev", "bin", IS_WIN ? "mdeditor.exe" : "mdeditor"), "#!/bin/sh\nexit 0\n")
    makeBinaryOnly(home, "mdeditor")   // 同时存在一个分发副本

    const server = await control()
    server.setHandler(() => ({ app: { name: "mdeditor" }, backend: "headless", headless: true }))
    const { ctx, commands } = makeCtx(home, (cmd) => {
      if (cmd.includes(LAUNCH_MARK)) {
        const controlDir = join(ctx.sessionWorkdir ?? ctx.workdir, ".shuangtian")
        mkdirSync(controlDir, { recursive: true })
        writeFileSync(
          join(controlDir, "mdeditor-control.json"),
          JSON.stringify({ port: server.port, pid: 777, token: "" }),
        )
        return { stdout: "" }
      }
      return { stdout: "构建完成 [dev]" }
    })

    const result = await tools.run.execute({ action: "start", target: "mdeditor", framework: root }, ctx)
    const launch = commands.find((item) => item.cmd.includes(LAUNCH_MARK))
    // 启动的必须是 **build/dev/bin** 里那份，不是分发的副本
    expect(launch?.cmd).toContain(join("build", "dev", "bin"))
    expect((result.data as Record<string, unknown>).mode).toBe("source")
  })

  test("shape：只探测不执行（不产生任何构建/启动命令）", async () => {
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    makeBinaryOnly(home, "jianmu")
    const { ctx, commands } = makeCtx(home, () => ({ stdout: "" }))
    const result = await tools.run.execute(
      { action: "shape", target: "jianmu", framework: join(home, "no-such-source") },
      ctx,
    )
    expect(commands.length).toBe(0)
    expect(result.output).toContain("binary")
    expect(result.output).toContain("不能构建")
    // 搜索顺序要如实列出（调用方靠它判断“该把 exe 放哪”）
    expect(result.output).toContain("搜索顺序")
  })

  // ——————————————————————————————————————————————————————————————
  // 应用外部资源（UI / 场景）：不内嵌的那部分
  // ——————————————————————————————————————————————————————————————

  test("分发形态：自动找到 exe 同目录的资源并传 --ui（相期/册府）", async () => {
    // 为何这条重要：图标/logo 用 `b::embed` 内嵌了，但 UI（main.xml/app.js）
    // 与三维场景是**故意外置**的（要能热重载）。分发形态下工具不能只靠
    // “工作目录 = exe 目录”让应用自己猜——xiangqi 的相对候选里根本没有 `ui` 这一档。
    const server = await control()
    server.setHandler(() => ({ app: { name: "xiangqi" }, backend: "headless", headless: true }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const binDir = makeBinaryOnly(home, "xiangqi")
    // 资源按推荐摆法放在 exe 旁边：<bin>/ui/main.xml
    mkdirSync(join(binDir, "ui"), { recursive: true })
    writeFileSync(join(binDir, "ui", "main.xml"), "<ui/>")

    const { ctx, commands } = makeCtx(home, (cmd) => {
      if (cmd.includes(LAUNCH_MARK)) {
        const controlDir = join(ctx.sessionWorkdir ?? ctx.workdir, ".shuangtian")
        mkdirSync(controlDir, { recursive: true })
        writeFileSync(join(controlDir, "xiangqi-control.json"), JSON.stringify({ port: server.port, pid: 777 }))
        return { stdout: "" }
      }
      return {}
    })

    await tools.run.execute(
      { action: "start", target: "xiangqi", framework: join(home, "no-such-source") },
      ctx,
    )
    const launch = commands.find((item) => item.cmd.includes(LAUNCH_MARK))
    expect(launch).toBeDefined()
    // 必须把 --ui 指向 exe 旁边的 ui 目录
    expect(launch!.cmd).toContain("--ui")
    expect(launch!.cmd).toContain(join(binDir, "ui"))
  })

  test("分发形态：建木场景目录用 --dir（场景与 exe 同目录）", async () => {
    const server = await control()
    server.setHandler(() => ({ app: { name: "jianmu" }, backend: "headless", headless: true }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const binDir = makeBinaryOnly(home, "jianmu")
    mkdirSync(join(binDir, "scenes"), { recursive: true })
    writeFileSync(join(binDir, "scenes", "01-product.js"), "scene;")

    const { ctx, commands } = makeCtx(home, (cmd) => {
      if (cmd.includes(LAUNCH_MARK)) {
        const controlDir = join(ctx.sessionWorkdir ?? ctx.workdir, ".shuangtian")
        mkdirSync(controlDir, { recursive: true })
        writeFileSync(join(controlDir, "jianmu-control.json"), JSON.stringify({ port: server.port, pid: 777 }))
        return { stdout: "" }
      }
      return {}
    })

    await tools.run.execute(
      { action: "start", target: "jianmu", framework: join(home, "no-such-source") },
      ctx,
    )
    const launch = commands.find((item) => item.cmd.includes(LAUNCH_MARK))
    expect(launch!.cmd).toContain("--dir")
    expect(launch!.cmd).toContain(join(binDir, "scenes"))
  })

  test("资源参数不覆盖用户显式写的同名 flag", async () => {
    const server = await control()
    server.setHandler(() => ({ app: { name: "xiangqi" }, backend: "headless", headless: true }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const binDir = makeBinaryOnly(home, "xiangqi")
    mkdirSync(join(binDir, "ui"), { recursive: true })
    writeFileSync(join(binDir, "ui", "main.xml"), "<ui/>")

    const { ctx, commands } = makeCtx(home, (cmd) => {
      if (cmd.includes(LAUNCH_MARK)) {
        const controlDir = join(ctx.sessionWorkdir ?? ctx.workdir, ".shuangtian")
        mkdirSync(controlDir, { recursive: true })
        writeFileSync(join(controlDir, "xiangqi-control.json"), JSON.stringify({ port: server.port, pid: 777 }))
        return { stdout: "" }
      }
      return {}
    })

    await tools.run.execute(
      {
        action: "start",
        target: "xiangqi",
        framework: join(home, "no-such-source"),
        args: "--ui /custom/ui",
      },
      ctx,
    )
    const launch = commands.find((item) => item.cmd.includes(LAUNCH_MARK))
    // 用户显式指定 → 用他的，不追加第二份 --ui（否则应用收到两个值，行为取决于解析）
    expect(launch!.cmd).toContain("/custom/ui")
    expect(launch!.cmd).not.toContain(join(binDir, "ui"))
  })

  test("action=start：脱离会话启动并等待控制端口，返回 port/pid/控制文件", async () => {
    const server = await control()
    server.setHandler(() => ({ app: { name: "mdeditor" }, backend: "headless", headless: true }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const root = makeFramework(home)
    mkdirSync(join(root, "build", "dev", "bin"), { recursive: true })
    writeFileSync(join(root, "build", "dev", "bin", IS_WIN ? "mdeditor.exe" : "mdeditor"), "#!/bin/sh\nexit 0\n")

    const { ctx, commands } = makeCtx(home, (cmd) => {
      if (cmd.includes(LAUNCH_MARK)) {
        // 模拟应用启动后写控制文件
        const controlDir = join(ctx.sessionWorkdir ?? ctx.workdir, ".shuangtian")
        mkdirSync(controlDir, { recursive: true })
        writeFileSync(join(controlDir, "mdeditor-control.json"), JSON.stringify({ port: server.port, pid: 777 }))
        return { stdout: "777" }
      }
      return { stdout: "构建完成 [dev]" }
    })
    const result = await tools.run.execute({ action: "start", target: "mdeditor", framework: root }, ctx)
    expect(result.output).toContain("已启动 mdeditor")
    expect(result.output).toContain(String(server.port))
    // 构建与启动耗时必须分开报（start 把两者捆在一起，冷缓存时构建才是大头）
    expect(result.output).toContain("构建")
    expect(result.output).toContain("启动")
    expect(typeof (result.data as Record<string, unknown>).build_ms).toBe("number")
    expect(typeof (result.data as Record<string, unknown>).startup_ms).toBe("number")
    // 提示里的 target 写法必须**真能连上**：纯端口/host:port 不带 token
    expect(result.output).toContain("-control.json")
    expect(result.data).toMatchObject({ ok: true, pid: 777, port: server.port })
    const launch = commands.find((item) => item.cmd.includes(LAUNCH_MARK))
    expect(launch?.cmd).toContain("--st-headless")
    expect(launch?.cmd).toContain("--st-control-file")
  })

  test("action=status：进程与通道状态一并汇报", async () => {
    const server = await control()
    server.setHandler(() => ({ ts: 1 }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const root = makeFramework(home)
    const { ctx } = makeCtx(home, () => ({ stdout: "0" }))
    const dir = join(ctx.sessionWorkdir ?? ctx.workdir, ".shuangtian")
    mkdirSync(dir, { recursive: true })
    writeFileSync(join(dir, "gallery-control.json"), JSON.stringify({ port: server.port, pid: 31337 }))
    const result = await tools.run.execute({ action: "status", target: "gallery", framework: root }, ctx)
    expect(result.output).toContain("存活")
    expect(result.output).toContain("响应正常")
  })

  test("action=start：陈旧控制文件不得被当成“本次启动的结果”（回归：误连旧实例）", async () => {
    // 真机踩到的坑：就绪轮询的判据曾是“文件存在 + 端口 > 0”，而**上一轮遗留的文件立即满足它**——
    // 刚起的进程还没写自己的端口，工具已经把旧实例的端口返回了。
    // 轻则握手失败，重则连到另一个实例并“成功”（后续 capture/tree 操作的全是它）。
    const server = await control()
    server.setHandler(() => ({ app: { name: "mdeditor" }, backend: "headless", headless: true }))
    const stale_port = await closedPort()
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const root = makeFramework(home)
    mkdirSync(join(root, "build", "dev", "bin"), { recursive: true })
    writeFileSync(join(root, "build", "dev", "bin", IS_WIN ? "mdeditor.exe" : "mdeditor"), "#!/bin/sh\nexit 0\n")

    const { ctx } = makeCtx(home, (cmd) => {
      if (cmd.includes(LAUNCH_MARK)) {
        // **延迟写入**：复现真实时序——进程启动到写控制文件之间有一段窗口，
        // 而轮询在这一窗口里看到的只能是上一轮遗留的文件（正是误连的根因）。
        // 同步写入会让这个用例失去鉴别力（旧实现也能“蒙对”）。
        setTimeout(() => {
          const controlDir = join(ctx.sessionWorkdir ?? ctx.workdir, ".shuangtian")
          mkdirSync(controlDir, { recursive: true })
          writeFileSync(
            join(controlDir, "mdeditor-control.json"),
            JSON.stringify({ port: server.port, pid: 777 }),
          )
        }, 600)
        return { stdout: "777" }
      }
      return { stdout: "构建完成 [dev]" }
    })
    // 预置一个陈旧文件（端口无人监听、pid 也不是本轮的）
    const dir = join(ctx.sessionWorkdir ?? ctx.workdir, ".shuangtian")
    mkdirSync(dir, { recursive: true })
    writeFileSync(
      join(dir, "mdeditor-control.json"),
      JSON.stringify({ port: stale_port, pid: 4242, token: "stale-token" }),
    )

    const result = await tools.run.execute({ action: "start", target: "mdeditor", framework: root }, ctx)
    expect(result.data).toMatchObject({ ok: true, pid: 777, port: server.port })
    expect(result.data).not.toMatchObject({ port: stale_port })
    expect(result.output).toContain("已启动 mdeditor")
  })

  test("action=start：已有存活实例时明确拒绝（不允许静默双实例）", async () => {
    // 静默起第二个实例的后果比“起不来”严重得多：两个进程抢同一个控制文件，
    // 后续每个工具调用都可能落到另一个实例上（截图/改属性看似成功却是另一个界面）。
    const server = await control()
    server.setHandler(() => ({ ok: true, ts: 1 }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const root = makeFramework(home)
    mkdirSync(join(root, "build", "dev", "bin"), { recursive: true })
    writeFileSync(join(root, "build", "dev", "bin", IS_WIN ? "mdeditor.exe" : "mdeditor"), "#!/bin/sh\nexit 0\n")
    const { ctx, commands } = makeCtx(home, () => ({ stdout: "构建完成 [dev]" }))
    const dir = join(ctx.sessionWorkdir ?? ctx.workdir, ".shuangtian")
    mkdirSync(dir, { recursive: true })
    writeFileSync(join(dir, "mdeditor-control.json"), JSON.stringify({ port: server.port, pid: 5150 }))

    const result = await tools.run.execute({ action: "start", target: "mdeditor", framework: root }, ctx)
    expect(result.output).toContain("已有一个存活的")
    expect(result.output).toContain("action=stop")
    expect(result.data).toMatchObject({ ok: false, already_running: true, port: server.port })
    // 关键：**没有真的去启动**（否则就又是双实例）
    expect(commands.some((item) => item.cmd.includes(LAUNCH_MARK))).toBe(false)
  })

  test("控制文件对应实例已不在：快速失败并给出可行动提示（而非传输错误）", async () => {
    const server = await control()
    server.setHandler(() => ({ ts: 1 }))
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    // 进程名查询返回空（进程不存在）→ 文件陈旧
    const { ctx } = makeCtx(home, () => ({ stdout: "" }))
    const dir = join(ctx.sessionWorkdir ?? ctx.workdir, ".shuangtian")
    mkdirSync(dir, { recursive: true })
    writeFileSync(
      join(dir, "mdeditor-control.json"),
      JSON.stringify({ port: server.port, pid: 999_999, token: "tk" }),
    )
    const result = await tools.tree.execute({}, ctx)
    expect(result.output).toContain("已不在运行")
    expect(result.output).toContain("start")
    // 不应把“连不上”抛成难以理解的传输错误
    expect(result.output).not.toContain("transport")
    expect(server.calls).toHaveLength(0)
  })

  test("action=test：san 开关与退出码透传", async () => {
    const home = mkdtempSync(join(tmpdir(), "st-tools-"))
    const root = makeFramework(home)
    const { ctx, commands } = makeCtx(home, () => ({ code: 0, stdout: "7 passed, 0 failed" }))
    const result = await tools.run.execute({ action: "test", san: true, framework: root }, ctx)
    expect(commands.some((item) => item.cmd.includes("test") && item.cmd.includes("--san"))).toBe(
      true,
    )
    expect(result.output).toContain("7 passed")
  })
})

describe("框架与提示词装配", () => {
  test("编排类工具都有 outputSchema（否则 tool_schemas 查不到 data 结构，模型只能试错）", () => {
    // 已覆盖的高频工具：这些是模型写解析分支/循环时必读 data 的
    const covered = [
      "run",
      "find",
      "tree",
      "visual",
      "get",
      "set",
      "invoke",
      "click",
      "wait",
      "wait_event",
      "batch",
      "theme",
    ] as const
    for (const name of covered) {
      expect(tools[name].outputSchema).toBeDefined()
      expect(tools[name].outputSchema).toMatchObject({ type: "object" })
    }
    // 判据字段必须在 schema 里（不在就看到不完整的数据形状）
    const batchFields = Object.keys((tools.batch.outputSchema as { properties: object }).properties)
    for (const field of ["ok", "total", "executed", "failed", "not_sent", "first_failure", "steps"]) {
      expect(batchFields).toContain(field)
    }
    const findFields = Object.keys((tools.find.outputSchema as { properties: object }).properties)
    for (const field of ["count", "total", "offset", "has_more", "matches"]) expect(findFields).toContain(field)
    // 两种形态的工具（tree/visual）必须把 compact 那套字段也列上
    const treeFields = Object.keys((tools.tree.outputSchema as { properties: object }).properties)
    for (const field of ["tree", "text", "chars", "node_count"]) expect(treeFields).toContain(field)
    // 静默失败判据必须在：set.rejected / invoke.handled / wait.satisfied
    expect(Object.keys((tools.set.outputSchema as { properties: object }).properties)).toContain("rejected")
    expect(Object.keys((tools.invoke.outputSchema as { properties: object }).properties)).toContain("handled")
    expect(Object.keys((tools.wait.outputSchema as { properties: object }).properties)).toContain("satisfied")
  })

  test("def 导出完整且工具命名与 def 一致", async () => {
    const mod = await import("./shuangtian")
    expect(mod.def.name).toBe("shuangtian")
    expect(mod.def.systemPrompt.length).toBeGreaterThan(200)
    expect(Object.keys(mod.def.tools ?? {}).sort()).toEqual(Object.keys(tools).sort())
    expect(mod.def.preload).toBe(false)
    expect(mod.def.description).toContain("无头")
    // 环境变量声明必须带前缀（前端面板白名单口径）
    for (const item of mod.def.envVars ?? []) {
      expect(item.name.startsWith("SHUANGTIAN")).toBe(true)
      expect(item.description.length).toBeGreaterThan(5)
    }
  })

  test("系统提示词写明关键约定（无头/逻辑坐标/截图核验/收尾）", async () => {
    const mod = await import("./shuangtian")
    const prompt = mod.def.systemPrompt
    expect(prompt).toContain("无头")
    expect(prompt).toContain("逻辑像素")
    expect(prompt).toContain("capture")
    expect(prompt).toContain("stop")
      expect(prompt).toContain("st-control/1")
  // 视觉断言原语已进提示词（"改代码→看图→断言"闭环）
  expect(prompt).toContain("capture_hash")
  expect(prompt).toContain("visual_diff")
})

  test("系统提示词写清控制通道只许子Agent 连接（禁止手揉 TCP）", async () => {
    const mod = await import("./shuangtian")
    const prompt = mod.def.systemPrompt
    // 协议里那句固定文本必须被提示词引用：它是模型在手拼帧撞墙时唯一能看到的指路。
    expect(prompt).toContain("kAgentOnlyNotice")
    expect(prompt).toContain("仅霜天子Agent 可连接本控制通道")
    // “见到就停下”与替代手段（工具 / 专用库）必须同时给出——只喊“别手搓”而
    // 不给替代手段，模型会读成“这条路被封了”而放弃任务。
    expect(prompt).toContain("st_client_lib.py")
  })

  test("系统提示词含观感类改动的入口（手册必被引用，而非内联复述）", async () => {
    const mod = await import("./shuangtian")
    const prompt = mod.def.systemPrompt
    // 完整的观感方法论在外置文档里；提示词只做"何时用、去看哪一份"的索引。
    // 少了这条指引，新会话就无从知道手册存在（实测：手册写好后提示词里 0 次提及）。
    expect(prompt).toContain("shuangtian/docs/perceptual_changes.md")
    // 开工前清单里也要有（否则它只是"某处提了一句"）
    expect(prompt).toContain("观感")
    // 七条硬约束里最容易被忽略的三条：正交量、统计量、默认值抽取
    expect(prompt).toContain("正交量")
    expect(prompt).toContain("统计量")
    expect(prompt).toContain("总墨量之比")
    // 反向守卫：不得把文档内容整段复述回提示词（两处同义内容必然漂移）
    expect(prompt).not.toContain("十节：")
  })

  test("系统提示词含框架协同自进化机制（发现框架问题→当场修/写 BACKLOG）", async () => {
    const mod = await import("./shuangtian")
    const prompt = mod.def.systemPrompt
    // 协同的“写入”端：开头读积压、收尾写积压
    expect(prompt).toContain("shuangtian/docs/BACKLOG.md")
    expect(prompt).toContain("发现框架问题时")
    // 三类判定（应用写错 / 框架设计如此 / 框架缺陷）是行为分岔的根，不能省
    expect(prompt).toContain("框架缺陷")
    expect(prompt).toContain("用法错")
    // 写积压的格式要求：现象 + 实测数据 + 方向
    expect(prompt).toContain("实测数据")
    // 改框架时的硬约束不能软：禁令扫描、设计同步、回退验证
    expect(prompt).toContain("CONVENTIONS.md")
    expect(prompt).toContain("DESIGN.md")
    expect(prompt).toContain("回退")
  })

  test("系统提示词含五类高危动作与逆向验证纪律", async () => {
    const mod = await import("./shuangtian")
    const prompt = mod.def.systemPrompt
    // 五类“一写成就会错”的缺陷（同一根因反复变形的五次实录）——
    // 它们全在“文本/属性面正常、只有用户能发现”那一类，是最贵的返工来源。
    // 这五条的标题词必须都在（改成同义词可以，但不能整节被删）。
    expect(prompt).toContain("禁用判据读了本帧尚未赋值的指针")
    expect(prompt).toContain("构建期读实例的当前值")
    expect(prompt).toContain("set_text")
    expect(prompt).toContain("显示行号当内容身份")
    expect(prompt).toContain("滚动/定位在排布前算")
    // 交互层的两条（事件回调里改 State / 悬停改变命中区）——
    // 它们是“属性面全对、只有用户能发现”那一类里最贵的：崩溃与闪烁。
    expect(prompt).toContain("事件回调里改 State")
    expect(prompt).toContain("retire_subtree")
    expect(prompt).toContain("悬停才显示")
    expect(prompt).toContain("不冒泡")
    // 逆向验证：“测试通过不等于测试有效”——没做这一步等于没测
    expect(prompt).toContain("逆向验证")
    expect(prompt).toContain("不等于测试有效")
    // 属性面 vs 像素两类缺陷的分工（形态错只能靠截图）
    expect(prompt).toContain("属性面")
    expect(prompt).toContain("形态错")
    // DSL 踩坑：custom_container 与 BoxProps 的两条高频错（后者带具体报错文案，好记）
    expect(prompt).toContain("custom_container")
    expect(prompt).toContain("BoxProps")
    expect(prompt).toContain("has no member named")   // 典型报错，定位时靠它
  })

  test("系统提示词写明：框架缺能力要补齐，不在应用层绕路", async () => {
    const mod = await import("./shuangtian")
    const prompt = mod.def.systemPrompt
    // 这是“框架会随使用变好”还是“越来越坑”的分水岭，必须显式写在提示词里。
    expect(prompt).toContain("框架缺能力")
    expect(prompt).toContain("当场补齐")
    // 反面：绕路的三张脸（改信息结构 / 位置碰运气 / 换三种写法）
    expect(prompt).toContain("改变信息结构")
    expect(prompt).toContain("换三种写法")
    // “能力有但没暴露给 DSL” 也算同一个坑（否则会以“框架有啊”为由继续绕）
    expect(prompt).toContain("没暴露")
    // 补齐流程不能只写“改框架”：必须有用例 + 逆向验证 + 回去改绕路代码
    expect(prompt).toContain("默认值不变")
    expect(prompt).toContain("绕路代码")
    // 唯一的例外（用户明确说不要动框架）也要写清，否则会变成不补的借词
    expect(prompt).toContain("先不要动框架")
  })

  test("依赖 code 子代理：装霜天就自动带上“读/改源码”的能力", async () => {
    const mod = await import("./shuangtian")
    // 为何这是硬约束而不是“顺手带上”：
    // 用霜天写应用的**主循环**就是“读现有实现 → 改代码 → 构建 → 截图核验”
    //（§2 工作循环与 §6.5「框架缺能力就补齐」都要求动手改源码）。
    // 没有 code 的读/改文件能力，这个循环走不下去：只能看见症状、改不了原因。
    expect(mod.def.dependencies).toContain("code")
    // 描述里要写明，否则调用方看不到这个能力已在内（会重复装载或绕路）
    expect(mod.def.description).toContain("code_")
  })

  test("README/客户端导出面可用（协议常量与错误类型）", async () => {
    const client = await import("./shuangtian_client")
    expect(typeof client.resolve_target).toBe("function")
    expect(typeof client.request).toBe("function")
    expect(client.ControlError.prototype).toBeInstanceOf(Error)
    // 工具文件中不应出现硬编码端口（端口一律来自控制文件或参数）
    const source = readFileSync(new URL("./shuangtian_tools.ts", import.meta.url), "utf8")
    expect(source).not.toMatch(/127\.0\.0\.1:9\d{3}/)
  })
})
