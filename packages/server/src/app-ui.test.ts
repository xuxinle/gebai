import { describe, expect, test } from "bun:test"
import { mkdtempSync, writeFileSync, rmSync, utimesSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import { createApp, SERVICE_USER, type AppDeps } from "./app"
import type { ServerConfig } from "./core/base/config"

/** 最小 deps：UI 路由只依赖 config 与 auth.defaultUser（auth=none），其余字段运行时不触碰。 */
function makeDeps(overrides: Partial<ServerConfig> = {}): AppDeps {
  const config = {
    auth: "local",
    binaryMode: false,
    devReload: false,
    uiStyle: "matrix",
    ...overrides,
  } as unknown as ServerConfig
  return { config, auth: { defaultUser: () => SERVICE_USER } } as unknown as AppDeps
}

describe("Web UI 路由（dev-reload 首轮构建窗口期）", () => {
  test("index.html 暂缺时返回 503 占位页而非抛异常崩溃（窗口期）", async () => {
    // clean-dist 清空 dist 后、vite 尚未重建完成的真实状态：目录在、index.html 不在
    const dist = mkdtempSync(join(tmpdir(), "gebai-dist-empty-"))
    try {
      const app = createApp(makeDeps({ webDist: dist, devReload: true }))
      const res = await app.request("/")
      expect(res.status).toBe(503)
      const html = await res.text()
      expect(html).toContain("前端构建中")
      expect(html).toContain("__gebai_hot") // 复用热刷新通道，构建完成自动刷新
      expect(res.headers.get("cache-control")).toBe("no-store") // 入口 HTML 一律 no-store：移动端/中间缓存不得存住旧 HTML
    } finally {
      rmSync(dist, { recursive: true, force: true })
    }
  })

  test("dev-reload 下 dist 目录整体缺失时 UI 路由仍注册并返回占位页", async () => {
    const dist = mkdtempSync(join(tmpdir(), "gebai-dist-"))
    rmSync(dist, { recursive: true, force: true }) // 确保目录不存在
    const app = createApp(makeDeps({ webDist: dist, devReload: true }))
    const res = await app.request("/")
    expect(res.status).toBe(503)
    expect(await res.text()).toContain("前端构建中")
  })

  test("index.html 就绪后正常返回并注入 UI 风格", async () => {
    const dist = mkdtempSync(join(tmpdir(), "gebai-dist-ok-"))
    try {
      writeFileSync(join(dist, "index.html"), "<!doctype html><html><head></head><body>ok</body></html>")
      const app = createApp(makeDeps({ webDist: dist }))
      const res = await app.request("/")
      expect(res.status).toBe(200)
      const html = await res.text()
        expect(html).toContain('__GEBAI_UI_STYLE__="matrix"')
      expect(html).toContain("ok")
    } finally {
      rmSync(dist, { recursive: true, force: true })
    }
  })

  test("UI 风格白名单：内置主题直通、非法值回落默认 acrylic", async () => {
    const dist = mkdtempSync(join(tmpdir(), "gebai-dist-style-"))
    try {
      writeFileSync(join(dist, "index.html"), "<!doctype html><html><head></head><body>ok</body></html>")
      const pass = createApp(makeDeps({ webDist: dist, uiStyle: "aether" }))
      const passHtml = await (await pass.request("/")).text()
      expect(passHtml).toContain('__GEBAI_UI_STYLE__="aether"')
      // 白名单须覆盖前端主题表（theme-core.ts 的 BUILTIN_THEMES）：前端可选主题经环境变量设置应原样生效
      const qinhan = createApp(makeDeps({ webDist: dist, uiStyle: "qinhan" }))
      const qinhanHtml = await (await qinhan.request("/")).text()
      expect(qinhanHtml).toContain('__GEBAI_UI_STYLE__="qinhan"')
      // 非法形态（大写/含路径分隔符等）回落默认：可枚举名单之外的合法 id 属二开主题，见下个用例
      const fallback = createApp(makeDeps({ webDist: dist, uiStyle: "Neon/Blue" }))
      const fallbackHtml = await (await fallback.request("/")).text()
      expect(fallbackHtml).toContain('__GEBAI_UI_STYLE__="acrylic"')
    } finally {
      rmSync(dist, { recursive: true, force: true })
    }
  })

  /**
   * 二开域主题（`custom/web/themes/<id>.css` + `gebai.config.js` 声明）预先不可枚举，
   * 故服务端按 **id 形态** 放行：合法 token 直通（前端未注册就自行回落 acrylic），
   * 带路径分隔符/引号/大写的一律回落默认——这个值会被写进入口 HTML 与主题 CSS 路径。
   */
  test("UI 风格接受二开主题 id（形态合法即直通），路径分隔符/注入形态一律回落", async () => {
    const dist = mkdtempSync(join(tmpdir(), "gebai-dist-custom-style-"))
    try {
      writeFileSync(join(dist, "index.html"), "<!doctype html><html><head></head><body>ok</body></html>")
      const styleOf = async (uiStyle: string): Promise<string> => {
        const html = await (await createApp(makeDeps({ webDist: dist, uiStyle })).request("/")).text()
        return /__GEBAI_UI_STYLE__="([^"]*)"/.exec(html)?.[1] ?? ""
      }
      // 二开主题 id：形态合法即原样注入（是否真的存在由前端主题表判定）
      expect(await styleOf("byd-ai")).toBe("byd-ai")
      expect(await styleOf("my-theme2")).toBe("my-theme2")
      // 注入面：路径穿越、引号、`</script>`、大写、超长都回落 acrylic
      for (const bad of ["../etc/passwd", "a/b", 'x" onload="', "</script>", "Bad", "a".repeat(33), ""]) {
        expect(await styleOf(bad), `${bad} 应回落 acrylic`).toBe("acrylic")
      }
    } finally {
      rmSync(dist, { recursive: true, force: true })
    }
  })

  test("非 dev-reload 且 dist 缺失时 UI 路由不注册（404）", async () => {
    const dist = mkdtempSync(join(tmpdir(), "gebai-dist-"))
    rmSync(dist, { recursive: true, force: true })
    const app = createApp(makeDeps({ webDist: dist }))
    const res = await app.request("/")
    expect(res.status).toBe(404)
  })

  test("dev-reload 下每次请求重读 index.html（vite 重建后新 hash 资源生效）", async () => {
    const dist = mkdtempSync(join(tmpdir(), "gebai-dist-reload-"))
    try {
      writeFileSync(join(dist, "index.html"), '<!doctype html><html><head></head><body><script src="/assets/index-AAA.css"></script></body></html>')
      const app = createApp(makeDeps({ webDist: dist, devReload: true }))
      const first = await app.request("/")
      expect(await first.text()).toContain("index-AAA.css")
      // 模拟 vite build --watch 重建：index.html 更新为引用新 hash 资源
      writeFileSync(join(dist, "index.html"), '<!doctype html><html><head></head><body><script src="/assets/index-BBB.css"></script></body></html>')
      const second = await app.request("/")
      const secondHtml = await second.text()
      expect(secondHtml).toContain("index-BBB.css")
      expect(secondHtml).not.toContain("index-AAA.css")
    } finally {
      rmSync(dist, { recursive: true, force: true })
    }
  })

  test("非 dev-reload 模式：index.html 变更后按 mtime 失效（不再返回引用已删资源的旧 HTML）", async () => {
    // 早前行为是「启动后首次读取并永久缓存」。它必须改：入口 HTML 引用的是**内容 hash 命名**的
    // /assets/*，前端重建后旧 hash 资源已被 clean-dist 删除——继续返回旧 HTML 会让页面样式与脚本
    // 全 404（实报现象：手机普通模式打开异常、无痕模式正常，即旧 HTML 被缓存住了）。
    const dist = mkdtempSync(join(tmpdir(), "gebai-dist-cache-"))
    try {
      const page = join(dist, "index.html")
      writeFileSync(page, '<!doctype html><html><head></head><body><script src="/assets/index-AAA.css"></script></body></html>')
      const app = createApp(makeDeps({ webDist: dist }))
      expect(await (await app.request("/")).text()).toContain("index-AAA.css")
      // 重建：内容与 mtime 都变（mtime 显式推后——同一毫秒内的两次写入不该被判为「已变」）
      writeFileSync(page, '<!doctype html><html><head></head><body><script src="/assets/index-BBB.css"></script></body></html>')
      const t = new Date(Date.now() + 3_000)
      utimesSync(page, t, t)
      const second = await app.request("/")
      const secondHtml = await second.text()
      expect(secondHtml).toContain("index-BBB.css")
      expect(secondHtml).not.toContain("index-AAA.css")
      // 缓存仍在（不是每请求重读）：文件未再变时命中缓存，返回同一份注入结果
      expect(await (await app.request("/")).text()).toBe(secondHtml)
    } finally {
      rmSync(dist, { recursive: true, force: true })
    }
  })
})

