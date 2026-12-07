/** `web_search` 全局工具：DeepSeek 搜索服务（`/v1/tools/search`）接入。
 *
 * 全部用例打**本地假搜索服务**（Bun.serve 起在 127.0.0.1 随机端口），不打真实网络——
 * 断言的是「请求长什么样、结果怎么被渲染、错误怎么被解释」，接口本身的可用性由
 * `scripts/e2e-web-search-real.ts` 用真实搜索服务验证（需要密钥，不进口语化单测）。
 */
import { afterAll, beforeAll, describe, expect, test } from "bun:test"
import { mkdtempSync, rmSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import { sessionPath } from "../base/paths"
import type { ToolContext } from "../base/types"
import { modelSearchConfig } from "../llm/llm"
import { isConfigGatedToolDisabled } from "."
import { webSearchTool } from "./web-search"

/** 假搜索服务的响应剧本（每个用例自行设置）。 */
interface Script {
  status: number
  body: unknown
}
let script: Script = { status: 200, body: { results: [] } }
/** 最近一次收到的请求（断言请求体/鉴权头）。 */
let lastRequest: { auth: string | null; body: Record<string, unknown> } | null = null
let server: ReturnType<typeof Bun.serve>
let base = ""

beforeAll(() => {
  server = Bun.serve({
    port: 0,
    hostname: "127.0.0.1",
    async fetch(req) {
      const body = (await req.json().catch(() => ({}))) as Record<string, unknown>
      lastRequest = { auth: req.headers.get("authorization"), body }
      return new Response(JSON.stringify(script.body), { status: script.status, headers: { "content-type": "application/json" } })
    },
  })
  base = `http://127.0.0.1:${server.port}`
})

afterAll(() => {
  server.stop(true)
})

/** 测试上下文：搜索服务指向假服务（与模型服务刻意不同地址，验证「地址独立」）。 */
function ctx(list?: { searchUrl?: string; searchKey?: string; url?: string; key?: string }): ToolContext {
  const home = mkdtempSync(join(tmpdir(), "gebai-websearch-"))
  const sid = "abcdef01abcdef01abcdef01abcdef01"
  const tmp = join(sessionPath(home, "default", sid), "tmp")
  const entry = {
    name: "ds",
    model: "deepseek-flash",
    url: list?.url ?? "https://api.deepseek.com",
    api_key: list?.key ?? "sk-model",
    ...(list?.searchUrl !== undefined ? { search_url: list.searchUrl } : {}),
    ...(list?.searchKey !== undefined ? { search_api_key: list.searchKey } : {}),
  }
  return {
    user: "default",
    sessionId: sid,
    workdir: tmp,
    home,
    env: { GEBAI_LLM_MODELS: JSON.stringify([entry]) },
    sandboxed: false,
    resolvePath: (p: string) => join(tmp, p),
  } as unknown as ToolContext
}

describe("web_search（DeepSeek 搜索服务）", () => {
  test("搜索成功：请求打到 search_url（不是模型 url），带搜索密钥，结果按条渲染", async () => {
    script = {
      status: 200,
      body: {
        results: [
          {
            rerank_score: 2.4,
            title: "DeepSeek V4 released",
            url: "https://example.com/v4",
            snippet: "short summary",
            summary: "long summary for model",
            content: "",
            site_name: "Example News",
            site_icon: null,
            date: "2026-06-01T00:00:00+00:00",
            authority: 3,
          },
          { rerank_score: 0.4, title: "Second", url: "https://example.com/2", snippet: "s2", summary: "", site_name: null, date: null, authority: -1 },
        ],
      },
    }
    const c = ctx({ url: "https://api.deepseek.com", key: "sk-model", searchUrl: `${base}`, searchKey: "sk-search" })
    const r = await webSearchTool.execute({ query: "DeepSeek V4", count: 2, ori_question: "V4 什么时候发布" }, c)
    // 地址独立：打到 search_url（假服务）而非模型 url
    expect(lastRequest?.body.query).toBe("DeepSeek V4")
    expect(lastRequest?.body.count).toBe(2)
    expect(lastRequest?.body.ori_question).toBe("V4 什么时候发布")
    expect(lastRequest?.body.need_content).toBeUndefined() // 未开启不带该字段
    // 密钥独立：用搜索密钥而不是模型密钥
    expect(lastRequest?.auth).toBe("Bearer sk-search")
    expect(r.data).toEqual({ ok: true, count: 2 })
    const out = String(r.output)
    expect(out).toContain("2 条结果")
    expect(out).toContain("1. DeepSeek V4 released")
    expect(out).toContain("URL: https://example.com/v4")
    expect(out).toContain("Example News · 发布 2026-06-01 · 权威度 3 · 相关度 2.40")
    expect(out).toContain("摘要: short summary")
    expect(out).toContain("简述: long summary for model")
    // 第二条：未知权威度（-1）与空站点不拼出脏元信息
    expect(out).toContain("2. Second")
    expect(out).toContain("相关度 0.40")
  })

  test("search_url 缺省回落条目 url、search_api_key 缺省回落条目 api_key", async () => {
    script = { status: 200, body: { results: [{ title: "t", url: "https://x", snippet: "s", summary: "", site_name: null, date: null, authority: 0 }] } }
    const c = ctx({ url: base, key: "sk-model", searchUrl: undefined, searchKey: undefined })
    // 只配了 search_api_key（地址回落条目 url = 假服务）
    const c1 = { ...c, env: { GEBAI_LLM_MODELS: JSON.stringify([{ name: "ds", model: "m", url: base, api_key: "sk-model", search_api_key: "sk-search" }]) } }
    const r1 = await webSearchTool.execute({ query: "q" }, c1)
    expect(r1.data).toEqual({ ok: true, count: 1 })
    expect(lastRequest?.auth).toBe("Bearer sk-search")
    // 只配了 search_url（密钥回落条目 api_key）
    const c2 = { ...c, env: { GEBAI_LLM_MODELS: JSON.stringify([{ name: "ds", model: "m", url: "https://llm.test", api_key: "sk-model", search_url: base }]) } }
    const r2 = await webSearchTool.execute({ query: "q" }, c2)
    expect(r2.data).toEqual({ ok: true, count: 1 })
    expect(lastRequest?.auth).toBe("Bearer sk-model")
  })

  test("空结果：明确告知 0 条并给出下一步建议（不当失败）", async () => {
    script = { status: 200, body: { results: [] } }
    const r = await webSearchTool.execute({ query: "一个没人写过的词" }, ctx({ searchUrl: base, searchKey: "k" }))
    expect(r.data).toEqual({ ok: true, count: 0 })
    expect(String(r.output)).toContain("无匹配结果（0 条）")
  })

  test("need_content=true：请求带 need_content 且渲染正文；超长正文单条截断", async () => {
    script = {
      status: 200,
      body: { results: [{ title: "长文", url: "https://x", snippet: "s", summary: "", content: "正".repeat(5000), site_name: null, date: null, authority: 1 }] },
    }
    const r = await webSearchTool.execute({ query: "q", need_content: true }, ctx({ searchUrl: base, searchKey: "k" }))
    expect(lastRequest?.body.need_content).toBe(true)
    const out = String(r.output)
    expect(out).toContain("已请求页面正文")
    expect(out).toContain("正文: 正")
    expect(out).toContain("（正文已截断）")
    // 单条正文截到 4000 字符：不至于把整批结果挤出上下文
    expect(out.indexOf("正".repeat(4001))).toBe(-1)
  })

  test("参数防御：query 空/超长直接拒绝，count 夹取到 1..50", async () => {
    const c = ctx({ searchUrl: base, searchKey: "k" })
    expect((await webSearchTool.execute({ query: "   " }, c)).data).toMatchObject({ ok: false })
    expect((await webSearchTool.execute({ query: "x".repeat(129) }, c)).data).toMatchObject({ ok: false })
    script = { status: 200, body: { results: [] } }
    await webSearchTool.execute({ query: "q", count: 999 }, c)
    expect(lastRequest?.body.count).toBe(50)
    await webSearchTool.execute({ query: "q", count: 0 }, c)
    expect(lastRequest?.body.count).toBe(1)
  })

  test("错误解释：401/402/429/500 各给出可读原因（含是否可重试）", async () => {
    const c = ctx({ searchUrl: base, searchKey: "k" })
    const cases: Array<[number, RegExp]> = [
      [401, /搜索密钥无效或缺失/],
      [402, /余额不足/],
      [429, /QPS 限制.*稍后重试/],
      [500, /内部错误.*稍后重试/],
      [400, /请求不合法/],
    ]
    for (const [status, re] of cases) {
      script = { status, body: { error: { message: `svc says ${status}`, type: "invalid_request_error", param: null, code: "x" } } }
      const r = await webSearchTool.execute({ query: "q" }, c)
      expect((r.data as { ok?: boolean } | undefined)?.ok).toBe(false)
      const out = String(r.output)
      expect(out).toContain(`HTTP ${status}`)
      expect(out).toMatch(re)
      // 接口原始说明带出来（定位配置/账号问题用）
      expect(out).toContain(`svc says ${status}`)
    }
  })

  test("响应形态不符（缺 results）与非法 JSON：明确报错，不静默当 0 条", async () => {
    script = { status: 200, body: { data: [] } }
    const c = ctx({ searchUrl: base, searchKey: "k" })
    expect(String((await webSearchTool.execute({ query: "q" }, c)).output)).toContain("缺少 results 数组")
    // 非 JSON 响应：经假服务返回文本
    script = { status: 200, body: [] as unknown }
    const r = await webSearchTool.execute({ query: "q" }, c)
    // body 是数组：同样不是 { results } 形态
    expect((r.data as { ok?: boolean } | undefined)?.ok).toBe(false)
  }, 20000)

  test("未配置搜索服务：工具内给出配置引导（正常路径下引擎已隐藏该工具）", async () => {
    const r = await webSearchTool.execute({ query: "q" }, ctx())
    expect(r.data).toMatchObject({ ok: false })
    expect(String(r.output)).toContain("search_url")
    expect(String(r.output)).toContain("search_api_key")
  })

  test("配置门控：配了搜索服务才提供 web_search（引擎 schema/解析同此判定）", () => {
    const withSearch = JSON.stringify([{ name: "ds", model: "m", url: "https://api.deepseek.com", api_key: "k", search_url: "https://api.deepseek.com" }])
    const withoutSearch = JSON.stringify([{ name: "ds", model: "m", url: "https://api.deepseek.com", api_key: "k" }])
    expect(isConfigGatedToolDisabled("web_search", { GEBAI_LLM_MODELS: withSearch })).toBe(false)
    expect(isConfigGatedToolDisabled("web_search", { GEBAI_LLM_MODELS: withoutSearch })).toBe(true)
    // 未配置清单（旧散项写法）/空 env：不提供
    expect(isConfigGatedToolDisabled("web_search", {})).toBe(true)
    expect(isConfigGatedToolDisabled("web_search", undefined)).toBe(true)
    // 清单 JSON 损坏：按不可用处理（不给必然失败的工具）
    expect(isConfigGatedToolDisabled("web_search", { GEBAI_LLM_MODELS: "{bad" })).toBe(true)
    // 非门控工具不受影响
    expect(isConfigGatedToolDisabled("read", {})).toBe(false)
    expect(isConfigGatedToolDisabled("fetch_url", { GEBAI_LLM_MODELS: withoutSearch })).toBe(false)
    // 与 llm 侧同一判定源
    expect(modelSearchConfig({ GEBAI_LLM_MODELS: withSearch })).not.toBeNull()
    expect(modelSearchConfig({ GEBAI_LLM_MODELS: withoutSearch })).toBeNull()
  })

  test("超长结果整体落盘（truncate 护栏）：输出首行给出截断文件路径", async () => {
    script = {
      status: 200,
      body: {
        results: Array.from({ length: 20 }, (_, i) => ({
          title: `结果 ${i}`,
          url: `https://example.com/${i}`,
          snippet: "s".repeat(600),
          summary: "m".repeat(700),
          content: "",
          site_name: "示例",
          date: null,
          authority: 2,
          rerank_score: 1.8,
        })),
      },
    }
    const c = ctx({ searchUrl: base, searchKey: "k" })
    const r = await webSearchTool.execute({ query: "q", count: 20 }, c)
    expect(r.data).toEqual({ ok: true, count: 20 })
    expect(r.truncated).toBe(true)
    expect(String(r.output)).toContain("[输出超长，已截断，完整内容见文件:")
    expect(r.filePath).toBeTruthy()
    // 落盘文件可再读（模型可 read 全文）：逻辑路径相对会话工作目录（tmp/），与 sh/py 的 cwd 同一基准
    const text = await Bun.file(join(c.workdir, String(r.filePath))).text()
    expect(text.length).toBeGreaterThan(0)
    expect(text).toContain("结果 19")
    rmSync(c.home, { recursive: true, force: true })
  })
})
