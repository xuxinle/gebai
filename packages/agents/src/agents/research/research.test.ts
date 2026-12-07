/**
 * 观澜（research）子代理：源适配器 + 追踪状态 + 工具层。
 *
 * 测试口径分三层，各管一类风险：
 *  - **解析（纯函数）**：吃 `fixtures/` 下的**真实响应样本**（抓自 2026-12 的实网），
 *    断言字段口径（日期归一、OpenAlex 倒排摘要还原、PubMed 多段摘要拼接、bioRxiv 多版本去重）。
 *    不打网络，字段口径变了立刻变红。
 *  - **状态（store）**：水位落盘/增量判定/上限裁剪/损坏降级——追踪的正确性全靠它。
 *  - **工具（tools）**：用注入的假 fetcher 打桩（`globalThis.fetch`），验证 URL 拼装、
 *    多源失败隔离、去重排序、digest 记账语义、brief 落盘。
 */
import { afterAll, beforeAll, describe, expect, test } from "bun:test"
import { existsSync, mkdtempSync, readFileSync, rmSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"
import type { ToolContext } from "@gebai/sdk"
import {
  filterByKeywords,
  mergePapers,
  normalizeDate,
  normalizeDoi,
  parseArxivAtom,
  parseBiorxiv,
  parseCrossref,
  parseOpenAlex,
  parsePubmedXml,
  arxivQuery,
  rebuildAbstract,
  resolveSources,
  type Paper,
  type SourceResult,
} from "./sources"
import { SEEN_LIMIT, applyFilters, findWatch, loadSeen, loadWatches, makeWatchId, removeWatch, researchDir, saveSeen, splitNew, upsertWatch } from "./store"
import { ABSTRACT_BATCH_MIN_CHARS, ABSTRACT_RENDER_CHARS, abstractCharsFor, briefsDir, briefTool, digestTool, paperTool, renderPaper, searchTool, watchTool } from "./tools"

/** 工具返回的 data 在 SDK 里是宽类型：测试统一用它取值（读关心的字段，不关心形状）。 */
const data = (r: { data?: unknown }): Record<string, unknown> => (r.data ?? {}) as Record<string, unknown>

const FIX = join(import.meta.dir, "fixtures")
const fixture = (name: string): string => readFileSync(join(FIX, name), "utf8")

/** 测试上下文（最小可用面：工具只用到 home / env / sandboxed / signal）。 */
function ctx(home: string, env: Record<string, string> = {}): ToolContext {
  return {
    user: "default",
    sessionId: "abcdef01abcdef01abcdef01abcdef01",
    workdir: home,
    home,
    env,
    sandboxed: false,
  } as unknown as ToolContext
}

describe("源适配器：真实响应样本", () => {
  test("arXiv：Atom 解析出 id/标题/摘要/作者/日期/分类/PDF，多版本号去掉", () => {
    const papers = parseArxivAtom(fixture("arxiv-search.xml"))
    expect(papers.length).toBe(3)
    const p = papers[0]
    expect(p.id).toMatch(/^arxiv:\d{4}\.\d{4,5}$/) // 无 v 后缀
    expect(p.source).toBe("arxiv")
    expect(p.title).toContain("EdgeVDB")
    expect(p.abstract.length).toBeGreaterThan(200)
    expect(p.authors.length).toBeGreaterThan(0)
    expect(p.published).toMatch(/^\d{4}-\d{2}-\d{2}$/)
    expect(p.url).toBe(`https://arxiv.org/abs/${p.id.slice("arxiv:".length)}`)
    expect(p.pdfUrl).toMatch(/^https:\/\/arxiv\.org\/pdf\//)
    // category 是自闭合标签（term 在属性上）：解析要按属性取，不能当成对标签
    expect(p.tags?.length ?? 0).toBeGreaterThan(0)
    expect(p.tags?.[0]).toMatch(/^[a-z-]+\.[A-Z]{2}$/)
    // XML 实体已解码（样本里 `&amp;`/`&#xa0;` 都有）
    expect(p.abstract).not.toContain("&amp;")
    expect(p.abstract).not.toContain("&#")
  })

  test("arXiv 查询：带字段前缀/运算符原样透传，否则按整句短语检索", () => {
    expect(arxivQuery("cat:cs.CL AND ti:retrieval")).toBe("cat:cs.CL AND ti:retrieval")
    expect(arxivQuery("all:transformer")).toBe("all:transformer")
    expect(arxivQuery("retrieval augmented generation")).toBe('all:"retrieval augmented generation"')
    expect(arxivQuery('he said "hi"')).toBe('all:"he said hi"')
    expect(arxivQuery("  ")).toBe("all:*")
  })

  test("OpenAlex：字段归一 + 倒排摘要按位置还原为原序文本", () => {
    const papers = parseOpenAlex(JSON.parse(fixture("openalex-search.json")))
    expect(papers.length).toBeGreaterThan(0)
    const p = papers[0]
    expect(p.id).toMatch(/^openalex:/)
    expect(p.title.length).toBeGreaterThan(0)
    expect(p.published).toMatch(/^\d{4}-\d{2}-\d{2}$/)
    expect(p.doi).toBeTruthy()
    expect(p.url).toMatch(/^https?:\/\//)
    expect(typeof p.citations).toBe("number")
    expect(p.abstract.length).toBeGreaterThan(100)
    expect(p.abstract).not.toContain("undefined")
    // 倒排还原：句子里的词序要正常（乱序还原会得到无空格粘连或明显错位）
    expect(p.abstract.split(" ").length).toBeGreaterThan(20)
  })

  test("OpenAlex 倒排索引：边界输入（null/空/乱序位置）不炸", () => {
    expect(rebuildAbstract(null)).toBe("")
    expect(rebuildAbstract({})).toBe("")
    expect(rebuildAbstract({ hello: [0], world: [1] })).toBe("hello world")
    // 位置乱序：按位置排序而非对象键序
    expect(rebuildAbstract({ world: [1], hello: [0] })).toBe("hello world")
    // 非整数位置忽略（真实数据里偶尔有脏值）
    expect(rebuildAbstract({ a: [0], b: [1.5 as unknown as number] })).toBe("a")
  })

  test("Crossref：单篇 work 记录归一（DOI/作者/日期/被引/期刊），JATS 摘要去标签", () => {
    const work = JSON.parse(fixture("crossref-work.json"))
    const papers = parseCrossref({ message: { items: [work.message] } })
    expect(papers.length).toBe(1)
    const p = papers[0]
    expect(p.id).toBe("crossref:10.1145/3626772.3657849")
    expect(p.doi).toBe("10.1145/3626772.3657849")
    expect(p.title).toBe("Evaluating Generative Ad Hoc Information Retrieval")
    expect(p.authors[0]).toContain("Gienapp")
    expect(p.published).toBe("2024-07-10")
    expect(p.citations).toBe(27)
    expect(p.venue).toContain("SIGIR")
    expect(p.type).toBe("proceedings-article")
    expect(p.url).toMatch(/^https:\/\/doi\.org\//)
  })

  test("Crossref：JATS 摘要去标签（真实响应多半不带摘要，用构造样本验剥离逻辑）", () => {
    const papers = parseCrossref({
      message: {
        items: [
          {
            DOI: "10.1/x",
            title: ["T"],
            abstract: "<jats:p>We <jats:italic>propose</jats:italic> a method.</jats:p>",
            issued: { "date-parts": [[2026, 3]] },
            author: [{ given: "A", family: "B" }],
          },
        ],
      },
    })
    expect(papers[0].abstract).toBe("We propose a method.")
    expect(papers[0].published).toBe("2026-03-01") // 只给年月 → 补 -01
    expect(papers[0].authors).toEqual(["A B"])
  })

  test("Crossref：非法/空/无 DOI 条目丢弃（不产出半截记录）", () => {
    expect(parseCrossref(null)).toEqual([])
    expect(parseCrossref({ message: {} })).toEqual([])
    expect(parseCrossref({ message: { items: [{ title: ["no doi"] }] } })).toEqual([])
    expect(parseCrossref({ message: { items: [{ DOI: "10.1/x" }] } })).toEqual([]) // 无标题
  })

  test("PubMed：efetch XML 解析出多段摘要（带段名）、作者、DOI、期刊、PMID", () => {
    const papers = parsePubmedXml(fixture("pubmed-efetch.xml"))
    expect(papers.length).toBe(2)
    const p = papers[0]
    expect(p.id).toBe("pubmed:43056665")
    expect(p.title).toContain("Large Language Models in Clinical Neurology")
    // 多段摘要拼成一段且保留段名（Label）
    expect(p.abstract).toContain("PURPOSE OF REVIEW:")
    expect(p.abstract).toContain("RECENT FINDINGS:")
    expect(p.authors.length).toBeGreaterThan(3)
    expect(p.published).toMatch(/^\d{4}-\d{2}-\d{2}$/)
    expect(p.doi).toBe("10.1212/cpj.0000000000200687") // 归一为小写
    expect(p.venue).toContain("Neurology")
    expect(p.url).toContain("pubmed.ncbi.nlm.nih.gov/43056665")
    // XML 实体已解码
    expect(p.abstract).not.toContain("&#")
  })

  test("bioRxiv：解析 + 同 DOI 多版本只留最新，作者按分号切", () => {
    const papers = parseBiorxiv(JSON.parse(fixture("biorxiv-details.json")), "biorxiv")
    expect(papers.length).toBeGreaterThan(5)
    const p = papers[0]
    expect(p.id).toStartWith("biorxiv:")
    expect(p.title.length).toBeGreaterThan(0)
    expect(p.abstract.length).toBeGreaterThan(200)
    expect(p.authors.length).toBeGreaterThan(1)
    expect(p.authors[0]).not.toContain(";")
    expect(p.published).toMatch(/^\d{4}-\d{2}-\d{2}$/)
    expect(p.venue).toBe("bioRxiv")
  })

  test("bioRxiv 关键词本地过滤：任一命中即留，全部保留于摘要也算（无命中则空）", () => {
    const papers: Paper[] = [
      { id: "a", source: "biorxiv", title: "Protein folding", abstract: "we study proteins", authors: [], published: "2026-01-01", url: "" },
      { id: "b", source: "biorxiv", title: "Something else", abstract: "unrelated text", authors: [], published: "2026-01-01", url: "" },
    ]
    expect(filterByKeywords(papers, "protein").map((p) => p.id)).toEqual(["a"])
    expect(filterByKeywords(papers, "zzz")).toEqual([])
    // 单字符词被忽略（否则 "a" 会命中一切）；全被忽略时不过滤
    expect(filterByKeywords(papers, "a b").length).toBe(2)
  })

  test("日期归一：ISO/斜杠/年-月/年 月 日/纯年 全部落到 YYYY-MM-DD；给不出返回空串", () => {
    expect(normalizeDate("2026-12-04T13:00:06Z")).toBe("2026-12-04")
    expect(normalizeDate("2026-6-1")).toBe("2026-06-01")
    expect(normalizeDate("2026/06/01")).toBe("2026-06-01")
    expect(normalizeDate("2026-03")).toBe("2026-03-01")
    expect(normalizeDate("2027 Feb")).toBe("2027-02-01")
    expect(normalizeDate("2026 Feb 3")).toBe("2026-02-03")
    expect(normalizeDate("2026")).toBe("2026-01-01")
    expect(normalizeDate("")).toBe("")
    expect(normalizeDate("not a date")).toBe("")
  })

  test("DOI 归一：URL 前缀/doi: 前缀/大小写统一", () => {
    expect(normalizeDoi("https://doi.org/10.1145/ABC")).toBe("10.1145/abc")
    expect(normalizeDoi("http://dx.doi.org/10.1/X")).toBe("10.1/x")
    expect(normalizeDoi("doi:10.2/Y")).toBe("10.2/y")
    expect(normalizeDoi(null)).toBe("")
    expect(normalizeDoi("  ")).toBe("")
  })

  test("源清单解析：all/空=全部，别名与未知名处理", () => {
    expect(resolveSources(undefined)).toEqual(["arxiv", "openalex", "crossref", "pubmed", "biorxiv", "medrxiv"])
    expect(resolveSources(["all"])).toHaveLength(6)
    expect(resolveSources(["arxiv", "PubMed"])).toEqual(["arxiv", "pubmed"])
    expect(resolveSources(["arxiv,openalex"])).toEqual(["arxiv", "openalex"])
    expect(resolveSources(["nope"])).toEqual([])
    // 去重
    expect(resolveSources(["arxiv", "arxiv"])).toEqual(["arxiv"])
  })
})

describe("合并与排序（跨源去重）", () => {
  const mk = (over: Partial<Paper> & { id: string; source: Paper["source"] }): Paper => ({
    title: `t-${over.id}`,
    abstract: "",
    authors: [],
    published: "2026-01-01",
    url: `https://x/${over.id}`,
    ...over,
  })

  test("同 DOI 跨源合并：保留摘要更长的，另一源记入 alsoIn，被引取最大", () => {
    const results: SourceResult[] = [
      { source: "arxiv", papers: [mk({ id: "arxiv:1", source: "arxiv", doi: "10.1/x", abstract: "short" })], requests: 1 },
      { source: "crossref", papers: [mk({ id: "crossref:10.1/x", source: "crossref", doi: "10.1/x", abstract: "a much longer abstract here", citations: 5 })], requests: 1 },
    ]
    const merged = mergePapers(results)
    expect(merged).toHaveLength(1)
    expect(merged[0].abstract).toContain("much longer")
    expect(merged[0].citations).toBe(5)
    expect(merged[0].alsoIn).toEqual(["arxiv"])
  })

  test("无 DOI 时按 arXiv id / 归一标题去重", () => {
    const results: SourceResult[] = [
      {
        source: "arxiv",
        papers: [mk({ id: "arxiv:2612.00001", source: "arxiv", title: "Same Title Here" })],
        requests: 1,
      },
      { source: "openalex", papers: [mk({ id: "openalex:W1", source: "openalex", title: "same   title  here!" })], requests: 1 },
    ]
    // 标题归一后相同 → 合并成一条
    expect(mergePapers(results)).toHaveLength(1)
  })

  test("排序：date 新在前 / citations 多的在前（无被引垫底）", () => {
    const results: SourceResult[] = [
      {
        source: "arxiv",
        papers: [
          mk({ id: "a", source: "arxiv", published: "2026-01-01", citations: 1 }),
          mk({ id: "b", source: "arxiv", published: "2026-06-01", citations: 9 }),
          mk({ id: "c", source: "arxiv", published: "2026-03-01" }),
        ],
        requests: 1,
      },
    ]
    expect(mergePapers(results, { sort: "date" }).map((p) => p.id)).toEqual(["b", "c", "a"])
    expect(mergePapers(results, { sort: "citations" }).map((p) => p.id)).toEqual(["b", "a", "c"])
    // relevance = 保持源侧顺序
    expect(mergePapers(results, { sort: "relevance" }).map((p) => p.id)).toEqual(["a", "b", "c"])
  })

  test("limit 截断", () => {
    const papers = Array.from({ length: 10 }, (_, i) => mk({ id: `p${i}`, source: "arxiv", published: `2026-01-${String(i + 1).padStart(2, "0")}` }))
    expect(mergePapers([{ source: "arxiv", papers, requests: 1 }], { limit: 3 })).toHaveLength(3)
  })
})

describe("追踪状态（store）：水位落盘与增量", () => {
  let home = ""
  beforeAll(() => {
    home = mkdtempSync(join(tmpdir(), "gebai-research-store-"))
  })
  afterAll(() => {
    rmSync(home, { recursive: true, force: true })
  })

  const paper = (id: string): Paper => ({ id, source: "arxiv", title: `t-${id}`, abstract: "", authors: [], published: "2026-01-01", url: "" })

  test("主题增删查：id 自动生成/同名覆盖保留 createdAt/删除连带清理", async () => {
    const w = await upsertWatch(home, { name: "RAG 前沿", query: "retrieval augmented generation", sources: ["arxiv", "openalex"], cadence: "每日" })
    // 含非 ASCII → `slug-哈希`：可读且不会与「RAG 综述」撞到同一个 id
    expect(w.id).toMatch(/^rag-[a-z0-9]+$/)
    expect(await loadWatches(home)).toHaveLength(1)
    // 同名再写：覆盖（保留 createdAt），不新增
    const w2 = await upsertWatch(home, { name: "RAG 前沿", query: "retrieval augmented generation v2" })
    expect(w2.id).toBe(w.id)
    expect(w2.createdAt).toBe(w.createdAt)
    expect((await loadWatches(home))[0].query).toContain("v2")
    // 提升过滤词
    const w3 = await upsertWatch(home, { id: w.id, name: "RAG 前沿", query: "q", mustInclude: ["RAG"], exclude: ["survey"] })
    expect(w3.mustInclude).toEqual(["RAG"])
    expect(w3.exclude).toEqual(["survey"])
    // findWatch 按 id 或名字都命中
    expect((await findWatch(home, w.id))?.id).toBe(w.id)
    expect((await findWatch(home, "RAG 前沿"))?.id).toBe(w.id)
    // 删除
    expect(await removeWatch(home, w.id)).toBe(true)
    expect(await loadWatches(home)).toHaveLength(0)
    expect(await removeWatch(home, "nope")).toBe(false)
  })

  test("makeWatchId：冲突加序号，中文名转稳定短 id（不能都变成同一个 watch）", () => {
    expect(makeWatchId("RAG")).toBe("rag")
    expect(makeWatchId("RAG", ["rag"])).toBe("rag-2")
    // 中文名 → `slug-哈希`（稳定且互不冲突）
    const cn = makeWatchId("中文 名字")
    expect(cn).toMatch(/^[a-z0-9-]+$/)
    expect(makeWatchId("中文 名字")).toBe(cn) // 同名必同 id
    expect(makeWatchId("另一个主题")).not.toBe(cn) // 不同名不撞
    expect(makeWatchId("  ")).toMatch(/^w[a-z0-9]+$/)
  })

  test("增量：首次全算新并记账，二次全部略过，mark=false 不记账", async () => {
    const papers = [paper("arxiv:1"), paper("arxiv:2")]
    const first = await splitNew(home, "w1", papers)
    expect(first.fresh).toHaveLength(2)
    expect(first.repeated).toBe(0)
    const second = await splitNew(home, "w1", papers)
    expect(second.fresh).toHaveLength(0)
    expect(second.repeated).toBe(2)
    // 预览模式：不记账
    const preview = await splitNew(home, "w2", papers, { mark: false })
    expect(preview.fresh).toHaveLength(2)
    expect(await loadSeen(home, "w2")).toMatchObject({ seen: {} })
    // 只有真的新的才算新
    const third = await splitNew(home, "w1", [...papers, paper("arxiv:3")])
    expect(third.fresh.map((p) => p.id)).toEqual(["arxiv:3"])
  })

  test("水位损坏 → 当作空（宁可重报，也不要静默永远漏报）", async () => {
    const dir = join(researchDir(home), "seen")
    const { mkdirSync, writeFileSync } = await import("node:fs")
    mkdirSync(dir, { recursive: true })
    writeFileSync(join(dir, "broken.json"), "{not json")
    const seen = await loadSeen(home, "broken")
    expect(seen.seen).toEqual({})
    // 损坏后仍可正常写回
    await saveSeen(home, { watchId: "broken", updatedAt: "", seen: { "x:1": "2026-01-01T00:00:00Z" } })
    expect((await loadSeen(home, "broken")).seen["x:1"]).toBeTruthy()
  })

  test(`水位上限：超过 ${SEEN_LIMIT} 条时按时间丢最旧（防文件无界增长）`, async () => {
    const seen: Record<string, string> = {}
    for (let i = 0; i < SEEN_LIMIT + 50; i++) seen[`id:${i}`] = new Date(2020, 0, 1 + (i % 27), 0, 0, i % 60).toISOString()
    const saved = await saveSeen(home, { watchId: "big", updatedAt: "", seen })
    expect(Object.keys(saved.seen).length).toBe(SEEN_LIMIT)
    // 保留的是时间最新的那批
    const times = Object.values(saved.seen).sort()
    expect(times[0] >= Object.values(seen).sort()[Math.max(0, Object.values(seen).length - SEEN_LIMIT - 1)]).toBe(true)
  })

  test("过滤词：exclude 命中即丢，mustInclude 非空时须命中其一", () => {
    const papers: Array<{ title: string; abstract: string }> = [
      { title: "A survey of RAG", abstract: "" },
      { title: "New RAG method", abstract: "improves retrieval" },
      { title: "Unrelated", abstract: "nothing to do" },
    ]
    expect(applyFilters(papers, { exclude: ["survey"] }).map((p) => p.title)).toEqual(["New RAG method", "Unrelated"])
    expect(applyFilters(papers, { mustInclude: ["rag"] }).map((p) => p.title)).toEqual(["A survey of RAG", "New RAG method"])
    expect(applyFilters(papers, { mustInclude: ["rag"], exclude: ["survey"] }).map((p) => p.title)).toEqual(["New RAG method"])
    // 无过滤条件：全留
    expect(applyFilters(papers, {})).toHaveLength(3)
  })
})

describe("工具层（假 fetcher 打桩，不打实网）", () => {
  let home = ""
  const realFetch = globalThis.fetch
  /** 每个源的真实响应样本（按 URL 特征路由）。 */
  const routes: Array<{ match: RegExp; body: string; status?: number }> = []

  beforeAll(() => {
    home = mkdtempSync(join(tmpdir(), "gebai-research-tools-"))
    globalThis.fetch = (async (input: Parameters<typeof fetch>[0], init?: RequestInit) => {
      const url = typeof input === "string" ? input : input instanceof URL ? input.href : input.url
      for (const r of routes) {
        if (r.match.test(url)) {
          void init
          return new Response(r.body, { status: r.status ?? 200, headers: { "content-type": "text/plain" } })
        }
      }
      return new Response(`no route: ${url}`, { status: 599 })
    }) as typeof fetch
  })
  afterAll(() => {
    globalThis.fetch = realFetch
    rmSync(home, { recursive: true, force: true })
  })

  function serveAll(): void {
    routes.length = 0
    routes.push({ match: /export\.arxiv\.org\/api\/query/, body: fixture("arxiv-search.xml") })
    routes.push({ match: /api\.openalex\.org\/works/, body: fixture("openalex-search.json") })
    routes.push({ match: /api\.crossref\.org\/works\//, body: fixture("crossref-work.json") })
    routes.push({ match: /api\.crossref\.org\/works\?/, body: JSON.stringify({ message: { items: [] } }) })
    routes.push({ match: /esearch\.fcgi/, body: fixture("pubmed-esearch.json") })
    routes.push({ match: /efetch\.fcgi/, body: fixture("pubmed-efetch.xml") })
    routes.push({ match: /api\.biorxiv\.org\/details/, body: fixture("biorxiv-details.json") })
    routes.push({ match: /api\.medrxiv\.org\/details/, body: JSON.stringify({ messages: [{ status: "ok", count: 0 }], collection: [] }) })
  }

  test("search：多源并发归一 + 去重排序 + 各源命中报告", async () => {
    serveAll()
    const r = await searchTool.execute({ query: "retrieval augmented generation", limit: 5 }, ctx(home))
    const out = String(r.output)
    expect(data(r).ok).toBe(true)
    expect(Number(data(r).count)).toBeGreaterThan(0)
    // 各源报告里能看到每个源的名字（失败也要写明）
    expect(String(data(r).sources)).toContain("arXiv")
    expect(String(data(r).sources)).toContain("PubMed")
    // 渲染含标题/摘要/链接/id 四要素
    expect(out).toContain("摘要:")
    expect(out).toContain("链接: http")
    expect(out).toContain("id: ")
    // 去重后条数不超过 limit
    expect(Number(data(r).count)).toBeLessThanOrEqual(5)
    // 结果按日期降序（默认 sort=date）
    const dates = [...out.matchAll(/· (\d{4}-\d{2}-\d{2})/g)].map((m) => m[1])
    if (dates.length > 1) expect([...dates].sort().reverse()).toEqual(dates)
  }, 30000)

  test("search：某源 429 不影响其余，错误原因如实转达", async () => {
    serveAll()
    routes.unshift({ match: /api\.crossref\.org\/works\?/, body: "rate limited", status: 429 })
    const r = await searchTool.execute({ query: "graph neural networks", limit: 3, sources: ["arxiv", "crossref"] }, ctx(home))
    expect(data(r).ok).toBe(true) // arXiv 成功
    expect(String(data(r).sources)).toContain("Crossref ✗")
    expect(String(data(r).sources)).toContain("429")
    expect((data(r).errors as string[]).join(" ")).toContain("polite pool")
  })

  test("search：全部源失败时报 ok=false 并给换词建议", async () => {
    routes.length = 0
    routes.push({ match: /export\.arxiv\.org/, body: "boom", status: 500 })
    const r = await searchTool.execute({ query: "x", sources: ["arxiv"] }, ctx(home))
    expect(data(r).ok).toBe(false)
    expect(String(r.output)).toContain("所有源都请求失败")
    expect(String(r.output)).toContain("建议")
  })

  test("search：空 query 直接拒绝；未知源报可用清单", async () => {
    const r1 = await searchTool.execute({ query: "  " }, ctx(home))
    expect(data(r1).ok).toBe(false)
    const r2 = await searchTool.execute({ query: "x", sources: ["nope"] }, ctx(home))
    expect(String(r2.output)).toContain("未知源")
  })

  test("paper：按 DOI 取单篇（Crossref 优先）→ 完整摘要不截断", async () => {
    serveAll()
    const r = await paperTool.execute({ id: "doi:10.1145/3626772.3657849" }, ctx(home))
    expect(data(r).ok).toBe(true)
    expect(data(r).id).toBe("crossref:10.1145/3626772.3657849")
    expect(String(r.output)).toContain("Evaluating Generative Ad Hoc Information Retrieval")
    expect(String(r.output)).toContain("作者:")
    expect(String(r.output)).toContain("DOI: 10.1145/3626772.3657849")
  })

  test("paper：按 arXiv id 取（可带版本号）", async () => {
    serveAll()
    const r = await paperTool.execute({ id: "arxiv:2612.07423v1" }, ctx(home))
    expect(data(r).ok).toBe(true)
    expect(String(r.output)).toContain("EdgeVDB")
  })

  test("paper：无法识别的标识给出可行动提示", async () => {
    serveAll()
    const r = await paperTool.execute({ id: "随便一段文字" }, ctx(home))
    expect(data(r).ok).toBe(false)
    expect(String(r.output)).toContain("无法识别的论文标识")
  })

  test("watch：add → list → remove 全链路（含过滤词与节奏）", async () => {
    serveAll()
    const add = await watchTool.execute({ action: "add", name: "扩散模型前沿", query: "diffusion model", sources: ["arxiv"], mustInclude: ["diffusion"], exclude: ["survey"], cadence: "每周" }, ctx(home))
    expect(data(add).ok).toBe(true)
    const id = String(data(add).id)
    const list = await watchTool.execute({ action: "list" }, ctx(home))
    expect(String(list.output)).toContain("扩散模型前沿")
    expect(String(list.output)).toContain("必含: diffusion")
    expect(String(list.output)).toContain("排除: survey")
    expect(String(list.output)).toContain("从未运行")
    const rm = await watchTool.execute({ action: "remove", id }, ctx(home))
    expect(data(rm).ok).toBe(true)
    expect(await loadWatches(home)).toHaveLength(0)
  })

  test("digest：首跑全报并记账，二跑报 0 新增，mark=false 不记账", async () => {
    serveAll()
    const add = await watchTool.execute({ action: "add", name: "digest 测试", query: "retrieval augmented generation", sources: ["arxiv"] }, ctx(home))
    const id = String(data(add).id)
    const d1 = await digestTool.execute({ id, limit: 10 }, ctx(home))
    expect(Number(data(d1).fresh)).toBeGreaterThan(0)
    expect(String(d1.output)).toContain("新增")
    const d2 = await digestTool.execute({ id, limit: 10 }, ctx(home))
    expect(Number(data(d2).fresh)).toBe(0)
    // 第二次同样拿到结果（回看窗内仍会返回），但全部认定已见过
    expect(Number(data(d2).repeated ?? 0)).toBeGreaterThan(0)
    expect(String(d2.output)).toContain("水位在正常工作")
    // 主题的上次运行时间被记录
    expect((await findWatch(home, id))?.lastRunAt).toBeTruthy()
    // 预览模式不记账：已记账过的仍是 0 新增（预览不改状态，也不产生新条目）
    const d3 = await digestTool.execute({ id, limit: 10, mark: false }, ctx(home))
    expect(Number(data(d3).fresh)).toBe(0)
    expect(String(d3.output)).toContain("无新增")
    expect(await loadSeen(home, id)).toMatchObject({ seen: expect.any(Object) })
    await watchTool.execute({ action: "remove", id }, ctx(home))
  })

  test("digest：未建主题也可用 query 临时追踪（水位按查询哈希分开）", async () => {
    serveAll()
    const d1 = await digestTool.execute({ query: "retrieval augmented generation", sources: ["arxiv"] }, ctx(home))
    expect(Number(data(d1).fresh)).toBeGreaterThan(0)
    expect(String(data(d1).watchId)).toStartWith("temp-")
    const d2 = await digestTool.execute({ query: "retrieval augmented generation", sources: ["arxiv"] }, ctx(home))
    expect(Number(data(d2).fresh)).toBe(0)
    // 不同查询 → 不同水位 → 仍然算新
    const d3 = await digestTool.execute({ query: "diffusion model", sources: ["arxiv"] }, ctx(home))
    expect(Number(data(d3).fresh)).toBeGreaterThan(0)
  })

  test("digest：不存在的主题给出可用清单（不静默当临时追踪）", async () => {
    serveAll()
    const r = await digestTool.execute({ id: "不存在" }, ctx(home))
    expect(data(r).ok).toBe(false)
    expect(String(r.output)).toContain("未找到追踪主题")
  })

  test("digest：主题过滤词生效（exclude 把综述滤掉）", async () => {
    serveAll()
    const add = await watchTool.execute({ action: "add", name: "过滤测试", query: "retrieval augmented generation", sources: ["arxiv"], exclude: ["EdgeVDB"] }, ctx(home))
    const id = String(data(add).id)
    const d = await digestTool.execute({ id, limit: 10 }, ctx(home))
    expect(String(d.output)).not.toContain("EdgeVDB")
    await watchTool.execute({ action: "remove", id }, ctx(home))
  })

  test("brief：落盘 markdown（含元信息头），路径与字数回传", async () => {
    const res = await briefTool.execute({ name: "RAG 周报 第1期", content: "## 结论\n只有一篇真进展。\n", query: "retrieval augmented generation", papers: ["arxiv:2612.07423"] }, ctx(home))
    expect(data(res).ok).toBe(true)
    const path = String(data(res).path)
    expect(existsSync(path)).toBe(true)
    expect(path.startsWith(briefsDir(home))).toBe(true)
    const text = readFileSync(path, "utf8")
    expect(text).toContain("# RAG 周报 第1期")
    expect(text).toContain("检索式: retrieval augmented generation")
    expect(text).toContain("arxiv:2612.07423")
    expect(text).toContain("## 结论")
    expect(Number(data(res).chars)).toBeGreaterThan(0)
  })

  test("摘要分级：≤6 条给完整、预算不够时收缩、>14 不渲（防每次检索都落盘再分次回读）", () => {
    // ≤ 6：完整摘要（这个量就是给人挑读的）
    expect(abstractCharsFor(1)).toBe(ABSTRACT_RENDER_CHARS)
    expect(abstractCharsFor(6)).toBe(ABSTRACT_RENDER_CHARS)
    // 预算内仍给完整（7 条：11KB 预算 / 7 ≈ 1571 − 480 = 1091 > 600 → 仍是 600）
    expect(abstractCharsFor(7)).toBe(ABSTRACT_RENDER_CHARS)
    // 超出预算才开始收缩（约 11 条起）
    expect(abstractCharsFor(11)).toBeLessThan(ABSTRACT_RENDER_CHARS)
    const at14 = Number(abstractCharsFor(14))
    expect(at14).toBeGreaterThanOrEqual(ABSTRACT_BATCH_MIN_CHARS)
    // 14 条时总长（摘要+固定开销）落在截断阀值以内
    expect(14 * (at14 + 480)).toBeLessThanOrEqual(12_000)
    // > 14：不渲摘要（一行一条）
    expect(abstractCharsFor(15)).toBeNull()
    expect(abstractCharsFor(50)).toBeNull()
  })

  test("renderPaper：abstractChars=null 时不出现摘要行，但链接/id 仍在", () => {
    const p: Paper = { id: "arxiv:1", source: "arxiv", title: "T", abstract: "长摘要".repeat(100), authors: ["A"], published: "2026-01-01", url: "https://x" }
    const line = renderPaper(p, 0, null)
    expect(line).not.toContain("摘要:")
    expect(line).toContain("链接: https://x")
    expect(line).toContain("id: arxiv:1")
    // 全文模式（0）不截断
    expect(renderPaper(p, 0, 0)).toContain("长摘要".repeat(100))
    // 截断模式加省略号
    expect(renderPaper(p, 0, 10)).toContain("…")
  })

  test("brief：缺参拒绝", async () => {
    const res = await briefTool.execute({ name: "x" }, ctx(home))
    expect(data(res).ok).toBe(false)
  })
})