describe("Web UI 服务重启自动刷新（bootId 轮询注入）", () => {
  test("本地模式：注入 bootId 比对脚本（按页面相对解析，子路径代理下同样生效）", async () => {
    const dist = mkdtempSync(join(tmpdir(), "gebai-dist-boot-"))
    try {
      writeFileSync(join(dist, "index.html"), "<!doctype html><html><head></head><body>ok</body></html>")
      const html = await (await createApp(makeDeps({ webDist: dist })).request("/")).text()
      expect(html).toContain('new URL("api/health",location.href)')
      expect(html).toContain("location.reload()")
      expect(html).toContain("setInterval")
    } finally {
      rmSync(dist, { recursive: true, force: true })
    }
  })

  test("服务模式：不注入该脚本（多用户部署不被服务重启打扰），UI 风格注入不受影响", async () => {
    const dist = mkdtempSync(join(tmpdir(), "gebai-dist-boot-server-"))
    try {
      writeFileSync(join(dist, "index.html"), "<!doctype html><html><head></head><body>ok</body></html>")
      const html = await (await createApp(makeDeps({ webDist: dist, auth: "server" })).request("/")).text()
      expect(html).not.toContain("api/health")
      expect(html).toContain("__GEBAI_UI_STYLE__")
    } finally {
      rmSync(dist, { recursive: true, force: true })
    }
  })

  test("dev-reload 热刷新通道同样按页面相对解析（子路径代理下同样生效）", async () => {
    const dist = mkdtempSync(join(tmpdir(), "gebai-dist-hot-"))
    try {
      writeFileSync(join(dist, "index.html"), "<!doctype html><html><head></head><body>ok</body></html>")
      const html = await (await createApp(makeDeps({ webDist: dist, devReload: true })).request("/")).text()
      expect(html).toContain('new URL("__gebai_hot",location.href)')
      expect(html).not.toContain('location.host+"/__gebai_hot"')
    } finally {
      rmSync(dist, { recursive: true, force: true })
    }
  })

  test("/api/health 返回进程启动标识 boot（同一进程内稳定，重启后变化）", async () => {
    const app = createApp(makeDeps())
    const res = await app.request("/api/health")
    expect(res.status).toBe(200)
    const body = (await res.json()) as { ok: boolean; boot?: string }
    expect(body.ok).toBe(true)
    expect(typeof body.boot).toBe("string")
    expect((body.boot ?? "").length).toBeGreaterThan(10)
    const again = (await (await app.request("/api/health")).json()) as { boot?: string }
    expect(again.boot).toBe(body.boot)
  })

  describe("简略模式全局默认注入（GEBAI_UI_COMPACT）", () => {
    test("true 时注入 window.__GEBAI_UI_COMPACT__=true（/ 与 /files 都注入）", async () => {
      const dist = mkdtempSync(join(tmpdir(), "gebai-dist-compact-on-"))
      try {
        writeFileSync(join(dist, "index.html"), "<!doctype html><html><head></head><body>ok</body></html>")
        writeFileSync(join(dist, "files.html"), "<!doctype html><html><head><title>文件工作台 · 歌白</title></head><body>f</body></html>")
        const app = createApp(makeDeps({ webDist: dist, uiCompact: true }))
        expect(await (await app.request("/")).text()).toContain("window.__GEBAI_UI_COMPACT__=true")
        expect(await (await app.request("/files")).text()).toContain("window.__GEBAI_UI_COMPACT__=true")
      } finally {
        rmSync(dist, { recursive: true, force: true })
      }
    })

    test("未开启（默认）时不注入（前端内置默认关闭）", async () => {
      const dist = mkdtempSync(join(tmpdir(), "gebai-dist-compact-off-"))
      try {
        writeFileSync(join(dist, "index.html"), "<!doctype html><html><head></head><body>ok</body></html>")
        const app = createApp(makeDeps({ webDist: dist }))
        expect(await (await app.request("/")).text()).not.toContain("__GEBAI_UI_COMPACT__")
      } finally {
        rmSync(dist, { recursive: true, force: true })
      }
    })
  })
})
